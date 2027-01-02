import AppKit
import ApplicationServices
import Carbon
import Darwin
import Foundation

// mac-mirror-helper: Lightweight macOS Accessibility & Input Source side-channel daemon.
//
// Exposes ONLY non-sensitive metadata (caret rect, input box rect, editable/secure flags,
// ax_trusted flag, font name/size, temporary app/window numbers, window bounds and input language) as newline-delimited
// JSON over TCP (default port 5901) so mac-mirror-viewer.exe can align its Magic Text Overlay
// with pixel accuracy and automatically suppress local echo in password fields.
//
// Privacy guarantee: NEVER reads or transmits AXValue or typed text content.

struct RectPayload: Equatable {
    var x: Double = 0
    var y: Double = 0
    var w: Double = 0
    var h: Double = 0
    var valid: Bool = false
}

struct DisplayPayload: Equatable {
    var id: UInt32 = 0
    var x: Double = 0
    var y: Double = 0
    var w: Double = 0
    var h: Double = 0
    var scale: Double = 1.0
    var isMain: Bool = false
}

struct TextContextSnapshot: Equatable {
#if MIRROR_LEARNING
    // Used only to compute a keyed local token, never serialized.
    var localBundle: String?
    var learned = LearnedHints()
#endif
    var scrollContext: Int = 0
    var windowContext: Int = 0
    var windowRect = RectPayload()
    var axTrusted: Bool = false
    var editable: Bool = false
    var secure: Bool = false
    var multiline: Bool = false
    var hasSelection: Bool = false
    var role: String = ""
    var lang: String = "en"
    var screenW: Double = 0
    var screenH: Double = 0
    var desktopX: Double = 0
    var desktopY: Double = 0
    var desktopW: Double = 0
    var desktopH: Double = 0
    var scale: Double = 1.0
    var displays: [DisplayPayload] = []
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

        var displaysJson = "["
        for (idx, d) in displays.enumerated() {
            if idx > 0 { displaysJson += "," }
            displaysJson += "{"
                + "\"id\":\(d.id),"
                + "\"x\":\(fmt(d.x)),"
                + "\"y\":\(fmt(d.y)),"
                + "\"w\":\(fmt(d.w)),"
                + "\"h\":\(fmt(d.h)),"
                + "\"scale\":\(String(format: "%.2f", d.scale)),"
                + "\"main\":\(d.isMain ? "true" : "false")"
                + "}"
        }
        displaysJson += "]"

        let window = secure || !axTrusted || !windowRect.valid ? RectPayload() : windowRect
        var hints = ""
#if MIRROR_LEARNING
        if !secure && axTrusted { hints = learned.json }
#endif
        let windowJson = "\"switch_window\":\(window.valid ? windowContext : 0),"
            + "\"switch_x\":\(fmt(window.x)),\"switch_y\":\(fmt(window.y)),"
            + "\"switch_w\":\(fmt(window.w)),\"switch_h\":\(fmt(window.h)),"
        return "{"
            + "\"v\":1,"
            + hints
            + windowJson
            + "\"scroll_context\":\(secure ? 0 : scrollContext),"
            + "\"ax_trusted\":\(axTrusted ? "true" : "false"),"
            + "\"editable\":\(editable ? "true" : "false"),"
            + "\"secure\":\(secure ? "true" : "false"),"
            + "\"multiline\":\(multiline ? "true" : "false"),"
            + "\"has_selection\":\(hasSelection ? "true" : "false"),"
            + "\"role\":\"\(esc(role))\","
            + "\"lang\":\"\(esc(lang))\","
            + "\"screen_w\":\(fmt(screenW)),"
            + "\"screen_h\":\(fmt(screenH)),"
            + "\"desktop_x\":\(fmt(desktopX)),"
            + "\"desktop_y\":\(fmt(desktopY)),"
            + "\"desktop_w\":\(fmt(desktopW)),"
            + "\"desktop_h\":\(fmt(desktopH)),"
            + "\"scale\":\(String(format: "%.2f", scale)),"
            + "\"displays\":\(displaysJson),"
            + "\"caret\":{\"x\":\(fmt(caret.x)),\"y\":\(fmt(caret.y)),\"w\":\(fmt(caret.w)),\"h\":\(fmt(caret.h)),\"valid\":\(caret.valid ? "true" : "false")},"
            + "\"box\":{\"x\":\(fmt(box.x)),\"y\":\(fmt(box.y)),\"w\":\(fmt(box.w)),\"h\":\(fmt(box.h)),\"valid\":\(box.valid ? "true" : "false")},"
            + "\"font_size\":\(fmt(fontSize)),"
            + "\"font_family\":\"\(esc(fontFamily))\""
            + "}\n"
    }
}

final class AccessibilityInspector {
    private let systemWide = AXUIElementCreateSystemWide()
    // The viewer can distinguish two similar editors without receiving a PID,
    // bundle identifier, window title or document name. Never saved to disk.
    private var scrollContexts: [pid_t: Int] = [:]
    // Host-local only: maps app bundle IDs to anonymous scroll_context ints for PluginBroker.
    // Never serialized into TextContextSnapshot or sent to the Windows viewer.
    private(set) var bundleToScrollContexts: [String: Set<Int>] = [:]
    private(set) var currentFrontBundle: String? = nil
    // Only the most recently focused window per app is eligible for reuse.
    // A new AX window gets a new token even if its size and position match.
    private var recentWindows: [pid_t: (element: AXUIElement, token: Int)] = [:]
    private var nextWindow = 1

#if MIRROR_LEARNING
    // This only certifies a rectangle already visible on the mirrored desktop.
    // Never request a screenshot, a hidden window or a new Screen Recording grant.
    private var mirrored: [Int: (window: Int, number: UInt32, rect: CGRect)] = [:]
    private var checkedAt: TimeInterval = 0
    private var checkedApp = 0, checkedTarget = 0, visibleTarget = 0

    func visiblePrior(_ s: TextContextSnapshot, active: Bool) -> Int {
        guard active, !s.secure, s.axTrusted, s.windowRect.valid, s.windowContext > 0 else {
            mirrored.removeAll()
            checkedApp = 0
            visibleTarget = 0
            return 0
        }
        let target = s.learned.target
        let now = ProcessInfo.processInfo.systemUptime
        if checkedApp == s.windowContext && checkedTarget == target && now - checkedAt < 0.5 {
            return visibleTarget
        }
        checkedAt = now
        checkedApp = s.windowContext
        checkedTarget = target
        visibleTarget = 0
        guard let pid = scrollContexts.first(where: { $0.value == s.scrollContext })?.key,
              let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements],
                                                    kCGNullWindowID) as? [[String: Any]] else { return 0 }
        let focused = CGRect(x: s.windowRect.x, y: s.windowRect.y, width: s.windowRect.w, height: s.windowRect.h)
        let old = mirrored[target]
        var covered = false
        for item in list {
            guard let bounds = item[kCGWindowBounds as String] as? [String: Any],
                  let rect = CGRect(dictionaryRepresentation: bounds as CFDictionary),
                  let owner = item[kCGWindowOwnerPID as String] as? pid_t,
                  let id = item[kCGWindowNumber as String] as? UInt32 else { return 0 }
            let normal = item[kCGWindowLayer as String] as? Int == 0
            if normal && owner == pid && rect == focused {
                if mirrored.count >= 32 { mirrored.removeAll() }
                mirrored[s.scrollContext] = (s.windowContext, id, rect)
            }
            if let old, !covered {
                if normal && id == old.number && rect == old.rect && scrollContexts[owner] == target &&
                    recentWindows[owner]?.token == old.window && !rect.intersects(focused) {
                    visibleTarget = old.window
                }
                if rect.intersects(old.rect) { covered = true }
            }
        }
        return visibleTarget
    }
#endif

    private func describeWindow(_ app: AXUIElement, pid: pid_t, snapshot: inout TextContextSnapshot) {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute as CFString, &ref) == .success,
              let raw = ref, CFGetTypeID(raw) == AXUIElementGetTypeID() else { return }
        let window = raw as! AXUIElement
        guard let origin = copyPointAttr(window, kAXPositionAttribute),
              let size = copySizeAttr(window, kAXSizeAttribute),
              size.width > 0, size.height > 0 else { return }
        if recentWindows[pid].map({ CFEqual($0.element, window) }) != true {
            if recentWindows.count >= 32 { recentWindows.removeAll() }
            recentWindows[pid] = (window, nextWindow)
            nextWindow += 1
        }
        snapshot.windowContext = recentWindows[pid]?.token ?? 0
        snapshot.windowRect = RectPayload(x: origin.x, y: origin.y, w: size.width, h: size.height, valid: true)
    }
    private struct PendingLanguageSwitch {
        let fromID: String
        let targetID: String
        let target: TISInputSource
        let deadline: TimeInterval
        var retriesLeft: Int
    }
    private var lastKoreanSourceID: String? = nil
    private var lastAsciiSourceID: String? = nil
    private var lastToggleUptime: TimeInterval = -10.0
    private var pendingSwitch: PendingLanguageSwitch? = nil
    private let editableRoles: Set<String> = [
        "AXTextField",
        "AXTextArea",
        "AXComboBox",
        "AXSearchField",
    ]
    var virtualDisplayScaleProvider: ((CGDirectDisplayID) -> Double?)? = nil

    private func queryDisplayScale(_ did: CGDirectDisplayID, fallbackMap: [CGDirectDisplayID: Double]) -> Double {
        if let vdScale = virtualDisplayScaleProvider?(did), vdScale >= 0.5 && vdScale <= 4.0 {
            return vdScale
        }
        if let mode = CGDisplayCopyDisplayMode(did), mode.width > 0 && mode.pixelWidth > 0 {
            let ratio = Double(mode.pixelWidth) / Double(mode.width)
            if ratio >= 0.5 && ratio <= 4.0 {
                return ratio
            }
        }
        if let mapped = fallbackMap[did], mapped >= 0.5 && mapped <= 4.0 {
            return mapped
        }
        return 1.0
    }

    private func queryActiveDisplays() -> ([DisplayPayload], Double, Double, Double, Double) {
        let mainDisplay = CGMainDisplayID()
        var scaleById: [CGDirectDisplayID: Double] = [:]
        for screen in NSScreen.screens {
            if let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber {
                scaleById[CGDirectDisplayID(num.uint32Value)] = Double(screen.backingScaleFactor)
            }
        }

        var displayIds = [CGDirectDisplayID](repeating: 0, count: 16)
        var displayCount: UInt32 = 0
        var result: [DisplayPayload] = []

        if CGGetOnlineDisplayList(UInt32(displayIds.count), &displayIds, &displayCount) == .success,
           displayCount > 0 {
            for i in 0..<Int(displayCount) {
                let did = displayIds[i]
                // Skip mirrored slave displays so only distinct display regions are listed
                if CGDisplayMirrorsDisplay(did) != kCGNullDirectDisplay {
                    continue
                }
                let b = CGDisplayBounds(did)
                if b.width < 1.0 || b.height < 1.0 {
                    continue
                }
                var payload = DisplayPayload()
                payload.id = UInt32(did)
                payload.x = Double(b.origin.x)
                payload.y = Double(b.origin.y)
                payload.w = Double(b.size.width)
                payload.h = Double(b.size.height)
                payload.scale = queryDisplayScale(did, fallbackMap: scaleById)
                payload.isMain = (did == mainDisplay)
                result.append(payload)
            }
        }

        if result.isEmpty {
            let b = CGDisplayBounds(mainDisplay)
            var payload = DisplayPayload()
            payload.id = UInt32(mainDisplay)
            payload.x = Double(b.origin.x)
            payload.y = Double(b.origin.y)
            payload.w = max(1.0, Double(b.size.width))
            payload.h = max(1.0, Double(b.size.height))
            payload.scale = queryDisplayScale(mainDisplay, fallbackMap: scaleById)
            payload.isMain = true
            result.append(payload)
        }

        // Put Main Display first (#1), then remaining displays sorted left-to-right, top-to-bottom.
        result.sort { a, b in
            if a.isMain != b.isMain { return a.isMain }
            if abs(a.x - b.x) > 1.0 { return a.x < b.x }
            if abs(a.y - b.y) > 1.0 { return a.y < b.y }
            return a.id < b.id
        }

        var minX = result[0].x
        var minY = result[0].y
        var maxX = result[0].x + result[0].w
        var maxY = result[0].y + result[0].h
        for d in result.dropFirst() {
            minX = min(minX, d.x)
            minY = min(minY, d.y)
            maxX = max(maxX, d.x + d.w)
            maxY = max(maxY, d.y + d.h)
        }
        return (result, minX, minY, max(1.0, maxX - minX), max(1.0, maxY - minY))
    }

    func captureSnapshot() -> TextContextSnapshot {
        var snap = TextContextSnapshot()

        // Main display + full multi-monitor composite desktop bounds (global CoreGraphics logical points)
        let mainDisplay = CGMainDisplayID()
        let displayBounds = CGDisplayBounds(mainDisplay)
        snap.screenW = Double(displayBounds.width)
        snap.screenH = Double(displayBounds.height)

        let (displays, deskX, deskY, deskW, deskH) = queryActiveDisplays()
        snap.displays = displays
        snap.desktopX = deskX
        snap.desktopY = deskY
        snap.desktopW = deskW
        snap.desktopH = deskH
        snap.scale = displays.first(where: { $0.isMain })?.scale
            ?? Double(NSScreen.screens.first?.backingScaleFactor ?? 1.0)

        // Active macOS input source ("ko" vs "en") works even without Accessibility trust
        snap.lang = queryInputLanguage()

        // macOS global Secure Event Input catches sudo, Keychain, and browser password fields
        if IsSecureEventInputEnabled() {
            currentFrontBundle = nil
            snap.secure = true
            snap.editable = false
            snap.role = "SecureEventInput"
            return snap
        }

        let trusted = AXIsProcessTrusted()
        snap.axTrusted = trusted
        guard trusted else {
            currentFrontBundle = nil
            return snap
        }

        // Enable Chromium/Electron accessibility tree lazily for the frontmost app
        let frontApp = NSWorkspace.shared.frontmostApplication
        var el: AXUIElement? = nil
        currentFrontBundle = frontApp?.bundleIdentifier

        if let pid = frontApp?.processIdentifier, pid > 0 {
            let appEl = AXUIElementCreateApplication(pid)
            if scrollContexts[pid] == nil {
                scrollContexts[pid] = scrollContexts.count + 1
                _ = AXUIElementSetAttributeValue(appEl, "AXManualAccessibility" as CFString, kCFBooleanTrue)
                _ = AXUIElementSetAttributeValue(appEl, "AXEnhancedUserInterface" as CFString, kCFBooleanTrue)
            }
            let ctxId = scrollContexts[pid] ?? 0
            snap.scrollContext = ctxId
            if let bid = frontApp?.bundleIdentifier, !bid.isEmpty, ctxId > 0 {
                bundleToScrollContexts[bid, default: []].insert(ctxId)
            }
#if MIRROR_LEARNING
            snap.localBundle = frontApp?.bundleIdentifier
#endif
            describeWindow(appEl, pid: pid, snapshot: &snap)
            var appFocusedRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(appEl, kAXFocusedUIElementAttribute as CFString, &appFocusedRef) == .success,
               let raw = appFocusedRef {
                el = (raw as! AXUIElement)
            }
        }

        if el == nil {
            var focusedRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(systemWide, kAXFocusedUIElementAttribute as CFString, &focusedRef) == .success,
               let raw = focusedRef {
                el = (raw as! AXUIElement)
            }
        }

        guard let focused = el else {
            return snap
        }

        let role = copyStringAttr(focused, kAXRoleAttribute) ?? ""
        let subrole = copyStringAttr(focused, kAXSubroleAttribute) ?? ""
        snap.role = role

        if role == "AXSecureTextField" || subrole == "AXSecureTextField" {
            currentFrontBundle = nil
            snap.secure = true
            snap.editable = false
            return snap
        }

        var valueSettable = DarwinBoolean(false)
        let settableErr = AXUIElementIsAttributeSettable(focused, kAXValueAttribute as CFString, &valueSettable)
        let isSettableValue = (settableErr == .success && valueSettable.boolValue)

        var rangeSettable = DarwinBoolean(false)
        let rangeErr = AXUIElementIsAttributeSettable(focused, kAXSelectedTextRangeAttribute as CFString, &rangeSettable)
        let isSettableRange = (rangeErr == .success && rangeSettable.boolValue)

        var markerSettable = DarwinBoolean(false)
        let markerErr = AXUIElementIsAttributeSettable(focused, "AXSelectedTextMarkerRange" as CFString, &markerSettable)
        let isSettableMarker = (markerErr == .success && markerSettable.boolValue)

        let editable = editableRoles.contains(role) || isSettableValue || isSettableRange || isSettableMarker
        snap.editable = editable
        if !editable {
            return snap
        }

        // Element bounding box
        if let pos = copyPointAttr(focused, kAXPositionAttribute),
           let sz = copySizeAttr(focused, kAXSizeAttribute),
           sz.width > 2, sz.height > 2 {
            snap.box = RectPayload(
                x: Double(pos.x),
                y: Double(pos.y),
                w: Double(sz.width),
                h: Double(sz.height),
                valid: true)
        }
        snap.multiline = (role == "AXTextArea") || (snap.box.valid && snap.box.h > 46.0)

        // Selected text range & caret bounds (standard AXSelectedTextRange)
        if let selRange = copyRangeAttr(focused, kAXSelectedTextRangeAttribute) {
            snap.hasSelection = selRange.length > 0

            var zeroRange = CFRange(location: selRange.location, length: 0)
            if let caretRect = copyBoundsForRange(focused, range: &zeroRange), caretRect.height > 4 {
                snap.caret = RectPayload(
                    x: Double(caretRect.origin.x),
                    y: Double(caretRect.origin.y),
                    w: max(1.0, Double(caretRect.width)),
                    h: Double(caretRect.height),
                    valid: true)
            } else if selRange.location > 0 {
                var prevRange = CFRange(location: selRange.location - 1, length: 1)
                if let prevRect = copyBoundsForRange(focused, range: &prevRange), prevRect.height > 4 {
                    snap.caret = RectPayload(
                        x: Double(prevRect.origin.x + prevRect.width),
                        y: Double(prevRect.origin.y),
                        w: 2.0,
                        h: Double(prevRect.height),
                        valid: true)
                }
            }

            let fontLoc = max(0, selRange.location > 0 ? selRange.location - 1 : 0)
            var fontRange = CFRange(location: fontLoc, length: 1)
            if let (fName, fSize) = copyFontMetadataForRange(focused, range: &fontRange) {
                snap.fontFamily = fName
                snap.fontSize = fSize
            }
        }

        // WebKit / Chromium contenteditable fallback: AXSelectedTextMarkerRange -> AXBoundsForTextMarkerRange
        if !snap.caret.valid {
            var markerRangeRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(focused, "AXSelectedTextMarkerRange" as CFString, &markerRangeRef) == .success,
               let mr = markerRangeRef {
                var rectRef: CFTypeRef?
                if AXUIElementCopyParameterizedAttributeValue(
                    focused, "AXBoundsForTextMarkerRange" as CFString, mr, &rectRef) == .success,
                   let rawRect = rectRef, CFGetTypeID(rawRect) == AXValueGetTypeID() {
                    var rect = CGRect.zero
                    if AXValueGetValue(rawRect as! AXValue, .cgRect, &rect), rect.height > 4 {
                        if rect.width > 6 {
                            snap.hasSelection = true
                        }
                        snap.caret = RectPayload(
                            x: Double(rect.origin.x),
                            y: Double(rect.origin.y),
                            w: max(1.0, Double(min(rect.width, 3.0))),
                            h: Double(rect.height),
                            valid: true)
                    }
                }
            }
        }

        return snap
    }

    private func inputSourceID(_ src: TISInputSource) -> String {
        guard let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceID) else {
            return ""
        }
        return Unmanaged<CFString>.fromOpaque(ptr).takeUnretainedValue() as String
    }

    private func inputSourceType(_ src: TISInputSource) -> String {
        guard let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceType) else {
            return ""
        }
        return Unmanaged<CFString>.fromOpaque(ptr).takeUnretainedValue() as String
    }

    private func inputSourceLanguages(_ src: TISInputSource) -> [String] {
        guard let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceLanguages) else {
            return []
        }
        return (Unmanaged<CFArray>.fromOpaque(ptr).takeUnretainedValue() as? [String]) ?? []
    }

    private func isKoreanSource(_ src: TISInputSource) -> Bool {
        let sid = inputSourceID(src)
        let lower = sid.lowercased()
        if lower.hasSuffix(".system") {
            return false
        }
        if lower.contains("korean") || lower.contains("hangul") || lower.contains("2set") ||
            lower.contains(".han2") || lower.contains(".han3") {
            return true
        }
        for lang in inputSourceLanguages(src) {
            if lang.lowercased().hasPrefix("ko") {
                return true
            }
        }
        return false
    }

    private func drainInputSourceRunLoop() {
        for _ in 0..<8 {
            if CFRunLoopRunInMode(.defaultMode, 0.0, true) != .handledSource {
                break
            }
        }
    }

    private func currentInputSourceID() -> String {
        drainInputSourceRunLoop()
        guard let srcRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue() else {
            return ""
        }
        return inputSourceID(srcRef)
    }

    private func queryInputLanguage() -> String {
        // Drain pending Carbon TIS runloop notifications so cached input source stays fresh.
        drainInputSourceRunLoop()
        guard let srcRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue() else {
            return "en"
        }
        let sid = inputSourceID(srcRef)
        if isKoreanSource(srcRef) {
            if !sid.isEmpty { lastKoreanSourceID = sid }
            return "ko"
        }
        if !sid.isEmpty && !sid.lowercased().hasSuffix(".system") {
            lastAsciiSourceID = sid
        }
        return "en"
    }

    private func listSelectableKeyboardSources() -> [TISInputSource] {
        guard let catKey = kTISPropertyInputSourceCategory,
              let catVal = kTISCategoryKeyboardInputSource,
              let selKey = kTISPropertyInputSourceIsSelectCapable,
              let enKey = kTISPropertyInputSourceIsEnabled else {
            return []
        }
        let filter: [CFString: Any] = [
            catKey: catVal,
            selKey: kCFBooleanTrue as Any,
            enKey: kCFBooleanTrue as Any,
        ]
        guard let list = TISCreateInputSourceList(filter as CFDictionary, false)?
            .takeRetainedValue() as? [TISInputSource] else {
            return []
        }
        var seen = Set<String>()
        var unique: [TISInputSource] = []
        unique.reserveCapacity(list.count)
        for src in list {
            let sid = inputSourceID(src)
            if sid.isEmpty || seen.contains(sid) {
                continue
            }
            seen.insert(sid)
            unique.append(src)
        }
        return unique
    }

    // Re-asserts a freshly requested language switch if macOS TSM/IMK (especially CJK/Gureum)
    // spontaneously reverts back to the previous input source within the short settle window.
    @discardableResult
    func enforcePendingLanguageSwitch() -> Bool {
        guard var pending = pendingSwitch else {
            return false
        }
        let now = ProcessInfo.processInfo.systemUptime
        if now >= pending.deadline || pending.retriesLeft <= 0 {
            pendingSwitch = nil
            return false
        }
        let curID = currentInputSourceID()
        if curID == pending.fromID {
            _ = TISSelectInputSource(pending.target)
            CFRunLoopRunInMode(.defaultMode, 0.005, false)
            pending.retriesLeft -= 1
            pendingSwitch = (pending.retriesLeft > 0) ? pending : nil
            return true
        }
        return false
    }

    // Directly switches macOS input source via Carbon TISSelectInputSource (~10-40ms),
    // bypassing screensharingd CGEvent injection and AppleSymbolicHotKeys Control+Space
    // switcher HUD latency (~300-1000ms+), with debounce, settle verification, and
    // a short TSM/CJK revert guard.
    @discardableResult
    func toggleInputLanguage() -> String {
        let now = ProcessInfo.processInfo.systemUptime
        if now - lastToggleUptime < 0.16 {
            return queryInputLanguage()
        }
        lastToggleUptime = now
        pendingSwitch = nil

        let beforeID = currentInputSourceID()
        let currentlyKorean = (queryInputLanguage() == "ko")
        let sources = listSelectableKeyboardSources()
        let layoutType = (kTISTypeKeyboardLayout as String?) ?? "TISTypeKeyboardLayout"
        let modeType = (kTISTypeKeyboardInputMode as String?) ?? "TISTypeKeyboardInputMode"

        var target: TISInputSource? = nil
        if currentlyKorean {
            if let preferredId = lastAsciiSourceID {
                target = sources.first { inputSourceID($0) == preferredId }
            }
            if target == nil,
               let asciiLayout = TISCopyCurrentASCIICapableKeyboardLayoutInputSource()?.takeRetainedValue() {
                let aid = inputSourceID(asciiLayout)
                if !aid.isEmpty && !isKoreanSource(asciiLayout) && !aid.lowercased().hasSuffix(".system") {
                    target = asciiLayout
                }
            }
            if target == nil {
                target = sources.first { src in
                    !isKoreanSource(src) &&
                        inputSourceType(src) == layoutType &&
                        !inputSourceID(src).lowercased().hasSuffix(".system")
                }
            }
            if target == nil {
                target = sources.first { src in
                    !isKoreanSource(src) && !inputSourceID(src).lowercased().hasSuffix(".system")
                }
            }
        } else {
            if let preferredId = lastKoreanSourceID {
                target = sources.first { inputSourceID($0) == preferredId }
            }
            if target == nil {
                target = sources.first { src in
                    let lower = inputSourceID(src).lowercased()
                    return isKoreanSource(src) &&
                        inputSourceType(src) == modeType &&
                        (lower.contains("2set") || lower.contains("han2"))
                }
            }
            if target == nil {
                target = sources.first { src in
                    isKoreanSource(src) && inputSourceType(src) == modeType
                }
            }
            if target == nil {
                target = sources.first { src in
                    let lower = inputSourceID(src).lowercased()
                    return isKoreanSource(src) &&
                        (lower.contains("2set") || lower.contains("han2") || lower.contains("korean"))
                }
            }
            if target == nil {
                target = sources.first { isKoreanSource($0) }
            }
        }

        if let dst = target {
            let targetID = inputSourceID(dst)
            _ = TISSelectInputSource(dst)
            var settled = false
            for attempt in 0..<10 {
                CFRunLoopRunInMode(.defaultMode, 0.005, false)
                if currentInputSourceID() == targetID {
                    settled = true
                    break
                }
                if attempt == 4 {
                    _ = TISSelectInputSource(dst)
                }
            }
            if !settled {
                _ = TISSelectInputSource(dst)
                CFRunLoopRunInMode(.defaultMode, 0.005, false)
            }
            if !beforeID.isEmpty && !targetID.isEmpty && beforeID != targetID {
                pendingSwitch = PendingLanguageSwitch(
                    fromID: beforeID,
                    targetID: targetID,
                    target: dst,
                    deadline: ProcessInfo.processInfo.systemUptime + 0.30,
                    retriesLeft: 2)
            }
        }
        lastToggleUptime = ProcessInfo.processInfo.systemUptime
        return queryInputLanguage()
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
    if b0 == 127 { return true }
    if b0 == 100 && (b1 >= 64 && b1 <= 127) { return true }
    if b0 == 10 { return true }
    if b0 == 172 && (b1 >= 16 && b1 <= 31) { return true }
    if b0 == 192 && b1 == 168 { return true }
    return false
}

func sendAllNonBlocking(fd: Int32, bytes: [UInt8]) -> Bool {
    var offset = 0
    var writeWaitRetries = 0
    while offset < bytes.count {
        let rc = bytes.withUnsafeBytes { raw -> Int in
            guard let base = raw.baseAddress else { return -1 }
            return Darwin.send(fd, base.advanced(by: offset), bytes.count - offset, 0)
        }
        if rc > 0 {
            offset += rc
            writeWaitRetries = 0
            continue
        }
        if rc < 0 && errno == EINTR {
            continue
        }
        if rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && writeWaitRetries < 8 {
            writeWaitRetries += 1
            var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
            _ = Darwin.poll(&pfd, 1, 250)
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

    let flags = fcntl(fd, F_GETFL, 0)
    if flags >= 0 {
        _ = fcntl(fd, F_SETFL, flags | O_NONBLOCK)
    }
    return fd
}

#if MIRROR_FOCUS_PROBE
// Test-only stdin probe. Require a foreground fixture PID, then export just
// opaque identities in the Reader's synthetic framebuffer coordinate space.
let probe = AccessibilityInspector()
while let line = readLine() {
    CFRunLoopRunInMode(.defaultMode, 0.01, false)
    guard let pid = Int32(line), NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { exit(3) }
    let s = probe.captureSnapshot()
    guard !s.secure, s.axTrusted, s.scrollContext > 0, s.windowContext > 0,
          NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else { exit(4) }
    var view = TextContextSnapshot()
    view.axTrusted = true
    view.scrollContext = s.scrollContext
    view.windowContext = s.windowContext
    view.windowRect = RectPayload(x: 0, y: 0, w: 640, h: 376, valid: true)
    view.desktopW = 640
    view.desktopH = 400
    FileHandle.standardOutput.write(Data(view.toJsonLine().utf8))
}
#else
// Parse CLI arguments
#if MIRROR_LEARNING
umask(0o077)
runVideoCommandIfRequested()
runLearningCommands()
let learner = LearningRuntime()
var viewerLeases: [Int32: TimeInterval] = [:]
#endif
var port: UInt16 = 5901
var audioPort: UInt16 = 5902
var audioEnabled: Bool = true
var autoSwitchAudio: Bool = true
var selfTestAudio: Bool = false
var bindHost: String = "0.0.0.0"
var allowAny: Bool = false
var checkPermsOnly: Bool = false
var promptPerms: Bool = false
var onceMode: Bool = false
var pluginsListOnly: Bool = false
var pluginEnableId: String? = nil
var pluginDisableId: String? = nil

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
    case "--audio-port":
        if idx + 1 < args.count, let p = UInt16(args[idx + 1]), p > 0 {
            audioPort = p
            audioEnabled = true
            idx += 1
        }
    case "--no-audio":
        audioEnabled = false
    case "--no-auto-switch-audio":
        autoSwitchAudio = false
    case "--self-test-audio":
        selfTestAudio = true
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
    case "--plugins-list":
        pluginsListOnly = true
    case "--plugin-enable":
        if idx + 1 < args.count {
            pluginEnableId = args[idx + 1]
            idx += 1
        }
    case "--plugin-disable":
        if idx + 1 < args.count {
            pluginDisableId = args[idx + 1]
            idx += 1
        }
    case "-h", "--help":
        print("""
        mac-mirror-helper - macOS Accessibility, Input Source & Audio side-channel for mac-mirror
        Options:
          --port <port>            TCP listen port for accessibility/clipboard (default: 5901)
          --audio-port <port>      TCP listen port for bidirectional audio (default: 5902)
          --no-audio               Disable bidirectional audio bridge
          --no-auto-switch-audio   Do not auto-switch macOS default audio input/output on connect
          --bind <ip>              Bind IPv4 address (default: 0.0.0.0; accepts Tailscale/LAN/localhost)
          --allow-any              Accept connections from any IPv4 source
          --prompt-permission      Prompt macOS Accessibility permission dialog if not trusted
          --check-permissions      Print Accessibility trust & audio driver status and exit
          --self-test-audio        Run built-in ADPCM audio codec self-test and exit
          --plugins-list           List discovered mac-mirror plugins and enabled state as JSON
          --plugin-enable <id>     Enable a plugin by id in plugins-config.json
          --plugin-disable <id>    Disable a plugin by id in plugins-config.json
          --once                   Print one JSON snapshot to stdout and exit
        """)
        exit(0)
    default:
        break
    }
    idx += 1
}

signal(SIGPIPE, SIG_IGN)

if selfTestAudio {
    let ok = AudioBridgeServer.runSelfTest()
    print(ok ? "AudioSelfTest: PASSED" : "AudioSelfTest: FAILED")
    exit(ok ? 0 : 1)
}

if let pid = pluginEnableId {
    do {
        try PluginStore.setEnabled(pid, enabled: true)
        print("Enabled plugin: \(pid)")
        exit(0)
    } catch {
        fputs("mac-mirror-helper: \(error.localizedDescription)\n", stderr)
        exit(1)
    }
}

if let pid = pluginDisableId {
    do {
        try PluginStore.setEnabled(pid, enabled: false)
        print("Disabled plugin: \(pid)")
        exit(0)
    } catch {
        fputs("mac-mirror-helper: \(error.localizedDescription)\n", stderr)
        exit(1)
    }
}

if pluginsListOnly {
    let cfg = PluginStore.loadConfig()
    let status = PluginStore.loadStatus()
    let list: [[String: Any]] = PluginStore.discoverPlugins().map { m in
        let st = status?.plugins.first(where: { $0.id == m.id })
        return [
            "id": m.id,
            "name": m.name,
            "version": m.version,
            "scope": m.scope,
            "enabled": cfg.isEnabled(m.id),
            "state": st?.state ?? (cfg.isEnabled(m.id) ? "idle" : "disabled"),
            "capabilities": m.capabilities,
            "declarative_only": m.isDeclarativeOnly,
        ]
    }
    if let data = try? JSONSerialization.data(withJSONObject: ["plugins": list], options: [.sortedKeys]) {
        print(String(decoding: data, as: UTF8.self))
    }
    exit(0)
}

if promptPerms {
    let opts = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
    _ = AXIsProcessTrustedWithOptions(opts)
}

if checkPermsOnly {
    let trusted = AXIsProcessTrusted()
    let drv = AudioBridgeServer.driverStatusSummary()
    print(trusted ? "Accessibility: GRANTED" : "Accessibility: NOT_GRANTED")
    print((drv.micReady && drv.speakerReady) ? "AudioDriver: INSTALLED" : "AudioDriver: NOT_INSTALLED")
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

let virtualDisplayManager = VirtualDisplayManager()
inspector.virtualDisplayScaleProvider = { virtualDisplayManager.backingScale(for: $0) }
var audioBridge: AudioBridgeServer? = nil
let pluginBroker = PluginBroker()
_ = pluginBroker.start()
var signalSources: [DispatchSourceSignal] = []
signal(SIGTERM, SIG_IGN)
signal(SIGINT, SIG_IGN)
if audioEnabled && audioPort != port {
    let bridge = AudioBridgeServer(
        bindHost: bindHost,
        port: audioPort,
        allowAny: allowAny,
        autoSwitchAudio: autoSwitchAudio
    )
    if bridge.start() {
        audioBridge = bridge
    }
}
for sig in [SIGTERM, SIGINT] {
    let src = DispatchSource.makeSignalSource(signal: sig, queue: DispatchQueue.global(qos: .userInteractive))
    src.setEventHandler {
        _ = virtualDisplayManager.releaseAll()
        pluginBroker.shutdown()
        audioBridge?.shutdown()
        Darwin.exit(0)
    }
    src.resume()
    signalSources.append(src)
}

final class ClipboardBridge {
    static let maxUtf8Bytes = 512 * 1024
    private static let concealedTypes: Set<String> = [
        "org.nspasteboard.ConcealedType",
        "org.nspasteboard.TransientType",
        "org.nspasteboard.AutoGeneratedType",
        "com.agilebits.onepassword",
        "de.petermaurer.TransientPasteboardType",
    ]
    private var lastChangeCount: Int = NSPasteboard.general.changeCount

    func syncBaseline() {
        lastChangeCount = NSPasteboard.general.changeCount
    }

    private func isConcealedPasteboard(_ pb: NSPasteboard) -> Bool {
        guard let types = pb.types else { return false }
        for t in types {
            if Self.concealedTypes.contains(t.rawValue) {
                return true
            }
        }
        return false
    }

    @discardableResult
    func setFromBase64(_ b64: String) -> Bool {
        if b64.isEmpty || b64.count > 750_000 {
            return false
        }
        guard let raw = Data(base64Encoded: b64),
              raw.count <= Self.maxUtf8Bytes,
              let text = String(data: raw, encoding: .utf8),
              !text.isEmpty else {
            return false
        }
        let pb = NSPasteboard.general
        pb.clearContents()
        let ok = pb.setString(text, forType: .string)
        lastChangeCount = pb.changeCount
        return ok
    }

    func pollOutgoingClipboardJsonLine(secureInputActive: Bool) -> String? {
        let pb = NSPasteboard.general
        let currentCount = pb.changeCount
        if currentCount == lastChangeCount {
            return nil
        }
        lastChangeCount = currentCount
        if secureInputActive || isConcealedPasteboard(pb) {
            return nil
        }
        guard let text = pb.string(forType: .string), !text.isEmpty else {
            return nil
        }
        let utf8Data = Data(text.utf8)
        if utf8Data.count > Self.maxUtf8Bytes {
            return nil
        }
        let b64 = utf8Data.base64EncodedString()
        return "{\"v\":1,\"type\":\"clipboard\",\"b64\":\"\(b64)\"}\n"
    }
}

let clipboardBridge = ClipboardBridge()
var clients: [Int32] = []
var clientReadBuffers: [Int32: Data] = [:]
var pluginSubscribedClients = Set<Int32>()
var lastSnap: TextContextSnapshot? = nil
var lastHeartbeat = Date()

func extractJsonInt(_ line: String, key: String) -> Int? {
    let needle = "\"\(key)\":"
    guard let range = line.range(of: needle) else { return nil }
    var idx = range.upperBound
    while idx < line.endIndex && (line[idx] == " " || line[idx] == "\t") {
        idx = line.index(after: idx)
    }
    var numStr = ""
    if idx < line.endIndex && (line[idx] == "-" || line[idx] == "+") {
        numStr.append(line[idx])
        idx = line.index(after: idx)
    }
    while idx < line.endIndex && line[idx].isNumber {
        numStr.append(line[idx])
        idx = line.index(after: idx)
    }
    return Int(numStr)
}

func extractJsonString(_ line: String, key: String) -> String? {
    let needle = "\"\(key)\""
    guard let keyRange = line.range(of: needle) else { return nil }
    var idx = keyRange.upperBound
    while idx < line.endIndex && (line[idx] == " " || line[idx] == "\t") {
        idx = line.index(after: idx)
    }
    guard idx < line.endIndex && line[idx] == ":" else { return nil }
    idx = line.index(after: idx)
    while idx < line.endIndex && (line[idx] == " " || line[idx] == "\t") {
        idx = line.index(after: idx)
    }
    guard idx < line.endIndex && line[idx] == "\"" else { return nil }
    idx = line.index(after: idx)
    var out = ""
    while idx < line.endIndex {
        let ch = line[idx]
        if ch == "\\" {
            let nextIdx = line.index(after: idx)
            guard nextIdx < line.endIndex else { return nil }
            let esc = line[nextIdx]
            switch esc {
            case "\"": out.append("\"")
            case "\\": out.append("\\")
            case "/": out.append("/")
            case "n": out.append("\n")
            case "r": out.append("\r")
            case "t": out.append("\t")
            default: out.append(esc)
            }
            idx = line.index(after: nextIdx)
            continue
        }
        if ch == "\"" {
            return out
        }
        out.append(ch)
        idx = line.index(after: idx)
    }
    return nil
}

func injectPixelScroll(dy: Int, dx: Int) {
    let clampedDy = max(-1200, min(1200, dy))
    let clampedDx = max(-1200, min(1200, dx))
    if clampedDy == 0 && clampedDx == 0 {
        return
    }
    if let ev = CGEvent(
        scrollWheelEvent2Source: nil,
        units: .pixel,
        wheelCount: 2,
        wheel1: Int32(clampedDy),
        wheel2: Int32(clampedDx),
        wheel3: 0
    ) {
        ev.post(tap: .cghidEventTap)
    }
}

func handleClientCommandLine(_ line: String,
                             socket: Int32,
                             inspector: AccessibilityInspector,
                             clipboard: ClipboardBridge) -> Bool {
    if line.contains("\"plugin_hello\"") {
        pluginSubscribedClients.insert(socket)
        let replay = pluginBroker.replayMessages(
            for: socket, bundleToContexts: inspector.bundleToScrollContexts)
        for msg in replay {
            _ = sendAllNonBlocking(fd: socket, bytes: msg.payload)
        }
        return false
    }
    if line.contains("\"plugin_event\"") {
        if pluginSubscribedClients.contains(socket) {
            let isSecure = (lastSnap?.secure ?? false) || IsSecureEventInputEnabled()
            pluginBroker.handleViewerEvent(line, secure: isSecure)
        }
        return false
    }
#if MIRROR_LEARNING
    if line == "{\"cmd\":\"learn_open\"}" {
        if learner.enabled { viewerLeases[socket] = ProcessInfo.processInfo.systemUptime + 6 }
        return false
    }
    if line == "{\"cmd\":\"learn_close\"}" {
        viewerLeases.removeValue(forKey: socket)
        return false
    }
    if line.contains("\"learn_wheel\"") {
        if line.utf8.count <= 256, let expiry = viewerLeases[socket], expiry > ProcessInfo.processInfo.systemUptime {
            let s = inspector.captureSnapshot()
            if !s.secure && s.axTrusted && s.windowRect.valid {
                learner.feedback(line, context: s.scrollContext, bundle: s.localBundle)
            }
        }
        return false
    }
#endif
    if line.contains("\"toggle_lang\"") {
        _ = inspector.toggleInputLanguage()
        return true
    }
    if line.contains("\"scroll\"") {
        let dy = extractJsonInt(line, key: "dy") ?? 0
        let dx = extractJsonInt(line, key: "dx") ?? 0
        injectPixelScroll(dy: dy, dx: dx)
        return false
    }
    if line.contains("\"set_clipboard\"") {
        if let b64 = extractJsonString(line, key: "b64") {
            _ = clipboard.setFromBase64(b64)
        }
        return false
    }
    if line.contains("\"set_display\"") {
        if let w = extractJsonInt(line, key: "w"),
           let h = extractJsonInt(line, key: "h"),
           w > 0 && h > 0 {
            let scale = extractJsonInt(line, key: "scale") ?? 1
            if virtualDisplayManager.requestDisplay(pixelW: w, pixelH: h, scale: scale, socket: socket) {
                return true
            }
        }
        return false
    }
    if line.contains("\"clear_display\"") {
        if virtualDisplayManager.releaseDisplay(socket: socket) {
            return true
        }
        return false
    }
    return false
}

func serveIteration() {
#if MIRROR_LEARNING
    let uptime = ProcessInfo.processInfo.systemUptime
    viewerLeases = viewerLeases.filter { clients.contains($0.key) && $0.value > uptime }
    if viewerLeases.isEmpty { learner.disconnect() }
    learner.tick(trusted: AXIsProcessTrusted())
#endif
    let hadClientsBeforeAccept = !clients.isEmpty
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
        clientReadBuffers[cfd] = Data()

        let snap = inspector.captureSnapshot()
        lastSnap = snap
        lastHeartbeat = Date()
        let payload = Array(snap.toJsonLine().utf8)
        if !sendAllNonBlocking(fd: cfd, bytes: payload) {
            Darwin.close(cfd)
            clientReadBuffers.removeValue(forKey: cfd)
            clients.removeLast()
        }
    }
    if !hadClientsBeforeAccept && !clients.isEmpty {
        clipboardBridge.syncBaseline()
    }

    if clients.isEmpty {
        _ = pluginBroker.step(
            subscribedViewers: 0,
            frontBundle: nil,
            frontContext: 0,
            secure: false,
            bundleToContexts: inspector.bundleToScrollContexts)
        var pfds = [pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0)]
        pfds.append(contentsOf: pluginBroker.pollFds())
        _ = Darwin.poll(&pfds, nfds_t(pfds.count), 200)
        return
    }

    // Drain any incoming commands (e.g. toggle_lang, scroll, set_clipboard) non-blockingly.
    var aliveClients: [Int32] = []
    aliveClients.reserveCapacity(clients.count)
    var commandTriggered = false
    var readBuf = [UInt8](repeating: 0, count: 16384)

    for cfd in clients {
        var closed = false
        while true {
            let n = Darwin.recv(cfd, &readBuf, readBuf.count, MSG_DONTWAIT)
            if n > 0 {
                var acc = clientReadBuffers[cfd] ?? Data()
                acc.append(contentsOf: readBuf[0..<n])
                while let nl = acc.firstIndex(of: 0x0A) {
                    let lineData = acc.subdata(in: acc.startIndex..<nl)
                    acc.removeSubrange(acc.startIndex...nl)
                    if let rawLine = String(data: lineData, encoding: .utf8) {
                        let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
                        if !line.isEmpty && handleClientCommandLine(
                            line, socket: cfd, inspector: inspector, clipboard: clipboardBridge) {
                            commandTriggered = true
                        }
                    }
                }
                if acc.count > 1_500_000 {
                    acc.removeAll(keepingCapacity: true)
                }
                clientReadBuffers[cfd] = acc
                if n < readBuf.count {
                    break
                }
            } else if n == 0 {
                closed = true
                break
            } else {
                if errno == EINTR {
                    continue
                }
                if errno != EAGAIN && errno != EWOULDBLOCK {
                    closed = true
                }
                break
            }
        }
        if closed {
            Darwin.close(cfd)
            clientReadBuffers.removeValue(forKey: cfd)
            pluginSubscribedClients.remove(cfd)
            _ = virtualDisplayManager.releaseDisplay(socket: cfd)
        } else {
            aliveClients.append(cfd)
        }
    }
    clients = aliveClients

    if clients.isEmpty {
        _ = virtualDisplayManager.releaseAll()
        lastSnap = nil
        return
    }

    if inspector.enforcePendingLanguageSwitch() {
        commandTriggered = true
    }

    var snap = inspector.captureSnapshot()
#if MIRROR_LEARNING
    snap.learned = learner.focus(bundle: snap.localBundle, context: snap.scrollContext,
                                 allowed: !viewerLeases.isEmpty && snap.axTrusted && !snap.secure &&
                                    snap.windowRect.valid && snap.windowContext > 0)
    snap.learned.visibleWindow = inspector.visiblePrior(snap, active: learner.enabled && !viewerLeases.isEmpty)
#endif
    let now = Date()
    let changed = commandTriggered || (lastSnap != snap)
    let heartbeatDue = now.timeIntervalSince(lastHeartbeat) >= 1.0

    var outgoingPayloads: [[UInt8]] = []
    if changed || heartbeatDue {
        lastSnap = snap
        lastHeartbeat = now
        outgoingPayloads.append(Array(snap.toJsonLine().utf8))
    }
    if let clipLine = clipboardBridge.pollOutgoingClipboardJsonLine(secureInputActive: snap.secure) {
        outgoingPayloads.append(Array(clipLine.utf8))
    }

    let pluginMsgs = pluginBroker.step(
        subscribedViewers: pluginSubscribedClients.count,
        frontBundle: snap.secure ? nil : inspector.currentFrontBundle,
        frontContext: snap.secure ? 0 : snap.scrollContext,
        secure: snap.secure,
        bundleToContexts: inspector.bundleToScrollContexts)

    if !outgoingPayloads.isEmpty || !pluginMsgs.isEmpty {
        var nextAlive: [Int32] = []
        nextAlive.reserveCapacity(clients.count)
        for cfd in clients {
            var ok = true
            for payload in outgoingPayloads {
                if !sendAllNonBlocking(fd: cfd, bytes: payload) {
                    ok = false
                    break
                }
            }
            if ok && pluginSubscribedClients.contains(cfd) {
                for pm in pluginMsgs {
                    if let targets = pm.targetFds, !targets.contains(cfd) {
                        continue
                    }
                    if !sendAllNonBlocking(fd: cfd, bytes: pm.payload) {
                        ok = false
                        break
                    }
                }
            }
            if ok {
                nextAlive.append(cfd)
            } else {
                Darwin.close(cfd)
                clientReadBuffers.removeValue(forKey: cfd)
                pluginSubscribedClients.remove(cfd)
                _ = virtualDisplayManager.releaseDisplay(socket: cfd)
            }
        }
        clients = nextAlive
    }

    if clients.isEmpty {
        _ = virtualDisplayManager.releaseAll()
        lastSnap = nil
        return
    }

    // Wait up to 30ms for AX/language polling, but wake up IMMEDIATELY (<0.1ms)
    // whenever any connected viewer sends a command, a new client connects, or a sidecar writes.
    var pfds: [pollfd] = []
    pfds.reserveCapacity(1 + clients.count + 4)
    pfds.append(pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0))
    for cfd in clients {
        pfds.append(pollfd(fd: cfd, events: Int16(POLLIN), revents: 0))
    }
    pfds.append(contentsOf: pluginBroker.pollFds())
    _ = Darwin.poll(&pfds, nfds_t(pfds.count), 30)
}

while true {
    // The command-line server has no AppKit event loop to drain temporary objects.
    autoreleasepool(invoking: serveIteration)
}
#endif
