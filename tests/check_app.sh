#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Compares Essplode --print-command with windows.sh for the same machine settings without starting a VM.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
app="${CHECK_APP_CLI:-$root/build/Essplode.app/Contents/MacOS/Essplode}"
[ -x "$app" ] || { echo "check_app: run make app first" >&2; exit 1; }
tmp=$(mktemp -d "${TMPDIR%/}/check_app.XXXXXX")
# The standalone Swift store test has no app bundle. Use the same firmware as the app when present.
fw="$(dirname "$app")/../Resources/edk2-x86_64-code.fd"
[ ! -f "$fw" ] || cp "$fw" "$tmp/edk2-x86_64-code.fd"
trap 'rm -rf "$tmp"' 0 1 2 15
# Exercise the same argument parser and commands without linking the GUI entry point.
if [ "${CHECK_CLI_ONLY:-0}" = 1 ]; then
    app="$tmp/check_cli"
    swiftc -D CHECK_CLI -module-cache-path "$root/build/ModuleCache" -disable-sandbox -swift-version 5 -target arm64-apple-macos14.0 \
        "$root/app/Models.swift" "$root/app/ClassicLook.swift" "$root/app/OldName.swift" "$root/app/ShaCrypt.swift" "$root/app/HaikuDisk.swift" "$root/app/WindowsDisc.swift" "$root/app/Live.swift" "$root/app/Store.swift" "$root/app/Backup.swift" "$root/app/main.swift" \
        -framework ServiceManagement -framework IOKit -o "$app"
    export CUM_PUTE_SUPERFAST="$root/build/Essplode.app/Contents/MacOS/superfast"
fi
repo=$tmp/repo
shared=$tmp/shared
mkdir -p "$repo/build" "$repo/win" "$repo/tools" "$shared"
cp "$root/windows.sh" "$repo/windows.sh"
cp "$root/tools/make-vars.sh" "$repo/tools/make-vars.sh"
: > "$repo/win/vars.fd"
: > "$repo/win/disk.img"
: > "$repo/disk2.img"
: > "$tmp/disk3.img"
cat > "$repo/Makefile" <<'EOF'
build/superfast:
	@true
EOF
cat > "$repo/build/superfast" <<'EOF'
#!/bin/sh
printf '%s\n' "$0" "$@" > "$SF_CAPTURE_ARGV"
env > "$SF_CAPTURE_ENV"
exit 0
EOF
chmod +x "$repo/build/superfast"
cat > "$repo/win/machine.json" <<EOF
{
  "cores": 3,
  "memory": 4096,
  "sound": false,
  "network": true,
  "portForwards": [
    {"proto": "tcp", "host": 8080, "guest": 80},
    {"proto": "udp", "host": 5353, "guest": 53}
  ],
  "display": "1440x900",
  "refresh": 120,
  "keys": "pc",
  "release": "ctrl+cmd",
  "cpuLimit": 50,
  "startAtLogin": true,
  "suspendOnQuit": true,
  "retina": true,
  "diskLight": true,
  "cd3": "third disc.iso",
  "cd4": "$tmp/fourth.iso",
  "fullscreen": true,
  "fullscreenScreen": 2,
  "share": "$shared",
  "disk2": "../disk2.img",
  "disk3": "$tmp/disk3.img"
}
EOF
env -u SF_CLIPBOARD -u SF_DROP HEADLESS=1 CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" \
    "$app" --print-command "$repo/win" > "$tmp/app.json"
# Match the app's bundled code when present. The launcher otherwise uses the host directory.
code="$root/build/Essplode.app/Contents/Resources/edk2-x86_64-code.fd"
if [ ! -f "$code" ] || [ "${CHECK_CLI_ONLY:-0}" = 1 ]; then code=; fi
(cd "$repo" && env FIRMWARE_FD="$code" HEADLESS=1 P=3 M=4096 SHARE="$shared" HZ=120 SF_DISPLAY=1440x900 SF_RETINA=1 SF_DISKLIGHT=1 CD3="$repo/win/third disc.iso" CD4="$tmp/fourth.iso" SF_FULLSCREEN=2 \
    FWD=tcp:8080:80,udp:5353:53 SF_CPU_LIMIT=50 SF_KEYS=pc SF_RELEASE=ctrl+cmd \
    DISK2="$repo/disk2.img" DISK3="$tmp/disk3.img" \
    SF_CAPTURE_ARGV="$tmp/win.argv" SF_CAPTURE_ENV="$tmp/win.env" \
    sh "$repo/windows.sh" -n)
mkdir -p "$tmp/off" "$tmp/support/Machines/Legacy"
cat > "$tmp/off/machine.json" <<'EOF'
{"cores": 2, "memory": 2048, "networkMode": "off",
 "portForwards": [{"proto": "tcp", "host": 8080, "guest": 80}]}
EOF
env HEADLESS=1 SF_DISKLIGHT=1 CD=bad CD2=bad CD3=bad CD4=bad CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" \
    "$app" --print-command "$tmp/off" > "$tmp/off.json"
cat > "$tmp/support/Machines/Legacy/machine.json" <<'EOF'
{"name": "Legacy", "network": "nat", "fwd": "udp:5353:53,tcp:8080:80"}
EOF
env HEADLESS=1 CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" \
    "$app" --list > "$tmp/list.json"
python3 - "$tmp/app.json" "$repo" "$tmp/win.argv" "$tmp/win.env" "$tmp/off.json" "$tmp/list.json" <<'PY'
import json, os, sys

app = json.load(open(sys.argv[1]))
root = os.path.realpath(sys.argv[2])
win_argv = open(sys.argv[3], "rb").read().decode().splitlines()

def norm(arg, first=False):
    if first:
        return os.path.basename(arg)
    if "/" in arg and not arg.startswith("-"):
        p = arg if os.path.isabs(arg) else os.path.join(root, arg)
        return os.path.realpath(p) if os.path.exists(p) else os.path.normpath(p)
    return arg

a = [norm(x, i == 0) for i, x in enumerate(app["argv"])]
w = [norm(x, i == 0) for i, x in enumerate(win_argv)]
if a != w:
    print("check_app: argv differs", file=sys.stderr)
    print("  app:     ", a, file=sys.stderr)
    print("  windows: ", w, file=sys.stderr)
    sys.exit(1)

win_env = {}
for line in open(sys.argv[4], "rb").read().decode().splitlines():
    k, _, v = line.partition("=")
    win_env[k] = v
for k in ("HZ", "SHARE", "SF_DISPLAY", "SF_RETINA", "SF_DISKLIGHT", "CD3", "CD4", "SF_FULLSCREEN", "SF_KEYS", "SF_RELEASE", "DISK2", "DISK3", "FWD", "SF_CPU_LIMIT"):
    av, wv = app["env"].get(k), win_env.get(k)
    if k in ("SHARE", "CD3", "CD4", "DISK2", "DISK3") and av is not None and wv is not None:
        av, wv = os.path.realpath(av), os.path.realpath(wv)
    if av != wv:
        print("check_app: environment %s differs: %r vs %r" % (k, av, wv), file=sys.stderr)
        sys.exit(1)

off = json.load(open(sys.argv[5]))
assert off["env"]["SF_DISKLIGHT"] == "0"
assert all(k not in off["env"] for k in ("CD", "CD2", "CD3", "CD4"))
if "-n" in off["argv"] or off["env"].get("FWD") != "":
    print("check_app: network off must drop -n and clear FWD", off["argv"], off["env"].get("FWD"), file=sys.stderr)
    sys.exit(1)

entries = {os.path.realpath(e["path"]): e for e in json.load(open(sys.argv[6]))}
win = entries.get(os.path.join(root, "win"))
if not win or not win["network"] or win["networkMode"] != "nat" or win["fwd"] != "tcp:8080:80,udp:5353:53" \
        or win["portForwards"] != [{"proto": "tcp", "host": 8080, "guest": 80}, {"proto": "udp", "host": 5353, "guest": 53}]:
    print("check_app: --list network/forwarding differs", win, file=sys.stderr)
    sys.exit(1)
for key, value in dict(microphone=False, retina=True, diskLight=True, cd3="third disc.iso", cd4=os.path.join(os.path.dirname(sys.argv[6]), "fourth.iso"), fullscreen=True, fullscreenScreen=2, hz=120,
                       keys="pc", release="ctrl+cmd", cpuLimit=50, onlyOnBattery=False,
                       startAtLogin=True, suspendOnQuit=True, shareClipboard=True, shareDrop=True,
                       shares=[win["share"]], disk2="../disk2.img", disk3=os.path.join(os.path.dirname(sys.argv[6]), "disk3.img")).items():
    assert win[key] == value, (key, win[key], value)
legacy = entries.get(os.path.realpath(os.path.join(os.path.dirname(sys.argv[6]), "support", "Machines", "Legacy")))
if not legacy or legacy["networkMode"] != "nat" or legacy["fwd"] != "udp:5353:53,tcp:8080:80" or legacy["microphone"] is not False:
    print("check_app: legacy string network/fwd differs", legacy, file=sys.stderr)
    sys.exit(1)
PY
# Exercise model and store behavior without starting the app or a guest.
mkdir -p "$repo/tools/linux/autoinstall" "$repo/tools/linux/kickstart"
cp "$root/tools/disk-grow.sh" "$repo/tools/"
cp "$root/tools/linux/autoinstall/user-data" "$root/tools/linux/autoinstall/meta-data" "$root/tools/linux/autoinstall/README.md" "$repo/tools/linux/autoinstall/"
cp "$root/tools/linux/kickstart/ks.cfg" "$root/tools/linux/kickstart/README.md" "$repo/tools/linux/kickstart/"
cp "$root/tools/linux/install.sh" "$root/tools/linux/sfagent.c" "$root/tools/linux/sfagent.service" "$root/tools/linux/sfresize" "$root/tools/linux/sfresize-gnome" "$root/tools/linux/README.md" "$repo/tools/linux/"
fake="$tmp/support/Machines/Fake"
mkdir -p "$fake/setup" "$fake/snapshots/s1" "$fake/nested"
printf '{"name":"Fake","os":"Windows 11","cores":2,"memory":2048,"sound":false,"network":true}\n' > "$fake/machine.json"
printf 'diskdata\n' > "$fake/disk.img"
printf 'varsdata\n' > "$fake/vars.fd"
printf 'setupdata\n' > "$fake/setup/autounattend.xml"
printf 'nested\n' > "$fake/nested/file.txt"
printf 'snap\n' > "$fake/snapshots/s1/disk.img"
printf 'log\n' > "$fake/log.txt"
printf 'serial\n' > "$fake/serial.txt"
mkfifo "$fake/ctl"
cat > "$tmp/main.swift" <<'SWIFT'
import Darwin
import Foundation

let manager = MachineManager()
let store = manager.store
let machine = manager.machines.first { $0.folder.lastPathComponent == "win" }!
let folder = machine.folder
var s = machine.settings
s.onlyOnBattery = true
s.shareClipboard = false
s.shareDrop = false
s.shares.append("Second=../second")
try store.saveSettings(s, folder: folder)
precondition(store.loadSettings(folder: folder) == s, "combined settings must round-trip")
for battery in [true, false] {
    let plan = try store.launchPlan(settings: s, folder: folder, headless: true, onBattery: battery)
    precondition(plan.env["SF_CPU_LIMIT"] == (battery ? "50" : "100"))
    precondition(plan.env["SF_CLIPBOARD"] == "0" && plan.env["SF_DROP"] == "0")
    precondition(plan.env["SF_SETTINGS"] == folder.appendingPathComponent("machine.json").path)
    precondition(plan.env["SHARE"]!.contains(":Second="))
    precondition(!plan.args.contains("-w"))
}
let extra = try store.createExtraDisk(folder: folder, size: "1MiB")
precondition(store.fileSize(extra) == 1048576)
let grown = try store.growDisk(folder: folder, size: "2M")
precondition(grown == 2097152)
precondition((try? store.growDisk(folder: folder, size: "1M")) == nil)
let usages = store.diskUsages(folder: folder)
precondition(usages.map(\.label) == ["Main disk", "Extra disk 2", "Extra disk 3"], "disk usages must include the main and extra disks")
precondition(usages[0].capacity == 2097152 && usages[1].capacity == 0 && usages[2].capacity == 0)
precondition(usages[0].used != nil && usages[0].used! < usages[0].capacity!, "a sparse disk must report allocated blocks, not its length")
precondition(usages[0].used! % 512 == 0 && usages[0].text.hasSuffix("used of 2 MB"))
precondition(DiskUsage(label: "Main disk", used: 1024 * 1024 * 1024 + 512 * 1024 * 1024, capacity: 128 * 1024 * 1024 * 1024).text == "1.5 GB used of 128 GB")
precondition(DiskUsage(label: "Main disk", used: nil, capacity: nil).text == "Not found")
let extraHandle = try FileHandle(forWritingTo: extra)
try extraHandle.write(contentsOf: Data(repeating: 1, count: 1048576))
try extraHandle.close()
let written = store.diskUsage(extra)
precondition(written?.capacity == 1048576 && (written?.used ?? 0) >= 1048576, "written blocks must count as used")
// Extra vCPUs remain opt-in for existing machines, and the engine's ceiling is unchanged.
let defaultCoreSetting = try JSONDecoder().decode(MachineSettings.self, from: Data("{\"cores\":99}".utf8))
let optedInCoreSetting = try JSONDecoder().decode(MachineSettings.self, from: Data("{\"cores\":99,\"allowAdditionalCores\":true}".utf8))
let expectedExtraCores = min(8, max(Host.performanceCores, Host.physicalCores))
precondition(Host.coreLimit(allowAdditionalCores: false, performance: 4, physical: 10) == 4)
precondition(Host.coreLimit(allowAdditionalCores: true, performance: 4, physical: 10) == 8)
precondition(Host.coreLimit(allowAdditionalCores: true, performance: 4, physical: 6) == 6)
precondition(Host.coreLimit(allowAdditionalCores: false, performance: 12, physical: 20) == 8)
precondition(Host.coreLimit(allowAdditionalCores: true, performance: 0, physical: 0) == 1)
precondition(Host.coreLimit(allowAdditionalCores: true, performance: 4, physical: 2) == 4)
precondition(!MachineSettings().allowAdditionalCores && !defaultCoreSetting.allowAdditionalCores)
precondition(optedInCoreSetting.allowAdditionalCores)
precondition(defaultCoreSetting.normalized().cores == Host.performanceCores, "old settings must retain the recommended core cap")
precondition(optedInCoreSetting.normalized().cores == expectedExtraCores, "explicit opt-in must allow additional physical cores up to eight")
let decodedExtraCoreSetting = try JSONDecoder().decode(MachineSettings.self, from: JSONEncoder().encode(optedInCoreSetting.normalized()))
precondition(decodedExtraCoreSetting.normalized().cores == expectedExtraCores, "opt-in must survive a JSON round-trip")
precondition(decodedExtraCoreSetting.allowAdditionalCores, "explicit opt-in must persist")
do {
    var extra = optedInCoreSetting.normalized()
    let coreFolder = folder.deletingLastPathComponent().appendingPathComponent("core-opt-in-check", isDirectory: true)
    try FileManager.default.createDirectory(at: coreFolder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: coreFolder) }
    try Data(repeating: 0, count: 8192).write(to: coreFolder.appendingPathComponent("disk.img"))
    try Data(repeating: 0, count: 8192).write(to: coreFolder.appendingPathComponent("vars.fd"))
    try store.saveSettings(extra, folder: coreFolder)
    let plan = try store.launchPlan(settings: extra, folder: coreFolder, headless: true)
    let coreIdx = plan.args.firstIndex(of: "-p")!
    precondition(plan.args[coreIdx + 1] == String(expectedExtraCores), "launch plan must pass selected additional vCPUs")
    let snapshot = try store.takeSnapshot(folder: coreFolder, name: "Opt-in")
    extra.allowAdditionalCores = false
    try store.saveSettings(extra, folder: coreFolder)
    precondition(store.loadSettings(folder: coreFolder).cores == Host.performanceCores, "unchecking must clamp the count")
    try store.restoreSnapshot(folder: coreFolder, snapshot: snapshot)
    let restored = store.loadSettings(folder: coreFolder)
    precondition(restored.allowAdditionalCores && restored.cores == expectedExtraCores, "snapshot must restore the opt-in and vCPU count together")
    // A pre-feature snapshot has no opt-in field and must keep the original recommendation.
    let legacy = try store.takeSnapshot(folder: coreFolder, name: "Legacy")
    let metadataURL = legacy.folder.appendingPathComponent("snapshot.json")
    var metadata = try JSONSerialization.jsonObject(with: Data(contentsOf: metadataURL)) as! [String: Any]
    metadata.removeValue(forKey: "allowAdditionalCores")
    try JSONSerialization.data(withJSONObject: metadata).write(to: metadataURL)
    try store.restoreSnapshot(folder: coreFolder, snapshot: legacy)
    precondition(!store.loadSettings(folder: coreFolder).allowAdditionalCores && store.loadSettings(folder: coreFolder).cores == Host.performanceCores, "legacy snapshot must default to the recommended core cap")
}
// Microphone: default off, old JSON without the key, round-trip, and --mic placement.
precondition(MachineSettings().microphone == false, "microphone must default off")
let oldNoMic = try JSONDecoder().decode(MachineSettings.self, from: Data("{\"sound\":true}".utf8))
precondition(oldNoMic.sound && !oldNoMic.microphone, "old JSON without microphone must decode as false")
do {
    var m = s
    m.sound = true
    m.microphone = false
    let planOff = try store.launchPlan(settings: m, folder: folder, headless: true)
    precondition(planOff.args.contains("-a") && !planOff.args.contains("--mic"), "microphone off must not pass --mic")
    m.microphone = true
    let planOn = try store.launchPlan(settings: m, folder: folder, headless: true)
    let aIdx = planOn.args.firstIndex(of: "-a")
    precondition(aIdx != nil && aIdx! + 1 < planOn.args.count && planOn.args[aIdx! + 1] == "--mic", "--mic must follow -a when sound and microphone are on")
    m.sound = false
    let planNoSound = try store.launchPlan(settings: m, folder: folder, headless: true)
    precondition(!planNoSound.args.contains("-a") && !planNoSound.args.contains("--mic"), "sound off must drop both -a and --mic")
    try store.saveSettings(m, folder: folder)
    let reloaded = store.loadSettings(folder: folder)
    precondition(reloaded.microphone == true, "microphone must round-trip")
    let rawMic = try JSONSerialization.jsonObject(with: Data(contentsOf: folder.appendingPathComponent("machine.json"))) as! [String: Any]
    precondition(rawMic["microphone"] as? Bool == true, "microphone must encode under key microphone")
    try store.saveSettings(s, folder: folder)
}
s.suspended = true
try Data("SFSNAP1\n".utf8).write(to: store.suspendURL(folder: folder))
try store.saveSettings(s, folder: folder)
var draft = s
draft.allowAdditionalCores = !s.allowAdditionalCores
draft.microphone = true
draft.cd = "replacement.iso"
draft.cd2 = "other.iso"
draft.image = "other.img"
draft.retina = false
draft.diskLight = false
draft.cd3 = nil
draft.cd4 = nil
draft.fullscreen = false
draft.fullscreenScreen = 1
draft.disk2 = nil
draft.disk3 = nil
draft.network = false
draft.portForwards = []
draft.keys = "mac"
draft.release = "opt+cmd"
try manager.updateSettings(machine: machine, settings: draft)
s.keys = draft.keys
s.release = draft.release
precondition(store.loadSettings(folder: folder) == s, "suspended hardware must stay locked")
try store.discardSuspendedState(folder: folder)
precondition(store.loadSettings(folder: folder).suspended == nil)
store.writePid(folder: folder, pid: getpid())
defer { store.removePid(folder: folder) }
do {
    try manager.updateSettings(machine: machine, settings: machine.settings)
    fatalError("running machine accepted settings")
} catch EssplodeError.message(let message) {
    precondition(message.contains("running"))
}
let fake = manager.machines.first { $0.folder.lastPathComponent == "Fake" }!
func text(_ rel: String, in folder: URL) -> String? {
    guard let data = try? Data(contentsOf: folder.appendingPathComponent(rel)) else { return nil }
    return String(decoding: data, as: UTF8.self)
}
let copy1 = try manager.duplicateMachine(fake)
precondition(copy1.folder.lastPathComponent == "Fake copy" && copy1.name == "Fake copy")
precondition(copy1.folder.deletingLastPathComponent().path == fake.folder.deletingLastPathComponent().path)
for rel in ["disk.img", "vars.fd", "setup/autounattend.xml", "nested/file.txt"] {
    precondition(text(rel, in: copy1.folder) == text(rel, in: fake.folder), rel)
}
for rel in ["suspend.sfs", "log.txt", "serial.txt", "ctl", "snapshots"] {
    precondition(!FileManager.default.fileExists(atPath: copy1.folder.appendingPathComponent(rel).path), rel)
}
let copySettings = store.loadSettings(folder: copy1.folder)
precondition(copySettings.name == "Fake copy" && copySettings.cores == 2 && copySettings.memory == 2048 && !copySettings.sound)
let raw = try JSONSerialization.jsonObject(with: Data(contentsOf: copy1.folder.appendingPathComponent("machine.json"))) as! [String: Any]
precondition(raw["name"] as? String == "Fake copy")
var withDisk = store.loadSettings(folder: fake.folder)
try Data("extra\n".utf8).write(to: fake.folder.appendingPathComponent("extra-disk.img"))
withDisk.disk2 = fake.folder.appendingPathComponent("extra-disk.img").path
withDisk.disk3 = "/elsewhere/other.img"
try store.saveSettings(withDisk, folder: fake.folder)
let copyD = try store.duplicateMachine(folder: fake.folder)
let dsettings = store.loadSettings(folder: copyD.folder)
precondition(dsettings.disk2 == copyD.folder.appendingPathComponent("extra-disk.img").path, "the copy's extra disk must be its own clone")
precondition(dsettings.disk3 == "/elsewhere/other.img", "a disk outside the folder stays shared")
try FileManager.default.removeItem(at: copyD.folder)
try FileManager.default.removeItem(at: fake.folder.appendingPathComponent("extra-disk.img"))
withDisk.disk2 = nil; withDisk.disk3 = nil
try store.saveSettings(withDisk, folder: fake.folder)
let copy2 = try manager.duplicateMachine(fake)
precondition(copy2.folder.lastPathComponent == "Fake copy 2" && copy2.name == "Fake copy 2")
let copy3 = try manager.duplicateMachine(fake)
precondition(copy3.folder.lastPathComponent == "Fake copy 3" && copy3.name == "Fake copy 3")
store.writePid(folder: fake.folder, pid: getpid())
do {
    _ = try manager.duplicateMachine(fake)
    fatalError("running machine duplicated")
} catch EssplodeError.message(let message) {
    precondition(message.contains("running"))
}
store.removePid(folder: fake.folder)
try Data("SFSNAP1\n".utf8).write(to: store.suspendURL(folder: fake.folder))
do {
    _ = try manager.duplicateMachine(fake)
    fatalError("suspended machine duplicated")
} catch EssplodeError.message(let message) {
    precondition(message.contains("suspended"))
}
let direct = try store.duplicateMachine(folder: fake.folder)
precondition(!FileManager.default.fileExists(atPath: direct.folder.appendingPathComponent("suspend.sfs").path))
precondition(store.loadSettings(folder: direct.folder).suspended == nil)
try FileManager.default.removeItem(at: direct.folder)
try FileManager.default.removeItem(at: store.suspendURL(folder: fake.folder))
precondition(!manager.isMuted(machine), "mute must start off")
let ctlURL = folder.appendingPathComponent("ctl")
try store.ensureFIFO(ctlURL)
let ctlFD = open(ctlURL.path, O_RDWR | O_NONBLOCK)
precondition(ctlFD >= 0, "ctl FIFO must open")
defer { close(ctlFD) }
let settingsBeforeMute = try Data(contentsOf: folder.appendingPathComponent("machine.json"))
let readCtl: () -> String = {
    for _ in 0..<100 {
        var buf = [UInt8](repeating: 0, count: 1024)
        let capacity = buf.count
        let n = buf.withUnsafeMutableBytes { read(ctlFD, $0.baseAddress, capacity) }
        if n > 0 { return String(decoding: buf[..<n], as: UTF8.self) }
        Thread.sleep(forTimeInterval: 0.01)
    }
    return ""
}
try manager.setMuted(machine: machine, muted: true)
precondition(manager.isMuted(machine), "mute on must set the in-memory state")
precondition(readCtl() == "mute on\n", "mute on must reach the control FIFO")
try manager.setMuted(machine: machine, muted: false)
precondition(!manager.isMuted(machine), "mute off must clear the in-memory state")
precondition(readCtl() == "mute off\n", "mute off must reach the control FIFO")
let settingsAfterMute = try Data(contentsOf: folder.appendingPathComponent("machine.json"))
precondition(settingsAfterMute == settingsBeforeMute, "mute must not write machine.json")
precondition(!manager.isNetworkDisconnected(machine), "network must start connected")
try manager.setNetwork(machine: machine, connected: false)
precondition(manager.isNetworkDisconnected(machine), "net off must set the in-memory state")
precondition(readCtl() == "net off\n", "net off must reach the control FIFO")
try manager.setNetwork(machine: machine, connected: true)
precondition(!manager.isNetworkDisconnected(machine), "net on must clear the in-memory state")
precondition(readCtl() == "net on\n", "net on must reach the control FIFO")
let settingsAfterNet = try Data(contentsOf: folder.appendingPathComponent("machine.json"))
precondition(settingsAfterNet == settingsBeforeMute, "network toggle must not write machine.json")
let freshVars = folder.appendingPathComponent("fresh-vars.fd")
try Paths.makeVars(at: freshVars)
precondition((store.fileSize(freshVars) ?? 0) > 0, "makeVars must create a fresh vars file")
let freshVarsData = try Data(contentsOf: freshVars)
try Paths.makeVars(at: freshVars)
precondition((try? Data(contentsOf: freshVars)) == freshVarsData, "makeVars must not overwrite a non-empty vars file")
let emptyVars = folder.appendingPathComponent("empty-vars.fd")
try Data().write(to: emptyVars)
try Paths.makeVars(at: emptyVars)
precondition((store.fileSize(emptyVars) ?? 0) > 0, "makeVars must fill an empty vars file")
let dirVars = folder.appendingPathComponent("dir-vars.fd")
try FileManager.default.createDirectory(at: dirVars, withIntermediateDirectories: false)
try Data("keep".utf8).write(to: dirVars.appendingPathComponent("keep.txt"))
do {
    try Paths.makeVars(at: dirVars)
    fatalError("makeVars must refuse a non-regular dest")
} catch EssplodeError.message(let message) {
    precondition(message.contains("not a regular file"), "makeVars must report a non-regular dest: \(message)")
}
var dirIsDir: ObjCBool = false
precondition(FileManager.default.fileExists(atPath: dirVars.path, isDirectory: &dirIsDir) && dirIsDir.boolValue, "makeVars must leave a directory alone")
precondition((try? Data(contentsOf: dirVars.appendingPathComponent("keep.txt"))) == Data("keep".utf8), "makeVars must leave a directory's contents alone")
do { // freshVars is a regular file, so stat() of a path under it fails (ENOTDIR): refuse, change nothing
    try Paths.makeVars(at: freshVars.appendingPathComponent("vars.fd"))
    fatalError("makeVars must refuse when stat fails")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Cannot read"), "makeVars must report a stat failure: \(message)")
}
precondition((try? Data(contentsOf: freshVars)) == freshVarsData, "a stat failure must leave the existing file alone")
// New Linux / Ubuntu creation, ISO detection, sanitization, and ShaCrypt checks.
precondition(ShaCrypt.selfTest(), "ShaCrypt self-test vectors must pass")
precondition(MachineStore.sanitizedLinuxUser(from: "Alice") == "alice")
precondition(MachineStore.sanitizedLinuxUser(from: "123_Bob.Smith") == "_bobsmith")
precondition(MachineStore.sanitizedLinuxUser(from: "12345") == "user")
precondition(MachineStore.sanitizedLinuxUser(from: "root") == "user")
precondition(MachineStore.sanitizedLinuxUser(from: String(repeating: "x", count: 50)).count == 32)
precondition(MachineStore.sanitizedHostname(from: "My Ubuntu 26.04!") == "my-ubuntu-26-04")
precondition(MachineStore.sanitizedHostname(from: "---") == "essplode")
precondition(MachineStore.sanitizedHostname(from: String(repeating: "a", count: 62) + " b") == String(repeating: "a", count: 62))
precondition(MachineStore.yamlQuoted("Jane O'Brien \"Dev\"\n") == "\"Jane O'Brien \\\"Dev\\\"\\n\"")
precondition(MachineStore.ksQuoted("A \"B\" \\ : $HOME `id`\n\t!") == "\"A \\\"B\\\" \\\\  $HOME `id`!\"")
precondition(MachineStore.sanitizedTimeZone("America/Phoenix") == "America/Phoenix")
precondition(MachineStore.sanitizedTimeZone("Bad TZ;rm -rf /") == "UTC")
precondition(MachineStore.sanitizedTimeZone("-utc") == "UTC")
precondition(MachineStore.sanitizedTimeZone("/etc/localtime") == "UTC")
precondition(MachineStore.sanitizedTimeZone("../etc") == "UTC")
precondition(MachineStore.sanitizedTimeZone("") == "UTC")
func makeFakeISO(at url: URL, volumeID: String, preparer: String = "") throws {
    var data = Data(repeating: 0, count: 65536)
    data[32768] = 1
    let magic = Array("CD001".utf8)
    for (i, b) in magic.enumerated() { data[32769 + i] = b }
    let volBytes = Array(volumeID.utf8.prefix(32))
    for i in 0..<32 { data[32768 + 40 + i] = i < volBytes.count ? volBytes[i] : 0x20 }
    let prepBytes = Array(preparer.utf8.prefix(128))
    for i in 0..<128 { data[32768 + 446 + i] = i < prepBytes.count ? prepBytes[i] : 0x20 }
    try data.write(to: url)
}
let testSupport = URL(fileURLWithPath: ProcessInfo.processInfo.environment["CUM_PUTE_SUPPORT"]!, isDirectory: true)
let ubuntuISO = testSupport.appendingPathComponent("ubuntu-test.iso")
let winISO = testSupport.appendingPathComponent("win-test.iso")
let fedoraISO = testSupport.appendingPathComponent("fedora-test.iso")
let fedoraServerISO = testSupport.appendingPathComponent("fedora-server-test.iso")
let builtOnFedoraISO = testSupport.appendingPathComponent("built-on-fedora.iso")
let plainISO = testSupport.appendingPathComponent("plain-test.iso")
let haikuISO = testSupport.appendingPathComponent("haiku-test.iso")
let builtOnHaikuISO = testSupport.appendingPathComponent("built-on-haiku.iso")
try makeFakeISO(at: ubuntuISO, volumeID: "Ubuntu 26.04.1 LTS amd64")
try makeFakeISO(at: winISO, volumeID: "CCCOMA_X64FRE_EN-US_DV9")
try makeFakeISO(at: fedoraISO, volumeID: "Fedora-WS-Live-41")
try makeFakeISO(at: fedoraServerISO, volumeID: "Fedora-S-dvd-x86_64-45")
try makeFakeISO(at: builtOnFedoraISO, volumeID: "MY_CUSTOM_DISC", preparer: "Built on Fedora 45")
try makeFakeISO(at: plainISO, volumeID: "CUSTOM_DISC")
try makeFakeISO(at: haikuISO, volumeID: "haiku-r1~beta6-x86_64")
let bareHaikuISO = testSupport.appendingPathComponent("haiku-bare.iso") // without the EFI partition a real disc has
try FileManager.default.copyItem(at: haikuISO, to: bareHaikuISO)
var haikuDisc = try Data(contentsOf: haikuISO), esp = Data((0..<64 * 512).map { UInt8($0 % 251) }) // any bytes with a boot signature
esp[510] = 0x55; esp[511] = 0xaa
let espStart = (haikuDisc.count + 511) / 512
haikuDisc.append(Data(count: espStart * 512 - haikuDisc.count)); haikuDisc.append(esp)
haikuDisc[446 + 16 + 4] = 0xef // the second MBR entry
for i in 0..<4 { haikuDisc[446 + 16 + 8 + i] = UInt8(espStart >> (8 * i) & 255); haikuDisc[446 + 16 + 12 + i] = UInt8(64 >> (8 * i) & 255) }
haikuDisc[510] = 0x55; haikuDisc[511] = 0xaa
try haikuDisc.write(to: haikuISO)
try makeFakeISO(at: builtOnHaikuISO, volumeID: "MY_CUSTOM_DISC", preparer: "Built on Haiku")
precondition(MachineStore.detectISO(ubuntuISO).family == "ubuntu")
precondition(MachineStore.detectISO(ubuntuISO).label == "Ubuntu 26.04.1 LTS amd64")
precondition(MachineStore.detectISO(winISO).family == "windows")
precondition(MachineStore.detectISO(fedoraISO).family == "fedora")
precondition(MachineStore.detectISO(fedoraServerISO).family == "fedora-other")
precondition(MachineStore.detectISO(builtOnFedoraISO).family == "unknown")
precondition(MachineStore.detectISO(haikuISO).family == "haiku")
precondition(MachineStore.detectISO(haikuISO).label == "haiku-r1~beta6-x86_64")
precondition(MachineStore.detectISO(builtOnHaikuISO).family == "unknown")
precondition(MachineStore.detectISO(plainISO).family == "unknown")
precondition(MachineStore.detectISO(testSupport.appendingPathComponent("missing.iso")).family == "unknown")
for (label, family) in [("LRMCXFRE_EN_DVD", "windowsvista"), ("LRMCFRE_EN_DVD", "windowsvista-32"), ("WINDOWSVISTAU", "windowsvista"),
                        ("GRMCULXFRER_EN_DVD", "windows7"),
                        ("CRMPXVOL_EN", "windowsxp"), ("CRMPXFPP_EN", "windowsxp"), ("GRTMPVOL_EN", "windowsxp-32"), ("WXPVOL_EN", "windowsxp-32"),
                        ("CCCOMA_X64FRE_EN-US_DV9", "windows")] {
    let iso = testSupport.appendingPathComponent("label.iso")
    try makeFakeISO(at: iso, volumeID: label)
    precondition(MachineStore.detectISO(iso).family == family, "\(label) must be \(family)")
    try FileManager.default.removeItem(at: iso)
}
// A Windows disc with an answer file of its own: the machine gets a copy where it is blank, and the disc stays as it was.
do {
    let fm = FileManager.default
    let folder = testSupport.appendingPathComponent("answer", isDirectory: true), files = folder.appendingPathComponent("files", isDirectory: true)
    try fm.createDirectory(at: files, withIntermediateDirectories: true)
    let text = "<?xml version=\"1.0\"?><unattend>" + String(repeating: "secret", count: 100) + "</unattend>"
    try "other".write(to: files.appendingPathComponent("other.txt"), atomically: true, encoding: .utf8)
    func disc(_ name: String) throws -> URL {
        let iso = folder.appendingPathComponent(name), p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/hdiutil")
        p.arguments = ["makehybrid", "-quiet", "-iso", "-joliet", "-o", iso.path, files.path]
        try p.run(); p.waitUntilExit()
        precondition(p.terminationStatus == 0, "hdiutil makehybrid")
        return iso
    }
    let plain = try disc("plain.iso")
    let kept = try MachineStore.withoutAnswerFile(plain, folder: folder)
    precondition(MachineStore.answerFile(inISO: plain) == nil && kept == plain, "a disc without an answer file is used as it is")
    precondition(MachineStore.answerFile(inISO: haikuISO) == nil, "a disc without a file table")
    try text.write(to: files.appendingPathComponent("Autounattend.xml"), atomically: true, encoding: .utf8)
    let iso = try disc("own.iso"), before = try Data(contentsOf: iso)
    let found = MachineStore.answerFile(inISO: iso)
    precondition(found?.length == text.utf8.count, "the disc's answer file is found")
    let at = Int(found!.offset)..<Int(found!.offset) + found!.length
    precondition(before[at] == Data(text.utf8), "where it is")
    let copy = try MachineStore.withoutAnswerFile(iso, folder: folder), after = try Data(contentsOf: copy)
    precondition(copy.lastPathComponent == "installer.iso" && after.count == before.count)
    precondition(after[..<at.lowerBound] == before[..<at.lowerBound] && after[at.upperBound...] == before[at.upperBound...], "only the answer file changes")
    precondition(after[at].starts(with: Data("<?xml version=\"1.0\"?><unattend xmlns=".utf8)) && after.range(of: Data("secret".utf8)) == nil)
    let link = folder.appendingPathComponent("link.iso")
    try fm.createSymbolicLink(at: link, withDestinationURL: iso)
    try fm.removeItem(at: copy)
    let copy2 = try MachineStore.withoutAnswerFile(link, folder: folder), after2 = try Data(contentsOf: copy2)
    precondition(after2 == after, "a link to a disc works like the disc")
    let again = try Data(contentsOf: iso)
    precondition(again == before, "the disc itself is not touched, through a link either")
    try before[..<(at.lowerBound + 8)].write(to: link.deletingLastPathComponent().appendingPathComponent("cut.iso"))
    precondition(MachineStore.answerFile(inISO: folder.appendingPathComponent("cut.iso")) == nil, "a disc that ends early")
    try fm.removeItem(at: folder)
}
do {
    _ = try store.createMachine(name: "MismatchFS", os: "Fedora", isoPath: fedoraServerISO.path, diskSize: "64g")
    fatalError("Fedora Server ISO must be rejected for Fedora Workstation Live")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Workstation Live"), message)
}
do {
    _ = try store.createMachine(name: "MismatchFW", os: "Fedora", isoPath: winISO.path, diskSize: "64g")
    fatalError("Windows ISO must be rejected for Fedora")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Windows"), message)
}
do {
    _ = try store.createMachine(name: "MismatchFU", os: "Fedora", isoPath: ubuntuISO.path, diskSize: "64g")
    fatalError("Ubuntu ISO must be rejected for Fedora")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Ubuntu"), message)
}
do {
    _ = try store.createMachine(name: "MismatchUF", os: "Ubuntu", isoPath: fedoraISO.path, diskSize: "64g")
    fatalError("Fedora ISO must be rejected for Ubuntu")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Fedora"), message)
}
do {
    _ = try store.createMachine(name: "MismatchWF", os: "Windows 11", isoPath: fedoraISO.path, diskSize: "64g")
    fatalError("Fedora ISO must be rejected for Windows")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Fedora"), message)
}
let fPass = "f3d0ra-s3cr3t!"
let fMachine = try store.createMachine(name: "My Fedora 45!", os: "Fedora", isoPath: fedoraISO.path, diskSize: "48g", password: fPass, user: "Alice")
precondition(fMachine.os == "Fedora")
precondition(fMachine.settings.cd == fedoraISO.path)
let oemdrvPath = fMachine.folder.appendingPathComponent("oemdrv.iso").path
precondition(fMachine.settings.cd2 == oemdrvPath)
precondition(fMachine.settings.installing == true)
precondition(fMachine.settings.hz == Host.screenHz)
let fPlan = try store.launchPlan(settings: fMachine.settings, folder: fMachine.folder, headless: true)
precondition(fPlan.env["VGPU"] == "0", "the Fedora installer must launch without the virtio-gpu display")
var fInstalled = fMachine.settings
fInstalled.installing = nil
let fInstalledPlan = try store.launchPlan(settings: fInstalled, folder: fMachine.folder, headless: true)
precondition(fInstalledPlan.env["VGPU"] == "1", "installed Fedora must launch with VGPU=1")
precondition(fPlan.env["CD2"] == oemdrvPath, "oemdrv.iso must be on CD2")
if let cIdx = fPlan.args.firstIndex(of: "-c") {
    precondition(fPlan.args[cIdx + 1] == fedoraISO.path, "Fedora installer ISO must be primary -c")
} else {
    fatalError("missing -c for Fedora installer")
}
precondition(MachineStore.detectISO(URL(fileURLWithPath: oemdrvPath)).label == "OEMDRV", "oemdrv.iso volume label must be OEMDRV")
let fStage = fMachine.folder.appendingPathComponent("setup-linux")
let ks = try String(contentsOf: fStage.appendingPathComponent("ks.cfg"), encoding: .utf8)
for placeholder in ["@USER@", "@REALNAME@", "@HOST@", "@TZ@", "@PASSWORD_HASH@"] {
    precondition(!ks.contains(placeholder), "unreplaced Fedora ks placeholder \(placeholder)")
}
precondition(!ks.contains(fPass), "plaintext password must never appear in ks.cfg")
precondition(ks.contains("--hostname=my-fedora-45"), "Fedora hostname must come from machine name")
precondition(ks.contains("user --name=alice --groups=wheel --iscrypted --password='$6$"), "Fedora user line must use $6$ hash")
precondition(ks.contains("--gecos=\"alice\""), "Fedora chosen user name must be quoted gecos")
precondition(ks.contains("AutomaticLogin=alice"), "Fedora GDM autologin must match user")
precondition(ks.contains("echo 'alice ALL=(ALL) NOPASSWD:ALL' > /etc/sudoers.d/alice"), "Fedora sudoers must match user")
let fSavedJSON = try String(contentsOf: fMachine.folder.appendingPathComponent("machine.json"), encoding: .utf8)
precondition(!fSavedJSON.contains(fPass), "plaintext password must never appear in Fedora machine.json")
if let line = ks.split(separator: "\n").first(where: { $0.contains("--password='") }) {
    let parts = line.split(separator: "'")
    precondition(parts.count >= 2 && parts[1].hasPrefix("$6$"), "Fedora password hash must be $6$")
    let hashStr = String(parts[1])
    let fields = hashStr.split(separator: "$", omittingEmptySubsequences: false)
    precondition(fields.count == 4 && ShaCrypt.sha512Crypt(password: fPass, salt: String(fields[2])) == hashStr, "ks.cfg hash must verify")
} else {
    fatalError("missing password line in ks.cfg")
}
for tool in ["install.sh", "sfagent.c", "sfagent.service", "sfresize", "sfresize-gnome", "README.md"] {
    precondition(FileManager.default.fileExists(atPath: fStage.appendingPathComponent("tools/\(tool)").path), "missing Fedora tool \(tool)")
}
let fNoPass = try store.createMachine(name: "Fedora NoPass", os: "Fedora 45", isoPath: fedoraISO.path, diskSize: "48g")
let ksNoPass = try String(contentsOf: fNoPass.folder.appendingPathComponent("setup-linux/ks.cfg"), encoding: .utf8)
precondition(ksNoPass.contains("--password='$6$"), "no-password Fedora machine must still write a $6$ hash")
try FileManager.default.removeItem(at: fMachine.folder)
try FileManager.default.removeItem(at: fNoPass.folder)
do {
    _ = try store.createMachine(name: "MismatchU", os: "Ubuntu", isoPath: winISO.path, diskSize: "64g")
    fatalError("Windows ISO must be rejected for Ubuntu")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Windows"), message)
}
do {
    _ = try store.createMachine(name: "MismatchW", os: "Windows 11", isoPath: ubuntuISO.path, diskSize: "64g")
    fatalError("Ubuntu ISO must be rejected for Windows")
} catch EssplodeError.message(let message) {
    precondition(message.contains("Ubuntu"), message)
}
let testPass = "s3cr3t-pass!"
let uMachine = try store.createMachine(name: "My Ubuntu!", os: "Ubuntu", isoPath: ubuntuISO.path, diskSize: "64g", password: testPass)
precondition(uMachine.os == "Ubuntu")
precondition(uMachine.settings.cd == ubuntuISO.path)
let cidataPath = uMachine.folder.appendingPathComponent("cidata.iso").path
precondition(uMachine.settings.cd2 == cidataPath)
precondition(uMachine.settings.installing == true)
precondition(uMachine.settings.hz == Host.screenHz)
let uPlan = try store.launchPlan(settings: uMachine.settings, folder: uMachine.folder, headless: true)
precondition(uPlan.env["VGPU"] == "0", "the Ubuntu installer must launch without the virtio-gpu display")
var installed = uMachine.settings
installed.installing = nil
let installedPlan = try store.launchPlan(settings: installed, folder: uMachine.folder, headless: true)
precondition(installedPlan.env["VGPU"] == "1", "installed Ubuntu must launch with VGPU=1")
precondition(uPlan.env["CD2"] == cidataPath, "cidata.iso must be on CD2")
if let cIdx = uPlan.args.firstIndex(of: "-c") {
    precondition(uPlan.args[cIdx + 1] == ubuntuISO.path, "Ubuntu installer ISO must be primary -c")
} else {
    fatalError("missing -c for Ubuntu installer")
}
precondition(MachineStore.detectISO(URL(fileURLWithPath: cidataPath)).label == "CIDATA", "cidata.iso volume label must be CIDATA")
let stage = uMachine.folder.appendingPathComponent("setup-linux")
let ud = try String(contentsOf: stage.appendingPathComponent("user-data"), encoding: .utf8)
let md = try String(contentsOf: stage.appendingPathComponent("meta-data"), encoding: .utf8)
for placeholder in ["@USER@", "@REALNAME@", "@HOST@", "@TZ@", "@PASSWORD_HASH@"] {
    precondition(!ud.contains(placeholder), "unreplaced placeholder \(placeholder)")
}
precondition(!ud.contains(testPass), "plaintext password must never appear in user-data")
precondition(ud.contains("hostname: \"my-ubuntu\""), "hostname must come from machine name")
precondition(md.contains("local-hostname: \"my-ubuntu\""), "meta-data hostname must match")
let savedJSON = try String(contentsOf: uMachine.folder.appendingPathComponent("machine.json"), encoding: .utf8)
precondition(!savedJSON.contains(testPass), "plaintext password must never appear in machine.json")
if let line = ud.split(separator: "\n").first(where: { $0.contains("password: '") }) {
    let parts = line.split(separator: "'")
    precondition(parts.count >= 2 && parts[1].hasPrefix("$6$"), "password hash must be $6$")
    let hashStr = String(parts[1])
    let fields = hashStr.split(separator: "$", omittingEmptySubsequences: false)
    precondition(fields.count == 4 && ShaCrypt.sha512Crypt(password: testPass, salt: String(fields[2])) == hashStr, "user-data hash must verify")
} else {
    fatalError("missing password line in user-data")
}
for tool in ["install.sh", "sfagent.c", "sfagent.service", "sfresize", "sfresize-gnome", "README.md"] {
    precondition(FileManager.default.fileExists(atPath: stage.appendingPathComponent("tools/\(tool)").path), "missing tool \(tool)")
}
let uNamed = try store.createMachine(name: "Named Ubuntu", os: "Ubuntu", isoPath: ubuntuISO.path, diskSize: "64g", user: "Bob Smith")
let udNamed = try String(contentsOf: uNamed.folder.appendingPathComponent("setup-linux/user-data"), encoding: .utf8)
precondition(udNamed.contains("username: \"bobsmith\""), "a chosen user name must be used, cleaned to a Linux name")
precondition(udNamed.contains("realname: \"bobsmith\""), "a chosen user name is also the display name")
precondition(udNamed.contains("sudoers.d/bobsmith"), "every @USER@ must be the chosen name")
try FileManager.default.removeItem(at: uNamed.folder)
let uNoPass = try store.createMachine(name: "Ubuntu NoPass", os: "Ubuntu 26.04", isoPath: ubuntuISO.path, diskSize: "64g")
let udNoPass = try String(contentsOf: uNoPass.folder.appendingPathComponent("setup-linux/user-data"), encoding: .utf8)
precondition(udNoPass.contains("password: '$6$"), "no-password Ubuntu machine must still write a $6$ hash")
try FileManager.default.removeItem(at: uMachine.folder)
try FileManager.default.removeItem(at: uNoPass.folder)
// Haiku ISO mismatch guards, creation, and launchPlan checks.
for (badOS, badISO, want) in [
    ("Haiku", winISO, "Windows"),
    ("Haiku", ubuntuISO, "Ubuntu"),
    ("Haiku", fedoraISO, "Fedora"),
    ("Haiku", fedoraServerISO, "Fedora"),
    ("Windows 11", haikuISO, "Haiku"),
    ("Ubuntu", haikuISO, "Haiku"),
    ("Fedora", haikuISO, "Haiku"),
] {
    do {
        _ = try store.createMachine(name: "MismatchH-\(badOS)-\(want)", os: badOS, isoPath: badISO.path, diskSize: "16g")
        fatalError("\(badOS) with \(badISO.lastPathComponent) must be rejected")
    } catch EssplodeError.message(let message) {
        precondition(message.contains(want), message)
    }
}
let hMachine = try store.createMachine(name: "Haiku R1B6", os: "Haiku", isoPath: haikuISO.path, diskSize: "16g")
precondition(hMachine.os == "Haiku")
precondition(hMachine.settings.usb == true, "Haiku must be created with USB on for the virtual tablet")
precondition(hMachine.settings.cd == haikuISO.path, "Haiku must keep the installer CD attached")
precondition(hMachine.settings.cd2 == nil, "Haiku has no unattended setup CD2")
precondition(hMachine.settings.diskSize == "16g")
precondition(hMachine.settings.installing == nil && hMachine.settings.settingUp == true, "Haiku installer is interactive")
precondition(store.fileSize(hMachine.folder.appendingPathComponent("disk.img")) == 16 * 1024 * 1024 * 1024)
let hPlan = try store.launchPlan(settings: hMachine.settings, folder: hMachine.folder, headless: true)
precondition(hPlan.env["XHCI"] == "1", "Haiku must launch with XHCI=1")
precondition(hPlan.env["VGPU"] == "1", "Haiku must launch with VGPU=1")
// A suspended machine resumes on the display recorded in its suspend file.
func suspendFile(_ tags: [String]) -> Data {
    var d = Data("SFSNAP1\n".utf8)
    for t in tags { d += Data(t.utf8) + [0, 100, 0, 0, 0, 0, 0, 0, 0] + Data(count: 100) }
    return d
}
var hSuspended = hMachine.settings
hSuspended.suspended = true
for (tags, want) in [(["machine", "pc.pit", "q35"], "0"), (["machine", "q35", "vgpu", "vgpu.res"], "1")] {
    try suspendFile(tags).write(to: store.suspendURL(folder: hMachine.folder))
    let plan = try store.launchPlan(settings: hSuspended, folder: hMachine.folder, headless: true)
    precondition(plan.env["VGPU"] == want, "a machine suspended with \(tags) must resume with VGPU=\(want)")
}
precondition(MachineStore.suspendFile(haikuISO, has: "vgpu") == nil, "a file that is not a suspend file says nothing")
try store.discardSuspendedState(folder: hMachine.folder)
precondition(hPlan.env["SF_GOP_FIT"] == "1", "Haiku must launch with SF_GOP_FIT=1")
if let cIdx = hPlan.args.firstIndex(of: "-c") {
    precondition(hPlan.args[cIdx + 1] == haikuISO.path, "Haiku installer ISO must be primary -c")
} else {
    fatalError("missing -c for Haiku installer")
}
try FileManager.default.removeItem(at: hMachine.folder)

// Haiku: the new disk has an EFI partition from the disc and an empty BFS volume, so the Installer's result can start.
do {
    func le(_ d: Data, _ at: Int, _ n: Int) -> UInt64 { (0..<n).reduce(0) { $0 | UInt64(d[d.startIndex + at + $1]) << (8 * UInt64($1)) } }
    func crc(_ d: Data) -> UInt32 {
        ~d.reduce(UInt32.max) { c, b in (0..<8).reduce(c ^ UInt32(b)) { x, _ in x & 1 != 0 ? x >> 1 ^ 0xedb8_8320 : x >> 1 } }
    }
    func refusedHaiku(_ size: String, _ text: String, _ iso: URL) {
        do {
            _ = try store.createMachine(name: "Haiku refused", os: "Haiku", isoPath: iso.path, diskSize: size)
            fatalError("Haiku must be refused: \(text)")
        } catch EssplodeError.message(let message) {
            precondition(message.contains(text), message)
        } catch { fatalError("\(error)") }
        precondition(!FileManager.default.fileExists(atPath: Paths.machinesDir.appendingPathComponent("Haiku refused").path), "nothing is left of a refused machine")
    }
    refusedHaiku("16g", "no EFI partition", bareHaikuISO)
    refusedHaiku("2g", "4 GB", haikuISO)
    let m = try store.createMachine(name: "Haiku disk", os: "Haiku", isoPath: haikuISO.path, diskSize: "5300m")
    let f = try FileHandle(forReadingFrom: m.folder.appendingPathComponent("disk.img"))
    func read(_ at: UInt64, _ n: Int) throws -> Data { try f.seek(toOffset: at); return try f.read(upToCount: n)! }
    let sectors = try f.seekToEnd() / 512
    precondition(sectors == 5300 * 2048)
    for (me, other) in [(1, sectors - 1), (sectors - 1, 1)] as [(UInt64, UInt64)] {
        var h = try read(me * 512, 92)
        let sum = UInt32(le(h, 16, 4)), table = try read(le(h, 72, 8) * 512, 128 * 128)
        h.replaceSubrange(16..<20, with: Data(count: 4))
        precondition(h.starts(with: Data("EFI PART".utf8)) && crc(h) == sum && UInt32(le(h, 88, 4)) == crc(table), "GPT checksums")
        precondition(le(h, 24, 8) == me && le(h, 32, 8) == other && le(h, 48, 8) == sectors - 34)
        let copied = try read(le(table, 32, 8) * 512, esp.count)
        precondition(copied == esp, "the disc's EFI partition is copied")
        let first = le(table, 128 + 32, 8), last = le(table, 128 + 40, 8)
        precondition(le(table, 40, 8) < first && last <= le(h, 48, 8) && first % 2048 == 0)
        let sb = try read(first * 512 + 512, 512), blocks = (last - first + 1) / 4
        precondition(sb.starts(with: Data("Haiku".utf8)) && le(sb, 32, 8) == 0x4249_4745_4246_5331 && le(sb, 48, 8) == blocks)
        // Every block that the volume says is used is in its bitmap, and nothing else is.
        let map = try read(first * 512 + 2048, Int(le(sb, 88 + 4, 2) - 1) * 2048)
        precondition(UInt64(map.count) * 8 >= blocks && map.reduce(0) { $0 + UInt64($1.nonzeroBitCount) } == le(sb, 56, 8), "used blocks")
        for at in [116, 124] { // the root directory and the indices
            let block = le(sb, at, 4) << 16 + le(sb, at + 4, 2), inode = try read(first * 512 + block * 2048, 2048)
            precondition(le(inode, 0, 4) == 0x3bbe_0ad9 && inode[4..<12] == sb[at..<at + 8], "an inode knows its own place")
        }
    }
    try f.close()
    try FileManager.default.removeItem(at: m.folder)
}

// Windows XP x64: SeaBIOS in place of UEFI, and nothing its IDE controller or a legacy BIOS cannot do.
let xpISO = testSupport.appendingPathComponent("xp.iso"), xp32ISO = testSupport.appendingPathComponent("xp32.iso")
try makeFakeISO(at: xpISO, volumeID: "CRMPXVOL_EN")
try makeFakeISO(at: xp32ISO, volumeID: "GRTMPVOL_EN")
func refused(_ os: String, _ iso: URL, _ want: String) {
    do {
        _ = try store.createMachine(name: "XP refused", os: os, isoPath: iso.path, diskSize: "32g")
        fatalError("\(os) must refuse \(iso.lastPathComponent)")
    } catch EssplodeError.message(let message) {
        precondition(message.contains(want), message)
    } catch { fatalError("\(error)") }
}
refused("Windows XP x64", xpISO, "no SeaBIOS") // not built yet
let sea = Paths.repoPath.appendingPathComponent("build/seabios", isDirectory: true)
try FileManager.default.createDirectory(at: sea, withIntermediateDirectories: true)
for name in ["seabios.bin", "vgabios.bin"] { try Data([0]).write(to: sea.appendingPathComponent(name)) }
refused("Windows XP x64", xp32ISO, "32-bit Windows XP")
refused("Windows XP x64", ubuntuISO, "does not look like")
refused("Windows 11", xp32ISO, "32-bit Windows XP")
refused("Windows 11", xpISO, "Windows XP disc")
let xpMachine = try store.createMachine(name: "XP", os: "Windows XP x64", isoPath: xpISO.path, diskSize: "32g")
precondition(!xpMachine.canSuspend && hMachine.canSuspend)
precondition(xpMachine.settings.cd == xpISO.path && xpMachine.settings.installing == nil && xpMachine.settings.settingUp == true)
precondition(!FileManager.default.fileExists(atPath: xpMachine.folder.appendingPathComponent("vars.fd").path), "a legacy BIOS keeps no variables")
var xpSettings = xpMachine.settings
xpSettings.sound = true
xpSettings.microphone = true
xpSettings.usb = true
xpSettings.disk2 = "/x.img"
xpSettings.cd2 = "/x.iso"
let xpPlan = try store.launchPlan(settings: xpSettings, folder: xpMachine.folder, headless: true)
func xpArg(_ flag: String) -> String? { xpPlan.args.firstIndex(of: flag).map { xpPlan.args[$0 + 1] } }
precondition(xpPlan.args.contains("-a") && !xpPlan.args.contains("--mic"), "Windows XP must not pass --mic")
precondition(xpArg("-b") == sea.appendingPathComponent("vgabios.bin").path && xpArg("-f") == sea.appendingPathComponent("seabios.bin").path)
precondition(!xpPlan.args.contains("-v") && xpArg("-c") == xpISO.path)
precondition(xpPlan.env["XHCI"] == "0" && xpPlan.env["VGPU"] == "0" && xpPlan.env["SF_SUSPEND"] == "")
precondition(xpPlan.env["DISK2"] == nil && xpPlan.env["CD2"] == nil)
precondition(hPlan.env["SF_SUSPEND"] != "" && hPlan.args.contains("-v") && !hPlan.args.contains("-b"), "other systems start as before")
try FileManager.default.removeItem(at: xpMachine.folder)

// Windows 10 and 11: the editions are read from the disc, and setup is told the number and key of the chosen one.
func windowsDisc(_ name: String, _ ids: [String], file: String = "install.wim") throws -> URL {
    let files = testSupport.appendingPathComponent("wim-\(name)"), iso = testSupport.appendingPathComponent("wim-\(name).iso")
    try FileManager.default.createDirectory(at: files.appendingPathComponent("Sources"), withIntermediateDirectories: true)
    let xml = "<WIM>" + ids.enumerated().map { "<IMAGE INDEX=\"\($0.offset + 1)\"><WINDOWS><EDITIONID>\($0.element)</EDITIONID></WINDOWS></IMAGE>" }.joined() + "</WIM>"
    let list = Data([0xff, 0xfe]) + xml.data(using: .utf16LittleEndian)!
    var wim = Data("MSWIM\0\0\0".utf8) + Data(count: 5000 - 8)
    for i in 0..<7 { wim[72 + i] = UInt8(list.count >> (8 * i) & 255) }
    for i in 0..<8 { wim[80 + i] = UInt8(5000 >> (8 * i) & 255) }
    try (wim + list).write(to: files.appendingPathComponent("Sources/\(file)"))
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/bin/hdiutil")
    p.arguments = ["makehybrid", "-quiet", "-iso", "-udf", "-default-volume-name", "CCCOMA_X64FRE_EN-US_DV9", "-o", iso.path, files.path]
    try p.run(); p.waitUntilExit()
    precondition(p.terminationStatus == 0, "hdiutil makehybrid -udf")
    return iso
}
let bothISO = try windowsDisc("both", ["Core", "CoreN", "Professional"]), homeISO = try windowsDisc("home", ["CoreSingleLanguage", "Core"], file: "install.esd")
let neitherISO = try windowsDisc("neither", ["EnterpriseEval"])
precondition(WindowsDisc.editions(bothISO) == [WindowsEdition(index: 1, id: "Core"), WindowsEdition(index: 2, id: "CoreN"), WindowsEdition(index: 3, id: "Professional")])
precondition(WindowsDisc.editions(homeISO).map(\.id) == ["CoreSingleLanguage", "Core"])
precondition(WindowsDisc.editions(winISO).isEmpty && WindowsDisc.editions(haikuISO).isEmpty && WindowsDisc.editions(testSupport.appendingPathComponent("missing.iso")).isEmpty)
// Vista discs: one that UEFI cannot start is refused before a machine is made.
func vistaDisc(_ name: String, platform: UInt8? = nil, fat: Int? = nil) throws -> URL {
    let iso = testSupport.appendingPathComponent("vista-\(name).iso")
    try makeFakeISO(at: iso, volumeID: "LRMSPXFRE_EN_DVD")
    var d = try Data(contentsOf: iso)
    let boot = 17 * 2048, catalog = 20 * 2048
    d.replaceSubrange(boot..<boot + 6, with: Data([0]) + Data("CD001".utf8))
    d.replaceSubrange(boot + 7..<boot + 30, with: Data("EL TORITO SPECIFICATION".utf8))
    d[boot + 71] = 20
    d[catalog] = 1; d[catalog + 32] = 0x88; d[catalog + 40] = 21 // the entry for a BIOS
    if let fat { d.replaceSubrange(21 * 2048 + fat..<21 * 2048 + fat + 3, with: Data("FAT".utf8)) }
    if let platform { d[catalog + 64] = 0x91; d[catalog + 65] = platform; d[catalog + 96] = 0x88; d[catalog + 104] = 22 }
    try d.write(to: iso)
    return iso
}
let biosVista = try vistaDisc("bios"), efiVista = try vistaDisc("efi", platform: 0xef)
let cutVista = testSupport.appendingPathComponent("vista-cut.iso")
try Data(contentsOf: efiVista).prefix(22 * 2048).write(to: cutVista) // the entry is there, what it points to is not
for (iso, starts) in [(efiVista, true), (try vistaDisc("fat16", fat: 54), true), (try vistaDisc("fat32", fat: 82), true), (biosVista, false),
                      (try vistaDisc("other", platform: 1), false), (cutVista, false), (winISO, false), (bothISO, false),
                      (testSupport.appendingPathComponent("missing.iso"), false)] {
    precondition(WindowsDisc.startsOnUEFI(iso) == starts, "\(iso.lastPathComponent) starts: \(starts)")
}
let udfFiles = testSupport.appendingPathComponent("vista-udf"), udfVista = testSupport.appendingPathComponent("vista-udf.iso")
try FileManager.default.createDirectory(at: udfFiles.appendingPathComponent("EFI/Boot"), withIntermediateDirectories: true)
try Data("test".utf8).write(to: udfFiles.appendingPathComponent("EFI/Boot/bootx64.efi"))
let hybrid = Process()
hybrid.executableURL = URL(fileURLWithPath: "/usr/bin/hdiutil")
hybrid.arguments = ["makehybrid", "-quiet", "-iso", "-udf", "-default-volume-name", "VISTA", "-o", udfVista.path, udfFiles.path]
try hybrid.run(); hybrid.waitUntilExit()
precondition(hybrid.terminationStatus == 0 && WindowsDisc.startsOnUEFI(udfVista), "a startup file in UDF is enough")
do { _ = try store.createMachine(name: "Old Vista", os: "Windows Vista", isoPath: biosVista.path, diskSize: "64g"); preconditionFailure("a Vista disc that cannot start") }
catch { precondition(error.localizedDescription.contains("no UEFI startup entry"), error.localizedDescription) }
let plainXML = "<WIM><IMAGE INDEX=\"6\"><WINDOWS><EDITIONID>Professional</EDITIONID></WINDOWS></IMAGE></WIM>"
precondition(WindowsDisc.parse(plainXML.data(using: .utf16LittleEndian)!) == [WindowsEdition(index: 6, id: "Professional")], "a list without a byte order mark")
let outside = testSupport.appendingPathComponent("outside.txt")
try Data("Professional".utf8).write(to: outside)
let reaching = "<!DOCTYPE WIM [<!ENTITY e SYSTEM \"\(outside.absoluteString)\">]>" + plainXML.replacingOccurrences(of: "Professional", with: "&e;")
precondition(!WindowsDisc.parse(reaching.data(using: .utf16LittleEndian)!).contains { $0.id == "Professional" }, "a disc cannot read other files")
do { _ = try store.createMachine(name: "Enterprise", os: "Windows 11", isoPath: neitherISO.path, diskSize: "64g", edition: "EnterpriseEval"); preconditionFailure("an edition without a setup key") } catch {}
precondition(!MachineManager.startsDisc(Data("BdsDxe: failed to load Boot0002 \"UEFI Superfast DVD-ROM SF0002 \"\r\nBdsDxe: loading Boot0003 \"UEFI Superfast DVD-ROM SF0003 \"\r\n".utf8)), "not started yet")
precondition(!MachineManager.startsDisc(Data("BdsDxe: starting Boot0005 \"Windows Boot Manager\"\r\n".utf8)), "the installed system needs no key")
precondition(MachineManager.startsDisc(Data("\u{1b}[2JBdsDxe: loading Boot0003 \"UEFI Superfast DVD-ROM SF0003 \"\r\nBdsDxe: starting Boot0003 \"UEFI Superfast DVD-ROM SF0003 \"\r\n".utf8)))
precondition(InstallGauge.part(used: 0, os: "Windows 11", took: 0, since: 0) == 0)
for os in ["Windows 11", "Windows 10", "Windows 7", "Windows Vista", "Ubuntu", "Fedora"] {
    let c = InstallGauge.course(os), all = UInt64(c.copied)
    let steps = [InstallGauge.part(used: all / 2, os: os, took: 0, since: 0), InstallGauge.part(used: all + 1, os: os, took: c.copying, since: 0),
                 InstallGauge.part(used: all + 1, os: os, took: c.copying, since: c.rest), InstallGauge.part(used: all + 1, os: os, took: c.copying, since: 90000)]
    precondition(steps[0] > 0 && steps[0] < steps[1] && steps[1] < steps[2] && steps[2] < steps[3] && steps[3] <= 0.97, "the estimate only rises: \(os) \(steps)")
}
let cutISO = testSupport.appendingPathComponent("wim-cut.iso") // a download that stopped anywhere must not crash the sheet
let wholeDisc = try Data(contentsOf: bothISO)
for cut in stride(from: 256 * 2048, to: wholeDisc.count, by: 2048) { try wholeDisc.prefix(cut).write(to: cutISO); _ = WindowsDisc.editions(cutISO); _ = WindowsDisc.startsOnUEFI(cutISO) }
struct Repeatable: RandomNumberGenerator { // the same damage on every run
    var state: UInt64 = 7
    mutating func next() -> UInt64 { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state }
}
var damaged = Repeatable()
for _ in 0..<400 {
    var d = wholeDisc
    for _ in 0..<40 { d[Int.random(in: 32768..<d.count, using: &damaged)] = UInt8.random(in: 0...255, using: &damaged) }
    try d.write(to: cutISO); _ = WindowsDisc.editions(cutISO); _ = WindowsDisc.startsOnUEFI(cutISO)
}
let wholeVista = try Data(contentsOf: efiVista)
for _ in 0..<400 {
    var d = wholeVista
    for _ in 0..<20 { d[Int.random(in: 17 * 2048..<21 * 2048, using: &damaged)] = UInt8.random(in: 0...255, using: &damaged) }
    try d.write(to: cutISO); _ = WindowsDisc.startsOnUEFI(cutISO)
}
let setupRepo = Paths.setupFiles, answers = setupRepo.appendingPathComponent("tools/win11/autounattend.xml")
try FileManager.default.createDirectory(at: answers.deletingLastPathComponent(), withIntermediateDirectories: true)
try FileManager.default.createDirectory(at: setupRepo.appendingPathComponent("drv/out/cd"), withIntermediateDirectories: true)
try Data("; test\n".utf8).write(to: setupRepo.appendingPathComponent("drv/out/cd/sfkm.inf"))
try? FileManager.default.removeItem(at: answers)
try FileManager.default.copyItem(at: URL(fileURLWithPath: ProcessInfo.processInfo.environment["CHECK_ROOT"]!).appendingPathComponent("tools/win11/autounattend.xml"), to: answers)
let proKey = "VK7JG-NPHTM-C97JM-9MPGT-3V66T", homeKey = "YTMG3-N6DKC-DKB77-7M9GH-8HVX7"
for (os, iso, edition, choice, key) in [("Windows 11", bothISO, nil as String?, "INDEX</Key><Value>3<", proKey), ("Windows 11", bothISO, "Core", "INDEX</Key><Value>1<", homeKey),
                                        ("Windows 10", bothISO, "Core", "INDEX</Key><Value>1<", homeKey), ("Windows 11", homeISO, "Professional", "INDEX</Key><Value>2<", homeKey),
                                        ("Windows 11", winISO, nil, "NAME</Key><Value>Windows 11 Pro<", proKey), ("Windows 10", winISO, nil, "NAME</Key><Value>Windows 10 Pro<", proKey)] {
    let m = try store.createMachine(name: "Edition", os: os, isoPath: iso.path, diskSize: "64g", edition: edition)
    let xml = try String(contentsOf: m.folder.appendingPathComponent("setup/autounattend.xml"), encoding: .utf8)
    precondition(xml.components(separatedBy: "/IMAGE/").count == 2 && xml.contains("<Key>/IMAGE/" + choice), "\(os) \(edition ?? "-"): the image")
    precondition(xml.contains("<Key>\(key)</Key>") && !xml.contains(key == proKey ? homeKey : proKey), "\(os) \(edition ?? "-"): the key")
    try FileManager.default.removeItem(at: m.folder)
}
do {
    _ = try store.createMachine(name: "No edition", os: "Windows 11", isoPath: neitherISO.path, diskSize: "64g")
    preconditionFailure("a disc without Home or Pro was accepted")
} catch { precondition(error.localizedDescription.contains("neither Windows Home nor Windows Pro")) }
// End-of-run handling for machines not started by this process (after Essplode quits and reopens).
do {
    let machinesRoot = fake.folder.deletingLastPathComponent()
    func makeMachine(_ name: String, os: String = "Windows 11", installing: Bool? = nil, settingUp: Bool? = nil, cd: String? = nil, cd2: String? = nil) throws -> URL {
        let dir = machinesRoot.appendingPathComponent(name, isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        try Data("disk\n".utf8).write(to: dir.appendingPathComponent("disk.img"))
        try Data("vars\n".utf8).write(to: dir.appendingPathComponent("vars.fd"))
        var ms = MachineSettings()
        ms.name = name; ms.os = os; ms.installing = installing; ms.settingUp = settingUp; ms.cd = cd; ms.cd2 = cd2
        try store.saveSettings(ms, folder: dir)
        return dir
    }
    func deadPid() throws -> Int32 {
        let p = Process(); p.executableURL = URL(fileURLWithPath: "/usr/bin/true"); try p.run(); p.waitUntilExit()
        return p.processIdentifier
    }

    // 1. Clean end: clears installing + setup discs (Windows) and settingUp (Haiku).
    let cleanWin = try makeMachine("ReopenCleanWin", os: "Windows 11", installing: true)
    let setupISO = cleanWin.appendingPathComponent("setup.iso")
    let instISO = cleanWin.appendingPathComponent("installer.iso")
    try Data("setup".utf8).write(to: setupISO)
    try Data("inst".utf8).write(to: instISO)
    var cw = store.loadSettings(folder: cleanWin); cw.cd = setupISO.path; cw.cd2 = instISO.path
    try store.saveSettings(cw, folder: cleanWin)
    try Data("\n== started 2026-12-27\nmain: 12.345 s, core 0: 100 exceptions, 5000 instructions interpreted\n".utf8)
        .write(to: cleanWin.appendingPathComponent("log.txt"))
    store.writePid(folder: cleanWin, pid: try deadPid())

    let cleanHaiku = try makeMachine("ReopenCleanHaiku", os: "Haiku", settingUp: true, cd: "/tmp/haiku.iso")
    try Data("\n== started 2026-12-27\nmain: 8.500 s, core 0: 42 exceptions, 900 instructions interpreted\n".utf8)
        .write(to: cleanHaiku.appendingPathComponent("log.txt"))
    store.writePid(folder: cleanHaiku, pid: try deadPid())

    // Unexpected halt (rc=3) prints halted at rip after stats: must NOT clear settingUp.
    let haltedDir = try makeMachine("ReopenHalted", os: "Haiku", settingUp: true)
    try Data("\n== started 2026-12-27\nmain: 1.000 s, core 0: 1 exceptions, 2 instructions interpreted\nmain: halted at rip 1234\n".utf8)
        .write(to: haltedDir.appendingPathComponent("log.txt"))
    store.writePid(folder: haltedDir, pid: try deadPid())

    manager.reload()
    let cwAfter = store.loadSettings(folder: cleanWin)
    precondition(cwAfter.installing == nil && cwAfter.cd == nil && cwAfter.cd2 == nil, "clean end must clear installing and setup discs")
    precondition(!FileManager.default.fileExists(atPath: instISO.path), "clean end must remove copied installer.iso")
    precondition(store.readPid(folder: cleanWin) == nil, "clean end must remove pid file")
    let chAfter = store.loadSettings(folder: cleanHaiku)
    precondition(chAfter.settingUp == nil && chAfter.cd == "/tmp/haiku.iso", "clean end must clear settingUp on Haiku")
    precondition(store.loadSettings(folder: haltedDir).settingUp == true, "unexpected halt must keep settingUp")

    // 2. Killed: old clean run in log before last "== started", no stats after -> keep installing, settingUp and discs.
    let killedDir = try makeMachine("ReopenKilled", os: "Windows 11", installing: true, settingUp: true, cd: "/tmp/s.iso", cd2: "/tmp/w.iso")
    try Data("\n== started old\nmain: 5.000 s, core 0: 10 exceptions, 100 instructions interpreted\n\n== started new\n".utf8)
        .write(to: killedDir.appendingPathComponent("log.txt"))
    let sleeper = Process(); sleeper.executableURL = URL(fileURLWithPath: "/bin/sleep"); sleeper.arguments = ["60"]
    try sleeper.run()
    store.writePid(folder: killedDir, pid: sleeper.processIdentifier)
    manager.reload()
    let killedMachine = manager.machines.first { $0.folder.lastPathComponent == "ReopenKilled" }!
    precondition(manager.isRunning(killedMachine), "non-child process must show as running")
    kill(sleeper.processIdentifier, SIGKILL); sleeper.waitUntilExit()
    manager.refreshStates()
    let kAfter = store.loadSettings(folder: killedDir)
    precondition(kAfter.installing == true && kAfter.settingUp == true && kAfter.cd == "/tmp/s.iso" && kAfter.cd2 == "/tmp/w.iso", "killed run must preserve installing, settingUp and discs")
    precondition(store.readPid(folder: killedDir) == nil, "killed run must remove pid file")

    // 3. Turned off (ctl quit prints stats, but noteStop marks it broken off): must preserve installing, settingUp and discs.
    let offDir = try makeMachine("ReopenTurnOff", os: "Windows 11", installing: true, settingUp: true, cd: "/tmp/s.iso", cd2: "/tmp/w.iso")
    try Data("\n== started 2026-12-27\nmain: 3.000 s, core 0: 10 exceptions, 200 instructions interpreted\n".utf8)
        .write(to: offDir.appendingPathComponent("log.txt"))
    let sleeper2 = Process(); sleeper2.executableURL = URL(fileURLWithPath: "/bin/sleep"); sleeper2.arguments = ["60"]
    try sleeper2.run()
    store.writePid(folder: offDir, pid: sleeper2.processIdentifier)
    manager.reload()
    let offMachine = manager.machines.first { $0.folder.lastPathComponent == "ReopenTurnOff" }!
    manager.noteStop(offMachine)
    kill(sleeper2.processIdentifier, SIGKILL); sleeper2.waitUntilExit()
    manager.refreshStates()
    let offAfter = store.loadSettings(folder: offDir)
    precondition(offAfter.installing == true && offAfter.settingUp == true && offAfter.cd == "/tmp/s.iso" && offAfter.cd2 == "/tmp/w.iso", "Turn Off must preserve installing, settingUp and discs")

    // 4. Suspended: suspend.sfs newer than pid file -> sets suspended=true and preserves installing, settingUp and discs.
    let suspDir = try makeMachine("ReopenSuspended", os: "Windows 11", installing: true, settingUp: true, cd: "/tmp/s.iso", cd2: "/tmp/w.iso")
    try Data("\n== started 2026-12-27\nsuspend: suspended to suspend.sfs\n".utf8)
        .write(to: suspDir.appendingPathComponent("log.txt"))
    store.writePid(folder: suspDir, pid: try deadPid())
    let suspFile = store.suspendURL(folder: suspDir)
    try Data("SFSNAP1\n".utf8).write(to: suspFile)
    try FileManager.default.setAttributes([.modificationDate: Date().addingTimeInterval(2)], ofItemAtPath: suspFile.path)
    manager.reload()
    let suspAfter = store.loadSettings(folder: suspDir)
    precondition(suspAfter.suspended == true && suspAfter.installing == true && suspAfter.settingUp == true && suspAfter.cd == "/tmp/s.iso", "suspended run must save suspended and preserve setup state")

    // 5. Restart on a non-child machine with its window open: keeps settingUp and keeps SF_INSIDE=0 on restart.
    let restartDir = try makeMachine("ReopenRestart", os: "Windows XP x64", settingUp: true, cd: "/tmp/xp.iso")
    try Data("\n== started 2026-12-27\nmain: 4.000 s, core 0: 10 exceptions, 200 instructions interpreted\n".utf8)
        .write(to: restartDir.appendingPathComponent("log.txt"))
    let sleeper3 = Process(); sleeper3.executableURL = URL(fileURLWithPath: "/bin/sleep"); sleeper3.arguments = ["60"]
    try sleeper3.run()
    store.writePid(folder: restartDir, pid: sleeper3.processIdentifier)
    manager.reload()
    let restartMachine = manager.machines.first { $0.folder.lastPathComponent == "ReopenRestart" }!
    manager.noteRestart(restartMachine) // window is open (not inside)
    kill(sleeper3.processIdentifier, SIGKILL); sleeper3.waitUntilExit()
    manager.refreshStates()
    precondition(store.loadSettings(folder: restartDir).settingUp == true, "Restart must not clear settingUp")
    manager.restartingIDs.remove(restartMachine.id)
    // Verify next start uses SF_INSIDE=0 (window stays open) by capturing env via fake superfast.
    let capEnv = restartDir.appendingPathComponent("cap.env")
    let capArgv = restartDir.appendingPathComponent("cap.argv")
    setenv("SF_CAPTURE_ENV", capEnv.path, 1)
    setenv("SF_CAPTURE_ARGV", capArgv.path, 1)
    // Temporarily provide fake seabios next to repoPath for XP launchPlan.
    let seaDir = URL(fileURLWithPath: ProcessInfo.processInfo.environment["CUM_PUTE_REPO"]!).appendingPathComponent("build/seabios", isDirectory: true)
    try FileManager.default.createDirectory(at: seaDir, withIntermediateDirectories: true)
    try Data("bios".utf8).write(to: seaDir.appendingPathComponent("seabios.bin"))
    try Data("vga".utf8).write(to: seaDir.appendingPathComponent("vgabios.bin"))
    unsetenv("HEADLESS")
    try manager.start(machine: restartMachine)
    let waitUntil = Date().addingTimeInterval(2)
    while Date() < waitUntil && !FileManager.default.fileExists(atPath: capEnv.path) { RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.05)) }
    let envText = (try? String(contentsOf: capEnv, encoding: .utf8)) ?? ""
    precondition(envText.contains("SF_INSIDE=0\n"), "Restart of an open non-child setup must keep SF_INSIDE=0, got: \(envText)")
    setenv("HEADLESS", "1", 1)

    // 6. Calling isRunningOnDisk before refreshStates must not remove the pid file or skip finishRun.
    let preCheckDir = try makeMachine("ReopenPreCheck", os: "Haiku", settingUp: true)
    try Data("\n== started 2026-12-27\nmain: 6.000 s, core 0: 10 exceptions, 200 instructions interpreted\n".utf8)
        .write(to: preCheckDir.appendingPathComponent("log.txt"))
    store.writePid(folder: preCheckDir, pid: try deadPid())
    precondition(!store.isRunningOnDisk(folder: preCheckDir), "isRunningOnDisk must report dead pid as not running")
    precondition(store.readPid(folder: preCheckDir) != nil, "isRunningOnDisk must leave pid file for finishRun")
    precondition(store.loadSettings(folder: preCheckDir).settingUp == true, "isRunningOnDisk must not run finishRun")
    manager.reload()
    precondition(store.loadSettings(folder: preCheckDir).settingUp == nil, "refreshStates must still run finishRun after isRunningOnDisk")
    precondition(store.readPid(folder: preCheckDir) == nil, "finishRun must remove pid file")

    // 7. Live owner, a copy of this app or one from before its new name: another copy must show not running and leave pid file and settings alone until owner dies.
    for ownerName in ["Essplode", "Cumpute"] {
    let ownerDir = try makeMachine("ReopenLiveOwner\(ownerName)", os: "Haiku", settingUp: true)
    try Data("\n== started 2026-12-27\nmain: 7.000 s, core 0: 10 exceptions, 200 instructions interpreted\n".utf8)
        .write(to: ownerDir.appendingPathComponent("log.txt"))
    let fakeOwner = Process()
    let fakeProgram = URL(fileURLWithPath: ProcessInfo.processInfo.environment["CHECK_FAKE_CUMPUTE"]!)
    fakeOwner.executableURL = fakeProgram.deletingLastPathComponent().appendingPathComponent("owner-\(ownerName)/\(ownerName)")
    try FileManager.default.createDirectory(at: fakeOwner.executableURL!.deletingLastPathComponent(), withIntermediateDirectories: true)
    try? FileManager.default.copyItem(at: fakeProgram, to: fakeOwner.executableURL!)
    try fakeOwner.run()
    defer { if fakeOwner.isRunning { kill(fakeOwner.processIdentifier, SIGKILL); fakeOwner.waitUntilExit() } }
    store.writePid(folder: ownerDir, pid: try deadPid(), owner: fakeOwner.processIdentifier)
    manager.reload()
    let ownerMachine = manager.machines.first { $0.folder.lastPathComponent == "ReopenLiveOwner\(ownerName)" }!
    precondition(!manager.isRunning(ownerMachine), "exited machine with live owner must show as not running")
    precondition(store.readPid(folder: ownerDir) != nil, "live owner must keep pid file intact")
    precondition(store.loadSettings(folder: ownerDir).settingUp == true, "live owner must not let another copy end the run")

    // 8. Dead owner: once the owning Essplode exits, refreshStates ends the run and removes the pid file.
    kill(fakeOwner.processIdentifier, SIGKILL); fakeOwner.waitUntilExit()
    manager.refreshStates()
    precondition(store.loadSettings(folder: ownerDir).settingUp == nil, "dead owner must allow finishRun to clear settingUp")
    precondition(store.readPid(folder: ownerDir) == nil, "dead owner must allow finishRun to remove pid file")
    }

    // 9. Older pid file without an owner line (3 lines or 2 lines): behaves as if owner is gone.
    let legacyDir = try makeMachine("ReopenLegacyPid", os: "Haiku", settingUp: true)
    try Data("\n== started 2026-12-27\nmain: 9.000 s, core 0: 10 exceptions, 200 instructions interpreted\n".utf8)
        .write(to: legacyDir.appendingPathComponent("log.txt"))
    let legacyDead = try deadPid()
    store.writePid(folder: legacyDir, pid: legacyDead, owner: nil)
    precondition(store.readPid(folder: legacyDir) == legacyDead, "readPid must read pid file without owner line")
    precondition(store.readOwnerPid(folder: legacyDir) == nil, "pid file without owner line must have nil owner")
    precondition(store.startedAt(folder: legacyDir) != nil, "startedAt must still read epoch line")
    manager.reload()
    precondition(store.loadSettings(folder: legacyDir).settingUp == nil, "missing owner line must allow finishRun")
    precondition(store.readPid(folder: legacyDir) == nil, "missing owner line must remove pid file on finishRun")

    // One backup job at a time: a second export or import is refused while the
    // first is running, and cancelling keeps the job listed until its worker
    // finishes, so the menu stays disabled and no second sheet can overlap.
    let busyRoot = fake.folder.deletingLastPathComponent().deletingLastPathComponent() // $tmp/support
    let busySrc = machinesRoot.appendingPathComponent("BusySource", isDirectory: true)
    try FileManager.default.createDirectory(at: busySrc, withIntermediateDirectories: true)
    try store.createDisk(at: busySrc.appendingPathComponent("disk.img"), size: "64M")
    try Data("vars\n".utf8).write(to: busySrc.appendingPathComponent("vars.fd"))
    var bs = MachineSettings(); bs.name = "BusySource"; bs.os = "Windows 11"
    try store.saveSettings(bs, folder: busySrc)
    let busyMachine = Machine(id: busySrc.path, name: "BusySource", os: "Windows 11", folder: busySrc, isAppSupport: true, settings: bs)
    let busyMgr = MachineManager()
    let job1 = VMBackup.Job("Export"), job2 = VMBackup.Job("Import")
    let exported = busyRoot.appendingPathComponent("busy.essplodevm")
    var firstDone = false, firstFailed = "", secondExport = "", secondImport = ""
    busyMgr.exportBackup(busyMachine, to: exported, job: job1) { result in
        if case .success = result { firstDone = true }
        else { firstFailed = "\(result)" }
    }
    precondition(busyMgr.backupBusy, "export must mark backups busy")
    busyMgr.exportBackup(busyMachine, to: busyRoot.appendingPathComponent("busy2.essplodevm"), job: job2) { result in
        if case .failure(let error) = result { secondExport = error.localizedDescription }
    }
    busyMgr.importBackup(from: exported, job: job2) { result in
        if case .failure(let error) = result { secondImport = error.localizedDescription }
    }
    precondition(secondExport.contains("Another backup"), "second export was not refused: \(secondExport)")
    precondition(secondImport.contains("Another backup"), "import was not refused: \(secondImport)")
    let deadline = Date().addingTimeInterval(20)
    while !firstDone && firstFailed.isEmpty && Date() < deadline { RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.05)) }
    precondition(firstDone, "export did not finish: \(firstFailed)")
    precondition(!busyMgr.backupBusy, "backup slot freed after the worker finished")
    // Cancelling keeps the job listed until its worker finishes cleaning up.
    let job3 = VMBackup.Job("Export")
    busyMgr.exportBackup(busyMachine, to: busyRoot.appendingPathComponent("busy3.essplodevm"), job: job3) { _ in }
    busyMgr.cancelBackups()
    precondition(busyMgr.backupBusy, "cancelled job stays listed until its worker finishes")
    let cancelDeadline = Date().addingTimeInterval(20)
    while busyMgr.backupBusy && Date() < cancelDeadline { RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.05)) }
    precondition(!busyMgr.backupBusy, "cancelled job freed the slot after cleanup")
}
SWIFT
swiftc -D DEBUG -module-cache-path "$root/build/ModuleCache" -disable-sandbox -swift-version 5 -target arm64-apple-macos14.0 \
    "$root/app/Models.swift" "$root/app/ClassicLook.swift" "$root/app/OldName.swift" "$root/app/ShaCrypt.swift" "$root/app/HaikuDisk.swift" "$root/app/WindowsDisc.swift" "$root/app/Live.swift" "$root/app/Store.swift" "$root/app/Backup.swift" "$tmp/main.swift" \
    -framework ServiceManagement -framework IOKit -o "$tmp/check_store"
cc -O2 -x c - -o "$tmp/Essplode" <<'C'
#include <unistd.h>
int main(void) { for (;;) pause(); }
C
CHECK_FAKE_CUMPUTE="$tmp/Essplode" CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" CUM_PUTE_SUPERFAST="$repo/build/superfast" CHECK_ROOT="$root" "$tmp/check_store"
mkdir -p "$tmp/usage-main"
cat > "$tmp/usage-main/main.swift" <<'SWIFT'
import Foundation

var childPid: Int32 = 0
func check(_ cond: Bool, _ msg: String) {
    if !cond {
        if childPid > 0 { kill(childPid, SIGTERM) }
        FileHandle.standardError.write(Data("check_usage: FAIL: \(msg)\n".utf8))
        exit(1)
    }
}

let t0 = Date(timeIntervalSince1970: 1000)
let sampleA = ProcessUsage(cpuTimeNanoseconds: 1_000_000_000, memoryBytes: 123, date: t0)
let sampleB = ProcessUsage(cpuTimeNanoseconds: 3_000_000_000, memoryBytes: 456, date: t0.addingTimeInterval(2))
let sampleC = ProcessUsage(cpuTimeNanoseconds: 1_000_000_000 + 4_600_000_000, memoryBytes: 0, date: t0.addingTimeInterval(2))
check(cpuUsagePercent(from: sampleA, to: sampleB) == 100, "one core at 100%")
check((cpuUsagePercent(from: sampleA, to: sampleC) ?? 0) > 229 && (cpuUsagePercent(from: sampleA, to: sampleC) ?? 0) < 231, "230% of one core")
check(cpuUsagePercent(from: sampleB, to: sampleA) == nil, "counter reset")
check(cpuUsageText(230.4) == "230% CPU", "CPU text")
check(memoryUsageText(1_073_741_824) == "1.0 GB" && memoryUsageText(1_610_612_736) == "1.5 GB", "memory text")

let child = Process()
child.executableURL = URL(fileURLWithPath: "/bin/sh")
child.arguments = ["-c", "while :; do :; done"]
try! child.run()
childPid = child.processIdentifier
let childA = processUsage(pid: childPid)
check(childA != nil && childA!.memoryBytes > 0, "busy child usage")
Thread.sleep(forTimeInterval: 1)
let childB = processUsage(pid: childPid)
let childPercent = cpuUsagePercent(from: childA!, to: childB!)
check(childPercent != nil && childPercent! > 25 && childPercent! < 250, "busy child is about 100% of one core, got \(childPercent ?? -1)")

let manager = MachineManager()
let folder = URL(fileURLWithPath: ProcessInfo.processInfo.environment["CHECK_TMP"]!, isDirectory: true)
try! FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
let machine = Machine(id: folder.path, name: "Testy", os: "Windows 11", folder: folder, isAppSupport: true, settings: MachineSettings())
manager.store.writePid(folder: folder, pid: childPid)
check(manager.pid(for: machine) == childPid, "pid from the pid file")
let monitor = MachineUsageMonitor()
monitor.configure(manager: manager, machine: machine)
monitor.poll()
check(monitor.memoryBytes != nil && monitor.memoryBytes! > 0 && monitor.cpuPercent == nil, "first poll: memory only")
Thread.sleep(forTimeInterval: 1)
monitor.poll()
check(monitor.cpuPercent != nil && monitor.cpuPercent! > 25 && monitor.cpuPercent! < 250, "second poll: CPU of about one core")
monitor.stop()
check(monitor.cpuPercent == nil && monitor.memoryBytes == nil, "stop clears")
monitor.start()
check(monitor.memoryBytes != nil, "start polls at once")
monitor.stop()
let until = Date().addingTimeInterval(2.3)
while Date() < until { RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.1)) }
check(monitor.memoryBytes == nil, "timer stopped")
let deadPid = childPid
child.terminate()
child.waitUntilExit()
childPid = 0
check(processUsage(pid: deadPid) == nil, "reaped child has no usage")

// The live picture of a machine whose window has not opened yet: whole pictures only, and none for a process without one.
check(!LiveScreen.isInside(getpid()) && LiveScreen(pid: getpid()) == nil, "no shared screen")
let writer = Process(), said = Pipe()
writer.executableURL = URL(fileURLWithPath: ProcessInfo.processInfo.environment["CHECK_WRITER"]!)
writer.standardOutput = said
try! writer.run()
childPid = writer.processIdentifier
_ = said.fileHandleForReading.availableData // ready
check(LiveScreen.isInside(childPid), "a shared screen")
let live = LiveScreen(pid: childPid)!
var pictures = 0, sizes = Set<Int>()
let end = Date().addingTimeInterval(2)
while Date() < end {
    if let s = live.newest() {
        s.lock(options: .readOnly, seed: nil)
        let first = s.baseAddress.load(as: UInt32.self)
        for y in 0..<s.height {
            let row = (s.baseAddress + y * s.bytesPerRow).assumingMemoryBound(to: UInt32.self)
            for x in stride(from: 0, to: s.width, by: 7) where row[x] != first { check(false, "half a picture at \(x), \(y)") }
        }
        s.unlock(options: .readOnly, seed: nil)
        pictures += 1
        sizes.insert(s.width)
    }
    usleep(3000)
}
check(pictures > 40 && sizes == [720, 1024, 1920], "live pictures: \(pictures), widths \(sizes)")
kill(childPid, SIGKILL)
writer.waitUntilExit()
check(LiveScreen.isInside(childPid), "a killed machine leaves its screen")
LiveScreen.forget(childPid)
check(!LiveScreen.isInside(childPid), "forgotten")
childPid = 0

// Restart while inside: unlinking the live shm before exit (atexit_b race) must not flip the restart to SF_INSIDE=0.
do {
    var realBuf = [CChar](repeating: 0, count: Int(PATH_MAX))
    let support = URL(fileURLWithPath: realpath(Paths.appSupport.path, &realBuf) != nil ? String(cString: realBuf) : Paths.appSupport.path, isDirectory: true)
    let dir = support.appendingPathComponent("Machines/InsideRestart", isDirectory: true)
    try! FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    try! Data("disk\n".utf8).write(to: dir.appendingPathComponent("disk.img"))
    try! Data("vars\n".utf8).write(to: dir.appendingPathComponent("vars.fd"))
    var ms = MachineSettings(); ms.name = "InsideRestart"; ms.os = "Haiku"; ms.settingUp = true
    try! manager.store.saveSettings(ms, folder: dir)
    let w2 = Process(), ready2 = Pipe()
    w2.executableURL = URL(fileURLWithPath: ProcessInfo.processInfo.environment["CHECK_WRITER"]!)
    w2.standardOutput = ready2
    try! w2.run()
    childPid = w2.processIdentifier
    _ = ready2.fileHandleForReading.availableData
    manager.store.writePid(folder: dir, pid: childPid)
    manager.reload()
    let m = manager.machines.first { $0.folder.lastPathComponent == "InsideRestart" }!
    check(manager.inside.contains(m.id), "InsideRestart must start inside")
    manager.noteRestart(m)
    // Simulate atexit_b unlinking live shm before refreshStates() and process exit.
    LiveScreen.forget(childPid)
    manager.refreshStates()
    check(!manager.inside.contains(m.id), "shm unlinked before exit")
    kill(childPid, SIGKILL); w2.waitUntilExit(); childPid = 0
    manager.refreshStates()
    check(manager.store.loadSettings(folder: dir).settingUp == true, "Restart while inside must keep settingUp")
    manager.restartingIDs.remove(m.id)
    let capEnv = dir.appendingPathComponent("cap.env")
    let capArgv = dir.appendingPathComponent("cap.argv")
    setenv("SF_CAPTURE_ENV", capEnv.path, 1)
    setenv("SF_CAPTURE_ARGV", capArgv.path, 1)
    unsetenv("HEADLESS")
    try! manager.start(machine: m)
    let until2 = Date().addingTimeInterval(15) // a busy Mac takes a while; the file is there before its text is
    while Date() < until2 && (try? String(contentsOf: capEnv, encoding: .utf8))?.contains("SF_INSIDE=") != true { RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.05)) }
    let envText = (try? String(contentsOf: capEnv, encoding: .utf8)) ?? ""
    check(envText.contains("SF_INSIDE=1\n"), "Restart while inside must stay SF_INSIDE=1 even if shm disappeared before exit")
}
SWIFT
mkdir -p "$tmp/usage-support" "$tmp/usage-repo" "$tmp/usage"
swiftc -module-cache-path "$root/build/ModuleCache" -disable-sandbox -swift-version 5 -target arm64-apple-macos14.0 \
    "$root/app/Models.swift" "$root/app/ClassicLook.swift" "$root/app/OldName.swift" "$root/app/ShaCrypt.swift" "$root/app/HaikuDisk.swift" "$root/app/WindowsDisc.swift" "$root/app/Live.swift" "$root/app/Store.swift" "$root/app/Backup.swift" "$tmp/usage-main/main.swift" \
    -framework ServiceManagement -framework IOKit -o "$tmp/check_usage"
cc -O2 -o "$tmp/live_writer" "$root/tests/live_writer.c"
CHECK_WRITER="$tmp/live_writer" CHECK_TMP="$tmp/usage/machine" CUM_PUTE_SUPPORT="$tmp/usage-support" CUM_PUTE_REPO="$tmp/usage-repo" CUM_PUTE_SUPERFAST="$repo/build/superfast" "$tmp/check_usage"

cat > "$repo/win/machine.json" <<'EOF'
{ "cores": 3, "memory": 4096, "sound": false, "network": true }
EOF
env HEADLESS=1 SF_KEYS=pc SF_RELEASE=bad SF_RETINA=1 SF_FULLSCREEN=3 SF_CPU_LIMIT=50 SF_GOP_FIT=1 \
    FWD=tcp:8080:80 SHARE=stale SF_CLIPBOARD=0 SF_DROP=0 DISK2="$tmp/stale2.img" DISK3="$tmp/stale3.img" \
    CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" \
    "$app" --print-command "$repo/win" > "$tmp/app-clear.json"
python3 - "$tmp/app-clear.json" <<'PY'
import json, sys

env = json.load(open(sys.argv[1]))["env"]
for k, want in dict(HZ="60", SF_DISPLAY="1280x800", SF_KEYS="mac", SF_RELEASE="ctrl+opt", SF_RETINA="0",
                    SF_FULLSCREEN="0", SF_CPU_LIMIT="100", SF_GOP_FIT="0", FWD="", SHARE="").items():
    assert env[k] == want, (k, env[k], want)
for k in ("DISK2", "DISK3", "SF_CLIPBOARD", "SF_DROP"):
    if k in env:
        print("check_app: empty %s setting should remove the variable, got %r" % (k, env[k]), file=sys.stderr)
        sys.exit(1)
PY
shared2=$tmp/shared2
mkdir -p "$shared2"
other=$tmp/other
mkdir -p "$other"
cat > "$other/machine.json" <<EOF
{
  "cores": 2,
  "memory": 2048,
  "clipboard": false,
  "drop": false,
  "shares": ["Docs=$shared", "$shared2"]
}
EOF
env -u SF_CLIPBOARD -u SF_DROP HEADLESS=1 CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" \
    "$app" --print-command "$other" > "$tmp/other.json"
python3 - "$tmp/app.json" "$tmp/other.json" "$tmp/shared" "$tmp/shared2" <<'PY'
import json, os, sys

old = json.load(open(sys.argv[1]))["env"]
new = json.load(open(sys.argv[2]))["env"]
if old.get("SF_CLIPBOARD") == "0" or old.get("SF_DROP") == "0":
    print("check_app: old settings turned sharing off", file=sys.stderr)
    sys.exit(1)
if new.get("SF_CLIPBOARD") != "0" or new.get("SF_DROP") != "0":
    print("check_app: sharing toggles not passed", file=sys.stderr)
    sys.exit(1)
def norm_share(spec):
    out = []
    for tok in spec.split(":"):
        if "=" in tok.split("/")[0]:
            name, path = tok.split("=", 1)
            out.append(name + "=" + os.path.realpath(path))
        else:
            out.append(os.path.realpath(tok))
    return ":".join(out)

want = "Docs=" + sys.argv[3] + ":" + sys.argv[4]
if norm_share(new.get("SHARE", "")) != norm_share(want):
    print("check_app: SHARE differs: %r vs %r" % (new.get("SHARE"), want), file=sys.stderr)
    sys.exit(1)
PY
# A launcher reopened after suspend must find the file even without an exit callback.
printf 'SFSNAP1\n' > "$repo/win/suspend.sfs"
HEADLESS=1 CUM_PUTE_SUPPORT="$tmp/support" CUM_PUTE_REPO="$repo" \
    "$app" --print-command "$repo/win" > "$tmp/resume.json"
python3 - "$tmp/app-clear.json" "$tmp/resume.json" "$repo/win/suspend.sfs" <<'PYRESUME'
import json, os, sys
old, new = [json.load(open(p)) for p in sys.argv[1:3]]
args = new["argv"].copy()
assert args.count("-r") == 1
i = args.index("-r")
assert os.path.samefile(args[i+1], sys.argv[3])
assert args[i+1] == new["env"]["CUMPUTE_SUSPEND_FILE"]
del args[i:i+2]
assert args == [s for s in old["argv"] if s != "-w"]
PYRESUME
# The file pickers take discs and disks, whatever the name says, and nothing else.
dd if=/dev/zero of="$tmp/blank.img" bs=1024 count=64 2>/dev/null
cp "$tmp/blank.img" "$tmp/good.iso"
printf '\001CD001\001' | dd of="$tmp/good.iso" bs=2048 seek=16 conv=notrunc 2>/dev/null
cp "$tmp/blank.img" "$tmp/udf.iso"
printf '\000BEA01\001' | dd of="$tmp/udf.iso" bs=2048 seek=16 conv=notrunc 2>/dev/null
printf 'PK\003\004not a disc' > "$tmp/zip.iso"
verdict() { HEADLESS=1 "$app" "$1" "$2"; }
for f in good.iso udf.iso; do [ "$(verdict --check-disc "$tmp/$f")" = ok ] || { echo "check_app: $f was refused" >&2; exit 1; }; done
for f in blank.img zip.iso missing.iso support; do [ "$(verdict --check-disc "$tmp/$f")" != ok ] || { echo "check_app: $f was taken for a disc" >&2; exit 1; }; done
verdict --check-disc "$tmp/zip.iso" | grep -q 'zip archive'
[ "$(verdict --check-disk "$tmp/blank.img")" = ok ]
[ "$(verdict --check-disk "$tmp/zip.iso")" != ok ]
echo "check_app: ok"
