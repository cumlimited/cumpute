// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation

/// Portable, cold backups. The archive is PAX with sparse extents, followed by
/// a version marker and SHA-256 of the entire tar. No guest data leaves the Mac.
enum VMBackup {
    private static let fm = FileManager.default
    private static let magic = Data("EssplodeVM1\n".utf8)
    private static let members: Set<String> = ["machine.json", "disk.img", "vars.fd", "disk2.img", "disk3.img"]

    static func fail(_ message: String) -> EssplodeError { .message(message) }

    private static func privateFolder(in parent: URL) throws -> URL {
        let url = parent.appendingPathComponent(".essplode-backup-\(UUID().uuidString)", isDirectory: true)
        guard mkdir(url.path, 0o700) == 0 else { throw fail("Cannot create backup staging folder: \(String(cString: strerror(errno)))") }
        return url
    }

    private static func regularFile(_ url: URL, max: Int64? = nil) throws -> stat {
        var st = stat()
        guard lstat(url.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG,
              st.st_nlink == 1, st.st_size > 0, max.map({ st.st_size <= $0 }) ?? true else {
            throw fail("Missing or invalid backup file: \(url.lastPathComponent).")
        }
        return st
    }

    private static func readSmall(_ url: URL, max: Int) throws -> Data {
        let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard fd >= 0 else { throw fail("Cannot open " + url.lastPathComponent + ".") }
        let file = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
        defer { try? file.close() }
        var st = stat()
        guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG,
              st.st_nlink == 1, st.st_size > 0, st.st_size <= max,
              let data = try file.read(upToCount: max + 1), data.count == st.st_size else {
            throw fail("Missing, changing or invalid backup file: " + url.lastPathComponent + ".")
        }
        return data
    }

    /// The cross-volume fallback, also exercised directly by the sparse-copy test.
    static func copySparse(from fd: Int32, to target: URL) throws {
        let out = open(target.path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0o600)
        guard out >= 0 else { throw fail("Cannot create staging disk.") }
        defer { close(out) }
        guard fcopyfile(fd, out, nil, copyfile_flags_t(COPYFILE_DATA | COPYFILE_DATA_SPARSE)) == 0 else {
            throw fail("Cannot copy disk: \(String(cString: strerror(errno)))")
        }
    }

    private static func sync(_ url: URL, directory: Bool = false) throws {
        let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | (directory ? O_DIRECTORY : 0))
        guard fd >= 0 else { throw fail("Cannot open " + url.lastPathComponent + " for flush.") }
        defer { close(fd) }
        guard fsync(fd) == 0 else { throw fail("Cannot flush " + url.lastPathComponent + ": " + String(cString: strerror(errno))) }
        // On devices supporting it, wait for the physical write as well.
        if !directory && fcntl(fd, F_FULLFSYNC) == -1 && errno != ENOTSUP && errno != EINVAL && errno != ENOTTY {
            throw fail("Cannot fully flush " + url.lastPathComponent + ".")
        }
    }

    /// Keep a lock on every disk through publication. A clone is cheap on APFS;
    /// fall back to a real sparse copy if the source is on another volume.
    private static func stageDisk(_ source: URL, as name: String, in stage: URL) throws -> Int32 {
        let fd = open(source.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard fd >= 0 else { throw fail("Cannot open \(source.lastPathComponent).") }
        do {
            var st = stat()
            guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG, st.st_size > 0,
                  flock(fd, LOCK_EX | LOCK_NB) == 0 else {
                throw fail("Disk is not a regular, available file: \(source.lastPathComponent). Shut down any machine using it.")
            }
            let target = stage.appendingPathComponent(name)
            if fclonefileat(fd, AT_FDCWD, target.path, 0) != 0 {
                try copySparse(from: fd, to: target)
            }
            return fd
        } catch { close(fd); throw error }
    }

    private static func digest(_ file: FileHandle, length: UInt64) throws -> Data {
        try file.seek(toOffset: 0)
        var remaining = length
        var hash = SHA256()
        while remaining != 0 {
            guard let bytes = try file.read(upToCount: Int(min(remaining, 4 * 1024 * 1024))), !bytes.isEmpty else {
                throw fail("Backup is incomplete.")
            }
            hash.update(data: bytes)
            remaining -= UInt64(bytes.count)
        }
        return Data(hash.finalize())
    }

    private static func seal(_ url: URL) throws {
        let file = try FileHandle(forUpdating: url)
        defer { try? file.close() }
        let length = try file.seekToEnd()
        let hash = try digest(file, length: length)
        try file.seek(toOffset: length)
        try file.write(contentsOf: magic + hash)
        try file.synchronize()
    }

    private static func verify(_ file: FileHandle) throws {
        let size = try file.seekToEnd(), footer = UInt64(magic.count + 32)
        guard size > footer, (size - footer) % 512 == 0 else { throw fail("Not a complete Essplode VM backup.") }
        try file.seek(toOffset: size - footer)
        guard let tail = try file.read(upToCount: Int(footer)), tail.count == footer,
              tail.starts(with: magic) else { throw fail("Unsupported VM backup format.") }
        let hash = try digest(file, length: size - footer)
        guard hash == tail.dropFirst(magic.count) else { throw fail("Backup checksum mismatch. The file may be damaged.") }
    }

    /// Only system tar, never a shell or the user's environment to interpret arguments.
    private static func tar(_ args: [String], input: FileHandle? = nil) throws -> String {
        if let input { try input.seek(toOffset: 0) }
        let task = Process()
        task.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
        task.arguments = args
        task.environment = ["PATH": "/usr/bin:/bin", "LC_ALL": "C"]
        if let input { task.standardInput = input }
        let pipe = Pipe()
        task.standardOutput = pipe
        // Keep diagnostics separate from the machine-readable listing. A
        // private, unlinked temporary file cannot block a child on stderr.
        var template = Array((NSTemporaryDirectory() + "essplode-tar-XXXXXX").utf8CString)
        let errFD = mkstemp(&template)
        guard errFD >= 0 else { throw fail("Cannot create archive diagnostics file.") }
        _ = unlink(template)
        let errors = FileHandle(fileDescriptor: errFD, closeOnDealloc: true)
        defer { try? errors.close() }
        task.standardError = errors
        try task.run()
        var output = Data(), tooLong = false
        while let chunk = try pipe.fileHandleForReading.read(upToCount: 4096), !chunk.isEmpty {
            if output.count + chunk.count <= 65536 { output.append(chunk) } else { tooLong = true }
        }
        task.waitUntilExit()
        guard task.terminationStatus == 0, !tooLong, let text = String(data: output, encoding: .utf8) else {
            try? errors.seek(toOffset: 0)
            let detail = ((try? errors.read(upToCount: 4096)).flatMap { String(data: $0, encoding: .utf8) }) ?? ""
            throw fail("Cannot read or write VM archive. " + detail.trimmingCharacters(in: .whitespacesAndNewlines))
        }
        return text
    }

    /// False means another entry (including a dangling symlink) won the name.
    private static func publish(_ source: URL, to dest: URL) throws -> Bool {
        if renamex_np(source.path, dest.path, UInt32(RENAME_EXCL)) == 0 { return true }
        let error = errno
        if error == EEXIST { return false }
        throw fail("Cannot publish backup or machine: \(String(cString: strerror(error)))")
    }

    private static func probePublication(in stage: URL, directory: Bool) throws {
        let a = stage.appendingPathComponent("probe"), b = stage.appendingPathComponent("probe-renamed")
        if directory { try fm.createDirectory(at: a, withIntermediateDirectories: false) }
        else { try Data([0]).write(to: a) }
        defer { try? fm.removeItem(at: a); try? fm.removeItem(at: b) }
        do {
            guard try publish(a, to: b) else { throw fail("Unexpected collision.") }
            try sync(stage, directory: true)
        } catch { throw fail("This volume does not support safe, exclusive publication. Choose a different volume. " + error.localizedDescription) }
    }

    /// The rename already succeeded; distinguish a durability warning from
    /// failure before publication. In particular do not retry an import blindly.
    private static func syncPublishedParent(_ dest: URL) throws {
        do { try sync(dest.deletingLastPathComponent(), directory: true) }
        catch { throw fail("Published " + dest.lastPathComponent + ", but could not confirm the volume flush. Check the file or machine before retrying. " + error.localizedDescription) }
    }

    private static func portable(_ settings: MachineSettings, extra2: Bool, extra3: Bool) -> MachineSettings {
        var copy = settings
        copy.image = nil
        copy.disk2 = extra2 ? "disk2.img" : nil
        copy.disk3 = extra3 ? "disk3.img" : nil
        copy.cd = nil; copy.cd2 = nil; copy.cd3 = nil; copy.cd4 = nil
        copy.shares = []
        copy.portForwards = []
        copy.usb = false
        copy.microphone = false
        copy.startAtLogin = false
        copy.suspended = nil
        copy.installing = nil
        copy.settingUp = nil
        copy.installGuestTools = nil
        return copy
    }

    static func export(store: MachineStore, folder: URL, to destination: URL) throws {
        var existing = stat()
        guard lstat(destination.path, &existing) != 0, errno == ENOENT else {
            throw fail("Choose a new backup file; existing files are not replaced.")
        }
        let config = folder.appendingPathComponent("machine.json")
        let configData = try readSmall(config, max: 1 << 20)
        var settings = try JSONDecoder().decode(MachineSettings.self, from: configData)
        if settings.os == nil { settings.os = "Windows 11" }
        guard settings.image == nil, settings.installing != true, settings.settingUp != true,
              settings.suspended != true, !fm.fileExists(atPath: folder.appendingPathComponent("suspend.sfs").path),
              !store.isRunningOnDisk(folder: folder) else {
            throw fail("Shut down the installed machine before exporting it (suspended and bare-image machines are not supported).")
        }
        let targetStage = try privateFolder(in: destination.deletingLastPathComponent())
        defer { try? fm.removeItem(at: targetStage) }
        try probePublication(in: targetStage, directory: false)
        try sync(destination.deletingLastPathComponent(), directory: true)
        let stage = try privateFolder(in: folder.deletingLastPathComponent())
        defer { try? fm.removeItem(at: stage) }
        var locks: [Int32] = []
        defer { for fd in locks { close(fd) } }
        locks.append(try stageDisk(folder.appendingPathComponent("disk.img"), as: "disk.img", in: stage))
        var names = ["machine.json", "disk.img"]
        for (path, name) in [(settings.disk2, "disk2.img"), (settings.disk3, "disk3.img")] {
            if let path {
                locks.append(try stageDisk(store.resolveInputPath(path, folder: folder), as: name, in: stage))
                names.append(name)
            }
        }
        if !MachineStore.isXP(settings.os ?? "") {
            let vars = folder.appendingPathComponent("vars.fd")
            let data = try readSmall(vars, max: 16 << 20)
            try data.write(to: stage.appendingPathComponent("vars.fd"))
            names.append("vars.fd")
        }
        // Recheck checkpoint after acquiring the disk lock (a terminal VM could
        // have finished suspending between the first check and the lock).
        guard !fm.fileExists(atPath: folder.appendingPathComponent("suspend.sfs").path),
              try readSmall(config, max: 1 << 20) == configData else {
            throw fail("The machine settings or suspended state changed during export. Try again after shutdown.")
        }
        try store.saveSettings(portable(settings, extra2: settings.disk2 != nil, extra3: settings.disk3 != nil), folder: stage)
        let temporary = targetStage.appendingPathComponent("backup.tar")
        _ = try tar(["-c", "--format", "pax", "--no-mac-metadata", "--no-acls", "--no-xattrs", "--no-fflags", "-f", temporary.path, "-C", stage.path] + names)
        guard chmod(temporary.path, 0o600) == 0 else { throw fail("Cannot protect backup file permissions.") }
        try seal(temporary)
        try sync(temporary)
        try sync(targetStage, directory: true)
        guard try publish(temporary, to: destination) else { throw fail("A file already exists at the chosen backup path.") }
        try syncPublishedParent(destination)
    }

    static func restore(store: MachineStore, from archive: URL, into library: URL) throws -> Machine {
        let fd = open(archive.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard fd >= 0 else { throw fail("Cannot open the backup.") }
        let input = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
        defer { try? input.close() }
        var info = stat()
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG, flock(fd, LOCK_SH | LOCK_NB) == 0 else {
            throw fail("Backup is not an available regular file.")
        }
        try verify(input)
        let names = try tar(["-tf", "-"], input: input).split(separator: "\n").map(String.init)
        let listed = Set(names)
        guard names.count == listed.count, listed.isSubset(of: members), listed.contains("machine.json"), listed.contains("disk.img") else {
            throw fail("Unexpected files in VM backup.")
        }
        let details = try tar(["-tvf", "-"], input: input).split(separator: "\n")
        guard details.count == names.count, details.allSatisfy({ $0.first == "-" }) else {
            throw fail("VM backup must contain only regular files.")
        }
        try fm.createDirectory(at: library, withIntermediateDirectories: true)
        let stage = try privateFolder(in: library)
        defer { try? fm.removeItem(at: stage) }
        try probePublication(in: stage, directory: true)
        try sync(library, directory: true)
        _ = try tar(["-xkf", "-", "--no-same-owner", "--no-same-permissions", "--no-acls", "--no-xattrs", "--no-fflags", "--no-mac-metadata", "-C", stage.path] + names, input: input)
        // Reject links, unexpected members and incomplete settings before a
        // directory is ever visible to machine discovery.
        let actual = try fm.contentsOfDirectory(atPath: stage.path)
        guard Set(actual) == listed else { throw fail("Unexpected extracted files in VM backup.") }
        for name in actual {
            let cap: Int64? = name == "machine.json" ? 1 << 20 : name == "vars.fd" ? 16 << 20 : nil
            let file = stage.appendingPathComponent(name)
            _ = try regularFile(file, max: cap)
            guard chmod(file.path, 0o600) == 0 else { throw fail("Cannot protect restored file permissions.") }
        }
        let settings = try JSONDecoder().decode(MachineSettings.self, from: readSmall(stage.appendingPathComponent("machine.json"), max: 1 << 20))
        guard let os = settings.os, !os.isEmpty, (MachineStore.isXP(os) == !listed.contains("vars.fd")),
              settings.disk2 == (listed.contains("disk2.img") ? "disk2.img" : nil),
              settings.disk3 == (listed.contains("disk3.img") ? "disk3.img" : nil),
              settings.image == nil, settings.suspended != true, settings.installing != true, settings.settingUp != true else {
            throw fail("Backup settings do not match its files.")
        }
        // Detect a changing backup even if the filesystem ignores our advisory lock.
        try verify(input)
        var name = (settings.name ?? "Imported VM").trimmingCharacters(in: .whitespacesAndNewlines)
        if name.isEmpty || name.hasPrefix(".") || name.contains("/") || name.contains(":") || name.utf8.count > 180 || name.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains) { name = "Imported VM" }
        var imported = portable(settings, extra2: listed.contains("disk2.img"), extra3: listed.contains("disk3.img"))
        for name in actual where name != "machine.json" { try sync(stage.appendingPathComponent(name)) }
        for index in 1...10000 {
            let candidate = index == 1 ? name : "\(name) (\(index))"
            let dest = library.appendingPathComponent(candidate, isDirectory: true)
            var existing = stat()
            if lstat(dest.path, &existing) == 0 { continue }
            imported.name = candidate
            try store.saveSettings(imported, folder: stage)
            try sync(stage.appendingPathComponent("machine.json"))
            try sync(stage, directory: true)
            let saved = store.loadSettings(folder: stage)
            if try !publish(stage, to: dest) { continue }
            try syncPublishedParent(dest)
            return Machine(id: dest.path, name: candidate, os: os, folder: dest, isAppSupport: true, settings: saved)
        }
        throw fail("Cannot choose a unique machine name.")
    }
}

extension MachineStore {
    func exportBackup(folder: URL, to archive: URL) throws {
        try VMBackup.export(store: self, folder: folder, to: archive)
    }
    func importBackup(from archive: URL, into library: URL = Paths.machinesDir) throws -> Machine {
        try VMBackup.restore(store: self, from: archive, into: library)
    }
}
