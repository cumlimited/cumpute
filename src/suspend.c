// SPDX-License-Identifier: GPL-3.0-only
#include "net.h"
#include "suspend.h"
#include "guest.h"
#include "vp.h"
#include "render.h"
#include "xhci.h"
#include <compression.h>
#include <limits.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Keep engine addresses, translation caches, host pointers and temporary exit state out of the file.
#define ARCH(F) \
    F(r) F(x) F(rip) F(fl) F(sfl) F(df) F(cpl) F(mode) F(seg) F(fsbase) F(gsbase) F(kgsbase) \
    F(cr0) F(cr2) F(cr3) F(cr4) F(cr8) F(efer) F(dr) F(star) F(lstar) F(cstar) F(sfmask) \
    F(sc_mode) F(sc_cs) F(sc_ss) F(sr_cs) F(sr_ss) F(pat) F(apicbase) F(sysenter) F(mtrr) \
    F(ldt) F(tr) F(gdt) F(idt) F(mxcsr) F(st) F(fcw) F(fsw) F(ftw) F(fip) F(fdp) \
    F(pm_offset) F(intwait) F(tprwait) F(shadow) F(halted) F(tscadj)
#define FIELD(f) __typeof__(((CPU *)0)->f) f;
typedef struct { ARCH(FIELD) VpState vp; } Arch;
#undef FIELD
typedef struct { Xmm yh[16]; u64 xcr0; } AvxState; // a record of its own, only with AVX on: files from before it still load

static const Q35 *cfg;
static const char *restored;
static u8 *testdev;
static int linux_boot, available, sf_log;
static pthread_mutex_t request = PTHREAD_MUTEX_INITIALIZER;
typedef void (*Hook)(Snap *);
static Hook save[] = {pc_save, q35_save, hda_save, net_save, guest_save, gpu_save, render_save};
static Hook load[] = {pc_load, q35_load, hda_load, net_load, guest_load, gpu_load, render_load};
static const char *devnames[] = {"pc", "q35", "hda", "net", "guest", "gpu", "render"};

// The saved CPU record's layout: each field's name, place and size in it, and the record sizes around it. A build that moves or
// retypes a field without changing a record's size would misread an older file; this catches it. Older files
// carry no "layout" record and are accepted as before.
static u64 layout_hash(void) {
    u64 h = 14695981039346656037ull;
#define MIX(v) do { u64 v_ = (u64)(v); for (int b_ = 0; b_ < 8; b_++) h = (h ^ (u8)(v_ >> 8 * b_)) * 1099511628211ull; } while (0)
#define LAYOUT(f) do { for (const char *n_ = #f; *n_; n_++) MIX(*n_); MIX(offsetof(Arch, f)); MIX(sizeof(((Arch *)0)->f)); } while (0);
    ARCH(LAYOUT)
    MIX(offsetof(Arch, vp)); MIX(sizeof(Arch)); MIX(sizeof(VpState)); MIX(sizeof(Machine));
#undef LAYOUT
#undef MIX
    return h;
}

static void phase(const char *dir, const char *what, u64 ns) {
    if (getenv("SF_LOG")) fprintf(stderr, "%s: %s %.3f ms\n", dir, what, ns / 1e6);
}
static void phase_bytes(const char *dir, const char *what, u64 ns, u64 bytes) {
    if (getenv("SF_LOG")) fprintf(stderr, "%s: %s %.3f ms %llu bytes\n", dir, what, ns / 1e6, (unsigned long long)bytes);
}
static u64 bytes_of(const char *path) {
    struct stat st;
    return path && !stat(path, &st) ? (u64)st.st_size : 0;
}

// The extra disks, DISK2 and DISK3: a record of its own, so files from before it still load.
typedef struct { char path[PATH_MAX]; u64 size, inode, modified, modified_ns; } ExtraDisk;
static const char *extra_path(int k) { // as q35_init picks them
    const char *p = k ? cfg->disk3 : cfg->disk2;
    if (!p || !*p) p = getenv(k ? "DISK3" : "DISK2");
    return p && *p ? p : NULL;
}
static int describe_extra(ExtraDisk d[2]) {
    memset(d, 0, 2 * sizeof *d);
    for (int k = 0; k < 2; k++) {
        const char *p = extra_path(k);
        struct stat st;
        if (!p) continue;
        if (!realpath(p, d[k].path) || stat(d[k].path, &st)) return 0;
        d[k].size = (u64)st.st_size, d[k].inode = st.st_ino;
        d[k].modified = (u64)st.st_mtimespec.tv_sec, d[k].modified_ns = (u64)st.st_mtimespec.tv_nsec;
    }
    return 1;
}
static int extra_compatible(Snap *s) {
    ExtraDisk a[2], b[2];
    if (!snap_size(s, "machine.disks")) return 1; // saved before this record existed
    int ok = SNAP_GET(s, "machine.disks", a) && describe_extra(b);
    for (int k = 0; ok && k < 2; k++)
        ok = !strncmp(a[k].path, b[k].path, PATH_MAX) && a[k].size == b[k].size && a[k].inode == b[k].inode &&
             a[k].modified == b[k].modified && a[k].modified_ns == b[k].modified_ns;
    if (!ok) fprintf(stderr, "suspend: resume refused: extra disk path, size, identity or modification time differs\n");
    return ok;
}

// HPET=1: a record of its own too, so files from before it still load.
static int hpet_compatible(Snap *s) {
    u32 had;
    if (!snap_size(s, "machine.hpet")) return 1; // saved before this record existed
    int ok = SNAP_GET(s, "machine.hpet", had) && had == (u32)!!pc_hpet;
    if (!ok) fprintf(stderr, "suspend: resume refused: HPET setting differs\n");
    return ok;
}

static int describe(Machine *m) {
    *m = (Machine){.version = 1, .low = cpus[0]->ramsize, .high = cpus[0]->hi_size, .cores = (u32)ncpu,
        .config = (u32)!!cfg->code | (u32)linux_boot << 1 | (u32)cfg->audio << 2 | (u32)cfg->net << 3 | (u32)cfg->gpu << 4 | (u32)pc_hyperv << 5 | (u32)q35_has_xhci() << 6 |
                   (u32)(getenv("VGPU") && !strcmp(getenv("VGPU"), "1")) << 7 | // the Linux display: read from the environment, set up or not yet
                   (u32)(cfg->net && net_82573()) << 8 | // Windows Vista's network card
                   (u32)q35_has_uhci() << 9 | // game controllers for Windows Vista and 7
                   (u32)interp_avx << 10 |
                   (u32)(!interp_sha) << 12}; // set when hidden, so files from before SHA was offered still resume: a processor that gains it is harmless
    for (size_t i = 0; i < sizeof save / sizeof *save; i++)
        if (save[i] && load[i]) m->devices |= 1u << i;
    if (cfg->vars && !realpath(cfg->vars, m->vars)) return 0;
    if (cfg->disk) {
        struct stat st;
        if (!realpath(cfg->disk, m->disk) || stat(m->disk, &st)) return 0;
        m->disk_size = (u64)st.st_size;
        m->inode = st.st_ino;
        m->modified = (u64)st.st_mtimespec.tv_sec;
        m->modified_ns = (u64)st.st_mtimespec.tv_nsec;
    }
    return 1;
}

// A machine keeps the AVX it was suspended with: files from when it was off by default still resume, and its programs have
// asked CPUID already. Nothing has been translated yet. Without FEAT_AFP there is no AVX to give, and compatible() refuses.
static void keep_avx(const Machine *saved, Machine *current) {
    int had = saved->config >> 10 & 3;
    if (had == 3 || had == interp_avx || (had && no_afp))
        return;
    interp_avx = had;
    current->config = (current->config & ~(3u << 10)) | (u32)had << 10;
}

static int compatible(Machine *a, Machine *b) {
    const char *why = NULL;
    if (a->version != b->version) why = "format version";
    else if (a->low != b->low || a->high != b->high) why = "RAM size";
    else if (a->cores != b->cores) why = "CPU count";
    else if (strncmp(a->disk,b->disk,PATH_MAX) || a->disk_size != b->disk_size || a->inode != b->inode ||
             a->modified != b->modified || a->modified_ns != b->modified_ns) why = "disk path, size, identity or modification time";
    else if (strncmp(a->vars,b->vars,PATH_MAX)) why = "firmware variables path";
    else if (a->config != b->config || a->devices != b->devices) why = "machine configuration or device support";
    if (why) fprintf(stderr, "suspend: resume refused: %s differs\n", why);
    return !why;
}

// One bit per 4 KiB page, packed payloads bounded to 16 MiB even for 32 GiB guests.

#define RAM_CHUNK (16u << 20)
#define RAM_CAP (RAM_CHUNK + (RAM_CHUNK >> 6) + 4096)
static const u8 zero_page[4096];

static void log_memory(const char *what, int high, u64 pages, u64 nonzero, u64 t0, u64 tmap) {
    if (!sf_log) return;
    u64 t1 = host_ns();
    fprintf(stderr, "suspend: %s ram.%s %llu pages, %llu nonzero, %.1f ms total (%.1f ms bitmap, %.1f ms records)\n",
            what, high ? "high" : "low", pages, nonzero, (t1 - t0) / 1e6, (tmap - t0) / 1e6, (t1 - tmap) / 1e6);
}

static int ram_threads(u64 chunks) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    if ((u64)n > chunks) n = chunks;
    return (int)n;
}

typedef struct {
    Snap *s;
    const u8 *base, *map;
    const u64 *jobs;
    u64 pages, njobs, claim, turn;
    int high, failed;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} RamSave;

static void *ram_save_worker(void *arg) {
    RamSave *w = arg;
    u8 *raw = malloc(RAM_CHUNK), *out = malloc(8 + RAM_CAP);
    size_t es = compression_encode_scratch_buffer_size(COMPRESSION_LZ4);
    void *scratch = es ? malloc(es) : NULL;
    int ready = raw && out && (!es || scratch);
    if (!ready) {
        pthread_mutex_lock(&w->mu);
        w->failed = 1;
        pthread_mutex_unlock(&w->mu);
        free(raw), free(out), free(scratch);
        return NULL;
    }
    for (;;) {
        pthread_mutex_lock(&w->mu);
        u64 j = w->failed ? w->njobs : w->claim++;
        pthread_mutex_unlock(&w->mu);
        if (j >= w->njobs) break;
        u64 c = w->jobs[j], first = c * 4096, end = first + 4096 < w->pages ? first + 4096 : w->pages;
        size_t n = 0;
        for (u64 i = first; i < end; i++)
            if (w->map[i / 8] & (1 << (i % 8))) {
                memcpy(raw + n, w->base + i * 4096, 4096);
                n += 4096;
            }
        u64 hdr = n;
        memcpy(out, &hdr, 8);
        size_t clen = compression_encode_buffer(out + 8, RAM_CAP, raw, n, scratch, COMPRESSION_LZ4);
        int compressed = clen && clen + 8 < n;
        char tag[32];
        snprintf(tag, sizeof tag, "%s.%d.%llu", compressed ? "ramz" : "ram", w->high, c);
        // Jobs are claimed in ascending chunk order. Only the current job
        // writes, so workers cannot interleave record headers and payloads.
        pthread_mutex_lock(&w->mu);
        while (w->turn != j) pthread_cond_wait(&w->cv, &w->mu);
        snap_put(w->s, tag, compressed ? out : raw, compressed ? clen + 8 : n);
        w->turn++;
        pthread_cond_broadcast(&w->cv);
        pthread_mutex_unlock(&w->mu);
    }
    free(raw), free(out), free(scratch);
    return NULL;
}

static int save_chunks(Snap *s, const u8 *base, const u8 *map, u64 pages, int high) {
    u64 chunks = (pages + 4095) / 4096, njobs = 0;
    u64 *jobs = malloc(chunks * sizeof *jobs);
    if (!jobs) return 0;
    for (u64 c = 0; c < chunks; c++) {
        u64 first = c * 4096, end = first + 4096 < pages ? first + 4096 : pages;
        for (u64 i = first; i < end; i++)
            if (map[i / 8] & (1 << (i % 8))) {
                jobs[njobs++] = c;
                break;
            }
    }
    if (!njobs) {
        free(jobs);
        return 1;
    }
    RamSave w = {.s = s, .base = base, .map = map, .jobs = jobs, .pages = pages, .njobs = njobs, .high = high};
    if (pthread_mutex_init(&w.mu, NULL)) { free(jobs); return 0; }
    if (pthread_cond_init(&w.cv, NULL)) {
        pthread_mutex_destroy(&w.mu);
        free(jobs);
        return 0;
    }
    int nt = ram_threads(njobs);
    pthread_t t[8];
    int created = 0;
    for (int i = 1; i < nt; i++)
        if (!pthread_create(&t[created], NULL, ram_save_worker, &w)) created++;
    ram_save_worker(&w);
    for (int i = 0; i < created; i++) pthread_join(t[i], NULL);
    pthread_cond_destroy(&w.cv);
    pthread_mutex_destroy(&w.mu);
    free(jobs);
    return !w.failed;
}

typedef struct {
    Snap *s;
    u8 *base;
    const u8 *map;
    u64 pages, chunks, next;
    int high, failed;
} RamLoad;

static int unpack_ram(u8 *dst, size_t n, const u8 *src, size_t len) {
    // One extra byte distinguishes a complete result from truncated output.
    compression_stream z = {0};
    if (compression_stream_init(&z, COMPRESSION_STREAM_DECODE, COMPRESSION_LZ4) != COMPRESSION_STATUS_OK)
        return 0;
    z.src_ptr = src, z.src_size = len;
    z.dst_ptr = dst, z.dst_size = n + 1;
    compression_status status = compression_stream_process(&z, COMPRESSION_STREAM_FINALIZE);
    int ok = status == COMPRESSION_STATUS_END && !z.src_size && z.dst_size == 1;
    compression_stream_destroy(&z);
    return ok;
}

static void *ram_load_worker(void *arg) {
    RamLoad *w = arg;
    u8 *raw = malloc(RAM_CHUNK + 1), *comp = malloc(8 + RAM_CAP);
    if (!raw || !comp) {
        __atomic_store_n(&w->failed, 1, __ATOMIC_RELAXED);
        free(raw), free(comp);
        return NULL;
    }
    for (;;) {
        if (__atomic_load_n(&w->failed, __ATOMIC_RELAXED)) break;
        u64 c = __atomic_fetch_add(&w->next, 1, __ATOMIC_RELAXED);
        if (c >= w->chunks) break;
        u64 first = c * 4096, end = first + 4096 < w->pages ? first + 4096 : w->pages;
        size_t n = 0;
        for (u64 i = first; i < end; i++) {
            u8 *p = w->base + i * 4096;
            if (w->map[i / 8] & (1 << (i % 8))) n += 4096;
            else if (memcmp(p, zero_page, 4096))
                memset(p, 0, 4096); // normal boot may have populated this page
        }
        if (!n) continue;
        char ztag[32], otag[32];
        snprintf(ztag, sizeof ztag, "ramz.%d.%llu", w->high, first / 4096);
        size_t zlen = snap_size(w->s, ztag);
        if (zlen) {
            u64 orig;
            if (zlen < 9 || zlen > 8 + RAM_CAP || !snap_read(w->s, ztag, 0, comp, zlen)) goto bad;
            memcpy(&orig, comp, 8);
            if (orig != n || !unpack_ram(raw, n, comp + 8, zlen - 8))
                goto bad;
        } else {
            snprintf(otag, sizeof otag, "ram.%d.%llu", w->high, first / 4096);
            if (!snap_get(w->s, otag, raw, n)) goto bad;
        }
        n = 0;
        for (u64 i = first; i < end; i++)
            if (w->map[i / 8] & (1 << (i % 8))) {
                memcpy(w->base + i * 4096, raw + n, 4096);
                n += 4096;
            }
        continue;
    bad:
        __atomic_store_n(&w->failed, 1, __ATOMIC_RELAXED);
        break;
    }
    free(raw), free(comp);
    return NULL;
}

static int load_chunks(Snap *s, u8 *base, const u8 *map, u64 pages, int high) {
    RamLoad w = {.s = s, .base = base, .map = map, .pages = pages, .chunks = (pages + 4095) / 4096, .high = high};
    int used = 0;
    for (u64 c = 0; c < w.chunks && used < 2; c++) {
        u64 first = c * 4096, end = first + 4096 < pages ? first + 4096 : pages;
        for (u64 i = first; i < end; i++)
            if (map[i / 8] & (1 << (i % 8))) {
                used++;
                break;
            }
    }
    int nt = used > 1 ? ram_threads(w.chunks) : 1;
    pthread_t t[8];
    int created = 0;
    for (int i = 1; i < nt; i++)
        if (!pthread_create(&t[created], NULL, ram_load_worker, &w)) created++;
    ram_load_worker(&w);
    for (int i = 0; i < created; i++) pthread_join(t[i], NULL);
    return !w.failed;
}

int suspend_memory(Snap *s, int reading, int high) {
    CPU *c = cpus[0];
    u64 pages = (high ? c->hi_size : c->ramsize) >> 12;
    if (!pages) return 1;
    u8 *base = c->ram + ((u64)high << 32);
    size_t bytes = (pages + 7) / 8;
    u8 *map = calloc(bytes, 1);
    if (!map) return 0;
    u64 t0 = host_ns(), nonzero = 0;
    const char *tag = high ? "ram.high.bitmap" : "ram.low.bitmap";
    if (reading) {
        if (!snap_get(s, tag, map, bytes)) goto bad;
        for (u64 i = 0; i < pages; i++)
            if (map[i / 8] & (1 << (i % 8))) nonzero++;
        u64 tmap = host_ns();
        int ok = load_chunks(s, base, map, pages, high);
        if (ok) log_memory("load", high, pages, nonzero, t0, tmap);
        free(map);
        return ok;
    }
    for (u64 i = 0; i < pages; i++)
        if (memcmp(base + i * 4096, zero_page, 4096)) map[i / 8] |= 1 << (i % 8), nonzero++;
    snap_put(s, tag, map, bytes);
    u64 tmap = host_ns();
    int ok = save_chunks(s, base, map, pages, high);
    if (ok) log_memory("save", high, pages, nonzero, t0, tmap);
    free(map);
    return ok;
bad:
    free(map);
    return 0;
}

static int transfer(Snap *s, Machine *m, int reading) {
    const char *dir = reading ? "restore" : "suspend";
    VpState vp[MAXCPU] = {0};
    u64 cpu_ns = 0, t;
    if (!reading) {
        t = host_ns();
        for (int i = 0; i < ncpu; i++) pc_vp_get(i, &vp[i], &m->partition);
        SNAP_PUT(s, "machine", *m);
        ExtraDisk extra[2];
        if (!describe_extra(extra)) return 0;
        SNAP_PUT(s, "machine.disks", extra);
        u32 hpet = !!pc_hpet;
        SNAP_PUT(s, "machine.hpet", hpet);
        u64 layout = layout_hash();
        SNAP_PUT(s, "layout", layout);
        cpu_ns = host_ns() - t;
    }
    t = host_ns();
    int ok = suspend_memory(s, reading, 0) && suspend_memory(s, reading, 1);
    phase(dir, "RAM", host_ns() - t);
    if (!ok) return 0;
    t = host_ns();
    for (int i = 0; i < ncpu; i++) {
        CPU *c = cpus[i];
        Arch a = {0};
        char tag[32];
        snprintf(tag, sizeof tag, "cpu.%d", i);
        if (reading) {
            if (!SNAP_GET(s, tag, a)) return 0;
#define RESTORE(f) memcpy(&c->f, &a.f, sizeof a.f);
            ARCH(RESTORE)
#undef RESTORE
            flags_to_arm(c);
            vp[i] = a.vp;
            if (interp_avx) {
                AvxState y;
                snprintf(tag, sizeof tag, "avx.%d", i);
                if (!SNAP_GET(s, tag, y) || (y.xcr0 != 1 && y.xcr0 != 3 && y.xcr0 != 7)) return 0;
                memcpy(c->yh, y.yh, sizeof c->yh), c->xcr0 = y.xcr0;
            }
        } else {
#define SAVE(f) memcpy(&a.f, &c->f, sizeof a.f);
            ARCH(SAVE)
#undef SAVE
            a.vp = vp[i];
            SNAP_PUT(s, tag, a);
            if (interp_avx) {
                AvxState y = {.xcr0 = c->xcr0};
                memcpy(y.yh, c->yh, sizeof y.yh);
                snprintf(tag, sizeof tag, "avx.%d", i);
                SNAP_PUT(s, tag, y);
            }
        }
    }
    cpu_ns += host_ns() - t;
    if (!reading) snap_put(s, "test.mmio", testdev, 4096);
    else if (!snap_get(s, "test.mmio", testdev, 4096)) return 0;
    if (reading) {
        // Make the restored MSRs visible to device loaders before they reassert any IRQs.
        t = host_ns();
        for (int i = 0; i < ncpu; i++)
            pc_vp_set(i, &vp[i], &m->partition);
        cpu_ns += host_ns() - t;
    }
    phase(dir, "CPU state", cpu_ns);
    Hook *hooks = reading ? load : save;
    // {pc, q35, hda, net, guest, gpu, render}: devices this machine was started without never ran their init
    int present[] = {1, 1, cfg->audio, cfg->net, 1, cfg->gpu, !!cfg->code}; // render: only a firmware (q35) machine has the display device
    for (size_t i = 0; i < sizeof save / sizeof *save; i++)
        if (hooks[i] && present[i]) {
            char label[32];
            snprintf(label, sizeof label, "device %s", devnames[i]);
            t = host_ns();
            hooks[i](s);
            phase(dir, label, host_ns() - t);
        }
    // The display's memory sits in the PCI hole, outside both RAM ranges; q35_load has just put it back in place.
    CPU *c0 = cpus[0];
    if (!reading && c0->fb_size)
        snap_put(s, "ram.fb", c0->ram + c0->fb_pa, c0->fb_size);
    else if (reading && c0->fb_size && snap_size(s, "ram.fb") == c0->fb_size)
        snap_get(s, "ram.fb", c0->ram + c0->fb_pa, c0->fb_size);
    u32 end = 1;
    if (reading) return SNAP_GET(s, "complete", end) && end == 1;
    SNAP_PUT(s, "complete", end);
    return 1;
}

static u64 quiet(int on) {
    u64 drain = 0, t;
    if (on) {
        window_pause_display(1);
        dav_pause(1); // the WebDAV threads take no device lock: stop them changing the shared folder while RAM is saved
        t = host_ns(), render_drain(), drain += host_ns() - t; // CPUs are stopped: no new commands; the queued ones finish before RAM is saved
        pc_lock(); // AHCI is synchronous. Network and HDA DMA also take this lock.
        hda_pause_output(1);
        q35_pause(1);
        pc_serial_pause(1);
        render_pause(1);
        t = host_ns(), gpu_drain(), drain += host_ns() - t;
    } else {
        dav_pause(0);
        render_pause(0);
        pc_serial_pause(0);
        q35_pause(0);
        hda_pause_output(0);
        pc_unlock();
        window_pause_display(0);
    }
    return drain;
}

void suspend_init(const Q35 *config, int linux_guest, u8 *test_device, const char *restore) {
    sf_log = !!getenv("SF_LOG");
    cfg = config;
    restored = restore;
    linux_boot = linux_guest;
    testdev = test_device;
    if (restore) {
        Machine saved, current;
        u64 start = host_ns();
        Snap *s = snap_open(restore);
        u64 bytes = bytes_of(restore);
        phase_bytes("restore", "open", host_ns() - start, bytes);
        guest_pause_tx(1);
        quiet(1);
        u64 resumed = snap_clock = host_ns(), resumed_ticks = mach_absolute_time();
        u64 layout = 0;
        if (s && snap_size(s, "layout") && (!SNAP_GET(s, "layout", layout) || layout != layout_hash())) {
            fprintf(stderr, "suspend: resume refused: saved by a build with a different CPU state layout\n");
            snap_close(s), s = NULL;
        }
        if (!s || !describe(&current) || !SNAP_GET(s, "machine", saved) || (keep_avx(&saved, &current), 0) || !compatible(&saved, &current) || !extra_compatible(s) || !hpet_compatible(s)) {
            fprintf(stderr, "suspend: cannot restore machine from %s\n", restore);
            exit(1);
        }
        // Accept both "xhci2" v2 records and legacy single-connection "xhci" records.
        // Tablet presence lives inside "xhci2" (not Machine.config) so existing XHCI=1 snapshots resume cleanly.
        if ((saved.config & (1u << 6)) && !xhci_snap_ok(s)) {
            fprintf(stderr, "suspend: resume refused: invalid or incompatible xHCI snapshot record\n");
            snap_close(s);
            exit(1);
        }
        if (!transfer(s, &saved, 1) || snap_close(s)) {
            fprintf(stderr, "suspend: cannot restore machine from %s\n", restore);
            exit(1);
        }
        phase_bytes("restore", "total", host_ns() - start, bytes);
        // One shift for every guest clock (devices used snap_clock = resumed); the guest sees only the load's few seconds pass
        u64 elapsed = resumed - saved.frozen;
        u64 ticks = resumed_ticks - saved.pm_ticks;
        for (int i = 0; i < ncpu; i++) {
            cpus[i]->tscadj -= elapsed;
            cpus[i]->pm_offset -= ticks;
        }
        if (!pc_load) // pc_load rebases the APIC, synthetic timers and reference clock itself
            pc_vp_rebase(elapsed);
        // Essplode owns a single-use checkpoint. Consume only after a full
        // restore and before CPUs can change the disk or publish another save.
        const char *managed = getenv("CUMPUTE_SUSPEND_FILE");
        if (managed && !strcmp(managed, restore) && unlink(restore)) {
            fprintf(stderr, "cannot restore: cannot remove %s: %s\n", restore, strerror(errno));
            exit(1);
        }
        guest_time_restore(); // sftools' next hello gets the wall clock
        quiet(0);
        guest_pause_tx(0);
        pc_kick();
    }
    __atomic_store_n(&available, 1, __ATOMIC_RELEASE);
}
const char *suspend_restore_path(void) { return restored; }

// Never rename a checkpoint over the VM's disk, variables, or another unrelated file.
static int destination(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return errno == ENOENT;
    if (!S_ISREG(st.st_mode)) return 0;
    const char *inputs[] = {cfg->disk, extra_path(0), extra_path(1), cfg->vars, cfg->code, cfg->cd, getenv("CD2"), getenv("CD3"), getenv("CD4")};
    for (size_t i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        struct stat input;
        if (inputs[i] && !stat(inputs[i], &input) && input.st_dev == st.st_dev && input.st_ino == st.st_ino)
            return 0;
    }
    Snap *old = snap_open(path);
    return old && !snap_close(old);
}

int q35_shot(const char *name) __attribute__((weak_import)); // control.c; absent in tests that link suspend.o alone
// Essplode shows a suspended machine's card with the picture it stopped at, <machine folder>/last.ppm. Taken here so
// every way of suspending leaves it (the window's close button and Suspend menu, quitting with Suspend on quit),
// not only Essplode's own Suspend button. Written beside it and renamed in, so the card never reads half a picture.
static void suspend_picture(const char *path) {
    const char *managed = getenv("CUMPUTE_SUSPEND_FILE");
    if (!q35_shot || !managed || !*managed || !path || strcmp(path, managed))
        return;
    const char *slash = strrchr(managed, '/');
    char *tmp = NULL, *dst = NULL;
    int dl = slash ? (int)(slash - managed) : 1;
    const char *dir = slash ? managed : ".";
    if (asprintf(&tmp, "%.*s/last.ppm.part", dl, dir) >= 0 && asprintf(&dst, "%.*s/last.ppm", dl, dir) >= 0 &&
        q35_shot(tmp) && rename(tmp, dst))
        fprintf(stderr, "suspend: cannot save the picture: %s\n", strerror(errno));
    if (tmp) unlink(tmp);
    free(tmp), free(dst);
}
void machine_suspend(const char *path) {
    if (pc_serial3_enabled) { fprintf(stderr, "suspend: unavailable with serial monitor\n"); return; }
    if (!__atomic_load_n(&available, __ATOMIC_ACQUIRE) || pthread_mutex_trylock(&request)) {
        fprintf(stderr, "suspend: machine busy\n");
        return;
    }
    if (cfg->vgabios) { // the VGA planes and the IDE channels are not in the snapshot yet
        fprintf(stderr, "suspend: not possible with a legacy BIOS\n");
        pthread_mutex_unlock(&request);
        return;
    }
    char *def = NULL;
    if ((!path || !*path) && getenv("SF_SUSPEND") && *getenv("SF_SUSPEND")) path = getenv("SF_SUSPEND"); // Essplode: <machine folder>/suspend.sfs
    if (!path || !*path) path = getenv("CUMPUTE_SUSPEND_FILE");
    if (!path && cfg->disk && asprintf(&def, "%s.suspend", cfg->disk) >= 0) path = def;
    if (!path || !*path) fprintf(stderr, "suspend: specify a file\n");
    else if (!destination(path)) fprintf(stderr, "suspend: refusing to replace %s\n", path);
    else if (!guest_pause_tx(1)) fprintf(stderr, "suspend: guest serial transfer still busy\n");
    else {
        suspend_picture(path);
        u64 t = host_ns(), start = t;
        int froze = pc_freeze();
        phase("suspend", "freeze CPUs", host_ns() - t);
        if (!froze) fprintf(stderr, "suspend: CPUs did not stop\n");
        else {
            phase("suspend", "drain renderer", quiet(1));
            Machine m;
            u64 frozen = snap_clock = host_ns(), ticks = mach_absolute_time();
            if ((!cfg->code || q35_flush()) && describe(&m)) {
                m.frozen = frozen;
                m.pm_ticks = ticks;
                Snap *s = snap_create(path);
                if (s) {
                    if (!transfer(s, &m, 0)) snap_fail(s);
                    t = host_ns();
                    int failed = snap_close(s);
                    phase("suspend", "fsync", host_ns() - t);
                    if (!failed) {
                        phase_bytes("suspend", "total", host_ns() - start, bytes_of(path));
                        fprintf(stderr, "suspend: suspended to %s\n", path);
                        pc_unlock(); // the file is complete and the CPUs stay stopped: let the window's thread go on, it may wait for this
                        window_away();
                        exit(5);
                    }
                }
            }
            fprintf(stderr, "suspend: suspend failed: %s (check path, disk and free space)\n", path);
            quiet(0);
            pc_thaw();
        }
    }
    guest_pause_tx(0);
    free(def);
    pthread_mutex_unlock(&request);
}
