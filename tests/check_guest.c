// SPDX-License-Identifier: GPL-3.0-only
#include <sys/stat.h>
// make build/check_guest && build/check_guest
#include "../src/guest.h"
#include "../src/cliphash.h"
#include "../src/drop.h"
#include "../src/snap.h"
#include <unistd.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int sf_fail_realloc;
void *sf_realloc_fail(void *p, size_t n) { // guest.c is linked against this; the test's own realloc is real
    if (sf_fail_realloc)
        return 0;
    return realloc(p, n);
}
extern int guest_test_share_starts, guest_test_share_done, guest_test_drop_pending, guest_test_drop_max, guest_test_drop_starts, guest_test_drop_done, guest_test_drop_allocs, guest_test_drop_frees; // guest.c with GUEST_TEST
extern u64 guest_test_time_offset_ms;
void guest_test_hold(int share, int drop);
int guest_test_share_busy(void), guest_test_drops_busy(void);
static int load(const int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static u64 utc_ms_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (u64)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void await(int *p, int v) {
    for (int i = 0; i < 2000 && load(p) != v; i++)
        usleep(1000);
}

static u8 *tx;
static int txn, txcap;
static int capture(const u8 *b, int n) {
    if (txn + n > txcap)
        tx = realloc(tx, txcap = (txn + n) * 2 + 64);
    memcpy(tx + txn, b, n);
    __atomic_store_n(&txn, txn + n, __ATOMIC_RELEASE);
    return 1;
}
static int wait_tx(int want) {
    for (int i = 0; i < 5000; i++) {
        if (__atomic_load_n(&txn, __ATOMIC_ACQUIRE) >= want)
            return 1;
        usleep(1000);
    }
    return 0;
}
static pthread_mutex_t bmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bcv = PTHREAD_COND_INITIALIZER;
static int block_next, blocked, released;
static int block_capture(const u8 *b, int n) {
    capture(b, n);
    pthread_mutex_lock(&bmu);
    if (block_next) {
        block_next = 0, blocked = 1;
        pthread_cond_broadcast(&bcv);
        while (!released)
            pthread_cond_wait(&bcv, &bmu);
        released = 0, blocked = 0;
        pthread_cond_broadcast(&bcv);
    }
    pthread_mutex_unlock(&bmu);
    return 1;
}
static void block_arm(void) {
    pthread_mutex_lock(&bmu);
    block_next = 1;
    pthread_mutex_unlock(&bmu);
}
static void block_wait(void) {
    pthread_mutex_lock(&bmu);
    while (!blocked)
        pthread_cond_wait(&bcv, &bmu);
    pthread_mutex_unlock(&bmu);
}
static void block_go(void) {
    pthread_mutex_lock(&bmu);
    released = 1;
    pthread_cond_broadcast(&bcv);
    pthread_mutex_unlock(&bmu);
}
static char *clips[8];
static int nclips;
static void onclip(const char *s) {
    if (nclips < 8)
        clips[nclips] = strdup(s);
    nclips++;
}
static u8 *clipimgs[8];
static int clipimg_lens[8], nclipimgs;
static void onclipimg(const u8 *b, int n) {
    if (nclipimgs < 8) {
        clipimgs[nclipimgs] = malloc(n ? n : 1);
        if (clipimgs[nclipimgs])
            memcpy(clipimgs[nclipimgs], b, n);
        clipimg_lens[nclipimgs] = n;
    }
    nclipimgs++;
}
static int cur_calls, cur_w, cur_h, cur_hx, cur_hy;
static u8 *cur_pix;
static void oncursor(int w, int h, int hx, int hy, const u8 *p) {
    cur_calls++;
    cur_w = w, cur_h = h, cur_hx = hx, cur_hy = hy;
    free(cur_pix);
    cur_pix = 0;
    if (w > 0 && h > 0 && p) {
        size_t n = (size_t)w * h * 4;
        cur_pix = malloc(n);
        if (cur_pix)
            memcpy(cur_pix, p, n);
    }
}
static int purge_once_left, purge_always_calls;
static int purge_once_capture(const u8 *b, int n) {
    if (purge_once_left) {
        purge_once_left = 0;
        guest_purge_tx();
        return 0;
    }
    return capture(b, n);
}
static int purge_always_capture(const u8 *b, int n) {
    (void)b, (void)n;
    __atomic_fetch_add(&purge_always_calls, 1, __ATOMIC_RELAXED);
    guest_purge_tx();
    return 0;
}
static int fails, checks;
static void check(const char *name, int ok) {
    checks++;
    if (!ok)
        fprintf(stderr, "FAIL %s\n", name), fails++;
}
static void reset(void) {
    guest_flush();
    guest_reset();
    txn = 0;
    for (int i = 0; i < nclips && i < 8; i++)
        free(clips[i]);
    nclips = 0;
    for (int i = 0; i < nclipimgs && i < 8; i++)
        free(clipimgs[i]);
    nclipimgs = 0;
}
static int frame(u8 *p, int type, const void *payload, int n) {
    p[0] = n, p[1] = n >> 8, p[2] = n >> 16, p[3] = n >> 24, p[4] = type;
    memcpy(p + 5, payload, n);
    return 5 + n;
}
static void *reset_thread(void *a) {
    (void)a;
    for (int i = 0; i < 2000; i++)
        guest_reset();
    return 0;
}
static int files_count, files_type;
static void onfiles(int type, const char *list) {
    files_count++;
    files_type = type;
    check("files-batch", !strncmp(list, "0123abcd", 8));
}
static int gone_soon(const char *p) { // removal runs on a background queue
    for (int i = 0; i < 200 && !access(p, F_OK); i++) usleep(10000);
    return access(p, F_OK) != 0;
}
static void out_batches(void) { // claim waits for writers; finished batches go for good
    setenv("SF_DROP", "1", 1);
    const char *r = drop_root();
    assert(r);
    char out[1024], mine[1024];
    snprintf(out, sizeof out, "%s/_out/0000abcd", r);
    snprintf(mine, sizeof mine, "%s/0000abcd", r);
    assert(!mkdir(out, 0700));
    check("out-begin", drop_out_begin("0000abcd"));
    check("claim-waits-for-writer", !drop_claim("0000abcd") && !access(out, F_OK));
    drop_out_end("0000abcd");
    check("claim-after-writer", drop_claim("0000abcd") && !access(mine, F_OK));
    check("no-writes-after-claim", !drop_out_begin("0000abcd"));
    drop_discard("0000abcd");
    check("discard-removes-claimed", gone_soon(mine));
    snprintf(out, sizeof out, "%s/_out/0000abce", r);
    assert(!mkdir(out, 0700));
    drop_discard("0000abce");
    check("discard-removes-upload", gone_soon(out) && !drop_out_begin("0000abce") && !drop_claim("0000abce"));
    check("bad-id-refused", !drop_out_begin("../x") && !drop_out_begin("0000ABCD"));
}
int main(void) {
    out_batches();
    guest_set_tx(capture);
    guest_set_clip_cb(onclip);
    guest_set_clipimg_cb(onclipimg);
    guest_init();

    sf_fail_realloc = 1; // a failed growth must not corrupt the send capacity (the next send used to write to NULL)
    guest_clip_set("hello");
    sf_fail_realloc = 0;
    guest_clip_set("hello2");
    guest_flush();
    check("tx-realloc-fail-then-ok", txn == 11 && tx[4] == 1 && !memcmp(tx + 5, "hello2", 6));
    reset();

    sf_fail_realloc = 1; // a failed payload allocation skips the whole frame; the next one parses
    u8 ff[64];
    int fn = frame(ff, 1, "first", 5);
    guest_rx(ff, fn);
    sf_fail_realloc = 0;
    check("rx-realloc-fail-skip", nclips == 0);
    fn = frame(ff, 1, "second", 6);
    guest_rx(ff, fn);
    check("rx-realloc-fail-then-ok", nclips == 1 && !strcmp(clips[0], "second"));
    reset();

    guest_clip_set("hello");
    guest_flush();
    check("tx-frame", txn == 10 && tx[0] == 5 && tx[1] == 0 && tx[2] == 0 && tx[3] == 0 && tx[4] == 1 && !memcmp(tx + 5, "hello", 5));
    reset();

    guest_clip_set("");
    guest_flush();
    check("tx-empty", txn == 5 && tx[0] == 0 && tx[4] == 1);
    guest_rx(tx, txn);
    check("rx-empty", nclips == 1 && !strcmp(clips[0], ""));
    reset();

    guest_clip_set(NULL);
    guest_flush();
    check("tx-null", txn == 0);
    char *big = malloc(GUEST_CLIP_MAX + 2);
    memset(big, 'a', GUEST_CLIP_MAX + 1);
    big[GUEST_CLIP_MAX + 1] = 0;
    guest_clip_set(big);
    guest_flush();
    check("tx-oversize", txn == 0);
    reset();

    memset(big, 'b', GUEST_CLIP_MAX);
    big[GUEST_CLIP_MAX] = 0;
    guest_clip_set(big);
    guest_flush();
    check("tx-max", txn == GUEST_CLIP_MAX + 5);
    guest_rx(tx, txn);
    check("rx-max", nclips == 1 && strlen(clips[0]) == GUEST_CLIP_MAX && clips[0][GUEST_CLIP_MAX - 1] == 'b');

    const char *utf8 = "h\xc3\xa9llo \xe2\x86\x92 \xe2\x98\x83";
    reset();
    u8 f[64];
    int n = frame(f, 1, utf8, strlen(utf8));
    for (int i = 0; i < n; i++)
        guest_rx(f + i, 1);
    check("rx-utf8-split", nclips == 1 && !strcmp(clips[0], utf8));
    reset();

    n = frame(f, 1, "0123456789", 10);
    n += frame(f + n, 1, utf8, strlen(utf8));
    for (int i = 0; i < n; i += 16)
        guest_rx(f + i, n - i < 16 ? n - i : 16);
    check("rx-fifo-header-split", nclips == 2 && !strcmp(clips[0], "0123456789") && !strcmp(clips[1], utf8));
    reset();

    n = frame(f, 1, "one", 3);
    n += frame(f + n, 9, "junk", 4);
    n += frame(f + n, 1, "two", 3);
    guest_rx(f, n);
    check("rx-two-unknown", nclips == 2 && !strcmp(clips[0], "one") && !strcmp(clips[1], "two"));
    reset();

    u8 *over = malloc(GUEST_CLIP_MAX + 16);
    int m = frame(over, 1, "x", 1);
    over[0] = (GUEST_CLIP_MAX + 1) & 255, over[1] = (GUEST_CLIP_MAX + 1) >> 8 & 255, over[2] = (GUEST_CLIP_MAX + 1) >> 16 & 255, over[3] = (GUEST_CLIP_MAX + 1) >> 24;
    memset(over + 5, 'y', GUEST_CLIP_MAX + 1);
    m = 5 + GUEST_CLIP_MAX + 1;
    m += frame(over + m, 1, "after", 5);
    guest_rx(over, m);
    check("rx-oversize-then-valid", nclips == 1 && !strcmp(clips[0], "after"));
    free(over);
    reset();

    { // type 11 clipboard images: BMP bytes with NULs, framed binary both ways
        u8 bmp[20] = {'B', 'M', 20, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0, 1, 0};
        guest_clipimg_set(NULL, 10);
        guest_clipimg_set(bmp, -1);
        guest_flush();
        check("clipimg-tx-null-neg", txn == 0);
        guest_clipimg_set(bmp, sizeof bmp);
        guest_flush();
        check("clipimg-tx-frame", txn == (int)sizeof bmp + 5 && tx[0] == sizeof bmp && !tx[1] && !tx[2] && !tx[3] && tx[4] == GUEST_TYPE_CLIPIMG && !memcmp(tx + 5, bmp, sizeof bmp));
        guest_rx(tx, txn);
        check("clipimg-rx-roundtrip", nclipimgs == 1 && clipimg_lens[0] == (int)sizeof bmp && !memcmp(clipimgs[0], bmp, sizeof bmp) && !nclips);
        reset();
        int in = frame(f, GUEST_TYPE_CLIPIMG, bmp, sizeof bmp);
        for (int i = 0; i < in; i++)
            guest_rx(f + i, 1);
        check("clipimg-rx-split", nclipimgs == 1 && clipimg_lens[0] == (int)sizeof bmp && !memcmp(clipimgs[0], bmp, sizeof bmp));
        reset();
        u8 *bigimg = malloc(GUEST_CLIPIMG_MAX + 1);
        assert(bigimg);
        memset(bigimg, 'z', GUEST_CLIPIMG_MAX + 1);
        bigimg[0] = 'B', bigimg[1] = 'M', bigimg[GUEST_CLIPIMG_MAX - 1] = 0x5a;
        guest_clipimg_set(bigimg, GUEST_CLIPIMG_MAX + 1);
        guest_flush();
        check("clipimg-tx-oversize", txn == 0);
        guest_clipimg_set(bigimg, GUEST_CLIPIMG_MAX);
        guest_flush();
        check("clipimg-tx-max", txn == GUEST_CLIPIMG_MAX + 5 && tx[0] == 0 && tx[1] == 0 && tx[2] == 0 && tx[3] == 2 && tx[4] == GUEST_TYPE_CLIPIMG && tx[5] == 'B' && tx[txn - 1] == 0x5a);
        guest_rx(tx, txn);
        check("clipimg-rx-max", nclipimgs == 1 && clipimg_lens[0] == GUEST_CLIPIMG_MAX && clipimgs[0][0] == 'B' && clipimgs[0][GUEST_CLIPIMG_MAX - 1] == 0x5a);
        reset();
        u8 *stream = malloc(5 + GUEST_CLIPIMG_MAX + 1 + 64);
        assert(stream);
        u32 ovn = GUEST_CLIPIMG_MAX + 1;
        stream[0] = ovn, stream[1] = ovn >> 8, stream[2] = ovn >> 16, stream[3] = ovn >> 24, stream[4] = GUEST_TYPE_CLIPIMG;
        memset(stream + 5, 'y', ovn);
        int sm = 5 + ovn;
        sm += frame(stream + sm, GUEST_TYPE_CLIPIMG, bmp, sizeof bmp);
        guest_rx(stream, sm);
        check("clipimg-rx-oversize-then-valid", nclipimgs == 1 && clipimg_lens[0] == (int)sizeof bmp && !memcmp(clipimgs[0], bmp, sizeof bmp));
        free(stream);
        free(bigimg);
        reset();
    }

    { // a text frame queued behind large images is not dropped, even when the queue must grow past a doubling (clamped at 128 MiB)
        u8 *bigimg = malloc(GUEST_CLIPIMG_MAX);
        assert(bigimg);
        memset(bigimg, 'z', GUEST_CLIPIMG_MAX);
        bigimg[0] = 'B', bigimg[1] = 'M', bigimg[GUEST_CLIPIMG_MAX - 1] = 0x5a;
        const char *behind = "behind-image";
        int imgframe = GUEST_CLIPIMG_MAX + 5, txtframe = (int)strlen(behind) + 5;
        guest_set_tx(block_capture);
        txn = 0;
        block_arm();
        guest_clipimg_set(bigimg, GUEST_CLIPIMG_MAX);
        block_wait(); // the sender holds the first chunk; both images queue in full before it drains
        guest_clipimg_set(bigimg, GUEST_CLIPIMG_MAX);
        guest_clip_set(behind);
        block_go();
        guest_flush();
        check("clip-behind-images", txn == 2 * imgframe + txtframe && tx[4] == GUEST_TYPE_CLIPIMG && tx[imgframe + 4] == GUEST_TYPE_CLIPIMG && tx[imgframe - 1] == 0x5a && tx[2 * imgframe - 1] == 0x5a && tx[2 * imgframe] == (int)strlen(behind) && tx[2 * imgframe + 4] == GUEST_TYPE_CLIP && !memcmp(tx + 2 * imgframe + 5, behind, strlen(behind)));
        guest_set_tx(capture);
        free(bigimg);
        reset();
    }

    { // a reset with file batches still queued (behind a frame in flight) releases their staged copies: no DONE will come
        static u8 img[64];
        memset(img, 'q', sizeof img), img[0] = 'B', img[1] = 'M';
        guest_set_tx(block_capture);
        txn = 0;
        int a0 = load(&guest_test_drop_allocs);
        block_arm();
        guest_clipimg_set(img, sizeof img);
        block_wait(); // the image is in flight
        guest_imgshare_set("bIIIIII\nimage.png");
        guest_clipfiles_set("bAAAAAA\nfile.txt");
        guest_drop_set("10 20\nbBBBBBB\nother.txt");
        guest_clip_set("no batch here");
        guest_reset();
        block_go();
        guest_flush();
        for (int k = 0; k < 2000 && guest_test_drops_busy(); k++)
            usleep(1000);
        check("reset-releases-batches", load(&guest_test_drop_allocs) == a0 + 3 && !guest_test_drops_busy());
        guest_set_tx(capture);
        reset();
    }
    { // two resets while the sender is stuck mid-frame: the batch queued between them is still found and released
        static u8 img[9000]; // more than one 4096-byte chunk
        memset(img, 'q', sizeof img), img[0] = 'B', img[1] = 'M';
        guest_set_tx(block_capture);
        txn = 0;
        int a0 = load(&guest_test_drop_allocs);
        block_arm();
        guest_clipimg_set(img, sizeof img);
        block_wait();
        guest_reset();
        guest_clipfiles_set("bCCCCCC\nthird.txt");
        guest_reset();
        block_go();
        guest_flush();
        for (int k = 0; k < 2000 && guest_test_drops_busy(); k++)
            usleep(1000);
        check("reset-twice-releases-batch", load(&guest_test_drop_allocs) == a0 + 1);
        guest_clip_set("after-resets"); // and the channel still frames correctly afterwards
        guest_flush();
        check("reset-twice-then-frame", txn >= 5 + 12 && tx[txn - 12 - 5] == 12 && tx[txn - 12 - 1] == GUEST_TYPE_CLIP && !memcmp(tx + txn - 12, "after-resets", 12));
        guest_set_tx(capture);
        reset();
    }

    n = frame(f, 1, "partial", 7);
    guest_rx(f, 3);
    check("rx-partial-held", nclips == 0);
    guest_rx(f + 3, n - 3);
    check("rx-partial-done", nclips == 1 && !strcmp(clips[0], "partial"));
    reset();

    guest_rx(f, 4);
    guest_reset();
    n = frame(f, 1, "fresh", 5);
    guest_rx(f, n);
    check("rx-after-reset", nclips == 1 && !strcmp(clips[0], "fresh"));
    reset();

    guest_clip_set(utf8);
    guest_flush();
    guest_rx(tx, txn);
    check("roundtrip", nclips == 1 && !strcmp(clips[0], utf8));
    reset();

    const char *list = "100 200\nb123456\nhello.txt\nb 2.bin";
    guest_drop_set(list);
    guest_flush();
    check("tx-drop-frame", txn == (int)strlen(list) + 5 && tx[0] == strlen(list) && tx[1] == 0 && tx[2] == 0 && tx[3] == 0 && tx[4] == 2 && !memcmp(tx + 5, list, strlen(list)));
    reset();

    guest_drop_set("");
    guest_flush();
    check("tx-drop-empty", txn == 5 && tx[0] == 0 && tx[4] == 2);
    reset();

    guest_drop_set(NULL);
    guest_flush();
    check("tx-drop-null", txn == 0);
    guest_drop_set(big); // GUEST_CLIP_MAX of 'b'
    guest_flush();
    check("tx-drop-max", txn == GUEST_CLIP_MAX + 5 && tx[4] == 2);
    reset();

    memset(big, 'c', GUEST_CLIP_MAX + 1);
    big[GUEST_CLIP_MAX + 1] = 0;
    guest_drop_set(big);
    guest_flush();
    check("tx-drop-oversize", txn == 0);
    reset();

    guest_shares_changed(1);
    guest_flush();
    check("map-first-refresh", txn == 12 && !memcmp(tx, "\1\0\0\0\4" "1" "\1\0\0\0\23\1", 12));
    reset();
    const char *opens[] = {"", "My Docs", "\1"};
    for (int i = 0; i < 3; i++) {
        int len = (int)strlen(opens[i]);
        guest_open(opens[i]);
        guest_flush();
        check("tx-open", txn == 5 + len && tx[0] == len && !tx[1] && !tx[2] && !tx[3] &&
              tx[4] == 19 && !memcmp(tx + 5, opens[i], len));
        reset();
    }

    const char *flist = "b123456\nhello.txt\nb 2.bin"; // a type 12 payload: batch ID, then staged names, no coordinates
    guest_clipfiles_set(flist);
    guest_flush();
    check("tx-clipfiles-frame", txn == (int)strlen(flist) + 5 && tx[0] == strlen(flist) && tx[1] == 0 && tx[2] == 0 && tx[3] == 0 && tx[4] == GUEST_TYPE_CLIPFILES && !memcmp(tx + 5, flist, strlen(flist)));
    reset();

    guest_clipfiles_set("");
    guest_flush();
    check("tx-clipfiles-empty", txn == 5 && tx[0] == 0 && tx[4] == GUEST_TYPE_CLIPFILES);
    reset();

    guest_clipfiles_set(NULL);
    guest_flush();
    check("tx-clipfiles-null", txn == 0);
    memset(big, 'b', GUEST_CLIP_MAX);
    big[GUEST_CLIP_MAX] = 0;
    guest_clipfiles_set(big);
    guest_flush();
    check("tx-clipfiles-max", txn == GUEST_CLIP_MAX + 5 && tx[4] == GUEST_TYPE_CLIPFILES);
    reset();

    memset(big, 'c', GUEST_CLIP_MAX + 1);
    big[GUEST_CLIP_MAX + 1] = 0;
    guest_clipfiles_set(big);
    guest_flush();
    check("tx-clipfiles-oversize", txn == 0);
    reset();

    n = frame(f, GUEST_TYPE_CLIPFILES, flist, strlen(flist)); // host to guest only: the host must not take it as text
    guest_rx(f, n);
    check("rx-clipfiles-not-clip", nclips == 0);
    reset();

    guest_set_files_cb(onfiles, 1);
    const char *bad[] = {"0123abcd", "0123abcd\n", "0123abcd\n..", "0123abcd\na/b", "0123abcd\na\\b",
                         "0123abcd\na\n\nb", "0123abcd\nfoo:bar", "../12345\nx", "0123abcd\nfoo\r",
                         "0123abcd\nx\nx", "0123abcd\nx\nX", "0123abcd\na\x01" "b"};
    for (int i = 0; i < sizeof bad / sizeof *bad; i++)
        guest_rx(f, frame(f, GUEST_TYPE_FILES, bad[i], strlen(bad[i])));
    guest_rx(f, frame(f, GUEST_TYPE_FILES, "0123abcd\nx\0y", 12));
    guest_rx(f, frame(f, GUEST_TYPE_DRAG, "0123abcd\nD..", 12));
    guest_rx(f, frame(f, GUEST_TYPE_DRAG, "0123abcd\nFx\nFx", strlen("0123abcd\nFx\nFx")));
    guest_rx(f, frame(f, GUEST_TYPE_DRAG, "0123abcd\nFx\nfx", strlen("0123abcd\nFx\nfx")));
    check("files-invalid", !files_count);
    const char *names = "0123abcd\ncafé.txt\nfolder";
    n = frame(f, GUEST_TYPE_FILES, names, strlen(names));
    for (int i = 0; i < n; i++) guest_rx(f+i, 1);
    check("files-rx", files_count == 1 && files_type == GUEST_TYPE_FILES && !nclips);
    guest_set_files_cb(onfiles, 0);
    guest_rx(f, frame(f, GUEST_TYPE_FILES, names, strlen(names)));
    guest_rx(f, frame(f, GUEST_TYPE_DRAG, "0123abcd\nFx\nDy", 14));
    check("drag-independent", files_count == 2 && files_type == GUEST_TYPE_DRAG);
    guest_rx(f, frame(f, GUEST_TYPE_READY, "0123abcd", 8));
    check("drag-ready", files_count == 3 && files_type == GUEST_TYPE_READY);
    guest_rx(f, frame(f, GUEST_TYPE_FAILED, "0123abcd", 8));
    check("drag-failed", files_count == 4 && files_type == GUEST_TYPE_FAILED);
    guest_set_files_cb(NULL, 0);
    guest_drag("0123abcd");
    guest_drag("");
    guest_flush();
    check("drag-arm-cancel", txn == 18 && tx[4] == 14 && !memcmp(tx+5, "0123abcd", 8) && tx[17] == 14);
    reset();
    n = frame(f, 2, list, strlen(list));
    guest_rx(f, n);
    check("rx-drop-not-clip", nclips == 0);
    const char *items[] = {"tests/check_guest.c"};
    char *batch = drop_stage(items, 1);
    assert(batch);
    char path[1024];
    snprintf(path, sizeof path, "%s/_drop/%.7s", drop_root(), batch);
    assert(!access(path, F_OK));
    n = frame(f, GUEST_TYPE_DONE, batch, 7);
    guest_rx(f, 6);
    guest_rx(f + 6, n - 6);
    for (int i = 0; i < 200 && !access(path, F_OK); i++) usleep(10000);
    check("rx-drop-cleanup", access(path, F_OK) && !nclips);
    free(batch);
    await(&guest_test_drop_pending, 0);
    { // a DONE id with a NUL byte is ignored whole: it must not drive drops_busy negative
        static const u8 nulid[7] = {'b', '1', 0, 'x', 'y', 'z', 'w'};
        int a0 = load(&guest_test_drop_allocs);
        n = frame(f, GUEST_TYPE_DONE, nulid, 7);
        guest_rx(f, n);
        check("rx-done-nul-ignored", !guest_test_drops_busy() && load(&guest_test_drop_allocs) == a0);
    }
    reset();

    {
        ClipHash a = clip_hash(GUEST_TYPE_CLIPIMG, "a\0b", 3);
        check("image-repeat", clip_same(a, clip_hash(GUEST_TYPE_CLIPIMG, "a\0b", 3)));
        check("image-changed", !clip_same(a, clip_hash(GUEST_TYPE_CLIPIMG, "a\0c", 3)));
        check("type-changed", !clip_same(a, clip_hash(GUEST_TYPE_CLIP, "a\0b", 3)));
        guest_rx(f, frame(f, GUEST_TYPE_IMGSHARE, "x", 1));
        check("legacy-until-offer", !guest_imgshare_ok());
        n = frame(f, GUEST_TYPE_IMGSHARE, "", 0);
        guest_rx(f, 4);
        guest_rx(f + 4, n - 4);
        check("image-offer", guest_imgshare_ok() && !nclips && !nclipimgs);
        setenv("SF_DROP", "0", 1);
        char *image = drop_image("png", 3, "bmp", 3);
        assert(image && !drop_stage(items, 1));
        snprintf(path, sizeof path, "%s/_drop/%.7s", drop_root(), image);
        guest_imgshare_set(image);
        guest_flush();
        check("short-image-frame", txn == 22 && tx[0] == 17 && tx[4] == GUEST_TYPE_IMGSHARE && !memcmp(tx + 5, image, 17));
        guest_rx(f, frame(f, GUEST_TYPE_DONE, image, 7));
        await(&guest_test_drop_pending, 0);
        check("image-cleanup", access(path, F_OK));
        unsetenv("SF_DROP");
        free(image);
        reset();
        check("reset-image-offer", !guest_imgshare_ok());
        unsigned g0 = guest_clip_gen(); // a Windows clipboard change and a reset both make the Mac forget what it last sent
        guest_rx(f, frame(f, GUEST_TYPE_CLIPCHG, "", 0));
        check("clipchg-moves-gen", guest_clip_gen() == g0 + 1 && !nclips && !nclipimgs);
        guest_rx(f, frame(f, GUEST_TYPE_CLIPCHG, "x", 1));
        check("clipchg-payload-ignored", guest_clip_gen() == g0 + 1);
        reset();
        check("reset-moves-gen", guest_clip_gen() == g0 + 2);
        check("no-type-clash", GUEST_TYPE_IMGSHARE != 13 && GUEST_TYPE_CLIPCHG > 16 && GUEST_TYPE_IMGSHARE != GUEST_TYPE_CLIPCHG);
    }

    char *fbatch = drop_stage(items, 1); // the same staging, sent as a file clipboard copy
    assert(fbatch);
    snprintf(path, sizeof path, "%s/_drop/%.7s", drop_root(), fbatch);
    assert(!access(path, F_OK));
    guest_clipfiles_set(fbatch);
    guest_flush();
    check("tx-clipfiles-batch", txn == (int)strlen(fbatch) + 5 && tx[4] == GUEST_TYPE_CLIPFILES && !memcmp(tx + 5, fbatch, strlen(fbatch)));
    n = frame(f, GUEST_TYPE_DONE, fbatch, 7); // sftools answers DONE when the clipboard entry is replaced
    guest_rx(f, n);
    for (int i = 0; i < 200 && !access(path, F_OK); i++) usleep(10000);
    check("rx-clipfiles-cleanup", access(path, F_OK) && !nclips);
    free(fbatch);
    reset();

    guest_rx(f, frame(f, 1, "z", 1));
    guest_rx(tx, 0);
    check("rx-zero", nclips == 1);
    reset();

    { // a near-4GiB length header is skipped, never delivered, and a reset resyncs
        u8 *huge = malloc(5 + 128);
        assert(huge);
        huge[0] = huge[1] = huge[2] = huge[3] = 0xff;
        huge[4] = 1;
        memset(huge + 5, 'y', 128);
        guest_rx(huge, 5 + 128);
        check("rx-4gib-header-held", nclips == 0);
        guest_reset();
        int m = frame(f, 1, "after", 5);
        guest_rx(f, m);
        check("rx-4gib-after-reset", nclips == 1 && !strcmp(clips[0], "after"));
        free(huge);
        reset();
    }

    { // resets racing the parser must not corrupt it
        pthread_t th;
        assert(!pthread_create(&th, 0, reset_thread, 0));
        for (int i = 0; i < 200; i++) {
            int m = frame(f, 1, "spam", 4);
            guest_rx(f, m);
        }
        pthread_join(th, 0);
        reset();
        int m = frame(f, 1, "final", 5);
        guest_rx(f, m);
        check("rx-reset-race-final", nclips == 1 && !strcmp(clips[0], "final"));
        reset();
    }
    guest_set_tx(block_capture);
    {
        u8 exp[64];
        int en = frame(exp, GUEST_TYPE_POS, "12 34", 5);
        guest_pos(12, 34);
        check("tx-pos-frame", wait_tx(en) && txn == en && !memcmp(tx, exp, en));
        reset();
    }

    { // calls before the sender runs collapse to the latest, and it goes before a queued clipboard
        u8 exp[64];
        int init = frame(exp, GUEST_TYPE_CLIP, "first", 5);
        int pos = frame(exp + init, GUEST_TYPE_POS, "30 40", 5);
        int tail = frame(exp + init + pos, GUEST_TYPE_CLIP, "queued", 6);
        int total = init + pos + tail;
        block_arm();
        guest_clip_set("first");
        block_wait();
        guest_clip_set("queued");
        guest_pos(1, 1);
        guest_pos(2, 2);
        guest_pos(30, 40);
        block_go();
        check("tx-pos-latest-first", wait_tx(total) && txn == total && !memcmp(tx, exp, total));
        reset();
    }

    { // a position waits for the clipboard frame already on the wire to finish
        char *longclip = malloc(5001);
        assert(longclip);
        memset(longclip, 'a', 5000);
        longclip[5000] = 0;
        int cl = 5 + 5000, pl = 5 + 3;
        block_arm();
        guest_clip_set(longclip);
        block_wait();
        check("pos-busy-clipboard", guest_pos_busy());
        guest_pos(7, 8);
        block_go();
        check("tx-pos-after-frame", wait_tx(cl + pl) && txn == cl + pl &&
              tx[0] == 0x88 && tx[1] == 0x13 && tx[2] == 0 && tx[3] == 0 && tx[4] == GUEST_TYPE_CLIP &&
              tx[5] == 'a' && tx[cl - 1] == 'a' &&
              tx[cl] == 3 && tx[cl + 1] == 0 && tx[cl + 2] == 0 && tx[cl + 3] == 0 &&
              tx[cl + 4] == GUEST_TYPE_POS && !memcmp(tx + cl + 5, "7 8", 3));
        free(longclip);
        reset();
    }

    { // a reset drops a position still waiting behind a frame in flight
        u8 exp[64], exp2[64];
        int hold = frame(exp, GUEST_TYPE_CLIP, "hold", 4);
        int after = frame(exp2, GUEST_TYPE_CLIP, "after-reset", 11);
        block_arm();
        guest_clip_set("hold");
        block_wait();
        guest_pos(5, 6);
        guest_reset();
        block_go();
        guest_clip_set("after-reset");
        check("reset-clears-pending-pos", wait_tx(hold + after) && txn == hold + after &&
              !memcmp(tx + hold, exp2, after));
        reset();
    }

    { // GUEST_TYPE_ALIVE (Haiku's tools): connected, but the pointer stays with the tablet
        u8 af[16];
        guest_reset();
        int an = frame(af, GUEST_TYPE_ALIVE, "", 0);
        guest_rx(af, an);
        check("rx-alive-connected", guest_tools_connected() && !guest_pos_ok());
        guest_reset();
        check("alive-reset-clears", !guest_tools_connected());
        reset();
    }
    { // the guest's empty type 8 frame enables positioning; off and reset clear it
        u8 pf[16];
        int pn = frame(pf, GUEST_TYPE_POS, "note", 4);
        guest_rx(pf, pn);
        check("rx-pos-payload-not-ok", !guest_pos_ok());
        pn = frame(pf, GUEST_TYPE_POS, "", 0);
        guest_rx(pf, pn);
        check("rx-pos-empty-ok", guest_pos_ok() && guest_tools_connected());
        guest_pos_off(0);
        check("pos-off-clears-ok", !guest_pos_ok() && guest_tools_connected());
        guest_rx(pf, pn);
        check("pos-back-at-once", guest_pos_ok());
        guest_pos_off(60); // it did not land: the next offers wait
        guest_rx(pf, pn);
        check("pos-held-after-misses", !guest_pos_ok() && guest_tools_connected());
        __atomic_fetch_add(&guest_test_time_offset_ms, 5001, __ATOMIC_RELEASE);
        guest_rx(pf, pn);
        check("pos-back-after-hold", guest_pos_ok());
        u8 af[16];
        int an = frame(af, GUEST_TYPE_POS, "0", 1);
        guest_rx(af, an); // Windows' permission question is on the screen
        check("pos-away", !guest_pos_ok() && guest_tools_connected());
        guest_rx(pf, pn);
        check("pos-back-from-away", guest_pos_ok());
        guest_pos_off(60);
        guest_rx(af, an);
        guest_rx(pf, pn);
        check("pos-away-ends-hold", guest_pos_ok());
        guest_pos_off(60);
        guest_reset();
        check("pos-reset-clears-ok", !guest_pos_ok() && !guest_tools_connected());
        guest_rx(pf, pn);
        check("pos-reset-ends-hold", guest_pos_ok());
        guest_reset();
        reset();
    }
    guest_set_tx(capture);

    { // 10000 empty SHARE frames while the one started check_share is held at the test gate (before it clears
      // share_busy): no second check may start, and share_busy must clear again once it runs
        int s0 = load(&guest_test_share_starts), d0 = load(&guest_test_share_done);
        u8 *flood = malloc(10000 * 5);
        assert(flood);
        for (int i = 0; i < 10000; i++)
            frame(flood + i * 5, GUEST_TYPE_SHARE, "", 0);
        guest_test_hold(1, 0);
        guest_rx(flood, 10000 * 5);
        await(&guest_test_share_starts, s0 + 1);
        check("rx-share-flood-one-held", load(&guest_test_share_starts) == s0 + 1 && load(&guest_test_share_done) == d0 && guest_test_share_busy());
        guest_test_hold(0, 0);
        await(&guest_test_share_done, d0 + 1);
        check("rx-share-flood", load(&guest_test_share_starts) == s0 + 1 && load(&guest_test_share_done) == d0 + 1 && !guest_test_share_busy());
        free(flood);
        reset();
    }

    { // 10000 DONE frames while the first drop cleanup is held on the serial drop queue: exactly the 64
      // the cap allows may be pending (the rest allocate nothing), and all 64 then run, free their id and
      // bring drops_busy back to zero
        await(&guest_test_drop_pending, 0);
        int p0 = load(&guest_test_drop_starts), q0 = load(&guest_test_drop_done), a0 = load(&guest_test_drop_allocs), f0 = load(&guest_test_drop_frees);
        u8 *flood = malloc(10000 * 12);
        assert(flood);
        char id[8];
        for (int i = 0; i < 10000; i++) {
            snprintf(id, sizeof id, "b%06d", i);
            frame(flood + i * 12, GUEST_TYPE_DONE, id, 7);
        }
        guest_test_hold(0, 1);
        guest_rx(flood, 10000 * 12);
        await(&guest_test_drop_starts, p0 + 1);
        check("rx-done-flood-cap-held", load(&guest_test_drop_starts) == p0 + 1 && load(&guest_test_drop_done) == q0 && load(&guest_test_drop_pending) == 64 && load(&guest_test_drop_max) <= 64 && guest_test_drops_busy() == 64 && load(&guest_test_drop_allocs) == a0 + 64 && load(&guest_test_drop_frees) == f0);
        guest_test_hold(0, 0);
        await(&guest_test_drop_done, q0 + 64);
        check("rx-done-flood", load(&guest_test_drop_starts) == p0 + 64 && load(&guest_test_drop_done) == q0 + 64 && load(&guest_test_drop_pending) == 0 && load(&guest_test_drop_max) <= 64 && !guest_test_drops_busy() && load(&guest_test_drop_allocs) == a0 + 64 && load(&guest_test_drop_frees) == f0 + 64);
        free(flood);
        reset();
    }
    { // type 5 carries UTC Unix milliseconds as a little-endian u64
        reset();
        u64 before = utc_ms_now();
        guest_time_send();
        int ok = wait_tx(13);
        u64 after = utc_ms_now();
        check("tx-time-frame", ok && txn == 13 && tx[0] == 8 && !tx[1] && !tx[2] && !tx[3] && tx[4] == GUEST_TYPE_TIME);
        u64 got = 0;
        if (ok && txn == 13)
            for (int i = 0; i < 8; i++)
                got |= (u64)tx[5 + i] << (8 * i);
        check("tx-time-utc", ok && got >= before && got <= after);
        reset();
    }
    { // after a restore, the guest tools' next empty type 8 hello gets the current UTC time once
        reset();
        u8 pf[16], hf[16];
        int hello = frame(hf, GUEST_TYPE_POS, "", 0);
        guest_rx(hf, hello);
        check("time-no-restore-no-send", txn == 0);
        guest_time_restore();
        guest_rx(pf, frame(pf, GUEST_TYPE_POS, "12 34", 5));
        check("time-restore-not-on-pos", txn == 0);
        u64 before = utc_ms_now();
        guest_rx(hf, hello);
        int ok = wait_tx(13);
        u64 after = utc_ms_now();
        check("time-restore-hello", ok && txn == 13 && tx[0] == 8 && tx[4] == GUEST_TYPE_TIME);
        u64 got = 0;
        if (ok && txn == 13)
            for (int i = 0; i < 8; i++)
                got |= (u64)tx[5 + i] << (8 * i);
        check("time-restore-utc", ok && got >= before && got <= after);
        usleep(20000);
        guest_rx(hf, hello);
        usleep(20000);
        check("time-restore-once", txn == 13);
        reset();
    }
    { // reset clears an armed restore send and a pending time frame
        reset();
        guest_time_restore();
        guest_reset();
        txn = 0;
        u8 pf[16];
        guest_rx(pf, frame(pf, GUEST_TYPE_POS, "", 0));
        usleep(20000);
        check("time-reset-clears-restore", txn == 0);
        reset();
    }
    { // suspend round trip: partial input, queued output and pointer placing do not survive load
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp)
            tmp = "/tmp";
        char path[512];
        snprintf(path, sizeof path, "%s/check_guest_snap_XXXXXX", tmp);
        int fd = mkstemp(path);
        assert(fd >= 0);
        close(fd);
        u8 pf[16];
        guest_rx(pf, frame(pf, GUEST_TYPE_POS, "", 0));
        check("snap-pos-on", guest_pos_ok());
        frame(f, GUEST_TYPE_CLIP, "stale", 5);
        guest_rx(f, 2);
        guest_set_tx(block_capture);
        txn = 0;
        block_arm();
        guest_clip_set("old1");
        block_wait();
        guest_clip_set("old2");
        Snap *s = snap_create(path);
        assert(s);
        guest_save(s);
        assert(!snap_close(s));
        s = snap_open(path);
        assert(s);
        guest_load(s);
        snap_close(s);
        check("snap-pos-off", !guest_pos_ok());
        check("snap-partial-dropped", nclips == 0);
        block_go();
        guest_flush();
        u8 exp[16];
        int en = frame(exp, GUEST_TYPE_CLIP, "old1", 4);
        check("snap-inflight-only", txn == en && !memcmp(tx, exp, en));
        guest_set_tx(capture);
        guest_rx(f + 2, 8); // restored sender finishes the old header and payload
        guest_rx(f, frame(f, GUEST_TYPE_CLIP, "fresh", 5));
        check("snap-parser-reset", nclips == 1 && !strcmp(clips[0], "fresh"));
        guest_rx(pf, frame(pf, GUEST_TYPE_POS, "", 0));
        check("snap-pos-hello-on", guest_pos_ok());
        txn = 0;
        guest_clip_set("after-load");
        guest_flush();
        check("snap-tx-dropped", txn == 15 && tx[0] == 10 && tx[4] == 1 && !memcmp(tx + 5, "after-load", 10));
        reset();
        frame(f, GUEST_TYPE_CURSOR, "12345678", 8);
        guest_rx(f, 8);
        s = snap_create(path);
        assert(s);
        guest_save(s);
        assert(!snap_close(s));
        s = snap_open(path);
        assert(s);
        guest_load(s);
        assert(!snap_close(s));
        guest_time_restore();
        guest_rx(f + 8, 5);
        guest_rx(pf, frame(pf, GUEST_TYPE_POS, "", 0));
        check("time-after-partial-cursor", wait_tx(13) && txn == 13 && tx[4] == GUEST_TYPE_TIME);
        reset();
        unlink(path);
    }

    { // a DONE id with an embedded NUL is no id: it must not start a cleanup, nor take drops_busy below zero
        int q0 = load(&guest_test_drop_done), a0 = load(&guest_test_drop_allocs);
        char bad[7] = {'b', '1', 0, '2', '3', '4', '5'};
        u8 f[12];
        int n = frame(f, GUEST_TYPE_DONE, bad, 7);
        for (int i = 0; i < 10; i++)
            guest_rx(f, n);
        usleep(10000);
        check("rx-done-nul-id", load(&guest_test_drop_done) == q0 && load(&guest_test_drop_allocs) == a0 && !guest_test_drops_busy());
        reset();
    }

    { // cursor frames: 2x2 premultiplied BGRA, empty hide, malformed sizes leave the model untouched
        u8 cf[24];
        memset(cf, 0, sizeof cf);
        cf[0] = 2, cf[2] = 2, cf[4] = 1, cf[6] = 1;
        for (int i = 0; i < 16; i++)
            cf[8 + i] = (u8)(i * 7 + 3);
        guest_set_cursor_cb(oncursor);
        cur_calls = 0;
        u8 cbuf[512];
        int cn = frame(cbuf, GUEST_TYPE_CURSOR, cf, sizeof cf);
        guest_rx(cbuf, cn);
        int hx, hy;
        check("cursor-hot", guest_cursor_hot(&hx, &hy) && hx == 1 && hy == 1);
        check("cursor-color", cur_calls == 1 && cur_w == 2 && cur_h == 2 && cur_hx == 1 && cur_hy == 1 && cur_pix && !memcmp(cur_pix, cf + 8, 16));
        cn = frame(cbuf, GUEST_TYPE_CURSOR, "", 0);
        guest_rx(cbuf, cn);
        check("cursor-hot-hidden", !guest_cursor_hot(&hx, &hy));
        check("cursor-hidden", cur_calls == 2 && cur_w == 0 && cur_h == 0 && !cur_pix);
        int calls = cur_calls;
        u8 bad[64];
        memset(bad, 0, sizeof bad);
        bad[0] = 1, bad[2] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 7)); // short header
        memset(bad, 0, 8), bad[2] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 8)); // zero width
        memset(bad, 0, 8), bad[0] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 8)); // zero height
        memset(bad, 0, 8), bad[0] = 1, bad[1] = 1, bad[2] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 8)); // width 257
        memset(bad, 0, 8), bad[0] = 1, bad[2] = 1, bad[3] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 8)); // height 257
        memset(bad, 0, 12), bad[0] = 1, bad[2] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 11)); // truncated pixels
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 13)); // extra byte
        bad[4] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 12)); // hotspot x past width
        bad[4] = 0, bad[6] = 1;
        guest_rx(cbuf, frame(cbuf, GUEST_TYPE_CURSOR, bad, 12)); // hotspot y past height
        check("cursor-bad", cur_calls == calls && cur_w == 0);
        int bn = 8 + 256 * 256 * 4;
        u8 *bp = calloc(1, bn), *bf = malloc(bn + 5);
        assert(bp && bf);
        bp[0] = 0, bp[1] = 1, bp[2] = 0, bp[3] = 1; // 256x256
        int fn2 = frame(bf, GUEST_TYPE_CURSOR, bp, bn);
        guest_rx(bf, fn2);
        check("cursor-hot-zero", guest_cursor_hot(&hx, &hy) && !hx && !hy);
        check("cursor-max", cur_calls == calls + 1 && cur_w == 256 && cur_h == 256 && cur_pix);
        free(bp), free(bf);
        calls = cur_calls;
        guest_reset();
        check("cursor-hot-reset", !guest_cursor_hot(&hx, &hy));
        check("cursor-reset-clears", cur_calls == calls + 1 && cur_w < 0 && !cur_pix);
        guest_set_cursor_cb(0);
        free(cur_pix), cur_pix = 0;
    }
    { // a COM2 purge mid-POS must re-send the latest position, but cap retries so repeated purges never spin
        reset();
        guest_set_tx(purge_once_capture);
        purge_once_left = 1;
        u8 exp[64];
        int en = frame(exp, GUEST_TYPE_POS, "42 99", 5);
        guest_pos(42, 99);
        guest_flush();
        check("tx-pos-purge-resend", txn == en && !memcmp(tx, exp, en));
        guest_set_tx(purge_always_capture);
        purge_always_calls = 0;
        guest_pos(1, 2);
        guest_flush();
        check("tx-pos-purge-cap", __atomic_load_n(&purge_always_calls, __ATOMIC_ACQUIRE) == 3);
        guest_set_tx(capture);
        reset();
    }
    { // software_until: SIZE 'R' clears software_until so later pixel-mode POS hellos are not masked after 6 s;
      // active complete frames keep live software_until/resize_until/hello_until leases alive;
      // an expired SIZE 'U' lease waits for a fresh 'U' rather than flipping uinput to raw pixels.
        reset();
        u8 sf[16];
        guest_rx(sf, frame(sf, GUEST_TYPE_SIZE, "U", 1));
        guest_rx(sf, frame(sf, GUEST_TYPE_POS, "", 0));
        check("sw-until-on", guest_pos_ok() && guest_software_cursor() && guest_follows());
        // Complete frames arriving every 4 s keep the 6 s software_until lease alive past 8 s
        __atomic_fetch_add(&guest_test_time_offset_ms, 4000, __ATOMIC_RELEASE);
        guest_rx(sf, frame(sf, GUEST_TYPE_CLIP, "alive", 5));
        __atomic_fetch_add(&guest_test_time_offset_ms, 4000, __ATOMIC_RELEASE);
        check("sw-until-alive-on-frames", guest_pos_ok() && guest_software_cursor() && guest_follows());
        // SIZE 'R' clears software_until and pos_ok; after 7 s, empty POS hello must still enable pixel-mode pos_ok
        guest_rx(sf, frame(sf, GUEST_TYPE_SIZE, "R", 1));
        check("sw-until-r-off", !guest_pos_ok() && !guest_software_cursor());
        __atomic_fetch_add(&guest_test_time_offset_ms, 7000, __ATOMIC_RELEASE);
        guest_rx(sf, frame(sf, GUEST_TYPE_POS, "", 0));
        check("sw-until-r-then-pos", guest_pos_ok() && !guest_software_cursor());
        // If software_until expires without 'R', a stray POS hello without 'U' must not flip to raw-pixel mode
        guest_rx(sf, frame(sf, GUEST_TYPE_SIZE, "U", 1));
        __atomic_fetch_add(&guest_test_time_offset_ms, 7000, __ATOMIC_RELEASE);
        check("sw-until-expired", !guest_pos_ok() && !guest_software_cursor());
        guest_rx(sf, frame(sf, GUEST_TYPE_POS, "", 0));
        check("sw-until-expired-waits-for-u", !guest_pos_ok() && !guest_software_cursor());
        guest_rx(sf, frame(sf, GUEST_TYPE_SIZE, "U", 1));
        check("sw-until-restored-by-u", guest_pos_ok() && guest_software_cursor());
        __atomic_store_n(&guest_test_time_offset_ms, 0, __ATOMIC_RELEASE);
        reset();
    }
    { // Periodic Windows POS hellos must not re-send GUEST_TYPE_SIZE and fight a user's chosen resolution:
      // send once on (re)connect/restore, then zero times on subsequent hellos until the next guest_native().
        reset();
        u8 hf[16], exp[32];
        int hn = frame(hf, GUEST_TYPE_POS, "", 0);
        int en = frame(exp, GUEST_TYPE_SIZE, "1600 900", 8);
        guest_native(1600, 900);
        guest_flush();
        check("size-before-connect-queued-on-hello", txn == 0);
        guest_rx(hf, hn);
        guest_flush();
        check("size-hello-first-sends-once", txn == en && !memcmp(tx, exp, en));
        txn = 0;
        for (int i = 0; i < 5; i++) {
            guest_rx(hf, hn);
            guest_flush();
        }
        check("size-hello-steady-no-churn", txn == 0);
        // After a restore/reset, the first hello sends the native size once again, then stops
        reset();
        guest_rx(hf, hn);
        guest_flush();
        check("size-hello-after-reset-once", txn == en && !memcmp(tx, exp, en));
        txn = 0;
        guest_rx(hf, hn);
        guest_flush();
        check("size-hello-after-reset-steady", txn == 0);
        reset();
    }
    free(big);
    if (fails) {
        fprintf(stderr, "GUEST FAIL %d/%d\n", fails, checks);
        return 1;
    }
    printf("GUEST OK %d checks\n", checks);
    return 0;
}
