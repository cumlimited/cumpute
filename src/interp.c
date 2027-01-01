// SPDX-License-Identifier: GPL-3.0-only
#include <pthread.h>
#include <stdlib.h>
// The interpreter: the JIT's reference in tests and its fallback for rare and privileged instructions.
#include "cpu.h"
#include <fenv.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#pragma STDC FENV_ACCESS ON

typedef struct {
    jmp_buf jb;
    int vec, err;
} Trap;
enum { V_AGAIN = 0x1000 }; // another core got in between: the instruction starts again
static _Noreturn void trap(CPU *c, int vec, int err) {
    Trap *t = c->jmp;
    t->vec = vec;
    t->err = err;
    _longjmp(t->jb, 1);
}
#define GP0 trap(c, V_GP, 0)
#define UD trap(c, V_UD, -1)

/* ---- memory ---- */
static u64 xlate(CPU *c, u64 va, int wr, int user) {
    u64 pa;
    int r = mmu_translate(c, va, wr, user, 0, &pa);
    if (r == 0x200)
        GP0;
    if (r) {
        c->cr2 = va;
        trap(c, V_PF, r & 0xff);
    }
    return pa;
}
/* A locked operation on bytes that no single access of the host reaches (across 16 bytes, or a page): one core at a time, until the
 * instruction ends. Only these exclude each other: another core's aligned locked operation on some of the bytes, or an ordinary
 * store to them, can still come in between and be lost. */
static int split_lk;
static _Thread_local int split;
static void split_take(void) {
    if (split)
        return;
    while (__atomic_exchange_n(&split_lk, 1, __ATOMIC_ACQUIRE))
        if (mmu_waiting)
            mmu_waiting();
        else
            sched_yield();
    split = 1;
}
static void split_drop(void) {
    if (split)
        split = 0, __atomic_store_n(&split_lk, 0, __ATOMIC_RELEASE);
}
static void phys(CPU *c, u64 pa, void *b, int n, int wr) {
    if (is_mem(c, pa) && !(wr && pa - c->rom_pa < c->rom_size)) {
        if (!wr) {
            ram_copy(b, c->ram + pa, n);
            if (c->lock && n <= 8)
                c->lock = 2, c->lock_pa = pa, c->lock_v = 0, memcpy(&c->lock_v, b, n);
        } else if (c->lock == 2 && !split && c->lock_pa == pa && (pa & 15) + n <= 16) { // nobody may have written since the read
            u64 v = 0;
            int ok = 1;
            memcpy(&v, b, n);
            if (mmu_on_write)
                mmu_on_write(c, pa, n);
#define SWAP(T) ok = __atomic_compare_exchange_n((T *)(c->ram + pa), &(T){c->lock_v}, (T)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
            if (n == 1) SWAP(u8); else if (n == 2) SWAP(u16); else if (n == 4) SWAP(u32); else if (n == 8) SWAP(u64);
#undef SWAP
            if (mmu_written)
                mmu_written();
            if (!ok)
                trap(c, V_AGAIN, 0);
        } else
            ram_write(c, pa, b, n);
    } else if (!c->mmio || !c->mmio(c, pa, b, n, wr)) {
        if (!wr)
            memset(b, 0xff, n);
    }
}
static void mem(CPU *c, u64 va, void *b, int n, int wr, int user) {
    int first = 4096 - (va & 4095);
    if (c->lock && (va & 15) + n > 16)
        split_take();
    if (n <= first) {
        phys(c, xlate(c, va, wr, user), b, n, wr);
        return;
    }
    u64 p0 = xlate(c, va, wr, user), p1 = xlate(c, va + first, wr, user);
    phys(c, p0, b, first, wr);
    phys(c, p1, (u8 *)b + first, n - first, wr);
}
#define USER (c->cpl == 3)
static u64 rd(CPU *c, u64 va, int n) {
    u64 v = 0;
    mem(c, va, &v, n, 0, USER);
    return v;
}
static void wr(CPU *c, u64 va, u64 v, int n) {
    mem(c, va, &v, n, 1, USER);
}
static u64 rdk(CPU *c, u64 va, int n) { // system tables: always as CPL 0
    u64 v = 0;
    mem(c, va, &v, n, 0, 0);
    return v;
}

/* ---- flags ---- */
void flags_to_arm(CPU *c) {
    u32 f = c->fl;
    c->nzcv = (f & SF ? 8u << 28 : 0) | (f & ZF ? 4u << 28 : 0) | (f & CF ? 0 : 2u << 28) | (f & OF ? 1u << 28 : 0);
    c->pfv = f & PF ? 0 : 1;
    c->afv = c->pfv ^ (f & AF);
}
void flags_to_x86(CPU *c) {
    u32 n = c->nzcv >> 28;
    c->fl = (n & 8 ? SF : 0) | (n & 4 ? ZF : 0) | (n & 2 ? 0 : CF) | (n & 1 ? OF : 0) |
            (__builtin_parity(c->pfv & 0xff) ? 0 : PF) | ((c->pfv ^ c->afv) & AF);
}
u64 get_rflags(CPU *c) {
    return c->fl | c->sfl | (c->df ? DF : 0) | 2;
}
void set_rflags(CPU *c, u64 v) {
    c->fl = v & STATUS;
    c->df = v >> 10 & 1;
    c->sfl = v & (TF | IF | 3 << 12 | NT | AC | 1 << 21);
}
static u64 msk(int n) {
    return n == 8 ? ~0ull : (1ull << n * 8) - 1;
}
static u64 sx(u64 v, int n) {
    int s = 64 - n * 8;
    return (s64)(v << s) >> s;
}
static void setf(CPU *c, u32 which, u32 v) {
    c->fl = (c->fl & ~which) | (v & which);
}
static u32 szp(u64 r, int n) {
    r &= msk(n);
    return (r >> (n * 8 - 1) ? SF : 0) | (r ? 0 : ZF) | (__builtin_parity(r & 0xff) ? 0 : PF);
}
static int cond(CPU *c, int cc) {
    u32 f = c->fl;
    int r = 0;
    switch (cc >> 1) {
    case 0: r = !!(f & OF); break;
    case 1: r = !!(f & CF); break;
    case 2: r = !!(f & ZF); break;
    case 3: r = !!(f & (CF | ZF)); break;
    case 4: r = !!(f & SF); break;
    case 5: r = !!(f & PF); break;
    case 6: r = !(f & SF) != !(f & OF); break;
    case 7: r = f & ZF || !(f & SF) != !(f & OF); break;
    }
    return r ^ (cc & 1);
}

/* ---- operands ---- */
int hlt_user;
int tf_off; // for the checker: TF is kept, but does not trap
static u64 segbase(CPU *c, int s) {
    return s == 4 ? c->fsbase : s == 5 ? c->gsbase : c->seg[s].base;
}
static u64 lin(CPU *c, int seg) {
    return seg == 4 ? c->fsbase : seg == 5 ? c->gsbase : 0;
}
static u64 amask(int asz) {
    return asz == 8 ? ~0ull : asz == 4 ? 0xffffffff : 0xffff;
}
static u64 spmask(CPU *c) {
    return c->mode == 8 ? ~0ull : c->seg[2].attr >> 14 & 1 ? 0xffffffff : 0xffff;
}
/* The linear address `off` bytes above the top of the stack. */
static u64 spa(CPU *c, s64 off) {
    return c->mode == 8 ? c->r[RSP] + off : (u32)(c->seg[2].base + ((c->r[RSP] + off) & spmask(c)));
}
static void spadd(CPU *c, s64 n) {
    u64 m = spmask(c);
    c->r[RSP] = (c->r[RSP] & ~m) | ((c->r[RSP] + n) & m);
    if (m == 0xffffffff)
        c->r[RSP] = (u32)c->r[RSP];
}
static u64 ea_noseg(CPU *c, const Insn *i) {
    u64 a = i->disp;
    if (i->rip)
        a += c->rip + i->len;
    if (i->base >= 0)
        a += c->r[i->base];
    if (i->index >= 0)
        a += c->r[i->index] << i->scale;
    return a & amask(i->asz);
}
static u64 ea(CPU *c, const Insn *i) {
    return c->mode == 8 ? ea_noseg(c, i) + lin(c, i->seg) : (u32)(ea_noseg(c, i) + segbase(c, i->sg));
}
static u64 rreg(CPU *c, const Insn *i, int r, int n) {
    if (n == 1 && !i->rex && r >= 4)
        return c->r[r & 3] >> 8 & 0xff;
    return c->r[r] & msk(n);
}
static void wreg(CPU *c, const Insn *i, int r, int n, u64 v) {
    if (n == 1 && !i->rex && r >= 4)
        c->r[r & 3] = (c->r[r & 3] & ~0xff00ull) | (v & 0xff) << 8;
    else if (n >= 4)
        c->r[r] = v & msk(n);
    else
        c->r[r] = (c->r[r] & ~msk(n)) | (v & msk(n));
}
static u64 get(CPU *c, const Insn *i, int k, int n, u64 a) {
    switch (k) {
    case K_REG: return rreg(c, i, i->reg, n);
    case K_RM: return i->mem ? rd(c, a, n) : rreg(c, i, i->rm, n);
    case K_IMM: return i->imm & msk(n);
    case K_CL: return c->r[RCX] & 0xff;
    }
    return 0;
}
static void put(CPU *c, const Insn *i, int k, int n, u64 a, u64 v) {
    if (k == K_RM && i->mem)
        wr(c, a, v, n);
    else
        wreg(c, i, k == K_REG ? i->reg : i->rm, n, v);
}
static _Thread_local u32 alu_fl; // flags of the last alu(); the caller commits them after its store
static u64 alu(CPU *c, int op, u64 a, u64 b, int n) {
    u64 m = msk(n), r = 0;
    int top = n * 8 - 1, cy = 0, of = 0, ci = (op == ADC || op == SBB) && c->fl & CF;
    switch (op) {
    case ADD:
    case ADC: {
        u128 t = (u128)a + b + ci;
        r = t & m;
        cy = t >> (n * 8) & 1;
        of = ((a ^ r) & (b ^ r)) >> top & 1;
        break;
    }
    case SUB:
    case CMP:
    case SBB:
        r = (a - b - ci) & m;
        cy = (u128)a < (u128)b + ci;
        of = ((a ^ b) & (a ^ r)) >> top & 1;
        break;
    case AND: r = a & b; break;
    case OR: r = a | b; break;
    case XOR: r = a ^ b; break;
    }
    alu_fl = szp(r, n) | (cy ? CF : 0) | (of ? OF : 0) | (op == AND || op == OR || op == XOR ? 0 : (a ^ b ^ r) & AF);
    return r;
}

/* Shifts. Flags that x86 leaves undefined follow the one-bit formulas; the JIT does the same. */
static u64 shift(CPU *c, int k, u64 a, int cnt, int n, u32 *fl, u32 *which) {
    int bits = n * 8;
    u64 m = msk(n), r = a;
    int cy = 0, of = 0;
    cnt &= n == 8 ? 63 : 31;
    *which = 0;
    if (!cnt)
        return a;
    *which = k < 4 ? CF | OF : STATUS;
    int top = bits - 1;
    switch (k) {
    case 0: { // rol
        int s = cnt % bits;
        r = s ? (a << s | a >> (bits - s)) & m : a;
        cy = r & 1;
        of = (r >> top & 1) ^ cy;
        break;
    }
    case 1: {
        int s = cnt % bits;
        r = s ? (a >> s | a << (bits - s)) & m : a;
        cy = r >> top & 1;
        of = (r >> top ^ r >> (top - 1)) & 1;
        break;
    }
    case 2: // rcl
    case 3: {
        int s = cnt % (bits + 1);
        cy = c->fl & CF;
        if (!s) {
            *which = 0;
            return a;
        }
        if (k == 3)
            of = (a >> top & 1) ^ cy;
        while (s--) {
            if (k == 2) {
                int t = r >> top & 1;
                r = (r << 1 | cy) & m;
                cy = t;
            } else {
                int t = r & 1;
                r = r >> 1 | (u64)cy << top;
                cy = t;
            }
        }
        if (k == 2)
            of = (r >> top & 1) ^ cy;
        else
            of = (r >> top ^ r >> (top - 1)) & 1;
        break;
    }
    case 4:
    case 6:
        r = a << cnt & m;
        cy = cnt <= bits ? a >> (bits - cnt) & 1 : 0;
        of = (r >> top & 1) ^ cy;
        break;
    case 5:
        r = a >> cnt;
        cy = a >> (cnt - 1) & 1;
        of = a >> top & 1;
        break;
    case 7: {
        s64 s = sx(a, n);
        r = s >> cnt & m;
        cy = s >> (cnt - 1) & 1;
        break;
    }
    }
    *fl = (k < 4 ? 0 : szp(r, n)) | (cy ? CF : 0) | (of ? OF : 0);
    return r;
}

static void push(CPU *c, u64 v, int n) {
    wr(c, spa(c, -n), v, n);
    spadd(c, -n);
}
static u64 pop(CPU *c, int n) {
    u64 v = rd(c, spa(c, 0), n);
    spadd(c, n);
    return v;
}

#include "fpu.h"

/* ---- exceptions, system instructions ---- */
static void set_cpl(CPU *c, int cpl) {
    if (c->cpl != (u32)cpl) {
        c->cpl = cpl;
        mmu_set_cpl(c);
    }
}
/* ---- segments ---- */
static int descriptor(CPU *c, u32 sel, u64 *d) { // 0: beyond its table
    Seg *t = sel & 4 ? &c->ldt : &c->gdt;
    if ((sel & ~7u) + 7 > t->limit || (sel & 4 && !(t->sel & ~3)))
        return 0;
    *d = rdk(c, t->base + (sel & ~7u), 8);
    return 1;
}
static Seg unpack(u32 sel, u64 d) {
    Seg s = {.sel = sel, .attr = d >> 40 & 0xf0ff};
    s.base = (d >> 16 & 0xffffff) | (d >> 32 & 0xff000000);
    s.limit = (d & 0xffff) | (d >> 32 & 0xf0000);
    if (d >> 55 & 1)
        s.limit = s.limit << 12 | 0xfff;
    return s;
}
static Seg get_seg(CPU *c, u32 sel, int which, u32 cpl) { // a data or stack segment; limits are not enforced on accesses
    u64 d;
    sel &= 0xffff;
    if (!(c->cr0 & 1)) {
        Seg s = c->seg[which];
        s.sel = sel, s.base = sel << 4;
        return s;
    }
    if (!(sel & ~3u)) {
        if (which == 2 && !(c->efer & 0x400 && cpl < 3))
            GP0;
        return (Seg){.sel = sel};
    }
    int e = sel & ~3u;
    if (!descriptor(c, sel, &d))
        trap(c, V_GP, e);
    u32 type = d >> 40 & 31, dpl = d >> 45 & 3, rpl = sel & 3;
    if (which == 2) {
        if (rpl != cpl || dpl != cpl || (type & 0x1a) != 0x12)
            trap(c, V_GP, e);
        if (!(d >> 47 & 1))
            trap(c, V_SS, e);
    } else {
        if (!(type & 16) || (type & 0xa) == 8 || ((type & 0xc) != 0xc && (dpl < cpl || dpl < rpl)))
            trap(c, V_GP, e);
        if (!(d >> 47 & 1))
            trap(c, V_NP, e);
    }
    return unpack(sel, d);
}
static void set_seg(CPU *c, int w, Seg s) {
    c->seg[w] = s;
    if (w == 4)
        c->fsbase = s.base;
    if (w == 5)
        c->gsbase = s.base;
}
static Seg load_cs(CPU *c, u32 sel, u32 cpl) { // for a transfer to privilege cpl
    u64 d;
    sel &= 0xffff;
    if (!(c->cr0 & 1)) {
        Seg s = c->seg[1];
        s.sel = sel, s.base = sel << 4;
        return s;
    }
    int e = sel & ~3u;
    if (!e || !descriptor(c, sel, &d))
        trap(c, V_GP, e);
    u32 type = d >> 40 & 31, dpl = d >> 45 & 3;
    if ((type & 0x18) != 0x18 || (type & 4 ? dpl > cpl : dpl != cpl) || (c->efer & 0x400 && (d >> 53 & 3) == 3))
        trap(c, V_GP, e);
    if (!(d >> 47 & 1))
        trap(c, V_NP, e);
    return unpack((sel & ~3u) | cpl, d);
}
static void set_mode(CPU *c) {
    u32 a = c->seg[1].attr;
    c->mode = c->efer & 0x400 && a >> 13 & 1 ? 8 : a >> 14 & 1 ? 4 : 2;
}
static void far(CPU *c, u32 sel, u64 ip, int n, int call, u64 *next) { // to a code segment; not through gates
    Seg s = load_cs(c, sel, c->cpl);
    if (call) {
        rd(c, spa(c, -2 * n), 1);
        push(c, c->seg[1].sel, n);
        push(c, *next, n);
    }
    c->seg[1] = s;
    set_mode(c);
    *next = ip;
}
/* Outside long mode: the real-mode vector table, or 16- and 32-bit gates. */
static void deliver_old(CPU *c, int vec, int err, int soft) {
    u64 fl = get_rflags(c);
    if (!(c->cr0 & 1)) {
        u32 v = rdk(c, c->idt.base + vec * 4, 4);
        push(c, fl, 2), push(c, c->seg[1].sel, 2), push(c, c->rip, 2);
        c->sfl &= ~(TF | IF);
        c->seg[1].sel = v >> 16, c->seg[1].base = v >> 16 << 4;
        c->rip = v & 0xffff;
        return;
    }
    if ((u32)vec * 8 + 7 > c->idt.limit)
        trap(c, V_GP, vec * 8 + 2);
    u64 d = rdk(c, c->idt.base + vec * 8, 8), cd;
    int type = d >> 40 & 15, dpl = d >> 45 & 3, n = type & 8 ? 4 : 2;
    if (!(d >> 47 & 1) || (type & 6) != 6 || (soft && dpl < (int)c->cpl))
        trap(c, V_GP, vec * 8 + 2);
    u32 sel = d >> 16 & 0xffff;
    if (!descriptor(c, sel, &cd))
        trap(c, V_GP, sel & ~3);
    u32 cpl = cd >> 42 & 1 ? c->cpl : cd >> 45 & 3;
    Seg cs = load_cs(c, sel, cpl);
    if (cpl < c->cpl) {
        u64 sp = rdk(c, c->tr.base + 4 + cpl * 8, 4), ss = rdk(c, c->tr.base + 8 + cpl * 8, 2), osp = c->r[RSP], oss = c->seg[2].sel;
        Seg s = get_seg(c, ss, 2, cpl);
        set_cpl(c, cpl);
        c->seg[2] = s;
        c->r[RSP] = sp;
        push(c, oss, n), push(c, osp, n);
    }
    push(c, fl, n), push(c, c->seg[1].sel, n), push(c, c->rip, n);
    if (err >= 0)
        push(c, err, n);
    c->seg[1] = cs;
    set_mode(c);
    c->rip = (d & 0xffff) | (n == 4 ? d >> 32 & 0xffff0000 : 0);
    c->sfl &= ~(TF | NT | (type & 1 ? 0 : IF));
}
/* Through the 64-bit IDT. Faults while delivering go to the caller's trap. */
static void deliver(CPU *c, int vec, int err, int soft) {
    c->nexc++;
    if (!(c->efer & 0x400)) {
        deliver_old(c, vec, err, soft);
        return;
    }
    if ((u32)vec * 16 + 15 > c->idt.limit)
        trap(c, V_GP, vec * 8 + 2);
    u64 lo = rdk(c, c->idt.base + vec * 16, 8), hi = rdk(c, c->idt.base + vec * 16 + 8, 8);
    int type = lo >> 40 & 15, dpl = lo >> 45 & 3, ist = lo >> 32 & 7;
    if (!(lo >> 47 & 1) || (type != 14 && type != 15) || (soft && dpl < (int)c->cpl))
        trap(c, V_GP, vec * 8 + 2);
    u64 target = (lo & 0xffff) | (lo >> 32 & 0xffff0000) | hi << 32, sp = c->r[RSP];
    u64 fl = get_rflags(c);
    int cs = lo >> 16 & 0xffff, old = c->cpl;
    if (ist)
        sp = rdk(c, c->tr.base + 0x1c + ist * 8, 8);
    else if (old)
        sp = rdk(c, c->tr.base + 4, 8);
    sp &= ~15ull;
    u64 fr[6] = {(u32)err, c->rip, c->seg[1].sel, fl, c->r[RSP], c->seg[2].sel};
    int n = err >= 0 ? 6 : 5;
    mem(c, sp - n * 8, fr + 6 - n, n * 8, 1, 0);
    set_cpl(c, 0);
    c->r[RSP] = sp - n * 8;
    c->seg[1] = (Seg){.sel = cs & ~3, .attr = 0xa09b, .limit = ~0u};
    c->mode = 8;
    if (old)
        c->seg[2] = (Seg){0};
    c->rip = target;
    c->sfl &= ~(TF | NT | (type == 14 ? IF : 0));
}
void cpu_exception(CPU *c, int vec, int err) {
    Trap t, *volatile save = c->jmp;
    volatile int v = vec, e = err, depth = 0;
    static int log = -1;
    if (log < 0)
        log = getenv("EXC_LOG") ? atoi(getenv("EXC_LOG")) : 0; // 1: all but page faults, 2: all, 3: those of 32-bit programs
    if (log && (log == 3 ? c->mode == 4 && c->cpl == 3 : vec != V_PF || log > 1)) {
        u64 pa, pb;
        u8 b[15] = {0};
        c->jmp = &t;
        fprintf(stderr, "interp: exc %d (%x) rip %llx cpl %d cr2 %llx cr3 %llx rsp %llx ax %llx cx %llx dx %llx bx %llx si %llx di %llx r8 %llx r9 %llx:", vec, err, c->rip, c->cpl, c->cr2, c->cr3, c->r[4], c->r[0], c->r[1], c->r[2], c->r[3], c->r[6], c->r[7], c->r[8], c->r[9]);
        if (!_setjmp(t.jb)) {
            cpu_fetch(c, c->mode == 8 ? c->rip : c->rip + c->seg[1].base, b, &pa, &pb);
            for (int i = 0; i < 15; i++)
                fprintf(stderr, " %02x", b[i]);
        }
        fputc('\n', stderr);
    }
    c->jmp = &t;
    if (_setjmp(t.jb)) {
        if (getenv("SF_LOG"))
            fprintf(stderr, "interp: exception %d (%x) while delivering %d at rip %llx\n", t.vec, t.err, v, c->rip);
        if (++depth == 2 || v == V_DF) {
            fprintf(stderr, "interp: triple fault: vector %d, rip %llx, cr2 %llx\n", vec, c->rip, c->cr2);
            u8 b[15] = {0};
            u64 pa, pb;
            cpu_fetch(c, c->mode == 8 ? c->rip : c->rip + c->seg[1].base, b, &pa, &pb);
            fprintf(stderr, "interp: ");
            for (int i = 0; i < 15; i++)
                fprintf(stderr, "%02x ", b[i]);
            for (int i = 0; i < 16; i++)
                fprintf(stderr, "%sr%d %llx", i & 7 ? " " : "\ninterp: ", i, c->r[i]);
            fprintf(stderr, "\ninterp: cr0 %llx cr3 %llx cr4 %llx cs %x\n", c->cr0, c->cr3, c->cr4, c->seg[1].sel);
            // Enough to tell a bad IDT from a bad GS base or a stray kernel-mode jump, should this ever come back.
            fprintf(stderr, "interp: cpl %d mode %d gs %llx kgs %llx idt %llx:%x gdt %llx:%x tr %llx last exit %llx, %llu exceptions, %llu interpreted\n",
                    c->cpl, c->mode, c->gsbase, c->kgsbase, c->idt.base, c->idt.limit, c->gdt.base, c->gdt.limit, c->tr.base,
                    c->exit, c->nexc, c->ninterp);
            for (int k = 0; k < 2; k++) {
                int g = k ? V_PF : V_DF;
                u64 w[2] = {0, 0};
                for (int h = 0; h < 2; h++)
                    if ((u32)g * 16 + 15 <= c->idt.limit && !mmu_translate(c, c->idt.base + g * 16 + h * 8, 0, 0, 0, &pa) && is_mem(c, pa) &&
                        (pa & 4095) <= 4088) // a broken IDT need not be aligned
                        memcpy(&w[h], c->ram + pa, 8);
                fprintf(stderr, "interp: idt[%d] %016llx %016llx\n", g, w[0], w[1]);
            }
            c->halted = 2;
            c->jmp = save;
            return;
        }
        v = V_DF;
        e = 0;
    }
    deliver(c, v, e, 0);
    c->jmp = save;
}
void cpu_reset(CPU *c) { // the state a 64-bit boot loader leaves; paging is the caller's
    memset(c->r, 0, sizeof c->r);
    memset(c->x, 0, sizeof c->x);
    c->fl = 0;
    c->sfl = c->df = 0;
    f_init(c);
    c->mxcsr = 0x1f80;
    memset(c->yh, 0, sizeof c->yh);
    c->xcr0 = 1;
    c->cr0 = 0x10033;
    c->cr4 = 0x620;
    c->efer = 0xd00 | EFER_SCE;
    c->cpl = 0;
    c->seg[1].sel = 8;
    c->seg[2].sel = 16;
    c->seg[1].attr = 0xa09b;
    c->seg[2].attr = 0xc093;
    c->mode = 8;
    c->pat = 0x0007040600070406;
    c->halted = 0;
    c->irq = 0;
    mmu_reset(c);
}
void cpu_reset_real(CPU *c) {
    cpu_reset(c);
    c->cr0 = 0x60000010;
    c->cr4 = c->efer = 0;
    for (int k = 0; k < 6; k++)
        c->seg[k] = (Seg){.limit = 0xffff, .attr = 0x93};
    c->seg[1] = (Seg){.sel = 0xf000, .base = 0xffff0000, .limit = 0xffff, .attr = 0x9b};
    c->idt = c->gdt = (Seg){.limit = 0xffff};
    c->ldt = c->tr = (Seg){0};
    c->rip = 0xfff0;
    c->r[RDX] = 0x6f1;
    c->mode = 2;
    memset(c->mtrr, 0, sizeof c->mtrr);
    mmu_reset(c);
}
static int is_mtrr(u32 m) {
    return (m >= 0x200 && m < 0x210) || m == 0x250 || m == 0x258 || m == 0x259 || (m >= 0x268 && m < 0x270) || m == 0x2ff;
}
static u64 msr_rd(CPU *c, u32 m) {
    u64 v;
    if (pc_hyperv && (m >> 16) == 0x4000 && pc_hv_msr(c, m, &v, 0))
        return v;
    if (is_mtrr(m))
        return c->mtrr[m - 0x200];
    switch (m) {
    case 0xfe: return 0x508; // 8 variable ranges, fixed ranges, write combining
    case 0x10: return host_ns() + c->tscadj;
    case 0x1b: return c->apicbase;
    case 0x277: return c->pat;
    case 0xc0000080: return c->efer;
    case 0xc0000081: return c->star;
    case 0xc0000082: return c->lstar;
    case 0xc0000083: return c->cstar;
    case 0xc0000084: return c->sfmask;
    case 0xc0000100: return c->fsbase;
    case 0xc0000101: return c->gsbase;
    case 0xc0000102: return c->kgsbase;
    case 0x174: case 0x175: case 0x176: return c->sysenter[m - 0x174];
    case 0x10a: return 1 | 1 << 1 | 1 << 3 | 1 << 5 | 1 << 6 | 1 << 8 | 1 << 13 | 1 << 14 | 1 << 15 | 1 << 17 | 1 << 24; // free of the known leaks
    case 0x3a: return 1; // feature control: locked, no VMX
    case 0x17: case 0x48: case 0x8b: case 0x1a0: case 0x1d9: case 0x34: case 0x179: case 0x17a: return 0;
    case 0x6e0: return pc_tscdeadline_rd(c);
    }
    if (getenv("SF_LOG"))
        fprintf(stderr, "interp: rdmsr %x at %llx\n", m, c->rip);
    GP0;
}
static void syscall_setup(CPU *c) { // what the code in the VM needs
    c->sc_cs = c->star >> 32 & 0xfffc;
    c->sc_ss = c->sc_cs + 8;
    c->sr_cs = (c->star >> 48) + 16 | 3;
    c->sr_ss = (c->star >> 48) + 8 | 3;
    c->sc_mode = !(c->efer & EFER_SCE) || !(c->lstar >> 63) || !(c->sfmask & DF) || !(c->sfmask & TF) ? 0 : (c->sfmask & STATUS) == STATUS ? 1 : !(c->sfmask & STATUS) ? 2 : 0;
}
static void msr_wr(CPU *c, u32 m, u64 v) {
    if (pc_hyperv && (m == 0x10 || (m >> 16) == 0x4000) && pc_hv_msr(c, m, &v, 1))
        return;
    if (is_mtrr(m)) {
        c->mtrr[m - 0x200] = v;
        return;
    }
    switch (m) {
    case 0x10: c->tscadj = v - host_ns(); return;
    case 0x1b: c->apicbase = v; return;
    case 0x277: c->pat = v; return;
    case 0xc0000080:
        if ((c->efer ^ v) & EFER_NXE)
            c->efer ^= EFER_NXE, mmu_reset(c);
        c->efer = (c->efer & 0x400) | (v & 0xb01);
        syscall_setup(c);
        return;
    case 0xc0000081:
        c->star = v;
        syscall_setup(c);
        return;
    case 0xc0000083: c->cstar = v; return;
    case 0xc0000084:
        c->sfmask = v;
        syscall_setup(c);
        return;
    case 0x174: case 0x175: case 0x176: c->sysenter[m - 0x174] = v; return;
    case 0x48: case 0x49: case 0x8b: case 0x1a0: case 0x1d9: case 0x17a: return; // 48, 49: nothing to hold back or flush
    case 0x6e0: pc_tscdeadline(c, v); return;
    }
    if (((s64)(v << 16) >> 16) != (s64)v)
        GP0;
    switch (m) {
    case 0xc0000082:
        c->lstar = v;
        syscall_setup(c);
        return;
    case 0xc0000100: c->fsbase = v; return;
    case 0xc0000101: c->gsbase = v; return;
    case 0xc0000102: c->kgsbase = v; return;
    }
    if (getenv("SF_LOG"))
        fprintf(stderr, "interp: wrmsr %x %llx at %llx\n", m, v, c->rip);
    GP0;
}
static void cpuid(CPU *c) {
    u32 l = c->r[RAX], sub = c->r[RCX], a = 0, b = 0, cx = 0, d = 0;
    static const char brand[49] = "Superfast virtual CPU";
    switch (l) {
    case 0: a = 0x16; b = 0x756e6547; d = 0x49656e69; cx = 0x6c65746e; break;
    case 1:
        a = 0x000006f1;
        b = 0x00000800 | ncpu << 16 | c->id << 24;
        cx = 1 | 1 << 1 | 1 << 25 | 1 << 9 | 1 << 19 | 1 << 20 | 1 << 22 | 1 << 23 | 1 << 13 | 1 << 17 | 1 << 24 | 1u << 31; // PCLMULQDQ, AES, CX16, PCID, TSC deadline, hypervisor
        d = 1 << 0 | 1 << 2 | 1 << 3 | 1 << 4 | 1 << 5 | 1 << 6 | 1 << 8 | 1 << 9 | 1 << 11 | 1 << 12 | 1 << 7 | 1 << 14 | 1 << 13 | 1 << 23 | 1 << 15 | 1 << 16 | 1 << 19 | 1 << 24 | 1 << 25 | 1 << 26 | (ncpu > 1) << 28;
        if (interp_avx && c->efer & 0x400) // a 32-bit system gets none of it
            cx |= 1 << 26 | (c->cr4 >> 18 & 1) << 27; // XSAVE, and OSXSAVE as CR4 has it
        if (interp_avx == 2 && c->mode == 8) // 32-bit code is not told: the JIT leaves its AVX to the interpreter, so SSE is far faster there
            cx |= 1 << 28 | 1 << 12 | 1 << 29; // AVX, FMA, F16C
        break;
    case 2: a = 0x00feff01; break;
    case 4: // 64 KiB 8-way L1D and L1I, 4 MiB 16-way L2
        if (sub < 3) {
            a = (sub == 0 ? 1 : sub == 1 ? 2 : 3) | (sub < 2 ? 1 : 2) << 5 | 1 << 8 | (ncpu - 1) << 26;
            b = 63 | (sub < 2 ? 7 : 15) << 22;
            cx = sub < 2 ? 127 : 4095;
        }
        break;
    case 6: a = 4; break; // the APIC timer never stops
    case 7:
        if (!sub)
            b = 1 << 3 | 1 << 8 | 1 << 9 | 1 << 10, d = 1 << 29; // INVPCID, which Windows wants before it turns on PCIDs; fast REP MOVSB; IA32_ARCH_CAPABILITIES
        if (!sub && interp_avx == 2 && c->mode == 8)
            b |= 1 << 5; // AVX2
        if (!sub && interp_sha)
            b |= 1 << 29; // SHA
        break;
    case 0xb: // one thread a core, all cores in one package
        a = !sub ? 0 : sub == 1 ? 3 : 0, b = !sub ? 1 : sub == 1 ? ncpu : 0, cx = sub < 2 ? sub | (sub + 1) << 8 : sub, d = c->id;
        break;
    case 0xd: // XSAVE areas: x87, SSE and the upper halves of YMM
        if (!interp_avx || !(c->efer & 0x400))
            break;
        if (!sub)
            a = 7, b = c->xcr0 & 4 ? 832 : 576, cx = 832;
        else if (sub == 1)
            a = 1; // XSAVEOPT
        else if (sub == 2)
            a = 256, b = 576;
        break;
    case 0x15: a = b = 1, cx = 1000000000; break; // the TSC runs at 1 GHz
    case 0x16: a = b = cx = 1000; break;
    case 0x40000000:
        if (pc_hyperv)
            a = 0x40000006, b = 0x7263694d, cx = 0x666f736f, d = 0x76482074; // Microsoft Hv
        else
            a = l, b = cx = d = 0x46535346;
        break;
    case 0x40000001: if (pc_hyperv) a = 0x31237648; break; // Hv#1
    case 0x40000002: if (pc_hyperv) a = 19045, b = 10 << 16; break;
    case 0x40000003:
        if (pc_hyperv) {
            // Reference counter, SynIC, timers, hypercall MSRs, VP index, reference TSC.
            a = 1 << 1 | 1 << 2 | 1 << 3 | 1 << 5 | 1 << 6 | 1 << 9;
            d = 1 << 19 | 1 << 10; // direct synthetic timers; crash registers: Windows says why it stopped
        }
        break;
    case 0x40000004: if (pc_hyperv) a = 1 << 5; break; // relaxed timing
    case 0x40000005: if (pc_hyperv) a = b = MAXCPU; break;
    case 0x40000006: break;
    case 0x80000000: a = 0x80000008; break;
    case 0x80000001: cx = 1 | 1 << 5 | 1 << 8; d = 1 << 11 | 1 << 20 | 1 << 29; break;
    case 0x80000002 ... 0x80000004: {
        u32 w[4];
        memcpy(w, brand + (l - 0x80000002) * 16, 16);
        a = w[0], b = w[1], cx = w[2], d = w[3];
        break;
    }
    case 0x80000006: cx = 0x10008040; break;
    case 0x80000007: d = 1 << 8; break; // invariant TSC
    case 0x80000008: a = 0x3027; break;
    }
    c->r[RAX] = a;
    c->r[RBX] = b;
    c->r[RCX] = cx;
    c->r[RDX] = d;
}
#define AREG(R, V) (c->r[R] = am == 0xffff ? (c->r[R] & ~am) | ((V) & am) : (V) & am) // an address-sized write
/* ---- XSAVE: the FXSAVE area, a 64-byte header, then the upper halves of YMM ---- */
int interp_avx;
#define CR4_OSXSAVE (1u << 18)
static u64 fx_ptrmask(const CPU *c, const Insn *i) {
    return c->mode == 8 && (i->rex & 8) ? ~0ull : 0xffffffff;
}
static void xstate(CPU *c, const Insn *i, int g) { // 4 XSAVE, 5 XRSTOR, 6 XSAVEOPT
    if (!interp_avx || !(c->cr4 & CR4_OSXSAVE))
        UD;
    if (c->cr0 & 8)
        trap(c, V_NM, -1);
    static const u8 zero[256];
    u64 va = ea(c, i), want = c->xcr0 & ((u32)c->r[RAX] | c->r[RDX] << 32), bv;
    int n = c->mode == 8 ? 256 : 128;
    u8 a[832];
    if (va & 63 || va + 831 < va)
        GP0;
    if (g != 5) {
        u64 used = (c->fcw != 0x37f || c->fsw || c->ftw || c->fip || c->fdp || memcmp(c->st, zero, sizeof c->st)) |
                   (c->mxcsr != 0x1f80 || memcmp(c->x, zero, n)) << 1 | !!memcmp(c->yh, zero, n) << 2;
        u64 put = g == 6 ? want & used : want; // XSAVEOPT leaves out what is in its initial state
        u64 last = va + (put & 4 ? 575 + n : 519);
        xlate(c, va, 1, USER); // both pages first: a fault changes nothing
        if ((va ^ last) >> 12)
            xlate(c, last & ~4095ull, 1, USER);
        bv = (rd(c, va + 512, 8) & ~want) | (want & used);
        if (put & 1) {
            f_fxsave(c, a, fx_ptrmask(c, i));
            mem(c, va, a, 24, 1, USER);
            mem(c, va + 32, a + 32, 128, 1, USER);
        }
        if (want & 6) // with SSE or AVX, whatever state they are in
            wr(c, va + 24, c->mxcsr | 0xffffull << 32, 8);
        if (put & 2)
            mem(c, va + 160, c->x, n, 1, USER);
        if (put & 4)
            mem(c, va + 576, c->yh, n, 1, USER);
        wr(c, va + 512, bv, 8);
        return;
    }
    u32 mx;
    u64 h[3];
    mem(c, va + 512, h, 24, 0, USER);
    bv = h[0];
    if (bv & ~c->xcr0 || h[1] || h[2])
        GP0;
    mem(c, va, a, bv & want & 4 ? 576 + n : 512, 0, USER); // everything is read before anything changes
    memcpy(&mx, a + 24, 4);
    if (want & 6 && mx >> 16)
        GP0;
    if (want & 6)
        c->mxcsr = mx;
    if (want & bv & 1)
        f_fxrstor(c, a, fx_ptrmask(c, i));
    else if (want & 1) {
        f_init(c);
        c->fip = c->fdp = 0;
        memset(c->st, 0, sizeof c->st);
    }
    if (want & 2)
        memcpy(c->x, bv & 2 ? a + 160 : zero, n);
    if (want & 4)
        memcpy(c->yh, bv & 4 ? a + 576 : zero, n);
}
// SSE code is translated for one setting of CR0.EM and TS: no remembered jump or return may lead to code for another.
static void fpu_bits(CPU *c, u64 old) {
    if ((old ^ c->cr0) & 12 && mmu_on_flush)
        mmu_on_flush(c, 5);
}
static void sys(CPU *c, const Insn *i, u64 *next) {
    int g = i->reg & 7, o = i->opc;
#define PRIV                                                                                                           \
    if (c->cpl)                                                                                                        \
    GP0
    switch (o) {
    case 0x9b: // WAIT/FWAIT
        if ((c->cr0 & 10) == 10) // MP and TS
            trap(c, V_NM, -1);
        if (c->fsw & FES && c->cr0 & 32)
            trap(c, 16, -1);
        return;
    case 0x382: { // INVPCID
        PRIV;
        u64 type = c->mode == 8 ? c->r[i->reg & 15] : (u32)c->r[i->reg & 7], a = ea(c, i);
        u64 lo = rd(c, a, 8), hi = rd(c, a + 8, 8);
        if (type > 3 || (type < 2 && lo >> 12) || (!type && (s64)(hi << 16) >> 16 != (s64)hi))
            GP0;
        mmu_invpcid(c, type, lo & 0xfff, hi);
        return;
    }
    case 0xcc:
    case 0xcd:
    case 0xce: {
        if (o == 0xce && !(get_rflags(c) & OF))
            return;
        int vec = o == 0xcc ? 3 : o == 0xce ? 4 : (u8)i->imm;
        u64 rip = c->rip;
        c->rip = *next;
        Trap *up = c->jmp, t;
        c->jmp = &t;
        if (_setjmp(t.jb)) { // the fault belongs to the INT itself
            c->rip = rip;
            c->jmp = up;
            trap(c, t.vec, t.err);
        }
        if (getenv("EXC_LOG")) {
            fprintf(stderr, "interp: int %d at rip %llx cpl %d:", vec, c->rip, c->cpl);
            for (int k = 0; k < 16; k++)
                fprintf(stderr, " %llx", c->r[k]);
            for (u64 k = 0, pa; k < 400; k++)
                if (!mmu_translate(c, c->r[RSP] + k * 8, 0, 0, 0, &pa) && is_mem(c, pa) &&
                        (pa & 4095) <= 4088) // a broken IDT need not be aligned
                    fprintf(stderr, "%s%llx", k ? " " : "\ninterp:   stack ", *(u64 *)(c->ram + pa));
            fputc('\n', stderr);
        }
        deliver(c, vec, -1, 1);
        c->jmp = up;
        *next = c->rip;
        return;
    }
    case 0xcf: {
        int n = i->osz, real = !(c->cr0 & 1);
        u64 f[5];
        if (c->sfl & NT && !(c->efer & 0x400) && !real)
            UD; // task return
        for (int k = 0; k < 3; k++)
            f[k] = rd(c, spa(c, k * n), n);
        u32 cpl = real ? 0 : f[1] & 3;
        if (cpl < c->cpl)
            GP0;
        int five = c->mode == 8 || cpl != c->cpl;
        for (int k = 3; five && k < 5; k++)
            f[k] = rd(c, spa(c, k * n), n);
        u64 keep = c->cpl ? IF | 3 << 12 : 0, old = get_rflags(c);
        if (c->cpl && c->cpl <= (c->sfl >> 12 & 3))
            keep &= ~(u64)IF;
        if (n == 2)
            f[2] = (f[2] & 0xffff) | (old & ~0xffffull);
        Seg cs = load_cs(c, f[1], cpl);
        if (cs.attr >> 13 & 1 && c->efer & 0x400 && ((s64)(f[0] << 16) >> 16) != (s64)f[0])
            GP0;
        Seg ss = c->seg[2];
        if (five && !real)
            ss = get_seg(c, f[4], 2, cpl);
        if (!five)
            spadd(c, 3 * n);
        set_rflags(c, (f[2] & ~keep) | (old & keep));
        *next = f[0];
        c->seg[1] = cs;
        c->seg[2] = ss;
        set_cpl(c, cpl);
        set_mode(c);
        if (five)
            c->r[RSP] = n == 2 || (c->mode != 8 && !(ss.attr >> 14 & 1)) ? (c->r[RSP] & ~0xffffull) | (f[3] & 0xffff) : f[3];
        return;
    }
    case 0x9a:
    case 0xea:
        far(c, i->imm & 0xffff, i->disp, i->osz, o == 0x9a, next);
        return;
    case 0xff: { // far, through memory
        if (!i->mem)
            UD;
        u64 a = ea(c, i), ip = rd(c, a, i->osz);
        far(c, rd(c, a + i->osz, 2), ip, i->osz, g == 3, next);
        return;
    }
    case 0xca:
    case 0xcb: {
        int n = i->osz, real = !(c->cr0 & 1), im = o == 0xca ? (u16)i->imm : 0;
        u64 ip = rd(c, spa(c, 0), n), csel = rd(c, spa(c, n), n) & 0xffff;
        u32 cpl = real ? 0 : csel & 3;
        if (cpl < c->cpl)
            GP0;
        Seg cs = load_cs(c, csel, cpl);
        if (cpl > c->cpl) {
            u64 sp = rd(c, spa(c, 2 * n + im), n), ss = rd(c, spa(c, 3 * n + im), n);
            c->seg[2] = get_seg(c, ss, 2, cpl);
            c->r[RSP] = sp + im;
        } else
            spadd(c, 2 * n + im);
        c->seg[1] = cs;
        set_cpl(c, cpl);
        set_mode(c);
        *next = ip;
        return;
    }
    case 0x06: case 0x0e: case 0x16: case 0x1e: push(c, c->seg[o >> 3].sel, i->osz); return;
    case 0x1a0: case 0x1a8: push(c, c->seg[o == 0x1a0 ? 4 : 5].sel, i->osz == 4 && c->mode == 8 ? 8 : i->osz); return;
    case 0x07: case 0x17: case 0x1f: case 0x1a1: case 0x1a9: {
        int n = i->osz == 4 && c->mode == 8 ? 8 : i->osz, s = o == 0x1a1 ? 4 : o == 0x1a9 ? 5 : o >> 3;
        Seg v = get_seg(c, rd(c, spa(c, 0), n) & 0xffff, s, c->cpl);
        spadd(c, n);
        set_seg(c, s, v);
        return;
    }
    case 0xc4: case 0xc5: case 0x1b2: case 0x1b4: case 0x1b5: { // LES, LDS, LSS, LFS, LGS
        if (!i->mem)
            UD;
        int s = o == 0xc4 ? 0 : o == 0xc5 ? 3 : o & 7;
        u64 a = ea(c, i), v = rd(c, a, i->osz);
        set_seg(c, s, get_seg(c, rd(c, a + i->osz, 2), s, c->cpl));
        wreg(c, i, i->reg, i->osz, v);
        return;
    }
    case 0x60: {
        u64 sp = c->r[RSP], t[8];
        for (int k = 0; k < 8; k++)
            t[k] = k == RSP ? sp : c->r[k];
        rd(c, spa(c, -8 * i->osz), 1);
        for (int k = 0; k < 8; k++)
            push(c, t[k], i->osz);
        return;
    }
    case 0x61: {
        rd(c, spa(c, 8 * i->osz - 1), 1);
        for (int k = 7; k >= 0; k--) {
            u64 v = pop(c, i->osz);
            if (k != RSP)
                wreg(c, &(Insn){.rex = 1}, k, i->osz, v);
        }
        return;
    }
    case 0x62: { // BOUND
        if (!i->mem)
            UD;
        u64 a = ea(c, i), lo = rd(c, a, i->osz), hi = rd(c, a + i->osz, i->osz);
        s64 v = i->osz == 2 ? (s16)c->r[i->reg] : (s32)c->r[i->reg];
        if (v < (i->osz == 2 ? (s16)lo : (s32)lo) || v > (i->osz == 2 ? (s16)hi : (s32)hi))
            trap(c, 5, -1);
        return;
    }
    case 0x63: { // ARPL
        if (!(c->cr0 & 1))
            UD;
        u64 a = i->mem ? ea(c, i) : 0, v = get(c, i, K_RM, 2, a), s = c->r[i->reg] & 3;
        if ((v & 3) < s)
            put(c, i, K_RM, 2, a, (v & ~3ull) | s), setf(c, ZF, ZF);
        else
            setf(c, ZF, 0);
        return;
    }
    case 0xc8: { // ENTER
        int n = i->osz, lv = i->imm >> 16 & 31;
        if (lv) {
            u64 m = spmask(c), bp = c->r[RBP], v[32];
            for (int k = 1; k < lv; k++)
                bp -= n, v[k] = rd(c, c->mode == 8 ? bp : (u32)(c->seg[2].base + (bp & m)), n);
            rd(c, spa(c, -n * (lv + 1) - (s64)(i->imm & 0xffff)), 1);
            push(c, c->r[RBP], n);
            u64 fr = c->r[RSP];
            for (int k = 1; k < lv; k++)
                push(c, v[k], n);
            push(c, fr, n);
            wreg(c, &(Insn){.rex = 1}, RBP, n, fr);
            spadd(c, -(s64)(i->imm & 0xffff));
            return;
        }
        rd(c, spa(c, -n - (s64)(i->imm & 0xffff)), 1);
        push(c, c->r[RBP], n);
        wreg(c, &(Insn){.rex = 1}, RBP, n, c->r[RSP]);
        spadd(c, -(s64)(i->imm & 0xffff));
        return;
    }
    case 0xd7: {
        Insn t = *i;
        t.base = RBX, t.index = -1, t.disp = c->r[RAX] & 0xff, t.rip = 0;
        c->r[RAX] = (c->r[RAX] & ~0xffull) | rd(c, ea(c, &t), 1);
        return;
    }
    case 0x27: case 0x2f: { // DAA, DAS
        u32 al = c->r[RAX] & 0xff, old = al, cf = c->fl & CF, f = 0;
        int s = o == 0x2f ? -1 : 1;
        if ((al & 15) > 9 || c->fl & AF)
            al += 6 * s, f |= AF;
        if (old > 0x99 || cf)
            al += 0x60 * s, f |= CF;
        else if (s < 0 && f & AF && old < 6)
            f |= CF;
        c->r[RAX] = (c->r[RAX] & ~0xffull) | (al & 0xff);
        setf(c, SF | ZF | PF | AF | CF, szp(al & 0xff, 1) | f);
        return;
    }
    case 0x37: case 0x3f: { // AAA, AAS
        u32 ax = c->r[RAX] & 0xffff, f = 0;
        if ((ax & 15) > 9 || c->fl & AF)
            ax += o == 0x37 ? 0x106 : -0x106, f = AF | CF;
        c->r[RAX] = (c->r[RAX] & ~0xffffull) | (ax & 0xff0f);
        setf(c, AF | CF, f);
        return;
    }
    case 0xd4: case 0xd5: { // AAM, AAD
        u32 b = i->imm & 0xff, al = c->r[RAX] & 0xff, ah = c->r[RAX] >> 8 & 0xff;
        if (o == 0xd4 && !b)
            trap(c, V_DE, -1);
        u32 ax = o == 0xd4 ? al / b << 8 | al % b : (al + ah * b) & 0xff;
        c->r[RAX] = (c->r[RAX] & ~0xffffull) | ax;
        setf(c, SF | ZF | PF, szp(ax & 0xff, 1));
        return;
    }
    case 0xd6: c->r[RAX] = (c->r[RAX] & ~0xffull) | (c->fl & CF ? 0xff : 0); return;
    case 0x6c ... 0x6f: { // INS, OUTS
        int n = o & 1 ? (i->osz == 2 ? 2 : 4) : 1, out = o & 2;
        u32 port = c->r[RDX] & 0xffff;
        u64 am = amask(i->asz), step = c->df ? -(u64)n : (u64)n;
        if ((c->sfl >> 12 & 3) < c->cpl)
            GP0;
        while (!i->rep || c->r[RCX] & am) {
            u64 v;
            if (out) {
                u64 a = (c->r[RSI] & am) + (c->mode == 8 ? lin(c, i->seg) : segbase(c, i->sg));
                v = rd(c, c->mode == 8 ? a : (u32)a, n);
                c->io(c, port, n, 1, v);
                AREG(RSI, c->r[RSI] + step);
            } else {
                u64 a = (c->r[RDI] & am) + (c->mode == 8 ? 0 : segbase(c, 0));
                xlate(c, c->mode == 8 ? a : (u32)a, 1, USER);
                v = c->io(c, port, n, 0, 0);
                wr(c, c->mode == 8 ? a : (u32)a, v, n);
                AREG(RDI, c->r[RDI] + step);
            }
            if (!i->rep)
                break;
            AREG(RCX, c->r[RCX] - 1);
        }
        return;
    }
    case 0x102: case 0x103: { // LAR, LSL
        u32 v = get(c, i, K_RM, 2, i->mem ? ea(c, i) : 0), type;
        u64 d;
        setf(c, ZF, 0);
        if (!(v & ~3u) || !descriptor(c, v, &d))
            return;
        type = d >> 40 & 31;
        u32 dpl = d >> 45 & 3, conf = (type & 0x1c) == 0x1c;
        if (type < 16 && !(type == 2 || type == 9 || type == 11 || (type == 12 && o == 0x102)))
            return;
        if (!conf && (dpl < c->cpl || dpl < (v & 3)))
            return;
        u32 lim = (d & 0xffff) | (d >> 32 & 0xf0000);
        if (d >> 55 & 1)
            lim = lim << 12 | 0xfff;
        wreg(c, i, i->reg, i->osz, o == 0x102 ? d >> 32 & 0xf0ff00 : lim);
        setf(c, ZF, ZF);
        return;
    }
    case 0xe4 ... 0xe7:
    case 0xec ... 0xef: {
        if ((c->sfl >> 12 & 3) < c->cpl)
            GP0;
        u32 port = o < 0xe8 ? (u8)i->imm : c->r[RDX] & 0xffff;
        if (getenv("PORTS")) { // which ports, every 2^20 accesses
            static u32 cnt[65536], tot; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
            pthread_mutex_lock(&mu); cnt[port]++;
            if (!(++tot & 0xfffff)) { fprintf(stderr, "interp: "); for (int q = 0; q < 6; q++) { u32 m = 0; for (u32 k = 0; k < 65536; k++) if (cnt[k] > cnt[m]) m = k; fprintf(stderr, "port %x %u%s", m, cnt[m], q == 5 ? "\n" : ", "); cnt[m] = 0; } memset(cnt, 0, sizeof cnt); }
            pthread_mutex_unlock(&mu);
        }
        int n = o & 1 ? (i->osz == 8 ? 4 : i->osz) : 1;
        if (o & 2) {
            if (c->io)
                c->io(c, port, n, 1, c->r[RAX] & msk(n));
        } else {
            Insn t = *i;
            t.rex = 1;
            wreg(c, &t, RAX, n, c->io ? c->io(c, port, n, 0, 0) : ~0ull);
        }
        return;
    }
    case 0xf4:
        if (hlt_user) { // for the checker
            c->halted = 1;
            return;
        }
        PRIV;
        c->halted = 1;
        return;
    case 0xfa:
    case 0xfb:
        if ((c->sfl >> 12 & 3) < c->cpl)
            GP0;
        if (o & 1 && !(c->sfl & IF))
            c->shadow = 1, c->irq = 1;
        c->sfl = (c->sfl & ~IF) | (o & 1 ? IF : 0);
        return;
    case 0x8c: {
        int s = g;
        if (s > 5)
            UD;
        if (i->mem)
            wr(c, ea(c, i), c->seg[s].sel, 2);
        else
            wreg(c, i, i->rm, i->osz, c->seg[s].sel);
        return;
    }
    case 0x8e: {
        u32 v = get(c, i, K_RM, 2, i->mem ? ea(c, i) : 0);
        if (g == 1 || g > 5)
            UD;
        set_seg(c, g, get_seg(c, v, g, c->cpl));
        return;
    }
    case 0x100:
        if (g < 2) {
            u32 v = g ? c->tr.sel : c->ldt.sel;
            if (i->mem)
                wr(c, ea(c, i), v, 2);
            else
                wreg(c, i, i->rm, i->osz, v);
            return;
        }
        if (g < 4) {
            PRIV;
            u32 v = get(c, i, K_RM, 2, i->mem ? ea(c, i) : 0);
            Seg *s = g == 3 ? &c->tr : &c->ldt;
            if (v & ~3u) {
                if ((v & ~7u) + 7 > c->gdt.limit || v & 4)
                    trap(c, V_GP, v & ~3u);
                u64 a = c->gdt.base + (v & ~7u), d = rdk(c, a, 8), h = c->efer & 0x400 ? rdk(c, a + 8, 8) : 0;
                s->base = (d >> 16 & 0xffffff) | (d >> 32 & 0xff000000) | h << 32;
                s->limit = (d & 0xffff) | (d >> 32 & 0xf0000);
                if (g == 3) { // the task is busy now
                    u8 t = (d >> 40 & 255) | 2;
                    mem(c, a + 5, &t, 1, 1, 0);
                }
            }
            s->sel = v;
            return;
        }
        if (g < 6) { // VERR, VERW
            u32 v = get(c, i, K_RM, 2, i->mem ? ea(c, i) : 0);
            u64 d;
            int ok = 0;
            if (v & ~3u && descriptor(c, v, &d)) {
                u32 t = d >> 40 & 31, dpl = d >> 45 & 3;
                ok = t & 16 && ((t & 0xc) == 0xc || (dpl >= c->cpl && dpl >= (v & 3))) && (g == 4 ? (t & 0xa) != 8 : (t & 0xa) == 2);
            }
            setf(c, ZF, ok ? ZF : 0);
            return;
        }
        UD;
    case 0x101:
        if (i->mem) {
            u64 a = ea(c, i);
            if (g == 0 || g == 1) {
                Seg *s = g ? &c->idt : &c->gdt;
                wr(c, a, s->limit, 2);
                wr(c, a + 2, s->base, c->mode == 8 ? 8 : 4);
                return;
            }
            if (g == 2 || g == 3) {
                PRIV;
                Seg *s = g == 3 ? &c->idt : &c->gdt;
                u32 l = rd(c, a, 2);
                s->base = rd(c, a + 2, c->mode == 8 ? 8 : 4) & (i->osz == 2 && c->mode != 8 ? 0xffffff : ~0ull);
                s->limit = l;
                return;
            }
            if (g == 7) {
                PRIV;
                mmu_invlpg(c, a);
                return;
            }
        } else if (g == 7 && (i->rm & 7) == 0) {
            PRIV;
            u64 t = c->gsbase;
            c->gsbase = c->kgsbase;
            c->kgsbase = t;
            return;
        } else if (g == 7 && (i->rm & 7) == 1) { // rdtscp
            u64 t = msr_rd(c, 0x10);
            c->r[RAX] = (u32)t;
            c->r[RDX] = t >> 32;
            c->r[RCX] = 0;
            return;
        } else if (g == 2 && (i->rm & 7) < 2) { // xgetbv, xsetbv
            if (!interp_avx || !(c->cr4 & CR4_OSXSAVE))
                UD;
            if (i->rm & 1)
                PRIV;
            if ((u32)c->r[RCX])
                GP0;
            if (!(i->rm & 1)) {
                c->r[RAX] = (u32)c->xcr0, c->r[RDX] = c->xcr0 >> 32;
                return;
            }
            u64 v = (u32)c->r[RAX] | c->r[RDX] << 32;
            if (v != 1 && v != 3 && v != 7)
                GP0;
            c->xcr0 = v;
            return;
        }
        if (g == 4) {
            wreg(c, i, i->rm, i->osz, c->cr0);
            return;
        }
        if (g == 6) {
            PRIV;
            u64 old = c->cr0;
            c->cr0 = (c->cr0 & ~0xeull) | (get(c, i, K_RM, 2, i->mem ? ea(c, i) : 0) & 0xf);
            fpu_bits(c, old);
            set_mode(c);
            return;
        }
        UD;
    case 0x105:
        if (!(c->efer & EFER_SCE))
            UD;
        c->r[RCX] = *next;
        c->r[11] = get_rflags(c);
        c->seg[1] = (Seg){.sel = c->star >> 32 & 0xfffc, .attr = 0xa09b, .limit = ~0u};
        c->seg[2] = (Seg){.sel = c->seg[1].sel + 8, .attr = 0xc093, .limit = ~0u};
        set_rflags(c, c->r[11] & ~c->sfmask);
        set_cpl(c, 0);
        *next = c->mode == 8 ? c->lstar : c->cstar;
        c->mode = 8;
        return;
    case 0x107:
        if (!(c->efer & EFER_SCE))
            UD;
        PRIV;
        set_rflags(c, c->r[11]);
        c->seg[1] = (Seg){.sel = (c->star >> 48) + (i->osz == 8 ? 16 : 0) | 3, .attr = i->osz == 8 ? 0xa0fb : 0xc0fb, .limit = ~0u};
        c->seg[2] = (Seg){.sel = (c->star >> 48) + 8 | 3, .attr = 0xc0f3, .limit = ~0u};
        c->mode = i->osz == 8 ? 8 : 4;
        set_cpl(c, 3);
        *next = i->osz == 8 ? c->r[RCX] : (u32)c->r[RCX];
        return;
    case 0x106: {
        PRIV;
        u64 old = c->cr0;
        c->cr0 &= ~8ull;
        fpu_bits(c, old);
        return;
    }
    case 0x108:
    case 0x109:
        PRIV;
        return;
    case 0x120:
        PRIV;
        switch (i->reg) {
        case 0: c->r[i->rm] = c->cr0; return;
        case 2: c->r[i->rm] = c->cr2; return;
        case 3: c->r[i->rm] = c->cr3; return;
        case 4: c->r[i->rm] = c->cr4; return;
        case 8: c->r[i->rm] = c->cr8; return;
        }
        UD;
    case 0x122: {
        PRIV;
        u64 v = c->r[i->rm];
        switch (i->reg) {
        case 0: {
            u64 old = c->cr0;
            v = (v & 0xe005003f) | 0x10;
            if (v & CR0_PG && (!(v & 1) || (c->efer & 0x100 && !(c->cr4 & 0x20))))
                GP0;
            c->cr0 = v;
            c->efer = (c->efer & ~0x400ull) | (v & CR0_PG && c->efer & 0x100 ? 0x400 : 0);
            if ((old ^ v) & (CR0_PG | 1))
                set_mode(c);
            if ((old ^ v) & (CR0_PG | CR0_WP))
                mmu_reset(c);
            fpu_bits(c, old);
            return;
        }
        case 2: c->cr2 = v; return;
        case 3:
            mmu_cr3(c, v);
            return;
        case 4: {
            u64 old = c->cr4;
            if (v >> 17 & 1 && !(old >> 17 & 1) && c->cr3 & 0xfff)
                GP0;
            c->cr4 = v;
            if ((old ^ v) & 4 && mmu_on_flush) // RDTSC for CPL 3
                mmu_on_flush(c, 2);
            if ((old ^ v) & (1 << 4 | 1 << 5 | 1 << 7 | 1 << 17 | 1 << 20))
                mmu_reset(c);
            return;
        }
        case 8:
            if (v > 15)
                GP0;
            c->cr8 = v;
            c->irq = 1;
            return;
        }
        UD;
    }
    case 0x121:
        PRIV;
        c->r[i->rm] = c->dr[g] | (g == 6 ? 0xffff0ff0 : g == 7 ? 0x400 : 0); // the bits that always read as 1
        return;
    case 0x123:
        PRIV;
        c->dr[g] = c->r[i->rm];
        return;
    case 0x130:
        PRIV;
        msr_wr(c, c->r[RCX], (u32)c->r[RAX] | c->r[RDX] << 32);
        return;
    case 0x131:
    case 0x132: {
        if (o == 0x132)
            PRIV;
        u64 v = msr_rd(c, o == 0x131 ? 0x10 : (u32)c->r[RCX]);
        c->r[RAX] = (u32)v;
        c->r[RDX] = v >> 32;
        return;
    }
    case 0x1a2: cpuid(c); return;
    case 0x1ae:
        if (!i->mem)
            UD;
        if (g == 2) {
            u32 v = rd(c, ea(c, i), 4);
            if (v >> 16)
                GP0;
            c->mxcsr = v;
            return;
        }
        if (g == 3) {
            wr(c, ea(c, i), c->mxcsr, 4);
            return;
        }
        if (g == 7)
            return; // clflush
        if (g >= 4) {
            xstate(c, i, g);
            return;
        }
        if (g < 2) { // fxsave, fxrstor
            if (c->cr0 & 12)
                trap(c, V_NM, -1);
            u64 va = ea(c, i);
            if (va & 15)
                GP0;
            int n = c->mode == 8 ? 256 : 128;
            u8 a[416];
            if (!g) {
                u32 m = 0xffff;
                f_fxsave(c, a, fx_ptrmask(c, i));
                memcpy(a + 24, &c->mxcsr, 4);
                memcpy(a + 28, &m, 4);
                memcpy(a + 160, c->x, n);
                mem(c, va, a, 160 + n, 1, USER); // the rest stays as it was (see vm_fx)
            } else {
                u32 mx;
                mem(c, va, a, 160 + n, 0, USER);
                memcpy(&mx, a + 24, 4);
                if (mx >> 16)
                    GP0;
                f_fxrstor(c, a, fx_ptrmask(c, i));
                c->mxcsr = mx;
                memcpy(c->x, a + 160, n);
            }
            return;
        }
        UD;
    }
    UD;
}

/* ---- SSE and SSE2 ---- */
/* Without FEAT_AFP the host cannot flush operands and results apart, so it flushes neither and these do: 1 DAZ, 2 FTZ. */
static _Thread_local int soft_fz;
static float szf(float f) {
    u32 v;
    memcpy(&v, &f, 4);
    if (!(v & 0x7f800000)) v &= 0x80000000, memcpy(&f, &v, 4);
    return f;
}
static double szd(double f) {
    u64 v;
    memcpy(&v, &f, 8);
    if (!(v & 0x7ff0000000000000ull)) v &= 1ull << 63, memcpy(&f, &v, 8);
    return f;
}
static float inf_(float f) { return soft_fz & 1 ? szf(f) : f; }
static double ind_(double f) { return soft_fz & 1 ? szd(f) : f; }
/* FTZ. big is the same result times 2^64: x86 also flushes one that is the smallest normal number only because denormals have fewer
 * bits, so that it is less when rounded with all of them. */
static float outf(float f, float big) {
    if (!(soft_fz & 2))
        return f;
    return fabsf(f) == 0x1p-126f && fabsf(big) < 0x1p-62f ? copysignf(0, f) : szf(f);
}
static double outd(double f, double big) {
    if (!(soft_fz & 2))
        return f;
    return fabs(f) == 0x1p-1022 && fabs(big) < 0x1p-958 ? copysign(0, f) : szd(f);
}
static double nan2d(u64 a, u64 b, double r) { // x86: the first operand's NaN wins, quieted; a new one is negative
    double d;
    u64 v = (a << 1) > 0xffe0000000000000 ? a | 1ull << 51 : (b << 1) > 0xffe0000000000000 ? b | 1ull << 51 : 0xfff8000000000000;
    if (r == r)
        return r;
    memcpy(&d, &v, 8);
    return d;
}
static float nan2f(u32 a, u32 b, float r) {
    float d;
    u32 v = (a << 1) > 0xff000000 ? a | 1 << 22 : (b << 1) > 0xff000000 ? b | 1 << 22 : 0xffc00000;
    if (r == r)
        return r;
    memcpy(&d, &v, 4);
    return d;
}
static double fopd(int o, double a, double b) {
    a = ind_(a), b = ind_(b);
    volatile double x = a, y = b, r = 0;
    u64 ia, ib;
    memcpy(&ia, &a, 8);
    memcpy(&ib, &b, 8);
    switch (o) {
    case 0x51: r = sqrt(y); ia = 0; break;
    case 0x58: r = x + y; break;
    case 0x59: r = x * y; break;
    case 0x5c: r = x - y; break;
    case 0x5d: case 0x5f: {
        u64 fp;
        __asm__ volatile("mrs %0, fpcr" : "=r"(fp));
        if (fp & 1 && !no_afp) { // DAZ: a denormal operand reads as zero, and that zero is the result
            if (!(ia & 0x7ff0000000000000ull) && (ia & 0xfffffffffffffull))
                ia &= 1ull << 63, memcpy(&a, &ia, 8);
            if (!(ib & 0x7ff0000000000000ull) && (ib & 0xfffffffffffffull))
                ib &= 1ull << 63, memcpy(&b, &ib, 8);
        }
        double s = o == 0x5d ? (a < b ? a : b) : (a > b ? a : b);
        return s; // FMIN/FMAX return the operand itself: FTZ does not flush it (as in the JIT)
    }
    case 0x5e: r = x / y; break;
    }
    volatile double g = x * 0x1p64, big = o == 0x59 ? g * y : o == 0x5e ? g / y : 1; // the others are exact there
    return outd(nan2d(ia, ib, r), big);
}
static float fopf(int o, float a, float b) {
    a = inf_(a), b = inf_(b);
    volatile float x = a, y = b, r = 0;
    u32 ia, ib;
    memcpy(&ia, &a, 4);
    memcpy(&ib, &b, 4);
    switch (o) {
    case 0x51: r = sqrtf(y); ia = 0; break;
    case 0x52: r = 1 / sqrtf(y); ia = 0; break; // more exact than the hardware's 12 bits
    case 0x53: r = 1 / y; ia = 0; break;
    case 0x58: r = x + y; break;
    case 0x59: r = x * y; break;
    case 0x5c: r = x - y; break;
    case 0x5d: case 0x5f: {
        u64 fp;
        __asm__ volatile("mrs %0, fpcr" : "=r"(fp));
        if (fp & 1 && !no_afp) { // DAZ: a denormal operand reads as zero, and that zero is the result
            if (!(ia & 0x7f800000) && (ia & 0x7fffff))
                ia &= 0x80000000, memcpy(&a, &ia, 4);
            if (!(ib & 0x7f800000) && (ib & 0x7fffff))
                ib &= 0x80000000, memcpy(&b, &ib, 4);
        }
        float s = o == 0x5d ? (a < b ? a : b) : (a > b ? a : b);
        return s; // FMIN/FMAX return the operand itself: FTZ does not flush it (as in the JIT)
    }
    case 0x5e: r = x / y; break;
    }
    volatile float g = (o == 0x53 ? 1 : x) * 0x1p64f, big = o == 0x59 ? g * y : o == 0x5e || o == 0x53 ? g / y : 1; // the others are exact there
    return outf(nan2f(ia, ib, r), big);
}
static int fcmpop(int p, double a, double b) {
    int un = a != a || b != b, r = 0;
    switch (p & 3) {
    case 0: r = a == b; break;
    case 1: r = a < b; break;
    case 2: r = a <= b; break;
    case 3: r = un; break;
    }
    return r ^ (p >> 2 & 1);
}
static s32 cvt32(double d, int trunc) {
    if (!trunc)
        d = rint(d);
    return d > -2147483649.0 && d < 2147483648.0 ? (s32)d : INT32_MIN;
}
static s64 cvt64(double d, int trunc) {
    if (!trunc)
        d = rint(d);
    return d >= -9223372036854775808.0 && d < 9223372036854775808.0 ? (s64)d : INT64_MIN;
}
static double f2d(float f) {
    u32 v;
    memcpy(&v, &f, 4);
    if (f == f)
        return f;
    u64 r = (u64)(v >> 31) << 63 | 0x7ff8000000000000 | (u64)(v & 0x3fffff) << 29;
    double d;
    memcpy(&d, &r, 8);
    return d;
}
static float d2f(double d) {
    u64 v;
    memcpy(&v, &d, 8);
    if (d == d)
        return d;
    u32 r = (u32)(v >> 63) << 31 | 0x7fc00000 | (v >> 29 & 0x3fffff);
    float f;
    memcpy(&f, &r, 4);
    return f;
}
static float d2f_ftz(double d) {
    d = ind_(d);
    volatile float big = d * 0x1p64;
    return outf(d2f(d), big);
}
static int sat(int v, int lo, int hi) {
    return v < lo ? lo : v > hi ? hi : v;
}
static void srcx(CPU *c, const Insn *i, Xmm *s, int n, int align) {
    if (!i->mem) {
        Xmm t = c->x[i->rm]; // s may be the destination, and the same register
        *s = t;
        return;
    }
    u64 a = ea(c, i);
    if (align && a & 15 && i->op != O_AVX) // AVX: only the aligned moves check
        GP0;
    Xmm t = {0};
    mem(c, a, &t, n, 0, USER);
    *s = t;
}
static void stx(CPU *c, const Insn *i, const void *s, int n, int align) {
    u64 a = ea(c, i);
    if (align && a & 15 && i->op != O_AVX) // AVX: only the aligned moves check
        GP0;
    mem(c, a, (void *)s, n, 1, USER);
}
static void scalar_ext(CPU *c, const Insn *i) {
    int n = i->osz, bits = n * 8, d = i->reg, v = i->sub, op = i->opc;
    u64 a = i->mem ? ea(c, i) : 0, m = msk(n), y = c->r[v] & m, r = 0;
    u64 x = op == 0xcf1 ? c->r[d] : get(c, i, K_RM, op == 0xdf0 ? 1 : n, a);
    int k = y & (bits - 1), cf = 0;
    switch (op) {
    case 0xcf0: case 0xcf1:
        r = n == 8 ? __builtin_bswap64(x) : n == 4 ? __builtin_bswap32(x) : __builtin_bswap16(x);
        if (op == 0xcf1) return wr(c, a, r, n);
        break;
    case 0xdf0: case 0xdf1:
        r = (u32)c->r[d];
        for (int j = 0; j < (op == 0xdf0 ? 8 : bits); j++, x >>= 1)
            r = (r >> 1) ^ (((r ^ x) & 1) ? 0x82f63b78 : 0);
        n = 4;
        break;
    case 0xcb8: r = __builtin_popcountll(x); c->fl = x ? 0 : ZF; break;
    case 0xcbc: case 0xcbd:
        r = !x ? bits : op == 0xcbc ? __builtin_ctzll(x) : __builtin_clzll(x) + bits - 64;
        c->fl = !x ? CF : !r ? ZF : 0;
        break;
    case 0x13f0:
        k = i->imm & (bits - 1);
        r = k ? x >> k | x << (bits - k) : x;
        break;
    case 0x11f7: r = x << k; break;
    case 0x12f7: r = (s64)sx(x, n) >> k; break;
    case 0x13f7: r = x >> k; break;
    case 0x13f6: {
        unsigned __int128 z = (unsigned __int128)x * (c->r[RDX] & m);
        wreg(c, i, v, n, z);
        r = z >> bits;
        break;
    }
    case 0x12f5: case 0x13f5:
        for (u64 b = 1; x; x &= x - 1, b <<= 1) {
            u64 l = x & -x;
            if (op == 0x12f5 ? y & l : y & b)
                r |= op == 0x12f5 ? b : l;
        }
        break;
    default:
        switch (op) {
        case 0x10f2: r = ~y & x; break;
        case 0x10f3:
            cf = (d & 7) == 3 ? !!x : !x;
            r = (d & 7) == 1 ? x & (x - 1) : (d & 7) == 2 ? x ^ (x - 1) : x & -x;
            d = v;
            break;
        case 0x10f5: cf = (u8)y >= bits; r = cf ? x : x & ((1ull << k) - 1); break;
        case 0x10f7:
            k = (u8)y;
            if (k < bits) {
                int len = (u8)(y >> 8);
                r = (x >> k) & (len >= 64 ? ~0ull : (1ull << len) - 1);
            }
            break;
        }
        c->fl = (szp(r, n) & (SF | ZF)) | cf;
    }
    wreg(c, i, d, n, r);
}

#include "pcmpstr.h"

static void pcmpstr(CPU *c, const Insn *i, Xmm a, Xmm b) {
    int u = i->imm, w = u & 1, n = 16 >> w, op = i->opc;
    int l = strlenx(a, w, op & 2, c->r[RAX], i->rex & 8);
    int h = strlenx(b, w, op & 2, c->r[RDX], i->rex & 8);
    int mask = pcmp_mask(a, b, u, l, h);
    c->fl = (mask ? CF : 0) | (h < n ? ZF : 0) | (l < n ? SF : 0) | (mask & 1 ? OF : 0);
    if (op & 1)
        c->r[RCX] = pcmp_index(mask, u, n);
    else {
        Xmm r = {0};
        if (u & 64)
            for (int j = 0; j < 16; j++) r.b[j] = -(mask >> (j >> w) & 1);
        else r.w[0] = mask;
        c->x[0] = r;
    }
}

// AES-NI in plain C: the reference that the tests hold the JIT's ARM instructions against
static u8 aes_sbox[256], aes_inv[256];
__attribute__((constructor)) static void aes_tables(void) {
    u8 p = 1, q = 1; // q is always 1/p in GF(2^8)
    do {
        p ^= p << 1 ^ (p & 0x80 ? 0x1b : 0);
        q ^= q << 1, q ^= q << 2, q ^= q << 4;
        if (q & 0x80) q ^= 0x09;
        u8 s = q ^ (u8)(q << 1 | q >> 7) ^ (u8)(q << 2 | q >> 6) ^ (u8)(q << 3 | q >> 5) ^ (u8)(q << 4 | q >> 4) ^ 0x63;
        aes_sbox[p] = s, aes_inv[s] = p;
    } while (p != 1);
    aes_sbox[0] = 0x63, aes_inv[0x63] = 0;
}
static u8 gf_mul(u8 a, u8 b) {
    u8 r = 0;
    for (; b; b >>= 1, a = a << 1 ^ (a & 0x80 ? 0x1b : 0)) if (b & 1) r ^= a;
    return r;
}
static Xmm aes_mix(Xmm a, int dec) {
    static const u8 k[2][4] = {{2, 3, 1, 1}, {14, 11, 13, 9}};
    Xmm r = {0};
    for (int j = 0; j < 16; j++)
        for (int n = 0; n < 4; n++) r.b[j] ^= gf_mul(a.b[(j & ~3) | ((j + n) & 3)], k[dec][n]);
    return r;
}
static Xmm aes_round(Xmm a, Xmm key, int dec, int last) { // the byte in row j & 3 comes from as many columns further on (dec: back)
    Xmm r;
    for (int j = 0; j < 16; j++) r.b[j] = (dec ? aes_inv : aes_sbox)[a.b[(j + (dec ? -4 : 4) * (j & 3)) & 15]];
    if (!last) r = aes_mix(r, dec);
    r.q[0] ^= key.q[0], r.q[1] ^= key.q[1];
    return r;
}

// SHA-NI in plain C: exact Intel SDM definitions, reference for the JIT's ARM crypto instructions
static inline u32 rol32(u32 x, int n) { return x << n | x >> (32 - n); }
static inline u32 ror32(u32 x, int n) { return x >> n | x << (32 - n); }
static inline u32 sha256_s0(u32 x) { return ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3); }
static inline u32 sha256_s1(u32 x) { return ror32(x, 17) ^ ror32(x, 19) ^ (x >> 10); }
static inline u32 sha256_S0(u32 x) { return ror32(x, 2) ^ ror32(x, 13) ^ ror32(x, 22); }
static inline u32 sha256_S1(u32 x) { return ror32(x, 6) ^ ror32(x, 11) ^ ror32(x, 25); }

static void packed_ext(CPU *c, const Insn *i) {
    int op = i->opc, o = (u8)op, u = i->imm, wide = i->rex & 8;
    int mm = op >= 0x400 && !(op & 0x100) && !is_sha_opc(op), n = mm ? 8 : 16, len = n;
    Xmm a = c->x[i->reg], b = {0}, r = {0};
    if (mm) a = (Xmm){.q = {c->st[i->reg & 7].m}};
    if (op >= 0x914 && op <= 0x917) {
        len = o == 20 ? 1 : o == 21 ? 2 : o == 22 && wide ? 8 : 4;
        u64 v = 0;
        memcpy(&v, a.b + (u * len & 15), len);
        put(c, i, K_RM, i->mem ? len : len == 8 ? 8 : 4, i->mem ? ea(c, i) : 0, v);
        return;
    }
    if (op == 0x920 || op == 0x922) {
        len = o == 32 ? 1 : wide ? 8 : 4;
        u64 v = get(c, i, K_RM, len == 1 && !i->mem ? 4 : len, i->mem ? ea(c, i) : 0);
        memcpy(a.b + (u * len & 15), &v, len);
        c->x[i->reg] = a;
        return;
    }
    if (op == 0x312 || op == 0x90b) len = 8;
    if (op == 0x90a || op == 0x921) len = 4;
    if ((op & 0xfef) >= 0x520 && (op & 0xfef) <= 0x525)
        len = (int[]){8,4,2,8,4,8}[o & 7];
    if (mm && !i->mem) b.q[0] = c->st[i->rm & 7].m;
    else srcx(c, i, &b, len, len == 16 && op != 0x3f0 && (op < 0x960 || op > 0x963));
#define LANES(t, e) for (int j = 0; j < n / (int)sizeof(a.t[0]); j++) r.t[j] = (e)
    switch (op) {
    case 0x212: case 0x216: LANES(d, b.d[(j & ~1) + (o == 0x16)]); break;
    case 0x312: LANES(q, b.q[0]); break;
    case 0x3f0: case 0x52a: r = b; break;
    case 0x1d0: LANES(lf, fopd(j ? 0x58 : 0x5c, a.lf[j], b.lf[j])); break;
    case 0x3d0: LANES(f, fopf(j & 1 ? 0x58 : 0x5c, a.f[j], b.f[j])); break;
    case 0x17c: case 0x17d:
        r.lf[0] = fopd(o == 0x7c ? 0x58 : 0x5c, a.lf[0], a.lf[1]);
        r.lf[1] = fopd(o == 0x7c ? 0x58 : 0x5c, b.lf[0], b.lf[1]);
        break;
    case 0x37c: case 0x37d:
        for (int j = 0; j < 4; j++) {
            Xmm t = j < 2 ? a : b;
            r.f[j] = fopf(o == 0x7c ? 0x58 : 0x5c, t.f[j*2 & 3], t.f[(j*2 & 3) + 1]);
        }
        break;
    case 0x400: case 0x500: LANES(b, b.b[j] & 128 ? 0 : a.b[b.b[j] & (n-1)]); break;
    case 0x401 ... 0x403: case 0x405 ... 0x407: case 0x501 ... 0x503: case 0x505 ... 0x507:
        for (int j = 0; j < n/2; j++) {
            Xmm t = j < n/4 ? a : b;
            int k = j*2 % (n/2);
            if ((o & 3) == 2) {
                if (j & 1) continue;
                r.d[j/2] = t.d[k/2] + (o & 4 ? -t.d[k/2+1] : t.d[k/2+1]);
            } else {
                int z = (s16)t.w[k] + (o & 4 ? -(s16)t.w[k+1] : (s16)t.w[k+1]);
                r.w[j] = (o & 3) == 3 ? sat(z, -32768, 32767) : z;
            }
        }
        break;
    case 0x404: case 0x504: LANES(w, sat(a.b[2*j]*(s8)b.b[2*j] + a.b[2*j+1]*(s8)b.b[2*j+1], -32768, 32767)); break;
    case 0x408: case 0x508: LANES(b, (s8)b.b[j] < 0 ? -a.b[j] : b.b[j] ? a.b[j] : 0); break;
    case 0x409: case 0x509: LANES(w, (s16)b.w[j] < 0 ? -a.w[j] : b.w[j] ? a.w[j] : 0); break;
    case 0x40a: case 0x50a: LANES(d, (s32)b.d[j] < 0 ? -a.d[j] : b.d[j] ? a.d[j] : 0); break;
    case 0x40b: case 0x50b: LANES(w, ((s16)a.w[j]*(s16)b.w[j]+16384) >> 15); break; // 32768 wraps to -32768, as on hardware
    case 0x41c: case 0x51c: LANES(b, abs((s8)b.b[j])); break;
    case 0x41d: case 0x51d: LANES(w, abs((s16)b.w[j])); break;
    case 0x41e: case 0x51e: LANES(d, (s32)b.d[j] < 0 ? -b.d[j] : b.d[j]); break;
    case 0x80f: case 0x90f: LANES(b, j+u < n ? b.b[j+u] : j+u < 2*n ? a.b[j+u-n] : 0); break;
    case 0x510: LANES(b, c->x[0].b[j] >> 7 ? b.b[j] : a.b[j]); break;
    case 0x514: LANES(d, c->x[0].d[j] >> 31 ? b.d[j] : a.d[j]); break;
    case 0x515: LANES(q, c->x[0].q[j] >> 63 ? b.q[j] : a.q[j]); break;
    case 0x517:
        c->fl = ((a.q[0]&b.q[0]) | (a.q[1]&b.q[1]) ? 0 : ZF) | ((~a.q[0]&b.q[0]) | (~a.q[1]&b.q[1]) ? 0 : CF);
        return;
    case 0x520 ... 0x525: case 0x530 ... 0x535: {
        int dst = (int[]){2,4,8,4,8,8}[o & 7], src = dst * len / 16;
        for (int j = 0; j < 16/dst; j++) {
            u64 z = 0;
            memcpy(&z, b.b + j*src, src);
            if (o < 48) z = sx(z, src);
            memcpy(r.b + j*dst, &z, dst);
        }
        break;
    }
    case 0x528: LANES(q, (s64)(s32)a.d[2*j]*(s32)b.d[2*j]); break;
    case 0x529: LANES(q, -(u64)(a.q[j] == b.q[j])); break;
    case 0x52b: LANES(w, sat((s32)(j < 4 ? a.d[j] : b.d[j-4]), 0, 65535)); break;
    case 0x537: LANES(q, -(u64)((s64)a.q[j] > (s64)b.q[j])); break;
#define MINMAX(t,T) LANES(t, ((T)a.t[j] < (T)b.t[j]) ^ !!(o & 4) ? a.t[j] : b.t[j])
    case 0x538: case 0x53c: MINMAX(b,s8); break;
    case 0x539: case 0x53d: MINMAX(d,s32); break;
    case 0x53a: case 0x53e: MINMAX(w,u16); break;
    case 0x53b: case 0x53f: MINMAX(d,u32); break;
#undef MINMAX
    case 0x540: LANES(d, a.d[j]*b.d[j]); break;
    case 0x541:
        r.w[0] = b.w[0];
        for (int j = 1; j < 8; j++) if (b.w[j] < r.w[0]) r.w[0] = b.w[j], r.w[1] = j;
        break;
    case 0x908 ... 0x90b: {
        int old = fegetround();
        if (!(u & 4)) fesetround((int[]){FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}[u & 3]);
        r = a;
        if (o & 1) {
            for (int j = 0; j < len/8; j++) r.lf[j] = nan2d(b.q[j], 0, rint(ind_(b.lf[j])));
        } else {
            for (int j = 0; j < len/4; j++) r.f[j] = nan2f(b.d[j], 0, rintf(inf_(b.f[j])));
        }
        fesetround(old);
        break;
    }
    case 0x90c: LANES(d, u >> j & 1 ? b.d[j] : a.d[j]); break;
    case 0x90d: LANES(q, u >> j & 1 ? b.q[j] : a.q[j]); break;
    case 0x90e: LANES(w, u >> j & 1 ? b.w[j] : a.w[j]); break;
    case 0x921:
        a.d[u >> 4 & 3] = b.d[i->mem ? 0 : u >> 6];
        LANES(d, u >> j & 1 ? 0 : a.d[j]);
        break;
    case 0x940:
        for (int j = 0; j < 4; j++) if (u & (16 << j)) r.f[j] = fopf(0x59, a.f[j], b.f[j]);
        a.f[0] = fopf(0x58, fopf(0x58, r.f[0], r.f[1]), fopf(0x58, r.f[2], r.f[3]));
        LANES(f, u >> j & 1 ? a.f[0] : 0);
        break;
    case 0x941:
        for (int j = 0; j < 2; j++) if (u & (16 << j)) r.lf[j] = fopd(0x59, a.lf[j], b.lf[j]);
        a.lf[0] = fopd(0x58, r.lf[0], r.lf[1]);
        LANES(lf, u >> j & 1 ? a.lf[0] : 0);
        break;
    case 0x942:
        for (int j = 0; j < 8; j++)
            for (int k = 0; k < 4; k++) r.w[j] += abs(a.b[(u&4)+j+k] - b.b[(u&3)*4+k]);
        break;
    case 0x5db: r = aes_mix(b, 1); break;
    case 0x5dc ... 0x5df: r = aes_round(a, b, o >> 1 & 1, o & 1); break; // AESENC, AESENCLAST, AESDEC, AESDECLAST
    case 0x944: // PCLMULQDQ
        for (int j = 0; j < 64; j++)
            if (b.q[u >> 4 & 1] >> j & 1) r.q[0] ^= a.q[u & 1] << j, r.q[1] ^= j ? a.q[u & 1] >> (64 - j) : 0;
        break;
    case 0x9df: // AESKEYGENASSIST
        for (int j = 0; j < 4; j++) {
            u32 w = 0;
            for (int n = 0; n < 4; n++) w |= (u32)aes_sbox[b.b[(j | 1) * 4 + n]] << n * 8;
            r.d[j] = j & 1 ? (w >> 8 | w << 24) ^ (u32)(u8)u : w;
        }
        break;
    case 0x4c8: // SHA1NEXTE
        r = b;
        r.d[3] = b.d[3] + rol32(a.d[3], 30);
        break;
    case 0x4c9: // SHA1MSG1
        r.d[3] = a.d[1] ^ a.d[3];
        r.d[2] = a.d[0] ^ a.d[2];
        r.d[1] = b.d[3] ^ a.d[1];
        r.d[0] = b.d[2] ^ a.d[0];
        break;
    case 0x4ca: { // SHA1MSG2
        u32 w16 = rol32(a.d[3] ^ b.d[2], 1);
        u32 w17 = rol32(a.d[2] ^ b.d[1], 1);
        u32 w18 = rol32(a.d[1] ^ b.d[0], 1);
        u32 w19 = rol32(a.d[0] ^ w16, 1);
        r.d[3] = w16, r.d[2] = w17, r.d[1] = w18, r.d[0] = w19;
        break;
    }
    case 0x4cb: { // SHA256RNDS2
        u32 A = b.d[3], B = b.d[2], C = a.d[3], D = a.d[2];
        u32 E = b.d[1], F = b.d[0], G = a.d[1], H = a.d[0];
        for (int j = 0; j < 2; j++) {
            u32 ch = (E & F) ^ (~E & G);
            u32 maj = (A & B) ^ (A & C) ^ (B & C);
            u32 t1 = H + sha256_S1(E) + ch + c->x[0].d[j];
            u32 A1 = t1 + sha256_S0(A) + maj;
            u32 E1 = t1 + D;
            H = G, G = F, F = E, E = E1, D = C, C = B, B = A, A = A1;
        }
        r.d[3] = A, r.d[2] = B, r.d[1] = E, r.d[0] = F;
        break;
    }
    case 0x4cc: // SHA256MSG1
        r.d[0] = a.d[0] + sha256_s0(a.d[1]);
        r.d[1] = a.d[1] + sha256_s0(a.d[2]);
        r.d[2] = a.d[2] + sha256_s0(a.d[3]);
        r.d[3] = a.d[3] + sha256_s0(b.d[0]);
        break;
    case 0x4cd: { // SHA256MSG2
        u32 w16 = a.d[0] + sha256_s1(b.d[2]);
        u32 w17 = a.d[1] + sha256_s1(b.d[3]);
        u32 w18 = a.d[2] + sha256_s1(w16);
        u32 w19 = a.d[3] + sha256_s1(w17);
        r.d[0] = w16, r.d[1] = w17, r.d[2] = w18, r.d[3] = w19;
        break;
    }
    case 0x8cc: { // SHA1RNDS4
        static const u32 k1[4] = {0x5a827999u, 0x6ed9eba1u, 0x8f1bbcdcu, 0xca62c1d6u};
        int f = u & 3;
        u32 A = a.d[3], B = a.d[2], C = a.d[1], D = a.d[0], E = 0;
        for (int j = 0; j < 4; j++) {
            u32 fn = f == 0 ? ((B & C) | (~B & D)) : f == 2 ? ((B & C) | (B & D) | (C & D)) : (B ^ C ^ D);
            u32 A1 = fn + rol32(A, 5) + b.d[3 - j] + k1[f] + E;
            E = D, D = C, C = rol32(B, 30), B = A, A = A1;
        }
        r.d[3] = A, r.d[2] = B, r.d[1] = C, r.d[0] = D;
        break;
    }
    case 0x960 ... 0x963: return pcmpstr(c, i, a, b);
    default: UD;
    }
#undef LANES
    if (mm) {
        c->st[i->reg & 7] = (F80){.m = r.q[0], .se = 0xffff};
        c->fsw &= ~0x3800;
        c->ftw = 0xff;
    } else c->x[i->reg] = r;
}
static void sse(CPU *c, const Insn *i) {
    Xmm *d = &c->x[i->reg], *m = &c->x[i->rm], s, r = *d;
    int o = i->opc & 0xff, p = i->opc >> 8, W = i->rex & 8;
    if (p >= 4 || i->opc == 0x212 || i->opc == 0x216 || i->opc == 0x312 ||
        ((p == 1 || p == 3) && (o == 0x7c || o == 0x7d || o == 0xd0)) || (i->opc == 0x3f0 && i->mem))
        return packed_ext(c, i);
#define ALL(T, N, E)                                                                                                   \
    {                                                                                                                  \
        srcx(c, i, &s, 16, 1);                                                                                         \
        for (int k = 0; k < N; k++)                                                                                    \
            r.T[k] = E;                                                                                                \
        *d = r;                                                                                                        \
        return;                                                                                                        \
    }
#define A(T) d->T[k]
#define B(T) s.T[k]
    switch (i->opc) {
    case 0x010: case 0x110: case 0x26f: srcx(c, i, d, 16, 0); return;
    case 0x028: case 0x128: case 0x16f: srcx(c, i, d, 16, 1); return;
    case 0x011: case 0x111: case 0x27f:
        if (i->mem) stx(c, i, d, 16, 0); else *m = *d;
        return;
    case 0x029: case 0x129: case 0x17f:
        if (i->mem) stx(c, i, d, 16, 1); else *m = *d;
        return;
    case 0x02b: case 0x12b: case 0x1e7:
        if (!i->mem) UD;
        stx(c, i, d, 16, 1);
        return;
    case 0x210: srcx(c, i, &s, 4, 0); if (i->mem) *d = s; else d->d[0] = s.d[0]; return;
    case 0x310: srcx(c, i, &s, 8, 0); if (i->mem) *d = s; else d->q[0] = s.q[0]; return;
    case 0x211: if (i->mem) stx(c, i, d, 4, 0); else m->d[0] = d->d[0]; return;
    case 0x311: if (i->mem) stx(c, i, d, 8, 0); else m->q[0] = d->q[0]; return;
    case 0x012: case 0x112:
        if (!i->mem) { if (p) UD; d->q[0] = m->q[1]; return; }
        srcx(c, i, &s, 8, 0); d->q[0] = s.q[0]; return;
    case 0x016: case 0x116:
        if (!i->mem) { if (p) UD; d->q[1] = m->q[0]; return; }
        srcx(c, i, &s, 8, 0); d->q[1] = s.q[0]; return;
    case 0x013: case 0x113: if (!i->mem) UD; stx(c, i, &d->q[0], 8, 0); return;
    case 0x017: case 0x117: if (!i->mem) UD; stx(c, i, &d->q[1], 8, 0); return;
    case 0x014: case 0x162: srcx(c, i, &s, 16, 1); r.d[1] = s.d[0]; r.d[2] = d->d[1]; r.d[3] = s.d[1]; *d = r; return;
    case 0x015: case 0x16a:
        srcx(c, i, &s, 16, 1); r.d[0] = d->d[2]; r.d[1] = s.d[2]; r.d[2] = d->d[3]; r.d[3] = s.d[3]; *d = r; return;
    case 0x114: case 0x16c: srcx(c, i, &s, 16, 1); d->q[1] = s.q[0]; return;
    case 0x115: case 0x16d: srcx(c, i, &s, 16, 1); d->q[0] = d->q[1]; d->q[1] = s.q[1]; return;
    case 0x22a: case 0x32a: {
        u64 v = get(c, i, K_RM, W ? 8 : 4, i->mem ? ea(c, i) : 0);
        s64 t = W ? (s64)v : (s32)v;
        volatile double dd; volatile float ff;
        if (p == 3) dd = t, d->lf[0] = dd; else ff = t, d->f[0] = ff;
        return;
    }
    case 0x22c: case 0x22d: case 0x32c: case 0x32d: {
        srcx(c, i, &s, p == 3 ? 8 : 4, 0);
        double v = p == 3 ? ind_(s.lf[0]) : inf_(s.f[0]);
        c->r[i->reg] = W ? (u64)cvt64(v, !(o & 1)) : (u32)cvt32(v, !(o & 1));
        return;
    }
    case 0x02e: case 0x02f: case 0x12e: case 0x12f: {
        srcx(c, i, &s, p ? 8 : 4, 0);
        double a = p ? ind_(d->lf[0]) : inf_(d->f[0]), b = p ? ind_(s.lf[0]) : inf_(s.f[0]);
        setf(c, STATUS, a != a || b != b ? ZF | PF | CF : a == b ? ZF : a < b ? CF : 0);
        return;
    }
    case 0x050: if (i->mem) UD; c->r[i->reg] = m->d[0] >> 31 | m->d[1] >> 31 << 1 | m->d[2] >> 31 << 2 | m->d[3] >> 31 << 3; return;
    case 0x150: if (i->mem) UD; c->r[i->reg] = m->q[0] >> 63 | m->q[1] >> 63 << 1; return;
    case 0x1f7: { // MASKMOVDQU: the bytes of reg whose byte in rm has its top bit set go to [DS:rDI]
        if (i->mem) UD;
        u64 at = (c->r[RDI] & amask(i->asz)) + (c->mode == 8 ? lin(c, i->seg) : segbase(c, i->sg));
        for (int k = 0; k < 16; k++)
            if (m->b[k] >> 7)
                wr(c, at + k, d->b[k], 1);
        return;
    }
    case 0x1d7: {
        u32 v = 0;
        if (i->mem) UD;
        for (int k = 0; k < 16; k++) v |= (u32)(m->b[k] >> 7) << k;
        c->r[i->reg] = v;
        return;
    }
    case 0x052: case 0x053: case 0x051: case 0x058: case 0x059: case 0x05c: case 0x05d: case 0x05e: case 0x05f:
        ALL(f, 4, fopf(o, A(f), B(f)))
    case 0x151: case 0x158: case 0x159: case 0x15c: case 0x15d: case 0x15e: case 0x15f: ALL(lf, 2, fopd(o, A(lf), B(lf)))
    case 0x251: case 0x252: case 0x253: case 0x258: case 0x259: case 0x25c: case 0x25d: case 0x25e: case 0x25f:
        srcx(c, i, &s, 4, 0); d->f[0] = fopf(o, d->f[0], s.f[0]); return;
    case 0x351: case 0x358: case 0x359: case 0x35c: case 0x35d: case 0x35e: case 0x35f:
        srcx(c, i, &s, 8, 0); d->lf[0] = fopd(o, d->lf[0], s.lf[0]); return;
    case 0x054: case 0x154: case 0x1db: ALL(q, 2, A(q) & B(q))
    case 0x055: case 0x155: case 0x1df: ALL(q, 2, ~A(q) & B(q))
    case 0x056: case 0x156: case 0x1eb: ALL(q, 2, A(q) | B(q))
    case 0x057: case 0x157: case 0x1ef: ALL(q, 2, A(q) ^ B(q))
    case 0x05a: srcx(c, i, &s, 8, 0); d->lf[0] = f2d(inf_(s.f[0])); d->lf[1] = f2d(inf_(s.f[1])); return;
    case 0x15a: srcx(c, i, &s, 16, 1); r.f[0] = d2f_ftz(s.lf[0]); r.f[1] = d2f_ftz(s.lf[1]); r.q[1] = 0; *d = r; return;
    case 0x25a: srcx(c, i, &s, 4, 0); d->lf[0] = f2d(inf_(s.f[0])); return;
    case 0x35a: srcx(c, i, &s, 8, 0); d->f[0] = d2f_ftz(s.lf[0]); return;
    case 0x05b: { srcx(c, i, &s, 16, 1); for (int k = 0; k < 4; k++) { volatile float f = (s32)s.d[k]; d->f[k] = f; } return; }
    case 0x15b: case 0x25b: ALL(d, 4, (u32)cvt32(inf_(B(f)), p == 2))
    case 0x2e6: srcx(c, i, &s, 8, 0); d->lf[0] = (s32)s.d[0]; d->lf[1] = (s32)s.d[1]; return;
    case 0x1e6: case 0x3e6:
        srcx(c, i, &s, 16, 1); r.d[0] = cvt32(ind_(s.lf[0]), p == 1); r.d[1] = cvt32(ind_(s.lf[1]), p == 1); r.q[1] = 0; *d = r; return;
    case 0x0c2: ALL(d, 4, fcmpop(i->imm, inf_(A(f)), inf_(B(f))) ? ~0u : 0)
    case 0x1c2: ALL(q, 2, fcmpop(i->imm, ind_(A(lf)), ind_(B(lf))) ? ~0ull : 0)
    case 0x2c2: srcx(c, i, &s, 4, 0); d->d[0] = fcmpop(i->imm, inf_(d->f[0]), inf_(s.f[0])) ? ~0u : 0; return;
    case 0x3c2: srcx(c, i, &s, 8, 0); d->q[0] = fcmpop(i->imm, ind_(d->lf[0]), ind_(s.lf[0])) ? ~0ull : 0; return;
    case 0x0c6: srcx(c, i, &s, 16, 1);
        r.d[0] = d->d[i->imm & 3]; r.d[1] = d->d[i->imm >> 2 & 3]; r.d[2] = s.d[i->imm >> 4 & 3]; r.d[3] = s.d[i->imm >> 6 & 3];
        *d = r; return;
    case 0x1c6: srcx(c, i, &s, 16, 1); r.q[0] = d->q[i->imm & 1]; r.q[1] = s.q[i->imm >> 1 & 1]; *d = r; return;
    case 0x16e: { u64 v = get(c, i, K_RM, W ? 8 : 4, i->mem ? ea(c, i) : 0); d->q[0] = v; d->q[1] = 0; return; }
    case 0x17e:
        if (i->mem) stx(c, i, d, W ? 8 : 4, 0); else c->r[i->rm] = W ? d->q[0] : d->d[0];
        return;
    case 0x27e: srcx(c, i, &s, 8, 0); d->q[0] = s.q[0]; d->q[1] = 0; return;
    case 0x1d6: if (i->mem) stx(c, i, d, 8, 0); else { u64 v = d->q[0]; m->q[0] = v; m->q[1] = 0; } return;
    case 0x170: ALL(d, 4, s.d[i->imm >> k * 2 & 3])
    case 0x270: srcx(c, i, &s, 16, 1); r = s; for (int k = 0; k < 4; k++) r.w[4 + k] = s.w[4 + (i->imm >> k * 2 & 3)]; *d = r; return;
    case 0x370: srcx(c, i, &s, 16, 1); r = s; for (int k = 0; k < 4; k++) r.w[k] = s.w[i->imm >> k * 2 & 3]; *d = r; return;
    case 0x171: case 0x172: case 0x173: {
        int g = i->reg & 7, n = i->imm;
        if (i->mem) UD;
        r = *m;
        if (o == 0x71)
            for (int k = 0; k < 8; k++)
                r.w[k] = g == 2 ? n > 15 ? 0 : m->w[k] >> n : g == 4 ? (s16)m->w[k] >> (n > 15 ? 15 : n) : g == 6 ? n > 15 ? 0 : m->w[k] << n : m->w[k];
        else if (o == 0x72)
            for (int k = 0; k < 4; k++)
                r.d[k] = g == 2 ? n > 31 ? 0 : m->d[k] >> n : g == 4 ? (u32)((s32)m->d[k] >> (n > 31 ? 31 : n)) : g == 6 ? n > 31 ? 0 : m->d[k] << n : m->d[k];
        else if (g == 2 || g == 6)
            for (int k = 0; k < 2; k++)
                r.q[k] = n > 63 ? 0 : g == 2 ? m->q[k] >> n : m->q[k] << n;
        else if (g == 3 || g == 7) {
            if (n > 15) n = 16;
            for (int k = 0; k < 16; k++)
                r.b[k] = g == 3 ? k + n < 16 ? m->b[k + n] : 0 : k >= n ? m->b[k - n] : 0;
        } else UD;
        *m = r;
        return;
    }
    case 0x1d1: case 0x1e1: case 0x1f1: case 0x1d2: case 0x1e2: case 0x1f2: case 0x1d3: case 0x1f3: {
        srcx(c, i, &s, 16, 1);
        u64 n = s.q[0];
        int l = o & 15, left = (o >> 4) == 15, ar = (o >> 4) == 14;
        if (l == 1) for (int k = 0; k < 8; k++) r.w[k] = ar ? (s16)d->w[k] >> (n > 15 ? 15 : n) : n > 15 ? 0 : left ? d->w[k] << n : d->w[k] >> n;
        if (l == 2) for (int k = 0; k < 4; k++) r.d[k] = ar ? (u32)((s32)d->d[k] >> (n > 31 ? 31 : n)) : n > 31 ? 0 : left ? d->d[k] << n : d->d[k] >> n;
        if (l == 3) for (int k = 0; k < 2; k++) r.q[k] = n > 63 ? 0 : left ? d->q[k] << n : d->q[k] >> n;
        *d = r;
        return;
    }
    case 0x160: srcx(c, i, &s, 16, 1); for (int k = 0; k < 8; k++) r.b[2 * k] = d->b[k], r.b[2 * k + 1] = s.b[k]; *d = r; return;
    case 0x161: srcx(c, i, &s, 16, 1); for (int k = 0; k < 4; k++) r.w[2 * k] = d->w[k], r.w[2 * k + 1] = s.w[k]; *d = r; return;
    case 0x168: srcx(c, i, &s, 16, 1); for (int k = 0; k < 8; k++) r.b[2 * k] = d->b[k + 8], r.b[2 * k + 1] = s.b[k + 8]; *d = r; return;
    case 0x169: srcx(c, i, &s, 16, 1); for (int k = 0; k < 4; k++) r.w[2 * k] = d->w[k + 4], r.w[2 * k + 1] = s.w[k + 4]; *d = r; return;
    case 0x163: srcx(c, i, &s, 16, 1); for (int k = 0; k < 8; k++) r.b[k] = sat((s16)d->w[k], -128, 127), r.b[k + 8] = sat((s16)s.w[k], -128, 127); *d = r; return;
    case 0x167: srcx(c, i, &s, 16, 1); for (int k = 0; k < 8; k++) r.b[k] = sat((s16)d->w[k], 0, 255), r.b[k + 8] = sat((s16)s.w[k], 0, 255); *d = r; return;
    case 0x16b: srcx(c, i, &s, 16, 1); for (int k = 0; k < 4; k++) r.w[k] = sat((s32)d->d[k], -32768, 32767), r.w[k + 4] = sat((s32)s.d[k], -32768, 32767); *d = r; return;
    case 0x164: ALL(b, 16, (s8)A(b) > (s8)B(b) ? 255 : 0)
    case 0x165: ALL(w, 8, (s16)A(w) > (s16)B(w) ? 65535 : 0)
    case 0x166: ALL(d, 4, (s32)A(d) > (s32)B(d) ? ~0u : 0)
    case 0x174: ALL(b, 16, A(b) == B(b) ? 255 : 0)
    case 0x175: ALL(w, 8, A(w) == B(w) ? 65535 : 0)
    case 0x176: ALL(d, 4, A(d) == B(d) ? ~0u : 0)
    case 0x1d4: ALL(q, 2, A(q) + B(q))
    case 0x1fb: ALL(q, 2, A(q) - B(q))
    case 0x1fc: ALL(b, 16, A(b) + B(b))
    case 0x1fd: ALL(w, 8, A(w) + B(w))
    case 0x1fe: ALL(d, 4, A(d) + B(d))
    case 0x1f8: ALL(b, 16, A(b) - B(b))
    case 0x1f9: ALL(w, 8, A(w) - B(w))
    case 0x1fa: ALL(d, 4, A(d) - B(d))
    case 0x1d5: ALL(w, 8, (u32)A(w) * B(w))
    case 0x1e4: ALL(w, 8, (u32)A(w) * B(w) >> 16)
    case 0x1e5: ALL(w, 8, (s32)(s16)A(w) * (s16)B(w) >> 16)
    case 0x1f4: ALL(q, 2, (u64)(u32)A(q) * (u32)B(q))
    case 0x1f5: ALL(d, 4, (u32)((s64)(s16)d->w[2 * k] * (s16)s.w[2 * k] + (s64)(s16)d->w[2 * k + 1] * (s16)s.w[2 * k + 1]))
    case 0x1f6: {
        srcx(c, i, &s, 16, 1);
        for (int h = 0; h < 2; h++) { u32 t = 0; for (int k = 0; k < 8; k++) t += abs(d->b[h * 8 + k] - s.b[h * 8 + k]); r.q[h] = t; }
        *d = r; return;
    }
    case 0x1d8: ALL(b, 16, sat(A(b) - B(b), 0, 255))
    case 0x1d9: ALL(w, 8, sat(A(w) - B(w), 0, 65535))
    case 0x1dc: ALL(b, 16, sat(A(b) + B(b), 0, 255))
    case 0x1dd: ALL(w, 8, sat(A(w) + B(w), 0, 65535))
    case 0x1e8: ALL(b, 16, sat((s8)A(b) - (s8)B(b), -128, 127))
    case 0x1e9: ALL(w, 8, sat((s16)A(w) - (s16)B(w), -32768, 32767))
    case 0x1ec: ALL(b, 16, sat((s8)A(b) + (s8)B(b), -128, 127))
    case 0x1ed: ALL(w, 8, sat((s16)A(w) + (s16)B(w), -32768, 32767))
    case 0x1da: ALL(b, 16, A(b) < B(b) ? A(b) : B(b))
    case 0x1de: ALL(b, 16, A(b) > B(b) ? A(b) : B(b))
    case 0x1ea: ALL(w, 8, (s16)A(w) < (s16)B(w) ? A(w) : B(w))
    case 0x1ee: ALL(w, 8, (s16)A(w) > (s16)B(w) ? A(w) : B(w))
    case 0x1e0: ALL(b, 16, (A(b) + B(b) + 1) >> 1)
    case 0x1e3: ALL(w, 8, (A(w) + B(w) + 1) >> 1)
    case 0x1c4: { u64 v = get(c, i, K_RM, i->mem ? 2 : 4, i->mem ? ea(c, i) : 0); d->w[i->imm & 7] = v; return; }
    case 0x1c5: if (i->mem) UD; c->r[i->reg] = m->w[i->imm & 7]; return;
    }
    UD; // MMX forms included
}

/* ---- AVX, the 128-bit forms. avx.h has the rest. ---- */
int avx_dst(const Insn *i) { // the XMM register that is written, and so loses its upper half, or -1
    switch (i->opc) {
    case 0x011: case 0x111: case 0x211: case 0x311: case 0x029: case 0x129: case 0x17f: case 0x27f: case 0x1d6:
        return i->mem ? -1 : i->rm;
    case 0x171: case 0x172: case 0x173: return i->sub;
    case 0x960: case 0x962: return 0; // VPCMPESTRM, VPCMPISTRM
    case 0x013: case 0x113: case 0x017: case 0x117: case 0x02b: case 0x12b: case 0x1e7: case 0x1f7: // stores
    case 0x050: case 0x150: case 0x1d7: case 0x1c5: case 0x17e: case 0x914 ... 0x917: case 0x961: case 0x963:
    case 0x22c: case 0x22d: case 0x32c: case 0x32d: // to a general register
    case 0x02e: case 0x02f: case 0x12e: case 0x12f: case 0x517: case 0x50e: case 0x50f: // only flags
    case 0x077: case 0x0ae: return -1;
    }
    return i->reg;
}
int interp_sha = 1, no_afp;
__attribute__((constructor)) static void avx_env(void) {
    const char *e = getenv("SF_AVX");
    interp_avx = e && *e >= '0' && *e <= '2' ? *e - '0' : 2;
    const char *s = getenv("SF_SHA");
    interp_sha = !(s && !strcmp(s, "0"));
    int afp = 0;
    size_t n = sizeof afp;
    const char *old = getenv("SF_NOAFP");
    no_afp = (old && strcmp(old, "0")) || sysctlbyname("hw.optional.arm.FEAT_AFP", &afp, &n, NULL, 0) || !afp;
    if (no_afp)
        interp_avx = 0; // its translated code and helpers rely on FEAT_AFP
}
static int fcmpv(int p, double a, double b) { // the 32 predicates; the upper 16 differ only in which NaNs signal
    static const u8 t[16] = {2, 1, 3, 8, 13, 14, 12, 7, 10, 9, 11, 0, 5, 6, 4, 15}; // 1 less, 2 equal, 4 greater, 8 unordered
    return t[p & 15] >> (a < b ? 0 : a == b ? 1 : a > b ? 2 : 3) & 1;
}
static void avx128(CPU *c, const Insn *i, u64 *next) {
    int op = i->opc, o = op & 0xff, u = i->imm;
    Insn t = *i;
    Xmm v = c->x[i->sub], s = {0}, r = {0};
    switch (op) {
    case 0x077: // VZEROUPPER, VZEROALL
        memset(c->yh, 0, c->mode == 8 ? 256 : 128);
        if (i->imm) memset(c->x, 0, c->mode == 8 ? 256 : 128);
        return;
    case 0x0ae: // VLDMXCSR, VSTMXCSR
        t.op = O_SYS, t.opc = 0x1ae;
        return sys(c, &t, next);
    case 0x028: case 0x128: case 0x16f: case 0x029: case 0x129: case 0x17f: case 0x02b: case 0x12b: case 0x1e7: case 0x52a:
        t.op = O_SSE; // these need an aligned address
        return sse(c, &t);
    case 0x211: case 0x311:
        if (i->mem) break;
        if (op == 0x211) v.d[0] = c->x[i->reg].d[0]; else v.q[0] = c->x[i->reg].q[0];
        c->x[i->rm] = v;
        return;
    case 0x171: case 0x172: case 0x173: // the destination is VEX.vvvv
        c->x[i->sub] = c->x[i->rm];
        t.rm = i->sub;
        return sse(c, &t);
    case 0x0c2: case 0x1c2: case 0x2c2: case 0x3c2: {
        int p = op >> 8;
        srcx(c, i, &s, p == 2 ? 4 : p == 3 ? 8 : 16, 0);
        r = v;
        if (p & 1) for (int k = 0; k < (p == 1 ? 2 : 1); k++) r.q[k] = -(u64)fcmpv(u, v.lf[k], s.lf[k]);
        else for (int k = 0; k < (p == 0 ? 4 : 1); k++) r.d[k] = -(u32)fcmpv(u, v.f[k], s.f[k]);
        c->x[i->reg] = r;
        return;
    }
    case 0x50c: case 0x50d: case 0x904: case 0x905: // VPERMILPS, VPERMILPD: by a register or an immediate
        srcx(c, i, &s, 16, 0);
        if (op >= 0x900) v = s;
        for (int k = 0; k < 4; k++) r.d[k] = v.d[(op == 0x904 ? u >> k * 2 : s.d[k]) & 3];
        if (o & 1)
            for (int k = 0; k < 2; k++) r.q[k] = v.q[op == 0x905 ? u >> k & 1 : s.q[k] >> 1 & 1];
        c->x[i->reg] = r;
        return;
    case 0x50e: case 0x50f: { // VTESTPS, VTESTPD: PTEST of the sign bits
        u64 m = o & 1 ? 1ull << 63 : 0x8000000080000000ull;
        Xmm d = c->x[i->reg];
        srcx(c, i, &s, 16, 0);
        setf(c, STATUS, ((d.q[0] & s.q[0]) | (d.q[1] & s.q[1])) & m ? 0 : ZF);
        c->fl |= ((~d.q[0] & s.q[0]) | (~d.q[1] & s.q[1])) & m ? 0 : CF;
        return;
    }
    case 0x94a ... 0x94c: { // VBLENDVPS, VBLENDVPD, VPBLENDVB: the mask register is in the immediate
        int n = (int[]){4, 8, 1}[o - 0x4a];
        Xmm m = c->x[u >> 4 & (c->mode == 8 ? 15 : 7)];
        srcx(c, i, &s, 16, 0);
        for (int k = 0; k < 16; k++) r.b[k] = m.b[k | (n - 1)] >> 7 ? s.b[k] : v.b[k];
        c->x[i->reg] = r;
        return;
    }
    }
    if (!i->ssz) return sse(c, &t);
    /* A three-operand form: the SSE instruction on a copy of its first source, in a register that the second source is not in. */
    int k = i->reg != i->rm || i->mem ? i->reg : i->rm ^ 1;
    Xmm old = c->x[k];
    Trap *up = c->jmp, tr;
    c->x[k] = v;
    t.reg = k;
    c->jmp = &tr;
    if (_setjmp(tr.jb)) { // nothing changes on a fault
        c->x[k] = old;
        c->jmp = up;
        trap(c, tr.vec, tr.err);
    }
    sse(c, &t);
    c->jmp = up;
    r = c->x[k];
    c->x[k] = old;
    c->x[i->reg] = r;
}

#include "avx.h"

static u64 sse_fpcr(CPU *c) {
    // The host FPCR mirrors MXCSR (hv_set_mxcsr): bit 0 = DAZ, bits 23:22 the
    // rounding mode, bit 24 = FTZ, bits 1-2 = the x86 NaN handling of AH|NEP.
    static const u8 rm[4] = {0, 2, 1, 3};
    u32 m = c->mxcsr;
    u64 v = 6 | (u64)rm[m >> 13 & 3] << 22 | (u64)(m >> 15 & 1) << 24 | (m >> 6 & 1);
    soft_fz = 0;
    if (no_afp)
        v &= 3 << 22, soft_fz = (m >> 6 & 1) | (m >> 14 & 2);
    return v;
}
/* The arithmetic of CVTPI2PS, CVTPI2PD (o 0x2a), CVT(T)PS2PI and CVT(T)PD2PI in MXCSR's modes. The volatile variables keep it between the two writes of FPCR. */
static void mmx_convert(CPU *c, int o, int dbl, const Xmm *from, Xmm *to) {
    u64 nf = sse_fpcr(c), of;
    volatile Xmm in = *from, out = *to;
    __asm__ volatile("mrs %0, fpcr" : "=r"(of));
    __asm__ volatile("msr fpcr, %0" :: "r"(nf));
    for (int k = 0; k < 2; k++)
        if (o == 0x2a) {
            if (dbl)
                out.lf[k] = (s32)in.d[k];
            else
                out.f[k] = (s32)in.d[k];
        } else
            out.d[k] = (u32)cvt32(dbl ? ind_(in.lf[k]) : inf_(in.f[k]), o == 0x2c);
    __asm__ volatile("msr fpcr, %0" :: "r"(of));
    *to = out;
}
/* MMX, with the SSE2 forms working on the low halves. 0: not an MMX instruction. */
static int mmx(CPU *c, const Insn *i) {
    int o = i->opc & 0xff, p = i->opc >> 8, mr = i->reg & 7, mm = i->rm & 7, W = i->rex & 8;
    int both = o == 0x2a || o == 0x2c || o == 0x2d; // between MMX and SSE registers
    if (p > 1 ? o != 0xd6 : p == 1 ? !both : !(both || (o >= 0x60 && o <= 0x77 && o != 0x6c && o != 0x6d) || o == 0x7e || o == 0x7f || o == 0xc4 || o == 0xc5 || (o >= 0xd1 && o <= 0xfe && o != 0xd6 && o != 0xe6 && o != 0xf0)))
        return 0;
    if (c->cr0 & 4)
        UD;
    if (c->cr0 & 8)
        trap(c, V_NM, -1);
    if (o == 0x77) {
        c->ftw = 0;
        return 1;
    }
    u64 a = i->mem ? ea(c, i) : 0, s = 0, v;
    Xmm in = {0};
    if (o == 0xd6) { // MOVQ2DQ, MOVDQ2Q
        if (i->mem)
            UD;
        if (p == 2)
            c->x[i->reg].q[0] = c->st[mm].m, c->x[i->reg].q[1] = 0;
        else
            c->st[mr].m = c->x[i->rm].q[0], c->st[mr].se = 0xffff;
    } else if (o == 0x2a) {
        in.q[0] = i->mem ? rd(c, a, 8) : c->st[mm].m;
        mmx_convert(c, o, p, &in, &c->x[i->reg]);
        if (p && i->mem) // the one form that leaves the x87 state alone
            return 1;
    } else if (both) {
        srcx(c, i, &in, p ? 16 : 8, p);
        Xmm out = {0};
        mmx_convert(c, o, p, &in, &out);
        c->st[mr].m = out.q[0], c->st[mr].se = 0xffff;
    } else if (o == 0x7f || o == 0xe7) {
        if (i->mem)
            wr(c, a, c->st[mr].m, 8);
        else if (o == 0xe7)
            UD;
        else
            c->st[mm] = (F80){.m = c->st[mr].m, .se = 0xffff};
    } else if (o == 0x7e)
        put(c, i, K_RM, W ? 8 : 4, a, c->st[mr].m);
    else if (o == 0xf7) {
        u64 at = (c->r[RDI] & amask(i->asz)) + (c->mode == 8 ? lin(c, i->seg) : segbase(c, i->sg));
        for (int k = 0; k < 8; k++)
            if (c->st[mm].m >> (k * 8 + 7) & 1)
                wr(c, at + k, c->st[mr].m >> k * 8 & 255, 1);
    } else {
        if (o == 0x6e)
            v = get(c, i, K_RM, W ? 8 : 4, a);
        else if (o == 0xc4) {
            int sh = (i->imm & 3) * 16;
            v = (c->st[mr].m & ~(0xffffull << sh)) | (get(c, i, K_RM, i->mem ? 2 : 4, a) & 0xffff) << sh;
        } else if (o == 0xc5) {
            if (i->mem)
                UD;
            c->r[i->reg] = c->st[mm].m >> (i->imm & 3) * 16 & 0xffff;
            goto used;
        } else {
            s = i->mem ? rd(c, a, 8) : c->st[mm].m; // the low unpacks read 8 bytes too
            if (o == 0x6f)
                v = s;
            else {
                int shi = o >= 0x71 && o <= 0x73, up = o >= 0x68 && o <= 0x6a, pk = o == 0x63 || o == 0x67 || o == 0x6b;
                Xmm k0 = c->x[0], k1 = c->x[1];
                Insn t = *i;
                t.opc = 0x100 | o, t.mem = 0, t.rm = 1, t.rep = 0;
                if (o == 0x70)
                    t.opc = 0x370;
                if (!shi && o != 0xd7)
                    t.reg = 0;
                u64 d = c->st[mr].m;
                c->x[0] = (Xmm){.q = {d, up ? d >> 32 : pk ? s : 0}};
                c->x[1] = (Xmm){.q = {s, up ? s >> 32 : pk ? s : 0}};
                Trap *save = c->jmp, tr;
                c->jmp = &tr;
                int bad = _setjmp(tr.jb);
                if (!bad)
                    sse(c, &t);
                c->jmp = save;
                v = c->x[shi].q[0];
                c->x[0] = k0, c->x[1] = k1;
                if (bad)
                    trap(c, tr.vec, tr.err);
                if (shi) {
                    c->st[mm] = (F80){.m = v, .se = 0xffff};
                    goto used;
                }
                if (o == 0xd7)
                    goto used;
            }
        }
        c->st[mr] = (F80){.m = v, .se = 0xffff};
    }
used:
    c->fsw &= ~0x3800;
    c->ftw = 0xff;
    return 1;
}

/* ---- the integer instructions ---- */
static int exec_early(CPU *c, const Insn *i, u64 *next, int n, int bits, u64 a) {
    u64 x, y, r;
    switch (i->op) {
    case O_ALU:
        x = get(c, i, i->dk, n, a);
        y = get(c, i, i->sk, n, a);
        r = alu(c, i->sub, x, y, n);
        {
            u32 f = alu_fl;
            if (i->sub != CMP)
                put(c, i, i->dk, n, a, r);
            setf(c, STATUS, f);
        }
        return 1;
    case O_TEST:
        alu(c, AND, get(c, i, i->dk, n, a), get(c, i, i->sk, n, a), n);
        setf(c, STATUS, alu_fl);
        return 1;
    case O_MOV: put(c, i, i->dk, n, a, get(c, i, i->sk, n, a)); return 1;
    case O_MOVZX: wreg(c, i, i->reg, n, get(c, i, K_RM, i->ssz, a)); return 1;
    case O_MOVSX: wreg(c, i, i->reg, n, sx(get(c, i, K_RM, i->ssz, a), i->ssz)); return 1;
    case O_LEA: wreg(c, i, i->reg, n, ea_noseg(c, i)); return 1;
    case O_XCHG:
        x = get(c, i, K_RM, n, a);
        y = rreg(c, i, i->reg, n);
        put(c, i, K_RM, n, a, y);
        wreg(c, i, i->reg, n, x);
        return 1;
    case O_PUSH: push(c, get(c, i, i->sk, n, a), n); return 1;
    case O_POP:
        y = c->r[RSP];
        x = pop(c, n);
        if (i->mem) {
            u64 sp = c->r[RSP];
            a = ea(c, i); // with the new RSP
            c->r[RSP] = y;
            wr(c, a, x, n);
            c->r[RSP] = sp;
        } else
            wreg(c, i, i->rm, n, x);
        return 1;
    case O_INC:
    case O_DEC:
        r = alu(c, i->op == O_INC ? ADD : SUB, get(c, i, K_RM, n, a), 1, n);
        x = alu_fl;
        put(c, i, K_RM, n, a, r);
        setf(c, STATUS & ~CF, x);
        return 1;
    case O_NOT: put(c, i, K_RM, n, a, ~get(c, i, K_RM, n, a)); return 1;
    case O_NEG:
        r = alu(c, SUB, 0, get(c, i, K_RM, n, a), n);
        x = alu_fl;
        put(c, i, K_RM, n, a, r);
        setf(c, STATUS, x);
        return 1;
    case O_MUL:
    case O_IMUL1: {
        x = rreg(c, &(Insn){.rex = 1}, RAX, n);
        y = get(c, i, K_RM, n, a);
        u128 p = i->op == O_MUL ? (u128)x * y : (u128)((s128)(s64)sx(x, n) * (s64)sx(y, n));
        u64 lo = p & msk(n), hi = p >> bits & msk(n);
        if (n == 1)
            c->r[RAX] = (c->r[RAX] & ~0xffffull) | (p & 0xffff);
        else {
            wreg(c, i, RAX, n, lo);
            wreg(c, i, RDX, n, hi);
        }
        int big = i->op == O_MUL ? hi != 0 : hi != ((s64)sx(lo, n) < 0 ? msk(n) : 0);
        setf(c, CF | OF, big ? CF | OF : 0);
        return 1;
    }
    case O_DIV:
    case O_IDIV: {
        y = get(c, i, K_RM, n, a);
        if (!y)
            trap(c, V_DE, -1);
        u128 p = n == 1 ? c->r[RAX] & 0xffff : (u128)(c->r[RDX] & msk(n)) << bits | (c->r[RAX] & msk(n));
        u64 q, m;
        if (i->op == O_DIV) {
            u128 t = p / y;
            if (t > msk(n))
                trap(c, V_DE, -1);
            q = t;
            m = p % y;
        } else {
            s128 s = n == 1 ? (s128)(s16)p : n == 8 ? (s128)p : (s128)((s64)((u64)p << (64 - 2 * bits)) >> (64 - 2 * bits));
            s64 d = sx(y, n);
            if (d == -1 && s == (s128)((u128)1 << 127))
                trap(c, V_DE, -1);
            s128 t = s / d;
            if (t != (s128)(s64)sx(t, n))
                trap(c, V_DE, -1);
            q = t;
            m = s % d;
        }
        if (n == 1)
            c->r[RAX] = (c->r[RAX] & ~0xffffull) | (q & 0xff) | (m & 0xff) << 8;
        else {
            wreg(c, i, RAX, n, q);
            wreg(c, i, RDX, n, m);
        }
        return 1;
    }
    case O_IMUL: {
        x = i->sk == K_IMM ? (u64)i->imm : rreg(c, i, i->reg, n);
        s128 p = (s128)(s64)sx(x, n) * (s64)sx(get(c, i, K_RM, n, a), n);
        wreg(c, i, i->reg, n, p);
        setf(c, CF | OF, p != (s128)(s64)sx(p, n) ? CF | OF : 0);
        return 1;
    }
    case O_SHIFT: {
        u32 f = 0, w;
        x = get(c, i, K_RM, n, a);
        r = shift(c, i->sub, x, get(c, i, i->sk, 1, 0), n, &f, &w);
        put(c, i, K_RM, n, a, r);
        setf(c, w, f);
        return 1;
    }
    case O_SHLD:
    case O_SHRD: {
        int k = get(c, i, i->sk, 1, 0) & (n == 8 ? 63 : 31);
        x = get(c, i, K_RM, n, a);
        y = rreg(c, i, i->reg, n);
        if (!k || k > bits) { // k > 16 with 16-bit operands: undefined, the operand stays
            put(c, i, K_RM, n, a, x);
            return 1;
        }
        int cy;
        if (i->op == O_SHLD) {
            r = (k == 64 ? 0 : x << k) | (u128)y >> (bits - k);
            cy = x >> (bits - k) & 1;
        } else {
            r = x >> k | (u64)((u128)y << (bits - k));
            cy = x >> (k - 1) & 1;
        }
        r &= msk(n);
        put(c, i, K_RM, n, a, r);
        setf(c, STATUS, szp(r, n) | cy | ((r ^ x) >> (bits - 1) & 1 ? OF : 0));
        return 1;
    }
    case O_JCC:
        if (cond(c, i->sub))
            *next += i->imm;
        return 1;
    case O_JMP: *next += i->imm; return 1;
    case O_CALL:
        push(c, *next, n);
        *next += i->imm;
        return 1;
    case O_JMPI: *next = get(c, i, K_RM, n, a); return 1;
    case O_CALLI:
        x = get(c, i, K_RM, n, a);
        push(c, *next, n);
        *next = x;
        return 1;
    case O_RET:
        *next = pop(c, n);
        spadd(c, i->imm);
        return 1;
    case O_SETCC: put(c, i, K_RM, 1, a, cond(c, i->sub)); return 1;
    case O_CMOV:
        x = get(c, i, K_RM, n, a);
        wreg(c, i, i->reg, n, cond(c, i->sub) ? x : rreg(c, i, i->reg, n));
        return 1;
    case O_CBW: wreg(c, &(Insn){.rex = 1}, RAX, n, sx(c->r[RAX], n / 2)); return 1;
    case O_CWD: wreg(c, &(Insn){.rex = 1}, RDX, n, (s64)sx(c->r[RAX], n) < 0 ? ~0ull : 0); return 1;
    case O_BT: {
        s64 k = i->sk == K_IMM ? i->imm & (bits - 1) : (s64)sx(rreg(c, i, i->reg, n), n);
        if (i->mem)
            a += (k >> (n == 8 ? 6 : n == 4 ? 5 : 4)) * n;
        k &= bits - 1;
        x = get(c, i, K_RM, n, a);
        u64 b = 1ull << k;
        if (i->sub)
            put(c, i, K_RM, n, a, i->sub == 1 ? x | b : i->sub == 2 ? x & ~b : x ^ b);
        setf(c, CF, x >> k & 1);
        return 1;
    }
    }
    return 0;
}

static void exec_str(CPU *c, const Insn *i, int n) {
    u64 am = amask(i->asz), esb = c->mode == 8 ? 0 : segbase(c, 0), dsb = c->mode == 8 ? lin(c, i->seg) : segbase(c, i->sg), wrap = c->mode == 8 ? ~0ull : 0xffffffff, step = c->df ? -(u64)n : (u64)n;
    for (;;) {
        if (i->rep && !(c->r[RCX] & am))
            return;
        u64 si = ((c->r[RSI] & am) + dsb) & wrap, di = ((c->r[RDI] & am) + esb) & wrap, v;
        int use_s = i->op != O_STOS && i->op != O_SCAS, use_d = i->op != O_LODS, cmp = i->op == O_SCAS || i->op == O_CMPS;
        if (i->op == O_MOVS)
            wr(c, di, rd(c, si, n), n);
        else if (i->op == O_STOS)
            wr(c, di, c->r[RAX], n);
        else if (i->op == O_LODS) {
            v = rd(c, si, n);
            wreg(c, &(Insn){.rex = 1}, RAX, n, v);
        } else {
            v = i->op == O_SCAS ? c->r[RAX] & msk(n) : rd(c, si, n);
            alu(c, CMP, v, rd(c, di, n), n);
            setf(c, STATUS, alu_fl);
        }
        if (use_s)
            AREG(RSI, c->r[RSI] + step);
        if (use_d)
            AREG(RDI, c->r[RDI] + step);
        if (!i->rep)
            return;
        AREG(RCX, c->r[RCX] - 1);
        if (cmp && !(c->fl & ZF) == (i->rep == 0xf3))
            return;
    }
}

static void exec(CPU *c, const Insn *i, u64 *next) {
    int n = i->osz, bits = n * 8;
    u64 a = i->mem && i->op != O_SYS && i->op != O_SSE ? ea(c, i) : 0, x, y, r;
    if (exec_early(c, i, next, n, bits, a))
        return;
    switch (i->op) {
    case O_BSF:
    case O_BSR:
        x = get(c, i, K_RM, n, a);
        c->fl = (c->fl & (PF | AF)) | (!x ? ZF : ((n == 8 ? x >> 63 : n == 4 ? x >> 31 : 0) & 1 ? SF : 0));
        if (x)
            wreg(c, i, i->reg, n, i->op == O_BSF ? __builtin_ctzll(x) : 63 - __builtin_clzll(x));
        return;
    case O_BSWAP:
        x = c->r[i->rm];
        c->r[i->rm] = n == 8 ? __builtin_bswap64(x) : n == 4 ? __builtin_bswap32(x) : x & ~0xffffull; // 16 bits: undefined
        return;
    case O_XADD:
        x = get(c, i, K_RM, n, a);
        y = rreg(c, i, i->reg, n);
        r = alu(c, ADD, x, y, n);
        {
            u32 f = alu_fl;
            if (i->mem) {
                put(c, i, K_RM, n, a, r);
                wreg(c, i, i->reg, n, x);
            } else {
                wreg(c, i, i->reg, n, x);
                put(c, i, K_RM, n, a, r);
            }
            setf(c, STATUS, f);
        }
        return;
    case O_CMPXCHG: {
        x = get(c, i, K_RM, n, a);
        y = c->r[RAX] & msk(n);
        alu(c, CMP, y, x, n);
        u32 f = alu_fl;
        if (x == y)
            put(c, i, K_RM, n, a, rreg(c, i, i->reg, n));
        else {
            put(c, i, K_RM, n, a, x); // written back; a 32-bit register loses its upper half
            wreg(c, &(Insn){.rex = 1}, RAX, n, x);
        }
        setf(c, STATUS, f);
        return;
    }
    case O_CMPXCHG16B: {
        u64 m[2] = {0}, w[2];
        int h = n == 8 ? 8 : 4;
        if (n == 8 && a & 15)
            GP0;
        u64 pa = xlate(c, a, 1, USER);
        if ((a & 4095) + h * 2 <= 4096 && (a & 15) + h * 2 <= 16 && is_mem(c, pa) && pa - c->rom_pa >= c->rom_size) {
            u128 old, new;
            int eq;
            if (h == 8)
                old = (u128)c->r[RDX] << 64 | c->r[RAX], new = (u128)c->r[RCX] << 64 | c->r[RBX];
            else
                old = c->r[RDX] << 32 | (u32)c->r[RAX], new = c->r[RCX] << 32 | (u32)c->r[RBX];
            if (mmu_on_write)
                mmu_on_write(c, pa, h * 2);
            if (h == 8)
                eq = __atomic_compare_exchange_n((u128 *)(c->ram + pa), &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            else {
                u64 o = old;
                eq = __atomic_compare_exchange_n((u64 *)(c->ram + pa), &o, (u64)new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                old = o;
            }
            if (mmu_written)
                mmu_written();
            if (!eq)
                c->r[RAX] = h == 8 ? (u64)old : (u32)old, c->r[RDX] = h == 8 ? (u64)(old >> 64) : (u32)(old >> 32);
            setf(c, ZF, eq ? ZF : 0);
            return;
        }
        if (c->lock)
            split_take();
        m[0] = rd(c, a, h);
        m[1] = rd(c, a + h, h);
        int eq = m[0] == (c->r[RAX] & msk(h)) && m[1] == (c->r[RDX] & msk(h));
        w[0] = eq ? c->r[RBX] : m[0];
        w[1] = eq ? c->r[RCX] : m[1];
        if (h == 4)
            w[0] = (u32)w[0] | w[1] << 32;
        mem(c, a, w, h * 2, 1, USER);
        if (!eq)
            c->r[RAX] = m[0], c->r[RDX] = m[1];
        setf(c, ZF, eq ? ZF : 0);
        return;
    }
    case O_MOVS:
    case O_STOS:
    case O_LODS:
    case O_SCAS:
    case O_CMPS: exec_str(c, i, n); return;
    case O_LEAVE:
        y = spmask(c);
        x = rd(c, c->mode == 8 ? c->r[RBP] : (u32)(c->seg[2].base + (c->r[RBP] & y)), n);
        c->r[RSP] = (c->r[RSP] & ~y) | (c->r[RBP] & y);
        spadd(c, n);
        wreg(c, &(Insn){.rex = 1}, RBP, n, x);
        return;
    case O_CLC: c->fl &= ~CF; return;
    case O_STC: c->fl |= CF; return;
    case O_CMC: c->fl ^= CF; return;
    case O_CLD: c->df = 0; return;
    case O_STD: c->df = 1; return;
    case O_LAHF: c->r[RAX] = (c->r[RAX] & ~0xff00ull) | ((c->fl & 0xd5) | 2) << 8; return;
    case O_SAHF: setf(c, 0xd5, c->r[RAX] >> 8); return;
    case O_PUSHF: push(c, get_rflags(c), n); return;
    case O_POPF: {
        x = rd(c, spa(c, 0), n);
        u64 old = get_rflags(c), keep = (c->cpl ? 3 << 12 : 0) | ((c->sfl >> 12 & 3) < c->cpl ? IF : 0);
        if (n == 2)
            x |= old & ~0xffffull;
        set_rflags(c, (x & ~keep) | (old & keep));
        spadd(c, n);
        return;
    }
    case O_LOOP: {
        u64 am = amask(i->asz);
        if (i->sub != 3)
            AREG(RCX, c->r[RCX] - 1);
        int z = !(c->r[RCX] & am);
        if (i->sub == 3 ? z : !z && (i->sub == 2 || !(c->fl & ZF) == !i->sub))
            *next += i->imm;
        return;
    }
    case O_NOP: return;
    case O_AVX:
        if (!interp_avx || !(c->cr0 & 1) || !(c->cr4 & CR4_OSXSAVE) || (c->xcr0 & 6) != 6) // CR0.EM does not matter
            UD;
    case O_SSE: {
        if (i->op == O_SSE && i->opc >= 0xc00) return scalar_ext(c, i);
        if (i->op == O_SSE && i->opc < 0x400 && mmx(c, i))
            return;
        if (i->op == O_AVX) {
        } else if (c->cr0 & 4 || (!(c->cr4 & 0x200) && ((i->opc >> 8 != 4 && i->opc >> 8 != 8) || is_sha_opc(i->opc))) ||
                   (is_sha_opc(i->opc) && !interp_sha))
            UD;
        if (c->cr0 & 8)
            trap(c, V_NM, -1);
        u64 nf = sse_fpcr(c), of;
        __asm__ volatile("mrs %0, fpcr" : "=r"(of));
        Trap *up = c->jmp, t;
        c->jmp = &t;
        int bad = _setjmp(t.jb);
        __asm__ volatile("msr fpcr, %0" :: "r"(nf));
        if (!bad) {
            if (i->op == O_AVX) avx(c, i, next); else sse(c, i);
        }
        __asm__ volatile("msr fpcr, %0" :: "r"(of));
        c->jmp = up;
        if (bad)
            trap(c, t.vec, t.err);
        return;
    }
    case O_X87: x87(c, i); return;
    case O_SYS: sys(c, i, next); return;
    }
    UD;
}

int cpu_fetch(CPU *c, u64 va, u8 *buf, u64 *pa0, u64 *pa1) {
    int n = 4096 - (va & 4095), r;
    *pa1 = ~0ull;
    if ((r = mmu_translate(c, va, 0, USER, 1, pa0)))
        return -r;
    memset(buf, 0xff, 15);
    if (n > 15)
        n = 15;
    if (is_mem(c, *pa0))
        memcpy(buf, c->ram + *pa0, n);
    if (n < 15 && !mmu_translate(c, va + n, 0, USER, 1, pa1)) {
        if (is_mem(c, *pa1))
            memcpy(buf + n, c->ram + *pa1, 15 - n);
        return 15;
    }
    return n;
}
int interp_step(CPU *c) {
    Trap t;
    Insn i;
    u8 b[15];
    u64 p0, p1;
    if (c->halted)
        return 1;
    c->ninterp++;
    c->lastop = 0;
    c->jmp = &t;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // the host's own accesses are not in x86 order
    int trapped = _setjmp(t.jb);
    split_drop();
    if (trapped && t.vec != V_AGAIN) {
        c->jmp = 0;
        c->lock = 0;
        cpu_exception(c, t.vec, t.err);
        return c->halted;
    }
    u64 at = c->mode == 8 ? c->rip : (u32)(c->seg[1].base + c->rip);
    int n = cpu_fetch(c, at, b, &p0, &p1);
    if (n < 0) {
        if (n == -0x200)
            GP0;
        c->cr2 = at;
        trap(c, V_PF, -n & 0xff);
    }
    int l = x86_decode_mode(&i, b, n, c->mode);
    if (l < 0)
        GP0;
    if (!l) { // runs into a page that cannot be fetched
        u64 va = at + n, pa;
        int r = mmu_translate(c, va, 0, USER, 1, &pa);
        if (r == 0x200)
            GP0;
        if (!r) // another core paged the next page in after cpu_fetch looked: fetch again, never #GP (an access violation in Windows)
            trap(c, V_AGAIN, 0);
        c->cr2 = va;
        trap(c, V_PF, r & 0xff);
    }
    u64 next = c->rip + i.len;
    u32 step = c->sfl & TF; // as the instruction found it: POPF and IRET that set TF trap one instruction later
    c->lastop = i.op;
    c->lock = i.lock || (i.op == O_XCHG && i.mem);
    exec(c, &i, &next);
    c->lock = 0;
    split_drop();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (c->mode != 8)
        next &= c->mode == 2 || ((i.op == O_JCC || i.op == O_JMP || i.op == O_CALL || i.op == O_LOOP) && i.osz == 2) ? 0xffff : 0xffffffff;
    c->rip = next;
    c->jmp = 0;
    if (step && !tf_off) {
        if (i.op == O_SYS) {
            if (i.opc == 0x105) // SYSCALL: what SFMASK left of it. Windows' integrity checks step onto LSTAR this way.
                step = c->sfl & TF;
            else if ((i.opc == 0x8e && (i.reg & 7) == 2) || i.opc == 0x17) // MOV SS, POP SS: not before the next instruction
                step = 0;
            else if ((i.opc >= 0xcc && i.opc <= 0xce) && !(c->sfl & TF)) // it went through a gate, which cleared TF
                step = 0;
        }
        if (step) {
            if (c->halted == 1) // HLT: the trap ends it
                c->halted = 0;
            c->dr[6] |= 1 << 14; // BS
            static u32 nlog; // Windows' integrity checks step in the kernel now and then: worth a line, not a flood
            if (!c->cpl && nlog < 20 && getenv("SF_LOG") && __atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 20)
                fprintf(stderr, "interp: kernel single step to rip %llx after opcode %x, sfmask %llx, idt limit %x\n", c->rip, i.opc, c->sfmask, c->idt.limit);
            cpu_exception(c, V_DB, -1);
        }
    }
    if (c->intwait && c->sfl & IF)
        c->irq = 1;
    return c->halted;
}
