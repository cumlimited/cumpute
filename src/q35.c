// SPDX-License-Identifier: GPL-3.0-only
// A small Q35-style machine around pc.c: PCI with ECAM, firmware flash, fw_cfg, AHCI with a disk and a CD drive, a
// Bochs-compatible display, and a PS/2 keyboard and mouse. Everything runs on the CPU's thread except the q35_key,
// q35_mouse, the CD controls and q35_screen calls.
#include "q35.h"
#include "acpi.h"
#include "battery.h"
#include "guest.h"
#include <sys/file.h>
#include "hda.h"
#include "net.h"
#include "xhci.h"
#include "vgpu.h"
#include "uhci.h"
#include "usb.h"
#include "gpu.h"
#include "render.h"
#include "../drv/sfgpu.h"
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static CPU *cpu;
static int log_; // Q35_LOG: 1 what is unusual, 2 every command
#define LOG(l, ...) do { if (log_ >= (l)) fprintf(stderr, "q35: " __VA_ARGS__); } while (0)
static u32 get32(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 get64(const void *p) { u64 v; memcpy(&v, p, 8); return v; }
static void put16(void *p, u32 v) { memcpy(p, &v, 2); }
static void put32(void *p, u32 v) { memcpy(p, &v, 4); }
static void put64(void *p, u64 v) { memcpy(p, &v, 8); }

static u64 mem_end(CPU *c, u64 pa) {
    if (pa < c->ramsize)
        return c->ramsize;
    if (pa - (1ull << 32) < c->hi_size)
        return (1ull << 32) + c->hi_size;
    if (pa - c->rom_pa < c->rom_size)
        return c->rom_pa + c->rom_size;
    if (pa - c->fb_pa < c->fb_size)
        return c->fb_pa + c->fb_size;
    return 0;
}
/* DMA, both ways; memory that is not there reads as ones. */
static void dma(u64 pa, void *b, u64 n, int to_guest) {
    while (n) {
        u64 k = 4096 - (pa & 4095);
        if (k > n)
            k = n;
        u64 end = mem_end(cpu, pa);
        if (end) {
            if (end - pa < k)
                k = end - pa;
            if (to_guest) {
                ram_write(cpu, pa, b, k);
            } else
                memcpy(b, cpu->ram + pa, k);
        } else if (!to_guest)
            memset(b, 0xff, k);
        pa += k, b = (u8 *)b + k, n -= k;
    }
}

/* ---- PCI ---- */
typedef struct {
    u8 dev, fn, present, c[256], w[256]; // configuration space and its writable bits
    u32 barsz[6];
    void (*moved)(void);
} Pci;
enum { HOST, VGA, LPC, SATA, GPU, HDA, NIC, XHCI, VGPU, IDE, UHCI, UHCI2, NPCI };
static Pci pd[NPCI];
static int audio, graphics, network, usb, usb1, vgpu_on;
static int legacy; // started from a legacy BIOS
static _Atomic int window_route; // 0 automatic, 1 tablet, -1 PS/2
static u32 cf8;
static void pci_init(Pci *p, int dev, int fn, u32 id, u32 cls, int rev) {
    p->dev = dev, p->fn = fn, p->present = 1;
    put32(p->c, id);
    put32(p->c + 8, cls << 8 | rev);
    put32(p->c + 0x2c, 0x11001af4);
    put16(p->w + 4, 0x0507);
    p->w[0x3c] = p->w[0x0c] = 0xff;
}
static void pci_bar(Pci *p, int k, u32 size, u32 flags) {
    p->barsz[k] = size;
    put32(p->c + 0x10 + k * 4, flags);
    put32(p->w + 0x10 + k * 4, ~(size - 1));
}
static void pci_msi(Pci *p) {
    p->c[0x3d] = 1;
    p->c[6] = 0x10, p->c[0x34] = 0x80; // MSI, 64-bit
    p->c[0x80] = 5, p->c[0x82] = 0x80;
    p->w[0x82] = 0x01, put32(p->w + 0x84, ~3u), put32(p->w + 0x88, ~0u), put16(p->w + 0x8c, 0xffff);
}
static Pci *pci_at(int bus, int devfn) {
    for (int k = 0; !bus && k < NPCI; k++)
        if (pd[k].present && (pd[k].dev << 3 | pd[k].fn) == devfn)
            return &pd[k];
    return 0;
}
static u32 bar(Pci *p, int k) {
    u32 v = get32(p->c + 0x10 + k * 4);
    return v & 1 ? (p->c[4] & 1 ? v & ~3u : 0) : p->c[4] & 2 ? v & ~15u : 0;
}
static u64 ecam(void) { return pd[HOST].c[0x60] & 1 ? get32(pd[HOST].c + 0x60) & 0xf0000000 : 0; }
static void intx(Pci *p, int on);
static int intx_was[NPCI], kbd_was[2];
static void pci_cfg(int bus, int devfn, int reg, int n, int wr, u64 *v) {
    Pci *p = pci_at(bus, devfn);
    if (!p || n > 8 || reg + n > 256) {
        if (!wr)
            *v = p ? 0 : ~0ull;
        return;
    }
    if (!wr) {
        *v = 0;
        memcpy(v, p->c + reg, n);
        return;
    }
    int route = 0, stop = 0, msix_chg = 0, was = intx_was[p - pd];
    u8 changed[8];
    for (int k = 0; k < n; k++) {
        int i = reg + k;
        u8 bits = changed[k] = (p->c[i] ^ (*v >> k * 8)) & p->w[i];
        if (p == &pd[GPU] && bits) {
            int msi = p->c[0x82] & 1;
            if (i == 0x82 || (msi && i >= 0x84 && i < 0x8a) || (!msi && i == 5 && (bits & 4)))
                route = 1;
            if (i == 4 && (bits & p->c[4] & 4))
                stop = 1;
        } else if (p == &pd[VGPU] && bits) {
            if (i == 0xa3 && (bits & 0xc0))
                msix_chg = 1;
            if (i == 5 && (bits & 4))
                route = 1;
        } else if (bits && ((i == 0x82 && (bits & 1)) || (i == 5 && (bits & 4))))
            route = 1;
    }
    if (stop)
        gpu_reset(cpu, 1);
    else if (route)
        intx(p, 0);
    for (int k = 0; k < n; k++)
        p->c[reg + k] ^= changed[k];
    if (route)
        intx(p, p == &pd[GPU] ? gpu_pending() : was);
    if (msix_chg && vgpu_on)
        vgpu_msix_check();
    if ((reg < 0x28 && reg + n > 4) && p->moved)
        p->moved();
    if (p == &pd[NIC])
        net_config();
    if (p == &pd[HOST] && reg < 0x68 && reg + n > 0x60)
        LOG(1, "ECAM at %llx\n", ecam());
}
static int gsi(int k) { // UHCI takes the pin of XHCI, which is not there beside it, and one that no other device has
    if (k == UHCI || k == UHCI2) return 16 + (k == UHCI ? XHCI : LPC);
    return k == VGPU ? 16 : 16 + k - (k == HDA && !graphics);
}
static void intx(Pci *p, int on) { // INTA to the I/O APIC, or a message
    int *was = intx_was;
    int k = p - pd, cap = p->c[0x34];
    if (cap && cap <= 0xf0 && !(cap & 3) && p->c[cap] == 5 && p->c[cap + 2] & 1) { // MSI: the cap must leave room for its message words
        if (on && !was[k]) {
            u64 a = get32(p->c + cap + 4);
            if (p->c[cap + 2] & 0x80)
                a |= (u64)get32(p->c + cap + 8) << 32;
            pc_msi(a, p->c[cap + 2] & 0x80 ? get32(p->c + cap + 12) & 0xffff : get32(p->c + cap + 8) & 0xffff);
        }
    } else if (on != was[k] || on)
        pc_irq(gsi(k), on && !(p->c[5] & 4));
    was[k] = on;
    p->c[6] = (p->c[6] & ~8) | on << 3;
}

void gpu_irq(int on) { intx(&pd[GPU], on); }
void hda_irq(int on) { intx(&pd[HDA], on); }
void xhci_irq(int on) { intx(&pd[XHCI], on); }
void uhci_irq(int k, int on) { intx(&pd[UHCI + k], on); }
void vgpu_irq(int on) { intx(&pd[VGPU], on); }
void vgpu_msi(u64 addr, u32 data) {
    if (pd[VGPU].c[4] & 4)
        pc_msi(addr, data);
}
int vgpu_msix_state(void) {
    return (pd[VGPU].c[0xa3] >> 7) | ((pd[VGPU].c[0xa3] >> 6 & 1) << 1);
}

/* ---- firmware flash: the code is ordinary read-only memory, the variables sit below it ---- */
static u8 *vars;
static u32 vars_size;
static u64 vars_pa;
static int vars_fd = -1, fl_mode, vars_loaded; // vars_loaded: a resume's variables are not in the file yet
static void flash(u64 off, void *b, int n, int wr) { // Intel command set, as far as firmware uses it
    if (!wr) {
        if (fl_mode == 0x70 || fl_mode == 0x20 || fl_mode == 0x10)
            memset(b, 0, n), *(u8 *)b = 0x80;
        else
            for (int k = 0; k < n; k++)
                ((u8 *)b)[k] = off + k < vars_size ? vars[off + k] : 0xff;
        return;
    }
    u8 v = *(u8 *)b;
    if (fl_mode == 0x10) { // program
        for (int k = 0; k < n; k++)
            vars[off + k] &= ((u8 *)b)[k];
        if (vars_fd >= 0)
            pwrite(vars_fd, vars + off, n, off);
        fl_mode = 0x70;
    } else if (fl_mode == 0x20 && v == 0xd0) { // erase a 4 KiB block
        memset(vars + (off & ~4095ull), 0xff, 4096);
        if (vars_fd >= 0)
            pwrite(vars_fd, vars + (off & ~4095ull), 4096, off & ~4095ull);
        fl_mode = 0x70;
    } else if (v == 0x40 || v == 0x10)
        fl_mode = 0x10;
    else if (v == 0x20 || v == 0x70)
        fl_mode = v;
    else if (v == 0x50)
        ;
    else
        fl_mode = 0;
}

/* ---- fw_cfg ---- */
static struct File { char name[56]; u8 *d; u32 n; } files[32];
static int nfiles;
static u32 fw_sel, fw_off;
static u64 fw_dma;
static void fw_file(const char *name, const void *d, u32 n) {
    struct File *f = &files[nfiles++];
    strcpy(f->name, name);
    f->d = malloc(n), f->n = n;
    memcpy(f->d, d, n);
}
static u8 fw_byte(void) {
    u32 o = fw_off++;
    u8 t[64 * 33] = {0};
    if (legacy && fw_sel & 0x8000) // items for x86 alone, which only SeaBIOS asks for: none
        return 0;
    switch (fw_sel & 0x3fff) {
    case 0: return o < 4 ? "QEMU"[o] : 0;
    case 1: return o == 0 ? 3 : 0; // traditional and DMA
    case 5: case 15: return o == 0 ? ncpu : 0;
    case 0x19:
        put32(t, __builtin_bswap32(nfiles));
        for (int k = 0; k < nfiles; k++) {
            put32(t + 4 + k * 64, __builtin_bswap32(files[k].n));
            put16(t + 8 + k * 64, __builtin_bswap16(0x20 + k));
            memcpy(t + 12 + k * 64, files[k].name, 56);
        }
        return o < sizeof t ? t[o] : 0;
    }
    u32 k = (fw_sel & 0x3fff) - 0x20;
    return k < (u32)nfiles && o < files[k].n ? files[k].d[o] : 0;
}
static void fw_run(void) {
    u8 h[16];
    dma(fw_dma, h, 16, 0);
    u32 ctl = __builtin_bswap32(get32(h)), len = __builtin_bswap32(get32(h + 4));
    u64 a = (u64)__builtin_bswap32(get32(h + 8)) << 32 | __builtin_bswap32(get32(h + 12));
    if (ctl & 8)
        fw_sel = ctl >> 16, fw_off = 0;
    u32 k = legacy && fw_sel & 0x8000 ? ~0u : (fw_sel & 0x3fff) - 0x20; // as in fw_byte
    if (ctl & 2 && k < (u32)nfiles) {
        struct File *f = &files[k];
        u32 have = fw_off < f->n ? f->n - fw_off : 0, m = len < have ? len : have;
        dma(a, f->d + fw_off, m, 1);
        for (u8 z = 0; m < len; m++)
            dma(a + m, &z, 1, 1);
        fw_off += len;
    } else if (ctl & 2)
        for (u32 j = 0; j < len; j++) {
            u8 v = fw_byte();
            dma(a + j, &v, 1, 1);
        }
    else if (ctl & 4)
        fw_off += len;
    u32 done = 0;
    if (ctl & 16) { // write
        if (k < (u32)nfiles) {
            for (u32 j = 0; j < len && fw_off < files[k].n; j++)
                dma(a + j, files[k].d + fw_off++, 1, 0);
        } else
            done = 1;
    }
    done = __builtin_bswap32(done);
    dma(fw_dma, &done, 4, 1);
}

/* ---- AHCI: port 0 a disk, port 1 a CD drive, port 2 a second CD (CD2), ports 3 and 4 extra disks (DISK2, DISK3), ports 5 and 6 CD3 and CD4 ---- */
static void disk_wait(u64 ns, u64 bytes) { // DISKLOG=1: how long the cores wait for reads, every 2 s
    static int on = -1;
    static u64 n, b, t, sum, last;
    if (on < 0)
        on = getenv("DISKLOG") != 0;
    if (!on)
        return;
    n++, b += bytes, sum += ns;
    u64 now = host_ns();
    if (now - last > 2000000000ull) {
        if (last)
            fprintf(stderr, "disk: %llu reads, %.1f MB, %.0f ms waiting in the last %.1f s\n", n, b / 1e6, sum / 1e6, (now - last) / 1e9);
        n = b = sum = 0, last = now;
    }
    (void)t;
}
typedef struct {
    int fd, cd;
    u64 size;
    u32 clb, clbu, fb, fbu, is, ie, cmd, tfd, sig, sctl, serr, ci, sact;
    u8 sense[3], event, attention;
    char *path; // host file name, for snapshots
    // The guest's PREVENT MEDIUM REMOVAL, and a disc change held back by it (pend: 1 = waiting; pend_fd -1 = eject)
    u8 locked, pend;
    int pend_fd;
    u64 pend_size;
    char *pend_path;
    unsigned pend_gen;
    // FLUSH CACHE runs on the port's own thread, so that nothing else waits for the Mac's disk (see flush_start)
    u8 flushing, flush_slot, flush_cf[64]; // under pc_lock: the command the guest waits for
    unsigned flush_id;                     // under pc_lock: its number
    unsigned flush_want, flush_ended;      // under flush_mu: the newest one asked for, the newest one that ended
    int flush_ok, flush_thread;            // under flush_mu; flush_thread under pc_lock
    int next;                              // the slot to look at first (pIssueSlot): after the last one, 0 once started
    pthread_cond_t flush_cv;
} Port;
#define NPORT 7
static Port port[NPORT] = {[0 ... NPORT - 1] = {.fd = -1, .pend_fd = -1}};
enum { CD_EJECT_REQUEST = 1, CD_NEW = 2, CD_REMOVED = 3, CD_CHANGED = 4 };
// A configured optical drive stays attached even with its tray empty.
static const char *const cd_tag[NPORT] = {[1] = "q35.cd1", [2] = "q35.cd2", [5] = "q35.cd3", [6] = "q35.cd4"};
static int cd2_present; // port 2 retains its legacy ATAPI registers even when PI bit 2 is clear
static u32 ports_impl(void) {
    u32 mask = cd2_present ? 7 : 3;
    for (int k = 3; k < NPORT; k++)
        if (port[k].cd || port[k].fd >= 0)
            mask |= 1u << k;
    return mask;
}
static _Atomic int cd_ready;

static int cd_open(const char *path, u64 *size) { // fd or -errno
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat s;
    int error = fstat(fd, &s) ? errno : !S_ISREG(s.st_mode) || s.st_size < 2048 ? EINVAL : 0;
    if (error) {
        close(fd);
        return -error;
    }
    *size = s.st_size;
    return fd;
}
// Called with pc_lock held, including from START STOP UNIT in the packet path.
static void cd_swap(Port *p, int fd, u64 size, const char *path) {
    if (fd < 0 && p->fd < 0)
        return;
    // A swap reports NewMedia, as a drive does once the next disc is in: Linux's sr maps only event codes 1-3 and
    // ignores 4 (MediaChanged), so it kept serving the old disc's cached blocks after a swap. Windows takes either.
    p->event = fd < 0 ? CD_REMOVED : CD_NEW;
    p->attention = fd >= 0;
    if (p->fd >= 0)
        close(p->fd);
    free(p->path);
    p->path = fd >= 0 && path ? strdup(path) : 0;
    p->fd = fd;
    p->size = size;
}

// A change the guest's tray lock holds back (pc_lock held throughout). pend 1: the eject button was pressed and the
// guest has not ejected yet; pend 2: the tray is out and the next disc goes in shortly, so the guest sees an empty
// drive first (Linux drops the old disc's mounts only once it notices the drive empty).
static void cd_finish(Port *p) {
    p->pend = 0, p->pend_gen++;
    if (p->pend_fd >= 0)
        cd_swap(p, p->pend_fd, p->pend_size, p->pend_path);
    free(p->pend_path);
    p->pend_path = 0, p->pend_fd = -1;
}
typedef struct { Port *p; unsigned gen; } CdWait; // the generation the waiter was started for
static int cd_thread(void *(*fn)(void *), Port *p) {
    CdWait *w = malloc(sizeof *w);
    pthread_t t;
    if (!w)
        return -1;
    *w = (CdWait){p, p->pend_gen};
    if (pthread_create(&t, 0, fn, w)) {
        free(w);
        return -1;
    }
    pthread_detach(t);
    return 0;
}
static void *cd_later(void *arg) {
    CdWait w = *(CdWait *)arg;
    free(arg);
    Port *p = w.p;
    unsigned gen = w.gen;
    sleep(3);
    pc_lock();
    if (p->pend == 2 && p->pend_gen == gen)
        cd_finish(p);
    pc_unlock();
    return 0;
}
static void cd_out(Port *p) { // the tray opens: the old disc goes now, the new one after cd_later's wait
    cd_swap(p, -1, 0, 0);
    p->pend = 2, p->pend_gen++;
    if (p->pend_fd < 0 || cd_thread(cd_later, p))
        cd_finish(p); // an eject has nothing to insert
}
static void *cd_wait(void *arg) { // a guest that ignores the eject button gets the change anyway
    CdWait w = *(CdWait *)arg;
    free(arg);
    Port *p = w.p;
    unsigned gen = w.gen;
    sleep(8);
    pc_lock();
    if (p->pend == 1 && p->pend_gen == gen) {
        fprintf(stderr, "cd: the guest kept the tray locked; changing the disc anyway\n");
        p->locked = 0;
        cd_out(p);
    }
    pc_unlock();
    return 0;
}

// A reset releases the guest's lock and makes a held change now (pc_lock held). A bumped generation retires waiters.
static void cd_settle(Port *p) {
    p->locked = 0;
    if (p->pend == 1 && p->fd >= 0)
        cd_swap(p, -1, 0, 0);
    if (p->pend)
        cd_finish(p);
}
// A restore or a new machine drops a held change: the snapshot's discs win.
static void cd_cancel(Port *p) {
    if (p->pend_fd >= 0)
        close(p->pend_fd);
    free(p->pend_path);
    p->pend_path = 0, p->pend_fd = -1, p->pend = p->locked = 0, p->pend_gen++;
}

static int cd_change(Port *p, const char *path) {
    if (!cd_ready || !p->cd || (p == &port[2] && !cd2_present))
        return ENODEV;
    int fd = -1;
    u64 size = 0;
    if (path) {
        fd = cd_open(path, &size);
        if (fd < 0)
            return -fd;
    }
    pc_lock();
    if (p->pend) { // a newer request replaces the held one; its wait still runs
        if (p->pend_fd >= 0)
            close(p->pend_fd);
        free(p->pend_path);
        p->pend_fd = fd, p->pend_size = size, p->pend_path = fd >= 0 && path ? strdup(path) : 0;
    } else if (p->locked && p->fd >= 0) {
        // The guest has the disc in use (Linux locks the tray while it is mounted, and a swap under a mount keeps
        // serving the old files). Press the eject button as a drive would: the guest unmounts and ejects or unlocks.
        p->pend = 1, p->pend_gen++;
        p->pend_fd = fd, p->pend_size = size, p->pend_path = fd >= 0 && path ? strdup(path) : 0;
        p->event = CD_EJECT_REQUEST;
        if (cd_thread(cd_wait, p))
            cd_out(p);
    } else if (fd >= 0 && p->fd >= 0) {
        // Windows (XP, 7, 10) misses a swap in one step: an open window goes on showing the old disc. So the drive is empty for a while.
        p->pend_fd = fd, p->pend_size = size, p->pend_path = path ? strdup(path) : 0;
        cd_out(p);
    } else
        cd_swap(p, fd, size, path);
    pc_unlock();
    return 0;
}
char *q35_cd_path(void) {
    if (!cd_ready)
        return 0;
    pc_lock();
    char *path = port[1].fd >= 0 && port[1].path ? strdup(port[1].path) : 0;
    pc_unlock();
    return path;
}
int q35_audio(void) { return audio; }
int q35_network(void) { return network; }

int q35_link(int up) {
    if (!network)
        return 0;
    pc_lock();
    int r = net_link(up);
    pc_unlock();
    return r;
}
int q35_cd(const char *path) { return cd_change(&port[1], path); }
int q35_cd2(const char *path) { return cd_change(&port[2], path); }
int q35_cd3(const char *path) { return cd_change(&port[5], path); }
int q35_cd4(const char *path) { return cd_change(&port[6], path); }

static u32 ghc = 1u << 31, his;
static u8 *buf;
static u64 bufcap;
static _Atomic u64 st_rd, st_wr;
u64 q35_disk_read_bytes(void) { return atomic_load_explicit(&st_rd, memory_order_relaxed); }
u64 q35_disk_write_bytes(void) { return atomic_load_explicit(&st_wr, memory_order_relaxed); }
static void ahci_irq(void) {
    his = 0;
    for (int k = 0; k < NPORT; k++)
        if (port[k].is & port[k].ie)
            his |= 1 << k;
    intx(&pd[SATA], his && ghc & 2);
}
#ifdef Q35_TEST
extern int q35_test_nomem;
#endif
static u8 *need(u64 n) {
#ifdef Q35_TEST
    if (q35_test_nomem)
        return 0;
#endif
    if (n > bufcap) {
        u8 *b = realloc(buf, n);
        if (!b)
            return 0;
        buf = b, bufcap = n;
    }
    return buf;
}
/* Moves buf to or from the PRD table. */
static u32 prd(u64 tbl, int np, u64 n, int to_guest) {
    u64 done = 0;
    for (int k = 0; k < np && done < n; k++) {
        u8 e[16];
        dma(tbl + 0x80 + k * 16, e, 16, 0);
        u64 a = get32(e) | (u64)get32(e + 4) << 32, l = (get32(e + 12) & 0x3fffff) + 1;
        if (l > n - done)
            l = n - done;
        dma(a, buf + done, l, to_guest);
        done += l;
    }
    return done;
}
static void ident(u16 *d, int w, int n, const char *s) { // a string, bytes swapped
    for (int k = 0; k < n; k++) {
        int c = *s ? *s++ : ' ';
        d[w + k / 2] = (d[w + k / 2] & (k & 1 ? 0xff00 : 0x00ff)) | c << (k & 1 ? 0 : 8);
    }
}
static u32 identify(Port *p) {
    u16 *d = (void *)need(512);
    char serial[8];
    if (!d)
        return 0;
    memset(d, 0, 512);
    d[0] = p->cd ? 0x8580 : 0x0040;
    snprintf(serial, sizeof serial, "SF%04d", (int)(p - port) + 1); // distinct per port, so Windows never mixes two disks up
    ident(d, 10, 20, serial);
    ident(d, 23, 8, "1.0");
    ident(d, 27, 40, p->cd ? "Superfast DVD-ROM" : "Superfast disk");
    d[47] = 0x8010, d[48] = 1, d[49] = 0x0f00, d[50] = 0x4000, d[53] = 7, d[63] = 0x0007, d[64] = 3;
    d[65] = d[66] = d[67] = d[68] = 120, d[76] = 0x0006, d[80] = 0x01f0, d[88] = 0x203f;
    if (!p->cd) {
        u64 s = p->size / 512;
        d[1] = 16383, d[3] = 16, d[6] = 63, d[54] = 16383, d[55] = 16, d[56] = 63, put32(d + 57, 16383 * 16 * 63);
        put32(d + 60, s > 0xfffffff ? 0xfffffff : s);
        put64(d + 100, s);
        d[82] = 0x4020, d[83] = 0x7400, d[84] = 0x4000, d[85] = 0x4020, d[86] = 0x3400, d[87] = 0x4000; // write cache, 48-bit, flush
        d[75] = 0, d[93] = 0;
        d[105] = 8, d[169] = 1; // TRIM: at most 8 blocks of range entries a command, DATA SET MANAGEMENT supported
        d[217] = 1; // no moving parts (word 69 stays 0: reads after TRIM are not promised zero)
    } else
        d[82] = 0x4010, d[83] = 0x4000, d[84] = 0x4000, d[85] = 0x4010, d[87] = 0x4000;
    return 512;
}
static void fis(Port *p, int at, const u8 *f, int n) {
    if (p->cmd & 0x10)
        dma((p->fb | (u64)p->fbu << 32) + at, (void *)f, n, 1);
}
static void d2h(Port *p, const u8 *cf, u8 st, u8 err, u8 reason) {
    u8 f[20] = {0x34, 0x40, st, err};
    memcpy(f + 4, cf + 4, 8);
    f[12] = p->cd && cf[2] == 0xa0 ? reason : cf[12];
    f[13] = cf[13];
    p->tfd = st | err << 8;
    fis(p, 0x40, f, 20);
    p->is |= 1;
    if (st & 1)
        p->is |= 1u << 30;
}
static u32 be32(const u8 *b) { return __builtin_bswap32(get32(b)); }
static void pbe32(u8 *b, u32 v) { put32(b, __builtin_bswap32(v)); }
/* One SCSI command. Returns the length of the data in buf for the host, or -1 for a check condition. */
static s64 packet(Port *p, const u8 *c) {
    u8 *b = need(65536);
    if (!b)
        return p->sense[0] = 3, p->sense[1] = 0x11, p->sense[2] = 0, -1;
    memset(b, 0, 4096);
    u32 blocks = p->size / 2048;
    int alloc = c[7] << 8 | c[8], have = p->fd >= 0;
#define SENSE(k, a, q) return p->sense[0] = k, p->sense[1] = a, p->sense[2] = q, -1
    LOG(2, "cd %02x %02x%02x%02x%02x len %02x%02x%02x\n", c[0], c[2], c[3], c[4], c[5], c[6], c[7], c[8]);
    if (c[0] == 0x1b && (c[4] & 3) == 2) { // LoEj, Start clear
        if (p->locked)
            SENSE(5, 0x53, 2); // medium removal prevented
        if (p->pend == 1)
            cd_out(p);
        else if (!p->pend)
            cd_swap(p, -1, 0, 0);
        return 0;
    }
    if (p->attention && c[0] != 0x03 && c[0] != 0x12 && c[0] != 0x4a) {
        p->attention = 0;
        SENSE(6, 0x28, 0);
    }
    if (c[0] == 0x1e) { // PREVENT ALLOW MEDIUM REMOVAL, with or without a disc
        p->locked = c[4] & 1; // a held change waits for the eject that follows an unlock (or for its timer)
        return 0;
    }
    if (!have && c[0] != 0x03 && c[0] != 0x12 && c[0] != 0x46 && c[0] != 0x4a && c[0] != 0x5a)
        SENSE(2, 0x3a, 0);
    switch (c[0]) {
    case 0x00: case 0x1b: case 0x35: case 0xbb: case 0x2b: return 0;
    case 0x03:
        b[0] = 0x70, b[2] = p->sense[0], b[7] = 10, b[12] = p->sense[1], b[13] = p->sense[2];
        memset(p->sense, 0, 3);
        return c[4] < 18 ? c[4] : 18;
    case 0x12:
        if (c[1] & 1)
            SENSE(5, 0x24, 0);
        b[0] = 5, b[1] = 0x80, b[2] = 5, b[3] = 2, b[4] = 31;
        memcpy(b + 8, "SUPERFST", 8), memcpy(b + 16, "DVD-ROM         ", 16), memcpy(b + 32, "1.0 ", 4);
        alloc = c[3] << 8 | c[4];
        return alloc < 36 ? alloc : 36;
    case 0x25: pbe32(b, blocks - 1), pbe32(b + 4, 2048); return 8;
    case 0x9e: { // SERVICE ACTION IN (16): READ CAPACITY (16)
        if ((c[1] & 0x1f) != 0x10)
            SENSE(5, 0x24, 0);
        u32 al = be32(c + 10);
        pbe32(b + 4, blocks ? blocks - 1 : 0), pbe32(b + 8, 2048);
        return al < 32 ? al : 32;
    }
    case 0x28: case 0xa8: {
        u64 at = be32(c + 2), n = c[0] == 0x28 ? (u32)alloc : be32(c + 6);
        if (at + n > blocks)
            SENSE(5, 0x21, 0);
        b = need(n * 2048);
        if (!b)
            SENSE(3, 0x11, 0);
        if (pread(p->fd, b, n * 2048, at * 2048) != (s64)(n * 2048))
            SENSE(3, 0x11, 0);
        return n * 2048;
    }
    case 0x43: { // table of contents
        int fmt = c[2] & 15 ? c[2] & 15 : c[9] >> 6, msf = c[1] & 2, n;
        if (fmt == 1)
            b[1] = 10, b[2] = b[3] = 1, b[5] = 0x14, b[6] = 1, n = 12;
        else if (fmt == 0) {
            b[2] = b[3] = 1;
            n = 4;
            if (c[6] <= 1)
                b[n + 1] = 0x14, b[n + 2] = 1, b[n + 6] = msf ? 2 : 0, n += 8;
            b[n + 1] = 0x14, b[n + 2] = 0xaa;
            u32 e = blocks;
            if (msf)
                e += 150, b[n + 5] = e / 4500, b[n + 6] = e / 75 % 60, b[n + 7] = e % 75;
            else
                pbe32(b + n + 4, e);
            n += 8;
            b[1] = n - 2;
        } else
            SENSE(5, 0x24, 0);
        return alloc < n ? alloc : n;
    }
    case 0x46: { // features: profile list, core, morphing, removable medium, random readable, DVD read
        static const u8 ft[] = {0, 0, 3, 8, 0, 0x10, 1, 0, 0, 8, 0, 0, 0, 1, 0x0b, 8, 0, 0, 0, 7, 1, 0, 0, 0, 0, 3, 0x0b, 4, 0x29, 0, 0, 0,
                                0, 0x10, 1, 8, 0, 0, 8, 0, 0, 1, 0, 0, 0, 0x1f, 0x0b, 0};
        int rt = c[1] & 3, from = c[2] << 8 | c[3], n = 8;
        for (int k = 0; k < (int)sizeof ft; k += 4 + ft[k + 3]) {
            int id = ft[k] << 8 | ft[k + 1];
            if (rt == 2 ? id == from : id >= from)
                memcpy(b + n, ft + k, 4 + ft[k + 3]), n += 4 + ft[k + 3];
        }
        pbe32(b, n - 4);
        b[7] = have ? 0x10 : 0;
        return alloc < n ? alloc : n;
    }
    case 0x4a: { // events: media
        if (!(c[1] & 1))
            SENSE(5, 0x24, 0);
        int n = c[4] & 0x10 ? 8 : 4;
        b[1] = n - 2, b[2] = n == 8 ? 4 : 0x80, b[3] = 0x10;
        if (n == 8) {
            b[4] = p->event;
            b[5] = have ? 2 : 0;
            if (alloc >= n)
                p->event = 0;
        }
        return alloc < n ? alloc : n;
    }
    case 0x51: b[1] = 32, b[2] = 0x0e, b[3] = b[4] = b[5] = b[6] = 1, b[7] = 0x20; return alloc < 34 ? alloc : 34;
    case 0x5a: case 0x1a: {
        int pg = c[2] & 63, h = c[0] == 0x5a ? 8 : 4, n = h;
        if (pg == 1 || pg == 63)
            b[n] = 1, b[n + 1] = 10, b[n + 3] = 5, n += 12;
        if (pg == 0x2a || pg == 63)
            b[n] = 0x2a, b[n + 1] = 18, b[n + 2] = 0x3b, b[n + 4] = 0x71, b[n + 5] = 0x60, b[n + 6] = 0x29, b[n + 8] = 0x2b, b[n + 14] = 0x2b, n += 20;
        if (n == h)
            SENSE(5, 0x24, 0);
        if (h == 8)
            b[0] = (n - 2) >> 8, b[1] = n - 2;
        else
            b[0] = n - 1, alloc = c[4];
        return alloc < n ? alloc : n;
    }
    case 0xad: { // DVD structure: physical format
        alloc = c[8] << 8 | c[9];
        if (c[7] != 0)
            SENSE(5, 0x24, 0);
        b[0] = 8, b[1] = 2, b[4] = 1, b[5] = 2, b[6] = 1, b[9] = 3;
        pbe32(b + 12, 0x30000 + blocks - 1), b[12] = 0;
        return alloc < 2052 ? alloc : 2052;
    }
    case 0xbd: b[5] = 1; return 8;
    case 0xac: SENSE(5, 0x24, 0);
    }
    LOG(1, "cd: command %02x is not there\n", c[0]);
    SENSE(5, 0x20, 0);
}
static u64 trim_cmds, trim_bytes, trim_fail; // TRIM totals, printed at the first one and at exit
static void trim_report(void) {
    if (trim_cmds)
        fprintf(stderr, "q35: TRIM: %llu commands, %.1f MB punched out of the image, %llu punches failed\n", trim_cmds, trim_bytes / 1e6, trim_fail);
    else
        fprintf(stderr, "q35: TRIM: Windows sent none\n");
}
u64 q35_trim_bytes(void) { return __atomic_load_n(&trim_bytes, __ATOMIC_RELAXED); }
static void trim_range(Port *p, u64 lba, u64 n) { // clamp, round inward to whole 4096-byte blocks, punch them out of the image
    u64 total = p->size / 512;
    if (!n || lba >= total)
        return;
    if (n > total - lba)
        n = total - lba;
    u64 a = (lba * 512 + 4095) & ~4095ull, b = (lba + n) * 512 & ~4095ull;
    if (b <= a)
        return;
    if (fcntl(p->fd, F_PUNCHHOLE, &(fpunchhole_t){.fp_offset = a, .fp_length = b - a}) < 0) {
        static int logged;
        trim_fail++;
        if (!logged)
            logged = 1, fprintf(stderr, "q35: TRIM punch failed (%s)\n", strerror(errno));
    } else
        trim_bytes += b - a;
}
#ifdef Q35_TEST
int (*q35_test_flush)(int fd); // stands in for the Mac's disk
int (*q35_test_fullfsync)(int fd); // stands in for F_FULLFSYNC alone
int q35_test_nomem;              // need() finds no memory
#define FULLFSYNC(fd) (q35_test_fullfsync ? q35_test_fullfsync(fd) : fcntl(fd, F_FULLFSYNC))
#else
#define FULLFSYNC(fd) fcntl(fd, F_FULLFSYNC)
#endif
static int flush_fd(int fd) {
#ifdef Q35_TEST
    if (q35_test_flush)
        return q35_test_flush(fd);
#endif
    if (fd < 0 || !FULLFSYNC(fd))
        return 1;
    // Not every file system has it. After any other error (a full disk, a lost one), fsync could still say all is well.
    return (errno == ENOTSUP || errno == EOPNOTSUPP || errno == EINVAL || errno == ENOTTY) && !fsync(fd);
}
/* A flush takes the Mac's disk 5 ms and often much longer. It runs on a thread of its port, without pc_lock; meanwhile the port is
 * busy and starts nothing else, so everything the guest was told is written before it began and nothing overtakes it. The thread
 * only leaves its result: the first core answers the guest (disk_poll), because only a core may write guest memory. */
static pthread_mutex_t flush_mu = PTHREAD_MUTEX_INITIALIZER;
static int flush_news; // atomic: disk_poll has something to look at
static void *flush_run(void *a) {
    Port *p = a;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_mutex_lock(&flush_mu);
    for (;;) {
        while (p->flush_want == p->flush_ended)
            pthread_cond_wait(&p->flush_cv, &flush_mu);
        unsigned id = p->flush_want; // one asked for during a flush gets its own: the running one may miss its writes
        pthread_mutex_unlock(&flush_mu);
        int ok = flush_fd(p->fd);
        pthread_mutex_lock(&flush_mu);
        p->flush_ended = id, p->flush_ok = ok;
        __atomic_store_n(&flush_news, 1, __ATOMIC_SEQ_CST);
        pc_kick();
    }
    return 0;
}
static int flush_start(Port *p, int slot, const u8 *cf) { // 0: no thread, the caller flushes itself
    if (!p->flush_thread) {
        pthread_t t;
        pthread_cond_init(&p->flush_cv, 0);
        if (pthread_create(&t, 0, flush_run, p)) {
            pthread_cond_destroy(&p->flush_cv);
            return 0;
        }
        pthread_detach(t);
        p->flush_thread = 1;
    }
    memcpy(p->flush_cf, cf, sizeof p->flush_cf);
    p->flushing = 1, p->flush_slot = slot, p->tfd = 0xd0; // busy
    pthread_mutex_lock(&flush_mu);
    p->flush_id = ++p->flush_want;
    pthread_cond_signal(&p->flush_cv);
    pthread_mutex_unlock(&flush_mu);
    return 1;
}
static void flush_forget(Port *p) { p->flushing = 0; } // a reset took the command back; its thread may still be at it
int q35_flush(void) {
    int ok = flush_fd(vars_fd);
    for (int k = 0; k < NPORT; k++)
        if (!port[k].cd)
            ok &= flush_fd(port[k].fd);
    return ok;
}
static void ata_end(Port *p, int slot, const u8 *cf, u8 st, u8 err) {
    d2h(p, cf, st, err, 3);
    if (st & 1)
        p->cmd &= ~(1u << 15); // the list stops at the failed command, which stays issued
    else
        p->ci &= ~(1u << slot);
}
static void ata(Port *p, int slot) {
    u8 h[32], cf[64], ac[16];
    dma((p->clb | (u64)p->clbu << 32) + slot * 32, h, 32, 0);
    u32 fl = get32(h), np = fl >> 16, done = 0;
    u64 t = get32(h + 8) | (u64)get32(h + 12) << 32;
    dma(t, cf, 64, 0);
    u8 cmd = cf[2], st = 0x50, err = 0;
    if (!(cf[1] & 0x80)) { // device control: software reset
        u8 f[20] = {0x34, 0, 0x50, 1, 1, 0, 0, 0xa0, 0, 0, 0, 0, 1};
        if (p->cd)
            f[5] = 0x14, f[6] = 0xeb, f[2] = 0;
        if (!(cf[15] & 4))
            p->tfd = f[2] | 0x100, fis(p, 0x40, f, 20);
        p->ci &= ~(1u << slot);
        return;
    }
    u64 lba = cf[4] | cf[5] << 8 | (u64)cf[6] << 16, n = cf[12] | cf[13] << 8;
    int ext = cmd == 0x24 || cmd == 0x25 || cmd == 0x29 || cmd == 0x34 || cmd == 0x35 || cmd == 0x39 || cmd == 0x42 || cmd == 0x3d;
    if (ext)
        lba |= (u64)cf[8] << 24 | (u64)cf[9] << 32 | (u64)cf[10] << 40, n = n ? n : 65536;
    else
        lba |= (u64)(cf[7] & 15) << 24, n = n & 255 ? n & 255 : 256;
    int pio = 0;
    _Atomic u64 *bytes = NULL;
    LOG(2, "port %d slot %d command %02x lba %llx n %llx\n", (int)(p - port), slot, cmd, lba, n);
    switch (cmd) {
    case 0x06: { // DATA SET MANAGEMENT, FEATURE bit 0 (TRIM): DMA data-out, 8-byte entries (LBA 47:0, count 63:48)
        if (p->cd || p->fd < 0 || !(cf[3] & 1) || (fcntl(p->fd, F_GETFL) & O_ACCMODE) == O_RDONLY)
            goto bad;
        u32 sc = cf[12] | cf[13] << 8;
        if (!sc || sc > 8) // COUNT is blocks of range entries, at most IDENTIFY word 105; 0 is no data, not 65536 (ACS-3)
            goto bad;
        u64 want = (u64)sc * 512, tot = 0;
        for (u32 k = 0; k < np && tot < want; k++) { // no more than the PRDT carries, whatever the count says
            u8 e[16];
            dma(t + 0x80 + k * 16, e, 16, 0);
            tot += (get32(e + 12) & 0x3fffff) + 1;
        }
        u64 take = tot < want ? tot : want;
        if (take && !need(take)) {
            st = 0x51, err = 0x04;
            break;
        }
        done = prd(t, np, take, 0);
        if (!trim_cmds++) {
            fprintf(stderr, "q35: TRIM: the first one from the guest\n");
            atexit(trim_report);
        }
        for (u64 o = 0; o + 8 <= done; o += 8) {
            u64 v = get64(buf + o);
            if (v >> 48)
                trim_range(p, v & 0xffffffffffffull, v >> 48);
        }
        break;
    }
    case 0xec:
    case 0xa1:
        if ((cmd == 0xa1) != p->cd) {
            st = 0x51, err = 4;
            if (p->cd)
                cf[4] = 1, cf[5] = 0x14, cf[6] = 0xeb, cf[12] = 1;
            break;
        }
        u32 idn = identify(p);
        if (!idn) {
            st = 0x51, err = 0x04;
            break;
        }
        done = prd(t, np, idn, 1);
        pio = 1;
        break;
    case 0xa0: {
        if (!p->cd)
            goto bad;
        dma(t + 0x40, ac, 16, 0);
        s64 r = packet(p, ac);
        if (ac[0] == 0x28 || ac[0] == 0xa8) // READ(10/12), not packet metadata
            bytes = &st_rd;
        if (r < 0)
            st = 0x51, err = p->sense[0] << 4;
        else
            done = prd(t, np, r, 1), pio = !(cf[3] & 1) && r;
        break;
    }
    case 0x20: case 0x24: case 0xc4: case 0x29: pio = 1; // fall through
    case 0xc8: case 0x25: {
        if (p->cd || (lba + n) * 512 > p->size)
            goto bad;
        u64 nb = n * 512;
        u8 *db = need(nb);
        if (!db) {
            st = 0x51, err = 0x04;
            break;
        }
        memset(db, 0, nb);
        u64 t0 = host_ns();
        if (pread(p->fd, db, nb, lba * 512) != (s64)nb)
            st = 0x51, err = 0x40;
        disk_wait(host_ns() - t0, nb);
        if (!(st & 1)) // after a read error the guest's buffer stays as it was, and nothing counts as moved
            done = prd(t, np, nb, 1);
        bytes = &st_rd;
        break;
    }
    case 0x30: case 0x34: case 0xc5: case 0x39: case 0xca: case 0x35: case 0x3d: {
        if (p->cd || (lba + n) * 512 > p->size)
            goto bad;
        u64 nb = n * 512;
        if (!need(nb)) {
            st = 0x51, err = 0x04;
            break;
        }
        done = prd(t, np, nb, 0);
        if (done < nb) { // a table too short for the command: write nothing, as the IDE side does
            st = 0x51, err = 0x04;
            break;
        }
        if (pwrite(p->fd, buf, done, lba * 512) != (s64)done)
            fprintf(stderr, "q35: disk image: %s\n", strerror(errno)), st = 0x51, err = 0x40;
        bytes = &st_wr;
        if (cmd != 0x3d || st & 1)
            break;
        // WRITE DMA FUA EXT (IDENTIFY does not offer it, a guest may send it anyway): on the disk before success, as FLUSH CACHE.
        atomic_fetch_add_explicit(bytes, done, memory_order_relaxed);
        bytes = NULL;
        put32(h + 4, done);
        dma((p->clb | (u64)p->clbu << 32) + slot * 32 + 4, h + 4, 4, 1);
        if (flush_start(p, slot, cf))
            return;
        if (!flush_fd(p->fd))
            st = 0x51, err = 0x04;
        break;
    }
    case 0xe7: case 0xea: // FLUSH CACHE / EXT: the image must reach the disk before success is reported
        if (p->cd || p->fd < 0)
            break;
        put32(h + 4, 0);
        dma((p->clb | (u64)p->clbu << 32) + slot * 32 + 4, h + 4, 4, 1);
        if (flush_start(p, slot, cf))
            return;
        if (!flush_fd(p->fd))
            st = 0x51, err = 0x04;
        break;
    case 0xef: case 0x91: case 0xc6: case 0x40: case 0x42: case 0xe0: case 0xe1: case 0xe2: case 0xe3: case 0xe6: case 0x00: break;
    case 0xe5: cf[12] = 0xff; break;
    default:
    bad:
        LOG(1, "port %d: ATA command %02x refused (lba %llx, %llx)\n", (int)(p - port), cmd, lba, n);
        st = 0x51, err = 4;
    }
    if (bytes && !(st & 1) && done)
        atomic_fetch_add_explicit(bytes, done, memory_order_relaxed);
    put32(h + 4, done);
    dma((p->clb | (u64)p->clbu << 32) + slot * 32 + 4, h + 4, 4, 1);
    if (pio && !(st & 1)) {
        u8 f[20] = {0x5f, 0x60, 0x58, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0x50};
        put16(f + 16, done);
        fis(p, 0x20, f, 20);
        p->is |= 2;
    }
    ata_end(p, slot, cf, st, err);
}
#include "ide.h"
static int disk_rerun; // a snapshot was loaded: commands it holds unanswered start again
static void disk_restart(void);
static void port_run(Port *p) {
    if (disk_rerun) // on any core: what the guest starts now must not overtake them
        disk_restart();
    for (int guard = 0; !p->flushing && p->cmd & 0x8000 && p->ci && guard < 64; guard++) {
        int from = p->next; // round the list, so what was issued first runs first
        u32 r = from ? p->ci >> from | p->ci << (32 - from) : p->ci;
        int s = (from + __builtin_ctz(r)) & 31;
        p->next = (s + 1) & 31;
        p->cmd = (p->cmd & ~0x1f00u) | s << 8;
        ata(p, s);
    }
    ahci_irq();
}
static void disk_restart(void) {
    disk_rerun = 0;
    for (int k = 0; k < NPORT; k++) {
        Port *p = &port[k];
        int s = p->cmd >> 8 & 31;
        if (p->flushing || !(p->cmd & 0x8000) || !p->ci)
            continue;
        if (p->ci >> s & 1)
            ata(p, s); // the one that was running goes first
        port_run(p);
    }
}
static void disk_poll(void) { // on the first core
    if (disk_rerun)
        disk_restart();
    if (!__atomic_exchange_n(&flush_news, 0, __ATOMIC_SEQ_CST))
        return;
    for (int k = 0; k < NPORT; k++) {
        Port *p = &port[k];
        pthread_mutex_lock(&flush_mu);
        int ended = p->flushing && p->flush_ended == p->flush_id, ok = p->flush_ok;
        pthread_mutex_unlock(&flush_mu);
        if (!ended)
            continue;
        p->flushing = 0;
        ata_end(p, p->flush_slot, p->flush_cf, ok ? 0x50 : 0x51, ok ? 0 : 4);
        port_run(p); // what waited behind it, in the order issued, and the interrupt
    }
}
static u32 ahci_rd(u32 r) {
    if (r < 0x100)
        switch (r) {
        case 0: {
            u32 impl = ports_impl(), np = 0;
            while (impl >> (np + 1))
                np++;
            return np | 31 << 8 | 1 << 18 | 1 << 24 | 3 << 20 | 1u << 31; // highest implemented port, 32 slots, AHCI only, 6 Gb/s, 64-bit
        }
        case 4: return ghc;
        case 8: return his;
        case 0xc: return ports_impl();
        case 0x10: return 0x10300;
        default: return 0;
        }
    if (r >= 0x100 + NPORT * 0x80)
        return 0;
    Port *p = &port[(r - 0x100) >> 7];
    if (p >= port + 5 && !p->cd)
        return 0;
    int there = p->cd || p->fd >= 0;
    switch (r & 0x7f) {
    case 0x00: return p->clb;
    case 0x04: return p->clbu;
    case 0x08: return p->fb;
    case 0x0c: return p->fbu;
    case 0x10: return p->is;
    case 0x14: return p->ie;
    case 0x18: return p->cmd | (u32)p->cd << 24;
    case 0x20: return p->tfd;
    case 0x24: return there ? p->sig : ~0u;
    case 0x28: return there && (p->sctl & 15) != 4 ? 0x133 : 0;
    case 0x2c: return p->sctl;
    case 0x30: return p->serr;
    case 0x34: return p->sact;
    case 0x38: return p->ci;
    }
    return 0;
}
static void port_up(Port *p) {
    p->sig = p->cd ? 0xeb140101 : 0x101;
    p->tfd = p->cd || p->fd >= 0 ? 0x150 : 0x7f;
    u8 f[20] = {0x34, 0, 0x50, 1, 1, p->cd ? 0x14 : 0, p->cd ? 0xeb : 0, 0, 0, 0, 0, 0, 1};
    fis(p, 0x40, f, 20);
}
static void ahci_wr(u32 r, u32 v) {
    if (r == 4) {
        if (v & 1) { // reset
            ghc = 1u << 31;
            for (int k = 0; k < NPORT; k++) {
                Port *p = &port[k];
                p->is = p->ie = p->sctl = p->serr = p->ci = p->sact = 0;
                p->cmd = 6, p->next = 0;
                flush_forget(p);
                cd_settle(p);
                port_up(p);
            }
        } else
            ghc = (v & 2) | 1u << 31;
        ahci_irq();
        return;
    }
    if (r == 8) { // the port's own status must be cleared first; a message repeats if something is left
        if (pd[SATA].c[0x34])
            intx(&pd[SATA], 0);
        ahci_irq();
        return;
    }
    if (r < 0x100 || r >= 0x100 + NPORT * 0x80)
        return;
    Port *p = &port[(r - 0x100) >> 7];
    if (p >= port + 5 && !p->cd)
        return;
    switch (r & 0x7f) {
    case 0x00: p->clb = v & ~1023u; return;
    case 0x04: p->clbu = v; return;
    case 0x08: p->fb = v & ~255u; return;
    case 0x0c: p->fbu = v; return;
    case 0x10: p->is &= ~v; ahci_irq(); return;
    case 0x14: p->ie = v; ahci_irq(); return;
    case 0x18: {
        u32 old = p->cmd;
        p->cmd = (p->cmd & 0xdf00) | (v & 0xf600001f & ~8u); // the running command's slot (CCS) stays
        if (!(v & 1))
            p->cmd &= ~0x9f00u;
        else if (!(old & 1)) // a list that stopped at a failed command starts again only when ST does
            p->cmd |= 0x8000;
        p->cmd = v & 0x10 ? p->cmd | 0x4000 : p->cmd & ~0x4000u;
        if (!(v & 1)) {
            p->ci = p->sact = 0, p->next = 0;
            if (p->flushing)
                flush_forget(p), p->tfd = 0x50;
        }
        if (v & 0x10 && !(old & 0x10))
            port_up(p);
        if (v >> 28 == 1)
            p->cmd &= 0x0fffffff;
        port_run(p);
        return;
    }
    case 0x2c:
        if ((v & 15) == 1 && (p->sctl & 15) != 1) // the reset begins: a flush that ends during it answers nobody
            p->ci = p->sact = 0, flush_forget(p);
        if ((p->sctl & 15) == 1 && (v & 15) != 1)
            p->ci = p->sact = 0, flush_forget(p), cd_settle(p), port_up(p), p->serr |= 1 << 26, p->is |= 1 << 6;
        p->sctl = v;
        return;
    case 0x30: p->serr &= ~v; if (!p->serr) p->is &= ~(1u << 6 | 1u << 22); return;
    case 0x34: p->sact |= v; return;
    case 0x38:
        if (disk_rerun) // before the new bits, which it would take for commands of the snapshot
            disk_restart();
        p->ci |= v;
        port_run(p);
        return;
    }
}

/* ---- display: the Bochs interface ---- */
static u16 vbe[16] = {0xb0c5};
static u16 vbe_ix;
static u8 vga_plane[4][0x40000]; // see vgatext.h
static u32 gop_vram_64k; // when SF_GOP_FIT=1: cap VBE_DISPI_INDEX_VIDEO_MEMORY_64K to SF_DISPLAY (so GOP stops there)
static u8 vga_mmio[4096];
static u32 fb_at, fb_len = Q35_FB; // fb_len changes only while fb_at is 0
static pthread_mutex_t vbe_mu = PTHREAD_MUTEX_INITIALIZER;
static void fb_set(u64 a, u64 n) {
    for (int k = 0; k < ncpu; k++)
        if (cpus[k])
            cpus[k]->fb_size = 0, cpus[k]->fb_pa = a, cpus[k]->fb_size = n;
}
static int ranges_hit(u64 a, u64 b, u64 c, u64 d) { return a < d && c < b; }
static int fb_base_ok(u32 a) { // a framebuffer BAR must land in free PCI hole, clear of everything else
    if (!a)
        return 1;
    u64 b = a + (u64)fb_len;
    if (a < cpu->ramsize || (a & 0xffffff) || b > 0xfec00000)
        return 0;
    if (vars && vars_size && ranges_hit(a, b, vars_pa, vars_pa + vars_size))
        return 0;
    if (cpu->rom_size && ranges_hit(a, b, cpu->rom_pa, cpu->rom_pa + cpu->rom_size))
        return 0;
    u32 e = ecam();
    if (e && ranges_hit(a, b, e, (u64)e + 0x10000000))
        return 0;
    for (int k = 0; k < NPCI; k++) {
        if (!pd[k].present)
            continue;
        for (int i = 0; i < 6; i++) {
            u32 at = (k == VGA && i == 0) || !pd[k].barsz[i] ? 0 : bar(&pd[k], i);
            if (at && ranges_hit(a, b, at, (u64)at + pd[k].barsz[i]))
                return 0;
        }
    }
    return 1;
}
static void vga_moved(void) {
    int moved = 0;
    u32 a = bar(&pd[VGA], 0);
    pthread_mutex_lock(&vbe_mu);
    if (a != fb_at && (!a || fb_base_ok(a))) {
        if (fb_at) {
            if (a)
                memcpy(cpu->ram + a, cpu->ram + fb_at, fb_len);
            hv_map(cpu, fb_at, fb_len, 0);
            fb_set(0, 0);
            moved = 1;
        }
        if (a) {
            hv_map(cpu, a, fb_len, 2);
            fb_set(a, fb_len);
        }
        fb_at = a;
        if (moved)
            jit_remap();
        LOG(1, "display memory at %x\n", a);
    }
    pthread_mutex_unlock(&vbe_mu);
}
static u16 vbe_rd(int ix) { // callers hold vbe_mu
    if (ix < 0 || ix >= 16)
        return 0;
    if (ix == 10)
        return gop_vram_64k ? (u16)gop_vram_64k : (u16)(fb_len >> 16);
    if ((vbe[4] & 2) && ix >= 1 && ix <= 3) // capabilities
        return (u16[]){2560, 1600, 32}[ix - 1];
    return vbe[ix];
}
static u16 vbe_peek(int ix) { return ix >= 0 && ix < 16 ? vbe[ix] : 0; }
static void vbe_wr(int ix, u16 v) { // callers hold vbe_mu
    if (legacy && !ix && v >= 0xb0c0 && v <= 0xb0c5) // the VGA BIOS looks for the interface by reading back the version it asks for
        vbe[0] = v;
    if (ix <= 0 || ix == 10 || ix >= 11)
        return;
    if (ix == 1) {
        u16 old = vbe[1];
        vbe[1] = v;
        if (!vbe[6] || vbe[6] == old)
            vbe[6] = v;
        return;
    }
    if (legacy && ix == 4 && v & 1 && !(vbe[4] & 1)) // a new mode starts without panning
        vbe[6] = vbe[1], vbe[8] = vbe[9] = 0;
    vbe[ix] = v;
    if (ix == 4) {
        if (legacy && (v & 0x81) == 1 && vbe[3] == 4)
            memset(vga_plane, 0, sizeof vga_plane);
        if ((v & 1) && !vbe[6])
            vbe[6] = vbe[1];
        LOG(1, "display %dx%dx%d%s\n", vbe[1], vbe[2], vbe[3], v & 1 ? "" : " off");
        if ((v & 1) && !(v & 0x80) && fb_at)
            memset(cpu->ram + fb_at, 0, Q35_FB_OLD); // where a picture can be; the rest is our driver's, which draws before it shows
    }
}
static void vbe_io(int ix, int wr, u64 *v) {
    pthread_mutex_lock(&vbe_mu);
    if (!wr)
        *v = vbe_rd(ix);
    else
        vbe_wr(ix, (u16)*v);
    pthread_mutex_unlock(&vbe_mu);
}
static void vbe_reg(u32 off, int n, int wr, u64 *v) {
    u8 *p = (u8 *)v;
    int start = off - 0x500, end = start + n > 0x20 ? 0x20 : start + n;
    pthread_mutex_lock(&vbe_mu);
    if (wr) {
        for (int ix = start / 2; ix * 2 < end; ix++) {
            u16 x = vbe_peek(ix);
            for (int k = ix * 2; k < ix * 2 + 2; k++)
                if (k >= start && k < end)
                    x = (u16)((x & ~(0xffu << (k - ix * 2) * 8)) | (u16)((u8)p[k - start] << (k - ix * 2) * 8));
            vbe_wr(ix, x);
        }
    } else {
        memset(p, 0, n);
        for (int k = start; k < end; k++) {
            u16 x = vbe_rd(k / 2);
            p[k - start] = (u8)(x >> (k & 1) * 8);
        }
    }
    pthread_mutex_unlock(&vbe_mu);
}
static int vbe_mode(u32 *w, u32 *h, u32 *pitch, u64 *off) { // callers hold vbe_mu
    if (!(vbe[4] & 1) || vbe[3] != 32 || !vbe[1] || !vbe[2])
        return 0;
    u32 vw = vbe[6] > vbe[1] ? vbe[6] : vbe[1];
    if (vbe[8] > vw || vbe[1] > vw - vbe[8])
        return 0;
    u64 p = (u64)vw * 4, o = (u64)vbe[9] * p + (u64)vbe[8] * 4;
    if (o > fb_len || p * vbe[2] > fb_len - o)
        return 0;
    *w = vbe[1], *h = vbe[2], *pitch = (u32)p, *off = o;
    return 1;
}
/* For our own Windows driver (drv/sfdisp.c): a message at each refresh while R_VSYNC is on, and a pointer that the Mac draws. */
static struct { volatile u32 vsync; u32 x, y, on, size, off, serial; } disp;
static volatile int tick_due;
static pthread_mutex_t tick_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tick_cv = PTHREAD_COND_INITIALIZER;
static u32 disp_w = 1280, disp_h = 800, disp_hz = 60; // HZ in the environment
static u32 disp_wh = 1280 | 800 << 16;  // what R_NATIVE reads: one value, so width and height never tear
static volatile u32 disp_changes;           // of disp_w and disp_h, which our driver reads as R_NATIVE
static volatile int disp_roomy, disp_seen, disp_native_due, disp_pct = 100; // disp_seen: our driver has started since the last reset; disp_roomy: it uses all of the display's memory (SFR_VERSION written 2); disp_pct: guest pixels to a point of the Mac's, in percent
static volatile int disp_change_due, disp_follows; // disp_follows: our driver is there and replugs its monitor on a change
static int tick_started;
static u32 hz_get(void) { return __atomic_load_n(&disp_hz, __ATOMIC_ACQUIRE); }
static u64 vblank_ns(void) { u32 hz = hz_get(); return 1000000000ull / (hz ? hz : 60); }
/* The guest's refresh keeps its own rate but follows the Mac's display: q35_display_tick() moves vblank_off, where in a period it comes.
 * Without that their distance was luck: when the guest's frames came just around the moment the window looks for one, up to a
 * fifth of them were replaced before anybody saw them. While the window gets no ticks (hidden, or none) the refresh runs on alone. */
static u64 vblank_off;
static u64 vblank_after(u64 now) { u64 t = vblank_ns(); return now - (now + t - __atomic_load_n(&vblank_off, __ATOMIC_RELAXED) % t) % t + t; }
static u64 vblank_next(u64 now, u64 last) { // never two close together, when vblank_off has just moved on
    u64 t = vblank_ns(), due = vblank_after(now);
    return last && due < last + t / 2 ? due + t : due;
}
/* How long before the window takes a picture. Windows 11 flips 1.3 to 5 ms after its refresh. Measured with numbered frames at 60 and 120 Hz:
 * 3.3 ms lost 5% of them at 120 Hz, none at all up to 19%; 5.5 ms and more about 1%, and each further ms is a ms of delay. */
static u64 vblank_lead(u64 less) { return less < 8000000 ? less * 3 / 4 : 6000000; }
void q35_display_tick(u64 at, u64 period) { // the main thread, when the window takes a picture: the display's last refresh, and its period
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SF_VBLANK_LOCK");
        on = !e || strcmp(e, "0");
    }
    u64 t = vblank_ns(), less = t < period ? t : period, more = t < period ? period : t;
    if (!on || less < 1000000)
        return;
    u64 n = (more + less / 2) / less, even = n * less; // a 50 Hz display cannot lead a 60 Hz guest
    if (n > 8 || (even > more ? even - more : more - even) > less / 100)
        return;
    u64 off = __atomic_load_n(&vblank_off, __ATOMIC_RELAXED) % t;
    s64 err = (s64)(((at + t - off) % t + less - vblank_lead(less)) % less), most = (s64)(t / 50);
    if (err > (s64)less / 2)
        err -= (s64)less;
    err /= 8; // gently: Windows measures its refresh
    err = err > most ? most : err < -most ? -most : err;
    __atomic_store_n(&vblank_off, (u64)((s64)(off + t) + err) % t, __ATOMIC_RELAXED);
}
u32 q35_hz(void) { return hz_get(); }
static void pos_on_resize(void);
/* Windows keeps three pictures of the screen in the memory our driver gives it, and shows black when they do not fit. Drivers
 * before 2.0.0.7 give it 40 MiB. A larger window gets the largest size of its shape that fits, and the Mac scales it. */
static void fit_screen(int *w, int *h, int *pct) {
    double most = __atomic_load_n(&disp_roomy, __ATOMIC_ACQUIRE) ? 3840 * 2160 : 3400000, n = (double)*w * *h;
    if (*w > 4088) // more than an EDID can say
        *w = 4088, n = (double)*w * *h;
    if (n <= most)
        return;
    double f = sqrt(most / n);
    *w = (int)(*w * f) & ~7, *h = (int)(*h * f) & ~1, *pct = (int)(*pct * f);
}
int q35_native_due(void) { return __atomic_exchange_n(&disp_native_due, 0, __ATOMIC_ACQ_REL); }
void q35_native(int w, int h, int pct) { // the window's size: our driver gives Windows a monitor of that size, pct 200 on a Retina screen
    w &= ~7, h &= ~1;
    w = w < 800 ? 800 : w > 4096 ? 4096 : w, h = h < 600 ? 600 : h > 2304 ? 2304 : h;
    if (__atomic_load_n(&disp_follows, __ATOMIC_ACQUIRE))
        fit_screen(&w, &h, &pct);
    pct = pct < 100 ? 100 : pct > 400 ? 400 : pct;
    int same_pct = __atomic_exchange_n(&disp_pct, pct, __ATOMIC_ACQ_REL) == pct;
    static int told; // a window of the size we begin with is news to Windows XP, which starts with a mode of its own
    int first = legacy && !told;
    told = 1;
    if (same_pct && (u32)w == __atomic_load_n(&disp_w, __ATOMIC_ACQUIRE) && (u32)h == __atomic_load_n(&disp_h, __ATOMIC_ACQUIRE)) {
        if (first)
            guest_native(w, h);
        return;
    }
    __atomic_store_n(&disp_w, w, __ATOMIC_RELEASE), __atomic_store_n(&disp_h, h, __ATOMIC_RELEASE);
    pos_on_resize();
    guest_native(w, h);
    __atomic_store_n(&disp_wh, (u32)w | (u32)h << 16, __ATOMIC_RELEASE);
    __atomic_fetch_add(&disp_changes, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&disp_change_due, 1, __ATOMIC_RELEASE);
    if (vgpu_on)
        vgpu_notify_display();
    LOG(2, "display: the window asks for %dx%d (%s)\n", w, h, disp_follows ? "our driver follows" : "no driver yet");
    pc_kick();
}
int q35_follows(void) { // Windows XP (legacy): the guest tools set the size, whichever display driver it has
    return disp_follows || guest_follows() || (legacy && guest_tools_connected()) || (vgpu_on && vgpu_follows());
}
static void *tick_thread(void *a) {
    (void)a;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    u64 last = 0;
    for (;;) {
        pthread_mutex_lock(&tick_mu);
        while (!disp.vsync)
            pthread_cond_wait(&tick_cv, &tick_mu);
        pthread_mutex_unlock(&tick_mu);
        u64 now = host_ns();
        usleep((vblank_next(now, last) - now) / 1000 + 1);
        pthread_mutex_lock(&tick_mu);
        last = disp.vsync ? host_ns() : 0;
        if (disp.vsync)
            render_vsync(), tick_due = 1, pc_kick();
        pthread_mutex_unlock(&tick_mu);
    }
    return 0;
}
static void tick_start(void) {
    if (!tick_started)
        tick_started = 1, pthread_create(&(pthread_t){0}, 0, tick_thread, 0);
}
static void steer(void);
static void tick_poll(void) {
    Pci *p = &pd[VGA];
    int go = render_irq();
    if (tick_due) {
        tick_due = 0, go |= disp.vsync;
        steer();
    }
    if (__atomic_exchange_n(&disp_change_due, 0, __ATOMIC_ACQ_REL))
        go = 1;
    if (go && p->c[0x82] & 1 && p->c[4] & 4)
        pc_msi(get32(p->c + 0x84), get32(p->c + 0x8c) & 0xffff);
}
static void disp_started(void) { // our driver reads R_CHANGES when it starts, and at each vblank
    __atomic_store_n(&disp_follows, 1, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&disp_seen, 1, __ATOMIC_ACQ_REL))
        __atomic_store_n(&disp_native_due, 1, __ATOMIC_RELEASE);
}
static int disp_hid; // set when disp.on is written to 0 so 1->0->1 between vblanks is observed
static void disp_reg(u32 off, int wr, u64 *v) {
    u32 *r[] = {0, 0, 0, 0, &disp.x, &disp.y, &disp.on, &disp.size, &disp.off};
    int i = (off - 0x600) / 4;
    if (!wr) {
        *v = i == 0 ? 0x53464450 : i == 1 ? disp.vsync : i == 2 ? hz_get() : i == 3 ? __atomic_load_n(&disp_wh, __ATOMIC_ACQUIRE) : i < 9 ? *r[i] : i == 9 ? (disp_started(), __atomic_load_n(&disp_changes, __ATOMIC_ACQUIRE)) : i == 10 ? (u32)__atomic_load_n(&disp_pct, __ATOMIC_ACQUIRE) : 0;
        return;
    }
    if (i == 1) {
        tick_start();
        pthread_mutex_lock(&tick_mu);
        disp.vsync = *v & 1;
        pthread_cond_signal(&tick_cv);
        pthread_mutex_unlock(&tick_mu);
    } else if (i > 3 && i < 9) {
        if (i == 6 && !*v)
            __atomic_store_n(&disp_hid, 1, __ATOMIC_RELEASE);
        *r[i] = *v, disp.serial += i == 7;
    }
}
int q35_screen(Screen *s);
static void disp_hot(u32 size, int *x, int *y) { // the tip in the picture, from our Windows 7 driver; 0, 0 if not told or outside it
    u32 w = size & 0xff, h = size >> 16 & 0xff, hx = size >> 8 & 0xff, hy = size >> 24;
    int ok = hx < w && hy < h;
    *x = ok ? hx : 0, *y = ok ? hy : 0;
}
int q35_pointer(Pointer *p) {
    p->premult = p->hx = p->hy = 0; // hotspot known only from virtio-gpu and our Windows 7 driver (disp.size, 0 from the others); our Windows driver's pointer is straight alpha (WDDM color pointer); virtio-gpu sets 1
    if (vgpu_on && vgpu_pointer(p, NULL, NULL))
        return 1;
    u32 size = disp.size, w = size & 0xff, h = size >> 16 & 0xff;
    pthread_mutex_lock(&vbe_mu);
    u32 a = fb_at;
    int ok = disp.on && a && w && h && w <= 64 && h <= 64 && disp.off <= fb_len - w * h * 4;
    if (ok)
        *p = (Pointer){disp.x, disp.y, w, h, disp.serial, cpu->ram + a + disp.off, 0, 0, 0}, disp_hot(size, &p->hx, &p->hy);
    pthread_mutex_unlock(&vbe_mu);
    return ok;
}
/* An EDID 1.4 block at 0x000 of the register BAR, as Linux's bochs driver reads it on every mode probe. Its one
 * detailed timing is the window's size (R_NATIVE), so a Linux desktop can pick exactly that and leave no black bars.
 * Timings are reduced blanking at the machine's refresh rate (HZ), less where the 16-bit pixel clock would overflow. Sizes the base block cannot
 * describe (over 4095) give no EDID, so the driver keeps its standard list. */
static int edid_make(u8 e[128]) {
    u32 wh = __atomic_load_n(&disp_wh, __ATOMIC_ACQUIRE), w = wh & 0xffff, h = wh >> 16;
    memset(e, 0, 128);
    if (w < 320 || h < 200 || w > 4095 || h > 4095)
        return 0;
    static const u8 head[] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0,
                              0x4c, 0xd4, 1, 0, 0, 0, 0, 0, 1, 36, 1, 4, 0x80}; // "SFT", product 1, week 1 2026
    memcpy(e, head, sizeof head);
    u32 wmm = w * 254 / 960, hmm = h * 254 / 960; // 96 dpi
    e[21] = (u8)((wmm + 5) / 10), e[22] = (u8)((hmm + 5) / 10), e[23] = 0x78, e[24] = 0x06; // gamma 2.2, sRGB, native
    static const u8 chroma[] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    memcpy(e + 25, chroma, sizeof chroma);
    e[35] = 0x21, e[36] = 0x08; // 640x480, 800x600 and 1024x768 at 60 Hz
    for (int i = 38; i < 54; i++)
        e[i] = 1; // no standard timings
    if (legacy) { // Windows XP offers no size above the largest one listed, and its driver cannot follow the window
        static const u8 std[16] = {0x71, 0x40, 0x81, 0x40, 0x81, 0x80, 0x90, 0x40, 0x95, 0, 0xa9, 0x40, 0xb3, 0, 0xd1, 0};
        memcpy(e + 38, std, 16); // at 60 Hz: 1152x864, 1280x960, 1280x1024, 1400x1050, 1440x900, 1600x1200, 1680x1050, 1920x1200
    }
    u32 hbl = 160, hfp = 48, hsw = 32, vfp = 3, vsw = 6, vbl = h * 46 / 1621 + 1;
    if (vbl < vfp + vsw + 6)
        vbl = vfp + vsw + 6;
    // The machine's refresh rate (HZ, Essplode's Refresh rate): Linux paces its compositor by it, so at 60 a dragged
    // window trailed the Mac-drawn pointer on a 120 Hz screen. The pixel clock tops out at 655.35 MHz: a mode too big
    // for the rate asks for the fastest that fits.
    u32 hz = __atomic_load_n(&disp_hz, __ATOMIC_ACQUIRE);
    u64 total = (u64)(w + hbl) * (h + vbl);
    if (hz < 24) hz = 24;
    if (total * hz > 655350000ull) hz = (u32)(655350000ull / total);
    u64 clk = (total * hz + 9999) / 10000; // in 10 kHz
    if (clk > 65535)
        clk = 65535;
    u8 *d = e + 54;
    d[0] = (u8)clk, d[1] = (u8)(clk >> 8);
    d[2] = (u8)w, d[3] = (u8)hbl, d[4] = (u8)((w >> 8) << 4 | hbl >> 8);
    d[5] = (u8)h, d[6] = (u8)vbl, d[7] = (u8)((h >> 8) << 4 | vbl >> 8);
    d[8] = (u8)hfp, d[9] = (u8)hsw, d[10] = (u8)((vfp & 15) << 4 | (vsw & 15));
    d[11] = (u8)((hfp >> 8) << 6 | (hsw >> 8) << 4 | (vfp >> 4) << 2 | vsw >> 4);
    d[12] = (u8)wmm, d[13] = (u8)hmm, d[14] = (u8)((wmm >> 8) << 4 | (hmm >> 8 & 15));
    d[17] = 0x1a; // digital separate sync, +hsync -vsync as reduced blanking has it
    static const u8 name[18] = {0, 0, 0, 0xfc, 0, 'E', 's', 's', 'p', 'l', 'o', 'd', 'e', '\n', ' ', ' ', ' ', ' '};
    memcpy(e + 72, name, 18);
    e[93] = e[111] = 0x10; // two dummy descriptors
    u8 sum = 0;
    for (int i = 0; i < 127; i++)
        sum += e[i];
    e[127] = (u8)-sum;
    return 1;
}
void vgpu_display_size(int *w, int *h) {
    u32 wh = __atomic_load_n(&disp_wh, __ATOMIC_ACQUIRE);
    *w = (int)(wh & 0xffff);
    *h = (int)(wh >> 16);
}
int vgpu_edid(u8 e[128]) { return edid_make(e); }
static void vga_reg(u32 off, int n, int wr, u64 *v) {
    if (off < 0x400) { // the EDID: read-only
        u8 e[128];
        if (!wr) {
            *v = 0;
            if (off < 128 && edid_make(e))
                memcpy(v, e + off, (u32)n < 128 - off ? (u32)n : 128 - off);
        }
        return;
    }
    if (off >= 0x640 && off < 0x680 && n == 4 && !(off & 3)) {
        Screen s = {0};
        if (wr && off == SFR_VERSION)
            __atomic_store_n(&disp_roomy, fb_len == Q35_FB && *v >= 2, __ATOMIC_RELEASE), __atomic_store_n(&disp_native_due, 1, __ATOMIC_RELEASE);
        else if (wr)
            q35_screen(&s), render_screen((u8 *)s.p, s.w, s.h, s.pitch), render_reg(off, *v);
        else
            *v = off == SFR_VERSION ? SF_VERSION : off == SFR_FEATURES ? SFX_READ : 0;
        return;
    }
    if (off >= 0x600 && off < 0x640 && n == 4 && !(off & 3)) {
        disp_reg(off, wr, v);
        return;
    }
    if (off >= 0x500 && off < 0x520)
        vbe_reg(off, n, wr, v);
    else if (off < 4096) {
        int m = n < (int)(4096 - off) ? n : (int)(4096 - off);
        if (wr)
            memcpy(vga_mmio + off, v, m);
        else
            *v = 0, memcpy(v, vga_mmio + off, m);
    }
}
static int vga_draw(const u8 *ram, Screen *s);
static int vbe_draw(const u8 *fb, Screen *s);
static int vga_planar(void) { return !(vbe[4] & 1) || vbe[3] == 4; } // the planes are in use: plain VGA, or 16 colors in a larger mode
static u8 vga_plane_rd(u32 at);
static void vga_plane_wr(u32 at, u8 v);
int q35_screen(Screen *s) {
    if (vgpu_on && vgpu_screen(s))
        return 1;
    pthread_mutex_lock(&vbe_mu);
    u32 a = fb_at, w, h, pitch;
    u64 off;
    int ok = a && vbe_mode(&w, &h, &pitch, &off);
    if (ok)
        s->w = w, s->h = h, s->pitch = pitch, s->p = cpu->ram + a + off, s->seq = 0, s->flush_ns = 0;
    else if (legacy)
        ok = vga_planar() ? vga_draw(cpu->ram, s) : a && vbe_draw(cpu->ram + a, s);
    pthread_mutex_unlock(&vbe_mu);
    return ok;
}
static int vga_window(u64 pa, void *b, int n, int wr) {
    if (pa - 0xa0000 >= 0x10000)
        return 0;
    u64 at = pa - 0xa0000;
    int m = n < (int)(0x10000 - at) ? n : (int)(0x10000 - at);
    pthread_mutex_lock(&vbe_mu);
    if (legacy && vga_planar()) {
        u32 bank = vbe[4] & 1 ? (vbe[5] & 3) << 16 : 0;
        for (int k = 0; k < m; k++)
            if (wr)
                vga_plane_wr(bank + at + k, ((u8 *)b)[k]);
            else
                ((u8 *)b)[k] = vga_plane_rd(bank + at + k);
        if (!wr && m < n)
            memset((u8 *)b + m, 0xff, n - m);
        pthread_mutex_unlock(&vbe_mu);
        return 1;
    }
    u32 a = fb_at;
    u64 off = ((u64)((vbe[4] & 1) ? vbe[5] : 0) << 16) + at;
    int ok = a && off <= fb_len && (u64)m <= fb_len - off;
    if (wr) {
        if (ok)
            memcpy(cpu->ram + a + off, b, m);
    } else {
        if (ok)
            memcpy(b, cpu->ram + a + off, m);
        else
            memset(b, 0xff, m);
        if (m < n)
            memset((u8 *)b + m, 0xff, n - m);
    }
    pthread_mutex_unlock(&vbe_mu);
    return 1;
}

/* ---- PS/2 ---- */
static pthread_mutex_t kmu = PTHREAD_MUTEX_INITIALIZER;
void q35_pause(int pause) {
    if (pause) {
        pthread_mutex_lock(&kmu);
        pthread_mutex_lock(&tick_mu);
    } else {
        if (vars_loaded && vars_fd >= 0)
            pwrite(vars_fd, vars, vars_size, 0);
        vars_loaded = 0;
        pthread_mutex_unlock(&tick_mu);
        pthread_mutex_unlock(&kmu);
    }
}
static u8 q[2][256]; // keyboard, mouse
static u8 qh[2], qt[2], kcmd = 0x45, kwant, kb_on = 1, kb_want, ms_on, ms_want, ms_id, ms_rate[3], ms_rep = 100, ms_res = 2, kscan = 2, kout, kport = 0xff;
static int kfull, kaux, krep = -1; // the output buffer; krep: an answer of the controller itself that waits for it
static int mdx, mdy, mdz, mbtn;
static void qput(int k, int v) {
    if ((u8)(qt[k] + 1) != qh[k])
        q[k][qt[k]++] = v;
}
static void kbd_update(void) {
    if (!kfull) {
        if (krep >= 0) // ahead of queued keys, even from a disabled keyboard
            kout = krep, krep = -1, kfull = 1, kaux = 0;
        else
            for (int k = 0; k < 2; k++)
                if (qh[k] != qt[k] && !(kcmd & (k ? 0x20 : 0x10))) {
                    kout = q[k][qh[k]++], kfull = 1, kaux = k;
                    break;
                }
    }
    int *was = kbd_was;
    for (int k = 0; k < 2; k++) {
        int on = kfull && kaux == k && kcmd >> k & 1;
        if (on != was[k])
            pc_irq(k ? 12 : 1, on), was[k] = on;
    }
}
static void ms_packet(void) {
    int x = mdx, y = mdy, z = mdz;
    x = x > 255 ? 255 : x < -255 ? -255 : x, y = y > 255 ? 255 : y < -255 ? -255 : y, z = z > 7 ? 7 : z < -7 ? -7 : z;
    mdx -= x, mdy -= y, mdz = 0;
    qput(1, 8 | mbtn | (x < 0) << 4 | (y < 0) << 5), qput(1, x), qput(1, y);
    if (ms_id)
        qput(1, z);
}
static void kb_byte(int v) { // to the keyboard
    if (kb_want && v < 0xed) { // a command byte (0xed+) starts that command instead of being a parameter
        if (kb_want == 0xf0 && v)
            kscan = v;
        qput(0, 0xfa);
        if (kb_want == 0xf0 && !v)
            qput(0, kcmd & 0x40 ? (u8[]){0x43, 0x41, 0x3f}[kscan - 1 & 3] : kscan);
        kb_want = 0;
        return;
    }
    kb_want = 0;
    switch (v) {
    case 0xff: qt[0] = qh[0]; qput(0, 0xfa), qput(0, 0xaa); kb_on = 1, kscan = 2; return;
    case 0xfe: // resend: the last byte sent is still in front of the queue, unless that is full
        if ((u8)(qt[0] + 1) != qh[0])
            qh[0]--;
        return;
    case 0xf2: qput(0, 0xfa), qput(0, 0xab), qput(0, kcmd & 0x40 ? 0x41 : 0x83); return;
    case 0xee: qput(0, 0xee); return;
    case 0xed: case 0xf0: case 0xf3: kb_want = v; break;
    case 0xf4: kb_on = 1; break;
    case 0xf5: kb_on = 0; break;
    case 0xf6: kb_on = 1; break;
    default:
        if (v < 0xed) {
            qput(0, 0xfe);
            return;
        }
    }
    qput(0, 0xfa);
}
static void ms_byte(int v) {
    if (ms_want) {
        if (ms_want == 0xf3) {
            ms_rate[0] = ms_rate[1], ms_rate[1] = ms_rate[2], ms_rate[2] = ms_rep = v;
            if (ms_rate[0] == 200 && ms_rate[1] == 100 && v == 80)
                ms_id = 3; // a wheel
        } else
            ms_res = v;
        ms_want = 0;
        qput(1, 0xfa);
        return;
    }
    switch (v) {
    case 0xff: qt[1] = qh[1]; qput(1, 0xfa), qput(1, 0xaa), qput(1, 0); ms_on = ms_id = 0, ms_rep = 100, ms_res = 2; return;
    case 0xf2: qput(1, 0xfa), qput(1, ms_id); return;
    case 0xe9: qput(1, 0xfa), qput(1, ms_on << 5 | mbtn), qput(1, ms_res), qput(1, ms_rep); return;
    case 0xeb: qput(1, 0xfa), ms_packet(); return;
    case 0xf3: case 0xe8: ms_want = v; break;
    case 0xf4: ms_on = 1; break;
    case 0xf5: ms_on = 0; break;
    case 0xf6: ms_on = 0, ms_rep = 100, ms_res = 2; break;
    }
    qput(1, 0xfa);
}
static void kbd_io(int port_, int wr, u64 *v) {
    pthread_mutex_lock(&kmu);
    if (port_ == 0x60 && !wr) {
        *v = kout;
        kfull = 0;
        if (kbd_was[kaux]) // the line drops between bytes: the interrupt is edge-triggered
            pc_irq(kaux ? 12 : 1, 0), kbd_was[kaux] = 0;
    } else if (port_ == 0x60) {
        int w = kwant, x = *v & 255;
        kwant = 0;
        if (w == 0x60)
            kcmd = x;
        else if (w == 0xd1)
            kport = x;
        else if (w == 0xd2)
            qput(0, x);
        else if (w == 0xd3)
            qput(1, x);
        else if (w == 0xd4)
            ms_byte(x);
        else
            kcmd &= ~0x10, kb_byte(x);
    } else if (!wr) {
        kbd_update();
        *v = kfull | 4 | 0x10 | (kfull && kaux) << 5;
    } else {
        int x = *v & 255;
        switch (x) {
        case 0x20: krep = kcmd; break;
        case 0x60: case 0xd1: case 0xd2: case 0xd3: case 0xd4: kwant = x; break;
        case 0xa7: kcmd |= 0x20; break;
        case 0xa8: kcmd &= ~0x20; break;
        case 0xa9: case 0xab: krep = 0; break;
        case 0xaa: krep = 0x55; break;
        case 0xad: kcmd |= 0x10; break;
        case 0xae: kcmd &= ~0x10; break;
        case 0xd0: krep = kport; break;
        case 0xfe: pc_reset(); break;
        }
    }
    kbd_update();
    LOG(3, "ps2 %s %x %llx cmd %x full %d\n", wr ? "out" : "in", port_, *v, kcmd, kfull);
    pthread_mutex_unlock(&kmu);
}
static void steer_poll(void);
void q35_poll(void) { // on the CPU's thread, after a kick
    tick_poll();
    steer_poll(); // after the frame's own steering, so a frame is not counted against a nudge that has not left yet
    if (graphics)
        gpu_poll();
    if (audio)
        hda_poll();
    if (network)
        net_poll();
    disk_poll();
    if (usb)
        xhci_poll();
    if (usb1) {
        u64 a = uhci_poll(0, pd[UHCI].c[4] & 4), b = uhci_poll(1, pd[UHCI2].c[4] & 4);
        __atomic_store_n(&pc_dev_due, a && (!b || a < b) ? a : b, __ATOMIC_RELAXED);
    }
    if (vgpu_on)
        vgpu_poll();
    pthread_mutex_lock(&kmu);
    if (ms_on && (u8)(qt[1] - qh[1]) < 32 && (mdx || mdy || mdz))
        ms_packet();
    kbd_update();
    pthread_mutex_unlock(&kmu);
}
void q35_key(int code, int down) { // a set 1 scan code; 0x100 | code: with the E0 prefix
    pthread_mutex_lock(&kmu);
    int need = code & 0x100 ? 2 : 1;
    if (kb_on && 255 - (u8)(qt[0] - qh[0]) >= need) { // E0 keys go in whole or not at all
        if (code & 0x100)
            qput(0, 0xe0);
        qput(0, (code & 0x7f) | (down ? 0 : 0x80));
    }
    pthread_mutex_unlock(&kmu);
    pc_kick();
}
static int pt_x = -1, pt_y, pt_wait, pt_lx, pt_ly, pt_stuck, pt_stuck_frames; // where the Mac's pointer wants Windows' pointer, in guest pixels
static int pt_ox, pt_oy, pt_sx, pt_sy, pt_sent_x, pt_sent_y, pt_wait0, pt_lat = 1, pt_dirty, pt_age, pt_mixed; // pt_age: frames since the last nudge; pt_mixed: a nudge was given up, so what lands may be either
static u64 pt_sent_at;
static float pt_kx = 2, pt_ky = 2;                           // pixels per count Windows gave the last nudges (its acceleration)
static int pos_miss, pos_disp_on, pos_was_ok, pos_resend, pos_was_inframe;
static enum { POS_IDLE, POS_WAITING, POS_BUSY, POS_DRAINED } pos_state;
static u64 pos_since, pos_resize_until;
static void steer_locked(int is_tick);
static void pos_on_resize(void) {
    pthread_mutex_lock(&kmu);
    pos_state = POS_IDLE, pos_miss = 0, pos_resend = 0, pos_was_inframe = 0;
    pos_resize_until = host_ns() + 5000000000ull; // allow the guest 5 s (Win10 apply_size retries up to 4.5 s) to switch modes without clamping tripping fallback
    pthread_mutex_unlock(&kmu);
}
static void send_pos(int x, int y) {
    Screen screen;
    if (guest_software_cursor() && q35_screen(&screen)) {
        // Scale against actual scanout, even if the compositor refused a resize.
        int w = screen.w, h = screen.h;
        guest_pos(x >= w - 1 ? 65535 : (u64)x * 65535 / (w - 1),
                  y >= h - 1 ? 65535 : (u64)y * 65535 / (h - 1));
    } else
        guest_pos(x, y); // the guest tools put it there exactly: no nudging
}
// Keep the first button's input device until the last button is released.
static int tablet_ready(void) {
    return usb && xhci_tablet_active(); // xhci_tablet_active() already tracks xhci.c's restored tablet flag
}
const char *q35_pointer_route(void) {
    if (guest_pos_ok()) return "tools";
    if (tablet_ready()) return "tablet";
    return "relative";
}
int q35_tablet(void) {
    if (!tablet_ready()) return 0;
    int route = window_route;
    return route ? route > 0 : !guest_pos_ok();
}
void q35_window_mouse(int x, int y, int wheel, int buttons) {
    int hid = q35_tablet();
    window_route = buttons ? (hid ? 1 : -1) : 0;
    if (hid) {
        Screen screen;
        if (x >= 0 && q35_screen(&screen))
            xhci_pointer(x, y, screen.w, screen.h, buttons, -wheel);
        else
            xhci_pointer(0, 0, 0, 0, buttons, -wheel);
        pc_kick();
    } else
        q35_mouse(0, 0, wheel, buttons);
}
void q35_point(int x, int y) {
    pthread_mutex_lock(&kmu);
    // A stream of new targets is still one wait for the guest to respond.
    int exact = x >= 0 && guest_pos_ok();
    if (!exact) {
        pos_state = POS_IDLE, pos_miss = 0, pos_was_inframe = 0;
        if (x < 0) pos_resend = 0;
        else pos_was_ok = 0;
    } else if (!disp.on) {
        pos_disp_on = 0, pos_state = POS_IDLE, pos_miss = 0, pos_was_inframe = 0, pos_resend = 1;
    } else if (pos_state == POS_IDLE) {
        pos_state = POS_WAITING;
        pos_miss = 0, pos_was_inframe = 0;
        pos_since = host_ns();
    }
    pt_x = x, pt_y = y, pt_stuck = 0, pt_stuck_frames = 0; // a nudge already on its way is waited for: no new one until it lands
    if (x < 0)
        pt_dirty = pt_wait = pt_sent_x = pt_sent_y = pt_mixed = 0;
    Screen screen;
    if (q35_tablet()) {
        pt_x = -1, pt_wait = pt_dirty = pt_sent_x = pt_sent_y = pt_mixed = 0;
        if (x >= 0 && q35_screen(&screen))
            xhci_pointer(x, y, screen.w, screen.h, -1, 0);
        pthread_mutex_unlock(&kmu);
        pc_kick();
        return;
    }
    if (x >= 0 && (exact || guest_software_cursor()))
        send_pos(x, y);
    else if (x >= 0)
        pt_dirty = 1; // let q35_poll() on the vCPU thread (serialized with disp_reg) steer without reading disp.x/disp.y here
    static u64 last;
    if (!disp.on && x >= 0 && !guest_software_cursor() && host_ns() - last > 1000000000ull)
        mdx += 1, last = host_ns(); // Windows shows its pointer once the mouse moves
    pthread_mutex_unlock(&kmu);
    pc_kick();
}
static void steer_poll(void) { // on the vCPU thread (pc_lock held): act on a fresh q35_point() immediately, serialized with disp_reg()
    pthread_mutex_lock(&kmu);
    if (pt_dirty) {
        pt_dirty = 0;
        steer_locked(0); // q35_poll sends the packet
    }
    pthread_mutex_unlock(&kmu);
}
static void steer(void) {
    pthread_mutex_lock(&kmu);
    pt_age++;
    steer_locked(1);
    pthread_mutex_unlock(&kmu);
}
static float gain(float k, int px, int counts, int at, int size) { // at: where it landed; a sample at an edge or backwards says nothing
    if (!counts || !px || (px > 0) != (counts > 0) || at <= 0 || at >= size - 1)
        return k;
    float g = (float)px / counts;
    int a = counts < 0 ? -counts : counts;
    if (a < 4) { // sub-pixel EPP (<1x) at 1-3 counts must not pull gain below 1x, while still letting a high fast-move gain decay
        g = g < 1.0f ? 1.0f : g > 8 ? 8 : g;
        return k * 0.7f + g * 0.3f;
    }
    g = g < 0.5f ? 0.5f : g > 8 ? 8 : g;
    return k * 0.4f + g * 0.6f;
}
static int counts(int gap, float k) { // slightly under the gap: overshooting at Windows' acceleration makes it ring
    float scale = (gap >= -24 && gap <= 24) ? 0.95f : 0.9f;
    float f = gap * scale / k;
    int c = (int)(f + (f >= 0 ? 0.5f : -0.5f));
    if (!c && gap)
        c = gap > 0 ? 1 : -1;
    return c > 200 ? 200 : c < -200 ? -200 : c;
}
static void steer_locked(int is_tick) { // each frame (or on a fresh q35_point under pc_lock): nudge Windows' pointer toward the target, learning its acceleration
    if (pt_x < 0 || !disp.on || !ms_on) {
        if (!disp.on) {
            pos_disp_on = 0, pos_state = POS_IDLE, pos_miss = 0, pos_was_inframe = 0;
            if (pt_x >= 0) pos_resend = 1;
        } else if (pt_x < 0)
            pos_state = POS_IDLE, pos_miss = 0, pos_resend = 0, pos_was_inframe = 0;
        return;
    }
    int hotx, hoty;
    disp_hot(disp.size, &hotx, &hoty);
    int x = disp.x + hotx, y = disp.y + hoty, moved = x != pt_lx || y != pt_ly;
    if (!is_tick && pt_wait && pt_sent_x && pt_sent_y && (x == pt_ox) != (y == pt_oy))
        return; // Windows writes x, then y: perhaps between the two. The frame's own steering goes on if y stays
    pt_lx = x, pt_ly = y;
    int ok = guest_pos_ok();
    if (!pos_disp_on || __atomic_exchange_n(&disp_hid, 0, __ATOMIC_ACQ_REL)) {
        pos_disp_on = 1;
        pos_state = POS_IDLE, pos_miss = 0, pos_was_inframe = 0;
        pos_resend = 1;
    }
    if (ok && !pos_was_ok)
        pos_was_ok = 1, pos_resend = 1;
    else if (!ok)
        pos_was_ok = 0;
    if (ok) {
        pt_wait = pt_sent_x = pt_sent_y = pt_stuck = pt_stuck_frames = pt_mixed = 0; // the tools place the pointer: a nudge from before them teaches nothing
        int hx = 0, hy = 0, known = hotx || hoty || guest_cursor_hot(&hx, &hy);
        long ex = (long)pt_x - x, ey = (long)pt_y - y;
        u32 size = disp.size;
        if (known)
            ex -= hx, ey -= hy;
        u64 now = host_ns();
        int busy = guest_pos_busy();
        int hz = (int)hz_get(), limit = hz > 60 ? hz : 60;
        if ((ex >= -2 && ex <= 2 && ey >= -2 && ey <= 2) ||
            (!known && ex >= 0 && ey >= 0 && ex < (size & 0xff) && ey < (size >> 16 & 0xff)))
            pos_miss = 0, pos_state = POS_IDLE, pos_resend = 0, pos_was_inframe = 0;
        else if (pos_resend) {
            pos_resend = 0, pos_miss = 0, pos_was_inframe = 0;
            pos_state = POS_WAITING, pos_since = now;
            send_pos(pt_x, pt_y); // pos_ok or disp.on just recovered: deliver the pending target now
        } else if (moved || pos_state == POS_IDLE) {
            pos_miss = 0, pos_was_inframe = 0, pos_state = POS_WAITING;
            pos_since = now;
        } else if (busy) {
            if (busy > 1)
                pos_was_inframe = 1;
            if (pos_state == POS_WAITING || (busy > 1 && pos_state == POS_DRAINED))
                pos_state = POS_BUSY;
        } else if (pos_state == POS_BUSY) {
            // Allow delivery after a blocked sender, once per stall (and again after a blocking non-POS frame).
            pos_state = POS_DRAINED;
            pos_since = now;
            if (pos_was_inframe)
                pos_miss = 0, pos_was_inframe = 0;
        } else if (now < pos_resize_until) {
            pos_miss = 0, pos_since = now;
        } else if (now - pos_since >= 100000000) {
            int m = ++pos_miss;
            if (m == limit / 4 || m == limit / 2 || m == 3 * limit / 4)
                send_pos(pt_x, pt_y);
            else if (m >= limit)
                guest_pos_off(pos_miss), pos_state = POS_IDLE, pos_miss = pt_wait = pos_was_ok = pos_resend = pos_was_inframe = 0;
        }
        if (guest_pos_ok())
            return;
    }
    int hz = (int)hz_get(), giveup = (hz > 60 ? hz : 60) * 3 / 2; // ~1.5 s wall-clock before giving up
    if (pt_wait) {
        if (moved) { // the nudge landed: learn from the total counts sent since pt_ox/pt_oy
            int dw = (int)__atomic_load_n(&disp_w, __ATOMIC_ACQUIRE), dh = (int)__atomic_load_n(&disp_h, __ATOMIC_ACQUIRE);
            int lat = pt_wait0 - pt_wait;
            if (lat > pt_lat) pt_lat = lat;
            else if (pt_lat > lat && pt_lat > 1) pt_lat--;
            if (!pt_mixed)
                pt_kx = gain(pt_kx, x - pt_ox, pt_sent_x, x, dw), pt_ky = gain(pt_ky, y - pt_oy, pt_sent_y, y, dh);
            if ((x <= 0 || x >= dw - 1) && (pt_x - x) * pt_sent_x < -2 && pt_kx < 8) // went past the target into an edge, where gain() could not measure it
                pt_kx *= 2;
            if ((y <= 0 || y >= dh - 1) && (pt_y - y) * pt_sent_y < -2 && pt_ky < 8)
                pt_ky *= 2;
            pt_wait = 0, pt_stuck = 0, pt_stuck_frames = 0, pt_sent_x = 0, pt_sent_y = 0, pt_mixed = 0;
        } else if (mdx || mdy)
            return; // the packet has not left yet
        else if (!is_tick) {
            int tiny = pt_sx >= -2 && pt_sx <= 2 && pt_sy >= -2 && pt_sy <= 2;
            if (!tiny || !pt_age || (pt_age < 2 && host_ns() - pt_sent_at < 8000000))
                return; // still on its way
            pt_sent_x = pt_sent_y = 0, pt_mixed = 1; // a nudge of 1-2 counts, a frame old, may have moved nothing: a new target does not wait for it
        } else {
            pt_stuck_frames++;
            if (--pt_wait)
                return;
            pt_stuck++; // waited with no movement: an edge/clip, or sub-pixel EPP swallowed a tiny nudge
            pt_sent_x = pt_sent_y = 0; // those counts went nowhere: the next nudge is measured alone
        }
    } else if (moved)
        pt_stuck = 0, pt_stuck_frames = 0, pt_sent_x = 0, pt_sent_y = 0; // it moved on its own (or late): steer again
    if (mdx || mdy) // never while a packet is still unflushed; one on its way is waited for above
        return;
    int dx = pt_x - x, dy = pt_y - y;
    if ((dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1) || pt_stuck_frames >= giveup) // close enough, or stuck for ~1.5 s
        return;
    pt_sx = counts(dx, pt_kx), pt_sy = counts(dy, pt_ky);
    if (pt_stuck) { // retry after a tiny nudge produced 0 px under sub-pixel EPP: step up counts without corrupting gain
        int bump = pt_stuck > 2 ? 2 : pt_stuck;
        if (pt_sx >= -2 && pt_sx <= 2 && pt_sx) pt_sx += pt_sx > 0 ? bump : -bump;
        if (pt_sy >= -2 && pt_sy <= 2 && pt_sy) pt_sy += pt_sy > 0 ? bump : -bump;
    }
    if (!pt_sent_x && !pt_sent_y)
        pt_ox = x, pt_oy = y;
    pt_sent_x += pt_sx, pt_sent_y += pt_sy;
    mdx += pt_sx, mdy -= pt_sy; // q35_mouse's dy is up
    pt_age = 0, pt_sent_at = host_ns();
    int big = pt_sx < -2 || pt_sx > 2 || pt_sy < -2 || pt_sy > 2;
    pt_wait = pt_wait0 = big ? 30 : (pt_lat + 3 > 30 ? 30 : pt_lat + 3);
}
#ifdef Q35_TEST
u64 q35_test_vblank_ns(void) { return vblank_ns(); }
u64 q35_test_vblank_after(u64 now) { return vblank_after(now); }
u64 q35_test_vblank_next(u64 now, u64 last) { return vblank_next(now, last); }
void q35_test_vblank_free(void) { vblank_off = 0; }
void q35_test_frame(void) { tick_due = 1; q35_poll(); } // one refresh tick synchronously: steer, then flush one mouse packet
#endif
void q35_mouse(int dx, int dy, int wheel, int buttons) { // dy up
    pthread_mutex_lock(&kmu);
    mdx += dx, mdy += dy, mdz += wheel;
    if (buttons != mbtn) {
        if (ms_on && (mdx || mdy))
            ms_packet();
        mbtn = buttons;
        if (ms_on)
            ms_packet();
    }
    pthread_mutex_unlock(&kmu);
    pc_kick();
}

/* ---- the map ---- */
static int gpu_bar(u32 a) {
    if (a < 0x80000000 || a < cpu->ramsize || a >= 0xfec00000 || (fb_at && a - fb_at < fb_len) ||
        (a >= Q35_ECAM && a < Q35_ECAM + 0x10000000u) ||
        (u64)a + 4096 > (vars ? vars_pa : cpu->rom_pa))
        return 0;
    for (int k = 0; k < NPCI; k++)
        if (k != GPU)
            for (int i = 0; i < 6; i++)
                if (pd[k].barsz[i] && a - bar(&pd[k], i) < pd[k].barsz[i])
                    return 0;
    return 1;
}
static int mmio(CPU *c, u64 pa, void *b, int n, int wr) {
    u64 e = ecam(), v = 0;
    u32 a;
    if (e && pa - e < 0x10000000) {
        if (n > 8)
            return 0;
        if (wr)
            memcpy(&v, b, n);
        pci_cfg(pa >> 20 & 255, pa >> 12 & 255, pa & 4095, n, wr, &v);
        if (!wr)
            memcpy(b, &v, n);
        return 1;
    }
    if (graphics && (a = bar(&pd[GPU], 0)) && pa - a < 4096 && gpu_bar(a)) {
        gpu_mmio(pa - a, b, n, wr, pd[GPU].c[4] & 4);
        return 1;
    }
    if (audio && (a = bar(&pd[HDA], 0)) && pa - a < 0x4000) {
        hda_mmio(pa - a, b, n, wr);
        return 1;
    }
    if (network) {
        if ((a = bar(&pd[NIC], 0)) && pa - a < NET_REGS)
            return net_mmio(0, pa - a, b, n, wr);
        if ((a = bar(&pd[NIC], 3)) && pa - a < NET_MSIX)
            return net_mmio(3, pa - a, b, n, wr);
    }
    if (usb && (a = bar(&pd[XHCI], 0)) && pa - a < XHCI_REGS) {
        xhci_mmio(pa - a, b, n, wr);
        return 1;
    }
    if (vgpu_on && (a = bar(&pd[VGPU], 4)) && pa - a < VGPU_BAR_SIZE) {
        vgpu_mmio(pa - a, b, n, wr);
        return 1;
    }
    if ((a = bar(&pd[SATA], 5)) && pa - a < 0x1000) {
        for (int k = 0; k < n; k += 4) {
            u32 x = 0;
            if (wr) {
                memcpy(&x, (u8 *)b + k, n - k < 4 ? n - k : 4);
                ahci_wr((pa - a + k) & ~3u, x << (pa & 3) * 8);
            } else {
                x = ahci_rd((pa - a + k) & ~3u) >> (pa & 3) * 8;
                memcpy((u8 *)b + k, &x, n - k < 4 ? n - k : 4);
            }
        }
        return 1;
    }
    if ((a = bar(&pd[VGA], 2)) && pa - a < 0x1000 && n <= 8) {
        if (wr)
            memcpy(&v, b, n);
        vga_reg(pa - a, n, wr, &v);
        if (!wr)
            memcpy(b, &v, n);
        return 1;
    }
    if (vga_window(pa, b, n, wr))
        return 1;
    if (vars && pa - vars_pa < vars_size) {
        flash(pa - vars_pa, b, n, wr);
        return 1;
    }
    if (pc_mmio(c, pa, b, n, wr))
        return 1;
    LOG(1, "nothing at %llx (%s, rip %llx)\n", pa, wr ? "write" : "read", c->rip);
    return 0;
}
/* Legacy VGA registers (0x3b4/0x3b5/0x3ba, 0x3c0-0x3cf, 0x3d4/0x3d5/0x3da): state only, so the guest reads back what
   it wrote. Windows 7's VGA driver probes the graphics controller index (0x3ce) before it calls Int 10h (the
   firmware's VBE shim); with no answer it decides there is no VGA and never leaves the boot screen. Nothing is
   drawn from these registers: the picture still comes from the linear frame buffer. */
typedef struct {
    u8 seq[256], gc[256], crtc[256], attr[32], dac[256][3], si, gi, ci, ai, aff, misc, mask, dr, dw, dn, dmode, st;
} VgaRegs;
static VgaRegs vgar;
#include "vgatext.h"
static u64 vga_legacy(u32 p, int n, int wr, u64 v) {
    if (n == 2 && (p == 0x3c4 || p == 0x3ce || p == 0x3d4 || p == 0x3b4)) { // a word: the index, then its data
        if (wr) {
            vga_legacy(p, 1, 1, v & 255);
            return vga_legacy(p + 1, 1, 1, v >> 8 & 255);
        }
        return vga_legacy(p, 1, 0, 0) | vga_legacy(p + 1, 1, 0, 0) << 8;
    }
    u8 b = v;
    switch (p) {
    case 0x3c0: // attribute controller: one port, an index/data flip-flop that a read of 0x3?a resets
        if (!wr)
            return vgar.ai;
        if (!vgar.aff)
            vgar.ai = b & 0x3f;
        else
            vgar.attr[vgar.ai & 31] = b;
        vgar.aff ^= 1;
        return 0;
    case 0x3c1: return vgar.attr[vgar.ai & 31];
    case 0x3c2: // write: miscellaneous output; read: input status 0 (bit 4, the switch sense, set)
        if (wr)
            vgar.misc = b;
        return 0x10;
    case 0x3cc: return vgar.misc;
    case 0x3c4: if (wr) vgar.si = b; return vgar.si;
    case 0x3c5: if (wr) vgar.seq[vgar.si] = b; return vgar.seq[vgar.si];
    case 0x3ce: if (wr) vgar.gi = b; return vgar.gi;
    case 0x3cf: if (wr) vgar.gc[vgar.gi] = b; return vgar.gc[vgar.gi];
    case 0x3b4: case 0x3d4: if (wr) vgar.ci = b; return vgar.ci;
    case 0x3b5: case 0x3d5: if (wr) vgar.crtc[vgar.ci] = b; return vgar.crtc[vgar.ci];
    case 0x3c6: if (wr) vgar.mask = b; return vgar.mask;
    case 0x3c7: // write: the DAC read index; read: the DAC state (3 after a read index, 0 after a write index)
        if (wr)
            vgar.dr = b, vgar.dn = 0, vgar.dmode = 3;
        return vgar.dmode;
    case 0x3c8:
        if (wr)
            vgar.dw = b, vgar.dn = 0, vgar.dmode = 0;
        return vgar.dw;
    case 0x3c9: { // DAC data: red, green, blue, then the index moves on
        u8 *e = vgar.dac[wr ? vgar.dw : vgar.dr], r = 0;
        if (wr)
            e[vgar.dn] = legacy && (vbe[4] & 0x21) == 0x21 ? b : b & 63; // 8 bits a color when the VBE interface says so
        else
            r = e[vgar.dn];
        if (++vgar.dn >= 3) {
            vgar.dn = 0;
            if (wr)
                vgar.dw++;
            else
                vgar.dr++;
        }
        return r;
    }
    case 0x3ba: case 0x3da: // read: input status 1, which resets the flip-flop; retrace bits (0, 3) toggle so polls end
        if (wr)
            return 0; // feature control: ignored
        vgar.aff = 0;
        return vgar.st ^= 9;
    }
    return ~0ull;
}
static u64 io(CPU *c, u32 p, int n, int wr, u64 v) {
    if (legacy && ide_io(p, n, wr, &v))
        return v;
    switch (p) {
    case 0x60: case 0x64: kbd_io(p, wr, &v); return v;
    case 0x3b4: case 0x3b5: case 0x3ba: case 0x3c0 ... 0x3cf: case 0x3d4: case 0x3d5: case 0x3da:
        return vga_legacy(p, n, wr, v);
    case 0x92: return 2;
    case 0xcf8:
        if (n == 4) {
            if (wr)
                cf8 = v;
            return cf8;
        }
        break;
    case 0xcfc ... 0xcff:
        if (!(cf8 >> 31))
            return ~0ull;
        pci_cfg(cf8 >> 16 & 255, cf8 >> 8 & 255, (cf8 & 0xfc) | (p & 3), n, wr, &v);
        return v;
    case 0x510:
        if (wr)
            fw_sel = v & 0xffff, fw_off = 0;
        return 0;
    case 0x511: return wr ? 0 : fw_byte();
    case 0x514:
        if (wr)
            fw_dma = (u64)__builtin_bswap32(v) << 32;
        return 0x554d4551; // "QEMU CFG", big-endian
    case 0x518:
        if (wr)
            fw_dma |= __builtin_bswap32(v), fw_run(), fw_dma = 0;
        return 0x47464320;
    case 0x402: { // the firmware's log
        static int sol;
        if (wr && log_ && getenv("FW_LOG")) {
            if (!sol)
                fputs("fw: ", stderr);
            fputc((int)v, stderr);
            sol = v == '\n';
        }
        return 0xe9;
    }
    case 0x1ce: if (wr) vbe_ix = v & 0xffff; return vbe_ix;
    case 0x1cf: case 0x1d0: vbe_io(vbe_ix, wr, &v); return v;
    }
    u32 a;
    if (network && (a = bar(&pd[NIC], 2)) && p - a < 32)
        return net_io(p - a, wr, v);
    for (int k = 0; usb1 && k < UHCI_N; k++)
        if ((a = bar(&pd[UHCI + k], 4)) && p - a < UHCI_REGS && p - a + (u32)n <= UHCI_REGS)
            return uhci_io(k, p - a, n, wr, (u32)v);
    if (battery_io(p, n, wr, &v))
        return v;
    if (pc_io(c, p, n, wr, &v))
        return v;
    LOG(2, "port %x %s %llx\n", p, wr ? "write" : "read", v);
    return ~0ull;
}

static int ahci_wr_fast_ok(u32 r) {
    if (r == 4 || r == 8)
        return 0; // GHC and HBA_IS call ahci_irq() (and GHC reset writes FIS to guest RAM)
    if (r >= 0x100 && r < 0x100 + NPORT * 0x80) {
        u32 pr = r & 0x7f;
        if (pr == 0x10 || pr == 0x14 || pr == 0x18 || pr == 0x2c || pr == 0x38)
            return 0; // PxIS/PxIE call ahci_irq(); PxCMD/PxSCTL/PxCI can run DMA or disk I/O
    }
    return 1;
}
// Fast MMIO for translated code: never blocks on any mutex (dev_mu, mu, vbe_mu), never calls jit_out,
// never delivers/wakes interrupts, and never touches guest RAM (DMA) or host I/O.
int q35_mmio_fast(CPU *c, u64 pa, u64 *v, int n, int wr) {
    if (pc_mmio_fast(c, pa, v, n, wr))
        return 1;
    if (n <= 0 || n > 8 || pa >> 12 == 0xfee00 || (pc_hpet && pa >= 0xfed00000ull && pa < 0xfed00400ull))
        return 0;
    if (!pc_trylock())
        return 0;
    int ok = 0;
    u64 e = ecam();
    u32 a;
    if (e && pa - e < 0x10000000) {
        u32 off = (u32)(pa - e);
        if (!wr && pa - e + (u64)n <= 0x10000000 && !((off & 3) && (off & 3) + (u32)n > 4)) {
            u64 x = 0;
            pci_cfg(pa >> 20 & 255, pa >> 12 & 255, pa & 4095, n, 0, &x);
            *v = x;
            ok = 1;
        }
        goto out;
    }
    if ((graphics && (a = bar(&pd[GPU], 0)) && pa - a < 4096 && gpu_bar(a)) ||
        (audio && (a = bar(&pd[HDA], 0)) && pa - a < 0x4000))
        goto out;
    if (network) {
        if ((a = bar(&pd[NIC], 0)) && pa - a < NET_REGS) {
            if (pa - a + (u64)n <= NET_REGS)
                ok = net_mmio_fast(0, (u32)(pa - a), v, n, wr);
            goto out;
        }
        if ((a = bar(&pd[NIC], 3)) && pa - a < NET_MSIX) {
            if (pa - a + (u64)n <= NET_MSIX)
                ok = net_mmio_fast(3, (u32)(pa - a), v, n, wr);
            goto out;
        }
    }
    if ((usb && (a = bar(&pd[XHCI], 0)) && pa - a < XHCI_REGS) ||
        (vgpu_on && (a = bar(&pd[VGPU], 4)) && pa - a < VGPU_BAR_SIZE))
        goto out;
    if ((a = bar(&pd[SATA], 5)) && pa - a < 0x1000) {
        u32 off = (u32)(pa - a);
        if (pa - a + (u64)n > 0x1000 || ((off & 3) && (off & 3) + (u32)n > 4))
            goto out;
        u64 xv = wr ? *v : 0;
        if (wr) {
            for (int k = 0; k < n; k += 4)
                if (!ahci_wr_fast_ok((off + (u32)k) & ~3u))
                    goto out;
            for (int k = 0; k < n; k += 4) {
                u32 x = 0;
                memcpy(&x, (u8 *)&xv + k, n - k < 4 ? n - k : 4);
                ahci_wr((off + (u32)k) & ~3u, x << (off & 3) * 8);
            }
        } else {
            for (int k = 0; k < n; k += 4) {
                u32 x = ahci_rd((off + (u32)k) & ~3u) >> (off & 3) * 8;
                memcpy((u8 *)&xv + k, &x, n - k < 4 ? n - k : 4);
            }
            *v = xv;
        }
        ok = 1;
        goto out;
    }
    if ((a = bar(&pd[VGA], 2)) && pa - a < 0x1000) {
        u32 off = (u32)(pa - a);
        if (!wr && pa - a + (u64)n <= 0x1000 && !((off & 3) && (off & 3) + (u32)n > 4) &&
            !(off < 0x520 && off + (u32)n > 0x500) && // VBE 0x500..0x51f locks vbe_mu
            !(off < 0x628 && off + (u32)n > 0x624)) { // display 0x624 sets disp_follows
            u64 x = 0;
            vga_reg(off, n, 0, &x);
            *v = x;
            ok = 1;
        }
        goto out;
    }
    if (pa - 0xa0000 < 0x10000 || (vars && pa - vars_pa < vars_size))
        goto out;
    if (pa >> 12 == 0xfec00) {
        u32 off = (u32)(pa & 0xff);
        if ((off & 3) && (off & 3) + (u32)n > 4)
            goto out;
        if (wr && (off != 0 || n > 4))
            goto out; // IOAPIC IOWIN (0x10) and EOIR (0x40) writes can raise/deliver IRQs
        u64 x = wr ? *v : 0;
        ok = pc_mmio(c, pa, &x, n, wr);
        if (ok && !wr)
            *v = x;
    }
out:
    pc_tryunlock();
    return ok;
}
int q35_mmio(CPU *c, u64 pa, void *b, int n, int wr) {
    if (pa >> 12 == 0xfee00) // the core's own
        return pc_mmio(c, pa, b, n, wr);
    pc_lock();
    int r = mmio(c, pa, b, n, wr);
    pc_unlock();
    return r;
}
u64 q35_io(CPU *c, u32 p, int n, int wr, u64 v) {
    if (p == 0x608 && pc_io(c, p, n, wr, &v))
        return v;
    pc_lock();
    v = io(c, p, n, wr, v);
    pc_unlock();
    return v;
}
static int map_file(const char *name, int flags, u64 *size) {
    int fd = open(name, flags | O_CLOEXEC);
    struct stat s;
    if (fd < 0 || fstat(fd, &s))
        return fprintf(stderr, "q35: %s: %s\n", name, strerror(errno)), exit(1), -1;
    if (flags == O_RDWR && flock(fd, LOCK_EX | LOCK_NB)) // two machines on one disk ruin it; Essplode checks this lock before snapshots
        return fprintf(stderr, "q35: %s is in use by another running machine\n", name), exit(1), -1;
    *size = s.st_size;
    return fd;
}
static int map_vars(const char *name, u64 *size) { // the vars file, made a blank Q35_VARS_SIZE store when it is missing or empty
    int fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct stat s;
    if (fd < 0 || fstat(fd, &s))
        return fprintf(stderr, "q35: %s: %s\n", name, strerror(errno)), exit(1), -1;
    if (flock(fd, LOCK_EX | LOCK_NB))
        return fprintf(stderr, "q35: %s is in use by another running machine\n", name), exit(1), -1;
    if (!s.st_size && S_ISREG(s.st_mode)) { // erased flash: edk2 formats its variable store in it on first boot
        u8 ff[4096];
        memset(ff, 0xff, sizeof ff);
        if (ftruncate(fd, Q35_VARS_SIZE))
            return fprintf(stderr, "q35: %s: %s\n", name, strerror(errno)), exit(1), -1;
        for (u64 k = 0; k < Q35_VARS_SIZE; k += sizeof ff)
            if (pwrite(fd, ff, sizeof ff, k) != (ssize_t)sizeof ff)
                return fprintf(stderr, "q35: %s: %s\n", name, strerror(errno)), exit(1), -1;
        s.st_size = Q35_VARS_SIZE;
    }
    *size = s.st_size;
    return fd;
}
int q35_has_xhci(void) { return usb; }
int q35_has_uhci(void) { return usb1; }
int q35_has_vgpu(void) { return vgpu_on; }
static void bios_shadow(void) { // a legacy BIOS starts from the copy of its last 128 KiB below 1 MiB
    u64 n = cpu->rom_size < 0x20000 ? cpu->rom_size : 0x20000;
    memcpy(cpu->ram + 0x100000 - n, cpu->ram + (1ull << 32) - n, n);
}
void q35_reset(void) {
    pthread_mutex_lock(&kmu);
    if (legacy)
        bios_shadow();
    if (fb_at)
        put16(pd[VGA].c + 4, 0), vga_moved();
    if (graphics)
        gpu_reset(cpu, 1);
    memset(pd, 0, sizeof pd);
    memset(&disp, 0, sizeof disp);
    pt_x = -1, pt_wait = pt_wait0 = pt_stuck = pt_stuck_frames = pt_dirty = pt_mixed = pt_sent_x = pt_sent_y = 0, pt_lat = 1, pt_kx = pt_ky = 2; // no steering target survives a reboot
    pos_state = POS_IDLE, pos_miss = 0, pos_resize_until = 0;
    pos_disp_on = pos_was_ok = pos_resend = pos_was_inframe = 0;
    __atomic_store_n(&disp_hid, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&disp_change_due, 0, __ATOMIC_RELEASE);
    memset(intx_was, 0, sizeof intx_was), memset(kbd_was, 0, sizeof kbd_was);
    pthread_mutex_lock(&vbe_mu);
    memset(vbe + 1, 0, sizeof vbe - 2), vbe_ix = 0;
    pthread_mutex_unlock(&vbe_mu);
    memset(vga_mmio, 0, sizeof vga_mmio);
    memset(&vgar, 0, sizeof vgar), vgar.mask = 0xff;
    cf8 = fw_sel = fw_off = fw_dma = fl_mode = his = 0, ghc = 1u << 31;
    memset(q, 0, sizeof q), memset(qh, 0, 2), memset(qt, 0, 2);
    kcmd = 0x45, kb_on = 1, ms_rep = 100, ms_res = kscan = 2, krep = -1;
    kwant = kb_want = ms_on = ms_want = ms_id = kfull = kaux = mdx = mdy = mdz = 0;
    pci_init(&pd[HOST], 0, 0, 0x29c08086, 0x060000, 2);
    memset(pd[HOST].w + 0x40, 0xff, 0xc0);
    usb = usb_xhci_enabled(), usb1 = usb_uhci_enabled() && usb_pads_enabled();
    window_route = 0;
    vgpu_on = getenv("VGPU") && !strcmp(getenv("VGPU"), "1");
    const char *hz = getenv("HZ");
    int v = hz ? atoi(hz) : 60;
    __atomic_store_n(&disp_hz, v < 1 ? 60 : v > 1000 ? 1000 : (u32)v, __ATOMIC_RELEASE);
    fb_len = legacy ? Q35_FB_OLD : Q35_FB; // fb_at is 0 here
    __atomic_store_n(&disp_roomy, 0, __ATOMIC_RELEASE), __atomic_store_n(&disp_seen, 0, __ATOMIC_RELEASE);
    {
        // Only machines that ask for SF_GOP_FIT (Haiku, whose loader keeps the firmware's mode) take their first
        // display size from SF_DISPLAY here, and only on the first reset: after that the window's live size
        // (q35_native) must survive a guest reboot. Windows and Linux set their size through our drivers.
        static int display_seeded;
        const char *gf = getenv("SF_GOP_FIT");
        int fit = gf && !strcmp(gf, "1");
        const char *sz = fit && !display_seeded ? getenv("SF_DISPLAY") : 0;
        int dw, dh;
        char extra;
        if (fit) display_seeded = 1;
        if (sz && strspn(sz, "0123456789") >= 1 && strspn(sz, "0123456789x") == strlen(sz) &&
            sscanf(sz, "%4dx%4d%c", &dw, &dh, &extra) == 2 &&
            dw >= 800 && dw <= 4096 && dh >= 600 && dh <= 2304) {
            dw &= ~7, dh &= ~1;
            __atomic_store_n(&disp_w, (u32)dw, __ATOMIC_RELEASE);
            __atomic_store_n(&disp_h, (u32)dh, __ATOMIC_RELEASE);
            __atomic_store_n(&disp_wh, (u32)dw | (u32)dh << 16, __ATOMIC_RELEASE);
        }
        pthread_mutex_lock(&vbe_mu);
        if (fit) {
            u32 w = __atomic_load_n(&disp_w, __ATOMIC_ACQUIRE);
            u32 h = __atomic_load_n(&disp_h, __ATOMIC_ACQUIRE);
            u64 need = ((u64)w * h * 4 + 65535) >> 16;
            u64 maxp = fb_len >> 16;
            gop_vram_64k = (u32)(need < 16 ? 16 : need > maxp ? maxp : need);
            LOG(1, "display vram cap %u KiB for %ux%u\n", gop_vram_64k * 64, w, h);
        } else {
            gop_vram_64k = 0;
        }
        pthread_mutex_unlock(&vbe_mu);
    }
    pci_init(&pd[VGA], 1, 0, 0x11111234, 0x030000, 2);
    pci_bar(&pd[VGA], 0, fb_len, 8);
    pci_bar(&pd[VGA], 2, 4096, 0);
    pci_msi(&pd[VGA]), pd[VGA].c[0x3d] = 0; // the refresh comes only as a message
    pd[VGA].moved = vga_moved;
    pci_init(&pd[LPC], 0x1f, 0, 0x29188086, 0x060100, 2);
    memset(pd[LPC].w + 0x40, 0xff, 0xc0);
    pd[LPC].c[0x0e] = 0x80; // several functions
    put32(pd[LPC].c + 0x40, 0x601);
    if (legacy) {
        pci_init(&pd[IDE], 0x1f, 1, 0x71118086, 0x010180, 1);
        pci_bar(&pd[IDE], 4, 16, 1);
        put32(pd[IDE].c + 0x40, 0x80008000), put32(pd[IDE].w + 0x40, ~0u); // both channels decode
        put32(pd[IDE].w + 0x44, ~0u), put32(pd[IDE].w + 0x48, ~0u);       // timing, which nothing here needs
        pd[IDE].w[0x3c] = 0;
        ide_reset();
    } else {
        pci_init(&pd[SATA], 0x1f, 2, 0x29228086, 0x010601, 2);
        pci_bar(&pd[SATA], 5, 4096, 0);
        pci_msi(&pd[SATA]);
    }
    if (graphics) {
        Pci *p = &pd[GPU];
        pci_init(p, 2, 0, 0x33445346, 0x038000, 1);
        put32(p->c + 0x2c, 0x33445346);
        pci_bar(p, 0, 4096, 0);
        p->c[0x3d] = 1, p->c[6] = 0x10, p->c[0x34] = 0x80, p->c[0x80] = 5;
        p->w[0x82] = 1, put32(p->w + 0x84, ~3u), put16(p->w + 0x88, 0xffff);
    }
    if (audio) {
        pci_init(&pd[HDA], 0x1b, 0, 0x293e8086, 0x040300, 3);
        pci_bar(&pd[HDA], 0, 0x4000, 0);
        pci_msi(&pd[HDA]);
        hda_xp = legacy;
        hda_vista = net_82573(); // the network card made for Vista tells
        hda_reset(cpu);
    }
    if (network) {
        Pci *p = &pd[NIC];
        int old = legacy && !net_82573(); // Windows XP has a driver for the 82540EM alone
        pci_init(p, 3, 0, old ? 0x100e8086 : net_82573() ? 0x109a8086 : 0x10d38086, 0x020000, old ? 2 : 0);
        pci_bar(p, 0, NET_REGS, 0);
        pci_bar(p, 2, 32, 1);
        if (!old && !net_82573())
            pci_bar(p, 3, NET_MSIX, 0);
        put32(p->c + 0x2c, old ? 0x001e8086 : 0x00008086);
        p->c[0x3d] = 1;
        if (!old) {
            p->c[6] = 0x10, p->c[0x34] = 0x80;
            p->c[0x80] = 5, p->c[0x81] = net_82573() ? 0 : 0xa0, p->c[0x82] = 0x80;
            p->w[0x82] = 1, put32(p->w + 0x84, ~3u), put32(p->w + 0x88, ~0u), put16(p->w + 0x8c, 0xffff);
        }
        if (!old && !net_82573()) { // MSI-X
            p->c[0xa0] = 0x11, p->c[0xa2] = 4, p->w[0xa3] = 0xc0;
            put32(p->c + 0xa4, 3), put32(p->c + 0xa8, 0x2003);
        }
        net_reset();
    }
    if (usb) {
        pci_init(&pd[XHCI], 0x14, 0, 0x00015346, 0x0c0330, 0);
        pci_bar(&pd[XHCI], 0, XHCI_REGS, 0);
        pci_msi(&pd[XHCI]);
        xhci_reset(cpu);
    }
    if (usb1) {
        pci_init(&pd[UHCI], 0x1d, 0, 0x29348086, 0x0c0300, 2);
        pci_init(&pd[UHCI2], 0x1a, 0, 0x29378086, 0x0c0300, 2);
        for (int k = UHCI; k <= UHCI2; k++) {
            pci_bar(&pd[k], 4, UHCI_REGS, 1);
            pd[k].c[0x3d] = 1, pd[k].c[0x60] = 0x10; // USB 1.0
            put16(pd[k].c + 0xc0, 0x2000), put16(pd[k].w + 0xc0, 0x203f); // legacy keyboard support, which it does not do
        }
        uhci_reset(cpu);
    }
    if (vgpu_on) {
        Pci *p = &pd[VGPU];
        pci_init(p, 4, 0, 0x10501af4, 0x038000, 1);
        pci_bar(p, 4, VGPU_BAR_SIZE, 0);
        p->c[0x06] = 0x10;
        p->c[0x3d] = 1; // INTA#
        p->c[0x34] = 0x40;
        static const struct { u8 off, next, len, type; u32 bar_off, bar_len; } vcaps[] = {
            {0x40, 0x50, 16, 1, 0x0000, 0x0040}, // COMMON_CFG
            {0x50, 0x68, 20, 2, 0x1000, 0x1000}, // NOTIFY_CFG
            {0x68, 0x78, 16, 3, 0x0100, 0x0004}, // ISR_CFG
            {0x78, 0xa0, 16, 4, 0x0200, 0x0010}, // DEVICE_CFG
        };
        for (size_t i = 0; i < sizeof vcaps / sizeof *vcaps; i++) {
            u8 *cap = p->c + vcaps[i].off;
            cap[0] = 0x09;
            cap[1] = vcaps[i].next;
            cap[2] = vcaps[i].len;
            cap[3] = vcaps[i].type;
            cap[4] = 4; // BAR4
            put32(cap + 8, vcaps[i].bar_off);
            put32(cap + 12, vcaps[i].bar_len);
            if (vcaps[i].type == 2)
                put32(cap + 16, 4); // notify_off_multiplier
        }
        p->c[0xa0] = 0x11; // MSI-X capability
        p->c[0xa1] = 0x00;
        p->c[0xa2] = 3;    // N-1 = 3 (4 vectors)
        p->w[0xa3] = 0xc0; // Function Mask (bit 14), Enable (bit 15)
        put32(p->c + 0xa4, 0x2004);
        put32(p->c + 0xa8, 0x3004);
        vgpu_reset(cpu);
    }
    for (int k = 0; k < NPORT; k++) {
        Port *p = &port[k];
        p->clb = p->clbu = p->fb = p->fbu = p->is = p->ie = p->sctl = p->serr = p->ci = p->sact = 0;
        p->cmd = 6, p->next = 0, flush_forget(p), cd_settle(p), port_up(p);
    }
    pthread_mutex_unlock(&kmu);
}
void q35_init(CPU *c, const Q35 *m) {
    cpu = c;
    render_init(c);
    audio = m->audio, graphics = m->gpu;
    log_ = getenv("Q35_LOG") ? atoi(getenv("Q35_LOG")) : 0;
    u64 n, low = c->ramsize;
    int fd = map_file(m->code, O_RDONLY, &n);
    if (n & 0x3fff) // hv_vm_map wants whole 16 KiB pages
        fprintf(stderr, "q35: %s: an odd size\n", m->code), exit(1);
    u64 at = (1ull << 32) - n;
    if (read(fd, c->ram + at, n) != (s64)n)
        fprintf(stderr, "q35: %s: %s\n", m->code, strerror(errno)), exit(1);
    close(fd);
    c->rom_pa = at, c->rom_size = n;
    legacy = m->vgabios != 0;
    hda_mic = m->mic && m->audio && !legacy;
    if (legacy)
        hv_map(c, 0xa0000, 0x10000, 0); // translated code must fault here to reach the planes
    hv_map(c, at, n, 1);
    if (m->vars) {
        vars_fd = map_vars(m->vars, &n);
        vars = malloc(n);
        vars_size = n, vars_pa = at - n;
        if (pread(vars_fd, vars, n, 0) != (s64)n)
            fprintf(stderr, "q35: %s: %s\n", m->vars, strerror(errno)), exit(1);
    }
    if (m->high) {
        c->hi_size = m->high;
        hv_map(c, 1ull << 32, m->high, 2);
    }
    const char *images[NPORT] = {
        m->disk, m->cd, getenv("CD2"),
        m->disk2 && *m->disk2 ? m->disk2 : getenv("DISK2"),
        m->disk3 && *m->disk3 ? m->disk3 : getenv("DISK3"),
        getenv("CD3"), getenv("CD4")
    };
    cd2_present = images[2] && *images[2];
    for (int k = 0; k < NPORT; k++) {
        Port *p = &port[k];
        if (p->fd >= 0)
            close(p->fd);
        free(p->path);
        cd_cancel(p);
        unsigned gen = p->pend_gen;
        *p = (Port){.fd = -1, .pend_fd = -1, .pend_gen = gen, .cd = k == 1 || k == 2};
        const char *path = images[k];
        if (path && *path) {
            p->cd = cd_tag[k] != NULL;
            p->fd = map_file(path, p->cd ? O_RDONLY : O_RDWR, &p->size);
            p->path = strdup(path);
            p->event = p->cd ? CD_NEW : 0;
        }
    }

    pc_lock();
    if ((network = !!m->net))
        net_init(c, pd[NIC].c, 16 + NIC);
    q35_reset();
    cd_ready = 1;
    pc_unlock();
    struct __attribute__((packed)) { u64 a, n; u32 t; } e820[2] = {{0, low, 1}, {1ull << 32, m->high, 1}};
    // Reinitializing a machine must replace its firmware directory.
    while (nfiles)
        free(files[--nfiles].d);
    fw_file("etc/e820", e820, m->high ? 40 : 20);
    AcpiPci prt[NPCI];
    int nprt = 0;
    for (int k = VGA; k < NPCI; k++)
        if (k != LPC && k != IDE && pd[k].present) // IDE has IRQ 14 and 15
            prt[nprt++] = (AcpiPci){pd[k].dev, (u8)gsi(k)};
    acpi_rsdt = legacy;
    pc_rtc_local = legacy; // Windows XP takes the clock chip's time for local time
    AcpiBlobs ab = acpi_build_tables(low, prt, nprt, ncpu, pc_hpet, battery_enabled(), pc_serial3_enabled);
    battery_init();
    fw_file("etc/acpi/tables", ab.tables, ab.tables_len);
    fw_file("etc/acpi/rsdp", ab.rsdp, ab.rsdp_len);
    fw_file("etc/table-loader", ab.loader, ab.loader_len);
    u8 ss[6] = {128, 0, 0, 0, 0x82, 128}; // bit 7 enables S4, low bits match _S4_ SLP_TYP 2
    fw_file("etc/system-states", ss, 6);
    if (legacy) {
        fd = map_file(m->vgabios, O_RDONLY, &n);
        u8 *rom = malloc(n);
        if (read(fd, rom, n) != (s64)n)
            fprintf(stderr, "q35: %s: %s\n", m->vgabios, strerror(errno)), exit(1);
        close(fd);
        fw_file("pci1234,1111.rom", rom, (u32)n); // named after the display card, so that it learns where the framebuffer is
        free(rom);
    }
    // SF_BOOT=cd or disk: a boot order for the firmware, as Open Firmware paths of the AHCI ports, which OVMF
    // turns into its BootOrder (entries it cannot match on a listed device are left out). "cd" tries the CD drives
    // first, for booting an installer on a machine that already has a system; "disk" puts the disk back in front.
    const char *bo = getenv("SF_BOOT");
    if (bo && (!strcmp(bo, "cd") || !strcmp(bo, "disk"))) {
        static const int cd_ports[] = {1, 2, 5, 6};
        char order[512], *o = order;
        const char *pfx = legacy ? "/pci@i0cf8/ide@1f,1/drive@" : "/pci@i0cf8/pci8086,2922@1f,2/drive@";
        if (!strcmp(bo, "disk"))
            o += sprintf(o, "%s0/disk@0\n", pfx);
        for (int i = 0; i < 4; i++)
            o += sprintf(o, "%s%d/disk@0\n", pfx, cd_ports[i]);
        if (!strcmp(bo, "cd"))
            o += sprintf(o, "%s0/disk@0\n", pfx);
        o[-1] = 0; // NUL-terminated, without a newline after the last path
        fw_file("bootorder", order, (u32)(o - order));
    }
    u32 x = (low - (16 << 20)) >> 16;
    pc_cmos(0x34, x), pc_cmos(0x35, x >> 8);
    u64 h = m->high >> 16;
    pc_cmos(0x5b, h), pc_cmos(0x5c, h >> 8), pc_cmos(0x5d, h >> 16);
    c->mmio = q35_mmio;
    c->mmio_fast = q35_mmio_fast;
    c->io = q35_io;
    if (audio)
        audio_start();
}
void q35_stats(void) {
    render_stats(); fprintf(stderr, "q35: disk and CD: %llu MiB read, %llu MiB written\n", q35_disk_read_bytes() >> 20, q35_disk_write_bytes() >> 20); }

/* ---- snapshots ---- */
typedef struct {
    u8 dev, fn, present;
    u32 barsz[6];
    u8 c[256], w[256];
} PciSave;
typedef struct {
    u32 cf8;
    // Keep the seven original functions in the SFSNAP1 q35.pci record.
    int intx_was[NIC + 1];
    PciSave d[NIC + 1];
} PciState;
typedef struct {
    u32 vars_size, fl_mode;
    u64 vars_pa;
} FlashState;
typedef struct {
    u32 sel, off;
    u64 dma;
} FwState;
typedef struct {
    u32 clb, clbu, fb, fbu, is, ie, cmd, tfd, sig, sctl, serr, ci, sact;
    u8 sense[3], event, attention;
    u64 size;
} PortSave;
typedef struct {
    u32 ghc, his, cd2_present;
    u64 st_rd, st_wr, disk_size;
    PortSave p[3];
} AhciState;
typedef struct {
    u16 vbe[16];
    u8 mmio[4096];
} VgaState;
typedef struct {
    u32 vsync, x, y, on, size, off, serial;
    u32 w, h, hz, wh, changes;
    u32 change_due, follows, tick_due;
} DispState;
typedef struct {
    u8 q[2][256], qh[2], qt[2];
    u8 kcmd, kwant, kb_on, kb_want, ms_on, ms_want, ms_id, ms_rate[3], ms_rep, ms_res, kscan, kout, kport;
    int kfull, kaux, mdx, mdy, mdz, mbtn;
    int kbd_was[2];
} Ps2State;

static void pci_save(Snap *s) {
    PciState st;
    memset(&st, 0, sizeof st);
    st.cf8 = cf8;
    memcpy(st.intx_was, intx_was, sizeof st.intx_was);
    for (int k = 0; k <= NIC; k++) {
        PciSave *d = &st.d[k];
        Pci *p = &pd[k];
        d->dev = p->dev, d->fn = p->fn, d->present = p->present;
        memcpy(d->barsz, p->barsz, sizeof p->barsz);
        memcpy(d->c, p->c, sizeof p->c);
        memcpy(d->w, p->w, sizeof p->w);
    }
    SNAP_PUT(s, "q35.pci", st);
    if (usb) {
        SNAP_PUT(s, "q35.xhci.pci", pd[XHCI].c);
        xhci_save(s);
    }
    if (usb1) {
        SNAP_PUT(s, "q35.uhci.pci", pd[UHCI].c);
        SNAP_PUT(s, "q35.uhci2.pci", pd[UHCI2].c);
        uhci_save(s);
    }
    if (vgpu_on) { // the Linux display (VGPU=1): its config space, then the device with every picture it holds
        SNAP_PUT(s, "q35.vgpu.pci", pd[VGPU].c);
        vgpu_save(s);
    }
}
static void pci_load(Snap *s) {
    PciState st;
    if (!SNAP_GET(s, "q35.pci", st))
        return;
    cf8 = st.cf8;

    for (int k = 0; k <= NIC; k++) {
        PciSave *d = &st.d[k];
        Pci *p = &pd[k];
        intx_was[k] = !!st.intx_was[k];
        // Identity, BAR sizes and writable bits stay as reset left them; only guest-writable config comes from the file.
        for (int i = 0; i < 256; i++)
            p->c[i] = (d->c[i] & p->w[i]) | (p->c[i] & ~p->w[i]);
    }
    u8 cfg[256];
    if (usb && SNAP_GET(s, "q35.xhci.pci", cfg)) {
        Pci *p = &pd[XHCI];
        for (int i = 0; i < 256; i++)
            p->c[i] = (cfg[i] & p->w[i]) | (p->c[i] & ~p->w[i]);
        xhci_load(s);
    }
    for (int k = UHCI; usb1 && k <= UHCI2; k++)
        if (SNAP_GET(s, k == UHCI ? "q35.uhci.pci" : "q35.uhci2.pci", cfg))
            for (int i = 0; i < 256; i++)
                pd[k].c[i] = (cfg[i] & pd[k].w[i]) | (pd[k].c[i] & ~pd[k].w[i]);
    intx_was[UHCI] = intx_was[UHCI2] = -1; // not known: the next one sets the line whatever it is
    if (usb1 && !uhci_load(s)) // no usable record: the controllers are as reset left them, so their lines are low
        intx(&pd[UHCI], 0), intx(&pd[UHCI2], 0);
    if (vgpu_on && SNAP_GET(s, "q35.vgpu.pci", cfg)) {
        Pci *p = &pd[VGPU];
        for (int i = 0; i < 256; i++)
            p->c[i] = (cfg[i] & p->w[i]) | (p->c[i] & ~p->w[i]);
        vgpu_load(s);
    }
    if (network)
        net_config();
}
static void flash_save(Snap *s) {
    FlashState st = {vars_size, fl_mode, vars_pa};
    SNAP_PUT(s, "q35.flash", st);
    if (vars && vars_size)
        snap_put(s, "q35.vars", vars, vars_size);
}
static void flash_load(Snap *s) {
    FlashState st;
    if (SNAP_GET(s, "q35.flash", st)) {
        if (st.vars_size == vars_size)
            fl_mode = st.fl_mode;
        else
            fprintf(stderr, "q35: firmware variables are %u bytes, snapshot needs %u; not restoring flash\n", vars_size, st.vars_size);
    }
    // The file is written when the machine carries on (q35_pause): a resume refused further on must leave it alone.
    if (vars && vars_size && snap_size(s, "q35.vars") == vars_size && snap_get(s, "q35.vars", vars, vars_size))
        vars_loaded = 1;
}
static void fw_save(Snap *s) {
    FwState st = {fw_sel, fw_off, fw_dma};
    SNAP_PUT(s, "q35.fwcfg", st);
    size_t n = 4;
    for (int k = 0; k < nfiles; k++)
        n += 4 + files[k].n;
    u8 *b = malloc(n);
    if (!b)
        return;
    put32(b, nfiles);
    size_t at = 4;
    for (int k = 0; k < nfiles; k++) {
        put32(b + at, files[k].n);
        memcpy(b + at + 4, files[k].d, files[k].n);
        at += 4 + files[k].n;
    }
    snap_put(s, "q35.fwfiles", b, n);
    free(b);
}
static void fw_load(Snap *s) {
    FwState st;
    if (SNAP_GET(s, "q35.fwcfg", st))
        fw_sel = st.sel & 0xffff, fw_off = st.off, fw_dma = st.dma;
    size_t n = 4;
    for (int k = 0; k < nfiles; k++)
        n += 4 + files[k].n;
    if (snap_size(s, "q35.fwfiles") != n)
        return;
    u8 *b = malloc(n);
    if (!b || !snap_get(s, "q35.fwfiles", b, n)) {
        free(b);
        return;
    }
    int ok = get32(b) == (u32)nfiles;
    size_t at = 4;
    for (int k = 0; ok && k < nfiles; k++) {
        if (at + 4 > n) {
            ok = 0;
            break;
        }
        u32 m = get32(b + at);
        at += 4;
        if (m != files[k].n || at + m > n) {
            ok = 0;
            break;
        }
        at += m;
    }
    if (ok && at == n) {
        at = 4;
        for (int k = 0; k < nfiles; k++) {
            at += 4;
            memcpy(files[k].d, b + at, files[k].n);
            at += files[k].n;
        }
    }
    free(b);
}
static void ahci_save(Snap *s) {
    for (int k = 1; k < NPORT; k++)
        if (port[k].pend == 2) // between two discs: the new one goes in now, or the snapshot would lose it
            cd_finish(&port[k]);
    AhciState st;
    memset(&st, 0, sizeof st);
    st.ghc = ghc, st.his = his, st.cd2_present = cd2_present;
    st.st_rd = q35_disk_read_bytes(), st.st_wr = q35_disk_write_bytes(), st.disk_size = port[0].size;
    // Keep the original three-port record readable by older builds.
    PortSave extra[2] = {0}, disks[2] = {0};
    for (int k = 0; k < NPORT; k++) {
        Port *p = &port[k];
        if (k >= 5 ? !p->cd : k >= 3 && p->fd < 0)
            continue;
        PortSave *d = k < 3 ? &st.p[k] : k < 5 ? &disks[k - 3] : &extra[k - 5];
        d->clb = p->clb, d->clbu = p->clbu, d->fb = p->fb, d->fbu = p->fbu;
        d->is = p->is, d->ie = p->ie, d->cmd = p->cmd, d->tfd = p->tfd;
        d->sig = p->sig, d->sctl = p->sctl, d->serr = p->serr, d->ci = p->ci, d->sact = p->sact;
        memcpy(d->sense, p->sense, 3);
        d->event = p->event, d->attention = p->attention, d->size = p->size;
    }
    SNAP_PUT(s, "q35.ahci", st);
    if (port[5].cd || port[6].cd)
        SNAP_PUT(s, "q35.ahci.optical", extra);
    if (port[3].fd >= 0 || port[4].fd >= 0)
        SNAP_PUT(s, "q35.ahci.disks", disks);
    for (int k = 1; k < NPORT; k++) {
        if (!port[k].cd)
            continue;
        const char *path = port[k].path ? port[k].path : "";
        snap_put(s, cd_tag[k], path, strlen(path) + 1);
    }
}
static void cd_reopen(Port *p, const char *path) {
    if (p->fd >= 0)
        close(p->fd);
    p->fd = -1, p->size = 0;
    free(p->path);
    p->path = 0;
    if (!path || !path[0])
        return;
    u64 size = 0;
    int fd = cd_open(path, &size);
    if (fd < 0) {
        fprintf(stderr, "q35: cannot reopen CD %s: %s\n", path, strerror(-fd));
        return;
    }
    p->fd = fd, p->size = size, p->path = strdup(path);
}
static int cd_path_load(Snap *s, const char *tag, Port *p) {
    size_t n = snap_size(s, tag);
    if (!n || n > 4096)
        return 0;
    char *b = malloc(n);
    if (!b)
        return 0;
    int ok = snap_get(s, tag, b, n) && !b[n - 1] && !memchr(b, 0, n - 1);
    if (ok)
        cd_reopen(p, b);
    free(b);
    return ok;
}
static void ahci_load(Snap *s) {
    AhciState st;
    int have = SNAP_GET(s, "q35.ahci", st);
    for (int k = 1; k < NPORT; k++)
        cd_cancel(&port[k]);
    // CD3/CD4 follow the snapshot, as CD2 does: the guest saw them attached (or not) when it was saved.
    // Every attached optical port saves its path tag (empty when the tray is empty).
    if (have)
        for (int k = 5; k < NPORT; k++) {
            int want = snap_size(s, cd_tag[k]) > 0;
            if (!want && port[k].cd)
                cd_reopen(&port[k], 0);
            port[k].cd = want;
        }
    for (int k = 1; k < NPORT; k++)
        if (port[k].cd)
            cd_path_load(s, cd_tag[k], &port[k]);
    if (!have)
        return;
    if (st.disk_size != port[0].size) {
        fprintf(stderr, "q35: disk is %llu bytes, snapshot needs %llu; not restoring AHCI\n", port[0].size, st.disk_size);
        his = 0, intx_was[SATA] = 0, pd[SATA].c[6] &= ~8;
        return;
    }
    ghc = 0x80000000u | (st.ghc & 2), cd2_present = !!st.cd2_present;
    his = st.his & 7;
    atomic_store_explicit(&st_rd, st.st_rd, memory_order_relaxed);
    atomic_store_explicit(&st_wr, st.st_wr, memory_order_relaxed);
    PortSave extra[2], disks[2];
    int extended = SNAP_GET(s, "q35.ahci.optical", extra);
    int more = SNAP_GET(s, "q35.ahci.disks", disks); // files from before it leave DISK2 and DISK3 as after a reset
    for (int k = 0; k < NPORT; k++) {
        Port *p = &port[k];
        if (k >= 5 ? !extended || !p->cd : k >= 3 && (!more || p->fd < 0))
            continue;
        PortSave *d = k < 3 ? &st.p[k] : k < 5 ? &disks[k - 3] : &extra[k - 5];
        if (k >= 3) {
            if (k < 5 ? d->sig != 0x101 || d->size != p->size : d->sig != 0xeb140101)
                continue;
            his |= st.his & (1u << k);
        }
        p->clb = d->clb & ~1023u, p->clbu = d->clbu, p->fb = d->fb & ~255u, p->fbu = d->fbu;
        p->is = d->is, p->ie = d->ie, p->cmd = d->cmd, p->tfd = d->tfd;
        p->next = p->cmd & 0x8000 ? ((p->cmd >> 8) + 1) & 31 : 0;
        p->sig = d->sig, p->sctl = d->sctl, p->serr = d->serr, p->ci = d->ci, p->sact = d->sact;
        memcpy(p->sense, d->sense, 3);
        p->event = d->event == CD_CHANGED ? CD_NEW : d->event == CD_NEW || d->event == CD_REMOVED ? d->event : 0; // older snapshots may hold 4
        p->attention = !!d->attention;
        flush_forget(p); // one that was under way is still in ci
        // p->size stays: the disk is this process's file, and the CDs were reopened (and sized) above.
    }
    disk_rerun = 1;
}
static void vga_save(Snap *s) {
    VgaState st;
    memset(&st, 0, sizeof st);
    pthread_mutex_lock(&vbe_mu);
    memcpy(st.vbe, vbe, sizeof vbe);
    pthread_mutex_unlock(&vbe_mu);
    memcpy(st.mmio, vga_mmio, sizeof vga_mmio);
    SNAP_PUT(s, "q35.vga", st);
    SNAP_PUT(s, "q35.vgaregs", vgar); // its own record: older snapshots without it load with the registers zeroed
}
static void vga_load(Snap *s) {
    VgaState st;
    if (!SNAP_GET(s, "q35.vgaregs", vgar))
        memset(&vgar, 0, sizeof vgar), vgar.mask = 0xff;
    vgar.dn %= 3, vgar.aff &= 1; // a damaged snapshot must not index past a DAC entry
    if (SNAP_GET(s, "q35.vga", st)) {
        pthread_mutex_lock(&vbe_mu);
        memcpy(vbe, st.vbe, sizeof vbe);
        memcpy(vga_mmio, st.mmio, sizeof vga_mmio);
        vbe[0] = 0xb0c5, vbe[10] = 0;
        u32 w, h, pitch;
        u64 off;
        if (vbe[4] & 1 && !vbe_mode(&w, &h, &pitch, &off))
            vbe[4] &= ~1; // a mode the framebuffer cannot hold stays off, as q35_screen would refuse it
        pthread_mutex_unlock(&vbe_mu);
    }
    u32 a = bar(&pd[VGA], 0);
    if (a && !fb_base_ok(a))
        put32(pd[VGA].c + 0x10, get32(pd[VGA].c + 0x10) & 15);
}
static void disp_save(Snap *s) {
    DispState st = {disp.vsync, disp.x, disp.y, disp.on, disp.size, disp.off, disp.serial,
                    disp_w, disp_h, hz_get(), disp_wh, disp_changes, disp_change_due, disp_follows, tick_due};
    SNAP_PUT(s, "q35.disp", st);
}
static void disp_load(Snap *s) {
    DispState st;
    if (!SNAP_GET(s, "q35.disp", st))
        return;
    disp.vsync = !!st.vsync, disp.x = st.x, disp.y = st.y, disp.on = !!st.on;
    disp.size = st.size, disp.off = st.off, disp.serial = st.serial;
    u32 w = st.w & ~7u, h = st.h & ~1u; // the window size q35_native would accept
    w = w < 800 ? 800 : w > 4096 ? 4096 : w, h = h < 600 ? 600 : h > 2304 ? 2304 : h;
    disp_w = w, disp_h = h, disp_wh = w | h << 16;
    guest_native(w, h);
    __atomic_store_n(&disp_hz, st.hz > 1000 ? 1000 : st.hz ? st.hz : 60, __ATOMIC_RELEASE);
    disp_changes = st.changes;
    disp_change_due = !!st.change_due, disp_follows = !!st.follows, tick_due = !!st.tick_due;
    if (st.vsync & 1)
        tick_start();
}
static void ps2_save(Snap *s) {
    Ps2State st;
    memset(&st, 0, sizeof st);
    memcpy(st.q, q, sizeof q);
    memcpy(st.qh, qh, 2), memcpy(st.qt, qt, 2);
    st.kcmd = kcmd, st.kwant = kwant, st.kb_on = kb_on, st.kb_want = kb_want;
    st.ms_on = ms_on, st.ms_want = ms_want, st.ms_id = ms_id;
    memcpy(st.ms_rate, ms_rate, 3);
    st.ms_rep = ms_rep, st.ms_res = ms_res, st.kscan = kscan, st.kout = kout, st.kport = kport;
    st.kfull = kfull, st.kaux = kaux, st.mdx = mdx, st.mdy = mdy, st.mdz = mdz, st.mbtn = mbtn;
    memcpy(st.kbd_was, kbd_was, sizeof kbd_was);
    SNAP_PUT(s, "q35.ps2", st);
    if (krep >= 0) {
        u8 rep = (u8)krep;
        SNAP_PUT(s, "q35.ps2.rep", rep);
    }
}
static void ps2_load(Snap *s) {
    Ps2State st;
    if (!SNAP_GET(s, "q35.ps2", st))
        return;
    memcpy(q, st.q, sizeof q);
    memcpy(qh, st.qh, 2), memcpy(qt, st.qt, 2);
    kcmd = st.kcmd, kwant = st.kwant, kb_on = st.kb_on, kb_want = st.kb_want;
    ms_on = st.ms_on, ms_want = st.ms_want, ms_id = st.ms_id;
    memcpy(ms_rate, st.ms_rate, 3);
    ms_rep = st.ms_rep, ms_res = st.ms_res, kscan = st.kscan, kout = st.kout, kport = st.kport;
    kfull = !!st.kfull, kaux = st.kaux == 1;
    mdx = st.mdx > 65535 ? 65535 : st.mdx < -65535 ? -65535 : st.mdx;
    mdy = st.mdy > 65535 ? 65535 : st.mdy < -65535 ? -65535 : st.mdy;
    mdz = st.mdz > 255 ? 255 : st.mdz < -255 ? -255 : st.mdz, mbtn = (u8)st.mbtn & 7;
    for (int k = 0; k < 2; k++)
        kbd_was[k] = !!st.kbd_was[k];
    u8 rep;
    krep = SNAP_GET(s, "q35.ps2.rep", rep) ? rep : -1;
}
static void fb_save(Snap *s) {
    u32 st[3] = {fb_len, (u32)disp_roomy, (u32)disp_pct};
    SNAP_PUT(s, "q35.fb", st);
}
static void fb_load(Snap *s) { // before pci_load, which keeps this process's BAR sizes
    u32 st[3];
    if (!snap_size(s, "q35.pci"))
        return;
    if (fb_at)
        put16(pd[VGA].c + 4, 0), vga_moved(); // unmapped at the size it has
    if (!SNAP_GET(s, "q35.fb", st) || (st[0] != Q35_FB && st[0] != Q35_FB_OLD))
        st[0] = Q35_FB_OLD, st[1] = 0, st[2] = 100; // from before the display's memory grew
    fb_len = st[0], disp_roomy = st[0] == Q35_FB && st[1] == 1, disp_seen = 1, disp_pct = st[2] < 100 || st[2] > 400 ? 100 : (int)st[2];
    pci_bar(&pd[VGA], 0, fb_len, 8);
}
void q35_save(Snap *s) {
    fb_save(s);
    pci_save(s);
    flash_save(s);
    fw_save(s);
    ahci_save(s);
    vga_save(s);
    disp_save(s);
    ps2_save(s);
}
void q35_load(Snap *s) {
    fb_load(s);
    pci_load(s);
    flash_load(s);
    fw_load(s);
    ahci_load(s);
    vga_load(s);
    vga_moved();
    disp_load(s);
    ps2_load(s);
    for (int k = 0; k < NPCI; k++)
        if (pd[k].present && intx_was[k])
            intx(&pd[k], 1);
    for (int k = 0; k < 2; k++)
        if (kbd_was[k])
            pc_irq(k ? 12 : 1, 1);
}
