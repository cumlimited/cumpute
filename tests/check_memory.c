// SPDX-License-Identifier: GPL-3.0-only
// make build/check_memory && build/check_memory
#include "../src/suspend.h"
#include "../src/vp.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int pc_serial3_enabled; // suspend.o asks whether COM3 is in use; check_memory does not link pc.o
int net_82573(void) { return 0; } // suspend.o asks which network card the machine has

static CPU cpu;
CPU *cpus[MAXCPU];
int ncpu = 1, pc_hyperv, pc_hpet;
int interp_avx, interp_sha = 1, no_afp;
u64 host_ns(void) { return 0; }
void flags_to_arm(CPU *c) { (void)c; }
void pc_vp_get(int id, VpState *v, struct Partition *p) { (void)id, (void)v, (void)p; }
void pc_vp_set(int id, const VpState *v, const struct Partition *p) { (void)id, (void)v, (void)p; }
void pc_vp_rebase(u64 t) { (void)t; }
int pc_freeze(void) { return 1; }
void pc_thaw(void) {}
void pc_kick(void) {}
void pc_lock(void) {}
void pc_unlock(void) {}
void pc_serial_pause(int p) { (void)p; }
int q35_flush(void) { return 1; }
void q35_pause(int p) { (void)p; }
int q35_has_xhci(void) { return 0; }
int q35_has_uhci(void) { return 0; }
int xhci_snap_ok(Snap *s) { (void)s; return 0; }
int q35_has_vgpu(void) { return 0; }
int guest_pause_tx(int p) { (void)p; return 1; }
void hda_pause_output(int p) { (void)p; }
void render_pause(int p) { (void)p; }
void render_drain(void) {}
void render_save(Snap *s) {}
void render_load(Snap *s) {}
void guest_time_restore(void) {}
void gpu_drain(void) {}
void window_pause_display(int p) { (void)p; }
void window_away(void) {}
void dav_pause(int p) { (void)p; }

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static u64 checksum(const u8 *p, size_t n) {
    u64 h = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < n; i += 8) {
        u64 v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

static void legacy(void) {
    u8 page0[4096], page2[4096], map = 5;
    for (int i = 0; i < 4096; i++)
        page0[i] = i, page2[i] = i ^ 0xa5;
    char path[] = "/tmp/check_mem_oldXXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    Snap *s = snap_create(path);
    assert(s);
    snap_put(s, "ram.low.bitmap", &map, 1);
    u8 payload[2 * 4096];
    memcpy(payload, page0, 4096), memcpy(payload + 4096, page2, 4096);
    snap_put(s, "ram.0.0", payload, sizeof payload);
    assert(!snap_close(s));
    u8 *ram = malloc(4 * 4096);
    assert(ram);
    memset(ram, 0xa5, 4 * 4096);
    CPU small = {.ram = ram, .ramsize = 4 * 4096};
    cpus[0] = &small;
    s = snap_open(path);
    assert(s && suspend_memory(s, 1, 0));
    assert(!snap_close(s));
    assert(!memcmp(ram, page0, 4096) && !memcmp(ram + 8192, page2, 4096));
    u8 zero[4096] = {0};
    assert(!memcmp(ram + 4096, zero, 4096) && !memcmp(ram + 12288, zero, 4096));
    free(ram), unlink(path);
}

// A machine saved with or without HPET resumes only the same way. suspend_init exits on refusal, so each step is a child.
static int hpet_step(const char *path, int hpet, int saving) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        static u8 ram[4 * 4096], dev[4096];
        static const Q35 config;
        static CPU small;
        small.ram = ram, small.ramsize = sizeof ram, cpus[0] = &small, pc_hpet = hpet;
        if (saving) {
            suspend_init(&config, 0, dev, NULL);
            machine_suspend(path);
            _exit(2);
        }
        suspend_init(&config, 0, dev, path);
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    return WEXITSTATUS(status);
}
static void hpet_setting(void) {
    for (int on = 0; on < 2; on++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/check_mem_hpet%d_%d", on, (int)getpid());
        unlink(path);
        assert(hpet_step(path, on, 1) == 5);
        assert(hpet_step(path, on, 0) == 0);
        assert(hpet_step(path, !on, 0) == 1);
        unlink(path);
    }
}

int main(void) {
    hpet_setting();
    legacy();
    size_t n = 1ull << 30, pages = n >> 12;
    u8 *ram = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(ram != MAP_FAILED);
    u64 rng = 0x123456789abcdef0ull;
    static const char text[] = "Superfast checkpoint memory: repetitive guest code and tables 0123456789 ";
    for (size_t i = 0; i < pages; i++) {
        u8 *p = ram + i * 4096;
        if ((i & 3) == 2) {
            for (int j = 0; j < 4096; j += 8) {
                rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
                memcpy(p + j, &rng, 8);
            }
        } else if ((i & 3) == 3) {
            for (int j = 0; j < 4096; j++)
                p[j] = text[j % (sizeof text - 1)];
            memcpy(p, &i, sizeof i);
        }
    }
    cpu.ram = ram, cpu.ramsize = n, cpu.hi_size = 0;
    cpus[0] = &cpu;
    u64 sum = checksum(ram, n);
    char path[] = "/tmp/check_memoryXXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    double t0 = now();
    Snap *s = snap_create(path);
    assert(s && suspend_memory(s, 0, 0) && !snap_close(s));
    double save = now() - t0;
    struct stat st;
    assert(!stat(path, &st) && st.st_size < (off_t)(n / 2));
    // Inspect physical order independently of the tag index used on restore.
    FILE *fp = fopen(path, "rb");
    assert(fp && !fseek(fp, 8, SEEK_SET));
    for (int i = -1; i < 64; i++) {
        char tag[64];
        if (i < 0) strcpy(tag, "ram.low.bitmap");
        else snprintf(tag, sizeof tag, "ramz.0.%d", i);
        for (size_t j = 0; j <= strlen(tag); j++) assert(getc(fp) == tag[j]);
        u64 length;
        assert(fread(&length, 8, 1, fp) == 1 && length && length <= (16 << 20));
        assert(!fseek(fp, length, SEEK_CUR));
    }
    assert(ftell(fp) == st.st_size);
    fclose(fp);
    memset(ram, 0xa5, n);
    t0 = now();
    s = snap_open(path);
    assert(s && suspend_memory(s, 1, 0) && !snap_close(s));
    double load = now() - t0;
    assert(checksum(ram, n) == sum);
    double live_mb = (double)n / 2 / (1 << 20);
    printf("MEM OK: file %.1f MiB, save %.3f s (%.1f MiB/s), load %.3f s (%.1f MiB/s)\n",
           (double)st.st_size / (1 << 20), save, live_mb / save, load, live_mb / load);
    unlink(path);
    munmap(ram, n);
    return 0;
}
