import Combine
import AppKit
import SwiftUI

struct TrainerStatus: Decodable {
    let checked: Int
    let status: String
    let new: Int?
    let trained: Int?

    func label(_ switches: Int, backup: Bool) -> String {
        if !backup { return "로컬 재학습 대기 · 자동 백업 꺼짐" }
        if Date().timeIntervalSince1970 - Double(checked) > 900 { return "로컬 학습 서비스 확인 필요" }
        switch status {
        case "retry": return "로컬 학습 재시도 예정"
        case "waiting_idle": return "로컬 학습 · 충전 및 유휴 대기"
        case "awaiting_helper": return "로컬 모델 적용 대기"
        case "rolled_back": return "로컬 모델 롤백 완료"
        case "retained": return "로컬 평가 완료 · 기존 예측 유지"
        default:
            if trained == nil || switches < 200 { return "맥 자동 학습 · 앱 전환 \(switches) / 200건" }
            return "맥 자동 학습 · 새 전환 \(new ?? 0) / 500건"
        }
    }
}

private struct PluginsSettingsView: View {
    @State private var manifests: [PluginManifest] = []
    @State private var config = PluginsConfig()
    @State private var status: PluginsStatusSnapshot? = nil
    @State private var message = ""
    @State private var failure = false
    private let refresh = Timer.publish(every: 2, on: .main, in: .common).autoconnect()

    private func reload() {
        manifests = PluginStore.discoverPlugins()
        config = PluginStore.loadConfig()
        status = PluginStore.loadStatus()
    }

    private func statusEntry(for id: String) -> PluginStatusEntry? {
        status?.plugins.first(where: { $0.id == id })
    }

    private func togglePlugin(_ id: String, enabled: Bool) {
        do {
            try PluginStore.setEnabled(id, enabled: enabled)
            config.enabled[id] = enabled
            failure = false
            message = enabled ? "\(id) 플러그인을 켰습니다." : "\(id) 플러그인을 껐습니다."
            reload()
        } catch {
            failure = true
            message = error.localizedDescription
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("앱별 확장 플러그인을 관리합니다. 새로 추가된 플러그인은 기본적으로 꺼져 있습니다.")
                .font(.callout).foregroundStyle(.secondary)
            if manifests.isEmpty {
                VStack(spacing: 8) {
                    Spacer()
                    Image(systemName: "puzzlepiece.extension").font(.system(size: 32)).foregroundStyle(.secondary)
                    Text("설치된 플러그인이 없습니다").font(.headline)
                    Text(PluginStore.pluginsDir.path).font(.caption).foregroundStyle(.secondary).lineLimit(1)
                    Spacer()
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                ScrollView {
                    VStack(spacing: 8) {
                        ForEach(manifests, id: \.id) { m in
                            let st = statusEntry(for: m.id)
                            let isOn = config.isEnabled(m.id)
                            let stateLabel = st?.stateLabel ?? (isOn ? "대기 중" : "꺼짐")
                            let lastError = st?.lastError ?? ""
                            VStack(alignment: .leading, spacing: 6) {
                                HStack(alignment: .center, spacing: 10) {
                                    VStack(alignment: .leading, spacing: 2) {
                                        HStack(spacing: 6) {
                                            Text(m.name).font(.headline)
                                            Text("v\(m.version)").font(.caption).foregroundStyle(.secondary)
                                            Text(m.scopeLabel)
                                                .font(.caption2)
                                                .padding(.horizontal, 6)
                                                .padding(.vertical, 2)
                                                .background(Color.accentColor.opacity(0.14))
                                                .cornerRadius(4)
                                        }
                                        Text("\(m.id) · \(m.capabilities.joined(separator: ", "))")
                                            .font(.caption).foregroundStyle(.secondary).lineLimit(1)
                                    }
                                    Spacer()
                                    Text(stateLabel)
                                        .font(.caption)
                                        .foregroundColor(st?.state == "error" ? .red : (st?.connected == true ? .green : .secondary))
                                        .help(lastError)
                                    Toggle("", isOn: Binding(
                                        get: { config.isEnabled(m.id) },
                                        set: { togglePlugin(m.id, enabled: $0) }
                                    ))
                                    .labelsHidden()
                                    .toggleStyle(.switch)
                                    .accessibilityLabel("\(m.id) 플러그인")
                                }
                                if !m.description.isEmpty {
                                    Text(m.description).font(.caption).foregroundStyle(.secondary).lineLimit(2)
                                }
                                if !lastError.isEmpty {
                                    Text(lastError).font(.caption).foregroundColor(.red).lineLimit(1)
                                }
                            }
                            .padding(10)
                            .background(Color(NSColor.controlBackgroundColor))
                            .cornerRadius(8)
                        }
                    }
                }
            }
            Divider()
            HStack {
                Text(message).font(.callout).foregroundColor(failure ? .red : .secondary).lineLimit(1)
                Spacer()
                Button("새로고침", action: reload)
                Button("플러그인 폴더 열기") {
                    try? PluginStore.ensurePrivateDir(PluginStore.pluginsDir)
                    NSWorkspace.shared.open(PluginStore.pluginsDir)
                }
            }
        }
        .onAppear { reload() }
        .onReceive(refresh) { _ in reload() }
    }
}

private struct LearningSettings: View {
    @State private var selectedTab: Int = CommandLine.arguments.contains("--plugins") ? 1 : 0
    @State private var trainer: TrainerStatus?
    @State private var draft = LearningConfig()
    @State private var state: LearningStatus?
    @State private var busy = false
    @State private var message = ""
    @State private var failure = false
    @State private var restoring = false
    @State private var initialized = false
    private let refresh = Timer.publish(every: 2, on: .main, in: .common).autoconnect()

    private func show(_ text: String, failed: Bool = false) {
        failure = failed
        message = text
    }

    private func reload() {
        guard let data = try? LearningStore.read(LearningStore.statusFile) else { return }
        let url = LearningStore.home.appendingPathComponent("trainer-status.json")
        trainer = try? JSONDecoder().decode(TrainerStatus.self, from: LearningStore.read(url))
        state = try? JSONDecoder().decode(LearningStatus.self, from: data)
    }

    private func folder(_ name: String, _ value: Binding<String>) -> some View {
        HStack(spacing: 10) {
            TextField(name, text: value).textFieldStyle(.roundedBorder).accessibilityLabel(name)
            Button("선택…") {
                let panel = NSOpenPanel()
                panel.title = name
                panel.canChooseFiles = false
                panel.canChooseDirectories = true
                panel.canCreateDirectories = true
                panel.allowsMultipleSelection = false
                if !value.wrappedValue.isEmpty { panel.directoryURL = URL(fileURLWithPath: value.wrappedValue) }
                if panel.runModal() == .OK, let url = panel.url { value.wrappedValue = url.path }
            }.accessibilityLabel(name + " 선택")
        }
    }

    private func save(restore: Bool = false) {
        let proposed = draft
        var imported: Data?
        if restore && !LearningStore.files.fileExists(atPath: LearningStore.keyFile.path) {
            let panel = NSOpenPanel()
            panel.title = "이전에 내보낸 mac-mirror 학습 키 선택"
            panel.allowsMultipleSelection = false
            guard panel.runModal() == .OK, let selected = panel.url else { return }
            do { imported = try LearningStore.read(selected, limit: 32) }
            catch { show(error.localizedDescription, failed: true); return }
        }
        let key = imported
        busy = true
        show(restore ? "백업을 검증하고 복원하는 중…" : "저장소를 검증하는 중…")
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result { try LearningStore.configure(proposed, restore: restore, recoveryKey: key) }
            DispatchQueue.main.async {
                busy = false
                switch result {
                case .success(let c):
                    draft = c
                    initialized = true
                    show(restore ? "새 폴더에 복원하고 저장 위치를 변경했습니다." : "설정을 저장했습니다.")
                case .failure(let error): show(error.localizedDescription, failed: true)
                }
                reload()
            }
        }
    }

    private func manualBackup() {
        guard (try? LearningStore.config()) == draft else {
            show("변경한 설정을 먼저 저장하세요.", failed: true)
            return
        }
        busy = true
        show("저장된 묶음을 복사하고 검증하는 중…")
        DispatchQueue.global(qos: .userInitiated).async {
            let result = Result { try LearningStore.backup(verify: true) }
            DispatchQueue.main.async {
                busy = false
                switch result {
                case .success(let n): show("백업 폴더 검증 완료 · 새 묶음 \(n)개")
                case .failure(let error): show(error.localizedDescription, failed: true)
                }
                reload()
            }
        }
    }

    private func exportKey() {
        let panel = NSSavePanel()
        panel.title = "Colab 및 복원용 키 내보내기"
        panel.message = "이 키로 학습 데이터를 열 수 있습니다. Drive와 별도의 안전한 위치에 보관하세요."
        panel.nameFieldStringValue = "mac-mirror-learning.key"
        guard panel.runModal() == .OK, let url = panel.url else { return }
        do {
            let path = try LearningStore.path(url.path, primary: true)
            let c = try LearningStore.config()
            guard !path.hasPrefix(c.root + "/"), c.backup.isEmpty || !path.hasPrefix(c.backup + "/") else {
                throw LearningProblem("학습 저장소와 백업 폴더 밖에 보관하세요.")
            }
            let key = try LearningStore.key()
            try LearningStore.write(key.withUnsafeBytes { Data($0) }, to: url)
            show("복구 키를 내보냈습니다. 백업과 분리해 보관하세요.")
        } catch { show(error.localizedDescription, failed: true) }
    }

    private var running: Bool {
        if let s = state { return abs(Date().timeIntervalSince1970 - Double(s.updated)) < 90 }
        return false
    }

    private var summary: String {
        guard let s = state else { return "helper 상태 확인 중" }
        if !s.trusted { return "손쉬운 사용 권한 필요" }
        if !running { return "helper 응답 대기 중" }
        if !draft.enabled { return "학습 꺼짐" }
        return s.connected ? "학습 중 · \(s.model)" : "뷰어 연결 대기 중"
    }

    private func trainingProgress(_ s: LearningStatus) -> String {
        if let trainer { return trainer.label(s.transitions, backup: draft.autoBackup) }
        if s.transitions < 200 { return "Colab 준비 · 전환 \(s.transitions) / 200건" }
        guard draft.autoBackup, s.storageIssue.isEmpty, s.backupIssue.isEmpty,
              s.batches > 0, s.backupCount >= s.batches else {
            return "전환 200건 이상 · 백업 확인 필요"
        }
        // A successful File Provider write can't confirm a server upload.
        return "Colab 준비 · Drive 동기화 확인"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack {
                Image(systemName: "display.2").font(.system(size: 28)).foregroundColor(.accentColor)
                VStack(alignment: .leading, spacing: 3) {
                    Text("mac-mirror").font(.title2.bold())
                    Text("개인화 학습 및 저장 공간").foregroundStyle(.secondary)
                }
                Spacer().frame(width: 12)
                Picker("", selection: $selectedTab) {
                    Text("학습").tag(0)
                    Text("플러그인").tag(1)
                }
                .labelsHidden()
                .pickerStyle(.segmented)
                .frame(width: 136)
                Spacer()
                if selectedTab == 0 {
                    if state?.trusted == false {
                        Button(summary) {
                            let binary = FileManager.default.homeDirectoryForCurrentUser
                                .appendingPathComponent(".local/bin/mac-mirror-helper")
                            if FileManager.default.fileExists(atPath: binary.path) {
                                NSWorkspace.shared.activateFileViewerSelecting([binary])
                            }
                            NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility")!)
                        }.help("Finder에 표시되는 mac-mirror-helper를 손쉬운 사용 목록에 추가하세요.")
                    } else {
                        Text(summary).font(.callout).foregroundStyle(.secondary)
                    }
                }
            }
            Divider()
            if selectedTab == 1 {
                PluginsSettingsView()
            } else {
            HStack {
                Toggle("앱 전환과 스크롤 패턴 학습", isOn: $draft.enabled).toggleStyle(.switch)
                Spacer()
                if let s = state, running && draft.enabled {
                    Text(trainingProgress(s))
                        .font(.callout).foregroundStyle(.secondary)
                }
            }
            Text("뷰어를 사용할 때 앱 식별 코드와 이동량을 학습합니다. 화면, 입력한 글자, 앱 이름은 저장하지 않습니다.")
                .font(.callout).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            VStack(alignment: .leading, spacing: 8) {
                Text("주 저장소").font(.headline)
                folder("학습 데이터 폴더", $draft.root)
                HStack {
                    Text("보관 기간")
                    TextField("기간", value: $draft.days, format: .number.grouping(.never))
                        .textFieldStyle(.roundedBorder).frame(width: 60)
                    Text("일").foregroundStyle(.secondary)
                    Spacer().frame(width: 12)
                    Text("용량 한도")
                    TextField("용량", value: $draft.limitMB, format: .number.grouping(.never))
                        .textFieldStyle(.roundedBorder).frame(width: 74)
                    Text("MB").foregroundStyle(.secondary)
                    Spacer()
                    if let s = state, running {
                        Text("\(ByteCountFormatter.string(fromByteCount: Int64(s.bytes), countStyle: .file)) · 대기 \(s.pending)건")
                            .font(.callout).foregroundStyle(.secondary)
                    }
                }
                Text("저장 위치를 바꾸면 기존 묶음을 검증해 복사하고 원본을 남깁니다.").font(.callout).foregroundStyle(.secondary)
            }
            Divider()
            VStack(alignment: .leading, spacing: 9) {
                Toggle("암호화된 묶음 자동 백업", isOn: $draft.autoBackup).toggleStyle(.switch)
                folder("백업 폴더", $draft.backup)
                Text("Google Drive 동기화 폴더를 선택할 수 있습니다. 보관 한도는 주 저장소에만 적용됩니다.")
                    .font(.callout).foregroundStyle(.secondary)
                HStack {
                    Button("지금 백업", action: manualBackup).disabled(!initialized || draft.backup.isEmpty)
                    Button("백업 복원…") { restoring = true }.disabled(draft.backup.isEmpty)
                    Button("복구 키 내보내기…", action: exportKey).disabled(!initialized)
                    Spacer()
                    if let s = state, running && draft.autoBackup {
                        Text("백업 폴더 \(s.backupCount)개").foregroundStyle(.secondary)
                    }
                }
            }
            if let s = state, !s.storageIssue.isEmpty || !s.backupIssue.isEmpty || s.skipped > 0 {
                HStack {
                    Text([s.storageIssue, s.backupIssue, s.skipped > 0 ? "메모리 한도 초과 \(s.skipped)건" : ""]
                            .filter { !$0.isEmpty }.joined(separator: " · "))
                        .foregroundColor(.orange).lineLimit(2).help(s.storageIssue + " " + s.backupIssue)
                    Spacer()
                    Button("파일 접근 권한…") {
                        NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_FilesAndFolders")!)
                    }
                }
            } else if let s = state, running && draft.enabled {
                Text("최근 학습 기록 · 앱 전환 \(s.transitions)건 · 스크롤 \(s.wheels)건 · \(s.model)")
                    .font(.callout).foregroundStyle(.secondary)
            }
            Spacer(minLength: 0)
            Divider()
            HStack {
                if busy { ProgressView().controlSize(.small) }
                Text(message).foregroundColor(failure ? .red : .secondary).lineLimit(2).help(message)
                Spacer()
                Button("설정 저장") { save() }.keyboardShortcut(.defaultAction)
            }
            }
        }
        .padding(24)
        .frame(width: 640, height: 550)
        .disabled(busy)
        .onAppear {
            do {
                draft = try LearningStore.config()
                initialized = LearningStore.files.fileExists(atPath: LearningStore.configFile.path)
                reload()
            } catch { show(error.localizedDescription, failed: true) }
        }
        .onReceive(refresh) { _ in reload() }
        .alert("새 폴더로 복원할까요?", isPresented: $restoring) {
            Button("취소", role: .cancel) {}
            Button("복원") { save(restore: true) }
        } message: {
            Text("주 저장소에 지정한 새 폴더로 복원하고 설정을 전환합니다. 기존 폴더는 유지합니다.")
        }
    }
}

private final class SettingsDelegate: NSObject, NSApplicationDelegate {
    var window: NSWindow?
    func applicationDidFinishLaunching(_ notification: Notification) {
        let menu = NSMenu()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "mac-mirror 종료", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        menu.addItem(withTitle: "mac-mirror", action: nil, keyEquivalent: "").submenu = appMenu
        let edit = NSMenu(title: "편집")
        for (name, action, key) in [("잘라내기", "cut:", "x"), ("복사", "copy:", "c"),
                                    ("붙여넣기", "paste:", "v"), ("전체 선택", "selectAll:", "a")] {
            edit.addItem(withTitle: name, action: Selector(action), keyEquivalent: key)
        }
        menu.addItem(withTitle: "편집", action: nil, keyEquivalent: "").submenu = edit
        NSApp.mainMenu = menu
        let w = NSWindow(contentViewController: NSHostingController(rootView: LearningSettings()))
        w.styleMask = [.titled, .closable, .miniaturizable]
        w.title = "mac-mirror 설정"
        w.isReleasedWhenClosed = false
        w.center()
        w.makeKeyAndOrderFront(nil)
        window = w
        NSApp.activate(ignoringOtherApps: true)
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

func runLearningCommands() {
    let args = CommandLine.arguments
    if args.contains("--settings") || args.contains("--plugins") || URL(fileURLWithPath: args[0]).lastPathComponent == "mac-mirror-settings" {
        let app = NSApplication.shared
        let delegate = SettingsDelegate()
        app.delegate = delegate
        app.setActivationPolicy(.regular)
        withExtendedLifetime(delegate) { app.run() }
        exit(0)
    }
    guard args.count > 1, args[1].hasPrefix("--learning-") else { return }
    do {
        switch args[1] {
        case "--learning-configure", "--learning-restore":
            guard args.count == 4 else { throw LearningProblem("주 저장소 및 백업 폴더가 필요합니다.") }
            var c = try LearningStore.config()
            c.enabled = true
            c.root = args[2]
            c.autoBackup = true
            c.backup = args[3]
            try LearningStore.configure(c, restore: args[1] == "--learning-restore")
        case "--learning-backup":
            print("Verified. New batches: \(try LearningStore.backup(verify: true))")
        case "--learning-status":
            if let status = try? LearningStore.read(LearningStore.statusFile) {
                print(String(decoding: status, as: UTF8.self))
            }
        default: throw LearningProblem("Unknown learning command")
        }
        print(String(decoding: try LearningStore.encoder.encode(LearningStore.config()), as: UTF8.self))
        exit(0)
    } catch {
        fputs("mac-mirror: \(error.localizedDescription)\n", stderr)
        exit(1)
    }
}
