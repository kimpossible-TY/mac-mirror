import Foundation
import CryptoKit

func require(_ ok: @autoclosure () throws -> Bool, _ message: String) throws {
    if try !ok() { throw LearningProblem(message) }
}
func reject(_ name: String, _ action: () throws -> Void) throws {
    do { try action() } catch { return }
    throw LearningProblem("Unexpected success: " + name)
}

func exercise(_ base: URL) throws {
    let fm = FileManager.default
    var c = LearningConfig()
    c.enabled = true
    c.autoBackup = true
    c.root = base.appendingPathComponent("primary").path
    c.backup = base.appendingPathComponent("cloud").path
    c = try LearningStore.configure(c)
    let key = try LearningStore.key()
    try require(try LearningStore.read(LearningStore.keyFile).count == 32, "key size")
    let attrs = try fm.attributesOfItem(atPath: LearningStore.keyFile.path)
    try require((attrs[.posixPermissions] as? Int) == 0o600, "private key mode")
    try reject("unmounted volume") { _ = try LearningStore.path("/Volumes/mirror-missing-test/learning", primary: true) }
    try reject("primary in Drive") { _ = try LearningStore.path("/tmp/CloudStorage/drive/data", primary: true) }
    var nested = c
    nested.backup = c.root + "/backups"
    try reject("overlap") { _ = try LearningStore.configure(nested) }
    try require(try LearningStore.config() == c, "failed config switched stores")
    var p = Personalization()
    var events: [LearningEvent] = []
    let a = "private.app.alpha"
    let b = "private.app.beta"
    let d = "private.app.gamma"
    let e = "private.app.delta"
    var changed = Personalization()
    let wrongRule = DistilledModel.Rule(history: [LearningStore.token(a, key)],
                                       next: LearningStore.token(d, key), confidence: 900, support: 8)
    changed.install(DistilledModel(version: 1, architecture: "gru", training: 512, validation: 100,
                                   correct: 96, baseline: 75, candidateUses: 96, rules: [wrongRule]))
    _ = changed.focus(bundle: d, context: 3, key: key)
    for _ in 0..<12 {
        _ = changed.focus(bundle: a, context: 1, key: key)
        try require(changed.hints.target == 3 && !changed.rejectedCandidate, "premature rollback")
        _ = changed.focus(bundle: b, context: 2, key: key)
    }
    _ = changed.focus(bundle: a, context: 1, key: key)
    try require(changed.rejectedCandidate && changed.hints.target == 2, "rollback to updated online votes")
    print("PASS changed app pattern rejected the candidate after 12 failed predictions")
    for i in 0..<640 {
        // Context order 6 differentiates two otherwise identical continuations.
        let sequence = [a,b,a,b,a,d,a,b,a,b,a,e]
        let name = sequence[i % sequence.count]
        let id = [a,b,d,e].firstIndex(of: name)! + 1
        if let event = p.focus(bundle: name, context: id, key: key) { events.append(event) }
    }
    p.disconnect()
    try require(p.hints.target == 0 && p.history.isEmpty, "leak across reconnect")
    _ = p.focus(bundle: a, context: 87, key: key)
    try require(p.hints.target == 0, "emitted a non-session app")
    let feedback = Data(#"{"cmd":"learn_wheel","ctx":87,"source":1,"units":12,"dy":-48,"latency":200}"#.utf8)
    for _ in 0..<8 { events.append(p.feedback(feedback)!) }
    try require(p.hints.pixelGain == 4000 && p.hints.stepGain == 0, "wheel calibration")
    try require(p.feedback(Data(#"{"cmd":"learn_wheel","ctx":87,"source":1,"units":-1,"dy":-2,"latency":1}"#.utf8)) == nil, "invalid direction")
    _ = p.focus(bundle: b, context: 23, key: key)
    try require(p.feedback(feedback) == nil, "late feedback")
    try require(p.hints.target == 87, "session-only mapping")
    _ = p.focus(bundle: "", context: 0, key: key)
    try require(p.hints.target == 0 && p.history.isEmpty, "secure reset")
    for start in stride(from: 0, to: events.count, by: 128) {
        let group = Array(events.dropFirst(start).prefix(128))
        let url = try LearningStore.append(group, in: c, key: key)
        let data = try LearningStore.read(url)
        for text in [a,b,d,e,"history","source",events[0].history[0]] {
            try require(data.range(of: Data(text.utf8)) == nil, "plaintext on disk")
        }
        try reject("wrong key") { _ = try LearningStore.decode(data, SymmetricKey(size: .bits256), name: url.lastPathComponent) }
        try reject("renamed") { _ = try LearningStore.decode(data, key, name: "other.mmlearn") }
    }
    try require(try LearningStore.backup(verify: false) == 6, "incremental backup")
    try require(try LearningStore.backup(verify: true) == 0, "idempotent backup")
    let first = c
    c.root = base.appendingPathComponent("second").path
    c = try LearningStore.configure(c)
    try require(try LearningStore.chunks(c.local).count == LearningStore.chunks(first.local).count, "migration")
    let removed = base.appendingPathComponent("unmounted")
    try fm.moveItem(at: c.local, to: removed)
    try reject("volume offline") { _ = try LearningStore.append(events.prefix(1).map { $0 }, in: c, key: key) }
    try require(!fm.fileExists(atPath: c.local.path), "unmounted disk was recreated")
    try fm.moveItem(at: removed, to: c.local)
    c.root = base.appendingPathComponent("restored").path
    c = try LearningStore.configure(c, restore: true)
    var replay = Personalization()
    var actual: [LearningEvent] = []
    for url in try LearningStore.chunks(c.local) {
        let batch = try LearningStore.decode(LearningStore.read(url), key, name: url.lastPathComponent)
        actual += batch.events
        for e in batch.events { replay.learn(e) }
    }
    try require(actual == events, "restore integrity")
    _ = replay.focus(bundle: a, context: 7, key: key)
    _ = replay.focus(bundle: b, context: 8, key: key)
    try require(replay.hints.target == 7, "replayed transition")
    _ = replay.focus(bundle: a, context: 7, key: key)
    try require(replay.hints.pixelGain == 4000, "replayed gain")
    let url = try LearningStore.chunks(c.remote).last!
    let bytes = try LearningStore.read(url)
    var corrupt = bytes
    corrupt[20] ^= 1
    try LearningStore.write(corrupt, to: url)
    try reject("tampered") { _ = try LearningStore.backup(verify: true) }
    var bad = c
    bad.root += "-broken"
    try reject("restore corrupt") { _ = try LearningStore.configure(bad, restore: true) }
    try require(try LearningStore.config() == c, "corruption changed active store")
    try LearningStore.write(bytes, to: url)
    try LearningStore.prune(c, key: key, day: LearningStore.today + c.days)
    try require(try LearningStore.chunks(c.local).isEmpty && !LearningStore.chunks(c.remote).isEmpty, "retention")
    c.root = base.appendingPathComponent("runtime").path
    c = try LearningStore.configure(c, restore: true)
    let runtime = LearningRuntime()
    runtime.advance(100)
    try require(runtime.enabled && runtime.detail.transitions == 639 && runtime.detail.wheels == 8, "runtime reload")
    _ = runtime.focus(bundle: a, context: 11, allowed: true)
    let hint = runtime.focus(bundle: b, context: 12, allowed: true)
    try require(hint.target == 11 && runtime.queued == 1, "actual runtime hint")
    let secure = runtime.focus(bundle: d, context: 16, allowed: false)
    try require(secure.target == 0 && runtime.queued == 1, "secure skipped")
    try fm.moveItem(at: c.local, to: removed)
    runtime.advance(101)
    try require(runtime.queued == 1 && !fm.fileExists(atPath: c.local.path), "offline RAM")
    for i in 0..<2052 {
        _ = runtime.focus(bundle: i%2 == 0 ? a : b, context: i%2+1, allowed: true)
    }
    try require(runtime.queued == 2048 && runtime.dropped == 4, "bounded offline queue")
    var pause = c
    pause.enabled = false
    try LearningStore.configure(pause)
    runtime.advance(104)
    try require(!runtime.enabled && runtime.queued == 0, "pause disconnected")
    try fm.moveItem(at: removed, to: c.local)
    try LearningStore.configure(c)
    runtime.advance(115)
    try require(runtime.enabled, "resume")
    let priorBackupCount = try LearningStore.chunks(c.remote).count
    _ = runtime.focus(bundle: a, context: 11, allowed: true)
    _ = runtime.focus(bundle: b, context: 12, allowed: true)
    runtime.disconnect()
    try fm.moveItem(at: c.local, to: removed)
    runtime.advance(116)
    try fm.moveItem(at: removed, to: c.local)
    runtime.advance(128)
    try require(runtime.queued == 0 && runtime.detail.storageIssue.isEmpty, "remount flushed")
    try require(try LearningStore.chunks(c.remote).count == priorBackupCount+1, "automatic backup")
    // Preserve the original synthetic Colab dataset, including the fixed holdout.
    let runtimeOutput = try LearningStore.chunks(c.remote).last!
    try fm.moveItem(at: runtimeOutput, to: base.appendingPathComponent("runtime-output.mmlearn"))
    try fm.moveItem(at: c.local.appendingPathComponent(runtimeOutput.lastPathComponent),
                    to: base.appendingPathComponent("runtime-input.mmlearn"))
    // A day of continuous reading must not evict every app transition from
    // the next login, or make Colab readiness reset to zero.
    var reading = c
    reading.root = base.appendingPathComponent("reading").path
    reading.backup = base.appendingPathComponent("reading-backup").path
    reading = try LearningStore.configure(reading)
    let wheels = Array(repeating: events.last!, count: 256)
    for _ in 0..<33 { try LearningStore.append(wheels, in: reading, key: key) }
    let reboot = LearningRuntime()
    reboot.advance(100)
    try require(reboot.detail.transitions == 639 && reboot.detail.wheels >= 8192,
                "scroll burst evicted app history at login")
    _ = reboot.focus(bundle: a, context: 51, allowed: true)
    let afterReading = reboot.focus(bundle: b, context: 52, allowed: true)
    try require(afterReading.target == 51, "lost transition prior after scroll burst")
    try LearningStore.withLock { try LearningStore.write(LearningStore.encoder.encode(c), to: LearningStore.configFile) }
    print("PASS 8448 newer scrolls preserved app priors and Colab count across login")
    var limited = c
    limited.root = base.appendingPathComponent("limited").path
    limited.backup = base.appendingPathComponent("limited-backup").path
    limited.limitMB = 1
    try LearningStore.check(limited.local, key, create: true)
    try LearningStore.check(limited.remote, key, create: true)
    let many = Array(events.suffix(400).prefix(256))
    var full = false
    for _ in 0..<40 {
        do { try LearningStore.append(many, in: limited, key: key) }
        catch let error as LearningProblem {
            guard error.message.contains("용량 한도") else { throw error }
            full = true
            break
        }
    }
    try require(full, "unbacked quota")
    let before = try LearningStore.chunks(limited.local)
    try LearningStore.copy(limited.local, to: limited.remote, key, verifyExisting: true)
    try LearningStore.append(many, in: limited, key: key)
    let size = try LearningStore.chunks(limited.local).reduce(0) { $0 + (try LearningStore.read($1)).count }
    try require(size <= 1_000_000 && !fm.fileExists(atPath: before.first!.path), "quota rotation")
    print("PASS quota blocked without losing unbacked chunks, rotated after verification")
    print("PASS runtime cold load, secure pause, 2048 event cap, remount and automatic backup")
    print("PASS encrypted storage, migration, disconnection, idempotent backup, restore, corruption, expiry")
    print("PASS session boundaries, stable token replay, calibrated guards, synthetic training rows \(events.count)")
}

do {
    guard let path = ProcessInfo.processInfo.environment["MAC_MIRROR_LEARNING_HOME"],
          path.hasSuffix("/test-home") else { throw LearningProblem("isolated test-home required") }
    let base = URL(fileURLWithPath: path).deletingLastPathComponent()
    if CommandLine.arguments.count == 2 && CommandLine.arguments[1] == "--recovery" {
        var c = LearningConfig()
        let test = base.deletingLastPathComponent()
        c.root = base.appendingPathComponent("new-machine").path
        c.backup = test.appendingPathComponent("cloud").path
        let original = try LearningStore.read(test.appendingPathComponent("test-home/learning.key"))
        try reject("wrong recovery key") {
            try LearningStore.configure(c,restore:true,recoveryKey:Data(repeating: 0, count:32))
        }
        try require(!FileManager.default.fileExists(atPath: LearningStore.keyFile.path), "wrong key installed")
        try LearningStore.configure(c,restore:true,recoveryKey:original)
        try require(try LearningStore.read(LearningStore.keyFile) == original, "recovery key")
        try require(try LearningStore.chunks(c.local).count == LearningStore.chunks(c.remote).count, "new machine restore")
        print("PASS new-machine recovery with exported key, wrong key rejected")
    } else if CommandLine.arguments.count == 2 {
        let key = try LearningStore.key()
        let data = try LearningStore.read(URL(fileURLWithPath: CommandLine.arguments[1]))
        let model = try DistilledModel.load(data, key: key)
        var p = Personalization()
        p.install(model)
        let config = try LearningStore.config()
        let runtime = LearningRuntime()
        try LearningStore.write(data, to: config.remote.appendingPathComponent("candidate.mmmodel"))
        runtime.advance(100)
        try require(runtime.detail.model == model.architecture.uppercased(), "auto import")
        var damaged = data
        damaged[20] ^= 1
        try LearningStore.write(damaged, to: config.remote.appendingPathComponent("candidate.mmmodel"))
        runtime.advance(170)
        try require(!runtime.detail.backupIssue.isEmpty && (try LearningStore.read(LearningStore.modelFile)) == data,
                    "bad candidate replaced the verified model")
        try LearningStore.write(data, to: config.remote.appendingPathComponent("candidate.mmmodel"))
        print("PASS Colab import: \(model.architecture) · \(model.rules.count) rules · \(model.correct)/\(model.validation), baseline \(model.baseline)")
    } else {
        try exercise(base)
    }
} catch {
    fputs("FAIL: \(error)\n", stderr)
    exit(1)
}
