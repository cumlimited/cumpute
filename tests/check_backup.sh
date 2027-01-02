#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d "${TMPDIR%/}/check_backup.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/main.swift" <<'SWIFT'
import Foundation
import Darwin
import CryptoKit

let fm = FileManager.default
let base = URL(fileURLWithPath: CommandLine.arguments[1])
let machine = base.appendingPathComponent("source")
let library = base.appendingPathComponent("library")
try fm.createDirectory(at: machine, withIntermediateDirectories: true)
let disk = machine.appendingPathComponent("disk.img")
let extra = machine.appendingPathComponent("extra.img")
let vars = machine.appendingPathComponent("vars.fd")
let archive = base.appendingPathComponent("Windows.essplodevm")
let store = MachineStore()
try store.createDisk(at: disk, size: "1G")
let marker = Data("Essplode backup test".utf8)
let f = try FileHandle(forWritingTo: disk)
try f.seek(toOffset: 500*1024*1024)
try f.write(contentsOf: marker)
try f.close()
try Data("secondary".utf8).write(to: extra)
try Data("firmware".utf8).write(to: vars)
try Data("private log fixture".utf8).write(to: machine.appendingPathComponent("log.txt"))
try fm.createDirectory(at: machine.appendingPathComponent("snapshots"), withIntermediateDirectories: true)

var settings = MachineSettings()
settings.name = "Windows Test"
settings.os = "Windows 11"
settings.disk2 = extra.path
settings.shares = ["/unsafe/host/path"]
settings.cd = "/old/installer.iso"
settings.startAtLogin = true
settings.shareClipboard = true
try store.saveSettings(settings, folder: machine)
let original = try Data(contentsOf: machine.appendingPathComponent("machine.json"))
func rejects(_ name: String, _ body: () throws -> Void) {
    do { try body(); fatalError("accepted " + name) } catch { print("rejected " + name) }
}
func rejectsWith(_ name: String, _ text: String, _ body: () throws -> Void) {
    do { try body(); fatalError("accepted " + name) }
    catch {
        precondition(error.localizedDescription.contains(text), "unexpected \(name) error: \(error.localizedDescription)")
        print("rejected " + name)
    }
}
try store.exportBackup(folder: machine, to: archive)
let bytes = try fm.attributesOfItem(atPath: archive.path)[.size] as! NSNumber
precondition(bytes.int64Value < 2*1024*1024, "archive not sparse")
let restored = try store.importBackup(from: archive, into: library)
let restoredDisk = restored.folder.appendingPathComponent("disk.img")
let restoredFH = try FileHandle(forReadingFrom: restoredDisk)
let restoredSize = try restoredFH.seekToEnd()
precondition(restoredSize == 1024*1024*1024)
try restoredFH.seek(toOffset: 500*1024*1024)
let readMarker = try restoredFH.read(upToCount: marker.count)
precondition(readMarker == marker)
try restoredFH.close()
let size = store.diskUsage(restoredDisk)!
precondition(size.used < 2*1024*1024)
let fallback = base.appendingPathComponent("fallback.img")
let copyFD = open(disk.path, O_RDONLY)
precondition(copyFD >= 0)
try VMBackup.copySparse(from: copyFD, to: fallback)
close(copyFD)
let fallbackUsage = store.diskUsage(fallback)!
precondition(fallbackUsage.capacity == 1024*1024*1024 && fallbackUsage.used < 2*1024*1024)
let fallbackReader = try FileHandle(forReadingFrom: fallback)
try fallbackReader.seek(toOffset: 500*1024*1024)
let fallbackMarker = try fallbackReader.read(upToCount: marker.count)
precondition(fallbackMarker == marker)
try fallbackReader.close()

let restoredExtra = try Data(contentsOf: restored.folder.appendingPathComponent("disk2.img"))
precondition(restoredExtra == Data("secondary".utf8))
let restoredVars = try Data(contentsOf: restored.folder.appendingPathComponent("vars.fd"))
precondition(restoredVars == Data("firmware".utf8))
let cfg = store.loadSettings(folder: restored.folder)
precondition(cfg.disk2 == "disk2.img" && cfg.shares.isEmpty && cfg.cd == nil && !cfg.startAtLogin && !cfg.shareClipboard)
precondition(!fm.fileExists(atPath: restored.folder.appendingPathComponent("log.txt").path))
precondition(!fm.fileExists(atPath: restored.folder.appendingPathComponent("snapshots").path))
let after = try Data(contentsOf: machine.appendingPathComponent("machine.json"))
precondition(original == after)
let second = try store.importBackup(from: archive, into: library)
precondition(second.folder != restored.folder)
try fm.createSymbolicLink(atPath: library.appendingPathComponent("Windows Test (3)").path, withDestinationPath: "missing")
let third = try store.importBackup(from: archive, into: library)
precondition(third.name == "Windows Test (4)", "do not replace or fail on a dangling name")

rejects("existing archive") { try store.exportBackup(folder: machine, to: archive) }
let cancelled = VMBackup.Job("Export")
cancelled.cancel()
rejects("cancelled export") { try store.exportBackup(folder: machine, to: base.appendingPathComponent("cancelled.essplodevm"), job: cancelled) }
precondition(!fm.fileExists(atPath: base.appendingPathComponent("cancelled.essplodevm").path))
let sleeper = VMBackup.Job("Sleep")
let sleeping = Process()
sleeping.executableURL = URL(fileURLWithPath: "/bin/sleep")
sleeping.arguments = ["30"]
try sleeper.spawn(sleeping)
sleeper.cancel()
sleeping.waitUntilExit()
precondition(!sleeping.isRunning)
// A stale staging folder is removed on the next launch, but one still locked
// by a live process is left alone.
let stale = library.appendingPathComponent(".essplode-backup-stale", isDirectory: true)
try fm.createDirectory(at: stale, withIntermediateDirectories: true)
try Data("stale staging".utf8).write(to: stale.appendingPathComponent("disk.img"))
VMBackup.cleanupStale(in: library)
precondition(!fm.fileExists(atPath: stale.path))
let live = library.appendingPathComponent(".essplode-backup-live", isDirectory: true)
try fm.createDirectory(at: live, withIntermediateDirectories: true)
let liveFD = open(live.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)
precondition(liveFD >= 0 && flock(liveFD, LOCK_EX | LOCK_NB) == 0)
VMBackup.cleanupStale(in: library)
precondition(fm.fileExists(atPath: live.path))
flock(liveFD, LOCK_UN)
close(liveFD)
VMBackup.cleanupStale(in: library)
precondition(!fm.fileExists(atPath: live.path))
// Staging on a destination volume is found through the registry even when it
// is outside the machine library.
let external = base.appendingPathComponent(".essplode-backup-external", isDirectory: true)
try fm.createDirectory(at: external, withIntermediateDirectories: true)
let registry = base.appendingPathComponent("support/backup-staging", isDirectory: true)
try fm.createDirectory(at: registry, withIntermediateDirectories: true)
let stageMarker = registry.appendingPathComponent("external.stage")
try Data(external.path.utf8).write(to: stageMarker)
VMBackup.cleanupStale(in: library)
precondition(!fm.fileExists(atPath: external.path) && !fm.fileExists(atPath: stageMarker.path))
// A destination drive that is not connected at launch keeps its marker, so the
// hidden folder is cleaned up once the drive is back.
let offlineVolume = base.appendingPathComponent("offline-volume", isDirectory: true)
try fm.createDirectory(at: offlineVolume, withIntermediateDirectories: true)
let offlineStage = offlineVolume.appendingPathComponent(".essplode-backup-offline", isDirectory: true)
try fm.createDirectory(at: offlineStage, withIntermediateDirectories: true)
let offlineMarker = registry.appendingPathComponent("offline.stage")
try Data(offlineStage.path.utf8).write(to: offlineMarker)
try fm.moveItem(at: offlineVolume, to: base.appendingPathComponent("offline-volume.unplugged"))
VMBackup.cleanupStale(in: library)
precondition(fm.fileExists(atPath: offlineMarker.path), "marker must survive a missing volume")
try fm.moveItem(at: base.appendingPathComponent("offline-volume.unplugged"), to: offlineVolume)
VMBackup.cleanupStale(in: library)
precondition(!fm.fileExists(atPath: offlineStage.path) && !fm.fileExists(atPath: offlineMarker.path))
// A marker whose folder vanished while the volume is present is still cleared.
let goneStage = offlineVolume.appendingPathComponent(".essplode-backup-gone", isDirectory: true)
let goneMarker = registry.appendingPathComponent("gone.stage")
try Data(goneStage.path.utf8).write(to: goneMarker)
VMBackup.cleanupStale(in: library)
precondition(!fm.fileExists(atPath: goneMarker.path))
let corrupt = base.appendingPathComponent("corrupt.essplodevm")
try fm.copyItem(at: archive, to: corrupt)
let cf = try FileHandle(forWritingTo: corrupt)
try cf.seek(toOffset: 512)
try cf.write(contentsOf: Data([55,66,77]))
try cf.close()
let countBefore = try fm.contentsOfDirectory(atPath: library.path).count
rejects("corrupt archive") { _ = try store.importBackup(from: corrupt, into: library) }
let truncated = base.appendingPathComponent("truncated.essplodevm")
try fm.copyItem(at: archive, to: truncated)
let partial = try FileHandle(forWritingTo: truncated)
let last = try partial.seekToEnd()
try partial.truncate(atOffset: last - 1)
try partial.close()
rejects("truncated archive") { _ = try store.importBackup(from: truncated, into: library) }

// Synthetic archives with valid checksums but unexpected content must still
// be rejected. This checksum is for corruption detection, not authentication.
func fixtureArchive(_ fixture: URL, members: [String], name: String) throws -> URL {
    let output = base.appendingPathComponent(name + ".essplodevm")
    let task = Process()
    task.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    task.arguments = ["-cf", output.path, "--format", "pax", "--no-mac-metadata", "-C", fixture.path] + members
    try task.run()
    task.waitUntilExit()
    precondition(task.terminationStatus == 0)
    let data = try Data(contentsOf: output)
    let fh = try FileHandle(forWritingTo: output)
    try fh.seekToEnd()
    try fh.write(contentsOf: Data("EssplodeVM1\n".utf8) + Data(SHA256.hash(data: data)))
    try fh.close()
    return output
}
let fixture = base.appendingPathComponent("fixture")
try fm.createDirectory(at: fixture, withIntermediateDirectories: true)
try Data([1]).write(to: fixture.appendingPathComponent("disk.img"))
try Data([2]).write(to: fixture.appendingPathComponent("vars.fd"))
try store.saveSettings(settings, folder: fixture)
try Data([3]).write(to: fixture.appendingPathComponent("unexpected.txt"))
let unexpected = try fixtureArchive(fixture, members: ["disk.img", "vars.fd", "machine.json", "unexpected.txt"], name: "unexpected")
rejects("unexpected member") { _ = try store.importBackup(from: unexpected, into: library) }
let incomplete = try fixtureArchive(fixture, members: ["disk.img", "machine.json"], name: "no-vars")
rejects("missing firmware") { _ = try store.importBackup(from: incomplete, into: library) }
let mismatch = try fixtureArchive(fixture, members: ["disk.img", "vars.fd", "machine.json"], name: "settings-mismatch")
rejects("settings and members mismatch") { _ = try store.importBackup(from: mismatch, into: library) }
try fm.removeItem(at: fixture.appendingPathComponent("disk.img"))
try fm.createSymbolicLink(atPath: fixture.appendingPathComponent("disk.img").path, withDestinationPath: "unexpected.txt")
let link = try fixtureArchive(fixture, members: ["disk.img", "vars.fd", "machine.json"], name: "link")
rejects("non-regular member") { _ = try store.importBackup(from: link, into: library) }
let fifo = base.appendingPathComponent("fifo.essplodevm")
precondition(mkfifo(fifo.path, 0o600) == 0)
alarm(3)
rejects("non-regular input") { _ = try store.importBackup(from: fifo, into: library) }
alarm(0)
let countAfter = try fm.contentsOfDirectory(atPath: library.path).count
precondition(countBefore == countAfter)
let lock = open(disk.path, O_RDONLY)
precondition(flock(lock, LOCK_EX | LOCK_NB) == 0)
rejects("locked VM") { try store.exportBackup(folder: machine, to: base.appendingPathComponent("locked.essplodevm")) }
close(lock)
try Data().write(to: machine.appendingPathComponent("suspend.sfs"))
rejects("suspended VM") { try store.exportBackup(folder: machine, to: base.appendingPathComponent("suspended.essplodevm")) }

// A disk with a few thousand small holes: tar extraction fills them with zero
// blocks, so import has to punch those runs out again and keep the content.
let holesSrc = base.appendingPathComponent("SmallHoles", isDirectory: true)
try fm.createDirectory(at: holesSrc, withIntermediateDirectories: true)
let holesDisk = holesSrc.appendingPathComponent("disk.img")
let holesBytes = 64 * 1024 * 1024
let holesFD = open(holesDisk.path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0o600)
precondition(holesFD >= 0 && ftruncate(holesFD, off_t(holesBytes)) == 0)
var holeFill = [UInt8](repeating: 0, count: 1 << 20)
for i in 0..<holeFill.count { holeFill[i] = UInt8(i % 251 + 1) }
var filled = 0
while filled < holesBytes {
    let n = holeFill.withUnsafeBytes { raw in
        pwrite(holesFD, raw.baseAddress!, min(holeFill.count, holesBytes - filled), off_t(filled))
    }
    precondition(n > 0)
    filled += n
}
for i in 0..<3000 {
    var h = fpunchhole()
    h.fp_flags = 0; h.reserved = 0
    h.fp_offset = off_t(1 << 20) + off_t(i * 16384)
    h.fp_length = 12288
    precondition(fcntl(holesFD, F_PUNCHHOLE, &h) == 0)
}
close(holesFD)
let holesSourceUsed = store.diskUsage(holesDisk)!.used
precondition(holesSourceUsed < holesBytes / 2, "fixture holes were not created")
try Data("small firmware".utf8).write(to: holesSrc.appendingPathComponent("vars.fd"))
var holeSettings = MachineSettings(); holeSettings.name = "SmallHoles"; holeSettings.os = "Windows 11"
try store.saveSettings(holeSettings, folder: holesSrc)
let holesArchive = base.appendingPathComponent("SmallHoles.essplodevm")
try store.exportBackup(folder: holesSrc, to: holesArchive)
let holesRestored = try store.importBackup(from: holesArchive, into: library)
let holesRestoredDisk = holesRestored.folder.appendingPathComponent("disk.img")
let holesRestoredUsed = store.diskUsage(holesRestoredDisk)!.used
precondition(holesRestoredUsed < holesSourceUsed + 8 * 1024 * 1024,
             "small holes were not reclaimed: restored \(holesRestoredUsed), source \(holesSourceUsed)")
let holesSame = try Data(contentsOf: holesDisk) == Data(contentsOf: holesRestoredDisk)
precondition(holesSame, "small-hole disk content changed")
print("small holes: source \(holesSourceUsed), restored \(holesRestoredUsed)")

// The destination must be able to hold the disks at their full expanded size
// before extraction starts.
let hugeSrc = base.appendingPathComponent("TooBig", isDirectory: true)
try fm.createDirectory(at: hugeSrc, withIntermediateDirectories: true)
var space = statfs()
precondition(statfs(base.path, &space) == 0)
let available = UInt64(space.f_bavail) * UInt64(space.f_bsize)
let hugeBytes = (available + 2 * 1024 * 1024 * 1024) / 512 * 512
let hugeDisk = hugeSrc.appendingPathComponent("disk.img")
let hugeFD = open(hugeDisk.path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0o600)
precondition(hugeFD >= 0 && ftruncate(hugeFD, off_t(hugeBytes)) == 0)
precondition(pwrite(hugeFD, "x", 1, 0) == 1)
close(hugeFD)
try Data("huge firmware".utf8).write(to: hugeSrc.appendingPathComponent("vars.fd"))
var hugeSettings = MachineSettings(); hugeSettings.name = "TooBig"; hugeSettings.os = "Windows 11"
try store.saveSettings(hugeSettings, folder: hugeSrc)
let hugeArchive = base.appendingPathComponent("TooBig.essplodevm")
try store.exportBackup(folder: hugeSrc, to: hugeArchive)
let hugeBefore = try fm.contentsOfDirectory(atPath: library.path).count
rejectsWith("insufficient free space", "Not enough free space") {
    _ = try store.importBackup(from: hugeArchive, into: library)
}
let hugeAfter = try fm.contentsOfDirectory(atPath: library.path)
precondition(hugeAfter.count == hugeBefore, "no partial machine after low space")
precondition(hugeAfter.filter { $0.hasPrefix(".essplode-backup-") }.isEmpty)

print("check_backup: ok (portable sparse roundtrip, corruption, collision, locking)")
SWIFT
swiftc -module-cache-path "$tmp/cache" -disable-sandbox -swift-version 5 -target arm64-apple-macos14.0 \
 "$root/app/Models.swift" "$root/app/ClassicLook.swift" "$root/app/OldName.swift" "$root/app/ShaCrypt.swift" "$root/app/HaikuDisk.swift" "$root/app/WindowsDisc.swift" "$root/app/Live.swift" "$root/app/Store.swift" "$tmp/main.swift" \
 $(test ! -f "$root/app/Backup.swift" || printf '%s' "$root/app/Backup.swift") -framework ServiceManagement -framework IOKit -o "$tmp/check"
CUM_PUTE_SUPPORT="$tmp/support" "$tmp/check" "$tmp"
