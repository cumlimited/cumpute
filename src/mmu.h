// SPDX-License-Identifier: GPL-3.0-only
// x86-64 page walk and the mirror of its result in ARM stage-1 tables. Included by the host (mmu.c) and by the fault
// handler that runs inside the VM (vmfault.c); RAM(pa) and TAB(off) give each side its own pointers.
#pragma once
#include "cpu.h"
#ifndef RAM
#define RAM(pa) (c->ram + (pa))
#define TAB(off) ((u64 *)((u8 *)c + (off))) // the CPU structure lies at the start of the engine
#endif

#define EV 0x0000800000000000ull  // bit 47 set with a zero top, never canonical for x86
#define SHV (EV + (32ull << 30))  // the shared cache's VA in every core's VM: 0x0000800800000000
#define SHV_ALIAS (EV + (36ull << 30)) // EL1's writable view of the shared cache, for patching links in it
#define SH_IPA ((1ull << 39) + (1ull << 30)) // its IPA in stage 2: 0x8040000000
#define SH_SIZE 0x100000000ull    // 4 GiB per view
#define SH_GIB (SH_SIZE >> 30)
#define NAREAS 8
#define AREA_SIZE (1ull << 27)    // 128 MiB: each code area is within a B of its runtime copy
#define S_RT(k) ((u64)(k) * AREA_SIZE) // copy k of __vmrt (the vectors and vm.S)
#define S_CODE(k) (S_RT(k) + S_RT_SIZE) // translated code area k
#define S_CEND(k) (S_RT(k) + AREA_SIZE)
#define S_HASH 0x40000000ull      // link.h's tables after the code: blocks by address,
#define S_BLK 0x41000000ull       // the blocks,
#define S_LNK 0x5f000000ull       // the links,
#define S_KL 0xff000000ull        // links in use to the upper half's pages,
#define S_KL_LOCK 0xff004000ull   // one lock byte for each KLINKS bucket
#define S_VPN 0xff010000ull       // and the filter of virtual pages that blocks were made from
#define S_PA 0xff030000ull        // which physical pages blocks were made from: one bit per 4 KiB page
#define S_END 0x100000000ull
#define S_RT_SIZE 0x10000
#define PV 0x0000C00000000000ull  // guest physical memory, linear
#define RSV (EV + (1ull << 30))   // the shadow return stack, with unmapped pages around it
#define E_STACK 0x40000           // top of the fault handler's stack
#define E_TTB 0x40000             // static tables
#define E_TTB_END (E_TTB + (6 + 2 * SH_GIB) * 4096)
#define E_RS 0x50000              // shadow return stack memory (64 KiB)
#define VPN_IX(va) (((va) >> 12 ^ (va) >> 32) & 0xfffff)
#define E_JC 0x200000             // jump cache, 131072 entries of 16 bytes: its own 2 MiB, which CPL 3 code can read
#define JC_MASK 0x1ffffu
/* A tag's place in the jump cache. Functions start at multiples of 16, so the low bits need some from further up; those
 * are the same in all of a page, whose entries therefore lie in one aligned run of 4096. */
#define JC_SHIFT 17
#define JC_IX(tag) ((u32)((tag) ^ (tag) >> JC_SHIFT) & JC_MASK)
#define E_REC 0x400000            // what the mirror was made from: a Recs for each slot and one for the upper half
#define E_REG 0x700000            // the mirror's regions: a Regs for each slot and one for the upper half
#define E_POOL 0xb00000           // table pool
#define SLOTS 32
#define E_SIZE 0x4000000          // 64 MiB per core
#define RS_SIZE 0x10000
_Static_assert(!(AREA_SIZE & 0x1fffff), "each runtime must start on an L2 block");
_Static_assert(!(SH_SIZE & 0x3fffffff) && SH_SIZE <= (1ull << 32) && S_END == SH_SIZE && S_KL_LOCK + 4096 <= S_VPN && S_KL >= S_LNK, "shared cache layout");
_Static_assert(S_HASH >= S_CEND(NAREAS - 1) && S_HASH + 0x1000000 <= S_BLK && S_VPN + (1 << 17) <= S_END &&
               S_PA >= S_VPN + (1 << 17) && S_PA + (1 << 21) <= S_END, "tables after the code");
_Static_assert(S_RT_SIZE < AREA_SIZE && AREA_SIZE <= (1ull << 27), "runtime branch range");
_Static_assert(SHV >= EV + ((u64)MAXCPU << 32) && SHV_ALIAS + SH_SIZE <= EV + (1ull << 39) &&
               !((SHV | SHV_ALIAS | SH_IPA) & 0x3fffffff), "shared views fit the engine L1 table");
_Static_assert(SHV_ALIAS >= SHV + SH_SIZE || SHV >= SHV_ALIAS + SH_SIZE, "alias must not overlap the shared cache");
_Static_assert(E_SIZE <= (1ull << 30) && !(E_SIZE & 0x1fffff), "engine must fit one L2 table");
_Static_assert(E_TTB_END <= E_RS, "static tables must not overlap the shadow return stack");

// PCs here are absolute VAs. Only runtime offsets are folded.
static inline __attribute__((always_inline)) int translated_pc(u64 pc) {
    for (u64 k = 0; k < NAREAS; k++)
        if (pc - (SHV + S_CODE(k)) < S_CEND(k) - S_CODE(k))
            return 1;
    return 0;
}
static inline __attribute__((always_inline)) u64 primary_pc(u64 pc) {
    for (u64 k = 1; k < NAREAS; k++)
        if (pc - (SHV + S_RT(k)) < S_RT_SIZE)
            return pc - (S_RT(k) - S_RT(0));
    return pc;
}
static inline __attribute__((always_inline)) int runtime_pc(u64 pc) {
    return primary_pc(pc) - (SHV + S_RT(0)) < S_RT_SIZE;
}

#define PTE_P 1ull
#define PTE_W 2ull
#define PTE_U 4ull
#define PTE_A 0x20ull
#define PTE_D 0x40ull
#define PTE_PS 0x80ull
#define PTE_NX (1ull << 63)
#define PTE_PA 0x000ffffffffff000ull

typedef struct {
    u64 pa;    // of the address itself
    u32 size;  // 4096 or 2 MiB (1 GiB pages count as 2 MiB ones)
    u32 w;     // a store may go through without another fault
    u32 u, g;  // CPL 3 may use it; global
    u64 pte;   // the last entry, as it is now
    u32 perm;  // bit 0: all levels allow writes, 1: CPL 3, 2: one forbids execution; level << 3
} Walk;
/* Every page that code came from and that is not global, with the guest's entry it had: on a CR3 write the host compares
 * them with the guest's tables. Data needs no record: reg_check() compares the mirror itself. */
_Static_assert(sizeof((CPU *)0)->low0 == SLOTS, "a flag for each slot");
enum { NREC = 4096, NRECIX = 8192, REC_CODE = 1 << 5, REC_DEAD = 1 << 6,
       REC_BIG = 3 << 3 }; // part of a 2 MiB or 1 GiB page (Walk.perm)
typedef struct { u64 key, pte; } Rec; // key: the page | REC_ flags | perm
typedef struct {
    Rec r[NREC];
    u16 ix[NRECIX];
    u32 n, full;
    u32 stale; // a page with code changed: its old code may still run until the next flush
    u32 big;   // code ran from a big page, all of which one INVLPG forgets
    u8 pad[0x15000 - NREC * 16 - NRECIX * 2 - 16];
} Recs;
#define RECS(k) ((Recs *)((u8 *)c + E_REC) + (k))
_Static_assert(E_REC + (SLOTS + 1) * sizeof(Recs) <= E_REG, "the records end before the regions");
/* The 2 MiB regions in which the mirror has translations that are not global. */
enum { NREG = 4096, NLINES = 8192 }; // more groups than NLINES (256 MiB) take longer to check at a switch than to enter again
typedef struct {
    u64 lines[NREG]; // which of its 64 groups of 8 pages may hold some
    u64 hash[NREG];  // of what the guest's tables said about these groups when all of them were right; 0: not known
    u32 va[NREG];    // va >> 21, 27 bits
    u32 at[NREG];    // the engine offset of the region's level 2 entry
    u32 n, full;
    u8 pad[4096 - 8];
} Regs;
#define REGS(k) ((Regs *)((u8 *)c + E_REG) + (k))
_Static_assert(E_REG + (SLOTS + 1) * sizeof(Regs) <= E_POOL, "the regions end before the table pool");
/* A table descriptor's ignored bits hold its region's number: 11:2 and 53:52, and bit 54 says that there is one. */
#define TD_HAS (1ull << 54)
#define TD_NUM(k) (((u64)(k) & 1023) << 2 | (u64)((k) >> 10) << 52 | TD_HAS)
#define TD_BITS TD_NUM(NREG - 1)
#define TD_GET(e) ((u32)((e) >> 2 & 1023) | (u32)((e) >> 52 & 3) << 10)

static inline __attribute__((always_inline)) int canonical(u64 va) {
    return ((s64)(va << 16) >> 16) == (s64)va;
}
// 1 updated, 0 retry the walk, -1 protected guest table (exit to host).
#ifdef IN_VM
int vm_cas(u64 *p, u64 old, u64 val);
#else
static inline int vm_cas(u64 *p, u64 old, u64 val) {
    return __atomic_compare_exchange_n(p, &old, val, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
#endif
/* 0: allowed, with A and D set in the guest's tables; 0x100 | error code: #PF; 0x400: host assistance needed. */
static inline __attribute__((always_inline)) int x86_walk(CPU *c, u64 va, int wr, int user, int fetch, Walk *o) {
    if (!(c->cr0 & CR0_PG)) {
        o->pa = va & 0x7fffffffffull;
        o->size = 1 << 21;
        o->w = o->u = 1;
        o->g = 0;
        o->pte = o->perm = 0;
        return va >> 39 ? 0x100 | wr << 1 : 0;
    }
    u64 t, e, *p;
    int err = 0x100 | wr << 1 | user << 2 | (fetch && c->efer & EFER_NXE ? 16 : 0), w, u, nx, l;
again:
    t = c->cr3 & PTE_PA, w = u = 1, nx = 0;
    for (l = 3;; l--) {
        if (!is_mem(c, t))
            return 0x400;
        p = (u64 *)RAM(t) + (va >> (12 + 9 * l) & 511);
        e = *(volatile u64 *)p;
        if (!(e & PTE_P))
            return err;
        if (e & PTE_NX && !(c->efer & EFER_NXE))
            return err | 9;
        w &= e >> 1 & 1;
        u &= e >> 2 & 1;
        nx |= e >> 63;
        if (!l || (l < 3 && e & PTE_PS))
            break;
        if (!(e & PTE_A)) {
            int r = vm_cas(p, e, e | PTE_A);
            if (r < 0)
                return 0x400;
            if (!r)
                goto again; // another core changed it
        }
        t = e & PTE_PA;
    }
    if ((user && !u) || (fetch && nx) || (wr && !w && (user || c->cr0 & CR0_WP)))
        return err | 1;
    u64 need = PTE_A | (wr ? PTE_D : 0);
    if ((e & need) != need) {
        int r = vm_cas(p, e, e | need);
        if (r < 0)
            return 0x400;
        if (!r)
            goto again;
        e |= need;
    }
    u64 mask = (1ull << (12 + 9 * l)) - 1;
    o->pa = (e & PTE_PA & ~mask) | (va & mask);
    o->size = l ? 1 << 21 : 4096;
    o->u = u;
    o->pte = e, o->perm = w | u << 1 | nx << 2 | l << 3;
    o->g = e >> 8 & 1 && c->cr4 >> 7 & 1;
    o->w = w && e & PTE_D;
    if (!w && !user && !(c->cr0 & CR0_WP) && e & PTE_D) // writable for CPL 0 only: CPL 3's next access comes here again
        o->w = 1, o->u = 0;
    return 0;
}

static inline __attribute__((always_inline)) Rec *rec_find(Recs *q, u64 va, u32 *at) {
    // Spread by a multiplication: pages next to each other are most of the table, and side by side they make one long run to walk
    u32 h = (u32)(va >> 12) * 0x9E3779B1u >> 19;
    _Static_assert(NRECIX == 1 << 13, "the shift above");
    for (; q->ix[h]; h = (h + 1) & (NRECIX - 1)) {
        Rec *r = &q->r[q->ix[h] - 1];
        if (!((r->key ^ va) >> 12))
            return r;
    }
    *at = h;
    return 0;
}
static inline __attribute__((always_inline)) void rec_add(CPU *c, u64 va, const Walk *w, u32 code) {
    if (va >> 63 && w->g)
        return;
    Recs *q = RECS(va >> 63 ? SLOTS : c->slot);
    u32 at;
    if (code && w->perm & REC_BIG)
        q->big = 1;
    Rec *r = rec_find(q, va, &at);
    if (r) {
        if (!(r->key & REC_DEAD)) {
            u64 lost = r->pte & ~w->pte, got = w->pte & ~r->pte & ~(u64)(PTE_A | PTE_D);
            if (code && (lost | got || (r->key ^ w->perm) & 31)) { // a data mapping may go back to the old entry
                r->key |= REC_CODE;
                q->stale = 1;
                return;
            }
            if (r->key & REC_CODE && ((r->pte ^ w->pte) & ~(PTE_A | PTE_D) || (r->key ^ w->perm) & 31))
                q->stale = 1; // code from the old page may still run until the next flush
            code |= r->key & REC_CODE;
        } else if (!code)
            return;
    } else if (!code) {
        return;
    } else {
        if (q->n == NREC) {
            q->full = 1;
            return;
        }
        r = &q->r[q->n++];
        q->ix[at] = q->n;
    }
    r->key = (va & ~4095ull) | code | w->perm;
    r->pte = w->pte;
}

/* Table descriptors hold IPAs; the engine is contiguous, so offsets convert directly. */
static inline __attribute__((always_inline)) u64 *tab_next(CPU *c, u64 *e, int alloc) {
    if (!(*e & 1)) {
        u64 at = c->pool_free;
        if (!alloc || (!at && c->pool_next >= c->pool_end))
            return 0;
        if (at)
            c->pool_free = TAB(at)[0];
        else
            at = c->pool_next, c->pool_next += 4096;
        u64 *n = TAB(at);
        for (int i = 0; i < 512; i += 8)
            n[i] = n[i + 1] = n[i + 2] = n[i + 3] = n[i + 4] = n[i + 5] = n[i + 6] = n[i + 7] = 0;
        *(volatile u64 *)e = (c->eng_ipa + at) | 3;
    }
    return TAB((*e & PTE_PA) - c->eng_ipa);
}
#define A_LEAF (3ull << 53 | 1 << 10 | 3 << 8) // never executable, AF, inner shareable, MAIR 0
#define A_NG (1 << 11)
#define A_EL0 (1 << 6) // CPL 3 runs at EL0
#define A_RO (1 << 7)
/* Between a table and a block, or back, no TLB may still hold what was there. */
static inline __attribute__((always_inline)) void unmap_first(u64 *e) {
    *(volatile u64 *)e = 0;
#ifdef IN_VM
    __asm__ volatile("dsb nshst\n tlbi vmalle1\n dsb nsh\n isb" ::: "memory");
#endif
}
/* The region of a translation that is not global, whose level 2 entry is e; NREG: no room, the mirror starts again at the next switch. */
static inline __attribute__((always_inline)) u32 reg_of(CPU *c, u64 va, u64 *e) {
    Regs *q = REGS(va >> 63 ? SLOTS : c->slot);
    u32 v = va << 16 >> 37, k = 0;
    if (q->full)
        return NREG;
    while (k < q->n && q->va[k] != v)
        k++;
    if (k == q->n) {
        if (k == NREG) {
            q->full = 1;
            return NREG;
        }
        q->n++, q->va[k] = v, q->at[k] = (u8 *)e - (u8 *)c, q->lines[k] = 0;
    }
    q->hash[k] = 0;
    return k;
}
/* Enters a translation. 1: an older entry was replaced (the TLB may hold it), 0: none was, -1: no table left. */
static inline __attribute__((always_inline)) int mirror_map(CPU *c, u64 va, const Walk *w) {
    u64 *t = TAB(c->root[va >> 63]), *e;
    int g = w->g && va >> 63;
    u64 at = A_LEAF | (w->w ? 0 : A_RO) | (w->u ? A_EL0 : 0) | (g ? 0 : A_NG);
    rec_add(c, va, w, 0);
    if (!(t = tab_next(c, t + (va >> 39 & 511), 1)) || !(t = tab_next(c, t + (va >> 30 & 511), 1)))
        return -1;
    e = t + (va >> 21 & 511);
    if (w->size > 4096) {
        // Always one block, also where small pages were before: INVLPG of any address in it has to forget all of it.
        u64 old = *e;
        if ((old & 3) == 3) {
            u64 *s = TAB((old & PTE_PA) - c->eng_ipa);
            unmap_first(e);
            s[0] = c->pool_free, c->pool_free = (u8 *)s - (u8 *)c;
        }
        *(volatile u64 *)e = (w->pa & ~0x1fffffull) | at | 1;
        if (!g)
            reg_of(c, va, e);
        return (old & 3) == 1;
    }
    int split = (*e & 3) == 1;
    if (split) // a block where the guest now has small pages
        unmap_first(e);
    if (!(t = tab_next(c, e, 1)))
        return -1;
    if (!g) {
        if (!(*e & TD_HAS)) {
            u32 k = reg_of(c, va, e);
            if (k < NREG)
                *(volatile u64 *)e |= TD_NUM(k);
        }
        if (*e & TD_HAS) {
            Regs *q = REGS(va >> 63 ? SLOTS : c->slot);
            q->lines[TD_GET(*e)] |= 1ull << (va >> 15 & 63), q->hash[TD_GET(*e)] = 0;
        }
    }
    e = t + (va >> 12 & 511);
    u64 old = *e;
    *(volatile u64 *)e = (w->pa & ~0xfffull) | at | 3;
    return old & 1;
}
