// SPDX-License-Identifier: GPL-3.0-only
import Combine
import Darwin
import Foundation
import ServiceManagement

struct LaunchPlan {
    let binary: URL
    let args: [String]
    var env: [String: String]
}

struct RestoreFailure: Identifiable, Equatable {
    let machineID: String
    let message: String
    var id: String { machineID }
}

enum LoginItem {
    private static var isBundledApp: Bool { Bundle.main.bundleIdentifier == "com.cumpute.Cumpute" }

    static func setEnabled(_ enabled: Bool) throws {
        guard isBundledApp else { return } // only the app bundle can register itself
        let item = SMAppService.mainApp
        if enabled {
            if item.status == .enabled { return }
            if item.status == .requiresApproval {
                throw EssplodeError.message("Turn Essplode on in System Settings > General > Login Items to start machines at login.")
            }
            try item.register()
            if item.status == .requiresApproval {
                throw EssplodeError.message("Turn Essplode on in System Settings > General > Login Items to start machines at login.")
            }
        } else {
            if item.status == .notRegistered || item.status == .notFound { return }
            try item.unregister()
        }
    }
}

/// What to do in the guest once the tools disc is in the drive: for the app's sheet, and for the menu of the machine's own window.
struct GuestToolsSteps {
    let text: String
    let steps: [String] // the same, one at a time; the commands belong to the last
    var commands: String?
    var note: String?

    init(os: String, disc: String) {
        if MachineStore.isHaiku(os) {
            steps = ["In Haiku, open Terminal and type:"]
            text = "\(disc) In Haiku, open Terminal and type:"
            commands = "mountvolume SUPERFAST\nsh /SUPERFAST*/haiku/install.sh"
            note = "This adds copy and paste (text, pictures and files), drag and drop, a desktop that follows the window, and your shared folders at /Mac. For the shared folders it asks before downloading a small package from Haiku."
        } else if osUsesVGPU(os) { // any Linux
            steps = ["Open the disc in Files.", "Copy its linux folder to your home folder.", "Open a terminal and type:"]
            text = "\(disc) Open it in Files, copy its linux folder to your home folder, then open a terminal and type:"
            commands = "sudo sh ~/linux/install.sh $USER"
            note = "Log out and back in when it has finished. A machine that Essplode installed has the tools already: this updates them."
        } else if MachineStore.isXP(os) {
            steps = ["In Windows XP, open drive D: and double-click sftools.exe.", "Open its xp folder and double-click setupxp.exe. Choose Continue Anyway when Windows warns about the display driver.", "Restart Windows. Do not run setup.cmd: it is for newer versions of Windows."]
            text = "\(disc) In Windows XP, open drive D: and double-click sftools.exe. Then open its xp folder, double-click setupxp.exe, choose Continue Anyway when Windows warns about the display driver, and restart. Do not run setup.cmd: it is for newer versions of Windows."
            note = "This adds copy and paste, drag and drop, a pointer that follows the Mac's, a screen that follows the window's size, and your shared folders as drive Z:."
        } else {
            steps = ["In Windows, open drive D:.", "Right-click setup.cmd and choose Run as administrator.", "Restart Windows."]
            text = "\(disc) In Windows, open drive D:, right-click setup.cmd, Run as administrator, then restart Windows."
        }
    }

    var plain: String { [text, commands, note].compactMap { $0 }.joined(separator: "\n\n") }
}

final class MachineStore {
    // One-shot choices only. Never persist a path or automatically reconnect a device.
    static func serialPortChoices() -> [String] {
        let names = (try? FileManager.default.contentsOfDirectory(atPath: "/dev")) ?? []
        let prefixes = ["cu.usb", "cu.wchusbserial", "cu.SLAB_USBtoUART"]
        return names.filter { name in prefixes.contains { name.hasPrefix($0) } }.sorted().map { "/dev/" + $0 }
    }

    private let fm = FileManager.default

    func superfastBinary() throws -> URL {
        if let exe = Bundle.main.executableURL {
            let sibling = exe.deletingLastPathComponent().appendingPathComponent("superfast")
            if fm.isExecutableFile(atPath: sibling.path) { return sibling }
        }
        let bundled = Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/superfast")
        if fm.isExecutableFile(atPath: bundled.path) { return bundled }
        if let s = ProcessInfo.processInfo.environment["CUM_PUTE_SUPERFAST"], fm.isExecutableFile(atPath: s) {
            return URL(fileURLWithPath: s)
        }
        throw EssplodeError.message(Self.incomplete("Contents/MacOS/superfast"))
    }

    /// Something the app is built with is not there: for a user a broken copy, for a developer a build step left out (docs/TROUBLESHOOTING.md).
    static func incomplete(_ missing: String) -> String {
        "This copy of Essplode is incomplete: \((missing as NSString).lastPathComponent) is missing. Download Essplode again and replace this copy."
    }

    func guestToolsISO() throws -> URL {
        let bundled = Paths.resources.appendingPathComponent("driver.iso")
        if fm.fileExists(atPath: bundled.path) { return bundled }
        let url = Paths.repoPath.appendingPathComponent("build/driver.iso")
        guard FileManager.default.fileExists(atPath: url.path) else {
            throw EssplodeError.message(Self.incomplete(url.path))
        }
        return url
    }

    func suspendURL(folder: URL) -> URL {
        folder.appendingPathComponent("suspend.sfs")
    }

    /// Whether a suspend file holds a device, by how its records' tags begin; nil if it cannot be read. The file is "SFSNAP1\n", then
    /// records: a NUL-terminated tag, a little-endian u64 length, the bytes (src/snap.h).
    static func suspendFile(_ url: URL, has tag: String) -> Bool? {
        guard let f = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? f.close() }
        guard let size = try? f.seekToEnd(), (try? f.seek(toOffset: 0)) != nil,
              let magic = try? f.read(upToCount: 8), magic == Data("SFSNAP1\n".utf8) else { return nil }
        var at: UInt64 = 8
        while at < size {
            guard (try? f.seek(toOffset: at)) != nil, let head = try? f.read(upToCount: 72),
                  let nul = head.firstIndex(of: 0), nul + 9 <= head.count else { return nil }
            if String(decoding: head[..<nul], as: UTF8.self).hasPrefix(tag) { return true }
            let len = head[(nul + 1)..<(nul + 9)].reversed().reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
            let (next, overflow) = (at + UInt64(nul) + 9).addingReportingOverflow(len)
            if overflow || next > size { return nil }
            at = next
        }
        return false
    }
    func discardSuspendedState(folder: URL) throws {
        let url = suspendURL(folder: folder)
        if unlink(url.path) != 0 && errno != ENOENT {
            throw EssplodeError.message("Could not discard suspended state: \(errnoString())")
        }
        var settings = loadSettings(folder: folder)
        settings.suspended = nil
        try saveSettings(settings, folder: folder)
    }

    func launchPlan(settings input: MachineSettings, folder: URL, headless: Bool, onBattery: Bool = Host.isOnBattery) throws -> LaunchPlan {
        let settings = input.normalized()
        let binary = try superfastBinary()
        let guestISO = settings.installGuestTools == true ? try guestToolsISO() : nil
        var env = ProcessInfo.processInfo.environment
        env["SF_KEYS"] = settings.keys
        env["SF_TOOLS_STEPS"] = GuestToolsSteps(os: settings.os ?? "", disc: "The disc is in the drive.").plain // for Install Guest Tools in its window
        env["SF_RELEASE"] = settings.release
        env["SF_DISPLAY"] = settings.display
        env["SF_NAME"] = settings.name.flatMap { $0.isEmpty ? nil : $0 }
            ?? (folder.deletingLastPathComponent().standardizedFileURL.path == Paths.repoPath.standardizedFileURL.path
                ? ["win": "Windows 10", "win11": "Windows 11"][folder.lastPathComponent] : nil)
            ?? folder.lastPathComponent // the window's title, as Essplode lists it
        env["CUMPUTE_SUSPEND_FILE"] = suspendURL(folder: folder).path
        env["HZ"] = "\(settings.hz)"
        env["SF_DISKLIGHT"] = settings.diskLight ? "1" : "0"
        env["SF_RETINA"] = settings.retina ? "1" : "0"
        env["SF_INTEGER_SCALE"] = settings.integerScale ? "1" : "0"
        env["SF_FULLSCREEN"] = settings.fullscreen ? "\(settings.fullscreenScreen)" : "0"
        env["SF_PICTURE"] = Self.pictureURL(folder: folder).path
        env["SF_WINSTATE"] = folder.appendingPathComponent("window.txt").path // the window's last size and full screen, kept by superfast
        env["FWD"] = settings.fwdString // "" with no network or no forwards, so an inherited FWD never leaks in
        env["SF_CPU_LIMIT"] = "\(settings.onlyOnBattery && !onBattery ? 100 : settings.cpuLimit)"
        env["CODE1_MB"] = settings.lowMemory ? "64" : nil // nil when off, so nothing changes and an inherited CODE1_MB never leaks in
        env["SF_CLIPBOARD"] = settings.shareClipboard ? nil : "0"
        env["SF_DROP"] = settings.shareDrop ? nil : "0"
        env["SF_AUTOCAPTURE"] = settings.autoCapture ? "1" : "0"
        // Windows Vista and 7 have a driver only for the old USB controllers, which carry the Mac's game controllers and nothing
        // else. A machine suspended by a version that gave them the new one resumes with that.
        let oldUSB = (MachineStore.isWindows7(settings.os ?? "") || MachineStore.isVista(settings.os ?? ""))
            && !(settings.suspended == true && Self.suspendFile(suspendURL(folder: folder), has: "q35.xhci") == true)
        env["XHCI"] = settings.usb && !oldUSB ? "1" : "0" // "0", so an inherited XHCI never leaks in
        env["UHCI"] = settings.usb && oldUSB ? "1" : "0"
        // "0", so an inherited VGPU never leaks in. Off while installing: the live installer has no rule telling its
        // desktop to ignore the boot display, so it would put the installer on one screen and show the other.
        // A suspended machine resumes on the display it was suspended with, whatever this version would pick.
        let suspendedVGPU = settings.suspended == true ? Self.suspendFile(suspendURL(folder: folder), has: "vgpu") : nil
        // Haiku has its own driver, installer included; with the guest tools its desktop follows the window.
        let picksVGPU = MachineStore.isHaiku(settings.os ?? "") || (osUsesVGPU(settings.os) && settings.installing != true)
        env["VGPU"] = suspendedVGPU ?? picksVGPU ? "1" : "0"
        env["SF_GOP_FIT"] = MachineStore.isHaiku(settings.os ?? "") ? "1" : "0" // "0", so an inherited SF_GOP_FIT never leaks in
        env["NIC"] = MachineStore.isVista(settings.os ?? "") ? "82573" : "" // Vista has no driver for the usual card; "", so an inherited NIC never leaks in
        let xp = MachineStore.isXP(settings.os ?? "")
        if xp { env["XHCI"] = "0" } // Windows XP has no driver for it
        let shares = settings.shares.map { resolveShare($0, folder: folder) }
        if let invalid = shares.first(where: { $0.contains(":") }) {
            throw EssplodeError.message("Shared folder paths cannot contain a colon. Check this entry in Settings: \(invalid)")
        }
        env["SF_SETTINGS"] = folder.appendingPathComponent("machine.json").path
        env["SHARE"] = shares.joined(separator: ":")
        env["SF_SUSPEND"] = xp ? "" : suspendURL(folder: folder).path // the window's Suspend item saves where Start restores from; "" leaves it out
        env["CD"] = nil // the primary drive uses -c, including the one-shot tools override
        for (key, path) in [("DISK2", settings.disk2), ("DISK3", settings.disk3),
                            ("CD2", settings.cd2), ("CD3", settings.cd3), ("CD4", settings.cd4)] {
            env[key] = xp ? nil : path.map { resolveInputPath($0, folder: folder).path } // Windows XP's IDE controller has one disk and one CD drive
        }
        var args: [String] = []
        if let img = settings.image {
            let imageURL = resolveInputPath(img, folder: folder)
            guard fm.fileExists(atPath: imageURL.path) else {
                throw EssplodeError.message("Image not found: \(imageURL.path)")
            }
            if !headless { args.append("-w") }
            args += ["-s", "-p", "\(settings.cores)", "-m", "\(min(settings.memory, 3072))"]
            if settings.suspended == true { args += ["-r", suspendURL(folder: folder).path] }
            if let guestISO { args += ["-c", guestISO.path] }
            args.append(imageURL.path)
        } else {
            let firmware: [String]
            if xp { // no UEFI, so no vars.fd either
                let sea = try Paths.seabios()
                firmware = ["-b", sea.vga.path, "-f", sea.bios.path]
            } else {
                guard let fwCode = Paths.firmware("edk2-x86_64-code.fd") else {
                    throw EssplodeError.message("Firmware not found in the app bundle or \(Paths.firmwareDir).")
                }
                firmware = ["-f", fwCode.path, "-v", folder.appendingPathComponent("vars.fd").path]
            }
            let disk = folder.appendingPathComponent("disk.img")
            if settings.sound {
                args.append("-a")
                if settings.microphone && !xp { args.append("--mic") }
            }
            if settings.network { args.append("-n") }
            if !headless { args.append("-w") }
            args += ["-s", "-p", "\(settings.cores)", "-m", "\(settings.memory)"] + firmware + ["-d", disk.path]
            if settings.suspended == true { args += ["-r", suspendURL(folder: folder).path] }
            if let guestISO {
                args += ["-c", guestISO.path]
            } else if let cd = settings.cd {
                args += ["-c", resolveInputPath(cd, folder: folder).path]
            }
        }
        return LaunchPlan(binary: binary, args: args, env: env)
    }

    static let orderKey = "machineOrder"

    /// Known ids in saved order, followed by any remaining ids in their incoming order.
    static func ordered(_ ids: [String], by saved: [String]) -> [String] {
        var seen = Set<String>()
        let present = Set(ids)
        var out: [String] = []
        for id in saved where present.contains(id) && seen.insert(id).inserted {
            out.append(id)
        }
        for id in ids where seen.insert(id).inserted {
            out.append(id)
        }
        return out
    }

    /// Merges a new visible order into the saved list, keeping currently missing ids in place
    /// and omitting trailing ids that were never saved and already match `defaultOrder`.
    static func mergedOrder(visible: [String], saved: [String], defaultOrder: [String]) -> [String] {
        let present = Set(visible)
        var savedUnique: [String] = []
        var savedSeen = Set<String>()
        for id in saved where savedSeen.insert(id).inserted { savedUnique.append(id) }
        var out: [String] = []
        var nextVisible = 0
        for id in savedUnique {
            if present.contains(id) {
                if nextVisible < visible.count {
                    out.append(visible[nextVisible])
                    nextVisible += 1
                }
            } else {
                out.append(id)
            }
        }
        if nextVisible < visible.count {
            out.append(contentsOf: visible[nextVisible...])
        }
        while let last = out.last, !savedSeen.contains(last) {
            let trimmed = Array(out.dropLast())
            if ordered(defaultOrder, by: trimmed) == visible {
                out = trimmed
            } else {
                break
            }
        }
        return out
    }

    static func defaultOrder(of machines: [Machine]) -> [String] {
        let appSupport = machines.filter(\.isAppSupport)
            .sorted { $0.folder.lastPathComponent.localizedStandardCompare($1.folder.lastPathComponent) == .orderedAscending }
        let repo = machines.filter { !$0.isAppSupport }
            .sorted { ($0.folder.lastPathComponent == "win" ? 0 : 1) < ($1.folder.lastPathComponent == "win" ? 0 : 1) }
        return (appSupport + repo).map(\.id)
    }

    func discoverMachines() -> [Machine] {
        var out: [Machine] = []
        if let items = try? fm.contentsOfDirectory(at: Paths.machinesDir, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles]) {
            for folder in items.sorted(by: { $0.lastPathComponent.localizedStandardCompare($1.lastPathComponent) == .orderedAscending }) {
                var isDir: ObjCBool = false
                guard fm.fileExists(atPath: folder.path, isDirectory: &isDir), isDir.boolValue else { continue }
                let hasJSON = fm.fileExists(atPath: folder.appendingPathComponent("machine.json").path)
                let hasDisk = fm.fileExists(atPath: folder.appendingPathComponent("disk.img").path)
                let hasVars = fm.fileExists(atPath: folder.appendingPathComponent("vars.fd").path)
                guard hasJSON || hasDisk || hasVars else { continue }
                let settings = loadSettings(folder: folder)
                let name = settings.name.flatMap { $0.isEmpty ? nil : $0 } ?? folder.lastPathComponent
                let os = settings.os.flatMap { $0.isEmpty ? nil : $0 } ?? "Windows 11"
                out.append(Machine(id: folder.path, name: name, os: os, folder: folder, isAppSupport: true, settings: settings))
            }
        }
        let repo = Paths.repoPath
        let known: [(String, String, String)] = [("win", "Windows 10", "Windows 10"), ("win11", "Windows 11", "Windows 11")]
        for (sub, title, os) in known {
            let folder = repo.appendingPathComponent(sub, isDirectory: true)
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: folder.path, isDirectory: &isDir), isDir.boolValue else { continue }
            let settings = loadSettings(folder: folder)
            out.append(Machine(id: folder.path, name: title, os: os, folder: folder, isAppSupport: false, settings: settings))
        }
        let saved = UserDefaults.standard.stringArray(forKey: Self.orderKey) ?? []
        guard !saved.isEmpty else { return out }
        let byID = Dictionary(out.map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
        return Self.ordered(out.map(\.id), by: saved).compactMap { byID[$0] }
    }

    func loadSettings(folder: URL) -> MachineSettings {
        let url = folder.appendingPathComponent("machine.json")
        var settings = (try? JSONDecoder().decode(MachineSettings.self, from: Data(contentsOf: url))) ?? MachineSettings()
        // The emulator may suspend or resume after the launcher quits.
        settings.suspended = fm.fileExists(atPath: suspendURL(folder: folder).path) ? true : nil
        return settings.normalized()
    }

    func saveSettings(_ settings: MachineSettings, folder: URL) throws {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        var data = try enc.encode(settings.normalized())
        data.append(0x0a)
        try data.write(to: folder.appendingPathComponent("machine.json"), options: .atomic)
    }

    /// Changes one key of machine.json and leaves every other key as it is (nil removes it): the same
    /// read-modify-write superfast's save_shares does, so a running machine's own edits are not overwritten.
    func patchSetting(folder: URL, key: String, value: Any?) throws {
        let url = folder.appendingPathComponent("machine.json")
        var obj: [String: Any] = [:]
        if let data = try? Data(contentsOf: url) {
            guard let dict = try JSONSerialization.jsonObject(with: data) as? [String: Any] else {
                throw EssplodeError.message("machine.json in \(folder.path) is not a settings file.")
            }
            obj = dict
        }
        obj[key] = value
        var data = try JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes])
        data.append(0x0a)
        try data.write(to: url, options: .atomic)
    }

    func diskURL(folder: URL) -> URL {
        let settings = loadSettings(folder: folder)
        if let img = settings.image { return resolveInputPath(img, folder: folder) }
        return folder.appendingPathComponent("disk.img")
    }

    func diskInUse(url: URL) -> Bool {
        let fd = open(url.path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { return false }
        if flock(fd, LOCK_EX | LOCK_NB) == 0 {
            _ = flock(fd, LOCK_UN)
            close(fd)
            return false
        }
        let busy = errno == EWOULDBLOCK || errno == EAGAIN
        close(fd)
        return busy
    }

    private func lockDisk(folder: URL, action: String) throws -> Int32 {
        let disk = folder.appendingPathComponent("disk.img")
        let fd = open(disk.path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else {
            throw EssplodeError.message("Cannot open \(disk.path): \(errnoString())")
        }
        if flock(fd, LOCK_EX | LOCK_NB) != 0 {
            let err = errno
            close(fd)
            if err == EWOULDBLOCK || err == EAGAIN {
                throw EssplodeError.message("The disk image \(disk.path) is in use by a running machine (perhaps started from Terminal). Shut it down first, then \(action).")
            }
            throw EssplodeError.message("Cannot lock \(disk.path): \(String(cString: strerror(err)))")
        }
        return fd
    }

    private func unlockDisk(_ fd: Int32) {
        _ = flock(fd, LOCK_UN)
        close(fd)
    }

    private func isSymlink(_ url: URL) -> Bool {
        var st = stat()
        return lstat(url.path, &st) == 0 && (Int(st.st_mode) & 0o170000) == 0o120000
    }

    private func exists(_ url: URL) -> Bool {
        var st = stat()
        return lstat(url.path, &st) == 0
    }

    private func truncatedUTF8(_ text: String, maxBytes: Int) -> String {
        var out = ""
        var bytes = 0
        for ch in text {
            let n = ch.utf8.count
            if bytes + n > maxBytes { break }
            out.append(ch)
            bytes += n
        }
        return out
    }

    private func sanitizedSnapshotLabel(_ raw: String) -> String {
        var s = raw.replacingOccurrences(of: "\0", with: "")
        s = s.replacingOccurrences(of: "/", with: "-")
        while s.contains("..") { s = s.replacingOccurrences(of: "..", with: "-") }
        s = s.trimmingCharacters(in: .whitespacesAndNewlines)
        if s == "." { s = "" }
        return truncatedUTF8(s, maxBytes: 80)
    }

    func snapshotsDir(folder: URL) -> URL {
        folder.appendingPathComponent("snapshots", isDirectory: true)
    }

    func listSnapshots(folder: URL) -> [Snapshot] {
        let dir = snapshotsDir(folder: folder)
        guard !isSymlink(dir) else { return [] }
        guard let items = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.isDirectoryKey, .contentModificationDateKey], options: []) else { return [] }
        var out: [Snapshot] = []
        for item in items {
            if isSymlink(item) { continue }
            guard (try? item.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) == true else { continue }
            let metaURL = item.appendingPathComponent("snapshot.json")
            let disk = item.appendingPathComponent("disk.img")
            guard fm.fileExists(atPath: metaURL.path) || fm.fileExists(atPath: disk.path) else { continue }
            var name = item.lastPathComponent
            var date = (try? item.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? Date(timeIntervalSince1970: 0)
            if let data = try? Data(contentsOf: metaURL),
               let meta = try? JSONDecoder().decode(SnapshotMeta.self, from: data) {
                let cleaned = sanitizedSnapshotLabel(meta.name)
                if !cleaned.isEmpty { name = cleaned }
                if let parsed = ISO8601DateFormatter().date(from: meta.date) { date = parsed }
            }
            out.append(Snapshot(name: name, date: date, folder: item))
        }
        return out.sorted { $0.date != $1.date ? $0.date < $1.date : $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    private func validatedSnapshotName(_ raw: String) throws -> String {
        let name = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !name.isEmpty else { throw EssplodeError.message("Give the snapshot a name.") }
        guard !name.contains("/"), !name.contains("\0"), name != ".", name != ".." else {
            throw EssplodeError.message("The snapshot name contains characters that cannot be used in a folder name.")
        }
        guard name.utf8.count <= 200 else { throw EssplodeError.message("The snapshot name is too long.") }
        return name
    }

    private func cloneFile(_ src: URL, _ dst: URL) throws {
        if clonefile(src.path, dst.path, 0) == 0 { return }
        let savedErrno = errno
        let out = try? runTool("/bin/cp", ["-c", src.path, dst.path])
        if let out, out.status == 0, fm.fileExists(atPath: dst.path) { return }
        try? fm.removeItem(at: dst)
        let cpText = out.map { $0.output.trimmingCharacters(in: .whitespacesAndNewlines) } ?? ""
        throw EssplodeError.message("Could not clone \(src.lastPathComponent) as an APFS clone (\(String(cString: strerror(savedErrno)))): \(cpText.isEmpty ? "cp -c failed" : cpText)")
    }

    private func makeSnapshot(folder: URL, name rawName: String, from source: URL) throws -> Snapshot {
        let name = try validatedSnapshotName(rawName)
        let dest = snapshotsDir(folder: folder).appendingPathComponent(name, isDirectory: true)
        guard !exists(dest) else {
            throw EssplodeError.message("A snapshot named \"\(name)\" already exists.")
        }
        let snapshots = snapshotsDir(folder: folder)
        guard !isSymlink(snapshots) else {
            throw EssplodeError.message("The snapshots folder is a symbolic link.")
        }
        try fm.createDirectory(at: dest, withIntermediateDirectories: true)
        do {
            let srcDisk = source.appendingPathComponent("disk.img")
            if fm.fileExists(atPath: srcDisk.path) { try cloneFile(srcDisk, dest.appendingPathComponent("disk.img")) }
            let srcVars = source.appendingPathComponent("vars.fd")
            if fm.fileExists(atPath: srcVars.path) { try cloneFile(srcVars, dest.appendingPathComponent("vars.fd")) }
            let settings = loadSettings(folder: folder)
            let meta = SnapshotMeta(name: name, date: ISO8601DateFormatter().string(from: Date()),
                                    cores: settings.cores, allowAdditionalCores: settings.allowAdditionalCores, memory: settings.memory,
                                    sound: settings.sound, microphone: settings.microphone,
                                    network: settings.network, networkMode: settings.networkMode.rawValue,
                                    portForwards: settings.portForwards)
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
            var data = try enc.encode(meta)
            data.append(0x0a)
            try data.write(to: dest.appendingPathComponent("snapshot.json"), options: .atomic)
        } catch {
            try? fm.removeItem(at: dest)
            throw error
        }
        if let snap = listSnapshots(folder: folder).first(where: { $0.folder.path == dest.path }) { return snap }
        return Snapshot(name: name, date: Date(), folder: dest)
    }

    func takeSnapshot(folder: URL, name rawName: String) throws -> Snapshot {
        if isRunningOnDisk(folder: folder) {
            throw EssplodeError.message("The machine is running. Shut it down first, then take a snapshot.")
        }
        guard fm.fileExists(atPath: folder.appendingPathComponent("disk.img").path) else {
            throw EssplodeError.message("No disk image (disk.img) to snapshot in \(folder.path).")
        }
        let lock = try lockDisk(folder: folder, action: "take a snapshot")
        defer { unlockDisk(lock) }
        let name = try validatedSnapshotName(rawName)
        return try makeSnapshot(folder: folder, name: name, from: folder)
    }

    private func autoSnapshotName(folder: URL, beforeRestoring snapshotName: String) -> String {
        let fmt = DateFormatter()
        fmt.locale = Locale(identifier: "en_US_POSIX")
        fmt.dateFormat = "yyyy-MM-dd HH-mm-ss"
        let cleaned = sanitizedSnapshotLabel(snapshotName)
        let short = cleaned.isEmpty ? "snapshot" : cleaned
        var candidate = "Before restoring \(short) \(fmt.string(from: Date()))"
        var n = 2
        while exists(snapshotsDir(folder: folder).appendingPathComponent(candidate)) {
            candidate = "Before restoring \(short) \(fmt.string(from: Date())) \(n)"
            n += 1
        }
        return candidate
    }

    private func snapshotFolderChecked(folder: URL, snapshot: Snapshot) throws {
        let rootURL = snapshotsDir(folder: folder)
        guard !isSymlink(rootURL) else {
            throw EssplodeError.message("The snapshots folder is a symbolic link.")
        }
        guard !isSymlink(snapshot.folder) else {
            throw EssplodeError.message("That snapshot folder is a symbolic link.")
        }
        let lexicalRoot = rootURL.standardizedFileURL.path
        let lexicalTarget = snapshot.folder.standardizedFileURL.path
        let root = rootURL.resolvingSymlinksInPath().standardizedFileURL.path
        let target = snapshot.folder.resolvingSymlinksInPath().standardizedFileURL.path
        guard lexicalTarget.hasPrefix(lexicalRoot + "/"), !lexicalTarget.dropFirst(lexicalRoot.count + 1).contains("/"),
              target.hasPrefix(root + "/"), !target.dropFirst(root.count + 1).contains("/") else {
            throw EssplodeError.message("That snapshot is not in \(folder.appendingPathComponent("snapshots").path).")
        }
    }

    func restoreSnapshot(folder: URL, snapshot: Snapshot) throws {
        if isRunningOnDisk(folder: folder) {
            throw EssplodeError.message("The machine is running. Shut it down first, then restore a snapshot.")
        }
        let lock = try lockDisk(folder: folder, action: "restore a snapshot")
        defer { unlockDisk(lock) }
        try snapshotFolderChecked(folder: folder, snapshot: snapshot)
        let srcDisk = snapshot.folder.appendingPathComponent("disk.img")
        guard fm.fileExists(atPath: srcDisk.path) else {
            throw EssplodeError.message("Snapshot \"\(snapshot.name)\" has no disk.img.")
        }
        let curDisk = folder.appendingPathComponent("disk.img")
        let curVars = folder.appendingPathComponent("vars.fd")
        if fm.fileExists(atPath: curDisk.path) || fm.fileExists(atPath: curVars.path) {
            _ = try makeSnapshot(folder: folder, name: autoSnapshotName(folder: folder, beforeRestoring: snapshot.name), from: folder)
        }
        let stamp = UUID().uuidString
        let tmpDisk = folder.appendingPathComponent(".restore-disk-\(stamp)")
        let tmpVars = folder.appendingPathComponent(".restore-vars-\(stamp)")
        var madeVars = false
        do {
            try cloneFile(srcDisk, tmpDisk)
            let srcVars = snapshot.folder.appendingPathComponent("vars.fd")
            if fm.fileExists(atPath: srcVars.path) {
                try cloneFile(srcVars, tmpVars)
                madeVars = true
            }
        } catch {
            try? fm.removeItem(at: tmpDisk)
            try? fm.removeItem(at: tmpVars)
            throw error
        }
        if rename(tmpDisk.path, curDisk.path) != 0 {
            let text = errnoString()
            try? fm.removeItem(at: tmpDisk)
            if madeVars { try? fm.removeItem(at: tmpVars) }
            throw EssplodeError.message("Could not put the snapshot disk in place: \(text)")
        }
        // The disk identity has changed even if replacing vars fails.
        defer { try? fm.removeItem(at: tmpVars) }
        try discardSuspendedState(folder: folder)
        if madeVars && rename(tmpVars.path, curVars.path) != 0 {
            let text = errnoString()
            try? fm.removeItem(at: tmpVars)
            throw EssplodeError.message("The disk was restored, but vars.fd could not be put in place: \(text)")
        }
        var settings = loadSettings(folder: folder)
        var changed = false
        let metaURL = snapshot.folder.appendingPathComponent("snapshot.json")
        if let data = try? Data(contentsOf: metaURL),
           let meta = try? JSONDecoder().decode(SnapshotMeta.self, from: data) {
            if let cores = meta.cores {
                settings.cores = cores
                settings.allowAdditionalCores = meta.allowAdditionalCores ?? false
                changed = true
            }
            if let memory = meta.memory {
                settings.memory = memory
                changed = true
            }
            if let sound = meta.sound {
                settings.sound = sound
                changed = true
            }
            if let microphone = meta.microphone {
                settings.microphone = microphone
                changed = true
            }
            if let network = meta.network {
                settings.network = network
                changed = true
            }
            if let mode = NetworkMode.parse(meta.networkMode) {
                settings.network = mode == .nat
                changed = true
            }
            if let forwards = meta.portForwards {
                settings.portForwards = forwards
                changed = true
            }
        }
        if changed { try saveSettings(settings.normalized(), folder: folder) }
    }

    func deleteSnapshot(folder: URL, snapshot: Snapshot) throws {
        if isRunningOnDisk(folder: folder) {
            throw EssplodeError.message("The machine is running. Shut it down first, then delete a snapshot.")
        }
        let lock = try lockDisk(folder: folder, action: "delete a snapshot")
        defer { unlockDisk(lock) }
        try snapshotFolderChecked(folder: folder, snapshot: snapshot)
        guard exists(snapshot.folder) else {
            throw EssplodeError.message("Snapshot \"\(snapshot.name)\" no longer exists.")
        }
        try fm.removeItem(at: snapshot.folder)
    }

    func ensureFIFO(_ url: URL) throws {
        let path = url.path
        var st = stat()
        if stat(path, &st) == 0 {
            if (Int(st.st_mode) & 0o170000) == 0o010000 { return }
            try fm.removeItem(atPath: path)
        }
        if mkfifo(path, 0o644) != 0 {
            throw EssplodeError.message("mkfifo \(path): \(errnoString())")
        }
    }

    private func pidPath(folder: URL) -> URL {
        Paths.runDir.appendingPathComponent(Paths.hash(folder.path) + ".pid")
    }

    /// Where on the screen the main window shows this machine's picture, for the machine's own window to grow out of and go back into.
    static func pictureURL(folder: URL) -> URL { Paths.runDir.appendingPathComponent(Paths.hash(folder.path) + ".picture") }

    func writePid(folder: URL, pid: Int32, owner: Int32? = getpid(), serial: Bool = false) {
        try? fm.createDirectory(at: Paths.runDir, withIntermediateDirectories: true)
        var text = "\(pid)\n\(folder.path)\n\(Int(Date().timeIntervalSince1970))\n"
        if let owner { text += "\(owner)\n" }
        if serial { text += "serial\n" }
        try? text.write(to: pidPath(folder: folder), atomically: true, encoding: .utf8)
    }

    /// Whether the run whose pid file is present was started with a serial port (COM3).
    /// Kept with the pid file so a reopened Essplode still knows not to suspend that machine.
    func readSerialSession(folder: URL) -> Bool {
        guard let text = try? String(contentsOf: pidPath(folder: folder), encoding: .utf8) else { return false }
        let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
        if lines.count > 1 && String(lines[1]) != folder.path { return false }
        return lines.dropFirst(3).contains("serial")
    }

    func startedAt(folder: URL) -> Date? {
        if let text = try? String(contentsOf: pidPath(folder: folder), encoding: .utf8) {
            let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
            if lines.count > 2, let epoch = Int(lines[2]) {
                return Date(timeIntervalSince1970: TimeInterval(epoch))
            }
        }
        let attrs = try? fm.attributesOfItem(atPath: pidPath(folder: folder).path)
        return attrs?[.modificationDate] as? Date
    }

    func readPid(folder: URL) -> Int32? {
        guard let text = try? String(contentsOf: pidPath(folder: folder), encoding: .utf8) else { return nil }
        let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
        guard let first = lines.first, let pid = Int32(first) else { return nil }
        if lines.count > 1 && String(lines[1]) != folder.path { return nil }
        return pid
    }

    func readOwnerPid(folder: URL) -> Int32? {
        guard let text = try? String(contentsOf: pidPath(folder: folder), encoding: .utf8) else { return nil }
        let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
        if lines.count > 1 && String(lines[1]) != folder.path { return nil }
        guard lines.count > 3, let owner = Int32(lines[3]) else { return nil }
        return owner
    }

    /// A copy of this app, or one from before it was renamed: both keep their machines in the same folder.
    static func isAppProcess(_ pid: Int32) -> Bool {
        let names = ["Essplode", "Cumpute"]
        guard pid > 0, kill(pid, 0) == 0 else { return false }
        var pathBuf = [CChar](repeating: 0, count: 4096)
        if proc_pidpath(pid, &pathBuf, UInt32(pathBuf.count)) > 0 {
            if names.contains(URL(fileURLWithPath: String(cString: pathBuf)).lastPathComponent) { return true }
        }
        var nameBuf = [CChar](repeating: 0, count: 256)
        if proc_name(pid, &nameBuf, UInt32(nameBuf.count)) > 0 {
            if names.contains(String(cString: nameBuf)) { return true }
        }
        return false
    }

    func hasLiveOtherOwner(folder: URL) -> Bool {
        guard let owner = readOwnerPid(folder: folder), owner != getpid() else { return false }
        return Self.isAppProcess(owner)
    }

    func removePid(folder: URL) {
        try? fm.removeItem(at: pidPath(folder: folder))
    }

    func suspendSavedAfterStart(folder: URL) -> Bool {
        guard let started = try? pidPath(folder: folder).resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate,
              let saved = try? suspendURL(folder: folder).resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate else { return false }
        return saved > started
    }

    /// Whether the last run in log.txt ended with superfast's clean-exit stats line (src/main.c:495)
    /// and neither halted unexpectedly (src/main.c:506) nor suspended (src/suspend.c:619). Reads only the tail.
    /// Note: ACPI S4 hibernation (exit 4) writes the same stats line in src/main.c and cannot be told apart here.
    func logShowsCleanShutdown(folder: URL) -> Bool {
        let url = folder.appendingPathComponent("log.txt")
        guard let h = try? FileHandle(forReadingFrom: url) else { return false }
        defer { try? h.close() }
        guard let size = try? h.seekToEnd(), size > 0 else { return false }
        let tail: UInt64 = 65536
        if size > tail { try? h.seek(toOffset: size - tail) } else { try? h.seek(toOffset: 0) }
        guard let data = try? h.readToEnd(), !data.isEmpty else { return false }
        let text = String(decoding: data, as: UTF8.self)
        let run: Substring
        if let r = text.range(of: "\n== started ", options: .backwards) {
            run = text[r.upperBound...]
        } else if text.hasPrefix("== started ") {
            run = text[...]
        } else {
            run = text[...]
        }
        var sawMain = false
        for line in run.split(whereSeparator: \.isNewline) {
            if line.hasPrefix("main: halted at rip ") || line.hasPrefix("suspend: suspended to ") { return false }
            if line.hasPrefix("main: ") && line.contains(" s, core 0: ") && line.contains(" instructions interpreted") {
                sawMain = true
            }
        }
        return sawMain
    }

    func isRunningOnDisk(folder: URL) -> Bool {
        guard let pid = readPid(folder: folder) else { return false }
        if kill(pid, 0) == 0 { return true }
        // After Quit Now or a relaunch there is no child exit handler. Superfast
        // atomically publishes a completed checkpoint just before exiting 5.
        if suspendSavedAfterStart(folder: folder) {
            var settings = loadSettings(folder: folder)
            settings.suspended = true
            try? saveSettings(settings, folder: folder)
        }
        return false
    }

    func resolveInputPath(_ path: String, folder: URL) -> URL {
        let expanded = (path as NSString).expandingTildeInPath
        if expanded.hasPrefix("/") { return URL(fileURLWithPath: expanded).standardizedFileURL }
        let inFolder = folder.appendingPathComponent(expanded)
        if fm.fileExists(atPath: inFolder.path) { return inFolder.standardizedFileURL }
        let inRepo = Paths.repoPath.appendingPathComponent(expanded)
        if fm.fileExists(atPath: inRepo.path) { return inRepo.standardizedFileURL }
        return inFolder.standardizedFileURL
    }

    private func resolveShare(_ entry: String, folder: URL) -> String {
        if let eq = entry.firstIndex(of: "=") {
            let rest = entry[entry.index(after: eq)...]
            if !entry[..<eq].contains("/") {
                return String(entry[..<eq]) + "=" + resolveInputPath(String(rest), folder: folder).path
            }
        }
        return resolveInputPath(entry, folder: folder).path
    }

    func createDisk(at url: URL, size: String) throws {
        guard let bytes = parseDiskSize(size), bytes <= UInt64(Int64.max) else {
            throw EssplodeError.message("Choose a disk size such as 64G (a number with K, M, G or T).")
        }
        let fd = open(url.path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0o644)
        guard fd >= 0 else {
            throw EssplodeError.message("Cannot create \(url.path): \(errnoString())")
        }
        if ftruncate(fd, off_t(bytes)) != 0 {
            let text = errnoString()
            close(fd)
            try? fm.removeItem(at: url)
            throw EssplodeError.message("Cannot size \(url.path): \(text)")
        }
        close(fd)
    }

    func fileSize(_ url: URL) -> UInt64? {
        var st = stat()
        guard stat(url.path, &st) == 0, st.st_size >= 0 else { return nil }
        return UInt64(st.st_size)
    }

    func mainDiskSize(folder: URL) -> UInt64? {
        fileSize(diskURL(folder: folder))
    }

    func diskUsage(_ url: URL) -> (used: UInt64, capacity: UInt64)? {
        var st = stat()
        guard stat(url.path, &st) == 0, st.st_size >= 0, st.st_blocks >= 0 else { return nil }
        return (UInt64(st.st_blocks) * 512, UInt64(st.st_size))
    }

    func diskUsages(folder: URL) -> [DiskUsage] {
        let settings = loadSettings(folder: folder) // read once: diskURL(folder:) would read it again
        let main = settings.image.map { resolveInputPath($0, folder: folder) } ?? folder.appendingPathComponent("disk.img")
        var disks: [(String, URL)] = [("Main disk", main)]
        if let disk2 = settings.disk2 { disks.append(("Extra disk 2", resolveInputPath(disk2, folder: folder))) }
        if let disk3 = settings.disk3 { disks.append(("Extra disk 3", resolveInputPath(disk3, folder: folder))) }
        return disks.map { label, url in
            let usage = diskUsage(url)
            return DiskUsage(label: label, used: usage?.used, capacity: usage?.capacity)
        }
    }

    func createExtraDisk(folder: URL, size rawSize: String) throws -> URL {
        guard let bytes = parseDiskSize(rawSize) else {
            throw EssplodeError.message("Choose a disk size such as 64G (a number with K, M, G or T).")
        }
        var url = folder.appendingPathComponent("extra-disk.img")
        var n = 2
        while exists(url) {
            url = folder.appendingPathComponent("extra-disk-\(n).img")
            n += 1
        }
        try createDisk(at: url, size: String(bytes))
        return url
    }

    func growDisk(folder: URL, size rawSize: String) throws -> UInt64 {
        let disk = diskURL(folder: folder)
        guard let want = parseDiskSize(rawSize) else {
            throw EssplodeError.message("Enter a size such as 128G (a number with K, M, G or T).")
        }
        guard let length = off_t(exactly: want), want % 512 == 0 else {
            throw EssplodeError.message("Choose a supported disk size in multiples of 512 bytes.")
        }
        let fd = open(disk.path, O_RDWR | O_CLOEXEC)
        guard fd >= 0 else { throw EssplodeError.message("Cannot open \(disk.path): \(errnoString())") }
        defer { close(fd) }
        guard flock(fd, LOCK_EX | LOCK_NB) == 0 else {
            throw EssplodeError.message("Cannot lock \(disk.path). Shut down any machine using it first.")
        }
        var info = stat()
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG else {
            throw EssplodeError.message("Cannot read disk image size at \(disk.path).")
        }
        let have = UInt64(info.st_size)
        if want <= have {
            throw EssplodeError.message(want == have ? "The disk is already \(diskSizeText(have)); choose a larger size." : "The new size must be larger than the current \(diskSizeText(have)).")
        }
        guard ftruncate(fd, length) == 0 else {
            throw EssplodeError.message("Cannot grow \(disk.path): \(errnoString())")
        }
        guard fstat(fd, &info) == 0, info.st_size == length else {
            throw EssplodeError.message("Growing \(disk.path) did not produce the expected size.")
        }
        return want
    }

    func runTool(_ path: String, _ args: [String]) throws -> (status: Int32, output: String) {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: path)
        p.arguments = args
        let pipe = Pipe()
        p.standardOutput = pipe
        p.standardError = pipe
        do { try p.run() } catch {
            throw EssplodeError.message("Could not run \(path): \(error.localizedDescription)")
        }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        return (p.terminationStatus, String(data: data, encoding: .utf8) ?? "")
    }

    static func isUbuntu(_ os: String) -> Bool {
        os.lowercased().hasPrefix("ubuntu")
    }

    static func isFedora(_ os: String) -> Bool {
        os.lowercased().hasPrefix("fedora")
    }

    static func isHaiku(_ os: String) -> Bool {
        os.lowercased().hasPrefix("haiku")
    }

    static func isWindows7(_ os: String) -> Bool {
        os.lowercased().hasPrefix("windows 7")
    }

    static func isVista(_ os: String) -> Bool {
        os.lowercased().hasPrefix("windows vista")
    }

    /// The 64-bit edition; the 32-bit one is not supported.
    static func isXP(_ os: String) -> Bool {
        os.lowercased().hasPrefix("windows xp")
    }

    /// Where the disc keeps an answer file of its own (Autounattend.xml at the root, in the ISO 9660 file table); nil without one.
    static func answerFile(inISO url: URL) -> (offset: UInt64, length: Int)? {
        guard let f = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? f.close() }
        func read(_ offset: UInt64, _ count: Int) -> [UInt8]? {
            guard (try? f.seek(toOffset: offset)) != nil, let d = try? f.read(upToCount: count), d.count == count else { return nil }
            return [UInt8](d)
        }
        func le32(_ b: [UInt8], _ i: Int) -> Int { Int(b[i]) | Int(b[i + 1]) << 8 | Int(b[i + 2]) << 16 | Int(b[i + 3]) << 24 }
        guard let end = try? f.seekToEnd(), let pvd = read(16 * 2048, 2048), pvd[0] == 1, Array(pvd[1..<6]) == Array("CD001".utf8) else { return nil }
        let size = le32(pvd, 166)
        guard size > 0, size <= 1 << 20, let dir = read(UInt64(le32(pvd, 158)) * 2048, size) else { return nil }
        var i = 0
        while i + 33 < size {
            let record = Int(dir[i])
            if record == 0 { i = (i / 2048 + 1) * 2048; continue } // records do not cross sectors
            let n = Int(dir[i + 32])
            guard record >= 33 + n, i + record <= size else { return nil }
            let name = String(decoding: dir[(i + 33)..<(i + 33 + n)], as: UTF8.self).uppercased()
            if dir[i + 25] & 2 == 0 && ["AUTOUNATTEND.XML", "AUTOUNAT.XML"].contains(name.split(separator: ";").first.map(String.init) ?? "") {
                let offset = UInt64(le32(dir, i + 2)) * 2048, length = le32(dir, i + 10)
                return offset + UInt64(length) <= end ? (offset, length) : nil
            }
            i += record
        }
        return nil
    }

    /// Windows setup takes the answer file of whichever disc gets the lower drive letter, so one on the installer disc could win
    /// over Essplode's. The machine then gets a copy of the disc (it shares the space on APFS) whose answer file says nothing.
    static func withoutAnswerFile(_ iso: URL, folder: URL) throws -> URL {
        guard let found = answerFile(inISO: iso), found.length > 0, found.length <= 1 << 20 else { return iso }
        let copy = folder.appendingPathComponent("installer.iso")
        try FileManager.default.copyItem(at: iso.resolvingSymlinksInPath(), to: copy) // the disc, never a link to it: the copy is written to
        try FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: copy.path)
        var blank = Data("<?xml version=\"1.0\"?><unattend xmlns=\"urn:schemas-microsoft-com:unattend\"></unattend>".utf8)
        if blank.count > found.length { blank = Data() }
        blank.append(Data(repeating: 0x20, count: found.length - blank.count))
        let f = try FileHandle(forWritingTo: copy)
        defer { try? f.close() }
        try f.seek(toOffset: found.offset)
        try f.write(contentsOf: blank)
        return copy
    }

    /// Reads the ISO 9660 primary volume descriptor (sector 16, offset 32768) without spawning external tools.
    /// Returns the trimmed 32-byte volume identifier and a coarse OS family hint for validation and auto-selection.
    /// The file's first bytes, for telling what it is; nil if it cannot be read.
    private static func head(_ url: URL, _ count: Int) -> [UInt8]? {
        let fd = open(url.path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG else { return nil }
        var bytes = [UInt8](repeating: 0, count: count)
        let n = bytes.withUnsafeMutableBytes { pread(fd, $0.baseAddress, count, 0) }
        return n < 0 ? nil : Array(bytes.prefix(n))
    }
    /// What a file is when it is an archive someone may take for the image inside it.
    private static func archiveKind(_ b: [UInt8]) -> String? {
        if b.starts(with: [0x50, 0x4b, 3, 4]) || b.starts(with: [0x50, 0x4b, 5, 6]) { return "a zip archive" }
        if b.starts(with: Array("Rar!".utf8)) { return "a RAR archive" }
        if b.starts(with: [0x37, 0x7a, 0xbc, 0xaf, 0x27, 0x1c]) { return "a 7z archive" }
        if b.starts(with: [0x1f, 0x8b]) || b.starts(with: [0xfd, 0x37, 0x7a, 0x58, 0x5a]) || b.starts(with: Array("BZh".utf8))
            || b.starts(with: [0x28, 0xb5, 0x2f, 0xfd]) { return "a compressed file" }
        return nil
    }
    /// Why a file cannot go in a CD drive, or nil when it can: a disc has an ISO 9660 or UDF descriptor from sector 16 on.
    static func discProblem(_ url: URL) -> String? {
        let name = url.lastPathComponent
        guard let b = head(url, 32768 + 4 * 2048) else { return "“\(name)” could not be read." }
        for k in 0..<4 where b.count >= 32768 + k * 2048 + 6 {
            let at = 32768 + k * 2048 + 1
            if ["CD001", "BEA01", "NSR02", "NSR03"].contains(String(decoding: b[at..<at + 5], as: UTF8.self)) { return nil }
        }
        if let kind = archiveKind(b) { return "“\(name)” is \(kind), not a disc image. Unpack it first, then choose the .iso file inside." }
        if b.starts(with: [0] + [UInt8](repeating: 0xff, count: 10) + [0]) {
            return "“\(name)” is a raw CD copy (.bin). Convert it to an .iso file first."
        }
        return "“\(name)” is not a disc image Essplode can read. Choose an .iso file."
    }
    /// The installers for ARM computers say so in the disc's name: A64FRE on Microsoft's, arm64 or aarch64 on Linux ones.
    static func isARMDisc(_ url: URL) -> Bool {
        let names = (detectISO(url).label + " " + url.lastPathComponent).lowercased()
        return ["a64fre", "arm64", "aarch64"].contains { names.contains($0) }
    }
    /// Why a Windows Vista disc cannot start here, or nil when it can.
    static func vistaProblem(_ url: URL) -> String? {
        if WindowsDisc.startsOnUEFI(url) { return nil }
        return "“\(url.lastPathComponent)” can't start: it has no UEFI startup entry. Vista without a service pack never had one, and some copied discs lost theirs. Choose another 64-bit Vista disc with Service Pack 1 or 2."
    }
    /// Why a file cannot be a hard disk, or nil when it can. The machine writes to it, so a file of another kind would be ruined.
    static func diskProblem(_ url: URL) -> String? {
        let name = url.lastPathComponent
        guard let b = head(url, 512) else { return "“\(name)” could not be read." }
        if let kind = archiveKind(b) { return "“\(name)” is \(kind), not a disk image. Unpack it first, then choose the image inside." }
        let other: [(String, [UInt8])] = [("QEMU (qcow2)", [0x51, 0x46, 0x49, 0xfb]), ("VMware (vmdk)", Array("KDMV".utf8)), ("Hyper-V (vhdx)", Array("vhdxfile".utf8)),
                                          ("VirtualBox (vdi)", Array("<<< ".utf8))]
        if let o = other.first(where: { b.starts(with: $0.1) }) { return "“\(name)” is a \(o.0) disk. Essplode needs a raw disk image." }
        let size = (try? FileManager.default.attributesOfItem(atPath: url.resolvingSymlinksInPath().path)[.size] as? UInt64) ?? 0
        return size == 0 || size % 512 != 0 ? "“\(name)” is not a disk image: its size is not a whole number of 512-byte sectors." : nil
    }
    static func detectISO(_ url: URL) -> (family: String, label: String) {
        let fd = open(url.path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { return ("unknown", "") }
        defer { close(fd) }
        var pvd = [UInt8](repeating: 0, count: 2048)
        let n = pvd.withUnsafeMutableBytes { buf in
            pread(fd, buf.baseAddress, buf.count, off_t(32768))
        }
        guard n >= 72 else { return ("unknown", "") }
        let magic = Array("CD001".utf8)
        guard pvd[0] == 1, Array(pvd[1..<6]) == magic else { return ("unknown", "") }
        func asciiField(_ start: Int, _ length: Int) -> String {
            guard start + length <= n else { return "" }
            var end = start + length
            while end > start && (pvd[end - 1] == 0x20 || pvd[end - 1] == 0x00) { end -= 1 }
            return String(decoding: pvd[start..<end], as: UTF8.self)
        }
        let label = asciiField(40, 32)
        let lowerLabel = label.lowercased()
        let appID = asciiField(574, 128).lowercased()
        if lowerLabel.contains("ubuntu") { return ("ubuntu", label) }
        if (lowerLabel.contains("fedora") && (lowerLabel.contains("ws-live") || lowerLabel.contains("workstation-live")))
            || (appID.contains("fedora") && appID.contains("workstation-live")) {
            return ("fedora", label)
        }
        if lowerLabel.contains("fedora") { return ("fedora-other", label) }
        if lowerLabel.contains("haiku") { return ("haiku", label) }
        // Microsoft's Windows 7 discs: GRMCULXFRER_EN_DVD, GSP1RMCPRXFRER_EN_DVD, ...; the X before FRE or VOL marks 64-bit
        if lowerLabel.hasPrefix("grmc") || lowerLabel.hasPrefix("gsp1rmc") {
            return (lowerLabel.contains("xfre") || lowerLabel.contains("xvol") ? "windows7" : "windows7-32", label)
        }
        // Vista: LRMCXFRE_EN_DVD, LRMSPXFRE_EN_DVD, ... from Microsoft; copies made with other tools often have Vista in the name
        if lowerLabel.hasPrefix("lrm") {
            return (lowerLabel.contains("xfre") || lowerLabel.contains("xvol") ? "windowsvista" : "windowsvista-32", label)
        }
        // XP x64: CRMPXVOL_EN, CRMPXFPP_EN, ... from Microsoft: P for Professional, X for 64-bit. 32-bit: GRTMPVOL_EN, VRMPVOL_EN, VX2PVOL_EN, ...
        if lowerLabel.hasPrefix("crmpx") { return ("windowsxp", label) }
        if ["grtm", "vrmp", "vrmh", "vx2p", "vx2h", "wxp", "wxh", "xrmp", "xrmh"].contains(where: { lowerLabel.hasPrefix($0) }) { return ("windowsxp-32", label) }
        if lowerLabel.contains("vista") { return ("windowsvista", label) }
        if lowerLabel.contains("windows") || lowerLabel.contains("win10") || lowerLabel.contains("win11")
            || lowerLabel.contains("esd-iso") || lowerLabel.contains("x64fre")
            || lowerLabel.contains("cccoma") || lowerLabel.contains("ccsa")
            || lowerLabel.contains("cena_x64") || lowerLabel.contains("cpba_x64") {
            return ("windows", label)
        }
        let meta = [asciiField(8, 32), asciiField(318, 128), asciiField(446, 128), appID]
            .joined(separator: " ")
            .lowercased()
        if meta.contains("ubuntu") { return ("ubuntu", label) }
        if meta.contains("microsoft") || meta.contains("oscdimg") || meta.contains("windows") {
            return ("windows", label)
        }
        return ("unknown", label)
    }

    static func sanitizedLinuxUser(from raw: String = NSUserName()) -> String {
        let allowed = Set("abcdefghijklmnopqrstuvwxyz0123456789_-")
        var s = raw.lowercased().filter { allowed.contains($0) }
        while let first = s.first, !((first >= "a" && first <= "z") || first == "_") {
            s.removeFirst()
        }
        s = String(s.prefix(32))
        return s.isEmpty || s == "root" ? "user" : s
    }

    static func sanitizedHostname(from raw: String) -> String {
        var out = ""
        var lastWasDash = true
        for scalar in raw.lowercased().unicodeScalars { // scalars, not Characters: "b\u{301}" must not pass as "b"
            if scalar.isASCII, (scalar >= "a" && scalar <= "z") || (scalar >= "0" && scalar <= "9") {
                out.unicodeScalars.append(scalar)
                lastWasDash = false
            } else if !lastWasDash {
                out.append("-")
                lastWasDash = true
            }
        }
        out = String(out.prefix(63))
        while out.hasSuffix("-") { out.removeLast() }
        return out.isEmpty ? "essplode" : out
    }

    static func sanitizedTimeZone(_ raw: String = TimeZone.current.identifier) -> String {
        let allowed = Set("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789/_+-")
        guard !raw.isEmpty, !raw.hasPrefix("-"), !raw.hasPrefix("/"), !raw.contains(".."),
              raw.allSatisfy({ allowed.contains($0) }) else { return "UTC" }
        return raw
    }

    static func ksQuoted(_ raw: String) -> String {
        var out = "\""
        for scalar in raw.unicodeScalars {
            switch scalar {
            case "\\": out += "\\\\"
            case "\"": out += "\\\""
            case ":", "\0", "\r", "\n", "\t": continue // ':' is the /etc/passwd field delimiter rejected by useradd -c
            default:
                if scalar.value < 0x20 || scalar.value == 0x7f || (0x80...0x9f).contains(scalar.value)
                    || scalar.value == 0x2028 || scalar.value == 0x2029 {
                    continue
                }
                out.unicodeScalars.append(scalar)
            }
        }
        out += "\""
        return out
    }

    static func yamlQuoted(_ raw: String) -> String {
        var out = "\""
        for scalar in raw.unicodeScalars {
            switch scalar {
            case "\\": out += "\\\\"
            case "\"": out += "\\\""
            case "\n": out += "\\n"
            case "\r": out += "\\r"
            case "\t": out += "\\t"
            case "\0": continue
            default:
                if scalar.value < 0x20 || scalar.value == 0x7f {
                    out += String(format: "\\x%02x", scalar.value)
                } else if (0x80...0x9f).contains(scalar.value) || scalar.value == 0x2028 || scalar.value == 0x2029 {
                    out += String(format: "\\u%04x", scalar.value) // C1 controls and Unicode line breaks: never raw in YAML
                } else {
                    out.unicodeScalars.append(scalar)
                }
            }
        }
        out += "\""
        return out
    }

    private func replacePlaceholders(in template: String, with values: [String: String]) -> String {
        var out = ""
        var i = template.startIndex
        while i < template.endIndex {
            if template[i] == "@",
               let matched = values.first(where: { template[i...].hasPrefix($0.key) }) {
                out += matched.value
                i = template.index(i, offsetBy: matched.key.count)
            } else {
                out.append(template[i])
                i = template.index(after: i)
            }
        }
        return out
    }

    private func sanitizedUser() -> String {
        let allowed = Set("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")
        let s = String(NSUserName().filter { allowed.contains($0) }.prefix(20))
        return s.isEmpty ? "user" : s
    }

    private func windowsTimeZone() -> String {
        if let link = try? fm.destinationOfSymbolicLink(atPath: "/etc/localtime"), link.contains("America/Phoenix") {
            return "US Mountain Standard Time"
        }
        let offset = TimeZone.current.secondsFromGMT() / 3600
        let map: [Int: String] = [-8: "Pacific Standard Time", -7: "Mountain Standard Time", -6: "Central Standard Time",
                                  -5: "Eastern Standard Time", 0: "GMT Standard Time", 1: "W. Europe Standard Time"]
        return map[offset] ?? "UTC"
    }

    private func copyReplacing(_ src: URL, _ dst: URL) throws {
        if fm.fileExists(atPath: dst.path) { try fm.removeItem(at: dst) }
        try fm.copyItem(at: src, to: dst)
    }

    private func copyTreeCloned(_ src: URL, _ dst: URL) throws {
        var st = stat()
        guard lstat(src.path, &st) == 0 else { throw EssplodeError.message("Cannot read \(src.path): \(errnoString())") }
        let mode = Int(st.st_mode) & 0o170000
        if mode == 0o040000 {
            guard mkdir(dst.path, 0o755) == 0 else {
                throw EssplodeError.message("Cannot create \(dst.path): \(errnoString())")
            }
            let items = try fm.contentsOfDirectory(at: src, includingPropertiesForKeys: nil, options: [])
            for item in items {
                try copyTreeCloned(item, dst.appendingPathComponent(item.lastPathComponent))
            }
            return
        }
        if mode == 0o120000 {
            let target = try fm.destinationOfSymbolicLink(atPath: src.path)
            try fm.createSymbolicLink(atPath: dst.path, withDestinationPath: target)
            return
        }
        if clonefile(src.path, dst.path, 0) == 0 { return }
        let err = errno
        if err == ENOTSUP || err == EXDEV {
            if exists(dst) { try fm.removeItem(at: dst) }
            try fm.copyItem(at: src, to: dst)
            return
        }
        throw EssplodeError.message("Could not clone \(src.lastPathComponent): \(String(cString: strerror(err)))")
    }

    func duplicateMachine(folder source: URL) throws -> Machine {
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: source.path, isDirectory: &isDir), isDir.boolValue else {
            throw EssplodeError.message("The machine folder no longer exists: \(source.path)")
        }
        let disk = source.appendingPathComponent("disk.img")
        var lock: Int32?
        if exists(disk) { lock = try lockDisk(folder: source, action: "duplicate it") }
        defer { if let lock { unlockDisk(lock) } }
        let settings = loadSettings(folder: source)
        var base = settings.name.flatMap { $0.isEmpty ? nil : $0 } ?? source.lastPathComponent
        if base.contains("/") || base.contains(":") || base == "." || base == ".." { base = source.lastPathComponent }
        let parent = source.deletingLastPathComponent()
        var dest = parent
        var name = ""
        var n = 1
        while true {
            let candidate = n == 1 ? "\(base) copy" : "\(base) copy \(n)"
            let url = parent.appendingPathComponent(candidate, isDirectory: true)
            if mkdir(url.path, 0o755) == 0 {
                dest = url
                name = candidate
                break
            }
            if errno != EEXIST {
                throw EssplodeError.message("Cannot create \(url.path): \(errnoString())")
            }
            n += 1
        }
        do {
            let skip: Set<String> = ["suspend.sfs", "log.txt", "serial.txt", "ctl", "snapshots"]
            let items = try fm.contentsOfDirectory(at: source, includingPropertiesForKeys: nil, options: [])
            for item in items {
                if skip.contains(item.lastPathComponent) { continue }
                try copyTreeCloned(item, dest.appendingPathComponent(item.lastPathComponent))
            }
            var copy = settings
            copy.name = name
            copy.suspended = nil
            // Extra disks and CDs kept in the machine's own folder are stored as absolute paths: point the copy at its own clones.
            let inside = source.standardizedFileURL.path + "/"
            func moved(_ path: String?) -> String? {
                guard let path, path.hasPrefix("/") || path.hasPrefix("~") else { return path }
                let full = URL(fileURLWithPath: (path as NSString).expandingTildeInPath).standardizedFileURL.path
                return full.hasPrefix(inside) ? dest.appendingPathComponent(String(full.dropFirst(inside.count))).path : path
            }
            copy.image = moved(copy.image)
            copy.disk2 = moved(copy.disk2)
            copy.disk3 = moved(copy.disk3)
            copy.cd = moved(copy.cd)
            copy.cd2 = moved(copy.cd2)
            copy.cd3 = moved(copy.cd3)
            copy.cd4 = moved(copy.cd4)
            try saveSettings(copy, folder: dest)
        } catch {
            try? fm.removeItem(at: dest)
            throw error
        }
        let saved = loadSettings(folder: dest)
        return Machine(id: dest.path, name: saved.name ?? name, os: saved.os ?? "Windows 11",
                       folder: dest, isAppSupport: true, settings: saved)
    }

    func createMachine(name rawName: String, os: String, isoPath: String, diskSize: String, password: String? = nil, user chosenUser: String? = nil, edition: String? = nil) throws -> Machine {
        let name = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !name.isEmpty else { throw EssplodeError.message("Give the machine a name.") }
        guard !name.contains("/") && !name.contains(":") && name != "." && name != ".." else {
            throw EssplodeError.message("The machine name contains characters that cannot be used in a folder name.")
        }
        let folder = Paths.machinesDir.appendingPathComponent(name, isDirectory: true)
        if fm.fileExists(atPath: folder.path) { throw EssplodeError.message("A machine named \"\(name)\" already exists.") }
        if Self.isARMDisc(URL(fileURLWithPath: (isoPath as NSString).expandingTildeInPath)) { throw EssplodeError.message("That installer is for ARM computers. Get the 64-bit PC version (x64 or amd64).") }
        if Self.isFedora(os) {
            return try createFedoraMachine(name: name, os: os, isoPath: isoPath, diskSize: diskSize, password: password, user: chosenUser, folder: folder)
        }
        if Self.isUbuntu(os) {
            return try createUbuntuMachine(name: name, os: os, isoPath: isoPath, diskSize: diskSize, password: password, user: chosenUser, folder: folder)
        }
        if Self.isHaiku(os) {
            return try createHaikuMachine(name: name, os: os, isoPath: isoPath, diskSize: diskSize, folder: folder)
        }
        if Self.isXP(os) {
            return try createXPMachine(name: name, os: os, isoPath: isoPath, diskSize: diskSize, folder: folder)
        }
        let isoURL = URL(fileURLWithPath: (isoPath as NSString).expandingTildeInPath).standardizedFileURL
        guard !isoPath.isEmpty, fm.fileExists(atPath: isoURL.path) else { throw EssplodeError.message("Choose a Windows ISO.") }
        if let problem = Self.discProblem(isoURL) { throw EssplodeError.message(problem) }
        let detected = Self.detectISO(isoURL)
        if detected.family == "windowsxp-32" {
            throw EssplodeError.message("That is a 32-bit Windows XP disc (\"\(detected.label)\"). Only Windows XP Professional x64 Edition is supported.")
        }
        if detected.family == "windowsxp" {
            throw EssplodeError.message("That looks like a Windows XP disc (\"\(detected.label)\"). Choose another ISO or switch the system to Windows XP x64.")
        }
        if detected.family == "ubuntu" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like an Ubuntu installer ISO\(label). Choose a Windows ISO or switch OS to Ubuntu.")
        }
        if detected.family == "fedora" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label). Choose a Windows ISO or switch OS to Fedora.")
        }
        if detected.family == "fedora-other" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label). Choose a Windows ISO.")
        }
        if detected.family == "haiku" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Haiku installer ISO\(label). Choose a Windows ISO or switch OS to Haiku.")
        }
        let windows7 = Self.isWindows7(os)
        if detected.family == "windows7-32" {
            throw EssplodeError.message("That is a 32-bit Windows 7 disc (\"\(detected.label)\"). Choose a 64-bit one.")
        }
        if detected.family == "windows7" && !windows7 {
            throw EssplodeError.message("That looks like a Windows 7 disc (\"\(detected.label)\"). Choose another ISO or switch the system to Windows 7.")
        }
        let vista = Self.isVista(os)
        if detected.family == "windowsvista-32" {
            throw EssplodeError.message("That is a 32-bit Windows Vista disc (\"\(detected.label)\"). Choose a 64-bit one with Service Pack 1 or 2.")
        }
        if detected.family == "windowsvista" && !vista {
            throw EssplodeError.message("That looks like a Windows Vista disc (\"\(detected.label)\"). Choose another ISO or switch the system to Windows Vista.")
        }
        if vista, let problem = Self.vistaProblem(isoURL) { throw EssplodeError.message(problem) }
        if let edition, WindowsEdition.setupKeys[edition] == nil {
            throw EssplodeError.message("Essplode installs Windows Home or Windows Pro, not \(edition).")
        }
        var image: WindowsEdition? // which one to install; nil leaves the answer file's own choice, Pro by name
        if !vista && !windows7 {
            let found = WindowsDisc.editions(isoURL)
            image = [edition, WindowsEdition.pro, WindowsEdition.home].compactMap { $0 }.lazy.compactMap { id in found.first { $0.id == id } }.first
            if image == nil && !found.isEmpty {
                throw EssplodeError.message("This disc has neither Windows Home nor Windows Pro on it. Choose another ISO.")
            }
        }
        let repo = Paths.setupFiles
        let templateURL = repo.appendingPathComponent(vista ? "tools/vista/autounattend.xml" : windows7 ? "tools/win7/autounattend.xml" : "tools/win11/autounattend.xml")
        guard let template = try? String(contentsOf: templateURL, encoding: .utf8) else {
            throw EssplodeError.message(Self.incomplete(templateURL.path))
        }
        guard Paths.firmware("edk2-x86_64-code.fd") != nil else { // the vars template is optional: Paths.makeVars makes a blank store without one
            throw EssplodeError.message("Firmware not found in the app bundle or \(Paths.firmwareDir).")
        }
        guard fm.fileExists(atPath: repo.appendingPathComponent("drv/out/cd/sfkm.inf").path) else {
            throw EssplodeError.message(Self.incomplete(repo.appendingPathComponent("drv/out/cd/sfkm.inf").path))
        }
        if windows7 && !fm.fileExists(atPath: repo.appendingPathComponent("drv/out/cd/win7/setup7.cmd").path) {
            throw EssplodeError.message(Self.incomplete(repo.appendingPathComponent("drv/out/cd/win7/setup7.cmd").path))
        }
        if vista && !fm.fileExists(atPath: repo.appendingPathComponent("drv/out/cd/vista/setup6.cmd").path) {
            throw EssplodeError.message(Self.incomplete(repo.appendingPathComponent("drv/out/cd/vista/setup6.cmd").path))
        }
        var created = false
        do {
            try fm.createDirectory(at: folder, withIntermediateDirectories: true)
            created = true
            let vars = folder.appendingPathComponent("vars.fd")
            try Paths.makeVars(at: vars)
            try createDisk(at: folder.appendingPathComponent("disk.img"), size: diskSize)
            let stage = folder.appendingPathComponent("setup", isDirectory: true)
            try fm.createDirectory(at: stage, withIntermediateDirectories: true)
            let drvCD = repo.appendingPathComponent("drv/out/cd", isDirectory: true)
            if let items = try? fm.contentsOfDirectory(at: drvCD, includingPropertiesForKeys: nil) {
                for item in items { try copyReplacing(item, stage.appendingPathComponent(item.lastPathComponent)) }
            }
            // The app keeps the OpenGL files only on the guest tools disc (app/build.sh).
            if fm.fileExists(atPath: stage.appendingPathComponent("opengl.cmd").path),
               !["sfgl.dll", "sfgl32.dll"].allSatisfy({ fm.fileExists(atPath: stage.appendingPathComponent($0).path) }) {
                let out = try runTool("/usr/bin/tar", ["-xf", try guestToolsISO().path, "-C", stage.path, "sfgl.dll", "sfgl32.dll"])
                if out.status != 0 { throw EssplodeError.message(Self.incomplete("sfgl.dll")) }
            }
            for rel in ["drv/cd/setup.cmd", "drv/cd/remove.cmd", "tools/win11/startup.nsh"] {
                let src = repo.appendingPathComponent(rel)
                if fm.fileExists(atPath: src.path) {
                    try copyReplacing(src, stage.appendingPathComponent(src.lastPathComponent))
                }
            }
            var xml = template.replacingOccurrences(of: "@USER@", with: sanitizedUser())
                .replacingOccurrences(of: "@TZ@", with: windowsTimeZone())
            if os.contains("10") { xml = xml.replacingOccurrences(of: "Windows 11 Pro", with: "Windows 10 Pro") }
            if let image, let key = WindowsEdition.setupKeys[image.id] { // by number: the image's name need not be the one expected
                xml = xml.replacingOccurrences(of: "<Key>/IMAGE/NAME</Key><Value>\(os.contains("10") ? "Windows 10 Pro" : "Windows 11 Pro")</Value>",
                                               with: "<Key>/IMAGE/INDEX</Key><Value>\(image.index)</Value>")
                xml = xml.replacingOccurrences(of: WindowsEdition.setupKeys[WindowsEdition.pro]!, with: key)
            }
            try xml.write(to: stage.appendingPathComponent("autounattend.xml"), atomically: true, encoding: .utf8)
            let setupISO = folder.appendingPathComponent("setup.iso")
            if fm.fileExists(atPath: setupISO.path) { try fm.removeItem(at: setupISO) }
            let out = try runTool("/usr/bin/hdiutil", ["makehybrid", "-quiet", "-iso", "-joliet", "-default-volume-name", "SETUP", "-o", setupISO.path, stage.path])
            if out.status != 0 {
                throw EssplodeError.message("Could not build the setup disc: \(out.output.trimmingCharacters(in: .whitespacesAndNewlines))")
            }
            var s = MachineSettings()
            s.name = name
            s.os = os
            if !Self.isWindows7(os) && !Self.isVista(os) { s.cores = Host.windowsCores }
            s.cd = setupISO.path
            s.cd2 = try Self.withoutAnswerFile(isoURL, folder: folder).path
            s.diskSize = diskSize
            s.installing = true
            try saveSettings(s, folder: folder)
            return Machine(id: folder.path, name: name, os: os, folder: folder, isAppSupport: true, settings: s.normalized())
        } catch {
            if created { try? fm.removeItem(at: folder) }
            throw error
        }
    }

    private func createUbuntuMachine(name: String, os: String, isoPath: String, diskSize: String, password: String?, user chosenUser: String?, folder: URL) throws -> Machine {
        let isoURL = URL(fileURLWithPath: (isoPath as NSString).expandingTildeInPath).standardizedFileURL
        guard !isoPath.isEmpty, fm.fileExists(atPath: isoURL.path) else { throw EssplodeError.message("Choose an Ubuntu ISO.") }
        if let problem = Self.discProblem(isoURL) { throw EssplodeError.message(problem) }
        let detected = Self.detectISO(isoURL)
        if detected.family.hasPrefix("windows") {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Windows installer ISO\(label). Choose an Ubuntu ISO or switch OS to Windows.")
        }
        if detected.family == "fedora" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label). Choose an Ubuntu ISO or switch OS to Fedora.")
        }
        if detected.family == "fedora-other" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label). Choose an Ubuntu ISO.")
        }
        if detected.family == "haiku" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Haiku installer ISO\(label). Choose an Ubuntu ISO or switch OS to Haiku.")
        }
        let repo = Paths.setupFiles
        let autoinstallDir = repo.appendingPathComponent("tools/linux/autoinstall", isDirectory: true)
        let userDataURL = autoinstallDir.appendingPathComponent("user-data")
        let metaDataURL = autoinstallDir.appendingPathComponent("meta-data")
        guard let userDataTemplate = try? String(contentsOf: userDataURL, encoding: .utf8) else {
            throw EssplodeError.message(Self.incomplete(userDataURL.path))
        }
        guard let metaDataTemplate = try? String(contentsOf: metaDataURL, encoding: .utf8) else {
            throw EssplodeError.message(Self.incomplete(metaDataURL.path))
        }
        let toolsDir = repo.appendingPathComponent("tools/linux", isDirectory: true)
        let toolFiles = ["install.sh", "sfagent.c", "sfagent.service", "sfresize", "sfresize-gnome", "README.md"]
        for file in toolFiles {
            let src = toolsDir.appendingPathComponent(file)
            guard fm.fileExists(atPath: src.path) else {
                throw EssplodeError.message(Self.incomplete(src.path))
            }
        }
        guard Paths.firmware("edk2-x86_64-code.fd") != nil else {
            throw EssplodeError.message("Firmware not found in the app bundle or \(Paths.firmwareDir).")
        }
        // The account is the Mac user's short name unless New Machine chose another; a chosen name is also its display name.
        let macUser = Self.sanitizedLinuxUser()
        let user = chosenUser.flatMap { $0.isEmpty ? nil : Self.sanitizedLinuxUser(from: $0) } ?? macUser
        let realname = Self.yamlQuoted(user == macUser ? NSFullUserName() : user)
        let host = Self.sanitizedHostname(from: name)
        let tz = TimeZone.current.identifier
        let passwordHash: String
        if let password, !password.isEmpty {
            passwordHash = ShaCrypt.sha512Crypt(password: password)
        } else {
            passwordHash = ShaCrypt.randomUnknowableHash()
        }
        let values: [String: String] = [
            "@USER@": user,
            "@REALNAME@": realname,
            "@HOST@": host,
            "@TZ@": tz,
            "@PASSWORD_HASH@": passwordHash,
        ]
        let userData = replacePlaceholders(in: userDataTemplate, with: values)
        let metaData = replacePlaceholders(in: metaDataTemplate, with: ["@HOST@": host])
        var created = false
        do {
            try fm.createDirectory(at: folder, withIntermediateDirectories: true)
            created = true
            let vars = folder.appendingPathComponent("vars.fd")
            try Paths.makeVars(at: vars)
            try createDisk(at: folder.appendingPathComponent("disk.img"), size: diskSize)
            let stage = folder.appendingPathComponent("setup-linux", isDirectory: true)
            let stageTools = stage.appendingPathComponent("tools", isDirectory: true)
            try fm.createDirectory(at: stageTools, withIntermediateDirectories: true)
            try userData.write(to: stage.appendingPathComponent("user-data"), atomically: true, encoding: .utf8)
            try metaData.write(to: stage.appendingPathComponent("meta-data"), atomically: true, encoding: .utf8)
            for file in toolFiles {
                try copyReplacing(toolsDir.appendingPathComponent(file), stageTools.appendingPathComponent(file))
            }
            let cidataISO = folder.appendingPathComponent("cidata.iso")
            if fm.fileExists(atPath: cidataISO.path) { try fm.removeItem(at: cidataISO) }
            let out = try runTool("/usr/bin/hdiutil", ["makehybrid", "-quiet", "-iso", "-joliet", "-default-volume-name", "CIDATA", "-o", cidataISO.path, stage.path])
            if out.status != 0 {
                throw EssplodeError.message("Could not build the CIDATA disc: \(out.output.trimmingCharacters(in: .whitespacesAndNewlines))")
            }
            var s = MachineSettings()
            s.name = name
            s.os = os
            s.cd = isoURL.path      // primary CD (AHCI port 1, -c): boots the Ubuntu installer first
            s.cd2 = cidataISO.path  // secondary CD (AHCI port 2, CD2): cloud-init autoinstall + guest tools
            s.hz = Host.screenHz    // match a hand-made Linux machine whose hz follows the Mac's screen
            s.diskSize = diskSize
            s.installing = true
            try saveSettings(s, folder: folder)
            return Machine(id: folder.path, name: name, os: os, folder: folder, isAppSupport: true, settings: s.normalized())
        } catch {
            if created { try? fm.removeItem(at: folder) }
            throw error
        }
    }

    private func createFedoraMachine(name: String, os: String, isoPath: String, diskSize: String, password: String?, user chosenUser: String?, folder: URL) throws -> Machine {
        let isoURL = URL(fileURLWithPath: (isoPath as NSString).expandingTildeInPath).standardizedFileURL
        guard !isoPath.isEmpty, fm.fileExists(atPath: isoURL.path) else { throw EssplodeError.message("Choose a Fedora ISO.") }
        if let problem = Self.discProblem(isoURL) { throw EssplodeError.message(problem) }
        let detected = Self.detectISO(isoURL)
        if detected.family.hasPrefix("windows") {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Windows installer ISO\(label). Choose a Fedora ISO or switch OS to Windows.")
        }
        if detected.family == "ubuntu" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like an Ubuntu installer ISO\(label). Choose a Fedora ISO or switch OS to Ubuntu.")
        }
        if detected.family == "fedora-other" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label), but unattended installation only supports Fedora Workstation Live.")
        }
        if detected.family == "haiku" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Haiku installer ISO\(label). Choose a Fedora ISO or switch OS to Haiku.")
        }
        let repo = Paths.setupFiles
        let ksURL = repo.appendingPathComponent("tools/linux/kickstart/ks.cfg")
        guard let ksTemplate = try? String(contentsOf: ksURL, encoding: .utf8) else {
            throw EssplodeError.message(Self.incomplete(ksURL.path))
        }
        let toolsDir = repo.appendingPathComponent("tools/linux", isDirectory: true)
        let toolFiles = ["install.sh", "sfagent.c", "sfagent.service", "sfresize", "sfresize-gnome", "README.md"]
        for file in toolFiles {
            let src = toolsDir.appendingPathComponent(file)
            guard fm.fileExists(atPath: src.path) else {
                throw EssplodeError.message(Self.incomplete(src.path))
            }
        }
        guard Paths.firmware("edk2-x86_64-code.fd") != nil else {
            throw EssplodeError.message("Firmware not found in the app bundle or \(Paths.firmwareDir).")
        }
        let macUser = Self.sanitizedLinuxUser()
        let user = chosenUser.flatMap { $0.isEmpty ? nil : Self.sanitizedLinuxUser(from: $0) } ?? macUser
        let realname = Self.ksQuoted(user == macUser ? NSFullUserName() : user)
        let host = Self.sanitizedHostname(from: name)
        let tz = Self.sanitizedTimeZone()
        let passwordHash: String
        if let password, !password.isEmpty {
            passwordHash = ShaCrypt.sha512Crypt(password: password)
        } else {
            passwordHash = ShaCrypt.randomUnknowableHash()
        }
        let values: [String: String] = [
            "@USER@": user,
            "@REALNAME@": realname,
            "@HOST@": host,
            "@TZ@": tz,
            "@PASSWORD_HASH@": passwordHash,
        ]
        let ksData = replacePlaceholders(in: ksTemplate, with: values)
        var created = false
        do {
            try fm.createDirectory(at: folder, withIntermediateDirectories: true)
            created = true
            let vars = folder.appendingPathComponent("vars.fd")
            try Paths.makeVars(at: vars)
            try createDisk(at: folder.appendingPathComponent("disk.img"), size: diskSize)
            let stage = folder.appendingPathComponent("setup-linux", isDirectory: true)
            let stageTools = stage.appendingPathComponent("tools", isDirectory: true)
            try fm.createDirectory(at: stageTools, withIntermediateDirectories: true)
            try ksData.write(to: stage.appendingPathComponent("ks.cfg"), atomically: true, encoding: .utf8)
            for file in toolFiles {
                try copyReplacing(toolsDir.appendingPathComponent(file), stageTools.appendingPathComponent(file))
            }
            let oemISO = folder.appendingPathComponent("oemdrv.iso")
            if fm.fileExists(atPath: oemISO.path) { try fm.removeItem(at: oemISO) }
            let out = try runTool("/usr/bin/hdiutil", ["makehybrid", "-quiet", "-iso", "-joliet", "-default-volume-name", "OEMDRV", "-o", oemISO.path, stage.path])
            if out.status != 0 {
                throw EssplodeError.message("Could not build the OEMDRV disc: \(out.output.trimmingCharacters(in: .whitespacesAndNewlines))")
            }
            var s = MachineSettings()
            s.name = name
            s.os = os
            s.cd = isoURL.path   // primary CD (AHCI port 1, -c): boots the Fedora Live installer first
            s.cd2 = oemISO.path  // secondary CD (AHCI port 2, CD2): OEMDRV kickstart + guest tools
            s.hz = Host.screenHz
            s.diskSize = diskSize
            s.installing = true
            try saveSettings(s, folder: folder)
            return Machine(id: folder.path, name: name, os: os, folder: folder, isAppSupport: true, settings: s.normalized())
        } catch {
            if created { try? fm.removeItem(at: folder) }
            throw error
        }
    }

    private func createHaikuMachine(name: String, os: String, isoPath: String, diskSize: String, folder: URL) throws -> Machine {
        let isoURL = URL(fileURLWithPath: (isoPath as NSString).expandingTildeInPath).standardizedFileURL
        guard !isoPath.isEmpty, fm.fileExists(atPath: isoURL.path) else { throw EssplodeError.message("Choose a Haiku ISO.") }
        if let problem = Self.discProblem(isoURL) { throw EssplodeError.message(problem) }
        let detected = Self.detectISO(isoURL)
        if detected.family.hasPrefix("windows") {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Windows installer ISO\(label). Choose a Haiku ISO or switch OS to Windows.")
        }
        if detected.family == "ubuntu" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like an Ubuntu installer ISO\(label). Choose a Haiku ISO or switch OS to Ubuntu.")
        }
        if detected.family == "fedora" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label). Choose a Haiku ISO or switch OS to Fedora.")
        }
        if detected.family == "fedora-other" {
            let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
            throw EssplodeError.message("That looks like a Fedora installer ISO\(label). Choose a Haiku ISO.")
        }
        guard Paths.firmware("edk2-x86_64-code.fd") != nil else {
            throw EssplodeError.message("Firmware not found in the app bundle or \(Paths.firmwareDir).")
        }
        let efi = try HaikuDisk.efiPartition(ofDisc: isoURL)
        var created = false
        do {
            try fm.createDirectory(at: folder, withIntermediateDirectories: true)
            created = true
            let vars = folder.appendingPathComponent("vars.fd")
            try Paths.makeVars(at: vars)
            let disk = folder.appendingPathComponent("disk.img")
            try createDisk(at: disk, size: diskSize)
            try HaikuDisk.prepare(disk, efi: efi)
            var s = MachineSettings()
            s.name = name
            s.os = os
            s.cd = isoURL.path // keep the installer disc attached for Haiku's interactive Installer
            s.settingUp = true
            s.usb = true       // enables xHCI and the virtual USB HID tablet (absolute pointer, no capture)
            s.diskSize = diskSize
            try saveSettings(s, folder: folder)
            return Machine(id: folder.path, name: name, os: os, folder: folder, isAppSupport: true, settings: s.normalized())
        } catch {
            if created { try? fm.removeItem(at: folder) }
            throw error
        }
    }

    /// Windows XP Professional x64 Edition, from its own disc and by hand: setup asks for the product key and the time zone.
    private func createXPMachine(name: String, os: String, isoPath: String, diskSize: String, folder: URL) throws -> Machine {
        let isoURL = URL(fileURLWithPath: (isoPath as NSString).expandingTildeInPath).standardizedFileURL
        guard !isoPath.isEmpty, fm.fileExists(atPath: isoURL.path) else { throw EssplodeError.message("Choose a Windows XP x64 ISO.") }
        if let problem = Self.discProblem(isoURL) { throw EssplodeError.message(problem) }
        let detected = Self.detectISO(isoURL)
        let label = detected.label.isEmpty ? "" : " (\"\(detected.label)\")"
        if detected.family == "windowsxp-32" {
            throw EssplodeError.message("That is a 32-bit Windows XP disc\(label). Only Windows XP Professional x64 Edition is supported.")
        }
        guard ["windowsxp", "windows", "unknown"].contains(detected.family) else { // copies made with other tools have any name
            throw EssplodeError.message("That does not look like a Windows XP x64 disc\(label). Choose another ISO or switch the system.")
        }
        _ = try Paths.seabios()
        var created = false
        do {
            try fm.createDirectory(at: folder, withIntermediateDirectories: true)
            created = true
            try createDisk(at: folder.appendingPathComponent("disk.img"), size: diskSize)
            var s = MachineSettings()
            s.name = name
            s.os = os
            s.settingUp = true
            s.cd = isoURL.path // stays in the drive: the empty disk makes the BIOS start from it, and later the disk comes first
            s.cores = 2
            s.memory = 4096
            s.diskSize = diskSize
            try saveSettings(s, folder: folder)
            return Machine(id: folder.path, name: name, os: os, folder: folder, isAppSupport: true, settings: s.normalized())
        } catch {
            if created { try? fm.removeItem(at: folder) }
            throw error
        }
    }
}

final class LogFollower: ObservableObject {
    @Published private(set) var logText = ""
    @Published private(set) var serialText = ""
    let folder: URL
    private var offsets: [String: UInt64] = [:]
    private var timer: Timer?
    private static let tailLimit = 128 * 1024

    var logURL: URL { folder.appendingPathComponent("log.txt") }
    var serialURL: URL { folder.appendingPathComponent("serial.txt") }

    var allText: String {
        func section(_ title: String, _ text: String) -> String {
            let body = text.hasSuffix("\n") || text.isEmpty ? text : text + "\n"
            return "== \(title) ==\n\(body)"
        }
        return section("log.txt (stderr)", logText) + section("serial.txt (COM1)", serialText)
    }

    init(folder: URL) {
        self.folder = folder
        logText = loadTail(logURL)
        serialText = loadTail(serialURL)
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in self?.poll() }
        RunLoop.main.add(t, forMode: .common)
        timer = t
    }

    deinit { timer?.invalidate() }

    func poll() {
        let (log, logReset) = readAppended(logURL)
        if logReset && !logText.isEmpty { logText = "" }
        if !log.isEmpty { logText = trimmed(logText + log) }
        let (serial, serialReset) = readAppended(serialURL)
        if serialReset && !serialText.isEmpty { serialText = "" }
        if !serial.isEmpty { serialText = trimmed(serialText + serial) }
    }

    private func loadTail(_ url: URL) -> String {
        guard let handle = try? FileHandle(forReadingFrom: url) else {
            offsets[url.path] = 0
            return ""
        }
        defer { try? handle.close() }
        let size = (try? handle.seekToEnd()) ?? 0
        let start = size > UInt64(Self.tailLimit) ? size - UInt64(Self.tailLimit) : 0
        handle.seek(toFileOffset: start)
        let data = (try? handle.readToEnd()) ?? Data()
        offsets[url.path] = start + UInt64(data.count)
        var text = String(decoding: data, as: UTF8.self)
        if start > 0, let nl = text.firstIndex(of: "\n") { text = String(text[text.index(after: nl)...]) }
        return text
    }

    private func readAppended(_ url: URL) -> (String, Bool) {
        guard let handle = try? FileHandle(forReadingFrom: url) else {
            offsets[url.path] = 0
            return ("", true)
        }
        defer { try? handle.close() }
        let size = (try? handle.seekToEnd()) ?? 0
        var offset = offsets[url.path] ?? 0
        var reset = false
        if size < offset { offset = 0; reset = true }
        if size == offset {
            offsets[url.path] = offset
            return ("", reset)
        }
        handle.seek(toFileOffset: offset)
        let data = (try? handle.readToEnd()) ?? Data()
        offsets[url.path] = offset + UInt64(data.count)
        return (String(decoding: data, as: UTF8.self), reset)
    }

    private func trimmed(_ text: String) -> String {
        guard text.count > Self.tailLimit else { return text }
        let drop = text.index(text.startIndex, offsetBy: text.count - Self.tailLimit)
        if let nl = text[drop...].firstIndex(of: "\n") { return String(text[text.index(after: nl)...]) }
        return String(text[drop...])
    }
}

final class MachineUsageMonitor: ObservableObject {
    @Published private(set) var cpuPercent: Double?
    @Published private(set) var memoryBytes: UInt64?
    private weak var manager: MachineManager?
    private var machine: Machine?
    private var timer: Timer?
    private var lastSample: ProcessUsage?
    private var lastPid: Int32?

    func configure(manager: MachineManager, machine: Machine) {
        self.manager = manager
        self.machine = machine
    }

    func start() {
        guard timer == nil else { return }
        lastSample = nil
        lastPid = nil
        cpuPercent = nil
        poll()
        let t = Timer(timeInterval: 2, repeats: true) { [weak self] _ in self?.poll() }
        RunLoop.main.add(t, forMode: .common)
        timer = t
    }

    func stop() {
        timer?.invalidate()
        timer = nil
        lastSample = nil
        lastPid = nil
        cpuPercent = nil
        memoryBytes = nil
    }

    deinit { timer?.invalidate() }

    func poll() {
        guard let manager, let machine, let pid = manager.pid(for: machine), let sample = processUsage(pid: pid) else {
            lastSample = nil
            lastPid = nil
            cpuPercent = nil
            memoryBytes = nil
            return
        }
        if pid != lastPid {
            lastSample = nil
            cpuPercent = nil
            lastPid = pid
        }
        cpuPercent = lastSample.flatMap { cpuUsagePercent(from: $0, to: sample) }
        memoryBytes = sample.memoryBytes
        lastSample = sample
    }
}

/// How far an installation is, as well as the Mac can tell. First the system is copied: the disk starts out empty, so what the
/// machine has written says how far that is. Then it is set up, which writes little: that goes by the clock, at the pace this Mac
/// copied. Only an estimate: installers do not tell how far they are.
enum InstallGauge {
    struct Course { let copied: Double, copying: Double, rest: Double } // bytes written when all is copied, and how many seconds both parts take
    /// Measured with installations by Essplode in December 2026.
    static func course(_ os: String) -> Course {
        if MachineStore.isUbuntu(os) { return Course(copied: 9.0e9, copying: 300, rest: 60) }
        if MachineStore.isFedora(os) { return Course(copied: 5.1e9, copying: 290, rest: 30) }
        if MachineStore.isVista(os) { return Course(copied: 9.0e9, copying: 150, rest: 270) }
        if MachineStore.isWindows7(os) { return Course(copied: 7.5e9, copying: 105, rest: 165) }
        return os.contains("11") ? Course(copied: 11.0e9, copying: 145, rest: 700) : Course(copied: 9.5e9, copying: 140, rest: 440)
    }
    /// From 0 to 0.97: full is only what is finished. `took`: how long the copying took; `since`: how long ago it was done.
    static func part(used: UInt64, os: String, took: Double, since: Double) -> Double {
        let c = course(os), written = Double(used) / c.copied
        let first = c.copying / (c.copying + c.rest) * 0.97
        if written < 1, since <= 0 { return first * written }
        let x = since / max(1, c.rest * min(6, max(0.5, took / c.copying)))
        return first + (0.97 - first) * (x < 0.85 ? x : 1 - 0.15 * exp((0.85 - x) / 0.15)) // later than expected: slower and slower
    }
    static func text(_ part: Double) -> String { part >= 0.95 ? "Installing, almost done" : part < 0.01 ? "Installing" : "Installing, about \(Int(part * 100))%" }
    static func short(_ part: Double) -> String { part >= 0.95 ? "Almost installed" : part < 0.01 ? "Installing" : "Installing, \(Int(part * 100))%" }
}

final class MachineManager: ObservableObject {
    /// Whether the firmware's messages say that it started a disc (it first tries the ones that cannot start).
    static func startsDisc(_ serial: Data) -> Bool {
        String(decoding: serial, as: UTF8.self).split(whereSeparator: \.isNewline).contains { $0.contains("BdsDxe: starting Boot") && $0.contains("DVD-ROM") }
    }

    let store = MachineStore()
    @Published var machines: [Machine] = []
    @Published private(set) var runningIDs: Set<String> = []
    @Published private(set) var busyMachineIDs: Set<String> = []
    /// Machines asked to shut down, and when. Forgotten after a while: a system may ignore it, and Stop has to work again.
    @Published private(set) var stopping: [String: Date] = [:]
    @Published private(set) var startedAts: [String: Date] = [:]
    @Published private(set) var serialMachineIDs: Set<String> = []
    @Published private(set) var mutedIDs: Set<String> = []
    @Published private(set) var disconnectedIDs: Set<String> = []
    @Published private(set) var restoreFailure: RestoreFailure?
    /// Running machines whose system is still being installed, and how far that is (InstallGauge).
    @Published private(set) var installs: [String: Double] = [:]
    /// Running machines whose window has not opened yet: this window shows their screen, live, and has the button that opens it.
    @Published private(set) var inside: Set<String> = []
    private var wasOut: Set<String> = [] // machines on their way through a restart with their window open
    private var measuring = false, measureAgain = false, ticks = 0
    private var copyingSince: [String: Date] = [:] // when the first files arrived: before that, setup may wait for an answer
    private var copied: [String: (took: Double, at: Date)] = [:] // when the copying was done
    /// Installations the user broke off, and when: the machine then ends as cleanly as after a finished one.
    private var brokenOff: [String: Date] = [:]
    /// The machine selected in the sidebar, so the Machine menu can act on it (wiring only).
    @Published var selectedMachineID: String?

    private var processes: [String: Process] = [:]
    private var timer: Timer?

    init() {
        reload()
        let t = Timer(timeInterval: 1, repeats: true) { [weak self] _ in
            guard let self else { return }
            self.refreshStates()
            self.ticks += 1
            if self.ticks % 4 == 0 { self.measureInstalls() }
        }
        RunLoop.main.add(t, forMode: .common)
        timer = t
    }

    private func measureInstalls() {
        let now = machines.filter { runningIDs.contains($0.id) && $0.settings.installing == true }
        guard !(now.isEmpty && installs.isEmpty) else { return }
        if measuring { measureAgain = true; return }
        measuring = true
        let store = store
        DispatchQueue.global(qos: .utility).async { [weak self] in
            var used: [String: UInt64] = [:]
            for m in now where !MachineManager.hasGuestTools(m.folder) { // they connect once the new system is up
                used[m.id] = store.diskUsage(store.diskURL(folder: m.folder))?.used ?? 0
            }
            DispatchQueue.main.async {
                guard let self else { return }
                self.measuring = false
                var found: [String: Double] = [:]
                for m in now {
                    guard self.runningIDs.contains(m.id), let bytes = used[m.id] else { continue }
                    let c = InstallGauge.course(m.os), start = self.startedAts[m.id] ?? Date()
                    if Double(bytes) > c.copied * 0.02, self.copyingSince[m.id] == nil, self.installs[m.id] != nil { self.copyingSince[m.id] = Date() }
                    if Double(bytes) >= c.copied, self.copied[m.id] == nil { // already so at the first look: nobody saw how long it took
                        self.copied[m.id] = self.copyingSince[m.id] != nil && self.installs[m.id] != nil ? (Date().timeIntervalSince(self.copyingSince[m.id]!) / 0.75, Date()) : (c.copying, min(Date(), start.addingTimeInterval(c.copying)))
                    }
                    let done = self.copied[m.id]
                    let p = InstallGauge.part(used: bytes, os: m.os, took: done?.took ?? 0, since: done.map { Date().timeIntervalSince($0.at) } ?? 0)
                    found[m.id] = max((p * 100).rounded(.down) / 100, self.installs[m.id] ?? 0) // files that setup deletes again do not count back
                }
                if found != self.installs { self.installs = found }
                if self.measureAgain { self.measureAgain = false; self.measureInstalls() }
            }
        }
    }

    /// Whether the Guest Tools have ever connected in this machine: superfast notes it in the log of each run, and a machine that
    /// had them once is remembered (with its folder's file number, so a new machine in the same place starts afresh).
    static func hasGuestTools(_ folder: URL) -> Bool {
        let key = "guestToolsSeen", path = folder.path
        guard let number = (try? FileManager.default.attributesOfItem(atPath: path))?[.systemFileNumber] as? Int else { return false }
        if (UserDefaults.standard.dictionary(forKey: key)?[path] as? Int) == number { return true }
        guard let log = try? Data(contentsOf: folder.appendingPathComponent("log.txt")),
              log.range(of: Data("guest tools: connected".utf8)) != nil else { return false }
        var seen = UserDefaults.standard.dictionary(forKey: key) ?? [:]
        seen[path] = number
        UserDefaults.standard.set(seen, forKey: key)
        return true
    }

    func reload() {
        machines = store.discoverMachines()
        refreshStates()
    }

    func moveMachine(id: String, to targetIndex: Int) {
        guard let from = machines.firstIndex(where: { $0.id == id }),
              machines.indices.contains(targetIndex),
              from != targetIndex else { return }
        let item = machines.remove(at: from)
        machines.insert(item, at: targetIndex)
        saveOrder()
    }

    private func saveOrder() {
        let saved = UserDefaults.standard.stringArray(forKey: MachineStore.orderKey) ?? []
        let merged = MachineStore.mergedOrder(visible: machines.map(\.id), saved: saved, defaultOrder: MachineStore.defaultOrder(of: machines))
        UserDefaults.standard.set(merged, forKey: MachineStore.orderKey)
    }

    /// Checks a machine not started by this Essplode. When its process has exited, runs the same
    /// end-of-run cleanup as processEnded once (removing its pid file so later polls skip it).
    func checkRunningOnDisk(_ machine: Machine, reaped: inout Bool) -> Bool {
        guard let pid = store.readPid(folder: machine.folder) else { return false }
        if kill(pid, 0) == 0 { return true }
        if store.hasLiveOtherOwner(folder: machine.folder) { return false }
        let suspended = store.suspendSavedAfterStart(folder: machine.folder)
        let clean = !suspended && store.logShowsCleanShutdown(folder: machine.folder)
        finishRun(machineID: machine.id, folder: machine.folder, pid: pid, exitStatus: suspended ? 5 : (clean ? 0 : -1), initialSettings: machine.settings, logOffset: nil)
        reaped = true
        return false
    }

    func checkRunningOnDisk(_ machine: Machine) -> Bool {
        var reaped = false
        let running = checkRunningOnDisk(machine, reaped: &reaped)
        if reaped { reload() }
        return running
    }

    func refreshStates() {
        var ids = Set<String>()
        var starts: [String: Date] = [:]
        var reaped = false
        for (index, m) in machines.enumerated() {
            if processes[m.id] != nil {
                // The termination handler owns cleanup, including the suspend result.
                ids.insert(m.id)
            } else if checkRunningOnDisk(m, reaped: &reaped) {
                ids.insert(m.id)
            }
            if ids.contains(m.id) {
                let shares = store.loadSettings(folder: m.folder).shares
                if shares != m.settings.shares { machines[index].settings.shares = shares }
                starts[m.id] = store.startedAt(folder: m.folder) ?? startedAts[m.id] ?? Date()
            }
        }
        if reaped || !runningIDs.subtracting(ids).isEmpty { machines = store.discoverMachines() }
        let waiting = Set(machines.filter { m in ids.contains(m.id) && pid(for: m).map(LiveScreen.isInside) == true }.map(\.id))
        if waiting != inside { inside = waiting }
        // A serial-port session outlives this app process too: the pid file remembers it so a reopened
        // Essplode does not try to suspend that machine on quit.
        var serial = Set<String>()
        for m in machines where ids.contains(m.id) {
            if processes[m.id] != nil ? serialMachineIDs.contains(m.id) : store.readSerialSession(folder: m.folder) {
                serial.insert(m.id)
            }
        }
        if serial != serialMachineIDs { serialMachineIDs = serial }
        if ids != runningIDs {
            runningIDs = ids
            copied = copied.filter { ids.contains($0.key) }
            copyingSince = copyingSince.filter { ids.contains($0.key) }
            if installs.keys.contains(where: { !ids.contains($0) }) { installs = installs.filter { ids.contains($0.key) } }
            measureInstalls()
        }
        let still = stopping.filter { ids.contains($0.key) && Date().timeIntervalSince($0.value) < 30 }
        if still != stopping { stopping = still }
        if starts != startedAts { startedAts = starts }
    }

    /// Its window was asked to open: known at once, not at the next look.
    func opened(_ id: String) {
        _ = inside.remove(id)
        if restartingIDs.contains(id) { wasOut.insert(id) }
    }

    /// Remember whether the window was open when Restart started, before shutdown removes the live shm.
    func noteRestart(_ machine: Machine) {
        restartingIDs.insert(machine.id)
        let isInside = inside.contains(machine.id) || pid(for: machine).map(LiveScreen.isInside) == true
        if !isInside { wasOut.insert(machine.id) } else { wasOut.remove(machine.id) }
    }

    func cancelRestart(_ id: String) {
        restartingIDs.remove(id)
        wasOut.remove(id)
    }

    func startedAt(_ machine: Machine) -> Date? { startedAts[machine.id] }

    func isRunning(_ machine: Machine) -> Bool {
        runningIDs.contains(machine.id) || (processes[machine.id]?.isRunning ?? false)
    }

    func pid(for machine: Machine) -> Int32? {
        if let process = processes[machine.id], process.isRunning { return process.processIdentifier }
        return store.readPid(folder: machine.folder)
    }

    func isBusy(_ machine: Machine) -> Bool { busyMachineIDs.contains(machine.id) || restartingIDs.contains(machine.id) }

    /// Machines between Restart's shut down and its start again. Suspend, Turn Off and Force Stop cancel it.
    @Published var restartingIDs: Set<String> = []
    /// Work that ends with the app, unlike the machines: an installation it helps along, a restart, a disk being made or copied.
    var hasWorkInHand: Bool {
        !busyMachineIDs.isEmpty || !restartingIDs.isEmpty || !stopping.isEmpty || !installs.isEmpty ||
            machines.contains { isRunning($0) && ($0.settings.installing == true || $0.settings.settingUp == true) }
    }
    func isRestarting(_ machine: Machine) -> Bool { restartingIDs.contains(machine.id) }

    func isMuted(_ machine: Machine) -> Bool { mutedIDs.contains(machine.id) }

    func isNetworkDisconnected(_ machine: Machine) -> Bool { disconnectedIDs.contains(machine.id) }

    private func ensureNotBusy(_ machine: Machine) throws {
        if busyMachineIDs.contains(machine.id) || restartingIDs.contains(machine.id) {
            throw EssplodeError.message("\(machine.name) is busy. Wait for the current operation to finish.")
        }
    }

    private func diskBusyError(_ machine: Machine, action: String) -> EssplodeError {
        .message("\(machine.name)'s disk image is in use by a running machine (perhaps started from Terminal). Shut it down first, then \(action).")
    }

    private func ensureSnapshotAllowed(_ machine: Machine, action: String) throws {
        try ensureNotBusy(machine)
        if isRunning(machine) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down first, then \(action).")
        }
        if store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw diskBusyError(machine, action: action)
        }
    }

    /// Puts the Guest Tools disc into the first CD drive: at once if the machine runs (true), else at its next start (false).
    func installGuestTools(machine: Machine) throws -> Bool {
        try ensureNotBusy(machine)
        if isRunning(machine) { // not saved: the next start has the machine's own disc again
            try sendControl(machine: machine, line: "cd insert \(store.guestToolsISO().path)")
            return true
        }
        if processes[machine.id] != nil || checkRunningOnDisk(machine) || store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down first.")
        }
        var settings = store.loadSettings(folder: machine.folder)
        if settings.suspended == true {
            throw EssplodeError.message("Resume and shut down before installing Guest Tools.")
        }
        _ = try store.guestToolsISO()
        settings.installGuestTools = true
        try store.saveSettings(settings, folder: machine.folder)
        reload()
        return false
    }

    private func prepareFirmwareMachine(folder: URL, vars: URL?, disk: URL, diskSize: String) throws {
        let fm = FileManager.default
        if let vars {
            try Paths.makeVars(at: vars) // a missing or empty vars.fd gets a fresh store (template copy, else blank); a non-empty one is kept
            var st = stat()
            if stat(vars.path, &st) == 0 { _ = chmod(vars.path, mode_t(Int(st.st_mode) | 0o200)) }
        }
        if !fm.fileExists(atPath: disk.path) { try store.createDisk(at: disk, size: diskSize) }
    }

    private func logSize(_ url: URL) -> UInt64 {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return 0 }
        defer { try? handle.close() }
        return (try? handle.seekToEnd()) ?? 0
    }

    private func logTextSince(_ url: URL, offset: UInt64) -> String {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return "" }
        defer { try? handle.close() }
        let size = (try? handle.seekToEnd()) ?? 0
        handle.seek(toFileOffset: min(offset, size))
        let data = (try? handle.readToEnd()) ?? Data()
        return String(decoding: data, as: UTF8.self)
    }

    private func appendLogHeader(_ url: URL) {
        let line = "\n== started \(Date())\n"
        guard let data = line.data(using: .utf8) else { return }
        let fd = open(url.path, O_WRONLY | O_CREAT | O_APPEND, 0o644)
        guard fd >= 0 else { return }
        _ = data.withUnsafeBytes { write(fd, $0.baseAddress, data.count) }
        close(fd)
    }

    /// bootFromCD: this start only, the firmware tries the CD drives before the disk (SF_BOOT=cd). The firmware's
    /// own boot order is left as it was, so the next ordinary start boots the disk again.
    func start(machine: Machine, bootFromCD: Bool = false, serialPort: String? = nil) throws {
        try ensureNotBusy(machine)
        if processes[machine.id] != nil || checkRunningOnDisk(machine) {
            throw EssplodeError.message("\(machine.name) is already running.")
        }
        let folder = machine.folder
        brokenOff[machine.id] = nil
        if store.diskInUse(url: store.diskURL(folder: folder)) {
            throw EssplodeError.message("\(machine.name) is already running (its disk image is in use).")
        }
        guard FileManager.default.fileExists(atPath: folder.path) else {
            throw EssplodeError.message("The machine folder no longer exists: \(folder.path)")
        }
        let settings = store.loadSettings(folder: folder)
        let headless = !(ProcessInfo.processInfo.environment["HEADLESS"] ?? "").isEmpty
        var plan = try store.launchPlan(settings: settings, folder: folder, headless: headless)
        if let serialPort {
            guard settings.image == nil, settings.suspended != true, !MachineStore.isXP(settings.os ?? ""),
                  MachineStore.serialPortChoices().contains(serialPort) else {
                throw EssplodeError.message("A USB serial port must be available and the machine must start from a full UEFI shutdown.")
            }
            plan = LaunchPlan(binary: plan.binary, args: plan.args + ["--serial-port", serialPort], env: plan.env)
            plan.env["SF_SUSPEND"] = ""
        }
        if bootFromCD {
            guard settings.image == nil, settings.suspended != true else {
                throw EssplodeError.message("\(machine.name) can only start from a CD after a full shutdown, not from a suspended state.")
            }
            plan.env["SF_BOOT"] = "cd"
        }
        // While its system is being installed the machine stays in this window until someone opens its own. "0", so an inherited one never leaks in.
        let keepOut = wasOut.remove(machine.id) != nil
        let setup = settings.installing == true || settings.settingUp == true
        plan.env["SF_INSIDE"] = setup && !headless && !keepOut && !Self.hasGuestTools(folder) ? "1" : "0"
        if settings.image == nil && settings.suspended != true {
            let vars = MachineStore.isXP(settings.os ?? "") ? nil : folder.appendingPathComponent("vars.fd")
            let disk = folder.appendingPathComponent("disk.img")
            try prepareFirmwareMachine(folder: folder, vars: vars, disk: disk, diskSize: settings.diskSize ?? "64g")
        }
        try store.ensureFIFO(folder.appendingPathComponent("ctl"))
        let logURL = folder.appendingPathComponent("log.txt")
        appendLogHeader(logURL)
        let resumeLogOffset = logSize(logURL)
        let ctlURL = folder.appendingPathComponent("ctl")
        let inFD = open(ctlURL.path, O_RDWR)
        guard inFD >= 0 else { throw EssplodeError.message("Cannot open \(ctlURL.path): \(errnoString())") }
        // Windows' serial port (COM1) goes to serial.txt: never into ctl, where it would be read back as commands
        let outFD = open(folder.appendingPathComponent("serial.txt").path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0o644)
        guard outFD >= 0 else { close(inFD); throw EssplodeError.message("Cannot open serial.txt in \(folder.path): \(errnoString())") }
        let errFD = open(logURL.path, O_WRONLY | O_CREAT | O_APPEND, 0o644)
        guard errFD >= 0 else { close(inFD); close(outFD); throw EssplodeError.message("Cannot open \(logURL.path): \(errnoString())") }
        let inHandle = FileHandle(fileDescriptor: inFD, closeOnDealloc: true)
        let outHandle = FileHandle(fileDescriptor: outFD, closeOnDealloc: true)
        let errHandle = FileHandle(fileDescriptor: errFD, closeOnDealloc: true)
        let p = Process()
        p.executableURL = plan.binary
        p.arguments = plan.args
        p.environment = plan.env
        p.currentDirectoryURL = folder
        p.standardInput = inHandle
        p.standardOutput = outHandle
        p.standardError = errHandle
        p.terminationHandler = { [weak self] proc in
            DispatchQueue.main.async {
                self?.processEnded(machineID: machine.id, folder: folder, process: proc, settings: settings, logOffset: resumeLogOffset)
            }
        }
        // Consume the one-shot flag before the child can persist live share edits.
        var consumedTools = false
        do {
            if settings.installGuestTools == true {
                var cleared = settings
                cleared.installGuestTools = nil
                try store.saveSettings(cleared, folder: folder)
                consumedTools = true
            }
            try p.run()
        } catch {
            if consumedTools { try? store.saveSettings(settings, folder: folder) }
            try? inHandle.close()
            try? outHandle.close()
            try? errHandle.close()
            throw EssplodeError.message("Could not start the machine: \(error.localizedDescription)")
        }
        processes[machine.id] = p
        if serialPort != nil { serialMachineIDs.insert(machine.id) } else { serialMachineIDs.remove(machine.id) }
        _ = mutedIDs.remove(machine.id) // a fresh superfast starts unmuted
        if settings.suspended != true { try? FileManager.default.removeItem(at: folder.appendingPathComponent("last.ppm")) } // a fresh boot: the suspend picture is stale
        if settings.suspended != true { _ = disconnectedIDs.remove(machine.id) } // a fresh superfast starts connected; a resumed one keeps its cable state (net.link)
        store.writePid(folder: folder, pid: p.processIdentifier, serial: serialPort != nil)
        stopping[machine.id] = nil // left from a Restart
        refreshStates() // the window shows it now, not at the next look
        if consumedTools {
            reload()
        } else {
            refreshStates()
        }
        if bootFromCD && MachineStore.isHaiku(settings.os ?? "") {
            // Haiku's loader does not know which drive it came from and starts the first Haiku it finds, which is the
            // installed one. Space opens its boot menu, where the CD can be chosen, but it looks for the key for only
            // 0.3 s: tap it from the start until the menu shows on COM1 (serial.txt).
            let pid = p.processIdentifier, serial = folder.appendingPathComponent("serial.txt")
            DispatchQueue.global(qos: .userInitiated).async {
                let fd = open(ctlURL.path, O_RDWR)
                guard fd >= 0 else { return }
                defer { close(fd) }
                let menu = Data("Haiku Boot Loader".utf8), bytes = Array("key 39\n".utf8)
                for _ in 0..<150 { // 15 s
                    if kill(pid, 0) != 0 { return }
                    if let data = try? Data(contentsOf: serial), data.range(of: menu) != nil { return }
                    _ = bytes.withUnsafeBytes { write(fd, $0.baseAddress, bytes.count) }
                    usleep(100_000)
                }
            }
        } else if settings.installing == true && settings.suspended != true && !osUsesVGPU(settings.os) && !MachineStore.isHaiku(settings.os ?? "") {
            // "Press any key to boot from CD" waits 5 s. The firmware says on COM1 (serial.txt) when it starts the disc: press Return
            // from then on, and stop before setup is up, where a key would press something. It has to be Return: a key after the first
            // opens the boot menu of Windows 7, which waits for ever, and the next Return starts setup from it.
            let pid = p.processIdentifier, serial = folder.appendingPathComponent("serial.txt"), bios = MachineStore.isXP(settings.os ?? "")
            DispatchQueue.global(qos: .userInitiated).async {
                let fd = open(ctlURL.path, O_RDWR)
                guard fd >= 0 else { return }
                defer { close(fd) }
                let bytes = Array((bios ? "key 39\n" : "key 1c\n").utf8)
                func press() { _ = bytes.withUnsafeBytes { write(fd, $0.baseAddress, bytes.count) } }
                if !bios {
                    var started = false
                    for _ in 0..<600 where !started { // up to a minute
                        if kill(pid, 0) != 0 { return }
                        started = (try? Data(contentsOf: serial)).map(MachineManager.startsDisc) ?? false
                        if !started { usleep(100_000) }
                    }
                    for _ in 0..<(started ? 10 : 0) {
                        if kill(pid, 0) != 0 { return }
                        press()
                        usleep(500_000)
                    }
                    return
                }
                for _ in 0..<20 { // the BIOS of Windows XP says nothing there
                    if kill(pid, 0) != 0 { break }
                    press()
                    sleep(1)
                }
            }
        } else if settings.installing == true && settings.suspended != true && MachineStore.isUbuntu(settings.os ?? "") {
            // Ubuntu's desktop installer asks for a final confirmation unless the kernel command line says
            // "autoinstall". GRUB prints its menu on COM1 (serial.txt): once it shows, edit the first entry, append the
            // word to its "linux /casper/vmlinuz --- quiet splash" line and boot it.
            let pid = p.processIdentifier, serial = folder.appendingPathComponent("serial.txt")
            DispatchQueue.global(qos: .background).async {
                let marker = Data("executed automatically".utf8)
                var seen = false
                for _ in 0..<240 { // up to two minutes; GRUB itself waits 30 s
                    if kill(pid, 0) != 0 { return }
                    if let data = try? Data(contentsOf: serial), data.range(of: marker) != nil { seen = true; break }
                    usleep(500_000)
                }
                guard seen else { return }
                let fd = open(ctlURL.path, O_RDWR)
                guard fd >= 0 else { return }
                defer { close(fd) }
                // e; down past "setparams", a blank line and "set gfxpayload" to the linux line; Ctrl-E; " autoinstall"; Ctrl-X
                for line in ["key 12", "key 150 150 150", "key +1d 12 -1d", "key 39", "type autoinstall", "key +1d 2d -1d"] {
                    if kill(pid, 0) != 0 { return }
                    let bytes = Array((line + "\n").utf8)
                    _ = bytes.withUnsafeBytes { write(fd, $0.baseAddress, bytes.count) }
                    usleep(700_000)
                }
            }
        } else if settings.installing == true && settings.suspended != true && MachineStore.isFedora(settings.os ?? "") {
            // Fedora Workstation Live's initrd does not auto-discover OEMDRV and liveinst refuses kickstart.
            // Edit GRUB entry 0 (entry 1 is the media check default) to boot multi-user.target with COM1 serial,
            // log in as liveuser (no password), mount OEMDRV and launch anaconda --kickstart without --liveinst.
            let pid = p.processIdentifier, serial = folder.appendingPathComponent("serial.txt")
            DispatchQueue.global(qos: .background).async {
                let grubMarker = Data("executed automatically".utf8)
                var seen = false
                for _ in 0..<1200 { // up to two minutes; Fedora GRUB waits only 10 s once shown
                    if kill(pid, 0) != 0 { return }
                    if let data = try? Data(contentsOf: serial), data.range(of: grubMarker) != nil { seen = true; break }
                    usleep(100_000)
                }
                guard seen else { return }
                let fd = open(ctlURL.path, O_RDWR)
                guard fd >= 0 else { return }
                defer { close(fd) }
                func send(_ line: String) -> Bool {
                    if kill(pid, 0) != 0 { return false }
                    let bytes = Array((line + "\n").utf8)
                    return bytes.withUnsafeBytes { write(fd, $0.baseAddress, bytes.count) } == bytes.count
                }
                // Up to entry 0; e; down past "setparams" and blank line to the linux line; Ctrl-E; args; Ctrl-X
                for line in ["key 148", "wait 0.3", "key 12", "wait 0.5", "key 150 150", "key +1d 12 -1d", "key 39",
                             "type console=ttyS0 systemd.unit=multi-user.target", "wait 0.3", "key +1d 2d -1d"] {
                    if !send(line) { return }
                }
                let loginMarker = Data("localhost-live login:".utf8)
                var loggedIn = false
                for _ in 0..<360 { // up to three minutes to reach live multi-user console
                    if kill(pid, 0) != 0 { return }
                    if let data = try? Data(contentsOf: serial), data.range(of: loginMarker) != nil { loggedIn = true; break }
                    usleep(500_000)
                }
                guard loggedIn else { return }
                let installCmd = "sudo sh -c 'mkdir -p /mnt/oem && mount -o ro /dev/disk/by-label/OEMDRV /mnt/oem && setenforce 0 && anaconda --kickstart /mnt/oem/ks.cfg --cmdline --noninteractive'"
                // Give getty@tty1 a moment after serial-getty@ttyS0 prints its prompt so liveuser keystrokes are not dropped.
                for line in ["wait 1", "type liveuser", "key 1c", "wait 2", "type \(installCmd)", "key 1c"] {
                    if !send(line) { return }
                }
            }
        }
    }

    private func processEnded(machineID: String, folder: URL, process: Process, settings: MachineSettings, logOffset: UInt64) {
        guard processes[machineID] === process else { return }
        processes.removeValue(forKey: machineID)
        let exitStatus: Int32 = process.terminationReason == .exit ? process.terminationStatus : -1
        finishRun(machineID: machineID, folder: folder, pid: process.processIdentifier, exitStatus: exitStatus, initialSettings: settings, logOffset: logOffset)
        reload()
    }

    /// Shared end-of-run cleanup for both child processes (processEnded) and processes started before Essplode reopened.
    private func finishRun(machineID: String, folder: URL, pid: Int32, exitStatus: Int32, initialSettings: MachineSettings, logOffset: UInt64?) {
        LiveScreen.forget(pid)
        if !restartingIDs.contains(machineID) { wasOut.remove(machineID) }
        _ = mutedIDs.remove(machineID)
        _ = serialMachineIDs.remove(machineID)
        if store.readPid(folder: folder) == pid { store.removePid(folder: folder) } // not the file of a run that another copy has started since
        var s = store.loadSettings(folder: folder)
        var changed = false
        if exitStatus != 5 { _ = disconnectedIDs.remove(machineID) } // a suspend saves the cable state, and the resume restores it
        let brokeOff = brokenOff.removeValue(forKey: machineID).map { Date().timeIntervalSince($0) < 90 } ?? false
        if exitStatus == 0, !brokeOff, initialSettings.installing == true, s.installing == true { // only a clean shutdown ends an install: force-stop, crash or suspend mid-install keeps the ISOs attached so it can resume
            let isLocalLinuxSetup: Bool
            if let cd2 = s.cd2 {
                let cd2URL = store.resolveInputPath(cd2, folder: folder)
                let name = cd2URL.lastPathComponent
                isLocalLinuxSetup = (name == "cidata.iso" || name == "oemdrv.iso") && cd2URL.deletingLastPathComponent().standardizedFileURL == folder.standardizedFileURL
                if name == "installer.iso" && cd2URL.deletingLastPathComponent().standardizedFileURL == folder.standardizedFileURL {
                    try? FileManager.default.removeItem(at: cd2URL) // the machine's own copy of the installer disc (withoutAnswerFile)
                }
            } else {
                isLocalLinuxSetup = false
            }
            s.installing = nil
            s.cd2 = nil
            if isLocalLinuxSetup {
                s.cd = nil
            } else if let cd = s.cd {
                let cdURL = store.resolveInputPath(cd, folder: folder)
                if cdURL.lastPathComponent == "setup.iso" && cdURL.deletingLastPathComponent().standardizedFileURL == folder.standardizedFileURL {
                    s.cd = nil
                }
            }
            changed = true
        }
        if exitStatus == 0, !brokeOff, !restartingIDs.contains(machineID), s.settingUp == true { // a Restart may be in the middle of setup
            s.settingUp = nil
            changed = true
        }
        // Exit 5 publishes a new file. A failed restore leaves the old one in place.
        if exitStatus == 5 || initialSettings.suspended == true { changed = true }
        if let logOffset, initialSettings.suspended == true && exitStatus != 0 && exitStatus != 5 && s.suspended == true {
            let log = logTextSince(folder.appendingPathComponent("log.txt"), offset: logOffset)
            if let line = log.split(separator: "\n").first(where: { $0.contains("resume refused") || $0.contains("cannot restore") }) {
                restoreFailure = RestoreFailure(machineID: machineID, message: String(line))
            }
        }
        if changed { try? store.saveSettings(s, folder: folder) }
    }

    func sendControl(machine: Machine, line: String) throws {
        guard !line.contains("\n"), !line.contains("\r"), line.utf8.count < 2047 else {
            throw EssplodeError.message("Invalid control command or path.")
        }
        let url = machine.folder.appendingPathComponent("ctl")
        let fd = open(url.path, O_RDWR | O_NONBLOCK)
        guard fd >= 0 else { throw EssplodeError.message("Cannot open the control FIFO for \(machine.name).") }
        defer { close(fd) }
        var bytes = Array(line.utf8)
        if bytes.last != 10 { bytes.append(10) }
        let n = bytes.withUnsafeBytes { write(fd, $0.baseAddress, bytes.count) }
        guard n == bytes.count else { throw EssplodeError.message("Could not write to \(machine.name)'s control channel.") }
    }

    /// Before a machine is told to stop: an installation that is not finished keeps its discs.
    func noteStop(_ machine: Machine) {
        let s = store.loadSettings(folder: machine.folder)
        guard s.installing == true || s.settingUp == true, !Self.hasGuestTools(machine.folder) else { return }
        brokenOff[machine.id] = Date()
    }

    func shutdown(machine: Machine) throws {
        try sendControl(machine: machine, line: "power")
        stopping[machine.id] = Date()
    }

    /// superfast freezes the machine into suspend.sfs and exits 5; the next Start passes it back with -r.
    func suspend(machine: Machine) throws {
        guard !serialMachineIDs.contains(machine.id) else { throw EssplodeError.message("Shut down the machine before disconnecting a serial port; suspend is unavailable for this session.") }
        guard machine.canSuspend else { throw EssplodeError.message("Windows XP machines cannot be suspended yet. Shut \(machine.name) down instead.") }
        cancelRestart(machine.id) // a pending Restart must not resume what was just suspended
        // superfast saves last.ppm itself before suspending, so the card shows where it stopped
        try sendControl(machine: machine, line: "suspend \(store.suspendURL(folder: machine.folder).path)")
    }

    // In memory only, per running machine: never written to machine.json, and a fresh app launch starts unmuted.
    func setMuted(machine: Machine, muted: Bool) throws {
        try sendControl(machine: machine, line: muted ? "mute on" : "mute off")
        if muted { mutedIDs.insert(machine.id) } else { _ = mutedIDs.remove(machine.id) }
    }

    // In memory only, per running machine: never written to machine.json, and a fresh app launch starts connected.
    func setNetwork(machine: Machine, connected: Bool) throws {
        try sendControl(machine: machine, line: connected ? "net on" : "net off")
        if connected { _ = disconnectedIDs.remove(machine.id) } else { disconnectedIDs.insert(machine.id) }
    }

    func discardSuspendedState(machine: Machine) throws {
        try ensureNotBusy(machine)
        if isRunning(machine) || store.isRunningOnDisk(folder: machine.folder) || store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down first, then discard its suspended state.")
        }
        try store.discardSuspendedState(folder: machine.folder)
        if restoreFailure?.machineID == machine.id { restoreFailure = nil }
        reload()
    }

    func clearRestoreFailure() {
        restoreFailure = nil
    }

    private func runningNow(_ machine: Machine) -> Bool {
        if let p = processes[machine.id] { return p.isRunning }
        return store.isRunningOnDisk(folder: machine.folder)
    }

    func runningMachinesToSuspendOnQuit() -> [Machine] {
        machines.filter { $0.settings.suspendOnQuit && $0.canSuspend && !serialMachineIDs.contains($0.id) && runningNow($0) }
    }

    func suspendForQuit(_ targets: [Machine], timeout: TimeInterval = 60, completion: @escaping () -> Void) {
        var pending = Set<String>()
        for machine in targets {
            if (try? suspend(machine: machine)) != nil { pending.insert(machine.id) }
        }
        guard !pending.isEmpty else { completion(); return }
        pollSuspendForQuit(pending: pending, deadline: Date().addingTimeInterval(timeout), completion: completion)
    }

    private func pollSuspendForQuit(pending: Set<String>, deadline: Date, completion: @escaping () -> Void) {
        let still = pending.filter { id in
            if processes[id] != nil { return true } // let processEnded save the suspended state first
            guard let machine = machines.first(where: { $0.id == id }) else { return false }
            return store.isRunningOnDisk(folder: machine.folder)
        }
        if still.isEmpty || Date() >= deadline {
            completion()
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { [weak self] in
            guard let self else {
                completion()
                return
            }
            self.pollSuspendForQuit(pending: still, deadline: deadline, completion: completion)
        }
    }

    func syncLoginItem() throws {
        try LoginItem.setEnabled(machines.contains { $0.settings.startAtLogin })
    }

    func startAtLoginMachines() {
        for machine in machines where machine.settings.startAtLogin && !runningNow(machine) {
            try? start(machine: machine)
        }
    }

    func forceStop(machine: Machine) {
        cancelRestart(machine.id)
        if let p = processes[machine.id], p.isRunning {
            let pid = p.processIdentifier
            p.terminate()
            DispatchQueue.global().asyncAfter(deadline: .now() + 10) {
                if p.isRunning { kill(pid, SIGKILL) }
            }
            return
        }
        if let pid = store.readPid(folder: machine.folder), kill(pid, 0) == 0 {
            let started = Self.processStartTime(pid: pid)
            kill(pid, SIGTERM)
            DispatchQueue.global().asyncAfter(deadline: .now() + 10) {
                if let started, let now = Self.processStartTime(pid: pid), now == started, kill(pid, 0) == 0 { kill(pid, SIGKILL) }
            }
        }
    }

    private static func processStartTime(pid: Int32) -> (UInt64, UInt64)? {
        var info = proc_bsdinfo()
        let size = Int32(MemoryLayout<proc_bsdinfo>.size)
        guard proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, size) == size else { return nil }
        return (info.pbi_start_tvsec, info.pbi_start_tvusec)
    }

    func stopAllChildren() {
        for (_, p) in processes where p.isRunning { p.terminate() }
    }

    private func ensureDiskChangeAllowed(_ machine: Machine, action: String) throws {
        try ensureNotBusy(machine)
        if processes[machine.id] != nil || store.isRunningOnDisk(folder: machine.folder) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down first, then \(action).")
        }
        let stored = store.loadSettings(folder: machine.folder)
        if stored.suspended == true {
            throw EssplodeError.message("\(machine.name) is suspended. Hardware settings are locked while suspended, so the machine can resume unchanged.")
        }
        if store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw diskBusyError(machine, action: action)
        }
    }

    func addExtraDisk(machine: Machine, size: String) throws -> URL {
        try ensureDiskChangeAllowed(machine, action: "add an extra disk")
        return try store.createExtraDisk(folder: machine.folder, size: size)
    }

    func growDisk(machine: Machine, size: String) throws -> UInt64 {
        try ensureDiskChangeAllowed(machine, action: "grow its disk")
        busyMachineIDs.insert(machine.id)
        defer { busyMachineIDs.remove(machine.id) }
        return try store.growDisk(folder: machine.folder, size: size)
    }

    func growDisk(machine: Machine, size: String, completion: @escaping (Result<UInt64, Error>) -> Void) {
        do { try ensureDiskChangeAllowed(machine, action: "grow its disk") } catch {
            completion(.failure(error))
            return
        }
        let folder = machine.folder
        let id = machine.id
        let store = self.store
        busyMachineIDs.insert(id)
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result: Result<UInt64, Error>
            do { result = .success(try store.growDisk(folder: folder, size: size)) }
            catch { result = .failure(error) }
            DispatchQueue.main.async { [weak self] in
                self?.busyMachineIDs.remove(id)
                completion(result)
            }
        }
    }

    /// The CD/DVD drives the emulator offers, in order: their setting, environment name and control fifo word.
    static let cdDrives: [(title: String, key: WritableKeyPath<MachineSettings, String?>, fifo: String)] = [
        ("CD/DVD 1", \.cd, "cd"), ("CD/DVD 2", \.cd2, "cd2"), ("CD/DVD 3", \.cd3, "cd3"), ("CD/DVD 4", \.cd4, "cd4"),
    ]

    /// Insert (path) or eject (nil) one drive. A running machine gets it at once through its control fifo; the choice is
    /// saved either way, so the next start has the same disc. A suspended machine keeps its discs until it resumes.
    func setDrive(machine: Machine, drive: Int, path: String?) throws {
        guard MachineManager.cdDrives.indices.contains(drive) else { return }
        let d = MachineManager.cdDrives[drive]
        if store.loadSettings(folder: machine.folder).suspended == true && !isRunning(machine) {
            throw EssplodeError.message("\(machine.name) is suspended. Resume it to change its discs.")
        }
        if let path, path.utf8.contains(10) { throw EssplodeError.message("A disc image path cannot contain a newline.") }
        if let path, let problem = MachineStore.discProblem(URL(fileURLWithPath: path)) { throw EssplodeError.message(problem) }
        if isRunning(machine) {
            try sendControl(machine: machine, line: path.map { "\(d.fifo) insert \($0)" } ?? "\(d.fifo) eject")
        }
        try store.patchSetting(folder: machine.folder, key: d.fifo, value: path) // only "cd" or "cd2"
        reload()
    }

    /// The emulator's own names for the running machine's shares: sends `share list` and reads its
    /// "share: NAME<tab>PATH" lines back from log.txt (stderr). Path -> name; empty if none came within 2 s.
    func liveShareNames(machine: Machine) -> [(path: String, name: String)] {
        let log = machine.folder.appendingPathComponent("log.txt")
        let start = (try? FileManager.default.attributesOfItem(atPath: log.path)[.size] as? UInt64) ?? 0
        guard (try? sendControl(machine: machine, line: "share list")) != nil else { return [] }
        var last = ""
        for _ in 0..<40 {
            Thread.sleep(forTimeInterval: 0.05)
            guard let h = try? FileHandle(forReadingFrom: log) else { continue }
            defer { try? h.close() }
            try? h.seek(toOffset: start)
            let text = String(decoding: h.readDataToEndOfFile(), as: UTF8.self) // other log lines may not be UTF-8
            defer { last = text }
            guard text == last else { continue } // one share line per write: wait until the log stops growing
            var names: [(path: String, name: String)] = []
            var done = false
            for line in text.split(separator: "\n") where line.hasPrefix("share: ") {
                let rest = line.dropFirst(7)
                if rest == "none" { done = true; break }
                if let tab = rest.firstIndex(of: "\t") {
                    names.append((String(rest[rest.index(after: tab)...]), String(rest[..<tab])))
                    done = true
                }
            }
            if done { return names }
        }
        return []
    }

    /// Shared folders while the machine runs: the emulator applies the change and saves machine.json itself (SF_SETTINGS).
    func addShareLive(machine: Machine, path: String) throws {
        try sendControl(machine: machine, line: "share add \(path)")
        refreshSoon()
    }

    /// Removes by the name the emulator itself reports (`share list`), matched on the resolved path,
    /// so symlinks and name clashes cannot pick the wrong share. Runs off the main thread.
    func removeShareLive(machine: Machine, path: String, completion: @escaping (Error?) -> Void) {
        var rawPath = path, wantName: String?
        if let eq = path.firstIndex(of: "="), !path[..<eq].contains("/") { // "Name=/path", as resolveShare reads it
            wantName = path[..<eq].trimmingCharacters(in: .whitespaces)
            rawPath = path[path.index(after: eq)...].trimmingCharacters(in: .whitespaces)
        }
        let want = store.resolveInputPath(rawPath, folder: machine.folder).resolvingSymlinksInPath().path
        let shown = wantName ?? URL(fileURLWithPath: rawPath).lastPathComponent // a folder without a name of its own is shown as this
        DispatchQueue.global(qos: .userInitiated).async {
            let names = self.liveShareNames(machine: machine)
            let same = names.filter { URL(fileURLWithPath: $0.path).resolvingSymlinksInPath().path == want }
            let name = (same.first { $0.name == shown } ?? same.first)?.name // two shares may show one folder
            DispatchQueue.main.async {
                guard let name else {
                    return completion(EssplodeError.message("\(machine.name) did not report that shared folder. It may already be removed."))
                }
                do { try self.sendControl(machine: machine, line: "share remove \(name)") } catch { return completion(error) }
                self.refreshSoon()
                completion(nil)
            }
        }
    }

    private func refreshSoon() {
        for delay in [0.3, 1.0] { DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in self?.refreshStates() } }
    }

    @discardableResult
    func updateSettings(machine: Machine, settings: MachineSettings) throws -> String? {
        try ensureNotBusy(machine)
        if processes[machine.id] != nil || store.isRunningOnDisk(folder: machine.folder) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down to change its settings.")
        }
        if store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw diskBusyError(machine, action: "change its settings")
        }
        var s = settings
        let stored = store.loadSettings(folder: machine.folder)
        if stored.suspended == true { // a suspended machine must resume on the hardware it was suspended on
            s.cores = stored.cores; s.allowAdditionalCores = stored.allowAdditionalCores; s.memory = stored.memory; s.sound = stored.sound; s.microphone = stored.microphone; s.network = stored.network; s.display = stored.display
            s.hz = stored.hz; s.retina = stored.retina; s.integerScale = stored.integerScale; s.diskLight = stored.diskLight; s.fullscreen = stored.fullscreen; s.fullscreenScreen = stored.fullscreenScreen
            s.usb = stored.usb // the controller is part of the suspended hardware
            s.disk2 = stored.disk2; s.disk3 = stored.disk3
            s.portForwards = stored.portForwards
            s.cd = stored.cd; s.cd2 = stored.cd2; s.cd3 = stored.cd3; s.cd4 = stored.cd4; s.image = stored.image
            s.suspended = true
        }
        let loginChanged = stored.startAtLogin != s.startAtLogin
        try store.saveSettings(s, folder: machine.folder)
        reload()
        if loginChanged {
            do { try syncLoginItem() } catch {
                return "Settings were saved, but the login item could not be updated: \(error.localizedDescription)"
            }
        }
        return nil
    }

    func snapshots(for machine: Machine) -> [Snapshot] {
        store.listSnapshots(folder: machine.folder)
    }

    func takeSnapshot(machine: Machine, name: String) throws {
        try ensureSnapshotAllowed(machine, action: "take a snapshot")
        busyMachineIDs.insert(machine.id)
        defer { busyMachineIDs.remove(machine.id) }
        _ = try store.takeSnapshot(folder: machine.folder, name: name)
    }

    func takeSnapshot(machine: Machine, name: String, completion: @escaping (Result<Void, Error>) -> Void) {
        do { try ensureSnapshotAllowed(machine, action: "take a snapshot") } catch {
            completion(.failure(error))
            return
        }
        let folder = machine.folder
        let id = machine.id
        let store = self.store
        busyMachineIDs.insert(id)
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result: Result<Void, Error>
            do {
                _ = try store.takeSnapshot(folder: folder, name: name)
                result = .success(())
            } catch { result = .failure(error) }
            DispatchQueue.main.async { [weak self] in
                self?.busyMachineIDs.remove(id)
                completion(result)
            }
        }
    }

    func restoreSnapshot(machine: Machine, snapshot: Snapshot) throws {
        try ensureSnapshotAllowed(machine, action: "restore a snapshot")
        busyMachineIDs.insert(machine.id)
        defer { busyMachineIDs.remove(machine.id) }
        try store.restoreSnapshot(folder: machine.folder, snapshot: snapshot)
        reload()
    }

    func restoreSnapshot(machine: Machine, snapshot: Snapshot, completion: @escaping (Result<Void, Error>) -> Void) {
        do { try ensureSnapshotAllowed(machine, action: "restore a snapshot") } catch {
            completion(.failure(error))
            return
        }
        let folder = machine.folder
        let id = machine.id
        let store = self.store
        busyMachineIDs.insert(id)
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result: Result<Void, Error>
            do {
                try store.restoreSnapshot(folder: folder, snapshot: snapshot)
                result = .success(())
            } catch { result = .failure(error) }
            DispatchQueue.main.async { [weak self] in
                self?.busyMachineIDs.remove(id)
                if case .success = result { self?.reload() }
                completion(result)
            }
        }
    }

    func deleteSnapshot(machine: Machine, snapshot: Snapshot) throws {
        try ensureSnapshotAllowed(machine, action: "delete a snapshot")
        busyMachineIDs.insert(machine.id)
        defer { busyMachineIDs.remove(machine.id) }
        try store.deleteSnapshot(folder: machine.folder, snapshot: snapshot)
    }

    func deleteSnapshot(machine: Machine, snapshot: Snapshot, completion: @escaping (Result<Void, Error>) -> Void) {
        do { try ensureSnapshotAllowed(machine, action: "delete a snapshot") } catch {
            completion(.failure(error))
            return
        }
        let folder = machine.folder
        let id = machine.id
        let store = self.store
        busyMachineIDs.insert(id)
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result: Result<Void, Error>
            do {
                try store.deleteSnapshot(folder: folder, snapshot: snapshot)
                result = .success(())
            } catch { result = .failure(error) }
            DispatchQueue.main.async { [weak self] in
                self?.busyMachineIDs.remove(id)
                completion(result)
            }
        }
    }

    private func ensureDuplicateAllowed(_ machine: Machine) throws {
        guard machine.isAppSupport else {
            throw EssplodeError.message("Only machines in Application Support can be duplicated.")
        }
        try ensureNotBusy(machine)
        if processes[machine.id] != nil || store.isRunningOnDisk(folder: machine.folder) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down first, then duplicate it.")
        }
        let stored = store.loadSettings(folder: machine.folder)
        if stored.suspended == true {
            throw EssplodeError.message("\(machine.name) is suspended. Discard its suspended state or resume and shut it down first, then duplicate it.")
        }
        if store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw diskBusyError(machine, action: "duplicate it")
        }
    }

    @discardableResult
    func duplicateMachine(_ machine: Machine) throws -> Machine {
        try ensureDuplicateAllowed(machine)
        busyMachineIDs.insert(machine.id)
        defer { busyMachineIDs.remove(machine.id) }
        let copy = try store.duplicateMachine(folder: machine.folder)
        reload()
        return copy
    }

    func duplicateMachine(_ machine: Machine, completion: @escaping (Result<Machine, Error>) -> Void) {
        do { try ensureDuplicateAllowed(machine) } catch {
            completion(.failure(error))
            return
        }
        let folder = machine.folder
        let id = machine.id
        let store = self.store
        busyMachineIDs.insert(id)
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let result: Result<Machine, Error>
            do { result = .success(try store.duplicateMachine(folder: folder)) }
            catch { result = .failure(error) }
            DispatchQueue.main.async { [weak self] in
                self?.busyMachineIDs.remove(id)
                if case .success = result { self?.reload() }
                completion(result)
            }
        }
    }

    func deleteMachine(_ machine: Machine) throws {
        guard machine.isAppSupport else {
            throw EssplodeError.message("Only machines in Application Support can be deleted.")
        }
        let root = Paths.machinesDir.standardizedFileURL.path
        let path = machine.folder.standardizedFileURL.path
        guard path.hasPrefix(root + "/") else {
            throw EssplodeError.message("Only machines in Application Support can be deleted.")
        }
        try ensureNotBusy(machine)
        if processes[machine.id] != nil || store.isRunningOnDisk(folder: machine.folder) {
            throw EssplodeError.message("\(machine.name) is running. Shut it down first, then delete it.")
        }
        if store.diskInUse(url: store.diskURL(folder: machine.folder)) {
            throw diskBusyError(machine, action: "delete it")
        }
        var trashed: NSURL?
        try FileManager.default.trashItem(at: machine.folder, resultingItemURL: &trashed)
        store.removePid(folder: machine.folder)
        reload()
        try? syncLoginItem()
    }

    func createAndStartNewMachine(name: String, os: String, isoPath: String, diskSize: String, password: String? = nil, user: String? = nil, edition: String? = nil, completion: @escaping (Result<String, Error>) -> Void) {
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            guard let self else { return }
            do {
                let created = try self.store.createMachine(name: name, os: os, isoPath: isoPath, diskSize: diskSize, password: password, user: user, edition: edition)
                DispatchQueue.main.async {
                    self.reload()
                    let machine = self.machines.first(where: { $0.id == created.id }) ?? created
                    do {
                        try self.start(machine: machine)
                        completion(.success(machine.id))
                    } catch {
                        completion(.failure(error))
                    }
                }
            } catch {
                DispatchQueue.main.async { completion(.failure(error)) }
            }
        }
    }
}

/// Linux machines get the virtio-gpu display (VGPU=1): GNOME then draws the pointer with a hardware cursor
/// (about 12 ms instead of 45). That display cannot be saved by Suspend yet, so Suspend is off for them.
func osUsesVGPU(_ os: String?) -> Bool {
    let os = (os ?? "").lowercased()
    if os.contains("win") { return false } // never Windows, whatever else the name says
    let words = Set(os.split(whereSeparator: { !$0.isLetter }).map(String.init))
    return os.contains("linux") || !words.isDisjoint(with: ["ubuntu", "debian", "fedora", "arch", "mint", "suse", "opensuse",
                                                            "manjaro", "pop", "kubuntu", "xubuntu", "elementary", "zorin"])
}
