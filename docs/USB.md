# USB passthrough on macOS

Experimental, off by default. In the app it is **USB and game controllers** in a machine's Sharing settings; from the command
line set `XHCI=1` in the emulator's environment **before startup**. This adds an xHCI controller, which Windows 8 and later,
Linux and Haiku have drivers for. No device is selected automatically, and one Mac device can be passed through at a time.
The controller and the host worker have headless tests; few real devices have been tried.

For absolute input without guest tools, the virtual HID tablet is on by
default whenever xHCI is enabled (`XHCI=1`), occupying root port 1 alongside
passthrough on port 2 (USB 2.0) or port 3 (USB 3.0). Set `SF_TABLET=0` to turn
the virtual tablet off. `SF_TABLET=1` alone also enables xHCI and the tablet
unless `XHCI=0` is set. See [DESIGN-NOTES.md](DESIGN-NOTES.md).

## Game controllers

With xHCI on, the Mac's game controllers (cable or Bluetooth) appear in the guest as wired Xbox 360 controllers, up to
four, on root ports 5 to 8. This is not passthrough: `src/pad.m` reads them with the GameController framework, macOS keeps
the devices, and no permission is needed. Windows 8 and later, Linux and Haiku have the driver. `SF_PADS=0` turns them off.

Windows 7 and Vista have no driver for xHCI. For them `UHCI=1` (which the app sets instead of `XHCI=1`) adds two of Intel's old
UHCI controllers, PCI 00:1d.0 and 00:1a.0 with two ports each, that carry the four game controllers and nothing else: no
passthrough and no tablet. `src/uhci.c` runs the guest's frame list from `q35_poll`, each millisecond while a transfer is going on
and every 4 to 16 ms otherwise. `build/check_uhci` drives it as a guest's driver would.

macOS can list one controller twice, for its cable and for Bluetooth. `src/pads.h` decides which is which: the first is
plugged in at once, others when a button is pressed. Input goes to the machine whose window is in front. Vibration is
accepted and ignored. A machine suspended by a build without these ports gets them at its next start.

## Select a device in the running machine

After enabling **USB and game controllers** and starting the machine, open its
**Devices → USB Devices** menu. Select a device by name or choose **No device**.
The active selection has a checkmark; changing it requires confirmation and
releases the previous device before connecting the next. Names show VID:PID; identical devices also show the port.
The selector verifies the exact current IORegistry service; if the device was
unplugged or changed into a bootloader, reopen the menu and explicitly choose
the new device. Failures are shown in the guest window; open and capture failures are also written
to the emulator log. Disconnect only after the guest has finished any operation, especially
firmware updates, and safely removed storage. macOS-owned devices may not open.
External hubs and devices of unknown link speed are shown as **Not supported**
and cannot be selected. Internal or non-removable devices stay hidden. A
**macOS driver** label is a read-only hint, not a compatibility guarantee;
a matched driver may prevent the guest from opening its interfaces. If the
guest's USB configuration request fails, the selected device is labeled
**USB setup failed** until the guest configures it successfully or it is released.
There is no automatic capture, reconnect or change to the single-device limit.

## Use the control FIFO

Send one command per line to the machine's control FIFO. Results and errors
go to the emulator's stderr log. These example selectors are fictitious.

    usb list
    usb attach 1234:5678
    usb detach 02100000
    usb attach 02100000

`usb list` prints the hexadecimal location, VID:PID, product name when
available, and an attachment or internal/hub marker. Listing does not
open the devices. A VID:PID must identify exactly one device. Use the
location to distinguish identical products. The ID in the successful
attach message is the location, including when selected by VID:PID.
`usb detach ID` checks that location. A physical unplug disconnects the
guest port. List again after a replug and explicitly reattach. Locations
can change or be reused by a different device.

**The guest gets raw read and write access.** Only attach a disposable
external device you have positively identified. Do not use the Mac's input
devices, devices with sensitive data, or mounted storage. Unmount all Mac
volumes first and safely remove media in Windows before detaching.
There is no storage write filter. Surprise removal can corrupt data.
The host rejects hubs and devices marked built-in or non-removable in the
registry. Those properties cannot reliably identify every internal device.

## Ownership and signing

The default path asks IOUSBHostDevice for an ordinary exclusive open.
macOS or another process may already own the device. A failed open leaves
the guest disconnected. Even a successful open can be followed by an
interface claim or configuration failure. Check the log and detach if so.

`USB_CAPTURE=1` explicitly opts into Apple's device capture path. This can
disconnect existing Mac drivers and clients, including those on other
interfaces of a composite device. The worker calls `IOServiceAuthorize`
with `kIOServiceInteractionAllowed` (macOS may prompt), then opens the
authorized service with `IOUSBHostObjectInitOptionsDeviceCapture`.
For a non-root process this requires **com.apple.vm.device-access** on
the executable opening the service and successful authorization. The
stock ad-hoc build signs with only the hypervisor entitlement. Arrange
appropriate signing and provisioning for the emulator child before using
capture. App Sandbox USB access (`com.apple.security.device.usb`) is
separate and does not grant capture. No privilege escalation, driver
installation or automatic capture fallback is attempted.

On explicit detach and normal process exit the worker destroys interfaces
and the device. Apple's SDK documents reset and driver rematching on
destroy of a captured device. Whether a given device needs replugging or
remounting still needs a hardware test. See the installed SDK's
`IOUSBHostDefinitions.h` (initialization and destroy options),
`IOUSBHostObject.h`, `IOUSBHostDevice.h`, `IOUSBHostInterface.h`,
`IOUSBHostPipe.h` and IOKit's `IOKitLib.h` (IOServiceAuthorize).

## Implementation and limits

- `src/q35.c` exposes PCI 00:14.0, 5346:0001, class 0c0330, a 16 KiB
  memory BAR, one MSI vector and routed INTx. The default PCI layout is
  unchanged. `XHCI_LOG=1` enables controller diagnostics.
- `src/xhci.c` implements xHCI 1.0 with 32-byte contexts, 64-bit DMA,
  16 slot IDs, one interrupter, up to 16 event ring segments and four
  logical ports. The virtual HID tablet uses port 1 (full speed) when enabled;
  the selected passthrough device uses port 2 at low/full/high speed or port 3
  at SuperSpeed. Faster links are represented as SuperSpeed.
  Port resets are virtual. There is no physical bus reset on guest reset.
- Commands cover slot allocation, addressing including BSR, configuration,
  evaluation, endpoint stop/reset, dequeue changes and device reset.
  Control, bulk and interrupt transfers use linked rings, cycle bits,
  chained buffers, immediate OUT data and Event Data. A transfer is limited
  to 128 non-link TRBs, 64 KiB per buffer and 1 MiB total. One request
  per endpoint can be active. Cancellation also counts toward the limit
  of 64 outstanding requests until the worker returns the buffer.
- The controller copies OUT bytes and snapshots IN destinations under
  the device lock. `src/usbhost.m` serializes ownership and configuration
  on a dispatch queue. Control and pipe I/O use asynchronous framework
  requests. Interrupt reads can wait indefinitely, other pipe operations
  time out after 30 seconds and control I/O after 5 seconds. A completion
  queues copied data and kicks core 0. Only the controller touches guest
  memory, using page-wise JIT-aware writes. Connection generations and
  per-endpoint tokens invalidate stale work after detach or cancellation.
- The guest address is virtual. SET_CONFIGURATION uses
  `configureWithValue:matchInterfaces:NO:error:` and opens the resulting
  interface services. SET_INTERFACE reselects the alternate setting and
  invalidates cached pipes. Endpoint CLEAR_FEATURE(HALT) uses clearStall.
  Remaining requests go to the device or endpoint pipe. A guest still
  needs the appropriate class or vendor driver.
- No isochronous transfers, streams/UAS, external guest hubs, MSI-X,
  real interrupt moderation, full power management or save/restore.
  Ring processing is bounded. An event ring overrun halts the controller
  instead of overwriting unread events. This is a subset of xHCI, with
  simplified command error handling, timing and endpoint recovery.

## Verification

`make test` requires no USB hardware or Windows image.

- `check_dev` drives PCI configuration, BAR sizing and decode, disabled
  discovery, command completions and repeated MSI delivery through Q35.
- `check_xhci` enumerates a synthetic composite HID tablet and bulk
  loopback device through guest memory and MMIO. It checks descriptor and
  control transfers, interrupt reports, fragmented bulk IN/OUT, Event Data,
  short packets, stall recovery, ring links and wrap, segmented events,
  polling, invalid DMA, cancellation, unplug/replug and reset.
- `check_usbhost` runs the real dispatch and completion code with
  Objective-C stand-ins. It covers short reads, stall mapping, asynchronous
  abort, late callbacks, ID checks, detach and buffer ownership.

Before rollout, use a disposable test VM and a sacrificial external device.
Check firmware handoff, Windows controller and hub driver status, ordinary
open and authorized capture independently, configuration and class driver
binding, interrupt input and bidirectional bulk checksums, removal during
I/O, reset/re-enumeration, second-process contention and Mac reclamation on
detach and exit. Run the full checklist in `tools/check/` with XHCI off and on.
