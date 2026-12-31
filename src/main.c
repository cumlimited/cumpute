// SPDX-License-Identifier: GPL-3.0-only
// Runs Linux (-k) or a bare-metal x86-64 image.
#include "mmu.h"
#include "suspend.h"
#include "aml.h"
#include "q35.h"
#include "net.h"
#include "gpu.h"
#include <mach-o/loader.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <termios.h>
#include <unistd.h>

static int code = -1, bare_gpu;
static u8 dev[4096];
static int mmio(CPU *c, u64 pa, void *b, int n, int wr) { // a page of registers that remember
    if (bare_gpu && pa - 0x30001000 < 4096) {
        pc_lock();
        gpu_mmio(pa - 0x30001000, b, n, wr, 1);
        pc_unlock();
        return 1;
    }
    if (c->ramsize != 0x30000000 || pa < 0x30000000 || pa + n > 0x30001000)
        return pc_mmio(c, pa, b, n, wr);
    if (wr)
        memcpy(dev + (pa & 4095), b, n);
    else
        memcpy(b, dev + (pa & 4095), n);
    return 1;
}
static u64 io(CPU *c, u32 port, int n, int wr, u64 v) {
    pc_lock();
    int known = pc_io(c, port, n, wr, &v);
    pc_unlock();
    if (known)
        return v;
    if (wr && port == 0xe9)
        putchar((int)v);
    else if (wr && port == 0x501) {
        code = (int)v;
        pc_stop(code);
    } else if (!wr && port == 0x510)
        return 0x53464d4d;
    return ~0ull;
}

static void identity(u64 *pt) { // PML4 at 0x1000: the first GiB
    pt[0] = 0x2003;
    pt[512] = 0x3003;
    for (u64 i = 0; i < 512; i++)
        pt[1024 + i] = i << 21 | 0x83;
}
static u8 *slurp(const char *name, size_t *n) {
    FILE *f = fopen(name, "rb");
    if (!f)
        return fprintf(stderr, "main: %s: %s\n", name, strerror(errno)), exit(1), NULL;
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    rewind(f);
    u8 *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n)
        return fprintf(stderr, "main: %s: %s\n", name, strerror(errno)), exit(1), NULL;
    fclose(f);
    return b;
}

/* ---- ACPI tables at 0xe0000 ---- */
static u32 acpi_at;
static void acpi_sum(u8 *t, int n, int at) {
    u8 s = 0;
    for (int i = 0; i < n; i++)
        s += t[i];
    t[at] -= s;
}
static u32 acpi(CPU *c, const char *sig, int rev, const void *body, int n) {
    acpi_at = (acpi_at + 63) & ~63u;
    u32 at = acpi_at, len = 36 + n;
    u8 *t = c->ram + at;
    memcpy(t, sig, 4), memcpy(t + 4, &len, 4);
    t[8] = rev;
    memcpy(t + 10, "SFAST SUPERFST\1\0\0\0SFST\1\0\0\0", 26);
    memcpy(t + 36, body, n);
    acpi_sum(t, len, 9);
    acpi_at += len;
    return at;
}
static u32 acpi_tables(CPU *c) {
    u8 dsdt[16];
    Aml b;
    aml_init(&b, dsdt, sizeof dsdt);
    aml_name(&b, "_S5_"); // Name (_S5, Package (4) {0, 0, 0, 0})
    aml_package(&b, 4);
    for (int k = 0; k < 4; k++)
        aml_int(&b, 0);
    aml_close(&b);
    acpi_at = 0xe0000;
    u32 rsdp = acpi_at;
    acpi_at += 64;
    u32 facs = acpi_at, fl = 64;
    memcpy(c->ram + facs, "FACS", 4), memcpy(c->ram + facs + 4, &fl, 4);
    acpi_at += 64;
    u32 d = acpi(c, "DSDT", 2, dsdt, b.n);
    u8 f[244 - 36] = {0};
#define PUT(off, type, v) do { type v_ = (v); memcpy(f + (off) - 36, &v_, sizeof v_); } while (0)
    PUT(36, u32, facs);
    PUT(40, u32, d);
    PUT(45, u8, 1);       // desktop
    PUT(46, u16, 9);      // SCI
    PUT(56, u32, 0x600);  // PM1a events, control, timer
    PUT(64, u32, 0x604);
    PUT(76, u32, 0x608);
    PUT(88, u8, 4);
    PUT(89, u8, 2);
    PUT(91, u8, 4);
    PUT(96, u16, 0xfff);  // no C2, C3
    PUT(98, u16, 0xfff);
    PUT(108, u8, 0x32);   // century in the CMOS
    PUT(109, u16, 1 | 4); // legacy devices, no VGA; no keyboard controller
    PUT(112, u32, 1 | 4 | 1 << 5 | 1 << 10); // WBINVD, C1, no fixed sleep button, reset register
    PUT(116, u32, 0x00000801 | 0x01 << 24);  // port, 8 bits
    PUT(120, u64, 0xcf9);
    PUT(128, u8, 6);
    PUT(132, u64, facs);
    PUT(140, u64, d);
    u32 fadt = acpi(c, "FACP", 4, f, sizeof f);
    u8 m[8 + MAXCPU * 8 + 64] = {0, 0, 0xe0, 0xfe, 1, 0, 0, 0}; // local APIC address; there are 8259s
    for (int k = 0; k < ncpu; k++)
        memcpy(m + 8 + k * 8, (u8[]){0, 8, k, k, 1, 0, 0, 0}, 8);
    u8 mr[] = {1, 12, 0, 0, 0, 0, 0xc0, 0xfe, 0, 0, 0, 0,  // the I/O APIC
              2, 10, 0, 0, 2, 0, 0, 0, 0, 0,              // IRQ 0 is on pin 2
              2, 10, 0, 9, 9, 0, 0, 0, 13, 0,             // SCI: level, active high
              4, 6, 0xff, 0, 0, 1};                       // LINT1 is NMI
    memcpy(m + 8 + ncpu * 8, mr, sizeof mr);
    u64 x[2] = {fadt, acpi(c, "APIC", 3, m, 8 + ncpu * 8 + sizeof mr)};
    u32 xs = acpi(c, "XSDT", 1, x, sizeof x);
    u8 *r = c->ram + rsdp;
    memcpy(r, "RSD PTR ", 8), memcpy(r + 9, "SFAST ", 6);
    r[15] = 2, r[20] = 36;
    memcpy(r + 24, &xs, 4);
    acpi_sum(r, 20, 8), acpi_sum(r, 36, 32);
    return rsdp;
}

/* Linux through the 64-bit boot protocol (Documentation/arch/x86/boot.rst). */
static u64 load_linux(CPU *c, const char *kernel, const char *initrd, const char *cmd) {
    size_t n, rn = 0;
    u8 *k = slurp(kernel, &n), *bp = c->ram + 0x10000;
    u32 size;
    if (n < 4096 || memcmp(k + 0x202, "HdrS", 4) || !(k[0x236] & 1))
        return fprintf(stderr, "main: %s: not a 64-bit Linux kernel\n", kernel), exit(1), 0;
    size_t off = ((k[0x1f1] ? k[0x1f1] : 4) + 1) * 512;
    u64 at;
    memcpy(&at, k + 0x258, 8);
    memcpy(&size, k + 0x260, 4);
    if (at + size > c->ramsize || at + n > c->ramsize)
        return fprintf(stderr, "main: %s: needs more memory\n", kernel), exit(1), 0;
    memcpy(c->ram + at, k + off, n - off);
    memcpy(bp + 0x1f1, k + 0x1f1, 0x202 + k[0x201] - 0x1f1);
    bp[0x210] = 0xff; // loader type
    bp[0x211] |= 1;
    if (initrd) {
        u8 *r = slurp(initrd, &rn);
        u32 ra = (c->ramsize - rn - 0x10000) & ~0xfffu, rs = rn;
        memcpy(c->ram + ra, r, rn);
        memcpy(bp + 0x218, &ra, 4), memcpy(bp + 0x21c, &rs, 4);
        free(r);
    }
    u32 cp = 0x20000;
    strcpy((char *)c->ram + cp, cmd);
    memcpy(bp + 0x228, &cp, 4);
    u64 rsdp = acpi_tables(c);
    memcpy(bp + 0x70, &rsdp, 8);
    struct __attribute__((packed)) { u64 a, n; u32 t; } e[] = {{0, 0x9f000, 1}, {0x9f000, 0x61000, 2}, {0x100000, c->ramsize - 0x100000, 1},
        {1ull << 32, c->hi_size, 1}};
    bp[0x1e8] = c->hi_size ? 4 : 3;
    memcpy(bp + 0x2d0, e, bp[0x1e8] * sizeof *e);
    u64 gdt[4] = {0, 0, 0x00af9b000000ffff, 0x00cf93000000ffff};
    memcpy(c->ram + 0x8000, gdt, sizeof gdt);
    identity((u64 *)(c->ram + 0x1000));
    free(k);
    return at + 0x200;
}

static struct termios tty;
static void tty_back(void) { tcsetattr(0, TCSANOW, &tty); }
static void *reader(void *a) { // stdin to the serial port; ^A x quits
    (void)a;
    u8 b[256];
    int esc = 0;
    for (ssize_t n; (n = read(0, b, sizeof b)) > 0;) {
        for (int i = 0; i < n; i++) {
            if (esc && b[i] == 'x')
                exit(0);
            if (!esc && b[i] == 1 && isatty(0)) {
                esc = 1;
                continue;
            }
            esc = 0;
            pc_serial_in(b + i, 1);
        }
    }
    return 0;
}

static void *control(void *c) {
    control_loop(c);
    return 0;
}
static u64 load_macho(CPU *c, const char *name) {
    size_t len;
    u8 *img = slurp(name, &len);
    struct mach_header_64 *h = (void *)img;
    if (len < sizeof *h || h->magic != MH_MAGIC_64)
        return fprintf(stderr, "main: %s: not a 64-bit Mach-O image\n", name), exit(1), 0;
    u64 entry = 0;
    struct load_command *l = (void *)(h + 1);
    for (u32 i = 0; i < h->ncmds; i++, l = (void *)((u8 *)l + l->cmdsize)) {
        if (l->cmd == LC_SEGMENT_64) {
            struct segment_command_64 *s = (void *)l;
            if (s->vmaddr + s->vmsize > c->ramsize || s->fileoff + s->filesize > len)
                return fprintf(stderr, "main: bad segment\n"), exit(1), 0;
            memcpy(c->ram + s->vmaddr, img + s->fileoff, s->filesize);
        } else if (l->cmd == LC_UNIXTHREAD)
            entry = ((u64 *)((u8 *)l + 16))[16]; // x86_THREAD_STATE64's rip
    }
    u64 *pt = (u64 *)(c->ram + 0x1000);
    identity(pt);
    /* The first 4 MiB (code, stack, small data) in 4 KiB pages, as an OS maps them. The shadow return stack is mapped
     * with 4 KiB pages too: the M4 is much slower when the two stacks differ in page size (README, "Page sizes"). */
    if (!getenv("BIGPAGES"))
        for (u64 i = 0; i < 1024; i++)
            pt[1536 + i] = i << 12 | 3, pt[1024 + (i >> 9)] = 0x4003 + (i >> 9 << 12);
    free(img);
    return entry;
}

static int interp, stats, window, retina;
static Q35 m;
static u64 mb = 768;
static const char *kernel, *initrd, *cmd = "console=ttyS0", *image;
static const char *restore;
static int machine(void);
static void boot(CPU *c) {
    jit_init(c);
    cpu_reset(c);
    mmu_reset(c);
}
/* The other cores: each on a thread of its own. After a reset they wait for the first one to have set up the machine. */
static int stopped, epoch, ready;
static void *core_thread(void *a) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    CPU *c = hv_cpu((int)(long)a);
    boot(c);
    __atomic_fetch_add(&ready, 1, __ATOMIC_SEQ_CST);
    for (int n = 1;; n++) {
        while (__atomic_load_n(&epoch, __ATOMIC_SEQ_CST) < n)
            usleep(200);
        if (restore && n == 1)
            mmu_reset(c);
        else
            cpu_reset_real(c);
        if (n > 1)
            jit_reset(c);
        pc_run(c, interp);
        if (stats && !interp && !pc_resets)
            fprintf(stderr, "main: core %d: %llu exceptions, %llu instructions interpreted\n", c->id, c->nexc, c->ninterp), jit_stats();
        __atomic_fetch_add(&stopped, 1, __ATOMIC_SEQ_CST);
    }
    return 0;
}
static void cores_stopped(void) {
    while (__atomic_load_n(&stopped, __ATOMIC_SEQ_CST) < ncpu - 1)
        usleep(200);
    stopped = 0;
}
static void *machine_thread(void *a) {
    (void)a;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    int r = machine();
    window_away();
    exit(r);
}
// Explicit host serial connection; the monitor mode is read-only.
static int serial_monitor_open(const char *path, int transmit) {
    if ((strncmp(path, "/dev/cu.usb", sizeof("/dev/cu.usb") - 1) && strncmp(path, "/dev/cu.wchusbserial", sizeof("/dev/cu.wchusbserial") - 1) && strncmp(path, "/dev/cu.SLAB_USBtoUART", sizeof("/dev/cu.SLAB_USBtoUART") - 1)) || strchr(path + 8, '/')) {
        fprintf(stderr, "serial monitor: choose a USB callout device (/dev/cu.usb...)\n");
        return 0;
    }
    int fd = open(path, (transmit ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { perror("serial monitor: open"); return 0; }
    struct stat st;
    struct termios t;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode)) {
        fprintf(stderr, "serial monitor: not a character device\n");
        close(fd); return 0;
    }
    if (tcgetattr(fd, &t)) { perror("serial monitor: inspect termios"); close(fd); return 0; }
    if (ioctl(fd, TIOCEXCL)) { perror("serial monitor: exclusive access"); close(fd); return 0; }
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    t.c_cflag &= ~(CRTSCTS | HUPCL);
    t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    if (cfsetspeed(&t, B115200) || tcsetattr(fd, TCSANOW, &t) || !pc_serial3_set_fd(fd, transmit)) {
        perror("serial monitor: configure"); close(fd); return 0;
    }
    fprintf(stderr, "serial COM3: %s\n", transmit ? "bidirectional, guest-controlled line settings" : "115200 8N1, input only");
    return 1;
}
static void usage(void) {
    fprintf(stderr, "usage: superfast [-r suspend-file] [-i interpreter] [-s statistics] [-t no TSO] [-m MiB] [-p processors] [-g GPU] [-w window] [-R retina] [-F N] [--no-clipboard] [--no-drop] [--share SHARE] image\n"
                    "       superfast [...] -k bzImage [-r initrd] [-a command line]\n"
                    "       superfast [...] [-w window] [-F N] [-g GPU] [-a audio] [--mic] [-n network] -f firmware [-v variables] [-d disk image] [-c CD image]\n"
                    "             --serial-monitor /dev/cu.usb...: input-only USB serial (COM3, 115200 8N1; no suspend)\n"
                    "             --serial-port /dev/cu.usb...: bidirectional USB serial (COM3; no suspend)\n"
                    "             --mic: add a microphone input to HD Audio (with -a, ignored with -b legacy BIOS)\n"
                    "             -v: a missing or empty variables file is made a blank 540672-byte store (the size for edk2-x86_64-code.fd)\n"
                    "             -b VGA-BIOS: the firmware is a legacy BIOS (SeaBIOS), with this option ROM for the display (experimental)\n"
                    "       SF_DISPLAY=WIDTHxHEIGHT sets the initial window size in points (default 1280x800)\n"
                    "       SF_RETINA=1 is the same as -R: ask Windows for the window size in points times the screen's backing scale\n"
                    "       -F N (SF_FULLSCREEN=N): full screen at the start on screen N, 1 = the main screen in [NSScreen screens]; 0 or absent: windowed\n"
                    "environment: SF_KEYS=mac|pc (default mac); SF_RELEASE=ctrl+opt (modifiers ctrl, opt/alt, cmd, shift joined by +)\n"
                    "             SHARE=folder[:folder...] shares Mac folders as WebDAV drive Z:; one folder is served at / as before,\n"
                    "             several are listed at / as /Name/ or /folder-basename/ (SHARE=Docs=/path:/path2), clashes gain ' 2'.\n"
                    "             SF_CLIPBOARD=0 turns clipboard sync off; SF_DROP=0 turns drag and drop (and file paste) off.\n"
                    "             File paste needs both on: Mac file URLs are staged like a drop and reach Explorer as CF_HDROP.\n"
                    "             --no-clipboard, --no-drop and --share SHARE set the same variables.\n"
                    "             CD=image (overridden by -c), CD2=image, CD3=image, CD4=image attach optical media\n"
                    "             SF_BOOT=cd boots the CD drives before the disk (SF_BOOT=disk: the disk first)\n"
                    "             SF_DISKLIGHT=1 shows read/write activity in the window title bar\n"
                    "             SF_BATTERY=0 hides the virtual AC adapter and battery (default: on, mirrors the Mac's battery)\n"
                    "             extra disks: [-2 second disk image] [-3 third disk image], or DISK2=image / DISK3=image in the environment (the flags win)\n"
                    "             FWD=tcp:HOSTPORT:GUESTPORT,udp:HOSTPORT:GUESTPORT forwards 127.0.0.1 host ports to the guest\n"
                    "             SF_CPU_LIMIT=10..100 caps each vCPU thread to that share of wall time (default 100)\n");
}
int main(int argc, char **argv) {
    static const struct option longopts[] = {
        {"no-clipboard", no_argument, 0, 1000},
        {"no-drop", no_argument, 0, 1001},
        {"share", required_argument, 0, 1002},
        {"mic", no_argument, 0, 1003},
        {"serial-monitor", required_argument, 0, 1004},
        {"serial-port", required_argument, 0, 1005},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0},
    };
    int o;
    const char *serial_monitor = NULL;
    int serial_transmit = 0;
    if (getenv("CD") && *getenv("CD")) m.cd = getenv("CD");
    retina = getenv("SF_RETINA") ? atoi(getenv("SF_RETINA")) != 0 : 0; // -R is the same; either turns it on
    while ((o = getopt_long(argc, argv, kernel ? "istgwRnha:b:k:r:m:f:F:v:d:c:p:2:3:" : "istgwRnhab:k:r:m:f:F:v:d:c:p:2:3:", longopts, 0)) >= 0)
        switch (o) {
        case 'i': interp = 1; break;
        case 's': stats = 1; break;
        case 'n': m.net = 1; break;
        case 'g': m.gpu = 1; break;
        case 'w': window = 1; break;
        case 'R': retina = 1; break;
        case 't': jit_tso = 0; break; // ARM's own memory order
        case 'k': kernel = optarg; break;
        case 'r':
            if (!restore) restore = optarg;
            else initrd = optarg;
            break;
        case 'f': m.code = optarg; break;
        case 'b': m.vgabios = optarg; break;
        case 'F': setenv("SF_FULLSCREEN", optarg, 1); break; // window.m reads it; the flag wins over the environment
        case 'v': m.vars = optarg; break;
        case 'd': m.disk = optarg; break;
        case '2': m.disk2 = optarg; break;
        case '3': m.disk3 = optarg; break;
        case 'c': m.cd = optarg; break;
        case 'a':
            if (kernel)
                cmd = optarg;
            else if (optind < argc && argv[optind][0] != '-')
                cmd = argv[optind++];
            else
                m.audio = 1;
            break;
        case 'm': mb = atoi(optarg); break;
        case 'p': ncpu = atoi(optarg); break;
        case 'h': usage(); return 0;
        case 1000: setenv("SF_CLIPBOARD", "0", 1); break;
        case 1001: setenv("SF_DROP", "0", 1); break;
        case 1002: setenv("SHARE", optarg, 1); break;
        case 1003: m.mic = 1; break;
        case 1004: serial_monitor = optarg; serial_transmit = 0; break;
        case 1005: serial_monitor = optarg; serial_transmit = 1; break;
        default: return 2;
        }
    // Keep Linux's historical -r initrd, in either order with -r checkpoint.
    if (kernel && restore) {
        char magic[8];
        FILE *f = fopen(restore, "rb");
        int snap = f && fread(magic, 1, 8, f) == 8 && !memcmp(magic, "SFSNAP1\n", 8);
        if (f) fclose(f);
        if (!snap) {
            const char *tmp = initrd;
            initrd = restore;
            restore = tmp;
        }
    }
    if (!kernel && !m.code && optind >= argc) {
        usage();
        return 2;
    }
    if (ncpu < 1 || ncpu > MAXCPU)
        return fprintf(stderr, "main: 1 to %d processors\n", MAXCPU), 2;
    const char *lim = getenv("SF_CPU_LIMIT");
    if (lim) {
        char *e;
        long v = strtol(lim, &e, 10);
        if (e == lim || *e)
            return fprintf(stderr, "main: SF_CPU_LIMIT must be 10 to 100\n"), 2;
        if (v < 10)
            v = 10;
        if (v > 100)
            v = 100;
        hv_cpu_limit = (int)v;
    }
    int max_mb = m.code || kernel ? 32768 : 3072;
    if (mb < 64 || mb > max_mb)
        return fprintf(stderr, "main: 64 to %d MiB of memory\n", max_mb), 2;
    u64 low_mb = m.code ? 2048 : 3072;
    if (mb > low_mb)
        m.high = (mb - low_mb) << 20, mb = low_mb;
    if (!kernel && !m.code)
        mb = 768; // the test device follows
    bare_gpu = m.gpu && !m.code;
    if (bare_gpu && (kernel || ncpu != 1))
        return fprintf(stderr, "main: bare GPU needs a single-core Mach-O guest\n"), 2;
    if (serial_monitor && (!m.code || m.vgabios || restore))
        return fprintf(stderr, "serial monitor: requires a fresh UEFI machine boot\n"), 2;
    if (serial_monitor && !serial_monitor_open(serial_monitor, serial_transmit)) return 2;
    if (pc_serial3_enabled) setenv("SF_SUSPEND", "", 1);
    image = argv[optind];
    if (!kernel && !m.code) setvbuf(stdout, NULL, _IOLBF, 0);
    if (!window)
        return machine();
    pthread_t t; // the window needs the main thread; the virtual CPU stays on the thread that made it
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);
    pthread_create(&t, &at, machine_thread, 0);
    window_run(m.gpu, retina);
    return 0;
}
static int machine(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); // core 0's thread, like the other cores and the timer thread
    jit_trace = getenv("TRACE") ? atoi(getenv("TRACE")) : 0;
    CPU *c = hv_init(mb << 20);
    if (kernel && !m.code && m.high) {
        c->hi_size = m.high;
        hv_map(c, 1ull << 32, m.high, 2);
    }
    u64 entry = m.code ? 0 : kernel ? load_linux(c, kernel, initrd, cmd) : load_macho(c, image);
    boot(c);
    c->cr3 = 0x1000;
    c->mmio = mmio;
    c->mmio_fast = pc_mmio_fast;
    c->io = io;
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    pc_init(c);
    mmu_reset(c);
    c->rip = entry;
    c->r[RSP] = 0x9fff8;
    if (bare_gpu) {
        gpu_reset(c, 0);
        pc_poll = gpu_poll;
    }
    if (m.code) {
        q35_init(c, &m);
        pc_poll = q35_poll;
        cpu_reset_real(c);
    }
    if (kernel) {
        c->gdt.base = 0x8000, c->gdt.limit = 31;
        c->seg[1].sel = 16, c->seg[0].sel = c->seg[2].sel = c->seg[3].sel = 24;
        c->r[RSI] = 0x10000;
        if (isatty(0)) {
            tcgetattr(0, &tty);
            atexit(tty_back);
            struct termios t = tty;
            cfmakeraw(&t);
            tcsetattr(0, TCSANOW, &t);
        }
    }
    for (long k = 1; k < ncpu; k++) {
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 8 << 20);
        pthread_create(&t, &at, core_thread, (void *)k);
    }
    while (__atomic_load_n(&ready, __ATOMIC_SEQ_CST) < ncpu - 1)
        usleep(200);
    pc_others_on();
    suspend_init(&m, !!kernel, dev, restore);
    if (restore) mmu_reset(c);
    pthread_t input;
    if (kernel)
        pthread_create(&input, 0, reader, 0);
    else
        pthread_create(&input, 0, control, c);
    u64 t = host_ns();
    for (;;) {
        __atomic_fetch_add(&epoch, 1, __ATOMIC_SEQ_CST);
        pc_run(c, interp);
        if (pc_stopping)
            cores_stopped();
        if (!pc_resets || !m.code)
            break;
        pc_lock();
        pc_power_on();
        q35_reset();
        pc_unlock();
        cpu_reset_real(c);
        jit_reset(c);
    }
    t = host_ns() - t;
    if (m.code && m.net)
        net_stop();
    fflush(stdout);
    if (stats) {
        pc_serial_stats();
        fprintf(stderr, "main: %.3f s, core 0: %llu exceptions, %llu instructions interpreted\n", t / 1e9, c->nexc, c->ninterp);
        if (!interp)
            jit_stats(), prof_print();
        if (m.code && m.net)
            net_stats_print();
    }
    int rc;
    if (pc_code >= 0)
        rc = pc_code;
    else {
        if (code < 0)
            fprintf(stderr, "main: halted at rip %llx\n", c->rip);
        rc = code < 0 ? 3 : code;
    }
    if (m.code && (rc == 0 || rc == 4)) // a clean stop, S5 or S4: the disk and vars reach the disk before we exit
        q35_flush();
    return rc;
}
