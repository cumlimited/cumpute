// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import CoreGraphics
import IOKit.ps

enum Host {
    // MAXCPU in src/cpu.h; the 8-bit ASID path uses 32 slots per vCPU (src/space.h).
    static let emulatorCoreLimit = 8
    static var physicalCores: Int {
        var value: Int32 = 0
        var size = MemoryLayout<Int32>.size
        if sysctlbyname("hw.physicalcpu", &value, &size, nil, 0) == 0, value > 0 { return Int(value) }
        return max(1, ProcessInfo.processInfo.activeProcessorCount)
    }
    static var performanceCores: Int {
        var value: Int32 = 0
        var size = MemoryLayout<Int32>.size
        if sysctlbyname("hw.perflevel0.physicalcpu", &value, &size, nil, 0) == 0, value > 0 { return min(emulatorCoreLimit, Int(value)) }
        return min(emulatorCoreLimit, physicalCores)
    }
    static func coreLimit(allowAdditionalCores: Bool, performance: Int = performanceCores, physical: Int = physicalCores) -> Int {
        let recommended = min(emulatorCoreLimit, max(1, performance))
        return allowAdditionalCores ? min(emulatorCoreLimit, max(recommended, physical)) : recommended
    }
    static var coreLimitHelp: String {
        "The recommended maximum is \(performanceCores), based on your Mac’s performance cores. " +
        "Opting in allows additional physical cores up to \(coreLimit(allowAdditionalCores: true)) virtual CPUs. " +
        "The emulator is limited to 8 vCPUs by its 8-bit ASID mapping (32 slots per vCPU). " +
        "More cores may improve parallel workloads, but can increase heat, power use and contention."
    }

    /// For new Windows 10 and 11 machines: Windows 11 reaches its desktop in 35 s with 6 cores and 42 s with 4; 8 are no
    /// faster. A Mac without cores to spare keeps 4.
    static var windowsCores: Int { performanceCores >= 8 ? 6 : 4 }

    static var maxMemoryMB: Int {
        min(32768, max(2048, Int(ProcessInfo.processInfo.physicalMemory / 4 * 3 / (1024 * 1024)))) // superfast's limit (src/main.c)
    }

    static var maxMemoryGB: Int { max(2, maxMemoryMB / 1024) }
    /// The fastest refresh among the Mac's screens (120 on a ProMotion MacBook Pro), 60 if none says.
    static var screenHz: Int {
        var ids = [CGDirectDisplayID](repeating: 0, count: 16), n: UInt32 = 0
        guard CGGetActiveDisplayList(16, &ids, &n) == .success else { return 60 }
        let best = ids.prefix(Int(n)).compactMap { CGDisplayCopyDisplayMode($0)?.refreshRate }.max() ?? 0
        return best >= 24 ? min(240, Int(best.rounded())) : 60
    }
    static let supportAddress = "hello@essplode.app"

    /// An email to support that says what the Mac and Essplode are: no names, paths or machines.
    static var reportURL: URL? {
        var size = 0
        sysctlbyname("hw.model", nil, &size, nil, 0)
        var model = [CChar](repeating: 0, count: size + 1)
        sysctlbyname("hw.model", &model, &size, nil, 0)
        let version = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        var url = URLComponents()
        url.scheme = "mailto"
        url.path = supportAddress
        url.queryItems = [
            URLQueryItem(name: "subject", value: "Essplode \(version)"),
            URLQueryItem(name: "body", value: "What happened, and in which system (Windows 11, Ubuntu, ...)?\n\n\n\nEssplode \(version) (\(build))\nMac: \(String(cString: model))\n\(ProcessInfo.processInfo.operatingSystemVersionString)\n"),
        ]
        return url.url
    }
    static var physicalMemoryMB: Int { Int(ProcessInfo.processInfo.physicalMemory / (1024 * 1024)) }

    static var isOnBattery: Bool {
        guard let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
              let type = IOPSGetProvidingPowerSourceType(info)?.takeUnretainedValue() as String? else { return false }
        return type == kIOPSBatteryPowerValue as String
    }
}

enum NetworkMode: String, Codable, Equatable, Hashable {
    case nat
    case off
    case bridged

    var label: String {
        switch self {
        case .nat: return "Shared (NAT)"
        case .off: return "Off"
        case .bridged: return "Bridged"
        }
    }

    static func parse(_ raw: String?) -> NetworkMode? {
        guard let raw else { return nil }
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "nat", "shared", "shared (nat)", "on", "true", "1": return .nat
        case "off", "none", "disabled", "false", "0": return .off
        case "bridged", "bridge": return .bridged
        default: return nil
        }
    }
}

struct PortForward: Codable, Equatable, Identifiable {
    let id = UUID() // Editor identity only, independent of the saved rule.

    static func == (lhs: Self, rhs: Self) -> Bool {
        lhs.proto == rhs.proto && lhs.host == rhs.host && lhs.guest == rhs.guest
    }

    var proto = "tcp"
    var host = 0
    var guest = 0

    init() {}

    init(proto: String, host: Int, guest: Int) {
        self.proto = Self.normalizedProto(proto)
        self.host = host
        self.guest = guest
    }

    enum CodingKeys: String, CodingKey {
        case proto, host, guest, type, hostPort, guestPort
        case protocol_ = "protocol"
        case host_port, guest_port
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        func str(_ keys: [CodingKeys]) -> String? {
            for k in keys {
                if let v = try? c.decode(String.self, forKey: k) { return v }
                if let v = try? c.decode(Int.self, forKey: k) { return String(v) }
            }
            return nil
        }
        func int(_ keys: [CodingKeys]) -> Int {
            for k in keys {
                if let v = try? c.decode(Int.self, forKey: k) { return v }
                if let v = try? c.decode(String.self, forKey: k), let n = Int(v) { return n }
            }
            return 0
        }
        proto = Self.normalizedProto(str([.proto, .protocol_, .type]) ?? "tcp")
        host = int([.host, .hostPort, .host_port])
        guest = int([.guest, .guestPort, .guest_port])
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(proto, forKey: .proto)
        try c.encode(host, forKey: .host)
        try c.encode(guest, forKey: .guest)
    }

    var label: String { "\(proto.uppercased()) \(host) → \(guest)" }

    static func normalizedProto(_ raw: String) -> String {
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "udp", "17": return "udp"
        case "tcp", "6", "": return "tcp"
        default: return raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        }
    }

    static func parse(_ raw: String) -> PortForward? {
        let parts = raw.split(separator: ":", omittingEmptySubsequences: false).map { $0.trimmingCharacters(in: .whitespaces) }
        guard parts.count == 3, let host = Int(parts[1]), let guest = Int(parts[2]) else { return nil }
        let proto = normalizedProto(parts[0])
        guard proto == "tcp" || proto == "udp" else { return nil }
        return PortForward(proto: proto, host: host, guest: guest)
    }

    static func parseList(_ raw: String) -> [PortForward] {
        raw.split(separator: ",").compactMap { parse(String($0)) }
    }

    static func normalizedList(_ list: [PortForward]) -> [PortForward] {
        var out: [PortForward] = []
        var seen = Set<String>()
        for raw in list {
            var p = raw
            p.proto = normalizedProto(raw.proto)
            guard p.proto == "tcp" || p.proto == "udp", (1...65535).contains(p.host), (1...65535).contains(p.guest) else { continue }
            guard seen.insert("\(p.proto):\(p.host)").inserted else { continue }
            out.append(p)
            if out.count >= 16 { break } // NFWD in src/net.c
        }
        return out
    }

    static func fwdString(_ list: [PortForward]) -> String {
        normalizedList(list).map { "\($0.proto):\($0.host):\($0.guest)" }.joined(separator: ",")
    }
}

private struct ShareEntry: Codable {
    var path: String?
    var folder: String?
}

struct MachineSettings: Codable, Equatable {
    var name: String?
    var os: String?
    var cores = 4
    var allowAdditionalCores = false // per-machine opt-in beyond the recommended performance-core maximum
    var memory = 8192
    var lowMemory = false // keep less translated code (CODE1_MB=64)
    var sound = true
    var microphone = false
    var network = true
    var portForwards: [PortForward] = []
    var cd: String?
    var cd2: String?
    var cd3: String?
    var cd4: String?
    var disk2: String?
    var disk3: String?
    var display = "1280x800"
    var hz = 60
    var retina = false
    var integerScale: Bool = false
    var diskLight = false
    var fullscreen = false // full screen at the start (SF_FULLSCREEN)
    var fullscreenScreen = 1 // 1-based in [NSScreen screens]; 1 is the main screen
    var shareClipboard = true
    var shareDrop = true
    var autoCapture = true // a click captures the mouse and keyboard when Windows hides its pointer (SF_AUTOCAPTURE)
    var usb = false // USB passthrough: the xHCI controller and the window's USB Devices menu (XHCI=1), experimental
    var shares: [String] = []
    var keys = "mac"
    var release = "ctrl+opt"
    var image: String?
    var diskSize: String?
    var installing: Bool?
    var settingUp: Bool? // its system is being installed by hand, from its own disc (Windows XP, Haiku), until the first clean shutdown
    var suspended: Bool? // true after superfast exits 5 (suspended to suspend.sfs); omitted from the JSON otherwise
    var installGuestTools: Bool?
    var cpuLimit = 100 // percent of wall time each vCPU may run: 10–100, 100 off (SF_CPU_LIMIT)
    var onlyOnBattery = false
    var startAtLogin = false
    var suspendOnQuit = false

    enum CodingKeys: String, CodingKey {
        case cores, sound, microphone, network, cd, cd2, cd3, cd4, display, hz, share, shares, suspended, image, installing, settingUp, name, os, diskSize, disk_size
        case disk2, disk3
        case cpus, processors, allowAdditionalCores
        case memory, memoryMB, ram, memory_mb
        case lowMemory
        case cdImage, cdPath, cd_image, installISO, install_iso
        case displaySize, display_size, resolution
        case refresh, refreshRate, refresh_rate, displayRefresh, refreshHz, refresh_hz
        case diskLight, disk_light, retina, retinaResolution, retina_resolution
        case integerScale, integer_scale
        case usb, usbPassthrough, xhci
        case autoCapture, autocapture
        case fullscreen, fullScreen, fullscreenAtStart, fullScreenAtStart
        case fullscreenScreen, fullScreenScreen, fullscreenMonitor, fullScreenMonitor, monitor, screen
        case sharedFolder, shared_folder, sharedPath, sharePath
        case shareClipboard, share_clipboard, clipboard, clipboardSync, clipboard_sync
        case dragDrop, drag_drop, dragAndDrop, drag_and_drop, drop
        case shareList, share_list, sharedFolders, shared_folders
        case keys, release
        case sfKeys = "SF_KEYS", sfRelease = "SF_RELEASE"
        case sf_keys, sf_release
        case keyboard, keyboardMode, keyMode, keysMode
        case releaseWith, release_with, releaseCombo, releaseKeys, mouseRelease, pointerRelease
        case installGuestTools, guestTools
        case bareImage, bare_image, binary
        case extraDisk2, extra_disk2, extraDisk3, extra_disk3
        case cpuLimit, cpu_limit, onlyOnBattery, only_on_battery, limitOnBattery
        case startAtLogin, start_at_login, startOnLogin, autostart
        case suspendOnQuit, suspend_on_quit
        case networkMode, network_mode, networkType
        case portForwards, forwards, fwd, port_forwards
    }

    var networkMode: NetworkMode {
        get { network ? .nat : .off }
        set { network = newValue == .nat } // bridged is not implemented in superfast, so it can never be saved
    }

    var fwdString: String { network ? PortForward.fwdString(portForwards) : "" }

    init() {}

    static func normalizedKeys(_ raw: String) -> String {
        let k = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return ["pc", "pc keys", "windows", "windows keys"].contains(k) ? "pc" : "mac"
    }

    static func normalizedRelease(_ raw: String) -> String {
        var found = Set<String>()
        for part in raw.split(separator: "+", omittingEmptySubsequences: false) {
            switch part.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
            case "ctrl", "control": found.insert("ctrl")
            case "opt", "option", "alt": found.insert("opt")
            case "cmd", "command": found.insert("cmd")
            case "shift": found.insert("shift")
            default: return "ctrl+opt"
            }
        }
        if found.isEmpty { return "ctrl+opt" }
        return ["ctrl", "opt", "cmd", "shift"].filter { found.contains($0) }.joined(separator: "+")
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        func int(_ keys: [CodingKeys], _ fallback: Int) -> Int {
            for k in keys {
                if let v = try? c.decode(Int.self, forKey: k) { return v }
            }
            return fallback
        }
        func str(_ keys: [CodingKeys]) -> String? {
            for k in keys {
                if let v = try? c.decode(String.self, forKey: k), !v.isEmpty { return v }
            }
            return nil
        }
        func bool(_ keys: [CodingKeys], _ fallback: Bool = false) -> Bool {
            for k in keys {
                if let v = try? c.decode(Bool.self, forKey: k) { return v }
            }
            return fallback
        }
        cores = int([.cores, .cpus, .processors], 4)
        allowAdditionalCores = bool([.allowAdditionalCores])
        memory = int([.memory, .memoryMB, .ram, .memory_mb], 8192)
        lowMemory = bool([.lowMemory])
        sound = (try? c.decode(Bool.self, forKey: .sound)) ?? true
        microphone = (try? c.decode(Bool.self, forKey: .microphone)) ?? false
        let modeString = str([.networkMode, .network_mode, .networkType]) ?? (try? c.decode(String.self, forKey: .network))
        if let mode = NetworkMode.parse(modeString) {
            network = mode == .nat // bridged loads as off: superfast cannot do it yet
        } else {
            network = (try? c.decode(Bool.self, forKey: .network)) ?? true
        }
        var forwards: [PortForward]?
        for key in [CodingKeys.portForwards, .port_forwards, .forwards] {
            if let list = try? c.decode([PortForward].self, forKey: key) { forwards = list; break }
            if let list = try? c.decode([String].self, forKey: key) { forwards = list.flatMap { PortForward.parseList($0) }; break }
            if let value = try? c.decode(String.self, forKey: key) { forwards = PortForward.parseList(value); break }
        }
        if forwards == nil, let value = try? c.decode(String.self, forKey: .fwd) { forwards = PortForward.parseList(value) }
        portForwards = forwards ?? []
        cd = str([.cd, .cdImage, .cdPath, .cd_image])
        cd2 = str([.cd2, .installISO, .install_iso])
        cd3 = str([.cd3])
        cd4 = str([.cd4])
        disk2 = str([.disk2, .extraDisk2, .extra_disk2])
        disk3 = str([.disk3, .extraDisk3, .extra_disk3])
        display = str([.display, .displaySize, .display_size, .resolution]) ?? "1280x800"
        hz = int([.hz, .refresh, .refreshRate, .refresh_rate, .displayRefresh, .refreshHz, .refresh_hz], 60)
        diskLight = bool([.diskLight, .disk_light])
        retina = bool([.retina, .retinaResolution, .retina_resolution])
        integerScale = bool([.integerScale, .integer_scale])
        usb = bool([.usb, .usbPassthrough, .xhci])
        autoCapture = bool([.autoCapture, .autocapture], true)
        let screenKeys: [CodingKeys] = [.fullscreenScreen, .fullScreenScreen, .fullscreenMonitor, .fullScreenMonitor, .monitor, .screen]
        fullscreenScreen = int(screenKeys, 1)
        if let on = (try? c.decode(Bool.self, forKey: .fullscreen)) ?? (try? c.decode(Bool.self, forKey: .fullScreen)) ?? (try? c.decode(Bool.self, forKey: .fullscreenAtStart)) ?? (try? c.decode(Bool.self, forKey: .fullScreenAtStart)) {
            fullscreen = on
        } else if let n = (try? c.decode(Int.self, forKey: .fullscreen)) ?? (try? c.decode(Int.self, forKey: .fullScreen)) {
            fullscreen = n > 0 // a lone number is SF_FULLSCREEN itself: 0 off, N screen N
            if n > 0 { fullscreenScreen = n }
        } else if fullscreenScreen > 0, screenKeys.contains(where: { c.contains($0) }) {
            fullscreen = true // a lone screen number, with no on/off stored
        }
        shareClipboard = bool([.clipboard, .shareClipboard, .share_clipboard, .clipboardSync, .clipboard_sync], true)
        shareDrop = bool([.drop, .dragDrop, .drag_drop, .dragAndDrop, .drag_and_drop], true)
        var list: [String] = []
        for k in [CodingKeys.shares, .shareList, .share_list, .sharedFolders, .shared_folders] {
            if let a = try? c.decode([String].self, forKey: k) { list = a; break }
            if let a = try? c.decode([ShareEntry].self, forKey: k) { list = a.compactMap { $0.path ?? $0.folder }; break }
            if let v = try? c.decode(String.self, forKey: k), !v.isEmpty { list = [v]; break }
        }
        if list.isEmpty, !c.contains(.shares), let v = str([.share, .sharedFolder, .shared_folder, .sharedPath, .sharePath]) { list = [v] }
        shares = list
        keys = Self.normalizedKeys(str([.keys, .sfKeys, .sf_keys, .keyboard, .keyboardMode, .keyMode, .keysMode]) ?? "mac")
        release = Self.normalizedRelease(str([.release, .sfRelease, .sf_release, .releaseWith, .release_with, .releaseCombo, .releaseKeys, .mouseRelease, .pointerRelease]) ?? "ctrl+opt")
        image = str([.image, .bareImage, .bare_image, .binary])
        installing = try? c.decode(Bool.self, forKey: .installing)
        settingUp = try? c.decode(Bool.self, forKey: .settingUp)
        suspended = try? c.decode(Bool.self, forKey: .suspended)
        installGuestTools = (try? c.decode(Bool.self, forKey: .installGuestTools)) ?? (try? c.decode(Bool.self, forKey: .guestTools))
        name = str([.name])
        os = str([.os])
        // A Linux machine that never chose a refresh rate follows the Mac's screen: GNOME draws at the display's
        // rate, and at 60 a dragged window trailed the Mac-drawn pointer on a 120 Hz screen. Windows keeps 60.
        let hzKeys: [CodingKeys] = [.hz, .refresh, .refreshRate, .refresh_rate, .displayRefresh, .refreshHz, .refresh_hz]
        if !hzKeys.contains(where: { (try? c.decodeNil(forKey: $0)) == false }) && osUsesVGPU(os) { hz = Host.screenHz } // null counts as unset
        diskSize = str([.diskSize, .disk_size])
        cpuLimit = int([.cpuLimit, .cpu_limit], 100)
        onlyOnBattery = bool([.onlyOnBattery, .only_on_battery, .limitOnBattery])
        startAtLogin = bool([.startAtLogin, .start_at_login, .startOnLogin, .autostart])
        suspendOnQuit = bool([.suspendOnQuit, .suspend_on_quit])
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(cores, forKey: .cores)
        if allowAdditionalCores { try c.encode(true, forKey: .allowAdditionalCores) }
        try c.encode(memory, forKey: .memory)
        try c.encode(lowMemory, forKey: .lowMemory)
        try c.encode(sound, forKey: .sound)
        try c.encode(microphone, forKey: .microphone)
        try c.encode(network, forKey: .network)
        try c.encode(networkMode.rawValue, forKey: .networkMode)
        let forwards = PortForward.normalizedList(portForwards)
        if !forwards.isEmpty { try c.encode(forwards, forKey: .portForwards) }
        if let cd { try c.encode(cd, forKey: .cd) }
        if let cd2 { try c.encode(cd2, forKey: .cd2) }
        if let cd3 { try c.encode(cd3, forKey: .cd3) }
        if let cd4 { try c.encode(cd4, forKey: .cd4) }
        if let disk2 { try c.encode(disk2, forKey: .disk2) }
        if let disk3 { try c.encode(disk3, forKey: .disk3) }
        try c.encode(display, forKey: .display)
        try c.encode(hz, forKey: .hz)
        try c.encode(diskLight, forKey: .diskLight)
        try c.encode(retina, forKey: .retina)
        try c.encode(integerScale, forKey: .integerScale)
        try c.encode(usb, forKey: .usb)
        try c.encode(autoCapture, forKey: .autoCapture)
        try c.encode(fullscreen, forKey: .fullscreen)
        try c.encode(fullscreenScreen, forKey: .fullscreenScreen)
        try c.encode(shareClipboard, forKey: .clipboard)
        try c.encode(shareDrop, forKey: .drop)
        if !shares.isEmpty { try c.encode(shares, forKey: .shares) }
        try c.encode(Self.normalizedKeys(keys), forKey: .keys)
        try c.encode(Self.normalizedRelease(release), forKey: .release)
        if let image { try c.encode(image, forKey: .image) }
        if let diskSize { try c.encode(diskSize, forKey: .diskSize) }
        if let installing { try c.encode(installing, forKey: .installing) }
        if let settingUp { try c.encode(settingUp, forKey: .settingUp) }
        if let suspended, suspended { try c.encode(suspended, forKey: .suspended) }
        if let installGuestTools { try c.encode(installGuestTools, forKey: .installGuestTools) }
        if let name { try c.encode(name, forKey: .name) }
        if let os { try c.encode(os, forKey: .os) }
        try c.encode(cpuLimit, forKey: .cpuLimit)
        try c.encode(onlyOnBattery, forKey: .onlyOnBattery)
        try c.encode(startAtLogin, forKey: .startAtLogin)
        try c.encode(suspendOnQuit, forKey: .suspendOnQuit)
    }

    var maximumCores: Int { Host.coreLimit(allowAdditionalCores: allowAdditionalCores) }

    func normalized() -> MachineSettings {
        var s = self
        s.cores = min(s.maximumCores, max(1, s.cores))
        s.memory = min(Host.maxMemoryMB, max(2048, s.memory))
        if s.display.isEmpty { s.display = "1280x800" }
        s.shares = s.shares.map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }.filter { !$0.isEmpty }
        s.hz = min(360, max(1, s.hz))
        s.fullscreenScreen = max(1, s.fullscreenScreen)
        s.keys = Self.normalizedKeys(s.keys)
        s.release = Self.normalizedRelease(s.release)
        if s.cd == "" { s.cd = nil }
        if s.cd2 == "" { s.cd2 = nil }
        if s.cd3 == "" { s.cd3 = nil }
        if s.cd4 == "" { s.cd4 = nil }
        s.disk2 = s.disk2?.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.disk2?.isEmpty == true { s.disk2 = nil }
        s.disk3 = s.disk3?.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.disk3?.isEmpty == true { s.disk3 = nil }
        if s.image == "" { s.image = nil }
        if s.suspended == false { s.suspended = nil }
        s.portForwards = PortForward.normalizedList(s.portForwards)
        s.cpuLimit = min(100, max(10, s.cpuLimit))
        return s
    }
}

struct Machine: Identifiable, Equatable {
    let id: String
    var name: String
    var os: String
    var folder: URL
    var isAppSupport: Bool
    var settings: MachineSettings
    var canSuspend: Bool { !MachineStore.isXP(settings.os ?? "") } // superfast refuses it with a legacy BIOS
}

struct SnapshotMeta: Codable {
    var name: String
    var date: String
    var cores: Int? = nil
    var allowAdditionalCores: Bool? = nil
    var memory: Int? = nil
    var sound: Bool? = nil
    var microphone: Bool? = nil
    var network: Bool? = nil
    var networkMode: String? = nil
    var portForwards: [PortForward]? = nil
}

struct Snapshot: Identifiable, Equatable {
    let name: String
    let date: Date
    let folder: URL
    var id: String { folder.path }
}

struct MachineListEntry: Codable {
    let id: String
    let name: String
    let os: String
    let state: String
    let uptime: String?
    let path: String
    let cores: Int
    let memory: Int
    let lowMemory: Bool
    let sound: Bool
    let microphone: Bool
    let network: Bool
    let networkMode: String
    let portForwards: [PortForward]
    let fwd: String
    let cd: String?
    let cd2, cd3, cd4: String?
    let disk2: String?
    let disk3: String?
    let display: String
    let hz: Int
    let retina: Bool
    let integerScale: Bool
    let diskLight: Bool
    let fullscreen: Bool
    let fullscreenScreen: Int
    let share: String?
    let keys: String
    let release: String
    let cpuLimit: Int
    let onlyOnBattery: Bool
    let startAtLogin: Bool
    let suspendOnQuit: Bool
    let shareClipboard: Bool
    let shareDrop: Bool
    let usb: Bool
    let autoCapture: Bool
    let shares: [String]
    let deletable: Bool
}

enum EssplodeError: LocalizedError {
    case message(String)
    case cancelled(String)

    var errorDescription: String? {
        switch self {
        case .message(let m): return m
        case .cancelled(let what): return "\(what) cancelled."
        }
    }
}

enum Paths {
    static var appSupport: URL {
        if let s = ProcessInfo.processInfo.environment["CUM_PUTE_SUPPORT"], !s.isEmpty {
            return URL(fileURLWithPath: (s as NSString).expandingTildeInPath, isDirectory: true)
        }
        return FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("Cumpute", isDirectory: true)
    }
    static var machinesDir: URL { appSupport.appendingPathComponent("Machines", isDirectory: true) }
    static var runDir: URL { appSupport.appendingPathComponent("Run", isDirectory: true) }

    /// The source tree, whose win/ and win11/ machines are listed when they are there. Nothing else in the app needs it.
    static var repoPath: URL {
        let env = ProcessInfo.processInfo.environment
        if let s = env["CUM_PUTE_REPO"], !s.isEmpty {
            return URL(fileURLWithPath: (s as NSString).expandingTildeInPath, isDirectory: true)
        }
        // Chosen in versions that had a menu item for it; one that has moved since no longer counts.
        if let s = UserDefaults.standard.string(forKey: "repoPath"), !s.isEmpty,
           FileManager.default.fileExists(atPath: (s as NSString).expandingTildeInPath) {
            return URL(fileURLWithPath: (s as NSString).expandingTildeInPath, isDirectory: true)
        }
        return URL(fileURLWithPath: ("~/Documents/Superfast" as NSString).expandingTildeInPath, isDirectory: true)
    }

    /// The files that new machines are made from (answer files, drivers, Linux tools), in the source tree's layout: app/build.sh puts
    /// them in the app. The source tree itself serves tests (CUM_PUTE_REPO) and an app that was built without them.
    static var setupFiles: URL {
        if let s = ProcessInfo.processInfo.environment["CUM_PUTE_REPO"], !s.isEmpty { return repoPath }
        let bundled = resources.appendingPathComponent("setup", isDirectory: true)
        return FileManager.default.fileExists(atPath: bundled.path) ? bundled : repoPath
    }

    static let firmwareDir = "/opt/homebrew/share/qemu"

    static var resources: URL {
        Bundle.main.resourceURL ?? Bundle.main.bundleURL.appendingPathComponent("Contents/Resources", isDirectory: true)
    }

    static func firmware(_ name: String) -> URL? {
        let fm = FileManager.default
        if ClassicLook.on, name == "edk2-x86_64-code.fd" { // the same firmware with the earlier boot logo
            let classic = resources.appendingPathComponent("edk2-x86_64-code-b.fd")
            if fm.fileExists(atPath: classic.path) { return classic }
        }
        let bundled = resources.appendingPathComponent(name)
        if fm.fileExists(atPath: bundled.path) { return bundled }
        let host = URL(fileURLWithPath: firmwareDir, isDirectory: true).appendingPathComponent(name)
        return fm.fileExists(atPath: host.path) ? host : nil
    }

    /// SeaBIOS, for 64-bit Windows XP alone: a program of its own (LGPL), with its licence and source beside it (tools/seabios/build.sh).
    static func seabios() throws -> (bios: URL, vga: URL) {
        for dir in [resources.appendingPathComponent("seabios", isDirectory: true), repoPath.appendingPathComponent("build/seabios", isDirectory: true)] {
            let bios = dir.appendingPathComponent("seabios.bin"), vga = dir.appendingPathComponent("vgabios.bin")
            if FileManager.default.fileExists(atPath: bios.path) && FileManager.default.fileExists(atPath: vga.path) { return (bios, vga) }
        }
        throw EssplodeError.message("This copy of Essplode has no SeaBIOS, which Windows XP starts from. Build it with tools/seabios/build.sh, then build the app again.")
    }

    static let firmwareVarsSize = 540_672 // Q35_VARS_SIZE in src/q35.h: edk2-i386 vars for the x86_64 code image

    // A fresh vars.fd: a copy of the edk2-i386 template when there is one (it may carry enrolled
    // keys), else a blank erased store (0xff) the firmware formats on first boot. A non-empty dest
    // is left untouched. superfast makes the same blank store itself from a missing or empty -v file.
    static func makeVars(at dest: URL) throws {
        let fm = FileManager.default
        func size(of url: URL) -> Int? {
            var st = stat()
            guard stat(url.path, &st) == 0, (Int(st.st_mode) & 0o170000) == 0o100000, st.st_size >= 0 else { return nil }
            return Int(st.st_size)
        }
        // Only a missing dest, or an existing regular file stat()ed at size 0, may be filled: a stat()
        // failure (other than the file simply not being there) or a non-regular file is left alone.
        var destStat = stat()
        if stat(dest.path, &destStat) == 0 {
            guard (Int(destStat.st_mode) & 0o170000) == 0o100000 else { throw EssplodeError.message("\(dest.path) is not a regular file") }
            if destStat.st_size > 0 { return }
        } else if errno != ENOENT {
            let failure = errno
            throw EssplodeError.message("Cannot read \(dest.path): \(String(cString: strerror(failure)))")
        }
        if let template = firmware("edk2-i386-vars.fd"), let templateSize = size(of: template), templateSize > 0 {
            if fm.fileExists(atPath: dest.path) { try fm.removeItem(at: dest) }
            try fm.copyItem(at: template, to: dest)
        } else {
            try Data(repeating: 0xff, count: firmwareVarsSize).write(to: dest)
        }
        var st = stat()
        if stat(dest.path, &st) == 0 { _ = chmod(dest.path, mode_t((Int(st.st_mode) & 0o7777) | 0o200)) }
    }

    static func hash(_ s: String) -> String {
        var h: UInt64 = 0xcbf29ce484222325
        for b in s.utf8 {
            h ^= UInt64(b)
            h = h &* 0x100000001b3
        }
        return String(h, radix: 16)
    }
}

func errnoString() -> String {
    String(cString: strerror(errno))
}

func parseDiskSize(_ raw: String) -> UInt64? {
    let s = raw.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
    guard !s.isEmpty else { return nil }
    var digits = ""
    var index = s.startIndex
    while index < s.endIndex, s[index] >= "0", s[index] <= "9" {
        digits.append(s[index])
        index = s.index(after: index)
    }
    guard !digits.isEmpty, let n = UInt64(digits), n > 0 else { return nil }
    let unit = String(s[index...])
    let mult: UInt64
    switch unit {
    case "": mult = 1
    case "K", "KB", "KIB": mult = 1024
    case "M", "MB", "MIB": mult = 1024 * 1024
    case "G", "GB", "GIB": mult = 1024 * 1024 * 1024
    case "T", "TB", "TIB": mult = 1024 * 1024 * 1024 * 1024
    default: return nil
    }
    let (value, overflow) = n.multipliedReportingOverflow(by: mult)
    return overflow || value == 0 ? nil : value
}

func diskSizeText(_ bytes: UInt64) -> String {
    let gib: UInt64 = 1024 * 1024 * 1024
    let mib: UInt64 = 1024 * 1024
    if bytes % gib == 0 { return "\(bytes / gib) GB" }
    if bytes >= gib { return String(format: "%.1f GB", Double(bytes) / Double(gib)) }
    if bytes % mib == 0 { return "\(bytes / mib) MB" }
    if bytes >= mib { return String(format: "%.1f MB", Double(bytes) / Double(mib)) } // APFS sizes are 4 KiB multiples
    if bytes % 1024 == 0 { return "\(bytes / 1024) KB" }
    return String(format: "%.1f KB", Double(bytes) / 1024.0)
}

struct ProcessUsage {
    var cpuTimeNanoseconds: UInt64
    var memoryBytes: UInt64
    var date: Date
}

func processUsage(pid: Int32) -> ProcessUsage? {
    var info = rusage_info_v4()
    // Darwin imports rusage_info_t as a pointer to a pointer; rebound passes the struct address libproc writes through.
    let rc: Int32 = withUnsafeMutablePointer(to: &info) { ptr in
        ptr.withMemoryRebound(to: UnsafeMutableRawPointer?.self, capacity: MemoryLayout<rusage_info_v4>.size / MemoryLayout<UnsafeMutableRawPointer?>.size) {
            proc_pid_rusage(pid, RUSAGE_INFO_V4, $0)
        }
    }
    guard rc == 0 else { return nil }
    // ri_user_time and ri_system_time are mach_absolute_time ticks, not nanoseconds: convert with the timebase (125/3 on Apple Silicon).
    var timebase = mach_timebase_info(numer: 0, denom: 0)
    let ticks = info.ri_user_time &+ info.ri_system_time
    let cpuNanoseconds = mach_timebase_info(&timebase) == 0 && timebase.denom != 0
        ? (ticks &* UInt64(timebase.numer)) / UInt64(timebase.denom) : ticks
    return ProcessUsage(cpuTimeNanoseconds: cpuNanoseconds, memoryBytes: info.ri_phys_footprint, date: Date())
}

func cpuUsagePercent(from previous: ProcessUsage, to current: ProcessUsage) -> Double? {
    let seconds = current.date.timeIntervalSince(previous.date)
    guard seconds > 0, current.cpuTimeNanoseconds >= previous.cpuTimeNanoseconds else { return nil }
    return Double(current.cpuTimeNanoseconds - previous.cpuTimeNanoseconds) / (seconds * 1_000_000_000) * 100
}

func cpuUsageText(_ percent: Double) -> String {
    let value = percent.isFinite ? Int(min(999_999, max(0, percent)).rounded()) : 0
    return "\(value)% CPU"
}

func memoryUsageText(_ bytes: UInt64) -> String {
    String(format: "%.1f GB", Double(bytes) / 1_073_741_824.0)
}

struct DiskUsage: Equatable, Identifiable {
    let label: String
    let used: UInt64?
    let capacity: UInt64?
    var id: String { label }

    var text: String {
        guard let used, let capacity else { return "Not found" }
        return "\(diskSizeText(used)) used of \(diskSizeText(capacity))"
    }
}

func uptimeString(since start: Date, now: Date = Date()) -> String {
    let seconds = max(0, Int(now.timeIntervalSince(start)))
    if seconds < 60 { return "\(seconds)s" }
    let minutes = seconds / 60
    if minutes < 60 { return "\(minutes)m" }
    let hours = minutes / 60
    if hours < 24 { return "\(hours)h \(minutes % 60)m" }
    return "\(hours / 24)d \(hours % 24)h"
}
