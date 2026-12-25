import CoreAudio
import CoreFoundation
import Darwin
import Foundation

// AudioBridge: Bidirectional TCP audio server (MMA1 protocol, default port 5902) for mac-mirror-helper.
//
// Communicates with MacMirrorAudio.driver inside coreaudiod via official CoreAudio custom
// properties (kAudioObjectPropertyCustomPropertyInfoList / CFPropertyListRef), requiring zero
// Microphone TCC prompts and zero filesystem/sandbox hacks.

enum AudioProto {
    static let magic: [UInt8] = [0x4D, 0x4D, 0x41, 0x31]  // "MMA1"
    static let handshakeSize = 8
    static let headerSize = 8
    static let maxPayloadBytes = 16384
    static let frameChunk20Ms = 960

    static let flagSpeaker: UInt8 = 0x01
    static let flagMic: UInt8 = 0x02
    static let flagAdpcm: UInt8 = 0x04

    static let serverFlagMicDemand: UInt8 = 0x01
    static let serverFlagSpkActive: UInt8 = 0x02
    static let serverFlagMicDrvReady: UInt8 = 0x04
    static let serverFlagSpkDrvReady: UInt8 = 0x08

    static let pktSpeakerPcm16: UInt8 = 0x01
    static let pktMicPcm16: UInt8 = 0x02
    static let pktSpeakerAdpcm: UInt8 = 0x03
    static let pktMicAdpcm: UInt8 = 0x04
    static let pktControl: UInt8 = 0x05
    static let pktKeepalive: UInt8 = 0x06
}

// Bit-exact IMA ADPCM codec matching mac_mirror_viewer/core_client/audio_protocol.cpp.
struct ImaAdpcmCodec {
    static let stepTable: [Int32] = [
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
        19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
        50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
        130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
        337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
        876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
        2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
        5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
    ]

    static let indexTable: [Int32] = [
        -1, -1, -1, -1, 2, 4, 6, 8,
        -1, -1, -1, -1, 2, 4, 6, 8
    ]

    var stepIndex: [Int32] = [0, 0]

    mutating func reset() {
        stepIndex = [0, 0]
    }

    @inline(__always)
    private static func clamp(_ v: Int32, _ lo: Int32, _ hi: Int32) -> Int32 {
        if v < lo { return lo }
        if v > hi { return hi }
        return v
    }

    @inline(__always)
    private static func encodeNibble(_ sample: Int16, predictor: inout Int32, stepIdx: inout Int32) -> UInt8 {
        var step = stepTable[Int(stepIdx)]
        var diff = Int32(sample) - predictor
        var nibble: UInt8 = 0
        if diff < 0 {
            nibble = 8
            diff = -diff
        }
        var vpdiff = step >> 3
        if diff >= step {
            nibble |= 4
            diff -= step
            vpdiff += step
        }
        step >>= 1
        if diff >= step {
            nibble |= 2
            diff -= step
            vpdiff += step
        }
        step >>= 1
        if diff >= step {
            nibble |= 1
            vpdiff += step
        }
        if (nibble & 8) != 0 {
            predictor -= vpdiff
        } else {
            predictor += vpdiff
        }
        predictor = clamp(predictor, -32768, 32767)
        stepIdx = clamp(stepIdx + indexTable[Int(nibble & 0x0F)], 0, 88)
        return nibble
    }

    @inline(__always)
    private static func decodeNibble(_ nibble: UInt8, predictor: inout Int32, stepIdx: inout Int32) -> Int16 {
        let step = stepTable[Int(stepIdx)]
        var vpdiff = step >> 3
        if (nibble & 4) != 0 { vpdiff += step }
        if (nibble & 2) != 0 { vpdiff += (step >> 1) }
        if (nibble & 1) != 0 { vpdiff += (step >> 2) }
        if (nibble & 8) != 0 {
            predictor -= vpdiff
        } else {
            predictor += vpdiff
        }
        predictor = clamp(predictor, -32768, 32767)
        stepIdx = clamp(stepIdx + indexTable[Int(nibble & 0x0F)], 0, 88)
        return Int16(predictor)
    }

    mutating func encode(pcm: [Int16], channels: Int) -> [UInt8]? {
        guard channels == 1 || channels == 2 else { return nil }
        let frameCount = pcm.count / channels
        guard frameCount > 0 && frameCount <= 8192 && pcm.count == frameCount * channels else { return nil }

        let headerBytes = 2 + 4 * channels
        let remNibbles = (frameCount - 1) * channels
        let bodyBytes = (remNibbles + 1) / 2
        var out = [UInt8](repeating: 0, count: headerBytes + bodyBytes)

        out[0] = UInt8(frameCount & 0xFF)
        out[1] = UInt8((frameCount >> 8) & 0xFF)

        var predictor: [Int32] = [0, 0]
        var sidx: [Int32] = [0, 0]
        for c in 0..<channels {
            predictor[c] = Int32(pcm[c])
            sidx[c] = Self.clamp(stepIndex[c], 0, 88)
            let p16 = UInt16(bitPattern: Int16(predictor[c]))
            let off = 2 + 4 * c
            out[off + 0] = UInt8(p16 & 0xFF)
            out[off + 1] = UInt8((p16 >> 8) & 0xFF)
            out[off + 2] = UInt8(sidx[c])
            out[off + 3] = 0
        }

        var nibbleIdx = 0
        if frameCount > 1 {
            for f in 1..<frameCount {
                for c in 0..<channels {
                    let nib = Self.encodeNibble(pcm[f * channels + c], predictor: &predictor[c], stepIdx: &sidx[c])
                    let bytePos = headerBytes + (nibbleIdx >> 1)
                    if (nibbleIdx & 1) == 0 {
                        out[bytePos] = nib & 0x0F
                    } else {
                        out[bytePos] |= (nib & 0x0F) << 4
                    }
                    nibbleIdx += 1
                }
            }
        }

        for c in 0..<channels {
            stepIndex[c] = sidx[c]
        }
        return out
    }

    static func decode(data: [UInt8], channels: Int) -> [Int16]? {
        guard channels == 1 || channels == 2 else { return nil }
        let headerBytes = 2 + 4 * channels
        guard data.count >= headerBytes else { return nil }
        let frameCount = Int(data[0]) | (Int(data[1]) << 8)
        guard frameCount > 0 && frameCount <= 8192 else { return nil }
        let remNibbles = (frameCount - 1) * channels
        let needBytes = headerBytes + (remNibbles + 1) / 2
        guard data.count >= needBytes else { return nil }

        var out = [Int16](repeating: 0, count: frameCount * channels)
        var predictor: [Int32] = [0, 0]
        var sidx: [Int32] = [0, 0]
        for c in 0..<channels {
            let off = 2 + 4 * c
            let p16 = UInt16(data[off + 0]) | (UInt16(data[off + 1]) << 8)
            predictor[c] = Int32(Int16(bitPattern: p16))
            sidx[c] = clamp(Int32(data[off + 2]), 0, 88)
            out[c] = Int16(predictor[c])
        }

        var nibbleIdx = 0
        if frameCount > 1 {
            for f in 1..<frameCount {
                for c in 0..<channels {
                    let b = data[headerBytes + (nibbleIdx >> 1)]
                    let nib = ((nibbleIdx & 1) == 0) ? (b & 0x0F) : ((b >> 4) & 0x0F)
                    out[f * channels + c] = decodeNibble(nib, predictor: &predictor[c], stepIdx: &sidx[c])
                    nibbleIdx += 1
                }
            }
        }
        return out
    }

    static func isSilent(_ pcm: [Int16], threshold: Int32 = 16) -> Bool {
        for s in pcm {
            let v = Int32(s)
            if (v < 0 ? -v : v) > threshold {
                return false
            }
        }
        return true
    }
}

final class CoreAudioMirrorDriver {
    static let micUID = "com.taeyoung.mac-mirror.audio.mic"
    static let spkUID = "com.taeyoung.mac-mirror.audio.speaker"

    private static let propMicWritePcm16: AudioObjectPropertySelector = 0x4D4D4D57  // 'MMMW'
    private static let propMicStatus: AudioObjectPropertySelector     = 0x4D4D4D53  // 'MMMS'
    private static let propSpkReadPcm16: AudioObjectPropertySelector  = 0x4D4D5352  // 'MMSR'
    private static let propSpkStatus: AudioObjectPropertySelector     = 0x4D4D5353  // 'MMSS'

    private(set) var micDeviceID: AudioDeviceID = kAudioObjectUnknown
    private(set) var spkDeviceID: AudioDeviceID = kAudioObjectUnknown
    private var lastDiscoveryTime: TimeInterval = 0

    private var savedDefaultOutputID: AudioDeviceID = kAudioObjectUnknown
    private var savedDefaultSystemOutputID: AudioDeviceID = kAudioObjectUnknown
    private var savedDefaultInputID: AudioDeviceID = kAudioObjectUnknown
    private let switchLock = NSLock()

    var hasMicDriver: Bool { micDeviceID != kAudioObjectUnknown }
    var hasSpeakerDriver: Bool { spkDeviceID != kAudioObjectUnknown }

    func discoverDevices(force: Bool = false) {
        let now = ProcessInfo.processInfo.systemUptime
        if !force && hasMicDriver && hasSpeakerDriver {
            return
        }
        if !force && now - lastDiscoveryTime < 2.0 {
            return
        }
        lastDiscoveryTime = now
        micDeviceID = translateUID(Self.micUID)
        spkDeviceID = translateUID(Self.spkUID)
    }

    private func translateUID(_ uid: String) -> AudioDeviceID {
        var devID: AudioDeviceID = kAudioObjectUnknown
        var cfUID: CFString = uid as CFString
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyTranslateUIDToDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        let status = withUnsafePointer(to: &cfUID) { uidPtr in
            AudioObjectGetPropertyData(
                AudioObjectID(kAudioObjectSystemObject),
                &addr,
                UInt32(MemoryLayout<CFString>.size),
                uidPtr,
                &size,
                &devID
            )
        }
        return (status == noErr) ? devID : kAudioObjectUnknown
    }

    private func isDeviceAlive(_ devID: AudioDeviceID) -> Bool {
        guard devID != kAudioObjectUnknown else { return false }
        var alive: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDeviceIsAlive,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(devID, &addr, 0, nil, &size, &alive)
        return st == noErr && alive != 0
    }

    private func getDefaultDevice(selector: AudioObjectPropertySelector) -> AudioDeviceID {
        var devID: AudioDeviceID = kAudioObjectUnknown
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &devID)
        return (st == noErr) ? devID : kAudioObjectUnknown
    }

    @discardableResult
    private func setDefaultDevice(selector: AudioObjectPropertySelector, deviceID: AudioDeviceID) -> Bool {
        guard deviceID != kAudioObjectUnknown else { return false }
        var devID = deviceID
        var addr = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectSetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &addr,
            0,
            nil,
            UInt32(MemoryLayout<AudioDeviceID>.size),
            &devID
        )
        return st == noErr
    }

    func applyAutoSwitch(enableSpeaker: Bool, enableMic: Bool) {
        switchLock.lock()
        defer { switchLock.unlock() }

        if enableSpeaker && spkDeviceID != kAudioObjectUnknown {
            let curOut = getDefaultDevice(selector: kAudioHardwarePropertyDefaultOutputDevice)
            if curOut != spkDeviceID {
                if savedDefaultOutputID == kAudioObjectUnknown && curOut != kAudioObjectUnknown {
                    savedDefaultOutputID = curOut
                }
                _ = setDefaultDevice(selector: kAudioHardwarePropertyDefaultOutputDevice, deviceID: spkDeviceID)
            }
            let curSys = getDefaultDevice(selector: kAudioHardwarePropertyDefaultSystemOutputDevice)
            if curSys != spkDeviceID {
                if savedDefaultSystemOutputID == kAudioObjectUnknown && curSys != kAudioObjectUnknown {
                    savedDefaultSystemOutputID = curSys
                }
                _ = setDefaultDevice(selector: kAudioHardwarePropertyDefaultSystemOutputDevice, deviceID: spkDeviceID)
            }
        } else if !enableSpeaker && savedDefaultOutputID != kAudioObjectUnknown {
            restoreSpeakerLocked()
        }

        if enableMic && micDeviceID != kAudioObjectUnknown {
            let curIn = getDefaultDevice(selector: kAudioHardwarePropertyDefaultInputDevice)
            if curIn != micDeviceID {
                if savedDefaultInputID == kAudioObjectUnknown && curIn != kAudioObjectUnknown {
                    savedDefaultInputID = curIn
                }
                _ = setDefaultDevice(selector: kAudioHardwarePropertyDefaultInputDevice, deviceID: micDeviceID)
            }
        } else if !enableMic && savedDefaultInputID != kAudioObjectUnknown {
            restoreMicLocked()
        }
    }

    func restoreAllDefaults() {
        switchLock.lock()
        defer { switchLock.unlock() }
        restoreSpeakerLocked()
        restoreMicLocked()
    }

    private func restoreSpeakerLocked() {
        if savedDefaultOutputID != kAudioObjectUnknown {
            if isDeviceAlive(savedDefaultOutputID) {
                _ = setDefaultDevice(selector: kAudioHardwarePropertyDefaultOutputDevice, deviceID: savedDefaultOutputID)
            }
            savedDefaultOutputID = kAudioObjectUnknown
        }
        if savedDefaultSystemOutputID != kAudioObjectUnknown {
            if isDeviceAlive(savedDefaultSystemOutputID) {
                _ = setDefaultDevice(selector: kAudioHardwarePropertyDefaultSystemOutputDevice, deviceID: savedDefaultSystemOutputID)
            }
            savedDefaultSystemOutputID = kAudioObjectUnknown
        }
    }

    private func restoreMicLocked() {
        if savedDefaultInputID != kAudioObjectUnknown {
            if isDeviceAlive(savedDefaultInputID) {
                _ = setDefaultDevice(selector: kAudioHardwarePropertyDefaultInputDevice, deviceID: savedDefaultInputID)
            }
            savedDefaultInputID = kAudioObjectUnknown
        }
    }

    func writeMicPcm16Bytes(_ bytes: [UInt8]) -> Bool {
        guard micDeviceID != kAudioObjectUnknown else { return false }
        let cfData: CFData = bytes.withUnsafeBytes { raw in
            let ptr = raw.baseAddress?.assumingMemoryBound(to: UInt8.self)
            return CFDataCreate(kCFAllocatorDefault, ptr, bytes.count)
        }
        var addr = AudioObjectPropertyAddress(
            mSelector: Self.propMicWritePcm16,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st: OSStatus = withExtendedLifetime(cfData) {
            var rawPtr: UnsafeRawPointer? = UnsafeRawPointer(Unmanaged.passUnretained(cfData).toOpaque())
            return AudioObjectSetPropertyData(
                micDeviceID,
                &addr,
                0,
                nil,
                UInt32(MemoryLayout<UnsafeRawPointer?>.size),
                &rawPtr
            )
        }
        if st != noErr {
            micDeviceID = kAudioObjectUnknown
            return false
        }
        return true
    }

    func readSpeakerPcm16Bytes() -> [UInt8]? {
        guard spkDeviceID != kAudioObjectUnknown else { return nil }
        var rawPtr: UnsafeRawPointer? = nil
        var size = UInt32(MemoryLayout<UnsafeRawPointer?>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: Self.propSpkReadPcm16,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(spkDeviceID, &addr, 0, nil, &size, &rawPtr)
        if st != noErr {
            spkDeviceID = kAudioObjectUnknown
            return nil
        }
        guard let ptr = rawPtr else { return [] }
        let obj = Unmanaged<AnyObject>.fromOpaque(ptr).takeRetainedValue()
        guard let data = obj as? Data else { return [] }
        return [UInt8](data)
    }

    func queryMicRunning() -> Bool {
        guard micDeviceID != kAudioObjectUnknown else { return false }
        return (queryPackedStatus(deviceID: micDeviceID, selector: Self.propMicStatus) & 1) != 0
    }

    func querySpeakerRunning() -> Bool {
        guard spkDeviceID != kAudioObjectUnknown else { return false }
        return (queryPackedStatus(deviceID: spkDeviceID, selector: Self.propSpkStatus) & 1) != 0
    }

    private func queryPackedStatus(deviceID: AudioDeviceID, selector: AudioObjectPropertySelector) -> Int32 {
        var rawPtr: UnsafeRawPointer? = nil
        var size = UInt32(MemoryLayout<UnsafeRawPointer?>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(deviceID, &addr, 0, nil, &size, &rawPtr)
        if st != noErr {
            return 0
        }
        guard let ptr = rawPtr else { return 0 }
        let obj = Unmanaged<AnyObject>.fromOpaque(ptr).takeRetainedValue()
        if let num = obj as? NSNumber {
            return num.int32Value
        }
        return 0
    }
}

final class AudioBridgeServer {
    private let bindHost: String
    private let port: UInt16
    private let allowAny: Bool
    private let autoSwitchAudio: Bool
    private let driver = CoreAudioMirrorDriver()

    private var listenFd: Int32 = -1
    private var stopFlag = false
    private let stopLock = NSLock()
    private var workerThread: Thread?

    private final class ClientConn {
        let fd: Int32
        var handshakeDone = false
        var adpcmEnabled = false
        var wantSpeaker = true
        var wantMic = true
        var readBuf = Data()
        var spkAdpcm = ImaAdpcmCodec()
        var spkSilentChunks = 0
        var lastControlByte: UInt8 = 0xFF
        var lastControlSent: TimeInterval = 0
        var txSeq: UInt32 = 0

        init(fd: Int32) {
            self.fd = fd
        }
    }

    init(bindHost: String, port: UInt16, allowAny: Bool, autoSwitchAudio: Bool) {
        self.bindHost = bindHost
        self.port = port
        self.allowAny = allowAny
        self.autoSwitchAudio = autoSwitchAudio
    }

    static func driverStatusSummary() -> (micReady: Bool, speakerReady: Bool) {
        let drv = CoreAudioMirrorDriver()
        drv.discoverDevices(force: true)
        return (drv.hasMicDriver, drv.hasSpeakerDriver)
    }

    @discardableResult
    func start() -> Bool {
        driver.discoverDevices(force: true)
        listenFd = createListeningSocket(bindAddr: bindHost, port: port)
        guard listenFd >= 0 else {
            fputs("mac-mirror-helper: failed to bind audio port \(bindHost):\(port) (errno=\(errno))\n", stderr)
            return false
        }
        let drvMsg = (driver.hasMicDriver && driver.hasSpeakerDriver)
            ? "MacMirrorAudio.driver detected"
            : "MacMirrorAudio.driver not installed yet (run mac_mirror_audio_driver/install.sh)"
        fputs("mac-mirror-helper audio listening on \(bindHost):\(port) (\(drvMsg))\n", stderr)

        let thread = Thread { [weak self] in
            self?.runLoop()
        }
        thread.name = "mac-mirror-audio"
        thread.qualityOfService = .userInteractive
        workerThread = thread
        thread.start()
        return true
    }

    func shutdown() {
        stopLock.lock()
        stopFlag = true
        stopLock.unlock()
        if listenFd >= 0 {
            Darwin.close(listenFd)
            listenFd = -1
        }
        driver.restoreAllDefaults()
    }

    private func isStopped() -> Bool {
        stopLock.lock()
        let s = stopFlag
        stopLock.unlock()
        return s
    }

    private func makePacket(type: UInt8, seq: UInt32, payload: [UInt8]) -> [UInt8] {
        let len = UInt16(min(payload.count, AudioProto.maxPayloadBytes))
        var out = [UInt8](repeating: 0, count: AudioProto.headerSize + Int(len))
        out[0] = type
        out[1] = 0
        out[2] = UInt8(len & 0xFF)
        out[3] = UInt8((len >> 8) & 0xFF)
        out[4] = UInt8(seq & 0xFF)
        out[5] = UInt8((seq >> 8) & 0xFF)
        out[6] = UInt8((seq >> 16) & 0xFF)
        out[7] = UInt8((seq >> 24) & 0xFF)
        if len > 0 {
            for i in 0..<Int(len) {
                out[AudioProto.headerSize + i] = payload[i]
            }
        }
        return out
    }

    private func updateDefaultAudioRouting(clients: [ClientConn]) {
        guard autoSwitchAudio else { return }
        let anySpeaker = clients.contains { $0.handshakeDone && $0.wantSpeaker }
        let anyMic = clients.contains { $0.handshakeDone && $0.wantMic }
        driver.applyAutoSwitch(enableSpeaker: anySpeaker, enableMic: anyMic)
    }

    private func runLoop() {
        var clients: [ClientConn] = []
        var spkAccum: [Int16] = []
        spkAccum.reserveCapacity(AudioProto.frameChunk20Ms * 2 * 4)
        var readScratch = [UInt8](repeating: 0, count: 16384)

        while !isStopped() {
            driver.discoverDevices()

            // Accept incoming audio clients
            while listenFd >= 0 {
                var clientAddr = sockaddr_in()
                var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)
                let cfd = withUnsafeMutablePointer(to: &clientAddr) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                        Darwin.accept(listenFd, $0, &addrLen)
                    }
                }
                if cfd < 0 { break }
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
                clients.append(ClientConn(fd: cfd))
            }

            if clients.isEmpty {
                driver.restoreAllDefaults()
                spkAccum.removeAll(keepingCapacity: true)
                if listenFd >= 0 {
                    var pfd = pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0)
                    _ = Darwin.poll(&pfd, 1, 250)
                } else {
                    usleep(100_000)
                }
                continue
            }

            // Read incoming handshakes, mic audio packets, control & keepalive packets
            var alive: [ClientConn] = []
            var routingDirty = false

            for client in clients {
                var closed = false
                while true {
                    let n = Darwin.recv(client.fd, &readScratch, readScratch.count, MSG_DONTWAIT)
                    if n > 0 {
                        client.readBuf.append(contentsOf: readScratch[0..<n])
                        if client.readBuf.count > 262_144 {
                            closed = true
                            break
                        }
                        if n < readScratch.count { break }
                    } else if n == 0 {
                        closed = true
                        break
                    } else {
                        if errno == EINTR { continue }
                        if errno != EAGAIN && errno != EWOULDBLOCK { closed = true }
                        break
                    }
                }

                if !closed {
                    if !client.handshakeDone && client.readBuf.count >= AudioProto.handshakeSize {
                        let hs = [UInt8](client.readBuf.prefix(AudioProto.handshakeSize))
                        client.readBuf.removeFirst(AudioProto.handshakeSize)
                        if hs[0] != AudioProto.magic[0] || hs[1] != AudioProto.magic[1] ||
                            hs[2] != AudioProto.magic[2] || hs[3] != AudioProto.magic[3] {
                            closed = true
                        } else {
                            let reqFlags = hs[4]
                            client.wantSpeaker = (reqFlags & AudioProto.flagSpeaker) != 0
                            client.wantMic = (reqFlags & AudioProto.flagMic) != 0
                            client.adpcmEnabled = (reqFlags & AudioProto.flagAdpcm) != 0
                            client.handshakeDone = true
                            routingDirty = true

                            var srvFlags: UInt8 = 0
                            if driver.hasSpeakerDriver { srvFlags |= AudioProto.flagSpeaker }
                            if driver.hasMicDriver { srvFlags |= AudioProto.flagMic }
                            if client.adpcmEnabled { srvFlags |= AudioProto.flagAdpcm }
                            let ack: [UInt8] = [
                                AudioProto.magic[0], AudioProto.magic[1], AudioProto.magic[2], AudioProto.magic[3],
                                srvFlags, 1, 2, 0
                            ]
                            if !sendAllNonBlocking(fd: client.fd, bytes: ack) {
                                closed = true
                            }
                        }
                    }

                    while !closed && client.handshakeDone && client.readBuf.count >= AudioProto.headerSize {
                        let hdr = [UInt8](client.readBuf.prefix(AudioProto.headerSize))
                        let pktType = hdr[0]
                        let payloadLen = Int(UInt16(hdr[2]) | (UInt16(hdr[3]) << 8))
                        if payloadLen > AudioProto.maxPayloadBytes {
                            closed = true
                            break
                        }
                        if client.readBuf.count < AudioProto.headerSize + payloadLen {
                            break
                        }
                        let payload: [UInt8]
                        if payloadLen > 0 {
                            payload = [UInt8](client.readBuf[AudioProto.headerSize..<(AudioProto.headerSize + payloadLen)])
                        } else {
                            payload = []
                        }
                        client.readBuf.removeFirst(AudioProto.headerSize + payloadLen)

                        switch pktType {
                        case AudioProto.pktMicPcm16:
                            if client.wantMic && driver.hasMicDriver && !payload.isEmpty && (payload.count % 2) == 0 {
                                _ = driver.writeMicPcm16Bytes(payload)
                            }
                        case AudioProto.pktMicAdpcm:
                            if client.wantMic && driver.hasMicDriver,
                               let decoded = ImaAdpcmCodec.decode(data: payload, channels: 1), !decoded.isEmpty {
                                let rawBytes = decoded.withUnsafeBytes { Array($0) }
                                _ = driver.writeMicPcm16Bytes(rawBytes)
                            }
                        case AudioProto.pktControl:
                            if let cf = payload.first {
                                let nextSpk = (cf & AudioProto.flagSpeaker) != 0
                                let nextMic = (cf & AudioProto.flagMic) != 0
                                if nextSpk != client.wantSpeaker || nextMic != client.wantMic {
                                    client.wantSpeaker = nextSpk
                                    client.wantMic = nextMic
                                    routingDirty = true
                                }
                            }
                        case AudioProto.pktKeepalive:
                            client.txSeq &+= 1
                            let ka = makePacket(type: AudioProto.pktKeepalive, seq: client.txSeq, payload: [])
                            if !sendAllNonBlocking(fd: client.fd, bytes: ka) {
                                closed = true
                            }
                        default:
                            break
                        }
                    }
                }

                if closed {
                    Darwin.close(client.fd)
                    routingDirty = true
                } else {
                    alive.append(client)
                }
            }
            clients = alive

            if routingDirty {
                updateDefaultAudioRouting(clients: clients)
            }
            if clients.isEmpty {
                driver.restoreAllDefaults()
                spkAccum.removeAll(keepingCapacity: true)
                continue
            }

            // Query driver running flags & send control status updates (mic demand, speaker active)
            let micRunning = driver.queryMicRunning()
            let spkRunning = driver.querySpeakerRunning()
            var statusByte: UInt8 = 0
            if micRunning { statusByte |= AudioProto.serverFlagMicDemand }
            if spkRunning { statusByte |= AudioProto.serverFlagSpkActive }
            if driver.hasMicDriver { statusByte |= AudioProto.serverFlagMicDrvReady }
            if driver.hasSpeakerDriver { statusByte |= AudioProto.serverFlagSpkDrvReady }
            let now = ProcessInfo.processInfo.systemUptime

            // Pull Mac speaker audio from MacMirrorAudio.driver when any client wants speaker
            let anyWantsSpeaker = clients.contains { $0.handshakeDone && $0.wantSpeaker }
            if anyWantsSpeaker && driver.hasSpeakerDriver {
                if let spkBytes = driver.readSpeakerPcm16Bytes(), !spkBytes.isEmpty && (spkBytes.count % 4) == 0 {
                    let sampleCount = spkBytes.count / 2
                    spkBytes.withUnsafeBytes { raw in
                        let i16 = raw.bindMemory(to: Int16.self)
                        spkAccum.append(contentsOf: i16[0..<sampleCount])
                    }
                    // Keep backlog bounded to ~120 ms
                    let maxSamples = AudioProto.frameChunk20Ms * 2 * 6
                    if spkAccum.count > maxSamples {
                        spkAccum.removeFirst(spkAccum.count - AudioProto.frameChunk20Ms * 2 * 2)
                    }
                }
            } else {
                spkAccum.removeAll(keepingCapacity: true)
            }

            // Drain 20ms stereo chunks to all speaker-enabled clients
            let chunkSamples = AudioProto.frameChunk20Ms * 2
            var readyChunks: [[Int16]] = []
            while spkAccum.count >= chunkSamples {
                readyChunks.append(Array(spkAccum.prefix(chunkSamples)))
                spkAccum.removeFirst(chunkSamples)
            }

            var nextAlive: [ClientConn] = []
            for client in clients {
                var ok = true
                if client.handshakeDone {
                    if client.lastControlByte != statusByte || (now - client.lastControlSent) >= 1.0 {
                        client.lastControlByte = statusByte
                        client.lastControlSent = now
                        client.txSeq &+= 1
                        let ctrlPkt = makePacket(type: AudioProto.pktControl, seq: client.txSeq, payload: [statusByte])
                        if !sendAllNonBlocking(fd: client.fd, bytes: ctrlPkt) {
                            ok = false
                        }
                    }

                    if ok && client.wantSpeaker {
                        for chunk in readyChunks {
                            if ImaAdpcmCodec.isSilent(chunk, threshold: 12) {
                                client.spkSilentChunks += 1
                                if client.spkSilentChunks > 15 {
                                    continue
                                }
                            } else {
                                client.spkSilentChunks = 0
                            }

                            client.txSeq &+= 1
                            let wirePkt: [UInt8]
                            if client.adpcmEnabled, let enc = client.spkAdpcm.encode(pcm: chunk, channels: 2) {
                                wirePkt = makePacket(type: AudioProto.pktSpeakerAdpcm, seq: client.txSeq, payload: enc)
                            } else {
                                let rawBytes = chunk.withUnsafeBytes { Array($0) }
                                wirePkt = makePacket(type: AudioProto.pktSpeakerPcm16, seq: client.txSeq, payload: rawBytes)
                            }
                            if !sendAllNonBlocking(fd: client.fd, bytes: wirePkt) {
                                ok = false
                                break
                            }
                        }
                    }
                }

                if ok {
                    nextAlive.append(client)
                } else {
                    Darwin.close(client.fd)
                    routingDirty = true
                }
            }
            clients = nextAlive
            if routingDirty {
                updateDefaultAudioRouting(clients: clients)
            }

            // Poll up to 10ms while connected (immediate wakeup on incoming Windows mic packet!)
            var pfds: [pollfd] = []
            pfds.reserveCapacity(1 + clients.count)
            if listenFd >= 0 {
                pfds.append(pollfd(fd: listenFd, events: Int16(POLLIN), revents: 0))
            }
            for c in clients {
                pfds.append(pollfd(fd: c.fd, events: Int16(POLLIN), revents: 0))
            }
            if !pfds.isEmpty {
                _ = Darwin.poll(&pfds, nfds_t(pfds.count), 10)
            }
        }

        for c in clients {
            Darwin.close(c.fd)
        }
        driver.restoreAllDefaults()
    }

    // Built-in deterministic self-test for automated unit testing (verifies ADPCM mono & stereo round-trip).
    static func runSelfTest() -> Bool {
        for channels in [1, 2] {
            let frames = 960
            var pcm = [Int16](repeating: 0, count: frames * channels)
            for i in 0..<frames {
                let s0 = Int16(clamping: Int(sin(Double(i) * 2.0 * Double.pi * 440.0 / 48000.0) * 18000.0))
                pcm[i * channels] = s0
                if channels == 2 {
                    let s1 = Int16(clamping: Int(sin(Double(i) * 2.0 * Double.pi * 880.0 / 48000.0) * 12000.0))
                    pcm[i * channels + 1] = s1
                }
            }
            var enc = ImaAdpcmCodec()
            guard let packed = enc.encode(pcm: pcm, channels: channels),
                  let decoded = ImaAdpcmCodec.decode(data: packed, channels: channels),
                  decoded.count == pcm.count else {
                return false
            }
            var sigPower = 0.0
            var errPower = 0.0
            for i in 0..<pcm.count {
                let s = Double(pcm[i])
                let e = Double(pcm[i]) - Double(decoded[i])
                sigPower += s * s
                errPower += e * e
            }
            let snrDb = 10.0 * log10(sigPower / max(1.0, errPower))
            if snrDb < 28.0 {
                fputs("ADPCM self-test failed (ch=\(channels), SNR=\(snrDb) dB)\n", stderr)
                return false
            }
        }
        return true
    }
}
