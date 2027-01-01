// SPDX-License-Identifier: GPL-3.0-only
#include "guest.h"
#include "dav.h"
#include "drop.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Outgoing text is queued whole and fed to COM2 by a thread of its own, in chunks: the
 * 16550's receive ring is small, feeding it waits for the guest to drain it, and that
 * wait must not land on the thread that copies a clipboard or on a virtual CPU. */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER, idle = PTHREAD_COND_INITIALIZER;
static int (*txfn)(const u8 *b, int n);
static void (*filescb)(int, const char *);
static int files_enabled;
static void (*clipcb)(const char *utf8);
static void (*clipimgcb)(const u8 *bmp, int n);
static void (*cursorcb)(int w, int h, int hotx, int hoty, const u8 *bgra);
static u8 *out;
static u32 outlen, outs, outcap, gen, purgegen;
static int started, sending;
static pthread_mutex_t rxmu = PTHREAD_MUTEX_INITIALIZER; // parser state; lock order: rxmu, then mu
/* Incoming bytes, parsed a byte at a time: pc.c hands them over one THR write at a time. */
enum { HDR, PAY, SKIP };
static u8 hdr[5], hgot, type, state, discard_header;
static u8 *pay;
static u32 paycap, paylen, pgot, skip;
static int cursor_hot;
static int imgshare;
static unsigned clip_gen; // see guest_clip_gen
static int pos_pending, pos_x, pos_y, pos_ok, pos_retries; // under mu (pos_ok is also read without it, atomically, by guest_native)
static int time_pending, time_restore, time_hello; // under mu
// Pause between complete COM2 frames, while the CPUs can still drain the UART.
// A blocked receiver must fail suspend rather than strand the VM halfway through a frame.
static int pause_tx, inframe;
static u32 frame_left; // bytes of the frame in flight still to send (sender, under mu)
static char frame_batch[8]; // the staged batch a frame in flight carries, else empty
static int batch_of(int type, const u8 *p, u32 n, char id[8]) { // a batch ID (7 characters) in a frame's payload, else 0
    if (type == GUEST_TYPE_DROP) { // "x y\n" first
        const u8 *nl = memchr(p, '\n', n);
        if (!nl)
            return 0;
        n -= nl + 1 - p, p = nl + 1;
    } else if (type != GUEST_TYPE_CLIPFILES && type != GUEST_TYPE_IMGSHARE)
        return 0;
    if (n < 7 || memchr(p, 0, 7))
        return 0;
    memcpy(id, p, 7), id[7] = 0;
    return 1;
}
static void release_batch(const char *id); // a frame carrying a staged batch never reached Windows: no DONE will come
static void release_queued(void) { // under mu: every whole frame still queued, and the rest of the one in flight
    u32 at = outs + (inframe ? frame_left : 0);
    if (inframe && frame_batch[0])
        release_batch(frame_batch);
    while (at + 5 <= outlen) {
        u32 len = out[at] | out[at + 1] << 8 | out[at + 2] << 16 | (u32)out[at + 3] << 24;
        char id[8];
        if (at + 5 + len <= outlen && batch_of(out[at + 4], out + at + 5, len, id))
            release_batch(id);
        at += 5 + len;
    }
    frame_batch[0] = 0;
}
static void guest_send(int type, const char *utf8);
static void (*txcut)(void);
void guest_set_cut(void (*cut)(void)) { txcut = cut; }
int guest_pause_tx(int pause) {
    pthread_mutex_lock(&mu);
    pause_tx = pause;
    if (pause) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 5;
        int cut = 0;
        while (sending || inframe)
            if (pthread_cond_timedwait(&idle, &mu, &until)) {
                if (!cut && txcut && !guest_tools_connected()) { // the tools died in the middle of a frame: nobody will read the rest
                    cut = 1, until.tv_sec += 2;
                    pthread_mutex_unlock(&mu);
                    txcut();
                    pthread_mutex_lock(&mu);
                    continue;
                }
                pause_tx = 0;
                break;
            }
    }
    int ok = pause_tx == pause;
    pthread_cond_broadcast(&cv);
    int refiles = !pause && filescb, on = files_enabled; // an enable frame dropped while paused would never come again
    pthread_mutex_unlock(&mu);
    if (refiles) guest_send(GUEST_TYPE_FILES, on && !drop_off() ? "1" : "0"); // "0" too: resumed with copying off
    return ok;
}
static u64 utc_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000;
}
static void *time_thread(void *a) {
    (void)a;
    for (;;) {
        struct timespec d = {600, 0}, left;
        while (nanosleep(&d, &left) && errno == EINTR)
            d = left;
        pthread_mutex_lock(&mu);
        if (time_hello) { // do not queue frames for tools that are not running
            time_pending = 1;
            pthread_cond_signal(&cv);
        }
        pthread_mutex_unlock(&mu);
    }
    return 0;
}
static u32 native = 1280 | 800 << 16;
static int native_set, native_pending; // the window asked for a size since startup; pending for the next tools hello
static u64 software_until, resize_until, hello_until;
static pthread_mutex_t pos_mu = PTHREAD_MUTEX_INITIALIZER; // pos_hold, and each change of pos_ok that goes with it
static u64 pos_hold; // placement failed: hellos do not bring it back before then
void guest_native(int w, int h) {
    __atomic_store_n(&native, (u32)w | (u32)h << 16, __ATOMIC_RELEASE);
    __atomic_store_n(&native_set, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&pos_ok, __ATOMIC_ACQUIRE) || guest_tools_connected()) { // the guest tools set this mode if Windows (10) keeps its old one after the replug
        __atomic_store_n(&native_pending, 0, __ATOMIC_RELEASE);
        char size[32];
        snprintf(size, sizeof size, "%d %d", w, h);
        guest_send(GUEST_TYPE_SIZE, size);
    } else
        __atomic_store_n(&native_pending, 1, __ATOMIC_RELEASE);
}
#ifdef GUEST_TEST
u64 guest_test_time_offset_ms;
#endif
static u64 now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    u64 ms = (u64)ts.tv_sec * 1000 + (u64)ts.tv_nsec / 1000000;
#ifdef GUEST_TEST
    ms += __atomic_load_n(&guest_test_time_offset_ms, __ATOMIC_ACQUIRE);
#endif
    return ms;
}
static u64 seconds(void) { return now_ms() / 1000; }
int guest_follows(void) {
    u64 until = __atomic_load_n(&resize_until, __ATOMIC_ACQUIRE);
    return until && now_ms() < until;
}
int guest_software_cursor(void) {
    u64 until = __atomic_load_n(&software_until, __ATOMIC_ACQUIRE);
    return until && now_ms() < until && guest_pos_ok();
}
static void *sender(void *a) {
    (void)a;
    u8 chunk[4096];
    u32 frame_len = 0, frame_type = 0, frame_pg = 0;
    u64 frame_t0 = 0;
    for (;;) {
        pthread_mutex_lock(&mu);
        while ((pause_tx && !inframe) || (outs >= outlen && !pos_pending && !time_pending))
            pthread_cond_wait(&cv, &mu);
        if (!inframe && pos_pending && !time_pending) { // the pointer goes first, between frames
            u8 f[32];
            int n = snprintf((char *)f + 5, sizeof f - 5, "%d %d", pos_x, pos_y);
            f[0] = n, f[1] = f[2] = f[3] = 0, f[4] = GUEST_TYPE_POS;
            pos_pending = 0;
            u32 g = gen, pg = purgegen;
            int (*tx)(const u8 *b, int n) = txfn;
            sending = 1;
            pthread_mutex_unlock(&mu);
            int sent = !tx || tx(f, n + 5);
            pthread_mutex_lock(&mu);
            if (sent)
                pos_retries = 0;
            else if (!pos_pending && gen == g && purgegen != pg && pos_retries < 2)
                pos_retries++, pos_pending = 1; // COM2 was purged mid-frame: bounded retry of the latest position
            sending = 0;
            pthread_cond_broadcast(&idle);
            pthread_mutex_unlock(&mu);
            continue;
        }
        if (!inframe && time_pending) {
            u8 f[13];
            u64 ms = utc_ms();
            f[0] = 8, f[1] = f[2] = f[3] = 0, f[4] = GUEST_TYPE_TIME;
            for (int i = 0; i < 8; i++)
                f[5 + i] = (u8)(ms >> (8 * i));
            time_pending = 0;
            int (*tx)(const u8 *b, int n) = txfn;
            sending = 1;
            pthread_mutex_unlock(&mu);
            int sent = tx && tx(f, 13);
            pthread_mutex_lock(&mu);
            if (!sent && time_hello) time_restore = 1;
            sending = 0;
            if (pause_tx) pthread_cond_broadcast(&idle);
            pthread_mutex_unlock(&mu);
            continue;
        }
        if (outs >= outlen) {
            pthread_mutex_unlock(&mu);
            continue;
        }
        if (!inframe) { // frames are appended whole, so the header is here
            u32 len = out[outs] | out[outs + 1] << 8 | out[outs + 2] << 16 | (u32)out[outs + 3] << 24;
            frame_left = len + 5, inframe = 1, frame_pg = purgegen;
            frame_len = len, frame_type = out[outs + 4], frame_t0 = seconds();
            if (!batch_of(frame_type, out + outs + 5, len, frame_batch))
                frame_batch[0] = 0;
        }
        u32 left = outlen - outs, n = frame_left < left ? frame_left : left, at = outs, g = gen;
        int cut = 0;
        if (n > sizeof chunk)
            n = sizeof chunk;
        if (purgegen != frame_pg)
            n = 0; // purged between two chunks: the rest, without its header, must not follow
        else {
            memcpy(chunk, out + outs, n);
            sending = 1;
            int (*tx)(const u8 *b, int n) = txfn;
            pthread_mutex_unlock(&mu);
            cut = tx && !tx(chunk, n);
            pthread_mutex_lock(&mu);
            sending = 0;
        }
        if (gen == g && outs == at && at >= 65536) { // compact the sent prefix here too: guest_send cannot while we send
            memmove(out, out + at, outlen - at);
            outlen -= at, outs = at = 0;
        }
        if (gen != g) { // reset replaced the queue: adopt whatever is there now
            inframe = 0, frame_left = 0;
            pthread_cond_broadcast(&idle);
        } else if (purgegen != frame_pg || cut) { // purge (or the feed was cut short by one): drop the rest of this frame, keep the next one aligned
            fprintf(stderr, "guest tools: frame type %u of %u bytes cut after %u bytes (%s)\n", frame_type, frame_len, frame_len + 5 - (frame_left - n),
                    cut ? "its receiver was emptied" : "purged");
            if (frame_batch[0])
                release_batch(frame_batch), frame_batch[0] = 0;
            outs = at + n;
            if (outs < outlen) {
                u32 rem = frame_left - n, avail = outlen - outs;
                outs += rem < avail ? rem : avail;
            }
            inframe = 0, frame_left = 0;
            if (outs >= outlen) {
                outlen = outs = 0;
                pthread_cond_broadcast(&idle);
            }
        } else {
            outs = at + n, frame_left -= n;
            if (!frame_left) {
                inframe = 0, frame_batch[0] = 0;
                if (frame_len >= 65536)
                    fprintf(stderr, "guest tools: frame type %u of %u bytes sent in %llu s\n", frame_type, frame_len, (unsigned long long)(seconds() - frame_t0));
            }
            if (outs >= outlen) {
                outlen = outs = 0, inframe = 0, frame_left = 0;
                pthread_cond_broadcast(&idle);
            }
        }
        if (pause_tx) pthread_cond_broadcast(&idle);
        pthread_mutex_unlock(&mu);
    }
    return 0;
}
void guest_init(void) {
    pthread_mutex_lock(&mu);
    if (!started) {
        started = 1;
        pthread_t t;
        if (pthread_create(&t, 0, sender, 0))
            started = 0;
        else {
            pthread_detach(t);
            if (!pthread_create(&t, 0, time_thread, 0))
                pthread_detach(t);
        }
    }
    pthread_mutex_unlock(&mu);
}
static void parser_clear(void) {
    memset(hdr, 0, sizeof hdr);
    discard_header = hgot = type = state = paylen = pgot = skip = 0;
}
void guest_pos(int x, int y) {
    pthread_mutex_lock(&mu);
    pos_x = x, pos_y = y, pos_pending = 1, pos_retries = 0;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
}
int guest_tools_connected(void) {
    return now_ms() < __atomic_load_n(&hello_until, __ATOMIC_ACQUIRE);
}
int guest_pos_ok(void) {
    u64 until = __atomic_load_n(&software_until, __ATOMIC_ACQUIRE);
    return (!until || now_ms() < until) && __atomic_load_n(&pos_ok, __ATOMIC_ACQUIRE);
}
int guest_pos_busy(void) {
    pthread_mutex_lock(&mu);
    int busy = (inframe || pause_tx) ? 2 : (pos_pending || sending ? 1 : 0);
    pthread_mutex_unlock(&mu);
    return busy;
}
void guest_pos_off(int misses) {
    pthread_mutex_lock(&pos_mu);
    int was = __atomic_exchange_n(&pos_ok, 0, __ATOMIC_ACQ_REL);
    // Tools older than type 8's "0" offer placement on Windows' permission question too, where it does nothing.
    // Taking each offer would lose a second of the pointer's movement every time.
    if (was && misses) pos_hold = now_ms() + 5000;
    pthread_mutex_unlock(&pos_mu);
    if (was && misses) fprintf(stderr, "guest tools: exact pointer off (%d misses)\n", misses);
}
int guest_cursor_hot(int *x, int *y) {
    int hot = __atomic_load_n(&cursor_hot, __ATOMIC_RELAXED);
    if (!hot)
        return 0;
    *x = hot & 255, *y = (hot >> 8) & 255;
    return 1;
}
int guest_imgshare_ok(void) { return __atomic_load_n(&imgshare, __ATOMIC_RELAXED); }
unsigned guest_clip_gen(void) { return __atomic_load_n(&clip_gen, __ATOMIC_ACQUIRE); }
void guest_time_send(void) {
    pthread_mutex_lock(&mu);
    time_pending = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
}
void guest_time_restore(void) {
    pthread_mutex_lock(&mu);
    time_restore = 1;
    pthread_mutex_unlock(&mu);
}
static void cursor_clear(void);
void guest_reset(void) {
    pthread_mutex_lock(&rxmu);
    pthread_mutex_lock(&mu);
    __atomic_store_n(&imgshare, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&clip_gen, 1, __ATOMIC_RELEASE);
    release_queued();
    inframe = 0, frame_left = 0; // the sender adopts the empty queue at its next look (gen moved), even between chunks
    outlen = outs = 0, gen++, pos_pending = 0, pos_retries = 0, time_pending = time_restore = time_hello = 0;
    __atomic_store_n(&native_pending, __atomic_load_n(&native_set, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&resize_until, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&hello_until, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&software_until, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&pos_mu);
    pos_hold = 0;
    __atomic_store_n(&pos_ok, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&pos_mu);
    pthread_cond_broadcast(&cv);
    pthread_cond_broadcast(&idle);
    pthread_mutex_unlock(&mu);
    parser_clear();
    pthread_mutex_unlock(&rxmu);
    cursor_clear();
}
void guest_parser_reset(void) {
    pthread_mutex_lock(&rxmu);
    parser_clear();
    pthread_mutex_unlock(&rxmu);
    cursor_clear();
}
// A restored COM2 writer resumes in the middle of the same byte stream.
// Drop the interrupted frame without treating its tail as the next header.
typedef struct { u32 remaining; u8 got, prefix[4]; } GuestRx;
void guest_save(Snap *s) {
    pthread_mutex_lock(&rxmu);
    GuestRx r = {0};
    if (state == HDR) { r.got = hgot; memcpy(r.prefix, hdr, hgot); }
    else r.remaining = state == PAY ? paylen - pgot : skip;
    pthread_mutex_unlock(&rxmu);
    if (r.got || r.remaining) SNAP_PUT(s, "guest.rx", r);
}
void guest_load(Snap *s) {
    guest_reset();
    GuestRx r;
    if (!SNAP_GET(s, "guest.rx", r)) return;
    if (r.got > sizeof r.prefix || (r.got && r.remaining)) { snap_fail(s); return; }
    pthread_mutex_lock(&rxmu);
    if (r.got) {
        memcpy(hdr, r.prefix, r.got);
        hgot = r.got, discard_header = 1;
    } else if (r.remaining) {
        state = SKIP, skip = r.remaining;
    }
    pthread_mutex_unlock(&rxmu);
}
void guest_purge_tx(void) { // the guest purged COM2 input: abandon the frame in flight
    pthread_mutex_lock(&mu);
    purgegen++;
    if (time_hello) // a time frame Windows had already taken may be among what it purged
        time_restore = 1;
    pthread_mutex_unlock(&mu);
}
void guest_set_tx(int (*tx)(const u8 *b, int n)) {
    pthread_mutex_lock(&mu);
    txfn = tx;
    pthread_mutex_unlock(&mu);
}
void guest_set_clip_cb(void (*cb)(const char *utf8)) {
    pthread_mutex_lock(&mu);
    clipcb = cb;
    pthread_mutex_unlock(&mu);
}
void guest_set_clipimg_cb(void (*cb)(const u8 *bmp, int n)) {
    pthread_mutex_lock(&mu);
    clipimgcb = cb;
    pthread_mutex_unlock(&mu);
}
void guest_set_cursor_cb(void (*cb)(int w, int h, int hotx, int hoty, const u8 *bgra)) {
    pthread_mutex_lock(&mu);
    cursorcb = cb;
    pthread_mutex_unlock(&mu);
}
static void cursor_clear(void) {
    __atomic_store_n(&cursor_hot, 0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&mu);
    void (*cb)(int, int, int, int, const u8 *) = cursorcb;
    pthread_mutex_unlock(&mu);
    if (cb)
        cb(-1, 0, 0, 0, 0);
}
static void lost_frame(int type, const u8 *b, u32 n) { // a frame that will never be sent: release its staged batch
    char id[8];
    if (b && batch_of(type, b, n, id))
        release_batch(id);
}
static void guest_send_lim(int type, const u8 *b, u32 n, u32 lim) {
    if (!b || n > lim) {
        lost_frame(type, b, n);
        return;
    }
    pthread_mutex_lock(&mu);
    // Size polls run on a vCPU under rxmu. Never wait for resume here.
    if (pause_tx && (type == GUEST_TYPE_SIZE || type == GUEST_TYPE_FILES || type == GUEST_TYPE_DRAG)) {
        pthread_mutex_unlock(&mu);
        return; // the agent polls again every second
    }
    while (pause_tx) pthread_cond_wait(&cv, &mu);
    // the guest is not reading: drop, rather than grow without bound. A small frame still goes on top of a queued image,
    // but small frames have their own bound too.
    if (n > GUEST_CLIP_MAX ? outlen - outs > 2 * lim : outlen - outs > 2 * (u64)GUEST_CLIPIMG_MAX + 2 * GUEST_CLIP_MAX) {
        u32 queued = outlen - outs;
        lost_frame(type, b, n);
        pthread_mutex_unlock(&mu);
        fprintf(stderr, "guest tools: frame type %d of %u bytes dropped: %u bytes still unread by Windows\n", type, n, queued);
        return;
    }
    if (outs && !sending) { // reuse the drained prefix instead of growing to u32 wrap
        memmove(out, out + outs, outlen - outs);
        outlen -= outs, outs = 0;
    }
    size_t need = (size_t)outlen + 5 + n;
    if (need > outcap) {
        if (need > (128u << 20)) {
            lost_frame(type, b, n);
            pthread_mutex_unlock(&mu);
            return;
        }
        size_t nc = need * 2;
        if (nc > (128u << 20))
            nc = 128u << 20;
        u8 *p = realloc(out, nc);
        if (!p) {
            lost_frame(type, b, n);
            pthread_mutex_unlock(&mu);
            return;
        }
        out = p, outcap = (u32)nc;
    }
    u8 *p = out + outlen;
    p[0] = n, p[1] = n >> 8, p[2] = n >> 16, p[3] = n >> 24, p[4] = type;
    memcpy(p + 5, b, n);
    outlen += 5 + n;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
}
static void guest_send(int type, const char *utf8) {
    if (utf8)
        guest_send_lim(type, (const u8 *)utf8, (u32)strlen(utf8), GUEST_CLIP_MAX);
}
void guest_open(const char *name) { guest_send(GUEST_TYPE_OPEN, name); }
void guest_shares_changed(int first) {
    if (first) guest_send(GUEST_TYPE_SHARE, "1");
    guest_open("\1");
}
void guest_drag(const char *id) { guest_send(GUEST_TYPE_DRAG, id); }
void guest_set_files_cb(void (*cb)(int, const char *), int clipboard) {
    pthread_mutex_lock(&mu);
    filescb = cb;
    files_enabled = clipboard;
    pthread_mutex_unlock(&mu);
}
void guest_clip_set(const char *utf8) { guest_send(GUEST_TYPE_CLIP, utf8); }
void guest_clipimg_set(const u8 *bmp, int n) {
    if (bmp && n >= 0)
        guest_send_lim(GUEST_TYPE_CLIPIMG, bmp, (u32)n, GUEST_CLIPIMG_MAX);
}
void guest_drop_set(const char *utf8) { guest_send(GUEST_TYPE_DROP, utf8); }
void guest_imgshare_set(const char *list) { guest_send(GUEST_TYPE_IMGSHARE, list); }
void guest_clipfiles_set(const char *utf8) { guest_send(GUEST_TYPE_CLIPFILES, utf8); }
void guest_flush(void) {
    pthread_mutex_lock(&mu);
    while (outs < outlen || pos_pending || sending)
        pthread_cond_wait(&idle, &mu);
    pthread_mutex_unlock(&mu);
}

static int share_busy, drops_busy; // guest frames start Mac work: at most one share check and 64 drop cleanups at a time
#ifdef GUEST_TEST // counters and a gate for check_guest: hold the first unit of Mac work while a flood arrives
int guest_test_share_starts, guest_test_share_done, guest_test_drop_pending, guest_test_drop_max, guest_test_drop_starts, guest_test_drop_done, guest_test_drop_allocs, guest_test_drop_frees;
static int t_hold_share, t_hold_drop;
static pthread_mutex_t t_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t t_cv = PTHREAD_COND_INITIALIZER;
void guest_test_hold(int share, int drop) {
    pthread_mutex_lock(&t_mu);
    t_hold_share = share, t_hold_drop = drop;
    pthread_cond_broadcast(&t_cv);
    pthread_mutex_unlock(&t_mu);
}
int guest_test_share_busy(void) { return __atomic_load_n(&share_busy, __ATOMIC_ACQUIRE); }
int guest_test_drops_busy(void) { return __atomic_load_n(&drops_busy, __ATOMIC_ACQUIRE); }
static void test_gate(int share) {
    pthread_mutex_lock(&t_mu);
    while (share ? t_hold_share : t_hold_drop)
        pthread_cond_wait(&t_cv, &t_mu);
    pthread_mutex_unlock(&t_mu);
}
static void test_drop_up(void) {
    int p = __atomic_fetch_add(&guest_test_drop_pending, 1, __ATOMIC_RELAXED) + 1, m = __atomic_load_n(&guest_test_drop_max, __ATOMIC_RELAXED);
    while (p > m && !__atomic_compare_exchange_n(&guest_test_drop_max, &m, p, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}
#endif
static dispatch_queue_t drop_q;
static int share_configured(void) {
    DavShares sh;
    char *spec = dav_shares_get();
    int n = dav_shares_list(spec, &sh);
    free(spec);
    return n;
}
static void check_share(void *unused) {
#ifdef GUEST_TEST
    __atomic_fetch_add(&guest_test_share_starts, 1, __ATOMIC_RELAXED);
    test_gate(1);
#endif
    __atomic_store_n(&share_busy, 0, __ATOMIC_RELEASE);
    if (share_configured())
        guest_send(GUEST_TYPE_SHARE, "1");
#ifdef GUEST_TEST
    __atomic_fetch_add(&guest_test_share_done, 1, __ATOMIC_RELEASE);
#endif
}
static void finish_drop(void *id);
static void release_batch(const char *id) {
    if (__atomic_fetch_add(&drops_busy, 1, __ATOMIC_RELAXED) >= 64) { // as for a DONE: bounded, the rest wait for exit
        __atomic_fetch_sub(&drops_busy, 1, __ATOMIC_RELAXED);
        return;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{ drop_q = dispatch_queue_create("drop", DISPATCH_QUEUE_SERIAL); });
    char *c = strdup(id);
    if (!c) {
        __atomic_fetch_sub(&drops_busy, 1, __ATOMIC_RELAXED);
        return;
    }
#ifdef GUEST_TEST
    __atomic_fetch_add(&guest_test_drop_allocs, 1, __ATOMIC_RELAXED);
    test_drop_up();
#endif
    dispatch_async_f(drop_q, c, finish_drop);
}
static void finish_drop(void *id) {
#ifdef GUEST_TEST
    __atomic_fetch_add(&guest_test_drop_starts, 1, __ATOMIC_RELAXED);
    test_gate(0);
#endif
    drop_done(id);
#ifdef GUEST_TEST
    __atomic_fetch_add(&guest_test_drop_frees, 1, __ATOMIC_RELAXED);
#endif
    free(id);
    __atomic_fetch_sub(&drops_busy, 1, __ATOMIC_RELAXED);
#ifdef GUEST_TEST
    __atomic_fetch_sub(&guest_test_drop_pending, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&guest_test_drop_done, 1, __ATOMIC_RELEASE);
#endif
}
static int deliver(void) { // called with rxmu held; returns 1 if the frame was delivered
    if (paycap < paylen + 1) {
        u8 *p = realloc(pay, paylen + 1);
        if (!p)
            return 0;
        pay = p, paycap = paylen + 1;
    }
    pay[paylen] = 0;
    pthread_mutex_lock(&mu);
    void (*files)(int, const char *) = filescb;
    int enabled = files_enabled;
    void (*cb)(const char *utf8) = clipcb;
    void (*icb)(const u8 *bmp, int n) = clipimgcb;
    pthread_mutex_unlock(&mu);
    if (files && !drop_off() && type == GUEST_TYPE_SHARE && !paylen && enabled)
        guest_send(GUEST_TYPE_FILES, "1");
    if (files && (type == GUEST_TYPE_DRAG || type == GUEST_TYPE_READY || type == GUEST_TYPE_FAILED || (type == GUEST_TYPE_FILES && enabled)) &&
        !drop_off() && paylen >= 8 && paylen <= 65536 && !memchr(pay, 0, paylen) &&
        strspn((char *)pay, "0123456789abcdef") == 8) {
        if (type == GUEST_TYPE_READY || type == GUEST_TYPE_FAILED) {
            if (paylen == 8) files(type, (char *)pay);
        } else if (pay[8] == '\n') {
            const char *s = (char *)pay + 9;
            int count = 0;
            for (;;) {
                const char *seg = s;
                if (type == GUEST_TYPE_DRAG) {
                    if (*s != 'D' && *s != 'F') break;
                    s++;
                }
                size_t n = strcspn(s, "\n\r/\\:");
                if (!n || n > 255 || ++count > 512 || (n == 1 && *s == '.') || (n == 2 && !strncmp(s, "..", 2))) break;
                int bad = 0;
                for (size_t i = 0; i < n && !bad; i++)
                    bad = (u8)s[i] < 32;
                for (const char *p = (char *)pay + 9; p < seg && !bad;) {
                    if (type == GUEST_TYPE_DRAG) p++;
                    size_t m = strcspn(p, "\n");
                    bad = m == n;
                    if (bad)
                        for (size_t i = 0; i < n; i++) {
                            char a = s[i], b = p[i];
                            if (a >= 'A' && a <= 'Z') a += 32;
                            if (b >= 'A' && b <= 'Z') b += 32;
                            if (a != b) { bad = 0; break; }
                        }
                    p += m + 1;
                }
                if (bad) break;
                if (!s[n]) { files(type, (char *)pay); break; }
                if (s[n] != '\n') break;
                s += n + 1;
            }
        }
    }
    if (cb && type == GUEST_TYPE_CLIP)
        cb((char *)pay);
    if (icb && type == GUEST_TYPE_CLIPIMG)
        icb(pay, (int)paylen);
    if (type == GUEST_TYPE_CURSOR) {
        pthread_mutex_lock(&mu);
        void (*ccb)(int, int, int, int, const u8 *) = cursorcb;
        pthread_mutex_unlock(&mu);
        if (!paylen) {
            __atomic_store_n(&cursor_hot, 0, __ATOMIC_RELAXED);
            if (ccb)
                ccb(0, 0, 0, 0, 0);
        } else if (paylen >= 8) {
            u32 w = pay[0] | pay[1] << 8, h = pay[2] | pay[3] << 8;
            u32 hx = pay[4] | pay[5] << 8, hy = pay[6] | pay[7] << 8;
            if (w >= 1 && w <= 256 && h >= 1 && h <= 256 && hx < w && hy < h && paylen == 8 + w * h * 4) {
                __atomic_store_n(&cursor_hot, 0x10000 | hy << 8 | hx, __ATOMIC_RELAXED);
                if (ccb)
                    ccb((int)w, (int)h, (int)hx, (int)hy, pay + 8);
            }
        }
    }
    if (type == GUEST_TYPE_CLIPCHG && !paylen)
        __atomic_fetch_add(&clip_gen, 1, __ATOMIC_RELEASE);
    if (type == GUEST_TYPE_CLIP)
        fprintf(stderr, "clipboard: Windows sent %u bytes of text\n", paylen);
    if (type == GUEST_TYPE_IMGSHARE && !paylen)
        __atomic_store_n(&imgshare, 1, __ATOMIC_RELAXED);
    if (type == GUEST_TYPE_ALIVE && !paylen) { // tools without pointer placement (Haiku): connected, pos_ok untouched
        static int said;
        __atomic_store_n(&hello_until, now_ms() + 10000, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) fprintf(stderr, "guest tools: connected (no pointer placement)\n");
    }
    if (type == GUEST_TYPE_POS && (!paylen || (paylen == 1 && pay[0] == '0'))) { // "0": Windows does not let the tools place it now
        u64 now = now_ms();
        __atomic_store_n(&hello_until, now + 10000, __ATOMIC_RELEASE);
        pthread_mutex_lock(&pos_mu);
        if (paylen) pos_hold = 0; // these tools say themselves when they can again
        if (paylen || now >= pos_hold) __atomic_store_n(&pos_ok, !paylen, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&pos_mu);
        pthread_mutex_lock(&mu);
        if (!time_hello) fprintf(stderr, "guest tools: connected\n"); // once per run: what the log shows when the pointer nudges
        int fresh = !time_hello || time_restore; // tools (re)started or resumed
        int refiles = fresh && filescb, on = files_enabled;
        time_hello = 1;
        if (time_restore)
            time_restore = 0, time_pending = 1;
        pthread_cond_signal(&cv);
        pthread_mutex_unlock(&mu);
        if (refiles) guest_send(GUEST_TYPE_FILES, on && !drop_off() ? "1" : "0");
        int np = __atomic_exchange_n(&native_pending, 0, __ATOMIC_ACQ_REL);
        int resize = (fresh || np) && __atomic_load_n(&native_set, __ATOMIC_ACQUIRE) && !guest_follows(); // send once on (re)connect/restore, never fight user resolution changes on later hellos
        if (resize) {
            u32 wh = __atomic_load_n(&native, __ATOMIC_ACQUIRE);
            char size[32];
            snprintf(size, sizeof size, "%u %u", wh & 65535, wh >> 16);
            guest_send(GUEST_TYPE_SIZE, size);
        }
    }
    if (type == GUEST_TYPE_SIZE && paylen == 1 && (pay[0] == 'U' || pay[0] == 'R')) {
        u64 until = now_ms() + 6000;
        __atomic_store_n(&resize_until, until, __ATOMIC_RELEASE);
        if (pay[0] == 'U')
            __atomic_store_n(&software_until, until, __ATOMIC_RELEASE);
        else {
            __atomic_store_n(&software_until, 0, __ATOMIC_RELEASE);
            guest_pos_off(0);
        }
        u32 wh = __atomic_load_n(&native, __ATOMIC_ACQUIRE);
        char size[32];
        snprintf(size, sizeof size, "%u %u", wh & 65535, wh >> 16);
        guest_send(GUEST_TYPE_SIZE, size);
    }
    if (type == GUEST_TYPE_SHARE && !paylen && !__atomic_exchange_n(&share_busy, 1, __ATOMIC_ACQ_REL))
        dispatch_async_f(dispatch_get_global_queue(0, 0), NULL, check_share);
    if (type == GUEST_TYPE_DONE && paylen == 7 && !memchr(pay, 0, paylen))
        release_batch((char *)pay); // one place makes drop_q and bounds the cleanups in flight
    return 1;
}
static void still_alive(u64 *until, u64 now, u64 add) { // extends a lease that has not lapsed yet
    u64 u = __atomic_load_n(until, __ATOMIC_ACQUIRE);
    if (u && now < u && u < now + add)
        __atomic_store_n(until, now + add, __ATOMIC_RELEASE);
}
void guest_rx(const u8 *b, int n) {
    pthread_mutex_lock(&rxmu);
    int delivered = 0;
    for (int i = 0; i < n; i++) {
        u8 c = b[i];
        if (state == SKIP) {
            if (skip && !--skip)
                state = HDR;
        } else if (state == PAY) {
            pay[pgot++] = c;
            if (pgot == paylen) {
                delivered |= deliver();
                state = HDR;
            }
        } else {
            hdr[hgot++] = c;
            if (hgot == 5) {
                paylen = hdr[0] | hdr[1] << 8 | hdr[2] << 16 | (u32)hdr[3] << 24;
                type = hdr[4], hgot = 0;
                if (discard_header) {
                    discard_header = 0;
                    if (paylen) skip = paylen, state = SKIP;
                } else if (paylen > (type == GUEST_TYPE_CLIPIMG ? GUEST_CLIPIMG_MAX : GUEST_CLIP_MAX)) {
                    skip = paylen, state = SKIP;
                } else if (!paylen) {
                    delivered |= deliver();
                } else if (paycap < paylen + 1) {
                    u8 *p = realloc(pay, paylen + 1);
                    if (!p)
                        skip = paylen, state = SKIP;
                    else
                        pay = p, paycap = paylen + 1, pgot = 0, state = PAY;
                } else
                    pgot = 0, state = PAY;
            }
        }
    }
    if (n > 0 && (state == PAY || delivered)) { // active traffic (long image or complete frames) keeps live leases alive
        u64 now = now_ms();
        still_alive(&hello_until, now, 10000), still_alive(&software_until, now, 6000), still_alive(&resize_until, now, 6000);
    }
    pthread_mutex_unlock(&rxmu);
}
