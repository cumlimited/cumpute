// SPDX-License-Identifier: GPL-3.0-only
// The JIT in the VM against the interpreter: random instruction sequences with branches, under guest paging.
#include "gen.h"
#include "edge.h"
#include "../src/pc.h"
#include "../src/mmu.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>
#define RAM_SZ (64ull << 20)
extern int hlt_user;
extern int tf_off;
static int us; // 4: pages for CPL 3
static void tables(CPU *c) { // PML4 at 0, PDPT 1000, PDs 2000, page tables 3000; data in 4 KiB pages, code in a 2 MiB page
    u64 *pt = (u64 *)c->ram;
    memset(pt, 0, 0x5000);
    pt[0] = 0x1003 | us;
    pt[512 + 8] = pt[512 + 2] = 0x2003 | us;
    pt[1024] = 0x3003 | us;
    for (int k = 0; k < 512; k++)
        pt[1536 + k] = 0;
    for (int k = 0; k < DATA_SZ / 4096; k++)
        pt[1536 + k] = (0x200000 + (k ^ 5) * 4096ull) | 3 | us; // scattered
    pt[1024 + 128] = 0x400083 | us;
}
static u8 *dpage(CPU *c, int k) {
    return c->ram + 0x200000 + (k ^ 5) * 4096;
}
static void data_in(CPU *c, const u8 *s) {
    for (int k = 0; k < DATA_SZ / 4096; k++)
        memcpy(dpage(c, k), s + k * 4096, 4096);
}
static void data_out(CPU *c, u8 *d) {
    for (int k = 0; k < DATA_SZ / 4096; k++)
        memcpy(d + k * 4096, dpage(c, k), 4096);
}
static u32 use_flags(const Insn *i) {
    static const u32 cc[8] = {OF, CF, ZF, CF | ZF, SF, PF, SF | OF, SF | OF | ZF};
    switch (i->op) {
    case O_ALU: return i->sub == ADC || i->sub == SBB ? CF : 0;
    case O_LOOP: return i->sub < 2 ? ZF : 0;
    case O_JCC:
    case O_SETCC:
    case O_CMOV: return cc[i->sub >> 1];
    case O_SHIFT: return i->sub == 2 || i->sub == 3 ? CF : 0;
    case O_CMC: return CF;
    case O_LAHF:
    case O_PUSHF: return STATUS;
    case O_X87:
        if ((i->opc == 0xda || i->opc == 0xdb) && !i->mem && (i->reg & 7) < 4)
            return cc[(const int[]){1, 2, 3, 5}[i->reg & 3]];
        return 0;
    }
    return 0;
}
static u32 set_flags(const Insn *i) { // that it certainly defines
    u32 k = i->imm & (i->osz == 8 ? 63 : 31);
    switch (i->op) {
    case O_ALU: case O_TEST: case O_NEG: case O_XADD: case O_CMPXCHG: return STATUS;
    case O_INC: case O_DEC: return STATUS & ~CF;
    case O_SHIFT: return i->sk == K_IMM && k ? (i->sub < 4 ? CF | OF : STATUS) : 0;
    case O_SHLD: case O_SHRD: return i->sk == K_IMM && k ? STATUS : 0;
    case O_MUL: case O_IMUL1: case O_IMUL: return CF | OF;
    case O_BT: case O_CLC: case O_STC: return CF;
    case O_BSF: case O_BSR: return ZF;
    case O_SAHF: return STATUS & ~OF;
    case O_X87:
        if ((i->opc == 0xdb || i->opc == 0xdf) && !i->mem && ((i->reg & 7) == 5 || (i->reg & 7) == 6))
            return STATUS;
        return 0;
    case O_SSE:
        switch (i->opc) {
        case 0x2e: case 0x2f: case 0x12e: case 0x12f: case 0x517: case 0x960 ... 0x963:
        case 0xcb8: case 0xcbc: case 0xcbd: case 0x10f2: case 0x10f3: case 0x10f5: case 0x10f7: return STATUS;
        }
        return 0;
    }
    return 0;
}
static struct { u64 value; u32 port, size, wr, calls; } access_log;
static u64 fake_io(CPU *c, u32 port, int n, int wr, u64 v) {
    access_log.value = v;
    access_log.port = port;
    access_log.size = n;
    access_log.wr = wr;
    access_log.calls++;
    c->irq = port != 0x70; // let the CMOS index write continue
    return 0xfedcba9876543210ull ^ port;
}
static int check_io(CPU *c) {
    // Separate slots in the mapped code page, away from the random sequences.
    u8 *code = c->ram + 0x410000;
    c->io = fake_io;
    int bad = 0, off = 0;
    for (int op = 0xe4; op <= 0xef; op++) {
        if (op >= 0xe8 && op < 0xec)
            continue;
        for (int prefix = 0; prefix < ((op & 1) ? 3 : 1); prefix++, off += 16) {
            int len = off;
            code[len++] = 0x01; code[len++] = 0xc9; // add ecx, ecx sets carry
            if (prefix)
                code[len++] = prefix == 1 ? 0x66 : 0x48;
            code[len++] = op;
            if (op < 0xe8)
                code[len++] = 0xf1;
            code[len] = 0xf4;
            u64 rax = 0, flags = 0;
            typeof(access_log) expected = {0};
            for (int pass = 0; pass < 2; pass++) {
                c->rip = CODE_VA + 0x10000 + off;
                c->r[RAX] = 0x1122334455667788ull;
                c->r[RDX] = 0xdeadbeef4321abcdull;
                c->r[RCX] = 0x80000008;
                c->irq = c->halted = access_log.calls = 0;
                u64 before = c->ninterp;
                if (!pass) {
                    interp_step(c);
                    interp_step(c);
                    expected = access_log;
                    rax = c->r[RAX];
                    flags = get_rflags(c);
                } else {
                    jit_run(c);
                    if (!c->irq || c->halted || c->rip != CODE_VA + 0x10000 + len ||
                        c->exit != EX_IO || c->ninterp != before || access_log.calls != 1 ||
                        memcmp(&expected, &access_log, sizeof expected) ||
                        rax != c->r[RAX] || flags != get_rflags(c)) {
                        printf("port I/O mismatch opcode %x prefix %d, exit %llx rip %llx\n", op, prefix, c->exit, c->rip);
                        bad++;
                    }
                }
            }
        }
    }
    // OUT 70h, AL resumes at IN EAX, DX (PM timer), then OUT 71h, EAX raises IRQ.
    const u8 seq[] = {0xe6, 0x70, 0xed, 0xe7, 0x71, 0xf4};
    memcpy(code + off, seq, sizeof seq);
    c->rip = CODE_VA + 0x10000 + off;
    c->r[RDX] = 0x608;
    c->r[RAX] = ~0ull;
    c->irq = c->halted = access_log.calls = 0;
    u64 before = c->ninterp;
    jit_run(c);
    if (!c->irq || c->halted || c->rip != CODE_VA + 0x10000 + off + 5 ||
        c->ninterp != before || access_log.calls != 2 || access_log.port != 0x71 ||
        !access_log.wr || access_log.value != c->r[RAX] || c->r[RAX] > 0xffffff) {
        printf("port I/O continuation or PM timer mismatch\n");
        bad++;
    }
    c->irq = c->halted = 0;
    c->io = 0;
    return bad;
}
// Exercise the actual instruction dispatch, including a previously translated
// page replaced by WRMSR and both ways of executing RDTSC.
static u64 hv_insn(CPU *c, int op, u32 m, u64 value) {
    c->rip = CODE_VA + 0x12000;
    c->r[RCX] = m;
    c->r[RAX] = (u32)value;
    c->r[RDX] = value >> 32;
    u8 code[] = {0x0f, op, 0xf4};
    ram_write(c, 0x412000, code, sizeof code);
    c->irq = c->halted = 0;
    interp_step(c);
    return c->r[RDX] << 32 | c->r[RAX];
}
static int check_hyperv(CPU *c) {
    pc_power_on();
    int bad = 0;
    u32 leaves[][4] = {
        {0x40000006, 0x7263694d, 0x666f736f, 0x76482074},
        {0x31237648}, {19045, 10 << 16}, {0x26e, 0, 0, 1 << 19 | 1 << 10},
        {32}, {MAXCPU, MAXCPU}, {0}
    };
    if (getenv("HYPERV") && !strcmp(getenv("HYPERV"), "0")) {
        memset(leaves, 0, sizeof leaves);
        leaves[0][0] = 0x40000000;
        leaves[0][1] = leaves[0][2] = leaves[0][3] = 0x46535346;
    }
    for (int i = 0; i < 7; i++) {
        hv_insn(c, 0xa2, 0, 0x40000000 + i);
        if (c->r[RAX] != leaves[i][0] || c->r[RBX] != leaves[i][1] ||
            c->r[RCX] != leaves[i][2] || c->r[RDX] != leaves[i][3])
            printf("Hyper-V CPUID mismatch leaf %d\n", i), bad++;
    }
    if (!pc_hyperv)
        return bad;
    u64 os = 0x100040a00004a65ull;
    hv_insn(c, 0x30, 0x40000000, os);
    if (hv_insn(c, 0x32, 0x40000000, 0) != os || hv_insn(c, 0x32, 0x40000002, 0) != c->id)
        printf("Hyper-V identity mismatch\n"), bad++;
    hv_insn(c, 0x30, 0x40000021, 0x413001);
    u64 *page = (u64 *)(c->ram + 0x413000);
    for (int jit = 0; jit < 2; jit++) {
        u64 before = hv_insn(c, 0x32, 0x40000020, 0);
        u64 tsc = hv_insn(c, 0x31, 0, 0);
        if (jit) {
            c->rip = CODE_VA + 0x12000;
            jit_run(c);
            tsc = c->r[RDX] << 32 | c->r[RAX];
        }
        u64 ref = ((__uint128_t)tsc * page[1] >> 64) + page[2];
        u64 after = hv_insn(c, 0x32, 0x40000020, 0);
        if (!(u32)page[0] || ref + 1 < before || ref > after + 1)
            printf("Hyper-V RDTSC mismatch jit=%d\n", jit), bad++;
    }
    hv_insn(c, 0x30, 0x40000021, 0);
    // call 0x14000; hlt
    u8 caller[] = {0xe8, 0xfb, 0x0f, 0, 0, 0xf4};
    u8 old[] = {0xb8, 7, 0, 0, 0, 0xc3};
    ram_write(c, 0x413000, caller, sizeof caller);
    ram_write(c, 0x414000, old, sizeof old);
    for (int pass = 0; pass < 2; pass++) {
        if (pass)
            hv_insn(c, 0x30, 0x40000001, 0x414001);
        c->r[RSP] = DATA_VA + 0xc000;
        c->rip = CODE_VA + 0x13000;
        c->irq = c->halted = 0;
        jit_run(c);
        if (c->r[RAX] != (pass ? 2 : 7) || !c->halted)
            printf("Hyper-V hypercall page mismatch pass=%d\n", pass), bad++;
    }
    hv_insn(c, 0x30, 0x40000000, 0);
    if (hv_insn(c, 0x32, 0x40000001, 0) & 1)
        printf("Hyper-V hypercall page still enabled\n"), bad++;
    return bad;
}
static int check_system(CPU *c) {
    int bad = 0;
    us = 4, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
    g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
    g[5] = 0x00cff3000000ffffull, g[6] = 0x00affb000000ffffull;
    g[10] = 0x1243f3345678abcdull;
    u64 handler = CODE_VA + 0x1f000;
    for (int v = 11; v <= 14; v++) {
        idt[2*v] = (handler & 0xffff) | 0x8e0000100000ull | (handler & 0xffff0000) << 32;
        idt[2*v+1] = handler >> 32;
    }
    c->ram[0x41f000] = 0xf4;
    c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
    c->tr.base = DATA_VA + 0x5004;
    *(u64 *)(dpage(c, 5) + 8) = DATA_VA + 0x8800;
    // CMPS, faults on either string, IRETQ, segment loads and user LSL. Only the user HLT should need interpretation on success.
    for (int k = 0; k < 65; k++) {
        u8 code[16] = {0};
        int len = 0, user = k >= 56, fault = k == 48 || k == 49 || k == 53 || k == 55 || k == 64;
        int lg = k % 4, n = 1 << lg, rep = k / 16, df = k >> 2 & 1;
        if (k < 50) {
            if (k >= 48) rep = 1, df = 0;
            if (rep) code[len++] = rep == 1 ? 0xf3 : 0xf2;
            if (n == 2 || n == 8) code[len++] = n == 2 ? 0x66 : 0x48;
            code[len++] = n == 1 ? 0xa6 : 0xa7;
        } else if (k < 54) {
            code[len++] = 0x48, code[len++] = 0xcf;
        } else if (!user) {
            code[len++] = 0x8e, code[len++] = 0xe0;
            if (k == 54) {
                code[len++] = 0x8e, code[len++] = 0xe8;
                code[len++] = 0x8e, code[len++] = 0x1e;
                code[len++] = 0x8e, code[len++] = 0xc1;
                code[len++] = 0x8e, code[len++] = 0xe1;
            }
        } else {
            if (k == 57 || k == 58) code[len++] = k == 57 ? 0x66 : 0x48;
            code[len++] = 0x0f, code[len++] = 3, code[len++] = k == 59 || k == 64 ? 0x16 : 0xd0;
        }
        code[len++] = 0xf4;
        u32 off = 0x18000 + k * 32;
        ram_write(c, 0x400000 + off, code, len);
        struct result {
            u64 r[16], rip, flags, fs, gs, cpl, exc, cr2, frame[6];
            Seg seg[6];
        } ref = {0};
        for (int pass = 0; pass < 2; pass++) {
            memset(c->r, 0, sizeof c->r);
            memset(c->seg, 0, sizeof c->seg);
            c->seg[1].sel = user ? 0x33 : 0x10, c->seg[2].sel = user ? 0x2b : 0x18;
            if (k == 54)
                c->seg[4].sel = 0x53, c->seg[0].sel = 0x2b;
            c->fsbase = c->gsbase = ~0ull;
            c->cpl = user ? 3 : 0, c->mode = 8;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = c->cr2 = 0;
            c->rip = CODE_VA + off;
            set_rflags(c, STATUS | (df ? DF : 0));
            c->r[RSP] = DATA_VA + 0x8800;
            c->r[RSI] = DATA_VA + 0x2800, c->r[RDI] = DATA_VA + 0x3800;
            c->r[RCX] = k < 48 && (k & 8) ? 0 : k < 48 && (k & 3) == 1 ? 2 : 5;
            memset(dpage(c, 2), 0x80, 4096);
            memset(dpage(c, 3), rep == 2 ? 1 : 0x80, 4096);
            memset(dpage(c, 3) + 2048 + (df ? -2 : 2)*n, rep == 2 ? 0x80 : 1, n);
            if (k >= 24 && k < 48 && (k & 8))
                c->r[RSI] = c->r[RDI] = DATA_VA + DATA_SZ;
            if (k == 48 || k == 49)
                c->r[k == 48 ? RSI : RDI] = DATA_VA + DATA_SZ - n, memset(dpage(c, 15) + 4096 - n, 0x80, n);
            if (k >= 50 && k < 54) {
                u64 frame[] = {handler, k == 52 ? 0x33 : k == 53 ? 0x70 : 0x10010, IF | DF | CF | PF | AF,
                               DATA_VA + 0x9000, k == 52 ? 0x2b : k == 51 ? 0 : 0x18};
                memcpy(dpage(c, 8) + 2048, frame, sizeof frame);
            }
            if (k >= 54) {
                c->r[RAX] = k == 55 ? 0x70 : k == 60 ? 0x18 : k == 61 ? 0 : k == 62 ? 0x70 : k == 63 ? 0x2b : 0x53;
                c->r[RDX] = ~0ull, c->r[RCX] = 0;
                *(u16 *)(dpage(c, 2) + 2048) = k == 54 ? 0x2b : 0x53;
            }
            if (k == 64) c->r[RSI] = DATA_VA + DATA_SZ;
            u64 before = c->ninterp;
            if (pass)
                jit_run(c);
            else
                while (!interp_step(c)) ;
            struct result got = {.rip = c->rip, .flags = get_rflags(c), .fs = c->fsbase, .gs = c->gsbase,
                                 .cpl = c->cpl, .exc = c->nexc, .cr2 = c->cr2};
            memcpy(got.r, c->r, sizeof got.r), memcpy(got.seg, c->seg, sizeof got.seg);
            if (fault) memcpy(got.frame, dpage(c, 8) + 2048 - 48, 48);
            if (!pass)
                ref = got;
            else if (memcmp(&ref, &got, sizeof got) || c->halted != 1 || c->nexc != fault ||
                     (!fault && c->ninterp - before != (user || k == 52)))
                printf("system case %d mismatch, rip %llx flags %llx exceptions %llu interpreted %llu\n",
                       k, c->rip, got.flags, c->nexc, c->ninterp - before), bad++;
        }
    }
    us = hlt_user = 0;
    tables(c);
    c->gdt = c->idt = c->tr = (Seg){0};
    memset(c->seg, 0, sizeof c->seg);
    c->fsbase = c->gsbase = 0;
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    mmu_reset(c);
    return bad;
}
// User and kernel page faults: an IDT[14] handler maps the missing page and returns. The handler is a translated
// kernel block on the second run, so the fault is delivered inside the VM; its state must match the interpreter.
/* REP MOVS between overlapping ranges, into a page that the guest makes writable in its #PF handler, as for copy on write: the fault
 * comes in the middle of a block, and what was copied before it must not be read again. */
static int check_rep_movs(CPU *c) {
    int bad = 0, cases = 0;
    static const s8 off[] = {1, 7, 8, 15, 16, 17, 24, 31, 32, 33, 40, 48, 56, 63, 64, 65, 100, -1, -8, -16, -40, -63, -64, -65, -100};
    static const u8 ops[4][4] = {{0xf3, 0xa4, 0xf4}, {0xf3, 0x66, 0xa5, 0xf4}, {0xf3, 0xa5, 0xf4}, {0xf3, 0x48, 0xa5, 0xf4}};
    u8 want[8192];
    u64 handler = CODE_VA + 0x1e000, ptva = DATA_VA + 31 * 4096 + 7 * 8, pte = 0x207063;
    u8 h[] = {0x49, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov r8, the page table entry's address
              0x49, 0xb9, 0, 0, 0, 0, 0, 0, 0, 0, // mov r9, its new value
              0x4d, 0x89, 0x08, 0x0f, 0x20, 0xd0, 0x0f, 0x01, 0x38, // mov [r8], r9; mov rax, cr2; invlpg [rax]
              0x48, 0x8d, 0x64, 0x24, 0x08, 0x48, 0xcf}; // lea rsp, [rsp+8]; iretq
    memcpy(h + 2, &ptva, 8), memcpy(h + 12, &pte, 8);
    ram_write(c, 0x41e000, h, sizeof h);
    u64 cr0 = c->cr0;
    c->cr0 |= 1 << 16; // WP
    for (u32 k = 0; k < sizeof off; k++)
        for (int lg = 0; lg < 4; lg++)
            for (int at = 0; at < 64; at += 8) { // where in a block of 64 bytes the page starts
                tables(c);
                u64 *pt = (u64 *)c->ram;
                pt[1536 + 6] = 0x206063, pt[1536 + 7] = 0x207021, pt[1536 + 31] = 0x3063; // 6 and 7 side by side; 7 is read-only
                u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
                memset(g, 0, 4096), memset(idt, 0, 4096);
                g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
                idt[28] = (handler & 0xffff) | 0x8e0000100000ull | (handler & 0xffff0000) << 32, idt[29] = handler >> 32;
                c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
                c->seg[1].sel = 0x10, c->seg[2].sel = 0x18;
                mmu_reset(c);
                u8 *m = c->ram + 0x206000;
                for (int j = 0; j < 8192; j++)
                    want[j] = m[j] = j * 7 + (j >> 8);
                int d = 4096 - 128 - at, s = d + off[k], n = 256 >> lg << lg;
                for (int j = 0; j < n; j += 1 << lg) {
                    u64 v = 0;
                    memcpy(&v, want + s + j, 1 << lg), memcpy(want + d + j, &v, 1 << lg);
                }
                ram_write(c, 0x41c000, ops[lg], 4);
                memset(c->r, 0, sizeof c->r);
                c->r[RCX] = n >> lg, c->r[RSI] = DATA_VA + 0x6000 + s, c->r[RDI] = DATA_VA + 0x6000 + d, c->r[RSP] = DATA_VA + 0x8ff0;
                c->cpl = 0, c->mode = 8, c->rip = CODE_VA + 0x1c000, c->irq = c->halted = c->nexc = 0;
                set_rflags(c, 2);
                jit_run(c);
                cases++;
                if (memcmp(m, want, 8192) || c->r[RCX] || c->r[RSI] != DATA_VA + 0x6000 + s + n || c->r[RDI] != DATA_VA + 0x6000 + d + n || c->nexc != 1)
                    if (bad++ < 5)
                        printf("REP MOVS%d: source %+d bytes from the destination, page at %d: wrong, %llu faults, rcx %llx\n", 1 << lg, off[k], at, c->nexc, c->r[RCX]);
            }
    c->cr0 = cr0;
    tables(c);
    mmu_reset(c);
    printf("REP MOVS with a page fault inside: %d cases, %d mismatches\n", cases, bad);
    return bad;
}
static int check_pf(CPU *c) {
    int bad = 0;
    u64 fault_va = DATA_VA + 0x10000, handler = CODE_VA + 0x1e000, code = CODE_VA + 0x1c000;
    u64 pte = (0x220000ull | 7), pat = 0x1122334455667788ull;
    u8 hcode[] = {
        0x49, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov r8, PTE alias
        0x49, 0xb9, 0, 0, 0, 0, 0, 0, 0, 0, // mov r9, PTE value
        0x4d, 0x89, 0x08,                   // mov [r8], r9
        0x9c, 0x59,                          // pushfq; pop rcx
        0x48, 0x8d, 0x64, 0x24, 0x08,       // lea rsp, [rsp+8]
        0x48, 0xcf};                         // iretq
    u64 ptva = DATA_VA + 31 * 4096 + 16 * 8, hval = pte;
    memcpy(hcode + 2, &ptva, 8), memcpy(hcode + 12, &hval, 8);
    u8 tcode[] = {
        0x48, 0xbf, 0, 0, 0, 0, 0, 0, 0, 0, // mov rdi, fault page
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, pattern
        0x48, 0x89, 0x07,                   // mov [rdi], rax (faults here)
        0x48, 0x8b, 0x17,                   // mov rdx, [rdi]
        0xf4};                               // hlt
    u64 fv = fault_va, pv = pat;
    memcpy(tcode + 2, &fv, 8), memcpy(tcode + 12, &pv, 8);
    ram_write(c, 0x41e000, hcode, sizeof hcode);
    ram_write(c, 0x41c000, tcode, sizeof tcode);
    us = 4, hlt_user = 1;
    struct result {
        u64 r[16], rip, flags, cr2, exc, mem;
        Seg seg[6];
        u64 cpl;
        u8 frame[48];
    } ref = {0};
    for (int user = 0; user < 2; user++) {
        for (int pass = 0; pass < 3; pass++) {
            tables(c);
            u64 *pt = (u64 *)c->ram;
            pt[1536 + 31] = 0x3000 | 3 | 220; // writable, accessible alias of the page table
            pt[1536 + 16] = 0;
            mmu_reset(c);
            u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
            memset(g, 0, 4096), memset(idt, 0, 4096);
            g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
            g[5] = 0x00cff3000000ffffull, g[6] = 0x00affb000000ffffull;
            idt[14 * 2] = (handler & 0xffff) | 0x8e0000100000ull | (handler & 0xffff0000) << 32;
            idt[14 * 2 + 1] = handler >> 32;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            c->tr.base = DATA_VA + 0x5004;
            *(u64 *)(dpage(c, 5) + 8) = DATA_VA + 0x9ff0;
            memset(c->r, 0, sizeof c->r), memset(c->seg, 0, sizeof c->seg);
            c->seg[1].sel = user ? 0x33 : 0x10, c->seg[2].sel = user ? 0x2b : 0x18;
            c->fsbase = c->gsbase = 0;
            c->cpl = user ? 3 : 0, c->mode = 8;
            set_rflags(c, STATUS | IF | DF | AC);
            c->rip = code;
            c->r[RSP] = DATA_VA + (user ? 0xdff0 : 0x8ff0);
            c->irq = c->halted = c->nexc = c->cr2 = 0;
            *(u64 *)(c->ram + 0x220000) = 0;
            u64 in0 = c->npf_in, fb0 = c->npf_fb;
            if (pass)
                jit_run(c);
            else
                while (!interp_step(c)) ;
            if (pass == 2 && (c->npf_in != in0 + 1 || c->npf_fb != fb0)) {
                printf("pf user %d was not delivered in the VM: in %llu fallback %llu\n", user,
                       (unsigned long long)(c->npf_in - in0), (unsigned long long)(c->npf_fb - fb0));
                bad++;
            }
            struct result got = {.rip = c->rip, .flags = get_rflags(c), .cr2 = c->cr2, .exc = c->nexc,
                                 .mem = *(u64 *)(c->ram + 0x220000), .cpl = c->cpl};
            memcpy(got.r, c->r, sizeof got.r), memcpy(got.seg, c->seg, sizeof got.seg);
            int page = user ? 9 : 8;
            memcpy(got.frame, dpage(c, page) + 0xff0 - 48, 48);
            if (!pass)
                ref = got;
            if (pass) {
                u64 *fr = (u64 *)got.frame;
                if (memcmp(&ref, &got, sizeof got) || c->halted != 1 || got.exc != 1 ||
                    got.rip != code + sizeof tcode || got.cr2 != fault_va ||
                    got.mem != pat || got.r[RDX] != pat ||
                    fr[0] != (u64)(user ? 6 : 2) || fr[1] != code + 20 ||
                    fr[2] != (user ? 0x33 : 0x10) || fr[4] != DATA_VA + (user ? 0xdff0 : 0x8ff0) ||
                    fr[5] != (user ? 0x2b : 0x18) ||
                    (fr[3] & (STATUS | IF | DF | 2)) != (STATUS | IF | DF | 2) ||
                    (got.r[RCX] & (IF | TF | NT)) || !(got.r[RCX] & DF) ||
                    (got.r[RCX] & STATUS) != STATUS)
                    printf("pf user %d pass %d mismatch: rip %llx exc %llu cr2 %llx rcflags %llx frame %llx %llx %llx %llx %llx %llx\n",
                           user, pass, got.rip, got.exc, got.cr2, got.r[RCX], fr[0], fr[1], fr[2], fr[3], fr[4], fr[5]), bad++;
            }
        }
    }
    us = hlt_user = 0;
    tables(c);
    c->gdt = c->idt = c->tr = (Seg){0};
    memset(c->seg, 0, sizeof c->seg);
    c->fsbase = c->gsbase = 0;
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    mmu_reset(c);
    return bad;
}
// Non-relocatable blocks sharing a PA under distinct VAs (Linux ASLR) must spread across hash buckets;
// relocatable blocks must share one bucket regardless of VA.
static int check_block_hash(void) {
    extern u32 jit_block_hash(u64 va, u64 pa, int cpl, int reloc);
    u64 pa = 0x12340000ull;
    u32 h_reloc = jit_block_hash(0x555500000000ull, pa, 3, 1);
    int bad = 0, seen = 0;
    u32 prev = 0;
    for (int i = 0; i < 64; i++) {
        u64 va = 0x555500000000ull + (u64)i * 0x100000ull;
        u32 hr = jit_block_hash(va, pa, 3, 1);
        if (hr != h_reloc)
            printf("block_hash reloc differed at va %llx: %u vs %u\n", va, hr, h_reloc), bad++;
        u32 h = jit_block_hash(va, pa, 3, 0);
        if (i && h != prev)
            seen++;
        prev = h;
    }
    if (seen < 48)
        printf("block_hash non-reloc collapsed across VAs: only %d/63 distinct steps\n", seen), bad++;
    return bad;
}
// A locked RMW instruction faulting on a missing page must report #PF error code bit 1 (write),
// even though ARM64 reports atomic data aborts as reads (vmfault.c decodes the faulting opcode).
static int check_lock_pf(CPU *c) {
    int bad = 0;
    u64 fault_va = DATA_VA + 0x10000, handler = CODE_VA + 0x1e400, code = CODE_VA + 0x1c400;
    u64 ptva = DATA_VA + 31 * 4096 + 16 * 8, pte = 0x220000ull | 7;
    u8 hcode[] = {
        0x48, 0x8b, 0x14, 0x24,             // mov rdx, [rsp] (#PF error code)
        0x49, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov r8, PTE alias
        0x49, 0xb9, 0, 0, 0, 0, 0, 0, 0, 0, // mov r9, PTE value
        0x4d, 0x89, 0x08,                   // mov [r8], r9
        0x48, 0x8d, 0x64, 0x24, 0x08,       // lea rsp, [rsp+8]
        0x48, 0xcf};                        // iretq
    memcpy(hcode + 6, &ptva, 8), memcpy(hcode + 16, &pte, 8);
    // Tests lock add qword [rdi], rax and lock cmpxchg [rdi], rax
    static const struct { const char *name; u8 insn[4]; int len; } cases[] = {
        {"lock add", {0xf0, 0x48, 0x01, 0x07}, 4},
        {"lock cmpxchg", {0xf0, 0x48, 0x0f, 0xb1}, 4}, // patched below with ModRM 0x07
    };
    ram_write(c, 0x41e400, hcode, sizeof hcode);
    for (int ci = 0; ci < 2; ci++) {
        u8 tcode[32];
        int k = 0;
        tcode[k++] = 0x48, tcode[k++] = 0xbf;
        memcpy(tcode + k, &fault_va, 8), k += 8; // mov rdi, fault_va
        memcpy(tcode + k, cases[ci].insn, cases[ci].len), k += cases[ci].len;
        if (ci == 1) tcode[k++] = 0x07;          // [rdi], rax
        tcode[k++] = 0xf4;                       // hlt
        ram_write(c, 0x41c400 + ci * 64, tcode, k);
        // pass 1 warms the translated handler (deliver_pf falls back to interp.c, which reports err 0 for locked reads);
        // pass 2 delivers the #PF inside the VM via vmfault.c and must report W/R = 1 (err 2).
        for (int pass = 1; pass < 3; pass++) {
            tables(c);
            u64 *pt = (u64 *)c->ram;
            pt[1536 + 31] = 0x3000 | 3 | 220;
            pt[1536 + 16] = 0;
            mmu_reset(c);
            u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
            memset(g, 0, 4096), memset(idt, 0, 4096);
            g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
            idt[14 * 2] = (handler & 0xffff) | 0x8e0000100000ull | (handler & 0xffff0000) << 32;
            idt[14 * 2 + 1] = handler >> 32;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            memset(c->r, 0, sizeof c->r), memset(c->seg, 0, sizeof c->seg);
            c->seg[1].sel = 0x10, c->seg[2].sel = 0x18;
            c->cpl = 0, c->mode = 8;
            set_rflags(c, 2);
            c->rip = code + ci * 64;
            c->r[RAX] = 1, c->r[RSP] = DATA_VA + 0x8ff0;
            c->irq = c->halted = c->nexc = c->cr2 = 0;
            *(u64 *)(c->ram + 0x220000) = 0;
            u64 in0 = c->npf_in, fb0 = c->npf_fb;
            jit_run(c);
            if (pass == 2 && (!c->halted || c->nexc != 1 || c->cr2 != fault_va || !(c->r[RDX] & 2) || (c->r[RDX] & 1) ||
                              c->npf_in != in0 + 1 || c->npf_fb != fb0)) {
                printf("lock pf %s pass %d bad: halted %d nexc %llu cr2 %llx err %llx in %llu fb %llu\n",
                       cases[ci].name, pass, c->halted, (unsigned long long)c->nexc, c->cr2, c->r[RDX],
                       (unsigned long long)(c->npf_in - in0), (unsigned long long)(c->npf_fb - fb0));
                bad++;
            }
        }
    }
    tables(c);
    c->gdt = c->idt = c->tr = (Seg){0};
    memset(c->seg, 0, sizeof c->seg);
    c->fsbase = c->gsbase = 0;
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    mmu_reset(c);
    return bad;
}
// A fault in a fused push run: push rbx; push rbp; call into a non-present stack page. The second push must fault
// with its own RIP and the RSP after the first push, both in the interpreter and in translated code.
static int check_stack_pf(CPU *c) {
    int bad = 0;
    u64 code = CODE_VA + 0x1a000, handler = CODE_VA + 0x1b000, old_rsp = DATA_VA + 0x11008;
    u64 rbv = 0x1122334455667788ull, rpv = 0x8877665544332211ull, recva = DATA_VA + 0x8000;
    u64 ptva = DATA_VA + 31 * 4096 + 16 * 8, hval = 0x220000ull | 7;
    u8 tcode[] = {0x53, 0x55, 0xe8, 0, 0, 0, 0, 0xf4}; // push rbx; push rbp; call $+5; hlt
    u8 hcode[] = {
        0x49, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov r8, record address
        0x4c, 0x8b, 0x0c, 0x24,             // mov r9, [rsp] (error)
        0x4d, 0x89, 0x08,                   // mov [r8], r9
        0x4c, 0x8b, 0x4c, 0x24, 0x08,       // mov r9, [rsp+8] (rip)
        0x4d, 0x89, 0x48, 0x08,             // mov [r8+8], r9
        0x4c, 0x8b, 0x4c, 0x24, 0x20,       // mov r9, [rsp+32] (rsp)
        0x4d, 0x89, 0x48, 0x20,             // mov [r8+32], r9
        0x49, 0xb9, 0, 0, 0, 0, 0, 0, 0, 0, // mov r9, PTE alias
        0x49, 0xba, 0, 0, 0, 0, 0, 0, 0, 0, // mov r10, PTE value
        0x4d, 0x89, 0x11,                   // mov [r9], r10
        0x9c, 0x59,                          // pushfq; pop rcx
        0x48, 0x8d, 0x64, 0x24, 0x08,       // lea rsp, [rsp+8]
        0x48, 0xcf};                         // iretq
    memcpy(hcode + 2, &recva, 8), memcpy(hcode + 37, &ptva, 8), memcpy(hcode + 47, &hval, 8);
    ram_write(c, 0x41a000, tcode, sizeof tcode);
    ram_write(c, 0x41b000, hcode, sizeof hcode);
    us = 4, hlt_user = 1;
    struct result {
        u64 r[16], rip, flags, cr2, exc, cpl;
        Seg seg[6];
        u64 rec_err, rec_rip, rec_rsp, st_rbx, st_rbp, st_ret;
    } ref = {0};
    for (int pass = 0; pass < 3; pass++) {
        tables(c);
        u64 *pt = (u64 *)c->ram;
        pt[1536 + 17] = 0x240000 | 3 | us;
        pt[1536 + 16] = 0;
        pt[1536 + 31] = 0x3000 | 3 | 220;
        mmu_reset(c);
        u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
        memset(g, 0, 4096), memset(idt, 0, 4096);
        g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
        g[5] = 0x00cff3000000ffffull, g[6] = 0x00affb000000ffffull;
        idt[14 * 2] = (handler & 0xffff) | 0x8e0000100000ull | (handler & 0xffff0000) << 32;
        idt[14 * 2 + 1] = handler >> 32;
        c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
        c->tr.base = DATA_VA + 0x5004;
        *(u64 *)(dpage(c, 5) + 8) = DATA_VA + 0x9ff0;
        memset(dpage(c, 8), 0, 64);
        memset(c->ram + 0x240000, 0, 64);
        memset(c->ram + 0x220000 + 0xf00, 0, 256);
        memset(c->r, 0, sizeof c->r), memset(c->seg, 0, sizeof c->seg);
        c->seg[1].sel = 0x33, c->seg[2].sel = 0x2b;
        c->fsbase = c->gsbase = 0;
        c->cpl = 3, c->mode = 8;
        set_rflags(c, STATUS | IF | DF | AC);
        c->rip = code;
        c->r[RSP] = old_rsp;
        c->r[RBX] = rbv, c->r[RBP] = rpv;
        c->irq = c->halted = c->nexc = c->cr2 = 0;
        u64 in0 = c->npf_in, fb0 = c->npf_fb;
        if (pass)
            jit_run(c);
        else
            while (!interp_step(c)) ;
        if (pass && (c->npf_in != in0 || c->npf_fb <= fb0)) {
            printf("stack pf pass %d was not handed to the host: in %llu fallback %llu\n", pass,
                   (unsigned long long)(c->npf_in - in0), (unsigned long long)(c->npf_fb - fb0));
            bad++;
        }
        u64 *rec = (u64 *)dpage(c, 8);
        struct result got = {.rip = c->rip, .flags = get_rflags(c), .cr2 = c->cr2, .exc = c->nexc, .cpl = c->cpl,
                             .rec_err = rec[0], .rec_rip = rec[1], .rec_rsp = rec[4],
                             .st_rbx = *(u64 *)(c->ram + 0x240000),
                             .st_rbp = *(u64 *)(c->ram + 0x220000 + 0xff8),
                             .st_ret = *(u64 *)(c->ram + 0x220000 + 0xff0)};
        memcpy(got.r, c->r, sizeof got.r), memcpy(got.seg, c->seg, sizeof got.seg);
        if (c->halted != 1 || got.exc != 1 || got.rip != code + 8 || got.cr2 != DATA_VA + 0x10ff8 ||
            got.rec_err != 0x06 || got.rec_rip != code + 1 || got.rec_rsp != DATA_VA + 0x11000 ||
            got.st_rbx != rbv || got.st_rbp != rpv || got.st_ret != code + 7 || got.r[RSP] != DATA_VA + 0x10ff0 ||
            (got.r[RCX] & (IF | TF | NT)) || !(got.r[RCX] & DF) || (got.r[RCX] & STATUS) != STATUS)
            printf("stack pf pass %d mismatch: rip %llx exc %llu cr2 %llx rsp %llx record %llx %llx %llx stack %llx %llx %llx\n",
                   pass, got.rip, got.exc, got.cr2, got.r[RSP], got.rec_err, got.rec_rip, got.rec_rsp, got.st_rbx, got.st_rbp, got.st_ret), bad++;
        if (!pass)
            ref = got;
        else if (memcmp(&ref, &got, sizeof got))
            printf("stack pf pass %d differs from the interpreter\n", pass), bad++;
    }
    us = hlt_user = 0;
    tables(c);
    c->gdt = c->idt = c->tr = (Seg){0};
    memset(c->seg, 0, sizeof c->seg);
    c->fsbase = c->gsbase = 0;
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    mmu_reset(c);
    return bad;
}
static int check_x87cw(CPU *c) {
    int bad = 0;
    static const u8 code[] = {0xd9, 0x2b, 0xd9, 0x7b, 2, 0xf4}; // fldcw [rbx]; fnstcw [rbx+2]; hlt
    static const struct { u16 cw, sw; } cases[] = {
        {0x037f, 0x0000}, {0x003f, 0x0001}, {0x037e, 0x0020}, {0x0d00, 0x0000}, {0x0000, 0x003f}, {0xffff, 0x0001}
    };
    ram_write(c, 0x416000, code, sizeof code);
    for (u32 k = 0; k < sizeof cases / sizeof *cases; k++) {
        u16 cw = cases[k].cw | 0x40, sw = cases[k].sw;
        if (sw & ~cw & 63)
            sw |= 0x8080; // newly unmasked, but FNSTCW must still execute
        for (int pass = 0; pass < 2; pass++) {
            u8 *p = dpage(c, 4);
            p[0] = cases[k].cw, p[1] = cases[k].cw >> 8;
            p[2] = p[3] = 0xa5;
            memset(c->r, 0, sizeof c->r);
            c->r[RBX] = DATA_VA + 0x4000;
            c->fcw = 0x37f, c->fsw = cases[k].sw;
            set_rflags(c, STATUS);
            c->cr0 &= ~12ull;
            c->rip = CODE_VA + 0x16000;
            c->halted = c->nexc = c->irq = 0;
            u64 before = c->ninterp, fl = get_rflags(c);
            if (pass)
                jit_run(c);
            else
                while (!interp_step(c)) ;
            if (c->fcw != cw || c->fsw != sw || (p[2] | p[3] << 8) != cw || get_rflags(c) != fl ||
                c->nexc || c->halted != 1 || c->rip != CODE_VA + 0x16000 + sizeof code || (pass && c->ninterp != before))
                printf("x87 control word case %u pass %d: want %x/%x, got %x/%x out %x, interpreted %llu\n",
                       k, pass, cw, sw, c->fcw, c->fsw, p[2] | p[3] << 8, c->ninterp - before), bad++;
        }
    }
    return bad;
}

static F80 x87_exact(double x) { // normal numbers and signed zeros in the remainder tests
    u64 bits;
    memcpy(&bits, &x, 8);
    int e = bits >> 52 & 0x7ff;
    return (F80){e ? (1ull << 63) | bits << 11 : 0, (bits >> 63 << 15) | (e ? e + 16383 - 1023 : 0)};
}

static int check_x87rem(CPU *c) {
    static const u8 code[] = {0xd9, 0xf8, 0xf4, 0xd9, 0xf5, 0xf4}; // fprem; hlt; fprem1; hlt
    static const struct Rem { int near; double a, b, r; int q, partial; } extra[] = {
        {0, 63.5, 8, 7.5, 7}, {0, -8, 2, -0.0, 4}, {1, -8, 2, -0.0, 4},
        {0, 0x1p70, 3, 1, 5, 1}, // C2 on the first step, then the low three quotient bits
    };
    enum { pairs = 2 * 64 * 15, edges = sizeof extra / sizeof *extra };
    int bad = 0;
    ram_write(c, 0x416100, code, sizeof code);
    c->cr0 &= ~12ull;
    for (int pass = 0; pass < 2; pass++) {
        int errors = 0;
        for (int k = 0; k < pairs + edges; k++) {
            struct Rem t;
            if (k < pairs) {
                int a = k / 2 / 15 + 1, b = k / 2 % 15 + 1, q = a / b, r = a % b;
                if ((k & 1) && (2 * r > b || (2 * r == b && (q & 1))))
                    q++, r -= b; // FPREM1 rounds the quotient to nearest even
                t = (struct Rem){k & 1, a, b, r, q};
            } else
                t = extra[k - pairs];
            F80 want = x87_exact(t.r);
            u16 sw = (t.q & 4 ? 0x100 : 0) | (t.q & 2 ? 0x4000 : 0) | (t.q & 1 ? 0x200 : 0);
            c->st[0] = x87_exact(t.a), c->st[1] = x87_exact(t.b);
            c->fcw = 0x37f, c->fsw = 0x4300, c->ftw = 3;
            u64 rip = CODE_VA + 0x16100 + t.near * 3, before = c->ninterp;
            for (int step = 0; step <= t.partial; step++) {
                c->rip = rip;
                c->halted = c->nexc = c->irq = 0;
                if (pass)
                    jit_run(c);
                else
                    while (!interp_step(c)) ;
                if (c->halted != 1 || c->nexc || c->rip != rip + 3 || (pass && c->ninterp != before) ||
                    (step < t.partial ? !(c->fsw & 0x400) : c->fsw != sw || memcmp(&c->st[0], &want, sizeof want))) {
                    if (errors++ < 8)
                        printf("%s fprem%s %g / %g step %d: %x:%llx sw %x, want %g sw %x, interpreted %llu\n",
                               pass ? "jit" : "interp", t.near ? "1" : "", t.a, t.b, step, c->st[0].se, c->st[0].m,
                               c->fsw, t.r, step < t.partial ? 0x400 : sw, c->ninterp - before);
                    break;
                }
            }
        }
        printf("FPREM/FPREM1 in the %s: %d integer cases and %d edge cases, %d mismatches\n",
               pass ? "JIT" : "interpreter", pairs, edges, errors);
        bad += errors;
    }
    return bad;
}

static void jit_reset_user(CPU *c) { // undo a user-mode test's page tables and CPU state
    us = hlt_user = 0;
    tables(c);
    c->gdt = c->idt = c->tr = (Seg){0};
    memset(c->seg, 0, sizeof c->seg);
    c->fsbase = c->gsbase = 0;
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    mmu_reset(c);
}

// A separate HLT for each vector. The kernel stack ends at the same address for either CPL.
static const u64 fp_handler = CODE_VA + 0x1f000;
static void fp_tables(CPU *c) {
    us = 4, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
    memset(g, 0, 4096), memset(idt, 0, 4096);
    g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
    g[5] = 0x00cff3000000ffffull, g[6] = 0x00affb000000ffffull;
    for (int v = 0; v <= 16; v++) {
        u64 h = fp_handler + v;
        idt[2 * v] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32;
        idt[2 * v + 1] = h >> 32;
        c->ram[0x41f000 + v] = 0xf4;
    }
    c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
    c->tr.base = DATA_VA + 0x5004;
    *(u64 *)(dpage(c, 5) + 8) = DATA_VA + 0x8800;
}
static void fp_start(CPU *c, int user, u64 rip) {
    memset(c->r, 0, sizeof c->r), memset(c->seg, 0, sizeof c->seg);
    c->seg[1].sel = user ? 0x33 : 0x10, c->seg[2].sel = user ? 0x2b : 0x18;
    c->cpl = user ? 3 : 0, c->mode = 8;
    mmu_set_cpl(c);
    c->r[RSP] = DATA_VA + (user ? 0x9800 : 0x8800);
    memset(dpage(c, 8) + 2048 - 48, 0, 48);
    c->cr2 = 0x12345678;
    set_rflags(c, STATUS | IF);
    c->rip = rip;
    c->halted = c->nexc = c->irq = 0;
}

// Pending unmasked x87 exception before a waiting x87 instruction (#MF), plus CR0.NE=0 and non-waiting controls.
static int check_x87mf(CPU *c) {
    enum { MP = 2, EM = 4, TS = 8, NE = 32, MF = 16 };
    enum { WAIT = 1, CLEARED, RESET, UNMASKED };
    int bad = 0, count = 0;
    static const struct {
        u8 code[12];
        int len;
        u16 cw, sw;
        int cr0, vec, fault_off, wait;
    } cases[] = {
        // fadd st0, st1 with pending unmasked IE (CR0.NE=1 -> #MF at offset 0)
        {{0xd8, 0xc1, 0xf4}, 3, 0x037e, 0x8081, MP | NE, MF},
        // fld qword [rbx] with pending unmasked ZE (CR0.NE=1 -> #MF at offset 0)
        {{0xdd, 0x03, 0xf4}, 3, 0x037b, 0x8084, MP | NE, MF},
        // fstp qword [rbx] with pending unmasked OE (CR0.NE=1 -> #MF at offset 0)
        {{0xdd, 0x1b, 0xf4}, 3, 0x0377, 0x8088, MP | NE, MF},
        // fldcw unmasks IE then fadd st0, st1 traps #MF at offset 2
        {{0xd9, 0x2b, 0xd8, 0xc1, 0xf4}, 5, 0x037f, 0x0001, MP | NE, MF, 2, UNMASKED},
        {{0xd9, 0x2b, 0xd9, 0xd0, 0xf4}, 5, 0x037f, 0x0001, MP | NE, MF, 2, UNMASKED}, // fldcw; fnop
        // non-waiting fnstcw [rbx+2] with pending unmasked IE must NOT trap
        {{0xd9, 0x7b, 0x02, 0xf4}, 4, 0x037e, 0x8081, MP | NE, 0, 0, WAIT},
        {{0xdd, 0x7b, 0x02, 0xf4}, 4, 0x037e, 0x8081, MP | NE, 0, 0, WAIT}, // fnstsw [rbx+2]
        // non-waiting fnclex clears exceptions and must NOT trap
        {{0xdb, 0xe2, 0xf4}, 3, 0x037e, 0x8081, MP | NE, 0, 0, CLEARED},
        {{0xdb, 0xe3, 0xf4}, 3, 0x037e, 0x8081, MP | NE, 0, 0, RESET}, // fninit
        // non-waiting fnstsw ax must NOT trap
        {{0xdf, 0xe0, 0xf4}, 3, 0x037e, 0x8081, MP | NE, 0, 0, WAIT},
        // fld qword [rcx + 0x7000000] (not mapped) with pending unmasked IE: #MF, not #PF
        {{0xdd, 0x81, 0, 0, 0, 7, 0xf4}, 7, 0x037e, 0x8081, MP | NE, MF},
        // waiting fadd st0, st1 with CR0.NE=0 must NOT trap #MF
        {{0xd8, 0xc1, 0xf4}, 3, 0x037e, 0x8081, MP, 0},
        // x87 code; mov cr0, rax; or rax, 8; jmp rcx (to the start): the third round, with TS set, raises #NM
        {{0xdd, 0x03, 0x0f, 0x22, 0xc0, 0x48, 0x83, 0xc8, 0x08, 0xff, 0xe1}, 11, 0x037f, 0, MP | NE, V_NM}, // fld qword [rbx]
        {{0xdd, 0x13, 0x0f, 0x22, 0xc0, 0x48, 0x83, 0xc8, 0x08, 0xff, 0xe1}, 11, 0x037f, 0, MP | NE, V_NM}, // fst qword [rbx]
        {{0xd9, 0xc9, 0x0f, 0x22, 0xc0, 0x48, 0x83, 0xc8, 0x08, 0xff, 0xe1}, 11, 0x037f, 0, MP | NE, V_NM}, // fxch st1
        {{0xd9, 0x7b, 0x02, 0x0f, 0x22, 0xc0, 0x48, 0x83, 0xc8, 0x08, 0xff, 0xe1}, 12, 0x037f, 0, MP | NE, V_NM}, // fnstcw [rbx+2]
        // FWAIT checks MP with TS, ignores EM and only delivers a pending #MF with NE set.
        {{0x9b, 0xf4}, 2, 0x037f, 0, MP | NE, 0, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037f, 4, MP | NE, 0, 0, WAIT}, // masked ZE
        {{0x9b, 0xf4}, 2, 0x037f, 0, MP | EM | NE, 0, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037f, 0, MP | TS | NE, V_NM, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037f, 0, TS | NE, 0, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037b, 0x8084, MP | NE, MF, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037b, 0x8084, MP | TS | NE, V_NM, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037b, 0x8084, TS | NE, MF, 0, WAIT},
        {{0x9b, 0xf4}, 2, 0x037b, 0x8084, MP, 0, 0, WAIT},
        {{0xdf, 0xe0, 0x9b, 0xf4}, 4, 0x037b, 0x8084, MP | NE, MF, 2, WAIT}, // fnstsw ax; fwait
        {{0xdb, 0xe2, 0x9b, 0xf4}, 4, 0x037b, 0x8084, MP | NE, 0, 0, CLEARED}, // fnclex; fwait
        {{0x9b, 0xdb, 0xe2, 0xf4}, 4, 0x037b, 0x8084, MP | NE, MF, 0, WAIT}, // fwait; fnclex
        {{0xf0, 0x9b, 0xf4}, 3, 0x037b, 0x8084, MP | TS | NE, V_UD, 0, WAIT}, // lock fwait
    };
    fp_tables(c);
    F80 init[8] = {{0x8000000000000000ull, 0x3fff}, {0x8000000000000000ull, 0x4000}};
    for (int j = 2; j < 8; j++)
        init[j] = (F80){0x1122334455667700ull + j, (u16)(0x3ff0 + j)};
    u64 fip = CODE_VA + 0x100, fdp = DATA_VA + 0x3000;
    for (u32 k = 0; k < sizeof cases / sizeof *cases; k++) {
        u64 code = CODE_VA + 0x16200;
        ram_write(c, 0x416200, cases[k].code, cases[k].len);
        struct {
            u64 r[16], fl, rip, nexc, fip, fdp;
            F80 st[8];
            u16 fcw, fsw;
            u8 ftw;
            u64 frame[5];
            u8 mem[16];
            int halted;
        } ref = {0}, got = {0};
        for (int pass = 0; pass < (cases[k].wait ? 4 : 2); pass++) {
            int user = pass >= 2, vec = cases[k].vec;
            u8 *p = dpage(c, 4);
            memset(p, 0, 16);
            u16 new_cw = 0x037e;
            double one = 1.0;
            memcpy(p, &new_cw, 2);
            if (k == 1)
                memcpy(p, &one, 8);
            p[2] = p[3] = 0xa5;
            fp_start(c, user, code);
            c->cr0 = (c->cr0 & ~(u64)(MP | EM | TS | NE)) | cases[k].cr0;
            c->r[RAX] = c->cr0, c->r[RCX] = code;
            c->r[RBX] = DATA_VA + 0x4000;
            c->fcw = cases[k].cw, c->fsw = cases[k].sw, c->ftw = 0x03;
            c->fip = fip, c->fdp = fdp;
            memcpy(c->st, init, sizeof init);
            if (pass & 1)
                jit_run(c);
            else
                while (!interp_step(c)) ;
            got = (typeof(got)){.fl = get_rflags(c), .rip = c->rip, .nexc = c->nexc, .fip = c->fip, .fdp = c->fdp,
                                .fcw = c->fcw, .fsw = c->fsw, .ftw = c->ftw, .halted = c->halted};
            memcpy(got.r, c->r, sizeof got.r);
            memcpy(got.st, c->st, sizeof got.st);
            memcpy(got.frame, dpage(c, 8) + 2048 - 40, 40);
            memcpy(got.mem, p, 16);
            int reset = cases[k].wait == RESET, unmasked = cases[k].wait == UNMASKED;
            u16 cw = reset ? 0x37f : unmasked ? new_cw : cases[k].cw;
            u16 sw = reset || cases[k].wait == CLEARED ? 0 : unmasked ? 0x8081 : cases[k].sw;
            const u8 *op = cases[k].code;
            count++;
            if (!(pass & 1))
                ref = got;
            if (memcmp(&ref, &got, sizeof got) || got.nexc != !!vec || got.halted != 1 || c->cr2 != 0x12345678 ||
                got.rip != (vec ? fp_handler + vec + 1 : code + cases[k].len) ||
                (vec && got.frame[0] != code + cases[k].fault_off) ||
                (op[0] == 0xdf && (u16)got.r[RAX] != sw) ||
                (!vec && op[1] == 0x7b && (p[2] | p[3] << 8) != (op[0] == 0xd9 ? cw : sw)) ||
                (cases[k].wait && (got.fcw != cw || got.fsw != sw || got.ftw != (reset ? 0 : 3) ||
                                   got.fip != (reset ? 0 : fip) || got.fdp != (reset ? 0 : fdp) || memcmp(got.st, init, sizeof init)))) {
                printf("x87 case %u cpl%d mismatch: exc %llu/%llu (want vector %d) rip %llx/%llx frame_rip %llx cw/sw/tw %x/%x/%x vs %x/%x/%x\n",
                       k, user ? 3 : 0, (unsigned long long)ref.nexc, (unsigned long long)got.nexc, vec,
                       (unsigned long long)ref.rip, (unsigned long long)got.rip, (unsigned long long)got.frame[0],
                       ref.fcw, ref.fsw, ref.ftw, got.fcw, got.fsw, got.ftw);
                bad++;
            }
        }
    }
    // Reuse the very same block with a masked exception, a pending one, then a cleared one.
    static const struct { const char *name; u8 op[4], len, width; } ops[] = {
        {"fldcw", {0xd9, 0x2b, 0xf4}, 3}, {"fnop", {0xd9, 0xd0, 0xf4}, 3},
        {"fldenv14", {0x66, 0xd9, 0x23, 0xf4}, 4, 2}, {"fldenv28", {0xd9, 0x23, 0xf4}, 3, 4}
    };
    static const struct { u16 cw, sw; int cr0, vec, unmapped; } states[] = {
        {0x37f, 1, NE}, {0x37e, 0x8081, NE, MF}, {0x37e, 0, NE}, {0x37e, 0x8081, 0},
        {0x37e, 0x8081, NE, MF, 1}, {0x37e, 0x8081, NE | TS, V_NM, 1}, {0x37e, 0x8081, NE | EM, V_NM, 1}
    };
    for (u32 k = 0; k < sizeof ops / sizeof *ops; k++) {
        int w = ops[k].width, nop = ops[k].op[1] == 0xd0;
        u64 code = CODE_VA + 0x16500 + k * 16;
        ram_write(c, 0x416500 + k * 16, ops[k].op, ops[k].len);
        for (int pass = 0; pass < 4; pass++)
            for (u32 j = 0; j < sizeof states / sizeof *states; j++) {
                int user = pass >= 2, vec = states[j].vec;
                u8 *p = dpage(c, 4);
                memset(p, 0, 28);
                memcpy(p, &(u16){0x77f}, 2);
                if (w) {
                    memcpy(p + w, &(u16){0x2800}, 2);
                    memcpy(p + w * 2, &(u16){0xfffc}, 2);
                    memcpy(p + w * 3, &(u32){0x1234}, w);
                    memcpy(p + w * 5, &(u32){0xabcd}, w);
                }
                fp_start(c, user, code);
                c->cr0 = (c->cr0 & ~(u64)(EM | TS | NE)) | states[j].cr0;
                c->r[RBX] = DATA_VA + (states[j].unmapped ? 0x10000 : 0x4000);
                c->fcw = states[j].cw, c->fsw = states[j].sw, c->ftw = 3;
                c->fip = fip, c->fdp = fdp;
                memcpy(c->st, init, sizeof init);
                u64 before = c->ninterp;
                if (pass & 1) jit_run(c);
                else while (!interp_step(c)) ;
                u64 frame = *(u64 *)(dpage(c, 8) + 2048 - 40);
                u16 sw = vec || nop ? states[j].sw : w ? 0x2800 : states[j].sw & ~0x8080;
                int env = w && !vec;
                if (c->nexc != !!vec || c->halted != 1 || c->cr2 != 0x12345678 ||
                    c->rip != (vec ? fp_handler + vec + 1 : code + ops[k].len) || (vec && frame != code) ||
                    c->fcw != (vec || nop ? states[j].cw : 0x77f) || ((c->fsw ^ sw) & (nop && !vec ? ~0x4700 : 0xffff)) ||
                    c->ftw != (env ? 1 : 3) || memcmp(c->st, init, sizeof init) ||
                    c->fip != (env ? 0x1234 : nop && !vec ? code : fip) || c->fdp != (env ? 0xabcd : fdp) ||
                    ((pass & 1) && !w && !vec && !(states[j].sw & 0x80) && c->ninterp - before != (u64)user))
                    printf("%s %s cpl%d state %u: want vector %d, rip %llx frame %llx cr2 %llx cw/sw/tw %x/%x/%x ip/dp %llx/%llx interpreted %llu\n",
                           pass & 1 ? "jit" : "interp", ops[k].name, user * 3, j, vec, c->rip, frame, c->cr2, c->fcw,
                           c->fsw, c->ftw, c->fip, c->fdp, c->ninterp - before), bad++;
                count++;
            }
    }
    printf("x87 pending exceptions: %d runs, %d mismatches\n", count, bad);
    c->cr0 &= ~12ull;
    jit_reset_user(c);
    return bad;
}

static int check_x87env(CPU *c) {
    enum { FLDENV, FRSTOR, FNSTENV, FNSAVE, FNINIT };
    static const u8 code[][4] = {
        {0x66, 0xd9, 0x23, 0xf4}, {0x66, 0xdd, 0x23, 0xf4}, // fldenv / frstor [rbx]
        {0x66, 0xd9, 0x33, 0xf4}, {0x66, 0xdd, 0x33, 0xf4}, // fnstenv / fnsave [rbx]
        {0x66, 0xdb, 0xe3, 0xf4},
    };
    int bad = 0;
    u64 ip = 0x123489abcdefull, dp = 0x5678fedcba98ull;
    c->fip = ip, c->fdp = dp;
    cpu_reset(c);
    if (c->fip || c->fdp)
        printf("cpu_reset left x87 pointers %llx/%llx\n", c->fip, c->fdp), bad++;
    c->cr0 |= CR0_PG;
    mmu_reset(c);
    F80 st[8], other[8];
    for (int j = 0; j < 8; j++)
        st[j] = (F80){0x8000000000000001ull + j, (u16)(0x3fff + j)};
    st[1] = (F80){0, 0}, st[3] = (F80){1ull << 63, 0x7fff};
    memset(other, 0xa5, sizeof other);
    // TOP 5, FTW 0x5a: physical slots 1 zero, 3 special, 4 and 6 valid. The data follows in logical order.
    u16 cw = 0x077e, sw = (5 << 11) | 0x4100, tags = 0xccb7;
    u16 env16[] = {cw, sw, tags, (u16)ip, 0, (u16)dp, 0};
    u32 env32[] = {0xffff0000 | cw, 0xffff0000 | sw, 0xffff0000 | tags, (u32)ip, 0, (u32)dp, 0xffff0000};
    for (int w = 2; w <= 4; w += 2) {
        int h = 7 * w, skip = w == 4;
        u64 mask = w == 2 ? 0xffff : 0xffffffff;
        for (int k = FLDENV; k <= FNINIT; k++) {
            int load = k == FLDENV || k == FRSTOR, reset = k == FNSAVE || k == FNINIT;
            u8 image[109], got[109]; // one extra byte to catch an overrun
            memset(image, 0xa5, sizeof image);
            if (k != FNINIT)
                memcpy(image, w == 2 ? (void *)env16 : (void *)env32, h);
            if (k == FRSTOR || k == FNSAVE)
                for (int j = 0; j < 8; j++)
                    memcpy(image + h + j * 10, &st[(5 + j) & 7], 10);
            ram_write(c, 0x416300, code[k] + skip, 4 - skip);
            for (int pass = 0; pass < 2; pass++) {
                u8 *a = dpage(c, 4) + 4096 - 9, *b = dpage(c, 5); // split the header across scattered pages
                memset(got, 0xa5, sizeof got);
                memcpy(a, load ? image : got, 9), memcpy(b, (load ? image : got) + 9, sizeof got - 9);
                c->r[RBX] = DATA_VA + 0x5000 - 9;
                c->fcw = load ? 0x37f : cw, c->fsw = load ? 0 : sw, c->ftw = load ? 0 : 0x5a;
                c->fip = load ? ~0ull : ip, c->fdp = load ? ~0ull : dp;
                memcpy(c->st, load ? other : st, sizeof st);
                c->rip = CODE_VA + 0x16300;
                c->halted = c->nexc = c->irq = 0;
                u64 before = c->ninterp;
                if (pass)
                    jit_run(c);
                else
                    while (!interp_step(c)) ;
                memcpy(got, a, 9), memcpy(got + 9, b, sizeof got - 9);
                if (c->halted != 1 || c->nexc || c->rip != CODE_VA + 0x16300 + 4 - skip ||
                    (pass && k == FNINIT && c->ninterp != before) || memcmp(got, image, sizeof image) ||
                    c->fcw != (reset ? 0x37f : k == FNSTENV ? cw | 63 : cw) || c->fsw != (reset ? 0 : sw) ||
                    c->ftw != (reset ? 0 : 0x5a) || memcmp(c->st, k == FLDENV ? other : st, sizeof st) ||
                    c->fip != (reset ? 0 : load ? ip & mask : ip) || c->fdp != (reset ? 0 : load ? dp & mask : dp))
                    printf("%s x87 env %02x %02x (%d bytes): cw/sw/tw %x/%x/%x ip/dp %llx/%llx\n",
                           pass ? "jit" : "interp", code[k][1], code[k][2], h, c->fcw, c->fsw, c->ftw, c->fip, c->fdp), bad++;
            }
        }
    }
    return bad;
}

// x87 loads and stores crossing from page 15 (mapped) into page 16 (unmapped):
// after #PF, x87 state (stack, TOP, tags, cw/sw) and RIP must match the interpreter (unchanged stack).
static int check_x87pf(CPU *c) {
    int bad = 0;
    static const struct {
        u8 code[8];
        int len;
        u64 addr;
        int is_wr, env;
    } cases[] = {
        {{0xd9, 0x03, 0xf4}, 3, DATA_VA + 0xfffd, 0}, // fld m32
        {{0xdd, 0x03, 0xf4}, 3, DATA_VA + 0xfffc, 0}, // fld m64
        {{0xdb, 0x2b, 0xf4}, 3, DATA_VA + 0xfffa, 0}, // fld m80
        {{0xdf, 0x2b, 0xf4}, 3, DATA_VA + 0xfffe, 0}, // fild m64
        {{0xd9, 0x13, 0xf4}, 3, DATA_VA + 0xfffe, 1}, // fst m32
        {{0xdd, 0x1b, 0xf4}, 3, DATA_VA + 0xfffc, 1}, // fstp m64
        {{0xdb, 0x3b, 0xf4}, 3, DATA_VA + 0xfff8, 1}, // fstp m80
        {{0xdb, 0x1b, 0xf4}, 3, DATA_VA + 0xfffd, 1}, // fistp m32
        {{0xd9, 0x2b, 0xf4}, 3, DATA_VA + 0xffff, 0, 1}, // fldcw m16
        {{0xd9, 0x3b, 0xf4}, 3, DATA_VA + 0xffff, 1, 1}, // fnstcw m16
        {{0xdd, 0x3b, 0xf4}, 3, DATA_VA + 0xffff, 1, 1}, // fnstsw m16
        {{0xd9, 0x23, 0xf4}, 3, DATA_VA + 0xfff9, 0, 1}, // fldenv
        {{0xd9, 0x33, 0xf4}, 3, DATA_VA + 0xfff9, 1, 1}, // fnstenv
        {{0xdd, 0x23, 0xf4}, 3, DATA_VA + 0xffc0, 0, 1}, // frstor: fault in register data
        {{0xdd, 0x33, 0xf4}, 3, DATA_VA + 0xffc0, 1, 1}, // fnsave
        {{0x66, 0xd9, 0x23, 0xf4}, 4, DATA_VA + 0xfff9, 0, 1},
        {{0x66, 0xd9, 0x33, 0xf4}, 4, DATA_VA + 0xfff9, 1, 1},
        {{0x66, 0xdd, 0x23, 0xf4}, 4, DATA_VA + 0xffc0, 0, 1},
        {{0x66, 0xdd, 0x33, 0xf4}, 4, DATA_VA + 0xffc0, 1, 1},
    };
    fp_tables(c); // page 16 is unmapped
    for (u32 k = 0; k < sizeof cases / sizeof *cases; k++) {
        u64 code = CODE_VA + 0x16400;
        ram_write(c, 0x416400, cases[k].code, cases[k].len);
        F80 init_st[8];
        for (int j = 0; j < 8; j++)
            init_st[j] = (F80){0x8000000000000000ull + j * 0x0102030405060708ull, (u16)(0x3fff + j)};
        u16 init_cw = cases[k].env ? 0x077e : 0x037f, init_sw = (3 << 11) | 0x0100;
        u8 init_tw = 0x5a;
        u64 ip = CODE_VA + 0x1234, dp = DATA_VA + 0x4321;
        struct {
            u64 r[16], fl, rip, cr2, nexc;
            F80 st[8];
            u16 fcw, fsw;
            u8 ftw;
            u64 frame[6];
            u8 tail[16];
            int halted;
        } ref = {0}, got = {0};
        for (int pass = 0; pass < 2; pass++) {
            u8 *p15 = dpage(c, 15) + 4096 - 16;
            memset(p15, 0xa5, 16);
            fp_start(c, 0, code);
            c->cr0 &= ~12ull;
            c->r[RBX] = cases[k].addr;
            memcpy(c->st, init_st, sizeof init_st);
            c->fcw = init_cw, c->fsw = init_sw, c->ftw = init_tw;
            c->fip = ip, c->fdp = dp;
            c->cr2 = 0;
            if (pass)
                jit_run(c);
            else
                while (!interp_step(c)) ;
            got = (typeof(got)){.fl = get_rflags(c), .rip = c->rip, .cr2 = c->cr2, .nexc = c->nexc,
                                .fcw = c->fcw, .fsw = c->fsw, .ftw = c->ftw, .halted = c->halted};
            memcpy(got.r, c->r, sizeof got.r);
            memcpy(got.st, c->st, sizeof got.st);
            memcpy(got.frame, dpage(c, 8) + 2048 - 48, 48);
            memcpy(got.tail, p15, 16);
            if (cases[k].env && (c->fip != ip || c->fdp != dp || c->fsw != init_sw))
                printf("x87 #PF case %u pass %d changed ip/dp/sw: %llx/%llx/%x\n", k, pass, c->fip, c->fdp, c->fsw), bad++;
            if (!pass)
                ref = got;
            else if (memcmp(&ref, &got, sizeof got) || got.nexc != 1 || !got.halted || got.rip != fp_handler + V_PF + 1 ||
                     got.cr2 != DATA_VA + 0x10000 || got.frame[0] != (u64)cases[k].is_wr * 2 || got.frame[1] != code ||
                     got.fcw != init_cw || (got.fsw & 0x3800) != (init_sw & 0x3800) || got.ftw != init_tw ||
                     memcmp(got.st, init_st, sizeof init_st)) {
                printf("x87 #PF case %u mismatch: exc %llu/%llu cr2 %llx/%llx rip %llx/%llx cw/sw/tw %x/%x/%x vs %x/%x/%x\n",
                       k, (unsigned long long)ref.nexc, (unsigned long long)got.nexc,
                       (unsigned long long)ref.cr2, (unsigned long long)got.cr2,
                       (unsigned long long)ref.frame[1], (unsigned long long)got.frame[1],
                       ref.fcw, ref.fsw, ref.ftw, got.fcw, got.fsw, got.ftw);
                bad++;
            }
        }
    }
    jit_reset_user(c);
    return bad;
}

// Local RNG for x87-heavy sequences and extra x87 state so non-x87 seeds stay unchanged.
static u64 xrng_s = 0x123456789abcdef1ull;
static inline u64 xrnd(void) {
    xrng_s ^= xrng_s << 13;
    xrng_s ^= xrng_s >> 7;
    xrng_s ^= xrng_s << 17;
    return xrng_s * 0x2545F4914F6CDD1Dull >> 3 ^ xrng_s >> 40;
}
static inline u32 xrn(u32 n) { return xrnd() % n; }
static u64 x87_stat[8];
static u64 x87_heavy_cnt;

static const u32 x87_f32[] = {
    0x00000000, 0x80000000, // +0, -0
    0x3f800000, 0xbf800000, // +1, -1
    0x3f000000, 0xbfc00000, // 0.5, -1.5
    0x40500000, 0x4f800000, // 3.25, 2^32
    0x7f7fffff, 0xff7fffff, // +-FLT_MAX
    0x00800000, 0x80800000, // +-smallest normal
    0x00000001, 0x80000001, // +-smallest denormal
    0x007fffff, 0x807fffff, // +-largest denormal
    0x7f800000, 0xff800000, // +-Inf
    0x7fc00001, 0xffc00000, // qNaN
    0x7f800001, 0xff800001, // sNaN
};
static const u64 x87_f64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, // +0, -0
    0x3ff0000000000000ull, 0xbff0000000000000ull, // +1, -1
    0x3fe0000000000000ull, 0xbff8000000000000ull, // 0.5, -1.5
    0x4004000000000000ull, 0x41dfffffffc00000ull, // 2.5, 2147483647.5
    0xc1e0000000200000ull, 0x43e0000000000000ull, // -2147483649.0, 2^63
    0x7fefffffffffffffull, 0xffefffffffffffffull, // +-DBL_MAX
    0x0010000000000000ull, 0x8010000000000000ull, // +-smallest normal
    0x0000000000000001ull, 0x8000000000000001ull, // +-smallest denormal
    0x000fffffffffffffull, 0x800fffffffffffffull, // +-largest denormal
    0x7ff0000000000000ull, 0xfff0000000000000ull, // +-Inf
    0x7ff8000000000001ull, 0xfff8000000000000ull, // qNaN
    0x7ff0000000000001ull, 0xfff0000000000001ull, // sNaN
};
static const F80 x87_f80[] = {
    {0x0000000000000000ull, 0x0000}, // +0
    {0x0000000000000000ull, 0x8000}, // -0
    {0x8000000000000000ull, 0x3fff}, // +1
    {0x8000000000000000ull, 0xbfff}, // -1
    {0xc000000000000000ull, 0x3fff}, // +1.5
    {0xc90fdaa22168c235ull, 0x4000}, // pi
    {0x8000000000000000ull, 0x403e}, // 2^63
    {0x8000000000000000ull, 0xc03e}, // -2^63
    {0xffffffffffffffffull, 0x7ffe}, // max normal
    {0x8000000000000000ull, 0x0001}, // min normal
    {0x0000000000000001ull, 0x0000}, // min denormal
    {0x7fffffffffffffffull, 0x8000}, // -max denormal
    {0x8000000000000000ull, 0x0000}, // pseudo-denormal
    {0x8000000000000000ull, 0x7fff}, // +Inf
    {0x8000000000000000ull, 0xffff}, // -Inf
    {0xc000000000000001ull, 0x7fff}, // qNaN
    {0xc000000000000000ull, 0xffff}, // -indefinite qNaN
    {0x8000000000000001ull, 0x7fff}, // sNaN
    {0x8000000000000001ull, 0xffff}, // -sNaN
};
static const s64 x87_i64[] = {
    0, 1, -1, 2, -2, 7, 127, -128,
    32767, -32768, 65535, -65536,
    0x7fffffff, -0x80000000LL, 0x00ffffff, -0x01000000,
    9007199254740991LL, -9007199254740992LL,
    1000000000000000000LL, -1000000000000000000LL,
    INT64_MAX, INT64_MIN,
};
static void x87_fill_mem(u8 *init) {
    // RBX range [0x3c00, 0x47ff]: m32 floats (avoid [0x4800, 0x4dff] reserved for FXSAVE/FXRSTOR)
    for (int o = 0x3c00; o < 0x4800; o += 4) {
        u32 v = x87_f32[xrn(sizeof x87_f32 / sizeof *x87_f32)];
        memcpy(init + o, &v, 4);
    }
    // Keep FXSAVE slot's MXCSR valid just in case
    u32 mx = 0x1f80;
    for (int o = 0x4800; o < 0x4c00; o += 16)
        memcpy(init + o + 24, &mx, 4);
    // RSI range [0x4e00, 0x57ff]: m64 doubles
    for (int o = 0x4e00; o < 0x5800; o += 8) {
        u64 v = x87_f64[xrn(sizeof x87_f64 / sizeof *x87_f64)];
        memcpy(init + o, &v, 8);
    }
    // RDI range [0x5c00, 0x67ff]: m16/m32/m64 integers
    for (int o = 0x5c00; o < 0x6800; o += 8) {
        s64 v = x87_i64[xrn(sizeof x87_i64 / sizeof *x87_i64)];
        memcpy(init + o, &v, 8);
    }
    // R13 range [0x6c00, 0x77ff]: m80 extended floats
    for (int o = 0x6c00; o < 0x7800; o += 16) {
        F80 v = x87_f80[xrn(sizeof x87_f80 / sizeof *x87_f80)];
        memcpy(init + o, &v, 10);
    }
}
static void x87_rand_st(F80 st[8], int heavy) {
    for (int j = 0; j < 8; j++) {
        if (!heavy) {
            st[j].se = (u16)xrnd();
        } else {
            int w = xrn(5);
            if (w < 3)
                st[j] = x87_f80[xrn(sizeof x87_f80 / sizeof *x87_f80)];
            else if (w == 3)
                st[j] = (F80){xrnd(), (u16)(0x3ff0 + xrn(32) | (xrn(2) << 15))};
            else
                st[j] = (F80){xrnd(), (u16)xrnd()};
        }
    }
}
static u16 x87_rand_cw(int *unmasked) {
    static const u16 pcs[3] = {0x0000, 0x0200, 0x0300}; // 24-bit, 53-bit, 64-bit
    u16 pc = pcs[xrn(3)];
    u16 rc = (u16)(xrn(4) << 10);
    if (xrn(16) == 0) {
        *unmasked = 1;
        return pc | rc | 0x40 | (u16)xrn(64);
    }
    *unmasked = 0;
    return pc | rc | 0x40 | 0x3f;
}
static int x87_ea(u8 *p, int reg, int base, int disp) {
    int n = 0;
    if (gen_mode == 8 && base >= 8)
        p[n++] = 0x41;
    int dn = disp >= -128 && disp <= 127 ? 1 : 4;
    p[n++] = (u8)((dn == 1 ? 0x40 : 0x80) | ((reg & 7) << 3) | (base & 7));
    if (dn == 1)
        p[n++] = (u8)(s8)disp;
    else
        memcpy(p + n, &disp, 4), n += 4;
    return n;
}
static int gen_x87(u8 *p, Insn *i, int *has_fxsave, int skipped, u32 taint) {
    static const u8 fxsave_code[] = {0x0f, 0xae, 0x83, 0x00, 0x08, 0x00, 0x00};  // fxsave [rbx+0x800]
    static const u8 fxrstor_code[] = {0x0f, 0xae, 0x8b, 0x00, 0x08, 0x00, 0x00}; // fxrstor [rbx+0x800]
    static const u8 emms_code[] = {0x0f, 0x77};
    for (;;) {
        int n = 0, opc = 0;
        int kind = xrn(100);
        if (kind < 2) { // FXSAVE / FXRSTOR
            if (*has_fxsave && xrn(2)) {
                memcpy(p, fxrstor_code, sizeof fxrstor_code);
                n = sizeof fxrstor_code;
            } else {
                memcpy(p, fxsave_code, sizeof fxsave_code);
                n = sizeof fxsave_code;
                if (!skipped)
                    *has_fxsave = 1;
            }
            x86_decode_mode(i, p, n, gen_mode);
            return n;
        }
        if (kind < 4) { // EMMS
            memcpy(p, emms_code, sizeof emms_code);
            n = sizeof emms_code;
            x86_decode_mode(i, p, n, gen_mode);
            return n;
        }
        if (kind < 18) { // D8/DC memory arith/cmp (m32 float, m64 double)
            int wide = xrn(2), g = xrn(8);
            opc = wide ? 0xdc : 0xd8;
            int base = wide ? RSI : RBX;
            int disp = ((int)xrn(256) - 128) & (wide ? ~7 : ~3);
            if (gen_mode == 8 && base >= 8)
                p[n++] = 0x41;
            p[n++] = (u8)opc;
            p[n++] = (u8)(0x80 | (g << 3) | (base & 7));
            memcpy(p + n, &disp, 4), n += 4;
        } else if (kind < 28) { // DA/DE memory integer arith/cmp (m32, m16)
            int w16 = xrn(2), g = xrn(8);
            opc = w16 ? 0xde : 0xda;
            int disp = ((int)xrn(256) - 128) & (w16 ? ~1 : ~3);
            p[n++] = (u8)opc;
            n += x87_ea(p + n, g, RDI, disp);
        } else if (kind < 44) { // FLD/FST/FSTP m32, m64, m80; FILD/FIST/FISTP/FISTTP m16, m32, m64
            int w = xrn(13), base = RBX, disp = 0, g = 0;
            switch (w) {
            case 0: opc = 0xd9, g = 0, base = RBX, disp = ((int)xrn(256) - 128) & ~3; break; // FLD m32
            case 1: opc = 0xd9, g = 2, base = RBX, disp = ((int)xrn(256) - 128) & ~3; break; // FST m32
            case 2: opc = 0xd9, g = 3, base = RBX, disp = ((int)xrn(256) - 128) & ~3; break; // FSTP m32
            case 3: opc = 0xdd, g = 0, base = RSI, disp = ((int)xrn(256) - 128) & ~7; break; // FLD m64
            case 4: opc = 0xdd, g = 2, base = RSI, disp = ((int)xrn(256) - 128) & ~7; break; // FST m64
            case 5: opc = 0xdd, g = 3, base = RSI, disp = ((int)xrn(256) - 128) & ~7; break; // FSTP m64
            case 6: opc = 0xdb, g = 5, base = gen_mode == 8 ? 13 : RDI, disp = ((int)xrn(16) - 8) * 16; break; // FLD m80
            case 7: opc = 0xdb, g = 7, base = gen_mode == 8 ? 13 : RDI, disp = ((int)xrn(16) - 8) * 16; break; // FSTP m80
            case 8: opc = 0xdf, g = xrn(4), base = RDI, disp = ((int)xrn(256) - 128) & ~1; break; // FILD/FISTTP/FIST/FISTP m16
            case 9: opc = 0xdb, g = xrn(4), base = RDI, disp = ((int)xrn(256) - 128) & ~3; break; // FILD/FISTTP/FIST/FISTP m32
            case 10: opc = 0xdf, g = xrn(2) ? 5 : 7, base = RDI, disp = ((int)xrn(256) - 128) & ~7; break; // FILD/FISTP m64
            case 11: opc = 0xdd, g = 1, base = RDI, disp = ((int)xrn(256) - 128) & ~7; break; // FISTTP m64
            default: opc = 0xdd, g = 7, base = RDI, disp = ((int)xrn(256) - 128) & ~1; break; // FNSTSW m16
            }
            if (gen_mode == 8 && base >= 8)
                p[n++] = 0x41;
            p[n++] = (u8)opc;
            p[n++] = (u8)(0x80 | (g << 3) | (base & 7));
            memcpy(p + n, &disp, 4), n += 4;
        } else if (kind < 49) { // FLDCW (safe CW written first) / FNSTCW
            if (xrn(2)) {
                int unm = 0;
                u16 cw = x87_rand_cw(&unm);
                if (unm)
                    cw |= 0x3f;
                // mov word [rbx], cw; fldcw [rbx]
                p[n++] = 0x66, p[n++] = 0xc7, p[n++] = 0x03;
                memcpy(p + n, &cw, 2), n += 2;
                p[n++] = 0xd9, p[n++] = 0x2b;
                x87_stat[0xd9 - 0xd8]++;
                x86_decode_mode(i, p, n, gen_mode);
                return n;
            }
            opc = 0xd9;
            p[n++] = 0xd9, p[n++] = 0x3b; // fnstcw [rbx]
        } else if (kind < 62) { // D8/DC/DE register arith/cmp/pop
            int w = xrn(3), r = xrn(8);
            opc = w == 0 ? 0xd8 : w == 1 ? 0xdc : 0xde;
            int g;
            if (opc == 0xde) {
                static const u8 dg[7] = {0, 1, 3, 4, 5, 6, 7};
                g = dg[xrn(7)];
                if (g == 3)
                    r = 1; // FCOMPP
            } else {
                g = xrn(8);
            }
            p[n++] = (u8)opc;
            p[n++] = (u8)(0xc0 | (g << 3) | r);
        } else if (kind < 76) { // D9 register: FLD st(i), FXCH, FCHS, FABS, FTST, FXAM, constants, FDECSTP, FINCSTP, FNOP
            opc = 0xd9;
            p[n++] = 0xd9;
            int w = xrn(10);
            if (w < 2)
                p[n++] = (u8)(0xc0 | xrn(8)); // FLD st(i)
            else if (w < 4)
                p[n++] = (u8)(0xc8 | xrn(8)); // FXCH st(i)
            else if (w == 4) {
                static const u8 u[4] = {0xe0, 0xe1, 0xe4, 0xe5}; // FCHS, FABS, FTST, FXAM
                p[n++] = u[xrn(4)];
            } else if (w < 8)
                p[n++] = (u8)(0xe8 + xrn(7)); // FLD1..FLDZ
            else if (w == 8)
                p[n++] = (u8)(0xf6 + xrn(2)); // FDECSTP / FINCSTP
            else
                p[n++] = 0xd0; // FNOP
        } else if (kind < 85) { // DD register: FFREE, FST, FSTP, FUCOM, FUCOMP
            opc = 0xdd;
            static const u8 g5[5] = {0, 2, 3, 4, 5};
            int g = g5[xrn(5)], r = xrn(8);
            p[n++] = 0xdd;
            p[n++] = (u8)(0xc0 | (g << 3) | r);
        } else if (kind < 93) { // DA/DB FCMOVcc, FUCOMPP
            if (xrn(7) == 0) {
                opc = 0xda;
                p[n++] = 0xda, p[n++] = 0xe9; // FUCOMPP
            } else {
                opc = xrn(2) ? 0xdb : 0xda;
                int g = xrn(4), r = xrn(8);
                p[n++] = (u8)opc;
                p[n++] = (u8)(0xc0 | (g << 3) | r);
            }
        } else { // DB/DF: FCOMI/FUCOMI/FCOMIP/FUCOMIP, FNSTSW ax, FNCLEX, FNINIT
            int w = xrn(7);
            if (w < 4) {
                opc = (w & 1) ? 0xdf : 0xdb;
                p[n++] = (u8)opc;
                p[n++] = (u8)(0xc0 | ((w < 2 ? 5 : 6) << 3) | xrn(8));
            } else if (w == 4) {
                opc = 0xdf;
                p[n++] = 0xdf, p[n++] = 0xe0; // FNSTSW ax
            } else {
                opc = 0xdb;
                p[n++] = 0xdb, p[n++] = (u8)(w == 5 ? 0xe2 : 0xe3); // FNCLEX / FNINIT
            }
        }
        int l = x86_decode_mode(i, p, n, gen_mode);
        if (l <= 0 || i->op == O_UD)
            continue;
        if (use_flags(i) & taint)
            continue;
        if (opc >= 0xd8 && opc <= 0xdf)
            x87_stat[opc - 0xd8]++;
        return l;
    }
}
/* Random programs from every AVX, AVX2, FMA and F16C encoding the decoder takes: translated code against the interpreter, which
 * check_avx compares with Rosetta. Some touch the end of the mapped pages. No gathers and no masked moves: the JIT leaves them. */
static int check_avx_forms(CPU *c, u64 seed) {
    typedef struct { u8 b[3], op, g, mem; } Form; // the VEX prefix with VEX.vvvv unused, the opcode, ModRM.reg if it chooses the instruction
    static Form form[6000];
    int nf = 0, bad = 0, was = interp_avx, rounds = getenv("AVX_ROUNDS") ? atoi(getenv("AVX_ROUNDS")) : 40000;
    u64 total = 0, faults = 0;
    us = 4, hlt_user = 1, interp_avx = 1;
    tables(c);
    mmu_reset(c);
    for (int k = 0; k < 3 * 4 * 256 * 4 * 8 * 2; k++) {
        int map = 1 + k % 3, pp = k / 3 % 4, op = k / 12 % 256, lw = k / 3072 % 4, g = k / 12288 % 8, mem = k / 98304;
        int groups = map == 1 && ((op >= 0x71 && op <= 0x73) || op == 0xae);
        if ((!groups && g) || (map == 1 && op == 0xf7) || (map == 2 && ((op >= 0x90 && op <= 0x93) || (op >= 0x2c && op <= 0x2f) || op == 0x8c || op == 0x8e)))
            continue;
        u8 b[15] = {0xc4, 0xe0 | map, 0x78 | (lw & 1) << 7 | (lw >> 1) << 2 | pp, op, (mem ? 0x83 : 0xc1) | g << 3};
        Insn i;
        if (x86_decode_mode(&i, b, 15, 8) > 0 && i.op == O_AVX && nf < 6000)
            form[nf++] = (Form){{b[0], b[1], b[2]}, op, groups ? g : 8, mem};
    }
    rng_s = seed * 0x9E3779B97F4A7C15ull | 1;
    for (int n = 0; n < rounds; n++) {
        u32 where = 0x20000 + n % 7000 * 0x100; // not one address, whose old blocks would pile up
        u8 code[256], first[5][4096];
        int len = 0, cnt = 1 + rn(8);
        u64 r[16], r0[16], fl = 0, rip = 0, cr2 = 0, nexc = 0, fl0 = 2 | (rnd() & 0x8d5);
        u32 mx = 0x1f80 | rn(4) << 13 | (rn(4) ? 0 : rn(2) << 15 | rn(2) << 6);
        Xmm x[16], y[16], x0[16], y0[16];
        for (int k = 0; k < 16; k++) rxmm(&x0[k]), rxmm(&y0[k]), r0[k] = rval();
        r0[RBX] = DATA_VA + 0x8000, r0[RSI] = DATA_VA + DATA_SZ, r0[RSP] = DATA_VA + 0x4800, r0[12] = rn(16) * 16;
        int ts = !rn(64); // CR0.TS: #NM
        for (int k = 0; k < 5; k++)
            for (int j = 0; j < 256; j++) rxmm((Xmm *)first[k] + j);
        for (int k = 0; k < cnt; k++) {
            if (!rn(4)) memcpy(code + len, (u8[]){0x48, 0x83, 0xd2, 0x00}, 4), len += 4; // adc rdx, 0
            if (!ts && !rn(6)) code[len] = 0x0f, code[len + 1] = 0x58, code[len + 2] = 0xc0 | rn(64), len += 3; // addps, whose translation does not look at CR0.TS
            const Form *f = &form[rn(nf)];
            for (;;) {
                u8 b[15] = {f->b[0], f->b[1], f->b[2], f->op}, *q = b + 4;
                int few = rn(2) ? 3 : 16, reg = f->g < 8 ? f->g : rn(few), rm = f->mem ? rn(12) ? RBX : RSI : rn(few), v = rn(few); // few registers: they overlap
                Insn i;
                int sib = f->mem && rm == RBX && !rn(3); // [rbx + r12 * scale + disp]
                b[1] = (b[1] & 31) | (reg < 8) << 7 | !sib << 6 | (rm < 8) << 5;
                *q++ = (f->mem ? 0x80 : 0xc0) | (reg & 7) << 3 | (sib ? 4 : rm & 7);
                if (sib) *q++ = rn(4) << 6 | 4 << 3 | RBX;
                if (f->mem) {
                    s32 disp = rm == RSI ? -(s32)rn(64) : (s32)rn(1024) * 8 - 4096;
                    if (rm == RBX && rn(4)) disp &= ~31;
                    if (rm == RBX && !rn(4)) disp = 4096 * (rn(3) - 1) - rn(32);
                    memcpy(q, &disp, 4), q += 4;
                }
                *q = rnd();
                b[2] = (b[2] & ~0x78) | (~v & 15) << 3;
                int l = x86_decode_mode(&i, b, 15, 8);
                if (i.op != O_AVX) { // VEX.vvvv must be unused
                    b[2] |= 0x78;
                    l = x86_decode_mode(&i, b, 15, 8);
                }
                int o = i.opc, gd = (o == 0x050 || o == 0x150 || o == 0x1d7 || o == 0x1c5 || o == 0x22c || o == 0x22d || o == 0x32c || o == 0x32d) ? i.reg :
                                    (o == 0x17e || (o >= 0x914 && o <= 0x917)) && !i.mem ? i.rm : 0;
                if (gd == RBX || gd == RSI || gd == RSP || gd == 12)
                    continue;
                memcpy(code + len, b, l), len += l, total++;
                break;
            }
        }
        code[len++] = 0xf4;
        for (int pass = 0; pass < 2; pass++) {
            u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1), h = CODE_VA + 0x1f000;
            g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
            for (int k = 0; k < 16; k++)
                idt[k * 2] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32, idt[k * 2 + 1] = h >> 32;
            c->ram[0x41f000] = 0xf4;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            ram_write(c, 0x400000 + where, code, len);
            memset(dpage(c, 4), 0, 4096);
            for (int k = 0; k < DATA_SZ / 4096 - 6; k++) memcpy(dpage(c, 6 + k), first[k % 5], 4096);
            memcpy(c->r, r0, 128), memcpy(c->x, x0, 256), memcpy(c->yh, y0, 256);
            set_rflags(c, fl0);
            c->cr0 = (c->cr0 & ~12ull) | ts << 3, c->cr4 |= 1 << 18, c->xcr0 = 7, c->cr2 = 0, c->mxcsr = mx;
            c->seg[1].sel = 0x10;
            c->rip = CODE_VA + where;
            c->halted = c->nexc = c->irq = 0;
            static u8 after[DATA_SZ];
            if (pass) jit_run(c);
            else while (!interp_step(c)) ;
            if (!pass) {
                memcpy(r, c->r, 128), memcpy(x, c->x, 256), memcpy(y, c->yh, 256), data_out(c, after);
                fl = get_rflags(c), rip = c->rip, cr2 = c->cr2, nexc = c->nexc, faults += nexc != 0;
                continue;
            }
            static u8 now[DATA_SZ];
            data_out(c, now);
            if (memcmp(r, c->r, 128) || memcmp(x, c->x, 256) || memcmp(y, c->yh, 256) || memcmp(now, after, DATA_SZ) || fl != get_rflags(c) || rip != c->rip || cr2 != c->cr2) {
                if (bad++ < 12) {
                    printf("AVX program %d: rip %llx/%llx flags %llx/%llx cr2 %llx/%llx mxcsr %x%s\n ", n, (unsigned long long)rip, (unsigned long long)c->rip, (unsigned long long)fl,
                           (unsigned long long)get_rflags(c), (unsigned long long)cr2, (unsigned long long)c->cr2, mx, memcmp(now, after, DATA_SZ) ? ", memory" : "");
                    Insn i;
                    for (int at = 0, l; at < len && (l = x86_decode_mode(&i, code + at, len - at + 14, 8)) > 0; at += l) printf(" %x/%d,l%d,d%d,v%d,%s%d,i%x", i.opc, i.op == O_AVX, i.vex, i.reg, i.sub, i.mem ? "m" : "r", i.rm, (u8)i.imm);
                    printf("\n");
                    for (int k = 0, shown = 0; k < DATA_SZ && shown < 4; k += 8)
                        if (memcmp(now + k, after + k, 8)) printf("  memory %x: %016llx, JIT %016llx\n", k, *(unsigned long long *)(after + k), *(unsigned long long *)(now + k)), shown++;
                    for (int k = 0; k < 16; k++) {
                        if (memcmp(&x[k], &c->x[k], 16)) printf("  x%d %016llx:%016llx, JIT %016llx:%016llx\n", k, (unsigned long long)x[k].q[1], (unsigned long long)x[k].q[0], (unsigned long long)c->x[k].q[1], (unsigned long long)c->x[k].q[0]);
                        if (memcmp(&y[k], &c->yh[k], 16)) printf("  y%d %016llx:%016llx, JIT %016llx:%016llx\n", k, (unsigned long long)y[k].q[1], (unsigned long long)y[k].q[0], (unsigned long long)c->yh[k].q[1], (unsigned long long)c->yh[k].q[0]);
                        if (r[k] != c->r[k]) printf("  r%d %llx, JIT %llx\n", k, (unsigned long long)r[k], (unsigned long long)c->r[k]);
                    }
                }
            }
        }
    }
    printf("AVX in the JIT against the interpreter: %d encodings, %d programs, %llu instructions, %llu faults, %d mismatches\n", nf, rounds, (unsigned long long)total, (unsigned long long)faults, bad);
    interp_avx = was, c->cr0 &= ~12ull, c->xcr0 = 1, c->cr4 &= ~(1ull << 18), c->mxcsr = 0x1f80;
    jit_reset_user(c);
    return bad;
}
/* AVX between translated instructions: off (the default) it is #UD at its own address, on the interpreter runs it and the
 * translated code around it sees its registers, flags and memory. */
static int check_avx_mix(CPU *c) {
    int bad = 0;
    static const u8 code[] = {
        0xb9, 5, 0, 0, 0,             // mov ecx, 5
        0x0f, 0x58, 0xc1,             // L: addps xmm0, xmm1
        0x48, 0x83, 0xc0, 0x07,       // add rax, 7
        0xc5, 0xf8, 0x58, 0xd1,       // vaddps xmm2, xmm0, xmm1
        0x48, 0x83, 0xd2, 0x00,       // adc rdx, 0: the flags from before the VADDPS
        0xc5, 0xf8, 0x11, 0x13,       // vmovups [rbx], xmm2
        0x48, 0x03, 0x33,             // add rsi, [rbx]
        0xc5, 0xf8, 0x2e, 0xd1,       // vucomiss xmm2, xmm1
        0x41, 0x0f, 0x97, 0xc0,       // seta r8b
        0x66, 0x0f, 0xef, 0xda,       // pxor xmm3, xmm2
        0xff, 0xc9, 0x75, 0xda,       // dec ecx; jnz L
        0xc5, 0xf8, 0x77, 0xf4,       // vzeroupper; hlt
    };
    static const u8 first = 12;
    int was = interp_avx;
    us = 4, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    for (int on = 0; on < 2; on++) {
        u64 r[16], fl = 0, rip = 0;
        Xmm x[16];
        u8 mem[64];
        for (int pass = 0; pass < 2; pass++) {
            u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1), h = CODE_VA + 0x1f000;
            g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
            idt[12] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32, idt[13] = h >> 32;
            c->ram[0x41f000] = 0xf4;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            ram_write(c, 0x400000 + 0x17000, code, sizeof code);
            memset(dpage(c, 4), 0, 4096);
            memset(c->r, 0, sizeof c->r), memset(c->x, 0, sizeof c->x);
            for (int k = 0; k < 4; k++) c->x[0].f[k] = k + 0.5f, c->x[1].f[k] = 3 - k;
            c->r[RBX] = DATA_VA + 0x4000, c->r[RSP] = DATA_VA + 0x4800, c->r[RAX] = ~0ull - 9;
            set_rflags(c, 2);
            c->cr0 &= ~12ull;
            c->rip = CODE_VA + 0x17000;
            c->halted = c->nexc = c->irq = 0;
            interp_avx = on, c->xcr0 = 7;
            c->cr4 = (c->cr4 & ~(1ull << 18)) | (u64)on << 18;
            if (pass) jit_run(c);
            else while (!interp_step(c)) ;
            u8 *p = dpage(c, 4);
            if (!pass) {
                memcpy(r, c->r, 128), memcpy(x, c->x, 256), memcpy(mem, p, 64), fl = get_rflags(c), rip = c->rip;
                u64 at = *(u64 *)(p + 0x800 - 40);
                if (on ? c->nexc || rip != CODE_VA + 0x17000 + sizeof code : c->nexc != 1 || at != CODE_VA + 0x17000 + first || rip != h + 1)
                    printf("avx %s: %llu exceptions, rip %llx, fault at %llx\n", on ? "on" : "off", (unsigned long long)c->nexc, (unsigned long long)rip, (unsigned long long)at), bad++;
            } else if (memcmp(r, c->r, 128) || memcmp(x, c->x, 256) || memcmp(mem, p, 64) || fl != get_rflags(c) || rip != c->rip ||
                       (!on && *(u64 *)(p + 0x800 - 40) != CODE_VA + 0x17000 + first))
                printf("avx %s: the JIT and the interpreter differ, rip %llx/%llx flags %llx/%llx\n", on ? "on" : "off", (unsigned long long)rip,
                       (unsigned long long)c->rip, (unsigned long long)fl, (unsigned long long)get_rflags(c)), bad++;
        }
    }
    interp_avx = was, c->xcr0 = 1, c->cr4 &= ~(1ull << 18);
    jit_reset_user(c);
    return bad;
}
// tables() maps the same physical code at two PDPT entries. Warm the
// links at one address, then exercise them and the shadow stack at the other.
static int check_reloc(CPU *c) {
    static const u8 code[] = {
        0x48, 0x8d, 0x05, 0xf9, 0xff, 0xff, 0xff, // lea rax, [rip-7]
        0xe8, 0x14, 0, 0, 0,                     // call +0x20 from page start
        0xe8, 0xef, 0x0f, 0, 0,                  // call next page
        0x48, 0x8d, 0x15, 0, 0, 0, 0,            // lea rdx, [rip]
        0xf4,
        [32] = 0x48, 0x8b, 0x1c, 0x24, 0xc3     // mov rbx, [rsp] and ret
    };
    static const u8 callee[] = {0x48, 0x8d, 0x0d, 0, 0, 0, 0, 0xc3};
    int bad = 0;
    us = 4, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    u32 off = 0x180000;
    ram_write(c, 0x400000 + off, code, sizeof code);
    ram_write(c, 0x401000 + off, callee, sizeof callee);
    for (int alias = 0; alias < 2; alias++) {
        u64 va = (alias ? CODE32 : CODE_VA) + off;
        u64 host = c->reloc_host, vm = c->reloc_vm;
        u64 ref[16], flags = 0;
        for (int jit = 0; jit < 2; jit++) {
            memset(c->r, 0, sizeof c->r);
            c->seg[1].sel = 0x33, c->seg[2].sel = 0x2b;
            c->cpl = 3, c->mode = 8;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = c->intwait = 0;
            c->rip = va;
            c->r[RSP] = DATA_VA + 0x8800;
            set_rflags(c, 2);
            if (jit)
                jit_run(c);
            else
                while (!interp_step(c))
                    ;
            if (!c->halted || c->nexc || c->rip != va + 25)
                printf("reloc %llx jit %d ended at %llx\n", va, jit, c->rip), bad++;
            if (!jit)
                memcpy(ref, c->r, sizeof ref), flags = get_rflags(c);
            else if (memcmp(ref, c->r, sizeof ref) || flags != get_rflags(c))
                printf("reloc %llx register mismatch\n", va), bad++;
        }
        if (alias && ((c->reloc_host != host) != !!c->reloc_enabled ||
                      (c->reloc_vm != vm) != !!c->reloc_enabled))
            printf("reloc hits host %llu VM %llu enabled %d\n", c->reloc_host - host, c->reloc_vm - vm, c->reloc_enabled), bad++;
        if (alias) { // The VM found the callee at this VA without translating it.
            u64 ctx = c->ctx;
            mmu_invlpg(c, va + 4096);
            if (c->ctx == ctx)
                printf("reloc INVLPG missed %llx\n", va + 4096), bad++;
        }
    }
    // A conditional branch keeps the JIT from folding the forward jump into A.
    static const u8 boundary[] = {
        0x0f, 0x84, 0xea, 0x0f, 0, 0, 0xf4, // jz B at 0xff0
        [32] = 0x48, 0x8b, 0x04, 0x24, 0xc3, // mov rax, [rsp] and ret
        [0xff0 ... 0xffa] = 0x90,
        [0xffb] = 0xe8, 0x20, 0xf0, 0xff, 0xff, // call +0x20 from page start
        0xf4
    };
    off += 8192;
    ram_write(c, 0x400000 + off, boundary, sizeof boundary);
    for (int alias = 0; alias < 2; alias++) {
        u64 va = (alias ? CODE32 : CODE_VA) + off;
        for (int run = 0; run < 3; run++) {
            u64 misses = c->nmiss;
            c->halted = c->nexc = 0;
            c->rip = va;
            c->r[RAX] = 0;
            c->r[RSP] = DATA_VA + 0x8800;
            set_rflags(c, 2 | ZF);
            jit_run(c);
            if (!c->halted || c->nexc || c->rip != va + 4097 || c->r[RAX] != va + 4096 || c->r[RSP] != DATA_VA + 0x8800)
                printf("boundary call %llx ended at %llx, return %llx\n", va, c->rip, c->r[RAX]), bad++;
            if (run && c->nmiss != misses)
                printf("boundary call %llx warm misses %llu\n", va, c->nmiss - misses), bad++;
        }
    }
    jit_reset_user(c);
    return bad;
}
extern void jit_revive_counts(u64 out[6]);
// Remap identical code to a new physical page and new VA, verify revival, then change one byte
// (both beyond the 16-byte hash prefix on a new page and in-place via SMC) and verify exactness.
static int check_revive(CPU *c) {
    // 29-byte entry block (bytes 0..28) + callee at +64 so we can mutate a byte past offset 16.
    u8 code[96] = {
        0x48, 0x8d, 0x05, 0xf9, 0xff, 0xff, 0xff, // 0..6:   lea rax, [rip-7] (VA of block)
        0x48, 0x83, 0xc3, 0x11,                   // 7..10:  add rbx, 0x11
        0x48, 0x31, 0xd9,                         // 11..13: xor rcx, rbx
        0x48, 0x83, 0xc2, 0x22,                   // 14..17: add rdx, 0x22
        0x49, 0x83, 0xc0, 0x33,                   // 18..21: add r8,  0x33  <-- byte 21 is past 16-byte prefix!
        0xe8, 0x25, 0x00, 0x00, 0x00,             // 22..26: call +64 (0x40 - 0x1b = 0x25)
        0xf4,                                     // 27:     hlt
        [64] = 0x48, 0x8b, 0x34, 0x24,            // 64..67: mov rsi, [rsp]
               0x49, 0x83, 0xc1, 0x44,            // 68..71: add r9, 0x44
               0xc3                               // 72:     ret
    };
    int bad = 0;
    us = 4, hlt_user = 1;
    tables(c);
    u64 *pt = (u64 *)c->ram;
    // Map 4 separate 4 KiB code pages at DATA_VA + 0x40000, 0x50000, 0x60000, 0x70000
    // backed by distinct physical pages 0x500000..0x504000.
    u64 va1 = DATA_VA + 0x40000, pa1 = 0x500000;
    u64 va2 = DATA_VA + 0x50000, pa2 = 0x501000;
    u64 va3 = DATA_VA + 0x60000, pa3 = 0x502000;
    u64 va4 = DATA_VA + 0x70000, pa4 = 0x503000, pa5 = 0x504000;
    pt[1536 + 0x40] = pa1 | 7;
    pt[1536 + 0x50] = pa2 | 7;
    pt[1536 + 0x60] = pa3 | 7;
    pt[1536 + 0x70] = pa4 | 3; // CPL 0 page
    mmu_reset(c);

    // 1) CPL 3 64-bit: translate at (va1, pa1), then remap identical bytes to (va2, pa2).
    memset(c->ram + pa1, 0, 4096);
    memset(c->ram + pa2, 0, 4096);
    memcpy(c->ram + pa1, code, sizeof code);
    memcpy(c->ram + pa2, code, sizeof code);

    u64 c0[6], c1[6];
    for (int step = 0; step < 2; step++) {
        u64 va = step ? va2 : va1;
        if (step)
            jit_revive_counts(c0);
        u64 ref[16], flags = 0;
        for (int jit = 0; jit < 2; jit++) {
            memset(c->r, 0, sizeof c->r);
            c->seg[1].sel = 0x33, c->seg[2].sel = 0x2b;
            c->cpl = 3, c->mode = 8;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = c->intwait = 0;
            c->rip = va;
            c->r[RSP] = DATA_VA + 0x8800;
            set_rflags(c, 2);
            if (jit)
                jit_run(c);
            else
                while (!interp_step(c))
                    ;
            if (!c->halted || c->nexc || c->rip != va + 28)
                printf("revive step %d jit %d ended at %llx\n", step, jit, c->rip), bad++;
            if (!jit)
                memcpy(ref, c->r, sizeof ref), flags = get_rflags(c);
            else if (memcmp(ref, c->r, sizeof ref) || flags != get_rflags(c))
                printf("revive step %d register mismatch (rax %llx vs %llx, rsi %llx vs %llx)\n",
                       step, c->r[RAX], ref[RAX], c->r[RSI], ref[RSI]), bad++;
        }
        if (step) {
            jit_revive_counts(c1);
            if (!getenv("NO_REVIVE") && (c1[1] <= c0[1] || c1[2] <= c0[2] || c1[5] <= c0[5]))
                printf("revive remap did not hit: hits %llu, reloc %llu, bytes %llu\n",
                       c1[1] - c0[1], c1[2] - c0[2], c1[5] - c0[5]), bad++;
        }
    }

    // 2) Copy to (va3, pa3) with ONE byte changed past the 16-byte hash prefix (byte 21: 0x33 -> 0x77).
    // Must NOT revive the old block; must record a byte-mismatch and match the interpreter.
    memset(c->ram + pa3, 0, 4096);
    memcpy(c->ram + pa3, code, sizeof code);
    c->ram[pa3 + 21] = 0x77;
    jit_revive_counts(c0);
    {
        u64 ref[16], flags = 0;
        for (int jit = 0; jit < 2; jit++) {
            memset(c->r, 0, sizeof c->r);
            c->seg[1].sel = 0x33, c->seg[2].sel = 0x2b;
            c->cpl = 3, c->mode = 8;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = c->intwait = 0;
            c->rip = va3;
            c->r[RSP] = DATA_VA + 0x8800;
            set_rflags(c, 2);
            if (jit)
                jit_run(c);
            else
                while (!interp_step(c))
                    ;
            if (!c->halted || c->nexc || c->rip != va3 + 28)
                printf("revive 1-byte-diff jit %d ended at %llx\n", jit, c->rip), bad++;
            if (!jit)
                memcpy(ref, c->r, sizeof ref), flags = get_rflags(c);
            else if (memcmp(ref, c->r, sizeof ref) || flags != get_rflags(c))
                printf("revive 1-byte-diff mismatch: r8 %llx vs %llx\n", c->r[8], ref[8]), bad++;
        }
        jit_revive_counts(c1);
        if (!getenv("NO_REVIVE") && c->reloc_enabled && c1[4] <= c0[4])
            printf("revive 1-byte-diff did not trigger byte-mismatch counter\n"), bad++;
    }

    // 3) Mutate ONE byte in-place on the revived page pa2 (SMC: byte 21: 0x33 -> 0x55).
    // Must invalidate the revived block and execute the new byte.
    {
        u8 b = 0x55;
        ram_write(c, pa2 + 21, &b, 1);
        u64 ref[16], flags = 0;
        for (int jit = 0; jit < 2; jit++) {
            memset(c->r, 0, sizeof c->r);
            c->seg[1].sel = 0x33, c->seg[2].sel = 0x2b;
            c->cpl = 3, c->mode = 8;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = c->intwait = 0;
            c->rip = va2;
            c->r[RSP] = DATA_VA + 0x8800;
            set_rflags(c, 2);
            if (jit)
                jit_run(c);
            else
                while (!interp_step(c))
                    ;
            if (!c->halted || c->nexc || c->rip != va2 + 28 || c->r[8] != 0x55)
                printf("revive SMC jit %d ended at %llx r8=%llx\n", jit, c->rip, c->r[8]), bad++;
            if (!jit)
                memcpy(ref, c->r, sizeof ref), flags = get_rflags(c);
            else if (memcmp(ref, c->r, sizeof ref) || flags != get_rflags(c))
                printf("revive SMC mismatch\n"), bad++;
        }
    }

    // 4) Same-VA remap to a new physical page (COW) for CPL 0 (pi=0): va4 -> pa4, then va4 -> pa5.
    memset(c->ram + pa4, 0, 4096);
    memset(c->ram + pa5, 0, 4096);
    memcpy(c->ram + pa4, code, sizeof code);
    memcpy(c->ram + pa5, code, sizeof code);
    for (int step = 0; step < 3; step++) {
        if (step == 1) {
            pt[1536 + 0x70] = pa5 | 3;
            mmu_reset(c);
            jit_revive_counts(c0);
        } else if (step == 2) {
            u8 b = 0x66;
            ram_write(c, pa5 + 21, &b, 1);
        }
        u64 ref[16], flags = 0;
        for (int jit = 0; jit < 2; jit++) {
            memset(c->r, 0, sizeof c->r);
            c->seg[1].sel = 0x10, c->seg[2].sel = 0x18;
            c->cpl = 0, c->mode = 8;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = c->intwait = 0;
            c->rip = va4;
            c->r[RSP] = DATA_VA + 0x8800;
            set_rflags(c, 2);
            if (jit)
                jit_run(c);
            else
                while (!interp_step(c))
                    ;
            if (!c->halted || c->nexc || c->rip != va4 + 28)
                printf("revive CPL0 step %d jit %d ended at %llx\n", step, jit, c->rip), bad++;
            if (!jit)
                memcpy(ref, c->r, sizeof ref), flags = get_rflags(c);
            else if (memcmp(ref, c->r, sizeof ref) || flags != get_rflags(c))
                printf("revive CPL0 step %d mismatch: r8 %llx vs %llx\n", step, c->r[8], ref[8]), bad++;
        }
        if (step == 1) {
            jit_revive_counts(c1);
            if (!getenv("NO_REVIVE") && c1[1] <= c0[1])
                printf("revive CPL0 COW remap did not hit\n"), bad++;
        }
    }

    // 5) 32-bit CPL 3 (tmode == 4): caller (pi=0, uses call) + callee (pi=1, pure ALU + ret).
    // Test cross-VA revival of pi=1 callee, same-VA COW revival of pi=0 caller, and 1-byte SMC.
    {
        u8 code32[96] = {
            0xe8, 0x3b, 0x00, 0x00, 0x00,         // 0..4:   call +64 (0x40 - 0x05 = 0x3b)
            0xf4,                                 // 5:      hlt
            [64] = 0x83, 0xc3, 0x11,              // 64..66: add ebx, 0x11
                   0x31, 0xd9,                    // 67..68: xor ecx, ebx
                   0x83, 0xc2, 0x22,              // 69..71: add edx, 0x22
                   0x83, 0xc0, 0x33,              // 72..74: add eax, 0x33
                   0xc3                           // 75:     ret
        };
        u64 va32_1 = DATA32 + 0x80000, pa32_1 = 0x505000;
        u64 va32_2 = DATA32 + 0x90000, pa32_2 = 0x506000, pa32_3 = 0x507000;
        pt[1536 + 0x80] = pa32_1 | 7;
        pt[1536 + 0x90] = pa32_2 | 7;
        mmu_reset(c);
        memset(c->ram + pa32_1, 0, 4096);
        memset(c->ram + pa32_2, 0, 4096);
        memset(c->ram + pa32_3, 0, 4096);
        memcpy(c->ram + pa32_1, code32, sizeof code32);
        memcpy(c->ram + pa32_2, code32, sizeof code32);
        memcpy(c->ram + pa32_3, code32, sizeof code32);
        for (int step = 0; step < 4; step++) {
            u64 va = step == 1 ? va32_2 : va32_1;
            if (step == 2) {
                pt[1536 + 0x80] = pa32_3 | 7;
                mmu_reset(c);
            } else if (step == 3) {
                u8 b = 0x44;
                ram_write(c, pa32_3 + 74, &b, 1);
            }
            jit_revive_counts(c0);
            u64 ref[16], flags = 0;
            for (int jit = 0; jit < 2; jit++) {
                memset(c->r, 0, sizeof c->r);
                for (int k = 0; k < 4; k++)
                    c->seg[k] = (Seg){.base = 0, .limit = 0xffffffff, .sel = k == 1 ? 0x23 : 0x2b, .attr = k == 1 ? 0xc0fb : 0xc0f3};
                c->cpl = 3, c->mode = 4;
                mmu_set_cpl(c);
                c->irq = c->halted = c->nexc = c->intwait = 0;
                c->rip = va;
                c->r[RSP] = DATA32 + 0x8800;
                set_rflags(c, 2);
                if (jit)
                    jit_run(c);
                else
                    while (!interp_step(c))
                        ;
                if (!c->halted || c->nexc || c->rip != va + 6)
                    printf("revive 32-bit step %d jit %d ended at %llx\n", step, jit, c->rip), bad++;
                if (!jit)
                    memcpy(ref, c->r, sizeof ref), flags = get_rflags(c);
                else if (memcmp(ref, c->r, sizeof ref) || flags != get_rflags(c))
                    printf("revive 32-bit step %d mismatch\n", step), bad++;
            }
            jit_revive_counts(c1);
            if (!getenv("NO_REVIVE") && step == 1 && c1[2] <= c0[2])
                printf("revive 32-bit pi=1 callee did not relocate-hit\n"), bad++;
            if (!getenv("NO_REVIVE") && step == 2 && c1[1] <= c0[1])
                printf("revive 32-bit COW remap did not hit\n"), bad++;
        }
    }

    // 6) Hot page (hot == 1, vm_check / EX_STALE): revive hot template and catch unprotected 1-byte write.
    {
        u8 hcode[] = {
            0x48, 0x83, 0xc3, 0x11, // add rbx, 0x11
            0x48, 0x83, 0xc1, 0x22, // add rcx, 0x22
            0xf4                    // hlt
        };
        u64 va_hot = DATA_VA + 0xa0000, pa_hot = 0x508000;
        pt[1536 + 0xa0] = pa_hot | 3;
        mmu_reset(c);
        memset(c->ram + pa_hot, 0, 4096);
        memcpy(c->ram + pa_hot, hcode, sizeof hcode);
        // Translate once then write to the granule 45 times so heat[g] >= HOT.
        c->cpl = 0, c->mode = 8;
        c->seg[1].sel = 0x10, c->seg[2].sel = 0x18;
        mmu_set_cpl(c);
        for (int w = 0; w < 45; w++) {
            c->rip = va_hot, c->halted = c->nexc = c->irq = 0;
            jit_run(c);
            u8 z = (u8)w;
            ram_write(c, pa_hot + 128, &z, 1);
        }
        // Now page is hot: run 0x11 (caches hot template), mutate to 0x22 (EX_STALE),
        // restore 0x11 (EX_STALE + revives hot template), mutate to 0x33 (EX_STALE on revived hot block).
        const u8 vals[4] = {0x11, 0x22, 0x11, 0x33};
        for (int step = 0; step < 4; step++) {
            c->ram[pa_hot + 3] = vals[step];
            jit_revive_counts(c0);
            memset(c->r, 0, sizeof c->r);
            c->rip = va_hot, c->halted = c->nexc = c->irq = 0;
            set_rflags(c, 2);
            jit_run(c);
            jit_revive_counts(c1);
            if (!c->halted || c->nexc || c->rip != va_hot + sizeof hcode || c->r[RBX] != vals[step] || c->r[RCX] != 0x22)
                printf("revive hot step %d mismatch: rbx=%llx expected %x\n", step, c->r[RBX], vals[step]), bad++;
            if (!getenv("NO_REVIVE") && step == 2 && c1[1] <= c0[1])
                printf("revive hot step 2 did not hit cached hot template\n"), bad++;
        }
    }

    jit_reset_user(c);
    return bad;
}
// A kernel stack can be remapped while its old global translation is still cached.
static int check_invpcid_global(CPU *c) {
    static const u8 code[] = {
        0x8b, 0x03, 0xf4,                   // mov eax,[rbx]; hlt
        0x66, 0x0f, 0x38, 0x82, 0x0f,       // invpcid rcx,[rdi]
        0x8b, 0x03, 0xf4                    // mov eax,[rbx]; hlt
    };
    u64 *pt = (u64 *)c->ram;
    pt[256] = pt[0]; // upper-half alias of the data pages
    pt[1536] |= 1 << 8;
    c->cr4 |= 1 << 7 | 1 << 17; // PGE, PCIDE
    mmu_reset(c);
    *(u32 *)dpage(c, 0) = 11;
    *(u32 *)dpage(c, 1) = 22;
    memset(dpage(c, 2), 0, 16);
    ram_write(c, 0x435000, code, sizeof code);
    c->rip = CODE_VA + 0x35000;
    c->r[RBX] = 0xffff800000000000ull | DATA_VA;
    c->r[RCX] = 2; // all contexts, including global translations
    c->r[RDI] = DATA_VA + 0x2000;
    jit_run(c);
    u64 before = c->r[RAX];
    pt[1536] = pt[1537] | (1 << 8);
    c->halted = 0;
    jit_run(c);
    int bad = before != 11 || c->r[RAX] != 22 || c->rip != CODE_VA + 0x35000 + sizeof code;
    if (bad)
        printf("INVPCID global remap: read %llu then %llu, expected 11 then 22\n", before, c->r[RAX]);
    jit_reset_user(c);
    return bad;
}
static void cr8_apic(CPU *c, u32 cr8, int vec) {
    u32 v = 0x1ff;
    pc_mmio(c, 0xfee000f0ull, &v, 4, 1); // SVR: APIC on
    v = cr8 << 4;
    pc_mmio(c, 0xfee00080ull, &v, 4, 1); // TPR = CR8
    v = 1u << 18 | (u32)vec;
    pc_mmio(c, 0xfee00300ull, &v, 4, 1); // self IPI, fixed delivery
}
static void cr8_boot(CPU *c, u64 code, const u8 *cb, int cl, u64 handler, const u8 *hb, int hl, int vec) {
    pc_power_on();
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    tables(c);
    mmu_reset(c);
    memset(c->seg, 0, sizeof c->seg);
    c->seg[1].sel = 0x10, c->seg[2].sel = 0x18;
    c->fsbase = c->gsbase = 0;
    c->cpl = 0, c->mode = 8;
    mmu_set_cpl(c);
    memset(c->r, 0, sizeof c->r);
    u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
    memset(g, 0, 4096), memset(idt, 0, 4096);
    g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
    g[5] = 0x00cff3000000ffffull, g[6] = 0x00affb000000ffffull;
    idt[2 * vec] = (handler & 0xffff) | 0x8e0000100000ull | (handler & 0xffff0000) << 32;
    idt[2 * vec + 1] = handler >> 32;
    c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
    c->tr.base = DATA_VA + 0x5004;
    *(u64 *)(dpage(c, 5) + 8) = DATA_VA + 0x8800;
    ram_write(c, 0x400000 + (code & 0x1fffff), cb, cl);
    ram_write(c, 0x400000 + (handler & 0x1fffff), hb, hl);
    c->rip = code;
    c->r[RSP] = DATA_VA + 0x8000;
    set_rflags(c, STATUS | IF);
    c->halted = c->nexc = c->irq = 0;
    c->cr8 = 0;
}
// MOV CR8 lowering below a pending vector must deliver the interrupt right after MOV CR8, as the interpreter does.
static int check_cr8(CPU *c) {
    int bad = 0;
    u64 code = CODE_VA + 0x1d000, handler = CODE_VA + 0x1d800, recva = DATA_VA + 0x2040;
    static const u8 lower[] = {0x31, 0xc0, 0x44, 0x0f, 0x22, 0xc0, 0x49, 0xff, 0xc0, 0x49, 0xff, 0xc0, 0xf4};
    u8 hcode[20] = {0x48, 0x8b, 0x04, 0x24, 0x48, 0xbb};
    memcpy(hcode + 6, &recva, 8);
    u8 hsuf[] = {0x48, 0x89, 0x03, 0xfa, 0xf4};
    memcpy(hcode + 14, hsuf, sizeof hsuf);
    struct { u64 rec, r8, nexc; int halted; } ref = {0};
    for (int pass = 0; pass < 2; pass++) {
        cr8_boot(c, code, lower, sizeof lower, handler, hcode, sizeof hcode - 1, 0x50);
        *(u64 *)(dpage(c, 2) + 0x40) = ~0ull;
        cr8_apic(c, 7, 0x50);
        u64 before = c->ninterp;
        pc_run(c, pass ? 0 : 1);
        u64 ni = c->ninterp - before;
        typeof(ref) got = {*(u64 *)(dpage(c, 2) + 0x40), c->r[8], c->nexc, c->halted};
        if (!pass)
            ref = got;
        else if (memcmp(&ref, &got, sizeof got) || got.rec != code + 6 || got.r8 != 0 || got.nexc != 1 || ni != 0 || got.halted != 1)
            printf("cr8 lower mismatch: rip %llx %llx r8 %llx/%llx exc %llx/%llx interpreted %llx halted %d/%d\n",
                   ref.rec, got.rec, ref.r8, got.r8, ref.nexc, got.nexc, (unsigned long long)ni, ref.halted, got.halted), bad++;
    }
    // Raising CR8 while a vector waits must stay in the block (no EX_INTERP or EX_IRQ exit).
    static const u8 raise[] = {0xb8, 7, 0, 0, 0, 0x44, 0x0f, 0x22, 0xc0, 0x49, 0xff, 0xc0, 0xfa, 0xf4};
    for (int pass = 0; pass < 2; pass++) {
        cr8_boot(c, code, raise, sizeof raise, handler, hcode, sizeof hcode - 1, 0x20);
        cr8_apic(c, 3, 0x20);
        u64 before = c->ninterp, xit = c->nexits;
        pc_run(c, pass ? 0 : 1);
        if (c->r[8] != 1 || c->nexc != 0 || c->halted != 1 || (pass && (c->ninterp != before || c->nexits - xit != 1)))
            printf("cr8 raise pass %d: r8 %llx exc %llx halted %d interpreted %llu exits %llu\n",
                   pass, c->r[8], c->nexc, c->halted, (unsigned long long)(c->ninterp - before),
                   (unsigned long long)(c->nexits - xit)), bad++;
    }
    c->cr8 = c->tprwait = 0;
    jit_reset_user(c);
    return bad;
}
static int check_scas(CPU *c) {
    int bad = 0;
    us = 4, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    static const u8 szpfx[4] = {0, 0x66, 0, 0x48};
    for (int k = 0; k < 48; k++) {
        int lg = k % 4, n = 1 << lg, rep = k / 4 % 3, df = k / 12 % 2, user = k / 24;
        u8 code[8];
        int len = 0;
        if (rep)
            code[len++] = rep == 1 ? 0xf3 : 0xf2;
        if (szpfx[lg])
            code[len++] = szpfx[lg];
        code[len++] = 0xaf, code[len++] = 0xf4;
        u32 off = 0x14000 + k * 32;
        ram_write(c, 0x400000 + off, code, len);
        u64 mask = n == 8 ? ~0ull : (1ull << n * 8) - 1;
        u64 rv = (0x0102030405060708ull * (k + 1) ^ 0x80aabbccull) & mask;
        int count = k % 5, hit = k % 3;
        u8 *mem = dpage(c, 8) + 0x800;
        for (int j = 0; j < 5; j++) {
            int at = df ? 4 - j : j;
            u64 v = j == hit || hit >= count ? rv : (rv ^ 1ull << (n * 8 - 1)) & mask;
            memcpy(mem + at * n, &v, n);
        }
        struct { u64 r[16], fl, rip, nexc; int halted; } ref = {0}, got = {0};
        for (int pass = 0; pass < 2; pass++) {
            memset(c->r, 0, sizeof c->r);
            memset(c->seg, 0, sizeof c->seg);
            c->seg[1].sel = user ? 0x33 : 0, c->seg[2].sel = user ? 0x2b : 0;
            c->cpl = user ? 3 : 0, c->mode = 8;
            c->fsbase = c->gsbase = 0;
            mmu_set_cpl(c);
            c->irq = c->halted = c->nexc = 0;
            c->rip = CODE_VA + off;
            set_rflags(c, STATUS | (df ? DF : 0) | (k & 1 ? CF | AF : OF | SF));
            c->r[RAX] = rv;
            c->r[RDI] = DATA_VA + 8 * 4096 + 0x800 + (df ? 4 * n : 0);
            c->r[RCX] = count;
            u64 before = c->ninterp;
            if (pass)
                jit_run(c);
            else
                while (!interp_step(c)) ;
            got = (typeof(got)){.fl = get_rflags(c), .rip = c->rip, .nexc = c->nexc, .halted = c->halted};
            memcpy(got.r, c->r, sizeof got.r);
            if (!pass)
                ref = got;
            else if (memcmp(&ref, &got, sizeof got) || c->ninterp - before != (u64)user)
                printf("scas case %d (size %d rep %d df %d user %d) mismatch, rip %llx flags %llx/%llx interpreted %llu\n",
                       k, n, rep, df, user, c->rip, ref.fl, got.fl, (unsigned long long)(c->ninterp - before)), bad++;
        }
    }
    jit_reset_user(c);
    return bad;
}
static int check_popf(CPU *c) { // POPFQ at CPL 3 and 0 against the interpreter: every IOPL, old IF and TF, random popped bits
    int bad = 0;
    us = 4, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    static const u64 pops[] = {0, ~0ull, STATUS | DF | AC, STATUS | IF | 3 << 12, TF, TF | IF | STATUS | DF,
                               NT | AC | 1 << 21 | CF | DF, ZF | SF | OF | PF, 0x5555555555555555ull, 0xaaaaaaaaaaaaaaaaull};
    struct { u64 r[16], fl, rip, nexc; int halted; } ref = {0};
    u64 stack = DATA_VA + 0x8800;
    for (int user = 1; user >= 0; user--)
        for (int iopl = 0; iopl < 4; iopl++)
            for (int variety = 0; variety < 8; variety++) { // old IF and TF, and the 16-bit form (kept interpreted) half the time
                int wide = !(variety & 4);
                u8 code[] = {0x66, 0x9d, 0x9c, 0x58, 0xf4}; // popf/popfq; pushfq; pop rax; hlt
                int at = wide ? 1 : 0, len = sizeof code - at;
                u32 off = 0x17000;
                ram_write(c, 0x400000 + off, code + at, len);
                u64 init = PF | AF | OF | DF | NT | AC | 1 << 21 | (variety & 1 ? IF : 0) | (variety & 2 ? TF : 0) | (u64)iopl << 12;
                for (u32 p = 0; p < sizeof pops / sizeof *pops; p++) {
                    u64 popped = pops[p];
                    int slow = wide && (user ? popped & TF : popped & (TF | NT | 1 << 17));
                    for (int pass = 0; pass < 2; pass++) {
                        memset(c->r, 0, sizeof c->r);
                        memset(c->seg, 0, sizeof c->seg);
                        c->seg[1].sel = user ? 0x33 : 0x10, c->seg[2].sel = user ? 0x2b : 0x18;
                        c->cpl = user ? 3 : 0, c->mode = 8;
                        c->fsbase = c->gsbase = 0;
                        mmu_set_cpl(c);
                        c->irq = c->halted = c->nexc = c->intwait = 0;
                        c->rip = CODE_VA + off;
                        set_rflags(c, init);
                        c->r[RSP] = stack, c->r[RAX] = ~0ull;
                        *(u64 *)(dpage(c, 8) + 0x800) = wide ? popped : (popped & 0xffff) | 0x12340000ull;
                        u64 before = c->ninterp;
                        if (pass)
                            jit_run(c);
                        else
                            while (!interp_step(c))
                                ;
                        typeof(ref) got = {.fl = get_rflags(c), .rip = c->rip, .nexc = c->nexc, .halted = c->halted};
                        memcpy(got.r, c->r, sizeof got.r);
                        if (c->rip != CODE_VA + off + len || c->nexc || !c->halted)
                            printf("popf case user %d iopl %d variety %d pop %llx pass %d ended at %llx, not %llx (halted %d, exceptions %llu)\n",
                                   user, iopl, variety, popped, pass, c->rip, CODE_VA + off + len, c->halted, c->nexc), bad++;
                        if (!pass)
                            ref = got;
                        else {
                            u64 ni = c->ninterp - before, want = user ? 1 : 0;
                            if (memcmp(&ref, &got, sizeof got) || (!wide && !ni) || (wide && (slow ? ni <= want : ni != want)))
                                printf("popf case user %d iopl %d variety %d pop %llx mismatch: interp flags %llx rax %llx, jit %llx/%llx interpreted %llu\n",
                                       user, iopl, variety, popped, ref.fl, ref.r[RAX], got.fl, got.r[RAX], ni), bad++;
                        }
                    }
                }
            }
    jit_reset_user(c);
    return bad;
}
typedef struct {
    u64 r[16], fl, rip, nexc, cr2, fip, fdp, fsbase, gsbase;
    Xmm x[16], yh[16];
    F80 st[8];
    Seg seg[6];
    u16 fcw, fsw;
    u8 ftw;
    u32 mxcsr, cpl, mode;
    u64 frame[6];
    u8 mem[512];
    int halted;
} FxState;
extern u64 jit_interpreted;
/* Gathers against the interpreter. After a fault only what the operating system sees is compared: the JIT has loaded nothing yet. */
static int check_gathers(CPU *c, u64 seed) {
    int bad = 0, was = interp_avx, faults = 0, inside = 0, rounds = 20000;
    us = 4, hlt_user = 1, interp_avx = 1;
    tables(c);
    mmu_reset(c);
    rng_s = seed * 0x9E3779B97F4A7C15ull | 1;
    for (int n = 0; n < rounds; n++) {
        int op = 0x90 + rn(4), w = rn(2), l = rn(2), sc = rn(4), hi = rn(2) * 8, reg = hi + rn(3), idx = hi + 3 + rn(3), m = rn(2) * 8 + 6 + rn(2), base = rn(4) ? RBX : 13, qx = op & 1;
        if (!rn(64)) idx = reg; // #UD
        s32 disp = rn(3) ? rn(256) - 128 : 0;
        int nob = !rn(8), fault = !rn(12);
        u8 code[16] = {0xc4, 2 | (reg < 8) << 7 | (idx < 8) << 6 | (base < 8) << 5, w << 7 | (~m & 15) << 3 | l << 2 | 1, op, (nob ? 0 : 0x80) | (reg & 7) << 3 | 4, sc << 6 | (idx & 7) << 3 | (nob ? 5 : base & 7)};
        code[1] = (code[1] & 0xe0) | 2;
        if (nob) disp = 0x1000;
        memcpy(code + 6, &disp, 4), code[10] = 0xf4;
        Xmm x0[16], y0[16];
        for (int k = 0; k < 16; k++) rxmm(&x0[k]), rxmm(&y0[k]);
        u64 b0 = DATA_VA + 0x8000, all = nob ? b0 - disp : 0;
        for (int k = 0; k < 8; k++) {
            s64 v = (s64)rn(0x3000 >> sc) - (0x1800 >> sc) + (fault && k == 5 ? 0x4000000 : 0);
            if (nob) v = qx ? (s64)((all + (rn(0x3000) << sc)) >> sc) : v;
            if (qx) { if (k < 4) (k < 2 ? x0 : y0)[idx].q[k & 1] = v; }
            else (k < 4 ? x0 : y0)[idx].d[k & 3] = v;
        }
        if (rn(5)) memset(&x0[m], 0xff, 16), memset(&y0[m], 0xff, 16);
        u32 where = 0x20000 + n % 7000 * 0x40;
        u64 rip = 0, cr2 = 0, nexc = 0, err = 0;
        Xmm x[16], y[16];
        for (int pass = 0; pass < 2; pass++) {
            u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1), h = CODE_VA + 0x1f000;
            g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
            for (int k = 0; k < 16; k++)
                idt[k * 2] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32, idt[k * 2 + 1] = h >> 32;
            c->ram[0x41f000] = 0xf4;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            ram_write(c, 0x400000 + where, code, sizeof code);
            for (int k = 2; k < 14; k++) if (k != 4) for (int j = 0; j < 512; j++) ((u64 *)dpage(c, k))[j] = (u64)(k * 512 + j) * 0x9E3779B97F4A7C15ull;
            memset(dpage(c, 4), 0, 4096), memset(c->r, 0, 128);
            c->r[RBX] = c->r[13] = b0, c->r[RSP] = DATA_VA + 0x4800;
            memcpy(c->x, x0, 256), memcpy(c->yh, y0, 256);
            set_rflags(c, 2);
            c->cr0 &= ~12ull, c->cr4 |= 1 << 18, c->xcr0 = 7, c->cr2 = 0, c->mxcsr = 0x1f80, c->seg[1].sel = 0x10, c->cpl = 0, c->mode = 8;
            mmu_set_cpl(c);
            c->rip = CODE_VA + where, c->halted = c->nexc = c->irq = 0;
            jit_interpreted = 0;
            if (pass) jit_run(c), inside += !jit_interpreted;
            else while (!interp_step(c)) ;
            u64 er = *(u64 *)(dpage(c, 4) + 0x800 - 48);
            if (!pass) { memcpy(x, c->x, 256), memcpy(y, c->yh, 256), rip = c->rip, cr2 = c->cr2, nexc = c->nexc, err = er, faults += nexc != 0; continue; }
            if (rip != c->rip || cr2 != c->cr2 || nexc != c->nexc || err != er || (!nexc && (memcmp(x, c->x, 256) || memcmp(y, c->yh, 256))))
                if (bad++ < 8) {
                    printf("gather %d: %x/%d l%d scale %d reg %d index %d mask %d%s: rip %llx/%llx cr2 %llx/%llx error %llx/%llx", n, op, w, l, sc, reg, idx, m, nob ? " no base" : "", (unsigned long long)rip, (unsigned long long)c->rip, (unsigned long long)cr2, (unsigned long long)c->cr2, (unsigned long long)err, (unsigned long long)er);
                    for (int k = 0; k < 16; k++)
                        if (memcmp(&x[k], &c->x[k], 16) || memcmp(&y[k], &c->yh[k], 16)) printf(" ymm%d %016llx%016llx%016llx%016llx/%016llx%016llx%016llx%016llx", k, (unsigned long long)y[k].q[1], (unsigned long long)y[k].q[0], (unsigned long long)x[k].q[1], (unsigned long long)x[k].q[0],
                            (unsigned long long)c->yh[k].q[1], (unsigned long long)c->yh[k].q[0], (unsigned long long)c->x[k].q[1], (unsigned long long)c->x[k].q[0]);
                    printf("\n");
                }
        }
    }
    printf("gathers in the JIT against the interpreter: %d, %d faults, %d all in the VM, %d mismatches\n", rounds, faults, inside, bad);
    if (!no_afp && inside < rounds / 2) bad++;
    interp_avx = was, c->xcr0 = 1, c->cr4 &= ~(1ull << 18);
    return bad;
}
/* XSAVE, XSAVEOPT and XRSTOR in the VM against the interpreter: random states, components and headers, areas in one page or
 * across two, not aligned, not writable, and a YMM register that the block knew to be zero before XRSTOR loaded it. */
// SSE code that was translated with CR0.TS clear raises #NM once it is set, as systems that switch the FPU lazily need;
// MMX PEXTRW leaves the exponent of the register that it reads.
static int check_lazy_fpu(CPU *c) {
    static const struct { const char *name; u8 op[4], n; } ops[] = {
        {"addps", {0x0f, 0x58, 0xc1}, 3}, {"movaps", {0x0f, 0x28, 0xc1}, 3}, {"movups", {0x0f, 0x10, 0x03}, 3}, {"pxor", {0x66, 0x0f, 0xef, 0xc1}, 4},
        {"psrlq", {0x66, 0x0f, 0x73, 0xd0}, 4}, {"addsd", {0xf2, 0x0f, 0x58, 0xc1}, 4}, {"pshufb", {0x66, 0x0f, 0x38, 0x00}, 4}};
    int bad = 0;
    us = 0, hlt_user = 1;
    tables(c);
    mmu_reset(c);
    for (int n = 0; n <= (int)(sizeof ops / sizeof *ops) + 2; n++)
        for (int bit = 2; bit < 4; bit++) {
            // op; mov cr0, rax; or rax, bit; dec edx; jnz back; hlt
            u8 code[40], mm = n == sizeof ops / sizeof *ops, via = n > (int)(sizeof ops / sizeof *ops) ? n - (int)(sizeof ops / sizeof *ops) : 0;
            u32 l = 0, where = 0x30000 + n * 0x200 + bit * 0x40;
            if (via) { // mov cr0, rax in a function that returns to addps, or before an indirect jump to it
                static const u8 ret[] = {0xe8, 13, 0, 0, 0, 0x0f, 0x58, 0xc1, 0x48, 0x83, 0xc8, 8, 0xff, 0xca, 0x75, 0xf0, 0xf4, 0x90, 0x0f, 0x22, 0xc0, 0xc3};
                static const u8 jmp[] = {0x48, 0x8d, 0x0d, 5, 0, 0, 0, 0x0f, 0x22, 0xc0, 0xff, 0xe1, 0x0f, 0x58, 0xc1, 0x48, 0x83, 0xc8, 8, 0xff, 0xca, 0x75, 0xe9, 0xf4};
                l = via == 1 ? sizeof ret : sizeof jmp;
                memcpy(code, via == 1 ? ret : jmp, l), code[via == 1 ? 11 : 18] = 1 << bit;
            } else if (mm)
                memcpy(code, (u8[]){0x0f, 0xc5, 0xc1, 1}, l = 4); // pextrw eax, mm1, 1
            else {
                memcpy(code, ops[n].op, l = ops[n].n);
                if (n == 6) code[l++] = 0xc1; // the ModRM byte of pshufb
                if (n == 4) code[l++] = 3;    // and psrlq's count
                memcpy(code + l, (u8[]){0x0f, 0x22, 0xc0, 0x48, 0x83, 0xc8, 1 << bit, 0xff, 0xca, 0x75}, 10), l += 10;
                code[l] = -(l + 1), l++;
            }
            if (!via) code[l++] = 0xf4;
            struct { u64 r[16], rip, nexc; Xmm x[2]; F80 st[8]; } o[2];
            for (int pass = 0; pass < 2; pass++) {
                u64 *gdt = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1), h = CODE_VA + 0x1f000;
                gdt[2] = 0x00af9b000000ffffull, gdt[3] = 0x00cf93000000ffffull;
                for (int k = 0; k < 16; k++)
                    idt[k * 2] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32, idt[k * 2 + 1] = h >> 32;
                c->ram[0x41f000] = 0xf4;
                c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
                ram_write(c, 0x400000 + where, code, l);
                memset(c->r, 0, sizeof c->r), memset(c->x, 0x41, 32), memset(c->st, 0x35, sizeof c->st);
                c->cr0 &= ~12ull;
                c->r[RAX] = c->cr0, c->r[RDX] = 4, c->r[RBX] = DATA_VA + 5 * 4096, c->r[RSP] = DATA_VA + 0x4800;
                c->fcw = 0x37f, c->fsw = 0, c->ftw = 0, c->mxcsr = 0x1f80;
                set_rflags(c, 2);
                c->seg[1].sel = 0x10, c->cpl = 0, c->mode = 8;
                mmu_set_cpl(c);
                c->rip = CODE_VA + where, c->halted = c->nexc = c->irq = 0;
                if (pass) jit_run(c);
                else while (!interp_step(c)) ;
                memset(&o[pass], 0, sizeof *o);
                memcpy(o[pass].r, c->r, 128), memcpy(o[pass].x, c->x, 32);
                o[pass].rip = c->rip, o[pass].nexc = c->nexc;
                for (int k = 0; k < 8; k++) o[pass].st[k].m = c->st[k].m, o[pass].st[k].se = c->st[k].se;
            }
            if (memcmp(&o[0], &o[1], sizeof *o) || o[0].nexc != !mm)
                printf("lazy FPU: %s with CR0 bit %d: rip %llx/%llx nexc %llu/%llu\n", via ? via == 1 ? "addps after a return" : "addps after a jump" : mm ? "pextrw" : ops[n].name, bit, (unsigned long long)o[0].rip,
                       (unsigned long long)o[1].rip, (unsigned long long)o[0].nexc, (unsigned long long)o[1].nexc), bad++;
        }
    c->cr0 &= ~12ull, c->ftw = 0, c->fsw = 0;
    return bad;
}
static int check_xsave(CPU *c, u64 seed) {
    enum { AREA = 832, AT = 6 * 4096 };
    int bad = 0, was = interp_avx, inside = 0, rounds = 6000;
    us = 4, hlt_user = 1, interp_avx = 1;
    tables(c);
    mmu_reset(c);
    rng_s = seed * 0x9E3779B97F4A7C15ull | 1;
    typedef struct { u64 r[16], rip, cr2, nexc, fip, fdp; Xmm x[16], yh[16]; F80 st[8]; u16 fcw, fsw; u8 ftw; u32 mxcsr; u8 mem[8192], out[32]; } S;
    static S o[2];
    for (int n = 0; n < rounds; n++) {
        int g = 4 + rn(3), off = rn(8) ? rn(50) * 64 : 4096 - rn(14) * 64, kind = rn(24); // 0 to 3: something is wrong
        if (kind == 0) off += 8;
        u32 where = 0x20000 + n % 4000 * 0x40, mx = 0x1f80 | rn(4) << 13;
        u8 code[] = {0xc5, 0xf4, 0x57, 0xc9, 0x0f, 0xae, g << 3 | 3, 0xc5, 0xfc, 0x11, 0x0e, 0xf4}; // vxorps ymm1, ymm1, ymm1; xsave [rbx]; vmovups [rsi], ymm1; hlt
        u8 area[8192];
        CPU in = {0};
        for (int k = 0; k < 8192; k++) area[k] = rnd();
        u64 zero[3] = {rn(8), 0, 0};
        if (kind == 1) zero[rn(3)] = 1ull << (3 + rn(60)); // a component that is not there, or a header that must be zero
        memcpy(area + off + 512, zero, 24);
        memcpy(area + off + 24, &(u32){kind == 2 ? mx ^ 0x2000 : mx}, 4);
        for (int k = 0; k < 8; k++) memset(area + off + 42 + k * 16, 0, 6);
        area[off + 5] = 0;
        int init = rn(8); // components in their initial state
        for (int k = 0; k < 16; k++) rxmm(&in.x[k]), rxmm(&in.yh[k]);
        if (init & 1) memset(in.x, 0, sizeof in.x);
        if (init & 2) memset(in.yh, 0, sizeof in.yh);
        in.fcw = 0x37f;
        if (!(init & 4)) {
            in.fsw = rn(8) << 11 | rn(2) << 8, in.ftw = rnd(), in.fip = rnd(), in.fdp = rnd();
            for (int k = 0; k < 8; k++) in.st[k].m = rnd(), in.st[k].se = rnd();
        }
        u64 mask = rn(3) ? 7 : rn(8), junk = rnd() & ~7ull;
        for (int pass = 0; pass < 2; pass++) {
            u64 *gdt = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1), h = CODE_VA + 0x1f000;
            gdt[2] = 0x00af9b000000ffffull, gdt[3] = 0x00cf93000000ffffull;
            for (int k = 0; k < 16; k++)
                idt[k * 2] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32, idt[k * 2 + 1] = h >> 32;
            c->ram[0x41f000] = 0xf4;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            ram_write(c, 0x400000 + where, code, sizeof code);
            for (int k = 0; k < 2; k++) memcpy(dpage(c, 6 + k), area + k * 4096, 4096);
            memset(dpage(c, 4), 0, 4096);
            memset(c->r, 0, sizeof c->r);
            c->r[RAX] = mask | (junk & 0xfffffff8), c->r[RDX] = junk >> 32, c->r[RBX] = DATA_VA + AT + off, c->r[RSI] = DATA_VA + 5 * 4096, c->r[RSP] = DATA_VA + 0x4800;
            memcpy(c->x, in.x, 256), memcpy(c->yh, in.yh, 256), memcpy(c->st, in.st, sizeof c->st);
            c->fcw = in.fcw, c->fsw = in.fsw, c->ftw = in.ftw, c->fip = in.fip, c->fdp = in.fdp, c->mxcsr = mx;
            set_rflags(c, 2 | (n * 37 & 0x8d5));
            c->cr0 = (c->cr0 & ~12ull) | (u64)(kind == 3) << 3, c->cr4 |= 1 << 18, c->xcr0 = 7, c->cr2 = 0;
            c->seg[1].sel = 0x10, c->cpl = 0, c->mode = 8;
            mmu_set_cpl(c);
            c->rip = CODE_VA + where, c->halted = c->nexc = c->irq = 0;
            jit_interpreted = 0;
            if (pass) jit_run(c), inside += !jit_interpreted;
            else while (!interp_step(c)) ;
            S *s = &o[pass];
            memset(s, 0, sizeof *s);
            memcpy(s->r, c->r, 128), memcpy(s->x, c->x, 256), memcpy(s->yh, c->yh, 256), memcpy(s->st, c->st, sizeof s->st);
            s->rip = c->rip, s->cr2 = c->cr2, s->nexc = c->nexc, s->fip = c->fip, s->fdp = c->fdp, s->fcw = c->fcw, s->fsw = c->fsw, s->ftw = c->ftw, s->mxcsr = c->mxcsr;
            for (int k = 0; k < 2; k++) memcpy(s->mem + k * 4096, dpage(c, 6 + k), 4096);
            memcpy(s->out, dpage(c, 5), 32);
            c->fcw = 0x37f, c->fsw = 0, c->ftw = 0;
        }
        if (memcmp(&o[0], &o[1], sizeof(S)) && bad++ < 8) {
            printf("XSAVE %d: /%d, mask %llx, header %llx, offset %x, kind %d, init %d: rip %llx/%llx nexc %llu/%llu", n, g, (unsigned long long)mask, (unsigned long long)zero[0], off, kind, init,
                   (unsigned long long)o[0].rip, (unsigned long long)o[1].rip, (unsigned long long)o[0].nexc, (unsigned long long)o[1].nexc);
            for (size_t k = 0, shown = 0; k < sizeof(S) && shown < 3; k += 8)
                if (memcmp((u8 *)&o[0] + k, (u8 *)&o[1] + k, 8)) printf(", at %zu %016llx/%016llx", k, *(unsigned long long *)((u8 *)&o[0] + k), *(unsigned long long *)((u8 *)&o[1] + k)), shown++;
            printf("\n");
        }
    }
    if (!no_afp && inside < rounds / 2) printf("XSAVE: only %d of %d stayed in the VM\n", inside, rounds), bad++;
    printf("XSAVE in the VM against the interpreter: %d cases, %d of them in the VM, %d mismatches\n", rounds, inside, bad);
    interp_avx = was, c->cr0 &= ~12ull, c->xcr0 = 1, c->cr4 &= ~(1ull << 18), c->mxcsr = 0x1f80;
    c->fip = c->fdp = 0;
    return bad;
}
static void fx_state(CPU *c, FxState *s, const u8 *buf, int n) {
    memset(s, 0, sizeof *s);
    s->fl = get_rflags(c), s->rip = c->rip, s->nexc = c->nexc, s->cr2 = c->cr2;
    s->fip = c->fip, s->fdp = c->fdp, s->fsbase = c->fsbase, s->gsbase = c->gsbase;
    s->fcw = c->fcw, s->fsw = c->fsw, s->ftw = c->ftw, s->mxcsr = c->mxcsr;
    s->cpl = c->cpl, s->mode = c->mode, s->halted = c->halted;
    memcpy(s->r, c->r, sizeof s->r), memcpy(s->seg, c->seg, sizeof s->seg);
    memcpy(s->x, c->x, sizeof s->x), memcpy(s->yh, c->yh, sizeof s->yh), memcpy(s->st, c->st, sizeof s->st);
    memcpy(s->frame, dpage(c, 8) + 2048 - 48, 48);
    memcpy(s->mem, buf, n);
}
static int check_fxsave(CPU *c) {
    enum { TS = 8, EM = 4, SUP = 0xb100, SPLIT = 0xff00 };
    // Nonzero mx: restore only. The second page of SPLIT is missing, even when MXCSR is invalid.
    static const struct { int mode, at, vec, cr0, lock; u32 mx; } cases[] = {
        {8, 0xa100}, {4, 0xa100}, {2, 0xa100},
        {4, 0x10000 - 288}, {8, 0x10000 - 416}, // unused slots on the next, unmapped page
        {8, 0xa100, V_NM, TS}, {8, 0xa100, V_NM, EM}, {8, 0xa108, V_NM, TS | EM},
        {8, SPLIT, V_NM, TS}, {8, 0xa108, V_GP}, {8, SPLIT, V_PF}, {8, SUP, V_PF},
        {8, 0xa100, V_UD, 0, 1}, {8, 0xa108, V_UD, TS, 1},
        {8, 0xa100, 0, 0, 0, 0x1fc0}, {8, 0xa100, 0, 0, 0, 0xffff},
        {8, 0xa100, V_GP, 0, 0, 0x11f80}, {8, 0xa100, V_GP, 0, 0, 0x80001f80},
        {8, SPLIT, V_PF, 0, 0, 0x11f80}, {4, 0xa100, V_GP, 0, 0, 0x11f80},
    };
    int bad = 0, count = 0;
    fp_tables(c);
    ((u64 *)c->ram)[1536 + (SUP >> 12)] &= ~4ull;
    mmu_reset(c);
    for (u32 k = 0; k < sizeof cases / sizeof *cases; k++) {
        int mode = cases[k].mode, at = cases[k].at, vec = cases[k].vec;
        int n = at > 0xfe00 ? 0x10000 - at : 512, nx = mode == 8 ? 256 : 128;
        u8 *buf = dpage(c, at >> 12) + (at & 4095);
        u32 mx = cases[k].mx ? cases[k].mx : 0x1f80;
        for (int op = !!cases[k].mx; op <= 1; op++) {
            u8 code[] = {0xf0, 0x0f, 0xae, op << 3 | (mode == 2 ? 7 : 3), 0xf4}; // [bx] or [e/rbx]
            int skip = !cases[k].lock, len = sizeof code - skip, off = 0x19000 + k * 32 + op * 16;
            u64 rip = mode == 8 ? CODE_VA + off : mode == 4 ? CODE32 + off : off & 0xffff;
            ram_write(c, 0x400000 + off, code + skip, len);
            FxState in, ref, got;
            for (int pass = (at == SUP || mode != 8) ? 2 : 0; pass < 4; pass++) {
                int user = pass >= 2;
                fp_start(c, user, rip);
                c->cr0 = (c->cr0 & ~12ull) | cases[k].cr0;
                c->fsbase = 0x1111222233334444ull, c->gsbase = 0x5555666677778888ull;
                if (mode != 8) {
                    c->mode = mode;
                    c->seg[1] = (Seg){.sel = 0x23, .attr = 0xc0fb, .limit = ~0u};
                    c->seg[2] = c->seg[3] = (Seg){.sel = 0x2b, .attr = 0xc0f3, .limit = ~0u};
                    c->r[RSP] = DATA32 + 0x9800;
                    if (mode == 2) {
                        c->seg[1].base = CODE32 + 0x10000, c->seg[1].attr = 0xfb;
                        c->seg[3].base = DATA32;
                    }
                }
                c->r[RBX] = (mode == 8 ? DATA_VA : mode == 4 ? DATA32 : 0) + at;
                c->fcw = 0x037e, c->fsw = (k & 7) << 11 | 0x8081; // FX instructions do not wait for #MF
                c->ftw = (u8)(k * 37 + 11), c->fip = 0x123456789abcdef0ull + k, c->fdp = 0xfedcba9876543210ull ^ k;
                c->mxcsr = 0x1f80;
                for (int j = 0; j < 16; j++) {
                    c->x[j].q[0] = 0x0123456789abcdefull * (j + 1) + k;
                    c->x[j].q[1] = 0xfedcba9876543210ull * (j + 1) ^ (u64)k << 40;
                    memset(&c->yh[j], 0x80 + j, 16);
                }
                for (int j = 0; j < 8; j++)
                    c->st[j] = (F80){0x4000800000000000ull + j * 0x101010101010101ull + k, (u16)(j * 0x1111 + k)};
                for (int j = 0; j < n; j++)
                    buf[j] = op ? (u8)(j * 73 + k * 19 + 5) : 0x5a;
                if (op)
                    memcpy(buf + 24, &(u64){mx | 0xffffull << 32}, 8);
                fx_state(c, &in, buf, n);
                u64 before = c->ninterp;
                if (pass & 1) jit_run(c);
                else while (!interp_step(c)) ;
                fx_state(c, &got, buf, n);
                if (!(pass & 1))
                    ref = got;
                int err = vec == V_GP || vec == V_PF;
                u64 pf = (user << 2) | (!op << 1) | (at == SUP);
                u64 cr2 = vec == V_PF ? DATA_VA + (at == SUP ? SUP : 0x10000) : in.cr2;
                int ok = !memcmp(&ref, &got, sizeof got) && got.halted == 1 && got.nexc == !!vec && got.cr2 == cr2 &&
                         got.rip == (vec ? fp_handler + vec + 1 : rip + len) && !memcmp(in.yh, got.yh, sizeof in.yh);
                if (vec)
                    ok &= got.r[RSP] == DATA_VA + 0x8800 - (err ? 48 : 40) && got.frame[1] == rip &&
                          (!err || got.frame[0] == (vec == V_PF ? pf : 0));
                if (vec || !op)
                    ok &= got.fcw == in.fcw && got.fsw == in.fsw && got.ftw == in.ftw && got.fip == in.fip && got.fdp == in.fdp &&
                          got.mxcsr == in.mxcsr && !memcmp(in.st, got.st, sizeof in.st) && !memcmp(in.x, got.x, sizeof in.x);
                if (vec || op)
                    ok &= !memcmp(in.mem, got.mem, n);
                else // XP x64 uses the last 96 bytes; outside 64-bit mode even the XMM8..15 slots stay untouched.
                    ok &= !memcmp(buf + 160, in.x, nx) && !memcmp(buf + 160 + nx, in.mem + 160 + nx, n - 160 - nx) &&
                          *(u64 *)(buf + 8) == (u32)in.fip && *(u64 *)(buf + 16) == (u32)in.fdp &&
                          *(u32 *)(buf + 24) == in.mxcsr && *(u32 *)(buf + 28) == 0xffff;
                if (!vec && op)
                    ok &= got.fip == *(u32 *)(buf + 8) && got.fdp == *(u32 *)(buf + 16) &&
                          got.mxcsr == mx && !memcmp(got.x, buf + 160, nx) &&
                          (mode == 8 || !memcmp(got.x + 8, in.x + 8, 128));
                if ((pass & 1) && !vec && mode == 8 && n == 512 && mx == in.mxcsr)
                    ok &= c->ninterp - before == (u64)user; // only the CPL 3 HLT
                if (!ok)
                    printf("%s fx%s %u mode %d cpl%d: want vector %d, exc %llu rip %llx frame %llx/%llx cr2 %llx mxcsr %x interpreted %llu\n",
                           pass & 1 ? "jit" : "interp", op ? "rstor" : "save", k, mode * 8, user * 3, vec, got.nexc,
                           got.rip, got.frame[0], got.frame[1], got.cr2, got.mxcsr, c->ninterp - before), bad++;
                count++;
            }
        }
    }
    printf("FXSAVE/FXRSTOR modes and faults: %d runs, %d mismatches\n", count, bad);
    jit_reset_user(c);
    return bad;
}
// Test both formats through the VM helpers. A restore reads a read-only page, then MOVUPS must see
// the restored SIMD registers immediately, before a VM exit can spill the old values over them.
static int check_state_formats(CPU *c) {
    static const u8 prefixes[] = {0, 0x40, 0x48};
    static const struct { u8 g, mask, init; } ops[] = {
        {0}, {1}, {4, 3}, {5, 3}, {6, 3}, {5, 2}, {6, 1, 1}, {5, 1, 1}
    };
    int bad = 0, count = 0, was = interp_avx;
    fp_tables(c);
    interp_avx = 1, c->cr4 |= 1 << 18, c->xcr0 = 7;
    ((u64 *)c->ram)[1536 + 6] &= ~2ull;
    mmu_reset(c);
    for (u32 k = 0; k < sizeof ops / sizeof *ops; k++) {
        int g = ops[k].g, restore = g == 1 || g == 5, init = ops[k].init, page = restore ? 6 : 7;
        u8 *a = dpage(c, page), *out = dpage(c, 4);
        for (u32 j = 0; j < sizeof prefixes; j++) {
            u8 rex = prefixes[j], code[] = {rex, 0x0f, 0xae, g << 3 | 3, 0x0f, 0x11, 0x1e, 0x44, 0x0f, 0x11, 0x7e, 16, 0xf4};
            u64 mask = rex == 0x48 ? ~0ull : 0xffffffff;
            int off = 0x19400 + k * 64 + j * 16, len = sizeof code - !rex;
            ram_write(c, 0x400000 + off, code + !rex, len);
            for (int user = 0; user <= (g < 2); user++) { // direct and SVC #5; XSAVE helpers are CPL 0 only
                u64 ip = 0x123489abcdefull, dp = 0x5678fedcba98ull, rip = CODE_VA + off;
                fp_start(c, user, rip);
                c->r[RBX] = DATA_VA + page * 4096, c->r[RSI] = DATA_VA + 0x4000;
                c->r[RAX] = ops[k].mask;
                c->fcw = 0x37f, c->fsw = c->ftw = 0, c->mxcsr = 0x1f80;
                memset(c->st, 0, sizeof c->st);
                c->fip = init && !restore ? 0 : ip, c->fdp = init && !restore ? 0 : dp;
                memset(c->x, 0x11, sizeof c->x), memset(c->yh, 0x22, sizeof c->yh);
                memset(out, 0, 32);
                memset(a, 0xa5, 832), memset(a + 512, 0, 64);
                a[512] = init && restore ? 0 : 3;
                if (restore) {
                    *(u16 *)a = 0x77f, *(u16 *)(a + 2) = 3 << 11, a[4] = 0x5a;
                    *(u64 *)(a + 8) = dp, *(u64 *)(a + 16) = ip, *(u32 *)(a + 24) = c->mxcsr;
                    memset(a + 208, 0x33, 16), memset(a + 400, 0xff, 16);
                }
                u8 image[832];
                memcpy(image, a, sizeof image);
                u64 before = c->ninterp;
                jit_run(c);
                int ok = c->halted == 1 && !c->nexc && c->rip == rip + len && c->ninterp - before == (u64)user;
                if (restore) {
                    int x87 = g == 1 || (ops[k].mask & 1);
                    ok &= c->fip == (!x87 ? ip : init ? 0 : dp & mask) && c->fdp == (!x87 ? dp : init ? 0 : ip & mask) &&
                          c->fcw == (x87 && !init ? 0x77f : 0x37f) && !memcmp(a, image, sizeof image);
                } else if (init)
                    ok &= a[512] == 2 && !memcmp(a, image, 512); // XSAVEOPT omits initial x87
                else
                    ok &= *(u64 *)(a + 8) == (ip & mask) && *(u64 *)(a + 16) == (dp & mask) &&
                          !memcmp(a + 416, image + 416, 96) && (g == 0 || a[512] == 3);
                for (int i = 0; i < 16; i++)
                    ok &= out[i] == (restore && !init ? 0x33 : 0x11) && out[16 + i] == (restore && !init ? 0xff : 0x11);
                if (!ok)
                    printf("state /%d rex %x cpl%d mask %d init %d: ip/dp %llx/%llx image %llx/%llx bv %x xmm3/15 %x/%x interpreted %llu\n",
                           g, rex, user * 3, ops[k].mask, init, c->fip, c->fdp, *(u64 *)(a + 8), *(u64 *)(a + 16), a[512],
                           out[0], out[16], c->ninterp - before), bad++;
                count++;
            }
        }
    }
    printf("FXSAVE and XSAVE formats in the VM: %d runs, %d mismatches\n", count, bad);
    interp_avx = was;
    jit_reset_user(c);
    return bad;
}
static int ed_bad, ed_total;
static CPU *ed_cpu;
static void ed_test_hook(const char *nm, int osz, int cnt, const u8 *code, int len, const u64 *r, u64 fl, u32 flmask) {
    ed_total++;
    (void)flmask;
    CPU *c = ed_cpu;
    u8 full[32];
    memcpy(full, code, len), full[len] = 0xf4;
    ram_write(c, 0x400000 + 0x20000, full, len + 1);
    struct { u64 r[16], fl; u8 mem[4096]; } o[2];
    for (int pass = 0; pass < 2; pass++) {
        memcpy(dpage(c, 4), ed_pat, 4096);
        memcpy(c->r, r, 128);
        set_rflags(c, fl);
        c->rip = CODE_VA + 0x20000;
        c->halted = c->nexc = c->irq = 0;
        c->mode = 8, c->cpl = 0, c->cr0 |= CR0_PG;
        c->seg[1].attr = 0xaf9b, c->seg[2].attr = 0xcf93;
        if (pass)
            jit_run(c);
        else
            while (!interp_step(c)) ;
        memcpy(o[pass].r, c->r, 128), o[pass].fl = get_rflags(c);
        memcpy(o[pass].mem, dpage(c, 4), 4096);
        if (c->halted != 1 || c->nexc || c->rip != CODE_VA + 0x20000 + len + 1) {
            if (ed_bad++ < 20)
                printf("edge %s width %d count %d pass %d: halted %d exc %llu rip %llx\n", nm, osz, cnt, pass, c->halted, c->nexc, c->rip);
        }
    }
    if (memcmp(o[0].r, o[1].r, 128) || ((o[0].fl ^ o[1].fl) & STATUS) || memcmp(o[0].mem, o[1].mem, 4096)) {
        if (ed_bad++ < 20) {
            printf("EDGE MISMATCH %s width %d count %d:", nm, osz, cnt);
            for (int j = 0; j < len; j++)
                printf(" %02x", code[j]);
            puts("");
            for (int j = 0; j < 16; j++)
                if (o[0].r[j] != o[1].r[j])
                    printf("  r%d: in %llx interp %llx jit %llx\n", j, (unsigned long long)r[j], (unsigned long long)o[0].r[j], (unsigned long long)o[1].r[j]);
            if ((o[0].fl ^ o[1].fl) & STATUS)
                printf("  flags in %llx interp %llx jit %llx\n", (unsigned long long)fl,
                       (unsigned long long)(o[0].fl & STATUS), (unsigned long long)(o[1].fl & STATUS));
            for (int j = 0; j < 4096; j++)
                if (o[0].mem[j] != o[1].mem[j]) {
                    printf("  mem %x: in %02x interp %02x jit %02x\n", j, ed_pat[j], o[0].mem[j], o[1].mem[j]);
                    break;
                }
        }
    }
}
/* SSE edge values: NaN payloads, signalling NaNs, denormals under every MXCSR
   rounding/FTZ/DAZ combination, PACK saturation, PSHUFB indexes, ROUND modes.
   One instruction at a time, JIT against the interpreter. */
typedef struct { Xmm x[16]; u64 r[16], mm[8]; u32 fl, mx; u8 mem[64]; u64 nexc; int halted; u16 x87[10]; } SeRes;
static SeRes se_ra, se_rb;
static int se_badn, se_nn, se_shown;
static Xmm se_x0, se_x1, se_x2;
static u64 se_mmv[8], se_gpv[16];
static u32 se_mxv;
static const char *se_nm;
static Xmm se_u4(u32 a, u32 b, u32 c, u32 d) { Xmm x; x.d[0] = a, x.d[1] = b, x.d[2] = c, x.d[3] = d; return x; }
static Xmm se_u2(u64 a, u64 b) { Xmm x; x.q[0] = a, x.q[1] = b; return x; }
static Xmm se_b8(const u8 *v) { Xmm x; memcpy(x.b, v, 16); return x; }
static Xmm se_b16(const s16 *v) { Xmm x; memcpy(x.w, v, 16); return x; }
static Xmm se_b32(const s32 *v) { Xmm x; memcpy(x.d, v, 16); return x; }
static u64 se_q(const void *v) { u64 u; memcpy(&u, v, 8); return u; }
static u32 se_f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static u64 se_d2u(double d) { u64 u; memcpy(&u, &d, 8); return u; }
static void se_rst(void) {
    memset(&se_x0, 0, sizeof se_x0), memset(&se_x1, 0, sizeof se_x1), memset(&se_x2, 0, sizeof se_x2);
    memset(se_mmv, 0, sizeof se_mmv), memset(se_gpv, 0, sizeof se_gpv), se_mxv = 0x1f80;
}
static void se_setup(CPU *c) {
    u8 *sc = dpage(c, 4);
    memset(sc, 0, 256);
    memcpy(sc, &se_x0, 16), memcpy(sc + 16, &se_x1, 16);
    memcpy(sc + 32, &se_mxv, 4);
    memset(sc + 64, 0xa5, 64);
    for (int j = 0; j < 16; j++)
        c->x[j] = se_u2(0x5eed0000ull + j, 0xbeef0000ull + j);
    c->x[0] = se_x0, c->x[1] = se_x1, c->x[2] = se_x2;
    for (int j = 0; j < 8; j++)
        c->st[j] = (F80){se_mmv[j], 0x4000 + j};
    c->ftw = 0x5a, c->fsw = 3 << 11, c->fcw = 0x37f;
    memcpy(c->r, se_gpv, sizeof c->r);
    c->r[RBX] = DATA_VA + 0x4000, c->r[RSP] = DATA_VA + 0xc000;
    set_rflags(c, STATUS | 0x202);
    c->mxcsr = 0x1f80, c->rip = CODE_VA + 0x22000, c->halted = c->irq = c->nexc = 0;
}
static void se_cap(CPU *c, SeRes *o) {
    memcpy(o->x, c->x, sizeof o->x), memcpy(o->r, c->r, sizeof o->r);
    for (int j = 0; j < 8; j++) o->mm[j] = c->st[j].m, o->x87[j] = c->st[j].se;
    o->x87[8] = c->fsw, o->x87[9] = c->ftw; // MMX marks every register used and sets TOP to 0
    o->fl = get_rflags(c) & STATUS;
    memcpy(&o->mx, dpage(c, 4) + 36, 4);
    memcpy(o->mem, dpage(c, 4) + 64, 64);
    o->nexc = c->nexc, o->halted = c->halted;
}
/* Without FEAT_AFP and with FTZ and DAZ on, translated code makes a result 0 that rounds up to the smallest normal number (see
 * the comment before denormal_slow in jit.c). Allows that and nothing else, by making the two results the same. */
static int se_edge_zero;
static void se_allow(void) {
    if (!no_afp || (se_mxv & 0x8040) != 0x8040)
        return;
    u32 *a = (u32 *)&se_ra.x[0], *b = (u32 *)&se_rb.x[0];
    for (int k = 0; k < 4; k++)
        if (a[k] != b[k] && (a[k] & 0x7fffffff) == 0x800000 && b[k] == (a[k] & 0x80000000))
            b[k] = a[k], se_edge_zero++;
    for (int k = 0; k < 2; k++)
        if (se_ra.x[0].q[k] << 1 == 1ull << 53 && se_rb.x[0].q[k] == (se_ra.x[0].q[k] & 1ull << 63))
            se_rb.x[0].q[k] = se_ra.x[0].q[k], se_edge_zero++;
}
static void se_run(CPU *c, const u8 *code, int len) {
    se_setup(c);
    ram_write(c, 0x400000 + 0x22000, code, len);
    while (!interp_step(c)) ;
    se_cap(c, &se_ra);
    se_setup(c);
    ram_write(c, 0x400000 + 0x22000, code, len);
    jit_run(c);
    se_cap(c, &se_rb);
    se_allow();
    se_nn++;
    if (memcmp(se_ra.x, se_rb.x, sizeof se_ra.x) || memcmp(se_ra.r, se_rb.r, sizeof se_ra.r) ||
        memcmp(se_ra.mm, se_rb.mm, sizeof se_ra.mm) || memcmp(se_ra.mem, se_rb.mem, 64) ||
        memcmp(se_ra.x87, se_rb.x87, sizeof se_ra.x87) || se_ra.fl != se_rb.fl || se_ra.mx != se_rb.mx || se_ra.nexc != se_rb.nexc || se_ra.halted != se_rb.halted) {
        se_badn++;
        if (se_shown++ < 40) {
            printf("SSE edge %s mxcsr %x code", se_nm, se_mxv);
            for (int j = 0; j < len; j++) printf(" %02x", code[j]);
            printf("\n  x0 interp %llx:%llx jit %llx:%llx fl %x/%x mx %x/%x nexc %llu/%llu\n",
                   se_ra.x[0].q[1], se_ra.x[0].q[0], se_rb.x[0].q[1], se_rb.x[0].q[0], se_ra.fl, se_rb.fl, se_ra.mx, se_rb.mx,
                   se_ra.nexc, se_rb.nexc);
            for (int j = 0; j < 16; j++) {
                if (memcmp(&se_ra.x[j], &se_rb.x[j], 16))
                    printf("  x%d interp %llx:%llx jit %llx:%llx\n", j, se_ra.x[j].q[1], se_ra.x[j].q[0], se_rb.x[j].q[1], se_rb.x[j].q[0]);
                if (se_ra.r[j] != se_rb.r[j])
                    printf("  r%d in %llx interp %llx jit %llx\n", j, se_gpv[j], se_ra.r[j], se_rb.r[j]);
            }
            for (int j = 0; j < 8; j += 8)
                if (memcmp(se_ra.mem + j, se_rb.mem + j, 8)) {
                    printf("  mem interp %llx jit %llx\n", *(u64 *)(se_ra.mem + j), *(u64 *)(se_rb.mem + j));
                    break;
                }
        }
    }
}
static int check_edges(CPU *c) {
    ed_bad = ed_total = 0;
    ed_cpu = c;
    ed_hook = ed_test_hook;
    edge_all();
    ed_hook = 0;
    printf("instruction edges: %d cases, %d mismatches\n", ed_total, ed_bad);
    return ed_bad != 0;
}

static int se_enc(u8 *p, int px, int map, int opc, int modrm, int imm) {
    int n = 0;
    if (px == 1) p[n++] = 0x66;
    else if (px == 2) p[n++] = 0xf3;
    else if (px == 3) p[n++] = 0xf2;
    p[n++] = 0x0f;
    if (map == 2) p[n++] = 0x38;
    else if (map == 3) p[n++] = 0x3a;
    p[n++] = opc, p[n++] = modrm;
    if (imm >= 0) p[n++] = imm;
    return n;
}
static int se_rr(u8 *p, int px, int map, int opc, int reg, int rm, int imm) { return se_enc(p, px, map, opc, 0xc0 | reg << 3 | rm, imm); }
static int se_rm16(u8 *p, int px, int map, int opc, int reg, int imm) {
    int n = 0;
    if (px == 1) p[n++] = 0x66;
    else if (px == 2) p[n++] = 0xf3;
    else if (px == 3) p[n++] = 0xf2;
    p[n++] = 0x0f;
    if (map == 2) p[n++] = 0x38;
    else if (map == 3) p[n++] = 0x3a;
    p[n++] = opc, p[n++] = 0x43 | reg << 3, p[n++] = 0x10;
    if (imm >= 0) p[n++] = imm;
    return n;
}
static int se_ldmx(u8 *p) { p[0] = 0x0f, p[1] = 0xae, p[2] = 0x53, p[3] = 0x20; return 4; }
static int se_end(u8 *p) { p[0] = 0x0f, p[1] = 0xae, p[2] = 0x5b, p[3] = 0x24, p[4] = 0xf4; return 5; }
static void se_rrcase(CPU *c, const char *nm, int px, int map, int opc, int reg, int rm, int imm) {
    u8 code[24];
    int n = se_ldmx(code);
    n += se_rr(code + n, px, map, opc, reg, rm, imm);
    n += se_end(code + n);
    se_nm = nm, se_run(c, code, n);
}
/* LEA in 64-bit mode with every operand and address size: a register onto itself, too, whose upper half must go. */
static int check_lea(CPU *c) {
    int bad0 = se_badn, n0 = se_nn;
    for (int k = 0; k < 16 * 16 * 4 * 8; k++) {
        int base = k & 15, reg = k >> 4 & 15, disp = k >> 8 & 3, form = k >> 10, n = 0;
        u8 code[16];
        if (disp == 3 || (base & 7) == 4)
            continue;
        se_rst();
        for (int j = 0; j < 16; j++)
            se_gpv[j] = 0x8123456789abcdefull * (2 * j + 1);
        if (form & 4)
            code[n++] = 0x66;
        if (form & 1)
            code[n++] = 0x67;
        code[n++] = 0x40 | (form & 2) << 2 | reg >> 3 << 2 | base >> 3;
        code[n++] = 0x8d, code[n++] = 0x80 | (reg & 7) << 3 | (base & 7);
        s32 d = disp == 1 ? 16 : disp == 2 ? -4096 : 0;
        memcpy(code + n, &d, 4), code[n + 4] = 0xf4;
        se_nm = "lea", se_run(c, code, n + 5);
    }
    printf("LEA: %d cases, %d mismatches\n", se_nn - n0, se_badn - bad0);
    return se_badn - bad0;
}
static void se_rmcase(CPU *c, const char *nm, int px, int map, int opc, int reg, int imm) {
    u8 code[24];
    int n = se_ldmx(code);
    n += se_rm16(code + n, px, map, opc, reg, imm);
    n += se_end(code + n);
    se_nm = nm, se_run(c, code, n);
}
static void se_rrwcase(CPU *c, const char *nm, int px, int map, int opc, int reg, int rm, int imm) {
    u8 code[24];
    int n = se_ldmx(code);
    code[n++] = 0x48;
    n += se_rr(code + n, px, map, opc, reg, rm, imm);
    n += se_end(code + n);
    se_nm = nm, se_run(c, code, n);
}
static const u64 se_fpr[] = {
    0x7fc00001, 0x3f800000, 0x3f800000, 0x7fc00001, 0x7f800001, 0x3f800000, 0x3f800000, 0x7f800001,
    0x7f800001, 0xffc12345, 0xffc12345, 0x7f800001, 0x7f800000, 0xff800000, 0xff800000, 0x7f800000,
    0x00000000, 0x7f800000, 0x80000000, 0x80000000, 0x007fffff, 0x007fffff, 0x007fffff, 0x00800000,
    0x00000001, 0x00000001, 0x80000001, 0x3f800000, 0x7f7fffff, 0x7f7fffff, 0x3fc00000, 0x40200000,
    0x00000000, 0x80000000, 0xbf800000, 0x00000001,
};
static const u64 se_dpr[] = {
    0x7ff8000000000001ull, 0x3ff0000000000000ull, 0x3ff0000000000000ull, 0x7ff8000000000001ull,
    0x7ff0000000000001ull, 0x3ff0000000000000ull, 0x3ff0000000000000ull, 0x7ff0000000000001ull,
    0x7ff0000000000001ull, 0xfff8000000012345ull, 0x7ff0000000000000ull, 0xfff0000000000000ull,
    0x0000000000000000ull, 0x7ff0000000000000ull, 0x000fffffffffffffull, 0x000fffffffffffffull,
    0x000fffffffffffffull, 0x0010000000000000ull, 0x0000000000000001ull, 0x0000000000000001ull,
    0x8000000000000001ull, 0x3ff0000000000000ull, 0x7fefffffffffffffull, 0x7fefffffffffffffull,
    0x3ff8000000000000ull, 0x4004000000000000ull,
};
static const u32 se_mxs[] = {0x1f80, 0x1f80 | 1 << 13, 0x1f80 | 2 << 13, 0x1f80 | 3 << 13, 0x1f80 | 1 << 15, 0x1f80 | 1 << 6, 0x1f80 | 3 << 13 | 1 << 15 | 1 << 6};
static void se_bin(CPU *c, const char *nm, int px, int opc, const u64 *pr, int np, const u32 *mxs, int nmx) {
    int wide = px == 1 || px == 3, scal = px >= 2;
    for (int i = 0; i < np; i++)
        for (int m = 0; m < nmx; m++) {
            u8 code[24];
            int n = se_ldmx(code);
            se_rst();
            se_nm = nm, se_mxv = mxs[m];
            u64 A = pr[2 * i], B = pr[2 * i + 1];
            if (wide)
                se_x0 = scal ? se_u2(A, 0x1111111111111111ull) : se_u2(A, A),
                se_x1 = scal ? se_u2(B, 0x2222222222222222ull) : se_u2(B, B);
            else
                se_x0 = scal ? se_u4((u32)A, 0x11111111, 0x22222222, 0x33333333) : se_u4((u32)A, (u32)A, (u32)A, (u32)A),
                se_x1 = scal ? se_u4((u32)B, 0x44444444, 0x55555555, 0x66666666) : se_u4((u32)B, (u32)B, (u32)B, (u32)B);
            n += se_rr(code + n, px, 0, opc, 0, 1, -1);
            n += se_end(code + n);
            se_run(c, code, n);
        }
}
static void se_un(CPU *c, const char *nm, int px, int opc, const u64 *vs, int nv, const u32 *mxs, int nmx) {
    int wide = px == 1 || px == 3, scal = px >= 2;
    for (int i = 0; i < nv; i++)
        for (int m = 0; m < nmx; m++) {
            u8 code[24];
            int n = se_ldmx(code);
            se_rst();
            se_nm = nm, se_mxv = mxs[m];
            se_x0 = se_u2(0xaaaaaaaaaaaaaaa1ull, 0xbbbbbbbbbbbbbbbbull);
            if (wide)
                se_x1 = scal ? se_u2(vs[i], 0x2222222222222222ull) : se_u2(vs[i], vs[i]);
            else
                se_x1 = scal ? se_u4((u32)vs[i], 0x44444444, 0x55555555, 0x66666666) : se_u4((u32)vs[i], (u32)vs[i], (u32)vs[i], (u32)vs[i]);
            n += se_rr(code + n, px, 0, opc, 0, 1, -1);
            n += se_end(code + n);
            se_run(c, code, n);
        }
}
/* Every SSE instruction that rounds or compares, in all rounding, FTZ and DAZ modes, on numbers that are often denormal or NaN.
 * The interpreter runs each one twice, with the chip's FEAT_AFP and as on a chip without it; the first is the reference. */
static int check_fp_modes(CPU *c, u64 seed) {
    static const struct { u8 px, map, opc; } op[] = {
        {0, 0, 0x51}, {1, 0, 0x51}, {2, 0, 0x51}, {3, 0, 0x51}, {0, 0, 0x52}, {2, 0, 0x52}, {0, 0, 0x53}, {2, 0, 0x53},
        {0, 0, 0x58}, {1, 0, 0x58}, {2, 0, 0x58}, {3, 0, 0x58}, {0, 0, 0x59}, {1, 0, 0x59}, {2, 0, 0x59}, {3, 0, 0x59},
        {0, 0, 0x5c}, {1, 0, 0x5c}, {2, 0, 0x5c}, {3, 0, 0x5c}, {0, 0, 0x5d}, {1, 0, 0x5d}, {2, 0, 0x5d}, {3, 0, 0x5d},
        {0, 0, 0x5e}, {1, 0, 0x5e}, {2, 0, 0x5e}, {3, 0, 0x5e}, {0, 0, 0x5f}, {1, 0, 0x5f}, {2, 0, 0x5f}, {3, 0, 0x5f},
        {0, 0, 0x5a}, {1, 0, 0x5a}, {2, 0, 0x5a}, {3, 0, 0x5a}, {0, 0, 0x5b}, {1, 0, 0x5b}, {2, 0, 0x5b},
        {1, 0, 0xe6}, {2, 0, 0xe6}, {3, 0, 0xe6}, {2, 0, 0x2c}, {3, 0, 0x2c}, {2, 0, 0x2d}, {3, 0, 0x2d}, {2, 0, 0x2a}, {3, 0, 0x2a},
        {0, 0, 0x2c}, {1, 0, 0x2c}, {0, 0, 0x2d}, {1, 0, 0x2d}, {0, 0, 0x2a}, {1, 0, 0x2a}, {0, 0, 0x2e}, {1, 0, 0x2e}, {0, 0, 0x2f}, {1, 0, 0x2f},
        {1, 0, 0x7c}, {3, 0, 0x7c}, {1, 0, 0x7d}, {3, 0, 0x7d}, {1, 0, 0xd0}, {3, 0, 0xd0},
        {0, 0, 0xc2}, {1, 0, 0xc2}, {2, 0, 0xc2}, {3, 0, 0xc2},
        {1, 3, 0x08}, {1, 3, 0x09}, {1, 3, 0x0a}, {1, 3, 0x0b}, {1, 3, 0x40}, {1, 3, 0x41}};
    static const u32 fs[] = {0, 0x80000000, 1, 0x80000001, 0x7fffff, 0x807fffff, 0x800000, 0x80800000, 0x800001, 0x3f800000, 0xbf800000, 0x3f000000, 0x3f7fffff,
                             0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00001, 0xffc12345, 0x7f800001, 0xff812345, 0x40200000, 0x4f000000, 0x20000000, 0x1fffffff};
    static const u64 ds[] = {0, 1ull << 63, 1, 0x8000000000000001, 0xfffffffffffff, 0x800fffffffffffff, 0x10000000000000, 0x8010000000000000, 0x10000000000001,
                             0x3ff0000000000000, 0xbff0000000000000, 0x3fe0000000000000, 0x3fefffffffffffff, 0x7fefffffffffffff, 0x7ff0000000000000, 0xfff0000000000000,
                             0x7ff8000000000001, 0xfff8000000012345, 0x7ff0000000000001, 0x380fffffffffffff, 0x3800000000000000, 0x3690000000000000, 0x380ffffff0000000,
                             0x47efffffffffffff, 0x41e0000000000000, 0x2000000000000000, 0x1fffffffffffffff};
    int afp = 0, soft = no_afp, bad = 0, n = 60000, was = se_badn;
    u64 sum = 0; // of the interpreter's results: the same on every chip
    size_t sz = sizeof afp;
    sysctlbyname("hw.optional.arm.FEAT_AFP", &afp, &sz, NULL, 0);
    se_shown = 0;
    rng_s = seed * 0x9E3779B97F4A7C15ull | 1;
    for (int k = 0; k < n; k++) {
        int o = rn(sizeof op / sizeof *op), dbl = rn(2);
        u64 v[4];
        for (int j = 0; j < 4; j++) {
            u64 r = rnd();
            if (dbl)
                v[j] = rn(4) ? ds[rn(sizeof ds / 8)] : r >> 12 | (u64)rn(3) << 52 | r << 63;
            else {
                u32 w[2];
                for (int h = 0; h < 2; h++)
                    w[h] = rn(4) ? fs[rn(sizeof fs / 4)] : (u32)(rnd() >> 41) | rn(3) << 23 | rn(2) << 31;
                memcpy(&v[j], w, 8);
            }
        }
        se_rst();
        se_nm = "mode", se_mxv = 0x1f80 | rn(4) << 13 | rn(2) << 15 | rn(2) << 6;
        se_x0 = se_u2(v[0], v[1]), se_x1 = se_u2(v[2], v[3]);
        for (int j = 0; j < 8; j++) se_mmv[j] = v[j & 3];
        for (int j = 0; j < 16; j++) se_gpv[j] = v[j & 3];
        int gpr = op[o].opc == 0x2a || op[o].opc == 0x2c || op[o].opc == 0x2d, rm = rn(4) != 0, imm = -1;
        if (op[o].map) imm = rn(op[o].opc < 0x40 ? 16 : 256);
        else if (op[o].opc == 0xc2) imm = rn(8);
        u8 code[32];
        int len = se_ldmx(code);
        if (gpr && op[o].px >= 2 && rn(2)) { // REX.W goes after the prefix
            code[len] = op[o].px == 2 ? 0xf3 : 0xf2, code[len + 1] = 0x48;
            len += 2;
            u8 tail[16];
            int m = se_rr(tail, op[o].px, 0, op[o].opc, 0, rm, imm);
            memcpy(code + len, tail + 1, m - 1), len += m - 1;
        } else
            len += se_rr(code + len, op[o].px, op[o].map, op[o].opc, 0, rm, imm);
        len += se_end(code + len);
        se_run(c, code, len); // the chip's own way: the JIT against the interpreter
        for (int j = 0; j < 2; j++)
            sum = (sum ^ se_ra.x[0].q[j]) * 0x100000001b3ull;
        sum = (sum ^ se_ra.r[0] ^ se_ra.mm[0] ^ se_ra.fl) * 0x100000001b3ull;
        if (!afp)
            continue;
        SeRes r[2];
        for (int j = 0; j < 2; j++) {
            memset(&r[j], 0, sizeof r[j]);
            se_setup(c);
            ram_write(c, 0x400000 + 0x22000, code, len);
            no_afp = j;
            while (!interp_step(c)) ;
            no_afp = soft;
            se_cap(c, &r[j]);
        }
        if (memcmp(&r[0], &r[1], sizeof r[0]) && bad++ < 20)
            printf("without FEAT_AFP px %d map %d op %02x imm %d mxcsr %x: x0 %llx:%llx, x1 %llx:%llx: %llx:%llx, should be %llx:%llx\n", op[o].px, op[o].map, op[o].opc, imm, se_mxv,
                   se_x0.q[1], se_x0.q[0], se_x1.q[1], se_x1.q[0], r[1].x[0].q[1], r[1].x[0].q[0], r[0].x[0].q[1], r[0].x[0].q[0]);
    }
    printf("floating point modes: %d cases, sum %016llx, %d mismatches (%d allowed zeros); with and without FEAT_AFP: %s, %d mismatches\n", n, sum, se_badn - was, se_edge_zero, afp ? "compared" : "this chip has none", bad);
    return bad + se_badn - was;
}
static int check_sse_edge(CPU *c) {
    se_badn = se_nn = se_shown = 0;
    static const struct { int o; const char *n; } fo[] = {{0x58, "ADD"}, {0x5c, "SUB"}, {0x59, "MUL"}, {0x5e, "DIV"}, {0x5d, "MIN"}, {0x5f, "MAX"}};
    for (int px = 0; px < 4; px++) {
        int wide = px == 1 || px == 3, scal = px >= 2;
        for (int k = 0; k < 6; k++)
            se_bin(c, fo[k].n, px, fo[k].o, wide ? se_dpr : se_fpr, wide ? (scal ? 10 : 13) : (scal ? 14 : 18), se_mxs, 7);
    }
    static const u64 fuv[] = {0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00001, 0x7f800001, 0x00000001, 0x007fffff, 0x00800000, 0x7f7fffff, 0x40000000};
    static const u64 duv[] = {0, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000001ull, 0x7ff0000000000001ull, 0x0000000000000001ull, 0x000fffffffffffffull, 0x0010000000000000ull, 0x7fefffffffffffffull, 0x4000000000000000ull};
    for (int px = 0; px < 4; px++) {
        int wide = px == 1 || px == 3;
        se_un(c, "SQRT", px, 0x51, wide ? duv : fuv, 13, se_mxs, 7);
        if (px == 0 || px == 2) {
            se_un(c, "RCP", px == 2 ? 2 : 0, 0x53, fuv, 13, se_mxs, 7);
            se_un(c, "RSQRT", px == 2 ? 2 : 0, 0x52, fuv, 13, se_mxs, 7);
        }
    }
    // CMPPS/PD predicates and COMISS/UCOMISS flags, with DAZ on denormals
    {
        static const u32 cmx[] = {0x1f80, 0x1f80 | 1 << 6, 0x1f80 | 1 << 15};
        for (int imm = 0; imm < 8; imm++)
            for (int m = 0; m < 3; m++) {
                for (int i = 0; i < 8; i++) {
                    se_rst(), se_mxv = cmx[m], se_x0 = se_u4((u32)se_fpr[2 * i], (u32)se_fpr[2 * i], (u32)se_fpr[2 * i], (u32)se_fpr[2 * i]),
                    se_x1 = se_u4((u32)se_fpr[2 * i + 1], (u32)se_fpr[2 * i + 1], (u32)se_fpr[2 * i + 1], (u32)se_fpr[2 * i + 1]);
                    se_rrcase(c, "CMPPS", 0, 0, 0xc2, 0, 1, imm);
                    se_rst(), se_mxv = cmx[m], se_x0 = se_u2(se_dpr[2 * i], se_dpr[2 * i]), se_x1 = se_u2(se_dpr[2 * i + 1], se_dpr[2 * i + 1]);
                    se_rrcase(c, "CMPPD", 1, 0, 0xc2, 0, 1, imm);
                }
            }
        for (int px2 = 0; px2 < 2; px2++) {
            int wide = px2 == 1;
            for (int oc = 0x2e; oc <= 0x2f; oc++)
                for (int m = 0; m < 3; m++)
                    for (int i = 0; i < 8; i++) {
                        se_rst(), se_mxv = cmx[m];
                        if (wide)
                            se_x0 = se_u2(se_dpr[2 * i], 0x1111111111111111ull), se_x1 = se_u2(se_dpr[2 * i + 1], 0x2222222222222222ull);
                        else
                            se_x0 = se_u4((u32)se_fpr[2 * i], 0x11111111, 0x22222222, 0x33333333), se_x1 = se_u4((u32)se_fpr[2 * i + 1], 0x44444444, 0x55555555, 0x66666666);
                        se_rrcase(c, "COMISS", px2, 0, oc, 0, 1, -1);
                    }
        }
    }
    // float to integer conversions in every rounding mode
    {
        static const u32 scvfb[] = {0, 0x80000000, 1, 0x80000001, 0x007fffff, 0x00800000, 0x7f800000, 0xff800000, 0x7fc00001, 0x7f800001, 0x7f7fffff};
        static const u64 scvdb[] = {0, 0x8000000000000000ull, 1, 0x8000000000000001ull, 0x000fffffffffffffull, 0x0010000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000001ull, 0x7ff0000000000001ull, 0x7fefffffffffffffull};
        float fv2[] = {0.5f, 1.5f, 2.5f, 3.5f, -0.5f, -1.5f, -2.5f, 2147483647.0f, -2147483648.0f, 2147483647.5f, 1e10f, -1e10f};
        double dv2[] = {0.5, 1.5, 2.5, 3.5, -0.5, -1.5, -2.5, -3.5, 2147483647.0, 2147483648.0, 2147483647.5, -2147483648.0, -2147483648.5, -2147483649.0, 1e10, -1e10, 4503599627370496.0};
        for (int rc = 0; rc < 4; rc++) {
            u32 mx = 0x1f80 | rc << 13;
            for (int i = 0; i < 12; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u4(se_f2u(fv2[i]), 0x44444444, 0x55555555, 0x66666666);
                se_rrcase(c, "CVTSS2SI", 2, 0, 0x2c, 0, 1, -1);
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u4(se_f2u(fv2[i]), 0x44444444, 0x55555555, 0x66666666);
                se_rrcase(c, "CVTTSS2SI", 2, 0, 0x2d, 0, 1, -1);
            }
            for (int i = 0; i < 11; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u4(scvfb[i], 0x44444444, 0x55555555, 0x66666666);
                se_rrcase(c, "CVTSS2SIb", 2, 0, 0x2c, 0, 1, -1);
            }
            for (int i = 0; i < 17; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u2(se_d2u(dv2[i]), 0x2222222222222222ull);
                se_rrcase(c, "CVTSD2SI", 3, 0, 0x2c, 0, 1, -1);
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u2(se_d2u(dv2[i]), 0x2222222222222222ull);
                se_rrcase(c, "CVTTSD2SI", 3, 0, 0x2d, 0, 1, -1);
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u2(se_d2u(dv2[i]), 0x2222222222222222ull);
                se_rrwcase(c, "CVTSD2SI64", 3, 0, 0x2d, 0, 1, -1);
            }
            for (int i = 0; i < 11; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u2(scvdb[i], 0x2222222222222222ull);
                se_rrcase(c, "CVTSD2SIb", 3, 0, 0x2c, 0, 1, -1);
            }
            double bigd[] = {9223372036854775808.0, -9223372036854775808.0, 4611686018427387904.0, 9007199254740992.0};
            for (int i = 0; i < 4; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = 0x5555555555555555ull, se_x1 = se_u2(se_d2u(bigd[i]), 0x2222222222222222ull);
                se_rrwcase(c, "CVTSD2SI64b", 3, 0, 0x2c, 0, 1, -1);
            }
            static const s64 siv[] = {0, 1, -1, 16777215, 16777216, 16777217, 2147483647, -2147483647LL - 1, 1000000007LL, -1000000007LL};
            for (int i = 0; i < 10; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = (u64)siv[i], se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444);
                se_rrcase(c, "CVTSI2SS", 2, 0, 0x2a, 0, 0, -1);
                se_rst(), se_mxv = mx, se_gpv[RAX] = (u64)siv[i], se_x0 = se_u2(0x1111111111111111ull, 0x2222222222222222ull);
                se_rrcase(c, "CVTSI2SD", 3, 0, 0x2a, 0, 0, -1);
            }
            static const s64 siv64[] = {4503599627370497LL, 9007199254740993LL, 9223372036854775807LL, -9223372036854775807LL - 1};
            for (int i = 0; i < 4; i++) {
                se_rst(), se_mxv = mx, se_gpv[RAX] = (u64)siv64[i], se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444);
                se_rrwcase(c, "CVTSI2SS64", 2, 0, 0x2a, 0, 0, -1);
                se_rst(), se_mxv = mx, se_gpv[RAX] = (u64)siv64[i], se_x0 = se_u2(0x1111111111111111ull, 0x2222222222222222ull);
                se_rrwcase(c, "CVTSI2SD64", 3, 0, 0x2a, 0, 0, -1);
            }
        }
    }
    // packed conversions and ROUNDPS/PD/SS/SD in every mode
    {
        static const u32 fmx[] = {0x1f80, 0x1f80 | 1 << 6, 0x1f80 | 1 << 15};
        for (int m = 0; m < 3; m++)
            for (int i = 0; i + 1 < 13; i += 2) {
                se_rst(), se_mxv = fmx[m], se_x1 = se_u4((u32)fuv[i], (u32)fuv[i + 1], 0x55555555, 0x66666666);
                se_rrcase(c, "CVTPS2PD", 0, 0, 0x5a, 0, 1, -1);
                se_rst(), se_mxv = fmx[m], se_x1 = se_u2(duv[i], duv[i + 1]);
                se_rrcase(c, "CVTPD2PS", 1, 0, 0x5a, 0, 1, -1);
            }
        for (int m = 0; m < 3; m++)
            for (int i = 0; i < 13; i++) {
                se_rst(), se_mxv = fmx[m], se_x0 = se_u2(0x1111111111111111ull, 0x2222222222222222ull), se_x1 = se_u4((u32)fuv[i], 0x44444444, 0x55555555, 0x66666666);
                se_rrcase(c, "CVTSS2SD", 2, 0, 0x5a, 0, 1, -1);
                se_rst(), se_mxv = fmx[m], se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444), se_x1 = se_u2(duv[i], 0x2222222222222222ull);
                se_rrcase(c, "CVTSD2SS", 3, 0, 0x5a, 0, 1, -1);
            }
        float fv3[] = {0.5f, 1.5f, 2.5f, -0.5f, -2.5f, 2147483647.0f, 1e10f, -1e10f, 8388609.0f};
        for (int rc = 0; rc < 4; rc++) {
            u32 mx = 0x1f80 | rc << 13;
            for (int i = 0; i < 9; i++) {
                se_rst(), se_mxv = mx, se_x1 = se_u4(se_f2u(fv3[i]), se_f2u(fv3[i]), se_f2u(fv3[i]), se_f2u(fv3[i]));
                se_rrcase(c, "CVTPS2DQ", 1, 0, 0x5b, 0, 1, -1);
                se_rst(), se_mxv = mx, se_x1 = se_u4(se_f2u(fv3[i]), se_f2u(fv3[i]), se_f2u(fv3[i]), se_f2u(fv3[i]));
                se_rrcase(c, "CVTTPS2DQ", 2, 0, 0x5b, 0, 1, -1);
                se_rst(), se_mxv = mx, se_x1 = se_u2(se_d2u((double)fv3[i]), se_d2u((double)fv3[i]));
                se_rrcase(c, "CVTTPD2DQ", 1, 0, 0xe6, 0, 1, -1);
                se_rst(), se_mxv = mx, se_x1 = se_u2(se_d2u((double)fv3[i]), se_d2u((double)fv3[i]));
                se_rrcase(c, "CVTPD2DQ", 3, 0, 0xe6, 0, 1, -1);
            }
            static const s64 siv2[] = {0, -1, 16777217, -2147483647LL - 1};
            for (int i = 0; i < 4; i++) {
                se_rst(), se_mxv = mx, se_x1 = se_u4((u32)siv2[i], (u32)siv2[i], (u32)siv2[i], (u32)siv2[i]);
                se_rrcase(c, "CVTDQ2PS", 0, 0, 0x5b, 0, 1, -1);
                se_rst(), se_mxv = mx, se_x1 = se_u4((u32)siv2[i], (u32)siv2[i], 0x55555555, 0x66666666);
                se_rrcase(c, "CVTDQ2PD", 2, 0, 0xe6, 0, 1, -1);
            }
        }
        static const u32 rvf[] = {0x3fc00000, 0x40200000, 0xbfa00000, 0xc0200000, 0x3f000000, 0xbf000000, 0x00000001, 0x80000001, 0x007fffff, 0x807fffff, 0x7fc00001, 0x7f800001, 0x4b000001};
        static const u64 rvd[] = {0x3ff8000000000000ull, 0x4004000000000000ull, 0xbff8000000000000ull, 0xc004000000000000ull, 0x3fe0000000000000ull, 0xbfe0000000000000ull, 0x0000000000000001ull, 0x8000000000000001ull, 0x000fffffffffffffull, 0x800fffffffffffffull, 0x7ff8000000000001ull, 0x7ff0000000000001ull, 0x4330000000000000ull};
        for (int form = 0; form < 4; form++) {
            int opc = 0x08 + form, wide = form & 1, scal = form >= 2;
            for (int imm = 0; imm < 8; imm++) {
                u32 mxl[6];
                int nm2 = 0;
                if (imm & 4)
                    for (int rc = 0; rc < 4; rc++) mxl[nm2++] = 0x1f80 | rc << 13;
                else
                    mxl[nm2++] = 0x1f80;
                if (imm == 2 || imm == 4)
                    mxl[nm2++] = 0x1f80 | 1 << 15, mxl[nm2++] = 0x1f80 | 1 << 6;
                for (int m = 0; m < nm2; m++)
                    for (int i = 0; i < 13; i++) {
                        se_rst(), se_mxv = mxl[m];
                        if (wide)
                            se_x1 = scal ? se_u2(rvd[i], 0x2222222222222222ull) : se_u2(rvd[i], rvd[i]),
                            se_x0 = scal ? se_u2(0x1111111111111111ull, 0x2222222222222222ull) : se_u2(0x1111111111111111ull, 0x2222222222222222ull);
                        else
                            se_x1 = scal ? se_u4(rvf[i], 0x44444444, 0x55555555, 0x66666666) : se_u4(rvf[i], rvf[i], rvf[i], rvf[i]),
                            se_x0 = scal ? se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444) : se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444);
                        se_rrcase(c, "ROUND", 1, 3, opc, 0, 1, imm);
                    }
            }
        }
    }
    // PACK saturation
    {
        static const s16 a1[8] = {-32768, -129, -128, 127, 128, 255, 32767, -1}, b1[8] = {32767, 256, -256, 0, 1, -1, 128, -129};
        se_rst(), se_x0 = se_b16(a1), se_x1 = se_b16(b1);
        se_rrcase(c, "PACKSSWB", 1, 0, 0x63, 0, 1, -1);
        se_rst(), se_x0 = se_b16(a1), se_x1 = se_b16(b1);
        se_rmcase(c, "PACKSSWBm", 1, 0, 0x63, 0, -1);
        static const s16 a2[8] = {-32768, -1, 0, 255, 256, 32767, 1000, -1000}, b2[8] = {255, 256, -1, 0, 32767, -32768, 127, 128};
        se_rst(), se_x0 = se_b16(a2), se_x1 = se_b16(b2);
        se_rrcase(c, "PACKUSWB", 1, 0, 0x67, 0, 1, -1);
        se_rst(), se_mmv[0] = se_q(a1), se_mmv[1] = se_q(b1), se_x0 = se_b16(a1), se_x1 = se_b16(b1);
        se_rrcase(c, "PACKSSWBmmx", 0, 0, 0x63, 0, 1, -1);
        static const s32 a3[4] = {-2147483647 - 1, -32769, -32768, 32767}, b3[4] = {32768, 2147483647, 0, -1};
        se_rst(), se_x0 = se_b32(a3), se_x1 = se_b32(b3);
        se_rrcase(c, "PACKSSDW", 1, 0, 0x6b, 0, 1, -1);
        se_rst(), se_x0 = se_b32(a3), se_x1 = se_b32(b3);
        se_rrcase(c, "PACKUSDW", 1, 2, 0x2b, 0, 1, -1);
        static const s32 a4[4] = {-2147483647 - 1, -1, 0, 65536}, b4[4] = {65535, 2147483647, 1, -32769};
        se_rst(), se_x0 = se_b32(a4), se_x1 = se_b32(b4);
        se_rrcase(c, "PACKUSDW2", 1, 2, 0x2b, 0, 1, -1);
        se_rst(), se_x0 = se_b32(a4), se_x1 = se_b32(b4);
        se_rrcase(c, "PACKSSDW2", 1, 0, 0x6b, 0, 1, -1);
    }
    // MOVQ2DQ and MOVDQ2Q: every pair of registers
    for (int k = 0; k < 64; k++)
        for (int px = 2; px < 4; px++) {
            se_rst(), se_x0 = se_u2(0x0123456789abcdefull, ~0ull), se_x1 = se_u2(0x8000000000000001ull, 5), se_x2 = se_u2(~0ull, 1);
            for (int j = 0; j < 8; j++) se_mmv[j] = 0x8123456789abcdefull * (2 * j + 1);
            se_rrcase(c, px == 2 ? "MOVQ2DQ" : "MOVDQ2Q", px, 0, 0xd6, k >> 3, k & 7, -1);
            for (int rex = 0x41; rex < 0x46; rex += rex == 0x41 ? 3 : 1) { // REX.B, REX.R, both: only the XMM register's number grows
                u8 code[16] = {px == 2 ? 0xf3 : 0xf2, rex, 0x0f, 0xd6, 0xc0 | k};
                se_run(c, code, 5 + se_end(code + 5));
            }
        }
    // PSHUFB, SSSE3 saturation and horizontal ops, PABS/PSIGN
    {
        u8 pa[16], pb[16] = {0, 1, 15, 16, 127, 128, 255, 129, 143, 144, 63, 64, 192, 2, 9, 17};
        for (int j = 0; j < 16; j++) pa[j] = (u8)(j * 7 + 1);
        se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
        se_rrcase(c, "PSHUFB", 1, 2, 0x00, 0, 1, -1);
        se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
        se_rmcase(c, "PSHUFBm", 1, 2, 0x00, 0, -1);
        u8 pb2[16];
        memset(pb2, 0x80, 16);
        se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb2);
        se_rrcase(c, "PSHUFB80", 1, 2, 0x00, 0, 1, -1);
        se_rst(), se_mmv[0] = se_q(pa), se_mmv[1] = se_q(pb), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
        se_rrcase(c, "PSHUFBmmx", 0, 2, 0x00, 0, 1, -1);
        // AES-NI and PCLMULQDQ: registers, memory, and one register as both operands
        for (int o = 0xdb; o <= 0xdf; o++) {
            se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
            se_rrcase(c, "AES", 1, 2, o, 0, 1, -1);
            se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
            se_rrcase(c, "AESsame", 1, 2, o, 0, 0, -1);
            se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
            se_rmcase(c, "AESm", 1, 2, o, 0, -1);
        }
        for (int k = 0; k < 256; k++) {
            se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
            se_rrcase(c, "PCLMULQDQ", 1, 3, 0x44, 0, k & 1, k);
            se_rst(), se_x0 = se_b8(pa), se_x1 = se_b8(pb);
            se_rrcase(c, "AESKEYGENASSIST", 1, 3, 0xdf, 0, k & 1, k);
        }
        static const u8 ma[16] = {128, 128, 255, 127, 0, 255, 128, 1, 200, 200, 255, 255, 90, 90, 1, 128};
        static const u8 mb[16] = {128, 128, 127, 128, 160, 255, 127, 127, 128, 128, 127, 127, 127, 127, 127, 127};
        se_rst(), se_x0 = se_b8(ma), se_x1 = se_b8(mb);
        se_rrcase(c, "PMADDUBSW", 1, 2, 0x04, 0, 1, -1);
        static const s16 ha[8] = {-32768, 32767, -32768, 32767, 16384, -16384, 0, 1}, hb[8] = {-32768, 32767, 32767, -32768, -32768, 32767, 32767, -1};
        se_rst(), se_x0 = se_b16(ha), se_x1 = se_b16(hb);
        se_rrcase(c, "PMULHRSW", 1, 2, 0x0b, 0, 1, -1);
        static const s16 pa16[8] = {32767, 32767, -32768, -32768, 32767, 0, -1, 1}, pb16[8] = {32767, 1, -32768, 1, -32768, 32767, 32767, -32768};
        static const s32 pa32[4] = {2147483647, 2147483647, -2147483647 - 1, 0}, pb32[4] = {1, -2147483647 - 1, 2147483647, -1};
        static const int hop[6] = {0x01, 0x02, 0x03, 0x05, 0x06, 0x07};
        static const char *hopn[6] = {"PHADDW", "PHADDD", "PHADDSW", "PHSUBW", "PHSUBD", "PHSUBSW"};
        for (int k = 0; k < 6; k++) {
            se_rst();
            if (hop[k] == 0x02 || hop[k] == 0x06)
                se_x0 = se_b32(pa32), se_x1 = se_b32(pb32);
            else
                se_x0 = se_b16(pa16), se_x1 = se_b16(pb16);
            se_rrcase(c, hopn[k], 1, 2, hop[k], 0, 1, -1);
        }
        static const u8 ab[16] = {128, 1, 255, 127, 0, 128, 64, 192, 255, 128, 2, 254, 127, 128, 0, 99};
        se_rst(), se_x1 = se_b8(ab);
        se_rrcase(c, "PABSB", 1, 2, 0x1c, 0, 1, -1);
        static const s16 aw[8] = {-32768, 1, -1, 32767, 0, -32768, 12345, -22222};
        se_rst(), se_x1 = se_b16(aw);
        se_rrcase(c, "PABSW", 1, 2, 0x1d, 0, 1, -1);
        static const s32 ad[4] = {-2147483647 - 1, 1, -1, 2147483647};
        se_rst(), se_x1 = se_b32(ad);
        se_rrcase(c, "PABSD", 1, 2, 0x1e, 0, 1, -1);
        static const s16 sa[8] = {-32768, 32767, -1, 0, 1, -32768, 22222, -22222};
        static const s8 sb[8] = {-1, 0, 1, 127, -128, -1, 0, 1};
        se_rst(), se_x0 = se_b16(sa), se_x1 = se_b8((const u8 *)sb);
        se_rrcase(c, "PSIGNB", 1, 2, 0x08, 0, 1, -1);
        se_rst(), se_x0 = se_b16(sa), se_x1 = se_b16((const s16 *)sb);
        se_rrcase(c, "PSIGNW-asbytes", 1, 2, 0x09, 0, 1, -1);
        static const s32 sd2[4] = {-1, 0, 1, -2147483647 - 1};
        se_rst(), se_x0 = se_b32(ad), se_x1 = se_b32(sd2);
        se_rrcase(c, "PSIGND", 1, 2, 0x0a, 0, 1, -1);
    }
    // SSE4.1: moves-and-extends, PMULDQ/PCMPEQQ/PTEST, blends, DPPS, MPSADBW, insert/extract
    {
        static const s16 pwa[8] = {32767, 32767, -32768, -32768, 32767, 0, -1, 1}, pwb[8] = {32767, 1, -32768, 1, -32768, 32767, 32767, -32768};
        Xmm src = se_u4(0xff80017fu, 0x0102ff80u, 0x7f0080ffu, 0x00010203u);
        static const int mxop[12] = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35};
        for (int k = 0; k < 12; k++) {
            se_rst(), se_x1 = src;
            se_rrcase(c, "PMOVSX/ZX", 1, 2, mxop[k], 0, 1, -1);
        }
        static const s32 qa[4] = {-2147483647 - 1, 2147483647, -1, 1}, qb[4] = {-2147483647 - 1, -1, 2147483647, 65535};
        se_rst(), se_x0 = se_b32(qa), se_x1 = se_b32(qb);
        se_rrcase(c, "PMULDQ", 1, 2, 0x28, 0, 1, -1);
        static const s32 ea[4] = {1, 2, 3, 4}, eb[4] = {1, 9, 3, 9};
        se_rst(), se_x0 = se_b32(ea), se_x1 = se_b32(eb);
        se_rrcase(c, "PCMPEQQ", 1, 2, 0x29, 0, 1, -1);
        se_rst(), se_x0 = se_u2(0, 0), se_x1 = se_u2(0, 0);
        se_rrcase(c, "PTEST0", 1, 2, 0x17, 0, 1, -1);
        se_rst(), se_x0 = se_u2(~0ull, 0), se_x1 = se_u2(~0ull, 0);
        se_rrcase(c, "PTEST1", 1, 2, 0x17, 0, 1, -1);
        se_rst(), se_x0 = se_u2(~0ull, 0), se_x1 = se_u2(0xffull, ~0ull);
        se_rrcase(c, "PTEST2", 1, 2, 0x17, 0, 1, -1);
        static const int bimm[] = {0, 1, 5, 10, 15, 255};
        for (int k = 0; k < 6; k++) {
            se_rst(), se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444), se_x1 = se_u4(0x55555555, 0x66666666, 0x77777777, 0x77777777);
            se_rrcase(c, "BLENDPS", 1, 3, 0x0c, 0, 1, bimm[k]);
            se_rst(), se_x0 = se_u2(0x1111111111111111ull, 0x2222222222222222ull), se_x1 = se_u2(0x5555555555555555ull, 0x6666666666666666ull);
            se_rrcase(c, "BLENDPD", 1, 3, 0x0d, 0, 1, bimm[k]);
            se_rst(), se_x0 = se_b16(pwa), se_x1 = se_b16(pwb);
            se_rrcase(c, "PBLENDW", 1, 3, 0x0e, 0, 1, bimm[k]);
        }
        se_rst(), se_x0 = se_u4(0x80000000, 0, 0xffffffff, 1), se_x1 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444), se_x2 = se_u4(0x55555555, 0x66666666, 0x77777777, 0x88888888);
        se_rrcase(c, "BLENDVPS", 1, 2, 0x14, 1, 2, -1);
        se_rst(), se_x0 = se_u2(0x8000000000000000ull, 1), se_x1 = se_u2(0x1111111111111111ull, 0x2222222222222222ull), se_x2 = se_u2(0x5555555555555555ull, 0x6666666666666666ull);
        se_rrcase(c, "BLENDVPD", 1, 2, 0x15, 1, 2, -1);
        se_rst(), se_x0 = se_b8((const u8 *)"\x80\x01\xff\x00\x7f\x80\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a"), se_x1 = se_b16(pwa), se_x2 = se_b16(pwb);
        se_rrcase(c, "PBLENDVB", 1, 2, 0x10, 1, 2, -1);
        static const int dimm[] = {0xff, 0x00, 0xf1, 0x77, 0x1f, 0x8f, 0x5b};
        for (int k = 0; k < 7; k++) {
            se_rst(), se_x0 = se_u4(se_f2u(1.5f), 0x7fc00001, 0x007fffff, 0x7f800000), se_x1 = se_u4(se_f2u(2.0f), se_f2u(3.0f), se_f2u(0.5f), 0);
            se_rrcase(c, "DPPS", 1, 3, 0x40, 0, 1, dimm[k]);
            se_rst(), se_x0 = se_u2(se_d2u(1.5), 0x7ff8000000000001ull), se_x1 = se_u2(se_d2u(2.0), se_d2u(0.5));
            se_rrcase(c, "DPPD", 1, 3, 0x41, 0, 1, dimm[k]);
            se_rst(), se_x0 = se_u4(0x007fffff, 0x00000001, 0x80000000, 0), se_x1 = se_u4(0x00800000, 0x7f7fffff, 0xbf800000, 0xff800000);
            se_rrcase(c, "DPPSb", 1, 3, 0x40, 0, 1, dimm[k]);
        }
        static const int mimm[] = {0, 1, 2, 4, 5, 8, 10, 15, 255};
        static const u8 mpa[16] = {0, 255, 1, 254, 0, 128, 127, 255, 10, 20, 30, 40, 255, 0, 1, 2};
        static const u8 mpb[16] = {0, 1, 255, 254, 128, 127, 0, 255, 40, 30, 20, 10, 2, 1, 0, 255};
        for (int k = 0; k < 9; k++) {
            se_rst(), se_x0 = se_b8(mpa), se_x1 = se_b8(mpb);
            se_rrcase(c, "MPSADBW", 1, 3, 0x42, 0, 1, mimm[k]);
        }
        static const int iimm[] = {0, 0x40, 0x80, 0xc0, 0x10, 0x20, 0x30, 0xff, 0x04, 0x1f};
        for (int k = 0; k < 10; k++) {
            se_rst(), se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444), se_x1 = se_u4(0x55555555, 0x66666666, 0x77777777, 0x88888888);
            se_rrcase(c, "INSERTPS", 1, 3, 0x21, 0, 1, iimm[k]);
        }
        static const int eimm[] = {0, 1, 3, 7, 15, 255};
        Xmm pat = se_u2(0x1122334455667788ull, 0x99aabbccddeeff00ull);
        for (int k = 0; k < 6; k++) {
            se_rst(), se_x1 = pat, se_gpv[RAX] = 0x5555555555555555ull;
            se_rrcase(c, "PEXTRB", 1, 3, 0x14, 0, 1, eimm[k]);
            se_rst(), se_x1 = pat, se_gpv[RAX] = 0x5555555555555555ull;
            se_rrcase(c, "PEXTRW", 1, 0, 0xc5, 0, 1, eimm[k]);
            se_rst(), se_x1 = pat, se_gpv[RAX] = 0x5555555555555555ull;
            se_rrcase(c, "PEXTRD", 1, 3, 0x16, 0, 1, eimm[k]);
            se_rst(), se_x1 = pat, se_gpv[RAX] = 0x5555555555555555ull;
            se_rrcase(c, "EXTRACTPS", 1, 3, 0x17, 0, 1, eimm[k]);
        }
        for (int k = 0; k < 3; k++) {
            se_rst(), se_x1 = pat, se_gpv[RAX] = 0x5555555555555555ull;
            se_rrwcase(c, "PEXTRQ", 1, 3, 0x22, 0, 1, eimm[k] & 1);
            se_rst(), se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444), se_gpv[RAX] = 0xab;
            se_rrcase(c, "PINSRB", 1, 3, 0x20, 0, 0, eimm[k * 2]);
            se_rst(), se_x0 = se_u4(0x11111111, 0x22222222, 0x33333333, 0x44444444), se_gpv[RAX] = 0xdeadbeefull;
            se_rrcase(c, "PINSRD", 1, 3, 0x22, 0, 0, eimm[k * 2]);
            se_rst(), se_x0 = se_u2(0x1111111111111111ull, 0x2222222222222222ull), se_gpv[RAX] = 0x0123456789abcdefull;
            se_rrwcase(c, "PINSRQ", 1, 3, 0x22, 0, 0, eimm[k] & 1);
        }
        se_rst(), se_x1 = se_u4(0x80000000, 0, 0xff000000, 0x7fffffff), se_gpv[RAX] = 0x5555555555555555ull;
        se_rrcase(c, "MOVMSKPS", 0, 0, 0x50, 0, 1, -1);
        se_rst(), se_x1 = se_u2(0x8000000000000000ull, 1), se_gpv[RAX] = 0x5555555555555555ull;
        se_rrcase(c, "MOVMSKPD", 1, 0, 0x50, 0, 1, -1);
        se_rst(), se_x1 = se_b8((const u8 *)"\x80\x00\xff\x01\x7f\x80\x00\x00\x00\x80\x01\x00\xff\x7f\x80\x00"), se_gpv[RAX] = 0x5555555555555555ull;
        se_rrcase(c, "PMOVMSKB", 1, 0, 0xd7, 0, 1, -1);
        static const int pimm[] = {0x00, 0x0c, 0x14, 0x1e, 0x04, 0x44};
        for (int k = 0; k < 6; k++) {
            se_rst(), se_gpv[RAX] = 5, se_gpv[RDX] = 6, se_gpv[RCX] = 0x5555555555555555ull,
            se_x0 = se_b8((const u8 *)"abcxyz\0\0\0\0\0\0\0\0\0\0"), se_x1 = se_b8((const u8 *)"xabczz\0\0\0\0\0\0\0\0\0\0");
            se_rrcase(c, "PCMPISTRI", 1, 3, 0x61, 0, 1, pimm[k]);
            se_rst(), se_gpv[RAX] = 5, se_gpv[RDX] = 6, se_gpv[RCX] = 0x5555555555555555ull,
            se_x0 = se_b8((const u8 *)"abcxyz\0\0\0\0\0\0\0\0\0\0"), se_x1 = se_b8((const u8 *)"xabczz\0\0\0\0\0\0\0\0\0\0");
            se_rrcase(c, "PCMPISTRM", 1, 3, 0x60, 0, 1, pimm[k]);
        }
        // a few memory forms
        se_rst(), se_x0 = se_u4(0x3fc00000, 0x40200000, 0xbfa00000, 0x00000001), se_x1 = se_u4(se_f2u(0.5f), se_f2u(2.5f), se_f2u(-1.5f), 0x007fffff);
        se_rmcase(c, "ADDPSm", 0, 0, 0x58, 0, -1);
        se_rst(), se_x0 = se_b16(pwa), se_x1 = se_b16(pwb);
        se_rmcase(c, "PACKSSWBm2", 1, 0, 0x63, 0, -1);
    }
    printf("SSE edges: %d cases, %d mismatches\n", se_nn, se_badn);
    return se_badn;
}
/* Runs of x87 instructions (src/x87run.h) against the interpreter: every register, tag, status bit, pointer and byte stored. */
static int check_x87runs(CPU *c, u64 seed) {
    extern int jit_x87stat;
    static const struct { u8 op, rm, mem; } ops[] = {
        {0xd9, 0x00, 4}, {0xdd, 0x00, 8}, {0xdb, 0x00, 5}, {0xdf, 0x00, 2}, {0xd8, 0x00, 4}, {0xd8, 0x08, 4}, {0xd8, 0x20, 4}, {0xd8, 0x28, 4}, {0xd8, 0x30, 4}, {0xd8, 0x38, 4},
        {0xdc, 0x00, 8}, {0xdc, 0x08, 8}, {0xdc, 0x20, 8}, {0xdc, 0x28, 8}, {0xdc, 0x30, 8}, {0xdc, 0x38, 8}, {0xda, 0x00, 5}, {0xda, 0x08, 5}, {0xda, 0x28, 5}, {0xde, 0x08, 2}, {0xde, 0x20, 2},
        {0xd9, 0x10, 4}, {0xd9, 0x18, 4}, {0xdd, 0x10, 8}, {0xdd, 0x18, 8},
        {0xd8, 0xc0, 0}, {0xd8, 0xc8, 0}, {0xd8, 0xe0, 0}, {0xd8, 0xe8, 0}, {0xd8, 0xf0, 0}, {0xd8, 0xf8, 0}, {0xdc, 0xc0, 0}, {0xdc, 0xc8, 0}, {0xdc, 0xe0, 0}, {0xdc, 0xe8, 0}, {0xdc, 0xf0, 0}, {0xdc, 0xf8, 0},
        {0xde, 0xc0, 0}, {0xde, 0xc8, 0}, {0xde, 0xe0, 0}, {0xde, 0xe8, 0}, {0xde, 0xf0, 0}, {0xde, 0xf8, 0}, {0xd9, 0xc0, 0}, {0xd9, 0xc8, 0}, {0xd9, 0xc8, 0}, {0xdd, 0xd0, 0}, {0xdd, 0xd8, 0},
        {0xd8, 0x10, 4}, {0xd8, 0x18, 4}, {0xdc, 0x10, 8}, {0xdc, 0x18, 8}, {0xda, 0x18, 5}, {0xd8, 0xd0, 0}, {0xd8, 0xd8, 0}, {0xdd, 0xe0, 0}, {0xdd, 0xe8, 0},
        {0xdb, 0xe8, 0}, {0xdb, 0xf0, 0}, {0xdf, 0xe8, 0}, {0xdf, 0xf0, 0}};
    static const u8 one[][2] = {{0xd9, 0xe0}, {0xd9, 0xe1}, {0xd9, 0xe8}, {0xd9, 0xee}, {0xd9, 0xfa}, {0xd8, 0xd1}, {0xdf, 0xe0}, {0x90, 0x90}, {0xde, 0xd9}, {0xda, 0xe9}, {0xd9, 0xe4}, {0xf8, 0x90}};
    static const u16 edge_exp[] = {0x3c00, 0x3c01, 0x3c77, 0x3c78, 0x3c79, 0x3f80, 0x3f81, 0x3f82, 0x3f83, 0x407d, 0x407e, 0x407f, 0x43fc, 0x43fd, 0x43fe, 0x43ff};
    enum { ROUNDS = 60000, NOPS = sizeof ops / sizeof *ops };
    int bad = 0, faults = 0, was = jit_x87stat, nrel = 0;
    u64 fast = 0, refused = 0, fastlen = 0, relocs = c->reloc_host + c->reloc_vm;
    us = 4, hlt_user = 1;
    tables(c);
    ((u64 *)c->ram)[1024 + 129] = 0x600083 | us; // cold 2 MiB code page for CPL 3 block relocation
    mmu_reset(c);
    u64 keep = xrng_s;
    xrng_s = seed * 0xD6E8FEB86659FD93ull | 1;
    for (int n = 0; n < ROUNDS; n++) {
        int calm = xrn(4) != 0, len = 0, cnt = 1 + xrn(xrn(4) ? 14 : 30), fault = !xrn(7);
        int mode32 = (n % 5) == 0, user = mode32 || (n % 5) == 1, reloc = user && !mode32 && nrel < 128 && !xrn(80);
        u32 where = reloc ? 0x200000 + (u32)nrel++ * 0x4000 : 0x20000 + n % 1700 * 0x100;
        u8 code[256];
        if (!xrn(3)) // ADD in front: cinv = 0 when the run starts
            code[len++] = 0x01, code[len++] = 0xd2;
        int seen_store = 0;
        for (int k = 0; k < cnt && len < 232; k++) {
            if (!xrn(9)) {
                int w = xrn(calm && xrn(2) ? 4 : 12);
                memcpy(code + len, one[w], 2), len += 2;
                if ((w == 5 || (w >= 8 && w <= 10)) && len < 230 && xrn(2))
                    code[len++] = 0xdf, code[len++] = 0xe0;
                continue;
            }
            int w = fault && !seen_store && k >= 1 && !xrn(2) ? 21 + xrn(4) : xrn(NOPS);
            if (!ops[w].mem) {
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | (calm ? xrn(4) : xrn(8));
                if (w >= NOPS - 8 && w < NOPS - 4 && len < 230 && xrn(2))
                    code[len++] = 0xdf, code[len++] = 0xe0;
                continue;
            }
            int is_store = w >= 21 && w <= 24;
            int sz = ops[w].mem == 8 ? 8 : ops[w].mem == 2 ? 2 : 4;
            int reg_off = ops[w].mem == 4 ? 0 : ops[w].mem == 8 ? 256 : 512;
            int base = ops[w].mem == 4 ? RBX : ops[w].mem == 8 ? RSI : RDI;
            s32 disp = xrn(24) * (sz < 4 ? 4 : sz);
            int do_fault = fault && (seen_store ? !xrn(2) : !xrn(6));
            int form = xrn(10);
            if (do_fault) {
                code[len++] = ops[w].op;
                s32 fdisp = xrn(2) ? 0x4000000 : 0x8000 - 1 - xrn(sz - 1); // unmapped, or crosses page 15 into unmapped page 16
                code[len++] = ops[w].rm | 0x80 | RBP, memcpy(code + len, &fdisp, 4), len += 4;
            } else if (form == 0 && !xrn(2)) { // FS / GS base
                int gs = ops[w].mem != 4;
                code[len++] = gs ? 0x65 : 0x64;
                code[len++] = ops[w].op;
                s32 sdisp = (ops[w].mem == 2 || ops[w].mem == 5 ? 256 : 0) + (disp & 127);
                if (sdisp < 128)
                    code[len++] = ops[w].rm | 0x40 | RCX, code[len++] = (u8)sdisp;
                else
                    code[len++] = ops[w].rm | 0x80 | RCX, memcpy(code + len, &sdisp, 4), len += 4;
            } else if (form == 1) { // base + index*scale, no displacement
                int sc = xrn(4);
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x04, code[len++] = (u8)(sc << 6 | RCX << 3 | base);
            } else if (form == 2) { // base + index*8 + disp8
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x44, code[len++] = 0xc0 | RCX << 3 | base, code[len++] = (u8)(disp & 127);
            } else if (form == 3) { // large positive disp32 via RSP
                s32 ldisp = (user ? 0x1c00 : 0x1800) + reg_off + disp;
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x84, code[len++] = 0x24, memcpy(code + len, &ldisp, 4), len += 4;
            } else if (form == 4) { // large negative disp32 via RBP
                s32 ldisp = -0x2000 + reg_off + disp;
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x80 | RBP, memcpy(code + len, &ldisp, 4), len += 4;
            } else if (form == 5 && ops[w].mem != 2 && ops[w].mem != 5) { // negative disp8
                s8 ndisp = (s8)(-128 + (disp & 127));
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x40 | (ops[w].mem == 4 ? RSI : RDI), code[len++] = (u8)ndisp;
            } else if (form == 6 && !mode32) { // RIP-relative
                code[len++] = ops[w].op;
                s32 rel = (s32)((s64)(DATA_VA + 0x6000 + reg_off + disp) - (s64)(CODE_VA + where + len + 5));
                code[len++] = ops[w].rm | 0x05, memcpy(code + len, &rel, 4), len += 4;
            } else if (form == 7) { // disp32
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x80 | base, memcpy(code + len, &disp, 4), len += 4;
            } else { // disp8
                code[len++] = ops[w].op;
                code[len++] = ops[w].rm | 0x40 | base, code[len++] = (u8)(disp & 127);
            }
            if (is_store && !do_fault)
                seen_store = 1;
            if (w >= NOPS - 13 && w < NOPS - 8 && len < 230 && xrn(2))
                code[len++] = 0xdf, code[len++] = 0xe0;
        }
        code[len++] = 0xf4;
        u8 m[768];
        for (int k = 0; k < 64; k++) { // floats, doubles, integers
            float f = (float)((s64)(xrnd() % 2000001) - 1000000) / (float)(1 + xrn(300));
            double d = (double)((s64)(xrnd() >> 12) - (1ll << 51)) / (double)(1ull << xrn(60));
            s64 i = xrn(8) ? (s64)xrn(20000) - 10000 : (s64)xrnd();
            if (!xrn(calm ? 40 : 5)) f = (float)(s32)xrn(3) - 1;
            if (!xrn(calm ? 40 : 5)) d = (double)(s32)xrn(3) - 1;
            memcpy(m + k * 4, &f, 4), memcpy(m + 256 + (k & 31) * 8, &d, 8), memcpy(m + 512 + (k & 31) * 8, &i, 8);
            if (!xrn(calm ? 400 : 8)) memcpy(m + k * 4, &x87_f32[xrn(sizeof x87_f32 / 4)], 4);
            if (!xrn(calm ? 400 : 8)) memcpy(m + 256 + (k & 31) * 8, &x87_f64[xrn(sizeof x87_f64 / 8)], 8);
            if (!calm && !xrn(8)) { // double/float range boundary exponents
                u16 xe = edge_exp[xrn(sizeof edge_exp / 2)];
                u64 q = (u64)xrn(2) << 63 | (u64)(xe - (16383 - 1023)) << 52 | (xrn(2) ? xrnd() & ((1ull << 52) - 1) : 0);
                memcpy(m + 256 + (k & 31) * 8, &q, 8);
            }
            if (!calm && !xrn(6)) { // anywhere in a double's range
                u64 q = xrnd() ^ xrnd() << 40;
                memcpy(m + 256 + (k & 31) * 8, &q, 8);
            }
        }
        F80 st[8];
        for (int k = 0; k < 8; k++) {
            u64 q = xrnd() ^ xrnd() << 32;
            st[k] = (F80){(q | 1ull << 63) & ~0x7ffull, (u16)((calm ? 0x3ff0 + xrn(32) : 0x3bf0 + xrn(0x820)) | xrn(2) << 15)};
            if (!xrn(12)) st[k].m &= 0xffull << 56;
            if (!xrn(calm ? 200 : 12)) st[k] = x87_f80[xrn(sizeof x87_f80 / sizeof *x87_f80)];
            if (!xrn(calm ? 200 : 12)) st[k].m |= xrnd() & 0x7ff;
            if (!xrn(calm ? 120 : 8)) // both ends of the double range check, float range for FST m32, and exp-0 (0x3c00)
                st[k] = (F80){1ull << 63 | (xrn(2) ? xrnd() << 11 : 0), (u16)(edge_exp[xrn(sizeof edge_exp / 2)] | xrn(2) << 15)};
            if (!calm && !xrn(16)) // pseudo-zero (m == 0, e != 0) or unnormal (bit 63 == 0, m != 0, e != 0)
                st[k] = (F80){xrn(2) ? 0 : (xrnd() | 1ull << 62) & ~(1ull << 63), (u16)((1 + xrn(0x7ffe)) | xrn(2) << 15)};
            if (k && !xrn(10)) // exact cancellation pairs (equal or negated)
                st[k] = st[k - 1], st[k].se ^= (u16)(xrn(2) << 15);
        }
        u16 cw = xrn(12) ? 0x27f : 0x7f | xrn(4) << 8 | xrn(4) << 10, cw0 = xrn(20) ? cw : 0x27f;
        u16 sw = xrn(8) << 11 | (xrn(16) << 8 & 0x4700) | (xrn(16) ? 0x20 : 0) | (xrn(8) ? 0 : xrn(32)) | (xrn(60) ? 0 : 0x8080) | (xrn(300) ? 0 : 0x8000);
        u32 mx = 0x1f80 | (xrn(12) ? 0 : xrn(8) << 13) | (xrn(24) ? 0 : 0x40);
        u8 tw = 0;
        for (int k = 0, t = sw >> 11 & 7, live = xrn(9); k < live; k++)
            tw |= 1 << ((t + k) & 7);
        if (!xrn(6)) tw = 0xff;
        else if (!xrn(6)) tw = xrnd();
        static u8 ma[768];
        static F80 sa[8];
        u64 want[8] = {0}, ra[16], rax0 = xrnd(), rdx0 = xrnd();
        u64 va0 = (mode32 ? CODE32 : CODE_VA) + where;
        u64 va1 = (mode32 ? CODE32 + 0x40000000 : CODE32) + where;
        u64 d_base = mode32 ? DATA32 : DATA_VA;
        for (int pass = 0; pass < 3; pass++) { // the interpreter, the JIT, the JIT again (or relocated from va1 to va0)
            u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1), h = CODE_VA + 0x1f000;
            g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
            g[4] = 0x00cffb000000ffffull, g[5] = 0x00cff3000000ffffull, g[6] = 0x00affb000000ffffull;
            for (int k = 0; k < 32; k++)
                idt[k * 2] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32, idt[k * 2 + 1] = h >> 32;
            c->ram[0x41f000] = 0xf4;
            c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
            c->tr.base = DATA_VA + 0x5004;
            *(u64 *)(dpage(c, 5) + 8) = DATA_VA + 0x4800;
            if (!pass) ram_write(c, 0x400000 + where, code, len);
            memset(dpage(c, 4), 0, 4096), memset(c->r, 0, 128);
            memcpy(dpage(c, 6), m, 768);
            memcpy(dpage(c, 15) + 4080, m, 16);
            u64 d0 = d_base + 0x6000;
            c->r[RAX] = mode32 ? (u32)rax0 : rax0, c->r[RDX] = mode32 ? (u32)rdx0 : rdx0;
            c->r[RBX] = d0, c->r[RSI] = d0 + 256, c->r[RDI] = d0 + 512, c->r[RCX] = 8;
            c->r[RSP] = d_base + (user ? 0x4400 : 0x4800), c->r[RBP] = d0 + 0x2000;
            c->fsbase = d0, c->gsbase = d0 + 256;
            for (int k = 0; k < 16; k++) c->x[k] = se_u2(0x5eed0000ull + k, 0xbeef0000ull + k);
            set_rflags(c, 2 | (n & 1 ? CF : 0) | (n & 2 ? ZF : 0) | (n & 4 ? OF : 0) | (n & 8 ? PF : 0) | (n & 16 ? SF : 0) | (n & 32 ? AF : 0));
            c->cr0 &= ~12ull, c->cr0 |= 0x20, c->cr2 = 0, c->mxcsr = mx;
            c->cpl = user ? 3 : 0, c->mode = mode32 ? 4 : 8;
            if (mode32)
                for (int k = 0; k < 4; k++)
                    c->seg[k] = (Seg){.base = 0, .limit = 0xffffffff, .sel = k == 1 ? 0x23 : 0x2b, .attr = k == 1 ? 0xc0fb : 0xc0f3};
            else {
                memset(c->seg, 0, sizeof c->seg);
                c->seg[1].sel = user ? 0x33 : 0x10, c->seg[2].sel = user ? 0x2b : 0x18;
            }
            c->fcw = pass == 1 ? cw0 : cw, c->fsw = sw, c->ftw = tw, c->fip = 1, c->fdp = 2;
            memcpy(c->st, st, sizeof st);
            mmu_set_cpl(c);
            c->rip = pass == 1 && reloc ? va1 : va0, c->halted = c->nexc = c->irq = 0;
            jit_x87stat = n & 1;
            u64 before[27];
            memcpy(before, c->x87n, sizeof before);
            if (pass) jit_run(c);
            else while (!interp_step(c)) ;
            if (pass) {
                for (int k = 1; k < X87_REFUSED; k++) fast += c->x87n[k] - before[k], fastlen += k * (c->x87n[k] - before[k]);
                refused += c->x87n[X87_REFUSED] - before[X87_REFUSED] + c->x87n[X87_LATE] - before[X87_LATE];
            }
            u64 fr[6] = {0};
            if (c->nexc) memcpy(fr, dpage(c, 4) + 0x800 - 48, 48);
            u64 got[8] = {c->rip, c->cr2, c->nexc, fr[0] ^ fr[1] * 3, get_rflags(c) & STATUS, c->nexc ? 0 : c->fip, c->nexc ? 0 : c->fdp, // after a fault the interpreter has already set the pointers
                 (u64)c->fsw | (u64)c->ftw << 16 | (u64)c->fcw << 32};
            if (!pass) {
                memcpy(want, got, sizeof want), memcpy(ma, dpage(c, 6), 768), memcpy(sa, c->st, sizeof sa), memcpy(ra, c->r, sizeof ra), faults += c->nexc != 0;
                continue;
            }
            if (pass == 1 && (cw0 != cw || reloc)) // only there to be translated for another control word or alias
                continue;
            int wrong = memcmp(want, got, sizeof want) != 0 || memcmp(ma, dpage(c, 6), 768) != 0 || memcmp(ra, c->r, sizeof ra) != 0;
            for (int k = 0; k < 8; k++) wrong |= sa[k].m != c->st[k].m || sa[k].se != c->st[k].se;
            for (int k = 0; k < 16; k++) wrong |= c->x[k].q[0] != 0x5eed0000ull + k || c->x[k].q[1] != 0xbeef0000ull + k;
            if (wrong && bad++ < 6) {
                printf("x87 run %d pass %d m%d cpl%d r%d cw %x sw %x tw %x mxcsr %x code", n, pass, mode32 ? 32 : 64, user ? 3 : 0, reloc, cw, sw, tw, mx);
                for (int k = 0; k < len; k++) printf(" %02x", code[k]);
                for (int k = 0; k < 8; k++) if (want[k] != got[k]) printf("; %d: %llx/%llx", k, (unsigned long long)want[k], (unsigned long long)got[k]);
                for (int k = 0; k < 16; k++) if (ra[k] != c->r[k]) printf("; r%d %llx/%llx", k, (unsigned long long)ra[k], (unsigned long long)c->r[k]);
                for (int k = 0; k < 8; k++) if (sa[k].m != c->st[k].m || sa[k].se != c->st[k].se) printf("; st%d %x:%llx/%x:%llx", k, sa[k].se, (unsigned long long)sa[k].m, c->st[k].se, (unsigned long long)c->st[k].m);
                printf("%s\n", memcmp(ma, dpage(c, 6), 768) ? "; memory" : "");
            }
        }
    }
    relocs = c->reloc_host + c->reloc_vm - relocs;
    printf("x87 runs in the JIT against the interpreter: %d, %d faults, %llu relocs; of the counted half %llu runs of %.1f, %llu refused, %d mismatches\n", ROUNDS, faults, (unsigned long long)relocs, (unsigned long long)fast, fast ? (double)fastlen / fast : 0, (unsigned long long)refused, bad);
    if (fast < ROUNDS / 8 || refused > fast * 3 / 4) printf("too few x87 runs were tested\n"), bad++;
    if (c->reloc_enabled && !relocs) printf("no x87 relocations were tested\n"), bad++;
    jit_x87stat = was, xrng_s = keep, c->mxcsr = 0x1f80, c->fcw = 0x37f, c->fsw = 0, c->ftw = 0;
    c->fsbase = c->gsbase = c->tr.base = 0, c->cpl = 0, c->mode = 8;
    tables(c);
    mmu_reset(c);
    return bad;
}
/* SHA-NI: random operands (reg-reg, d==s, xmm0 as operand, aligned memory), upper YMM and EFLAGS preservation,
 * plus memory faults (#GP unaligned, #PF unmapped) and #UD/#NM rules, JIT against interpreter. */
static int check_sha(CPU *c, u64 seed) {
    static const struct { u8 map, opc; const char *name; } ops[7] = {
        {2, 0xc8, "SHA1NEXTE"}, {2, 0xc9, "SHA1MSG1"}, {2, 0xca, "SHA1MSG2"},
        {2, 0xcb, "SHA256RNDS2"}, {2, 0xcc, "SHA256MSG1"}, {2, 0xcd, "SHA256MSG2"},
        {3, 0xcc, "SHA1RNDS4"},
    };
    int bad = 0, cases = 0, faults = 0, was_sha = interp_sha;
    u64 s = seed ^ 0x54a12560deadbeefull;
    if (!s) s = 1;
#define SRN() (s ^= s << 13, s ^= s >> 7, s ^= s << 17, s)
    interp_sha = 1;
    // Set up IDT with distinct HLT handlers per vector (0..31) at CODE_VA + 0x1e000 + vec*4
    u64 *g = (u64 *)dpage(c, 0), *idt = (u64 *)dpage(c, 1);
    g[2] = 0x00af9b000000ffffull, g[3] = 0x00cf93000000ffffull;
    for (int v = 0; v < 32; v++) {
        u64 h = CODE_VA + 0x1e000 + (u64)v * 4;
        idt[v * 2] = (h & 0xffff) | 0x8e0000100000ull | (h & 0xffff0000) << 32;
        idt[v * 2 + 1] = h >> 32;
        c->ram[0x41e000 + v * 4] = 0xf4;
    }
    c->gdt = (Seg){DATA_VA, 87}, c->idt = (Seg){DATA_VA + 4096, 4095};
    // 1. Random operand tests: reg-reg, same-reg, XMM0 as dst/src/both, aligned memory
    for (int k = 0; k < 2100; k++) {
        int opi = k % 7, mode = (k / 7) % 6; // 0: rr, 1: d==s, 2: d==0, 3: s==0, 4: d==s==0, 5: mem
        int d = mode == 2 || mode == 4 ? 0 : (int)(SRN() & 15);
        int rm = mode == 1 ? d : mode == 3 || mode == 4 ? 0 : (int)(SRN() & 15);
        if (mode == 0 && d == rm) rm = (rm + 1) & 15;
        if (mode == 2 && rm == 0) rm = 1 + (int)(SRN() % 15);
        if (mode == 3 && d == 0) d = 1 + (int)(SRN() % 15);
        int mem = mode == 5;
        if (mem && (k % 14) < 7) d = 0; // test memory form with d==0 as well
        u8 imm = (u8)SRN();
        u8 code[16];
        int n = 0;
        u8 rex = (d >> 3 ? 4 : 0) | (!mem && (rm >> 3) ? 1 : 0);
        if (rex) code[n++] = 0x40 | rex;
        code[n++] = 0x0f;
        code[n++] = ops[opi].map == 2 ? 0x38 : 0x3a;
        code[n++] = ops[opi].opc;
        if (mem) code[n++] = (u8)(0x43 | (d & 7) << 3), code[n++] = 0x10; // [rbx + 0x10]
        else code[n++] = (u8)(0xc0 | (d & 7) << 3 | (rm & 7));
        if (ops[opi].map == 3) code[n++] = imm;
        code[n++] = 0xf4;
        Xmm xin[16], yhin[16], memv;
        for (int j = 0; j < 16; j++) {
            xin[j].q[0] = SRN(), xin[j].q[1] = SRN();
            yhin[j].q[0] = SRN(), yhin[j].q[1] = SRN();
        }
        memv.q[0] = SRN(), memv.q[1] = SRN();
        u64 flin = 2 | (SRN() & STATUS);
        Xmm xa[16], yha[16];
        u64 fla = 0;
        u32 off = 0x18000;
        for (int pass = 0; pass < 2; pass++) {
            if (!pass) ram_write(c, 0x400000 + off, code, n);
            memcpy(dpage(c, 4) + 0x10, &memv, 16);
            memset(c->r, 0, sizeof c->r);
            c->r[RBX] = DATA_VA + 0x4000, c->r[RSP] = DATA_VA + 0x4800;
            memcpy(c->x, xin, sizeof xin), memcpy(c->yh, yhin, sizeof yhin);
            set_rflags(c, flin);
            c->cr0 &= ~12ull, c->cr4 |= 0x200;
            c->rip = CODE_VA + off, c->halted = c->nexc = c->irq = 0;
            if (pass) jit_run(c);
            else while (!interp_step(c)) ;
            if (c->nexc || c->rip != CODE_VA + off + n) {
                if (bad++ < 8) printf("sha %s mode %d pass %d: unexpected exc %llu rip %llx\n", ops[opi].name, mode, pass, (unsigned long long)c->nexc, (unsigned long long)c->rip);
                continue;
            }
            if (!pass) {
                memcpy(xa, c->x, sizeof xa), memcpy(yha, c->yh, sizeof yha), fla = get_rflags(c) & STATUS;
            } else {
                u64 flb = get_rflags(c) & STATUS;
                if (memcmp(xa, c->x, sizeof xa) || memcmp(yha, c->yh, sizeof yha) || memcmp(yhin, c->yh, sizeof yhin) ||
                    fla != (flin & STATUS) || flb != (flin & STATUS)) {
                    if (bad++ < 8) {
                        printf("sha MISMATCH %s mode %d d=%d rm=%d imm=%02x\n", ops[opi].name, mode, d, rm, imm);
                        for (int j = 0; j < 16; j++)
                            if (memcmp(&xa[j], &c->x[j], 16))
                                printf("  x%d: interp %016llx:%016llx jit %016llx:%016llx\n", j, xa[j].q[1], xa[j].q[0], c->x[j].q[1], c->x[j].q[0]);
                        if (memcmp(yhin, c->yh, sizeof yhin)) printf("  upper YMM modified!\n");
                        if (fla != (flin & STATUS) || flb != (flin & STATUS)) printf("  flags in %llx interp %llx jit %llx\n", flin & STATUS, fla, flb);
                    }
                }
            }
        }
        cases++;
    }
    // 1b. Fused SHA256RNDS2 + PSHUFD xmm0,xmm0,(0x?e) + SHA256RNDS2 triplet
    for (int k = 0; k < 200; k++) {
        int d0 = 1 + (int)(SRN() % 15), s0 = 1 + (int)(SRN() % 15);
        if (s0 == d0) s0 = d0 == 15 ? 1 : d0 + 1;
        u8 imm = (u8)((SRN() & 0xf0) | 0x0e);
        u8 code[24];
        int n = 0;
        u8 r0 = (d0 >> 3 ? 4 : 0) | (s0 >> 3 ? 1 : 0);
        if (r0) code[n++] = 0x40 | r0;
        code[n++] = 0x0f, code[n++] = 0x38, code[n++] = 0xcb, code[n++] = (u8)(0xc0 | (d0 & 7) << 3 | (s0 & 7));
        code[n++] = 0x66, code[n++] = 0x0f, code[n++] = 0x70, code[n++] = 0xc0, code[n++] = imm;
        u8 r2 = (s0 >> 3 ? 4 : 0) | (d0 >> 3 ? 1 : 0);
        if (r2) code[n++] = 0x40 | r2;
        code[n++] = 0x0f, code[n++] = 0x38, code[n++] = 0xcb, code[n++] = (u8)(0xc0 | (s0 & 7) << 3 | (d0 & 7));
        code[n++] = 0xf4;
        Xmm xin[16], yhin[16], xa[16], yha[16];
        for (int j = 0; j < 16; j++) {
            xin[j].q[0] = SRN(), xin[j].q[1] = SRN();
            yhin[j].q[0] = SRN(), yhin[j].q[1] = SRN();
        }
        u64 flin = 2 | (SRN() & STATUS), fla = 0;
        for (int pass = 0; pass < 2; pass++) {
            if (!pass) ram_write(c, 0x418000, code, n);
            memset(c->r, 0, sizeof c->r);
            c->r[RSP] = DATA_VA + 0x4800;
            memcpy(c->x, xin, sizeof xin), memcpy(c->yh, yhin, sizeof yhin);
            set_rflags(c, flin);
            c->cr0 &= ~12ull, c->cr4 |= 0x200;
            c->rip = CODE_VA + 0x18000, c->halted = c->nexc = c->irq = 0;
            if (pass) jit_run(c);
            else while (!interp_step(c)) ;
            if (!pass) memcpy(xa, c->x, sizeof xa), memcpy(yha, c->yh, sizeof yha), fla = get_rflags(c) & STATUS;
            else if (c->nexc || memcmp(xa, c->x, sizeof xa) || memcmp(yha, c->yh, sizeof yha) || memcmp(yhin, c->yh, sizeof yhin) ||
                     fla != (flin & STATUS) || (get_rflags(c) & STATUS) != (flin & STATUS)) {
                if (bad++ < 8) printf("sha fused MISMATCH k=%d d0=%d s0=%d imm=%02x\n", k, d0, s0, imm);
            }
        }
        cases++;
    }
    // 2. Faults and #UD/#NM rules: unaligned #GP(0), unmapped #PF, CR0.TS #NM, CR0.EM #UD, CR4.OSFXSR=0 #UD, SF_SHA=0 #UD, bad prefixes #UD
    for (int opi = 0; opi < 7; opi++) {
        for (int fk = 0; fk < 10; fk++) {
            // fk: 0=unalign+1(#GP), 1=unalign+8(#GP), 2=unmapped(#PF), 3=TS(#NM), 4=EM(#UD), 5=noOSFXSR(#UD), 6=SF_SHA=0(#UD), 7=66(#UD), 8=F2(#UD), 9=F0(#UD)
            u8 code[16];
            int n = 0, mem = fk <= 2;
            if (fk == 7) code[n++] = 0x66;
            else if (fk == 8) code[n++] = 0xf2;
            else if (fk == 9) code[n++] = 0xf0;
            code[n++] = 0x0f;
            code[n++] = ops[opi].map == 2 ? 0x38 : 0x3a;
            code[n++] = ops[opi].opc;
            code[n++] = mem ? 0x0b : 0xc9; // [rbx] or xmm1, xmm1
            if (ops[opi].map == 3) code[n++] = 0;
            code[n++] = 0xf4;
            int want_vec = fk <= 1 ? 13 : fk == 2 ? 14 : fk == 3 ? 7 : 6;
            u64 want_rip = CODE_VA + 0x1e000 + (u64)want_vec * 4 + 1;
            u64 addr = fk == 0 ? DATA_VA + 0x4001 : fk == 1 ? DATA_VA + 0x4008 : fk == 2 ? DATA_VA + 0x20000 : DATA_VA + 0x4000;
            Xmm xin[16];
            for (int j = 0; j < 16; j++) xin[j].q[0] = SRN(), xin[j].q[1] = SRN();
            u64 flin = 2 | (SRN() & STATUS);
            u64 cr2_i = 0, rip_i = 0;
            jit_reset(c);
            interp_sha = fk == 6 ? 0 : 1;
            for (int pass = 0; pass < 2; pass++) {
                if (!pass) ram_write(c, 0x418000, code, n);
                memset(dpage(c, 4), 0, 4096);
                memset(c->r, 0, sizeof c->r);
                c->r[RBX] = addr, c->r[RSP] = DATA_VA + 0x4800;
                memcpy(c->x, xin, sizeof xin);
                set_rflags(c, flin);
                c->cr0 = (c->cr0 & ~12ull) | (fk == 3 ? 8 : fk == 4 ? 4 : 0);
                c->cr4 = fk == 5 ? (c->cr4 & ~0x200ull) : (c->cr4 | 0x200ull);
                c->cr2 = 0, c->rip = CODE_VA + 0x18000, c->halted = c->nexc = c->irq = 0;
                if (pass) jit_run(c);
                else while (!interp_step(c)) ;
                if (!pass) {
                    rip_i = c->rip, cr2_i = c->cr2;
                    if (c->nexc != 1 || rip_i != want_rip || (fk == 2 && cr2_i != addr) || memcmp(xin, c->x, sizeof xin)) {
                        if (bad++ < 8) printf("sha fault %s fk=%d interp: nexc=%llu rip=%llx want=%llx cr2=%llx\n", ops[opi].name, fk, (unsigned long long)c->nexc, (unsigned long long)rip_i, (unsigned long long)want_rip, (unsigned long long)cr2_i);
                    }
                } else {
                    if (c->nexc != 1 || c->rip != rip_i || c->cr2 != cr2_i || memcmp(xin, c->x, sizeof xin)) {
                        if (bad++ < 8) printf("sha fault %s fk=%d jit: nexc=%llu rip=%llx/%llx cr2=%llx/%llx\n", ops[opi].name, fk, (unsigned long long)c->nexc, (unsigned long long)c->rip, (unsigned long long)rip_i, (unsigned long long)c->cr2, (unsigned long long)cr2_i);
                    }
                }
            }
            faults++;
        }
    }
    interp_sha = was_sha;
    c->cr0 &= ~12ull, c->cr4 |= 0x200;
    jit_reset(c);
    printf("SHA-NI in the JIT against the interpreter: %d cases, %d fault/UD/NM checks, %d mismatches\n", cases, faults, bad);
#undef SRN
    return bad;
}
int main(int argc, char **argv) {
    tf_off = 1; // random flags hold TF, and there is no IDT here; guest/gs.c checks single-stepping
    int rounds = argc > 1 ? atoi(argv[1]) : 2000, bad = 0, maxlen = argc > 3 ? atoi(argv[3]) : 24;
    u64 seed = argc > 2 ? strtoull(argv[2], 0, 0) : 1, total = 0;
    jit_trace = getenv("TRACE") ? atoi(getenv("TRACE")) : 0;
    CPU *c = hv_init(RAM_SZ);
    jit_init(c);
    if (getenv("BENCH_EVICT")) {
        extern int jit_bench_evict(void);
        return jit_bench_evict();
    }
    int batch = getenv("BATCH") != 0, u64mode = batch && !getenv("M32");
    int evict = getenv("CODE1_MB") != NULL;
    if (getenv("M32"))
        gen_mode = 4, us = 4, hlt_user = 1;
    if (batch)
        us = 4, hlt_user = 1;
    u64 code_va = us && !u64mode ? CODE32 : CODE_VA;
    tables(c);
    cpu_reset(c);
    c->cr0 |= CR0_PG;
    if (us) {
        c->cpl = 3, c->mode = u64mode ? 8 : 4, c->fsbase = u64mode ? 0 : DATA32 + 0x8000;
        if (!u64mode)
            for (int k = 0; k < 4; k++)
                c->seg[k] = (Seg){.base = 0, .limit = 0xffffffff, .sel = k == 1 ? 0x23 : 0x2b, .attr = k == 1 ? 0xc0fb : 0xc0f3};
    }
    mmu_reset(c);
    if (getenv("CHECK_EVICT")) {
        extern int jit_check_evict(CPU *, u64, u64);
        return jit_check_evict(c, CODE_VA, DATA_VA);
    }
    if (!us) {
        bad += check_reloc(c);
        bad += check_block_hash();
        bad += check_revive(c);
        bad += check_invpcid_global(c);
        bad += check_edges(c);
        bad += check_system(c);
        bad += check_pf(c);
        bad += check_rep_movs(c);
        bad += check_lock_pf(c);
        bad += check_stack_pf(c);
        bad += check_x87cw(c);
        bad += check_x87rem(c);
        bad += check_x87mf(c);
        bad += check_x87env(c);
        bad += check_x87pf(c);
        bad += check_avx_mix(c);
        bad += check_avx_forms(c, seed);
        bad += check_scas(c);
        bad += check_popf(c);
        bad += check_fxsave(c);
        bad += check_state_formats(c);
        bad += check_lazy_fpu(c);
        extern int jit_check_protect(void);
        bad += jit_check_protect();
        bad += check_xsave(c, seed);
        bad += check_gathers(c, seed);
        bad += check_x87runs(c, seed);
        bad += check_cr8(c);
        bad += check_lea(c);
        bad += check_sha(c, seed);
        bad += check_sse_edge(c);
        bad += check_fp_modes(c, seed);
        bad += check_io(c);
        bad += check_hyperv(c);
    }
    static u8 init[DATA_SZ], d1[DATA_SZ], d2[DATA_SZ];
    for (int r = 0; r < rounds; r++) {
        rng_s = (seed + r) * 0x9E3779B97F4A7C15ull | 1;
        xrng_s = (seed + r) * 0xBF58476D1CE4E5B9ull | 1;
        for (int k = 0; k < 8; k++)
            rnd(), xrnd();
        for (int k = 0; k < DATA_SZ / 16; k++)
            rxmm((Xmm *)init + k);
        State st, a, b;
        rstate(&st);
        int x87_heavy = xrn(8) == 0, x87_no_ne = 0, has_fxsave = 0;
        F80 st_in[8], st_a[8], st_b[8];
        u8 ftw_in = (u8)xrnd(), ftw_a = 0, ftw_b = 0;
        if (x87_heavy) {
            x87_heavy_cnt++;
            x87_fill_mem(init);
            x87_rand_st(st_in, 1);
            st.fcw = x87_rand_cw(&x87_no_ne);
            u16 top = (u16)(xrn(8) << 11);
            st.fsw = top | (u16)xrn(64) | (u16)((xrn(16) << 8) & 0x4700);
            if (st.fsw & ~st.fcw & 63)
                st.fsw |= 0x8080;
            else
                st.fsw &= ~0x8080;
        } else {
            // No IDT in random sequences. Start as after FNCLEX: even a masked flag could be
            // unmasked by one random FLDCW and fault on the next. check_x87mf exercises that case.
            st.fsw &= 0x7f00;
            for (int j = 0; j < 8; j++) {
                st_in[j].m = st.mm[j];
                st_in[j].se = (u16)xrnd();
            }
        }
        u8 code[4096];
        int len = 0, n = 1 + rn(maxlen), at[64], cnt = 0;
        u32 taint = 0;
        struct { int pos, to; } br[64];
        int nbr = 0;
        for (int k = 0; k < n; k++) {
            at[k] = len;
            if (rn(6) == 0 && k < n - 1) { // a forward jump over a few instructions
                int cc = rn(17);
                static const u32 uf[8] = {OF, CF, ZF, CF | ZF, SF, PF, SF | OF, SF | OF | ZF};
                if (cc < 16 && uf[cc >> 1] & taint)
                    cc = 16;
                br[nbr].pos = len, br[nbr++].to = k + 1 + rn(4);
                if (cc == 16)
                    code[len] = 0xe9, len += 5;
                else
                    code[len] = 0x0f, code[len + 1] = 0x80 | cc, len += 6;
                cnt++;
                continue;
            }
            Insn i;
            u32 td;
            int skipped = 0; // a jump may go over this instruction: then it clears no taint
            for (int q = 0; q < nbr; q++)
                skipped |= br[q].to > k;
            for (;;) {
                len = at[k];
                if (x87_heavy && xrn(4) != 0) {
                    len += gen_x87(code + len, &i, &has_fxsave, skipped, taint);
                    break;
                }
                if (us && rn(12) == 0) { // things that gen_insn leaves out
                    static const u8 s[9][24] = {{0xe8, 5, 0, 0, 0, 0xe9, 1, 0, 0, 0, 0xc3}, {0x56, 0x57, 0x51, 0xb9, 9, 0, 0, 0, 0xf3, 0xa4, 0x59, 0x5f, 0x5e}, {0x56, 0x57, 0x51, 0xb9, 5, 0, 0, 0, 0xf3, 0xab, 0x59, 0x5f, 0x5e},
                        {0x8b, 0x46, 8, 0x8b, 0x56, 12, 0xf0, 0x0f, 0xc7, 0x4e, 8}, {0x0f, 0xc7, 0x4e, 8}, {0x55, 0x8b, 0xec, 0x50, 0xc9}, {0x64, 0x89, 0x05, 0x10, 0, 0, 0, 0x64, 0x03, 0x4d, 0x20}, {0x56, 0x57, 0xa5, 0xa4, 0xad, 0xaa, 0x5f, 0x5e},
                        {0x8c, 0x5e, 0x10, 0x0f, 0xae, 0x5e, 0x14, 0x0f, 0xae, 0x56, 0x14, 0x66, 0x8c, 0x4e, 0x1a}};
                    static const u8 sl[9] = {11, 13, 13, 11, 4, 5, 11, 8, 15};
                    int w = rn(9);
                    if (u64mode && w != 0 && w != 1 && w != 2 && w != 3 && w != 4 && w != 7)
                        w = 0;
                    memcpy(code + len, s[w], sl[w]);
                    len += sl[w];
                    memset(&i, 0, sizeof i);
                    if (w == 6)
                        i.op = O_ALU;
                    break;
                }
                len += gen_insn(code + len, &i, 1);
                if (x87_heavy && i.op == O_X87 && i.opc == 0xd9 && i.mem && (i.reg & 7) == 5)
                    continue; // gen_x87 tests FLDCW with controlled CW so random bytes don't unmask #MF
                if (use_flags(&i) & taint)
                    continue;
                if (i.op == O_X87 && i.opc >= 0xd8 && i.opc <= 0xdf)
                    x87_stat[i.opc - 0xd8]++;
                break;
            }
            td = i.sk == K_CL ? CF | OF | AF : undefined(&i, 0);
            if (i.op == O_BSF || i.op == O_BSR) td = STATUS & ~ZF;
            taint = skipped ? taint | td : (taint & ~set_flags(&i)) | td;
            cnt++;
        }
        at[n] = len;
        for (int q = 0; q < nbr; q++) {
            int to = at[br[q].to > n ? n : br[q].to], il = code[br[q].pos] == 0xe9 ? 5 : 6, d = to - br[q].pos - il;
            memcpy(code + br[q].pos + il - 4, &d, 4);
        }
        code[len++] = 0xf4;
        u32 off = rn(4096 - 600) + (rn(4) ? 0 : 3400); // sometimes across a page boundary
        if (batch && evict) // keep the page cold but accumulate translations across rounds
            jit_reset_heat(c);
        else if (batch)
            jit_reset(c);
        u64 saved_cr0 = c->cr0;
        if (x87_no_ne)
            c->cr0 &= ~32ull;
        for (int pass = 0; pass < 2; pass++) {
            data_in(c, init);
            if (mmu_on_write)
                for (int q = 0; q < len; q += 64)
                    mmu_on_write(c, 0x400000 + off + q, 64);
            memcpy(c->ram + 0x400000 + off, code, len);
            memcpy(c->r, st.r, 128), memcpy(c->x, st.x, 256);
            memcpy(c->st, st_in, sizeof st_in);
            c->fcw = st.fcw, c->fsw = st.fsw, c->ftw = ftw_in;
            c->fip = c->fdp = 0;
            set_rflags(c, st.fl);
            c->rip = code_va + off;
            c->halted = 0;
            c->nexc = 0;
            if (pass)
                jit_run(c);
            else
                while (!interp_step(c))
                    ;
            State *o = pass ? &b : &a;
            memcpy(o->r, c->r, 128), memcpy(o->x, c->x, 256), o->fl = get_rflags(c);
            for (int j = 0; j < 8; j++) o->mm[j] = c->st[j].m;
            memcpy(pass ? st_b : st_a, c->st, sizeof st_in);
            if (pass) ftw_b = c->ftw; else ftw_a = c->ftw;
            o->fcw = c->fcw, o->fsw = c->fsw;
            data_out(c, pass ? d2 : d1);
            if (c->halted != 1 || c->nexc || c->rip != code_va + off + len) {
                printf("round %d pass %d ended at %llx, not %llx (halted %d, exceptions %llu)\n", r, pass, c->rip, code_va + off + len, c->halted, c->nexc);
                bad++;
            }
        }
        c->cr0 = saved_cr0;
        total += cnt;
        u32 mask = STATUS & ~taint;
        if (memcmp(st_a, st_b, sizeof st_in) || ftw_a != ftw_b || memcmp(a.r, b.r, 128) || memcmp(a.x, b.x, 256) || (a.fl ^ b.fl) & mask ||
            a.fcw != b.fcw || a.fsw != b.fsw || memcmp(d1, d2, DATA_SZ)) {
            if (bad++ < 12) {
                printf("MISMATCH seed %llu (%d instructions, at %x%s)\n", seed + r, cnt, off, x87_heavy ? ", x87-heavy" : "");
                for (int k = 0; k < n; k++) {
                    printf("   ");
                    for (int j = at[k]; j < at[k + 1]; j++) printf(" %02x", code[j]);
                    puts("");
                }
                for (int j = 0; j < 8; j++)
                    if (memcmp(&st_a[j], &st_b[j], 10))
                        printf("  st%d: in %04x:%016llx interp %04x:%016llx jit %04x:%016llx\n",
                               j, st_in[j].se, (unsigned long long)st_in[j].m,
                               st_a[j].se, (unsigned long long)st_a[j].m,
                               st_b[j].se, (unsigned long long)st_b[j].m);
                for (int j = 0; j < 16; j++) {
                    if (a.r[j] != b.r[j]) printf("  r%d: in %llx interp %llx jit %llx\n", j, st.r[j], a.r[j], b.r[j]);
                    if (memcmp(&a.x[j], &b.x[j], 16)) printf("  x%d: in %llx:%llx interp %llx:%llx jit %llx:%llx\n", j, st.x[j].q[1], st.x[j].q[0], a.x[j].q[1], a.x[j].q[0], b.x[j].q[1], b.x[j].q[0]);
                }
                if ((a.fl ^ b.fl) & mask) printf("  flags in %llx interp %llx jit %llx mask %x\n", st.fl, a.fl & STATUS, b.fl & STATUS, mask);
                if (a.fcw != b.fcw || a.fsw != b.fsw || ftw_a != ftw_b)
                    printf("  x87 cw/sw/tw in %x/%x/%x interp %x/%x/%x jit %x/%x/%x\n",
                           st.fcw, st.fsw, ftw_in, a.fcw, a.fsw, ftw_a, b.fcw, b.fsw, ftw_b);
                for (int j = 0; j < DATA_SZ; j += 8)
                    if (memcmp(d1 + j, d2 + j, 8)) { printf("  memory %x: in %llx interp %llx jit %llx\n", j, *(u64 *)(init + j), *(u64 *)(d1 + j), *(u64 *)(d2 + j)); break; }
            }
        }
    }
    printf("JIT against the interpreter: %d sequences, %llu instructions, %d mismatches\n", rounds, total, bad);
    if (getenv("X87STAT")) {
        u64 sum = 0;
        for (int k = 0; k < 8; k++)
            sum += x87_stat[k];
        printf("x87 instructions (%llu x87-heavy sequences, %llu total):", (unsigned long long)x87_heavy_cnt, (unsigned long long)sum);
        for (int k = 0; k < 8; k++)
            printf(" %02x:%llu", 0xd8 + k, (unsigned long long)x87_stat[k]);
        puts("");
    }
    if (getenv("STATS"))
        jit_stats();
    return bad != 0;
}
