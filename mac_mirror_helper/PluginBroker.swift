import Darwin
import Foundation

final class PluginBroker {
    struct ViewerMessage {
        let targetFds: [Int32]?  // nil = broadcast to all subscribed viewers
        let payload: [UInt8]
    }

    private struct ManagedProcess {
        let process: Process
        let token: String
        var startedAt: TimeInterval
        var nextRestartAt: TimeInterval
        var backoffSeconds: TimeInterval
    }

    private final class SidecarConnection {
        let fd: Int32
        var readBuffer = Data()
        var authenticatedPluginId: String? = nil
        var connectedAt: TimeInterval
        var lastSendErrorAt: TimeInterval? = nil

        init(fd: Int32, now: TimeInterval) {
            self.fd = fd
            self.connectedAt = now
        }
    }

    private let maxLineBytes = 65_536
    private let maxSurfacesPerPlugin = 16
    private let socketURL: URL

    private var listenFd: Int32 = -1
    private var connections: [Int32: SidecarConnection] = [:]
    private var manifests: [String: PluginManifest] = [:]
    private var config = PluginsConfig()
    private var managed: [String: ManagedProcess] = [:]
    private var restartBackoff: [String: (nextAt: TimeInterval, delay: TimeInterval)] = [:]
    private var pluginErrors: [String: String] = [:]

    // Cached state per authenticated plugin for new-viewer replay & cleanup.
    private var cachedSurfaces: [String: [String: Data]] = [:]
    private var cachedRawProfiles: [String: [String: [String: Any]]] = [:]
    private var lastProfileHash: [String: String] = [:]

    // Latest context snapshot (host-local; bundle IDs never leave macOS).
    private var lastBundle: String? = nil
    private var lastScrollContext: Int = 0
    private var lastSecure: Bool = false
    private var lastViewerCount: Int = 0
    private var lastBundleContextKey: String = ""
    private var lastContextBroadcast: TimeInterval = 0

    private var lastDiscoveryAt: TimeInterval = -10
    private var lastStatusFlushAt: TimeInterval = -10
    private var statusDirty = true

    init(socketURL: URL = PluginStore.socketURL) {
        self.socketURL = socketURL
    }

    deinit {
        shutdown()
    }

    func start() -> Bool {
        if listenFd >= 0 { return true }
        let dir = socketURL.deletingLastPathComponent()
        do {
            try PluginStore.ensurePrivateDir(dir)
        } catch {
            fputs("mac-mirror-helper: plugin dir error: \(error.localizedDescription)\n", stderr)
            return false
        }

        let pathBytes = Array(socketURL.path.utf8)
        guard pathBytes.count < MemoryLayout.size(ofValue: sockaddr_un().sun_path) else {
            fputs("mac-mirror-helper: plugin socket path too long: \(socketURL.path)\n", stderr)
            return false
        }

        _ = Darwin.unlink(socketURL.path)
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else {
            fputs("mac-mirror-helper: failed to create plugin socket (errno=\(errno))\n", stderr)
            return false
        }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        withUnsafeMutableBytes(of: &addr.sun_path) { dst in
            dst.initializeMemory(as: UInt8.self, repeating: 0)
            pathBytes.withUnsafeBytes { src in
                dst.copyBytes(from: src.prefix(dst.count - 1))
            }
        }
        addr.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)

        let bindOk = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if bindOk != 0 {
            fputs("mac-mirror-helper: failed to bind \(socketURL.path) (errno=\(errno))\n", stderr)
            Darwin.close(fd)
            return false
        }
        _ = Darwin.chmod(socketURL.path, 0o600)
        if Darwin.listen(fd, 16) != 0 {
            fputs("mac-mirror-helper: failed to listen on \(socketURL.path) (errno=\(errno))\n", stderr)
            Darwin.close(fd)
            _ = Darwin.unlink(socketURL.path)
            return false
        }
        let flags = Darwin.fcntl(fd, F_GETFL, 0)
        if flags >= 0 {
            _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK)
        }
        listenFd = fd
        reloadDiscoveryAndConfig(now: ProcessInfo.processInfo.systemUptime)
        return true
    }

    func shutdown() {
        for (id, mp) in managed {
            terminateProcess(mp.process)
            pluginErrors.removeValue(forKey: id)
        }
        managed.removeAll()
        for (_, conn) in connections {
            Darwin.close(conn.fd)
        }
        connections.removeAll()
        if listenFd >= 0 {
            Darwin.close(listenFd)
            listenFd = -1
            _ = Darwin.unlink(socketURL.path)
        }
        cachedSurfaces.removeAll()
        cachedRawProfiles.removeAll()
        lastProfileHash.removeAll()
        flushStatus(force: true)
    }

    func pollFds() -> [pollfd] {
        var fds: [pollfd] = []
        if listenFd >= 0 {
            fds.append(pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0))
        }
        for fd in connections.keys {
            fds.append(pollfd(fd: fd, events: Int16(POLLIN), revents: 0))
        }
        return fds
    }

    func replayMessages(for viewerFd: Int32,
                        bundleToContexts: [String: Set<Int>]) -> [ViewerMessage] {
        var out: [ViewerMessage] = []
        for pluginId in cachedSurfaces.keys.sorted() {
            if let map = cachedSurfaces[pluginId] {
                for surfaceId in map.keys.sorted() {
                    if let line = map[surfaceId] {
                        out.append(ViewerMessage(targetFds: [viewerFd], payload: Array(line)))
                    }
                }
            }
        }
        for pluginId in cachedRawProfiles.keys.sorted() {
            guard let manifest = manifests[pluginId],
                  let map = cachedRawProfiles[pluginId] else { continue }
            for profileId in map.keys.sorted() {
                if let raw = map[profileId],
                   let data = encodeProfileLine(pluginId: pluginId,
                                                manifest: manifest,
                                                raw: raw,
                                                bundleToContexts: bundleToContexts) {
                    out.append(ViewerMessage(targetFds: [viewerFd], payload: Array(data)))
                }
            }
        }
        return out
    }

    func handleViewerEvent(_ line: String, secure: Bool) {
        if secure { return }
        guard let data = line.data(using: .utf8),
              let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              let pluginId = obj["plugin"] as? String,
              PluginStore.isValidPluginId(pluginId),
              config.isEnabled(pluginId) else {
            return
        }
        let kind = (obj["kind"] as? String) ?? "action"
        let surfaceId = (obj["surface_id"] as? String) ?? ""
        let actionId = (obj["action_id"] as? String) ?? ""
        let eventObj: [String: Any] = [
            "type": "plugin.event",
            "pv": 1,
            "kind": kind,
            "surface_id": surfaceId,
            "action_id": actionId,
        ]
        sendJsonLine(eventObj, toPlugin: pluginId)
    }

    func step(subscribedViewers: Int,
              frontBundle: String?,
              frontContext: Int,
              secure: Bool,
              bundleToContexts: [String: Set<Int>]) -> [ViewerMessage] {
        let now = ProcessInfo.processInfo.systemUptime
        var outgoing: [ViewerMessage] = []

        if now - lastDiscoveryAt >= 1.0 {
            reloadDiscoveryAndConfig(now: now)
        }

        // Accept pending sidecar connections non-blockingly.
        acceptPending(now: now)

        // Drain incoming NDJSON commands from sidecars.
        outgoing.append(contentsOf: drainSidecars(bundleToContexts: bundleToContexts))

        // Reap exited managed processes.
        for (id, mp) in managed {
            if !mp.process.isRunning {
                let code = mp.process.terminationStatus
                managed.removeValue(forKey: id)
                let delay = min(15.0, mp.backoffSeconds * 2.0)
                restartBackoff[id] = (now + mp.backoffSeconds, delay)
                if code != 0 {
                    pluginErrors[id] = "사이드카 종료 (exit \(code))"
                }
                statusDirty = true
                outgoing.append(contentsOf: clearPluginState(id))
            }
        }

        // Reconcile desired state (spawn when enabled & viewers > 0, stop when disabled or idle).
        outgoing.append(contentsOf: reconcilePlugins(
            subscribedViewers: subscribedViewers,
            now: now,
            bundleToContexts: bundleToContexts))

        // Re-emit foreground profiles when new app bundles gain scroll_context IDs.
        let bcKey = bundleToContexts.keys.sorted().map { k in
            "\(k):\((bundleToContexts[k] ?? []).sorted().map(String.init).joined(separator: ","))"
        }.joined(separator: ";")
        if bcKey != lastBundleContextKey {
            lastBundleContextKey = bcKey
            for pluginId in cachedRawProfiles.keys.sorted() {
                guard let manifest = manifests[pluginId],
                      manifest.scope != "global",
                      let map = cachedRawProfiles[pluginId] else { continue }
                for profileId in map.keys.sorted() {
                    if let raw = map[profileId],
                       let data = encodeProfileLine(pluginId: pluginId,
                                                    manifest: manifest,
                                                    raw: raw,
                                                    bundleToContexts: bundleToContexts) {
                        let key = "\(pluginId)/\(profileId)"
                        let hash = String(decoding: data, as: UTF8.self)
                        if lastProfileHash[key] != hash {
                            lastProfileHash[key] = hash
                            outgoing.append(ViewerMessage(targetFds: nil, payload: Array(data)))
                        }
                    }
                }
            }
        }

        // Push context updates to connected sidecars when changed or every 1.0s heartbeat.
        let contextChanged = (frontBundle != lastBundle) ||
                             (frontContext != lastScrollContext) ||
                             (secure != lastSecure) ||
                             (subscribedViewers != lastViewerCount)
        if contextChanged || now - lastContextBroadcast >= 1.0 {
            lastBundle = frontBundle
            lastScrollContext = frontContext
            lastSecure = secure
            lastViewerCount = subscribedViewers
            lastContextBroadcast = now
            broadcastContextToSidecars(
                viewerConnected: subscribedViewers > 0,
                frontBundle: frontBundle,
                frontContext: frontContext,
                secure: secure)
        }

        if statusDirty || now - lastStatusFlushAt >= 2.0 {
            flushStatus(force: false, now: now)
        }

        return outgoing
    }

    private func reloadDiscoveryAndConfig(now: TimeInterval) {
        lastDiscoveryAt = now
        let discovered = PluginStore.discoverPlugins()
        var nextManifests: [String: PluginManifest] = [:]
        for m in discovered {
            nextManifests[m.id] = m
        }
        let nextConfig = PluginStore.loadConfig()
        if nextManifests != manifests || nextConfig != config {
            manifests = nextManifests
            config = nextConfig
            statusDirty = true
        }
    }

    func reloadNow() {
        reloadDiscoveryAndConfig(now: ProcessInfo.processInfo.systemUptime)
    }

    private func acceptPending(now: TimeInterval) {
        guard listenFd >= 0 else { return }
        while true {
            var addr = sockaddr_un()
            var len = socklen_t(MemoryLayout<sockaddr_un>.size)
            let cfd = withUnsafeMutablePointer(to: &addr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    Darwin.accept(listenFd, $0, &len)
                }
            }
            if cfd < 0 { break }
            var one: Int32 = 1
            setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
            let flags = Darwin.fcntl(cfd, F_GETFL, 0)
            if flags >= 0 {
                _ = Darwin.fcntl(cfd, F_SETFL, flags | O_NONBLOCK)
            }
            connections[cfd] = SidecarConnection(fd: cfd, now: now)
        }
    }

    private func drainSidecars(bundleToContexts: [String: Set<Int>]) -> [ViewerMessage] {
        var out: [ViewerMessage] = []
        var toClose: [Int32] = []
        var readBuf = [UInt8](repeating: 0, count: 16_384)
        let now = ProcessInfo.processInfo.systemUptime

        for (fd, conn) in connections {
            // Drop unauthenticated sockets after 5 seconds.
            if conn.authenticatedPluginId == nil && now - conn.connectedAt > 5.0 {
                toClose.append(fd)
                continue
            }
            var closed = false
            while true {
                let n = Darwin.recv(fd, &readBuf, readBuf.count, MSG_DONTWAIT)
                if n > 0 {
                    conn.readBuffer.append(contentsOf: readBuf[0..<n])
                    if conn.readBuffer.count > maxLineBytes * 4 {
                        closed = true
                        break
                    }
                    while let nl = conn.readBuffer.firstIndex(of: 0x0A) {
                        let lineData = conn.readBuffer.subdata(in: conn.readBuffer.startIndex..<nl)
                        conn.readBuffer.removeSubrange(conn.readBuffer.startIndex...nl)
                        if lineData.isEmpty || lineData.count > maxLineBytes {
                            continue
                        }
                        out.append(contentsOf: handleSidecarLine(
                            lineData, conn: conn, bundleToContexts: bundleToContexts))
                    }
                    if n < readBuf.count { break }
                } else if n == 0 {
                    closed = true
                    break
                } else {
                    if errno == EINTR { continue }
                    if errno != EAGAIN && errno != EWOULDBLOCK {
                        closed = true
                    }
                    break
                }
            }
            if closed {
                toClose.append(fd)
            }
        }

        for fd in toClose {
            if let conn = connections.removeValue(forKey: fd) {
                Darwin.close(conn.fd)
                if let pid = conn.authenticatedPluginId {
                    // Only clear if no replacement connection is active for the same plugin.
                    let stillConnected = connections.values.contains { $0.authenticatedPluginId == pid }
                    if !stillConnected {
                        statusDirty = true
                        out.append(contentsOf: clearPluginState(pid))
                    }
                }
            }
        }
        return out
    }

    private func handleSidecarLine(_ data: Data,
                                   conn: SidecarConnection,
                                   bundleToContexts: [String: Set<Int>]) -> [ViewerMessage] {
        guard let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              let type = obj["type"] as? String else {
            return []
        }

        if conn.authenticatedPluginId == nil {
            guard type == "sidecar.hello",
                  let pluginId = obj["plugin"] as? String,
                  let manifest = manifests[pluginId],
                  config.isEnabled(pluginId) else {
                return []
            }
            let presentedToken = obj["token"] as? String
            var authorized = false
            if let mp = managed[pluginId], let pt = presentedToken, pt == mp.token {
                authorized = true
            } else if manifest.allowAttach {
                var euid: uid_t = 0
                var egid: gid_t = 0
                if Darwin.getpeereid(conn.fd, &euid, &egid) == 0 && euid == Darwin.getuid() {
                    authorized = true
                }
            }
            guard authorized else {
                return []
            }
            // Close any older socket belonging to the same plugin.
            for (otherFd, otherConn) in connections where otherFd != conn.fd && otherConn.authenticatedPluginId == pluginId {
                Darwin.close(otherFd)
                connections.removeValue(forKey: otherFd)
            }
            conn.authenticatedPluginId = pluginId
            pluginErrors.removeValue(forKey: pluginId)
            statusDirty = true
            sendContext(to: conn,
                        manifest: manifest,
                        viewerConnected: lastViewerCount > 0,
                        frontBundle: lastBundle,
                        frontContext: lastScrollContext,
                        secure: lastSecure)
            return []
        }

        guard let pluginId = conn.authenticatedPluginId,
              let manifest = manifests[pluginId],
              config.isEnabled(pluginId) else {
            return []
        }

        switch type {
        case "plugin.ui.upsert":
            guard manifest.capabilities.contains("ui.overlay"),
                  let surfaceId = obj["id"] as? String, !surfaceId.isEmpty else {
                return []
            }
            var stamped = obj
            stamped.removeValue(forKey: "v")
            stamped["pv"] = 1
            stamped["plugin"] = pluginId
            stamped["type"] = "plugin.ui.upsert"
            guard let jsonData = try? JSONSerialization.data(withJSONObject: stamped, options: [.sortedKeys]),
                  jsonData.count + 1 <= maxLineBytes else {
                return []
            }
            var line = jsonData
            line.append(0x0A)
            var map = cachedSurfaces[pluginId] ?? [:]
            if map[surfaceId] == nil && map.count >= maxSurfacesPerPlugin {
                if let oldest = map.keys.sorted().first {
                    map.removeValue(forKey: oldest)
                }
            }
            map[surfaceId] = line
            cachedSurfaces[pluginId] = map
            return [ViewerMessage(targetFds: nil, payload: Array(line))]

        case "plugin.ui.remove":
            guard let surfaceId = obj["id"] as? String, !surfaceId.isEmpty else { return [] }
            cachedSurfaces[pluginId]?.removeValue(forKey: surfaceId)
            let msg: [String: Any] = [
                "pv": 1,
                "type": "plugin.ui.remove",
                "plugin": pluginId,
                "id": surfaceId,
            ]
            guard let line = serializeLine(msg) else { return [] }
            return [ViewerMessage(targetFds: nil, payload: Array(line))]

        case "plugin.ui.clear":
            cachedSurfaces.removeValue(forKey: pluginId)
            let msg: [String: Any] = [
                "pv": 1,
                "type": "plugin.ui.clear",
                "plugin": pluginId,
            ]
            guard let line = serializeLine(msg) else { return [] }
            return [ViewerMessage(targetFds: nil, payload: Array(line))]

        case "plugin.input.profile":
            guard manifest.capabilities.contains("input.profile") else { return [] }
            let profileId = (obj["profile_id"] as? String) ?? "default"
            cachedRawProfiles[pluginId, default: [:]][profileId] = obj
            guard let line = encodeProfileLine(
                pluginId: pluginId,
                manifest: manifest,
                raw: obj,
                bundleToContexts: bundleToContexts) else {
                return []
            }
            lastProfileHash["\(pluginId)/\(profileId)"] = String(decoding: line, as: UTF8.self)
            return [ViewerMessage(targetFds: nil, payload: Array(line))]

        case "plugin.input.clear":
            let profileId = obj["profile_id"] as? String
            if let profileId, !profileId.isEmpty {
                cachedRawProfiles[pluginId]?.removeValue(forKey: profileId)
                lastProfileHash.removeValue(forKey: "\(pluginId)/\(profileId)")
            } else {
                cachedRawProfiles.removeValue(forKey: pluginId)
                lastProfileHash = lastProfileHash.filter { !$0.key.hasPrefix("\(pluginId)/") }
            }
            var msg: [String: Any] = [
                "pv": 1,
                "type": "plugin.input.clear",
                "plugin": pluginId,
            ]
            if let profileId, !profileId.isEmpty {
                msg["profile_id"] = profileId
            }
            guard let line = serializeLine(msg) else { return [] }
            return [ViewerMessage(targetFds: nil, payload: Array(line))]

        default:
            return []
        }
    }

    private func reconcilePlugins(subscribedViewers: Int,
                                  now: TimeInterval,
                                  bundleToContexts: [String: Set<Int>]) -> [ViewerMessage] {
        var out: [ViewerMessage] = []

        // Stop any running sidecars that were removed, disabled, or when no viewers are subscribed.
        for (id, mp) in managed {
            let manifest = manifests[id]
            let shouldRun = (manifest != nil) && config.isEnabled(id) && (subscribedViewers > 0) &&
                            !(manifest?.isDeclarativeOnly ?? true)
            if !shouldRun {
                terminateProcess(mp.process)
                managed.removeValue(forKey: id)
                restartBackoff.removeValue(forKey: id)
                for (fd, conn) in connections where conn.authenticatedPluginId == id {
                    Darwin.close(fd)
                    connections.removeValue(forKey: fd)
                }
                statusDirty = true
                out.append(contentsOf: clearPluginState(id))
            }
        }

        // Clear declarative plugins that became disabled or when no viewers remain.
        for pluginId in Array(cachedRawProfiles.keys) where managed[pluginId] == nil {
            let connectedSidecar = connections.values.contains { $0.authenticatedPluginId == pluginId }
            if connectedSidecar { continue }
            let manifest = manifests[pluginId]
            let shouldKeep = (manifest != nil) && config.isEnabled(pluginId) && (subscribedViewers > 0)
            if !shouldKeep {
                statusDirty = true
                out.append(contentsOf: clearPluginState(pluginId))
            }
        }

        guard subscribedViewers > 0 else { return out }

        for id in manifests.keys.sorted() {
            guard let manifest = manifests[id], config.isEnabled(id) else { continue }

            // Declarative-only plugin: synthesize input profile directly from manifest.
            if manifest.isDeclarativeOnly {
                if let profileData = manifest.inputProfileData,
                   cachedRawProfiles[id]?["default"] == nil,
                   let raw = (try? JSONSerialization.jsonObject(with: profileData)) as? [String: Any] {
                    cachedRawProfiles[id, default: [:]]["default"] = raw
                    if let line = encodeProfileLine(
                        pluginId: id,
                        manifest: manifest,
                        raw: raw,
                        bundleToContexts: bundleToContexts) {
                        lastProfileHash["\(id)/default"] = String(decoding: line, as: UTF8.self)
                        out.append(ViewerMessage(targetFds: nil, payload: Array(line)))
                    }
                    statusDirty = true
                }
                continue
            }

            // Managed sidecar process.
            if managed[id] != nil { continue }
            if let backoff = restartBackoff[id], now < backoff.nextAt { continue }
            guard let execURL = manifest.resolvedExecURL else {
                if pluginErrors[id] == nil {
                    pluginErrors[id] = "실행 파일을 찾을 수 없음"
                    statusDirty = true
                }
                continue
            }
            let token = generateTokenHex()
            let proc = Process()
            proc.executableURL = execURL
            if let args = manifest.exec, args.count > 1 {
                proc.arguments = Array(args.dropFirst())
            }
            proc.currentDirectoryURL = manifest.directoryURL
            var env = ProcessInfo.processInfo.environment
            env["MAC_MIRROR_BROKER_SOCK"] = socketURL.path
            env["MAC_MIRROR_PLUGIN_ID"] = id
            env["MAC_MIRROR_PLUGIN_TOKEN"] = token
            env["MAC_MIRROR_PLUGIN_DIR"] = manifest.directoryURL.path
            proc.environment = env
            proc.standardInput = FileHandle.nullDevice
            proc.standardOutput = FileHandle.nullDevice
            proc.standardError = FileHandle.standardError

            do {
                try proc.run()
                let nextDelay = restartBackoff[id]?.delay ?? 1.0
                managed[id] = ManagedProcess(
                    process: proc,
                    token: token,
                    startedAt: now,
                    nextRestartAt: now + nextDelay,
                    backoffSeconds: nextDelay)
                pluginErrors.removeValue(forKey: id)
                statusDirty = true
            } catch {
                pluginErrors[id] = "실행 실패: \(error.localizedDescription)"
                restartBackoff[id] = (now + 5.0, 5.0)
                statusDirty = true
            }
        }
        return out
    }

    private func clearPluginState(_ pluginId: String) -> [ViewerMessage] {
        var out: [ViewerMessage] = []
        if cachedSurfaces.removeValue(forKey: pluginId) != nil {
            let msg: [String: Any] = ["pv": 1, "type": "plugin.ui.clear", "plugin": pluginId]
            if let line = serializeLine(msg) {
                out.append(ViewerMessage(targetFds: nil, payload: Array(line)))
            }
        }
        if cachedRawProfiles.removeValue(forKey: pluginId) != nil {
            lastProfileHash = lastProfileHash.filter { !$0.key.hasPrefix("\(pluginId)/") }
            let msg: [String: Any] = ["pv": 1, "type": "plugin.input.clear", "plugin": pluginId]
            if let line = serializeLine(msg) {
                out.append(ViewerMessage(targetFds: nil, payload: Array(line)))
            }
        }
        return out
    }

    private func encodeProfileLine(pluginId: String,
                                   manifest: PluginManifest,
                                   raw: [String: Any],
                                   bundleToContexts: [String: Set<Int>]) -> Data? {
        var out = raw
        out.removeValue(forKey: "v")
        let matchBundles = (raw["match_bundles"] as? [String]) ?? manifest.matchBundles
        out.removeValue(forKey: "match_bundles")
        out["pv"] = 1
        out["type"] = "plugin.input.profile"
        out["plugin"] = pluginId
        if out["profile_id"] == nil {
            out["profile_id"] = "default"
        }

        let requestedScope = ((out["scope"] as? String) ?? manifest.scope).lowercased()
        let isGlobal = (requestedScope == "global") || matchBundles.contains("*")
        out["scope"] = isGlobal ? "global" : "foreground"

        var resolvedContexts = Set<Int>()
        if !isGlobal {
            for bundle in matchBundles {
                let lower = bundle.lowercased()
                for (seenBundle, ctxs) in bundleToContexts {
                    if seenBundle.lowercased() == lower {
                        resolvedContexts.formUnion(ctxs)
                    }
                }
            }
        }
        out["target_contexts"] = resolvedContexts.sorted()
        return serializeLine(out)
    }

    private func broadcastContextToSidecars(viewerConnected: Bool,
                                            frontBundle: String?,
                                            frontContext: Int,
                                            secure: Bool) {
        let fds = Array(connections.keys)
        for fd in fds {
            guard let conn = connections[fd],
                  let id = conn.authenticatedPluginId,
                  let manifest = manifests[id] else { continue }
            sendContext(to: conn,
                        manifest: manifest,
                        viewerConnected: viewerConnected,
                        frontBundle: frontBundle,
                        frontContext: frontContext,
                        secure: secure)
        }
    }

    private func sendContext(to conn: SidecarConnection,
                             manifest: PluginManifest,
                             viewerConnected: Bool,
                             frontBundle: String?,
                             frontContext: Int,
                             secure: Bool) {
        var msg: [String: Any] = [
            "type": "broker.context",
            "pv": 1,
            "viewer_connected": viewerConnected,
            "secure": secure,
            "front_context": secure ? 0 : frontContext,
        ]
        if !secure && manifest.capabilities.contains("context.frontmost"), let frontBundle {
            msg["front_bundle"] = frontBundle
        }
        guard let line = serializeLine(msg) else { return }
        _ = writeNonBlocking(Array(line), to: conn)
    }

    private func sendJsonLine(_ obj: [String: Any], toPlugin pluginId: String) {
        guard let line = serializeLine(obj),
              let conn = connections.values.first(where: { $0.authenticatedPluginId == pluginId }) else {
            return
        }
        _ = writeNonBlocking(Array(line), to: conn)
    }

    private func writeNonBlocking(_ bytes: [UInt8], to conn: SidecarConnection) -> Bool {
        var offset = 0
        var retries = 0
        while offset < bytes.count {
            let n = bytes.withUnsafeBytes { raw -> Int in
                guard let base = raw.baseAddress else { return -1 }
                return Darwin.send(conn.fd, base.advanced(by: offset), bytes.count - offset, 0)
            }
            if n > 0 {
                offset += n
                retries = 0
                continue
            }
            if n < 0 && errno == EINTR { continue }
            if n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && retries < 2 {
                retries += 1
                var pfd = pollfd(fd: conn.fd, events: Int16(POLLOUT), revents: 0)
                _ = Darwin.poll(&pfd, 1, 2)
                continue
            }
            let now = ProcessInfo.processInfo.systemUptime
            if let firstErr = conn.lastSendErrorAt {
                if now - firstErr > 1.0 {
                    let deadFd = conn.fd
                    Darwin.close(deadFd)
                    connections.removeValue(forKey: deadFd)
                }
            } else {
                conn.lastSendErrorAt = now
            }
            return false
        }
        conn.lastSendErrorAt = nil
        return true
    }

    private func serializeLine(_ obj: [String: Any]) -> Data? {
        guard JSONSerialization.isValidJSONObject(obj),
              let data = try? JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys]),
              data.count + 1 <= maxLineBytes else {
            return nil
        }
        var line = data
        line.append(0x0A)
        return line
    }

    private func terminateProcess(_ proc: Process) {
        if !proc.isRunning { return }
        proc.terminate()
        let deadline = ProcessInfo.processInfo.systemUptime + 0.5
        while proc.isRunning && ProcessInfo.processInfo.systemUptime < deadline {
            usleep(20_000)
        }
        if proc.isRunning {
            _ = Darwin.kill(proc.processIdentifier, SIGKILL)
        }
    }

    private func generateTokenHex() -> String {
        var bytes = [UInt8](repeating: 0, count: 16)
        arc4random_buf(&bytes, bytes.count)
        return bytes.map { String(format: "%02x", $0) }.joined()
    }

    private func flushStatus(force: Bool, now: TimeInterval = ProcessInfo.processInfo.systemUptime) {
        if !force && !statusDirty && now - lastStatusFlushAt < 2.0 { return }
        lastStatusFlushAt = now
        statusDirty = false

        var entries: [PluginStatusEntry] = []
        for id in manifests.keys.sorted() {
            guard let m = manifests[id] else { continue }
            let enabled = config.isEnabled(id)
            let conn = connections.values.first { $0.authenticatedPluginId == id }
            let mp = managed[id]
            let err = pluginErrors[id] ?? ""
            let state: String
            if !enabled {
                state = "disabled"
            } else if !err.isEmpty && conn == nil {
                state = "error"
            } else if conn != nil {
                state = "connected"
            } else if m.isDeclarativeOnly {
                state = lastViewerCount > 0 ? "declarative" : "idle"
            } else if mp != nil {
                state = "starting"
            } else {
                state = "idle"
            }
            entries.append(PluginStatusEntry(
                id: m.id,
                name: m.name,
                version: m.version,
                scope: m.scope,
                enabled: enabled,
                state: state,
                connected: conn != nil,
                pid: mp?.process.processIdentifier ?? 0,
                lastError: err,
                capabilities: m.capabilities,
                description: m.description
            ))
        }
        PluginStore.saveStatus(PluginsStatusSnapshot(
            updated: Int(Date().timeIntervalSince1970),
            plugins: entries))
    }
}
