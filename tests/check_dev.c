// SPDX-License-Identifier: GPL-3.0-only
// make build/check_dev && build/check_dev
#include <sys/socket.h>
#include <sys/file.h>
#include <poll.h>
#include <termios.h>
#include <util.h>
#include "../src/hda.h"
#include "../src/pc.h"
#include "../src/q35.h"
#include "../src/acpi.h"
#include "../src/battery.h"
#include "../src/net.h"
#include "../src/xhci.h"
#include "../src/usb.h"
#include "../src/vgpu.h"
#include "../src/gpu.h"
#include "../src/guest.h"
#include "../src/vp.h"
#include "../src/snap.h"
#include "../src/suspend.h"
#include "../drv/sfgpu.h"
u64 prof_wake_max, prof_wake_ns, prof_wakes;
void net_init(CPU *c, u8 *pci, int gsi) {}
void net_reset(void) {}
int net_link(int up) { (void)up; return 0; }
void net_config(void) {}
int net_82573(void) { return 0; }
void net_poll(void) {}
int net_mmio(int bar, u32 r, void *b, int n, int write) { return 0; }
static int net_fast_hits;
int net_mmio_fast(int bar, u32 r, u64 *v, int n, int write) {
    (void)r; (void)n;
    if (bar == 0 || bar == 3) {
        net_fast_hits++;
        if (!write) *v = 0x5a5a0000u | (u32)bar;
        return 1;
    }
    return 0;
}
u32 net_io(u32 off, int write, u32 v) { return 0; }
void gpu_reset(CPU *c, int pci) {}
void gpu_poll(void) {}
void render_init(CPU *c) { (void)c; }
void render_reg(u32 o, u32 v) { (void)o, (void)v; }
void render_screen(u8 *p, u32 w, u32 h, u32 k) { (void)p, (void)w, (void)h, (void)k; }
void render_vsync(void) {}
int render_irq(void) { return 0; }
void render_stats(void) {}
int gpu_pending(void) { return 0; }
void gpu_mmio(u32 off, void *b, int n, int wr, int master) {}
#include <mach/mach_time.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOW_RAM (64ull << 20)
#define HIGH_RAM (64ull << 20)
#define READ_LBA 0x10000000ull
#define WRITE_LBA 0x10000020ull
#define DISK_SECTORS 0x10000040ull
#define DISK2_SECTORS 0x400080ull
#define DISK3_SECTORS 0x80040ull
#define EXTRA_LBA 0x3000ull
#define CD_BLOCKS 48
static int linux_devices;

static CPU c;
CPU *cpus[MAXCPU];
int ncpu = 1;
void (*mmu_on_write)(CPU *, u64, int);
void (*mmu_written)(void);
static u64 now_ns = 1000000000ull;
u64 host_ns(void) { return now_ns; }
void hv_map(CPU *a, u64 pa, u64 size, int kind) { (void)a, (void)pa, (void)size, (void)kind; }
void jit_in(void) {}
void jit_out(void) {}
void jit_poll(CPU *a) { (void)a; }
void jit_remap(void) {}
void jit_run(CPU *a) { a->halted = 2; }
void jit_stats(void) {}
int interp_step(CPU *a) { a->halted = 2; return 1; }
static int resets_seen[MAXCPU];
void cpu_reset_real(CPU *a) {
    if (a->id >= 0 && a->id < MAXCPU)
        resets_seen[a->id]++;
}
static int last_vec, excs;
void cpu_exception(CPU *a, int vec, int err) {
    (void)err;
    last_vec = vec, excs++, a->halted = 2;
}
int hda_xp, hda_mic, hda_vista;
void hda_reset(CPU *a) { (void)a; }
void hda_mmio(u32 off, void *b, int n, int wr) { (void)off, (void)b, (void)n, (void)wr; }
void hda_poll(void) {}
void audio_start(void) {}

static u8 *ram;
static char paths[6][64];
static int disk_fd = -1, cd_fd = -1, disk2_fd = -1, disk3_fd = -1;
static int fails, checks, knowns, fixed;

static void cleanup(void) {
    if (disk_fd >= 0)
        close(disk_fd);
    if (cd_fd >= 0)
        close(cd_fd);
    if (disk2_fd >= 0)
        close(disk2_fd);
    if (disk3_fd >= 0)
        close(disk3_fd);
    for (int k = 0; k < 6; k++)
        if (paths[k][0])
            unlink(paths[k]);
}
static void check(const char *name, int ok) {
    checks++;
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        fails++;
    }
}
static void eq(const char *name, u64 got, u64 want) {
    checks++;
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %llx want %llx\n", name, (unsigned long long)got, (unsigned long long)want);
        fails++;
    }
}
static void must(const char *name, const char *spec, int ok) {
    checks++;
    if (!ok)
        printf("WRONG %s (%s)\n", name, spec), fails++;
}
static void known(const char *name, const char *spec, int ok) {
    checks++;
    if (ok) {
        printf("KNOWN-FIXED %s (%s)\n", name, spec);
        fixed++;
    } else {
        printf("KNOWN %s (%s)\n", name, spec);
        knowns++;
    }
}

static void make_temp(int k, const char *tag, int *fd) {
    snprintf(paths[k], sizeof paths[k], "build/dev_%s_XXXXXX", tag);
    int x = mkstemp(paths[k]);
    if (x < 0) {
        perror("mkstemp");
        exit(2);
    }
    if (fd)
        *fd = x;
    else
        close(x);
}
static void put16le(void *p, u16 v) { memcpy(p, &v, 2); }
static void put32le(void *p, u32 v) { memcpy(p, &v, 4); }
static void put64le(void *p, u64 v) { memcpy(p, &v, 8); }
static u32 get32le(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 get64le(const void *p) { u64 v; memcpy(&v, p, 8); return v; }
static u16 get16le(const void *p) { u16 v; memcpy(&v, p, 2); return v; }
static void put32be(void *p, u32 v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }
static u32 get32be(const void *p) { return __builtin_bswap32(get32le(p)); }
static void put64be(void *p, u64 v) { v = __builtin_bswap64(v); memcpy(p, &v, 8); }

static int mmio_rd(u64 pa, void *b, int n) { return c.mmio(&c, pa, b, n, 0); }
static int mmio_wr(u64 pa, const void *b, int n) { return c.mmio(&c, pa, (void *)b, n, 1); }
static u32 mr32(u64 pa) {
    u32 v = 0;
    mmio_rd(pa, &v, 4);
    return v;
}
static void mw32(u64 pa, u32 v) { mmio_wr(pa, &v, 4); }
static void mw64(u64 pa, u64 v) { mmio_wr(pa, &v, 8); }
static u16 mr16(u64 pa) {
    u16 v = 0;
    mmio_rd(pa, &v, 2);
    return v;
}
static void mw16(u64 pa, u16 v) { mmio_wr(pa, &v, 2); }
static u8 mr8(u64 pa) {
    u8 v = 0;
    mmio_rd(pa, &v, 1);
    return v;
}
static void mw8(u64 pa, u8 v) { mmio_wr(pa, &v, 1); }
static u64 io_in(u32 port, int n) { return c.io(&c, port, n, 0, 0); }
static void io_out(u32 port, int n, u64 v) { c.io(&c, port, n, 1, v); }

static void run_cpu(void) {
    c.irq = 0;
    c.halted = 0;
    last_vec = -1;
    pc_run(&c, 0);
}
static void irq_line(int gsi, int level) {
    pc_lock();
    pc_irq(gsi, level);
    pc_unlock();
}
static u32 apic_r(u32 off) {
    u32 v = 0;
    pc_mmio(&c, 0xfee00000ull + off, &v, 4, 0);
    return v;
}
static void apic_w(u32 off, u32 v) { pc_mmio(&c, 0xfee00000ull + off, &v, 4, 1); }
static int apic_irr(int vec) { return apic_r(0x200 + (vec >> 5) * 16) >> (vec & 31) & 1; }
static int apic_isr(int vec) { return apic_r(0x100 + (vec >> 5) * 16) >> (vec & 31) & 1; }
static int apic_tmr(int vec) { return apic_r(0x180 + (vec >> 5) * 16) >> (vec & 31) & 1; }
static void apic_eoi(void) { apic_w(0xb0, 0); }
static void apic_on(void) { apic_w(0xf0, 0x1ff); }
static u32 apic_rc(CPU *x, u32 off) {
    u32 v = 0;
    pc_mmio(x, 0xfee00000ull + off, &v, 4, 0);
    return v;
}
static void apic_wc(CPU *x, u32 off, u32 v) { pc_mmio(x, 0xfee00000ull + off, &v, 4, 1); }
static int apic_irrc(CPU *x, int vec) { return apic_rc(x, 0x200 + (vec >> 5) * 16) >> (vec & 31) & 1; }
static int apic_isrc(CPU *x, int vec) { return apic_rc(x, 0x100 + (vec >> 5) * 16) >> (vec & 31) & 1; }
static void apic_eoic(CPU *x) { apic_wc(x, 0xb0, 0); }
static void apic_onc(CPU *x) { apic_wc(x, 0xf0, 0x1ff); }
static CPU mcpu[MAXCPU];
static void run_core(CPU *x) {
    x->irq = 0;
    x->halted = 0;
    last_vec = -1;
    pc_run(x, 0);
}
static void mc_reset(void) {
    for (int k = 0; k < 4; k++) {
        CPU *x = k ? &mcpu[k] : &c;
        if (k)
            memset(x, 0, sizeof *x);
        x->ram = ram, x->ramsize = LOW_RAM, x->id = k, x->sfl = IF, x->tscadj = 0;
        cpus[k] = x;
    }
    ncpu = 4;
    pc_power_on();
    for (int k = 0; k < 4; k++) {
        cpus[k]->sfl = IF, cpus[k]->cr8 = 0;
        apic_onc(cpus[k]);
    }
}
static void mc_boot_aps(void) {
    apic_wc(&c, 0x310, 0);
    apic_wc(&c, 0x300, (3u << 18) | (6u << 8)); // SIPI all excluding self, vector 0
    for (int k = 1; k < 4; k++) {
        cpus[k]->halted = 0, cpus[k]->irq = 0;
        pc_run(cpus[k], 0);
    }
}
static void mc_end(void) {
    pc_power_on();
    ncpu = 1;
    for (int k = 1; k < 4; k++)
        cpus[k] = 0;
    c.sfl = IF;
}

#define IOAPIC 0xfec00000ull
static void ioapic_sel(u32 r) { u32 v = r; pc_mmio(&c, IOAPIC, &v, 4, 1); }
static u32 ioapic_r(u32 r) {
    u32 v = 0;
    ioapic_sel(r);
    pc_mmio(&c, IOAPIC + 0x10, &v, 4, 0);
    return v;
}
static void ioapic_w(u32 r, u32 v) {
    ioapic_sel(r);
    pc_mmio(&c, IOAPIC + 0x10, &v, 4, 1);
}
static void ioapic_entry(int pin, u32 lo, u32 hi) {
    ioapic_w(0x10 + 2 * pin, lo);
    ioapic_w(0x11 + 2 * pin, hi);
}
static void ioapic_eoi_w(u32 vec) { u32 v = vec; pc_mmio(&c, IOAPIC + 0x40, &v, 4, 1); }
static void ioapic_test_reset(void) { pc_power_on(); c.sfl = IF; apic_on(); }

/* ---- PCI ---- */
static void pci_addr(int bus, int devfn, int reg) {
    io_out(0xcf8, 4, 0x80000000u | (u32)bus << 16 | (u32)devfn << 8 | (reg & 0xfc));
}
static u32 pci_r(int bus, int devfn, int reg, int n) {
    pci_addr(bus, devfn, reg);
    return (u32)io_in(0xcfc + (reg & 3), n);
}
static void pci_w(int bus, int devfn, int reg, int n, u32 v) {
    pci_addr(bus, devfn, reg);
    io_out(0xcfc + (reg & 3), n, v);
}
static u32 ecam_r(int bus, int devfn, int reg) {
    return mr32(0xe0000000ull | (u32)bus << 20 | (u32)devfn << 12 | (u32)reg);
}
static void ecam_w(int bus, int devfn, int reg, u32 v) {
    mw32(0xe0000000ull | (u32)bus << 20 | (u32)devfn << 12 | (u32)reg, v);
}

static void test_pci(void) {
    eq("pci-host-id", pci_r(0, 0, 0, 4), 0x29c08086);
    eq("pci-vga-id", pci_r(0, 0x08, 0, 4), 0x11111234);
    eq("pci-lpc-id", pci_r(0, 0xf8, 0, 4), 0x29188086);
    eq("pci-sata-id", pci_r(0, 0xfa, 0, 4), 0x29228086);
    if (linux_devices) {
        eq("e1000e-id", pci_r(0, 0x18, 0, 4), 0x10d38086);
        eq("e1000e-class", pci_r(0, 0x18, 8, 4) >> 8, 0x020000);
        eq("e1000e-msix", pci_r(0, 0x18, 0xa0, 1), 0x11);
        eq("hda-id", pci_r(0, 0xd8, 0, 4), 0x293e8086);
        eq("hda-class", pci_r(0, 0xd8, 8, 4) >> 8, 0x040300);
        for (int i = 0; i < 4; i++) {
            int dev = i == 3 ? 0xd8 : 0x18, reg = (int[]){0x10, 0x18, 0x1c, 0x10}[i];
            pci_w(0, dev, reg, 4, ~0u);
            eq("linux-bar", pci_r(0, dev, reg, 4), ((u32[]){0xfffe0000, 0xffffffe1, 0xffffc000, 0xffffc000})[i]);
            pci_w(0, dev, reg, 4, 0);
        }
    } else {
        eq("pci-hda-absent", pci_r(0, 0xd8, 0, 4), 0xffffffff);
        eq("pci-net-absent", pci_r(0, 0x18, 0, 4), 0xffffffff);
    }
    eq("pci-dev2-absent", pci_r(0, 0x10, 0, 4), 0xffffffff);
    eq("pci-bus1-absent", pci_r(1, 0, 0, 4), 0xffffffff);
    eq("pci-vga-class", pci_r(0, 0x08, 8, 4), 0x03000002);
    eq("pci-sata-class", pci_r(0, 0xfa, 8, 4), 0x01060102);
    eq("pci-sata-sub", pci_r(0, 0xfa, 0x2c, 4), 0x11001af4);
    eq("pci-lpc-header", pci_r(0, 0xf8, 0x0e, 1), 0x80);
    eq("pci-sata-pin", pci_r(0, 0xfa, 0x3d, 1), 1);

    // Config mechanism #1: disabled reads are all ones.
    io_out(0xcf8, 4, 0);
    check("pci-cfg-disabled", io_in(0xcfc, 4) == ~0ull);

    // BAR sizing.
    pci_w(0, 0x08, 0x10, 4, 0xffffffff);
    eq("pci-vga-bar0-size", pci_r(0, 0x08, 0x10, 4), (uint32_t)-Q35_FB | 8);
    pci_w(0, 0x08, 0x18, 4, 0xffffffff);
    eq("pci-vga-bar2-size", pci_r(0, 0x08, 0x18, 4), 0xfffff000);
    pci_w(0, 0xfa, 0x24, 4, 0xffffffff);
    eq("pci-sata-bar5-size", pci_r(0, 0xfa, 0x24, 4), 0xfffff000);
    pci_w(0, 0x08, 0x10, 4, 0);
    pci_w(0, 0x08, 0x18, 4, 0);
    pci_w(0, 0xfa, 0x24, 4, 0);

    // Assign bases and enable memory decode. VGA BAR0 moves the framebuffer.
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    eq("pci-vga-bar0-assign", pci_r(0, 0x08, 0x10, 4), 0xf0000008);
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    eq("pci-vga-bar2-assign", pci_r(0, 0x08, 0x18, 4), 0xfc000000);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    eq("pci-sata-bar5-assign", pci_r(0, 0xfa, 0x24, 4), 0xfc100000);
    pci_w(0, 0x08, 4, 2, 0x0007);
    pci_w(0, 0xfa, 4, 2, 0x0006);
    eq("pci-vga-cmd", pci_r(0, 0x08, 4, 2), 0x0007);
    eq("pci-sata-cmd", pci_r(0, 0xfa, 4, 2), 0x0006);
    eq("pci-vga-fb-pa", c.fb_pa, 0xf0000000);
    eq("pci-vga-fb-size", c.fb_size, Q35_FB);

    // The EDID at the start of BAR2 describes the window's size, read-only, with a good checksum.
    for (int round = 0; round < 2; round++) {
        u32 ew = round ? 1918 : 1280, eh = round ? 1006 : 800;
        if (round)
            q35_native(1918, 1006, 100);
        u8 e[128], sum = 0;
        for (int i = 0; i < 128; i++)
            e[i] = mr8(0xfc000000 + i), sum += e[i];
        eq("edid-header", e[0] == 0 && e[1] == 0xff && e[6] == 0xff && e[7] == 0, 1);
        eq("edid-checksum", sum, 0);
        eq("edid-version", e[18] << 8 | e[19], 0x0104);
        eq("edid-dtd-w", e[56] | (e[58] >> 4) << 8, round ? 1912 : ew); // q35_native aligns the width to 8
        eq("edid-dtd-h", e[59] | (e[61] >> 4) << 8, eh);
        eq("edid-dtd-clock", (e[54] | e[55] << 8) > 0, 1);
        eq("edid-name", memcmp(e + 77, "Essplode\n", 9), 0);
    }
    mw16(0xfc000000, 0x1234);
    eq("edid-read-only", mr8(0xfc000000) | mr8(0xfc000001) << 8, 0xff00);
    eq("edid-past-block", mr32(0xfc000080), 0);
    eq("edid-straddle", mr32(0xfc00007e) >> 16, 0); // the checksum byte, then nothing past the block
    eq("edid-straddle-sum", mr32(0xfc00007e) & 0xff00, (u32)mr8(0xfc00007f) << 8);
    q35_native(4096, 2304, 100);
    eq("edid-too-wide", mr32(0xfc000000), 0); // the base block cannot describe 4096 pixels: no EDID
    q35_native(1280, 800, 100);

    // Our Windows driver: a size whose three pictures do not fit its part of the display's memory becomes the largest that does.
    if (!linux_devices) {
        q35_native(2892, 1790, 200);
        eq("native-no-driver", mr32(0xfc00060c), 2888 | 1790 << 16);
        q35_native_due();
        mr32(0xfc000624); // an old driver: it follows, and never writes its version
        eq("native-due", q35_native_due(), 1);
        eq("native-due-once", q35_native_due(), 0);
        q35_native(2892, 1790, 200);
        u32 wh = mr32(0xfc00060c), nw = wh & 0xffff, nh = wh >> 16;
        check("native-old-driver-fits", nw * nh * 4ull * 3 <= 0x2800000 && nw * nh > 3300000 && !(nw & 7) && !(nh & 1));
        check("native-old-driver-shape", abs((int)(nw * 1790 - nh * 2888)) < 8 * 2888);
        check("native-old-driver-scale", mr32(0xfc000628) >= 155 && mr32(0xfc000628) <= 165); // 2336 of 2888 pixels
        mw32(0xfc000650, 2);
        eq("native-new-due", q35_native_due(), 1);
        q35_native(2892, 1790, 200);
        eq("native-new-driver", mr32(0xfc00060c), 2888 | 1790 << 16);
        eq("native-new-scale", mr32(0xfc000628), 200);
        q35_native(4096, 2304, 200);
        wh = mr32(0xfc00060c), nw = wh & 0xffff, nh = wh >> 16;
        check("native-new-driver-largest", nw * nh * 4ull <= SF_SHOWN_SIZE && nw * nh * 12ull <= SF_SCREEN_SIZE(Q35_FB));
        q35_native(4096, 1200, 200);
        eq("native-edid-width", mr32(0xfc00060c) & 0xffff, 4088);
        check("native-layout", SF_SCREEN_AT(Q35_FB) >= SF_SHOWN_SIZE && SF_SCREEN_AT(Q35_FB) + SF_SCREEN_SIZE(Q35_FB) <= Q35_FB - 64 * 64 * 4 &&
              SF_SCREEN_AT(Q35_FB_OLD) + SF_SCREEN_SIZE(Q35_FB_OLD) <= Q35_FB_OLD - 64 * 64 * 4);
        q35_native(1280, 800, 100);
        eq("native-scale-back", mr32(0xfc000628), 100);
    }

    // VBE registers behind BAR2 and the screen header.
    eq("vga-vbe-id", mr32(0xfc000500) & 0xffff, 0xb0c5);
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc000506, 32);
    mw16(0xfc000508, 1);
    eq("vga-vbe-xres", mr16(0xfc000502), 640);
    eq("vga-vbe-yres", mr16(0xfc000504), 480);
    eq("vga-vbe-bpp", mr16(0xfc000506), 32);
    Screen s;
    eq("vga-screen-on", q35_screen(&s), 1);
    eq("vga-screen-w", s.w, 640);
    eq("vga-screen-h", s.h, 480);
    eq("vga-screen-pitch", s.pitch, 640 * 4);
    check("vga-screen-ptr", s.p == ram + 0xf0000000);
    mw16(0xfc000508, 0);
    eq("vga-screen-off", q35_screen(&s), 0);
    mw16(0xfc000508, 1);

    // Linux bochs-drm: probe, program DISPI, then set a padded scanout and pan.
    eq("bochs-revision", pci_r(0, 8, 8, 1), 2);
    eq("bochs-vram", mr16(0xfc000514), Q35_FB >> 16);
    check("bochs-no-qext", mr32(0xfc000600) > 4096);
    mw16(0xfc000508, 0);
    mw16(0xfc000506, 32);
    mw16(0xfc000502, 1280);
    mw16(0xfc000504, 800);
    mw16(0xfc00050a, 0);
    mw16(0xfc00050c, 1280);
    mw16(0xfc00050e, 1600);
    mw16(0xfc000510, 0);
    mw16(0xfc000512, 0);
    mw16(0xfc000508, 0x41);
    mw16(0xfc00050c, 1344);
    mw16(0xfc000510, 8);
    mw16(0xfc000512, 800);
    check("bochs-scanout", q35_screen(&s) && s.w == 1280 && s.h == 800 &&
          s.pitch == 1344 * 4 && s.p == ram + 0xf0000000 + (800 * 1344 + 8) * 4);

    if (linux_devices) {
        // The requested mode differs from the actual scanout. Check both over COM2.
        q35_native(1600, 900, 100);
        const u8 offer[] = {1, 0, 0, 0, 10, 'U', 0, 0, 0, 0, 8};
        for (int i = 0; i < sizeof offer; i++)
            io_out(0x2f8, 1, offer[i]);
        guest_flush();
        check("linux-follows", q35_follows() && guest_software_cursor());
        q35_point(1279, 799);
        guest_flush();
        const char want[] = "\x08\0\0\0\x0a" "1600 900" "\x0b\0\0\0\x08" "65535 65535";
        for (int i = 0; i < sizeof want - 1; i++)
            eq("linux-com2", io_in(0x2f8, 1), want[i]);
        guest_reset();
        q35_native(1280, 800, 100);
        q35_point(-1, 0);
    }

    // ECAM decode after enabling it in the host bridge at 0x60.
    u32 zz = 0;
    eq("ecam-off", mmio_rd(0xe0000000ull, &zz, 4), 0);
    pci_w(0, 0, 0x60, 4, 0xe0000001);
    eq("ecam-vga-id", ecam_r(0, 0x08, 0), 0x11111234);
    eq("ecam-sata-class", ecam_r(0, 0xfa, 8), 0x01060102);
    ecam_w(0, 0xfa, 4, 0x0006);
    eq("ecam-write-cmd", pci_r(0, 0xfa, 4, 2), 0x0006);

    // MSI capability layout and configuration bits.
    eq("msi-status-cap", pci_r(0, 0xfa, 6, 2) & 0x10, 0x10);
    eq("msi-cap-ptr", pci_r(0, 0xfa, 0x34, 1), 0x80);
    eq("msi-cap-id", pci_r(0, 0xfa, 0x80, 1), 5);
    eq("msi-cap-next", pci_r(0, 0xfa, 0x81, 1), 0);
    eq("msi-msgctl", pci_r(0, 0xfa, 0x82, 2), 0x0080);
    pci_w(0, 0xfa, 0x82, 2, 0xffff);
    eq("msi-enable-rw", pci_r(0, 0xfa, 0x82, 2), 0x0081);
    pci_w(0, 0xfa, 0x82, 2, 0);
    pci_w(0, 0xfa, 0x84, 4, 0xffffffff);
    eq("msi-addr-low-reserved", pci_r(0, 0xfa, 0x84, 4), 0xfffffffc);
    pci_w(0, 0xfa, 0x84, 4, 0xfee00000);
    pci_w(0, 0xfa, 0x88, 4, 0x12345678);
    eq("msi-addr-high-rw", pci_r(0, 0xfa, 0x88, 4), 0x12345678);
    pci_w(0, 0xfa, 0x88, 4, 0);
    pci_w(0, 0xfa, 0x8c, 2, 0x1234);
    eq("msi-data-rw", pci_r(0, 0xfa, 0x8c, 2), 0x1234);

    // Read-only configuration fields are not changed by writes.
    u32 ht = pci_r(0, 0xf8, 0x0e, 1);
    pci_w(0, 0xf8, 0x0e, 1, 0x11);
    eq("pci-cfg-ro-header-type", pci_r(0, 0xf8, 0x0e, 1), ht);
    u32 pin = pci_r(0, 0xfa, 0x3d, 1);
    pci_w(0, 0xfa, 0x3d, 1, 0);
    eq("pci-cfg-ro-interrupt-pin", pci_r(0, 0xfa, 0x3d, 1), pin);
    pci_w(0, 0xfa, 0x8c, 2, 0);
    pci_w(0, 0xfa, 0x84, 4, 0);
}

/* ---- legacy VGA / Bochs VBE ---- */
static volatile int vga_writer_on;
static void *vga_writer(void *a) {
    (void)a;
    for (int k = 0; k < 20000; k++) {
        mw16(0xfc000502, k & 1 ? 800 : 640);
        mw16(0xfc000504, k & 2 ? 600 : 480);
    }
    vga_writer_on = 0;
    return 0;
}
static void test_vga(void) {
    Screen s;
    u8 *fb = ram + 0xf0000000;
    // Bochs dispi through the I/O ports, including the 0x1d0 data alias.
    // The bochs scanout test above left a virtual width and pan set; clear them.
    io_out(0x1ce, 2, 6), io_out(0x1cf, 2, 0);
    io_out(0x1ce, 2, 8), io_out(0x1cf, 2, 0);
    io_out(0x1ce, 2, 9), io_out(0x1cf, 2, 0);
    io_out(0x1ce, 2, 0);
    eq("vga-io-id", io_in(0x1cf, 2), 0xb0c5);
    io_out(0x1ce, 2, 10);
    eq("vga-io-memsize", io_in(0x1cf, 2), Q35_FB >> 16);
    io_out(0x1ce, 2, 1);
    io_out(0x1cf, 2, 800);
    eq("vga-io-index-rb", io_in(0x1ce, 2), 1);
    eq("vga-io-xres", io_in(0x1cf, 2), 800);
    io_out(0x1ce, 2, 2);
    io_out(0x1d0, 2, 600);
    eq("vga-io-yres-alias", io_in(0x1cf, 2), 600);
    io_out(0x1ce, 2, 3);
    io_out(0x1cf, 2, 32);
    io_out(0x1ce, 2, 4);
    io_out(0x1cf, 2, 1);
    eq("vga-io-screen-on", q35_screen(&s), 1);
    eq("vga-io-w", s.w, 800);
    eq("vga-io-h", s.h, 600);
    eq("vga-io-pitch", s.pitch, 800 * 4);
    check("vga-io-ptr", s.p == fb);
    io_out(0x1ce, 2, 4);
    io_out(0x1cf, 2, 2);
    io_out(0x1ce, 2, 1);
    eq("vga-caps-x", io_in(0x1cf, 2), 2560);
    io_out(0x1ce, 2, 2);
    eq("vga-caps-y", io_in(0x1cf, 2), 1600);
    io_out(0x1ce, 2, 3);
    eq("vga-caps-bpp", io_in(0x1cf, 2), 32);
    io_out(0x1ce, 2, 4);
    eq("vga-caps-enable", io_in(0x1cf, 2), 2);
    io_out(0x1ce, 2, 0);
    io_out(0x1cf, 2, 0x1234);
    io_out(0x1ce, 2, 0);
    eq("vga-id-ro", io_in(0x1cf, 2), 0xb0c5);
    io_out(0x1ce, 2, 10);
    io_out(0x1cf, 2, 0x1234);
    io_out(0x1ce, 2, 10);
    eq("vga-memsize-ro", io_in(0x1cf, 2), Q35_FB >> 16);
    io_out(0x1ce, 2, 16);
    eq("vga-oob-index", io_in(0x1cf, 2), 0);
    io_out(0x1ce, 2, 4);
    io_out(0x1cf, 2, 0);
    eq("vga-io-off", q35_screen(&s), 0);

    // The same registers through BAR2, with 8/16/32-bit accesses spanning registers.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc000506, 32);
    mw16(0xfc000508, 1);
    mw32(0xfc000502, 800 | 600u << 16);
    eq("vga-mmio-xres32", mr16(0xfc000502), 800);
    eq("vga-mmio-yres32", mr16(0xfc000504), 600);
    eq("vga-mmio-xy32", mr32(0xfc000502), 800 | 600u << 16);
    mw8(0xfc000502, 0x80);
    mw8(0xfc000503, 0x02);
    eq("vga-mmio-byte-x", mr16(0xfc000502), 640);
    mw32(0xfc000508, 1 | 3u << 16);
    eq("vga-mmio-enable32", mr16(0xfc000508), 1);
    eq("vga-mmio-bank32", mr16(0xfc00050a), 3);
    mw16(0xfc00050a, 0);
    mw16(0xfc000504, 480);
    eq("vga-mmio-screen", q35_screen(&s), 1);
    eq("vga-mmio-w", s.w, 640);
    eq("vga-mmio-h", s.h, 480);

    // Every bpp the renderer knows, and values it must refuse, with the mode left on.
    static const u16 bpps[] = {0, 4, 8, 15, 16, 24, 32};
    mw16(0xfc000502, 800);
    mw16(0xfc000504, 600);
    for (size_t k = 0; k < sizeof bpps / sizeof bpps[0]; k++) {
        char nm[64];
        mw16(0xfc000506, bpps[k]);
        snprintf(nm, sizeof nm, "vga-bpp-%u-rb", bpps[k]);
        eq(nm, mr16(0xfc000506), bpps[k]);
        snprintf(nm, sizeof nm, "vga-bpp-%u-screen", bpps[k]);
        eq(nm, q35_screen(&s), bpps[k] == 32);
    }
    mw16(0xfc000506, 32);

    // ENABLE clear is suppressed by NOCLEARMEM (0x80), and clears the framebuffer when enabled.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc00050c, 0);
    mw16(0xfc000502, 640);
    mw16(0xfc000510, 0);
    mw16(0xfc000512, 0);
    mw16(0xfc000508, 0x81);
    fb[0] = 0x5a;
    fb[Q35_FB - 1] = fb[Q35_FB_OLD - 1] = 0xa5;
    mw16(0xfc000508, 0x81);
    eq("vga-noclear-first", fb[0], 0x5a);
    eq("vga-noclear-last", fb[Q35_FB - 1], 0xa5);
    mw16(0xfc000508, 0x41);
    eq("vga-clear-first", fb[0], 0);
    eq("vga-clear-last", fb[Q35_FB_OLD - 1], 0);

    // Virtual width controls pitch and is not reset by enabling or by rewriting XRES.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc00050c, 1024);
    mw16(0xfc000508, 0x41);
    eq("vga-virt-rb", mr16(0xfc00050c), 1024);
    eq("vga-virt-screen", q35_screen(&s), 1);
    eq("vga-virt-w", s.w, 640);
    eq("vga-virt-pitch", s.pitch, 1024 * 4);
    mw16(0xfc000502, 800);
    eq("vga-virt-keep-rb", mr16(0xfc00050c), 1024);
    eq("vga-virt-keep-screen", q35_screen(&s), 1);
    eq("vga-virt-keep-w", s.w, 800);
    eq("vga-virt-keep-pitch", s.pitch, 1024 * 4);
    mw16(0xfc00050c, 0);
    mw16(0xfc000502, 720);
    eq("vga-virt-auto-rb", mr16(0xfc00050c), 720);

    // Window offsets move the visible picture inside the framebuffer.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc00050c, 1024);
    mw16(0xfc000510, 64);
    mw16(0xfc000512, 10);
    mw16(0xfc000508, 0x81);
    eq("vga-off-screen", q35_screen(&s), 1);
    eq("vga-off-pitch", s.pitch, 1024 * 4);
    check("vga-off-ptr", s.p == fb + 10 * 4096 + 64 * 4);
    mw16(0xfc000510, 384);
    eq("vga-off-max-screen", q35_screen(&s), 1);
    check("vga-off-max-ptr", s.p == fb + 10 * 4096 + 384 * 4);
    mw16(0xfc000510, 385);
    eq("vga-off-bad-x", q35_screen(&s), 0);
    mw16(0xfc000510, 0);

    // Linear framebuffer bounds: pitch * height and offsets must stay within Q35_FB.
    mw16(0xfc00050c, 640);
    mw16(0xfc000512, Q35_FB / 2560 - 480);
    eq("vga-y-max-ok", q35_screen(&s), 1);
    mw16(0xfc000512, Q35_FB / 2560 - 479);
    eq("vga-y-max-bad", q35_screen(&s), 0);
    mw16(0xfc000512, 0);
    mw16(0xfc000502, 640);
    mw16(0xfc000504, Q35_FB / 2560);
    eq("vga-h-max-ok", q35_screen(&s), 1);
    mw16(0xfc000504, Q35_FB / 2560 + 1);
    eq("vga-h-max-bad", q35_screen(&s), 0);
    mw16(0xfc000502, 0);
    eq("vga-x-zero", q35_screen(&s), 0);
    mw16(0xfc000502, 65535);
    mw16(0xfc000504, 65535);
    eq("vga-huge", q35_screen(&s), 0);
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 0);
    eq("vga-y-zero", q35_screen(&s), 0);

    // Banked legacy window at 0xa0000: 64 KiB selected by BANK in 64 KiB steps.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc000506, 32);
    mw16(0xfc00050c, 0);
    mw16(0xfc000502, 640);
    mw16(0xfc000510, 0);
    mw16(0xfc000512, 0);
    mw16(0xfc000508, 0x81);
    mw16(0xfc00050a, 0);
    u32 v32 = 0x11223344;
    mmio_wr(0xa0000, &v32, 4);
    eq("vga-bank0-w", get32le(fb), 0x11223344);
    v32 = 0;
    mmio_rd(0xa0000, &v32, 4);
    eq("vga-bank0-r", v32, 0x11223344);
    mw8(0xa0000 + 0xffff, 0xaa);
    eq("vga-bank0-end-w", fb[0xffff], 0xaa);
    eq("vga-bank0-end-r", mr8(0xa0000 + 0xffff), 0xaa);
    u64 v64 = 0x0102030405060708ull;
    mmio_wr(0xa0020, &v64, 8);
    eq("vga-bank0-w64", get64le(fb + 0x20), 0x0102030405060708ull);
    mw16(0xfc00050a, 1);
    v32 = 0x55667788;
    mmio_wr(0xa0010, &v32, 4);
    eq("vga-bank1-w", get32le(fb + 0x10010), 0x55667788);
    eq("vga-bank0-untouched", get32le(fb), 0x11223344);
    u16 v16 = 0xbeef;
    mmio_wr(0xa0015, &v16, 2);
    eq("vga-bank1-w16", get16le(fb + 0x10015), 0xbeef);
    v16 = 0;
    mmio_rd(0xa0015, &v16, 2);
    eq("vga-bank1-r16", v16, 0xbeef);
    mw16(0xfc00050a, (Q35_FB >> 16) - 1);
    mw8(0xaffff, 0x77);
    eq("vga-bank-last-w", fb[Q35_FB - 1], 0x77);
    eq("vga-bank-last-r", mr8(0xaffff), 0x77);
    u8 keep = fb[Q35_FB - 1];
    mw16(0xfc00050a, Q35_FB >> 16);
    mw8(0xa0000, 0x11);
    eq("vga-bank-past-no-write", fb[Q35_FB - 1], keep);
    eq("vga-bank-past-no-low-write", get32le(fb), 0x11223344);
    eq("vga-bank-past-r", mr8(0xa0000), 0xff);
    mw16(0xfc00050a, 0xffff);
    mw8(0xa0000, 0x22);
    eq("vga-bankffff-no-write", fb[Q35_FB - 1], keep);
    mw16(0xfc00050a, 0);
    check("vga-window-not-ram", !is_mem(&c, 0xa0000) && is_mem(&c, 0x9ffff) && is_mem(&c, 0xb0000));

    // Resolution changes while enabled, both between frames and from another thread mid-read.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc00050c, 0);
    mw16(0xfc000502, 640);
    mw16(0xfc000508, 0x81);
    eq("vga-mid-on0", q35_screen(&s), 1);
    eq("vga-mid-w0", s.w, 640);
    mw16(0xfc000502, 1024);
    mw16(0xfc000504, 768);
    eq("vga-mid-on1", q35_screen(&s), 1);
    eq("vga-mid-w1", s.w, 1024);
    eq("vga-mid-h1", s.h, 768);
    eq("vga-mid-pitch1", s.pitch, 1024 * 4);
    check("vga-mid-ptr1", s.p == fb);
    mw16(0xfc000502, 800);
    mw16(0xfc000504, 600);
    eq("vga-mid-screen2", q35_screen(&s), 1);
    eq("vga-mid-w2", s.w, 800);
    eq("vga-mid-h2", s.h, 600);
    eq("vga-mid-pitch2", s.pitch, 800 * 4);
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    vga_writer_on = 1;
    pthread_t th;
    check("vga-writer-start", pthread_create(&th, 0, vga_writer, 0) == 0);
    int bad = 0, seen = 0;
    while (vga_writer_on) {
        Screen t;
        if (!q35_screen(&t)) {
            bad++;
            continue;
        }
        seen++;
        if (!((t.w == 640 || t.w == 800) && (t.h == 480 || t.h == 600) && t.pitch == t.w * 4 && t.p >= fb &&
              t.p + (t.h - 1) * t.pitch + t.w * 4 <= fb + Q35_FB))
            bad++;
    }
    pthread_join(th, 0);
    check("vga-mid-thread-valid", bad == 0 && seen > 0);

    // Leave a clean enabled mode for the later tests.
    mw16(0xfc000502, 640);
    mw16(0xfc000504, 480);
    mw16(0xfc000506, 32);
    mw16(0xfc00050c, 0);
    mw16(0xfc000502, 640);
    mw16(0xfc000510, 0);
    mw16(0xfc000512, 0);
    mw16(0xfc00050a, 0);
    mw16(0xfc000508, 0x41);
}

/* ---- fw_cfg ---- */
static void fw_sel(u16 sel) { io_out(0x510, 2, sel); }
static u8 fw_data(void) { return (u8)io_in(0x511, 1); }
static void fw_dma_desc(u64 at, u32 ctl, u32 len, u64 addr) {
    u8 h[16];
    put32be(h, ctl), put32be(h + 4, len), put64be(h + 8, addr);
    memcpy(ram + at, h, 16);
    u64 desc = at;
    io_out(0x514, 4, __builtin_bswap32((u32)(desc >> 32)));
    io_out(0x518, 4, __builtin_bswap32((u32)desc));
}

static void test_fw_cfg(void) {
    fw_sel(0);
    u8 sig[5];
    for (int k = 0; k < 5; k++)
        sig[k] = fw_data();
    check("fw-signature", !memcmp(sig, "QEMU", 4) && sig[4] == 0);
    fw_sel(1);
    eq("fw-features", fw_data(), 3);
    fw_sel(5);
    eq("fw-ncpu", fw_data(), ncpu);

    fw_sel(0x19);
    u8 dir[4 + 64 * 32];
    for (int k = 0; k < 4; k++)
        dir[k] = fw_data();
    u32 nf = get32be(dir);
    check("fw-file-count", nf >= 5 && nf < 32);
    for (u32 k = 0; k < nf * 64 && k + 4 < sizeof dir; k++)
        dir[4 + k] = fw_data();
    for (int k = 0; k < (int)nf; k++) {
        u32 sz = get32be(dir + 4 + k * 64);
        u32 sel = (u32)dir[8 + k * 64] << 8 | dir[9 + k * 64];
        char name[57];
        memcpy(name, dir + 12 + k * 64, 56);
        name[56] = 0;
        check("fw-dir-sel", sel == (u32)(0x20 + k));
        if (!strcmp(name, "etc/acpi/rsdp"))
            eq("fw-dir-rsdp-size", sz, 36);
        if (!strcmp(name, "etc/e820"))
            eq("fw-dir-e820-size", sz, 40);
        if (!strcmp(name, "etc/acpi/tables"))
            check("fw-dir-tables-size", sz > 256);
    }

    // Port reads of the RSDP, plus sequential reads past the end return zero.
    fw_sel(0x20 + 2);
    char r[40];
    for (int k = 0; k < 40; k++)
        r[k] = fw_data();
    check("fw-rsdp-sig", !memcmp(r, "RSD PTR ", 8));
    check("fw-rsdp-past-end", r[36] == 0 && r[39] == 0);

    // DMA read of the RSDP into guest memory.
    memset(ram + 0x3000, 0xaa, 40);
    fw_dma_desc(0x2000, (0x20u + 2) << 16 | 8 | 2, 36, 0x3000);
    check("fw-dma-rsdp", !memcmp(ram + 0x3000, "RSD PTR ", 8));
    eq("fw-dma-done", get32be(ram + 0x2000), 0);
    eq("fw-dma-guard", ram[0x3000 + 36], 0xaa);

    // Without SELECT, the DMA read continues after the file end and zero pads.
    memset(ram + 0x3100, 0xaa, 8);
    fw_dma_desc(0x2010, 2, 4, 0x3100);
    check("fw-dma-eof-zero", ram[0x3100] == 0 && ram[0x3101] == 0 && ram[0x3102] == 0 && ram[0x3103] == 0);

    // DMA byte path for a non-file selector (features = 3).
    fw_dma_desc(0x2020, 1u << 16 | 8 | 2, 4, 0x3200);
    eq("fw-dma-features0", ram[0x3200], 3);
    check("fw-dma-features-zero", !ram[0x3201] && !ram[0x3202] && !ram[0x3203]);

    // DMA SKIP then read from the new offset: RSDP offset 10 is "FAST".
    fw_dma_desc(0x2030, (0x20u + 2) << 16 | 8 | 4, 10, 0);
    fw_dma_desc(0x2040, 2, 4, 0x3300);
    check("fw-dma-skip", !memcmp(ram + 0x3300, "FAST", 4));

    // DMA write to the in-memory e820 file, then check through the port.
    memcpy(ram + 0x3400, "TEST", 4);
    fw_dma_desc(0x2050, (0x20u + 0) << 16 | 8 | 16, 4, 0x3400);
    fw_sel(0x20);
    char t[4];
    for (int k = 0; k < 4; k++)
        t[k] = fw_data();
    check("fw-dma-write", !memcmp(t, "TEST", 4));

    // Known: a failed DMA write (selector 0, not a file) reports success.
    memcpy(ram + 0x3600, "XXXX", 4);
    fw_dma_desc(0x2060, 8 | 16, 4, 0x3600);
    u32 err = get32be(ram + 0x2060) & 1;
    must("fw-cfg-dma-error", "fw_cfg device specification, DMA Interface (ERROR bit 0 in control word on failure)", err == 1);
}

/* ---- ACPI DSDT: every Name's package must parse (PkgLength, element count, valid data objects) ---- */
static int dsdt_pkgs, have_s4, have_s5, s4_n, s5_n;
static u64 s4_vals[4], s5_vals[4];
static const u8 *taml_package(const u8 *p, const u8 *end, u64 *vals, int *nvals);
static const u8 *aml_len(const u8 *p, const u8 *end, const u8 **body, const u8 **pkg) {
    if (p >= end)
        return 0;
    int follow = *p >> 6;
    if (end - p < 1 + follow || (follow && (*p & 0x30)))
        return 0;
    u32 len = *p & (follow ? 15 : 63);
    for (int k = 0; k < follow; k++)
        len += (u32)p[1 + k] << (4 + 8 * k);
    if (len < (u32)(1 + follow) || len > end - p)
        return 0;
    *body = p + 1 + follow, *pkg = p + len;
    return *pkg;
}
static int aml_seg(const u8 *p, const u8 *end) {
    if (end - p < 4)
        return 0;
    for (int k = 0; k < 4; k++)
        if (!((p[k] >= 'A' && p[k] <= 'Z') || (k && p[k] >= '0' && p[k] <= '9') || p[k] == '_'))
            return 0;
    return 1;
}
static const u8 *taml_name(const u8 *p, const u8 *end) {
    if (p >= end)
        return 0;
    if (*p == '\\')
        p++;
    else
        while (p < end && *p == '^')
            p++;
    if (!aml_seg(p, end))
        return 0;
    p += 4;
    while (p < end && *p == '.') {
        if (!aml_seg(p + 1, end))
            return 0;
        p += 5;
    }
    return p;
}
static const u8 *aml_object(const u8 *p, const u8 *end, u64 *val) {
    if (p >= end)
        return 0;
    *val = 0;
    switch (*p) {
    case 0x00: return p + 1; // ZeroOp
    case 0x01: *val = 1; return p + 1; // OneOp
    case 0x0a: if (end - p < 2) return 0; *val = p[1]; return p + 2; // ByteConst
    case 0x0b: if (end - p < 3) return 0; *val = get16le(p + 1); return p + 3; // WordConst
    case 0x0c: if (end - p < 5) return 0; *val = get32le(p + 1); return p + 5; // DWordConst
    case 0x0e: if (end - p < 9) return 0; *val = get64le(p + 1); return p + 9; // QWordConst
    case 0x0d: {
        const u8 *q = p + 1;
        while (q < end && *q)
            q++;
        return q < end ? q + 1 : 0;
    }
    case 0x11: { // BufferOp: PkgLength, BufferSize, that many bytes fills the package
        const u8 *body, *pkg;
        if (!aml_len(p + 1, end, &body, &pkg))
            return 0;
        u64 sz;
        const u8 *q = aml_object(body, pkg, &sz);
        return q && sz == (u64)(pkg - q) ? pkg : 0;
    }
    case 0x12: return taml_package(p, end, 0, 0);
    default:
        if (*p == '\\' || *p == '^' || (*p >= 'A' && *p <= 'Z') || *p == '_')
            return taml_name(p, end);
        return 0; // a bare 2 (or any other byte) is not a data object
    }
}
static const u8 *taml_package(const u8 *p, const u8 *end, u64 *vals, int *nvals) {
    const u8 *body, *pkg;
    if (!aml_len(p + 1, end, &body, &pkg) || body >= pkg)
        return 0;
    int num = *body++, n = 0;
    dsdt_pkgs++;
    for (int k = 0; k < num; k++) {
        if (body >= pkg)
            return 0;
        u64 v;
        body = aml_object(body, pkg, &v);
        if (!body)
            return 0;
        if (vals && n < 16)
            vals[n] = v;
        n++;
    }
    if (body != pkg)
        return 0;
    if (nvals)
        *nvals = n;
    return pkg;
}
static int aml_terms(const u8 *p, const u8 *end) {
    while (p < end) {
        if (*p == 0x08) { // NameOp
            char nm[5];
            u64 vals[16] = {0}, dummy;
            int nv = 0;
            if (!aml_seg(p + 1, end))
                return 0;
            memcpy(nm, p + 1, 4), nm[4] = 0, p += 5;
            while (p < end && *p == '.') {
                if (!aml_seg(p + 1, end))
                    return 0;
                p += 5;
            }
            if (p >= end)
                return 0;
            if (*p == 0x12) {
                p = taml_package(p, end, vals, &nv);
                if (!p)
                    return 0;
                if (!strcmp(nm, "_S4_"))
                    have_s4 = 1, s4_n = nv, memcpy(s4_vals, vals, sizeof s4_vals);
                else if (!strcmp(nm, "_S5_"))
                    have_s5 = 1, s5_n = nv, memcpy(s5_vals, vals, sizeof s5_vals);
            } else {
                p = aml_object(p, end, &dummy);
                if (!p)
                    return 0;
            }
        } else if (*p == 0x5b && p + 1 < end && p[1] == 0x80) { // OpRegionOp: Name, Space, Offset, Len
            u64 dummy;
            p = taml_name(p + 2, end);
            if (!p || p >= end)
                return 0;
            p++; // RegionSpace
            p = aml_object(p, end, &dummy);
            if (!p)
                return 0;
            p = aml_object(p, end, &dummy);
            if (!p)
                return 0;
        } else if (*p == 0x5b && p + 1 < end && p[1] == 0x81) { // FieldOp: PkgLength, Region, Flags, FieldList
            const u8 *body, *pkg;
            if (!aml_len(p + 2, end, &body, &pkg))
                return 0;
            p = taml_name(body, pkg);
            if (!p || p >= pkg)
                return 0;
            p++; // FieldFlags
            while (p < pkg) {
                if (*p == 0x00) {
                    p++;
                } else {
                    if (!aml_seg(p, pkg))
                        return 0;
                    p += 4;
                }
                if (p >= pkg)
                    return 0;
                int follow = *p >> 6;
                if (pkg - p < 1 + follow)
                    return 0;
                p += 1 + follow;
            }
            if (p != pkg)
                return 0;
        } else if (*p == 0x10 || *p == 0x14 || (*p == 0x5b && p + 1 < end && p[1] == 0x82)) { // Scope, Method, Device (two bytes)
            int method = *p == 0x14;
            const u8 *body, *pkg;
            if (!aml_len(p + (*p == 0x5b ? 2 : 1), end, &body, &pkg))
                return 0;
            p = taml_name(body, pkg);
            if (!p)
                return 0;
            if (method) { // a flags byte and the body follow; the PkgLength already bounds it
                if (p >= pkg)
                    return 0;
            } else if (!aml_terms(p, pkg))
                return 0;
            p = pkg;
        } else if (*p == 0x12) {
            p = taml_package(p, end, 0, 0);
            if (!p)
                return 0;
        } else if (*p == 0x11) {
            u64 dummy;
            p = aml_object(p, end, &dummy);
            if (!p)
                return 0;
        } else
            return 0;
    }
    return p == end;
}
static void test_acpi(void) {
    static const u8 bad[] = {0x08, '_', 'S', '4', '_', 0x12, 6, 4, 2, 2, 0, 0}; // the reverted encoding: bare 2s
    static const u8 badlen[] = {0x08, '_', 'S', '4', '_', 0x12, 6, 4, 0x0a, 2, 0x0a, 2, 0, 0}; // prefixes fixed, length not
    static const u8 good[] = {0x08, '_', 'S', '4', '_', 0x12, 8, 4, 0x0a, 2, 0x0a, 2, 0, 0};
    static const u8 badcount[] = {0x08, '_', 'S', '4', '_', 0x12, 8, 3, 0x0a, 2, 0x0a, 2, 0, 0};
    have_s4 = have_s5 = 0;
    check("dsdt-synthetic-badcount-s4", !aml_terms(badcount, badcount + sizeof badcount));
    check("dsdt-synthetic-bad-s4", !aml_terms(bad, bad + sizeof bad));
    check("dsdt-synthetic-badlen-s4", !aml_terms(badlen, badlen + sizeof badlen));
    check("dsdt-synthetic-good-s4", aml_terms(good, good + sizeof good) && have_s4 && s4_n == 4 && s4_vals[0] == 2 && s4_vals[1] == 2 && s4_vals[2] == 0 && s4_vals[3] == 0);

    // Follow the unrelocated FADT pointer in the same fw_cfg blob the firmware receives.
    fw_sel(0x19);
    u8 dirh[4];
    for (int k = 0; k < 4; k++)
        dirh[k] = fw_data();
    u32 nf = get32be(dirh), tsel = 0, size = 0, states = 0;
    for (u32 k = 0; k < nf; k++) {
        u8 e[64];
        for (int j = 0; j < 64; j++)
            e[j] = fw_data();
        if (!memcmp(e + 8, "etc/system-states", sizeof "etc/system-states") && get32be(e) == 6)
            states = (u32)e[4] << 8 | e[5];
        if (!memcmp(e + 8, "etc/acpi/tables", sizeof "etc/acpi/tables"))
            tsel = (u32)e[4] << 8 | e[5], size = get32be(e);
    }
    check("fw-system-states", states != 0);
    fw_sel(states);
    for (int k = 0; k < 4; k++)
        fw_data();
    eq("fw-s4", fw_data(), 0x82);
    eq("fw-s5", fw_data(), 0x80);
    static u8 tbl[65536];
    check("fadt-tables-file", tsel && size && size <= sizeof tbl);
    if (!tsel || !size || size > sizeof tbl)
        return;
    fw_sel((u16)tsel);
    for (u32 k = 0; k < size; k++)
        tbl[k] = fw_data();
    u32 f = 0;
    while (f + 116 <= size && memcmp(tbl + f, "FACP", 4))
        f += 64;
    check("fadt-found", f + 116 <= size);
    if (f + 116 > size)
        return;
    check("fadt-fixed-buttons", !(get32le(tbl + f + 112) & 0x30));
    eq("fadt-sci", get16le(tbl + f + 46), 9);
    eq("fadt-pm1-event", get32le(tbl + f + 56), 0x600);
    eq("fadt-pm1-control", get32le(tbl + f + 64), 0x604);
    eq("fadt-pm-timer", get32le(tbl + f + 76), 0x608);
    check("fadt-pm-timer-24bit", !(get32le(tbl + f + 112) & 0x100)); // old Windows HALs use this clock with no HPET/Hyper-V
    u32 off = get32le(tbl + f + 40);
    check("dsdt-header", off <= size - 36 && !memcmp(tbl + off, "DSDT", 4));
    if (off > size - 36)
        return;
    u32 len = get32le(tbl + off + 4);
    check("dsdt-length", len > 36 && len <= size - off);
    if (len <= 36 || len > size - off)
        return;
    const u8 *d = tbl + off + 36;
    u32 n = len - 36;
    have_s4 = have_s5 = 0, dsdt_pkgs = 0;
    check("dsdt-packages-parse", aml_terms(d, d + n));
    check("dsdt-s4", have_s4 && s4_n == 4 && s4_vals[0] == 2 && s4_vals[1] == 2 && s4_vals[2] == 0 && s4_vals[3] == 0);
    check("dsdt-s5", have_s5 && s5_n == 4 && s5_vals[0] == 0 && s5_vals[1] == 0 && s5_vals[2] == 0 && s5_vals[3] == 0);
    check("dsdt-package-count", dsdt_pkgs >= 3);
}

/* ---- AHCI ---- */
#define AHCI 0xfc100000ull
#define P0 0x100
#define P1 0x180
#define P2 0x200
#define P3 0x280
#define P4 0x300
#define P5 0x380
#define P6 0x400
#define CLB0 0x60000u
#define CLB1 0x61000u
#define CLB2 0x64000u
#define CLB3 0x62000u
#define CLB4 0x63000u
#define FB0 0x70000u
#define FB1 0x70400u
#define FB2 0x71000u
#define FB3 0x70800u
#define FB4 0x70c00u
#define CT0 0x50000u
#define CT1 0x51000u
#define CT2 0x52000u
#define CT3 0x54000u
#define CT4 0x55000u
static u32 ahci_r(u32 r) { return mr32(AHCI + r); }
static void ahci_w(u32 r, u32 v) { mw32(AHCI + r, v); }

static u64 cmd_setup(u32 clb, int slot, u64 ctab, u8 cmd, u8 feat, u64 lba, u16 count, int np, int wr) {
    u64 hp = clb + (u64)slot * 32;
    u32 hdr[8] = {0};
    hdr[0] = 5u | ((u32)(wr != 0) << 6) | ((u32)(cmd == 0xa0) << 5) | ((u32)np << 16);
    hdr[2] = (u32)ctab;
    hdr[3] = (u32)(ctab >> 32);
    memcpy(ram + hp, hdr, 32);
    memset(ram + ctab, 0, 0x80 + np * 16);
    u8 *f = ram + ctab;
    f[0] = 0x27, f[1] = 0x80, f[2] = cmd, f[3] = feat;
    f[4] = lba, f[5] = lba >> 8, f[6] = lba >> 16, f[7] = 0x40;
    f[8] = lba >> 24, f[9] = lba >> 32, f[10] = lba >> 40;
    f[12] = count, f[13] = count >> 8;
    return hp;
}
static void prd_set(u64 ctab, int k, u64 dba, u32 len) {
    u8 *e = ram + ctab + 0x80 + k * 16;
    put32le(e, (u32)dba);
    put32le(e + 4, (u32)(dba >> 32));
    put32le(e + 8, 0);
    put32le(e + 12, (len - 1) & 0x3fffff);
}
static void ahci_issue(u32 base, int slot) { ahci_w(base + 0x38, 1u << slot); }
static void ahci_restart(u32 base) {
    ahci_w(base + 0x18, 0x10);
    ahci_w(base + 0x18, 0x11);
}
static void ahci_port_setup(u32 base, u32 clb, u32 fb, u32 ie) {
    ahci_w(base + 0x14, 0);
    ahci_w(base + 0x10, 0xffffffff);
    ahci_w(base + 0x30, 0xffffffff);
    ahci_w(base + 0x00, clb);
    ahci_w(base + 0x04, 0);
    ahci_w(base + 0x08, fb);
    ahci_w(base + 0x0c, 0);
    ahci_w(base + 0x18, 0);
    ahci_w(base + 0x18, 0x10);
    ahci_w(base + 0x18, 0x11);
    ahci_w(base + 0x10, 0xffffffff);
    ahci_w(base + 0x14, ie);
    ahci_w(base + 0x10, 0xffffffff);
}
static u32 ahci_settle(u32 base) { // a flush ends on its own thread, and the first core's poll answers the guest; returns PxCI
    for (int k = 0; k < 10000 && ahci_r(base + 0x20) & 0x80; k++)
        usleep(1000), q35_poll();
    return ahci_r(base + 0x38);
}
static u32 hdr_done(u32 clb, int slot) { return get32le(ram + clb + slot * 32 + 4); }
#define TRIM_E(lba, n) ((u64)(lba) | (u64)(n) << 48)
static void ahci_trim(u32 base, u32 clb, u32 ctab, int slot, u64 e0, u64 e1) { // DSM TRIM, one 512-byte PRD at 0x97000
    u8 *pay = ram + 0x97000;
    memset(pay, 0, 512);
    put64le(pay, e0), put64le(pay + 8, e1);
    cmd_setup(clb, slot, ctab, 0x06, 1, 0, 1, 1, 1);
    prd_set(ctab, 0, 0x97000, 512);
    ahci_issue(base, slot);
}
static u64 file_blocks(int fd) {
    struct stat s;
    return fstat(fd, &s) ? 0 : (u64)s.st_blocks;
}
static int all_zero(const u8 *p, u32 n) {
    for (u32 k = 0; k < n; k++)
        if (p[k])
            return 0;
    return 1;
}

static void disk_pattern(u8 *p, u32 n, int seed) {
    for (u32 k = 0; k < n; k++)
        p[k] = (u8)(k * 37 + seed);
}
static void gather_prds(u64 ctab, int np, u8 *out, u32 total) {
    u32 at = 0;
    for (int k = 0; k < np && at < total; k++) {
        u8 *e = ram + ctab + 0x80 + k * 16;
        u64 dba = get64le(e);
        u32 len = (get32le(e + 12) & 0x3fffff) + 1;
        if (len > total - at)
            len = total - at;
        memcpy(out + at, ram + dba, len);
        at += len;
    }
}
static void scatter_prds(u64 ctab, int np, const u8 *in, u32 total) {
    u32 at = 0;
    for (int k = 0; k < np && at < total; k++) {
        u8 *e = ram + ctab + 0x80 + k * 16;
        u64 dba = get64le(e);
        u32 len = (get32le(e + 12) & 0x3fffff) + 1;
        if (len > total - at)
            len = total - at;
        memcpy(ram + dba, in + at, len);
        at += len;
    }
}
static int ident_sum_ok = 1, pio_res_ok = 1;
static void ahci_identify(u32 base, u32 clb, u32 fb, u8 cmd, int slot, int cd, u64 sects_want, const char *serial_want) {
    u64 ctab = 0x52000;
    u8 out[512];
    cmd_setup(clb, slot, ctab, cmd, 0, 0, 0, 2, 0);
    prd_set(ctab, 0, 0x80ff0, 19);
    prd_set(ctab, 1, 0x100023f00ull, 493);
    memset(ram + 0x80ff0, 0xaa, 19);
    memset(ram + 0x100023f00ull, 0xaa, 493);
    ahci_issue(base, slot);
    eq(cd ? "ahci-identify-packet-ci" : "ahci-identify-ci", ahci_r(base + 0x38), 0);
    eq(cd ? "ahci-identify-packet-done" : "ahci-identify-done", hdr_done(clb, slot), 512);
    u32 is = ahci_r(base + 0x10);
    check("ahci-identify-is", is & 1);
    eq("ahci-identify-tfd", ahci_r(base + 0x20), 0x50);
    eq("ahci-identify-fis-type", ram[fb + 0x40], 0x34);
    eq("ahci-identify-fis-status", ram[fb + 0x42], 0x50);
    eq("ahci-identify-fis-error", ram[fb + 0x43], 0);
    memcpy(out, ram + 0x80ff0, 19);
    memcpy(out + 19, ram + 0x100023f00ull, 493);
    eq("ahci-identify-word0", get32le(out) & 0xffff, cd ? 0x8580 : 0x40);
    char s[41];
    for (int k = 0; k < 20; k++)
        s[k] = out[20 + (k & ~1) + 1 - (k & 1)];
    s[20] = 0;
    check(cd ? "ahci-identify-cd-serial" : "ahci-identify-serial", !strncmp(s, serial_want, strlen(serial_want)));
    for (int k = 0; k < 40; k++)
        s[k] = out[54 + (k & ~1) + 1 - (k & 1)];
    s[40] = 0;
    check(cd ? "ahci-identify-cd-model" : "ahci-identify-model",
          !strncmp(s, cd ? "Superfast DVD-ROM" : "Superfast disk", cd ? 17 : 14));
    if (!cd) {
        eq("ahci-identify-heads", get16le(out + 3 * 2), 16);
        eq("ahci-identify-sectors", get16le(out + 6 * 2), 63);
        eq("ahci-identify-lba28", get32le(out + 60 * 2), sects_want > 0xfffffff ? 0xfffffff : sects_want);
        u64 sects = get64le(out + 100 * 2);
        eq("ahci-identify-lba48", sects, sects_want);
        check("ahci-identify-48bit-cap", get32le(out + 83 * 2) & (1u << 10));
        eq("ahci-identify-trim-max", get16le(out + 105 * 2), 8);
        check("ahci-identify-trim-supported", get16le(out + 169 * 2) & 1);
        eq("ahci-identify-nonrotating", get16le(out + 217 * 2), 1);
        check("ahci-identify-no-drat-rzat", !(get16le(out + 69 * 2) & ((1u << 14) | (1u << 5))));
    }
    u32 sum = 0;
    for (int k = 0; k < 256; k++)
        sum += get16le(out + k * 2);
    ident_sum_ok &= (sum & 0xffff) == 0;

    u8 *pf = ram + fb + 0x20;
    eq("ahci-pio-fis-type", pf[0], 0x5f);
    eq("ahci-pio-fis-count", get16le(pf + 16), 512);
    pio_res_ok &= !(pf[1] & 0x30) && pf[15] == 0;
    ahci_w(base + 0x10, 0xffffffff);
}

// Issue a packet through an ATAPI port and recover the command engine after CHECK CONDITION.
static u8 *cd_do(u32 base, u32 clb, u32 ct, const u8 cdb[16], u32 status) {
    cmd_setup(clb, 0, ct, 0xa0, 0, 0, 0, 1, 0);
    memcpy(ram + ct + 0x40, cdb, 16);
    memset(ram + 0x93000, 0xff, 2048);
    prd_set(ct, 0, 0x93000, 2048);
    ahci_issue(base, 0);
    eq("cd-packet-tfd", ahci_r(base + 0x20), status);
    if (status & 1)
        ahci_restart(base);
    ahci_w(base + 0x10, 0xffffffff);
    return ram + 0x93000;
}
static u8 *cd_packet(const u8 cdb[16], u32 status) { return cd_do(P1, CLB1, CT1, cdb, status); }
static void cd_event(int event, int present) {
    u8 *b = cd_packet((u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8}, 0x50);
    eq("cd-event-class", b[2], 4);
    eq("cd-event-code", b[4], event);
    eq("cd-event-status", b[5], present ? 2 : 0);
}
static void cd_tur_error(int key, int asc) {
    cd_packet((u8[16]){0}, (key << 12) | 0x51);
    u8 *b = cd_packet((u8[16]){3, 0, 0, 0, 18}, 0x50);
    eq("cd-sense-key", b[2], key);
    eq("cd-sense-asc", b[12], asc);
    eq("cd-sense-ascq", b[13], 0);
}
static int cd_now(int (*change)(const char *), const char *path) { return change(NULL) || change(path); } // without the pause between two discs
static void cd_arrives(u32 base, u32 clb, u32 ct) { // after that pause (3 s); a short event read leaves the event there
    for (int i = 0; i < 60 && cd_do(base, clb, ct, (u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 6}, 0x50)[4] != 2; i++)
        usleep(100000);
}
static void test_cd_swap(void) {
    eq("cd-eject", q35_cd(NULL), 0);
    eq("cd-link-stays-up", ahci_r(P1 + 0x28), 0x133);
    cd_tur_error(2, 0x3a);
    cd_event(3, 0);
    cd_event(0, 0);
    cd_tur_error(2, 0x3a);
    eq("cd-insert", q35_cd(paths[3]), 0);
    cd_packet((u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 4}, 0x50);
    cd_event(2, 1);
    cd_event(0, 1);
    cd_tur_error(6, 0x28);
    cd_packet((u8[16]){0}, 0x50);
    check("cd-invalid-image", q35_cd(".") != 0);
    eq("cd-read-after-failed-swap", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
    eq("cd-replace", q35_cd(paths[0]), 0); // zero-filled test ROM as a different image
    cd_tur_error(2, 0x3a); // the drive is empty first
    cd_event(3, 0);
    cd_arrives(P1, CLB1, CT1);
    cd_tur_error(6, 0x28);
    cd_event(2, 1); // a swap reports NewMedia: Linux's sr ignores MediaChanged (4)
    eq("cd-read-replacement", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 0);
    // A locked tray (Linux while the disc is mounted): the change presses the eject button and waits for the eject,
    // then the drive stays empty for a while before the next disc goes in.
    cd_packet((u8[16]){0x1e, 0, 0, 0, 1}, 0x50);
    eq("cd-locked-swap", q35_cd(paths[3]), 0);
    cd_event(1, 1);
    eq("cd-locked-keeps-disc", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 0);
    cd_packet((u8[16]){0x1b, 0, 0, 0, 2}, 0x5051); // LoEj refused while locked: 5/53
    cd_packet((u8[16]){0x1e, 0, 0, 0, 0}, 0x50);
    cd_packet((u8[16]){0x1b, 0, 0, 0, 2}, 0x50);
    cd_event(3, 0);
    cd_tur_error(2, 0x3a);
    for (int i = 0; i < 60 && cd_packet((u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8}, 0x50)[4] != 2; i++) // ~3 s, polled
        usleep(100000);
    cd_event(0, 1); // the poll above took the NewMedia event
    cd_tur_error(6, 0x28);
    eq("cd-locked-new-disc", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
    eq("cd-back", cd_now(q35_cd, paths[0]), 0);
    cd_tur_error(6, 0x28);
    cd_event(2, 1);
    cd_packet((u8[16]){0x1b, 0, 0, 0, 3}, 0x50);
    cd_packet((u8[16]){0}, 0x50);
    cd_packet((u8[16]){0x1b, 0, 0, 0, 2}, 0x50);
    cd_event(3, 0);
    cd_tur_error(2, 0x3a);
}

static void test_ahci_trim(void) { // port 0 set up by test_ahci; disk_fd is a second handle on the same image
    enum { TLBA = 0x1000, TN = 64 };
    static u8 pat[TN * 512], back[TN * 512];
    u8 g1[512], g2[512], gb[512];
    disk_pattern(pat, sizeof pat, 0x33);
    disk_pattern(g1, sizeof g1, 0x11);
    disk_pattern(g2, sizeof g2, 0x22);
    check("trim-write-setup", pwrite(disk_fd, pat, sizeof pat, TLBA * 512) == (ssize_t)sizeof pat);
    check("trim-guard1-setup", pwrite(disk_fd, g1, sizeof g1, (TLBA - 1) * 512) == sizeof g1);
    check("trim-guard2-setup", pwrite(disk_fd, g2, sizeof g2, (TLBA + TN) * 512) == sizeof g2);
    check("trim-fsync-setup", !fsync(disk_fd));
    u64 before = file_blocks(disk_fd);
    ahci_trim(P0, CLB0, CT0, 4, TRIM_E(TLBA, TN), TRIM_E(TLBA + TN, 0)); // the zero-count entry must not touch g2
    eq("trim-ci", ahci_r(P0 + 0x38), 0);
    eq("trim-tfd", ahci_r(P0 + 0x20), 0x50);
    eq("trim-done", hdr_done(CLB0, 4), 512);
    check("trim-is", ahci_r(P0 + 0x10) & 1);
    eq("trim-fis", ram[FB0 + 0x40], 0x34);
    eq("trim-fis-err", ram[FB0 + 0x43], 0);
    u64 after = file_blocks(disk_fd);
    check("trim-frees-blocks", before > after && before - after >= TN * 512 / 512);
    eq("trim-pread", pread(disk_fd, back, sizeof back, TLBA * 512), sizeof back);
    check("trimmed-reads-zero", all_zero(back, sizeof back));
    eq("trim-guard1-pread", pread(disk_fd, gb, sizeof gb, (TLBA - 1) * 512), sizeof gb);
    check("trim-guard1-unchanged", !memcmp(gb, g1, sizeof g1));
    eq("trim-guard2-pread", pread(disk_fd, gb, sizeof gb, (TLBA + TN) * 512), sizeof gb);
    check("trim-guard2-unchanged", !memcmp(gb, g2, sizeof g2));
    ahci_w(P0 + 0x10, 0xffffffff);

    // Zero-count and all-zero entries alone: success, nothing freed, the named sector keeps its data.
    disk_pattern(g1, sizeof g1, 0x44);
    check("trim-zero-setup", pwrite(disk_fd, g1, sizeof g1, 0x1100ull * 512) == sizeof g1 && !fsync(disk_fd));
    before = file_blocks(disk_fd);
    ahci_trim(P0, CLB0, CT0, 4, TRIM_E(0x1100, 0), 0);
    eq("trim-zero-ci", ahci_r(P0 + 0x38), 0);
    eq("trim-zero-tfd", ahci_r(P0 + 0x20), 0x50);
    eq("trim-zero-blocks", file_blocks(disk_fd), before);
    eq("trim-zero-pread", pread(disk_fd, gb, sizeof gb, 0x1100ull * 512), sizeof gb);
    check("trim-zero-unchanged", !memcmp(gb, g1, sizeof g1));
    ahci_w(P0 + 0x10, 0xffffffff);

    // A range running past the end is clamped to the last whole block; a range wholly past it does nothing.
    u64 elast = DISK_SECTORS - 8;
    u8 ep[4096], eb[4096];
    disk_pattern(ep, sizeof ep, 0x55);
    disk_pattern(g1, sizeof g1, 0x66);
    check("trim-end-setup", pwrite(disk_fd, ep, sizeof ep, elast * 512) == sizeof ep);
    check("trim-end-guard-setup", pwrite(disk_fd, g1, sizeof g1, (elast - 1) * 512) == sizeof g1 && !fsync(disk_fd));
    before = file_blocks(disk_fd);
    ahci_trim(P0, CLB0, CT0, 4, TRIM_E(elast, 16), TRIM_E(DISK_SECTORS + 1000, 100));
    eq("trim-end-ci", ahci_r(P0 + 0x38), 0);
    eq("trim-end-tfd", ahci_r(P0 + 0x20), 0x50);
    after = file_blocks(disk_fd);
    check("trim-end-frees-blocks", before > after && before - after >= 4096 / 512);
    eq("trim-end-pread", pread(disk_fd, eb, sizeof eb, elast * 512), sizeof eb);
    check("trim-end-zero", all_zero(eb, sizeof eb));
    eq("trim-end-guard-pread", pread(disk_fd, gb, sizeof gb, (elast - 1) * 512), sizeof gb);
    check("trim-end-guard-unchanged", !memcmp(gb, g1, sizeof g1));
    ahci_w(P0 + 0x10, 0xffffffff);

    // Unaligned ranges round inward: only whole 4096-byte blocks inside the range are freed.
    static u8 upat[24 * 512], uback[24 * 512];
    disk_pattern(upat, sizeof upat, 0x77);
    check("trim-unaligned-setup", pwrite(disk_fd, upat, sizeof upat, 0x2000ull * 512) == (ssize_t)sizeof upat && !fsync(disk_fd));
    before = file_blocks(disk_fd);
    ahci_trim(P0, CLB0, CT0, 4, TRIM_E(0x2004, 16), 0); // sectors 0x2004..0x2013; only 0x2008..0x200f is a whole block inside it
    eq("trim-unaligned-ci", ahci_r(P0 + 0x38), 0);
    eq("trim-unaligned-tfd", ahci_r(P0 + 0x20), 0x50);
    after = file_blocks(disk_fd);
    check("trim-unaligned-frees-one-block", before > after && before - after >= 4096 / 512);
    eq("trim-unaligned-pread", pread(disk_fd, uback, sizeof uback, 0x2000ull * 512), sizeof uback);
    check("trim-unaligned-edge-lo", !memcmp(uback, upat, 4096));
    check("trim-unaligned-middle-zero", all_zero(uback + 4096, 4096));
    check("trim-unaligned-edge-hi", !memcmp(uback + 8192, upat + 8192, 4096));
    ahci_w(P0 + 0x10, 0xffffffff);

    // TRIM on the CD (read-only) is refused like a write to it.
    ahci_trim(P1, CLB1, CT1, 2, TRIM_E(0, 8), 0);
    check("trim-cd-error", (ahci_r(P1 + 0x10) & (1u << 30)) && ram[FB1 + 0x42] == 0x51 && ram[FB1 + 0x43] == 4);
    ahci_restart(P1);
    ahci_w(P1 + 0x10, 0xffffffff);

    // COUNT 0 (no range blocks, not 65536) and COUNT above IDENTIFY word 105 (8) abort and free nothing.
    for (int bad = 0; bad < 2; bad++) {
        disk_pattern(g1, sizeof g1, 0x55 + bad);
        check("trim-count-setup", pwrite(disk_fd, g1, sizeof g1, 0x1200ull * 512) == sizeof g1 && !fsync(disk_fd));
        before = file_blocks(disk_fd);
        u8 *pay = ram + 0x97000;
        memset(pay, 0, 512);
        put64le(pay, TRIM_E(0x1200, 8));
        cmd_setup(CLB0, 4, CT0, 0x06, 1, 0, bad ? 9 : 0, 1, 1);
        prd_set(CT0, 0, 0x97000, 512);
        ahci_issue(P0, 4);
        check(bad ? "trim-count9-error" : "trim-count0-error", (ahci_r(P0 + 0x10) & (1u << 30)) && ram[FB0 + 0x42] == 0x51);
        eq("trim-count-blocks", file_blocks(disk_fd), before);
        eq("trim-count-pread", pread(disk_fd, gb, sizeof gb, 0x1200ull * 512), sizeof gb);
        check("trim-count-unchanged", !memcmp(gb, g1, sizeof g1));
        ahci_restart(P0);
        ahci_w(P0 + 0x10, 0xffffffff);
    }
}

static void cd2_event(int event, int present) {
    u8 *b = cd_do(P2, CLB2, CT2, (u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8}, 0x50);
    eq("cd2-event-class", b[2], 4);
    eq("cd2-event-code", b[4], event);
    eq("cd2-event-status", b[5], present ? 2 : 0);
}
static void cd2_tur_error(int key, int asc) {
    cd_do(P2, CLB2, CT2, (u8[16]){0}, (key << 12) | 0x51);
    u8 *b = cd_do(P2, CLB2, CT2, (u8[16]){3, 0, 0, 0, 18}, 0x50);
    eq("cd2-sense-key", b[2], key);
    eq("cd2-sense-asc", b[12], asc);
    eq("cd2-sense-ascq", b[13], 0);
}
static void test_cd2_swap(void);
static void test_optical_drives(void) {
    char diskpath[] = "build/dev_cd2disk_XXXXXX";
    int dfd = mkstemp(diskpath);
    check("cd2-disk-temp", dfd >= 0);
    if (dfd < 0)
        return;
    if (ftruncate(dfd, DISK_SECTORS * 512ull))
        perror("cd2 disk");
    close(dfd);
    setenv("CD2", paths[3], 1);
    Q35 m = {.code = paths[0], .disk = diskpath, .cd = paths[3], .high = HIGH_RAM};
    q35_init(&c, &m);
    unsetenv("CD2");
    unlink(diskpath);
    pci_w(0, 0xfa, 4, 2, 0x0006);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    test_cd2_swap();

    // A gap must not shift CD4 down into another drive's port.
    setenv("CD4", paths[3], 1);
    m.disk = NULL;
    q35_init(&c, &m);
    pci_w(0, 0xfa, 4, 2, 0x0006);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    eq("cd4-only-pi", ahci_r(0x0c), 0x43);
    eq("cd4-only-np", ahci_r(0) & 31, 6);
    eq("cd4-no-cd3", q35_cd3(NULL), ENODEV);
    setenv("CD2", paths[3], 1);
    setenv("CD3", paths[0], 1);
    m.disk2 = paths[4], m.disk3 = paths[5];
    q35_init(&c, &m);
    unsetenv("CD2");
    unsetenv("CD3");
    unsetenv("CD4");
    pci_w(0, 0xfa, 4, 2, 0x0006);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    eq("all-ports-pi", ahci_r(0x0c), 0x7f);
    eq("all-disk2", ahci_r(P3 + 0x24), 0x101);
    eq("all-disk3", ahci_r(P4 + 0x24), 0x101);
    for (int i = 0; i < 2; i++) {
        u32 base = i ? P6 : P5;
        int (*change)(const char *) = i ? q35_cd4 : q35_cd3;
        eq("extra-cd-signature", ahci_r(base + 0x24), 0xeb140101);
        ahci_port_setup(base, CLB2, FB2, 0);
        u64 rd = q35_disk_read_bytes(), wr = q35_disk_write_bytes();
        // Two blocks requested, but the PRD only accepts one.
        eq("extra-cd-read", cd_do(base, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 2}, 0x50)[0], i ? 7 : 0);
        eq("extra-cd-eject", change(NULL), 0);
        eq("extra-cd-link", ahci_r(base + 0x28), 0x133);
        eq("extra-cd-pi", ahci_r(0x0c), 0x7f);
        cd_do(base, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x2051);
        eq("extra-cd-insert", change(paths[3]), 0);
        cd_do(base, CLB2, CT2, (u8[16]){0}, 0x6051);
        eq("extra-cd-read12", cd_do(base, CLB2, CT2, (u8[16]){0xa8, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
        eq("extra-cd-read-total", q35_disk_read_bytes() - rd, 4096);
        eq("extra-cd-write-total", q35_disk_write_bytes(), wr);
    }

    // Resume must preserve an empty CD3 tray and CD4's loaded disc.
    char snap[] = "build/dev_optical_XXXXXX";
    int fd = mkstemp(snap);
    check("optical-temp", fd >= 0);
    if (fd < 0) return;
    close(fd);
    eq("optical-empty", q35_cd3(NULL), 0);
    u64 before = q35_disk_read_bytes();
    Snap *ss = snap_create(snap);
    check("optical-create", ss != NULL);
    if (ss) {
        eq("optical-between", q35_cd4(paths[3]), 0); // a snapshot in the pause has the new disc
        q35_save(ss);
        eq("optical-close", snap_close(ss), 0);
        cd_do(P6, CLB2, CT2, (u8[16]){0}, 0x6051); // the disc is new
        cd_do(P6, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50);
        eq("optical-change3", q35_cd3(paths[3]), 0);
        eq("optical-change4", q35_cd4(NULL), 0);
        q35_reset();
        ss = snap_open(snap);
        check("optical-open", ss != NULL);
        if (ss) {
            q35_load(ss);
            snap_close(ss);
            eq("optical-restored-read", q35_disk_read_bytes(), before);
            eq("optical-restored-pi", ahci_r(0x0c), 0x7f);
            cd_do(P5, CLB2, CT2, (u8[16]){0}, 0x2051);
            cd_do(P6, CLB2, CT2, (u8[16]){0}, 0x6051);
            eq("optical-restored-disc", cd_do(P6, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
        }
    }
    unlink(snap);
}
static void test_cd2_swap(void) {
    ahci_port_setup(P2, CLB2, FB2, 0);
    eq("cd2-eject-empty", q35_cd2(NULL), 0);
    eq("cd2-eject-empty-link", ahci_r(P2 + 0x28), 0x133);
    cd2_tur_error(2, 0x3a);
    eq("cd2-insert", q35_cd2(paths[3]), 0);
    cd2_event(2, 1);
    cd2_event(0, 1);
    cd2_tur_error(6, 0x28);
    eq("cd2-read-insert", cd_do(P2, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
    check("cd2-invalid-image", q35_cd2(".") != 0);
    eq("cd2-read-after-failed-swap", cd_do(P2, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
    eq("cd2-replace", q35_cd2(paths[0]), 0);
    cd2_tur_error(2, 0x3a);
    cd_arrives(P2, CLB2, CT2);
    cd2_tur_error(6, 0x28);
    cd2_event(2, 1);
    eq("cd2-read-replacement", cd_do(P2, CLB2, CT2, (u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 0);
    cd_do(P2, CLB2, CT2, (u8[16]){0x1b, 0, 0, 0, 2}, 0x50);
    cd2_tur_error(2, 0x3a);
    cd2_event(3, 0);
    cd2_tur_error(2, 0x3a);
}
static void test_ahci(void) {
    eq("ahci-cap", ahci_r(0), 0x81341f04); // NP = 4: ports 0..4 (this setup gives DISK2 and DISK3, no CD2)
    eq("ahci-ghc-reset", ahci_r(4), 0x80000000);
    eq("ahci-pi", ahci_r(0x0c), 0x1b); // ports 0, 1, 3 and 4 implemented
    eq("ahci-version", ahci_r(0x10), 0x10300);
    eq("ahci-p0-sig", ahci_r(P0 + 0x24), 0x101);
    eq("ahci-p1-sig", ahci_r(P1 + 0x24), 0xeb140101);
    eq("ahci-p0-ssts", ahci_r(P0 + 0x28), 0x133);
    eq("ahci-p1-ssts", ahci_r(P1 + 0x28), 0x133);
    check("ahci-ncq-not-offered", !(ahci_r(0) & (1u << 30)));

    ahci_port_setup(P0, CLB0, FB0, 0);
    ahci_port_setup(P1, CLB1, FB1, 0);
    eq("ahci-p0-clb", ahci_r(P0), CLB0);
    eq("ahci-p0-fb", ahci_r(P0 + 8), FB0);
    eq("ahci-p1-clb", ahci_r(P1), CLB1);
    check("ahci-fis-recv-running", (ahci_r(P0 + 0x18) & 0x4000) && (ahci_r(P0 + 0x18) & 0x8000));

    ahci_identify(P0, CLB0, FB0, 0xec, 0, 0, DISK_SECTORS, "SF0001");
    ahci_identify(P1, CLB1, FB1, 0xa1, 0, 1, 0, "SF0002");

    // Known: ATAPI capability bit 24 is not implemented and writable.
    u32 p1cmd = ahci_r(P1 + 0x18), p0cmd = ahci_r(P0 + 0x18);
    ahci_w(P0 + 0x18, p0cmd | (1u << 24));
    u32 p0atapi = ahci_r(P0 + 0x18) & (1u << 24);
    ahci_w(P0 + 0x18, p0cmd & ~(1u << 24));
    must("ahci-pxcmd-atapi-ro", "AHCI 1.3.1 §3.3.1 PxCMD bit 24 ATAPI (read-only, set for ATAPI devices)",
          (p1cmd & (1u << 24)) && !p0atapi);

    // Known: PxSACT is implemented even when CAP.SNCQ is clear.
    ahci_w(P0 + 0x34, 1);
    u32 sact = ahci_r(P0 + 0x34);
    ahci_restart(P0);
    known("ahci-sact-without-ncq", "AHCI 1.3.1 §3.3.6 PxSACT (offset 34h; absent when CAP.SNCQ is 0)", sact == 0);
    ahci_w(P0 + 0x10, 0xffffffff);

    // FPDMA QUEUED is refused because NCQ is not offered.
    u64 ct = 0x52000;
    cmd_setup(CLB0, 1, ct, 0x60, 0, 0, 1, 1, 0);
    prd_set(ct, 0, 0x90000, 512);
    ahci_issue(P0, 1);
    check("ahci-fpdma-rejected", (ahci_r(P0 + 0x10) & (1u << 30)) && ram[FB0 + 0x40] == 0x34 && ram[FB0 + 0x42] == 0x51);
    ahci_restart(P0);
    ahci_w(P0 + 0x10, 0xffffffff);

    // 48-bit LBA and 64-bit guest DMA read with odd, page-crossing PRDs.
    u8 disk_rd[2048], got[4096];
    disk_pattern(disk_rd, sizeof disk_rd, 11);
    check("disk-pwrite-setup", pwrite(disk_fd, disk_rd, sizeof disk_rd, READ_LBA * 512) == (ssize_t)sizeof disk_rd);
    u64 hct = 0x100100000ull;
    cmd_setup(CLB0, 2, hct, 0x25, 0, READ_LBA, 4, 4, 0);
    prd_set(hct, 0, 0x100003f80ull, 513);
    prd_set(hct, 1, 0x80f01ull, 777);
    prd_set(hct, 2, 0x100029f00ull, 259);
    prd_set(hct, 3, 0x100035f01ull, 499);
    ahci_issue(P0, 2);
    eq("disk-read48-ci", ahci_r(P0 + 0x38), 0);
    eq("disk-read48-done", hdr_done(CLB0, 2), 2048);
    eq("disk-read48-tfd", ahci_r(P0 + 0x20), 0x50);
    eq("disk-read48-fis", ram[FB0 + 0x40], 0x34);
    eq("disk-read48-fis-err", ram[FB0 + 0x43], 0);
    check("disk-read48-is", ahci_r(P0 + 0x10) & 1);
    gather_prds(hct, 4, got, 2048);
    check("disk-read48-data", !memcmp(got, disk_rd, 2048));
    ahci_w(P0 + 0x10, 0xffffffff);

    // 48-bit LBA write with odd PRDs, then read back through the device.
    u8 disk_wr[1536], back[1536];
    disk_pattern(disk_wr, sizeof disk_wr, 0x5a);
    cmd_setup(CLB0, 3, hct, 0x35, 0, WRITE_LBA, 3, 4, 1);
    prd_set(hct, 0, 0x100040f00ull, 511);
    prd_set(hct, 1, 0x100053fffll, 1);
    prd_set(hct, 2, 0x100064f80ull, 513);
    prd_set(hct, 3, 0x100072f00ull, 511);
    scatter_prds(hct, 4, disk_wr, 1536);
    ahci_issue(P0, 3);
    eq("disk-write48-ci", ahci_r(P0 + 0x38), 0);
    eq("disk-write48-done", hdr_done(CLB0, 3), 1536);
    eq("disk-write48-tfd", ahci_r(P0 + 0x20), 0x50);
    check("disk-write48-is", ahci_r(P0 + 0x10) & 1);
    ssize_t nr = pread(disk_fd, back, sizeof back, WRITE_LBA * 512);
    eq("disk-write48-pread", nr, 1536);
    check("disk-write48-image", !memcmp(back, disk_wr, sizeof back));
    ahci_w(P0 + 0x10, 0xffffffff);

    // Read the written sectors back into a low, single PRD.
    cmd_setup(CLB0, 0, CT0, 0x25, 0, WRITE_LBA, 3, 1, 0);
    prd_set(CT0, 0, 0x92000, 1536);
    ahci_issue(P0, 0);
    eq("disk-readback-ci", ahci_r(P0 + 0x38), 0);
    eq("disk-readback-done", hdr_done(CLB0, 0), 1536);
    check("disk-readback-data", !memcmp(ram + 0x92000, disk_wr, 1536));
    ahci_w(P0 + 0x10, 0xffffffff);

    test_ahci_trim();

    // Error paths: out of range, bad opcode, ATAPI command on a disk.
    cmd_setup(CLB0, 1, CT0, 0x25, 0, DISK_SECTORS + 10, 1, 1, 0);
    prd_set(CT0, 0, 0x92000, 512);
    ahci_issue(P0, 1);
    check("disk-oob-error", (ahci_r(P0 + 0x10) & (1u << 30)) && (ahci_r(P0 + 0x20) & 0x1) && ((ahci_r(P0 + 0x20) >> 8) & 0xff) == 4);
    eq("disk-oob-fis-status", ram[FB0 + 0x42], 0x51);
    eq("disk-oob-fis-error", ram[FB0 + 0x43], 4);
    ahci_restart(P0);
    ahci_w(P0 + 0x10, 0xffffffff);

    cmd_setup(CLB0, 0, CT0, 0x99, 0, 0, 1, 1, 0);
    prd_set(CT0, 0, 0x92000, 512);
    ahci_issue(P0, 0);
    check("disk-bad-cmd-error", (ahci_r(P0 + 0x10) & (1u << 30)) && ram[FB0 + 0x43] == 4);
    ahci_restart(P0);
    ahci_w(P0 + 0x10, 0xffffffff);

    cmd_setup(CLB0, 0, CT0, 0xa0, 0, 0, 0, 1, 0);
    prd_set(CT0, 0, 0x92000, 512);
    ahci_issue(P0, 0);
    check("disk-packet-error", (ahci_r(P0 + 0x10) & (1u << 30)) && ram[FB0 + 0x43] == 4);
    ahci_restart(P0);
    ahci_w(P0 + 0x10, 0xffffffff);

    // ATAPI READ(10) with odd page-crossing PRDs.
    u8 cd_data[2048];
    for (int k = 0; k < 2048; k++)
        cd_data[k] = (u8)(2 * 2048 + k * 29 + 7);
    cmd_setup(CLB1, 1, CT1, 0xa0, 0, 0, 0, 2, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x28;
    put32be(ram + CT1 + 0x42, 2);
    ram[CT1 + 0x47] = 0, ram[CT1 + 0x48] = 1;
    prd_set(CT1, 0, 0x100080f00ull, 1025);
    prd_set(CT1, 1, 0x100090f80ull, 1023);
    ahci_issue(P1, 1);
    eq("atapi-read10-ci", ahci_r(P1 + 0x38), 0);
    eq("atapi-read10-done", hdr_done(CLB1, 1), 2048);
    eq("atapi-read10-tfd", ahci_r(P1 + 0x20), 0x50);
    check("atapi-read10-is", (ahci_r(P1 + 0x10) & 3) == 3);
    gather_prds(CT1, 2, got, 2048);
    check("atapi-read10-data", !memcmp(got, cd_data, 2048));
    ahci_w(P1 + 0x10, 0xffffffff);

    // Follow the little-endian catalog pointers through real ATAPI READ(10)s.
    u8 cdb[16] = {0x28, 0, 0, 0, 0, 17, 0, 0, 1};
    u8 *sector = cd_packet(cdb, 0x50);
    check("eltorito-boot", !memcmp(sector + 1, "CD001\1EL TORITO SPECIFICATION", 29));
    put32be(cdb + 2, get32le(sector + 71));
    sector = cd_packet(cdb, 0x50);
    u16 sum = 0;
    for (int k = 0; k < 32; k += 2)
        sum += get16le(sector + k);
    check("eltorito-efi", !sum && sector[1] == 0xef && sector[32] == 0x88 &&
          !sector[33] && get16le(sector + 38) == 4);
    put32be(cdb + 2, get32le(sector + 40));
    eq("eltorito-image", get16le(cd_packet(cdb, 0x50) + 510), 0xaa55);

    // ATAPI READ(12) into low memory.
    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0xa8;
    put32be(ram + CT1 + 0x42, 5);
    ram[CT1 + 0x49] = 1;
    prd_set(CT1, 0, 0x92000, 2048);
    ahci_issue(P1, 0);
    eq("atapi-read12-done", hdr_done(CLB1, 0), 2048);
    int ok12 = 1;
    for (int k = 0; k < 2048; k++)
        if (ram[0x92000 + k] != (u8)(5 * 2048 + k * 29 + 7))
            ok12 = 0;
    check("atapi-read12-data", ok12);
    ahci_w(P1 + 0x10, 0xffffffff);

    // ATAPI out of range READ(10) -> CHECK CONDITION, then REQUEST SENSE.
    cmd_setup(CLB1, 1, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x28;
    put32be(ram + CT1 + 0x42, CD_BLOCKS + 1);
    ram[CT1 + 0x47] = 0, ram[CT1 + 0x48] = 1;
    prd_set(CT1, 0, 0x92000, 2048);
    ahci_issue(P1, 1);
    check("atapi-oob-tfes", (ahci_r(P1 + 0x10) & (1u << 30)) && ahci_r(P1 + 0x20) == 0x5051);
    eq("atapi-oob-fis-status", ram[FB1 + 0x42], 0x51);
    eq("atapi-oob-fis-error", ram[FB1 + 0x43], 0x50);
    ahci_restart(P1);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x03;
    ram[CT1 + 0x44] = 18;
    prd_set(CT1, 0, 0x93000, 18);
    ahci_issue(P1, 0);
    eq("atapi-sense-done", hdr_done(CLB1, 0), 18);
    eq("atapi-sense-key", ram[0x93002], 5);
    eq("atapi-sense-asc", ram[0x9300c], 0x21);
    eq("atapi-sense-ascq", ram[0x9300d], 0);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x03;
    ram[CT1 + 0x44] = 18;
    prd_set(CT1, 0, 0x93000, 18);
    ahci_issue(P1, 0);
    eq("atapi-sense-cleared", ram[0x93002], 0);
    ahci_w(P1 + 0x10, 0xffffffff);

    // INQUIRY, READ CAPACITY, MODE SENSE(6), GET CONFIGURATION, GET EVENT,
    // READ TOC(MSF), and invalid opcode.
    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x12;
    ram[CT1 + 0x44] = 36;
    prd_set(CT1, 0, 0x93000, 36);
    ahci_issue(P1, 0);
    eq("atapi-inquiry-done", hdr_done(CLB1, 0), 36);
    check("atapi-inquiry-vendor", !memcmp(ram + 0x93008, "SUPERFST", 8));
    check("atapi-inquiry-product", !memcmp(ram + 0x93010, "DVD-ROM", 7));
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x25;
    prd_set(CT1, 0, 0x93000, 8);
    ahci_issue(P1, 0);
    eq("atapi-capacity-blocks", get32be(ram + 0x93000), CD_BLOCKS - 1);
    eq("atapi-capacity-size", get32be(ram + 0x93004), 2048);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    memset(ram + 0x93000, 0xaa, 32);
    ram[CT1 + 0x40] = 0x9e;
    ram[CT1 + 0x41] = 0x10;
    ram[CT1 + 0x4d] = 32;
    prd_set(CT1, 0, 0x93000, 32);
    ahci_issue(P1, 0);
    eq("atapi-cap16-hi", get32be(ram + 0x93000), 0);
    eq("atapi-cap16-lo", get32be(ram + 0x93004), CD_BLOCKS - 1);
    eq("atapi-cap16-size", get32be(ram + 0x93008), 2048);
    eq("atapi-cap16-tail", get32be(ram + 0x9300c), 0);
    eq("atapi-cap16-done", hdr_done(CLB1, 0), 32);
    ahci_w(P1 + 0x10, 0xffffffff);

    {
        u8 exp[32] = {0};
        put32be(exp + 4, CD_BLOCKS - 1);
        put32be(exp + 8, 2048);
        static const u32 lens[] = {0, 1, 8, 12, 31};
        for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
            u32 len = lens[i];
            cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
            memset(ram + CT1 + 0x40, 0, 16);
            memset(ram + 0x93000, 0xaa, 32);
            ram[CT1 + 0x40] = 0x9e;
            ram[CT1 + 0x41] = 0x10;
            put32be(ram + CT1 + 0x4a, len);
            prd_set(CT1, 0, 0x93000, len ? len : 32);
            ahci_issue(P1, 0);
            check("atapi-cap16-short-ok", !(ahci_r(P1 + 0x10) & (1u << 30)));
            eq("atapi-cap16-short-done", hdr_done(CLB1, 0), len);
            if (len)
                check("atapi-cap16-short-data", !memcmp(ram + 0x93000, exp, len));
            for (u32 k = len; k < 32; k++)
                eq("atapi-cap16-short-guard", ram[0x93000 + k], 0xaa);
            ahci_w(P1 + 0x10, 0xffffffff);
        }
    }

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x9e;
    ram[CT1 + 0x41] = 0x11; // unsupported service action
    put32be(ram + CT1 + 0x4a, 32);
    prd_set(CT1, 0, 0x93000, 32);
    ahci_issue(P1, 0);
    check("atapi-cap16-badsa-err", (ahci_r(P1 + 0x10) & (1u << 30)) && ram[FB1 + 0x42] == 0x51 && ram[FB1 + 0x43] == 0x50);
    ahci_restart(P1);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    memset(ram + 0x93000, 0, 18);
    ram[CT1 + 0x40] = 0x03;
    ram[CT1 + 0x44] = 18;
    prd_set(CT1, 0, 0x93000, 18);
    ahci_issue(P1, 0);
    eq("atapi-cap16-badsa-sk", ram[0x93002], 5);
    eq("atapi-cap16-badsa-asc", ram[0x9300c], 0x24);
    eq("atapi-cap16-badsa-ascq", ram[0x9300d], 0);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x1a, ram[CT1 + 0x42] = 0x3f, ram[CT1 + 0x44] = 255;
    prd_set(CT1, 0, 0x93000, 64);
    ahci_issue(P1, 0);
    eq("atapi-modesense6-len", ram[0x93000], 35);
    eq("atapi-modesense6-page1", ram[0x93004], 1);
    eq("atapi-modesense6-page2a", ram[0x93010], 0x2a);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x46, ram[CT1 + 0x41] = 0, ram[CT1 + 0x42] = 0, ram[CT1 + 0x43] = 0;
    ram[CT1 + 0x47] = 0, ram[CT1 + 0x48] = 0x40;
    prd_set(CT1, 0, 0x93000, 64);
    ahci_issue(P1, 0);
    check("atapi-getconfig-len", get32be(ram + 0x93000) > 0);
    eq("atapi-getconfig-profile", ram[0x93007], 0x10);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x4a, ram[CT1 + 0x41] = 1, ram[CT1 + 0x44] = 0x10;
    ram[CT1 + 0x47] = 0, ram[CT1 + 0x48] = 8;
    prd_set(CT1, 0, 0x93000, 8);
    ahci_issue(P1, 0);
    eq("atapi-event-len", ram[0x93001], 6);
    eq("atapi-event-changed", ram[0x93004], 2);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0x43, ram[CT1 + 0x41] = 2, ram[CT1 + 0x42] = 0;
    ram[CT1 + 0x47] = 0, ram[CT1 + 0x48] = 0x30;
    prd_set(CT1, 0, 0x93000, 0x30);
    ahci_issue(P1, 0);
    u32 lb = 0x93000 + 12;
    eq("atapi-toc-leadout-s", ram[lb + 6], 2);
    eq("atapi-toc-leadout-f", ram[lb + 7], (CD_BLOCKS + 150) % 75);
    eq("atapi-toc-msf-track1-m", ram[0x93004 + 5], 0);
    eq("atapi-toc-msf-track1-s", ram[0x93004 + 6], 2);
    eq("atapi-toc-msf-track1-f", ram[0x93004 + 7], 0);
    ahci_w(P1 + 0x10, 0xffffffff);

    cmd_setup(CLB1, 0, CT1, 0xa0, 0, 0, 0, 1, 0);
    memset(ram + CT1 + 0x40, 0, 16);
    ram[CT1 + 0x40] = 0xfe;
    prd_set(CT1, 0, 0x93000, 64);
    ahci_issue(P1, 0);
    check("atapi-bad-opcode", (ahci_r(P1 + 0x10) & (1u << 30)) && ram[FB1 + 0x43] == 0x50);
    ahci_restart(P1);
    ahci_w(P1 + 0x10, 0xffffffff);

    test_cd_swap();
    eq("cd3-absent-eject", q35_cd3(NULL), ENODEV);
    eq("cd4-absent-insert", q35_cd4(paths[3]), ENODEV);
    eq("cd3-absent-link", ahci_r(P5 + 0x28), 0);
    eq("cd4-absent-link", ahci_r(P6 + 0x28), 0);
    eq("cd2-absent-eject", q35_cd2(NULL), ENODEV);
    eq("cd2-absent-insert", q35_cd2(paths[3]), ENODEV);

    // PxSCTL COMRESET completion sets DIAG_X and PCS, and SERR W1C clears PCS.
    ahci_w(P0 + 0x2c, 1);
    ahci_w(P0 + 0x2c, 0);
    check("ahci-comreset-serr", ahci_r(P0 + 0x30) & (1u << 26));
    check("ahci-comreset-pcs", ahci_r(P0 + 0x10) & (1u << 6));
    ahci_w(P0 + 0x30, 1u << 26);
    check("ahci-serr-w1c", !(ahci_r(P0 + 0x30) & (1u << 26)) && !(ahci_r(P0 + 0x10) & (1u << 6)));
    ahci_w(P0 + 0x10, 0xffffffff);

    // A PRDT shorter than the transfer must not consume entries past PRDTL.
    u64 shortct = 0x53000;
    cmd_setup(CLB0, 5, shortct, 0xec, 0, 0, 0, 2, 0);
    prd_set(shortct, 0, 0x94000, 256);
    prd_set(shortct, 1, 0x94200, 256);
    memset(ram + 0x94000, 0, 512);
    u64 shp = CLB0 + 5 * 32;
    u32 shdw = get32le(ram + shp);
    put32le(ram + shp, (shdw & ~(0x7ffu << 21)) | (1u << 21)); // PRDTL = 1
    ahci_w(P0 + 0x10, 0xffffffff);
    ahci_issue(P0, 5);
    ahci_restart(P0);
    ahci_w(P0 + 0x10, 0xffffffff);

    // FLUSH CACHE and FLUSH CACHE EXT succeed on the disk; q35_flush (the clean-stop path) leaves the image intact.
    cmd_setup(CLB0, 6, CT0, 0xe7, 0, 0, 0, 0, 0);
    ahci_issue(P0, 6);
    eq("disk-flush-ci", ahci_settle(P0), 0);
    eq("disk-flush-tfd", ahci_r(P0 + 0x20), 0x50);
    eq("disk-flush-done", hdr_done(CLB0, 6), 0);
    check("disk-flush-is", ahci_r(P0 + 0x10) & 1);
    ahci_w(P0 + 0x10, 0xffffffff);
    cmd_setup(CLB0, 7, CT0, 0xea, 0, 0, 0, 0, 0);
    ahci_issue(P0, 7);
    eq("disk-flush-ext-ci", ahci_settle(P0), 0);
    eq("disk-flush-ext-tfd", ahci_r(P0 + 0x20), 0x50);
    check("disk-flush-ext-is", ahci_r(P0 + 0x10) & 1);
    ahci_w(P0 + 0x10, 0xffffffff);
    q35_flush();
    nr = pread(disk_fd, back, sizeof back, WRITE_LBA * 512);
    eq("disk-q35-flush-pread", nr, sizeof back);
    check("disk-q35-flush-image", !memcmp(back, disk_wr, sizeof back));

    // GHC IE and AHCI reset.
    ahci_w(4, 2);
    eq("ahci-ghc-ie", ahci_r(4), 0x80000002);
    ahci_w(P0 + 0x14, 1);
    eq("ahci-pxie", ahci_r(P0 + 0x14), 1);
    ahci_w(4, 1);
    eq("ahci-global-reset", ahci_r(4), 0x80000000);
    eq("ahci-reset-p0cmd", ahci_r(P0 + 0x18), 6);
    eq("ahci-reset-pie", ahci_r(P0 + 0x14), 0);
}

/* ---- AHCI extra disks: DISK2 on port 3, DISK3 on port 4 ---- */
static void test_extra_disks(void) {
    u64 rd = q35_disk_read_bytes(), wr = q35_disk_write_bytes();
    eq("ahci-cap-np-extra", ahci_r(0) & 0x1f, 4);
    eq("ahci-pi-extra", ahci_r(0x0c), 0x1b); // ports 0, 1, 3, 4; bit 2 (CD2) clear in this setup
    check("ahci-pi-no-cd2", !(ahci_r(0x0c) & 4));
    eq("ahci-p3-sig", ahci_r(P3 + 0x24), 0x101);
    eq("ahci-p4-sig", ahci_r(P4 + 0x24), 0x101);
    eq("ahci-p3-ssts", ahci_r(P3 + 0x28), 0x133);
    eq("ahci-p4-ssts", ahci_r(P4 + 0x28), 0x133);

    ahci_port_setup(P3, CLB3, FB3, 0);
    ahci_port_setup(P4, CLB4, FB4, 0);
    ahci_identify(P3, CLB3, FB3, 0xec, 0, 0, DISK2_SECTORS, "SF0004");
    ahci_identify(P4, CLB4, FB4, 0xec, 0, 0, DISK3_SECTORS, "SF0005");

    // The same LBA on both extra disks, with different data: each write must land in its own image.
    u8 p2[1024], p3[1024], back[1024];
    disk_pattern(p2, sizeof p2, 0x22);
    disk_pattern(p3, sizeof p3, 0x77);
    cmd_setup(CLB3, 0, CT3, 0x35, 0, EXTRA_LBA, 2, 1, 1);
    prd_set(CT3, 0, 0x95000, sizeof p2);
    scatter_prds(CT3, 1, p2, sizeof p2);
    ahci_issue(P3, 0);
    eq("disk2-write-ci", ahci_r(P3 + 0x38), 0);
    eq("disk2-write-done", hdr_done(CLB3, 0), sizeof p2);
    eq("disk2-write-tfd", ahci_r(P3 + 0x20), 0x50);
    check("disk2-write-is", ahci_r(P3 + 0x10) & 1);
    eq("disk2-write-pread", pread(disk2_fd, back, sizeof back, EXTRA_LBA * 512), sizeof back);
    check("disk2-write-image", !memcmp(back, p2, sizeof back));
    ahci_w(P3 + 0x10, 0xffffffff);

    cmd_setup(CLB4, 0, CT4, 0x35, 0, EXTRA_LBA, 2, 1, 1);
    prd_set(CT4, 0, 0x95000, sizeof p3);
    scatter_prds(CT4, 1, p3, sizeof p3);
    ahci_issue(P4, 0);
    eq("disk3-write-ci", ahci_r(P4 + 0x38), 0);
    eq("disk3-write-done", hdr_done(CLB4, 0), sizeof p3);
    eq("disk3-write-tfd", ahci_r(P4 + 0x20), 0x50);
    check("disk3-write-is", ahci_r(P4 + 0x10) & 1);
    eq("disk3-write-pread", pread(disk3_fd, back, sizeof back, EXTRA_LBA * 512), sizeof back);
    check("disk3-write-image", !memcmp(back, p3, sizeof back));
    ahci_w(P4 + 0x10, 0xffffffff);

    // Neither write touched the main disk at the same LBA.
    eq("disk-extra-main-pread", pread(disk_fd, back, sizeof back, EXTRA_LBA * 512), sizeof back);
    int main_clean = 1;
    for (int k = 0; k < (int)sizeof back; k++)
        if (back[k])
            main_clean = 0;
    check("disk-extra-main-untouched", main_clean);

    // Read both back through the device.
    cmd_setup(CLB3, 0, CT3, 0x25, 0, EXTRA_LBA, 2, 1, 0);
    prd_set(CT3, 0, 0x96000, sizeof p2);
    ahci_issue(P3, 0);
    eq("disk2-read-ci", ahci_r(P3 + 0x38), 0);
    check("disk2-read-data", !memcmp(ram + 0x96000, p2, sizeof p2));
    ahci_w(P3 + 0x10, 0xffffffff);
    cmd_setup(CLB4, 0, CT4, 0x25, 0, EXTRA_LBA, 2, 1, 0);
    prd_set(CT4, 0, 0x96000, sizeof p3);
    ahci_issue(P4, 0);
    eq("disk3-read-ci", ahci_r(P4 + 0x38), 0);
    check("disk3-read-data", !memcmp(ram + 0x96000, p3, sizeof p3));
    ahci_w(P4 + 0x10, 0xffffffff);

    // TRIM on DISK2 frees its own image; the same range on DISK3 keeps its data.
    u8 xp[4096], xb[4096];
    disk_pattern(xp, sizeof xp, 0x19);
    disk_pattern(p3, sizeof p3, 0x28);
    check("disk2-trim-setup", pwrite(disk2_fd, xp, sizeof xp, 0x4000ull * 512) == sizeof xp && !fsync(disk2_fd));
    check("disk3-trim-setup", pwrite(disk3_fd, p3, sizeof p3, 0x4000ull * 512) == sizeof p3 && !fsync(disk3_fd));
    u64 xbefore = file_blocks(disk2_fd);
    ahci_trim(P3, CLB3, CT3, 1, TRIM_E(0x4000, 8), 0);
    eq("disk2-trim-ci", ahci_r(P3 + 0x38), 0);
    eq("disk2-trim-tfd", ahci_r(P3 + 0x20), 0x50);
    eq("disk2-trim-done", hdr_done(CLB3, 1), 512);
    u64 xafter = file_blocks(disk2_fd);
    check("disk2-trim-frees-blocks", xbefore > xafter && xbefore - xafter >= 4096 / 512);
    eq("disk2-trim-pread", pread(disk2_fd, xb, sizeof xb, 0x4000ull * 512), sizeof xb);
    check("disk2-trim-zero", all_zero(xb, sizeof xb));
    eq("disk3-trim-pread", pread(disk3_fd, xb, sizeof p3, 0x4000ull * 512), sizeof p3);
    check("disk3-trim-untouched", !memcmp(xb, p3, sizeof p3));
    ahci_w(P3 + 0x10, 0xffffffff);

    // FLUSH CACHE succeeds on an extra disk too.
    cmd_setup(CLB3, 1, CT3, 0xe7, 0, 0, 0, 0, 0);
    ahci_issue(P3, 1);
    eq("disk2-flush-ci", ahci_settle(P3), 0);
    eq("bytes-extra-read", q35_disk_read_bytes() - rd, sizeof p2 + sizeof p3);
    eq("bytes-extra-write", q35_disk_write_bytes() - wr, sizeof p2 + sizeof p3);
    eq("disk2-flush-tfd", ahci_r(P3 + 0x20), 0x50);
    ahci_w(P3 + 0x10, 0xffffffff);

    // Suspend with a flush unanswered on DISK2 and DISK3 idle: both ports come back, and the flush runs again.
    char snap[] = "build/dev_extra_XXXXXX";
    int fd = mkstemp(snap);
    check("extra-snap-temp", fd >= 0);
    if (fd < 0)
        return;
    close(fd);
    ahci_w(P3 + 0x14, 1);
    ahci_issue(P3, 1);
    eq("extra-snap-under-way", ahci_r(P3 + 0x38), 2); // only the first core's poll answers it
    Snap *ss = snap_create(snap);
    if (ss)
        q35_save(ss);
    check("extra-snap-save", ss && !snap_close(ss));
    q35_reset();
    eq("extra-snap-reset", ahci_r(P3 + 0x00), 0);
    ss = snap_open(snap);
    check("extra-snap-open", ss != NULL);
    if (ss) {
        q35_load(ss);
        snap_close(ss);
        eq("extra-snap-clb3", ahci_r(P3 + 0x00), CLB3);
        eq("extra-snap-fb3", ahci_r(P3 + 0x08), FB3);
        eq("extra-snap-ie3", ahci_r(P3 + 0x14), 1);
        check("extra-snap-running3", ahci_r(P3 + 0x18) & 0x8000);
        eq("extra-snap-ci3", ahci_r(P3 + 0x38), 2);
        eq("extra-snap-clb4", ahci_r(P4 + 0x00), CLB4);
        check("extra-snap-running4", ahci_r(P4 + 0x18) & 0x8000);
        eq("extra-snap-flush", ahci_settle(P3), 0);
        eq("extra-snap-tfd", ahci_r(P3 + 0x20), 0x50);
        eq("extra-snap-interrupt", ahci_r(8) >> 3 & 1, 1);
        ahci_identify(P3, CLB3, FB3, 0xec, 0, 0, DISK2_SECTORS, "SF0004");
        ahci_identify(P4, CLB4, FB4, 0xec, 0, 0, DISK3_SECTORS, "SF0005");
    }
    unlink(snap);
    ahci_w(P3 + 0x14, 0);
    ahci_w(P3 + 0x10, 0xffffffff);
    ahci_w(P4 + 0x10, 0xffffffff);
    ahci_w(8, 0xffffffff);
}

/* ---- FLUSH CACHE beside everything else ---- */
extern int (*q35_test_flush)(int fd);
static pthread_mutex_t fl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fl_cv = PTHREAD_COND_INITIALIZER;
static int fl_begun, fl_let, fl_result; // flushes that began, flushes allowed to end
static u8 fl_saw[512];                  // what the image held at WRITE_LBA when the last one began
static int slow_flush(int fd) {
    pthread_mutex_lock(&fl_mu);
    if (pread(fd, fl_saw, sizeof fl_saw, WRITE_LBA * 512) != sizeof fl_saw)
        memset(fl_saw, 0, sizeof fl_saw);
    int me = ++fl_begun;
    pthread_cond_broadcast(&fl_cv);
    while (fl_let < me)
        pthread_cond_wait(&fl_cv, &fl_mu);
    int ok = fl_result;
    pthread_mutex_unlock(&fl_mu);
    return ok;
}
static int fl_wait(int n) { // the nth one has begun
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts), ts.tv_sec += 10;
    pthread_mutex_lock(&fl_mu);
    while (fl_begun < n && !pthread_cond_timedwait(&fl_cv, &fl_mu, &ts))
        ;
    int ok = fl_begun == n;
    pthread_mutex_unlock(&fl_mu);
    return ok;
}
static void fl_end(int n, int ok) {
    pthread_mutex_lock(&fl_mu);
    fl_let = n, fl_result = ok;
    pthread_cond_broadcast(&fl_cv);
    pthread_mutex_unlock(&fl_mu);
}
static void fl_write(int slot, u32 ct, u32 at, int seed) { // one sector to WRITE_LBA
    cmd_setup(CLB0, slot, ct, 0x35, 0, WRITE_LBA, 1, 1, 1);
    prd_set(ct, 0, at, 512);
    disk_pattern(ram + at, 512, seed);
}
static void fl_image(const char *name, int seed) {
    u8 want[512], got[512];
    disk_pattern(want, 512, seed);
    check(name, pread(disk_fd, got, 512, WRITE_LBA * 512) == 512 && !memcmp(got, want, 512));
}
static void test_ahci_flush(void) {
    u8 want[512];
    ahci_port_setup(P0, CLB0, FB0, 1);
    q35_test_flush = slow_flush;
    // Write A, flush, write B, all issued at once: A is on the image when the flush begins, B starts after it has ended.
    memset(ram + FB0 + 0x40, 0xaa, 20);
    fl_write(0, CT0, 0x96000, 1);
    cmd_setup(CLB0, 1, CT1, 0xea, 0, 0, 0, 0, 0);
    put32le(ram + CLB0 + 32 + 4, 77);
    fl_write(2, CT2, 0x97000, 2);
    ahci_w(P0 + 0x38, 7);
    check("flush-begins", fl_wait(1));
    disk_pattern(want, 512, 1);
    check("flush-after-write", !memcmp(fl_saw, want, 512));
    q35_poll();
    eq("flush-ci-busy", ahci_r(P0 + 0x38), 6);
    eq("flush-tfd-busy", ahci_r(P0 + 0x20) & 0x89, 0x80);
    eq("flush-slot", ahci_r(P0 + 0x18) >> 8 & 31, 1);
    fl_image("flush-holds-next-write", 1);
    ahci_w(P0 + 0x10, 0xffffffff);
    memset(ram + FB0 + 0x40, 0xaa, 20);
    // Another command and a harmless PxCMD write meanwhile change nothing; another port works on.
    cmd_setup(CLB0, 3, CT3, 0xe7, 0, 0, 0, 0, 0);
    ahci_issue(P0, 3);
    ahci_w(P0 + 0x18, 0x11);
    q35_poll();
    eq("flush-ci-more", ahci_r(P0 + 0x38), 14);
    eq("flush-slot-stays", ahci_r(P0 + 0x18) >> 8 & 31, 1);
    eq("flush-no-interrupt", ahci_r(P0 + 0x10), 0);
    eq("flush-no-fis", ram[FB0 + 0x40], 0xaa);
    ahci_port_setup(P3, CLB3, FB3, 0);
    cmd_setup(CLB3, 0, CT4, 0x25, 0, 0, 1, 1, 0);
    prd_set(CT4, 0, 0x98000, 512);
    ahci_issue(P3, 0);
    eq("flush-other-port", ahci_r(P3 + 0x38), 0);
    ahci_w(P3 + 0x10, 0xffffffff);
    // The first ends: its answer, write B, then the second flush, which begins after B.
    fl_end(1, 1);
    for (int k = 0; k < 10000 && ahci_r(P0 + 0x38) & 2; k++)
        usleep(1000), q35_poll();
    check("flush-second", fl_wait(2));
    eq("flush-ci-second", ahci_r(P0 + 0x38), 8);
    eq("flush-done", hdr_done(CLB0, 1), 0);
    eq("flush-fis", get32le(ram + FB0 + 0x40), 0x00504034);
    check("flush-interrupt", ahci_r(P0 + 0x10) & 1 && ahci_r(8) & 1);
    disk_pattern(want, 512, 2);
    check("flush-second-after-write", !memcmp(fl_saw, want, 512));
    fl_end(2, 1);
    eq("flush-ci-end", ahci_settle(P0), 0);
    eq("flush-tfd-end", ahci_r(P0 + 0x20), 0x50);
    // One the Mac refuses stops the list and stays issued, as any failed command.
    ahci_w(P0 + 0x10, 0xffffffff);
    ahci_issue(P0, 3);
    check("flush-fail-begins", fl_wait(3));
    fl_end(3, 0);
    eq("flush-fail-ci", ahci_settle(P0), 8);
    eq("flush-fail-tfd", ahci_r(P0 + 0x20), 0x451);
    check("flush-fail-is", ahci_r(P0 + 0x10) >> 30 & 1);
    check("flush-fail-stops", !(ahci_r(P0 + 0x18) & 0x8000));
    // Port stop, COMRESET and controller reset during a flush: no late answer, and the next flush is a new one.
    int n = 3;
    for (int how = 0; how < 4; how++) { // 3: COMRESET without stopping the port first
        ahci_port_setup(P0, CLB0, FB0, 1);
        ahci_issue(P0, 3);
        check("flush-reset-begins", fl_wait(++n));
        if (how == 0)
            ahci_restart(P0);
        else if (how == 1) {
            ahci_w(P0 + 0x18, 0x10);
            ahci_w(P0 + 0x2c, 1), ahci_w(P0 + 0x2c, 0);
        } else if (how == 2)
            ahci_w(4, 1), ahci_w(4, 2);
        else
            ahci_w(P0 + 0x2c, 1), ahci_w(P0 + 0x2c, 0);
        eq("flush-reset-ci", ahci_r(P0 + 0x38), 0);
        eq("flush-reset-busy", ahci_r(P0 + 0x20) & 0x80, 0);
        ahci_port_setup(P0, CLB0, FB0, 1);
        fl_write(0, CT0, 0x96000, 10 + how);
        ahci_w(P0 + 0x38, 9);
        eq("flush-reset-next", ahci_r(P0 + 0x38), 8);
        fl_end(n, 1); // the old one ends
        check("flush-reset-own", fl_wait(++n));
        for (int k = 0; k < 5; k++)
            usleep(1000), q35_poll();
        eq("flush-reset-stale", ahci_r(P0 + 0x38), 8);
        disk_pattern(want, 512, 10 + how);
        check("flush-reset-order", !memcmp(fl_saw, want, 512));
        fl_end(n, 1);
        eq("flush-reset-end", ahci_settle(P0), 0);
    }
    // A flush that ends while the link is held in reset answers nobody, and what waited behind it does not run.
    fl_write(0, CT2, 0x97000, 21);
    ahci_issue(P0, 3);
    check("flush-comreset-begins", fl_wait(++n));
    ahci_issue(P0, 0);
    ahci_w(P0 + 0x2c, 1);
    fl_end(n, 1);
    for (int k = 0; k < 20; k++)
        usleep(1000), q35_poll();
    fl_image("flush-comreset-held", 13);
    ahci_w(P0 + 0x2c, 0);
    eq("flush-comreset-ci", ahci_r(P0 + 0x38), 0);
    ahci_port_setup(P0, CLB0, FB0, 1);
    // Suspend during a flush, with a write behind it: after the restore both run (again).
    char snap[] = "build/dev_flush_XXXXXX";
    int fd = mkstemp(snap);
    check("flush-temp", fd >= 0);
    if (fd >= 0) {
        close(fd);
        fl_write(0, CT2, 0x97000, 20); // in a lower slot: the flush still goes first
        ahci_issue(P0, 3);
        check("flush-suspend-begins", fl_wait(++n));
        ahci_issue(P0, 0);
        Snap *ss = snap_create(snap);
        if (ss)
            q35_save(ss);
        check("flush-suspend", ss && !snap_close(ss));
        q35_reset();
        fl_end(n, 1);
        fl_image("flush-suspend-held", 13);
        ss = snap_open(snap);
        check("flush-restore", ss != NULL);
        if (ss) {
            q35_load(ss);
            snap_close(ss);
            eq("flush-restore-ci", ahci_r(P0 + 0x38), 1 << 3 | 1);
            ahci_w(P0 + 0x18, ahci_r(P0 + 0x18)); // another core touches the port before the first one polls
            fl_image("flush-restore-other-core", 13);
            q35_poll();
            check("flush-restore-again", fl_wait(++n));
            fl_image("flush-restore-order", 13);
            fl_end(n, 1);
            eq("flush-restore-end", ahci_settle(P0), 0);
            fl_image("flush-restore-write", 20);
        }
        unlink(snap);
    }
    q35_test_flush = 0;
    ahci_port_setup(P0, CLB0, FB0, 0);
}

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done, ok;
} fq = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0};
static void *quit_flush_run(void *a) {
    (void)a;
    // Mirror the normal shutdown path in src/main.c: pc_stop(0), then q35_flush().
    pc_stop(0);
    int ok = q35_flush();
    pthread_mutex_lock(&fq.mu);
    fq.ok = ok;
    fq.done = 1;
    pthread_cond_broadcast(&fq.cv);
    pthread_mutex_unlock(&fq.mu);
    return 0;
}
static void fl_sector(const char *name, u64 lba, int seed) {
    u8 want[512], got[512];
    disk_pattern(want, 512, seed);
    check(name, pread(disk_fd, got, 512, lba * 512) == 512 && !memcmp(got, want, 512));
}
static void test_ahci_flush_quit(void) {
    u8 want[512];
    int saved_code = pc_code, saved_stopping = pc_stopping, saved_halted = c.halted;
    int n;
    pthread_mutex_lock(&fl_mu);
    n = fl_begun;
    pthread_mutex_unlock(&fl_mu);
    pthread_mutex_lock(&fq.mu);
    fq.done = fq.ok = 0;
    pthread_mutex_unlock(&fq.mu);

    ahci_port_setup(P0, CLB0, FB0, 1);
    q35_test_flush = slow_flush;
    // Queue two writes before a FLUSH CACHE (0xe7) and one write behind it, all issued at once.
    fl_write(0, CT0, 0x96000, 31);
    cmd_setup(CLB0, 1, CT1, 0x35, 0, WRITE_LBA + 1, 1, 1, 1);
    prd_set(CT1, 0, 0x97000, 512);
    disk_pattern(ram + 0x97000, 512, 32);
    cmd_setup(CLB0, 2, CT2, 0xe7, 0, 0, 0, 0, 0);
    fl_write(3, CT3, 0x98000, 33);
    ahci_w(P0 + 0x38, 0x0f);

    // Wait for the FLUSH CACHE to run on port 0's thread; both queued writes before it must already be on disk.
    check("flush-quit-begins", fl_wait(n + 1));
    disk_pattern(want, 512, 31);
    check("flush-quit-saw-write0", !memcmp(fl_saw, want, 512));
    fl_image("flush-quit-write0-on-disk", 31);
    fl_sector("flush-quit-write1-on-disk", WRITE_LBA + 1, 32);
    eq("flush-quit-ci-busy", ahci_r(P0 + 0x38), 0x0c);
    eq("flush-quit-tfd-busy", ahci_r(P0 + 0x20) & 0x89, 0x80);

    // Ask the emulator to quit while port 0's FLUSH CACHE is still running on its thread.
    pthread_t qt;
    int created = pthread_create(&qt, 0, quit_flush_run, 0) == 0;
    check("flush-quit-thread", created);
    if (created) {
        // q35_flush() must enter flush_fd without waiting for port 0's blocked flush thread.
        check("flush-quit-enters", fl_wait(n + 2));
        check("flush-quit-stopping", pc_stopping == 1 && pc_code == 0);
        // Release each flush call made by q35_flush() (and port 0's thread) until shutdown returns or times out.
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl), dl.tv_sec += 10;
        int done = 0, ok = 0;
        for (;;) {
            pthread_mutex_lock(&fq.mu);
            done = fq.done;
            ok = fq.ok;
            pthread_mutex_unlock(&fq.mu);
            if (done)
                break;
            pthread_mutex_lock(&fl_mu);
            if (fl_begun > fl_let) {
                fl_let = fl_begun;
                fl_result = 1;
                pthread_cond_broadcast(&fl_cv);
            }
            pthread_mutex_unlock(&fl_mu);
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            if (now.tv_sec > dl.tv_sec || (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec))
                break;
            usleep(1000);
        }
        check("flush-quit-no-hang", done);
        eq("flush-quit-ok", ok, 1);
        if (done)
            pthread_join(qt, 0);
    }

    // Before disk_poll() runs, the writes from before the flush are on the image and slot 3 has not overtaken them.
    eq("flush-quit-ci-before-poll", ahci_r(P0 + 0x38), 0x0c);
    fl_image("flush-quit-after-write0", 31);
    fl_sector("flush-quit-after-write1", WRITE_LBA + 1, 32);

    // Let the flush finish on port 0 and confirm slot 3 then lands cleanly.
    eq("flush-quit-ci-end", ahci_settle(P0), 0);
    eq("flush-quit-tfd-end", ahci_r(P0 + 0x20), 0x50);
    fl_image("flush-quit-write3-after", 33);
    fl_sector("flush-quit-write1-kept", WRITE_LBA + 1, 32);

    // Restore emulator state and real flush behavior for the remaining tests.
    q35_test_flush = 0;
    eq("flush-quit-real-flush", q35_flush(), 1);
    pc_code = saved_code;
    pc_stopping = saved_stopping;
    c.halted = saved_halted;
    ahci_port_setup(P0, CLB0, FB0, 0);
}

/* ---- AHCI commands that fail, a forced-unit-access write, and the order of what waited behind a flush ---- */
extern int (*q35_test_fullfsync)(int fd);
extern int q35_test_nomem;
static int full_errno;
static int failed_fullfsync(int fd) { (void)fd; errno = full_errno; return -1; }
static void err_ack(void) { ahci_restart(P0), ahci_w(P0 + 0x10, 0xffffffff); }
static void test_ahci_errors(void) {
    u8 was[1024], got[1024];
    ahci_port_setup(P0, CLB0, FB0, 0);
    // Only a file system without F_FULLFSYNC may answer with fsync.
    q35_test_fullfsync = failed_fullfsync;
    full_errno = ENOSPC, eq("fullfsync-disk-full", q35_flush(), 0);
    full_errno = EDQUOT, eq("fullfsync-quota", q35_flush(), 0);
    full_errno = ENOTSUP, eq("fullfsync-unsupported", q35_flush(), 1);
    full_errno = ENOTTY, eq("fullfsync-not-a-tty", q35_flush(), 1);
    q35_test_fullfsync = 0;
    // A table shorter than the sector count: an error, and nothing written.
    check("short-prd-setup", pread(disk_fd, was, 1024, WRITE_LBA * 512) == 1024);
    cmd_setup(CLB0, 0, CT0, 0x35, 0, WRITE_LBA, 2, 1, 1);
    prd_set(CT0, 0, 0x96000, 512);
    disk_pattern(ram + 0x96000, 512, 41);
    ahci_issue(P0, 0);
    eq("short-prd-tfd", ahci_r(P0 + 0x20), 0x451);
    check("short-prd-nothing-written", pread(disk_fd, got, 1024, WRITE_LBA * 512) == 1024 && !memcmp(got, was, 1024));
    err_ack();
    // A read the Mac cannot do (the image is shorter than it was): the guest's buffer stays, PRDBC says nothing moved.
    check("read-error-setup", !ftruncate(disk_fd, (DISK_SECTORS - 1) * 512));
    cmd_setup(CLB0, 0, CT0, 0x25, 0, DISK_SECTORS - 1, 1, 1, 0);
    prd_set(CT0, 0, 0x98000, 512);
    memset(ram + 0x98000, 0xcc, 512);
    put32le(ram + CLB0 + 4, 77);
    ahci_issue(P0, 0);
    eq("read-error-tfd", ahci_r(P0 + 0x20), 0x4051);
    eq("read-error-prdbc", hdr_done(CLB0, 0), 0);
    check("read-error-buffer-kept", ram[0x98000] == 0xcc && ram[0x981ff] == 0xcc);
    check("read-error-restore", !ftruncate(disk_fd, DISK_SECTORS * 512ull));
    err_ack();
    // TRIM without memory for its ranges.
    q35_test_nomem = 1;
    ahci_trim(P0, CLB0, CT0, 0, TRIM_E(0x1000, 8), 0);
    q35_test_nomem = 0;
    eq("trim-nomem-tfd", ahci_r(P0 + 0x20), 0x451);
    err_ack();
    // WRITE DMA FUA EXT is answered only once it is on the disk, and fails when that does.
    q35_test_flush = slow_flush;
    int n = fl_begun;
    for (int ok = 1; ok >= 0; ok--) {
        cmd_setup(CLB0, 0, CT0, 0x3d, 0, WRITE_LBA, 1, 1, 1);
        prd_set(CT0, 0, 0x96000, 512);
        disk_pattern(ram + 0x96000, 512, 42 + ok);
        ahci_issue(P0, 0);
        eq("fua-busy", ahci_r(P0 + 0x38), 1);
        if (ahci_r(P0 + 0x38)) {
            check("fua-flushes", fl_wait(++n));
            u8 want[512];
            disk_pattern(want, 512, 42 + ok);
            check("fua-written-first", !memcmp(fl_saw, want, 512));
            fl_end(n, ok);
        }
        eq("fua-ci", ahci_settle(P0), !ok);
        eq("fua-tfd", ahci_r(P0 + 0x20), ok ? 0x50 : 0x451);
        eq("fua-prdbc", hdr_done(CLB0, 0), 512);
    }
    err_ack();
    // Behind a flush in slot 30, writes issued in 31 and then 0 run in that order.
    n = fl_begun;
    cmd_setup(CLB0, 30, CT1, 0xea, 0, 0, 0, 0, 0);
    ahci_issue(P0, 30);
    check("order-flush-begins", fl_wait(++n));
    fl_write(31, CT2, 0x97000, 51);
    ahci_issue(P0, 31);
    fl_write(0, CT0, 0x96000, 52);
    ahci_issue(P0, 0);
    fl_end(n, 1);
    eq("order-ci", ahci_settle(P0), 0);
    fl_image("order-last-issued-wins", 52);
    // The same with both in one write to PxCI, after a command that left nothing behind.
    fl_write(30, CT1, 0x97000, 53);
    ahci_issue(P0, 30);
    eq("order-batch-before", ahci_settle(P0), 0);
    fl_write(31, CT2, 0x97000, 54);
    fl_write(0, CT0, 0x96000, 55);
    ahci_w(P0 + 0x38, 1u << 31 | 1);
    eq("order-batch-ci", ahci_settle(P0), 0);
    fl_image("order-batch-wins", 55);
    q35_test_flush = 0;
    ahci_w(P0 + 0x10, 0xffffffff);
}

/* ---- AHCI command fuzz ---- */
static u64 fuzz_s;
static u32 fz(void) {
    fuzz_s ^= fuzz_s << 13, fuzz_s ^= fuzz_s >> 7, fuzz_s ^= fuzz_s << 17;
    return (u32)fuzz_s;
}
static u64 fz64(void) { return (u64)fz() << 32 | fz(); }
static u64 glen(u64 pa) {
    if (pa < LOW_RAM)
        return LOW_RAM - pa;
    if (pa >= (1ull << 32) && pa - (1ull << 32) < HIGH_RAM)
        return (1ull << 32) + HIGH_RAM - pa;
    return 0;
}
static u8 *gm(u64 pa, u64 n) { return glen(pa) >= n ? ram + pa : 0; }
static u64 fuzz_addr(void) {
    static const u64 edge[] = {0, 1, 15, 4095, 4096, LOW_RAM - 1, LOW_RAM, LOW_RAM + 1, LOW_RAM + 0xff,
                               (1ull << 32) - 1, 1ull << 32, (1ull << 32) + 1, (1ull << 32) + HIGH_RAM - 1,
                               (1ull << 32) + HIGH_RAM, (1ull << 32) + HIGH_RAM + 1, ~0ull, ~0ull - 0x7f};
    switch (fz() % 8) {
    case 0: case 1: return (fz64() & 0xfffff) + 0x200000; // low RAM
    case 2: return (1ull << 32) + (fz64() & 0xfffff); // high RAM
    case 3: return edge[fz() % (sizeof edge / sizeof edge[0])];
    case 4: return fz64();
    case 5: return ((u64)fz() << 12) & ~0xfffull;
    case 6: return (1ull << 32) + (fz() & 0x3ff0000);
    default: return fz64() & ~0xfffull;
    }
}
static u64 fuzz_fis_type(void) {
    static const u8 t[] = {0x27, 0x23, 0x34, 0x39, 0x41, 0x46, 0x5f, 0xa1, 0x00, 0xff};
    return fz() & 1 ? t[fz() % sizeof t] : fz() & 255;
}
static const u8 fuzz_ata[] = {0xec, 0xa1, 0xa0, 0x20, 0x24, 0xc4, 0x29, 0xc8, 0x25, 0x30, 0x34, 0xc5,
                              0x39, 0xca, 0x35, 0x3d, 0xe7, 0xea, 0xef, 0x91, 0xc6, 0x40, 0x42,
                              0xe0, 0xe1, 0xe2, 0xe3, 0xe5, 0xe6, 0x00, 0x60, 0x61, 0x99, 0xff};
static const u8 fuzz_atapi[] = {0x00, 0x03, 0x12, 0x1a, 0x1b, 0x1e, 0x25, 0x28, 0x2a, 0x2b, 0x35, 0x43,
                                0x46, 0x4a, 0x51, 0x5a, 0x9e, 0xad, 0xbd, 0xa8, 0xac, 0xbb, 0xfe};
static u32 fuzz_small_alloc(void) {
    switch (fz() % 6) {
    case 0: return 0;
    case 1: return 1 + fz() % 8;
    case 2: return 1 + fz() % 36;
    case 3: return 255;
    case 4: return 0x100 + fz() % 0xf00;
    default: return fz() & 0xffff;
    }
}
static void fuzz_cdb(u8 *c) {
    for (int k = 0; k < 16; k++)
        c[k] = fz() & 255;
    c[0] = fz() % 8 ? fuzz_atapi[fz() % sizeof fuzz_atapi] : fz() & 255;
    switch (c[0]) {
    case 0x12: c[3] = fuzz_small_alloc() >> 8, c[4] = fuzz_small_alloc(); break;
    case 0x1a: c[2] = fz() % 3 ? (fz() % 4 ? 0x3f : 0x2a) : fz() & 63, c[4] = fuzz_small_alloc(); break;
    case 0x5a: c[2] = fz() % 3 ? (fz() % 4 ? 0x3f : 0x2a) : fz() & 63; c[7] = fuzz_small_alloc() >> 8, c[8] = fuzz_small_alloc(); break;
    case 0x28:
        if (fz() % 3) {
            u32 lba = fz() % 10, n = fz() % 10;
            if (fz() & 1) lba = fz() & 3, n = fz() & 3;
            c[2] = c[3] = c[4] = 0, c[5] = lba, c[7] = n >> 8, c[8] = n;
        }
        break;
    case 0xa8:
        if (fz() % 3) {
            u32 lba = fz() % 10, n = fz() % 10;
            if (fz() & 1) lba = fz() & 3, n = fz() & 3;
            c[2] = c[3] = c[4] = 0, c[5] = lba, c[6] = c[9] = 0, c[7] = n >> 8, c[8] = n;
        }
        break;
    case 0x43:
        c[1] = fz() & 3, c[2] = (fz() % 4) << 6 | (fz() % 5), c[6] = fz() % 4;
        c[7] = fuzz_small_alloc() >> 8, c[8] = fuzz_small_alloc();
        break;
    case 0x46: c[1] &= 3, c[3] = fz() % 8, c[6] = fz() & 3, c[7] = fuzz_small_alloc() >> 8, c[8] = fuzz_small_alloc(); break;
    case 0x4a: c[1] = (c[1] & ~1) | (fz() % 4 != 0), c[4] = (fz() & 1) << 4, c[7] = 0, c[8] = fuzz_small_alloc(); break;
    case 0x1b: if (fz() % 64) c[4] = (c[4] & ~3) | 1; break;
    case 0xad: c[7] = fz() % 3 ? 0 : fz() & 255, c[8] = fuzz_small_alloc() >> 8, c[9] = fuzz_small_alloc(); break;
    case 0x03: c[4] = fuzz_small_alloc(); break;
    case 0x9e: {
        u32 sa = fz() % 3 ? 0x10 : (fz() & 0x1f);
        u32 al = fz() % 4 == 0 ? 0 : fz() % 4 == 1 ? 1 + fz() % 32 : fz() % 2 ? fuzz_small_alloc() : fz();
        c[1] = (c[1] & 0xe0) | sa;
        put32be(c + 10, al);
        break;
    }
    }
}
static void fuzz_prdt(u64 ctab, int np) {
    int n = np < 48 ? np : 48;
    for (int k = 0; k < n; k++) {
        u64 a = fuzz_addr();
        if (fz() % 3) {
            u64 base = fz() & 1 ? 0x300000 : (1ull << 32) + 0x200000;
            a = base + (fz() & 0x7ffff);
        }
        u32 l = fz() % 4 == 0 ? 1 + fz() % 4096 : fz() % 5 == 0 ? 0x3fffff : 1 + fz() % 65536;
        if (fz() % 16 == 0) l = 0;
        u8 e[16];
        put64le(e, a);
        put32le(e + 8, fz());
        put32le(e + 12, (fz() & 0xc0000000u) | (l - 1));
        u64 at = ctab + 0x80 + (u64)k * 16, av = glen(at);
        if (av > 16)
            av = 16;
        if (av)
            memcpy(ram + at, e, av);
    }
}
static void fuzz_issue(int pi, int slot, u64 clb64, u32 np, int atapi, int many) {
    u32 base = pi ? P1 : P0;
    int nslots = many ? 1 + fz() % 4 : 1;
    for (int j = 0; j < nslots; j++) {
        int s = (slot + j) & 31;
        u64 hp = clb64 + (u64)s * 32;
        u8 h[32];
        memset(h, 0, sizeof h);
        u32 fl = fz();
        fl = (fl & 0x1fffu) | (np << 16) | (fz() & 0x8000u);
        if (fz() % 5 != 0)
            fl = (fl & ~(1u << 6)) | ((fz() & 1) << 6);
        put32le(h, fl);
        u64 ct = fz() % 8 ? (fz() & 1 ? (u64)((fz() & 0xfffff) + 0x300000) : (1ull << 32) + (fz() & 0xfffff)) : fuzz_addr();
        if (fz() % 4 == 0)
            ct &= ~0x7fu;
        put32le(h + 8, (u32)ct);
        put32le(h + 12, (u32)(ct >> 32));
        u64 hl = glen(hp);
        if (hl > 32)
            hl = 32;
        if (hl)
            memcpy(ram + hp, h, hl);
        u64 ts = 0x80 + 48 * 16, tl = glen(ct);
        if (tl > ts)
            tl = ts;
        if (tl < 0x60)
            continue;
        u8 *tbl = ram + ct;
        for (u64 k = 0; k < tl; k++)
            tbl[k] = fz() & 255;
        tbl[0] = fuzz_fis_type();
        tbl[1] = fz() & 255;
        u8 cmd = 0;
        if (atapi)
            cmd = fz() % 3 ? 0xa0 : fuzz_ata[fz() % sizeof fuzz_ata];
        else
            cmd = fz() % 5 ? fuzz_ata[fz() % sizeof fuzz_ata] : fz() & 255;
        tbl[2] = cmd;
        tbl[3] = fz() & 255;
        tbl[4] = fz(), tbl[5] = fz(), tbl[6] = fz(), tbl[7] = 0x40 | (fz() & 15);
        tbl[8] = fz(), tbl[9] = fz(), tbl[10] = fz(), tbl[11] = fz();
        if (cmd == 0x30 || cmd == 0x34 || cmd == 0x35 || cmd == 0x39 || cmd == 0x3d || cmd == 0xc5 || cmd == 0xca) {
            u64 lba = fz() % 0x4000;
            u16 cnt = fz() % 32 ? 1 + fz() % 16 : fz() % 3 ? 0 : fz();
            tbl[4] = lba, tbl[5] = lba >> 8, tbl[6] = lba >> 16;
            tbl[7] = 0x40 | ((lba >> 24) & 15);
            tbl[8] = lba >> 24, tbl[9] = lba >> 32, tbl[10] = lba >> 40;
            tbl[12] = cnt, tbl[13] = cnt >> 8;
        } else if (cmd == 0x20 || cmd == 0x24 || cmd == 0x25 || cmd == 0x29 || cmd == 0xc4 || cmd == 0xc8) {
            u64 lba;
            switch (fz() % 5) {
            case 0: lba = fz() % 0x4000; break;
            case 1: lba = DISK_SECTORS - (fz() % 4); break;
            case 2: lba = READ_LBA + (fz() % 8) - 4; break;
            case 3: lba = (fz() & 1 ? 0xffffffffull : 0xffffffffffffull); break;
            default: lba = fz64() & 0xffffffffffffull; break;
            }
            u16 cnt = fz() % 32 ? 1 + fz() % 16 : fz() % 2 ? 0 : fz();
            tbl[4] = lba, tbl[5] = lba >> 8, tbl[6] = lba >> 16;
            tbl[7] = 0x40 | ((lba >> 24) & 15);
            tbl[8] = lba >> 24, tbl[9] = lba >> 32, tbl[10] = lba >> 40;
            tbl[12] = cnt, tbl[13] = cnt >> 8;
        }
        if (cmd == 0xa0)
            fuzz_cdb(tbl + 0x40);
        fuzz_prdt(ct, np);
    }
    u32 ci = 0;
    for (int j = 0; j < nslots; j++)
        ci |= 1u << ((slot + j) & 31);
    ahci_w(base + 0x38, ci);
    if (fz() % 4 == 0) // now and then the port keeps a flush, and commands wait behind it
        q35_poll();
    else
        ahci_restart(base);
}
static void test_ahci_fuzz(void) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pc_power_on();
    q35_reset();
    pci_w(0, 0, 0x60, 4, 0xe0000001);
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    pci_w(0, 0xfa, 4, 2, 0x0006);
    cd_now(q35_cd, paths[3]);
    ahci_w(4, 2);
    ahci_port_setup(P0, CLB0, FB0, 0);
    ahci_port_setup(P1, CLB1, FB1, 0);
    fuzz_s = 0x5eed1234cafe5678ull;
    u64 iters = 0;
    for (;;) {
        if ((iters & 63) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if ((t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9 >= 10.0)
                break;
            if (iters && iters % 512 == 0)
                cd_now(q35_cd, paths[3]);
        }
        int pi = fz() % 3 == 0;
        u32 base = pi ? P1 : P0;
        u64 clb64; u64 fb64;
        switch (fz() % 5) {
        case 0: clb64 = CLB0; break;
        case 1: clb64 = CLB1; break;
        case 2: clb64 = (u64)((fz() & 0xfffff) + 0x200000) & ~1023ull; break;
        case 3: clb64 = (1ull << 32) + ((fz() & 0xfffff) & ~1023ull); break;
        default: clb64 = fuzz_addr() & ~1023ull; break;
        }
        switch (fz() % 6) {
        case 0: fb64 = FB0; break;
        case 1: fb64 = FB1; break;
        case 2: fb64 = (u64)((fz() & 0xfffff) + 0x200000) & ~255ull; break;
        case 3: fb64 = (1ull << 32) + ((fz() & 0xfffff) & ~255ull); break;
        default: fb64 = fuzz_addr() & ~255ull; break;
        }
        ahci_w(base + 0x00, (u32)clb64);
        ahci_w(base + 0x04, (u32)(clb64 >> 32));
        ahci_w(base + 0x08, (u32)fb64);
        ahci_w(base + 0x0c, (u32)(fb64 >> 32));
        if (fz() % 32 == 0) {
            u32 r = (fz() % 0x70) & ~3u;
            ahci_w(base + r, fz());
        }
        if (fz() % 64 == 0) {
            u8 *f = gm(fb64, 0x100);
            if (f) {
                for (int k = 0; k < 0x100; k++)
                    f[k] = fz() & 255;
                f[0x40] = fuzz_fis_type();
            }
        }
        u32 np = fz() % 4 == 0 ? fz() & 0xffff : (fz() % 4 == 0 ? 0 : 1 + fz() % 8);
        int slot = fz() % 32;
        int many = fz() % 16 == 0;
        fuzz_issue(pi, slot, clb64, np, pi, many);
        if (fz() % 16 == 0)
            ahci_w(base + 0x10, fz() | 0xffffffffu);
        if (fz() % 8 == 0)
            q35_poll(); // flushes that ended meanwhile
        if (fz() % 128 == 0)
            ahci_w(base + 0x2c, fz() & 15);
        iters++;
    }
    ahci_w(4, 1);
    ahci_w(4, 0);
    check("ahci-fuzz-ran", iters > 0);
    printf("ahci fuzz: %llu commands\n", (unsigned long long)iters);
}

/* ---- AHCI MSI / INTx routing ---- */
static void test_ahci_msi(void) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    u32 ghc = ahci_r(4) | 2;
    ahci_w(4, ghc);
    ahci_port_setup(P0, CLB0, FB0, 0);
    ahci_w(P0 + 0x14, 1u << 6);
    pci_w(0, 0xfa, 0x84, 4, 0xfee00000);
    pci_w(0, 0xfa, 0x88, 4, 0);
    pci_w(0, 0xfa, 0x8c, 2, 0x55);
    pci_w(0, 0xfa, 0x82, 2, 0x0001);
    ahci_w(P0 + 0x10, 0xffffffff);
    ahci_w(P0 + 0x2c, 1);
    ahci_w(P0 + 0x2c, 0);
    ahci_w(P0 + 0x14, 1u << 6);
    check("msi-ahci-irr", apic_irr(0x55));
    run_cpu();
    eq("msi-ahci-vector", last_vec, 0x55);
    apic_eoi();
    check("msi-ahci-cleared", !apic_isr(0x55));

    // Known: the high MSI address register is ignored.
    ahci_w(P0 + 0x10, 1u << 6);
    apic_eoi();
    pci_w(0, 0xfa, 0x88, 4, 1);
    ahci_w(P0 + 0x2c, 1);
    ahci_w(P0 + 0x2c, 0);
    ahci_w(P0 + 0x14, 1u << 6);
    int bad_hi = apic_irr(0x55);
    must("pci-msi-address-high", "PCI Local Bus Specification 3.0 §6.8.1 (64-bit MSI message address bits 63:32)",
          !bad_hi);
    if (bad_hi) {
        run_cpu();
        apic_eoi();
    }
    pci_w(0, 0xfa, 0x88, 4, 0);
    ahci_w(P0 + 0x10, 0xffffffff);
    apic_eoi();

    // Switch to INTx through I/O APIC pin 19 (GSI 16+SATA), level triggered.
    pci_w(0, 0xfa, 0x82, 2, 0);
    ahci_w(4, 2);
    ioapic_entry(19, 0x56 | (1u << 15) | (1u << 16), 0);
    ioapic_entry(19, 0x56 | (1u << 15), 0);
    ahci_w(P0 + 0x10, 0xffffffff);
    ahci_w(P0 + 0x2c, 1);
    ahci_w(P0 + 0x2c, 0);
    ahci_w(P0 + 0x14, 1u << 6);
    check("intx-level-irr", apic_irr(0x56));
    check("intx-level-remoteirr", ioapic_r(0x10 + 2 * 19) & (1u << 14));
    run_cpu();
    eq("intx-level-vector", last_vec, 0x56);
    apic_eoi();
    check("intx-level-reassert", apic_irr(0x56));
    run_cpu();
    eq("intx-level-vector2", last_vec, 0x56);

    // Known: enabling MSI while INTx is asserted does not deassert the old route.
    pci_w(0, 0xfa, 0x82, 2, 0x0001);
    apic_eoi();
    int old_route = apic_irr(0x56);
    must("pci-msi-enable-deasserts-intx", "PCI Local Bus Specification 3.0 §6.8.1 (MSI Enable) and §6.2.1 (Interrupt Disable)",
          !old_route);
    if (old_route) {
        run_cpu();
        apic_eoi();
    }
    ahci_w(P0 + 0x10, 0xffffffff);
    pci_w(0, 0xfa, 0x82, 2, 0);
    ioapic_entry(19, 1u << 16, 0);
    ioapic_entry(19, 0, 0);
}

/* ---- xHCI through Q35 PCI: BAR decode and MSI, the rings themselves are in check_xhci ---- */
#define XB 0xfc200000ull
#define XERST 0x400000ull
#define XEV 0x401000ull
#define XCRING 0x402000ull
#define XDCB 0x403000ull
static void test_xhci(void) {
    pc_power_on();
    q35_reset();
    c.sfl = IF;
    apic_on();
    eq("xhci-id", pci_r(0, 0xa0, 0, 4), 0x00015346);
    eq("xhci-class", pci_r(0, 0xa0, 8, 4), 0x0c033000);
    eq("xhci-pin", pci_r(0, 0xa0, 0x3d, 1), 1);
    pci_w(0, 0xa0, 0x10, 4, 0xffffffff);
    eq("xhci-bar0-size", pci_r(0, 0xa0, 0x10, 4), (u32)-XHCI_REGS);
    pci_w(0, 0xa0, 0x10, 4, 0xfc200000);
    pci_w(0, 0xa0, 4, 2, 2);
    eq("xhci-cap", mr32(XB), 0x01000020);
    eq("xhci-hcsparams1", mr32(XB + 4), 0x08000110);
    eq("xhci-hccparams1", mr32(XB + 0x10), 0x800001);
    eq("xhci-dboff", mr32(XB + 0x14), 0x1000);
    eq("xhci-rtoff", mr32(XB + 0x18), 0x2000);
    check("xhci-halted", mr32(XB + 0x24) & 1);
    check("xhci-tablet-default-on", usb_tablet_enabled() && !q35_tablet());
    check("xhci-tablet-port1-connected", mr32(XB + 0x420) & 1);
    for (int k = 1; k < 4; k++)
        check("xhci-other-port-empty", !(mr32(XB + 0x420 + k * 16) & 1));
    check("xhci-route-relative-unconfigured", !strcmp(q35_pointer_route(), "relative"));
    memset(ram + XERST, 0, 16), memset(ram + XEV, 0, 8 * 16), memset(ram + XCRING, 0, 4 * 16), memset(ram + XDCB, 0, 0x100);
    put64le(ram + XERST, XEV);
    put32le(ram + XERST + 8, 8);
    put64le(ram + XCRING + 48, XCRING | 1);
    put32le(ram + XCRING + 48 + 12, 6 << 10 | 1);
    mw32(XB + 0x2028, 1); // ERSTSZ
    mw64(XB + 0x2030, XERST); // ERSTBA
    mw64(XB + 0x2038, XEV); // ERDP
    mw32(XB + 0x2020, 2u); // IMAN: enable
    mw32(XB + 0x58, 16); // CONFIG
    mw64(XB + 0x50, XDCB); // DCBAAP
    mw64(XB + 0x38, XCRING | 1); // CRCR
    pci_w(0, 0xa0, 0x84, 4, 0xfee00000);
    pci_w(0, 0xa0, 0x88, 4, 0);
    pci_w(0, 0xa0, 0x8c, 2, 0x57);
    pci_w(0, 0xa0, 0x82, 2, 1);
    mw32(XB + 0x20, 5); // USBCMD run + interrupts: port 1 (default tablet) posts a Port Status Change event
    eq("xhci-port1-psc-port", get32le(ram + XEV), 1u << 24);
    eq("xhci-port1-psc-type", get32le(ram + XEV + 12) >> 10 & 63, 34);
    eq("xhci-port1-psc-code", get32le(ram + XEV + 8) >> 24, 1);
    check("xhci-port1-msi-irr", apic_irr(0x57));
    run_cpu();
    eq("xhci-port1-msi-vector", (u64)last_vec, 0x57);
    apic_eoi();
    mw64(XB + 0x2038, XEV + 16 + 8);
    mw32(XB + 0x2020, 2u | 1);
    check("xhci-port1-acked", !apic_irr(0x57));
    put32le(ram + XCRING + 12, 23 << 10 | 1); // No Op
    mw32(XB + 0x1000, 0);
    eq("xhci-noop-ptr", get32le(ram + XEV + 16), XCRING);
    eq("xhci-noop-type", get32le(ram + XEV + 16 + 12) >> 10 & 63, 33);
    eq("xhci-noop-code", get32le(ram + XEV + 16 + 8) >> 24, 1);
    check("xhci-msi-irr", apic_irr(0x57));
    run_cpu();
    eq("xhci-msi-vector", (u64)last_vec, 0x57);
    apic_eoi();
    mw64(XB + 0x2038, XEV + 32 + 8);
    mw32(XB + 0x2020, 2u | 1);
    check("xhci-acked", !apic_irr(0x57));
    put32le(ram + XCRING + 16 + 12, 9 << 10 | 1); // Enable Slot
    mw32(XB + 0x1000, 0);
    eq("xhci-enable-ptr", get32le(ram + XEV + 32), XCRING + 16);
    eq("xhci-enable-slot", get32le(ram + XEV + 32 + 12) >> 24, 1);
    check("xhci-msi-irr2", apic_irr(0x57));
    run_cpu();
    eq("xhci-msi-vector2", (u64)last_vec, 0x57);
    apic_eoi();
    mw64(XB + 0x2038, XEV + 48 + 8);
    mw32(XB + 0x2020, 2u | 1);
    pci_w(0, 0xa0, 0x82, 2, 0);
    unsetenv("XHCI");
    q35_reset();
    eq("xhci-disabled", pci_r(0, 0xa0, 0, 4), 0xffffffff);
    setenv("SF_TABLET", "1", 1);
    q35_reset();
    check("tablet-enables-controller", usb_tablet_enabled() && q35_has_xhci() && !q35_tablet());
    pci_w(0, 0xa0, 0x10, 4, XB);
    pci_w(0, 0xa0, 4, 2, 2);
    eq("tablet-port-one", mr32(XB + 0x420) & 1, 1);
    unsetenv("SF_TABLET");
    setenv("XHCI", "1", 1);
    q35_reset();
    check("tablet-default-on-with-xhci", usb_tablet_enabled() && q35_has_xhci() && !q35_tablet());
    setenv("SF_TABLET", "0", 1);
    q35_reset();
    check("tablet-opt-out", q35_has_xhci() && !usb_tablet_enabled() && !q35_tablet());
    pci_w(0, 0xa0, 0x10, 4, XB);
    pci_w(0, 0xa0, 4, 2, 2);
    for (int k = 0; k < 4; k++)
        check("xhci-port-empty-no-tablet", !(mr32(XB + 0x420 + k * 16) & 1));
    // Verify q35_tablet() and q35_pointer_route() follow xhci.c's restored tablet state even when SF_TABLET=0 at launch.
    {
        unsetenv("SF_TABLET");
        setenv("XHCI", "1", 1);
        q35_reset();
        char tpath[] = "/tmp/check_dev_tab.XXXXXX";
        int tfd = mkstemp(tpath);
        check("tablet-resume-mkstemp", tfd >= 0);
        if (tfd >= 0) close(tfd);
        Snap *ts = snap_create(tpath);
        check("tablet-resume-snap-create", ts != NULL);
        xhci_save(ts);
        check("tablet-resume-snap-close", !snap_close(ts));
        setenv("SF_TABLET", "0", 1);
        q35_reset();
        pci_w(0, 0xa0, 0x10, 4, XB);
        pci_w(0, 0xa0, 4, 2, 2);
        ts = snap_open(tpath);
        check("tablet-resume-snap-open", ts != NULL);
        unlink(tpath);
        check("tablet-resume-snap-load", xhci_snap_ok(ts) && xhci_load(ts));
        check("tablet-resume-snap-load-close", !snap_close(ts));
        memset(ram + XERST, 0, 16), memset(ram + XEV, 0, 8 * 16), memset(ram + XCRING, 0, 8 * 16), memset(ram + XDCB, 0, 0x100);
        u64 outc = 0x404000ull, inc = 0x405000ull, ep0r = 0x406000ull, ep1r = 0x407000ull;
        memset(ram + outc, 0, 0x400), memset(ram + inc, 0, 0x400), memset(ram + ep0r, 0, 0x100), memset(ram + ep1r, 0, 0x100);
        put64le(ram + XERST, XEV); put32le(ram + XERST + 8, 8);
        mw32(XB + 0x2028, 1); mw64(XB + 0x2030, XERST); mw64(XB + 0x2038, XEV); mw32(XB + 0x2020, 2);
        mw32(XB + 0x58, 16); mw64(XB + 0x50, XDCB); mw64(XB + 0x38, XCRING | 1);
        mw32(XB + 0x20, 1); // run (no IRQ)
        xhci_poll();
        mw32(XB + 0x420, (1u << 17) | (1u << 9) | (1u << 4)); // clear CSC, reconnect tablet
        xhci_poll();
        mw32(XB + 0x420, (1u << 17) | (1u << 9) | (1u << 4)); // reset port 1
        put32le(ram + XCRING + 12, 9 << 10 | 1); // Enable Slot -> slot 1
        mw32(XB + 0x1000, 0);
        put64le(ram + XDCB + 8, outc);
        put32le(ram + inc + 4, 3);
        put32le(ram + inc + 32, 1 << 20 | 1 << 27);
        put32le(ram + inc + 36, 1 << 16);
        put32le(ram + inc + 68, 64 << 16 | 4 << 3);
        put64le(ram + inc + 72, ep0r | 1);
        put64le(ram + XCRING + 16, inc);
        put32le(ram + XCRING + 28, 11 << 10 | 1 << 24 | 1); // Address Device slot 1
        mw32(XB + 0x1000, 0);
        u8 setcfg[8] = {0, 9, 1, 0, 0, 0, 0, 0};
        u64 sc = 0; memcpy(&sc, setcfg, 8);
        put64le(ram + ep0r, sc); put32le(ram + ep0r + 8, 8); put32le(ram + ep0r + 12, 2 << 10 | 1 << 6 | 1);
        put64le(ram + ep0r + 16, 0); put32le(ram + ep0r + 24, 0); put32le(ram + ep0r + 28, 4 << 10 | 1 << 5 | 1 << 16 | 1);
        mw32(XB + 0x1004, 1); // EP0 doorbell
        xhci_poll();
        memset(ram + inc, 0, 0x200);
        put32le(ram + inc + 4, 1 | 1 << 3);
        put32le(ram + inc + 32, 1 << 20 | 3 << 27);
        put32le(ram + inc + 36, 1 << 16);
        put32le(ram + inc + 128 + 4, 6 << 16 | 7 << 3);
        put64le(ram + inc + 128 + 8, ep1r | 1);
        put64le(ram + XCRING + 32, inc);
        put32le(ram + XCRING + 44, 12 << 10 | 1 << 24 | 1); // Configure EP1 IN
        mw32(XB + 0x1000, 0);
        check("tablet-resume-overrides-env", xhci_tablet_active() && q35_tablet() && !strcmp(q35_pointer_route(), "tablet"));
        mw32(XB + 0x20, 2); // HCRST
    }
    setenv("XHCI", "0", 1);
    setenv("SF_TABLET", "1", 1);
    q35_reset();
    check("xhci-zero-wins", !q35_has_xhci() && !usb_tablet_enabled() && !q35_tablet());
    unsetenv("SF_TABLET");
    setenv("XHCI", "1", 1);
    eq("vgpu-default-off", pci_r(0, 0x20, 0, 4), 0xffffffff);
    check("vgpu-flag-default-off", !q35_has_vgpu());
    setenv("VGPU", "1", 1);
    q35_reset();
    check("vgpu-flag-on", q35_has_vgpu());
    eq("vgpu-id", pci_r(0, 0x20, 0, 4), 0x10501af4);
    eq("vgpu-subsys", pci_r(0, 0x20, 0x2c, 4), 0x11001af4);
    eq("vgpu-class-rev", pci_r(0, 0x20, 0x08, 4), 0x03800001);
    pci_w(0, 0x20, 0x20, 4, 0xffffffff);
    eq("vgpu-bar4-size", pci_r(0, 0x20, 0x20, 4), (u32)-VGPU_BAR_SIZE);
    eq("vgpu-cap-ptr", pci_r(0, 0x20, 0x34, 1), 0x40);
    eq("vgpu-cap-common", pci_r(0, 0x20, 0x40, 4), 0x01105009);
    eq("vgpu-cap-notify", pci_r(0, 0x20, 0x50, 4), 0x02146809);
    eq("vgpu-cap-isr", pci_r(0, 0x20, 0x68, 4), 0x03107809);
    eq("vgpu-cap-dev", pci_r(0, 0x20, 0x78, 4), 0x0410a009);
    eq("vgpu-cap-msix", pci_r(0, 0x20, 0xa0, 2), 0x0011);
    unsetenv("VGPU");
    q35_reset();
    eq("vgpu-disabled", pci_r(0, 0x20, 0, 4), 0xffffffff);
    check("vgpu-flag-restored-off", !q35_has_vgpu());
}

/* ---- PS/2 ---- */
static u8 ps2_data(void) { return (u8)io_in(0x60, 1); }
static void ps2_data_w(u8 v) { io_out(0x60, 1, v); }
static void ps2_cmd(u8 v) { io_out(0x64, 1, v); }
static u8 ps2_status(void) { return (u8)io_in(0x64, 1); }
static u8 ps2_read(void) {
    u8 st = ps2_status();
    check("ps2-read-obf", st & 1);
    return ps2_data();
}
static void mouse_send_cmd(u8 cmd, u8 param, int has_param) {
    ps2_cmd(0xd4);
    ps2_data_w(cmd);
    eq("ps2-mouse-ack", ps2_read(), 0xfa);
    if (has_param) {
        ps2_cmd(0xd4);
        ps2_data_w(param);
        eq("ps2-mouse-param-ack", ps2_read(), 0xfa);
    }
}

static void test_ps2(void) {
    pc_power_on();
    q35_reset();
    ps2_cmd(0x20);
    eq("ps2-cmdbyte-read", ps2_read(), 0x45);
    ps2_cmd(0x60);
    ps2_data_w(0x47);
    ps2_cmd(0x20);
    eq("ps2-cmdbyte-write", ps2_read(), 0x47);
    ps2_cmd(0xaa);
    eq("ps2-selftest", ps2_read(), 0x55);
    ps2_cmd(0xa9);
    eq("ps2-iface-test-a9", ps2_read(), 0);
    ps2_cmd(0xab);
    eq("ps2-iface-test-ab", ps2_read(), 0);
    ps2_cmd(0xd1);
    ps2_data_w(0xa5);
    ps2_cmd(0xd0);
    eq("ps2-outport-rw", ps2_read(), 0xa5);
    ps2_cmd(0xd2);
    ps2_data_w(0xab);
    eq("ps2-ctrl-d2", ps2_read(), 0xab);
    ps2_cmd(0xd3);
    ps2_data_w(0xcd);
    eq("ps2-ctrl-d3", ps2_read(), 0xcd);

    ps2_data_w(0xff);
    eq("ps2-kbd-reset-ack", ps2_read(), 0xfa);
    eq("ps2-kbd-reset-bat", ps2_read(), 0xaa);
    ps2_data_w(0xf2);
    eq("ps2-kbd-id-ack", ps2_read(), 0xfa);
    eq("ps2-kbd-id-ab", ps2_read(), 0xab);
    u8 id = ps2_read();
    check("ps2-kbd-id-valid", id == 0x41 || id == 0x83);
    ps2_data_w(0xee);
    eq("ps2-kbd-echo", ps2_read(), 0xee);
    ps2_data_w(0xed);
    eq("ps2-kbd-led-ack", ps2_read(), 0xfa);
    ps2_data_w(0x02);
    eq("ps2-kbd-led-param", ps2_read(), 0xfa);
    ps2_data_w(0xf3);
    eq("ps2-kbd-typ-ack", ps2_read(), 0xfa);
    ps2_data_w(0x20);
    eq("ps2-kbd-typ-param", ps2_read(), 0xfa);
    ps2_data_w(0xf0);
    eq("ps2-kbd-scan-ack", ps2_read(), 0xfa);
    ps2_data_w(0);
    eq("ps2-kbd-scan-get-ack", ps2_read(), 0xfa);
    eq("ps2-kbd-scan-get", ps2_read(), 0x41);
    ps2_data_w(0xf0);
    eq("ps2-kbd-scan-set-ack", ps2_read(), 0xfa);
    ps2_data_w(1);
    eq("ps2-kbd-scan-set-resp", ps2_read(), 0xfa);
    ps2_data_w(0xf0);
    (void)ps2_read();
    ps2_data_w(0);
    (void)ps2_read();
    eq("ps2-kbd-scan-set1", ps2_read(), 0x43);
    ps2_data_w(0xf0);
    (void)ps2_read();
    ps2_data_w(2);
    (void)ps2_read();
    ps2_data_w(0x05);
    eq("ps2-kbd-invalid", ps2_read(), 0xfe);
    ps2_data_w(0xf5);
    eq("ps2-kbd-disable", ps2_read(), 0xfa);
    q35_key(0x1e, 1);
    q35_poll();
    eq("ps2-kbd-disabled-status", ps2_status() & 1, 0);
    ps2_data_w(0xf4);
    eq("ps2-kbd-enable", ps2_read(), 0xfa);
    q35_key(0x1e, 1);
    q35_key(0x1e, 0);
    q35_poll();
    eq("ps2-kbd-key", ps2_read(), 0x1e);
    eq("ps2-kbd-key-break", ps2_read(), 0x9e);

    // Controller replies bypass queued keys, even with the keyboard disabled or output buffer full.
    ps2_cmd(0xad);
    q35_key(0x1e, 1);
    q35_key(0x1e, 0);
    ps2_cmd(0x20);
    eq("ps2-ctrl-reply-over-key", ps2_read(), 0x57);
    eq("ps2-ctrl-reply-stays-disabled", ps2_status() & 1, 0);
    ps2_cmd(0xae);
    eq("ps2-ctrl-reply-key1", ps2_read(), 0x1e);
    eq("ps2-ctrl-reply-key2", ps2_read(), 0x9e);

    q35_key(0x1e, 1);
    q35_key(0x1f, 1);
    q35_key(0x20, 1);
    q35_poll();
    ps2_cmd(0xaa);
    eq("ps2-ctrl-reply-full-prev", ps2_read(), 0x1e);
    eq("ps2-ctrl-reply-full-next", ps2_read(), 0x55);
    eq("ps2-ctrl-reply-full-k1", ps2_read(), 0x1f);
    eq("ps2-ctrl-reply-full-k2", ps2_read(), 0x20);

    // An E0-prefixed key is queued whole or not at all (never a lone 0xe0).
    ps2_cmd(0xad);
    for (int i = 0; i < 254; i++)
        q35_key(0x1e, 1);
    q35_key(0x148, 1);
    ps2_cmd(0xae);
    for (int i = 0; i < 254; i++)
        eq("ps2-e0-drain", ps2_read(), 0x1e);
    eq("ps2-e0-no-orphan", ps2_status() & 1, 0);
    ps2_cmd(0xad);
    for (int i = 0; i < 253; i++)
        q35_key(0x1e, 1);
    q35_key(0x148, 1);
    ps2_cmd(0xae);
    for (int i = 0; i < 253; i++)
        (void)ps2_read();
    eq("ps2-e0-fit-pfx", ps2_read(), 0xe0);
    eq("ps2-e0-fit-code", ps2_read(), 0x48);

    // 0xfe resends the last keyboard byte; a command byte (>= 0xed) aborts a pending parameter.
    ps2_data_w(0xee);
    eq("ps2-resend-setup", ps2_read(), 0xee);
    ps2_data_w(0xfe);
    eq("ps2-resend-echo", ps2_read(), 0xee);
    q35_key(0x1e, 1);
    q35_poll();
    eq("ps2-resend-key-setup", ps2_read(), 0x1e);
    ps2_data_w(0xfe);
    eq("ps2-resend-key", ps2_read(), 0x1e);
    ps2_data_w(0xed);
    eq("ps2-param-abort-ack", ps2_read(), 0xfa);
    ps2_data_w(0xee);
    eq("ps2-param-abort-cmd", ps2_read(), 0xee);
    ps2_data_w(0x05);
    eq("ps2-param-abort-cleared", ps2_read(), 0xfe);

    ps2_cmd(0xa8);
    mouse_send_cmd(0xff, 0, 0);
    eq("ps2-mouse-reset-bat", ps2_read(), 0xaa);
    eq("ps2-mouse-reset-id", ps2_read(), 0);
    mouse_send_cmd(0xf2, 0, 0);
    eq("ps2-mouse-id0", ps2_read(), 0);
    mouse_send_cmd(0xf3, 200, 1);
    mouse_send_cmd(0xf3, 100, 1);
    mouse_send_cmd(0xf3, 80, 1);
    mouse_send_cmd(0xf2, 0, 0);
    eq("ps2-mouse-wheel-id", ps2_read(), 3);

    mouse_send_cmd(0xf3, 40, 1);
    mouse_send_cmd(0xe8, 3, 1);
    mouse_send_cmd(0xf6, 0, 0);
    ps2_cmd(0xd4);
    ps2_data_w(0xe9);
    eq("ps2-mouse-status-ack", ps2_read(), 0xfa);
    u8 st = ps2_read();
    u8 res = ps2_read();
    u8 rate = ps2_read();
    check("ps2-mouse-defaults-disabled", !(st & 0x20));
    must("ps2-mouse-set-defaults", "IBM PS/2 Mouse Interface (command F6 Set Defaults: rate 100, resolution 2)",
          res == 2 && rate == 100);

    mouse_send_cmd(0xff, 0, 0);
    ps2_read(), ps2_read();
    mouse_send_cmd(0xf3, 200, 1);
    mouse_send_cmd(0xf3, 100, 1);
    mouse_send_cmd(0xf3, 80, 1);
    mouse_send_cmd(0xf4, 0, 0);
    // Consume a zero-movement packet that sets the button state.
    q35_mouse(0, 0, 0, 1);
    q35_poll();
    for (int k = 0; k < 4; k++)
        ps2_read();
    q35_mouse(-5, 7, -1, 1);
    q35_poll();
    u8 m0 = ps2_read(), m1 = ps2_read(), m2 = ps2_read(), m3 = ps2_read();
    eq("ps2-mouse-sync", m0 & 8, 8);
    eq("ps2-mouse-btn", m0 & 7, 1);
    check("ps2-mouse-sx", (m0 & 16) && !(m0 & 32));
    eq("ps2-mouse-x", (s8)m1, -5);
    eq("ps2-mouse-y", (s8)m2, 7);
    eq("ps2-mouse-wheel", m3 & 15, 15);
    q35_mouse(300, 0, 0, 1);
    q35_poll();
    u8 a0 = ps2_read(), a1 = ps2_read();
    ps2_read();
    ps2_read();
    eq("ps2-mouse-clamp1", (u8)a1, 255);
    eq("ps2-mouse-rem0", a0 & 16, 0);
    q35_poll();
    u8 b0 = ps2_read(), b1 = ps2_read();
    (void)b0;
    eq("ps2-mouse-clamp2", b1, 45);
    ps2_read();
    ps2_read();
    // Counts, not pixels. Decode the ninth bit separately from the low byte.
    mouse_send_cmd(0xe7, 0, 0);
    mouse_send_cmd(0xe6, 0, 0);
    mouse_send_cmd(0xe8, 3, 1);
    mouse_send_cmd(0xf3, 200, 1);
    mouse_send_cmd(0xe9, 0, 0);
    eq("ps2-linear", ps2_read() & 0x30, 0x20);
    eq("ps2-resolution", ps2_read(), 3);
    eq("ps2-rate", ps2_read(), 200);
    int deltas[] = {1, 10, 100, 128, 255, 256, 600};
    for (int i = 0; i < sizeof deltas / sizeof *deltas; i++) {
        int n = deltas[i], x = 0, y = 0;
        q35_mouse(-n, n, 0, 1);
        for (int j = 0; j < n; j += 255) {
            q35_poll();
            int flags = ps2_read();
            eq("ps2-no-overflow", flags & 0xc0, 0);
            x += ps2_read() - ((flags & 16) ? 256 : 0);
            y += ps2_read() - ((flags & 32) ? 256 : 0);
            ps2_read();
        }
        eq("ps2-negative-counts", x, -n);
        eq("ps2-positive-counts", y, n);
    }
    mouse_send_cmd(0xf5, 0, 0);
    q35_mouse(3, 3, 0, 0);
    q35_poll();
    eq("ps2-mouse-disabled-status", ps2_status() & 1, 0);

    // Known: sample-rate history survives reset, so a partial magic knock
    // after reset wrongly selects the wheel ID.
    mouse_send_cmd(0xff, 0, 0);
    ps2_read(), ps2_read();
    mouse_send_cmd(0xf3, 200, 1);
    q35_reset();
    ps2_cmd(0xa8);
    mouse_send_cmd(0xf3, 100, 1);
    mouse_send_cmd(0xf3, 80, 1);
    mouse_send_cmd(0xf2, 0, 0);
    u8 rid = ps2_read();
    known("ps2-mouse-reset-rate-history", "IBM PS/2 Mouse Interface (reset FF returns to defaults, including sample-rate knock state)",
          rid == 0);

    ps2_cmd(0xfe);
    check("ps2-reset-pulse", pc_resets && pc_stopping);
    pc_power_on();
}

/* ---- mouse steering: q35_point/steer_locked nudging Windows' pointer, simulated at the far end of the PS/2 packets ---- */
void q35_test_frame(void); // q35.c built with Q35_TEST: one refresh tick synchronously, no tick thread
u64 q35_test_vblank_ns(void);
u64 q35_test_vblank_after(u64 now);
u64 q35_test_vblank_next(u64 now, u64 last);
void q35_test_vblank_free(void);
void q35_display_tick(u64 at, u64 period);
#define STEER_BAR 0xfc000000ull
#define STEER_W 1280
#define STEER_H 800
static struct {
    int x, y, mode, delay, frozen, packets, last, errs, firstdx, firstdy;
    float fx, fy;
    int at[16], px[16], py[16], np;
} swin; // the true Windows pointer, and disp updates still on their way to disp.x/disp.y
static u8 sinb[64];
static int sinb_n;

static int steer_clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static int steer_accel(int mode, int d) { // one packet axis: 1x, 2x, an EPP-like curve (1x slow to just under 3x fast), classic 4x thresholds
    int a = d < 0 ? -d : d, r;
    if (mode == 0)
        r = a;
    else if (mode == 1)
        r = 2 * a;
    else if (mode == 2)
        r = a ? a + 2 * a * a / (a + 16) : 0;
    else
        r = a < 6 ? a : a <= 10 ? 2 * a : 4 * a;
    return d < 0 ? -r : r;
}
static int disp_x(void) { return (int)mr32(STEER_BAR + 0x610); }
static int disp_y(void) { return (int)mr32(STEER_BAR + 0x614); }
static void disp_xy(int x, int y) { mw32(STEER_BAR + 0x610, (u32)x), mw32(STEER_BAR + 0x614, (u32)y); }
static int steer_err(int tx, int ty) {
    int dx = disp_x() - tx, dy = disp_y() - ty;
    dx = dx < 0 ? -dx : dx, dy = dy < 0 ? -dy : dy;
    return dx > dy ? dx : dy;
}
static void steer_apply(int f) { // disp updates whose delay has run out land before this frame's steer
    for (int i = 0; i < swin.np;) {
        if (swin.at[i] > f) {
            i++;
            continue;
        }
        disp_xy(swin.px[i], swin.py[i]);
        memmove(swin.at + i, swin.at + i + 1, (swin.np - i - 1) * sizeof(int));
        memmove(swin.px + i, swin.px + i + 1, (swin.np - i - 1) * sizeof(int));
        memmove(swin.py + i, swin.py + i + 1, (swin.np - i - 1) * sizeof(int));
        swin.np--;
    }
}
static void steer_drain(int f) { // read the PS/2 mouse packets this frame produced and move the simulated pointer
    u8 b[16];
    int n = 0;
    while (ps2_status() & 1) {
        u8 v = ps2_data();
        if (n < 16)
            b[n++] = v;
    }
    if (sinb_n + n > (int)sizeof sinb) {
        swin.errs++;
        n = (int)sizeof sinb - sinb_n;
    }
    memcpy(sinb + sinb_n, b, n), sinb_n += n;
    while (sinb_n >= 3) {
        int p0 = sinb[0];
        int dx = p0 & 16 ? sinb[1] - 256 : sinb[1], dy = p0 & 32 ? sinb[2] - 256 : sinb[2]; // 9-bit counts: sign in byte 0
        memmove(sinb, sinb + 3, sinb_n - 3), sinb_n -= 3;
        if (!(p0 & 8) || (p0 & 0xc0))
            swin.errs++;
        if (!swin.packets)
            swin.firstdx = dx, swin.firstdy = dy;
        swin.packets++, swin.last = f;
        if (swin.frozen)
            continue;
        if (swin.mode == 4) { // Windows 11-like sub-pixel EPP: <1x at 1-3 counts (fractional accumulator can yield 0 px), up to ~2.5x fast
            int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy, v = ax + ay;
            float s = v <= 3 ? 0.40f : v <= 10 ? 0.40f + 0.60f * (v - 3) / 7.0f : v <= 30 ? 1.0f + 0.60f * (v - 10) / 20.0f : 1.6f + 1.0f * (v - 30) / (v + 30);
            swin.fx += dx * s, swin.fy += (-dy) * s;
            int mx = (int)swin.fx, my = (int)swin.fy;
            swin.fx -= mx, swin.fy -= my;
            swin.x = steer_clamp(swin.x + mx, 0, STEER_W - 1);
            swin.y = steer_clamp(swin.y + my, 0, STEER_H - 1);
        } else {
            swin.x = steer_clamp(swin.x + steer_accel(swin.mode, dx), 0, STEER_W - 1);
            swin.y = steer_clamp(swin.y + steer_accel(swin.mode, -dy), 0, STEER_H - 1); // PS/2 dy is up, the screen is down
        }
        if (swin.np < 16)
            swin.at[swin.np] = f + swin.delay, swin.px[swin.np] = swin.x, swin.py[swin.np] = swin.y, swin.np++;
        else
            swin.errs++;
    }
}
static int steer_run(int bound, int quiet, int tx, int ty, int want) { // frames until quiet (and, if want, within 2 px), or -1
    for (int f = 0; f < bound; f++) {
        steer_apply(f);
        int quiet_ok = want ? f - swin.last >= quiet : swin.last >= 0 && f - swin.last >= quiet;
        if (quiet_ok && (!want || steer_err(tx, ty) <= 2))
            return f;
        q35_test_frame(), steer_drain(f);
    }
    return -1;
}
static void steer_start(int sx, int sy, int tx, int ty, int mode, int delay, int frozen) {
    q35_point(-1, 0);
    while (ps2_status() & 1)
        (void)ps2_data();
    memset(&swin, 0, sizeof swin);
    sinb_n = 0;
    swin.x = sx, swin.y = sy, swin.mode = mode, swin.delay = delay, swin.frozen = frozen, swin.last = -1000;
    disp_xy(sx, sy);
    q35_point(tx, ty);
}
static void steer_setup(void) {
    q35_reset();
    pci_w(0, 0x08, 0x18, 4, (u32)STEER_BAR);
    pci_w(0, 0x08, 4, 2, 6);
    ps2_cmd(0xa8);
    mouse_send_cmd(0xf4, 0, 0);
    while (ps2_status() & 1)
        (void)ps2_data();
    mw32(STEER_BAR + 0x618, 1); // disp.on: our driver is showing a pointer (no vsync write, so frames come from q35_test_frame)
}
static void exact_frames(int n) {
    while (n--) {
        q35_test_frame();
        guest_flush();
    }
}
static struct {
    int w, h, got, block_clip, blocked, released, ignore_pos;
    u8 hdr[5], hgot, type, st, pay[64];
    u32 len, pgot, skip;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} fguest = {.w = 1280, .h = 800, .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
static int fguest_tx(const u8 *b, int n) {
    for (int i = 0; i < n; i++) {
        u8 c = b[i];
        if (fguest.st == 2) {
            if (fguest.skip && !--fguest.skip) fguest.st = 0;
        } else if (fguest.st == 1) {
            if (fguest.pgot < sizeof fguest.pay - 1) fguest.pay[fguest.pgot] = c;
            if (++fguest.pgot == fguest.len) {
                if (fguest.type == GUEST_TYPE_POS && fguest.len < sizeof fguest.pay && !fguest.ignore_pos) {
                    fguest.pay[fguest.len] = 0;
                    int x = 0, y = 0;
                    if (sscanf((char *)fguest.pay, "%d %d", &x, &y) == 2) {
                        if (x < 0) x = 0;
                        if (y < 0) y = 0;
                        if (x >= fguest.w) x = fguest.w - 1;
                        if (y >= fguest.h) y = fguest.h - 1;
                        disp_xy(x, y);
                        __atomic_fetch_add(&fguest.got, 1, __ATOMIC_RELEASE);
                    }
                }
                fguest.st = 0;
            }
        } else {
            fguest.hdr[fguest.hgot++] = c;
            if (fguest.hgot == 5) {
                fguest.len = fguest.hdr[0] | fguest.hdr[1] << 8 | fguest.hdr[2] << 16 | (u32)fguest.hdr[3] << 24;
                fguest.type = fguest.hdr[4], fguest.hgot = 0;
                if (fguest.type == GUEST_TYPE_CLIP && fguest.block_clip) {
                    pthread_mutex_lock(&fguest.mu);
                    fguest.block_clip = 0, fguest.blocked = 1;
                    pthread_cond_broadcast(&fguest.cv);
                    while (!fguest.released)
                        pthread_cond_wait(&fguest.cv, &fguest.mu);
                    fguest.released = 0, fguest.blocked = 0;
                    pthread_mutex_unlock(&fguest.mu);
                }
                if (!fguest.len) fguest.st = 0;
                else if (fguest.type == GUEST_TYPE_POS && fguest.len < sizeof fguest.pay) fguest.pgot = 0, fguest.st = 1;
                else fguest.skip = fguest.len, fguest.st = 2;
            }
        }
    }
    return 1;
}
static void test_exact(void) {
    u64 saved = now_ns;
    const u8 hello[] = {0, 0, 0, 0, 8}, hide[] = {0, 0, 0, 0, 9};
    const u8 shape[13 + 8 * 8 * 4] = {8, 1, 0, 0, 9, 8, 0, 8, 0, 5, 0, 7, 0};
    steer_setup();
    guest_set_tx(NULL);
    guest_rx(hello, sizeof hello);
    for (int i = 0; i < 90; i++) {
        disp_xy(90 + i, 100);
        q35_point(100 + i, 100);
        guest_flush();
        now_ns += 110000000;
        exact_frames(1);
    }
    check("exact-moving", guest_pos_ok());
    q35_point(200, 100);
    guest_flush();
    now_ns += 99000000;
    exact_frames(70);
    check("exact-grace", guest_pos_ok());
    guest_pause_tx(1);
    q35_point(205, 207);
    now_ns += 100000000;
    for (int i = 0; i < 70; i++)
        q35_test_frame();
    check("exact-pending", guest_pos_ok() && guest_pos_busy());
    guest_pause_tx(0);
    guest_flush();
    exact_frames(70);
    check("exact-after-busy-grace", guest_pos_ok());
    disp_xy(200, 200);
    mw32(STEER_BAR + 0x61c, 8 | 8 << 16);
    guest_rx(shape, sizeof shape);
    exact_frames(70);
    check("exact-hotspot", guest_pos_ok());
    guest_rx(hide, sizeof hide);
    disp_xy(205, 212);
    q35_point(212, 213);
    now_ns += 100000000;
    exact_frames(70);
    check("exact-unknown-inside", guest_pos_ok());
    guest_rx(shape, sizeof shape);
    disp_xy(212, 213);
    exact_frames(1);
    now_ns += 100000000;
    exact_frames(59);
    check("exact-retry", guest_pos_ok());
    exact_frames(1);
    check("exact-fallback", !guest_pos_ok());
    guest_rx(hello, sizeof hello);
    for (int i = 0; i < 70; i++) {
        q35_point(300 + i, 300);
        guest_flush();
        now_ns += 20000000;
        exact_frames(1);
    }
    check("exact-moving-host-frozen-guest", !guest_pos_ok());

    // Fake-guest reproducers for pos_ok dropping while guest tools stay connected:
    // Each subtest calls steer_setup() so pos_resize_until and disp state never leak between subtests.
    // 1. Display mode change: q35_native enlarges to 1600x900 while fake guest is still at 1280x800
    //    for 90 frames (1.5 s), clamping SetCursorPos to (1279, 799) before switching modes.
    steer_setup();
    guest_reset();
    fguest.w = 1280, fguest.h = 800, fguest.st = fguest.hgot = fguest.got = fguest.ignore_pos = 0;
    guest_set_tx(fguest_tx);
    guest_rx(hello, sizeof hello);
    guest_rx(hide, sizeof hide);
    disp_xy(500, 300);
    q35_native(1600, 900, 100);
    q35_point(1500, 850);
    guest_flush();
    for (int i = 0; i < 90; i++) {
        now_ns += 16666667;
        exact_frames(1);
    }
    check("exact-resize-clamp", guest_pos_ok() && !strcmp(q35_pointer_route(), "tools"));

    // 2. Cursor hidden (disp.on == 0) when q35_point runs, then unhidden 200 ms later BEFORE any vblank:
    //    must get a fresh 100 ms delivery grace and resend once rather than immediately counting misses.
    steer_setup();
    guest_reset();
    guest_set_tx(NULL);
    guest_rx(hello, sizeof hello);
    disp_xy(100, 100);
    q35_point(100, 100);
    exact_frames(1); // sync pt_lx/pt_ly = (100, 100) while cursor is visible
    mw32(STEER_BAR + 0x618, 0); // disp.on = 0 (e.g. cursor hidden while typing)
    q35_point(600, 400);
    guest_flush();
    now_ns += 200000000;
    mw32(STEER_BAR + 0x618, 1); // disp.on = 1 before any vblank ran while disp.on == 0
    exact_frames(70); // now_ns has not advanced 100 ms since disp.on turned 1
    check("exact-disp-off-grace", guest_pos_ok() && !strcmp(q35_pointer_route(), "tools"));

    // 2b. disp.on toggles 1 -> 0 -> 1 between vblanks without q35_point: still gets fresh grace.
    steer_setup();
    guest_reset();
    guest_set_tx(NULL);
    guest_rx(hello, sizeof hello);
    disp_xy(100, 100);
    q35_point(600, 400);
    guest_flush();
    exact_frames(1);
    now_ns += 200000000;
    mw32(STEER_BAR + 0x618, 0);
    mw32(STEER_BAR + 0x618, 1);
    exact_frames(70);
    check("exact-disp-toggle-grace", guest_pos_ok() && !strcmp(q35_pointer_route(), "tools"));

    // 3. Second blocking transfer (inframe == 1) after an earlier transient pos_pending burned
    //    POS_WAITING -> POS_BUSY -> POS_DRAINED and pos_miss already reached limit-1:
    //    must still get delivery grace and reset pos_miss after inframe drains.
    steer_setup();
    guest_reset();
    fguest.w = 1280, fguest.h = 800, fguest.st = fguest.hgot = fguest.got = fguest.ignore_pos = 0;
    guest_set_tx(fguest_tx);
    guest_rx(hello, sizeof hello);
    disp_xy(100, 100);
    q35_point(100, 100);
    exact_frames(1); // sync pt_lx/pt_ly = (100, 100)
    guest_pause_tx(1);
    q35_point(400, 300);
    q35_test_frame(); // observes busy -> POS_BUSY
    guest_pause_tx(0);
    guest_set_tx(NULL); // guest hasn't moved cursor yet
    guest_flush();
    q35_test_frame(); // POS_BUSY -> POS_DRAINED
    now_ns += 100000000;
    exact_frames(59); // pos_miss reaches 59 (limit - 1)
    // Now a real multi-chunk clipboard frame blocks the wire (inframe == 1)
    fguest.ignore_pos = 1;
    guest_set_tx(fguest_tx);
    char *bigclip = malloc(5001);
    if (!bigclip) exit(1);
    memset(bigclip, 'x', 5000);
    bigclip[5000] = 0;
    fguest.block_clip = 1;
    guest_clip_set(bigclip);
    pthread_mutex_lock(&fguest.mu);
    while (!fguest.blocked)
        pthread_cond_wait(&fguest.cv, &fguest.mu);
    pthread_mutex_unlock(&fguest.mu);
    now_ns += 200000000; // > 100 ms while inframe is blocked
    q35_test_frame();    // sees inframe busy (busy == 2)
    pthread_mutex_lock(&fguest.mu);
    fguest.released = 1;
    pthread_cond_broadcast(&fguest.cv);
    pthread_mutex_unlock(&fguest.mu);
    guest_flush();
    exact_frames(70); // within 100 ms delivery grace after inframe drained
    check("exact-inframe-second-busy", guest_pos_ok() && !strcmp(q35_pointer_route(), "tools"));
    now_ns += 100000000;
    exact_frames(10); // pos_miss was reset by inframe drain, so 10 frames after grace must not drop pos_ok
    check("exact-inframe-resets-miss", guest_pos_ok() && !strcmp(q35_pointer_route(), "tools"));
    fguest.ignore_pos = 0;
    free(bigclip);

    // 4. Recovery on hello while a target is pending: first frame must immediately send pt_x, pt_y.
    steer_setup();
    guest_reset();
    fguest.w = 1280, fguest.h = 800, fguest.st = fguest.hgot = fguest.got = fguest.ignore_pos = 0;
    guest_set_tx(fguest_tx);
    disp_xy(100, 100);
    q35_point(500, 300); // pos_ok == 0: sets pt_x=500, pt_y=300
    guest_rx(hello, sizeof hello); // pos_ok becomes 1
    exact_frames(1);
    check("exact-resume-sends-pending", fguest.got > 0 && disp_x() == 500 && disp_y() == 300);

    // 4b. Steady-state POS_IDLE must NOT snap back on the next vblank (no ping-pong with guest cursor warps/hotspot/resize).
    steer_setup();
    guest_reset();
    fguest.w = 1280, fguest.h = 800, fguest.st = fguest.hgot = fguest.got = fguest.ignore_pos = 0;
    guest_set_tx(fguest_tx);
    guest_rx(hello, sizeof hello);
    disp_xy(500, 300);
    q35_point(500, 300);
    guest_flush();
    exact_frames(1); // matched -> POS_IDLE, pos_disp_on = 1, pos_was_ok = 1, pos_resend = 0
    int got0 = __atomic_load_n(&fguest.got, __ATOMIC_ACQUIRE);
    disp_xy(520, 320); // guest warps cursor (e.g. snap-to-default-button or hotspot skew)
    for (int i = 0; i < 10; i++) {
        now_ns += 16666667;
        exact_frames(1);
    }
    check("exact-steady-no-pingpong", __atomic_load_n(&fguest.got, __ATOMIC_ACQUIRE) == got0);
    // Live resize steps must not resend send_pos on every resize step either
    q35_native(1400, 800, 100);
    exact_frames(1);
    q35_native(1600, 900, 100);
    exact_frames(1);
    check("exact-resize-no-resend", __atomic_load_n(&fguest.got, __ATOMIC_ACQUIRE) == got0);

    // 5. High refresh rate (HZ=120): a 700 ms stall (84 frames at 120 Hz) must not drop pos_ok.
    setenv("HZ", "120", 1);
    steer_setup();
    guest_reset();
    guest_set_tx(NULL);
    guest_rx(hello, sizeof hello);
    disp_xy(100, 100);
    q35_point(500, 300);
    guest_flush();
    now_ns += 100000000;
    exact_frames(84); // 700 ms at 120 Hz
    check("exact-high-hz-timeout", guest_pos_ok() && !strcmp(q35_pointer_route(), "tools"));
    unsetenv("HZ");
    steer_setup();

    q35_point(-1, 0);
    guest_reset();
    guest_set_tx(pc_serial2_in);
    now_ns = saved;
}
static void test_steer(void) {
    static const char *an[] = {"1x", "2x", "epp"};
    static const int starts[][2] = {{0, 0}, {STEER_W - 1, STEER_H - 1}, {0, STEER_H - 1}, {STEER_W - 1, 0},
                                    {640, 400}, {1, 1}, {STEER_W - 2, STEER_H - 2}, {17, 763}};
    static const int targets[][2] = {{0, 0}, {STEER_W - 1, STEER_H - 1}, {640, 400}, {STEER_W - 1, 0}, {0, STEER_H - 1},
                                     {3, 5}, {STEER_W - 4, STEER_H - 6}, {STEER_W - 1, 400}, {0, 400}, {5, 3}};
    static const int delays[] = {1, 2, 3};
    steer_setup();
    for (int mode = 0; mode < 3; mode++)
        for (int di = 0; di < 3; di++)
            for (unsigned si = 0; si < sizeof starts / sizeof starts[0]; si++)
                for (unsigned ti = 0; ti < sizeof targets / sizeof targets[0]; ti++) {
                    steer_start(starts[si][0], starts[si][1], targets[ti][0], targets[ti][1], mode, delays[di], 0);
                    int settled = steer_run(220, 20, targets[ti][0], targets[ti][1], 1);
                    int ok = settled >= 0 && steer_err(targets[ti][0], targets[ti][1]) <= 2 && disp_x() == swin.x && disp_y() == swin.y && !swin.errs;
                    char nm[96];
                    snprintf(nm, sizeof nm, "steer-%s-d%d-%d,%d->%d,%d", an[mode], delays[di], starts[si][0], starts[si][1],
                             targets[ti][0], targets[ti][1]);
                    if (!ok)
                        fprintf(stderr, "FAIL detail %s settled %d err %d disp %d,%d win %d,%d packets %d last %d errs %d\n", nm, settled,
                                steer_err(targets[ti][0], targets[ti][1]), disp_x(), disp_y(), swin.x, swin.y, swin.packets, swin.last, swin.errs);
                    check(nm, ok);
                }

    // Off-screen targets: the pointer clamps at the nearer edge and the nudging stops.
    static const int off[][4] = {{1580, 400, STEER_W - 1, 400}, {640, -100, 640, 0}, {1580, 1000, STEER_W - 1, STEER_H - 1}, {2000, -50, STEER_W - 1, 0}};
    for (int mode = 0; mode < 3; mode++)
        for (int di = 0; di < 2; di++)
            for (unsigned oi = 0; oi < sizeof off / sizeof off[0]; oi++) {
                int delay = di ? 3 : 1;
                steer_start(640, 400, off[oi][0], off[oi][1], mode, delay, 0);
                int settled = steer_run(340, 60, off[oi][0], off[oi][1], 0);
                int ok = settled >= 0 && disp_x() == off[oi][2] && disp_y() == off[oi][3] && swin.x == off[oi][2] && swin.y == off[oi][3] &&
                         swin.packets >= 1 && swin.packets <= 40 && !swin.errs;
                char nm[96];
                snprintf(nm, sizeof nm, "steer-off-%s-d%d-%d,%d", an[mode], delay, off[oi][0], off[oi][1]);
                if (!ok)
                    fprintf(stderr, "FAIL detail %s settled %d disp %d,%d win %d,%d packets %d last %d errs %d\n", nm, settled, disp_x(), disp_y(), swin.x,
                            swin.y, swin.packets, swin.last, swin.errs);
                check(nm, ok);
            }

    // A pointer that never moves: 0.7 of the gap at the starting gain of 2, clamped at 200, three tries 30 frames apart, then no nudges.
    steer_start(0, 0, 1000, 700, 1, 1, 1);
    int r = steer_run(200, 40, 1000, 700, 0);
    eq("steer-frozen-packets", (u64)swin.packets, 3);
    eq("steer-frozen-last", (u64)swin.last, 60); // frames 0, 30 and 60: the first goes with the poll after q35_point
    check("steer-frozen-first", swin.firstdx >= 150 && swin.firstdx <= 200 && swin.firstdy <= -150 && swin.firstdy >= -200); // the gain learned in earlier cases carries over
    check("steer-frozen-stopped", r >= 0 && disp_x() == 0 && disp_y() == 0);
    swin.frozen = 0, swin.last = -1000, q35_point(1000, 700); // a fresh Mac-side report clears the stuck state
    r = steer_run(220, 20, 1000, 700, 1);
    check("steer-recover-on-point", r >= 0 && steer_err(1000, 700) <= 2 && disp_x() == swin.x && disp_y() == swin.y);

    // The Mac pointer moving while nudges are in flight.
    static const int path[][2] = {{200, 150}, {500, 150}, {500, 450}, {1000, 450}, {1000, 700}};
    steer_start(0, 0, path[0][0], path[0][1], 2, 3, 0);
    int settled = -1;
    for (int f = 0; f < 500; f++) {
        int pi = f / 25 < 5 ? f / 25 : 4;
        if (f % 5 == 0)
            q35_point(path[pi][0], path[pi][1]);
        steer_apply(f);
        if (pi == 4 && f - swin.last >= 20 && steer_err(1000, 700) <= 2) {
            settled = f;
            break;
        }
        q35_test_frame(), steer_drain(f);
    }
    check("steer-moving-target", settled >= 0 && steer_err(1000, 700) <= 2 && disp_x() == swin.x && disp_y() == swin.y && !swin.errs);

    // Known: movement seen while stuck (pt_wait is 0 by then) does not clear pt_stuck, so steering stays off until the next q35_point.
    steer_start(0, 0, 1000, 700, 1, 1, 1);
    steer_run(120, 20, 1000, 700, 0);
    swin.frozen = 0, swin.x = 1200, swin.y = 100, swin.last = -1000;
    disp_xy(1200, 100); // the pointer moves with no new q35_point: a late landing, or the guest moved it
    r = steer_run(160, 20, 1000, 700, 1);
    if (r < 0)
        fprintf(stderr, "steer probe stuck-external disp %d,%d packets %d last %d\n", disp_x(), disp_y(), swin.packets, swin.last);
    known("steer-stuck-external-move", "q35.c steer_locked: movement while pt_stuck>=3 should clear the stuck state and resume steering",
          r >= 0 && steer_err(1000, 700) <= 2);

    // Known: pt_wait=8 assumes disp.x/disp.y show a nudge within 8 frames. Later than that, duplicate nudges pile up.
    steer_start(0, 0, 640, 400, 1, 12, 0);
    r = steer_run(360, 20, 640, 400, 1);
    if (r < 0)
        fprintf(stderr, "steer probe delay12 disp %d,%d win %d,%d packets %d last %d\n", disp_x(), disp_y(), swin.x, swin.y, swin.packets, swin.last);
    known("steer-delay12-2x", "q35.c steer_locked pt_wait=8: a 12-frame disp latency at 2x must not oscillate forever", r >= 0 && steer_err(640, 400) <= 2);

    steer_start(0, 0, 640, 400, 0, 25, 0);
    r = steer_run(200, 20, 640, 400, 1);
    if (r < 0)
        fprintf(stderr, "steer probe delay25 disp %d,%d win %d,%d packets %d last %d\n", disp_x(), disp_y(), swin.x, swin.y, swin.packets, swin.last);
    known("steer-delay25-1x", "q35.c steer_locked pt_wait/pt_stuck: a 25-frame disp latency must not strand the pointer after its own nudges land",
          r >= 0 && steer_err(640, 400) <= 2);

    // Known: the half-gap nudge assumes ballistics under 4x. Classic threshold ballistics give 4x to large deltas and limit-cycle.
    steer_start(0, 0, 640, 400, 3, 1, 0);
    r = steer_run(360, 20, 640, 400, 1);
    if (r < 0)
        fprintf(stderr, "steer probe classic4 disp %d,%d win %d,%d packets %d last %d\n", disp_x(), disp_y(), swin.x, swin.y, swin.packets, swin.last);
    known("steer-classic-4x", "q35.c steer_locked half-gap nudge: classic 4x ballistics for large deltas must not limit-cycle", r >= 0 && steer_err(640, 400) <= 2);

    // Windows 11-like sub-pixel EPP: small nudges can move 0 px; static targets and a 120-target 60 Hz sweep must not stall.
    static const int epp_pts[][2] = {{500, 300}, {100, 600}, {900, 50}, {902, 50}, {900, 53}};
    steer_start(640, 400, epp_pts[0][0], epp_pts[0][1], 4, 1, 0);
    for (unsigned i = 0; i < sizeof epp_pts / sizeof epp_pts[0]; i++) {
        if (i)
            swin.last = -1000, q35_point(epp_pts[i][0], epp_pts[i][1]);
        r = steer_run(120, 15, epp_pts[i][0], epp_pts[i][1], 1);
        char nm[64];
        snprintf(nm, sizeof nm, "steer-subpx-epp-static-%u", i);
        check(nm, r >= 0 && steer_err(epp_pts[i][0], epp_pts[i][1]) <= 2 && !swin.errs);
    }
    int sweep_ok = 0, sweep_sum = 0, px = 188, py = 295;
    swin.last = -1000, q35_point(px, py);
    q35_test_frame(), steer_drain(0);
    for (int step = 0; step < 120; step++) {
        int i = step % 60, tx = 200 + i * 12, ty = 300 + i * 5;
        steer_apply(step + 1);
        q35_point(tx, ty);
        int ex = disp_x() - px, ey = disp_y() - py;
        int e = (ex < 0 ? -ex : ex) + (ey < 0 ? -ey : ey);
        sweep_sum += e;
        if (e <= 4)
            sweep_ok++;
        px = tx, py = ty;
        q35_test_frame(), steer_drain(step + 1);
    }
    if (sweep_ok < 108 || sweep_sum > 1500)
        fprintf(stderr, "FAIL detail steer-subpx-epp-sweep ok=%d/120 mean=%.1f\n", sweep_ok, sweep_sum / 120.0);
    check("steer-subpx-epp-sweep", sweep_ok >= 108 && sweep_sum <= 1500 && !swin.errs);

    // 1000 Hz q35_point stream (16 calls/frame) with 1-3 frames of guest latency: must not sum unflushed tiny nudges, overshoot, or drive gain toward 8.
    for (int delay = 1; delay <= 3; delay++) {
        steer_start(500, 300, 502, 300, 0, delay, 0);
        int max_over = 0;
        for (int f = 0; f < 60; f++) {
            steer_apply(f);
            int tx = 502 + (f < 20 ? f * 2 : 40);
            for (int sub = 0; sub < 16; sub++)
                q35_point(tx, 300);
            int over = disp_x() - tx;
            if (over > max_over)
                max_over = over;
            q35_test_frame(), steer_drain(f);
        }
        int settled_err = steer_err(542, 300);
        // Probe learned gain with a 100-px step: if gain was driven toward 8, firstdx would be ~11 instead of ~90.
        swin.packets = 0, swin.firstdx = 0, swin.last = -1000;
        q35_point(642, 300);
        steer_run(60, 15, 642, 300, 1);
        char nm[64];
        snprintf(nm, sizeof nm, "steer-1khz-d%d", delay);
        if (max_over > 6 || settled_err > 2 || swin.firstdx < 40 || swin.errs)
            fprintf(stderr, "FAIL detail %s max_over=%d err=%d firstdx=%d errs=%d\n", nm, max_over, settled_err, swin.firstdx, swin.errs);
        check(nm, max_over <= 6 && settled_err <= 2 && swin.firstdx >= 40 && !swin.errs);
    }

    // 100 ms (6-frame) guest hiccup during tiny nudges: must not hit give-up and strand the pointer.
    steer_start(500, 300, 520, 300, 1, 1, 0);
    steer_run(60, 10, 520, 300, 1); // warm up so pt_lat decays to minimum and pt_kx learns 2x
    swin.frozen = 1, swin.last = -1000;
    q35_point(523, 300); // tiny 1-count nudge while guest stalls for 6 frames (~100 ms)
    for (int f = 0; f < 6; f++)
        steer_apply(f), q35_test_frame(), steer_drain(f);
    swin.frozen = 0, swin.last = -1000; // hiccup ends without any new q35_point
    r = steer_run(120, 15, 523, 300, 1);
    if (r < 0 || steer_err(523, 300) > 2)
        fprintf(stderr, "FAIL detail steer-tiny-hiccup r=%d disp=%d,%d err=%d\n", r, disp_x(), disp_y(), steer_err(523, 300));
    check("steer-tiny-hiccup", r >= 0 && steer_err(523, 300) <= 2 && !swin.errs);

    q35_point(-1, 0);
    mw32(STEER_BAR + 0x618, 0);
}

static void test_disp_hz(void) {
    char *old = getenv("HZ"), *saved = old ? strdup(old) : 0;
    static const u32 rates[] = {60, 120};
    for (int k = 0; k < 2; k++) {
        char v[16], nm[64];
        snprintf(v, sizeof v, "%u", rates[k]);
        setenv("HZ", v, 1);
        q35_reset();
        pci_w(0, 0x08, 0x10, 4, 0xf0000000);
        pci_w(0, 0x08, 0x18, 4, 0xfc000000);
        pci_w(0, 0x08, 4, 2, 6);
        u64 period = 1000000000ull / rates[k];
        snprintf(nm, sizeof nm, "disp-hz-%u", rates[k]);
        eq(nm, mr32(0xfc000608), rates[k]);
        snprintf(nm, sizeof nm, "disp-vblank-ns-%u", rates[k]);
        eq(nm, q35_test_vblank_ns(), period);
        snprintf(nm, sizeof nm, "disp-vblank-first-%u", rates[k]);
        u64 due = q35_test_vblank_after(0);
        eq(nm, due, period);
        int ok = due == period;
        for (int i = 1; i <= 240; i++) {
            due = q35_test_vblank_after(due);
            ok &= due == period * (u64)(i + 1);
            ok &= q35_test_vblank_after(period * (u64)i + period / 2) == period * (u64)(i + 1);
        }
        snprintf(nm, sizeof nm, "disp-vblank-intervals-%u", rates[k]);
        check(nm, ok);
    }
    // The refresh follows a display: from anywhere in a period, at the same rate, a multiple or a part of it, a little off. The
    // display's times are up to 0.2 ms wrong and the thread wakes up to 0.3 ms late.
    static const struct { u32 hz; u64 period; int follows; } disp_t[] = {
        {60, 16666667, 1}, {60, 16683350, 1}, {120, 8333333, 1}, {120, 8341675, 1}, {120, 16666667, 1}, {60, 8341675, 1}, {240, 4166667, 1}, {30, 8333333, 1},
        {60, 20000000, 0}, {60, 6944444, 0}, {1, 16806723, 0}, {4, 16666667, 0}, {60, 200000, 0}};
    u32 rnd = 1;
    for (unsigned k = 0; k < sizeof disp_t / sizeof *disp_t; k++)
        for (int from = 0; from < 8; from++) {
            char nm[64], b[16];
            snprintf(b, sizeof b, "%u", disp_t[k].hz), setenv("HZ", b, 1);
            q35_reset(), q35_test_vblank_free();
            u64 t = q35_test_vblank_ns(), d = disp_t[k].period, less = t < d ? t : d, at = 1000000000000ull / t * t + t * (u64)from / 8;
            u64 due = q35_test_vblank_next(at, 0), last = 0;
            s64 lead = less < 8000000 ? (s64)less * 3 / 4 : 6000000, worst = 0;
            int bad = 0, seen = 0;
            for (u64 i = 0, end = at + 1200 * (t > d ? t : d); disp_t[k].follows && at < end; i++, at += d) {
                rnd = rnd * 1103515245u + 12345;
                q35_display_tick(at + (rnd >> 8) % 400001 - 200000, d);
                while (due < at + d) { // one refresh: between this tick and the next
                    if (last) bad |= due - last < t * 9 / 10 || due - last > t * 11 / 10;
                    s64 e = (s64)((due + 1000 * less - at + (u64)lead) % less); // 0: exactly `lead` before a tick
                    if (e > (s64)less / 2) e = (s64)less - e;
                    if (i > 600) seen++, worst = e > worst ? e : worst;
                    last = due;
                    rnd = rnd * 1103515245u + 12345;
                    due = q35_test_vblank_next(last + (rnd >> 8) % 300001, last + 1);
                }
            }
            if (!disp_t[k].follows) { // it must not move at all
                for (int i = 0; i < 300; i++, at += d) q35_display_tick(at, d);
                bad = q35_test_vblank_after(t * 5) != t * 6, seen = 1000;
            }
            snprintf(nm, sizeof nm, "disp-lock-%u-%llu-%d", disp_t[k].hz, d, from);
            check(nm, !bad && seen >= 100 && worst < (s64)less / 10);
            if (bad || seen < 100 || worst >= (s64)less / 10) printf("  %s: bad %d, %d seen, at most %lld ns off\n", nm, bad, seen, worst);
        }
    q35_test_vblank_free();
    unsetenv("HZ");
    q35_reset();
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 6);
    eq("disp-hz-default", mr32(0xfc000608), 60);
    if (saved)
        setenv("HZ", saved, 1), free(saved);
}

/* ---- HPET, local APIC, I/O APIC, PIT, RTC, PM, serial ---- */
static u64 hp_r(u32 off) {
    u64 v = 0;
    mmio_rd(0xfed00000ull + off, &v, 8);
    return v;
}
static void hp_w(u32 off, u64 v) { mmio_wr(0xfed00000ull + off, &v, 8); }
static void test_hpet(void) {
    unsetenv("HPET");
    now_ns = 20000000000ull;
    pc_power_on();
    check("hpet-off", !pc_hpet);
    check("fast-hpet-off", !pc_mmio_fast(&c, 0xfed000f0, &(u64){0}, 8, 0));
    int b = mmio_rd(0xfed00000ull, &(u64){0}, 8);
    check("hpet-off-decode", !b);

    setenv("HPET", "1", 1);
    now_ns = 20000000000ull;
    pc_power_on();
    check("hpet-on", pc_hpet);
    u64 v = 0;
    b = mmio_rd(0xfed00000ull, &v, 8);
    known("hpet-missing", "Intel IA-PC HPET Specification 1.0a §2.2.2 (HPET register space at 0xFED00000)",
          b && (v & 0xff) == 1); // with HPET=1 the block is there; by default it stays absent, as before

    // The standard 56-byte ACPI HPET table, built for HPET=1.
    AcpiBlobs ab = acpi_build_tables(LOW_RAM, 0, 0, ncpu, 1, 0, 0);
    const u8 *tbl = ab.tables;
    u32 size = ab.tables_len;
    check("hpet-tables-file", size && size <= 65536);
    u32 h = 0, xs = 0;
    if (size && size <= 65536) {
        for (u32 k = 0; k + 36 <= size; k += 64) {
            if (!memcmp(tbl + k, "HPET", 4))
                h = k + 1; // +1 so that offset 0 would still read as found
            if (!memcmp(tbl + k, "XSDT", 4))
                xs = k + 1;
        }
    }
    check("hpet-table-found", h != 0 && xs != 0);
    if (h) {
        h--;
        eq("hpet-table-len", get32le(tbl + h + 4), 56);
        eq("hpet-table-id", get32le(tbl + h + 36), 0xa201);
        check("hpet-table-gas", tbl[h + 40] == 0 && tbl[h + 41] == 64 && tbl[h + 42] == 0 && tbl[h + 43] == 3 &&
                                    get64le(tbl + h + 44) == 0xfed00000ull);
        eq("hpet-table-number", tbl[h + 52], 0);
        eq("hpet-table-mintick", get16le(tbl + h + 53), 0x1f4);
        eq("hpet-table-pageprot", tbl[h + 55], 0);
    }
    if (h && xs) {
        xs--;
        int listed = 0;
        for (int k = 0; k < 4; k++)
            listed |= get64le(tbl + xs + 36 + k * 8) == h;
        check("hpet-xsdt", listed && get32le(tbl + xs + 4) == 36 + 32);
    }

    pc_power_on();
    now_ns = 20000000000ull;
    u64 cap = hp_r(0);
    eq("hpet-cap-rev", cap & 0xff, 1);
    eq("hpet-cap-timers", cap >> 8 & 0x1f, 2);
    check("hpet-cap-64", cap >> 13 & 1);
    check("hpet-cap-legacy", cap >> 15 & 1);
    eq("hpet-cap-period", cap >> 32, 10000000);
    eq("hpet-gcid", cap & 0xffffffff, 0xa201);
    eq("hpet-cfg-reset", hp_r(0x10), 0);
    eq("hpet-status-reset", hp_r(0x20), 0);
    eq("hpet-reserved", hp_r(0x40), 0);
    hp_w(0x10, 0);
    eq("hpet-count0", hp_r(0xf0), 0);
    hp_w(0xf0, 1000);
    eq("hpet-count-write", hp_r(0xf0), 1000);
    now_ns += 100000;
    eq("hpet-count-frozen", hp_r(0xf0), 1000);
    hp_w(0x10, 1);
    now_ns += 50000;
    check("fast-hpet-running", pc_mmio_fast(&c, 0xfed000f0, &v, 8, 0) && v == 6000);
    check("fast-hpet-write-miss", !pc_mmio_fast(&c, 0xfed000f0, &v, 8, 1));
    eq("hpet-count-runs", hp_r(0xf0), 6000);
    hp_w(0x10, 0);
    now_ns += 50000;
    check("fast-hpet-held", pc_mmio_fast(&c, 0xfed000f1, &v, 1, 0) && v == (6000 >> 8));
    eq("hpet-count-hold", hp_r(0xf0), 6000);
    hp_r(0); // read-only capabilities: writes are ignored
    hp_w(0, ~0ull);
    eq("hpet-cap-ro", hp_r(0) & 0xffffffff, 0xa201);

    // Legacy replacement routing: timer 0 to IRQ0, timer 1 to IRQ8, ignoring the route field.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0); // IRQ0 reaches the I/O APIC on pin 2
    ioapic_entry(8, 0x78, 0);
    ioapic_entry(20, 0x66, 0);
    now_ns = 6000000000ull;
    hp_w(0x10, 2); // legacy, counter stopped
    hp_w(0xf0, 0);
    hp_w(0x100, 4 | 20u << 9); // timer 0 one-shot, route 20 ignored under legacy
    hp_w(0x108, 50);
    hp_w(0x10, 3); // enable
    eq("hpet-legacy-count0", hp_r(0xf0), 0);
    now_ns += 490;
    run_cpu();
    eq("hpet-legacy-one-early", last_vec, -1);
    now_ns += 10;
    run_cpu();
    eq("hpet-legacy-t0-vec", last_vec, 0x70);
    eq("hpet-oneshot-vector", last_vec, 0x70);
    eq("hpet-legacy-status0", hp_r(0x20) & 1, 1);
    hp_w(0x20, 1);
    eq("hpet-legacy-status-clear", hp_r(0x20) & 1, 0);
    apic_eoi();
    now_ns += 1000;
    run_cpu();
    eq("hpet-legacy-oneshot-stop", last_vec, -1);

    hp_w(0xf0, 0);
    hp_w(0x120, 4 | 20u << 9);
    hp_w(0x128, 100);
    now_ns += 990;
    run_cpu();
    eq("hpet-legacy-t1-early", last_vec, -1);
    now_ns += 10;
    run_cpu();
    eq("hpet-legacy-t1-vec", last_vec, 0x78);
    eq("hpet-legacy-status1", hp_r(0x20) & 2, 2);
    hp_w(0x20, 2);
    apic_eoi();

    // Ordinary periodic timer: route field to I/O APIC pin 21.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(21, 0x65, 0);
    now_ns = 7000000000ull;
    hp_w(0x10, 1);
    hp_w(0x140, 4 | 8 | 0x40 | 21u << 9); // timer 2 periodic, VAL_SET
    hp_w(0x148, 80); // period, 800 ns
    hp_w(0xf0, 0);
    eq("hpet-periodic-val-set-clear", hp_r(0x140) & 0x40, 0);
    eq("hpet-periodic-cmp", hp_r(0x148), 80);
    now_ns += 790;
    run_cpu();
    eq("hpet-periodic-early", last_vec, -1);
    eq("hpet-periodic-status-early", hp_r(0x20) & 4, 0);
    now_ns += 10;
    run_cpu();
    eq("hpet-periodic-vec1", last_vec, 0x65);
    eq("hpet-periodic-vector", last_vec, 0x65);
    eq("hpet-periodic-status1", hp_r(0x20) & 4, 4);
    hp_w(0x20, 4);
    apic_eoi();
    now_ns += 400;
    run_cpu();
    eq("hpet-periodic-mid", last_vec, -1);
    eq("hpet-periodic-status-mid", hp_r(0x20) & 4, 0);
    now_ns += 400;
    run_cpu();
    eq("hpet-periodic-vec2", last_vec, 0x65);
    eq("hpet-periodic-status2", hp_r(0x20) & 4, 4);
    hp_w(0x20, 4);
    apic_eoi();
    now_ns += 2500; // several periods late: one pending interrupt, next aligned to the period
    run_cpu();
    eq("hpet-periodic-late-vec", last_vec, 0x65);
    hp_w(0x20, 4);
    apic_eoi();
    now_ns += 690;
    run_cpu();
    eq("hpet-periodic-realign-early", last_vec, -1);
    now_ns += 10;
    run_cpu();
    eq("hpet-periodic-realign-vec", last_vec, 0x65);
    hp_w(0x20, 4);
    apic_eoi();

    // 32-bit comparator: high half ignored, and comparison wraps at 32 bits.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(22, 0x66, 0);
    now_ns = 8000000000ull;
    hp_w(0x10, 1);
    hp_w(0xf0, 0);
    hp_w(0x100, 4 | 0x100 | 22u << 9);
    hp_w(0x108, 0x100000020ull);
    eq("hpet-32-cmp-trunc", hp_r(0x108), 0x20);
    now_ns += 310;
    run_cpu();
    eq("hpet-32-early", last_vec, -1);
    now_ns += 10;
    run_cpu();
    eq("hpet-32-vec", last_vec, 0x66);
    eq("hpet-32-status", hp_r(0x20) & 1, 1);
    hp_w(0x20, 1);
    apic_eoi();
    hp_w(0xf0, 0xfffffffeull);
    hp_w(0x108, 1);
    now_ns += 20; // low 32 bits: fffffffe -> 0 (two ticks)
    run_cpu();
    eq("hpet-32-wrap-early", last_vec, -1);
    now_ns += 10; // low 32 bits reach 1
    run_cpu();
    eq("hpet-32-wrap-vec", last_vec, 0x66);
    hp_w(0x20, 1);
    apic_eoi();

    // 64-bit comparator: no match on the low 32-bit alias; the high half is compared.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(23, 0x67, 0);
    now_ns = 9000000000ull;
    hp_w(0x10, 1);
    hp_w(0xf0, 0);
    hp_w(0x120, 4 | 23u << 9);
    u64 cmpH = (1ull << 32) + 40;
    hp_w(0x128, cmpH);
    eq("hpet-64-cmp", hp_r(0x128), cmpH);
    now_ns += 1000000;
    run_cpu();
    eq("hpet-64-no-alias", last_vec, -1);
    eq("hpet-64-status-empty", hp_r(0x20) & 2, 0);
    hp_w(0xf0, 1ull << 32);
    now_ns += 390;
    run_cpu();
    eq("hpet-64-early", last_vec, -1);
    now_ns += 10;
    run_cpu();
    eq("hpet-64-vec", last_vec, 0x67);
    eq("hpet-64-status", hp_r(0x20) & 2, 2);
    hp_w(0x20, 2);
    apic_eoi();

    // Suspend: ten seconds of fake time pass while the file is on disk; the deadline must survive it.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x60, 0);
    now_ns = 20000000000ull;
    hp_w(0x10, 0);
    hp_w(0xf0, 0);
    hp_w(0x100, 4 | (2 << 9));
    hp_w(0x108, 1000); // 1000 ticks at 10 ns = 10 us
    hp_w(0x10, 1);
    char sp[] = "build/dev_hpet_XXXXXX";
    int sfd = mkstemp(sp);
    check("hpet-snap-temp", sfd >= 0);
    if (sfd >= 0) {
        close(sfd);
        Snap *s = snap_create(sp);
        check("hpet-snap-create", s != NULL);
        if (s) {
            snap_clock = host_ns();
            pc_save(s);
            check("hpet-snap-close", !snap_close(s));
            now_ns += 10000000000ull;
            pc_power_on();
            c.sfl = IF;
            apic_on();
            ioapic_entry(2, 0x60, 0);
            s = snap_open(sp);
            check("hpet-snap-open", s != NULL);
            if (s) {
                snap_clock = host_ns();
                pc_load(s);
                snap_close(s);
                run_cpu();
                eq("hpet-snap-early", last_vec, -1);
                now_ns += 9900;
                run_cpu();
                eq("hpet-snap-early2", last_vec, -1);
                now_ns += 100;
                run_cpu();
                eq("hpet-snap-vector", last_vec, 0x60);
                apic_eoi();
                hp_w(0x20, 1);
            }
        }
        unlink(sp);
    }

    // Level-triggered route on GSI 10 stays asserted until its status bit is cleared.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(10, 0x70 | (1 << 15), 0); // level-triggered, vector 70h
    now_ns = 30000000000ull;
    hp_w(0x10, 0);
    hp_w(0xf0, 0);
    hp_w(0x140, 4 | 2 | (10 << 9)); // timer 2: enabled, level, GSI 10
    hp_w(0x148, 1000);
    hp_w(0x10, 1);
    now_ns += 10000;
    run_cpu();
    eq("hpet-level-vector", last_vec, 0x70);
    apic_eoi(); // the line is still up, so the completion alone raises it again
    run_cpu();
    eq("hpet-level-refires", last_vec, 0x70);
    hp_w(0x20, 1 << 2);
    apic_eoi();
    now_ns += 100000;
    run_cpu();
    eq("hpet-level-off", last_vec, -1);

    hp_w(0x10, 0);
    unsetenv("HPET");
    pc_power_on();
    check("hpet-restored-off", !pc_hpet);
}

static void hv_wr(u32 m, u64 v) {
    check("Hyper-V WRMSR", pc_hv_msr(&c, 0x40000000 + m, &v, 1));
}
static u64 hv_rd(u32 m) {
    u64 v = 0;
    check("Hyper-V RDMSR", pc_hv_msr(&c, 0x40000000 + m, &v, 0));
    return v;
}
static void test_hyperv(void) {
    now_ns = 5000000000ull;
    pc_power_on();
    if (!pc_hyperv)
        return;
    c.sfl = IF;
    apic_on();
    eq("ref-boot", hv_rd(0x20), 0);
    now_ns += 999;
    eq("ref-floor", hv_rd(0x20), 9);
    now_ns++;
    eq("ref-100ns", hv_rd(0x20), 10);
    hv_wr(0x21, 0x180001);
    u64 *p = (u64 *)(ram + 0x180000);
    check("ref-seq", (u32)p[0] != 0);
    for (int k = 0; k < 10; k++) {
        now_ns += 1234567;
        u64 r = ((__uint128_t)(now_ns + c.tscadj) * p[1] >> 64) + p[2];
        check("ref-formula", r - hv_rd(0x20) + 1 <= 2);
    }
    u64 v = 0;
    check("unknown-msr", !pc_hv_msr(&c, 0x400000ff, &v, 0));
    check("read-only-vp", !pc_hv_msr(&c, 0x40000002, &v, 1));
    check("invalid-gpa", !pc_hv_msr(&c, 0x40000021, &(u64){~0ull}, 1));
    eq("ref-unchanged", hv_rd(0x21), 0x180001);
    u32 seq = (u32)p[0];
    u64 adjusted = 9000000;
    check("write-tsc", pc_hv_msr(&c, 0x10, &adjusted, 1));
    check("ref-updated", (u32)p[0] && (u32)p[0] != seq);
    u64 ref = ((__uint128_t)adjusted * p[1] >> 64) + p[2];
    eq("ref-adjusted", ref, hv_rd(0x20));
    adjusted = now_ns;
    check("restore-tsc", pc_hv_msr(&c, 0x10, &adjusted, 1));
    now_ns += 30; // align to a reference tick
    hv_wr(0xb0, 0x1000 | 0x51 << 4 | 8);
    hv_wr(0xb1, hv_rd(0x20) + 50);
    eq("auto-enable", hv_rd(0xb0) & 1, 1);
    static CPU other;
    other.id = 1;
    check("other-vp", pc_hv_msr(&other, 0x40000002, &v, 0) && v == 1);
    check("private-timer", pc_hv_msr(&other, 0x400000b0, &v, 0) && v == 0);
    check("shared-ref", pc_hv_msr(&other, 0x40000021, &v, 0) && v == 0x180001);
    now_ns += 4999;
    run_cpu();
    eq("one-shot-early", last_vec, -1);
    now_ns++;
    run_cpu();
    eq("one-shot-vector", last_vec, 0x51);
    eq("one-shot-disabled", hv_rd(0xb0) & 1, 0);
    apic_eoi();
    hv_wr(0xb7, 70);
    hv_wr(0xb6, 0x1000 | 0x52 << 4 | 3);
    for (int i = 0; i < 3; i++) {
        now_ns += 6999;
        run_cpu();
        eq("periodic-early", last_vec, -1);
        now_ns++;
        run_cpu();
        eq("periodic-vector", last_vec, 0x52);
        apic_eoi();
    }
    hv_wr(0xb7, 0);
    now_ns += 7000;
    run_cpu();
    eq("periodic-cancel", last_vec, -1);
    eq("sint-reset", hv_rd(0x93), 1 << 16);
    hv_wr(0x80, 1);
    hv_wr(0x83, 0x181001);
    hv_wr(0x93, 0x53 | 1 << 17);
    hv_wr(0xb2, 3 << 16 | 8);
    u64 *slot = (u64 *)(ram + 0x181300);
    slot[0] = 1;
    hv_wr(0xb3, hv_rd(0x20) - 1);
    run_cpu();
    eq("busy-slot", last_vec, -1);
    eq("message-pending", slot[0], 1ull << 40 | 1);
    *(u32 *)slot = 0;
    hv_wr(0x84, 0);
    run_cpu();
    eq("message-vector", last_vec, 0x53);
    eq("message-header", slot[0], 24ull << 32 | 0x80000010);
    eq("message-index", slot[2], 1);
    eq("message-expiration", slot[3], hv_rd(0xb3));
    eq("message-delivery", slot[4], hv_rd(0x20));
    check("auto-eoi", !apic_isr(0x53));
}

static void test_apic_timer(void) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    eq("apic-version", apic_r(0x30), 0x50014);
    eq("apic-svr", apic_r(0xf0), 0x1ff);
    apic_w(0x80, 0x20);
    eq("apic-tpr", apic_r(0x80), 0x20);
    apic_w(0x80, 0);
    eq("apic-tpr-clear", apic_r(0x80), 0);

    now_ns = 1000000000ull;
    apic_w(0x3e0, 0);
    eq("apic-tdcr", apic_r(0x3e0), 0);
    apic_w(0x320, 0x40);
    apic_w(0x380, 5000);
    eq("apic-tmict-read", apic_r(0x380), 5000);
    eq("apic-ccr-start", apic_r(0x390), 5000);
    now_ns += 9998;
    eq("apic-ccr-before", apic_r(0x390), 1);
    run_cpu();
    eq("apic-oneshot-early", last_vec, -1);
    now_ns += 3;
    eq("apic-ccr-expired", apic_r(0x390), 0);
    run_cpu();
    eq("apic-oneshot-vector", last_vec, 0x40);
    check("apic-oneshot-isr", apic_isr(0x40));
    check("apic-oneshot-irr-clear", !apic_irr(0x40));
    check("fast-edge-eoi", pc_mmio_fast(&c, 0xfee000b0, &(u64){0}, 4, 1));
    check("apic-oneshot-eoi", !apic_isr(0x40));
    eq("apic-tmict-sticky", apic_r(0x380), 5000);
    eq("apic-oneshot-stopped", apic_r(0x390), 0);
    apic_w(0x320, 0x10040);
    apic_w(0x380, 1000);
    now_ns += 2000;
    run_cpu();
    eq("apic-oneshot-masked", last_vec, -1);
    check("apic-oneshot-masked-irr", !apic_irr(0x40));

    // All divide encodings: 0h..3h are /2../16 and 8h..Bh are /32../1.
    static const u8 dcr_enc[8] = {0, 1, 2, 3, 8, 9, 10, 11};
    static const u32 dcr_div[8] = {2, 4, 8, 16, 32, 64, 128, 1};
    for (int k = 0; k < 8; k++) {
        u32 d = dcr_div[k];
        pc_power_on();
        c.sfl = IF;
        apic_on();
        now_ns = 1500000000ull + (u64)k * 1000000;
        apic_w(0x3e0, dcr_enc[k]);
        eq("apic-tdcr-enc", apic_r(0x3e0), dcr_enc[k]);
        apic_w(0x320, 0x44);
        apic_w(0x380, 3);
        eq("apic-div-oneshot-ccr", apic_r(0x390), 3);
        now_ns += 3 * d - 1;
        run_cpu();
        eq("apic-div-oneshot-early", last_vec, -1);
        now_ns += 1;
        run_cpu();
        eq("apic-div-oneshot-vector", last_vec, 0x44);
        apic_eoi();
        eq("apic-div-oneshot-done", apic_r(0x390), 0);
    }
    for (int k = 0; k < 8; k++) {
        u32 d = dcr_div[k];
        pc_power_on();
        c.sfl = IF;
        apic_on();
        now_ns = 1600000000ull + (u64)k * 1000000;
        apic_w(0x3e0, dcr_enc[k]);
        apic_w(0x320, 1u << 17 | 0x45);
        apic_w(0x380, 2);
        eq("apic-div-period-ccr", apic_r(0x390), 2);
        now_ns += 2 * d - 1;
        run_cpu();
        eq("apic-div-period-early", last_vec, -1);
        now_ns += 1;
        run_cpu();
        eq("apic-div-period-vector", last_vec, 0x45);
        apic_eoi();
        eq("apic-div-period-reload", apic_r(0x390), 2);
        now_ns += d;
        eq("apic-div-period-mid", apic_r(0x390), 1);
        now_ns += d;
        run_cpu();
        eq("apic-div-period-vector2", last_vec, 0x45);
        apic_eoi();
    }
    for (int k = 0; k < 8; k++) {
        pc_power_on();
        c.sfl = IF;
        apic_on();
        now_ns = 1700000000ull + (u64)k * 1000000;
        c.tscadj = 0;
        apic_w(0x3e0, dcr_enc[k]);
        apic_w(0x320, 2u << 17 | 0x46);
        pc_tscdeadline(&c, now_ns + 1000);
        eq("apic-div-deadline-ccr", apic_r(0x390), 0);
        now_ns += 999;
        run_cpu();
        eq("apic-div-deadline-early", last_vec, -1);
        now_ns += 1;
        run_cpu();
        eq("apic-div-deadline-vector", last_vec, 0x46);
        apic_eoi();
    }

    pc_power_on();
    c.sfl = IF;
    apic_on();
    now_ns = 2000000000ull;
    apic_w(0x3e0, 3);
    apic_w(0x320, 1u << 17 | 0x41);
    apic_w(0x380, 1000);
    now_ns += 8000;
    eq("apic-periodic-ccr-mid", apic_r(0x390), 500);
    run_cpu();
    eq("apic-periodic-early", last_vec, -1);
    now_ns += 8000;
    run_cpu();
    eq("apic-periodic-vector1", last_vec, 0x41);
    apic_eoi();
    eq("apic-periodic-ccr-reload", apic_r(0x390), 1000);
    now_ns += 8000;
    eq("apic-periodic-ccr-mid2", apic_r(0x390), 500);
    now_ns += 8000;
    run_cpu();
    eq("apic-periodic-vector2", last_vec, 0x41);
    apic_eoi();
    apic_w(0x320, 1u << 17 | 0x10000 | 0x41);
    now_ns += 16000;
    run_cpu();
    eq("apic-periodic-masked", last_vec, -1);
    now_ns += 8000;
    eq("apic-periodic-masked-ccr", apic_r(0x390), 500);

    pc_power_on();
    c.sfl = IF;
    apic_on();
    now_ns = 3000000000ull;
    c.tscadj = 0;
    apic_w(0x320, 2u << 17 | 0x42);
    pc_tscdeadline(&c, now_ns + 7000);
    eq("apic-deadline-msr", pc_tscdeadline_rd(&c), now_ns + 7000);
    eq("apic-deadline-ccr", apic_r(0x390), 0);
    now_ns += 6999;
    run_cpu();
    eq("apic-deadline-early", last_vec, -1);
    now_ns += 2;
    run_cpu();
    eq("apic-deadline-vector", last_vec, 0x42);
    apic_eoi();
    check("apic-deadline-fired", !apic_isr(0x42));
    apic_w(0x320, 0x43);
    now_ns = 4000000000ull;
    pc_tscdeadline(&c, now_ns + 100);
    eq("apic-deadline-mode-check", pc_tscdeadline_rd(&c), 0);

    // TSC-deadline compares against host_ns() + tscadj, and a deadline already in the past fires at once.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    now_ns = 1800000000ull;
    c.tscadj = 5000000000ull;
    apic_w(0x320, 2u << 17 | 0x47);
    pc_tscdeadline(&c, now_ns + c.tscadj + 5000);
    now_ns += 4999;
    run_cpu();
    eq("apic-deadline-adj-early", last_vec, -1);
    now_ns += 1;
    run_cpu();
    eq("apic-deadline-adj-vector", last_vec, 0x47);
    apic_eoi();
    pc_tscdeadline(&c, c.tscadj - 1); // already past, and below tscadj so v - tscadj would wrap
    run_cpu();
    eq("apic-deadline-past-adj", last_vec, 0x47);
    apic_eoi();
    pc_tscdeadline(&c, now_ns + c.tscadj + 500);
    pc_tscdeadline(&c, 0);
    eq("apic-deadline-zero-msr", pc_tscdeadline_rd(&c), 0);
    now_ns += 1000;
    run_cpu();
    eq("apic-deadline-zero-quiet", last_vec, -1);
    c.tscadj = 0;

    // CCR reads count while running, including past a periodic expiry that has not been serviced yet.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    now_ns = 1900000000ull;
    apic_w(0x3e0, 1); // divide by 4
    apic_w(0x320, 1u << 17 | 0x48);
    apic_w(0x380, 100); // 400 ns a period
    now_ns += 499;
    eq("apic-periodic-ccr-missed", apic_r(0x390), 76);
    now_ns += 1;
    eq("apic-periodic-ccr-missed2", apic_r(0x390), 75);

    pc_power_on();
    c.sfl = IF;
    apic_on();
    apic_w(0x300, 1u << 18 | 0x43);
    eq("apic-ipi-irr", apic_irr(0x43), 1);
    run_cpu();
    eq("apic-ipi-vector", last_vec, 0x43);
    apic_eoi();

    apic_w(0x320, 0x7800);
    u32 lvt = apic_r(0x320);
    must("apic-lvt-timer-reserved", "Intel SDM Vol. 3A §10.5.4 Local Vector Table Timer (bits 15:13 reserved, bit 12 delivery status read-only)",
          (lvt & 0x7800) == 0);
    apic_w(0x320, 0x700);
    eq("apic-lvt-timer-fixed", apic_r(0x320) & 0x700, 0);
    apic_w(0x320, 0x10000);
}


static void test_apic_tpr_eoi(void) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    apic_w(0x80, 0x45);
    eq("apic-tpr-class", apic_r(0x80), 0x45);
    eq("apic-tpr-cr8", c.cr8, 4);
    eq("apic-ppr-tpr", apic_r(0xa0), 0x45);
    eq("apic-apr-tpr", apic_r(0x90), 0x45);
    apic_w(0x80, 0x40);
    apic_w(0x300, 1u << 18 | 0x4f);
    check("apic-tpr-mask-irr", apic_irr(0x4f));
    run_cpu();
    eq("apic-tpr-mask-novec", last_vec, -1);
    check("apic-tpr-mask-still-irr", apic_irr(0x4f));
    apic_w(0x80, 0x4f); // sub-class does not change the threshold
    apic_w(0x300, 1u << 18 | 0x40);
    run_cpu();
    eq("apic-tpr-subclass-mask", last_vec, -1);
    check("apic-tpr-subclass-irr", apic_irr(0x40));
    apic_w(0x300, 1u << 18 | 0x50);
    run_cpu();
    eq("apic-tpr-subclass-high", last_vec, 0x50);
    apic_eoi();
    apic_w(0x80, 0x30);
    run_cpu();
    eq("apic-tpr-unmask", last_vec, 0x4f);
    apic_eoi();
    run_cpu();
    eq("apic-tpr-unmask2", last_vec, 0x40);
    apic_eoi();

    // PPR follows the highest ISR class; equal-class interrupts stay pending.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    apic_w(0x300, 1u << 18 | 0x50);
    run_cpu();
    eq("apic-nest-first", last_vec, 0x50);
    check("apic-nest-isr1", apic_isr(0x50));
    eq("apic-ppr-isr", apic_r(0xa0), 0x50);
    apic_w(0x80, 0x45);
    eq("apic-ppr-isr-wins", apic_r(0xa0), 0x50);
    apic_w(0x300, 1u << 18 | 0x5f);
    run_cpu();
    eq("apic-nest-same-class-masked", last_vec, -1);
    check("apic-nest-same-class-irr", apic_irr(0x5f));
    apic_w(0x300, 1u << 18 | 0x70);
    run_cpu();
    eq("apic-nest-higher", last_vec, 0x70);
    check("apic-nest-isr2", apic_isr(0x70) && apic_isr(0x50));
    eq("apic-ppr-nested", apic_r(0xa0), 0x70);
    apic_eoi();
    check("apic-eoi-top", !apic_isr(0x70) && apic_isr(0x50));
    eq("apic-ppr-outer", apic_r(0xa0), 0x50);
    run_cpu();
    eq("apic-nest-still-masked", last_vec, -1);
    apic_eoi();
    check("apic-eoi-outer", !apic_isr(0x50));
    eq("apic-ppr-tpr-again", apic_r(0xa0), 0x45);
    run_cpu();
    eq("apic-nest-drain", last_vec, 0x5f);
    check("apic-nest-drain-isr", apic_isr(0x5f));
    check("apic-nest-drain-irr", !apic_irr(0x5f));
    apic_eoi();
    check("apic-nest-done", !apic_isr(0x5f));
}

static void test_apic_ipi(void) {
    struct Partition part;
    VpState v;
    mc_reset();
    mc_boot_aps();

    // Fixed physical destination.
    apic_wc(&c, 0x310, 2u << 24);
    apic_wc(&c, 0x300, 0x40);
    check("ipi-fixed-irr2", apic_irrc(cpus[2], 0x40));
    check("ipi-fixed-irr-others", !apic_irrc(cpus[0], 0x40) && !apic_irrc(cpus[1], 0x40) && !apic_irrc(cpus[3], 0x40));
    run_core(cpus[2]);
    eq("ipi-fixed-vector", last_vec, 0x40);
    check("ipi-fixed-isr", apic_isrc(cpus[2], 0x40));
    check("ipi-fixed-irr-clear", !apic_irrc(cpus[2], 0x40));
    apic_eoic(cpus[2]);
    check("ipi-fixed-eoi", !apic_isrc(cpus[2], 0x40));

    // Physical broadcast and reserved vectors.
    mc_reset();
    apic_wc(&c, 0x310, 0xffu << 24);
    apic_wc(&c, 0x300, 0x41);
    check("ipi-bcast-all", apic_irrc(cpus[0], 0x41) && apic_irrc(cpus[1], 0x41) && apic_irrc(cpus[2], 0x41) && apic_irrc(cpus[3], 0x41));
    mc_reset();
    apic_wc(&c, 0x310, 1u << 24);
    apic_wc(&c, 0x300, 0x0f);
    check("ipi-low-vector-ignored", !apic_irrc(cpus[1], 0x0f));

    // Destination shorthands: self, all including self, all excluding self.
    mc_reset();
    apic_wc(&c, 0x300, 1u << 18 | 0x42);
    check("ipi-sh-self", apic_irrc(cpus[0], 0x42) && !apic_irrc(cpus[1], 0x42) && !apic_irrc(cpus[2], 0x42) && !apic_irrc(cpus[3], 0x42));
    mc_reset();
    apic_wc(&c, 0x300, 2u << 18 | 0x43);
    check("ipi-sh-all", apic_irrc(cpus[0], 0x43) && apic_irrc(cpus[1], 0x43) && apic_irrc(cpus[2], 0x43) && apic_irrc(cpus[3], 0x43));
    mc_reset();
    apic_wc(&c, 0x300, 3u << 18 | 0x44);
    check("ipi-sh-allbut", !apic_irrc(cpus[0], 0x44) && apic_irrc(cpus[1], 0x44) && apic_irrc(cpus[2], 0x44) && apic_irrc(cpus[3], 0x44));
    apic_wc(&c, 0x300, 1u << 18 | 1u << 12 | 0x45);
    eq("ipi-icr-status", apic_rc(&c, 0x300) & (1u << 12), 0);

    // Lowest priority picks the target with the lowest arbitration priority.
    mc_reset();
    apic_wc(cpus[0], 0x80, 0x60);
    apic_wc(cpus[1], 0x80, 0x50);
    apic_wc(cpus[2], 0x80, 0x10);
    apic_wc(cpus[3], 0x80, 0x30);
    eq("ipi-apr", apic_rc(cpus[2], 0x90), 0x10);
    apic_wc(&c, 0x300, 2u << 18 | 1u << 8 | 0x46);
    check("ipi-lowest-picks-min", apic_irrc(cpus[2], 0x46) && !apic_irrc(cpus[0], 0x46) && !apic_irrc(cpus[1], 0x46) && !apic_irrc(cpus[3], 0x46));
    mc_reset();
    apic_wc(cpus[0], 0x80, 0x60);
    apic_wc(cpus[1], 0x80, 0x20);
    apic_wc(cpus[2], 0x80, 0x90);
    apic_wc(cpus[3], 0x80, 0x20);
    apic_wc(&c, 0x300, 2u << 18 | 1u << 8 | 0x47);
    int one = apic_irrc(cpus[0], 0x47) + apic_irrc(cpus[1], 0x47) + apic_irrc(cpus[2], 0x47) + apic_irrc(cpus[3], 0x47);
    eq("ipi-lowest-one", one, 1);
    check("ipi-lowest-tie-range", apic_irrc(cpus[1], 0x47) || apic_irrc(cpus[3], 0x47));

    // NMI bypasses IRR/ISR, TPR and IF, and can use shorthands.
    mc_reset();
    mc_boot_aps();
    apic_wc(cpus[2], 0x80, 0xf0);
    cpus[2]->sfl = 0;
    apic_wc(&c, 0x310, 2u << 24);
    apic_wc(&c, 0x300, 4u << 8);
    pc_vp_get(2, &v, &part);
    check("nmi-target", v.ap.nmi == 1);
    pc_vp_get(1, &v, &part);
    check("nmi-other", v.ap.nmi == 0);
    run_core(cpus[2]);
    eq("nmi-vector", last_vec, 2);
    pc_vp_get(2, &v, &part);
    check("nmi-cleared", v.ap.nmi == 0);
    run_core(cpus[2]);
    eq("nmi-once", last_vec, -1);
    cpus[2]->sfl = IF;
    mc_reset();
    apic_wc(&c, 0x300, 3u << 18 | 4u << 8);
    int nmis = 0;
    for (int k = 0; k < 4; k++) {
        pc_vp_get(k, &v, &part);
        nmis += v.ap.nmi;
    }
    eq("nmi-sh-allbut", nmis, 3);
    pc_vp_get(0, &v, &part);
    check("nmi-sh-allbut-self", !v.ap.nmi);
    mc_reset();
    apic_wc(&c, 0x300, 1u << 18 | 4u << 8);
    pc_vp_get(0, &v, &part);
    check("nmi-sh-self", v.ap.nmi == 1);
    pc_vp_get(1, &v, &part);
    check("nmi-sh-self-only", v.ap.nmi == 0);

    // INIT and SIPI, including self INIT and the deferred reset before SIPI.
    mc_reset();
    apic_wc(&c, 0x310, 1u << 24);
    apic_wc(&c, 0x300, 6u << 8 | 0x05);
    pc_vp_get(1, &v, &part);
    eq("sipi-pending", v.ap.sipi, 0x105);
    apic_wc(&c, 0x300, 5u << 8);
    pc_vp_get(1, &v, &part);
    check("init-deassert-noop", v.ap.init == 0 && v.ap.sipi == 0x105);
    apic_wc(&c, 0x300, 1u << 14 | 5u << 8);
    pc_vp_get(1, &v, &part);
    check("init-pending", v.ap.init == 1 && v.ap.sipi == 0);
    pc_vp_get(0, &v, &part);
    check("init-target-only", v.ap.init == 0 && v.ap.sipi == 0);
    apic_wc(&c, 0x300, 6u << 8 | 0x07);
    pc_vp_get(1, &v, &part);
    eq("sipi-after-init", v.ap.sipi, 0x107);
    resets_seen[1] = 0;
    cpus[1]->seg[1].sel = 0x1234, cpus[1]->seg[1].base = 0x1234000, cpus[1]->rip = 0x5555;
    run_core(cpus[1]);
    eq("init-reset-count", resets_seen[1], 1);
    eq("sipi-start-sel", cpus[1]->seg[1].sel, 0x700);
    eq("sipi-start-base", cpus[1]->seg[1].base, 0x7000);
    eq("sipi-start-rip", cpus[1]->rip, 0);
    eq("init-apic-svr", apic_rc(cpus[1], 0xf0), 0xff);
    eq("init-apic-tpr", apic_rc(cpus[1], 0x80), 0);
    eq("init-apic-id", apic_rc(cpus[1], 0x20), 1u << 24);
    eq("init-apic-lvt0", apic_rc(cpus[1], 0x320), 0x10000);
    pc_vp_get(1, &v, &part);
    check("init-sipi-done", v.ap.init == 0 && v.ap.sipi == 0 && v.ap.parked == 0);

    mc_reset();
    apic_wc(&c, 0x310, 1u << 24);
    apic_wc(&c, 0x300, 6u << 8 | 0x02);
    resets_seen[1] = 0;
    run_core(cpus[1]);
    eq("sipi-alone-resets", resets_seen[1], 0);
    eq("sipi-alone-sel", cpus[1]->seg[1].sel, 0x200);
    eq("sipi-alone-base", cpus[1]->seg[1].base, 0x2000);
    eq("sipi-alone-svr", apic_rc(cpus[1], 0xf0), 0x1ff);
    pc_vp_get(1, &v, &part);
    check("sipi-alone-state", v.ap.parked == 0 && v.ap.sipi == 0);

    mc_reset();
    resets_seen[0] = 0;
    apic_wc(&c, 0x300, 1u << 18 | 1u << 14 | 5u << 8);
    pc_vp_get(0, &v, &part);
    eq("init-self-pending", v.ap.init, 1);
    run_core(&c);
    eq("init-self-reset", resets_seen[0], 1);
    eq("init-self-svr", apic_rc(&c, 0xf0), 0xff);
    pc_vp_get(0, &v, &part);
    eq("init-self-cleared", v.ap.init, 0);
    mc_reset();
    apic_wc(&c, 0x300, 2u << 18 | 1u << 14 | 5u << 8);
    int inits = 0;
    for (int k = 0; k < 4; k++) {
        pc_vp_get(k, &v, &part);
        inits += v.ap.init == 1 && v.ap.sipi == 0;
    }
    eq("init-all-sh", inits, 4);

    // Logical flat model.
    mc_reset();
    for (int k = 0; k < 4; k++) {
        apic_wc(cpus[k], 0xe0, 0xf0000000);
        apic_wc(cpus[k], 0xd0, 1u << (k + 24));
    }
    eq("ldr-dfr-flat", apic_rc(cpus[0], 0xe0), 0xffffffff);
    apic_wc(&c, 0x310, 0x06u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 0x50);
    check("flat-dest-12", apic_irrc(cpus[1], 0x50) && apic_irrc(cpus[2], 0x50) && !apic_irrc(cpus[0], 0x50) && !apic_irrc(cpus[3], 0x50));
    apic_wc(&c, 0x310, 0x01u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 0x51);
    check("flat-dest-0", apic_irrc(cpus[0], 0x51) && !apic_irrc(cpus[1], 0x51) && !apic_irrc(cpus[2], 0x51) && !apic_irrc(cpus[3], 0x51));
    apic_wc(&c, 0x310, 0x30u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 0x52);
    check("flat-dest-none", !apic_irrc(cpus[0], 0x52) && !apic_irrc(cpus[1], 0x52) && !apic_irrc(cpus[2], 0x52) && !apic_irrc(cpus[3], 0x52));
    mc_reset();
    for (int k = 0; k < 4; k++) {
        apic_wc(cpus[k], 0xe0, 0xf0000000);
        apic_wc(cpus[k], 0xd0, 1u << (k + 24));
    }
    apic_wc(cpus[1], 0x80, 0x50);
    apic_wc(cpus[2], 0x80, 0x10);
    apic_wc(&c, 0x310, 0x06u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 1u << 8 | 0x53);
    check("flat-lowest", apic_irrc(cpus[2], 0x53) && !apic_irrc(cpus[1], 0x53) && !apic_irrc(cpus[0], 0x53) && !apic_irrc(cpus[3], 0x53));

    // Logical cluster model.
    mc_reset();
    for (int k = 0; k < 4; k++)
        apic_wc(cpus[k], 0xe0, 0);
    eq("dfr-cluster-read", apic_rc(cpus[0], 0xe0), 0x0fffffff);
    apic_wc(cpus[0], 0xd0, 0x01000000);
    apic_wc(cpus[1], 0xd0, 0x02000000);
    apic_wc(cpus[2], 0xd0, 0x11000000);
    apic_wc(cpus[3], 0xd0, 0x14000000);
    apic_wc(&c, 0x310, 0x02u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 0x60);
    check("cluster-c0-m2", apic_irrc(cpus[1], 0x60) && !apic_irrc(cpus[0], 0x60) && !apic_irrc(cpus[2], 0x60) && !apic_irrc(cpus[3], 0x60));
    apic_wc(&c, 0x310, 0x15u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 0x61);
    check("cluster-c1-m5", apic_irrc(cpus[2], 0x61) && apic_irrc(cpus[3], 0x61) && !apic_irrc(cpus[0], 0x61) && !apic_irrc(cpus[1], 0x61));
    apic_wc(&c, 0x310, 0x04u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 0x62);
    check("cluster-c0-m4", !apic_irrc(cpus[0], 0x62) && !apic_irrc(cpus[1], 0x62) && !apic_irrc(cpus[2], 0x62) && !apic_irrc(cpus[3], 0x62));
    mc_reset();
    for (int k = 0; k < 4; k++)
        apic_wc(cpus[k], 0xe0, 0);
    apic_wc(cpus[0], 0xd0, 0x01000000);
    apic_wc(cpus[1], 0xd0, 0x02000000);
    apic_wc(cpus[2], 0xd0, 0x11000000);
    apic_wc(cpus[3], 0xd0, 0x14000000);
    apic_wc(cpus[2], 0x80, 0x40);
    apic_wc(cpus[3], 0x80, 0x10);
    apic_wc(&c, 0x310, 0x15u << 24);
    apic_wc(&c, 0x300, 1u << 11 | 1u << 8 | 0x63);
    check("cluster-lowest", apic_irrc(cpus[3], 0x63) && !apic_irrc(cpus[2], 0x63) && !apic_irrc(cpus[0], 0x63) && !apic_irrc(cpus[1], 0x63));
    mc_end();
}

static void test_ioapic(void) {
    ioapic_test_reset();
    eq("ioapic-id", ioapic_r(0), 0);
    eq("ioapic-version", ioapic_r(1), 0x170020);
    eq("ioapic-arb", ioapic_r(2), 0);
    ioapic_sel(0x15a);
    eq("ioapic-sel-read", mr32(IOAPIC), 0x5a);
    ioapic_sel(0x1ff);
    eq("ioapic-sel-mask", mr32(IOAPIC), 0xff);
    ioapic_w(0, 0xffffffffu);
    eq("ioapic-id-write", ioapic_r(0), 0x0f000000);
    ioapic_w(1, 0);
    eq("ioapic-version-ro", ioapic_r(1), 0x170020);
    ioapic_w(2, 0xff000000);
    eq("ioapic-arb-ro", ioapic_r(2), 0);
    ioapic_w(0, 0);
    eq("ioapic-id-clear", ioapic_r(0), 0);

    // Redirection entries: only the defined fields store, high/low dwords are independent.
    ioapic_entry(18, 0xffffffffu, 0x12345678u);
    u32 lo = ioapic_r(0x10 + 2 * 18), hi = ioapic_r(0x11 + 2 * 18);
    must("ioapic-redir-reserved-low", "Intel SDM Vol. 3A §10.5.2 I/O APIC Redirection Table low dword bits 31:17 reserved",
          (lo & 0xfffe0000u) == 0);
    must("ioapic-redir-reserved-high", "Intel SDM Vol. 3A §10.5.2 I/O APIC Redirection Table high dword bits 55:32 reserved",
          (hi & 0x00ffffffu) == 0 && (hi >> 24) == 0x12);
    eq("ioapic-redir-low-fields", lo, 0x1afff); // delivery status and remote IRR are read-only zero
    ioapic_w(0x11 + 2 * 18, 0xff000000u);
    eq("ioapic-redir-high-only", ioapic_r(0x11 + 2 * 18), 0xff000000u);
    eq("ioapic-redir-low-preserved", ioapic_r(0x10 + 2 * 18), 0x1afff);
    ioapic_w(0x10 + 2 * 18, 0x10000u);
    eq("ioapic-redir-low-only", ioapic_r(0x10 + 2 * 18), 0x10000u);
    eq("ioapic-redir-high-preserved", ioapic_r(0x11 + 2 * 18), 0xff000000u);
    ioapic_entry(18, 0x10000u, 0);
    ioapic_entry(18, 0, 0);
    eq("ioapic-redir-clear-low", ioapic_r(0x10 + 2 * 18), 0);
    eq("ioapic-redir-clear-high", ioapic_r(0x11 + 2 * 18), 0);

    // Edge: rising edge only, masked edges are lost.
    ioapic_test_reset();
    ioapic_entry(16, 0x60, 0);
    irq_line(16, 1);
    eq("ioapic-edge-irr", apic_irr(0x60), 1);
    run_cpu();
    eq("ioapic-edge-vector", last_vec, 0x60);
    apic_eoi();
    irq_line(16, 1);
    eq("ioapic-edge-no-retrigger", apic_irr(0x60), 0);
    irq_line(16, 0);
    irq_line(16, 1);
    eq("ioapic-edge-retrigger", apic_irr(0x60), 1);
    run_cpu();
    apic_eoi();
    irq_line(16, 0);
    ioapic_entry(16, 0x60 | (1u << 16), 0);
    irq_line(16, 1);
    eq("ioapic-edge-masked", apic_irr(0x60), 0);
    irq_line(16, 0);
    ioapic_entry(16, 0x60, 0);
    eq("ioapic-edge-unmask-lost", apic_irr(0x60), 0);
    irq_line(16, 1);
    eq("ioapic-edge-unmask-runs", apic_irr(0x60), 1);
    run_cpu();
    apic_eoi();

    // Level: Remote IRR holds off repeats until EOI; masking suppresses reassertion.
    ioapic_test_reset();
    ioapic_entry(17, 0x61 | (1u << 15), 0);
    irq_line(17, 1);
    check("ioapic-level-irr", apic_irr(0x61));
    check("ioapic-level-tmr", apic_tmr(0x61));
    check("ioapic-level-remoteirr", ioapic_r(0x10 + 2 * 17) & (1u << 14));
    run_cpu();
    eq("ioapic-level-vector", last_vec, 0x61);
    check("fast-level-eoi-miss", !pc_mmio_fast(&c, 0xfee000b0, &(u64){0}, 4, 1) && apic_isr(0x61));
    apic_eoi();
    check("ioapic-level-reassert", apic_irr(0x61));
    check("ioapic-level-remoteirr2", ioapic_r(0x10 + 2 * 17) & (1u << 14));
    irq_line(17, 0);
    run_cpu();
    eq("ioapic-level-vector2", last_vec, 0x61);
    apic_eoi();
    check("ioapic-level-stays-low", !apic_irr(0x61));
    check("ioapic-level-remoteirr-clear", !(ioapic_r(0x10 + 2 * 17) & (1u << 14)));
    ioapic_entry(17, 0x61 | (1u << 15) | (1u << 16), 0);
    irq_line(17, 1);
    eq("ioapic-masked", apic_irr(0x61), 0);
    ioapic_entry(17, 0x61 | (1u << 15), 0);
    eq("ioapic-unmask-level", apic_irr(0x61), 1);
    check("ioapic-unmask-level-remoteirr", ioapic_r(0x10 + 2 * 17) & (1u << 14));
    irq_line(17, 0);
    run_cpu();
    eq("ioapic-unmask-level-vector", last_vec, 0x61);
    apic_eoi();
    check("ioapic-unmask-level-done", !apic_irr(0x61));

    // Masking after delivery leaves the pending vector in the APIC; EOI then sees the still-asserted line
    // through the mask, and unmasking delivers it again.
    ioapic_test_reset();
    ioapic_entry(17, 0x61 | (1u << 15), 0);
    irq_line(17, 1);
    ioapic_entry(17, 0x61 | (1u << 15) | (1u << 16), 0);
    eq("ioapic-mask-after-deliver-irr", apic_irr(0x61), 1);
    run_cpu();
    eq("ioapic-mask-after-deliver-vector", last_vec, 0x61);
    apic_eoi();
    check("ioapic-masked-no-reassert", !apic_irr(0x61));
    check("ioapic-masked-remoteirr-clear", !(ioapic_r(0x10 + 2 * 17) & (1u << 14)));
    ioapic_entry(17, 0x61 | (1u << 15), 0);
    check("ioapic-unmask-asserted", apic_irr(0x61) && (ioapic_r(0x10 + 2 * 17) & (1u << 14)));
    irq_line(17, 0);
    run_cpu();
    apic_eoi();

    // EOI broadcast: LAPIC EOI clears the matching level entry's Remote IRR, and only that vector.
    ioapic_test_reset();
    ioapic_entry(17, 0x61 | (1u << 15), 0);
    ioapic_entry(18, 0x62 | (1u << 15), 0);
    irq_line(17, 0);
    irq_line(18, 0);
    irq_line(17, 1);
    irq_line(18, 1);
    run_cpu();
    eq("ioapic-eoi-bcast-vec", last_vec, 0x62);
    irq_line(18, 0);
    apic_eoi();
    check("ioapic-eoi-bcast-pin18-clear", !(ioapic_r(0x10 + 2 * 18) & (1u << 14)));
    check("ioapic-eoi-bcast-pin17-stays", ioapic_r(0x10 + 2 * 17) & (1u << 14));
    run_cpu();
    eq("ioapic-eoi-bcast-vec2", last_vec, 0x61);
    irq_line(17, 0);
    apic_eoi();
    check("ioapic-eoi-bcast-pin17-clear", !(ioapic_r(0x10 + 2 * 17) & (1u << 14)));

    // IOAPIC EOI register: unknown vectors do nothing; matching vectors clear every pin with that vector.
    ioapic_test_reset();
    ioapic_entry(17, 0x61 | (1u << 15), 0);
    ioapic_entry(18, 0x61 | (1u << 15), 0);
    irq_line(17, 0);
    irq_line(18, 0);
    irq_line(17, 1);
    irq_line(18, 1);
    check("ioapic-eoi-reg-both", (ioapic_r(0x10 + 2 * 17) & (1u << 14)) && (ioapic_r(0x10 + 2 * 18) & (1u << 14)));
    irq_line(17, 0);
    irq_line(18, 0);
    ioapic_eoi_w(0x60);
    check("ioapic-eoi-reg-wrong-vec", (ioapic_r(0x10 + 2 * 17) & (1u << 14)) && (ioapic_r(0x10 + 2 * 18) & (1u << 14)));
    ioapic_eoi_w(0x61);
    check("ioapic-eoi-reg-clears-all", !(ioapic_r(0x10 + 2 * 17) & (1u << 14)) && !(ioapic_r(0x10 + 2 * 18) & (1u << 14)));
    run_cpu();
    eq("ioapic-eoi-reg-pending", last_vec, 0x61);
    apic_eoi();

    // Polarity (bit 13) is stored and read back, but sources here report assertion, not the wire's voltage: an
    // active-low pin (as Windows and Linux program PCI INTx from _PRT) is idle at 0 and fires when asserted.
    ioapic_test_reset();
    irq_line(20, 0);
    ioapic_entry(20, 0x62 | (1u << 13) | (1u << 15), 0);
    check("ioapic-polarity-bit-kept", ioapic_r(0x10 + 2 * 20) & (1u << 13));
    eq("ioapic-polarity-level-idle", apic_irr(0x62), 0);
    check("ioapic-polarity-level-idle-no-remoteirr", !(ioapic_r(0x10 + 2 * 20) & (1u << 14)));
    irq_line(20, 1);
    eq("ioapic-polarity-level-irr", apic_irr(0x62), 1);
    check("ioapic-polarity-level-remoteirr", ioapic_r(0x10 + 2 * 20) & (1u << 14));
    run_cpu();
    eq("ioapic-polarity-level-vector", last_vec, 0x62);
    irq_line(20, 0);
    apic_eoi();
    check("ioapic-polarity-level-gone", !apic_irr(0x62));
    check("ioapic-polarity-level-remoteirr-clear", !(ioapic_r(0x10 + 2 * 20) & (1u << 14)));

    ioapic_test_reset();
    irq_line(20, 0);
    ioapic_entry(20, 0x65 | (1u << 13), 0);
    eq("ioapic-polarity-edge-idle", apic_irr(0x65), 0);
    irq_line(20, 1);
    eq("ioapic-polarity-edge-assert", apic_irr(0x65), 1);
    run_cpu();
    eq("ioapic-polarity-edge-vector", last_vec, 0x65);
    apic_eoi();
    irq_line(20, 0);
    eq("ioapic-polarity-edge-deassert-ignored", apic_irr(0x65), 0);
    irq_line(20, 1);
    eq("ioapic-polarity-edge-assert2", apic_irr(0x65), 1);
    run_cpu();
    apic_eoi();

    // Logical destinations: flat (DFR 0xF) and cluster (DFR 0) matching on LDR.
    ioapic_test_reset();
    apic_w(0xe0, 0xffffffffu);
    apic_w(0xd0, 0x0a000000u);
    eq("ioapic-logical-ldr", apic_r(0xd0), 0x0a000000u);
    eq("ioapic-logical-dfr", apic_r(0xe0), 0xffffffffu);
    ioapic_entry(21, 0x66 | (1u << 11), 0x02000000u);
    irq_line(21, 1);
    eq("ioapic-logical-flat-match", apic_irr(0x66), 1);
    run_cpu();
    eq("ioapic-logical-flat-vector", last_vec, 0x66);
    apic_eoi();
    irq_line(21, 0);
    ioapic_entry(21, 0x66 | (1u << 11), 0x01000000u);
    irq_line(21, 1);
    eq("ioapic-logical-flat-miss", apic_irr(0x66), 0);
    irq_line(21, 0);
    ioapic_entry(21, 0x66, 0x00000000u);
    irq_line(21, 1);
    eq("ioapic-logical-physical-match", apic_irr(0x66), 1);
    run_cpu();
    apic_eoi();
    irq_line(21, 0);

    ioapic_test_reset();
    apic_w(0xe0, 0);
    apic_w(0xd0, 0x12000000u);
    eq("ioapic-logical-cluster-dfr", apic_r(0xe0), 0x0fffffffu);
    ioapic_entry(21, 0x67 | (1u << 11), 0x12000000u);
    irq_line(21, 1);
    eq("ioapic-logical-cluster-match", apic_irr(0x67), 1);
    run_cpu();
    eq("ioapic-logical-cluster-vector", last_vec, 0x67);
    apic_eoi();
    irq_line(21, 0);
    ioapic_entry(21, 0x67 | (1u << 11), 0x24000000u);
    irq_line(21, 1);
    eq("ioapic-logical-cluster-miss", apic_irr(0x67), 0);
    irq_line(21, 0);
    ioapic_entry(21, 0x67 | (1u << 11), 0x11000000u);
    irq_line(21, 1);
    eq("ioapic-logical-cluster-mask-miss", apic_irr(0x67), 0);
    irq_line(21, 0);
}

static u64 pit_ns(u32 ticks) { return (u64)((u128)ticks * 1000000000ull / 1193182ull); }
static void pit_status_cmd(int ch) {
    u64 v = (u64)(0xe0 | 1 << (ch + 1));
    pc_io(&c, 0x43, 1, 1, &v);
}
static u8 pit_read_status(int ch) {
    pit_status_cmd(ch);
    u64 v = 0;
    pc_io(&c, 0x40 + ch, 1, 0, &v);
    return (u8)v;
}
static void pit_write(int ch, u8 ctrl, u16 count) {
    u64 v = ctrl;
    pc_io(&c, 0x43, 1, 1, &v);
    v = count & 255;
    pc_io(&c, 0x40 + ch, 1, 1, &v);
    v = count >> 8;
    pc_io(&c, 0x40 + ch, 1, 1, &v);
}

static void test_pit_pic(void) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0);
    now_ns = 5000000000ull;

    pit_write(0, 0x34, 1000);
    u64 t0 = now_ns;
    eq("pit-status-start", pit_read_status(0) & 0x7e, 0x34);
    u64 latch = 0;
    pc_io(&c, 0x43, 1, 1, &latch);
    u64 lo = 0, hi = 0;
    pc_io(&c, 0x40, 1, 0, &lo);
    pc_io(&c, 0x40, 1, 0, &hi);
    u32 c0 = (u32)lo | (u32)hi << 8;
    check("pit-latch-count", c0 >= 990 && c0 <= 1000);
    now_ns = t0 + pit_ns(1000) + 1000;
    run_cpu();
    eq("pit-mode2-irq1", last_vec, 0x70);
    apic_eoi();
    u64 next = t0 + pit_ns(2000);
    if (now_ns < next + 1)
        now_ns = next + 1;
    run_cpu();
    eq("pit-mode2-irq2", last_vec, 0x70);
    apic_eoi();

    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0);
    now_ns = 6000000000ull;
    pit_write(0, 0x30, 500);
    t0 = now_ns;
    eq("pit-mode0-out-low", pit_read_status(0) & 0x80, 0);
    now_ns = t0 + pit_ns(500) + 1000;
    run_cpu();
    eq("pit-mode0-irq", last_vec, 0x70);
    apic_eoi();
    eq("pit-mode0-out-high", pit_read_status(0) & 0x80, 0x80);
    now_ns += pit_ns(5000);
    run_cpu();
    eq("pit-mode0-once", last_vec, -1);

    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0);
    now_ns = 7000000000ull;
    pit_write(0, 0x36, 1000);
    t0 = now_ns;
    now_ns = t0 + pit_ns(100) + 100;
    eq("pit-mode3-out-high", pit_read_status(0) & 0x80, 0x80);
    now_ns = t0 + pit_ns(700) + 100;
    eq("pit-mode3-out-low", pit_read_status(0) & 0x80, 0);
    now_ns = t0 + pit_ns(1000) + 1000;
    run_cpu();
    eq("pit-mode3-irq1", last_vec, 0x70);
    apic_eoi();

    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0);
    now_ns = 8000000000ull;
    pit_write(0, 0x32, 400);
    t0 = now_ns;
    now_ns = t0 + pit_ns(400) + 1000;
    run_cpu();
    eq("pit-mode1-irq", last_vec, 0x70);
    apic_eoi();
    now_ns += pit_ns(5000);
    run_cpu();
    eq("pit-mode1-once", last_vec, -1);
    pit_write(0, 0x38, 400);
    t0 = now_ns;
    now_ns = t0 + pit_ns(400) + 1000;
    run_cpu();
    eq("pit-mode4-irq", last_vec, 0x70);
    apic_eoi();
    pit_write(0, 0x3a, 400);
    t0 = now_ns;
    now_ns = t0 + pit_ns(400) + 1000;
    run_cpu();
    eq("pit-mode5-irq", last_vec, 0x70);
    apic_eoi();

    u64 pv = 0x95;
    pc_io(&c, 0x43, 1, 1, &pv);
    pv = 0x20;
    pc_io(&c, 0x42, 1, 1, &pv);
    u8 st2 = pit_read_status(2);
    eq("pit-bcd-mode-bits", st2 & 0x3e, ((2 << 1) | 0x10));
    must("pit-bcd-status-bit", "Intel 8254 Programmable Interval Timer datasheet, Status Byte (bit 0 = BCD)",
          (st2 & 1) == 1);

    // Channel 2 gate (port 61h bit 0) low must hold the counter.
    pv = 0;
    pc_io(&c, 0x61, 1, 1, &pv);
    pv = 0xb0; // channel 2, lo/hi, mode 0
    pc_io(&c, 0x43, 1, 1, &pv);
    pv = 10;
    pc_io(&c, 0x42, 1, 1, &pv);
    pv = 0;
    pc_io(&c, 0x42, 1, 1, &pv);
    u64 gt0 = now_ns;
    now_ns = gt0 + pit_ns(10) + 1000;
    u64 gout = 0;
    pc_io(&c, 0x61, 1, 0, &gout);
    check("pit-ch2-gate", !(gout & 0x20));

    pc_power_on();
    c.sfl = IF;
    apic_on();
    u64 v = 0x11;
    pc_io(&c, 0x20, 1, 1, &v);
    v = 0x20;
    pc_io(&c, 0x21, 1, 1, &v);
    v = 0x04;
    pc_io(&c, 0x21, 1, 1, &v);
    v = 0x01;
    pc_io(&c, 0x21, 1, 1, &v);
    v = 0x11;
    pc_io(&c, 0xa0, 1, 1, &v);
    v = 0x28;
    pc_io(&c, 0xa1, 1, 1, &v);
    v = 0x02;
    pc_io(&c, 0xa1, 1, 1, &v);
    v = 0x01;
    pc_io(&c, 0xa1, 1, 1, &v);
    v = 0xfd;
    pc_io(&c, 0x21, 1, 1, &v);
    v = 0xff;
    pc_io(&c, 0xa1, 1, 1, &v);
    apic_w(0x350, 0x700);
    c.apicbase &= ~(1ull << 11);
    pc_lock();
    pc_irq(1, 1);
    pc_unlock();
    v = 0x0a;
    pc_io(&c, 0x20, 1, 1, &v);
    pc_io(&c, 0x20, 1, 0, &v);
    eq("pic-irr-irq1", v & 2, 2);
    run_cpu();
    eq("pic-vector-irq1", last_vec, 0x21);
    v = 0x0b;
    pc_io(&c, 0x20, 1, 1, &v);
    pc_io(&c, 0x20, 1, 0, &v);
    eq("pic-isr-irq1", v & 2, 2);
    pc_lock();
    pc_irq(1, 0);
    pc_unlock();
    v = 0x20;
    pc_io(&c, 0x20, 1, 1, &v);
    v = 0x0b;
    pc_io(&c, 0x20, 1, 1, &v);
    pc_io(&c, 0x20, 1, 0, &v);
    eq("pic-eoi-isr-clear", v & 2, 0);

    v = 0x02;
    pc_io(&c, 0x4d0, 1, 1, &v);
    pc_lock();
    pc_irq(1, 1);
    pc_unlock();
    run_cpu();
    eq("pic-level-vector", last_vec, 0x21);
    v = 0x20;
    pc_io(&c, 0x20, 1, 1, &v);
    run_cpu();
    eq("pic-level-repeat", last_vec, 0x21);
    pc_lock();
    pc_irq(1, 0);
    pc_unlock();
    v = 0x20;
    pc_io(&c, 0x20, 1, 1, &v);
    run_cpu();
    eq("pic-level-drop", last_vec, -1);
    v = 0;
    pc_io(&c, 0x4d0, 1, 1, &v);

    v = 0xf9;
    pc_io(&c, 0x21, 1, 1, &v);
    v = 0xef;
    pc_io(&c, 0xa1, 1, 1, &v);
    pc_lock();
    pc_irq(12, 1);
    pc_unlock();
    run_cpu();
    eq("pic-slave-vector", last_vec, 0x2c);
    v = 0x0b;
    pc_io(&c, 0x20, 1, 1, &v);
    pc_io(&c, 0x20, 1, 0, &v);
    eq("pic-slave-master-isr", v & 4, 4);
    v = 0x20;
    pc_io(&c, 0xa0, 1, 1, &v);
    v = 0x20;
    pc_io(&c, 0x20, 1, 1, &v);
    pc_lock();
    pc_irq(12, 0);
    pc_unlock();

    v = 0xff;
    pc_io(&c, 0xa1, 1, 1, &v);
    v = 0xfd;
    pc_io(&c, 0x21, 1, 1, &v);
    pc_lock();
    pc_irq(1, 1);
    pc_unlock();
    v = 0x0c;
    pc_io(&c, 0x20, 1, 1, &v);
    pc_io(&c, 0x20, 1, 0, &v);
    eq("pic-poll-command", v, 0x81);
    pc_lock();
    pc_irq(1, 0);
    pc_unlock();
}


static void pit_o8(u8 port, u8 v) {
    u64 x = v;
    pc_io(&c, port, 1, 1, &x);
}
static u8 pit_i8(u8 port) {
    u64 x = 0;
    pc_io(&c, port, 1, 0, &x);
    return (u8)x;
}
static void pit_port61(u8 v) { pit_o8(0x61, v); }
static u8 pit_port61_r(void) { return pit_i8(0x61); }
static int pit_out2(void) { return (pit_port61_r() >> 5) & 1; }
static int pit_outbit(int ch) { return ch == 2 ? pit_out2() : (pit_read_status(0) >> 7) & 1; }
static void pit_setup(u64 t) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0);
    now_ns = t;
}
static void pit_at(u64 t0, u64 ticks) {
    now_ns = t0 + (u64)(((u128)ticks * 1000000000ull + 1193181ull) / 1193182ull);
}
static u16 pit_latch_read(int ch) {
    pit_o8(0x43, (u8)(ch << 6));
    u8 lo = pit_i8((u8)(0x40 + ch)), hi = pit_i8((u8)(0x40 + ch));
    return (u16)(lo | hi << 8);
}
static u8 pit_latch_byte(int ch) {
    pit_o8(0x43, (u8)(ch << 6));
    return pit_i8((u8)(0x40 + ch));
}
static void pit_wr1(int ch, u8 ctrl, u8 v) {
    pit_o8(0x43, ctrl);
    pit_o8((u8)(0x40 + ch), v);
}
static u8 pit_ctrl(int ch, int mode) { return (u8)(ch << 6 | 0x30 | mode << 1); }

static void test_pit_ext(void) {
    u64 t0, trig;
    // Latch command, latched value held across a second latch, lo then hi byte order.
    pit_setup(100000000000ull);
    pit_write(0, 0x30, 0x1234);
    t0 = now_ns;
    pit_at(t0, 100);
    pit_o8(0x43, 0x00);
    pit_at(t0, 250);
    pit_o8(0x43, 0x00);
    u8 lo = pit_i8(0x40), hi = pit_i8(0x40);
    eq("pit-latch-held", lo | hi << 8, 0x1234 - 100);
    pit_at(t0, 250);
    lo = pit_i8(0x40), hi = pit_i8(0x40);
    eq("pit-latch-released", lo | hi << 8, 0x1234 - 250);
    u8 st = pit_read_status(0);
    eq("pit-status-rw3", st & 0x3e, 0x30);
    pit_port61(1);
    pit_write(2, 0xb4, 1000);
    t0 = now_ns;
    pit_at(t0, 300);
    pit_o8(0x43, 0x80);
    pit_at(t0, 700);
    lo = pit_i8(0x42), hi = pit_i8(0x42);
    eq("pit-ch2-latch", lo | hi << 8, 700);
    eq("pit-ch2-latch-status", pit_read_status(2) & 0x3f, 0x34);

    // LSB-only and MSB-only counter writes, and the null-count bit during a partial write.
    pit_setup(100100000000ull);
    pit_wr1(0, 0x14, 0x32);
    t0 = now_ns;
    eq("pit-rw1-status", pit_read_status(0) & 0x3e, 0x14);
    eq("pit-rw1-latch", pit_latch_byte(0), 0x32);
    pit_at(t0, 49);
    run_cpu();
    eq("pit-rw1-early", last_vec, -1);
    pit_at(t0, 50);
    run_cpu();
    eq("pit-rw1-irq", last_vec, 0x70);
    apic_eoi();
    pit_setup(100200000000ull);
    pit_wr1(0, 0x24, 0x02);
    t0 = now_ns;
    eq("pit-rw2-status", pit_read_status(0) & 0x3e, 0x24);
    eq("pit-rw2-latch", pit_latch_byte(0), 0x02);
    pit_at(t0, 511);
    run_cpu();
    eq("pit-rw2-early", last_vec, -1);
    pit_at(t0, 512);
    run_cpu();
    eq("pit-rw2-irq", last_vec, 0x70);
    apic_eoi();
    pit_o8(0x43, 0x30);
    pit_o8(0x40, 0x34);
    eq("pit-null-partial", pit_read_status(0) & 0x40, 0x40);
    pit_o8(0x40, 0x12);
    eq("pit-null-loaded", pit_read_status(0) & 0x40, 0);
    eq("pit-partial-count", pit_latch_read(0), 0x1234);

    // Read-back: status listed before count when both are latched; values held across time.
    pit_setup(100300000000ull);
    pit_port61(1);
    pit_write(0, 0x34, 1000);
    pit_write(2, 0xb6, 2000);
    t0 = now_ns;
    pit_at(t0, 500);
    pit_o8(0x43, 0xca); // ch0 and ch2, count and status
    pit_at(t0, 800);
    eq("pit-readback-ch0-status", pit_i8(0x40), 0xb4);
    lo = pit_i8(0x40), hi = pit_i8(0x40);
    eq("pit-readback-ch0-count", lo | hi << 8, 500);
    eq("pit-readback-ch2-status", pit_i8(0x42), 0xb6);
    lo = pit_i8(0x42), hi = pit_i8(0x42);
    eq("pit-readback-ch2-count", lo | hi << 8, 1000);
    pit_at(t0, 600);
    pit_o8(0x43, 0xda); // ch0 and ch2, count only
    pit_at(t0, 700);
    lo = pit_i8(0x40), hi = pit_i8(0x40);
    eq("pit-readback-count0", lo | hi << 8, 400);
    lo = pit_i8(0x42), hi = pit_i8(0x42);
    eq("pit-readback-count2", lo | hi << 8, 800);
    pit_at(t0, 99);
    pit_o8(0x43, 0x00);
    pit_at(t0, 300);
    pit_o8(0x43, 0xd2); // count only for ch0, already latched
    pit_at(t0, 350);
    lo = pit_i8(0x40), hi = pit_i8(0x40);
    eq("pit-readback-keeps-latch", lo | hi << 8, 901);
    pit_at(t0, 999);
    eq("pit-readback-outbit-low", pit_read_status(0) >> 7, 0);

    // Modes 0-5 on channel 0 and channel 2.
    for (int ci = 0; ci < 2; ci++) {
        int ch = ci ? 2 : 0;
        u8 cbase = (u8)(ch << 6);
        pit_setup(101000000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(1);
        pit_write(ch, cbase | 0x30 | 0 << 1, 100);
        t0 = now_ns;
        eq("pit-m0-start-count", pit_latch_read(ch), 100);
        eq("pit-m0-out0", pit_outbit(ch), 0);
        pit_at(t0, 40);
        eq("pit-m0-mid-count", pit_latch_read(ch), 60);
        eq("pit-m0-mid-out", pit_outbit(ch), 0);
        pit_at(t0, 100);
        if (ch == 0) {
            run_cpu();
            eq("pit-m0-irq", last_vec, 0x70);
            apic_eoi();
        }
        eq("pit-m0-end-out", pit_outbit(ch), 1);
        pit_at(t0, 150);
        eq("pit-m0-stays-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m0-once", last_vec, -1);
        }

        pit_setup(101100000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(0);
        pit_write(ch, cbase | 0x30 | 1 << 1, 100);
        t0 = now_ns;
        if (ch == 2) {
            pit_at(t0, 200);
            eq("pit-m1-armed-high", pit_outbit(ch), 1);
            eq("pit-m1-armed-count", pit_latch_read(ch), 100);
            pit_port61(1);
            t0 = now_ns;
        }
        eq("pit-m1-start-count", pit_latch_read(ch), 100);
        eq("pit-m1-pulse-low", pit_outbit(ch), 0);
        pit_at(t0, 40);
        eq("pit-m1-mid-count", pit_latch_read(ch), 60);
        eq("pit-m1-mid-out", pit_outbit(ch), 0);
        pit_at(t0, 100);
        if (ch == 0) {
            run_cpu();
            eq("pit-m1-irq", last_vec, 0x70);
            apic_eoi();
        }
        eq("pit-m1-end-out", pit_outbit(ch), 1);
        pit_at(t0, 150);
        if (ch == 0) {
            run_cpu();
            eq("pit-m1-once", last_vec, -1);
        }
        if (ch == 2) {
            pit_at(t0, 200);
            pit_port61(0), pit_port61(1);
            trig = now_ns;
            pit_at(trig, 50);
            pit_port61(0), pit_port61(1);
            trig = now_ns;
            pit_at(trig, 50);
            eq("pit-m1-retrigger-mid", pit_latch_read(ch), 50);
            pit_at(trig, 99);
            eq("pit-m1-retrigger-low", pit_outbit(ch), 0);
            pit_at(trig, 100);
            eq("pit-m1-retrigger-end", pit_outbit(ch), 1);
        }

        pit_setup(101200000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(1);
        pit_write(ch, cbase | 0x30 | 2 << 1, 100);
        t0 = now_ns;
        eq("pit-m2-start-count", pit_latch_read(ch), 100);
        eq("pit-m2-start-out", pit_outbit(ch), 1);
        pit_at(t0, 50);
        eq("pit-m2-mid-count", pit_latch_read(ch), 50);
        eq("pit-m2-mid-out", pit_outbit(ch), 1);
        pit_at(t0, 99);
        eq("pit-m2-strobe-count", pit_latch_read(ch), 1);
        eq("pit-m2-strobe-out", pit_outbit(ch), 0);
        pit_at(t0, 100);
        eq("pit-m2-reload-count", pit_latch_read(ch), 100);
        eq("pit-m2-reload-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m2-irq1", last_vec, 0x70);
            apic_eoi();
        }
        pit_at(t0, 199);
        eq("pit-m2-strobe2-out", pit_outbit(ch), 0);
        pit_at(t0, 200);
        eq("pit-m2-reload2-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m2-irq2", last_vec, 0x70);
            apic_eoi();
        }

        pit_setup(101300000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(1);
        pit_write(ch, cbase | 0x30 | 3 << 1, 100);
        t0 = now_ns;
        eq("pit-m3-start-count", pit_latch_read(ch), 100);
        eq("pit-m3-start-out", pit_outbit(ch), 1);
        pit_at(t0, 25);
        eq("pit-m3-quarter-count", pit_latch_read(ch), 50);
        eq("pit-m3-quarter-out", pit_outbit(ch), 1);
        pit_at(t0, 49);
        eq("pit-m3-high-end-count", pit_latch_read(ch), 2);
        eq("pit-m3-high-end-out", pit_outbit(ch), 1);
        pit_at(t0, 50);
        eq("pit-m3-half-count", pit_latch_read(ch), 100);
        eq("pit-m3-half-out", pit_outbit(ch), 0);
        pit_at(t0, 75);
        eq("pit-m3-threequarter-count", pit_latch_read(ch), 50);
        pit_at(t0, 99);
        eq("pit-m3-low-end-count", pit_latch_read(ch), 2);
        eq("pit-m3-low-end-out", pit_outbit(ch), 0);
        pit_at(t0, 100);
        eq("pit-m3-reload-count", pit_latch_read(ch), 100);
        eq("pit-m3-reload-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m3-irq1", last_vec, 0x70);
            apic_eoi();
        }
        pit_at(t0, 200);
        if (ch == 0) {
            run_cpu();
            eq("pit-m3-irq2", last_vec, 0x70);
            apic_eoi();
        }
        pit_setup(101350000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(1);
        pit_write(ch, cbase | 0x30 | 3 << 1, 5);
        t0 = now_ns;
        eq("pit-m3-odd-0", pit_latch_read(ch), 5);
        pit_at(t0, 1);
        eq("pit-m3-odd-1", pit_latch_read(ch), 3);
        pit_at(t0, 2);
        eq("pit-m3-odd-2", pit_latch_read(ch), 1);
        eq("pit-m3-odd-out2", pit_outbit(ch), 1);
        pit_at(t0, 3);
        eq("pit-m3-odd-3", pit_latch_read(ch), 4);
        eq("pit-m3-odd-out3", pit_outbit(ch), 0);
        pit_at(t0, 4);
        eq("pit-m3-odd-4", pit_latch_read(ch), 2);
        pit_at(t0, 5);
        eq("pit-m3-odd-5", pit_latch_read(ch), 5);
        eq("pit-m3-odd-out5", pit_outbit(ch), 1);

        pit_setup(101400000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(1);
        pit_write(ch, cbase | 0x30 | 4 << 1, 100);
        t0 = now_ns;
        eq("pit-m4-start-count", pit_latch_read(ch), 100);
        eq("pit-m4-start-out", pit_outbit(ch), 1);
        pit_at(t0, 50);
        eq("pit-m4-mid-count", pit_latch_read(ch), 50);
        eq("pit-m4-mid-out", pit_outbit(ch), 1);
        pit_at(t0, 99);
        eq("pit-m4-pre-count", pit_latch_read(ch), 1);
        eq("pit-m4-pre-out", pit_outbit(ch), 1);
        pit_at(t0, 100);
        eq("pit-m4-strobe-count", pit_latch_read(ch), 0);
        eq("pit-m4-strobe-out", pit_outbit(ch), 0);
        if (ch == 0) {
            run_cpu();
            eq("pit-m4-irq", last_vec, 0x70);
            apic_eoi();
        }
        pit_at(t0, 101);
        eq("pit-m4-after-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m4-once", last_vec, -1);
        }
        pit_at(t0, 150);
        eq("pit-m4-stays-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m4-stays-once", last_vec, -1);
        }

        pit_setup(101500000000ull + (u64)ci * 10000000000ull);
        if (ch == 2)
            pit_port61(0);
        pit_write(ch, cbase | 0x30 | 5 << 1, 100);
        t0 = now_ns;
        if (ch == 2) {
            pit_at(t0, 200);
            eq("pit-m5-armed-out", pit_outbit(ch), 1);
            eq("pit-m5-armed-count", pit_latch_read(ch), 100);
            pit_port61(1);
            t0 = now_ns;
        }
        eq("pit-m5-start-count", pit_latch_read(ch), 100);
        eq("pit-m5-start-out", pit_outbit(ch), 1);
        pit_at(t0, 50);
        eq("pit-m5-mid-count", pit_latch_read(ch), 50);
        eq("pit-m5-mid-out", pit_outbit(ch), 1);
        pit_at(t0, 99);
        eq("pit-m5-pre-count", pit_latch_read(ch), 1);
        eq("pit-m5-pre-out", pit_outbit(ch), 1);
        pit_at(t0, 100);
        eq("pit-m5-strobe-count", pit_latch_read(ch), 0);
        eq("pit-m5-strobe-out", pit_outbit(ch), 0);
        if (ch == 0) {
            run_cpu();
            eq("pit-m5-irq", last_vec, 0x70);
            apic_eoi();
        }
        pit_at(t0, 101);
        eq("pit-m5-after-out", pit_outbit(ch), 1);
        if (ch == 0) {
            run_cpu();
            eq("pit-m5-once", last_vec, -1);
        }
        if (ch == 2) {
            pit_at(t0, 200);
            pit_port61(0), pit_port61(1);
            trig = now_ns;
            pit_at(trig, 50);
            pit_port61(0), pit_port61(1);
            trig = now_ns;
            pit_at(trig, 50);
            eq("pit-m5-retrigger-mid", pit_latch_read(ch), 50);
            eq("pit-m5-retrigger-out", pit_outbit(ch), 1);
            pit_at(trig, 100);
            eq("pit-m5-retrigger-strobe", pit_outbit(ch), 0);
            pit_at(trig, 101);
            eq("pit-m5-retrigger-end", pit_outbit(ch), 1);
        }
    }

    // Channel 2 gate through port 61h bit 0, and the output bit at bit 5.
    pit_setup(102000000000ull);
    pit_port61(0);
    pit_write(2, 0xb0, 100);
    t0 = now_ns;
    pit_at(t0, 200);
    eq("pit-gate-low-holds-count", pit_latch_read(2), 100);
    eq("pit-gate-low-holds-out", pit_out2(), 0);
    pit_port61(1);
    trig = now_ns;
    pit_at(trig, 60);
    eq("pit-gate-rise-count", pit_latch_read(2), 40);
    eq("pit-gate-rise-out", pit_out2(), 0);
    pit_at(trig, 100);
    eq("pit-gate-rise-end", pit_out2(), 1);

    pit_setup(102100000000ull);
    pit_port61(1);
    pit_write(2, 0xb0, 100);
    t0 = now_ns;
    pit_at(t0, 40);
    eq("pit-gate-pause-count0", pit_latch_read(2), 60);
    pit_port61(0);
    pit_at(t0, 500);
    eq("pit-gate-pause-count", pit_latch_read(2), 60);
    eq("pit-gate-pause-out", pit_out2(), 0);
    pit_port61(1);
    trig = now_ns;
    pit_at(trig, 59);
    eq("pit-gate-resume-count", pit_latch_read(2), 1);
    eq("pit-gate-resume-out", pit_out2(), 0);
    pit_at(trig, 60);
    eq("pit-gate-resume-end", pit_out2(), 1);

    pit_setup(102200000000ull);
    pit_port61(1);
    pit_write(2, 0xb4, 100);
    t0 = now_ns;
    pit_at(t0, 99);
    eq("pit-gate-m2-strobe", pit_out2(), 0);
    pit_port61(0);
    eq("pit-gate-m2-low-out", pit_out2(), 1);
    pit_at(t0, 500);
    eq("pit-gate-m2-held", pit_latch_read(2), 1);
    eq("pit-gate-m2-held-out", pit_out2(), 1);
    pit_port61(1);
    trig = now_ns;
    pit_at(trig, 0);
    eq("pit-gate-m2-reload", pit_latch_read(2), 100);
    eq("pit-gate-m2-reload-out", pit_out2(), 1);
    pit_at(trig, 99);
    eq("pit-gate-m2-restrobe", pit_out2(), 0);
    pit_at(trig, 100);
    eq("pit-gate-m2-reend", pit_out2(), 1);

    pit_setup(102300000000ull);
    pit_port61(1);
    pit_write(2, 0xb6, 100);
    t0 = now_ns;
    pit_at(t0, 75);
    eq("pit-gate-m3-low", pit_out2(), 0);
    pit_port61(0);
    eq("pit-gate-m3-force-high", pit_out2(), 1);
    pit_at(t0, 500);
    eq("pit-gate-m3-held-count", pit_latch_read(2), 50);
    eq("pit-gate-m3-held-out", pit_out2(), 1);
    pit_port61(1);
    trig = now_ns;
    pit_at(trig, 0);
    eq("pit-gate-m3-reload-count", pit_latch_read(2), 100);
    eq("pit-gate-m3-reload-out", pit_out2(), 1);
    pit_at(trig, 50);
    eq("pit-gate-m3-reload-low", pit_out2(), 0);

    pit_setup(102400000000ull);
    pit_port61(1);
    pit_write(2, 0xb8, 100);
    t0 = now_ns;
    pit_at(t0, 60);
    eq("pit-gate-m4-count0", pit_latch_read(2), 40);
    pit_port61(0);
    pit_at(t0, 500);
    eq("pit-gate-m4-held-count", pit_latch_read(2), 40);
    eq("pit-gate-m4-held-out", pit_out2(), 1);
    pit_port61(1);
    trig = now_ns;
    pit_at(trig, 39);
    eq("pit-gate-m4-resume-out", pit_out2(), 1);
    pit_at(trig, 40);
    eq("pit-gate-m4-strobe", pit_out2(), 0);
    pit_at(trig, 41);
    eq("pit-gate-m4-after", pit_out2(), 1);

    pit_setup(102500000000ull);
    pit_port61(0);
    pit_write(2, 0xba, 100);
    t0 = now_ns;
    pit_at(t0, 200);
    pit_port61(1);
    trig = now_ns;
    pit_at(trig, 50);
    eq("pit-gate-m5-count0", pit_latch_read(2), 50);
    pit_port61(0);
    pit_at(trig, 100);
    eq("pit-gate-m5-ignores-low", pit_out2(), 0);
    pit_at(trig, 101);
    eq("pit-gate-m5-ignores-low-end", pit_out2(), 1);

    pit_port61(0x03);
    eq("pit-port61-speaker-bit", pit_port61_r() & 3, 3);
    pit_port61(0x02);
    eq("pit-port61-speaker-kept", pit_port61_r() & 3, 2);
    pc_power_on();
}
static void pic_out(u32 port, u64 v) { pc_io(&c, port, 1, 1, &v); }
static u64 pic_in(u32 port) {
    u64 v = 0;
    pc_io(&c, port, 1, 0, &v);
    return v;
}
static u64 pic_stat(int s, int isr) {
    pic_out(s ? 0xa0 : 0x20, isr ? 0x0b : 0x0a);
    return pic_in(s ? 0xa0 : 0x20);
}
static void pic_setup(void) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    c.apicbase &= ~(1ull << 11);
    pic_out(0x20, 0x11), pic_out(0x21, 0x20), pic_out(0x21, 0x04), pic_out(0x21, 0x01);
    pic_out(0xa0, 0x11), pic_out(0xa1, 0x28), pic_out(0xa1, 0x02), pic_out(0xa1, 0x01);
    pic_out(0x21, 0xff), pic_out(0xa1, 0xff);
}
int pc_pic_test_ack(void);
void pc_pic_test_set_irr(int s, u8 v);
static void test_pic(void) {
    pic_setup();
    eq("pic-elcr-master-reset", pic_in(0x4d0), 0);
    eq("pic-elcr-slave-reset", pic_in(0x4d1), 0x0c);

    // edge-triggered IRQ1: an edge latches one request; a line held high does not ring again.
    pic_out(0x21, 0xfd);
    irq_line(1, 1);
    eq("pic-edge-irr", pic_stat(0, 0) & 2, 2);
    run_cpu();
    eq("pic-edge-vector", last_vec, 0x21);
    pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-edge-high-quiet", last_vec, -1);
    irq_line(1, 0), irq_line(1, 1);
    run_cpu();
    eq("pic-edge-retrigger", last_vec, 0x21);
    irq_line(1, 0), pic_out(0x20, 0x20);

    // level-triggered IRQ3: rings again after EOI while the line is high; dropping clears IRR.
    pic_setup();
    pic_out(0x4d0, 0x08);
    pic_out(0x21, 0xf7);
    irq_line(3, 1);
    eq("pic-level-irr", pic_stat(0, 0) & 8, 8);
    run_cpu();
    eq("pic-level-vector", last_vec, 0x23);
    pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-level-repeat", last_vec, 0x23);
    irq_line(3, 0);
    eq("pic-level-irr-drop", pic_stat(0, 0) & 8, 0);
    run_cpu();
    eq("pic-level-drop-quiet", last_vec, -1);
    pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-level-after-eoi", last_vec, -1);

    // switching a line held high from edge to level raises its IRR.
    pic_setup();
    pic_out(0x21, 0xdf);
    irq_line(5, 1);
    run_cpu();
    eq("pic-elcr-edge-vector", last_vec, 0x25);
    pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-elcr-edge-quiet", last_vec, -1);
    pic_out(0x4d0, 0x20);
    eq("pic-elcr-switch-irr", pic_stat(0, 0) & 0x20, 0x20);
    run_cpu();
    eq("pic-elcr-switch-vector", last_vec, 0x25);
    pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-elcr-switch-repeat", last_vec, 0x25);
    irq_line(5, 0), pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-elcr-switch-drop", last_vec, -1);

    // slave ELCR pin (IRQ12) is level triggered independently of the master.
    pic_setup();
    pic_out(0x4d1, 0x10);
    pic_out(0x21, 0xfb), pic_out(0xa1, 0xef);
    irq_line(12, 1);
    run_cpu();
    eq("pic-slave-level-vector", last_vec, 0x2c);
    pic_out(0xa0, 0x20), pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-slave-level-repeat", last_vec, 0x2c);
    irq_line(12, 0);
    eq("pic-slave-level-irr-drop", pic_stat(1, 0) & 0x10, 0);
    pic_out(0xa0, 0x20), pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-slave-level-drop", last_vec, -1);

    // special mask mode lets a masked in-service IRQ1 be preempted by lower priority IRQ3.
    pic_setup();
    pic_out(0x21, 0xfd);
    irq_line(1, 1);
    run_cpu();
    eq("pic-smm-setup", last_vec, 0x21);
    irq_line(1, 0);
    pic_out(0x21, 0xf7);
    irq_line(3, 1);
    run_cpu();
    eq("pic-smm-blocked", last_vec, -1);
    pic_out(0x20, 0x28);
    run_cpu();
    eq("pic-smm-esmm-ignored", last_vec, -1);
    pic_out(0x20, 0x68);
    run_cpu();
    eq("pic-smm-vector", last_vec, 0x23);
    pic_out(0x20, 0x20);
    eq("pic-smm-eoi-top", pic_stat(0, 1), 8);
    pic_out(0x20, 0x48);
    pic_out(0x20, 0x20);
    irq_line(3, 0);

    // rotate on non-specific EOI and specific EOI, set priority, auto rotation.
    pic_setup();
    pic_out(0x21, 0xbe);
    irq_line(0, 1), irq_line(6, 1);
    run_cpu();
    eq("pic-prio-default", last_vec, 0x20);
    irq_line(0, 0), irq_line(6, 0);
    pic_setup();
    pic_out(0x21, 0xdf);
    irq_line(5, 1);
    run_cpu();
    eq("pic-rot-setup", last_vec, 0x25);
    irq_line(5, 0);
    pic_out(0x20, 0xa0);
    eq("pic-rot-ns-isr", pic_stat(0, 1), 0);
    pic_out(0x21, 0xbe);
    irq_line(0, 1), irq_line(6, 1);
    eq("pic-rot-ns-irr", pic_stat(0, 0) & 0x41, 0x41);
    run_cpu();
    eq("pic-rot-ns-priority", last_vec, 0x26);
    irq_line(0, 0), irq_line(6, 0), pic_out(0x20, 0x20);

    pic_setup();
    pic_out(0x21, 0xf7);
    irq_line(3, 1);
    run_cpu();
    eq("pic-rot-spec-setup", last_vec, 0x23);
    irq_line(3, 0);
    pic_out(0x20, 0xe3);
    eq("pic-rot-spec-isr", pic_stat(0, 1), 0);
    pic_out(0x21, 0xdd);
    irq_line(1, 1), irq_line(5, 1);
    run_cpu();
    eq("pic-rot-spec-priority", last_vec, 0x25);
    irq_line(1, 0), irq_line(5, 0), pic_out(0x20, 0x20);

    pic_setup();
    pic_out(0x20, 0xc5);
    pic_out(0x21, 0xbe);
    irq_line(0, 1), irq_line(6, 1);
    run_cpu();
    eq("pic-setprio-priority", last_vec, 0x26);
    irq_line(0, 0), irq_line(6, 0), pic_out(0x20, 0x20);

    pic_setup();
    pic_out(0x20, 0x80);
    pic_out(0x21, 0xf7);
    irq_line(3, 1);
    run_cpu();
    eq("pic-autorot-setup", last_vec, 0x23);
    irq_line(3, 0);
    pic_out(0x20, 0x20);
    eq("pic-autorot-isr", pic_stat(0, 1), 0);
    pic_out(0x21, 0xdd);
    irq_line(1, 1), irq_line(5, 1);
    run_cpu();
    eq("pic-autorot-priority", last_vec, 0x21); // rotate-in-AEOI does not rotate on a manual EOI: IRQ1 still beats IRQ5
    pic_out(0x20, 0x00); // OCW2 000 clears rotate-in-AEOI (010 is a no-op)
    irq_line(1, 0), irq_line(5, 0), pic_out(0x20, 0x20);

    pic_setup();
    pic_out(0x21, 0xf7);
    irq_line(3, 1);
    run_cpu();
    eq("pic-spec-eoi-setup", last_vec, 0x23);
    irq_line(3, 0);
    pic_out(0x20, 0x63);
    eq("pic-spec-eoi-isr", pic_stat(0, 1), 0);
    pic_out(0x21, 0xbe);
    irq_line(0, 1), irq_line(6, 1);
    run_cpu();
    eq("pic-spec-eoi-no-rotate", last_vec, 0x20);
    irq_line(0, 0), irq_line(6, 0), pic_out(0x20, 0x20);

    // poll command: returns the highest-priority unmasked request and acknowledges it.
    pic_setup();
    pic_out(0x21, 0xfd);
    pic_out(0x20, 0x0c);
    eq("pic-poll-none", pic_in(0x20), 0);
    eq("pic-poll-none-isr", pic_stat(0, 1), 0);
    pic_out(0x21, 0xff);
    irq_line(1, 1);
    pic_out(0x20, 0x0c);
    eq("pic-poll-masked", pic_in(0x20), 0);
    pic_out(0x21, 0xfd);
    pic_out(0x20, 0x0c);
    eq("pic-poll-irq1", pic_in(0x20), 0x81);
    eq("pic-poll-irq1-isr", pic_stat(0, 1) & 2, 2);
    eq("pic-poll-irq1-irr", pic_stat(0, 0) & 2, 0);
    eq("pic-poll-cleared", pic_in(0x20), 0);
    irq_line(1, 0);
    pic_setup();
    pic_out(0x20, 0xc5);
    pic_out(0x21, 0xbe);
    irq_line(0, 1), irq_line(6, 1);
    pic_out(0x20, 0x0c);
    eq("pic-poll-priority", pic_in(0x20), 0x86);
    eq("pic-poll-priority-isr", pic_stat(0, 1), 0x40);
    irq_line(0, 0), irq_line(6, 0);
    pic_setup();
    pic_out(0x21, 0xfb), pic_out(0xa1, 0xef);
    irq_line(12, 1);
    pic_out(0xa0, 0x0c);
    eq("pic-poll-slave", pic_in(0xa0), 0x84);
    eq("pic-poll-slave-isr", pic_stat(1, 1), 0x10);
    irq_line(12, 0);
    // polling the master for a slave request answers IR2 and leaves the slave for its own poll
    pic_setup();
    pic_out(0x21, 0xfb), pic_out(0xa1, 0xef);
    irq_line(12, 1);
    pic_out(0x20, 0x0c);
    eq("pic-poll-master-cascade", pic_in(0x20), 0x82);
    eq("pic-poll-master-slave-isr", pic_stat(1, 1), 0);
    pic_out(0xa0, 0x0c);
    eq("pic-poll-master-then-slave", pic_in(0xa0), 0x84);
    irq_line(12, 0);

    // cascade through master IR2, including slave nesting and master priority/masking.
    pic_setup();
    pic_out(0x21, 0xfb), pic_out(0xa1, 0xef);
    irq_line(12, 1);
    eq("pic-cascade-master-irr", pic_stat(0, 0) & 4, 4);
    eq("pic-cascade-slave-irr", pic_stat(1, 0) & 0x10, 0x10);
    run_cpu();
    eq("pic-cascade-vector", last_vec, 0x2c);
    eq("pic-cascade-master-isr", pic_stat(0, 1), 4);
    eq("pic-cascade-slave-isr", pic_stat(1, 1), 0x10);
    pic_out(0xa1, 0xed);
    irq_line(9, 1);
    run_cpu();
    eq("pic-cascade-nested-vector", last_vec, 0x29);
    eq("pic-cascade-nested-slave-isr", pic_stat(1, 1), 0x12);
    irq_line(9, 0), irq_line(12, 0);
    pic_out(0xa0, 0x20);
    eq("pic-cascade-eoi-top", pic_stat(1, 1), 0x10);
    pic_out(0xa0, 0x20), pic_out(0x20, 0x20);
    eq("pic-cascade-eoi-slave", pic_stat(1, 1), 0);
    eq("pic-cascade-eoi-master", pic_stat(0, 1), 0);

    pic_setup();
    pic_out(0x21, 0xf9), pic_out(0xa1, 0xef);
    irq_line(1, 1);
    run_cpu();
    eq("pic-cascade-master-hi-setup", last_vec, 0x21);
    irq_line(1, 0);
    irq_line(12, 1);
    eq("pic-cascade-master-hi-irr2", pic_stat(0, 0) & 4, 4);
    run_cpu();
    eq("pic-cascade-master-hi-blocks", last_vec, -1);
    pic_out(0x20, 0x20);
    run_cpu();
    eq("pic-cascade-master-hi-release", last_vec, 0x2c);
    irq_line(12, 0), pic_out(0xa0, 0x20), pic_out(0x20, 0x20);

    pic_setup();
    pic_out(0xa1, 0xef);
    irq_line(12, 1);
    eq("pic-cascade-masked-irr", pic_stat(0, 0) & 4, 4);
    run_cpu();
    eq("pic-cascade-masked-blocked", last_vec, -1);
    pic_out(0x21, 0xfb);
    run_cpu();
    eq("pic-cascade-masked-release", last_vec, 0x2c);
    irq_line(12, 0), pic_out(0xa0, 0x20), pic_out(0x20, 0x20);

    // spurious IRQ7 / IRQ15: vector IR7 is returned, no ISR bit is set.
    pic_setup();
    pic_out(0x21, 0xfb);
    eq("pic-spurious-irq7", pc_pic_test_ack(), 0x27);
    eq("pic-spurious-irq7-isr", pic_stat(0, 1), 0);
    eq("pic-spurious-irq7-irr", pic_stat(0, 0), 0);
    pc_pic_test_set_irr(0, 4);
    eq("pic-spurious-irq15", pc_pic_test_ack(), 0x2f);
    eq("pic-spurious-irq15-master-isr", pic_stat(0, 1), 4);
    eq("pic-spurious-irq15-slave-isr", pic_stat(1, 1), 0);
    pic_out(0x20, 0x20);
    eq("pic-spurious-irq15-eoi", pic_stat(0, 1), 0);
}

static char com2clip[64];
static int com2n;
void pc_serial3_test_auto(int on);
static void com2_cb(const char *s) { snprintf(com2clip, sizeof com2clip, "%s", s); com2n++; }
static u8 cmos_r(u8 reg) {
    u64 v = reg;
    pc_io(&c, 0x70, 1, 1, &v);
    pc_io(&c, 0x71, 1, 0, &v);
    return (u8)v;
}
static void cmos_w(u8 reg, u8 val) {
    u64 v = reg;
    pc_io(&c, 0x70, 1, 1, &v);
    v = val;
    pc_io(&c, 0x71, 1, 1, &v);
}
static int bcd_ok(u8 v, int lo, int hi) {
    int x = (v >> 4) * 10 + (v & 15);
    return (v & 15) <= 9 && (v >> 4) <= 9 && x >= lo && x <= hi;
}

static void test_serial_monitor(void) {
    pc_power_on();
    u64 v = 0;
    check("com3-disabled-by-default", !pc_io(&c, 0x3e8, 1, 0, &v));
    int fds[2];
    if (pipe(fds)) { check("com3-pipe", 0); return; }
    check("com3-attach", pc_serial3_set_fd(fds[0], 0));
    check("com3-port-present", pc_io(&c, 0x3e8, 1, 0, &v));
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 0x10);
    io_out(0x3e8, 1, 'M');
    check("com3-loopback-ready", io_in(0x3ed, 1) & 1);
    eq("com3-loopback-byte", io_in(0x3e8, 1), 'M');
    io_out(0x3ec, 1, 8);
    check("com3-host-source", write(fds[1], "Hi", 2) == 2);
    run_cpu();
    now_ns += 10000000;
    run_cpu();
    eq("com3-host-byte1", io_in(0x3e8, 1), 'H');
    eq("com3-host-byte2", io_in(0x3e8, 1), 'i');
    eq("com1-unaffected", io_in(0x3fd, 1) & 1, 0);
    eq("com2-unaffected", io_in(0x2fd, 1) & 1, 0);
    close(fds[1]);
    pc_serial3_set_fd(-1, 0);
    pc_power_on();
    check("com3-detached", !pc_io(&c, 0x3e8, 1, 0, &v));
}

static void test_serial_duplex(void) {
    pc_power_on();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { check("com3-socketpair", 0); return; }
    fcntl(fds[1], F_SETFL, O_NONBLOCK);
    check("com3-duplex-attach", pc_serial3_set_fd(fds[0], 1));
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    io_out(0x3e8, 1, 'X');
    now_ns += 10000000;
    run_cpu();
    char c = 0;
    eq("com3-nonfifo-tx", read(fds[1], &c, 1), 1);
    eq("com3-nonfifo-byte", c, 'X');
    io_out(0x3ea, 1, 1);
    io_out(0x3e8, 1, 'Y');
    now_ns += 10000000;
    run_cpu();
    now_ns += 10000000;
    run_cpu();
    eq("com3-fifo-tx", read(fds[1], &c, 1), 1);
    eq("com3-fifo-byte", c, 'Y');
    check("com3-reply", write(fds[1], "Z", 1) == 1);
    now_ns += 10000000;
    run_cpu();
    eq("com3-duplex-rx", io_in(0x3e8, 1), 'Z');
    io_out(0x3ec, 1, 0x10);
    io_out(0x3e8, 1, 'L');
    now_ns += 10000000;
    run_cpu();
    check("com3-loopback-does-not-transmit", read(fds[1], &c, 1) < 0);
    eq("com3-duplex-loopback", io_in(0x3e8, 1), 'L');
    check("com3-loopback-host-input", write(fds[1], "Q", 1) == 1);
    now_ns += 10000000;
    run_cpu();
    io_out(0x3ec, 1, 8);
    now_ns += 10000000;
    run_cpu();
    eq("com3-loopback-host-input-discarded", io_in(0x3ed, 1) & 1, 0);
    pc_serial3_set_fd(-1, 0);
    close(fds[1]);
    pc_power_on();
}

static void test_serial_tty(void) {
    pc_power_on();
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL)) { check("com3-pty", 0); return; }
    fcntl(master, F_SETFL, O_NONBLOCK);
    int competing = open(ttyname(slave), O_RDWR | O_NOCTTY | O_NONBLOCK);
    check("com3-competing-open", competing >= 0);
    if (competing >= 0) {
        check("com3-competing-lock", flock(competing, LOCK_EX | LOCK_NB) == 0);
        int claimed = pc_serial3_set_fd(slave, 1);
        check("com3-reject-cooperating-owner", !claimed);
        close(competing);
        if (claimed) { pc_serial3_set_fd(-1, 0); close(master); return; }
    }
    struct termios t;
    check("com3-pty-get", tcgetattr(slave, &t) == 0);
    t.c_cflag |= CSTOPB;
    cfsetspeed(&t, B9600);
    check("com3-pty-seed", tcsetattr(slave, TCSANOW, &t) == 0);
    check("com3-pty-attach", pc_serial3_set_fd(slave, 1));
    check("com3-pty-settings", tcgetattr(slave, &t) == 0);
    eq("com3-default-baud", cfgetospeed(&t), B115200);
    eq("com3-default-8n1", t.c_cflag & (CSIZE | CSTOPB | PARENB), CS8);
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    io_out(0x3e8, 1, 'A');
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 12);
    io_out(0x3e9, 1, 0);
    io_out(0x3eb, 1, 3);
    check("com3-pty-settings-before-poll", tcgetattr(slave, &t) == 0);
    eq("com3-queued-byte-keeps-old-baud", cfgetospeed(&t), B115200);
    io_out(0x3e8, 1, 'B');
    now_ns += 10000000; run_cpu();
    char byte = 0;
    eq("com3-pre-change-byte-delivered", read(master, &byte, 1), 1);
    eq("com3-pre-change-byte", byte, 'A');
    check("com3-post-change-byte-not-yet-sent", read(master, &byte, 1) < 0 && errno == EAGAIN);
    now_ns += 10000000; run_cpu();
    now_ns += 10000000; run_cpu();
    check("com3-pty-settings-after-poll", tcgetattr(slave, &t) == 0);
    eq("com3-baud-after-drain", cfgetospeed(&t), B9600);
    eq("com3-post-change-byte-delivered", read(master, &byte, 1), 1);
    eq("com3-post-change-byte", byte, 'B');
    io_out(0x3ec, 1, 0x10);
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 1);
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    now_ns += 10000000; run_cpu();
    check("com3-pty-settings-after-loopback", tcgetattr(slave, &t) == 0);
    eq("com3-loopback-restores-baud", cfgetospeed(&t), B115200);
    pc_serial3_set_fd(-1, 0);
    close(master);
    pc_power_on();
}

static void test_serial_threaded(void) {
    // Exercise the production serial worker loop with real waits rather than
    // the simulated clock the other COM3 tests use.
    pc_power_on();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { check("com3-threaded-socketpair", 0); return; }
    fcntl(fds[1], F_SETFL, O_NONBLOCK);
    pc_serial3_test_auto(1);
    check("com3-threaded-attach", pc_serial3_set_fd(fds[0], 1));
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    io_out(0x3e8, 1, 'T');
    struct pollfd p = {.fd = fds[1], .events = POLLIN};
    check("com3-threaded-tx-ready", poll(&p, 1, 1000) == 1);
    char b = 0;
    eq("com3-threaded-tx-read", read(fds[1], &b, 1), 1);
    eq("com3-threaded-tx-byte", b, 'T');
    check("com3-threaded-reply-write", write(fds[1], "R", 1) == 1);
    int got = 0;
    for (int i = 0; i < 1000 && !got; i++) {
        if (io_in(0x3ed, 1) & 1) got = 1; // COM3 line status: data ready
        else usleep(1000);
    }
    check("com3-threaded-rx-ready", got);
    eq("com3-threaded-rx-byte", io_in(0x3e8, 1), 'R');
    close(fds[1]);
    int off = 0;
    for (int i = 0; i < 1000 && !off; i++) {
        if (!io_in(0x3ee, 1)) off = 1;
        else usleep(1000);
    }
    check("com3-threaded-disconnect", off);
    pc_serial3_test_auto(0);
    pc_serial3_set_fd(-1, 0);
    pc_power_on();
}

void pc_serial3_test_hook(void (*fn)(int event));
static volatile int serial_hook_event, serial_hook_entered, serial_hook_release;
static void serial_test_hook(int event) {
    if (__atomic_load_n(&serial_hook_event, __ATOMIC_SEQ_CST) != event) return;
    __atomic_store_n(&serial_hook_event, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&serial_hook_entered, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&serial_hook_release, __ATOMIC_SEQ_CST)) usleep(1000);
    __atomic_store_n(&serial_hook_release, 0, __ATOMIC_SEQ_CST);
}
static void serial_hook_arm(int event) {
    __atomic_store_n(&serial_hook_entered, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&serial_hook_release, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&serial_hook_event, event, __ATOMIC_SEQ_CST);
}
static int serial_hook_wait(void) {
    for (int i = 0; i < 2000; i++) {
        if (__atomic_load_n(&serial_hook_entered, __ATOMIC_SEQ_CST)) return 1;
        usleep(1000);
    }
    return 0;
}
static void serial_hook_release_now(void) { __atomic_store_n(&serial_hook_release, 1, __ATOMIC_SEQ_CST); }

// Guest restart while a host write is in flight: the old result must not advance
// the cleared queue (which used to wrap and stream garbage to the port).
static void test_serial_reset_during_write(void) {
    pc_power_on();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { check("com3-epoch-socketpair", 0); return; }
    fcntl(fds[1], F_SETFL, O_NONBLOCK);
    pc_serial3_test_hook(serial_test_hook);
    pc_serial3_test_auto(1);
    check("com3-epoch-attach", pc_serial3_set_fd(fds[0], 1));
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    serial_hook_arm(2);
    io_out(0x3e8, 1, 'A');
    check("com3-epoch-write-in-flight", serial_hook_wait());
    pc_power_on(); // reset while the worker is about to call write()
    serial_hook_release_now();
    usleep(50000);
    char buf[16];
    int total = 0;
    for (;;) {
        ssize_t n = read(fds[1], buf, sizeof buf);
        if (n <= 0) break;
        total += (int)n;
        if (total > 4) break;
    }
    check("com3-epoch-no-flood", total <= 1);
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    io_out(0x3e8, 1, 'B');
    char got = 0;
    for (int i = 0; i < 1000 && !got; i++) {
        if (read(fds[1], &got, 1) == 1) break;
        got = 0;
        usleep(1000);
    }
    eq("com3-epoch-new-session", got, 'B');
    pc_serial3_test_hook(0);
    pc_serial3_test_auto(0);
    pc_serial3_set_fd(-1, 0);
    close(fds[1]);
    pc_power_on();
}

// A line change made while serial3_apply_line is running must still be applied.
static void test_serial_line_change_in_flight(void) {
    pc_power_on();
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL)) { check("com3-line-pty", 0); return; }
    fcntl(master, F_SETFL, O_NONBLOCK);
    pc_serial3_test_hook(serial_test_hook);
    pc_serial3_test_auto(1);
    check("com3-line-attach", pc_serial3_set_fd(slave, 1));
    serial_hook_arm(1);
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 12);
    io_out(0x3e9, 1, 0);
    io_out(0x3eb, 1, 3); // 9600 8N1 queued
    check("com3-line-apply-in-flight", serial_hook_wait());
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 12);
    io_out(0x3e9, 1, 0);
    io_out(0x3eb, 1, 0x1a); // 9600 7E1 while 8N1 is being applied
    serial_hook_release_now();
    struct termios t;
    int ok = 0;
    for (int i = 0; i < 2000 && !ok; i++) {
        if (!tcgetattr(slave, &t) && (t.c_cflag & CSIZE) == CS7 && (t.c_cflag & PARENB) && !(t.c_cflag & PARODD)) ok = 1;
        else usleep(1000);
    }
    check("com3-line-change-not-lost", ok);
    if (!ok) tcgetattr(slave, &t);
    eq("com3-line-final-baud", cfgetospeed(&t), B9600);
    pc_serial3_test_hook(0);
    pc_serial3_test_auto(0);
    pc_serial3_set_fd(-1, 0);
    close(master);
    pc_power_on();
}

// Bytes from a read that was under way while loopback switched on and off must
// not reach the guest.
static void test_serial_loopback_during_read(void) {
    pc_power_on();
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { check("com3-readloop-socketpair", 0); return; }
    fcntl(fds[1], F_SETFL, O_NONBLOCK);
    pc_serial3_test_hook(serial_test_hook);
    pc_serial3_test_auto(1);
    check("com3-readloop-attach", pc_serial3_set_fd(fds[0], 1));
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    serial_hook_arm(3);
    check("com3-readloop-in-flight", serial_hook_wait());
    check("com3-readloop-host-byte", write(fds[1], "Q", 1) == 1);
    io_out(0x3ec, 1, 0x10); // loopback on
    io_out(0x3ec, 1, 8);    // loopback off again while read() is under way
    serial_hook_release_now();
    usleep(30000);
    eq("com3-readloop-byte-dropped", io_in(0x3ed, 1) & 1, 0);
    pc_serial3_test_hook(0);
    pc_serial3_test_auto(0);
    pc_serial3_set_fd(-1, 0);
    close(fds[1]);
    pc_power_on();
}

// A reset while a line change is being applied must make the next session
// apply its own settings instead of trusting the stale cached divisor/format.
static void test_serial_reset_during_line_apply(void) {
    pc_power_on();
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL)) { check("com3-rline-pty", 0); return; }
    fcntl(master, F_SETFL, O_NONBLOCK);
    pc_serial3_test_hook(serial_test_hook);
    pc_serial3_test_auto(1);
    check("com3-rline-attach", pc_serial3_set_fd(slave, 1));
    serial_hook_arm(1);
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 12);
    io_out(0x3e9, 1, 0);
    io_out(0x3eb, 1, 0x1a); // 9600 7E1 queued
    check("com3-rline-apply-in-flight", serial_hook_wait());
    pc_power_on(); // reset while the setting is being applied
    serial_hook_release_now();
    struct termios t;
    int stale = 0;
    for (int i = 0; i < 2000 && !stale; i++) {
        if (!tcgetattr(slave, &t) && cfgetospeed(&t) == B9600 && (t.c_cflag & CSIZE) == CS7 && (t.c_cflag & PARENB) && !(t.c_cflag & PARODD)) stale = 1;
        else usleep(1000);
    }
    check("com3-rline-stale-applied", stale);
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 1);
    io_out(0x3e9, 1, 0);
    io_out(0x3eb, 1, 3); // 115200 8N1 for the new session
    int ok = 0;
    for (int i = 0; i < 2000 && !ok; i++) {
        if (!tcgetattr(slave, &t) && cfgetospeed(&t) == B115200 && (t.c_cflag & CSIZE) == CS8 && !(t.c_cflag & PARENB)) ok = 1;
        else usleep(1000);
    }
    check("com3-rline-new-session-settings", ok);
    pc_serial3_test_hook(0);
    pc_serial3_test_auto(0);
    pc_serial3_set_fd(-1, 0);
    close(master);
    pc_power_on();
}

// A successful write that finishes after a reset leaves bytes in the host tty:
// the next line change has to wait for them to drain before changing settings.
static void test_serial_write_dirty_after_reset(void) {
    pc_power_on();
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL)) { check("com3-wdirty-pty", 0); return; }
    fcntl(master, F_SETFL, O_NONBLOCK);
    pc_serial3_test_hook(serial_test_hook);
    pc_serial3_test_auto(1);
    check("com3-wdirty-attach", pc_serial3_set_fd(slave, 1));
    io_out(0x3eb, 1, 3);
    io_out(0x3ec, 1, 8);
    serial_hook_arm(2);
    io_out(0x3e8, 1, 'A');
    check("com3-wdirty-write-in-flight", serial_hook_wait());
    pc_power_on(); // reset while the worker is about to write()
    serial_hook_release_now();
    io_out(0x3eb, 1, 0x83);
    io_out(0x3e8, 1, 12);
    io_out(0x3e9, 1, 0);
    io_out(0x3eb, 1, 0x1a); // 9600 7E1 while the old byte is still queued in the tty
    usleep(50000);
    struct termios t;
    int waited = !tcgetattr(slave, &t) && cfgetospeed(&t) == B115200 && (t.c_cflag & CSIZE) == CS8 && !(t.c_cflag & PARENB);
    check("com3-wdirty-waits-for-drain", waited);
    char junk[64];
    while (read(master, junk, sizeof junk) > 0) {}
    int ok = 0;
    for (int i = 0; i < 2000 && !ok; i++) {
        if (!tcgetattr(slave, &t) && cfgetospeed(&t) == B9600 && (t.c_cflag & CSIZE) == CS7 && (t.c_cflag & PARENB) && !(t.c_cflag & PARODD)) ok = 1;
        else usleep(1000);
    }
    check("com3-wdirty-applies-after-drain", ok);
    pc_serial3_test_hook(0);
    pc_serial3_test_auto(0);
    pc_serial3_set_fd(-1, 0);
    close(master);
    pc_power_on();
}

static void test_rtc_pm_serial(void) {
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(8, 0x78, 0);
    eq("rtc-regA", cmos_r(0x0a) & 0x7f, 0x26);
    eq("rtc-regD", cmos_r(0x0d), 0x80);
    check("rtc-regB", cmos_r(0x0b) & 2);
    check("rtc-sec-bcd", bcd_ok(cmos_r(0), 0, 59));
    check("rtc-min-bcd", bcd_ok(cmos_r(2), 0, 59));
    check("rtc-hour-bcd", bcd_ok(cmos_r(4), 0, 23));
    check("rtc-day-bcd", bcd_ok(cmos_r(7), 1, 31));
    check("rtc-month-bcd", bcd_ok(cmos_r(8), 1, 12));
    check("rtc-century", bcd_ok(cmos_r(0x32), 19, 30));
    cmos_w(0x40, 0x5a);
    eq("rtc-nvram", cmos_r(0x40), 0x5a);
    cmos_w(0x40, 0xa5);
    eq("rtc-nvram2", cmos_r(0x40), 0xa5);

    // SET stops updates and makes the time registers writable.
    cmos_w(0x0b, 0x82);
    cmos_w(0, 0x55), cmos_w(2, 0x44), cmos_w(4, 0x33);
    cmos_w(0x0b, 0x02);
    // The 24/12 hour mode bit is read/write.
    cmos_w(0x0b, 0x00);
    cmos_w(0x0b, 0x02);

    now_ns = 9000000000ull;
    cmos_w(0x0a, 0x26);
    cmos_w(0x0b, 0x42);
    u64 period = (1000000000ull << (6 - 1)) / 32768ull;
    now_ns += period * 2;
    run_cpu();
    eq("rtc-pirq1", last_vec, 0x78);
    apic_eoi();
    u8 rc = cmos_r(0x0c);
    eq("rtc-regC-pf", rc & 0xc0, 0xc0);
    eq("rtc-regC-clear", cmos_r(0x0c), 0);
    now_ns += period;
    run_cpu();
    eq("rtc-pirq2", last_vec, 0x78);
    apic_eoi();
    eq("rtc-regC-second", cmos_r(0x0c) & 0xc0, 0xc0);
    cmos_w(0x0b, 0x02);
    now_ns += period * 4;
    run_cpu();
    eq("rtc-pie-off", last_vec, -1);

    cmos_w(0x0b, 0x06);
    time_t t = time(0);
    struct tm tm1, tm2;
    gmtime_r(&t, &tm1);
    u8 yr = cmos_r(0x09);
    t = time(0);
    gmtime_r(&t, &tm2);
    u8 ey1 = (u8)(tm1.tm_year % 100), ey2 = (u8)(tm2.tm_year % 100);
    known("rtc-binary-mode", "Motorola MC146818A Real-Time Clock datasheet, Register B bit 2 (DM = binary mode)",
          yr == ey1 || yr == ey2);

    u64 v = 0;
    pc_io(&c, 0x604, 2, 0, &v);
    eq("pm1-cnt-reset", v, 1);
    v = 0x1234;
    pc_io(&c, 0x602, 2, 1, &v);
    pc_io(&c, 0x602, 2, 0, &v);
    eq("pm1-en-rw", v, 0x1234);
    pc_io(&c, 0x600, 4, 0, &v);
    eq("pm1-sts-en", v & ~1ull, 0x12340000u); // TMR_STS: the timer runs on
    v = 0; pc_io(&c, 0x602, 1, 0, &v); eq("pm1-en-lo-byte", v, 0x34);
    v = 0; pc_io(&c, 0x603, 1, 0, &v); eq("pm1-en-hi-byte", v, 0x12);
    v = 0x56; pc_io(&c, 0x602, 1, 1, &v); // a 1-byte enable write keeps the other byte, bit 8 (power button) included
    v = 0; pc_io(&c, 0x602, 2, 0, &v); eq("pm1-en-byte-write", v, 0x1256);
    v = 1; pc_io(&c, 0x603, 1, 1, &v);
    v = 0; pc_io(&c, 0x602, 2, 0, &v); eq("pm1-en-hi-byte-write", v, 0x0156);
    pc_power_button();
    v = 0; pc_io(&c, 0x601, 1, 0, &v); eq("pm1-sts-hi-byte", v, 0x01); // PWRBTN_STS is bit 8, in the 0x601 byte
    v = 1; pc_io(&c, 0x602, 1, 1, &v); // enabling the power button (en bit 8) must not clear the other enable byte
    v = 0; pc_io(&c, 0x600, 2, 0, &v); check("pm1-sts-kept", (v & 0x100) != 0);
    v = 1; pc_io(&c, 0x601, 1, 1, &v); // write-1-to-clear on the high status byte alone
    v = 0; pc_io(&c, 0x600, 2, 0, &v); check("pm1-sts-hi-clear", !(v & 0x100));
    v = 0;
    pc_io(&c, 0x604, 2, 1, &v);
    pc_io(&c, 0x604, 2, 0, &v);
    v = 7;
    pc_io(&c, 0x602, 2, 1, &v);
    u64 p1 = 0, p2 = 0;
    pc_io(&c, 0x608, 4, 0, &p1);
    for (volatile int k = 0; k < 1000000; k++)
        ;
    pc_io(&c, 0x608, 4, 0, &p2);
    check("pm-timer-24bit", p1 <= 0xffffff && p2 <= 0xffffff);
    u32 d = (u32)(p2 - p1) & 0xffffff;
    check("pm-timer-advances", d > 0 && d < 100000);
    check("pm-timer-q35-path", io_in(0x608, 4) <= 0xffffff);
    v = 0x2000;
    pc_io(&c, 0x604, 4, 1, &v);
    check("pm1-sleep", pc_stopping && pc_code == 0);
    pc_power_on();
    io_out(0x604, 2, 2 << 10);
    check("pm1-type-alone", !pc_stopping && pc_code == -1);
    v = 0x2000 | 2 << 10; // SLP_EN with SLP_TYP 2 (_S4_): the guest hibernated
    io_out(0x604, 2, v);
    check("pm1-hibernate", pc_stopping && !pc_resets && pc_code == 4);
    pc_power_on();
    apic_on();
    ioapic_entry(9, 0x79 | (1 << 15), 0);
    io_out(0x602, 2, 0x100);
    pc_sleep_button();
    run_cpu();
    eq("pm1-sleep-masked", last_vec, -1);
    io_out(0x602, 2, 0x200);
    run_cpu();
    eq("pm1-sleep-sci", last_vec, 0x79);
    v = 0;
    pc_io(&c, 0x600, 2, 0, &v);
    check("pm1-sleep-button-sts", (v & 0x200) != 0);
    v = 0x200; // status bits clear on write-1
    pc_io(&c, 0x600, 2, 1, &v);
    v = 0;
    pc_io(&c, 0x600, 2, 0, &v);
    check("pm1-sleep-button-clear", !(v & 0x200));
    apic_eoi();
    run_cpu();
    eq("pm1-sci-cleared", last_vec, -1);
    check("pm1-button-only", !pc_stopping);
    // The PM timer's top bit changes, up and then down: TMR_STS each time, and its interrupt when TMR_EN is on.
    for (int k = 0; k < 2; k++) {
        pc_power_on();
        apic_on();
        ioapic_entry(9, 0x79 | (1 << 15), 0);
        u64 off = c.pm_offset, half = 56245094; // 24 MHz ticks for 1 << 23 of the timer's, rounded up
        c.pm_offset = 0 - mach_absolute_time() + (k + 1) * half - 24000; // 1 ms before the change
        io_out(0x600, 2, 0xffff);
        io_out(0x602, 2, 1);
        run_cpu();
        eq("pm-carry-early", last_vec, -1);
        eq("pm-carry-early-sts", io_in(0x600, 2) & 1, 0);
        u64 v0 = mach_absolute_time();
        while (mach_absolute_time() - v0 < 26400)
            ;
        now_ns += 1100000;
        run_cpu();
        eq("pm-carry-sci", last_vec, 0x79);
        eq("pm-carry-top", io_in(0x608, 4) >> 23, !k);
        eq("pm-carry-sts", io_in(0x600, 2) & 1, 1);
        io_out(0x600, 2, 1);
        eq("pm-carry-clear", io_in(0x600, 2) & 1, 0);
        apic_eoi();
        run_cpu();
        eq("pm-carry-once", last_vec, -1);
        c.pm_offset = off;
    }
    pc_power_on();
    v = 4;
    pc_io(&c, 0xcf9, 1, 1, &v);
    check("reset-cf9", pc_resets && pc_stopping && pc_code == 0);
    pc_power_on();

    v = 0x80;
    pc_io(&c, 0x3fb, 1, 1, &v);
    v = 1;
    pc_io(&c, 0x3f8, 1, 1, &v);
    v = 0;
    pc_io(&c, 0x3f9, 1, 1, &v);
    v = 3;
    pc_io(&c, 0x3fb, 1, 1, &v);
    v = 0x10;
    pc_io(&c, 0x3fc, 1, 1, &v);
    v = 'A';
    pc_io(&c, 0x3f8, 1, 1, &v);
    pc_io(&c, 0x3fd, 1, 0, &v);
    check("uart-loopback-dr", v & 1);
    pc_io(&c, 0x3f8, 1, 0, &v);
    eq("uart-loopback-data", v, 'A');
    v = 0;
    pc_io(&c, 0x3fc, 1, 1, &v);

    io_out(0x3fb, 1, 0x83);
    io_out(0x3f8, 1, 12);
    io_out(0x3fb, 1, 3);
    io_out(0x3fa, 1, 0x47);
    io_out(0x3f9, 1, 1);
    io_out(0x3fc, 1, 8);
    pc_serial_in((const u8 *)"T", 1);
    run_cpu();
    io_out(0x20, 1, 0x0a);
    now_ns += 4166666;
    run_cpu();
    eq("fifo-9600-early", io_in(0x20, 1) & 16, 0);
    now_ns++;
    run_cpu();
    eq("fifo-9600-irq4", io_in(0x20, 1) & 16, 16);
    eq("fifo-9600-iir", io_in(0x3fa, 1), 0xcc);
    eq("fifo-9600-rbr", io_in(0x3f8, 1), 'T');
    pc_power_on();

    // COM2 at 2F8, IRQ 3: the guest writes a frame, the host's answer comes back on its receiver.
    guest_set_clip_cb(com2_cb);
    com2n = 0, com2clip[0] = 0;
    io_out(0x2fb, 1, 0x83);
    io_out(0x2f8, 1, 1);
    eq("com2-dll", io_in(0x2f8, 1), 1);
    io_out(0x2f9, 1, 0);
    io_out(0x2fb, 1, 0x03);
    io_out(0x2f9, 1, 1);
    io_out(0x2fc, 1, 0x0b);
    const u8 hi[] = {2, 0, 0, 0, 1, 'h', 'i'};
    for (int k = 0; k < (int)sizeof hi; k++)
        io_out(0x2f8, 1, hi[k]);
    check("com2-guest-clip", com2n == 1 && !strcmp(com2clip, "hi"));
    guest_clip_set("yo");
    guest_flush();
    check("com2-rx-ready", io_in(0x2fd, 1) & 1);
    eq("com2-iir-rx", io_in(0x2fa, 1) & 0x0f, 4);
    io_out(0x20, 1, 0x0a);
    check("com2-irq3-pending", io_in(0x20, 1) & 8);
    const u8 yo[] = {2, 0, 0, 0, 1, 'y', 'o'};
    int com2ok = 1;
    for (int k = 0; k < (int)sizeof yo; k++)
        if (io_in(0x2f8, 1) != yo[k])
            com2ok = 0;
    check("com2-host-frame", com2ok);
    check("com2-rx-drained", !(io_in(0x2fd, 1) & 1));
    { // RTS flow control: with DTR on (new guest tools) the host holds COM2 data while RTS is low
        const u8 zz[] = {2, 0, 0, 0, 1, 'z', 'z'};
        int mask = io_in(0x21, 1);
        io_out(0x21, 1, mask & ~8); // IRQ 3 unmasked, so polling can acknowledge it
        for (int k = 0; k < 8; k++) { // acknowledge whatever the PIC still holds (the "yo" frame left IRQ 3 in IRR)
            io_out(0x20, 1, 0x0c);
            int v = io_in(0x20, 1);
            io_out(0x20, 1, 0x20);
            if (!(v & 0x80))
                break;
        }
        io_out(0x20, 1, 0x0a);
        check("com2-irr-clear", !(io_in(0x20, 1) & 8));
        io_out(0x2fc, 1, 0x09); // DTR, OUT2, RTS low
        guest_clip_set("zz");
        guest_flush();
        check("com2-rts-held", !(io_in(0x2fd, 1) & 1));
        check("com2-rts-held-iir", (io_in(0x2fa, 1) & 0x0f) != 4);
        io_out(0x20, 1, 0x0a);
        check("com2-rts-held-no-irq3", !(io_in(0x20, 1) & 8));
        io_out(0x2fc, 1, 0x0b); // RTS up again: the data and its interrupt come back
        check("com2-rts-ready", io_in(0x2fd, 1) & 1);
        eq("com2-rts-iir", io_in(0x2fa, 1) & 0x0f, 4);
        io_out(0x20, 1, 0x0a);
        check("com2-rts-irq3", io_in(0x20, 1) & 8);
        int ok = 1;
        for (int k = 0; k < (int)sizeof zz; k++)
            if (io_in(0x2f8, 1) != zz[k])
                ok = 0;
        check("com2-rts-frame", ok);
        io_out(0x2fc, 1, 0x08); // DTR and RTS both low (old guest tools): nothing is held
        guest_clip_set("zz");
        guest_flush();
        check("com2-old-tools-flow", io_in(0x2fd, 1) & 1);
        for (int k = 0; k < (int)sizeof zz; k++)
            io_in(0x2f8, 1);
        io_out(0x2fc, 1, 0x0b);
        // The guest tools died with a long frame half read: suspend still gets its pause, and the next frame starts clean
        static char big[20000];
        memset(big, 'x', sizeof big - 1);
        guest_reset(); // no hello from here on
        guest_clip_set(big);
        for (int k = 0; k < 2000 && !(io_in(0x2fd, 1) & 1); k++)
            usleep(1000);
        for (int k = 0; k < 100; k++)
            io_in(0x2f8, 1);
        check("com2-dead-tools-pause", guest_pause_tx(1));
        check("com2-dead-tools-empty", !(io_in(0x2fd, 1) & 1));
        guest_pause_tx(0);
        guest_clip_set("zz");
        guest_flush();
        ok = 1;
        for (int k = 0; k < (int)sizeof zz; k++)
            if (io_in(0x2f8, 1) != zz[k])
                ok = 0;
        check("com2-dead-tools-next-frame", ok);
        io_out(0x21, 1, mask);
    }
    {
        const u8 data[] = "abcdefghijklmnopq";
        const int levels[] = {1, 4, 8, 14};
        for (int j = 0; j < 4; j++) {
            int n = levels[j];
            io_out(0x2fa, 1, 7 | j << 6);
            pc_serial2_in(data, n - 1);
            eq("fifo-below", io_in(0x2fa, 1), 0xc1);
            pc_serial2_in(data + n - 1, 1);
            eq("fifo-trigger", io_in(0x2fa, 1), 0xc4);
            eq("fifo-first", io_in(0x2f8, 1), 'a');
            eq("fifo-drop", io_in(0x2fa, 1), 0xc1);
        }
        io_out(0x2fa, 1, 0xc3);
        eq("fifo-reset", io_in(0x2fd, 1), 0x60);
        pc_serial2_in(data, 2);
        now_ns += 300000;
        pc_serial2_in(data + 2, 1);
        now_ns += 347221;
        eq("fifo-early", io_in(0x2fa, 1), 0xc1);
        now_ns += 2;
        eq("fifo-timeout", io_in(0x2fa, 1), 0xcc);
        eq("fifo-timeout-sticky", io_in(0x2fa, 1), 0xcc);
        eq("fifo-rbr", io_in(0x2f8, 1), 'a');
        eq("fifo-rearm", io_in(0x2fa, 1), 0xc1);
        io_out(0x2fc, 1, 9);
        now_ns += 400000;
        eq("fifo-held", io_in(0x2fa, 1), 0xc1);
        eq("fifo-held-lsr", io_in(0x2fd, 1), 0x60);
        eq("fifo-held-rbr", io_in(0x2f8, 1), 0);
        io_out(0x2fc, 1, 11);
        eq("fifo-release", io_in(0x2fa, 1), 0xcc);
        eq("fifo-preserved", io_in(0x2f8, 1), 'b');
        io_out(0x2fa, 1, 0xc3);
        io_out(0x2fc, 1, 0x19);
        for (int k = 0; k < 17; k++)
            io_out(0x2f8, 1, data[k]);
        eq("fifo-loop-trigger", io_in(0x2fa, 1), 0xc4);
        for (int k = 0; k < 16; k++)
            eq("fifo-loop", io_in(0x2f8, 1), data[k]);
        eq("fifo-loop-limit", io_in(0x2fd, 1), 0);
        io_out(0x2fc, 1, 11);
        io_out(0x2f9, 1, 3);
        eq("fifo-empty-tx", io_in(0x2fa, 1), 0xc2);
        io_out(0x2f8, 1, 99);
        io_out(0x2fa, 1, 0xc5);
        eq("fifo-tx-reset", io_in(0x2fa, 1), 0xc2);
        const u8 frame[] = {11, 0, 0, 0, 1, 'a','b','c','d','e','f','g','h','i','j','k'};
        for (int k = 0; k < 16; k++) {
            io_out(0x2f8, 1, frame[k]);
            eq("fifo-thre", io_in(0x2fa, 1), k == 15 ? 0xc2 : 0xc1);
        }
        check("fifo-tx-frame", com2n == 2 && !strcmp(com2clip, "abcdefghijk"));
        for (int k = 0; k < sizeof hi; k++)
            io_out(0x2f8, 1, hi[k]);
        now_ns += 100000;
        run_cpu();
        check("fifo-tx-tail", com2n == 3 && !strcmp(com2clip, "hi"));
        eq("fifo-tail-thre", io_in(0x2fa, 1), 0xc2);
        for (int k = 0; k < sizeof hi; k++)
            io_out(0x2f8, 1, hi[k]);
        now_ns += 86805;
        eq("fifo-lsr-busy", io_in(0x2fd, 1), 0);
        now_ns++;
        eq("fifo-lsr-empty", io_in(0x2fd, 1), 0x60);
        eq("fifo-polled-frame", com2n, 4);
        eq("fifo-polled-thre", io_in(0x2fa, 1), 0xc2);

        char path[] = "build/dev_fifo_XXXXXX";
        int fd = mkstemp(path);
        check("fifo-temp", fd >= 0);
        if (fd >= 0) {
            close(fd);
            Snap *s = snap_create(path);
            check("fifo-create", s != NULL);
            if (s) {
                pc_serial2_in(data, 1);
                for (int k = 0; k < sizeof hi; k++)
                    io_out(0x2f8, 1, hi[k]);
                snap_clock = host_ns();
                pc_save(s);
                guest_save(s);
                check("fifo-close", !snap_close(s));
                io_out(0x2fa, 1, 0xc7);
                s = snap_open(path);
                check("fifo-open", s != NULL);
                if (s) {
                    snap_clock = host_ns();
                    now_ns += 1000000000; // RAM transfer before device restore
                    pc_load(s);
                    eq("fifo-load-no-output", com2n, 4);
                    guest_load(s);
                    snap_close(s);
                    eq("fifo-load-busy", io_in(0x2fd, 1), 1);
                    eq("fifo-load-quiet", io_in(0x2fa, 1), 0xc1);
                    now_ns += 86806;
                    run_cpu();
                    check("fifo-load-frame", com2n == 5 && !strcmp(com2clip, "hi"));
                    eq("fifo-load-thre", io_in(0x2fa, 1), 0xc2);
                    now_ns += 347222 - 86806;
                    eq("fifo-load-early", io_in(0x2fa, 1), 0xc1);
                    now_ns++;
                    eq("fifo-load-timeout", io_in(0x2fa, 1), 0xcc);
                    eq("fifo-load-data", io_in(0x2f8, 1), 'a');
                }
            }
            unlink(path);
        }
        io_out(0x2fa, 1, 0);
        pc_serial2_in(data, 1);
        eq("fifo-off", io_in(0x2fa, 1), 4);
        eq("fifo-off-data", io_in(0x2f8, 1), 'a');
        io_out(0x2f9, 1, 1);
    }
    {
        static u8 tbl[32768];
        fw_sel(0x21); // etc/acpi/tables
        for (int k = 0; k < (int)sizeof tbl; k++)
            tbl[k] = fw_data();
        int at = -1;
        for (int k = 0; k + 4 < (int)sizeof tbl; k++)
            if (!memcmp(tbl + k, "COM2", 4))
                at = k;
        check("com2-acpi-name", at >= 0);
        const u8 io86[] = {0x47, 1, 0xf8, 0x02, 0xf8, 0x02, 1, 8};
        int iook = 0, uidok = 0;
        if (at >= 0)
            for (int k = at; k + 8 < at + 160 && k + 8 < (int)sizeof tbl; k++) {
                if (!memcmp(tbl + k, io86, 8))
                    iook = 1;
                if (!memcmp(tbl + k, "_UID", 4) && tbl[k + 4] == 0x0a && tbl[k + 5] == 2)
                    uidok = 1;
            }
        check("com2-acpi-io-irq", iook);
        check("com2-acpi-uid2", uidok);
    }
    guest_set_clip_cb(0);
    cmos_w(0x0b, 0x02);
}

/* ---- suspend: pc_save/pc_load round trip (10 s of fake time pass while the file is on disk) ---- */
static void test_pc_snap(int restarted) { // restarted: the Mac's clock began again meanwhile
    static char path[64] = "build/dev_snap_XXXXXX";
    int fd = mkstemp(path);
    check("snap-temp", fd >= 0);
    if (fd < 0)
        return;
    close(fd);
    now_ns = 200000000000000ull; // up for more than two days
    pc_power_on();
    c.sfl = IF;
    apic_on();
    c.tscadj = 0;
    ioapic_entry(2, 0x70, 0);
    ioapic_entry(8, 0x78, 0);
    ioapic_entry(4, 0x74 | (1u << 15), 0);
    ioapic_w(0, 0x05000000u);
    ioapic_sel(0x12); // the IOAPIC selector latch, saved below
    io_out(0x20, 1, 0x11), io_out(0x21, 1, 0x20), io_out(0x21, 1, 0x04), io_out(0x21, 1, 0x01), io_out(0x21, 1, 0xfd);
    io_out(0xa0, 1, 0x11), io_out(0xa1, 1, 0x28), io_out(0xa1, 1, 0x02), io_out(0xa1, 1, 0x01), io_out(0xa1, 1, 0xff);
    io_out(0x4d0, 1, 0x02); // master ELCR: IRQ1 level
    pit_write(0, 0x34, 1000); // channel 0, mode 2
    io_out(0x61, 1, 0x03);
    pit_write(2, 0xb6, 2000); // channel 2, mode 3
    u64 v = 0x76; // channel 1, mode 3, lo/hi: only the low byte goes in before the save
    pc_io(&c, 0x43, 1, 1, &v), v = 0x34, pc_io(&c, 0x41, 1, 1, &v);
    now_ns += pit_ns(250);
    apic_w(0x3e0, 0), apic_w(0x80, 0xf3), apic_w(0xd0, 0x01000000);
    c.cr8 = 1; // MOV CR8 changes the priority class without writing APIC MMIO
    apic_w(0x320, 1u << 17 | 0x40); // periodic, vector 40h
    apic_w(0x380, 5000); // divide by 2: 10000 ns a period
    cmos_w(0x0a, 0x26), cmos_w(0x0b, 0x42); // RTC periodic at rate 6
    now_ns += 4000;
    cmos_w(0x40, 0x5a), cmos_w(1, 0x55), cmos_w(3, 0x44), cmos_w(5, 0x33);
    io_out(0x3fb, 1, 0x83), io_out(0x3f8, 1, 3), io_out(0x3f9, 1, 2), io_out(0x3fb, 1, 0x03);
    io_out(0x3f9, 1, 3), io_out(0x3fc, 1, 0x1f), io_out(0x3ff, 1, 0x5a); // COM1: loopback, divisor 3/2
    io_out(0x3f8, 1, 'A'), io_out(0x3f8, 1, 'B'), io_out(0x3f8, 1, 'C');
    eq("snap-pre-rbr", io_in(0x3f8, 1), 'A');
    io_out(0x2fb, 1, 0x83), io_out(0x2f8, 1, 7), io_out(0x2f9, 1, 0), io_out(0x2fb, 1, 0x03), io_out(0x2f9, 1, 1), io_out(0x2fc, 1, 0x08);
    check("snap-com2-feed", pc_serial2_in((const u8 *)"Z", 1) == 1);
    io_out(0x602, 2, 0x200), io_out(0x604, 2, 0x04); // PM1 enable (sleep SCI), control reads back 5
    pc_sleep_button();
    u64 ref_before = 0, hv_count = 0;
    if (pc_hyperv) {
        hv_wr(0, 0x1000);
        hv_wr(0xb0, 0x1000 | 0x51 << 4 | 8);
        hv_wr(0xb1, hv_rd(0x20) + 50);
        ref_before = hv_rd(0x20), hv_count = hv_rd(0xb1);
    }
    io_out(0x70, 1, 0x40); // the CMOS index latch
    u64 cmd = 0;
    pc_io(&c, 0x43, 1, 1, &cmd);
    u64 lo = 0, hi = 0;
    pc_io(&c, 0x40, 1, 0, &lo), pc_io(&c, 0x40, 1, 0, &hi);
    u32 pit_before = (u32)lo | (u32)hi << 8;
    u64 ccr_before = apic_r(0x390);
    eq("snap-ccr-pre", ccr_before, 3000);
    u64 p61_before = io_in(0x61, 1), pm_before = 0;
    pc_io(&c, 0x608, 4, 0, &pm_before);
    Snap *s = snap_create(path);
    check("snap-create", s != NULL);
    if (!s) {
        unlink(path);
        return;
    }
    snap_clock = host_ns();
    pc_save(s);
    check("snap-close", !snap_close(s));
    if (restarted) // the machine had run for longer than the Mac has now
        now_ns = 30000000000ull;
    else
        now_ns += 10000000000ull; // 10 s on disk
    // no timer may notice
    pc_power_on();
    cmos_w(0x40, 0x11);
    io_out(0x70, 1, 0x22);
    s = snap_open(path);
    check("snap-open", s != NULL);
    if (!s) {
        unlink(path);
        return;
    }
    snap_clock = host_ns();
    c.cr8 = 1; // suspend.c restores ARCH before loading devices
    pc_load(s);
    snap_close(s);
    unlink(path);

    eq("snap-io-sel", mr32(IOAPIC), 0x12);
    eq("snap-io-id", ioapic_r(0), 0x05000000u);
    eq("snap-io-pin2", ioapic_r(0x10 + 2 * 2) & 0xff, 0x70);
    eq("snap-pic-imr", io_in(0x21, 1), 0xfd);
    eq("snap-pic-imr2", io_in(0xa1, 1), 0xff);
    eq("snap-elcr", io_in(0x4d0, 1), 0x02);
    eq("snap-pit-status", pit_read_status(0) & 0x7e, 0x34);
    pc_io(&c, 0x43, 1, 1, &cmd);
    pc_io(&c, 0x40, 1, 0, &lo), pc_io(&c, 0x40, 1, 0, &hi);
    eq("snap-pit-count", (u64)lo | (u64)hi << 8, pit_before);
    v = 0x12; // completes channel 1's half-written count: 0x34 was saved, 0x12 completes it
    pc_io(&c, 0x41, 1, 1, &v);
    pc_io(&c, 0x41, 1, 0, &lo), pc_io(&c, 0x41, 1, 0, &hi);
    eq("snap-pit-ch1", lo | hi << 8, 0x1234);
    eq("snap-port61", io_in(0x61, 1), p61_before);
    eq("snap-apic-ccr", apic_r(0x390), ccr_before);
    eq("snap-apic-tmict", apic_r(0x380), 5000);
    eq("snap-cr8", c.cr8, 1);
    eq("snap-apic-tpr", apic_r(0x80), 0x13);
    eq("snap-apic-ldr", apic_r(0xd0), 0x01000000);
    eq("snap-apic-lvt", apic_r(0x320), 1u << 17 | 0x40);
    eq("snap-cmos-ix", io_in(0x71, 1), 0x5a);
    eq("snap-cmos40", cmos_r(0x40), 0x5a);
    eq("snap-cmos-alarm-s", cmos_r(1), 0x55);
    eq("snap-cmos-alarm-m", cmos_r(3), 0x44);
    eq("snap-cmos-alarm-h", cmos_r(5), 0x33);
    eq("snap-cmos-a", cmos_r(0x0a) & 0x7f, 0x26);
    eq("snap-cmos-b", cmos_r(0x0b), 0x42);
    io_out(0x3fb, 1, 0x83);
    eq("snap-com1-dll", io_in(0x3f8, 1), 3);
    eq("snap-com1-dlm", io_in(0x3f9, 1), 2);
    io_out(0x3fb, 1, 0x03);
    eq("snap-com1-ier", io_in(0x3f9, 1), 3);
    eq("snap-com1-mcr", io_in(0x3fc, 1), 0x1f);
    eq("snap-com1-scr", io_in(0x3ff, 1), 0x5a);
    check("snap-com1-rx", io_in(0x3fd, 1) & 1);
    eq("snap-com1-iir", io_in(0x3fa, 1) & 0x0f, 4);
    eq("snap-com1-b", io_in(0x3f8, 1), 'B');
    eq("snap-com1-c", io_in(0x3f8, 1), 'C');
    eq("snap-com1-iir-thre", io_in(0x3fa, 1) & 0x0f, 2);
    check("snap-com1-drained", !(io_in(0x3fd, 1) & 1));
    io_out(0x2fb, 1, 0x83);
    eq("snap-com2-dll", io_in(0x2f8, 1), 7);
    io_out(0x2fb, 1, 0x03);
    eq("snap-com2-rbr", io_in(0x2f8, 1), 'Z');
    v = 0;
    pc_io(&c, 0x600, 2, 0, &v);
    eq("snap-pm-sts", v & 0x300, 0x200);
    pc_io(&c, 0x602, 2, 0, &v);
    eq("snap-pm-en", v, 0x200);
    pc_io(&c, 0x604, 2, 0, &v);
    eq("snap-pm-cnt", v, 5);
    u64 pm_after = 0;
    pc_io(&c, 0x608, 4, 0, &pm_after);
    check("snap-pm-timer", ((pm_after - pm_before) & 0xffffff) < 2000000);
    if (pc_hyperv) {
        eq("snap-hv-ref", hv_rd(0x20), ref_before);
        eq("snap-hv-count", hv_rd(0xb1), hv_count);
        eq("snap-hv-os", hv_rd(0), 0x1000);
    }

    run_cpu(); // the UART level interrupt pending in the APIC at the save comes back, nothing fired across the gap
    eq("snap-pend-uart", last_vec, 0x74);
    apic_eoi();
    run_cpu();
    eq("snap-no-spurious", last_vec, -1);
    u64 rtc_per = (1000000000ull << 5) / 32768, pit_rem = pit_ns(1000) - pit_ns(250) - 4000, adv = 0;
    if (pc_hyperv) {
        now_ns += 5001, adv = 5001;
        run_cpu();
        eq("snap-hv-fire", last_vec, 0x51);
        apic_eoi();
        eq("snap-hv-done", hv_rd(0xb0) & 1, 0);
        now_ns += 1000, adv += 1000;
    } else
        now_ns += 6001, adv = 6001;
    run_cpu();
    eq("snap-apic-fire", last_vec, 0x40);
    apic_eoi();
    apic_w(0x320, 1u << 17 | 1u << 16 | 0x40); // mask the APIC timer for the steps below
    now_ns += pit_rem + 1 - adv, adv = pit_rem + 1;
    run_cpu();
    eq("snap-pit-fire", last_vec, 0x70);
    apic_eoi();
    now_ns += rtc_per - 4000 + 1 - adv;
    run_cpu();
    eq("snap-rtc-fire", last_vec, 0x78);
    apic_eoi();
    eq("snap-rtc-regc", cmos_r(0x0c) & 0xc0, 0xc0);
    eq("snap-rtc-regc-clear", cmos_r(0x0c), 0);
    c.apicbase &= ~(1ull << 11);
    irq_line(1, 1);
    run_cpu();
    eq("snap-pic-fire", last_vec, 0x21);
    irq_line(1, 0);
    io_out(0x20, 1, 0x20);
    run_cpu();
    eq("snap-pic-quiet", last_vec, -1);
    pc_power_on();
}

// The interval timer was set two days before the save, on a Mac that has run for half a minute at the load.
static void test_pc_snap_old(void) {
    char path[] = "build/dev_snap_XXXXXX";
    int fd = mkstemp(path);
    check("snap-old-temp", fd >= 0);
    if (fd < 0)
        return;
    close(fd);
    now_ns = 1000000000ull;
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(2, 0x70, 0);
    pit_write(0, 0x34, 10000); // mode 2, some 8.4 ms
    pit_write(1, 0x70, 5000);  // mode 0: over long ago
    now_ns += 172800000000000ull;
    run_cpu(), apic_eoi();
    u64 cmd = 0, lo = 0, hi = 0;
    pc_io(&c, 0x43, 1, 1, &cmd), pc_io(&c, 0x40, 1, 0, &lo), pc_io(&c, 0x40, 1, 0, &hi);
    now_ns += pit_ns(lo | hi << 8) + 2000; // just after an interrupt
    run_cpu(), apic_eoi();
    now_ns += 1000000;
    pc_io(&c, 0x43, 1, 1, &cmd), pc_io(&c, 0x40, 1, 0, &lo), pc_io(&c, 0x40, 1, 0, &hi);
    s64 before = lo | hi << 8;
    eq("snap-old-out1", pit_read_status(1) >> 7, 1);
    Snap *s = snap_create(path);
    check("snap-old-create", s != NULL);
    if (!s)
        return;
    snap_clock = host_ns();
    pc_save(s);
    check("snap-old-close", !snap_close(s));
    now_ns = 30000000000ull;
    pc_power_on();
    s = snap_open(path);
    check("snap-old-open", s != NULL);
    if (!s)
        return;
    snap_clock = host_ns();
    pc_load(s);
    snap_close(s);
    unlink(path);
    pc_io(&c, 0x43, 1, 1, &cmd), pc_io(&c, 0x40, 1, 0, &lo), pc_io(&c, 0x40, 1, 0, &hi);
    s64 after = lo | hi << 8;
    check("snap-old-count", after - before <= 2 && before - after <= 2);
    eq("snap-old-out1-after", pit_read_status(1) >> 7, 1);
    run_cpu();
    eq("snap-old-quiet", last_vec, -1);
    now_ns += pit_ns((u64)before) - 5000;
    run_cpu();
    eq("snap-old-not-yet", last_vec, -1);
    now_ns += 10000;
    run_cpu();
    eq("snap-old-fire", last_vec, 0x70);
    apic_eoi();
    now_ns += pit_ns(10000) - 10000;
    run_cpu();
    eq("snap-old-period", last_vec, -1);
    now_ns += 10000;
    run_cpu();
    eq("snap-old-again", last_vec, 0x70);
    apic_eoi();
    pc_power_on();
}

/* ---- suspend: hostile pc.* records, clamped to what the register write paths can produce ----
 * The record layouts mirror pc.c's snap structs; hostile_end checks each size against the
 * file, so a drift in pc.c fails here loudly instead of silently loading nothing. */
struct HPic { u8 irr, isr, imr, base, icw, init, rdisr, elcr, lines, aeoi, smm; };
struct HPicSnap { struct HPic pic[2]; };
struct HPicExtra { u8 low, ar, poll; };
struct HPicExtraSnap { struct HPicExtra pic[2]; };
struct HIoSnap { u32 sel, level; u64 rt[24]; };
struct HIoIdSnap { u32 id; };
struct HApSnap { struct Ap ap[MAXCPU]; u64 now; };
struct HPit { u32 count, reload; u8 mode, rw, bcd, latched, wbyte, rbyte, lsb, gate, stat, statl; u16 latch; u64 t0, next; int armed; };
struct HPitSnap { struct HPit pit[3]; u8 port61; u64 now, tick61; };
struct HHpetTimer { u64 config, cmp, next, period, fsb; int armed, line, lroute; };
struct HHpetState { u32 config, status; u64 base, t0, due; int on; };
struct HHpetSnap { struct HHpetTimer t[3]; struct HHpetState h; u64 now; };
struct HRtcSnap { u8 cmos[128], ix, c; u64 now, t0, next; };
struct HPmSnap { u16 sts, en, cnt; u32 timer; };
struct HUaSnap { u8 ier, lcr, mcr, scr, dll, dlm, fcr, thri; u8 in[4096]; u32 r, w; int line; };
struct HUartsSnap { struct HUaSnap ua[2]; };
struct HHvSnap { u64 boot, os, call, tsc, now; u32 seq; struct Synic synic[MAXCPU]; };
static char hostile_path[64];
static Snap *hostile_begin(void) {
    strcpy(hostile_path, "build/dev_snap_XXXXXX");
    int fd = mkstemp(hostile_path);
    check("hostile-temp", fd >= 0);
    if (fd < 0)
        return 0;
    close(fd);
    Snap *s = snap_create(hostile_path);
    check("hostile-create", s != 0);
    return s;
}
static void hostile_end(Snap *s) {
    check("hostile-close", !snap_close(s));
    s = snap_open(hostile_path);
    check("hostile-open", s != 0);
    if (!s)
        return;
    static const struct { const char *tag; size_t n; } sizes[] = {
        {"pc.pic", sizeof(struct HPicSnap)}, {"pc.pic2", sizeof(struct HPicExtraSnap)},
        {"pc.ioapic", sizeof(struct HIoSnap)}, {"pc.ioapic.id", sizeof(struct HIoIdSnap)}, {"pc.apic", sizeof(struct HApSnap)},
        {"pc.pit", sizeof(struct HPitSnap)}, {"pc.hpet", sizeof(struct HHpetSnap)}, {"pc.rtc", sizeof(struct HRtcSnap)}, {"pc.pm", sizeof(struct HPmSnap)},
        {"pc.uart", sizeof(struct HUartsSnap)}, {"pc.hv", sizeof(struct HHvSnap)}};
    for (unsigned k = 0; k < sizeof sizes / sizeof *sizes; k++)
        if (snap_size(s, sizes[k].tag))
            eq(sizes[k].tag, snap_size(s, sizes[k].tag), sizes[k].n);
    snap_clock = host_ns();
    pc_load(s);
    snap_close(s);
    unlink(hostile_path);
}
static void test_pc_snap_hostile(void) {
    Snap *s;
    u64 v = 0;
    // RTC: the CMOS index latch indexes cmos[128] on every port 71h access.
    now_ns = 60000000000ull;
    pc_power_on();
    c.sfl = IF;
    apic_on();
    ioapic_entry(8, 0x78, 0);
    struct HRtcSnap rtc_s;
    memset(&rtc_s, 0, sizeof rtc_s);
    rtc_s.cmos[0xa] = 0x26, rtc_s.cmos[0xb] = 0x02, rtc_s.cmos[0x40] = 0xa5;
    rtc_s.ix = 0xc0, rtc_s.c = 0xff, rtc_s.now = now_ns, rtc_s.t0 = now_ns, rtc_s.next = now_ns + 1000;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.rtc", rtc_s), hostile_end(s);
    eq("hostile-cmos-ix-read", io_in(0x71, 1), 0xa5); // 0xc0 & 127 = 0x40
    io_out(0x71, 1, 0x3c);
    eq("hostile-cmos-ix-write", cmos_r(0x40), 0x3c);
    eq("hostile-rtc-c-mask", cmos_r(0x0c), 0xc0); // reading Reg C clears rtc_c too
    now_ns += 2000;
    run_cpu();
    eq("hostile-rtc-next-gated", last_vec, -1); // PIE is off in the loaded Reg B, so the saved deadline must not fire

    // I/O APIC: the selector latch is 8 bits wide on the write path, and redirection entries have reserved bits.
    now_ns = 61000000000ull;
    pc_power_on();
    struct HIoSnap io_s;
    memset(&io_s, 0, sizeof io_s);
    io_s.sel = 0x1ff, io_s.rt[3] = ~0ull;
    struct HIoIdSnap io_id;
    memset(&io_id, 0, sizeof io_id);
    io_id.id = 0xffffffffu;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.ioapic", io_s), SNAP_PUT(s, "pc.ioapic.id", io_id), hostile_end(s);
    eq("hostile-io-sel", mr32(IOAPIC), 0xff);
    eq("hostile-io-id", ioapic_r(0), 0x0f000000);
    eq("hostile-io-rt-lo", ioapic_r(0x16), 0x1ffff);
    eq("hostile-io-rt-hi", ioapic_r(0x17), 0xff000000);

    // h7/h8 files have the 200-byte pc.ioapic with no ID register: its ID must default to 0.
    pc_power_on();
    struct HIoSnap io_old;
    memset(&io_old, 0, sizeof io_old);
    io_old.sel = 0x33, io_old.rt[2] = 0x70;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.ioapic", io_old), hostile_end(s);
    eq("old-ioapic-sel", mr32(IOAPIC), 0x33);
    eq("old-ioapic-id-default", ioapic_r(0), 0);
    eq("old-ioapic-entry", ioapic_r(0x10 + 2 * 2) & 0xff, 0x70);

    // APIC: register fields are masked on their write paths; vectors below 16 cannot be pending.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    struct HApSnap ap_s;
    memset(&ap_s, 0, sizeof ap_s);
    struct Ap *a = &ap_s.ap[0];
    a->id = 0x1aa, a->tpr = 0x1f3, a->ldr = 0x01ffffff, a->svr = 0xffffffff, a->tdcr = 0xff;
    a->dfr = 0xffffffff, a->icr = 0xffffffff, a->icr2 = 0x55000000;
    for (int k = 0; k < 6; k++)
        a->lvt[k] = 0xffffffff;
    a->lvt[0] = (1u << 17) | 0x40; // periodic timer, vector 40h
    a->tmict = 0, a->due = now_ns - 1000, a->start = now_ns - 1000; // a zero count would divide by zero
    a->isr[0] = a->tmr[0] = a->irr[0] = 0xffffffff;
    a->sipi = 0x12345, a->init = 7, a->nmi = 3, a->parked = 9;
    ap_s.now = now_ns;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.apic", ap_s), hostile_end(s);
    eq("hostile-apic-id", apic_r(0x20) >> 24, 0xaa);
    eq("hostile-apic-tpr", apic_r(0x80), 3); // cr8 is 0 after power-on; only tpr's low nibble reads back here
    eq("hostile-apic-svr", apic_r(0xf0), 0x1ff);
    eq("hostile-apic-ldr", apic_r(0xd0), 0x01000000);
    eq("hostile-apic-tdcr", apic_r(0x3e0), 11);
    eq("hostile-apic-icr", apic_r(0x300), 0xffffefff);
    eq("hostile-apic-lvt0", apic_r(0x320), (1u << 17) | 0x40);
    eq("hostile-apic-lvt1", apic_r(0x330), 0x7ffff);
    eq("hostile-apic-irr-low", apic_r(0x200), 0xffff0000);
    eq("hostile-apic-isr-low", apic_r(0x100), 0xffff0000);
    eq("hostile-apic-tmr-low", apic_r(0x180), 0xffff0000);
    eq("hostile-apic-ccr-zero", apic_r(0x390), 0);
    run_cpu();
    eq("hostile-apic-nmi", last_vec, 2); // the loaded NMI still fires exactly once
    run_cpu();
    eq("hostile-apic-timer-zero", last_vec, -1);

    // The same APIC/SynIC state also arrives through pc_vp_set (the cpu.N records): clamp it there too.
    now_ns = 62000000000ull;
    pc_power_on();
    c.sfl = IF;
    apic_on();
    VpState vp;
    memset(&vp, 0, sizeof vp);
    struct Partition part;
    memset(&part, 0, sizeof part);
    part.call = 0xdead0001, part.tsc = 0x180001; // only the reference page names guest RAM
    vp.ap.id = 0x1bb, vp.ap.svr = 0xffffffff, vp.ap.tdcr = 0xff;
    vp.ap.lvt[0] = (1u << 17) | 0x40, vp.ap.tmict = 0, vp.ap.due = now_ns - 1000;
    vp.synic.control = 1;
    vp.synic.simp = 0xdead001, vp.synic.siefp = 0x181001;
    vp.synic.sint[0] = 0x05; // unmasked vector 5: the MSR write path refuses this
    vp.synic.timer[0].config = 1 | 2, vp.synic.timer[0].due = 1; // periodic, count 0
    vp.synic.timer[1].config = 1 | (3 << 16), vp.synic.timer[1].count = 50, vp.synic.timer[1].due = now_ns / 100 + 1000000;
    pc_vp_set(0, &vp, &part);
    eq("hostile-vp-id", apic_r(0x20) >> 24, 0xbb);
    eq("hostile-vp-ccr", apic_r(0x390), 0);
    eq("hostile-vp-call", hv_rd(1) & 1, 0);
    eq("hostile-vp-tsc-page", hv_rd(0x21), 0x180001);
    eq("hostile-vp-simp", hv_rd(0x83) & 1, 0);
    eq("hostile-vp-siefp", hv_rd(0x82), 0x181001);
    eq("hostile-vp-sint0", hv_rd(0x90), 0x10005);
    eq("hostile-vp-timer0-off", hv_rd(0xb0) & 1, 0);
    eq("hostile-vp-timer1-on", hv_rd(0xb2) & 1, 1);
    run_cpu();
    eq("hostile-vp-timer-zero", last_vec, -1);

    // ...but a TSC-deadline timer (LVT mode 2) legitimately has tmict 0 with a live deadline: keep it.
    memset(&vp, 0, sizeof vp);
    vp.ap.svr = 0x1ff;
    vp.ap.lvt[0] = (2u << 17) | 0x40, vp.ap.due = now_ns + 1000;
    pc_vp_set(0, &vp, &part);
    run_cpu();
    eq("hostile-vp-tscddl-early", last_vec, -1);
    now_ns += 2000;
    run_cpu();
    eq("hostile-vp-tscddl-fires", last_vec, 0x40);
    apic_eoi();

    // 8259s: the vector base is masked to a multiple of 8 on the ICW2 write, so base+7 is a byte vector.
    pc_power_on();
    c.sfl = IF;
    apic_on();
    c.apicbase &= ~(1ull << 11); // the 8259s deliver directly
    // h7/h8 files have the 22-byte pc.pic with no rotation/poll fields: defaults are low=7, ar=0, poll=0.
    struct HPicSnap pic_old;
    memset(&pic_old, 0, sizeof pic_old);
    pic_old.pic[0].irr = 3, pic_old.pic[0].imr = 0, pic_old.pic[0].base = 0x20, pic_old.pic[0].aeoi = 1;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.pic", pic_old), hostile_end(s);
    u64 pv = 0;
    pc_io(&c, 0x20, 1, 0, &pv);
    eq("old-pic-poll-default", pv, 3); // poll off: OCW3 read returns IRR
    eq("old-pic-low-default", pc_pic_test_ack(), 0x20); // low=7: IRQ0 before IRQ1
    pc_pic_test_set_irr(0, 3);
    eq("old-pic-ar-default", pc_pic_test_ack(), 0x20); // ar=0: no auto rotation
    struct HPicExtraSnap pic_x;
    memset(&pic_x, 0, sizeof pic_x);
    pic_old.pic[0].irr = 2; // IRQ1 only
    pic_x.pic[0].low = 0, pic_x.pic[0].poll = 1;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.pic", pic_old), SNAP_PUT(s, "pc.pic2", pic_x), hostile_end(s);
    pv = 0;
    pc_io(&c, 0x20, 1, 0, &pv);
    eq("pic2-poll", pv, 0x81); // low=0, poll on: IRQ1 reported

    struct HPicSnap pic_s;
    memset(&pic_s, 0, sizeof pic_s);
    pic_s.pic[0].base = 0xff, pic_s.pic[0].init = 99, pic_s.pic[0].rdisr = 7, pic_s.pic[0].aeoi = 5;
    pic_s.pic[1].base = 0x2f, pic_s.pic[1].init = 2;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.pic", pic_s), hostile_end(s);
    irq_line(1, 1);
    run_cpu();
    eq("hostile-pic-base", last_vec, 0xf9); // 0xf8 + IRQ1, not 0xff + 1
    irq_line(1, 0);
    io_out(0x20, 1, 0x20);
    run_cpu();
    eq("hostile-pic-quiet", last_vec, -1);
    irq_line(9, 1);
    run_cpu();
    eq("hostile-pic-slave-base", last_vec, 0x29); // 0x28 + IRQ9
    irq_line(9, 0);
    io_out(0xa0, 1, 0x20), io_out(0x20, 1, 0x20);
    run_cpu();
    eq("hostile-pic-slave-quiet", last_vec, -1);
    pc_power_on();

    // PIT: mode and rw are 3- and 2-bit fields, the counters 16 bits, and rbyte toggles between 0 and 1.
    now_ns = 63000000000ull;
    pc_power_on();
    struct HPitSnap pit_s;
    memset(&pit_s, 0, sizeof pit_s);
    struct HPit *p = &pit_s.pit[0];
    p->mode = 0xff, p->rw = 0xff, p->bcd = 3, p->latched = 2, p->wbyte = 5, p->rbyte = 2;
    p->reload = 0x12345678, p->count = 0xffffffff, p->latch = 0xabcd, p->t0 = now_ns, p->armed = 7;
    pit_s.pit[2].mode = 6, pit_s.pit[2].rw = 1, pit_s.pit[2].reload = 2000, pit_s.pit[2].t0 = now_ns;
    pit_s.port61 = 0xff, pit_s.now = now_ns;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.pit", pit_s), hostile_end(s);
    eq("hostile-pit-status", pit_read_status(0) & 0x7f, (3 << 4) | (3 << 1) | 1);
    u64 lo = 0, hi = 0;
    pc_io(&c, 0x40, 1, 0, &lo);
    pc_io(&c, 0x40, 1, 0, &hi);
    eq("hostile-pit-count-lo", lo, 0xcd);
    eq("hostile-pit-count-hi", hi, 0xab);
    eq("hostile-port61", io_in(0x61, 1) & 3, 3);

    // UARTs: a FIFO cannot claim more buffered bytes than its ring holds; exactly 4096 is a full ring.
    pc_power_on();
    struct HUartsSnap ua_s;
    memset(&ua_s, 0, sizeof ua_s);
    struct HUaSnap *u0 = &ua_s.ua[0];
    u0->ier = 0xff, u0->mcr = 0xff, u0->thri = 0xff, u0->line = 999, u0->r = 0, u0->w = 8192;
    struct HUaSnap *u1 = &ua_s.ua[1];
    u1->ier = 1, u1->mcr = 8, u1->r = 0, u1->w = 4096;
    memset(u1->in, 'm', sizeof u1->in);
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.uart", ua_s), hostile_end(s);
    eq("hostile-uart-ier", io_in(0x3f9, 1), 15);
    eq("hostile-uart-mcr", io_in(0x3fc, 1), 31);
    eq("hostile-uart-rx-empty", io_in(0x3fd, 1) & 1, 0);
    pc_serial_in((const u8 *)"Q", 1); // would spin forever against the claimed 8192 buffered bytes
    eq("hostile-uart-rx-after", io_in(0x3fd, 1) & 1, 1);
    eq("hostile-uart-feed", io_in(0x3f8, 1), 'Q');
    eq("hostile-uart-full-rx", io_in(0x2fd, 1) & 1, 1);
    int full = 1;
    for (int k = 0; k < 4096; k++)
        if (io_in(0x2f8, 1) != 'm')
            full = 0;
    check("hostile-uart-full-frame", full);
    eq("hostile-uart-drained", io_in(0x2fd, 1) & 1, 0);

    // PM: the control register's sleep bits are not latched state, and status has only the timer's bit and the two button bits here.
    pc_power_on();
    struct HPmSnap pm_s;
    memset(&pm_s, 0, sizeof pm_s);
    pm_s.sts = 0xffff, pm_s.en = 0x1234, pm_s.cnt = 0x2000;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.pm", pm_s), hostile_end(s);
    pc_io(&c, 0x600, 2, 0, &v);
    eq("hostile-pm-sts", v, 0x301);
    pc_io(&c, 0x604, 2, 0, &v);
    eq("hostile-pm-cnt", v, 1);

    // HPET: hostile routes/fields are clamped to what the register writes allow, and cannot latch a line.
    now_ns = 63000000000ull;
    setenv("HPET", "1", 1);
    pc_power_on();
    c.sfl = IF;
    apic_on();
    struct HHpetSnap hpet_s;
    memset(&hpet_s, 0, sizeof hpet_s);
    hpet_s.h.config = 0xffffffff, hpet_s.h.status = 0xffffffff, hpet_s.h.on = 0x100, hpet_s.now = now_ns;
    for (int k = 0; k < 3; k++) {
        hpet_s.t[k].config = ~0ull, hpet_s.t[k].line = 1, hpet_s.t[k].lroute = 24 + k, hpet_s.t[k].armed = 1;
        hpet_s.t[k].fsb = ~0ull, hpet_s.t[k].period = ~0ull;
    }
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.hpet", hpet_s), hostile_end(s);
    eq("hostile-hpet-cfg", hp_r(0x10), 3);
    eq("hostile-hpet-status", hp_r(0x20), 7);
    eq("hostile-hpet-t0-config", hp_r(0x100), 0xff7e | 0xc00ull << 32); // plus the route capability (pins 10, 11)
    run_cpu();
    eq("hostile-hpet-quiet", last_vec, -1);

    // Restoring a hostile base and elapsed time saturates instead of wrapping the main counter.
    struct HHpetSnap hpet_ov;
    memset(&hpet_ov, 0, sizeof hpet_ov);
    hpet_ov.h.config = 1, hpet_ov.h.on = 1, hpet_ov.h.base = ~0ull, hpet_ov.h.t0 = 0, hpet_ov.now = now_ns;
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.hpet", hpet_ov), hostile_end(s);
    eq("hostile-hpet-base-saturates", hp_r(0xf0), ~0ull);
    pc_power_on();
    unsetenv("HPET");

    // Hyper-V: enabled page registers must name guest RAM (timer_message writes the SIMP page directly).
    now_ns = 64000000000ull;
    pc_power_on();
    c.sfl = IF;
    apic_on();
    put32le(ram + 0xdead300, 0x11223344);
    ram[0xdead305] = 0xaa;
    struct HHvSnap hv_s;
    memset(&hv_s, 0, sizeof hv_s);
    hv_s.boot = now_ns - 100000, hv_s.now = now_ns, hv_s.os = 0x1000, hv_s.seq = 7;
    hv_s.call = 0xdead0001, hv_s.tsc = 0x180001;
    struct Synic *sy = &hv_s.synic[0];
    sy->control = 1, sy->simp = 0xdead001, sy->siefp = 0x181001;
    sy->sint[0] = 0x05, sy->sint[3] = 0x53;
    sy->timer[0].config = 1 | 2, sy->timer[0].due = 500; // periodic with count 0, due in reference time
    sy->timer[1].config = 1 | (3 << 16), sy->timer[1].count = 50, sy->timer[1].due = now_ns / 100 + 1000000, sy->timer[1].pending = 999;
    sy->timer[2].config = 1, sy->timer[2].count = 50, sy->timer[2].due = now_ns / 100 + 1000000; // enabled, targeting SINT0
    s = hostile_begin();
    if (s)
        SNAP_PUT(s, "pc.hv", hv_s), hostile_end(s);
    eq("hostile-hv-os", hv_rd(0), 0x1000);
    eq("hostile-hv-call", hv_rd(1) & 1, 0);
    eq("hostile-hv-tsc-page", hv_rd(0x21), 0x180001);
    eq("hostile-hv-simp", hv_rd(0x83) & 1, 0);
    eq("hostile-hv-siefp", hv_rd(0x82), 0x181001);
    eq("hostile-hv-sint0", hv_rd(0x90), 0x10005);
    eq("hostile-hv-sint3", hv_rd(0x93), 0x53);
    eq("hostile-hv-timer0-off", hv_rd(0xb0) & 1, 0);
    eq("hostile-hv-timer1-on", hv_rd(0xb2) & 1, 1);
    eq("hostile-hv-timer2-off", hv_rd(0xb4) & 1, 0);
    run_cpu();
    eq("hostile-hv-timer-zero", last_vec, -1);
    eq("hostile-hv-simp-page", get32le(ram + 0xdead300), 0x11223344);
    eq("hostile-hv-simp-pending-byte", ram[0xdead305], 0xaa);
    pc_power_on();
}
static u8 snap_rd8(u64 pa) {
    u8 v = 0;
    mmio_rd(pa, &v, 1);
    return v;
}
static void snap_wr8(u64 pa, u8 v) { mmio_wr(pa, &v, 1); }

/* ---- q35 device state round trip ---- */
static void test_snapshot(void) {
    char sp[] = "build/dev_snap_XXXXXX";
    int sfd = mkstemp(sp);
    check("snap-temp", sfd >= 0);
    if (sfd < 0)
        return;
    close(sfd);
    pc_power_on();
    q35_reset();
    u64 vpa = (1ull << 32) - 16384 - 16384; // code and vars test images are 16 KiB each

    // PCI config: ECAM, VGA and AHCI BARs, commands and SATA MSI words.
    pci_w(0, 0, 0x60, 4, 0xe0000001);
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    pci_w(0, 0xfa, 4, 2, 0x0006);
    pci_w(0, 0xfa, 0x84, 4, 0xfee00000);
    pci_w(0, 0xfa, 0x88, 4, 0x12345678);
    pci_w(0, 0xfa, 0x8c, 2, 0x0077);

    // VBE mode and the driver's display registers.
    mw16(0xfc000502, 1024);
    mw16(0xfc000504, 768);
    mw16(0xfc000506, 32);
    mw16(0xfc000508, 1);
    mw16(0xfc000510, 0);
    mw16(0xfc000512, 0);
    mw32(0xfc000680, 0xdeadbeefu);
    mw32(0xfc000610, 123);
    mw32(0xfc000614, 456);
    mw32(0xfc000618, 1);
    mw32(0xfc00061c, 8 | 8u << 16);
    mw32(0xfc000620, 0);

    // AHCI: disk port error + queued CI/SACT, CD with media event, attention and sense.
    ahci_w(4, 2);
    ahci_port_setup(P0, CLB0, FB0, 0);
    ahci_port_setup(P1, CLB1, FB1, 0);
    eq("snap-cd-insert", cd_now(q35_cd, paths[3]), 0);
    cd_packet((u8[16]){0x12, 1, 0, 0, 0, 0, 0, 0, 0}, 0x5051);
    ahci_w(P1 + 0x14, 0x41);
    ahci_w(P1 + 0x34, 0x3);
    ahci_w(P0 + 0x2c, 1);
    ahci_w(P0 + 0x2c, 0);
    ahci_w(P0 + 0x14, 1u << 6);
    ahci_w(P0 + 0x18, 0);
    ahci_w(P0 + 0x38, 5);
    ahci_w(P0 + 0x34, 7);

    // fw_cfg: overwrite the first file by DMA, then leave selector 0 at offset 2.
    memcpy(ram + 0x3a00, "WXYZ", 4);
    fw_dma_desc(0x3a10, (0x20u << 16) | 8 | 16, 4, 0x3a00);
    fw_sel(0);
    (void)fw_data();
    (void)fw_data();

    // Firmware variables: block 0x1000 = 0x5a at byte 0, block 0x2000 still zero, fl_mode 0x20.
    snap_wr8(vpa + 0x1000, 0x20);
    snap_wr8(vpa + 0x1000, 0xd0);
    snap_wr8(vpa + 0x1000, 0x10);
    snap_wr8(vpa + 0x1000, 0x5a);
    snap_wr8(vpa + 0x1004, 0xff);
    eq("snap-flash-setup", snap_rd8(vpa + 0x1000), 0x5a);
    snap_wr8(vpa + 0x1004, 0x20);

    // PS/2: wheel mouse enabled and configured, keyboard output byte pending and queues behind it.
    ps2_cmd(0xa8);
    mouse_send_cmd(0xf3, 200, 1);
    mouse_send_cmd(0xf3, 100, 1);
    mouse_send_cmd(0xf3, 80, 1);
    mouse_send_cmd(0xf4, 0, 0);
    mouse_send_cmd(0xe8, 3, 1);
    q35_key(0x1e, 1);
    q35_poll();
    q35_key(0x1e, 0);
    ps2_cmd(0xad);
    ps2_cmd(0xa7);
    q35_mouse(5, -3, 2, 1);

    q35_native(1600, 900, 100);
    u32 saved_changes = mr32(0xfc000624); // reading R_CHANGES also notes that our driver is present
    io_out(0xcf8, 4, 0x80000000u | (0xfa << 8) | 0x10);

    Snap *ss = snap_create(sp);
    check("snap-create", ss != 0);
    if (!ss)
        return;
    q35_save(ss);
    check("snap-close", snap_close(ss) == 0);

    // Change every piece of state before loading it back.
    snap_wr8(vpa + 0x1004, 0xd0); // erase block 0x1000
    memcpy(ram + 0x3b00, "ZZZZ", 4);
    fw_dma_desc(0x3b10, (0x20u << 16) | 8 | 16, 4, 0x3b00);
    q35_reset();
    cd_now(q35_cd, paths[0]);
    q35_native(1200, 700, 100);
    pc_power_on();
    apic_on();
    ioapic_entry(19, 0x56 | 1u << 15, 0);

    Snap *ls = snap_open(sp);
    check("snap-open", ls != 0);
    if (!ls)
        return;
    q35_load(ls);
    check("snap-load-close", snap_close(ls) == 0);
    // The restored variables reach the file only when the machine carries on: a resume refused further on leaves it alone.
    int vf = open(paths[1], O_RDONLY);
    u8 vb = 0;
    check("snap-vars-file-untouched", vf >= 0 && pread(vf, &vb, 1, 0x1000) == 1 && vb == 0xff);
    q35_pause(1), q35_pause(0);
    check("snap-vars-file-written", vf >= 0 && pread(vf, &vb, 1, 0x1000) == 1 && vb == 0x5a);
    close(vf);

    eq("snap-cf8", (u32)io_in(0xcf8, 4), 0x8000fa10u);
    eq("snap-pci-vga-bar0", pci_r(0, 0x08, 0x10, 4), 0xf0000008u);
    eq("snap-vga-fb-size", c.fb_size, Q35_FB);
    eq("snap-pci-vga-bar2", pci_r(0, 0x08, 0x18, 4), 0xfc000000u);
    eq("snap-pci-vga-cmd", pci_r(0, 0x08, 4, 2), 0x0006u);
    eq("snap-pci-sata-bar5", pci_r(0, 0xfa, 0x24, 4), 0xfc100000u);
    eq("snap-pci-sata-msi-hi", pci_r(0, 0xfa, 0x88, 4), 0x12345678u);
    eq("snap-pci-sata-msi-data", pci_r(0, 0xfa, 0x8c, 2), 0x0077u);
    eq("snap-ecam-vga", ecam_r(0, 0x08, 0), 0x11111234u);

    eq("snap-vbe-x", mr16(0xfc000502), 1024);
    eq("snap-vbe-y", mr16(0xfc000504), 768);
    eq("snap-vbe-bpp", mr16(0xfc000506), 32);
    eq("snap-vbe-on", mr16(0xfc000508), 1);
    eq("snap-vga-mmio", mr32(0xfc000680), 0xdeadbeefu);
    Screen scr;
    eq("snap-vga-screen", q35_screen(&scr), 1);
    eq("snap-vga-screen-w", scr.w, 1024);
    eq("snap-vga-screen-h", scr.h, 768);
    check("snap-vga-screen-ptr", scr.p == ram + 0xf0000000);
    eq("snap-disp-x", mr32(0xfc000610), 123);
    eq("snap-disp-y", mr32(0xfc000614), 456);
    eq("snap-disp-on", mr32(0xfc000618), 1);
    eq("snap-disp-size", mr32(0xfc00061c), 8 | 8u << 16);
    eq("snap-disp-hz", mr32(0xfc000608), 60);
    eq("snap-disp-wh", mr32(0xfc00060c), 1600u | 900u << 16);
    eq("snap-disp-changes", mr32(0xfc000624), saved_changes);
    check("snap-disp-follows", q35_follows());
    Pointer pp;
    check("snap-pointer", q35_pointer(&pp) && pp.x == 123 && pp.y == 456 && pp.w == 8 && pp.h == 8 &&
                               pp.serial == 1 && pp.p == ram + 0xf0000000);

    eq("snap-ahci-ghc", ahci_r(4), 0x80000002u);
    eq("snap-ahci-his", ahci_r(8), 1);
    eq("snap-ahci-p0-clb", ahci_r(P0), CLB0);
    eq("snap-ahci-p0-fb", ahci_r(P0 + 8), FB0);
    eq("snap-ahci-p0-ie", ahci_r(P0 + 0x14), 1u << 6);
    check("snap-ahci-p0-is", ahci_r(P0 + 0x10) & (1u << 6));
    check("snap-ahci-p0-serr", ahci_r(P0 + 0x30) & (1u << 26));
    eq("snap-ahci-p0-ci", ahci_r(P0 + 0x38), 5);
    eq("snap-ahci-p0-sact", ahci_r(P0 + 0x34), 7);
    eq("snap-ahci-p0-cmd", ahci_r(P0 + 0x18), 0);
    eq("snap-ahci-p0-tfd", ahci_r(P0 + 0x20), 0x150);
    eq("snap-ahci-p0-sig", ahci_r(P0 + 0x24), 0x101);
    eq("snap-ahci-p1-clb", ahci_r(P1), CLB1);
    eq("snap-ahci-p1-fb", ahci_r(P1 + 8), FB1);
    eq("snap-ahci-p1-ie", ahci_r(P1 + 0x14), 0x41);
    eq("snap-ahci-p1-sact", ahci_r(P1 + 0x34), 0x3);
    eq("snap-ahci-p1-tfd", ahci_r(P1 + 0x20), 0x5051);

    check("snap-irq-sata", apic_irr(0x56));
    check("snap-irq-kbd-pic", io_in(0x20, 1) & 2);

    u8 *cb = cd_packet((u8[16]){3, 0, 0, 0, 18}, 0x50);
    eq("snap-cd-sense-key", cb[2], 5);
    eq("snap-cd-sense-asc", cb[12], 0x24);
    eq("snap-cd-sense-ascq", cb[13], 0);
    cb = cd_packet((u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8}, 0x50);
    eq("snap-cd-event", cb[4], 2);
    eq("snap-cd-event-status", cb[5], 2);
    cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x6051); // saved attention: unit attention first
    cb = cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50);
    eq("snap-cd-path-data", cb[0], 7);

    eq("snap-fw-off0", fw_data(), 'M');
    eq("snap-fw-off1", fw_data(), 'U');
    fw_sel(0x20);
    char fw4[4];
    for (int k = 0; k < 4; k++)
        fw4[k] = (char)fw_data();
    check("snap-fw-file", !memcmp(fw4, "WXYZ", 4));

    eq("snap-ps2-obf", io_in(0x64, 1) & 1, 1);
    eq("snap-ps2-kbd-out", io_in(0x60, 1), 0x1e);
    ps2_cmd(0xae);
    eq("snap-ps2-kbd-queue", io_in(0x60, 1), 0x9e);
    ps2_cmd(0xa8);
    u8 mb[8];
    for (int k = 0; k < 8; k++)
        mb[k] = (u8)io_in(0x60, 1);
    check("snap-ps2-mouse0", mb[0] == 0x28 && mb[1] == 5 && mb[2] == (u8)-3 && mb[3] == 2);
    check("snap-ps2-mouse1", mb[4] == 0x09 && mb[5] == 0 && mb[6] == 0 && mb[7] == 0);
    q35_mouse(0, 0, 5, 0);
    q35_poll();
    u8 mb2[4];
    for (int k = 0; k < 4; k++)
        mb2[k] = (u8)io_in(0x60, 1);
    check("snap-ps2-mouse-wheel", mb2[0] == 0x08 && mb2[1] == 0 && mb2[2] == 0 && mb2[3] == 5);

    // The restored fl_mode=0x20 must let 0xd0 erase block 0x2000; the restored vars hold 0x5a.
    snap_wr8(vpa + 0x2004, 0xd0);
    snap_wr8(vpa + 0x2004, 0xff);
    eq("snap-flash-mode", snap_rd8(vpa + 0x2000), 0xff);
    eq("snap-vars", snap_rd8(vpa + 0x1000), 0x5a);

    // A snapshot made for this disk must not restore AHCI state onto a different-sized disk.
    char alt[] = "build/dev_alt_XXXXXX";
    int afd = mkstemp(alt);
    check("snap-alt-temp", afd >= 0);
    if (afd >= 0) {
        if (ftruncate(afd, (DISK_SECTORS - 1) * 512ull))
            perror("alt disk");
        close(afd);
        Q35 m2 = {.code = paths[0], .vars = 0, .disk = alt, .cd = paths[3], .high = HIGH_RAM, .audio = 0};
        q35_init(&c, &m2);
        Snap *rs = snap_open(sp);
        check("snap-open-alt", rs != 0);
        if (rs) {
            q35_load(rs);
            snap_close(rs);
        }
        eq("snap-disk-refused-clb", ahci_r(P0), 0);
        eq("snap-disk-refused-ci", ahci_r(P0 + 0x38), 0);
        eq("snap-disk-refused-cmd", ahci_r(P0 + 0x18), 6);
        eq("snap-disk-refused-pci", pci_r(0, 0x08, 0x18, 4), 0xfc000000u);
        unlink(alt);
    }
    unlink(sp);
}

/* ---- hostile suspend records: q35_load must clamp or refuse, never index or map out of bounds ---- */
typedef struct { u8 dev, fn, present; u32 barsz[6]; u8 c[256], w[256]; } XPciSave;
typedef struct { u32 cf8; int intx_was[7]; XPciSave d[7]; } XPciState;
typedef struct {
    u32 clb, clbu, fb, fbu, is, ie, cmd, tfd, sig, sctl, serr, ci, sact;
    u8 sense[3], event, attention;
    u64 size;
} XPortSave;
typedef struct { u32 ghc, his, cd2_present; u64 st_rd, st_wr, disk_size; XPortSave p[3]; } XAhciState;
typedef struct { u16 vbe[16]; u8 mmio[4096]; } XVgaState;
typedef struct { u32 vsync, x, y, on, size, off, serial, w, h, hz, wh, changes, change_due, follows, tick_due; } XDispState;
typedef struct {
    u8 q[2][256], qh[2], qt[2];
    u8 kcmd, kwant, kb_on, kb_want, ms_on, ms_want, ms_id, ms_rate[3], ms_rep, ms_res, kscan, kout, kport;
    int kfull, kaux, mdx, mdy, mdz, mbtn;
    int kbd_was[2];
} XPs2State;
typedef struct { u32 sel, off; u64 dma; } XFwState;
enum { XHOST, XVGA, XLPC, XSATA, XGPU, XHDA, XNIC };

static Snap *hostile_new(char *path) {
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("mkstemp");
        return 0;
    }
    close(fd);
    Snap *s = snap_create(path);
    check("hostile-create", s != 0);
    return s;
}
static void hostile_load(char *path) {
    Snap *s = snap_open(path);
    check("hostile-open", s != 0);
    if (!s)
        return;
    q35_load(s);
    snap_close(s);
    unlink(path);
}
static void test_snapshot_hostile(void) {
    pc_power_on();
    char diskpath[] = "build/dev_hostile_disk_XXXXXX"; // fresh: the earlier inits still hold their files' locks
    int dfd = mkstemp(diskpath);
    check("hostile-disk-temp", dfd >= 0);
    if (dfd < 0)
        return;
    if (ftruncate(dfd, DISK_SECTORS * 512ull))
        perror("hostile disk");
    close(dfd);
    Q35 hm = {.code = paths[0], .vars = 0, .disk = diskpath, .cd = paths[3], .high = HIGH_RAM, .audio = 0};
    hm.disk2 = paths[4], hm.disk3 = paths[5]; // explicitly attach the two extra disks in this instance
    q35_init(&c, &hm);
    unlink(diskpath);
    pc_power_on();

    // PCI: identity, present flags, BAR sizes and writable bits in the file are not trusted.
    q35_reset();
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XPciState xp;
        memset(&xp, 0, sizeof xp);
        xp.cf8 = 0xffffffffu;
        for (int k = 0; k < 7; k++) {
            xp.intx_was[k] = 9;
            xp.d[k].dev = 99, xp.d[k].fn = 99, xp.d[k].present = 1;
            for (int i = 0; i < 6; i++)
                xp.d[k].barsz[i] = 16;
        }
        put32le(xp.d[0].c + 0x60, 0xe0000001);
        put32le(xp.d[XVGA].c + 0x10, 0xf8000001);
        xp.d[XVGA].c[4] = 6;
        put32le(xp.d[XLPC].c, 0xdeadbeef);
        xp.d[XLPC].c[0x0e] = 0x11;
        xp.d[XSATA].c[0x34] = 0xff;
        xp.d[XGPU].dev = 1, xp.d[XGPU].fn = 0;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.pci", &xp, sizeof xp);
        snap_close(hs);
        hostile_load(hp);
    }
    eq("hostile-pci-vga-id", pci_r(0, 0x08, 0, 4), 0x11111234);
    eq("hostile-pci-sata-id", pci_r(0, 0xfa, 0, 4), 0x29228086);
    eq("hostile-pci-vga-bar0", pci_r(0, 0x08, 0x10, 4), 0xf8000008); // a file without "q35.fb" is from before the display's memory grew: 64 MiB
    eq("hostile-pci-lpc-header", pci_r(0, 0xf8, 0x0e, 1), 0x80);
    eq("hostile-pci-dev2-absent", pci_r(0, 0x10, 0, 4), 0xffffffff);
    eq("hostile-pci-sata-cap", pci_r(0, 0xfa, 0x34, 1), 0x80);
    pci_w(0, 0x08, 0x10, 4, 0xffffffff);
    eq("hostile-pci-vga-bar0-size", pci_r(0, 0x08, 0x10, 4), (uint32_t)-Q35_FB_OLD | 8);
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    u32 pin = pci_r(0, 0xfa, 0x3d, 1);
    pci_w(0, 0xfa, 0x3d, 1, 0);
    eq("hostile-pci-sata-pin-ro", pci_r(0, 0xfa, 0x3d, 1), pin);

    // Framebuffer BARs that land on RAM, the ECAM window, the top MMIO hole, or another BAR are cleared.
    static const struct { u32 bar0, bar2; const char *name; } badfb[] = {
        {0x02000000, 0xfc000000, "ram"}, {0xfe000000, 0xfc000000, "top"},
        {0xe0000000, 0xfc000000, "ecam"}, {0xf0000000, 0xf0000000, "bar2"}};
    for (size_t bi = 0; bi < sizeof badfb / sizeof badfb[0]; bi++) {
        q35_reset();
        char hp[] = "build/dev_hostile_XXXXXX";
        XPciState xp;
        memset(&xp, 0, sizeof xp);
        put32le(xp.d[0].c + 0x60, 0xe0000001);
        put32le(xp.d[XVGA].c + 0x10, badfb[bi].bar0 | 8);
        put32le(xp.d[XVGA].c + 0x18, badfb[bi].bar2);
        xp.d[XVGA].c[4] = 2;
        XVgaState xv;
        memset(&xv, 0, sizeof xv);
        xv.vbe[1] = 1024, xv.vbe[2] = 768, xv.vbe[3] = 32, xv.vbe[4] = 1;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.pci", &xp, sizeof xp);
        snap_put(hs, "q35.vga", &xv, sizeof xv);
        snap_close(hs);
        hostile_load(hp);
        char nm[64];
        snprintf(nm, sizeof nm, "hostile-fb-%s-bar", badfb[bi].name);
        eq(nm, pci_r(0, 0x08, 0x10, 4), 8);
        Screen scr;
        snprintf(nm, sizeof nm, "hostile-fb-%s-screen", badfb[bi].name);
        eq(nm, q35_screen(&scr), 0);
        snprintf(nm, sizeof nm, "hostile-fb-%s-pa", badfb[bi].name);
        eq(nm, c.fb_pa, 0);
        snprintf(nm, sizeof nm, "hostile-fb-%s-size", badfb[bi].name);
        eq(nm, c.fb_size, 0);
    }
    // A BAR in free PCI hole still maps the framebuffer.
    q35_reset();
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XPciState xp;
        memset(&xp, 0, sizeof xp);
        put32le(xp.d[0].c + 0x60, 0xe0000001);
        put32le(xp.d[XVGA].c + 0x10, 0xf0000000 | 8);
        put32le(xp.d[XVGA].c + 0x18, 0xfc000000);
        xp.d[XVGA].c[4] = 6;
        XVgaState xv;
        memset(&xv, 0, sizeof xv);
        xv.vbe[1] = 1024, xv.vbe[2] = 768, xv.vbe[3] = 32, xv.vbe[4] = 1;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.pci", &xp, sizeof xp);
        snap_put(hs, "q35.vga", &xv, sizeof xv);
        snap_close(hs);
        hostile_load(hp);
    }
    eq("hostile-fb-ok-bar", pci_r(0, 0x08, 0x10, 4), 0xf0000008);
    Screen scr;
    eq("hostile-fb-ok-screen", q35_screen(&scr), 1);
    eq("hostile-fb-ok-pa", c.fb_pa, 0xf0000000);
    eq("hostile-fb-ok-size", c.fb_size, Q35_FB_OLD);

    // AHCI: saved port sizes must not replace the real files' sizes; alignment and flag bits are clamped.
    q35_reset();
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 6);
    pci_w(0, 0xfa, 0x24, 4, 0xfc100000);
    pci_w(0, 0xfa, 4, 2, 6);
    ahci_port_setup(P0, CLB0, FB0, 0);
    ahci_port_setup(P1, CLB1, FB1, 0);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XAhciState xa;
        memset(&xa, 0, sizeof xa);
        xa.ghc = 0xffffffffu, xa.his = 0xffffffffu, xa.cd2_present = 0xffffffffu;
        xa.disk_size = DISK_SECTORS * 512ull;
        xa.p[0].size = 1, xa.p[0].clb = CLB0 + 1, xa.p[0].fb = FB0 + 1;
        xa.p[1].size = ~0ull, xa.p[1].clb = CLB1 + 511, xa.p[1].fb = FB1 + 255;
        xa.p[1].event = 0xab, xa.p[1].attention = 0x55;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.ahci", &xa, sizeof xa);
        snap_put(hs, "q35.cd1", paths[3], strlen(paths[3]) + 1);
        snap_close(hs);
        hostile_load(hp);
    }
    eq("hostile-ahci-ghc", ahci_r(4), 0x80000002);
    eq("hostile-ahci-his", ahci_r(8), 7);
    eq("hostile-ahci-pi", ahci_r(0x0c), 0x1f);
    eq("hostile-ahci-p0-clb", ahci_r(P0), CLB0);
    eq("hostile-ahci-p0-fb", ahci_r(P0 + 8), FB0);
    eq("hostile-ahci-p1-clb", ahci_r(P1), CLB1);
    ahci_port_setup(P0, CLB0, FB0, 0);
    ahci_port_setup(P1, CLB1, FB1, 0);
    ahci_identify(P0, CLB0, FB0, 0xec, 0, 0, DISK_SECTORS, "SF0001"); // lba48 must still be the real disk's sectors, not the saved 1
    u8 *cb = cd_packet((u8[16]){0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8}, 0x50);
    eq("hostile-cd-event", cb[4], 0);
    cd_packet((u8[16]){0}, 0x6051); // the clamped attention bit still raises unit attention once
    cb = cd_packet((u8[16]){3, 0, 0, 0, 18}, 0x50);
    eq("hostile-cd-attn-key", cb[2], 6);
    eq("hostile-cd-attn-asc", cb[12], 0x28);
    eq("hostile-cd-read0", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
    cd_packet((u8[16]){0x28, 0, 0, 0, 0, CD_BLOCKS, 0, 0, 1}, 0x5051); // past the real CD, not the saved ~0 size
    cb = cd_packet((u8[16]){3, 0, 0, 0, 18}, 0x50);
    eq("hostile-cd-oob-key", cb[2], 5);
    eq("hostile-cd-oob-asc", cb[12], 0x21);

    // CD paths: overlong, unterminated and interior-NUL records are refused and the current CD stays.
    ahci_port_setup(P1, CLB1, FB1, 0);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        static char big[5001];
        memset(big, 'A', 5000);
        big[5000] = 0;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.cd1", big, sizeof big);
        snap_close(hs);
        hostile_load(hp);
    }
    ahci_port_setup(P1, CLB1, FB1, 0);
    eq("hostile-cdpath-long", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 7);
    eq("hostile-cdpath-swap0", cd_now(q35_cd, paths[0]), 0);
    cd_packet((u8[16]){0}, 0x6051);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        char inner[64];
        size_t pl = strlen(paths[3]);
        memcpy(inner, paths[3], pl), inner[pl] = 0;
        memcpy(inner + pl + 1, "junk", 5);
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.cd1", inner, pl + 6);
        snap_close(hs);
        hostile_load(hp);
    }
    ahci_port_setup(P1, CLB1, FB1, 0);
    eq("hostile-cdpath-innernul", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 0);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.cd1", paths[3], strlen(paths[3]));
        snap_close(hs);
        hostile_load(hp);
    }
    ahci_port_setup(P1, CLB1, FB1, 0);
    eq("hostile-cdpath-nonul", cd_packet((u8[16]){0x28, 0, 0, 0, 0, 0, 0, 0, 1}, 0x50)[0], 0);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        const char *nope = "build/dev_no_such_cd_zzz";
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.cd1", nope, strlen(nope) + 1);
        snap_close(hs);
        hostile_load(hp);
    }
    ahci_port_setup(P1, CLB1, FB1, 0);
    cd_tur_error(2, 0x3a);
    eq("hostile-cdpath-restore", q35_cd(paths[3]), 0);
    cd_packet((u8[16]){0}, 0x6051);

    // VBE: a saved mode the framebuffer cannot hold is left off; the ID is the emulator's.
    q35_reset();
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 6);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XVgaState xv;
        memset(&xv, 0, sizeof xv);
        xv.vbe[0] = 0x1234, xv.vbe[1] = 65535, xv.vbe[2] = 65535, xv.vbe[3] = 32, xv.vbe[4] = 1;
        xv.vbe[6] = 65535, xv.vbe[8] = 65535, xv.vbe[9] = 65535;
        put32le(xv.mmio + 0x680, 0x12345678);
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.vga", &xv, sizeof xv);
        snap_close(hs);
        hostile_load(hp);
    }
    eq("hostile-vbe-id", mr16(0xfc000500), 0xb0c5);
    eq("hostile-vbe-xres", mr16(0xfc000502), 65535);
    eq("hostile-vbe-off", mr16(0xfc000508) & 1, 0);
    eq("hostile-vbe-screen", q35_screen(&scr), 0);
    eq("hostile-vga-mmio", mr32(0xfc000680), 0x12345678ul);
    u64 val = 0x1122334455667788ull;
    mmio_wr(0xfc000fff, &val, 8); // an 8-byte access hanging off the last MMIO byte stays inside
    eq("hostile-vga-end-fbpa", c.fb_pa, 0xf0000000);
    eq("hostile-vga-end-fbsize", c.fb_size, Q35_FB);
    eq("hostile-vga-end-byte", mr32(0xfc000ffc) >> 24, 0x88);
    mw16(0xfc000502, 1024);
    mw16(0xfc000504, 768);
    mw16(0xfc000506, 32);
    mw16(0xfc000510, 0);
    mw16(0xfc000512, 0);
    mw16(0xfc000508, 1);
    eq("hostile-vga-end-screen", q35_screen(&scr), 1);
    check("hostile-vga-end-ptr", scr.p == ram + 0xf0000000);

    // Display: Hz is clamped so the tick thread cannot divide by a hostile period; the size follows q35_native's limits.
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XDispState xd;
        memset(&xd, 0, sizeof xd);
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.disp", &xd, sizeof xd);
        snap_close(hs);
        hostile_load(hp);
    }
    check("hostile-disp-follows0", !q35_follows());
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XDispState xd;
        memset(&xd, 0, sizeof xd);
        xd.vsync = 0xfffffffe, xd.on = 0xffffffff, xd.x = 111, xd.y = 222;
        xd.size = 8 | 8u << 16, xd.off = 0xffffffff, xd.serial = 77;
        xd.w = 0xffffffff, xd.h = 0, xd.hz = 0xffffffff, xd.wh = 0xdeadbeef;
        xd.changes = 12345, xd.change_due = 0xffffffff, xd.follows = 0x80000000, xd.tick_due = 0xffffffff;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.disp", &xd, sizeof xd);
        snap_close(hs);
        hostile_load(hp);
        check("hostile-disp-follows", q35_follows());
        eq("hostile-disp-hz", mr32(0xfc000608), 1000);
        eq("hostile-disp-native", mr32(0xfc00060c), 4096u | 600u << 16);
        eq("hostile-disp-x", mr32(0xfc000610), 111);
        Pointer pp;
        eq("hostile-disp-pointer-off", q35_pointer(&pp), 0);
        eq("hostile-disp-changes", mr32(0xfc000624), 12345);
        xd.off = 0;
        strcpy(hp, "build/dev_hostile_XXXXXX");
        hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.disp", &xd, sizeof xd);
        snap_close(hs);
        hostile_load(hp);
        check("hostile-disp-pointer", q35_pointer(&pp) && pp.x == 111 && pp.y == 222 && pp.w == 8 && pp.h == 8 &&
                                      pp.serial == 77 && pp.p == ram + 0xf0000000);
    }

    // PS/2: kaux and kbd_was index a 2-entry array; the mouse accumulators are clamped, queues may wrap.
    q35_reset();
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XPs2State xp;
        memset(&xp, 0, sizeof xp);
        xp.q[0][254] = 0x11, xp.q[0][255] = 0x22, xp.q[0][0] = 0x33, xp.q[0][1] = 0x44;
        xp.qh[0] = 254, xp.qt[0] = 2;
        xp.kcmd = 0x45, xp.kb_on = 1, xp.ms_on = 1, xp.ms_id = 3, xp.kout = 0x5a;
        xp.kfull = 999, xp.kaux = 999, xp.kbd_was[0] = 5, xp.kbd_was[1] = -3;
        xp.mdx = INT_MAX, xp.mdy = INT_MIN, xp.mdz = INT_MAX, xp.mbtn = 0x1f9;
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.ps2", &xp, sizeof xp);
        snap_close(hs);
        hostile_load(hp);
    }
    eq("hostile-ps2-obf", ps2_status() & 1, 1);
    eq("hostile-ps2-kout", io_in(0x60, 1), 0x5a);
    q35_poll();
    u8 kb[4], mb[4];
    for (int k = 0; k < 4; k++)
        kb[k] = ps2_read();
    check("hostile-ps2-wrap", kb[0] == 0x11 && kb[1] == 0x22 && kb[2] == 0x33 && kb[3] == 0x44);
    for (int k = 0; k < 4; k++)
        mb[k] = ps2_read();
    eq("hostile-ps2-mouse0", mb[0], 0x29); // +255 clamped on x (no sign bit), -255 on y
    eq("hostile-ps2-mouse1", mb[1], 255);
    eq("hostile-ps2-mouse2", mb[2], 1);
    eq("hostile-ps2-mouse3", mb[3], 7);
    q35_key(0x1e, 1);
    q35_poll();
    eq("hostile-ps2-key", ps2_read(), 0x1e);

    // fw_cfg: a wild selector/offset reads as zeroes, and a wrong-sized file blob leaves the files alone.
    memcpy(ram + 0x3a00, "HOST", 4);
    fw_dma_desc(0x3a10, (0x20u << 16) | 8 | 16, 4, 0x3a00);
    {
        char hp[] = "build/dev_hostile_XXXXXX";
        XFwState xf = {0xffffffffu, 0xffffffffu, ~0ull};
        Snap *hs = hostile_new(hp);
        if (!hs)
            return;
        snap_put(hs, "q35.fwcfg", &xf, sizeof xf);
        snap_put(hs, "q35.fwfiles", "0123456789", 10);
        snap_close(hs);
        hostile_load(hp);
    }
    eq("hostile-fw-data", fw_data(), 0);
    fw_sel(0x20);
    char fw4[4];
    for (int k = 0; k < 4; k++)
        fw4[k] = (char)fw_data();
    check("hostile-fw-file", !memcmp(fw4, "HOST", 4));
    fw_sel(0);
    eq("hostile-fw-sig", fw_data(), 'Q');
}

/* ---- a missing vars file is made a blank Q35_VARS_SIZE store (last: it re-inits q35; one init only,
   q35_init's fw_cfg file list is not reset between inits in this harness) ---- */
static void test_vars_create(void) {
    char missing[] = "build/dev_varsmissing_XXXXXX";
    int mfd = mkstemp(missing);
    check("vars-create-temp", mfd >= 0);
    if (mfd < 0)
        return;
    close(mfd), unlink(missing); // a missing -v file: created empty by map_vars, then filled (the same path an existing empty file takes)
    struct stat st;
    Q35 m = {.code = paths[0], .vars = missing, .high = HIGH_RAM};
    q35_init(&c, &m);
    eq("vars-missing-size", stat(missing, &st) ? 0 : (u64)st.st_size, Q35_VARS_SIZE);
    int fd = open(missing, O_RDONLY);
    u8 b[2] = {0, 0};
    check("vars-missing-ff", fd >= 0 && pread(fd, b, 1, 0) == 1 && b[0] == 0xff && pread(fd, b + 1, 1, Q35_VARS_SIZE - 1) == 1 && b[1] == 0xff);
    if (fd >= 0)
        close(fd);
    unlink(missing);
}

/* ---- old-Windows inventory: HDA and 82574L are absent from the main instance ---- */
static void test_old_devices(void) {
    Q35 m = {.code = paths[0], .audio = 1, .net = 1}; // no vars/disk/cd: they still hold the first instance's flock
    q35_init(&c, &m);
    eq("old-pci-hda-id", pci_r(0, 0xd8, 0, 4), 0x293e8086);
    eq("old-pci-hda-class", pci_r(0, 0xd8, 8, 4), 0x04030003);
    eq("old-pci-nic-id", pci_r(0, 0x18, 0, 4), 0x10d38086);
    eq("old-pci-nic-class", pci_r(0, 0x18, 8, 4), 0x02000000);
}

/* A resume whose "uhci" record is missing must leave the UHCI lines low (last: it re-inits q35). */
static void test_uhci_no_record(void) {
    setenv("UHCI", "1", 1), unsetenv("XHCI"), unsetenv("SF_PADS");
    Q35 m = {.code = paths[0]};
    q35_init(&c, &m);
    q35_reset();
    char path[] = "build/dev_nouhci_XXXXXX";
    Snap *s = hostile_new(path);
    if (!s)
        return;
    XPciState x;
    memset(&x, 0, sizeof x);
    SNAP_PUT(s, "q35.pci", x);
    check("nouhci-close", !snap_close(s));
    eq("nouhci-present", pci_r(0, 0xe8, 0, 4), 0x29348086);
    hostile_load(path);
    eq("nouhci-uhci-line", pci_r(0, 0xe8, 6, 2) & 8, 0);
    eq("nouhci-uhci2-line", pci_r(0, 0xd0, 6, 2) & 8, 0);
}

/* ---- the IDE controller of a machine with a legacy BIOS ---- */
static u64 pio(u32 port, int n, int wr, u64 v) { return c.io(&c, port, n, wr, v); }
static void ide_go(u32 b, int cmd, int feat, int n, u32 lba) {
    pio(b + 6, 1, 1, 0xe0 | lba >> 24), pio(b + 1, 1, 1, feat), pio(b + 2, 1, 1, n);
    pio(b + 3, 1, 1, lba), pio(b + 4, 1, 1, lba >> 8), pio(b + 5, 1, 1, lba >> 16);
    pio(b + 7, 1, 1, cmd);
}
static void ide_pkt(int feat, int lim, const u8 p[12]) {
    ide_go(0x170, 0xa0, feat, 0, lim << 8);
    eq("ide-packet-drq", pio(0x177, 1, 0, 0), 0x58);
    eq("ide-packet-reason", pio(0x172, 1, 0, 0), 1);
    for (int k = 0; k < 12; k += 2)
        pio(0x170, 2, 1, p[k] | p[k + 1] << 8);
}
enum { IDE_SECTORS = 0x40000, IDE_LBA = 0x12345 };
static void vbe_set(int ix, u16 v) { pio(0x1ce, 2, 1, ix), pio(0x1cf, 2, 1, v); }
static void vbe_go(int w, int h, int bpp, int on) {
    vbe_set(4, 0), vbe_set(3, bpp), vbe_set(1, w), vbe_set(2, h), vbe_set(5, 0), vbe_set(4, 1 | on);
}
/* Windows XP: its display driver says nothing, so the window's size is asked for once the guest tools are there. Runs first: other tests' drivers say it for good. */
static void test_legacy_follows(void) {
    Q35 m = {.code = paths[0], .vgabios = paths[0]};
    q35_init(&c, &m);
    guest_reset();
    check("legacy-follows-not-yet", !q35_follows());
    for (int k = 0; k < 5; k++)
        io_out(0x2f8, 1, k == 4 ? 8 : 0); // the tools' hello
    guest_flush();
    check("legacy-follows-tools", q35_follows());
    while (io_in(0x2fd, 1) & 1)
        io_in(0x2f8, 1);
    q35_native(1280, 800, 100); // the size it begins with
    guest_flush();
    static const char want[] = "\x08\0\0\0\x0a" "1280 800";
    for (int i = 0; i < (int)sizeof want - 1; i++)
        eq("legacy-first-size", io_in(0x2f8, 1), want[i]);
    q35_native(1280, 800, 100), guest_flush();
    check("legacy-size-once", !(io_in(0x2fd, 1) & 1));
    guest_reset();
    check("legacy-follows-gone", !q35_follows());
    // A disc change empties the drive first
    eq("legacy-cd-first", q35_cd(paths[3]), 0);
    char *p = q35_cd_path();
    check("legacy-cd-at-once", p && !strcmp(p, paths[3])), free(p);
    eq("legacy-cd-change", q35_cd(paths[0]), 0);
    check("legacy-cd-empty", !(p = q35_cd_path())), free(p);
    for (int k = 0; k < 60 && !(p = q35_cd_path()); k++) // about 3 s
        usleep(100000);
    check("legacy-cd-new", p && !strcmp(p, paths[0])), free(p);
}
/* What the display shows in the VBE modes of a legacy BIOS machine, which has every color depth. */
static void test_legacy_vbe(void) {
    Q35 m = {.code = paths[0], .vgabios = paths[0]};
    q35_init(&c, &m);
    pci_w(0, 8, 0x10, 4, 0xf0000000), pci_w(0, 8, 4, 2, 7);
    pci_w(0, 8, 0x18, 4, 0xfc000000);
    q35_native(1280, 800, 100);
    int sum = 0;
    for (int k = 0; k < 128; k++)
        sum += mr8(0xfc000000 + k);
    eq("vbe-edid-sum", sum & 255, 0), eq("vbe-edid-largest", mr16(0xfc000000 + 52), 0x00d1); // 1920x1200
    u8 *fb = ram + 0xf0000000u;
    Screen s;
    vbe_set(0, 0xb0c0), eq("vbe-id-read-back", pio(0x1cf, 2, 0, 0), 0xb0c0);
    vbe_set(0, 0x1234), eq("vbe-id-unknown", pio(0x1cf, 2, 0, 0), 0xb0c0);
    vbe_set(0, 0xb0c5), eq("vbe-id-newest", pio(0x1cf, 2, 0, 0), 0xb0c5);
#define PX(x, y) (((u32 *)(s.p + (y) * s.pitch))[x] & 0xffffff)
#define SHOWS(name, W, H) check(name, q35_screen(&s) && s.w == W && s.h == H)
    vbe_go(800, 600, 16, 0x40);
    SHOWS("vbe-16", 800, 600);
    put16le(fb + (3 * 800 + 5) * 2, 0xf800), put16le(fb + (599 * 800 + 799) * 2, 0x07ff);
    SHOWS("vbe-16-again", 800, 600), eq("vbe-16-red", PX(5, 3), 0xff0000), eq("vbe-16-cyan", PX(799, 599), 0x00ffff), eq("vbe-16-clear", PX(4, 3), 0);
    vbe_go(640, 480, 15, 0x40);
    put16le(fb + 2, 0x7c1f);
    SHOWS("vbe-15", 640, 480), eq("vbe-15-magenta", PX(1, 0), 0xff00ff);
    vbe_go(1024, 768, 24, 0x40);
    memcpy(fb + (1024 + 7) * 3, "\x33\x22\x11", 3);
    SHOWS("vbe-24", 1024, 768), eq("vbe-24-color", PX(7, 1), 0x112233);
    vbe_go(1024, 768, 32, 0x40);
    put32le(fb + 4, 0x445566);
    SHOWS("vbe-32", 1024, 768), eq("vbe-32-color", PX(1, 0), 0x445566);
    // 8 bits through the palette, with 6 and with 8 bits a color
    vbe_go(640, 480, 8, 0x40);
    pio(0x3c6, 1, 1, 0xff), pio(0x3c8, 1, 1, 200), pio(0x3c9, 1, 1, 63), pio(0x3c9, 1, 1, 0), pio(0x3c9, 1, 1, 32);
    fb[641] = 200;
    SHOWS("vbe-8", 640, 480), eq("vbe-8-color", PX(1, 1), 0xff0082);
    vbe_set(4, 0xe1), pio(0x3c8, 1, 1, 200), pio(0x3c9, 1, 1, 0x91), pio(0x3c9, 1, 1, 1), pio(0x3c9, 1, 1, 2);
    SHOWS("vbe-8-wide", 640, 480), eq("vbe-8-wide-color", PX(1, 1), 0x910102);
    vbe_set(4, 0xc1), SHOWS("vbe-8-narrow", 640, 480), eq("vbe-8-narrow-color", PX(1, 1), 0x450408);
    // panning, which a new mode forgets, and what does not fit
    vbe_go(800, 600, 16, 0x40);
    vbe_set(6, 1024), vbe_set(8, 10), vbe_set(9, 2), put16le(fb + (2 * 1024 + 10) * 2, 0x001f);
    SHOWS("vbe-pan", 800, 600), eq("vbe-pan-color", PX(0, 0), 0x0000ff);
    vbe_set(8, 300), check("vbe-pan-too-far", !q35_screen(&s));
    vbe_set(8, 0), vbe_set(9, 65535), check("vbe-pan-past-end", !q35_screen(&s));
    vbe_go(640, 480, 16, 0x40);
    SHOWS("vbe-pan-forgotten", 640, 480), eq("vbe-pitch-forgotten", pio((pio(0x1ce, 2, 1, 6), 0x1cf), 2, 0, 0), 640);
    vbe_go(1024, 768, 16, 0x40), vbe_set(6, 2048), vbe_set(8, 1024), vbe_set(9, (Q35_FB_OLD >> 12) - 768), SHOWS("vbe-pan-to-the-end", 1024, 768);
    vbe_set(9, (Q35_FB_OLD >> 12) - 767), check("vbe-pan-one-more", !q35_screen(&s));
    vbe_go(4000, 480, 16, 0x40), check("vbe-too-wide", !q35_screen(&s));
    vbe_go(640, 480, 12, 0x40), check("vbe-odd-depth", !q35_screen(&s));
    // 16 colors in a larger mode: the planes behind 0xa0000, by bank
    vbe_go(1024, 768, 4, 0);
    static const u8 regs[][3] = {{0xd4, 0x11, 0}, {0xd4, 1, 127}, {0xd4, 0x13, 64}, {0xd4, 0x12, 0xff}, {0xd4, 7, 0x40}, {0xd4, 9, 0}, {0xd4, 0xc, 0},
                                 {0xd4, 0xd, 0}, {0xce, 5, 0}, {0xce, 6, 5}, {0xce, 8, 0xff}, {0xce, 3, 0}, {0xce, 1, 0}, {0xc4, 4, 6}, {0xc4, 2, 2}};
    for (int k = 0; k < (int)(sizeof regs / 3); k++)
        pio(0x300 | regs[k][0], 1, 1, regs[k][1]), pio(0x301 + regs[k][0], 1, 1, regs[k][2]);
    pio(0x3da, 1, 0, 0), pio(0x3c0, 1, 1, 2), pio(0x3c0, 1, 1, 2);
    pio(0x3c8, 1, 1, 2), pio(0x3c9, 1, 1, 0), pio(0x3c9, 1, 1, 63), pio(0x3c9, 1, 1, 0);
    vbe_set(5, 1); // 600 lines of 128 bytes are past the first 64 KiB
    mw8(0xa0000 + 600 * 128 - 0x10000 + 1, 0x80);
    SHOWS("vbe-4", 1024, 768), eq("vbe-4-color", PX(8, 600), 0x00ff00), eq("vbe-4-clear", PX(9, 600), 0), eq("vbe-4-low", PX(8, 88), 0);
    vbe_set(4, 0);
#undef PX
#undef SHOWS
}
static void test_vga_legacy(void) {
    // 16-bit index+data writes to sequencer (0x3c4), graphics (0x3ce), and CRTC (0x3d4/0x3b4)
    pio(0x3c4, 2, 1, 0x04 | 0x5a << 8);
    eq("vga-seq-idx-data", pio(0x3c4, 2, 0, 0), 0x04 | 0x5a << 8);
    pio(0x3ce, 2, 1, 0x06 | 0x0e << 8);
    eq("vga-gc-idx-data", pio(0x3ce, 2, 0, 0), 0x06 | 0x0e << 8);
    pio(0x3d4, 2, 1, 0x0f | 0x33 << 8);
    eq("vga-crtc-3d4", pio(0x3d4, 2, 0, 0), 0x0f | 0x33 << 8);
    pio(0x3b4, 2, 1, 0x0f | 0x77 << 8);
    eq("vga-crtc-3b4", pio(0x3d5, 1, 0, 0), 0x77);
    // Attribute flip-flop reset on 0x3da, index/data write, readback via 0x3c1, and retrace toggle
    u64 s0 = pio(0x3da, 1, 0, 0), s1 = pio(0x3da, 1, 0, 0);
    check("vga-3da-toggle", ((s0 ^ s1) & 9) == 9);
    pio(0x3c0, 1, 1, 0x10); // index 0x10
    pio(0x3c0, 1, 1, 0x41); // data
    eq("vga-attr-idx", pio(0x3c0, 1, 0, 0), 0x10);
    eq("vga-attr-data", pio(0x3c1, 1, 0, 0), 0x41);
    // Misc output (0x3c2 write / 0x3cc read) and input status 0 (0x3c2 read has bit 4 set)
    pio(0x3c2, 1, 1, 0x67);
    eq("vga-misc-read", pio(0x3cc, 1, 0, 0), 0x67);
    eq("vga-is0", pio(0x3c2, 1, 0, 0), 0x10);
    // DAC write index (0x3c8), 6-bit masking, and auto-increment via 0x3c9
    pio(0x3c8, 1, 1, 0x05);
    eq("vga-dac-wmode", pio(0x3c7, 1, 0, 0), 0);
    pio(0x3c9, 1, 1, 0x7f), pio(0x3c9, 1, 1, 0x12), pio(0x3c9, 1, 1, 0x34);
    pio(0x3c7, 1, 1, 0x05);
    eq("vga-dac-rmode", pio(0x3c7, 1, 0, 0), 3);
    eq("vga-dac-r", pio(0x3c9, 1, 0, 0), 0x3f);
    eq("vga-dac-g", pio(0x3c9, 1, 0, 0), 0x12);
    eq("vga-dac-b", pio(0x3c9, 1, 0, 0), 0x34);
    eq("vga-dac-next", pio(0x3c8, 1, 0, 0), 0x06);
}
static void test_ide(void) {
    char path[] = "build/dev_ide_XXXXXX";
    int fd = mkstemp(path);
    check("ide-temp", fd >= 0);
    if (fd < 0)
        return;
    u8 want[2048], got[2048];
    disk_pattern(want, sizeof want, 11);
    if (ftruncate(fd, IDE_SECTORS * 512ull) || pwrite(fd, want, sizeof want, IDE_LBA * 512) != (ssize_t)sizeof want)
        perror("ide disk");
    Q35 m = {.code = paths[0], .disk = path, .cd = paths[3], .vgabios = paths[0]};
    q35_init(&c, &m);
    eq("ide-id", pci_r(0, 0xf9, 0, 4), 0x71118086);
    eq("ide-class", pci_r(0, 0xf9, 8, 4), 0x01018001);
    eq("ide-no-ahci", pci_r(0, 0xfa, 0, 4), 0xffffffff);
    pci_w(0, 0xf9, 0x20, 4, 0xc000), pci_w(0, 0xf9, 4, 2, 5);
    // a reset shows which drive this is; the slave is absent
    pio(0x3f6, 1, 1, 4), eq("ide-reset-busy", pio(0x3f6, 1, 0, 0), 0x80), pio(0x3f6, 1, 1, 0);
    eq("ide-sig-disk", pio(0x1f4, 2, 0, 0) & 0xff, 0), eq("ide-ready", pio(0x1f7, 1, 0, 0), 0x50);
    pio(0x376, 1, 1, 4), pio(0x376, 1, 1, 0);
    eq("ide-sig-cd", pio(0x174, 1, 0, 0) | pio(0x175, 1, 0, 0) << 8, 0xeb14);
    eq("ide-registers-word", pio(0x174, 2, 0, 0), 0xeb14); // two registers in one access
    pio(0x172, 2, 1, 0x3412), eq("ide-registers-word-write", pio(0x172, 1, 0, 0) | pio(0x173, 1, 0, 0) << 8, 0x3412);
    eq("ide-registers-word-end", pio(0x177, 2, 0, 0) >> 8, 0xff);
    pio(0x1f6, 1, 1, 0xf0), eq("ide-no-slave", pio(0x1f7, 1, 0, 0), 0);
    // identify
    u16 id[256];
    ide_go(0x1f0, 0xec, 0, 0, 0);
    for (int k = 0; k < 256; k++)
        id[k] = pio(0x1f0, 2, 0, 0);
    eq("ide-identify-size", id[60] | id[61] << 16, IDE_SECTORS), eq("ide-identify-udma", id[88] & 0xff, 7);
    eq("ide-identify-end", pio(0x1f7, 1, 0, 0), 0x50);
    ide_go(0x170, 0xec, 0, 0, 0);
    eq("ide-identify-cd-refused", pio(0x177, 1, 0, 0), 0x51);
    // PIO read, 32 bits at a time, and by cylinder, head and sector
    ide_go(0x1f0, 0x20, 0, 4, IDE_LBA);
    for (int k = 0; k < 2048; k += 4) {
        u32 v = pio(0x1f0, 4, 0, 0);
        memcpy(got + k, &v, 4);
    }
    check("ide-pio-read", !memcmp(got, want, 2048));
    eq("ide-pio-read-end", pio(0x1f7, 1, 0, 0), 0x50);
    pio(0x1f6, 1, 1, 0xa0 | IDE_LBA / 63 % 16), pio(0x1f2, 1, 1, 1), pio(0x1f3, 1, 1, IDE_LBA % 63 + 1);
    pio(0x1f4, 1, 1, IDE_LBA / 1008), pio(0x1f5, 1, 1, 0), pio(0x1f7, 1, 1, 0x20);
    eq("ide-chs-read", pio(0x1f0, 2, 0, 0), want[0] | want[1] << 8);
    pio(0x1f6, 1, 1, 0xa0), pio(0x1f2, 1, 1, 1), pio(0x1f3, 1, 1, 0), pio(0x1f4, 1, 1, 1), pio(0x1f7, 1, 1, 0x20);
    eq("ide-chs-sector-0", pio(0x1f7, 1, 0, 0), 0x51), eq("ide-chs-sector-0-error", pio(0x1f1, 1, 0, 0), 0x10);
    // PIO write: on the image once the block is in
    ide_go(0x1f0, 0x30, 0, 2, 8);
    for (int k = 0; k < 1024; k += 2)
        pio(0x1f0, 2, 1, want[k] | want[k + 1] << 8);
    eq("ide-pio-write-end", pio(0x1f7, 1, 0, 0), 0x50);
    check("ide-pio-write", pread(fd, got, 1024, 8 * 512) == 1024 && !memcmp(got, want, 1024));
    // DMA read into two pieces, the bus master started after the command
    u32 t[4] = {0x210000, 1000, 0x220000, 0x80000000 | 1048};
    memcpy(ram + 0x200000, t, 16);
    pio(0xc004, 4, 1, 0x200000), pio(0xc002, 1, 1, 6), pio(0xc000, 1, 1, 8);
    ide_go(0x1f0, 0xc8, 0, 4, IDE_LBA);
    eq("ide-dma-waits", pio(0xc002, 1, 0, 0) & 7, 0);
    pio(0xc000, 1, 1, 9);
    eq("ide-dma-status", pio(0xc002, 1, 0, 0) & 7, 4);
    check("ide-dma-read", !memcmp(ram + 0x210000, want, 1000) && !memcmp(ram + 0x220000, want + 1000, 1048));
    eq("ide-dma-end", pio(0x1f7, 1, 0, 0), 0x50);
    pio(0xc002, 1, 1, 4), eq("ide-dma-ack", pio(0xc002, 1, 0, 0) & 7, 0), pio(0xc000, 1, 1, 0);
    // the old interrupt cleared and the next transfer started in one write; the table's address in two halves
    pio(0xc004, 4, 1, 0), pio(0xc002, 4, 1, 6), pio(0xc006, 2, 1, 0x20);
    ide_go(0x1f0, 0xc8, 0, 4, IDE_LBA), memset(ram + 0x210000, 0, 1000);
    pio(0xc000, 4, 1, 0x00060009);
    eq("ide-dma-one-write", pio(0xc002, 1, 0, 0) & 7, 4), check("ide-dma-one-write-data", !memcmp(ram + 0x210000, want, 1000));
    pio(0xc002, 1, 1, 6), pio(0xc000, 1, 1, 0);
    pio(0xc002, 4, 1, 0x12340000), eq("ide-dma-table-half", pio(0xc004, 4, 0, 0), 0x201234), pio(0xc004, 4, 1, 0x200000);
    // DMA write, started before the command, 48-bit
    pio(0xc000, 1, 1, 1);
    pio(0x1f6, 1, 1, 0x40);
    for (int k = 2; k < 6; k++)
        pio(0x1f0 + k, 1, 1, 0), pio(0x1f0 + k, 1, 1, k == 2 ? 4 : k == 3 ? 40 : 0);
    pio(0x1f7, 1, 1, 0x35);
    eq("ide-dma-write-end", pio(0x1f7, 1, 0, 0), 0x50);
    check("ide-dma-write", pread(fd, got, 2048, 40 * 512) == 2048 && !memcmp(got, want, 2048));
    pio(0xc000, 1, 1, 0), pio(0xc002, 1, 1, 6);
    // a table shorter than the command, and sectors past the end
    t[1] = 0x80000000 | 512, memcpy(ram + 0x200000, t, 16);
    ide_go(0x1f0, 0xc8, 0, 4, IDE_LBA), pio(0xc000, 1, 1, 9);
    eq("ide-dma-short", pio(0xc002, 1, 0, 0) & 3, 2), eq("ide-dma-short-status", pio(0x1f7, 1, 0, 0) & 1, 1);
    pio(0xc000, 1, 1, 0), pio(0xc002, 1, 1, 6);
    ide_go(0x1f0, 0x20, 0, 2, IDE_SECTORS - 1);
    eq("ide-past-end", pio(0x1f7, 1, 0, 0), 0x51), eq("ide-past-end-error", pio(0x1f1, 1, 0, 0), 0x10);
    // packets: an unknown one, then its sense, then a read in blocks of 1024
    u8 bad[12] = {0xff}, sense[12] = {3, 0, 0, 0, 18}, rd10[12] = {0x28, 0, 0, 0, 0, 1, 0, 0, 1};
    ide_pkt(0, 0, bad);
    eq("ide-cd-unknown", pio(0x177, 1, 0, 0), 0x51);
    ide_pkt(0, 0xfffe, sense);
    eq("ide-cd-sense-len", pio(0x174, 1, 0, 0), 18);
    for (int k = 0; k < 18; k += 2)
        pio(0x170, 2, 0, 0);
    eq("ide-cd-sense-end", pio(0x172, 1, 0, 0), 3);
    ide_pkt(0, 1024, rd10);
    int blocks = 0, k = 0;
    while (pio(0x177, 1, 0, 0) & 8 && blocks++ < 9)
        for (int e = k + (int)(pio(0x174, 1, 0, 0) | pio(0x175, 1, 0, 0) << 8); k < e && k < 2048; k += 2) {
            u16 v = pio(0x170, 2, 0, 0);
            memcpy(got + k, &v, 2);
        }
    eq("ide-cd-blocks", blocks, 2);
    check("ide-cd-read", pread(cd_fd, want, 2048, 2048) == 2048 && !memcmp(got, want, 2048));
    // the same by DMA on the second channel
    t[0] = 0x230000, t[1] = 0x80000000 | 2048, memcpy(ram + 0x200000, t, 8);
    pio(0xc00c, 4, 1, 0x200000);
    ide_pkt(1, 0, rd10), pio(0xc008, 1, 1, 9);
    eq("ide-cd-dma-status", pio(0xc00a, 1, 0, 0) & 7, 4);
    check("ide-cd-dma-read", !memcmp(ram + 0x230000, want, 2048));
    close(fd), unlink(path);
}

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int held, release;
} lock_hold = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0};

static void *hold_pc_lock(void *arg) {
    (void)arg;
    pc_lock();
    pthread_mutex_lock(&lock_hold.mu);
    lock_hold.held = 1;
    pthread_cond_signal(&lock_hold.cv);
    while (!lock_hold.release)
        pthread_cond_wait(&lock_hold.cv, &lock_hold.mu);
    pthread_mutex_unlock(&lock_hold.mu);
    pc_unlock();
    return NULL;
}

static void test_q35_mmio_fast(void) {
    check("q35-fast-wired", c.mmio_fast == q35_mmio_fast);
    u64 v = 0;

    // Enable ECAM at Q35_ECAM (Host bridge PCIEXBAR at 0x60)
    pci_w(0, 0x00, 0x60, 4, Q35_ECAM | 1);
    check("q35-fast-ecam-rd", q35_mmio_fast(&c, Q35_ECAM, &v, 4, 0) && v == 0x29c08086);
    check("q35-fast-ecam-nic", q35_mmio_fast(&c, Q35_ECAM + (3 << 15), &v, 4, 0) && v == 0x10d38086);
    check("q35-fast-ecam-unaligned-span-miss", !q35_mmio_fast(&c, Q35_ECAM + 2, &v, 4, 0));
    v = 0;
    check("q35-fast-ecam-wr-miss", !q35_mmio_fast(&c, Q35_ECAM + 4, &v, 2, 1));

    // AHCI BAR5 at 0xfe010000 (dev 0x1f fn 2 -> devfn 0xfa)
    u32 ahci_bar = 0xfe010000u;
    pci_w(0, 0xfa, 0x24, 4, ahci_bar);
    pci_w(0, 0xfa, 0x04, 2, 6);
    check("q35-fast-ahci-vs", q35_mmio_fast(&c, ahci_bar + 0x10, &v, 4, 0) && v == 0x10300);
    check("q35-fast-ahci-unaligned", q35_mmio_fast(&c, ahci_bar + 0x11, &v, 1, 0) && (v & 0xff) == 0x03);
    check("q35-fast-ahci-span-rd-miss", !q35_mmio_fast(&c, ahci_bar + 0x02, &v, 4, 0));
    v = 0x4000;
    check("q35-fast-ahci-clb-wr", q35_mmio_fast(&c, ahci_bar + 0x100, &v, 4, 1));
    check("q35-fast-ahci-clb-rd", q35_mmio_fast(&c, ahci_bar + 0x100, &v, 4, 0) && v == 0x4000);
    v = 0x55;
    check("q35-fast-ahci-sact-wr", q35_mmio_fast(&c, ahci_bar + 0x134, &v, 4, 1));
    check("q35-fast-ahci-sact-rd", q35_mmio_fast(&c, ahci_bar + 0x134, &v, 4, 0) && v == 0x55);
    v = 0;
    check("q35-fast-ahci-serr-wr", q35_mmio_fast(&c, ahci_bar + 0x130, &v, 4, 1));
    // Interrupt/DMA/reset AHCI writes and unaligned spanning writes must take slow path and leave state untouched
    v = 0x80000002u;
    check("q35-fast-ahci-ghc-miss", !q35_mmio_fast(&c, ahci_bar + 0x04, &v, 4, 1));
    check("q35-fast-ahci-ghc-intact", q35_mmio_fast(&c, ahci_bar + 0x04, &v, 4, 0) && v == 0x80000000u);
    v = 1;
    check("q35-fast-ahci-is-miss", !q35_mmio_fast(&c, ahci_bar + 0x08, &v, 4, 1));
    check("q35-fast-ahci-pxis-miss", !q35_mmio_fast(&c, ahci_bar + 0x110, &v, 4, 1));
    v = 0x1234;
    check("q35-fast-ahci-pxie-miss", !q35_mmio_fast(&c, ahci_bar + 0x114, &v, 4, 1));
    check("q35-fast-ahci-pxie-intact", q35_mmio_fast(&c, ahci_bar + 0x114, &v, 4, 0) && v == 0);
    v = 1;
    check("q35-fast-ahci-ci-miss", !q35_mmio_fast(&c, ahci_bar + 0x138, &v, 4, 1));
    check("q35-fast-ahci-ci-intact", q35_mmio_fast(&c, ahci_bar + 0x138, &v, 4, 0) && v == 0);
    check("q35-fast-ahci-cmd-miss", !q35_mmio_fast(&c, ahci_bar + 0x118, &v, 4, 1));
    check("q35-fast-ahci-sctl-miss", !q35_mmio_fast(&c, ahci_bar + 0x12c, &v, 4, 1));
    check("q35-fast-ahci-span-wr-miss", !q35_mmio_fast(&c, ahci_bar + 0x136, &v, 4, 1));
    check("q35-fast-ahci-8b-span-ci-miss", !q35_mmio_fast(&c, ahci_bar + 0x134, &v, 8, 1));

    // e1000e NIC BAR0 at 0xfe020000, BAR3 at 0xfe040000 (dev 3 fn 0 -> devfn 0x18; real NIC logic tested in check_net)
    u32 nic0 = 0xfe020000u, nic3 = 0xfe040000u;
    pci_w(0, 0x18, 0x10, 4, nic0);
    pci_w(0, 0x18, 0x1c, 4, nic3);
    pci_w(0, 0x18, 0x04, 2, 6);
    net_fast_hits = 0;
    check("q35-fast-nic-bar0", q35_mmio_fast(&c, nic0 + 0x08, &v, 4, 0) && v == 0x5a5a0000u && net_fast_hits == 1);
    check("q35-fast-nic-bar3", q35_mmio_fast(&c, nic3 + 0x00, &v, 4, 0) && v == 0x5a5a0003u && net_fast_hits == 2);

    // Bochs VGA BAR2 at 0xfe050000 (dev 1 fn 0 -> devfn 0x08)
    u32 vga2 = 0xfe050000u;
    pci_w(0, 0x08, 0x18, 4, vga2);
    pci_w(0, 0x08, 0x04, 2, 2);
    check("q35-fast-vga-magic", q35_mmio_fast(&c, vga2 + 0x600, &v, 4, 0) && v == 0x53464450u);
    check("q35-fast-vga-vbe-miss", !q35_mmio_fast(&c, vga2 + 0x500, &v, 2, 0));
    check("q35-fast-vga-vbe-hi-miss", !q35_mmio_fast(&c, vga2 + 0x51e, &v, 2, 0));
    v = 0xdeadbeefu;
    check("q35-fast-vga-changes-miss", !q35_mmio_fast(&c, vga2 + 0x624, &v, 4, 0) && v == 0xdeadbeefu);
    check("q35-fast-vga-span-miss", !q35_mmio_fast(&c, vga2 + 0x602, &v, 4, 0));
    v = 1;
    check("q35-fast-vga-wr-miss", !q35_mmio_fast(&c, vga2 + 0x604, &v, 4, 1));

    // IOAPIC: IOREGSEL write and IOWIN read are fast; IOWIN write and EOIR write take slow path
    v = 1;
    check("q35-fast-ioapic-sel", q35_mmio_fast(&c, 0xfec00000, &v, 4, 1));
    check("q35-fast-ioapic-ver", q35_mmio_fast(&c, 0xfec00010, &v, 4, 0) && v == 0x170020);
    v = 0x10;
    check("q35-fast-ioapic-sel-rte", q35_mmio_fast(&c, 0xfec00000, &v, 4, 1));
    v = 0x41;
    check("q35-fast-ioapic-iowin-wr-miss", !q35_mmio_fast(&c, 0xfec00010, &v, 4, 1));
    v = 0x41;
    check("q35-fast-ioapic-eoir-wr-miss", !q35_mmio_fast(&c, 0xfec00040, &v, 4, 1));
    check("q35-fast-ioapic-span-miss", !q35_mmio_fast(&c, 0xfec00002, &v, 4, 0));

    // Contention: when dev_mu is held by another thread, Q35 fast MMIO misses immediately while LAPIC still hits.
    pthread_t th;
    lock_hold.held = lock_hold.release = 0;
    check("q35-fast-lock-thread", pthread_create(&th, NULL, hold_pc_lock, NULL) == 0);
    pthread_mutex_lock(&lock_hold.mu);
    while (!lock_hold.held)
        pthread_cond_wait(&lock_hold.cv, &lock_hold.mu);
    pthread_mutex_unlock(&lock_hold.mu);
    check("q35-fast-contended-miss", !q35_mmio_fast(&c, ahci_bar + 0x10, &v, 4, 0));
    check("q35-fast-lapic-unblocked", q35_mmio_fast(&c, 0xfee00030, &v, 4, 0) && v == 0x50014);
    pthread_mutex_lock(&lock_hold.mu);
    lock_hold.release = 1;
    pthread_cond_signal(&lock_hold.cv);
    pthread_mutex_unlock(&lock_hold.mu);
    pthread_join(th, NULL);
}


static u32 batt_rd(u32 off) { return (u32)c.io(&c, BATTERY_IO_BASE + off, 4, 0, 0); }
static int batt_race_stop;
static void *batt_writer_thread(void *arg) {
    (void)arg;
    BatteryHost a = {.present = 1, .ac_online = 0, .charging = 0, .current_cap = 73, .max_cap = 100, .time_to_empty = 120, .time_to_full = -1};
    BatteryHost b = {.present = 1, .ac_online = 0, .charging = 0, .current_cap = 73, .max_cap = 100, .time_to_empty = -1, .time_to_full = -1};
    for (int i = 0; !__atomic_load_n(&batt_race_stop, __ATOMIC_RELAXED); i++)
        battery_test_set((i & 1) ? &a : &b);
    return NULL;
}
static int rtc_get(u64 r) {
    u64 v;
    pc_io(&c, 0x70, 1, 1, &r), pc_io(&c, 0x71, 1, 0, &v);
    return (int)(v >> 4 & 15) * 10 + (int)(v & 15);
}
static int rtc_minutes(void) { // the clock chip's time of day; again if the hour passes in between
    int h, m;
    do
        h = rtc_get(4), m = rtc_get(2);
    while (rtc_get(4) != h);
    return h * 60 + m;
}
static void test_rtc_local(void) { // UTC, or for Windows XP the Mac's local time
    char *tz = getenv("TZ"), *old = tz ? strdup(tz) : 0;
    setenv("TZ", "TEST-5:30", 1), tzset(); // east of UTC
    int utc = rtc_minutes();
    pc_rtc_local = 1;
    int local = rtc_minutes();
    pc_rtc_local = 0;
    int d = (local - utc + 1440) % 1440;
    check("rtc-local", d == 330 || d == 331); // a minute may pass in between
    old ? setenv("TZ", old, 1) : unsetenv("TZ"), tzset(), free(old);
}
static void test_battery(void) {
    unsetenv("SF_BATTERY");
    check("batt-default-on", battery_enabled());
    battery_init();

    // Desktop Mac: no battery present (_STA = 0), AC online (_PSR = 1).
    BatteryHost desk = {.present = 0, .ac_online = 1, .time_to_empty = -1, .time_to_full = -1};
    battery_test_set(&desk);
    eq("batt-desk-pres", batt_rd(BATT_REG_PRES), BATT_PRES_AC);
    eq("batt-desk-stat", batt_rd(BATT_REG_STAT), 0);
    eq("batt-desk-rcap", batt_rd(BATT_REG_RCAP), 0);
    eq("batt-desk-fcap", batt_rd(BATT_REG_FCAP), 0);
    eq("batt-desk-dcap", batt_rd(BATT_REG_DCAP), 0);
    eq("batt-desk-rate", batt_rd(BATT_REG_RATE), 0);
    eq("batt-desk-volt", batt_rd(BATT_REG_VOLT), 0);
    eq("batt-desk-dvlt", batt_rd(BATT_REG_DVLT), 0);

    // Laptop discharging at 73% with 120 minutes remaining.
    BatteryHost dis = {.present = 1, .ac_online = 0, .charging = 0, .current_cap = 73, .max_cap = 100, .time_to_empty = 120, .time_to_full = -1};
    battery_test_set(&dis);
    eq("batt-dis-pres", batt_rd(BATT_REG_PRES), BATT_PRES_BATTERY);
    eq("batt-dis-stat", batt_rd(BATT_REG_STAT), BATT_STAT_DISCHRG);
    eq("batt-dis-rcap", batt_rd(BATT_REG_RCAP), 36500);
    eq("batt-dis-fcap", batt_rd(BATT_REG_FCAP), 50000);
    eq("batt-dis-dcap", batt_rd(BATT_REG_DCAP), 50000);
    eq("batt-dis-rate", batt_rd(BATT_REG_RATE), 18250);
    eq("batt-dis-volt", batt_rd(BATT_REG_VOLT), 11400);
    eq("batt-dis-dvlt", batt_rd(BATT_REG_DVLT), 11400);

    // Partial reads and ignored writes.
    eq("batt-byte-read", c.io(&c, BATTERY_IO_BASE + BATT_REG_RCAP + 1, 1, 0, 0), (36500u >> 8) & 0xffu);
    eq("batt-word-read", c.io(&c, BATTERY_IO_BASE + BATT_REG_RCAP, 2, 0, 0), 36500u & 0xffffu);
    c.io(&c, BATTERY_IO_BASE + BATT_REG_RCAP, 4, 1, 0x12345678u);
    eq("batt-write-ignored", batt_rd(BATT_REG_RCAP), 36500);

    // Critical discharging (<= 5%).
    BatteryHost crit = {.present = 1, .ac_online = 0, .charging = 0, .current_cap = 4, .max_cap = 100, .time_to_empty = 10, .time_to_full = -1};
    battery_test_set(&crit);
    eq("batt-crit-stat", batt_rd(BATT_REG_STAT), BATT_STAT_DISCHRG | BATT_STAT_CRITICAL);
    eq("batt-crit-rcap", batt_rd(BATT_REG_RCAP), 2000);
    eq("batt-crit-rate", batt_rd(BATT_REG_RATE), 12000);

    // Discharging with unknown time remaining.
    BatteryHost unk = {.present = 1, .ac_online = 0, .charging = 0, .current_cap = 50, .max_cap = 100, .time_to_empty = -1, .time_to_full = -1};
    battery_test_set(&unk);
    eq("batt-unk-stat", batt_rd(BATT_REG_STAT), BATT_STAT_DISCHRG);
    eq("batt-unk-rate", batt_rd(BATT_REG_RATE), BATT_UNKNOWN);

    // Charging with known time to full (60% -> 100% in 40 min = 20000 mWh * 60 / 40 = 30000 mW).
    BatteryHost chg = {.present = 1, .ac_online = 1, .charging = 1, .current_cap = 60, .max_cap = 100, .time_to_empty = -1, .time_to_full = 40};
    battery_test_set(&chg);
    eq("batt-chg-pres", batt_rd(BATT_REG_PRES), BATT_PRES_BATTERY | BATT_PRES_AC);
    eq("batt-chg-stat", batt_rd(BATT_REG_STAT), BATT_STAT_CHARGE);
    eq("batt-chg-rcap", batt_rd(BATT_REG_RCAP), 30000);
    eq("batt-chg-rate", batt_rd(BATT_REG_RATE), 30000);

    // Charging with unknown time to full reports rate 0.
    BatteryHost chg_unk = {.present = 1, .ac_online = 1, .charging = 1, .current_cap = 60, .max_cap = 100, .time_to_empty = -1, .time_to_full = -1};
    battery_test_set(&chg_unk);
    eq("batt-chg-unk-rate", batt_rd(BATT_REG_RATE), 0);

    // Full on AC: neither charging nor discharging.
    BatteryHost full = {.present = 1, .ac_online = 1, .charging = 0, .current_cap = 100, .max_cap = 100, .time_to_empty = -1, .time_to_full = -1};
    battery_test_set(&full);
    eq("batt-full-pres", batt_rd(BATT_REG_PRES), BATT_PRES_BATTERY | BATT_PRES_AC);
    eq("batt-full-stat", batt_rd(BATT_REG_STAT), 0);
    eq("batt-full-rcap", batt_rd(BATT_REG_RCAP), 50000);
    eq("batt-full-rate", batt_rd(BATT_REG_RATE), 0);

    // Raw capacity (> 100) passed through directly.
    BatteryHost raw = {.present = 1, .ac_online = 0, .charging = 0, .current_cap = 4500, .max_cap = 6000, .time_to_empty = 150, .time_to_full = -1};
    battery_test_set(&raw);
    eq("batt-raw-rcap", batt_rd(BATT_REG_RCAP), 4500);
    eq("batt-raw-fcap", batt_rd(BATT_REG_FCAP), 6000);
    eq("batt-raw-dcap", batt_rd(BATT_REG_DCAP), 6000);
    eq("batt-raw-rate", batt_rd(BATT_REG_RATE), 1800);

    // Concurrent 32-bit and 16-bit reads must never observe a torn intra-register value.
    battery_test_set(&dis);
    __atomic_store_n(&batt_race_stop, 0, __ATOMIC_RELAXED);
    pthread_t wth;
    check("batt-race-thread", pthread_create(&wth, NULL, batt_writer_thread, NULL) == 0);
    int torn = 0;
    for (int i = 0; i < 50000; i++) {
        u64 rv = 0;
        if (!battery_io(BATTERY_IO_BASE + BATT_REG_RATE, 4, 0, &rv) ||
            (rv != 18250u && rv != BATT_UNKNOWN))
            torn++;
        if (!battery_io(BATTERY_IO_BASE + BATT_REG_RATE, 2, 0, &rv) ||
            (rv != (18250u & 0xffffu) && rv != 0xffffu))
            torn++;
    }
    __atomic_store_n(&batt_race_stop, 1, __ATOMIC_RELAXED);
    pthread_join(wth, NULL);
    check("batt-no-tear", torn == 0);

    // Off switch hides the port range.
    setenv("SF_BATTERY", "0", 1);
    check("batt-off-env", !battery_enabled());
    battery_init();
    eq("batt-off-io", c.io(&c, BATTERY_IO_BASE, 4, 0, 0), ~0ull);
    unsetenv("SF_BATTERY");
    battery_init();
    battery_test_clear();
}

static void test_gop_fit(void) {
    char *old_disp = getenv("SF_DISPLAY") ? strdup(getenv("SF_DISPLAY")) : NULL;
    char *old_fit = getenv("SF_GOP_FIT") ? strdup(getenv("SF_GOP_FIT")) : NULL;
    // SF_DISPLAY sets the boot EDID size; SF_GOP_FIT=1 caps VBE VRAM (reg 10) to fit it.
    setenv("SF_DISPLAY", "1440x900", 1);
    setenv("SF_GOP_FIT", "1", 1);
    pc_power_on();
    q35_reset();
    pci_w(0, 0x08, 0x10, 4, 0xf0000000);
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    u8 e[128];
    for (int i = 0; i < 128; i++)
        e[i] = mr8(0xfc000000 + i);
    eq("gop-fit-1440-edid-w", e[56] | (e[58] >> 4) << 8, 1440);
    eq("gop-fit-1440-edid-h", e[59] | (e[61] >> 4) << 8, 900);
    eq("gop-fit-1440-vram", mr16(0xfc000514), 80); // ceil(1440*900*4 / 65536)
    io_out(0x1ce, 2, 10);
    eq("gop-fit-1440-vram-io", io_in(0x1cf, 2), 80);
    // Invalid SF_DISPLAY is ignored (keeps prior 1440x900).
    setenv("SF_DISPLAY", "+1920x1080", 1);
    q35_reset();
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    eq("gop-fit-invalid-keeps-w", mr16(0xfc000514), 80);
    // SF_DISPLAY is read on the first reset only: a guest reboot keeps the window's live size.
    setenv("SF_DISPLAY", "1280x800", 1);
    q35_reset();
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    eq("gop-fit-reboot-keeps-size", mr16(0xfc000514), 80);
    q35_native(1280, 800, 100); // the window was resized
    q35_reset();           // then the guest rebooted
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    eq("gop-fit-1280-vram", mr16(0xfc000514), 63); // ceil(1280*800*4 / 65536)
    for (int i = 0; i < 128; i++)
        e[i] = mr8(0xfc000000 + i);
    eq("gop-fit-1280-edid-w", e[56] | (e[58] >> 4) << 8, 1280);
    // SF_GOP_FIT=0 restores full 64 MiB VRAM.
    setenv("SF_GOP_FIT", "0", 1);
    q35_reset();
    pci_w(0, 0x08, 0x18, 4, 0xfc000000);
    pci_w(0, 0x08, 4, 2, 0x0006);
    eq("gop-fit-off-vram", mr16(0xfc000514), Q35_FB >> 16);
    if (old_disp) setenv("SF_DISPLAY", old_disp, 1), free(old_disp);
    else unsetenv("SF_DISPLAY");
    if (old_fit) setenv("SF_GOP_FIT", old_fit, 1), free(old_fit);
    else unsetenv("SF_GOP_FIT");
}

int main(int argc, char **argv) {
    linux_devices = argc == 2 && !strcmp(argv[1], "--linux");
    ram = mmap(0, 0x100000000ull + HIGH_RAM, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (ram == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    memset(&c, 0, sizeof c);
    c.ram = ram, c.ramsize = LOW_RAM, c.id = 0;
    cpus[0] = &c;
    ncpu = 1;
    atexit(cleanup);

    make_temp(0, "code", 0);
    make_temp(1, "vars", 0);
    make_temp(2, "disk", &disk_fd);
    make_temp(3, "cd", &cd_fd);
    make_temp(4, "disk2", &disk2_fd);
    make_temp(5, "disk3", &disk3_fd);
    int fd = open(paths[0], O_RDWR);
    if (fd < 0 || ftruncate(fd, 16384))
        perror("code"), exit(2);
    close(fd);
    fd = open(paths[1], O_RDWR);
    if (fd < 0 || ftruncate(fd, 16384))
        perror("vars"), exit(2);
    close(fd);
    if (ftruncate(disk_fd, DISK_SECTORS * 512ull))
        perror("disk"), exit(2);
    if (ftruncate(disk2_fd, DISK2_SECTORS * 512ull))
        perror("disk2"), exit(2);
    if (ftruncate(disk3_fd, DISK3_SECTORS * 512ull))
        perror("disk3"), exit(2);
    u8 cd[CD_BLOCKS * 2048];
    for (int k = 0; k < (int)sizeof cd; k++)
        cd[k] = (u8)(k * 29 + 7);
    // Minimal El Torito sector chain. Only the bytes needed for discovery,
    // not a runnable firmware image. EFI platform, no emulation, four sectors.
    u8 *boot = cd + 17 * 2048, *cat = cd + 23 * 2048;
    memset(boot, 0, 2048);
    memcpy(boot, "\0CD001\1EL TORITO SPECIFICATION", 30);
    put32le(boot + 71, 23);
    memset(cat, 0, 2048);
    cat[0] = 1, cat[1] = 0xef, cat[30] = 0x55, cat[31] = 0xaa;
    u16 sum = -(get16le(cat) + get16le(cat + 30));
    memcpy(cat + 28, &sum, 2);
    cat[32] = 0x88, cat[38] = 4;
    put32le(cat + 40, 37);
    memcpy(cd + 37 * 2048 + 510, "\x55\xaa", 2);
    if (pwrite(cd_fd, cd, sizeof cd, 0) != (ssize_t)sizeof cd)
        perror("cd"), exit(2);
    u8 tmp[2048];
    disk_pattern(tmp, sizeof tmp, 11);
    if (pwrite(disk_fd, tmp, sizeof tmp, READ_LBA * 512) != (ssize_t)sizeof tmp)
        perror("disk"), exit(2);

    pc_init(&c);
    unsetenv("SF_TABLET");
    unsetenv("CD2"); unsetenv("CD3"); unsetenv("CD4");
    setenv("XHCI", "1", 1); // the controller is present in this harness
    setenv("DISK2", paths[4], 1); // DISK2 through the environment (as scripts and the app pass it); DISK3 through the struct, as -3 sets it
    test_legacy_follows();
    Q35 m = {.code = paths[0], .vars = paths[1], .disk = paths[2], .cd = paths[3], .disk3 = paths[5], .high = HIGH_RAM, .audio = linux_devices, .net = linux_devices};
    q35_init(&c, &m);
    unsetenv("DISK2");

    test_pci();
    test_vga();
    test_fw_cfg();
    test_acpi();
    test_rtc_local();
    test_battery();
    test_ahci();
    test_extra_disks();
    test_ahci_flush();
    test_ahci_flush_quit();
    test_ahci_errors();
    test_ahci_msi();
    test_xhci();
    test_ps2();
    test_steer();
    test_exact();
    test_disp_hz();
    test_hpet();
    test_apic_timer();
    test_apic_tpr_eoi();
    test_apic_ipi();
    test_hyperv();
    test_ioapic();
    test_pit_pic();
    test_pit_ext();
    test_pic();
    test_serial_monitor();
    test_serial_duplex();
    test_serial_tty();
    test_serial_threaded();
    test_serial_reset_during_write();
    test_serial_line_change_in_flight();
    test_serial_loopback_during_read();
    test_serial_reset_during_line_apply();
    test_serial_write_dirty_after_reset();
    test_rtc_pm_serial();
    test_pc_snap(0);
    test_pc_snap(1);
    test_pc_snap_old();
    test_pc_snap_hostile();
    test_snapshot();
    test_snapshot_hostile();
    test_ahci_fuzz();
    test_old_devices();
    test_q35_mmio_fast();
    test_optical_drives();
    test_ide();
    test_legacy_vbe();
    test_vga_legacy();
    test_vars_create();
    test_gop_fit();
    test_uhci_no_record();

    if (fails) {
        fprintf(stderr, "DEV FAIL %d/%d checks failed, %d known bugs, %d fixed\n", fails, checks, knowns, fixed);
        return 1;
    }
    printf("DEV OK %d checks, %d known bugs, %d known fixed\n", checks, knowns, fixed);
    return 0;
}
