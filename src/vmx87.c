// SPDX-License-Identifier: GPL-3.0-only
// In-VM x87 arithmetic: shares the integer implementation in fpu.h so results match the interpreter bit-for-bit.
// Freestanding, general registers only; lives in __TEXT,__vmrt alongside vm.S and vmfault.c.
#include "cpu.h"
#define VM_X87
#define F_FN static __attribute__((section("__TEXT,__vmrt,regular,pure_instructions")))
#define memcpy __builtin_memcpy
#include "fpu.h"

typedef struct { u64 val, st; } X87Ret;

// desc: o (0..2) | g (3..5) | r (6..8) | mem (9).
// Returns st == 0 to bail to the interpreter with CPU untouched.
// For memory stores: val is the value to store, CPU is untouched, and st carries
// (1ull << 32) | new_fsw | (new_ftw << 16) for the caller to commit after the store succeeds.
__attribute__((section("__TEXT,__vmrt,regular,pure_instructions"), used))
X87Ret vm_x87_c(CPU *c, u64 val, u64 desc, u64 rip, u64 ea) {
    if (c->cr0 & 12)
        return (X87Ret){0, 0};
    int o = desc & 7, g = desc >> 3 & 7, r = desc >> 6 & 7, mem = desc >> 9 & 1;
    int actions = f_actions(o, g, r, mem);
    if (actions & F_WAIT && c->fsw & FES)
        return (X87Ret){0, 0};

    if (mem) {
        if ((o & 1) == 0) { // D8/DA/DC/DE: arithmetic with m32/m64/int32/int16
            c->fip = rip, c->fdp = ea;
            int n = o == 0 || o == 2 ? 4 : o == 4 ? 8 : 2;
            F80 v = o & 2 ? f_fromi(n == 2 ? (s16)val : (s32)val) : (F80){0, 0};
            F80 t = f_get(c, 0);
            if (!(o & 2)) {
                v = f_frome(c, n, &val);
                u64 frac = val & (n == 4 ? 0x7fffffull : (1ull << 52) - 1);
                u64 quiet = n == 4 ? 1ull << 22 : 1ull << 51;
                if ((v.se & 0x7fff) == 0x7fff && frac && !(frac & quiet))
                    v.m &= ~(1ull << 62);
            }
            if (g == 2 || g == 3) {
                f_setcc(c, f_cmp(c, t, v, 0));
                if (g == 3)
                    f_pop(c);
            } else
                f_put(c, 0, f_arith(c, g, t, v));
            f_es(c);
            return (X87Ret){0, 1};
        }
        if (g == 0) { // FLD m32/m64; FILD m32/m16
            c->fip = rip, c->fdp = ea;
            int n = o == 1 || o == 3 ? 4 : o == 5 ? 8 : 2;
            c->fsw &= ~FC1;
            f_push(c, o & 2 ? f_fromi(n == 2 ? (s16)val : (s32)val) : f_frome(c, n, &val));
            f_es(c);
            return (X87Ret){0, 1};
        }
        if (o == 7 && g == 5) { // FILD m64
            c->fip = rip, c->fdp = ea;
            c->fsw &= ~FC1;
            f_push(c, f_fromi((s64)val));
            f_es(c);
            return (X87Ret){0, 1};
        }
        if (g == 4 || g == 5 || g == 6 || (o == 1 && g == 1) || (g == 7 && o != 7))
            return (X87Ret){0, 0};
        // Memory store: compute value and next fsw/ftw without mutating CPU in case the store faults.
        u16 orig_sw = c->fsw;
        u8 orig_tw = c->ftw;
        F80 v = f_get(c, 0);
        u64 out;
        if (o == 7 && g == 7)
            out = (u64)f_toi(c, v, 64, 0);
        else if (o == 5 && g == 1)
            out = (u64)f_toi(c, v, 64, 1);
        else if (o & 2)
            out = (u64)f_toi(c, v, o == 3 ? 32 : 16, g == 1);
        else
            out = f_tof(c, v, o == 1 ? 4 : 8);
        if (g != 2)
            f_pop(c);
        f_es(c);
        u64 st = (1ull << 32) | c->fsw | ((u64)c->ftw << 16);
        c->fsw = orig_sw, c->ftw = orig_tw;
        return (X87Ret){out, st};
    }

    if (actions & F_IP)
        c->fip = rip;
    if (actions & F_DP)
        c->fdp = 0;

    switch (o) {
    case 0:
    case 4:
    case 6: {
        if (o == 6 && g == 3 && r != 1)
            return (X87Ret){0, 0};
        F80 x = f_get(c, 0), y = f_get(c, o == 6 && g == 3 ? 1 : r);
        if (g == 2 || g == 3) {
            f_setcc(c, f_cmp(c, x, y, 0));
            if (g == 3)
                f_pop(c);
            if (o == 6)
                f_pop(c);
            break;
        }
        f_put(c, o == 0 ? 0 : r, f_arith(c, g, x, y));
        if (o == 6)
            f_pop(c);
        break;
    }
    case 1:
        c->fsw &= ~FC1;
        switch (g) {
        case 0: f_push(c, f_get(c, r)); break;
        case 1: {
            F80 x = f_get(c, 0), y = f_get(c, r);
            f_put(c, 0, y), f_put(c, r, x);
            break;
        }
        case 2:
            if (r)
                return (X87Ret){0, 0};
            return (X87Ret){0, 1};
        case 4:
            if (r == 0 || r == 1) {
                F80 v = f_get(c, 0);
                if (!f_empty(c, 0))
                    v.se = r ? v.se & 0x7fff : v.se ^ 0x8000;
                f_put(c, 0, v);
            } else if (r == 4)
                f_setcc(c, f_cmp(c, f_get(c, 0), (F80){0, 0}, 0));
            else if (r == 5) {
                F80 v = ST(0);
                int e = v.se & 0x7fff, k;
                if (f_empty(c, 0))
                    k = FC3 | FC0;
                else if (e == 0x7fff)
                    k = !(v.m >> 63) ? 0 : v.m << 1 ? FC0 : FC2 | FC0;
                else if (!e)
                    k = v.m ? FC3 | FC2 : FC3;
                else
                    k = v.m >> 63 ? FC2 : 0;
                c->fsw = (c->fsw & ~(FC0 | FC1 | FC2 | FC3)) | k | (v.se >> 15 ? FC1 : 0);
            } else
                return (X87Ret){0, 0};
            break;
        case 5: {
            F80 v;
            int up = 0;
            switch (r) {
            case 0: v = (F80){0x8000000000000000ull, 0x3fff}; break;
            case 1: v = (F80){0xd49a784bcd1b8afeull, 0x4000}; break;
            case 2: v = (F80){0xb8aa3b295c17f0bcull, 0x3fff}; up = 1; break;
            case 3: v = (F80){0xc90fdaa22168c235ull, 0x4000}; up = 1; break;
            case 4: v = (F80){0x9a209a84fbcff799ull, 0x3ffd}; up = 1; break;
            case 5: v = (F80){0xb17217f7d1cf79acull, 0x3ffe}; up = 1; break;
            case 6: v = (F80){0, 0}; break;
            default: return (X87Ret){0, 0};
            }
            int rc = c->fcw >> 10 & 3;
            if (r && r < 6) {
                if (up && (rc == 1 || rc == 3))
                    v.m--;
                if (!up && rc == 2)
                    v.m++;
            }
            f_push(c, v);
            break;
        }
        case 6:
            if (r == 6 || r == 7) {
                c->fsw = (c->fsw & ~0x3800) | ((TOP + (r == 7 ? 1 : -1)) & 7) << 11;
                break;
            }
            if (r == 4) {
                F80 x = f_get(c, 0);
                Fx u = f_un(c, x);
                if (u.k == 1) {
                    f_put(c, 0, f_fromi(u.e - 16383));
                    f_push(c, (F80){u.m, u.s << 15 | 16383});
                } else if (!u.k) {
                    c->fsw |= FZE;
                    f_put(c, 0, (F80){1ull << 63, 0xffff});
                    f_push(c, x);
                } else if (u.k == 2) {
                    f_put(c, 0, (F80){1ull << 63, 0x7fff});
                    f_push(c, x);
                } else {
                    x = f_nan(c, x, x, u, u);
                    f_put(c, 0, x);
                    f_push(c, x);
                }
                break;
            }
            if (r == 5) {
                F80 x = f_get(c, 0);
                f_put(c, 0, f_rem(c, x, f_get(c, 1), 1));
                break;
            }
            return (X87Ret){0, 0};
        case 7:
            if (r == 0) {
                F80 x = f_get(c, 0);
                f_put(c, 0, f_rem(c, x, f_get(c, 1), 0));
            } else if (r == 2)
                f_put(c, 0, f_sqrt(c, f_get(c, 0)));
            else if (r == 4)
                f_put(c, 0, f_rndint(c, f_get(c, 0)));
            else if (r == 5) {
                F80 x = f_get(c, 0);
                f_put(c, 0, f_scale(c, x, f_get(c, 1)));
            } else
                return (X87Ret){0, 0};
            break;
        default:
            return (X87Ret){0, 0};
        }
        break;
    case 2:
        if (g == 5 && r == 1) {
            f_setcc(c, f_cmp(c, f_get(c, 0), f_get(c, 1), 1));
            f_pop(c), f_pop(c);
            break;
        }
        /* fall through */
    case 3:
        if (g < 4) {
            F80 v = f_get(c, r);
            F80 x = f_get(c, 0);
            f_put(c, 0, (int)val == (o == 2) || f_empty(c, r) ? v : x);
            break;
        }
        if (o == 2)
            return (X87Ret){0, 0};
        if (g == 4) {
            if (r == 2)
                c->fsw &= 0x7f00;
            else if (r == 3)
                f_init(c);
            else if (r > 4)
                return (X87Ret){0, 0};
            return (X87Ret){0, 1};
        }
        if (g == 5 || g == 6) {
            int cmp = f_cmp(c, f_get(c, 0), f_get(c, r), g == 5);
            c->fsw &= ~FC1;
            f_es(c);
            return (X87Ret){(u64)cmp, 1};
        }
        return (X87Ret){0, 0};
    case 5:
        if (g == 0)
            c->ftw &= ~(1 << ((TOP + r) & 7));
        else if (g == 2 || g == 3) {
            c->fsw &= ~FC1;
            F80 v = f_get(c, 0);
            f_put(c, r, v);
            if (g == 3)
                f_pop(c);
        } else if (g == 4 || g == 5) {
            f_setcc(c, f_cmp(c, f_get(c, 0), f_get(c, r), 1));
            if (g == 5)
                f_pop(c);
        } else
            return (X87Ret){0, 0};
        break;
    case 7:
        if (g == 5 || g == 6) {
            int cmp = f_cmp(c, f_get(c, 0), f_get(c, r), g == 5);
            c->fsw &= ~FC1;
            f_pop(c);
            f_es(c);
            return (X87Ret){(u64)cmp, 1};
        }
        return (X87Ret){0, 0};
    }
    f_es(c);
    return (X87Ret){0, 1};
}
