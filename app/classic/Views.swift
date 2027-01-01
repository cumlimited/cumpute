// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import AVFoundation
import Combine
import SwiftUI
import UniformTypeIdentifiers

/// What the disc pickers offer; `MachineStore.discProblem` then looks inside the chosen file.
let discTypes = ["iso", "img", "cdr", "dmg", "udf"].compactMap { UTType(filenameExtension: $0) }

func showErrorAlert(_ error: Error) {
    let alert = NSAlert()
    alert.messageText = "Cumpute"
    alert.informativeText = error.localizedDescription
    alert.addButton(withTitle: "OK")
    alert.runModal()
}

func isBackupCancelled(_ error: Error) -> Bool {
    if case EssplodeError.cancelled = error { return true }
    return false
}

let backupProgressSheetID = NSUserInterfaceItemIdentifier("EssplodeBackupProgress")

/// The main window's topmost sheet that is not a backup progress sheet. Quit
/// alerts attach to its parent window, so a cancelled backup closing its
/// progress sheet cannot take the quit alert down with it.
func backupSheetParent(_ window: NSWindow) -> NSWindow {
    var parent = window
    while let sheet = parent.attachedSheet, sheet.identifier != backupProgressSheetID { parent = sheet }
    return parent
}

/// Runs a backup operation while showing an indeterminate progress sheet with
/// a Cancel button. The sheet attaches to the main window (opened first when it
/// was closed), never to another backup progress sheet. Cancelling terminates
/// tar and lets the worker clean up.
func runBackupProgress<T>(title: String, message: String, job: VMBackup.Job, parent mainWindow: NSWindow? = nil,
                          start: @escaping (@escaping (Result<T, Error>) -> Void) -> Void,
                          completion: @escaping (Result<T, Error>) -> Void) {
    let alert = NSAlert()
    alert.messageText = title
    alert.informativeText = message
    alert.addButton(withTitle: "Cancel")
    let spinner = NSProgressIndicator(frame: NSRect(x: 0, y: 0, width: 240, height: 20))
    spinner.style = .bar
    spinner.isIndeterminate = true
    alert.accessoryView = spinner
    spinner.startAnimation(nil)
    alert.window.identifier = backupProgressSheetID
    var parent = mainWindow ?? NSApp.keyWindow ?? NSApp.windows.first { $0.isVisible && $0.canBecomeMain }
    while let sheet = parent?.attachedSheet, sheet.identifier != backupProgressSheetID { parent = sheet }
    var finished = false
    func finish(_ result: Result<T, Error>) {
        guard !finished else { return }
        finished = true
        if let parent, parent.sheets.contains(alert.window) { parent.endSheet(alert.window) }
        completion(result)
    }
    if let parent {
        alert.beginSheetModal(for: parent) { _ in
            if !finished { job.cancel() }
        }
    }
    start { result in
        DispatchQueue.main.async { finish(result) }
    }
}

func gbText(_ mb: Int) -> String { mb % 1024 == 0 ? "\(mb / 1024) GB" : "\(mb) MB" }

func releaseLabel(_ value: String) -> String {
    let names = ["ctrl": "Control", "opt": "Option", "cmd": "Command", "shift": "Shift"]
    let parts = value.split(separator: "+").map { names[$0.lowercased()] ?? String($0) }
    return parts.isEmpty ? "Control+Option" : parts.joined(separator: "+")
}

/// The one accent colour: the lavender of the icon's orbit (its saturated pixels sit at hue
/// 250-260 deg). #B79CFF in dark mode, a deeper #8B6CF2 in light mode so it reads on white.
enum CumputeAccent {
    static let color = Color(nsColor: NSColor(name: nil) { appearance in
        if appearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua {
            return NSColor(srgbRed: 0xB7 / 255.0, green: 0x9C / 255.0, blue: 0xFF / 255.0, alpha: 1)
        }
        return NSColor(srgbRed: 0x8B / 255.0, green: 0x6C / 255.0, blue: 0xF2 / 255.0, alpha: 1)
    })
    static let lavender = Color(red: 0xB7 / 255, green: 0x9C / 255, blue: 0xFF / 255)
    /// Title text that stays readable in the translucent sidebar: white in dark mode, near-black in light (not vibrant).
    static let ink = Color(nsColor: NSColor(name: nil) { appearance in
        appearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua ? NSColor(white: 0.96, alpha: 1) : NSColor(white: 0.08, alpha: 1)
    })
    static let night = Color(red: 0x0B / 255, green: 0x0A / 255, blue: 0x10 / 255)
    static let glass = Color(red: 0x1A / 255, green: 0x17 / 255, blue: 0x26 / 255)
    /// The icon's pearl: pearl -> lavender -> pale cyan.
    static let iridescent = LinearGradient(colors: [Color(red: 0.96, green: 0.94, blue: 0.97), lavender, Color(red: 0.70, green: 0.93, blue: 0.98)],
                                           startPoint: .leading, endPoint: .trailing)
    /// The Dock's icon while the app runs; the bundle's own icon is the new one.
    static func dressDock() {
        NSApp.applicationIconImage = NSImage(size: NSSize(width: 512, height: 512), flipped: false) { all in
            let plate = all.insetBy(dx: 50, dy: 50), shape = NSBezierPath(roundedRect: plate, xRadius: 92, yRadius: 92)
            NSGradient(starting: NSColor(red: 0.04, green: 0.04, blue: 0.06, alpha: 1), ending: NSColor(red: 0.17, green: 0.15, blue: 0.24, alpha: 1))?.draw(in: shape, angle: 90)
            let w = plate.width * 0.8, h = w * mark.size.height / mark.size.width
            mark.draw(in: NSRect(x: all.midX - w / 2, y: all.midY - h / 2, width: w, height: h))
            return true
        }
    }
    /// The pearl C alone, for the sidebar.
    static let mark: NSImage = { // app/build.sh puts the picture into the program
        var size: UInt = 0
        guard let p = getsectiondata(#dsohandle.assumingMemoryBound(to: mach_header_64.self), "__DATA", "__mark", &size) else { return icon }
        return NSImage(data: Data(bytes: p, count: Int(size))) ?? icon
    }()
    /// The same at the size of the sidebar, scaled down once with care: left to the window it comes out rough.
    static let smallMark: NSImage = {
        let size = NSSize(width: 62, height: 50), out = NSImage(size: size), k = min(size.width / mark.size.width, size.height / mark.size.height)
        let to = NSRect(x: (size.width - mark.size.width * k) / 2, y: (size.height - mark.size.height * k) / 2, width: mark.size.width * k, height: mark.size.height * k)
        for scale in [1, 2] {
            guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(size.width) * scale, pixelsHigh: Int(size.height) * scale, bitsPerSample: 8,
                                             samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0),
                  let c = NSGraphicsContext(bitmapImageRep: rep) else { return mark }
            NSGraphicsContext.saveGraphicsState()
            NSGraphicsContext.current = c
            c.imageInterpolation = .high
            c.cgContext.scaleBy(x: CGFloat(scale), y: CGFloat(scale))
            mark.draw(in: to)
            NSGraphicsContext.restoreGraphicsState()
            rep.size = size
            out.addRepresentation(rep)
        }
        return out
    }()
    static let icon: NSImage = { // read once; the art is full-bleed (macOS masks it in the Dock), so round it here the same way
        let raw: NSImage
        if let url = Bundle.main.url(forResource: "icon", withExtension: "png"), let image = NSImage(contentsOf: url) { raw = image }
        else { raw = NSApp.applicationIconImage }
        let side: CGFloat = 512
        return NSImage(size: NSSize(width: side, height: side), flipped: false) { rect in
            NSBezierPath(roundedRect: rect, xRadius: side * 0.225, yRadius: side * 0.225).addClip()
            raw.draw(in: rect)
            return true
        }
    }()
}

/// The primary action: an iridescent pearl fill with dark text and a soft top highlight.
struct IridescentButtonStyle: ButtonStyle {
    @Environment(\.isEnabled) private var enabled
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.body.weight(.semibold))
            .foregroundStyle(Color(red: 0.10, green: 0.08, blue: 0.16))
            .padding(.horizontal, 18)
            .padding(.vertical, 7)
            .background(
                Capsule().fill(CumputeAccent.iridescent)
                    .overlay(Capsule().fill(LinearGradient(colors: [.white.opacity(0.55), .clear], startPoint: .top, endPoint: .center)).padding(1.5))
                    .overlay(Capsule().stroke(Color.white.opacity(0.6), lineWidth: 0.5))
            )
            .background(Capsule().fill(CumputeAccent.lavender.opacity(configuration.isPressed ? 0.2 : 0.4)).blur(radius: 7).offset(y: 2))
            .opacity(enabled ? 1 : 0.45)
            .scaleEffect(configuration.isPressed ? 0.97 : 1)
    }
}

/// Settings section with a small-caps, tracked header.
struct CSection<Content: View>: View {
    let title: String
    @ViewBuilder var content: Content
    init(_ title: String, @ViewBuilder content: () -> Content) { self.title = title; self.content = content() }
    var body: some View {
        Section {
            content
        } header: {
            Text(title.uppercased()).font(.caption2.weight(.semibold)).tracking(1.4).foregroundStyle(.secondary)
        }
    }
}

/// Dark glass with a 1px lavender edge: the selected row in the sidebar and the settings list.
struct GlassSelection: View {
    var body: some View {
        RoundedRectangle(cornerRadius: 8)
            .fill(LinearGradient(colors: [CumputeAccent.glass, CumputeAccent.glass.opacity(0.88)], startPoint: .top, endPoint: .bottom))
            .overlay(RoundedRectangle(cornerRadius: 8).fill(LinearGradient(colors: [.white.opacity(0.07), .clear], startPoint: .top, endPoint: .center)))
            .overlay(RoundedRectangle(cornerRadius: 8).stroke(CumputeAccent.lavender.opacity(0.9), lineWidth: 1))
    }
}

func machineIsWindows(_ machine: Machine) -> Bool {
    machine.os.localizedCaseInsensitiveContains("win")
}

func machineStateText(running: Bool, suspended: Bool) -> String {
    running ? "Running" : suspended ? "Suspended" : "Stopped"
}

func screenRatio(_ machine: Machine) -> CGFloat {
    let parts = machine.settings.display.split(separator: "x")
    guard parts.count == 2, let w = Double(parts[0]), let h = Double(parts[1]), w > 0, h > 0 else { return 16.0 / 10.0 }
    return CGFloat(min(2.1, max(1.15, w / h)))
}

/// The machine's screen, large: its last picture (last.png, or last.ppm from the emulator), with the liquid over it while it is stopped.
struct MachineScreenCard: View {
    @State private var look = Timer.publish(every: 60, on: .main, in: .common).autoconnect() // kept, or every new body would start it again
    let machine: Machine
    @ObservedObject var manager: MachineManager
    let engine: LeakEngine
    var suspended = false // changes when a suspend finishes: reload the picture it saved
    var running = false
    var installing: Double?
    var detail = ""
    var covered = false // a panel is open over it
    var live: Int32? // the process of a machine whose window has not opened yet: its screen as it is now
    var onActivate: () -> Void = {}
    @State private var shownLive: (id: String, pid: Int32)? // the last live one: stays until there is a newer picture
    @State private var screenshot: NSImage?
    @Environment(\.darkLook) private var darkLook
    private var black: Bool { darkLook != .liquid }
    private static var kept: [String: NSImage] = [:] // so that switching back shows something at once

    var body: some View {
        Button(action: onActivate) {
            ZStack {
                LeakColor.screen
                if let screenshot {
                    Image(nsImage: screenshot).resizable().interpolation(.high).scaledToFill()
                        .grayscale(running ? 0 : 1).brightness(running ? 0 : -0.25)
                }
                if running, let pid = live ?? (shownLive?.id == machine.id ? shownLive?.pid : nil) { LiveScreenView(pid: pid, paused: covered) }
                if darkLook != .clean {
                    if installing != nil, running { GeometryReader { geo in LeakColor.liquid.frame(height: geo.size.height * 0.2).offset(y: geo.size.height * 0.8) } } // or the picture shows through the round corners
                    LeakCover(engine: engine, name: machine.name, detail: detail)
                } else if !running || installing != nil {
                    BlackCover(name: machine.name, detail: detail, level: running ? installing : nil)
                }
                if black { RoundedRectangle(cornerRadius: 10).strokeBorder(Color.white.opacity(0.14)) }
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .help(running ? "Show \(machine.name)'s window" : suspended ? "Resume \(machine.name)" : "Start \(machine.name)")
        .accessibilityLabel(running ? "Show \(machine.name)'s window" : suspended ? "Resume \(machine.name)" : "Start \(machine.name)")
        .accessibilityValue(installing == nil ? "" : detail)
        .onAppear { shownLive = live.map { (machine.id, $0) }; loadScreenshot(); refresh() }
        .onChange(of: live) { old, new in
            let id = machine.id
            if let new { shownLive = (id, new); return }
            guard running, old != nil, shownLive?.id == id else { return }
            refresh()
            DispatchQueue.main.asyncAfter(deadline: .now() + 4) { dropLive(id) } // no newer picture came
        }
        .onChange(of: machine.id) { _, _ in shownLive = live.map { (machine.id, $0) }; screenshot = Self.kept[machine.id]; loadScreenshot(); refresh() }
        .onChange(of: suspended) { _, _ in loadScreenshot() }
        .onChange(of: running) { _, now in if !now { shownLive = nil }; loadScreenshot() }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in refresh() }
        .onReceive(look) { _ in if NSApp.isActive { refresh() } }
    }

    private func dropLive(_ id: String) {
        if shownLive?.id == id, !manager.inside.contains(id) { shownLive = nil }
    }

    /// Asks a running machine for a picture of its screen. Only while someone is looking at this window.
    private func refresh() {
        guard running else { return }
        let id = machine.id
        manager.takePicture(of: machine) { if manager.selectedMachineID == id { loadScreenshot() } }
    }

    private func loadScreenshot() { // last.ppm is the picture saved at suspend (newest wins), last.png any other
        let id = machine.id, folder = machine.folder
        DispatchQueue.global(qos: .userInitiated).async { // a PPM can be 12 MB: decode off the main thread
            let fm = FileManager.default
            let png = folder.appendingPathComponent("last.png"), ppm = folder.appendingPathComponent("last.ppm")
            func date(_ u: URL) -> Date? { (try? fm.attributesOfItem(atPath: u.path))?[.modificationDate] as? Date }
            var image: NSImage?
            if let dp = date(ppm), (date(png).map { dp >= $0 } ?? true) { image = ppmImage(ppm) }
            if image == nil, fm.fileExists(atPath: png.path) { image = NSImage(contentsOf: png) }
            image = image.map(ready)
            DispatchQueue.main.async { Self.kept[id] = image; if manager.selectedMachineID == nil || manager.selectedMachineID == id { screenshot = image; dropLive(id) } } // drop a stale result
        }
    }
}

/// The picture decoded and no larger than the window shows it. Left as it is, it would be decoded when first drawn, and hold up the window.
func ready(_ image: NSImage) -> NSImage {
    guard let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil) else { return image }
    let k = min(1, 2560 / CGFloat(cg.width)), w = max(1, Int(CGFloat(cg.width) * k)), h = max(1, Int(CGFloat(cg.height) * k))
    guard let c = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0, space: CGColorSpaceCreateDeviceRGB(),
                            bitmapInfo: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue) else { return image }
    c.interpolationQuality = .high
    c.draw(cg, in: CGRect(x: 0, y: 0, width: w, height: h))
    return c.makeImage().map { NSImage(cgImage: $0, size: NSSize(width: w, height: h)) } ?? image
}

/// Whether the whole of a PPM has been written, by the size its first lines promise.
func ppmComplete(_ url: URL) -> Bool {
    guard let f = try? FileHandle(forReadingFrom: url) else { return false }
    defer { try? f.close() }
    guard let head = try? f.read(upToCount: 64), let size = try? f.seekToEnd() else { return false }
    var words: [String] = [], word = "", start = 0 // the picture starts after the fourth word and one blank
    for (i, c) in head.enumerated() {
        if c != 0x20 && c != 0x0a { word.unicodeScalars.append(Unicode.Scalar(c)); continue }
        if !word.isEmpty { words.append(word); word = "" }
        if words.count == 4 { start = i + 1; break }
    }
    guard words.count == 4, words[0] == "P6", let w = UInt64(words[1]), let h = UInt64(words[2]), w > 0, h > 0, w <= 16384, h <= 16384 else { return false }
    return size >= w * h * 3 + UInt64(start)
}

/// A binary PPM (P6, 8-bit RGB), as the control fifo's `shot` writes it.
func ppmImage(_ url: URL) -> NSImage? {
    guard let data = try? Data(contentsOf: url), data.count > 16 else { return nil }
    var fields: [Int] = [], i = 2
    guard data[0] == 0x50, data[1] == 0x36 else { return nil } // "P6"
    while fields.count < 3 && i < data.count {
        let c = data[i]
        if c == 0x23 { while i < data.count && data[i] != 0x0a { i += 1 } } // comment
        else if c >= 0x30 && c <= 0x39 {
            var v = 0
            while i < data.count && data[i] >= 0x30 && data[i] <= 0x39 { if v < 1_000_000 { v = v * 10 + Int(data[i] - 0x30) }; i += 1 } // bounded: a corrupt header fails the size check, never traps
            fields.append(v); continue
        }
        i += 1
    }
    i += 1 // the single whitespace after maxval
    guard fields.count == 3, fields[2] == 255 else { return nil }
    let w = fields[0], h = fields[1]
    guard w > 0, h > 0, w <= 16384, h <= 16384, data.count - i >= w * h * 3 else { return nil }
    let rgb = data.subdata(in: i..<(i + w * h * 3)) as CFData
    guard let provider = CGDataProvider(data: rgb),
          let cg = CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 24, bytesPerRow: w * 3,
                           space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                           provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent) else { return nil }
    return NSImage(cgImage: cg, size: NSSize(width: w, height: h))
}

extension MachineManager {
    /// Bring a running machine's own window to the front, or open it if it is still inside.
    func showMachine(_ machine: Machine) {
        guard isRunning(machine) else { return }
        try? sendControl(machine: machine, line: "show")
        opened(machine.id)
        guard let pid = pid(for: machine), let app = NSRunningApplication(processIdentifier: pid) else { return }
        _ = app.activate()
    }

    private static var picturing = Set<String>() // main thread only

    /// Has a running machine write its screen to last.ppm in its folder, one request at a time. It is written beside it and moved in
    /// when complete, and never over a newer picture: a suspend leaves its own.
    func takePicture(of machine: Machine, completion: @escaping () -> Void) {
        let id = machine.id, part = machine.folder.appendingPathComponent("screen.ppm.part"), done = machine.folder.appendingPathComponent("last.ppm")
        guard !Self.picturing.contains(id), !isBusy(machine) else { return }
        let asked = Date()
        try? FileManager.default.removeItem(at: part)
        guard (try? sendControl(machine: machine, line: "shot \(part.path)")) != nil else { return }
        Self.picturing.insert(id)
        DispatchQueue.global(qos: .utility).async {
            var complete = false
            for _ in 0..<20 where !complete {
                Thread.sleep(forTimeInterval: 0.15)
                complete = ppmComplete(part)
            }
            DispatchQueue.main.async {
                Self.picturing.remove(id)
                let newer = ((try? FileManager.default.attributesOfItem(atPath: done.path))?[.modificationDate] as? Date).map { $0 > asked } ?? false
                if complete, !newer, self.isRunning(machine), !self.isBusy(machine), rename(part.path, done.path) == 0 { completion() }
                else { try? FileManager.default.removeItem(at: part) }
            }
        }
    }

    /// Put every running machine's window in front of other apps' windows, without taking the keyboard: each is its own process,
    /// so macOS does not bring them along when Cumpute is opened again.
    func raiseMachines() {
        for machine in machines where isRunning(machine) { try? sendControl(machine: machine, line: "front") }
    }

    /// Turn Off: stop the emulator at once, without asking the guest (control fifo `quit`).
    func turnOffMachine(_ machine: Machine) throws {
        cancelRestart(machine.id) // cancels a pending Restart
        try sendControl(machine: machine, line: "quit")
        noteStop(machine)
    }

    /// Restart has no control command of its own: ask the guest to shut down (`power`, via
    /// shutdown), wait for the machine process to exit and its disk to be free, then start it again.
    /// One restart per machine at a time; Suspend, Turn Off and Force Stop cancel it.
    func restartMachine(_ machine: Machine, completion: @escaping (Error?) -> Void) {
        let id = machine.id
        guard !restartingIDs.contains(id) else { return } // already restarting: a second click or the shortcut
        guard isRunning(machine) else {
            completion(EssplodeError.message("\(machine.name) is not running, so it cannot be restarted."))
            return
        }
        do {
            try shutdown(machine: machine)
        } catch {
            completion(error)
            return
        }
        noteRestart(machine)
        let deadline = Date().addingTimeInterval(120)
        func poll() {
            guard restartingIDs.contains(id) else { completion(nil); return } // cancelled
            if !self.isRunning(machine), !self.checkRunningOnDisk(machine) {
                let current = self.machines.first(where: { $0.id == id }) ?? machine
                if self.store.loadSettings(folder: current.folder).suspended == true { // suspended meanwhile: leave it
                    cancelRestart(id)
                    completion(nil)
                    return
                }
                if !self.store.diskInUse(url: self.store.diskURL(folder: current.folder)) {
                    restartingIDs.remove(id)
                    do {
                        try self.start(machine: current)
                        completion(nil)
                    } catch {
                        cancelRestart(id)
                        completion(error)
                    }
                    return
                }
            }
            if Date() >= deadline {
                cancelRestart(id)
                completion(EssplodeError.message("\(machine.name) did not shut down within two minutes, so it was not restarted. Use Turn Off if it is stuck."))
                return
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { poll() }
        }
        poll()
    }
}

/// A machine dragged to another place in the list. The dragged row follows the pointer and the others glide out of its way; let go,
/// it glides into its place, and only then the list changes. All offsets come from here, so the rows and the liquid move as one.
@MainActor final class RowDrag: ObservableObject {
    @Published private(set) var id: String?
    @Published private(set) var offsets: [String: CGFloat] = [:]
    private(set) var held = false // the pointer is down
    private var ids: [String] = [], from = 0, target = 0, pull: CGFloat = 0
    private var timer: Timer?
    var still = false // no motion
    var moved: ([String: CGFloat]) -> Void = { _ in }
    var commit: (String, Int) -> Void = { _, _ in }

    func drag(_ row: String, by distance: CGFloat, in list: [String]) {
        if !held || id != row || ids != list {
            finish()
            guard list.count > 1, let i = list.firstIndex(of: row) else { return }
            id = row; ids = list; from = i; held = true
        }
        let step = LeakGeometry.rowStep
        pull = min(CGFloat(ids.count - 1 - from) * step, max(-CGFloat(from) * step, distance))
        target = from + Int((pull / step).rounded())
        tick(0)
        guard timer == nil, !still else { return }
        let t = Timer(timeInterval: 1 / 120, repeats: true) { [weak self] _ in MainActor.assumeIsolated { self?.tick(1 / 120) } }
        RunLoop.main.add(t, forMode: .common) // also while the pointer is down
        timer = t
    }

    func letGo() {
        guard held else { return }
        held = false
        if still { finish() }
    }

    /// The gesture was taken away, or the list changed under it: everything back, nothing moved.
    func cancel() {
        guard id != nil else { return }
        clear()
        moved([:])
    }

    /// Ends a glide at once, in the new place.
    private func finish() {
        guard let row = id else { return }
        guard !held, target != from else { cancel(); return }
        let to = target
        clear()
        commit(row, to)
    }

    private func clear() {
        timer?.invalidate(); timer = nil
        id = nil; offsets = [:]; held = false
    }

    private func tick(_ dt: CGFloat) {
        guard let id else { return }
        let step = LeakGeometry.rowStep
        var next: [String: CGFloat] = [:], there = true
        for (i, row) in ids.enumerated() {
            var goal: CGFloat = 0
            if row == id { goal = held ? pull : CGFloat(target - from) * step }
            else if i > from, i <= target { goal = -step }
            else if i < from, i >= target { goal = step }
            var x = offsets[row] ?? 0
            if still || (row == id && held) || abs(goal - x) < 0.4 { x = goal } else { x += (goal - x) * min(1, dt * 22); there = false }
            if x != 0 { next[row] = x }
        }
        if next != offsets { offsets = next; moved(next) }
        if there, !held { finish() }
    }
}

struct ContentView: View {
    @ObservedObject var manager: MachineManager
    @State private var selection: String?
    @State private var panel: LeakPanel?
    @State private var dropped: URL? // an installer dropped on the empty window, for New machine
    @StateObject private var exit = PanelExit()
    private let newOS: String?, settingsPane: SettingsPane, showsMore: Bool // for the snapshots of the window
    @State private var pendingDelete: Machine?
    @State private var testSettingsPane: SettingsPane?
    @State private var appliedTestMachineSelection = false
    @StateObject private var engine: LeakEngine
    @AppStorage(DarkLook.key) private var darkLook = DarkLook.liquid
    @Environment(\.colorScheme) private var scheme
    @State private var overflows = false // more machines than the list can show
    @FocusState private var listFocused: Bool
    @State private var showFocus = false // the ring, only once the keyboard is used
    @StateObject private var drag = RowDrag()
    @GestureState private var pulling = false // goes back by itself when the gesture ends or is taken away

    init(manager: MachineManager, engine: LeakEngine = LeakEngine(), panel: LeakPanel? = nil, newOS: String? = nil, settingsPane: SettingsPane = .general,
         selected: String? = nil, more: Bool = false) {
        self.manager = manager
        showsMore = more
        self.newOS = newOS
        self.settingsPane = settingsPane
        _panel = State(initialValue: panel)
        _selection = State(initialValue: panel?.machine ?? selected)
        _engine = StateObject(wrappedValue: engine)
    }

    var body: some View {
        asking
        .onReceive(NotificationCenter.default.publisher(for: .cumputeNewMachine)) { _ in open(.new) }
        .onReceive(NotificationCenter.default.publisher(for: .cumputeInstallGuestTools)) { _ in
            if let machine = selectedMachine { installGuestTools(machine) }
        }
        .onAppear { ensureSelection(); manager.selectedMachineID = selection; applyTestHooks() }
        .onChange(of: selection) { _, newValue in manager.selectedMachineID = newValue }
        .onChange(of: manager.machines) { _, now in
            ensureSelection()
            if let id = panel?.machine, !now.contains(where: { $0.id == id }) { exit.ask = nil; panel = nil }
        }
        .onChange(of: manager.machines.map(\.id)) { _, _ in drag.cancel() }
        .onChange(of: pulling) { _, now in if !now { DispatchQueue.main.async { if drag.held, !pulling { drag.cancel() } } } }
        .frame(minWidth: 760, minHeight: 540)
        .environment(\.darkLook, look)
    }

    /// The window with its questions; apart from `body` because the compiler gives up on one long chain.
    private var asking: some View {
        GeometryReader { geo in window(geo.size) }
        .ignoresSafeArea()
        .alert("Delete \(pendingDelete?.name ?? "machine")?", isPresented: Binding(get: { pendingDelete != nil }, set: { if !$0 { pendingDelete = nil } }), presenting: pendingDelete) { machine in
            Button("Delete", role: .destructive) { delete(machine) }
            Button("Cancel", role: .cancel) { pendingDelete = nil }
        } message: { _ in
            Text("The machine folder and its disk will be moved to the Trash.")
        }
        .alert("Resume Failed", isPresented: Binding(get: { manager.restoreFailure != nil }, set: { if !$0 { manager.clearRestoreFailure() } }), presenting: manager.restoreFailure) { failure in
            Button("Discard Suspended State", role: .destructive) { discardAfterFailure(failure) }
            Button("OK", role: .cancel) { manager.clearRestoreFailure() }
        } message: { failure in
            Text(failure.message)
        }
    }

    private func window(_ size: CGSize) -> some View {
        let g = LeakGeometry(size: size, ratio: selectedMachine.map(screenRatio) ?? 1.6)
        let rows: [LeakState.Row] = manager.machines.map { .init(id: $0.id, running: manager.isRunning($0)) }
        let open: LeakState.Panel? = panel.map { $0 == .new ? .new : .machine }
        let state = LeakState(geometry: g, rows: rows, selected: selection, panel: open, level: selection.flatMap { manager.installs[$0] })
        let tooMany = LeakGeometry.listTop + CGFloat(rows.count) * LeakGeometry.rowStep > size.height - LeakGeometry.listBottom
        return ZStack(alignment: .topLeading) {
            if black { Color.black } else { LeakColor.ground }
            LeakClock(engine: engine, title: selectedMachine?.name ?? "Cumpute")
            if look != .clean { LeakCanvas(engine: engine) }
            sidebar.frame(width: LeakGeometry.sidebar, height: size.height)
                .offset(x: state.empty ? -LeakGeometry.sidebar : 0)
                .disabled(state.empty)
                .accessibilityHidden(state.empty)
                .animation(engine.motion == .off ? nil : .easeOut(duration: 0.25), value: state.empty)
            detail(g, size)
            if let panel {
                PanelStage(engine: engine, look: look, box: panel == .new ? g.tallPanel : g.panel) { content(of: panel) }
                    .id(panel)
            }
        }
        .onAppear {
            engine.look = look; engine.update(state)
            drag.moved = { [engine] in engine.setRowOffsets($0) }
            drag.commit = { [manager] in manager.moveMachine(id: $0, to: $1) }
        }
        .onChange(of: tooMany, initial: true) { _, now in overflows = now }
        .onChange(of: look) { _, now in engine.look = now }
        .onChange(of: state) { _, new in engine.update(new) }
    }

    /// The selected machine's screen and buttons, out of sight while a panel is open.
    @ViewBuilder private func detail(_ g: LeakGeometry, _ size: CGSize) -> some View {
        Group {
            if let machine = selectedMachine {
                MachineDetailView(machine: machine, running: manager.isRunning(machine), startedAt: manager.startedAt(machine), manager: manager,
                                  engine: engine, geometry: g, showsMore: showsMore, covered: panel != nil,
                                  onSettings: { open(.settings(machine.id)) }, onDelete: { pendingDelete = machine },
                                  onDetails: { open(.details(machine.id)) },
                                  onInstallGuestTools: { installGuestTools(machine) }, onSnapshots: { open(.snapshots(machine.id)) })
            } else if manager.machines.isEmpty {
                WelcomeView(engine: engine, size: size, onNew: { open(.new) }, onDropped: { dropped = $0; open(.new) })
            }
        }
        .opacity(panel == nil ? 1 : 0)
        .disabled(panel != nil)
        .allowsHitTesting(panel == nil)
        .accessibilityHidden(panel != nil)
        .animation(engine.motion == .off ? nil : .easeOut(duration: 0.14), value: panel == nil)
    }

    private var look: DarkLook { scheme == .dark ? darkLook : .liquid }
    private var black: Bool { look != .liquid }

    private var sidebar: some View {
        VStack(alignment: .leading, spacing: 0) {
            HStack(spacing: 8) {
                Image(nsImage: CumputeAccent.smallMark)
                    .onTapGesture(count: 5) { if NSEvent.modifierFlags.contains(.option) { ClassicLook.change(busy: manager.hasWorkInHand) } }
                Text("Cumpute").font(.system(size: 20, weight: .bold))
            }
            .padding(.leading, 18)
            .frame(height: LeakGeometry.listTop - 50, alignment: .top)
            .padding(.top, 50)
            .accessibilityHidden(true)
            ScrollViewReader { proxy in
                ScrollView(.vertical, showsIndicators: false) {
                    VStack(spacing: LeakGeometry.rowStep - LeakGeometry.rowHeight) {
                        ForEach(manager.machines) { machine in
                            let place = manager.machines.firstIndex { $0.id == machine.id } ?? 0, lifted = drag.id == machine.id
                            Button { guard !drag.held else { return }; select(machine.id); listFocused = true; showFocus = false } label: {
                                MachineRow(machine: machine, running: manager.isRunning(machine), restarting: manager.isRestarting(machine), stopping: manager.stopping[machine.id] != nil, selected: selection == machine.id && panel != .new, focused: showFocus && listFocused && selection == machine.id, installing: manager.installs[machine.id], needsYou: machine.settings.settingUp == true && manager.inside.contains(machine.id))
                            }
                            .buttonStyle(.plain)
                            .id(machine.id)
                            .shadow(color: .black.opacity(lifted ? 0.25 : 0), radius: 8, y: 4)
                            .offset(y: drag.offsets[machine.id] ?? 0)
                            .zIndex(lifted ? 1 : 0)
                            .highPriorityGesture(DragGesture(minimumDistance: 6, coordinateSpace: .named("machines"))
                                .updating($pulling) { _, now, _ in now = true }
                                .onChanged { drag.still = engine.motion == .off; drag.drag(machine.id, by: $0.translation.height, in: manager.machines.map(\.id)) }
                                .onEnded { _ in drag.letGo() })
                            .accessibilityAddTraits(selection == machine.id && panel != .new ? .isSelected : [])
                            .contextMenu {
                                Button("Settings…") { open(.settings(machine.id)) }
                                Button("Show Log") { LogWindows.show(machine: machine) }
                                Divider()
                                Button("Move Up") { shift(machine.id, -1, proxy) }.disabled(place == 0)
                                Button("Move Down") { shift(machine.id, 1, proxy) }.disabled(place == manager.machines.count - 1)
                            }
                            .accessibilityAction(named: Text("Move Up")) { shift(machine.id, -1, proxy) }
                            .accessibilityAction(named: Text("Move Down")) { shift(machine.id, 1, proxy) }
                        }
                    }
                    .coordinateSpace(name: "machines")
                    .padding(.horizontal, 12)
                    .padding(.vertical, 4)
                    .background(ScrollWatch(engine: engine))
                }
                .scrollBounceBehavior(.basedOnSize)
                .mask { ListEdges(fades: overflows) }
                .focusable()
                .focused($listFocused)
                .focusEffectDisabled() // the selected row has its own
                .onChange(of: listFocused) { _, now in if now, NSApp.currentEvent?.type == .keyDown { showFocus = true } }
                .onKeyPress(keys: [.upArrow, .downArrow], phases: .down) { press in
                    guard press.modifiers.isSuperset(of: [.option, .command]), panel != .new, let id = selection else { return .ignored }
                    showFocus = true
                    shift(id, press.key == .upArrow ? -1 : 1, proxy)
                    return .handled
                }
                .onMoveCommand { direction in move(direction, proxy) }
            }
            .accessibilityLabel("Machines")
            Button { if panel != .new { open(.new) } } label: {
                Text("New machine").font(.system(size: 15, weight: .medium))
                    .foregroundStyle(black && panel != .new ? LeakColor.liquid : LeakColor.ink)
                    .padding(.horizontal, 14)
                    .frame(maxWidth: .infinity, minHeight: 36, alignment: .leading)
                    .background { if panel == .new, look != .black { RoundedRectangle(cornerRadius: 10).fill(LeakColor.selected) } }
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .accessibilityAddTraits(panel == .new ? .isSelected : [])
            .help("Install Windows, Linux or Haiku in a new machine")
            .padding(.horizontal, 12)
            .frame(height: LeakGeometry.listBottom, alignment: .center)
        }
        .foregroundStyle(black ? LeakColor.liquid : LeakColor.ink)
    }

    @ViewBuilder private func content(of panel: LeakPanel) -> some View {
        let machine = manager.machines.first { $0.id == panel.machine }
        switch panel {
        case .new:
            NewMachinePanel(manager: manager, initialOS: newOS, initialDisc: dropped, onCreated: { selection = $0; self.panel = nil }, exit: exit, close: { self.panel = nil })
                .onDisappear { dropped = nil }
                .environment(\.panelHoldsButtons, true)
        case .settings:
            if let machine { SettingsPanel(machine: machine, manager: manager, exit: exit, initialPane: testSettingsPane ?? settingsPane) { self.panel = nil; testSettingsPane = nil } }
        case .snapshots:
            if let machine { SnapshotsPanel(machine: machine, manager: manager, exit: exit) { self.panel = nil } }
        case .details:
            if let machine { DetailsPanel(machine: machine, manager: manager) { self.panel = nil } }
        case .tools(_, let inserted):
            if let machine { GuestToolsPanel(os: machine.settings.os ?? "", inserted: inserted) { self.panel = nil } }
        }
    }

    /// Opens a panel, or closes the one that is open. That one is asked first: it may have something to save.
    private func open(_ new: LeakPanel?) {
        guard new != panel else { return }
        exit.leave {
            if let id = new?.machine { selection = id }
            panel = new
        }
    }

    private func select(_ id: String) {
        guard id != selection || panel != nil else { return }
        exit.leave { selection = id; panel = nil }
    }

    private func move(_ direction: MoveCommandDirection, _ proxy: ScrollViewProxy) {
        guard direction == .up || direction == .down else { return }
        showFocus = true
        guard let i = manager.machines.firstIndex(where: { $0.id == selection }) else { if let id = manager.machines.first?.id { select(id) }; return }
        let next = i + (direction == .down ? 1 : -1)
        guard manager.machines.indices.contains(next) else { return }
        select(manager.machines[next].id)
        proxy.scrollTo(manager.machines[next].id)
    }

    /// One place up or down.
    private func shift(_ id: String, _ by: Int, _ proxy: ScrollViewProxy) {
        guard let i = manager.machines.firstIndex(where: { $0.id == id }) else { return }
        drag.cancel()
        manager.moveMachine(id: id, to: i + by)
        proxy.scrollTo(id)
    }

    private var selectedMachine: Machine? {
        guard let selection else { return nil }
        return manager.machines.first(where: { $0.id == selection })
    }

    private func ensureSelection() {
        if let selection, manager.machines.contains(where: { $0.id == selection }) { return }
        selection = manager.machines.first?.id
    }

    /// Screenshot hooks for UI testing only (never set in normal use): CUM_PUTE_UI_TEST_MACHINE
    /// picks the initially selected machine by name/folder substring, and
    /// CUM_PUTE_UI_TEST_SETTINGS=<pane> opens that settings pane at launch.
    private func applyTestHooks() {
        let env = ProcessInfo.processInfo.environment
        if !appliedTestMachineSelection, let query = env["CUM_PUTE_UI_TEST_MACHINE"]?.lowercased(), !query.isEmpty,
           let match = manager.machines.first(where: { $0.name.lowercased().contains(query) || $0.folder.path.lowercased().contains(query) }) {
            selection = match.id
            manager.selectedMachineID = match.id
            appliedTestMachineSelection = true
        }
        if let raw = env["CUM_PUTE_UI_TEST_SETTINGS"]?.lowercased(), let pane = SettingsPane(rawValue: raw) {
            testSettingsPane = pane
            if let machine = selectedMachine { open(.settings(machine.id)) }
        }
    }

    private func discardAfterFailure(_ failure: RestoreFailure) {
        manager.clearRestoreFailure()
        guard let machine = manager.machines.first(where: { $0.id == failure.machineID }) else { return }
        do {
            try manager.discardSuspendedState(machine: machine)
        } catch {
            showErrorAlert(error)
        }
    }

    private func installGuestTools(_ machine: Machine) {
        exit.leave { // first, as Settings would write its own discs over this one
            do {
                let now = manager.machines.first { $0.id == machine.id } ?? machine
                let inserted = try manager.installGuestTools(machine: now)
                selection = machine.id
                panel = .tools(machine.id, inserted: inserted)
            } catch {
                panel = nil
                showErrorAlert(error)
            }
        }
    }

    private func delete(_ machine: Machine) {
        pendingDelete = nil
        if selection == machine.id { selection = nil }
        do {
            try manager.deleteMachine(machine)
        } catch {
            showErrorAlert(error)
        }
    }
}

struct UptimeLabel: View {
    let startedAt: Date

    var body: some View {
        TimelineView(.periodic(from: .now, by: 1)) { context in
            Text("up \(uptimeString(since: startedAt, now: context.date))")
        }
    }
}

/// Lets the list fade out at its ends when there is more of it, so that a machine is never cut off by a hard line.
private struct ListEdges: View {
    let fades: Bool
    var body: some View {
        VStack(spacing: 0) {
            LinearGradient(colors: [.black.opacity(fades ? 0 : 1), .black], startPoint: .top, endPoint: .bottom).frame(height: 10)
            Color.black
            LinearGradient(colors: [.black, .black.opacity(fades ? 0 : 1)], startPoint: .top, endPoint: .bottom).frame(height: 10)
        }
    }
}

/// A small drop with a mark for the system in it: the version of Windows, a prompt for Linux, a leaf for Haiku.
struct SystemDrop: View {
    let os: String
    var light = false // a light drop on black

    private var version: String? {
        let s = os.lowercased()
        guard s.contains("win") else { return nil }
        return ["11", "10", "xp", "vista", "7"].first { s.contains($0) }.map { $0 == "vista" ? "V" : $0.uppercased() }
    }

    var body: some View {
        let s = os.lowercased(), pen = StrokeStyle(lineWidth: 1.8, lineCap: .round, lineJoin: .round)
        ZStack(alignment: .topLeading) { // drawn on 30 by 37
            Path { p in
                p.move(to: CGPoint(x: 15, y: 1.5))
                p.addCurve(to: CGPoint(x: 27, y: 23.5), control1: CGPoint(x: 16.5, y: 8.5), control2: CGPoint(x: 27, y: 14))
                p.addArc(center: CGPoint(x: 15, y: 23.5), radius: 12, startAngle: .degrees(0), endAngle: .degrees(180), clockwise: false)
                p.addCurve(to: CGPoint(x: 15, y: 1.5), control1: CGPoint(x: 3, y: 14), control2: CGPoint(x: 13.5, y: 8.5))
            }
            .fill(light ? LeakColor.liquid : LeakColor.ink)
            if let version {
                Text(version).font(.system(size: version == "XP" ? 10.5 : version.count == 2 ? 12.5 : 14, weight: .bold)).tracking(version.count == 2 ? -0.4 : 0)
                    .fixedSize()
                    .position(x: 15, y: 23.2)
            } else if s.contains("haiku") {
                Path { p in
                    p.move(to: CGPoint(x: 9.4, y: 28.4))
                    p.addCurve(to: CGPoint(x: 21, y: 17.6), control1: CGPoint(x: 8.6, y: 21.4), control2: CGPoint(x: 13, y: 17.2))
                    p.addCurve(to: CGPoint(x: 11.4, y: 26.8), control1: CGPoint(x: 21.2, y: 25.2), control2: CGPoint(x: 16.4, y: 28.8))
                    p.move(to: CGPoint(x: 9.2, y: 29.6))
                    p.addCurve(to: CGPoint(x: 16.6, y: 21.4), control1: CGPoint(x: 10.6, y: 25.8), control2: CGPoint(x: 13, y: 23.2))
                }
                .stroke(style: pen)
            } else if ["linux", "ubuntu", "fedora", "debian", "bsd"].contains(where: s.contains) {
                Path { p in
                    p.addLines([CGPoint(x: 10.2, y: 19.6), CGPoint(x: 14.2, y: 23.2), CGPoint(x: 10.2, y: 26.8)])
                    p.move(to: CGPoint(x: 15.8, y: 27))
                    p.addLine(to: CGPoint(x: 20.4, y: 27))
                }
                .stroke(style: pen)
            }
        }
        .foregroundStyle(light ? Color.black : LeakColor.liquid)
        .frame(width: 30, height: 37)
        .scaleEffect(0.9)
        .frame(width: 27, height: 33)
        .accessibilityHidden(true)
    }
}

struct MachineRow: View {
    let machine: Machine
    let running: Bool
    var restarting = false
    var stopping = false
    var selected = false
    var focused = false
    var installing: Double?
    var needsYou = false // its setup asks questions, and its window is not open
    @Environment(\.darkLook) private var darkLook
    private var black: Bool { darkLook != .liquid }

    var body: some View {
        HStack(spacing: 11) {
            SystemDrop(os: machine.os, light: black && !selected).offset(y: -1.5)
            VStack(alignment: .leading, spacing: 1) {
                Text(machine.name).font(.system(size: 15, weight: .medium)).lineLimit(1).truncationMode(.tail)
                Text(status).font(.system(size: 12)).lineLimit(1).opacity(black && !selected ? 0.66 : 1)
            }
        }
        .foregroundStyle(black && !selected ? LeakColor.liquid : LeakColor.ink)
        .padding(.horizontal, 10)
        .frame(maxWidth: .infinity, minHeight: LeakGeometry.rowHeight, maxHeight: LeakGeometry.rowHeight, alignment: .leading)
        .background {
            if selected, darkLook != .black { RoundedRectangle(cornerRadius: 10).fill(LeakColor.selected) } // there the liquid is under it
            if focused { RoundedRectangle(cornerRadius: 10).strokeBorder(LeakColor.ink, lineWidth: 2) }
        }
        .contentShape(Rectangle())
        .help(machine.name)
        .accessibilityElement(children: .combine)
    }

    private var status: String {
        restarting ? "Restarting" : stopping && running ? "Stopping" : running && installing != nil ? InstallGauge.short(installing ?? 0) : running && needsYou ? "Setup needs you" : machineStateText(running: running, suspended: machine.settings.suspended == true)
    }
}

struct MachineDetailView: View {
    @State private var diskClock = Timer.publish(every: 30, on: .main, in: .common).autoconnect() // kept, or every new body would start it again
    @State private var toolsClock = Timer.publish(every: 10, on: .main, in: .common).autoconnect() // kept, or every new body would start it again
    let machine: Machine
    let running: Bool
    let startedAt: Date?
    @ObservedObject var manager: MachineManager
    let engine: LeakEngine
    let geometry: LeakGeometry
    var showsMore = false // for the snapshots
    var covered = false // a panel is open over it
    let onSettings: () -> Void
    let onDelete: () -> Void
    @State private var confirmDiscard = false
    private var restarting: Bool { manager.isRestarting(machine) }
    @State private var diskUsages: [DiskUsage] = []
    @State private var hasTools = true // until known, so the button does not flash
    @State private var more: Set<Extra>? // the menu is open, and what the bar had room for
    @State private var confirmStop = false
    @Environment(\.darkLook) private var darkLook
    let onDetails: () -> Void
    let onInstallGuestTools: () -> Void
    let onSnapshots: () -> Void

    private var suspended: Bool { machine.settings.suspended == true && !running }

    var body: some View {
        ZStack(alignment: .topLeading) {
            MachineScreenCard(machine: machine, manager: manager, engine: engine, suspended: suspended, running: running, installing: part, detail: part.map(InstallGauge.text) ?? summary, covered: covered, live: inside ? manager.pid(for: machine) : nil) { activate() }
                .frame(width: geometry.screen.width, height: geometry.screen.height)
                .clipShape(RoundedRectangle(cornerRadius: 10))
                .offset(x: geometry.screen.minX, y: geometry.screen.minY)
            actionBar
                .frame(width: max(0, geometry.size.width - geometry.screen.minX - 16), height: 44, alignment: .leading)
                .offset(x: geometry.screen.minX, y: geometry.screen.maxY + 52)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .overlayPreferenceValue(MoreAnchor.self) { moreLayer($0) }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { _ in more = nil }
        .alert("Stop installing \(machine.name)?", isPresented: $confirmStop) {
            Button("Stop Installing", role: .destructive) { if running { turnOff() } }
            Button("Keep Installing", role: .cancel) {}
        } message: {
            Text("It is not finished yet. The installer disc stays in, for the next time you start \(machine.name).")
        }
        .alert("Discard suspended state?", isPresented: $confirmDiscard) {
            Button("Discard", role: .destructive) { discardSuspendedState() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Unsaved work in memory will be lost. The next start will boot from disk.")
        }
        .onAppear { reloadDiskUsages(); findTools(); if showsMore { more = [.suspend, .snapshots, .note] } }
        .onReceive(toolsClock) { _ in if running, !hasTools { findTools() } }
        .onChange(of: machine.id) { _, _ in hasTools = true; more = nil; diskUsages = []; findTools(); reloadDiskUsages() }
        .onChange(of: covered) { _, _ in more = nil }
        .onChange(of: running) { _, _ in more = nil }
        .onChange(of: machine.settings) { reloadDiskUsages() }
        .onReceive(diskClock) { _ in reloadDiskUsages() }
    }

    /// How far the installation of its system is, while there is one.
    private var part: Double? { running ? manager.installs[machine.id] : nil }

    /// Its own window has not opened yet: it does that when asked to.
    private var inside: Bool { running && manager.inside.contains(machine.id) }

    /// Beside the buttons while a system is being installed.
    private var installNote: String {
        if inside, machine.settings.settingUp == true {
            return MachineStore.isXP(machine.os) ? "Setup asks for your product key and time zone." : "The installer needs you."
        }
        if MachineStore.isVista(machine.os), let part, part < 0.01 { return "Setup asks for a product key\(inside ? "." : " in its window.")" }
        return "You can keep using your Mac."
    }

    private func activate() {
        if running { manager.showMachine(machine) } else if !(restarting || manager.isBusy(machine)) { start() }
    }

    /// What stands under the name of a stopped machine.
    private var summary: String {
        var parts = [machine.settings.cores == 1 ? "1 core" : "\(machine.settings.cores) cores", gbText(machine.settings.memory) + " memory"]
        if let c = diskUsages.first?.capacity { parts.append(ByteCountFormatter.string(fromByteCount: Int64(c), countStyle: .binary) + " disk") }
        if suspended { parts.insert("Suspended", at: 0) }
        return parts.joined(separator: ", ")
    }

    private var busy: Bool { manager.isBusy(machine) }

    /// On the front only while they are missing; once they are in, or while an installer is about to put them in, they are under More.
    private var offersTools: Bool { !hasTools && !inside && machine.settings.installing != true }

    private func findTools() {
        let id = machine.id, folder = machine.folder
        DispatchQueue.global(qos: .utility).async {
            let found = MachineManager.hasGuestTools(folder)
            DispatchQueue.main.async { if manager.selectedMachineID == nil || manager.selectedMachineID == id, hasTools != found { hasTools = found } }
        }
    }

    private var startable: Bool { !(busy || restarting) }

    private var stopping: Bool { manager.stopping[machine.id] != nil }

    /// What people look for first, under the machine's screen. In a narrow window some of it is in More, where the rest is.
    private var actionBar: some View {
        ViewThatFits(in: .horizontal) {
            ForEach(Extra.tiers.indices, id: \.self) { actionButtons(Extra.tiers[$0]) }
        }
        .lineLimit(1)
    }

    /// The buttons that go into More when there is no room for them.
    private enum Extra {
        case suspend, tools, snapshots, note
        static let tiers: [Set<Extra>] = [[.suspend, .tools, .snapshots, .note], [.suspend, .snapshots, .note], [.suspend, .note], []]
    }

    private func actionButtons(_ extra: Set<Extra>) -> some View {
        HStack(spacing: 24) {
            if running {
                if inside {
                    Button(part != nil || machine.settings.settingUp == true ? "Open Setup" : "Open Window") { manager.showMachine(machine) }
                        .buttonStyle(LeakButtonStyle())
                        .help("\(machine.name) runs inside this window until you open its own")
                }
                stopButton
                if part == nil, !inside, extra.contains(.suspend), machine.canSuspend { Button("Suspend") { suspend() }.disabled(restarting || stopping) }
            } else {
                Button(suspended ? "Resume" : "Start") { start() }.buttonStyle(LeakButtonStyle()).disabled(!startable)
                    .help(suspended ? "Resume \(machine.name)" : "Start \(machine.name)")
            }
            if extra.contains(.tools), offersTools {
                Button("Install Guest Tools") { onInstallGuestTools() }
                    .disabled(suspended || busy)
                    .help("Copy and paste, drag and drop, shared folders and a screen that follows the window")
            }
            if part == nil, !inside {
                if extra.contains(.snapshots) { Button("Snapshots") { onSnapshots() } }
                Button("Settings") { onSettings() }
            }
            Button("More") { more = more == nil ? extra : nil }
                .accessibilityAddTraits(more == nil ? [] : .isSelected)
                .anchorPreference(key: MoreAnchor.self, value: .bounds) { $0 }
            if part != nil || inside, extra.contains(.note) {
                Text(installNote)
                    .font(.system(size: 15)).foregroundStyle(LeakColor.dim)
            }
            if restarting || manager.busyMachineIDs.contains(machine.id) { ProgressView().controlSize(.small) }
        }
        .buttonStyle(LeakTextButtonStyle())
        .fixedSize()
    }

    @ViewBuilder private var stopButton: some View {
        let stop = Button(stopping ? "Stopping" : "Stop") { if part == nil { shutDown() } else { confirmStop = true } }
            .disabled(restarting || stopping)
            .help(part == nil ? "Ask \(machine.name) to shut down. More has Turn Off for one that does not answer." : "Stop installing \(machine.name)")
        if inside { stop } else { stop.buttonStyle(LeakButtonStyle()) } // one filled button at a time
    }

    /// Everything else, and what had no room. What cannot be undone comes last.
    private func moreItems(_ extra: Set<Extra>) -> [[MoreItem]] {
        var top: [MoreItem] = [], discs: [MoreItem] = [], end: [MoreItem] = []
        let tools = MoreItem(title: "Install Guest Tools", enabled: !(suspended || busy)) { onInstallGuestTools() }
        if running {
            if machine.canSuspend, part != nil || inside || !extra.contains(.suspend) { top.append(MoreItem(title: "Suspend", enabled: !restarting) { suspend() }) }
            if part == nil { top.append(MoreItem(title: "Restart", enabled: !restarting) { restart() }) }
            top.append(MoreItem(title: inside ? "Open Window" : "Show Window") { manager.showMachine(machine) })
            if part == nil { // an installer needs the discs it has
                discs.append(MoreItem(title: "Insert Disc…") { insertDisc() })
                discs.append(MoreItem(title: "Eject Disc") { changeCD(nil) })
            }
            discs.append(MoreItem(title: manager.isMuted(machine) ? "Unmute" : "Mute") { toggleMute() })
            if machine.settings.network { discs.append(MoreItem(title: manager.isNetworkDisconnected(machine) ? "Connect Network" : "Disconnect Network") { toggleNetwork() }) }
            end.append(MoreItem(title: "Turn Off", risky: true, help: "Like pulling the plug") { turnOff() })
            end.append(MoreItem(title: "Force Stop", risky: true, help: "For a machine that does not even turn off") { manager.forceStop(machine: machine) })
        } else {
            top.append(MoreItem(title: "Start from CD", enabled: !suspended && startable && hasBootableCD,
                                help: !hasBootableCD ? "Attach an ISO in Settings > Storage first" : MachineStore.isHaiku(machine.settings.os ?? "")
                                    ? "Open Haiku's boot menu: choose the disc (the smaller Haiku) under Select boot volume, then Continue booting"
                                    : "Start \(machine.name) from the disc in its CD drive, this time only") { start(bootFromCD: true) })
            let off = machine.isAppSupport && !busy
            end.append(MoreItem(title: "Duplicate", enabled: off && machine.settings.suspended != true) { duplicate() })
            end.append(MoreItem(title: "Export VM…", enabled: off && !manager.backupBusy && !suspended && machine.settings.image == nil && machine.settings.installing != true && machine.settings.settingUp != true,
                                help: "Portable backup of the current powered-off machine, without snapshots.") { exportBackup() })
            if suspended { end.append(MoreItem(title: "Discard Suspended State", enabled: !busy, risky: true) { confirmDiscard = true }) }
            end.append(MoreItem(title: "Delete Machine…", enabled: off, risky: true) { onDelete() })
        }
        if part != nil || inside || !extra.contains(.snapshots) { top.append(MoreItem(title: "Snapshots") { onSnapshots() }) }
        if part != nil || inside { top.append(MoreItem(title: "Settings") { onSettings() }) }
        if part == nil, !extra.contains(.tools) || !offersTools { discs.append(tools) }
        let about = [MoreItem(title: "Details") { onDetails() }, MoreItem(title: "Show Log") { LogWindows.show(machine: machine) },
                     MoreItem(title: "Show in Finder") { NSWorkspace.shared.activateFileViewerSelecting([machine.folder]) }]
        return [top, discs, about, end].filter { !$0.isEmpty }
    }

    /// The menu above its button, inside the window, over something that closes it.
    @ViewBuilder private func moreLayer(_ anchor: Anchor<CGRect>?) -> some View {
        if let more, let anchor {
            GeometryReader { geo in
                let button = geo[anchor], groups = moreItems(more)
                Color.clear.contentShape(Rectangle()).onTapGesture { self.more = nil }.accessibilityHidden(true)
                MoreMenu(groups: groups, look: darkLook) { self.more = nil }
                    .offset(x: max(8, min(button.minX - 20, geometry.size.width - MoreMenu.width - 12)), y: max(8, button.minY - 4 - MoreMenu.height(groups)))
            }
        }
    }

    private func insertDisc() {
        let panel = NSOpenPanel()
        panel.prompt = "Insert"
        panel.allowedContentTypes = discTypes
        if panel.runModal() == .OK, let url = panel.url { changeCD(url.path) }
    }

    private func reloadDiskUsages() {
        let id = machine.id, folder = machine.folder, store = manager.store
        DispatchQueue.global(qos: .utility).async {
            let usages = store.diskUsages(folder: folder)
            DispatchQueue.main.async { if manager.selectedMachineID == nil || manager.selectedMachineID == id { diskUsages = usages } }
        }
    }

    private func start(bootFromCD: Bool = false) {
        do { try manager.start(machine: machine, bootFromCD: bootFromCD) } catch { showErrorAlert(error) }
    }

    /// An ISO of the user's own in one of the CD drives (the Guest Tools disc does not boot), on a machine with firmware.
    private var hasBootableCD: Bool {
        let s = machine.settings
        return s.image == nil && [s.cd, s.cd2, s.cd3, s.cd4].contains { !($0 ?? "").isEmpty }
    }

    private func exportBackup() {
        guard !manager.backupBusy else { return }
        let panel = NSSavePanel()
        panel.title = "Export VM"
        panel.message = "Includes virtual disks and settings, not snapshots, suspended memory or installer media. The file is not encrypted."
        panel.nameFieldStringValue = machine.name + ".essplodevm"
        panel.allowedContentTypes = [UTType(filenameExtension: "essplodevm") ?? .data]
        panel.canCreateDirectories = true
        guard panel.runModal() == .OK, let url = panel.url else { return }
        let job = VMBackup.Job("Export")
        runBackupProgress(title: "Exporting VM…",
                          message: "Checking and writing the portable backup. Large backups can take a while.",
                          job: job,
                          start: { done in manager.exportBackup(machine, to: url, job: job, completion: done) },
                          completion: { result in
            switch result {
            case .failure(let error):
                if !isBackupCancelled(error) { showErrorAlert(error) }
            case .success:
                let alert = NSAlert()
                alert.messageText = "VM exported"
                alert.informativeText = "The portable backup was saved as " + url.lastPathComponent + "."
                alert.addButton(withTitle: "Show in Finder")
                alert.addButton(withTitle: "OK")
                if alert.runModal() == .alertFirstButtonReturn { NSWorkspace.shared.activateFileViewerSelecting([url]) }
            }
        })
    }

    private func duplicate() {
        manager.duplicateMachine(machine) { result in
            if case .failure(let error) = result { showErrorAlert(error) }
        }
    }

    private func changeCD(_ path: String?) { // drive 1, live and saved, as Settings > Storage does
        do { try manager.setDrive(machine: machine, drive: 0, path: path) } catch { showErrorAlert(error) }
    }

    private func suspend() {
        do { try manager.suspend(machine: machine) } catch { showErrorAlert(error) }
    }

    private func toggleMute() {
        do { try manager.setMuted(machine: machine, muted: !manager.isMuted(machine)) } catch { showErrorAlert(error) }
    }

    private func toggleNetwork() {
        do { try manager.setNetwork(machine: machine, connected: manager.isNetworkDisconnected(machine)) } catch { showErrorAlert(error) }
    }

    private func discardSuspendedState() {
        do { try manager.discardSuspendedState(machine: machine) } catch { showErrorAlert(error) }
    }

    private func shutDown() {
        do { try manager.shutdown(machine: machine) } catch { showErrorAlert(error) }
    }

    private func turnOff() {
        do { try manager.turnOffMachine(machine) } catch { showErrorAlert(error) }
    }

    private func restart() {
        manager.restartMachine(machine) { error in
            if let error { showErrorAlert(error) }
        }
    }
}

/// The Log segment of a machine's detail pane: the same follower and view as the Log window.
struct LogView: View {
    let title: String
    @ObservedObject var follower: LogFollower
    var minWidth: CGFloat = 520
    @State private var follow = true

    var body: some View {
        ScrollViewReader { proxy in
            VStack(spacing: 0) {
                HStack(spacing: 10) {
                    Text(title).font(.headline)
                    Toggle("Follow", isOn: $follow)
                        .toggleStyle(.switch).tint(CumputeAccent.color)
                        .onChange(of: follow) { _, on in if on { scroll(proxy) } }
                    Spacer()
                    Button("Copy All") { copyAll() }
                }
                .padding(12)
                Divider()
                ScrollView {
                    VStack(alignment: .leading, spacing: 16) {
                        section("log.txt — stderr", text: follower.logText)
                        section("serial.txt — COM1", text: follower.serialText)
                        Color.clear.frame(height: 1).id("log-bottom")
                    }
                    .padding(12)
                    .frame(maxWidth: .infinity, alignment: .leading)
                }
                .onAppear { scroll(proxy) }
                .onChange(of: follower.logText) { _, _ in if follow { scroll(proxy) } }
                .onChange(of: follower.serialText) { _, _ in if follow { scroll(proxy) } }
            }
        }
        .frame(minWidth: minWidth, minHeight: 320)
    }

    private func section(_ title: String, text: String) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Text(title).font(.headline)
            if text.isEmpty {
                Text("(no output yet)")
                    .font(.system(.body, design: .monospaced))
                    .foregroundStyle(.secondary)
            } else {
                Text(text)
                    .font(.system(.body, design: .monospaced))
                    .textSelection(.enabled)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
        }
    }

    private func scroll(_ proxy: ScrollViewProxy) {
        proxy.scrollTo("log-bottom", anchor: .bottom)
    }

    private func copyAll() {
        let pasteboard = NSPasteboard.general
        pasteboard.clearContents()
        pasteboard.setString(follower.allText, forType: .string)
    }
}

final class LogWindowController: NSObject, NSWindowDelegate {
    let machineID: String
    let follower: LogFollower
    let window: NSWindow

    init(machine: Machine) {
        machineID = machine.id
        follower = LogFollower(folder: machine.folder)
        let host = NSHostingController(rootView: LogView(title: "\(machine.name) — Log", follower: follower))
        window = NSWindow(contentViewController: host)
        window.title = "\(machine.name) — Log"
        window.styleMask = [.titled, .closable, .miniaturizable, .resizable]
        window.setContentSize(NSSize(width: 760, height: 520))
        window.minSize = NSSize(width: 520, height: 320)
        window.isReleasedWhenClosed = false
        super.init()
        window.delegate = self
        window.center()
    }

    func windowWillClose(_ notification: Notification) { LogWindows.remove(self) }
}

enum LogWindows {
    private static var windows: [String: LogWindowController] = [:]

    static func show(machine: Machine) {
        if let existing = windows[machine.id] {
            existing.window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let controller = LogWindowController(machine: machine)
        windows[machine.id] = controller
        controller.window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    static func remove(_ controller: LogWindowController) {
        if windows[controller.machineID] === controller { windows.removeValue(forKey: controller.machineID) }
    }
}

enum SettingsPane: String, CaseIterable, Identifiable {
    case general, display, storage, network, sharing, startup

    var id: String { rawValue }

    var title: String {
        switch self {
        case .general: return "General"
        case .display: return "Display"
        case .storage: return "Storage"
        case .network: return "Network"
        case .sharing: return "Sharing"
        case .startup: return "Startup"
        }
    }

    var symbol: String {
        switch self {
        case .general: return "gearshape"
        case .display: return "display"
        case .storage: return "internaldrive"
        case .network: return "network"
        case .sharing: return "square.and.arrow.up"
        case .startup: return "power"
        }
    }
}
