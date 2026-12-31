# Experimental serial monitor (not full USB passthrough)

This isolated prototype adds an opt-in third 16550 UART to the UEFI guest.
COM1 remains the console and COM2 remains the Guest Tools channel. COM3
is a receive-only monitor at a fixed host 115200 baud, 8N1. Guest writes
and modem-control signals are not forwarded to the physical device.
No device is opened by default. A host USB serial callout device must be
explicitly selected. The engine requires an exclusive open and reports
errors without trying to bypass the OS. Disconnect stops the host input;
there is no automatic reconnect. Suspend/restore is unavailable with this
experimental monitor to avoid restoring an external stream.

## Evidence and limits

- Device tests exercise a synthetic input pipe, UART loopback, and isolation
  from the two existing UARTs. AML tests cover the optional COM3 device.
- A disposable Windows 11 x64 VM on a MacBook Air M5 booted with a physical
  ESP32-S3 USB JTAG/Serial port opened read-only by the engine. PowerShell
  listed COM1, COM2, COM3 and opened COM3 at 115200; no bytes were available
  from the idle device. No data or firmware was sent to the device.
- This verifies enumeration and opening, not real payload reception from
  the board, bidirectional serial communication, flashing, or arbitrary USB
  passthrough. GUI selection, line settings, and physical loopback need
  separate development and verification before a production PR.
