// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import SwiftUI

/// The main window's look: clear glass over a ground of soft light.
enum LeakColor {
    static func hex(_ v: UInt32) -> NSColor {
        NSColor(srgbRed: CGFloat(v >> 16 & 255) / 255, green: CGFloat(v >> 8 & 255) / 255, blue: CGFloat(v & 255) / 255, alpha: 1)
    }
    private static func pair(dark: UInt32, light: UInt32) -> Color {
        Color(nsColor: NSColor(name: nil) { $0.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua ? hex(dark) : hex(light) })
    }
    static let ground = pair(dark: 0x0E0C17, light: 0xD8CCFA)
    static let text = pair(dark: 0xF5F3FB, light: 0x15121D)   // on the ground and on the glass
    static let dim = pair(dark: 0xBDB7CC, light: 0x3A3150)
    static let button = pair(dark: 0xF5F3FB, light: 0x15121D)
    static let buttonText = pair(dark: 0x15121D, light: 0xFFFFFF)
    static let white = Color(nsColor: hex(0xF5F3FB))
    static let ink = Color(nsColor: hex(0x15121D))            // on lavender
    static let selected = Color(nsColor: hex(0xB79CFF))
    static let pink = Color(nsColor: hex(0xFF5CD6))
    static let screen = Color(nsColor: hex(0x221E30))         // a machine without a picture
}

/// View > Dark Mode: how the window looks while the Mac is in dark mode. Light mode always looks the same.
enum DarkLook: String, CaseIterable, EnvironmentKey {
    case liquid, black, clean
    static let key = "darkLook"
    static let defaultValue = DarkLook.liquid
    var title: String {
        switch self {
        case .liquid: return "Night Glass"
        case .black: return "Black Glass"
        case .clean: return "All Black"
        }
    }
}
extension EnvironmentValues {
    /// The look in use: `.liquid` in light mode, whatever is chosen for dark mode.
    var darkLook: DarkLook { get { self[DarkLook.self] } set { self[DarkLook.self] = newValue } }
}

/// When the glass moves. Whatever the choice, it stands still while the window is hidden, and with the Mac's Reduce Motion on.
enum GlassMotion: String, CaseIterable {
    case event, always, off
    static let key = "liquidMotion"
    var title: String {
        switch self {
        case .event: return "When Something Happens"
        case .always: return "Always"
        case .off: return "Off"
        }
    }
    static var current: GlassMotion {
        if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion { return .off }
        return UserDefaults.standard.string(forKey: key).flatMap(GlassMotion.init) ?? .event
    }
}

/// Where things are in the main window, in its own coordinates (top left is 0, 0).
struct LeakGeometry: Equatable {
    static let sidebar: CGFloat = 210, listTop: CGFloat = 118, rowHeight: CGFloat = 46, rowStep: CGFloat = 54, listBottom: CGFloat = 64
    static let top: CGFloat = 62 // the room above the words while there are no machines
    var size: CGSize = .zero
    var screen: CGRect = .zero
    var panel: CGRect = .zero // the glass of Settings, Snapshots and Guest Tools, with the buttons under it
    var tallPanel: CGRect = .zero // of New machine, with the buttons in it

    init() {}
    init(size: CGSize, ratio: CGFloat) {
        self.size = size
        let left = Self.sidebar + min(90, max(52, size.width * 0.082)), right = size.width - min(40, max(26, size.width * 0.036))
        let top: CGFloat = 58, bottom = size.height - 118
        let w = max(1, min(right - left, (bottom - top) * ratio)), h = w / ratio
        screen = CGRect(x: left + (right - left - w) / 2, y: top + max(0, bottom - top - h) / 2, width: w, height: h).integral
        panel = CGRect(x: left - 12, y: top - 12, width: right - left + 24, height: max(1, bottom - top + 24)).integral
        tallPanel = CGRect(x: panel.minX, y: panel.minY, width: panel.width, height: max(1, size.height - 14 - panel.minY)).integral
    }
}

/// What the glass has to show.
struct LeakState: Equatable {
    struct Row: Equatable { let id: String; let running: Bool }
    var geometry = LeakGeometry()
    var rows: [Row] = []
    var selected: String?
    enum Panel { case machine, new } // whose panel is open: the selected machine's, or New machine's
    var panel: Panel?
    var level: Double? // the selected machine's system is being installed: how far
    /// No machines: no sidebar either, only splinters.
    var empty: Bool { rows.isEmpty && panel == nil }
    /// Where the bridge comes from. Nil is the New machine button.
    var source: String? { panel == .new ? nil : selected }
}

/// A value that flows towards its target: it gets going slowly, moves at a steady pace and stops when it arrives.
struct Flow {
    var x: CGFloat = 0, v: CGFloat = 0
    mutating func step(to t: CGFloat, speed: CGFloat, dt: CGFloat, inertia: CGFloat = 5) -> Bool {
        guard x != t else { v = 0; return false }
        // Slower over the last stretch, so that nothing stops with a jolt.
        let want = (t > x ? speed : -speed) * min(1, 0.06 + abs(t - x) * 4)
        v += (want - v) * min(1, dt * inertia)
        let next = x + v * dt
        if (t - x) * (t - next) <= 0 || abs(t - next) < 0.0008 { x = t; v = 0; return false }
        x = next
        return true
    }
}

/// A springy value: something that recoils.
struct Spring {
    var x: CGFloat = 0, v: CGFloat = 0
    mutating func step(to t: CGFloat, stiffness: CGFloat, damping: CGFloat, dt: CGFloat, rest: CGFloat) -> Bool {
        v += ((t - x) * stiffness - v * damping) * dt
        x += v * dt
        if abs(v) < rest * 4 && abs(t - x) < rest { x = t; v = 0; return false }
        return true
    }
}

/// The glass bridge between the sidebar and the frame round the screen.
struct Rope {
    enum Phase { case oozing, held, snapped }
    static let radius: CGFloat = 17
    var a: CGPoint, b: CGPoint
    var phase: Phase = .oozing
    var reach = Flow()        // oozing: how far it has got
    var left = Spring(), right = Spring() // snapped: what is left at each end
    var broke = false         // just now: the engine lets chips fly from the break

    init(a: CGPoint, b: CGPoint) { self.a = a; self.b = b }

    mutating func letGo() {
        switch phase {
        case .oozing: left.x = reach.x; right.x = 0
        case .held: left.x = 0.46; right.x = 0.42; broke = true
        case .snapped: return
        }
        phase = .snapped
    }

    /// False once nothing of it moves any more.
    mutating func step(_ dt: CGFloat) -> Bool {
        switch phase {
        case .oozing:
            if !reach.step(to: 1, speed: 2.4, dt: dt, inertia: 7) { phase = .held }
            return true
        case .held: return false
        case .snapped:
            let l = left.step(to: 0, stiffness: 120, damping: 22, dt: dt, rest: 0.004)
            let r = right.step(to: 0, stiffness: 120, damping: 22, dt: dt, rest: 0.004)
            return l || r
        }
    }
    var gone: Bool { phase == .snapped && left.x == 0 && right.x == 0 && left.v == 0 && right.v == 0 }

    func point(_ t: CGFloat) -> CGPoint {
        let s = t * t * (3 - 2 * t) // leaves and arrives level
        return CGPoint(x: a.x + (b.x - a.x) * t, y: a.y + (b.y - a.y) * s)
    }
    private func stub(_ len: CGFloat) -> CGFloat { Rope.radius * min(1, max(0, len) * 5) }

    /// A place a little way along it, and how thick it is there: what the selected row narrows into.
    var neck: (CGPoint, CGFloat) {
        let len = phase == .oozing ? reach.x : phase == .held ? 1 : left.x, p = point(min(0.3, max(0, len) * 0.5))
        return (p, max(1, min(phase == .snapped ? stub(len) : Rope.radius, 8 + max(0, p.x - a.x)))) // while it is short, inside the row
    }

    func shape(_ o: LeakOutline) {
        func stretch(_ t0: CGFloat, _ t1: CGFloat, _ r: CGFloat) {
            guard t1 - t0 > 0.004, r > 1 else { return }
            for i in 0..<14 { o.line(point(t0 + (t1 - t0) * CGFloat(i) / 14), point(t0 + (t1 - t0) * CGFloat(i + 1) / 14), r, r) }
        }
        switch phase {
        case .oozing: stretch(-0.05, reach.x, Rope.radius)
        case .held: stretch(-0.05, 1.05, Rope.radius)
        case .snapped: stretch(-0.05, max(0, left.x), stub(left.x)); stretch(1 - max(0, right.x), 1.05, stub(right.x))
        }
    }
}

/// A splinter in flight.
struct Chip {
    var at: CGPoint, v: CGVector, angle: CGFloat, spin: CGFloat, r: CGFloat, age: CGFloat = 0
    static let life: CGFloat = 0.75
    var shape: Path { Shards.piece(at, r, angle, 3 + Int(r) % 2) }
}

/// Broken glass. Everything here is worked out from fixed numbers, so the same pane always breaks the same way.
enum Shards {
    static func noise(_ i: Int) -> CGFloat { let v = sin(CGFloat(i) * 12.9898 + 4.1) * 43758.5453; return v - v.rounded(.down) } // 0 to 1

    static func piece(_ c: CGPoint, _ r: CGFloat, _ angle: CGFloat, _ corners: Int) -> Path {
        var p = Path()
        p.addLines((0..<corners).map { i in
            let a = angle + CGFloat(i) / CGFloat(corners) * 2 * .pi, k = r * [1, 0.62, 0.9, 0.55][i % 4]
            return CGPoint(x: c.x + cos(a) * k, y: c.y + sin(a) * k)
        })
        p.closeSubpath()
        return p
    }

    /// The splinters round the edges of a window without machines: where (in parts of its size), how large, which way.
    static let scattered: [(x: CGFloat, y: CGFloat, r: CGFloat, angle: CGFloat, corners: Int)] = [
        (0.07, 0.20, 44, 0.4, 4), (0.15, 0.47, 25, 2.1, 3), (0.06, 0.74, 56, 1.2, 4), (0.21, 0.88, 30, 0.2, 3), (0.24, 0.13, 27, 1.7, 3), (0.13, 0.33, 11, 0.9, 3),
        (0.93, 0.17, 54, 2.6, 4), (0.84, 0.40, 22, 0.6, 3), (0.94, 0.62, 40, 3.4, 4), (0.80, 0.86, 48, 5.1, 4), (0.75, 0.11, 24, 4.0, 3), (0.88, 0.75, 12, 1.1, 3), (0.19, 0.67, 10, 2.8, 3), (0.70, 0.24, 9, 0.3, 3)]
}

/// The glass's movement. It keeps no clock of its own: a display link steps it while something moves and stops when it settles,
/// so a window at rest costs nothing.
final class LeakEngine: NSObject, ObservableObject {
    /// Counts the frames. An object of its own, so that only the views that draw glass are made again for each one, not the window.
    final class Ticker: ObservableObject { @Published fileprivate(set) var frame = 0 }
    let ticker = Ticker()
    weak var canvas: NSView? // where the glass is drawn
    private(set) var state = LeakState()
    private(set) var ropes: [Rope] = []
    private(set) var wrap = Flow()
    private(set) var fill = Flow() // a panel: 0 none, 1 open
    private var panelRect = CGRect.zero // of the panel that is open, or was last
    private var panelGoal = CGRect.zero // it glides there when another panel takes over
    /// The splinters of an empty window: 0 all in the middle, 1 in their places.
    private(set) var scatter = Spring(x: 1)
    private(set) var side = Flow(x: 1) // how much of the sidebar is there
    /// An installer is held over the empty window: the splinters close in on it.
    var reaching = false { didSet { if reaching != oldValue { wake() } } }
    private(set) var small = false // the name on the glass leaves room for how far the installation is
    private(set) var chips: [Chip] = []
    private(set) var bulges: [String: Spring] = [:] // the light beside the other running machines
    private(set) var cover: CGFloat = 0 // while a system is installed: how much of the picture the rising pane covers
    private(set) var frost = true       // the frosted pane is in front of the picture (FrostedPane)
    private var broken = false          // where the pane is going: broken while the machine runs
    weak var stage: ShatterStage?       // where it breaks
    private(set) var sweep: CGFloat = 1 // the band of light that crosses the glass when something happens, 1 = back in its place
    private(set) var spin = Spring()    // of the star, in degrees
    private var spinGoal: CGFloat = 0
    private var coverSpeed: CGFloat = 0
    private var started = false
    private(set) var time: CGFloat = 0
    let outline = LeakOutline()
    /// How much faster than thick liquid really is: a window has to answer at once.
    static let pace: CGFloat = 1.9
    private var link: CADisplayLink?
    private var busy = false, calm = false
    private var last: CFTimeInterval = 0 // the time shown by the frame before
    private weak var view: NSView?
    private var observers: [(NotificationCenter, NSObjectProtocol)] = []
    var motion: GlassMotion = .current
    /// With `.clean` there is no liquid to be seen: nothing moves, and machines' windows open and close at once.
    var look = DarkLook.liquid {
        didSet {
            guard look != oldValue else { return }
            if let last = ropes.indices.last, ropes[last].phase == .held || ropes[last].phase == .oozing, let (a, b) = ends() { ropes[last].a = a; ropes[last].b = b }
            motionChanged()
            wake()
            ticker.frame += 1
        }
    }
    private func motionChanged() {
        let now = look == .clean ? .off : GlassMotion.current
        guard motion != now else { return }
        motion = now
        if now == .off { stage?.forget() }
        wake()
        notePicture()
    }
    var manual = false // the snapshot renderer steps it itself

    override init() {
        super.init()
        let changed: (Notification) -> Void = { [weak self] _ in self?.motionChanged() }
        observers.append((.default, NotificationCenter.default.addObserver(forName: UserDefaults.didChangeNotification, object: nil, queue: .main, using: changed)))
        let ws = NSWorkspace.shared.notificationCenter
        observers.append((ws, ws.addObserver(forName: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification, object: nil, queue: .main, using: changed)))
        observers.append((.default, NotificationCenter.default.addObserver(forName: NSWindow.didChangeOcclusionStateNotification, object: nil, queue: .main) { [weak self] note in
            guard let self, let w = note.object as? NSWindow, w === self.view?.window else { return }
            self.wake()
            self.notePicture()
        }))
        for name in [NSWindow.didMoveNotification, NSWindow.didMiniaturizeNotification, NSWindow.didDeminiaturizeNotification] {
            observers.append((.default, NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                if let self, let w = note.object as? NSWindow, w === self.view?.window { self.notePicture() }
            }))
        }
    }
    deinit { forgetPicture(); link?.invalidate(); for (c, o) in observers { c.removeObserver(o) } }

    private var running: Bool { state.rows.first { $0.id == state.selected }?.running ?? false }
    private var on: Bool { running || state.panel != nil } // there is something on the right to hold on to
    var wrapped: CGFloat { wrap.x }
    /// While a system is installed the pane rises: from under a third of the picture to nearly all of it.
    private var held: CGFloat { !running ? 0 : state.level.map { (0.365 + 0.58 * CGFloat($0)) / 0.70 } ?? 0 }

    func rowY(_ i: Int) -> CGFloat {
        let dy = state.rows.indices.contains(i) ? (rowOffsets[state.rows[i].id] ?? 0) : 0
        return LeakGeometry.listTop + 4 + LeakGeometry.rowHeight / 2 + CGFloat(i) * LeakGeometry.rowStep - scroll + dy
    }

    /// The part of the selected row that the list shows: its middle and half its height. Nothing once it is scrolled away.
    var pool: (y: CGFloat, half: CGFloat)? {
        if state.panel == .new { return (newY, 18) }
        guard let i = state.rows.firstIndex(where: { $0.id == state.selected }) else { return nil }
        let y = rowY(i), r = LeakGeometry.rowHeight / 2
        let top = max(y - r, LeakGeometry.listTop), bottom = min(y + r, state.geometry.size.height - LeakGeometry.listBottom)
        return bottom - top > 3 ? ((top + bottom) / 2, (bottom - top) / 2) : nil
    }

    private var newY: CGFloat { state.geometry.size.height - LeakGeometry.listBottom / 2 }

    /// The box the glass makes on the right: the frame round the screen, the panel, or something on the way between them.
    private var body: CGRect {
        let screen = state.geometry.screen.insetBy(dx: -12, dy: -12)
        return running || fill.x <= 0 && state.panel == nil ? mix(screen, panelRect, fill.x) : panelRect
    }
    private func mix(_ a: CGRect, _ b: CGRect, _ t: CGFloat) -> CGRect {
        CGRect(x: a.minX + (b.minX - a.minX) * t, y: a.minY + (b.minY - a.minY) * t, width: a.width + (b.width - a.width) * t, height: a.height + (b.height - a.height) * t)
    }
    /// The panel as far as it has filled: out of the frame round a running machine's screen, or out of the place where the bridge lands.
    var filled: CGRect? {
        guard fill.x > 0.002 else { return nil }
        if wrap.x >= 1 { return mix(state.geometry.screen.insetBy(dx: -12, dy: -12), panelRect, fill.x) }
        let end = ropes.last(where: { $0.phase != .oozing })?.b ?? ropes.last?.b ?? CGPoint(x: panelRect.minX + 16, y: panelRect.midY)
        return mix(CGRect(x: end.x - 12, y: end.y - 12, width: 24, height: 24), panelRect, fill.x)
    }

    /// The ends of the rope: the selected row, kept inside the list, and the nearest place on the frame's left edge.
    private func ends() -> (CGPoint, CGPoint)? {
        let g = state.geometry
        let i = state.rows.firstIndex { $0.id == state.selected }
        guard state.panel == .new || i != nil else { return nil }
        let y = pool?.y ?? (rowY(i ?? 0) < g.size.height / 2 ? LeakGeometry.listTop + 2 : g.size.height - LeakGeometry.listBottom - 2)
        let to = body, low = to.minY + 36
        // Without a glass sidebar it comes out of the piece under the selected row instead.
        return (CGPoint(x: look == .black ? 190 : LeakGeometry.sidebar - 6, y: y), CGPoint(x: to.minX + 16, y: min(max(y, low), max(low, to.maxY - 36))))
    }

    private var scroll: CGFloat = 0
    private var rowOffsets: [String: CGFloat] = [:]
    /// How far rows are from their places while one is dragged: the pool, the rope and the bulges stay with them.
    /// After a move the offsets stay until update(_:) brings the new order, so nothing is drawn in between.
    func setRowOffsets(_ offsets: [String: CGFloat]) {
        guard offsets != rowOffsets else { return }
        rowOffsets = offsets
        if let last = ropes.indices.last, ropes[last].phase == .held || ropes[last].phase == .oozing, let (a, b) = ends() { ropes[last].a = a; ropes[last].b = b }
        canvas?.needsDisplay = true
    }
    /// The list was scrolled. Drawn at once: a rope that trails its machine by a frame looks torn off.
    func scrolled(to y: CGFloat) {
        guard y != scroll else { return }
        scroll = y
        if let last = ropes.indices.last, ropes[last].phase == .held || ropes[last].phase == .oozing, let (a, b) = ends() { ropes[last].a = a; ropes[last].b = b }
        canvas?.needsDisplay = true // not through the ticker: this can come in the middle of a layout
    }

    func attach(_ v: NSView) {
        view = v
        DispatchQueue.main.async { [weak self] in self?.wake(); self?.notePicture() } // not while the views are being put together
    }

    /// The display link holds on to the engine, so it has to end with the window.
    func detach(_ v: NSView) { if view === v || view == nil { stop(); view = nil; forgetPicture() } }

    private var noted: (id: String, text: String)?, noting = false
    private func forgetPicture() {
        if let noted { try? FileManager.default.removeItem(at: MachineStore.pictureURL(folder: URL(fileURLWithPath: noted.id))) }
        noted = nil
    }
    /// Writes down where the selected machine's picture is on the screen, soon and once for many changes. The machine's window
    /// grows out of that place and goes back into it (SF_PICTURE). No note without motion or without a window.
    private func notePicture() {
        guard !manual, !noting else { return }
        noting = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { [weak self] in
            guard let self else { return }
            self.noting = false
            var new: (id: String, text: String)?
            if self.motion != .off, self.state.panel == nil, let id = self.state.selected, let v = self.view, let w = v.window, w.isVisible, !w.isMiniaturized {
                let s = self.state.geometry.screen // from the top of the view
                let r = w.convertToScreen(v.convert(NSRect(x: s.minX, y: v.isFlipped ? s.minY : v.bounds.height - s.maxY, width: s.width, height: s.height), to: nil))
                new = (id, "\(Int(r.minX)) \(Int(r.minY)) \(Int(r.width)) \(Int(r.height)) \(getpid())\n")
            }
            guard new?.id != self.noted?.id || new?.text != self.noted?.text else { return }
            func url(_ id: String) -> URL { MachineStore.pictureURL(folder: URL(fileURLWithPath: id)) }
            if let old = self.noted, old.id != new?.id { try? FileManager.default.removeItem(at: url(old.id)) }
            if let new {
                try? FileManager.default.createDirectory(at: Paths.runDir, withIntermediateDirectories: true)
                try? new.text.write(to: url(new.id), atomically: true, encoding: .utf8)
            }
            self.noted = new
        }
    }

    func update(_ new: LeakState) {
        guard new != state || !started else { return }
        let old = state
        state = new
        if old.rows.map(\.id) != new.rows.map(\.id) { rowOffsets = [:] }
        guard new.geometry.size.width > 0 else { return }
        notePicture()
        if let p = new.panel { panelGoal = p == .new ? new.geometry.tallPanel : new.geometry.panel }
        if old.panel == nil || old.geometry != new.geometry || fill.x < 0.02 { panelRect = panelGoal }
        if started, old.selected != new.selected { cover = held; coverSpeed = 0; broken = running; frost = !broken; stage?.cancel() } // another picture: nothing breaks
        if !started || old.geometry.size.width == 0 { started = true; settle(); welcome(); return }
        if old.panel != new.panel { sweep = 0 }
        if new.panel != nil && old.panel == nil || old.geometry != new.geometry { stage?.cancel() }
        if old.source != new.source, on, wrap.x > 0.3 || fill.x > 0.3, let last = ropes.indices.last, let (a, b) = ends() {
            ropes[last].letGo()          // the old one breaks while a new one sets out
            ropes.append(Rope(a: a, b: b))
        } else if let last = ropes.indices.last, ropes[last].phase == .held || ropes[last].phase == .oozing, let (a, b) = ends(), old.source == new.source {
            ropes[last].a = a; ropes[last].b = b // scrolled or resized: stay attached
        }
        wake()
    }

    /// Opened without any machines: the splinters fly to their places.
    private func welcome() {
        guard state.empty, !manual, motion != .off else { return }
        scatter = Spring()
        wake()
    }

    /// For the snapshot renderer: shows the selected machine as running or stopped, or its system as installed so far, whatever it is.
    func pretend(running: Bool, level: Double? = nil) {
        state.level = level
        state.rows = state.rows.map { .init(id: $0.id, running: $0.id == state.selected ? running : $0.running) }
    }

    func pretend(panel: LeakState.Panel?) {
        state.panel = panel
        if let panel { panelGoal = panel == .new ? state.geometry.tallPanel : state.geometry.panel; panelRect = panelGoal }
    }

    /// Straight to how things end up, without the way there.
    func settle() {
        let on = running
        cover = held; coverSpeed = 0; broken = on; frost = !on; stage?.cancel(); sweep = 1; spin = Spring(); spinGoal = 0
        small = on && state.level != nil
        side = Flow(x: state.empty ? 0 : 1)
        scatter = Spring(x: 1)
        wrap = Flow(x: on ? 1 : 0)
        fill = Flow(x: state.panel == nil ? 0 : 1)
        panelRect = panelGoal
        ropes = []
        if self.on, let (a, b) = ends() {
            var r = Rope(a: a, b: b)
            r.phase = .held; r.reach.x = 1
            ropes = [r]
        }
        chips = []
        bulges = [:]
        for r in state.rows { bulges[r.id] = Spring(x: r.running && r.id != state.source ? 1 : 0) }
        ticker.frame += 1
    }

    private var visible: Bool { view?.window?.occlusionState.contains(.visible) ?? false }

    func wake() {
        guard started, !manual else { return }
        guard motion != .off, visible, let view else { stop(); settle(); return }
        if link == nil {
            let l = view.displayLink(target: self, selector: #selector(tick(_:)))
            l.add(to: .main, forMode: .common)
            link = l
        }
        rate(calm: false)
    }

    /// All the frames the display has while something happens; few for the slow shimmer that never ends, which would keep the processor busy.
    private func rate(calm: Bool) {
        guard self.calm != calm || link?.preferredFrameRateRange.preferred == 0 else { return }
        self.calm = calm
        link?.preferredFrameRateRange = calm ? CAFrameRateRange(minimum: 12, maximum: 20, preferred: 15) : CAFrameRateRange(minimum: 60, maximum: 120, preferred: 120)
    }

    private func stop() { link?.invalidate(); link = nil; last = 0 }

    @objc private func tick(_ l: CADisplayLink) {
        // By the time that went by, not by the frame rate: a frame that comes late must not slow the glass down.
        let dt = l.targetTimestamp - (last > 0 ? last : l.timestamp)
        last = l.targetTimestamp
        if !step(CGFloat(min(0.1, max(0.002, dt)))) { stop() } else { rate(calm: !busy) }
    }

    /// Moves everything on by this many seconds. False once it is all at rest.
    @discardableResult
    func step(_ seconds: CGFloat) -> Bool {
        let dt = seconds * LeakEngine.pace
        var moving = false
        let n = max(1, Int((dt / 0.0085).rounded(.up)))
        for _ in 0..<n { moving = advance(dt / CGFloat(n)) }
        if manual, let stage, stage.playing { stage.step(Double(seconds)); moving = true }
        ticker.frame += 1
        busy = moving
        return moving || motion == .always
    }

    /// The pane breaks or comes back. Behind a panel, or when nothing is ready to break, it is simply gone or there.
    private func breakPane() {
        let gone = broken
        if gone { sweep = 0; turn(360) }
        let change = { [weak self] in
            guard let self, self.broken == gone else { return }
            self.frost = !gone
            self.ticker.frame += 1
        }
        let id = state.selected
        if state.panel == nil, let stage, gone ? stage.shatter(id, hide: change) : stage.mend(id, show: change) { return }
        change()
    }

    private func advance(_ dt: CGFloat) -> Bool {
        time += dt
        var moving = false
        let on = running, g = state.geometry
        // Starting: the pane breaks while the bridge leaves the sidebar and the frame closes. Stopping: the pieces fly together again.
        if on != broken { broken = on; moving = true; breakPane() }
        if sweep < 1 { sweep = min(1, sweep + dt / 1.6); moving = true }
        if spin.step(to: spinGoal, stiffness: 26, damping: 5.4, dt: dt, rest: 0.05) { moving = true }
        else if spinGoal != 0 { spinGoal = 0; spin = Spring() } // whole turns: it looks the same
        let goal = self.held
        coverSpeed += ((goal - cover) * 46 - coverSpeed * 13.6) * dt
        cover += coverSpeed * dt
        if abs(coverSpeed) < 0.004, abs(goal - cover) < 0.002 { cover = goal; coverSpeed = 0 } else { moving = true }
        if on, state.level != nil { small = true } else if !on || cover < 0.02 { small = false }
        if side.step(to: state.empty ? 0 : 1, speed: 3, dt: dt, inertia: 10) { moving = true }
        if state.empty, scatter.step(to: reaching ? 0.8 : 1, stiffness: 42, damping: 9, dt: dt, rest: 0.002) { moving = true }
        let held = ropes.last.map { $0.phase == .held || $0.phase == .oozing && $0.reach.x > 0.8 } ?? false
        let open = state.panel != nil
        if self.on, side.x > 0.7, !(ropes.last.map { $0.phase == .held || $0.phase == .oozing } ?? false), let (a, b) = ends() {
            ropes.append(Rope(a: a, b: b)); moving = true
        }
        if !self.on, wrap.x < 0.6, fill.x < 0.3, let last = ropes.indices.last, ropes[last].phase == .held || ropes[last].phase == .oozing { ropes[last].letGo(); moving = true }
        let close: CGFloat = on ? (held || wrap.x > 0.3 ? 1 : wrap.x) : 0
        if wrap.step(to: close, speed: on ? 3.2 : 1.7, dt: dt) { moving = true }
        if panelRect != panelGoal {
            panelRect = mix(panelRect, panelGoal, 1 - exp(-dt * 16))
            if abs(panelRect.height - panelGoal.height) < 0.5 { panelRect = panelGoal }
            moving = true
        }
        // A panel is waited for: it fills quickly, and as soon as the rope is nearly there.
        let landed = held || (ropes.last.map { $0.phase == .oozing && $0.reach.x > 0.55 } ?? false)
        if fill.step(to: open ? (landed || fill.x > 0 || wrap.x > 0.3 ? 1 : 0) : 0, speed: 3.4, dt: dt, inertia: 12) { moving = true }
        if let last = ropes.indices.last, ropes[last].phase == .held || ropes[last].phase == .oozing, self.on, let (a, b) = ends() { ropes[last].a = a; ropes[last].b = b }
        for i in ropes.indices {
            if ropes[i].broke {
                ropes[i].broke = false
                for k in 0..<9 {
                    let u = Shards.noise(k + 40), w = Shards.noise(k + 60) - 0.5, p = ropes[i].point(0.36 + 0.3 * u)
                    chips.append(Chip(at: CGPoint(x: p.x, y: p.y + w * 24), v: CGVector(dx: (u - 0.5) * 190, dy: w * 330 - 60), angle: u * 6, spin: w * 14, r: 4 + 8 * Shards.noise(k + 80)))
                }
                moving = true
            }
            moving = ropes[i].step(ropes[i].phase == .oozing ? dt * 2.2 : dt) || moving
        }
        ropes.removeAll { $0.gone }

        for i in chips.indices {
            chips[i].age += dt; chips[i].v.dy += 620 * dt; chips[i].angle += chips[i].spin * dt
            chips[i].at.x += chips[i].v.dx * dt; chips[i].at.y += chips[i].v.dy * dt
        }
        chips.removeAll { $0.age > Chip.life }
        if !chips.isEmpty { moving = true }

        for r in state.rows {
            var s = bulges[r.id] ?? Spring()
            let out = r.running && r.id != state.source
            if s.step(to: out ? 1 : 0, stiffness: out ? 14 : 40, damping: out ? 5 : 9, dt: dt, rest: 0.004) { moving = true }
            bulges[r.id] = s
        }
        if bulges.count > state.rows.count { bulges = bulges.filter { k, _ in state.rows.contains { $0.id == k } } }
        return moving
    }

    /// The light on the glass moves along while the motion is set to Always.
    var shine: CGFloat {
        let rest: CGFloat = motion == .always ? 0.5 + 0.5 * sin(time * 0.35) : 0.32
        guard sweep < 1 else { return rest }
        let t = sweep * sweep * (3 - 2 * sweep), x = rest + t * 0.98 // out on the right, in again on the left
        return x > 0.9 ? x - 0.98 : x
    }
    var glare: CGFloat { sweep < 1 ? 1 + 2.2 * sin(sweep * .pi) : 1 }
    /// The star turns when a machine starts, and when the pointer comes over it.
    func turn(_ by: CGFloat) { if spinGoal == 0 { spinGoal = by } }
    func nudge() { guard motion != .off else { return }; turn(360); wake() }
    func drift(_ i: Int) -> CGFloat { motion == .always ? sin(time * 0.7 + CGFloat(i) * 2.1) : 0 }
}

/// The outline of all the glass as one smooth curve. Every part gives its distance to each point of a coarse grid; where two parts
/// come close the distances are blended, which rounds the corner between them like a melted seam. The curve is then traced
/// where the distance is zero and filled as an ordinary path, so its edge is as sharp as text on any screen.
final class LeakOutline {
    private let step: CGFloat = 3, reach: CGFloat = 34 // reach: how far apart two parts can pull at each other
    private var cols = 0, rows = 0, left: CGFloat = 0, top: CGFloat = 0
    // Plain memory: with arrays, most of the time went into checking every access.
    private var field = UnsafeMutablePointer<Float>.allocate(capacity: 1), part = UnsafeMutablePointer<Float>.allocate(capacity: 1)
    private var next = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
    private var box = (x0: 0, y0: 0, x1: -1, y1: -1)

    deinit { field.deallocate(); part.deallocate(); next.deallocate() }

    /// Starts with the sidebar alone, whose right edge is at `edge`, or with nothing at all.
    func begin(_ size: CGSize, edge: CGFloat, empty: Bool = false) {
        left = edge - 14; top = -12
        let c = max(4, Int((size.width + 12 - left) / step) + 2), r = max(4, Int((size.height + 12 - top) / step) + 2)
        if c != cols || r != rows {
            cols = c; rows = r
            field.deallocate(); part.deallocate(); next.deallocate()
            field = .allocate(capacity: c * r); part = .allocate(capacity: c * r); next = .allocate(capacity: c * r * 2)
            part.initialize(repeating: .infinity, count: c * r); next.initialize(repeating: -1, count: c * r * 2)
        }
        for x in 0..<cols { field[x] = empty ? 1000 : Float(left + CGFloat(x) * step - edge) }
        for y in 1..<rows { (field + y * cols).update(from: field, count: cols) }
    }

    private func range(_ r: CGRect) -> (Int, Int, Int, Int) {
        (max(0, Int((r.minX - left) / step)), max(0, Int((r.minY - top) / step)),
         min(cols - 1, Int((r.maxX - left) / step) + 1), min(rows - 1, Int((r.maxY - top) / step) + 1))
    }

    private func mark(_ b: (Int, Int, Int, Int)) {
        if box.x1 < box.x0 { box = (b.0, b.1, b.2, b.3) }
        else { box = (min(box.x0, b.0), min(box.y0, b.1), max(box.x1, b.2), max(box.y1, b.3)) }
    }

    /// Adds a thick line whose radius goes from ra to rb to the current part.
    func line(_ a: CGPoint, _ b: CGPoint, _ ra: CGFloat, _ rb: CGFloat) {
        let m = max(ra, rb) + reach
        let g = range(CGRect(x: min(a.x, b.x) - m, y: min(a.y, b.y) - m, width: abs(a.x - b.x) + 2 * m, height: abs(a.y - b.y) + 2 * m))
        guard g.0 <= g.2, g.1 <= g.3 else { return }
        mark(g)
        let ax = Float(a.x), ay = Float(a.y), dx = Float(b.x - a.x), dy = Float(b.y - a.y), l = dx * dx + dy * dy, r0 = Float(ra), dr = Float(rb - ra)
        let x0 = Float(left), y0 = Float(top), s = Float(step), part = part, cols = cols
        for y in g.1...g.3 {
            let py = y0 + Float(y) * s - ay
            for x in g.0...g.2 {
                let px = x0 + Float(x) * s - ax, t = l > 0 ? min(1, max(0, (px * dx + py * dy) / l)) : 0
                let ex = px - dx * t, ey = py - dy * t, d = (ex * ex + ey * ey).squareRoot() - r0 - dr * t
                let i = y * cols + x
                if d < part[i] { part[i] = d }
            }
        }
    }

    /// Adds a filled rounded rectangle to the current part.
    func rounded(_ r: CGRect, _ radius: CGFloat) {
        let g = range(r.insetBy(dx: -reach, dy: -reach))
        guard g.0 <= g.2, g.1 <= g.3 else { return }
        mark(g)
        let hx = Float(r.width / 2 - radius), hy = Float(r.height / 2 - radius), rr = Float(radius)
        for y in g.1...g.3 {
            let qy = abs(Float(top + CGFloat(y) * step - r.midY)) - hy
            for x in g.0...g.2 {
                let qx = abs(Float(left + CGFloat(x) * step - r.midX)) - hx, ox = max(qx, 0), oy = max(qy, 0)
                let d = (ox * ox + oy * oy).squareRoot() + min(max(qx, qy), 0) - rr, i = y * cols + x
                if d < part[i] { part[i] = d }
            }
        }
    }

    /// Joins the current part to the rest: the further it reaches, the rounder the corner.
    func join(_ reach: CGFloat = 34) {
        guard box.x0 <= box.x1 else { return }
        let k = Float(reach), part = part, field = field, cols = cols
        for y in box.y0...box.y1 {
            for x in box.x0...box.x1 {
                let i = y * cols + x, d = part[i]
                if d == .infinity { continue }
                let f = field[i], h = max(0, k - abs(f - d))
                field[i] = min(f, d) - h * h / (4 * k)
                part[i] = .infinity
            }
        }
        box = (0, 0, -1, -1)
    }

    /// Traces the zero line. Each crossed grid edge is one point, numbered 2 * cell for the edge to the right and + 1 for the one down.
    func path() -> Path {
        let field = field, next = next, cols = cols, rows = rows, step = step, left = left, top = top
        for x in 0..<cols { field[x] = max(field[x], 1); field[(rows - 1) * cols + x] = max(field[(rows - 1) * cols + x], 1) }
        for y in 0..<rows { field[y * cols] = max(field[y * cols], 1); field[y * cols + cols - 1] = max(field[y * cols + cols - 1], 1) } // closed at the border
        var starts: [Int32] = []
        for y in 0..<(rows - 1) {
            for x in 0..<(cols - 1) {
                let i = y * cols + x
                let a = field[i] < 0, b = field[i + 1] < 0, c = field[i + cols + 1] < 0, d = field[i + cols] < 0
                if a == b, b == c, c == d { continue }
                let up = 2 * i, right = 2 * (i + 1) + 1, down = 2 * (i + cols), side = 2 * i + 1
                func go(_ p: Int, _ q: Int) { next[p] = Int32(q); starts.append(Int32(p)) } // the liquid on the right
                switch (a, b, c, d) {
                case (true, false, false, false): go(up, side)
                case (false, true, false, false): go(right, up)
                case (false, false, true, false): go(down, right)
                case (false, false, false, true): go(side, down)
                case (true, true, false, false): go(right, side)
                case (false, true, true, false): go(down, up)
                case (false, false, true, true): go(side, right)
                case (true, false, false, true): go(up, down)
                case (true, true, true, false): go(down, side)
                case (true, true, false, true): go(right, down)
                case (true, false, true, true): go(up, right)
                case (false, true, true, true): go(side, up)
                case (true, false, true, false): go(up, side); go(down, right)
                default: go(right, up); go(side, down)
                }
            }
        }
        func point(_ e: Int32) -> CGPoint {
            let i = Int(e) / 2, x = i % cols, y = i / cols, down = e & 1 == 1
            let f = field[i], g = field[down ? i + cols : i + 1], t = CGFloat(f / (f - g))
            return CGPoint(x: left + (CGFloat(x) + (down ? 0 : t)) * step, y: top + (CGFloat(y) + (down ? t : 0)) * step)
        }
        var out = Path(), loop: [CGPoint] = []
        for s in starts where next[Int(s)] >= 0 {
            loop.removeAll(keepingCapacity: true)
            var e = s
            while next[Int(e)] >= 0 { loop.append(point(e)); let n = next[Int(e)]; next[Int(e)] = -1; e = n }
            // Points that nearly coincide say nothing about the direction of the edge.
            var line: [CGPoint] = []
            for p in loop where line.isEmpty || hypot(p.x - line[line.count - 1].x, p.y - line[line.count - 1].y) > step * 0.45 { line.append(p) }
            while line.count > 3, hypot(line[0].x - line[line.count - 1].x, line[0].y - line[line.count - 1].y) <= step * 0.45 { line.removeLast() }
            let n = line.count
            guard n > 2 else { continue }
            // A curve through every point. Rounding the corners instead would cut a little off, and differently wherever the liquid
            // is on the grid: a moving edge would shiver.
            var lean = [CGVector](repeating: .zero, count: n)
            for i in 0..<n {
                let a = line[(i + n - 1) % n], b = line[i], c = line[(i + 1) % n]
                let la = max(0.001, hypot(b.x - a.x, b.y - a.y)), lb = max(0.001, hypot(c.x - b.x, c.y - b.y))
                let x = (b.x - a.x) / la * lb + (c.x - b.x) / lb * la, y = (b.y - a.y) / la * lb + (c.y - b.y) / lb * la, l = max(0.001, hypot(x, y))
                lean[i] = CGVector(dx: x / l, dy: y / l)
            }
            out.move(to: line[0])
            for i in 0..<n {
                let k = (i + 1) % n, p = line[i], q = line[k], h = hypot(q.x - p.x, q.y - p.y) * 0.345
                out.addCurve(to: q, control1: CGPoint(x: p.x + lean[i].dx * h, y: p.y + lean[i].dy * h), control2: CGPoint(x: q.x - lean[k].dx * h, y: q.y - lean[k].dy * h))
            }
            out.closeSubpath()
        }
        return out
    }
}

/// Draws through Core Graphics, on the graphics chip. The snapshots of the window are made the same way, so they show the very edges that are on screen.
struct GlassSurface: NSViewRepresentable {
    let frame: Int // redraws when it changes
    var dark = true
    var made: ((NSView) -> Void)? = nil
    let paint: (CGContext, CGSize) -> Void

    final class Surface: NSView {
        var paint: ((CGContext, CGSize) -> Void)?
        var drawn = -1, dark = true
        override var isFlipped: Bool { true }
        override var isOpaque: Bool { false }
        override func hitTest(_ point: NSPoint) -> NSView? { nil }
        override func isAccessibilityElement() -> Bool { false }
        override func draw(_ dirty: NSRect) {
            guard let c = NSGraphicsContext.current?.cgContext else { return }
            c.setShouldAntialias(true)
            paint?(c, bounds.size)
        }
    }
    func makeNSView(context: Context) -> Surface {
        let v = Surface()
        v.wantsLayer = true
        v.layer?.drawsAsynchronously = true // on the graphics chip: at Retina size the processor needs longer than a frame
        v.layerContentsRedrawPolicy = .duringViewResize
        made?(v)
        return v
    }
    func updateNSView(_ v: Surface, context: Context) {
        v.paint = paint
        if v.drawn != frame || v.dark != dark { v.drawn = frame; v.dark = dark; v.needsDisplay = true }
    }
}

/// How glass is painted: a thin body that is brighter at the top, a band of light across it, and an edge that catches the light.
struct GlassPaint {
    let c: CGContext, size: CGSize, dark: Bool
    var shine: CGFloat = 0.32, glare: CGFloat = 1
    fileprivate static let space = CGColorSpace(name: CGColorSpace.sRGB)!
    private static func color(_ v: UInt32, _ a: CGFloat) -> CGColor { LeakColor.hex(v).withAlphaComponent(a).cgColor }

    private func gradient(_ stops: [(CGFloat, UInt32, CGFloat)], _ a: CGPoint, _ b: CGPoint) {
        guard let g = CGGradient(colorsSpace: Self.space, colors: stops.map { Self.color($0.1, $0.2) } as CFArray, locations: stops.map(\.0)) else { return }
        c.drawLinearGradient(g, start: a, end: b, options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
    }

    /// The body, inside whatever is clipped to. It depends only on the place in the window, so pieces painted side by side have no seam.
    func body(_ k: CGFloat = 1) {
        let end = CGPoint(x: 0, y: size.height)
        gradient(dark ? [(0, 0xD8CCFF, 0.22 * k), (0.5, 0xB9A6F7, 0.17 * k), (1, 0xA9B8FA, 0.19 * k)]
                      : [(0, 0xFFFFFF, 0.72 * k), (0.5, 0xFFFFFF, 0.52 * k), (1, 0xF3FBFF, 0.62 * k)], .zero, end)
        let x = size.width * (shine * 1.5 - 0.3), w = size.width * 0.17, a = min(0.6, (dark ? 0.10 : 0.34) * glare) * k, c = min(0.35, 0.12 * (glare - 1)) * k
        gradient([(0, 0x8FE6FF, 0), (0.2, 0x8FE6FF, c), (0.42, 0xFFFFFF, a), (0.5, 0xFFFFFF, a * 0.35), (0.58, 0xFFFFFF, a * 0.8), (0.8, 0xFF7ADF, c), (1, 0xFF7ADF, 0)], CGPoint(x: x, y: 0), CGPoint(x: x + w * 2, y: w))
    }

    /// The edge of a shape, on its inner side.
    func edge(_ p: CGPath, _ box: CGRect, _ k: CGFloat = 1, soft: Bool = true) {
        c.saveGState()
        c.addPath(p); c.clip()
        if soft { for (w, a) in [(CGFloat(20), CGFloat(0.035)), (12, 0.05), (6, 0.08)] {
            c.addPath(p); c.setLineWidth(w); c.setStrokeColor(Self.color(dark ? 0xCDBBFF : 0xFFFFFF, a * k * (dark ? 1 : 2.4))); c.strokePath()
        } }
        c.addPath(p); c.setLineWidth(2.6); c.replacePathWithStrokedPath(); c.clip()
        gradient(dark ? [(0, 0xFFFFFF, 0.95 * k), (0.2, 0xC9A6FF, 0.75 * k), (0.42, 0xFF6FDB, 0.70 * k), (0.62, 0x6FDCFF, 0.70 * k), (0.82, 0xB79CFF, 0.60 * k), (1, 0xFFFFFF, 0.90 * k)]
                      : [(0, 0xFFFFFF, 1 * k), (0.25, 0xFFFFFF, 0.90 * k), (0.48, 0xFF6FDB, 0.60 * k), (0.72, 0x9B7DF5, 0.60 * k), (1, 0x4FC3F0, 0.85 * k)],
                 CGPoint(x: box.minX, y: box.minY), CGPoint(x: box.minX + box.width * 0.35, y: box.maxY))
        c.restoreGState()
    }

    func piece(_ p: Path, _ k: CGFloat = 1, soft: Bool = false) {
        let path = p.cgPath
        c.saveGState(); c.addPath(path); c.clip(); body(k); c.restoreGState()
        edge(path, path.boundingBoxOfPath, k, soft: soft)
    }
}

/// The ground under the glass: night, or lavender by day, with a few large soft lights for the glass to catch.
struct LeakGround: View {
    @Environment(\.colorScheme) private var scheme

    private func light(_ v: UInt32, _ a: Double, _ x: CGFloat, _ y: CGFloat, _ r: CGFloat) -> some View {
        let c = Color(nsColor: LeakColor.hex(v))
        return RadialGradient(colors: [c.opacity(a), c.opacity(a * 0.45), c.opacity(0)], center: UnitPoint(x: x, y: y), startRadius: 0, endRadius: r)
    }
    var body: some View {
        GeometryReader { g in
            let d = max(g.size.width, g.size.height), dark = scheme == .dark
            ZStack {
                LeakColor.ground
                light(dark ? 0x7B5BE0 : 0xFFFFFF, dark ? 0.55 : 0.85, 0.94, 0.02, d * 0.62)
                light(dark ? 0x2A9FD0 : 0x9BE2FB, dark ? 0.44 : 0.80, 0.02, 1.0, d * 0.58)
                light(dark ? 0xD93BB0 : 0xFF9FE2, dark ? 0.38 : 0.72, 0.86, 1.05, d * 0.52)
                light(dark ? 0x8B6CF2 : 0xB79CFF, dark ? 0.34 : 0.55, 0.10, 0.08, d * 0.36)
            }
        }
        .accessibilityHidden(true)
    }
}

/// Draws the glass under everything else in the window: one shape for the sidebar, the bridge and the frame.
struct LeakCanvas: View {
    let engine: LeakEngine
    @ObservedObject private var ticker: LeakEngine.Ticker
    @Environment(\.colorScheme) private var scheme
    init(engine: LeakEngine) { self.engine = engine; ticker = engine.ticker }

    var body: some View {
        let dark = scheme == .dark
        GlassSurface(frame: ticker.frame, dark: dark, made: { [engine] in engine.canvas = $0 }) { [engine] ctx, size in
            let paint = GlassPaint(c: ctx, size: size, dark: dark, shine: engine.shine, glare: engine.glare), o = engine.outline
            let black = engine.look == .black
            let side = min(1, max(0, engine.side.x)), bare = black || side < 1, all = CGRect(origin: .zero, size: size)
            o.begin(size, edge: bare ? 8 : LeakGeometry.sidebar, empty: bare)
            if side < 1 {
                splinters(paint, size, 1 - side)
                if !black, side > 0.02 { o.rounded(CGRect(x: -60, y: -60, width: 60 + LeakGeometry.sidebar * side, height: size.height + 120), 4); o.join() }
            }
            frame(o)
            for r in engine.ropes { r.shape(o); o.join() }
            if black, side > 0.7 { pool(o) }
            let shape = o.path(), path = shape.cgPath
            // The outline starts a little inside the sidebar; the rest of the sidebar is a plain rectangle beside it.
            let seam: CGFloat = bare ? -20 : LeakGeometry.sidebar - 8
            if !bare { ctx.saveGState(); ctx.clip(to: CGRect(x: 0, y: 0, width: seam, height: size.height)); paint.body(); ctx.restoreGState() }
            ctx.saveGState()
            ctx.clip(to: CGRect(x: seam, y: 0, width: size.width - seam, height: size.height))
            if !shape.isEmpty { // clipping to an empty path would clip nothing
                ctx.saveGState(); ctx.addPath(path); ctx.clip(); paint.body(); ctx.restoreGState()
                paint.edge(path, all)
            }
            ctx.restoreGState()
            if !black, side >= 1 { lights(ctx, size) }
            for c in engine.chips { paint.piece(c.shape, 2.2 * max(0, 1 - c.age / Chip.life)) }
        }
        .allowsHitTesting(false)
        .accessibilityHidden(true)
    }

    /// The window without machines: broken glass all round. An installer held over it draws the pieces in. With the first machine they go.
    private func splinters(_ paint: GlassPaint, _ size: CGSize, _ k: CGFloat) {
        let t = engine.scatter.x
        for (i, s) in Shards.scattered.enumerated() {
            let far = t + (1 - k) * 0.5
            let p = CGPoint(x: size.width * (0.5 + (s.x - 0.5) * far), y: size.height * (0.5 + (s.y - 0.5) * far) + 5 * engine.drift(i))
            paint.piece(Shards.piece(p, s.r * min(1, 0.3 + 0.7 * max(0, t)), s.angle + (1 - t) * (i % 2 == 0 ? 2 : -2) + 0.05 * engine.drift(i + 3), s.corners), 1.5 * k * min(1, max(0, t * 1.4)), soft: s.r > 30)
        }
    }

    /// The glass runs round the screen both ways from where the bridge lands.
    private func frame(_ o: LeakOutline) {
        let w = min(1, engine.wrapped), screen = engine.state.geometry.screen
        if let r = engine.filled {
            o.rounded(r, min(26, min(r.width, r.height) / 2)); o.join()
            if w >= 1 { return }
        }
        guard w > 0.005, let end = engine.ropes.last(where: { $0.phase != .oozing })?.b ?? engine.ropes.last?.b else { return }
        if w >= 1 { o.rounded(screen.insetBy(dx: -12, dy: -12), 20); o.join(); return }
        let r = screen.insetBy(dx: -4, dy: -4), c: CGFloat = 14
        // Clockwise from where it lands: the corners, and the length up to each.
        var way = [CGPoint(x: r.minX, y: end.y)]
        for (center, from) in [(CGPoint(x: r.minX + c, y: r.minY + c), CGFloat.pi), (CGPoint(x: r.maxX - c, y: r.minY + c), 1.5 * .pi),
                               (CGPoint(x: r.maxX - c, y: r.maxY - c), 0), (CGPoint(x: r.minX + c, y: r.maxY - c), 0.5 * .pi)] {
            for i in 0...4 { let a = from + CGFloat(i) / 4 * .pi / 2; way.append(CGPoint(x: center.x + c * cos(a), y: center.y + c * sin(a))) }
        }
        way.append(way[0])
        var length = [CGFloat(0)]
        for i in 1..<way.count { length.append(length[i - 1] + hypot(way[i].x - way[i - 1].x, way[i].y - way[i - 1].y)) }
        let total = length[length.count - 1], arm = total * w / 2
        func at(_ d: CGFloat) -> CGPoint {
            let i = max(1, length.firstIndex { $0 >= d } ?? length.count - 1), t = (d - length[i - 1]) / max(0.001, length[i] - length[i - 1])
            return CGPoint(x: way[i - 1].x + (way[i].x - way[i - 1].x) * t, y: way[i - 1].y + (way[i].y - way[i - 1].y) * t)
        }
        let n = max(1, Int(arm / 11))
        for i in 0..<n {
            let d0 = arm * CGFloat(i) / CGFloat(n), d1 = arm * CGFloat(i + 1) / CGFloat(n)
            o.line(at(d0), at(d1), 8, 8)
            o.line(at(total - d0), at(total - d1), 8, 8)
        }
        o.join()
    }

    /// Without a sidebar of glass the selected machine lies on a piece of its own, and the bridge runs out of it: one piece, wherever
    /// the list is scrolled. At the ends of the list it is squeezed flat.
    private func pool(_ o: LeakOutline) {
        guard let (y, half) = engine.pool else { return }
        o.rounded(CGRect(x: 10, y: y - half, width: LeakGeometry.sidebar - 20, height: half * 2), min(14, half))
        if let rope = engine.ropes.last, abs(rope.a.y - y) < 1 { // not another row's, still going
            let (end, thin) = rope.neck
            o.line(CGPoint(x: LeakGeometry.sidebar - 30, y: y), end, min(half, Rope.radius), min(thin, half))
        }
        o.join(4)
    }

    /// The other running machines light up the edge of the sidebar beside their names.
    private func lights(_ c: CGContext, _ size: CGSize) {
        for (i, row) in engine.state.rows.enumerated() {
            let b = max(0, engine.bulges[row.id]?.x ?? 0), y = engine.rowY(i)
            guard b > 0.03, y > LeakGeometry.listTop + 8, y < size.height - LeakGeometry.listBottom - 12 else { continue }
            let h = 26 * min(1, b), r = CGRect(x: LeakGeometry.sidebar - 4, y: y - h / 2, width: 4, height: h)
            c.saveGState()
            c.setShadow(offset: .zero, blur: 9, color: LeakColor.hex(0xB79CFF).cgColor)
            c.setFillColor(LeakColor.hex(0xD9CBFF).withAlphaComponent(min(1, b)).cgColor)
            c.addPath(CGPath(roundedRect: r, cornerWidth: 2, cornerHeight: min(2, h / 2), transform: nil)); c.fillPath()
            c.restoreGState()
        }
    }
}

/// The chrome star: it turns when a machine starts, or under the pointer, and lands with the splinters in an empty window.
struct StarMark: View {
    let engine: LeakEngine
    @ObservedObject private var ticker: LeakEngine.Ticker
    let image: NSImage
    var lands = false
    init(engine: LeakEngine, image: NSImage, lands: Bool = false) { self.engine = engine; ticker = engine.ticker; self.image = image; self.lands = lands }
    var body: some View {
        let k = lands ? max(0, engine.scatter.x) : 1, hop = min(1, abs(engine.spin.v) / 700)
        Image(nsImage: image).resizable().scaledToFit()
            .rotationEffect(.degrees(Double(engine.spin.x) + (lands ? Double(1 - k) * -160 : 0)))
            .scaleEffect((lands ? 0.2 + 0.8 * k : 1) * (1 + 0.22 * hop))
            .onHover { if $0 { engine.nudge() } }
    }
}

/// Lies behind the list of machines and tells the engine whenever it is scrolled. SwiftUI's own reports come late, or not at all
/// while the list bounces.
struct ScrollWatch: NSViewRepresentable {
    let engine: LeakEngine
    final class Probe: NSView {
        var engine: LeakEngine?
        private var observer: NSObjectProtocol?
        override var isFlipped: Bool { true }
        override func hitTest(_ point: NSPoint) -> NSView? { nil }
        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            stop()
            guard window != nil, let clip = enclosingScrollView?.contentView else { return }
            clip.postsBoundsChangedNotifications = true
            observer = NotificationCenter.default.addObserver(forName: NSView.boundsDidChangeNotification, object: clip, queue: nil) { [weak self] _ in self?.tell() }
            DispatchQueue.main.async { [weak self] in self?.tell() }
        }
        private func tell() {
            guard let s = enclosingScrollView else { return }
            let r = convert(bounds, to: s)
            engine?.scrolled(to: s.isFlipped ? -r.minY : r.maxY - s.bounds.height)
        }
        func stop() { if let observer { NotificationCenter.default.removeObserver(observer) }; observer = nil }
        deinit { stop() }
    }
    func makeNSView(context: Context) -> Probe { let v = Probe(); v.engine = engine; return v }
    func updateNSView(_ v: Probe, context: Context) {}
}

/// Hands the engine a view of the window, for its display link and to know when it is covered, and names the window after the
/// selected machine (not shown, but the Window menu and VoiceOver use it).
struct LeakClock: NSViewRepresentable {
    let engine: LeakEngine
    let title: String
    final class Probe: NSView {
        var engine: LeakEngine?
        var title = "" { didSet { window?.title = title } }
        override func viewDidMoveToWindow() {
            DispatchQueue.main.async { [weak self] in if let self { self.window?.title = self.title } } // the window gets its first title after this
            super.viewDidMoveToWindow(); if window != nil { engine?.attach(self) } else { engine?.detach(self) }
        }
        override func hitTest(_ point: NSPoint) -> NSView? { nil }
    }
    func makeNSView(context: Context) -> Probe { let v = Probe(); v.engine = engine; v.title = title; return v }
    func updateNSView(_ v: Probe, context: Context) { if v.title != title { v.title = title } }
    static func dismantleNSView(_ v: Probe, coordinator: ()) { v.engine?.detach(v) }
}

/// A picture as it looks through ribbed glass: soft, cut into slanted ribs that each bend it, with the colours pulled apart at their
/// edges and light on one side. Made once for each picture.
enum Frost {
    private static let cache = NSCache<NSImage, NSImage>(), context = CIContext()
    static let lean: CGFloat = 0.42 // how far the ribs lean, like the band of light on the glass

    static func of(_ image: NSImage) -> NSImage? {
        if let done = cache.object(forKey: image) { return done }
        guard let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil), cg.width > 0 else { return nil }
        let w = 1280, k = CGFloat(w) / CGFloat(cg.width), h = max(1, Int(CGFloat(cg.height) * k)), full = CGRect(x: 0, y: 0, width: w, height: h)
        let small = CIImage(cgImage: cg).transformed(by: CGAffineTransform(scaleX: k, y: k))
        let soft = small.clampedToExtent().applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: 9]).applyingFilter("CIColorControls", parameters: [kCIInputSaturationKey: 1.5]).cropped(to: full)
        let space = CGColorSpaceCreateDeviceRGB(), info = CGImageAlphaInfo.noneSkipLast.rawValue
        guard let flat = context.createCGImage(soft, from: full),
              let c = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4, space: space, bitmapInfo: info),
              let d = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4, space: space, bitmapInfo: info) else { return nil }
        c.draw(flat, in: full)
        guard let from = c.data?.assumingMemoryBound(to: UInt8.self), let to = d.data?.assumingMemoryBound(to: UInt8.self) else { return nil }
        // Across a rib: where it looks (a wide piece of the picture, squeezed), and its light. The same for each rib.
        let rib = 46, bend = (0..<rib).map { i -> (at: [Int], light: Float, add: Float) in
            let u = (Float(i) + 0.5) / Float(rib) * 2 - 1, out = u * abs(u) * 74 + u * 20
            return ([Int(out * 1.16), Int(out), Int(out * 0.84)], 0.60 + 0.34 * (1 - u * u) - 0.14 * max(0, u), 62 * pow(max(0, 1 - abs(u + 0.80) * 5), 2) + 9 * max(0, -u))
        }
        for y in 0..<h {
            let slide = Int(CGFloat(y) * lean), row = y * w * 4
            for x in 0..<w {
                let b = bend[(x + slide) % rib]
                for n in 0..<3 {
                    let sx = min(w - 1, max(0, x + b.at[n]))
                    to[row + x * 4 + n] = UInt8(min(255, Float(from[row + sx * 4 + n]) * b.light + b.add))
                }
                to[row + x * 4 + 3] = 255
            }
        }
        guard let out = d.makeImage() else { return nil }
        let made = NSImage(cgImage: out, size: image.size)
        cache.setObject(made, forKey: image)
        return made
    }
}

/// What a machine shows before it has a picture of its own: the star in coloured light.
enum StarArt {
    static let picture: NSImage = {
        let w: CGFloat = 1600, h: CGFloat = 1000, space = CGColorSpaceCreateDeviceRGB()
        guard let c = CGContext(data: nil, width: Int(w), height: Int(h), bitsPerComponent: 8, bytesPerRow: 0, space: space, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return NSImage() }
        func color(_ v: UInt32, _ a: CGFloat) -> CGColor { LeakColor.hex(v).withAlphaComponent(a).cgColor }
        func glow(_ x: CGFloat, _ y: CGFloat, _ r: CGFloat, _ v: UInt32, _ a: CGFloat) {
            guard let g = CGGradient(colorsSpace: space, colors: [color(v, a), color(v, a * 0.45), color(v, 0)] as CFArray, locations: [0, 0.42, 1]) else { return }
            c.drawRadialGradient(g, startCenter: CGPoint(x: x * w, y: y * h), startRadius: 0, endCenter: CGPoint(x: x * w, y: y * h), endRadius: r * w, options: [])
        }
        c.setFillColor(color(0x1A0F3D, 1)); c.fill(CGRect(x: 0, y: 0, width: w, height: h))
        glow(0.08, 0.95, 0.55, 0x3B5BFF, 0.85); glow(0.98, 0.05, 0.60, 0xFF2FB4, 0.85); glow(0.10, 0.02, 0.45, 0x12B5D8, 0.65); glow(0.95, 0.98, 0.42, 0x8A4BFF, 0.9)
        let at = CGPoint(x: 0.665 * w, y: 0.60 * h)
        glow(0.665, 0.60, 0.46, 0xE9A6FF, 0.85)
        // Light thrown out from behind the star.
        for k in 0..<26 {
            let a = (CGFloat(k) + Shards.noise(k + 40)) / 26 * 2 * .pi, wide = 0.012 + 0.03 * Shards.noise(k + 70), far = w
            c.saveGState()
            c.move(to: at); c.addLine(to: CGPoint(x: at.x + cos(a - wide) * far, y: at.y + sin(a - wide) * far)); c.addLine(to: CGPoint(x: at.x + cos(a + wide) * far, y: at.y + sin(a + wide) * far)); c.closePath(); c.clip()
            if let g = CGGradient(colorsSpace: space, colors: [color(0xFFFFFF, 0.42), color([0xFF9BE6, 0x9BE8FF, 0xD9C6FF][k % 3], 0)] as CFArray, locations: [0, 1]) { c.drawRadialGradient(g, startCenter: at, startRadius: 0, endCenter: at, endRadius: w * (0.35 + 0.25 * Shards.noise(k + 90)), options: []) }
            c.restoreGState()
        }
        if let star = CumputeAccent.mark.cgImage(forProposedRect: nil, context: nil, hints: nil) {
            c.interpolationQuality = .high
            c.saveGState(); c.translateBy(x: at.x, y: at.y); c.rotate(by: 0.12)
            c.setShadow(offset: CGSize(width: 0, height: -18), blur: 60, color: color(0x1A0638, 0.7))
            c.draw(star, in: CGRect(x: -430, y: -430, width: 860, height: 860)); c.restoreGState()
        }
        for k in 0..<46 {
            let x = Shards.noise(k + 200) * w, y = Shards.noise(k + 300) * h, r = 3 + 13 * pow(Shards.noise(k + 400), 3), q = r * 0.16
            c.setFillColor(color(0xFFFFFF, 0.35 + 0.6 * Shards.noise(k + 500)))
            c.addLines(between: [CGPoint(x: x - r, y: y), CGPoint(x: x - q, y: y - q), CGPoint(x: x, y: y - r), CGPoint(x: x + q, y: y - q), CGPoint(x: x + r, y: y), CGPoint(x: x + q, y: y + q), CGPoint(x: x, y: y + r), CGPoint(x: x - q, y: y + q)]); c.fillPath()
        }
        return c.makeImage().map { NSImage(cgImage: $0, size: NSSize(width: w, height: h)) } ?? NSImage()
    }()
}

/// The picture's glass: the frosted pane of a stopped machine, and the pane that rises, ribbed and cut at a slant, while a system is installed.
struct LeakCover: View {
    let engine: LeakEngine
    @ObservedObject private var ticker: LeakEngine.Ticker
    let name: String
    let detail: String
    let picture: NSImage? // nil: something that moves is behind it
    let still: NSImage    // the machine's last picture, whatever it does now
    init(engine: LeakEngine, name: String, detail: String, picture: NSImage?, still: NSImage) { self.engine = engine; ticker = engine.ticker; self.name = name; self.detail = detail; self.picture = picture; self.still = still }

    private struct Wish: Equatable { let face: PaneFace?, moves: Bool }
    private var face: PaneFace? {
        guard let id = engine.state.selected, engine.state.level == nil, engine.state.panel == nil else { return nil }
        return PaneFace(id: id, name: name, detail: detail, picture: still, screen: engine.state.geometry.screen, window: engine.state.geometry.size, running: engine.state.rows.first { $0.id == id }?.running ?? false)
    }

    /// The pane's outline: its upper edge is cut at a slant.
    fileprivate struct Pane: Shape {
        let top: CGFloat
        fileprivate static func tilt(_ h: CGFloat) -> CGFloat { h * 0.035 }
        func path(in r: CGRect) -> Path {
            var p = Path()
            p.addLines([CGPoint(x: -3, y: top + Self.tilt(r.height)), CGPoint(x: r.width + 3, y: top - Self.tilt(r.height)), CGPoint(x: r.width + 3, y: r.height + 3), CGPoint(x: -3, y: r.height + 3)])
            p.closeSubpath()
            return p
        }
    }

    /// The cut edge along the top of the pane: as thick as the glass, with the light split in it.
    private static func lip(_ c: CGContext, _ size: CGSize, _ top: CGFloat, _ glare: CGFloat) {
        let tilt = Pane.tilt(size.height), a = CGPoint(x: -3, y: top + tilt), b = CGPoint(x: size.width + 3, y: top - tilt), thick = max(7, size.height * 0.022)
        func color(_ v: UInt32, _ a: CGFloat) -> CGColor { LeakColor.hex(v).withAlphaComponent(min(1, a)).cgColor }
        func band(_ from: CGFloat, _ to: CGFloat, _ colors: [CGColor], across: Bool) {
            guard let g = CGGradient(colorsSpace: GlassPaint.space, colors: colors as CFArray, locations: nil) else { return }
            c.saveGState()
            c.addLines(between: [CGPoint(x: a.x, y: a.y + from), CGPoint(x: b.x, y: b.y + from), CGPoint(x: b.x, y: b.y + to), CGPoint(x: a.x, y: a.y + to)]); c.closePath(); c.clip()
            let n = CGVector(dx: a.y - b.y, dy: b.x - a.x), len = hypot(n.dx, n.dy) // straight down through the pane
            if across { c.drawLinearGradient(g, start: a, end: b, options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]) }
            else { c.drawLinearGradient(g, start: CGPoint(x: a.x, y: a.y + from), end: CGPoint(x: a.x + n.dx / len * (to - from), y: a.y + from + n.dy / len * (to - from)), options: []) }
            c.restoreGState()
        }
        let k = min(1.5, 0.75 + 0.25 * glare)
        band(-26, 0, [color(0xC9A6FF, 0), color(0xE7C8FF, 0.38 * k)], across: false) // its glow on what is behind
        band(thick, thick + 70, [color(0xFFFFFF, 0.26 * k), color(0xC9A6FF, 0)], across: false)
        band(0, thick, [color(0xFFFFFF, 0.95), color(0xFF7ADF, 0.85), color(0xFFC46B, 0.75), color(0xFFFFFF, 0.95), color(0x7FE3FF, 0.85), color(0x8F7BFF, 0.85), color(0xFF7ADF, 0.8), color(0xFFFFFF, 0.95)], across: true)
        band(0, thick, [color(0xFFFFFF, 0.55), color(0xFFFFFF, 0), color(0x1A0638, 0.35)], across: false)
        band(-1, 0.75, [color(0xFFFFFF, 1), color(0xFFFFFF, 1)], across: true)
        band(thick - 0.5, thick + 0.75, [color(0xFFFFFF, 0.8), color(0xFFFFFF, 0.35), color(0xFFFFFF, 0.8)], across: true)
    }

    var body: some View {
        GeometryReader { geo in
            let top = geo.size.height * (1.045 - 0.70 * engine.cover), k = min(1, geo.size.width / 760), small = engine.small, pane = Pane(top: top)
            if engine.frost { FrostedPane(name: name, detail: detail, picture: still, size: geo.size) }
            else if engine.cover > 0.002 { ZStack(alignment: .topLeading) {
                Group {
                    if let soft = picture.flatMap(Frost.of) { Image(nsImage: soft).resizable().interpolation(.high).scaledToFill().frame(width: geo.size.width, height: geo.size.height) }
                    if picture == nil { Color(nsColor: LeakColor.hex(0x120E1E)).opacity(0.74) } else { // darker where the words are
                        LinearGradient(colors: [Color(nsColor: LeakColor.hex(0x120E1E)).opacity(0.62), Color(nsColor: LeakColor.hex(0x120E1E)).opacity(0.10)], startPoint: UnitPoint(x: 0.05, y: 0.75), endPoint: UnitPoint(x: 0.95, y: 0.45))
                    }
                }
                .clipShape(pane)
                GlassSurface(frame: ticker.frame) { [engine] ctx, size in
                    let paint = GlassPaint(c: ctx, size: size, dark: true, shine: engine.shine, glare: engine.glare)
                    if engine.cover > 0.002 { paint.piece(pane.path(in: CGRect(origin: .zero, size: size)), 1, soft: true); Self.lip(ctx, size, top, engine.glare) }
                }
                VStack(alignment: .leading, spacing: (small ? 4 : 10) * k) {
                    Text(name).font(.system(size: (small ? 60 : 96) * k, weight: .bold)).tracking((small ? -2.4 : -4.2) * k).lineLimit(1).minimumScaleFactor(0.35)
                    Text(detail).font(.system(size: max(13, 18 * k))).lineLimit(small ? 1 : 2).padding(.leading, small ? 2 : 4).monospacedDigit()
                }
                .foregroundStyle(LeakColor.white)
                .shadow(color: .black.opacity(0.35), radius: 8, y: 1)
                .frame(width: max(0, geo.size.width - 68 * k), alignment: .leading)
                .offset(x: 34 * k, y: top + (small ? 30 : 48) * k)
            } }
        }
        .onChange(of: face, initial: true) { _, new in if engine.manual, let new { engine.stage?.prepare(new) } }
        .task(id: Wish(face: face, moves: engine.motion != .off)) {
            guard !engine.manual, engine.motion != .off, let face else { return }
            try? await Task.sleep(for: .milliseconds(350)) // while the window is resized or machines are looked through
            if !Task.isCancelled { engine.stage?.prepare(face) }
        }
        .allowsHitTesting(false)
    }
}

/// A stopped machine in the all-black window: its picture, dark, with the name over it. While its system is installed the dark part
/// grows from below like the glass does.
struct BlackCover: View {
    let name: String
    let detail: String
    var level: Double? = nil
    var body: some View {
        GeometryReader { geo in
            let k = min(1, geo.size.width / 760)
            ZStack(alignment: .topLeading) {
                let top = level.map { geo.size.height * (0.68 - 0.58 * $0) }
                Color.black.opacity(top == nil ? 0.72 : 0.84).frame(height: geo.size.height - (top ?? 0)).offset(y: top ?? 0)
                VStack(alignment: .leading, spacing: (top == nil ? 10 : 4) * k) {
                    Text(name).font(.system(size: (top == nil ? 96 : 60) * k, weight: .bold)).tracking((top == nil ? -4.2 : -2.4) * k).lineLimit(1).minimumScaleFactor(0.35)
                    Text(detail).font(.system(size: max(13, 18 * k))).lineLimit(2).padding(.leading, 4)
                }
                .foregroundStyle(LeakColor.white)
                .frame(width: max(0, geo.size.width - 68 * k), alignment: .leading)
                .offset(x: 34 * k, y: top.map { $0 + 24 * k } ?? geo.size.height * 0.345 + 44 * k)
            }
        }
        .allowsHitTesting(false)
    }
}

/// The one filled button of the window.
struct LeakButtonStyle: ButtonStyle {
    @Environment(\.isEnabled) private var enabled
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.system(size: 16, weight: .semibold))
            .foregroundStyle(LeakColor.buttonText)
            .padding(.horizontal, 26).padding(.vertical, 11)
            .background(Capsule().fill(LeakColor.button))
            .opacity(!enabled ? 0.4 : configuration.isPressed ? 0.75 : 1)
            .contentShape(Capsule())
    }
}

/// Words on the ground, underlined under the pointer.
struct LeakTextButtonStyle: ButtonStyle {
    @Environment(\.isEnabled) private var enabled
    @State private var over = false
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.system(size: 15, weight: .medium))
            .foregroundStyle(LeakColor.text)
            .underline(over && enabled)
            .padding(.vertical, 8)
            .contentShape(Rectangle())
            .opacity(!enabled ? 0.45 : configuration.isPressed ? 0.6 : 1)
            .onHover { over = $0 }
    }
}
