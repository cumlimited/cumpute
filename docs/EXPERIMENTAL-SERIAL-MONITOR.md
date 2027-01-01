# Experimental serial port (not raw USB passthrough)

A fresh UEFI machine can opt in to an additional 16550 UART. COM1 remains
its console; COM2 remains the Guest Tools channel. COM3 can be used as an
input-only monitor or a bidirectional stream. There is no device by default.
The GUI's More > Start with Serial Port… chooser permits one USB serial
callout device for that boot only; no selection is saved or reconnected.
The bridge uses an advisory lock to reject another cooperating session and
requests tty exclusivity to prevent subsequent opens. Close other serial tools
before connecting: an already-open, non-cooperating application cannot be
excluded. Errors are reported without privilege escalation. Guest writes and DTR/RTS changes
may affect the selected external device. Suspend/restore is unavailable
for the connection; the original VM and firmware are not changed by a test.

The bidirectional mode queues at most 16 KiB, uses nonblocking I/O and
reports disconnection rather than silently accepting a full queue. All host
tty calls run on a dedicated worker thread, outside the VM's device lock, so
a stalled adapter or USB driver cannot freeze the guest. Each host call
checks a session counter after it returns, so a guest reset or disconnect
while a call is in flight discards the stale result instead of corrupting the
new session's queue. Guest 16550 divisor
and line settings are applied to the host tty where supported.
Changes wait behind earlier queued bytes and for the host driver to report an
empty output queue; if the driver cannot report this, the bridge disconnects
rather than changing settings while output may still be pending. A newer
setting made while an earlier change is being applied is queued rather than
overwriting the in-flight one. This is not
an independent measurement of physical transmission timing. The initial tty
configuration is 115200 8N1 with hardware flow control disabled. Local UART
loopback discards host input (including bytes from a read already under way)
and reapplies guest line settings on exit.
The serial session is recorded in the machine's pid file, so a reopened
Essplode still skips suspend-on-quit for that machine.
Modem control is attempted on supported host drivers; unsupported DTR/RTS
is reported in the VM log. The supported USB callout name filter is not
exhaustive. There is no promise of automatic hardware flow control, break,
USB vendor commands or firmware update compatibility.

## Evidence and limits

- Device tests exercise a synthetic input pipe, UART loopback, isolation
  from the two existing UARTs and bidirectional socketpair data (including
  FIFO and non-FIFO writes). Additional socketpair and host pseudo-terminal
  regressions cover loopback input isolation, advisory contention, inherited
  stop bits, and byte ordering across a line-setting change. A threaded
  socketpair test exercises the worker wakeup, receive and disconnect paths
  with real waits. These do not measure physical baud timing or USB adapter
  driver behavior. AML tests cover the optional COM3 device.
- Both current and classic frontends build. The current native UI was
  opened against an isolated placeholder VM: More > Start with Serial
  Port… opened the one-time chooser, default No device; Cancel left it
  stopped. No real port was selected from that preview.
- A disposable Windows 11 x64 VM on a MacBook Air M5 booted with a physical
  ESP32-S3 USB JTAG/Serial port opened **read-only** by the prior prototype.
  PowerShell listed COM1, COM2, COM3 and opened COM3 at 115200; no bytes
  were available from the idle device. No data or firmware was sent.
- A separate disposable Windows 11 x64 VM used the current COM3 engine with
  an explicitly test-only inherited local socketpair instead of a physical
  serial device. PowerShell sent ESSPLODE_TEST_123 + LF, the host recorded
  the exact 18 bytes and sent ESSPLODE_REPLY_456 + LF, and PowerShell read
  ESSPLODE_REPLY_456. The original VM's disk and vars metadata were unchanged.
- Physical CH343 (USB Single Serial, 1a86:55d3) with only TXD and RXD
  jumpered: direct macOS loopback at 115200 passed. With the unmodified
  branch engine and a disposable Windows 11 x64 VM, the guest opened
  COM3 at 115200 and at 9600, wrote and read an identical text line at
  each setting, and compared a 512-byte binary sequence at 9600:
  `Bytes=512; Match=True`. This verifies the actual two-way path
  through the physical adapter. Actual line timing, other settings
  and DTR/RTS voltages were not independently measured. No device
  firmware was modified.
- Physical CH343 hot-unplug with COM3 open and idle, after a successful
  text loopback at 115200: the host reported `serial COM3: input disconnected`;
  the Windows virtual port remained open, CTS changed from true to false,
  a read ended in the configured timeout, and closing COM3 returned true.
  The VM remained responsive and shut down cleanly. The original VM's disk
  and vars metadata were unchanged. Replug was not tested; no automatic
  reconnection is intended.
- The general app test initially could not find host firmware. A staged
  official firmware fixture progressed to the shared-screen check, which
  the sandbox denied. Do not claim a fully green app suite from this run.
- Other USB UART models, independent measurement of physical line settings and modem signals, Linux guest behaviour, and replug need additional validation. A CH343 loopback is not a firmware-update test or proof of arbitrary USB passthrough.
