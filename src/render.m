// SPDX-License-Identifier: GPL-3.0-only
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include "mmu.h"
#include "pc.h"
#include "render.h"
#include "sm4.h"
#include "sm3.h"
#include "geo.h"
#include "snap.h"
#include "../drv/sfgpu.h"

static int stats;
static int log_; // GPU_LOG: 1 what goes wrong, 2 every submission, 3 every command
#define LOG(l, ...) do { if (log_ >= (l)) fprintf(stderr, __VA_ARGS__); } while (0)

static struct {
    _Atomic u64 lib_count, lib_ns, lib_max_ns, lib_fail;
    _Atomic u64 dynlib_ns, dynlib_mode; // mode: 0 disabled, 1 compiled, 2 cached, 3 failed/fallback
    _Atomic u64 rps_count, rps_ns, rps_max_ns, rps_fail;
    _Atomic u64 cps_count, cps_ns, cps_max_ns, cps_fail;
    _Atomic u64 cache_hit, preflight_queued, preflight_ready, preflight_waited;
    _Atomic u64 fence_wait_ns, fence_wait_max_ns, fence_sub_max_ns;
    _Atomic u64 last_report_ns;
} sstat;

static void stat_max(_Atomic u64 *dst, u64 v) {
    u64 cur = atomic_load_explicit(dst, memory_order_relaxed);
    while (v > cur && !atomic_compare_exchange_weak_explicit(dst, &cur, v, memory_order_relaxed, memory_order_relaxed))
        ;
}
static int shaderstat_on(void) {
    static dispatch_once_t once;
    static int val;
    dispatch_once(&once, ^{
        val = getenv("SF_SHADERSTAT") && !strcmp(getenv("SF_SHADERSTAT"), "1");
    });
    return val;
}
static int no_dynlib_on(void) {
    static dispatch_once_t once;
    static int val;
    dispatch_once(&once, ^{
        val = getenv("SF_NO_DYNLIB") && !strcmp(getenv("SF_NO_DYNLIB"), "1");
    });
    return val;
}
static void shaderstat_dump(const char *why) {
    static const char *const modes[] = {"off", "compiled", "cached", "fallback"};
    u64 mode = atomic_load_explicit(&sstat.dynlib_mode, memory_order_relaxed);
    u64 lc = atomic_load_explicit(&sstat.lib_count, memory_order_relaxed);
    u64 ln = atomic_load_explicit(&sstat.lib_ns, memory_order_relaxed);
    u64 lm = atomic_load_explicit(&sstat.lib_max_ns, memory_order_relaxed);
    u64 lf = atomic_load_explicit(&sstat.lib_fail, memory_order_relaxed);
    u64 rc = atomic_load_explicit(&sstat.rps_count, memory_order_relaxed);
    u64 rn = atomic_load_explicit(&sstat.rps_ns, memory_order_relaxed);
    u64 rm = atomic_load_explicit(&sstat.rps_max_ns, memory_order_relaxed);
    u64 rf = atomic_load_explicit(&sstat.rps_fail, memory_order_relaxed);
    u64 cc = atomic_load_explicit(&sstat.cps_count, memory_order_relaxed);
    u64 cn = atomic_load_explicit(&sstat.cps_ns, memory_order_relaxed);
    u64 cm = atomic_load_explicit(&sstat.cps_max_ns, memory_order_relaxed);
    u64 cf = atomic_load_explicit(&sstat.cps_fail, memory_order_relaxed);
    fprintf(stderr,
            "shaderstat (%s): dynlib=%s (%.2f ms) | lib=%llu avg=%.2f ms max=%.2f ms fail=%llu | "
            "rps=%llu avg=%.2f ms max=%.2f ms fail=%llu | cps=%llu avg=%.2f ms max=%.2f ms fail=%llu | "
            "pipe cache_hit=%llu preflight_queued=%llu preflight_ready=%llu preflight_waited=%llu | "
            "fence_stall_total=%.2f ms fence_stall_max=%.2f ms submit_max=%.2f ms\n",
            why, modes[mode < 4 ? mode : 0], atomic_load_explicit(&sstat.dynlib_ns, memory_order_relaxed) / 1e6,
            lc, lc ? ln / 1e6 / lc : 0., lm / 1e6, lf,
            rc, rc ? rn / 1e6 / rc : 0., rm / 1e6, rf,
            cc, cc ? cn / 1e6 / cc : 0., cm / 1e6, cf,
            atomic_load_explicit(&sstat.cache_hit, memory_order_relaxed),
            atomic_load_explicit(&sstat.preflight_queued, memory_order_relaxed),
            atomic_load_explicit(&sstat.preflight_ready, memory_order_relaxed),
            atomic_load_explicit(&sstat.preflight_waited, memory_order_relaxed),
            atomic_load_explicit(&sstat.fence_wait_ns, memory_order_relaxed) / 1e6,
            atomic_load_explicit(&sstat.fence_wait_max_ns, memory_order_relaxed) / 1e6,
            atomic_load_explicit(&sstat.fence_sub_max_ns, memory_order_relaxed) / 1e6);
}
static void log_body(const char *s) { // each line of guest-generated text carries the prefix too
    if (!*s)
        return;
    fprintf(stderr, "gpu: ");
    for (; *s; s++) {
        fputc(*s, stderr);
        if (*s == '\n' && s[1])
            fprintf(stderr, "gpu: ");
    }
    if (s[-1] != '\n')
        fputc('\n', stderr);
}
static CPU *cpu;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static SfShared *sh;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER, donecv = PTHREAD_COND_INITIALIZER, idlecv = PTHREAD_COND_INITIALIZER;
static int bell, running, busy;
static u32 flip_want, flip_have;
static _Atomic int irq;
static u64 ring_pa;           // the guest physical address of the command ring
static u32 ring_lo;
static u64 serial = 1;        // of the submission being encoded
static _Atomic u64 done;      // the last that the GPU finished
static u64 gart[SF_APERTURE_SIZE / SF_PAGE];
static struct { u64 submits, commands, draws, passes, uploads, pipes, odd; } st;
static struct { u8 *p; u32 w, h, pitch; } scr;

/* ---- guest memory ---- */
static u8 *guest(u64 pa) { return is_mem(cpu, pa) ? cpu->ram + pa : 0; }
static void linear(u64 addr, void *b, u64 n, int to_guest) { // through the aperture
    while (n) {
        u64 at = addr - SF_APERTURE_BASE, k = SF_PAGE - (at & (SF_PAGE - 1));
        if (k > n)
            k = n;
        u64 pfn = at < SF_APERTURE_SIZE ? gart[at / SF_PAGE] : 0;
        u8 *p = pfn ? guest(pfn << 12) : 0;
        if (p && to_guest)
            ram_write(cpu, (pfn << 12) + (at & (SF_PAGE - 1)), b, k);
        else if (p)
            memcpy(b, p + (at & (SF_PAGE - 1)), k);
        else {
            LOG(1, "gpu: nothing at aperture %llx\n", at);
            if (!to_guest)
                memset(b, 0, k);
        }
        addr += k, b = (u8 *)b + k, n -= k;
    }
}

/* ---- buffers' storage: small pieces of larger ones, which are used again once the GPU is through ---- */
@interface Chunk : NSObject {
@public
    id<MTLBuffer> b;
    u8 *base; // shared mapping lives as long as the chunk owns b
    u32 pos, idle;
    _Atomic int live;
    u64 use;
}
@end
@implementation Chunk
@end
enum { CHUNK = 4 << 20 };
static NSMutableArray<Chunk *> *chunks;
static Chunk *chunk_now;
@interface Store : NSObject {
@public
    id<MTLBuffer> b;
    Chunk *c;
    u32 off;
    u64 use; // the last submission that uses it
}
@end
@implementation Store
- (void)dealloc {
    if (!c)
        return;
    if (use > done) // else this may be another thread
        c->use = MAX(c->use, use);
    c->live--;
}
@end
// The caller owns s (new wrapper or r->s) throughout placement.
static int place_store(Store *__unsafe_unretained s, u64 n, int own) {
    if (!n)
        n = 16;
    if (own || n > 256 << 10) {
        s->b = [dev newBufferWithLength:(n + 15) & ~15ull options:MTLResourceStorageModeShared];
        return s->b != nil;
    }
    u32 k = (u32)(n + 255) & ~255u;
    if (!chunk_now || chunk_now->pos + k > CHUNK) {
        chunk_now = nil;
        for (Chunk *c in chunks)
            if (!c->live && c->use <= done) {
                chunk_now = c, c->pos = 0;
                break;
            }
        if (!chunk_now) {
            chunk_now = [Chunk new];
            chunk_now->b = [dev newBufferWithLength:CHUNK options:MTLResourceStorageModeShared];
            chunk_now->base = chunk_now->b.contents;
            [chunks addObject:chunk_now];
        }
    }
    // A resource owns its Store wrapper. Retire the old slice, keeping the
    // chunk live until all commands referencing its offsets have completed.
    if (s->c && s->use > done)
        s->c->use = MAX(s->c->use, s->use);
    if (s->c != chunk_now) {
        if (s->c) s->c->live--;
        chunk_now->live++;
        s->c = chunk_now, s->b = chunk_now->b;
    }
    s->use = 0, s->off = chunk_now->pos;
    chunk_now->pos += k;
    return 1;
}
static Store *store(u64 n, int own) {
    Store *s = [Store new];
    return place_store(s, n, own) ? s : nil;
}
static void trim_chunks(void) { // free excess chunks after many idle submissions
    enum { CHUNK_KEEP = 4, CHUNK_IDLE = 128 };
    if (chunks.count <= CHUNK_KEEP) return;
    u32 keep = 0;
    u64 d = done;
    for (NSUInteger i = 0; i < chunks.count;) {
        Chunk *c = chunks[i];
        if (c == chunk_now || c->live || c->use > d) {
            c->idle = 0, i++;
            continue;
        }
        if (++keep <= CHUNK_KEEP) {
            c->idle = 0, i++;
            continue;
        }
        if (++c->idle >= CHUNK_IDLE)
            [chunks removeObjectAtIndex:i];
        else
            i++;
    }
}
// The calling resource or staging owner keeps the Store and its buffer alive.
static u8 *bytes(Store *__unsafe_unretained s) { return s->c ? s->c->base + s->off : s->b.contents; }

/* ---- objects ---- */
typedef struct { MTLPixelFormat f, rt; uint8_t type, bytes; } Fmt; // type: what a shader reads, 3 int, 4 uint, 5 float
static Fmt format(u32 f) {
#define M(x) MTLPixelFormat##x
    switch (f) {
    case 1: case 2: return (Fmt){M(RGBA32Float), M(RGBA32Float), 5, 16};
    case 3: return (Fmt){M(RGBA32Uint), M(RGBA32Uint), 4, 16};
    case 4: return (Fmt){M(RGBA32Sint), M(RGBA32Sint), 3, 16};
    case 9: case 10: return (Fmt){M(RGBA16Float), M(RGBA16Float), 5, 8};
    case 11: return (Fmt){M(RGBA16Unorm), M(RGBA16Unorm), 5, 8};
    case 12: return (Fmt){M(RGBA16Uint), M(RGBA16Uint), 4, 8};
    case 13: return (Fmt){M(RGBA16Snorm), M(RGBA16Snorm), 5, 8};
    case 14: return (Fmt){M(RGBA16Sint), M(RGBA16Sint), 3, 8};
    case 15: case 16: return (Fmt){M(RG32Float), M(RG32Float), 5, 8};
    case 17: return (Fmt){M(RG32Uint), M(RG32Uint), 4, 8};
    case 18: return (Fmt){M(RG32Sint), M(RG32Sint), 3, 8};
    case 19: case 20: case 21: return (Fmt){M(Depth32Float_Stencil8), M(Depth32Float_Stencil8), 5, 8};
    case 22: return (Fmt){M(X32_Stencil8), M(X32_Stencil8), 4, 8};
    case 23: case 24: return (Fmt){M(RGB10A2Unorm), M(RGB10A2Unorm), 5, 4};
    case 25: return (Fmt){M(RGB10A2Uint), M(RGB10A2Uint), 4, 4};
    case 26: return (Fmt){M(RG11B10Float), M(RG11B10Float), 5, 4};
    case 27: case 28: return (Fmt){M(RGBA8Unorm), M(RGBA8Unorm), 5, 4};
    case 29: return (Fmt){M(RGBA8Unorm_sRGB), M(RGBA8Unorm_sRGB), 5, 4};
    case 30: return (Fmt){M(RGBA8Uint), M(RGBA8Uint), 4, 4};
    case 31: return (Fmt){M(RGBA8Snorm), M(RGBA8Snorm), 5, 4};
    case 32: return (Fmt){M(RGBA8Sint), M(RGBA8Sint), 3, 4};
    case 33: case 34: return (Fmt){M(RG16Float), M(RG16Float), 5, 4};
    case 35: return (Fmt){M(RG16Unorm), M(RG16Unorm), 5, 4};
    case 36: return (Fmt){M(RG16Uint), M(RG16Uint), 4, 4};
    case 37: return (Fmt){M(RG16Snorm), M(RG16Snorm), 5, 4};
    case 38: return (Fmt){M(RG16Sint), M(RG16Sint), 3, 4};
    case 39: case 41: return (Fmt){M(R32Float), M(R32Float), 5, 4};
    case 40: return (Fmt){M(Depth32Float), M(Depth32Float), 5, 4};
    case 42: return (Fmt){M(R32Uint), M(R32Uint), 4, 4};
    case 43: return (Fmt){M(R32Sint), M(R32Sint), 3, 4};
    case 44: case 45: case 46: return (Fmt){M(Depth32Float_Stencil8), M(Depth32Float_Stencil8), 5, 4};
    case 47: return (Fmt){M(X32_Stencil8), M(X32_Stencil8), 4, 4};
    case 48: case 49: return (Fmt){M(RG8Unorm), M(RG8Unorm), 5, 2};
    case 50: return (Fmt){M(RG8Uint), M(RG8Uint), 4, 2};
    case 51: return (Fmt){M(RG8Snorm), M(RG8Snorm), 5, 2};
    case 52: return (Fmt){M(RG8Sint), M(RG8Sint), 3, 2};
    case 53: case 54: return (Fmt){M(R16Float), M(R16Float), 5, 2};
    case 55: return (Fmt){M(Depth16Unorm), M(Depth16Unorm), 5, 2};
    case 56: return (Fmt){M(R16Unorm), M(R16Unorm), 5, 2};
    case 57: return (Fmt){M(R16Uint), M(R16Uint), 4, 2};
    case 58: return (Fmt){M(R16Snorm), M(R16Snorm), 5, 2};
    case 59: return (Fmt){M(R16Sint), M(R16Sint), 3, 2};
    case 60: case 61: return (Fmt){M(R8Unorm), M(R8Unorm), 5, 1};
    case 62: return (Fmt){M(R8Uint), M(R8Uint), 4, 1};
    case 63: return (Fmt){M(R8Snorm), M(R8Snorm), 5, 1};
    case 64: return (Fmt){M(R8Sint), M(R8Sint), 3, 1};
    case 65: return (Fmt){M(A8Unorm), M(A8Unorm), 5, 1};
    case 67: return (Fmt){M(RGB9E5Float), M(RGB9E5Float), 5, 4};
    case 70: case 71: return (Fmt){M(BC1_RGBA), 0, 5, 8};
    case 72: return (Fmt){M(BC1_RGBA_sRGB), 0, 5, 8};
    case 73: case 74: return (Fmt){M(BC2_RGBA), 0, 5, 16};
    case 75: return (Fmt){M(BC2_RGBA_sRGB), 0, 5, 16};
    case 76: case 77: return (Fmt){M(BC3_RGBA), 0, 5, 16};
    case 78: return (Fmt){M(BC3_RGBA_sRGB), 0, 5, 16};
    case 79: case 80: return (Fmt){M(BC4_RUnorm), 0, 5, 8};
    case 81: return (Fmt){M(BC4_RSnorm), 0, 5, 8};
    case 82: case 83: return (Fmt){M(BC5_RGUnorm), 0, 5, 16};
    case 84: return (Fmt){M(BC5_RGSnorm), 0, 5, 16};
    case 85: return (Fmt){M(B5G6R5Unorm), M(B5G6R5Unorm), 5, 2};
    case 86: return (Fmt){M(BGR5A1Unorm), M(BGR5A1Unorm), 5, 2};
    case 115: return (Fmt){M(ABGR4Unorm), 0, 5, 2}; // its letters are turned: see view_texture
    case 87: case 88: case 90: case 92: return (Fmt){M(BGRA8Unorm), M(BGRA8Unorm), 5, 4};
    case 91: case 93: return (Fmt){M(BGRA8Unorm_sRGB), M(BGRA8Unorm_sRGB), 5, 4};
    case 94: case 95: return (Fmt){M(BC6H_RGBUfloat), 0, 5, 16};
    case 96: return (Fmt){M(BC6H_RGBFloat), 0, 5, 16};
    case 97: case 98: return (Fmt){M(BC7_RGBAUnorm), 0, 5, 16};
    case 99: return (Fmt){M(BC7_RGBAUnorm_sRGB), 0, 5, 16};
    }
    return (Fmt){0};
#undef M
}
static int is_depth(MTLPixelFormat f) { return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatX32_Stencil8; }
static int has_stencil(MTLPixelFormat f) { return f == MTLPixelFormatDepth32Float_Stencil8; }
// DXGI view families. Equal byte counts alone do not make compatible views.
static u32 family(u32 f) {
    static const u8 ranges[][2] = {
        {1,4}, {9,14}, {15,18}, {19,22}, {23,25}, {27,32}, {33,38}, {39,43},
        {44,47}, {48,52}, {53,59}, {60,64}, {70,72}, {73,75}, {76,78}, {79,81},
        {82,84}, {94,96}, {97,99}
    };
    if (f == 90 || f == 91) return 87;
    if (f == 92 || f == 93) return 88;
    for (unsigned i = 0; i < sizeof ranges / sizeof *ranges; i++)
        if (f >= ranges[i][0] && f <= ranges[i][1])
            return ranges[i][0];
    return f;
}
static int castable(u32 base, u32 view) {
    if (!format(base).f || !format(view).f || family(base) != family(view))
        return 0;
    // Depth storage is selected by bind flags. Never reinterpret colour storage as depth.
    if (base == view) return 1;
    if (base == 40 || base == 55 || view == 40 || view == 55) return 0;
    return base != 22 && base != 47;
}
static int swz_channels(u32 format, u32 kind, u32 flags, MTLTextureSwizzle *c) { // 1: swizzled, 0: plain, -1: bad flags
    int x8 = (format == 88 || format == 92 || format == 93) && kind == SFV_SRV;
    u32 sw = kind == SFV_SRV ? flags >> 8 & 4095 : 0;
    int turned = kind == SFV_SRV && format == 115;
    int stencil = kind == SFV_SRV && (format == 22 || format == 47); // Direct3D's is the second channel, Metal's the first
    if (!x8 && !sw && !turned && !stencil)
        return 0;
    static const MTLTextureSwizzle map[] = {0, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha, MTLTextureSwizzleZero, MTLTextureSwizzleOne};
    for (int i = 0; i < 4; i++) {
        int j = sw >> (3 * i) & 7;
        if (j == 7)
            return -1;
        if (!j)
            j = i + 1;
        if (stencil && j < 5)
            j = j <= 2 ? 1 : j + 2;
        c[i] = map[x8 && j == 4 ? 6 : turned && j < 5 ? j % 4 + 1 : j];
    }
    return 1;
}

@interface Res : NSObject {
@public
    SfDesc d;
    u32 alloc;            // its number, or 0
    int lin, own;         // lin: in the guest's memory
    u64 addr, size;       // lin
    id<MTLTexture> t;
    MTLPixelFormat f;
    id<MTLBuffer> cursor; // DrawAuto arguments followed by the stream-output byte offset
    Store *s;             // a buffer's contents
    Store *spare[8];      // what it had before and may have again, see renew()
    u32 nspare;
    u64 bound;            // generation of the last full render binding
    u32 bindings;         // D_FULL for aliases, otherwise the CB slots
    int gpu;              // the GPU wrote to them
    u64 wrote;            // in which command buffer it last did
    int target;           // was cleared or drawn to at some time, for runs_ahead: bind need not say so
    u64 gen, seen, back;  // gen: changes with the storage; seen: submission in which lin was last read; back: the last that writes to lin
}
@end
static _Atomic u64 spare_bytes; // of all resources
@implementation Res
- (void)dealloc {
    spare_bytes -= nspare * size;
}
@end
@interface RView : NSObject {
@public
    Res *r;
    u32 kind, format, dim, mip, mips, layer, layers, flags;
    Store *count;         // a UAV's hidden counter
    id<MTLTexture> t[12]; // for each dimension that a shader declares; 0: as a target
    u64 gen;
}
@end
@implementation RView
@end
typedef struct {
    u32 raster, stride[4], stream[4], used, n, component[128];
} SoDecl;
@interface Shader : NSObject {
@public
    u32 uints, ints; // vertex inputs that are whole numbers
    int stage, bad;
    NSData *so;
    id<MTLComputePipelineState> kernel;
    NSMutableDictionary *kernels;
    u32 *code, words, nsig;
    SmSig sig[32];
    SmInfo info;
    u32 num;
    NSMutableDictionary<NSData *, id> *var;
    NSMutableDictionary<NSData *, id> *whole; // pixel shader functions with the helpers inlined; under @synchronized(self)
}
@end
@implementation Shader
- (void)dealloc { free(code); }
@end
@interface RState : NSObject { // a layout, blend, depth, rasterizer or sampler state, or a query
@public
    u32 op, num, n, w[16 * 6];
    id m, white, nearest;          // a sampler with a border colour that Metal does not have: without one, and with a white one
    NSMutableArray *parts;
}
@end
@implementation RState
@end
static u32 nums;

@interface RAlloc : NSObject {
@public
    SfAlloc a;
    Res *r;
}
@end
@implementation RAlloc
@end
static NSMutableDictionary<NSNumber *, RAlloc *> *allocs;

enum { OBJ_MAX = 1 << 20 };
typedef struct { id<MTLTexture> t; int plane; u32 kind; double v[4]; } Clear; // plane: of a 3D texture, or -1
 // kind: 0 colour, 1 depth, 2 stencil, 3 both
// Sparse handle table. ARC owns both levels, including objects replaced by rotation.
enum { PAGE_SLOTS = 1024 };
@interface HandlePage : NSObject {
@public
    id slot[PAGE_SLOTS];
    u64 views[PAGE_SLOTS / 64]; // which slots hold a view: SFC_ROTATE looks for them once a frame
}
@end
@implementation HandlePage
@end
static void put_slot(HandlePage *__unsafe_unretained page, u32 k, id o) {
    page->slot[k] = o;
    u64 bit = 1ull << (k & 63);
    if ([o isKindOfClass:[RView class]])
        page->views[k / 64] |= bit;
    else
        page->views[k / 64] &= ~bit;
}
@interface Ctx : NSObject {
@public
    Ctx *base; // only on a submission scan
    NSMutableDictionary *streams; // pending stream-output declarations by shader number
    int cpu_visible;
    int handle_full;
    NSMutableIndexSet *imports;
    u32 num;
    HandlePage *pages[OBJ_MAX / PAGE_SLOTS];
    Res *vb[16], *ib, *so[4];
    NSMutableArray<RState *> *statistics;
    u32 vbs[16], vbo[16], ibf, ibo, topo;
    RState *layout, *blend, *depth, *raster, *samp[6][16];
    Shader *sh[6];
    Res *cb[6][14];
    u8 attr9[16]; // Direct3D 9: which of the vertex shader's registers an element of the layout goes to, 255 none
    u32 cbo[6][14], cbn[6][14]; // which part of it, in bytes
    RView *srv[6][128], *uav[6][8], *rtv[8], *dsv;
    u32 nrt, stref, smask, nvp, nsc;
    float bf[4];
    MTLViewport vp[16];
    MTLScissorRect sc[16];
    u32 dirty;
    int nine;
    Sf9Shadow shadow;
    Store *constant9[3];
    u32 changed9;
    NSMutableData *blob;
    NSMutableArray<RState *> *queries; // running ones that count
}
@end
@implementation Ctx
@end
static NSMutableDictionary<NSNumber *, Ctx *> *ctxs;
// Older suspended machines do not list everything that a context imported.
static void imported(Ctx *c, id o) {
    Res *r = [o isKindOfClass:[RView class]] ? ((RView *)o)->r : [o isKindOfClass:[Res class]] ? (Res *)o : nil;
    if (!r || !r->alloc)
        return;
    if (!c->imports)
        c->imports = [NSMutableIndexSet indexSet];
    [c->imports addIndex:r->alloc];
}
static Ctx *g;
static int scanning; // only on the GPU thread, with private bindings and handle overrides
static NSMutableDictionary *planned; // immutable objects made by the scan, by command address
// Bit zero also means full state in nine.h and expand.h. Remaining bits
// track 14 slots each for PS and VS on the current render encoder.
enum { D_FULL = 1 };
static u32 cb_bit(int stage, int slot) { return 2u << (14 * stage + slot); }
static u64 binding_gen;
static u32 vertex_slots; // layout slots written after shader bindings
// The active context owns the binding being marked.
static void track(Res *__unsafe_unretained r, u32 bits) {
    if (r->bound != binding_gen)
        r->bound = binding_gen, r->bindings = 0;
    r->bindings |= bits;
}
static struct SizeCache {
    u32 shader, len, words[SM_SIZES];
} size_cache[2];

/* ---- encoding ---- */
@interface Sub : NSObject { // a submission
@public
    u32 fence, has, preempt, display;
    u32 following, has_following;
    u64 serial;
    int finished;
    NSMutableArray<void (^)(void)> *after; // on the GPU's completion, in order
}
@end
@implementation Sub
@end
static NSMutableArray<Sub *> *fifo;
static Sub *now;
static id<MTLCommandBuffer> cmd;
static id<MTLRenderCommandEncoder> re;
static id<MTLBlitCommandEncoder> be;
static id<MTLComputeCommandEncoder> ce;
static Clear clears[16];
static int nclear;
static id<MTLTexture> pass_rt[8], pass_ds;
static u32 pass_w, pass_h, pass_samples;
static Store *vis;
static u32 visn;
static id<MTLBuffer> zeros;

// Strong identities cannot be recycled if the guest destroys a bound handle.
// Drop them together when the encoder ends. setBytes replaces a buffer slot.
static struct RenderBindings {
    struct BufferSlot { id<MTLBuffer> buffer; NSUInteger offset; } slots[2][31];
    id<MTLRenderPipelineState> pipeline;
    id<MTLDepthStencilState> depth;
    u32 raster[7], stencil;
    float blend[4];
    MTLViewport vp[16];
    MTLScissorRect sc[16];
    int count;
} bound;

// The source Store, replay entry or global fallback owns b through this call.
static inline void render_buffer(int stage, id<MTLBuffer> __unsafe_unretained b, NSUInteger off, unsigned i) {
    struct BufferSlot *slot = &bound.slots[stage][i];
    if (slot->buffer != b || !b) {
        if (stage == SM_VS) [re setVertexBuffer:b offset:off atIndex:i];
        else [re setFragmentBuffer:b offset:off atIndex:i];
        slot->buffer = b;
    } else if (slot->offset != off) {
        if (stage == SM_VS) [re setVertexBufferOffset:off atIndex:i];
        else [re setFragmentBufferOffset:off atIndex:i];
    } else return;
    slot->offset = off;
}

static u32 unsent; // scratch memory (expand.h) used by the command buffer being encoded
static u32 npatches; // tessellated patches in the command buffer being encoded
static int split;  // expand.h sent a part of this submission ahead, and the GPU may still be at it
static u64 cmds;    // how many command buffers there were, for gpu_wrote
// Tessellation's compute work goes into a command buffer of its own that runs before cmd, so that the render pass
// need not end for every draw. Only for draws that read nothing that cmd itself writes (written_here).
static id<MTLCommandBuffer> ahead_cmd;
static id<MTLComputeCommandEncoder> ahead_ce;
// cmd may finish while the work ahead still runs, as nothing in cmd need use its results. So what waits for the GPU
// waits for both, and for the ones before.
@interface Round : NSObject {
@public
    int left; // round_mu held: how many are still to finish
    NSMutableArray<void (^)(void)> *then;
}
@end
@implementation Round
@end
static Round *this_round, *last_round;
static pthread_mutex_t round_mu = PTHREAD_MUTEX_INITIALIZER;
static void round_less(Round *r) {
    NSArray *then = nil;
    pthread_mutex_lock(&round_mu);
    if (!--r->left)
        then = r->then, r->then = nil;
    pthread_mutex_unlock(&round_mu);
    for (void (^f)(void) in then)
        f();
}
static void count_in(id<MTLCommandBuffer> c, Round *r) {
    pthread_mutex_lock(&round_mu);
    r->left++;
    pthread_mutex_unlock(&round_mu);
    [c addCompletedHandler:^(id<MTLCommandBuffer> b) {
        if (b.status == MTLCommandBufferStatusError)
            LOG(0, "gpu: %s\n", b.error.localizedDescription.UTF8String);
        round_less(r);
    }];
}
static id<MTLCommandBuffer> cb(void) {
    if (!cmd) {
        cmd = [queue commandBuffer], unsent = npatches = 0, cmds++;
        if (!cmd)
            return nil; // a round of nothing would hold up every later one
        Round *r = [Round new], *before = last_round;
        r->then = [NSMutableArray array];
        count_in(cmd, r);
        pthread_mutex_lock(&round_mu);
        if (before && before->left) {
            r->left++;
            [before->then addObject:^{ round_less(r); }];
        }
        pthread_mutex_unlock(&round_mu);
        this_round = last_round = r;
    }
    return cmd;
}
static void when_done(void (^f)(void)) { // once cmd, which is not sent yet, and all work before it are finished
    cb(); // without a new one, the round before is what there is to wait for
    pthread_mutex_lock(&round_mu);
    int wait = last_round && last_round->left;
    if (wait)
        [last_round->then addObject:f];
    pthread_mutex_unlock(&round_mu);
    if (!wait)
        f();
}
static id<MTLComputeCommandEncoder> ahead(void) {
    if (!cb())
        return nil;
    if (!ahead_cmd) {
        ahead_cmd = [queue commandBuffer];
        if (!ahead_cmd)
            return nil; // the work then goes into cmd, before the draw
        count_in(ahead_cmd, this_round);
    }
    if (!ahead_ce)
        ahead_ce = [ahead_cmd computeCommandEncoder];
    return ahead_ce;
}
static void send(void) { // cmd, and what must run before it
    if (ahead_ce)
        [ahead_ce endEncoding], ahead_ce = nil;
    if (ahead_cmd)
        [ahead_cmd commit], ahead_cmd = nil;
    [cmd commit];
}
static void forget_commands(void) { // that are never sent
    cmd = nil, be = nil, ce = nil, re = nil, ahead_cmd = nil, ahead_ce = nil;
    this_round = last_round = nil;
}
static int nreplay;
static void flush_geo(void);
static void end_enc(void) {
    if (nreplay) flush_geo();
    if (re) {
        [re endEncoding], re = nil;
        bound = (struct RenderBindings){0};
    }
    if (be)
        [be endEncoding], be = nil;
    if (ce) {
        [ce endEncoding];
        if (ce == ahead_ce)
            ahead_ce = nil;
        ce = nil;
    }
    if (g)
        g->dirty = 1;
}
static void set_clear(MTLRenderPassDescriptor *p, int k, const Clear *c) {
    if (c->kind == 0) {
        p.colorAttachments[k].loadAction = MTLLoadActionClear;
        p.colorAttachments[k].clearColor = MTLClearColorMake(c->v[0], c->v[1], c->v[2], c->v[3]);
    }
    if (c->kind & 1)
        p.depthAttachment.loadAction = MTLLoadActionClear, p.depthAttachment.clearDepth = c->v[0];
    if (c->kind & 2)
        p.stencilAttachment.loadAction = MTLLoadActionClear, p.stencilAttachment.clearStencil = (u32)c->v[1];
}
static void attach_depth(MTLRenderPassDescriptor *p, id<MTLTexture> t) {
    p.depthAttachment.texture = t;
    p.depthAttachment.loadAction = MTLLoadActionLoad, p.depthAttachment.storeAction = MTLStoreActionStore;
    if (has_stencil(t.pixelFormat)) {
        p.stencilAttachment.texture = t;
        p.stencilAttachment.loadAction = MTLLoadActionLoad, p.stencilAttachment.storeAction = MTLStoreActionStore;
    }
}
static void flush_clears(void) { // those that no pass took
    for (int i = 0; i < nclear; i++) {
        MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
        if (clears[i].kind)
            attach_depth(p, clears[i].t);
        else
            p.colorAttachments[0].texture = clears[i].t, p.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (clears[i].plane >= 0)
            p.colorAttachments[0].depthPlane = clears[i].plane;
        else if (clears[i].t.arrayLength > 1 || clears[i].t.textureType == MTLTextureType3D)
            p.renderTargetArrayLength = clears[i].t.textureType == MTLTextureType3D ? clears[i].t.depth : clears[i].t.arrayLength;
        set_clear(p, 0, &clears[i]);
        [[cb() renderCommandEncoderWithDescriptor:p] endEncoding];
        clears[i].t = nil;
        st.passes++;
    }
    nclear = 0;
}
static id<MTLBlitCommandEncoder> blit(void) {
    if (!be || nclear) {
        end_enc();
        flush_clears();
        be = [cb() blitCommandEncoder];
    }
    return be;
}
// Last outstanding synchronous submission, protected by mu. It remains
// a barrier even while drain has removed it from fifo to run writebacks.
static Sub *barrier;
static void signal_fence(u32 fence, int preempt) { // mu held
    if (preempt)
        sh->preempt_last = sh->fence, sh->preempt = fence;
    else
        sh->fence = fence;
    atomic_thread_fence(memory_order_seq_cst);
    irq = 1;
}
static int retire_draw(u32 fence) { // mu held, returns whether to kick
    if (barrier) {
        // WDDM sees a cumulative fence. Coalesce only draws following
        // this barrier, preserving its own preempt_last if it is a preempt.
        barrier->following = fence;
        barrier->has_following = 1;
        return 0;
    }
    signal_fence(fence, 0);
    return 1;
}
static void drain(void) { // pass on what is finished, in order
    pthread_mutex_lock(&mu);
    while (fifo.count && fifo[0]->finished) {
        Sub *s = fifo[0];
        [fifo removeObjectAtIndex:0];
        pthread_mutex_unlock(&mu);
        for (void (^f)(void) in s->after)
            f();
        pthread_mutex_lock(&mu);
        done = s->serial;
        if (s->has && sh)
            signal_fence(s->fence, s->preempt);
        if (s->has_following && sh)
            signal_fence(s->following, 0);
        if (barrier == s)
            barrier = nil;
        pthread_cond_broadcast(&donecv);
        if (s->has || s->has_following) {
            pthread_mutex_unlock(&mu);
            pc_kick();
            pthread_mutex_lock(&mu);
        }
    }
    pthread_mutex_unlock(&mu);
}
static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;
// What the submission being decoded leaves for later, also when wait_for split it: guest memory written once the GPU
// is done, or kernel work. Its fence must then wait. Only the GPU thread uses these.
static int leaves, commands;
static void commit(void) {
    Sub *s = now;
    leaves |= s->after.count != 0;
    end_enc();
    flush_clears();
    int wait = split || cmd;
    if (split) // the submission is done when its last command buffer is, even an empty one
        cb(), split = 0;
    pthread_mutex_lock(&mu);
    s->serial = serial;
    if (s->has || s->display)
        barrier = s;
    [fifo addObject:s];
    if (!wait)
        s->finished = 1;
    pthread_mutex_unlock(&mu);
    if (wait) {
        when_done(^{
            pthread_mutex_lock(&mu);
            s->finished = 1;
            pthread_mutex_unlock(&mu);
            pthread_mutex_lock(&dmu);
            drain();
            pthread_mutex_unlock(&dmu);
        });
        send();
    } else {
        pthread_mutex_lock(&dmu);
        drain();
        pthread_mutex_unlock(&dmu);
    }
    cmd = nil, vis = nil, visn = 0;
    serial++;
    now = [Sub new];
    now->after = [NSMutableArray array];
}
static void wait_for(u64 s) { // until the GPU is through with it; the submission being encoded is split if it must be
    if (s >= serial)
        commit();
    pthread_mutex_lock(&mu);
    while (done < s)
        pthread_cond_wait(&donecv, &mu);
    pthread_mutex_unlock(&mu);
}

/* ---- resources ---- */
static MTLPixelFormat resource_format(const SfDesc *d) {
    u32 x = d->format;
    if (d->bind & 0x40)
        return x == 39 || x == 40 ? MTLPixelFormatDepth32Float : x == 53 || x == 55 ? MTLPixelFormatDepth16Unorm : MTLPixelFormatDepth32Float_Stencil8;
    return format(x).f;
}
static int make(Res *r) { // its storage
    SfDesc *d = &r->d;
    if (d->dim == 1) {
        r->size = d->width;
        r->own = (d->bind & 0x90) != 0;
        r->s = store(d->width, r->own);
        if (r->s)
            memset(bytes(r->s), 0, d->width);
        r->gen++;
        return r->s != nil;
    }
    Fmt f = format(d->format);
    r->f = resource_format(d);
    if (!r->f || !d->width || !d->height || d->width > 16384 || d->height > 16384) {
        LOG(1, "gpu: a texture of format %u, %ux%u\n", d->format, d->width, d->height);
        return 0;
    }
    MTLTextureDescriptor *t = [MTLTextureDescriptor new];
    u32 arr = MAX(d->array, 1u), ms = MIN(MAX(d->samples, 1u), 8u); // a guest's count, so bounded
    t.textureType = d->dim == 4 ? MTLTextureType3D : ms > 1 ? (arr > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample) : arr > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    t.pixelFormat = r->f;
    t.width = d->width, t.height = d->height;
    if (d->dim == 4)
        t.depth = MAX(d->depth, 1u);
    else
        t.arrayLength = arr;
    while (ms > 1 && ![dev supportsTextureSampleCount:ms])
        ms--;
    t.sampleCount = ms;
    u32 full = 32 - __builtin_clz(MAX(MAX(d->width, d->height), d->dim == 4 ? d->depth : 1));
    t.mipmapLevelCount = ms > 1 ? 1 : MIN(d->mips ? d->mips : full, full);
    d->mips = (u32)t.mipmapLevelCount;
    t.storageMode = MTLStorageModePrivate;
    t.usage = MTLTextureUsageShaderRead | (f.rt || is_depth(r->f) ? MTLTextureUsageRenderTarget : 0) | (!is_depth(r->f) || has_stencil(t.pixelFormat) ? MTLTextureUsagePixelFormatView : 0); // depth-only formats have no other view, and keep their compression
    if (d->bind & 0x80)
        t.usage |= MTLTextureUsageShaderWrite;
    r->t = [dev newTextureWithDescriptor:t];
    r->gen++;
    return r->t != nil;
}
static void wrote_texture(Res *__unsafe_unretained r) { cb(), r->wrote = cmds; } // apart from as a target, for runs_ahead
static MTLOrigin org(u32 x, u32 y, u32 z) { return MTLOriginMake(x, y, z); }
// Windows keeps depth and stencil in one texel: 24 bits of depth below 8 of stencil, or a float and then a byte of stencil.
// Metal keeps floats, and copies the two apart. n texels of format f:
static void split_zs(u32 f, const u8 *restrict p, float *restrict z, u8 *restrict st, u32 n) {
    const u32 *v = (const u32 *)p;
    if (f >= 44)
        for (u32 i = 0; i < n; i++)
            z[i] = (float)(v[i] & 0xffffff) / 16777215.0f, st[i] = v[i] >> 24;
    else
        for (u32 i = 0; i < n; i++)
            memcpy(&z[i], &v[2 * i], 4), st[i] = (u8)v[2 * i + 1];
}
static void join_zs(u32 f, u8 *restrict p, const float *restrict z, const u8 *restrict st, u32 n) {
    u32 *v = (u32 *)p;
    if (f >= 44)
        for (u32 i = 0; i < n; i++) {
            double d = z[i] > 0 ? z[i] < 1 ? z[i] : 1 : 0; // also of what is no number
            v[i] = (u32)(d * 16777215.0 + 0.5) | (u32)st[i] << 24;
        }
    else
        for (u32 i = 0; i < n; i++)
            memcpy(&v[2 * i], &z[i], 4), v[2 * i + 1] = st[i];
}
static void put_texture(Res *r, u32 sub, const u32 *box, Store *s, u32 pitch, u32 slice) { // from a buffer
    u32 m = sub % MAX(r->d.mips, 1u), l = sub / MAX(r->d.mips, 1u);
    if (!r->t || r->t.sampleCount > 1 || m >= r->t.mipmapLevelCount || l >= r->t.arrayLength)
        return;
    u32 w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
    if (box[0] >= w || box[1] >= h || box[2] >= z || !box[3] || !box[4] || !box[5])
        return;
    MTLSize size = MTLSizeMake(MIN(box[3], w - box[0]), MIN(box[4], h - box[1]), MIN(box[5], z - box[2]));
    if (has_stencil(r->f)) {
        u32 cw = (u32)size.width, ch = (u32)size.height, cd = (u32)size.depth, zp = SF_ALIGN_PITCH(cw * 4), sp = SF_ALIGN_PITCH(cw);
        Store *a = store((u64)zp * ch * cd, 0), *b = store((u64)sp * ch * cd, 0);
        if (!a || !b)
            return;
        for (u32 k = 0; k < cd; k++)
            for (u32 j = 0; j < ch; j++)
                split_zs(r->d.format, bytes(s) + (u64)k * slice + (u64)j * pitch, (float *)(bytes(a) + ((u64)k * ch + j) * zp), bytes(b) + ((u64)k * ch + j) * sp, cw);
        a->use = b->use = serial;
        [blit() copyFromBuffer:a->b sourceOffset:a->off sourceBytesPerRow:zp sourceBytesPerImage:(NSUInteger)zp * ch sourceSize:size
                     toTexture:r->t destinationSlice:l destinationLevel:m destinationOrigin:org(box[0], box[1], box[2]) options:MTLBlitOptionDepthFromDepthStencil];
        [blit() copyFromBuffer:b->b sourceOffset:b->off sourceBytesPerRow:sp sourceBytesPerImage:(NSUInteger)sp * ch sourceSize:size
                     toTexture:r->t destinationSlice:l destinationLevel:m destinationOrigin:org(box[0], box[1], box[2]) options:MTLBlitOptionStencilFromDepthStencil];
        st.uploads++, wrote_texture(r);
        return;
    }
    s->use = serial;
    [blit() copyFromBuffer:s->b sourceOffset:s->off sourceBytesPerRow:pitch sourceBytesPerImage:slice sourceSize:size
                 toTexture:r->t destinationSlice:l destinationLevel:m destinationOrigin:org(box[0], box[1], box[2]) options:MTLBlitOptionNone];
    st.uploads++, wrote_texture(r);
}
static void pull(Res *r) { // a LINEAR one's present contents, once in a submission
    if (!r->lin || r->seen == serial)
        return;
    if (r->back > done)
        wait_for(r->back);
    r->seen = serial;
    if (!r->t && !r->s && !make(r))
        return;
    if (r->d.dim == 1) {
        r->s = store(r->size, 0);
        r->gen++;
        linear(r->addr, bytes(r->s), r->size, 0);
        return;
    }
    u32 n = r->d.mips * MAX(r->d.array, 1u);
    for (u32 i = 0; i < n; i++) {
        u32 p, q, m = i % r->d.mips, z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
        u64 at = sf_layout(&r->d, i, &p, &q);
        Store *s = store((u64)q * z, 0);
        linear(r->addr + at, bytes(s), (u64)q * z, 0);
        put_texture(r, i, (u32[]){0, 0, 0, sf_mip(r->d.width, m), sf_mip(r->d.height, m), z}, s, p, q);
    }
}
static void preserve_ranges(u8 *dst, const u8 *old, u32 x, u32 n, u64 size) {
    if (x) memcpy(dst, old, x);
    u64 end = (u64)x + n;
    if (end < size) memcpy(dst + end, old + end, size - end);
}
static inline void upload_bytes(u8 *dst, const void *src, u32 n) {
    // One float4 is common for per-draw constants. DMA data need not be aligned.
    if (n == 16) __builtin_memcpy_inline(dst, src, 16);
    else memcpy(dst, src, n);
}
static void gpu_wrote(Res *__unsafe_unretained r) { cb(), r->gpu = 1, r->wrote = cmds; }
static int written_here(Res *__unsafe_unretained r) { return cmd && r->wrote == cmds; }
// Another storage for a big dynamic buffer, whose program starts it over several times a frame. macOS clears new memory
// page by page, which takes longer than to fill it, so what the GPU is through with goes round. Only within one
// resource: a program never sees what another one wrote.
static Store *renew(Res *__unsafe_unretained r) {
    enum { SPARE_MOST = 8 << 20, SPARE_ALL = 128 << 20 };
    Store *s = nil, *old = r->s;
    for (u32 i = 0; i < r->nspare && !s; i++)
        if (r->spare[i]->use <= done) {
            s = r->spare[i], r->spare[i] = r->spare[--r->nspare], r->spare[r->nspare] = nil;
            spare_bytes -= r->size;
        }
    if (!s && !(s = store(r->size, r->own)))
        return nil;
    if (!old->c && r->size <= SPARE_MOST && r->nspare < 8 && spare_bytes + r->size <= SPARE_ALL)
        r->spare[r->nspare++] = old, spare_bytes += r->size;
    return s;
}
// UPDATE borrows the handle slot, other callers hold their destination through the copy. Without b the data is in the guest's memory at `from`.
static inline void upload_from(u8 *dst, const void *b, u64 from, u32 n) {
    if (b) upload_bytes(dst, b, n);
    else linear(from, dst, n, 0);
}
static inline __attribute__((always_inline)) void write_buffer_from(Res *__unsafe_unretained r, u32 x, const void *b, u64 from, u32 n, int flags) {
    if (x > r->size || n > r->size - x || !n)
        return;
    if (r->lin) {
        if (r->back > done)
            wait_for(r->back);
        linear(r->addr + x, (void *)b, n, 1);
        r->seen = 0;
        return;
    }
    if (r->s->use <= done || flags & SFU_NOOVERWRITE)
        upload_from(bytes(r->s) + x, b, from, n);
    else if (r->gpu || (r->size > 1 << 20 && n < r->size / 4 && !(flags & SFU_DISCARD))) {
        Store *s = store(n, 0);
        if (!s) return;
        upload_from(bytes(s), b, from, n);
        s->use = r->s->use = serial;
        if (!(x & 3) && !(n & 3))
            [blit() copyFromBuffer:s->b sourceOffset:s->off toBuffer:r->s->b destinationOffset:r->s->off + x size:n];
        else
            LOG(1, "gpu: an odd write to a busy buffer\n");
        gpu_wrote(r);
    } else {
        // The chunks array retains the old buffer even when place_store moves to a new chunk.
        // A chunk's piece may hold what another program wrote, so there everything is copied.
        u8 *old = n < r->size && (r->s->c || !(flags & SFU_FRESH)) ? bytes(r->s) : NULL;
        u8 *dst;
        if (r->s->c) {
            place_store(r->s, r->size, 0);
            dst = bytes(r->s);
            if (old) preserve_ranges(dst, old, x, n, r->size);
        } else {
            // Keep dedicated storage alive until its untouched ranges have been copied.
            Store *replacement = renew(r);
            if (!replacement) return;
            dst = bytes(replacement);
            if (old) preserve_ranges(dst, old, x, n, r->size);
            r->s = replacement;
        }
        upload_from(dst + x, b, from, n);
        r->gen++;
        if (!re || g->nine)
            g->dirty = D_FULL;
        else if (r->bound == binding_gen)
            g->dirty |= r->bindings;
    }
}
static void write_buffer(Res *__unsafe_unretained r, u32 x, const void *b, u32 n, int flags) { write_buffer_from(r, x, b, 0, n, flags); }

/* ---- views ---- */
static MTLTextureType ttype(int dim, int cube) {
    static const MTLTextureType t[] = {0, 0, MTLTextureType2D, MTLTextureType2D, MTLTextureType2DMultisample, MTLTextureType3D, MTLTextureTypeCube, MTLTextureType2DArray, MTLTextureType2DArray, MTLTextureType2DMultisampleArray, MTLTextureTypeCubeArray};
    (void)cube;
    return t[dim];
}
static id<MTLTexture> dummy(int dim, int type, int depth) {
    static id<MTLTexture> t[12][6][2];
    if (t[dim][type][depth])
        return t[dim][type][depth];
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    MTLPixelFormat f = depth ? MTLPixelFormatDepth32Float : type == 3 ? MTLPixelFormatR32Sint : type == 4 ? MTLPixelFormatR32Uint : MTLPixelFormatRGBA8Unorm;
    if (dim == 1) {
        d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:f width:4 resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead];
        return t[dim][type][depth] = [zeros newTextureWithDescriptor:d offset:0 bytesPerRow:64];
    }
    d.textureType = ttype(dim, 0), d.pixelFormat = f, d.width = d.height = 1, d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, d.storageMode = MTLStorageModePrivate;
    if (dim == 4 || dim == 9)
        d.sampleCount = 4;
    id<MTLTexture> x = [dev newTextureWithDescriptor:d];
    if (dim != 5 && dim != 4 && dim != 9 && !depth) {
        id<MTLCommandBuffer> c = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
        for (u32 i = 0; i < (dim == 6 || dim == 10 ? 6 : 1); i++)
            [b copyFromBuffer:zeros sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:16 sourceSize:MTLSizeMake(1, 1, 1) toTexture:x destinationSlice:i destinationLevel:0 destinationOrigin:org(0, 0, 0)];
        [b endEncoding];
        [c commit];
    }
    return t[dim][type][depth] = x;
}
static id<MTLTexture> view_texture(RView *v, int dim) { // dim: as the shader declares it; 0: a target
    if (!v || !v->r)
        return nil;
    Res *r = v->r;
    if (!dim)
        r->target = 1;
    if (v->gen != r->gen) {
        for (int k = 0; k < 12; k++)
            v->t[k] = nil;
        v->gen = r->gen;
    }
    if (v->t[dim])
        return v->t[dim];
    Fmt f = format(v->format);
    if (r->d.dim == 1) {
        if (dim != 1 || !f.f || !r->s)
            return nil;
        u32 off = r->s->off + v->mip * f.bytes, n = v->mips;
        if ((u64)v->mip * f.bytes + (u64)n * f.bytes > r->size)
            return nil;
        NSUInteger al = [dev minimumTextureBufferAlignmentForPixelFormat:f.f];
        if (off % al) {
            LOG(1, "gpu: a buffer view at %u needs %lu\n", off, al);
            return nil;
        }
        MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:f.f width:n resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead | (v->kind == SFV_UAV ? MTLTextureUsageShaderWrite : 0)];
        MTLTextureSwizzle c[4];
        int dosw = swz_channels(v->format, v->kind, v->flags, c);
        if (dosw < 0)
            return nil;
        if (dosw)
            if (@available(macOS 13.0, *))
                d.swizzle = MTLTextureSwizzleChannelsMake(c[0], c[1], c[2], c[3]);
        return v->t[dim] = [r->s->b newTextureWithDescriptor:d offset:off bytesPerRow:(n * f.bytes + al - 1) / al * al];
    }
    if (!r->t)
        return nil;
    MTLPixelFormat pf = r->f;
    if (is_depth(r->f)) {
        if (v->format == 47 || v->format == 22)
            pf = MTLPixelFormatX32_Stencil8;
    } else
        pf = f.f ? f.f : r->f;
    if (pf != r->f && !castable(r->d.format, v->format))
        return nil;
    u32 arr = (u32)r->t.arrayLength, lv = (u32)r->t.mipmapLevelCount, lay = MIN(v->layer, arr - 1), nl = MIN(v->layers ? v->layers : 1, arr - lay), m = MIN(v->mip, lv - 1), nm = MIN(v->mips, lv - m);
    MTLTextureType ty = dim ? ttype(dim, 0) : r->t.textureType == MTLTextureType3D ? MTLTextureType3D : r->t.sampleCount > 1 ? (nl > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample) : nl > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    if ((ty == MTLTextureType3D) != (r->t.textureType == MTLTextureType3D) || (r->t.sampleCount > 1) != (ty == MTLTextureType2DMultisample || ty == MTLTextureType2DMultisampleArray)) {
        LOG(1, "gpu: a shader wants dimension %d of a texture of another kind\n", dim);
        return nil;
    }
    if (ty == MTLTextureType3D)
        lay = 0, nl = 1;
    if (ty == MTLTextureType2D || ty == MTLTextureType2DMultisample)
        nl = 1;
    if (ty == MTLTextureTypeCube || ty == MTLTextureTypeCubeArray) {
        nl = ty == MTLTextureTypeCube ? 6 : nl / 6 * 6;
        if (lay + nl > arr || !nl)
            return nil;
    }
    if (!dim)
        nm = 1;
    MTLTextureSwizzle c[4];
    int sw = dim ? swz_channels(v->format, v->kind, v->flags, c) : 0;
    if (sw < 0)
        return nil;
    if (!sw && pf == r->f && ty == r->t.textureType && !lay && nl == arr && !m && nm == lv)
        return v->t[dim] = r->t;
    id<MTLTexture> t;
    if (sw) {
        t = [r->t newTextureViewWithPixelFormat:pf textureType:ty levels:NSMakeRange(m, nm) slices:NSMakeRange(lay, nl) swizzle:MTLTextureSwizzleChannelsMake(c[0], c[1], c[2], c[3])];
    }
    else
        t = [r->t newTextureViewWithPixelFormat:pf textureType:ty levels:NSMakeRange(m, nm) slices:NSMakeRange(lay, nl)];
    return v->t[dim] = t;
}

/* ---- copies ---- */
static void push_back(Res *r, u64 at, u32 pitch, u32 slice, u32 row, u32 rows, u32 deep, Store *s, u32 sp, u32 ss) { // to LINEAR memory, when the GPU is done
    u64 a = r->addr + at;
    r->back = serial, r->seen = 0;
    s->use = serial;
    [now->after addObject:^{
        for (u32 z = 0; z < deep; z++)
            for (u32 y = 0; y < rows; y++)
                linear(a + (u64)z * slice + (u64)y * pitch, bytes(s) + (u64)z * ss + (u64)y * sp, row, 1);
    }];
}
static int recolours(id<MTLTexture> d, MTLPixelFormat from);
static int recolour(id<MTLTexture> d, u32 dl, u32 dz, id<MTLTexture> s, u32 sl, u32 sz, const int *sr, const int *dr);
static void copy(Res *d, u32 ds, u32 dx, u32 dy, u32 dz, Res *s, u32 ss, u32 x, u32 y, u32 z, u32 w, u32 h, u32 n) {
    if (d->d.dim == 1 || s->d.dim == 1) {
        if (d->d.dim != s->d.dim)
            return;
        if (!w)
            w = (u32)s->size;
        if (dx > d->size || x > s->size)
            return;
        w = MIN(w, MIN(d->size - dx, s->size - x));
        if (!w)
            return;
        if (!s->lin && !d->lin && !s->gpu && d != s) {
            if (s->s->use <= done || !s->gpu) { // the processor knows the contents
                write_buffer(d, dx, bytes(s->s) + x, w, 0);
                return;
            }
        }
        pull(s);
        if (d->lin) {
            if (!s->gpu) {
                write_buffer(d, dx, bytes(s->s) + x, w, 0);
                return;
            }
            Store *t = store(w, 0);
            s->s->use = serial;
            [blit() copyFromBuffer:s->s->b sourceOffset:s->s->off + x toBuffer:t->b destinationOffset:t->off size:(w + 3) & ~3u];
            push_back(d, dx, w, w, w, 1, 1, t, w, w);
            return;
        }
        s->s->use = d->s->use = serial, gpu_wrote(d);
        [blit() copyFromBuffer:s->s->b sourceOffset:s->s->off + x toBuffer:d->s->b destinationOffset:d->s->off + dx size:(w + 3) & ~3u];
        return;
    }
    u32 sm = MAX(s->d.mips, 1u), dm = MAX(d->d.mips, 1u), sl = ss % sm, dl = ds % dm;
    u32 sw = sf_mip(s->d.width, sl), shh = sf_mip(s->d.height, sl), sd = s->d.dim == 4 ? sf_mip(s->d.depth, sl) : 1;
    u32 dw = sf_mip(d->d.width, dl), dh = sf_mip(d->d.height, dl), dd = d->d.dim == 4 ? sf_mip(d->d.depth, dl) : 1, sb, db, bn = sf_bytes(s->d.format, &sb);
    u32 dn = sf_bytes(d->d.format, &db);
    if (!w)
        w = sw, h = shh, n = sd, x = y = z = 0;
    if (x >= sw || y >= shh || z >= sd || dx >= dw || dy >= dh || dz >= dd || ss / sm >= MAX(s->d.array, 1u) || ds / dm >= MAX(d->d.array, 1u))
        return;
    w = MIN(w, sw - x), h = MIN(h, shh - y), n = MIN(n, sd - z);
    if (sb == db)
        w = MIN(w, dw - dx), h = MIN(h, dh - dy);
    n = MIN(n, dd - dz);
    if (bn != dn && (has_stencil(format(s->d.format).f) || has_stencil(format(d->d.format).f))) { // their texels are not laid out alike
        LOG(1, "gpu: a copy from format %u to %u\n", s->d.format, d->d.format);
        return;
    }
    if (d->lin) {
        u32 p, q, rows = (h + sb - 1) / sb, row = (w + sb - 1) / sb * bn;
        u64 at = sf_layout(&d->d, ds, &p, &q) + (u64)dz * q + (u64)(dy / db) * p + (u64)(dx / db) * bn;
        pull(s);
        if (!s->t || s->t.sampleCount > 1)
            return;
        u32 sp = SF_ALIGN_PITCH(row);
        if (has_stencil(s->f) && has_stencil(format(d->d.format).f)) {
            u32 zp = SF_ALIGN_PITCH(w * 4), tp = SF_ALIGN_PITCH(w), f = d->d.format;
            Store *a = store((u64)zp * h * n, 0), *b = store((u64)tp * h * n, 0);
            if (!a || !b)
                return;
            [blit() copyFromTexture:s->t sourceSlice:ss / sm sourceLevel:sl sourceOrigin:org(x, y, z) sourceSize:MTLSizeMake(w, h, n)
                           toBuffer:a->b destinationOffset:a->off destinationBytesPerRow:zp destinationBytesPerImage:(NSUInteger)zp * h options:MTLBlitOptionDepthFromDepthStencil];
            [blit() copyFromTexture:s->t sourceSlice:ss / sm sourceLevel:sl sourceOrigin:org(x, y, z) sourceSize:MTLSizeMake(w, h, n)
                           toBuffer:b->b destinationOffset:b->off destinationBytesPerRow:tp destinationBytesPerImage:(NSUInteger)tp * h options:MTLBlitOptionStencilFromDepthStencil];
            u64 to = d->addr + at;
            d->back = serial, d->seen = 0, a->use = b->use = serial;
            [now->after addObject:^{
                u8 *line = malloc(row);
                for (u32 k = 0; line && k < n; k++)
                    for (u32 j = 0; j < h; j++) {
                        join_zs(f, line, (float *)(bytes(a) + ((u64)k * h + j) * zp), bytes(b) + ((u64)k * h + j) * tp, w);
                        linear(to + (u64)k * q + (u64)j * p, line, row, 1);
                    }
                free(line);
            }];
            return;
        }
        Store *t = store((u64)sp * rows * n, 0);
        [blit() copyFromTexture:s->t sourceSlice:ss / sm sourceLevel:sl sourceOrigin:org(x, y, z) sourceSize:MTLSizeMake(w, h, n)
                       toBuffer:t->b destinationOffset:t->off destinationBytesPerRow:sp destinationBytesPerImage:sp * rows options:has_stencil(s->f) ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
        push_back(d, at, p, q, row, rows, n, t, sp, sp * rows);
        return;
    }
    if (s->lin) {
        u32 p, q, rows = (h + sb - 1) / sb, row = (w + sb - 1) / sb * bn, sp = SF_ALIGN_PITCH(row);
        u64 at = sf_layout(&s->d, ss, &p, &q) + (u64)z * q + (u64)(y / sb) * p + (u64)(x / sb) * bn;
        if (s->back > done)
            wait_for(s->back);
        Store *t = store((u64)sp * rows * n, 0);
        for (u32 k = 0; k < n; k++)
            for (u32 j = 0; j < rows; j++)
                linear(s->addr + at + (u64)k * q + (u64)j * p, bytes(t) + ((u64)k * rows + j) * sp, row, 0);
        put_texture(d, ds, (u32[]){dx, dy, dz, w, h, n}, t, sp, sp * rows);
        return;
    }
    if (!s->t || !d->t)
        return;
    if (w && h && n && recolour(d->t, dl, ds / dm, s->t, sl, ss / sm, (int[]){x, y, x + w, y + h}, (int[]){dx, dy, dx + w, dy + h})) {
        wrote_texture(d);
        return;
    }
    wrote_texture(d);
    id<MTLTexture> a = s->t;
    if (a.pixelFormat != d->t.pixelFormat && sb == db && !is_depth(s->f) && !is_depth(d->f) && bn == dn && castable(s->d.format, d->d.format))
        a = [a newTextureViewWithPixelFormat:d->t.pixelFormat];
    if (a.pixelFormat != d->t.pixelFormat && is_depth(s->f) != is_depth(d->f) && sb == 1 && db == 1 && a.sampleCount == 1 && d->t.sampleCount == 1 &&
        sf_bytes(d->d.format, &db) == bn) { // depth to colour or back, as when a depth buffer is copied into a texture shaders read: through a buffer
        u32 row = w * bn, sp = SF_ALIGN_PITCH(row);
        Store *t = store((u64)sp * h * n, 1);
        [blit() copyFromTexture:a sourceSlice:ss / sm sourceLevel:sl sourceOrigin:org(x, y, z) sourceSize:MTLSizeMake(w, h, n) toBuffer:t->b destinationOffset:0
                destinationBytesPerRow:sp destinationBytesPerImage:sp * h options:has_stencil(s->f) ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
        [blit() copyFromBuffer:t->b sourceOffset:0 sourceBytesPerRow:sp sourceBytesPerImage:sp * h sourceSize:MTLSizeMake(w, h, n) toTexture:d->t destinationSlice:ds / dm
                destinationLevel:dl destinationOrigin:org(dx, dy, dz) options:has_stencil(d->f) ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
        return;
    }
    if (!a || a.pixelFormat != d->t.pixelFormat || a.sampleCount != d->t.sampleCount) {
        LOG(1, "gpu: a copy from format %u to %u\n", s->d.format, d->d.format);
        return;
    }
    if (s == d && ss == ds) { // it may overlap
        u32 row = (w + sb - 1) / sb * bn, rows = (h + sb - 1) / sb, sp = SF_ALIGN_PITCH(row);
        Store *t = store((u64)sp * rows * n, 1);
        [blit() copyFromTexture:a sourceSlice:ss / sm sourceLevel:sl sourceOrigin:org(x, y, z) sourceSize:MTLSizeMake(w, h, n) toBuffer:t->b destinationOffset:0 destinationBytesPerRow:sp destinationBytesPerImage:sp * rows];
        [blit() copyFromBuffer:t->b sourceOffset:0 sourceBytesPerRow:sp sourceBytesPerImage:sp * rows sourceSize:MTLSizeMake(w, h, n) toTexture:d->t destinationSlice:ds / dm destinationLevel:dl destinationOrigin:org(dx, dy, dz)];
        return;
    }
    [blit() copyFromTexture:a sourceSlice:ss / sm sourceLevel:sl sourceOrigin:org(x, y, z) sourceSize:MTLSizeMake(w, h, n) toTexture:d->t destinationSlice:ds / dm destinationLevel:dl destinationOrigin:org(dx, dy, dz)];
}
// The handle table or kernel command owns r throughout this synchronous upload.
static void update(Res *__unsafe_unretained r, const u32 *a, const u8 *data, u64 have) { // subresource, flags, box, pitches
    if (r->d.dim == 1) {
        if (a[5] <= have)
            write_buffer(r, a[2], data, a[5], a[1]);
        return;
    }
    u32 b, n = sf_bytes(r->d.format, &b);
    u32 row = (a[5] + b - 1) / b * n, rows = (a[6] + b - 1) / b, sp = SF_ALIGN_PITCH(row);
    if (!a[5] || !a[6] || !a[7] || a[5] > 16384 || a[6] > 16384 || a[7] > 2048 || a[8] < row || (u64)a[9] * (a[7] - 1) + (u64)a[8] * (rows - 1) + row > have) {
        LOG(1, "gpu: an update of %ux%ux%u with too little data\n", a[5], a[6], a[7]);
        return;
    }
    if (r->lin) {
        u32 p, q, m = a[0] % MAX(r->d.mips, 1u);
        if (a[0] >= r->d.mips * MAX(r->d.array, 1u) || a[2] + a[5] > sf_mip(r->d.width, m) + b || a[3] + a[6] > sf_mip(r->d.height, m) + b)
            return;
        u64 at = sf_layout(&r->d, a[0], &p, &q) + (u64)a[4] * q + (u64)(a[3] / b) * p + (u64)(a[2] / b) * n;
        if (r->back > done)
            wait_for(r->back);
        for (u32 z = 0; z < a[7]; z++)
            for (u32 y = 0; y < rows; y++)
                linear(r->addr + at + (u64)z * q + (u64)y * p, (void *)(data + (u64)z * a[9] + (u64)y * a[8]), row, 1);
        r->seen = 0;
        return;
    }
    Store *s = store((u64)sp * rows * a[7], 0);
    for (u32 z = 0; z < a[7]; z++)
        for (u32 y = 0; y < rows; y++)
            memcpy(bytes(s) + ((u64)z * rows + y) * sp, data + (u64)z * a[9] + (u64)y * a[8], row);
    put_texture(r, a[0], a + 2, s, sp, sp * rows);
}

static id<MTLDynamicLibrary> prelude_dyn;
static u64 fnv1a_update(u64 h, const char *s) {
    for (const u8 *p = (const u8 *)s; *p; p++)
        h = (h ^ *p) * 1099511628211ull;
    return h;
}
static void set_math_safe(MTLCompileOptions *o) {
    if (@available(macOS 15.0, *))
        o.mathMode = MTLMathModeSafe;
    else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        o.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
}
// Naming one texture type makes Metal's compiler read every member it has, about 0.1 s for each new shader in the newest
// language. The types were smaller in 2.4, which has all that translated shaders use: the same takes 10 ms there.
static void set_shader_options(MTLCompileOptions *o) {
    set_math_safe(o);
    o.languageVersion = MTLLanguageVersion2_4;
}
static MTLCompileOptions *own_options(void) { // for the renderer's own shaders: the first use of a second language costs 0.3 s or more
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.languageVersion = MTLLanguageVersion2_4;
    return o;
}
static void attach_prelude(id d, BOOL compute) {
    if (!prelude_dyn) return;
    if (compute)
        ((MTLComputePipelineDescriptor *)d).preloadedLibraries = @[prelude_dyn];
    else {
        MTLRenderPipelineDescriptor *rd = d;
        if (rd.vertexFunction)
            rd.vertexPreloadedLibraries = @[prelude_dyn];
        if (rd.fragmentFunction)
            rd.fragmentPreloadedLibraries = @[prelude_dyn];
    }
}
static void init_prelude(void) {
    if (!dev) return;
    if (no_dynlib_on()) {
        atomic_store_explicit(&sstat.dynlib_mode, 0, memory_order_relaxed);
        return;
    }
    const char *s4 = sm4_prelude_source(), *s3 = sm3_prelude_source();
    u64 h = fnv1a_update(14695981039346656037ull, s4);
    h = fnv1a_update(h, "\n");
    h = fnv1a_update(h, s3);
    h = fnv1a_update(h, "2.4"); // the language, see set_shader_options

    int cold = getenv("GPU_COLD") != 0;
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *dir = [[fm URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject URLByAppendingPathComponent:@"Superfast"];
    NSURL *url = nil;
    NSString *mine = [[NSString stringWithFormat:@"sfprelude-%@-", dev.name] stringByReplacingOccurrencesOfString:@"/" withString:@"-"];
    NSString *name = [[NSString stringWithFormat:@"%@%@-%016llx.metallib", mine, NSProcessInfo.processInfo.operatingSystemVersionString, h] stringByReplacingOccurrencesOfString:@"/" withString:@"-"];
    if (dir && [fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:NULL])
        url = [dir URLByAppendingPathComponent:name];

    u64 t0 = host_ns();
    NSError *e = nil;
    if (!cold && url && [fm fileExistsAtPath:url.path]) {
        prelude_dyn = [dev newDynamicLibraryWithURL:url error:&e];
        if (prelude_dyn) {
            u64 dt = host_ns() - t0;
            atomic_store_explicit(&sstat.dynlib_ns, dt, memory_order_relaxed);
            atomic_store_explicit(&sstat.dynlib_mode, 2, memory_order_relaxed);
            if (shaderstat_on())
                fprintf(stderr, "shaderstat: dynlib loaded from cache in %.2f ms (%s)\n", dt / 1e6, name.UTF8String);
            return;
        }
        LOG(1, "gpu: discarding unreadable prelude dynlib: %s\n", e ? e.localizedDescription.UTF8String : "failed");
        unlink(url.fileSystemRepresentation);
        e = nil;
    }

    NSString *src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n%s\n%s", s4, s3];
    MTLCompileOptions *o = [MTLCompileOptions new];
    set_shader_options(o);
    o.libraryType = MTLLibraryTypeDynamic;
    o.installName = url ? url.path : [NSString stringWithFormat:@"@rpath/%@", name];
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:o error:&e];
    if (lib)
        prelude_dyn = [dev newDynamicLibrary:lib error:&e];
    u64 dt = host_ns() - t0;
    atomic_store_explicit(&sstat.dynlib_ns, dt, memory_order_relaxed);
    if (!prelude_dyn) {
        atomic_store_explicit(&sstat.dynlib_mode, 3, memory_order_relaxed);
        LOG(0, "gpu: prelude dynlib failed (%.2f ms): %s; using inline prelude\n",
            dt / 1e6, e ? e.localizedDescription.UTF8String : "failed");
        return;
    }
    atomic_store_explicit(&sstat.dynlib_mode, 1, memory_order_relaxed);
    if (!cold && url) {
        NSString *tmpname = [NSString stringWithFormat:@"sfprelude-tmp-%d.metallib", getpid()];
        NSURL *tmp = [dir URLByAppendingPathComponent:tmpname];
        NSError *se = nil;
        if ([prelude_dyn serializeToURL:tmp error:&se]) {
            if (rename(tmp.fileSystemRepresentation, url.fileSystemRepresentation))
                [fm removeItemAtURL:tmp error:NULL];
            else // this GPU's from another build or macOS, and what older versions left: a number that changed at each restart, pipelines
                for (NSString *file in [fm contentsOfDirectoryAtPath:dir.path error:NULL])
                    if ((([file hasPrefix:mine] && ![file isEqual:name]) || [file hasPrefix:@"pipelines-"] ||
                         ([file hasPrefix:@"sfprelude-"] && file.length > 10 && isdigit([file characterAtIndex:10]))) && [file hasSuffix:@".metallib"])
                        unlink([dir URLByAppendingPathComponent:file].fileSystemRepresentation);
        } else {
            [fm removeItemAtURL:tmp error:NULL];
            LOG(1, "gpu: cannot save prelude dynlib: %s\n", se ? se.localizedDescription.UTF8String : "failed");
        }
    }
    if (shaderstat_on())
        fprintf(stderr, "shaderstat: dynlib compiled in %.2f ms (%s)\n", dt / 1e6, name.UTF8String);
}

static void record_pso_compile(BOOL compute, u64 dt, BOOL ok, u32 a, u32 b, const char *mode) {
    if (compute) {
        atomic_fetch_add_explicit(&sstat.cps_count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&sstat.cps_ns, dt, memory_order_relaxed);
        stat_max(&sstat.cps_max_ns, dt);
        if (!ok) atomic_fetch_add_explicit(&sstat.cps_fail, 1, memory_order_relaxed);
        if (shaderstat_on())
            fprintf(stderr, "shaderstat: cps sh#%u %.2f ms (%s)%s\n", a, dt / 1e6, mode, ok ? "" : " FAIL");
    } else {
        atomic_fetch_add_explicit(&sstat.rps_count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&sstat.rps_ns, dt, memory_order_relaxed);
        stat_max(&sstat.rps_max_ns, dt);
        if (!ok) atomic_fetch_add_explicit(&sstat.rps_fail, 1, memory_order_relaxed);
        if (shaderstat_on())
            fprintf(stderr, "shaderstat: rps %u/%u %.2f ms (%s)%s\n", a, b, dt / 1e6, mode, ok ? "" : " FAIL");
    }
}
static id build_pipeline_named(id<MTLDevice> device, id d, NSError **error, u32 a, u32 b) {
    BOOL compute = [d isKindOfClass:MTLComputePipelineDescriptor.class];
    u64 t0 = host_ns();
    id p = compute ? (id)[device newComputePipelineStateWithDescriptor:d options:0 reflection:NULL error:error]
                   : [device newRenderPipelineStateWithDescriptor:d error:error];
    record_pso_compile(compute, host_ns() - t0, p != nil, a, b, "sync");
    return p;
}
static id build_pipeline(id<MTLDevice> device, id d, NSError **error) {
    return build_pipeline_named(device, d, error, 0, 0);
}

/* ---- pictures from texture to texture, with a change of size or format ---- */
static id<MTLLibrary> quadlib;
static void quad(id<MTLTexture> d, id<MTLTexture> s, const int *sr, const int *dr, const int (*rects)[4], u32 n) {
    static NSMutableDictionary *pipes;
    static id<MTLSamplerState> samp;
    if (!quadlib) {
        NSError *e = nil;
        quadlib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                             "struct Q{float4 p[[position]];float2 uv;};\n"
                                             "vertex Q qv(uint i[[vertex_id]],constant float4*c[[buffer(0)]]){float2 a=float2(i&1,i>>1);return{float4(mix(c[0].xy,c[0].zw,a),0,1),mix(c[1].xy,c[1].zw,a)};}\n"
                                             "fragment float4 qf(Q q[[stage_in]],texture2d<float>t[[texture(0)]],sampler s[[sampler(0)]]){return t.sample(s,q.uv);}\n"
                                    options:own_options()
                                      error:&e];
        pipes = [NSMutableDictionary dictionary];
        MTLSamplerDescriptor *x = [MTLSamplerDescriptor new];
        x.minFilter = x.magFilter = MTLSamplerMinMagFilterLinear;
        samp = [dev newSamplerStateWithDescriptor:x];
    }
    id<MTLRenderPipelineState> p = pipes[@(d.pixelFormat)];
    if (!p) {
        MTLRenderPipelineDescriptor *q = [MTLRenderPipelineDescriptor new];
        q.vertexFunction = [quadlib newFunctionWithName:@"qv"], q.fragmentFunction = [quadlib newFunctionWithName:@"qf"];
        q.colorAttachments[0].pixelFormat = d.pixelFormat;
        p = build_pipeline(dev, q, NULL);
        if (!p)
            return;
        pipes[@(d.pixelFormat)] = p;
    }
    end_enc();
    flush_clears();
    MTLRenderPassDescriptor *q = [MTLRenderPassDescriptor renderPassDescriptor];
    q.colorAttachments[0].texture = d, q.colorAttachments[0].loadAction = MTLLoadActionLoad, q.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb() renderCommandEncoderWithDescriptor:q];
    float W = d.width, H = d.height, SW = s.width, SH = s.height;
    float c[8] = {dr[0] / W * 2 - 1, 1 - dr[1] / H * 2, dr[2] / W * 2 - 1, 1 - dr[3] / H * 2, sr[0] / SW, sr[1] / SH, sr[2] / SW, sr[3] / SH};
    [e setRenderPipelineState:p];
    [e setVertexBytes:c length:sizeof c atIndex:0];
    [e setFragmentTexture:s atIndex:0];
    [e setFragmentSamplerState:samp atIndex:0];
    for (u32 i = 0; i < MAX(n, 1u); i++) {
        const int *r = n ? rects[i] : dr;
        int x0 = MAX(r[0], 0), y0 = MAX(r[1], 0), x1 = MIN(r[2], (int)W), y1 = MIN(r[3], (int)H);
        if (x0 >= x1 || y0 >= y1)
            continue;
        [e setScissorRect:(MTLScissorRect){x0, y0, x1 - x0, y1 - y0}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
    st.passes++;
}
// Windows 7's GDI drawing (SFC_GDI): rop3 with source, pattern colour and destination, alpha blend, colour key and ClearType,
// one quad per rect; the destination is read in the shader (framebuffer fetch).
static void gdi(id<MTLTexture> d, id<MTLTexture> s, id<MTLTexture> x, const u32 *a, const int *rects, u32 n) {
    static id<MTLLibrary> lib;
    static NSMutableDictionary *pipes;
    static id<MTLSamplerState> point, linear;
    static id<MTLTexture> dummy;
    if (!lib) {
        NSError *e = nil;
        lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                         "struct Q{float4 p[[position]];float2 uv;};\n"
                                         "struct U{uint mode,rop,param;int ct;float4 color;int2 off;uint sp,pad;};\n"
                                         "vertex Q gv(uint i[[vertex_id]],constant float4*c[[buffer(0)]]){float2 a=float2(i&1,i>>1);return{float4(mix(c[0].xy,c[0].zw,a),0,1),mix(c[1].xy,c[1].zw,a)};}\n"
                                         "fragment float4 gf(Q q[[stage_in]],float4 d[[color(0)]],constant U&u[[buffer(0)]],texture2d<float>t[[texture(0)]],texture2d<float>x[[texture(1)]],sampler s[[sampler(0)]]){\n"
                                         " float4 v;\n"
                                         " if(u.sp){ulong w=t.get_width(),h=t.get_height();float2 f=floor(q.uv*float2(w,h));long b=long(f.y)*long(u.sp)+long(f.x)*4;ulong i=ulong(b)>>2;v=b<0||i>=w*h?float4(0):t.read(uint2(uint(i%w),uint(i/w)));}else v=t.sample(s,q.uv);\n"
                                         " if(u.mode==1){float k=float(u.param&255)/255.0;float sa=(u.param&256)?v.a:1.0;return float4(v.rgb*k+d.rgb*(1.0-sa*k),v.a*k+d.a*(1.0-sa*k));}\n"
                                         " if(u.mode==2){uint4 a=uint4(round(v*255.0)),c=uint4(round(u.color*255.0));if(all(a.rgb==c.rgb))discard_fragment();return v;}\n"
                                         " if(u.mode==3){int2 p=int2(q.p.xy);long b=(long(p.y)+long(u.off.y))*long(uint(u.off.x))+(long(p.x)+long(u.ct))*4;ulong w=x.get_width(),i=ulong(b)>>2;if(b<0||i>=w*ulong(x.get_height()))return d;float3 c=x.read(uint2(uint(i%w),uint(i/w))).rgb;return float4(mix(d.rgb,u.color.rgb,c),d.a);}\n"
                                         " uint4 S=uint4(round(v*255.0)),D=uint4(round(d*255.0)),P=uint4(round(u.color*255.0)),o=0;\n"
                                         " for(uint k=0;k<8;k++)if((u.rop>>k)&1)o|=((k&4)?P:~P)&((k&2)?S:~S)&((k&1)?D:~D);\n"
                                         " return float4(o&255u)/255.0;}\n"
                                options:own_options()
                                  error:&e];
        if (!lib) {
            LOG(0, "gpu: gdi shaders: %s\n", e.description.UTF8String);
            return;
        }
        pipes = [NSMutableDictionary dictionary];
        MTLSamplerDescriptor *q = [MTLSamplerDescriptor new];
        point = [dev newSamplerStateWithDescriptor:q];
        q.minFilter = q.magFilter = MTLSamplerMinMagFilterLinear;
        linear = [dev newSamplerStateWithDescriptor:q];
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
        dummy = [dev newTextureWithDescriptor:t];
    }
    id<MTLRenderPipelineState> p = pipes[@(d.pixelFormat)];
    if (!p) {
        MTLRenderPipelineDescriptor *q = [MTLRenderPipelineDescriptor new];
        q.vertexFunction = [lib newFunctionWithName:@"gv"], q.fragmentFunction = [lib newFunctionWithName:@"gf"];
        q.colorAttachments[0].pixelFormat = d.pixelFormat;
        p = build_pipeline(dev, q, NULL);
        if (!p)
            return;
        pipes[@(d.pixelFormat)] = p;
    }
    end_enc();
    flush_clears();
    MTLRenderPassDescriptor *q = [MTLRenderPassDescriptor renderPassDescriptor];
    q.colorAttachments[0].texture = d, q.colorAttachments[0].loadAction = MTLLoadActionLoad, q.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb() renderCommandEncoderWithDescriptor:q];
    int sr[4], dr[4];
    memcpy(sr, a + 5, 16), memcpy(dr, a + 9, 16);
    if (a[4] & 0x20000) { int t = sr[0]; sr[0] = sr[2], sr[2] = t; }
    if (a[4] & 0x40000) { int t = sr[1]; sr[1] = sr[3], sr[3] = t; }
    if (!s)
        s = dummy;
    float W = d.width, H = d.height, SW = s.width, SH = s.height;
    float c[8] = {dr[0] / W * 2 - 1, 1 - dr[1] / H * 2, dr[2] / W * 2 - 1, 1 - dr[3] / H * 2, sr[0] / SW, sr[1] / SH, sr[2] / SW, sr[3] / SH};
    u32 col = a[3];
    struct { u32 mode, rop, param; int ct; float color[4]; int off[2]; u32 sp, pad; } u = {a[1], a[2], a[4], a[5], // ClearType: offset x; offset y and pitch
        {(col >> 16 & 255) / 255.f, (col >> 8 & 255) / 255.f, (col & 255) / 255.f, (col >> 24) / 255.f}, {(int)a[7], (int)a[6]}, a[1] == 3 ? 0 : a[13], 0};
    int stretched = (int64_t)sr[2] - sr[0] != (int64_t)dr[2] - dr[0] || (int64_t)sr[3] - sr[1] != (int64_t)dr[3] - dr[1];
    [e setRenderPipelineState:p];
    [e setVertexBytes:c length:sizeof c atIndex:0];
    [e setFragmentBytes:&u length:sizeof u atIndex:0];
    [e setFragmentTexture:s atIndex:0];
    [e setFragmentTexture:x ?: dummy atIndex:1];
    [e setFragmentSamplerState:stretched && a[4] & 0x10000 ? linear : point atIndex:0];
    for (u32 i = 0; i < MAX(n, 1u); i++) {
        const int *r = n ? rects + i * 4 : dr;
        int x0 = MAX(MAX(r[0], 0), dr[0]), y0 = MAX(MAX(r[1], 0), dr[1]), x1 = MIN(MIN(r[2], (int)W), dr[2]), y1 = MIN(MIN(r[3], (int)H), dr[3]);
        if (x0 >= x1 || y0 >= y1)
            continue;
        [e setScissorRect:(MTLScissorRect){x0, y0, x1 - x0, y1 - y0}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
    st.passes++;
}
// A presentation blit copies encoded display values, even when scaling or swapping R/B.
static MTLPixelFormat display_format(MTLPixelFormat f) {
    if (f == MTLPixelFormatRGBA8Unorm_sRGB) return MTLPixelFormatRGBA8Unorm;
    if (f == MTLPixelFormatBGRA8Unorm_sRGB) return MTLPixelFormatBGRA8Unorm;
    return f;
}
static id<MTLTexture> display_view(id<MTLTexture> t) {
    MTLPixelFormat f = display_format(t.pixelFormat);
    return f == t.pixelFormat ? t : [t newTextureViewWithPixelFormat:f];
}
static int flat(id<MTLTexture> t) { // has slices that can be seen as 2D textures
    MTLTextureType y = t.textureType;
    return y == MTLTextureType2D || y == MTLTextureType2DArray || y == MTLTextureTypeCube || y == MTLTextureTypeCubeArray;
}
static int recolours(id<MTLTexture> d, MTLPixelFormat from) { // whether recolour takes this pair
    MTLPixelFormat sf = display_format(from), df = display_format(d.pixelFormat);
    return (sf == MTLPixelFormatRGBA8Unorm || sf == MTLPixelFormatBGRA8Unorm || sf == MTLPixelFormatRGB10A2Unorm) &&
           (df == MTLPixelFormatRGBA8Unorm || df == MTLPixelFormatBGRA8Unorm) && sf != df && flat(d) && (d.usage & MTLTextureUsageRenderTarget);
}
// A copy between formats that keep their colours in another order: DXGI puts an RGBA (or 10-bit) swap chain on the BGRA screen
// this way in full screen. The bytes of an sRGB one stay as they are. 0: not such a pair, nothing done.
static int recolour(id<MTLTexture> d, u32 dl, u32 dz, id<MTLTexture> s, u32 sl, u32 sz, const int *sr, const int *dr) {
    if (!recolours(d, s.pixelFormat) || !flat(s))
        return 0;
    id<MTLTexture> a = [s newTextureViewWithPixelFormat:display_format(s.pixelFormat) textureType:MTLTextureType2D levels:NSMakeRange(sl, 1) slices:NSMakeRange(sz, 1)];
    id<MTLTexture> b = [d newTextureViewWithPixelFormat:display_format(d.pixelFormat) textureType:MTLTextureType2D levels:NSMakeRange(dl, 1) slices:NSMakeRange(dz, 1)];
    if (!a || !b)
        return 0;
    quad(b, a, sr, dr, NULL, 0);
    return 1;
}
static void blt(Res *s, Res *d, const u32 *a, const u32 *rc, u32 n) { // rects of source and destination; n rects of the destination
    int sr[4], dr[4];
    memcpy(sr, a, 16), memcpy(dr, a + 4, 16);
    int same = sr[2] - sr[0] == dr[2] - dr[0] && sr[3] - sr[1] == dr[3] - dr[1];
    // Memory gets the bytes as they are, unless red and blue change places (an RGBA swap chain in a BGRA window).
    MTLPixelFormat sf = display_format(format(s->d.format).f), df = display_format(format(d->d.format).f);
    int swap = (sf == MTLPixelFormatRGBA8Unorm && df == MTLPixelFormatBGRA8Unorm) || (sf == MTLPixelFormatBGRA8Unorm && df == MTLPixelFormatRGBA8Unorm);
    if (d->lin && swap && s != d) { // drawn into the destination's texture, which then goes to its memory
        if (!d->t && !make(d))
            return;
        pull(s);
        id<MTLTexture> src = display_view(s->t), dst = display_view(d->t);
        if (!src || !dst)
            return;
        quad(dst, src, sr, dr, (const int (*)[4])rc, n), wrote_texture(d);
        for (u32 i = 0; i < MAX(n, 1u); i++) {
            int r[4];
            memcpy(r, n ? rc + i * 4 : (u32 *)dr, 16);
            for (int k = 0; k < 4; k++)
                r[k] = k < 2 ? MAX(MAX(r[k], dr[k]), 0) : MIN(r[k], dr[k]);
            d->seen = serial; // what was drawn is what counts, not what the memory held
            if (r[0] < r[2] && r[1] < r[3])
                copy(d, 0, r[0], r[1], 0, d, 0, r[0], r[1], 0, r[2] - r[0], r[3] - r[1], 1);
        }
        d->seen = 0;
        return;
    }
    if (d->lin || (same && !swap && (s->lin || (s->t && d->t && s->t.pixelFormat == d->t.pixelFormat)))) {
        for (u32 i = 0; i < MAX(n, 1u); i++) {
            int r[4];
            memcpy(r, n ? rc + i * 4 : (u32 *)dr, 16);
            for (int k = 0; k < 4; k++)
                r[k] = k < 2 ? MAX(r[k], dr[k]) : MIN(r[k], dr[k]);
            int ox = sr[0] - dr[0], oy = sr[1] - dr[1];
            if (r[0] < 0) r[0] = 0;
            if (r[1] < 0) r[1] = 0;
            if (r[0] + ox < 0) r[0] = -ox;
            if (r[1] + oy < 0) r[1] = -oy;
            if (r[0] < r[2] && r[1] < r[3])
                copy(d, 0, r[0], r[1], 0, s, 0, r[0] + ox, r[1] + oy, 0, r[2] - r[0], r[3] - r[1], 1);
        }
        return;
    }
    pull(s);
    id<MTLTexture> src = display_view(s->t), dst = display_view(d->t);
    if (src && dst)
        quad(dst, src, sr, dr, (const int (*)[4])rc, n), wrote_texture(d);
}

/* ---- pipelines ---- */
static MTLPixelFormat predicted_format(RView *v) { // what view_texture() will give, before the texture exists
    if (!v || !v->r || v->r->d.dim == 1) return 0;
    MTLPixelFormat f = v->r->f ?: resource_format(&v->r->d), pf;
    if (is_depth(f)) pf = v->format == 47 || v->format == 22 ? MTLPixelFormatX32_Stencil8 : f;
    else pf = format(v->format).f ?: f;
    return pf != f && !castable(v->r->d.format, v->format) ? 0 : pf;
}
static MTLPixelFormat predicted_target(RView *v, int depth) { // 0: not something Metal can draw into
    MTLPixelFormat f = predicted_format(v);
    if (depth) return is_depth(f) && f != MTLPixelFormatX32_Stencil8 ? f : 0;
    Fmt vf = format(v ? v->format : 0);
    return f && !is_depth(f) && (vf.f ? vf.rt : format(v->r->d.format).rt) ? f : 0;
}
static void variant(int stage, const SmInfo *in, u32 *color, u16 *border) { // what of the bindings changes a shader's code
    int n = 0, k = 0;
    *color = 0, *border = 0;
    for (int i = 0; i < in->nbind; i++) {
        const SmBind *b = &in->bind[i];
        if (b->kind == SM_TEX && b->depth && b->slot < 32) {
            RView *v = g->srv[stage][b->slot];
            MTLPixelFormat f = scanning ? predicted_format(v) : view_texture(v, b->dim).pixelFormat;
            if (f && !is_depth(f))
                *color |= 1u << b->slot;
        } else if (b->kind == SM_SAMP && b->slot < 16) {
            n++;
            if (g->samp[stage][b->slot] && g->samp[stage][b->slot]->white)
                *border |= 1 << b->slot, k++;
        }
    }
    if (n + k > 16)
        *border = 0;
}
typedef struct {
    u32 vs, ps, layout, blend, samples, tclass, stride[16];
    uint8_t rt[8], stream, tess;
    uint16_t rf[8], border[2], ds;
    u32 color[2];
} Key;
static NSMutableDictionary *pipes, *pipes_old;
static u32 pipes_cool;
@interface PKey : NSObject <NSCopying> {
@public
    Key k;
}
@end
@implementation PKey
- (NSUInteger)hash {
    u64 h = 14695981039346656037ull;
    for (size_t i = 0; i < sizeof k / 4; i++)
        h = (h ^ ((u32 *)&k)[i]) * 1099511628211ull;
    return h ^ h >> 29;
}
- (BOOL)isEqual:(PKey *)o { return [o isKindOfClass:PKey.class] && !memcmp(&k, &o->k, sizeof k); }
- (id)copyWithZone:(NSZone *)z {
    PKey *p = [PKey new];
    p->k = k;
    return p;
}
@end
static u64 lib_ns; // the time that draws waited for Metal's compiler
static u64 lib_ns_all; // the same, never reset
@interface Job : NSObject { // a shader or pipeline that Metal compiles asynchronously
@public
    dispatch_group_t wait;
    id f, swap; // swap: a pipeline's Swap, until a draw uses it
    uint8_t speculative;
}
@end
@implementation Job
@end
static dispatch_queue_t shader_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("shaders", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0));
    });
    return q;
}
static dispatch_group_t pending_deps(id a, id b) {
    dispatch_group_t inputs = nil;
    for (int i = 0; i < 2; i++) {
        Job *dep = i ? b : a;
        if (![dep isKindOfClass:Job.class] || !dispatch_group_wait(dep->wait, DISPATCH_TIME_NOW)) continue;
        if (!inputs) inputs = dispatch_group_create();
        dispatch_group_enter(inputs);
        dispatch_group_notify(dep->wait, shader_queue(), ^{ dispatch_group_leave(inputs); });
    }
    return inputs;
}
static _Atomic int urgent; // compiles under way that a draw may wait for
static void count_urgent(Job *j) {
    atomic_fetch_add(&urgent, 1);
    dispatch_group_notify(j->wait, shader_queue(), ^{ atomic_fetch_sub(&urgent, 1); });
}
static Job *schedule(id a, id b, id (^work)(void)) {
    Job *j = [Job new];
    j->wait = dispatch_group_create();
    // Keep compiler threads available for later variants while a pipeline
    // waits for its inputs. Both dependencies were enqueued before this job.
    dispatch_group_t inputs = pending_deps(a, b);
    dispatch_group_enter(j->wait);
    dispatch_block_t run = ^{
        @autoreleasepool { j->f = work(); }
        dispatch_group_leave(j->wait);
    };
    count_urgent(j);
    if (inputs) dispatch_group_notify(inputs, shader_queue(), run);
    else dispatch_async(shader_queue(), run);
    return j;
}
static id compile_text(id<MTLDevice> device, id<MTLDynamicLibrary> dynlib, char *m, u32 num) { // takes the text; any thread
    static _Atomic u32 cold_seq;
    static _Atomic int cold = -1;
    if (cold < 0) cold = getenv("GPU_COLD") != 0;
    u64 t0 = host_ns();
    MTLCompileOptions *o = [MTLCompileOptions new];
    set_shader_options(o);
    if (dynlib) o.libraries = @[dynlib];
    NSError *e = nil;
    NSString *t = @(m), *name = @"main0";
    if (cold) // for measuring: a new name, so that Metal's own cache does not know it
        name = [NSString stringWithFormat:@"main%llu_%u", (unsigned long long)host_ns(), atomic_fetch_add(&cold_seq, 1)], t = [t stringByReplacingOccurrencesOfString:@"main0" withString:name];
    id<MTLLibrary> lib = [device newLibraryWithSource:t options:o error:&e];
    if (!lib) { // it may use what only a newer language has
        MTLCompileOptions *newest = [MTLCompileOptions new];
        set_math_safe(newest), newest.libraries = o.libraries, e = nil;
        lib = [device newLibraryWithSource:t options:newest error:&e];
        if (lib) LOG(1, "gpu: shader %u needs the newest language\n", num);
    }
    id fn = [lib newFunctionWithName:name];
    u64 dt = host_ns() - t0;
    atomic_fetch_add_explicit(&sstat.lib_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&sstat.lib_ns, dt, memory_order_relaxed);
    stat_max(&sstat.lib_max_ns, dt);
    if (!fn) atomic_fetch_add_explicit(&sstat.lib_fail, 1, memory_order_relaxed);
    if (shaderstat_on())
        fprintf(stderr, "shaderstat: lib sh#%u (%s) %.2f ms%s\n", num, dynlib ? "dyn" : "inline", dt / 1e6, fn ? "" : " FAIL");
    if (!lib) {
        LOG(0, "gpu: Metal does not take shader %u: %s\n", num, e.localizedDescription.UTF8String);
        log_body(m);
    }
    free(m);
    return fn;
}
static Job *compile_dyn(char *m, u32 num, int dyn) { // takes the text
    id<MTLDevice> device = dev;
    id<MTLDynamicLibrary> dynlib = dyn ? prelude_dyn : nil;
    return schedule(nil, nil, ^id{ return compile_text(device, dynlib, m, num); });
}
// Workers receive only retained functions/jobs and a private descriptor.
// Never touch a context, a mutable key or a variant dictionary off-thread.
static id result(id f) {
    if ([f isKindOfClass:[Job class]]) {
        Job *j = f;
        dispatch_group_wait(j->wait, DISPATCH_TIME_FOREVER);
        return j->f;
    }
    return f == NSNull.null ? nil : f;
}
// Wait for an in-flight preflight/async job at first use. Never drops a draw or dispatch.
// Sets *retry = 1 if a speculative preflight job failed so the real draw retries once.
static id finished_job(NSMutableDictionary *d, id key, Job *j, int *retry) {
    *retry = 0;
    int already_done = dispatch_group_wait(j->wait, DISPATCH_TIME_NOW) == 0;
    u64 t0 = host_ns();
    id f = result(j);
    u64 waited = host_ns() - t0;
    lib_ns += waited, lib_ns_all += waited;
    if (already_done)
        atomic_fetch_add_explicit(&sstat.preflight_ready, 1, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&sstat.preflight_waited, 1, memory_order_relaxed);
    if (f) {
        d[key] = f;
        return f;
    }
    if (j->speculative) {
        [d removeObjectForKey:key];
        *retry = 1;
        return nil;
    }
    d[key] = NSNull.null;
    return nil;
}
static u32 guessed, unforeseen; // shaders that a draw found prepared, or had to wait for in full
static id prepare(Shader *s, const SmLink *l, int now) { // `now`: a draw wants it
    NSData *key = [NSData dataWithBytes:l length:sizeof *l];
    id have = s->var[key];
    if (have) {
        guessed += now && [have isKindOfClass:[Job class]];
        return have;
    }
    unforeseen += now;
    char err[160];
    SmInfo info;
    int dyn = prelude_dyn != nil;
    char *m = sm4_msl_dyn(s->code, s->words, s->sig, (int)s->nsig, l, &info, err, dyn);
    if (!m)
        LOG(0, "gpu: shader %u: %s\n", s->num, err);
    id f = m ? compile_dyn(m, s->num, dyn) : NSNull.null;
    s->var[key] = f;
    return f;
}
static id compute_pipeline(id<MTLDevice> device, id f, NSError **error) {
    if (!f) return nil;
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = f;
    return build_pipeline(device, d, error);
}
static Job *start_compute_pso_async(id<MTLDevice> device, id f, u32 sh_num, int speculative) {
    Job *j = [Job new];
    j->wait = dispatch_group_create();
    j->speculative = (uint8_t)speculative;
    dispatch_group_t inputs = pending_deps(f, nil);
    dispatch_group_enter(j->wait);
    dispatch_block_t kick = ^{
        @autoreleasepool {
            id fn = result(f);
            if (!fn) { j->f = nil; dispatch_group_leave(j->wait); return; }
            MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
            d.computeFunction = fn;
            attach_prelude(d, YES);
            u64 t0 = host_ns();
            [device newComputePipelineStateWithDescriptor:d options:0 completionHandler:^(id<MTLComputePipelineState> p, MTLComputePipelineReflection *refl, NSError *e) {
                (void)refl;
                record_pso_compile(YES, host_ns() - t0, p != nil, sh_num, 0, "preflight-async");
                if (!p && !speculative)
                    LOG(0, "gpu: compute shader %u: %s\n", sh_num, e.localizedDescription.UTF8String);
                j->f = p;
                dispatch_group_leave(j->wait);
            }];
        }
    };
    count_urgent(j);
    if (inputs) dispatch_group_notify(inputs, shader_queue(), kick);
    else dispatch_async(shader_queue(), kick);
    return j;
}
static id kernel(Shader *s, const SmLink *l) {
    if (!s->kernels) s->kernels = [NSMutableDictionary dictionary];
    NSData *key = [NSData dataWithBytes:l length:sizeof *l];
    id p = s->kernels[key];
    if (p) {
        if (scanning) return nil;
        if (p == NSNull.null) return nil;
        if ([p isKindOfClass:[Job class]]) {
            int retry = 0;
            p = finished_job(s->kernels, key, p, &retry);
            if (p) return p;
            if (!retry) return nil;
        } else {
            atomic_fetch_add_explicit(&sstat.cache_hit, 1, memory_order_relaxed);
            return p;
        }
    }
    id f = prepare(s, l, !scanning);
    id<MTLDevice> device = dev;
    if (scanning) {
        s->kernels[key] = start_compute_pso_async(device, f, s->num, 1);
        atomic_fetch_add_explicit(&sstat.preflight_queued, 1, memory_order_relaxed);
        return nil;
    }
    NSError *e = nil;
    u64 start = host_ns();
    id fn = result(f);
    if (fn) {
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
        d.computeFunction = fn;
        attach_prelude(d, YES);
        p = build_pipeline_named(device, d, &e, s->num, 0);
    } else
        p = nil;
    u64 waited = host_ns() - start;
    lib_ns += waited, lib_ns_all += waited;
    if (!p) LOG(0, "gpu: stage %d: %s\n", s->stage, e.localizedDescription.UTF8String);
    s->kernels[key] = p ?: NSNull.null;
    return p;
}
static void foresee(Shader *s) { // when it is created: the form that most draws want, so that it is ready by then
    SmLink l;
    memset(&l, 0, sizeof l);
    if (s->stage == SM_VS)
        for (int i = 0; i < 32; i++)
            l.intype[i] = (s->info.in & ~s->info.sys) >> i & 1 ? s->uints >> i & 1 ? 4 : s->ints >> i & 1 ? 3 : 5 : 0;
    else if (s->stage == SM_PS)
        for (int i = 0; i < 8; i++)
            l.rt[i] = s->info.out >> i & 1 ? 5 : 0;
    else if (s->stage != SM_CS)
        return;
    id f = prepare(s, &l, 0);
    if (dev && s->stage == SM_CS && f && f != NSNull.null) {
        if (!s->kernels) s->kernels = [NSMutableDictionary dictionary];
        NSData *key = [NSData dataWithBytes:&l length:sizeof l];
        if (!s->kernels[key]) {
            s->kernels[key] = start_compute_pso_async(dev, f, s->num, 1);
            atomic_fetch_add_explicit(&sstat.preflight_queued, 1, memory_order_relaxed);
        }
    }
}
static MTLVertexFormat vformat(u32 f, int *type) {
    *type = 5;
    switch (f) {
    case 2: return MTLVertexFormatFloat4;
    case 3: *type = 4; return MTLVertexFormatUInt4;
    case 4: *type = 3; return MTLVertexFormatInt4;
    case 6: return MTLVertexFormatFloat3;
    case 7: *type = 4; return MTLVertexFormatUInt3;
    case 8: *type = 3; return MTLVertexFormatInt3;
    case 10: return MTLVertexFormatHalf4;
    case 11: return MTLVertexFormatUShort4Normalized;
    case 12: *type = 4; return MTLVertexFormatUShort4;
    case 13: return MTLVertexFormatShort4Normalized;
    case 14: *type = 3; return MTLVertexFormatShort4;
    case 16: return MTLVertexFormatFloat2;
    case 17: *type = 4; return MTLVertexFormatUInt2;
    case 18: *type = 3; return MTLVertexFormatInt2;
    case 24: return MTLVertexFormatUInt1010102Normalized;
    case 26: return MTLVertexFormatFloatRG11B10;
    case 28: return MTLVertexFormatUChar4Normalized;
    case 30: *type = 4; return MTLVertexFormatUChar4;
    case 31: return MTLVertexFormatChar4Normalized;
    case 32: *type = 3; return MTLVertexFormatChar4;
    case 34: return MTLVertexFormatHalf2;
    case 35: return MTLVertexFormatUShort2Normalized;
    case 36: *type = 4; return MTLVertexFormatUShort2;
    case 37: return MTLVertexFormatShort2Normalized;
    case 38: *type = 3; return MTLVertexFormatShort2;
    case 41: return MTLVertexFormatFloat;
    case 42: *type = 4; return MTLVertexFormatUInt;
    case 43: *type = 3; return MTLVertexFormatInt;
    case 49: return MTLVertexFormatUChar2Normalized;
    case 50: *type = 4; return MTLVertexFormatUChar2;
    case 51: return MTLVertexFormatChar2Normalized;
    case 52: *type = 3; return MTLVertexFormatChar2;
    case 54: return MTLVertexFormatHalf;
    case 56: return MTLVertexFormatUShortNormalized;
    case 57: *type = 4; return MTLVertexFormatUShort;
    case 58: return MTLVertexFormatShortNormalized;
    case 59: *type = 3; return MTLVertexFormatShort;
    case 61: return MTLVertexFormatUCharNormalized;
    case 62: *type = 4; return MTLVertexFormatUChar;
    case 63: return MTLVertexFormatCharNormalized;
    case 64: *type = 3; return MTLVertexFormatChar;
    case 87: return MTLVertexFormatUChar4Normalized_BGRA;
    }
    return 0;
}
static MTLBlendFactor bfac(u32 f, int alpha) {
    static const MTLBlendFactor t[] = {0, MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor, MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationAlpha,
        MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorSourceAlphaSaturated, 0, 0, MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
        MTLBlendFactorSource1Color, MTLBlendFactorOneMinusSource1Color, MTLBlendFactorSource1Alpha, MTLBlendFactorOneMinusSource1Alpha, MTLBlendFactorBlendAlpha, MTLBlendFactorOneMinusBlendAlpha};
    (void)alpha;
    return f < 22 ? t[f] : MTLBlendFactorOne;
}
static id typed(u32 i, Class c);
static void set_object(u32 i, id o);
static float flt(u32 x);
static void add_clear(id<MTLTexture> t, int pl, u32 kind, const double *v);
static void shown(Res *r);
#include "nine.h"

static u32 raster_stream(Shader *s) {
    if (s->so) return ((const SoDecl *)s->so.bytes)->raster;
    return scanning && g->streams ? [g->streams[@(s->num)] unsignedIntValue] : 0;
}
static Job *start_render_pso_async(id<MTLDevice> device, MTLRenderPipelineDescriptor *d, id vertex, id fragment, u32 vs_num, u32 ps_num, int speculative) {
    Job *j = [Job new];
    j->wait = dispatch_group_create();
    j->speculative = (uint8_t)speculative;
    dispatch_group_t inputs = pending_deps(vertex, fragment);
    dispatch_group_enter(j->wait);
    dispatch_block_t kick = ^{
        @autoreleasepool {
            id vf = result(vertex);
            id ff = result(fragment);
            if (!vf || (fragment && !ff)) { j->f = nil; dispatch_group_leave(j->wait); return; }
            d.vertexFunction = vf;
            d.fragmentFunction = ff;
            attach_prelude(d, NO);
            u64 t0 = host_ns();
            [device newRenderPipelineStateWithDescriptor:d completionHandler:^(id<MTLRenderPipelineState> p, NSError *e) {
                record_pso_compile(NO, host_ns() - t0, p != nil, vs_num, ps_num, "preflight-async");
                if (!p && !speculative)
                    LOG(0, "gpu: no pipeline from shaders %u and %u: %s\n", vs_num, ps_num, e.localizedDescription.UTF8String);
                j->f = p;
                dispatch_group_leave(j->wait);
            }];
        }
    };
    count_urgent(j);
    if (inputs) dispatch_group_notify(inputs, shader_queue(), kick);
    else dispatch_async(shader_queue(), kick);
    return j;
}
/* The helpers that all shaders share are linked from a library, which makes a shader's first compile short. But Metal does
   not inline them then, and a long pixel shader takes twice the GPU time. So a pipeline that draws gets a second one
   in the background, with the helpers in the pixel shader itself, which takes the first one's place between two
   submissions. The vertex function stays the same one: positions must not change by a bit from one pass to the next. */
@interface Swap : NSObject {
@public
    MTLRenderPipelineDescriptor *d;
    id vertex, key, first, second; // first: the pipeline to replace
    __weak Shader *ps; // a shader that the guest lets go of first is not worth it
    SmLink l;
    u32 vs;
    dispatch_group_t wait; // nil: not begun
}
@end
@implementation Swap
@end
static NSMutableArray<Swap *> *swaps; // for pipelines that a draw has used; GPU thread only
static u64 swapped;
static int swap_mode(void) { // SF_SWAP=0: never; now: before the first draw, for tests
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("SF_SWAP");
        mode = !e ? 1 : !strcmp(e, "0") ? 0 : !strcmp(e, "now") ? 2 : 1;
    }
    return mode;
}
static Swap *swap_plan(MTLRenderPipelineDescriptor *d, id vertex, Shader *ps, const SmLink *l, id key, u32 vs) {
    if (!prelude_dyn || !swap_mode() || !ps || ps->info.depth) return nil; // a depth must not change either
    Swap *w = [Swap new];
    w->d = [d copy], w->vertex = vertex, w->ps = ps, w->l = *l, w->key = [key copy], w->vs = vs;
    return w;
}
static void swap_later(Swap *w, id first) { // a draw uses `first`
    if (!w) return;
    w->first = first;
    if (!swaps) swaps = [NSMutableArray array];
    [swaps addObject:w];
}
static void swap_begin(Swap *w, Shader *s) {
    w->wait = dispatch_group_create();
    dispatch_group_enter(w->wait);
    id<MTLDevice> device = dev;
    dispatch_async(dispatch_get_global_queue(swap_mode() == 2 ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            NSData *key = [NSData dataWithBytes:&w->l length:sizeof w->l];
            id fn;
            @synchronized(s) { fn = s->whole[key]; }
            if (!fn) {
                char err[160];
                SmInfo info;
                char *m = sm4_msl_dyn(s->code, s->words, s->sig, (int)s->nsig, &w->l, &info, err, 0);
                fn = m ? compile_text(device, nil, m, s->num) : nil;
                if (fn) @synchronized(s) {
                    if (!s->whole) s->whole = [NSMutableDictionary dictionary];
                    s->whole[key] = fn;
                }
            }
            id vf = result(w->vertex);
            if (fn && vf) {
                w->d.vertexFunction = vf, w->d.fragmentFunction = fn;
                w->d.vertexPreloadedLibraries = @[prelude_dyn];
                NSError *e = nil;
                w->second = build_pipeline_named(device, w->d, &e, w->vs, s->num);
                if (!w->second) LOG(1, "gpu: no second pipeline from shaders %u and %u: %s\n", w->vs, s->num, e.localizedDescription.UTF8String);
            }
        }
        dispatch_group_leave(w->wait);
    });
}
static void swap_pipelines(int all) { // GPU thread, between submissions; all: begin and finish every one
    enum { AtOnce = 2 };
    static u64 last;
    if (!swaps.count) return;
    u64 t = host_ns();
    if (!all && t - last < 20000000) return;
    last = t;
    int running = 0;
    for (NSUInteger i = 0; i < swaps.count;) {
        Swap *w = swaps[i];
        if (!w->wait) { i++; continue; }
        if (dispatch_group_wait(w->wait, all ? DISPATCH_TIME_FOREVER : DISPATCH_TIME_NOW)) { running++, i++; continue; }
        if (w->second) {
            if (pipes[w->key] == w->first) pipes[w->key] = w->second, swapped++;
            else if (pipes_old[w->key] == w->first) pipes_old[w->key] = w->second, swapped++;
        }
        [swaps removeObjectAtIndex:i];
        if (shaderstat_on()) fprintf(stderr, "shaderstat: %llu pipelines swapped, %lu to go\n", swapped, swaps.count);
    }
    for (NSUInteger i = 0; i < swaps.count && (all || (running < AtOnce && !atomic_load(&urgent)));) {
        Swap *w = swaps[i];
        Shader *ps = w->ps;
        if (w->wait) { i++; continue; }
        if (!ps || (pipes[w->key] != w->first && pipes_old[w->key] != w->first)) { [swaps removeObjectAtIndex:i]; continue; }
        swap_begin(w, ps), running++, i++;
    }
    if (all && running) swap_pipelines(1);
}
static void trim_pipes(void) { // two generations: active pipelines stay hot, old ones age out
    enum { PIPE_CAP = 8192, PIPE_COOL = 4096 };
    if (pipes_cool) { pipes_cool--; return; }
    if (pipes.count < PIPE_CAP) return;
    NSMutableDictionary *keep = [NSMutableDictionary dictionary];
    for (id k in pipes_old) {
        id v = pipes_old[k];
        if ([v isKindOfClass:[Job class]] && dispatch_group_wait(((Job *)v)->wait, DISPATCH_TIME_NOW))
            keep[k] = v;
    }
    pipes_old = pipes;
    pipes = keep;
    pipes_cool = PIPE_COOL;
}
static id<MTLRenderPipelineState> pipeline_mode(Shader *last, u32 width, int tess) {
    // The dictionary copies keys on insertion. Reuse the lookup key on hits.
    static PKey *pk;
    if (!pk) pk = [PKey new];
    memset(&pk->k, 0, sizeof pk->k);
    Key *k = &pk->k;
    Shader *vs = g->sh[SM_VS], *ps = g->sh[SM_PS];
    Shader9 *v9 = nil, *p9 = nil;
    Sf9Key keys[2];
    if (g->nine) {
        if (!prepare9(&v9, &p9, keys)) return nil;
        vs = ps = nil;
    } else if (last) vs = last;
    k->vs = v9 ? v9->num : vs->num, k->ps = p9 ? p9->num : ps ? ps->num : 0, k->layout = last ? ~0u : g->layout ? g->layout->num : 0, k->blend = g->blend ? g->blend->num : 0, k->samples = pass_samples;
    k->tclass = last ? width : g->topo == 1 ? 1 : g->topo == 2 || g->topo == 3 ? 2 : 3;
    u32 used = 0;
    if (!last && g->layout)
        for (u32 i = 0; i < g->layout->n; i++)
            used |= 1u << (g->layout->w[1 + i * 6] & 15);
    for (int i = 0; i < 16; i++)
        k->stride[i] = used >> i & 1 && g->vb[i] ? g->vbs[i] : 0;
    if (scanning) k->samples = 1;
    for (int i = 0; i < 8; i++) {
        RView *v = g->rtv[i];
        k->rf[i] = scanning ? predicted_target(v, 0) : pass_rt[i].pixelFormat;
        if (k->rf[i]) {
            k->rt[i] = v ? format(v->format).type : 5;
            if (scanning) k->samples = MIN(MAX(1u, v->r->d.samples), 8u);
        }
    }
    u32 df = scanning ? predicted_target(g->dsv, 1) : (u32)pass_ds.pixelFormat;
    if (scanning && df) k->samples = MIN(MAX(1u, g->dsv->r->d.samples), 8u);
    k->ds = df;
    if (last) k->stream = raster_stream(last), k->tess = (uint8_t)tess;
    while (scanning && k->samples > 1 && ![dev supportsTextureSampleCount:k->samples]) k->samples--; // as make() does
    if (tess)
        variant(SM_DS, &vs->info, &k->color[0], &k->border[0]);
    else if (!last && !v9)
        variant(SM_VS, &vs->info, &k->color[0], &k->border[0]);
    if (ps)
        variant(SM_PS, &ps->info, &k->color[1], &k->border[1]);
    id cache = pk;
    if (v9) {
        NSMutableData *data = [NSMutableData dataWithBytes:k length:sizeof *k];
        [data appendBytes:keys length:sizeof keys];
        cache = data;
    }
    id p = pipes[cache];
    if (!p && pipes_old) {
        p = pipes_old[cache];
        if (p) {
            pipes[cache] = p;
            [pipes_old removeObjectForKey:cache];
        }
    }
    if (p) {
        if (scanning) return nil;
        if (![p isKindOfClass:[Job class]]) {
            if (p == NSNull.null) return nil;
            atomic_fetch_add_explicit(&sstat.cache_hit, 1, memory_order_relaxed);
            return p;
        }
        int retry = 0;
        Swap *plan = ((Job *)p)->swap;
        p = finished_job(pipes, cache, p, &retry);
        if (p) {
            swap_later(plan, p);
            LOG(2, "gpu: prepared pipeline, %llu us waited for the compiler\n", lib_ns / 1000);
            lib_ns = 0;
            return p;
        }
        if (!retry) return nil;
        // A speculative preflight failure was removed; retry once non-speculatively.
    }
    u64 t0 = host_ns();
    SmLink l;
    memset(&l, 0, sizeof l);
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    if (!last && g->layout)
        for (u32 i = 0; i < g->layout->n; i++) {
            const u32 *e = g->layout->w + i * 6;
            int ty;
            MTLVertexFormat f = vformat(e[3], &ty);
            if (e[0] > 30 || e[1] > 15 || (v9 ? e[0] >= 16 || g->attr9[e[0]] > 15 || !keys[0].in[g->attr9[e[0]]].present : !(vs->info.in >> e[0] & 1)))
                continue;
            if (!f) {
                LOG(1, "gpu: vertex format %u\n", e[3]);
                continue;
            }
            u32 at = v9 ? g->attr9[e[0]] : e[0];
            l.intype[at] = ty;
            vd.attributes[at].format = f, vd.attributes[at].offset = e[2], vd.attributes[at].bufferIndex = 30 - e[1];
            MTLVertexBufferLayoutDescriptor *b = vd.layouts[30 - e[1]];
            b.stride = k->stride[e[1]] ? k->stride[e[1]] : 256;
            b.stepFunction = !k->stride[e[1]] || (e[4] && !e[5]) ? MTLVertexStepFunctionConstant : e[4] ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            b.stepRate = b.stepFunction == MTLVertexStepFunctionConstant ? 0 : e[4] ? e[5] : 1;
        }
    l.points = k->tclass == 1;
    if (ps)
        l.in = ps->info.in & (last ? ~0u : ~vs->info.out), l.flat = ps->info.flat;
    l.replay = last ? (tess ? 2 : 1) : 0, l.color = k->color[0], l.border = k->border[0];
    l.stream = k->stream;
    SmLink lv = l;
    id vertex = v9 ? prepare9f(v9, keys, !scanning) : prepare(vs, &lv, !scanning);
    if (!last) d.vertexDescriptor = vd;
    memset(&l, 0, sizeof l);
    l.primitive = last != nil, l.color = k->color[1], l.border = k->border[1];
    for (int i = 0; i < 8; i++)
        l.rt[i] = ps && ps->info.out >> i & 1 ? k->rt[i] : 0;
    const u32 *bw = g->blend ? g->blend->w : 0;
    for (int i = 0; bw && bw[2]; i++) { // a second colour to blend with
        if (i == 6)
            break;
        static const int at[6] = {3, 4, 6, 7, 3, 4};
        u32 f = bw[at[i]];
        if (f >= 16 && f <= 19)
            l.dual = 1, l.rt[1] = l.rt[0];
    }
    id fragment = p9 ? prepare9f(p9, keys + 1, !scanning) : ps ? prepare(ps, &l, !scanning) : nil;
    for (int i = 0; i < 8; i++) {
        if (!k->rf[i])
            continue;
        MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[i];
        a.pixelFormat = k->rf[i];
        const u32 *b = bw ? bw + 2 + (bw[1] ? i : 0) * 8 : 0; // after "alpha to coverage" and "independent"
        u32 m = b ? b[7] : 15;
        a.writeMask = !(ps || (p9 && (keys[1].targets & p9->info.color & (1 << i)))) ? 0 : (m & 1 ? MTLColorWriteMaskRed : 0) | (m & 2 ? MTLColorWriteMaskGreen : 0) | (m & 4 ? MTLColorWriteMaskBlue : 0) | (m & 8 ? MTLColorWriteMaskAlpha : 0);
        if (b && b[0]) {
            static const MTLBlendOperation op[] = {0, MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract, MTLBlendOperationMin, MTLBlendOperationMax};
            a.blendingEnabled = YES;
            a.sourceRGBBlendFactor = bfac(b[1], 0), a.destinationRGBBlendFactor = bfac(b[2], 0), a.rgbBlendOperation = op[b[3] < 6 ? b[3] : 1];
            a.sourceAlphaBlendFactor = bfac(b[4], 1), a.destinationAlphaBlendFactor = bfac(b[5], 1), a.alphaBlendOperation = op[b[6] < 6 ? b[6] : 1];
        }
    }
    if (bw)
        d.alphaToCoverageEnabled = bw[0] != 0;
    if (df) {
        d.depthAttachmentPixelFormat = df;
        if (has_stencil(df)) d.stencilAttachmentPixelFormat = df;
    }
    d.rasterSampleCount = k->samples;
    d.inputPrimitiveTopology = k->tclass == 1 ? MTLPrimitiveTopologyClassPoint : k->tclass == 2 ? MTLPrimitiveTopologyClassLine : MTLPrimitiveTopologyClassTriangle;
    id<MTLDevice> device = dev;
    Swap *plan = v9 ? nil : swap_plan(d, vertex, ps, &l, cache, k->vs);
    if (scanning) {
        Job *j = start_render_pso_async(device, d, vertex, fragment, k->vs, k->ps, 1);
        j->swap = plan, pipes[cache] = j;
        atomic_fetch_add_explicit(&sstat.preflight_queued, 1, memory_order_relaxed);
        st.pipes++;
        return nil;
    }
    NSError *e = nil;
    u64 start = host_ns();
    id vf = result(vertex), ff = result(fragment);
    if (vf && (!fragment || ff)) {
        d.vertexFunction = vf;
        d.fragmentFunction = ff;
        attach_prelude(d, NO);
        p = build_pipeline_named(device, d, &e, k->vs, k->ps);
    } else
        p = nil;
    u64 waited = host_ns() - start;
    lib_ns += waited, lib_ns_all += waited;
    if (!p)
        LOG(0, "gpu: no pipeline from shaders %u and %u: %s\n", k->vs, k->ps, e.localizedDescription.UTF8String);
    pipes[cache] = p ?: NSNull.null;
    if (p) swap_later(plan, p);
    st.pipes++;
    LOG(2, "gpu: pipeline %llu in %llu us, %llu waited for the compiler; %u shaders foreseen, %u not\n", st.pipes, (host_ns() - t0) / 1000, lib_ns / 1000, guessed, unforeseen); lib_ns = 0;
    return p;
}
static id<MTLRenderPipelineState> pipeline(Shader *last, u32 width) { return pipeline_mode(last, width, 0); }

/* ---- draws ---- */
static int plane(RView *v) { // the one slice of a 3D texture that a target is, or -1
    return v->r->t.textureType == MTLTextureType3D && v->layers == 1 && v->layer < MAX(1u, v->r->d.depth >> v->mip) && v->r->t.depth > 1 ? (int)v->layer : -1;
}
static void start_pass(void) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    end_enc();
    pass_w = pass_h = 16384, pass_samples = 1;
    Clear mine[16];
    int nm = 0, nl = 0, pl[8];
    for (int i = 0; i < 8; i++) {
        pass_rt[i] = i < (int)g->nrt && g->rtv[i] ? view_texture(g->rtv[i], 0) : nil;
        if (!pass_rt[i])
            continue;
        p.colorAttachments[i].texture = pass_rt[i], p.colorAttachments[i].loadAction = MTLLoadActionLoad, p.colorAttachments[i].storeAction = MTLStoreActionStore;
        pass_w = MIN(pass_w, pass_rt[i].width), pass_h = MIN(pass_h, pass_rt[i].height), pass_samples = (u32)pass_rt[i].sampleCount;
        pl[i] = plane(g->rtv[i]);
        if (pl[i] >= 0)
            p.colorAttachments[i].depthPlane = pl[i];
        nl = MAX(nl, pl[i] >= 0 ? 1 : (int)(pass_rt[i].textureType == MTLTextureType3D ? pass_rt[i].depth : pass_rt[i].arrayLength));
    }
    pass_ds = g->dsv ? view_texture(g->dsv, 0) : nil;
    if (pass_ds) {
        attach_depth(p, pass_ds);
        pass_w = MIN(pass_w, pass_ds.width), pass_h = MIN(pass_h, pass_ds.height), pass_samples = (u32)pass_ds.sampleCount;
        nl = MAX(nl, (int)pass_ds.arrayLength);
    }
    for (int i = 0; i < nclear;) { // clears of what this pass draws to become part of it
        int hit = -1;
        for (int k = 0; k < 8; k++)
            if (!clears[i].kind && clears[i].t == pass_rt[k] && clears[i].plane == pl[k])
                hit = k;
        if (clears[i].kind && clears[i].t == pass_ds)
            hit = 8;
        if (hit >= 0) {
            mine[nm++] = clears[i];
            set_clear(p, hit, &clears[i]);
            clears[i] = clears[--nclear], clears[nclear].t = nil;
        } else
            i++;
    }
    flush_clears();
    if (nl > 1)
        p.renderTargetArrayLength = nl;
    if (!nl)
        p.renderTargetWidth = pass_w = g->nvp ? MAX(1, (u32)g->vp[0].width) : 1, p.renderTargetHeight = pass_h = g->nvp ? MAX(1, (u32)g->vp[0].height) : 1, p.defaultRasterSampleCount = 1;
    if (g->queries.count) {
        if (!vis || visn > 4000)
            vis = store(32768, 1), visn = 0;
        p.visibilityResultBuffer = vis->b;
    }
    re = [cb() renderCommandEncoderWithDescriptor:p];
    if (!re) { // nothing is bound, whatever is said to a pass that is not there
        for (int i = 0; i < nm; i++)
            mine[i].t = nil;
        return;
    }
    if (g->queries.count) {
        [re setVisibilityResultMode:MTLVisibilityResultModeCounting offset:visn * 8];
        for (RState *q in g->queries)
            [q->parts addObject:@[vis, @(visn)]];
        visn++;
    }
    for (int i = 0; i < nm; i++)
        mine[i].t = nil;
    st.passes++;
    size_cache[0].len = size_cache[1].len = 0;
    g->dirty = D_FULL;
}
static id<MTLBuffer> scrap; // written where nothing is bound
// Bindings or the command own r while marking its serial.
static void use_store(Res *__unsafe_unretained r) { r->s->use = serial; }
static void bind(int stage, const SmInfo *in) { // a shader's resources
    u32 sizes[SM_SIZES] = {0}, ns = 0, color = 0;
    u16 border = 0;
    int white = 0;
    int rstage = stage == SM_PS ? SM_PS : SM_VS;
    if (stage == SM_PS || stage == SM_CS || ((stage == SM_VS || stage == SM_DS) && !ce))
        variant(stage, in, &color, &border);
#define SET(WHAT, ...) do { if (ce) [ce set##WHAT __VA_ARGS__]; else if (rstage == SM_VS) [re setVertex##WHAT __VA_ARGS__]; else [re setFragment##WHAT __VA_ARGS__]; } while (0)
#define SETBUF(B, O, I) do { if (ce) [ce setBuffer:B offset:O atIndex:I]; else render_buffer(rstage, B, O, I); } while (0)
#define SETTEX(T, I) do { if (ce) [ce setTexture:T atIndex:I]; else if (rstage == SM_VS) [re setVertexTexture:T atIndex:I]; else [re setFragmentTexture:T atIndex:I]; } while (0)
#define SETSAMP(T, I) do { if (ce) [ce setSamplerState:T atIndex:I]; else if (rstage == SM_VS) [re setVertexSamplerState:T atIndex:I]; else [re setFragmentSamplerState:T atIndex:I]; } while (0)
    for (int i = 0; i < in->nbind; i++) {
        const SmBind *b = &in->bind[i];
        switch (b->kind) {
        case SM_CB: {
            // The context retains its constant buffers throughout bind.
            Res *__unsafe_unretained r = b->slot < 14 ? g->cb[stage][b->slot] : nil;
            u32 at = r ? g->cbo[stage][b->slot] : 0;
            int ok = r && r->s && r->size > at;
            sizes[ns++] = ok ? (u32)MIN(MIN(r->size - at, g->cbn[stage][b->slot]), (u64)b->size * 16) : 0;
            if (ok) {
                if (!ce) track(r, stage <= SM_VS ? cb_bit(stage, b->slot) : D_FULL);
                use_store(r);
                SETBUF(r->s->b, r->s->off + at, b->metal);
            } else
                SETBUF(zeros, 0, b->metal);
            break;
        }
        case SM_SRVBUF: case SM_UAVBUF: {
            RView *v = b->kind == SM_SRVBUF ? g->srv[stage][b->slot & 127] : g->uav[stage][b->slot & 7];
            Res *r = v ? v->r : nil;
            if (r && r->d.dim == 1 && r->s) {
                u32 el = v->flags & 1 ? 4 : r->d.stride ? r->d.stride : 4;
                u64 at = (u64)v->mip * el, n = (u64)v->mips * el;
                if (at > r->size)
                    at = r->size;
                if (!ce) track(r, D_FULL);
                use_store(r);
                if (b->kind == SM_UAVBUF)
                    gpu_wrote(r);
                SETBUF(r->s->b, r->s->off + at, b->metal);
                sizes[ns++] = (u32)MIN(n, r->size - at);
            } else {
                SETBUF(zeros, 0, b->metal);
                sizes[ns++] = 0;
            }
            break;
        }
        case SM_COUNTER: {
            RView *v = g->uav[stage][b->slot & 7];
            if (v && !v->count)
                v->count = store(16, 1), memset(bytes(v->count), 0, 16);
            if (v)
                v->count->use = serial;
            sizes[ns++] = 4;
            SETBUF(v ? v->count->b : scrap, 0, b->metal);
            break;
        }
        case SM_TEX: case SM_UAVTEX: {
            RView *v = b->kind == SM_TEX ? g->srv[stage][b->slot & 127] : g->uav[stage][b->slot & 7];
            id<MTLTexture> t = v ? view_texture(v, b->dim) : nil;
            if (t && b->depth && !is_depth(t.pixelFormat) && !(b->slot < 32 && color >> b->slot & 1))
                t = nil, st.odd++;
            if (t && v->r->d.dim == 1) {
                if (!ce) track(v->r, D_FULL);
                use_store(v->r);
                if (b->kind == SM_UAVTEX)
                    gpu_wrote(v->r);
            }
            t = t ?: dummy(b->dim, b->type, b->depth);
            SETTEX(t, b->metal);
            break;
        }
        case SM_SAMP: {
            RState *s = b->slot < 16 ? g->samp[stage][b->slot] : nil;
            static id<MTLSamplerState> plain;
            if (!plain)
                plain = [dev newSamplerStateWithDescriptor:({ MTLSamplerDescriptor *q = [MTLSamplerDescriptor new]; q.minFilter = q.magFilter = MTLSamplerMinMagFilterLinear; q.compareFunction = MTLCompareFunctionLess; q; })];
            SETSAMP(s && s->m ? s->m : plain, b->metal);
            if (s && b->slot < 16)
                sizes[SM_FUNC + b->slot] = (s->w[6] & 15) | (s->w[0] & 0x14 ? 16 : 0);
            if (s && b->slot < 16 && border >> b->slot & 1) {
                SETSAMP(s->white, 15 - white);
                white++;
                memcpy(sizes + SM_BORDER + 4 * b->slot, s->w + 7, 16);
            }
            break;
        }
        }
    }
    if (!ce && in->sizes < 0)
        size_cache[rstage].len = 0;
    if (in->sizes >= 0) {
        u32 len = (border || color ? SM_SIZES : MAX(ns, 1u)) * 4;
        if (ce) {
            [ce setBytes:sizes length:len atIndex:in->sizes];
            return;
        }
        // A shader fixes the sizes index and the other buffer indices.
        struct SizeCache *cache = &size_cache[rstage];
        u32 shader = g->sh[stage]->num;
        if (cache->shader == shader && cache->len == len && !memcmp(cache->words, sizes, len))
            return;
        cache->shader = shader, cache->len = len;
        memcpy(cache->words, sizes, len);
        bound.slots[rstage][in->sizes].buffer = nil;
        if (rstage == SM_VS)
            [re setVertexBytes:sizes length:len atIndex:in->sizes];
        else
            [re setFragmentBytes:sizes length:len atIndex:in->sizes];
    }
#undef SET
#undef SETBUF
#undef SETTEX
#undef SETSAMP
}
static void pull_views(int stage, const SmInfo *in) { // before the encoder that uses them starts
    for (int i = 0; i < in->nbind; i++) {
        const SmBind *b = &in->bind[i];
        if (b->kind == SM_TEX || b->kind == SM_SRVBUF) {
            RView *v = g->srv[stage][b->slot & 127];
            if (v)
                pull(v->r);
        } else if (b->kind == SM_CB && b->slot < 14 && g->cb[stage][b->slot])
            pull(g->cb[stage][b->slot]);
    }
}
static MTLCompareFunction cfunc(u32 f) { return f >= 1 && f <= 8 ? (MTLCompareFunction)(f - 1) : MTLCompareFunctionAlways; }
// Replay owns last and the context owns both shaders throughout draw setup.
static int ready_mode(Shader *__unsafe_unretained last, u32 width, int tess) { // everything for a draw; 0: there is nothing to draw
    Shader *__unsafe_unretained vs = g->sh[SM_VS], *__unsafe_unretained ps = g->sh[SM_PS];
    if ((!g->nine && (!vs || vs->bad || (ps && ps->bad))) || (!last && (g->topo < 1 || g->topo > 5)))
        return 0;
    if (!last && re && !nclear && g->dirty && !(g->dirty & D_FULL)) {
        // Storage moved, but the resource, range and shader are unchanged.
        for (int stage = SM_PS; stage <= SM_VS; stage++) {
            if (!(g->dirty & (0x3fffu * cb_bit(stage, 0)))) continue;
            const SmInfo *in = &g->sh[stage]->info;
            for (int i = 0; i < in->nbind; i++) {
                const SmBind *b = &in->bind[i];
                if (b->kind != SM_CB || b->slot >= 14 || !(g->dirty & cb_bit(stage, b->slot))) continue;
                if (stage == SM_VS && (vertex_slots >> b->metal & 1)) continue;
                // The context retains this constant buffer throughout the rebind.
                Res *__unsafe_unretained r = g->cb[stage][b->slot];
                use_store(r);
                render_buffer(stage, r->s->b, r->s->off + g->cbo[stage][b->slot], b->metal);
            }
        }
        g->dirty = 0;
        return 1;
    }
    if (!last && (!re || g->dirty || nclear)) {
        if (g->nine) {
            if (!pull9()) return 0;
        } else {
            pull_views(SM_VS, &vs->info);
            if (ps) pull_views(SM_PS, &ps->info);
        }
        for (int i = 0; i < 16; i++)
            if (g->vb[i])
                pull(g->vb[i]);
        if (g->ib)
            pull(g->ib);
    }
    if (!re)
        start_pass();
    if (!re)
        return 0;
    if (!g->dirty)
        return !g->nine || constants9(0);
    id<MTLRenderPipelineState> p = pipeline_mode(last, width, tess);
    if (!p)
        return 0;
    if (swap_mode() == 2 && swaps.count)
        swap_pipelines(1), p = pipeline_mode(last, width, tess);
    if (bound.pipeline != p) {
        [re setRenderPipelineState:p];
        bound.pipeline = p;
    }
    binding_gen++;
    if (last || g->nine)
        size_cache[0].len = size_cache[1].len = 0;
    MTLViewport v[16];
    MTLScissorRect s[16];
    int n = MAX(g->nvp, 1u), clip = g->raster && g->raster->w[7], some = 0;
    for (int i = 0; i < n; i++) {
        v[i] = i < (int)g->nvp ? g->vp[i] : (MTLViewport){0, 0, pass_w, pass_h, 0, 1};
        s[i] = (MTLScissorRect){0, 0, pass_w, pass_h};
        if (clip && i < (int)g->nsc) {
            MTLScissorRect q = g->sc[i];
            q.x = MIN(q.x, pass_w), q.y = MIN(q.y, pass_h), q.width = MIN(q.width, pass_w - q.x), q.height = MIN(q.height, pass_h - q.y);
            s[i] = q;
        } else if (clip)
            s[i].width = 0;
        if (i < (int)g->nvp) { // Direct3D draws the pixels whose centres are in the viewport, Metal also those that it touches
            double x0 = MAX(0., ceil(v[i].originX - .5)), y0 = MAX(0., ceil(v[i].originY - .5)), x1 = ceil(v[i].originX + v[i].width - .5), y1 = ceil(v[i].originY + v[i].height - .5);
            x0 = MAX(x0, s[i].x), y0 = MAX(y0, s[i].y), x1 = MIN(x1, s[i].x + s[i].width), y1 = MIN(y1, s[i].y + s[i].height);
            s[i] = x1 > x0 && y1 > y0 ? (MTLScissorRect){x0, y0, x1 - x0, y1 - y0} : (MTLScissorRect){0, 0, 0, 0};
        }
        if (s[i].width && s[i].height && v[i].width > 0 && v[i].height > 0)
            some = 1;
        else
            s[i] = (MTLScissorRect){0, 0, 1, 1}, v[i] = (MTLViewport){-2, -2, 1, 1, 0, 1};
    }
    if (!some)
        return 0;
    int first = !bound.count;
    if (bound.count != n || memcmp(bound.vp, v, n * sizeof *v)) {
        [re setViewports:v count:n];
        memcpy(bound.vp, v, n * sizeof *v);
    }
    if (bound.count != n || memcmp(bound.sc, s, n * sizeof *s)) {
        [re setScissorRects:s count:n];
        memcpy(bound.sc, s, n * sizeof *s);
    }
    bound.count = n;
    const u32 *r = g->raster ? g->raster->w : (const u32[]){3, 3, 0, 0, 0, 0, 1, 0, 0};
    if (first || memcmp(bound.raster, r, sizeof bound.raster)) {
        memcpy(bound.raster, r, sizeof bound.raster);
        [re setTriangleFillMode:r[0] == 2 ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
        [re setCullMode:r[1] == 2 ? MTLCullModeFront : r[1] == 3 ? MTLCullModeBack : MTLCullModeNone];
        [re setFrontFacingWinding:r[2] ? MTLWindingCounterClockwise : MTLWindingClockwise];
        float q[2];
        memcpy(q, r + 4, 8);
        [re setDepthBias:(float)(int)r[3] slopeScale:q[1] clamp:q[0]];
        [re setDepthClipMode:r[6] ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
    }
    if (pass_ds) {
        static id<MTLDepthStencilState> plain;
        if (!plain)
            plain = [dev newDepthStencilStateWithDescriptor:({ MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new]; d.depthCompareFunction = MTLCompareFunctionLess; d.depthWriteEnabled = YES; d; })];
        id<MTLDepthStencilState> depth = g->depth ? g->depth->m : plain;
        if (first || bound.depth != depth) {
            [re setDepthStencilState:depth];
            bound.depth = depth;
        }
        if (first || bound.stencil != (g->stref & 255)) {
            bound.stencil = g->stref & 255;
            [re setStencilReferenceValue:bound.stencil];
        }
    }
    if (first || memcmp(bound.blend, g->bf, sizeof bound.blend)) {
        [re setBlendColorRed:g->bf[0] green:g->bf[1] blue:g->bf[2] alpha:g->bf[3]];
        memcpy(bound.blend, g->bf, sizeof bound.blend);
    }
    if (last) {
        u32 layers = pass_ds ? (u32)pass_ds.arrayLength : UINT32_MAX;
        for (int i = 0; i < 8; i++)
            if (pass_rt[i])
                layers = MIN(layers, plane(g->rtv[i]) >= 0 ? 1 : (u32)(pass_rt[i].textureType == MTLTextureType3D ? pass_rt[i].depth : pass_rt[i].arrayLength));
        float view[16][4]; // viewport for snapping to Direct3D's 8 subpixel bits
        for (int i = 0; i < n; i++) {
            view[i][0] = v[i].originX + v[i].width/2, view[i][1] = v[i].originY + v[i].height/2;
            view[i][2] = v[i].width/2, view[i][3] = -v[i].height/2;
        }
        u32 lim_idx = tess ? 25 : 1, view_idx = tess ? 26 : 2;
        bound.slots[SM_VS][lim_idx].buffer = bound.slots[SM_VS][view_idx].buffer = nil;
        [re setVertexBytes:view length:n*16 atIndex:view_idx];
        [re setVertexBytes:(u32[]){layers == UINT32_MAX ? 0 : layers-1,n-1} length:8 atIndex:lim_idx];
        if (tess)
            bind(SM_DS, &last->info);
    } else if (g->nine) {
        if (!constants9(1)) return 0;
    } else
        bind(SM_VS, &vs->info);
    if (!g->nine && ps)
        bind(SM_PS, &ps->info);
    vertex_slots = 0;
    if (!last && g->layout) {
        u32 used = 0;
        for (u32 i = 0; i < g->layout->n; i++)
            used |= 1u << (g->layout->w[1 + i * 6] & 15);
        for (int i = 0; i < 16; i++)
            if (used >> i & 1) {
                vertex_slots |= 1u << (30 - i);
                if (!g->nine && vs->info.sizes == 30 - i) size_cache[SM_VS].len = 0;
                // The context owns the vertex stream through this draw.
                Res *__unsafe_unretained b = g->vb[i];
                if (b && b->s && g->vbo[i] < b->size) {
                    track(b, D_FULL);
                    use_store(b);
                    render_buffer(SM_VS, b->s->b, b->s->off + g->vbo[i], 30 - i);
                } else
                    render_buffer(SM_VS, zeros, 0, 30 - i);
            }
    }
    g->dirty = 0;
    return 1;
}
static int ready(Shader *__unsafe_unretained last, u32 width) { return ready_mode(last, width, 0); }
static MTLPrimitiveType prim(void) {
    static const MTLPrimitiveType t[] = {0, MTLPrimitiveTypePoint, MTLPrimitiveTypeLine, MTLPrimitiveTypeLineStrip, MTLPrimitiveTypeTriangle, MTLPrimitiveTypeTriangleStrip};
    return t[g->topo];
}
static int ready_compute(MTLSize *group) {
    Shader *s = g->sh[SM_CS];
    SmLink l = {0};
    if (!s || s->bad)
        return 0;
    variant(SM_CS, &s->info, &l.color, &l.border);
    id p = kernel(s, &l);
    if (!p) return 0;
    pull_views(SM_CS, &s->info);
    if (!ce || nclear) {
        end_enc();
        flush_clears();
        ce = [cb() computeCommandEncoder];
    }
    [ce setComputePipelineState:p];
    bind(SM_CS, &s->info);
    *group = MTLSizeMake(s->info.group[0], s->info.group[1], s->info.group[2]);
    return 1;
}

#include "expand.h"
#include <arm_neon.h>

/* ---- commands ---- */
// The context owns each page and its slots until set_object on the GPU thread.
// Inline the borrowed lookup so UPDATE needs no autoreleased return value.
static inline __attribute__((always_inline)) id typed(u32 i, Class c) {
    if (i >= OBJ_MAX) return nil;
    HandlePage *__unsafe_unretained page = g->pages[i / PAGE_SLOTS];
    id __unsafe_unretained o = page ? page->slot[i % PAGE_SLOTS] : nil;
    if (!o && scanning && g->base) {
        page = g->base->pages[i / PAGE_SLOTS];
        o = page ? page->slot[i % PAGE_SLOTS] : nil;
    }
    return object_getClass(o) == c ? o : nil;
}
#define RES(i) ((Res *)typed(i, [Res class]))
#define VIEW(i) ((RView *)typed(i, [RView class]))
static RState *state(u32 i, u32 op) {
    RState *s = typed(i, [RState class]);
    return s && s->op == op ? s : nil;
}
static void set_object(u32 i, id o) {
    if (!i || i >= OBJ_MAX) {
        if (i >= OBJ_MAX && !scanning && g && !g->handle_full) {
            g->handle_full = 1;
            LOG(0, "gpu: context %u out of object handles (handle %u, limit %u)\n", g->num, i, (u32)OBJ_MAX);
        }
        return;
    }
    if (scanning && !o) o = NSNull.null; // hide the base handle
    HandlePage *page = g->pages[i / PAGE_SLOTS];
    if (!page) {
        if (!o) return;
        g->pages[i / PAGE_SLOTS] = page = [HandlePage new];
    }
    if (!scanning && (g->queries.count || g->statistics.count)) {
        id old = page->slot[i % PAGE_SLOTS];
        if (old && old != o && [old isKindOfClass:[RState class]] && ((RState *)old)->op == SFC_QUERY) {
            [g->queries removeObject:old];
            [g->statistics removeObject:old];
            [((RState *)old)->parts removeAllObjects];
        }
    }
    put_slot(page, i % PAGE_SLOTS, o);
}
static Res *alloc_res(RAlloc *a) {
    if (!a->r) {
        Res *r = [Res new];
        r->d = a->a.d, r->alloc = a->a.id;
        if (a->a.kind == SFK_LINEAR) {
            r->lin = 1, r->size = r->d.dim == 1 ? r->d.width : a->a.size;
            if (!r->d.mips)
                r->d.mips = 1;
        } else if (!make(r))
            return nil;
        a->r = r;
    }
    return a->r;
}
static float flt(u32 x) { float f; memcpy(&f, &x, 4); return f; }
static RState *new_state(const u32 *a, u32 n, u32 op) {
    RState *s = [RState new];
    s->op = op, s->num = ++nums;
    memcpy(s->w, a, MIN(n * 4, (u32)sizeof s->w));
    return s;
}
static void make_sampler(RState *s) {
    const u32 *w = s->w; // filter, u, v, w, bias, anisotropy, func, border, min, max
    static const MTLSamplerAddressMode m[] = {0, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeMirrorClampToEdge};
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.minFilter = w[0] & 0x10 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.magFilter = w[0] & 4 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.mipFilter = w[0] & 1 ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    d.sAddressMode = m[w[1] < 6 ? w[1] : 3], d.tAddressMode = m[w[2] < 6 ? w[2] : 3], d.rAddressMode = m[w[3] < 6 ? w[3] : 3];
    if ((w[0] & 0x7f) == 0x55)
        d.maxAnisotropy = MAX(1, MIN(16, w[5]));
    if (w[0] & 0x80)
        d.compareFunction = cfunc(w[6]);
    float lo = flt(w[11]), hi = flt(w[12]);
    d.lodMinClamp = lo == lo ? MIN(1000, MAX(0, lo)) : 0, d.lodMaxClamp = hi == hi ? MAX(d.lodMinClamp, MIN(1000, hi)) : 1000;
    if (@available(macOS 26.0, *))
        d.lodBias = flt(w[4]);
    float q[4];
    memcpy(q, w + 7, 16);
    int edge = w[1] == 4 || w[2] == 4 || w[3] == 4, grey = q[0] == q[1] && q[0] == q[2];
    float rgb = q[0] + q[1] + q[2];
    d.borderColor = rgb > 1.5f && rgb + q[3] > 2 ? MTLSamplerBorderColorOpaqueWhite : q[3] >= .5f ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorTransparentBlack;
    if (edge && !(w[0] & 0x80) && !(grey && ((q[0] == 0 && (q[3] == 0 || q[3] == 1)) || (q[0] == 1 && q[3] == 1)))) {
        s->nearest = [dev newSamplerStateWithDescriptor:d];
        d.borderColor = MTLSamplerBorderColorOpaqueWhite;
        s->white = [dev newSamplerStateWithDescriptor:d];
        d.borderColor = MTLSamplerBorderColorTransparentBlack;
    }
    s->m = [dev newSamplerStateWithDescriptor:d];
}
static void make_depth(RState *s) {
    const u32 *w = s->w; // enable, write, func, stencil, read mask, write mask, 4 for the front, 4 for the back
    static const MTLStencilOperation op[] = {0, MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace, MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationInvert, MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap};
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = w[0] ? cfunc(w[2]) : MTLCompareFunctionAlways;
    d.depthWriteEnabled = w[0] && w[1];
    for (int k = 0; k < 2 && w[3]; k++) {
        const u32 *f = w + 6 + k * 4;
        MTLStencilDescriptor *x = [MTLStencilDescriptor new];
        x.stencilFailureOperation = op[f[0] < 9 ? f[0] : 1], x.depthFailureOperation = op[f[1] < 9 ? f[1] : 1], x.depthStencilPassOperation = op[f[2] < 9 ? f[2] : 1];
        x.stencilCompareFunction = cfunc(f[3]);
        x.readMask = w[4], x.writeMask = w[5];
        if (k)
            d.backFaceStencil = x;
        else
            d.frontFaceStencil = x;
    }
    s->m = [dev newDepthStencilStateWithDescriptor:d];
}
static void add_clear(id<MTLTexture> t, int pl, u32 kind, const double *v) {
    if (!t)
        return;
    if (re)
        end_enc();
    for (int i = 0; i < nclear; i++)
        if (clears[i].t == t && clears[i].plane == pl) {
            if (!kind || kind == 3 || kind == clears[i].kind) {
                clears[i].kind = kind;
                memcpy(clears[i].v, v, 32);
            } else {
                clears[i].v[kind - 1] = v[kind - 1];
                clears[i].kind |= kind;
            }
            return;
        }
    if (nclear == 16)
        flush_clears();
    clears[nclear].t = t, clears[nclear].plane = pl, clears[nclear].kind = kind;
    memcpy(clears[nclear++].v, v, 32);
}
static void shown(Res *r);
static void query_end(RState *q, Res *r, u32 off) {
    u32 kind = q->w[0];
    NSArray *parts = [q->parts copy];
    [g->queries removeObject:q];
    [g->statistics removeObject:q];
    if (re && parts.count)
        end_enc(); // counting stops with the pass
    if (!r || !r->lin || off + 32ull > r->size)
        return;
    u64 a = r->addr + off;
    r->back = serial, r->seen = 0;
    cb();
    [now->after addObject:^{
        u64 v[4] = {0};
        if (kind == 1 || kind == 5)
            for (NSArray *p in parts) {
                Store *s = p[0];
                v[0] += ((u64 *)bytes(s))[[p[1] unsignedIntValue]];
            }
        if (stats_kind(kind)) {
            for (Store *s in parts) {
                const u32 *p = (const u32 *)bytes(s);
                v[0] += p[0], v[1] += p[1];
            }
            if (kind == 7 || kind >= 13) v[0] = v[0] != v[1];
        }
        if (kind == 0)
            v[0] = 1;
        if (kind == 2)
            v[0] = host_ns();
        if (kind == 3)
            v[0] = 1000000000;
        if (kind == 5)
            v[0] = v[0] != 0;
        linear(a, v, 32, 1);
    }];
}
static const uint8_t arity[SFC_COUNT] = { // words that must be there, after the first
    [SFC_SHADER9] = 3, [SFC_SET9] = 2, [SFC_FILL9] = 7, [SFC_BLT9] = 11, [SFC_GDI] = 17, [SFC_READ] = 6,
    [SFC_SO_DECL] = 8, [SFC_SET_SO] = 1,
    [SFC_MAP] = 2, [SFC_BLT] = 12, [SFC_FILL] = 3, [SFC_RESOURCE] = 13, [SFC_VIEW] = 10, [SFC_BLOB] = 3, [SFC_SHADER] = 4, [SFC_LAYOUT] = 2, [SFC_BLEND] = 67, [SFC_DEPTH] = 15, [SFC_RASTER] = 10, [SFC_SAMPLER] = 14, [SFC_QUERY] = 2, [SFC_DESTROY] = 1,
    [SFC_UPDATE] = 11, [SFC_COPY] = 13, [SFC_COPY_ALL] = 2, [SFC_RESOLVE] = 5, [SFC_MIPS] = 1, [SFC_CLEAR_RT] = 5, [SFC_CLEAR_DS] = 4, [SFC_CLEAR_UAV] = 6, [SFC_STRUCT_COUNT] = 3, [SFC_SET_VB] = 2, [SFC_SET_IB] = 3, [SFC_SET_TOPOLOGY] = 1, [SFC_SET_LAYOUT] = 1,
    [SFC_SET_SHADER] = 2, [SFC_SET_CB] = 2, [SFC_SET_CB_AT] = 2, [SFC_SET_SRV] = 2, [SFC_SET_SAMPLER] = 2, [SFC_SET_TARGETS] = 2, [SFC_SET_UAV] = 2, [SFC_SET_BLEND] = 6, [SFC_SET_DEPTH] = 2, [SFC_SET_RASTER] = 1, [SFC_SET_VIEWPORT] = 1, [SFC_SET_SCISSOR] = 1,
    [SFC_DRAW] = 4, [SFC_DRAW_INDEXED] = 5, [SFC_DRAW_INDIRECT] = 3, [SFC_DISPATCH] = 3, [SFC_DISPATCH_INDIRECT] = 2, [SFC_BEGIN] = 1, [SFC_ROTATE] = 1, [SFC_END] = 3,
};
static void reset_state(void) {
    g->nine = g->changed9 = 0;
    memset(&g->shadow, 0, sizeof g->shadow);
    for (int i = 0; i < 3; i++) g->constant9[i] = nil;
    for (int i = 0; i < 16; i++)
        g->vb[i] = nil, g->vbs[i] = g->vbo[i] = 0;
    for (int s = 0; s < 6; s++) {
        g->sh[s] = nil;
        for (int i = 0; i < 14; i++) g->cb[s][i] = nil, g->cbo[s][i] = 0, g->cbn[s][i] = ~0u;
        for (int i = 0; i < 16; i++) g->samp[s][i] = nil;
        for (int i = 0; i < 128; i++) g->srv[s][i] = nil;
        for (int i = 0; i < 8; i++) g->uav[s][i] = nil;
    }
    for (int i = 0; i < 8; i++) g->rtv[i] = nil;
    for (int i = 0; i < 4; i++) g->so[i] = nil;
    g->ib = nil, g->dsv = nil, g->layout = g->blend = g->depth = g->raster = nil;
    g->nrt = g->nvp = g->nsc = g->topo = g->stref = 0, g->smask = ~0u;
    g->bf[0] = g->bf[1] = g->bf[2] = g->bf[3] = 1;
}
static int gdi_ok(Res *r, int target) { // what SFC_GDI may read or draw: a plain 2D colour texture of 8-bit channels
    id<MTLTexture> t = r->t;
    if (!t || r->d.dim == 1 || t.textureType != MTLTextureType2D || t.sampleCount != 1)
        return 0;
    MTLPixelFormat f = t.pixelFormat;
    int ok = f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB || f == MTLPixelFormatRGBA8Unorm || f == MTLPixelFormatRGBA8Unorm_sRGB;
    if (!target)
        ok |= f == MTLPixelFormatR8Unorm || f == MTLPixelFormatA8Unorm;
    return ok && (!target || t.usage & MTLTextureUsageRenderTarget);
}
static id<MTLTexture> scratch_copy(id<MTLTexture> t) { // a copy of the first level, for a pass that also draws into t
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:display_format(t.pixelFormat) width:t.width height:t.height mipmapped:NO];
    x.storageMode = MTLStorageModePrivate, x.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> c = [dev newTextureWithDescriptor:x], v = display_view(t);
    if (!c || !v)
        return nil;
    [blit() copyFromTexture:v sourceSlice:0 sourceLevel:0 sourceOrigin:org(0, 0, 0) sourceSize:MTLSizeMake(t.width, t.height, 1) toTexture:c destinationSlice:0 destinationLevel:0 destinationOrigin:org(0, 0, 0)];
    return c;
}
static int differs(const u8 *a, const u8 *b, u32 n) {
    u32 i = 0;
    for (; i + 128 <= n; i += 128) {
        uint8x16_t x = vdupq_n_u8(0);
        for (u32 k = 0; k < 128; k += 16)
            x = vorrq_u8(x, veorq_u8(vld1q_u8(a + i + k), vld1q_u8(b + i + k)));
        if (vmaxvq_u8(x))
            return 1;
    }
    return memcmp(a + i, b + i, n - i) != 0;
}
// The program added to a buffer and promised to leave alone what earlier draws use: the pages that changed go into the same storage.
static void read_changes(Res *__unsafe_unretained r, u64 from, u32 n) {
    u8 *dst = bytes(r->s), page[SF_PAGE];
    for (u32 at = 0, k; at < n; at += k) {
        k = MIN(n - at, SF_PAGE - (u32)((from + at) & (SF_PAGE - 1)));
        u64 a = from + at - SF_APERTURE_BASE, pfn = a < SF_APERTURE_SIZE ? gart[a / SF_PAGE] : 0;
        const u8 *src = pfn ? guest(pfn << 12) : NULL;
        if (!src || !differs(dst + at, src + (a & (SF_PAGE - 1)), k))
            continue;
        memcpy(page, src + (a & (SF_PAGE - 1)), k); // the program may be writing to this page
        memcpy(dst + at, page, k);
    }
}
// SFC_READ: the program wrote straight into memory that Windows keeps in the aperture. It writes there again once it sees the number.
static int read_buffer(const u32 *a, const SfRef *ref, u32 nref) {
    RAlloc *m = a[1] < nref ? allocs[@(ref[a[1]].id)] : nil;
    u64 at = m ? ref[a[1]].address : 0;
    if (!m || m->a.kind != SFK_LINEAR || !(m->a.flags & SFA_READ) || at < SF_APERTURE_BASE || a[4] & 3 || a[4] < a[2] || (u64)a[4] + 4 > m->a.size)
        return 0;
    Res *r = typed(a[0], Res.class);
    if (r && r->d.dim == 1 && !r->lin && r->s) {
        if (a[3] & SFU_NOOVERWRITE && !r->gpu && a[2] <= r->size)
            read_changes(r, at, a[2]);
        else
            write_buffer_from(r, 0, NULL, at, a[2], a[3] & ~SFU_NOOVERWRITE);
    }
    atomic_thread_fence(memory_order_release);
    linear(at + a[4], (void *)(a + 5), 4, 1);
    return 1;
}
static int kernel_command(u32 op, const u32 *a, u32 n, const SfRef *ref, u32 nref) {
    switch (op) {
    case SFC_MAP:
        if (a[0] > SF_APERTURE_SIZE / SF_PAGE || a[1] > SF_APERTURE_SIZE / SF_PAGE - a[0])
            return 0;
        for (u32 i = 0; i < a[1]; i++)
            gart[a[0] + i] = n >= 2 + (i + 1) * 2 ? a[2 + i * 2] | (u64)a[3 + i * 2] << 32 : 0;
        return 1;
    case SFC_BLT: {
        RAlloc *s = a[0] < nref ? allocs[@(ref[a[0]].id)] : nil, *d = a[1] < nref ? allocs[@(ref[a[1]].id)] : nil;
        Res *x = s ? alloc_res(s) : nil, *y = d ? alloc_res(d) : nil;
        if (x && y && n >= 12 + a[11] * 4) {
            blt(x, y, a + 2, a + 12, a[11]);
            shown(y);
        }
        return 1;
    }
    case SFC_GDI: {
        Res *r[3] = {nil, nil, nil};
        for (int i = 0; i < 3; i++) {
            RAlloc *x = a[i] < nref ? allocs[@(ref[a[i]].id)] : nil;
            r[i] = x ? alloc_res(x) : nil;
        }
        if (!r[1] || n < 17 + (u64)a[16] * 4 || a[16] > 4096 || (a[0] != ~0u && !r[0]) || (a[3] == 3 && !r[2]))
            return 1;
        for (int i = 0; i < 3; i++)
            if (r[i]) pull(r[i]); // LINEAR ones: their memory into their texture
        Res *d = r[1];
        if (!gdi_ok(d, 1) || (r[0] && !gdi_ok(r[0], 0)) || (r[2] && !gdi_ok(r[2], 0)))
            return 1;
        u32 b[14];
        memcpy(b, a + 2, sizeof b); // b[0] ref of the alpha surface, then mode, rop, colour, param, rects, source pitch
        b[0] = 0;
        id<MTLTexture> dt = display_view(d->t), st = r[0] ? display_view(r[0]->t) : nil, xt = r[2] ? display_view(r[2]->t) : nil;
        if (!dt || (r[0] && !st) || (r[2] && !xt))
            return 1;
        if (r[0] == d) st = scratch_copy(d->t); // read and drawn in one pass: the source from a copy
        if (r[2] == d) xt = scratch_copy(d->t);
        if ((r[0] && !st) || (r[2] && !xt))
            return 1;
        gdi(dt, st, xt, b, (const int *)(a + 17), a[16]), wrote_texture(d);
        if (d->lin) { // and back to its memory: the destination rect
            int x0 = MAX((int)a[11], 0), y0 = MAX((int)a[12], 0), x1 = MIN((int)a[13], (int)d->d.width), y1 = MIN((int)a[14], (int)d->d.height);
            unsigned blk, bn = sf_bytes(d->d.format, &blk);
            if (x0 < x1 && y0 < y1 && bn && blk == 1) {
                u32 p, q, w = x1 - x0, h = y1 - y0, row = w * bn, sp = SF_ALIGN_PITCH(row);
                u64 img = (u64)sp * h, at = sf_layout(&d->d, 0, &p, &q) + (u64)y0 * p + (u64)x0 * bn;
                Store *t = img <= UINT32_MAX ? store(img, 0) : nil;
                if (!t)
                    return 1;
                [blit() copyFromTexture:d->t sourceSlice:0 sourceLevel:0 sourceOrigin:org(x0, y0, 0) sourceSize:MTLSizeMake(w, h, 1)
                               toBuffer:t->b destinationOffset:t->off destinationBytesPerRow:sp destinationBytesPerImage:img];
                push_back(d, at, p, q, row, h, 1, t, sp, (u32)img);
            }
        }
        shown(d);
        return 1;
    }
    case SFC_FILL: {
        RAlloc *d = a[0] < nref ? allocs[@(ref[a[0]].id)] : nil;
        Res *y = d ? alloc_res(d) : nil;
        if (!y || n < 3 + a[2] * 4 || a[2] > 4096)
            return 1;
        for (u32 i = 0; i < a[2]; i++) {
            int r[4];
            memcpy(r, a + 3 + i * 4, 16);
            r[0] = MAX(r[0], 0), r[1] = MAX(r[1], 0), r[2] = MIN(r[2], (int)y->d.width), r[3] = MIN(r[3], (int)y->d.height);
            if (r[0] >= r[2] || r[1] >= r[3])
                continue;
            u32 w = r[2] - r[0], h = r[3] - r[1];
            u32 *p = malloc((u64)w * h * 4);
            for (u64 k = 0; k < (u64)w * h; k++)
                p[k] = a[1];
            update(y, (u32[]){0, 0, r[0], r[1], 0, w, h, 1, w * 4, w * h * 4}, (u8 *)p, (u64)w * h * 4);
            free(p);
        }
        shown(y);
        return 1;
    }
    }
    return 0;
}
static int command_make(u32 op, const u32 *a, u32 n, const SfRef *ref, u32 nref) {
    switch (op) {
    case SFC_SHADER9: return shader9(a);
    case SFC_SET9: return set9(a, n);
    case SFC_FILL9: case SFC_BLT9: return quad9(a, n, op == SFC_BLT9);
    case SFC_NOP: return 1;
    case SFC_READ: return read_buffer(a, ref, nref);
    case SFC_MAP: case SFC_BLT: case SFC_FILL: case SFC_GDI: leaves = 1; return kernel_command(op, a, n, ref, nref);
    case SFC_RESOURCE: {
        if (a[1] != ~0u) {
            RAlloc *x = a[1] < nref ? allocs[@(ref[a[1]].id)] : nil;
            if (!x) {
                LOG(1, "gpu: allocation %u of %u is not there\n", a[1], nref);
                return 1;
            }
            // Views and bindings can outlive both the handle and the ref list.
            if (x->a.kind != SFK_TEXTURE || (x->a.flags & (SFA_CPU | SFA_PRIMARY)))
                g->cpu_visible = 1;
            if (!g->imports)
                g->imports = [NSMutableIndexSet indexSet];
            [g->imports addIndex:x->a.id];
            set_object(a[0], alloc_res(x));
            return 1;
        }
        Res *r = [Res new];
        memcpy(&r->d, a + 2, sizeof r->d);
        if (r->d.dim < 1 || r->d.dim > 5 || (r->d.dim == 1 && r->d.width > 1u << 30) || !make(r))
            r = nil;
        set_object(a[0], r);
        return 1;
    }
    case SFC_VIEW: {
        RView *v = [RView new];
        v->r = RES(a[1]);
        v->kind = a[2], v->format = a[3], v->dim = a[4], v->mip = a[5], v->mips = a[6], v->layer = a[7], v->layers = a[8], v->flags = a[9];
        if (v->r && !v->format)
            v->format = v->r->d.format;
        set_object(a[0], v->r ? v : nil);
        return 1;
    }
    case SFC_BLOB: {
        u32 k = (n - 2) * 4;
        if (a[1] > 64 << 20 || a[0] > a[1] || k > ((a[1] + 3) & ~3u) - a[0])
            return 0;
        if (!a[0] || !g->blob)
            g->blob = [NSMutableData dataWithLength:(a[1] + 3) & ~3u];
        else if (scanning && g->base && g->blob == g->base->blob)
            g->blob = [g->blob mutableCopy];
        if (a[0] + k <= g->blob.length)
            memcpy((u8 *)g->blob.mutableBytes + a[0], a + 2, k);
        return 1;
    }
    case SFC_SHADER: {
        Shader *s = [Shader new];
        char err[160];
        if (a[1] > 5 || a[2] > 32 || a[3] > 1 << 24 || a[2] * 12 + (u64)a[3] * 4 > g->blob.length)
            return 0;
        s->num = ++nums, s->stage = a[1], s->nsig = a[2], s->words = a[3];
        const u32 *b = g->blob.bytes;
        for (u32 i = 0; i < a[2]; i++)
            s->sig[i] = (SmSig){b[i * 3], b[i * 3 + 1], b[i * 3 + 2]};
        s->code = malloc((size_t)a[3] * 4 + 4);
        memcpy(s->code, b + a[2] * 3, (size_t)a[3] * 4);
        s->var = [NSMutableDictionary dictionary];
        char *m = sm4_msl(s->code, s->words, s->sig, (int)s->nsig, 0, &s->info, err);
        if (!m || s->info.stage != s->stage) {
            LOG(0, "gpu: shader %u, stage %u: %s\n", s->num, a[1], m ? "another stage's" : err);
            s->bad = 1;
        }
        free(m);
        g->blob = nil;
        s->uints = n > 4 ? a[4] : 0, s->ints = n > 5 ? a[5] : 0;
        set_object(a[0], s);
        if (!s->bad)
            foresee(s);
        return 1;
    }
    case SFC_LAYOUT: {
        if (a[1] > (n - 2) / 6)
            return 0;
        RState *s = new_state(a + 2, MIN(n - 2, 96u), op);
        s->n = MIN(a[1], 16u);
        if (a[1] > 16)
            LOG(1, "gpu: %u vertex elements\n", a[1]);
        set_object(a[0], s);
        return 1;
    }
    case SFC_BLEND: case SFC_RASTER: set_object(a[0], new_state(a + 1, n - 1, op)); return 1;
    case SFC_QUERY: {
        RState *s = new_state(a + 1, n - 1, op);
        s->parts = [NSMutableArray array];
        set_object(a[0], s);
        return 1;
    }
    case SFC_DEPTH: case SFC_SAMPLER: {
        if (op == SFC_SAMPLER)
            for (int i = 5; i <= 13; i++)
                if (i != 6 && i != 7 && i < 12 && !isfinite(flt(a[i]))) return 0; // MinLOD and MaxLOD may be -inf and +inf
        RState *s = new_state(a + 1, n - 1, op);
        if (op == SFC_DEPTH)
            make_depth(s);
        else
            make_sampler(s);
        set_object(a[0], s);
        return 1;
    }
    default: return -1;
    }
    return 1;
}

static int command_copy(u32 op, const u32 *a, u32 n) {
    switch (op) {
    case SFC_DESTROY: if (g->nine) g->dirty = 1; set_object(a[0], nil); return 1;
    case SFC_UPDATE: {
        // UPDATE cannot replace its own handle while decoding this command.
        Res *__unsafe_unretained r = RES(a[0]);
        if (r)
            update(r, a + 1, (const u8 *)(a + 11), (u64)(n - 11) * 4), shown(r);
        return 1;
    }
    case SFC_COPY: {
        Res *d = RES(a[0]), *s = RES(a[5]);
        if (d && s)
            copy(d, a[1], a[2], a[3], a[4], s, a[6], a[7], a[8], a[9], a[10], a[11], a[12]), shown(d);
        return 1;
    }
    case SFC_COPY_ALL: {
        Res *d = RES(a[0]), *s = RES(a[1]);
        if (!d || !s)
            return 1;
        u32 k = d->d.dim == 1 ? 1 : MAX(d->d.mips, 1u) * MAX(d->d.array, 1u);
        for (u32 i = 0; i < k; i++)
            copy(d, i, 0, 0, 0, s, i, 0, 0, 0, 0, 0, 0);
        shown(d);
        return 1;
    }
    case SFC_RESOLVE: {
        Res *d = RES(a[0]), *s = RES(a[2]);
        if (!d || !s || !d->t || !s->t)
            return 1;
        if (s->t.sampleCount < 2) {
            copy(d, a[1], 0, 0, 0, s, a[3], 0, 0, 0, 0, 0, 0), shown(d);
            return 1;
        }
        if (a[3] >= MAX(s->d.array, 1u) || a[1] / MAX(d->d.mips, 1u) >= MAX(d->d.array, 1u) || d->t.sampleCount > 1)
            return 1;
        end_enc();
        flush_clears();
        MTLPixelFormat f = format(a[4]).f;
        MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *c = p.colorAttachments[0];
        c.texture = f && f != s->f && castable(s->d.format, a[4]) ? [s->t newTextureViewWithPixelFormat:f] : s->t;
        c.slice = a[3];
        c.resolveTexture = f && f != d->f && castable(d->d.format, a[4]) ? [d->t newTextureViewWithPixelFormat:f] : d->t;
        if (!c.texture || !c.resolveTexture)
            return 1;
        c.resolveLevel = a[1] % d->d.mips, c.resolveSlice = a[1] / d->d.mips;
        id<MTLTexture> mid = nil;
        if (c.texture.pixelFormat != c.resolveTexture.pixelFormat) { // the samples into one of their own format, then its colours into the other order
            MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.texture.pixelFormat width:c.texture.width height:c.texture.height mipmapped:NO];
            t.storageMode = MTLStorageModePrivate, t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            if (!recolours(d->t, c.texture.pixelFormat) || !(mid = [dev newTextureWithDescriptor:t]))
                return 1;
            c.resolveTexture = mid, c.resolveLevel = c.resolveSlice = 0;
        }
        c.loadAction = MTLLoadActionLoad, c.storeAction = MTLStoreActionStoreAndMultisampleResolve;
        [[cb() renderCommandEncoderWithDescriptor:p] endEncoding];
        if (mid) {
            u32 m = a[1] % d->d.mips;
            int box[4] = {0, 0, (int)MIN(mid.width, (NSUInteger)sf_mip(d->d.width, m)), (int)MIN(mid.height, (NSUInteger)sf_mip(d->d.height, m))};
            if (!recolour(d->t, m, a[1] / d->d.mips, mid, 0, 0, box, box))
                return 1;
        }
        wrote_texture(d), shown(d);
        return 1;
    }
    case SFC_MIPS: {
        RView *v = VIEW(a[0]);
        id<MTLTexture> t = v ? view_texture(v, v->r->t.textureType == MTLTextureType3D ? 5 : v->r->t.arrayLength > 1 ? 8 : 3) : nil;
        if (t.mipmapLevelCount > 1)
            [blit() generateMipmapsForTexture:t], wrote_texture(v->r);
        return 1;
    }
    case SFC_CLEAR_RT: {
        RView *v = VIEW(a[0]);
        if (v)
            add_clear(view_texture(v, 0), plane(v), 0, (double[]){flt(a[1]), flt(a[2]), flt(a[3]), flt(a[4])}), shown(v->r);
        return 1;
    }
    case SFC_CLEAR_DS: {
        RView *v = VIEW(a[0]);
        id<MTLTexture> t = v ? view_texture(v, 0) : nil;
        u32 k = a[1] & (has_stencil(t.pixelFormat) ? 3 : 1);
        if (k && t)
            add_clear(t, -1, k, (double[]){flt(a[2]), a[3], 0, 0});
        return 1;
    }
    case SFC_CLEAR_UAV: {
        RView *v = VIEW(a[0]);
        Res *r = v ? v->r : nil;
        if (r && r->d.dim == 1 && r->s) { // one word's pattern covers the usual case
            u32 el = v->flags & 1 ? 4 : r->d.stride ? r->d.stride : 4, k = (u32)MIN((u64)v->mips * el, r->size - MIN(r->size, (u64)v->mip * el));
            Store *s = store(k, 0);
            for (u32 i = 0; i < k / 4; i++)
                ((u32 *)bytes(s))[i] = a[2];
            s->use = r->s->use = serial, gpu_wrote(r);
            if (k & ~3u)
                [blit() copyFromBuffer:s->b sourceOffset:s->off toBuffer:r->s->b destinationOffset:r->s->off + (u64)v->mip * el size:k & ~3u];
        } else if (r && r->t) {
            id<MTLTexture> t = view_texture(v, 0);
            if (t && t.usage & MTLTextureUsageRenderTarget)
                add_clear(t, plane(v), 0, a[1] ? (double[]){flt(a[2]), flt(a[3]), flt(a[4]), flt(a[5])} : (double[]){a[2], a[3], a[4], a[5]});
        }
        return 1;
    }
    case SFC_STRUCT_COUNT: {
        Res *d = RES(a[0]);
        RView *v = VIEW(a[2]);
        if (!d || d->d.dim != 1 || a[1] & 3 || a[1] + 4ull > d->size)
            return 1;
        if (!v || !v->count) {
            write_buffer(d, a[1], (const u8 *)&(u32){0}, 4, 0);
            return 1;
        }
        v->count->use = serial;
        if (d->lin) {
            Store *t = store(16, 0);
            [blit() copyFromBuffer:v->count->b sourceOffset:0 toBuffer:t->b destinationOffset:t->off size:4];
            push_back(d, a[1], 4, 4, 4, 1, 1, t, 4, 4);
        } else if (d->s) {
            d->s->use = serial, gpu_wrote(d);
            [blit() copyFromBuffer:v->count->b sourceOffset:0 toBuffer:d->s->b destinationOffset:d->s->off + a[1] size:4];
        }
        return 1;
    }
    default: return -1;
    }
    return 1;
}

static int command_set(u32 op, const u32 *a, u32 n) {
    switch (op) {
    case SFC_SET_VB:
        if (a[0] > 32 || a[1] > 32 || n < 2 + a[1] * 3)
            return 0;
        for (u32 i = 0; i < a[1] && a[0] + i < 16; i++)
            g->vb[a[0] + i] = RES(a[2 + i * 3]), g->vbs[a[0] + i] = a[3 + i * 3], g->vbo[a[0] + i] = a[4 + i * 3];
        break;
    case SFC_SET_IB: g->ib = RES(a[0]), g->ibf = a[1], g->ibo = a[2]; return 1;
    case SFC_SET_TOPOLOGY: g->topo = a[0]; break;
    case SFC_SET_LAYOUT: g->layout = state(a[0], SFC_LAYOUT); break;
    case SFC_SET_SHADER: {
        Shader *s = typed(a[1], [Shader class]);
        if (a[0] > 5 || (s && s->stage != a[0])) return 0;
        g->sh[a[0]] = s;
        break;
    }
    case SFC_SET_CB: if (a[0] > 5) return 0; for (u32 i = 0; i < n - 2 && a[1] + i < 14; i++) g->cb[a[0]][a[1] + i] = RES(a[2 + i]), g->cbo[a[0]][a[1] + i] = 0, g->cbn[a[0]][a[1] + i] = ~0u; break;
    case SFC_SET_CB_AT: if (a[0] > 5) return 0; for (u32 k = (n - 2) / 3, i = 0; i < k && a[1] + i < 14; i++) g->cb[a[0]][a[1] + i] = RES(a[2 + i]), g->cbo[a[0]][a[1] + i] = MIN(a[2 + k + i], 1u << 27) * 16, g->cbn[a[0]][a[1] + i] = MIN(a[2 + 2 * k + i], 4096u) * 16; break;
    case SFC_SET_SRV: if (a[0] > 5) return 0; for (u32 i = 0; i < n - 2 && a[1] + i < 128; i++) g->srv[a[0]][a[1] + i] = VIEW(a[2 + i]); break;
    case SFC_SET_SAMPLER: if (a[0] > 5) return 0; for (u32 i = 0; i < n - 2 && a[1] + i < 16; i++) g->samp[a[0]][a[1] + i] = state(a[2 + i], SFC_SAMPLER); break;
    case SFC_SET_UAV: if (a[0] > 5) return 0; for (u32 i = 0; i < (n - 2) / 2 && a[1] + i < 8; i++) {
        RView *v = g->uav[a[0]][a[1] + i] = VIEW(a[2 + i]);
        u32 c = a[2 + (n - 2) / 2 + i];
        if (v && v->r->d.dim == 1 && c != ~0u) // a new counter, as the old one may be in use
            v->count = store(16, 1), *(u32 *)bytes(v->count) = c;
    }
    break;
    case SFC_SET_TARGETS: {
        if (a[1] > 8 || n < 2 + a[1])
            return 0;
        RView *z = VIEW(a[0]);
        int same = z == g->dsv && a[1] == g->nrt;
        for (u32 i = 0; i < 8; i++) {
            RView *v = i < a[1] ? VIEW(a[2 + i]) : nil;
            same &= v == g->rtv[i];
            g->rtv[i] = v;
        }
        g->dsv = z, g->nrt = a[1];
        if (scanning) return 1;
        if (re && !same)
            end_enc();
        for (u32 i = 0; i < a[1]; i++)
            if (g->rtv[i])
                shown(g->rtv[i]->r);
        return 1;
    }
    case SFC_SET_BLEND: g->blend = state(a[0], SFC_BLEND), memcpy(g->bf, a + 1, 16), g->smask = a[5]; break;
    case SFC_SET_DEPTH: g->depth = state(a[0], SFC_DEPTH), g->stref = a[1]; break;
    case SFC_SET_RASTER: g->raster = state(a[0], SFC_RASTER); break;
    case SFC_SET_VIEWPORT:
        if (a[0] > 16 || n < 1 + a[0] * 6)
            return 0;
        for (u32 i = 0; i < a[0]; i++) {
            const u32 *v = a + 1 + i * 6;
            for (int j = 0; j < 6; j++)
                if (!isfinite(flt(v[j])) || fabsf(flt(v[j])) > 65536) return 0;
            if (flt(v[2]) < 0 || flt(v[3]) < 0 || flt(v[2]) > 32768 || flt(v[3]) > 32768) return 0;
        }
        g->nvp = a[0];
        for (u32 i = 0; i < a[0]; i++)
            g->vp[i] = (MTLViewport){flt(a[1 + i * 6]), flt(a[2 + i * 6]), flt(a[3 + i * 6]), flt(a[4 + i * 6]), flt(a[5 + i * 6]), flt(a[6 + i * 6])};
        break;
    case SFC_SET_SCISSOR:
        if (a[0] > 16 || n < 1 + a[0] * 4)
            return 0;
        g->nsc = a[0];
        for (u32 i = 0; i < a[0]; i++) {
            int r[4];
            memcpy(r, a + 1 + i * 4, 16);
            r[0] = MAX(r[0], 0), r[1] = MAX(r[1], 0), r[2] = MAX(r[2], r[0]), r[3] = MAX(r[3], r[1]);
            g->sc[i] = (MTLScissorRect){r[0], r[1], r[2] - r[0], r[3] - r[1]};
        }
        break;
    case SFC_RESET: reset_state(); end_enc(); break;
    default: return -1;
    }
    return 2;
}

static int command_draw(u32 op, const u32 *a, const SfRef *ref, u32 nref) {
    switch (op) {
    case SFC_DRAW_AUTO: {
        Res *r = g->vb[0];
        if (!r || !r->cursor) return 1;
        if (!g->nine && expanded()) {
            if (r->s && r->s->use > done) wait_for(r->s->use);
            return expand_draw((u32[]){*(u32 *)r->cursor.contents,1,0,0},0);
        }
        if (ready(nil,0))
            [re drawPrimitives:prim() indirectBuffer:r->cursor indirectBufferOffset:0], st.draws++;
        return 1;
    }
    case SFC_DRAW:
        if (!g->nine && expanded()) return expand_draw(a, 0);
        if (a[0] && a[1] && ready(nil, 0))
            [re drawPrimitives:prim() vertexStart:a[2] vertexCount:a[0] instanceCount:a[1] baseInstance:a[3]], st.draws++;
        return 1;
    case SFC_DRAW_INDEXED: {
        if (!g->nine && expanded()) return expand_draw(a, 1);
        // Draw setup leaves the context index binding intact.
        Res *__unsafe_unretained i = g->ib;
        u32 k = g->ibf == 57 ? 2 : 4;
        if (!i || !a[0] || !a[1] || g->ibo % k || (u64)g->ibo + ((u64)a[2] + a[0]) * k > i->size || !ready(nil, 0) || !i->s)
            return 1;
        use_store(i);
        [re drawIndexedPrimitives:prim() indexCount:a[0] indexType:k == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32 indexBuffer:i->s->b indexBufferOffset:i->s->off + g->ibo + (u64)a[2] * k instanceCount:a[1] baseVertex:(int)a[3] baseInstance:a[4]];
        st.draws++;
        return 1;
    }
    case SFC_DRAW_INDIRECT: {
        Res *r = RES(a[1]), *i = g->ib;
        if (!r || !r->s || a[2] & 3 || a[2] + 20ull > r->size + (a[0] ? 0 : 4) || (a[0] && (!i || !i->s || g->ibo >= i->size || g->ibo % (g->ibf == 57 ? 2 : 4))))
            return 1;
        if (!g->nine && expanded()) {
            pull(r);
            if (!r->s) return 1;
            if (r->gpu && r->s->use > done) wait_for(r->s->use);
            u32 draw[5] = {0};
            memcpy(draw, bytes(r->s) + a[2], a[0] ? 20 : 16);
            return expand_draw(draw, !!a[0]);
        }
        if (!ready(nil, 0)) return 1;
        use_store(r);
        if (a[0]) {
            use_store(i);
            [re drawIndexedPrimitives:prim() indexType:g->ibf == 57 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32 indexBuffer:i->s->b indexBufferOffset:i->s->off + g->ibo indirectBuffer:r->s->b indirectBufferOffset:r->s->off + a[2]];
        } else
            [re drawPrimitives:prim() indirectBuffer:r->s->b indirectBufferOffset:r->s->off + a[2]];
        st.draws++;
        return 1;
    }
    case SFC_DISPATCH: case SFC_DISPATCH_INDIRECT: {
        MTLSize s;
        Res *r = op == SFC_DISPATCH ? nil : RES(a[0]);
        if (op == SFC_DISPATCH_INDIRECT ? !r || !r->s || a[1] + 12ull > r->size || a[1] & 3 : !a[0] || !a[1] || !a[2])
            return 1;
        if (!ready_compute(&s))
            return 1;
        if (r)
            use_store(r), [ce dispatchThreadgroupsWithIndirectBuffer:r->s->b indirectBufferOffset:r->s->off + a[1] threadsPerThreadgroup:s];
        else
            [ce dispatchThreadgroups:MTLSizeMake(a[0], a[1], a[2]) threadsPerThreadgroup:s];
        return 1;
    }
    case SFC_BEGIN: {
        RState *q = state(a[0], SFC_QUERY);
        if (q && stats_kind(q->w[0])) {
            if (!g->statistics) g->statistics = [NSMutableArray array];
            [q->parts removeAllObjects];
            if (![g->statistics containsObject:q]) [g->statistics addObject:q];
        }
        if (q && (q->w[0] == 1 || q->w[0] == 5)) {
            [q->parts removeAllObjects];
            if (![g->queries containsObject:q]) [g->queries addObject:q];
            if (re)
                end_enc();
        }
        return 1;
    }
    case SFC_END: {
        RState *q = state(a[0], SFC_QUERY);
        RAlloc *x = a[1] < nref ? allocs[@(ref[a[1]].id)] : nil;
        if (q)
            query_end(q, x ? alloc_res(x) : nil, a[2]);
        return 1;
    }
    default: return -1;
    }
    return 1;
}

static int command(u32 op, const u32 *a, u32 n, const SfRef *ref, u32 nref) {
    if (nreplay && op != SFC_DRAW && op != SFC_DRAW_INDEXED && op != SFC_DRAW_INDIRECT &&
        op != SFC_SET_IB && op != SFC_SET_VB && op != SFC_SET_TOPOLOGY)
        flush_geo();
    if (planned && (op == SFC_SHADER || op == SFC_SHADER9 || op == SFC_LAYOUT || op == SFC_BLEND || op == SFC_SAMPLER)) {
        id o = planned[@((uintptr_t)a)];
        if (o) {
            set_object(a[0], o == NSNull.null ? nil : o);
            if (op == SFC_SHADER || op == SFC_SHADER9) g->blob = nil;
            if (op == SFC_SHADER9) g->dirty = 1;
            return 1;
        }
    }
    int r = command_make(op, a, n, ref, nref);
    if (r >= 0)
        return r;
    r = command_copy(op, a, n);
    if (r >= 0)
        return r;
    r = command_set(op, a, n);
    if (r == 0 || r == 1)
        return r;
    if (r == 2) {
        g->dirty = 1;
        return 1;
    }
    r = command_draw(op, a, ref, nref);
    if (r >= 0)
        return r;
    switch (op) {
    case SFC_ROTATE: {
        Res *r[16];
        if (a[0] > 16 || n < 1 + a[0])
            return 0;
        for (u32 i = 0; i < a[0]; i++)
            if (!(r[i] = RES(a[1 + i])))
                return 1;
        for (u32 j = 0; j < OBJ_MAX / PAGE_SLOTS; j++) {
            HandlePage *page = g->pages[j];
            if (!page) continue;
            for (u32 w = 0; w < PAGE_SLOTS / 64; w++)
                for (u64 m = page->views[w]; m; m &= m - 1) {
                    RView *__unsafe_unretained v = page->slot[w * 64 + (u32)__builtin_ctzll(m)];
                    for (u32 i = 0; i < a[0]; i++)
                        if (v->r == r[i]) {
                            v->r = r[(i + 1) % a[0]], v->gen = 0;
                            break;
                        }
                }
        }
        for (u32 i = 0; i < a[0]; i++)
            set_object(a[1 + i], r[(i + 1) % a[0]]);
        end_enc();
        break;
    }
    case SFC_SO_DECL: {
        if (a[7] > 128 || n < 8+4*a[7] || (a[2] >= 4 && a[2] != ~0u)) return 0;
        Shader *s = a[1] ? typed(a[0], [Shader class]) : [Shader new];
        if (!s || (a[1] && (s->stage != SM_GS || !s->code || s->so))) return 0;
        SoDecl so = {.raster = a[2]};
        u32 bytes[4] = {0};
        for (u32 i = 0; i < a[7]; i++) {
            const u32 *e = a+8+i*4;
            u32 slot = e[1];
            if (slot >= 4 || e[0] >= 4 || (e[2] >= 32 && e[2] != ~0u) || !e[3] || e[3] > 15) return 0;
            if ((so.used>>slot & 1) && so.stream[slot] != e[0]) return 0;
            so.used |= 1u<<slot, so.stream[slot] = e[0];
            for (u32 c = 0; c < 4; c++)
                if (e[3]>>c & 1) {
                    if (so.n >= 128) return 0;
                    if (e[2] != ~0u) so.component[so.n++] = (bytes[slot]/4<<10) | (slot<<8) | (4*e[2]+c);
                    bytes[slot] += 4;
                }
        }
        for (int i = 0; i < 4; i++) {
            so.stride[i] = a[3+i] ?: bytes[i];
            if (so.stride[i] < bytes[i] || so.stride[i] > 2048 || so.stride[i]%4) return 0;
        }
        s->so = [NSData dataWithBytes:&so length:sizeof so];
        if (!a[1]) {
            s->stage = SM_GS, s->num = ++nums;
            set_object(a[0],s);
        }
        return 1;
    }
    case SFC_SET_SO: {
        if (a[0] > 4 || n < 1+2*a[0]) return 0;
        for (u32 i = 0; i < a[0]; i++) {
            Res *r = RES(a[1+i*2]);
            if (r && (r->d.dim != 1 || (a[2+i*2] != ~0u && a[2+i*2]%4))) return 0;
            for (u32 j = 0; j < i; j++)
                if (r && r == RES(a[1+j*2])) return 0;
        }
        for (u32 i = 0; i < 4; i++) {
            Res *r = g->so[i] = i < a[0] ? RES(a[1+i*2]) : nil;
            if (!r) continue;
            u32 pos = a[2+i*2];
            if (pos != ~0u || !r->cursor) {
                u32 init[5] = {0,1,0,0,pos == ~0u ? 0 : pos};
                r->cursor = [dev newBufferWithBytes:init length:sizeof init options:MTLResourceStorageModeShared];
            }
        }
        return 1;
    }
    default: return 0;
    }
    g->dirty = 1;
    return 1;
}

/* ---- the screen ---- */
static int show_due;
// The caller owns the resource for this immediate allocation check.
static void shown(Res *__unsafe_unretained r) { if (r->alloc && r->alloc == flip_have) show_due = 1; }
static void show(void) { // the picture shown, into the display's memory
    static id<MTLBuffer> fb;
    static u8 *at;
    pthread_mutex_lock(&mu);
    u8 *p = scr.p;
    u32 w = scr.w, h = scr.h, pitch = scr.pitch;
    pthread_mutex_unlock(&mu);
    show_due = 0;
    RAlloc *a = flip_have ? allocs[@(flip_have)] : nil;
    if (!a || !p)
        return;
    Res *r = alloc_res(a);
    if (!r)
        return;
    pull(r);
    if (!r->t)
        return;
    if (at != p) {
        fb = [dev newBufferWithBytesNoCopy:p length:SF_SHOWN_SIZE options:MTLResourceStorageModeShared deallocator:nil];
        at = p;
    }
    id<MTLTexture> t = r->t;
    if (t.pixelFormat != MTLPixelFormatBGRA8Unorm && t.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB) {
        static id<MTLTexture> tmp;
        if (!tmp || tmp.width != t.width || tmp.height != t.height) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:t.width height:t.height mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget, d.storageMode = MTLStorageModePrivate;
            tmp = [dev newTextureWithDescriptor:d];
        }
        int rc[4] = {0, 0, (int)t.width, (int)t.height};
        // Pass sRGB bytes through as they are: sampling would turn them linear
        id<MTLTexture> raw = display_view(t);
        if (!raw) return;
        quad(tmp, raw, rc, rc, 0, 0);
        t = tmp;
    }
    w = MIN(w, t.width), h = MIN(h, t.height);
    if (w && h && (u64)pitch * h <= SF_SHOWN_SIZE)
        [blit() copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:org(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:fb destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * h];
}

/* ---- the queue ---- */
// Preflight only ordinary draw batches, entirely from the immutable DMA
// copy. No object imports, kernel commands, queries or empty flip packets.
// UPDATE data is inline. ROTATE only permutes existing context resources.
static int private_draw(const SfHead *h, u32 size) {
    if (size < sizeof *h || size % 4 || h->magic != SF_MAGIC || h->bytes != size ||
        h->refs > 4096 || sizeof *h + h->refs * sizeof(SfRef) > size)
        return 0;
    Ctx *c = ctxs[@(h->context)];
    if (!c || c->cpu_visible || (flip_have && [c->imports containsIndex:flip_have]))
        return 0;
    const SfRef *ref = (const void *)(h + 1);
    for (u32 i = 0; i < h->refs; i++) {
        RAlloc *a = allocs[@(ref[i].id)];
        if (!a || a->a.kind != SFK_TEXTURE || (a->a.flags & (SFA_CPU | SFA_PRIMARY)) ||
            ref[i].id == flip_have || ref[i].address >= SF_APERTURE_BASE)
            return 0;
    }
    const u32 *p = (const void *)(ref + h->refs), *end = (const void *)((const u8 *)h + size);
    int draw = 0;
    while (p < end) {
        u32 op = *p & 255, n = *p >> 8;
        if (!n || n > (size_t)(end - p) || op >= SFC_COUNT || n - 1 < arity[op])
            return 0;
        switch (op) {
        case SFC_DRAW: case SFC_DRAW_INDEXED: draw = 1; break;
        case SFC_UPDATE: case SFC_CLEAR_RT: case SFC_CLEAR_DS: case SFC_ROTATE:
        case SFC_SET_VB: case SFC_SET_IB: case SFC_SET_TOPOLOGY: case SFC_SET_LAYOUT:
        case SFC_SET_SHADER: case SFC_SET_CB: case SFC_SET_CB_AT: case SFC_SET_SRV:
        case SFC_SET_SAMPLER: case SFC_SET_TARGETS: case SFC_SET_BLEND: case SFC_SET_DEPTH:
        case SFC_SET_RASTER: case SFC_SET_VIEWPORT: case SFC_SET_SCISSOR: break;
        default: return 0;
        }
        p += n;
    }
    return draw;
}
// GPU_STATS=1: every reason why a submission's fence waits for the GPU, not only the first one private_draw meets.
enum { LATE_CPU_CTX, LATE_FLIP, LATE_KIND, LATE_CPU_REF, LATE_PRIMARY, LATE_APERTURE, LATE_NO_DRAW, LATE_LEAD, LATE_SHOW, LATE_OP, LATE_N = LATE_OP + SFC_COUNT };
static u32 late[LATE_N], late_only[LATE_N], lead_at[8];
static void count_late(const SfHead *h, u32 size) {
    u8 why[LATE_N] = {0};
    u64 lead = serial - done;
    lead_at[MIN(lead, 7)]++;
    if (size < sizeof *h || h->magic != SF_MAGIC || h->bytes > size || h->refs > 4096 || sizeof *h + h->refs * sizeof(SfRef) > size)
        return;
    Ctx *c = ctxs[@(h->context)];
    why[LATE_CPU_CTX] = c && c->cpu_visible, why[LATE_LEAD] = lead > 3, why[LATE_SHOW] = show_due != 0;
    why[LATE_FLIP] = c && flip_have && [c->imports containsIndex:flip_have];
    const SfRef *ref = (const void *)(h + 1);
    for (u32 i = 0; i < h->refs; i++) {
        RAlloc *a = allocs[@(ref[i].id)];
        why[LATE_KIND] |= !a || a->a.kind != SFK_TEXTURE;
        why[LATE_CPU_REF] |= a && (a->a.flags & SFA_CPU);
        why[LATE_PRIMARY] |= a && (a->a.flags & SFA_PRIMARY);
        why[LATE_FLIP] |= flip_have && ref[i].id == flip_have;
        why[LATE_APERTURE] |= ref[i].address >= SF_APERTURE_BASE;
    }
    int draw = 0;
    const u32 *p = (const void *)(ref + h->refs), *end = (const void *)((const u8 *)h + h->bytes);
    for (u32 n; p < end && (n = *p >> 8) && n <= (size_t)(end - p); p += n) {
        u32 op = *p & 255;
        if (op == SFC_DRAW || op == SFC_DRAW_INDEXED)
            draw = 1;
        else if (op < SFC_COUNT && !(op == SFC_UPDATE || op == SFC_CLEAR_RT || op == SFC_CLEAR_DS || op == SFC_ROTATE || op == SFC_SET_SCISSOR || op == SFC_SET_CB_AT ||
                                     (op >= SFC_SET_VB && op <= SFC_SET_TARGETS) || (op >= SFC_SET_BLEND && op <= SFC_SET_VIEWPORT)))
            why[LATE_OP + op] = 1;
    }
    why[LATE_NO_DRAW] = !draw;
    int n = 0, last = 0;
    for (int i = 0; i < LATE_N; i++)
        if (why[i])
            late[i]++, n++, last = i;
    if (n == 1)
        late_only[last]++;
}
static void print_late(void) {
    static const char *const name[LATE_OP] = {"context saw CPU memory", "shown surface", "not a texture", "CPU memory", "primary", "aperture", "no draw", "too far ahead", "show due"};
    fprintf(stderr, "gpu: late fences, reason count(alone):");
    for (int i = 0; i < LATE_N; i++)
        if (late[i]) {
            if (i < LATE_OP) fprintf(stderr, " %s %u(%u);", name[i], late[i], late_only[i]);
            else fprintf(stderr, " command %d %u(%u);", i - LATE_OP, late[i], late_only[i]);
        }
    static u64 passes;
    fprintf(stderr, " %llu passes;", st.passes - passes);
    passes = st.passes;
    fprintf(stderr, " unfinished before it 0-7+:");
    for (int i = 0; i < 8; i++)
        fprintf(stderr, " %u", lead_at[i]);
    fprintf(stderr, "\n");
    memset(late, 0, sizeof late), memset(late_only, 0, sizeof late_only), memset(lead_at, 0, sizeof lead_at);
}
// Everything the guest's memory was read or written for is over once decode returns, except what `leaves` says.
// So the rest of a submission needs no wait, unless it names memory the processor can reach or the shown surface.
static int only_drawing(const u8 *b, u32 size) {
    if (!commands || leaves || now->after.count || show_due)
        return 0;
    for (u32 at = 0; at < size;) {
        const SfHead *h = (const void *)(b + at);
        if (size - at < sizeof *h || h->magic != SF_MAGIC || h->bytes < sizeof *h || h->bytes % 4 || h->bytes > size - at ||
            h->refs > 4096 || sizeof *h + h->refs * sizeof(SfRef) > h->bytes)
            return 0;
        Ctx *c = ctxs[@(h->context)];
        if (!c || (flip_have && [c->imports containsIndex:flip_have]))
            return 0;
        const SfRef *ref = (const void *)(h + 1);
        for (u32 i = 0; i < h->refs; i++) {
            RAlloc *a = allocs[@(ref[i].id)];
            if (a && a->a.kind == SFK_LINEAR && a->a.flags & SFA_READ && ref[i].id != flip_have)
                continue; // SFC_READ is through with it
            if (!a || a->a.kind != SFK_TEXTURE || (a->a.flags & SFA_CPU) || ref[i].id == flip_have || ref[i].address >= SF_APERTURE_BASE)
                return 0;
        }
        at += h->bytes;
    }
    return 1;
}
// Shadow only state read by pipeline(). Handles fall through to the real
// context until created, replaced or destroyed in this submission.
static Ctx *scan_context(Ctx *c) {
    Ctx *s = [Ctx new];
    if (!c) return s;
    s->base = c;
    s->layout = c->layout, s->blend = c->blend, s->topo = c->topo;
    s->nine = c->nine, s->shadow = c->shadow;
    s->nrt = c->nrt, s->dsv = c->dsv;
    for (int i = 0; i < 8; i++) s->rtv[i] = c->rtv[i];
    for (int i = 0; i < 16; i++) s->vb[i] = c->vb[i], s->vbs[i] = c->vbs[i];
    for (int i = 0; i < 6; i++) {
        s->sh[i] = c->sh[i];
        if (i != SM_PS && i != SM_VS && i != SM_DS && i != SM_CS) continue;
        for (int j = 0; j < 16; j++) s->samp[i][j] = c->samp[i][j];
        for (int j = 0; j < 32; j++) s->srv[i][j] = c->srv[i][j];
    }
    s->blob = c->blob;
    return s;
}
static void scan_draw(void) {
    Shader *vs = g->sh[SM_VS], *ps = g->sh[SM_PS];
    if (!g->nine && (!vs || vs->bad || (ps && ps->bad))) return;
    if (g->nine || !expanded()) {
        if (g->topo >= 1 && g->topo <= 5) pipeline(nil, 0);
        return;
    }
    Shader *gs = g->sh[SM_GS], *hs = g->sh[SM_HS], *ds = g->sh[SM_DS];
    if (!!hs != !!ds) return;
    int direct = hs && !gs && !tess_compute();
    for (int i = SM_VS; i <= SM_DS; i++) {
        Shader *s = g->sh[i];
        if (!s || !s->code || s->bad || (direct && i == SM_DS)) continue;
        SmLink l = {.pull = i == SM_VS};
        l.stream = raster_stream(s) & 3;
        kernel(s, &l);
    }
    if (gs && raster_stream(gs) == ~0u) return;
    if (gs && !gs->code) gs = nil;
    Shader *last = gs ?: ds ?: vs;
    u32 w = g->topo == 1 ? 1 : g->topo <= 3 ? 2 : 3;
    if (hs) w = hs->info.topology == 1 ? 1 : hs->info.domain == 1 ? 2 : 3;
    if (gs) w = (gs->info.topology + 1)/2;
    if (!last->bad && w >= 1 && w <= 3) pipeline_mode(last, w, direct);
}
static void scan_command(u32 op, const u32 *a, u32 n, const SfRef *ref, u32 nref) {
    switch (op) {
    case SFC_DRAW: case SFC_DRAW_INDEXED: case SFC_DRAW_AUTO: case SFC_DRAW_INDIRECT:
        if (g->dirty) scan_draw();
        g->dirty = 0;
        return;
    case SFC_DISPATCH: case SFC_DISPATCH_INDIRECT: {
        Shader *s = g->sh[SM_CS];
        if (s && !s->bad) {
            SmLink l = {0};
            variant(SM_CS, &s->info, &l.color, &l.border);
            kernel(s, &l);
        }
        return;
    }
    case SFC_SO_DECL: {
        if (a[7] > 128 || n < 8+4*a[7] || (a[2] >= 4 && a[2] != ~0u)) return;
        Shader *s = a[1] ? typed(a[0], Shader.class) : [Shader new];
        if (!s) return;
        if (!a[1]) {
            s->stage = SM_GS, s->num = ++nums;
            set_object(a[0], s);
        }
        if (!g->streams) g->streams = [NSMutableDictionary dictionary];
        g->streams[@(s->num)] = @(a[2]);
        break;
    }
    case SFC_RESOURCE: { // metadata only, never allocate storage or import guest memory
        Res *r = [Res new];
        if (a[1] == ~0u) memcpy(&r->d, a + 2, sizeof r->d);
        else {
            RAlloc *x = a[1] < nref ? allocs[@(ref[a[1]].id)] : nil;
            if (!x) return;
            r->d = x->a.d;
        }
        r->f = resource_format(&r->d);
        set_object(a[0], r);
        break;
    }
    case SFC_BLOB: case SFC_VIEW: case SFC_SET9:
        command_make(op, a, n, ref, nref);
        break;
    case SFC_SHADER: case SFC_SHADER9: case SFC_LAYOUT: case SFC_BLEND: case SFC_SAMPLER:
        if (command_make(op, a, n, ref, nref) && a[0] && a[0] < OBJ_MAX) {
            HandlePage *page = g->pages[a[0]/PAGE_SLOTS];
            if (page) planned[@((uintptr_t)a)] = page->slot[a[0]%PAGE_SLOTS];
        }
        break;
    case SFC_DESTROY: case SFC_RASTER: case SFC_DEPTH: case SFC_QUERY:
        set_object(a[0], nil);
        break;
    case SFC_RESET: reset_state(); break;
    case SFC_SET_VB: case SFC_SET_TOPOLOGY: case SFC_SET_LAYOUT: case SFC_SET_SHADER:
    case SFC_SET_SRV: case SFC_SET_SAMPLER: case SFC_SET_BLEND: case SFC_SET_TARGETS:
        command_set(op, a, n);
        break;
    default: return;
    }
    g->dirty = 1;
}

static void decode(const u32 *copyb, const SfEntry *e) {
    NSMutableDictionary *shadows = scanning ? [NSMutableDictionary dictionary] : nil;
    // Several buffers may follow each other.
    for (u32 at = 0; at + sizeof(SfHead) <= e->size;) {
        const SfHead *h = (const void *)((u8 *)copyb + at);
        if (h->magic != SF_MAGIC || h->bytes % 4 || h->bytes < sizeof *h || h->bytes > e->size - at || h->refs > 4096 || h->bytes < sizeof *h + h->refs * sizeof(SfRef)) {
            if (!scanning) LOG(1, "gpu: a buffer without a head at %u of %u\n", at, e->size);
            break;
        }
        const SfRef *ref = (const void *)(h + 1);
        const u32 *p = (const void *)(ref + h->refs), *end = (const void *)((u8 *)h + h->bytes);
        if (scanning) {
            NSNumber *key = @(h->context);
            g = shadows[key];
            if (!g) shadows[key] = g = scan_context(ctxs[key]);
            g->dirty = 1;
        } else {
            Ctx *c = ctxs[@(h->context)];
            if (!c) {
                end_enc();
                c = [Ctx new];
                c->num = h->context, c->queries = [NSMutableArray array];
                g = c;
                reset_state();
                ctxs[@(h->context)] = c;
            }
            if (g != c)
                end_enc();
            g = c, g->dirty = 1;
            for (u32 i = 0; i < h->refs; i++) {
                RAlloc *a = allocs[@(ref[i].id)];
                Res *r = a && a->a.kind == SFK_LINEAR ? alloc_res(a) : nil;
                if (r && ref[i].address >= SF_APERTURE_BASE)
                    r->addr = ref[i].address;
            }
            LOG(2, "gpu: context %u, %u bytes, %u allocations, fence %u\n", h->context, h->bytes, h->refs, e->fence);
        }
        while (p < end) {
            u32 op = *p & 255, n = *p >> 8;
            if (!n || n > (size_t)(end - p) || op >= SFC_COUNT || n - 1 < arity[op]) {
                if (!scanning) LOG(0, "gpu: command %u of %u words is wrong\n", op, n);
                break;
            }
            if (scanning) {
                scan_command(op, p + 1, n - 1, ref, h->refs);
                p += n;
                continue;
            }
            if (log_ >= 3) {
                fprintf(stderr, "gpu:   %u:", op);
                for (u32 i = 1; i < MIN(n, 14u); i++)
                    fprintf(stderr, " %x", p[i]);
                fprintf(stderr, "\n");
            }
            if (!command(op, p + 1, n - 1, ref, h->refs))
                LOG(0, "gpu: command %u has wrong values\n", op);
            st.commands++, commands++;
            p += n;
        }
        at += h->bytes;
    }
}
static void preflight_submission(const u32 *copyb, const SfEntry *e) {
    @autoreleasepool {
        Ctx *saved = g;
        scanning = 1;
        planned = [NSMutableDictionary dictionary];
        decode(copyb, e);
        scanning = 0;
        g = saved;
    }
}
static void submit(SfShared *ring, const SfEntry *e) {
    static u32 *copyb;
    static u32 cap;
    if (e->size > cap)
        copyb = realloc(copyb, cap = e->size);
    for (u32 at = 0; at < e->size;) { // it stays the guest's: what is checked must not change
        u32 k = MIN(4096 - (u32)((e->address + at) & 4095), e->size - at);
        u8 *p = guest(e->address + at);
        if (p)
            memcpy((u8 *)copyb + at, p, k);
        else
            memset((u8 *)copyb + at, 0, k);
        at += k;
    }
    static u64 since, submits, draws, elapsed, immediate, deferred;
    u64 start = host_ns(), before = st.draws, lib0 = lib_ns_all;
    // Only the guest fence moves forward. Store reuse, writebacks and
    // wait_for still follow real GPU completion. Limit the lead to three.
    int early = 0, kick = 0;
    if (stats)
        count_late((const void *)copyb, e->size);
    static int before_only = -1, lead = 3;
    if (before_only < 0) {
        before_only = getenv("GPU_LATE") != NULL;
        if (getenv("GPU_LEAD")) lead = MAX(atoi(getenv("GPU_LEAD")), 0);
    }
    if (!show_due && serial - done <= 3 && private_draw((const void *)copyb, e->size)) {
        pthread_mutex_lock(&mu);
        if (sh == ring && flip_want == flip_have) {
            kick = retire_draw(e->fence);
            early = 1;
        }
        pthread_mutex_unlock(&mu);
        if (kick)
            pc_kick();
    }
    st.submits++;
    static int preflight = -1;
    if (preflight < 0) preflight = !getenv("GPU_NO_PREFLIGHT");
    if (preflight && e->size) preflight_submission(copyb, e);
    leaves = commands = 0;
    decode(copyb, e);
    planned = nil;
    if (!before_only && !early && serial - done <= (u64)lead && only_drawing((const u8 *)copyb, e->size)) {
        pthread_mutex_lock(&mu);
        if (sh == ring && flip_want == flip_have) {
            kick = retire_draw(e->fence);
            early = 1;
        }
        pthread_mutex_unlock(&mu);
        if (kick)
            pc_kick();
    }
    u64 end = host_ns();
    u64 took = end - start;
    u64 waited = lib_ns_all - lib0;
    atomic_fetch_add_explicit(&sstat.fence_wait_ns, waited, memory_order_relaxed);
    stat_max(&sstat.fence_wait_max_ns, waited);
    stat_max(&sstat.fence_sub_max_ns, took);
    if (shaderstat_on()) {
        if (waited > 5000000 || took > 50000000)
            fprintf(stderr, "shaderstat: submit stall %.2f ms (fence %u, compile_wait %.2f ms, draws %llu)\n",
                    took / 1e6, e->fence, waited / 1e6, st.draws - before);
        u64 prev = atomic_load_explicit(&sstat.last_report_ns, memory_order_relaxed);
        if (!prev) {
            atomic_store_explicit(&sstat.last_report_ns, end, memory_order_relaxed);
        } else if (end - prev >= 5000000000ull &&
                   atomic_compare_exchange_strong_explicit(&sstat.last_report_ns, &prev, end, memory_order_relaxed, memory_order_relaxed)) {
            shaderstat_dump("5s");
        }
    }
    if (stats) {
        if (!since) since = start;
        elapsed += took;
        submits++;
        immediate += kick;
        deferred += early && !kick;
        draws += st.draws - before;
        if (end - since >= 1000000000) {
            fprintf(stderr, "gpu: %llu submits, %llu draws, %.1f host encode ns/draw, %llu immediate fences, %llu behind barriers, %llu waits for scratch memory (%.1f ms)\n",
                    submits, draws, draws ? (double)elapsed / draws : 0., immediate, deferred, full_waits, full_ns / 1e6);
            print_late();
            full_waits = full_ns = 0;
            since = end, submits = draws = elapsed = immediate = deferred = 0;
        }
    }
    if (took > 250000000) // Windows calls the device hung after 2 s (TdrDelay)
        LOG(0, "gpu: a submission took %llu ms on the host, %llu ms of it waiting for Metal's compiler, %llu draws\n", took / 1000000, waited / 1000000, st.draws - before);
    if (show_due)
        show();
    now->fence = e->fence, now->has = !early;
    commit();
    swap_pipelines(0);
    trim_chunks();
    trim_pipes();
    trim_fixed9();
}
static int encoding, paused;
void render_pause(int pause) {
    pthread_mutex_lock(&mu);
    while (pause && running && (encoding || bell))
        pthread_cond_wait(&donecv, &mu);
    paused = pause;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    // Includes ordered guest-memory writebacks and fence publication.
    if (pause && running)
        wait_for(serial);
}
static void *thread(void *x) {
    (void)x;
    pthread_setname_np("GPU");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;)
        @autoreleasepool {
            pthread_mutex_lock(&mu);
            while (!bell || paused) {
                busy = 0;
                pthread_cond_broadcast(&idlecv);
                pthread_cond_wait(&cv, &mu);
            }
            encoding = 1;
            bell = 0;
            busy = 1;
            SfShared *s = sh;
            pthread_mutex_unlock(&mu);
            for (;;) {
                @autoreleasepool {
                    pthread_mutex_lock(&mu);
                    u32 f = flip_want;
                    pthread_mutex_unlock(&mu);
                    if (f != flip_have || show_due) {
                        flip_have = f;
                        show();
                        now->display = 1;
                        commit();
                    }
                    if (!s || s != sh || s->tail == s->head)
                        break;
                    atomic_thread_fence(memory_order_acquire);
                    SfEntry e = s->e[s->tail % SF_RING];
                    atomic_thread_fence(memory_order_release);
                    s->tail++; // entry is local; never touch its slot after publishing a fence
                    switch (e.type) {
                    case SFE_SUBMIT:
                        if (e.size > 64 << 20)
                            e.size = 0;
                        submit(s, &e);
                        break;
                    case SFE_PREEMPT: now->has = now->preempt = 1, now->fence = e.fence; commit(); break;
                    case SFE_ALLOC: {
                        RAlloc *a = [RAlloc new];
                        a->a = e.a;
                        allocs[@(e.a.id)] = a;
                        LOG(2, "gpu: allocation %u: kind %u, flags %x, format %u, %ux%u, pitch %u, %llu bytes\n", e.a.id, e.a.kind, e.a.flags, e.a.d.format, e.a.d.width, e.a.d.height, e.a.pitch, e.a.size);
                        break;
                    }
                    case SFE_FREE:
                        [allocs removeObjectForKey:@(e.id)];
                        for (NSNumber *k in ctxs)
                            [ctxs[k]->imports removeIndex:e.id];
                        break;
                    case SFE_CONTEXT_END:
                        if (g && g->num == e.context)
                            end_enc(), g = nil;
                        [ctxs removeObjectForKey:@(e.context)];
                        break;
                    }
                }
            }
            pthread_mutex_lock(&mu);
            encoding = 0;
            pthread_cond_broadcast(&donecv);
            pthread_mutex_unlock(&mu);
        }
    return 0;
}
static void start_metal(void) {
    dev = MTLCreateSystemDefaultDevice();
    queue = [dev newCommandQueueWithMaxCommandBufferCount:256];
    init_prelude();
    chunks = [NSMutableArray array], fifo = [NSMutableArray array];
    allocs = [NSMutableDictionary dictionary], ctxs = [NSMutableDictionary dictionary], pipes = [NSMutableDictionary dictionary];
    zeros = [dev newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared];
    scrap = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    now = [Sub new], now->after = [NSMutableArray array];
    running = 1;
    pthread_t t;
    pthread_create(&t, 0, thread, 0);
}
void render_init(CPU *c) {
    cpu = c;
    stats = getenv("GPU_STATS") && !strcmp(getenv("GPU_STATS"), "1");
    (void)shaderstat_on();
    (void)no_dynlib_on();
    log_ = getenv("GPU_LOG") ? atoi(getenv("GPU_LOG")) : 0;
}
void render_reg(u32 off, u32 v) {
    switch (off) {
    case SFR_RING_LO: ring_lo = v; break;
    case SFR_RING_HI: {
        u64 pa = ring_lo | (u64)v << 32;
        int ok = pa && !(pa & 4095);
        for (u64 k = 0; ok && k < sizeof(SfShared); k += 4096)
            ok = guest(pa + k) != 0;
        if (ok && !running)
            start_metal();
        ring_pa = ok ? pa : 0;
        pthread_mutex_lock(&mu);
        sh = ok ? (SfShared *)guest(pa) : 0;
        if (!ok)
            flip_want = 0;
        pthread_mutex_unlock(&mu);
        LOG(1, "gpu: commands at %llx\n", ok ? pa : 0);
        break;
    }
    case SFR_FLIP: case SFR_DOORBELL:
        pthread_mutex_lock(&mu);
        if (off == SFR_FLIP)
            flip_want = v;
        bell = 1;
        pthread_cond_signal(&cv);
        pthread_mutex_unlock(&mu);
        break;
    }
}
void render_screen(u8 *p, u32 w, u32 h, u32 pitch) {
    pthread_mutex_lock(&mu);
    scr.p = p, scr.w = w, scr.h = h, scr.pitch = pitch;
    pthread_mutex_unlock(&mu);
}
void render_vsync(void) {
    pthread_mutex_lock(&mu);
    if (sh)
        sh->vsync++;
    pthread_mutex_unlock(&mu);
}
int render_irq(void) { return atomic_exchange(&irq, 0); }
void render_stats(void) {
    if (st.submits)
        fprintf(stderr, "gpu: %llu submissions, %llu commands, %llu draws, %llu passes, %llu uploads, %llu pipelines, %lu objects waiting\n", st.submits, st.commands, st.draws, st.passes, st.uploads, st.pipes, fifo.count);
    if (shaderstat_on() && (st.submits || atomic_load_explicit(&sstat.lib_count, memory_order_relaxed) || atomic_load_explicit(&sstat.dynlib_mode, memory_order_relaxed)))
        shaderstat_dump("exit");
}

/* ---- suspend: device state, contexts, handles and resources ---- */
enum { SOT_RES = 1, SOT_VIEW, SOT_STATE, SOT_SHADER, SOT_SHADER9 };
enum { SCF_IMPORTS = 1, SCF_QUERIES = 2, SCF_STATS = 4 };
typedef struct {
    u32 type, id, alloc, lin, own, has_cursor, has_tex, has_store;
    u64 data_len, addr, size, gen, gpu;
    SfDesc d;
    u32 cursor[5];
} SRes;
typedef struct {
    u32 type, id, r, kind, format, dim, mip, mips, layer, layers, flags, has_count;
    u32 count[4];
} SView;
typedef struct {
    u32 type, id, op, num, n, has_parts, nparts;
    u32 w[96];
} SState;
typedef struct { u32 kind, idx; u8 data[32]; } SStatePart;
typedef struct {
    u32 type, id, uints, ints, stage, bad, words, nsig, num, has_so;
    SmSig sig[32];
    SmInfo info;
    SoDecl so;
} SShader;
typedef struct {
    u32 type, id, num, pad;
    u64 code_len;
    Sf9Info info;
} SShader9;
typedef struct {
    u32 magic, id, kind, flags;
    SfDesc d;
    u32 pitch;
    u64 size;
    u32 res;
} SAlloc;
typedef struct {
    u32 num, flags, cpu_visible, dirty, nine, changed9, topo, ibf, ibo, stref, smask, nrt, nvp, nsc;
    u32 vbs[16], vbo[16], vb[16], ib, so[4], layout, blend, depth, raster;
    u32 samp[6][16], sh[6], cb[6][14], cbo[6][14], cbn[6][14];
    u8 attr9[16];
    u32 srv[6][128], uav[6][8], rtv[8], dsv;
    u32 nhandles, nimports, nqueries, nstats, blob_len;
    float bf[4];
    double vp[16][6];
    u64 sc[16][4];
    Sf9Shadow shadow;
} SCtx;
typedef struct { u32 handle, obj; } SHandle;
typedef struct {
    u64 serial, done, ring_lo, ring_pa, screen_off;
    u32 flip_want, flip_have, irq, nums, vis_present, visn, nobjs;
    u32 active_ctx, has_active, screen_valid, screen_w, screen_h, screen_pitch;
} SRender;

static NSMapTable *snap_ids;
static NSMutableArray *snap_objs;
static u32 snap_id(id o) {
    if (!o)
        return 0;
    NSNumber *n = [snap_ids objectForKey:o];
    if (n)
        return n.unsignedIntValue;
    u32 k = (u32)snap_objs.count + 1;
    [snap_objs addObject:o];
    [snap_ids setObject:@(k) forKey:o];
    return k;
}
static void snap_collect(id o) {
    if (!o || [snap_ids objectForKey:o])
        return;
    snap_id(o);
    if ([o isKindOfClass:[RView class]])
        snap_collect(((RView *)o)->r);
}
static void snap_collect_ctx(Ctx *c) {
    for (int i = 0; i < 16; i++)
        snap_collect(c->vb[i]);
    for (int i = 0; i < 4; i++)
        snap_collect(c->so[i]);
    snap_collect(c->ib), snap_collect(c->layout), snap_collect(c->blend), snap_collect(c->depth), snap_collect(c->raster);
    for (int i = 0; i < 6; i++) {
        snap_collect(c->sh[i]);
        for (int j = 0; j < 14; j++)
            snap_collect(c->cb[i][j]);
        for (int j = 0; j < 16; j++)
            snap_collect(c->samp[i][j]);
        for (int j = 0; j < 128; j++)
            snap_collect(c->srv[i][j]);
        for (int j = 0; j < 8; j++)
            snap_collect(c->uav[i][j]);
    }
    for (int i = 0; i < 8; i++)
        snap_collect(c->rtv[i]);
    snap_collect(c->dsv);
    for (RState *q in c->queries)
        snap_collect(q);
    for (RState *q in c->statistics)
        snap_collect(q);
    for (int j = 0; j < OBJ_MAX / PAGE_SLOTS; j++) {
        HandlePage *p = c->pages[j];
        if (!p)
            continue;
        for (int k = 0; k < PAGE_SLOTS; k++)
            snap_collect(p->slot[k]);
    }
}
static void render_idle(void) {
    if (running) {
        pthread_mutex_lock(&mu);
        for (;;) {
            int work = (sh && sh->tail != sh->head) || flip_want != flip_have;
            if (work && !busy) {
                bell = 1;
                pthread_cond_signal(&cv);
            }
            if (!busy && !bell && !work)
                break;
            pthread_cond_wait(&idlecv, &mu);
        }
        pthread_mutex_unlock(&mu);
    }
    end_enc();
    flush_clears();
    if (cmd || split) {
        if (running && fifo)
            commit();
        else {
            cb(), send();
            [cmd waitUntilCompleted];
            cmd = nil, split = 0;
        }
    }
    scratch_idle();
    if (running && fifo) {
        pthread_mutex_lock(&mu);
        while (done + 1 < serial || fifo.count)
            pthread_cond_wait(&donecv, &mu);
        pthread_mutex_unlock(&mu);
    } else if (now && now->after.count) {
        for (void (^f)(void) in now->after)
            f();
        [now->after removeAllObjects];
    }
}
static id render_msaa_pipe(MTLPixelFormat pf, NSUInteger samples, int type) {
    static NSMutableDictionary *cache;
    static id<MTLLibrary> lib[3];
    int ti = type == 4 ? 0 : type == 3 ? 1 : 2;
    if (!cache)
        cache = [NSMutableDictionary dictionary];
    NSNumber *key = @((NSUInteger)pf * 32 + samples);
    id p = cache[key];
    if (p)
        return p == NSNull.null ? nil : p;
    NSError *e = nil;
    if (!lib[ti]) {
        const char *tn = ti == 0 ? "uint" : ti == 1 ? "int" : "float";
        NSString *src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 v(uint i[[vertex_id]]){float2 p=float2(i&1,i>>1);return float4(p*2.0-1.0,0,1);}\n"
            "fragment %s4 f(float4 p[[position]],texture2d<%s,access::read> t[[texture(0)]]){return t.read(uint2(p.xy));}\n", tn, tn];
        lib[ti] = [dev newLibraryWithSource:src options:own_options() error:&e];
    }
    if (lib[ti]) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib[ti] newFunctionWithName:@"v"];
        d.fragmentFunction = [lib[ti] newFunctionWithName:@"f"];
        d.rasterSampleCount = samples;
        d.colorAttachments[0].pixelFormat = pf;
        p = build_pipeline(dev, d, &e);
    }
    cache[key] = p ?: NSNull.null;
    return p;
}
// MSAA depth and MSAA array textures are not saved: they come back cleared.
static int render_msaa_read(Res *r, u8 *dst, u64 total) {
    if (!dev || !queue || !r->t || r->t.sampleCount < 2 || is_depth(r->t.pixelFormat) ||
        r->t.textureType != MTLTextureType2DMultisample || r->d.dim == 4 || r->d.mips > 1 || MAX(r->d.array, 1u) > 1)
        return 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:r->t.pixelFormat width:r->t.width height:r->t.height mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tmp = [dev newTextureWithDescriptor:td];
    if (!tmp)
        return 0;
    id<MTLCommandBuffer> c = [queue commandBuffer];
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = r->t;
    p.colorAttachments[0].resolveTexture = tmp;
    p.colorAttachments[0].loadAction = MTLLoadActionLoad;
    p.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
    [[c renderCommandEncoderWithDescriptor:p] endEncoding];
    [c commit];
    [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted)
        return 0;
    unsigned pch, sl;
    (void)sf_layout(&r->d, 0, &pch, &sl);
    id<MTLBuffer> b = [dev newBufferWithLength:(NSUInteger)total options:MTLResourceStorageModeShared];
    if (!b)
        return 0;
    c = [queue commandBuffer];
    id<MTLBlitCommandEncoder> be = [c blitCommandEncoder];
    [be copyFromTexture:tmp sourceSlice:0 sourceLevel:0 sourceOrigin:org(0, 0, 0) sourceSize:MTLSizeMake(r->d.width, r->d.height, 1)
               toBuffer:b destinationOffset:0 destinationBytesPerRow:pch destinationBytesPerImage:sl];
    [be endEncoding];
    [c commit];
    [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted)
        return 0;
    memcpy(dst, b.contents, (size_t)total);
    return 1;
}
static int render_msaa_write(Res *r, const void *src, u64 total) {
    if (!dev || !queue || !r->t || r->t.sampleCount < 2 || is_depth(r->t.pixelFormat) ||
        r->t.textureType != MTLTextureType2DMultisample || r->d.dim == 4 || r->d.mips > 1 || MAX(r->d.array, 1u) > 1)
        return 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:r->t.pixelFormat width:r->t.width height:r->t.height mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tmp = [dev newTextureWithDescriptor:td];
    if (!tmp)
        return 0;
    unsigned pch, sl;
    (void)sf_layout(&r->d, 0, &pch, &sl);
    id<MTLBuffer> b = [dev newBufferWithLength:(NSUInteger)total options:MTLResourceStorageModeShared];
    if (!b)
        return 0;
    memcpy(b.contents, src, (size_t)total);
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLBlitCommandEncoder> be = [c blitCommandEncoder];
    [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:pch sourceBytesPerImage:sl sourceSize:MTLSizeMake(r->d.width, r->d.height, 1)
             toTexture:tmp destinationSlice:0 destinationLevel:0 destinationOrigin:org(0, 0, 0)];
    [be endEncoding];
    [c commit];
    [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted)
        return 0;
    id p = render_msaa_pipe(r->t.pixelFormat, r->t.sampleCount, format(r->d.format).type);
    if (!p)
        return 0;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = r->t;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    c = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [c renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:p];
    [e setFragmentTexture:tmp atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    [c commit];
    [c waitUntilCompleted];
    return c.status == MTLCommandBufferStatusCompleted;
}
static u64 render_tex_size(Res *r) {
    if (!r || !r->t || r->d.dim == 1)
        return 0;
    u32 mips = MAX(r->d.mips, 1u), arr = MAX(r->d.array, 1u), count = r->d.dim == 4 ? mips : mips * arr;
    if (!is_depth(r->t.pixelFormat) || !has_stencil(r->t.pixelFormat)) {
        unsigned p, q;
        return (u64)sf_layout(&r->d, count, &p, &q);
    }
    u64 total = 0;
    for (int plane = 0; plane < 2; plane++)
        for (u32 sub = 0; sub < count; sub++) {
            u32 m = sub % mips, w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
            total += (u64)(plane == 0 ? SF_ALIGN_PITCH(4 * w) : SF_ALIGN_PITCH(w)) * h * z;
        }
    return total;
}
static int render_tex_read(Res *r, u8 *dst, u64 total) {
    if (!dev || !queue || !r->t || !total)
        return 0;
    if (r->t.sampleCount > 1)
        return render_msaa_read(r, dst, total);
    u64 need = render_tex_size(r);
    if (!need || total < need)
        return 0;
    id<MTLBuffer> b = [dev newBufferWithLength:(NSUInteger)need options:MTLResourceStorageModeShared];
    if (!b)
        return 0;
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    u32 mips = MAX(r->d.mips, 1u), arr = MAX(r->d.array, 1u), count = r->d.dim == 4 ? mips : mips * arr;
    int ds = is_depth(r->t.pixelFormat) && has_stencil(r->t.pixelFormat);
    MTLBlitOption opt = ds ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    u64 dat = 0, sat = 0;
    if (ds)
        for (u32 sub = 0; sub < count; sub++) {
            u32 m = sub % mips, w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
            dat += (u64)SF_ALIGN_PITCH(4 * w) * h * z;
        }
    sat = dat;
    dat = 0;
    for (u32 sub = 0; sub < count; sub++) {
        unsigned p, q;
        u64 at;
        u32 m = sub % mips, l = sub / mips;
        u32 w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
        if (ds) {
            p = SF_ALIGN_PITCH(4 * w), q = p * h, at = dat;
            dat += (u64)q * z;
        } else
            at = sf_layout(&r->d, sub, &p, &q);
        if (r->d.dim == 4)
            [e copyFromTexture:r->t sourceSlice:0 sourceLevel:m sourceOrigin:org(0, 0, 0) sourceSize:MTLSizeMake(w, h, z)
                      toBuffer:b destinationOffset:(NSUInteger)at destinationBytesPerRow:p destinationBytesPerImage:q options:opt];
        else
            [e copyFromTexture:r->t sourceSlice:l sourceLevel:m sourceOrigin:org(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                      toBuffer:b destinationOffset:(NSUInteger)at destinationBytesPerRow:p destinationBytesPerImage:q options:opt];
        if (ds) {
            unsigned sp = SF_ALIGN_PITCH(w), sq = sp * h;
            for (u32 zz = 0; zz < z; zz++) {
                u64 so = sat + (u64)zz * sq;
                if (r->d.dim == 4)
                    [e copyFromTexture:r->t sourceSlice:0 sourceLevel:m sourceOrigin:org(0, 0, zz) sourceSize:MTLSizeMake(w, h, 1)
                              toBuffer:b destinationOffset:(NSUInteger)so destinationBytesPerRow:sp destinationBytesPerImage:sq options:MTLBlitOptionStencilFromDepthStencil];
                else
                    [e copyFromTexture:r->t sourceSlice:l sourceLevel:m sourceOrigin:org(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                              toBuffer:b destinationOffset:(NSUInteger)so destinationBytesPerRow:sp destinationBytesPerImage:sq options:MTLBlitOptionStencilFromDepthStencil];
            }
            sat += (u64)sq * z;
        }
    }
    [e endEncoding];
    [c commit];
    [c waitUntilCompleted];
    if (c.status != MTLCommandBufferStatusCompleted)
        return 0;
    memcpy(dst, b.contents, (size_t)need);
    return 1;
}
static int render_tex_write(Res *r, const void *src, u64 total) {
    if (!dev || !queue || !r->t || !total)
        return 0;
    if (r->t.sampleCount > 1)
        return render_msaa_write(r, src, total);
    u64 need = render_tex_size(r);
    if (!need || total < need)
        return 0;
    id<MTLBuffer> b = [dev newBufferWithLength:(NSUInteger)need options:MTLResourceStorageModeShared];
    if (!b)
        return 0;
    memcpy(b.contents, src, (size_t)need);
    id<MTLCommandBuffer> c = [queue commandBuffer];
    id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
    u32 mips = MAX(r->d.mips, 1u), arr = MAX(r->d.array, 1u), count = r->d.dim == 4 ? mips : mips * arr;
    int ds = is_depth(r->t.pixelFormat) && has_stencil(r->t.pixelFormat);
    MTLBlitOption opt = ds ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    u64 dat = 0, sat = 0;
    if (ds)
        for (u32 sub = 0; sub < count; sub++) {
            u32 m = sub % mips, w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
            dat += (u64)SF_ALIGN_PITCH(4 * w) * h * z;
        }
    sat = dat;
    dat = 0;
    for (u32 sub = 0; sub < count; sub++) {
        unsigned p, q;
        u64 at;
        u32 m = sub % mips, l = sub / mips;
        u32 w = sf_mip(r->d.width, m), h = sf_mip(r->d.height, m), z = r->d.dim == 4 ? sf_mip(r->d.depth, m) : 1;
        if (ds) {
            p = SF_ALIGN_PITCH(4 * w), q = p * h, at = dat;
            dat += (u64)q * z;
        } else
            at = sf_layout(&r->d, sub, &p, &q);
        if (r->d.dim == 4)
            [e copyFromBuffer:b sourceOffset:(NSUInteger)at sourceBytesPerRow:p sourceBytesPerImage:q sourceSize:MTLSizeMake(w, h, z)
                     toTexture:r->t destinationSlice:0 destinationLevel:m destinationOrigin:org(0, 0, 0) options:opt];
        else
            [e copyFromBuffer:b sourceOffset:(NSUInteger)at sourceBytesPerRow:p sourceBytesPerImage:q sourceSize:MTLSizeMake(w, h, 1)
                     toTexture:r->t destinationSlice:l destinationLevel:m destinationOrigin:org(0, 0, 0) options:opt];
        if (ds) {
            unsigned sp = SF_ALIGN_PITCH(w), sq = sp * h;
            for (u32 zz = 0; zz < z; zz++) {
                u64 so = sat + (u64)zz * sq;
                if (r->d.dim == 4)
                    [e copyFromBuffer:b sourceOffset:(NSUInteger)so sourceBytesPerRow:sp sourceBytesPerImage:sq sourceSize:MTLSizeMake(w, h, 1)
                             toTexture:r->t destinationSlice:0 destinationLevel:m destinationOrigin:org(0, 0, zz) options:MTLBlitOptionStencilFromDepthStencil];
                else
                    [e copyFromBuffer:b sourceOffset:(NSUInteger)so sourceBytesPerRow:sp sourceBytesPerImage:sq sourceSize:MTLSizeMake(w, h, 1)
                             toTexture:r->t destinationSlice:l destinationLevel:m destinationOrigin:org(0, 0, 0) options:MTLBlitOptionStencilFromDepthStencil];
            }
            sat += (u64)sq * z;
        }
    }
    [e endEncoding];
    [c commit];
    [c waitUntilCompleted];
    return c.status == MTLCommandBufferStatusCompleted;
}
static void snap_save_obj(Snap *s, u32 nid, id o) {
    char tag[64];
    snprintf(tag, sizeof tag, "gpu.res.%u", nid);
    if ([o isKindOfClass:[Res class]]) {
        Res *r = o;
        SRes v = {0};
        v.type = SOT_RES, v.id = nid, v.alloc = r->alloc, v.lin = r->lin, v.own = r->own;
        v.addr = r->addr, v.size = r->size, v.gen = r->gen, v.gpu = r->gpu;
        v.d = r->d;
        if (r->cursor) {
            v.has_cursor = 1;
            memcpy(v.cursor, r->cursor.contents, 20);
        }
        v.has_store = r->s != nil, v.has_tex = r->t != nil;
        u64 total = 0;
        int tex = 0;
        if (!r->lin) {
            if (r->d.dim == 1) {
                if (r->s && r->size)
                    total = r->size;
            } else if (r->t) {
                total = render_tex_size(r);
                tex = 1;
            }
        }
        if (total > SIZE_MAX - sizeof v)
            total = 0;
        u8 *rec = malloc(sizeof v + (size_t)total);
        if (!rec)
            return;
        if (tex && total) {
            if (render_tex_read(r, rec + sizeof v, total))
                v.data_len = total;
            else
                total = 0;
        } else if (total) {
            memcpy(rec + sizeof v, bytes(r->s), (size_t)total);
            v.data_len = total;
        }
        memcpy(rec, &v, sizeof v);
        snap_put(s, tag, rec, sizeof v + (size_t)total);
        free(rec);
        return;
    }
    if ([o isKindOfClass:[RView class]]) {
        RView *v = o;
        SView x = {0};
        x.type = SOT_VIEW, x.id = nid, x.r = snap_id(v->r);
        x.kind = v->kind, x.format = v->format, x.dim = v->dim, x.mip = v->mip, x.mips = v->mips;
        x.layer = v->layer, x.layers = v->layers, x.flags = v->flags;
        if (v->count) {
            x.has_count = 1;
            memcpy(x.count, bytes(v->count), 16);
        }
        SNAP_PUT(s, tag, x);
        return;
    }
    if ([o isKindOfClass:[RState class]]) {
        RState *q = o;
        SState x = {0};
        x.type = SOT_STATE, x.id = nid, x.op = q->op, x.num = q->num, x.n = q->n;
        memcpy(x.w, q->w, sizeof x.w);
        x.has_parts = q->parts != nil, x.nparts = q->parts ? (u32)q->parts.count : 0;
        u32 np = x.has_parts ? x.nparts : 0;
        size_t len = sizeof x + (size_t)np * sizeof(SStatePart);
        u8 *rec = malloc(len);
        if (!rec)
            return;
        memcpy(rec, &x, sizeof x);
        for (u32 i = 0; i < np; i++) {
            SStatePart p = {0};
            id e = q->parts[i];
            if ([e isKindOfClass:[NSArray class]]) {
                NSArray *a = e;
                p.kind = 1;
                p.idx = [a[1] unsignedIntValue];
            } else {
                Store *st = e;
                p.kind = 0;
                memcpy(p.data, bytes(st), 32);
            }
            memcpy(rec + sizeof x + i * sizeof p, &p, sizeof p);
        }
        snap_put(s, tag, rec, len);
        free(rec);
        return;
    }
    if ([o isKindOfClass:[Shader class]]) {
        Shader *sh = o;
        SShader x = {0};
        x.type = SOT_SHADER, x.id = nid, x.uints = sh->uints, x.ints = sh->ints, x.stage = (u32)sh->stage, x.bad = (u32)sh->bad;
        x.words = sh->words, x.nsig = sh->nsig, x.num = sh->num;
        memcpy(x.sig, sh->sig, sizeof x.sig);
        x.info = sh->info;
        if (sh->so && sh->so.length == sizeof x.so) {
            x.has_so = 1;
            memcpy(&x.so, sh->so.bytes, sizeof x.so);
        }
        u64 clen = sh->code && sh->words ? (u64)sh->words * 4 : 0;
        u8 *rec = malloc(sizeof x + (size_t)clen);
        if (!rec)
            return;
        memcpy(rec, &x, sizeof x);
        if (clen)
            memcpy(rec + sizeof x, sh->code, (size_t)clen);
        snap_put(s, tag, rec, sizeof x + (size_t)clen);
        free(rec);
        return;
    }
    if ([o isKindOfClass:[Shader9 class]]) {
        Shader9 *sh = o;
        SShader9 x = {0};
        x.type = SOT_SHADER9, x.id = nid, x.num = sh->num, x.info = sh->info;
        x.code_len = sh->code ? sh->code.length : 0;
        u8 *rec = malloc(sizeof x + (size_t)x.code_len);
        if (!rec)
            return;
        memcpy(rec, &x, sizeof x);
        if (x.code_len)
            memcpy(rec + sizeof x, sh->code.bytes, (size_t)x.code_len);
        snap_put(s, tag, rec, sizeof x + (size_t)x.code_len);
        free(rec);
        return;
    }
}
void render_drain(void) { render_idle(); } // suspend: finish every queued command (and its guest-memory writes) before RAM is saved
void render_save(Snap *s) {
    if (!s)
        return;
    render_idle();
    snap_ids = [NSMapTable mapTableWithKeyOptions:(NSPointerFunctionsOpaqueMemory | NSPointerFunctionsOpaquePersonality)
                                     valueOptions:NSPointerFunctionsStrongMemory];
    snap_objs = [NSMutableArray array];
    NSArray *akeys = allocs ? [[allocs allKeys] sortedArrayUsingSelector:@selector(compare:)] : @[];
    for (NSNumber *k in akeys) {
        RAlloc *a = allocs[k];
        if (a->r)
            snap_collect(a->r);
    }
    NSMutableArray<Ctx *> *cs = [NSMutableArray array];
    if (ctxs) {
        NSArray *ckeys = [[ctxs allKeys] sortedArrayUsingSelector:@selector(compare:)];
        for (NSNumber *k in ckeys) {
            Ctx *c = ctxs[k];
            if (c && ![cs containsObject:c])
                [cs addObject:c];
        }
    }
    if (g && ![cs containsObject:g])
        [cs addObject:g];
    for (Ctx *c in cs)
        snap_collect_ctx(c);
    if (cs.count) {
        u32 *nums = malloc(cs.count * 4);
        if (nums) {
            for (NSUInteger i = 0; i < cs.count; i++)
                nums[i] = cs[i]->num;
            snap_put(s, "gpu.ctx.list", nums, cs.count * 4);
            free(nums);
        }
    }
    if (akeys.count) {
        u32 *ids = malloc(akeys.count * 4);
        if (ids) {
            for (NSUInteger i = 0; i < akeys.count; i++)
                ids[i] = [akeys[i] unsignedIntValue];
            snap_put(s, "gpu.alloc.list", ids, akeys.count * 4);
            free(ids);
        }
        for (NSNumber *k in akeys) {
            RAlloc *a = allocs[k];
            SAlloc x = {0};
            x.magic = a->a.magic, x.id = a->a.id, x.kind = a->a.kind, x.flags = a->a.flags;
            x.d = a->a.d, x.pitch = a->a.pitch, x.size = a->a.size;
            x.res = a->r ? snap_id(a->r) : 0;
            char tag[64];
            snprintf(tag, sizeof tag, "gpu.alloc.%u", x.id);
            SNAP_PUT(s, tag, x);
        }
    }
    for (NSUInteger i = 0; i < cs.count; i++) {
        Ctx *c = cs[i];
        SCtx x = {0};
        x.num = c->num, x.cpu_visible = (u32)c->cpu_visible, x.dirty = c->dirty, x.nine = (u32)c->nine, x.changed9 = c->changed9;
        x.topo = c->topo, x.ibf = c->ibf, x.ibo = c->ibo, x.stref = c->stref, x.smask = c->smask;
        x.nrt = c->nrt, x.nvp = c->nvp, x.nsc = c->nsc;
        memcpy(x.vbs, c->vbs, sizeof x.vbs), memcpy(x.vbo, c->vbo, sizeof x.vbo);
        for (int k = 0; k < 16; k++)
            x.vb[k] = snap_id(c->vb[k]);
        x.ib = snap_id(c->ib);
        for (int k = 0; k < 4; k++)
            x.so[k] = snap_id(c->so[k]);
        x.layout = snap_id(c->layout), x.blend = snap_id(c->blend), x.depth = snap_id(c->depth), x.raster = snap_id(c->raster);
        for (int st = 0; st < 6; st++) {
            x.sh[st] = snap_id(c->sh[st]);
            for (int k = 0; k < 16; k++)
                x.samp[st][k] = snap_id(c->samp[st][k]);
            for (int k = 0; k < 14; k++)
                x.cb[st][k] = snap_id(c->cb[st][k]);
            memcpy(x.cbo[st], c->cbo[st], sizeof x.cbo[st]);
            memcpy(x.cbn[st], c->cbn[st], sizeof x.cbn[st]);
            for (int k = 0; k < 128; k++)
                x.srv[st][k] = snap_id(c->srv[st][k]);
            for (int k = 0; k < 8; k++)
                x.uav[st][k] = snap_id(c->uav[st][k]);
        }
        for (int k = 0; k < 8; k++)
            x.rtv[k] = snap_id(c->rtv[k]);
        x.dsv = snap_id(c->dsv);
        memcpy(x.attr9, c->attr9, sizeof x.attr9);
        memcpy(x.bf, c->bf, sizeof x.bf);
        for (int k = 0; k < 16; k++) {
            x.vp[k][0] = c->vp[k].originX, x.vp[k][1] = c->vp[k].originY, x.vp[k][2] = c->vp[k].width;
            x.vp[k][3] = c->vp[k].height, x.vp[k][4] = c->vp[k].znear, x.vp[k][5] = c->vp[k].zfar;
            x.sc[k][0] = c->sc[k].x, x.sc[k][1] = c->sc[k].y, x.sc[k][2] = c->sc[k].width, x.sc[k][3] = c->sc[k].height;
        }
        x.shadow = c->shadow;
        if (c->imports) {
            x.flags |= SCF_IMPORTS;
            x.nimports = (u32)c->imports.count;
        }
        if (c->queries) {
            x.flags |= SCF_QUERIES;
            x.nqueries = (u32)c->queries.count;
        }
        if (c->statistics) {
            x.flags |= SCF_STATS;
            x.nstats = (u32)c->statistics.count;
        }
        u32 nh = 0;
        for (int j = 0; j < OBJ_MAX / PAGE_SLOTS; j++) {
            HandlePage *p = c->pages[j];
            if (!p)
                continue;
            for (int k = 0; k < PAGE_SLOTS; k++)
                if (p->slot[k])
                    nh++;
        }
        x.nhandles = nh;
        x.blob_len = c->blob ? (u32)c->blob.length : 0;
        char tag[64];
        snprintf(tag, sizeof tag, "gpu.ctx.%u", c->num);
        SNAP_PUT(s, tag, x);
        char sub[80];
        if (x.nhandles) {
            SHandle *h = malloc((size_t)x.nhandles * sizeof *h);
            if (h) {
                u32 n = 0;
                for (int j = 0; j < OBJ_MAX / PAGE_SLOTS; j++) {
                    HandlePage *p = c->pages[j];
                    if (!p)
                        continue;
                    for (int k = 0; k < PAGE_SLOTS; k++)
                        if (p->slot[k])
                            h[n++] = (SHandle){(u32)(j * PAGE_SLOTS + k), snap_id(p->slot[k])};
                }
                snprintf(sub, sizeof sub, "gpu.ctx.%u.handles", c->num);
                snap_put(s, sub, h, (size_t)x.nhandles * sizeof *h);
                free(h);
            }
        }
        if (x.nimports) {
            u32 *a = malloc((size_t)x.nimports * 4);
            if (a) {
                u32 n = 0;
                for (NSUInteger idx = c->imports.firstIndex; idx != NSNotFound; idx = [c->imports indexGreaterThanIndex:idx])
                    a[n++] = (u32)idx;
                snprintf(sub, sizeof sub, "gpu.ctx.%u.imports", c->num);
                snap_put(s, sub, a, (size_t)n * 4);
                free(a);
            }
        }
        if (x.nqueries) {
            u32 *a = malloc((size_t)x.nqueries * 4);
            if (a) {
                u32 n = 0;
                for (RState *q in c->queries)
                    a[n++] = snap_id(q);
                snprintf(sub, sizeof sub, "gpu.ctx.%u.queries", c->num);
                snap_put(s, sub, a, (size_t)n * 4);
                free(a);
            }
        }
        if (x.nstats) {
            u32 *a = malloc((size_t)x.nstats * 4);
            if (a) {
                u32 n = 0;
                for (RState *q in c->statistics)
                    a[n++] = snap_id(q);
                snprintf(sub, sizeof sub, "gpu.ctx.%u.stats", c->num);
                snap_put(s, sub, a, (size_t)n * 4);
                free(a);
            }
        }
        if (x.blob_len) {
            snprintf(sub, sizeof sub, "gpu.ctx.%u.blob", c->num);
            snap_put(s, sub, c->blob.bytes, x.blob_len);
        }
    }
    for (NSUInteger i = 0; i < snap_objs.count; i++)
        snap_save_obj(s, (u32)i + 1, snap_objs[i]);
    if (vis)
        snap_put(s, "gpu.vis", bytes(vis), 32768);
    snap_put(s, "gpu.gart", gart, sizeof gart);
    SRender rv = {0};
    rv.serial = serial, rv.done = done, rv.ring_lo = ring_lo, rv.ring_pa = ring_pa;
    rv.flip_want = flip_want, rv.flip_have = flip_have, rv.irq = (u32)irq, rv.nums = nums;
    rv.vis_present = vis != nil, rv.visn = visn, rv.nobjs = (u32)snap_objs.count;
    if (g) {
        rv.has_active = 1, rv.active_ctx = g->num;
    }
    rv.screen_w = (u32)scr.w, rv.screen_h = (u32)scr.h, rv.screen_pitch = scr.pitch;
    if (scr.p && cpu) {
        uintptr_t base = (uintptr_t)cpu->ram, p = (uintptr_t)scr.p;
        u64 off = p >= base ? (u64)(p - base) : ~0ull;
        if (off < (1ull << 36))
            rv.screen_valid = 1, rv.screen_off = off;
    }
    SNAP_PUT(s, "gpu.render", rv);
    snap_ids = nil;
    snap_objs = nil;
}
static u32 *snap_get_u32(Snap *s, const char *tag, u32 *n) {
    *n = 0;
    size_t sz = snap_size(s, tag);
    if (!sz || sz % 4)
        return 0;
    u32 *a = malloc(sz);
    if (!a)
        return 0;
    if (!snap_read(s, tag, 0, a, sz)) {
        free(a);
        return 0;
    }
    *n = (u32)(sz / 4);
    return a;
}
static void render_clear(void) {
    end_enc();
    flush_clears();
    g = nil;
    allocs = [NSMutableDictionary dictionary];
    ctxs = [NSMutableDictionary dictionary];
    pipes = [NSMutableDictionary dictionary], pipes_old = nil, pipes_cool = 0, swaps = nil;
    fixed9[0] = fixed9[1] = nil;
    chunks = [NSMutableArray array];
    chunk_now = nil;
    now = [Sub new];
    now->after = [NSMutableArray array];
    fifo = [NSMutableArray array];
    forget_commands();
    barrier = nil;
    vis = nil, visn = 0;
    nreplay = 0, replay_bytes = 0;
    scratch_clear();
    bound = (struct RenderBindings){0};
    memset(size_cache, 0, sizeof size_cache);
    memset(gart, 0, sizeof gart);
    ring_pa = 0, ring_lo = 0;
    pthread_mutex_lock(&mu);
    sh = 0, bell = 0;
    scr.p = 0, scr.w = scr.h = scr.pitch = 0;
    pthread_mutex_unlock(&mu);
    flip_want = flip_have = 0;
    irq = 0, serial = 1, done = 0, nums = 0;
    binding_gen = 0, vertex_slots = 0, show_due = 0;
}
static void render_load_setup(void) {
    if (!running) {
        if (!dev)
            start_metal();
        else {
            if (!queue)
                queue = [dev newCommandQueue];
            if (!zeros)
                zeros = [dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
            if (!scrap)
                scrap = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            if (!pipes)
                pipes = [NSMutableDictionary dictionary];
        }
    }
    int was_running = running;
    if (was_running)
        render_clear();
    else {
        if (!allocs)
            allocs = [NSMutableDictionary dictionary];
        if (!ctxs)
            ctxs = [NSMutableDictionary dictionary];
        if (!chunks)
            chunks = [NSMutableArray array];
        if (!pipes)
            pipes = [NSMutableDictionary dictionary];
        now = [Sub new];
        now->after = [NSMutableArray array];
        g = nil;
        [allocs removeAllObjects];
        [ctxs removeAllObjects];
        [chunks removeAllObjects];
        [pipes removeAllObjects], pipes_old = nil, pipes_cool = 0, swaps = nil;
        fixed9[0] = fixed9[1] = nil;
        chunk_now = nil;
        forget_commands();
        vis = nil, visn = 0;
        nreplay = 0, replay_bytes = 0;
        scratch_clear();
        bound = (struct RenderBindings){0};
        memset(size_cache, 0, sizeof size_cache);
        memset(gart, 0, sizeof gart);
        scr.p = 0, scr.w = scr.h = scr.pitch = 0;
        ring_pa = 0, ring_lo = 0;
        flip_want = flip_have = 0;
        irq = 0, serial = 1, done = 0, nums = 0;
        binding_gen = 0, vertex_slots = 0, show_due = 0;
    }
}

static void render_load_allocs(Snap *s, NSMutableDictionary<NSNumber *, NSNumber *> *alloc_res) {
    /* allocations */
    u32 na = 0;
    u32 *aids = snap_get_u32(s, "gpu.alloc.list", &na);
    if (aids) {
        for (u32 i = 0; i < na; i++) {
            char tag[64];
            snprintf(tag, sizeof tag, "gpu.alloc.%u", aids[i]);
            SAlloc x;
            if (!snap_get(s, tag, &x, sizeof x))
                continue;
            RAlloc *a = [RAlloc new];
            memset(&a->a, 0, sizeof a->a);
            a->a.magic = x.magic, a->a.id = x.id, a->a.kind = x.kind, a->a.flags = x.flags;
            a->a.d = x.d, a->a.pitch = x.pitch, a->a.size = x.size;
            allocs[@(x.id)] = a;
            if (x.res)
                alloc_res[@(x.id)] = @(x.res);
        }
        free(aids);
    }
}

static void render_load_objs(Snap *s, SRender rv, NSMutableDictionary<NSNumber *, id> *objs, NSMutableDictionary<NSNumber *, NSNumber *> *view_res, NSMutableDictionary<NSNumber *, NSNumber *> *alloc_res) {
    /* objects */
    for (u32 id = 1; id <= MIN(rv.nobjs, (u32)(OBJ_MAX * 2)); id++) {
        char tag[64];
        snprintf(tag, sizeof tag, "gpu.res.%u", id);
        u32 ty = 0;
        if (snap_size(s, tag) < 8 || !snap_read(s, tag, 0, &ty, 4))
            continue;
        if (ty == SOT_RES) {
            SRes x;
            if (!snap_read(s, tag, 0, &x, sizeof x))
                continue;
            u32 saved = x.id;
            if (x.d.dim < 1 || x.d.dim > 5)
                continue;
            Res *r = [Res new];
            r->d = x.d;
            r->alloc = x.alloc, r->lin = x.lin, r->own = x.own;
            r->addr = x.addr, r->size = x.size, r->gen = x.gen + 1;
            if (x.d.dim == 1) {
                if (!r->lin) {
                    if (!make(r))
                        continue;
                    r->own = x.own;
                    if (x.data_len == r->size && r->s && r->size)
                        snap_read(s, tag, sizeof x, bytes(r->s), (size_t)r->size);
                }
            } else {
                if (x.has_tex || !r->lin) {
                    if (!make(r))
                        continue;
                }
                if (x.data_len) {
                    u64 total = r->t ? render_tex_size(r) : 0;
                    if (total && total == x.data_len && r->t) {
                        u8 *buf = malloc((size_t)total);
                        if (buf && snap_read(s, tag, sizeof x, buf, (size_t)total))
                            render_tex_write(r, buf, total);
                        free(buf);
                    }
                }
            }
            r->lin = x.lin, r->own = x.own, r->addr = x.addr;
            if (x.lin || x.d.dim != 1)
                r->size = x.size;
            r->gpu = 0, r->wrote = 0, r->bound = 0, r->bindings = 0, r->seen = 0, r->back = 0;
            if (x.has_cursor) {
                r->cursor = [dev newBufferWithBytes:x.cursor length:20 options:MTLResourceStorageModeShared];
            }
            objs[@(saved)] = r;
        } else if (ty == SOT_VIEW) {
            SView x;
            if (!snap_read(s, tag, 0, &x, sizeof x))
                continue;
            u32 saved = x.id;
            RView *v = [RView new];
            v->kind = x.kind, v->format = x.format, v->dim = x.dim, v->mip = x.mip, v->mips = x.mips;
            v->layer = x.layer, v->layers = x.layers, v->flags = x.flags;
            if (x.has_count) {
                v->count = store(16, 1);
                if (v->count)
                    memcpy(bytes(v->count), x.count, 16);
            }
            objs[@(saved)] = v;
            if (x.r)
                view_res[@(saved)] = @(x.r);
        } else if (ty == SOT_STATE) {
            SState x;
            if (!snap_read(s, tag, 0, &x, sizeof x))
                continue;
            u32 saved = x.id;
            RState *q = [RState new];
            q->op = x.op, q->num = x.num, q->n = MIN(x.n, 96u);
            memcpy(q->w, x.w, sizeof q->w);
            if (q->op == SFC_QUERY) {
                q->parts = [NSMutableArray array];
                u32 np = x.has_parts ? x.nparts : 0;
                for (u32 i = 0; i < np; i++) {
                    SStatePart p;
                    if (!snap_read(s, tag, (size_t)sizeof x + (size_t)i * sizeof p, &p, sizeof p))
                        break;
                    if (p.kind == 1) {
                        if (vis && p.idx < 4096)
                            [q->parts addObject:@[vis, @(p.idx)]];
                    } else {
                        Store *st = store(32, 0);
                        if (st) {
                            memcpy(bytes(st), p.data, 32);
                            [q->parts addObject:st];
                        }
                    }
                }
            }
            if (q->op == SFC_DEPTH)
                make_depth(q);
            else if (q->op == SFC_SAMPLER)
                make_sampler(q);
            objs[@(saved)] = q;
        } else if (ty == SOT_SHADER) {
            SShader x;
            if (!snap_read(s, tag, 0, &x, sizeof x))
                continue;
            u32 saved = x.id;
            Shader *sh = [Shader new];
            sh->uints = x.uints, sh->ints = x.ints, sh->stage = x.stage < 6 ? (int)x.stage : 0, sh->bad = (int)x.bad;
            sh->words = 0, sh->nsig = MIN(x.nsig, 32u), sh->num = x.num;
            memcpy(sh->sig, x.sig, sizeof sh->sig);
            sh->info = x.info;
            sh->var = [NSMutableDictionary dictionary];
            if (x.has_so)
                sh->so = [NSData dataWithBytes:&x.so length:sizeof x.so];
            u64 clen = (u64)x.words * 4;
            if (x.stage < 6 && clen && clen <= (64u << 20) && snap_size(s, tag) == sizeof x + (size_t)clen) {
                sh->code = malloc((size_t)clen + 4);
                if (sh->code) {
                    if (!snap_read(s, tag, sizeof x, sh->code, (size_t)clen)) {
                        free(sh->code), sh->code = 0;
                    } else {
                        sh->code[x.words] = 0;
                        sh->words = x.words;
                        // Older suspended machines lack the sizes of the scratch records.
                        SmInfo info;
                        char err[160];
                        char *text = sm4_msl(sh->code, sh->words, sh->sig, (int)sh->nsig, 0, &info, err);
                        if (text)
                            sh->info = info;
                        free(text);
                    }
                }
            }
            objs[@(saved)] = sh;
        } else if (ty == SOT_SHADER9) {
            SShader9 x;
            if (!snap_read(s, tag, 0, &x, sizeof x))
                continue;
            u32 saved = x.id;
            Shader9 *sh = [Shader9 new];
            sh->num = x.num, sh->info = x.info;
            sh->variants = [NSMutableDictionary dictionary];
            if (x.code_len && x.code_len <= (64u << 20) && snap_size(s, tag) == sizeof x + (size_t)x.code_len) {
                u8 *buf = malloc((size_t)x.code_len);
                if (buf && snap_read(s, tag, sizeof x, buf, (size_t)x.code_len))
                    sh->code = [NSData dataWithBytes:buf length:(NSUInteger)x.code_len];
                free(buf);
            }
            objs[@(saved)] = sh;
        }
    }
    for (NSNumber *k in view_res) {
        id o = objs[view_res[k]];
        id v = objs[k];
        if (v && [v isKindOfClass:[RView class]] && [o isKindOfClass:[Res class]])
            ((RView *)v)->r = (Res *)o;
    }
    for (NSNumber *k in alloc_res) {
        id o = objs[alloc_res[k]];
        RAlloc *a = allocs[k];
        if (a && [o isKindOfClass:[Res class]])
            a->r = (Res *)o;
    }
    for (NSNumber *k in [objs allKeys]) {
        id o = objs[k];
        if ([o isKindOfClass:[RView class]] && !((RView *)o)->r)
            [objs removeObjectForKey:k];
    }
}

static void render_load_ctxs(Snap *s, NSMutableDictionary<NSNumber *, id> *objs) {
    /* contexts */
    u32 nc = 0;
    u32 *cnums = snap_get_u32(s, "gpu.ctx.list", &nc);
    if (cnums) {
        for (u32 i = 0; i < nc; i++) {
            u32 num = cnums[i];
            char tag[64];
            snprintf(tag, sizeof tag, "gpu.ctx.%u", num);
            SCtx x;
            if (!snap_get(s, tag, &x, sizeof x))
                continue;
            Ctx *c = [Ctx new];
            c->num = num, c->cpu_visible = (int)x.cpu_visible;
            c->dirty = D_FULL;
            c->nine = (int)x.nine, c->changed9 = 7;
            c->topo = x.topo, c->ibf = x.ibf, c->ibo = x.ibo, c->stref = x.stref, c->smask = x.smask;
            c->nrt = MIN(x.nrt, 8u), c->nvp = MIN(x.nvp, 16u), c->nsc = MIN(x.nsc, 16u);
            memcpy(c->vbs, x.vbs, sizeof c->vbs), memcpy(c->vbo, x.vbo, sizeof c->vbo);
            for (int k = 0; k < 16; k++) {
                id o = objs[@(x.vb[k])];
                c->vb[k] = [o isKindOfClass:[Res class]] ? (Res *)o : nil;
            }
            id o = objs[@(x.ib)];
            c->ib = [o isKindOfClass:[Res class]] ? (Res *)o : nil;
            for (int k = 0; k < 4; k++) {
                o = objs[@(x.so[k])];
                c->so[k] = [o isKindOfClass:[Res class]] ? (Res *)o : nil;
            }
            o = objs[@(x.layout)];
            c->layout = [o isKindOfClass:[RState class]] ? (RState *)o : nil;
            o = objs[@(x.blend)];
            c->blend = [o isKindOfClass:[RState class]] ? (RState *)o : nil;
            o = objs[@(x.depth)];
            c->depth = [o isKindOfClass:[RState class]] ? (RState *)o : nil;
            o = objs[@(x.raster)];
            c->raster = [o isKindOfClass:[RState class]] ? (RState *)o : nil;
            for (int st = 0; st < 6; st++) {
                o = objs[@(x.sh[st])];
                c->sh[st] = [o isKindOfClass:[Shader class]] ? (Shader *)o : nil;
                for (int k = 0; k < 16; k++) {
                    o = objs[@(x.samp[st][k])];
                    c->samp[st][k] = [o isKindOfClass:[RState class]] ? (RState *)o : nil;
                }
                for (int k = 0; k < 14; k++) {
                    o = objs[@(x.cb[st][k])];
                    c->cb[st][k] = [o isKindOfClass:[Res class]] ? (Res *)o : nil;
                }
                memcpy(c->cbo[st], x.cbo[st], sizeof c->cbo[st]);
                memcpy(c->cbn[st], x.cbn[st], sizeof c->cbn[st]);
                for (int k = 0; k < 128; k++) {
                    o = objs[@(x.srv[st][k])];
                    c->srv[st][k] = [o isKindOfClass:[RView class]] ? (RView *)o : nil;
                }
                for (int k = 0; k < 8; k++) {
                    o = objs[@(x.uav[st][k])];
                    c->uav[st][k] = [o isKindOfClass:[RView class]] ? (RView *)o : nil;
                    imported(c, o);
                }
            }
            for (int k = 0; k < 8; k++) {
                o = objs[@(x.rtv[k])];
                c->rtv[k] = [o isKindOfClass:[RView class]] ? (RView *)o : nil;
                imported(c, o);
            }
            o = objs[@(x.dsv)];
            c->dsv = [o isKindOfClass:[RView class]] ? (RView *)o : nil;
            memcpy(c->attr9, x.attr9, sizeof c->attr9);
            memcpy(c->bf, x.bf, sizeof c->bf);
            for (int k = 0; k < 16; k++) {
                c->vp[k] = (MTLViewport){x.vp[k][0], x.vp[k][1], x.vp[k][2], x.vp[k][3], x.vp[k][4], x.vp[k][5]};
                c->sc[k] = (MTLScissorRect){x.sc[k][0], x.sc[k][1], x.sc[k][2], x.sc[k][3]};
            }
            c->shadow = x.shadow;
            if (x.flags & SCF_IMPORTS) {
                if (!c->imports)
                    c->imports = [NSMutableIndexSet indexSet];
                char sub[80];
                snprintf(sub, sizeof sub, "gpu.ctx.%u.imports", num);
                u32 n = 0;
                u32 *a = snap_get_u32(s, sub, &n);
                if (a) {
                    for (u32 k = 0; k < n; k++)
                        [c->imports addIndex:a[k]];
                    free(a);
                }
            }
            c->queries = [NSMutableArray array];
            if (x.flags & SCF_QUERIES) {
                char sub[80];
                snprintf(sub, sizeof sub, "gpu.ctx.%u.queries", num);
                u32 n = 0;
                u32 *a = snap_get_u32(s, sub, &n);
                if (a) {
                    for (u32 k = 0; k < n; k++) {
                        o = objs[@(a[k])];
                        if ([o isKindOfClass:[RState class]])
                            [c->queries addObject:o];
                    }
                    free(a);
                }
            }
            if (x.flags & SCF_STATS) {
                c->statistics = [NSMutableArray array];
                char sub[80];
                snprintf(sub, sizeof sub, "gpu.ctx.%u.stats", num);
                u32 n = 0;
                u32 *a = snap_get_u32(s, sub, &n);
                if (a) {
                    for (u32 k = 0; k < n; k++) {
                        o = objs[@(a[k])];
                        if ([o isKindOfClass:[RState class]])
                            [c->statistics addObject:o];
                    }
                    free(a);
                }
            }
            if (x.nhandles) {
                char sub[80];
                snprintf(sub, sizeof sub, "gpu.ctx.%u.handles", num);
                size_t sz = snap_size(s, sub);
                if (sz && sz == (size_t)x.nhandles * sizeof(SHandle)) {
                    SHandle *h = malloc(sz);
                    if (h && snap_read(s, sub, 0, h, sz)) {
                        for (u32 k = 0; k < x.nhandles; k++) {
                            u32 handle = h[k].handle;
                            o = objs[@(h[k].obj)];
                            if (!handle || handle >= OBJ_MAX || !o)
                                continue;
                            HandlePage *page = c->pages[handle / PAGE_SLOTS];
                            if (!page)
                                c->pages[handle / PAGE_SLOTS] = page = [HandlePage new];
                            put_slot(page, handle % PAGE_SLOTS, o);
                            imported(c, o);
                        }
                    }
                    free(h);
                }
            }
            if (x.blob_len && x.blob_len <= (64u << 20)) {
                char sub[80];
                snprintf(sub, sizeof sub, "gpu.ctx.%u.blob", num);
                if (snap_size(s, sub) == x.blob_len) {
                    c->blob = [NSMutableData dataWithLength:x.blob_len];
                    if (c->blob)
                        snap_read(s, sub, 0, c->blob.mutableBytes, x.blob_len);
                }
            }
            ctxs[@(num)] = c;
        }
        free(cnums);
    }
}

static void render_load_tail(SRender rv) {
    if (rv.has_active)
        g = ctxs[@(rv.active_ctx)];
    serial = rv.serial ? rv.serial : 1, done = serial - 1, nums = rv.nums; // saved idle: a damaged pair must not make the next drain wait for ever
    irq = (int)rv.irq;
    flip_want = rv.flip_want, flip_have = rv.flip_have;
    ring_lo = (u32)rv.ring_lo;
    ring_pa = rv.ring_pa;
    if (ring_pa && cpu) {
        int ok = 1;
        for (u64 k = 0; ok && k < sizeof(SfShared); k += 4096)
            ok = guest(ring_pa + k) != 0;
        if (!ok)
            ring_pa = 0;
    } else if (!cpu)
        ring_pa = 0;
    u8 *screen_p = 0;
    if (rv.screen_valid && cpu && !(rv.screen_off & 4095)) {
        u64 off = rv.screen_off;
        if ((off < cpu->ramsize && cpu->ramsize - off >= (u64)SF_SHOWN_SIZE) ||
            (off >= (1ull << 32) && off - (1ull << 32) < cpu->hi_size && cpu->hi_size - (off - (1ull << 32)) >= (u64)SF_SHOWN_SIZE) ||
            (cpu->fb_size && off >= cpu->fb_pa && off - cpu->fb_pa < cpu->fb_size && cpu->fb_size - (off - cpu->fb_pa) >= (u64)SF_SHOWN_SIZE))
            screen_p = cpu->ram + off;
    }
    pthread_mutex_lock(&mu);
    sh = ring_pa ? (SfShared *)guest(ring_pa) : 0;
    scr.w = screen_p ? (int)rv.screen_w : 0, scr.h = screen_p ? (int)rv.screen_h : 0, scr.pitch = screen_p ? rv.screen_pitch : 0, scr.p = screen_p;
    if (flip_have)
        show_due = 1;
    if (running && (sh || flip_want != flip_have || show_due)) {
        bell = 1;
        pthread_cond_signal(&cv);
    }
    pthread_mutex_unlock(&mu);
}

void render_load(Snap *s) {
    SRender rv;
    if (!s || !SNAP_GET(s, "gpu.render", rv))
        return;
    render_idle();
    render_load_setup();
    /* the hidden counter and query stores are tied to global state */
    if (rv.vis_present && dev) {
        vis = store(32768, 1);
        if (vis && snap_size(s, "gpu.vis") == 32768)
            snap_read(s, "gpu.vis", 0, bytes(vis), 32768);
        visn = MIN(rv.visn, 4096u);
    }
    if (snap_get(s, "gpu.gart", gart, sizeof gart)) {}
    NSMutableDictionary<NSNumber *, id> *objs = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSNumber *, NSNumber *> *view_res = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSNumber *, NSNumber *> *alloc_res = [NSMutableDictionary dictionary];
    render_load_allocs(s, alloc_res);
    render_load_objs(s, rv, objs, view_res, alloc_res);
    render_load_ctxs(s, objs);
    render_load_tail(rv);
}
