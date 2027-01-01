// SPDX-License-Identifier: GPL-3.0-only
// What Superfast's Windows driver and the Mac say to each other. Everything is little-endian 32-bit words.
//
// The Mac keeps every texture, buffer, view, shader and state as an object of its own. The user-mode driver names them by numbers of its choice
// within its context. An allocation is what Windows itself has to know about: something shared between processes, shown on the screen, or read
// by the processor. The kernel-mode driver numbers those; commands refer to them by their place in the table at the start of a buffer.
#pragma once
typedef unsigned int sf32;
typedef unsigned long long sf64;

enum { // registers in BAR 2, after the display's (sfdisp.c)
    SFR_RING_LO = 0x640, SFR_RING_HI = 0x644,     // physical address of SfShared; writing HI starts, 0 stops
    SFR_DOORBELL = 0x648,                         // ring entries are waiting
    SFR_FLIP = 0x64c,                             // show this allocation from now on
    SFR_VERSION = 0x650,                          // read: the Mac's SF_VERSION; the driver writes 2 when it uses all of 128 MiB of screen memory
    SFR_FEATURES = 0x654,                         // read: SFX bits; 0 from a Mac app that is older than they are
};
enum { SFX_READ = 1 };                            // SFC_READ is there
enum { SF_VERSION = 1, SF_RING = 256, SF_PAGE = 4096 };
#define SF_LOCAL_BASE 0x10000000000ull            // addresses of memory that only the Mac has: they only serve to tell things apart
#define SF_LOCAL_SIZE 0x200000000ull
#define SF_SCREEN_BASE 0x18000000000ull           // for what is shown: Windows wants it in memory that the processor sees, so it lies in the last part
                                                  // of the screen memory, but its contents are the Mac's as well
// The screen memory (BAR 0): first the picture shown, which the Mac copies there; from SF_SCREEN_AT Windows' own pictures, of which it keeps
// three; the pointer at the end. 128 MiB hold a screen of 3840x2160. The Mac offers 64 MiB to a machine suspended when it was that much.
#define SF_SHOWN_SIZE 0x2000000u
#define SF_SCREEN_AT(all) ((all) >= 0x8000000u ? SF_SHOWN_SIZE : 0x1000000u)
#define SF_SCREEN_SIZE(all) ((all) >= 0x8000000u ? 0x5ff0000u : 0x2800000u)
#define SF_APERTURE_BASE 0x20000000000ull
#define SF_APERTURE_SIZE 0x80000000ull            // in pages: what SFC_MAP speaks of

enum { SFE_NONE, SFE_SUBMIT, SFE_PREEMPT, SFE_ALLOC, SFE_FREE, SFE_CONTEXT_END };
enum { SFK_TEXTURE, SFK_LINEAR };                 // LINEAR: in the guest's memory, through the aperture
enum { SFA_PRIMARY = 1, SFA_SHARED = 2, SFA_CPU = 4, SFA_STD = 8, SFA_READ = 16 }; // READ: a LINEAR one that only SFC_READ names
typedef struct {
    sf32 dim, format, width, height, depth, mips, array, samples, bind, misc, stride; // D3D11's numbers; dim: 1 buffer, 2 to 4 textures of as many dimensions less one, 5 cube
} SfDesc;
typedef struct { // an allocation's private data, which other processes that open it see too
    sf32 magic, id, kind, flags;
    SfDesc d;
    sf32 pitch;                                   // LINEAR: of the first level; the others follow in D3D11's order, each row aligned to 16
    sf64 size;
} SfAlloc;
#define SF_MAGIC 0x31464153u
typedef struct {
    sf32 type, context, fence, size;              // SUBMIT: size in bytes
    sf64 address;                                 // SUBMIT: physical
    sf32 id, pad;                                 // ALLOC, FREE
    SfAlloc a;                                    // ALLOC
    sf32 fill[6];
} SfEntry;                                        // 128 bytes
typedef struct {
    volatile sf32 head, pad0[15];                 // written by the guest: entries put in
    volatile sf32 tail, pad1[15];                 // written by the Mac: entries taken out
    volatile sf32 fence, preempt, preempt_last, vsync, pad2[12]; // written by the Mac before its interrupt
    SfEntry e[SF_RING];
} SfShared;

// A buffer: SfHead, its table, then commands. The first word of a command is its number and its length in words << 8, itself included.
typedef struct { sf32 id, write; sf64 address; } SfRef;
typedef struct { sf32 magic, context, refs, bytes; } SfHead; // bytes: in all
#define SF_OP(op, words) ((op) | (sf32)(words) << 8)
enum {
    SFC_NOP,
    /* from the kernel */
    SFC_MAP,          // first page, count, then count page frame numbers (2 words each); 0 unmaps
    SFC_BLT,          // ref of source and destination, source rect, destination rect, rotation, n, n rects of the destination
    SFC_FILL,         // ref, colour, n, n rects
    /* objects */
    SFC_RESOURCE,     // id, ref or ~0, SfDesc
    SFC_VIEW,         // id, resource, SFV, format, dimension (1 buffer, 2 1D, 3 2D, 4 3D, 5 cube), first level or element, levels or elements, first layer, layers, flags (1 raw; from bit 8, 3 bits for each of r g b a that a shader reads: 0 itself, 1 to 4 r g b a, 5 zero, 6 one)
    SFC_BLOB,         // offset, total, data: gathers what the next SHADER needs
    SFC_SHADER,       // id, stage (0 pixel, 1 vertex, 5 compute), signature entries, words of code; both from the blob; optional: masks of the vertex inputs that are unsigned and signed
    SFC_LAYOUT,       // id, n, n times: register, slot, offset, format, per instance, step rate
    SFC_BLEND,        // id, alpha to coverage, independent, 8 times: enable, src, dst, op, srca, dsta, opa, mask
    SFC_DEPTH,        // id, enable, write, func, stencil, read mask, write mask, front and back: fail, zfail, pass, func
    SFC_RASTER,       // id, fill, cull, front ccw, bias, bias clamp, slope bias, depth clip, scissor, multisample
    SFC_SAMPLER,      // id, filter, u, v, w, lod bias, anisotropy, func, border 4, min, max
    SFC_QUERY,        // id, kind (D3D11_QUERY's numbers)
    SFC_DESTROY,      // id: any of them
    /* contents */
    SFC_UPDATE,       // resource, subresource, flags, x, y, z, w, h, d (bytes in x and w for a buffer), row pitch, slice pitch, data
    SFC_COPY,         // destination, subresource, x, y, z, source, subresource, x, y, z, w, h, d; w of 0: all of the subresource
    SFC_COPY_ALL,     // destination, source
    SFC_RESOLVE,      // destination, subresource, source, subresource, format
    SFC_MIPS,         // view
    SFC_CLEAR_RT,     // view, 4 floats
    SFC_CLEAR_DS,     // view, flags (1 depth, 2 stencil), depth, stencil
    SFC_CLEAR_UAV,    // view, floating point, 4 values
    SFC_STRUCT_COUNT, // destination buffer, offset, view
    /* state */
    SFC_SET_VB,       // first, n, n times: resource, stride, offset
    SFC_SET_IB,       // resource, format, offset
    SFC_SET_TOPOLOGY, // topology
    SFC_SET_LAYOUT,   // id
    SFC_SET_SHADER,   // stage, id
    SFC_SET_CB,       // stage, first, n ids
    SFC_SET_SRV,      // stage, first, n ids
    SFC_SET_SAMPLER,  // stage, first, n ids
    SFC_SET_TARGETS,  // depth view, n, n ids
    SFC_SET_UAV,      // stage, first, n ids, n counters
    SFC_SET_BLEND,    // id, 4 floats, sample mask
    SFC_SET_DEPTH,    // id, reference
    SFC_SET_RASTER,   // id
    SFC_SET_VIEWPORT, // n, n times: x, y, w, h, min, max
    SFC_SET_SCISSOR,  // n, n rects
    /* work */
    SFC_DRAW,         // vertices, instances, first vertex, first instance
    SFC_DRAW_INDEXED, // indices, instances, first index, base vertex, first instance
    SFC_DRAW_INDIRECT,// indexed, resource, offset
    SFC_DISPATCH,     // x, y, z
    SFC_DISPATCH_INDIRECT, // resource, offset
    SFC_BEGIN,        // query
    SFC_END,          // query, ref, offset in it: 32 bytes of answer are written there
    SFC_RESET,        // all state to the beginning
    SFC_ROTATE,       // n, n resources: each gets what the next one has, the last what the first had
    SFC_SO_DECL,      // id, has GS, rasterized stream, 4 byte strides, n, n times: stream, slot, register (~0 gap), mask
    SFC_SET_SO,       // n, n times: resource, byte offset (~0 append)
    SFC_DRAW_AUTO,    // use the count saved on vertex buffer 0
    /* Direct3D 9: a context that has had a SET9 draws with these instead of the shaders above; all else is shared */
    SFC_SHADER9,      // id, pixel, words of code; from the blob
    SFC_SET9,         // first word in Sf9Shadow (sm3.h), words
    SFC_FILL9,        // view, kind (0 colour, 1 depth, 2 stencil, 3 both), 4 floats (or depth, stencil as a whole number), n, n rects
    SFC_SET_CB_AT,    // stage, first, n ids, n first constants, n counts
    SFC_BLT9,         // target view, texture view (its first level and layer), source rect, target rect (either may be reversed: mirrored), linear
    SFC_GDI,          // Windows 7's GDI drawing: refs of source, destination, alpha surface (~0: none), mode (0 rop3, 1 alpha blend, 2 colour key, 3 ClearType),
                      // rop3, colour (0xAARRGGBB), param (alpha blend: constant alpha | source has alpha << 8; ClearType: gamma; bit 16 filtered, 17 mirror x, 18 mirror y),
                      // source rect (ClearType: offset x and y from the destination to the coverage, its pitch in bytes, 0), destination rect, source pitch (0: the surface's own; else the source is a block of its own: pixel x, y at y * pitch + x * 4), n, n rects of the destination;
                      // ClearType's coverage (4 bytes a pixel) is at ((y + offset y) * pitch + (x + offset x) * 4) in the alpha surface's memory
    SFC_READ,         // buffer, ref of a LINEAR allocation, bytes, flags, offset, number: the first bytes of it are the buffer's contents now; the number is written at the offset once they are copied (0 bytes: only that)
    SFC_COUNT
};
enum { SFU_DISCARD = 1, SFU_NOOVERWRITE = 2, SFU_FRESH = 4 }; // FRESH, with DISCARD: all that the program wrote follows, the rest need not be kept
enum { SFV_SRV, SFV_RTV, SFV_DSV, SFV_UAV };
#define SF_ALIGN_PITCH(x) (((x) + 15) & ~15u)

// Bytes of a pixel, or of a block of 4 by 4 (*block is 4 then).
static unsigned sf_bytes(unsigned f, unsigned *block) {
    *block = 1;
    if ((f >= 70 && f <= 84) || (f >= 94 && f <= 99)) {
        *block = 4;
        return (f >= 70 && f <= 72) || (f >= 79 && f <= 81) ? 8 : 16;
    }
    return f >= 1 && f <= 4 ? 16 : f <= 8 ? 12 : f <= 22 ? 8 : f <= 47 ? 4 : f <= 59 ? 2 : f <= 65 ? 1 : f == 67 ? 4 : f == 85 || f == 86 || f == 115 ? 2 : f >= 87 && f <= 93 ? 4 : 4;
}
static unsigned sf_mip(unsigned x, unsigned m) { x >>= m; return x ? x : 1; }
// Where a subresource is in a LINEAR allocation or a copy laid out the same way; returns the size of all that is before it.
static sf64 sf_layout(const SfDesc *d, unsigned sub, unsigned *pitch, unsigned *slice) {
    unsigned mips = d->mips ? d->mips : 1, b, n = sf_bytes(d->format, &b), i;
    sf64 at = 0;
    for (i = 0;; i++) {
        unsigned m = i % mips, w = (sf_mip(d->width, m) + b - 1) / b, h = (sf_mip(d->height, m) + b - 1) / b;
        *pitch = SF_ALIGN_PITCH(w * n), *slice = *pitch * h;
        if (i == sub)
            return at;
        at += (sf64)*slice * (d->dim == 4 ? sf_mip(d->depth, m) : 1);
    }
}
