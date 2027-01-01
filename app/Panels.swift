// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import AppKit
import SwiftUI

/// The panels of the main window: New machine, Settings, Snapshots, Guest Tools and Details (Screens.swift). Each is a pool of the window's liquid (LeakEngine
/// fills it) with flat controls in it, not a sheet. In the All Black look it is a dark box instead.
enum LeakPanel: Hashable {
    case new, settings(String), snapshots(String), details(String), tools(String, inserted: Bool)
    /// The machine it is about.
    var machine: String? {
        switch self {
        case .new: return nil
        case .settings(let id), .snapshots(let id), .details(let id), .tools(let id, _): return id
        }
    }
}

/// Asked before a panel is left other than by its own buttons, so that it can offer to save. It calls `go` when it is done.
final class PanelExit: ObservableObject {
    var ask: ((_ go: @escaping () -> Void) -> Void)?
    func leave(_ go: @escaping () -> Void) {
        guard let ask else { return go() }
        ask { [weak self] in self?.ask = nil; go() }
    }
}

/// The colours in a panel.
struct PanelInk: EnvironmentKey {
    let surface, text, dim, field, button, line, off, accent, drop, dropText, bad: Color
    private static func c(_ v: UInt32) -> Color { Color(nsColor: LeakColor.hex(v)) }
    static let light = PanelInk(surface: c(0xF6F3FF), text: c(0x15121D), dim: c(0x4B4260), field: Color.white.opacity(0.62), button: Color.white.opacity(0.78), line: c(0x15121D).opacity(0.13),
                                off: c(0xBDB2D8), accent: c(0x7A58EA), drop: c(0x15121D), dropText: c(0xF5F3FB), bad: c(0xB3261E))
    static let black = PanelInk(surface: c(0x0B0A0D), text: c(0xF5F3FB), dim: c(0xBDB7CC), field: Color.white.opacity(0.10), button: Color.white.opacity(0.15), line: Color.white.opacity(0.12),
                                off: Color.white.opacity(0.22), accent: c(0xB79CFF), drop: Color.white.opacity(0.10), dropText: c(0xF5F3FB), bad: c(0xFF8A80))
    static let defaultValue = light
    static func on(_ scheme: ColorScheme) -> PanelInk { scheme == .dark ? .black : .light }
}
extension EnvironmentValues {
    var panelInk: PanelInk { get { self[PanelInk.self] } set { self[PanelInk.self] = newValue } }
}

/// Puts a panel in its place and lets its content appear once the liquid has got there.
struct PanelStage<Content: View>: View {
    let engine: LeakEngine
    @ObservedObject private var ticker: LeakEngine.Ticker
    @Environment(\.colorScheme) private var scheme
    let look: DarkLook
    let box: CGRect
    let content: Content
    init(engine: LeakEngine, look: DarkLook, box: CGRect, @ViewBuilder content: () -> Content) {
        self.engine = engine; ticker = engine.ticker; self.look = look; self.box = box; self.content = content()
    }
    var body: some View {
        content
            .environment(\.panelInk, PanelInk.on(scheme))
            .environment(\.panelBox, box)
            .opacity(look == .clean ? 1 : Double(max(0, min(1, (engine.fill.x - 0.72) / 0.24))))
    }
}

private struct PanelBox: EnvironmentKey { static let defaultValue = CGRect(x: 0, y: 0, width: 700, height: 480) }
extension EnvironmentValues {
    var panelBox: CGRect { get { self[PanelBox.self] } set { self[PanelBox.self] = newValue } }
}

/// What is in a panel, and its buttons: in New machine's at the bottom of the panel, else under it like the machine's own.
struct PanelLayout<Content: View, Actions: View>: View {
    @Environment(\.panelInk) private var ink
    @Environment(\.panelBox) private var box
    @Environment(\.panelHoldsButtons) private var inside
    @Environment(\.darkLook) private var look
    @Environment(\.colorScheme) private var scheme
    @ViewBuilder let content: Content
    @ViewBuilder let actions: Actions

    var body: some View {
        ZStack(alignment: .topLeading) {
            VStack(alignment: .leading, spacing: 0) {
                content
                if inside { buttons.environment(\.colorScheme, scheme).padding(.top, 10) }
            }
            .font(.system(size: 15))
            .foregroundStyle(ink.text)
            .tint(ink.text)
            .buttonStyle(PanelButtonStyle())
            .padding(EdgeInsets(top: 26, leading: side, bottom: inside ? 18 : 14, trailing: side))
            .frame(width: box.width, height: box.height, alignment: .topLeading)
            .background { // All Black has no liquid to lie in
                if look == .clean { RoundedRectangle(cornerRadius: 20).fill(ink.surface).overlay(RoundedRectangle(cornerRadius: 20).strokeBorder(Color.white.opacity(0.14))) }
            }
            .environment(\.colorScheme, scheme)
            .offset(x: box.minX, y: box.minY)
            if !inside {
                buttons.frame(width: max(0, box.width - 12), alignment: .leading)
                    .offset(x: box.minX + 12, y: box.maxY + 40)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
        .accessibilityElement(children: .contain)
    }

    private var side: CGFloat { box.width < 560 ? 28 : 38 }
    private var buttons: some View { HStack(spacing: 24) { actions }.buttonStyle(LeakTextButtonStyle()).lineLimit(1).frame(height: 44) }
}

private struct PanelHoldsButtons: EnvironmentKey { static let defaultValue = false }
extension EnvironmentValues {
    var panelHoldsButtons: Bool { get { self[PanelHoldsButtons.self] } set { self[PanelHoldsButtons.self] = newValue } }
}

struct PanelTitle: View {
    let text: String
    init(_ text: String) { self.text = text }
    var body: some View {
        Text(text).font(.system(size: 40, weight: .bold)).tracking(-1.4).lineLimit(1).minimumScaleFactor(0.5)
            .padding(.bottom, 10)
            .accessibilityAddTraits(.isHeader)
    }
}

/// The rows of a panel. They scroll if there are more than fit.
struct PanelScroll<Content: View>: View {
    @ViewBuilder let content: Content
    var body: some View {
        ScrollView(.vertical) {
            VStack(alignment: .leading, spacing: 0) { content }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(.trailing, 14) // the scroller's
                .padding(.bottom, 8)
        }
        .scrollBounceBehavior(.basedOnSize)
        .padding(.trailing, -14)
    }
}

/// A name, perhaps with a line about it, and its control on the right.
struct PanelRow<Control: View>: View {
    let title: String
    let note: String?
    @ViewBuilder let control: Control
    @Environment(\.panelInk) private var ink
    @Environment(\.isEnabled) private var enabled
    init(_ title: String, _ note: String? = nil, @ViewBuilder control: () -> Control) { self.title = title; self.note = note; self.control = control() }
    var body: some View {
        HStack(spacing: 14) {
            VStack(alignment: .leading, spacing: 1) {
                Text(title)
                if let note, !note.isEmpty { Text(note).font(.system(size: 12.5)).foregroundStyle(ink.dim).lineLimit(2).truncationMode(.middle).fixedSize(horizontal: false, vertical: true) }
            }
            .opacity(enabled ? 1 : 0.55)
            Spacer(minLength: 8)
            control
        }
        .padding(.vertical, 5)
        .frame(minHeight: 46)
        .overlay(alignment: .bottom) { Rectangle().fill(ink.line).frame(height: 1) }
    }
}

struct PanelNote: View {
    let text: String, bad: Bool
    @Environment(\.panelInk) private var ink
    init(_ text: String, bad: Bool = false) { self.text = text; self.bad = bad }
    var body: some View {
        Text(text).font(.system(size: 13)).foregroundStyle(bad ? ink.bad : ink.dim)
            .fixedSize(horizontal: false, vertical: true)
            .padding(.vertical, 8)
    }
}

struct PanelSwitch: View {
    let title: String, note: String?
    @Binding var isOn: Bool
    init(_ title: String, _ note: String? = nil, isOn: Binding<Bool>) { self.title = title; self.note = note; _isOn = isOn }
    var body: some View {
        PanelRow(title, note) { Toggle(title, isOn: $isOn).labelsHidden().toggleStyle(PanelToggleStyle()) }
    }
}

struct PanelToggleStyle: ToggleStyle {
    @Environment(\.panelInk) private var ink
    @Environment(\.isEnabled) private var enabled
    func makeBody(configuration: Configuration) -> some View {
        Button { configuration.isOn.toggle() } label: {
            Capsule().fill(configuration.isOn ? ink.accent : ink.off)
                .overlay(alignment: configuration.isOn ? .trailing : .leading) { Circle().fill(.white).padding(3) }
                .frame(width: 44, height: 26)
                .animation(.easeOut(duration: 0.15), value: configuration.isOn)
                .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .opacity(enabled ? 1 : 0.45)
        .accessibilityRepresentation { Toggle(isOn: configuration.$isOn) { configuration.label } }
    }
}

struct PanelPicker<Value: Hashable>: View {
    let title: String
    @Binding var selection: Value
    let options: [(Value, String)]
    let width: CGFloat
    @Environment(\.panelInk) private var ink
    @Environment(\.isEnabled) private var enabled
    init(_ title: String, selection: Binding<Value>, options: [(Value, String)], width: CGFloat = 220) {
        self.title = title; _selection = selection; self.options = options; self.width = width
    }
    var body: some View {
        Menu {
            Picker(title, selection: $selection) {
                ForEach(options.indices, id: \.self) { Text(options[$0].1).tag(options[$0].0) }
            }
            .pickerStyle(.inline).labelsHidden()
        } label: {
            HStack {
                Text(options.first { $0.0 == selection }?.1 ?? "").lineLimit(1)
                Spacer(minLength: 4)
                Image(systemName: "chevron.down").font(.system(size: 10, weight: .bold))
            }
            .foregroundStyle(ink.text)
            .padding(.horizontal, 14)
            .frame(width: width, height: 34)
            .background(RoundedRectangle(cornerRadius: 8).fill(ink.field))
            .contentShape(Rectangle())
        }
        .menuStyle(.button).buttonStyle(.plain).menuIndicator(.hidden)
        .fixedSize()
        .opacity(enabled ? 1 : 0.55)
        .accessibilityLabel(title)
        .accessibilityValue(options.first { $0.0 == selection }?.1 ?? "")
    }
}

struct PanelField: View {
    let title: String
    @Binding var text: String
    let prompt: String?, secret: Bool, width: CGFloat
    @Environment(\.panelInk) private var ink
    @Environment(\.isEnabled) private var enabled
    @FocusState private var own: Bool
    private let given: FocusState<Bool>.Binding? // the panel's, if it sets the focus itself
    private var focused: Bool { given?.wrappedValue ?? own }
    init(_ title: String, text: Binding<String>, prompt: String? = nil, secret: Bool = false, width: CGFloat = 220, focus: FocusState<Bool>.Binding? = nil) {
        given = focus
        self.title = title; _text = text; self.prompt = prompt; self.secret = secret; self.width = width
    }
    var body: some View {
        Group {
            if secret { SecureField(title, text: $text, prompt: prompt.map { Text($0).foregroundStyle(ink.dim) }) }
            else { TextField(title, text: $text, prompt: prompt.map { Text($0).foregroundStyle(ink.dim) }) }
        }
        .labelsHidden()
        .textFieldStyle(.plain)
        .multilineTextAlignment(.leading)
        .focused(given ?? $own)
        .padding(.horizontal, width < 100 ? 10 : 14)
        .frame(width: width, height: 34)
        .background(RoundedRectangle(cornerRadius: 8).fill(ink.field))
        .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(ink.accent, lineWidth: focused ? 2 : 0))
        .opacity(enabled ? 1 : 0.55)
        .accessibilityLabel(title)
    }
}

struct PanelButtonStyle: ButtonStyle {
    @Environment(\.panelInk) private var ink
    @Environment(\.isEnabled) private var enabled
    func makeBody(configuration: Configuration) -> some View {
        configuration.label.font(.system(size: 14)).lineLimit(1).fixedSize()
            .foregroundStyle(ink.text)
            .padding(.horizontal, 12).padding(.vertical, 6)
            .background(RoundedRectangle(cornerRadius: 8).fill(ink.button))
            .opacity(!enabled ? 0.45 : configuration.isPressed ? 0.7 : 1)
            .contentShape(Rectangle())
    }
}

/// What to do in the machine with the Guest Tools disc, which is in the drive now (inserted) or from the next start.
struct GuestToolsPanel: View {
    let os: String
    let inserted: Bool
    let close: () -> Void
    @Environment(\.panelInk) private var ink

    var body: some View {
        let steps = GuestToolsSteps(os: os, disc: "")
        PanelLayout {
            PanelTitle("Guest Tools")
            PanelScroll {
                VStack(alignment: .leading, spacing: 14) {
                    Text("Copy and paste, drag and drop, shared folders and a screen that follows the window.")
                    Text(inserted ? "The disc will be in the drive in a few seconds." : "The disc is in the drive the next time the machine starts.").fontWeight(.bold)
                    ForEach(Array(steps.steps.enumerated()), id: \.offset) { i, step in
                        HStack(alignment: .firstTextBaseline, spacing: 8) { if steps.steps.count > 1 { Text("\(i + 1).").monospacedDigit() }; Text(step) }
                    }
                    // No copy button: the clipboard only reaches the machine once the tools are in.
                    if let c = steps.commands {
                        Text(c).font(.system(size: 17, design: .monospaced)).textSelection(.enabled)
                            .padding(14).frame(maxWidth: .infinity, alignment: .leading)
                            .background(RoundedRectangle(cornerRadius: 10).fill(ink.field))
                    }
                    if let n = steps.note { Text(n).font(.system(size: 14)).foregroundStyle(ink.dim) }
                }
                .font(.system(size: 17))
                .fixedSize(horizontal: false, vertical: true)
            }
        } actions: {
            Button("Done", action: close).buttonStyle(LeakButtonStyle()).keyboardShortcut(.defaultAction)
            Button("", action: close).keyboardShortcut(.cancelAction).frame(width: 0).opacity(0).accessibilityHidden(true)
        }
    }
}

/// A machine's snapshots, newest first, on a thread of drops.
struct SnapshotsPanel: View {
    let machine: Machine
    @ObservedObject var manager: MachineManager
    @ObservedObject var exit: PanelExit
    let close: () -> Void
    @Environment(\.panelInk) private var ink
    @State private var snapshots: [Snapshot] = []
    @State private var restoring: Snapshot?
    @State private var deleting: Snapshot?
    @State private var naming = false
    @State private var name = ""
    @State private var working = false
    @State private var errorMessage: String?
    @FocusState private var nameFocused: Bool

    private var running: Bool { manager.isRunning(machine) }
    private var locked: Bool { running || working || manager.isBusy(machine) }
    private var named: Bool { !name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty }

    var body: some View {
        PanelLayout {
            PanelTitle("Snapshots")
            if let errorMessage { PanelNote(errorMessage, bad: true) }
            PanelScroll {
                if naming {
                    PanelRow("Name", "Instant, and takes no space until the disk changes.") {
                        PanelField("Name", text: $name, focus: $nameFocused).onAppear { nameFocused = true }.onSubmit { if named, !locked { take() } }
                    }
                    .padding(.bottom, 10)
                }
                if snapshots.isEmpty, !naming {
                    Text("No snapshots yet.")
                    PanelNote("A snapshot keeps the machine's disk as it is now, so that you can come back to it. It is instant and takes no space until the disk changes.")
                }
                ForEach(Array(snapshots.enumerated()), id: \.element.id) { i, snapshot in row(snapshot, first: i == 0, last: i == snapshots.count - 1) }
            }
        } actions: {
            if naming {
                Button("Take snapshot") { take() }.buttonStyle(LeakButtonStyle()).keyboardShortcut(.defaultAction).disabled(locked || !named)
                Button("Cancel") { naming = false; name = "" }.keyboardShortcut(.cancelAction).disabled(working)
            } else {
                Button("Take snapshot") { errorMessage = nil; naming = true }.buttonStyle(LeakButtonStyle()).disabled(locked)
                Button("Done") { exit.ask = nil; close() }.keyboardShortcut(.cancelAction).disabled(working)
            }
            if working { ProgressView().controlSize(.small) }
            else if running { Text("Stop \(machine.name) to change these.").font(.system(size: 14)).foregroundStyle(LeakColor.dim) }
        }
        .onAppear {
            reload()
            exit.ask = { go in if !working { go() } } // it stays until the snapshot is done, and says if that failed
        }
        .alert("Restore snapshot?", isPresented: Binding(get: { restoring != nil }, set: { if !$0 { restoring = nil } }), presenting: restoring) { snapshot in
            Button("Restore") { working = true; manager.restoreSnapshot(machine: machine, snapshot: snapshot, completion: finish) }
            Button("Cancel", role: .cancel) { restoring = nil }
        } message: { snapshot in
            Text("The current disk will be replaced with snapshot \"\(snapshot.name)\". The current disk is first saved as an automatic snapshot. Any suspended state will be discarded.")
        }
        .alert("Delete snapshot?", isPresented: Binding(get: { deleting != nil }, set: { if !$0 { deleting = nil } }), presenting: deleting) { snapshot in
            Button("Delete", role: .destructive) { working = true; manager.deleteSnapshot(machine: machine, snapshot: snapshot, completion: finish) }
            Button("Cancel", role: .cancel) { deleting = nil }
        } message: { snapshot in
            Text("Snapshot \"\(snapshot.name)\" with its disk.img and vars.fd will be deleted.")
        }
    }

    private func row(_ snapshot: Snapshot, first: Bool, last: Bool) -> some View {
        HStack(spacing: 10) {
            ZStack {
                Rectangle().fill(ink.text).frame(width: 5).padding(.top, first ? 32 : 0).padding(.bottom, last ? 32 : 0)
                DropShape().fill(first ? ink.accent : ink.text).frame(width: 20, height: 29)
            }
            .frame(width: 34, height: 62)
            .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 1) {
                Text(snapshot.name).fontWeight(.semibold).lineLimit(1)
                Text(snapshot.date.formatted(date: .abbreviated, time: .shortened)).font(.system(size: 13)).foregroundStyle(ink.dim)
            }
            Spacer(minLength: 8)
            Button("Restore") { restoring = snapshot }.disabled(locked).accessibilityLabel("Restore \(snapshot.name)")
            Button("Delete") { deleting = snapshot }.disabled(locked).accessibilityLabel("Delete \(snapshot.name)")
        }
        .frame(height: 62)
    }

    private func reload() { snapshots = manager.snapshots(for: machine).sorted { $0.date > $1.date } }

    private func take() {
        working = true
        errorMessage = nil
        manager.takeSnapshot(machine: machine, name: name) { result in
            if case .success = result { naming = false; name = "" }
            finish(result)
        }
    }

    private func finish(_ result: Result<Void, Error>) {
        working = false
        errorMessage = nil
        if case .failure(let error) = result { errorMessage = error.localizedDescription }
        reload()
    }
}

/// A drop, point up.
struct DropShape: Shape {
    func path(in r: CGRect) -> Path {
        func at(_ x: CGFloat, _ y: CGFloat) -> CGPoint { CGPoint(x: r.minX + x * r.width / 20, y: r.minY + y * r.height / 29) }
        var p = Path()
        p.move(to: at(10, 0))
        p.addCurve(to: at(20, 19), control1: at(11, 8), control2: at(20, 12))
        p.addCurve(to: at(10, 29), control1: at(20, 25), control2: at(15.5, 29))
        p.addCurve(to: at(0, 19), control1: at(4.5, 29), control2: at(0, 25))
        p.addCurve(to: at(10, 0), control1: at(0, 12), control2: at(9, 8))
        p.closeSubpath()
        return p
    }
}

/// A machine's settings. Discs and shared folders change while it runs; everything else waits for Save.
struct SettingsPanel: View {
    let machine: Machine
    @ObservedObject var manager: MachineManager
    @ObservedObject var exit: PanelExit
    let close: () -> Void
    @Environment(\.panelInk) private var ink
    @State private var draft: MachineSettings
    @State private var original: MachineSettings // to know whether there is anything to save
    @State private var leaving: (() -> Void)?
    @State private var removingShare = false
    @State private var errorMessage: String?
    @State private var mainDiskSize: UInt64?
    private enum DiskEdit { case grow, blank }
    @State private var editing: DiskEdit? // a disk is being changed under its row, and has Return and Escape
    @State private var editorWorking = false
    @State private var createdExtraDisks: [URL] = []
    @State private var pane: SettingsPane
    @State private var micDenied = false

    init(machine: Machine, manager: MachineManager, exit: PanelExit, initialPane: SettingsPane = .general, close: @escaping () -> Void) {
        self.machine = machine
        self.manager = manager
        self.exit = exit
        self.close = close
        var initial = machine.settings.normalized()
        if machine.isAppSupport, initial.name?.isEmpty ?? true { initial.name = machine.name }
        _draft = State(initialValue: initial)
        _original = State(initialValue: initial)
        _pane = State(initialValue: initialPane)
    }

    private var displayOptions: [String] {
        var opts = ["800x600", "1024x768", "1280x800", "1440x900", "1600x900", "1920x1080", "2560x1600"]
        if !opts.contains(draft.display) { opts.insert(draft.display, at: 0) }
        return opts
    }

    private var running: Bool { manager.isRunning(machine) }

    @State private var memoryText = ""
    @FocusState private var memoryFieldFocused: Bool
    private var coresValue: Binding<Double> {
        Binding(get: { Double(draft.cores) }, set: { draft.cores = Int($0.rounded()) })
    }
    private var additionalCoresValue: Binding<Bool> {
        Binding(get: { draft.allowAdditionalCores }, set: { enabled in
            draft.allowAdditionalCores = enabled
            draft.cores = min(draft.maximumCores, draft.cores)
        })
    }
    private var memorySlider: Binding<Double> { // GB, snapping to 512 MB; writes the same draft.memory (MB) as before
        Binding(get: { Double(draft.memory) / 1024 }, set: { draft.memory = clampMemoryMB(Int(($0 * 2).rounded()) * 512) })
    }
    private func clampMemoryMB(_ mb: Int) -> Int { min(Host.maxMemoryMB, max(2048, mb)) } // 2 GB floor, as MachineSettings.normalized()
    private func memoryString(_ mb: Int) -> String {
        let gb = Double(mb) / 1024
        return gb == gb.rounded() ? String(Int(gb)) : String(format: "%.1f", gb)
    }
    private func commitMemoryText() { // typed GB like 6, 6.5 or 12: rounded to 512 MB and clamped to what superfast allows
        let typed = memoryText.replacingOccurrences(of: ",", with: ".").trimmingCharacters(in: .whitespaces)
        if let gb = Double(typed.lowercased().replacingOccurrences(of: "gb", with: "").trimmingCharacters(in: .whitespaces)), gb > 0 {
            draft.memory = clampMemoryMB(Int((gb * 2).rounded()) * 512)
        }
        memoryText = memoryString(draft.memory)
    }
    private var nameText: Binding<String> {
        Binding(get: { draft.name ?? machine.name }, set: { draft.name = $0.isEmpty ? nil : $0 })
    }
    private var liveMachine: Machine { manager.machines.first(where: { $0.id == machine.id }) ?? machine }
    private var suspended: Bool { liveMachine.settings.suspended == true && !running }
    private var refreshOptions: [Int] {
        var opts = [30, 60, 75, 90, 120, 144, 165, 240]
        if !opts.contains(draft.hz) { opts.append(draft.hz); opts.sort() }
        return opts
    }
    private var screenOptions: [Int] {
        var opts = Array(1...max(1, NSScreen.screens.count))
        if !opts.contains(draft.fullscreenScreen) { opts.append(draft.fullscreenScreen); opts.sort() }
        return opts
    }
    private var releaseOptions: [String] {
        var opts = ["ctrl+opt", "ctrl+cmd", "opt+cmd", "ctrl+shift"]
        if !opts.contains(draft.release) { opts.insert(draft.release, at: 0) }
        return opts
    }
    private var isXP: Bool { MachineStore.isXP(draft.os ?? "") } // one disk, one CD drive, no USB and no suspend
    private var extraFull: Bool { draft.disk2 != nil && draft.disk3 != nil }
    private var diskControlsDisabled: Bool { running || suspended || manager.isBusy(machine) }
    private var mainDiskURL: URL { manager.store.diskURL(folder: machine.folder) }
    private var locked: Bool { running || suspended } // hardware: not while it runs, and not between suspend and resume

    @ViewBuilder private var generalPane: some View {
        PanelRow("Name") { PanelField("Name", text: nameText) }
            .disabled(!machine.isAppSupport || running) // win/ and win11/ keep their fixed names
        PanelRow("Cores") {
            VStack(alignment: .trailing, spacing: 6) {
                HStack {
                    if draft.maximumCores > 1 {
                        Slider(value: coresValue, in: 1...Double(draft.maximumCores), step: 1).frame(width: 200).accessibilityLabel("Cores")
                    }
                    Text("\(draft.cores)").monospacedDigit().frame(width: 58, alignment: .trailing)
                }
                if Host.coreLimit(allowAdditionalCores: true) > Host.performanceCores || draft.allowAdditionalCores {
                    HStack(spacing: 6) {
                        Toggle("Allow more cores (experimental)", isOn: additionalCoresValue)
                            .toggleStyle(.checkbox)
                            .font(.system(size: 12.5))
                            .help(Host.coreLimitHelp)
                        Image(systemName: "info.circle")
                            .help(Host.coreLimitHelp)
                            .accessibilityLabel(Host.coreLimitHelp)
                    }
                }
            }
        }
        .help(Host.coreLimitHelp)
        .disabled(locked)
        PanelRow("Memory", Double(draft.memory) > Double(Host.physicalMemoryMB) * 0.6 ? "That leaves \(gbText(max(0, Host.physicalMemoryMB - draft.memory))) for macOS and your other apps." : nil) {
            Slider(value: memorySlider, in: 2...max(2, Double(Host.maxMemoryMB) / 1024)).frame(width: 200).accessibilityLabel("Memory") // snaps in the binding: no tick row
            HStack(spacing: 4) {
                TextField("Memory in GB", text: $memoryText).labelsHidden().textFieldStyle(.plain)
                    .multilineTextAlignment(.trailing)
                    .onSubmit(commitMemoryText)
                    .focused($memoryFieldFocused)
                    .onChange(of: memoryFieldFocused) { _, focused in if !focused { commitMemoryText() } }
                Text("GB")
            }
            .frame(width: 58)
        }
        .disabled(locked)
        .onAppear { memoryText = memoryString(draft.memory) }
        .onChange(of: draft.memory) { _, mb in if !memoryFieldFocused { memoryText = memoryString(mb) } }
        PanelSwitch("Use less memory", "For Macs with little memory. Programs can start more slowly.", isOn: $draft.lowMemory).disabled(running)
        PanelSwitch("Sound", isOn: $draft.sound).disabled(locked)
        PanelSwitch("Microphone", "Lets programs in the machine record from your Mac's microphone. "
                        + (MachineStore.isHaiku(draft.os ?? "") ? "Haiku keeps it on all the time and needs its guest tools." : "It is only on while one is recording."),
                    isOn: isXP ? .constant(false) : $draft.microphone)
            .disabled(locked || !draft.sound || isXP)
            .onChange(of: draft.microphone) { _, on in
                if on {
                    AVCaptureDevice.requestAccess(for: .audio) { granted in
                        DispatchQueue.main.async { micDenied = !granted }
                    }
                } else {
                    micDenied = false
                }
            }
        if micDenied && draft.microphone && draft.sound && !isXP {
            PanelNote("Microphone access is off. Allow Essplode under System Settings > Privacy & Security > Microphone.", bad: true)
        }
        PanelRow("Battery saver: limit CPU") {
            PanelPicker("Battery saver: limit CPU", selection: $draft.cpuLimit,
                        options: ([100, 75, 50] + ([100, 75, 50].contains(draft.cpuLimit) ? [] : [draft.cpuLimit])).map { ($0, $0 == 100 ? "Off" : "\($0)%") })
        }
        .disabled(running)
        PanelSwitch("Only on battery", isOn: $draft.onlyOnBattery).disabled(running || draft.cpuLimit == 100)
            .help("Use the CPU limit only when the Mac is running on battery power; checked when the machine starts.")
    }

    @ViewBuilder private var displayPane: some View {
        PanelRow("Display size") { PanelPicker("Display size", selection: $draft.display, options: displayOptions.map { ($0, $0) }) }
        PanelRow("Refresh rate") { PanelPicker("Refresh rate", selection: $draft.hz, options: refreshOptions.map { ($0, "\($0) Hz") }) }
        PanelSwitch("Retina resolution", isOn: $draft.retina)
        PanelSwitch("Integer scaling", "Keeps pixels sharp. The picture may not fill the window.", isOn: $draft.integerScale)
        PanelSwitch("Disk activity light in the window", isOn: $draft.diskLight)
        PanelSwitch("Full screen at start", isOn: $draft.fullscreen)
        PanelRow("Full screen on") {
            PanelPicker("Full screen on", selection: $draft.fullscreenScreen,
                        options: screenOptions.map { ($0, $0 == 1 && NSScreen.screens.count > 1 ? "Screen 1 (main)" : "Screen \($0)") })
        }
        .disabled(!draft.fullscreen)
    }

    @ViewBuilder private var storagePane: some View {
        ForEach(isXP ? 0..<1 : MachineManager.cdDrives.indices, id: \.self) { i in driveRow(i) }
        if running { PanelNote("A drive that was empty when \(machine.name) started gets its disc at the next start.") }
        PanelRow("Main disk", mainDiskSize.map { diskSizeText($0) } ?? "") {
            Button("Grow…") { editing = .grow }.disabled(diskControlsDisabled || mainDiskSize == nil || editing != nil)
        }
        .help(mainDiskURL.path)
        if editing == .grow, let have = mainDiskSize {
            let bigger = max(32, (have >> 30) * 2)
            DiskEditor(title: "New size", note: machineIsWindows(machine) ? "The extra space is unallocated until you extend the partition in Windows Disk Management." : "The extra space is unallocated until you extend the partition inside the machine.",
                       action: "Grow", prompt: "\(bigger)G", warning: "The disk grows at once. This cannot be undone, not even with Cancel in Settings.",
                       valid: { $0 > have }, hint: "Enter a size larger than \(diskSizeText(have)), such as \(bigger)G.", working: $editorWorking,
                       go: { size, failed in
                           editorWorking = true
                           manager.growDisk(machine: machine, size: size) { result in
                               editorWorking = false
                               switch result {
                               case .success(let now): mainDiskSize = now; editing = nil
                               case .failure(let error): failed(error.localizedDescription)
                               }
                           }
                       }, cancel: { editing = nil }, size: "")
        }
        if !isXP {
            PanelRow("Extra disks", "Up to two. Removing one keeps its file.") {
                Button("New Blank…") { editing = .blank }.disabled(diskControlsDisabled || extraFull || editing != nil)
                Button("Choose Image…") { chooseExtraDisk() }.disabled(diskControlsDisabled || extraFull)
            }
            if editing == .blank {
                DiskEditor(title: "New blank disk", note: "It is made in the machine's folder and attached when the machine starts.", action: "Add", prompt: "64G",
                           valid: { _ in true }, hint: "Enter a size such as 64G, 128G or 256G.", working: $editorWorking,
                           go: { size, failed in
                               do { addCreatedDisk(try manager.addExtraDisk(machine: machine, size: size)); editing = nil } catch { failed(error.localizedDescription) }
                           }, cancel: { editing = nil }, size: "64G")
            }
            ForEach([2, 3], id: \.self) { slot in
                if let path = slot == 2 ? draft.disk2 : draft.disk3 {
                    PanelRow("Extra disk \(slot - 1)", path) {
                        Button("Remove") { removeExtraDisk(slot: slot) }.disabled(diskControlsDisabled)
                    }
                }
            }
        }
    }

    @ViewBuilder private var networkPane: some View {
        PanelRow("Network") {
            PanelPicker("Network", selection: $draft.networkMode,
                        options: ([.nat, .off] + (draft.networkMode == .bridged ? [.bridged] : [])).map { ($0, $0.label) })
        }
        PanelRow("Port forwarding", draft.portForwards.isEmpty ? "None. Forwards ports on this Mac to the machine, up to 16." : "From a port on this Mac to one in the machine, up to 16.") {
            Button("Add") { draft.portForwards.append(PortForward(proto: "tcp", host: 8080, guest: 80)) }
                .disabled(draft.portForwards.count >= 16)
        }
        .disabled(!draft.network)
        ForEach($draft.portForwards) { $rule in
            let id = rule.id
            HStack(spacing: 10) {
                PanelPicker("Protocol", selection: $rule.proto, options: [("tcp", "TCP"), ("udp", "UDP")], width: 84)
                Text("Mac")
                PanelField("Port on the Mac", text: portText($rule.host), width: 76)
                Text("to machine")
                PanelField("Port in the machine", text: portText($rule.guest), width: 76)
                Spacer(minLength: 0)
                Button("Remove") { draft.portForwards.removeAll { $0.id == id } }
            }
            .frame(minHeight: 44)
            .disabled(!draft.network)
        }
    }

    @ViewBuilder private var sharingPane: some View {
        PanelSwitch("Share clipboard", isOn: $draft.shareClipboard).disabled(running)
        PanelSwitch("Drag and drop", isOn: $draft.shareDrop).disabled(running)
        PanelSwitch("USB and game controllers", "Controllers connected to the Mac work as Xbox 360 controllers.", isOn: isXP ? .constant(false) : $draft.usb)
            .disabled(locked || isXP)
            .help("Experimental: other USB devices can be chosen under Devices > USB Devices in the machine's window, but not for Windows 7 and Vista. The machine gets raw access to them, and macOS does not hand over the ones it uses itself, such as USB sticks: share those as a folder.")
        PanelRow("Shared folders", running ? "Changes apply now, while \(machine.name) runs." : shownShares.isEmpty ? "None" : nil) {
            Button("Add Folder…") { chooseSharedFolders() }
        }
        ForEach(Array(shownShares.enumerated()), id: \.offset) { index, path in
            PanelRow(URL(fileURLWithPath: path).lastPathComponent, path) {
                Button("Remove") { removeShare(index) }.disabled(removingShare)
            }
        }
    }

    @ViewBuilder private var startupPane: some View {
        PanelSwitch("Start this machine when I log in", isOn: $draft.startAtLogin)
        PanelSwitch("Suspend on quit", "When Essplode quits while this machine runs.", isOn: isXP ? .constant(false) : $draft.suspendOnQuit).disabled(isXP)
        PanelRow("Keyboard") { PanelPicker("Keyboard", selection: $draft.keys, options: [("mac", "Mac shortcuts"), ("pc", "PC keys")]) }
        PanelRow("Release the pointer with") {
            PanelPicker("Release the pointer with", selection: $draft.release, options: releaseOptions.map { ($0, releaseLabel($0)) })
        }
        PanelSwitch("Capture mouse and keyboard automatically", "A click takes them when the machine hides its pointer, as games do.", isOn: $draft.autoCapture)
            .help("Off: use Capture Mouse and Keyboard in the machine's menu instead.")
    }

    @ViewBuilder
    private var paneContent: some View {
        switch pane { // discs and shared folders change live; the rest waits until the machine is off
        case .general: generalPane
        case .display: Group { displayPane }.disabled(locked)
        case .storage: storagePane
        case .network: Group { networkPane }.disabled(locked)
        case .sharing: sharingPane
        case .startup: Group { startupPane }.disabled(running)
        }
    }

    private func tabs(_ gap: CGFloat) -> some View {
        HStack(spacing: gap) {
            ForEach(SettingsPane.allCases) { item in
                Button { pane = item } label: {
                    Text(item.title).fontWeight(item == pane ? .bold : .regular)
                        .padding(.vertical, 5)
                        .overlay(alignment: .bottom) { Rectangle().fill(item == pane ? ink.text : .clear).frame(height: 3) }
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(item == pane ? .isSelected : [])
            }
        }
        .lineLimit(1)
        .fixedSize()
    }

    private var hint: String? {
        if running { return pane == .storage || pane == .sharing ? "The rest changes when \(machine.name) is off." : "Stop \(machine.name) to change these." }
        return suspended ? "Hardware stays as it is until \(machine.name) is resumed." : nil
    }

    var body: some View {
        PanelLayout {
            PanelTitle(machine.name)
            ViewThatFits(in: .horizontal) { tabs(22); tabs(12) }.padding(.bottom, 6)
            if let errorMessage { PanelNote(errorMessage, bad: true) }
            PanelScroll { paneContent }.id(pane)
        } actions: {
            Button("Save") { save() }.buttonStyle(LeakButtonStyle()).keyboardShortcut(editing == nil ? .defaultAction : nil).disabled(running || editorWorking || manager.isBusy(machine))
            Button(running ? "Done" : "Cancel") { cancel() }.keyboardShortcut(editing == nil ? .cancelAction : nil).disabled(editorWorking)
            if let hint { Text(hint).font(.system(size: 14)).foregroundStyle(LeakColor.dim) }
        }
        .onAppear {
            refreshDiskSize()
            if draft.microphone && draft.sound && !isXP {
                let status = AVCaptureDevice.authorizationStatus(for: .audio)
                micDenied = status == .denied || status == .restricted
            }
            exit.ask = { go in
                guard !editorWorking else { return } // the disk is growing
                commitMemoryText() // the field may still have focus
                if running || draft == original { discard(); go() } else { leaving = go }
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            if AVCaptureDevice.authorizationStatus(for: .audio) == .authorized { micDenied = false } // allowed in System Settings meanwhile
        }
        .onChange(of: pane) { _, _ in commitMemoryText(); if !editorWorking { editing = nil } }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.willTerminateNotification)) { _ in discard() }
        .onChange(of: running) { _, now in
            if !editorWorking { editing = nil }
            guard !now else { // started from the menu: it runs with what was saved, so show that
                discard()
                draft = liveMachine.settings.normalized()
                original = draft
                memoryText = memoryString(draft.memory)
                return
            }
            // it stopped while open (any pane): take the shares and discs it changed live, so Save keeps them
            let live = liveMachine.settings
            for key in MachineManager.cdDrives.map(\.key) { draft[keyPath: key] = live[keyPath: key]; original[keyPath: key] = live[keyPath: key] }
            draft.shares = live.shares; original.shares = live.shares
        }
        .alert("Save the changes to \(machine.name)?", isPresented: Binding(get: { leaving != nil }, set: { if !$0 { leaving = nil } }), presenting: leaving) { go in
            Button("Save") { if store() { go() } }
            Button("Don't Save", role: .destructive) { discard(); go() }
            Button("Cancel", role: .cancel) {}
        }
    }

    private func refreshDiskSize() {
        let folder = machine.folder, store = manager.store
        DispatchQueue.global(qos: .userInitiated).async {
            let size = store.mainDiskSize(folder: folder)
            DispatchQueue.main.async { mainDiskSize = size }
        }
    }

    private func addCreatedDisk(_ url: URL) {
        if draft.disk2 == nil {
            draft.disk2 = url.path
        } else if draft.disk3 == nil {
            draft.disk3 = url.path
        } else {
            try? FileManager.default.removeItem(at: url)
            return
        }
        createdExtraDisks.append(url)
        errorMessage = nil
    }

    private func removeExtraDisk(slot: Int) {
        if slot == 2 {
            draft.disk2 = draft.disk3
            draft.disk3 = nil
        } else {
            draft.disk3 = nil
        }
    }

    private func chooseExtraDisk() {
        errorMessage = nil
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.prompt = "Add"
        panel.message = "Choose an existing disk image to attach as an extra disk."
        if panel.runModal() == .OK, let url = panel.url {
            if let problem = MachineStore.diskProblem(url) { errorMessage = problem; return }
            let path = url.standardizedFileURL.path
            let main = mainDiskURL.standardizedFileURL.path
            let attached = [draft.disk2, draft.disk3].compactMap { raw in
                raw.map { manager.store.resolveInputPath($0, folder: machine.folder).standardizedFileURL.path }
            }
            if path == main || attached.contains(path) {
                errorMessage = "That image is already attached to this machine."
                return
            }
            if draft.disk2 == nil {
                draft.disk2 = path
            } else if draft.disk3 == nil {
                draft.disk3 = path
            }
        }
    }

    @State private var dropTarget: Int?
    private func driveRow(_ i: Int) -> some View {
        let key = MachineManager.cdDrives[i].key
        let path = draft[keyPath: key]
        return PanelRow(MachineManager.cdDrives[i].title, path.map { URL(fileURLWithPath: $0).lastPathComponent } ?? (dropTarget == i ? "Drop to insert" : "Empty. Drop an .iso here.")) {
            if path != nil { Button("Eject") { setDrive(i, nil) } }
            Button("Choose ISO…") { chooseDrive(i) }
        }
        .help(path ?? "")
        .background(RoundedRectangle(cornerRadius: 8).fill(dropTarget == i ? ink.field : .clear).padding(.horizontal, -10))
        .onDrop(of: [.fileURL], isTargeted: Binding(get: { dropTarget == i }, set: { dropTarget = $0 ? i : (dropTarget == i ? nil : dropTarget) })) { providers in
            guard !suspended, let p = providers.first else { return false }
            _ = p.loadObject(ofClass: URL.self) { url, _ in
                guard let url, url.isFileURL else { return }
                DispatchQueue.main.async { setDrive(i, url.path) }
            }
            return true
        }
        .disabled(suspended)
    }
    private func chooseDrive(_ i: Int) {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.prompt = running ? "Insert" : "Choose"
        panel.allowedContentTypes = discTypes
        if let cd = draft[keyPath: MachineManager.cdDrives[i].key] { panel.directoryURL = URL(fileURLWithPath: cd).deletingLastPathComponent() }
        if panel.runModal() == .OK, let url = panel.url { setDrive(i, url.path) }
    }
    /// Running: the disc goes in now and is saved (Save stays off while running). Stopped: it waits for Save like every setting.
    private func setDrive(_ i: Int, _ path: String?) {
        guard !suspended else { return }
        errorMessage = nil
        if let path, let problem = MachineStore.discProblem(URL(fileURLWithPath: path)) { errorMessage = problem; return }
        if running {
            do { try manager.setDrive(machine: machine, drive: i, path: path) } catch { errorMessage = error.localizedDescription; return }
        }
        draft[keyPath: MachineManager.cdDrives[i].key] = path
    }

    /// Running: the live list the emulator keeps in machine.json. Stopped: the draft.
    private var shownShares: [String] {
        running ? (manager.machines.first(where: { $0.id == machine.id })?.settings.shares ?? draft.shares) : draft.shares
    }

    private func removeShare(_ index: Int) {
        guard running else { draft.shares.remove(at: index); return }
        guard shownShares.indices.contains(index) else { return }
        removingShare = true
        manager.removeShareLive(machine: machine, path: shownShares[index]) { error in
            removingShare = false
            if let error { showErrorAlert(error) }
        }
    }

    private func chooseSharedFolders() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = true
        panel.canCreateDirectories = true
        panel.prompt = "Add"
        if let share = draft.shares.last { panel.directoryURL = URL(fileURLWithPath: share, isDirectory: true) }
        if panel.runModal() == .OK {
            if let invalid = panel.urls.first(where: { $0.path.contains(":") }) {
                showErrorAlert(EssplodeError.message("Shared folder paths cannot contain a colon. Rename the folder or choose another path.\n\(invalid.path)"))
                return
            }
            for url in panel.urls where !shownShares.contains(url.path) {
                if running {
                    do { try manager.addShareLive(machine: machine, path: url.path) } catch { showErrorAlert(error); return }
                } else {
                    draft.shares.append(url.path)
                }
            }
        }
    }

    /// Forgets what was not saved, with the blank disks made for it.
    private func discard() {
        for url in createdExtraDisks { try? FileManager.default.removeItem(at: url) }
        createdExtraDisks.removeAll()
    }

    private func cancel() {
        discard()
        exit.ask = nil
        close()
    }

    private func portText(_ value: Binding<Int>) -> Binding<String> {
        Binding(get: { value.wrappedValue == 0 ? "" : String(value.wrappedValue) },
                set: { value.wrappedValue = Int($0.trimmingCharacters(in: .whitespaces)) ?? 0 })
    }

    private func save() {
        if store() { exit.ask = nil; close() }
    }

    /// False if something is wrong; the panel then says what.
    private func store() -> Bool {
        commitMemoryText() // Save while the field still has focus: keep what was typed
        if PortForward.normalizedList(draft.portForwards).count != draft.portForwards.count {
            errorMessage = "Port forwarding needs host and guest ports from 1 to 65535, no duplicate host port for the same protocol, and at most 16 rules."
            return false
        }
        do {
            let warning = try manager.updateSettings(machine: machine, settings: draft)
            // Once saved, Cancel must never delete attached disks, even if login registration failed.
            createdExtraDisks.removeAll()
            original = draft
            errorMessage = warning
            return warning == nil
        } catch {
            errorMessage = error.localizedDescription
            return false
        }
    }
}

/// A new machine. The installer comes first: drop it or choose it, and the system is read from the disc itself.
struct NewMachinePanel: View {
    @ObservedObject var manager: MachineManager
    var initialOS: String? = nil // snapshots only: open on this system
    var initialDisc: URL? = nil // dropped on the window
    let onCreated: (String) -> Void
    @ObservedObject var exit: PanelExit
    let close: () -> Void
    @Environment(\.panelInk) private var ink
    @State private var name = "Windows 11"
    @State private var os = "Windows 11"
    @State private var isoPath = ""
    @State private var isoAuto = true
    @State private var detected = ""
    @State private var editions: [WindowsEdition] = []
    @State private var edition = WindowsEdition.pro
    @State private var diskSize = "128g"
    @State private var password = ""
    @State private var userName = MachineStore.sanitizedLinuxUser()
    @State private var errorMessage: String?
    @State private var working = false
    @State private var dropTargeted = false

    private static let systems = ["Windows 11", "Windows 10", "Windows 7", "Windows Vista", "Windows XP x64", "Ubuntu", "Fedora", "Haiku"]
    private var isUbuntu: Bool { MachineStore.isUbuntu(os) }
    private var isFedora: Bool { MachineStore.isFedora(os) }
    private var isHaiku: Bool { MachineStore.isHaiku(os) }
    private var isLinux: Bool { isUbuntu || isFedora }
    private var isXP: Bool { MachineStore.isXP(os) }

    /// Windows 10 and 11 discs usually hold both; which one the license is for only the user knows.
    private var choosesEdition: Bool {
        (os == "Windows 11" || os == "Windows 10") && [WindowsEdition.home, WindowsEdition.pro].allSatisfy { id in editions.contains { $0.id == id } }
    }

    /// Why the user name can't be used, or nil when it can.
    private var userNameProblem: String? {
        guard let first = userName.first else { return "Choose a user name." }
        if !(("a"..."z").contains(first) || first == "_") { return "A user name starts with a letter." }
        if userName == "root" { return "Choose a name other than root." }
        if MachineStore.sanitizedLinuxUser(from: userName) != userName { return "Use lowercase letters, digits, _ and -." }
        return nil
    }

    private var ready: Bool { !working && !name.trimmingCharacters(in: .whitespaces).isEmpty && !isoPath.isEmpty && !(isLinux && userNameProblem != nil) }

    private var sizes: [(String, String)] {
        let small = isHaiku || isXP
        return [("16g", "16 GB"), ("32g", "32 GB")].filter { small || diskSize == $0.0 } + [("64g", "64 GB"), ("128g", "128 GB"), ("256g", "256 GB")]
    }

    var body: some View {
        PanelLayout {
            PanelTitle("New machine")
            PanelScroll {
                installer.padding(.bottom, 8)
                if let errorMessage { PanelNote(errorMessage, bad: true) }
                Group {
                    PanelRow("System") { PanelPicker("System", selection: $os, options: Self.systems.map { ($0, $0) }) }
                    if choosesEdition {
                        PanelRow("Edition", "Choose the one your license is for.") {
                            PanelPicker("Edition", selection: $edition, options: [WindowsEdition.home, WindowsEdition.pro].map { ($0, WindowsEdition.title($0)) })
                        }
                    }
                    PanelRow("Name") { PanelField("Name", text: $name) }
                    PanelRow("Disk size") { PanelPicker("Disk size", selection: $diskSize, options: sizes) }
                    if isLinux {
                        PanelRow("User name") { PanelField("User name", text: $userName) }
                            .onChange(of: userName) { _, typed in // Linux names: lowercase letters, digits, _ and -
                                let allowed = Set("abcdefghijklmnopqrstuvwxyz0123456789_-")
                                let clean = String(typed.lowercased().filter { allowed.contains($0) }.prefix(32))
                                if clean != typed { userName = clean }
                            }
                        PanelRow("Password") { PanelField("Password", text: $password, prompt: "Optional", secret: true) }
                        PanelNote(userNameProblem ?? "\(isFedora ? "Fedora" : "Ubuntu") signs in to this account by itself. The password is asked for when you unlock the screen or change system settings.", bad: userNameProblem != nil)
                    }
                    if isHaiku {
                        PanelNote("Choose Install Haiku, then the disk named Haiku, and click Begin. Nothing has to be partitioned or formatted. Restart when it is done. Afterwards, Install Guest Tools adds the clipboard and shared folders.")
                    }
                    if isXP {
                        PanelNote("Setup asks for the product key and the time zone. Choose the same time zone as the Mac, or the clock in Windows XP will be wrong. This is experimental: 64-bit edition only, no 3D and no suspend.")
                    }
                }
                .disabled(working)
            }
        } actions: {
            Button("Create") { create() }.buttonStyle(LeakButtonStyle()).keyboardShortcut(.defaultAction).disabled(!ready)
            Button("Cancel") { exit.ask = nil; close() }.keyboardShortcut(.cancelAction).disabled(working)
            if working {
                ProgressView().controlSize(.small)
                Text("Creating \(name)…").font(.system(size: 14)).foregroundStyle(ink.dim)
            } else if isoPath.isEmpty {
                Text("Choose an installer first.").font(.system(size: 14)).foregroundStyle(ink.dim)
            }
        }
        .onChange(of: os) { oldValue, newValue in
            if name.isEmpty || name == oldValue { name = newValue }
            if isoAuto { isoPath = Self.defaultISO(for: newValue) ?? ""; detect() }
            if diskSize == "128g" || diskSize == "64g" || diskSize == "32g" || diskSize == "16g" {
                diskSize = newValue == "Windows 11" ? "128g" : MachineStore.isHaiku(newValue) ? "16g" : MachineStore.isXP(newValue) ? "32g" : "64g"
            }
        }
        .onAppear {
            if let initialOS { os = initialOS }
            if let initialDisc { useInstaller(initialDisc) } else if isoPath.isEmpty { isoPath = Self.defaultISO(for: os) ?? ""; detect() }
            exit.ask = { go in if !working { go() } } // it stays while the machine is being made
        }
        .onDrop(of: [.fileURL], isTargeted: $dropTargeted) { providers in
            guard let provider = providers.first else { return false }
            _ = provider.loadObject(ofClass: URL.self) { url, _ in
                guard let url, url.isFileURL else { return }
                DispatchQueue.main.async { useInstaller(url) }
            }
            return true
        }
    }

    private var installer: some View {
        HStack(spacing: 18) {
            VStack(alignment: .leading, spacing: 2) {
                Text(isoPath.isEmpty ? "Drop an installer here" : detected.isEmpty ? "Installer disc image" : detected).font(.system(size: 19, weight: .semibold))
                Text(isoPath.isEmpty ? "An .iso file for Windows, Ubuntu, Fedora or Haiku, 64-bit PC version (x64), not ARM" : URL(fileURLWithPath: isoPath).lastPathComponent)
                    .font(.system(size: 14)).opacity(0.78).lineLimit(isoPath.isEmpty ? 2 : 1).truncationMode(.middle).fixedSize(horizontal: false, vertical: true)
                    .help(isoPath.isEmpty ? "Windows XP x64, Vista (SP1 or SP2), 7, 10 or 11, Ubuntu, Fedora Workstation or Haiku" : isoPath)
            }
            Spacer(minLength: 8)
            Button { chooseISO() } label: {
                Text(isoPath.isEmpty ? "Choose…" : "Change…").font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(LeakColor.ink).padding(.horizontal, 18).padding(.vertical, 9)
                    .background(Capsule().fill(ink.dropText))
            }
            .buttonStyle(.plain)
            .disabled(working)
        }
        .foregroundStyle(ink.dropText)
        .padding(.horizontal, 26).padding(.vertical, 18)
        .background(RoundedRectangle(cornerRadius: 26, style: .continuous).fill(ink.drop))
        .overlay(RoundedRectangle(cornerRadius: 26, style: .continuous).strokeBorder(ink.accent, lineWidth: dropTargeted ? 4 : 0))
    }

    private func useInstaller(_ url: URL) {
        guard !working else { return } // a drop while the machine is being created changes nothing
        errorMessage = MachineStore.discProblem(url) ?? (MachineStore.isARMDisc(url) ? "“\(url.lastPathComponent)” is the ARM version. Essplode runs the 64-bit PC version (x64 or amd64)." : nil)
        if errorMessage == nil && MachineStore.detectISO(url).family == "windowsvista" { errorMessage = MachineStore.vistaProblem(url) }
        if errorMessage != nil { return }
        isoPath = url.path
        isoAuto = false
        detect()
    }

    /// Reads the disc's volume name and switches the system to match: Windows discs don't say 10 or 11, so those keep the choice.
    private func detect() {
        edition = WindowsEdition.pro // a choice made for one disc does not carry over to the next
        editions = isoPath.isEmpty ? [] : WindowsDisc.editions(URL(fileURLWithPath: isoPath))
        guard !isoPath.isEmpty else { detected = ""; return }
        let result = MachineStore.detectISO(URL(fileURLWithPath: isoPath))
        switch result.family {
        case "ubuntu":
            detected = "Ubuntu installer"
            if !isUbuntu { os = "Ubuntu" }
        case "windows":
            detected = "Windows installer"
            if isLinux || isHaiku { os = "Windows 11" }
        case "windows7":
            detected = "Windows 7 installer"
            if !MachineStore.isWindows7(os) { os = "Windows 7" }
        case "windows7-32":
            detected = "Windows 7 installer (32-bit, not supported)"
        case "windowsxp":
            detected = "Windows XP x64 installer"
            if !isXP { os = "Windows XP x64" }
        case "windowsxp-32":
            detected = "Windows XP installer (32-bit, not supported)"
        case "windowsvista":
            detected = "Windows Vista installer (needs Service Pack 1 or 2)"
            if !MachineStore.isVista(os) { os = "Windows Vista" }
        case "windowsvista-32":
            detected = "Windows Vista installer (32-bit, not supported)"
        case "fedora":
            detected = "Fedora installer"
            if !isFedora { os = "Fedora" }
        case "fedora-other":
            detected = "Fedora installer (only Workstation Live is supported)"
        case "haiku":
            detected = "Haiku installer"
            if !isHaiku { os = "Haiku" }
        default:
            detected = result.label.isEmpty ? "Unknown disc" : "Unknown disc (\(result.label))"
        }
    }

    private func chooseISO() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.prompt = "Choose"
        panel.allowedContentTypes = discTypes
        if !isoPath.isEmpty { panel.directoryURL = URL(fileURLWithPath: isoPath).deletingLastPathComponent() }
        if panel.runModal() == .OK, let url = panel.url { useInstaller(url) }
    }

    private func create() {
        working = true
        errorMessage = nil
        let chosenPassword = isLinux && !password.isEmpty ? password : nil
        manager.createAndStartNewMachine(name: name, os: os, isoPath: isoPath, diskSize: diskSize, password: chosenPassword,
                                         user: isLinux ? userName : nil, edition: choosesEdition ? edition : nil) { result in
            working = false
            switch result {
            case .success(let id):
                exit.ask = nil
                onCreated(id)
            case .failure(let error):
                errorMessage = error.localizedDescription
            }
        }
    }

    static func defaultISO(for os: String) -> String? {
        if MachineStore.isUbuntu(os) || MachineStore.isFedora(os) || MachineStore.isHaiku(os) { return nil }
        let fm = FileManager.default
        guard let downloads = fm.urls(for: .downloadsDirectory, in: .userDomainMask).first,
              let items = try? fm.contentsOfDirectory(at: downloads, includingPropertiesForKeys: [.contentModificationDateKey], options: [.skipsHiddenFiles]) else { return nil }
        let windows7 = MachineStore.isWindows7(os), vista = MachineStore.isVista(os), xp = MachineStore.isXP(os)
        let marker = os.contains("11") ? "11" : "10"
        let candidates = items.filter { url in
            let n = url.lastPathComponent.lowercased()
            let match: Bool
            if xp { match = n.hasSuffix(".iso") && n.contains("xp") && n.contains("64") && n.contains("win") }
            else if vista { match = n.hasSuffix(".iso") && n.contains("vista") }
            else if windows7 { match = n.hasSuffix(".iso") && ["windows 7", "windows_7", "win7", "win_7"].contains { n.contains($0) } }
            else { match = n.hasSuffix(".iso") && n.hasPrefix("win") && n.contains(marker) }
            return match && !["arm64", "a64", "aarch64"].contains { n.contains($0) }
        }
        return candidates.sorted { a, b in
            let da = (try? a.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            let db = (try? b.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            return da > db
        }.first { url in // the newest that is a disc; one that is still in the cloud is not fetched just to look at it
            var st = stat()
            return stat(url.path, &st) == 0 && st.st_flags & UInt32(SF_DATALESS) == 0 && MachineStore.discProblem(url) == nil && !MachineStore.isARMDisc(url) && (!vista || MachineStore.vistaProblem(url) == nil)
        }?.path
    }
}
