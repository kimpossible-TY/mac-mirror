import Foundation
import CryptoKit

// The helper's socket/AX thread owns the predictor. Only the I/O worker waits
// on an external disk, a File Provider download, or the cross-process lock.
final class LearningRuntime {
    private let worker = DispatchQueue(label: "mac-mirror.learning", qos: .utility)
    private let lock = NSLock()
    private var busy = false
    private var reply: Result?
    private var config = LearningConfig()
    private var key: SymmetricKey?
    private var predictor = Personalization()
    private var pending: [LearningEvent] = []
    private var skipped = 0
    private var loaded = false
    private var nextPoll: TimeInterval = 0
    private var lastFlush: TimeInterval = 0
    private var lastBackup: TimeInterval = 0
    private var lastStatus = LearningStatus()
    private var connected = false
    private var lastWheel: TimeInterval = -1
    private var needsFlush = false
    private var nextRetry: TimeInterval = 0
    private var lastControlCheck: TimeInterval = 0
    private static let replayLimit = 8192

    init() {
        // The key and switch are local. Start collecting into the bounded
        // buffer even if the first external volume access waits on macOS.
        if let settings = try? LearningStore.config(), settings.enabled {
            config = settings
            key = try? LearningStore.key()
        }
    }

    var enabled: Bool { config.enabled && key != nil }

#if MIRROR_LEARNING_TEST
    func advance(_ time: TimeInterval) {
        tick(trusted: true, now: time)
        worker.sync {}
        tick(trusted: true, now: time)
    }
    var queued: Int { pending.count }
    var dropped: Int { skipped }
    var detail: LearningStatus { lastStatus }
#endif

    private struct Result {
        var config: LearningConfig
        var key: SymmetricKey?
        var history: Personalization?
        var model: DistilledModel?
        var saved = 0
        var backedUp = false
        var status: LearningStatus
    }

    private func enqueue(_ e: LearningEvent?) {
        guard let e else { return }
        if pending.count < 2048 { pending.append(e) } else { skipped += 1 }
    }

    func disconnect() {
        if connected { needsFlush = !pending.isEmpty; nextPoll = 0 }
        connected = false
        predictor.disconnect()
    }

    func focus(bundle: String?, context: Int, allowed: Bool) -> LearnedHints {
        guard enabled, let key else { disconnect(); return LearnedHints() }
        guard allowed, let bundle, context > 0 else {
            disconnect()
            return LearnedHints(enabled: true)
        }
        connected = true
        enqueue(predictor.focus(bundle: bundle, context: context, key: key))
        return predictor.hints
    }

    func feedback(_ line: String, context: Int, bundle: String?) {
        let now = ProcessInfo.processInfo.systemUptime
        guard enabled, connected, let key, context == predictor.context, let bundle,
              LearningStore.token(bundle, key) == predictor.history.last, now - lastWheel >= 0.025 else { return }
        if let e = predictor.feedback(Data(line.utf8)) { enqueue(e); lastWheel = now }
    }

    func tick(trusted: Bool, now: TimeInterval = ProcessInfo.processInfo.systemUptime) {
        lock.lock()
        let result = reply
        reply = nil
        let waiting = busy
        lock.unlock()
        if let r = result {
            config = r.config
            key = r.key
            if var history = r.history {
                // Events observed while loading a slow disk were never part
                // of that snapshot. Keep the current session's short history.
                for e in pending.dropFirst(r.saved) { history.learn(e) }
                history.resumeSession(from: predictor)
                predictor = history
                loaded = true
            }
            if let model = r.model { predictor.install(model) }
            if r.saved > 0 {
                pending.removeFirst(min(pending.count, r.saved))
                lastFlush = now
            }
            if pending.isEmpty { needsFlush = false }
            if r.backedUp { lastBackup = now }
            nextRetry = r.status.storageIssue.isEmpty ? 0 : now + 10
            lastStatus = r.status
            if !enabled {
                disconnect()
                predictor = Personalization()
                loaded = false
                pending.removeAll()
            }
        }
        if now >= lastControlCheck + 1 {
            // Only local controls are consulted on the input thread. A blocked
            // volume or cloud provider cannot prevent the user pausing learning.
            lastControlCheck = now
            if enabled && (try? LearningStore.config().enabled) != true {
                config.enabled = false
                predictor = Personalization()
                loaded = false
                pending.removeAll()
                disconnect()
            }
            if LearningStore.files.fileExists(atPath: LearningStore.flushRequest.path) { needsFlush = true }
        }
        guard !waiting && now >= nextPoll && now >= nextRetry else { return }
        nextPoll = now + 1
        let flush = needsFlush || pending.count >= 128 || now - lastFlush >= 60
        let events = flush ? Array(pending.prefix(256)) : []
        let doBackup = now - lastBackup >= 60 || lastBackup == 0 || !events.isEmpty
        let previous = config
        let shouldLoad = !loaded
        var state = lastStatus
        state.trusted = trusted
        state.connected = connected
        state.pending = pending.count
        state.skipped = skipped
        if predictor.rejectedCandidate { state.model = "온라인 · 후보 제외" }
        let status = state
        let changed = state.connected != lastStatus.connected || state.trusted != lastStatus.trusted ||
                      state.skipped != lastStatus.skipped || state.model != lastStatus.model
        let requested = needsFlush
        lock.lock(); busy = true; lock.unlock()
        worker.async { [self] in
            let r = Self.persist(previous, status: status, shouldLoad: shouldLoad, events: events,
                                 backup: doBackup, stateChanged: changed)
            if requested && r.status.storageIssue.isEmpty && r.status.pending == 0 {
                try? LearningStore.files.removeItem(at: LearningStore.flushRequest)
            }
            lock.lock()
            reply = r
            busy = false
            lock.unlock()
        }
    }

    private static func persist(_ previous: LearningConfig, status: LearningStatus, shouldLoad: Bool,
                                events: [LearningEvent], backup: Bool, stateChanged: Bool) -> Result {
        var r = Result(config: previous, status: status)
        do {
            let initial = try LearningStore.config()
            r.config = initial
            guard LearningStore.files.fileExists(atPath: LearningStore.configFile.path) else { return r }
            let key = try LearningStore.key()
            r.key = key
            let reload = initial.enabled && (shouldLoad || previous != initial)
            if status.updated == 0 {
                var initialStatus = status
                initialStatus.updated = Int(Date().timeIntervalSince1970)
                initialStatus.storageIssue = "저장소 접근 확인 중"
                try? LearningStore.write(LearningStore.encoder.encode(initialStatus), to: LearningStore.statusFile)
            }
            if reload || !events.isEmpty || backup || previous != initial {
                try LearningStore.check(initial.local, key)
                try LearningStore.withLock {
                    let c = try LearningStore.config()
                    guard c == initial else { throw LearningProblem("저장소 변경 중입니다.") }
                    try LearningStore.check(c.local, key)
                    // Recover the backup backlog before trying to reserve
                    // space for a new batch on a full disk.
                    if c.autoBackup && !status.storageIssue.isEmpty {
                        _ = try? LearningStore.copy(c.local, to: c.remote, key, verifyExisting: false)
                    }
                    if !events.isEmpty && c.enabled {
                        try LearningStore.append(events, in: c, key: key)
                        r.saved = events.count
                        r.status.pending -= events.count
                        r.status.transitions = min(replayLimit, r.status.transitions + events.filter { $0.next != nil }.count)
                        r.status.wheels = min(replayLimit, r.status.wheels + events.filter { $0.next == nil }.count)
                    }
                    r.status.storageIssue = ""
                    if c.autoBackup && (backup || previous != initial) {
                        do {
                            try LearningStore.copy(c.local, to: c.remote, key, verifyExisting: false)
                            r.status.backupCount = try LearningStore.chunks(c.remote).count
                            r.status.backupIssue = ""
                            if c.enabled {
                                let candidate = c.remote.appendingPathComponent("candidate.mmmodel")
                                if LearningStore.files.fileExists(atPath: candidate.path) {
                                    let data = try LearningStore.read(candidate)
                                    if (try? LearningStore.read(LearningStore.modelFile)) != data {
                                        let m = try DistilledModel.load(data, key: key)
                                        try LearningStore.write(data, to: LearningStore.modelFile)
                                        r.model = m
                                        r.status.model = m.architecture.uppercased()
                                    }
                                }
                            }
                        } catch { r.status.backupIssue = error.localizedDescription }
                    } else if !c.autoBackup {
                        r.status.backupIssue = ""
                        r.status.backupCount = 0
                    }
                    r.backedUp = true
                    try LearningStore.prune(c, key: key)
                    let urls = try LearningStore.chunks(c.local)
                    r.status.batches = urls.count
                    r.status.bytes = try urls.reduce(0) { total, url in
                        total + (try url.resourceValues(forKeys: [.fileSizeKey]).fileSize ?? 0)
                    }
                    if reload {
                        var history = Personalization()
                        // Switches are much rarer than wheel reports during reading.
                        // Replay in chronological order, with an independent budget
                        // for each signal so a scroll burst can't erase every prior.
                        var tail: [LearningEvent] = []
                        r.status.transitions = 0
                        r.status.wheels = 0
                        let oldest = LearningStore.today - c.days
                        scan: for url in urls.reversed() {
                            let b = try LearningStore.decode(LearningStore.read(url), key, name: url.lastPathComponent)
                            if b.day <= oldest { break }
                            for e in b.events.reversed() {
                                if e.next != nil {
                                    guard r.status.transitions < replayLimit else { continue }
                                    r.status.transitions += 1
                                } else {
                                    guard r.status.wheels < replayLimit else { continue }
                                    r.status.wheels += 1
                                }
                                tail.append(e)
                                if tail.count == 2 * replayLimit { break scan }
                            }
                        }
                        for e in tail.reversed() { history.learn(e) }
                        r.history = history
                        r.status.model = "온라인"
                        if LearningStore.files.fileExists(atPath: LearningStore.modelFile.path) {
                            r.model = try DistilledModel.load(LearningStore.read(LearningStore.modelFile), key: key)
                            r.status.model = r.model!.architecture.uppercased()
                        }
                    }
                }
            }
        } catch { r.status.storageIssue = error.localizedDescription }
        // Keep writes off the internal SSD between status changes.
        let current = Int(Date().timeIntervalSince1970)
        if stateChanged || current - status.updated >= 30 || r.status.pending != status.pending ||
            r.status.storageIssue != status.storageIssue || previous != r.config || backup {
            r.status.updated = current
            try? LearningStore.write(LearningStore.encoder.encode(r.status), to: LearningStore.statusFile)
        }
        return r
    }
}
