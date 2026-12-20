import AppKit

// Each process renders only its own synthetic document. No desktop capture.
final class Page: NSView {
    override var isFlipped: Bool { true }
    let dark = CommandLine.arguments[1] == "B"
    let notes = CommandLine.arguments[1] == "C"
    private var rows = [NSAttributedString]()

    // Resolve the real font once after AppKit launch. Do not ask for a new
    // dynamic system font during each CoreText draw or rely on glyph fallback.
    func prepareDocument() {
        let name = dark ? "AppleSDGothicNeo-Regular" : "Menlo-Regular"
        guard let font = NSFont(name: name, size: 15) else {
            fputs("Reader font unavailable\n", stderr)
            exit(5)
        }
        let style: [NSAttributedString.Key: Any] = [
            .font: font, .foregroundColor: dark ? NSColor.white : NSColor.black
        ]
        rows = (0..<100).map { i in
            let row = String(i * 735193 + 138269)
            let text = notes ? "Notes C    \(row)   Recent changes and open questions" :
                       dark ? "문서 B   \(row)    화면 보간과 문자 스크롤 테스트" :
                              "Reader A   \(row)   Text scrolling on macOS"
            return NSAttributedString(string: text, attributes: style)
        }
        needsDisplay = true
    }

    override func draw(_ dirty: NSRect) {
        (notes ? NSColor(deviceRed:0.76,green:0.90,blue:0.95,alpha:1) : dark ? NSColor.black : NSColor.white).setFill()
        dirty.fill()
        for (i, row) in rows.enumerated() {
            let y = CGFloat(i * 24)
            guard y + 24 >= dirty.minY && y <= dirty.maxY else { continue }
            row.draw(at: NSPoint(x: 10 + (i * 37) % 159, y: Int(y)+2))
        }
    }
}
let app = NSApplication.shared
app.setActivationPolicy(.regular)
let rect = NSRect(x:0,y:0,width:640,height:400)
let window = NSWindow(contentRect:rect,styleMask:[.titled],backing:.buffered,defer:false)
window.title = "mac-mirror • Reader " + CommandLine.arguments[1]
let page = Page(frame:NSRect(x:0,y:0,width:640,height:2400))
let scroll = NSScrollView(frame:rect)
scroll.documentView = page
window.contentView = scroll
window.center()
app.finishLaunching()
page.prepareDocument()
func pump(_ interval: Double) {
    let deadline = Date(timeIntervalSinceNow:interval)
    while Date() < deadline {
        if let event = app.nextEvent(matching:.any,until:deadline,inMode:.default,dequeue:true) {
            app.sendEvent(event)
        }
    }
}
// Keep servicing focus and Accessibility events even while the other reader
// is active. The fixture requests one frame at a time over the pipe.
var input = pollfd(fd: STDIN_FILENO, events: Int16(POLLIN), revents: 0)
while true {
    if poll(&input, 1, 0) == 0 { pump(0.005); continue }
    guard let cmd = readLine() else { break }
    if cmd == "activate" {
        window.makeKeyAndOrderFront(nil)
        app.activate(ignoringOtherApps:true)
        let deadline = Date(timeIntervalSinceNow:2)
        repeat { pump(0.005) } while (!app.isActive || !window.isKeyWindow) && Date() < deadline
        guard app.isActive && window.isKeyWindow else { exit(3) }
        FileHandle.standardOutput.write(Data("ok\n".utf8))
        continue
    } else if cmd == "focus" {
        window.makeKeyAndOrderFront(nil)
        app.activate(ignoringOtherApps:true)
        pump(0.35)
        if !app.isActive || !window.isKeyWindow {
            window.makeKeyAndOrderFront(nil)
            app.activate(ignoringOtherApps:true)
            pump(0.35)
        }
    } else if cmd.hasPrefix("scroll "), let delta = Int(cmd.dropFirst(7)),
              delta != 0 && (-96...96).contains(delta) {
        let y = scroll.contentView.bounds.origin.y
        let target = y + CGFloat(delta)
        scroll.contentView.scroll(to:NSPoint(x:0,y:target))
        scroll.reflectScrolledClipView(scroll.contentView)
        pump(0.035)
        guard scroll.contentView.bounds.origin.y == target else { exit(4) }
    } else if cmd != "frame" { exit(2) }
    guard app.isActive && window.isKeyWindow else { fputs("focus error active=\(app.isActive) key=\(window.isKeyWindow)\n",stderr); exit(3) }
    window.displayIfNeeded()
    let rep = NSBitmapImageRep(bitmapDataPlanes:nil,pixelsWide:640,pixelsHigh:400,
        bitsPerSample:8,samplesPerPixel:4,hasAlpha:true,isPlanar:false,colorSpaceName:.deviceRGB,
        bitmapFormat:[.alphaFirst],bytesPerRow:2560,bitsPerPixel:32)!
    scroll.cacheDisplay(in:rect,to:rep)
    // NSBitmapImageRep exposes A,R,G,B component bytes. RFB Sharp
    // negotiates B,G,R,X. Send a known byte order on both Mac platforms.
    let bytes = rep.bitmapData!
    for pos in stride(from: 0, to: 640*400*4, by: 4) {
        guard bytes[pos] == 255 else { exit(6) }
        let red = bytes[pos+1]
        bytes[pos] = bytes[pos+3]
        bytes[pos+1] = bytes[pos+2]
        bytes[pos+2] = red
        bytes[pos+3] = 255
    }
    FileHandle.standardOutput.write(Data(bytes:bytes,count:640*400*4))
}
