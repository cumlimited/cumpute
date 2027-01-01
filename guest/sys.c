// SPDX-License-Identifier: GPL-3.0-only
// System-level tests: exceptions, paging, self-modifying code, devices, user mode. Prints one line per test; the JIT,
// the interpreter and QEMU must print the same.
#include "guest.h"
void *memset(void *d, int c, unsigned long n) { void *r = d; __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory"); return r; }
void *memcpy(void *d, const void *s, unsigned long n) { void *r = d; __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n)::"memory"); return r; }

typedef struct { u64 r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rbx, rdx, rcx, rax, vec, err, rip, cs, rfl, rsp, ss; } Frame;
static struct { u64 vec, err, cr2, rip, cs, rsp; int n; } last;
static int (*volatile hook)(Frame *);
static u64 skip_to;
__asm__(".text\n"
        ".macro STUB v, e\n .p2align 4\n .if \\e == 0\n push $0\n .endif\n push $\\v\n jmp common\n .endm\n"
        ".p2align 4\n_stubs:\n"
        " STUB 0,0\n STUB 1,0\n STUB 2,0\n STUB 3,0\n STUB 4,0\n STUB 5,0\n STUB 6,0\n STUB 7,0\n STUB 8,1\n STUB 9,0\n STUB 10,1\n STUB 11,1\n STUB 12,1\n STUB 13,1\n STUB 14,1\n STUB 15,0\n"
        " STUB 16,0\n .p2align 4\n"
        "common: push %rax\n push %rcx\n push %rdx\n push %rbx\n push %rbp\n push %rsi\n push %rdi\n push %r8\n push %r9\n push %r10\n push %r11\n push %r12\n push %r13\n push %r14\n push %r15\n"
        " mov %rsp,%rdi\n mov %rsp,%rbx\n and $-16,%rsp\n call _trap\n mov %rbx,%rsp\n"
        " pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %r11\n pop %r10\n pop %r9\n pop %r8\n pop %rdi\n pop %rsi\n pop %rbp\n pop %rbx\n pop %rdx\n pop %rcx\n pop %rax\n add $16,%rsp\n iretq\n"
        // long probe(u64 kind, u64 a, u64 b): runs a faulting instruction; the handler resumes at 9f
        ".p2align 4\n_enter_user: push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n mov %rsp,_ksp(%rip)\n"
        " push $0x1b\n push %rsi\n push $0x202\n push $0x23\n push %rdi\n iretq\n"
        ".p2align 4\n_sysentry: mov %rsp,_usp(%rip)\n mov _ksp(%rip),%rsp\n mov %rdi,%rax\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n ret\n"
        ".p2align 4\n_count_entry: add $1,%rdi\n sysretq\n");
extern char stubs[], sysentry[], count_entry[];
u64 ksp, usp;
u64 enter_user(void *rip, u64 rsp); // returns what the user code passes to SYSCALL in RDI
void trap(Frame *f) {
    last.vec = f->vec, last.err = f->err, last.cr2 = rdcr2(), last.rip = f->rip, last.cs = f->cs, last.rsp = f->rsp, last.n++;
    if (hook && hook(f))
        return;
    if (skip_to) {
        f->rip = skip_to;
        skip_to = 0;
        return;
    }
    if (f->vec == 3)
        return;
    puts_("UNEXPECTED trap "), dec(f->vec), puts_(" err "), hex(f->err), puts_(" rip "), hex(f->rip), puts_(" cr2 "), hex(last.cr2), putch('\n');
    quit(1);
}
#define EXPECT(asm_text, ...) ({ last.vec = 99; __asm__ volatile("lea 9f(%%rip),%%rax\n mov %%rax,%0\n" asm_text "\n9:" : "=m"(skip_to) : __VA_ARGS__ : "rax", "rcx", "rdx", "memory", "cc"); last.vec; })

static u64 gdt[8] __attribute__((aligned(16)));
static struct { u16 o0, sel; u8 ist, type; u16 o1; u32 o2, z; } idt[32] __attribute__((aligned(16)));
static struct __attribute__((packed)) { u32 z; u64 rsp[3], z1, ist[7], z2; u16 z3, iomap; } tss;
static struct __attribute__((packed)) { u16 l; u64 b; } ptr;
static u8 stack0[16384] __attribute__((aligned(16)));
static u64 tabs[64][512] __attribute__((aligned(4096)));
static int ntab;
static u8 pg[16][4096] __attribute__((aligned(4096)));
static u64 *newtab(void) { return memset(tabs[ntab++], 0, 4096); }
static u64 *pte(u64 cr3, u64 va, int make) {
    u64 *t = (u64 *)(cr3 & ~4095ull);
    for (int l = 3; l; l--) {
        u64 *e = t + (va >> (12 + 9 * l) & 511);
        if (!(*e & 1)) {
            if (!make) return 0;
            *e = (u64)newtab() | 7;
        }
        t = (u64 *)(*e & 0x000ffffffffff000);
    }
    return t + (va >> 12 & 511);
}
static void map(u64 va, void *pa, u64 fl) { *pte(rdcr3(), va, 1) = (u64)pa | fl; }
static int nfail, ntest;
static void result(const char *name, int ok, u64 v) {
    puts_(ok ? "ok   " : "FAIL "), puts_(name), puts_("  "), hex(v), putch('\n');
    ntest++, nfail += !ok;
}
static void pending_ie(void) {
    // Divide zero by zero while masked, then unmask IE. The next waiting instruction must fault.
    u16 cw = 0x37e;
    __asm__ volatile("fninit\n fldz\n fldz\n fdivp\n fldcw %0" ::"m"(cw) : "st", "st(1)");
}
static void check_fp(u8 *in, u8 *out, u64 cr0) {
    u32 env[7] = {0x37f, 0, 0xffff};
    int before = last.n;
    pending_ie();
    u64 cw = EXPECT("fldcw (%1)", "r"(env));
    pending_ie();
    u64 load = EXPECT("fldenv (%1)", "r"(env));
    pending_ie();
    u64 nop = EXPECT("fnop", "i"(0));
    u64 wait = EXPECT("fwait", "i"(0));
    skip_to = 0;
    __asm__ volatile("fnclex\n fwait\n fninit");
    result("pending #MF on FLDCW, FLDENV, FNOP, FWAIT", cw == 16 && load == 16 && nop == 16 && wait == 16 && last.n == before + 4,
           cw << 24 | load << 16 | nop << 8 | wait);

    for (int bit = 4; bit <= 8; bit *= 2) {
        __asm__ volatile("mov %0,%%cr0" ::"r"(cr0 | bit) : "memory");
        u64 save = EXPECT("fxsave (%1)", "r"(out));
        u64 restore = EXPECT("fxrstor (%1)", "r"(in));
        __asm__ volatile("mov %0,%%cr0" ::"r"(cr0) : "memory");
        skip_to = 0;
        result(bit == 4 ? "FXSAVE, FXRSTOR with EM" : "FXSAVE, FXRSTOR with TS", save == 7 && restore == 7, save << 8 | restore);
    }

    // A bad MXCSR must not load even the earlier fields in the image.
    *(u32 *)(in + 24) = 0x11f80;
    __asm__ volatile("fninit\n fld1\n pxor %%xmm3,%%xmm3" ::: "st", "xmm3");
    u64 v = EXPECT("fxrstor (%1)", "r"(in));
    skip_to = 0;
    __asm__ volatile("fxsave (%0)\n fninit" ::"r"(out) : "memory");
    result("FXRSTOR reserved MXCSR bit", v == 13 && !last.err && out[4] == 0x80 && (*(u16 *)(out + 2) >> 11 & 7) == 7 &&
           *(u32 *)(out + 24) == 0x1f80 && !*(u64 *)(out + 208), v);

    u64 ip = 0x123489abcdefull, dp = 0x5678fedcba98ull;
    *(u32 *)(in + 24) = 0x1f80, *(u64 *)(in + 8) = ip, *(u64 *)(in + 16) = dp;
    memset(out, 0x5a, 1024);
    __asm__ volatile("fxrstor64 (%0)\n movups %%xmm3,992(%1)\n fxsave64 (%1)\n"
                     "fxsave 512(%1)\n fxrstor 512(%1)\n fxsave64 512(%1)\n fninit"
                     ::"r"(in), "r"(out) : "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                     "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
    int good = *(u64 *)(out + 8) == ip && *(u64 *)(out + 16) == dp && *(u64 *)(out + 520) == (u32)ip &&
               *(u64 *)(out + 528) == (u32)dp && *(u64 *)(out + 992) == *(u64 *)(in + 208);
    for (int i = 416; i < 512; i++) good &= out[i] == 0x5a;
    result("FX pointer widths, SIMD reload and tail", good, *(u64 *)(out + 520));
}
#define VA 0x8000000000ull
#define HVA 0xffffffff90000000ull
static int demand_n;
static int demand(Frame *f) {
    u64 a = rdcr2();
    if (f->vec != 14 || a < VA || a >= VA + 0x1000000 || f->err & 1) return 0;
    map(a & ~4095ull, pg[a >> 12 & 15], 3);
    demand_n++;
    return 1;
}
static int cow(Frame *f) {
    u64 a = rdcr2();
    if (f->vec != 14 || f->err != 3) return 0;
    u64 *e = pte(rdcr3(), a, 0);
    memcpy(pg[9], (void *)(*e & 0x000ffffffffff000), 4096);
    *e = (u64)pg[9] | 3;
    invlpg((void *)a);
    return 1;
}
static __attribute__((noinline)) u64 depth(u64 n) { return n ? depth(n - 1) + (n ^ 1) : 7; }
static Frame at;
static int stackf(Frame *f) { // the page at VA + 0x500000
    if (f->vec != 14 || (rdcr2() & ~4095ull) != VA + 0x500000) return 0;
    at = *f;
    map(VA + 0x500000, pg[4], 3);
    return 1;
}
typedef u64 (*Fn)(u64);
static void emit_fn(u8 *p, u32 k) { // lea k(%rdi),%rax; ret
    p[0] = 0x48, p[1] = 0x8d, p[2] = 0x87, p[7] = 0xc3;
    *(u32 *)(p + 3) = k;
}

void start(void) {
    __asm__ volatile("mov %0,%%rsp\n jmp _kmain" ::"r"(stack0 + sizeof stack0 - 8));
}
void kmain(void) {
    u64 b = (u64)&tss;
    gdt[1] = 0x00af9b000000ffff, gdt[2] = 0x00cf93000000ffff, gdt[3] = 0x00cff3000000ffff, gdt[4] = 0x00affb000000ffff;
    gdt[6] = (sizeof tss - 1) | (b & 0xffffff) << 16 | 0x89ull << 40 | (b >> 24 & 0xff) << 56, gdt[7] = b >> 32;
    static u8 rsp0[8192] __attribute__((aligned(16)));
    tss.rsp[0] = (u64)rsp0 + sizeof rsp0;
    tss.iomap = sizeof tss;
    ptr.l = sizeof gdt - 1, ptr.b = (u64)gdt;
    __asm__ volatile("lgdt %0\n push $8\n lea 1f(%%rip),%%rax\n push %%rax\n lretq\n1: mov $16,%%eax\n mov %%eax,%%ss\n mov %%eax,%%ds\n mov %%eax,%%es\n mov $0x30,%%eax\n ltr %%ax" ::"m"(ptr) : "rax");
    for (int i = 0; i <= 16; i++) {
        u64 a = (u64)stubs + i * 16;
        idt[i].o0 = a, idt[i].o1 = a >> 16, idt[i].o2 = a >> 32, idt[i].sel = 8, idt[i].type = i == 3 ? 0xee : 0x8e;
    }
    ptr.l = sizeof idt - 1, ptr.b = (u64)idt;
    __asm__ volatile("lidt %0" ::"m"(ptr));

    /* exceptions */
    __asm__ volatile("int3");
    result("int3", last.vec == 3 && last.n == 1, last.vec);
    u64 v = EXPECT("xor %%edx,%%edx\n xor %%ecx,%%ecx\n mov $5,%%eax\n div %%ecx", "i"(0));
    result("divide by zero", v == 0, v);
    v = EXPECT("mov $2,%%edx\n xor %%eax,%%eax\n mov $2,%%ecx\n div %%ecx", "i"(0));
    result("divide overflow", v == 0, v);
    v = EXPECT("movabs $0x8000000000000000,%%rax\n cqo\n mov $-1,%%rcx\n idiv %%rcx", "i"(0));
    result("idiv overflow", v == 0, v);
    v = EXPECT("ud2", "i"(0));
    result("ud2", v == 6, v);
    v = EXPECT("movabs $0x900000000000,%%rax\n mov (%%rax),%%rax", "i"(0));
    result("non-canonical load", v == 13 && last.err == 0, v);
    v = EXPECT("mov %1,%%rcx\n mov %%rcx,(%2)", "r"((u64)5), "r"(VA));
    result("store to an unmapped page", v == 14 && last.err == 2 && last.cr2 == VA, last.err << 48 | last.cr2);
    v = EXPECT("mov 4(%1),%%rcx", "r"(VA));
    result("load from an unmapped page", v == 14 && last.err == 0 && last.cr2 == VA + 4, last.err << 48 | last.cr2);

    /* demand paging, with the faulting instruction in the middle of a loop */
    hook = demand;
    u64 s = 0;
    for (int i = 0; i < 64; i++) *(volatile u64 *)(VA + i * 4096 + i * 8) = i * 3 + 1;
    for (int i = 0; i < 64; i++) s += *(volatile u64 *)(VA + i * 4096 + i * 8);
    result("demand paging", demand_n == 64, s);
    *(volatile u64 *)(VA + 0x100000 - 4 + 0x1000) = 0x1122334455667788; // two pages at once
    result("store across two new pages", demand_n == 66 && *(volatile u64 *)(VA + 0x100ffc) == 0x1122334455667788, *(volatile u32 *)(VA + 0x101000));
    memset((void *)(VA + 0x200010), 0x5a, 0x7000);
    result("rep stos over new pages", demand_n == 74 && *(volatile u8 *)(VA + 0x20700f) == 0x5a, demand_n);
    hook = 0;

    /* a fault in the middle of a row of pops or pushes sees the stack pointer of that very instruction */
    u64 r1, r2, r3, r4;
    *pte(rdcr3(), VA + 0x500000, 1) = 0;
    map(VA + 0x4ff000, pg[5], 3);
    for (int i = 0; i < 4; i++) ((u64 *)(i < 2 ? pg[5] + 4080 : pg[4] - 16))[i] = 100 + i;
    hook = stackf;
    __asm__ volatile("mov %%rsp,%%r8\n mov %4,%%rsp\n pop %0\n pop %1\n pop %2\n pop %3\n mov %%r8,%%rsp" : "=&a"(r1), "=&c"(r2), "=&d"(r3), "=&b"(r4) : "S"(VA + 0x4ffff0) : "r8", "memory");
    result("fault in a row of pops", at.rsp == VA + 0x500000 && r1 == 100 && r2 == 101 && r3 == 102 && r4 == 103, at.rsp);
    *pte(rdcr3(), VA + 0x500000, 0) = 0;
    invlpg((void *)(VA + 0x500000));
    map(VA + 0x501000, pg[5], 3);
    static u8 ist[4096] __attribute__((aligned(16)));
    tss.ist[0] = (u64)ist + sizeof ist, idt[14].ist = 1;
    __asm__ volatile("mov %%rsp,%%r8\n mov %0,%%rsp\n push %1\n push %2\n push $77\n push %1\n mov %%r8,%%rsp" :: "S"(VA + 0x501010), "a"(11ull), "c"(22ull) : "r8", "memory");
    idt[14].ist = 0;
    hook = 0;
    u64 *q = (u64 *)(VA + 0x501010);
    result("fault in a row of pushes", at.rsp == VA + 0x501000 && q[-1] == 11 && q[-2] == 22 && q[-3] == 77 && q[-4] == 11, at.rsp);

    /* accessed and dirty */
    map(VA + 0x300000, pg[1], 3);
    u64 *e = pte(rdcr3(), VA + 0x300000, 0), e0 = *e;
    (void)*(volatile u64 *)(VA + 0x300000);
    u64 e1 = *(volatile u64 *)e;
    *(volatile u64 *)(VA + 0x300008) = 1;
    u64 e2 = *(volatile u64 *)e;
    result("accessed and dirty bits", !(e0 & 0x60) && (e1 & 0x60) == 0x20 && (e2 & 0x60) == 0x60, (e1 & 0x60) << 8 | (e2 & 0x60));

    /* a page moves to other memory */
    *(u64 *)pg[2] = 222, *(u64 *)pg[3] = 333;
    map(VA + 0x301000, pg[2], 3);
    s = *(volatile u64 *)(VA + 0x301000);
    map(VA + 0x301000, pg[3], 3);
    invlpg((void *)(VA + 0x301000));
    s = s * 1000 + *(volatile u64 *)(VA + 0x301000);
    result("remap and invlpg", s == 222333, s);

    /* write protection */
    map(VA + 0x302000, pg[3], 1);
    s = *(volatile u64 *)(VA + 0x302000);
    v = EXPECT("movq $1,(%1)", "r"(VA + 0x302000));
    result("store to a read-only page", v == 14 && last.err == 3, last.err);
    hook = cow;
    *(volatile u64 *)(VA + 0x302000) += 4;
    hook = 0;
    result("copy on write", *(volatile u64 *)(VA + 0x302000) == 337 && *(u64 *)pg[3] == 333, *(u64 *)pg[9]);

    /* a large page: 2 MiB, then split */
    u64 cr3 = rdcr3();
    pte(cr3, VA + 0x40000000, 1);
    u64 *pd = (u64 *)(((u64 *)(((u64 *)cr3)[VA >> 39 & 511] & ~4095ull))[(VA + 0x40000000) >> 30 & 511] & 0x000ffffffffff000);
    u64 old = pd[0];
    pd[0] = 0x2000083;
    wrcr3(cr3);
    *(volatile u64 *)(VA + 0x40000000 + 0x123000) = 77;
    s = *(volatile u64 *)(0x2000000 + 0x123000);
    ((u64 *)(old & ~4095ull))[0x123] = (u64)pg[2] | 3;
    pd[0] = old;
    invlpg((void *)(VA + 0x40123000));
    s = s * 1000 + *(volatile u64 *)(VA + 0x40000000 + 0x123000);
    result("large page, then small", s == 77222, s);
    /* where small pages were before, INVLPG of one address still forgets all of a large page */
    u64 *small = (u64 *)(old & ~4095ull);
    pd[0] = 0x2000083;
    invlpg((void *)(VA + 0x40123000));
    *(volatile u64 *)(VA + 0x40124000) = 44, *(volatile u64 *)(VA + 0x40125000) = 55;
    s = *(volatile u64 *)0x2124000 + *(volatile u64 *)0x2125000;
    small[0x124] = (u64)pg[2] | 3, small[0x125] = (u64)pg[3] | 3;
    pd[0] = old;
    invlpg((void *)(VA + 0x40124000));
    s = s * 1000 + *(volatile u64 *)(VA + 0x40125000);
    result("small pages, then large, then small", s == 99333, s);

    /* self-modifying code */
    u8 *code = pg[4];
    s = 0;
    for (int i = 0; i < 1000; i++) {
        emit_fn(code, i);
        s += ((Fn)code)(i);
    }
    result("code rewritten 1000 times", s == 999000, s);
    static const u8 self[] = {0xc6, 0x05, 1, 0, 0, 0, 9, 0xb8, 1, 0, 0, 0, 0xc3}; // movb $9, next+1; mov $1,%eax; ret
    memcpy(code + 64, self, sizeof self);
    u32 rr = ((u32(*)(void))(code + 64))();
    result("an instruction that patches the next", rr == 9, rr);
    emit_fn(pg[5] + 8, 100), emit_fn(pg[6] + 8, 200);
    map(VA + 0x303000, pg[5], 3);
    s = ((Fn)(VA + 0x303008))(1);
    map(VA + 0x303000, pg[6], 3);
    invlpg((void *)(VA + 0x303000));
    s = s * 1000 + ((Fn)(VA + 0x303008))(1);
    result("code page remapped", s == 101201, s);
    /* the accessed bit goes away between: the page still had code */
    map(VA + 0x306000, pg[5], 3);
    wrcr3(rdcr3());
    s = ((Fn)(VA + 0x306008))(1);
    *pte(rdcr3(), VA + 0x306000, 0) &= ~0x20ull;
    wrcr3(rdcr3());
    map(VA + 0x306000, pg[6], 3);
    invlpg((void *)(VA + 0x306000));
    s = s * 1000 + ((Fn)(VA + 0x306008))(1);
    result("code page not accessed, then remapped", s == 101201, s);
    /* INVLPG of one address forgets all of a large page */
    emit_fn((u8 *)0x2000008, 100), emit_fn((u8 *)0x2001008, 101), emit_fn((u8 *)0x2200008, 200), emit_fn((u8 *)0x2201008, 201);
    pd[1] = 0x2000083;
    wrcr3(rdcr3());
    s = ((Fn)(VA + 0x40200008))(1) + ((Fn)(VA + 0x40201008))(1);
    pd[1] = 0x2200083;
    invlpg((void *)(VA + 0x40200000));
    s = s * 1000 + ((Fn)(VA + 0x40201008))(1);
    result("large page of code remapped", s == 203202, s);
    pd[1] = 0x2000083;
    invlpg((void *)(VA + 0x40355000)); // no code ran there
    s = ((Fn)(VA + 0x40201008))(1);
    result("large page of code remapped, by another address", s == 102, s);
    pd[1] = 0;
    wrcr3(rdcr3());
    map(HVA, pg[5], 0x103);
    s = ((Fn)(HVA + 8))(5);
    result("code at a high address", s == 105, s);
    u8 *x = pg[7];
    emit_fn(x + 4096 - 5, 0x01020304); // across a page boundary
    map(VA + 0x304000, pg[7], 3), map(VA + 0x305000, pg[8], 3);
    s = ((Fn)(VA + 0x304ffb))(1);
    memcpy(pg[10], pg[8], 4096);
    *(u32 *)(pg[10]) = 0x00c30506;
    pg[10][2] = 0xc3;
    map(VA + 0x305000, pg[10], 3);
    invlpg((void *)(VA + 0x305000));
    s = s << 32 | ((Fn)(VA + 0x304ffb))(1);
    result("an instruction across two pages, second remapped", s >> 32 == 0x01020305, s);

    /* two address spaces */
    u64 *p2 = newtab();
    for (int i = 0; i < 512; i++) p2[i] = ((u64 *)cr3)[i];
    p2[VA >> 39 & 511] = 0;
    map(VA + 0x303000, pg[5], 3);
    wrcr3((u64)p2);
    map(VA + 0x303000, pg[6], 3);
    s = 0;
    for (int i = 0; i < 200; i++) {
        wrcr3(i & 1 ? (u64)p2 : cr3);
        s = s * 3 + ((Fn)(VA + 0x303008))(i);
    }
    wrcr3(cr3);
    result("two address spaces", 1, s);

    /* pages of the upper half that are not global, and differ: code and data */
    u64 hcr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(hcr4));
    __asm__ volatile("mov %0,%%cr4" ::"r"(hcr4 | 1 << 7));
#define HV2 0xffffa00000000000ull
    p2[HV2 >> 39 & 511] = 0;
    map(HV2, pg[5], 3), map(HV2 + 0x1000, pg[2], 3);
    wrcr3((u64)p2);
    map(HV2, pg[6], 3), map(HV2 + 0x1000, pg[3], 3);
    map(HVA, pg[5], 0x103);
    *(volatile u64 *)(HV2 + 0x1000) = 1000;
    wrcr3(cr3);
    *(volatile u64 *)(HV2 + 0x1000) = 2000;
    s = 0;
    u64 want = 0;
    for (int i = 0; i < 300; i++) {
        wrcr3(i & 1 ? (u64)p2 : cr3);
        s = s * 3 + ((Fn)(HV2 + 8))(i) + *(volatile u64 *)(HV2 + 0x1000) + ((Fn)(HVA + 8))(i);
        want = want * 3 + (i + (i & 1 ? 200 : 100)) + (i & 1 ? 1000 : 2000) + i + 100;
    }
    wrcr3(cr3);
    result("upper half pages of one address space", s == want, s);

    /* process-context identifiers */
    u32 ca = 1, cb, cc2, cd;
    __asm__ volatile("cpuid" : "+a"(ca), "=b"(cb), "=c"(cc2), "=d"(cd));
    s = want = 0;
    if (cc2 >> 17 & 1) {
        u64 keep = 1ull << 63, k1 = cr3 | 1, k2 = (u64)p2 | 2;
        __asm__ volatile("mov %0,%%cr4" ::"r"(hcr4 | 1 << 7 | 1 << 17));
        wrcr3(k1), wrcr3(k2);
        for (int i = 0; i < 300; i++) {
            wrcr3((i & 1 ? k2 : k1) | keep);
            s = s * 3 + ((Fn)(VA + 0x303008))(i) + ((Fn)(HV2 + 8))(i);
            want = want * 3 + 2 * (i + (i & 1 ? 200 : 100));
        }
        wrcr3(k1 | keep);
        *pte((u64)p2, VA + 0x303000, 0) = (u64)pg[5] | 3; // another space's page: gone after a CR3 write without bit 63
        wrcr3(k2);
        s = s * 3 + ((Fn)(VA + 0x303008))(7), want = want * 3 + 107;
        for (int i = 3; i < 60; i++) // more of them than an implementation keeps
            wrcr3(cr3 | i), s = s * 3 + ((Fn)(VA + 0x303008))(i), want = want * 3 + 100 + i;
        wrcr3(k2 | keep);
        s = s * 3 + ((Fn)(VA + 0x303008))(7), want = want * 3 + 107;
        *pte((u64)p2, VA + 0x303000, 0) = (u64)pg[6] | 3;
        invlpg((void *)(VA + 0x303000));
        s = s * 3 + ((Fn)(VA + 0x303008))(7), want = want * 3 + 207;
        wrcr3(cr3);
        __asm__ volatile("mov %0,%%cr4" ::"r"(hcr4 | 1 << 7));
    }
    result("process-context identifiers", s == want, 0);
    __asm__ volatile("mov %0,%%cr4" ::"r"(hcr4));

    /* every combination of status flags through PUSHFQ, POPFQ and IRETQ */
    s = 0;
    for (u32 k = 0; k < 128; k++) {
        u64 f = 2 | (k & 1) | (k & 2) << 1 | (k & 4) << 2 | (k & 8) << 3 | (k & 16) << 3 | (k & 32) << 6 | (k & 64) << 4, g1, g2, n1, n2;
        __asm__ volatile("push %4\n popfq\n pushfq\n pop %0\n setc %b2\n setp %h2\n pushfq\n pop %1\n cld" : "=&r"(g1), "=&r"(g2), "=&Q"(n1) , "=&r"(n2): "r"(f) : "cc");
        s += g1 != f || g2 != f || (n1 & 1) != (f & 1) || (n1 >> 8 & 1) != (f >> 2 & 1);
        __asm__ volatile("mov %%rsp,%1\n mov %%ss,%%eax\n push %%rax\n push %1\n push %2\n mov %%cs,%%eax\n push %%rax\n lea 1f(%%rip),%%rax\n push %%rax\n iretq\n1: pushfq\n pop %0\n cld"
                         : "=&r"(g1), "=&r"(g2) : "r"(f) : "rax", "cc", "memory");
        s += g1 != f;
    }
    result("flags through PUSHFQ, POPFQ, IRETQ", s == 0, s);

    /* calls */
    static u8 big[2 << 20] __attribute__((aligned(16)));
    u64 d, dn = 50000;
    __asm__ volatile("mov %%rsp,%%rbx\n mov %2,%%rsp\n call *%3\n mov %%rbx,%%rsp" : "=a"(d), "+D"(dn) : "r"(big + sizeof big - 16), "r"((Fn)depth) : "rbx", "rcx", "rdx", "rsi", "r8", "r9", "r10", "r11", "memory");
    result("recursion 50000 deep", d == 7 + 1250025000ull, d);

    /* user mode */
    static const u8 ucode[] = {0x48, 0x8d, 0x7f, 0x05, 0x0f, 0x05};                         // lea 5(%rdi),%rdi; syscall
    static const u8 upriv[] = {0x48, 0xb8, 0, 0, 0, 0, 0x40, 0, 0, 0, 0xf4};                // hlt
    static const u8 uread[] = {0x48, 0x8b, 0x04, 0x25, 0, 0, 0x10, 0, 0x0f, 0x05};          // mov 0x100000,%rax; syscall
    static const u8 uloop[] = {0x31, 0xff, 0x0f, 0x05, 0x81, 0xff, 0xe8, 0x03, 0, 0, 0x75, 0xf6, 0xcc, 0xf4}; // a loop of 1000 syscalls; int3; hlt
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1);
    wrmsr(0xc0000081, 0x0010ull << 48 | 8ull << 32);
    wrmsr(0xc0000082, (u64)sysentry);
    wrmsr(0xc0000084, 0x200);
    map(VA + 0x400000, pg[11], 7), map(VA + 0x401000, pg[12], 7);
    memcpy(pg[11], ucode, sizeof ucode), memcpy(pg[11] + 256, upriv, sizeof upriv), memcpy(pg[11] + 512, uread, sizeof uread), memcpy(pg[11] + 768, uloop, sizeof uloop);
    u64 ur = enter_user((void *)(VA + 0x400000), VA + 0x402000);
    result("user mode and syscall", ur == VA + 0x400005, ur);
    skip_to = VA + 0x400004;
    enter_user((void *)(VA + 0x400100), VA + 0x402000);
    result("hlt in user mode", last.vec == 13 && (last.cs & 3) == 3, last.vec);
    skip_to = VA + 0x400004;
    enter_user((void *)(VA + 0x400200), VA + 0x402000);
    result("user load from a kernel page", last.vec == 14 && last.err == 5 && last.cr2 == 0x100000, last.err);
    /* CR0.WP = 0 lets only the kernel write to a read-only page */
    static const u8 uw[] = {0x48, 0x89, 0x3f, 0x0f, 0x05}; // mov %rdi,(%rdi); syscall
    u8 *t = pg[11] + 1024;
    t[0] = 0x48, t[1] = 0xbf;
    *(u64 *)(t + 2) = VA + 0x405000;
    memcpy(t + 10, uw, sizeof uw);
    map(VA + 0x405000, pg[2], 5);
    u64 c0;
    __asm__ volatile("mov %%cr0,%0" : "=r"(c0));
    __asm__ volatile("mov %0,%%cr0" ::"r"(c0 & ~(1ull << 16)));
    last.vec = 99;
    *(volatile u64 *)(VA + 0x405000) = 5;
    int k0 = last.vec;
    skip_to = VA + 0x400004;
    enter_user((void *)(VA + 0x400400), VA + 0x402000);
    __asm__ volatile("mov %0,%%cr0" ::"r"(c0));
    result("a read-only page with CR0.WP clear", k0 == 99 && last.vec == 14 && last.err == 7 && *(volatile u64 *)(VA + 0x405000) == 5, last.err);
    wrmsr(0xc0000082, (u64)count_entry);
    skip_to = 0;
    int before = last.n;
    hook = 0;
    last.vec = 99;
    /* int3 returns to the HLT, which faults; then leave through the normal entry */
    static u64 save_hook;
    (void)save_hook;
    extern int user_done(Frame *);
    hook = user_done;
    enter_user((void *)(VA + 0x400300), VA + 0x402000);
    hook = 0;
    result("1000 syscalls from user mode", last.n == before + 1 && last.vec == 3, last.n - before);

    { // CMPXCHG16B, compared with the same thing done by hand
        static u64 m16[2] __attribute__((aligned(16)));
        u64 x = 12345, bad = 0, n = 0;
        for (int i = 0; i < 4000; i++) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            u64 lo = x >> 7, hi = x >> 11, a = x >> 60 & 1 ? lo : lo + 1, d = x >> 61 & 1 ? hi : hi ^ 1ull << 40, fi = (x >> 20 & 0x8d5) | 2, f, b = ~x, cc = x * 3;
            m16[0] = lo, m16[1] = hi;
            u64 ra = a, rd = d;
            __asm__ volatile("push %[fi]\n popf\n lock cmpxchg16b %[m]\n pushf\n pop %[f]" : "+a"(ra), "+d"(rd), [m] "+m"(m16), [f] "=&r"(f) : "b"(b), "c"(cc), [fi] "r"(fi) : "cc");
            int eq = a == lo && d == hi;
            n += eq;
            bad += ra != lo || rd != hi || m16[0] != (eq ? b : lo) || m16[1] != (eq ? cc : hi) || (f & 0x8d5) != ((fi & 0x895) | eq << 6);
        }
        result("CMPXCHG16B", !bad && n > 500 && EXPECT("lock cmpxchg16b 8(%1)", "r"(m16)) == 13, n);
        {
            static u8 fa[1024] __attribute__((aligned(16))), fb[1024] __attribute__((aligned(16)));
            for (int i = 0; i < 1024; i++) fa[i] = i * 37 >> 3, fb[i] = 0;
            // TOP starts at 5. Leave physical register 4 empty for FLD1.
            memset(fa, 0, 32), *(u16 *)fa = 0x37f, ((u16 *)fa)[1] = 5 << 11, fa[4] = 0x4a, *(u32 *)(fa + 24) = 0x1f80;
            for (int i = 0; i < 8; i++) memset(fa + 42 + i * 16, 0, 6);
            __asm__ volatile("fxrstor (%0)\n pxor %%xmm3,%%xmm3\n fld1\n fxsave (%1)" ::"r"(fa), "r"(fb) : "xmm3", "memory");
            u64 t = 0;
            for (int i = 0; i < 416; i++) if (i < 6 || i > 31) t = t * 31 + fb[i];
            u16 sw = ((u16 *)fb)[1];
            int good = !*(u64 *)(fb + 208) && fb[160] == fa[160] && fb[415] == fa[415] &&
                       fb[4] == 0x5a && (sw >> 11 & 7) == 4 && !(sw & 0x41); // no stack fault or invalid operation
            result("FXSAVE, FXRSTOR", good && EXPECT("fxsave 8(%1)", "r"(fb)) == 13, t);
            __asm__ volatile("fninit");
            check_fp(fa, fb, c0);
        }
        bad = 0;
        for (u64 i = 0; i < 64; i++) {
            u64 r;
            __asm__ volatile("mov %1,%%cr8\n mov %%cr8,%0" : "=r"(r) : "r"(i & 15));
            bad += r != (i & 15);
        }
        __asm__ volatile("mov %0,%%cr8" ::"r"(0ull));
        result("CR8", !bad && EXPECT("mov %1,%%cr8", "r"(16ull)) == 13, bad);
    }
    /* a device, where there is one */
    if (inl(0x510) == 0x53464d4d) {
        volatile u32 *m = (u32 *)0x30000000ull;
        m[0] = 0x12345678;
        u32 a = m[0], c = ((volatile u16 *)m)[1], z = ((volatile u8 *)m)[3];
        m[4] = 1, m[4] = 2;
        u64 q;
        __asm__ volatile("movups (%1),%%xmm0\n movq %%xmm0,%0\n movups %%xmm0,32(%1)" : "=&r"(q) : "r"(m) : "xmm0");
        memcpy((void *)(m + 64), "a string for the device", 24);
        u64 t = 0;
        for (int i = 0; i < 24; i++) t = t * 31 + ((volatile u8 *)(m + 64))[i];
        result("device", a == 0x12345678 && c == 0x1234 && z == 0x12 && (u32)q == a && m[8] == a && t != 0, t);
    }
    puts_("tests "), dec(ntest), puts_(", failures "), dec(nfail), putch('\n');
    quit(nfail ? 1 : 0);
}
int user_done(Frame *f) {
    if (f->vec != 3) return 0;
    wrmsr(0xc0000082, (u64)sysentry);
    f->rip = VA + 0x400004;
    return 1;
}
