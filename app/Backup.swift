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

    /// One cancellable export or import. cancel() terminates tar and causes the
    /// long copy, hash and archive loops to stop at their next checkpoint.
    final class Job {
        private let lock = NSLock()
        private var cancelled = false
        private var processes: [Process] = []
        let what: String

        init(_ what: String) { self.what = what }

        var isCancelled: Bool {
            lock.lock()
            defer { lock.unlock() }
            return cancelled
        }

        func check() throws {
            if isCancelled { throw EssplodeError.cancelled(what) }
        }

        func spawn(_ task: Process) throws {
            lock.lock()
            defer { lock.unlock() }
            if cancelled { throw EssplodeError.cancelled(what) }
            try task.run()
            processes.append(task)
        }

        func finished(_ task: Process) {
            lock.lock()
            processes.removeAll { $0 === task }
            lock.unlock()
        }

        func cancel() {
            lock.lock()
            cancelled = true
            let running = processes
            lock.unlock()
            for task in running where task.isRunning { task.terminate() }
        }
    }

    /// A private staging directory on the destination volume, locked for its
    /// lifetime so a later launch can tell an orphan from another live process.
    private final class Stage {
        let url: URL
        private var lockFD: Int32
        private var marker: URL?
        private var removed = false

        init(in parent: URL) throws {
            let dir = parent.appendingPathComponent(".essplode-backup-\(UUID().uuidString)", isDirectory: true)
            guard mkdir(dir.path, 0o700) == 0 else {
                throw VMBackup.fail("Cannot create backup staging folder: \(String(cString: strerror(errno)))")
            }
            let fd = open(dir.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
            guard fd >= 0, flock(fd, LOCK_EX | LOCK_NB) == 0 else {
                let error = errno
                if fd >= 0 { close(fd) }
                rmdir(dir.path)
                throw VMBackup.fail("Cannot lock backup staging folder: \(String(cString: strerror(error)))")
            }
            url = dir
            lockFD = fd
            try? VMBackup.fm.createDirectory(at: VMBackup.registryDir, withIntermediateDirectories: true)
            let m = VMBackup.registryDir.appendingPathComponent(UUID().uuidString + ".stage")
            if (try? Data(dir.path.utf8).write(to: m, options: .atomic)) != nil { marker = m }
        }

        func remove() {
            guard !removed else { return }
            removed = true
            try? VMBackup.fm.removeItem(at: url)
            if lockFD >= 0 {
                flock(lockFD, LOCK_UN)
                close(lockFD)
                lockFD = -1
            }
            if let marker { try? VMBackup.fm.removeItem(at: marker) }
        }

        deinit {
            if lockFD >= 0 {
                flock(lockFD, LOCK_UN)
                close(lockFD)
            }
        }
    }

    private static var registryDir: URL {
        Paths.appSupport.appendingPathComponent("backup-staging", isDirectory: true)
    }

    /// Remove staging folders left behind by a crashed or killed process. A
    /// folder locked by another running Essplode is left alone.
    static func cleanupStale(in library: URL) {
        let reg = registryDir
        if let markers = try? fm.contentsOfDirectory(at: reg, includingPropertiesForKeys: nil) {
            for marker in markers {
                guard let data = try? Data(contentsOf: marker), let path = String(data: data, encoding: .utf8),
                      !path.isEmpty else {
                    try? fm.removeItem(at: marker)
                    continue
                }
                let url = URL(fileURLWithPath: path, isDirectory: true)
                guard url.lastPathComponent.hasPrefix(".essplode-backup-") else {
                    try? fm.removeItem(at: marker)
                    continue
                }
                // Keep the marker while the folder's parent is missing too: an
                // external drive may simply not be connected at this launch.
                var isDir: ObjCBool = false
                guard fm.fileExists(atPath: url.deletingLastPathComponent().path, isDirectory: &isDir), isDir.boolValue else { continue }
                if !fm.fileExists(atPath: url.path) {
                    try? fm.removeItem(at: marker)
                    continue
                }
                if removeStaleStage(url) { try? fm.removeItem(at: marker) }
            }
        }
        // Also catch unregistered leftovers next to machines (older versions
        // and a failure between mkdir and registering the folder).
        if let entries = try? fm.contentsOfDirectory(at: library, includingPropertiesForKeys: nil) {
            for url in entries where url.lastPathComponent.hasPrefix(".essplode-backup-") {
                _ = removeStaleStage(url)
            }
        }
    }

    private static func removeStaleStage(_ url: URL) -> Bool {
        var st = stat()
        guard lstat(url.path, &st) == 0 else { return true }
        guard (st.st_mode & S_IFMT) == S_IFDIR else { return true }
        let fd = open(url.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        guard fd >= 0 else { return false }
        defer { close(fd) }
        guard flock(fd, LOCK_EX | LOCK_NB) == 0 else { return false }
        let removed = (try? fm.removeItem(at: url)) != nil
        flock(fd, LOCK_UN)
        return removed
    }

    /// Returns false when the destination volume does not support hole punching.
    private static func punch(_ fd: Int32, from start: Int64, to end: Int64) throws -> Bool {
        guard end > start else { return true }
        var hole = fpunchhole()
        hole.fp_flags = 0
        hole.reserved = 0
        hole.fp_offset = off_t(start)
        hole.fp_length = off_t(end - start)
        if fcntl(fd, F_PUNCHHOLE, &hole) == 0 { return true }
        let error = errno
        if error == ENOTSUP || error == EOPNOTSUPP || error == ENOSYS || error == EINVAL { return false }
        throw fail("Cannot reclaim free space in restored disk: \(String(cString: strerror(error)))")
    }

    /// tar extraction can materialise small holes in a sparse disk as allocated
    /// zero blocks. Punch whole 4 KiB zero runs out again; reading a punched
    /// range still returns the same zeros.
    private static func trimZeros(in url: URL, job: Job? = nil) throws {
        let fd = open(url.path, O_RDWR | O_NOFOLLOW | O_CLOEXEC)
        guard fd >= 0 else { throw fail("Cannot open restored disk for trimming.") }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG, info.st_size > 0 else {
            throw fail("Restored disk is not a regular file.")
        }
        let block = 4096, chunkSize = 4 * 1024 * 1024
        let buffer = UnsafeMutablePointer<UInt8>.allocate(capacity: chunkSize)
        let zeros = UnsafeMutablePointer<UInt8>.allocate(capacity: block)
        zeros.initialize(repeating: 0, count: block)
        defer {
            buffer.deallocate()
            zeros.deinitialize(count: block)
            zeros.deallocate()
        }
        let size = info.st_size
        var offset: Int64 = 0, runStart: Int64 = -1, runEnd: Int64 = -1
        var supported = true
        while offset < size && supported {
            if let job { try job.check() }
            let want = Int(min(Int64(chunkSize), size - offset))
            var got = 0
            while got < want {
                let n = pread(fd, buffer.advanced(by: got), want - got, offset + Int64(got))
                if n > 0 { got += n }
                else if n == 0 { break }
                else if errno == EINTR { continue }
                else { throw fail("Cannot read restored disk: \(String(cString: strerror(errno)))") }
            }
            if got == 0 { break }
            let blocks = got / block
            for i in 0..<blocks {
                let position = offset + Int64(i * block)
                if memcmp(buffer.advanced(by: i * block), zeros, block) == 0 {
                    if runStart < 0 { runStart = position }
                    runEnd = position + Int64(block)
                } else if runStart >= 0 {
                    if try !punch(fd, from: runStart, to: runEnd) { supported = false; break }
                    runStart = -1
                }
            }
            offset += Int64(got)
        }
        if supported && runStart >= 0 {
            _ = try punch(fd, from: runStart, to: runEnd)
        }
    }

    /// Extraction needs room for the disks at their full logical size until
    /// their zero runs are trimmed again.
    private static func requireFreeSpace(_ needed: UInt64, in directory: URL) throws {
        var fs = statfs()
        guard statfs(directory.path, &fs) == 0, fs.f_bsize > 0 else {
            throw fail("Cannot check free space for the import: \(String(cString: strerror(errno)))")
        }
        let available = UInt64(fs.f_bavail) * UInt64(fs.f_bsize)
        guard needed <= available else {
            throw fail("Not enough free space to import this backup. Extracting its disks needs about \(diskSizeText(needed)), but only \(diskSizeText(available)) is available. Free up space and try again.")
        }
    }

    private static func regularFile(_ url: URL, max: Int64? = nil) throws -> stat {
        var st = stat()
        guard lstat(url.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG,
              st.st_nlink == 1, st.st_size > 0, max.map({ st.st_size <= $0 }) ?? true else {
            throw fail("Missing or invalid backup file: \(url.lastPathComponent).")
        }
        return st
    }

    private static func readSmall(_ url: URL, max: Int, job: Job? = nil) throws -> Data {
        if let job { try job.check() }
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
    /// Copies allocated extents in chunks so cancellation takes effect promptly.
    static func copySparse(from fd: Int32, to target: URL, job: Job? = nil) throws {
        if let job { try job.check() }
        var info = stat()
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG, info.st_size > 0 else {
            throw fail("Cannot inspect disk for copying.")
        }
        let size = info.st_size
        let out = open(target.path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0o600)
        guard out >= 0 else { throw fail("Cannot create staging disk.") }
        defer { close(out) }
        guard ftruncate(out, size) == 0 else {
            throw fail("Cannot size staging disk: \(String(cString: strerror(errno)))")
        }
        let chunk = 4 * 1024 * 1024
        var buffer = [UInt8](repeating: 0, count: chunk)
        var offset: Int64 = 0
        while offset < size {
            if let job { try job.check() }
            let data = lseek(fd, offset, SEEK_DATA)
            if data < 0 {
                if errno == ENXIO { break }
                throw fail("Cannot scan disk: \(String(cString: strerror(errno)))")
            }
            var hole = lseek(fd, data, SEEK_HOLE)
            if hole < 0 { hole = size }
            if hole <= data { hole = min(size, data + 1) }
            var pos = data
            while pos < hole && pos < size {
                if let job { try job.check() }
                let want = Int(min(Int64(chunk), min(hole, size) - pos))
                var got = 0
                while got < want {
                    let n = buffer.withUnsafeMutableBytes { raw in
                        pread(fd, raw.baseAddress!.advanced(by: got), want - got, pos + Int64(got))
                    }
                    if n > 0 { got += n }
                    else if n == 0 { break }
                    else if errno == EINTR { continue }
                    else { throw fail("Cannot read disk: \(String(cString: strerror(errno)))") }
                }
                if got == 0 { break }
                var written = 0
                while written < got {
                    let n = buffer.withUnsafeBytes { raw in
                        pwrite(out, raw.baseAddress!.advanced(by: written), got - written, pos + Int64(written))
                    }
                    if n > 0 { written += n }
                    else if n < 0 && errno == EINTR { continue }
                    else { throw fail("Cannot write staging disk: \(String(cString: strerror(errno)))") }
                }
                pos += Int64(got)
            }
            offset = max(hole, pos)
            if offset <= data { offset = data + 1 }
        }
        if let job { try job.check() }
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
    private static func stageDisk(_ source: URL, as name: String, in stage: URL, job: Job? = nil) throws -> Int32 {
        if let job { try job.check() }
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
                try copySparse(from: fd, to: target, job: job)
            }
            return fd
        } catch { close(fd); throw error }
    }

    private static func digest(_ file: FileHandle, length: UInt64, job: Job? = nil) throws -> Data {
        try file.seek(toOffset: 0)
        var remaining = length
        var hash = SHA256()
        while remaining != 0 {
            if let job { try job.check() }
            guard let bytes = try file.read(upToCount: Int(min(remaining, 4 * 1024 * 1024))), !bytes.isEmpty else {
                throw fail("Backup is incomplete.")
            }
            hash.update(data: bytes)
            remaining -= UInt64(bytes.count)
        }
        return Data(hash.finalize())
    }

    private static func seal(_ url: URL, job: Job? = nil) throws {
        let file = try FileHandle(forUpdating: url)
        defer { try? file.close() }
        let length = try file.seekToEnd()
        let hash = try digest(file, length: length, job: job)
        try file.seek(toOffset: length)
        try file.write(contentsOf: magic + hash)
        try file.synchronize()
    }

    private static func verify(_ file: FileHandle, job: Job? = nil) throws {
        let size = try file.seekToEnd(), footer = UInt64(magic.count + 32)
        guard size > footer, (size - footer) % 512 == 0 else { throw fail("Not a complete Essplode VM backup.") }
        try file.seek(toOffset: size - footer)
        guard let tail = try file.read(upToCount: Int(footer)), tail.count == footer,
              tail.starts(with: magic) else { throw fail("Unsupported VM backup format.") }
        let hash = try digest(file, length: size - footer, job: job)
        guard hash == tail.dropFirst(magic.count) else { throw fail("Backup checksum mismatch. The file may be damaged.") }
    }

    /// Only system tar, never a shell or the user's environment to interpret arguments.
    private static func tar(_ args: [String], input: FileHandle? = nil, job: Job? = nil) throws -> String {
        if let job { try job.check() }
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
        if let job { try job.spawn(task) } else { try task.run() }
        defer { job?.finished(task) }
        var output = Data(), tooLong = false, readError: Error?
        do {
            while let chunk = try pipe.fileHandleForReading.read(upToCount: 4096), !chunk.isEmpty {
                if output.count + chunk.count <= 65536 { output.append(chunk) } else { tooLong = true }
            }
        } catch { readError = error }
        task.waitUntilExit()
        if let job, job.isCancelled { throw EssplodeError.cancelled(job.what) }
        if let readError { throw readError }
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
        copy.shareClipboard = false
        copy.startAtLogin = false
        copy.suspended = nil
        copy.installing = nil
        copy.settingUp = nil
        copy.installGuestTools = nil
        return copy
    }

    static func export(store: MachineStore, folder: URL, to destination: URL, job: Job? = nil) throws {
        if let job { try job.check() }
        var existing = stat()
        guard lstat(destination.path, &existing) != 0, errno == ENOENT else {
            throw fail("Choose a new backup file; existing files are not replaced.")
        }
        let config = folder.appendingPathComponent("machine.json")
        let configData = try readSmall(config, max: 1 << 20, job: job)
        var settings = try JSONDecoder().decode(MachineSettings.self, from: configData)
        if settings.os == nil { settings.os = "Windows 11" }
        guard settings.image == nil, settings.installing != true, settings.settingUp != true,
              settings.suspended != true, !fm.fileExists(atPath: folder.appendingPathComponent("suspend.sfs").path),
              !store.isRunningOnDisk(folder: folder) else {
            throw fail("Shut down the installed machine before exporting it (suspended and bare-image machines are not supported).")
        }
        let targetStage = try Stage(in: destination.deletingLastPathComponent())
        defer { targetStage.remove() }
        try probePublication(in: targetStage.url, directory: false)
        try sync(destination.deletingLastPathComponent(), directory: true)
        let stage = try Stage(in: folder.deletingLastPathComponent())
        defer { stage.remove() }
        var locks: [Int32] = []
        defer { for fd in locks { close(fd) } }
        locks.append(try stageDisk(folder.appendingPathComponent("disk.img"), as: "disk.img", in: stage.url, job: job))
        var names = ["machine.json", "disk.img"]
        for (path, name) in [(settings.disk2, "disk2.img"), (settings.disk3, "disk3.img")] {
            if let path {
                locks.append(try stageDisk(store.resolveInputPath(path, folder: folder), as: name, in: stage.url, job: job))
                names.append(name)
            }
        }
        if !MachineStore.isXP(settings.os ?? "") {
            let vars = folder.appendingPathComponent("vars.fd")
            let data = try readSmall(vars, max: 16 << 20, job: job)
            try data.write(to: stage.url.appendingPathComponent("vars.fd"))
            names.append("vars.fd")
        }
        // Recheck checkpoint after acquiring the disk lock (a terminal VM could
        // have finished suspending between the first check and the lock).
        guard !fm.fileExists(atPath: folder.appendingPathComponent("suspend.sfs").path),
              try readSmall(config, max: 1 << 20, job: job) == configData else {
            throw fail("The machine settings or suspended state changed during export. Try again after shutdown.")
        }
        try store.saveSettings(portable(settings, extra2: settings.disk2 != nil, extra3: settings.disk3 != nil), folder: stage.url)
        let temporary = targetStage.url.appendingPathComponent("backup.tar")
        _ = try tar(["-c", "--format", "pax", "--no-mac-metadata", "--no-acls", "--no-xattrs", "--no-fflags", "-f", temporary.path, "-C", stage.url.path] + names, job: job)
        if let job { try job.check() }
        guard chmod(temporary.path, 0o600) == 0 else { throw fail("Cannot protect backup file permissions.") }
        try seal(temporary, job: job)
        try sync(temporary)
        try sync(targetStage.url, directory: true)
        if let job { try job.check() }
        guard try publish(temporary, to: destination) else { throw fail("A file already exists at the chosen backup path.") }
        try syncPublishedParent(destination)
    }

    static func restore(store: MachineStore, from archive: URL, into library: URL, job: Job? = nil) throws -> Machine {
        if let job { try job.check() }
        let fd = open(archive.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard fd >= 0 else { throw fail("Cannot open the backup.") }
        let input = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
        defer { try? input.close() }
        var info = stat()
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG, flock(fd, LOCK_SH | LOCK_NB) == 0 else {
            throw fail("Backup is not an available regular file.")
        }
        try verify(input, job: job)
        let names = try tar(["-tf", "-"], input: input, job: job).split(separator: "\n").map(String.init)
        let listed = Set(names)
        guard names.count == listed.count, listed.isSubset(of: members), listed.contains("machine.json"), listed.contains("disk.img") else {
            throw fail("Unexpected files in VM backup.")
        }
        let details = try tar(["--numeric-owner", "-tvf", "-"], input: input, job: job).split(separator: "\n")
        guard details.count == names.count else {
            throw fail("VM backup must contain only regular files.")
        }
        var requiredSpace: UInt64 = 0
        for line in details {
            let fields = line.split(separator: " ", omittingEmptySubsequences: true)
            guard line.first == "-", fields.count >= 5, let size = UInt64(fields[4]) else {
                throw fail("VM backup must contain only regular files.")
            }
            let (total, overflow) = requiredSpace.addingReportingOverflow(size)
            guard !overflow else { throw fail("VM backup is too large to import.") }
            requiredSpace = total
        }
        try fm.createDirectory(at: library, withIntermediateDirectories: true)
        try requireFreeSpace(requiredSpace, in: library)
        let stage = try Stage(in: library)
        defer { stage.remove() }
        try probePublication(in: stage.url, directory: true)
        try sync(library, directory: true)
        _ = try tar(["-xkf", "-", "--no-same-owner", "--no-same-permissions", "--no-acls", "--no-xattrs", "--no-fflags", "--no-mac-metadata", "-C", stage.url.path] + names, input: input, job: job)
        // Reject links, unexpected members and incomplete settings before a
        // directory is ever visible to machine discovery.
        let actual = try fm.contentsOfDirectory(atPath: stage.url.path)
        guard Set(actual) == listed else { throw fail("Unexpected extracted files in VM backup.") }
        for name in actual {
            let cap: Int64? = name == "machine.json" ? 1 << 20 : name == "vars.fd" ? 16 << 20 : nil
            let file = stage.url.appendingPathComponent(name)
            _ = try regularFile(file, max: cap)
            guard chmod(file.path, 0o600) == 0 else { throw fail("Cannot protect restored file permissions.") }
        }
        let settings = try JSONDecoder().decode(MachineSettings.self, from: readSmall(stage.url.appendingPathComponent("machine.json"), max: 1 << 20, job: job))
        guard let os = settings.os, !os.isEmpty, (MachineStore.isXP(os) == !listed.contains("vars.fd")),
              settings.disk2 == (listed.contains("disk2.img") ? "disk2.img" : nil),
              settings.disk3 == (listed.contains("disk3.img") ? "disk3.img" : nil),
              settings.image == nil, settings.suspended != true, settings.installing != true, settings.settingUp != true else {
            throw fail("Backup settings do not match its files.")
        }
        // Detect a changing backup even if the filesystem ignores our advisory lock.
        try verify(input, job: job)
        for name in ["disk.img", "disk2.img", "disk3.img"] where listed.contains(name) {
            try trimZeros(in: stage.url.appendingPathComponent(name), job: job)
        }
        var name = (settings.name ?? "Imported VM").trimmingCharacters(in: .whitespacesAndNewlines)
        if name.isEmpty || name.hasPrefix(".") || name.contains("/") || name.contains(":") || name.utf8.count > 180 || name.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains) { name = "Imported VM" }
        var imported = portable(settings, extra2: listed.contains("disk2.img"), extra3: listed.contains("disk3.img"))
        for name in actual where name != "machine.json" {
            if let job { try job.check() }
            try sync(stage.url.appendingPathComponent(name))
        }
        for index in 1...10000 {
            if let job { try job.check() }
            let candidate = index == 1 ? name : "\(name) (\(index))"
            let dest = library.appendingPathComponent(candidate, isDirectory: true)
            var existing = stat()
            if lstat(dest.path, &existing) == 0 { continue }
            imported.name = candidate
            try store.saveSettings(imported, folder: stage.url)
            try sync(stage.url.appendingPathComponent("machine.json"))
            try sync(stage.url, directory: true)
            let saved = store.loadSettings(folder: stage.url)
            if try !publish(stage.url, to: dest) { continue }
            try syncPublishedParent(dest)
            return Machine(id: dest.path, name: candidate, os: os, folder: dest, isAppSupport: true, settings: saved)
        }
        throw fail("Cannot choose a unique machine name.")
    }
}

extension MachineStore {
    func exportBackup(folder: URL, to archive: URL, job: VMBackup.Job? = nil) throws {
        try VMBackup.export(store: self, folder: folder, to: archive, job: job)
    }
    func importBackup(from archive: URL, into library: URL = Paths.machinesDir, job: VMBackup.Job? = nil) throws -> Machine {
        try VMBackup.restore(store: self, from: archive, into: library, job: job)
    }
}
