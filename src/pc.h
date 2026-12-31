// SPDX-License-Identifier: GPL-3.0-only
// The PC around the CPU: interrupt controllers, timers, serial port, real-time clock, power management.
// Everything runs on the cores' threads, under pc_lock except each core's local APIC; other threads only call pc_kick and
// pc_serial_in.
#pragma once
#include "cpu.h"
#include "snap.h"
void pc_init(CPU *c);
void pc_others_on(void);                              // the other cores' APICs, once they exist
void pc_power_on(void);                                // the state after a reset
int pc_mmio_fast(CPU *c, u64 pa, u64 *v, int n, int wr);
int pc_mmio(CPU *c, u64 pa, void *b, int n, int wr); // 0: nothing there
int pc_io(CPU *c, u32 port, int n, int wr, u64 *v);   // 0: nothing there
void pc_run(CPU *c, int interp);                       // until the machine stops
void pc_irq(int gsi, int level);                       // an ISA or PCI interrupt line
void pc_kick(void);
extern u64 pc_dev_due; // host_ns when pc_poll wants to run next without a kick, 0 for never
void pc_limit_due(int k, u64 t);                       // wake core k at t for the CPU limit
void pc_lock(void); // the devices
void pc_unlock(void);
int pc_trylock(void); // non-blocking, keeps core.run set (for mmio_fast)
void pc_tryunlock(void);
void pc_serial_stats(void);
void pc_serial_in(const u8 *s, int n);
extern int pc_serial3_enabled; // optional read-only serial monitor
int pc_serial3_set_fd(int fd, int transmit); // takes ownership on success; -1 disables; CPUs must be stopped
int pc_serial2_in(const u8 *s, int n);                  // COM2, to the guest; waits for ring space: the guest thread only
void pc_msi(u64 addr, u32 data);
void pc_cmos(int r, int v);
extern int pc_rtc_local;                               // the clock chip has the Mac's local time, not UTC
void pc_reset(void);                                   // the machine starts again
extern int pc_resets;                                  // set by pc_reset
extern int pc_hpet;                                   // HPET=1: the HPET at 0xfed00000 exists (off by default)
extern void (*pc_poll)(void);                          // before each look at the interrupts
void pc_show(void);                                    // the I/O APIC, for debugging
void pc_stop(int code);                                // power off
void pc_power_button(void);                            // asks the guest to shut down (ACPI)
void pc_sleep_button(void);                            // asks the guest to sleep; our driver's setup makes Windows hibernate
// pc_code 4: the guest hibernated (ACPI S4)
extern int pc_stopping;                               // every core leaves pc_run
extern int pc_code;                                    // -1 until pc_stop
void pc_save(Snap *s);                                 // suspend: every device register, FIFO and timer below
void pc_load(Snap *s);                                 // suspend: put them back, timers rebased to the load instant
