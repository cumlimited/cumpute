// SPDX-License-Identifier: GPL-3.0-only
// The code that runs inside the VM beside the translated code, at EL1: entry, exit, exception vectors, and the string
// and dispatch helpers. SP always holds the CPU structure. The whole __vmrt section (with vmfault.c's handler) is
// copied into the engine, so everything here is position-independent.
#define R 0x000
#define X 0x080
#define HREGS 0x180
#define RIP 0x200
#define NZCV_ 0x208
#define PFV 0x210
#define EXIT 0x220
#define HOSTPC 0x230
#define CTX 0x238
#define RSPS 0x240
#define TTB 0x250
#define NTLBI 0x260
#define ELR 0x268
#define STACKVA 0x298
#define TLBI_ 0x2a0
#define IRQ 0x280
#define DF_ 0x284
#define SFL 0x3a0
#define CPL 0x3a4
#define INTWAIT 0x3a8
#define SCMODE 0x3ac
#define KGS 0x3b0
#define LSTAR 0x3b8
#define SFMASK 0x3c0
#define SCSEL 0x3c8
#define SRSEL 0x3cc
#define CTX0 0x3d0
#define CTX3 0x3d8
#define CSSEL 0x3fc
#define SSSEL 0x40c
#define SSATTR 0x40e
#define RELINK 0x440
#define FSB 0x288
#define GSB 0x290
#define EX_LINK 1
#define EX_INTERP 3
// Exits are BRK: macOS answers an HVC itself when X0 happens to look like an SMCCC function number.
#define EX_MISS 2
#define EX_IRQ 4
#define EX_FAULT 5
#define EX_SAVE 6
        .section __TEXT,__vmrt,regular,pure_instructions
        .globl _vm_start, _vm_end_asm, _vm_enter, _vm_exit, _vm_save, _vm_resume, _vm_jump, _vm_ret_miss, _vm_dead
        .globl _vm_cr3, _vm_link, _vm_invlpg, _vm_rdmsr, _vm_wrmsr, _vm_in4, _vm_far
        .globl _vm_fxs, _vm_xss, _vm_check, _vm_pushf, _vm_popf, _vm_popf3, _vm_sysret, _vm_iret, _vm_stale
        .globl _vm_movs1, _vm_movs2, _vm_movs4, _vm_movs8, _vm_stos1, _vm_stos2, _vm_stos4, _vm_stos8
        .p2align 12
_vm_start: // VBAR_EL1
        .rept 4
        .p2align 7
        brk #0x10
        .endr
        .p2align 7
        b sync          // CPL 0's code, at EL1: synchronous
        .rept 3
        .p2align 7
        brk #0x11
        .endr
        .p2align 7
        b sync0         // CPL 3's, at EL0
        .rept 7
        .p2align 7
        brk #0x12
        .endr
        .p2align 7

.macro SAVE_SIMD
        stp q0, q1, [sp, #X]
        stp q2, q3, [sp, #X+0x20]
        stp q4, q5, [sp, #X+0x40]
        stp q6, q7, [sp, #X+0x60]
        stp q8, q9, [sp, #X+0x80]
        stp q10, q11, [sp, #X+0xa0]
        stp q12, q13, [sp, #X+0xc0]
        stp q14, q15, [sp, #X+0xe0]
.endm
.macro LOAD_SIMD        // no LDP: slow on the M1, see MOVS
        ldr q0, [sp, #X+0x0]
        ldr q1, [sp, #X+0x10]
        ldr q2, [sp, #X+0x20]
        ldr q3, [sp, #X+0x30]
        ldr q4, [sp, #X+0x40]
        ldr q5, [sp, #X+0x50]
        ldr q6, [sp, #X+0x60]
        ldr q7, [sp, #X+0x70]
        ldr q8, [sp, #X+0x80]
        ldr q9, [sp, #X+0x90]
        ldr q10, [sp, #X+0xa0]
        ldr q11, [sp, #X+0xb0]
        ldr q12, [sp, #X+0xc0]
        ldr q13, [sp, #X+0xd0]
        ldr q14, [sp, #X+0xe0]
        ldr q15, [sp, #X+0xf0]
.endm
.macro SAVE_GPR
        stp x0, x1, [sp, #R]
        stp x2, x3, [sp, #R+0x10]
        stp x4, x5, [sp, #R+0x20]
        stp x6, x7, [sp, #R+0x30]
        stp x8, x9, [sp, #R+0x40]
        stp x10, x11, [sp, #R+0x50]
        stp x12, x13, [sp, #R+0x60]
        stp x14, x15, [sp, #R+0x70]
.endm
.macro LOAD_GPR
        ldp x0, x1, [sp, #R]
        ldp x2, x3, [sp, #R+0x10]
        ldp x4, x5, [sp, #R+0x20]
        ldp x6, x7, [sp, #R+0x30]
        ldp x8, x9, [sp, #R+0x40]
        ldp x10, x11, [sp, #R+0x50]
        ldp x12, x13, [sp, #R+0x60]
        ldp x14, x15, [sp, #R+0x70]
.endm
.macro SAVE_HIGH
        stp x16, x17, [sp, #HREGS]
        stp x18, x19, [sp, #HREGS+0x10]
        stp x20, x21, [sp, #HREGS+0x20]
        stp x22, x23, [sp, #HREGS+0x30]
        stp x24, x25, [sp, #HREGS+0x40]
        stp x26, x27, [sp, #HREGS+0x50]
        stp x28, x29, [sp, #HREGS+0x60]
        str x30, [sp, #HREGS+0x70]
.endm
.macro LOAD_HIGH
        ldp x16, x17, [sp, #HREGS]
        ldp x18, x19, [sp, #HREGS+0x10]
        ldp x20, x21, [sp, #HREGS+0x20]
        ldp x22, x23, [sp, #HREGS+0x30]
        ldp x24, x25, [sp, #HREGS+0x40]
        ldp x26, x27, [sp, #HREGS+0x50]
        ldp x28, x29, [sp, #HREGS+0x60]
        ldr x30, [sp, #HREGS+0x70]
.endm
.macro TTBRS // the tables and the TLB invalidations the host asks for
        ldr x16, [sp, #TTB]
        mrs x17, ttbr0_el1
        cmp x16, x17
        b.eq .Lsame\@ // the same tables: no context synchronization needed
        msr ttbr0_el1, x16 // TTBR1 never changes
        isb
.Lsame\@: ldr x16, [sp, #NTLBI]
        cbz x16, 3f
        str xzr, [sp, #NTLBI]
        dsb nshst
        cmn x16, #1
        b.eq 2f
        add x17, sp, #TLBI_
1:      ldr x18, [x17], #8
        tlbi vaae1, x18
        subs x16, x16, #1
        b.ne 1b
        b 4f
2:      tlbi vmalle1
4:      dsb nsh
        isb
3:
.endm

_vm_enter:
        TTBRS
        LOAD_SIMD
        adr x16, masks
        ldr q30, [x16]
        ldr q31, [x16, #16]
        LOAD_GPR
        ldr x17, [sp, #HOSTPC]
        ldr x25, [sp, #CTX]
        ldr x16, [sp, #RIP]
        ldr x18, [sp, #NZCV_]
        ldr x26, [sp, #PFV]
        ldr x27, [sp, #PFV+8]
        ldr x29, [sp, #RSPS]
        ldr x28, [sp, #RSPS+8]
        ldr w19, [sp, #CPL]
        cbnz w19, 1f
        msr nzcv, x18
        br x17
1:      and x24, x16, #~0xfff
        orr x18, x18, #0x3c0
        msr spsr_el1, x18
        msr elr_el1, x17
        eret
        .p2align 4
masks:  .long 0, 1, 2, 3
        .byte 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128

// x16: the guest's RIP, x17: the reason
_vm_exit:
        SAVE_GPR
        SAVE_SIMD
        mrs x18, nzcv
        str x16, [sp, #RIP]
        str x18, [sp, #RIP+8]
        str x26, [sp, #PFV]
        str x27, [sp, #PFV+8]
        str x17, [sp, #EXIT]
        str x29, [sp, #RSPS]
        brk #0

// Every register as it is, for the host: after a stage-2 fault it cannot finish on its own.
_vm_save:
        SAVE_GPR
        SAVE_HIGH
        SAVE_SIMD
        mrs x18, nzcv
        str x18, [sp, #HREGS+0x78]
        mov x17, #EX_SAVE
        str x17, [sp, #EXIT]
        brk #0

// The guest's RFLAGS in x19, from NZCV in x20. Scratch: x17.
.macro GETFL
        ubfx x19, x20, #30, #2
        lsl x19, x19, #6
        ubfx x17, x20, #29, #1
        eor x17, x17, #1
        orr x19, x19, x17
        ubfx x17, x20, #28, #1
        orr x19, x19, x17, lsl #11
        eor w17, w26, w26, lsr #4
        eor w17, w17, w17, lsr #2
        eor w17, w17, w17, lsr #1
        mvn w17, w17
        and x17, x17, #1
        orr x19, x19, x17, lsl #2
        eor w17, w26, w27
        and x17, x17, #16
        orr x19, x19, x17
        ldr w17, [sp, #SFL]
        orr x19, x19, x17
        ldr w17, [sp, #DF_]
        orr x19, x19, x17, lsl #10
        orr x19, x19, #2
.endm
// From RFLAGS in x19: everything but NZCV, whose value goes to x17. Scratch: x19, x20.
.macro SETFL
        ubfx x26, x19, #2, #1
        eor x26, x26, #1
        and x17, x19, #16
        eor x27, x26, x17
        ubfx x20, x19, #10, #1
        str w20, [sp, #DF_]
        ubfx x17, x19, #6, #2
        lsl x17, x17, #30
        mvn x20, x19
        and x20, x20, #1
        orr x17, x17, x20, lsl #29
        ubfx x20, x19, #11, #1
        orr x17, x17, x20, lsl #28
        mov w20, #0x3200
        movk w20, #0x24, lsl #16
        and w19, w19, w20
        str w19, [sp, #SFL]
.endm
// Branches to \slow if RFLAGS \r need the host: TF, NT, VM, or an interrupt that waits for IF. Scratch: x17, x19.
.macro CHKFL r, slow
        mov w17, #0x4100
        movk w17, #2, lsl #16
        and w17, w17, \r
        cbnz w17, \slow
        ldr w17, [sp, #INTWAIT]
        ldr w19, [sp, #IRQ]
        orr w17, w17, w19
        and w17, w17, \r, lsr #9
        cbnz w17, \slow
.endm
.macro SELS at // CS and SS from a pair of selectors
        ldr w19, [sp, #\at]
        strh w19, [sp, #CSSEL]
        lsr w19, w19, #16
        strh w19, [sp, #SSSEL]
.endm

sync0:  str x16, [sp, #HREGS]
        mrs x16, esr_el1
        lsr x16, x16, #26
        sub x16, x16, #0x15
        cbz x16, 1f
        ldr x16, [sp, #HREGS]
        b sync
// SYSCALL: SVC with the address of the next instruction in x16; sc_mode is not 0.
1:      mrs x16, esr_el1
        ubfx x16, x16, #0, #16
        cmp x16, #2
        b.eq lsl0
        cmp x16, #5
        b.eq svc_fxs
        cmp x16, #1
        b.eq svc_miss
        cbnz x16, svc_bad
        ldr x16, [sp, #HREGS]
        mrs x20, spsr_el1
        GETFL
        mov x11, x19
        mov x1, x16
        ldr w17, [sp, #SFL]
        ldr x19, [sp, #SFMASK]
        bic w17, w17, w19
        str w17, [sp, #SFL]
        str wzr, [sp, #DF_]
        SELS SCSEL
        str wzr, [sp, #CPL]
        ldr x25, [sp, #CTX0]
        str x25, [sp, #CTX]
        ldr x16, [sp, #LSTAR]
        ldr w17, [sp, #SCMODE]
        tbnz w17, #1, 2f
        mov w26, #1
        mov w27, #1
        mov w20, #0x20000000
2:      msr nzcv, x20
        b _vm_jump

svc_fxs:
        ldr x16, [sp, #HREGS]
        bl _vm_fxs
        eret
svc_miss:
        ldr x16, [sp, #HREGS]
        b miss0
svc_bad:
        ldr x16, [sp, #HREGS]
        b sync

// SYSRET to 64-bit code; x16: its own address.
_vm_sysret:
        ldr w17, [sp, #SCMODE]
        cbz w17, slow
        CHKFL w11, slow
        lsr x17, x1, #47
        cbnz x17, slow
        mov x19, x11
        SETFL
        mov x16, x1
        SELS SRSEL
// To CPL 3 at x16, with the new NZCV in x17.
        mov w19, #0xc0f3
        strh w19, [sp, #SSATTR]
user:   and x24, x16, #~0xfff
        mov w19, #3
        str w19, [sp, #CPL]
        ldr x25, [sp, #CTX3]
        str x25, [sp, #CTX]
        orr x17, x17, #0x3c0
        msr spsr_el1, x17
        eor x17, x16, x25
        eor x19, x17, x17, lsr #17     // JC_IX
        and x19, x19, #0x1ffff
        add x19, x28, x19, lsl #4
        ldp x20, x21, [x19]
        eor x20, x20, x17
        cbnz x20, 1f
        msr elr_el1, x21
        eret
1:      mov x17, #0
        b miss0
slow:   mov x17, #EX_INTERP
        b _vm_exit

// IRETQ between the kernel's and the user's 64-bit segments; x16: its own address. Called with BL, for a fault here.
_vm_iret:
        ldp x20, x21, [x4]
        ldp x22, x23, [x4, #16]
        ldr x24, [x4, #32]
        mov w17, #0x4100
        movk w17, #2, lsl #16
        and w17, w17, w22
        cbnz w17, slow
        ldr w17, [sp, #SFL]
        tbnz w17, #14, slow
        asr x17, x20, #47
        add x17, x17, #1
        lsr x17, x17, #1
        cbnz x17, slow
        mov x19, x16
        mrs x17, nzcv
        str x17, [sp, #NZCV_]
        SAVE_GPR
        mov x0, sp
        uxth w1, w21
        mov w2, #1
        uxth w3, w24
        mov x24, sp
        ldr x17, [sp, #STACKVA]
        mov sp, x17
        bl _vm_seg_c
        mov sp, x24
        mov w17, w0
        LOAD_GPR
        mov x16, x19
        ldr x19, [sp, #NZCV_]
        msr nzcv, x19
        cbz w17, slow
        mov x16, x20
        mov x19, x22
        SETFL
        mov x4, x23
        tbz w22, #9, 2f
        ldr w19, [sp, #INTWAIT]
        ldr w20, [sp, #IRQ]
        orr w19, w19, w20
        cbz w19, 2f
        str w19, [sp, #IRQ]
        and w21, w21, #3
        str w21, [sp, #CPL]
        msr nzcv, x17
        mov x17, #EX_IRQ
        b _vm_exit
2:      tbnz w21, #0, user
        msr nzcv, x17
        b _vm_jump

// SVC #2 lets LSL read a supervisor GDT from EL0.
lsl0:   ldr x16, [sp, #HREGS]
        mov w17, #6
        bl _vm_seg
        eret
        .globl _vm_seg
_vm_seg:
        mrs x20, nzcv
        mov x21, x30
        mov x22, sp
        SAVE_GPR
        mov x0, sp
        mov w1, w16
        mov w2, w17
        mov w3, #0
        ldr x17, [sp, #STACKVA]
        mov sp, x17
        bl _vm_seg_c
        mov sp, x22
        mov w17, w0
        lsr x16, x0, #32
        LOAD_GPR
        msr nzcv, x20
        br x21

// q16, q17: strings, w16: immediate. vmfault.c is compiled with general registers only.
        .globl _vm_pcmpistri
_vm_pcmpistri:
        SAVE_GPR
        mov x21, x30
        mov x22, sp
        ldr x17, [sp, #STACKVA]
        sub x0, x17, #32
        stp q16, q17, [x0]
        mov w1, w16
        mov sp, x0
        bl _vm_pcmpistri_c
        mov sp, x22
        mov w16, w0
        LOAD_GPR
        msr nzcv, x16
        and w1, w16, #0xff
        br x21

// x16: operand / cond, x17: desc, x18: rip, x19: ea (preserved). Returns x16: val/cmp, x17: status (0 = bail).
        .globl _vm_x87
_vm_x87:
        mrs x20, nzcv
        mov x21, x30
        mov x22, sp
        SAVE_GPR
        mov x0, sp
        mov x1, x16
        mov x2, x17
        mov x3, x18
        mov x4, x19
        ldr x17, [sp, #STACKVA]
        mov sp, x17
        bl _vm_x87_c
        mov sp, x22
        mov x16, x0
        mov x17, x1
        LOAD_GPR
        msr nzcv, x20
        br x21

_vm_pushf:
        mrs x20, nzcv
        GETFL
        str x19, [x4, #-8]!
        ret
// POPFQ at CPL 0. x17 = 1: nothing done, the interpreter must do it.
_vm_popf:
        ldr x18, [x4]
        CHKFL w18, 1f
        mov x19, x18
        SETFL
        msr nzcv, x17
        add x4, x4, #8
        mov x17, #0
        ret
1:      mov x17, #1
        ret
// POPFQ at CPL 3, as the interpreter keeps it: IOPL stays, and IF stays unless IOPL is 3. TF set, or a waiting
// interrupt with IF set after it, goes to the interpreter. x17 = 1: nothing done.
_vm_popf3:
        ldr x18, [x4]
        tbnz w18, #8, 1f
        ldr w19, [sp, #SFL]
        and w20, w19, #0x3000
        cmp w20, #0x3000
        csel w20, w18, w19, eq
        tbz w20, #9, 2f
        ldr w20, [sp, #INTWAIT]
        ldr w19, [sp, #IRQ]
        orr w20, w20, w19
        cbnz w20, 1f
2:      ldr w21, [sp, #SFL]
        mov x19, x18
        SETFL
        mov w20, #0x4100
        movk w20, #0x24, lsl #16
        and w20, w20, w18
        and w19, w21, #0x3000
        orr w20, w20, w19
        cmp w19, #0x3000
        csel w19, w18, w21, eq
        and w19, w19, #0x200
        orr w20, w20, w19
        str w20, [sp, #SFL]
        msr nzcv, x17
        add x4, x4, #8
        mov x17, #0
        ret
1:      mov x17, #1
        ret

.macro STATE f // x16: address. x17: operation in bits 2:0 (0 loads), REX.W in bit 3. Returns x17 = 0 for host fallback.
        mrs x20, nzcv
        mov x21, x30
        mov x22, sp
        and x23, x17, #7                 // reload SIMD after a restore in either format
        SAVE_GPR
        SAVE_SIMD
        ldr x18, [sp, #STACKVA]
        mov x0, sp
        mov x1, x16
        mov x2, x17
        mov sp, x18
        bl \f
        mov sp, x22
        mov x17, x0
        LOAD_GPR
        cbnz x23, 1f
        LOAD_SIMD
1:      msr nzcv, x20
        br x21
.endm
_vm_fxs: // FXRSTOR, FXSAVE
        STATE _vm_fx
_vm_xss: // XRSTOR; 4: XSAVE, 6: XSAVEOPT
        STATE _vm_xs

// INVLPG of the address in x16, RDMSR, WRMSR and IN EAX, DX, for CPL 0. Flags stay. x17: 0 if the host has to do it.
_vm_invlpg:
        mrs x20, nzcv
        mov x21, x30
        mov x22, sp
        SAVE_GPR
        ldr x18, [sp, #STACKVA]
        mov x0, sp
        mov x1, x16
        mov sp, x18
        bl _vm_invlpg_c
        mov sp, x22
        mov x19, x0
        cmp x19, #2
        b.ne 5f
        TTBRS
        ldr x25, [sp, #CTX]
        ldr x29, [sp, #RSPS]
5:      LOAD_GPR
        mov x17, x19
        msr nzcv, x20
        br x21
// MOV CR3, x16, for CPL 0. x17: 0 if the host has to do it.
_vm_cr3:
        mrs x20, nzcv
        mov x21, x30
        mov x22, sp
        SAVE_GPR
        ldr x18, [sp, #STACKVA]
        mov x0, sp
        mov x1, x16
        mov sp, x18
        bl _vm_cr3_c
        mov sp, x22
        mov x19, x0
        cbz x19, 5f
        TTBRS
        ldr x25, [sp, #CTX]
        ldr x29, [sp, #RSPS]
5:      LOAD_GPR
        mov x17, x19
        msr nzcv, x20
        br x21
.macro MSRADR // x18: where the MSR in ECX lives, or to 9f
        mov w17, #0x100
        movk w17, #0xc000, lsl #16
        sub w17, w1, w17
        add x18, sp, #FSB
        cbz w17, 1f
        add x18, sp, #GSB
        sub w17, w17, #1
        cbz w17, 1f
        add x18, sp, #KGS
        sub w17, w17, #1
        cbnz w17, 9f
1:
.endm
_vm_rdmsr:
        MSRADR
        ldr x17, [x18]
        mov w0, w17
        lsr x2, x17, #32
        mov x17, #1
        ret
_vm_wrmsr:
        MSRADR
        mov w16, w0
        orr x16, x16, x2, lsl #32
        asr x17, x16, #47
        add x17, x17, #1
        lsr x17, x17, #1
        cbnz x17, 9f
        str x16, [x18]
        mov x17, #1
        ret
9:      mov x17, #0
        ret
_vm_in4: // the power management timer: 3579545 Hz from the counter's 24 MHz
        and w17, w2, #0xffff
        sub w17, w17, #0x608
        cbnz w17, 9b
        isb
        mrs x16, cntvct_el0
        ldr x17, [sp, #0x450]          // CPU.pm_offset
        add x16, x16, x17
        mov x17, #0x3e00                // 4800000
        movk x17, #0x49, lsl #16
        mov x18, #0xec85                // 715909
        movk x18, #0xa, lsl #16
        udiv x19, x16, x17
        msub x16, x19, x17, x16
        mul x16, x16, x18
        udiv x16, x16, x17
        madd x16, x19, x18, x16
        and w0, w16, #0xffffff
        mov x17, #1
        ret

// Are the x18 bytes at x16 and x17 the same? x17: 0 if so.
_vm_check:
        sub x18, x18, #8
        tbnz x18, #63, 2f
1:      ldr x19, [x16], #8
        ldr x20, [x17], #8
        eor x19, x19, x20
        cbnz x19, 9f
        sub x18, x18, #8
        tbz x18, #63, 1b
        ldr x19, [x16, x18]
        ldr x20, [x17, x18]
        eor x17, x19, x20
        ret
2:      add x18, x18, #8
3:      ldrb w19, [x16], #1
        ldrb w20, [x17], #1
        eor x19, x19, x20
        cbnz x19, 9f
        sub x18, x18, #1
        cbnz x18, 3b
        mov x17, #0
        ret
9:      mov x17, #1
        ret

// A link's context check failed: x16 the target, x17 the link's number. Mostly through the jump cache.
_vm_stale:
        ldr w18, [sp, #RELINK]
        cbz w18, 1f
        sub w18, w18, #1
        str w18, [sp, #RELINK]
        b _vm_jump
1:      b _vm_link

sync:   SAVE_GPR
        SAVE_HIGH
        mrs x0, elr_el1
        mrs x1, esr_el1
        mrs x2, far_el1
        mrs x3, spsr_el1
        str x0, [sp, #ELR]
        str x1, [sp, #ELR+8]
        str x2, [sp, #ELR+0x10]
        str x3, [sp, #HREGS+0x78]
        mov x19, sp
        ldr x4, [sp, #STACKVA]
        mov x0, sp
        mov sp, x4
        bl _vm_fault
        mov sp, x19
        cmp w0, #2
        b.eq 2f
        cbnz w0, 1f
        LOAD_HIGH
        LOAD_GPR
        eret
// A guest #PF was delivered in the VM: enter its handler at the target block, at EL1, with the recovered flags.
2:      ldr x17, [sp, #ELR]
        msr elr_el1, x17
        ldr x17, [sp, #NZCV_]
        orr x17, x17, #0x3c0
        mov w19, #5
        orr x17, x17, x19
        msr spsr_el1, x17
        LOAD_HIGH
        LOAD_GPR
        ldr x25, [sp, #CTX]
        ldr x26, [sp, #PFV]
        ldr x27, [sp, #PFV+8]
        ldr x29, [sp, #RSPS]
        ldr x28, [sp, #RSPS+8]
        isb // the handler's block may be new
        eret
1:      SAVE_SIMD
        mov x17, #EX_FAULT
        str x17, [sp, #EXIT]
        brk #0

// Back to the place of the fault (ELR, SPSR), after the host changed the tables.
_vm_resume:
        TTBRS
        ldr x16, [sp, #ELR]
        msr elr_el1, x16
        ldr x16, [sp, #HREGS+0x78]
        msr spsr_el1, x16
        LOAD_SIMD
        LOAD_HIGH
        LOAD_GPR
        eret

.macro MISS // x17: 0, or a link's exit code. Then x17: the block for x16 or the link, or 0. Keeps x20; x23: x17 as it was
        SAVE_GPR
        mov x23, x17
        mov x21, x16
        mov x22, sp
        ldr x17, [sp, #STACKVA]
        mov x2, x23
        mov x0, sp
        mov x1, x16
        mov sp, x17
        bl _vm_miss
        mov sp, x22
        mov x17, x0
        mov x16, x21
        LOAD_GPR
.endm
// A link was used for the first time: x17 its number.
_vm_link:
        lsl x17, x17, #8
        orr x17, x17, #EX_LINK          // its exit code
        tbz x25, #48, 2f
        svc #1                          // CPL 3: goes on at miss0, at EL1
2:      mrs x20, nzcv
        MISS
        msr nzcv, x20
        cbz x17, 3f
        isb // the block may be new: nothing this core fetched before counts
        br x17
3:      mov x17, x23
        b _vm_exit

// A link whose block is out of a branch's reach (vm_miss sends its stub here): through the jump cache. x17: its number;
// CPL 3's stubs have the target in x16, the kernel's do not.
_vm_far:
        tbnz x25, #48, _vm_jump
        mov x19, #0x5f000000            // SHV + S_LNK
        movk x19, #0x8008, lsl #32
        add x17, x19, x17, lsl #5       // 32 bytes each
        ldr x16, [x17]                  // Link.target
        b _vm_jump

// A return whose address is not on top of the shadow stack: drop one entry (never the last), then as any jump.
_vm_ret_miss:
        ubfx x17, x29, #4, #12
        eor x17, x17, #0xfff
        cbz x17, _vm_jump
        add x29, x29, #16
// Jump to the guest address in x16 through the jump cache. Flags stay.
_vm_jump:
        eor x17, x16, x25
        tbz x16, #63, 1f
        tbnz x25, #48, 1f
        mov x17, x16            // CPL 0 in the upper half: the same in every address space
1:      eor x19, x17, x17, lsr #17     // JC_IX
        and x19, x19, #0x1ffff
        add x19, x28, x19, lsl #4
        ldp x20, x21, [x19]
        eor x20, x20, x17
        cbnz x20, 1f
        br x21
1:      mov x17, #0
        tbz x25, #48, 2f
        svc #1                  // CPL 3: goes on at miss0, at EL1
2:      mrs x20, nzcv
        MISS
        msr nzcv, x20
        cbz x17, _vm_dead
        isb // as in _vm_link
        br x17
_vm_dead: // All jump cache hits carry the guest target in x16, even if the block has since died.
        mov x17, #EX_MISS
        b _vm_exit
miss0:  and x24, x16, #~0xfff
        mrs x20, spsr_el1
        MISS
        cbz x17, 3f
        msr elr_el1, x17
        isb // as in _vm_link: on an M3 Max, ERET does not do it
        eret
3:      msr nzcv, x20
        mov x17, x23
        cbnz x17, _vm_exit
        mov x17, #EX_MISS
        b _vm_exit

// w16: 0 once, 1 REPE, 2 REPNE. Both loads precede any change to guest state.
        .globl _vm_cmps1, _vm_cmps2, _vm_cmps4, _vm_cmps8, _vm_scas1, _vm_scas2, _vm_scas4, _vm_scas8
.macro CMPS name, sz, ld, a, b, res, shift
\name:
        cbz w16, 1f
        cbz x1, 4f
1:      mov x19, #\sz
        ldr w17, [sp, #DF_]
        cbz w17, 2f
        neg x19, x19
2:      \ld \a, [x6]
        \ld \b, [x7]
        eor w27, w20, w21
.if \shift
        lsl w20, w20, #\shift
        subs w26, w20, w21, lsl #\shift
        lsr w26, w26, #\shift
.else
        subs \res, \a, \b
.endif
        add x6, x6, x19
        add x7, x7, x19
        cbz w16, 4f
        sub x1, x1, #1
        cbz x1, 4f
        tbnz w16, #1, 3f
        b.eq 2b
        ret
3:      b.ne 2b
4:      ret
.endm
        CMPS _vm_cmps1, 1, ldrb, w20, w21, w26, 24
        CMPS _vm_cmps2, 2, ldrh, w20, w21, w26, 16
        CMPS _vm_cmps4, 4, ldr, w20, w21, w26, 0
        CMPS _vm_cmps8, 8, ldr, x20, x21, x26, 0

// w16: 0 once, 1 REPE, 2 REPNE. The load precedes any change to guest state.
.macro SCAS name, sz, shift
\name:
        cbz w16, 1f
        cbz x1, 4f
1:      mov x19, #\sz
        ldr w17, [sp, #DF_]
        cbz w17, 2f
        neg x19, x19
2:
.if \sz == 1
        ldrb w21, [x7]
        uxtb w20, w0
.elseif \sz == 2
        ldrh w21, [x7]
        uxth w20, w0
.elseif \sz == 4
        ldr w21, [x7]
        mov w20, w0
.else
        ldr x21, [x7]
        mov x20, x0
.endif
        eor w27, w20, w21
.if \sz < 4
        lsl w20, w20, #\shift
        subs w26, w20, w21, lsl #\shift
        lsr w26, w26, #\shift
.elseif \sz == 4
        subs w26, w20, w21
.else
        subs x26, x20, x21
.endif
        add x7, x7, x19
        cbz w16, 4f
        sub x1, x1, #1
        cbz x1, 4f
        tbnz w16, #1, 3f
        b.eq 2b
        ret
3:      b.ne 2b
4:      ret
.endm
        SCAS _vm_scas1, 1, 24
        SCAS _vm_scas2, 2, 16
        SCAS _vm_scas4, 4, 0
        SCAS _vm_scas8, 8, 0

// REP MOVS and REP STOS, DF = 0. Called with BL from translated code. RCX, RSI, RDI are right at every possible
// fault; no flag changes. After a guest #PF a block starts again, so its stores must not have changed what it loads:
// ranges less than 64 bytes apart go 16 bytes at a time, or by elements. No LDP of Q registers: with x86 memory order it
// is about 14 times slower than LDR on the M1 (bench/copy.c: 5 against 76 GB/s), and no faster on the M4.
.macro MOVS name, sz, lg, reg, ld, st
\name:
        sub x16, x7, x6
        lsr x16, x16, #6
        cbz x16, 3f                     // the destination starts inside the next 64 bytes: the order matters
        sub x16, x6, x7
        lsr x16, x16, #6
        cbz x16, 2f                     // the source does
1:      lsr x16, x1, #(6 - \lg)
        cbz x16, 2f
        ldr q16, [x6, #0]
        str q16, [x7, #0]
        ldr q16, [x6, #16]
        str q16, [x7, #16]
        ldr q16, [x6, #32]
        str q16, [x7, #32]
        ldr q16, [x6, #48]
        str q16, [x7, #48]
        add x6, x6, #64
        add x7, x7, #64
        sub x1, x1, #(64 >> \lg)
        b 1b
2:      lsr x16, x1, #(4 - \lg)
        cbz x16, 3f
        ldr q16, [x6]
        str q16, [x7]
        add x6, x6, #16
        add x7, x7, #16
        sub x1, x1, #(16 >> \lg)
        b 2b
3:      cbz x1, 4f
        \ld \reg, [x6]
        \st \reg, [x7]
        add x6, x6, #\sz
        add x7, x7, #\sz
        sub x1, x1, #1
        b 3b
4:      ret
.endm
        MOVS _vm_movs1, 1, 0, w16, ldrb, strb
        MOVS _vm_movs2, 2, 1, w16, ldrh, strh
        MOVS _vm_movs4, 4, 2, w16, ldr, str
        MOVS _vm_movs8, 8, 3, x16, ldr, str
.macro STOS name, sz, lg, reg, dupt, st
\name:
        dup v16.\dupt, \reg
1:      lsr x16, x1, #(6 - \lg)
        cbz x16, 2f
        stp q16, q16, [x7]
        stp q16, q16, [x7, #32]
        add x7, x7, #64
        sub x1, x1, #(64 >> \lg)
        b 1b
2:      lsr x16, x1, #(4 - \lg)
        cbz x16, 3f
        str q16, [x7]
        add x7, x7, #16
        sub x1, x1, #(16 >> \lg)
        b 2b
3:      cbz x1, 4f
        \st \reg, [x7], #\sz
        sub x1, x1, #1
        b 3b
4:      ret
.endm
        STOS _vm_stos1, 1, 0, w0, 16b, strb
        STOS _vm_stos2, 2, 1, w0, 8h, strh
        STOS _vm_stos4, 4, 2, w0, 4s, str
        STOS _vm_stos8, 8, 3, x0, 2d, str
_vm_end_asm:
