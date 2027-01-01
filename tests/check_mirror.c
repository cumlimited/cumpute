// SPDX-License-Identifier: GPL-3.0-only
// The mirror of the guest's page tables (mmu.h, space.h): after a CR3 write it may hold no translation that a fresh walk of
// the guest's tables would refuse, and neither may a TLB that saw only the invalidations the switch asked for. Random
// tables with every page size, random changes to them, accesses, INVLPGs and switches between address spaces.
#include "../src/mmu.h"
#include "../src/space.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int ncpu = 1;
static CPU *c;
static long bad, kept, checked, full;
static u64 rs = 88172645463325252ull;
static u32 rnd(u32 n) { return rs ^= rs << 13, rs ^= rs >> 7, rs ^= rs << 17, (u32)(rs >> 20) % n; }
enum { RAMSIZE = 64 << 20, NTAB = 40 }; // table pages of each level, from 64 KiB on
static u32 SPACES = 5; // more than the mirror has slots in some rounds
static u64 table(int level, int k) { return 0x10000ull + (level * NTAB + k) * 4096ull; }
static const u16 ix[4] = {0, 1, 7, 511}; // the entries in use at the levels above the last
static int wide; // the whole of each table, so that an address space has too many pages or regions to keep
static u64 some_va(void) {
    if (wide)
        return (u64)((s64)(((u64)(rnd(2) ? 256 : 0) << 39 | (u64)ix[rnd(3)] << 30 | (u64)rnd(1 << 18) << 12) << 16) >> 16);
    u64 va = (u64)(rnd(2) ? 256 + rnd(2) : rnd(2)) << 39 | (u64)ix[rnd(3)] << 30 | (u64)ix[rnd(4)] << 21 | (u64)(rnd(4) ? rnd(24) : rnd(512)) << 12;
    return (u64)((s64)(va << 16) >> 16);
}
static u64 flags(int l) { // mostly usable, each bit missing now and then
    if (l && rnd(30))
        return PTE_P | PTE_W | PTE_U | PTE_A | (rnd(3) ? PTE_D : 0);
    return (rnd(12) ? PTE_P : 0) | (rnd(4) ? PTE_W : 0) | (rnd(4) ? PTE_U : 0) | (rnd(6) ? PTE_A : 0) | (rnd(3) ? PTE_D : 0) | (rnd(5) ? 0 : 0x100) | (rnd(9) ? 0 : PTE_NX);
}
static u64 entry(int l) { // l: 3 is the root's level
    if (l && (l == 3 || rnd(5)))
        return table(l - 1, rnd(NTAB)) | flags(l);
    u64 size = 1ull << (12 + 9 * l);
    return ((u64)rnd(RAMSIZE >> 12) << 12 & ~(size - 1)) | flags(l) | (l ? PTE_PS : 0);
}
static void change(void) {
    int l = rnd(8) ? 0 : rnd(4);
    u64 *t = (u64 *)(c->ram + table(l, rnd(l == 3 ? SPACES : NTAB)));
    int i = l == 3 ? (rnd(2) ? 256 : 0) + rnd(2) : l == 2 ? ix[rnd(3)] : l ? ix[rnd(4)] : rnd(4) ? rnd(24) : rnd(512);
    if (rnd(3))
        t[i] ^= (u64[]){PTE_W, PTE_U, PTE_A, PTE_D, PTE_P, PTE_NX}[rnd(6)]; // one bit
    else
        t[i] = entry(l);
}
static void change_above(u64 va) { // one bit on the way to a page that the mirror may have, the page's own entry included
    u64 t = c->cr3 & PTE_PA, *e;
    for (int l = 3, to = rnd(4);; l--) {
        e = &((u64 *)(c->ram + t))[va >> (12 + 9 * l) & 511];
        if (l == to || !(*e & PTE_P) || (l < 3 && *e & PTE_PS))
            break;
        t = *e & PTE_PA;
    }
    *e ^= (u64[]){PTE_W, PTE_U, PTE_A}[rnd(3)];
}
static int allowed(u64 va, u64 leaf) { // written apart from the walk under test
    u64 t = c->cr3 & PTE_PA, w = 1, u = 1, e;
    for (int l = 3;; l--) {
        e = ((u64 *)(c->ram + t))[va >> (12 + 9 * l) & 511];
        if (!(e & PTE_P) || !(e & PTE_A) || (e & PTE_NX && !(c->efer & EFER_NXE)))
            return 0;
        w &= e >> 1, u &= e >> 2;
        if (!l || (l < 3 && e & PTE_PS)) {
            u64 mask = (1ull << (12 + 9 * l)) - 1, pa = (e & PTE_PA & ~mask) | (va & mask);
            return e & PTE_A && (leaf & PTE_PA) == (pa & PTE_PA) && (leaf & A_RO || (w & 1 && e & PTE_D)) && (!(leaf & A_EL0) || u & 1);
        }
        t = e & PTE_PA;
    }
}
static struct { u64 va, leaf; u32 asid; } tlb[4096]; // what a TLB may still hold; leaf 0: nothing
static u64 now(u64 va) { // the mirror's leaf, for one 4 KiB page
    u64 *t = TAB(c->root[va >> 63]);
    for (int l = 3; l > 1; l--) {
        if (!(t[va >> (12 + 9 * l) & 511] & 1))
            return 0;
        t = TAB((t[va >> (12 + 9 * l) & 511] & PTE_PA) - c->eng_ipa);
    }
    u64 e = t[va >> 21 & 511];
    if ((e & 3) == 1)
        return e + (va & 0x1ff000);
    return e & 1 ? TAB((e & PTE_PA) - c->eng_ipa)[va >> 12 & 511] : 0;
}
static u32 level2(u64 va) { // what the region has: 0 nothing, 1 a block, 3 a table
    u64 *t = TAB(c->root[va >> 63]);
    for (int l = 3; l > 1; l--) {
        if (!(t[va >> (12 + 9 * l) & 511] & 1))
            return 0;
        t = TAB((t[va >> (12 + 9 * l) & 511] & PTE_PA) - c->eng_ipa);
    }
    return t[va >> 21 & 511] & 3;
}
static void invalidated(void) {
    for (u32 k = 0; k < 4096; k++)
        for (u64 i = 0; i < (c->ntlbi > 32 ? 1 : c->ntlbi); i++)
            if (c->ntlbi > 32 || c->tlbi[i] == tlb[k].va << 8 >> 20 || // a block goes by any address in it
                ((tlb[k].leaf & 2) == 0 && c->tlbi[i] >> 9 == tlb[k].va << 8 >> 29))
                tlb[k].leaf = 0;
    c->ntlbi = 0;
}
static void check(const char *what) {
    invalidated();
    for (u32 k = 0; k < 4096; k++) {
        if (!tlb[k].leaf || (!(tlb[k].va >> 63) && tlb[k].asid != c->slots[c->slot].asid))
            continue;
        checked++;
        u64 m = now(tlb[k].va);
        if (m)
            kept++;
        if (tlb[k].leaf & A_NG && !allowed(tlb[k].va, tlb[k].leaf) && bad++ < 10)
            printf("check_mirror: after %s a TLB may use %llx: %llx, the mirror has %llx\n", what, tlb[k].va, tlb[k].leaf, m);
        if (m && m & A_NG && !allowed(tlb[k].va, m) && bad++ < 10)
            printf("check_mirror: after %s the mirror has %llx: %llx\n", what, tlb[k].va, m);
    }
}
static void access(void) {
    u64 va = some_va();
    Walk w;
    if (x86_walk(c, va, rnd(2), rnd(2), 0, &w))
        return;
    u32 kind = level2(va);
    int r = mirror_map(c, va, &w);
    if (r < 0) {
        mmu_reset(c);
        return;
    }
    u64 is = now(va);
    if (kind != level2(va) && kind) // a block for a table or back: vmalle1
        memset(tlb, 0, sizeof tlb);
    else if (r == 1)
        c->tlbi[0] = va << 8 >> 20, c->ntlbi = 1, invalidated();
    for (u32 k = rnd(4096), n = 0; n < 4096; n++, k = (k + 1) & 4095)
        if (!tlb[k].leaf || n == 4095) {
            tlb[k].va = va, tlb[k].leaf = is, tlb[k].asid = c->slots[c->slot].asid;
            break;
        }
}
/* The hash that stands for a region's entries has to change with them, also when several pages change in the same way. */
static long hashes(int rounds) {
    static __attribute__((aligned(16))) u64 s[512], g[512], was[512];
    long same = 0;
    for (int n = 0; n < rounds; n++) {
        u64 lines = 0, seed[2] = {0x1234000 | 6, 0}, one = ((u64)rnd(1 << 20) << 12) | 0x67;
        for (int k = 1 + rnd(3); k; k--)
            lines |= 1ull << rnd(64);
        seed[1] = lines;
        int kind = rnd(4);
        for (int i = 0; i < 512; i++) // the same frame everywhere, a run of frames, some, or none
            g[i] = kind == 0 ? one : kind == 1 ? one + i * 4096ull : kind == 2 && !rnd(3) ? one ^ (u64)rnd(4096) << 12 : 0;
        for (int i = 0; i < 512; i++) // what the mirror has for them
            s[i] = g[i] ? A_LEAF | A_NG | A_EL0 | 3 | (g[i] & PTE_PA) : 0;
        memcpy(was, g, sizeof g);
        Same w = {PTE_PA, PTE_P | PTE_A, PTE_P | PTE_A, A_EL0, A_RO, PTE_PA | A_EL0 | A_RO, A_RO, A_NG, {seed[0], seed[1]}, 0};
        u64 all = same_groups(s, g, lines, &w), h = hash_groups(g, lines, seed);
        if (h != w.hash || (kind < 2 && all != lines))
            same++, printf("check_mirror: the two ways to hash differ\n");
        u64 bit = 1ull << rnd(64), x, by = rnd(1 << 20);
        int a = rnd(8), b = rnd(8), len = 1 + rnd(8), what = rnd(6), all8 = rnd(2);
        for (u64 m = lines; m; m = all8 ? m & (m - 1) : 0) { // the first group, or the same in each
            u64 *p = g + __builtin_ctzll(m) * 8, *last = g + (63 - __builtin_clzll(lines)) * 8;
            if (what == 0) // unmapped
                for (int i = a; i < a + len && i < 8; i++)
                    p[i] = 0;
            else if (what == 1) // the same bit in all
                for (int i = a; i < a + len && i < 8; i++)
                    p[i] ^= bit;
            else if (what == 2) // other frames
                for (int i = a; i < a + len && i < 8; i++)
                    p[i] ^= by << 12;
            else if (what == 3) // two pages changed places
                x = p[a], p[a] = p[b], p[b] = x;
            else if (what == 4) // two pairs did
                for (int i = 0; i < 2; i++)
                    x = p[i + (a & 6)], p[i + (a & 6)] = p[i + (b & 6)], p[i + (b & 6)] = x;
            else { // two groups did
                for (int i = 0; i < 8; i++)
                    x = p[i], p[i] = last[i], last[i] = x;
                break;
            }
        }
        same += memcmp(was, g, sizeof g) && hash_groups(g, lines, seed) == h;
    }
    return same;
}
int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 12;
    c = calloc(1, E_SIZE);
    c->ram = calloc(1, RAMSIZE), c->ramsize = RAMSIZE, c->eng_ipa = 1ull << 39;
    for (int round = 0; round < rounds; round++) {
        c->cr0 = 1 | CR0_PG | (round % 5 ? CR0_WP : 0), c->efer = 0x500 | (round % 4 ? EFER_NXE : 0);
        c->cr4 = 32 | 128 | (round & 1 ? 1 << 17 : 0);
        for (int l = 0; l < 4; l++)
            for (int k = 0; k < NTAB; k++)
                for (int i = 0; i < 512; i++)
                    ((u64 *)(c->ram + table(l, k)))[i] = entry(l);
        SPACES = round % 3 == 2 ? NTAB : 5, wide = round % 6 >= 4;
        c->cr3 = table(3, 0), c->next_asid = 0;
        memset(tlb, 0, sizeof tlb);
        mmu_reset(c);
        for (int step = 0; step < (wide ? 60 : 400); step++) {
            for (int n = rnd(wide ? 60000 : 300); n; n--)
                access();
            int calm = !rnd(4); // two switches with nothing else, or one bit, between them
            if (calm)
                mmu_cr3(c, c->cr3), check("a switch to the same tables");
            for (int n = calm ? rnd(2) : rnd(3) ? rnd(12) : 0; n; n--)
                calm ? change_above(tlb[rnd(4096)].va) : change();
            if (!rnd(3)) {
                u64 va = some_va();
                mmu_invlpg(c, va);
                invalidated();
                if (now(va) && bad++ < 10)
                    printf("check_mirror: INVLPG left %llx\n", va);
            }
            int s = wide && rnd(4) ? 1 : rnd(SPACES);
            mmu_cr3(c, calm ? c->cr3 : table(3, s) | (round & 1 ? s + 1 : 0));
            full += REGS(c->slot)->full;
            check("a switch");
        }
    }
    long same = hashes(1000000);
    if (same)
        printf("check_mirror: %ld changes left the hash as it was\n", same);
    bad += same;
    printf("check_mirror: %ld translations checked, %ld kept, %ld lists full, %ld wrong\n", checked, kept, full, bad);
    return bad != 0 || kept < 30000 || !full;
}
