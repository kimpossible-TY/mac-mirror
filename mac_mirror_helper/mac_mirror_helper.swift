import AppKit
import ApplicationServices
import Carbon
import Darwin
import Foundation

// mac-mirror-helper: Lightweight macOS Accessibility & Input Source side-channel daemon.
//
// Exposes ONLY non-sensitive metadata (caret rect, input box rect, editable/secure flags,
// font name/size, and active input language "ko"/"en") as newline-delimited JSON over TCP
// (default port 5901) so mac-mirror-viewer.exe can align its Magic Text Overlay with
// pixel accuracy and automatically suppress local echo in password fields.
//
// Privacy guarantee: NEVER reads or transmits AXValue or typed text content.

struct RectPayload: Equatable {
    var x: Double = 0
    var y: Double = 0
    var w: Double = 0
    var h: Double = 0
    var valid: Bool = false
}

struct TextContextSnapshot: Equatable {
    var editable: Bool = false
    var secure: Bool = false
    var multiline: Bool = false
    var hasSelection: Bool = false
    var role: String = ""
    var lang: String = "en"
    var screenW: Double = 0
    var screenH: Double = 0
    var scale: Double = 1.0
    var caret: RectPayload = RectPayload()
    var box: RectPayload = RectPayload()
    var fontSize: Double = 0
    var fontFamily: String = ""

    func toJsonLine() -> String {
        func esc(_ s: String) -> String {
            var out = ""
            out.reserveCapacity(s.count)
            for scalar in s.unicodeScalars {
                switch scalar {
                case "\"": out += "\\\""
                case "\\": out += "\\\\"
                case "\n": out += "\\n"
                case "\r": out += "\\r"
                case "\t": out += "\\t"
                default:
                    if scalar.value >= 0x20 {
                        out.unicodeScalars.append(scalar)
                    }
                }
            }
            return out
        }

        func fmt(_ v: Double) -> String {
            if !v.isFinite { return "0" }
            return String(format: "%.1f", v)
        }

        return "{"
            + "\"v\":1,"
            + "\"editable\":\(editable ? "true" : "false"),"
            + "\"secure\":\(secure ? "true" : "false"),"
            + "\"multiline\":\(multiline ? "true" : "false"),"
            + "\"has_selection\":\(hasSelection ? "true" : "false"),"
            + "\"role\":\"\(esc(role))\","
            + "\"lang\":\"\(esc(lang))\","
            + "\"screen_w\":\(fmt(screenW)),"
            + "\"screen_h\":\(fmt(screenH)),"
            + "\"scale\":\(String(format: "%.2f", scale)),"
            + "\"caret\":{\"x\":\(fmt(caret.x)),\"y\":\(fmt(caret.y)),\"w\":\(fmt(caret.w)),\"h\":\(fmt(caret.h)),\"valid\":\(caret.valid ? "true" : "false")},"
            + "\"box\":{\"x\":\(fmt(box.x)),\"y\":\(fmt(box.y)),\"w\":\(fmt(box.w)),\"h\":\(fmt(box.h)),\"valid\":\(box.valid ? "true" : "false")},"
            + "\"font_size\":\(fmt(fontSize)),"
            + "\"font_family\":\"\(esc(fontFamily))\""
            + "}\n"
    }
}

final class AccessibilityInspector {
    private let systemWide = AXUIElementCreateSystemWide()
    private let editableRoles: Set<String> = [
        "AXTextField",
        "AXTextArea",
        "AXComboBox",
        "AXSearchField",
    ]

    func captureSnapshot() -> TextContextSnapshot {
        var snap = TextContextSnapshot()

        // Main display logical bounds (matches AX coordinate space, top-left origin)
        let mainDisplay = CGMainDisplayID()
        let displayBounds = CGDisplayBounds(mainDisplay)
        snap.screenW = Double(displayBounds.width)
        snap.screenH = Double(displayBounds.height)
        if let mainScreen = NSScreen.screens.first {
            snap.scale = Double(mainScreen.backingScaleFactor)
        } else {
            snap.scale = 1.0
        }

        // Active macOS input source ("ko" vs "en")
        snap.lang = queryInputLanguage()

        // macOS global Secure Event Input catches sudo, Keychain, and browser password fields
        let globalSecure = IsSecureEventInputEnabled()
        if globalSecure {
            snap.secure = true
            snap.editable = false
            snap.role = "SecureEventInput"
            return snap
        }

        guard AXIsProcessTrusted() else {
            return snap
        }

        var focusedRef: CFTypeRef?
        let focusedErr = AXUIElementCopyAttributeValue(
            systemWide, kAXFocusedUIElementAttribute as CFString, &focusedRef)
        guard focusedErr == .success, let rawFocused = focusedRef else {
            return snap
        }
        let el = rawFocused as! AXUIElement

        let role = copyStringAttr(el, kAXRoleAttribute) ?? ""
        let subrole = copyStringAttr(el, kAXSubroleAttribute) ?? ""
        snap.role = role

        if role == "AXSecureTextField" || subrole == "AXSecureTextField" {
            snap.secure = true
            snap.editable = false
            return snap
        }

        var valueSettable = DarwinBoolean(false)
        let settableErr = AXUIElementIsAttributeSettable(el, kAXValueAttribute as CFString, &valueSettable)
        let isSettableValue = (settableErr == .success && valueSettable.boolValue)

        var rangeSettable = DarwinBoolean(false)
        let rangeErr = AXUIElementIsAttributeSettable(el, kAXSelectedTextRangeAttribute as CFString, &rangeSettable)
        let isSettableRange = (rangeErr == .success && rangeSettable.boolValue)

        let editable = editableRoles.contains(role) || isSettableValue || (role == "AXWebArea" && isSettableRange)
        snap.editable = editable
        if !editable {
            return snap
        }

        // Element bounding box
        if let pos = copyPointAttr(el, kAXPositionAttribute),
           let sz = copySizeAttr(el, kAXSizeAttribute),
           sz.width > 2, sz.height > 2 {
            snap.box = RectPayload(
                x: Double(pos.x),
                y: Double(pos.y),
                w: Double(sz.width),
                h: Double(sz.height),
                valid: true)
        }
        snap.multiline = (role == "AXTextArea") || (snap.box.valid && snap.box.h > 46.0)

        // Selected text range & caret bounds
        if let selRange = copyRangeAttr(el, kAXSelectedTextRangeAttribute) {
            snap.hasSelection = selRange.length > 0

            // Query zero-length caret range first
            var zeroRange = CFRange(location: selRange.location, length: 0)
            if let caretRect = copyBoundsForRange(el, range: &zeroRange), caretRect.height > 4 {
                snap.caret = RectPayload(
                    x: Double(caretRect.origin.x),
                    y: Double(caretRect.origin.y),
                    w: max(1.0, Double(caretRect.width)),
                    h: Double(caretRect.height),
                    valid: true)
            } else if selRange.location > 0 {
                // Fallback: query previous character glyph bounds and take its right edge
                var prevRange = CFRange(location: selRange.location - 1, length: 1)
                if let prevRect = copyBoundsForRange(el, range: &prevRange), prevRect.height > 4 {
                    snap.caret = RectPayload(
                        x: Double(prevRect.origin.x + prevRect.width),
                        y: Double(prevRect.origin.y),
                        w: 2.0,
                        h: Double(prevRect.height),
                        valid: true)
                }
            }

            // Best-effort font size & family metadata (never reads text characters)
            let fontLoc = max(0, selRange.location > 0 ? selRange.location - 1 : 0)
            var fontRange = CFRange(location: fontLoc, length: 1)
            if let (fName, fSize) = copyFontMetadataForRange(el, range: &fontRange) {
                snap.fontFamily = fName
                snap.fontSize = fSize
            }
        }

        return snap
    }

    private func queryInputLanguage() -> String {
        guard let srcRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue() else {
            return "en"
        }
        if let idPtr = TISGetInputSourceProperty(srcRef, kTISPropertyInputSourceID) {
            let sourceID = Unmanaged<CFString>.fromOpaque(idPtr).takeUnretainedValue() as String
            let lower = sourceID.lowercased()
            if lower.contains("korean") || lower.contains("hangul") || lower.contains("2set") {
                return "ko"
            }
        }
        if let langsPtr = TISGetInputSourceProperty(srcRef, kTISPropertyInputSourceLanguages) {
            let langs = Unmanaged<CFArray>.fromOpaque(langsPtr).takeUnretainedValue() as NSArray
            for item in langs {
                if let s = item as? String, s.lowercased().hasPrefix("ko") {
                    return "ko"
                }
            }
        }
        return "en"
    }

    private func copyStringAttr(_ el: AXUIElement, _ attr: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success,
              let s = ref as? String else {
            return nil
        }
        return s
    }

    private func copyPointAttr(_ el: AXUIElement, _ attr: String) -> CGPoint? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success,
              let raw = ref, CFGetTypeID(raw) == AXValueGetTypeID() else {
            return nil
        }
        let axVal = raw as! AXValue
        var pt = CGPoint.zero
        return AXValueGetValue(axVal, .cgPoint, &pt) ? pt : nil
    }

    private func copySizeAttr(_ el: AXUIElement, _ attr: String) -> CGSize? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success,
              let raw = ref, CFGetTypeID(raw) == AXValueGetTypeID() else {
            return nil
        }
        let axVal = raw as! AXValue
        var sz = CGSize.zero
        return AXValueGetValue(axVal, .cgSize, &sz) ? sz : nil
    }

    private func copyRangeAttr(_ el: AXUIElement, _ attr: String) -> CFRange? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success,
              let raw = ref, CFGetTypeID(raw) == AXValueGetTypeID() else {
            return nil
        }
        let axVal = raw as! AXValue
        var range = CFRange(location: 0, length: 0)
        return AXValueGetValue(axVal, .cfRange, &range) ? range : nil
    }

    private func copyBoundsForRange(_ el: AXUIElement, range: inout CFRange) -> CGRect? {
        guard let rangeVal = AXValueCreate(.cfRange, &range) else { return nil }
        var ref: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(
            el, kAXBoundsForRangeParameterizedAttribute as CFString, rangeVal, &ref) == .success,
              let raw = ref, CFGetTypeID(raw) == AXValueGetTypeID() else {
            return nil
        }
        let axVal = raw as! AXValue
        var rect = CGRect.zero
        return AXValueGetValue(axVal, .cgRect, &rect) ? rect : nil
    }

    private func copyFontMetadataForRange(_ el: AXUIElement, range: inout CFRange) -> (String, Double)? {
        guard let rangeVal = AXValueCreate(.cfRange, &range) else { return nil }
        var ref: CFTypeRef?
        guard AXUIElementCopyParameterizedAttributeValue(
            el, kAXAttributedStringForRangeParameterizedAttribute as CFString, rangeVal, &ref) == .success,
              let attrStr = ref as? NSAttributedString, attrStr.length > 0 else {
            return nil
        }
        let attrs = attrStr.attributes(at: 0, effectiveRange: nil)
        if let font = attrs[NSAttributedString.Key.font] as? NSFont {
            return (font.familyName ?? font.fontName, Double(font.pointSize))
        }
        if let axFont = attrs[NSAttributedString.Key("AXFont")] as? [String: Any] {
            let name = (axFont["AXFontFamily"] as? String) ?? (axFont["AXFontName"] as? String) ?? ""
            let size = (axFont["AXFontSize"] as? NSNumber)?.doubleValue ?? 0.0
            if size > 0 || !name.isEmpty {
                return (name, size)
            }
        }
        return nil
    }
}

func isAllowedClientIPv4(_ addr: in_addr) -> Bool {
    let ip = UInt32(bigEndian: addr.s_addr)
    let b0 = (ip >> 24) & 0xFF
    let b1 = (ip >> 16) & 0xFF
    // 127.0.0.0/8 loopback
    if b0 == 127 { return true }
    // 100.64.0.0/10 Tailscale CGNAT
    if b0 == 100 && (b1 >= 64 && b1 <= 127) { return true }
    // RFC1918 private LAN (10/8, 172.16/12, 192.168/16)
    if b0 == 10 { return true }
    if b0 == 172 && (b1 >= 16 && b1 <= 31) { return true }
    if b0 == 192 && b1 == 168 { return true }
    return false
}

func sendAllNonBlocking(fd: Int32, bytes: [UInt8]) -> Bool {
    var offset = 0
    while offset < bytes.count {
        let rc = bytes.withUnsafeBytes { raw -> Int in
            guard let base = raw.baseAddress else { return -1 }
            return Darwin.send(fd, base.advanced(by: offset), bytes.count - offset, 0)
        }
        if rc > 0 {
            offset += rc
            continue
        }
        if rc < 0 && errno == EINTR {
            continue
        }
        return false
    }
    return true
}

func createListeningSocket(bindAddr: String, port: UInt16) -> Int32 {
    let fd = Darwin.socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
    guard fd >= 0 else { return -1 }

    var one: Int32 = 1
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

    var addr = sockaddr_in()
    addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    addr.sin_family = sa_family_t(AF_INET)
    addr.sin_port = port.bigEndian
    if bindAddr == "0.0.0.0" || bindAddr.isEmpty {
        addr.sin_addr = in_addr(s_addr: INADDR_ANY.bigEndian)
    } else {
        if inet_pton(AF_INET, bindAddr, &addr.sin_addr) != 1 {
            Darwin.close(fd)
            return -1
        }
    }

    let bindOk = withUnsafePointer(to: &addr) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            Darwin.bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
        }
    }
    if bindOk != 0 {
        Darwin.close(fd)
        return -1
    }
    if Darwin.listen(fd, 8) != 0 {
        Darwin.close(fd)
        return -1
    }

    // Set listen socket non-blocking for clean polling loop
    let flags = fcntl(fd, F_GETFL, 0)
    if flags >= 0 {
        _ = fcntl(fd, F_SETFL, flags | O_NONBLOCK)
    }
    return fd
}

// Parse CLI arguments
var port: UInt16 = 5901
var bindHost: String = "0.0.0.0"
var allowAny: Bool = false
var checkPermsOnly: Bool = false
var promptPerms: Bool = false
var onceMode: Bool = false

var idx = 1
let args = CommandLine.arguments
while idx < args.count {
    let a = args[idx]
    switch a {
    case "--port":
        if idx + 1 < args.count, let p = UInt16(args[idx + 1]), p > 0 {
            port = p
            idx += 1
        }
    case "--bind":
        if idx + 1 < args.count {
            bindHost = args[idx + 1]
            idx += 1
        }
    case "--allow-any":
        allowAny = true
    case "--check-permissions":
        checkPermsOnly = true
    case "--prompt-permission":
        promptPerms = true
    case "--once":
        onceMode = true
    case "-h", "--help":
        print("""
        mac-mirror-helper - macOS Accessibility & Input Source side-channel for mac-mirror
        Options:
          --port <port>        TCP listen port (default: 5901)
          --bind <ip>          Bind IPv4 address (default: 0.0.0.0; accepts Tailscale/LAN/localhost)
          --allow-any          Accept connections from any IPv4 source
          --prompt-permission  Prompt macOS Accessibility permission dialog if not trusted
          --check-permissions  Print Accessibility trust status and exit
          --once               Print one JSON snapshot to stdout and exit
        """)
        exit(0)
    default:
        break
    }
    idx += 1
}

signal(SIGPIPE, SIG_IGN)

if promptPerms {
    let opts = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
    _ = AXIsProcessTrustedWithOptions(opts)
}

if checkPermsOnly {
    let trusted = AXIsProcessTrusted()
    print(trusted ? "Accessibility: GRANTED" : "Accessibility: NOT_GRANTED")
    exit(trusted ? 0 : 1)
}

let inspector = AccessibilityInspector()

if onceMode {
    let snap = inspector.captureSnapshot()
    FileHandle.standardOutput.write(Data(snap.toJsonLine().utf8))
    exit(0)
}

let listenFd = createListeningSocket(bindAddr: bindHost, port: port)
if listenFd < 0 {
    fputs("mac-mirror-helper: failed to bind \(bindHost):\(port) (errno=\(errno))\n", stderr)
    exit(1)
}

if !AXIsProcessTrusted() {
    fputs("mac-mirror-helper: Accessibility permission is not granted yet.\n", stderr)
    fputs("  Grant permission in System Settings -> Privacy & Security -> Accessibility,\n", stderr)
    fputs("  or re-run with --prompt-permission. Input language sync still works without it.\n", stderr)
}
fputs("mac-mirror-helper listening on \(bindHost):\(port) (Tailscale/LAN/localhost)\n", stderr)

var clients: [Int32] = []
var lastSnap: TextContextSnapshot? = nil
var lastHeartbeat = Date()

while true {
    // 1. Accept any pending clients
    while true {
        var clientAddr = sockaddr_in()
        var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        let cfd = withUnsafeMutablePointer(to: &clientAddr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.accept(listenFd, $0, &addrLen)
            }
        }
        if cfd < 0 {
            break
        }
        if !allowAny && !isAllowedClientIPv4(clientAddr.sin_addr) {
            Darwin.close(cfd)
            continue
        }
        var one: Int32 = 1
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        let cflags = fcntl(cfd, F_GETFL, 0)
        if cflags >= 0 {
            _ = fcntl(cfd, F_SETFL, cflags | O_NONBLOCK)
        }
        clients.append(cfd)

        // Immediately push current snapshot on connect
        let snap = inspector.captureSnapshot()
        lastSnap = snap
        lastHeartbeat = Date()
        let payload = Array(snap.toJsonLine().utf8)
        if !sendAllNonBlocking(fd: cfd, bytes: payload) {
            Darwin.close(cfd)
            clients.removeLast()
        }
    }

    if clients.isEmpty {
        // Sleep peacefully when no viewer is connected (near-0% CPU)
        var pfd = pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0)
        _ = Darwin.poll(&pfd, 1, 250)
        continue
    }

    // 2. Check for disconnected clients (non-blocking peek)
    var aliveClients: [Int32] = []
    aliveClients.reserveCapacity(clients.count)
    for cfd in clients {
        var dummy: UInt8 = 0
        let n = Darwin.recv(cfd, &dummy, 1, MSG_PEEK | MSG_DONTWAIT)
        if n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            Darwin.close(cfd)
        } else {
            aliveClients.append(cfd)
        }
    }
    clients = aliveClients

    if clients.isEmpty {
        lastSnap = nil
        continue
    }

    // 3. Capture current Accessibility + Input Source snapshot and broadcast on change or 1s heartbeat
    let snap = inspector.captureSnapshot()
    let now = Date()
    let changed = (lastSnap != snap)
    let heartbeatDue = now.timeIntervalSince(lastHeartbeat) >= 1.0

    if changed || heartbeatDue {
        lastSnap = snap
        lastHeartbeat = now
        let payload = Array(snap.toJsonLine().utf8)
        var nextAlive: [Int32] = []
        nextAlive.reserveCapacity(clients.count)
        for cfd in clients {
            if sendAllNonBlocking(fd: cfd, bytes: payload) {
                nextAlive.append(cfd)
            } else {
                Darwin.close(cfd)
            }
        }
        clients = nextAlive
    }

    // ~28 Hz polling while viewer is connected
    usleep(35_000)
}
