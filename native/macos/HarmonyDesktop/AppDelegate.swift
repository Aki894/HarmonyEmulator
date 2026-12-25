import Cocoa

final class BorderlessKeyWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSToolbarDelegate, NSWindowDelegate {
    private var window: NSWindow!
    private var displayView: MetalDisplayView!
    private var rfb: RFBClient!
    private var agent: AgentClient!
    private var shmDisplay: ShmDisplayClient?
    private var qmpInput: QmpInputClient?

    private var statusLabel: NSTextField!
    private var modeButton: NSButton!
    private var cmdCtrlButton: NSButton!
    private var autoHideButton: NSButton!
    private var borderlessButton: NSButton!
    private var fillMenuItem: NSMenuItem!
    private var hideToolbarInFullscreen = true
    private var isBorderlessFullscreen = false
    private var savedWindowFrame: NSRect = .zero
    private var enterBorderlessAfterFullscreen = false

    private static let defaultRepoRoot: String = {
        let bundlePath = Bundle.main.bundleURL.standardizedFileURL.path
        let suffix = "/bin/HarmonyDesktop.app"
        if bundlePath.hasSuffix(suffix) {
            return String(bundlePath.dropLast(suffix.count))
        }
        return FileManager.default.currentDirectoryPath
    }()

    private var vncHost = "127.0.0.1"
    private var vncPort: UInt16 = 5921
    private var vncPassword = "hmos"
    private var agentSock = "\(AppDelegate.defaultRepoRoot)/instances/pc/agent.sock"
    private var shmFbPath = ""
    private var qmpSockPath = ""
    private var hdcTarget = ""
    private var hdcPath = "\(AppDelegate.defaultRepoRoot)/tools/hdc"
    private var didHideQemu = false

    private var displayConnected = false
    private var agentConnected = false
    private var currentFPS = 0

    func applicationDidFinishLaunching(_ notification: Notification) {
        parseArgs()
        setupClients()
        setupWindow()
        if let shm = shmDisplay {
            shm.start()
            qmpInput?.start()
        } else {
            rfb.start()
        }
        agent.start()
    }

    func applicationWillTerminate(_ notification: Notification) {
        displayView?.setCaptured(false)
        shmDisplay?.stop()
        qmpInput?.stop()
        rfb?.stop()
        agent?.stop()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    private func parseArgs() {
        let args = CommandLine.arguments
        var i = 1
        while i < args.count {
            let a = args[i]
            if a == "--host", i + 1 < args.count { vncHost = args[i + 1]; i += 1 }
            else if a == "--port", i + 1 < args.count, let p = UInt16(args[i + 1]) { vncPort = p; i += 1 }
            else if a == "--password", i + 1 < args.count { vncPassword = args[i + 1]; i += 1 }
            else if a == "--agent-sock", i + 1 < args.count { agentSock = args[i + 1]; i += 1 }
            else if a == "--shm-fb", i + 1 < args.count { shmFbPath = args[i + 1]; i += 1 }
            else if a == "--qmp-sock", i + 1 < args.count { qmpSockPath = args[i + 1]; i += 1 }
            else if a == "--hdc-target", i + 1 < args.count { hdcTarget = args[i + 1]; i += 1 }
            else if a == "--hdc-path", i + 1 < args.count { hdcPath = args[i + 1]; i += 1 }
            i += 1
        }
    }

    private func setupClients() {
        rfb = RFBClient(host: vncHost, port: vncPort, password: vncPassword)
        agent = AgentClient(socketPath: agentSock)

        rfb.onConnect = { [weak self] w, h in
            guard let self = self else { return }
            self.displayConnected = true
            self.displayView?.updateResolution(width: w, height: h)
            if w > 0 && h > 0 {
                self.window?.contentAspectRatio = NSSize(width: w, height: h)
            }
            self.updateStatus()
        }
        rfb.onDisconnect = { [weak self] msg in
            guard let self = self else { return }
            self.displayConnected = false
            self.statusLabel?.stringValue = msg
        }
        rfb.onFrameUpdate = { [weak self] ptr, w, h, dx, dy, dw, dh in
            self?.displayView?.uploadFramebuffer(ptr, width: w, height: h, dirtyX: dx, dirtyY: dy, dirtyW: dw, dirtyH: dh)
        }
        if !shmFbPath.isEmpty {
            let shm = ShmDisplayClient(path: shmFbPath)
            shm.onConnect = { [weak self] w, h in
                guard let self = self else { return }
                self.displayConnected = true
                self.displayView?.updateResolution(width: w, height: h)
                if w > 0 && h > 0 {
                    self.window?.contentAspectRatio = NSSize(width: w, height: h)
                }
                if !self.didHideQemu {
                    self.didHideQemu = true
                    for app in NSWorkspace.shared.runningApplications {
                        if let name = app.localizedName, name.lowercased().contains("qemu") {
                            app.hide()
                        }
                    }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { [weak self] in
                        self?.qmpInput?.wakeGuest()
                    }
                }
                self.updateStatus()
            }
            shm.onFrameUpdate = { [weak self] ptr, w, h, isRGBA in
                self?.displayView?.uploadFramebuffer(ptr, width: w, height: h, dirtyX: 0, dirtyY: 0, dirtyW: w, dirtyH: h, isRGBA: isRGBA)
            }
            shmDisplay = shm
            if !qmpSockPath.isEmpty {
                qmpInput = QmpInputClient(socketPath: qmpSockPath)
            }
        }
        agent.onStatusChange = { [weak self] ready in
            guard let self = self else { return }
            self.agentConnected = ready
            if ready && !(self.displayView?.isCaptured ?? false) {
                self.agent.sendCursorVisible(false)
            }
            self.updateStatus()
        }
        agent.onCursorStyleChange = { [weak self] style in
            self?.displayView?.applyGuestCursorStyle(style)
        }
        agent.onGuestLocked = { [weak self] in
            self?.qmpInput?.wakeGuest()
        }
    }

    private func setupWindow() {
        let rect = NSRect(x: 0, y: 0, width: 1280, height: 800)
        window = BorderlessKeyWindow(
            contentRect: rect,
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.title = "HarmonyOS PC"
        window.appearance = NSAppearance(named: .darkAqua)
        window.backgroundColor = NSColor(calibratedWhite: 0.08, alpha: 1.0)
        window.collectionBehavior = [.fullScreenPrimary]
        window.contentAspectRatio = NSSize(width: 16, height: 10)
        window.minSize = NSSize(width: 640, height: 400)
        window.delegate = self
        window.center()
        setupMenuBar()

        displayView = MetalDisplayView(frame: rect, rfb: rfb, agent: agent)
        displayView.qmpInput = qmpInput
        displayView.onModeChange = { [weak self] captured in
            self?.modeButton?.title = captured ? "独占鼠标 (⌃⌥)" : "无缝鼠标"
        }
        displayView.onFPSUpdate = { [weak self] fps in
            guard let self = self, self.currentFPS != fps else { return }
            self.currentFPS = fps
            self.updateStatus()
        }
        window.contentView = displayView

        let toolbar = NSToolbar(identifier: "HarmonyDesktopToolbar")
        toolbar.delegate = self
        toolbar.displayMode = .iconOnly
        toolbar.allowsUserCustomization = false
        window.toolbar = toolbar
        window.titleVisibility = .hidden

        window.makeKeyAndOrderFront(nil)
        window.makeFirstResponder(displayView)
        NSApp.activate(ignoringOtherApps: true)
        updateStatus()
    }

    private func updateStatus() {
        let fpsText = currentFPS > 0 ? " · \(currentFPS) FPS" : ""
        let prefix = (shmDisplay != nil) ? "⚡ M5 Metal" : "🟢 画面"
        let d = displayConnected ? "\(prefix) \(displayView.guestWidth)×\(displayView.guestHeight)\(fpsText)" : "🟡 画面重连中"
        let a = agentConnected ? "🟢 无缝鼠标(120Hz)" : "🟡 鼠标代理等待中"
        let status = "\(d)   \(a)"
        if statusLabel?.stringValue != status { statusLabel?.stringValue = status }
    }

    @objc private func toggleMode() {
        displayView.setCaptured(!displayView.isCaptured)
    }

    @objc private func toggleCmdCtrl() {
        displayView.cmdToCtrl.toggle()
        cmdCtrlButton.state = displayView.cmdToCtrl ? .on : .off
        cmdCtrlButton.title = displayView.cmdToCtrl ? "⌘→⌃ 开" : "⌘→⌃ 关"
    }

    @objc private func wakeGuest() {
        if hdcTarget.isEmpty {
            qmpInput?.wakeGuest()
            return
        }
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: self.hdcPath)
            p.arguments = ["-t", self.hdcTarget, "shell", "power-shell timeout -o 3600000; power-shell wakeup; uitest uiInput click 960 770"]
            try? p.run()
            p.waitUntilExit()
        }
    }

    @objc private func pushClipboardToGuest() {
        guard !hdcTarget.isEmpty, let text = NSPasteboard.general.string(forType: .string), !text.isEmpty else { return }
        let hdc = hdcPath
        let target = hdcTarget
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: hdc)
            p.arguments = ["-t", target, "shell", "if [ -x /system/bin/hmos-clip ]; then /system/bin/hmos-clip set; else /data/local/tmp/hmos-clip set; fi"]
            let pipe = Pipe()
            p.standardInput = pipe
            try? p.run()
            if let data = text.data(using: .utf8) {
                pipe.fileHandleForWriting.write(data)
            }
            try? pipe.fileHandleForWriting.close()
            p.waitUntilExit()
        }
    }

    @objc private func pullClipboardFromGuest() {
        guard !hdcTarget.isEmpty else { return }
        let hdc = hdcPath
        let target = hdcTarget
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: hdc)
            p.arguments = ["-t", target, "shell", "if [ -x /system/bin/hmos-clip ]; then /system/bin/hmos-clip get; else /data/local/tmp/hmos-clip get; fi"]
            let pipe = Pipe()
            p.standardOutput = pipe
            try? p.run()
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            p.waitUntilExit()
            if p.terminationStatus == 0, let text = String(data: data, encoding: .utf8), !text.isEmpty {
                DispatchQueue.main.async {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(text, forType: .string)
                }
            }
        }
    }

    @objc private func toggleFullscreen() {
        if isBorderlessFullscreen {
            toggleBorderlessFullscreen()
        }
        window.toggleFullScreen(nil)
    }

    @objc private func toggleBorderlessFullscreen() {
        if !isBorderlessFullscreen {
            if window.styleMask.contains(.fullScreen) {
                guard !enterBorderlessAfterFullscreen else { return }
                enterBorderlessAfterFullscreen = true
                window.toggleFullScreen(nil)
                return
            }
            savedWindowFrame = window.frame
            guard let screen = window.screen ?? NSScreen.main else { return }
            isBorderlessFullscreen = true
            borderlessButton?.state = .on
            borderlessButton?.title = "退出无边框 (⌘⇧F)"
            window.toolbar?.isVisible = false
            window.styleMask = [.borderless]
            window.contentAspectRatio = NSSize(width: 0, height: 0)
            NSApp.presentationOptions = [.autoHideDock, .autoHideMenuBar]
            window.level = .normal
            window.setFrame(screen.frame, display: true)
            displayView.fillBounds = true
            fillMenuItem?.state = .on
            window.makeKeyAndOrderFront(nil)
            window.makeFirstResponder(displayView)
        } else {
            isBorderlessFullscreen = false
            borderlessButton?.state = .off
            borderlessButton?.title = "无边框全屏"
            NSApp.presentationOptions = []
            displayView.fillBounds = false
            fillMenuItem?.state = .off
            window.styleMask = [.titled, .closable, .miniaturizable, .resizable]
            window.toolbar?.isVisible = true
            window.titleVisibility = .hidden
            let w = displayView.guestWidth
            let h = displayView.guestHeight
            if w > 0 && h > 0 {
                window.contentAspectRatio = NSSize(width: w, height: h)
            }
            if savedWindowFrame != .zero {
                window.setFrame(savedWindowFrame, display: true)
            }
            window.makeKeyAndOrderFront(nil)
            window.makeFirstResponder(displayView)
        }
    }

    @objc private func toggleFillBounds() {
        displayView.fillBounds.toggle()
        fillMenuItem?.state = displayView.fillBounds ? .on : .off
    }

    @objc private func toggleAutoHideToolbar() {
        hideToolbarInFullscreen.toggle()
        autoHideButton?.state = hideToolbarInFullscreen ? .on : .off
        autoHideButton?.title = hideToolbarInFullscreen ? "全屏隐栏 开" : "全屏隐栏 关"
        if window.styleMask.contains(.fullScreen) {
            window.toolbar?.isVisible = !hideToolbarInFullscreen
        }
    }

    @objc private func toggleToolbarVisibility() {
        window.toolbar?.isVisible.toggle()
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        if window.occlusionState.contains(.visible) {
            displayView?.refreshDisplay()
        }
    }

    func windowDidDeminiaturize(_ notification: Notification) {
        displayView?.refreshDisplay()
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        if hideToolbarInFullscreen {
            window.toolbar?.isVisible = false
        }
    }

    func windowWillExitFullScreen(_ notification: Notification) {
        window.toolbar?.isVisible = true
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        if enterBorderlessAfterFullscreen {
            enterBorderlessAfterFullscreen = false
            toggleBorderlessFullscreen()
        }
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        enterBorderlessAfterFullscreen = false
    }

    private func setupMenuBar() {
        let mainMenu = NSMenu()
        let appItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "退出 HarmonyOS PC", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appItem.submenu = appMenu
        mainMenu.addItem(appItem)

        let viewItem = NSMenuItem()
        let viewMenu = NSMenu(title: "显示")
        let toggleTB = NSMenuItem(title: "显示/隐藏工具栏", action: #selector(toggleToolbarVisibility), keyEquivalent: "t")
        toggleTB.keyEquivalentModifierMask = [.command, .option]
        toggleTB.target = self
        viewMenu.addItem(toggleTB)

        let autoHideItem = NSMenuItem(title: "全屏时自动隐藏工具栏", action: #selector(toggleAutoHideToolbar), keyEquivalent: "")
        autoHideItem.target = self
        viewMenu.addItem(autoHideItem)

        let fsItem = NSMenuItem(title: "进入/退出全屏", action: #selector(toggleFullscreen), keyEquivalent: "f")
        fsItem.keyEquivalentModifierMask = [.command, .control]
        fsItem.target = self
        viewMenu.addItem(fsItem)

        let borderlessItem = NSMenuItem(title: "无边框铺满全屏（含菜单栏）", action: #selector(toggleBorderlessFullscreen), keyEquivalent: "f")
        borderlessItem.keyEquivalentModifierMask = [.command, .shift]
        borderlessItem.target = self
        viewMenu.addItem(borderlessItem)

        let fillItem = NSMenuItem(title: "画面铺满窗口（无黑边）", action: #selector(toggleFillBounds), keyEquivalent: "")
        fillItem.target = self
        fillMenuItem = fillItem
        viewMenu.addItem(fillItem)

        viewItem.submenu = viewMenu
        mainMenu.addItem(viewItem)
        NSApp.mainMenu = mainMenu
    }

    // MARK: - NSToolbarDelegate

    private let tbStatus = NSToolbarItem.Identifier("status")
    private let tbMode = NSToolbarItem.Identifier("mode")
    private let tbCmdCtrl = NSToolbarItem.Identifier("cmdctrl")
    private let tbWake = NSToolbarItem.Identifier("wake")
    private let tbPushClip = NSToolbarItem.Identifier("pushclip")
    private let tbPullClip = NSToolbarItem.Identifier("pullclip")
    private let tbAutoHide = NSToolbarItem.Identifier("autohide")
    private let tbBorderless = NSToolbarItem.Identifier("borderless")
    private let tbFull = NSToolbarItem.Identifier("full")

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [tbStatus, .flexibleSpace, tbMode, tbCmdCtrl, tbAutoHide, tbWake, tbPushClip, tbPullClip, tbBorderless, tbFull]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [tbStatus, .flexibleSpace, tbMode, tbCmdCtrl, tbAutoHide, tbWake, tbPushClip, tbPullClip, tbBorderless, tbFull]
    }

    func toolbar(_ toolbar: NSToolbar, itemForItemIdentifier id: NSToolbarItem.Identifier, willBeInsertedIntoToolbar flag: Bool) -> NSToolbarItem? {
        let item = NSToolbarItem(itemIdentifier: id)
        switch id {
        case tbStatus:
            let lbl = NSTextField(labelWithString: "连接中...")
            lbl.font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
            lbl.textColor = .secondaryLabelColor
            statusLabel = lbl
            item.view = lbl
        case tbMode:
            let btn = NSButton(title: "无缝鼠标", target: self, action: #selector(toggleMode))
            btn.bezelStyle = .rounded
            btn.toolTip = "快捷键 Ctrl+Option 切换无缝/独占鼠标"
            modeButton = btn
            item.view = btn
        case tbCmdCtrl:
            let btn = NSButton(title: "⌘→⌃ 开", target: self, action: #selector(toggleCmdCtrl))
            btn.bezelStyle = .rounded
            btn.setButtonType(.pushOnPushOff)
            btn.state = .on
            cmdCtrlButton = btn
            item.view = btn
        case tbWake:
            let btn = NSButton(title: "唤醒/解锁", target: self, action: #selector(wakeGuest))
            btn.bezelStyle = .rounded
            item.view = btn
        case tbPushClip:
            let btn = NSButton(title: "⌘→鸿蒙", target: self, action: #selector(pushClipboardToGuest))
            btn.bezelStyle = .rounded
            btn.toolTip = "将 Mac 剪贴板文本（含中文）推送到鸿蒙剪贴板"
            item.view = btn
        case tbPullClip:
            let btn = NSButton(title: "鸿蒙→⌘", target: self, action: #selector(pullClipboardFromGuest))
            btn.bezelStyle = .rounded
            btn.toolTip = "从鸿蒙剪贴板拉取文本（含中文）到 Mac"
            item.view = btn
        case tbAutoHide:
            let btn = NSButton(title: "全屏隐栏 开", target: self, action: #selector(toggleAutoHideToolbar))
            btn.bezelStyle = .rounded
            btn.setButtonType(.pushOnPushOff)
            btn.state = .on
            btn.toolTip = "全屏时自动隐藏顶部工具栏（⌘⌥T 可随时切换显示）"
            autoHideButton = btn
            item.view = btn
        case tbBorderless:
            let btn = NSButton(title: "无边框全屏", target: self, action: #selector(toggleBorderlessFullscreen))
            btn.bezelStyle = .rounded
            btn.setButtonType(.pushOnPushOff)
            btn.toolTip = "铺满整个屏幕（含顶部菜单栏区域，快捷键 ⌘⇧F）"
            borderlessButton = btn
            item.view = btn
        case tbFull:
            let btn = NSButton(title: "全屏", target: self, action: #selector(toggleFullscreen))
            btn.bezelStyle = .rounded
            item.view = btn
        default:
            return nil
        }
        return item
    }
}
