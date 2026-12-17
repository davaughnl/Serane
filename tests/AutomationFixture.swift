import AppKit

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let window = NSWindow(contentRect:NSRect(x:150,y:180,width:400,height:200),
                      styleMask:[.titled,.closable], backing:.buffered, defer:false)
window.title = "Pikachu automation fixture"
let field = NSTextField(frame:NSRect(x:50,y:135,width:250,height:26))
window.contentView!.addSubview(field)
class Target: NSObject {
    @objc func clicked(_ sender: NSButton) { sender.title = "Clicked " + field.stringValue }
}
let target = Target()
let button = NSButton(title:"Run test",target:target,action:#selector(Target.clicked(_:)))
button.frame = NSRect(x:110,y:70,width:160,height:44)
window.contentView!.addSubview(button)
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps:true)
app.run()
