import Foundation
import CryptoKit
import Darwin

struct LearningProblem: LocalizedError {
    let message: String
    init(_ message: String) { self.message = message }
    var errorDescription: String? { message }
}

struct LearningStatus: Codable {
    var connected = false
    var trusted = false
    var pending = 0
    var skipped = 0
    var batches = 0
    var transitions = 0
    var wheels = 0
    var bytes = 0
    var backupCount = 0
    var model = "온라인"
    var storageIssue = ""
    var backupIssue = ""
    var updated = 0
}

struct LearningConfig: Codable, Equatable {
    var enabled = false
    var root = LearningStore.home.path
    var autoBackup = false
    var backup = ""
    var days = 90
    var limitMB = 512
    var local: URL { URL(fileURLWithPath: root).appendingPathComponent("Learning-v1") }
    var remote: URL { URL(fileURLWithPath: backup).appendingPathComponent("Datasets-v1") }
}

// Only these fields can enter a dataset. App tokens are installation-local HMACs.
// A switch carries a short history, so an offline trainer never joins two sessions.
struct LearningEvent: Codable, Equatable {
    let history: [String]
    let next: String?
    let source: Int?
    let units: Int?
    let displacement: Int?
    let latency: Int?

    init(history: [String], next: String) {
        self.history = history
        self.next = next
        source = nil; units = nil; displacement = nil; latency = nil
    }

    init(app: String, source: Int, units: Int, displacement: Int, latency: Int) {
        self.history = [app]
        self.next = nil
        self.source = source
        self.units = units
        self.displacement = displacement
        self.latency = latency
    }

    static func tokenOK(_ s: String) -> Bool {
        s.utf8.count == 16 && s.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
    }

    var valid: Bool {
        guard (1...8).contains(history.count), history.allSatisfy(Self.tokenOK) else { return false }
        if let next {
            return Self.tokenOK(next) && next != history.last && source == nil && units == nil &&
                displacement == nil && latency == nil
        }
        guard history.count == 1, let source, let units, let displacement, let latency else { return false }
        return (0...1).contains(source) && (-4096...4096).contains(units) && units != 0 &&
            (-4096...4096).contains(displacement) && displacement != 0 &&
            (units > 0) != (displacement > 0) && (1...3000).contains(latency)
    }
}

struct LearningBatch: Codable {
    let version: Int
    let day: Int
    let sequence: Int
    let events: [LearningEvent]
}

enum LearningStore {
    static let files = FileManager.default
    static let home: URL = {
        if let path = ProcessInfo.processInfo.environment["MAC_MIRROR_LEARNING_HOME"], path.hasPrefix("/") {
            return URL(fileURLWithPath: path, isDirectory: true)
        }
        return files.homeDirectoryForCurrentUser.appendingPathComponent("Library/Application Support/mac-mirror")
    }()
    static let configFile = home.appendingPathComponent("settings.json")
    static let keyFile = home.appendingPathComponent("learning.key")
    static let statusFile = home.appendingPathComponent("status.json")
    static let modelFile = home.appendingPathComponent("current.mmmodel")
    static let flushRequest = home.appendingPathComponent(".flush")
    static let encoder: JSONEncoder = {
        let enc = JSONEncoder()
        enc.outputFormatting = [.sortedKeys, .withoutEscapingSlashes]
        return enc
    }()
    static let batchDomain = "mac-mirror/learning/v1"
    static let modelDomain = "mac-mirror/model/v1"
    static var today: Int { Int(Date().timeIntervalSince1970 / 86400) }

    static func withLock<T>(_ action: () throws -> T) throws -> T {
        try files.createDirectory(at: home, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        let fd = Darwin.open(home.appendingPathComponent(".lock").path, O_RDWR | O_CREAT | O_NOFOLLOW, 0o600)
        guard fd >= 0 else { throw LearningProblem("설정 파일을 열 수 없습니다.") }
        defer { Darwin.close(fd) }
        let deadline = ProcessInfo.processInfo.systemUptime + 4
        while flock(fd, LOCK_EX | LOCK_NB) != 0 {
            guard errno == EWOULDBLOCK, ProcessInfo.processInfo.systemUptime < deadline else {
                throw LearningProblem("저장소 작업이 진행 중입니다. 잠시 후 다시 시도하세요.")
            }
            usleep(50_000)
        }
        return try action()
    }

    static func write(_ data: Data, to url: URL) throws {
        try data.write(to: url, options: .atomic)
        try files.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
    }

    static func read(_ url: URL, limit: Int = 2_000_000) throws -> Data {
        var current = url; current.removeAllCachedResourceValues()
        let meta = try current.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .fileSizeKey])
        guard meta.isRegularFile == true, meta.isSymbolicLink != true, let n = meta.fileSize, n <= limit
        else { throw LearningProblem("파일 크기 또는 형식이 잘못되었습니다.") }
        let data = try Data(contentsOf: url)
        guard data.count == n else { throw LearningProblem("파일을 다시 확인하세요.") }
        return data
    }

    static func config() throws -> LearningConfig {
        guard files.fileExists(atPath: configFile.path) else { return LearningConfig() }
        let c = try JSONDecoder().decode(LearningConfig.self, from: read(configFile, limit: 65536))
        guard c.root.hasPrefix("/"), (!c.autoBackup || c.backup.hasPrefix("/")),
              (1...3650).contains(c.days), (1...65536).contains(c.limitMB) else {
            throw LearningProblem("저장소 설정을 확인하세요.")
        }
        return c
    }

    static func key(create: Bool = false) throws -> SymmetricKey {
        if create && !files.fileExists(atPath: keyFile.path) && !files.fileExists(atPath: configFile.path) {
            let key = SymmetricKey(size: .bits256)
            try write(key.withUnsafeBytes { Data($0) }, to: keyFile)
        }
        guard let data = try? read(keyFile, limit: 32), data.count == 32 else {
            throw LearningProblem("학습 키를 찾을 수 없습니다. 원래 복구 키를 확인하세요.")
        }
        return SymmetricKey(data: data)
    }

    static func token(_ bundle: String, _ key: SymmetricKey) -> String {
        HMAC<SHA256>.authenticationCode(for: Data(("app/" + bundle).utf8), using: key)
            .prefix(8).map { String(format: "%02x", $0) }.joined()
    }

    static func seal(_ data: Data, _ key: SymmetricKey, _ domain: String) throws -> Data {
        let box = try AES.GCM.seal(data, using: key, authenticating: Data(domain.utf8))
        guard let result = box.combined else { throw LearningProblem("암호화 실패") }
        return result
    }

    static func unseal(_ data: Data, _ key: SymmetricKey, _ domain: String) throws -> Data {
        try AES.GCM.open(AES.GCM.SealedBox(combined: data), using: key, authenticating: Data(domain.utf8))
    }

    static func path(_ input: String, primary: Bool) throws -> String {
        let path = (input.trimmingCharacters(in: .whitespacesAndNewlines) as NSString).expandingTildeInPath
        guard path.hasPrefix("/"), !path.utf8.contains(0) else { throw LearningProblem("절대 경로를 선택하세요.") }
        let url = URL(fileURLWithPath: path).standardizedFileURL.resolvingSymlinksInPath()
        let parts = url.pathComponents
        guard parts.count > 2 else { throw LearningProblem("하위 폴더를 선택하세요.") }
        if parts[1] == "Volumes" {
            let volume = "/Volumes/" + parts[2]
            guard parts.count >= 4,
                  files.mountedVolumeURLs(includingResourceValuesForKeys: nil)?.contains(where: {
                    $0.standardizedFileURL.path == volume }) == true
            else { throw LearningProblem("외장 디스크 연결을 확인하세요.") }
        }
        if let i = parts.firstIndex(of: "CloudStorage") {
            guard !primary else { throw LearningProblem("동기화 폴더는 백업에만 사용할 수 있습니다.") }
            guard parts.count > i+2, files.fileExists(atPath: NSString.path(withComponents: Array(parts[...(i+1)]))) else {
                throw LearningProblem("클라우드 드라이브 연결을 확인하세요.")
            }
        }
        if primary && parts.contains("Mobile Documents") {
            throw LearningProblem("동기화 폴더는 백업에만 사용할 수 있습니다.")
        }
        return url.path
    }

    private static func marker(_ dir: URL, _ key: SymmetricKey) -> Data {
        Data(HMAC<SHA256>.authenticationCode(for: Data(("store/" + dir.lastPathComponent).utf8), using: key))
    }

    static func check(_ dir: URL, _ key: SymmetricKey, create: Bool = false) throws {
        let id = dir.appendingPathComponent("store.id")
        if create && !files.fileExists(atPath: id.path) {
            try files.createDirectory(at: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
            guard dir.resolvingSymlinksInPath().path == dir.path,
                  try files.contentsOfDirectory(atPath: dir.path).isEmpty else {
                throw LearningProblem("비어 있는 전용 폴더를 선택하세요.")
            }
            try write(marker(dir, key), to: id)
        }
        guard dir.resolvingSymlinksInPath().path == dir.path else {
            throw LearningProblem("저장소 경로가 변경됐습니다. \(dir.path)")
        }
        let actual: Data
        do { actual = try read(id, limit: 32) }
        catch {
            throw LearningProblem("폴더 연결과 접근 권한을 확인하세요. \(dir.path) · \(error.localizedDescription)")
        }
        guard actual == marker(dir,key) else { throw LearningProblem("이 저장소의 학습 키가 다릅니다.") }
    }

    static func chunks(_ dir: URL) throws -> [URL] {
        try files.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.fileSizeKey])
            .filter { $0.pathExtension == "mmlearn" }.sorted { $0.lastPathComponent < $1.lastPathComponent }
    }

    static func decode(_ data: Data, _ key: SymmetricKey, name: String) throws -> LearningBatch {
        let clear = try unseal(data, key, batchDomain)
        let batch = try JSONDecoder().decode(LearningBatch.self, from: clear)
        guard batch.version == 1, batch.day >= 0, (0...99999999).contains(batch.sequence),
              batch.events.count <= 256, batch.events.allSatisfy(\.valid),
              name == filename(batch) else { throw LearningProblem("학습 묶음 검증 실패") }
        return batch
    }

    static func filename(_ b: LearningBatch) -> String {
        String(format: "%08d-%08d.mmlearn", b.day, b.sequence)
    }

    // Immutable, independently authenticated chunks. File Provider can sync a
    // whole file without racing an open database or a changing journal.
    @discardableResult
    static func append(_ events: [LearningEvent], in c: LearningConfig, key: SymmetricKey,
                       day: Int = today) throws -> URL {
        try check(c.local, key)
        guard events.count <= 256 && events.allSatisfy(\.valid) else { throw LearningProblem("잘못된 학습 기록") }
        var n = 0
        let existing = try chunks(c.local)
        if let last = existing.last(where: { Int($0.lastPathComponent.prefix(8)) == day }) {
            let parts = last.deletingPathExtension().lastPathComponent.split(separator: "-")
            guard parts.count == 2, Int(parts[0]) == day, let seq = Int(parts[1]),
                  (0..<99999999).contains(seq) else { throw LearningProblem("학습 묶음 이름을 확인하세요.") }
            n = seq + 1
        }
        let batch = LearningBatch(version: 1, day: day, sequence: n, events: events)
        let url = c.local.appendingPathComponent(filename(batch))
        guard !files.fileExists(atPath: url.path) else { throw LearningProblem("학습 묶음 번호 충돌") }
        let bytes = try seal(encoder.encode(batch), key, batchDomain)
        let used = try existing.reduce(0) {
            $0 + (try $1.resourceValues(forKeys: [.fileSizeKey]).fileSize ?? 0)
        }
        if used + bytes.count > c.limitMB * 1_000_000 {
            try prune(c, key: key, day: day, reserve: bytes.count)
        }
        try write(bytes, to: url)
        return url
    }

    @discardableResult
    static func copy(_ from: URL, to: URL, _ key: SymmetricKey, verifyExisting: Bool) throws -> Int {
        try check(from, key)
        try check(to, key)
        let existing = Set(try chunks(to).map(\.lastPathComponent))
        var copied = 0
        for url in try chunks(from) {
            let name = url.lastPathComponent
            if !verifyExisting && existing.contains(name) { continue }
            let dest = to.appendingPathComponent(name)
            let bytes = try read(url)
            _ = try decode(bytes, key, name: name)
            if !existing.contains(name) {
                try write(bytes, to: dest)
                copied += 1
            }
            guard try read(dest) == bytes else { throw LearningProblem("복사본 충돌 또는 손상. \(name)") }
        }
        return copied
    }

    static func prune(_ c: LearningConfig, key: SymmetricKey, day: Int = today, reserve: Int = 0) throws {
        try check(c.local, key)
        var bytes = reserve
        for url in try chunks(c.local).reversed() {
            let meta = try url.resourceValues(forKeys: [.fileSizeKey])
            bytes += meta.fileSize ?? 0
            if bytes > c.limitMB * 1_000_000 || (Int(url.lastPathComponent.prefix(8)) ?? day) <= day - c.days {
                // Never remove an unverified file or the only copy of a pending automatic backup.
                let data = try read(url)
                _ = try decode(data, key, name: url.lastPathComponent)
                if c.autoBackup {
                    let dest = c.remote.appendingPathComponent(url.lastPathComponent)
                    guard (try? read(dest)) == data else { continue }
                }
                try files.removeItem(at: url)
                bytes -= data.count
            }
        }
        if bytes > c.limitMB * 1_000_000 {
            throw LearningProblem("백업을 기다리는 묶음이 있어 용량 한도에서 기록을 일시 중지했습니다.")
        }
    }

    @discardableResult
    static func configure(_ proposed: LearningConfig, restore: Bool = false,
                          recoveryKey: Data? = nil) throws -> LearningConfig {
        try withLock {
            var c = proposed
            let old = try config()
            guard (1...3650).contains(c.days), (1...65536).contains(c.limitMB) else {
                throw LearningProblem("보관 기간은 1~3650일, 용량은 1~65536 MB로 지정하세요.")
            }
            if !restore && files.fileExists(atPath: configFile.path) &&
                c.root == old.root && c.backup == old.backup && c.days == old.days && c.limitMB == old.limitMB &&
                (!c.enabled || old.enabled) && (!c.autoBackup || old.autoBackup) &&
                (c.enabled != old.enabled || c.autoBackup != old.autoBackup) {
                // Turning collection or backup off must also work without the SSD.
                try write(encoder.encode(c), to: configFile)
                return c
            }
            c.root = try path(c.root, primary: true)
            if !c.backup.isEmpty || c.autoBackup || restore {
                c.backup = try path(c.backup, primary: false)
                guard !c.backup.hasPrefix(c.root + "/"), !c.root.hasPrefix(c.backup + "/"), c.root != c.backup else {
                    throw LearningProblem("주 저장소와 백업 폴더는 분리하세요.")
                }
            }
            let key: SymmetricKey
            if let recoveryKey {
                guard restore, recoveryKey.count == 32, !files.fileExists(atPath: keyFile.path) else {
                    throw LearningProblem("유효한 복구 키 파일을 선택하세요. 기존 키는 덮어쓸 수 없습니다.")
                }
                key = SymmetricKey(data: recoveryKey)
            } else {
                key = try Self.key(create: !restore)
            }
            if restore {
                try check(c.remote, key)
                guard !files.fileExists(atPath: c.local.path), try !chunks(c.remote).isEmpty else {
                    throw LearningProblem("백업과 비어 있는 새 복원 경로를 선택하세요.")
                }
                try check(c.local, key, create: true)
                try copy(c.remote, to: c.local, key, verifyExisting: true)
            } else {
                try check(c.local, key, create: true)
                if files.fileExists(atPath: configFile.path) && old.local != c.local {
                    try copy(old.local, to: c.local, key, verifyExisting: true)
                }
                if try chunks(c.local).isEmpty { try append([], in: c, key: key) }
            }
            if c.autoBackup {
                try check(c.remote, key, create: true)
                try copy(c.local, to: c.remote, key, verifyExisting: true)
            }
            if let recoveryKey { try write(recoveryKey, to: keyFile) }
            try write(encoder.encode(c), to: configFile)
            return c
        }
    }

    static func backup(verify: Bool) throws -> Int {
        if verify, let data = try? read(statusFile),
           let status = try? JSONDecoder().decode(LearningStatus.self, from: data),
           status.connected && Date().timeIntervalSince1970 - Double(status.updated) < 90 {
            try write(Data(), to: flushRequest)
            for _ in 0..<40 {
                if !files.fileExists(atPath: flushRequest.path) { break }
                usleep(100_000)
            }
            guard !files.fileExists(atPath: flushRequest.path) else {
                throw LearningProblem("대기 중인 기록이 있습니다. helper와 저장소를 확인하세요.")
            }
        }
        return try withLock {
            let c = try config()
            guard !c.backup.isEmpty else { throw LearningProblem("백업 폴더를 먼저 지정하세요.") }
            let key = try key()
            try check(c.remote, key, create: verify)
            return try copy(c.local, to: c.remote, key, verifyExisting: verify)
        }
    }
}
