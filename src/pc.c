// SPDX-License-Identifier: GPL-3.0-only
#include "pc.h"
#include "vp.h"
#include "guest.h"
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <termios.h>
#include <pthread.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
int pc_code = -1;
static int log_;

/* ---- several cores ----
 * Each runs on its own thread with its own local APIC; other threads only set bits in its irr and wake it. The devices,
 * the I/O APIC and the 8259s are used under dev_mu, and the first core runs their timers. */
static pthread_mutex_t dev_mu = PTHREAD_MUTEX_INITIALIZER;
void pc_lock(void) {
    jit_out();
    pthread_mutex_lock(&dev_mu);
}
void pc_unlock(void) {
    pthread_mutex_unlock(&dev_mu);
    jit_in();
}
int pc_trylock(void) {
    return !pthread_mutex_trylock(&dev_mu);
}
void pc_tryunlock(void) {
    pthread_mutex_unlock(&dev_mu);
}
#define LD(x) __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x, v) __atomic_store_n(&(x), v, __ATOMIC_SEQ_CST)

/* The wake-up thread sets a core's irq at its next deadline, so that translated code leaves the VM. */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_timer = PTHREAD_COND_INITIALIZER, cv_cpu[MAXCPU] = {[0 ... MAXCPU - 1] = PTHREAD_COND_INITIALIZER};
static u64 deadline[MAXCPU] = {[0 ... MAXCPU - 1] = ~0ull}, limit_due[MAXCPU];
static int sleeping[MAXCPU], devkick;
static u64 woken[MAXCPU]; // when a sleeping core was called
extern u64 prof_wakes, prof_wake_ns, prof_wake_max;
int pc_stopping;
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <mach/mach_time.h>
static int rt_on = -1;
static u32 rt_ms;
static void precise(int on) { // a sleeping core is a real-time thread, whose timers the Mac does not delay; RTWAKE=0: off
    if (rt_on < 0) {
        rt_on = !getenv("RTWAKE") || atoi(getenv("RTWAKE"));
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        rt_ms = 1000000ull * tb.denom / tb.numer;
    }
    if (!rt_on)
        return;
    if (on) {
        thread_time_constraint_policy_data_t p = {5 * rt_ms, rt_ms / 2, 5 * rt_ms, 0};
        thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    } else {
        thread_standard_policy_data_t p = {0};
        thread_policy_set(mach_thread_self(), THREAD_STANDARD_POLICY, (thread_policy_t)&p, THREAD_STANDARD_POLICY_COUNT);
    }
}
static void wait_for(pthread_cond_t *cv, u64 until) {
    u64 now = host_ns();
    if (until == ~0ull)
        pthread_cond_wait(cv, &mu);
    else if (until > now) {
        struct timespec ts = {(until - now) / 1000000000, (until - now) % 1000000000};
        pthread_cond_timedwait_relative_np(cv, &mu, &ts);
    }
}
static void *timer_thread(void *a) {
    (void)a;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_mutex_lock(&mu);
    for (;;) {
        u64 now = host_ns(), next = ~0ull;
        for (int k = 0; k < ncpu; k++) {
            if (deadline[k] <= now) {
                ST(deadline[k], ~0ull);
                ST(cpus[k]->irq, 1);
            }
            if (deadline[k] < next)
                next = deadline[k];
            if (limit_due[k] && limit_due[k] <= now) {
                limit_due[k] = 0;
                ST(cpus[k]->irq, 1);
            }
            if (limit_due[k] && limit_due[k] < next)
                next = limit_due[k];
        }
        wait_for(&cv_timer, next);
    }
    return 0;
}
static void arm(int k, u64 t) {
    if (LD(deadline[k]) == t)
        return;
    pthread_mutex_lock(&mu);
    if (t < deadline[k])
        pthread_cond_signal(&cv_timer);
    ST(deadline[k], t);
    pthread_mutex_unlock(&mu);
}
static void wake_cpu(int k, int have_mu) { // after what it is to see is in place
    if (!cpus[k])
        return;
    ST(cpus[k]->irq, 1);
    if (LD(sleeping[k])) {
        if (!have_mu)
            pthread_mutex_lock(&mu);
        if (!woken[k] && sleeping[k]) // it may have woken meanwhile; a stale time would count its next sleep
            woken[k] = host_ns();
        pthread_cond_signal(&cv_cpu[k]);
        if (!have_mu)
            pthread_mutex_unlock(&mu);
    }
}
static void wake(int k) { wake_cpu(k, 0); }
void pc_limit_due(int k, u64 t) {
    pthread_mutex_lock(&mu);
    if (limit_due[k] != t) {
        limit_due[k] = t;
        pthread_cond_signal(&cv_timer);
    }
    pthread_mutex_unlock(&mu);
}
static void sleep_until(CPU *c, u64 t) { // or until something wakes it
    jit_out();
    int rt = t != ~0ull && !LD(c->irq);
    if (rt)
        precise(1);
    pthread_mutex_lock(&mu);
    ST(sleeping[c->id], 1);
    if (!LD(c->irq))
        wait_for(&cv_cpu[c->id], t);
    ST(sleeping[c->id], 0);
    static int log = -1;
    if (log < 0)
        log = getenv("SLEEPLOG") != 0;
    if (log && t != ~0ull) { // how late the Mac wakes a core whose timer is due, every 2 s
        static u64 n, late, worst, last, over1;
        u64 now = host_ns(), d = now > t ? now - t : 0;
        n++, late += d, over1 += d > 1000000;
        if (d > worst)
            worst = d;
        if (now - last > 2000000000ull) {
            if (last)
                fprintf(stderr, "sleep: %llu timed sleeps, %.0f us late on average, worst %.2f ms, %llu over 1 ms\n", n, late / 1e3 / n, worst / 1e6, over1);
            n = late = worst = over1 = 0, last = now;
        }
    }
    if (woken[c->id]) {
        u64 d = host_ns() - woken[c->id];
        prof_wakes++, prof_wake_ns += d, woken[c->id] = 0;
        if (d > prof_wake_max)
            prof_wake_max = d;
    }
    pthread_mutex_unlock(&mu);
    if (rt)
        precise(0);
    jit_in();
}
void pc_kick(void) { // the first core looks at the devices
    ST(devkick, 1);
    wake(0);
}

/* ---- local APIC ---- */
static struct Ap aps[MAXCPU];
static int top(const u32 *v) {
    for (int i = 7; i >= 0; i--) {
        u32 x = __atomic_load_n(&v[i], __ATOMIC_RELAXED);
        if (x)
            return i * 32 + 31 - __builtin_clz(x);
    }
    return -1;
}
static void ap_raise(int k, int vec, int level, int have_mu) {
    struct Ap *a = &aps[k];
    u32 b = 1u << (vec & 31);
    if (vec < 16)
        return;
    if (level)
        __atomic_fetch_or(&a->tmr[vec >> 5], b, __ATOMIC_SEQ_CST);
    else if (LD(a->tmr[vec >> 5]) & b)
        __atomic_fetch_and(&a->tmr[vec >> 5], ~b, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&a->irr[vec >> 5], b, __ATOMIC_SEQ_CST);
    wake_cpu(k, have_mu);
}
static void ap_set(int k, int vec, int level) { ap_raise(k, vec, level, 0); }
/* Hyper-V partition registers are shared under pc_lock. The SynIC and timers,
 * like the local APIC, belong to the thread running the VP. */
int pc_hyperv = 1;
static struct Partition partition;
enum { ST_ENABLE = 1, ST_PERIODIC = 2, ST_AUTO = 8, ST_DIRECT = 4096,
       SINT_MASK = 1 << 16, SINT_AUTO_EOI = 1 << 17, SINT_POLL = 1 << 18 };
static struct Synic synic[MAXCPU];

static void sanitize_ap(struct Ap *a);
static void sanitize_synic(struct Synic *s, CPU *c);
static void sanitize_partition(struct Partition *p);
void pc_vp_get(int id, VpState *v, struct Partition *part) {
    v->ap = aps[id];
    v->synic = synic[id];
    if (!id) *part = partition;
}
void pc_vp_set(int id, const VpState *v, const struct Partition *part) {
    if (id < 0 || id >= MAXCPU)
        return;
    struct Ap ap = v->ap;
    struct Synic sy = v->synic;
    sanitize_ap(&ap), sanitize_synic(&sy, cpus[id]);
    aps[id] = ap, synic[id] = sy;
    if (!id && part) {
        struct Partition p = *part;
        sanitize_partition(&p), partition = p;
    }
}
void pc_vp_rebase(u64 elapsed) {
    // Synthetic timers use reference time. Local APIC deadlines use absolute host ns.
    partition.boot += elapsed;
    for (int i = 0; i < ncpu; i++) {
        if (aps[i].due) aps[i].due += elapsed;
        aps[i].start += elapsed;
    }
}

static u64 ref_time(u64 now) { return (now - partition.boot) / 100; }
static int hv_page(CPU *c, u64 v) {
    u64 pa = v & ~4095ull;
    return !(v & 1) || (pa < c->ramsize && c->ramsize - pa >= 4096) ||
           (pa >= 1ull << 32 && pa - (1ull << 32) + 4096 <= c->hi_size);
}
static void ref_page(CPU *c) {
    if (!(partition.tsc & 1))
        return;
    u64 pa = partition.tsc & ~4095ull;
    // Both RDTSC paths return host uptime in ns plus tscadj. One page
    // cannot describe different VP offsets. Sequence zero selects RDMSR.
    u32 zero = 0;
    ram_write(c, pa, &zero, 4);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (int k = 0; k < ncpu; k++)
        if (cpus[k] && cpus[k]->tscadj != c->tscadj)
            return;
    u64 now = host_ns();
    u64 scale = ((__uint128_t)1 << 64) / 100;
    u64 offset = ref_time(now) - (u64)(((__uint128_t)(now + c->tscadj) * scale) >> 64);
    ram_write(c, pa + 4, &zero, 4);
    ram_write(c, pa + 8, &scale, 8);
    ram_write(c, pa + 16, &offset, 8);
    if (!++partition.seq)
        partition.seq++;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ram_write(c, pa, &partition.seq, 4);
}
static int partition_write(CPU *c, u32 m, u64 v) {
    switch (m) {
    case 0x10: // IA32_TSC changes the conversion, never the reference clock
        c->tscadj = v - host_ns();
        ref_page(c);
        return 1;
    case 0x40000000:
        partition.os = v;
        if (!v)
            partition.call &= ~1ull;
        return 1;
    case 0x40000001:
        if (partition.call & 2)
            return 0;
        if (!partition.os)
            v &= ~1ull;
        if (!hv_page(c, v))
            return 0;
        if (v & 1) {
            // mov eax, HV_STATUS_INVALID_HYPERCALL_CODE; ret
            static const u8 stub[4096] = {0xb8, 2, 0, 0, 0, 0xc3, [6 ... 4095] = 0xcc};
            ram_write(c, v & ~4095ull, stub, sizeof stub);
        }
        partition.call = v;
        return 1;
    case 0x40000021:
        if (!hv_page(c, v))
            return 0;
        partition.tsc = v;
        ref_page(c);
        return 1;
    }
    return 0;
}
static void stimer_write(struct Stimer *t, int count, u64 v) {
    if (count) {
        t->count = v;
        if (!v)
            t->config &= ~ST_ENABLE;
        else if (t->config & ST_AUTO)
            t->config |= ST_ENABLE;
    } else
        t->config = v;
    if (!(t->config & (ST_DIRECT | 0xf0000)))
        t->config &= ~ST_ENABLE; // SINT0 cannot be a timer target
    t->pending = t->due = 0;
    if ((t->config & ST_ENABLE) && t->count) {
        t->due = t->count;
        if (t->config & ST_PERIODIC) {
            // Round the initial deadline up so a partial tick cannot
            // shorten the first period.
            u64 elapsed = host_ns() - partition.boot;
            u64 now = elapsed / 100 + (elapsed % 100 != 0);
            t->due = t->count > ~0ull - now ? ~0ull : now + t->count;
        }
    }
}
// Windows writes the stop code and its four parameters here before it restarts from a blue screen. SF_CRASHDUMP=FILE also
// keeps the guest's memory and registers as they are at that moment: FILE.txt and FILE.ram (sparse, by physical address).
static u64 crash[5];
static int crashed; // only the first report since the machine started counts
static void crash_dump(CPU *c, const char *name) {
    char path[1024];
    snprintf(path, sizeof path, "%s.txt", name);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "stop %llx %llx %llx %llx %llx core %d of %d\n", (unsigned long long)crash[0], (unsigned long long)crash[1],
            (unsigned long long)crash[2], (unsigned long long)crash[3], (unsigned long long)crash[4], c->id, ncpu);
    for (int k = 0; k < ncpu; k++) { // the other cores still run: theirs are from their last exit
        CPU *o = cpus[k] ? cpus[k] : c;
        fprintf(f, "core %d rip %llx cr3 %llx gs %llx kgs %llx idt %llx cr2 %llx cpl %d", o->id, (unsigned long long)o->rip, (unsigned long long)o->cr3,
                (unsigned long long)o->gsbase, (unsigned long long)o->kgsbase, (unsigned long long)o->idt.base, (unsigned long long)o->cr2, o->cpl);
        for (int i = 0; i < 16; i++)
            fprintf(f, " %llx", (unsigned long long)o->r[i]);
        fprintf(f, "\n");
    }
    fclose(f);
    snprintf(path, sizeof path, "%s.ram", name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    static const u8 zero[1 << 20];
    for (int part = 0; fd >= 0 && part < 2; part++) {
        u64 at = part ? 1ull << 32 : 0, end = at + (part ? c->hi_size : c->ramsize);
        for (u64 n; at < end; at += n) {
            n = end - at < sizeof zero ? end - at : sizeof zero;
            if (memcmp(c->ram + at, zero, n) && pwrite(fd, c->ram + at, n, at) != (ssize_t)n)
                break;
        }
    }
    if (fd >= 0)
        close(fd);
}
static void crash_msr(CPU *c, int i, u64 *v, int write) {
    if (!write)
        *v = i == 5 ? 1ull << 63 : crash[i];
    else if (i < 5)
        crash[i] = *v;
    else if (*v >> 63 && !__atomic_exchange_n(&crashed, 1, __ATOMIC_ACQ_REL)) {
        fprintf(stderr, "pc: the guest crashed: stop code %llx (%llx, %llx, %llx, %llx) on core %d\n", (unsigned long long)crash[0],
                (unsigned long long)crash[1], (unsigned long long)crash[2], (unsigned long long)crash[3], (unsigned long long)crash[4], c->id);
        if (getenv("SF_CRASHDUMP"))
            crash_dump(c, getenv("SF_CRASHDUMP"));
    }
}
int pc_hv_msr(CPU *c, u32 m, u64 *v, int write) {
    static int lg = -1;
    if (lg < 0) lg = getenv("HVLOG") != 0;
    if (lg && m != 0x40000020) fprintf(stderr, "hv: core %d %s %x %llx\n", c->id, write ? "wr" : "rd", m, write ? *v : 0);
    struct Synic *s = &synic[c->id];
    u64 *reg;
    switch (m) {
    case 0x10: // WRMSR only, normally handled by the interpreter
        if (!write) return 0;
        // fall through
    case 0x40000000: case 0x40000001: case 0x40000021: {
        pc_lock();
        int ok = 1;
        if (write)
            ok = partition_write(c, m, *v);
        else
            *v = m == 0x40000000 ? partition.os : m == 0x40000001 ? partition.call : partition.tsc;
        pc_unlock();
        return ok;
    }
    case 0x40000002: if (!write) *v = c->id; return !write;
    case 0x40000100 ... 0x40000105: crash_msr(c, m & 7, v, write); return 1;
    case 0x40000020: if (!write) *v = ref_time(host_ns()); return !write;
    case 0x40000080: reg = &s->control; break;
    case 0x40000081: if (!write) *v = 1; return !write;
    case 0x40000082: case 0x40000083:
        reg = m == 0x40000082 ? &s->siefp : &s->simp;
        if (write && (*v & 1) && *v != *reg) {
            static const u8 zero[4096];
            if (!hv_page(c, *v))
                return 0;
            ram_write(c, *v & ~4095ull, zero, sizeof zero);
        }
        break;
    case 0x40000084: // EOM: recheck occupied message slots at the next poll
        if (write) s->eom = 1, ST(c->irq, 1);
        else *v = 0;
        return 1;
    case 0x40000090 ... 0x4000009f:
        if (write && !(*v & SINT_MASK) && (*v & 255) < 16)
            return 0;
        reg = &s->sint[m & 15];
        break;
    case 0x400000b0 ... 0x400000b7: {
        struct Stimer *t = &s->timer[(m & 7) >> 1];
        if (!write) {
            *v = m & 1 ? t->count : t->config;
            return 1;
        }
        stimer_write(t, m & 1, *v);
        ST(c->irq, 1); // leave jit_run to recompute the wake-up deadline
        return 1;
    }
    default: return 0;
    }
    if (write) {
        *reg = *v;
        ST(c->irq, 1);
    } else
        *v = *reg;
    return 1;
}
static void timer_message(CPU *c, struct Synic *s, int i, u64 now) {
    struct Stimer *t = &s->timer[i];
    int slot = t->config >> 16 & 15;
    u64 sint = s->sint[slot];
    int vec = sint & 255;
    int masked = (sint & SINT_MASK) && !(sint & SINT_POLL);
    if (!(s->control & s->simp & 1) || (masked && !s->eom))
        return;
    u64 pa = (s->simp & ~4095ull) + slot * 256;
    u32 *type = (u32 *)(c->ram + pa);
    if (LD(*type)) {
        u8 pending = 1;
        // MessagePending: guest clears type then writes EOM.
        if (!(LD(c->ram[pa + 5]) & 1))
            ram_write(c, pa + 5, &pending, 1);
        if (LD(*type))
            return;
    }
    // HV_MESSAGE_HEADER followed by HV_TIMER_MESSAGE_PAYLOAD. Publish type last.
    u64 msg[5] = {24ull << 32, 0, i, t->pending, now};
    u32 expired = 0x80000010;
    ram_write(c, pa + 4, (u8 *)msg + 4, sizeof msg - 4);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ram_write(c, pa, &expired, 4);
    t->pending = 0;
    if (masked || (sint & SINT_POLL))
        return;
    if (sint & SINT_AUTO_EOI)
        s->auto_eoi[vec >> 5] |= 1u << (vec & 31);
    ap_set(c->id, vec, 0);
}
static u64 synthetic_timers(CPU *c, u64 ns, u64 next) {
    struct Synic *s = &synic[c->id];
    u64 now = ref_time(ns);
    for (int i = 0; i < 4; i++) {
        struct Stimer *t = &s->timer[i];
        if (t->due && t->due <= now) {
            if (t->config & ST_DIRECT)
                ap_set(c->id, t->config >> 4 & 255, 0);
            else if (!t->pending)
                t->pending = t->due;
            if (t->config & ST_PERIODIC)
                t->due = now - (now - t->due) % t->count + t->count;
            else
                t->due = 0, t->config &= ~ST_ENABLE;
        }
        if (t->pending)
            timer_message(c, s, i, now);
        if (t->due > now && t->due - now <= (~0ull - ns) / 100) {
            u64 due = partition.boot + t->due * 100; // boot may have wrapped (pc_load); the sum has not
            if (due < next)
                next = due;
        }
    }
    s->eom = 0;
    return next;
}

static int ap_on(CPU *c) { return c->apicbase >> 11 & 1 && aps[c->id].svr & 256; }
static u32 ap_ppr(CPU *c) {
    struct Ap *a = &aps[c->id];
    int s = top(a->isr);
    u32 t = c->cr8 << 4 | (a->tpr & 15), v = s < 0 ? 0 : s & 0xf0;
    return (t & 0xf0) >= v ? t : v;
}
static u32 ap_apr(CPU *c) {
    struct Ap *a = &aps[c->id];
    int r = top(a->irr), s = top(a->isr);
    u32 t = c->cr8 << 4 | (a->tpr & 15), tc = t >> 4, rc = r < 0 ? 0 : r >> 4, sc = s < 0 ? 0 : s >> 4;
    if (tc >= rc && tc > sc)
        return t;
    u32 m = tc > rc ? tc : rc;
    return (sc > m ? sc : m) << 4;
}
/* The cores an interrupt message is for. */
static u32 targets(u32 dest, int logical) {
    u32 m = 0;
    for (int k = 0; k < ncpu; k++) {
        struct Ap *a = &aps[k];
        u32 l = a->ldr >> 24;
        int hit = dest == 0xff;
        if (!hit && !logical)
            hit = a->id == dest;
        else if (!hit)
            hit = a->dfr >> 28 == 15 ? (l & dest) != 0 : l >> 4 == dest >> 4 && l & dest & 15;
        m |= (u32)hit << k;
    }
    return m;
}
static void deliver(u32 set, int mode, int vec, int level, int have_mu) { // mode: 0 fixed, 1 lowest priority, 4 NMI, 5 INIT, 6 SIPI
    if (mode == 1 && set & (set - 1)) {
        int pick = -1;
        u32 best = ~0u;
        for (int k = 0; k < ncpu; k++) {
            if (!(set >> k & 1))
                continue;
            u32 p = cpus[k] ? ap_apr(cpus[k]) : aps[k].tpr & 255;
            if (pick < 0 || p < best || (p == best && LD(sleeping[k]) && !LD(sleeping[pick])))
                pick = k, best = p;
        }
        if (pick >= 0)
            set = 1u << pick;
    }
    for (int k = 0; k < ncpu; k++)
        if (set >> k & 1)
            switch (mode) {
            case 0: case 1: ap_raise(k, vec, level, have_mu); break;
            case 4: ST(aps[k].nmi, 1), wake_cpu(k, have_mu); break;
            case 5: ST(aps[k].sipi, 0), ST(aps[k].init, 1), wake_cpu(k, have_mu); break;
            case 6: ST(aps[k].sipi, 0x100 | vec), wake_cpu(k, have_mu); break;
            }
}
static u32 ap_div(struct Ap *a) {
    int k = (a->tdcr & 3) | (a->tdcr >> 1 & 4);
    return k == 7 ? 1 : 2u << k;
}
void pc_tscdeadline(CPU *c, u64 v) { // MSR 6E0
    struct Ap *a = &aps[c->id];
    if ((a->lvt[0] >> 17 & 3) != 2)
        return;
    a->tscdl = v;
    if (!v)
        a->due = 0;
    else {
        u64 now = host_ns();
        s64 left = (s64)(v - (now + c->tscadj));
        a->due = left <= 0 ? (now ? now : 1) : now + (u64)left;
    }
    c->irq = 1;
}
u64 pc_tscdeadline_rd(CPU *c) { return aps[c->id].tscdl; }
static void ap_timer(CPU *c, u64 now) {
    struct Ap *a = &aps[c->id];
    if (!a->due || now < a->due)
        return;
    int mode = a->lvt[0] >> 17 & 3;
    if (!(a->lvt[0] >> 16 & 1))
        ap_set(c->id, a->lvt[0] & 255, 0);
    if (mode == 1) {
        u64 p = (u64)a->tmict * ap_div(a);
        a->start = a->due + (now - a->due) / p * p; // ticks missed while stopped are lost
        a->due = a->start + p;
    } else
        a->due = a->tscdl = 0;
}
static void io_eoi(int vec);
static u32 ap_rd(CPU *c, u32 r) {
    struct Ap *a = &aps[c->id];
    switch (r >> 4) {
    case 2: return a->id << 24;
    case 3: return 0x50014;
    case 8: return c->cr8 << 4 | (a->tpr & 15);
    case 9: return ap_apr(c);
    case 0xa: return ap_ppr(c);
    case 0xd: return a->ldr;
    case 0xe: return a->dfr | 0x0fffffff;
    case 0xf: return a->svr;
    case 0x10 ... 0x17: return a->isr[(r >> 4) - 0x10];
    case 0x18 ... 0x1f: return a->tmr[(r >> 4) - 0x18];
    case 0x20 ... 0x27: return a->irr[(r >> 4) - 0x20];
    case 0x28: return a->esr;
    case 0x30: return a->icr;
    case 0x31: return a->icr2;
    case 0x32 ... 0x37: return a->lvt[(r >> 4) - 0x32];
    case 0x38: return a->tmict;
    case 0x39: {
        u64 now = host_ns();
        u32 mode = a->lvt[0] >> 17 & 3;
        if (!a->due || mode == 2)
            return 0;
        u32 d = ap_div(a);
        u64 e = (now > a->start ? now - a->start : 0) / d;
        if (mode == 1) {
            if (!a->tmict)
                return 0;
            return a->tmict - (u32)(e % a->tmict);
        }
        if (now >= a->due)
            return 0;
        return e >= a->tmict ? 0 : a->tmict - (u32)e;
    }
    case 0x3e: return a->tdcr;
    }
    return 0;
}
static int ap_wr(CPU *c, u32 r, u32 v, int fast) {
    struct Ap *a = &aps[c->id];
    switch (r >> 4) {
    case 2: a->id = v >> 24; break;
    case 8:
        a->tpr = v & 255;
        c->cr8 = v >> 4 & 15;
        c->irq = 1;
        break;
    case 0xb: {
        int s = top(a->isr);
        if (s >= 0) {
            // Sample once. A peer can change TMR between a preflight and the EOI.
            int level = LD(a->tmr[s >> 5]) >> (s & 31) & 1;
            if (fast && level)
                return 0;
            a->isr[s >> 5] &= ~(1u << (s & 31));
            if (level)
                pc_lock(), io_eoi(s), pc_unlock();
        }
        if (top(a->irr) >= 0)
            c->irq = 1;
        break;
    }
    case 0xd: a->ldr = v & 0xff000000; break;
    case 0xe: a->dfr = v; break;
    case 0xf:
        a->svr = v & 0x1ff;
        for (int i = 0; i < 6 && !(v & 256); i++)
            a->lvt[i] |= 1 << 16;
        c->irq = 1;
        break;
    case 0x28: a->esr = 0; break;
    case 0x30: {
        // Reserve the wakeup mutex before any side effect, never wait in hv_enter.
        if (fast && pthread_mutex_trylock(&mu))
            return 0;
        a->icr = v & ~(1u << 12);
        int sh = v >> 18 & 3, dm = v >> 8 & 7;
        u32 all = (1u << ncpu) - 1, self = 1u << c->id;
        if (dm != 5 || (v >> 14 & 1)) // ignore INIT level de-assert
            deliver(sh == 0 ? targets(a->icr2 >> 24, v >> 11 & 1) : sh == 1 ? self : sh == 2 ? all : all & ~self, dm, v & 255, 0, fast);
        if (fast)
            pthread_mutex_unlock(&mu);
        break;
    }
    case 0x31: a->icr2 = v; break;
    case 0x32 ... 0x37: {
        int k = (r >> 4) - 0x32, old = a->lvt[0] >> 17 & 3;
        a->lvt[k] = v & (k ? 0x7ffff : 0x700ff);
        if (!(a->svr & 256))
            a->lvt[k] |= 1 << 16;
        if (!k && (old == 2) != ((v >> 17 & 3) == 2))
            a->due = a->tscdl = 0;
        c->irq = 1;
        break;
    }
    case 0x38:
        a->tmict = v;
        if ((a->lvt[0] >> 17 & 3) != 2) {
            a->start = host_ns();
            a->due = v ? a->start + (u64)v * ap_div(a) : 0;
            c->irq = 1;
        }
        break;
    case 0x3e: a->tdcr = v & 11; break;
    }
    return 1;
}
static void ap_power_on(int k) {
    struct Ap *a = &aps[k];
    CPU *c = cpus[k];
    memset(a, 0, offsetof(struct Ap, init)); // a SIPI may be here already
    memset(&synic[k], 0, sizeof synic[k]);
    synic[k].control = 1; // SCONTROL starts enabled (Windows never writes it)
    for (int i = 0; i < 16; i++)
        synic[k].sint[i] = SINT_MASK;
    a->id = k;
    a->dfr = ~0u;
    a->svr = 0xff;
    for (int i = 0; i < 6; i++)
        a->lvt[i] = 1 << 16;
    a->parked = k != 0;
    c->cr8 = 0;
    c->apicbase = 0xfee00800 | (k ? 0 : 0x100);
    c->halted = c->shadow = c->intwait = c->tprwait = 0;
}

/* ---- I/O APIC ---- */
static struct {
    u32 sel, id, level; // level: the input lines
    u64 rt[24];
} io;
// level holds each pin as asserted (1) or not: every source here reports assertion, whatever the pin's polarity
// (bit 13), which only records how the guest set the wire up
static int io_active(int p) { return io.level >> p & 1; }
static void io_fire(int p) {
    u64 e = io.rt[p];
    if ((e >> 16 & 1) || !io_active(p))
        return;
    int lev = e >> 15 & 1, dm = e >> 8 & 7;
    if (lev) {
        if (e >> 14 & 1)
            return;
        io.rt[p] |= 1 << 14;
    }
    deliver(targets(e >> 56, e >> 11 & 1), dm, e & 255, lev, 0);
}
static void io_eoi(int vec) {
    for (int p = 0; p < 24; p++)
        if ((io.rt[p] & 0xff) == (u32)vec && io.rt[p] >> 14 & 1) {
            io.rt[p] &= ~(1ull << 14);
            io_fire(p);
        }
}
static void io_line(int p, int on) {
    u32 old = io.level >> p & 1;
    on = !!on;
    io.level = (io.level & ~(1u << p)) | (u32)on << p;
    if (on && ((io.rt[p] >> 15 & 1) || !old))
        io_fire(p);
}

/* ---- the two 8259s ---- */
static struct Pic { u8 irr, isr, imr, base, icw, init, rdisr, elcr, lines, aeoi, smm, low, ar, poll; } pic[2];
static int pic_top(struct Pic *p, u8 b) { // highest priority set level, or -1
    for (int k = 0; k < 8; k++) {
        int n = (p->low + 1 + k) & 7;
        if (b >> n & 1)
            return n;
    }
    return -1;
}
static int pic_pend(struct Pic *p) { // the request to serve, or -1
    u8 r = p->irr & ~p->imr;
    if (!r)
        return -1;
    int n = pic_top(p, r);
    u8 s = p->isr;
    if (p->smm)
        s &= ~p->imr;
    if (p == pic && n == 2) // the slave nests
        s &= ~4;
    if (s) {
        int c = pic_top(p, s);
        if ((n + 7 - p->low & 7) >= (c + 7 - p->low & 7))
            return -1;
    }
    return n;
}
static void pic_update(void) {
    for (int k = 0; k < 2; k++) {
        u8 e = pic[k].elcr;
        pic[k].irr = (pic[k].irr & ~e) | (e & pic[k].lines);
    }
    if (pic_pend(&pic[1]) >= 0)
        pic[0].irr |= 4;
    else
        pic[0].irr &= ~4;
}
static void pic_line(int n, int on) {
    struct Pic *p = &pic[n >> 3];
    u8 b = 1 << (n & 7);
    if (on && (!(p->lines & b) || p->elcr & b))
        p->irr |= b;
    p->lines = on ? p->lines | b : p->lines & ~b;
    pic_update();
}
static void pic_accept(struct Pic *p, int n) {
    if (!(p->elcr >> n & 1))
        p->irr &= ~(1 << n);
    if (!p->aeoi)
        p->isr |= 1 << n;
    else if (p->ar)
        p->low = n;
}
static int pic_ack1(struct Pic *p) {
    int n = pic_pend(p);
    if (n < 0)
        return p->base + 7; // spurious
    pic_accept(p, n);
    return p->base + n;
}
static int pic_ack(void) {
    int v = pic_ack1(&pic[0]);
    if (v == pic[0].base + 2)
        v = pic_ack1(&pic[1]);
    pic_update();
    return v;
}
static int pic_poll(struct Pic *p) {
    int n = pic_pend(p);
    if (n < 0)
        return 0;
    pic_accept(p, n);
    pic_update(); // the master's poll does not acknowledge the slave: the guest polls that one itself
    return 0x80 | n;
}
static void pic_eoi(struct Pic *p, u8 x) {
    int cmd = x >> 5, n = x & 7;
    if (cmd == 1 || cmd == 5) {
        int c = pic_top(p, p->isr);
        if (c >= 0) {
            p->isr &= ~(1 << c);
            if (cmd == 5) // rotate on non-specific EOI; automatic rotation is for automatic EOI only
                p->low = c;
        }
    } else if (cmd == 3 || cmd == 7) {
        p->isr &= ~(1 << n);
        if (cmd == 7)
            p->low = n;
    } else if (cmd == 0) // OCW2 000: clear rotate in automatic EOI mode; 010 is a no-op
        p->ar = 0;
    else if (cmd == 4)
        p->ar = 1;
    else if (cmd == 6)
        p->low = n;
}
static void pic_io(int s, int a, int wr, u64 *v) {
    struct Pic *p = &pic[s];
    if (!wr) {
        if (a)
            *v = p->imr;
        else if (p->poll) {
            p->poll = 0;
            *v = pic_poll(p);
        } else
            *v = p->rdisr ? p->isr : p->irr;
        return;
    }
    u8 x = *v;
    if (!a) {
        if (x & 16) {
            u8 e = p->elcr, l = p->lines;
            memset(p, 0, sizeof *p);
            p->elcr = e, p->lines = l, p->init = 1, p->icw = x, p->low = 7;
        } else if (x & 8) {
            if (x & 2)
                p->rdisr = x & 1;
            if (x & 64)
                p->smm = x >> 5 & 1;
            p->poll = x >> 2 & 1;
        } else
            pic_eoi(p, x);
    } else if (p->init == 1)
        p->base = x & 0xf8, p->init = p->icw & 2 ? (p->icw & 1 ? 3 : 0) : 2;
    else if (p->init == 2)
        p->init = p->icw & 1 ? 3 : 0;
    else if (p->init == 3)
        p->aeoi = x >> 1 & 1, p->init = 0;
    else
        p->imr = x;
    pic_update();
    pc_kick();
}
#ifdef PC_TEST
int pc_pic_test_ack(void) {
    pc_lock();
    int v = pic_ack();
    pc_unlock();
    return v;
}
void pc_pic_test_set_irr(int s, u8 v) {
    pc_lock();
    pic[s].irr = v;
    pc_unlock();
}
#endif
void pc_irq(int gsi, int level) {
    if (gsi < 16)
        pic_line(gsi, level);
    io_line(gsi == 0 ? 2 : gsi, level);
    pc_kick();
}

/* ---- 8254 ---- */
#define PIT_HZ 1193182ull
static struct Pit { u32 count, reload; u8 mode, rw, bcd, latched, wbyte, rbyte, lsb, gate, stat, statl; u16 latch; u64 t0, next; int armed; } pit[3];
static u8 port61;
static u64 p61_off; // port 61h bit 4's tick runs on host_ns() - p61_off, rebased by a suspend load
static u64 p2n(u64 t) { return (u128)t * 1000000000 / PIT_HZ; }
static u64 n2p(u64 n) { return (u128)n * PIT_HZ / 1000000000; }
static u32 pit_r(struct Pit *p) { return p->reload ? p->reload : 65536; }
static int pit_run(int k, struct Pit *p) {
    int m = p->mode & 7;
    if (!(p->armed & 1))
        return 0;
    if (m == 1 || m == 5 || k != 2)
        return 1;
    return p->gate;
}
static u64 pit_ticks(int k, struct Pit *p) {
    u64 t = p->count, now = host_ns();
    if (pit_run(k, p) && now > p->t0)
        t += n2p(now - p->t0);
    return t;
}
static u32 pit_now(int k, struct Pit *p) {
    u64 t = pit_ticks(k, p);
    u32 r = pit_r(p);
    int m = p->mode & 7;
    if (m == 2)
        return (u16)(r - t % r);
    if (m == 3) {
        u32 ph = t % r, h = (r + 1) / 2;
        return (u16)(ph < h ? r - 2 * ph : r - (r & 1) - 2 * (ph - h));
    }
    return (u16)(r - t);
}
static int pit_out(int k, struct Pit *p) {
    u64 t = pit_ticks(k, p);
    u32 r = pit_r(p);
    switch (p->mode & 7) {
    case 0: return p->armed && t >= r;
    case 1: return !p->armed || t >= r;
    case 2:
        if (k == 2 && !p->gate)
            return 1;
        return !p->armed || t % r != r - 1;
    case 3:
        if (k == 2 && !p->gate)
            return 1;
        return !p->armed || t % r < (r + 1) / 2;
    case 4: case 5: return !p->armed || t < r || t >= r + 1;
    }
    return 1;
}
static u8 pit_stat(int k, struct Pit *p) {
    return pit_out(k, p) << 7 | (p->mode & 0x80 ? 0x40 : 0) | p->rw << 4 | (p->mode & 7) << 1 | p->bcd;
}
static void pit_latch(int k) {
    struct Pit *p = &pit[k];
    if (!p->latched)
        p->latch = pit_now(k, p), p->latched = 1, p->rbyte = 0;
}
static void pit_load(int k, u32 v) {
    struct Pit *p = &pit[k];
    int m = p->mode & 7;
    p->reload = v & 0xffff;
    p->mode &= 0x7f;
    p->count = 0;
    p->t0 = host_ns();
    p->armed = 1;
    if ((m == 1 || m == 5) && k == 2)
        p->armed = 0;
    p->next = k == 0 && p->armed ? p->t0 + p2n(pit_r(p)) : 0;
    pc_kick();
}
static void pit_gate(int k, int level) {
    struct Pit *p = &pit[k];
    level = !!level;
    if (p->gate == level)
        return;
    u64 now = host_ns(), t = p->count;
    int m = p->mode & 7;
    u32 r = pit_r(p);
    if (pit_run(k, p) && now > p->t0)
        t += n2p(now - p->t0);
    if (level) {
        p->gate = 1;
        if (!(p->mode & 0x80)) {
            if (m == 1 || m == 5) {
                p->armed = 1, p->count = 0, p->t0 = now;
                p->next = k == 0 ? now + p2n(r) : 0;
            } else if (m == 2 || m == 3)
                p->armed = 1, p->count = 0, p->t0 = now;
            else
                p->count = t > 0xffffffffu ? 0xffffffffu : (u32)t, p->t0 = now;
        }
    } else {
        p->gate = 0;
        if (m == 0 || m == 4)
            p->count = t > 0xffffffffu ? 0xffffffffu : (u32)t, p->t0 = now;
        else if (m == 2 || m == 3)
            p->count = (u32)(t % r), p->t0 = now;
    }
    pc_kick();
}
static void pit_timer(u64 now) {
    struct Pit *p = &pit[0];
    if (!p->next || now < p->next)
        return;
    int m = p->mode & 7;
    pc_irq(0, 0);
    pc_irq(0, 1);
    if (m == 2 || m == 3) {
        u32 r = pit_r(p);
        p->next = p->t0 + p2n((n2p(now - p->t0) / r + 1) * r);
        if (p->next <= now)
            p->next = now + p2n(r);
    } else
        p->next = 0;
}
int pc_hpet;
/* ---- HPET ---- */
#define HPET_PERIOD_FS 10000000ull // 10 ns: a 100 MHz main counter
#define HPET_TICK_NS 10ull
#define HPET_T_EN 4
#define HPET_T_PERIODIC 8
#define HPET_T_LEVEL 2
#define HPET_T_VAL_SET 0x40
#define HPET_T_32BIT 0x100
#define HPET_T_FSB 0x4000
#define HPET_T_CAP (0x8030 | 0xc00ull << 32) // periodic and 64-bit capable, FSB route capable; I/O APIC pins 10 and 11, which nothing else uses
#define HPET_T_WR 0x7f4e
static struct HpetTimer {
    u64 config, cmp, next, period, fsb;
    int armed, line, lroute;
} hpet_t[3];
struct HpetState { u32 config, status; u64 base, t0, due; int on; };
static struct HpetState hpet;
// Publish the counter origin as one lock-free pair. A stopped clock never accrues ticks.
typedef unsigned __int128 HpetOrigin;
static HpetOrigin hpet_origin;
_Static_assert(__atomic_always_lock_free(sizeof(HpetOrigin), 0), "atomic HPET origin");
static void hpet_publish(void) {
    HpetOrigin t0 = hpet.on ? hpet.t0 : ~0ull;
    ST(hpet_origin, t0 << 64 | hpet.base);
}
static u64 hpet_value(u64 base, u64 t0, u64 now) {
    u64 add = (now > t0 ? now - t0 : 0) / HPET_TICK_NS;
    return add > ~0ull - base ? ~0ull : base + add;
}
static u64 hpet_count(u64 now) {
    return hpet.on ? hpet_value(hpet.base, hpet.t0, now) : hpet.base;
}
static void hpet_deassert(int i) {
    if (hpet_t[i].line) {
        hpet_t[i].line = 0;
        pc_irq(hpet_t[i].lroute, 0);
    }
}
static void hpet_fire(int i) {
    struct HpetTimer *t = &hpet_t[i];
    hpet.status |= 1u << i;
    if (t->config & HPET_T_FSB) {
        pc_msi((u32)t->fsb, (u32)(t->fsb >> 32));
        return;
    }
    int route = (hpet.config & 2) && i < 2 ? (i ? 8 : 0) : (int)(t->config >> 9 & 31);
    if (route >= 24)
        return;
    if (t->config & HPET_T_LEVEL) {
        t->lroute = route;
        if (!t->line) {
            t->line = 1;
            pc_irq(route, 1);
        }
    } else {
        pc_irq(route, 1);
        pc_irq(route, 0);
    }
}
static int hpet_match(const struct HpetTimer *t, u64 cnt) {
    if (t->config & HPET_T_32BIT)
        return (s32)((u32)cnt - (u32)t->next) >= 0;
    return (s64)(cnt - t->next) >= 0;
}
static void hpet_update(u64 now) {
    u64 cnt = hpet_count(now), next = 0;
    if (hpet.on)
        for (int i = 0; i < 3; i++) {
            struct HpetTimer *t = &hpet_t[i];
            if (!(t->config & HPET_T_EN) || !t->armed)
                continue;
            if (hpet_match(t, cnt)) {
                hpet_fire(i);
                if (t->config & HPET_T_PERIODIC) {
                    u64 p = t->period;
                    if (!p)
                        t->armed = 0;
                    else if (t->config & HPET_T_32BIT) {
                        u32 cur = (u32)cnt, nx = (u32)t->next, pp = (u32)p;
                        t->next = nx + ((u32)(cur - nx) / pp + 1) * pp;
                    } else
                        t->next += ((cnt - t->next) / p + 1) * p;
                } else
                    t->armed = 0;
            }
            if (!(t->config & HPET_T_EN) || !t->armed)
                continue;
            u64 rem;
            if (t->config & HPET_T_32BIT) {
                u32 cur = (u32)cnt, tg = (u32)t->next;
                rem = (s32)(cur - tg) >= 0 ? 0 : (u32)(tg - cur);
            } else {
                if ((s64)(cnt - t->next) >= 0)
                    rem = 0;
                else
                    rem = t->next - cnt;
            }
            u64 add = rem > (~0ull - now) / HPET_TICK_NS ? ~0ull - now : rem * HPET_TICK_NS;
            u64 due = now + add;
            if (!next || due < next)
                next = due;
        }
    hpet.due = next;
}
static void hpet_reset(void) {
    memset(hpet_t, 0, sizeof hpet_t);
    memset(&hpet, 0, sizeof hpet);
    hpet.t0 = host_ns();
    hpet_publish();
}
static u64 hpet_reg_rd(u32 off, u64 now) {
    if (off == 0)
        return 1 | (u64)2 << 8 | 1ull << 13 | 1ull << 15 | HPET_PERIOD_FS << 32;
    if (off == 0x10)
        return hpet.config & 3;
    if (off == 0x20)
        return hpet.status;
    if (off == 0xf0)
        return hpet_count(now);
    if (off >= 0x100 && off < 0x160) {
        int k = (off - 0x100) >> 5;
        switch ((off - 0x100) & 31) {
        case 0: return hpet_t[k].config | HPET_T_CAP;
        case 8: return hpet_t[k].cmp;
        case 16: return hpet_t[k].fsb;
        }
    }
    return 0;
}
static void hpet_reg_wr(u32 off, u64 v, u64 now) {
    if (off == 0x10) {
        v &= 3;
        if (hpet.on && !(v & 1)) {
            hpet.base = hpet_count(now);
            hpet.on = 0;
            hpet.t0 = now;
            for (int i = 0; i < 3; i++)
                hpet_deassert(i);
        } else if (!hpet.on && (v & 1)) {
            hpet.t0 = now;
            hpet.on = 1;
        }
        hpet.config = v;
        return;
    }
    if (off == 0x20) {
        hpet.status &= ~(u32)v;
        for (int i = 0; i < 3; i++)
            if (!(hpet.status >> i & 1))
                hpet_deassert(i);
        return;
    }
    if (off == 0xf0) {
        hpet.base = v;
        hpet.t0 = now;
        return;
    }
    if (off >= 0x100 && off < 0x160) {
        int k = (off - 0x100) >> 5;
        struct HpetTimer *t = &hpet_t[k];
        switch ((off - 0x100) & 31) {
        case 0:
            t->config = v & HPET_T_WR;
            if (!(t->config & HPET_T_EN))
                hpet_deassert(k);
            break;
        case 8:
            if (t->config & HPET_T_32BIT)
                v &= 0xffffffffu;
            t->cmp = v;
            if (t->config & HPET_T_VAL_SET) {
                t->config &= ~HPET_T_VAL_SET;
                t->period = v;
                u64 cnt = hpet_count(now);
                t->next = t->config & HPET_T_32BIT ? (u32)((u32)cnt + (u32)v) : cnt + v;
            } else
                t->next = v;
            t->armed = 1;
            break;
        case 16: t->fsb = v; break;
        }
    }
}
static int hpet_mmio(u64 off, void *b, int n, int wr) {
    if (off >= 0x400 || n > 8)
        return 1;
    u64 now = host_ns();
    hpet_update(now);
    u32 base = (u32)(off & ~7ull);
    int sh = (off & 7) * 8;
    u64 mask = n == 8 ? ~0ull : (1ull << (n * 8)) - 1;
    if (wr) {
        u64 x = 0, old = hpet_reg_rd(base, now);
        memcpy(&x, b, n);
        if (base != 0) // capabilities are read-only
            hpet_reg_wr(base, (old & ~(mask << sh)) | ((x & mask) << sh), now);
        if (base == 0x10 || base == 0xf0)
            hpet_publish();
        hpet_update(now);
        pc_kick();
    } else {
        u64 x = hpet_reg_rd(base, now) >> sh;
        memcpy(b, &x, n);
    }
    return 1;
}

/* The CMOS clock's periodic interrupt. */
static u8 cmos[128] = {[0xa] = 0x26, [0xb] = 2}, cmos_ix, rtc_c;
static u64 rtc_next, rtc_t0;
static u64 rtc_period(void) {
    int r = cmos[0xa] & 15;
    return r ? (1000000000ull << ((r < 3 ? r + 7 : r) - 1)) / 32768 : 0;
}
static void rtc_set(void) { // after a write to A or B
    u64 p = rtc_period();
    if (p && cmos[0xb] & 0x40) {
        if (!rtc_next)
            rtc_t0 = host_ns(), rtc_next = rtc_t0 + p;
    } else
        rtc_next = 0;
    pc_kick();
}
static void rtc_timer(u64 now) {
    if (!rtc_next || now < rtc_next)
        return;
    u64 p = rtc_period();
    rtc_next += p;
    if (rtc_next <= now)
        rtc_next = now + p;
    rtc_c |= 0xc0;
    pc_irq(8, 1);
}
static void pit_io(u32 port, int wr, u64 *v) {
    int k = port & 3;
    if (k == 3) {
        if (!wr)
            return;
        u8 x = *v;
        k = x >> 6;
        if (k == 3) { // read back
            if (x & 1)
                return;
            for (int j = 0; j < 3; j++)
                if (x >> (j + 1) & 1) {
                    if (!(x & 32))
                        pit_latch(j);
                    if (!(x & 16))
                        pit[j].stat = pit_stat(j, &pit[j]), pit[j].statl = 1;
                }
            return;
        }
        struct Pit *p = &pit[k];
        if (!(x >> 4 & 3)) {
            pit_latch(k);
            return;
        }
        u8 m = x >> 1 & 7;
        if (m > 5)
            m -= 4;
        p->rw = x >> 4 & 3;
        p->mode = m | 0x80;
        p->bcd = x & 1;
        p->wbyte = p->rbyte = p->latched = p->armed = 0;
        p->next = 0;
        p->count = 0;
        p->t0 = host_ns();
        p->gate = k == 2 ? (port61 & 1) : 1;
        return;
    }
    struct Pit *p = &pit[k];
    if (wr) {
        if (p->rw == 1)
            pit_load(k, *v & 255);
        else if (p->rw == 2)
            pit_load(k, (*v & 255) << 8);
        else if (!p->wbyte)
            p->lsb = *v, p->wbyte = 1;
        else
            p->wbyte = 0, pit_load(k, p->lsb | (*v & 255) << 8);
        return;
    }
    if (p->statl) {
        p->statl = 0;
        *v = p->stat;
        return;
    }
    u16 x = p->latched ? p->latch : pit_now(k, p);
    if (p->rw == 3) {
        *v = p->rbyte ? x >> 8 : x & 255;
        if (p->rbyte)
            p->latched = 0;
        p->rbyte ^= 1;
    } else {
        *v = p->rw == 2 ? x >> 8 : x & 255;
        p->latched = 0;
    }
}

/* ---- 16550s: COM1 at 3F8 (IRQ 4, to stdout) and COM2 at 2F8 (IRQ 3, the guest tools channel) ---- */
struct Ua {
    u8 ier, lcr, mcr, scr, dll, dlm, fcr, thri;
    u8 in[4096], tx[16], nt;
    u32 r, w, gen;
    int line, irq;
    u64 arrival, read_at, tx_due, due;
};
static u64 com2_irqs, com2_rx, com2_tx;
void pc_serial_stats(void) {
    fprintf(stderr, "COM2: %llu IRQs, %llu RX bytes, %llu TX bytes\n", com2_irqs, com2_rx, com2_tx);
}
static struct Ua uas[3] = {[0] = {.dll = 1, .irq = 4}, [1] = {.dll = 1, .irq = 3}, [2] = {.dll = 1, .irq = 5}};
static pthread_mutex_t ua_mu[3] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER}; // guards w/gen vs the feed threads
int pc_serial3_enabled;
static int serial3_fd = -1, serial3_connected, serial3_transmit, serial3_tty;
static int serial3_worker_started, serial3_busy;
static pthread_mutex_t serial3_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t serial3_cv = PTHREAD_COND_INITIALIZER, serial3_idle_cv = PTHREAD_COND_INITIALIZER;
static u64 serial3_due;
static u8 serial3_out[16384];
static u32 serial3_r, serial3_w;
// A line change is a barrier in the byte stream, not an immediate tty ioctl.
struct Serial3Line { u32 at, div; u8 lcr; };
static struct Serial3Line serial3_lines[32];
static unsigned serial3_lr, serial3_lw;
static u32 serial3_div = 1;
static u8 serial3_lcr = 3;
static int serial3_host_dirty;
static int serial3_discard_pending, serial3_loopback, serial3_modem_bits, serial3_modem_dirty, serial3_modem_warned;
static int serial3_line_applying; // the worker is between unlock and relock in serial3_apply_line
static u32 serial3_epoch; // bumped whenever the device resets or (dis)connects; host calls compare it after returning
static char serial3_reason[160];
#ifdef PC_TEST
static int serial3_test_auto, serial3_test_request;
static void (*serial3_test_hook)(int event);
static void serial3_test_sync(void);
void pc_serial3_test_hook(void (*fn)(int)) { serial3_test_hook = fn; }
#endif
static void serial3_clear_locked(void) {
    serial3_r = serial3_w = 0;
    serial3_lr = serial3_lw = 0;
    serial3_host_dirty = 0;
    serial3_discard_pending = 0;
    serial3_modem_dirty = 0;
    ST(serial3_due, 0);
}
// Bump the session epoch so results of host calls that were already under way
// are discarded by the worker. Call with serial3_mu held.
static void serial3_bump_locked(void) {
    serial3_epoch++;
    serial3_clear_locked();
    // A stale line change may already have reached the tty before the reset;
    // make sure the first setting of the new session is always applied.
    serial3_div = 0; serial3_lcr = 0;
}
// Called by the guest side (under pc_lock) or by the serial thread itself.
static void serial3_disconnect_locked(const char *reason) {
    if (LD(serial3_connected) && reason && !serial3_reason[0])
        snprintf(serial3_reason, sizeof serial3_reason, "%s", reason);
    ST(serial3_connected, 0);
    serial3_bump_locked();
    pthread_cond_signal(&serial3_cv);
}
// All tty syscalls run on this thread, outside the device lock, so a stuck
// driver cannot freeze the VM. It touches shared state only under serial3_mu,
// and releases that mutex around every tty call.
static void *serial3_worker(void *a);
// Ownership transfers only on success. Called before the CPU threads start (or after they stop).
int pc_serial3_set_fd(int fd, int transmit) {
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || (transmit && (flags & O_ACCMODE) != O_RDWR) ||
            fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
            return 0;
        (void)fcntl(fd, F_SETNOSIGPIPE, 1);
        if (isatty(fd)) {
            struct termios t;
            // Advisory flock also coordinates independent Essplode sessions.
            // TIOCEXCL prevents later opens; neither can evict an existing, unlocked client.
            if (flock(fd, LOCK_EX | LOCK_NB)) return 0;
            if (tcgetattr(fd, &t) || ioctl(fd, TIOCEXCL)) {
                flock(fd, LOCK_UN); return 0;
            }
            cfmakeraw(&t);
            t.c_cflag &= ~(CSIZE | CSTOPB | PARENB | PARODD | CRTSCTS | CDTR_IFLOW | CDSR_OFLOW | MDMBUF | HUPCL);
            t.c_cflag |= CS8 | CLOCAL | CREAD;
            t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
            if (cfsetspeed(&t, B115200) || tcsetattr(fd, TCSANOW, &t)) {
                int err = errno;
                ioctl(fd, TIOCNXCL); flock(fd, LOCK_UN); errno = err; return 0;
            }
        }
    }
    int tty = fd >= 0 && isatty(fd);
    pthread_mutex_lock(&serial3_mu);
    while (serial3_busy)
        pthread_cond_wait(&serial3_idle_cv, &serial3_mu);
    int old = serial3_fd;
    serial3_bump_locked();
    serial3_reason[0] = 0;
    serial3_fd = fd;
    ST(serial3_connected, fd >= 0);
    pc_serial3_enabled = fd >= 0;
    serial3_transmit = !!transmit;
    serial3_tty = tty;
    serial3_modem_warned = 0;
    serial3_modem_bits = 0;
    serial3_loopback = 0;
    serial3_div = 1; serial3_lcr = 3;
    if (fd >= 0 && !serial3_worker_started) {
        pthread_t t;
        if (!pthread_create(&t, 0, serial3_worker, 0)) {
            pthread_detach(t);
            serial3_worker_started = 1;
        }
    }
    pthread_cond_broadcast(&serial3_cv);
    pthread_mutex_unlock(&serial3_mu);
    if (old >= 0 && old != fd) close(old);
    return 1;
}
static void serial3_send(const u8 *b, int n) {
    if (!n) return;
    pthread_mutex_lock(&serial3_mu);
    if (!serial3_transmit || !LD(serial3_connected) || serial3_fd < 0) {
        pthread_mutex_unlock(&serial3_mu);
        return;
    }
    if ((u32)n > sizeof serial3_out - (serial3_w - serial3_r)) {
        serial3_disconnect_locked("output queue full; disconnected to avoid silent data corruption");
        pthread_mutex_unlock(&serial3_mu);
        return;
    }
    for (int k = 0; k < n; k++) serial3_out[serial3_w++ % sizeof serial3_out] = b[k];
    ST(serial3_due, host_ns());
    pthread_cond_signal(&serial3_cv);
    pthread_mutex_unlock(&serial3_mu);
}
static void serial3_line(struct Ua *u) {
    if ((u->lcr & 128) || (u->mcr & 16)) return;
    u32 div = u->dll | u->dlm << 8;
    u8 lcr = u->lcr & 63;
    if (!div) return;
    pthread_mutex_lock(&serial3_mu);
    if (!serial3_transmit || !serial3_tty || !LD(serial3_connected) || serial3_fd < 0) {
        pthread_mutex_unlock(&serial3_mu);
        return;
    }
    if ((lcr & 40) == 40 || ((lcr & 7) == 4)) {
        serial3_disconnect_locked("unsupported mark/space parity or 1.5 stop bits");
        pthread_mutex_unlock(&serial3_mu);
        return;
    }
    if (serial3_lr != serial3_lw) {
        struct Serial3Line *last = &serial3_lines[(serial3_lw - 1) % 32];
        int inFlight = serial3_line_applying && serial3_lw - serial3_lr == 1;
        if (last->div == div && last->lcr == lcr) {
            pthread_mutex_unlock(&serial3_mu);
            return;
        }
        if (!inFlight && last->at == serial3_w) {
            last->div = div; last->lcr = lcr;
            pthread_mutex_unlock(&serial3_mu);
            return;
        }
    } else if (serial3_div == div && serial3_lcr == lcr) {
        pthread_mutex_unlock(&serial3_mu);
        return;
    }
    if (serial3_lw - serial3_lr == 32) {
        serial3_disconnect_locked("too many pending line changes");
        pthread_mutex_unlock(&serial3_mu);
        return;
    }
    serial3_lines[serial3_lw++ % 32] = (struct Serial3Line){serial3_w, div, lcr};
    ST(serial3_due, host_ns());
    pthread_cond_signal(&serial3_cv);
    pthread_mutex_unlock(&serial3_mu);
}
// mcr changes: loopback isolates the receiver; DTR/RTS are forwarded when the tty driver allows it.
static void serial3_mode(struct Ua *u, int changed) {
    pthread_mutex_lock(&serial3_mu);
    if (changed & 16) {
        serial3_loopback = (u->mcr & 16) != 0;
        serial3_discard_pending = 1;
    }
    if (changed & 19) {
        serial3_modem_bits = u->mcr & 3;
        serial3_modem_dirty = 1;
    }
    if (LD(serial3_connected)) ST(serial3_due, host_ns());
    pthread_cond_signal(&serial3_cv);
    pthread_mutex_unlock(&serial3_mu);
#ifdef PC_TEST
    serial3_test_sync(); // preserve the old immediate discard/modem behaviour for the tests
#endif
}
static int serial3_apply_line(int fd, struct Serial3Line line, int dirty, const char **why) {
    // Never block the VM's device lock waiting for a slow or stalled tty.
    if (dirty) {
        int pending;
        if (ioctl(fd, TIOCOUTQ, &pending)) {
            *why = "cannot verify host output drained before line change"; return -1;
        }
        if (pending) return 0;
    }
    struct termios t;
    if (tcgetattr(fd, &t)) { *why = "cannot read line settings"; return -1; }
    t.c_cflag &= ~(CSIZE | CSTOPB | PARENB | PARODD);
    static const tcflag_t sizes[] = {CS5, CS6, CS7, CS8};
    t.c_cflag |= sizes[line.lcr & 3];
    if (line.lcr & 4) t.c_cflag |= CSTOPB;
    if (line.lcr & 8) { t.c_cflag |= PARENB; if (!(line.lcr & 16)) t.c_cflag |= PARODD; }
    if (cfsetspeed(&t, 115200 / line.div) || tcsetattr(fd, TCSANOW, &t)) {
        *why = "line configuration unsupported"; return -1;
    }
    return 1;
}
static int serial3_discard_host(int fd, int tty, const char **why) {
    if (tty) {
        if (tcflush(fd, TCIFLUSH)) { *why = "cannot flush loopback input"; return -1; }
        return 0;
    }
    // Synthetic pipes/socketpairs have no tty flush. Bound work per poll.
    u8 b[256];
    for (unsigned i = 0; i < 16; ++i) {
        ssize_t n = read(fd, b, sizeof b);
        if (n > 0) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n < 0 && errno == EINTR) continue;
        *why = "input disconnected"; return -1;
    }
    *why = "loopback input could not be discarded safely"; return -1;
}
static int serial3_modem_host(int fd, int bits_req) { // 0: applied; 1: driver does not support it
    int bits = 0;
    if (ioctl(fd, TIOCMGET, &bits)) return 1;
    bits &= ~(TIOCM_DTR | TIOCM_RTS);
    if (bits_req & 1) bits |= TIOCM_DTR;
    if (bits_req & 2) bits |= TIOCM_RTS;
    return ioctl(fd, TIOCMSET, &bits) != 0;
}
// One pass of host I/O. Called with serial3_mu held; returns with it held.
// Every host call runs without serial3_mu; serial3_epoch is captured before it
// and checked after, so a reset, close or new connection discards stale results.
static void serial3_step_locked(void) {
    int fd = serial3_fd;
    if (fd < 0 || !LD(serial3_connected)) return;
    u32 epoch = serial3_epoch;
    u64 now = host_ns();
    ST(serial3_due, now + 10000000);
    // Line changes wait behind earlier queued bytes and for host output to drain.
    while (serial3_lr != serial3_lw && serial3_lines[serial3_lr % 32].at == serial3_r) {
        struct Serial3Line line = serial3_lines[serial3_lr % 32];
        if (serial3_div == line.div && serial3_lcr == line.lcr) { serial3_lr++; continue; }
        int dirty = serial3_host_dirty;
        const char *why = 0;
        serial3_line_applying = 1;
        pthread_mutex_unlock(&serial3_mu);
#ifdef PC_TEST
        if (serial3_test_hook) serial3_test_hook(1);
#endif
        int r = serial3_apply_line(fd, line, dirty, &why);
        pthread_mutex_lock(&serial3_mu);
        serial3_line_applying = 0;
        if (serial3_epoch != epoch || !LD(serial3_connected)) return;
        if (r < 0) { serial3_disconnect_locked(why); return; }
        if (r == 0) return; // host output still pending; retry next poll
        serial3_lr++; serial3_div = line.div; serial3_lcr = line.lcr; serial3_host_dirty = 0;
    }
    if (serial3_epoch != epoch || !LD(serial3_connected)) return;
    if (serial3_transmit && serial3_r != serial3_w) {
        u32 count = serial3_w - serial3_r;
        if (serial3_lr != serial3_lw) {
            u32 before = serial3_lines[serial3_lr % 32].at - serial3_r;
            if (count > before) count = before;
        }
        if (count) {
            u8 buf[4096];
            u32 off = serial3_r % sizeof serial3_out;
            if (count > sizeof buf) count = sizeof buf;
            if (count > sizeof serial3_out - off) count = sizeof serial3_out - off;
            for (u32 k = 0; k < count; k++) buf[k] = serial3_out[(serial3_r + k) % sizeof serial3_out];
            int tty = serial3_tty;
            pthread_mutex_unlock(&serial3_mu);
#ifdef PC_TEST
            if (serial3_test_hook) serial3_test_hook(2);
#endif
            ssize_t n = write(fd, buf, count);
            int err = errno;
            pthread_mutex_lock(&serial3_mu);
            // Bytes that reached the host still have to drain even if a reset
            // cleared host_dirty while write() was in flight.
            if (n > 0 && tty) serial3_host_dirty = 1;
            if (serial3_epoch != epoch || !LD(serial3_connected)) return;
            if (n > 0) {
                serial3_r += (u32)n;
            } else if (n < 0 && err != EAGAIN && err != EWOULDBLOCK && err != EINTR) {
                serial3_disconnect_locked("output disconnected"); return;
            }
        }
    }
    if (serial3_discard_pending || serial3_loopback) {
        int tty = serial3_tty;
        const char *why = 0;
        serial3_discard_pending = 0;
        pthread_mutex_unlock(&serial3_mu);
        int r = serial3_discard_host(fd, tty, &why);
        pthread_mutex_lock(&serial3_mu);
        if (serial3_epoch != epoch || !LD(serial3_connected)) return;
        if (r < 0) { serial3_disconnect_locked(why); return; }
        if (serial3_loopback) return; // loopback isolates the receiver from host input
    }
    if (serial3_transmit && serial3_tty && !serial3_loopback && serial3_modem_dirty && !serial3_modem_warned) {
        int bits = serial3_modem_bits;
        serial3_modem_dirty = 0;
        pthread_mutex_unlock(&serial3_mu);
        int unsupported = serial3_modem_host(fd, bits);
        pthread_mutex_lock(&serial3_mu);
        if (serial3_epoch != epoch) return;
        if (unsupported && LD(serial3_connected)) {
            serial3_modem_warned = 1;
            fprintf(stderr, "serial COM3: host driver does not support modem control; DTR/RTS not forwarded\n");
        }
    }
    if (!serial3_loopback && LD(serial3_connected)) {
        struct Ua *u = &uas[2];
        u32 space, gen;
        pthread_mutex_lock(&ua_mu[2]);
        gen = u->gen;
        space = sizeof u->in - (u->w - LD(u->r));
        pthread_mutex_unlock(&ua_mu[2]);
        if (space) {
            u8 b[256];
            if (space > sizeof b) space = sizeof b;
            pthread_mutex_unlock(&serial3_mu);
#ifdef PC_TEST
            if (serial3_test_hook) serial3_test_hook(3);
#endif
            ssize_t n = read(fd, b, space);
            int err = errno;
            pthread_mutex_lock(&serial3_mu);
            if (serial3_epoch != epoch || !LD(serial3_connected)) return;
            if (n > 0) {
                // Bytes read during a loopback switch (on, or on and off again)
                // belong to the old stream: drop them where they are.
                if (!serial3_loopback && !serial3_discard_pending) {
                    pthread_mutex_lock(&ua_mu[2]);
                    if (u->gen == gen) {
                        u32 room = sizeof u->in - (u->w - LD(u->r)), put = (u32)n < room ? (u32)n : room;
                        for (u32 k = 0; k < put; k++) u->in[(u->w + k) % sizeof u->in] = b[k];
                        ST(u->arrival, now);
                        __atomic_store_n(&u->w, u->w + put, __ATOMIC_RELEASE);
                    }
                    pthread_mutex_unlock(&ua_mu[2]);
                    pc_kick();
                }
            } else if (n == 0 || (n < 0 && err != EAGAIN && err != EWOULDBLOCK && err != EINTR)) {
                serial3_disconnect_locked("input disconnected");
            }
        }
    }
}
static void *serial3_worker(void *a) {
    (void)a;
    pthread_mutex_lock(&serial3_mu);
    for (;;) {
        if (!LD(serial3_connected) && serial3_fd >= 0) {
            int fd = serial3_fd;
            serial3_fd = -1;
            char reason[sizeof serial3_reason];
            memcpy(reason, serial3_reason, sizeof reason);
            serial3_reason[0] = 0;
            serial3_busy = 1;
            pthread_mutex_unlock(&serial3_mu);
            close(fd);
            if (reason[0]) fprintf(stderr, "serial COM3: %s\n", reason);
            pthread_mutex_lock(&serial3_mu);
            serial3_busy = 0;
            pthread_cond_broadcast(&serial3_idle_cv);
            continue;
        }
        if (serial3_fd < 0 || !LD(serial3_connected)) {
            pthread_cond_wait(&serial3_cv, &serial3_mu);
            continue;
        }
#ifdef PC_TEST
        if (serial3_test_auto) {
            serial3_busy = 1;
            serial3_step_locked();
            serial3_busy = 0;
            pthread_cond_broadcast(&serial3_idle_cv);
            struct timespec ts = {0, 2000000};
            pthread_cond_timedwait_relative_np(&serial3_cv, &serial3_mu, &ts);
            continue;
        }
        if (!serial3_test_request) {
            pthread_cond_wait(&serial3_cv, &serial3_mu);
            continue;
        }
        serial3_test_request = 0;
        serial3_busy = 1;
        serial3_step_locked();
        serial3_busy = 0;
        pthread_cond_broadcast(&serial3_idle_cv);
        continue;
#endif
        u64 now = host_ns(), due = LD(serial3_due);
        if (now >= due) {
            serial3_busy = 1;
            serial3_step_locked();
            serial3_busy = 0;
            pthread_cond_broadcast(&serial3_idle_cv);
            continue;
        }
        u64 wait = due - now;
        struct timespec ts = {wait / 1000000000, wait % 1000000000};
        pthread_cond_timedwait_relative_np(&serial3_cv, &serial3_mu, &ts);
    }
    return 0;
}
#ifdef PC_TEST
// The host tests drive time themselves: run a serial pass at the same points
// where the old in-lock poll ran, but still on the worker thread.
static void serial3_test_sync(void) {
    pthread_mutex_lock(&serial3_mu);
    if (serial3_worker_started && !serial3_test_auto && LD(serial3_connected) && serial3_fd >= 0) {
        serial3_test_request = 1;
        pthread_cond_signal(&serial3_cv);
        while (serial3_test_request || serial3_busy)
            pthread_cond_wait(&serial3_idle_cv, &serial3_mu);
    }
    pthread_mutex_unlock(&serial3_mu);
}
void pc_serial3_test_auto(int on) {
    pthread_mutex_lock(&serial3_mu);
    serial3_test_auto = on != 0;
    pthread_cond_broadcast(&serial3_cv);
    pthread_mutex_unlock(&serial3_mu);
}
#endif
static int ua_rx(int i) { // a byte is there for the guest to read; COM2 holds it while the guest tools (DTR on) lower RTS
    struct Ua *u = &uas[i];
    return u->r != __atomic_load_n(&u->w, __ATOMIC_ACQUIRE) && (i != 1 || (u->mcr & 3) != 1 || u->mcr & 16);
}
static u64 ua_chars(struct Ua *u, int n) {
    u32 div = u->dll | u->dlm << 8;
    int bits = 5 + (u->lcr & 3), half = 2 * (1 + bits + !!(u->lcr & 8)) + (u->lcr & 4 ? (bits == 5 ? 3 : 4) : 2);
    return ((div ? div : 1) * 1000000000ull * half * n + 230399) / 230400;
}
static void ua_drain(int i) {
    struct Ua *u = &uas[i];
    if (!(u->mcr & 16)) {
        if (i == 1)
            guest_rx(u->tx, u->nt), com2_tx += u->nt;
        else if (!i)
            fwrite(u->tx, 1, u->nt, stdout), fflush(stdout);
        else serial3_send(u->tx, u->nt);
    }
    u->nt = u->tx_due = 0;
    u->thri = 1;
}
static int ua_pending(int i, u64 now) {
    static const int trigger[] = {1, 4, 8, 14};
    struct Ua *u = &uas[i];
    u64 due = u->tx_due;
    if (due && due <= now)
        ua_drain(i), due = 0;
    int id = 1;
    if (u->ier & 1 && ua_rx(i)) {
        u32 n = LD(u->w) - u->r; // first 16 are the FIFO, the rest wait upstream
        if (!(u->fcr & 1) || n >= trigger[u->fcr >> 6])
            id = 4;
        else {
            u64 last = LD(u->arrival);
            if (last < u->read_at)
                last = u->read_at;
            u64 t = last + ua_chars(u, 4);
            if (now >= t)
                id = 12;
            else if (!due || t < due)
                due = t;
        }
    }
    u64 old = LD(u->due);
    if (due != old) {
        ST(u->due, due);
        if (due && (!old || due < old))
            pc_kick();
    }
    return id == 1 && u->ier & 2 && u->thri ? 2 : id;
}
static void ua_update(int i, u64 now) {
    struct Ua *u = &uas[i];
    int on = ua_pending(i, now) != 1 && u->mcr & 8;
    if (on != u->line) {
        if (i == 1 && on)
            com2_irqs++;
        pc_irq(u->irq, u->line = on);
    }
}
static int ua_feed(int i, const u8 *s, int n) { // 0: a reset or purge cut it short
    struct Ua *u = &uas[i];
    u32 g = __atomic_load_n(&u->gen, __ATOMIC_SEQ_CST);
    for (int k = 0; k < n; k++) {
        pthread_mutex_lock(&ua_mu[i]);
        while (u->w - __atomic_load_n(&u->r, __ATOMIC_ACQUIRE) >= sizeof u->in) {
            if (__atomic_load_n(&u->gen, __ATOMIC_SEQ_CST) != g) { // reset/purge: abandon the rest
                pthread_mutex_unlock(&ua_mu[i]);
                return 0;
            }
            pthread_mutex_unlock(&ua_mu[i]);
            usleep(1000);
            pthread_mutex_lock(&ua_mu[i]);
        }
        if (__atomic_load_n(&u->gen, __ATOMIC_SEQ_CST) != g) {
            pthread_mutex_unlock(&ua_mu[i]);
            return 0;
        }
        u->in[u->w % sizeof u->in] = s[k];
        ST(u->arrival, host_ns());
        __atomic_store_n(&u->w, u->w + 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&ua_mu[i]);
    }
    pc_kick();
    return 1;
}
void pc_serial_in(const u8 *s, int n) { ua_feed(0, s, n); }
int pc_serial2_in(const u8 *s, int n) { return ua_feed(1, s, n); }
static void ua_clear(int i) { // clear the receive ring: stop any frame being fed into it, keep framing aligned
    struct Ua *u = &uas[i];
    if (i == 1)
        guest_purge_tx(); // first: once gen moves, the sender must already see the purge
    pthread_mutex_lock(&ua_mu[i]);
    __atomic_fetch_add(&u->gen, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&u->r, __atomic_load_n(&u->w, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    pthread_mutex_unlock(&ua_mu[i]);
}
static void serial2_cut(void) {
    pc_lock();
    ua_clear(1);
    ua_update(1, host_ns());
    pc_unlock();
}
static void ua_io(int i, int r, int wr, u64 *v) {
    struct Ua *u = &uas[i];
    int rx = ua_rx(i), dl = u->lcr >> 7;
    u8 x = *v;
    if (wr)
        switch (r) {
        case 0:
            if (dl)
                u->dll = x;
            else {
                if (u->fcr & 1) {
                    if (u->nt && host_ns() >= u->tx_due)
                        ua_drain(i);
                    u->thri = 0;
                    u->tx[u->nt++] = x;
                    u->tx_due = host_ns() + ua_chars(u, 1);
                    if (u->nt == 16)
                        ua_drain(i);
                    if (!(u->mcr & 16))
                        break;
                } else
                    u->thri = 1;
                if (u->mcr & 16) { // loopback
                    pthread_mutex_lock(&ua_mu[i]);
                    if (u->w - u->r < (u->fcr & 1 ? 16 : sizeof u->in)) {
                        u->in[u->w % sizeof u->in] = x;
                        ST(u->arrival, host_ns());
                        __atomic_store_n(&u->w, u->w + 1, __ATOMIC_RELEASE);
                    }
                    pthread_mutex_unlock(&ua_mu[i]);
                } else if (i == 1)
                    guest_rx(&x, 1), com2_tx++; // COM2: the guest tools channel; never blocks
                else if (i == 2) serial3_send(&x, 1);
                else if (!i) {
                    putchar(x);
                    if (x == '\n' || u->ier == 0)
                        fflush(stdout);
                }
            }
            break;
        case 1:
            if (dl)
                u->dlm = x;
            else {
                if (x & 2 && !(u->ier & 2) && !u->nt)
                    u->thri = 1;
                u->ier = x & 15;
            }
            break;
        case 2:
            if ((u->fcr ^ x) & 1)
                x |= 6;
            u->fcr = x & 0xc9;
            if (x & 4 && u->nt)
                u->nt = u->tx_due = 0, u->thri = 1;
            if (x & 2) {
                ua_clear(i);
                if (i == 1)
                    guest_parser_reset();
            }
            break;
        case 3:
            if (i == 2 && u->lcr != x && u->nt) ua_drain(i);
            u->lcr = x;
            if (i == 2) serial3_line(u);
            break;
        case 4:
            if ((x ^ u->mcr) & 16 && u->nt)
                ua_drain(i);
            int changed = u->mcr ^ (x & 31);
            u->mcr = x & 31;
            if (i == 2 && (changed & 16)) {
                serial3_mode(u, changed);
                if (!(u->mcr & 16)) serial3_line(u);
            } else if (i == 2 && (changed & 19))
                serial3_mode(u, changed);
            break;
        case 7: u->scr = x; break;
        }
    else {
        *v = 0;
        switch (r) {
        case 0:
            if (dl)
                *v = u->dll;
            else if (rx) {
                *v = u->in[u->r % sizeof u->in];
                if (i == 1)
                    com2_rx++;
                u->read_at = host_ns();
                __atomic_store_n(&u->r, u->r + 1, __ATOMIC_RELEASE);
            }
            break;
        case 1: *v = dl ? u->dlm : u->ier; break;
        case 2:
            *v = ua_pending(i, host_ns());
            if (*v == 2)
                u->thri = 0;
            *v |= u->fcr & 1 ? 0xc0 : 0;
            break;
        case 3: *v = u->lcr; break;
        case 4: *v = u->mcr; break;
        case 5:
            if (u->tx_due && u->tx_due <= host_ns())
                ua_drain(i);
            *v = (u->nt ? 0 : 0x60) | rx;
            break;
        case 6: *v = u->mcr & 16 ? (u->mcr & 12) << 4 | (u->mcr & 2) << 3 | (u->mcr & 1) << 5 : (i == 2 && !LD(serial3_connected) ? 0 : 0xb0); break;
        case 7: *v = u->scr; break;
        }
    }
    if (!i && !r && !wr)
        fflush(stdout);
    ua_update(i, host_ns());
}

/* ---- real-time clock, power management ---- */
static u16 pm1_sts, pm1_en, pm1_cnt = 1;
static void sci_update(void) { pc_irq(9, (pm1_sts & pm1_en & 0x301) != 0); } // the PM timer's carry, and the fixed power and sleep buttons
/* The PM timer has 24 bits and rolls over every 4.7 s. TMR_STS is set each time its top bit changes (ACPI 4.8.3.1.1),
 * and its interrupt is how a system that keeps time with this timer (Windows Vista) counts the rollovers. */
static u64 pm_next; // when the top bit changes next; 0 while the interrupt is off
static u32 pm_top = ~0u; // the top bit when last looked at; ~0: not yet
static u64 pm_ticks(CPU *c) { // 3579545 Hz from 24 MHz, exactly as vm.S does it
    u64 t = mach_absolute_time() + c->pm_offset;
    return t / 4800000 * 715909 + t % 4800000 * 715909 / 4800000;
}
static u32 pm_timer(CPU *c) { return pm_ticks(c) & 0xffffff; }
static void pm_update(void) {
    if (!cpus[0])
        return;
    u64 t = pm_ticks(cpus[0]);
    u32 top = t >> 23 & 1;
    if (pm_top < 2 && pm_top != top)
        pm1_sts |= 1;
    pm_top = top;
    ST(pm_next, pm1_en & 1 ? host_ns() + ((1 << 23) - (t & 0x7fffff)) * 1000000000 / 3579545 + 1000 : 0); // 1 us late: never just before it
    sci_update();
}
void pc_sleep_button(void) {
    pc_lock();
    pm1_sts |= 0x200;
    sci_update();
    pc_unlock();
}
void pc_power_button(void) {
    pc_lock();
    pm1_sts |= 0x100;
    sci_update();
    pc_unlock();
}
static u8 bcd(int v) { return v / 10 << 4 | v % 10; }
int pc_rtc_local;
static u8 rtc(int r) {
    time_t t = time(0);
    struct tm m;
    (pc_rtc_local ? localtime_r : gmtime_r)(&t, &m);
    switch (r) {
    case 0: return bcd(m.tm_sec);
    case 2: return bcd(m.tm_min);
    case 4: return bcd(m.tm_hour);
    case 6: return bcd(m.tm_wday + 1);
    case 7: return bcd(m.tm_mday);
    case 8: return bcd(m.tm_mon + 1);
    case 9: return bcd(m.tm_year % 100);
    case 0x32: return bcd(19 + m.tm_year / 100);
    case 0xa: {
        struct timeval v;
        gettimeofday(&v, 0);
        return (cmos[0xa] & 0x7f) | (v.tv_usec >= 999000 ? 0x80 : 0);
    }
    case 0xb: return cmos[0xb] | 2;
    case 0xc: {
        u8 v = rtc_c;
        rtc_c = 0;
        pc_irq(8, 0);
        return v;
    }
    case 0xd: return 0x80;
    }
    return cmos[r];
}
int pc_resets;
void (*pc_poll)(void);
void pc_cmos(int r, int v) { cmos[r] = v; }
void pc_msi(u64 addr, u32 data) {
    if (addr >> 20 == 0xfee)
        deliver(targets(addr >> 12 & 255, addr >> 2 & 1), data >> 8 & 7, data & 255, 0, 0);
}
void pc_reset(void) {
    fprintf(stderr, "pc: [reset]\n");
    pc_resets = 1;
    pc_stop(0);
}
void pc_show(void) {
    for (int k = 0; k < 24; k++)
        if (!(io.rt[k] >> 16 & 1))
            fprintf(stderr, "pc: pin %d: %llx line %d\n", k, (u64)io.rt[k], io.level >> k & 1);
    fprintf(stderr, "pc: pic masks %x %x\n", pic[0].imr, pic[1].imr);
}
void pc_stop(int code) {
    pc_code = code;
    ST(pc_stopping, 1);
    for (int k = 0; k < ncpu; k++)
        if (cpus[k])
            cpus[k]->halted = 2, wake(k);
}

int pc_io(CPU *c, u32 port, int n, int wr, u64 *v) {
    (void)c;
    if (log_ > 1)
        fprintf(stderr, "pc: io %s %x/%d %llx\n", wr ? "out" : "in", port, n, *v);
    switch (port) {
    case 0x20: case 0x21: pic_io(0, port & 1, wr, v); return 1;
    case 0xa0: case 0xa1: pic_io(1, port & 1, wr, v); return 1;
    case 0x4d0: case 0x4d1:
        if (wr) {
            pic[port & 1].elcr = *v;
            pic_update();
            pc_kick();
        } else
            *v = pic[port & 1].elcr;
        return 1;
    case 0x40 ... 0x43: pit_io(port, wr, v); return 1;
    case 0x61:
        if (wr) {
            if ((*v & 1) != (port61 & 1))
                pit_gate(2, *v & 1);
            port61 = *v & 3;
        } else
            *v = port61 | (n2p(host_ns() - p61_off) / 18 & 1) << 4 | pit_out(2, &pit[2]) << 5;
        return 1;
    case 0x64:
        if (wr && (*v & 255) == 0xfe)
            pc_reset();
        else if (!wr)
            *v = 0xff; // no keyboard controller
        return 1;
    case 0x70: if (wr) { cmos_ix = *v & 127; if (getenv("RTCLOG")) { static u32 h[128], n; h[cmos_ix]++; if (!(++n & 0x3ffff)) { fprintf(stderr, "pc: rtc A=%x B=%x:", cmos[0xa], cmos[0xb]); for (int k = 0; k < 128; k++) if (h[k]) fprintf(stderr, " %x:%u", k, h[k]), h[k] = 0; fprintf(stderr, "\n"); } } } return 1;
    case 0x71:
        if (wr)
            cmos[cmos_ix] = *v, cmos_ix == 0xa || cmos_ix == 0xb ? rtc_set() : (void)0;
        else
            *v = rtc(cmos_ix);
        return 1;
    case 0x80: return 1;
    case 0x3f8 ... 0x3ff: ua_io(0, port & 7, wr, v); return 1;
    case 0x2f8 ... 0x2ff: ua_io(1, port & 7, wr, v); return 1;
    case 0x3e8 ... 0x3ef: if (!pc_serial3_enabled) return 0; ua_io(2, port & 7, wr, v); return 1;
    case 0x600 ... 0x603: { // status (600-601, write 1 to clear) and enables (602-603): an access touches only its own bytes
        pm_update();
        u32 all = pm1_sts | (u32)pm1_en << 16, at = port - 0x600;
        if (wr) {
            for (u32 i = 0; i < (u32)n && at + i < 4; i++) {
                u8 b = *v >> (8 * i);
                if (at + i < 2)
                    pm1_sts &= ~((u32)b << (8 * (at + i)));
                else
                    pm1_en = (pm1_en & ~(0xffu << (8 * (at + i - 2)))) | (u16)b << (8 * (at + i - 2));
            }
            pm_update();
            pc_kick(); // core 0 keeps pm_next
        } else
            *v = (all >> (8 * at)) & (n >= 4 ? 0xffffffffull : (1ull << (8 * n)) - 1);
        return 1;
    }
    case 0x604:
        if (wr) {
            pm1_cnt = (*v & ~0x2000) | 1;
            if (*v >> 13 & 1) // SLP_TYP 2 is _S4_: Windows hibernated, its memory is on its disk
                pc_stop((*v >> 10 & 7) == 2 ? 4 : 0);
        } else
            *v = pm1_cnt;
        return 1;
    case 0x608: if (!wr) *v = pm_timer(c); return 1;
    case 0xcf9:
        if (wr && *v & 4)
            pc_reset();
        else if (!wr)
            *v = 0;
        return 1;
    }
    return 0;
}
// A miss must leave the operation untouched for recovery and interpretation.
// No pc_lock, jit_out or waiting for another core while the translated PC is live.
int pc_mmio_fast(CPU *c, u64 pa, u64 *v, int n, int wr) {
    if (pa >> 12 == 0xfee00) {
        u32 r = pa & 0xff0;
        if (wr)
            return (pa & 15) || ap_wr(c, r, n < 4 ? *v & ((1u << (8 * n)) - 1) : (u32)*v, 1);
        *v = ap_rd(c, r) >> (pa & 3) * 8;
        return 1;
    }
    if (pc_hpet && !wr && pa - 0xfed000f0ull < 8) {
        HpetOrigin origin = LD(hpet_origin);
        *v = hpet_value((u64)origin, origin >> 64, host_ns()) >> (pa & 7) * 8;
        return 1;
    }
    return 0;
}

int pc_mmio(CPU *c, u64 pa, void *b, int n, int wr) {
    (void)c;
    u32 v = 0;
    if (pa >> 12 == 0xfee00) {
        u32 r = pa & 0xff0;
        if (wr) {
            memcpy(&v, b, n < 4 ? n : 4);
            if (!(pa & 15))
                ap_wr(c, r, v, 0);
        } else {
            v = ap_rd(c, r) >> (pa & 3) * 8;
            memset(b, 0, n);
            memcpy(b, &v, n < 4 ? n : 4);
        }
        if (log_ > 1)
            fprintf(stderr, "pc: apic %s %x %x\n", wr ? "write" : "read", r, v);
        return 1;
    }
    if (pa >> 12 == 0xfec00) {
        int r = pa & 0xff;
        if (wr) {
            memcpy(&v, b, n < 4 ? n : 4);
            if (r == 0)
                io.sel = v & 255;
            else if (r == 0x40)
                io_eoi(v & 255);
            else if (r == 0x10 && io.sel == 0)
                io.id = v & 0x0f000000;
            else if (r == 0x10 && io.sel >= 0x10 && io.sel < 0x40) {
                int p = (io.sel - 0x10) >> 1;
                if (io.sel & 1)
                    io.rt[p] = (u32)io.rt[p] | (u64)(v & 0xff000000u) << 32;
                else {
                    io.rt[p] = (io.rt[p] & 0xffffffff00005000ull) | (v & 0x1afffu);
                    if (!(v >> 15 & 1))
                        io.rt[p] &= ~(1ull << 14);
                    else
                        io_fire(p);
                }
            }
        } else {
            if (r == 0)
                v = io.sel;
            else if (r == 0x10)
                v = io.sel == 0 ? io.id : io.sel == 1 ? 0x170020 : io.sel == 2 ? 0 : io.sel < 0x40 && io.sel >= 0x10 ? io.rt[(io.sel - 0x10) >> 1] >> (io.sel & 1) * 32 : 0;
            memset(b, 0, n);
            memcpy(b, &v, n < 4 ? n : 4);
        }
        return 1;
    }
    if (pc_hpet && pa >= 0xfed00000ull && pa < 0xfed00400ull)
        return hpet_mmio(pa - 0xfed00000ull, b, n, wr);
    return 0;
}

/* ---- the CPU's side ---- */
static int pic_open(CPU *c) { // the 8259s' output reaches the first core
    return !(c->apicbase >> 11 & 1) || (aps[0].lvt[3] & 0x10700) == 0x700;
}
/* The vector to deliver now, without acknowledging it; -1: none. */
static int pending(CPU *c) {
    int on = ap_on(c), v = on ? top(aps[c->id].irr) : -1;
    int del = v >= 0 && (u32)(v & 0xf0) > (ap_ppr(c) & 0xf0);
    c->tprwait = v >= 0 && !del ? v >> 4 : 0;
    if (del)
        return v;
    return !c->id && pic_open(c) && pic_pend(&pic[0]) >= 0 ? 256 : -1;
}
static int acknowledge(CPU *c, int v) {
    if (v == 256) {
        pc_lock();
        v = pic_ack();
        pc_unlock();
        return v;
    }
    __atomic_fetch_and(&aps[c->id].irr[v >> 5], ~(1u << (v & 31)), __ATOMIC_SEQ_CST);
    u32 bit = 1u << (v & 31);
    if (synic[c->id].auto_eoi[v >> 5] & bit)
        synic[c->id].auto_eoi[v >> 5] &= ~bit;
    else
        aps[c->id].isr[v >> 5] |= bit;
    return v;
}
u64 pc_dev_due;
static u64 timers(CPU *c) { // runs what is due; returns the next deadline
    u64 now = host_ns(), d = ~0ull;
    ap_timer(c, now);
    if (!c->id) {
        u64 p = LD(pit[0].next), r = LD(rtc_next), h = LD(hpet.due), m = LD(pm_next), v = LD(pc_dev_due);
        u64 a = LD(uas[0].due), b = LD(uas[1].due), z = LD(uas[2].due);
#ifdef PC_TEST
        u64 mon = LD(serial3_due);
#endif
        if (LD(devkick) || (pc_serial3_enabled && ((z && z <= now)
#ifdef PC_TEST
            || (LD(serial3_connected) && (!mon || mon <= now))
#endif
            )) || (a && a <= now) || (b && b <= now) || (p && p <= now) || (r && r <= now) || (h && h <= now) || (m && m <= now) || (v && v <= now)) {
            pc_lock();
            ST(devkick, 0);
            ua_update(0, now);
            ua_update(1, now);
            if (pc_serial3_enabled) {
#ifdef PC_TEST
                u64 sd = LD(serial3_due);
                if (LD(serial3_connected) && (sd == 0 || sd <= now)) serial3_test_sync();
                mon = LD(serial3_due);
#endif
                ua_update(2, now);
                z = LD(uas[2].due);
            }
            a = LD(uas[0].due), b = LD(uas[1].due);
            if (pc_poll)
                pc_poll();
            pit_timer(now);
            rtc_timer(now);
            if (m && m <= now)
                pm_update();
            if (pc_hpet)
                hpet_update(now);
            pc_unlock();
            p = LD(pit[0].next), r = LD(rtc_next), h = LD(hpet.due), m = LD(pm_next), v = LD(pc_dev_due);
        }
        if (p)
            d = p;
        if (a && a < d) d = a;
        if (b && b < d) d = b;
        if (pc_serial3_enabled && z && z < d) d = z;
#ifdef PC_TEST
        if (pc_serial3_enabled && mon && mon < d) d = mon;
#endif
        if (r && r < d)
            d = r;
        if (h && h < d)
            d = h;
        if (m && m < d)
            d = m;
        if (v && v < d)
            d = v;
    }
    if (aps[c->id].due && aps[c->id].due < d)
        d = aps[c->id].due;
    return pc_hyperv ? synthetic_timers(c, now, d) : d;
}
/* Only park outside jit_run/interp_step, after fault handling and lazy flag conversion.
 * A parked core must be out of the JIT before another core can flush code. */
static int freezing, parked;
static pthread_mutex_t freeze_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t thaw = PTHREAD_COND_INITIALIZER;
void pc_thaw(void) {
    pthread_mutex_lock(&freeze_mu);
    ST(freezing, 0);
    pthread_cond_broadcast(&thaw);
    while (parked)
        pthread_cond_wait(&thaw, &freeze_mu);
    pthread_mutex_unlock(&freeze_mu);
}
int pc_freeze(void) {
    ST(freezing, 1);
    for (int tries = 0; tries < 10000 && !LD(pc_stopping); tries++) {
        pthread_mutex_lock(&freeze_mu);
        int all = parked == ncpu;
        pthread_mutex_unlock(&freeze_mu);
        if (all)
            return 1;
        // Repeat in case a reset or interrupt check consumed the kick.
        for (int k = 0; k < ncpu; k++)
            wake(k);
        usleep(1000);
    }
    pc_thaw();
    return 0;
}
void pc_serial_pause(int pause) {
    for (int i = 0; i < 2; i++)
        if (pause) pthread_mutex_lock(&ua_mu[i]);
        else pthread_mutex_unlock(&ua_mu[i]);
}
void __attribute__((weak)) hv_throttle(CPU *c) { (void)c; }
void pc_run(CPU *c, int interp) {
    struct Ap *a = &aps[c->id];
    jit_in();
    while (c->halted != 2 && !LD(pc_stopping)) {
        ST(c->irq, 0);
        if (LD(freezing)) {
            jit_out();
            pthread_mutex_lock(&freeze_mu);
            parked++;
            while (LD(freezing))
                pthread_cond_wait(&thaw, &freeze_mu);
            parked--;
            pthread_cond_broadcast(&thaw);
            pthread_mutex_unlock(&freeze_mu);
            jit_in();
            continue;
        }
        jit_poll(c);
        if (LD(a->init)) {
            ap_power_on(c->id);
            cpu_reset_real(c);
            ST(a->init, 0);
        }
        if (a->parked)
            ST(a->nmi, 0); // wait-for-SIPI ignores NMI
        if (LD(a->nmi)) {
            ST(a->nmi, 0);
            c->halted = 0;
            cpu_exception(c, 2, -1);
            continue;
        }
        if (a->parked) {
            int s = __atomic_exchange_n(&a->sipi, 0, __ATOMIC_SEQ_CST);
            if (!s) {
                sleep_until(c, ~0ull);
                continue;
            }
            a->parked = 0;
            c->seg[1].sel = (s & 255) << 8, c->seg[1].base = (u64)(s & 255) << 12;
            c->rip = 0;
        }
        u64 d = timers(c);
        int v = pending(c);
        c->intwait = 0;
        if (v >= 0) {
            if (c->sfl & IF && !c->shadow) {
                c->halted = 0;
                if (log_)
                    fprintf(stderr, "pc: interrupt %x at rip %llx\n", v, c->rip);
                cpu_exception(c, acknowledge(c, v), -1);
                continue; // there may be more
            } else
                c->intwait = 1;
        }
        if (c->halted == 1) {
            if (!(c->sfl & IF) && ncpu == 1)
                return; // stopped for good
            sleep_until(c, d);
            continue;
        }
        hv_throttle(c);
        arm(c->id, d);
        if (c->shadow) { // one instruction after STI before the next look
            c->shadow = 0;
            interp_step(c);
            continue;
        }
        if (interp)
            while (!interp_step(c) && !c->irq)
                ;
        else
            jit_run(c);
    }
    jit_out();
}
void pc_power_on(void) {
    const char *hv = getenv("HYPERV");
    pc_hyperv = !hv || strcmp(hv, "0");
    const char *hp = getenv("HPET");
    pc_hpet = hp && strcmp(hp, "0");
    partition = (typeof(partition)){.boot = host_ns()};
    memset(&io, 0, sizeof io), memset(pic, 0, sizeof pic), memset(pit, 0, sizeof pit), hpet_reset();
    for (int k = 0; k < 3; k++)
        pit[k].gate = k != 2;
    for (int i = 0; i < 3; i++) { // bump gen under the lock first: a feeder from the old session then aborts
        pthread_mutex_lock(&ua_mu[i]);
        u32 g = uas[i].gen + 1; // keep counting across the memset, or a feeder that saw gen 0 would not notice
        memset(&uas[i], 0, sizeof uas[i]);
        __atomic_store_n(&uas[i].gen, g, __ATOMIC_SEQ_CST);
        uas[i].dll = 1, uas[i].irq = i == 2 ? 5 : i ? 3 : 4;
        pthread_mutex_unlock(&ua_mu[i]);
    }
    pthread_mutex_lock(&serial3_mu);
    serial3_bump_locked(); // a reset invalidates any host call the worker is in
    serial3_loopback = 0;
    serial3_modem_bits = serial3_modem_warned = 0;
    pthread_mutex_unlock(&serial3_mu);
    guest_reset();
    rtc_next = rtc_c = port61 = pm1_en = pm1_sts = pm_next = 0, pm1_cnt = 1;
    pm_top = ~0u;
    cmos[0xa] = 0x26, cmos[0xb] = 2;
    crashed = 0;
    pc_code = -1, pc_resets = pc_stopping = devkick = 0;
    for (int k = 0; k < ncpu; k++)
        if (cpus[k])
            ap_power_on(k), aps[k].init = aps[k].sipi = aps[k].nmi = 0;
    for (int i = 0; i < 24; i++)
        io.rt[i] = 1 << 16;
    pic[0].imr = pic[1].imr = 0xff;
    pic[0].low = pic[1].low = 7;
    pic[1].elcr = 0x0c; // 10 and 11: PCI
}
void pc_others_on(void) {
    for (int k = 1; k < ncpu; k++)
        ap_power_on(k);
}
void pc_init(CPU *c) {
    (void)c;
    log_ = getenv("PC_LOG") ? atoi(getenv("PC_LOG")) : 0;
    pc_power_on();
    guest_set_tx(pc_serial2_in);
    guest_set_cut(serial2_cut);
    guest_init();
    pthread_t t;
    pthread_create(&t, 0, timer_thread, 0);
    pthread_detach(t);
}

/* ---- suspend ----
 * Every guest-visible register, counter, FIFO and pending line in this file, under pc.* tags.
 * Timers run on host_ns() (or, for the Hyper-V reference and the PM timer, on their own bases):
 * their records carry the save instant and load shifts each deadline and epoch by the load
 * instant minus it, so the guest sees time stop at the save and carry on at the load, however
 * long the file sat on disk. The RTC is the exception: its clock follows the wall clock (its
 * time registers read time() directly); only its RAM and periodic state are rebased.
 * The PM timer continues through CPU.pm_offset (vm.S and pm_timer), rebased by suspend.c. */
struct PicOld { u8 irr, isr, imr, base, icw, init, rdisr, elcr, lines, aeoi, smm; };
struct PicSnap { struct PicOld pic[2]; }; // h7/h8 layout
struct PicExtra { u8 low, ar, poll; };
struct PicExtraSnap { struct PicExtra pic[2]; };
struct IoSnap { u32 sel, level; u64 rt[24]; }; // h7/h8 layout
struct IoIdSnap { u32 id; };
struct ApSnap { struct Ap ap[MAXCPU]; u64 now; };
struct PitSnap { struct Pit pit[3]; u8 port61; u64 now, tick61; };
struct RtcSnap { u8 cmos[128], ix, c; u64 now, t0, next; };
struct PmSnap { u16 sts, en, cnt; u32 timer; };
struct HpetSnap { struct HpetTimer t[3]; struct HpetState h; u64 now; };
struct UaSnap { u8 ier, lcr, mcr, scr, dll, dlm, fcr, thri; u8 in[4096]; u32 r, w; int line; };
struct TxSnap { u8 tx[16], nt; };
struct UartsSnap { struct UaSnap ua[2]; };
struct HvSnap { u64 boot, os, call, tsc, now; u32 seq; struct Synic synic[MAXCPU]; };
void pc_save(Snap *s) {
    u64 now = snap_clock;
    struct PicSnap pic_s;
    memset(&pic_s, 0, sizeof pic_s);
    for (int k = 0; k < 2; k++) {
        struct Pic *p = &pic[k];
        struct PicOld *v = &pic_s.pic[k];
        v->irr = p->irr, v->isr = p->isr, v->imr = p->imr, v->base = p->base, v->icw = p->icw, v->init = p->init;
        v->rdisr = p->rdisr, v->elcr = p->elcr, v->lines = p->lines, v->aeoi = p->aeoi, v->smm = p->smm;
    }
    SNAP_PUT(s, "pc.pic", pic_s);
    struct PicExtraSnap pic_x;
    memset(&pic_x, 0, sizeof pic_x);
    for (int k = 0; k < 2; k++)
        pic_x.pic[k].low = pic[k].low, pic_x.pic[k].ar = pic[k].ar, pic_x.pic[k].poll = pic[k].poll;
    SNAP_PUT(s, "pc.pic2", pic_x);
    struct IoSnap io_s;
    memset(&io_s, 0, sizeof io_s), io_s.sel = io.sel, io_s.level = io.level, memcpy(io_s.rt, io.rt, sizeof io.rt);
    SNAP_PUT(s, "pc.ioapic", io_s);
    struct IoIdSnap io_id;
    memset(&io_id, 0, sizeof io_id), io_id.id = io.id;
    SNAP_PUT(s, "pc.ioapic.id", io_id);
    struct ApSnap ap_s;
    memset(&ap_s, 0, sizeof ap_s), memcpy(ap_s.ap, aps, sizeof aps), ap_s.now = now;
    SNAP_PUT(s, "pc.apic", ap_s);
    struct PitSnap pit_s;
    memset(&pit_s, 0, sizeof pit_s), memcpy(pit_s.pit, pit, sizeof pit), pit_s.port61 = port61, pit_s.now = now, pit_s.tick61 = now - p61_off;
    SNAP_PUT(s, "pc.pit", pit_s);
    struct RtcSnap rtc_s;
    memset(&rtc_s, 0, sizeof rtc_s), memcpy(rtc_s.cmos, cmos, sizeof cmos), rtc_s.ix = cmos_ix, rtc_s.c = rtc_c, rtc_s.now = now, rtc_s.t0 = rtc_t0, rtc_s.next = rtc_next;
    SNAP_PUT(s, "pc.rtc", rtc_s);
    struct PmSnap pm_s;
    memset(&pm_s, 0, sizeof pm_s), pm_s.sts = pm1_sts, pm_s.en = pm1_en, pm_s.cnt = pm1_cnt, pm_s.timer = pm_timer(cpus[0]);
    SNAP_PUT(s, "pc.pm", pm_s);
    struct HpetSnap hpet_s;
    memset(&hpet_s, 0, sizeof hpet_s), memcpy(hpet_s.t, hpet_t, sizeof hpet_t), hpet_s.h = hpet, hpet_s.now = now;
    SNAP_PUT(s, "pc.hpet", hpet_s);
    struct UartsSnap ua_s; // suspend.c holds ua_mu (pc_serial_pause) around save and load
    memset(&ua_s, 0, sizeof ua_s);
    for (int i = 0; i < 2; i++) {
        struct Ua *u = &uas[i];
        struct UaSnap *v = &ua_s.ua[i];
        v->ier = u->ier, v->lcr = u->lcr, v->mcr = u->mcr, v->scr = u->scr, v->dll = u->dll, v->dlm = u->dlm, v->fcr = u->fcr, v->thri = u->thri;
        memcpy(v->in, u->in, sizeof v->in);
        v->r = LD(u->r), v->w = LD(u->w), v->line = u->line; // gen stays behind: load bumps it, so no stale feeder survives it
    }
    SNAP_PUT(s, "pc.uart", ua_s);
    struct TxSnap tx[2] = {0};
    for (int i = 0; i < 2; i++)
        memcpy(tx[i].tx, uas[i].tx, tx[i].nt = uas[i].nt);
    SNAP_PUT(s, "pc.tx", tx);
    struct HvSnap hv_s;
    memset(&hv_s, 0, sizeof hv_s);
    hv_s.boot = partition.boot, hv_s.os = partition.os, hv_s.call = partition.call, hv_s.tsc = partition.tsc, hv_s.seq = partition.seq, hv_s.now = now, memcpy(hv_s.synic, synic, sizeof synic);
    SNAP_PUT(s, "pc.hv", hv_s);
}
/* A suspend record is untrusted input: each value is clamped to what the matching register
 * write path can produce, so nothing loaded can index past an array, divide by a zero timer
 * period, name a page outside guest RAM, or leave a FIFO claiming more bytes than it holds. */
static int page_ok(CPU *c, u64 v) { // an enabled Hyper-V page register must name a guest RAM page, as on the MSR write path
    if (!c)
        c = cpus[0];
    return c && hv_page(c, v);
}
static void sanitize_partition(struct Partition *p) {
    if ((p->call & 1) && !page_ok(0, p->call))
        p->call &= ~1;
    if ((p->tsc & 1) && !page_ok(0, p->tsc))
        p->tsc &= ~1;
}
static void sanitize_synic(struct Synic *s, CPU *c) {
    if ((s->siefp & 1) && !page_ok(c, s->siefp))
        s->siefp &= ~1;
    if ((s->simp & 1) && !page_ok(c, s->simp))
        s->simp &= ~1; // timer_message dereferences this page directly in guest RAM
    for (int i = 0; i < 16; i++)
        if (!(s->sint[i] & SINT_MASK) && (s->sint[i] & 255) < 16)
            s->sint[i] |= SINT_MASK; // an unmasked SINT below vector 16 is refused on the MSR write path
    s->auto_eoi[0] &= 0xffff0000; // vectors below 16 are never delivered
    for (int i = 0; i < 4; i++) {
        struct Stimer *t = &s->timer[i];
        if (!(t->config & (ST_DIRECT | 0xf0000)))
            t->config &= ~ST_ENABLE; // SINT0 cannot be a timer target, as in stimer_write
        if (!t->count) // a count of 0 would divide by zero in the periodic rearm
            t->config &= ~ST_ENABLE, t->due = t->pending = 0;
    }
    s->eom = !!s->eom;
}
static void sanitize_ap(struct Ap *a) {
    a->id &= 255, a->tpr &= 255, a->ldr &= 0xff000000, a->svr &= 0x1ff, a->tdcr &= 11, a->icr &= ~(1u << 12);
    a->lvt[0] &= 0x700ff;
    for (int i = 1; i < 6; i++)
        a->lvt[i] &= 0x7ffff;
    if (!(a->svr & 256))
        for (int i = 0; i < 6; i++)
            a->lvt[i] |= 1 << 16; // a disabled APIC has every LVT masked, as the SVR and LVT writes leave it
    a->isr[0] &= 0xffff0000, a->tmr[0] &= 0xffff0000, a->irr[0] &= 0xffff0000; // ap_set never raises vectors below 16
    if (!a->tmict && (a->lvt[0] >> 17 & 3) == 1)
        a->due = 0; // a periodic timer with a zero initial count would divide by zero in ap_timer and the CCR read (a TSC-deadline timer's due is legitimate with tmict 0)
    a->init = !!a->init, a->nmi = !!a->nmi, a->parked = !!a->parked;
    a->sipi = a->sipi ? 0x100 | (a->sipi & 255) : 0;
}
/* A moment t of the clock that stood at `then` when the file was saved, on the clock that stands at now. The Mac's clock
 * starts again at 0 when the Mac does, so now may well be the smaller one. */
static u64 moved(u64 t, u64 then, u64 now) {
    if (t > then)
        return t - then > ~0ull - now ? ~0ull : now + (t - then);
    return then - t < now ? now - (then - t) : 1; // longer ago than the Mac has run
}
void pc_load(Snap *s) {
    u64 now = snap_clock;
    struct ApSnap ap_s;
    if (SNAP_GET(s, "pc.apic", ap_s)) {
        // ARCH already restored CR8. MOV CR8 bypasses the APIC MMIO latch,
        // so only the low nibble of the saved TPR is authoritative.
        memcpy(aps, ap_s.ap, sizeof aps);
        for (int k = 0; k < MAXCPU; k++) {
            sanitize_ap(&aps[k]);
            aps[k].start = moved(aps[k].start, ap_s.now, now);
            if (aps[k].due)
                aps[k].due = moved(aps[k].due, ap_s.now, now); // tscdl is a guest TSC value and stays: the TSC rebase is the CPU side's, this keeps the same remaining time
        }
    }
    struct IoSnap io_s;
    if (SNAP_GET(s, "pc.ioapic", io_s)) {
        io.sel = io_s.sel & 255, io.level = io_s.level & 0xffffff, memcpy(io.rt, io_s.rt, sizeof io.rt);
        struct IoIdSnap io_id;
        io.id = SNAP_GET(s, "pc.ioapic.id", io_id) ? io_id.id & 0x0f000000 : 0; // h7/h8 files have no ID register
        for (int p = 0; p < 24; p++) {
            io.rt[p] &= 0xff0000000001ffffull; // only the destination byte and redirection bits 16:0 are writable
            if (io.rt[p] >> 15 & 1 && io_active(p))
                io_fire(p); // level pins still asserted; edge pins are already in the APIC irr/isr above
        }
    }
    struct PicSnap pic_s;
    if (SNAP_GET(s, "pc.pic", pic_s)) {
        for (int k = 0; k < 2; k++) {
            struct Pic *p = &pic[k];
            struct PicOld *v = &pic_s.pic[k];
            p->irr = v->irr, p->isr = v->isr, p->imr = v->imr, p->base = v->base, p->icw = v->icw, p->init = v->init;
            p->rdisr = v->rdisr, p->elcr = v->elcr, p->lines = v->lines, p->aeoi = v->aeoi, p->smm = v->smm;
            p->low = 7, p->ar = 0, p->poll = 0; // defaults for h7/h8 files, which have no pc.pic2
            p->base &= 0xf8; // the ICW2 write masks the vector base, so base+7 stays a byte vector
            if (p->init > 3)
                p->init = 0;
            p->rdisr = !!p->rdisr, p->aeoi = !!p->aeoi, p->smm = !!p->smm;
        }
        struct PicExtraSnap pic_x;
        if (SNAP_GET(s, "pc.pic2", pic_x))
            for (int k = 0; k < 2; k++)
                pic[k].low = pic_x.pic[k].low & 7, pic[k].ar = !!pic_x.pic[k].ar, pic[k].poll = !!pic_x.pic[k].poll;
        pic_update();
    }
    struct PitSnap pit_s;
    if (SNAP_GET(s, "pc.pit", pit_s)) {
        memcpy(pit, pit_s.pit, sizeof pit);
        for (int k = 0; k < 3; k++) {
            struct Pit *p = &pit[k];
            p->mode &= 7;
            if (p->mode > 5)
                p->mode -= 4; // the command write's decode, for a field the write path only ever sets to 0..5
            p->rw &= 3, p->bcd &= 1, p->gate &= 1, p->rbyte &= 1; // rbyte toggles with ^= 1, so it must be 0 or 1
            p->latched = !!p->latched, p->wbyte = !!p->wbyte, p->statl = !!p->statl;
            p->reload &= 0xffff, p->count &= 0xffff; // the counters are 16 bits wide
            p->armed = !!p->armed;
            u64 ago = pit_s.now > p->t0 ? pit_s.now - p->t0 : 0;
            p->t0 = moved(p->t0, pit_s.now, now);
            if (ago >= now && pit_run(k, p)) { // longer than the Mac has run: only where it is in its period counts, or that it is over
                u64 n = n2p(ago), r = pit_r(p);
                if (p->mode == 2 || p->mode == 3)
                    p->t0 = moved(0, p2n(n % r), now);
                else
                    p->count = 0xffffffffu, p->t0 = now;
            }
            if (p->next)
                p->next = moved(p->next, pit_s.now, now);
        }
        port61 = pit_s.port61 & 3, p61_off = now - pit_s.tick61; // may wrap: only the difference counts
        for (int k = 0; k < 3; k++)
            pit[k].gate = k == 2 ? (port61 & 1) : 1;
    }
    struct RtcSnap rtc_s;
    if (SNAP_GET(s, "pc.rtc", rtc_s)) {
        memcpy(cmos, rtc_s.cmos, sizeof cmos), cmos_ix = rtc_s.ix & 127, rtc_c = rtc_s.c & 0xc0; // cmos_ix indexes cmos[128] on every port 71h access
        rtc_t0 = moved(rtc_s.t0, rtc_s.now, now);
        rtc_next = rtc_s.next ? moved(rtc_s.next, rtc_s.now, now) : 0; // no rtc_set(): the periodic phase is the saved remainder
        if (!rtc_period() || !(cmos[0xb] & 0x40))
            rtc_next = 0; // that remainder is only meaningful while the periodic interrupt is on
    }
    struct UartsSnap ua_s;
    struct TxSnap tx[2] = {0};
    SNAP_GET(s, "pc.tx", tx);
    if (SNAP_GET(s, "pc.uart", ua_s))
        for (int i = 0; i < 2; i++) {
            struct Ua *u = &uas[i];
            struct UaSnap *v = &ua_s.ua[i];
            __atomic_fetch_add(&u->gen, 1, __ATOMIC_SEQ_CST);
            u->ier = v->ier & 15, u->lcr = v->lcr, u->mcr = v->mcr & 31, u->scr = v->scr, u->dll = v->dll, u->dlm = v->dlm, u->fcr = v->fcr & 0xc9;
            memcpy(u->in, v->in, sizeof u->in);
            u32 r = v->r, w = v->w;
            if (w - r > sizeof u->in)
                r = w; // the FIFO cannot hold more than its ring; the counters are phases, indexing is modulo the ring
            __atomic_store_n(&u->w, w, __ATOMIC_RELEASE), __atomic_store_n(&u->r, r, __ATOMIC_RELEASE);
            u->nt = u->fcr & 1 && tx[i].nt < 16 ? tx[i].nt : 0;
            u->thri = !u->nt && v->thri;
            memcpy(u->tx, tx[i].tx, u->nt);
            // RAM transfer can outlast a character. Use one instant through IRQ setup until guest_load restores framing.
            u64 start = host_ns();
            u->arrival = u->read_at = start;
            u->tx_due = u->nt ? start + ua_chars(u, 1) : 0;
            u->line = !!v->line;
            ua_update(i, start); // re-raise the line if the restored registers assert it
        }
    struct HpetSnap hpet_s;
    if (SNAP_GET(s, "pc.hpet", hpet_s)) {
        memcpy(hpet_t, hpet_s.t, sizeof hpet_t);
        hpet = hpet_s.h;
        hpet.config &= 3, hpet.status &= 7, hpet.on = !!hpet.on;
        u64 c = hpet.base, delta = hpet_s.now > hpet_s.h.t0 ? hpet_s.now - hpet_s.h.t0 : 0;
        if (hpet.on && hpet_s.h.on) {
            u64 ticks = delta / HPET_TICK_NS;
            c = ticks > ~0ull - c ? ~0ull : c + ticks; // hostile elapsed/base must not wrap
        }
        hpet.base = c, hpet.t0 = now, hpet.due = 0;
        hpet_publish();
        for (int i = 0; i < 3; i++) {
            struct HpetTimer *t = &hpet_t[i];
            t->config &= HPET_T_WR;
            t->armed = !!t->armed;
            int was = t->line;
            t->line = 0, t->lroute &= 31;
            if (was && t->lroute < 24 && (hpet.status >> i & 1) && (t->config & HPET_T_EN))
                t->line = 1, pc_irq(t->lroute, 1);
        }
        hpet_update(now);
    }
    struct PmSnap pm_s;
    if (SNAP_GET(s, "pc.pm", pm_s)) {
        pm1_sts = pm_s.sts & 0x301, pm1_en = pm_s.en, pm1_cnt = (pm_s.cnt & ~0x2000) | 1;
        // the PM timer itself continues through CPU.pm_offset, rebased by suspend.c after this: core 0 looks at it first thing
        pm_top = pm_s.timer >> 23 & 1, pm_next = pm1_en & 1;
        sci_update();
    }
    struct HvSnap hv_s;
    if (SNAP_GET(s, "pc.hv", hv_s)) {
        partition.boot = hv_s.boot + (now - hv_s.now), partition.os = hv_s.os, partition.call = hv_s.call, partition.tsc = hv_s.tsc, partition.seq = hv_s.seq; // the reference clock runs on from the saved reading; boot may lie before the Mac's own start and wrap
        sanitize_partition(&partition);
        memcpy(synic, hv_s.synic, sizeof synic);
        for (int k = 0; k < MAXCPU; k++)
            sanitize_synic(&synic[k], cpus[k]);
    }
    ST(devkick, 1);
    for (int k = 0; k < ncpu; k++)
        if (cpus[k])
            wake(k);
    pc_kick();
}
