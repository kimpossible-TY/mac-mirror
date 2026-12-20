// Use real application windows on this Mac. Never capture the unfiltered display.
import AppKit
import ScreenCaptureKit
import Carbon

func require(_ ok: Bool,_ reason: String) {
    if !ok { fputs(reason+"\n",stderr); exit(2) }
}
func pump(_ interval:Double) {
    RunLoop.current.run(until:Date(timeIntervalSinceNow:interval))
}
func onscreen() -> [[String:Any]] {
    CGWindowListCopyWindowInfo([.optionOnScreenOnly,.excludeDesktopElements],kCGNullWindowID) as? [[String:Any]] ?? []
}
func matches(_ w:[String:Any], _ i:Int) -> Bool {
    let title=w["kCGWindowName"] as? String ?? ""
    return i == 0 ? title.hasPrefix("My First Contribution to the Git Project") : title == "git.adoc"
}
let chrome=Int32(CommandLine.arguments[1])!
let checkBrowser=CommandLine.arguments.dropFirst(2).first=="--browser-ready"
let excluded=Set(CommandLine.arguments.dropFirst(2).compactMap{Int32($0)})
var apps=[NSRunningApplication]()
var ids=[UInt32]()
require(CGPreflightScreenCaptureAccess() && AXIsProcessTrusted(), "Missing capture or Accessibility permission")
for i in 0...1 {
    var sawWindow = false, sawTitle = false
    for attempt in 0..<(checkBrowser ? 500 : 250) {
        pump(0.1)
        let visible=onscreen()
        if i == 0 {
            let owned=visible.filter { $0["kCGWindowOwnerPID"] as? Int32 == chrome &&
                                       $0["kCGWindowLayer"] as? Int == 0 }
            sawWindow = sawWindow || !owned.isEmpty
            sawTitle = sawTitle || owned.contains { !($0["kCGWindowName"] as? String ?? "").isEmpty }
            if attempt % 30 == 29, owned.isEmpty,
               let instance=NSRunningApplication(processIdentifier:chrome),
               instance.bundleIdentifier=="com.google.Chrome", !IsSecureEventInputEnabled() {
                instance.activate(options:[])
            }
        }
        if let w=visible.first(where:{ win in
            guard let pid=win["kCGWindowOwnerPID"] as? Int32 else {return false}
            return (i==0 ? pid==chrome : !excluded.contains(pid)) &&
                win["kCGWindowLayer"] as? Int == 0 && matches(win,i)
        }), let pid=w["kCGWindowOwnerPID"] as? Int32,let a=NSRunningApplication(processIdentifier:pid),
            a.bundleIdentifier == (i==0 ? "com.google.Chrome":"com.apple.TextEdit") {
            apps.append(a)
            ids.append(w["kCGWindowNumber"] as! UInt32)
            break
        }
    }
    if i == 0 && apps.isEmpty {
        let alive=NSRunningApplication(processIdentifier:chrome)?.bundleIdentifier=="com.google.Chrome"
        fputs("Chrome fixture running=\(alive) window=\(sawWindow) titled=\(sawTitle)\n",stderr)
    }
    require(apps.count==i+1,"missing approved window \(i)")
    if checkBrowser {exit(0)}
}
func front(_ i:Int) -> CGRect? {
    guard !IsSecureEventInputEnabled(),apps[i].isActive,
        let w=onscreen().first(where:{ $0["kCGWindowNumber"] as? UInt32 == ids[i] }),
        matches(w,i), w["kCGWindowOwnerPID"] as? Int32 == apps[i].processIdentifier,
        let rect=CGRect(dictionaryRepresentation:w["kCGWindowBounds"] as! CFDictionary) else {return nil}
    return rect
}
func focus(_ i:Int) {
    apps[i].activate(options:[])
    for _ in 0..<100 {
        pump(0.01)
        if front(i) != nil {return}
    }
    require(false,"activation failed")
}
func line(_ s:String) {FileHandle.standardOutput.write(Data((s+"\n").utf8))}
for i in [1,0] {
    focus(i)
    let ax=AXUIElementCreateApplication(apps[i].processIdentifier)
    var ref:CFTypeRef?
    require(AXUIElementCopyAttributeValue(ax,kAXFocusedWindowAttribute as CFString,&ref) == .success,"AX")
    let w=ref as! AXUIElement
    var size=CGSize(width:860,height:640)
    var pos=CGPoint(x:60,y:65)
    AXUIElementSetAttributeValue(w,kAXSizeAttribute as CFString,AXValueCreate(.cgSize,&size)!)
    AXUIElementSetAttributeValue(w,kAXPositionAttribute as CFString,AXValueCreate(.cgPoint,&pos)!)
    pump(0.2)
    AXUIElementSetAttributeValue(w,kAXSizeAttribute as CFString,AXValueCreate(.cgSize,&size)!)
}
pump(0.6)
var windows=[SCWindow]()
SCShareableContent.getExcludingDesktopWindows(true,onScreenWindowsOnly:true) { content,_ in
    guard let list=content?.windows else {exit(4)}
    windows=ids.compactMap{id in list.first{$0.windowID==id}}
}
for _ in 0..<100 where windows.count != 2 {pump(0.04)}
require(windows.count==2,"capture access")
func pixels(_ i:Int) {
    // Stage Manager can still report a thumbnail after AX confirms activation.
    // Wait for a full window and three consistent samples before using its pixels.
    var stable=0
    var last:CGRect?
    for _ in 0..<120 {
        pump(0.016)
        let box=front(i)
        stable = box==last && (box?.width ?? 0)>=380 && (box?.height ?? 0)>=320 ? stable+1 : 0
        last=box
        if stable>=3 {break}
    }
    guard stable>=3,let r=last else {require(false,"unsafe window bounds");return}
    var selected:SCWindow?
    SCShareableContent.getExcludingDesktopWindows(true,onScreenWindowsOnly:true) { content,_ in
        selected=content?.windows.first{$0.windowID==ids[i]}
    }
    for _ in 0..<200 where selected == nil {pump(0.01)}
    guard let selected else {exit(6)}
    let filter=SCContentFilter(desktopIndependentWindow:selected)
    let cfg=SCStreamConfiguration()
    cfg.showsCursor=false
    cfg.ignoreShadowsSingleWindow=true
    cfg.width=Int(r.width)*2; cfg.height=Int(r.height)*2
    var result:CGImage?
    SCScreenshotManager.captureImage(contentFilter:filter,configuration:cfg) { img,err in if let e=err {fputs("\(e)\n",stderr)}; result=img }
    for _ in 0..<500 where result == nil {pump(0.005)}
    require(result != nil && front(i)==r,"capture failed or changed focus")
    var data=Data(count:640*400*4)
    data.withUnsafeMutableBytes { ptr in
        let c=CGContext(data:ptr.baseAddress,width:640,height:400,bitsPerComponent:8,bytesPerRow:2560,
            space:CGColorSpaceCreateDeviceRGB(),bitmapInfo:CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)!
        c.draw(result!.cropping(to:CGRect(x:80,y:220,width:640,height:400))!,in:CGRect(x:0,y:0,width:640,height:400))
    }
    FileHandle.standardOutput.write(data)
}
line("ready")
while let cmd=readLine() {
    let parts=cmd.split(separator:" ")
    let i=Int(parts[1])!
    if parts[0]=="focus" {
        focus(i)
        line(String(apps[i].processIdentifier))
    } else if parts[0]=="capture" {
        pixels(i)
    } else if parts[0]=="wheel" {
        guard let r=front(i) else {exit(5)}
        let event=CGEvent(scrollWheelEvent2Source:nil,units:.pixel,wheelCount:1,wheel1:Int32(parts[2])!,wheel2:0,wheel3:0)!
        event.location=CGPoint(x:r.minX+200,y:r.minY+210)
        let hit=onscreen().first { win in
            guard let coords=win["kCGWindowBounds"], (win["kCGWindowLayer"] as? Int)==0,
                  let box=CGRect(dictionaryRepresentation:coords as! CFDictionary) else {return false}
            return box.contains(event.location)
        }
        require(hit?["kCGWindowNumber"] as? UInt32 == ids[i],"input target changed")
        event.post(tap:.cghidEventTap)
        pump(0.01)
        pixels(i)
    }
}
