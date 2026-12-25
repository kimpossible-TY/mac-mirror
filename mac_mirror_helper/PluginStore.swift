import Darwin
import Foundation

struct PluginManifest: Equatable {
    let id: String
    let name: String
    let version: String
    let description: String
    let scope: String  // "global" | "foreground"
    let matchBundles: [String]
    let exec: [String]?
    let capabilities: [String]
    let allowAttach: Bool
    let inputProfileData: Data?
    let directoryURL: URL
    let resolvedExecURL: URL?

    var isDeclarativeOnly: Bool {
        exec == nil || exec?.isEmpty == true
    }

    var scopeLabel: String {
        scope == "global" ? "전역" : "앱 전용"
    }
}

struct PluginsConfig: Codable, Equatable {
    var enabled: [String: Bool] = [:]

    func isEnabled(_ id: String) -> Bool {
        enabled[id] ?? false
    }
}

struct PluginStatusEntry: Codable, Equatable, Identifiable {
    var id: String
    var name: String
    var version: String
    var scope: String
    var enabled: Bool
    var state: String  // "disabled" | "idle" | "starting" | "connected" | "declarative" | "error"
    var connected: Bool
    var pid: Int32
    var lastError: String
    var capabilities: [String]
    var description: String

    var stateLabel: String {
        switch state {
        case "connected": return "연결됨"
        case "starting": return "실행 중"
        case "declarative": return "활성 (선언형)"
        case "idle": return "대기 중"
        case "error": return "오류"
        default: return "꺼짐"
        }
    }
}

struct PluginsStatusSnapshot: Codable, Equatable {
    var updated: Int = 0
    var plugins: [PluginStatusEntry] = []
}

enum PluginStore {
    static let files = FileManager.default
    static let maxManifestBytes = 65_536
    static let maxSunPathBytes = 102

    static let home: URL = {
        let env = ProcessInfo.processInfo.environment
        if let path = env["MAC_MIRROR_PLUGIN_HOME"], path.hasPrefix("/") {
            return URL(fileURLWithPath: path, isDirectory: true)
        }
        if let path = env["MAC_MIRROR_LEARNING_HOME"], path.hasPrefix("/") {
            return URL(fileURLWithPath: path, isDirectory: true)
        }
        return files.homeDirectoryForCurrentUser.appendingPathComponent(
            "Library/Application Support/mac-mirror", isDirectory: true)
    }()

    static let pluginsDir = home.appendingPathComponent("plugins", isDirectory: true)
    static let configFile = home.appendingPathComponent("plugins-config.json")
    static let statusFile = home.appendingPathComponent("plugins-status.json")

    static var socketURL: URL {
        let env = ProcessInfo.processInfo.environment
        if let override = env["MAC_MIRROR_PLUGIN_SOCK"], override.hasPrefix("/") {
            return URL(fileURLWithPath: override)
        }
        let preferred = home.appendingPathComponent("run/plugin-broker.sock")
        if preferred.path.utf8.count <= maxSunPathBytes {
            return preferred
        }
        let uid = Darwin.getuid()
        return URL(fileURLWithPath: "/tmp/mac-mirror-pb-\(uid)/pb.sock")
    }

    static func isValidPluginId(_ id: String) -> Bool {
        let bytes = Array(id.utf8)
        guard !bytes.isEmpty && bytes.count <= 32 else { return false }
        let first = bytes[0]
        guard (first >= 0x61 && first <= 0x7A) || (first >= 0x30 && first <= 0x39) else { return false }
        for b in bytes {
            let ok = (b >= 0x61 && b <= 0x7A) || (b >= 0x30 && b <= 0x39) || b == 0x5F || b == 0x2D
            if !ok { return false }
        }
        return true
    }

    static func ensurePrivateDir(_ url: URL) throws {
        try files.createDirectory(
            at: url,
            withIntermediateDirectories: true,
            attributes: [.posixPermissions: 0o700])
        try? files.setAttributes([.posixPermissions: 0o700], ofItemAtPath: url.path)
    }

    static func writeAtomic(_ data: Data, to url: URL) throws {
        try ensurePrivateDir(url.deletingLastPathComponent())
        try data.write(to: url, options: .atomic)
        try files.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
    }

    static func readRegularFile(_ url: URL, limit: Int = maxManifestBytes) -> Data? {
        var clean = url
        clean.removeAllCachedResourceValues()
        guard let vals = try? clean.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .fileSizeKey]),
              vals.isRegularFile == true,
              vals.isSymbolicLink != true,
              let size = vals.fileSize,
              size >= 0 && size <= limit else {
            return nil
        }
        guard let data = try? Data(contentsOf: url), data.count == size else {
            return nil
        }
        return data
    }

    static func loadConfig() -> PluginsConfig {
        guard let data = readRegularFile(configFile, limit: 65_536),
              let cfg = try? JSONDecoder().decode(PluginsConfig.self, from: data) else {
            return PluginsConfig()
        }
        return cfg
    }

    static func saveConfig(_ cfg: PluginsConfig) throws {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(cfg)
        try writeAtomic(data, to: configFile)
    }

    static func setEnabled(_ id: String, enabled: Bool) throws {
        guard isValidPluginId(id) else {
            throw NSError(domain: "mac-mirror.plugin", code: 1,
                          userInfo: [NSLocalizedDescriptionKey: "잘못된 플러그인 ID: \(id)"])
        }
        var cfg = loadConfig()
        cfg.enabled[id] = enabled
        try saveConfig(cfg)
    }

    static func loadStatus() -> PluginsStatusSnapshot? {
        guard let data = readRegularFile(statusFile, limit: 262_144),
              let snap = try? JSONDecoder().decode(PluginsStatusSnapshot.self, from: data) else {
            return nil
        }
        return snap
    }

    static func saveStatus(_ snap: PluginsStatusSnapshot) {
        let enc = JSONEncoder()
        enc.outputFormatting = [.sortedKeys, .withoutEscapingSlashes]
        guard let data = try? enc.encode(snap) else { return }
        try? writeAtomic(data, to: statusFile)
    }

    private static func resolveExecutable(exec: [String], in dir: URL) -> URL? {
        guard let cmd = exec.first, !cmd.isEmpty, !cmd.utf8.contains(0) else { return nil }
        let basePath = dir.standardizedFileURL.resolvingSymlinksInPath().path
        let candidate: URL
        if cmd.hasPrefix("/") {
            candidate = URL(fileURLWithPath: cmd).standardizedFileURL.resolvingSymlinksInPath()
        } else {
            if cmd.split(separator: "/").contains("..") {
                return nil
            }
            candidate = dir.appendingPathComponent(cmd).standardizedFileURL.resolvingSymlinksInPath()
            guard candidate.path.hasPrefix(basePath + "/") else {
                return nil
            }
        }
        var isDir: ObjCBool = false
        guard files.fileExists(atPath: candidate.path, isDirectory: &isDir),
              !isDir.boolValue,
              files.isExecutableFile(atPath: candidate.path) else {
            return nil
        }
        return candidate
    }

    static func discoverPlugins() -> [PluginManifest] {
        guard let entries = try? files.contentsOfDirectory(
            at: pluginsDir,
            includingPropertiesForKeys: [.isDirectoryKey, .isSymbolicLinkKey],
            options: [.skipsHiddenFiles]) else {
            return []
        }

        var result: [PluginManifest] = []
        var seenIds = Set<String>()
        for entry in entries.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
            var isDir: ObjCBool = false
            guard files.fileExists(atPath: entry.path, isDirectory: &isDir), isDir.boolValue else {
                continue
            }
            let manifestURL = entry.appendingPathComponent("manifest.json")
            guard let raw = readRegularFile(manifestURL, limit: maxManifestBytes),
                  let obj = (try? JSONSerialization.jsonObject(with: raw)) as? [String: Any] else {
                continue
            }
            guard let id = obj["id"] as? String,
                  isValidPluginId(id),
                  id == entry.lastPathComponent || !seenIds.contains(id),
                  !seenIds.contains(id) else {
                continue
            }
            let scope = ((obj["scope"] as? String) ?? "foreground").lowercased()
            guard scope == "global" || scope == "foreground" else {
                continue
            }
            let name = (obj["name"] as? String) ?? id
            let version = (obj["version"] as? String) ?? "1.0.0"
            let description = (obj["description"] as? String) ?? ""
            let matchBundles = (obj["match_bundles"] as? [String]) ?? []
            let capabilities = (obj["capabilities"] as? [String]) ?? []
            let allowAttach = (obj["allow_attach"] as? Bool) ?? false

            let execArr = obj["exec"] as? [String]
            var resolvedExec: URL? = nil
            if let execArr, !execArr.isEmpty {
                resolvedExec = resolveExecutable(exec: execArr, in: entry)
            }

            var inputProfileData: Data? = nil
            if let ip = obj["input_profile"] as? [String: Any] {
                inputProfileData = try? JSONSerialization.data(withJSONObject: ip, options: [.sortedKeys])
            }

            seenIds.insert(id)
            result.append(PluginManifest(
                id: id,
                name: name,
                version: version,
                description: description,
                scope: scope,
                matchBundles: matchBundles,
                exec: execArr,
                capabilities: capabilities,
                allowAttach: allowAttach,
                inputProfileData: inputProfileData,
                directoryURL: entry.standardizedFileURL.resolvingSymlinksInPath(),
                resolvedExecURL: resolvedExec
            ))
        }
        return result
    }
}
