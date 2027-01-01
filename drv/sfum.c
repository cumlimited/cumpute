// SPDX-License-Identifier: GPL-3.0-only
// Windows graphics driver for Superfast, the user's half: Direct3D 11's calls become a list of commands for the Mac (sfgpu.h). Windows loads
// this into every program that draws, and calls it from one thread at a time for each device.
#include <windows.h>
#include <d3d11.h>
typedef LONG NTSTATUS;
#include <d3dkmthk.h>
#include <d3d9types.h>
#include <d3dumddi.h>
#include <d3d10umddi.h>
#include <dxgiddi.h>
#include <stdarg.h>
#include "sfgpu.h"

int _fltused;
#pragma function(memcpy, memset, memcmp)
void *memcpy(void *d, const void *s, size_t n) {
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
void *memset(void *d, int v, size_t n) {
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(v) : "memory");
    return r;
}
static int differ(const void *a, const void *b, size_t n) { // n: a multiple of 8
    const sf64 *x = a, *y = b;
    for (n /= 8; n--; x++, y++)
        if (*x != *y)
            return 1;
    return 0;
}

typedef struct View View;
typedef struct Direct Direct;
typedef struct {
    sf32 id, batch, ref;       // ref: its place in the allocation list of that batch
    SfDesc d;
    int staging, dynamic, linear;
    D3D10DDI_HRTRESOURCE rt;
    D3DKMT_HANDLE alloc;       // 0: only the Mac knows it
    int opened;
    sf32 mapflags;
    unsigned char *mem, *sent; // a dynamic one: what the program writes to, and what the Mac has
    PVOID *ww;                 // a big dynamic buffer: Windows tells which pages were written (write watch), room for all; it has no `sent`
    Direct *dir;               // beside `ww`: memory that the Mac reads itself, see direct_map()
    int score;                 // how often in a row most of it was written at once; negative: not to be tried for so many rounds
    sf64 wrote;
    sf32 maps;          // since it was last started over: how often it was mapped, bytes sent of it
    sf64 size;
} Res;
struct View { sf32 id; Res *r; };
struct Direct {
    int n, cur;                // cur: the one that the program writes to now, -1: it writes to Res.mem
    sf32 rounds;
    struct { Res box; sf32 last; struct Dead *grave; } m[8]; // box: only what use() needs, and mem; last: the number the Mac will write behind the contents
};
typedef struct { sf32 id; } Obj;
typedef struct { sf32 id, kind, batch; Res *box; } Query;
typedef struct {
    D3DDDI_DEVICECALLBACKS cb;
    DXGI_DDI_BASE_CALLBACKS *dxgi;
    D3D10DDI_HRTDEVICE rt;
    D3D10DDI_HRTCORELAYER core;
    const D3D11DDI_CORELAYER_DEVICECALLBACKS *um;
    int d3d11;
    int unity; // see by_unity
    sf32 unread;               // bytes in memory that the Mac reads itself, in this batch
    HANDLE context, adapter;
    sf32 *buf, pos, max;       // in words
    D3DDDI_ALLOCATIONLIST *list;
    D3DDDI_PATCHLOCATIONLIST *patch;
    sf32 nlist, listmax, batch, nalloc;
    int fresh;                 // what is bound has not been listed in this batch
    sf32 *freeid, nfree, capfree, ids;
    View *srv[6][128], *rtv[8], *dsv, *uav[6][8];
    sf32 whole[2]; // for shader(): inputs that are unsigned or signed
    sf32 top[6];
    Res *so[4];
} Dev;
enum { REFS = 512, CHUNK = 64 << 10 };
#define DEV(h) ((Dev *)(h).pDrvPrivate)
#define R(h) ((Res *)(h).pDrvPrivate)
#define V(h) ((View *)(h).pDrvPrivate)
#define O(h) ((Obj *)(h).pDrvPrivate)
#define ID(h) ((h).pDrvPrivate ? *(sf32 *)(h).pDrvPrivate : 0)

/* At a multiple of 16: Direct3D promises it for what Map returns, programs write there with MOVAPS, and the heap of a
   32-bit program gives multiples of 8. The byte before the block says how far it was moved. */
static void *get(size_t n) {
    unsigned char *p = n > (size_t)-1 - 16 ? 0 : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n + 16);
    if (!p)
        return 0;
    unsigned k = 16 - ((UINT_PTR)p & 15);
    p[k - 1] = (unsigned char)k;
    return p + k;
}
static void put(void *p) { if (p) HeapFree(GetProcessHeap(), 0, (unsigned char *)p - ((unsigned char *)p)[-1]); }
#ifdef SAY
static void say(Dev *v, const char *f, ...) {
    char b[140], *p = b;
    va_list a;
    va_start(a, f);
    for (; *f && p < b + 120; f++)
        if (*f == '%') {
            unsigned x = va_arg(a, unsigned), dec = *++f == 'd', k = 0;
            if (*f == 's') { // four letters
                for (; x; x >>= 8)
                    *p++ = (char)x;
                continue;
            }
            char t[12];
            do
                t[k++] = "0123456789abcdef"[dec ? x % 10 : x & 15], x = dec ? x / 10 : x >> 4;
            while (x);
            while (k)
                *p++ = t[--k];
        } else
            *p++ = *f;
    *p = 0;
    D3DDDICB_ESCAPE e = {0};
    e.hDevice = v->rt.handle;
    e.pPrivateDriverData = b, e.PrivateDriverDataSize = (UINT)(p - b);
    v->cb.pfnEscapeCb(v->adapter, &e);
}
#else
#define say(...) ((void)0)
#endif
#if defined SAY && defined SF_WIN7 // before there is a device: to c:\sf\umd7.log, one line per call (%x only)
static void early(const char *f, unsigned x, unsigned y) {
    char b[120], *p = b;
    unsigned n = 0;
    for (; *f && p < b + 100; f++)
        if (*f == '%' && f[1] == 'x') {
            unsigned v = n++ ? y : x, k = 0;
            char t[12];
            do
                t[k++] = "0123456789abcdef"[v & 15], v >>= 4;
            while (v);
            while (k)
                *p++ = t[--k];
            f++;
        } else
            *p++ = *f;
    *p++ = '\r', *p++ = '\n';
    HANDLE h = CreateFileA("c:\\sf\\umd7.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS, 0, 0);
    DWORD w;
    if (h != INVALID_HANDLE_VALUE)
        WriteFile(h, b, (DWORD)(p - b), &w, 0), CloseHandle(h);
}
#else
#define early(...) ((void)0)
#endif

static void fail(Dev *v, HRESULT e) {
    if (e != DXGI_DDI_ERR_WASSTILLDRAWING)
        say(v, "sfum: error %x\n", e);
    early("sfum: error %x", (unsigned)e, 0);
    if (v->um) // not Direct3D 9, whose functions return it
        v->um->pfnSetErrorCb(v->core, e);
}

/* ---- the list of commands ---- */
#ifdef SAY
static Dev *last_dev;
static LONG CALLBACK fault(EXCEPTION_POINTERS *x) {
    MEMORY_BASIC_INFORMATION m;
#ifdef _WIN64
    UINT_PTR *s = (UINT_PTR *)x->ContextRecord->Rsp;
#else
    UINT_PTR *s = (UINT_PTR *)x->ContextRecord->Esp;
#endif
    UINT_PTR a = (UINT_PTR)x->ExceptionRecord->ExceptionAddress;
    UINT_PTR *top = (UINT_PTR *)((NT_TIB *)NtCurrentTeb())->StackBase;
    static LONG busy;
    char n[300];
    DWORD code = x->ExceptionRecord->ExceptionCode;
#if defined SF_VISTA && defined _WIN64
    if (code >> 28 != 0xc && code != EXCEPTION_BREAKPOINT)
#else
    if (code >> 28 != 0xc)
#endif
        return 0;
    if (!last_dev || InterlockedExchange(&busy, 1))
        return 0;
#if defined SF_VISTA && defined _WIN64
    if (code == EXCEPTION_BREAKPOINT) { // the compositor stops itself so when something it checks is wrong
        const CONTEXT *c = x->ContextRecord;
        say(last_dev, "sfum: break, ax %x cx %x dx %x bx %x", (sf32)c->Rax, (sf32)c->Rcx, (sf32)c->Rdx, (sf32)c->Rbx);
        say(last_dev, " si %x di %x bp %x 8 %x\n", (sf32)c->Rsi, (sf32)c->Rdi, (sf32)c->Rbp, (sf32)c->R8);
        for (int i = 0, k = 0; i < 400 && s + i < top && k < 12; i++) // errors on the stack
            for (int j = 0; j < 2; j++) {
                sf32 w = (sf32)(s[i] >> 32 * j);
                if (w >> 16 == 0x8876 || w >> 16 == 0x8007 || w >> 16 == 0x8000 || w >> 16 == 0x8898 || w >> 16 == 0xc000 || w >> 16 == 0xc01e)
                    say(last_dev, "sfum:   stack %x: %x\n", i * 8 + j * 4, w), k++;
            }
    }
#endif
    if (x->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        UINT_PTR addr = x->ExceptionRecord->ExceptionInformation[1];
#ifdef _WIN64
        UINT_PTR r = x->ContextRecord->R11;
        say(last_dev, "sfum: AV address high %x low %x, r11 high %x low %x, sub %x map %x\n", (sf32)(addr >> 32), (sf32)addr, (sf32)(r >> 32), (sf32)r, (sf32)x->ContextRecord->R8, (sf32)x->ContextRecord->R9);
#else
        say(last_dev, "sfum: AV address %x, ebx %x edi %x\n", addr, x->ContextRecord->Ebx, x->ContextRecord->Edi);
#endif
    }
    for (int i = -1, shown = 0; i < 400 && s + i < top && shown < 24; i++) {
        UINT_PTR p = i < 0 ? a : s[i];
        if (p < 0x10000 || !VirtualQuery((void *)p, &m, sizeof m) || m.Type != MEM_IMAGE || !(m.Protect & 0xf0))
            continue;
        DWORD k = GetModuleFileNameA((HMODULE)m.AllocationBase, n, 300), j = k;
        while (j && n[j - 1] != '\\')
            j--;
        sf32 c[4] = {0};
        for (DWORD q = 0; q < 16 && j + q < k; q++)
            ((char *)c)[q] = n[j + q];
        shown++;
        say(last_dev, i < 0 ? "sfum: fault %x in %s%s%s%s+%x\n" : "sfum:   %s%s%s%s+%x\n" + 0, i < 0 ? x->ExceptionRecord->ExceptionCode : c[0], i < 0 ? c[0] : c[1], i < 0 ? c[1] : c[2], i < 0 ? c[2] : c[3], i < 0 ? c[3] : (sf32)(p - (UINT_PTR)m.AllocationBase), (sf32)(p - (UINT_PTR)m.AllocationBase));
    }
    busy = 0;
    return 0;
}
#endif
static void submit(Dev *v) {
    if (!v->pos)
        return;
    D3DDDICB_RENDER a = {0};
    a.CommandLength = v->pos * 4;
    a.NumAllocations = v->nlist;
    a.hContext = v->context;
    HRESULT e = v->cb.pfnRenderCb(v->rt.handle, &a);
    if (e < 0) {
        say(v, "sfum: render %x, %d bytes, %d allocations\n", e, v->pos * 4, v->nlist);
        fail(v, e);
    } else {
        v->buf = a.pNewCommandBuffer, v->max = (a.NewCommandBufferSize - sizeof(SfHead) - REFS * sizeof(SfRef)) / 4;
        v->list = a.pNewAllocationList, v->listmax = a.NewAllocationListSize;
        v->patch = a.pNewPatchLocationList;
    }
    v->pos = v->nlist = 0, v->fresh = 1, v->unread = 0;
    v->batch++;
}
static void amortize(Dev *v) {
    // D3D11 defers object destruction until the driver triggers amortized processing.
    if (v->d3d11 && v->um && v->um->pfnPerformAmortizedProcessingCb)
        v->um->pfnPerformAmortizedProcessingCb(v->core);
}
static void flush(Dev *v) {
    if (!v->pos)
        return;
    submit(v);
    amortize(v);
}
static void room(Dev *v, sf32 words, sf32 refs) {
    if (v->pos + words > v->max || v->nlist + refs > v->listmax || v->nlist + refs > REFS) {
        flush(v);
        if (v->pos + words > v->max || v->nlist + refs > v->listmax || v->nlist + refs > REFS)
            submit(v);
    }
}
static sf32 use(Dev *v, Res *r, int write) { // after room()
    if (!r || !r->alloc)
        return ~0u;
    if (r->batch != v->batch) {
        r->batch = v->batch, r->ref = v->nlist++;
        v->list[r->ref].hAllocation = r->alloc;
        v->list[r->ref].Value = 0;
    }
    if (write)
        v->list[r->ref].WriteOperation = 1;
    return r->ref;
}
static sf32 *cmd(Dev *v, sf32 op, sf32 words) { // after room(); returns where the words after the first go
    sf32 *p = v->buf + v->pos;
    *p = SF_OP(op, words);
    v->pos += words;
    return p + 1;
}
static sf32 *simple(Dev *v, sf32 op, sf32 words) {
    room(v, words, 0);
    return cmd(v, op, words);
}
static sf32 new_id(Dev *v) { return v->nfree ? v->freeid[--v->nfree] : ++v->ids; }
static void drop_id(Dev *v, sf32 id) {
    if (!id)
        return;
    if (v->pos + 2 > v->max)
        submit(v);
    *cmd(v, SFC_DESTROY, 2) = id;
    if (v->nfree == v->capfree) {
        sf32 n = v->capfree ? v->capfree * 2 : 256, *p = get(n * 4);
        if (!p)
            return;
        memcpy(p, v->freeid, v->nfree * 4);
        put(v->freeid);
        v->freeid = p, v->capfree = n;
    }
    v->freeid[v->nfree++] = id;
}
static sf32 bits(float f) {
    union { float f; sf32 u; } x = {f};
    return x.u;
}

/* ---- contents ---- */
static void send_buffer(Dev *v, Res *r, sf32 at, sf32 n, const void *data, sf32 flags) {
    while (n) {
        // As much as the batch still holds: when a buffer starts over, the Mac copies what the first piece does not cover.
        sf32 left = v->pos + 12 < v->max ? (v->max - v->pos - 12) * 4 : 0;
        if (left < n && left < CHUNK)
            left = v->max > 12 + CHUNK / 4 ? (v->max - 12) * 4 : CHUNK;
        sf32 k = n > left ? left & ~255u : n, w = 12 + (k + 3) / 4;
        room(v, w, 1);
        use(v, r, 1);
        sf32 *p = cmd(v, SFC_UPDATE, w);
        p[0] = r->id, p[1] = 0, p[2] = flags, p[3] = at, p[4] = p[5] = 0, p[6] = k, p[7] = p[8] = 1, p[9] = p[10] = k;
        memcpy(p + 11, data, k);
        at += k, n -= k, data = (const char *)data + k;
        flags &= ~(SFU_DISCARD | SFU_FRESH);
    }
}
static void send_texture(Dev *v, Res *r, sf32 sub, sf32 x, sf32 y, sf32 z, sf32 w, sf32 h, sf32 d, const void *data, sf32 pitch, sf32 slice) {
    unsigned b, n = sf_bytes(r->d.format, &b);
    sf32 step = CHUNK / n * b; // the widest piece
    for (sf32 k = 0; k < d; k++)
        for (sf32 i = 0; i < w; i += step) {
            sf32 cw = w - i < step ? w - i : step, row = (cw + b - 1) / b * n, tight = (row + 3) & ~3u, most = 2 * CHUNK / tight * b;
            if (!most)
                most = b;
            for (sf32 j = 0; j < h; j += most) {
                sf32 ch = h - j < most ? h - j : most, rows = (ch + b - 1) / b, words = 12 + tight / 4 * rows;
                room(v, words, 1);
                use(v, r, 1);
                sf32 *p = cmd(v, SFC_UPDATE, words);
                p[0] = r->id, p[1] = sub, p[2] = 0, p[3] = x + i, p[4] = y + j, p[5] = z + k, p[6] = cw, p[7] = ch, p[8] = 1, p[9] = tight, p[10] = tight * rows;
                for (sf32 q = 0; q < rows; q++)
                    memcpy((char *)(p + 11) + q * tight, (const char *)data + (size_t)k * slice + (size_t)(j / b + q) * pitch + i / b * n, row);
            }
        }
}
static void scan(Dev *v, Res *r, sf32 i, sf32 n, sf32 *pflags) { // send what differs in [i, n)
    sf32 flags = *pflags;
    {
        while (i < n) {
            while (i + 256 <= n && !differ(r->mem + i, r->sent + i, 256))
                i += 256;
            if (i >= n)
                break;
            sf32 j = i, same = 0;
            while (j < n && same < 1024) {
                sf32 k = n - j < 256 ? n - j : 256;
                same = k == 256 && !differ(r->mem + j, r->sent + j, 256) ? same + 256 : 0;
                j += k;
            }
            sf32 len = j - same - i;
            send_buffer(v, r, i, len, r->mem + i, flags);
            memcpy(r->sent + i, r->mem + i, len);
            flags &= ~SFU_DISCARD;
            i = j;
        }
    }
    *pflags = flags;
}

/* ---- big dynamic buffers that the Mac reads itself ----
   Windows' write watch makes each page written fault once each time, and then the pages are copied into the batch. A program that
   fills most of such a buffer in one go, again and again, gets other memory instead, which Windows maps into the aperture: the
   batch only says that it is to be read (SFC_READ). There are several of them, since the Mac reads later than the program goes on.
   Which bytes were written is not known there: when it starts over all are read, and when the program adds to it the Mac compares all
   with what it has. So programs that write little for all that comparing stay with the watch. The score allows some small rounds
   between: an engine may fill a buffer four times in each frame and then start over for a few last vertices. */
#ifdef _WIN64
enum { DIRECT_MOST = 256 << 20 }; // of a process
#else
enum { DIRECT_MOST = 64 << 20 };
#endif
static LONG direct_all;
static int features;           // of the Mac app: SFX bits
static sf32 direct_end(const Res *r) { return ((sf32)r->size + 4095) & ~4095u; } // the number's place, on a page of its own
typedef struct Dead { struct Dead *next; void *p; sf32 size; } Dead; // one for each such memory, made with it
static Dead *dead;             // of the process: what Windows, and perhaps the Mac, still used when it was to go
static LONG dead_lock;
static void bury(Dead *x) { // x or 0; also tries the earlier ones again. VirtualFree fails for as long as Windows holds the pages.
    while (InterlockedExchange(&dead_lock, 1))
        Sleep(0);
    if (x)
        x->next = dead, dead = x;
    for (Dead **p = &dead; (x = *p);)
        if (VirtualFree(x->p, 0, MEM_RELEASE)) {
            *p = x->next;
            InterlockedExchangeAdd(&direct_all, -(LONG)x->size);
            put(x);
        } else
            p = &x->next;
    InterlockedExchange(&dead_lock, 0);
}
static int direct_seen(Res *r, int i) { // the Mac is through with it
    return (int)(*(volatile sf32 *)(r->dir->m[i].box.mem + direct_end(r)) - r->dir->m[i].last) >= 0;
}
// Another one. It is free once the Mac's first number is seen in it: that shows that both have the same memory.
static void direct_new(Dev *v, Res *r) {
    Direct *d = r->dir;
    sf32 all = direct_end(r) + 4096;
    if (!d) {
        if (!(d = r->dir = get(sizeof *d)))
            return;
        d->cur = -1;
    }
    if (d->n == sizeof d->m / sizeof *d->m || (d->n && d->m[d->n - 1].last == 1 && !direct_seen(r, d->n - 1)))
        return;
    if (dead)
        bury(0);
    if (InterlockedExchangeAdd(&direct_all, (LONG)all) + (sf64)all > DIRECT_MOST) {
        InterlockedExchangeAdd(&direct_all, -(LONG)all);
        return;
    }
    void *p = VirtualAlloc(0, all, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Dead *grave = p ? get(sizeof *grave) : 0;
    if (grave) {
        SfAlloc a = {0};
        D3DDDI_ALLOCATIONINFO i = {0};
        D3DDDICB_ALLOCATE c = {0};
        a.magic = SF_MAGIC, a.kind = SFK_LINEAR, a.flags = SFA_CPU | SFA_READ, a.d = r->d, a.d.width = all, a.size = all;
        i.pSystemMem = p, i.pPrivateDriverData = &a, i.PrivateDriverDataSize = sizeof a;
        c.NumAllocations = 1, c.pAllocationInfo = &i;
        HRESULT e = v->cb.pfnAllocateCb(v->rt.handle, &c);
        if (e >= 0) {
            Res *b = &d->m[d->n].box;
            b->alloc = i.hAllocation, b->mem = p, b->size = all, v->nalloc++;
            grave->p = p, grave->size = all, d->m[d->n].grave = grave;
            d->n++;
            room(v, 7, 1);
            sf32 ref = use(v, b, 1), *w = cmd(v, SFC_READ, 7);
            w[0] = r->id, w[1] = ref, w[2] = 0, w[3] = SFU_NOOVERWRITE, w[4] = direct_end(r), w[5] = d->m[d->n - 1].last = 1;
            return;
        }
        say(v, "sfum: direct memory %x, %d bytes\n", e, all);
        put(grave);
    }
    if (p)
        VirtualFree(p, 0, MEM_RELEASE);
    InterlockedExchangeAdd(&direct_all, -(LONG)all);
    r->score = -1000000; // Windows will not have it
}
static int direct_free(Dev *v, Res *r) { // one that the Mac is through with, or -1
    Direct *d = r->dir;
    for (int i = 0; d && i < d->n; i++)
        if (direct_seen(r, i))
            return i;
    direct_new(v, r);
    if (v->unread)
        flush(v); // so that there are some next time
    return -1;
}
static void direct_drop(Dev *v, Res *r) {
    Direct *d = r->dir;
    if (!d)
        return;
    for (int i = 0; i < d->n; i++)
        if (d->m[i].box.batch == v->batch)
            submit(v);
    for (int i = 0; i < d->n; i++) {
        D3DDDICB_DEALLOCATE a = {0};
        a.NumAllocations = 1, a.HandleList = &d->m[i].box.alloc;
        v->cb.pfnDeallocateCb(v->rt.handle, &a);
        v->nalloc--;
        bury(d->m[i].grave);
    }
    put(d);
    r->dir = 0;
}
static void direct_leave(Res *r, int sent) { // the program goes on in Res.mem, with what it wrote so far; sent: the Mac has that
    Direct *d = r->dir;
    memcpy(r->mem, d->m[d->cur].box.mem, (size_t)r->size);
    d->cur = -1;
    if (sent)
        ResetWriteWatch(r->mem, (SIZE_T)r->size);
}
static void direct_not(Res *r) { // something else writes to it: the Mac must not read all of it again over that
    if (r->dir && r->dir->cur >= 0)
        direct_leave(r, 1);
    r->score = -1000000;
}
static unsigned char *direct_map(Dev *v, Res *r, sf32 how) { // where the program is to write
    Direct *d = r->dir;
    if (!(how & SFU_DISCARD)) {
        r->maps++;
        if (d && d->cur >= 0 && (!(how & SFU_NOOVERWRITE) || r->maps > 32))
            direct_leave(r, 1), r->score = -64;
    } else {
        int was = d && d->cur >= 0;
        if (r->score < 0)
            r->score++;
        else if (!was) {
            if (r->wrote * 4 < r->size || r->wrote * 16 < r->maps * r->size)
                r->score = r->score > 2 ? r->score - 2 : 0;
            else if (r->score < 8)
                r->score++;
        }
        r->maps = 1, r->wrote = 0;
        if (d)
            d->cur = -1;
        // Now and then the watch again, to see that it still writes most of it.
        if (r->score >= 4 && !(d && ++d->rounds % 64 == 0)) {
            int i = direct_free(v, r);
            if (i >= 0)
                d = r->dir, d->cur = i;
        }
    }
    return d && d->cur >= 0 ? d->m[d->cur].box.mem : r->mem;
}
static int direct_send(Dev *v, Res *r, sf32 flags) { // 0: it wrote to Res.mem
    Direct *d = r->dir;
    if (!d || d->cur < 0)
        return 0;
    Res *b = &d->m[d->cur].box;
    room(v, 7, 1);
    sf32 ref = use(v, b, 1), *p = cmd(v, SFC_READ, 7);
    p[0] = r->id, p[1] = ref, p[2] = (sf32)r->size, p[3] = flags & SFU_DISCARD ? flags | SFU_FRESH : flags, p[4] = direct_end(r), p[5] = ++d->m[d->cur].last;
    v->unread += flags & SFU_DISCARD ? (sf32)r->size : (sf32)r->size / 8;
    if (v->unread >= 4 << 20) // the Mac should not wait for all of the frame
        flush(v);
    return 1;
}
static void free_mem(Res *r) {
    if (r->ww)
        VirtualFree(r->mem, 0, MEM_RELEASE), put(r->ww), r->ww = 0;
    else
        put(r->mem);
    put(r->sent);
}
static void send_changes(Dev *v, Res *r, sf32 sub, sf32 flags) { // of a dynamic resource
    if (r->d.dim == 1) {
        sf32 n = (sf32)r->size;
        ULONG_PTR cnt = (ULONG_PTR)(r->size / 4096 + 2);
        ULONG g = 4096;
        if (r->ww && !GetWriteWatch(WRITE_WATCH_FLAG_RESET, r->mem, (SIZE_T)r->size, r->ww, &cnt, &g)) {
            if (flags & SFU_DISCARD)
                flags |= SFU_FRESH;
            // Only the pages written, whole and uncompared: games fill megabytes each frame, and another copy to compare with costs more.
            for (ULONG_PTR k = 0; k < cnt;) {
                UINT_PTR a = (UINT_PTR)r->ww[k] - (UINT_PTR)r->mem, b = a + g;
                while (++k < cnt && (UINT_PTR)r->ww[k] - (UINT_PTR)r->mem == b)
                    b += g;
                send_buffer(v, r, (sf32)a, (b < n ? (sf32)b : n) - (sf32)a, r->mem + a, flags);
                r->wrote += (b < n ? (sf32)b : n) - (sf32)a;
                flags &= ~(SFU_DISCARD | SFU_FRESH);
            }
            return;
        }
        if (!r->sent) {
            send_buffer(v, r, 0, n, r->mem, flags & ~SFU_NOOVERWRITE);
            return;
        }
        scan(v, r, 0, n, &flags);
        return;
    }
    unsigned pitch, slice, b, m = sub % r->d.mips, w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), d = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
    sf64 at = sf_layout(&r->d, sub, &pitch, &slice);
    if (!r->sent) {
        send_texture(v, r, sub, 0, 0, 0, w, h, d, r->mem + at, pitch, slice);
        return;
    }
    sf_bytes(r->d.format, &b);
    for (sf32 z = 0; z < d; z++) {
        unsigned char *p = r->mem + at + (sf64)z * slice, *q = r->sent + at + (sf64)z * slice;
        sf32 rows = slice / pitch, lo = 0, hi = rows;
        while (lo < hi && !differ(p + lo * pitch, q + lo * pitch, pitch))
            lo++;
        while (hi > lo && !differ(p + (hi - 1) * pitch, q + (hi - 1) * pitch, pitch))
            hi--;
        if (lo == hi)
            continue;
        sf32 y1 = hi * b > h ? h : hi * b;
        send_texture(v, r, sub, 0, lo * b, z, w, y1 - lo * b, 1, p + lo * pitch, pitch, slice);
        memcpy(q + lo * pitch, p + lo * pitch, (size_t)(hi - lo) * pitch);
    }
}

/* ---- resources ---- */
static sf64 total(const SfDesc *d) { // of all subresources
    unsigned p, s;
    return d->dim == 1 ? d->width : sf_layout(d, d->mips * d->array, &p, &s);
}
static int allocate(Dev *v, Res *r, int linear, const DXGI_DDI_PRIMARY_DESC *primary, int shared) {
    SfAlloc a = {0};
    D3DDDI_ALLOCATIONINFO i = {0};
    D3DDDICB_ALLOCATE c = {0};
    unsigned p = 0, s;
    a.magic = SF_MAGIC, a.kind = linear ? SFK_LINEAR : SFK_TEXTURE, a.d = r->d;
    a.flags = (primary ? SFA_PRIMARY : 0) | (shared ? SFA_SHARED : 0) | (linear ? SFA_CPU : 0);
    if (r->d.dim != 1)
        sf_layout(&r->d, 0, &p, &s);
    a.pitch = p, a.size = total(&r->d);
    i.pPrivateDriverData = &a, i.PrivateDriverDataSize = sizeof a;
    if (primary)
        i.Flags.Primary = 1, i.VidPnSourceId = primary->VidPnSourceId;
    c.hResource = r->rt.handle;
    c.NumAllocations = 1, c.pAllocationInfo = &i;
    HRESULT e = v->cb.pfnAllocateCb(v->rt.handle, &c);
    if (e < 0) {
        say(v, "sfum: allocation %x, %dx%d format %d\n", e, r->d.width, r->d.height, r->d.format);
        return 0;
    }
    r->alloc = i.hAllocation, r->linear = linear;
    early("sfum: allocate flags %x source %x", a.flags | r->d.width << 8, primary ? primary->VidPnSourceId | primary->DriverFlags << 8 : 0xff);
    v->nalloc++;
    return 1;
}
static void announce(Dev *v, Res *r) {
    r->id = new_id(v);
    room(v, 14, 1);
    sf32 ref = use(v, r, 0), *p = cmd(v, SFC_RESOURCE, 14);
    p[0] = r->id, p[1] = ref;
    memcpy(p + 2, &r->d, sizeof r->d);
}
static int texture_format(UINT f) { // formats with storage in render.m
    return (f >= 1 && f <= 4) || (f >= 9 && f <= 65) || f == 67 || (f >= 70 && f <= 99 && f != 89) || f == 115;
}
static int can_store(const SfDesc *d) {
    if (d->dim == 1)
        return d->width && d->width <= (1u << 30);
    if (d->dim < 2 || d->dim > 5 || !texture_format(d->format) || !d->width || !d->height || d->width > 16384 || d->height > 16384)
        return 0;
    unsigned b, n = sf_bytes(d->format, &b);
    sf64 pitch = SF_ALIGN_PITCH((d->width + b - 1) / b * n);
    return pitch * ((d->height + b - 1) / b) <= 0xffffffffull;
}
static SIZE_T APIENTRY size_resource(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATERESOURCE *a) { return sizeof(Res); }
static void APIENTRY create_resource(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATERESOURCE *a, D3D10DDI_HRESOURCE hr, D3D10DDI_HRTRESOURCE rt) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    memset(r, 0, sizeof *r);
    r->rt = rt;
    SfDesc *d = &r->d;
    d->dim = a->ResourceDimension, d->format = a->Format;
    d->width = a->pMipInfoList[0].TexelWidth, d->height = a->pMipInfoList[0].TexelHeight, d->depth = a->pMipInfoList[0].TexelDepth;
    if (d->dim == D3D11DDIRESOURCE_BUFFEREX)
        d->dim = D3D10DDIRESOURCE_BUFFER;
    if (d->dim <= D3D10DDIRESOURCE_TEXTURE1D)
        d->height = 1;
    if (d->dim != D3D10DDIRESOURCE_TEXTURE3D)
        d->depth = 1;
    d->mips = a->MipLevels ? a->MipLevels : 1, d->array = a->ArraySize ? a->ArraySize : 1, d->samples = a->SampleDesc.Count;
    d->bind = (a->BindFlags & 0x7f) | (a->BindFlags & D3D11_DDI_BIND_UNORDERED_ACCESS ? 0x80 : 0), d->misc = a->MiscFlags, d->stride = a->ByteStride;
    r->staging = a->Usage == D3D10_DDI_USAGE_STAGING, r->dynamic = a->Usage == D3D10_DDI_USAGE_DYNAMIC;
    say(v, "sfum: resource dim %d %dx%d format %d bind %x misc %x usage %d\n", d->dim, d->width, d->height, d->format, a->BindFlags, a->MiscFlags, a->Usage);
    int shared = (a->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) != 0;
    if (d->dim == 1)
        d->mips = d->array = d->samples = 1;
    if (!can_store(d)) {
        say(v, "sfum: no storage dim %d %dx%d format %d samples %d\n", d->dim, d->width, d->height, d->format, d->samples);
        fail(v, E_OUTOFMEMORY);
        return;
    }
    r->size = total(d);
    if (r->dynamic && d->dim == 1 && r->size >= 65536 && r->size < ((sf64)1 << 31)) { // comparing all of it after each write costs a core
        r->mem = VirtualAlloc(0, (SIZE_T)r->size + 264, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (r->mem && !(r->ww = get(((SIZE_T)r->size / 4096 + 2) * sizeof(PVOID))))
            VirtualFree(r->mem, 0, MEM_RELEASE), r->mem = 0;
    }
    if (r->dynamic) {
        if (r->size > (size_t)-1 - 264 || (!r->mem && !(r->mem = get((size_t)r->size + 264)))) {
            fail(v, E_OUTOFMEMORY);
            return;
        }
        if (!r->ww && (d->dim != 1 || r->size > 2048))
            r->sent = get((size_t)r->size + 264); // optional, upload everything without it
    }
    early("sfum: create resource bind %x primary %x", a->BindFlags, a->pPrimaryDesc ? 1 | a->pPrimaryDesc->Flags << 4 : 0);
    if (r->staging || shared || a->pPrimaryDesc || a->BindFlags & D3D10_DDI_BIND_PRESENT) {
        if (!allocate(v, r, r->staging, a->pPrimaryDesc, shared)) {
            free_mem(r), r->mem = r->sent = 0;
            fail(v, E_OUTOFMEMORY);
            return;
        }
    }
    announce(v, r);
    if (!a->pInitialDataUP)
        return;
    if (d->dim == 1) {
        send_buffer(v, r, 0, d->width, a->pInitialDataUP[0].pSysMem, 0);
        if (r->mem)
            memcpy(r->mem, a->pInitialDataUP[0].pSysMem, d->width);
        if (r->ww)
            ResetWriteWatch(r->mem, (SIZE_T)r->size); // the Mac has these
        if (r->sent)
            memcpy(r->sent, r->mem, d->width);
        return;
    }
    for (sf32 i = 0; i < d->mips * d->array; i++) {
        const D3D10_DDIARG_SUBRESOURCE_UP *s = &a->pInitialDataUP[i];
        sf32 m = i % d->mips;
        send_texture(v, r, i, 0, 0, 0, sf_mip(d->width, m), sf_mip(d->height, m), d->dim == 4 ? sf_mip(d->depth, m) : 1, s->pSysMem, s->SysMemPitch, s->SysMemSlicePitch);
        if (r->mem) {
            unsigned p, q, b, n = sf_bytes(d->format, &b);
            sf64 at = sf_layout(d, i, &p, &q);
            sf32 depth = d->dim == 4 ? sf_mip(d->depth, m) : 1;
            for (sf32 z = 0; z < depth; z++)
                for (sf32 y = 0; y < q / p; y++) {
                    sf64 o = at + (sf64)z * q + y * p;
                    memcpy(r->mem + o, (const char *)s->pSysMem + (size_t)z * s->SysMemSlicePitch + (size_t)y * s->SysMemPitch, (sf_mip(d->width, m) + b - 1) / b * n);
                    if (r->sent)
                        memcpy(r->sent + o, r->mem + o, p);
                }
        }
    }
}
static SIZE_T APIENTRY size_opened(D3D10DDI_HDEVICE h, const D3D10DDIARG_OPENRESOURCE *a) { return sizeof(Res); }
static void APIENTRY open_resource(D3D10DDI_HDEVICE h, const D3D10DDIARG_OPENRESOURCE *a, D3D10DDI_HRESOURCE hr, D3D10DDI_HRTRESOURCE rt) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    memset(r, 0, sizeof *r);
    const SfAlloc *s = a->NumAllocations ? a->pOpenAllocationInfo[0].pPrivateDriverData : 0;
    if (!s || a->pOpenAllocationInfo[0].PrivateDriverDataSize < sizeof *s || s->magic != SF_MAGIC) {
        say(v, "sfum: cannot open a resource of %d allocations\n", a->NumAllocations);
        fail(v, E_OUTOFMEMORY);
        return;
    }
    r->rt = rt, r->d = s->d, r->alloc = a->pOpenAllocationInfo[0].hAllocation, r->opened = 1, r->linear = s->kind == SFK_LINEAR;
    r->size = total(&r->d);
    v->nalloc++;
    say(v, "sfum: opened allocation %d, %dx%d format %d\n", s->id, r->d.width, r->d.height, r->d.format);
    announce(v, r);
}
static void APIENTRY destroy_resource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hr) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    for (int i = 0; i < 4; i++) if (v->so[i] == r) v->so[i] = 0;
    drop_id(v, r->id);
    if (r->alloc) {
        if (r->batch == v->batch)
            submit(v);
        if (!r->opened) {
            D3DDDICB_DEALLOCATE a = {0};
            a.hResource = r->rt.handle;
            if (!r->rt.handle)
                a.NumAllocations = 1, a.HandleList = &r->alloc;
            v->cb.pfnDeallocateCb(v->rt.handle, &a);
        }
        v->nalloc--;
    }
    direct_drop(v, r);
    free_mem(r);
    memset(r, 0, sizeof *r);
}
static void unlock(Dev *v, Res *r) {
    D3DDDICB_UNLOCK a = {0};
    a.NumAllocations = 1, a.phAllocations = &r->alloc;
    v->cb.pfnUnlockCb(v->rt.handle, &a);
}
static HRESULT lock(Dev *v, Res *r, D3DDDICB_LOCKFLAGS f, void **p) {
    D3DDDICB_LOCK a = {0};
    if (r->batch == v->batch)
        flush(v);
    a.hAllocation = r->alloc, a.Flags = f;
    HRESULT e = v->cb.pfnLockCb(v->rt.handle, &a);
    *p = a.pData;
    if (SUCCEEDED(e) && !a.pData) {
        unlock(v, r);
        return E_OUTOFMEMORY;
    }
    if (e == D3DDDIERR_OUTOFVIDEOMEMORY)
        return E_OUTOFMEMORY;
    return e;
}
static HRESULT map_error(HRESULT e) {
    return e == D3DDDIERR_WASSTILLDRAWING || e == DXGI_ERROR_WAS_STILL_DRAWING ? DXGI_DDI_ERR_WASSTILLDRAWING : e;
}
static void APIENTRY map(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hr, UINT sub, D3D10_DDI_MAP how, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *m) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    unsigned p = (unsigned)r->size, s = p;
    sf64 at = r->d.dim == 1 ? 0 : sf_layout(&r->d, sub, &p, &s);
    unsigned char *b = r->mem;
    memset(m, 0, sizeof *m);
    if (r->dynamic) {
        if (!b) {
            fail(v, E_OUTOFMEMORY);
            return;
        }
        r->mapflags = 0;
        if (how == D3D10_DDI_MAP_WRITE_DISCARD)
            r->mapflags = SFU_DISCARD;
        else if (how == D3D10_DDI_MAP_WRITE_NOOVERWRITE)
            r->mapflags = SFU_NOOVERWRITE;
        if (r->ww && features & SFX_READ && r->size <= 32 << 20 && !(r->size & 3))
            b = direct_map(v, r, r->mapflags);
    } else if (r->alloc && r->linear) {
        D3DDDICB_LOCKFLAGS f = {0};
        f.ReadOnly = how == D3D10_DDI_MAP_READ, f.WriteOnly = how == D3D10_DDI_MAP_WRITE;
        f.DonotWait = (flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) != 0;
        f.LockEntire = 1;
        HRESULT e = lock(v, r, f, (void **)&b);
        if (e < 0) {
            fail(v, map_error(e));
            return;
        }
    } else {
        fail(v, E_INVALIDARG);
        return;
    }
    m->pData = b + at, m->RowPitch = p, m->DepthPitch = s;
}
static void APIENTRY unmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hr, UINT sub) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    if (r->dynamic) {
        if (!direct_send(v, r, r->mapflags))
            send_changes(v, r, sub, r->mapflags);
    }
    else if (r->alloc)
        unlock(v, r);
}
static BOOL APIENTRY is_busy(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hr) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    D3DDDICB_LOCKFLAGS f = {0};
    void *p;
    if (!r->alloc)
        return FALSE;
    if (r->batch == v->batch)
        return TRUE;
    f.DonotWait = f.LockEntire = 1;
    if (lock(v, r, f, &p) < 0)
        return TRUE;
    unlock(v, r);
    return FALSE;
}
static void APIENTRY update_up(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hr, UINT sub, const D3D10_DDI_BOX *b, const void *data, UINT pitch, UINT slice) {
    Dev *v = DEV(h);
    Res *r = R(hr);
    if (b && (b->right <= b->left || b->bottom <= b->top || b->back <= b->front))
        return;
    if (r->d.dim == 1) {
        sf32 x = b ? b->left : 0, n = b ? b->right - b->left : r->d.width;
        direct_not(r);
        send_buffer(v, r, x, n, data, 0);
        return;
    }
    sf32 m = sub % r->d.mips;
    if (b)
        send_texture(v, r, sub, b->left, b->top, b->front, b->right - b->left, b->bottom - b->top, b->back - b->front, data, pitch, slice);
    else
        send_texture(v, r, sub, 0, 0, 0, sf_mip(r->d.width, m), sf_mip(r->d.height, m), r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1, data, pitch, slice);
}
static void APIENTRY copy_region(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE hd, UINT ds, UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE hs, UINT ss, const D3D10_DDI_BOX *b) {
    Dev *v = DEV(h);
    if (b && (b->right <= b->left || b->bottom <= b->top || b->back <= b->front))
        return;
    room(v, 14, 2);
    direct_not(R(hd));
    use(v, R(hd), 1), use(v, R(hs), 0);
    sf32 *p = cmd(v, SFC_COPY, 14);
    p[0] = ID(hd), p[1] = ds, p[2] = x, p[3] = y, p[4] = z, p[5] = ID(hs), p[6] = ss;
    p[7] = b ? b->left : 0, p[8] = b ? b->top : 0, p[9] = b ? b->front : 0;
    p[10] = b ? b->right - b->left : 0, p[11] = b ? b->bottom - b->top : 0, p[12] = b ? b->back - b->front : 0;
}
static void APIENTRY copy_resource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE d, D3D10DDI_HRESOURCE s) {
    Dev *v = DEV(h);
    room(v, 3, 2);
    direct_not(R(d));
    use(v, R(d), 1), use(v, R(s), 0);
    sf32 *p = cmd(v, SFC_COPY_ALL, 3);
    p[0] = ID(d), p[1] = ID(s);
}
static void APIENTRY resolve(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE d, UINT ds, D3D10DDI_HRESOURCE s, UINT ss, DXGI_FORMAT f) {
    Dev *v = DEV(h);
    room(v, 6, 2);
    use(v, R(d), 1), use(v, R(s), 0);
    sf32 *p = cmd(v, SFC_RESOLVE, 6);
    p[0] = ID(d), p[1] = ds, p[2] = ID(s), p[3] = ss, p[4] = f;
}
static void APIENTRY hazard(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r) {}
static void APIENTRY view_hazard(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW s, D3D10DDI_HRESOURCE r) {}
static void APIENTRY min_lod(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, FLOAT f) {}

/* ---- views ---- */
static void view(Dev *v, View *o, Res *r, sf32 kind, sf32 format, sf32 dim, sf32 mip, sf32 mips, sf32 layer, sf32 layers, sf32 flags) {
    o->r = r, o->id = new_id(v);
    sf32 *p = simple(v, SFC_VIEW, 11);
    p[0] = o->id, p[1] = r->id, p[2] = kind, p[3] = format, p[4] = dim, p[5] = mip, p[6] = mips, p[7] = layer, p[8] = layers, p[9] = flags;
}
static SIZE_T APIENTRY size_srv(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *a) { return sizeof(View); }
static void APIENTRY create_srv(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *a, D3D10DDI_HSHADERRESOURCEVIEW o, D3D10DDI_HRTSHADERRESOURCEVIEW rt) {
    Res *r = R(a->hDrvResource);
    switch ((int)a->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER: view(DEV(h), V(o), r, SFV_SRV, a->Format, 1, a->Buffer.FirstElement, a->Buffer.NumElements, 0, 1, 0); break;
    case D3D11DDIRESOURCE_BUFFEREX: view(DEV(h), V(o), r, SFV_SRV, a->Format, 1, a->BufferEx.FirstElement, a->BufferEx.NumElements, 0, 1, a->BufferEx.Flags & 1); break;
    case D3D10DDIRESOURCE_TEXTURE1D: view(DEV(h), V(o), r, SFV_SRV, a->Format, 2, a->Tex1D.MostDetailedMip, a->Tex1D.MipLevels, a->Tex1D.FirstArraySlice, a->Tex1D.ArraySize, 0); break;
    case D3D10DDIRESOURCE_TEXTURE2D: view(DEV(h), V(o), r, SFV_SRV, a->Format, 3, a->Tex2D.MostDetailedMip, a->Tex2D.MipLevels, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize, 0); break;
    case D3D10DDIRESOURCE_TEXTURE3D: view(DEV(h), V(o), r, SFV_SRV, a->Format, 4, a->Tex3D.MostDetailedMip, a->Tex3D.MipLevels, 0, 1, 0); break;
    case D3D10DDIRESOURCE_TEXTURECUBE: view(DEV(h), V(o), r, SFV_SRV, a->Format, 5, a->TexCube.MostDetailedMip, a->TexCube.MipLevels, a->TexCube.First2DArrayFace, a->TexCube.NumCubes * 6, 0); break;
    default: memset(V(o), 0, sizeof(View)); fail(DEV(h), E_OUTOFMEMORY); break;
    }
}
static SIZE_T APIENTRY size_rtv(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERENDERTARGETVIEW *a) { return sizeof(View); }
static void APIENTRY create_rtv(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERENDERTARGETVIEW *a, D3D10DDI_HRENDERTARGETVIEW o, D3D10DDI_HRTRENDERTARGETVIEW rt) {
    Res *r = R(a->hDrvResource);
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER)
        view(DEV(h), V(o), r, SFV_RTV, a->Format, 1, a->Buffer.FirstElement, a->Buffer.NumElements, 0, 1, 0);
    else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D)
        view(DEV(h), V(o), r, SFV_RTV, a->Format, 4, a->Tex3D.MipSlice, 1, a->Tex3D.FirstW, a->Tex3D.WSize, 0);
    else // the others are laid out alike
        view(DEV(h), V(o), r, SFV_RTV, a->Format, a->ResourceDimension, a->Tex2D.MipSlice, 1, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize, 0);
}
static SIZE_T APIENTRY size_dsv(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *a) { return sizeof(View); }
static void APIENTRY create_dsv(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *a, D3D10DDI_HDEPTHSTENCILVIEW o, D3D10DDI_HRTDEPTHSTENCILVIEW rt) {
    view(DEV(h), V(o), R(a->hDrvResource), SFV_DSV, a->Format, a->ResourceDimension, a->Tex2D.MipSlice, 1, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize, 0);
}
static SIZE_T APIENTRY size_uav(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *a) { return sizeof(View); }
static void APIENTRY create_uav(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *a, D3D11DDI_HUNORDEREDACCESSVIEW o, D3D11DDI_HRTUNORDEREDACCESSVIEW rt) {
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER || a->ResourceDimension == D3D11DDIRESOURCE_BUFFEREX)
        view(DEV(h), V(o), R(a->hDrvResource), SFV_UAV, a->Format, 1, a->Buffer.FirstElement, a->Buffer.NumElements, 0, 1, a->Buffer.Flags & 1);
    else
        view(DEV(h), V(o), R(a->hDrvResource), SFV_UAV, a->Format, a->ResourceDimension, a->Tex2D.MipSlice, 1, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize, 0);
}
static void unbind(Dev *v, View *o) {
    for (int s = 0; s < 6; s++) {
        for (sf32 i = 0; i < v->top[s]; i++)
            if (v->srv[s][i] == o)
                v->srv[s][i] = 0;
        for (int i = 0; i < 8; i++)
            if (v->uav[s][i] == o)
                v->uav[s][i] = 0;
    }
    for (int i = 0; i < 8; i++)
        if (v->rtv[i] == o)
            v->rtv[i] = 0;
    if (v->dsv == o)
        v->dsv = 0;
}
#define DESTROY_VIEW(NAME, TYPE) static void APIENTRY NAME(D3D10DDI_HDEVICE h, TYPE o) { unbind(DEV(h), V(o)), drop_id(DEV(h), ID(o)); }
DESTROY_VIEW(destroy_srv, D3D10DDI_HSHADERRESOURCEVIEW)
DESTROY_VIEW(destroy_rtv, D3D10DDI_HRENDERTARGETVIEW)
DESTROY_VIEW(destroy_dsv, D3D10DDI_HDEPTHSTENCILVIEW)
DESTROY_VIEW(destroy_uav, D3D11DDI_HUNORDEREDACCESSVIEW)

/* ---- shaders and states ---- */
static void shader(Dev *v, Obj *o, sf32 stage, const UINT *code) {
    o->id = new_id(v);
    sf32 n = code[1] * 4;
    for (sf32 at = 0; at < n;) {
        sf32 k = n - at > CHUNK ? CHUNK : n - at, *p = simple(v, SFC_BLOB, 3 + k / 4);
        p[0] = at, p[1] = n;
        memcpy(p + 2, (const char *)code + at, k);
        at += k;
    }
    sf32 *p = simple(v, SFC_SHADER, 7);
    p[0] = o->id, p[1] = stage, p[2] = 0, p[3] = code[1], p[4] = v->whole[0], p[5] = v->whole[1];
}
static SIZE_T APIENTRY size_shader(D3D10DDI_HDEVICE h, const UINT *c, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { return sizeof(Obj); }
static void APIENTRY create_vs(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { shader(DEV(h), O(o), 1, c); }
static void APIENTRY create_ps(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { shader(DEV(h), O(o), 0, c); }
static void APIENTRY create_gs(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { shader(DEV(h), O(o), 2, c); }
static void APIENTRY create_cs(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt) { shader(DEV(h), O(o), 5, c); }
static SIZE_T APIENTRY size_so(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { return sizeof(Obj); }
static void APIENTRY create_so(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) {
    Dev *v = DEV(h);
    if (a->NumEntries > 128 || a->NumStrides > 4) { O(o)->id = 0; fail(v, E_INVALIDARG); return; }
    int gs = a->pShaderCode && (a->pShaderCode[0] >> 16) == 2;
    if (gs)
        shader(v, O(o), 2, a->pShaderCode);
    else
        O(o)->id = new_id(v);
    sf32 *p = simple(v, SFC_SO_DECL, 9 + 4*a->NumEntries);
    *p++ = ID(o), *p++ = gs, *p++ = a->RasterizedStream;
    for (UINT i = 0; i < 4; i++) *p++ = i < a->NumStrides ? a->BufferStridesInBytes[i] : 0;
    *p++ = a->NumEntries;
    for (UINT i = 0; i < a->NumEntries; i++) {
        const D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *e = a->pOutputStreamDecl + i;
        *p++ = e->Stream, *p++ = e->OutputSlot, *p++ = e->RegisterIndex, *p++ = e->RegisterMask;
    }
}
static SIZE_T APIENTRY size_tess(D3D10DDI_HDEVICE h, const UINT *c, const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *s) { return sizeof(Obj); }
static void APIENTRY create_hs(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *s) { shader(DEV(h), O(o), 3, c); }
static void APIENTRY create_ds(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D11DDIARG_TESSELLATION_IO_SIGNATURES *s) { shader(DEV(h), O(o), 4, c); }
#define DESTROY(NAME, TYPE) static void APIENTRY NAME(D3D10DDI_HDEVICE h, TYPE o) { drop_id(DEV(h), ID(o)); }
DESTROY(destroy_shader, D3D10DDI_HSHADER)
DESTROY(destroy_layout, D3D10DDI_HELEMENTLAYOUT)
DESTROY(destroy_blend, D3D10DDI_HBLENDSTATE)
DESTROY(destroy_depth, D3D10DDI_HDEPTHSTENCILSTATE)
DESTROY(destroy_raster, D3D10DDI_HRASTERIZERSTATE)
DESTROY(destroy_sampler, D3D10DDI_HSAMPLER)
static SIZE_T APIENTRY size_layout(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEELEMENTLAYOUT *a) { return sizeof(Obj); }
static void APIENTRY create_layout(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEELEMENTLAYOUT *a, D3D10DDI_HELEMENTLAYOUT o, D3D10DDI_HRTELEMENTLAYOUT rt) {
    Dev *v = DEV(h);
    sf32 n = a->NumElements, *p = simple(v, SFC_LAYOUT, 3 + n * 6);
    *p++ = O(o)->id = new_id(v), *p++ = n;
    for (sf32 i = 0; i < n; i++) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC *e = &a->pVertexElements[i];
        *p++ = e->InputRegister, *p++ = e->InputSlot, *p++ = e->AlignedByteOffset, *p++ = e->Format, *p++ = e->InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA, *p++ = e->InstanceDataStepRate;
    }
}
static SIZE_T APIENTRY size_blend(D3D10DDI_HDEVICE h, const D3D10_1_DDI_BLEND_DESC *a) { return sizeof(Obj); }
static void APIENTRY create_blend(D3D10DDI_HDEVICE h, const D3D10_1_DDI_BLEND_DESC *a, D3D10DDI_HBLENDSTATE o, D3D10DDI_HRTBLENDSTATE rt) {
    Dev *v = DEV(h);
    sf32 *p = simple(v, SFC_BLEND, 4 + 64);
    *p++ = O(o)->id = new_id(v), *p++ = a->AlphaToCoverageEnable, *p++ = a->IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D10_DDI_RENDER_TARGET_BLEND_DESC1 *b = &a->RenderTarget[i];
        *p++ = b->BlendEnable, *p++ = b->SrcBlend, *p++ = b->DestBlend, *p++ = b->BlendOp, *p++ = b->SrcBlendAlpha, *p++ = b->DestBlendAlpha, *p++ = b->BlendOpAlpha, *p++ = b->RenderTargetWriteMask;
    }
}
static SIZE_T APIENTRY size_depth(D3D10DDI_HDEVICE h, const D3D10_DDI_DEPTH_STENCIL_DESC *a) { return sizeof(Obj); }
static void APIENTRY create_depth(D3D10DDI_HDEVICE h, const D3D10_DDI_DEPTH_STENCIL_DESC *a, D3D10DDI_HDEPTHSTENCILSTATE o, D3D10DDI_HRTDEPTHSTENCILSTATE rt) {
    Dev *v = DEV(h);
    sf32 *p = simple(v, SFC_DEPTH, 16);
    *p++ = O(o)->id = new_id(v), *p++ = a->DepthEnable, *p++ = a->DepthWriteMask, *p++ = a->DepthFunc, *p++ = a->StencilEnable, *p++ = a->StencilReadMask, *p++ = a->StencilWriteMask;
    for (int i = 0; i < 2; i++) {
        const D3D10_DDI_DEPTH_STENCILOP_DESC *f = i ? &a->BackFace : &a->FrontFace;
        *p++ = f->StencilFailOp, *p++ = f->StencilDepthFailOp, *p++ = f->StencilPassOp, *p++ = f->StencilFunc;
    }
}
static SIZE_T APIENTRY size_raster(D3D10DDI_HDEVICE h, const D3D10_DDI_RASTERIZER_DESC *a) { return sizeof(Obj); }
static void APIENTRY create_raster(D3D10DDI_HDEVICE h, const D3D10_DDI_RASTERIZER_DESC *a, D3D10DDI_HRASTERIZERSTATE o, D3D10DDI_HRTRASTERIZERSTATE rt) {
    Dev *v = DEV(h);
    sf32 *p = simple(v, SFC_RASTER, 11);
    p[0] = O(o)->id = new_id(v), p[1] = a->FillMode, p[2] = a->CullMode, p[3] = a->FrontCounterClockwise, p[4] = a->DepthBias, p[5] = bits(a->DepthBiasClamp), p[6] = bits(a->SlopeScaledDepthBias);
    p[7] = a->DepthClipEnable, p[8] = a->ScissorEnable, p[9] = a->MultisampleEnable;
}
static SIZE_T APIENTRY size_sampler(D3D10DDI_HDEVICE h, const D3D10_DDI_SAMPLER_DESC *a) { return sizeof(Obj); }
static void APIENTRY create_sampler(D3D10DDI_HDEVICE h, const D3D10_DDI_SAMPLER_DESC *a, D3D10DDI_HSAMPLER o, D3D10DDI_HRTSAMPLER rt) {
    Dev *v = DEV(h);
    sf32 *p = simple(v, SFC_SAMPLER, 15);
    p[0] = O(o)->id = new_id(v), p[1] = a->Filter, p[2] = a->AddressU, p[3] = a->AddressV, p[4] = a->AddressW, p[5] = bits(a->MipLODBias), p[6] = a->MaxAnisotropy, p[7] = a->ComparisonFunc;
    for (int i = 0; i < 4; i++)
        p[8 + i] = bits(a->BorderColor[i]);
    p[12] = bits(a->MinLOD), p[13] = bits(a->MaxLOD);
}

/* ---- setting state ---- */
static void APIENTRY set_layout(D3D10DDI_HDEVICE h, D3D10DDI_HELEMENTLAYOUT o) { *simple(DEV(h), SFC_SET_LAYOUT, 2) = ID(o); }
static void APIENTRY set_vb(D3D10DDI_HDEVICE h, UINT first, UINT n, const D3D10DDI_HRESOURCE *r, const UINT *stride, const UINT *offset) {
    sf32 *p = simple(DEV(h), SFC_SET_VB, 3 + n * 3);
    *p++ = first, *p++ = n;
    for (UINT i = 0; i < n; i++)
        *p++ = ID(r[i]), *p++ = stride[i], *p++ = offset[i];
}
static void APIENTRY set_ib(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, DXGI_FORMAT f, UINT offset) {
    sf32 *p = simple(DEV(h), SFC_SET_IB, 4);
    p[0] = ID(r), p[1] = f, p[2] = offset;
}
static void APIENTRY set_topology(D3D10DDI_HDEVICE h, D3D10_DDI_PRIMITIVE_TOPOLOGY t) { *simple(DEV(h), SFC_SET_TOPOLOGY, 2) = t; }
static void set_shader(Dev *v, sf32 stage, sf32 id) {
    sf32 *p = simple(v, SFC_SET_SHADER, 3);
    p[0] = stage, p[1] = id;
}
static void set_ids(Dev *v, sf32 op, sf32 stage, UINT first, UINT n, const D3D10DDI_HRESOURCE *r) { // the handles are all alike
    sf32 *p = simple(v, op, 3 + n);
    *p++ = stage, *p++ = first;
    for (UINT i = 0; i < n; i++)
        *p++ = ID(r[i]);
}
static void set_srv(Dev *v, sf32 stage, UINT first, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *o) {
    for (UINT i = 0; i < n && first + i < 128; i++)
        v->srv[stage][first + i] = V(o[i]);
    if (first + n > v->top[stage])
        v->top[stage] = first + n > 128 ? 128 : first + n;
    while (v->top[stage] && !v->srv[stage][v->top[stage] - 1])
        v->top[stage]--;
    v->fresh = 1;
    set_ids(v, SFC_SET_SRV, stage, first, n, (const D3D10DDI_HRESOURCE *)o);
}
static void cb_at(Dev *v, sf32 stage, UINT first, UINT n, const D3D10DDI_HRESOURCE *o, const UINT *from, const UINT *count) { // in constants of 16 bytes
    if (!from || !count) { set_ids(v, SFC_SET_CB, stage, first, n, o); return; }
    sf32 *p = simple(v, SFC_SET_CB_AT, 3 + n * 3);
    *p++ = stage, *p++ = first;
    for (UINT i = 0; i < n; i++)
        p[i] = ID(o[i]), p[n + i] = from[i], p[2 * n + i] = count[i];
}
#define STAGE(P, S)                                                                                                                                                        \
    static void APIENTRY P##_shader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER o) { set_shader(DEV(h), S, ID(o)); }                                                              \
    static void APIENTRY P##_shader_i(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER o, UINT n, const UINT *i, const D3D11DDIARG_POINTERDATA *q) { set_shader(DEV(h), S, ID(o)); }   \
    static void APIENTRY P##_srv(D3D10DDI_HDEVICE h, UINT first, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *o) { set_srv(DEV(h), S, first, n, o); }                        \
    static void APIENTRY P##_cb(D3D10DDI_HDEVICE h, UINT first, UINT n, const D3D10DDI_HRESOURCE *o) { set_ids(DEV(h), SFC_SET_CB, S, first, n, o); }                       \
    static void APIENTRY P##_cb1(D3D10DDI_HDEVICE h, UINT first, UINT n, const D3D10DDI_HRESOURCE *o, const UINT *from, const UINT *count) { cb_at(DEV(h), S, first, n, o, from, count); } \
    static void APIENTRY P##_sampler(D3D10DDI_HDEVICE h, UINT first, UINT n, const D3D10DDI_HSAMPLER *o) { set_ids(DEV(h), SFC_SET_SAMPLER, S, first, n, (const D3D10DDI_HRESOURCE *)o); }
STAGE(ps, 0) STAGE(vs, 1) STAGE(gs, 2) STAGE(hs, 3) STAGE(ds, 4) STAGE(cs, 5)
static void set_uav(Dev *v, sf32 stage, UINT first, UINT n, const D3D11DDI_HUNORDEREDACCESSVIEW *o, const UINT *count) {
    sf32 *p = simple(v, SFC_SET_UAV, 3 + n * 2);
    *p++ = stage, *p++ = first;
    for (UINT i = 0; i < n; i++) {
        if (first + i < 8)
            v->uav[stage][first + i] = V(o[i]);
        p[i] = ID(o[i]), p[n + i] = count ? count[i] : ~0u;
    }
    v->fresh = 1;
}
static void APIENTRY cs_uav(D3D10DDI_HDEVICE h, UINT first, UINT n, const D3D11DDI_HUNORDEREDACCESSVIEW *o, const UINT *count) { set_uav(DEV(h), 5, first, n, o, count); }
static void APIENTRY set_targets(D3D10DDI_HDEVICE h, const D3D10DDI_HRENDERTARGETVIEW *o, UINT n, UINT clear, D3D10DDI_HDEPTHSTENCILVIEW z, const D3D11DDI_HUNORDEREDACCESSVIEW *u, const UINT *count, UINT first, UINT nu, UINT rs, UINT rn) {
    Dev *v = DEV(h);
    for (UINT i = 0; i < 8; i++)
        v->rtv[i] = i < n ? V(o[i]) : 0;
    v->dsv = V(z), v->fresh = 1;
    if (n > 8)
        n = 8;
    room(v, 3 + n, 9);
    for (UINT i = 0; i < n; i++)
        if (v->rtv[i])
            use(v, v->rtv[i]->r, 1);
    sf32 *p = cmd(v, SFC_SET_TARGETS, 3 + n);
    *p++ = ID(z), *p++ = n;
    for (UINT i = 0; i < n; i++)
        *p++ = ID(o[i]);
    if (nu)
        set_uav(v, 0, first, nu, u, count);
}
static void APIENTRY set_blend(D3D10DDI_HDEVICE h, D3D10DDI_HBLENDSTATE o, const FLOAT f[4], UINT mask) {
    sf32 *p = simple(DEV(h), SFC_SET_BLEND, 7);
    *p++ = ID(o);
    for (int i = 0; i < 4; i++)
        *p++ = bits(f[i]);
    *p = mask;
}
static void APIENTRY set_depth(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILSTATE o, UINT ref) {
    sf32 *p = simple(DEV(h), SFC_SET_DEPTH, 3);
    p[0] = ID(o), p[1] = ref;
}
static void APIENTRY set_raster(D3D10DDI_HDEVICE h, D3D10DDI_HRASTERIZERSTATE o) { *simple(DEV(h), SFC_SET_RASTER, 2) = ID(o); }
static void APIENTRY set_viewports(D3D10DDI_HDEVICE h, UINT n, UINT clear, const D3D10_DDI_VIEWPORT *a) {
    sf32 *p = simple(DEV(h), SFC_SET_VIEWPORT, 2 + n * 6);
    *p++ = n;
    memcpy(p, a, n * 24);
}
static void APIENTRY set_scissors(D3D10DDI_HDEVICE h, UINT n, UINT clear, const D3D10_DDI_RECT *a) {
    sf32 *p = simple(DEV(h), SFC_SET_SCISSOR, 2 + n * 4);
    *p++ = n;
    memcpy(p, a, n * 16);
}
static void APIENTRY set_predication(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY q, BOOL x) {}
static void APIENTRY set_text(D3D10DDI_HDEVICE h, UINT a, UINT b) {}
static void APIENTRY set_so(D3D10DDI_HDEVICE h, UINT n, UINT clear, const D3D10DDI_HRESOURCE *r, const UINT *o) {
    Dev *v = DEV(h);
    if (n > 4) n = 4;
    sf32 *p = simple(v, SFC_SET_SO, 2 + 2*n);
    *p++ = n;
    for (UINT i = 0; i < 4; i++) {
        v->so[i] = i < n ? R(r[i]) : 0;
        if (i < n) *p++ = ID(r[i]), *p++ = o[i];
    }
    v->fresh = 1;
}

/* ---- work ---- */
static void bound(Dev *v, sf32 words, int compute) { // room for a draw, with the allocations that it needs listed
    room(v, words, 154);
    if (!v->nalloc || !v->fresh)
        return;
    for (int s = compute ? 5 : 0; s < (compute ? 6 : 2); s++) {
        for (sf32 i = 0; i < v->top[s]; i++)
            if (v->srv[s][i])
                use(v, v->srv[s][i]->r, 0);
        for (int i = 0; i < 8; i++)
            if (v->uav[s][i])
                use(v, v->uav[s][i]->r, 1);
    }
    for (int i = 0; i < 8 && !compute; i++)
        if (v->rtv[i])
            use(v, v->rtv[i]->r, 1);
    for (int i = 0; i < 4 && !compute; i++)
        if (v->so[i]) use(v, v->so[i], 1);
    v->fresh = compute;
}
static void APIENTRY draw_inst(D3D10DDI_HDEVICE h, UINT n, UINT inst, UINT first, UINT finst) {
    bound(DEV(h), 5, 0);
    sf32 *p = cmd(DEV(h), SFC_DRAW, 5);
    p[0] = n, p[1] = inst, p[2] = first, p[3] = finst;
}
static void APIENTRY draw(D3D10DDI_HDEVICE h, UINT n, UINT first) { draw_inst(h, n, 1, first, 0); }
static void APIENTRY draw_indexed_inst(D3D10DDI_HDEVICE h, UINT n, UINT inst, UINT first, INT base, UINT finst) {
    bound(DEV(h), 6, 0);
    sf32 *p = cmd(DEV(h), SFC_DRAW_INDEXED, 6);
    p[0] = n, p[1] = inst, p[2] = first, p[3] = base, p[4] = finst;
}
static void APIENTRY draw_indexed(D3D10DDI_HDEVICE h, UINT n, UINT first, INT base) { draw_indexed_inst(h, n, 1, first, base, 0); }
static void APIENTRY draw_auto(D3D10DDI_HDEVICE h) {
    bound(DEV(h), 1, 0);
    cmd(DEV(h), SFC_DRAW_AUTO, 1);
}
static void indirect(Dev *v, sf32 indexed, D3D10DDI_HRESOURCE r, UINT offset) {
    bound(v, 4, 0);
    sf32 *p = cmd(v, SFC_DRAW_INDIRECT, 4);
    p[0] = indexed, p[1] = ID(r), p[2] = offset;
}
static void APIENTRY draw_indexed_ind(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) { indirect(DEV(h), 1, r, o); }
static void APIENTRY draw_ind(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) { indirect(DEV(h), 0, r, o); }
static void APIENTRY dispatch(D3D10DDI_HDEVICE h, UINT x, UINT y, UINT z) {
    bound(DEV(h), 4, 1);
    sf32 *p = cmd(DEV(h), SFC_DISPATCH, 4);
    p[0] = x, p[1] = y, p[2] = z;
}
static void APIENTRY dispatch_ind(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT o) {
    bound(DEV(h), 3, 1);
    sf32 *p = cmd(DEV(h), SFC_DISPATCH_INDIRECT, 3);
    p[0] = ID(r), p[1] = o;
}
static void APIENTRY clear_rtv(D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW o, FLOAT c[4]) {
    Dev *v = DEV(h);
    room(v, 6, 1);
    use(v, V(o)->r, 1);
    sf32 *p = cmd(v, SFC_CLEAR_RT, 6);
    *p++ = ID(o);
    for (int i = 0; i < 4; i++)
        *p++ = bits(c[i]);
}
static void APIENTRY clear_dsv(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILVIEW o, UINT flags, FLOAT z, UINT8 s) {
    sf32 *p = simple(DEV(h), SFC_CLEAR_DS, 5);
    p[0] = ID(o), p[1] = flags, p[2] = bits(z), p[3] = s;
}
static void clear_uav(Dev *v, D3D11DDI_HUNORDEREDACCESSVIEW o, sf32 fp, const void *c) {
    room(v, 7, 1);
    use(v, V(o)->r, 1);
    sf32 *p = cmd(v, SFC_CLEAR_UAV, 7);
    p[0] = ID(o), p[1] = fp;
    memcpy(p + 2, c, 16);
}
static void APIENTRY clear_uav_u(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW o, const UINT c[4]) { clear_uav(DEV(h), o, 0, c); }
static void APIENTRY clear_uav_f(D3D10DDI_HDEVICE h, D3D11DDI_HUNORDEREDACCESSVIEW o, const FLOAT c[4]) { clear_uav(DEV(h), o, 1, c); }
static void APIENTRY gen_mips(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW o) {
    Dev *v = DEV(h);
    room(v, 2, 1);
    use(v, V(o)->r, 1);
    *cmd(v, SFC_MIPS, 2) = ID(o);
}
static void APIENTRY struct_count(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT at, D3D11DDI_HUNORDEREDACCESSVIEW o) {
    direct_not(R(r));
    room(DEV(h), 4, 1);
    use(DEV(h), R(r), 1);
    sf32 *p = cmd(DEV(h), SFC_STRUCT_COUNT, 4);
    p[0] = ID(r), p[1] = at, p[2] = ID(o);
}
static void APIENTRY flush_(D3D10DDI_HDEVICE h) {
    Dev *v = DEV(h);
    flush(v);
    submit(v);
}

/* ---- queries ---- */
static SIZE_T APIENTRY size_query(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEQUERY *a) { return sizeof(Query); }
static void APIENTRY create_query(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEQUERY *a, D3D10DDI_HQUERY o, D3D10DDI_HRTQUERY rt) {
    Dev *v = DEV(h);
    Query *q = (Query *)o.pDrvPrivate;
    memset(q, 0, sizeof *q);
    q->id = new_id(v), q->kind = a->Query;
    early("sfum: create query %x", a->Query, 0);
    sf32 *p = simple(v, SFC_QUERY, 3);
    p[0] = q->id, p[1] = q->kind;
}
static void APIENTRY destroy_query(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY o) {
    Dev *v = DEV(h);
    Query *q = (Query *)o.pDrvPrivate;
    drop_id(v, q->id);
    if (q->box) {
        if (q->box->batch == v->batch)
            submit(v);
        D3DDDICB_DEALLOCATE a = {0};
        a.NumAllocations = 1, a.HandleList = &q->box->alloc;
        v->cb.pfnDeallocateCb(v->rt.handle, &a);
        v->nalloc--;
        put(q->box);
    }
}
static void APIENTRY query_begin(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY o) { *simple(DEV(h), SFC_BEGIN, 2) = ((Query *)o.pDrvPrivate)->id; }
static void APIENTRY query_end(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY o) {
    Dev *v = DEV(h);
    Query *q = (Query *)o.pDrvPrivate;
    if (!q->box) {
        q->box = get(sizeof *q->box);
        if (!q->box)
            return;
        q->box->d.dim = 1, q->box->d.width = 4096, q->box->d.height = q->box->d.depth = q->box->d.mips = q->box->d.array = q->box->d.samples = 1;
        q->box->size = 4096;
        if (!allocate(v, q->box, 1, 0, 0)) {
            put(q->box);
            q->box = 0;
            fail(v, E_OUTOFMEMORY);
            return;
        }
    }
    room(v, 4, 1);
    sf32 ref = use(v, q->box, 1), *p = cmd(v, SFC_END, 4);
    p[0] = q->id, p[1] = ref, p[2] = 0;
}
static void APIENTRY query_data(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY o, void *data, UINT n, UINT flags) {
    Dev *v = DEV(h);
    Query *q = (Query *)o.pDrvPrivate;
    D3DDDICB_LOCKFLAGS f = {0};
    void *p;
    if (!q->box) {
        if (data)
            memset(data, 0, n);
        return;
    }
    if (q->box->batch == v->batch && flags & D3D10_DDI_GET_DATA_DO_NOT_FLUSH) {
        fail(v, DXGI_DDI_ERR_WASSTILLDRAWING);
        return;
    }
    f.ReadOnly = f.DonotWait = f.LockEntire = 1;
    HRESULT e = lock(v, q->box, f, &p);
    if (e < 0) {
        fail(v, map_error(e));
        return;
    }
    if (data) {
        memset(data, 0, n);
        memcpy(data, p, n > 32 ? 32 : n);
    }
    unlock(v, q->box);
}

/* ---- what the device can do ---- */
static void APIENTRY check_format(D3D10DDI_HDEVICE h, DXGI_FORMAT f, UINT *out) {
    enum { S = 1, T = 2, B = 4, MR = 8, ML = 16 };
    UINT r = 0;
    switch ((int)f) {
    case 2: case 10: case 11: case 13: case 16: case 24: case 26: case 28: case 29: case 31: case 34: case 35: case 37: case 41: case 49: case 51: case 54: case 56: case 58: case 61: case 63: case 65: case 85: case 86: case 87: case 88: case 91: case 93:
        r = S | T | B | MR | ML;
        break;
    case 3: case 4: case 12: case 14: case 17: case 18: case 25: case 30: case 32: case 36: case 38: case 42: case 43: case 50: case 52: case 57: case 59: case 62: case 64: r = T | MR | ML; break;
    case 20: case 40: case 45: case 55: r = MR; break; // depth
    case 21: case 46: r = S | ML; break;
    case 22: case 47: r = ML; break;
    case 1: case 9: case 15: case 19: case 23: case 27: case 33: case 39: case 44: case 48: case 53: case 60: case 90: case 92: r = MR | ML; break; // typeless
    case 67: r = S; break;
    case 71: case 72: case 74: case 75: case 77: case 78: case 80: case 81: case 83: case 84: case 95: case 96: case 98: case 99: r = S; break;
    case 89: r = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED; break;
    }
    *out = r;
    early("sfum: check format %x: %x", f, r);
}
static void APIENTRY check_ms(D3D10DDI_HDEVICE h, DXGI_FORMAT f, UINT n, UINT *q) { // a family of formats must agree
    UINT s;
    check_format(h, f, &s);
    *q = n == 1 || ((n == 2 || n == 4 || n == 8) && s & 8) ? 1 : 0;
    early("sfum: check ms %x: %x", f | n << 16, *q);
}
static void APIENTRY check_counter_info(D3D10DDI_HDEVICE h, D3D10DDI_COUNTER_INFO *a) {
    say(DEV(h), "sfum: counters\n");
    memset(a, 0, sizeof *a);
#ifdef SF_WIN7 // Windows 7's compositor wants at least one unit
    a->NumDetectableParallelUnits = 1;
#endif
}
static void APIENTRY check_counter(D3D10DDI_HDEVICE h, D3D10DDI_QUERY q, D3D10DDI_COUNTER_TYPE *t, UINT *a, LPSTR b, UINT *c, LPSTR d, UINT *e, LPSTR f, UINT *g) { fail(DEV(h), E_INVALIDARG); }

/* ---- DXGI ---- */
static HRESULT __stdcall present(DXGI_DDI_ARG_PRESENT *a) {
    Dev *v = (Dev *)a->hDevice;
    Res *s = (Res *)a->hSurfaceToPresent, *d = (Res *)a->hDstResource;
    DXGIDDICB_PRESENT c = {0};
    flush(v);
    c.hSrcAllocation = s->alloc, c.hDstAllocation = d ? d->alloc : 0;
    c.pDXGIContext = a->pDXGIContext, c.hContext = v->context;
    HRESULT e = v->dxgi->pfnPresentCb(v->rt.handle, &c);
    if (1)
        say(v, "sfum: present %x, flags %x\n", e, a->Flags.Value);
    early("sfum: present %x flags %x", (unsigned)e, a->Flags.Value);
    return e;
}
static HRESULT __stdcall gamma(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *a) {
    early("sfum: dxgi gamma caps", 0, 0);
    memset(a->pGammaCapabilities, 0, sizeof *a->pGammaCapabilities);
    a->pGammaCapabilities->MaxConvertedValue = 1;
    a->pGammaCapabilities->NumGammaControlPoints = 2;
    a->pGammaCapabilities->ControlPointPositions[1] = 1;
    return S_OK;
}
static HRESULT __stdcall set_mode(DXGI_DDI_ARG_SETDISPLAYMODE *a) {
    early("sfum: dxgi set mode", 0, 0);
    Dev *v = (Dev *)a->hDevice;
    D3DDDICB_SETDISPLAYMODE m = {0};
    m.hPrimaryAllocation = ((Res *)a->hResource)->alloc;
#if defined SAY && defined SF_WIN7
    HRESULT e = v->cb.pfnSetDisplayModeCb(v->rt.handle, &m);
    early("sfum: set mode result %x, %x", (unsigned)e, m.PrivateDriverFormatAttribute);
    return e;
#else
    return v->cb.pfnSetDisplayModeCb(v->rt.handle, &m);
#endif
}
static HRESULT __stdcall set_priority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *a) { early("sfum: dxgi priority %x", a->Priority, 0); return S_OK; }
static HRESULT __stdcall residency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *a) {
    early("sfum: dxgi residency %x", (unsigned)a->Resources, 0);
    for (SIZE_T i = 0; i < a->Resources; i++)
        a->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}
static HRESULT __stdcall rotate(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *a) { // each gets the next one's contents
    early("sfum: dxgi rotate %x", a->Resources, 0);
    Dev *v = (Dev *)a->hDevice;
    UINT n = a->Resources;
    if (n < 2 || n > 16)
        return S_OK;
    room(v, 2 + n, n);
    for (UINT i = 0; i < n; i++)
        use(v, (Res *)a->pResources[i], 0);
    sf32 *p = cmd(v, SFC_ROTATE, 2 + n);
    *p++ = n;
    for (UINT i = 0; i < n; i++)
        *p++ = ((Res *)a->pResources[i])->id;
    Res *f = (Res *)a->pResources[0];
    D3DKMT_HANDLE h = f->alloc;
    sf32 b = f->batch, r = f->ref;
    for (UINT i = 0; i < n; i++) {
        Res *x = (Res *)a->pResources[i], *y = i + 1 < n ? (Res *)a->pResources[i + 1] : 0;
        x->alloc = y ? y->alloc : h, x->batch = y ? y->batch : b, x->ref = y ? y->ref : r;
    }
    v->fresh = 1;
    return S_OK;
}
static HRESULT __stdcall blt(DXGI_DDI_ARG_BLT *a) {
    early("sfum: dxgi blt flags %x", a->Flags.Value, 0);
    Dev *v = (Dev *)a->hDevice;
    Res *d = (Res *)a->hDstResource, *s = (Res *)a->hSrcResource;
    room(v, 14, 2);
    use(v, d, 1), use(v, s, 0);
    if (a->Flags.Resolve) {
        sf32 *p = cmd(v, SFC_RESOLVE, 6);
        p[0] = d->id, p[1] = a->DstSubresource, p[2] = s->id, p[3] = a->SrcSubresource, p[4] = d->d.format;
    } else {
        sf32 *p = cmd(v, SFC_COPY, 14);
        memset(p, 0, 13 * 4);
        p[0] = d->id, p[1] = a->DstSubresource, p[2] = a->DstLeft, p[3] = a->DstTop, p[5] = s->id, p[6] = a->SrcSubresource;
    }
    return S_OK;
}
static HRESULT __stdcall resolve_shared(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *a) {
    flush((Dev *)a->hDevice);
    return S_OK;
}

/* ---- devices ---- */
static void APIENTRY relocate(D3D10DDI_HDEVICE h, struct D3D11DDI_DEVICEFUNCS *f) {}
static LONG unity_devices; // see by_unity
static void APIENTRY destroy_device(D3D10DDI_HDEVICE h) {
    Dev *v = DEV(h);
    say(v, "sfum: end of a device\n");
    if (v->unity)
        InterlockedDecrement(&unity_devices);
#ifdef SAY
    if (last_dev == v)
        last_dev = 0;
#endif
    submit(v);
    D3DDDICB_DESTROYCONTEXT c = {.hContext = v->context};
    v->cb.pfnDestroyContextCb(v->rt.handle, &c);
    if (dead)
        bury(0);
    put(v->freeid);
}
static SIZE_T nothing(void) { return 16; }
static const D3D11DDI_DEVICEFUNCS funcs = {
    .pfnDefaultConstantBufferUpdateSubresourceUP = update_up, .pfnVsSetConstantBuffers = vs_cb, .pfnPsSetShaderResources = ps_srv, .pfnPsSetShader = ps_shader, .pfnPsSetSamplers = ps_sampler, .pfnVsSetShader = vs_shader,
    .pfnDrawIndexed = draw_indexed, .pfnDraw = draw, .pfnDynamicIABufferMapNoOverwrite = map, .pfnDynamicIABufferUnmap = unmap, .pfnDynamicConstantBufferMapDiscard = map, .pfnDynamicIABufferMapDiscard = map,
    .pfnDynamicConstantBufferUnmap = unmap, .pfnPsSetConstantBuffers = ps_cb, .pfnIaSetInputLayout = set_layout, .pfnIaSetVertexBuffers = set_vb, .pfnIaSetIndexBuffer = set_ib, .pfnDrawIndexedInstanced = draw_indexed_inst,
    .pfnDrawInstanced = draw_inst, .pfnDynamicResourceMapDiscard = map, .pfnDynamicResourceUnmap = unmap, .pfnGsSetConstantBuffers = gs_cb, .pfnGsSetShader = gs_shader, .pfnIaSetTopology = set_topology,
    .pfnStagingResourceMap = map, .pfnStagingResourceUnmap = unmap, .pfnVsSetShaderResources = vs_srv, .pfnVsSetSamplers = vs_sampler, .pfnGsSetShaderResources = gs_srv, .pfnGsSetSamplers = gs_sampler,
    .pfnSetRenderTargets = set_targets, .pfnShaderResourceViewReadAfterWriteHazard = view_hazard, .pfnResourceReadAfterWriteHazard = hazard, .pfnSetBlendState = set_blend, .pfnSetDepthStencilState = set_depth,
    .pfnSetRasterizerState = set_raster, .pfnQueryEnd = query_end, .pfnQueryBegin = query_begin, .pfnResourceCopyRegion = copy_region, .pfnResourceUpdateSubresourceUP = update_up, .pfnSoSetTargets = set_so, .pfnDrawAuto = draw_auto,
    .pfnSetViewports = set_viewports, .pfnSetScissorRects = set_scissors, .pfnClearRenderTargetView = clear_rtv, .pfnClearDepthStencilView = clear_dsv, .pfnSetPredication = set_predication, .pfnQueryGetData = query_data, .pfnFlush = flush_,
    .pfnGenMips = gen_mips, .pfnResourceCopy = copy_resource, .pfnResourceResolveSubresource = resolve, .pfnResourceMap = map, .pfnResourceUnmap = unmap, .pfnResourceIsStagingBusy = is_busy, .pfnRelocateDeviceFuncs = relocate,
    .pfnCalcPrivateResourceSize = size_resource, .pfnCalcPrivateOpenedResourceSize = size_opened, .pfnCreateResource = create_resource, .pfnOpenResource = open_resource, .pfnDestroyResource = destroy_resource,
    .pfnCalcPrivateShaderResourceViewSize = size_srv, .pfnCreateShaderResourceView = create_srv, .pfnDestroyShaderResourceView = destroy_srv, .pfnCalcPrivateRenderTargetViewSize = size_rtv, .pfnCreateRenderTargetView = create_rtv,
    .pfnDestroyRenderTargetView = destroy_rtv, .pfnCalcPrivateDepthStencilViewSize = size_dsv, .pfnCreateDepthStencilView = create_dsv, .pfnDestroyDepthStencilView = destroy_dsv, .pfnCalcPrivateElementLayoutSize = size_layout,
    .pfnCreateElementLayout = create_layout, .pfnDestroyElementLayout = destroy_layout, .pfnCalcPrivateBlendStateSize = size_blend, .pfnCreateBlendState = create_blend, .pfnDestroyBlendState = destroy_blend,
    .pfnCalcPrivateDepthStencilStateSize = size_depth, .pfnCreateDepthStencilState = create_depth, .pfnDestroyDepthStencilState = destroy_depth, .pfnCalcPrivateRasterizerStateSize = size_raster, .pfnCreateRasterizerState = create_raster,
    .pfnDestroyRasterizerState = destroy_raster, .pfnCalcPrivateShaderSize = size_shader, .pfnCreateVertexShader = create_vs, .pfnCreateGeometryShader = create_gs, .pfnCreatePixelShader = create_ps,
    .pfnCalcPrivateGeometryShaderWithStreamOutput = size_so, .pfnCreateGeometryShaderWithStreamOutput = create_so, .pfnDestroyShader = destroy_shader, .pfnCalcPrivateSamplerSize = size_sampler, .pfnCreateSampler = create_sampler,
    .pfnDestroySampler = destroy_sampler, .pfnCalcPrivateQuerySize = size_query, .pfnCreateQuery = create_query, .pfnDestroyQuery = destroy_query, .pfnCheckFormatSupport = check_format, .pfnCheckMultisampleQualityLevels = check_ms,
    .pfnCheckCounterInfo = check_counter_info, .pfnCheckCounter = check_counter, .pfnDestroyDevice = destroy_device, .pfnSetTextFilterSize = set_text, .pfnResourceConvert = copy_resource, .pfnResourceConvertRegion = copy_region,
    .pfnDrawIndexedInstancedIndirect = draw_indexed_ind, .pfnDrawInstancedIndirect = draw_ind, .pfnHsSetShaderResources = hs_srv, .pfnHsSetShader = hs_shader, .pfnHsSetSamplers = hs_sampler, .pfnHsSetConstantBuffers = hs_cb,
    .pfnDsSetShaderResources = ds_srv, .pfnDsSetShader = ds_shader, .pfnDsSetSamplers = ds_sampler, .pfnDsSetConstantBuffers = ds_cb, .pfnCreateHullShader = create_hs, .pfnCreateDomainShader = create_ds,
    .pfnCalcPrivateTessellationShaderSize = size_tess, .pfnPsSetShaderWithIfaces = ps_shader_i, .pfnVsSetShaderWithIfaces = vs_shader_i, .pfnGsSetShaderWithIfaces = gs_shader_i, .pfnHsSetShaderWithIfaces = hs_shader_i,
    .pfnDsSetShaderWithIfaces = ds_shader_i, .pfnCsSetShaderWithIfaces = cs_shader_i, .pfnCreateComputeShader = create_cs, .pfnCsSetShader = cs_shader, .pfnCsSetShaderResources = cs_srv, .pfnCsSetSamplers = cs_sampler,
    .pfnCsSetConstantBuffers = cs_cb, .pfnCalcPrivateUnorderedAccessViewSize = size_uav, .pfnCreateUnorderedAccessView = create_uav, .pfnDestroyUnorderedAccessView = destroy_uav, .pfnClearUnorderedAccessViewUint = clear_uav_u,
    .pfnClearUnorderedAccessViewFloat = clear_uav_f, .pfnCsSetUnorderedAccessViews = cs_uav, .pfnDispatch = dispatch, .pfnDispatchIndirect = dispatch_ind, .pfnSetResourceMinLOD = min_lod, .pfnCopyStructureCount = struct_count,
};
/* ---- Direct3D 11.1's interface: the same table with a few functions that take more, and five new ones ---- */
static void APIENTRY update_up1(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub, const D3D10_DDI_BOX *b, const void *data, UINT pitch, UINT slice, UINT flags) { update_up(h, r, sub, b, data, pitch, slice); }
static void APIENTRY copy_region1(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE d, UINT ds, UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE s, UINT ss, const D3D10_DDI_BOX *b, UINT flags) { copy_region(h, d, ds, x, y, z, s, ss, b); }
static BOOL APIENTRY flush1(D3D10DDI_HDEVICE h, UINT flags) {
    Dev *v = DEV(h);
    flush(v);
    submit(v);
    return 1;
}
static void APIENTRY relocate1(D3D10DDI_HDEVICE h, struct D3D11_1DDI_DEVICEFUNCS *f) {}
static void APIENTRY create_vs1(D3D10DDI_HDEVICE h, const UINT *c, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *s) { // says which inputs are whole numbers
    for (UINT i = 0; i < s->NumInputSignatureEntries; i++) {
        const D3D11_1DDIARG_SIGNATURE_ENTRY2 *e = &s->pInputSignature[i];
        if (e->SystemValue == 0 && e->Register < 32)
            DEV(h)->whole[0] |= (e->RegisterComponentType == D3D10_SB_REGISTER_COMPONENT_UINT32) << e->Register, DEV(h)->whole[1] |= (e->RegisterComponentType == D3D10_SB_REGISTER_COMPONENT_SINT32) << e->Register;
    }
    shader(DEV(h), O(o), 1, c);
    DEV(h)->whole[0] = DEV(h)->whole[1] = 0;
}
static SIZE_T APIENTRY size_blend1(D3D10DDI_HDEVICE h, const D3D11_1_DDI_BLEND_DESC *a) { return sizeof(Obj); }
static void APIENTRY create_blend1(D3D10DDI_HDEVICE h, const D3D11_1_DDI_BLEND_DESC *a, D3D10DDI_HBLENDSTATE o, D3D10DDI_HRTBLENDSTATE rt) { // logic operations are not offered
    D3D10_1_DDI_BLEND_DESC d = {a->AlphaToCoverageEnable, a->IndependentBlendEnable};
    for (int i = 0; i < 8; i++) {
        const D3D11_1_DDI_RENDER_TARGET_BLEND_DESC *b = &a->RenderTarget[i];
        d.RenderTarget[i] = (D3D10_DDI_RENDER_TARGET_BLEND_DESC1){b->BlendEnable, b->SrcBlend, b->DestBlend, b->BlendOp, b->SrcBlendAlpha, b->DestBlendAlpha, b->BlendOpAlpha, b->RenderTargetWriteMask};
    }
    create_blend(h, &d, o, rt);
}
static void APIENTRY discard1(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE t, void *o, const D3D10_DDI_RECT *r, UINT n) {}
static void APIENTRY debug1(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER o, UINT n, const void *p) {}
static void APIENTRY direct_flip(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE a, D3D10DDI_HRESOURCE b, UINT flags, BOOL *yes) { *yes = 0; }
static void APIENTRY clear_view(D3D10DDI_HDEVICE h, D3D11DDI_HANDLETYPE t, void *o, const FLOAT c[4], const D3D10_DDI_RECT *r, UINT n) {
    Dev *v = DEV(h);
    say(v, "sfum: clear view %d, %d rects\n", t, n);
    if (t == D3D11DDI_HT_UNORDEREDACCESSVIEW) {
        clear_uav(v, (D3D11DDI_HUNORDEREDACCESSVIEW){o}, 1, c);
        return;
    }
    if (t == D3D10DDI_HT_RENDERTARGETVIEW && !n) {
        FLOAT all[4] = {c[0], c[1], c[2], c[3]};
        clear_rtv(h, (D3D10DDI_HRENDERTARGETVIEW){o}, all);
        return;
    }
    if (t != D3D10DDI_HT_RENDERTARGETVIEW && t != D3D10DDI_HT_DEPTHSTENCILVIEW)
        return;
    for (UINT i = 0; i < n || !i; i += 64) {
        UINT k = r ? n - i > 64 ? 64 : n - i : 0;
        if (r && !n) return;
        View *w = o;
        room(v, 8 + 4 * k, 1);
        use(v, w->r, 1);
        sf32 *p = cmd(v, SFC_FILL9, 8 + 4 * k);
        p[0] = w->id, p[1] = t == D3D10DDI_HT_DEPTHSTENCILVIEW, p[6] = k;
        for (int j = 0; j < 4; j++) p[2 + j] = bits(c[j]);
        if (k) memcpy(p + 7, r + i, k * 16);
        if (!r) return;
    }
}
static HRESULT __stdcall blt1(DXGI_DDI_ARG_BLT1 *a) {
    Dev *v = (Dev *)a->hDevice;
    Res *d = (Res *)a->hDstResource, *s = (Res *)a->hSrcResource;
    room(v, 14, 2);
    use(v, d, 1), use(v, s, 0);
    if (a->Flags.Resolve) {
        sf32 *p = cmd(v, SFC_RESOLVE, 6);
        p[0] = d->id, p[1] = a->DstSubresource, p[2] = s->id, p[3] = a->SrcSubresource, p[4] = d->d.format;
        return S_OK;
    }
    sf32 *p = cmd(v, SFC_COPY, 14);
    memset(p, 0, 13 * 4);
    p[0] = d->id, p[1] = a->DstSubresource, p[2] = a->DstLeft, p[3] = a->DstTop, p[5] = s->id, p[6] = a->SrcSubresource;
    if (a->SrcRight > a->SrcLeft && a->SrcBottom > a->SrcTop)
        p[7] = a->SrcLeft, p[8] = a->SrcTop, p[10] = a->SrcRight - a->SrcLeft, p[11] = a->SrcBottom - a->SrcTop, p[12] = 1;
    return S_OK;
}
static HRESULT __stdcall offer(DXGI_DDI_ARG_OFFERRESOURCES *a) { return S_OK; }  // all stays in memory
static HRESULT __stdcall reclaim(DXGI_DDI_ARG_RECLAIMRESOURCES *a) {
    if (a->pDiscarded)
        memset(a->pDiscarded, 0, a->Resources * sizeof *a->pDiscarded);
    return S_OK;
}
static HRESULT __stdcall no_planes(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS *a) { memset(&a->MultiplaneOverlayCaps, 0, sizeof a->MultiplaneOverlayCaps); return S_OK; }
static HRESULT __stdcall no_range(void *a) { return E_NOTIMPL; }
static HRESULT __stdcall no_support(DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYSUPPORT *a) { return E_NOTIMPL; }
static HRESULT __stdcall no_present(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY *a) { return E_NOTIMPL; }
#define SAME(F) _Static_assert(__builtin_offsetof(D3D11DDI_DEVICEFUNCS, F) == __builtin_offsetof(D3D11_1DDI_DEVICEFUNCS, F), #F)
SAME(pfnDrawAuto); SAME(pfnRelocateDeviceFuncs); SAME(pfnResourceConvertRegion); SAME(pfnCsSetConstantBuffers); SAME(pfnRecycleDestroyCommandList);
static void funcs1(D3D11_1DDI_DEVICEFUNCS *f) { // over a copy of `funcs`; shaders' signatures are not looked at, so their functions stay
    f->pfnDefaultConstantBufferUpdateSubresourceUP = f->pfnResourceUpdateSubresourceUP = update_up1;
    f->pfnVsSetConstantBuffers = vs_cb1, f->pfnPsSetConstantBuffers = ps_cb1, f->pfnGsSetConstantBuffers = gs_cb1, f->pfnHsSetConstantBuffers = hs_cb1, f->pfnDsSetConstantBuffers = ds_cb1, f->pfnCsSetConstantBuffers = cs_cb1;
    f->pfnResourceCopyRegion = f->pfnResourceConvertRegion = copy_region1, f->pfnFlush = flush1, f->pfnRelocateDeviceFuncs = relocate1;
    f->pfnCalcPrivateBlendStateSize = size_blend1, f->pfnCreateBlendState = create_blend1, f->pfnCreateVertexShader = create_vs1;
    f->pfnDiscard = discard1, f->pfnAssignDebugBinary = debug1, f->pfnDynamicConstantBufferMapNoOverwrite = map, f->pfnCheckDirectFlipSupport = direct_flip, f->pfnClearView = clear_view;
}
#ifdef SF_WIN7 // Windows 7's Direct3D 10.1 runtime (which its desktop compositor uses) calls the 10.1 interface: the same table as 11's
// first 105 functions, of which these 10 take the older structures
static void APIENTRY set_targets10(D3D10DDI_HDEVICE h, const D3D10DDI_HRENDERTARGETVIEW *o, UINT n, UINT clear, D3D10DDI_HDEPTHSTENCILVIEW z) { set_targets(h, o, n, clear, z, 0, 0, n, 0, 0, 0); }
static void APIENTRY relocate10(D3D10DDI_HDEVICE h, struct D3D10_1DDI_DEVICEFUNCS *f) {}
static D3D11DDIARG_CREATERESOURCE resource11(const D3D10DDIARG_CREATERESOURCE *a) {
    D3D11DDIARG_CREATERESOURCE r;
    memset(&r, 0, sizeof r);
    memcpy(&r, a, sizeof *a); // the same fields; 11 adds ByteStride and more at the end
    return r;
}
static SIZE_T APIENTRY size_resource10(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERESOURCE *a) { D3D11DDIARG_CREATERESOURCE r = resource11(a); return size_resource(h, &r); }
static void APIENTRY create_resource10(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERESOURCE *a, D3D10DDI_HRESOURCE hr, D3D10DDI_HRTRESOURCE rt) { D3D11DDIARG_CREATERESOURCE r = resource11(a); create_resource(h, &r, hr, rt); }
static D3D11DDIARG_CREATESHADERRESOURCEVIEW srv11(const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *a) {
    D3D11DDIARG_CREATESHADERRESOURCEVIEW r;
    memset(&r, 0, sizeof r);
    memcpy(&r, a, sizeof *a); // 11 only adds a member to the union
    return r;
}
static SIZE_T APIENTRY size_srv10(D3D10DDI_HDEVICE h, const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *a) { D3D11DDIARG_CREATESHADERRESOURCEVIEW r = srv11(a); return size_srv(h, &r); }
static void APIENTRY create_srv10(D3D10DDI_HDEVICE h, const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *a, D3D10DDI_HSHADERRESOURCEVIEW o, D3D10DDI_HRTSHADERRESOURCEVIEW rt) { D3D11DDIARG_CREATESHADERRESOURCEVIEW r = srv11(a); create_srv(h, &r, o, rt); }
static D3D11DDIARG_CREATEDEPTHSTENCILVIEW dsv11(const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *a) {
    D3D11DDIARG_CREATEDEPTHSTENCILVIEW r;
    memset(&r, 0, sizeof r);
    r.hDrvResource = a->hDrvResource, r.Format = a->Format, r.ResourceDimension = a->ResourceDimension; // 11 puts Flags before the union
    memcpy(&r.Tex1D, &a->Tex1D, sizeof *a - __builtin_offsetof(D3D10DDIARG_CREATEDEPTHSTENCILVIEW, Tex1D));
    return r;
}
static SIZE_T APIENTRY size_dsv10(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *a) { D3D11DDIARG_CREATEDEPTHSTENCILVIEW r = dsv11(a); return size_dsv(h, &r); }
static void APIENTRY create_dsv10(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *a, D3D10DDI_HDEPTHSTENCILVIEW o, D3D10DDI_HRTDEPTHSTENCILVIEW rt) { D3D11DDIARG_CREATEDEPTHSTENCILVIEW r = dsv11(a); create_dsv(h, &r, o, rt); }
typedef struct { D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT a; D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY e[64]; UINT stride[4]; } So11;
static void so11(const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, So11 *r) {
    UINT n = a->NumEntries < 64 ? a->NumEntries : 64, slots = 0;
    memset(r, 0, sizeof *r);
    for (UINT i = 0; i < n; i++) {
        const D3D10DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *e = &a->pOutputStreamDecl[i];
        UINT m = e->RegisterMask, c = (m & 1) + (m >> 1 & 1) + (m >> 2 & 1) + (m >> 3 & 1);
        r->e[i].OutputSlot = e->OutputSlot, r->e[i].RegisterIndex = e->RegisterIndex, r->e[i].RegisterMask = e->RegisterMask;
        if (e->OutputSlot < 4)
            r->stride[e->OutputSlot] += c * 4, slots |= 1 << e->OutputSlot;
    }
    if (slots <= 1) // one buffer: the stride that was given; with several, each holds one element
        r->stride[0] = a->StreamOutputStrideInBytes;
    r->a.pShaderCode = a->pShaderCode, r->a.pOutputStreamDecl = r->e, r->a.NumEntries = n, r->a.BufferStridesInBytes = r->stride, r->a.NumStrides = 4;
}
static SIZE_T APIENTRY size_so10(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { So11 r; so11(a, &r); return size_so(h, &r.a, s); }
static void APIENTRY create_so10(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *a, D3D10DDI_HSHADER o, D3D10DDI_HRTSHADER rt, const D3D10DDIARG_STAGE_IO_SIGNATURES *s) { So11 r; so11(a, &r); create_so(h, &r.a, o, rt, s); }
#define SAME10(F) _Static_assert(__builtin_offsetof(D3D11DDI_DEVICEFUNCS, F) == __builtin_offsetof(D3D10_1DDI_DEVICEFUNCS, F), #F)
SAME10(pfnSetRenderTargets); SAME10(pfnCreateResource); SAME10(pfnCreateShaderResourceView); SAME10(pfnCreateDepthStencilView); SAME10(pfnCreateGeometryShaderWithStreamOutput); SAME10(pfnResourceConvertRegion);
static int is10(UINT i) { return i == D3D10_1_DDI_INTERFACE_VERSION || i == D3D10_1_x_DDI_INTERFACE_VERSION || i == D3D10_1_7_DDI_INTERFACE_VERSION; }
static void funcs10(D3D10_1DDI_DEVICEFUNCS *f) {
    for (size_t i = 0; i < sizeof *f / sizeof(void *); i++)
        ((void **)f)[i] = ((void *const *)&funcs)[i] ? ((void *const *)&funcs)[i] : (void *)nothing;
    f->pfnSetRenderTargets = set_targets10, f->pfnRelocateDeviceFuncs = relocate10;
    f->pfnCalcPrivateResourceSize = size_resource10, f->pfnCreateResource = create_resource10;
    f->pfnCalcPrivateShaderResourceViewSize = size_srv10, f->pfnCreateShaderResourceView = create_srv10;
    f->pfnCalcPrivateDepthStencilViewSize = size_dsv10, f->pfnCreateDepthStencilView = create_dsv10;
    f->pfnCalcPrivateGeometryShaderWithStreamOutput = size_so10, f->pfnCreateGeometryShaderWithStreamOutput = create_so10;
}
// Direct3D 10.0 (what Windows 7's compositor asks for first): the 10.1 table without ResourceConvert and ResourceConvertRegion,
// with the older shader resource view (cubes have no array) and blend description (one blend for every target)
static D3D11DDIARG_CREATESHADERRESOURCEVIEW srv11_0(const D3D10DDIARG_CREATESHADERRESOURCEVIEW *a) {
    D3D11DDIARG_CREATESHADERRESOURCEVIEW r;
    memset(&r, 0, sizeof r);
    memcpy(&r, a, sizeof *a);
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE)
        r.TexCube.First2DArrayFace = 0, r.TexCube.NumCubes = 1;
    return r;
}
static SIZE_T APIENTRY size_srv10_0(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATESHADERRESOURCEVIEW *a) { D3D11DDIARG_CREATESHADERRESOURCEVIEW r = srv11_0(a); return size_srv(h, &r); }
static void APIENTRY create_srv10_0(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATESHADERRESOURCEVIEW *a, D3D10DDI_HSHADERRESOURCEVIEW o, D3D10DDI_HRTSHADERRESOURCEVIEW rt) { D3D11DDIARG_CREATESHADERRESOURCEVIEW r = srv11_0(a); create_srv(h, &r, o, rt); }
static D3D10_1_DDI_BLEND_DESC blend10_1(const D3D10_DDI_BLEND_DESC *a) {
    D3D10_1_DDI_BLEND_DESC r;
    memset(&r, 0, sizeof r);
    r.AlphaToCoverageEnable = a->AlphaToCoverageEnable, r.IndependentBlendEnable = TRUE;
    for (int i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
        D3D10_DDI_RENDER_TARGET_BLEND_DESC1 *t = &r.RenderTarget[i];
        t->BlendEnable = a->BlendEnable[i], t->SrcBlend = a->SrcBlend, t->DestBlend = a->DestBlend, t->BlendOp = a->BlendOp;
        t->SrcBlendAlpha = a->SrcBlendAlpha, t->DestBlendAlpha = a->DestBlendAlpha, t->BlendOpAlpha = a->BlendOpAlpha, t->RenderTargetWriteMask = a->RenderTargetWriteMask[i];
    }
    return r;
}
static SIZE_T APIENTRY size_blend10_0(D3D10DDI_HDEVICE h, const D3D10_DDI_BLEND_DESC *a) { D3D10_1_DDI_BLEND_DESC r = blend10_1(a); return size_blend(h, &r); }
static void APIENTRY create_blend10_0(D3D10DDI_HDEVICE h, const D3D10_DDI_BLEND_DESC *a, D3D10DDI_HBLENDSTATE o, D3D10DDI_HRTBLENDSTATE rt) { D3D10_1_DDI_BLEND_DESC r = blend10_1(a); create_blend(h, &r, o, rt); }
static void APIENTRY relocate10_0(D3D10DDI_HDEVICE h, struct D3D10DDI_DEVICEFUNCS *f) {}
static int is10_0(UINT i) { return i == D3D10_0_DDI_INTERFACE_VERSION || i == D3D10_0_x_DDI_INTERFACE_VERSION || i == D3D10_0_7_DDI_INTERFACE_VERSION; }
static void funcs10_0(D3D10DDI_DEVICEFUNCS *f) {
    D3D10_1DDI_DEVICEFUNCS g;
    funcs10(&g);
    size_t cut = __builtin_offsetof(D3D10_1DDI_DEVICEFUNCS, pfnResourceConvert) / sizeof(void *), n = sizeof *f / sizeof(void *);
    _Static_assert(__builtin_offsetof(D3D10_1DDI_DEVICEFUNCS, pfnResourceConvertRegion) == __builtin_offsetof(D3D10_1DDI_DEVICEFUNCS, pfnResourceConvert) + sizeof(void *), "two together");
    _Static_assert(sizeof(D3D10_1DDI_DEVICEFUNCS) == sizeof(D3D10DDI_DEVICEFUNCS) + 2 * sizeof(void *), "10.0 is 10.1 less two");
    for (size_t i = 0; i < n; i++)
        ((void **)f)[i] = ((void **)&g)[i < cut ? i : i + 2];
    f->pfnRelocateDeviceFuncs = relocate10_0;
    f->pfnCalcPrivateShaderResourceViewSize = size_srv10_0, f->pfnCreateShaderResourceView = create_srv10_0;
    f->pfnCalcPrivateBlendStateSize = size_blend10_0, f->pfnCreateBlendState = create_blend10_0;
}
#else
static int is10(UINT i) { return 0; }
static void funcs10(D3D10_1DDI_DEVICEFUNCS *f) {}
static int is10_0(UINT i) { return 0; }
static void funcs10_0(D3D10DDI_DEVICEFUNCS *f) {}
#endif
// Whether the engine Unity is making this device itself. It plays films on a second device of its own, which must share its pictures with
// the game's. It counts on a video processor for that, except on two makers' cards, and there is none here: the films stay black. Refused
// that device, Unity decodes to memory, which works.
static int by_unity(void) {
    void *at[40];
    HMODULE unity = GetModuleHandleA("UnityPlayer.dll"), d3d11 = GetModuleHandleA("d3d11.dll"), dxgi = GetModuleHandleA("dxgi.dll"), self = 0, m;
    if (!unity)
        return 0;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)by_unity, &self);
    for (int i = 0, n = CaptureStackBackTrace(0, 40, at, 0); i < n; i++) { // the first one outside Direct3D
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at[i], &m))
            return 0;
        if (m != self && m != d3d11 && m != dxgi)
            return m == unity;
    }
    return 0;
}
static SIZE_T APIENTRY size_device(D3D10DDI_HADAPTER h, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *a) { early("sfum: size_device interface %x version %x", a->Interface, a->Version); return sizeof(Dev); }
static HRESULT APIENTRY create_device(D3D10DDI_HADAPTER h, D3D10DDIARG_CREATEDEVICE *a) {
    Dev *v = DEV(a->hDrvDevice);
    early("sfum: create_device interface %x version %x", a->Interface, a->Version);
    if (a->Interface != D3D11_1_DDI_INTERFACE_VERSION && a->Interface != D3D11_0_DDI_INTERFACE_VERSION && a->Interface != D3D11_0_7_DDI_INTERFACE_VERSION && a->Interface != D3D11_0_vista_DDI_INTERFACE_VERSION && !is10(a->Interface) && !is10_0(a->Interface))
        return E_NOINTERFACE;
    int unity = by_unity();
    if (unity && InterlockedCompareExchange(&unity_devices, 0, 0) > 0)
        return DXGI_ERROR_UNSUPPORTED;
    memset(v, 0, sizeof *v);
    v->cb = *a->pKTCallbacks, v->dxgi = a->DXGIBaseDDI.pDXGIBaseCallbacks, v->rt = a->hRTDevice, v->core = a->hRTCoreLayer, v->um = a->p11UMCallbacks, v->adapter = h.pDrvPrivate;
    v->d3d11 = !is10(a->Interface) && !is10_0(a->Interface);
    v->batch = 1, v->fresh = 1;
    if (dead)
        bury(0); // of a device that is gone
    D3DDDICB_CREATECONTEXT c = {0};
    HRESULT e = v->cb.pfnCreateContextCb(v->rt.handle, &c);
    if (e < 0)
        return e;
    v->context = c.hContext;
    v->buf = c.pCommandBuffer, v->max = (c.CommandBufferSize - sizeof(SfHead) - REFS * sizeof(SfRef)) / 4;
    v->list = c.pAllocationList, v->listmax = c.AllocationListSize, v->patch = c.pPatchLocationList;
    if (is10_0(a->Interface))
        funcs10_0(a->pDeviceFuncs);
    else if (is10(a->Interface))
        funcs10(a->p10_1DeviceFuncs);
    else
        for (size_t i = 0; i < sizeof funcs / sizeof(void *); i++) // what is not there is not called, but say so if it is
            ((void **)a->p11DeviceFuncs)[i] = ((void *const *)&funcs)[i] ? ((void *const *)&funcs)[i] : (void *)nothing;
    if (a->Interface == D3D11_1_DDI_INTERFACE_VERSION)
        funcs1(a->p11_1DeviceFuncs);
    DXGI_DDI_BASE_FUNCTIONS f = {present, gamma, set_mode, set_priority, residency, rotate, blt};
    if (a->Interface == D3D11_1_DDI_INTERFACE_VERSION) {
        DXGI1_2_DDI_BASE_FUNCTIONS g = {present, gamma, set_mode, set_priority, residency, rotate, blt, resolve_shared, blt1, offer, reclaim, no_planes, no_range, no_support, no_present};
        *a->DXGIBaseDDI.pDXGIDDIBaseFunctions3 = g;
    } else if (IS_DXGI1_1_BASE_FUNCTIONS(a->Interface, a->Version)) {
        memcpy(a->DXGIBaseDDI.pDXGIDDIBaseFunctions2, &f, sizeof f);
        a->DXGIBaseDDI.pDXGIDDIBaseFunctions2->pfnResolveSharedResource = resolve_shared;
    } else
        *a->DXGIBaseDDI.pDXGIDDIBaseFunctions = f;
#ifdef SAY
    if (!last_dev)
        AddVectoredExceptionHandler(1, fault);
    last_dev = v;
#endif
    say(v, "sfum: device, interface %x version %x flags %x\n", a->Interface, a->Version, a->Flags);
    if (unity)
        v->unity = 1, InterlockedIncrement(&unity_devices);
    return S_OK;
}
static HRESULT APIENTRY close_adapter(D3D10DDI_HADAPTER h) { early("sfum: close_adapter", 0, 0); return S_OK; }
static HRESULT APIENTRY versions(D3D10DDI_HADAPTER h, UINT32 *n, UINT64 *p) {
#ifdef SF_WIN7
    static const UINT64 have[] = {D3D11_0_DDI_SUPPORTED, D3D11_0_7_DDI_SUPPORTED, D3D11_0_vista_DDI_SUPPORTED, D3D10_1_7_DDI_SUPPORTED, D3D10_1_x_DDI_SUPPORTED, D3D10_1_DDI_SUPPORTED, D3D10_0_7_DDI_SUPPORTED, D3D10_0_x_DDI_SUPPORTED, D3D10_0_DDI_SUPPORTED};
#else
    static const UINT64 have[] = {D3D11_1_DDI_SUPPORTED, D3D11_0_DDI_SUPPORTED, D3D11_0_7_DDI_SUPPORTED, D3D11_0_vista_DDI_SUPPORTED};
#endif
    UINT32 k = sizeof have / sizeof *have;
    early("sfum: versions n %x p %x", *n, (unsigned)(UINT_PTR)p);
    if (p) {
        if (*n < k)
            return E_OUTOFMEMORY;
        memcpy(p, have, sizeof have);
    }
    *n = k;
    return S_OK;
}
static HRESULT APIENTRY get_caps(D3D10DDI_HADAPTER h, const D3D10_2DDIARG_GETCAPS *a) {
    if (a->pData)
        memset(a->pData, 0, a->DataSize);
#ifdef SAY
    if (last_dev)
        say(last_dev, "sfum: caps %d\n", a->Type);
#endif
    early("sfum: caps %x size %x", a->Type, a->DataSize);
    switch ((int)a->Type) {
    case D3D11DDICAPS_THREADING: case D3D11_1DDICAPS_D3D11_OPTIONS: case D3D11_1DDICAPS_ARCHITECTURE_INFO: case D3D11_1DDICAPS_SHADER_MIN_PRECISION_SUPPORT: return S_OK; // none of it
    case D3D11DDICAPS_SHADER: ((D3D11DDI_SHADER_CAPS *)a->pData)->Caps = D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X; return S_OK;
    case D3D11DDICAPS_3DPIPELINESUPPORT: ((D3D11DDI_3DPIPELINESUPPORT_CAPS *)a->pData)->Caps = 1 << D3D11DDI_3DPIPELINELEVEL_10_0 | 1 << D3D11DDI_3DPIPELINELEVEL_10_1 | 1 << D3D11DDI_3DPIPELINELEVEL_11_0; return S_OK;
    }
    return E_INVALIDARG;
}
#if defined SAY && defined SF_WIN7 // a fault before any device: the modules and offsets on the stack, to c:\sf\umd7.log
static LONG CALLBACK fault7(EXCEPTION_POINTERS *x) {
    static LONG busy;
    if (x->ExceptionRecord->ExceptionCode >> 28 != 0xc || InterlockedExchange(&busy, 1))
        return 0;
#ifdef _WIN64
    UINT_PTR *s = (UINT_PTR *)x->ContextRecord->Rsp;
#else
    UINT_PTR *s = (UINT_PTR *)x->ContextRecord->Esp;
#endif
    UINT_PTR *top = (UINT_PTR *)((NT_TIB *)NtCurrentTeb())->StackBase;
    early("sfum: fault %x at %x", x->ExceptionRecord->ExceptionCode, (unsigned)(UINT_PTR)x->ExceptionRecord->ExceptionAddress);
    for (int i = -1, shown = 0; i < 600 && s + i < top && shown < 30; i++) {
        UINT_PTR p = i < 0 ? (UINT_PTR)x->ExceptionRecord->ExceptionAddress : s[i];
        MEMORY_BASIC_INFORMATION m;
        char n[300];
        if (p < 0x10000 || !VirtualQuery((void *)p, &m, sizeof m) || m.Type != MEM_IMAGE || !(m.Protect & 0xf0))
            continue;
        DWORD k = GetModuleFileNameA((HMODULE)m.AllocationBase, n, 300), j = k;
        while (j && n[j - 1] != '\\')
            j--;
        char line[100], *q = line;
        for (DWORD c = j; c < k && q < line + 40; c++)
            *q++ = n[c] == '%' ? '_' : n[c];
        const char *t = "+%x slot %x";
        while (*t)
            *q++ = *t++;
        *q = 0;
        early(line, (unsigned)(p - (UINT_PTR)m.AllocationBase), (unsigned)i);
        shown++;
    }
    return 0;
}
#endif
#ifdef SF_WIN7 // Windows 7 can call a Direct3D 9 device of ours after the adapter that loaded this file closed and unloaded it: stay loaded
static void pin(void) {
    static LONG once;
    HMODULE m;
    if (!InterlockedExchange(&once, 1))
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCSTR)pin, &m);
}
#else
#define pin() ((void)0)
#endif
__declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *a) {
    pin();
#if defined SAY && defined SF_WIN7
    { static LONG once; if (!InterlockedExchange(&once, 1)) AddVectoredExceptionHandler(1, fault7); }
#endif
    early("sfum: OpenAdapter10_2 interface %x version %x", a->Interface, a->Version);
    a->hAdapter.pDrvPrivate = a->hRTAdapter.handle;
    a->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = size_device;
    a->pAdapterFuncs_2->pfnCreateDevice = create_device;
    a->pAdapterFuncs_2->pfnCloseAdapter = close_adapter;
    a->pAdapterFuncs_2->pfnGetSupportedVersions = versions;
    a->pAdapterFuncs_2->pfnGetCaps = get_caps;
#ifndef SF_WIN7 // not tried there
    ULONG says = 0;
    D3DDDICB_QUERYADAPTERINFO q = {&says, sizeof says};
    if (a->pAdapterCallbacks && a->pAdapterCallbacks->pfnQueryAdapterInfoCb && SUCCEEDED(a->pAdapterCallbacks->pfnQueryAdapterInfoCb(a->hRTAdapter.handle, &q)))
        features = says >> 8;
#endif
    early("sfum: OpenAdapter10_2 done %x", 0, 0);
    return S_OK;
}
__declspec(dllexport) HRESULT APIENTRY OpenAdapter10(D3D10DDIARG_OPENADAPTER *a) { return E_NOINTERFACE; }

#include "sfum9.c"
