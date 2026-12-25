import AppKit
import ApplicationServices
import Darwin
import Foundation

struct FreefallConfirmSnapshot: Equatable {
    let summary: String
    let remainingSeconds: Double
    let totalSeconds: Double
}

struct FreefallStatusSnapshot: Equatable {
    let running: Bool
    let confirm: FreefallConfirmSnapshot?
    let label: String?
}

enum FreefallBridgeError: LocalizedError, Equatable {
    case accessibilityDenied
    case notRunning
    case staleConfirmation
    case actionUnavailable(String)

    var errorDescription: String? {
        switch self {
        case .accessibilityDenied:
            return "mac-mirror-helper 또는 freefall-plugin에 손쉬운 사용(Accessibility) 권한이 필요합니다."
        case .notRunning:
            return "Freefall 앱이 실행 중이지 않습니다."
        case .staleConfirmation:
            return "확인 대상이 이미 변경되었거나 닫혔습니다."
        case .actionUnavailable(let msg):
            return msg
        }
    }
}

protocol FreefallAXProvider: AnyObject {
    func pollStatus() -> FreefallStatusSnapshot
    func performConfirmAction(approve: Bool, expectedSummary: String) -> Result<Void, FreefallBridgeError>
}

// Parses Freefall ConfirmPill accessibility label:
//   "Freefall wants to <summary>, <N> seconds"
//   "Freefall wants to <summary>, <N> second"
func parseConfirmLabel(_ text: String) -> FreefallConfirmSnapshot? {
    let prefix = "Freefall wants to "
    guard text.hasPrefix(prefix) else { return nil }
    let body = String(text.dropFirst(prefix.count)).trimmingCharacters(in: .whitespacesAndNewlines)
    guard !body.isEmpty else { return nil }

    var summary = body
    var remaining: Double = 60.0
    if let comma = body.range(of: ", ", options: .backwards) {
        let tail = String(body[comma.upperBound...]).trimmingCharacters(in: .whitespacesAndNewlines)
        let lowerTail = tail.lowercased()
        var numStr: String? = nil
        if lowerTail.hasSuffix(" seconds") {
            numStr = String(tail.dropLast(" seconds".count)).trimmingCharacters(in: .whitespaces)
        } else if lowerTail.hasSuffix(" second") {
            numStr = String(tail.dropLast(" second".count)).trimmingCharacters(in: .whitespaces)
        } else if lowerTail.hasSuffix("s") {
            numStr = String(tail.dropLast(1)).trimmingCharacters(in: .whitespaces)
        }
        if let numStr, let parsed = Double(numStr), parsed.isFinite && parsed >= 0 {
            remaining = parsed
            summary = String(body[..<comma.lowerBound]).trimmingCharacters(in: .whitespacesAndNewlines)
        }
    }
    guard !summary.isEmpty else { return nil }
    let total = max(60.0, remaining)
    return FreefallConfirmSnapshot(summary: summary, remainingSeconds: remaining, totalSeconds: total)
}

final class LiveFreefallAXProvider: FreefallAXProvider {
    private let knownLabels: Set<String> = [
        "Waiting for you",
        "Working",
        "Listening",
        "Thinking",
        "Paused",
    ]

    private struct InspectedNode {
        let element: AXUIElement
        let role: String
        let title: String
        let desc: String
        let value: String
        let actions: [String]
    }

    private func findFreefallPID() -> pid_t? {
        for app in NSWorkspace.shared.runningApplications {
            let bundle = (app.bundleIdentifier ?? "").lowercased()
            let name = (app.localizedName ?? "").lowercased()
            let execName = (app.executableURL?.lastPathComponent ?? "").lowercased()
            if execName.contains("python") { continue }
            if bundle.contains("freefall") || name == "freefall" || execName == "freefall" {
                if app.processIdentifier > 0 {
                    return app.processIdentifier
                }
            }
        }
        return nil
    }

    private func copyStringAttr(_ el: AXUIElement, _ attr: String) -> String {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success,
              let s = ref as? String else {
            return ""
        }
        return s.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private func copyActions(_ el: AXUIElement) -> [String] {
        var arrRef: CFArray?
        guard AXUIElementCopyActionNames(el, &arrRef) == .success,
              let arr = arrRef as? [String] else {
            return []
        }
        return arr
    }

    private func collectNodes(root: AXUIElement, maxNodes: Int = 256, maxDepth: Int = 8) -> [InspectedNode] {
        var out: [InspectedNode] = []
        var queue: [(AXUIElement, Int)] = [(root, 0)]
        var idx = 0
        while idx < queue.count && out.count < maxNodes {
            let (el, depth) = queue[idx]
            idx += 1
            let node = InspectedNode(
                element: el,
                role: copyStringAttr(el, kAXRoleAttribute),
                title: copyStringAttr(el, kAXTitleAttribute),
                desc: copyStringAttr(el, kAXDescriptionAttribute),
                value: copyStringAttr(el, kAXValueAttribute),
                actions: copyActions(el)
            )
            out.append(node)
            if depth >= maxDepth { continue }
            var childrenRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(el, kAXChildrenAttribute as CFString, &childrenRef) == .success,
               let children = childrenRef as? [AXUIElement] {
                for ch in children {
                    if queue.count >= maxNodes { break }
                    queue.append((ch, depth + 1))
                }
            }
        }
        return out
    }

    private func inspectWindows(pid: pid_t) -> (FreefallConfirmSnapshot?, String?, [InspectedNode]) {
        let appEl = AXUIElementCreateApplication(pid)
        var windowsRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(appEl, kAXWindowsAttribute as CFString, &windowsRef) == .success,
              let windows = windowsRef as? [AXUIElement] else {
            return (nil, nil, [])
        }
        var allNodes: [InspectedNode] = []
        var confirm: FreefallConfirmSnapshot? = nil
        var label: String? = nil

        for win in windows {
            let nodes = collectNodes(root: win)
            allNodes.append(contentsOf: nodes)
            var sawApprove = false
            var sawCancel = false
            for n in nodes {
                for candidate in [n.desc, n.title, n.value] where !candidate.isEmpty {
                    if confirm == nil, let parsed = parseConfirmLabel(candidate) {
                        confirm = parsed
                    }
                    if label == nil && knownLabels.contains(candidate) {
                        label = candidate
                    }
                    if candidate.caseInsensitiveCompare("Do it now") == .orderedSame {
                        sawApprove = true
                    }
                    if candidate.caseInsensitiveCompare("Cancel") == .orderedSame {
                        sawCancel = true
                    }
                }
                if n.actions.contains(where: { $0.caseInsensitiveCompare("Do it now") == .orderedSame }) {
                    sawApprove = true
                }
                if n.actions.contains(where: { $0.caseInsensitiveCompare("Cancel") == .orderedSame }) {
                    sawCancel = true
                }
            }
            if confirm == nil && sawApprove && sawCancel {
                let fallbackText = nodes.compactMap { n -> String? in
                    let t = !n.desc.isEmpty ? n.desc : (!n.value.isEmpty ? n.value : n.title)
                    if t.isEmpty || t == "Do it now" || t == "Cancel" { return nil }
                    return t
                }.first ?? "Freefall action pending confirmation"
                confirm = FreefallConfirmSnapshot(summary: fallbackText, remainingSeconds: 60.0, totalSeconds: 60.0)
            }
        }
        return (confirm, label, allNodes)
    }

    func pollStatus() -> FreefallStatusSnapshot {
        guard AXIsProcessTrusted(), let pid = findFreefallPID() else {
            return FreefallStatusSnapshot(running: findFreefallPID() != nil, confirm: nil, label: nil)
        }
        let (confirm, label, _) = inspectWindows(pid: pid)
        return FreefallStatusSnapshot(running: true, confirm: confirm, label: label)
    }

    func performConfirmAction(approve: Bool, expectedSummary: String) -> Result<Void, FreefallBridgeError> {
        guard AXIsProcessTrusted() else { return .failure(.accessibilityDenied) }
        guard let pid = findFreefallPID() else { return .failure(.notRunning) }
        let (confirm, _, nodes) = inspectWindows(pid: pid)
        guard let current = confirm, current.summary == expectedSummary else {
            return .failure(.staleConfirmation)
        }
        let targetName = approve ? "Do it now" : "Cancel"

        // 1. Prefer custom Accessibility action matching "Do it now" / "Cancel"
        for n in nodes {
            if let exactAction = n.actions.first(where: {
                $0.caseInsensitiveCompare(targetName) == .orderedSame
            }) {
                let err = AXUIElementPerformAction(n.element, exactAction as CFString)
                if err == .success {
                    return .success(())
                }
            }
        }
        // 2. Fallback: AXPress on matching AXButton
        for n in nodes where n.role == kAXButtonRole as String {
            let matches = n.title.caseInsensitiveCompare(targetName) == .orderedSame ||
                          n.desc.caseInsensitiveCompare(targetName) == .orderedSame
            if matches {
                let err = AXUIElementPerformAction(n.element, kAXPressAction as CFString)
                if err == .success {
                    return .success(())
                }
            }
        }
        return .failure(.actionUnavailable("'\(targetName)' AX 액션을 찾을 수 없습니다."))
    }
}

final class MockFreefallAXProvider: FreefallAXProvider {
    private let stateFileURL: URL
    private let actionLogURL: URL?
    private let startUptime: TimeInterval
    private var confirmFirstSeen: TimeInterval? = nil
    private var lastSummary: String? = nil

    init(stateFileURL: URL) {
        self.stateFileURL = stateFileURL
        self.startUptime = ProcessInfo.processInfo.systemUptime
        if let data = try? Data(contentsOf: stateFileURL),
           let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
           let logPath = obj["action_log"] as? String, !logPath.isEmpty {
            self.actionLogURL = URL(fileURLWithPath: logPath)
        } else {
            self.actionLogURL = nil
        }
    }

    private func loadObject() -> [String: Any]? {
        guard let data = try? Data(contentsOf: stateFileURL),
              let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
            return nil
        }
        return obj
    }

    func pollStatus() -> FreefallStatusSnapshot {
        guard let obj = loadObject() else {
            return FreefallStatusSnapshot(running: false, confirm: nil, label: nil)
        }
        let running = (obj["running"] as? Bool) ?? true
        let label = obj["label"] as? String
        var confirm: FreefallConfirmSnapshot? = nil
        if let c = obj["confirm"] as? [String: Any],
           let summary = c["summary"] as? String, !summary.isEmpty {
            let rem = (c["remaining_s"] as? Double) ?? Double((c["remaining_s"] as? Int) ?? 60)
            let tot = (c["total_s"] as? Double) ?? Double((c["total_s"] as? Int) ?? 60)
            confirm = FreefallConfirmSnapshot(summary: summary, remainingSeconds: rem, totalSeconds: tot)
            if lastSummary != summary {
                lastSummary = summary
                confirmFirstSeen = ProcessInfo.processInfo.systemUptime
            }
        } else {
            lastSummary = nil
            confirmFirstSeen = nil
        }
        return FreefallStatusSnapshot(running: running, confirm: confirm, label: label)
    }

    func performConfirmAction(approve: Bool, expectedSummary: String) -> Result<Void, FreefallBridgeError> {
        let current = pollStatus()
        guard let c = current.confirm, c.summary == expectedSummary else {
            record(approve: approve, expected: expectedSummary, outcome: "stale_rejected")
            return .failure(.staleConfirmation)
        }
        let now = ProcessInfo.processInfo.systemUptime
        let elapsed = confirmFirstSeen.map { now - $0 } ?? 0
        if approve && elapsed < 0.50 {
            record(approve: true, expected: expectedSummary, outcome: "rejected_too_early")
            return .failure(.actionUnavailable("too early (< 0.5s)"))
        }
        record(approve: approve, expected: expectedSummary, outcome: "ok")
        // Clear mock confirm after successful action (matching real Freefall pill closing).
        if var obj = loadObject() {
            obj.removeValue(forKey: "confirm")
            obj["label"] = approve ? "Working" : "Listening"
            if let encoded = try? JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys]) {
                try? encoded.write(to: stateFileURL, options: .atomic)
            }
        }
        return .success(())
    }

    private func record(approve: Bool, expected: String, outcome: String) {
        guard let logURL = actionLogURL else { return }
        let now = ProcessInfo.processInfo.systemUptime
        let elapsed = confirmFirstSeen.map { now - $0 } ?? 0
        let entry: [String: Any] = [
            "action": approve ? "approve" : "cancel",
            "expected_summary": expected,
            "outcome": outcome,
            "elapsed_s": elapsed,
            "since_start_s": now - startUptime,
        ]
        guard var line = try? JSONSerialization.data(withJSONObject: entry, options: [.sortedKeys]) else { return }
        line.append(0x0A)
        if FileManager.default.fileExists(atPath: logURL.path),
           let fh = try? FileHandle(forWritingTo: logURL) {
            fh.seekToEndOfFile()
            fh.write(line)
            try? fh.close()
        } else {
            try? line.write(to: logURL, options: .atomic)
        }
    }
}

final class ConfirmBridgeController {
    let settleSeconds: TimeInterval

    private struct PendingApprove {
        let confirmId: String
        let summary: String
        let executeAt: TimeInterval
    }

    private var seq: Int = 0
    private var activeConfirmId: String? = nil
    private var activeSummary: String? = nil
    private var firstSeenUptime: TimeInterval = 0
    private var lastCardRefreshAt: TimeInterval = 0
    private var pendingApprove: PendingApprove? = nil
    private var lastBadgeText: String? = nil
    private var lastBadgeColor: String? = nil

    init(settleSeconds: TimeInterval = 0.52) {
        self.settleSeconds = settleSeconds
    }

    func tick(now: TimeInterval,
              secure: Bool,
              viewerConnected: Bool,
              provider: FreefallAXProvider) -> [[String: Any]] {
        var out: [[String: Any]] = []

        if !viewerConnected {
            pendingApprove = nil
            out.append(contentsOf: clearActiveConfirm())
            out.append(contentsOf: clearBadge())
            return out
        }

        let status = provider.pollStatus()

        if let c = status.confirm, status.running {
            if activeSummary != c.summary {
                // Cancel any deferred approval from an older confirmation prompt!
                pendingApprove = nil
                out.append(contentsOf: clearActiveConfirm())
                seq += 1
                let cid = "confirm-\(seq)"
                activeConfirmId = cid
                activeSummary = c.summary
                firstSeenUptime = now
                lastCardRefreshAt = now
                out.append(makeConfirmCard(id: cid, confirm: c))
            } else if let cid = activeConfirmId, now - lastCardRefreshAt >= 5.0 {
                lastCardRefreshAt = now
                out.append(makeConfirmCard(id: cid, confirm: c))
            }
        } else {
            pendingApprove = nil
            out.append(contentsOf: clearActiveConfirm())
        }

        if let pending = pendingApprove {
            if secure {
                pendingApprove = nil
                out.append(makeToast(title: "보안 입력 중 승인 취소됨", severity: "info"))
            } else if now >= pending.executeAt {
                pendingApprove = nil
                guard activeConfirmId == pending.confirmId, activeSummary == pending.summary else {
                    out.append(makeToast(title: "확인 요청이 변경되어 승인을 중단했습니다", severity: "warn"))
                    return out
                }
                let result = provider.performConfirmAction(approve: true, expectedSummary: pending.summary)
                switch result {
                case .success:
                    out.append(contentsOf: clearActiveConfirm())
                case .failure(let err):
                    out.append(makeToast(title: err.localizedDescription, severity: "warn"))
                }
            }
        }

        if status.running, status.confirm == nil, let lbl = status.label, !lbl.isEmpty {
            let color = badgeColorHex(for: lbl)
            if lastBadgeText != lbl || lastBadgeColor != color {
                lastBadgeText = lbl
                lastBadgeColor = color
                out.append([
                    "type": "plugin.ui.upsert",
                    "id": "freefall-status",
                    "surface": "badge",
                    "anchor": "top_right",
                    "title": "Freefall · \(lbl)",
                    "dot_color": color,
                ])
            }
        } else if status.running && status.confirm != nil {
            if lastBadgeText != "Waiting for you" {
                lastBadgeText = "Waiting for you"
                lastBadgeColor = "#F59E0B"
                out.append([
                    "type": "plugin.ui.upsert",
                    "id": "freefall-status",
                    "surface": "badge",
                    "anchor": "top_right",
                    "title": "Freefall · Waiting for you",
                    "dot_color": "#F59E0B",
                ])
            }
        } else {
            out.append(contentsOf: clearBadge())
        }

        return out
    }

    func handleEvent(kind: String,
                     surfaceId: String,
                     actionId: String,
                     now: TimeInterval,
                     secure: Bool,
                     provider: FreefallAXProvider) -> [[String: Any]] {
        if secure { return [] }
        guard kind == "action" || kind == "hotkey" else { return [] }
        guard let cid = activeConfirmId, let summary = activeSummary else { return [] }
        if !surfaceId.isEmpty && surfaceId != cid {
            return []
        }

        if actionId == "cancel" {
            pendingApprove = nil
            let res = provider.performConfirmAction(approve: false, expectedSummary: summary)
            switch res {
            case .success:
                return clearActiveConfirm()
            case .failure(let err):
                return [makeToast(title: err.localizedDescription, severity: "warn")]
            }
        }

        if actionId == "approve" {
            let elapsed = now - firstSeenUptime
            if elapsed < settleSeconds {
                let targetTime = firstSeenUptime + settleSeconds
                pendingApprove = PendingApprove(confirmId: cid, summary: summary, executeAt: targetTime)
                return []
            }
            let res = provider.performConfirmAction(approve: true, expectedSummary: summary)
            switch res {
            case .success:
                return clearActiveConfirm()
            case .failure(let err):
                return [makeToast(title: err.localizedDescription, severity: "warn")]
            }
        }

        return []
    }

    private func clearActiveConfirm() -> [[String: Any]] {
        guard let cid = activeConfirmId else { return [] }
        activeConfirmId = nil
        activeSummary = nil
        return [["type": "plugin.ui.remove", "id": cid]]
    }

    private func clearBadge() -> [[String: Any]] {
        guard lastBadgeText != nil else { return [] }
        lastBadgeText = nil
        lastBadgeColor = nil
        return [["type": "plugin.ui.remove", "id": "freefall-status"]]
    }

    private func badgeColorHex(for label: String) -> String {
        switch label {
        case "Waiting for you": return "#F59E0B"
        case "Working": return "#38BDF8"
        case "Listening": return "#22C55E"
        case "Thinking": return "#A78BFA"
        default: return "#94A3B8"
        }
    }

    private func makeConfirmCard(id: String, confirm: FreefallConfirmSnapshot) -> [String: Any] {
        return [
            "type": "plugin.ui.upsert",
            "id": id,
            "surface": "card",
            "anchor": "top_center",
            "severity": "warn",
            "title": "Freefall 확인 필요",
            "body": confirm.summary,
            "remaining_ms": Int(max(0, confirm.remainingSeconds * 1000.0)),
            "total_ms": Int(max(1000, confirm.totalSeconds * 1000.0)),
            "capture_shortcuts": true,
            "actions": [
                ["id": "approve", "label": "Do it now", "shortcut": "Enter", "style": "primary"],
                ["id": "cancel", "label": "Cancel", "shortcut": "Esc", "style": "danger"],
            ],
        ]
    }

    private func makeToast(title: String, severity: String) -> [String: Any] {
        return [
            "type": "plugin.ui.upsert",
            "id": "freefall-toast",
            "surface": "toast",
            "severity": severity,
            "title": title,
            "ttl_ms": 3500,
        ]
    }
}

private final class SelfTestProvider: FreefallAXProvider {
    var status = FreefallStatusSnapshot(running: true, confirm: nil, label: "Listening")
    var actions: [(Bool, String)] = []

    func pollStatus() -> FreefallStatusSnapshot { status }
    func performConfirmAction(approve: Bool, expectedSummary: String) -> Result<Void, FreefallBridgeError> {
        guard status.confirm?.summary == expectedSummary else { return .failure(.staleConfirmation) }
        actions.append((approve, expectedSummary))
        status = FreefallStatusSnapshot(running: true, confirm: nil, label: approve ? "Working" : "Listening")
        return .success(())
    }
}

func runSelfTest() -> Bool {
    guard let parsed = parseConfirmLabel("Freefall wants to press cmd+q, 58 seconds"),
          parsed.summary == "press cmd+q",
          abs(parsed.remainingSeconds - 58.0) < 0.01 else {
        fputs("SelfTest failed: parseConfirmLabel\n", stderr)
        return false
    }

    let prov = SelfTestProvider()
    let ctrl = ConfirmBridgeController(settleSeconds: 0.52)

    prov.status = FreefallStatusSnapshot(
        running: true,
        confirm: FreefallConfirmSnapshot(summary: "press cmd+q", remainingSeconds: 60, totalSeconds: 60),
        label: "Waiting for you")
    let appear = ctrl.tick(now: 10.0, secure: false, viewerConnected: true, provider: prov)
    guard let card = appear.first(where: { ($0["surface"] as? String) == "card" }),
          let cid = card["id"] as? String else {
        fputs("SelfTest failed: confirm card not emitted\n", stderr)
        return false
    }

    // Early approval at +0.10s must defer until +0.52s
    _ = ctrl.handleEvent(kind: "action", surfaceId: cid, actionId: "approve", now: 10.10, secure: false, provider: prov)
    guard prov.actions.isEmpty else {
        fputs("SelfTest failed: early approval executed immediately\n", stderr)
        return false
    }
    _ = ctrl.tick(now: 10.45, secure: false, viewerConnected: true, provider: prov)
    guard prov.actions.isEmpty else {
        fputs("SelfTest failed: approval executed before settle deadline\n", stderr)
        return false
    }
    let settled = ctrl.tick(now: 10.55, secure: false, viewerConnected: true, provider: prov)
    guard prov.actions.count == 1, prov.actions[0].0 == true,
          settled.contains(where: { ($0["type"] as? String) == "plugin.ui.remove" }) else {
        fputs("SelfTest failed: approval did not fire after settle deadline\n", stderr)
        return false
    }

    // Summary change must cancel pending deferred approval
    prov.status = FreefallStatusSnapshot(
        running: true,
        confirm: FreefallConfirmSnapshot(summary: "press cmd+w", remainingSeconds: 60, totalSeconds: 60),
        label: "Waiting for you")
    let m2 = ctrl.tick(now: 20.0, secure: false, viewerConnected: true, provider: prov)
    let cid2 = (m2.first(where: { ($0["surface"] as? String) == "card" })?["id"] as? String) ?? ""
    _ = ctrl.handleEvent(kind: "action", surfaceId: cid2, actionId: "approve", now: 20.1, secure: false, provider: prov)
    prov.status = FreefallStatusSnapshot(
        running: true,
        confirm: FreefallConfirmSnapshot(summary: "delete file", remainingSeconds: 60, totalSeconds: 60),
        label: "Waiting for you")
    _ = ctrl.tick(now: 20.3, secure: false, viewerConnected: true, provider: prov)
    _ = ctrl.tick(now: 21.0, secure: false, viewerConnected: true, provider: prov)
    guard prov.actions.count == 1 else {
        fputs("SelfTest failed: stale approval fired after summary changed\n", stderr)
        return false
    }

    // Cancel must run immediately even before 0.52s
    let cid3 = "confirm-3"
    _ = ctrl.handleEvent(kind: "action", surfaceId: cid3, actionId: "cancel", now: 21.01, secure: false, provider: prov)
    guard prov.actions.count == 2, prov.actions[1].0 == false else {
        fputs("SelfTest failed: cancel did not execute immediately\n", stderr)
        return false
    }

    // Secure input must block actions
    prov.status = FreefallStatusSnapshot(
        running: true,
        confirm: FreefallConfirmSnapshot(summary: "press cmd+q", remainingSeconds: 60, totalSeconds: 60),
        label: "Waiting for you")
    let m4 = ctrl.tick(now: 30.0, secure: true, viewerConnected: true, provider: prov)
    let cid4 = (m4.first(where: { ($0["surface"] as? String) == "card" })?["id"] as? String) ?? ""
    _ = ctrl.handleEvent(kind: "action", surfaceId: cid4, actionId: "approve", now: 31.0, secure: true, provider: prov)
    guard prov.actions.count == 2 else {
        fputs("SelfTest failed: secure input did not block approval\n", stderr)
        return false
    }

    return true
}

func connectBrokerSocket(path: String) -> Int32 {
    let pathBytes = Array(path.utf8)
    guard pathBytes.count < MemoryLayout.size(ofValue: sockaddr_un().sun_path) else {
        return -1
    }
    let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return -1 }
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
    let rc = withUnsafePointer(to: &addr) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
        }
    }
    if rc != 0 {
        Darwin.close(fd)
        return -1
    }
    let flags = Darwin.fcntl(fd, F_GETFL, 0)
    if flags >= 0 {
        _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK)
    }
    return fd
}

func sendJson(_ obj: [String: Any], fd: Int32) -> Bool {
    guard JSONSerialization.isValidJSONObject(obj),
          var data = try? JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys]) else {
        return false
    }
    data.append(0x0A)
    let bytes = Array(data)
    var offset = 0
    while offset < bytes.count {
        let n = bytes.withUnsafeBytes { raw -> Int in
            guard let base = raw.baseAddress else { return -1 }
            return Darwin.send(fd, base.advanced(by: offset), bytes.count - offset, 0)
        }
        if n > 0 {
            offset += n
            continue
        }
        if n < 0 && errno == EINTR { continue }
        if n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) {
            var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
            _ = Darwin.poll(&pfd, 1, 50)
            continue
        }
        return false
    }
    return true
}

// Parse CLI args
let args = CommandLine.arguments
if args.contains("--self-test") {
    let ok = runSelfTest()
    print(ok ? "FreefallPluginSelfTest: PASSED" : "FreefallPluginSelfTest: FAILED")
    exit(ok ? 0 : 1)
}

var mockScenarioPath: String? = nil
var socketOverride: String? = nil
var i = 1
while i < args.count {
    if args[i] == "--mock-scenario" && i + 1 < args.count {
        mockScenarioPath = args[i + 1]
        i += 1
    } else if args[i] == "--socket" && i + 1 < args.count {
        socketOverride = args[i + 1]
        i += 1
    }
    i += 1
}

let env = ProcessInfo.processInfo.environment
let brokerSock = socketOverride ?? env["MAC_MIRROR_BROKER_SOCK"] ?? ""
let pluginId = env["MAC_MIRROR_PLUGIN_ID"] ?? "freefall"
let token = env["MAC_MIRROR_PLUGIN_TOKEN"] ?? ""
guard !brokerSock.isEmpty else {
    fputs("freefall-plugin: missing MAC_MIRROR_BROKER_SOCK\n", stderr)
    exit(2)
}

let provider: FreefallAXProvider = {
    if let path = mockScenarioPath {
        return MockFreefallAXProvider(stateFileURL: URL(fileURLWithPath: path))
    }
    return LiveFreefallAXProvider()
}()

var running = true
signal(SIGPIPE, SIG_IGN)
signal(SIGTERM, SIG_IGN)
signal(SIGINT, SIG_IGN)
let sigQueue = DispatchQueue.global(qos: .userInteractive)
var sigSources: [DispatchSourceSignal] = []
for sig in [SIGTERM, SIGINT] {
    let src = DispatchSource.makeSignalSource(signal: sig, queue: sigQueue)
    src.setEventHandler {
        running = false
    }
    src.resume()
    sigSources.append(src)
}

let fd = connectBrokerSocket(path: brokerSock)
guard fd >= 0 else {
    fputs("freefall-plugin: failed to connect to \(brokerSock)\n", stderr)
    exit(1)
}
defer { Darwin.close(fd) }

guard sendJson([
    "type": "sidecar.hello",
    "pv": 1,
    "plugin": pluginId,
    "token": token,
], fd: fd) else {
    exit(1)
}

let controller = ConfirmBridgeController(settleSeconds: 0.52)
var readBuf = Data()
var recvScratch = [UInt8](repeating: 0, count: 8192)
var viewerConnected = true
var secureActive = false

while running {
    var closed = false
    while true {
        let n = Darwin.recv(fd, &recvScratch, recvScratch.count, MSG_DONTWAIT)
        if n > 0 {
            readBuf.append(contentsOf: recvScratch[0..<n])
            while let nl = readBuf.firstIndex(of: 0x0A) {
                let lineData = readBuf.subdata(in: readBuf.startIndex..<nl)
                readBuf.removeSubrange(readBuf.startIndex...nl)
                guard !lineData.isEmpty,
                      let obj = (try? JSONSerialization.jsonObject(with: lineData)) as? [String: Any],
                      let type = obj["type"] as? String else {
                    continue
                }
                if type == "broker.context" {
                    viewerConnected = (obj["viewer_connected"] as? Bool) ?? true
                    secureActive = (obj["secure"] as? Bool) ?? false
                } else if type == "plugin.event" {
                    let kind = (obj["kind"] as? String) ?? "action"
                    let sid = (obj["surface_id"] as? String) ?? ""
                    let aid = (obj["action_id"] as? String) ?? ""
                    let replies = controller.handleEvent(
                        kind: kind,
                        surfaceId: sid,
                        actionId: aid,
                        now: ProcessInfo.processInfo.systemUptime,
                        secure: secureActive,
                        provider: provider)
                    for r in replies {
                        if !sendJson(r, fd: fd) { closed = true; break }
                    }
                }
            }
            if n < recvScratch.count { break }
        } else if n == 0 {
            closed = true
            break
        } else {
            if errno == EINTR { continue }
            if errno != EAGAIN && errno != EWOULDBLOCK { closed = true }
            break
        }
    }
    if closed { break }

    let updates = controller.tick(
        now: ProcessInfo.processInfo.systemUptime,
        secure: secureActive,
        viewerConnected: viewerConnected,
        provider: provider)
    for msg in updates {
        if !sendJson(msg, fd: fd) { closed = true; break }
    }
    if closed { break }

    var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
    _ = Darwin.poll(&pfd, 1, 25)
}
