import AppKit
import ScreenCaptureKit
import VideoToolbox
import CoreMedia
import Darwin

private func fail(_ code: Int32) -> Never { exit(code) }
private func be<T: FixedWidthInteger>(_ n: T) -> Data {
    var v = n.bigEndian
    return withUnsafeBytes(of: &v) { Data($0) }
}

@available(macOS 13.0, *)
private final class VideoSender: NSObject, SCStreamOutput, SCStreamDelegate {
    let queue = DispatchQueue(label: "video.capture", qos: .userInteractive)
    let send = DispatchQueue(label: "video.write", qos: .userInitiated)
    let slots = DispatchSemaphore(value: 3)
    var encoder: VTCompressionSession!
    var stream: SCStream!
    var file: FileHandle!
    var timer: DispatchSourceTimer!
    var lastOutput = DispatchTime.now().uptimeNanoseconds
    var mainID: CGDirectDisplayID = 0
    var dropped: UInt32 = 0
    var idle: UInt32 = 0
    var priorWrite: UInt32 = 0

    func write(_ payload: Data, _ usec: UInt32, _ skipped: UInt32, capture: UInt64 = 0, idleCount: UInt32 = 0) {
        var packet = be(UInt32(payload.count))
        packet.append(be(usec))
        packet.append(be(skipped))
        packet.append(be(capture))
        let dispatchTime = DispatchTime.now().uptimeNanoseconds
        packet.append(be(dispatchTime))
        packet.append(be(priorWrite))
        packet.append(be(idleCount))
        packet.append(payload)
        do { try file.write(contentsOf: packet) } catch { fail(9) }
        lastOutput = DispatchTime.now().uptimeNanoseconds
        priorWrite = UInt32(clamping: (lastOutput - dispatchTime)/1000)
    }

    func encoded(_ sample: CMSampleBuffer, start: UInt64, skipped: UInt32, idleCount: UInt32) {
        guard let block = sample.dataBuffer, let format = sample.formatDescription else { fail(20) }
        var data = Data()
        let prefix = Data([0,0,0,1])
        let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[String:Any]]
        if attachments?.first?[kCMSampleAttachmentKey_NotSync as String] as? Bool != true {
            for i in 0...1 {
                var ptr: UnsafePointer<UInt8>?
                var size = 0
                var header: Int32 = 0
                guard CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, parameterSetIndex: i,
                    parameterSetPointerOut: &ptr, parameterSetSizeOut: &size,
                    parameterSetCountOut: nil, nalUnitHeaderLengthOut: &header) == noErr,
                    let ptr = ptr, header == 4 else { fail(21) }
                data.append(prefix)
                data.append(ptr, count: size)
            }
        }
        var raw = Data(count: CMBlockBufferGetDataLength(block))
        let length = raw.count
        guard length > 0, raw.withUnsafeMutableBytes({ bytes in
            CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: length, destination: bytes.baseAddress!)
        }) == noErr else { fail(22) }
        var pos = 0
        while pos + 4 <= length {
            let size = raw[pos..<pos+4].reduce(0) { $0 * 256 + Int($1) }
            pos += 4
            guard size > 0 && pos + size <= length else { fail(23) }
            data.append(prefix)
            data.append(raw[pos..<pos+size])
            pos += size
        }
        let us = UInt32(clamping: (DispatchTime.now().uptimeNanoseconds - start) / 1000)
        send.async { [self, data] in
            write(data, us, skipped, capture:start, idleCount:idleCount)
            slots.signal()
        }
    }

    func stream(_ stream: SCStream, didStopWithError error: Error) { fail(24) }
    func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, sample.isValid, let pixel = sample.imageBuffer,
              let meta = (CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false)
                as? [[SCStreamFrameInfo:Any]])?.first,
              meta[.status] as? Int == SCFrameStatus.complete.rawValue else { idle &+= 1; return }
        let idleCount = idle
        guard slots.wait(timeout: .now()) == .success else { dropped &+= 1; return }
        let start = DispatchTime.now().uptimeNanoseconds
        let skipped = dropped
        let status = VTCompressionSessionEncodeFrame(encoder, imageBuffer: pixel,
            presentationTimeStamp: sample.presentationTimeStamp, duration: .invalid,
            frameProperties: nil, infoFlagsOut: nil) { [self] status, flags, result in
                guard status == noErr, let result = result else { slots.signal(); return }
                encoded(result, start: start, skipped: skipped, idleCount: idleCount)
            }
        if status != noErr { fail(25) }
    }

    func run(_ path: String) async throws {
        var st = stat()
        guard path.hasPrefix("/tmp/mac-mirror."), path.hasSuffix("/video"), lstat(path,&st) == 0, (st.st_mode & S_IFMT) == S_IFIFO, st.st_uid == getuid(),
              let output = FileHandle(forWritingAtPath: path) else { fail(10) }
        file = output
        guard CGPreflightScreenCaptureAccess() else {fail(11)}
        mainID = CGMainDisplayID()
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        guard let d = content.displays.first(where: {$0.displayID == mainID}),
              d.width == 1920, d.height == 1080 else {fail(12)}
        let spec = [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true] as CFDictionary
        var session: VTCompressionSession?
        guard VTCompressionSessionCreate(allocator: nil, width: 1920, height: 1080,
            codecType: kCMVideoCodecType_H264, encoderSpecification: spec,
            imageBufferAttributes: nil, compressedDataAllocator: nil, outputCallback: nil,
            refcon: nil, compressionSessionOut: &session) == noErr, let session = session else {fail(13)}
        encoder = session
        let settings: [CFString:Any] = [
            kVTCompressionPropertyKey_RealTime: true, kVTCompressionPropertyKey_AllowFrameReordering: false,
            kVTCompressionPropertyKey_ProfileLevel: kVTProfileLevel_H264_High_AutoLevel,
            kVTCompressionPropertyKey_ExpectedFrameRate: 60, kVTCompressionPropertyKey_MaxKeyFrameInterval: 240,
            kVTCompressionPropertyKey_AverageBitRate: 6600000,
            kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration: 4]
        guard VTSessionSetProperties(session,propertyDictionary: settings as CFDictionary) == 0,
              VTCompressionSessionPrepareToEncodeFrames(session) == noErr else {fail(14)}
        let config = SCStreamConfiguration()
        config.width = 1920; config.height = 1080
        config.minimumFrameInterval = CMTime(value: 1,timescale: 60)
        config.queueDepth = 5
        config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        config.showsCursor = false
        config.capturesAudio = false
        stream = SCStream(filter: SCContentFilter(display:d, excludingWindows:[]), configuration:config, delegate:self)
        try stream.addStreamOutput(self,type:.screen,sampleHandlerQueue:queue)
        try await stream.startCapture()
        timer = DispatchSource.makeTimerSource(queue:send)
        timer.schedule(deadline:.now()+1, repeating:.milliseconds(500))
        timer.setEventHandler { [self] in
            guard CGMainDisplayID() == mainID && CGDisplayPixelsWide(mainID)==1920 && CGDisplayPixelsHigh(mainID)==1080 else {fail(15)}
            if DispatchTime.now().uptimeNanoseconds - lastOutput > 400000000 {write(Data(),0,0)}
        }
        timer.resume()
    }
}

func runVideoCommandIfRequested() {
    let args = CommandLine.arguments
    guard args.count > 1, ["--authorize-video", "--send-video"].contains(args[1]) else { return }
    guard #available(macOS 13.0, *) else { fail(2) }
    let app = NSApplication.shared
    app.setActivationPolicy(.accessory)
    if args[1] == "--authorize-video" {
        app.activate(ignoringOtherApps: true)
        exit(CGPreflightScreenCaptureAccess() || CGRequestScreenCaptureAccess() ? 0 : 11)
    }
    guard args.count == 3 else { fail(1) }
    signal(SIGPIPE, SIG_IGN)
    let sender = VideoSender()
    Task {
        do { try await sender.run(args[2]) } catch { fail(16) }
    }
    withExtendedLifetime(sender) { app.run() }
    exit(0)
}
