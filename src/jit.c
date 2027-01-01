// SPDX-License-Identifier: GPL-3.0-only
// x86-64 to ARM64, a block at a time, without an intermediate representation.
//
// ARM registers: x0-x15 and v0-v15 hold the guest's registers everywhere in translated code. NZCV holds SF ZF !CF OF at
// block boundaries; inside a block the carry's polarity is tracked at translation time. x26 and x27 hold PF and AF
// lazily: PF is the parity of x26's low byte, AF bit 4 of x26 ^ x27. x25: the context (ASID << 48), x28: the jump cache,
// x29: the shadow return stack, SP: the CPU structure. x24: user page base when relocation is enabled. x16-x23 and v16-v19 are scratch, v30 and v31 constants.
//
// A memory access that faults must find the guest's registers as they were before its instruction, and CF and the flags
// the instruction keeps as well; flags it overwrites anyway may be stale.
#include "arm.h"
#include "link.h"
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <libkern/OSCacheControl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { ADDR = 18, T0 = 19, T1, T2, T3, T4, RBASE, RCTX = 25, RPF, RAF, RJC, RRS, VT0 = 16, VT1, VT2, VT3, VK4 = 30, VKB = 31 };
#define MAXINSN 96
extern char vm_pcmpistri[], vm_x87[];
extern char vm_seg[], vm_cmps1[], vm_cmps2[], vm_cmps4[], vm_cmps8[], vm_scas1[], vm_scas2[], vm_scas4[], vm_scas8[];
extern int tf_off;
extern char vm_cr3[], vm_link[], vm_invlpg[], vm_wrmsr[], vm_rdmsr[], vm_in4[], vm_exit[], vm_jump[], vm_ret_miss[], vm_pushf[], vm_popf[], vm_popf3[], vm_sysret[], vm_iret[], vm_check[], vm_fxs[], vm_xss[], vm_movs1[], vm_movs2[], vm_movs4[], vm_movs8[], vm_stos1[], vm_stos2[], vm_stos4[], vm_stos8[];
u64 hv_rtva(const char *sym);
void hv_set_mxcsr(u32 m);
int jit_trace, jit_no32, jit_x87stat;

static _Thread_local CPU *cpu;
static _Thread_local s64 delta; // VM address - host address of the code
enum { LK_LINKED, LK_ALREADY, LK_LOCAL, LK_TOOFAR, LK_DEAD, LK_NOBLOCK, LK_FLUSH, LK_NEW, LK_COUNT };
void hv_proc_name(CPU *c, char nm[16]);
static _Atomic unsigned long long lk_st[LK_COUNT];
static u32 *area_end[NAREAS], *alloc_p, *alloc_end, *area_p[NAREAS];
static int alloc_area;
static _Thread_local u32 *code_end;
static _Thread_local u32 *jc;
static Block *blocks;
static Link *links;
static Map *maps;
static u32 nblocks, *hash, *pages, *pub; // nblocks: published blocks; pages[]: first block of each guest page
enum { CHUNK_WORDS = 1 << 16, MIN_CHUNK = MAXINSN * 96, BLK_BATCH = 256, LNK_BATCH = 1024, MAP_BATCH = 4096,
       LNK_MARGIN = 3 * MAXINSN, MAP_MARGIN = 8 * MAXINSN };
typedef struct {
    u32 *lo, *hi; // code range
    u32 *blk;     // its published blocks, in address order
    u32 nblk, cap;
} Chunk;
static Chunk *chunks;
// Fixed slices keep embedded link IDs and surviving fault maps stable across wraparound.
enum { AREA_BLOCKS = MAXBLOCKS / NAREAS, AREA_LINKS = MAXLINKS / NAREAS, AREA_MAPS = MAXMAPS / NAREAS };
static u32 cblk_used[NAREAS], published[NAREAS];
// Host-only back pointers under sh_mu. Each names the word holding idx+1,
// including a table head. Publication from private chunks can interleave areas.
// 0: none; else a table's entry or, with BACK_BLOCK, a block, + 1.
typedef struct { u32 hash, page; } Back;
#define BACK_BLOCK (1u << 31)
#define BACK_HASH(v) ((v) & BACK_BLOCK ? &blocks[((v) & ~BACK_BLOCK) - 1].hnext : &hash[(v) - 1])
#define BACK_PAGE(v) ((v) & BACK_BLOCK ? &blocks[((v) & ~BACK_BLOCK) - 1].pnext : &pages[(v) - 1])
static Back *back;
static u32 **xback;
static u32 area_links[NAREAS];
static u32 a_blk, a_lnk, a_map; // reserved in blocks[], links[], maps[] (under sh_mu)
static _Thread_local u32 t_blk, t_blk_end, t_lnk, t_lnk_end, t_map, t_map_end, t_chunk, t_res_epoch;
static u64 st_chunks;
static u32 *xhead, *xnext; // per granule, the blocks that end in it (index + 1), chained through xnext
static void record_block(u32 idx, u32 nlink) {
    u32 a = idx / AREA_BLOCKS;
    Block *b = &blocks[idx];
    area_links[a] += nlink;
    back[idx].page = (u32)(b->pa0 >> 12) + 1;
    if (b->pnext)
        back[b->pnext - 1].page = (idx + 1) | BACK_BLOCK;
    if (BPA1(b) != ~0ull) {
        xback[idx] = &xhead[BPA1(b) >> hv_gs];
        if (xnext[idx])
            xback[xnext[idx] - 1] = &xnext[idx];
    }
    pub[a * AREA_BLOCKS + published[a]++] = idx;
}
static void publish_hash(u32 idx, u32 h) {
    Block *b = &blocks[idx];
    b->hnext = __atomic_load_n(&hash[h], __ATOMIC_RELAXED);
    back[idx].hash = h + 1;
    if (b->hnext)
        back[b->hnext - 1].hash = (idx + 1) | BACK_BLOCK;
    __atomic_store_n(&hash[h], idx + 1, __ATOMIC_RELEASE);
}
// A discarded chain has no head. Keep its internal pointers consistent until
// all its nodes have retired, without ever writing a replacement table head.
static void drop_cross_chain(u64 g) {
    if (xhead[g])
        xback[xhead[g] - 1] = NULL;
    xhead[g] = 0;
}
static void prune_page(Block *b, u32 *q) { // q: what leads to b, an entry of pages[] or a block's pnext
    *q = b->pnext;
    if (*q) {
        u64 at = (u64)q - (u64)blocks;
        back[*q - 1].page = at < MAXBLOCKS * sizeof(Block) ? (u32)(at / sizeof(Block) + 1) | BACK_BLOCK : (u32)(q - pages) + 1;
    }
    back[b - blocks].page = 0;
    b->pnext = 0;
}
static u8 *gmask, *heat; // all cores': which ones have code from a granule, which is then write-protected; how often it was written
enum { HOT = 40 };
static int heat_get(u64 g) { return __atomic_load_n(&heat[g], __ATOMIC_RELAXED); }
/* A page is often written while a program puts its code there and never again, and memory is used again for something else. So a hot
 * granule cools down after a while: its blocks go, and new ones are protected instead of checking their bytes each time they run. One
 * that soon gets hot again stays so four times as long as before. All under sh_mu, but for hot_next. */
typedef struct { u32 g; u64 due; } HotG;
static struct { u32 at : 28, level : 4; } *cooled; // when a granule last cooled down, in seconds of host_ns(), and for how long it had been hot
static HotG *hots;
static u32 nhots, maxhots;
static u64 hot_next = ~0ull; // when to look at hots again
static u64 st_cooled, st_hot_again;
enum { HOT_SECONDS = 2, HOT_LEVELS = 4, HOT_AGAIN = 8 }; // writes until a granule that has cooled down is hot again
static int jit_hist, jit_no_batch, jit_no_revive;
enum { MAXBATCH = 8 };
#define klinks KLINKS
static _Thread_local u32 *wp_list, *wp_in, nwp, maxwp; // the granules this core has protected, each once (wp_in: a bit for those listed)
static _Thread_local int tcpl, high; // the block being translated: its privilege; CPL 0 in the upper half
static _Thread_local int user_base; // keep x24 live even across fixed user blocks linking to shared ones
static _Thread_local int va_dep;    // block emitted an absolute VA (not page-relative)
static _Thread_local u64 page_va;
static _Thread_local Block *blk;
#define T5 (user_base ? 16 : RBASE)
// CALLI needs its target across call_push and shadow_push (x16, x17).
#define JTARGET (user_base ? T3 : RBASE)
static _Thread_local u64 st_blocks[4], st_bytes[4];
#define vpn_code VPN_CODE
static _Thread_local u64 st_insn, st_exit[EX_COUNT], st_flush, st_smc, st_ns, st_stale, st_renum, st_lock, st_lock_ns;
static _Thread_local u64 st_all_wipes, st_pa_match_va_diff;
static _Thread_local u64 st_kg_same, st_kg_other, st_kg_empty, st_hot;

/* ---- flags ---- */
static _Thread_local int cinv, pfbool; // NZCV.C = !CF; x26 is 0 or 1
static const u8 cc_use[8] = {1, 2, 4, 6, 8, 16, 9, 13}; // by condition / 2, in FO.. bits
enum { FO = 1, FC = 2, FZ = 4, FS = 8, FP = 16, FA = 32, FALL = 63 };
/* What an instruction reads and surely overwrites. */
static int jitable(const Insn *i);
static _Thread_local int tmode = 8; // 8: 64-bit code; 4: a 32-bit program's, with flat segments. Its registers' upper halves are 0
static void fl_info(const Insn *i, int *use, int *def) {
    *use = *def = 0;
    switch (i->op) {
    case O_ALU:
        *def = FALL;
        if (i->sub == ADC || i->sub == SBB)
            *use = FC;
        return;
    case O_TEST:
    case O_NEG:
    case O_MUL:
    case O_IMUL1:
    case O_IMUL:
    case O_XADD:
    case O_CMPXCHG: *def = FALL; return;
    case O_DIV:
    case O_IDIV: *def = FALL; return;
    case O_INC:
    case O_DEC: *def = FALL & ~FC; return;
    case O_SHIFT: {
        int mask = i->osz == 8 ? 63 : 31, c = (u32)i->imm & mask;
        if (i->sub == 2 || i->sub == 3) {
            *use = FC;
            if (i->sk == K_IMM && c && c % (i->osz * 8 + 1))
                *def = FC | FO;
            return;
        }
        if (i->sk == K_IMM && c)
            *def = i->sub < 4 ? FC | FO : FALL;
        return;
    }
    case O_SHLD:
    case O_SHRD:
        if (i->sk == K_IMM && i->imm & (i->osz == 8 ? 63 : 31))
            *def = FALL;
        return;
    case O_POP: if (i->mem) *use = FALL; return; // either access may fault
    case O_LOOP: *use = i->sub < 2 ? FZ : 0; return;
    case O_LAHF: *use = FALL & ~FO; return;
    case O_SAHF: *def = FALL & ~FO; return;
    case O_JCC:
    case O_SETCC:
    case O_CMOV: *use = cc_use[i->sub >> 1]; return;
    case O_BT: *def = FC; return;
    case O_BSF:
    case O_BSR: *def = FZ; return;
    case O_CLC:
    case O_STC: *def = FC; return;
    case O_CMC: *use = FC; return;
    case O_MOV: case O_MOVZX: case O_MOVSX: case O_LEA: case O_XCHG: case O_PUSH: case O_NOT: case O_JMP: case O_CALL:
    case O_JMPI: case O_CALLI: case O_RET: case O_CBW: case O_CWD: case O_BSWAP: case O_LEAVE: case O_NOP:
    case O_CLD: case O_STD: return;
    case O_MOVS: case O_STOS: case O_LODS: return;
    case O_SYS:
        if (i->opc == 0xd7)
            return;
        break;
    case O_SSE: {
        int o = i->opc;
        if (o == 0x963 || o == 0x52 || o == 0x53 || o == 0x252 || o == 0x253)
            *use = FALL; // preserve incoming flags on a fault
        if (o == 0x2e || o == 0x2f || o == 0x12e || o == 0x12f || o == 0x517 || o == 0x963 || o == 0xcb8 ||
            o == 0xcbc || o == 0xcbd || o == 0x10f2 || o == 0x10f3 || o == 0x10f5 || o == 0x10f7)
            *def = FALL;
        return;
    }
    case O_AVX:
        *use = FALL; // it may leave for the interpreter
        if (i->opc == 0x2e || i->opc == 0x2f || i->opc == 0x12e || i->opc == 0x12f || i->opc == 0x517 || i->opc == 0x50e || i->opc == 0x50f)
            *def = FALL;
        return;
    case O_X87:
        *use = FALL;
        if (!i->mem && ((i->opc & 7) == 3 || (i->opc & 7) == 7) && ((i->reg & 7) == 5 || (i->reg & 7) == 6))
            *def = FALL;
        return;
    }
    *use = FALL;
}
static void note_map(void);
static void fixc(int want) { // the carry's polarity
    if (cinv != want) {
        e(N_CFINV), cinv = want;
        note_map(); // a later access of the same instruction may fault
    }
}
/* x26's low byte has odd parity -> bit 0 of T5 is set: PF = 0. */
static void parity(void) {
    if (pfbool) {
        movr(0, T5, RPF);
        return;
    }
    logic(0, 2, 0, T5, RPF, RPF, LSR, 4);
    logic(0, 2, 0, T5, T5, T5, LSR, 2);
    logic(0, 2, 0, T5, T5, T5, LSR, 1);
}
static int armcc(int cc) { // not for P and NP
    static const u8 t[2][16] = {{VS, VC, CS, CC, EQ, NE, 0, 0, MI, PL, 0, 0, LT, GE, LE, GT}, {VS, VC, CC, CS, EQ, NE, LS, HI, MI, PL, 0, 0, LT, GE, LE, GT}};
    if (cc >> 1 == 3)
        fixc(1);
    return t[cinv][cc];
}

/* ---- operands ---- */
static _Thread_local const Insn *I;
static _Thread_local u64 next_va;
static _Thread_local struct {
    int n, m, sc;
    s64 off;
} am; // [n, #off] or [n, m, lsl sc]
static int lg2(int n) {
    return n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : n == 8 ? 3 : 4;
}
static void addi(int sf, int d, int n, s64 v) { // d = n + v, flags untouched
    int op = v < 0;
    u64 a = op ? -(u64)v : (u64)v;
    if (!a) {
        if (d != n || !sf) // 32 bits clear the upper half, as LEA EAX, [RAX] must
            movr(sf, d, n);
    } else if (a < 4096)
        addsub_i(sf, op, 0, d, n, a, 0);
    else if (a < 1 << 24) {
        addsub_i(sf, op, 0, d, n, a >> 12, 1);
        if (a & 4095)
            addsub_i(sf, op, 0, d, d, a & 4095, 0);
    } else {
        movi(17, sf ? (u64)v : (u32)v);
        addsub(sf, 0, 0, d, n, 17, LSL, 0);
    }
}
static void guest_va(int sf, int d, u64 va) {
    if (blk->reloc)
        addi(sf, d, RBASE, (s64)(va - page_va));
    else {
        va_dep = 1;
        movi(d, sf ? va : (u32)va);
    }
}
static void set_user_base(void) {
    if (user_base)
        logic_i(1, 0, RBASE, 16, bitmask(~4095ull, 1));
}
/* d = the address without the segment. */
static void ea_into(int sf, int d) {
    int b = I->base;
    if (I->rip) {
        u64 a = next_va + I->disp;
        guest_va(sf, d, a);
        return;
    }
    if (I->index >= 0) {
        if (b < 0)
            lsli(sf, d, I->index, I->scale);
        else
            addsub(sf, 0, 0, d, b, I->index, LSL, I->scale);
        b = d;
    }
    if (b < 0)
        movi(d, sf ? (u64)I->disp : (u32)I->disp);
    else
        addi(sf, d, b, I->disp);
}
static void ea(int lg) {
    int b = I->base;
    am.m = -1;
    am.off = 0;
    if (tmode == 4 && !I->seg) { // an address beyond 4 GiB or below 0 faults, and the interpreter wraps it
        if (I->index >= 0) {
            if (b < 0)
                lsli(0, ADDR, I->index, I->scale);
            else
                addsub(0, 0, 0, ADDR, b, I->index, LSL, I->scale);
            b = ADDR;
        }
        if (b >= 0 && ls_fits(lg, I->disp))
            am.n = b, am.off = I->disp;
        else {
            if (b < 0)
                movi(ADDR, (u32)I->disp);
            else
                addi(0, ADDR, b, I->disp);
            am.n = ADDR;
        }
        return;
    }
    if (I->seg || I->asz == 4 || I->rip) {
        ea_into(I->asz == 8, ADDR);
        if (I->seg) {
            env_ls(3, 1, 17, I->seg == 4 ? offsetof(CPU, fsbase) : offsetof(CPU, gsbase));
            addsub(tmode == 8, 0, 0, ADDR, ADDR, 17, LSL, 0);
        }
        am.n = ADDR;
        return;
    }
    if (I->index >= 0) {
        if (b >= 0 && !I->disp && (!I->scale || I->scale == lg)) {
            am.n = b, am.m = I->index, am.sc = I->scale != 0;
            return;
        }
        if (b < 0)
            lsli(1, ADDR, I->index, I->scale);
        else
            addsub(1, 0, 0, ADDR, b, I->index, LSL, I->scale);
        b = ADDR;
    }
    if (b < 0) {
        movi(ADDR, I->disp);
        am.n = ADDR;
    } else if (ls_fits(lg, I->disp))
        am.n = b, am.off = I->disp;
    else {
        addi(1, ADDR, b, I->disp);
        am.n = ADDR;
    }
}
static int ea_reg(void) { // the address in one register
    ea(0);
    if (am.m >= 0)
        addsub(1, 0, 0, ADDR, am.n, am.m, LSL, am.sc ? I->scale : 0), am.n = ADDR;
    else if (am.off)
        addi(1, ADDR, am.n, am.off), am.n = ADDR;
    am.m = -1, am.off = 0;
    return am.n;
}
static void mem_ls(int lg, int kind, int v, int t) {
    if (am.m >= 0)
        ls_reg(lg, kind, v, t, am.n, am.m, am.sc);
    else
        ls_imm(lg, kind, v, t, am.n, am.off);
}
static int hibyte(int r, int n) {
    return n == 1 && !I->rex && r >= 4;
}
/* The register that holds guest register r's low n bytes; what lies above them is garbage. */
static int rdreg(int r, int n, int tmp) {
    if (hibyte(r, n)) {
        ubfx(tmp, r & 3, 8, 8);
        return tmp;
    }
    return r;
}
static void wrreg(int r, int n, int s) {
    if (hibyte(r, n))
        bfi(r & 3, s, 8, 8);
    else if (n <= 2)
        bfi(r, s, 0, n * 8);
    else
        movr(n == 8, r, s);
}

/* ---- leaving a block ---- */
typedef struct {
    int kind; // 0 exit through a link, 1 interpret, 2 interrupt poll, 3 jump to x16, 4 stale, 5 PM timer miss
    u32 *from[6];
    int nfrom, cinv, live, link;
    u64 rip;
} Out;
static _Thread_local Out outs[MAXINSN * 3 + 8];
static _Thread_local int nouts;

static void note_map(void) {
    u8 keep = t_map > blk->map ? maps[t_map - 1].cinv & MAP_NO_PF : 0;
    maps[t_map] = (Map){(u32)(p - BCODE(blk)), (u16)(t_map > blk->map ? maps[t_map - 1].rip : blk->va & 4095), (u8)(cinv | keep)};
    t_map++;
}
// Whether one of these words can fault: anything but arithmetic on general registers and branches that do not call.
static int may_fault(const u32 *at, const u32 *end) {
    for (; at < end; at++) {
        u32 w = *at, op = w >> 25 & 15;
        if (op != 8 && op != 9 && op != 5 && op != 13 &&
            w >> 26 != 5 && w >> 24 != 0x54 && (w & 0x7c000000) != 0x34000000) // B; B.cond; CBZ, CBNZ, TBZ, TBNZ
            return 1;
    }
    return 0;
}
static void patch_br(u32 *at, const u32 *to) { // the branch at `at` goes to `to`
    s64 d = to - at;
    u32 o = *at;
    if ((o & 0x7c000000) == 0x14000000)
        *at = (o & 0xfc000000) | (d & 0x3ffffff);
    else if ((o & 0x7e000000) == 0x36000000)
        *at = (o & ~0x7ffe0u) | (d & 0x3fff) << 5;
    else
        *at = (o & ~0xffffe0u) | (d & 0x7ffff) << 5;
}
typedef struct { u32 at, link; } Reloc;
static _Thread_local Reloc rel[MAXINSN * 64]; // words that depend on where the block lies: a branch to the runtime (link ~0) or a link's number
static _Thread_local Reloc batch_rel[MAXINSN * 64];
static _Thread_local u32 nrel;
static u32 rt_branch(const u32 *at, const char *sym, int link) {
    u64 off = hv_rtva(sym) - (SHV + S_RT(0));
    u64 k = (u64)((const u8 *)at - SH_BASE) / AREA_SIZE;
    u8 *base = SH_BASE + S_RT(k < NAREAS ? k : NAREAS - 1);
    s64 d = ((s64)(base + off) - (s64)at) / 4;
    return (link ? 0x94000000u : 0x14000000u) | ((u32)d & 0x3ffffffu);
}
static void b_rt(const char *sym, int link) { // to the runtime in the VM
    rel[nrel].at = p - BCODE(blk), rel[nrel++].link = ~0u;
    e(rt_branch(p, sym, link));
}
static void cbz(int sf, int nz, int r) { // patched later
    e(0x34000000u | (u32)sf << 31 | nz << 24 | r);
}
static void write_link_id(u32 *w, u32 id) {
    w[0] = 0x52800000u | (id & 0xffff) << 5 | 17; // movz w17, #(id & 0xffff)
    w[1] = 0x72a00000u | (id >> 16) << 5 | 17;    // movk w17, #(id >> 16), lsl #16
}
static void mov_link(u32 id) {
    rel[nrel].at = p - BCODE(blk), rel[nrel++].link = id;
    if (jit_no_revive) {
        movi(17, id);
        return;
    }
    // Always two words, so revived blocks can patch any link ID in place.
    write_link_id(p, id);
    p += 2;
}
static Out *out(int kind, u64 rip, int live) {
    Out *o = &outs[nouts++];
    o->kind = kind, o->rip = rip, o->cinv = cinv, o->live = live, o->nfrom = 0, o->link = -1;
    return o;
}
static void indirect(int call);
/* A jump to guest address `target` at p: a link slot that the host patches. call: BL. */
static void emit_link(u64 target, int call) {
    int far = (target & ~4095ull) != page_va || (target & 4095) > 4096 - 15; // another page's translation may change
    int kern = high && target >> 63; // the host finds these when it does
    if (far && !kern) { // the calling core's own context and jump cache
        guest_va(1, JTARGET, target);
        indirect(call);
        return;
    }
    Link *l = &links[t_lnk];
    Out *o = out(0, target, 0);
    memset(l, 0, sizeof *l);
    l->reloc = blk->reloc;
    l->target = l->reloc ? target & 4095 : target;
    o->link = t_lnk++;
    l->far_ = far;
    l->kern = kern;
    o->from[o->nfrom++] = p;
    l->slotw = CODE_W(p);
    e(call ? 0x94000000u : 0x14000000u);
}
static void call_return_link(void) {
    if (blk->reloc && next_va == page_va + 4096) {
        // A shadow return has already restored the next page's base.
        movr(1, JTARGET, RBASE);
        indirect(0);
    } else
        emit_link(next_va, 0);
}
static void poll(u64 rip, int live) { // on every back edge
    env_ls(2, 1, 17, offsetof(CPU, irq));
    Out *o = out(2, rip, live);
    o->from[o->nfrom++] = p;
    cbz(0, 1, 17);
}
static void emit_io(int opc, u8 imm, int n, u64 rip) {
    int wr = (opc >> 1) & 1;
    n = opc & 1 ? (n == 8 ? 4 : n) : 1;
    fixc(1);
    int port = RDX;
    if (opc < 0xe8)
        movi(port = 16, imm);
    env_ls(1, 0, port, offsetof(CPU, io_port));
    movi(16, n | wr << 8);
    env_ls(1, 0, 16, offsetof(CPU, io_size)); // adjacent size and direction bytes
    if (wr) {
        ubfx(16, RAX, 0, n * 8);
        env_ls(2, 0, 16, offsetof(CPU, io_value));
    }
    va_dep = 1;
    movi(16, rip);
    movi(17, EX_IO);
    b_rt(vm_exit, 0);
}
static void emit_outs(void) {
    for (int k = 0; k < nouts; k++) {
        Out *o = &outs[k];
        for (int j = 0; j < o->nfrom; j++)
            patch_br(o->from[j], p);
        if (o->kind == 0) {
            if (o->link >= 0) {
                if (tcpl == 3) // for vm_far too
                    guest_va(1, 16, o->rip);
                mov_link(o->link);
                b_rt(vm_link, 0);
            } else { // the taken side of a conditional branch
                cinv = o->cinv;
                if (o->live & FC)
                    fixc(1);
                emit_link(o->rip, 0);
            }
            continue;
        }
        if (o->kind == 3) {
            set_user_base();
            b_rt(vm_jump, 0);
            continue;
        }
        if (o->kind == 4) {
            guest_va(1, 16, o->rip);
            movi(17, EX_STALE);
            b_rt(vm_exit, 0);
            continue;
        }
        cinv = o->cinv;
        if (o->kind == 5) {
            emit_io(0xed, 0, 4, o->rip);
            continue;
        }
        fixc(1);
        guest_va(1, 16, o->rip);
        movi(17, o->kind == 1 ? EX_INTERP : EX_IRQ);
        b_rt(vm_exit, 0);
    }
}
static _Thread_local Out *interp_out; // of the current instruction
static void slow_if(int sf, int nz, int r) { // interpret the instruction if r is (not) zero
    if (!interp_out)
        interp_out = out(1, next_va - I->len, FALL);
    interp_out->from[interp_out->nfrom++] = p;
    cbz(sf, nz, r);
}

/* ---- integer instructions ---- */
static _Thread_local int live; // flags needed after this instruction
static void set_pa_res(int res) { // PF from the result, AF = 0
    if (live & (FP | FA))
        movr(0, RPF, res), pfbool = 0;
    if (live & FA)
        movr(0, RAF, res);
}
/* NZCV from a logical result; C = V = 0. */
static void nz_flags(int n, int r) {
    if (live & (FC | FZ | FS | FO)) {
        if (n >= 4)
            logic(n == 8, 3, 0, ZR, r, r, LSL, 0);
        else
            addsub(0, 0, 1, ZR, ZR, r, LSL, 32 - n * 8);
        cinv = 0;
    }
}
/* AF's and PF's sources of an addition or subtraction. */
static void set_pa_arith(int a, int b, s64 imm, int res) { // b < 0: the immediate
    if (live & FA) {
        if (b >= 0)
            logic(0, 2, 0, RAF, a, b, LSL, 0);
        else if (imm & 16)
            logic_i(0, 2, RAF, a, bitmask(16, 0));
        else
            movr(0, RAF, a);
    }
    if (live & (FP | FA))
        movr(0, RPF, res), pfbool = 0;
}
/* d = a +/- (b or imm); s: the flags too. 32 and 64 bits. */
static void arith(int sf, int sub, int s, int d, int a, int b, s64 imm) {
    if (b >= 0) {
        addsub(sf, sub, s, d, a, b, LSL, 0);
        return;
    }
    u64 v = sf ? (u64)imm : (u32)imm, neg = sf ? -(u64)imm : (u32)-imm;
    if (v < 4096)
        addsub_i(sf, sub, s, d, a, v, 0);
    else if (!(v & 4095) && v < 1 << 24)
        addsub_i(sf, sub, s, d, a, v >> 12, 1);
    else if (neg < 4096)
        addsub_i(sf, !sub, s, d, a, neg, 0);
    else {
        movi(17, v);
        addsub(sf, sub, s, d, a, 17, LSL, 0);
    }
}
static void alu(void) {
    int n = I->osz, sf = n == 8, lg = lg2(n), op = I->sub, m = I->mem, b = -1, a, atomic = I->lock;
    s64 imm = I->imm;
    int sub = op == SUB || op == CMP || op == SBB, log = op == AND || op == OR || op == XOR, carry = op == ADC || op == SBB;
    int nzcv = live & (FC | FZ | FS | FO);
    if (m && !atomic)
        ea(lg);
    if (I->sk == K_RM) {
        if (m)
            mem_ls(lg, 1, 0, b = T1);
        else
            b = rdreg(I->rm, n, T1);
        a = rdreg(I->reg, n, T0);
    } else {
        if (I->sk == K_REG)
            b = rdreg(I->reg, n, T1);
        if (atomic) { // T0: the old value; the result is computed again for the flags
            int ar = ea_reg(), s = b;
            if (b < 0)
                movi(s = T1, sf ? (u64)imm : (u32)imm & (n == 4 ? ~0u : (1u << n * 8) - 1));
            b = s;
            if (op == SUB)
                addsub(1, 1, 0, s = T2, ZR, b, LSL, 0);
            else if (op == AND)
                logic(1, 1, 1, s = T2, ZR, b, LSL, 0);
            lse(lg, op == OR ? 3 : op == AND ? 1 : op == XOR ? 2 : 0, s, T0, ar);
            a = T0;
        } else if (m)
            mem_ls(lg, 1, 0, a = T0);
        else
            a = rdreg(I->rm, n, T0);
    }
    int to_mem = I->dk == K_RM && m, dst = I->dk == K_REG ? I->reg : I->rm, d = T2;
    if (!to_mem && n >= 4 && op != CMP)
        d = dst;
    if (carry) {
        if (b < 0) {
            if (imm)
                movi(b = T1, sf ? (u64)imm : (u32)imm);
            else
                b = ZR;
        }
        if (n < 4) {
            int bits = n * 8;
            fixc(0);
            cset(T5, CS);
            ubfx(T3, a, 0, bits);
            ubfx(T4, b, 0, bits);
            addsub(1, sub, 0, T3, T3, T4, LSL, 0);
            addsub(1, sub, 0, T3, T3, T5, LSL, 0);
            ubfx(T2, T3, 0, bits);
            if (to_mem)
                mem_ls(lg, 0, 0, T2);
            set_pa_arith(a, b, 0, T2);
            if (nzcv) {
                lsli(0, T5, T2, 32 - bits);
                addsub(0, 0, 1, ZR, T5, ZR, LSL, 0);
                rmif(T3, bits - 1, 2);
                ubfx(T3, a, 0, bits);
                if (sub) {
                    logic(1, 2, 0, T5, T3, T4, LSL, 0);
                    logic(1, 2, 0, T3, T3, T2, LSL, 0);
                    logic(1, 0, 0, T5, T5, T3, LSL, 0);
                } else {
                    logic(1, 2, 0, T5, T3, T2, LSL, 0);
                    logic(1, 2, 0, T4, T4, T2, LSL, 0);
                    logic(1, 0, 0, T5, T5, T4, LSL, 0);
                }
                rmif(T5, bits - 1, 1);
                cinv = 0;
            }
            if (!to_mem)
                wrreg(dst, n, T2);
            return;
        }
        fixc(sub);
        if (to_mem) {
            adcsbc(sf, sub, 0, T2, a, b);
            mem_ls(lg, 0, 0, T2);
        }
        if (live & FA)
            logic(0, 2, 0, RAF, a, b, LSL, 0);
        if (to_mem ? nzcv : 1)
            adcsbc(sf, sub, nzcv != 0, to_mem ? ZR : d, a, b);
        if (live & (FP | FA))
            movr(0, RPF, to_mem ? T2 : d), pfbool = 0;
        return;
    }
    if (log) {
        int opc = op == AND ? 0 : op == OR ? 1 : 2, en = b < 0 ? bitmask(n >= 4 ? (u64)imm : (u64)imm & ((1 << n * 8) - 1), sf) : -1;
        int s = op == AND && nzcv && n >= 4 && !to_mem;
        if (b < 0 && en < 0)
            movi(b = T1, sf ? (u64)imm : (u32)imm);
        if (op == XOR && b == a && !to_mem && n >= 4)
            movr(0, d, ZR);
        else if (b < 0)
            logic_i(sf, s ? 3 : opc, d, a, en); // Rd 31 is never used here
        else
            logic(sf, s ? 3 : opc, 0, d, a, b, LSL, 0);
        if (to_mem) {
            if (!atomic)
                mem_ls(lg, 0, 0, d);
        } else if (n < 4)
            wrreg(dst, n, d);
        if (s)
            cinv = 0;
        else
            nz_flags(n, d);
        set_pa_res(d);
        return;
    }
    if (n >= 4) {
        if (op == CMP) {
            if (live & (FP | FA))
                arith(sf, 1, 1, T2, a, b, imm);
            else if (nzcv)
                arith(sf, 1, 1, ZR, a, b, imm);
            cinv = nzcv || live ? 1 : cinv;
            set_pa_arith(a, b, imm, T2);
            return;
        }
        if (to_mem) {
            arith(sf, sub, 0, T2, a, b, imm);
            if (!atomic)
                mem_ls(lg, 0, 0, T2);
            if (nzcv)
                arith(sf, sub, 1, ZR, a, b, imm), cinv = sub;
            set_pa_arith(a, b, imm, T2);
            return;
        }
        if (live & FA && (d == a || d == b)) // the operands disappear
            set_pa_arith(a, b, imm, a);
        else if (live & FA)
            set_pa_arith(a, b, imm, d);
        arith(sf, sub, nzcv != 0, d, a, b, imm);
        if (nzcv)
            cinv = sub;
        if (live & (FP | FA))
            movr(0, RPF, d), pfbool = 0;
        return;
    }
    /* 8 and 16 bits: the flags come from the operands shifted to the top of a word. */
    int k = 32 - n * 8;
    u32 mk = (1u << n * 8) - 1;
    if (op == CMP && !(live & ~(FZ | FC)) && b < 0 && ((u32)imm & mk) < 4096) {
        if (nzcv) {
            int z = a;
            if (!(m && a == T0) && a != T0)
                ubfx(z = T0, a, 0, n * 8);
            addsub_i(0, 1, 1, ZR, z, (u32)imm & mk, 0);
            cinv = 1;
        }
        return;
    }
    if (b < 0)
        movi(b = T1, (u32)imm & mk);
    if (op != CMP || live & (FP | FA))
        addsub(0, sub, 0, T2, a, b, LSL, 0);
    if (to_mem && op != CMP && !atomic)
        mem_ls(lg, 0, 0, T2);
    if (nzcv) {
        lsli(0, T3, a, k);
        addsub(0, sub, 1, ZR, T3, b, LSL, k);
        cinv = sub;
    }
    set_pa_arith(a, b, 0, T2);
    if (!to_mem && op != CMP)
        wrreg(dst, n, T2);
}
/* The operand rm in a register. */
static int get_rm(int n, int tmp) {
    if (!I->mem)
        return rdreg(I->rm, n, tmp);
    ea(lg2(n));
    mem_ls(lg2(n), 1, 0, tmp);
    return tmp;
}
static void put_rm(int n, int s) { // after get_rm
    if (I->mem)
        mem_ls(lg2(n), 0, 0, s);
    else
        wrreg(I->rm, n, s);
}
static void incdec(void) {
    int n = I->osz, sub = I->op == O_DEC, a, sf = n == 8, atomic = I->lock, nz = live & (FZ | FS | FO), keep = live & FC;
    if (atomic) {
        int ar = ea_reg();
        movi(T1, sub ? ~0ull : 1);
        lse(lg2(n), 0, T1, a = T0, ar);
    } else
        a = get_rm(n, T0);
    int reg = !I->mem && n >= 4;
    if (!reg) {
        addsub_i(sf, sub, 0, T2, a, 1, 0);
        if (!atomic)
            if (I->mem)
                put_rm(n, T2);
    }
    if (nz && keep)
        cset(T4, CS);
    if (live & FA)
        movr(0, RAF, a);
    if (reg) {
        addsub_i(sf, sub, nz != 0, I->rm, a, 1, 0);
        if (live & (FP | FA))
            movr(0, RPF, I->rm), pfbool = 0;
    } else {
        if (nz) {
            if (n >= 4)
                addsub_i(sf, sub, 1, ZR, a, 1, 0);
            else {
                lsli(0, T3, a, 32 - n * 8);
                movi(T1, 1u << (32 - n * 8));
                addsub(0, sub, 1, ZR, T3, T1, LSL, 0);
            }
        }
        if (live & (FP | FA))
            movr(0, RPF, T2), pfbool = 0;
        if (!I->mem)
            wrreg(I->rm, n, T2);
    }
    if (nz && keep)
        rmif(T4, 63, 2);
}
static void neg(void) {
    int n = I->osz, sf = n == 8, a = get_rm(n, T0);
    addsub(sf, 1, 0, T2, ZR, a, LSL, 0);
    if (I->mem)
        put_rm(n, T2);
    if (live & (FC | FZ | FS | FO)) {
        if (n >= 4)
            addsub(sf, 1, 1, ZR, ZR, a, LSL, 0);
        else
            addsub(0, 1, 1, ZR, ZR, a, LSL, 32 - n * 8);
        cinv = 1;
    }
    set_pa_arith(a, -1, 0, T2);
    if (!I->mem)
        wrreg(I->rm, n, T2);
}
static void rotatec(void) { // RCL and RCR by an immediate count
    int n = I->osz, sf = n == 8, bits = n * 8, left = I->sub == 2;
    int cnt = I->imm & (sf ? 63 : 31), s = cnt % (bits + 1), a = get_rm(n, T0);
    if (!s) {
        if (!I->mem && n == 4)
            movr(0, I->rm, I->rm);
        return;
    }
    fixc(0);
    cset(T3, CS);
    if (sf) {
        if (left) {
            lsli(1, T2, a, s);
            if (s > 1) {
                lsri(1, T4, a, 65 - s);
                logic(1, 1, 0, T2, T2, T4, LSL, 0);
                lsli(1, T3, T3, s - 1);
            }
            logic(1, 1, 0, T2, T2, T3, LSL, 0);
        } else {
            lsri(1, T2, a, s);
            if (s > 1) {
                lsli(1, T4, a, 65 - s);
                logic(1, 1, 0, T2, T2, T4, LSL, 0);
            }
            logic(1, 1, 0, T2, T2, T3, LSL, 64 - s);
        }
    } else {
        int T = bits + 1;
        ubfx(T2, a, 0, bits);
        logic(1, 1, 0, T2, T2, T3, LSL, bits);
        if (left) {
            lsli(1, T4, T2, s);
            lsri(1, T3, T2, T - s);
        } else {
            lsri(1, T4, T2, s);
            lsli(1, T3, T2, T - s);
        }
        logic(1, 1, 0, T2, T4, T3, LSL, 0);
    }
    if (I->mem)
        put_rm(n, T2);
    if (live & FC) {
        if (sf) {
            if (left)
                rmif(a, 63 - s, 2);
            else
                rmif(a, (s - 2) & 63, 2);
        } else
            rmif(T2, bits - 1, 2);
    }
    if (live & FO) {
        if (sf && left) {
            lsri(1, T4, a, 64 - s);
            lsri(1, T3, T2, 63);
            logic(1, 2, 0, T3, T3, T4, LSL, 0);
            rmif(T3, 0, 1);
        } else {
            logic(1, 2, 0, T3, T2, T2, left ? LSR : LSL, 1);
            rmif(T3, bits - 1, 1);
        }
    }
    if (!I->mem)
        wrreg(I->rm, n, T2);
}
static void shift(void) {
    if (I->sub == 2 || I->sub == 3) {
        rotatec();
        return;
    }
    int n = I->osz, sf = n == 8, w = sf ? 64 : 32, bits = n * 8, k = I->sub == 6 ? 4 : I->sub, cl = I->sk == K_CL;
    int cnt = cl ? 0 : I->imm & (w - 1), a = get_rm(n, T0);
    if (!cl && !cnt) { // a 32-bit register still loses its upper half
        if (!I->mem && n == 4)
            movr(0, I->rm, I->rm);
        return;
    }
    if (n < 4 || (cl && live)) { // the source, extended; also kept for the flags
        if (n < 4)
            bfm(1, k == 7 ? 0 : 2, T0, a, 0, bits - 1);
        else
            movr(sf, T0, a);
        a = T0;
    }
    if (k < 2) { // rotates
        if (n == 1)
            bfi(T0, T0, 8, 8);
        if (n < 4)
            bfi(T0, T0, 16, 16);
        if (cl) {
            if (k == 0)
                addsub(0, 1, 0, T1, ZR, RCX, LSL, 0);
            shiftv(sf, ROR, T2, a, k ? RCX : T1);
        } else
            extr(sf, T2, a, a, k ? cnt : (w - cnt) % w);
        u32 *skip = 0;
        int fl = live & (FC | FO);
        if (I->mem)
            put_rm(n, T2);
        if (fl) {
            fixc(0);
            if (cl) {
                logic_i(0, 0, T1, RCX, bitmask(w - 1, 0));
                skip = p;
                cbz(0, 0, T1);
            }
            /* ROL: CF = bit 0, OF = top ^ CF. ROR: CF = top, OF = top ^ next. */
            if (k == 0)
                rmif(T2, 63, 2), logic(1, 2, 0, T3, T2, T2, LSL, bits - 1);
            else
                rmif(T2, bits - 2, 2), logic(1, 2, 0, T3, T2, T2, LSL, 1);
            rmif(T3, bits - 1, 1);
            if (skip)
                patch_br(skip, p);
        }
        if (!I->mem)
            wrreg(I->rm, n, T2);
        return;
    }
    int d = n >= 4 && !I->mem && !live ? I->rm : T2, wide = sf || n < 4; // narrow operands shift in 64 bits: counts reach 31
    if (cl) {
        int c = RCX;
        if (n < 4)
            logic_i(0, 0, c = T1, RCX, bitmask(31, 0));
        shiftv(wide, k == 4 ? LSL : k == 5 ? LSR : ASR, d, a, c);
    } else if (k == 4)
        lsli(wide, d, a, cnt);
    else if (k == 5)
        lsri(wide, d, a, cnt);
    else
        asri(wide, d, a, cnt);
    if (I->mem)
        put_rm(n, d);
    if (live) {
        u32 *skip = 0;
        int nzcv = live & (FC | FZ | FS | FO);
        if (cl) {
            if (nzcv)
                fixc(0);
            logic_i(0, 0, T1, RCX, bitmask(w - 1, 0));
            skip = p;
            cbz(0, 0, T1);
            if (live & (FP | FA) && pfbool) // both paths must agree on the form; 0 and 1 are right as general values
                pfbool = 0;
        }
        nz_flags(n, d);
        if (live & (FC | FO)) {
            /* CF: the last bit shifted out, in bit 0 of T3 or directly. */
            if (cl) {
                if (k == 4) {
                    if (n < 4)
                        lsri(1, T3, d, bits);
                    else {
                        addsub(0, 1, 0, T3, ZR, T1, LSL, 0);
                        shiftv(sf, LSR, T3, a, T3);
                    }
                } else {
                    addsub_i(0, 1, 0, T3, T1, 1, 0);
                    shiftv(wide, k == 5 ? LSR : ASR, T3, a, T3);
                }
                rmif(T3, 63, 2);
            } else {
                int bit = k == 4 ? bits - cnt : cnt - 1;
                if (bit < 0)
                    rmif(ZR, 0, 2);
                else
                    rmif(a, (bit - 1) & 63, 2);
            }
            if (live & FO) {
                if (k == 4) { // top bit of the result ^ CF
                    if (cl || bits - cnt < 0) {
                        cset(T3, CS);
                        logic(1, 2, 0, T3, d, T3, LSL, bits - 1);
                    } else if (bits - cnt == bits - 1)
                        logic(1, 2, 0, T3, d, a, LSL, 0);
                    else
                        logic(1, 2, 0, T3, d, a, LSL, cnt - 1);
                    rmif(T3, bits - 1, 1);
                } else if (k == 5)
                    rmif(a, bits - 1, 1);
            }
        }
        set_pa_res(d);
        if (skip)
            patch_br(skip, p);
    }
    if (!I->mem && d == T2)
        wrreg(I->rm, n, T2);
}
static void shxd(void) { // 32 or 64 bits
    int n = I->osz, cl = I->sk == K_CL, sf = n == 8, bits = n * 8, k = cl ? 0 : I->imm & (bits - 1);
    int a = get_rm(n, T0), b = I->reg, left = I->op == O_SHLD;
    u32 *skip = 0;
    if (!cl && !k) {
        if (!I->mem && n == 4)
            movr(0, I->rm, I->rm);
        return;
    }
    if (cl) {
        logic_i(0, 0, T1, RCX, bitmask(sf ? 63 : 31, 0));
        if (live & (FC | FZ | FS | FO))
            fixc(0);
        skip = p;
        cbz(0, 0, T1);
        if (live & (FP | FA) && pfbool)
            pfbool = 0;
        addsub(sf, 1, 0, T3, ZR, T1, LSL, 0);
        if (left) {
            shiftv(sf, LSL, T2, a, T1);
            shiftv(sf, LSR, T4, b, T3);
        } else {
            shiftv(sf, LSR, T2, a, T1);
            shiftv(sf, LSL, T4, b, T3);
        }
        logic(sf, 1, 0, T2, T2, T4, LSL, 0);
    } else if (left)
        extr(sf, T2, a, b, bits - k);
    else
        extr(sf, T2, b, a, k);
    if (I->mem)
        put_rm(n, T2);
    nz_flags(n, T2);
    if (live & FC) {
        if (cl) {
            if (left)
                shiftv(sf, LSR, T4, a, T3);
            else {
                addsub_i(sf, 1, 0, T3, T1, 1, 0);
                shiftv(sf, LSR, T4, a, T3);
            }
            rmif(T4, 63, 2);
        } else
            rmif(a, ((left ? bits - k : k - 1) - 1) & 63, 2);
    }
    if (live & FO) {
        logic(sf, 2, 0, T3, T2, a, LSL, 0);
        rmif(T3, bits - 1, 1);
    }
    set_pa_res(T2);
    if (!I->mem)
        wrreg(I->rm, n, T2);
    if (cl) {
        patch_br(skip, p);
        if (!I->mem && n == 4)
            movr(0, I->rm, I->rm);
    }
}
static void mul_flags(int t, int nonzero_means) { // CF = OF = (t != 0)
    (void)nonzero_means;
    if (live) {
        addsub_i(1, 1, 1, ZR, t, 0, 0);
        cset(T4, NE);
        rmif(T4, 63, 2);
        rmif(T4, 0, 1);
        cinv = 0;
        if (live & (FP | FA)) // undefined: anything consistent
            movr(0, RPF, ZR), movr(0, RAF, ZR), pfbool = 0;
    }
}
static void mul1(void) { // MUL; IMUL of 32 and 64 bits: RDX:RAX = RAX * rm
    int n = I->osz, s = get_rm(n, T0), uns = I->op == O_MUL;
    if (n == 8) {
        madd(1, T2, RAX, s, ZR);
        mulh(uns, RDX, RAX, s);
        movr(1, RAX, T2);
        if (live && !uns)
            logic(1, 2, 0, T3, RDX, RAX, ASR, 63);
        mul_flags(uns ? RDX : T3, 0);
    } else if (n == 4) {
        mull(uns, T2, RAX, s);
        movr(0, RAX, T2);
        lsri(1, RDX, T2, 32);
        if (live && !uns) {
            bfm(1, 0, T3, T2, 0, 31);
            logic(1, 2, 0, T3, T3, T2, LSL, 0);
        }
        mul_flags(uns ? RDX : T3, 0);
    } else {
        ubfx(T0, s, 0, n * 8);
        ubfx(T1, RAX, 0, n * 8);
        madd(0, T2, T0, T1, ZR);
        lsri(0, T3, T2, n * 8);
        if (n == 1)
            bfi(RAX, T2, 0, 16);
        else
            bfi(RAX, T2, 0, 16), bfi(RDX, T3, 0, 16);
        mul_flags(T3, 0);
    }
}
static void imul(void) {
    int n = I->osz, a = get_rm(n, T0), b = I->reg, d = I->reg;
    if (I->sk == K_IMM)
        movi(b = T1, n == 8 ? (u64)I->imm : (u32)I->imm);
    if (n == 2) {
        bfm(0, 0, T0, a, 0, 15);
        bfm(0, 0, T1, b, 0, 15);
        madd(0, T2, T0, T1, ZR);
        wrreg(d, 2, T2);
        if (live)
            bfm(0, 0, T3, T2, 0, 15), logic(0, 2, 0, T3, T3, T2, LSL, 0);
    } else if (!live)
        madd(n == 8, d, a, b, ZR);
    else if (n == 8) {
        mulh(0, T3, a, b);
        madd(1, d, a, b, ZR);
        logic(1, 2, 0, T3, T3, d, ASR, 63);
    } else {
        mull(0, T2, a, b);
        movr(0, d, T2);
        bfm(1, 0, T3, T2, 0, 31);
        logic(1, 2, 0, T3, T3, T2, LSL, 0);
    }
    mul_flags(T3, 0);
}
static void divide(void) { // 32 and 64 bits; anything unusual goes to the interpreter
    int n = I->osz, sgn = I->op == O_IDIV, s = get_rm(n, T0);
    if (n == 4) {
        movr(0, T1, RAX);
        bfi(T1, RDX, 32, 32);
        bfm(1, sgn ? 0 : 2, T0, s, 0, 31);
        slow_if(1, 0, T0);
        divr(1, sgn, T2, T1, T0);
        if (sgn) {
            bfm(1, 0, T3, T2, 0, 31);
            logic(1, 2, 0, T3, T3, T2, LSL, 0);
        } else
            lsri(1, T3, T2, 32);
        slow_if(1, 1, T3);
        msub(1, T3, T2, T0, T1);
        movr(0, RAX, T2);
        movr(0, RDX, T3);
    } else {
        if (sgn) {
            logic(1, 2, 0, T3, RDX, RAX, ASR, 63);
            slow_if(1, 1, T3);
            addsub_i(1, 0, 0, T3, s, 1, 0); // -1: the quotient may overflow
            slow_if(1, 0, T3);
        } else
            slow_if(1, 1, RDX);
        slow_if(1, 0, s);
        divr(1, sgn, T2, RAX, s);
        msub(1, RDX, T2, s, RAX);
        movr(1, RAX, T2);
    }
}
static void bt(void) {
    int n = I->osz, bits = n * 8, imm = I->sk == K_IMM, k = I->imm & (bits - 1), a, set = I->sub, lg = lg2(n);
    if (I->mem && (!imm || I->lock)) {
        ea_reg();
        if (!imm) { // the offset reaches beyond the operand
            if (n == 2)
                bfm(0, 0, T1, I->reg, 0, 15);
            asri(n == 8, T1, n == 2 ? T1 : I->reg, lg + 3);
            if (n == 8)
                addsub(1, 0, 0, ADDR, am.n, T1, LSL, lg);
            else
                e(0x8b20c000u | T1 << 16 | lg << 10 | am.n << 5 | ADDR); // add x, x, w, sxtw #lg
            am.n = ADDR;
        }
        if (!I->lock)
            mem_ls(lg, 1, 0, T0);
        a = T0;
    } else
        a = get_rm(n, T0);
    if (set) {
        if (imm)
            movi(T1, 1ull << k);
        else {
            movi(T1, 1);
            if (n == 2)
                logic_i(0, 0, T3, I->reg, bitmask(15, 0)), shiftv(0, LSL, T1, T1, T3);
            else
                shiftv(n == 8, LSL, T1, T1, I->reg);
        }
        if (I->lock)
            lse(lg, set == 1 ? 3 : set == 2 ? 1 : 2, T1, T0, am.n);
        else {
            if (I->mem)
                logic(n == 8, set == 3 ? 2 : set == 1 ? 1 : 0, set == 2, T2, a, T1, LSL, 0), put_rm(n, T2);
        }
    }
    if (live & FC) {
        if (imm)
            rmif(a, (k - 1) & 63, 2);
        else {
            if (n == 2)
                logic_i(0, 0, T2, I->reg, bitmask(15, 0)), shiftv(0, LSR, T3, a, T2);
            else
                shiftv(n == 8, LSR, T3, a, I->reg);
            rmif(T3, 63, 2);
        }
        cinv = 0;
    }
    if (set && !I->mem) {
        logic(n == 8, set == 3 ? 2 : set == 1 ? 1 : 0, set == 2, n >= 4 ? I->rm : T2, a, T1, LSL, 0);
        if (n < 4)
            wrreg(I->rm, n, T2);
    }
}
static void bscan(void) {
    int n = I->osz, sf = n == 8, s = get_rm(n, T0);
    if (n == 2)
        ubfx(T0, s, 0, 16), s = T0;
    if (I->op == O_BSF) {
        rbit(sf, T1, s);
        clz(sf, T1, T1);
    } else {
        clz(sf, T1, s);
        logic_i(0, 2, T1, T1, bitmask(sf ? 63 : 31, 0));
    }
    logic(sf, 3, 0, ZR, s, s, LSL, 0); // the other flags are undefined
    cinv = 0;
    csel(1, n == 2 ? T1 : I->reg, T1, I->reg, NE);
    if (n == 2)
        wrreg(I->reg, 2, T1);
}
/* A condition as 0 or 1 in T5. */
static void cond_reg(int cc) {
    if (cc >> 1 == 5) {
        parity();
        logic_i(0, 0, T5, T5, bitmask(1, 0));
        if (!(cc & 1))
            logic_i(0, 2, T5, T5, bitmask(1, 0));
    } else
        cset(T5, armcc(cc));
}
static void cmov(void) {
    int n = I->osz, s = get_rm(n, T0), d = n == 2 ? T2 : I->reg;
    if (I->sub >> 1 == 5) { // without touching NZCV
        cond_reg(I->sub);
        addsub(1, 1, 0, T5, ZR, T5, LSL, 0);
        logic(1, 2, 0, T1, s, I->reg, LSL, 0);
        logic(1, 0, 0, T1, T1, T5, LSL, 0);
        logic(n == 8, 2, 0, d, I->reg, T1, LSL, 0);
    } else
        csel(n == 8, d, s, I->reg, armcc(I->sub));
    if (n == 2)
        wrreg(I->reg, 2, T2);
}
static void cmpxchg(void) { // memory only
    int n = I->osz, sf = n == 8, lg = lg2(n), ar = ea_reg(), s = rdreg(I->reg, n, T1);
    movr(1, T0, RAX);
    casal(lg, T0, s, ar);
    /* RAX - old value */
    if (n >= 4)
        addsub(sf, 1, 1, T2, RAX, T0, LSL, 0);
    else {
        lsli(0, T3, RAX, 32 - n * 8);
        addsub(0, 1, 1, ZR, T3, T0, LSL, 32 - n * 8);
        addsub(0, 1, 0, T2, RAX, T0, LSL, 0);
    }
    cinv = 1;
    set_pa_arith(RAX, T0, 0, T2);
    if (n == 8)
        movr(1, RAX, T0);
    else if (n == 4)
        csel(1, RAX, RAX, T0, EQ);
    else
        bfi(RAX, T0, 0, n * 8);
}
static void xadd(void) {
    int n = I->osz, sf = n == 8, s = rdreg(I->reg, n, T1), a;
    if (I->mem) {
        int ar = ea_reg();
        lse(lg2(n), 0, s, a = T0, ar);
    } else {
        a = rdreg(I->rm, n, T0);
        if (a != T0)
            movr(1, T0, a), a = T0;
    }
    addsub(sf, 0, 0, T2, a, s, LSL, 0);
    if (live & (FC | FZ | FS | FO)) {
        if (n >= 4)
            addsub(sf, 0, 1, ZR, a, s, LSL, 0);
        else
            lsli(0, T3, a, 32 - n * 8), addsub(0, 0, 1, ZR, T3, s, LSL, 32 - n * 8);
        cinv = 0;
    }
    set_pa_arith(a, s, 0, T2);
    wrreg(I->reg, n, T0);
    if (!I->mem)
        wrreg(I->rm, n, T2);
}
static void xlat(void) {
    ubfx(T0, RAX, 0, 8);
    if (tmode == 8) {
        if (I->asz == 8)
            addsub(1, 0, 0, ADDR, RBX, T0, LSL, 0);
        else
            addsub(0, 0, 0, ADDR, RBX, T0, LSL, 0);
        if (I->seg) {
            env_ls(3, 1, 17, I->seg == 4 ? offsetof(CPU, fsbase) : offsetof(CPU, gsbase));
            addsub(1, 0, 0, ADDR, ADDR, 17, LSL, 0);
        }
    } else {
        addsub(0, 0, 0, ADDR, RBX, T0, LSL, 0);
        if (I->asz == 2)
            ubfx(ADDR, ADDR, 0, 16);
        if (I->seg) {
            env_ls(3, 1, 17, I->seg == 4 ? offsetof(CPU, fsbase) : offsetof(CPU, gsbase));
            addsub(0, 0, 0, ADDR, ADDR, 17, LSL, 0);
        }
    }
    am.m = -1, am.off = 0, am.n = ADDR;
    mem_ls(0, 1, 0, T0);
    wrreg(RAX, 1, T0);
}
static void string(void) {
    int n = I->osz, lg = lg2(n);
    env_ls(2, 1, 17, offsetof(CPU, df));
    slow_if(0, 1, 17);
    if (I->rep) {
        static const char *const f[2][4] = {{vm_movs1, vm_movs2, vm_movs4, vm_movs8}, {vm_stos1, vm_stos2, vm_stos4, vm_stos8}};
        b_rt(f[I->op == O_STOS][lg], 1);
        return;
    }
    if (I->op != O_STOS)
        ls_imm(lg, 1, 0, T0, RSI, 0);
    if (I->op == O_LODS)
        wrreg(RAX, n, T0);
    else
        ls_imm(lg, 0, 0, I->op == O_STOS ? RAX : T0, RDI, 0);
    if (I->op != O_STOS)
        addsub_i(1, 0, 0, RSI, RSI, n, 0);
    if (I->op != O_LODS)
        addsub_i(1, 0, 0, RDI, RDI, n, 0);
}
static void push(int r) {
    if (r == RSP)
        movr(1, r = T0, RSP);
    ls_pre(lg2(tmode), 0, r, RSP, -tmode);
}
/* A call pushes its return address for the guest, and its ARM return address beside it on the shadow stack. */
static _Thread_local int run_off; // bytes the pushes or pops just before this CALL or RET have moved RSP by, which it has yet to apply
static void call_push(void) {
    guest_va(1, 16, next_va);
    if (run_off) {
        ls_imm(lg2(tmode), 0, 0, 16, RSP, -run_off - tmode);
        addsub_i(1, 1, 0, RSP, RSP, run_off + tmode, 0);
        run_off = 0;
    } else
        ls_pre(lg2(tmode), 0, 16, RSP, -tmode);
}
static void indirect(int call) { // to JTARGET, through the jump cache
    if (high)
        movr(1, 17, JTARGET);
    else
        logic(1, 2, 0, 17, JTARGET, RCTX, LSL, 0);
    logic(1, 2, 0, T0, 17, 17, LSR, JC_SHIFT); // JC_IX
    ubfx(T0, T0, 0, 17);
    addsub(1, 0, 0, T0, RJC, T0, LSL, 4);
    e(0xa9400000u | T2 << 10 | T0 << 5 | T1); // ldp T1, T2, [T0]
    movr(1, 16, JTARGET);
    logic(1, 2, 0, T1, T1, 17, LSL, 0);
    Out *o = out(3, 0, 0);
    o->from[o->nfrom++] = p;
    cbz(1, 1, T1);
    set_user_base();
    e((call ? 0xd63f0000u : 0xd61f0000u) | T2 << 5); // the return address is the instruction after BLR
}
static void shadow_push(u32 **adr) { // x16 = the return address; *adr: ADR to patch
    *adr = p;
    e(0x10000000u | 17);
    e(0xa9bf0000u | 17 << 10 | RRS << 5 | 16); // stp x16, x17, [x29, #-16]!
}
static void patch_adr(u32 *adr, const u32 *to) {
    s64 d = (to - adr) * 4;
    *adr |= (d & 3) << 29 | (d >> 2 & 0x7ffff) << 5;
}

/* ---- SSE ---- */
enum { YL = 20, YH, YD, YE }; // a source's low and high half, the high half of the result, a spare
/* Without FEAT_AFP. A scalar result clears the rest of its register, so results go to VT2 first and only their lane goes on. x86
 * picks and signs NaNs differently, so a NaN goes to the interpreter, and so does a denormal while exactly one of FTZ and DAZ is
 * on (fp_kind 2): FPCR.FZ is both. It flushes a result that is tiny before rounding, x86 one that is tiny after it: they differ only
 * just below the smallest normal number, where a value that rounds up to it becomes 0 here. NZCV is the guest's, so nothing here sets it. T0, T1, VT3 and YL are free for this. */
static int fp_mixed(void) { return no_afp && fp_kind(cpu->mxcsr) == 2; }
static void slow_always(void) { slow_if(0, 0, ZR); }
static void denormal_slow(int r, int lg, int dbl) { // lg: the scalar's size, 4 for all elements
    if (lg < 4) { // twice the number without its sign, less 1: small for a denormal and the smallest normal
                     // number (a result that rounds to it may have to be flushed), not for a zero
        umov(lg, T0, r, 0);
        logic(dbl, 1, 0, T0, ZR, T0, LSL, 1);
        addi(dbl, T0, T0, -1);
        lsri(dbl, T0, T0, dbl ? 53 : 24);
        slow_if(dbl, 0, T0);
        return;
    }
    vshift(2, dbl ? 3 : 2, VT3, r, 1); // the same in each lane
    v3(N_CMEQ2D, YL, YL, YL);
    v3(0x4ea08400u | dbl << 22, VT3, VT3, YL); // ADD, of -1
    vshift(0, dbl ? 3 : 2, VT3, VT3, dbl ? 53 : 24);
    v2(N_MOVI0, YL, 0);
    v3(N_CMEQ2D & ~(dbl ? 0 : 1u << 22), VT3, VT3, YL);
    umov(3, T0, VT3, 0), umov(3, T1, VT3, 1);
    logic(1, 1, 0, T0, T0, T1, LSL, 0);
    slow_if(1, 1, T0);
}
static void nan_slow(int r, int lg, int dbl) {
    v3(dbl ? N_FCMEQ2D : N_FCMEQ4S, VT3, r, r);
    if (lg == 4)
        v2(0x6e31a800u, VT3, VT3), umov(0, T0, VT3, 0); // uminv b, v.16b
    else
        umov(lg, T0, VT3, 0);
    slow_if(lg == 3, 0, T0);
}
static void fp_put(int d, int lg) { // VT2 to d, or to its lowest element
    if (lg == 4)
        vmov(d, VT2);
    else
        ins(lg, d, 0, VT2, 0);
}
static void fp_arith(u32 op, int d, int a, int s, int lg, int dbl) { // a < 0: one operand
    if (fp_mixed()) {
        if (a >= 0)
            denormal_slow(a, lg, dbl);
        denormal_slow(s, lg, dbl);
    }
    if (a < 0)
        v2(op, VT2, s);
    else
        v3(op, VT2, a, s);
    nan_slow(VT2, lg, dbl);
    if (fp_mixed())
        denormal_slow(VT2, lg, dbl);
    fp_put(d, lg);
}
static void fp_minmax(int max, int d, int s, int lg, int dbl) { // the second operand unless the first is less (greater)
    if (fp_kind(cpu->mxcsr)) // DAZ: the result is a zero then
        denormal_slow(d, lg, dbl), denormal_slow(s, lg, dbl);
    v3(dbl ? N_FCMGT2D : N_FCMGT4S, VT2, max ? d : s, max ? s : d);
    v3(N_BSL16B, VT2, d, s);
    fp_put(d, lg);
}
static int srcx(int lg) { // the operand's register, loaded to VT0 if it is in memory
    if (!I->mem)
        return I->rm;
    ea(lg);
    mem_ls(lg, 1, 1, VT0);
    return VT0;
}
static void clear_pa(void) {
    movi(RPF, 1);
    movi(RAF, 1);
    pfbool = 1;
}
static void bit_permute(int sf, int s, int v, int extract) {
    movr(sf, T0, s);
    movi(T1, 0);
    movi(T2, 1);
    u32 *loop = p;
    addsub(sf, 1, 0, T3, ZR, T0, LSL, 0);
    logic(sf, 0, 0, T3, T3, T0, LSL, 0);
    logic(sf, 0, 0, T4, v, extract ? T3 : T2, LSL, 0);
    u32 *skip = p;
    cbz(sf, 0, T4);
    logic(sf, 1, 0, T1, T1, extract ? T2 : T3, LSL, 0);
    patch_br(skip, p);
    lsli(sf, T2, T2, 1);
    logic(sf, 2, 0, T0, T0, T3, LSL, 0);
    cbz(sf, 1, T0);
    patch_br(p-1, loop);
}
static void scalar_ext(void) {
    int op = I->opc, n = op == 0xdf0 ? 1 : I->osz, sf = n == 8, d = I->reg, v = I->sub;
    int s = op == 0xcf1 ? d : get_rm(n, T0);
    switch (op) {
    case 0xcf0: case 0xcf1:
        rev(sf, T1, s);
        if (n == 2) lsri(0, T1, T1, 16);
        if (op == 0xcf1) {
            ea(lg2(n));
            mem_ls(lg2(n), 0, 0, T1);
            return;
        }
        break;
    case 0xdf0: case 0xdf1:
        v3((u32[]){N_CRC32CB,N_CRC32CH,N_CRC32CW,N_CRC32CX}[lg2(n)], d, d, s);
        return;
    case 0xcb8:
        if (n == 2) ubfx(T0, s, 0, 16), s = T0;
        v2(sf ? N_FMOVDX : N_FMOVSW, VT0, s);
        v2(N_CNT8B, VT0, VT0);
        v2(N_ADDB, VT0, VT0);
        umov(0, T1, VT0, 0);
        nz_flags(4, T1);
        clear_pa();
        break;
    case 0xcbc: case 0xcbd:
        if (n == 2) ubfx(T0, s, 0, 16), s = T0;
        if (op == 0xcbc) {
            if (n == 2) logic_i(0, 1, T1, s, bitmask(65536, 0)), s = T1;
            rbit(sf, T1, s);
            clz(sf, T1, T1);
        } else {
            clz(sf, T1, s);
            if (n == 2) addi(0, T1, T1, -16);
        }
        addsub_i(0, 1, 1, ZR, T1, n*8, 0);
        cset(T2, EQ);
        nz_flags(4, T1);
        rmif(T2, 63, 2);
        clear_pa();
        break;
    case 0x13f0: extr(sf, d, s, s, I->imm & (n*8-1)); return;
    case 0x11f7: case 0x12f7: case 0x13f7:
        shiftv(sf, op == 0x11f7 ? LSL : op == 0x12f7 ? ASR : LSR, d, s, v);
        return;
    case 0x13f6:
        if (sf) {
            mulh(1, T1, RDX, s);
            madd(1, v, RDX, s, ZR);
        } else {
            mull(1, T1, RDX, s);
            movr(0, v, T1);
            lsri(1, T1, T1, 32);
        }
        break;
    case 0x12f5: case 0x13f5: bit_permute(sf, s, v, op == 0x12f5); break;
    case 0x10f2:
        logic(sf, 0, 1, T1, s, v, LSL, 0);
        nz_flags(n, T1);
        break;
    case 0x10f3:
        logic(sf, 3, 0, ZR, s, s, LSL, 0);
        cset(T2, (d & 7) == 3 ? NE : EQ);
        if ((d & 7) == 3) addsub(sf, 1, 0, T1, ZR, s, LSL, 0);
        else addi(sf, T1, s, -1);
        logic(sf, (d & 7) == 2 ? 2 : 0, 0, T1, s, T1, LSL, 0);
        nz_flags(n, T1);
        rmif(T2, 63, 2);
        d = v;
        break;
    case 0x10f5: case 0x10f7:
        ubfx(T2, v, 0, 8);
        addsub_i(0, 1, 1, ZR, T2, n*8, 0);
        if (op == 0x10f7) {
            shiftv(sf, LSR, T0, s, T2);
            csel(sf, T0, ZR, T0, CS);
            s = T0;
            ubfx(T2, v, 8, 8);
            addsub_i(0, 1, 1, ZR, T2, n*8, 0);
        }
        movi(T3, ~0ull);
        shiftv(sf, LSL, T3, T3, T2);
        csel(sf, T3, ZR, T3, CS);
        cset(T2, CS);
        logic(sf, 0, 1, T1, s, T3, LSL, 0);
        nz_flags(n, T1);
        if (op == 0x10f5) rmif(T2, 63, 2);
        break;
    }
    wrreg(d, n, T1);
}

static int extended(int op) {
    switch (op) {
    case 0x212: case 0x216: case 0x312: case 0x3f0:
    case 0x17c: case 0x17d: case 0x37c: case 0x37d: case 0x1d0: case 0x3d0: return 1;
    }
    return op >= 0x400;
}
static void mmstate(void) { // the x87 state after any MMX instruction: no register empty, TOP 0
    movi(T1, 65535);
    env_ls(0, 0, T1, offsetof(CPU, ftw));
    env_ls(1, 1, T1, offsetof(CPU, fsw));
    logic_i(0, 0, T1, T1, bitmask(~0x3800u, 0));
    env_ls(1, 0, T1, offsetof(CPU, fsw));
}
static void mmreg(int load, int r, int v) {
    addsub_i(1, 0, 0, T0, SPR, offsetof(CPU, st) + (r & 7)*sizeof(F80), 0);
    ls_imm(3, load, 1, v, T0, 0);
    if (!load) {
        movi(T1, 65535);
        ls_imm(1, 0, 0, T1, T0, 8);
        mmstate();
    }
}
static void ptest(int d, int s) {
    for (int j = 0; j < 2; j++) {
        v3(j ? N_BIC16B : N_AND16B, VT1, s, d);
        umov(3, T0, VT1, 0);
        umov(3, T1, VT1, 1);
        logic(1, 1, 0, T0, T0, T1, LSL, 0);
        logic(1, 3, 0, ZR, T0, T0, LSL, 0);
        cset(T2+j, EQ);
    }
    rmif(T2, 62, 13);
    rmif(T3, 63, 2);
    cinv = 0;
    clear_pa();
}
static void pmaddub(int d, int s) {
    v2(N_MASKFF, VT1, 0);
    v3(N_AND16B, VT2, d, VT1);
    vshift(2, 1, VT1, s, 8);
    vshift(1, 1, VT1, VT1, 8);
    v3(N_MUL8H, VT2, VT2, VT1);
    vshift(1, 1, VT1, s, 8);
    vshift(0, 1, d, d, 8);
    v3(N_MUL8H, d, d, VT1);
    v3(N_SQADD8H, d, d, VT2);
}
static _Thread_local int in_avx; // avx_op has checked the state
static void check_sse(int mm) {
    if (in_avx)
        return;
    env_ls(3, 1, T0, offsetof(CPU, cr0));
    ubfx(T0, T0, 2, 2);
    slow_if(0, 1, T0);
    if (!mm) {
        env_ls(3, 1, T0, offsetof(CPU, cr4));
        ubfx(T0, T0, 9, 1);
        slow_if(0, 0, T0);
    }
}
/* HADD, HSUB, ADDSUB, ROUND and DPP without FEAT_AFP; 0: another instruction. */
static int fp_ext(int op, int u, int d, int s, int lg) {
    int dbl = op == 0x17c || op == 0x17d || op == 0x1d0 || op == 0x909 || op == 0x90b || op == 0x941;
    switch (op) {
    case 0x17c: case 0x37c: case 0x17d: case 0x37d: case 0x1d0: case 0x3d0: case 0x908 ... 0x90b: case 0x940: case 0x941: break;
    default: return 0;
    }
    if (fp_mixed())
        slow_always();
    switch (op) {
    case 0x17c: case 0x37c: v3(dbl ? N_FADDP2D : N_FADDP4S, VT2, d, s); break;
    case 0x17d: case 0x37d:
        v3(dbl ? N_UZP12D : N_UZP14S, VT1, d, s);
        v3(dbl ? N_UZP22D : N_UZP24S, VT2, d, s);
        v3(dbl ? N_FSUB2D : N_FSUB4S, VT2, VT1, VT2);
        break;
    case 0x1d0: case 0x3d0:
        v3(dbl ? N_FSUB2D : N_FSUB4S, VT1, d, s);
        v3(dbl ? N_FADD2D : N_FADD4S, VT2, d, s);
        ins(dbl ? 3 : 2, VT2, 0, VT1, 0);
        if (!dbl)
            ins(2, VT2, 2, VT1, 2);
        break;
    case 0x940: case 0x941:
        v3(dbl ? N_FMUL2D : N_FMUL4S, VT2, d, s);
        for (int k = 0; k < (dbl ? 2 : 4); k++)
            if (!(u & 16 << k))
                insg(dbl ? 3 : 2, VT2, k, ZR);
        if (!dbl)
            v3(N_FADDP4S, VT2, VT2, VT2);
        v3(dbl ? N_FADDP2D : N_FADDP4S, VT2, VT2, VT2);
        nan_slow(VT2, 4, dbl);
        for (int k = 0; k < (dbl ? 2 : 4); k++)
            if (!(u >> k & 1))
                insg(dbl ? 3 : 2, VT2, k, ZR);
        fp_put(d, 4);
        return 1;
    default: return 0; // ROUND: a NaN keeps its sign, and the scalar forms already set only their lane
    }
    nan_slow(VT2, 4, dbl);
    fp_put(d, 4);
    return 1;
}
static void packed_ext(void) {
    int op = I->opc, u = I->imm, o = (u8)op, d = I->reg, s, w = !!(I->rex & 8);
    int mm = op >= 0x400 && !(op & 0x100) && !is_sha_opc(op), lg = mm ? 3 : 4;
    check_sse(mm);
    if (op >= 0x914 && op <= 0x917) {
        lg = o == 20 ? 0 : o == 21 ? 1 : 2 + (o == 22 && w);
        umov(lg, T0, d, u & (15 >> lg));
        if (I->mem) ea(lg), mem_ls(lg, 0, 0, T0);
        else movr(lg == 3, I->rm, T0);
        return;
    }
    if (op == 0x920 || op == 0x922) {
        lg = o == 32 ? 0 : 2+w;
        s = I->mem ? get_rm(1 << lg, T0) : I->rm;
        insg(lg, d, u & (15 >> lg), s);
        return;
    }
    if (op == 0x963) {
        vmov(VT1, srcx(4)); // unaligned memory is allowed
        vmov(VT0, d);
        movi(16, u);
        b_rt(vm_pcmpistri, 1);
        cinv = 1;
        clear_pa();
        return;
    }
    if (op == 0x312 || op == 0x90b) lg = 3;
    if (op == 0x90a || op == 0x921) lg = 2;
    if ((op & 0xfef) >= 0x520 && (op & 0xfef) <= 0x525)
        lg = (int[]){3,2,1,3,2,3}[o & 7];
    if (mm) {
        d = VT3;
        mmreg(1, I->reg, d);
        if (I->mem) s = srcx(3);
        else mmreg(1, I->rm, VT0), s = VT0;
        op |= 0x100;
    } else if (I->mem && lg == 4 && op != 0x3f0) {
        int ar = ea_reg();
        ubfx(T0, ar, 0, 4);
        slow_if(0, 1, T0);
        mem_ls(4, 1, 1, VT0);
        s = VT0;
    } else s = srcx(lg);
    if (no_afp && fp_ext(op, u, d, s, lg))
        return;
    switch (op) {
    case 0x212: case 0x216: v3(o == 18 ? N_TRN14S : N_TRN24S, d, s, s); break;
    case 0x312: v2(N_DUPD, d, s); break;
    case 0x3f0: case 0x52a: vmov(d, s); break;
    case 0x17c: case 0x37c: v3(op == 0x17c ? N_FADDP2D : N_FADDP4S, d, d, s); break;
    case 0x17d: case 0x37d:
        v3(op == 0x17d ? N_UZP12D : N_UZP14S, VT1, d, s);
        v3(op == 0x17d ? N_UZP22D : N_UZP24S, VT2, d, s);
        v3(op == 0x17d ? N_FSUB2D : N_FSUB4S, d, VT1, VT2);
        break;
    case 0x1d0: case 0x3d0:
        v3(op == 0x1d0 ? N_FSUB2D : N_FSUB4S, VT1, d, s);
        v3(op == 0x1d0 ? N_FADD2D : N_FADD4S, d, d, s);
        ins(op == 0x1d0 ? 3 : 2, d, 0, VT1, 0);
        if (op == 0x3d0) ins(2, d, 2, VT1, 2);
        break;
    case 0x500:
        v2(mm ? N_MASK87 : N_MASK8F, VT1, 0);
        v3(N_AND16B, VT1, s, VT1);
        v3(N_TBL, d, d, VT1);
        break;
    case 0x501 ... 0x503: case 0x505 ... 0x507: {
        int dw = (o & 3) == 2;
        if (mm) ins(3, d, 1, s, 0), s = d;
        if (o < 3) v3(dw ? N_ADDP4S : N_ADDP8H, d, d, s);
        else {
            v3(dw ? N_UZP14S : N_UZP18H, VT1, d, s);
            v3(dw ? N_UZP24S : N_UZP28H, VT2, d, s);
            v3(o == 3 ? N_SQADD8H : o == 7 ? N_SQSUB8H : dw ? N_SUB4S : N_SUB8H, d, VT1, VT2);
        }
        break;
    }
    case 0x504: pmaddub(d, s); break;
    case 0x508 ... 0x50a:
        lg = o-8;
        vshift(1, lg, VT1, s, 8 << lg);
        v2((u32[]){N_NEG16B,N_NEG8H,N_NEG4S}[lg], VT2, d);
        v3(N_BSL16B, VT1, VT2, d);
        v2((u32[]){N_CMEQ016B,N_CMEQ08H,N_CMEQ04S}[lg], VT2, s);
        v3(N_BIC16B, d, VT1, VT2);
        break;
    case 0x50b:
        v3(N_SMULL4S, VT1, d, s);
        v3(N_SMULL24S, VT2, d, s);
        v2(N_RSHRN, d, VT1); // not saturating: (-32768)*(-32768) rounds to 32768, which wraps to -32768
        v2(N_RSHRN2, d, VT2);
        break;
    case 0x51c ... 0x51e: v2((u32[]){N_ABS16B,N_ABS8H,N_ABS4S}[o-28], d, s); break;
    case 0x510: case 0x514: case 0x515:
        lg = o == 16 ? 0 : o == 20 ? 2 : 3;
        vshift(1, lg, VT1, 0, 8 << lg);
        v3(N_BIT16B, d, s, VT1);
        break;
    case 0x517: ptest(d, s); break;
    case 0x520 ... 0x525: case 0x530 ... 0x535: {
        static const u32 ext[2][3] = {{N_SXTL8H,N_SXTL4S,N_SXTL2D},{N_UXTL8H,N_UXTL4S,N_UXTL2D}};
        int start = o % 8 < 3 ? 0 : (o & 7) < 5 ? 1 : 2;
        for (int k = 0; k < 4-lg; k++) v2(ext[o >= 48][start+k], d, s), s = d;
        break;
    }
    case 0x528:
        v2(N_XTN2S, VT1, d);
        v2(N_XTN2S, VT2, s);
        v3(N_SMULL2D, d, VT1, VT2);
        break;
    case 0x529: v3(N_CMEQ2D, d, d, s); break;
    case 0x52b:
        v2(N_SQXTUN4H, VT1, d);
        v2(N_SQXTUN28H, VT1, s);
        vmov(d, VT1);
        break;
    case 0x537 ... 0x540:
        v3((u32[]){N_CMGT2D,N_SMIN16B,N_SMIN4S,N_UMIN8H,N_UMIN4S,N_SMAX16B,N_SMAX4S,N_UMAX8H,N_UMAX4S,N_MUL4S}[o-55], d, d, s);
        break;
    case 0x541:
        v2(N_UMINH, VT1, s);
        v2(N_DUPH, VT2, VT1);
        v3(N_CMEQ8H, VT2, VT2, s);
        v2(N_SHRN, VT2, VT2);
        umov(3, T0, VT2, 0);
        rbit(1, T0, T0);
        clz(1, T0, T0);
        lsri(0, T0, T0, 3);
        insg(1, VT1, 1, T0);
        vmov(d, VT1);
        break;
    case 0x908 ... 0x90b: {
        static const u32 round[5][2] = {{N_FRINTN4S,N_FRINTN2D},{N_FRINTM4S,N_FRINTM2D},{N_FRINTP4S,N_FRINTP2D},
                                       {N_FRINTZ4S,N_FRINTZ2D},{N_FRINTI4S,N_FRINTI2D}};
        v2(round[u & 4 ? 4 : u & 3][o & 1], o & 2 ? VT1 : d, s);
        if (o & 2) ins(lg, d, 0, VT1, 0);
        break;
    }
    case 0x90c ... 0x90e:
        lg = o == 12 ? 2 : o == 13 ? 3 : 1;
        for (int k = 0; k < 16 >> lg; k++) if (u >> k & 1) ins(lg, d, k, s, k);
        break;
    case 0x90f:
        if (mm) ins(3, s, 1, d, 0);
        v2(N_MOVI0, VT1, 0);
        if (u >= (mm ? 16 : 32)) vmov(d, VT1);
        else v3(N_EXT16B | (u & 15) << 11, d, u < 16 ? s : d, mm || u >= 16 ? VT1 : d);
        break;
    case 0x921:
        ins(2, d, u >> 4 & 3, s, I->mem ? 0 : u >> 6);
        for (int k = 0; k < 4; k++) if (u >> k & 1) insg(2, d, k, ZR);
        break;
    case 0x940: case 0x941:
        lg = 2 + (o & 1);
        v3(lg == 2 ? N_FMUL4S : N_FMUL2D, d, d, s);
        for (int k = 0; k < 16 >> lg; k++) if (!(u & (16 << k))) insg(lg, d, k, ZR);
        if (lg == 2) v3(N_FADDP4S, d, d, d);
        v3(lg == 2 ? N_FADDP4S : N_FADDP2D, d, d, d);
        for (int k = 0; k < 16 >> lg; k++) if (!(u >> k & 1)) insg(lg, d, k, ZR);
        break;
    case 0x5db: v2(N_AESIMC, d, s); break;
    case 0x5dc ... 0x5df: // ARM's round starts with the XOR of the key, x86's ends with it: a zero key first, then the real one
        if (s == d) vmov(VT2, s), s = VT2;
        v2(N_MOVI0, VT1, 0);
        v2(o & 2 ? N_AESD : N_AESE, d, VT1);
        if (!(o & 1)) v2(o & 2 ? N_AESIMC : N_AESMC, d, d);
        v3(N_EOR16B, d, d, s);
        break;
    case 0x944:
        if ((u & 1) == (u >> 4 & 1)) v3(u & 1 ? N_PMULL2 : N_PMULL, d, d, s);
        else {
            v2(N_DUPD1, VT1, u & 1 ? d : s);
            v3(N_PMULL, d, u & 1 ? VT1 : d, u & 1 ? s : VT1);
        }
        break;
    case 0x9df: // four equal columns, which ARM's shift of the rows leaves as they are
        v2(N_MOVI0, VT3, 0);
        v2(N_DUPS | 1 << 19, VT1, s);
        v2(N_DUPS | 3 << 19, VT2, s);
        movi(T2, u & 255);
        for (int k = 0; k < 2; k++) {
            v2(N_AESE, VT1 + k, VT3);
            umov(2, T0, VT1 + k, 0);
            insg(2, d, k * 2, T0);
            extr(0, T0, T0, T0, 8);
            logic(0, 2, 0, T0, T0, T2, LSL, 0);
            insg(2, d, k * 2 + 1, T0);
        }
        break;
    case 0x4c8: // SHA1NEXTE
        v3(N_EXT16B | 12 << 11, VT1, d, d);
        v2(N_SHA1H, VT1, VT1);
        v3(N_EXT16B | 4 << 11, VT1, VT1, VT1);
        v3(N_ADD4S, d, s, VT1);
        break;
    case 0x4c9: // SHA1MSG1
        v3(N_EXT16B | 8 << 11, VT1, s, d);
        v3(N_EOR16B, d, d, VT1);
        break;
    case 0x4ca: // SHA1MSG2
        v2(N_REV644S, VT1, d);
        v3(N_EXT16B | 8 << 11, VT1, VT1, VT1);
        if (s == d) v2(N_SHA1SU1, VT1, VT1);
        else {
            v2(N_REV644S, VT2, s);
            v3(N_EXT16B | 8 << 11, VT2, VT2, VT2);
            v2(N_SHA1SU1, VT1, VT2);
        }
        v2(N_REV644S, d, VT1);
        v3(N_EXT16B | 8 << 11, d, d, d);
        break;
    case 0x4cb: // SHA256RNDS2: ARM's 4-round SHA256H/H2 leaves round-2's A2,B2,E2,F2 in the upper halves
        v2(N_REV644S, VT1, s);
        v2(N_REV644S, VT2, d);
        v3(N_ZIP12D, VT3, VT1, VT2);
        v3(N_ZIP22D, VT1, VT1, VT2);
        vmov(VT2, VT1);
        v3(N_SHA256H, VT1, VT3, 0);
        v3(N_SHA256H2, VT3, VT2, 0);
        v3(N_ZIP22D, d, VT3, VT1);
        v2(N_REV644S, d, d);
        break;
    case 0x4cc: // SHA256MSG1
        v2(N_SHA256SU0, d, s);
        break;
    case 0x4cd: // SHA256MSG2
        v2(N_MOVI0, VT1, 0);
        v3(N_ZIP22D, VT2, VT1, s);
        v3(N_SHA256SU1, d, VT1, VT2);
        break;
    case 0x8cc: { // SHA1RNDS4
        static const u32 k1[4] = {0x5a827999u, 0x6ed9eba1u, 0x8f1bbcdcu, 0xca62c1d6u};
        static const u32 op1[4] = {N_SHA1C, N_SHA1P, N_SHA1M, N_SHA1P};
        v2(N_REV644S, VT1, d);
        v3(N_EXT16B | 8 << 11, VT1, VT1, VT1);
        if (s == d) vmov(VT2, VT1);
        else {
            v2(N_REV644S, VT2, s);
            v3(N_EXT16B | 8 << 11, VT2, VT2, VT2);
        }
        movi(T0, k1[u & 3]);
        v2(N_DUP4SW, VT3, T0);
        v3(N_ADD4S, VT2, VT2, VT3);
        v2(N_MOVI0, VT3, 0);
        v3(op1[u & 3], VT1, VT3, VT2);
        v2(N_REV644S, d, VT1);
        v3(N_EXT16B | 8 << 11, d, d, d);
        break;
    }
    case 0x942:
        for (int k = 0; k < 4; k++) {
            v3(N_EXT16B | ((u&4)+k) << 11, VT1, d, d);
            v2(N_DUPB | ((u&3)*4+k) << 17, VT2, s);
            v3(k ? N_UABAL : N_UABDL, VT3, VT1, VT2);
        }
        vmov(d, VT3);
        break;
    }
    if (mm) mmreg(0, I->reg, d);
}
static const struct {
    u16 opc;
    u8 swap;
    u32 op;
} simple[] = {
    {0x014, 0, N_ZIP14S}, {0x015, 0, N_ZIP24S}, {0x114, 0, N_ZIP12D}, {0x115, 0, N_ZIP22D},
    {0x054, 0, N_AND16B}, {0x154, 0, N_AND16B}, {0x1db, 0, N_AND16B}, {0x055, 1, N_BIC16B}, {0x155, 1, N_BIC16B}, {0x1df, 1, N_BIC16B},
    {0x056, 0, N_ORR16B}, {0x156, 0, N_ORR16B}, {0x1eb, 0, N_ORR16B}, {0x057, 0, N_EOR16B}, {0x157, 0, N_EOR16B}, {0x1ef, 0, N_EOR16B},
    {0x058, 0, N_FADD4S}, {0x158, 0, N_FADD2D}, {0x059, 0, N_FMUL4S}, {0x159, 0, N_FMUL2D}, {0x05c, 0, N_FSUB4S}, {0x15c, 0, N_FSUB2D},
    {0x05d, 0, N_FMIN4S}, {0x15d, 0, N_FMIN2D}, {0x05e, 0, N_FDIV4S}, {0x15e, 0, N_FDIV2D}, {0x05f, 0, N_FMAX4S}, {0x15f, 0, N_FMAX2D},
    {0x160, 0, N_ZIP116B}, {0x161, 0, N_ZIP18H}, {0x162, 0, N_ZIP14S}, {0x16c, 0, N_ZIP12D}, {0x168, 0, N_ZIP216B}, {0x169, 0, N_ZIP28H}, {0x16a, 0, N_ZIP24S}, {0x16d, 0, N_ZIP22D},
    {0x164, 0, N_CMGT16B}, {0x165, 0, N_CMGT8H}, {0x166, 0, N_CMGT4S}, {0x174, 0, N_CMEQ16B}, {0x175, 0, N_CMEQ8H}, {0x176, 0, N_CMEQ4S},
    {0x1d4, 0, N_ADD2D}, {0x1fb, 0, N_SUB2D}, {0x1fc, 0, N_ADD16B}, {0x1fd, 0, N_ADD8H}, {0x1fe, 0, N_ADD4S}, {0x1f8, 0, N_SUB16B}, {0x1f9, 0, N_SUB8H}, {0x1fa, 0, N_SUB4S},
    {0x1d5, 0, N_MUL8H}, {0x1d8, 0, N_UQSUB16B}, {0x1d9, 0, N_UQSUB8H}, {0x1dc, 0, N_UQADD16B}, {0x1dd, 0, N_UQADD8H}, {0x1e8, 0, N_SQSUB16B}, {0x1e9, 0, N_SQSUB8H},
    {0x1ec, 0, N_SQADD16B}, {0x1ed, 0, N_SQADD8H}, {0x1da, 0, N_UMIN16B}, {0x1de, 0, N_UMAX16B}, {0x1ea, 0, N_SMIN8H}, {0x1ee, 0, N_SMAX8H}, {0x1e0, 0, N_URHADD16B}, {0x1e3, 0, N_URHADD8H},
};
static u8 simple_ix[0x400];
static int shift_reg(int o) { return (o >= 0xd1 && o <= 0xd3) || o == 0xe1 || o == 0xe2 || (o >= 0xf1 && o <= 0xf3); }
static int mmx_ok(const Insn *i) { // MMX forms: on the low halves of vector registers
    int o = i->opc & 0xff;
    if (simple_ix[0x100 | o] && o != 0xd4 && o != 0xfb && o >= 0x60) // paddq, psubq: SSE2 on MMX registers too, but rare
        return 1;
    switch (o) {
    case 0x68: case 0x69: case 0x6a: case 0x63: case 0x67: case 0x6b: case 0x6e: case 0x7e: case 0x6f: case 0x70:
    case 0xe4: case 0xe5: case 0xf5: case 0xf6: case 0xc4: case 0x77: return 1;
    case 0x7f: return 1;
    case 0xe7: return i->mem;
    case 0xc5: return !i->mem;
    case 0x71: case 0x72: return !i->mem && ((i->reg & 7) == 2 || (i->reg & 7) == 4 || (i->reg & 7) == 6);
    case 0x73: return !i->mem && ((i->reg & 7) == 2 || (i->reg & 7) == 6);
    }
    return shift_reg(o);
}
static int sse_ok(const Insn *i) {
    if (i->opc < 0x100 && mmx_ok(i))
        return 1;
    if (i->opc < 0xc00 && cpu->cr0 & 12) // EM, TS (part of block_env): the interpreter raises the exception
        return 0;
    if (i->opc >> 8 == 1 && shift_reg(i->opc & 0xff))
        return 1;
    if (extended(i->opc)) return (i->opc < 0x960 || i->opc >= 0x963) && (i->opc != 0x3f0 || i->mem) && (!is_sha_opc(i->opc) || interp_sha);
    int o = i->opc & 0xff, px = i->opc >> 8;
    if (simple_ix[i->opc])
        return 1;
    switch (o) {
    case 0x10: case 0x11: case 0x51: case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0x5a: case 0xc2: return 1;
    case 0x52: case 0x53: return px == 0 || px == 2;
    case 0x28: case 0x29: case 0x2e: case 0x2f: return px < 2;
    case 0x2b: return px < 2 && i->mem;
    case 0x12: case 0x16: return px == 1 ? i->mem : px == 0;
    case 0x13: case 0x17: return px < 2 && i->mem;
    case 0x2a: return 1;
    case 0x2c: case 0x2d: return px != 1 || !i->mem; // from memory it needs 16-byte alignment
    case 0x50: return px < 2 && !i->mem;
    case 0x5b: return px < 3;
    case 0xe6: return px != 0;
    case 0xd6: return px == 1 || (px > 1 && !i->mem); // MOVQ; MOVQ2DQ and MOVDQ2Q
    case 0x6e: case 0xf4: case 0xf5: case 0xf6: case 0xe4: case 0xe5: case 0x63: case 0x67: case 0x6b: case 0xc4: return px == 1;
    case 0xd7: case 0xc5: return px == 1 && !i->mem;
    case 0xe7: return px == 1 && i->mem;
    case 0x6f: case 0x7e: case 0x7f: return px == 1 || px == 2;
    case 0x70: return px != 0;
    case 0xc6: return px < 2;
    case 0x71: case 0x72: return px == 1 && !i->mem && ((i->reg & 7) == 2 || (i->reg & 7) == 4 || (i->reg & 7) == 6);
    case 0x73: return px == 1 && !i->mem && ((i->reg & 7) == 2 || (i->reg & 7) == 3 || (i->reg & 7) == 6 || (i->reg & 7) == 7);
    }
    return 0;
}
static void shuf4(int d, int a, int b, int imm) { // lanes 0 and 1 from a, 2 and 3 from b; d is neither
    int l0 = imm & 3, l1 = imm >> 2 & 3, l2 = imm >> 4 & 3, l3 = imm >> 6 & 3;
    e((N_DUPS & ~0x1f0000u) | (u32)(l0 << 3 | 4) << 16 | a << 5 | d);
    if (l1 != l0)
        ins(2, d, 1, a, l1);
    if (a != b || l2 != l0)
        ins(2, d, 2, b, l2);
    if (a != b || l3 != l0)
        ins(2, d, 3, b, l3);
}
static void shift_by(int d, int s, int o) { // PSRL, PSRA, PSLL by a count in s's low quadword
    int lg = o & 3, w = 8 << lg, right = o < 0xf0;
    umov(3, T0, s, 0);
    lsri(1, T1, T0, 3 + lg); // at most the width (all bits out, or all copies of the sign), without touching the flags
    clz(1, T1, T1);
    lsri(1, T1, T1, 6);              // 1: below the width
    addsub_i(1, 1, 0, T1, T1, 1, 0); // 0, or all ones
    logic(1, 0, 1, T0, T0, T1, LSL, 0);
    movi(T2, w);
    logic(1, 0, 0, T2, T2, T1, LSL, 0);
    logic(1, 1, 0, T0, T0, T2, LSL, 0);
    if (right)
        addsub(1, 1, 0, T0, 31, T0, LSL, 0);
    e(0x4e010c00u | T0 << 5 | VT1); // DUP: each byte, so each lane's lowest
    e((o >> 4 == 0xe ? 0x4e204400u : 0x6e204400u) | (u32)lg << 22 | VT1 << 16 | d << 5 | d); // SSHL, USHL
}
static void sse(void);
static void mmx_op(void) {
    int o = I->opc & 0xff, W = I->rex >> 3 & 1, r = I->reg & 7, m = I->rm & 7;
    env_ls(3, 1, T0, offsetof(CPU, cr0)); // EM, TS: the interpreter raises the exception
    ubfx(T0, T0, 2, 2);
    slow_if(0, 1, T0);
    if (o == 0x77) { // EMMS
        env_ls(0, 0, ZR, offsetof(CPU, ftw));
        return;
    }
    int src = 0;
    if (o != 0x6e && o != 0x7e && o != 0x7f && o != 0xe7 && o != 0xc4 && !(o >= 0x71 && o <= 0x73)) {
        if (I->mem)
            ea(3), mem_ls(3, 1, 1, VT0);
        else
            mmreg(1, m, VT0);
        src = 1;
    }
    switch (o) {
    case 0x6e:
        v2(W ? N_FMOVDX : N_FMOVSW, VT3, get_rm(W ? 8 : 4, T0));
        break;
    case 0x7e:
        mmreg(1, r, VT3);
        if (I->mem)
            ea(W ? 3 : 2), mem_ls(W ? 3 : 2, 0, 1, VT3);
        else
            v2(W ? N_FMOVXD : N_FMOVWS, I->rm, VT3);
        mmstate(); // the register itself is only read
        return;
    case 0x7f: case 0xe7:
        mmreg(1, r, VT3);
        if (I->mem)
            ea(3), mem_ls(3, 0, 1, VT3), mmstate();
        else
            mmreg(0, m, VT3);
        return;
    case 0x6f:
        vmov(VT3, VT0);
        break;
    case 0x70:
        vmov(VT3, VT0);
        for (int k = 0; k < 4; k++)
            if ((I->imm >> k * 2 & 3) != k)
                ins(1, VT3, k, VT0, I->imm >> k * 2 & 3);
        break;
    case 0xc5:
        umov(1, I->reg, VT0, I->imm & 3);
        mmstate(); // the register itself is only read
        return;
    case 0x71: case 0x72: case 0x73: {
        Insn c = *I;
        const Insn *was = I;
        mmreg(1, m, VT3);
        c.opc |= 0x100, c.rm = VT3;
        I = &c, sse(), I = was;
        mmreg(0, m, VT3);
        return;
    }
    default:
        mmreg(1, r, VT3);
        if (o == 0xc4) {
            insg(1, VT3, I->imm & 3, get_rm(I->mem ? 2 : 4, T0));
            break;
        }
        if (o == 0x63 || o == 0x67 || o == 0x6b) { // both halves into one register, then narrow it
            ins(3, VT3, 1, VT0, 0);
            v2(o == 0x63 ? N_SQXTN8B : o == 0x67 ? N_SQXTUN8B : N_SQXTN4H, VT3, VT3);
            break;
        }
        if (o >= 0x68 && o <= 0x6a) { // the high halves of 64 bits
            e(N_EXT16B | 4 << 11 | VT3 << 16 | VT3 << 5 | VT1);
            e(N_EXT16B | 4 << 11 | VT0 << 16 | VT0 << 5 | VT2);
            v3(o == 0x68 ? N_ZIP116B : o == 0x69 ? N_ZIP18H : N_ZIP14S, VT3, VT1, VT2);
            break;
        }
        if (shift_reg(o)) {
            shift_by(VT3, VT0, o);
            break;
        }
        Insn c = *I;
        const Insn *was = I;
        c.opc |= 0x100, c.reg = VT3, c.rm = VT0, c.mem = 0;
        I = &c, sse(), I = was;
    }
    (void)src;
    mmreg(0, r, VT3);
}
static int sse_mid(int o, int px, int d, int W, int scalar, int slg) {
    int s, dbl = px & 1;
    switch (o) {
    case 0x12:
    case 0x16:
        if (!I->mem)
            ins(3, d, o == 0x16, I->rm, o == 0x12);
        else {
            ea(3);
            mem_ls(3, 1, 1, VT0);
            ins(3, d, o == 0x16, VT0, 0);
        }
        return 1;
    case 0x13:
        ea(3);
        mem_ls(3, 0, 1, d);
        return 1;
    case 0x17:
        ea(3);
        ins(3, VT0, 0, d, 1);
        mem_ls(3, 0, 1, VT0);
        return 1;
    case 0x2a:
        s = get_rm(W ? 8 : 4, T0);
        v2(px == 3 ? (W ? N_SCVTFDX : N_SCVTFDW) : (W ? N_SCVTFSX : N_SCVTFSW), no_afp ? VT2 : d, s);
        if (no_afp)
            fp_put(d, slg);
        return 1;
    case 0x2c:
    case 0x2d: { // FRINT32/64 return the most negative integer when the value does not fit, as x86 does
        static const u32 r[2][2][2] = {{{N_F32XS, N_F32ZS}, {N_F64XS, N_F64ZS}}, {{N_F32XD, N_F32ZD}, {N_F64XD, N_F64ZD}}};
        s = srcx(slg);
        if (fp_mixed())
            denormal_slow(s, slg, dbl);
        v2(r[px == 3][W][o == 0x2c], VT1, s);
        v2(px == 3 ? (W ? N_FCVTZSXD : N_FCVTZSWD) : (W ? N_FCVTZSXS : N_FCVTZSWS), d, VT1);
        return 1;
    }
    case 0x2e:
    case 0x2f:
        s = srcx(px ? 3 : 2);
        if (!live)
            return 1;
        if (fp_mixed())
            denormal_slow(d, px ? 3 : 2, dbl), denormal_slow(s, px ? 3 : 2, dbl);
        e((px ? N_FCMPD : N_FCMPS) | s << 16 | d << 5);
        if (live & (FP | FA)) {
            cset(RPF, VC);
            if (live & FA)
                movr(0, RAF, RPF);
            pfbool = 1;
        }
        e(N_AXFLAG);
        cinv = 1;
        return 1;
    case 0x50:
        s = I->rm;
        if (px) {
            umov(3, T0, s, 0);
            umov(3, T1, s, 1);
            lsri(1, T0, T0, 63);
            lsri(1, T1, T1, 63);
            addsub(0, 0, 0, d, T0, T1, LSL, 1);
        } else {
            vshift(0, 2, VT0, s, 31);
            v3(N_USHL4S, VT0, VT0, VK4);
            v2(N_ADDV4S, VT0, VT0);
            v2(N_FMOVWS, d, VT0);
        }
        return 1;
    case 0xd7:
        v2(N_CMLT016B, VT0, I->rm);
        v3(N_AND16B, VT0, VT0, VKB);
        for (int k = 0; k < 3; k++)
            v3(N_ADDP16B, VT0, VT0, VT0);
        umov(1, d, VT0, 0);
        return 1;
    case 0x52:
    case 0x53: {
        check_sse(0);
        if (!scalar && I->mem) {
            int ar = ea_reg();
            ubfx(T0, ar, 0, 4);
            slow_if(0, 1, T0);
            mem_ls(4, 1, 1, VT0);
            s = VT0;
        } else
            s = srcx(scalar ? 2 : 4);
        // sqrt then divide, like fopf: one rounding each, under the guest FPCR
        // (MXCSR rounding, FTZ and DAZ included).
        if (fp_mixed())
            denormal_slow(s, scalar ? 2 : 4, 0);
        if (o == 0x52)
            v2(scalar ? N_FSQRTS : N_FSQRT4S, VT0, s), s = VT0;
        e(N_FMOV14S | VT1);
        if (no_afp) {
            v3(scalar ? N_FDIVS : N_FDIV4S, VT2, VT1, s);
            nan_slow(VT2, scalar ? 2 : 4, 0);
            if (fp_mixed())
                denormal_slow(VT2, scalar ? 2 : 4, 0);
            fp_put(d, scalar ? 2 : 4);
            return 1;
        }
        v3(scalar ? N_FDIVS : N_FDIV4S, scalar ? VT2 : d, VT1, s);
        if (scalar)
            ins(2, d, 0, VT2, 0);
        return 1;
    }
    case 0x51: {
        static const u32 r[4] = {N_FSQRT4S, N_FSQRT2D, N_FSQRTS, N_FSQRTD};
        s = srcx(scalar ? slg : 4);
        if (no_afp) {
            fp_arith(r[px], d, -1, s, scalar ? slg : 4, dbl);
            return 1;
        }
        v2(r[px], d, s);
        return 1;
    }
    case 0x58:
    case 0x59:
    case 0x5c:
    case 0x5d:
    case 0x5e:
    case 0x5f: {
        static const u32 r[2][8] = {{N_FADDS, N_FMULS, 0, 0, N_FSUBS, N_FMINS, N_FDIVS, N_FMAXS}, {N_FADDD, N_FMULD, 0, 0, N_FSUBD, N_FMIND, N_FDIVD, N_FMAXD}};
        s = srcx(slg);
        if (no_afp) {
            if (o == 0x5d || o == 0x5f)
                fp_minmax(o == 0x5f, d, s, slg, dbl);
            else
                fp_arith(r[px == 3][o - 0x58], d, d, s, slg, dbl);
            return 1;
        }
        v3(r[px == 3][o - 0x58], d, d, s);
        return 1;
    }
    case 0x5a:
        s = srcx(px == 0 ? 3 : px == 1 ? 4 : slg);
        if (no_afp) {
            if (fp_mixed())
                slow_always();
            v2(px == 0 ? N_FCVTL2D : px == 1 ? N_FCVTN2S : px == 2 ? N_FCVTSD : N_FCVTDS, VT2, s);
            fp_put(d, scalar ? 5 - slg : 4);
            return 1;
        }
        v2(px == 0 ? N_FCVTL2D : px == 1 ? N_FCVTN2S : px == 2 ? N_FCVTSD : N_FCVTDS, d, s);
        return 1;
    case 0x5b:
        s = srcx(4);
        if (px && fp_mixed())
            denormal_slow(s, 4, 0);
        if (px)
            v2(px == 2 ? N_F32Z4S : N_F32X4S, VT1, s), v2(N_FCVTZS4S, d, VT1);
        else
            v2(N_SCVTF4S, d, s);
        return 1;
    case 0xe6:
        s = srcx(px == 2 ? 3 : 4);
        if (px == 2)
            v2(N_SXTL2D, d, s), v2(N_SCVTF2D, d, d);
        else {
            if (fp_mixed())
                denormal_slow(s, 4, 1);
            v2(px == 1 ? N_F32Z2D : N_F32X2D, VT1, s);
            v2(N_FCVTZS2D, VT1, VT1);
            v2(N_XTN2S, d, VT1);
        }
        return 1;
    default: return 0;
    }
    return 1;
}

static int sse_late(int o, int px, int d, int W, int dbl, int scalar, int slg) {
    int s;
    switch (o) {
    case 0xc2: {
        int k = I->imm & 3, inv = I->imm >> 2 & 1, t = scalar ? VT1 : d;
        s = srcx(scalar ? slg : 4);
        if (fp_mixed())
            denormal_slow(d, scalar ? slg : 4, dbl), denormal_slow(s, scalar ? slg : 4, dbl);
        u32 eq = dbl ? N_FCMEQ2D : N_FCMEQ4S, gt = dbl ? N_FCMGT2D : N_FCMGT4S, ge = dbl ? N_FCMGE2D : N_FCMGE4S;
        if (k == 3) {
            v3(eq, VT2, d, d);
            v3(eq, VT3, s, s);
            v3(N_AND16B, t, VT2, VT3);
            inv ^= 1;
        } else if (k == 0)
            v3(eq, t, d, s);
        else
            v3(k == 1 ? gt : ge, t, s, d);
        if (inv)
            v2(N_NOT16B, t, t);
        if (scalar)
            ins(slg, d, 0, t, 0);
        return 1;
    }
    case 0x6e:
        s = get_rm(W ? 8 : 4, T0);
        v2(W ? N_FMOVDX : N_FMOVSW, d, s);
        return 1;
    case 0x7e:
        if (px == 2) {
            if (I->mem)
                ea(3), mem_ls(3, 1, 1, d);
            else
                v3(N_ORR16B & ~(1u << 30), d, I->rm, I->rm);
            return 1;
        }
        if (I->mem)
            ea(W ? 3 : 2), mem_ls(W ? 3 : 2, 0, 1, d);
        else
            v2(W ? N_FMOVXD : N_FMOVWS, I->rm, d);
        return 1;
    case 0xd6:
        if (px == 2) { // MOVQ2DQ: the load clears the upper half
            mmreg(1, I->rm, d);
            mmstate(); // the register itself is only read
        } else if (px == 3) // MOVDQ2Q
            mmreg(0, I->reg, I->rm);
        else if (I->mem)
            ea(3), mem_ls(3, 0, 1, d);
        else
            v3(N_ORR16B & ~(1u << 30), I->rm, d, d);
        return 1;
    case 0x70:
        s = srcx(4);
        if (px == 1) {
            if (I->imm == 0xe4)
                vmov(d, s);
            else if (I->imm == 0x4e)
                e((N_EXT16B | 8 << 11) | s << 16 | s << 5 | d);
            else if (I->imm == 0xb1)
                v2(N_REV644S, d, s);
            else if (I->imm == 0x44)
                v2(N_DUPD, d, s);
            else if (I->imm == 0xee)
                v3(N_ZIP22D, d, s, s);
            else {
                shuf4(VT1, s, s, I->imm);
                vmov(d, VT1);
            }
        } else {
            int b = px == 2 ? 4 : 0;
            vmov(VT1, s);
            for (int k = 0; k < 4; k++)
                if ((I->imm >> k * 2 & 3) != k)
                    ins(1, VT1, b + k, s, b + (I->imm >> k * 2 & 3));
            vmov(d, VT1);
        }
        return 1;
    case 0xc6:
        s = srcx(4);
        if (px) {
            ins(3, VT1, 0, d, I->imm & 1);
            ins(3, VT1, 1, s, I->imm >> 1 & 1);
        } else
            shuf4(VT1, d, s, I->imm);
        vmov(d, VT1);
        return 1;
    case 0x71:
    case 0x72:
    case 0x73: {
        int g = I->reg & 7, lg = o - 0x70, n = I->imm, w = 8 << lg;
        s = I->rm;
        if (g == 3 || g == 7) {
            if (n > 15) {
                v2(N_MOVI0, s, 0);
                return 1;
            }
            if (!n)
                return 1;
            v2(N_MOVI0, VT0, 0);
            if (g == 3)
                e(N_EXT16B | (u32)n << 11 | VT0 << 16 | s << 5 | s);
            else
                e(N_EXT16B | (u32)(16 - n) << 11 | s << 16 | VT0 << 5 | s);
            return 1;
        }
        if (g == 4)
            n = n > w - 1 ? w - 1 : n;
        if (n > w - 1)
            v2(N_MOVI0, s, 0);
        else if (n)
            vshift(g == 2 ? 0 : g == 4 ? 1 : 2, lg, s, s, n);
        return 1;
    }
    case 0xf4:
        s = srcx(4);
        v2(N_XTN2S, VT1, d);
        v2(N_XTN2S, VT2, s);
        v3(N_UMULL2D, d, VT1, VT2);
        return 1;
    case 0xe4:
    case 0xe5:
        s = srcx(4);
        v3(o == 0xe5 ? N_SMULL4S : N_UMULL4S, VT1, d, s);
        v3(o == 0xe5 ? N_SMULL24S : N_UMULL24S, VT2, d, s);
        v3(N_UZP28H, d, VT1, VT2);
        return 1;
    case 0xf5:
        s = srcx(4);
        v3(N_SMULL4S, VT1, d, s);
        v3(N_SMULL24S, VT2, d, s);
        v3(N_ADDP4S, d, VT1, VT2);
        return 1;
    case 0xf6:
        s = srcx(4);
        v3(N_UABD16B, VT1, d, s);
        v2(N_UADDLP16B, VT1, VT1);
        v2(N_UADDLP8H, VT1, VT1);
        v2(N_UADDLP4S, d, VT1);
        return 1;
    case 0x63:
    case 0x67:
    case 0x6b:
        s = srcx(4);
        v2(o == 0x63 ? N_SQXTN8B : o == 0x67 ? N_SQXTUN8B : N_SQXTN4H, VT1, d);
        v2(o == 0x63 ? N_SQXTN216B : o == 0x67 ? N_SQXTUN216B : N_SQXTN28H, VT1, s);
        vmov(d, VT1);
        return 1;
    case 0xc4:
        s = get_rm(I->mem ? 2 : 4, T0);
        insg(1, d, I->imm & 7, s);
        return 1;
    case 0xc5: umov(1, d, I->rm, I->imm & 7); return 1;
    default: return 0;
    }
    return 1;
}

static void mmx_convert(void) { // CVTPI2PS, CVTPI2PD, CVT(T)PS2PI, CVT(T)PD2PI: the SSE2 forms, on a register of the other kind
    int o = I->opc & 0xff, dbl = I->opc >> 8;
    Insn c = *I;
    const Insn *was = I;
    c.mem = 0, c.rm = VT0, c.reg = VT3;
    if (I->mem)
        ea(3), mem_ls(3, 1, 1, VT0);
    else if (o == 0x2a)
        mmreg(1, I->rm, VT0);
    else if (dbl)
        c.rm = I->rm;
    else // the upper half takes no part
        v3(N_ORR16B & ~(1u << 30), VT0, I->rm, I->rm);
    c.opc = o == 0x2a ? (dbl ? 0x2e6 : 0x5b) : dbl ? (o == 0x2c ? 0x1e6 : 0x3e6) : o == 0x2c ? 0x25b : 0x15b;
    I = &c, sse(), I = was;
    if (o != 0x2a)
        return mmreg(0, I->reg, VT3);
    if (dbl)
        vmov(I->reg, VT3);
    else
        ins(3, I->reg, 0, VT3, 0);
    if (!dbl || !I->mem) // CVTPI2PD from memory leaves the x87 state alone
        mmstate();
}
static void sse(void) {
    if (I->opc < 0x100) {
        int o = I->opc & 0xff;
        if (mmx_ok(I) && !(o >= 0x10 && o <= 0x5f) && o != 0xc2 && o != 0xc6)
            return mmx_op();
    }
    if (I->opc == 0x2a || I->opc == 0x2c || I->opc == 0x2d || I->opc == 0x12a || I->opc == 0x12c || I->opc == 0x12d)
        return mmx_convert();
    if (I->opc >> 8 == 1 && shift_reg(I->opc & 0xff)) {
        int s = srcx(4);
        if (s == I->reg) // the count is the register itself
            vmov(VT0, s), s = VT0;
        shift_by(I->reg, s, I->opc & 0xff);
        return;
    }
    if (I->opc >= 0xc00) return scalar_ext();
    if (extended(I->opc)) return packed_ext();
    int o = I->opc & 0xff, px = I->opc >> 8, d = I->reg, s, W = I->rex >> 3 & 1, ix = simple_ix[I->opc];
    int dbl = px == 1 || px == 3, scalar = px >= 2, slg = px == 2 ? 2 : 3;
    if (ix) {
        if ((I->opc == 0x1ef || I->opc == 0x57 || I->opc == 0x157) && !I->mem && I->rm == d) {
            v2(N_MOVI0, d, 0);
            return;
        }
        s = srcx(4);
        if (no_afp && (o == 0x58 || o == 0x59 || (o >= 0x5c && o <= 0x5f))) {
            if (o == 0x5d || o == 0x5f)
                fp_minmax(o == 0x5f, d, s, 4, dbl);
            else
                fp_arith(simple[ix - 1].op, d, d, s, 4, dbl);
            return;
        }
        v3(simple[ix - 1].op, d, simple[ix - 1].swap ? s : d, simple[ix - 1].swap ? d : s);
        return;
    }
    if (sse_mid(o, px, d, W, scalar, slg))
        return;
    if (sse_late(o, px, d, W, dbl, scalar, slg))
        return;
    switch (o) {
    case 0x10:
        if (!scalar)
            goto load;
        if (I->mem)
            ea(slg), mem_ls(slg, 1, 1, d);
        else
            ins(slg, d, 0, I->rm, 0);
        return;
    case 0x11:
        if (!scalar)
            goto store;
        if (I->mem)
            ea(slg), mem_ls(slg, 0, 1, d);
        else
            ins(slg, I->rm, 0, d, 0);
        return;
    case 0x28:
    case 0x6f:
    load:
        if (I->mem)
            ea(4), mem_ls(4, 1, 1, d);
        else
            vmov(d, I->rm);
        return;
    case 0x7f:
    case 0x29:
    case 0x2b:
    case 0xe7:
    store:
        if (I->mem)
            ea(4), mem_ls(4, 0, 1, d);
        else
            vmov(I->rm, d);
        return;
    }
    abort();
}

static void mxcsr_op(void) { // LDMXCSR, STMXCSR and their VEX forms
    if ((I->reg & 7) == 3) {
        env_ls(2, 1, T0, offsetof(CPU, mxcsr));
        ea(2), mem_ls(2, 0, 0, T0);
        return;
    }
    ea(2), mem_ls(2, 1, 0, T0);
    lsri(0, T1, T0, 16);
    slow_if(0, 1, T1); // reserved bits cause #GP
    if (no_afp) { // other blocks follow when FTZ or DAZ changes (block_env)
        env_ls(2, 1, T1, offsetof(CPU, mxcsr));
        logic(0, 2, 0, T1, T1, T0, LSL, 0);
        movi(T2, 0x8040);
        logic(0, 0, 0, T1, T1, T2, LSL, 0);
        slow_if(0, 1, T1);
    }
    env_ls(2, 0, T0, offsetof(CPU, mxcsr));
    // Match hv_set_mxcsr: swap the rounding bits for ARM.
    movi(T1, no_afp ? (u64)(fp_kind(cpu->mxcsr) == 1) << 24 : 6);
    if (!no_afp) {
        ubfx(T2, T0, 6, 1);
        bfi(T1, T2, 0, 1);
    }
    ubfx(T2, T0, 14, 1);
    bfi(T1, T2, 22, 1);
    ubfx(T2, T0, 13, 1);
    bfi(T1, T2, 23, 1);
    if (!no_afp) {
        ubfx(T2, T0, 15, 1);
        bfi(T1, T2, 24, 1);
    }
    e(0xd51b4400u | T1); // msr fpcr, xT1
}
#include "avxjit.h"

static int x87_ok(const Insn *i) {
    if (cpu->cr0 & 12)
        return 0;
    int o = i->opc & 7, g = i->reg & 7, r = i->rm & 7;
    if (i->mem) {
        switch (o) {
        case 0: case 2: case 4: case 6: return 1;
        case 1: return g == 0 || g == 2 || g == 3 || g == 5 || g == 7;
        case 3: return g <= 3;
        case 5: return g <= 3 || g == 7;
        case 7: return g <= 3 || g == 5 || g == 7;
        }
        return 0;
    }
    switch (o) {
    case 0: case 4: return 1;
    case 1:
        if (g <= 1) return 1;
        if (g == 2) return !r;
        if (g == 4) return r == 0 || r == 1 || r == 4 || r == 5;
        if (g == 5) return r < 7;
        if (g == 6) return r >= 4;
        if (g == 7) return r == 0 || r == 2 || r == 4 || r == 5;
        return 0;
    case 2: return g < 4 || (g == 5 && r == 1);
    case 3: return g < 4 || (g == 4 && r <= 4) || g == 5 || g == 6;
    case 5: return g == 0 || (g >= 2 && g <= 5);
    case 6: return g != 3 || r == 1;
    case 7: return (g == 4 && !r) || g == 5 || g == 6;
    }
    return 0;
}

static int jitable(const Insn *i) {
    int n = i->osz;
    if (tmode == 4) {
        if (i->mem && i->asz == 2)
            return 0;
        switch (i->op) {
        case O_JCC: case O_JMP: case O_CALL: case O_JMPI: case O_CALLI: case O_RET: case O_LEAVE: return n == 4;
        case O_SYS: if (i->opc != 0x131 && i->opc != 0x8c && i->opc != 0x1ae && i->opc != 0xd7 && i->opc != 0x9b) return 0;
        }
    }
    switch (i->op) {
    case O_ALU: return (i->sub != ADC && i->sub != SBB) || !i->lock;
    case O_TEST: case O_MOV: case O_MOVZX: case O_MOVSX: case O_LEA: case O_INC: case O_DEC: case O_MUL: case O_IMUL:
    case O_JCC: case O_JMP: case O_CALL: case O_JMPI: case O_CALLI: case O_RET: case O_SETCC: case O_CMOV: case O_CBW: case O_CWD: case O_BSF:
    case O_BSR: case O_LEAVE: case O_CLC: case O_STC: case O_CMC: case O_CLD: case O_STD: case O_XADD: return 1;
    case O_NOP: return 1;
    case O_XCHG: return 1;
    case O_PUSH: return n == tmode;
    case O_POP: return n == tmode;
    case O_LOOP: return i->asz == 4 || i->asz == 8;
    case O_LAHF: case O_SAHF: return 1;
    case O_NOT: case O_NEG: return !i->lock;
    case O_IMUL1: case O_DIV: case O_IDIV: return n >= 4;
    case O_SHIFT: return i->sub < 2 || i->sub > 3 || i->sk == K_IMM;
    case O_SHLD: case O_SHRD: return n >= 4 && (i->sk == K_IMM || i->sk == K_CL);
    case O_BT: return n >= 2;
    case O_BSWAP: return n >= 4;
    case O_CMPXCHG: return i->mem;
    case O_CMPXCHG16B: return n == tmode;
    case O_CMPS: case O_SCAS: return tmode == 8 && !i->seg && i->asz == 8;
    case O_MOVS: case O_STOS: return !i->seg && i->asz == tmode;
    case O_LODS: return !i->seg && i->asz == tmode && !i->rep;
    case O_SSE: return sse_ok(i);
    case O_AVX: return avx_ok(i);
    case O_X87: return x87_ok(i);
    case O_PUSHF: return n == 8;
    case O_POPF: return n == 8 && (tcpl == 0 || tcpl == 3);
    case O_SYS:
        switch (i->opc) {
        case 0xd7: return 1;
        case 0x9b: return !(cpu->cr0 & 12);
        case 0xfa: case 0xfb: return !tcpl;
        case 0x131: return !tcpl || !(cpu->cr4 & 4);
        case 0x8c: return (i->mem || n >= 4) && (i->reg & 7) < 6;
        case 0xf4: return !tcpl;
        case 0x8e: return !tcpl && ((1 << (i->reg & 7)) & 0x39);
        case 0x103: return tcpl == 3;
        case 0xcf: case 0x107: return !tcpl && n == 8;
        case 0x101: return !tcpl && (i->reg & 7) == 7 && (i->mem || !(i->rm & 7));
        case 0x130: case 0x132: return !tcpl;
        case 0xe4 ... 0xe7: case 0xec ... 0xef: return !tcpl;
        case 0x105: return tcpl == 3;
        case 0x1ae: return i->mem && ((i->reg & 7) < 2 ? (tcpl == 0 || tcpl == 3) && tmode == 8 : (i->reg & 7) < 4 || ((i->reg & 7) < 7 && interp_avx && !tcpl && tmode == 8)) && !(cpu->cr0 & 12);
        case 0x120: return !tcpl && (i->reg == 0 || i->reg == 2 || i->reg == 3 || i->reg == 4 || i->reg == 8);
        case 0x122: return !tcpl && (i->reg == 8 || (i->reg == 3 && tmode == 8));
        }
    }
    return 0;
}

/* ---- translation ---- */
static int ends(const Insn *i) {
    if (i->op == O_SYS && ((i->opc >= 0xe4 && i->opc <= 0xe7) || (i->opc >= 0xec && i->opc <= 0xef)))
        return !(i->opc == 0xed && i->osz == 4 && jitable(i)); // PM timer can fall through
    if (i->op == O_LOOP && i->osz == 2)
        return 1; // even the fall-through IP is truncated
    return i->op == O_JMP || i->op == O_JMPI || i->op == O_CALL || i->op == O_CALLI || i->op == O_RET || (i->op == O_SYS && (i->opc == 0xcf || i->opc == 0xf4 || (i->opc == 0x122 && i->reg == 3) || i->opc == 0x382 || i->opc == 0x105 || i->opc == 0x107)) || !jitable(i);
}
/* Flags that code at va may read before writing them. Looks a few instructions ahead in the same page. */
static _Thread_local u32 seen_lo, seen_hi; // the bytes of the page that the translation depends on
static int live_at(const u8 *pg, u64 va, int depth) {
    int need = 0, known = 0;
    for (int k = 0; k < 8 && known != FALL; k++) {
        u32 off = va & 4095;
        Insn i;
        if ((va & ~4095ull) != page_va || off > 4096 - 15)
            break;
        int l = x86_decode_mode(&i, pg + off, 15, tmode), u, d;
        if (off < seen_lo)
            seen_lo = off;
        if (off + (l > 0 ? l : 15) > seen_hi)
            seen_hi = off + (l > 0 ? l : 15);
        if (l <= 0 || !jitable(&i))
            break;
        fl_info(&i, &u, &d);
        need |= u & ~known;
        known |= d & ~need;
        if (need & known)
            known &= ~need;
        va += l;
        if (i.op == O_JMP)
            va += i.imm;
        else if (i.op == O_JCC || i.op == O_LOOP) {
            if (!depth || i.osz == 2)
                break;
            need |= live_at(pg, va + i.imm, depth - 1) & ~known;
        } else if (ends(&i))
            break;
    }
    return need | (FALL & ~known);
}
static int stores(const Insn *i) { // may it write memory (other than by a push)?
    switch (i->op) {
    case O_TEST: case O_MOVZX: case O_MOVSX: case O_LEA: case O_CMOV: case O_IMUL: case O_NOP: return 0;
    case O_MOV: return i->mem && i->dk == K_RM;
    case O_ALU: return i->mem && i->dk == K_RM && i->sub != CMP;
    case O_MOVS: case O_STOS: return 1;
    }
    return i->mem;
}
static _Thread_local Insn insn[MAXINSN];
static _Thread_local u64 iva[MAXINSN];
static _Thread_local u8 lv[MAXINSN], taken_live[MAXINSN];
// Unless the interpreter must look: an unmasked exception is pending, or CR0.TS or EM was set after the translation.
static void x87_es_check(int fsw, u32 **slow) {
    env_ls(1, 1, T2, offsetof(CPU, fcw));
    logic(0, 0, 1, T2, fsw, T2, LSL, 0);
    logic_i(0, 0, T2, T2, bitmask(63, 0));
    logic_i(0, 0, T3, fsw, bitmask(0x80, 0));
    logic(0, 1, 0, T2, T2, T3, LSL, 0);
    logic(0, 1, 0, T2, T2, fsw, LSR, 15);
    env_ls(2, 1, T3, offsetof(CPU, cr0));
    logic_i(0, 0, T3, T3, bitmask(12, 0));
    logic(0, 1, 0, T2, T2, T3, LSL, 0);
    *slow = p;
    cbz(0, 1, T2);
}
static void x87_st_ptr(int d, int idx) {
    addsub(1, 0, 0, d, idx, idx, LSL, 2);
    addsub_i(1, 0, 0, T4, SPR, offsetof(CPU, st), 0);
    addsub(1, 0, 0, d, T4, d, LSL, 1);
}
// The interpreter resolves #NM and pending #MF before any operand access. Keep the old FSW in T1.
static void x87_wait_check(void) {
    env_ls(1, 1, T1, offsetof(CPU, fsw));
    env_ls(2, 1, T2, offsetof(CPU, cr0));
    logic_i(0, 0, T3, T1, bitmask(0x80, 0));
    logic_i(0, 0, T2, T2, bitmask(12, 0));
    logic(0, 1, 0, T2, T2, T3, LSL, 0);
    slow_if(0, 1, T2);
}
static void x87_ts_check(void) {
    env_ls(2, 1, T0, offsetof(CPU, cr0));
    logic_i(0, 0, T0, T0, bitmask(12, 0));
    slow_if(0, 1, T0);
}
static int x87_plain(void);
static void x87_op(void) {
    int o = I->opc & 7, g = I->reg & 7, r = I->rm & 7;
    u64 rip = next_va - I->len;
    u32 desc = (u32)(o | g << 3 | r << 6 | (I->mem ? 1 << 9 : 0));
    if (I->mem && o == 1 && (g == 5 || g == 7)) {
        ea(1);
        if (g == 5) { // FLDCW
            x87_wait_check();
            mem_ls(1, 1, 0, T0);
            logic_i(0, 1, T0, T0, bitmask(0x40, 0));
            env_ls(1, 0, T0, offsetof(CPU, fcw));
            logic(0, 0, 1, T2, T1, T0, LSL, 0); // fsw & ~fcw
            logic_i(0, 0, T2, T2, bitmask(63, 0));
            addsub(0, 1, 0, T3, ZR, T2, LSL, 0);
            logic(0, 1, 0, T3, T3, T2, LSL, 0);
            lsri(0, T3, T3, 31);
            lsli(0, T4, T3, 7);
            lsli(0, T5, T3, 15);
            logic(0, 1, 0, T3, T4, T5, LSL, 0);
            movi(T2, 0x8080);
            logic(0, 0, 1, T1, T1, T2, LSL, 0);
            logic(0, 1, 0, T1, T1, T3, LSL, 0);
            env_ls(1, 0, T1, offsetof(CPU, fsw));
        } else { // FNSTCW
            x87_ts_check();
            env_ls(1, 1, T0, offsetof(CPU, fcw));
            mem_ls(1, 0, 0, T0);
        }
        return;
    }
    if (!I->mem && o == 1 && g == 2 && !r) { // FNOP
        x87_wait_check();
        logic_i(0, 0, T1, T1, bitmask(~0x200u, 0)); // C1 as in the interpreter
        env_ls(1, 0, T1, offsetof(CPU, fsw));
        guest_va(1, 16, rip);
        env_ls(3, 0, 16, offsetof(CPU, fip));
        return;
    }
    if (I->mem && o == 5 && g == 7) { // FNSTSW m16
        x87_ts_check();
        env_ls(1, 1, T0, offsetof(CPU, fsw));
        ea(1), mem_ls(1, 0, 0, T0);
        return;
    }
    if (!I->mem && o == 7 && g == 4 && !r) { // FNSTSW AX
        x87_ts_check();
        env_ls(1, 1, T0, offsetof(CPU, fsw));
        bfi(RAX, T0, 0, 16);
        return;
    }
    if (I->mem) {
        int ar = ea_reg();
        movr(1, T0, ar);
        int is_store = (o & 1) && g != 0 && !(o == 7 && g == 5);
        int lg = (o == 0 || o == 1 || o == 2 || o == 3) ? 2 : (o == 4 || o == 5 || (o == 7 && g >= 5)) ? 3 : 1;
        if (!is_store) {
            x87_wait_check();
            ls_imm(lg, 1, 0, 16, T0, 0); // load before any x87 state changes
            if (!x87_plain() && (o == 1 || o == 5) && g == 0) { // inline fast path: FLD m32 / m64 normal
                int m64 = o == 5;
                u32 *br[4];
                int nb = 0;
                env_ls(1, 1, T1, offsetof(CPU, fsw));
                x87_es_check(T1, &br[nb++]);
                ubfx(T2, 16, m64 ? 52 : 23, m64 ? 11 : 8);
                br[nb++] = p;
                cbz(0, 0, T2);
                addsub_i(0, 1, 0, T3, T2, m64 ? 2047 : 255, 0);
                br[nb++] = p;
                cbz(0, 0, T3);
                ubfx(17, T1, 11, 3);
                addsub_i(0, 1, 0, 17, 17, 1, 0);
                logic_i(0, 0, 17, 17, bitmask(7, 0));
                env_ls(0, 1, T3, offsetof(CPU, ftw));
                shiftv(0, LSR, T4, T3, 17);
                logic_i(0, 0, T4, T4, bitmask(1, 0));
                br[nb++] = p;
                cbz(0, 1, T4);
                x87_st_ptr(ADDR, 17);
                lsli(1, T4, 16, m64 ? 11 : 40);
                logic_i(1, 1, T4, T4, bitmask(1ull << 63, 1));
                ls_imm(3, 0, 0, T4, ADDR, 0);
                addi(0, T2, T2, m64 ? 16383 - 1023 : 16383 - 127);
                lsri(1, T4, 16, m64 ? 63 : 31);
                logic(0, 1, 0, T2, T2, T4, LSL, 15);
                ls_imm(1, 0, 0, T2, ADDR, 8);
                movi(T2, 1);
                shiftv(0, LSL, T2, T2, 17);
                logic(0, 1, 0, T3, T3, T2, LSL, 0);
                env_ls(0, 0, T3, offsetof(CPU, ftw));
                movi(T2, 0x3a00);
                logic(0, 0, 1, T1, T1, T2, LSL, 0);
                logic(0, 1, 0, T1, T1, 17, LSL, 11);
                env_ls(1, 0, T1, offsetof(CPU, fsw));
                guest_va(1, 16, rip);
                env_ls(3, 0, 16, offsetof(CPU, fip));
                env_ls(3, 0, T0, offsetof(CPU, fdp));
                u32 *done = p;
                e(0x14000000u);
                for (int j = 0; j < nb; j++)
                    patch_br(br[j], p);
                movi(17, desc);
                guest_va(1, ADDR, rip);
                b_rt(vm_x87, 1);
                slow_if(1, 0, 17);
                patch_br(done, p);
                return;
            }
            movi(17, desc);
            guest_va(1, ADDR, rip);
            b_rt(vm_x87, 1);
            slow_if(1, 0, 17);
            return;
        }
        // Memory store: compute value without mutating CPU, store, then commit fsw/ftw/fip/fdp.
        int pop = g != 2;
        if (!x87_plain() && (o == 1 || o == 5) && (g == 2 || g == 3)) { // inline fast path: FST/FSTP m32/m64 exact normal
            int m64 = o == 5;
            u32 *br[7];
            int nb = 0;
            env_ls(1, 1, T1, offsetof(CPU, fsw));
            x87_es_check(T1, &br[nb++]);
            ubfx(17, T1, 11, 3);
            env_ls(0, 1, T3, offsetof(CPU, ftw));
            shiftv(0, LSR, T4, T3, 17);
            logic_i(0, 0, T4, T4, bitmask(1, 0));
            br[nb++] = p;
            cbz(0, 0, T4);
            x87_st_ptr(ADDR, 17);
            ls_imm(3, 1, 0, 16, ADDR, 0);
            ls_imm(1, 1, 0, T2, ADDR, 8);
            lsri(1, T4, 16, 63);
            br[nb++] = p;
            cbz(1, 0, T4);
            lsli(1, T4, 16, m64 ? 53 : 24);
            br[nb++] = p;
            cbz(1, 1, T4);
            ubfx(ADDR, T2, 0, 15);
            addi(0, ADDR, ADDR, -(m64 ? 16383 - 1023 : 16383 - 127));
            lsri(0, T4, ADDR, m64 ? 11 : 8);
            br[nb++] = p;
            cbz(0, 1, T4);
            br[nb++] = p;
            cbz(0, 0, ADDR);
            addsub_i(0, 1, 0, T4, ADDR, m64 ? 2047 : 255, 0);
            br[nb++] = p;
            cbz(0, 0, T4);
            ubfx(16, 16, m64 ? 11 : 40, m64 ? 52 : 23);
            logic(1, 1, 0, 16, 16, ADDR, LSL, m64 ? 52 : 23);
            ubfx(T4, T2, 15, 1);
            logic(1, 1, 0, 16, 16, T4, LSL, m64 ? 63 : 31);
            if (pop) {
                movi(T2, 1);
                shiftv(0, LSL, T2, T2, 17);
                logic(0, 0, 1, T3, T3, T2, LSL, 0);
                addsub_i(0, 0, 0, 17, 17, 1, 0);
                logic_i(0, 0, 17, 17, bitmask(7, 0));
                movi(T2, 0x3a00);
                logic(0, 0, 1, T1, T1, T2, LSL, 0);
                logic(0, 1, 0, 17, T1, 17, LSL, 11);
                logic(0, 1, 0, 17, 17, T3, LSL, 16);
            } else
                logic_i(0, 0, 17, T1, bitmask(~0x200u, 0));
            u32 *commit = p;
            e(0x14000000u);
            for (int j = 0; j < nb; j++)
                patch_br(br[j], p);
            movi(17, desc);
            guest_va(1, ADDR, rip);
            b_rt(vm_x87, 1);
            slow_if(1, 0, 17);
            patch_br(commit, p);
        } else {
            movi(17, desc);
            guest_va(1, ADDR, rip);
            b_rt(vm_x87, 1);
            slow_if(1, 0, 17);
        }
        ls_imm(lg, 0, 0, 16, T0, 0);
        env_ls(1, 0, 17, offsetof(CPU, fsw));
        if (pop) {
            lsri(0, 16, 17, 16);
            env_ls(0, 0, 16, offsetof(CPU, ftw));
        }
        guest_va(1, 16, rip);
        env_ls(3, 0, 16, offsetof(CPU, fip));
        env_ls(3, 0, T0, offsetof(CPU, fdp));
        return;
    }
    if (!x87_plain() && o == 1 && g == 0) { // inline fast path: FLD st(i)
        u32 *br[3];
        int nb = 0;
        env_ls(1, 1, T1, offsetof(CPU, fsw));
        x87_es_check(T1, &br[nb++]);
        ubfx(T2, T1, 11, 3);
        addsub_i(0, 0, 0, T3, T2, r, 0);
        logic_i(0, 0, T3, T3, bitmask(7, 0));
        addsub_i(0, 1, 0, 17, T2, 1, 0);
        logic_i(0, 0, 17, 17, bitmask(7, 0));
        env_ls(0, 1, 16, offsetof(CPU, ftw));
        shiftv(0, LSR, T4, 16, T3);
        logic_i(0, 0, T4, T4, bitmask(1, 0));
        br[nb++] = p;
        cbz(0, 0, T4);
        shiftv(0, LSR, T4, 16, 17);
        logic_i(0, 0, T4, T4, bitmask(1, 0));
        br[nb++] = p;
        cbz(0, 1, T4);
        x87_st_ptr(ADDR, T3);
        ls_imm(3, 1, 0, T2, ADDR, 0);
        ls_imm(1, 1, 0, T3, ADDR, 8);
        x87_st_ptr(ADDR, 17);
        ls_imm(3, 0, 0, T2, ADDR, 0);
        ls_imm(1, 0, 0, T3, ADDR, 8);
        movi(T2, 1);
        shiftv(0, LSL, T2, T2, 17);
        logic(0, 1, 0, 16, 16, T2, LSL, 0);
        env_ls(0, 0, 16, offsetof(CPU, ftw));
        movi(T2, 0x3a00);
        logic(0, 0, 1, T1, T1, T2, LSL, 0);
        logic(0, 1, 0, T1, T1, 17, LSL, 11);
        env_ls(1, 0, T1, offsetof(CPU, fsw));
        guest_va(1, 16, rip);
        env_ls(3, 0, 16, offsetof(CPU, fip));
        env_ls(3, 0, ZR, offsetof(CPU, fdp));
        u32 *done = p;
        e(0x14000000u);
        for (int j = 0; j < nb; j++)
            patch_br(br[j], p);
        movi(17, desc);
        guest_va(1, ADDR, rip);
        b_rt(vm_x87, 1);
        slow_if(1, 0, 17);
        patch_br(done, p);
        return;
    }
    if (!x87_plain() && o == 1 && g == 1) { // inline fast path: FXCH st(i)
        u32 *br[3];
        int nb = 0;
        env_ls(1, 1, T1, offsetof(CPU, fsw));
        x87_es_check(T1, &br[nb++]);
        ubfx(T2, T1, 11, 3);
        addsub_i(0, 0, 0, T3, T2, r, 0);
        logic_i(0, 0, T3, T3, bitmask(7, 0));
        env_ls(0, 1, 16, offsetof(CPU, ftw));
        shiftv(0, LSR, T4, 16, T2);
        logic_i(0, 0, T4, T4, bitmask(1, 0));
        br[nb++] = p;
        cbz(0, 0, T4);
        shiftv(0, LSR, T4, 16, T3);
        logic_i(0, 0, T4, T4, bitmask(1, 0));
        br[nb++] = p;
        cbz(0, 0, T4);
        x87_st_ptr(ADDR, T2);
        x87_st_ptr(T0, T3);
        ls_imm(3, 1, 0, 16, ADDR, 0);
        ls_imm(1, 1, 0, 17, ADDR, 8);
        ls_imm(3, 1, 0, T2, T0, 0);
        ls_imm(1, 1, 0, T3, T0, 8);
        ls_imm(3, 0, 0, T2, ADDR, 0);
        ls_imm(1, 0, 0, T3, ADDR, 8);
        ls_imm(3, 0, 0, 16, T0, 0);
        ls_imm(1, 0, 0, 17, T0, 8);
        logic_i(0, 0, T1, T1, bitmask(~0x200u, 0));
        env_ls(1, 0, T1, offsetof(CPU, fsw));
        guest_va(1, 16, rip);
        env_ls(3, 0, 16, offsetof(CPU, fip));
        env_ls(3, 0, ZR, offsetof(CPU, fdp));
        u32 *done = p;
        e(0x14000000u);
        for (int j = 0; j < nb; j++)
            patch_br(br[j], p);
        movi(17, desc);
        guest_va(1, ADDR, rip);
        b_rt(vm_x87, 1);
        slow_if(1, 0, 17);
        patch_br(done, p);
        return;
    }
    if ((o == 2 || o == 3) && g < 4) { // FCMOV: pass condition y in x16
        if (g == 0)
            cset(16, cinv ? CC : CS);
        else if (g == 1)
            cset(16, EQ);
        else if (g == 2)
            fixc(1), cset(16, LS);
        else {
            parity();
            ubfx(16, T5, 0, 1);
            logic_i(0, 2, 16, 16, bitmask(1, 0));
        }
    }
    movi(17, desc);
    guest_va(1, ADDR, rip);
    b_rt(vm_x87, 1);
    slow_if(1, 0, 17);
    if ((o == 3 || o == 7) && (g == 5 || g == 6)) { // FCOMI / FUCOMI / FCOMIP / FUCOMIP
        addsub_i(0, 1, 1, ZR, 16, 3, 0);
        cset(RPF, NE);
        movr(0, RAF, RPF);
        logic_i(0, 2, 17, 16, bitmask(1, 0));
        lsli(1, 17, 17, 29);
        e(0xd51b4200u | 17); // msr nzcv, x17
        cinv = 1, pfbool = 1;
    }
}

static int one_early(int n) {
    switch (I->op) {
    case O_TEST: {
        int sf = n == 8, a = get_rm(n, T0), b = -1, en = -1;
        if (I->sk == K_REG)
            b = rdreg(I->reg, n, T1);
        if (!live)
            break;
        u64 imm = n == 8 ? (u64)I->imm : (u64)I->imm & ((1ull << n * 8) - 1);
        if (b < 0 && (en = bitmask(imm, sf)) < 0)
            movi(b = T1, imm);
        if (n >= 4 || (b < 0 && !(live & FS) && !(live & (FP | FA)))) {
            int d = live & (FP | FA) ? T2 : ZR;
            if (b < 0)
                logic_i(sf, 3, d, a, en);
            else
                logic(sf, 3, 0, d, a, b, LSL, 0);
            cinv = 0;
        } else {
            if (b < 0)
                logic_i(0, 0, T2, a, en);
            else if (a == b)
                movr(0, T2, a);
            else
                logic(0, 0, 0, T2, a, b, LSL, 0);
            nz_flags(n, T2);
        }
        set_pa_res(T2);
        break;
    }
    case O_MOV:
        if (I->dk == K_REG) {
            if (I->mem) {
                int lg = lg2(n);
                ea(lg);
                if (n >= 4)
                    mem_ls(lg, 1, 0, I->reg);
                else
                    mem_ls(lg, 1, 0, T0), wrreg(I->reg, n, T0);
            } else
                wrreg(I->reg, n, rdreg(I->rm, n, T0));
        } else if (I->sk == K_IMM) {
            u64 v = n == 8 ? (u64)I->imm : (u64)I->imm & ((1ull << n * 8) - 1);
            if (I->mem) {
                int s = ZR;
                if (v)
                    movi(s = T0, v);
                ea(lg2(n));
                mem_ls(lg2(n), 0, 0, s);
            } else if (n >= 4)
                movi(I->rm, v);
            else
                movi(T0, v), wrreg(I->rm, n, T0);
        } else {
            int s = rdreg(I->reg, n, T0);
            if (I->mem)
                ea(lg2(n)), mem_ls(lg2(n), 0, 0, s);
            else
                wrreg(I->rm, n, s);
        }
        break;
    case O_MOVZX:
    case O_MOVSX: {
        int sx = I->op == O_MOVSX, d = n == 2 ? T1 : I->reg, lg = lg2(I->ssz);
        if (I->mem)
            ea(lg), mem_ls(lg, !sx || (I->ssz == 4 && n == 4) ? 1 : n == 8 ? 2 : 3, 0, d);
        else {
            int s = rdreg(I->rm, I->ssz, T0);
            if (I->ssz == 4 && n == 4)
                movr(0, d, s);
            else
                bfm(sx && n == 8, sx ? 0 : 2, d, s, 0, I->ssz * 8 - 1);
        }
        if (n == 2)
            wrreg(I->reg, 2, T1);
        break;
    }
    case O_LEA:
        if (n == 2)
            ea_into(1, T0), wrreg(I->reg, 2, T0);
        else {
            ea_into(n == 8 && I->asz == 8, I->reg);
        }
        break;
    case O_XCHG:
        if (I->mem) {
            int s = rdreg(I->reg, n, T1), a = ea_reg();
            lse(lg2(n), 8, s, T0, a);
            wrreg(I->reg, n, T0);
        } else {
            int a = rdreg(I->rm, n, T0), b = rdreg(I->reg, n, T1);
            movr(1, T2, a);
            wrreg(I->rm, n, b);
            wrreg(I->reg, n, T2);
        }
        break;
    case O_PUSH:
        if (I->sk == K_IMM) {
            if (I->imm)
                movi(T0, I->imm);
            ls_pre(lg2(tmode), 0, I->imm ? T0 : ZR, RSP, -tmode);
        } else
            push(get_rm(tmode, T0));
        break;
    case O_POP:
        if (I->mem) {
            // Address the destination with the new SP, but commit SP only after both accesses succeed.
            ls_imm(lg2(n), 1, 0, T0, RSP, 0);
            const Insn *orig = I;
            Insn dst = *I;
            if (dst.base == RSP)
                dst.disp += n;
            I = &dst;
            ea(lg2(n));
            I = orig;
            mem_ls(lg2(n), 0, 0, T0);
            addi(n == 8, RSP, RSP, n);
        } else if (I->rm == RSP)
            ls_imm(lg2(tmode), 1, 0, T0, RSP, 0), movr(1, RSP, T0);
        else
            ls_post(lg2(tmode), 1, I->rm, RSP, tmode);
        break;
    case O_INC:
    case O_DEC: incdec(); break;
    case O_NOT: {
        int a = get_rm(n, T0);
        if (!I->mem && n >= 4)
            logic(n == 8, 1, 1, I->rm, ZR, a, LSL, 0);
        else
            logic(1, 1, 1, T2, ZR, a, LSL, 0), put_rm(n, T2);
        break;
    }
    case O_NEG: neg(); break;
    case O_MUL:
    case O_IMUL1: mul1(); break;
    case O_IMUL: imul(); break;
    case O_DIV:
    case O_IDIV: divide(); break;
    case O_SHIFT: shift(); break;
    case O_SHLD:
    case O_SHRD: shxd(); break;
    case O_BT: bt(); break;
    case O_BSF:
    case O_BSR: bscan(); break;
    case O_BSWAP: rev(n == 8, I->rm, I->rm); break;
    case O_CMPXCHG: cmpxchg(); break;
    case O_XADD: xadd(); break;
    default: return 0;
    }
    return 1;
}

static int one_branch(int k, int last, int n, u64 target) {
    switch (I->op) {
    case O_SETCC:
        cond_reg(I->sub);
        if (I->mem)
            ea(0), mem_ls(0, 0, 0, T5);
        else
            wrreg(I->rm, 1, T5);
        break;
    case O_CMOV: cmov(); break;
    case O_CBW:
        if (n == 2)
            bfm(0, 0, T0, RAX, 0, 7), wrreg(RAX, 2, T0);
        else
            bfm(n == 8, 0, RAX, RAX, 0, n * 4 - 1);
        break;
    case O_CWD:
        if (n == 2)
            bfm(0, 0, T0, RAX, 15, 15), wrreg(RDX, 2, T0);
        else
            asri(n == 8, RDX, RAX, n * 8 - 1);
        break;
    case O_CMPS:
    case O_SCAS: {
        static const char *const f[2][4] = {{vm_cmps1, vm_cmps2, vm_cmps4, vm_cmps8}, {vm_scas1, vm_scas2, vm_scas4, vm_scas8}};
        fixc(1);
        movi(16, !I->rep ? 0 : I->rep == 0xf3 ? 1 : 2);
        b_rt(f[I->op == O_SCAS][lg2(n)], 1);
        pfbool = 0;
        break;
    }
    case O_MOVS:
    case O_STOS:
    case O_LODS: string(); break;
    case O_LEAVE:
        ls_imm(lg2(tmode), 1, 0, T0, RBP, 0);
        addsub_i(1, 0, 0, RSP, RBP, tmode, 0);
        movr(1, RBP, T0);
        break;
    case O_CLC:
        rmif(ZR, 0, 2), cinv = 0;
        break;
    case O_STC:
        rmif(ZR, 0, 2), cinv = 1;
        break;
    case O_CMC: cinv ^= 1; break;
    case O_CLD:
    case O_STD:
        if (I->op == O_STD)
            movi(17, 1);
        env_ls(2, 0, I->op == O_STD ? 17 : ZR, offsetof(CPU, df));
        break;
    case O_NOP:
        if (I->sub)
            e(0xd5033bbfu); // dmb ish
        break;
    case O_SSE: sse(); break;
    case O_AVX: avx_op(); break;
    case O_X87: x87_op(); break;
    case O_LOOP: {
        if (n == 2)
            target = (u16)target;
        if (target <= iva[k])
            poll(iva[k], FALL);
        int sf = I->asz == 8, r = RCX;
        if (I->sub != 3)
            addi(sf, RCX, RCX, -1);
        if (I->sub < 2) { // suppress the branch when ZF fails the LOOPcc condition
            csel(sf, T0, RCX, ZR, I->sub ? EQ : NE);
            r = T0;
        }
        Out *o = out(0, target, taken_live[k]);
        o->from[o->nfrom++] = p;
        cbz(sf, I->sub != 3, r);
        if (n == 2) {
            va_dep = 1;
            fixc(1);
            emit_link((u16)next_va, 0);
        }
        break;
    }
    case O_JCC: {
        if (target <= iva[k])
            poll(iva[k], FALL);
        int cc = I->sub;
        Out *o;
        if (cc >> 1 == 5) { // T5 bit 0 set: PF = 0
            parity();
            o = out(0, target, taken_live[k]);
            o->from[o->nfrom++] = p;
            e((cc & 1 ? 0x37000000u : 0x36000000u) | T5);
        } else {
            cc = armcc(cc);
            o = out(0, target, taken_live[k]);
            o->from[o->nfrom++] = p;
            e(0x54000000u | cc);
        }
        break;
    }
    case O_JMP:
        if (!last)
            break; // the trace goes on at the target
        if (target <= iva[k])
            poll(iva[k], FALL);
        if (live & FC)
            fixc(1);
        emit_link(target, 0);
        break;
    case O_CALL: {
        u32 *adr;
        call_push();
        fixc(1);
        shadow_push(&adr);
        emit_link(target, 1);
        patch_adr(adr, p);
        call_return_link();
        break;
    }
    case O_JMPI:
    case O_CALLI: {
        u32 *adr;
        if (I->op == O_JMPI)
            poll(iva[k], FALL);
        int s = get_rm(tmode, JTARGET);
        if (s != JTARGET)
            movr(1, JTARGET, s);
        fixc(1);
        if (I->op == O_JMPI) {
            indirect(0);
            break;
        }
        call_push();
        shadow_push(&adr);
        indirect(1);
        patch_adr(adr, p);
        call_return_link();
        break;
    }
    case O_RET:
        if (I->imm || run_off) {
            ls_imm(lg2(tmode), 1, 0, 16, RSP, run_off);
            addi(1, RSP, RSP, run_off + tmode + I->imm);
            run_off = 0;
        } else
            ls_post(lg2(tmode), 1, 16, RSP, tmode);
        fixc(1);
        u32 *up = p;
        if (tcpl) // a kernel's return address may lie on the shadow stack
            e(0xb7f80000u | 16); // tbnz x16, #63
        e(0xa9400000u | 30 << 10 | RRS << 5 | 17); // ldp x17, x30, [x29]
        logic(1, 2, 0, 17, 17, 16, LSL, 0);
        u32 *miss = p;
        cbz(1, 1, 17);
        set_user_base();
        addsub_i(1, 0, 0, RRS, RRS, 16, 0);
        e(0xd65f03c0u);
        patch_br(miss, p);
        if (tcpl)
            *up |= (u32)(p - up) << 5;
        set_user_base();
        b_rt(vm_ret_miss, 0);
        break;
    default: return 0;
    }
    return 1;
}

static void one_sys(int k, int n) {
    Out *o;
    switch (I->opc) {
    case 0xd7: xlat(); break;
    case 0x9b: // FWAIT: the interpreter raises #NM, or #MF for a pending exception
        x87_wait_check();
        break;
    case 0xfa:
        env_ls(2, 1, 17, offsetof(CPU, sfl));
        bfi(17, ZR, 9, 1);
        env_ls(2, 0, 17, offsetof(CPU, sfl));
        break;
    case 0xfb:
        env_ls(2, 1, 17, offsetof(CPU, intwait));
        env_ls(2, 1, 16, offsetof(CPU, irq));
        logic(0, 1, 0, 17, 17, 16, LSL, 0);
        o = out(1, iva[k], FALL);
        o->from[o->nfrom++] = p;
        cbz(0, 1, 17);
        env_ls(2, 1, 17, offsetof(CPU, sfl));
        movi(16, 1);
        bfi(17, 16, 9, 1);
        env_ls(2, 0, 17, offsetof(CPU, sfl));
        break;
    case 0x1ae: {
        int g = I->reg & 7;
        if (g == 2 || g == 3) {
            mxcsr_op();
            break;
        }
        int fmt = tmode == 8 ? I->rex & 8 : 0; // bit 3 of the state operation selects 64-bit FIP/FDP
        int ar = ea_reg();
        movr(1, 16, ar);
        if (g >= 4) { // XSAVE, XRSTOR, XSAVEOPT
            movi(17, fmt | (g == 5 ? 0 : g));
            b_rt(vm_xss, 1);
            slow_if(1, 0, 17);
            yzero = 0;
            break;
        }
        movi(17, fmt | !g); // FXSAVE, FXRSTOR
        if (tcpl)
            e(0xd40000a1u); // svc #5
        else
            b_rt(vm_fxs, 1);
        slow_if(1, 0, 17);
        break;
    }
    case 0x120:
        env_ls(3, 1, I->rm, I->reg == 0 ? offsetof(CPU, cr0) : I->reg == 2 ? offsetof(CPU, cr2) : I->reg == 3 ? offsetof(CPU, cr3) : I->reg == 4 ? offsetof(CPU, cr4) : offsetof(CPU, cr8));
        break;
    case 0x122:
        if (I->reg == 3) {
            fixc(1);
            movr(1, 16, I->rm);
            b_rt(vm_cr3, 1);
            slow_if(1, 0, 17);
            guest_va(1, 16, next_va);
            b_rt(vm_jump, 0);
            break;
        }
        lsri(1, 16, I->rm, 4);
        slow_if(1, 1, 16); // a value above 15 raises #GP in the interpreter
        env_ls(2, 1, 17, offsetof(CPU, tprwait));
        env_ls(3, 0, I->rm, offsetof(CPU, cr8));
        addsub(0, 1, 0, 16, I->rm, 17, LSL, 0);
        lsri(0, 16, 16, 31); // 1 if the new CR8 is below the waiting priority class
        env_ls(2, 1, 17, offsetof(CPU, irq));
        logic(0, 1, 0, 16, 16, 17, LSL, 0); // or an interrupt came after pending() set tprwait (a self-IPI, another core)
        u32 *skip = p;
        cbz(0, 0, 16);
        movi(17, 1);
        env_ls(2, 0, 17, offsetof(CPU, irq));
        o = out(2, next_va, FALL);
        o->from[o->nfrom++] = p;
        cbz(0, 1, 16);
        patch_br(skip, p);
        break;
    case 0x101:
        if (I->mem) {
            int ar = ea_reg();
            movr(1, 16, ar);
            b_rt(vm_invlpg, 1);
            slow_if(1, 0, 17);
            break;
        }
        env_ls(3, 1, 16, offsetof(CPU, gsbase));
        env_ls(3, 1, 17, offsetof(CPU, kgsbase));
        env_ls(3, 0, 16, offsetof(CPU, kgsbase));
        env_ls(3, 0, 17, offsetof(CPU, gsbase));
        break;
    case 0xe4 ... 0xe7: case 0xec ... 0xef: {
        if (I->opc == 0xed && n == 4) {
            b_rt(vm_in4, 1);
            Out *o = out(5, next_va, FALL);
            o->from[o->nfrom++] = p;
            cbz(1, 0, 17);
        } else
            emit_io(I->opc, I->imm, n, next_va);
        break;
    }
    case 0x130: case 0x132: // MSRs that hold a segment's base
        b_rt(I->opc == 0x130 ? vm_wrmsr : vm_rdmsr, 1);
        slow_if(1, 0, 17);
        break;
    case 0x131: // the host's clock, in ns: ticks of 125 / 3 ns
        e(0xd53be040u | 16); // mrs x16, cntvct_el0
        movi(17, 125);
        e(0x9b007c00u | 17 << 16 | 16 << 5 | 16); // mul
        movi(17, 3);
        e(0x9ac00800u | 17 << 16 | 16 << 5 | 16); // udiv
        env_ls(3, 1, 17, offsetof(CPU, tscadj));
        e(0x8b000000u | 17 << 16 | 16 << 5 | 16); // add
        movr(0, RAX, 16);
        lsri(1, RDX, 16, 32);
        break;
    case 0xf4:
        fixc(1);
        guest_va(1, 16, next_va);
        movi(17, EX_HALT_);
        b_rt(vm_exit, 0);
        break;
    case 0x8e:
    case 0x103:
        ubfx(16, get_rm(2, T0), 0, 16);
        if (I->opc == 0x103)
            e(0xd4000041u); // svc #2
        else {
            movi(17, I->reg & 7);
            b_rt(vm_seg, 1);
        }
        slow_if(0, 0, 17);
        if (I->opc == 0x103) {
            rmif(17, 63, 4);
            u32 *skip = p;
            e(0x54000001u); // b.ne
            wrreg(I->reg, n, 16);
            patch_br(skip, p);
        }
        break;
    case 0x8c:
        env_ls(1, 1, I->mem ? T0 : I->rm, offsetof(CPU, seg) + (I->reg & 7) * sizeof(Seg) + offsetof(Seg, sel));
        if (I->mem)
            ea(1), mem_ls(1, 0, 0, T0);
        break;
    case 0x105:
        fixc(1);
        env_ls(2, 1, 17, offsetof(CPU, sc_mode));
        o = out(1, iva[k], FALL);
        o->from[o->nfrom++] = p;
        cbz(0, 0, 17);
        guest_va(1, 16, next_va);
        e(0xd4000001u); // svc #0
        break;
    case 0x107:
        fixc(1);
        guest_va(1, 16, iva[k]);
        b_rt(vm_sysret, 0);
        break;
    case 0xcf:
        fixc(1);
        guest_va(1, 16, iva[k]);
        b_rt(vm_iret, 1);
        break;
    }
}

static void one(int k, int last) {
    int n = I->osz;
    u64 target = next_va + I->imm;
    if (tmode == 4)
        target = (u32)target;
    if (one_early(n))
        return;
    if (one_branch(k, last, n, target))
        return;
    switch (I->op) {
    case O_ALU: alu(); break;
    case O_LAHF:
        parity();
        cset(T0, armcc(2)); // CF
        logic_i(0, 1, T0, T0, bitmask(2, 0));
        logic(0, 1, 1, T5, ZR, T5, LSL, 0);
        bfi(T0, T5, 2, 1);
        logic(0, 2, 0, T1, RPF, RAF, LSL, 0);
        ubfx(T1, T1, 4, 1);
        bfi(T0, T1, 4, 1);
        e(0xd53b4200u | T1); // mrs nzcv
        lsri(0, T1, T1, 30);
        bfi(T0, T1, 6, 2);
        bfi(RAX, T0, 8, 8);
        break;
    case O_SAHF:
        rmif(RAX, 12, 12); // AH[7:6] -> N,Z
        rmif(RAX, 7, 2);   // AH[0] -> C, V unchanged
        cinv = 0;
        ubfx(RPF, RAX, 10, 1);
        logic_i(0, 2, RPF, RPF, bitmask(1, 0));
        ubfx(RAF, RAX, 8, 8);
        pfbool = 1;
        break;
    case O_PUSHF:
        fixc(1);
        b_rt(vm_pushf, 1);
        break;
    case O_POPF: {
        fixc(1);
        b_rt(tcpl ? vm_popf3 : vm_popf, 1);
        Out *o = out(1, iva[k], FALL);
        o->from[o->nfrom++] = p;
        cbz(0, 1, 17);
        break;
    }
    case O_CMPXCHG16B: {
        int ar = ea_reg();
        if (n == 4) {
            movr(0, T0, RAX), bfi(T0, RDX, 32, 32);
            movr(0, T1, RBX), bfi(T1, RCX, 32, 32);
            movr(1, T2, T0);
            casal(3, T0, T1, ar);
            logic(1, 2, 0, 17, T0, T2, LSL, 0);
            movr(0, RAX, T0), lsri(1, RDX, T0, 32);
            e(0xdac01000u | 17 << 5 | 17); // clz x17, x17
            lsri(1, 17, 17, 6);
            rmif(17, 62, 4);
            break;
        }
        if (ar != ADDR)
            movr(1, ADDR, ar);
        e(0x92400c00u | ADDR << 5 | 17); // and x17, x18, #15
        slow_if(1, 1, 17);
        movr(1, 20, RAX), movr(1, 21, RDX), movr(1, 22, RBX), movr(1, 23, RCX);
        e(0x4860fc00u | 20 << 16 | ADDR << 5 | 22); // caspal x20, x21, x22, x23, [x18]
        logic(1, 2, 0, 16, 20, RAX, LSL, 0);
        logic(1, 2, 0, 17, 21, RDX, LSL, 0);
        movr(1, RAX, 20), movr(1, RDX, 21);
        logic(1, 1, 0, 17, 17, 16, LSL, 0);
        e(0xdac01000u | 17 << 5 | 17); // clz x17, x17
        lsri(1, 17, 17, 6);
        rmif(17, 62, 4);
        break;
    }
    case O_SYS: one_sys(k, n); break;
    default: abort();
    }
}
/* Pushes or pops in a row, and the CALL or RET after them, move RSP once, at the end. All accesses belong to the first
 * instruction in the map: after a fault the run starts again from there, which is harmless as RSP has not moved and no
 * register it stores has changed. Returns how many instructions were done here; the CALL or RET is left to one(). */
static int stack_run(int k, int n) {
    int op = insn[k].op, m = 0;
    while (k + m < n && m < 24 && insn[k + m].op == op && jitable(&insn[k + m])) {
        Insn *i = &insn[k + m];
        if (i->mem || (i->sk != K_IMM && i->rm == RSP))
            break;
        m++;
    }
    int tail = k + m == n - 1 && insn[n - 1].op == (op == O_PUSH ? O_CALL : O_RET) && jitable(&insn[n - 1]);
    if (m + tail < 2)
        return 0;
    for (int j = 0; j < m; j++) {
        Insn *i = &insn[k + j];
        if (op == O_POP)
            ls_imm(lg2(tmode), 1, 0, i->rm, RSP, tmode * j);
        else {
            int r = i->rm;
            if (i->sk == K_IMM) {
                r = i->imm ? T0 : ZR;
                if (i->imm)
                    movi(T0, i->imm);
            }
            ls_imm(lg2(tmode), 0, 0, r, RSP, -tmode * (j + 1));
        }
    }
    if (tail)
        run_off = tmode * m;
    else
        addsub_i(1, op == O_PUSH, 0, RSP, RSP, tmode * m, 0);
    return m;
}
static int sha256_fuse(int k, int n) {
    if (k + 2 >= n || !interp_sha) return 0;
    Insn *i0 = &insn[k], *i1 = &insn[k + 1], *i2 = &insn[k + 2];
    if (i0->op != O_SSE || i0->opc != 0x4cb || i0->mem) return 0;
    if (i1->op != O_SSE || i1->opc != 0x170 || i1->mem || i1->reg != 0 || i1->rm != 0 || (i1->imm & 15) != 0x0e) return 0;
    if (i2->op != O_SSE || i2->opc != 0x4cb || i2->mem || i2->reg != i0->rm || i2->rm != i0->reg) return 0;
    int d0 = i0->reg, s0 = i0->rm;
    if (d0 == s0 || d0 == 0 || s0 == 0) return 0;
    check_sse(0);
    v2(N_REV644S, VT1, s0);
    v2(N_REV644S, VT2, d0);
    v3(N_ZIP12D, VT3, VT1, VT2);
    v3(N_ZIP22D, VT1, VT1, VT2);
    vmov(VT2, VT1);
    v3(N_SHA256H, VT1, VT3, 0);
    v3(N_SHA256H2, VT3, VT2, 0);
    v3(N_ZIP22D, d0, VT3, VT1);
    v2(N_REV644S, d0, d0);
    v3(N_ZIP12D, s0, VT3, VT1);
    v2(N_REV644S, s0, s0);
    shuf4(VT1, 0, 0, i1->imm);
    vmov(0, VT1);
    return 3;
}
#include "x87run.h"
static int x87_plain(void) { return xr.plain; }
static void unlink_in(Block *b);

/* ---- several cores ----
 * Each has its own state and jump cache. Translated blocks, links and tables are shared, under sh_mu: every user calls
 * jit_out() before locking it and jit_in() after unlocking. A core that is out runs nothing and touches none of it. */
typedef struct {
    int run, writing, pend, doing_msg, sh_active; // in; writing to guest RAM; messages wait; handling messages; in a shared-table section
    u32 sent, done;
    pthread_mutex_t mu;
    u32 n, all, g[256]; // granules; all: too many
    u64 gpa[256]; // written address of each granule
    int remap;
    u32 flushed_epoch;
} __attribute__((aligned(128))) Core;
static Core core[MAXCPU];
static pthread_mutex_t gmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sh_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local Core *me;
static _Thread_local u32 mybit;
static _Thread_local int sh_was_in;
static u32 sh_epoch, sh_flushing;
#define LD(x) __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x, v) __atomic_store_n(&(x), v, __ATOMIC_SEQ_CST)
static void shadow_reset(CPU *c);
static void drop_reservations(void) {
    p = code_end = 0;
    t_blk = t_blk_end = t_lnk = t_lnk_end = t_map = t_map_end = 0;
    t_chunk = 0;
    t_res_epoch = LD(sh_epoch);
}
static void clear_flush_core(CPU *c, u32 ep) {
    if (!c)
        return;
    memset((u8 *)c + E_JC, 0xff, (JC_MASK + 1) * 16);
    shadow_reset(c);
    c->nlocal = c->nloclinks = 0;
    drop_reservations();
    core[c->id].flushed_epoch = ep;
}
static void flush_wait(void) {
    for (u32 n = 0; LD(sh_flushing); n++)
        if (n & 255)
            __builtin_arm_yield();
        else
            sched_yield();
    if (me) {
        u32 ep = LD(sh_epoch);
        if (me->flushed_epoch != ep)
            clear_flush_core(cpus[me - core], ep);
    }
}
static void sh_lock(void) {
    st_lock++;
    sh_was_in = me && LD(me->run);
    if (sh_was_in)
        jit_out();
    for (;;) {
        if (LD(sh_flushing)) {
            flush_wait();
            continue;
        }
        u64 t0 = host_ns();
        pthread_mutex_lock(&sh_mu);
        st_lock_ns += host_ns() - t0;
        if (!LD(sh_flushing))
            break;
        pthread_mutex_unlock(&sh_mu);
    }
    if (me) {
        ST(me->sh_active, 1);
        u32 ep = LD(sh_epoch);
        if (me->flushed_epoch != ep)
            clear_flush_core(cpus[me - core], ep);
    }
}
static void sh_unlock(void) {
    pthread_mutex_unlock(&sh_mu);
    int was_in = sh_was_in;
    sh_was_in = 0;
    if (me)
        ST(me->sh_active, 0);
    if (was_in)
        jit_in();
    else if (me) {
        u32 ep = LD(sh_epoch);
        if (me->flushed_epoch != ep)
            clear_flush_core(cpus[me - core], ep);
    }
}
static void give_up(u64 g, u32 bit) {
    pthread_mutex_lock(&gmu);
    for (;;) {
        u8 old = __atomic_load_n(&gmask[g], __ATOMIC_ACQUIRE);
        if (!(old & bit))
            break;
        u8 nw = old & ~bit;
        if (__atomic_compare_exchange_n(&gmask[g], &old, nw, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (!nw)
                hv_wp(cpu, g << hv_gs, 0);
            break;
        }
    }
    pthread_mutex_unlock(&gmu);
}
static void unprotect(u64 g) { give_up(g, mybit); }
/* From now on no byte of the page changes before this core hears of it. */
static void protect(u64 pa) {
    u64 g = pa >> hv_gs;
    u32 bit = mybit;
    if (LD(gmask[g]) & bit)
        return;
    for (;;) {
        u8 old = __atomic_load_n(&gmask[g], __ATOMIC_ACQUIRE);
        if (old) { // already write-protected: stake this core's bit without gmu
            if (!(old & bit) && !__atomic_compare_exchange_n(&gmask[g], &old, old | bit, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            break;
        }
        pthread_mutex_lock(&gmu);
        old = __atomic_load_n(&gmask[g], __ATOMIC_ACQUIRE);
        if (!old)
            hv_wp(cpu, pa, 1);
        __atomic_fetch_or(&gmask[g], bit, __ATOMIC_ACQ_REL);
        pthread_mutex_unlock(&gmu);
        break;
    }
    if (!wp_in)
        wp_in = calloc((cpu->memtop >> hv_gs >> 5) + 1, 4);
    if (!(wp_in[g >> 5] >> (g & 31) & 1)) { // a page may be written and protected again for as long as the machine runs
        if (nwp == maxwp)
            wp_list = realloc(wp_list, (maxwp = maxwp * 2 + 1024) * 4);
        wp_list[nwp++] = g, wp_in[g >> 5] |= 1u << (g & 31);
    }
    for (int k = 0; k < ncpu; k++) // the host's writes do not ask the hardware
        if (&core[k] != me)
            while (LD(core[k].writing))
                __builtin_arm_yield();
}
static void kill_block(Block *b);
void hv_sync_others(void);
extern u64 st_sync;
static u64 changes, synced; // how often blocks died or lost links, under sh_mu, and how many of these no core goes on without knowing
/* Before anything goes by them, such as the write that the blocks died of. Another core may have made the changes and not have come
 * here yet, so it does not matter whose they are. */
static void sync_changes(void) {
    u64 n = LD(changes), s = LD(synced);
    if (s >= n)
        return;
    hv_sync_others();
    while (s < n && !__atomic_compare_exchange_n(&synced, &s, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) ;
}
/* Blocks written and flushed, but not yet in the hash table, and how many of these every core knows. A core gets to a new block through
 * its own jump cache, after an ISB, or through a link that vm_miss made, after a flush in the VM. Only a link that the host
 * makes between two blocks has neither. */
static u64 fresh, fresh_synced;
static void sync_fresh(void) {
    u64 n = LD(fresh), s = LD(fresh_synced);
    if (s >= n)
        return;
    hv_sync_others();
    while (s < n && !__atomic_compare_exchange_n(&fresh_synced, &s, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) ;
}
static void kill_granule(u64 g, u64 pa) {
    u64 page = pa >> 12;
    int known = pa != ~0ull;
    for (u64 k = g << (hv_gs - 12); k < (g + 1) << (hv_gs - 12); k++) {
        for (u32 i = pages[k]; i; i = blocks[i - 1].pnext)
            if (!blocks[i - 1].dead) {
                Block *b = &blocks[i - 1];
                if (known && ((b->pa0 >> 12) == page || (BPA1(b) != ~0ull && (BPA1(b) >> 12) == page)))
                    st_kg_same++;
                else
                    st_kg_other++;
                kill_block(b);
            }
        if (pages[k])
            back[pages[k] - 1].page = 0;
        pages[k] = 0;
        PA_CODE[k >> 5] &= ~(1u << (k & 31));
    }
    for (u32 i = xhead[g]; i; i = xnext[i - 1]) {
        Block *b = &blocks[i - 1];
        if (!b->dead && BPA1(b) >> hv_gs == g) {
            if (known && ((b->pa0 >> 12) == page || (BPA1(b) >> 12) == page))
                st_kg_same++;
            else
                st_kg_other++;
            kill_block(b);
        }
    }
    drop_cross_chain(g);
}
/* The pages are given back after the lock is: hv_vm_protect takes up to 90 us, and every core would wait for it. Nothing of this
 * core's is on them any more, and another core that translates from one meanwhile has set its own bit, which keeps the page
 * protected. done comes last, or a writer that waits for it would find the bit still set and ask again. */
static void messages(void) {
    if (!me)
        return;
    int in = LD(me->run); // not left to sh_unlock: jit_in can come back here, and done must not go backwards
    ST(me->doing_msg, 1);
    if (in)
        jit_out();
    pthread_mutex_lock(&me->mu);
    u32 g[256], n = me->n, all = me->all, t = me->sent;
    u64 gpa[256];
    memcpy(g, me->g, n * 4);
    memcpy(gpa, me->gpa, n * 8);
    me->n = me->all = 0;
    ST(me->pend, 0);
    pthread_mutex_unlock(&me->mu);
    sh_lock();
    if (all) {
        st_all_wipes++;
        for (u32 a = 0; a < NAREAS; a++)
            for (u32 i = 0; i < published[a]; i++) {
                Block *b = &blocks[pub[a * AREA_BLOCKS + i]];
                if (!b->dead)
                    kill_block(b);
            }
    } else
        for (u32 k = 0; k < n; k++)
            kill_granule(g[k], gpa[k]);
    sh_unlock();
    sync_changes();
    if (all)
        for (u32 k = 0; k < nwp; k++)
            unprotect(wp_list[k]);
    else
        for (u32 k = 0; k < n; k++)
            unprotect(g[k]);
    ST(me->done, t);
    ST(me->doing_msg, 0);
    if (in)
        jit_in();
}
void jit_out(void) {
    if (me)
        ST(me->run, 0);
}
void jit_in(void) {
    if (!me)
        return;
    for (;;) {
        if (LD(sh_flushing)) {
            flush_wait();
            continue;
        }
        u32 ep = LD(sh_epoch);
        if (me->flushed_epoch != ep)
            clear_flush_core(cpus[me - core], ep);
        if (LD(me->pend)) {
            messages();
            continue;
        }
        ST(me->run, 1);
        if (!LD(sh_flushing) && LD(sh_epoch) == ep)
            break;
        ST(me->run, 0);
    }
}
void jit_poll(CPU *c) {
    if (LD(sh_flushing)) {
        int in = me && LD(me->run);
        if (in)
            jit_out();
        flush_wait();
        if (in)
            jit_in();
    }
    if (LD(me->pend))
        messages();
    if (LD(me->remap))
        ST(me->remap, 0), mmu_reset(c);
}
void jit_remap(void) {
    for (int k = 0; k < ncpu; k++)
        if (&core[k] != me)
            ST(core[k].remap, 1), ST(cpus[k]->irq, 1);
}
/* The cores in set forget their code from the granule. */
static void evict(u64 g, u32 set, u64 pa) {
    u32 t[MAXCPU], skip = 0;
    for (int k = 0; k < ncpu; k++)
        if (set >> k & 1) {
            Core *o = &core[k];
            if (!LD(o->run) && !LD(o->doing_msg) && !LD(o->sh_active)) {
                skip |= 1u << k;
                continue;
            }
            pthread_mutex_lock(&o->mu);
            if (o->n < 256)
                o->gpa[o->n] = pa, o->g[o->n++] = g;
            else
                o->all = 1;
            t[k] = ++o->sent;
            ST(o->pend, 1);
            pthread_mutex_unlock(&o->mu);
            ST(cpus[k]->irq, 1);
        }
    int in = LD(me->run);
    if (in)
        jit_out();
    if (skip) {
        sh_lock();
        kill_granule(g, pa);
        sync_changes();
        for (int k = 0; k < ncpu; k++)
            if (skip >> k & 1)
                give_up(g, 1u << k);
        sh_unlock();
    }
    for (int k = 0; k < ncpu; k++)
        if ((set & ~skip) >> k & 1) {
            for (u32 n = 0; (LD(core[k].run) || LD(core[k].doing_msg) || LD(core[k].sh_active)) && (s32)(LD(core[k].done) - t[k]) < 0; n++)
                if (n & 255)
                    __builtin_arm_yield();
                else if (n > 20000)
                    sched_yield();
            /* The page stays protected until its code is gone: a core's own writes must be noticed too. One that dealt
             * with the message has given up its bit, and may have set it again since. */
            if ((s32)(LD(core[k].done) - t[k]) >= 0 || !LD(core[k].pend))
                continue;
            sh_lock(); // it went out without looking: its code goes here, before its bit does
            pthread_mutex_lock(&core[k].mu);
            if ((s32)(core[k].done - t[k]) < 0 && core[k].pend) {
                kill_granule(g, pa);
                sync_changes();
                give_up(g, 1u << k);
            }
            pthread_mutex_unlock(&core[k].mu);
            sh_unlock();
        }
    if (in)
        jit_in();
}
/* The caller holds sh_mu, is out of the VM, and this core's run may be 0. */
static u32 stop_cores_locked(void) {
    // Close the entry gate before any core can observe the new epoch.
    ST(sh_flushing, 1);
    u32 ep = __atomic_add_fetch(&sh_epoch, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&sh_mu);
    int myid = me ? (int)(me - core) : 0;
    for (int k = 0; k < ncpu; k++)
        if (k != myid && cpus[k])
            ST(cpus[k]->irq, 1);
    for (int k = 0; k < ncpu; k++)
        if (k != myid && cpus[k]) {
            for (u32 n = 0; LD(core[k].run); n++) {
                if (n & 255)
                    __builtin_arm_yield();
                else {
                    sched_yield();
                    if (!(n & 0x3fff))
                        hv_kick();
                }
            }
        }
    pthread_mutex_lock(&sh_mu);
    return ep;
}
static void start_area(int a) {
    alloc_area = a;
    alloc_p = area_p[a] = (u32 *)(SH_BASE + S_CODE(a));
    alloc_end = area_end[a];
    a_blk = a * AREA_BLOCKS;
    a_lnk = a * AREA_LINKS;
    a_map = a * AREA_MAPS;
    cblk_used[a] = a * (CBLK_WORDS / NAREAS);
    CHUNKS->n[a] = 0;
}
static void revive_reset(void);
void jit_reset_heat(CPU *c);
static void flush_locked_reset(CPU *c, int reset_all) {
    if (nblocks)
        st_flush++;
    u32 ep = stop_cores_locked();
    if (reset_all) {
        jit_reset_heat(c);
        revive_reset();
    }
    int fresh = !area_p[0]; // anonymous pages already read as zero on first initialization
    for (int k = 0; k < NAREAS; k++)
        area_p[k] = (u32 *)(SH_BASE + S_CODE(k));
    memset(CHUNKS->n, 0, sizeof CHUNKS->n);
    start_area(0);
    nblocks = 0;
    if (!fresh) {
        memset(CROSS_LINKS, 0, MAXLINKS / 8);
        memset(hash, 0, HASH * 4);
        memset(klinks, 0, 4096 * 4);
        memset(vpn_code, 0, 1 << 17);
        memset(PA_CODE, 0, 1 << 21);
    }
    for (u32 a = 0; a < NAREAS; a++) {
        for (u32 k = 0; k < published[a]; k++) {
            Block *b = &blocks[pub[a * AREA_BLOCKS + k]];
            pages[b->pa0 >> 12] = 0;
            if (BPA1(b) != ~0ull)
                pages[BPA1(b) >> 12] = 0, xhead[BPA1(b) >> hv_gs] = 0;
        }
        area_links[a] = published[a] = 0;
    }
    if (me) {
        clear_flush_core(cpu, ep); // wp_list stays: the pages are still protected
    }
    ST(sh_flushing, 0);
}
static void flush_locked(void) {
    flush_locked_reset(NULL, 0);
}
static void shadow_reset(CPU *c) {
    u64 *rs = (u64 *)((u8 *)c + E_RS);
    for (int i = 0; i < RS_SIZE / 8; i += 2)
        rs[i] = 1ull << 47; // matches no return address
    c->rsp_shadow = c->rs_hi - 16;
}

static Block *lookup(u64 va, u64 pa0, u64 pa1);
static Block *lookup_lockfree(u64 va, u64 pa0, u64 pa1);
// Chunks are sorted within each area, even after the ring wraps.
static int reserve_chunk_locked(void) {
    u32 nchunk = CHUNKS->n[alloc_area];
    if (alloc_end - alloc_p < MIN_CHUNK || nchunk >= AREA_CHUNKS)
        return 0;
    u32 ci = alloc_area * AREA_CHUNKS + nchunk;
    u32 *s = alloc_p, n = alloc_end - s;
    if (n > CHUNK_WORDS)
        n = CHUNK_WORDS;
    alloc_p = area_p[alloc_area] = s + n;
    chunks[ci] = (Chunk){.lo = s, .hi = s + n};
    CHUNKS->c[ci] = (ChunkSh){.lo = (u32)((u8 *)s - SH_BASE), .hi = (u32)((u8 *)(s + n) - SH_BASE)};
    __atomic_store_n(&CHUNKS->n[alloc_area], nchunk + 1, __ATOMIC_RELEASE);
    p = s, code_end = s + n, t_chunk = ci;
    __atomic_fetch_add(&st_chunks, 1, __ATOMIC_RELAXED);
    return 1;
}
static void chunk_add(u32 ci, u32 idx) {
    Chunk *ch = &chunks[ci];
    ChunkSh *sc = &CHUNKS->c[ci];
    if (ch->nblk == ch->cap) {
        u32 nc = ch->cap ? ch->cap * 2 : 64;
        u32 a = ci / AREA_CHUNKS;
        u32 *old = ch->blk, bo = cblk_used[a];
        if (bo + nc > (a + 1) * (CBLK_WORDS / NAREAS))
            abort();
        u32 *nv = CBLK + bo;
        cblk_used[a] += nc;
        if (ch->nblk)
            memcpy(nv, old, ch->nblk * 4);
        __atomic_store_n(&sc->blk, (u32)S_CBLK + bo * 4, __ATOMIC_RELEASE);
        ch->blk = nv;
        ch->cap = nc;
    }
    ch->blk[ch->nblk] = idx;
    __atomic_store_n(&sc->nblk, ch->nblk + 1, __ATOMIC_RELEASE);
    ch->nblk++;
}
/* The caller holds sh_mu, is out of the VM, and has reserved entries for the block. */
static void publish_locked(Block *b, u32 idx, u32 first_link, u32 last_link, u32 ci) {
    for (u32 k = first_link; k < last_link; k++) {
        links[k].orig = *LSLOT(&links[k]);
    }
    u64 va = b->va, pa0 = b->pa0;
    b->pnext = pages[pa0 >> 12];
    pages[pa0 >> 12] = idx + 1;
    for (int k = 0; k < 1 + (BPA1(b) != ~0ull); k++) {
        u64 pp = k ? BPA1(b) : pa0;
        if (k)
            xnext[idx] = xhead[pp >> hv_gs], xhead[pp >> hv_gs] = idx + 1;
        mark_vpn(va + k * 4096);
        PA_CODE[pp >> 17] |= 1u << (pp >> 12 & 31);
    }
    u32 h = block_hash(va, pa0, b->cpl, b->reloc);
    chunk_add(ci, idx);
    record_block(idx, last_link - first_link);
    publish_hash(idx, h);
    __atomic_store_n(&nblocks, nblocks + 1, __ATOMIC_RELEASE);
}
static size_t code_used(void) {
    if (!alloc_p)
        return 0;
    size_t u = 0;
    for (int k = 0; k < NAREAS; k++)
        u += (u8 *)area_p[k] - (u8 *)(SH_BASE + S_CODE(k));
    return u;
}
static void reserve_batches_locked(u32 nb) {
    if (t_blk_end - t_blk < nb) {
        u32 n = (alloc_area + 1) * AREA_BLOCKS - a_blk, want = nb > BLK_BATCH ? nb : BLK_BATCH;
        if (n > want)
            n = want;
        t_blk = a_blk, t_blk_end = a_blk + n, a_blk += n;
    }
    u32 lneed = nb * LNK_MARGIN, lslice = lneed * 16 > LNK_BATCH ? lneed * 16 : LNK_BATCH; // the last lneed of a slice are left over: not too many
    if (t_lnk_end - t_lnk < lneed) {
        u32 n = (alloc_area + 1) * AREA_LINKS - a_lnk, want = lslice;
        if (n > want)
            n = want;
        t_lnk = a_lnk, t_lnk_end = a_lnk + n, a_lnk += n;
    }
    u32 mneed = nb * MAP_MARGIN, mslice = mneed * 16 > MAP_BATCH ? mneed * 16 : MAP_BATCH;
    if (t_map_end - t_map < mneed) {
        u32 n = (alloc_area + 1) * AREA_MAPS - a_map, want = mslice;
        if (n > want)
            n = want;
        t_map = a_map, t_map_end = a_map + n, a_map += n;
    }
}
// Only adjacent code areas are within AArch64 B/BL range. Recheck stale
// candidates after ordinary unlink/relink, retaining unrelated live edges.
static u32 repair_links(u32 area) {
    u32 restored = 0;
    u32 *lo = NULL, *hi = NULL;
    for (u32 a = area ? area - 1 : 0; a < NAREAS && a <= area + 1; a++) {
        for (u32 w = a * (AREA_LINKS / 64); w < (a + 1) * (AREA_LINKS / 64); w++) {
            u64 bits = CROSS_LINKS[w], keep = 0;
            if (!bits)
                continue;
            for (; bits; bits &= bits - 1) {
                Link *l = &links[w * 64 + __builtin_ctzll(bits)];
                if (!l->to)
                    continue;
                u32 dst = (l->to - 1) / AREA_BLOCKS;
                if (dst == a)
                    continue;
                if (a == area)
                    detach_link(cpu, &blocks[l->to - 1], l);
                else if (dst == area) {
                    // Link IDs usually follow emission order. Combine nearby
                    // stores while stopped, never flushing a large sparse gap.
                    u32 *at = LSLOT(l);
                    __atomic_store_n(at, l->orig, __ATOMIC_RELEASE);
                    if (lo && (at < lo || at - hi > 16)) {
                        sys_icache_invalidate(lo, (u8 *)hi - (u8 *)lo);
                        lo = NULL;
                    }
                    if (!lo)
                        lo = at, hi = at + 1;
                    else if (at >= hi)
                        hi = at + 1;
                    restored++;
                    l->to = l->prev = l->next = 0;
                } else
                    keep |= bits & -bits;
            }
            CROSS_LINKS[w] = keep;
        }
    }
    if (lo)
        sys_icache_invalidate(lo, (u8 *)hi - (u8 *)lo);
    return restored;
}
static void evict_area_locked(u32 area) {
    u64 t0 = host_ns();
    u32 ep = stop_cores_locked();
    u64 stopped = host_ns();
    u32 nb = published[area], nl = 0, nk = 0, restored = 0;
    u32 *ids = pub + area * AREA_BLOCKS;
    // KLINKS also contains unpatched links, which unlink1 leaves on the chain.
    // Interleave independent chains to overlap cache misses on scattered links.
    enum { LANES = 16 };
    for (u32 h = 0; h < 4096; h += LANES) {
        u32 *cursor[LANES], active = 0;
        for (u32 k = 0; k < LANES; k++)
            if (klinks[h + k])
                cursor[active++] = &klinks[h + k];
        while (active) {
            for (u32 k = active; k--;) {
                u32 *q = cursor[k], i = *q - 1;
                if (*q == ~0u) {
                    cursor[k] = cursor[--active];
                    continue;
                }
                nk++;
                if (i / AREA_LINKS == area)
                    *q = links[i].knext;
                else
                    cursor[k] = &links[i].knext;
            }
        }
        for (u32 k = 0; k < LANES; k++)
            if (klinks[h + k] == ~0u)
                klinks[h + k] = 0;
    }
    u64 kernel = host_ns();
    restored = repair_links(area);
    u64 patched = host_ns();
    nl = area_links[area];
    for (u32 k = 0; k < nb; k++) {
        u32 i = ids[k];
        Block *b = &blocks[i];
        Back prev = back[i];
        if (prev.hash) { // 0: died and left the chain, see unhash
            *BACK_HASH(prev.hash) = b->hnext;
            if (b->hnext)
                back[b->hnext - 1].hash = prev.hash;
        }
        if (prev.page)
            *BACK_PAGE(prev.page) = b->pnext;
        if (b->pnext)
            back[b->pnext - 1].page = prev.page;
        if (BPA1(b) != ~0ull) {
            if (xback[i])
                *xback[i] = xnext[i];
            if (xnext[i])
                xback[xnext[i] - 1] = xback[i];
        }
    }
    u64 repaired = host_ns();
    area_links[area] = 0;
    nblocks -= nb;
    published[area] = 0;
    start_area(area);
    clear_flush_core(cpu, ep);
    ST(sh_flushing, 0);
    u64 done = host_ns();
    fprintf(stderr, "jit: evicted area %u: %u blocks, %u links, %.3f ms (stop %.3f, kernel %.3f [%u links], repair %.3f [%u slots, links %.3f, chains %.3f], cleanup %.3f)\n",
            area, nb, nl, (done - t0) / 1e6, (stopped - t0) / 1e6, (kernel - stopped) / 1e6, nk,
            (repaired - kernel) / 1e6, restored, (patched - kernel) / 1e6, (repaired - patched) / 1e6, (done - repaired) / 1e6);
}
static int reserve_area_locked(u32 nb) {
    u32 end = alloc_area + 1;
    // Another core may have advanced while this one finished its private chunk.
    if (p && t_chunk / AREA_CHUNKS != (u32)alloc_area)
        drop_reservations();
    if (a_blk + nb > end * AREA_BLOCKS || a_lnk + nb * LNK_MARGIN > end * AREA_LINKS ||
        a_map + nb * MAP_MARGIN > end * AREA_MAPS)
        return 0;
    return (p && code_end - p >= MIN_CHUNK) || reserve_chunk_locked();
}
static void translate_reserve(u32 nb) {
    if (!reserve_area_locked(nb)) {
        drop_reservations();
        int next = (alloc_area + 1) % NAREAS;
        if (CHUNKS->n[next])
            evict_area_locked(next);
        else
            start_area(next);
        if (!reserve_area_locked(nb)) {
            fprintf(stderr, "jit: code cache full after area rotation, wiped: %u blocks\n", nblocks);
            flush_locked();
            if (!reserve_area_locked(nb))
                abort();
        }
    }
    reserve_batches_locked(nb);
    t_res_epoch = LD(sh_epoch);
}
#if 0
#include "store.h"
#endif
static void count_pa_other(u64 va, u64 pa0) { // under sh_mu, after a miss; prunes dead blocks as it goes
    int found = 0;
    for (u32 *q = &pages[pa0 >> 12]; *q;) {
        Block *b = &blocks[*q - 1];
        if (b->dead) {
            prune_page(b, q);
            continue;
        }
        if (b->pa0 == pa0 && b->va != va)
            found = 1;
        q = &b->pnext;
    }
    st_pa_match_va_diff += found;
}
typedef struct {
    Block *b;
    u32 idx, first_link, last_link, ci, n;
    u64 va, pa0;
    int skip, pi, revived;
    u32 rel0, nrel;
    Block *dup;
} Pending;
#include "revive.h"

/* Decodes and emits one block. Returns 1, 0 if the first instruction needs a page that is not there, or -1 for a
 * speculative block whose first bytes do not decode. The caller protects the page and publishes the block. */
static int emit_block(u64 va, u64 pa0, u64 pa1, const u8 *bytes, u8 *pg, u8 *pg2, int hot, int spec, Pending *po) {
    CPU *c = cpu;
    int n = 0, crosses = 0;
    u32 lo = va & 4095, hi = lo;
    page_va = va & ~4095ull;
    high = va >> 63 && !tcpl;
    for (u64 a = va; n < MAXINSN;) {
        u32 off = a & 4095;
        Insn *i = &insn[n];
        int l = off <= 4096 - 15 ? x86_decode_mode(i, pg + off, 15, tmode) : x86_decode_mode(i, pg + off, 4096 - off, tmode);
        if (l == 0) { // runs into the next page
            if (n)
                break;
            if (spec)
                return -1;
            if (pa1 == ~0ull) // the rest is on a page that is not there yet: no block, or it would stay one that only faults
                return 0;
            l = x86_decode_mode(i, bytes, 15, tmode);
            crosses = 1;
        }
        if (spec && !n && l <= 0)
            return -1;
        int span = l > 0 ? l : (4096 - off < 15 ? 4096 - off : 15);
        if (l <= 0) { // the interpreter raises the exception
            memset(i, 0, sizeof *i);
            l = i->len = 1;
            i->op = O_UD;
        }
        iva[n++] = a;
        if (off < lo)
            lo = off;
        if (off + span > hi)
            hi = off + span;
        a += l;
        if (i->op == O_JMP && !crosses && !hot) { // follow forward jumps inside the page
            u64 t = a + i->imm;
            if (t > iva[n - 1] && (t & ~4095ull) == page_va && (t & 4095) <= 4096 - 15 && n < MAXINSN / 2) {
                a = t;
                continue;
            }
        }
        if (ends(i) || crosses || (a & ~4095ull) != page_va || (hot && stores(i)))
            break;
    }
    /* Flags needed after each instruction, from the last to the first. */
    seen_lo = lo, seen_hi = hi;
    Insn *z = &insn[n - 1];
    u64 end = iva[n - 1] + z->len;
    int f = FALL;
    if (hot)
        ;
    else if (!crosses && z->op == O_JMP)
        f = live_at(pg, end + z->imm, 1);
    else if (!crosses && !ends(z))
        f = live_at(pg, end, 1);
    for (int k = n - 1; k >= 0; k--) {
        int use, def;
        lv[k] = f;
        if (insn[k].op == O_JCC || insn[k].op == O_LOOP) {
            taken_live[k] = crosses || hot || insn[k].osz == 2 ? FALL : live_at(pg, iva[k] + insn[k].len + insn[k].imm, 1);
            f |= taken_live[k];
        }
        fl_info(&insn[k], &use, &def);
        if (!jitable(&insn[k]))
            use = FALL, def = 0;
        f = (f & ~def) | use;
    }
    u32 idx = t_blk++, ci = t_chunk;
    Block *b = blk = &blocks[idx];
    memset(b, 0, sizeof *b);
    user_base = c->reloc_enabled && tcpl == 3 && tmode == 8;
    b->reloc = user_base && !hot && !crosses;
    // A truncated target is not translation invariant.
    for (int k = 0; k < n && b->reloc; k++)
        if (insn[k].op == O_LOOP && insn[k].osz == 2)
            b->reloc = 0;
    b->cpl = tcpl, b->mode = tmode, b->env = block_env(c);
    b->va = va, b->pa0 = pa0, b->pa1p = crosses ? PA1P(pa1) : ~0u, b->codew = CODE_W(p), b->map = t_map, b->lo = seen_lo, b->hi = seen_hi > 4096 ? 4096 : seen_hi;
    e(0xd503201f); // NOP: kill_block may replace this first word
    nouts = nrel = 0;
    va_dep = hot;
    cinv = 1;
    pfbool = 0;
    u32 first_link = t_lnk, *copy = 0;
    if (hot) { // compares the guest's bytes with the translated ones
        movi(16, va);
        copy = p;
        e(0x10000000u | 17); // adr x17
        movi(18, end - va);
        b_rt(vm_check, 1);
        Out *o = out(4, va, 0);
        o->from[o->nfrom++] = p;
        cbz(1, 1, 17);
    }
    run_off = 0;
    avx_checked = yzero = 0;
    for (int k = 0; k < n; k++) {
        I = &insn[k];
        live = lv[k];
        next_va = iva[k] + I->len;
        interp_out = 0;
        u32 map0 = t_map, own = !run_off, *arm0 = p;
        if (!run_off)
            maps[t_map++] = (Map){(u32)(p - BCODE(b)), iva[k] & 4095, cinv};
        if (!jitable(I)) {
            fixc(1);
            guest_va(1, 16, iva[k]);
            movi(17, EX_INTERP);
            b_rt(vm_exit, 0);
            break;
        }
        int m = I->op == O_PUSH || I->op == O_POP ? stack_run(k, n) :
                I->op == O_X87 ? x87_run(k, n) :
                I->op == O_SSE && I->opc == 0x4cb ? sha256_fuse(k, n) : 0;
        if (I->op != O_X87 && (m > 1 || run_off))
            maps[t_map - 1].cinv |= MAP_NO_PF;
        if (m) {
            k += m - 1;
            I = &insn[k];
            live = lv[k];
            next_va = iva[k] + I->len;
        } else {
            if (I->op == O_X87)
                x87_count(0, 1);
            one(k, k == n - 1);
        }
        // Without a note, a place belongs to the one before. The block's first word can always trap (kill_block).
        if (own && !m && k && map0 > b->map && !may_fault(arm0, p))
            t_map = map0;
        if (k == n - 1 && !ends(I)) {
            if (live & FC)
                fixc(1);
            emit_link(tmode == 4 ? (u32)next_va : next_va, 0);
        }
    }
    b->nmap = t_map - b->map;
    emit_outs();
    t_map = b->map + b->nmap; // the exits cannot fault
    if (hot) {
        patch_adr(copy, p);
        int len = end - va, in0 = 4096 - (va & 4095);
        u8 *t = (u8 *)p;
        memcpy(t, pg + (va & 4095), len < in0 ? len : in0);
        if (len > in0)
            memcpy(t + in0, pg2, len - in0);
        p += (len + 3) / 4;
    }
    b->ncode = p - BCODE(b);
    u32 last_link = t_lnk;
    st_insn += n;
    st_blocks[tcpl]++;
    st_bytes[tcpl] += b->ncode * 4;
    po->b = b, po->idx = idx, po->first_link = first_link, po->last_link = last_link, po->ci = ci, po->n = n;
    po->va = va, po->pa0 = pa0, po->skip = 0, po->dup = 0;
    po->pi = b->reloc || (tcpl == 3 && !hot && !crosses && !va_dep);
    po->revived = 0, po->rel0 = 0, po->nrel = nrel;
    return 1;
}

static int succ_one(u64 *out, int ns, int max, u64 t, u64 page_va) {
    if (tmode == 4)
        t = (u32)t;
    if ((t & ~4095ull) != page_va || (t & 4095) > 4096 - 15)
        return ns;
    if (ns < max)
        out[ns++] = t;
    return ns;
}
/* Blocks reachable directly from this one inside its page, for the batch translator. */
static int collect_succ(int n, u64 page_va, u64 *out, int max) {
    int ns = 0;
    for (int k = 0; k < n; k++) {
        Insn *i = &insn[k];
        u64 nv = iva[k] + i->len;
        u64 target = nv + i->imm;
        if (tmode == 4)
            target = (u32)target;
        if (i->op == O_JCC) {
            ns = succ_one(out, ns, max, target, page_va);
            if (k == n - 1 && i->osz != 2)
                ns = succ_one(out, ns, max, nv, page_va);
        } else if (i->op == O_LOOP) {
            if (i->osz == 2)
                target = (u16)target;
            ns = succ_one(out, ns, max, target, page_va);
            if (i->osz == 2)
                ns = succ_one(out, ns, max, (u16)nv, page_va);
            else if (k == n - 1)
                ns = succ_one(out, ns, max, nv, page_va);
        } else if (i->op == O_JMP) {
            if (k == n - 1)
                ns = succ_one(out, ns, max, target, page_va);
        } else if (i->op == O_CALL) {
            ns = succ_one(out, ns, max, target, page_va);
            ns = succ_one(out, ns, max, nv, page_va);
        } else if (i->op == O_CALLI)
            ns = succ_one(out, ns, max, nv, page_va);
        else if (i->op == O_SYS && i->opc == 0x122 && i->reg == 3)
            ns = succ_one(out, ns, max, nv, page_va);
        if (k == n - 1 && !ends(i) && i->op != O_JCC && i->op != O_LOOP)
            ns = succ_one(out, ns, max, nv, page_va);
    }
    return ns;
}
/* Links a fresh block to itself; the batch's single icache invalidation covers the patched slot. Not to another block, not even one of
 * the same batch: vm_miss flushes only the block that it links to, and a core could go on from there to one that nobody flushed in
 * the VM. */
static void link_fresh(Link *l, Block *b) {
    if (!can_patch(l, b) || !branch_fits(LSLOT(l), BCODE(b)))
        return;
    u32 zero = 0;
    if (!__atomic_compare_exchange_n(&l->to, &zero, ~0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    in_lock(b);
    if (__atomic_load_n(&b->dead, __ATOMIC_ACQUIRE)) {
        in_unlock(b);
        __atomic_store_n(&l->to, 0, __ATOMIC_RELEASE);
        return;
    }
    l->next = b->in, l->prev = 0;
    if (b->in)
        LINKS[b->in - 1].prev = l - LINKS + 1;
    b->in = l - LINKS + 1;
    note_cross(l, b);
    s64 d = BCODE(b) - LSLOT(l);
    u32 o = *LSLOT(l);
    *LSLOT(l) = (o & 0xfc000000u) | ((u32)d & 0x3ffffffu);
    __atomic_store_n(&l->to, (u32)(b - BLOCKS) + 1, __ATOMIC_RELEASE);
    in_unlock(b);
}
static void trace_block(Block *b, u32 idx, int n) {
    CPU *c = cpu;
    static u64 trace_page = ~0ull;
    if (trace_page == ~0ull)
        trace_page = getenv("TRACEPAGE") ? strtoull(getenv("TRACEPAGE"), 0, 16) : 0;
    static const char *trace_proc;
    static int tp_init;
    if (!tp_init)
        tp_init = 1, trace_proc = getenv("TRACEPROC");
    char pn[16] = "";
    if (trace_proc && tcpl == 3)
        hv_proc_name(c, pn);
    if ((trace_page && b->va >> 12 == trace_page) || (trace_proc && tcpl == 3 && !strcmp(pn, trace_proc))) { // TRACEPAGE=hex page number: the x86 bytes and the ARM code of its blocks
        fprintf(stderr, "jit: TBLOCK %llx %d insns %u arm\n", b->va, n, b->ncode);
        fprintf(stderr, "jit: X86");
        for (u32 k = b->lo; k < b->hi && k < 4096; k++)
            fprintf(stderr, " %02x", c->ram[(b->pa0 & ~4095ull) + k]);
        fprintf(stderr, "\njit: ARM");
        for (u32 k = 0; k < b->ncode; k++)
            fprintf(stderr, " %08x", BCODE(b)[k]);
        fputc('\n', stderr);
    }
    if (jit_trace) {
        fprintf(stderr, "jit: block %u: rip %llx pa %llx, %d instructions, %u ARM at %llx\n", idx, b->va, b->pa0, n, b->ncode, (u64)BCODE(b) + delta);
        if (jit_trace > 1) {
            for (u32 k = 0; k < b->ncode; k++) {
                if (k % 8 == 0)
                    fprintf(stderr, k ? "\njit: " : "jit: ");
                fprintf(stderr, "%s%08x", k % 8 ? " " : "", BCODE(b)[k]);
            }
            fputc('\n', stderr);
        }
    }
}
/* Cold miss on a non-hot page: translate the entry and the blocks reachable inside the same page as one batch. */
static Block *translate_batch(u64 va, u64 pa0, u8 *pg, u32 ep, u64 t0, u32 *ep_out, int *retry) {
    Pending pend[MAXBATCH];
    u64 cand[MAXBATCH];
    u32 np = 0, nc = 0, b_nrel = 0;
    int any_emit = 0;
    u64 page = va & ~4095ull, page_pa = pa0 & ~4095ull;
    u32 *batch0 = p, tb0 = t_blk, tl0 = t_lnk, tm0 = t_map;
    cand[nc++] = va;
    for (u32 head = 0; head < nc && np < MAXBATCH; head++) {
        u64 cva = cand[head], cpa = page_pa | (cva & 4095);
        if (code_end - p < MIN_CHUNK || t_blk >= t_blk_end || t_lnk_end - t_lnk < LNK_MARGIN || t_map_end - t_map < MAP_MARGIN)
            break;
        if (cva != va && lookup_lockfree(cva, cpa, ~0ull))
            continue;
        if (revive_try(cva, cpa, pg, 0, &pend[np])) {
            for (u32 l = pend[np].first_link; l < pend[np].last_link; l++) {
                Link *lk = &links[l];
                if (lk->far_)
                    continue;
                u64 t = lk->target + (lk->reloc ? page : 0);
                if ((t & ~4095ull) != page || (t & 4095) > 4096 - 15)
                    continue;
                int seen = 0;
                for (u32 q = 0; q < nc; q++)
                    if (cand[q] == t) {
                        seen = 1;
                        break;
                    }
                if (!seen && nc < MAXBATCH)
                    cand[nc++] = t;
            }
            np++;
            continue;
        }
        int st = emit_block(cva, cpa, ~0ull, 0, pg, 0, 0, cva != va, &pend[np]);
        if (st < 0)
            continue;
        if (st == 0) {
            if (cva == va) {
                st_ns += host_ns() - t0;
                return 0;
            }
            continue;
        }
        if (b_nrel + nrel <= (u32)(sizeof batch_rel / sizeof *batch_rel)) {
            memcpy(batch_rel + b_nrel, rel, nrel * sizeof *rel);
            pend[np].rel0 = b_nrel;
            pend[np].nrel = nrel;
            b_nrel += nrel;
        } else {
            pend[np].rel0 = 0;
            pend[np].nrel = ~0u;
        }
        any_emit = 1;
        u64 succ[MAXINSN * 3];
        int ns = collect_succ(pend[np].n, page, succ, MAXINSN * 3);
        for (int j = 0; j < ns; j++) {
            u64 t = succ[j];
            int seen = 0;
            for (u32 q = 0; q < nc; q++)
                if (cand[q] == t) {
                    seen = 1;
                    break;
                }
            if (!seen && nc < MAXBATCH)
                cand[nc++] = t;
        }
        np++;
    }
    if (!np) {
        st_ns += host_ns() - t0;
        return 0;
    }
    u8 pg_snap[4096];
    if (any_emit && !jit_no_revive)
        memcpy(pg_snap, pg, 4096);
    sh_lock();
    if (LD(sh_epoch) != ep) {
        drop_reservations();
        sh_unlock();
        *retry = 1;
        return 0;
    }
    if (LD(me->pend) || !(LD(gmask[pa0 >> hv_gs]) & mybit)) {
        p = batch0, t_blk = tb0, t_lnk = tl0, t_map = tm0;
        sh_unlock();
        *retry = 1;
        return 0;
    }
    for (u32 k = 0; k < np; k++) {
        Block *dup = lookup(pend[k].va, pend[k].pa0, ~0ull);
        if (!dup)
            continue;
        if (!k) {
            p = batch0, t_blk = tb0, t_lnk = tl0, t_map = tm0;
            sh_unlock();
            *ep_out = ep;
            st_ns += host_ns() - t0;
            return dup;
        }
        pend[k].skip = 1;
        pend[k].dup = dup;
    }
    for (u32 k = 0; k < np; k++) {
        if (pend[k].skip)
            continue;
        if (!pend[k].revived && any_emit)
            revive_put(&pend[k], pg_snap, 0, pend[k].pi, &batch_rel[pend[k].rel0], pend[k].nrel);
        for (u32 l = pend[k].first_link; l < pend[k].last_link; l++)
            links[l].orig = *LSLOT(&links[l]);
    }
    for (u32 k = 0; k < np; k++) {
        if (pend[k].skip)
            continue;
        Block *b = pend[k].b;
        for (u32 l = pend[k].first_link; l < pend[k].last_link; l++) {
            Link *lk = &links[l];
            if (lk->far_)
                continue;
            if (pend[k].va == lk->target + (lk->reloc ? page : 0))
                link_fresh(lk, b);
        }
    }
    sys_icache_invalidate(batch0, (size_t)(p - batch0) * 4);
    __atomic_fetch_add(&fresh, 1, __ATOMIC_SEQ_CST);
    u32 nb0 = nblocks, npub = 0;
    for (u32 k = 0; k < np; k++) {
        if (pend[k].skip)
            continue;
        Block *b = pend[k].b;
        u32 idx = pend[k].idx;
        u64 bpa0 = b->pa0;
        b->pnext = pages[bpa0 >> 12];
        pages[bpa0 >> 12] = idx + 1;
        mark_vpn(b->va);
        PA_CODE[bpa0 >> 17] |= 1u << (bpa0 >> 12 & 31);
        chunk_add(pend[k].ci, idx);
        record_block(idx, pend[k].last_link - pend[k].first_link);
        npub++;
    }
    for (u32 k = 0; k < np; k++) {
        if (pend[k].skip)
            continue;
        Block *b = pend[k].b;
        u32 h = block_hash(b->va, b->pa0, b->cpl, b->reloc);
        publish_hash(pend[k].idx, h);
    }
    __atomic_store_n(&nblocks, nb0 + npub, __ATOMIC_RELEASE);
    sh_unlock();
    *ep_out = ep;
    st_ns += host_ns() - t0;
    for (u32 k = 0; k < np; k++)
        if (!pend[k].skip)
            trace_block(pend[k].b, pend[k].idx, pend[k].n);
    return pend[0].b;
}
static Block *translate(u64 va, u64 pa0, u64 pa1, const u8 *bytes, u32 *ep_out, int *retry) {
    CPU *c = cpu;
    *retry = 0;
    if (t_res_epoch != LD(sh_epoch))
        drop_reservations();
    // Only user code: kernel blocks can change CR3/CR0/CR4 mid-page, and a prelinked fresh block would bypass the new mapping.
    int maybe_batch = !jit_no_batch && tcpl == 3 && pa1 == ~0ull && heat_get(pa0 >> hv_gs) < HOT;
    u32 need = maybe_batch ? MAXBATCH : 1;
    if (!p || code_end - p < MIN_CHUNK || t_blk_end - t_blk < need || t_lnk_end - t_lnk < (u64)need * LNK_MARGIN ||
        t_map_end - t_map < (u64)need * MAP_MARGIN) {
        sh_lock();
        translate_reserve(need);
        u32 ep = t_res_epoch;
        sh_unlock();
        if (!p || t_res_epoch != ep || LD(sh_epoch) != ep) {
            *retry = 1;
            return 0;
        }
    }
    u32 ep = t_res_epoch;
    u8 *pg = c->ram + (pa0 & ~4095ull);
    u64 t0 = host_ns();
    int hot = heat_get(pa0 >> hv_gs) >= HOT || (pa1 != ~0ull && heat_get(pa1 >> hv_gs) >= HOT);
    if (!hot) { // unconditional when !hot so a concurrent heat bump cannot leave pg unprotected
        protect(pa0);
        if (pa1 != ~0ull)
            protect(pa1);
    }
    if (maybe_batch && !hot)
        return translate_batch(va, pa0, pg, ep, t0, ep_out, retry);
    u8 snap[4096 + 16], both[15];
    u8 *pg2 = pa1 != ~0ull ? c->ram + (pa1 & ~4095ull) : 0;
    if (hot) { // one look at the guest's bytes for both the code and its copy to compare against
        memcpy(snap, pg, 4096);
        if (pa1 != ~0ull)
            memcpy(snap + 4096, pg2, 16);
        pg = snap, pg2 = snap + 4096;
    }
    if (pa1 != ~0ull && (va & 4095) > 4096 - 15) {
        int k = 4096 - (va & 4095);
        memcpy(both, pg + (va & 4095), k), memcpy(both + k, pg2, 15 - k);
        bytes = both;
    }
    Pending po;
    if (!revive_try(va, pa0, pg, hot, &po)) {
        int st = emit_block(va, pa0, pa1, bytes, pg, pg2, hot, 0, &po);
        if (st <= 0) {
            if (st == 0)
                st_ns += host_ns() - t0;
            return 0;
        }
        if (!hot && !jit_no_revive && BPA1(po.b) == ~0ull && po.b->hi <= 4096 && po.b->lo < po.b->hi) {
            u32 off = (u32)(va & 4095);
            u32 copy_hi = off + 16 > 4096 ? 4096 : off + 16;
            if (po.b->hi > copy_hi)
                copy_hi = po.b->hi;
            memcpy(snap + po.b->lo, pg + po.b->lo, copy_hi - po.b->lo);
        }
    }
    Block *b = po.b;
    u32 idx = po.idx, first_link = po.first_link, last_link = po.last_link, ci = po.ci;
    int n = po.n;
    sys_icache_invalidate(BCODE(b), b->ncode * 4);
    __atomic_fetch_add(&fresh, 1, __ATOMIC_SEQ_CST);
    sh_lock();
    if (LD(sh_epoch) != ep) {
        sh_unlock();
        *retry = 1;
        return 0;
    }
    if (!hot && (LD(me->pend) || !(LD(gmask[pa0 >> hv_gs]) & mybit) ||
                 (pa1 != ~0ull && !(LD(gmask[pa1 >> hv_gs]) & mybit)))) {
        sh_unlock();
        *retry = 1;
        return 0;
    }
    if (hot && heat_get(pa0 >> hv_gs) < HOT && (pa1 == ~0ull || heat_get(pa1 >> hv_gs) < HOT)) { // it cooled down meanwhile
        sh_unlock();
        *retry = 1;
        return 0;
    }
    Block *dup = lookup(va, pa0, pa1);
    if (dup) {
        sh_unlock();
        st_ns += host_ns() - t0;
        *ep_out = ep;
        return dup;
    }
    if (jit_hist)
        count_pa_other(va, pa0);
    if (hot)
        st_hot++;
    if (!po.revived)
        revive_put(&po, hot ? pg : snap, hot, po.pi, rel, po.nrel);
    publish_locked(b, idx, first_link, last_link, ci);
    sh_unlock();
    *ep_out = ep;
    st_ns += host_ns() - t0;
    trace_block(b, idx, n);
    return b;
}
static Block *lookup(u64 va, u64 pa0, u64 pa1) {
    for (int r = may_reloc(cpu, tcpl, tmode); r >= 0; r--)
        for (u32 i = __atomic_load_n(&hash[block_hash(va, pa0, tcpl, r)], __ATOMIC_ACQUIRE); i; i = blocks[i - 1].hnext) {
            Block *b = &blocks[i - 1];
            if (matches_va(b, va) && b->pa0 == pa0 && b->cpl == tcpl && b->mode == tmode && b->env == block_env(cpu) &&
                !__atomic_load_n(&b->dead, __ATOMIC_ACQUIRE) && (BPA1(b) == ~0ull || BPA1(b) == pa1))
                return b;
        }
    return 0;
}
static Block *lookup_lockfree(u64 va, u64 pa0, u64 pa1) { return lookup(va, pa0, pa1); }
/* The block at the guest's RIP; 0: it cannot be fetched (or not from RAM), and the interpreter must deal with it. */
static _Thread_local u64 st_found[3]; // find(): already here, from the store (off), translated
static Block *probe_locked(CPU *c, u64 va) {
    u8 buf[15];
    u64 pa0, pa1;
    tcpl = c->cpl, tmode = c->mode, mmu_local = 0;
    if (cpu_fetch(c, va, buf, &pa0, &pa1) < 0 || !is_mem(c, pa0) || (pa1 != ~0ull && !is_mem(c, pa1)))
        return 0;
    return lookup(va, pa0, pa1);
}
static Block *find(CPU *c, u64 va) {
    for (;;) {
        u8 buf[15];
        u64 pa0, pa1;
        tcpl = c->cpl, tmode = c->mode, mmu_local = 0;
        if (cpu_fetch(c, va, buf, &pa0, &pa1) < 0 || !is_mem(c, pa0) || (pa1 != ~0ull && !is_mem(c, pa1)))
            return 0;
        Block *b = lookup_lockfree(va, pa0, pa1);
        if (b) {
            if (b->reloc && b->va != va)
                mark_vpn(va), c->reloc_host++;
            return st_found[0]++, b;
        }
        st_found[2]++;
        u32 ep;
        int retry;
        b = translate(va, pa0, pa1, buf, &ep, &retry);
        if (retry)
            continue;
        if (!b)
            return 0;
        if (LD(sh_epoch) == ep) {
            // Another core may have published an alias while we emitted.
            if (b->reloc && b->va != va)
                mark_vpn(va), c->reloc_host++;
            return b;
        }
    }
}
/* The upper half's translation of va (all: of everything) may change: no link or jump cache entry may keep it. */
static void kernel_moved(u64 va, int all) {
    for (int b = 0; b < 2 - all; b++) { // links into this page sit in its bucket; into a block from the page before (an instruction may cross), in that one's
        u64 pg = (va >> 12) - b;
        if (b && vhash(pg << 12) == vhash(va))
            break;
        for (u32 h = all ? 0 : vhash(pg << 12); h < 4096; h++) {
            if (all && !__atomic_load_n(&klinks[h], __ATOMIC_ACQUIRE)) // empty: a link put here after this look is no different from one put in a bucket already passed
                continue;
            klink_lock(h);
            u32 *q = &klinks[h];
            while (*q && *q != ~0u) {
                Link *l = &links[*q - 1];
                if (all || l->target >> 12 == va >> 12 || l->target >> 12 == (va >> 12) - 1) {
                    if (l->to)
                        unlink1(cpu, l), __atomic_fetch_add(&changes, 1, __ATOMIC_SEQ_CST);
                    *q = l->knext == ~0u && q == &klinks[h] ? 0 : l->knext;
                    l->knext = 0;
                } else
                    q = &l->knext;
            }
            klink_unlock(h);
            if (!all)
                break;
        }
    }
    u64 *j = (u64 *)jc;
    if (!all)
        for (int b = 0; b < 2; b++) { // blocks from this page, and from the one before that may end in it
            u64 v = va - b * 4096;
            for (u32 i = 0; i < 4096; i++) {
                u64 *t = &j[((JC_IX(v) & ~0xfffu) | i) * 2];
                if (t[0] >> 12 == v >> 12)
                    t[0] = ~0ull;
            }
        }
}
static void unlink_in(Block *b) {
    in_lock(b);
    for (u32 i = b->in; i;) {
        Link *l = &links[i - 1];
        i = l->next;
        setw(LSLOT(l), l->orig);
        l->next = l->prev = 0;
        __atomic_store_n(&l->to, 0, __ATOMIC_RELEASE);
    }
    b->in = 0;
    __atomic_store_n(&b->dead, 1, __ATOMIC_RELEASE);
    in_unlock(b);
}
static u64 jc_tag(CPU *c, u64 va) { return va >> 63 && !c->cpl ? va : va ^ c->ctx; }
/* Takes a dead block out of its hash chain; the caller holds sh_mu. A program that rewrites one piece of code again and again would
 * leave thousands behind otherwise, and every lookup there would walk past them all. b->hnext stays: a core may be at b right now. */
static void unhash(Block *b) {
    Back *k = &back[b - blocks];
    if (!k->hash)
        return;
    if (b->hnext)
        back[b->hnext - 1].hash = k->hash;
    __atomic_store_n(BACK_HASH(k->hash), b->hnext, __ATOMIC_RELEASE);
    k->hash = 0;
}
static void kill_block(Block *b) {
    st_kill_blocks++;
    unlink_in(b);
    unhash(b);
    // Incoming links are gone. A stale entry lands on BRK #2 and the host finds this block's VA.
    __atomic_store_n(&BCODE(b)[0], 0xd4200040u, __ATOMIC_RELEASE);
    sys_icache_invalidate(BCODE(b), 4);
    __atomic_fetch_add(&changes, 1, __ATOMIC_SEQ_CST);
}
/* Guest RAM at pa changes: this core's blocks made from those bytes die. Within a page. 1: the granule has no code left, and the
 * caller gives it back once it has unlocked sh_mu (see messages). */
static void got_hot(u64 g) {
    u64 now = host_ns();
    u32 sec = now / 1000000000 | 1, level = cooled[g].level; // odd, as cooled[].at is
    if (cooled[g].at) {
        st_hot_again++;
        level = ((sec - cooled[g].at) & 0xfffffff) > (u32)HOT_SECONDS << 2 * level ? 0 : level < HOT_LEVELS ? level + 1 : level;
    }
    cooled[g].level = level;
    if (nhots == maxhots)
        hots = realloc(hots, (maxhots = maxhots * 2 + 256) * sizeof *hots);
    u64 due = now + ((u64)HOT_SECONDS << 2 * level) * 1000000000;
    hots[nhots++] = (HotG){g, due};
    if (due < hot_next)
        ST(hot_next, due);
}
static void cool_down(void) {
    u64 now = host_ns(), next = ~0ull;
    if (now < LD(hot_next))
        return;
    sh_lock();
    if (now >= hot_next) { // no other core was here first
        int n = 0;
        for (u32 k = 0; k < nhots;) {
            if (hots[k].due > now || n == 8) { // a few at a time: the other cores may be waiting for the lock
                if (hots[k].due < next)
                    next = hots[k].due;
                k++;
                continue;
            }
            u64 g = hots[k].g;
            hots[k] = hots[--nhots];
            kill_granule(g, ~0ull); // as good as before for a core that is in one: they check their bytes themselves
            cooled[g].at = (now / 1000000000 & 0xfffffff) | 1; // odd, for 0 is never
            __atomic_store_n(&heat[g], HOT - HOT_AGAIN, __ATOMIC_RELAXED);
            st_cooled++, n++;
        }
        ST(hot_next, next < now + 20000000 ? now + 20000000 : next);
    }
    sh_unlock();
}
static int own_write(CPU *c, u64 pa, int n) {
    u32 lo = pa & 4095, hi = lo + n;
    for (u32 *q = &pages[pa >> 12]; *q;) {
        Block *b = &blocks[*q - 1];
        if (b->lo < hi && b->hi > lo) {
            kill_block(b);
            prune_page(b, q);
            st_smc++;
        } else
            q = &b->pnext;
    }
    u64 g = pa >> hv_gs;
    int h = heat_get(g);
    if (h < 255) {
        __atomic_store_n(&heat[g], ++h, __ATOMIC_RELAXED);
        if (h == HOT)
            got_hot(g);
    }
    if (h >= HOT) { // written again and again: from now on its blocks check their own bytes
        kill_granule(g, pa);
        return 1;
    }
    if (lo < 15) // blocks from the page before that end in these bytes
        for (u32 i = xhead[g]; i; i = xnext[i - 1]) {
            Block *b = &blocks[i - 1];
            if (!b->dead && BPA1(b) >> 12 == pa >> 12)
                kill_block(b), st_smc++;
        }
    for (u64 k = g << (hv_gs - 12); k < (g + 1) << (hv_gs - 12); k++)
        if (pages[k])
            return 0;
    /* blocks that only end in this granule are on its xhead list */
    for (u32 i = xhead[g]; i; i = xnext[i - 1]) {
        Block *b = &blocks[i - 1];
        if (!b->dead && BPA1(b) >> hv_gs == g) {
            if (BPA1(b) >> 12 == pa >> 12 && lo < 15)
                kill_block(b);
            else
                return 0;
        }
    }
    drop_cross_chain(g);
    return 1;
}
static void write_page(CPU *c, u64 pa, int n, int host) {
    u64 g = pa >> hv_gs;
    for (int own = 0;;) {
        if (host)
            ST(me->writing, 1);
        u32 m = LD(gmask[g]), mine = LD(me->run) ? mybit : 0;
        if (!(m & ~mine) && (!m || own))
            return;
        if (host)
            ST(me->writing, 0);
        if (m & ~mine) {
            int none = !LD(xhead[g]); // a block crossing in from the granule before is code here too
            for (u64 k = g << (hv_gs - 12); none && k < (g + 1) << (hv_gs - 12); k++)
                if (LD(pages[k])) {
                    none = 0;
                    break;
                }
            if (none)
                st_kg_empty++;
            evict(g, m & ~mine, pa);
        } else
            own = 1;
        sh_lock();
        int none = own_write(c, pa, n);
        sh_unlock();
        sync_changes();
        if (none)
            unprotect(g);
    }
}
static void on_write(CPU *c, u64 pa, int n) {
    if (!me || !is_mem(c, pa))
        return;
    int k = 4096 - (pa & 4095);
    if (n > k) { // two pages: the second is looked at again if the first had to wait
        write_page(c, pa + k, n - k, 0);
        write_page(c, pa, k, 1);
        if (LD(gmask[(pa + k) >> hv_gs]) & ~mybit)
            ST(me->writing, 0), on_write(c, pa, n);
    } else
        write_page(c, pa, n, 1);
}
static void written(void) {
    if (me)
        __atomic_store_n(&me->writing, 0, __ATOMIC_RELEASE);
}
/* The core this one waits for may itself wait until this one has dropped its code. */
static void waiting(void) {
    int in = me && LD(me->run);
    if (in)
        jit_out();
    sched_yield();
    if (in)
        jit_in();
}
/* The fault handler in the VM must set A or D in a page table that shares a granule with code. */
static void jit_unprotect(CPU *c, u64 pa) {
    u64 g = pa >> hv_gs;
    if (!is_mem(c, pa) || !LD(gmask[g]))
        return;
    for (int k = 0; k < 1 << (hv_gs - 12); k++)
        write_page(c, (g << hv_gs) + k * 4096, 4096, 0);
}
/* The contexts' numbers start again: nothing may still go by an old one. The blocks stay. */
static void renumber(void) {
    memset(jc, 0xff, (JC_MASK + 1) * 16);
    st_renum++;
}
void mmu_new_context(CPU *c);
int mmu_code_at(CPU *c, u64 va);
static void on_flush(CPU *c, int kind) {
    if (!jc)
        return;
    c->rsp_shadow = c->rs_hi - 16; // its return addresses may belong to the old translations
    if (kind == 5) // CR0.EM or TS: other blocks (block_env), found by lookup but not told apart here
        memset(jc, 0xff, (JC_MASK + 1) * 16);
    else if (kind == 2) {
        sh_lock();
        flush_locked();
        sh_unlock();
    } else if (kind == 1 || kind == 4) {
        sh_lock();
        kernel_moved(0, 1);
        sh_unlock();
        sync_changes();
        u64 *j = (u64 *)jc; // this core's own jump cache, which only it fills: forget kernel targets outside the lock
        for (u32 i = 0; i <= JC_MASK; i++)
            if (j[i * 2] >> 63)
                j[i * 2] = ~0ull;
        if (kind == 4)
            renumber();
    } else if (kind == 3)
        local_moved(c);
}
static void on_invlpg(CPU *c, u64 va) {
    if (!jc)
        return;
    if (va >> 63) {
        if (!code_vpn(va))
            return;
        sh_lock();
        kernel_moved(va, 0);
        sh_unlock();
        sync_changes();
        c->rsp_shadow = c->rs_hi - 16;
    } else if (mmu_code_at(c, va))
        mmu_new_context(c);
}

void jit_init(CPU *c) {
    cpu = c;
    const char *reloc = getenv("RELOC");
    c->reloc_enabled = !reloc || strcmp(reloc, "0");
    jc = (u32 *)((u8 *)c + E_JC);
    delta = (s64)SHV - (s64)sh_mem;
    if (!blocks) { // the first core, before there are others
        const char *limit = getenv("CODE1_MB");
        long mb = limit ? strtol(limit, NULL, 10) : 0;
        for (int k = 0; k < NAREAS; k++) {
            u64 size = S_CEND(k) - S_CODE(k);
            if (mb > 0 && (u64)(mb << 20) < size)
                size = mb << 20;
            area_end[k] = (u32 *)(sh_mem + S_CODE(k) + size);
        }
        blocks = BLOCKS, links = LINKS, hash = HASHT;
        maps = MAPS;
        pub = calloc(MAXBLOCKS, 4);
        back = calloc(MAXBLOCKS, sizeof *back);
        xback = calloc(MAXBLOCKS, sizeof *xback);
        chunks = calloc(MAXCHUNKS, sizeof *chunks);
        pages = calloc(c->memtop >> 12, 4);
        xhead = calloc(c->memtop >> hv_gs, 4), xnext = calloc(MAXBLOCKS, 4);
        gmask = calloc(c->memtop >> hv_gs, 1);
        heat = calloc(c->memtop >> hv_gs, 1);
        cooled = calloc(c->memtop >> hv_gs, sizeof *cooled);
        for (int k = 0; k < MAXCPU; k++)
            pthread_mutex_init(&core[k].mu, 0);
        for (u32 k = 0; k < sizeof simple / sizeof *simple; k++)
            simple_ix[simple[k].opc] = k + 1;
        jit_no_revive = getenv("NO_REVIVE") != 0;
        revive_init();
    }
    me = &core[c->id];
    mybit = 1u << c->id;
    mmu_on_flush = on_flush;
    mmu_on_invlpg = on_invlpg;
    mmu_on_write = on_write;
    mmu_written = written;
    mmu_waiting = waiting;
    jit_hist = getenv("JIT_HIST") != 0;
    jit_x87stat = getenv("X87STAT") != 0;
    jit_no32 |= getenv("NO32") != 0;
    jit_no_batch = getenv("NO_BATCH") != 0;
    if (!c->id) {
        me->run = 1;
        sh_lock();
        flush_locked();
        sh_unlock();
    } else {
        me->run = 0;
        memset(jc, 0xff, (JC_MASK + 1) * 16);
        shadow_reset(c);
        c->nlocal = c->nloclinks = 0;
        me->flushed_epoch = LD(sh_epoch);
    }
    drop_reservations();
    shadow_reset(c);
}
void jit_reset_heat(CPU *c) {
    memset(heat, 0, c->memtop >> hv_gs);
    if (st_cooled)
        memset(cooled, 0, (c->memtop >> hv_gs) * sizeof *cooled);
    nhots = 0;
    ST(hot_next, ~0ull);
}
void jit_reset(CPU *c) { // everything goes, and what was learnt of the pages
    if (!c->id) {
        sh_lock();
        flush_locked_reset(c, 1);
        sh_unlock();
    } else {
        memset(jc, 0xff, (JC_MASK + 1) * 16);
        shadow_reset(c);
        c->nlocal = c->nloclinks = 0;
        drop_reservations();
        core[c->id].flushed_epoch = LD(sh_epoch);
    }
}
static Block *block_at_host(CPU *c, u8 *at) {
    u64 off = (u64)at - c->sh_host;
    return off < SH_SIZE ? block_at_off(c, (u32)off) : 0;
}
/* From an ARM address and the registers at a fault to the guest's state before the instruction. */
static int recover(CPU *c, u64 arm) {
    if (runtime_pc(arm)) // in a string helper: its caller
        arm = c->hregs[14] - 4;
    if (!translated_pc(arm))
        return 0;
    Block *b = block_at_host(c, (u8 *)(arm - delta));
    if (!b)
        return 0;
    u32 off = (u32 *)(arm - delta) - BCODE(b), k = b->map;
    for (u32 j = 0; j < b->nmap && maps[b->map + j].arm <= off; j++)
        k = b->map + j;
    c->rip = block_page(b, c->hregs[8]) | maps[k].rip;
    c->nzcv = (c->hregs[15] & 0xf0000000) ^ ((maps[k].cinv & 1) ? 0 : 1u << 29);
    c->pfv = c->hregs[10];
    c->afv = c->hregs[11];
    c->rsp_shadow = c->hregs[13];
    return 1;
}
int jit_where_ok(CPU *c, u64 pc, u64 x24, u64 *va) { // the guest address an ARM address belongs to
    (void)c;
    if (!translated_pc(pc))
        return 0;
    Block *b = block_at_host(c, (u8 *)(pc - delta));
    if (!b)
        return 0;
    *va = block_page(b, x24) | (b->va & 4095);
    return 1;
}
static _Thread_local u32 hist[0x8000]; // instructions that did not stay in the VM: opcode, | 0x2000 with memory, | 0x4000 after a fault
static _Thread_local int noblock;
static _Thread_local u64 prev_rip;
static int jitable(const Insn *i);
static void avx_state(CPU *c) {
    c->avx_slow = !interp_avx || c->cr0 & 8 || !(c->cr4 >> 18 & 1) || (c->xcr0 & 6) != 6;
}
#ifdef CHECK_JIT
u64 jit_interpreted; // for tests: where translated code left for the interpreter first
#endif
static void on_flush(CPU *c, int kind);
static void new_mxcsr(CPU *c, u32 old) {
    hv_set_mxcsr(c->mxcsr);
    if (no_afp && (c->mxcsr ^ old) & 0x8040)
        on_flush(c, 5); // other blocks (block_env)
}
static void interpret(CPU *c) {
#ifdef CHECK_JIT
    if (!jit_interpreted) jit_interpreted = c->rip;
#endif
    if (jit_hist) {
        u64 a, b;
        Insn i;
        u8 buf[16];
        if (cpu_fetch(c, c->rip, buf, &a, &b) >= 0 && x86_decode_mode(&i, buf, 15, c->mode) > 0)
        {
            static _Thread_local u64 m;
            if ((c->exit & 0xff) == EX_INTERP && ++m % 100003 == 0)
                fprintf(stderr, "jit: odd %x%s rip %llx cpl %d mode %d pa %llx %llx blk %d len %d jitable %d\n", i.opc, i.mem ? " mem" : "", c->rip, c->cpl, c->mode, a, b, noblock, i.len, jitable(&i));
            hist[((i.opc == 0x1ae ? 0x300 + (i.reg & 7) + (c->cpl ? 8 : 0) : i.opc) & 0x1fff) | (i.mem ? 0x2000 : 0) | ((c->exit & 0xff) == EX_INTERP ? 0 : 0x4000)]++;
        }
    }
    u32 mx = c->mxcsr;
    flags_to_x86(c);
    interp_step(c);
    for (int since = 0; c->lastop == O_X87 ? since = 0, 1 : since && since < 12; since++) // leaving costs more than a few steps here
        if (c->irq || interp_step(c))
            break;
    flags_to_arm(c);
    avx_state(c);
    if (c->mxcsr != mx)
        new_mxcsr(c, mx);
}
/* Runs until the guest halts or c->irq is set. Outside, the flags are in their x86 form (c->fl). */
void jit_run(CPU *c) {
    static _Thread_local u32 mx = 0x1f80;
    if (mx != c->mxcsr)
        new_mxcsr(c, mx), mx = c->mxcsr;
    flags_to_arm(c);
    avx_state(c);
    int nofind = 0;
    u64 trapped;
    while (!c->halted && !c->irq) {
        hv_throttle(c);
        jit_poll(c);
        static _Thread_local u32 turns;
        if (!(++turns & 63) && LD(hot_next) != ~0ull)
            cool_down();
        if (jit_hist) { // the totals every 20 s, in case the run never ends cleanly
            static _Thread_local u64 next;
            u64 now = host_ns();
            if (now > next) {
                if (next)
                    fprintf(stderr, "jit: == core %d at %llu s\n", c->id, (unsigned long long)(now / 1000000000)), jit_stats();
                next = now + 20000000000ull;
            }
        }
        static _Thread_local u32 mode = 8;
        int flat = c->mode == 4 && c->cpl == 3 && c->efer & 0x400 && !jit_no32 && !(c->seg[0].base | c->seg[1].base | c->seg[2].base | c->seg[3].base) && c->seg[2].attr >> 14 & 1;
        if (flat)
            for (int k = 0; k < 8; k++)
                c->r[k] = (u32)c->r[k];
        if (c->sfl & TF && !tf_off) { // single-stepping: translated code never traps
            interpret(c);
            continue;
        }
        if (c->mode != mode) // return addresses of the other kind of code
            mode = c->mode, shadow_reset(c);
        mmu_set_cpl(c);
        Block *b = !nofind && (c->mode == 8 || flat) ? find(c, c->rip) : 0;
        nofind = 0;
        if (!b) {
            noblock = 1, interpret(c), noblock = 0;
            continue;
        }
        c->host_pc = (u64)BCODE(b) + delta;
        prev_rip = c->rip;
    enter:
        trapped = hv_enter(c);
        st_exit[c->exit & 0xff]++;
        if (jit_trace > 2)
            fprintf(stderr, "jit: exit %llx rip %llx elr %llx esr %llx far %llx rax %llx\n", c->exit, c->rip, c->elr, c->esr, c->far, c->r[0]);
        // Consume all cache references before unprotect or reset can drop run.
        if ((c->exit & 0xff) == EX_FAULT || (c->exit & 0xff) == EX_SAVE) {
            if (!recover(c, c->elr)) {
                fprintf(stderr, "jit: fault outside translated code: ELR %llx ESR %llx FAR %llx\n", c->elr, c->esr, c->far);
                exit(3);
            }
        }
        if (trapped != ~0ull) {
            if ((c->exit & 0xff) == EX_LINK) {
                Link *l = &links[c->exit >> 8];
                if (!l->reloc)
                    c->rip = l->target;
                c->exit = EX_MISS;
            }
            jit_unprotect(c, trapped);
        }
        switch (c->exit & 0xff) {
        case EX_LINK: {
            u32 id = c->exit >> 8;
            Link *l = &links[id];
            u64 target = l->reloc ? c->rip : l->target;
            u32 old_ep = me->flushed_epoch; // the epoch this core ran in, before find can rotate the cache
            c->rip = target;
            if (jit_hist) {
                static _Thread_local u64 n[4];
                n[!l->to ? 0 : 1]++;
                if (((n[0] + n[1]) % 4000037) == 0)
                    fprintf(stderr, "jit: links: new %llu linked %llu; target %llx cr3 %llx cpl %d far %d\n", n[0], n[1], target, c->cr3, c->cpl, l->far_);
            }
            u64 ntrans = st_found[2];
            Block *b = find(c, target);
            if (!b) {
                lk_st[LK_NOBLOCK]++;
                nofind = 1;
                break;
            }
            if (old_ep != LD(sh_epoch) || old_ep != me->flushed_epoch) { // the link belongs to code that is gone
                lk_st[LK_FLUSH]++;
                c->host_pc = (u64)BCODE(b) + delta;
                if (me->flushed_epoch == LD(sh_epoch))
                    goto enter;
                break;
            }
            int local = mmu_local && target >> 63;
            if (__atomic_load_n(&l->to, __ATOMIC_ACQUIRE))
                lk_st[LK_ALREADY]++;
            else if (local)
                lk_st[LK_LOCAL]++;
            else if (ntrans != st_found[2]) // a new block: vm_miss links it at the next use, which stops nobody
                lk_st[LK_NEW]++;
            else if (sync_fresh(), link_to(c, l, b)) // vm_miss gave up on this one
                lk_st[LK_LINKED]++;
            else if (__atomic_load_n(&l->to, __ATOMIC_ACQUIRE))
                lk_st[LK_ALREADY]++;
            else if (__atomic_load_n(&b->dead, __ATOMIC_ACQUIRE))
                lk_st[LK_DEAD]++;
            else
                lk_st[LK_TOOFAR]++;
            c->host_pc = (u64)BCODE(b) + delta;
            if (me->flushed_epoch == LD(sh_epoch))
                goto enter;
            break;
        }
        case EX_MISS:
            if ((b = find(c, c->rip))) {
                u64 t = jc_tag(c, c->rip), *j = (u64 *)jc + JC_IX(t) * 2;
                if (mmu_local && t >> 63) {
                    if (c->nlocal >= 1024)
                        local_moved(c);
                    c->local[c->nlocal++] = JC_IX(t);
                }
                if (!c->cpl && !(c->rip >> 63))
                    c->low0[c->slot] = 1;
                j[0] = t;
                j[1] = (u64)BCODE(b) + delta;
                c->host_pc = j[1];
                if (me->flushed_epoch == LD(sh_epoch)) // or a core that is clearing old code waits for this one
                    goto enter;
                break;
            }
            nofind = 1;
            break;
        case EX_HALT_:
            if (!c->halted)
                c->halted = 1;
            if (c->intwait && c->sfl & IF)
                c->irq = 1;
            break;
        case EX_IO: {
            int n = c->io_size, wr = c->io_wr;
            u64 v = c->io ? c->io(c, c->io_port, n, wr, wr ? c->io_value : 0) : ~0ull;
            if (!wr) {
                u64 mask = (1ull << (8 * n)) - 1;
                c->r[RAX] = n == 4 ? (u32)v : (c->r[RAX] & ~mask) | (v & mask);
            }
            break; // check irq before looking up the next block
        }
        case EX_INTERP:
            if (jit_hist && (c->rip & 4095) > 4080) {
                static _Thread_local u64 m;
                u8 bb[15]; u64 q0, q1;
                if (++m % 20011 == 0 && cpu_fetch(c, c->rip, bb, &q0, &q1) >= 0) {
                    Block *x = lookup(c->rip, q0, q1);
                    fprintf(stderr, "jit: cross rip %llx pa %llx %llx block %p pa1 %llx lo %u hi %u hot %d %d prev %llx\n", c->rip, q0, q1, (void *)x, x ? BPA1(x) : 0, x ? x->lo : 0, x ? x->hi : 0, heat_get(q0 >> hv_gs), q1 != ~0ull ? heat_get(q1 >> hv_gs) : -1, prev_rip);
                }
            }
            interpret(c); break;
        case EX_STALE: {
            sh_lock();
            if ((b = probe_locked(c, c->rip)) && !b->dead) {
                kill_block(b), st_stale++; // it stays in its page's list, which nobody walks while the page is hot
                if (jit_hist) {
                    static _Thread_local u64 n;
                    if (n++ % 20000 == 0)
                        fprintf(stderr, "jit: stale %llu: rip %llx pa %llx cr3 %llx cpl %d len %d\n", n, b->va, b->pa0, c->cr3, c->cpl, b->hi - b->lo);
                }
            }
            sh_unlock();
            break;
        }
        case EX_IRQ: break;
        case EX_FAULT:
        case EX_SAVE:
            if ((c->exit & 0xff) == EX_FAULT && c->pool_next >= c->pool_end && !c->pool_free) { // out of tables
                mmu_reset(c);
            }
            interpret(c);
            break;
        }
    }
    mx = c->mxcsr;
    flags_to_x86(c);
}
/* How much of a range, which starts at a page of the Mac's, is in its memory, in MB. */
static double held_mb(const void *at, u64 len) {
    char v[4096];
    u64 pg = vm_page_size, n = 0;
    for (u64 o = 0; o < len; o += pg * sizeof v) {
        u64 l = len - o < pg * sizeof v ? len - o : pg * sizeof v;
        if (mincore((char *)at + o, l, v))
            break;
        for (u64 i = 0; i < (l + pg - 1) / pg; i++)
            n += v[i] & MINCORE_INCORE;
    }
    return n * pg / 1048576.0;
}
void jit_stats(void) {
    if (jit_hist)
        for (u32 n = 0; n < 24; n++) {
            u32 m = 0;
            for (u32 k = 0; k < 0x8000; k++)
                if (hist[k] > hist[m])
                    m = k;
            fprintf(stderr, "jit: interpreted: %s%03x%s %u\n", m >> 14 & 1 ? "fault " : "", m & 0x1fff, m >> 13 & 1 ? " mem" : "", hist[m]);
            hist[m] = 0;
        }
    fprintf(stderr, "jit: %u blocks, %llu x86 instructions, %.1f KB of ARM code, %.1f ms translating, %llu flushes, %llu renumberings, %llu blocks lost to writes, %llu found stale\n", nblocks, st_insn,
            code_used() / 1024.0, st_ns / 1e6, st_flush, st_renum, st_smc, st_stale);
    if (!cpu->id)
        fprintf(stderr, "jit: held in the Mac's memory, MB: code %.0f, hash %.0f, blocks %.0f, links %.0f, fault maps %.0f, block lists %.0f, rest %.0f; the guest's RAM %.0f\n",
                held_mb(SH_BASE, S_HASH), held_mb(SH_BASE + S_HASH, S_BLK - S_HASH), held_mb(SH_BASE + S_BLK, S_LNK - S_BLK), held_mb(SH_BASE + S_LNK, S_MAP - S_LNK),
                held_mb(SH_BASE + S_MAP, S_CHUNK - S_MAP), held_mb(SH_BASE + S_CHUNK, S_KL - S_CHUNK), held_mb(SH_BASE + S_KL, S_END - S_KL), held_mb(cpu->ram, 1ull << 36));
    fprintf(stderr, "jit: revive: kills %llu (stale %llu), hits %llu (relocated %llu), misses %llu (byte-mismatch %llu), bytes compared %llu, puts %llu, turns %llu\n",
            st_kill_blocks, st_stale, st_revive_hit, st_revive_hit_pi, st_revive_miss, st_revive_byte_miss, st_revive_bytes, st_revive_put, st_revive_turn);
    fprintf(stderr, "jit: relocated hits VM %llu host %llu, CPL 0 %llu blocks %llu ARM bytes, CPL 3 %llu blocks %llu ARM bytes\n",
            cpu->reloc_vm, cpu->reloc_host, st_blocks[0], st_bytes[0], st_blocks[3], st_bytes[3]);
    fprintf(stderr, "jit: granule kills: %llu blocks on the written page, %llu on other pages; %llu writes to granules with no code; %llu hot translations; %u granules hot, %llu cooled down, %llu hot again\n", st_kg_same, st_kg_other, st_kg_empty, st_hot, nhots, st_cooled, st_hot_again);
    fprintf(stderr, "jit: links too far for a branch, sent through the jump cache: %llu; INVLPG of user code: %llu pages, %llu address spaces\n", cpu->nfar, cpu->npurge, cpu->nforget);
    fprintf(stderr, "jit: vm_miss gave up: walk %llu, no block %llu, second page %llu, local full %llu\n", cpu->nwhy[0], cpu->nwhy[1], cpu->nwhy[2], cpu->nwhy[3]);
    fprintf(stderr, "jit: vm_invlpg gave up: kernel far links %llu, no ASID %llu\n", cpu->nwhy[4], cpu->nwhy[5]);
    if (!cpu->id) {
        u32 longest = 0, busy = 0;
        for (u32 h = 0; h < 1u << HASH_BITS; h++) {
            u32 n = 0;
            for (u32 i = __atomic_load_n(&hash[h], __ATOMIC_ACQUIRE); i; i = blocks[i - 1].hnext)
                n++;
            longest = n > longest ? n : longest, busy += n > 16;
        }
        fprintf(stderr, "jit: hash chains: longest %u, %u with more than 16 blocks\n", longest, busy);
    }
    fprintf(stderr, "jit: find: %llu here, %llu from the store, %llu translated\n", st_found[0], st_found[1], st_found[2]);
    fprintf(stderr, "jit: translation churn: all wipes %llu, flushes %llu, same pa other va %llu\n",
            st_all_wipes, st_flush, st_pa_match_va_diff);
    fprintf(stderr, "jit: sh_lock: %llu calls, %.1f ms waiting for the mutex; %llu code chunks reserved\n", st_lock, st_lock_ns / 1e6, __atomic_load_n(&st_chunks, __ATOMIC_RELAXED));
    fprintf(stderr, "jit: EX_LINK exits by reason: linked %llu, already linked %llu, kernel local %llu, branch too far %llu, dead %llu, no block %llu, flushed %llu, to a new block %llu; all cores stopped for changed code: %llu\n", lk_st[LK_LINKED], lk_st[LK_ALREADY], lk_st[LK_LOCAL], lk_st[LK_TOOFAR], lk_st[LK_DEAD], lk_st[LK_NOBLOCK], lk_st[LK_FLUSH], lk_st[LK_NEW], st_sync);
    if (jit_x87stat) {
        u64 all = 0, in = 0;
        for (int k = 0; k < X87_REFUSED; k++)
            all += cpu->x87n[k] * (k ? k : 1), in += k > 2 ? cpu->x87n[k] * k : 0;
        fprintf(stderr, "jit: core %d x87: %llu instructions, %llu alone, %.1f%% in runs of 3 or more; %llu runs refused, and %llu parts of runs after they began; runs by length:", cpu->id, all, cpu->x87n[0], all ? 100. * in / all : 0, cpu->x87n[X87_REFUSED], cpu->x87n[X87_LATE]);
        for (int k = 2; k < X87_REFUSED; k++)
            fprintf(stderr, " %llu", cpu->x87n[k]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "jit: links made in the VM: near %llu, far %llu\n", cpu->nlinked_near, cpu->nlinked_far);
    fprintf(stderr, "jit: guest #PF: delivered in the VM %llu, host fallback %llu\n", cpu->npf_in, cpu->npf_fb);
    fprintf(stderr, "jit: exits: link %llu, jump miss %llu, interpret %llu, irq %llu, fault %llu, stage 2 %llu, io %llu; MMIO traps %llu, MMIO fast %llu, slow %llu, all %llu; in the VM: pages mapped %llu, jumps found %llu, links made %llu, address space switches %llu (%llu entries checked, %llu walks)\n",
            st_exit[EX_LINK], st_exit[EX_MISS], st_exit[EX_INTERP], st_exit[EX_IRQ], st_exit[EX_FAULT], st_exit[EX_SAVE], st_exit[EX_IO], cpu->nmmio, cpu->nmmio_fast, cpu->nmmio - cpu->nmmio_fast, cpu->nexits, cpu->nfill, cpu->nmiss, cpu->nlinked_near + cpu->nlinked_far, cpu->ncr3, cpu->nrec, cpu->nwalked);
}
#ifdef CHECK_JIT
#include "../tests/evict.h"
#endif
