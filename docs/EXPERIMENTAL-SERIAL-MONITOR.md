# Experimental serial port (not raw USB passthrough)

A fresh UEFI machine can opt in to an additional 16550 UART. COM1 remains
its console; COM2 remains the Guest Tools channel. COM3 can be used as an
input-only monitor or a bidirectional stream. There is no device by default.
The GUI's More > Start with Serial Port… chooser permits one USB serial
callout device for that boot only; no selection is saved or reconnected.
A physical device is opened exclusively and errors are reported without
privilege escalation by the application. Guest writes and DTR/RTS changes
may affect the selected external device. Suspend/restore is unavailable
for the connection; the original VM and firmware are not changed by a test.

The bidirectional mode queues at most 16 KiB, uses nonblocking I/O and
reports disconnection rather than silently accepting a full queue. Guest
16550 divisor and line settings are applied to the host tty where supported.
Modem control is attempted on supported host drivers; unsupported DTR/RTS
is reported in the VM log. The supported USB callout name filter is not
exhaustive. There is no promise of automatic hardware flow control, break,
USB vendor commands or firmware update compatibility.

## Evidence and limits

- Device tests exercise a synthetic input pipe, UART loopback, isolation
  from the two existing UARTs and bidirectional socketpair data (including
  FIFO and non-FIFO writes). AML tests cover the optional COM3 device.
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
- The general app test initially could not find host firmware. A staged
  official firmware fixture progressed to the shared-screen check, which
  the sandbox denied. Do not claim a fully green app suite from this run.
- Real physical bidirectional data, baud/line settings, DTR/RTS and
  disconnect behaviour need hardware-loopback validation before claiming
  support for USB UART devices or opening an upstream production PR.
