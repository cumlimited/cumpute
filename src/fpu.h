// SPDX-License-Identifier: GPL-3.0-only
// x87 for the interpreter (included by interp.c): 80-bit arithmetic in integers, all rounding and precision modes.
// The transcendental instructions go through the host's double functions: about 53 good bits, not 64.
enum { FIE = 1, FDE = 2, FZE = 4, FOE = 8, FUE = 16, FPE = 32, FSF = 64, FES = 128, FC0 = 256, FC1 = 512, FC2 = 1024, FC3 = 0x4000 };
typedef struct {
    int s, e; // value = m * 2^(e - 16383 - 63), m normalized unless zero
    u64 m;
    int k; // 0 zero, 1 finite, 2 infinity, 3 quiet NaN, 4 signaling NaN, 5 unsupported
} Fx;
#ifndef F_FN
#define F_FN static
#endif
#define F_IND ((F80){0xc000000000000000ull, 0xffff})
F_FN int f_prec(CPU *c) { int p = c->fcw >> 8 & 3; return p == 0 ? 24 : p == 2 ? 53 : 64; }
F_FN int f_normal(F80 a) { return a.m >> 63 && (u32)(a.se & 0x7fff) - 1 < 0x7ffe; }
F_FN Fx f_un(CPU *c, F80 a) {
    Fx r = {a.se >> 15, a.se & 0x7fff, a.m, 1};
    if (r.e == 0x7fff) {
        if (!(a.m >> 63))
            r.k = 5;
        else if (a.m << 1 == 0)
            r.k = 2;
        else
            r.k = a.m >> 62 & 1 ? 3 : 4;
    } else if (!a.m)
        r.k = r.e ? 5 : 0;
    else if (!(a.m >> 63)) {
        if (r.e)
            r.k = 5;
        else {
            c->fsw |= FDE;
            int n = __builtin_clzll(a.m);
            r.m <<= n;
            r.e = 1 - n;
        }
    } else if (!r.e) // pseudo-denormal
        r.e = 1;
    return r;
}
F_FN int f_up(CPU *c, int s, int odd, int half, int rest) { // round the magnitude up?
    switch (c->fcw >> 10 & 3) {
    case 0: return half && (rest || odd);
    case 1: return s && (half || rest);
    case 2: return !s && (half || rest);
    }
    return 0;
}
/* m has its top bit set and a sticky lowest bit; value = m * 2^(e - 16383 - 127). p: significant bits; emin, emax: the
 * biased exponents of the smallest normal and the largest number. Returns the 64-bit significand, *pe its exponent. */
F_FN F80 f_round(CPU *c, int s, int e, u128 m, int p, int emin, int emax, int store) {
    int den = e < emin;
    if (den) {
        int n = emin - e;
        m = n > 127 ? (m != 0) : m >> n | ((m & (((u128)1 << n) - 1)) != 0);
        e = emin;
    }
    int d = 128 - p;
    u128 q = m >> d, f = m & (((u128)1 << d) - 1);
    int half = f >> (d - 1) & 1, rest = (f & (((u128)1 << (d - 1)) - 1)) != 0, up = f_up(c, s, q & 1, half, rest);
    if (f) {
        c->fsw |= FPE;
        if (den)
            c->fsw |= FUE;
    }
    c->fsw = (c->fsw & ~FC1) | (up ? FC1 : 0);
    q += up;
    if (q >> p)
        q >>= 1, e++;
    u64 r = (u64)q << (64 - p);
    if (e > emax) {
        c->fsw |= FOE | FPE;
        int rc = c->fcw >> 10 & 3;
        if (rc == 0 || (rc == 1 && s) || (rc == 2 && !s))
            return (F80){1ull << 63, s << 15 | 0x7fff};
        return (F80){~0ull << (64 - p), s << 15 | emax};
    }
    if (!(r >> 63) && !store)
        e = 0;
    if (!r)
        e = 0;
    return (F80){r, s << 15 | e};
}
F_FN F80 f_near(CPU *c, int s, int e, u128 m) {
    int p = f_prec(c), d = 64 - p;
    u64 q = m >> 64, f = m, rest = 0; // f: what is cut off, from its top bit down
    if (d)
        rest = f != 0, f = q << p, q >>= d;
    rest |= f << 1 != 0;
    u64 up = 0;
    if (f | rest) {
        up = c->fcw >> 10 & 3 ? f_up(c, s, q & 1, f >> 63, rest) : f >> 63 & (rest | q);
        c->fsw |= FPE;
    }
    c->fsw = (c->fsw & ~FC1) | up << 9;
    q = (q << d) + (up << d);
    if (!q)
        q = 1ull << 63, e++;
    return (F80){q, s << 15 | e};
}
F_FN F80 f_pack(CPU *c, int s, int e, u128 m) { // any m; value = m * 2^(e - 16383 - 127)
    if (!m)
        return (F80){0, s << 15};
    int n = m >> 64 ? __builtin_clzll(m >> 64) : 64 + __builtin_clzll(m);
    if ((u32)(e - n - 1) < 0x7ffd) // no overflow or underflow, also after rounding up: f_round's result with less work
        return f_near(c, s, e - n, m << n);
    return f_round(c, s, e - n, m << n, f_prec(c), 1, 0x7ffe, 0);
}
F_FN F80 f_nan(CPU *c, F80 a, F80 b, Fx x, Fx y) { // at least one operand is a NaN or unsupported
    if (x.k == 5 || y.k == 5) {
        c->fsw |= FIE;
        return F_IND;
    }
    if (x.k == 4 || y.k == 4)
        c->fsw |= FIE;
    F80 qa = {a.m | 1ull << 62, a.se}, qb = {b.m | 1ull << 62, b.se};
    if (x.k < 3)
        return qb;
    if (y.k < 3)
        return qa;
    if (x.k == 4 && y.k == 3)
        return qb;
    if (x.k == 3 && y.k == 4)
        return qa;
    return qa.m != qb.m ? (qa.m > qb.m ? qa : qb) : qa.se < qb.se ? qa : qb;
}
F_FN F80 f_bad(CPU *c) {
    c->fsw |= FIE;
    return F_IND;
}
F_FN F80 f_add(CPU *c, F80 a, F80 b, int sub) {
    if (f_normal(a) && f_normal(b)) {
        int xe = a.se & 0x7fff, ye = b.se & 0x7fff, xs = a.se >> 15, ys = b.se >> 15 ^ sub;
        u64 xm = a.m, ym = b.m;
        if (xe < ye || (xe == ye && xm < ym)) {
            int t = xe;
            u64 u = xm;
            xe = ye, ye = t, xm = ym, ym = u, xs = ys, ys = xs ^ (a.se ^ b.se) >> 15 ^ sub;
        }
        int d = xe - ye;
        u128 p = (u128)xm << 63, q = d < 64 ? (u128)ym << (63 - d) : d > 126 ? 1 : ym >> (d - 63) | (ym << (127 - d) != 0);
        if (xs == ys)
            return f_pack(c, xs, xe + 1, p + q);
        if (p == q)
            return (F80){0, ((c->fcw >> 10 & 3) == 1) << 15};
        return f_pack(c, xs, xe + 1, p - q);
    }
    Fx x = f_un(c, a), y = f_un(c, b);
    if (x.k > 2 || y.k > 2)
        return f_nan(c, a, b, x, y);
    y.s ^= sub;
    if (x.k == 2 || y.k == 2) {
        if (x.k == y.k && x.s != y.s)
            return f_bad(c);
        return (F80){1ull << 63, (x.k == 2 ? x.s : y.s) << 15 | 0x7fff};
    }
    int neg0 = (c->fcw >> 10 & 3) == 1;
    if (!x.k && !y.k)
        return (F80){0, (x.s == y.s ? x.s : neg0) << 15};
    if (!x.k || !y.k) {
        Fx z = x.k ? x : y;
        return f_pack(c, z.s, z.e, (u128)z.m << 64);
    }
    if (x.e < y.e || (x.e == y.e && x.m < y.m)) {
        Fx t = x;
        x = y, y = t;
    }
    int d = x.e - y.e;
    u128 p = (u128)x.m << 63, q = (u128)y.m << 63;
    if (d)
        q = d > 126 ? 1 : q >> d | ((q & (((u128)1 << d) - 1)) != 0);
    if (x.s == y.s)
        return f_pack(c, x.s, x.e + 1, p + q);
    if (p == q)
        return (F80){0, neg0 << 15};
    return f_pack(c, x.s, x.e + 1, p - q);
}
F_FN F80 f_mul(CPU *c, F80 a, F80 b) {
    if (f_normal(a) && f_normal(b))
        return f_pack(c, (a.se ^ b.se) >> 15, (a.se & 0x7fff) + (b.se & 0x7fff) - 16383 + 1, (u128)a.m * b.m);
    Fx x = f_un(c, a), y = f_un(c, b);
    if (x.k > 2 || y.k > 2)
        return f_nan(c, a, b, x, y);
    int s = x.s ^ y.s;
    if (x.k == 2 || y.k == 2)
        return !x.k || !y.k ? f_bad(c) : (F80){1ull << 63, s << 15 | 0x7fff};
    if (!x.k || !y.k)
        return (F80){0, s << 15};
    return f_pack(c, s, x.e + y.e - 16383 + 1, (u128)x.m * y.m);
}
F_FN u64 f_divmod(u64 hi, u64 lo, u64 d, u64 *rem) { // (hi:lo) / d, requires hi < d and d's top bit
    u64 dh = d >> 32, dl = (u32)d, q[2];
    for (int i = 0; i < 2; i++) { // 32 bits of the quotient: guess with d's upper half, at most 2 too many
        u64 g = hi / dh, r = hi % dh, next = i ? (u32)lo : lo >> 32;
        while (g >> 32 || g * dl > (r << 32 | next)) {
            g--, r += dh;
            if (r >> 32)
                break;
        }
        hi = (hi << 32 | next) - g * d;
        q[i] = g;
    }
    *rem = hi;
    return q[0] << 32 | q[1];
}
F_FN F80 f_div(CPU *c, F80 a, F80 b) {
    Fx x = f_un(c, a), y = f_un(c, b);
    if (x.k > 2 || y.k > 2)
        return f_nan(c, a, b, x, y);
    int s = x.s ^ y.s;
    if (x.k == 2)
        return y.k == 2 ? f_bad(c) : (F80){1ull << 63, s << 15 | 0x7fff};
    if (y.k == 2)
        return (F80){0, s << 15};
    if (!y.k) {
        if (!x.k)
            return f_bad(c);
        c->fsw |= FZE;
        return (F80){1ull << 63, s << 15 | 0x7fff};
    }
    if (!x.k)
        return (F80){0, s << 15};
    u64 r1, r2;
    u64 hi = f_divmod(x.m >> 1, x.m << 63, y.m, &r1);
    if (f_prec(c) < 64 && x.e - y.e + 16383 > 64) // at least 63 bits, of which 53 or fewer stay
        return f_pack(c, s, x.e - y.e + 16383, (u128)hi << 64 | (r1 != 0));
    u64 lo = f_divmod(r1, 0, y.m, &r2);
    u128 q = (u128)hi << 64 | lo;
    return f_pack(c, s, x.e - y.e + 16383, q | (r2 != 0));
}
F_FN F80 f_sqrt(CPU *c, F80 a) {
    Fx x = f_un(c, a);
    if (x.k > 2)
        return f_nan(c, a, a, x, x);
    if (!x.k)
        return a;
    if (x.s)
        return f_bad(c);
    if (x.k == 2)
        return a;
    int e = x.e - 16383;
    u128 n = (u128)x.m << 63; // value = n * 2^(e - 126), and with e even n is in [2^126, 2^128)
    if (e & 1)
        n <<= 1, e--;
    /* The root of the upper half by Newton's method, from above; then 32 more bits with one division. */
    u64 h = n >> 64, r = (h >> 33) + (1ull << 31);
    for (int i = 0; i < 5; i++)
        r = (r + h / r) >> 1;
    while (r >> 32 || r * r > h)
        r--;
    while (r < 0xffffffff && (r + 1) * (r + 1) <= h)
        r++;
    u64 left = h - r * r, t = left << 31 | (u64)n >> 33, q = t / r; // left <= 2r, so t / r fits
    u64 u = t % r << 1 | ((u64)n >> 32 & 1);
    u128 root = ((u128)r << 32) + q, rem = (u128)u << 32 | (u32)n, sq = (u128)q * q;
    while (rem < sq) // at most twice
        root--, rem += 2 * root + 1;
    rem -= sq;
    u64 m = root; // sqrt(n) rounded down; n is m * m + rem, and past the half when rem > m
    return f_pack(c, 0, 16383 + e / 2, (u128)m << 64 | (rem ? rem > m ? 1ull << 63 | 1 : 1 : 0));
}
F_FN F80 f_frome(CPU *c, int n, const void *p) { // from memory, exact
    if (n == 4) {
        u32 v;
        memcpy(&v, p, 4);
        int e = v >> 23 & 255;
        u64 m = (u64)(v & 0x7fffff) << 40;
        u16 s = v >> 31 << 15;
        if (e == 255) {
            if (m && !(m >> 62 & 1))
                c->fsw |= FIE, m |= 1ull << 62;
            return (F80){m | 1ull << 63, s | 0x7fff};
        }
        if (!e) {
            if (!m)
                return (F80){0, s};
            c->fsw |= FDE;
            int k = __builtin_clzll(m);
            return (F80){m << k, s | (16383 - 126 - k)};
        }
        return (F80){m | 1ull << 63, s | (e - 127 + 16383)};
    }
    u64 v;
    memcpy(&v, p, 8);
    int e = v >> 52 & 2047;
    u64 m = (v & 0xfffffffffffff) << 11;
    u16 s = v >> 63 << 15;
    if (e == 2047) {
        if (m && !(m >> 62 & 1))
            c->fsw |= FIE, m |= 1ull << 62;
        return (F80){m | 1ull << 63, s | 0x7fff};
    }
    if (!e) {
        if (!m)
            return (F80){0, s};
        c->fsw |= FDE;
        int k = __builtin_clzll(m);
        return (F80){m << k, s | (16383 - 1022 - k)};
    }
    return (F80){m | 1ull << 63, s | (e - 1023 + 16383)};
}
F_FN F80 f_fromi(s64 v) {
    if (!v)
        return (F80){0, 0};
    u64 m = v < 0 ? -(u64)v : v;
    int k = __builtin_clzll(m);
    return (F80){m << k, (v < 0) << 15 | (16383 + 63 - k)};
}
F_FN u64 f_tof(CPU *c, F80 a, int n) { // to float or double bits
    Fx x = f_un(c, a);
    c->fsw &= ~FC1;
    int mb = n == 4 ? 23 : 52, eb = n == 4 ? 8 : 11, bias = (1 << (eb - 1)) - 1;
    u64 s = (u64)x.s << (mb + eb), inf = (u64)((1 << eb) - 1) << mb;
    if (x.k == 5) {
        c->fsw |= FIE;
        return 1ull << (mb + eb) | inf | 1ull << (mb - 1);
    }
    if (x.k > 2) {
        if (x.k == 4)
            c->fsw |= FIE;
        return s | inf | 1ull << (mb - 1) | (a.m << 1 >> (64 - mb));
    }
    if (x.k == 2)
        return s | inf;
    if (!x.k)
        return s;

    F80 r = f_round(c, x.s, x.e, (u128)x.m << 64, mb + 1, 16383 - bias + 1, 16383 + bias, 1);
    int e = r.se & 0x7fff;
    if (e == 0x7fff)
        return s | inf;
    if (!r.m)
        return s;
    if (!(r.m >> 63))
        return s | r.m >> (63 - mb);
    return s | (u64)(e - 16383 + bias) << mb | (r.m << 1 >> (64 - mb));
}
F_FN F80 f_rndint(CPU *c, F80 a) {
    Fx x = f_un(c, a);
    c->fsw &= ~FC1;
    if (x.k > 2)
        return f_nan(c, a, a, x, x);
    int e = x.e - 16383;
    if (x.k != 1 || e >= 63)
        return a;
    u64 q, half, rest;
    if (e < -1)
        q = 0, half = 0, rest = 1;
    else if (e == -1)
        q = 0, half = 1, rest = x.m << 1 != 0;
    else {
        int d = 63 - e;
        q = x.m >> d, half = x.m >> (d - 1) & 1, rest = (x.m & ((1ull << (d - 1)) - 1)) != 0;
    }
    if (half || rest)
        c->fsw |= FPE;
    if (f_up(c, x.s, q & 1, half, rest))
        q++, c->fsw |= FC1;
    F80 r = f_fromi(0);
    if (q) {
        int k = __builtin_clzll(q);
        r = (F80){q << k, 16383 + 63 - k};
    }
    r.se |= x.s << 15;
    return r;
}
F_FN s64 f_toi(CPU *c, F80 a, int bits, int trunc) {
    u16 cw = c->fcw, sw = c->fsw;
    s64 bad = bits == 64 ? INT64_MIN : -(1ll << (bits - 1));
    if (trunc)
        c->fcw |= 0xc00;
    F80 r = f_rndint(c, a);
    c->fcw = cw;
    int e = (r.se & 0x7fff) - 16383, s = r.se >> 15;
    if ((a.se & 0x7fff) == 0x7fff || (a.se & 0x7fff && !(a.m >> 63)) || (r.m && e >= bits - 1 && !(s && e == bits - 1 && r.m == 1ull << 63))) {
        c->fsw = (sw & ~FC1) | FIE;
        return bad;
    }
    u64 v = r.m ? r.m >> (63 - e) : 0;
    return s ? -v : v;
}
F_FN int f_cmp(CPU *c, F80 a, F80 b, int quiet) { // 0 greater, 1 less, 2 equal, 3 unordered
    Fx x = f_un(c, a), y = f_un(c, b);
    if (x.k > 2 || y.k > 2) {
        if (!quiet || x.k > 3 || y.k > 3)
            c->fsw |= FIE;
        return 3;
    }
    if (!x.k && !y.k)
        return 2;
    if (!x.k)
        return y.s ? 0 : 1;
    if (!y.k)
        return x.s;
    if (x.s != y.s)
        return x.s;
    int r = x.e != y.e ? x.e < y.e : x.m != y.m ? x.m < y.m : 2;
    return r == 2 ? 2 : r ^ x.s;
}
#ifndef VM_X87
static F80 f_fromd(CPU *c, double d) {
    u16 sw = c->fsw;
    F80 r = f_frome(c, 8, &d);
    c->fsw = sw | (isnan(d) ? FIE : 0);
    return r;
}
static double f_tod(CPU *c, F80 a) {
    u16 sw = c->fsw, cw = c->fcw;
    c->fcw = 0x37f;
    u64 v = f_tof(c, a, 8);
    c->fsw = sw, c->fcw = cw;
    double d;
    memcpy(&d, &v, 8);
    return d;
}
#endif
F_FN F80 f_scale(CPU *c, F80 a, F80 b) {
    Fx x = f_un(c, a), y = f_un(c, b);
    if (x.k > 2 || y.k > 2)
        return f_nan(c, a, b, x, y);
    if (y.k == 2) {
        if (y.s)
            return x.k == 2 ? f_bad(c) : (F80){0, x.s << 15};
        return x.k ? (F80){1ull << 63, x.s << 15 | 0x7fff} : f_bad(c);
    }
    if (x.k != 1 || !y.k)
        return a;
    int e = y.e - 16383, n = e < 0 ? 0 : e > 16 ? 70000 : (int)(y.m >> (63 - e));
    u16 cw = c->fcw;
    c->fcw |= 0x300;
    F80 r = f_pack(c, x.s, x.e + (y.s ? -n : n), (u128)x.m << 64);
    c->fcw = cw;
    return r;
}
F_FN F80 f_rem(CPU *c, F80 a, F80 b, int near) { // FPREM, FPREM1
    Fx x = f_un(c, a), y = f_un(c, b);
    c->fsw &= ~(FC0 | FC1 | FC2 | FC3);
    if (x.k > 2 || y.k > 2)
        return f_nan(c, a, b, x, y);
    if (x.k == 2 || !y.k)
        return f_bad(c);
    if (!x.k || y.k == 2)
        return a;
    int d = x.e - y.e, s = x.s;
    if (d < -1 || (d < 0 && !near))
        return a;
    if (d >= 64) { // a partial remainder: take 2^n of it
        int n = 32 + d % 32;
        u128 r = x.m >= y.m ? x.m - y.m : x.m;
        for (int i = 0; i < n; i++) {
            r <<= 1;
            if (r >= y.m)
                r -= y.m;
        }
        c->fsw |= FC2;
        u16 cw = c->fcw;
        c->fcw |= 0x300;
        F80 z = f_pack(c, s, x.e - n, r << 64);
        c->fcw = cw;
        return z;
    }
    u128 r = x.m;
    u64 q = 0;
    int e = y.e;
    u128 ym = y.m;
    if (d < 0)
        ym <<= 1, e = x.e; // |a| < |b|: the quotient is 0 or 1
    else
        for (int i = 0; i <= d; i++) {
            if (i)
                r <<= 1;
            q <<= 1;
            if (r >= ym)
                r -= ym, q |= 1;
        }
    if (near && (r * 2 > ym || (r * 2 == ym && q & 1)))
        r = ym - r, q++, s ^= 1;
    int up = r >> 64 ? 1 : 0;
    u16 cw = c->fcw;
    c->fcw |= 0x300;
    F80 z = f_pack(c, s, e + (up ? 1 : 0), up ? r << 63 : r << 64);
    c->fcw = cw;
    // f_pack uses C1 for rounding. A completed remainder reports Q0 there instead.
    c->fsw = (c->fsw & ~FC1) | (q & 1 ? FC1 : 0) | (q & 2 ? FC3 : 0) | (q & 4 ? FC0 : 0);
    return z;
}

#define TOP (c->fsw >> 11 & 7)
#define ST(i) c->st[(TOP + (i)) & 7]
F_FN int f_empty(CPU *c, int i) { return !(c->ftw >> ((TOP + i) & 7) & 1); }
F_FN F80 f_get(CPU *c, int i) {
    if (f_empty(c, i)) {
        c->fsw = (c->fsw & ~FC1) | FIE | FSF;
        return F_IND;
    }
    return ST(i);
}
F_FN void f_put(CPU *c, int i, F80 v) {
    ST(i) = v;
    c->ftw |= 1 << ((TOP + i) & 7);
}
F_FN void f_push(CPU *c, F80 v) {
    c->fsw = (c->fsw & ~0x3800) | ((TOP - 1) & 7) << 11;
    if (!f_empty(c, 0)) {
        c->fsw |= FIE | FSF | FC1;
        v = F_IND;
    }
    f_put(c, 0, v);
}
F_FN void f_pop(CPU *c) {
    c->ftw &= ~(1 << TOP);
    c->fsw = (c->fsw & ~0x3800) | ((TOP + 1) & 7) << 11;
}
F_FN void f_init(CPU *c) { c->fcw = 0x37f, c->fsw = 0, c->ftw = 0, c->fip = c->fdp = 0; }
F_FN F80 f_arith(CPU *c, int g, F80 a, F80 b) { // a op b, by the ModRM number
    switch (g) {
    case 0: return f_add(c, a, b, 0);
    case 1: return f_mul(c, a, b);
    case 4: return f_add(c, a, b, 1);
    case 5: return f_add(c, b, a, 1);
    case 6: return f_div(c, a, b);
    }
    return f_div(c, b, a);
}
F_FN void f_setcc(CPU *c, int r) {
    u16 f = r == 1 ? FC0 : r == 2 ? FC3 : r == 3 ? FC0 | FC2 | FC3 : 0;
    c->fsw = (c->fsw & ~(FC0 | FC1 | FC2 | FC3)) | f;
}
F_FN void f_es(CPU *c) { c->fsw = (c->fsw & ~0x8080) | (c->fsw & ~c->fcw & 63 ? 0x8080 : 0); }
// Waiting for a pending exception and recording the instruction's pointers are separate effects.
enum { F_WAIT = 1, F_IP = 2, F_DP = 4 };
F_FN int f_actions(int o, int g, int r, int mem) {
    if (mem) {
        if (o == 1 && (g == 4 || g == 5)) // FLDENV, FLDCW
            return F_WAIT;
        if (((o == 1 || o == 5) && g >= 6) || (o == 5 && g == 4)) // FNSTENV, FNSTCW, FNSAVE, FNSTSW, FRSTOR
            return 0;
    } else {
        if ((o == 3 || o == 7) && g == 4) // FNCLEX, FNINIT, legacy controls, FNSTSW AX
            return 0;
        if (o == 1 && g == 2) // only D9 D0 is FNOP
            return r ? 0 : F_WAIT | F_IP;
    }
    return F_WAIT | F_IP | F_DP;
}
#ifndef VM_X87
static void f_comi(CPU *c, int r) {
    c->fsw &= ~FC1;
    c->fl = (c->fl & ~STATUS) | (const u32[]){0, CF, ZF, CF | ZF | PF}[r];
}
static u16 f_tags(CPU *c) { // the full tag word
    u16 t = 0;
    for (int i = 0; i < 8; i++) {
        F80 v = c->st[i];
        int e = v.se & 0x7fff, k = !(c->ftw >> i & 1) ? 3 : e == 0x7fff || (e && !(v.m >> 63)) ? 2 : !e && !v.m ? 1 : !e ? 2 : 0;
        t |= k << i * 2;
    }
    return t;
}
static void f_env(CPU *c, u64 a, int n, int wrt) { // 14 or 28 bytes
    u8 b[28];
    int w = n == 2 ? 2 : 4;
    if (wrt) {
        u16 t = f_tags(c);
        memset(b, 0, 28);
        if (w == 4)
            b[2] = b[3] = b[6] = b[7] = b[10] = b[11] = b[26] = b[27] = 0xff;
        memcpy(b, &c->fcw, 2), memcpy(b + w, &c->fsw, 2), memcpy(b + 2 * w, &t, 2);
        memcpy(b + 3 * w, &c->fip, w), memcpy(b + 5 * w, &c->fdp, w);
        mem(c, a, b, 7 * w, 1, USER);
    } else {
        u16 t;
        mem(c, a, b, 7 * w, 0, USER);
        memcpy(&c->fcw, b, 2), memcpy(&c->fsw, b + w, 2), memcpy(&t, b + 2 * w, 2);
        c->fip = c->fdp = 0;
        memcpy(&c->fip, b + 3 * w, w), memcpy(&c->fdp, b + 5 * w, w);
        c->ftw = 0;
        for (int i = 0; i < 8; i++)
            if ((t >> i * 2 & 3) != 3)
                c->ftw |= 1 << i;
        f_es(c);
    }
}
static void x87_mem(CPU *c, const Insn *i, int o, int g, u64 a) {
    F80 v;
    u8 b[10];
    switch (o) {
    case 0: case 4: case 2: case 6: { // arithmetic with a float, double, int32 or int16
        int n = o == 0 || o == 2 ? 4 : o == 4 ? 8 : 2;
        mem(c, a, b, n, 0, USER);
        if (o == 2 || o == 6) {
            s32 w = 0;
            memcpy(&w, b, n);
            v = f_fromi(n == 2 ? (s16)w : w);
        } else
            v = (F80){0, 0};
        F80 t = f_get(c, 0);
        if (!(o & 2)) { // a signaling NaN operand counts as one
            v = f_frome(c, n, b);
            u64 raw = 0;
            memcpy(&raw, b, n);
            u64 frac = raw & (n == 4 ? 0x7fffff : (1ull << 52) - 1), quiet = n == 4 ? 1 << 22 : 1ull << 51;
            if ((v.se & 0x7fff) == 0x7fff && frac && !(frac & quiet))
                v.m &= ~(1ull << 62); // f_frome made it quiet, and which NaN is the result depends on that
        }
        if (g == 2 || g == 3) {
            f_setcc(c, f_cmp(c, t, v, 0));
            if (g == 3)
                f_pop(c);
        } else
            f_put(c, 0, f_arith(c, g, t, v));
        break;
    }
    case 1: case 5: case 3: case 7:
        if (o == 1 && g == 5) { // FLDCW
            c->fcw = rd(c, a, 2) | 0x40;
            f_es(c);
            return;
        }
        if (o == 1 && g == 7) { wr(c, a, c->fcw, 2); return; }
        if (o == 5 && g == 7) { wr(c, a, c->fsw, 2); return; }
        if (o == 1 && (g == 4 || g == 6)) {
            f_env(c, a, i->osz, g == 6);
            if (g == 6)
                c->fcw |= 63, f_es(c);
            return;
        }
        if (o == 5 && (g == 4 || g == 6)) { // FRSTOR, FNSAVE
            u8 s[80];
            int h = i->osz == 2 ? 14 : 28;
            if (g == 6) {
                for (int k = 0; k < 8; k++)
                    memcpy(s + k * 10, &ST(k), 10);
                mem(c, a + h, s, 80, 1, USER);
                f_env(c, a, i->osz, 1);
                f_init(c);
            } else {
                mem(c, a + h, s, 80, 0, USER);
                f_env(c, a, i->osz, 0);
                for (int k = 0; k < 8; k++)
                    memcpy(&ST(k), s + k * 10, 10);
            }
            return;
        }
        if (g == 0) { // FLD m32, m64; FILD m32, m16
            int n = o == 1 || o == 3 ? 4 : o == 5 ? 8 : 2;
            mem(c, a, b, n, 0, USER);
            s32 w = 0;
            memcpy(&w, b, n < 4 ? n : 4);
            c->fsw &= ~FC1;
            f_push(c, o & 2 ? f_fromi(n == 2 ? (s16)w : w) : f_frome(c, n, b));
            break;
        }
        if ((o == 3 || o == 7) && g == 5) {
            if (o == 3) { // FLD m80
                mem(c, a, b, 10, 0, USER);
                memcpy(&v, b, 10);
                c->fsw &= ~FC1;
                f_push(c, v);
            } else // FILD m64
                c->fsw &= ~FC1, f_push(c, f_fromi(rd(c, a, 8)));
            break;
        }
        if (o == 3 && g == 7) { // FSTP m80
            v = f_get(c, 0);
            memcpy(b, &v, 10);
            mem(c, a, b, 10, 1, USER);
            c->fsw &= ~FC1;
            f_pop(c);
            break;
        }
        if (o == 7 && g == 4) { // FBLD
            mem(c, a, b, 10, 0, USER);
            u64 n = 0;
            for (int k = 8; k >= 0; k--)
                n = n * 100 + (b[k] >> 4) * 10 + (b[k] & 15);
            v = f_fromi(n);
            v.se |= b[9] >> 7 << 15;
            f_push(c, v);
            break;
        }
        if (o == 7 && g == 6) { // FBSTP
            v = f_get(c, 0);
            s64 n = f_toi(c, v, 64, 0);
            u64 m = n < 0 ? -(u64)n : n;
            if (m >= 1000000000000000000ull) {
                c->fsw |= FIE;
                memset(b, 0, 10);
                b[7] = 0xc0, b[8] = b[9] = 0xff;
            } else {
                for (int k = 0; k < 9; k++, m /= 100)
                    b[k] = m % 100 / 10 << 4 | m % 10;
                b[9] = v.se >> 15 << 7;
            }
            mem(c, a, b, 10, 1, USER);
            f_pop(c);
            break;
        }
        if (g == 4 || g == 5 || g == 6 || (o == 1 && g == 1) || (g == 7 && o != 7))
            UD;
        {
            u16 sw = c->fsw, after;
            u64 out;
            int n = o == 5 || (o == 7 && g == 7) ? 8 : o == 7 ? 2 : 4;
            v = f_get(c, 0);
            if ((o == 7 && g == 7) || (o == 5 && g == 1)) // FISTP, FISTTP m64
                out = f_toi(c, v, 64, g == 1);
            else if (o & 2)
                out = f_toi(c, v, n * 8, g == 1);
            else
                out = f_tof(c, v, n);
            after = c->fsw, c->fsw = sw; // a page fault leaves the status as it was
            wr(c, a, out, n);
            c->fsw = after;
            if (g != 2)
                f_pop(c);
        }
        break;
    }
    f_es(c);
}
static void x87_trans(CPU *c, int g, int r) {
    if (g == 6 && r > 5) { // FDECSTP, FINCSTP: only TOP moves; an empty register is no underflow
        c->fsw = (c->fsw & ~0x3800) | ((TOP + (r == 7 ? 1 : -1)) & 7) << 11;
        return;
    }
    F80 x = f_get(c, 0);
    int f = (g - 6) * 8 + r;
    double d = f_tod(c, x);
    switch (f) {
    case 0: f_put(c, 0, f_fromd(c, expm1(d * M_LN2))); c->fsw |= FPE; break;
    case 1: {
        F80 y = f_get(c, 1);
        Fx u = f_un(c, x);
        F80 l;
        if (u.k == 1 && !u.s) { // log2 of the exponent and the fraction apart: no precision lost for large values
            int e = u.e - 16383;
            double fr = (double)u.m * 0x1p-63;
            if (fr > M_SQRT2)
                fr /= 2, e++;
            u16 cw = c->fcw;
            c->fcw = 0x37f;
            l = f_add(c, f_fromi(e), f_fromd(c, log2(fr)), 0);
            c->fcw = cw;
        } else
            l = f_fromd(c, log2(d));
        f_put(c, 1, f_mul(c, y, l));
        f_pop(c);
        break;
    }
    case 2: // FPTAN
        if (fabs(d) >= 0x1p63) { c->fsw |= FC2; break; }
        c->fsw &= ~FC2;
        f_put(c, 0, f_fromd(c, tan(d)));
        f_push(c, f_fromi(1));
        c->fsw |= FPE;
        break;
    case 3: {
        double y = f_tod(c, f_get(c, 1));
        f_put(c, 1, f_fromd(c, atan2(y, d)));
        f_pop(c);
        c->fsw |= FPE;
        break;
    }
    case 4: { // FXTRACT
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
    case 5: f_put(c, 0, f_rem(c, x, f_get(c, 1), 1)); break;
    case 8: f_put(c, 0, f_rem(c, x, f_get(c, 1), 0)); break;
    case 9: {
        F80 y = f_get(c, 1);
        f_put(c, 1, f_mul(c, y, f_fromd(c, log1p(d) / M_LN2)));
        f_pop(c);
        break;
    }
    case 10: f_put(c, 0, f_sqrt(c, x)); break;
    case 11:
    case 14:
    case 15:
        if (fabs(d) >= 0x1p63) { c->fsw |= FC2; break; }
        c->fsw &= ~FC2;
        f_put(c, 0, f_fromd(c, f == 15 ? cos(d) : sin(d)));
        if (f == 11)
            f_push(c, f_fromd(c, cos(d)));
        c->fsw |= FPE;
        break;
    case 12: f_put(c, 0, f_rndint(c, x)); break;
    case 13: f_put(c, 0, f_scale(c, x, f_get(c, 1))); break;
    }
}

static void x87(CPU *c, const Insn *i) {
    int o = i->opc & 7, g = i->reg & 7, r = i->rm & 7;
    if (c->cr0 & 12)
        trap(c, V_NM, -1);
    int actions = f_actions(o, g, r, i->mem);
    if (actions & F_WAIT && c->fsw & FES && c->cr0 & 32)
        trap(c, 16, -1);
    u64 a = i->mem ? ea(c, i) : 0;
    if (actions & F_IP)
        c->fip = c->rip;
    if (actions & F_DP)
        c->fdp = a;
    F80 v;
    if (i->mem) {
        x87_mem(c, i, o, g, a);
        return;
    }
    switch (o) {
    case 0:
    case 4:
    case 6: {
        if (o == 6 && g == 3 && r != 1)
            UD;
        F80 x = f_get(c, 0), y = f_get(c, o == 6 && g == 3 ? 1 : r);
        if (g == 2 || g == 3) {
            f_setcc(c, f_cmp(c, x, y, 0));
            if (g == 3)
                f_pop(c);
            if (o == 6)
                f_pop(c);
            break;
        }
        if (o == 0)
            f_put(c, 0, f_arith(c, g, x, y));
        else // the encodings of SUB/SUBR and DIV/DIVR are swapped: the number still says "st(0) op st(i)"
            f_put(c, r, f_arith(c, g, x, y));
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
                UD;
            return;
        case 4:
            if (r == 0 || r == 1) {
                v = f_get(c, 0);
                if (!f_empty(c, 0)) // an empty register gives the plain indefinite value
                    v.se = r ? v.se & 0x7fff : v.se ^ 0x8000;
                f_put(c, 0, v);
            } else if (r == 4)
                f_setcc(c, f_cmp(c, f_get(c, 0), (F80){0, 0}, 0));
            else if (r == 5) { // FXAM
                v = ST(0);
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
                UD;
            break;
        case 5: { // constants
            static const F80 k[7] = {{0x8000000000000000, 0x3fff}, {0xd49a784bcd1b8afe, 0x4000}, {0xb8aa3b295c17f0bc, 0x3fff}, {0xc90fdaa22168c235, 0x4000},
                                     {0x9a209a84fbcff799, 0x3ffd}, {0xb17217f7d1cf79ac, 0x3ffe}, {0, 0}};
            if (r == 7)
                UD;
            v = k[r];
            int rc = c->fcw >> 10 & 3; // the constants are rounded by RC; nearest rounds these up from the truncated value, or not
            static const s8 up[7] = {0, 0, 1, 1, 1, 1, 0}; // whether the nearest value is above the exact one
            if (r && r < 6) {
                if (up[r] && (rc == 1 || rc == 3))
                    v.m--;
                if (!up[r] && rc == 2)
                    v.m++;
            }
            f_push(c, v);
            break;
        }
        case 6:
        case 7:
            x87_trans(c, g, r);
            break;
        default: UD;
        }
        break;
    case 2:
        if (g == 5 && r == 1) { // FUCOMPP
            f_setcc(c, f_cmp(c, f_get(c, 0), f_get(c, 1), 1));
            f_pop(c), f_pop(c);
            break;
        }
        /* fall through */
    case 3:
        if (g < 4) { // FCMOV
            int t = g == 0 ? CF : g == 1 ? ZF : g == 2 ? CF | ZF : PF, y = (c->fl & t) != 0;
            v = f_get(c, r);
            F80 x = f_get(c, 0);
            f_put(c, 0, y == (o == 2) || f_empty(c, r) ? v : x);
            break;
        }
        if (o == 2)
            UD;
        if (g == 4) {
            if (r == 2)
                c->fsw &= 0x7f00;
            else if (r == 3)
                f_init(c);
            else if (r > 4)
                UD;
            return;
        }
        if (g == 5 || g == 6) {
            f_comi(c, f_cmp(c, f_get(c, 0), f_get(c, r), g == 5));
            break;
        }
        UD;
    case 5:
        if (g == 0)
            c->ftw &= ~(1 << ((TOP + r) & 7));
        else if (g == 2 || g == 3) {
            c->fsw &= ~FC1;
            v = f_get(c, 0);
            f_put(c, r, v);
            if (g == 3)
                f_pop(c);
        } else if (g == 4 || g == 5) {
            f_setcc(c, f_cmp(c, f_get(c, 0), f_get(c, r), 1));
            if (g == 5)
                f_pop(c);
        } else
            UD;
        break;
    case 7:
        if (g == 4 && !r) {
            c->r[RAX] = (c->r[RAX] & ~0xffffull) | c->fsw;
            return;
        }
        if (g == 5 || g == 6) {
            f_comi(c, f_cmp(c, f_get(c, 0), f_get(c, r), g == 5));
            f_pop(c);
            break;
        }
        UD;
    }
    f_es(c);
}
/* The x87 fields in the first 160 bytes of FXSAVE and XSAVE. Only REX.W selects 64-bit offsets.
 * In the other format the selector and reserved bytes are zero on save and ignored on restore. */
static void f_fxsave(CPU *c, u8 *a, u64 ptrmask) {
    u64 ip = c->fip & ptrmask, dp = c->fdp & ptrmask;
    memset(a, 0, 160);
    memcpy(a, &c->fcw, 2), memcpy(a + 2, &c->fsw, 2);
    a[4] = c->ftw;
    memcpy(a + 8, &ip, 8), memcpy(a + 16, &dp, 8);
    for (int k = 0; k < 8; k++)
        memcpy(a + 32 + k * 16, &ST(k), 10);
}
static void f_fxrstor(CPU *c, const u8 *a, u64 ptrmask) {
    u64 ip, dp;
    memcpy(&c->fcw, a, 2), memcpy(&c->fsw, a + 2, 2);
    c->ftw = a[4];
    memcpy(&ip, a + 8, 8), memcpy(&dp, a + 16, 8);
    c->fip = ip & ptrmask, c->fdp = dp & ptrmask;
    for (int k = 0; k < 8; k++)
        memcpy(&ST(k), a + 32 + k * 16, 10);
}
#endif
