# Essplode User Guide

Essplode runs Windows, Linux and Haiku on an Apple Silicon Mac, each in its own
window. This guide explains how to create a machine, install a system, and use
the everyday features: guest tools, shared folders, the clipboard, drag and
drop, CDs and extra disks, snapshots, suspend and resume, settings, updates and
keyboard shortcuts.

If you build Essplode from this repository, `make app` produces
`build/Essplode.app`, and `make dmg` puts it in a disk image,
`build/Essplode.dmg`. All you need is a Mac with Apple silicon (macOS 27.2
or later) and an installer disc image (ISO) when you create a new machine.

### Which Macs have been tested

Essplode is made for every Mac with Apple silicon, but it is a beta, and not every
one of them has been tried:

| Mac | Tested |
|---|---|
| M4 family | Yes: Essplode is developed on an M4 Max with macOS 27.3 |
| M1, M2 | The emulator's own tests pass (M1 on macOS 27.3, M2 on macOS 27.2). Whole systems, 3D, sound and network have not been tried there |
| M3 Max | Yes, by a contributor, with Windows 10 |
| Other M3 chips, M5 family, MacBook Neo | Hardly or not yet. They should work |

The M1 and M2, and probably the M3, lack a feature (FEAT_AFP) that the M4 has, so
some programs that calculate a lot with fractions run slower there. Essplode asks
the chip. On a Mac with 8 GB of memory a machine gets at most 6 GB, and Windows
11 may feel slow. If something does not work on your Mac, **Help → Report a
Problem…** starts an email to us.

## The Essplode window

The list on the left shows your machines and whether each is **Running**,
**Installing**, **Suspended** (see [Suspend and resume](#suspend-and-resume)) or **Stopped**.
Select one to see its screen on the right: covered while the machine is off,
framed while it runs. The buttons are under the screen:

- **Start** boots the machine and opens its window, except while its system is
  being installed (see [Create a new machine](#create-a-new-machine)). When the machine is
  suspended it says **Resume**. While it runs it says **Stop**, which asks the
  guest to shut down properly.
- **Snapshots** and **Settings** open a panel in place of the screen (see
  [Snapshots](#snapshots) and [Settings, one by one](#settings-one-by-one)).
- **Suspend** (not for Windows XP x64) is beside **Stop** while the machine
  runs.
- **More** holds everything else. While the machine runs: **Restart**, **Show
  Window**, **Insert Disc…** and **Eject Disc**, sound and network, **Turn
  Off** (stops the emulator at once) and **Force Stop**. While it is off:
  **Start from CD**, and **Discard Suspended State** when it is suspended.
  Always: **Details** (a panel with state, uptime and hardware), **Show Log** (`log.txt` and `serial.txt`), **Show in Finder**,
  **Duplicate** and **Delete Machine…**.
- **Install Guest Tools** is under the screen while the tools are not
  installed, and otherwise in **More** (see
  [Install Guest Tools](#install-guest-tools)).

A panel closes with its own buttons, with Escape, or when you select another
machine. When Settings has changes that are not saved, Essplode asks first.

Right-clicking a machine in the list offers **Settings…**, **Show Log**, **Move
Up** and **Move Down**. You can also drag a machine to another place in the
list. Essplode remembers the order.

**View → Dark Mode** picks how the window looks while the Mac is in dark mode:
**Night Glass**, **Black Glass** or **All Black**. **View → Glass
Motion** turns the movement down or off.

**Delete Machine…** moves the machine folder and its disk to the Trash. Only
machines Essplode created can be deleted or duplicated this way, and only while
stopped. The repository's own `win` (Windows 10) and `win11` (Windows 11)
machines, when present, are listed too, but Essplode never moves or deletes
them.

Closing the Essplode window, or quitting Essplode, leaves running machines open,
unless **Suspend on quit** is turned on in that machine's Startup settings.
Each machine is its own program with its own window. To bring the Essplode
window back, click its Dock icon or choose **Window → Show Essplode Window**
(⌘0).

**Help → Report a Problem…** starts an email to hello@essplode.app with the
versions of Essplode and macOS and your Mac's model filled in.

**Library…** at the bottom of the machine list shows the folder where Essplode
keeps its machines, and offers **Show in Finder**.

## Create a new machine

Click **New machine** below the list (or choose **File → New Machine…**, ⌘N).
Drop an installer disc image onto the panel or click
**Choose…** to pick one. Essplode reads the disc and selects the matching
**System** automatically (for Windows 10 and 11 it keeps your choice). While you
have no machines yet, you can drop the disc image anywhere in the window.

Get the 64-bit PC version of an installer, called x64, x86-64 or amd64. Essplode
runs PC systems, so discs for ARM computers (arm64, aarch64) are refused.

- **System** — **Windows 11**, **Windows 10**, **Windows 7**, **Windows Vista**,
  **Windows XP x64**, **Ubuntu**, **Fedora** or **Haiku**.
- **Name** — any name you like; it becomes the machine folder's name.
- **Disk size** — **64 GB**, **128 GB** or **256 GB** (plus **16 GB** and
  **32 GB** for Haiku and Windows XP x64). Defaults are 128 GB for Windows 11,
  16 GB for Haiku, 32 GB for Windows XP x64 and 64 GB for the others. The disk
  starts small and grows only as the guest fills it.
- **User name** and **Password** (Ubuntu and Fedora) — optional password; the
  system signs in to this account automatically.

What to expect for each system:

- **Windows 11 and Windows 10** — Essplode suggests the newest matching ISO in
  your Downloads folder. Windows 11's TPM, Secure Boot, CPU and memory checks
  are bypassed. Setup runs without questions, creates a local account with no
  password, and installs the Guest Tools. When the disc has both Home and Pro,
  **Edition** asks which one to install: choose the one your license is for.
  A disc with only one of them installs that one.
- **Windows 7** — 64-bit Service Pack 1 only (32-bit discs are refused). Setup
  runs without questions and installs the Guest Tools.
- **Windows Vista** — 64-bit Service Pack 1 or 2 only (32-bit discs are
  refused). Setup installs the Guest Tools and asks for a product key, which
  can be left empty.
- **Windows XP x64** — experimental, 64-bit edition only. Setup asks for the
  product key and the time zone (pick the same time zone as your Mac). It has
  no 3D driver, no suspend, one disk, one CD drive and no USB.
- **Ubuntu and Fedora** — Fedora Workstation Live only. Installs unattended
  with the Guest Tools and automatic sign-in.
- **Haiku** — interactive installer. Essplode prepares the disk with the disc's
  EFI partition and a volume named `Haiku`. Choose **Install Haiku**, pick the
  disk named `Haiku`, and click **Begin**. Restart when done, then run
  **Install Guest Tools**.

Click **Create**. Essplode creates the machine folder, prepares the disk and
firmware, and starts the machine. If anything goes wrong, read the log
with **More → Show Log**.

While the system is being installed, the machine stays inside Essplode's window:
you see its screen live there, and nothing opens by itself. **Open Setup** opens
the machine's own window, where you can use the mouse and keyboard; it then stays
open. Windows XP and Haiku ask questions during setup, so the list says **Setup
needs you** until you open it. If Essplode is closed, click the machine's icon in
the Dock.

The list and the page also say about how far it
is, and the glass over the picture rises with it. Installers do not tell Essplode
how far they are, so this is an estimate: first from how much has been written
to the disk, then from the time that the rest usually takes. You can keep using
your Mac meanwhile. **Stop** asks first, because it breaks the installation off;
the installer disc stays in the machine, and the next start begins again from it.

## Install Guest Tools

The Guest Tools are a small package installed inside the guest. They add the
graphics driver (on Windows), shared folders, clipboard sync, drag and drop,
pointer placement and a screen that follows the window. Machines installed by
Essplode for Windows 11, 10, 7, Vista, Ubuntu and Fedora already have them. To
install or update them on any machine:

1. Click **Install Guest Tools** under the machine's screen or in **More** (or choose
   **Machine → Install Guest Tools**, or **Devices → Install Guest Tools…** in
   the guest window). If the machine is running, the tools disc goes into the
   first CD drive in a few seconds without changing your saved CD setting.
   Otherwise it is attached for the next start.
2. Click **Start** if the machine is not running.
3. Follow the steps shown for that system:
   - **Windows 11, 10, 7 and Vista:** open drive **D:**, right-click
     `setup.cmd`, choose **Run as administrator**, then restart Windows.
   - **Windows XP x64:** open drive **D:** and double-click `sftools.exe`. Then
     open its `xp` folder, double-click `setupxp.exe`, choose **Continue
     Anyway** when Windows warns about the display driver, and restart. Do not
     run `setup.cmd`.
   - **Ubuntu and Fedora:** open the disc in Files, copy its `linux` folder to
     your home folder, run `sudo sh ~/linux/install.sh $USER` in a terminal, then
     log out and back in.
   - **Haiku:** open Terminal and run `mountvolume SUPERFAST`, then
     `sh /SUPERFAST*/haiku/install.sh`. For shared folders it asks before
     downloading a small package from Haiku.

On Windows, setup turns on test-signing mode because the graphics driver is
signed with a test certificate, and Windows shows a small "Test Mode" text in
the corner of the desktop. To hide that text in Windows 10 or 11, open the tools
disc in File Explorer, double-click **Hide Test Mode Text** and choose **Yes**.
Windows stays in test mode. To bring the text back, open the same program again.
Setup also raises the graphics hang timeout to 60 seconds so shader compilation
does not reset the driver. On Windows 7, 10 and 11 it also adds OpenGL 3.3, which
counts from the restart. To remove the Windows driver, run `remove.cmd` from
the same disc as administrator and restart.

If Essplode says that this copy is incomplete, download it again. If you built
it yourself, make the tools disc first (`sh drv/cd.sh`), then run `make app`.

## The guest window

Each machine runs in its own window, titled with the machine's name.

**Mouse.** With the Guest Tools installed (or with the virtual USB tablet when
**USB and game controllers** is on), you do not need to capture the mouse: move
the Mac pointer over the window and the guest pointer follows it. If the guest
hides its pointer — games do this — clicking captures the mouse and keyboard
(when **Capture mouse and keyboard automatically** is on), and the title bar
adds "(Control+Option releases the mouse)" (or whichever release keys you
chose in Settings). Press those keys together to release the mouse. Switching
to another app also releases it.

**Resize and full screen.** Drag the window's corner to resize it. With the
Guest Tools installed, the guest screen follows the window size (clamped
between 800×600 and 4096×2304). Choose **View → Enter Full Screen** (⌃⌘F) or
click the green title-bar button to go full screen.

**Menus.** The guest window has three menus:

- **App menu** — **Shut Down**, **Suspend** (not on Windows XP x64),
  **Restart**, **Capture Mouse and Keyboard**, and **Turn Off and Quit** (⌘Q,
  stops the machine at once without saving).
- **Devices** — **Insert CD/ISO…**, **Insert Recent**, **Eject CD**, **Install
  Guest Tools…**, **Shared Folders** (**Add Shared Folder…** and **Remove**),
  **USB Devices**, **Mute Sound** and **Network Connected**.
- **View** — **Enter Full Screen** (⌃⌘F).

Closing the guest window asks first: **Suspend** (when available), **Cancel**,
**Shut Down** or **Turn Off Now**.

## Shared folders

Shared folders let the guest read and write folders on your Mac over the guest
network (WebDAV).

1. Open **Settings → Sharing** and click **Add Folder…** under **Shared
   folders** (or use **Devices → Shared Folders → Add Shared Folder…** in the
   guest window). Pick folders made for sharing, not your whole home folder:
   the guest has full access to them while the machine runs.
2. Changes apply right away while the machine is running, or at the next start
   when it is off. Click **Remove** next to a folder to stop sharing it (your
   Mac files are not deleted).

Inside the guest, Windows shows drive **Z:** (one folder appears directly at
`Z:\`; multiple folders appear as subfolders under `Z:\`). Linux mounts shared
folders at `/mnt/Mac`, and Haiku mounts them at `/Mac`.

Sharing needs the Guest Tools installed and **Network** set to **Shared
(NAT)**. Shared folder paths cannot contain a colon (`:`), and symbolic links
inside them are not shown.

## Clipboard

Copy text, pictures or files on the Mac and paste them in the guest, or copy in
the guest and paste on the Mac. It works both ways with the Guest Tools
installed.

- Text copies over 1 MB and image copies over 32 MB are ignored.
- Pasting files needs both **Share clipboard** and **Drag and drop** turned on
  in **Settings → Sharing**.

## Drag and drop

Drag files or folders from Finder onto the guest window and drop them. Essplode
copies them privately and the guest puts its own copies in the folder window
under the drop point (or on the Desktop). Your originals are not moved.

You can also drag files out of the guest window to the Mac. Drag and drop
needs the Guest Tools installed and **Network** set to **Shared (NAT)**. It can
be turned off in **Settings → Sharing** (takes effect at the next start).

## CDs

A machine has up to four CD/DVD drives (**CD/DVD 1** through **CD/DVD 4**).
Windows XP x64 has one drive only.

- In **Settings → Storage**, click **Choose ISO…** (or drop an
  `.iso` file onto a drive row) to insert a disc, and **Eject** to empty it.
  Changes apply right away while the machine runs and are saved for the next
  start. If a drive was empty when the machine started, it gets its disc at
  the next start.
- For the first drive while running, you can also use **More → Insert Disc…**
  and **More → Eject Disc**, or the guest window's **Devices → Insert
  CD/ISO…**, **Insert Recent** and **Eject CD**.
- To boot from a CD once (for an installer or rescue disc), choose **More →
  Start from CD**.

## Snapshots

A snapshot is a frozen copy of the machine's disk and firmware settings, taken
while the machine is **off**. Snapshots are APFS clones: they are instant and
take no extra space until the disk changes.

Click **Snapshots** under the machine's screen. The newest is at the top.

- **Take snapshot** asks for a name and clones the disk into the machine's
  `snapshots` folder.
- **Restore** replaces the current disk with the snapshot. Essplode first saves
  the current disk as an automatic snapshot, and discards any suspended state.
- **Delete** removes a snapshot (with a confirmation).

Snapshots share the same physical disk as the machine, so they are not a
backup. Export a portable VM backup to another physical disk.

## Portable VM backups

Shut down the installed machine, then choose **More → Export VM…** and select a
new filename ending in `.essplodevm`. The archive contains its current virtual
disks, firmware variables and portable settings. Sparse disks retain their holes;
the archive stores allocated data rather than empty capacity. It is not encrypted
and contains everything saved in the guest, so keep it somewhere private.
Snapshots, suspended RAM, logs, installer discs and shared host folders
are not included.

To restore, choose **File → Import VM…** and select the archive. Essplode verifies
the checksum and creates a separate, stopped machine in the library; it never
replaces an existing machine. Extracting needs temporary free space for the
disks at their full size; Essplode checks this before extracting, then frees
runs of zero blocks in the restored disks so small holes do not stay expanded.
Shared folders, clipboard sharing, port forwarding,
USB, microphone and automatic login startup are disabled in the restored copy.
Reattach any needed ISO and host folders explicitly. The UEFI variables and extra disks travel with
the backup. Export requires an installed, non-suspended machine created by
Essplode. The destination volume must support exclusive renames and file
flushing; Essplode checks before copying large data. Exports and restores have
been tested on APFS. Only one export or import runs at a time; both show a
progress sheet with Cancel, and **File → Import VM…** opens the main window
first if it was closed. Quitting Essplode stops any running archive tool;
leftover temporary folders are removed the next time the app opens, including
on an external drive once it is connected again.

## Suspend and resume

Click **Suspend** under the machine's screen (or **Machine → Suspend**, ⌃⌘P, or **Suspend**
in the guest window's app menu or close dialog). Essplode saves the running
machine's memory and state to `suspend.sfs` in the machine folder and stops it.
The list then says **Suspended**.

Later, click **Resume** to pick up exactly where you left off.

- **Not available on Windows XP x64.** **Suspend** is not offered and
  **Machine → Suspend** is disabled for Windows XP x64.
- While a machine is suspended, hardware settings are locked so it can resume
  on the same hardware. To change them, resume and shut down, or choose
  **More → Discard Suspended State** (unsaved work in memory is lost).
- A suspended machine resumes once and removes `suspend.sfs`. If resuming
  fails, Essplode shows an alert offering **Discard Suspended State**.
- The file contains the guest's memory, so protect it like the disk itself.

Windows' own Sleep/hibernation (ACPI S4) is separate from Essplode's Suspend:
it saves memory into the guest's disk and stops, and the next normal start
resumes from the disk. For the command-line checkpoint format and `-r FILE`,
see [SUSPEND.md](SUSPEND.md).

## Settings, one by one

Click **Settings** under the machine's screen (or right-click the machine and
choose **Settings…**). Settings are grouped into six panes. While a machine runs, only
the discs in **Storage** and the shared folders in **Sharing** can be changed;
other settings apply when the machine is off.

### General

- **Name** — the machine's display name (fixed for the repository's `win` and
  `win11` machines).
- **Cores** (1 up to your Mac's performance cores, at most 8) — default 4 (6
  for new Windows 10 and 11 machines on Macs with at least 8 performance
  cores).
  **Allow more cores (experimental)** is off by default. It allows up to the
  number of physical host cores, capped at 8 vCPUs. The recommendation remains
  the performance-core count; the emulator's 8-bit ASID mapping limits it to
  eight vCPUs. Additional cores can improve parallel workloads, but may increase
  power use, heat and contention. Unchecking the option returns the selection
  to the recommended range. The setting is per machine and can only be changed
  when it is stopped (not suspended).
- **Memory** (2 GB up to three quarters of your Mac's RAM, at most 32 GB) —
  default 8 GB (4 GB for Windows XP x64).
- **Use less memory** — off by default. Keeps less translated code in memory
  for Macs with little RAM. Programs can start more slowly. Takes effect at
  the next start.
- **Sound** — turns sound output on or off.
- **Microphone** — off by default (disabled when Sound is off, or on Windows XP
  x64). Lets programs in the machine record from your Mac's microphone; it is
  only on while one is recording. On Haiku it needs the current guest tools (run
  `install.sh` from the Guest Tools disc again to update them), and it stays on
  as long as Haiku runs, because Haiku keeps the sound card recording. Turning
  it on asks macOS for microphone permission. Takes effect at the next start.
- **Battery saver: limit CPU** (**Off**, **75%**, **50%**) and **Only on
  battery** — caps each virtual CPU's share of wall time, optionally only when
  your Mac is on battery power (checked when the machine starts).

### Display

- **Display size** — the initial window size (`800x600` to `2560x1600`).
- **Refresh rate** (30–240 Hz) — 60 Hz by default on Windows; Linux machines
  without one set follow your Mac's screen refresh rate.
- **Retina resolution** — asks the guest for the window size times the screen's
  backing scale.
- **Integer scaling** — scales by a whole number to keep pixels sharp.
- **Disk activity light in the window** — shows a read/write dot in the guest
  window's title bar (blue for reads, orange for writes).
- **Full screen at start** and **Full screen on** — opens the guest window
  full screen on the chosen monitor.

### Storage

- **CD/DVD drives** — up to four drives (**CD/DVD 1** to **CD/DVD 4**; one on
  Windows XP x64). See [CDs](#cds).
- **Main disk** — shows the size. Click **Grow…** and type a new size below it to
  enlarge the disk immediately (cannot be undone, not even with **Cancel**). The extra space is unallocated until you
  extend the partition inside the guest.
- **Extra disks** (not on Windows XP x64) — up to two extra disks (`DISK2` and
  `DISK3`). Click **New Blank…** to create a blank image in the machine folder,
  or **Choose Image…** to attach an existing one. **Remove** detaches it and
  keeps the file.

### Network

- **Network** — **Shared (NAT)** or **Off**. (**Bridged — coming later** is
  not available yet.) With Shared (NAT), the guest gets IPv4 `10.0.2.15`,
  gateway `10.0.2.2` and DNS `10.0.2.3`. When your Mac has a working IPv6
  route, the guest also gets IPv6 automatically via SLAAC on `fd53:4600::/64`
  with DNS `fd53:4600::3` (Windows XP x64 stays IPv4 only; set `SF_IPV6=0` to
  turn IPv6 off).
- **Port forwarding** — click **Add** to forward a `127.0.0.1` host port to a
  guest port (TCP or UDP, ports 1–65535, up to 16 rules). Click **Remove** to
  delete a rule.

### Sharing

- **Share clipboard** — turns two-way clipboard sync on or off.
- **Drag and drop** — turns drag and drop (and file paste) on or off.
- **USB and game controllers** — off by default (on for new Haiku machines;
  disabled on Windows XP x64). Mac game controllers work in the guest as Xbox
  360 controllers. Other USB devices can be passed through under **Devices →
  USB Devices** (experimental, not for Windows 7 or Vista).
- **Shared folders** — click **Add Folder…** or **Remove**. See
  [Shared folders](#shared-folders).

### Startup

- **Start this machine when I log in** — launches Essplode at login and starts
  this machine.
- **Suspend on quit** (not on Windows XP x64) — suspends this machine when you
  quit Essplode while it is running.
- **Keyboard** — **Mac shortcuts** (⌘C/⌘V act as Ctrl+C/Ctrl+V) or **PC keys**.
- **Release the pointer with** — default Control + Option.
- **Capture mouse and keyboard automatically** — when on, clicking captures the
  mouse and keyboard if the guest hides its pointer. When off, use **Capture
  Mouse and Keyboard** in the guest window's app menu.

## Updates

When built with Sparkle and configured with a signed feed, Essplode checks for
updates automatically and adds **Check for Updates…** to the **Essplode** menu.
It asks before installing an update, and waits until no machine is running
before relaunching.

## Keyboard shortcuts

### In Essplode

| Keys | Action |
|---|---|
| ⌘N | New Machine |
| ⌘W | Close the Essplode window (machines keep running) |
| ⌘Q | Quit Essplode (machines keep running unless Suspend on quit is on) |
| ⌘H | Hide Essplode |
| ⌘M | Minimize the Essplode window |
| ⌘0 | Show Essplode Window |
| ⌥⌘↑ / ⌥⌘↓ | Move the selected machine up or down in the list |
| ⌃⌘S | Start |
| ⌃⌘R | Restart |
| ⌃⌘P | Suspend |
| ⌃⌘D | Shut Down |
| ⌃⌘⌫ | Turn Off |

### In the guest window

**Mouse not captured:**

| Keys | Action |
|---|---|
| ⌘ + letter (with Mac shortcuts) | The same key with Ctrl in the guest |
| ⌘ alone (press and release) | The Windows/Super key |
| ⌘Q, ⌘H | Stay Essplode's: quit / hide |
| ⌃⌘F | Enter Full Screen |
| All other keys | Go to the guest |

**Mouse captured:**

| Keys | Action |
|---|---|
| Control + Option (or your Release setting) | Release the mouse and keyboard |
| Everything else, including ⌘ | Goes to the guest |

## Where things live

Machines Essplode creates live in
`~/Library/Application Support/Cumpute/Machines/<name>/`, containing the files below.
(Cumpute was Essplode's first name. The folder keeps it, so that nobody loses a machine.)

- `disk.img` (the virtual disk)
- `vars.fd` (UEFI firmware settings; not used on Windows XP x64)
- `machine.json` (saved settings)
- `suspend.sfs` (present while suspended)
- `window.txt` (last window size and full-screen state)
- `log.txt` and `serial.txt` (shown in **Log** and **Show Log**)
- `snapshots/` (saved snapshots)

If you have the source code in `~/Documents/Superfast`, its `win` and `win11`
machines stay where they are; Essplode lists them and keeps their settings in
`machine.json` beside their disks.

## Troubleshooting

**The machine will not start.** Choose **More → Show Log** and read
the end of `log.txt`. Common causes: the machine is already running, its disk
is in use by another process, or firmware files are missing.

**Settings are disabled.** While a machine runs, only **Storage → CD/DVD
drives** and **Sharing → Shared folders** can be edited. Shut the machine down
to change other settings. While a machine is suspended, hardware settings are
locked until you resume and shut down (or choose **Discard Suspended State**).

**Clipboard, shared folders, drag and drop or resizing do not work.** All four
need the Guest Tools installed, and shared folders and drag and drop also need
**Network** set to **Shared (NAT)**. Pasting files needs both **Share
clipboard** and **Drag and drop** on. Reinstall the Guest Tools and restart or
log back in inside the guest.

**Resume failed.** Essplode shows an alert offering **Discard Suspended State**.
Discarding deletes `suspend.sfs` so the machine can start normally from its
disk; unsaved work in memory is lost.

**No sound.** Check that **Sound** is on in **Settings → General**, and that
**Devices → Mute Sound** is unchecked in the guest window. For recording, turn
on **Microphone** in **Settings → General** and allow Essplode under **System
Settings → Privacy & Security → Microphone** (on Haiku, also install or update
the guest tools).

**Disk space.** Virtual disks grow as the guest fills them, and snapshots share
blocks with the disk until either changes. Delete snapshots you no longer need
to free space.

**Stuck machine.** Choose **More → Turn Off** or **More → Force Stop** as a
last resort. Unsaved work in the guest is lost.

## Things to know

- **Windows 11 requirements are bypassed, not faked.** Essplode does not emulate
  a TPM or Secure Boot.
- **Test signing.** On Windows, the graphics driver is test-signed, so Windows
  shows a "Test Mode" text on the desktop. In Windows 10 and 11, **Hide Test Mode
  Text** on the tools disc hides it.
- **Shared folders are live.** The guest has full read and write access to any
  folder you share while the machine runs.
- **No bridged networking.** Port forwarding works for `127.0.0.1`
  host ports (up to 16 rules).
- **Snapshots are not backups.** They share one physical disk with the
  machine. Export a portable VM backup to another physical disk.

## Going further

- [Control commands](CONTROL.md) — commands the emulator accepts on its control
  channel (`shot`, `key`, `cd insert`, …).
- [Suspend and resume](SUSPEND.md) — how emulator checkpoints work and why
  resume can refuse.
- [Windows compatibility](COMPAT.md) — which programs and games have been
  tried, and how they fare.
- [The 3D driver](3d.md) — how graphics work.
