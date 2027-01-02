import CoreGraphics
import Foundation

// Manages an on-demand CGVirtualDisplay ("Mac Mirror Display") that matches the connected
// Windows viewer's display resolution/aspect ratio, and tears it down immediately on
// disconnect, explicit clear, or helper shutdown so macOS always restores its original display.
final class VirtualDisplayManager {
    private let lock = NSLock()
    private var handle: OpaquePointer? = nil
    private var ownerSocket: Int32 = -1
    private var activeLogicalW: UInt32 = 0
    private var activeLogicalH: UInt32 = 0
    private var activeHiDPI: Bool = false
    private var activeMaxPixelW: UInt32 = 0
    private var activeMaxPixelH: UInt32 = 0
    private var activeDisplayID: CGDirectDisplayID = kCGNullDirectDisplay

    private static let minPixelW = 640
    private static let maxPixelW = 5120
    private static let minPixelH = 480
    private static let maxPixelH = 2880

    struct TargetMode: Equatable {
        let logicalW: UInt32
        let logicalH: UInt32
        let hiDPI: Bool
        let pixelW: UInt32
        let pixelH: UInt32
    }

    static func normalizeTarget(pixelW: Int, pixelH: Int, scale: Int) -> TargetMode {
        let clampedW = max(minPixelW, min(maxPixelW, pixelW)) & ~1
        let clampedH = max(minPixelH, min(maxPixelH, pixelH)) & ~1
        let useHiDPI = (scale >= 2) && (clampedW >= 1600) && (clampedH >= 960)
        if useHiDPI {
            let lw = max(640, (clampedW / 2) & ~1)
            let lh = max(480, (clampedH / 2) & ~1)
            return TargetMode(
                logicalW: UInt32(lw),
                logicalH: UInt32(lh),
                hiDPI: true,
                pixelW: UInt32(lw * 2),
                pixelH: UInt32(lh * 2)
            )
        }
        return TargetMode(
            logicalW: UInt32(clampedW),
            logicalH: UInt32(clampedH),
            hiDPI: false,
            pixelW: UInt32(clampedW),
            pixelH: UInt32(clampedH)
        )
    }

    deinit {
        _ = releaseAll()
    }

    func backingScale(for displayID: CGDirectDisplayID) -> Double? {
        lock.lock()
        defer { lock.unlock() }
        if handle != nil && activeDisplayID != kCGNullDirectDisplay && activeDisplayID == displayID {
            return activeHiDPI ? 2.0 : 1.0
        }
        return nil
    }

    var currentDisplayID: CGDirectDisplayID? {
        lock.lock()
        defer { lock.unlock() }
        guard handle != nil, activeDisplayID != kCGNullDirectDisplay else { return nil }
        return activeDisplayID
    }

    private func singleDisplayAlreadyMatches(_ target: TargetMode) -> Bool {
        var ids = [CGDirectDisplayID](repeating: 0, count: 16)
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count) == .success, count == 1 else {
            return false
        }
        let did = ids[0]
        let b = CGDisplayBounds(did)
        let wDiff = abs(Int(round(b.width)) - Int(target.logicalW))
        let hDiff = abs(Int(round(b.height)) - Int(target.logicalH))
        guard wDiff <= 4 && hDiff <= 4 else { return false }

        if let mode = CGDisplayCopyDisplayMode(did) {
            let pw = mode.pixelWidth
            let ph = mode.pixelHeight
            if pw > 0 && ph > 0 {
                let isModeHiDPI = (Double(pw) / max(1.0, Double(mode.width))) >= 1.5
                if isModeHiDPI != target.hiDPI {
                    return false
                }
            }
        }
        return true
    }

    @discardableResult
    func requestDisplay(pixelW: Int, pixelH: Int, scale: Int, socket: Int32) -> Bool {
        let target = Self.normalizeTarget(pixelW: pixelW, pixelH: pixelH, scale: scale)

        lock.lock()
        defer { lock.unlock() }

        if handle == nil {
            if singleDisplayAlreadyMatches(target) {
                return false
            }
        } else {
            ownerSocket = socket
            if activeLogicalW == target.logicalW &&
                activeLogicalH == target.logicalH &&
                activeHiDPI == target.hiDPI {
                if activeDisplayID != kCGNullDirectDisplay {
                    _ = mm_vd_set_main_display(activeDisplayID)
                }
                return false
            }
            // Reuse existing virtual display if backing pixel capacity is large enough.
            if target.pixelW <= activeMaxPixelW && target.pixelH <= activeMaxPixelH,
               let h = handle,
               mm_vd_apply(h, target.logicalW, target.logicalH, target.hiDPI) {
                activeLogicalW = target.logicalW
                activeLogicalH = target.logicalH
                activeHiDPI = target.hiDPI
                if activeDisplayID != kCGNullDirectDisplay {
                    _ = mm_vd_set_main_display(activeDisplayID)
                }
                return true
            }
            // Need larger maxPixelsWide/High: recreate cleanly.
            mm_vd_destroy(handle)
            handle = nil
            activeDisplayID = kCGNullDirectDisplay
        }

        // Reserve up to 3840x2160 (or target if larger) so later resizes can apply in-place.
        let allocMaxW = max(target.pixelW, 3840)
        let allocMaxH = max(target.pixelH, 2160)
        guard let created = mm_vd_create(
            target.logicalW,
            target.logicalH,
            target.hiDPI,
            allocMaxW,
            allocMaxH,
            "Mac Mirror Display"
        ) else {
            return false
        }

        handle = created
        ownerSocket = socket
        activeLogicalW = target.logicalW
        activeLogicalH = target.logicalH
        activeHiDPI = target.hiDPI
        activeMaxPixelW = allocMaxW
        activeMaxPixelH = allocMaxH
        activeDisplayID = CGDirectDisplayID(mm_vd_display_id(created))

        if activeDisplayID != kCGNullDirectDisplay {
            // Brief settle for WindowServer to register the virtual display before promoting to main.
            usleep(120_000)
            _ = mm_vd_set_main_display(activeDisplayID)
        }
        return true
    }

    @discardableResult
    func releaseDisplay(socket: Int32) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard handle != nil, ownerSocket == socket else { return false }
        destroyLocked()
        return true
    }

    @discardableResult
    func releaseAll() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard handle != nil else { return false }
        destroyLocked()
        return true
    }

    private func destroyLocked() {
        if let h = handle {
            mm_vd_destroy(h)
        }
        handle = nil
        ownerSocket = -1
        activeLogicalW = 0
        activeLogicalH = 0
        activeHiDPI = false
        activeMaxPixelW = 0
        activeMaxPixelH = 0
        activeDisplayID = kCGNullDirectDisplay
    }
}
