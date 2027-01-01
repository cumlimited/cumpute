// SPDX-License-Identifier: GPL-3.0-only
// The data-abort handler that runs inside the VM: fills the mirror from the guest's page tables without leaving the
// VM. Freestanding; lives in the __vmrt section with vm.S.
#include "cpu.h"
#include "pcmpstr.h"
#define PV_ 0x0000C00000000000ull
#define RAM(pa) ((u8 *)PV_ + (pa))
#define TAB(off) ((u64 *)((u8 *)c + (off)))
#define IN_VM
#include "link.h"
#include "space.h"
u64 vm_miss(CPU *c, u64 va, u64 link);

// Leaf routines with explicit fault sites. A stage-2 write trap redirects
// to the failure return without losing the C caller's stack or registers.
int vm_store(volatile void *p, u64 val);
__asm__(".section __TEXT,__vmrt,regular,pure_instructions\n"
        ".globl _vm_cas, _vm_store, _vm_cas_access, _vm_store_access, _vm_access_failed\n"
        "_vm_cas: mov x3, x1\n"
        "_vm_cas_access: casal x3, x2, [x0]\n"
        "cmp x3, x1\n cset w0, eq\n ret\n"
        "_vm_store:\n"
        "_vm_store_access: str x1, [x0]\n"
        "mov w0, #1\n ret\n"
        "_vm_access_failed: mov w0, #-1\n ret\n"
        ".text\n");

S_NOINL int recover_vm(CPU *c, u64 arm) {
    if (!translated_pc(arm) || arm < SHV)
        return 0;
    Block *b = block_at_off(c, (u32)(arm - SHV));
    if (!b)
        return 0;
    u64 base = (u64)BCODE(b) - c->sh_host + SHV;
    u32 off = (u32)((arm - base) >> 2), k = b->map;
    for (u32 j = 0; j < b->nmap && MAPS[b->map + j].arm <= off; j++)
        k = b->map + j;
    if (MAPS[k].cinv & MAP_NO_PF)
        return 0;
    c->rip = block_page(b, c->hregs[8]) | MAPS[k].rip;
    c->nzcv = (c->hregs[15] & 0xf0000000) ^ ((MAPS[k].cinv & 1) ? 0 : 1u << 29);
    c->pfv = c->hregs[10];
    c->afv = c->hregs[11];
    c->rsp_shadow = c->hregs[13];
    return 1;
}
S_NOINL int ram_ok(CPU *c, u64 pa, u64 n) {
    return (pa < c->ramsize && pa + n <= c->ramsize) || (pa - (1ull << 32) < c->hi_size && pa - (1ull << 32) + n <= c->hi_size);
}
S_NOINL int rd64(CPU *c, u64 va, u64 *out) {
    if (!canonical(va) || (va & 4095) > 4088)
        return 0;
    Walk w;
    if (x86_walk(c, va, 0, 0, 0, &w) || w.pa >> 39 || !ram_ok(c, w.pa, 8) || w.pa - c->rom_pa < c->rom_size)
        return 0;
    *out = *(volatile u64_ *)RAM(w.pa);
    return 1;
}
S_NOINL u32 pf_flags(CPU *c) {
    u32 n = (u32)c->nzcv >> 28, x = (u32)c->pfv & 0xff;
    x ^= x >> 4, x ^= x >> 2, x ^= x >> 1;
    return (n & 8 ? SF : 0) | (n & 4 ? ZF : 0) | (n & 2 ? 0 : CF) | (n & 1 ? OF : 0) |
           (x & 1 ? 0 : PF) | (((u32)c->pfv ^ (u32)c->afv) & AF);
}
S_NOINL int deliver_pf(CPU *c, u64 va, u32 err) {
    if (c->mode != 8 || !(c->efer & 0x400) || (c->cpl != 0 && c->cpl != 3))
        return 1;
    if (!recover_vm(c, c->elr) || c->idt.limit < 14 * 16 + 15)
        return 1;
    u64 lo, hi;
    if (!rd64(c, c->idt.base + 14 * 16, &lo) || !rd64(c, c->idt.base + 14 * 16 + 8, &hi))
        return 1;
    u32 type = lo >> 40 & 15, ist = lo >> 32 & 7;
    if (!(lo >> 47 & 1) || type != 14 || ist)
        return 1;
    u64 target = (lo & 0xffff) | (lo >> 32 & 0xffff0000) | hi << 32;
    u32 cs = lo >> 16 & 0xffff, old = c->cpl;
    u64 sp;
    if (old == 3) {
        if (!rd64(c, c->tr.base + 4, &sp))
            return 1;
    } else
        sp = c->r[RSP];
    sp &= ~15ull;
    if (sp < 48 || !canonical(sp) || !canonical(sp - 48) || ((sp - 48) & 4095) > 4096 - 48)
        return 1;
    Walk w;
    if (x86_walk(c, sp - 48, 1, 0, 0, &w) || w.pa >> 39 || !ram_ok(c, w.pa, 48) || w.pa - c->rom_pa < c->rom_size)
        return 1;
    if (w.pa >> 36 || pa_has_code(w.pa))
        return 1;
    u32 fl = pf_flags(c) | c->sfl | (c->df ? DF : 0) | 2;
    u64 fr[6] = {(u32)err, c->rip, c->seg[1].sel, fl, c->r[RSP], c->seg[2].sel};
    u64 old_ctx = c->ctx, target_pc = 0;
    u32 old_cpl = c->cpl;
    u64 tag = target >> 63 ? target : target ^ c->ctxs[0];
    u64 *j = (u64 *)((u8 *)c + E_JC) + JC_IX(tag) * 2;
    if (j[0] == tag && translated_pc(j[1]))
        target_pc = j[1];
    else {
        c->cpl = 0, c->ctx = c->ctxs[0];
        target_pc = vm_miss(c, target, 0);
        c->cpl = old_cpl, c->ctx = old_ctx;
    }
    if (!target_pc)
        return 1;
    volatile u64_ *st = (volatile u64_ *)RAM(w.pa);
    for (int k = 0; k < 6; k++)
        if (vm_store(&st[k], fr[k]) < 0)
            return 1;
    __asm__ volatile("dsb ishst" ::: "memory");
    c->cr2 = va;
    c->r[RSP] = sp - 48;
    c->seg[1] = (Seg){.sel = (u16)(cs & ~3), .attr = 0xa09b, .limit = ~0u};
    if (old)
        c->seg[2] = (Seg){0};
    c->mode = 8;
    c->rip = target;
    c->sfl &= ~(u32)(TF | NT | IF);
    c->cpl = 0;
    set_ctx(c);
    c->nexc++;
    c->rsp_shadow = c->hregs[13];
    c->elr = target_pc;
    return 0;
}

__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) int vm_fault(CPU *c) {
    u64 esr = c->esr, va = c->far;
    int ec = esr >> 26 & 63, fsc = esr & 63, wr = esr >> 6 & 1;
    if ((ec != 0x25 && ec != 0x24) || (fsc & 0x3c) < 4 || (fsc & 0x3c) > 12) // translation, access flag, permission
        return 1;
    if (c->elr >= c->code_hi || (!translated_pc(c->elr) && !runtime_pc(c->elr)))
        return 1;
    if (va - (c->rs_lo - 0x1000) < 0x1000) { // the shadow return stack ran over: start again
        c->hregs[13] = c->rs_hi - 16;
        return 0;
    }
    if (c->ctx >> 47 & 1 && va >> 32) // a 32-bit program's address that has to wrap
        return 1;
    if (!wr && translated_pc(c->elr)) { // ARM calls an atomic instruction's missing page a read, x86 a write
        u32 i = *(u32 *)c->elr;
        wr = (i & 0x3b200c00) == 0x38200000 || (i & 0x3fa07c00) == 0x08a07c00 || (i & 0xbfa07c00) == 0x08207c00; // LDSET and its like, CAS, CASP
    }
    Walk w;
    int k = c->ctx >> 48 & 1;
    if (!canonical(va))
        return 1;
    int xr = x86_walk(c, va, wr, k, 0, &w);
    if (xr & 0x100) {
        if (!deliver_pf(c, va, xr & 0xff)) {
            c->npf_in++;
            return 2;
        }
        c->npf_fb++;
        return 1;
    }
    if (xr || w.pa >> 39)
        return 1;
    int r = mirror_map(c, va, &w);
    if (r < 0)
        return 1;
    c->nfill++;
    __asm__ volatile("dsb nshst");
    if (r == 1)
        __asm__ volatile("tlbi vaae1, %0\n dsb nsh" ::"r"(va << 8 >> 20));
    __asm__ volatile("isb");
    return 0;
}

/* The link's block is too far away for a branch: from now on its stub goes through the jump cache, not in here. */
S_FN void far_stub(CPU *c, Link *l) {
    u32 *s = LSLOT(l) + ((s32)(l->orig << 6) >> 6);
    for (int k = 0; k < 8; k++) {
        u32 w = __atomic_load_n(XW(s + k), __ATOMIC_RELAXED);
        if (w >> 26 != 5)
            continue;
        u64 to = (u64)(s + k) - c->sh_host + (s64)((s32)(w << 6) >> 6) * 4;
        if ((to & (AREA_SIZE - 1)) == c->rt_link)
            br_to(c, s + k, s + k + ((s32)(w << 6) >> 6) + ((s32)(c->rt_far - c->rt_link) >> 2)), c->nfar++;
        return;
    }
}

/* Where the block for va is, after a miss in the jump cache (link 0) or a link's first use (its exit code), which is
 * then made: if there is a block that the guest's tables lead to, or 0. */
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u64 vm_miss(CPU *c, u64 va, u64 link) {
    int user = c->ctx >> 48 & 1, cpl = user ? 3 : 0, mode = c->ctx >> 47 & 1 ? 4 : 8;
#ifdef CHECK_JIT
    c->nmiss++; // Count every entry, including unpatchable links.
#endif
    Link *l = link ? &LINKS[link >> 8] : 0;
    Walk w, w2;
    if (l && !l->reloc)
        va = l->target;
    if (!canonical(va) || x86_walk(c, va, 0, user, 1, &w))
        return c->nwhy[0]++, 0;
    Block *b;
    int why = 1;
    int r = may_reloc(c, cpl, mode);
    for (u32 i = __atomic_load_n(&HASHT[block_hash(va, w.pa, cpl, r)], __ATOMIC_ACQUIRE);; i = b->hnext) {
        while (!i) {
            if (!r)
                return c->nwhy[why]++, 0;
            r = 0;
            i = __atomic_load_n(&HASHT[block_hash(va, w.pa, cpl, 0)], __ATOMIC_ACQUIRE);
        }
        b = &BLOCKS[i - 1];
        if (!matches_va(b, va) || b->pa0 != w.pa || b->cpl != cpl || b->mode != mode || b->env != block_env(c) ||
            __atomic_load_n(&b->dead, __ATOMIC_ACQUIRE))
            continue;
        if (BPA1(b) != ~0ull) {
            u64 v = (va | 4095) + 1;
            if (!canonical(v) || x86_walk(c, v, 0, user, 1, &w2) || w2.pa != BPA1(b)) {
                why = 2;
                continue;
            }
        }
        break;
    }
    if (b->reloc && va != b->va)
        mark_vpn(va), c->reloc_vm++;
    int kern = va >> 63 && !user, local = kern && !w.g;
    if (BPA1(b) != ~0ull) {
        u64 v = (va | 4095) + 1;
        rec_add(c, v, &w2, REC_CODE);
        local |= kern && !w2.g;
    }
    rec_add(c, va, &w, REC_CODE);
    u64 at = (u64)BCODE(b) - c->sh_host + SHV;
    if (l) {
        if (local)
            return at;
        if (!can_patch(l, b))
            return at;
        if (!branch_fits(LSLOT(l), BCODE(b))) {
            far_stub(c, l);
            return at;
        }
        if (__atomic_load_n(&l->to, __ATOMIC_ACQUIRE))
            return at;
        int kfar = l->far_ && l->kern;
        if (kfar && !klink_trylock(vhash(l->target)))
            return at;
        u32 zero = 0;
        if (!__atomic_compare_exchange_n(&l->to, &zero, ~0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (kfar)
                klink_unlock(vhash(l->target));
            return at;
        }
        int got = 0;
        for (int k = 0; k < 5; k++) {
            u8 z = 0;
            if (__atomic_compare_exchange_n(&b->in_lock, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                got = 1;
                break;
            }
            if (k < 4)
                __asm__ volatile("yield");
        }
        if (!got) {
            __atomic_store_n(&l->to, 0, __ATOMIC_RELEASE);
            if (kfar)
                klink_unlock(vhash(l->target));
            return at;
        }
        if (__atomic_load_n(&b->dead, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&b->in_lock, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&l->to, 0, __ATOMIC_RELEASE);
            if (kfar)
                klink_unlock(vhash(l->target));
            return 0;
        }
        u32 id = (u32)(l - LINKS) + 1;
        l->next = b->in, l->prev = 0;
        if (b->in)
            LINKS[b->in - 1].prev = id;
        b->in = id;
        if (kfar && !l->knext) {
            u32 *h = &KLINKS[vhash(l->target)];
            l->knext = *h ? *h : ~0u;
            *h = id;
        }
        note_cross(l, b);
        flush_block(c, b);
        br_to(c, LSLOT(l), BCODE(b));
        __atomic_store_n(&l->to, (u32)(b - BLOCKS) + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&b->in_lock, 0, __ATOMIC_RELEASE);
        if (kfar)
            klink_unlock(vhash(l->target));
        if (l->far_)
            c->nlinked_far++;
        else
            c->nlinked_near++;
        return at;
    }
    if (local) {
        if (c->nlocal >= 1024)
            return c->nwhy[3]++, 0;
        c->local[c->nlocal++] = JC_IX(va);
    }
    if (!user && !(va >> 63))
        c->low0[c->slot] = 1;
    u64 t = kern ? va : va ^ c->ctx, *j = (u64 *)((u8 *)c + E_JC) + JC_IX(t) * 2;
    j[0] = t, j[1] = at;
#ifndef CHECK_JIT
    c->nmiss++;
#endif
    return at;
}
/* MOV to CR3. 0: the host has to do it. vm.S loads the tables and the context after it. */
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u64 vm_cr3_c(CPU *c, u64 v) {
    int local = space_switch(c, v);
    if (local < 0)
        return 0;
    if (local)
        local_moved(c);
    c->rsp_shadow = c->rs_hi - 16; // its return addresses may belong to the old translations
    c->ncr3++;
    return 1;
}
/* Forgets where the code is that starts in the last n (a power of two) bytes of va's lower-half page, in the current
 * address space. Direct links stay inside a page and are only reached from here or through the shadow stack. */
S_FN void purge_page(CPU *c, u64 va, u32 n) {
    u64 *j = (u64 *)((u8 *)c + E_JC);
    for (int k = c->low0[c->slot] ? 0 : 1; k < 2; k++) {
        u64 tag = ((va | 4095) ^ c->ctxs[k]) & ~(u64)(n - 1); // the context leaves the low 4 bits alone
        u64 *t = &j[(JC_IX(tag) & ~(n - 1)) * 2], *e = t + n * 2;
        for (; t < e; t += 2)
            if (!(((t[0] ^ tag) & ~(1ull << 47)) >> 12)) // bit 47: 32-bit code
                t[0] = ~0ull;
    }
}
/* INVLPG at CPL 0. 0: the host has to do it, because code ran from that page. */
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u64 vm_invlpg_c(CPU *c, u64 va) {
    if (!canonical(va))
        return 0;
    u64 done = 1; // 2: the context or shadow stack changed and has to be reloaded
    if (!(va >> 63) && RECS(c->slot)->big) { // va may be anywhere in the big page
        if (fresh_asid(c, c->slot))
            return c->nwhy[5]++, 0;
        activate(c, c->slot);
        c->nforget++;
        c->rsp_shadow = c->rs_hi - 16;
        done = 2;
    } else if (code_vpn(va)) {
        if (va >> 63) {
            for (int b = 0; b < 2; b++) { // links into this page sit in its bucket; into a block from the page before, in that one's
                u64 pg = (va >> 12) - b;
                u32 h = vhash(pg << 12);
                if (b && h == vhash(va))
                    break;
                if (!klink_trylock(h))
                    return 0;
                u32 n = __atomic_load_n(&KLINKS[h], __ATOMIC_ACQUIRE), hit = 0;
                for (u32 k = 0; n && n != ~0u && k < 64; k++, n = LINKS[n - 1].knext) // what the host would unlink
                    if (LINKS[n - 1].target >> 12 == pg) {
                        hit = 1;
                        break;
                    }
                hit |= n && n != ~0u; // a long list: the host walks it
                klink_unlock(h);
                if (hit)
                    return c->nwhy[4]++, 0;
            }
            u64 *j = (u64 *)((u8 *)c + E_JC);
            for (int b = 0; b < 2; b++) { // blocks from this page, and from the one before that may end in it
                u64 v = va - b * 4096;
                for (u32 i = 0; i < 4096; i++) {
                    u64 *t = &j[((JC_IX(v) & ~0xfffu) | i) * 2];
                    if (t[0] >> 12 == v >> 12)
                        t[0] = ~0ull;
                }
            }
            c->rsp_shadow = c->rs_hi - 16;
            done = 2;
        } else {
            Recs *q = RECS(c->slot);
            u32 at;
            Rec *r = rec_find(q, va, &at);
            if (q->full || q->stale || (r && r->key & REC_CODE && !(r->key & REC_DEAD))) {
                purge_page(c, va, 4096);
                purge_page(c, va - 4096, 16); // only a block's first instruction can cross into this page
                c->npurge++;
                c->rsp_shadow = c->rs_hi - 16;
                done = 2;
            }
        }
    }
    u64 *t = TAB(c->root[va >> 63]), *e;
    if (!(t = tab_next(c, t + (va >> 39 & 511), 0)) || !(t = tab_next(c, t + (va >> 30 & 511), 0)))
        return done; // nothing was mapped, so no TLB holds it either
    e = t + (va >> 21 & 511);
    if ((*e & 3) == 3)
        e = tab_next(c, e, 0) + (va >> 12 & 511);
    if (!*e)
        return done;
    *(volatile u64 *)e = 0;
    __asm__ volatile("dsb nshst\n tlbi vaae1, %0\n dsb nsh\n isb" ::"r"(va << 8 >> 20));
    return done;
}
/* FXSAVE (1) and FXRSTOR (0) in 64-bit code. Bit 3 selects 64-bit x87 pointers in both state helpers.
 * The SSE registers are in c->x. Return 0 for a fault or an MXCSR change requiring the host. */
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u64 vm_fx(CPU *c, u64 va, u64 desc) {
    int st = desc & 7;
    u64 ptrmask = desc & 8 ? ~0ull : 0xffffffff;
    Walk w;
    if (va & 15 || (va & 4095) > 4096 - 416 || c->cr0 & 12 || !canonical(va) || x86_walk(c, va, st, c->cpl == 3, 0, &w))
        return 0;
    if (w.pa + 416 > c->ramsize && w.pa - (1ull << 32) >= c->hi_size)
        return 0;
    volatile u64 *a = (u64 *)RAM(w.pa), *x = (u64 *)c->x;
    if (st) {
        int top = c->fsw >> 11 & 7;
        if (vm_store(a, c->fcw | (u32)c->fsw << 16 | (u64)c->ftw << 32) < 0 ||
            vm_store(a + 1, c->fip & ptrmask) < 0 || vm_store(a + 2, c->fdp & ptrmask) < 0 ||
            vm_store(a + 3, c->mxcsr | 0xffffull << 32) < 0)
            return 0;
        for (int k = 0; k < 8; k++)
            if (vm_store(a + 4 + k * 2, c->st[(top + k) & 7].m) < 0 ||
                vm_store(a + 5 + k * 2, c->st[(top + k) & 7].se) < 0)
                return 0;
        for (int k = 0; k < 32; k++)
            if (vm_store(a + 20 + k, x[k]) < 0)
                return 0;
        return 1; // the last 96 bytes stay as they were: XP x64 keeps its kernel stack's limits there
    }
    if ((u32)a[3] != c->mxcsr || c->mxcsr >> 16)
        return 0;
    u64 h = a[0];
    c->fcw = h, c->fsw = h >> 16, c->ftw = h >> 32;
    c->fip = a[1] & ptrmask, c->fdp = a[2] & ptrmask;
    int top = c->fsw >> 11 & 7;
    for (int k = 0; k < 8; k++)
        c->st[(top + k) & 7].m = a[4 + k * 2], c->st[(top + k) & 7].se = a[5 + k * 2];
    for (int k = 0; k < 32; k++)
        x[k] = a[20 + k];
    return 1;
}
/* XSAVE (op 4), XSAVEOPT (6) and XRSTOR (0) at va in 64-bit code, for the components in EDX:EAX; see xstate() in interp.c.
 * 0: the host has to do it, also for whatever faults. */
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u64 vm_xs(CPU *c, u64 va, u64 desc) {
    int op = desc & 7;
    u64 ptrmask = desc & 8 ? ~0ull : 0xffffffff;
    Walk w;
    if (c->avx_slow || va & 63 || (va & 4095) > 4096 - 832 || !canonical(va) || x86_walk(c, va, op != 0, c->cpl == 3, 0, &w))
        return 0;
    if (w.pa + 832 > c->ramsize && w.pa - (1ull << 32) >= c->hi_size)
        return 0;
    volatile u64 *a = (u64 *)RAM(w.pa), *x = (u64 *)c->x, *y = (u64 *)c->yh;
    u64 want = c->xcr0 & ((u32)c->r[RAX] | c->r[RDX] << 32), bv = a[64];
    int top = c->fsw >> 11 & 7;
    if (op) {
        u64 fx = 0, fy = 0, f87 = 0, used;
        for (int k = 0; k < 32; k++)
            fx |= x[k], fy |= y[k];
        for (int k = 0; k < 8; k++)
            f87 |= c->st[k].m | c->st[k].se;
        used = (f87 || c->fcw != 0x37f || c->fsw || c->ftw || c->fip || c->fdp) | (fx || c->mxcsr != 0x1f80) << 1 | !!fy << 2;
        u64 put = op == 6 ? want & used : want;
        if (put & 1) {
            if (vm_store(a, c->fcw | (u32)c->fsw << 16 | (u64)c->ftw << 32) < 0 ||
                vm_store(a + 1, c->fip & ptrmask) < 0 || vm_store(a + 2, c->fdp & ptrmask) < 0)
                return 0;
            for (int k = 0; k < 8; k++)
                if (vm_store(a + 4 + k * 2, c->st[(top + k) & 7].m) < 0 || vm_store(a + 5 + k * 2, c->st[(top + k) & 7].se) < 0)
                    return 0;
        }
        if (want & 6 && vm_store(a + 3, c->mxcsr | 0xffffull << 32) < 0)
            return 0;
        for (int k = 0; put & 2 && k < 32; k++)
            if (vm_store(a + 20 + k, x[k]) < 0)
                return 0;
        for (int k = 0; put & 4 && k < 32; k++)
            if (vm_store(a + 72 + k, y[k]) < 0)
                return 0;
        return vm_store(a + 64, (bv & ~want) | (want & used)) >= 0;
    }
    if (bv & ~c->xcr0 || a[65] || a[66] || (want & 6 && (u32)a[3] != c->mxcsr)) // a new MXCSR also changes ARM's FPCR
        return 0;
    if (want & 1) {
        int on = bv & 1;
        u64 h = on ? a[0] : 0x37f;
        c->fcw = h, c->fsw = h >> 16, c->ftw = h >> 32;
        c->fip = on ? a[1] & ptrmask : 0, c->fdp = on ? a[2] & ptrmask : 0;
        top = c->fsw >> 11 & 7;
        for (int k = 0; k < 8; k++)
            c->st[(top + k) & 7].m = on ? a[4 + k * 2] : 0, c->st[(top + k) & 7].se = on ? a[5 + k * 2] : 0;
    }
    for (int k = 0; want & 2 && k < 32; k++)
        x[k] = bv & 2 ? a[20 + k] : 0;
    for (int k = 0; want & 4 && k < 32; k++)
        y[k] = bv & 4 ? a[72 + k] : 0;
    return 1;
}

// Return the index in the low byte and NZCV (inverted carry) in bits 31:28.
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u32 vm_pcmpistri_c(const Xmm *v, int u) {
    int w = u & 1, n = 16 >> w;
    int l = strlenx(v[0], w, 1, 0, 0), h = strlenx(v[1], w, 1, 0, 0);
    int mask = pcmp_mask(v[0], v[1], u, l, h);
    return pcmp_index(mask, u, n) | (u32)(l < n) << 31 | (h < n) << 30 | !mask << 29 | (mask & 1) << 28;
}

S_NOINL int vm_desc(CPU *c, u16 sel, Seg *s) {
    u32 off = sel & ~7;
    u64 va = c->gdt.base + off;
    Walk w;
    if (!off || off + 7 > c->gdt.limit)
        return 0;
    if (va & 7 || !canonical(va) || x86_walk(c, va, 0, 0, 0, &w) ||
        (w.pa >= c->ramsize && w.pa - (1ull << 32) >= c->hi_size))
        return -1;
    u64 d = *(volatile u64 *)RAM(w.pa);
    s->sel = sel, s->attr = d >> 40 & 0xf0ff;
    s->base = (d >> 16 & 0xffffff) | (d >> 32 & 0xff000000);
    s->limit = (d & 0xffff) | (d >> 32 & 0xf0000);
    if (d >> 55 & 1)
        s->limit = s->limit << 12 | 0xfff;
    return 1;
}

// 0 retries in the interpreter, 1 is a completed load or failed LSL, 2 carries a limit in the high half.
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used)) u64 vm_seg_c(CPU *c, u16 sel, u32 op, u16 ss) {
    Seg s = {.sel = sel}, t = {.sel = ss};
    if (sel & 4)
        return 0;
    if (op != 1 && op != 6 && sel > 3) {
        int k = 0;
        while (k < 6 && c->seg[k].sel != sel)
            k++;
        if (k == 6)
            return 0;
    }
    int ok = vm_desc(c, sel, &s); // recheck even a loaded selector: the GDT can change
    u32 type = s.attr & 31, dpl = s.attr >> 5 & 3, rpl = sel & 3;
    if (ok < 0)
        return 0;
    if (op == 6) {
        if (!ok || (type < 16 && type != 2 && type != 9 && type != 11) ||
            ((type & 28) != 28 && (dpl < c->cpl || dpl < rpl)))
            return 1;
        return (u64)s.limit << 32 | 2;
    }
    if (op == 1) {
        if (!ok || (rpl && rpl != 3) || dpl != rpl || (s.attr & 0x609c) != 0x2098 || s.base)
            return 0;
        if (ss || rpl) {
            if ((ss & 7) != rpl || vm_desc(c, ss, &t) != 1 || (t.attr >> 5 & 3) != rpl ||
                (t.attr & 0x9a) != 0x92 || t.base)
                return 0;
        }
        c->seg[1] = s, c->seg[2] = t;
        return 1;
    }
    if (sel > 3 && (!ok || !(type & 16) || (type & 10) == 8 || ((type & 12) != 12 && dpl < rpl) || !(s.attr & 128)))
        return 0;
    c->seg[op] = s;
    if (op == 4) c->fsbase = s.base;
    if (op == 5) c->gsbase = s.base;
    return 1;
}
