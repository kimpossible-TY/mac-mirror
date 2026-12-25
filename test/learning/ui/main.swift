// Native AppKit test host. Events go directly to this process's isolated
// window. It never posts global events, reads other windows or uses the real key.
import AppKit

let output = URL(fileURLWithPath: CommandLine.arguments[2], isDirectory: true)
let phase = CommandLine.arguments[3]
precondition(output.path.contains("/build/learning/ui."))
precondition(LearningStore.home.path == output.appendingPathComponent("test-home").path)
let primary = output.appendingPathComponent("primary").path
let backup = output.appendingPathComponent("backup").path
let second = output.appendingPathComponent("second").path

func allViews(_ v: NSView) -> [NSView] { [v] + v.subviews.flatMap(allViews) }
func pump(_ t: Double) { RunLoop.current.run(until: Date().addingTimeInterval(t)) }
func check(_ value: Bool, _ label: String) {
    if !value { fputs("FAIL: \(label)\n", stderr); exit(1) }
    print("PASS \(label)")
}

func click(_ w: NSWindow, _ x: CGFloat, _ y: CGFloat) {
    let point = w.contentView!.convert(CGPoint(x: x, y: y), to: nil)
    for type in [NSEvent.EventType.leftMouseDown, .leftMouseUp] {
        w.sendEvent(NSEvent.mouseEvent(with: type, location: point, modifierFlags: [],
            timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: w.windowNumber,
            context: nil, eventNumber: 1, clickCount: 1, pressure: 1)!)
    }
    pump(0.35)
}

func edit(_ w: NSWindow, _ f: NSTextField, _ value: String) {
    w.makeFirstResponder(f)
    guard let editor = f.currentEditor() as? NSTextView else { exit(2) }
    editor.selectAll(nil)
    editor.insertText(value, replacementRange: editor.selectedRange())
    w.makeFirstResponder(nil)
    pump(0.1)
}

func capture(_ view: NSView, _ name: String) throws {
    guard let bitmap = view.bitmapImageRepForCachingDisplay(in: view.bounds) else { exit(3) }
    view.cacheDisplay(in: view.bounds, to: bitmap)
    try bitmap.representation(using: .png, properties: [:])!.write(to: output.appendingPathComponent(name + ".png"))
}

func cancelPanel(_ w: NSWindow, _ x: CGFloat, _ y: CGFloat, _ title: String) {
    var opened = false
    let timer = Timer(timeInterval: 0.15, repeats: true) { t in
        if let panel = NSApp.windows.compactMap({ $0 as? NSSavePanel }).first(where: { $0.title == title }) {
            t.invalidate()
            opened = true
            panel.cancel(nil)
        }
    }
    RunLoop.main.add(timer, forMode: .common)
    RunLoop.main.add(timer, forMode: .modalPanel)
    click(w, x, y)
    timer.invalidate()
    check(opened, title + " panel and cancel")
}

@MainActor func test(_ w: NSWindow) async throws {
    let v = w.contentView!
    let controls = allViews(v).compactMap { $0 as? NSSwitch }
    let fields = allViews(v).compactMap { $0 as? NSTextField }.filter { $0.isEditable }
    check(controls.count == 2 && fields.count == 4, "two toggles and four editable fields")
    func save() async {
        click(w, 578, v.bounds.height - 37)
        try? await Task.sleep(nanoseconds: 500_000_000)
    }
    if phase == "save" {
        for c in controls { c.performClick(nil); pump(0.15) }
        for (f,s) in zip(fields, [primary, "60", "256", backup]) { edit(w,f,s) }
        await save()
        let c = try LearningStore.config()
        check(c.enabled && c.autoBackup && c.root == primary && c.backup == backup &&
              c.days == 60 && c.limitMB == 256, "save location, limits, toggles")
        var status = LearningStatus()
        status.trusted = true
        status.updated = Int(Date().timeIntervalSince1970)
        status.transitions = 13
        try LearningStore.write(LearningStore.encoder.encode(status), to: LearningStore.statusFile)
        let json = Data("{\"checked\":\(status.updated),\"status\":\"collecting\"}".utf8)
        try LearningStore.write(json, to: LearningStore.home.appendingPathComponent("trainer-status.json"))
        let trainer = try JSONDecoder().decode(TrainerStatus.self, from: json)
        check(trainer.label(13, backup: true).contains("13 / 200"), "local trainer progress")
        try? await Task.sleep(nanoseconds: 2200000000)
        try capture(v, "saved")
    } else if phase == "verify" {
        check(fields.map { $0.stringValue } == [primary, "60", "256", backup] &&
              controls.allSatisfy { $0.state == .on }, "reopened persisted settings")
        let c = try LearningStore.config()
        edit(w, fields[0], backup)
        await save()
        let rejected = try LearningStore.config()
        check(c == rejected, "overlapping paths rejected")
        try capture(v, "invalid")
        edit(w, fields[0], second)
        await save()
        let moved = try LearningStore.config()
        let old = try LearningStore.chunks(c.local)
        let new = try LearningStore.chunks(moved.local)
        check(moved.root == second && !old.isEmpty && old.count == new.count, "migrated to new folder with original intact")
        let url = try LearningStore.append([], in: moved, key: LearningStore.key())
        let dest = moved.remote.appendingPathComponent(url.lastPathComponent)
        check(!FileManager.default.fileExists(atPath: dest.path), "new batch awaiting backup")
        click(w, 55, 405)
        try? await Task.sleep(nanoseconds: 500_000_000)
        let matches = try LearningStore.read(dest) == LearningStore.read(url)
        check(matches, "manual backup copied and verified latest batch")
        try capture(v, "backed-up")
    } else if phase == "panels" {
        let c = try LearningStore.config()
        let key = try LearningStore.read(LearningStore.keyFile)
        cancelPanel(w, 260, 406, "Colab 및 복원용 키 내보내기")
        cancelPanel(w, 588, 206, "학습 데이터 폴더")
        cancelPanel(w, 588, 349, "백업 폴더")
        let intact = try LearningStore.config() == c && LearningStore.read(LearningStore.keyFile) == key
        check(intact, "panel cancellation preserved settings and key")
    } else { exit(4) }
}

Task { @MainActor in
    try? await Task.sleep(nanoseconds: 2_000_000_000)
    if let w = NSApp.windows.first(where: { $0.title == "mac-mirror 설정" }) {
        do { try await test(w); exit(0) }
        catch { fputs("FAIL: \(error)\n", stderr); exit(1) }
    }
    exit(2)
}
runLearningCommands()
