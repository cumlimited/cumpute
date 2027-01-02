// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
#if !CHECK_CLI
import AppKit
import SwiftUI

extension Notification.Name {
    static let cumputeNewMachine = Notification.Name("CumputeNewMachine")
    static let cumputeInstallGuestTools = Notification.Name("CumputeInstallGuestTools")
}

#endif

func printMachineList() -> Never {
    let store = MachineStore()
    let entries = store.discoverMachines().map { m in
        let running = store.isRunningOnDisk(folder: m.folder)
        let uptime = running ? store.startedAt(folder: m.folder).map { uptimeString(since: $0) } : nil
        return MachineListEntry(id: m.id, name: m.name, os: m.os,
                         state: running ? "running" : m.settings.suspended == true ? "suspended" : "stopped", uptime: uptime,
                         path: m.folder.path,
                         cores: m.settings.cores, memory: m.settings.memory, lowMemory: m.settings.lowMemory,
                         sound: m.settings.sound, microphone: m.settings.microphone, network: m.settings.network,
                         networkMode: m.settings.networkMode.rawValue, portForwards: m.settings.portForwards, fwd: m.settings.fwdString,
                         cd: m.settings.cd, cd2: m.settings.cd2, cd3: m.settings.cd3, cd4: m.settings.cd4,
                         disk2: m.settings.disk2, disk3: m.settings.disk3,
                         display: m.settings.display,
                         hz: m.settings.hz, retina: m.settings.retina, integerScale: m.settings.integerScale, diskLight: m.settings.diskLight,
                         fullscreen: m.settings.fullscreen, fullscreenScreen: m.settings.fullscreenScreen,
                         share: m.settings.shares.isEmpty ? nil : m.settings.shares.joined(separator: ":"),
                         keys: m.settings.keys, release: m.settings.release,
                         cpuLimit: m.settings.cpuLimit, onlyOnBattery: m.settings.onlyOnBattery,
                         startAtLogin: m.settings.startAtLogin, suspendOnQuit: m.settings.suspendOnQuit,
                         shareClipboard: m.settings.shareClipboard, shareDrop: m.settings.shareDrop, usb: m.settings.usb, autoCapture: m.settings.autoCapture,
                         shares: m.settings.shares,
                         deletable: m.isAppSupport)
    }
    let enc = JSONEncoder()
    enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
    if let data = try? enc.encode(entries), let text = String(data: data, encoding: .utf8) {
        print(text)
    } else {
        print("[]")
    }
    exit(0)
}

#if !CHECK_CLI
extension NSWindow {
    /// No title bar of its own: the liquid runs up to the top edge. The empty toolbar only gives the three buttons their room.
    func styleForLeak() {
        titlebarAppearsTransparent = true
        titleVisibility = .hidden
        titlebarSeparatorStyle = .none
        toolbar = NSToolbar(identifier: "main")
        toolbarStyle = .unified
        isMovableByWindowBackground = true
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate, NSMenuItemValidation {
    let manager = MachineManager()
    var window: NSWindow?
    private var machineMenu: NSMenu?
    private var guestToolsMenuItem: NSMenuItem?
    private var startMenuItem: NSMenuItem?
    private var restartMenuItem: NSMenuItem?
    private var suspendMenuItem: NSMenuItem?
    private var shutDownMenuItem: NSMenuItem?
    private var turnOffMenuItem: NSMenuItem?
    private var terminating = false
#if canImport(Sparkle)
    private var updater: Updater?
#endif
    private var launchedAtLogin: Bool {
        guard let event = NSAppleEventManager.shared().currentAppleEvent else { return false }
        return event.paramDescriptor(forKeyword: keyAELaunchedAsLogInItem) != nil
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        VMBackup.cleanupStale(in: Paths.machinesDir)
        // Screenshot testing only: CUM_PUTE_UI_APPEARANCE=dark|light pins the appearance at launch.
        if let appearanceName = ProcessInfo.processInfo.environment["CUM_PUTE_UI_APPEARANCE"]?.lowercased() {
            if appearanceName == "dark" { NSApp.appearance = NSAppearance(named: .darkAqua) }
            if appearanceName == "light" { NSApp.appearance = NSAppearance(named: .aqua) }
        }
        if let dir = ProcessInfo.processInfo.environment["CUMPUTE_SNAPSHOT"], !dir.isEmpty {
            renderSnapshots(to: URL(fileURLWithPath: dir)) // never opens a window, needs no screen-recording permission
            return
        }
        if !launchedAtLogin, OldName.leave(machinesRunning: !manager.runningIDs.isEmpty) { // at login its machines come first
#if UPDATE_TEST
            updateTestLog("renamed")
#endif
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { exit(0) } // nothing is open; the updater sees a finished start
            return
        }
#if canImport(Sparkle)
        updater = Updater(manager: manager)
#endif
#if UPDATE_TEST
        updateTestLog("started \(Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") ?? "?")")
#else
        buildMenu()
        let host = NSHostingController(rootView: ContentView(manager: manager))
        let w = NSWindow(contentViewController: host)
        w.title = "Essplode" // the selected machine's name replaces it once the split view appears
        w.styleMask = [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView]
        w.styleForLeak()
        w.setContentSize(NSSize(width: 1100, height: 680))
        w.minSize = NSSize(width: 760, height: 540)
        w.center()
        w.isReleasedWhenClosed = false
        w.makeKeyAndOrderFront(nil)
        window = w
        NSApp.activate(ignoringOtherApps: true)
        try? manager.syncLoginItem()
        if launchedAtLogin { manager.startAtLoginMachines() }
#endif
    }

    /// CUMPUTE_SNAPSHOT=dir: draws the main view and every settings pane, light and dark, into PNGs in dir, then quits.
    /// The views render into a window that is never shown (cacheDisplay draws our own views), so nothing touches the screen.
    private func renderSnapshots(to dir: URL) {
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let only = ProcessInfo.processInfo.environment["CUMPUTE_SNAPSHOT_ONLY"] ?? "" // the start of the names to draw
        // The main window is drawn as a whole titled window (title bar, toolbar, sidebar and inspector), still never shown.
        func renderWindow<V: View>(_ view: V, _ size: NSSize, _ name: String, dark: Bool, then: ((@escaping (String) -> Void) -> Void)? = nil) {
            guard only.isEmpty || name.hasPrefix(only) else { return }
            let appearance = NSAppearance(named: dark ? .darkAqua : .aqua)
            NSApp.appearance = appearance
            let w = NSWindow(contentRect: NSRect(origin: .zero, size: size),
                             styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView], backing: .buffered, defer: false)
            w.appearance = appearance
            w.styleForLeak()
            w.contentViewController = NSHostingController(rootView: view)
            w.setContentSize(size)
            for _ in 0..<30 {
                w.contentView?.layoutSubtreeIfNeeded()
                RunLoop.current.run(until: Date().addingTimeInterval(0.05))
            }
            func write(_ name: String) {
                RunLoop.current.run(until: Date().addingTimeInterval(0.03))
                guard let frameView = w.contentView?.superview,
                      let rep = frameView.bitmapImageRepForCachingDisplay(in: frameView.bounds) else { return }
                frameView.cacheDisplay(in: frameView.bounds, to: rep)
                try? rep.representation(using: .png, properties: [:])?.write(to: dir.appendingPathComponent(name + ".png"))
            }
            write(name)
            then?(write)
            w.contentViewController = nil
        }
        for dark in [false, true] {
            let suffix = dark ? "-dark" : ""
            renderWindow(ContentView(manager: manager), NSSize(width: 1100, height: 680), "main" + suffix, dark: dark)
            renderWindow(ContentView(manager: manager), NSSize(width: 760, height: 540), "main-small" + suffix, dark: dark)
            // The list scrolled a little and all the way: the liquid has to stay with the selected machine.
            let list = LeakEngine()
            list.manual = true
            renderWindow(ContentView(manager: manager, engine: list), NSSize(width: 760, height: 540), "main-scroll" + suffix, dark: dark) { write in
                func find(_ v: NSView) -> NSScrollView? { (v as? NSScrollView) ?? v.subviews.lazy.compactMap(find).first }
                guard let s = NSApp.windows.compactMap({ $0.contentView.flatMap(find) }).last else { return }
                list.settle()
                for y in [20, 60, 400] as [CGFloat] {
                    s.contentView.scroll(to: NSPoint(x: 0, y: min(y, max(0, (s.documentView?.frame.height ?? 0) - s.contentView.bounds.height))))
                    write("main-scroll\(suffix)-\(Int(y))")
                }
            }
            // The More menu of the selected machine, and of one whose system is being installed.
            for (i, m) in manager.machines.prefix(3).enumerated() {
                let engine = LeakEngine(), name = "more-\(i)" + suffix
                engine.manual = true
                for small in [false, true] {
                    renderWindow(ContentView(manager: manager, engine: engine, selected: m.id, more: true), small ? NSSize(width: 760, height: 540) : NSSize(width: 1100, height: 680), name + (small ? "-small" : ""), dark: dark) { write in
                        engine.settle(); write(name + (small ? "-small" : ""))
                    }
                }
            }
            // The liquid on its way: 18 pictures a quarter of a second apart, for a start and for a stop.
            for start in [true, false] {
                let engine = LeakEngine(), name = "main-" + (start ? "start" : "stop") + suffix
                engine.manual = true
                renderWindow(ContentView(manager: manager, engine: engine), NSSize(width: 1100, height: 680), name, dark: dark) { write in
                    engine.pretend(running: !start)
                    engine.settle()
                    engine.pretend(running: start)
                    for i in 1...18 {
                        for _ in 0..<15 { engine.step(1.0 / 60) }
                        write("\(name)-\(i)")
                    }
                }
            }
            // The pane as it breaks and comes together again, in small steps.
            let hit = LeakEngine()
            hit.manual = true
            renderWindow(ContentView(manager: manager, engine: hit), NSSize(width: 1100, height: 680), "break" + suffix, dark: dark) { write in
                hit.pretend(running: false); hit.settle(); hit.pretend(running: true)
                for i in 1...140 { hit.step(1.0 / 60); write("break\(suffix)-\(i)") }
                hit.pretend(running: false)
                for i in 141...280 { hit.step(1.0 / 60); write("break\(suffix)-\(i)") }
            }
            // A system is installed: the pane breaks and another one rises, and slides away at the end.
            let install = LeakEngine()
            install.manual = true
            renderWindow(ContentView(manager: manager, engine: install), NSSize(width: 1100, height: 680), "install" + suffix, dark: dark) { write in
                install.pretend(running: false); install.settle()
                for (i, level) in [0.05, 0.4, 0.9, nil].enumerated() {
                    install.pretend(running: true, level: level)
                    for part in 1...3 { for _ in 0..<(part == 1 ? 12 : 40) { install.step(1.0 / 60) }; write("install\(suffix)-\(i)\(part)") }
                }
            }
            // The panels, open, and one on its way.
            func panel(_ p: LeakPanel, _ name: String, os: String? = nil, pane: SettingsPane = .general, small: Bool = false, steps: Bool = false) {
                let engine = LeakEngine()
                engine.manual = true
                renderWindow(ContentView(manager: manager, engine: engine, panel: p, newOS: os, settingsPane: pane),
                             small ? NSSize(width: 760, height: 540) : NSSize(width: 1100, height: 680), "panel-" + name + suffix, dark: dark) { write in
                    if steps {
                        engine.pretend(panel: nil); engine.settle(); engine.pretend(panel: p == .new ? .new : .machine)
                        for i in 1...12 { for _ in 0..<3 { engine.step(1.0 / 60) }; write("panel-\(name)\(suffix)-\(i)") }
                    }
                    engine.settle()
                    write("panel-" + name + suffix)
                }
            }
            for (name, os) in [("new", nil), ("new-ubuntu", "Ubuntu"), ("new-win7", "Windows 7"), ("new-vista", "Windows Vista"), ("new-xp", "Windows XP x64"), ("new-haiku", "Haiku")] as [(String, String?)] {
                panel(.new, name, os: os, steps: os == nil)
            }
            panel(.new, "small-new", os: "Ubuntu", small: true)
            for m in manager.machines.prefix(5) { panel(.tools(m.id, inserted: manager.isRunning(m)), "tools-" + m.name.lowercased().replacingOccurrences(of: " ", with: "")) }
            // A stopped machine shows the panes as editable; a running one, if any, shows what can change meanwhile.
            if let machine = manager.machines.first(where: { !manager.isRunning($0) }) ?? manager.machines.first {
                for pane in SettingsPane.allCases { panel(.settings(machine.id), "settings-" + pane.rawValue, pane: pane) }
                panel(.settings(machine.id), "small-settings", small: true)
                panel(.snapshots(machine.id), "snapshots")
                panel(.details(machine.id), "details")
                panel(.details(machine.id), "small-details", small: true)
            }
            if let live = manager.machines.first(where: { manager.isRunning($0) }) {
                panel(.settings(live.id), "settings-running", pane: .sharing, steps: true)
                panel(.snapshots(live.id), "snapshots-running")
            }
        }
        NSApp.terminate(nil)
    }

    /// Opened again, from Spotlight, the Dock or Finder: the machines' windows come forward too, with this app's on top.
    /// Closed, the main window stays away while machines run, so it has to be put back here.
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows: Bool) -> Bool {
        manager.raiseMachines()
        if let window, !window.isVisible { showWindow(nil) } // closed or minimized
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
            guard NSApp.isActive, NSApp.modalWindow == nil else { return }
            (NSApp.keyWindow ?? NSApp.windows.first { $0.isVisible && $0.canBecomeMain })?.makeKeyAndOrderFront(nil)
        }
        return window == nil
    }

    @objc func showWindow(_ sender: Any?) {
        guard let window, NSApp.modalWindow == nil else { return }
        if window.isMiniaturized { window.deminiaturize(nil) }
        var top = window
        while let sheet = top.attachedSheet { top = sheet }
        window.orderFront(nil)
        top.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    // Each running machine is its own process with its own window: closing or quitting Essplode leaves them running,
    // unless the machine is set to suspend on quit (save its VM state first).
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { manager.runningIDs.isEmpty }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if ClassicLook.changing { return .terminateNow }
        manager.cancelBackups()
        if terminating { return .terminateLater }
        let targets = manager.runningMachinesToSuspendOnQuit()
        guard !targets.isEmpty else { return .terminateNow }
        terminating = true
        let alert = NSAlert()
        alert.messageText = "Suspending machines before quitting…"
        alert.informativeText = targets.map(\.name).joined(separator: ", ") +
            "\n\nQuit Now stops waiting. Machines that are still saving will continue in the background."
        alert.addButton(withTitle: "Quit Now")
        guard let window else { return .terminateNow }
        // A cancelled backup's progress sheet closes while we wait for suspend;
        // attach this alert to the window instead, where it queues behind that
        // sheet and stays on screen with its Quit Now button.
        let parent = backupSheetParent(window)
        parent.makeKeyAndOrderFront(nil)
        var replied = false
        func replyQuit() {
            guard !replied else { return }
            replied = true
            sender.reply(toApplicationShouldTerminate: true)
        }
        alert.beginSheetModal(for: parent) { _ in replyQuit() }
        manager.suspendForQuit(targets) {
            DispatchQueue.main.async {
                if parent.sheets.contains(alert.window) { parent.endSheet(alert.window) }
                replyQuit() // also covers a sheet still queued when the suspend finished
            }
        }
        return .terminateLater
    }

    @objc private func importBackup(_ sender: Any?) {
        guard !manager.backupBusy, !terminating else { return }
        // Import works with the main window closed; open it first so the
        // progress sheet and its Cancel button have a window to attach to.
        if let window, !window.isVisible || window.isMiniaturized { showWindow(nil) }
        let panel = NSOpenPanel()
        panel.title = "Import VM"
        panel.message = "Choose a portable Essplode backup. A new, stopped machine will be created."
        panel.canChooseDirectories = false
        panel.canChooseFiles = true
        panel.allowsMultipleSelection = false
        guard panel.runModal() == .OK, let archive = panel.url else { return }
        let job = VMBackup.Job("Import")
        func showResult(_ result: Result<Machine, Error>) {
            switch result {
            case .failure(let error):
                if !isBackupCancelled(error) { showErrorAlert(error) }
            case .success(let machine):
                let alert = NSAlert()
                alert.messageText = "VM imported"
                alert.informativeText = machine.name + " is ready in your machine library. No existing machine was replaced."
                alert.addButton(withTitle: "OK")
                alert.runModal()
            }
        }
        runBackupProgress(title: "Importing VM…",
                          message: "Checking the backup and restoring its disks. Large backups can take a while.",
                          job: job, parent: window.map(backupSheetParent),
                          start: { done in self.manager.importBackup(from: archive, job: job, completion: done) },
                          completion: showResult)
    }

    @objc private func newMachine(_ sender: Any?) {
        NotificationCenter.default.post(name: .cumputeNewMachine, object: nil)
    }

    @objc private func installGuestTools(_ sender: Any?) {
        NotificationCenter.default.post(name: .cumputeInstallGuestTools, object: nil)
    }

    @objc private func showLibrary(_ sender: Any?) {
        try? FileManager.default.createDirectory(at: Paths.machinesDir, withIntermediateDirectories: true)
        NSWorkspace.shared.open(Paths.machinesDir)
    }

    /// Opens an email in the user's own mail program, for them to complete and send.
    @objc private func reportProblem(_ sender: Any?) {
        guard let url = Host.reportURL else { return }
        if !NSWorkspace.shared.open(url) {
            showErrorAlert(EssplodeError.message("No mail program is set up on this Mac. Write to \(Host.supportAddress)."))
        }
    }

    @objc private func setGlassMotion(_ sender: NSMenuItem) {
        UserDefaults.standard.set(sender.representedObject as? String, forKey: GlassMotion.key)
    }

    @objc private func setDarkLook(_ sender: NSMenuItem) {
        UserDefaults.standard.set(sender.representedObject as? String, forKey: DarkLook.key)
    }

    /// With the Mac's Reduce Motion on, only Off is offered: the liquid stands still whatever was chosen.
    func validateMenuItem(_ item: NSMenuItem) -> Bool {
        if item.action == #selector(importBackup(_:)) { return !manager.backupBusy && !terminating } // one backup job at a time
        if item.action == #selector(setDarkLook(_:)) {
            item.state = item.representedObject as? String == (UserDefaults.standard.string(forKey: DarkLook.key) ?? DarkLook.liquid.rawValue) ? .on : .off
        }
        guard item.action == #selector(setGlassMotion(_:)) else { return true }
        item.state = item.representedObject as? String == GlassMotion.current.rawValue ? .on : .off
        return !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion || item.representedObject as? String == GlassMotion.off.rawValue
    }

    private func selectedMachineForMenu() -> Machine? {
        guard let id = manager.selectedMachineID else { return nil }
        return manager.machines.first(where: { $0.id == id })
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        guard menu === machineMenu else { return }
        guard let machine = selectedMachineForMenu() else {
            startMenuItem?.isEnabled = false
            restartMenuItem?.isEnabled = false
            suspendMenuItem?.isEnabled = false
            shutDownMenuItem?.isEnabled = false
            turnOffMenuItem?.isEnabled = false
            guestToolsMenuItem?.isEnabled = false
            return
        }
        let running = manager.isRunning(machine)
        let busy = manager.isBusy(machine), installing = manager.installs[machine.id] != nil // only Turn Off, which keeps its discs
        startMenuItem?.isEnabled = !running && !busy
        restartMenuItem?.isEnabled = running && !busy && !installing
        suspendMenuItem?.isEnabled = running && !busy && machine.canSuspend
        shutDownMenuItem?.isEnabled = running && !busy && !installing
        turnOffMenuItem?.isEnabled = running && !manager.busyMachineIDs.contains(machine.id) // also stops a stuck Restart
        guestToolsMenuItem?.isEnabled = !busy && (running || machine.settings.suspended != true)
    }

    @objc private func machineStart(_ sender: Any?) {
        guard let machine = selectedMachineForMenu() else { return }
        do { try manager.start(machine: machine) } catch { showErrorAlert(error) }
    }

    @objc private func machineRestart(_ sender: Any?) {
        guard let machine = selectedMachineForMenu() else { return }
        manager.restartMachine(machine) { error in
            if let error { showErrorAlert(error) }
        }
    }

    @objc private func machineSuspend(_ sender: Any?) {
        guard let machine = selectedMachineForMenu() else { return }
        do { try manager.suspend(machine: machine) } catch { showErrorAlert(error) }
    }

    @objc private func machineShutDown(_ sender: Any?) {
        guard let machine = selectedMachineForMenu() else { return }
        do { try manager.shutdown(machine: machine) } catch { showErrorAlert(error) }
    }

    @objc private func machineTurnOff(_ sender: Any?) {
        guard let machine = selectedMachineForMenu() else { return }
        do { try manager.turnOffMachine(machine) } catch { showErrorAlert(error) }
    }

    private func buildMenu() {
        let main = NSMenu()

        let appItem = NSMenuItem()
        main.addItem(appItem)
        let appMenu = NSMenu()
        let about = NSMenuItem(title: "About Essplode", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        about.target = NSApp
        appMenu.addItem(about)
#if canImport(Sparkle)
        if let item = updater?.menuItem() { appMenu.addItem(item) }
#endif
        appMenu.addItem(.separator())
        let hide = NSMenuItem(title: "Hide Essplode", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        hide.target = NSApp
        appMenu.addItem(hide)
        let quit = NSMenuItem(title: "Quit Essplode", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        quit.target = NSApp
        appMenu.addItem(quit)
        appItem.submenu = appMenu

        let fileItem = NSMenuItem()
        main.addItem(fileItem)
        let fileMenu = NSMenu(title: "File")
        let newItem = NSMenuItem(title: "New Machine…", action: #selector(newMachine(_:)), keyEquivalent: "n")
        newItem.target = self
        fileMenu.addItem(newItem)
        let importItem = NSMenuItem(title: "Import VM…", action: #selector(importBackup(_:)), keyEquivalent: "")
        importItem.target = self
        fileMenu.addItem(importItem)
        let library = NSMenuItem(title: "Show Machine Library in Finder", action: #selector(showLibrary(_:)), keyEquivalent: "")
        library.target = self
        fileMenu.addItem(library)
        let close = NSMenuItem(title: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        fileMenu.addItem(close)
        fileItem.submenu = fileMenu

        let machineItem = NSMenuItem()
        main.addItem(machineItem)
        let machineMenu = NSMenu(title: "Machine")
        machineMenu.delegate = self
        machineMenu.autoenablesItems = false
        self.machineMenu = machineMenu
        // Control-Command shortcuts, so they never clash with the app's Command ones (or Control-Command-Q, which locks the Mac).
        func machineActionItem(_ title: String, _ action: Selector, _ key: String) -> NSMenuItem {
            let item = NSMenuItem(title: title, action: action, keyEquivalent: key)
            item.keyEquivalentModifierMask = [.control, .command]
            item.target = self
            machineMenu.addItem(item)
            return item
        }
        startMenuItem = machineActionItem("Start", #selector(machineStart(_:)), "s")
        restartMenuItem = machineActionItem("Restart", #selector(machineRestart(_:)), "r")
        suspendMenuItem = machineActionItem("Suspend", #selector(machineSuspend(_:)), "p")
        shutDownMenuItem = machineActionItem("Shut Down", #selector(machineShutDown(_:)), "d")
        turnOffMenuItem = machineActionItem("Turn Off", #selector(machineTurnOff(_:)), "\u{7f}")
        machineMenu.addItem(.separator())
        let guestTools = NSMenuItem(title: "Install Guest Tools", action: #selector(installGuestTools(_:)), keyEquivalent: "")
        guestTools.target = self
        machineMenu.addItem(guestTools)
        guestToolsMenuItem = guestTools
        machineItem.submenu = machineMenu

        let viewItem = NSMenuItem()
        main.addItem(viewItem)
        let viewMenu = NSMenu(title: "View")
        let motion = NSMenuItem(title: "Glass Motion", action: nil, keyEquivalent: "")
        let motionMenu = NSMenu(title: "Glass Motion")
        for m in GlassMotion.allCases {
            let item = NSMenuItem(title: m.title, action: #selector(setGlassMotion(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = m.rawValue
            motionMenu.addItem(item)
        }
        motion.submenu = motionMenu
        viewMenu.addItem(motion)
        let look = NSMenuItem(title: "Dark Mode", action: nil, keyEquivalent: "")
        let lookMenu = NSMenu(title: "Dark Mode")
        for l in DarkLook.allCases {
            let item = NSMenuItem(title: l.title, action: #selector(setDarkLook(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = l.rawValue
            lookMenu.addItem(item)
        }
        look.submenu = lookMenu
        viewMenu.addItem(look)
        viewItem.submenu = viewMenu

        let editItem = NSMenuItem()
        main.addItem(editItem)
        let editMenu = NSMenu(title: "Edit")
        editMenu.addItem(withTitle: "Undo", action: Selector(("undo:")), keyEquivalent: "z")
        editMenu.addItem(.separator())
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editItem.submenu = editMenu

        let windowItem = NSMenuItem()
        main.addItem(windowItem)
        let windowMenu = NSMenu(title: "Window")
        windowMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowMenu.addItem(withTitle: "Zoom", action: #selector(NSWindow.performZoom(_:)), keyEquivalent: "")
        windowMenu.addItem(.separator())
        let show = windowMenu.addItem(withTitle: "Show Essplode Window", action: #selector(showWindow(_:)), keyEquivalent: "0")
        show.target = self
        windowItem.submenu = windowMenu

        let helpItem = NSMenuItem()
        main.addItem(helpItem)
        let helpMenu = NSMenu(title: "Help")
        let report = helpMenu.addItem(withTitle: "Report a Problem…", action: #selector(reportProblem(_:)), keyEquivalent: "")
        report.target = self
        helpItem.submenu = helpMenu
        NSApp.mainMenu = main
        NSApp.helpMenu = helpMenu
        NSApp.windowsMenu = windowMenu
    }
}

#endif

struct CommandDescription: Codable {
    let argv: [String]
    let env: [String: String]
}

func printCommand(folderPath: String) -> Never {
    let folder = URL(fileURLWithPath: (folderPath as NSString).expandingTildeInPath, isDirectory: true).standardizedFileURL
    var isDir: ObjCBool = false
    guard FileManager.default.fileExists(atPath: folder.path, isDirectory: &isDir), isDir.boolValue else {
        FileHandle.standardError.write(Data("Essplode: no machine folder at \(folder.path)\n".utf8))
        exit(1)
    }
    let store = MachineStore()
    let settings = store.loadSettings(folder: folder)
    let headless = !(ProcessInfo.processInfo.environment["HEADLESS"] ?? "").isEmpty
    do {
        let plan = try store.launchPlan(settings: settings, folder: folder, headless: headless)
        let out = CommandDescription(argv: [plan.binary.path] + plan.args, env: plan.env)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try enc.encode(out)
        FileHandle.standardOutput.write(data)
        FileHandle.standardOutput.write(Data("\n".utf8))
        exit(0)
    } catch {
        FileHandle.standardError.write(Data("Essplode: \(error.localizedDescription)\n".utf8))
        exit(1)
    }
}

let cliArgs = CommandLine.arguments
if let i = cliArgs.firstIndex(of: "--print-command") {
    guard i + 1 < cliArgs.count else {
        FileHandle.standardError.write(Data("usage: Essplode --print-command <machine folder>\n".utf8))
        exit(2)
    }
    printCommand(folderPath: cliArgs[i + 1])
}
if let arg = cliArgs.first(where: { $0.hasPrefix("--print-command=") }) {
    printCommand(folderPath: String(arg.dropFirst("--print-command=".count)))
}
if cliArgs.count == 3, ["--check-disc", "--check-disk"].contains(cliArgs[1]) { // what the file pickers say about a file
    let url = URL(fileURLWithPath: cliArgs[2])
    print((cliArgs[1] == "--check-disc" ? MachineStore.discProblem(url) : MachineStore.diskProblem(url)) ?? "ok")
    exit(0)
}
if cliArgs.contains("--list") { printMachineList() }

#if !CHECK_CLI
ClassicLook.enter()
let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(ProcessInfo.processInfo.environment["CUMPUTE_SNAPSHOT"].map { $0.isEmpty } ?? true ? .regular : .prohibited) // snapshots: no Dock icon
app.run()
#endif
