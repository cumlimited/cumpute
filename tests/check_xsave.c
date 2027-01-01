// SPDX-License-Identifier: GPL-3.0-only
// XSAVE, XRSTOR, XSAVEOPT, XGETBV, XSETBV and their CPUID leaves in the interpreter.
// The random part has the same cases under Rosetta 2, whose digest is ROSETTA below. To get it again:
//   cc -O1 -w -target x86_64-apple-macos13 -mavx tests/check_xsave.c -o build/xsave.ros && build/xsave.ros
#include "../src/cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#define ROSETTA 0x80b488d3f79dd794ull
enum { CASES = 4096 };
static u64 seed = 88172645463325252ull;
static u64 rnd(void) { return seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17; }
static u64 mix(u64 h, const void *p, int n) {
    for (const u8 *b = p; n--; b++) h = (h ^ *b) * 0x100000001b3ull;
    return h;
}
/* One case: load the state from in[] whole, save it over out[] with one mask, and load that back with another. */
static void make(u8 *in, u8 *out, u32 *m1, u32 *m2) {
    memset(in, 0, 832);
    for (int k = 160; k < 416; k++) in[k] = rnd() >> 20;
    for (int k = 576; k < 832; k++) in[k] = rnd() >> 20;
    for (int k = 0; k < 8; k++) *(u64 *)(in + 32 + k * 16) = rnd() | 1ull << 63, *(u16 *)(in + 40 + k * 16) = 0x3fff + k;
    *(u16 *)in = 0x37f, in[4] = 0xff;
    *(u32 *)(in + 24) = 0x1f80 | (rnd() >> 9 & 3) << 13;
    in[512] = rnd() >> 11 & 7;
    for (int k = 0; k < 832; k++) out[k] = rnd() >> 13;
    memcpy(out + 24, in + 24, 4);
    memset(out + 512, 0, 64), out[512] = rnd() >> 17 & 7;
    *(u16 *)out = 0x37f, *(u16 *)(out + 2) = 0;
    *m1 = rnd() >> 15 & 7, *m2 = rnd() >> 19 & 7;
}
/* Left out: the x87 pointers and opcode, and XSTATE_BV, because a processor may call any component used (Rosetta calls all of them
 * that). Rosetta also stores MXCSR with x87 alone, where the manual says not to; make() has it there already. rules() has both. */
static u64 area(u64 h, u8 *a, int x87) {
    if (x87) h = mix(h, a, 5);
    h = mix(h, a + 24, 4);
    for (int k = 0; x87 && k < 8; k++) h = mix(h, a + 32 + k * 16, 10);
    h = mix(h, a + 160, 352);
    return mix(h, a + 513, 319);
}
#ifdef __x86_64__
int main(void) {
    u8 *in = aligned_alloc(4096, 4096), *out = in + 1024, *end = in + 2048;
    u64 h = 0;
    for (int n = 0; n < CASES; n++) {
        u32 m1, m2;
        make(in, out, &m1, &m2);
        memset(end, 0, 832);
        __asm__ volatile("xrstor (%0)\n mov %3,%%eax\n xsave (%1)\n mov %4,%%eax\n xrstor (%1)\n mov $7,%%eax\n xsave (%2)\n fninit\n vzeroupper\n ldmxcsr %5"
                         :: "r"(in), "r"(out), "r"(end), "r"(m1), "r"(m2), "m"((u32){0x1f80}), "a"(7), "d"(0)
                         : "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
        h = area(area(h, out, m1 & 1 && in[512] & 1), end, 0);
    }
    printf("0x%llxull\n", h);
}
#else
int ncpu = 1;
int pc_hyperv;
int pc_hv_msr(CPU *c, u32 m, u64 *v, int write) { (void)c, (void)m, (void)v, (void)write; return 0; }
void pc_tscdeadline(CPU *c, u64 v) { (void)c, (void)v; }
u64 pc_tscdeadline_rd(CPU *c) { (void)c; return 0; }
u64 host_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
#define DATA 0x200000000ull
#define CODE 0x210000000ull
static CPU *c;
static u8 *data, *code;
static int bad;
#define T(name, cond) do { if (!(cond)) printf("FAIL XSAVE %s\n", name), bad++; } while (0)
static int run(const void *b, int n) { // the exception's vector, or -1
    memset(code, 0x90, 16), memcpy(code, b, n);
    c->rip = CODE, c->nexc = 0, c->halted = 0;
    interp_step(c);
    return c->nexc ? (int)(c->rip - CODE - 0x100) / 16 : -1;
}
enum { SAVE = 4, RSTOR, OPT };
static int state_op(int rex, int g, u32 mask) { // at RBX
    u8 op[] = {rex, 0x0f, 0xae, g << 3 | 3};
    c->r[RAX] = mask, c->r[RDX] = 0;
    return run(op + !rex, 4 - !rex);
}
static int xs(int g, u32 mask) { return state_op(0x48, g, mask); }
static int xsetbv(u64 v) { return c->r[RAX] = (u32)v, c->r[RDX] = v >> 32, c->r[RCX] = 0, run((u8[]){0x0f, 1, 0xd1}, 3); }
static int xgetbv(u32 i) { return c->r[RCX] = i, run((u8[]){0x0f, 1, 0xd0}, 3); }
static void cpuid(u32 l, u32 sub) { c->r[RAX] = l, c->r[RCX] = sub, run((u8[]){0x0f, 0xa2}, 2); }
static void cpuid32(u32 l, u32 at) { // in 32-bit code
    c->r[RAX] = l, c->r[RCX] = 0, memcpy(code, (u8[]){0x0f, 0xa2}, 2);
    c->rip = at, c->mode = 4, c->nexc = 0;
    interp_step(c);
    if (c->nexc || c->rip != at + 2) printf("FAIL XSAVE CPUID in 32-bit code\n"), bad++;
    c->mode = 8;
}
static void fill(int v) {
    for (int k = 0; k < 16; k++) for (int j = 0; j < 16; j++) c->x[k].b[j] = v + k, c->yh[k].b[j] = v + 0x40 + k;
}
static void same(const char *name, int want, int g, u32 mask) { // a fault that changes nothing
    static CPU was;
    was = *c;
    int v = xs(g, mask);
    if (v != want) printf("FAIL XSAVE %s: vector %d\n", name, v), bad++;
    T(name, !memcmp(was.x, c->x, 256) && !memcmp(was.yh, c->yh, 256) && !memcmp(was.st, c->st, sizeof was.st) &&
      was.mxcsr == c->mxcsr && was.fcw == c->fcw && was.fsw == c->fsw && was.ftw == c->ftw && was.fip == c->fip && was.fdp == c->fdp);
}
// The Rosetta digest omits these fields. Check saves and restores separately, including nonzero selector bytes.
static void pointers(void) {
    static const u8 prefixes[] = {0, 0x40, 0x48}, stores[] = {0, SAVE, OPT};
    u64 ip = 0x123489abcdefull, dp = 0x5678fedcba98ull;
    u8 *a = data + 0x4000, fx[160];
    c->r[RBX] = DATA + 0x4000;
    for (int j = 0; j < 3; j++) {
        int rex = prefixes[j];
        u64 mask = rex == 0x48 ? ~0ull : 0xffffffff;
        for (int k = 0; k < 3; k++) {
            int g = stores[k];
            memset(a, 0xa5, 512), memset(a + 512, 0, 64);
            c->fcw = 0x37f, c->fsw = 5 << 11, c->ftw = 0x5a, c->fip = ip, c->fdp = dp;
            if (state_op(rex, g, 1) != -1 || *(u64 *)(a + 8) != (ip & mask) || *(u64 *)(a + 16) != (dp & mask) ||
                (g && (a[512] != 1 || memcmp(a, fx, 24) || memcmp(a + 32, fx + 32, 128))))
                printf("FAIL XSAVE /%d rex %x saved ip/dp %llx/%llx\n", g, rex, *(u64 *)(a + 8), *(u64 *)(a + 16)), bad++;
            if (!g)
                memcpy(fx, a, sizeof fx);
        }
        *(u64 *)(a + 8) = ip, *(u64 *)(a + 16) = dp, *(u32 *)(a + 24) = 0x1f80, a[512] = 1;
        for (int g = 1; g <= RSTOR; g += 4) {
            c->fip = c->fdp = ~0ull;
            if (state_op(rex, g, 1) != -1 || c->fip != (ip & mask) || c->fdp != (dp & mask))
                printf("FAIL XSAVE /%d rex %x restored ip/dp %llx/%llx\n", g, rex, c->fip, c->fdp), bad++;
        }
        c->fip = dp, c->fdp = ip;
        T("XRSTOR without x87 keeps pointers", state_op(rex, RSTOR, 2) == -1 && c->fip == dp && c->fdp == ip);
        a[512] = 0;
        T("XRSTOR initializes pointers", state_op(rex, RSTOR, 1) == -1 && !c->fip && !c->fdp);
        memset(a, 0xcc, 160), memset(fx, 0xcc, sizeof fx), a[512] = 7;
        T("XSAVEOPT omits initial x87", state_op(rex, OPT, 1) == -1 && a[512] == 6 && !memcmp(a, fx, sizeof fx));
    }
}
static void rules(void) {
    u8 *a = data + 0x4000, was[832];
    c->r[RBX] = DATA + 0x4000;
    interp_avx = 0, c->cr4 |= 1 << 18, c->xcr0 = 7;
    cpuid(1, 0);
    T("hidden when off: CPUID", !(c->r[RCX] >> 26 & 7));
    cpuid(13, 0);
    T("hidden when off: leaf 13", !c->r[RAX] && !c->r[RBX]);
    c->r[RBX] = DATA + 0x4000;
    T("hidden when off: #UD", xs(SAVE, 7) == V_UD && xs(RSTOR, 7) == V_UD && xs(OPT, 7) == V_UD && xgetbv(0) == V_UD && xsetbv(1) == V_UD);
    interp_avx = 1, c->cr4 &= ~(1ull << 18), c->xcr0 = 1;
    cpuid(1, 0);
    T("OSXSAVE off", (c->r[RCX] >> 26 & 7) == 1);
    c->r[RBX] = DATA + 0x4000;
    T("#UD without OSXSAVE", xs(SAVE, 7) == V_UD && xs(RSTOR, 7) == V_UD && xs(OPT, 7) == V_UD && xgetbv(0) == V_UD && xsetbv(1) == V_UD);
    interp_avx = 2;
    cpuid(1, 0);
    T("everything in leaf 1", (c->r[RCX] >> 28 & 3) == 3 && c->r[RCX] >> 12 & 1);
    cpuid(7, 0);
    T("AVX2 in leaf 7", c->r[RBX] >> 5 & 1);
    cpuid32(1, (u32)CODE);
    T("32-bit code sees XSAVE only", (c->r[RCX] >> 26 & 7) == 1 && !(c->r[RCX] >> 29 & 1) && !(c->r[RCX] >> 12 & 1));
    cpuid32(7, (u32)CODE);
    T("32-bit code sees no AVX2", !(c->r[RBX] >> 5 & 1));
    u64 efer = c->efer;
    c->efer &= ~0x400ull, c->cr0 &= ~(1ull << 31); // no paging: CODE is at 4 MiB
    cpuid32(1, 0x400000);
    T("a 32-bit system sees no XSAVE", !(c->r[RCX] >> 26 & 7));
    cpuid32(13, 0x400000);
    T("a 32-bit system sees no leaf 13", !c->r[RAX] && !c->r[RBX]);
    c->efer = efer, c->cr0 |= 1ull << 31;
    interp_avx = 1;
    cpuid(7, 0);
    T("AVX2 hidden", !(c->r[RBX] >> 5 & 1));
    c->cr4 |= 1 << 18;
    cpuid(1, 0);
    T("OSXSAVE on, AVX hidden", (c->r[RCX] >> 26 & 7) == 3);
    static const u64 no[] = {0, 2, 4, 5, 6, 8, 15, 1ull << 32 | 7};
    for (int k = 0; k < 8; k++) T("XSETBV refuses", xsetbv(no[k]) == V_GP && c->xcr0 == 1);
    for (int k = 1; k < 8; k = k * 2 + 1) {
        T("XSETBV", xsetbv(k) == -1 && xgetbv(0) == -1 && c->r[RAX] == (u64)k && !c->r[RDX]);
        cpuid(13, 0);
        T("leaf 13", c->r[RAX] == 7 && c->r[RBX] == (k == 7 ? 832 : 576) && c->r[RCX] == 832 && !c->r[RDX]);
    }
    cpuid(13, 1);
    T("leaf 13.1", c->r[RAX] == 1 && !c->r[RBX]);
    cpuid(13, 2);
    T("leaf 13.2", c->r[RAX] == 256 && c->r[RBX] == 576 && !c->r[RCX]);
    T("XGETBV of 1", xgetbv(1) == V_GP);
    c->r[RBX] = DATA + 0x4000;
    T("no prefixes", run((u8[]){0x66, 0x0f, 0xae, 0x23}, 4) == V_UD && run((u8[]){0xf3, 0x0f, 0xae, 0x2b}, 4) == V_UD && run((u8[]){0xf2, 0x0f, 0xae, 0x33}, 4) == V_UD &&
      run((u8[]){0xf0, 0x0f, 0xae, 0x23}, 4) == V_UD && run((u8[]){0x66, 0x0f, 1, 0xd0}, 4) == V_UD && run((u8[]){0xf0, 0x0f, 1, 0xd0}, 4) == V_UD);
    T("the fences are still there", run((u8[]){0x0f, 0xae, 0xe8}, 3) == -1 && run((u8[]){0x0f, 0xae, 0xf0}, 3) == -1);
    c->cr0 |= 8;
    same("#NM with CR0.TS", V_NM, SAVE, 7), same("#NM with CR0.TS", V_NM, RSTOR, 7);
    c->cr0 &= ~8ull;

    /* only the parts that are asked for change, and XSTATE_BV keeps the others' bits */
    fill(1), c->mxcsr = 0x3f80;
    memset(a, 0xcc, 1024), memset(a + 512, 0, 64), a[512] = 3;
    memcpy(was, a, 832);
    for (int g = SAVE; g <= OPT; g += 2) {
        T("saves YMM only", xs(g, 4) == -1 && a[512] == 7 && !memcmp(a, was, 24) && !memcmp(a + 32, was + 32, 480) && !memcmp(a + 576, c->yh, 256) && *(u32 *)(a + 24) == 0x3f80 && a[832] == 0xcc);
        memcpy(a, was, 832);
    }
    T("leaves the end of the FXSAVE area", xs(SAVE, 7) == -1 && !memcmp(a + 416, was + 416, 96));
    /* registers at zero are in their first state, but MXCSR is still saved and loaded */
    memset(c->x, 0, 256), memset(c->yh, 0, 256), c->mxcsr = 0x7f80;
    memset(a, 0xcc, 512), memset(a + 512, 0, 64), memset(a + 576, 0xcc, 256);
    a[512] = 7;
    T("XSAVE marks zeros as unused", xs(SAVE, 4) == -1 && a[512] == 3 && !a[576]);
    memset(a + 576, 0xcc, 256), a[512] = 0, *(u32 *)(a + 24) = 0x1234;
    T("x87 alone leaves MXCSR", xs(SAVE, 1) == -1 && *(u32 *)(a + 24) == 0x1234);
    a[512] = 0;
    T("XSAVEOPT leaves zeros out", xs(OPT, 4) == -1 && !a[512] && a[160] == 0xcc && a[576] == 0xcc && *(u32 *)(a + 24) == 0x7f80);
    T("MXCSR counts as SSE state", xs(OPT, 6) == -1 && a[512] == 2 && !a[160] && a[576] == 0xcc);
    a[512] = 0;
    fill(1), c->mxcsr = 0x1f80;
    T("XRSTOR clears what is not there", xs(RSTOR, 6) == -1 && c->mxcsr == 0x7f80 && !c->x[3].q[0] && !c->yh[3].q[1]);
    /* MXCSR belongs to SSE and AVX, not to x87 */
    fill(1), c->mxcsr = 0x1f80, *(u32 *)(a + 24) = ~0u;
    T("x87 alone ignores MXCSR", xs(RSTOR, 1) == -1 && c->mxcsr == 0x1f80 && c->x[3].b[0] == 4);
    a[512] = 1, *(u16 *)a = 0x27f, *(u16 *)(a + 2) = 0, a[4] = 0;
    T("x87 alone, from memory", xs(RSTOR, 1) == -1 && c->mxcsr == 0x1f80 && c->fcw == 0x27f);
    a[512] = 0;
    T("x87 alone, reset", xs(RSTOR, 1) == -1 && c->mxcsr == 0x1f80 && c->fcw == 0x37f);
    same("a bad MXCSR", V_GP, RSTOR, 4);
    *(u32 *)(a + 24) = 0x3f80;
    T("YMM alone loads MXCSR", xs(RSTOR, 4) == -1 && c->mxcsr == 0x3f80 && c->x[3].b[0] == 4 && !c->yh[3].q[0]);
    c->mxcsr = 0x1f80;
    /* the header */
    fill(1);
    a[520] = 1, same("XCOMP_BV", V_GP, RSTOR, 7), a[520] = 0;
    a[528] = 1, same("reserved header bytes", V_GP, RSTOR, 7), a[528] = 0;
    a[512] = 8, same("an unknown component", V_GP, RSTOR, 7), a[512] = 4;
    c->xcr0 = 3, same("a component that is off", V_GP, RSTOR, 3), c->xcr0 = 7, a[512] = 7;
    c->r[RBX] += 32, same("alignment", V_GP, SAVE, 7), same("alignment", V_GP, RSTOR, 7), c->r[RBX] -= 32;
    c->r[RBX] = 1ull << 63, same("not canonical", V_GP, SAVE, 7), same("not canonical", V_GP, RSTOR, 7);
    c->r[RBX] = -64ull, same("past the top", V_GP, SAVE, 7), same("past the top", V_GP, RSTOR, 7);
    /* the second page is missing: the data window ends at 2 MiB */
    u8 *e = data + 0x200000 - 576;
    c->r[RBX] = DATA + 0x200000 - 576;
    memset(e, 0, 576), e[512] = 7, *(u32 *)(e + 24) = 0x1f80;
    memcpy(was, e, 576);
    same("a fault in the middle of XRSTOR", V_PF, RSTOR, 7);
    T("CR2", c->cr2 == DATA + 0x200000);
    same("a fault in the middle of XSAVE", V_PF, SAVE, 7);
    T("CR2", c->cr2 == DATA + 0x200000);
    T("which stores nothing", !memcmp(e, was, 576));
    T("no fault without YMM", xs(SAVE, 3) == -1 && xs(RSTOR, 3) == -1);
    /* CPL 3 */
    c->tr.base = DATA + 0xa000, c->tr.limit = 103, *(u64 *)(data + 0xa004) = DATA + 0xc000;
    c->cpl = 3, c->seg[1].sel = 0x33, c->seg[2].sel = 0x2b, mmu_set_cpl(c);
    T("XGETBV at CPL 3", xgetbv(0) == -1 && c->r[RAX] == 7);
    c->r[RBX] = DATA + 0x4000;
    T("XSAVE at CPL 3", xs(SAVE, 7) == -1);
    T("XSETBV at CPL 3", xsetbv(3) == V_GP && c->xcr0 == 7 && !c->cpl);
}
static void mode32(void) {
    u8 *a = data + 0x4000;
    Xmm x[16], y[16];
    fill(1), memcpy(x, c->x, 256), memcpy(y, c->yh, 256);
    memset(a, 0xcc, 832), memset(a + 512, 0, 64);
    c->r[RBX] = 0x80004000, c->mode = 4, c->seg[1].attr = 0xc09b;
    c->seg[1].limit = c->seg[2].limit = c->seg[3].limit = ~0u, c->seg[3].attr = 0xc093;
#define R32(...) (memset(code, 0x90, 16), memcpy(code, (u8[]){__VA_ARGS__}, sizeof(u8[]){__VA_ARGS__}), c->rip = 0x90000000, c->nexc = 0, c->r[RAX] = 7, c->r[RDX] = 0, interp_step(c), !c->nexc)
    c->fip = 0x123489abcdefull, c->fdp = 0x5678fedcba98ull;
    T("32-bit XSAVE", R32(0x0f, 0xae, 0x23) && a[160 + 127] == 8 && a[160 + 128] == 0xcc && a[576 + 127] == 0x48 && a[576 + 128] == 0xcc);
    T("32-bit XSAVE pointers", *(u64 *)(a + 8) == 0x89abcdef && *(u64 *)(a + 16) == 0xfedcba98);
    *(u32 *)(a + 12) = *(u32 *)(a + 20) = 0xa5a5abcd;
    memset(c->x, 0, 128), memset(c->yh, 0, 128);
    T("32-bit XRSTOR", R32(0x0f, 0xae, 0x2b) && !memcmp(x, c->x, 256) && !memcmp(y, c->yh, 256));
    T("32-bit XRSTOR pointers", c->fip == 0x89abcdef && c->fdp == 0xfedcba98);
    T("32-bit VZEROUPPER", R32(0xc5, 0xf8, 0x77) && !c->yh[7].q[0] && !memcmp(y + 8, c->yh + 8, 128) && !memcmp(x, c->x, 256));
    T("32-bit VZEROALL", R32(0xc5, 0xfc, 0x77) && !c->x[7].q[0] && !memcmp(x + 8, c->x + 8, 128));
}
int main(void) {
    c = mmap(0, 192 << 20, 3, MAP_ANON | MAP_PRIVATE, -1, 0);
    c->ram = mmap(0, 32 << 20, 3, MAP_ANON | MAP_PRIVATE, -1, 0);
    c->ramsize = 32 << 20, c->eng_ipa = 1ull << 39;
    u64 *pt = (u64 *)c->ram;
    pt[0] = 0x1007, pt[512 + 8] = pt[512] = 0x2007, pt[1024] = 0x200087, pt[1024 + 128] = 0x400087; // DATA and CODE, 2 MiB each
    pt[512 + 2] = 0x2007; // the same at 2 GiB, for 32-bit code
    data = c->ram + 0x200000, code = c->ram + 0x400000;
    cpu_reset(c), c->cr0 |= CR0_PG;
    u64 *gdt = (u64 *)(data + 0x9000), *idt = (u64 *)(data + 0x8000);
    gdt[1] = 0x00af9b000000ffffull, gdt[2] = 0x00cf93000000ffffull;
    for (u64 k = 0, h; k < 32; k++)
        h = CODE + 0x100 + k * 16, idt[k * 2] = (h & 0xffff) | 8 << 16 | 0x8e00ull << 32 | (h >> 16 & 0xffff) << 48, idt[k * 2 + 1] = h >> 32;
    c->gdt.base = DATA + 0x9000, c->gdt.limit = 23, c->idt.base = DATA + 0x8000, c->idt.limit = 511;
    c->r[RSP] = DATA + 0xc000;
    T("XCR0 after a reset", c->xcr0 == 1);
    interp_avx = 1, c->cr4 |= 1 << 18, c->xcr0 = 7;
    u64 h = 0;
    u8 *in = data + 0x4000, *out = data + 0x4400, *end = data + 0x4800;
    for (int n = 0; n < CASES; n++) {
        u32 m1, m2;
        make(in, out, &m1, &m2);
        memset(end, 0, 832);
        c->r[RBX] = DATA + 0x4000, bad += xs(RSTOR, 7) != -1;
        c->r[RBX] += 0x400, bad += xs(SAVE, m1) != -1, bad += xs(RSTOR, m2) != -1;
        c->r[RBX] += 0x400, bad += xs(SAVE, 7) != -1;
        h = area(area(h, out, m1 & 1 && in[512] & 1), end, 0);
    }
    if (h != ROSETTA) printf("FAIL XSAVE: digest 0x%llxull, not Rosetta's\n", h), bad++;
    rules();
    c->mode = 8;
    pointers();
    mode32();
    printf("XSAVE: %d random cases against Rosetta's recorded digest, and the rules: %d failures\n", CASES, bad);
    return bad != 0;
}
#endif
