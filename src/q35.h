// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "pc.h"
#include "snap.h"
#define Q35_ECAM 0xe0000000u // where this firmware puts it
#define Q35_FB 0x8000000u     // the display's memory: room for four pictures of 3840x2160 (drv/sfgpu.h says what is where)
#define Q35_FB_OLD 0x4000000u // on a legacy BIOS (Windows XP), and in machines suspended when it was this much
#define Q35_VARS_SIZE 540672 // edk2-i386 vars for the x86_64 code image (3,651,632 + this = the 4 MiB flash); a missing or empty -v file is made this big, erased (0xff)
typedef struct {
    const char *code, *vars, *disk, *cd, *disk2, *disk3; // firmware, its variables (written to), images; disk2/disk3: extra disks (DISK2=/DISK3= if unset)
    u64 high;                            // RAM above 4 GiB
    int audio, mic, net, gpu;
    const char *vgabios;                 // -b: code is a legacy BIOS, and this its option ROM for the display
} Q35;
typedef struct { u8 *p; int w, h, pitch; u64 seq, flush_ns; } Screen; // 32 bits a pixel, BGRX
void q35_init(CPU *c, const Q35 *m);
int q35_mmio_fast(CPU *c, u64 pa, u64 *v, int n, int wr);
void q35_save(Snap *s);
void q35_load(Snap *s);
int q35_has_xhci(void);
int q35_has_uhci(void);
int q35_has_vgpu(void);
void q35_poll(void);
typedef struct { int x, y, w, h; u32 serial; const u8 *p; int premult, hx, hy; } Pointer; // BGRA: straight alpha from our Windows driver, premultiplied (premult) from virtio-gpu
int q35_pointer(Pointer *p);           // 0: none, or the guest draws it
int q35_screen(Screen *s);             // 0: the display is off
void q35_key(int code, int down);
void q35_native(int w, int h, int pct); // the window's size, for our Windows driver; pct: 200 when it is in the pixels of a Retina screen
int q35_native_due(void);      // once after our driver starts: ask again, since the largest size depends on the driver
int q35_follows(void);          // our driver follows that size
u32 q35_hz(void);               // refresh rate from HZ (default 60)
void q35_display_tick(u64 at, u64 period); // the Mac's display: its last refresh and its period in ns; the guest's refresh follows it
void q35_mouse(int dx, int dy, int wheel, int buttons);
int q35_cd(const char *path);  // first CD drive, NULL ejects; returns an errno value or zero
int q35_cd2(const char *path); // second CD drive (port 2), NULL ejects; returns an errno value or zero
int q35_cd3(const char *path); // port 5
int q35_cd4(const char *path); // port 6
u64 q35_disk_read_bytes(void); // completed guest data including optical reads
u64 q35_disk_write_bytes(void);
int q35_link(int up); // cable: 0 down, 1 up, -1 query; returns the link state
char *q35_cd_path(void);      // malloc'd: the first CD drive's image path, or NULL when empty
int q35_audio(void);          // the HDA device is present
int q35_network(void);        // the NIC device is present
int q35_tablet(void);
const char *q35_pointer_route(void); // "tools", "tablet", or "relative"
void q35_window_mouse(int x, int y, int wheel, int buttons);
void q35_point(int x, int y); // steer Windows' pointer (top left of its picture) to x, y in screen pixels; -1: stop
void q35_stats(void);
void machine_suspend(const char *path);
u64 q35_trim_bytes(void); // bytes the guest's TRIM commands punched out of the disk images so far
int q35_flush(void); // F_FULLFSYNC (else fsync) the disk images and the firmware vars; clean stops and FLUSH CACHE only
void q35_reset(void);                   // power-on state, but for the variables and the disks
void window_run(int gpu, int retina);   // the main thread's loop (window.m); retina: ask Windows for points x backingScaleFactor
void window_away(void);                 // the window's way out, before the process ends (window.m)
void control_loop(CPU *c);              // commands on stdin (control.c)
