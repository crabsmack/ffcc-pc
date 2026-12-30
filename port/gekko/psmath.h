/* port/gekko/psmath.h: the SDK's paired-single matrix and vector functions (game/src/mtx: mtx.c,
 * mtx44.c, mtx44vec.c, mtxvec.c, vec.c, quat.c) in C with the Gekko's arithmetic, for the port's
 * game/src/mtx units under TARGET_PC instead of Aurora's exact
 * C.
 *
 * Each function is its asm transliterated instruction for instruction, in the asm's order, on a
 * model of the FPRs (gk_ps: ps0, ps1 as doubles), so loads and stores interleave as the asm's do
 * (PSMTX44Concat(a, b, a) reads `a` after it wrote part of it, as on the console). Every one of the
 * SDK's PS functions the USA DOL links is here (its symbols.txt: 33 PS functions, plus the 12 plain
 * C ones the units compile as they are).
 *
 * The instruction model, as the oracle (Dolphin 2609b) computes it; tools/gekko/psmath.c ran the
 * SDK's own objects (the decomp's MWCC build of game/src/mtx) on it over ~1M random singles, and
 * port/tests/p2w15_psmath_test.c compares these functions with every result (tools/port/gekko_tests.py):
 *   - single-precision ops (fmuls, fadds, ps_*): the double result rounded once to single; both
 *     slots written for scalar single ops (HID2[PSE]); the multiplier operand c (the second source
 *     of fmuls / ps_mul / ps_muls* / the madds) first rounded to 25 significant bits (gk_c25: a
 *     no-op on singles, it matters for frsqrte's 27-bit estimate);
 *   - fused ops (fmadds, fnmsubs, ps_madd*, ps_msub, ps_nmadd, ps_nmsub): one rounding to single,
 *     port/gekko/fmadds.h's model of the oracle's AccurateFmadds;
 *   - double ops (fmul, fnmsub in PSQUATNormalize, frsqrte): ps0 only, ps1 kept;
 *   - frsqrte / fres: the measured tables (frsqrte.h, fres.h).
 * Memory is host floats (the game's own Mtx / Vec / Quaternion), GQR0 (float, unscaled) as the SDK
 * assumes. Plain C (valid C++); no expression multiplies and adds at once, and each function turns
 * contraction off, so -ffp-contract never fuses what the Gekko rounds twice.
 */
#ifndef FFCC_PORT_GEKKO_PSMATH_H
#define FFCC_PORT_GEKKO_PSMATH_H

#include <stdint.h>

#include "fmadds.h"
#include "fres.h"
#include "frsqrte.h"

#define GK_NOFMA _Pragma("clang fp contract(off)")

typedef struct {
    double p0, p1;
} gk_ps;

static inline double gk_rs(double x) { return (double)(float)x; }
static inline double gk_c25(double x) {
    uint64_t u;
    __builtin_memcpy(&u, &x, 8);
    u = (u & 0xFFFFFFFFF8000000ull) + (u & 0x8000000ull);
    __builtin_memcpy(&x, &u, 8);
    return x;
}
/* NaNs, as the oracle gives them (measured: the zero vectors and quaternions of the control, where
 * 3 of 4 candidate models fail 64-192 records): an operand NaN propagates in the PowerPC's order (frA,
 * then frB, then frC); an invalid operation (inf * 0, inf - inf) gives x64's default NaN
 * 0xFFF8000000000000, as Dolphin's JIT computes it on the host (not the PowerPC's +0x7FF8...); the
 * negating fused ops flip a NaN's sign too. C on x64 alone differs in the first (a commutative op's
 * operands may be swapped by the compiler), so each op picks the NaN itself. */
#define GK_DNAN_BITS 0xFFF8000000000000ull
static inline double gk_dnan(void) {
    const uint64_t u = GK_DNAN_BITS;
    double d;
    __builtin_memcpy(&d, &u, 8);
    return d;
}
#define GK_NAN1(x) if ((x) != (x)) return (x)
static inline double gk_add(double a, double b) { GK_NOFMA GK_NAN1(a); GK_NAN1(b); { const double r = a + b; return r != r ? gk_dnan() : r; } }
static inline double gk_sub(double a, double b) { GK_NOFMA GK_NAN1(a); GK_NAN1(b); { const double r = a - b; return r != r ? gk_dnan() : r; } }
static inline double gk_mul(double a, double c) { GK_NOFMA GK_NAN1(a); GK_NAN1(c); { const double r = a * gk_c25(c); return r != r ? gk_dnan() : r; } }
static inline double gk_dmul(double a, double c) { GK_NOFMA GK_NAN1(a); GK_NAN1(c); { const double r = a * c; return r != r ? gk_dnan() : r; } }
static inline double gk_div(double a, double b) { GK_NOFMA GK_NAN1(a); GK_NAN1(b); { const double r = a / b; return r != r ? gk_dnan() : r; } }
/* a*c + b (neg_b: a*c - b), one rounding to single */
static inline double gk_fused(double a, double c, double b, int neg_b) {
    GK_NAN1(a);
    GK_NAN1(b);
    GK_NAN1(c);
    {
        const double r = (double)gekko_fmadds((float)a, (float)gk_c25(c), (float)(neg_b ? -b : b));
        return r != r ? gk_dnan() : r;
    }
}
static inline double gk_neg_num(double r) { return -r; }
static inline double gk_fma1(double a, double c, double b) { return gk_fused(a, c, b, 0); }
static inline double gk_fms1(double a, double c, double b) { return gk_fused(a, c, b, 1); }

/* loads and stores (psq_l / psq_st with GQR0, lfs, stfs) */
static inline gk_ps gk_l(const float* p, int w) { gk_ps r; r.p0 = p[0]; r.p1 = w ? 1.0 : (double)p[1]; return r; }
static inline gk_ps gk_lfs(const float* p) { gk_ps r; r.p0 = r.p1 = p[0]; return r; }
static inline void gk_st(float* p, gk_ps v, int w) { p[0] = (float)v.p0; if (!w) p[1] = (float)v.p1; }
static inline void gk_stfs(float* p, gk_ps v) { p[0] = (float)v.p0; }
static inline gk_ps gk_f(double v) { gk_ps r; r.p0 = r.p1 = v; return r; } /* a single constant in both slots */
static inline gk_ps gk_2(double p0, double p1) { gk_ps r; r.p0 = p0; r.p1 = p1; return r; }

/* paired-single arithmetic */
static inline gk_ps ps_add(gk_ps a, gk_ps b) { return gk_2(gk_rs(gk_add(a.p0, b.p0)), gk_rs(gk_add(a.p1, b.p1))); }
static inline gk_ps ps_sub(gk_ps a, gk_ps b) { return gk_2(gk_rs(gk_sub(a.p0, b.p0)), gk_rs(gk_sub(a.p1, b.p1))); }
static inline gk_ps ps_mul(gk_ps a, gk_ps c) { return gk_2(gk_rs(gk_mul(a.p0, c.p0)), gk_rs(gk_mul(a.p1, c.p1))); }
static inline gk_ps ps_muls0(gk_ps a, gk_ps c) { return gk_2(gk_rs(gk_mul(a.p0, c.p0)), gk_rs(gk_mul(a.p1, c.p0))); }
static inline gk_ps ps_muls1(gk_ps a, gk_ps c) { return gk_2(gk_rs(gk_mul(a.p0, c.p1)), gk_rs(gk_mul(a.p1, c.p1))); }
static inline gk_ps ps_div(gk_ps a, gk_ps b) { return gk_2(gk_rs(gk_div(a.p0, b.p0)), gk_rs(gk_div(a.p1, b.p1))); }
static inline gk_ps ps_madd(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_fma1(a.p0, c.p0, b.p0), gk_fma1(a.p1, c.p1, b.p1)); }
static inline gk_ps ps_madds0(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_fma1(a.p0, c.p0, b.p0), gk_fma1(a.p1, c.p0, b.p1)); }
static inline gk_ps ps_madds1(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_fma1(a.p0, c.p1, b.p0), gk_fma1(a.p1, c.p1, b.p1)); }
static inline gk_ps ps_msub(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_fms1(a.p0, c.p0, b.p0), gk_fms1(a.p1, c.p1, b.p1)); }
static inline gk_ps ps_nmadd(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_neg_num(gk_fma1(a.p0, c.p0, b.p0)), gk_neg_num(gk_fma1(a.p1, c.p1, b.p1))); }
static inline gk_ps ps_nmsub(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_neg_num(gk_fms1(a.p0, c.p0, b.p0)), gk_neg_num(gk_fms1(a.p1, c.p1, b.p1))); }
static inline gk_ps ps_neg(gk_ps a) { return gk_2(-a.p0, -a.p1); } /* a sign flip, NaNs too */
static inline gk_ps ps_sum0(gk_ps a, gk_ps c, gk_ps b) { return gk_2(gk_rs(gk_add(a.p0, b.p1)), c.p1); }
static inline gk_ps ps_sum1(gk_ps a, gk_ps c, gk_ps b) { return gk_2(c.p0, gk_rs(gk_add(a.p0, b.p1))); }
static inline gk_ps ps_merge00(gk_ps a, gk_ps b) { return gk_2(a.p0, b.p0); }
static inline gk_ps ps_merge01(gk_ps a, gk_ps b) { return gk_2(a.p0, b.p1); }
static inline gk_ps ps_merge10(gk_ps a, gk_ps b) { return gk_2(a.p1, b.p0); }
static inline gk_ps ps_merge11(gk_ps a, gk_ps b) { return gk_2(a.p1, b.p1); }
static inline gk_ps ps_sel(gk_ps a, gk_ps c, gk_ps b) { return gk_2(a.p0 >= 0.0 ? c.p0 : b.p0, a.p1 >= 0.0 ? c.p1 : b.p1); }

/* scalar single ops: ps0's result in both slots */
static inline gk_ps fadds(gk_ps a, gk_ps b) { return gk_f(gk_rs(gk_add(a.p0, b.p0))); }
static inline gk_ps fsubs(gk_ps a, gk_ps b) { return gk_f(gk_rs(gk_sub(a.p0, b.p0))); }
static inline gk_ps fmuls(gk_ps a, gk_ps c) { return gk_f(gk_rs(gk_mul(a.p0, c.p0))); }
static inline gk_ps fmadds(gk_ps a, gk_ps c, gk_ps b) { return gk_f(gk_fma1(a.p0, c.p0, b.p0)); }
static inline gk_ps fnmsubs(gk_ps a, gk_ps c, gk_ps b) { return gk_f(gk_neg_num(gk_fms1(a.p0, c.p0, b.p0))); }
static inline gk_ps frsp(gk_ps a) { return gk_f(gk_rs(a.p0)); }
static inline gk_ps fres(gk_ps b) { return gk_f((double)gekko_fres((float)b.p0)); }
/* double ops: ps0 only */
static inline gk_ps frsqrte(gk_ps d, gk_ps b) { d.p0 = gekko_frsqrte(b.p0); return d; }
static inline gk_ps fmul(gk_ps d, gk_ps a, gk_ps c) { d.p0 = gk_dmul(a.p0, c.p0); return d; }
static inline gk_ps fnmsub(gk_ps d, gk_ps a, gk_ps c, gk_ps b) {
    double r;
    if (a.p0 != a.p0) r = a.p0;
    else if (b.p0 != b.p0) r = b.p0;
    else if (c.p0 != c.p0) r = c.p0;
    else {
        r = __builtin_fma(a.p0, c.p0, -b.p0);
        if (r != r) r = gk_dnan();
    }
    d.p0 = -r;
    return d;
}

#define GK_Z {0.0, 0.0}

/* ---- vec.c ---- */
static inline void gk_PSVECAdd(const float* v1, const float* v2, float* ret) {
    gk_ps f2 = gk_l(v1, 0), f4 = gk_l(v2, 0), f6 = ps_add(f2, f4);
    gk_st(ret, f6, 0);
    gk_ps f3 = gk_l(v1 + 2, 1), f5 = gk_l(v2 + 2, 1), f7 = ps_add(f3, f5);
    gk_st(ret + 2, f7, 1);
}
static inline void gk_PSVECSubtract(const float* v1, const float* v2, float* ret) {
    gk_ps f2 = gk_l(v1, 0), f4 = gk_l(v2, 0), f6 = ps_sub(f2, f4);
    gk_st(ret, f6, 0);
    gk_ps f3 = gk_l(v1 + 2, 1), f5 = gk_l(v2 + 2, 1), f7 = ps_sub(f3, f5);
    gk_st(ret + 2, f7, 1);
}
static inline void gk_PSVECScale(const float* src, float* dst, float scale) {
    gk_ps f1 = gk_f(scale);
    gk_ps f0 = gk_l(src, 0), f2 = gk_l(src + 2, 1);
    f0 = ps_muls0(f0, f1);
    gk_st(dst, f0, 0);
    f0 = ps_muls0(f2, f1);
    gk_st(dst + 2, f0, 1);
}
static inline void gk_PSVECNormalize(const float* v1, float* ret) {
    gk_ps half = gk_f(0.5), three = gk_f(3.0);
    gk_ps xx_zz, xx_yy, square_sum, ret_sqrt = GK_Z, n_0, n_1;
    gk_ps f2 = gk_l(v1, 0);
    xx_yy = ps_mul(f2, f2);
    gk_ps f3 = gk_l(v1 + 2, 1);
    xx_zz = ps_madd(f3, f3, xx_yy);
    square_sum = ps_sum0(xx_zz, f3, xx_yy);
    ret_sqrt = frsqrte(ret_sqrt, square_sum);
    n_0 = fmuls(ret_sqrt, ret_sqrt);
    n_1 = fmuls(ret_sqrt, half);
    n_0 = fnmsubs(n_0, square_sum, three);
    ret_sqrt = fmuls(n_0, n_1);
    f2 = ps_muls0(f2, ret_sqrt);
    gk_st(ret, f2, 0);
    f3 = ps_muls0(f3, ret_sqrt);
    gk_st(ret + 2, f3, 1);
}
static inline float gk_PSVECSquareMag(const float* v) {
    gk_ps f0 = gk_l(v, 0);
    f0 = ps_mul(f0, f0);
    gk_ps f1 = gk_lfs(v + 2);
    f1 = ps_madd(f1, f1, f0);
    f1 = ps_sum0(f1, f0, f0);
    return (float)f1.p0;
}
static inline float gk_PSVECMag(const float* v) {
    gk_ps c_half = gk_f(0.5), c_three, c_zero, rmag = GK_Z, nwork0, nwork1;
    gk_ps vxy = gk_l(v, 0);
    vxy = ps_mul(vxy, vxy);
    gk_ps vzz = gk_lfs(v + 2);
    c_zero = fsubs(c_half, c_half);
    gk_ps sqmag = ps_madd(vzz, vzz, vxy);
    sqmag = ps_sum0(sqmag, vxy, vxy);
    if (sqmag.p0 == c_zero.p0) return (float)sqmag.p0;
    rmag = frsqrte(rmag, sqmag);
    c_three = gk_f(3.0);
    nwork0 = fmuls(rmag, rmag);
    nwork1 = fmuls(rmag, c_half);
    nwork0 = fnmsubs(nwork0, sqmag, c_three);
    rmag = fmuls(nwork0, nwork1);
    sqmag = fmuls(sqmag, rmag);
    return (float)sqmag.p0;
}
static inline float gk_PSVECDotProduct(const float* v1, const float* v2) {
    gk_ps f2 = gk_l(v1 + 1, 0), f3 = gk_l(v2 + 1, 0);
    f2 = ps_mul(f2, f3);
    gk_ps f5 = gk_l(v1, 0), f4 = gk_l(v2, 0);
    f3 = ps_madd(f5, f4, f2);
    gk_ps f1 = ps_sum0(f3, f2, f2);
    return (float)f1.p0;
}
static inline void gk_PSVECCrossProduct(const float* a, const float* b, float* axb) {
    gk_ps f1 = gk_l(b, 0), f2 = gk_lfs(a + 2), f0 = gk_l(a, 0);
    gk_ps f6 = ps_merge10(f1, f1), f3 = gk_lfs(b + 2);
    gk_ps f4 = ps_mul(f1, f2), f7 = ps_muls0(f1, f0);
    gk_ps f5 = ps_msub(f0, f3, f4), f8 = ps_msub(f0, f6, f7);
    gk_ps f9 = ps_merge11(f5, f5), f10 = ps_merge01(f5, f8);
    gk_st(axb, f9, 1);
    f10 = ps_neg(f10);
    gk_st(axb + 1, f10, 0);
}
static inline float gk_PSVECSquareDistance(const float* a, const float* b) {
    gk_ps f0 = gk_l(a + 1, 0), f1 = gk_l(b + 1, 0), f2 = ps_sub(f0, f1);
    f0 = gk_l(a, 0);
    f1 = gk_l(b, 0);
    f2 = ps_mul(f2, f2);
    f0 = ps_sub(f0, f1);
    f1 = ps_madd(f0, f0, f2);
    f1 = ps_sum0(f1, f2, f2);
    return (float)f1.p0;
}
static inline float gk_PSVECDistance(const float* a, const float* b) {
    gk_ps v0yz = gk_l(a + 1, 0), v1yz = gk_l(b + 1, 0), dyz = ps_sub(v0yz, v1yz);
    gk_ps v0xy = gk_l(a, 0), v1xy = gk_l(b, 0);
    dyz = ps_mul(dyz, dyz);
    gk_ps dxy = ps_sub(v0xy, v1xy);
    gk_ps c_half = gk_f(0.5), c_three, rdist = GK_Z, nwork0, nwork1;
    gk_ps sqdist = ps_madd(dxy, dxy, dyz);
    gk_ps c_zero = fsubs(c_half, c_half);
    sqdist = ps_sum0(sqdist, dyz, dyz);
    if (c_zero.p0 == sqdist.p0) return (float)sqdist.p0;
    c_three = gk_f(3.0);
    rdist = frsqrte(rdist, sqdist);
    nwork0 = fmuls(rdist, rdist);
    nwork1 = fmuls(rdist, c_half);
    nwork0 = fnmsubs(nwork0, sqdist, c_three);
    rdist = fmuls(nwork0, nwork1);
    sqdist = fmuls(sqdist, rdist);
    return (float)sqdist.p0;
}

/* ---- mtx.c (Mtx = float[3][4], as 12 floats) ---- */
static inline void gk_PSMTXIdentity(float* m) {
    gk_ps zero_c = gk_f(0.0), one_c = gk_f(1.0);
    gk_st(m + 2, zero_c, 0);
    gk_ps c_01 = ps_merge01(zero_c, one_c);
    gk_st(m + 6, zero_c, 0);
    gk_ps c_10 = ps_merge10(one_c, zero_c);
    gk_st(m + 8, zero_c, 0);
    gk_st(m + 4, c_01, 0);
    gk_st(m + 0, c_10, 0);
    gk_st(m + 10, c_10, 0);
}
static inline void gk_PSMTXCopy(const float* src, float* dst) {
    for (int i = 0; i < 12; i += 2) gk_st(dst + i, gk_l(src + i, 0), 0);
}
static const float gk_Unit01[2] = {0.0f, 1.0f}; /* mtx.c Unit01 */
static inline void gk_PSMTXConcat(const float* mA, const float* mB, float* mAB) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13, f14, f15, f31;
    f0 = gk_l(mA + 0, 0);
    f6 = gk_l(mB + 0, 0);
    f7 = gk_l(mB + 2, 0);
    f8 = gk_l(mB + 4, 0);
    f12 = ps_muls0(f6, f0);
    f2 = gk_l(mA + 4, 0);
    f13 = ps_muls0(f7, f0);
    f31 = gk_l(gk_Unit01, 0);
    f14 = ps_muls0(f6, f2);
    f9 = gk_l(mB + 6, 0);
    f15 = ps_muls0(f7, f2);
    f1 = gk_l(mA + 2, 0);
    f12 = ps_madds1(f8, f0, f12);
    f3 = gk_l(mA + 6, 0);
    f14 = ps_madds1(f8, f2, f14);
    f10 = gk_l(mB + 8, 0);
    f13 = ps_madds1(f9, f0, f13);
    f11 = gk_l(mB + 10, 0);
    f15 = ps_madds1(f9, f2, f15);
    f4 = gk_l(mA + 8, 0);
    f5 = gk_l(mA + 10, 0);
    f12 = ps_madds0(f10, f1, f12);
    f13 = ps_madds0(f11, f1, f13);
    f14 = ps_madds0(f10, f3, f14);
    f15 = ps_madds0(f11, f3, f15);
    gk_st(mAB + 0, f12, 0);
    f2 = ps_muls0(f6, f4);
    f13 = ps_madds1(f31, f1, f13);
    f0 = ps_muls0(f7, f4);
    gk_st(mAB + 4, f14, 0);
    f15 = ps_madds1(f31, f3, f15);
    gk_st(mAB + 2, f13, 0);
    f2 = ps_madds1(f8, f4, f2);
    f0 = ps_madds1(f9, f4, f0);
    f2 = ps_madds0(f10, f5, f2);
    gk_st(mAB + 6, f15, 0);
    f0 = ps_madds0(f11, f5, f0);
    gk_st(mAB + 8, f2, 0);
    f0 = ps_madds1(f31, f5, f0);
    gk_st(mAB + 10, f0, 0);
}
static inline void gk_PSMTXTranspose(const float* src, float* xPose) {
    gk_ps c_zero = gk_f(0.0), row0a, row1a, row0b, row1b, trns0, trns1, trns2;
    row0a = gk_l(src + 0, 0);
    gk_stfs(xPose + 11, c_zero);
    row1a = gk_l(src + 4, 0);
    trns0 = ps_merge00(row0a, row1a);
    row0b = gk_l(src + 2, 1);
    trns1 = ps_merge11(row0a, row1a);
    row1b = gk_l(src + 6, 1);
    gk_st(xPose + 0, trns0, 0);
    row0a = gk_l(src + 8, 0);
    trns2 = ps_merge00(row0b, row1b);
    gk_st(xPose + 4, trns1, 0);
    trns0 = ps_merge00(row0a, c_zero);
    gk_st(xPose + 8, trns2, 0);
    trns1 = ps_merge10(row0a, c_zero);
    gk_st(xPose + 2, trns0, 0);
    row0b = gk_lfs(src + 10);
    gk_st(xPose + 6, trns1, 0);
    gk_stfs(xPose + 10, row0b);
}
static inline uint32_t gk_PSMTXInverse(const float* src, float* inv) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
    f0 = gk_l(src + 0, 1);
    f1 = gk_l(src + 1, 0);
    f2 = gk_l(src + 4, 1);
    f6 = ps_merge10(f1, f0);
    f3 = gk_l(src + 5, 0);
    f4 = gk_l(src + 8, 1);
    f7 = ps_merge10(f3, f2);
    f5 = gk_l(src + 9, 0);
    f11 = ps_mul(f3, f6);
    f13 = ps_mul(f5, f7);
    f8 = ps_merge10(f5, f4);
    f11 = ps_msub(f1, f7, f11);
    f12 = ps_mul(f1, f8);
    f13 = ps_msub(f3, f8, f13);
    f10 = ps_mul(f3, f4);
    f12 = ps_msub(f5, f6, f12);
    f9 = ps_mul(f0, f5);
    f8 = ps_mul(f1, f2);
    f6 = ps_sub(f6, f6);
    f10 = ps_msub(f2, f5, f10);
    f7 = ps_mul(f0, f13);
    f9 = ps_msub(f1, f4, f9);
    f7 = ps_madd(f2, f12, f7);
    f8 = ps_msub(f0, f3, f8);
    f7 = ps_madd(f4, f11, f7);
    if (f7.p0 == f6.p0) return 0; /* ps_cmpo0 cr0, fp7, fp6; bne _regular */
    f0 = fres(f7);
    f6 = ps_add(f0, f0);
    f5 = ps_mul(f0, f0);
    f0 = ps_nmsub(f7, f5, f6);
    f1 = gk_lfs(src + 3);
    f13 = ps_muls0(f13, f0);
    f2 = gk_lfs(src + 7);
    f12 = ps_muls0(f12, f0);
    f3 = gk_lfs(src + 11);
    f11 = ps_muls0(f11, f0);
    f5 = ps_merge00(f13, f12);
    f10 = ps_muls0(f10, f0);
    f4 = ps_merge11(f13, f12);
    f9 = ps_muls0(f9, f0);
    gk_st(inv + 0, f5, 0);
    f6 = ps_mul(f13, f1);
    gk_st(inv + 4, f4, 0);
    f8 = ps_muls0(f8, f0);
    f6 = ps_madd(f12, f2, f6);
    gk_st(inv + 8, f10, 1);
    f6 = ps_nmadd(f11, f3, f6);
    gk_st(inv + 9, f9, 1);
    f7 = ps_mul(f10, f1);
    f5 = ps_merge00(f11, f6);
    gk_st(inv + 10, f8, 1);
    f4 = ps_merge11(f11, f6);
    gk_st(inv + 2, f5, 0);
    f7 = ps_madd(f9, f2, f7);
    gk_st(inv + 6, f4, 0);
    f7 = ps_nmadd(f8, f3, f7);
    gk_st(inv + 11, f7, 1);
    return 1;
}
static inline void gk_PSMTXRotTrig(float* m, char axis, float sinA, float cosA) {
    gk_ps sinB = frsp(gk_f(sinA)), cosB = frsp(gk_f(cosA));
    gk_ps fc0 = gk_f(0.0), fc1 = gk_f(1.0), nsinA, fw0, fw1, fw2, fw3;
    const unsigned ax = (unsigned)(unsigned char)axis | 0x20;
    nsinA = ps_neg(sinB);
    if (ax == 'x') {
        gk_st(m + 0, fc1, 1);
        gk_st(m + 1, fc0, 0);
        fw0 = ps_merge00(sinB, cosB);
        gk_st(m + 3, fc0, 0);
        fw1 = ps_merge00(cosB, nsinA);
        gk_st(m + 7, fc0, 0);
        gk_st(m + 11, fc0, 1);
        gk_st(m + 9, fw0, 0);
        gk_st(m + 5, fw1, 0);
    } else if (ax == 'y') {
        fw0 = ps_merge00(cosB, fc0);
        fw1 = ps_merge00(fc0, fc1);
        gk_st(m + 6, fc0, 0);
        gk_st(m + 0, fw0, 0);
        fw2 = ps_merge00(nsinA, fc0);
        fw3 = ps_merge00(sinB, fc0);
        gk_st(m + 10, fw0, 0);
        gk_st(m + 4, fw1, 0);
        gk_st(m + 2, fw3, 0);
        gk_st(m + 8, fw2, 0);
    } else if (ax == 'z') {
        gk_st(m + 2, fc0, 0);
        fw0 = ps_merge00(sinB, cosB);
        fw2 = ps_merge00(cosB, nsinA);
        gk_st(m + 6, fc0, 0);
        gk_st(m + 8, fc0, 0);
        fw1 = ps_merge00(fc1, fc0);
        gk_st(m + 4, fw0, 0);
        gk_st(m + 0, fw2, 0);
        gk_st(m + 10, fw1, 0);
    }
}
static inline void gk___PSMTXRotAxisRadInternal(float sT_, float cT_, float* m, const float* axis) {
    gk_ps sT = gk_f(sT_), cT = gk_f(cT_), tT, fc0, tmp0, tmp1, tmp2, tmp3, tmp4, tmp5 = GK_Z, tmp6, tmp7, tmp8, tmp9;
    tmp9 = gk_f(0.5);
    tmp8 = gk_f(3.0);
    cT = frsp(cT);
    tmp0 = gk_l(axis, 0);
    sT = frsp(sT);
    tmp1 = gk_lfs(axis + 2);
    tmp2 = ps_mul(tmp0, tmp0);
    tmp7 = fadds(tmp9, tmp9);
    tmp3 = ps_madd(tmp1, tmp1, tmp2);
    fc0 = fsubs(tmp9, tmp9);
    tmp4 = ps_sum0(tmp3, tmp1, tmp2);
    tT = fsubs(tmp7, cT);
    tmp5 = frsqrte(tmp5, tmp4);
    tmp2 = fmuls(tmp5, tmp5);
    tmp3 = fmuls(tmp5, tmp9);
    tmp2 = fnmsubs(tmp2, tmp4, tmp8);
    tmp5 = fmuls(tmp2, tmp3);
    cT = ps_merge00(cT, cT);
    tmp0 = ps_muls0(tmp0, tmp5);
    tmp1 = ps_muls0(tmp1, tmp5);
    tmp4 = ps_muls0(tmp0, tT);
    tmp9 = ps_muls0(tmp0, sT);
    tmp5 = ps_muls0(tmp1, tT);
    tmp3 = ps_muls1(tmp4, tmp0);
    tmp2 = ps_muls0(tmp4, tmp0);
    tmp4 = ps_muls0(tmp4, tmp1);
    tmp6 = fnmsubs(tmp1, sT, tmp3);
    tmp7 = fmadds(tmp1, sT, tmp3);
    tmp0 = ps_neg(tmp9);
    tmp8 = ps_sum0(tmp4, fc0, tmp9);
    tmp2 = ps_sum0(tmp2, tmp6, cT);
    tmp3 = ps_sum1(cT, tmp7, tmp3);
    tmp6 = ps_sum0(tmp0, fc0, tmp4);
    gk_st(m + 2, tmp8, 0);
    tmp0 = ps_sum0(tmp4, tmp4, tmp0);
    gk_st(m + 0, tmp2, 0);
    tmp5 = ps_muls0(tmp5, tmp1);
    gk_st(m + 4, tmp3, 0);
    tmp4 = ps_sum1(tmp9, tmp0, tmp4);
    gk_st(m + 6, tmp6, 0);
    tmp5 = ps_sum0(tmp5, fc0, cT);
    gk_st(m + 8, tmp4, 0);
    gk_st(m + 10, tmp5, 0);
}
static inline void gk_PSMTXTrans(float* m, float xT, float yT, float zT) {
    gk_ps c0 = gk_f(0.0), c1 = gk_f(1.0);
    gk_stfs(m + 3, gk_f(xT));
    gk_stfs(m + 7, gk_f(yT));
    gk_st(m + 1, c0, 0);
    gk_st(m + 8, c0, 0);
    gk_stfs(m + 4, c0);
    gk_stfs(m + 5, c1);
    gk_stfs(m + 6, c0);
    gk_stfs(m + 10, c1);
    gk_stfs(m + 11, gk_f(zT));
    gk_stfs(m + 0, c1);
}
static inline void gk_PSMTXTransApply(const float* src, float* dst, float xT_, float yT_, float zT_) {
    gk_ps xT = gk_f(xT_), yT = gk_f(yT_), zT = gk_f(zT_), f4, f5, f6, f7, f8, f9;
    f4 = gk_l(src + 0, 0);
    xT = frsp(xT);
    f5 = gk_l(src + 2, 0);
    yT = frsp(yT);
    f7 = gk_l(src + 6, 0);
    zT = frsp(zT);
    f8 = gk_l(src + 10, 0);
    gk_st(dst + 0, f4, 0);
    f5 = ps_sum1(xT, f5, f5);
    f6 = gk_l(src + 4, 0);
    gk_st(dst + 2, f5, 0);
    f7 = ps_sum1(yT, f7, f7);
    f9 = gk_l(src + 8, 0);
    gk_st(dst + 4, f6, 0);
    f8 = ps_sum1(zT, f8, f8);
    gk_st(dst + 6, f7, 0);
    gk_st(dst + 8, f9, 0);
    gk_st(dst + 10, f8, 0);
}
static inline void gk_PSMTXScale(float* m, float xS, float yS, float zS) {
    gk_ps c0 = gk_f(0.0);
    gk_stfs(m + 0, gk_f(xS));
    gk_st(m + 1, c0, 0);
    gk_st(m + 3, c0, 0);
    gk_stfs(m + 5, gk_f(yS));
    gk_st(m + 6, c0, 0);
    gk_st(m + 8, c0, 0);
    gk_stfs(m + 10, gk_f(zS));
    gk_stfs(m + 11, c0);
}
static inline void gk_PSMTXScaleApply(const float* src, float* dst, float xS_, float yS_, float zS_) {
    gk_ps xS = frsp(gk_f(xS_)), yS, zS, f2, f4, f5, f6, f7, f8;
    f4 = gk_l(src + 0, 0);
    yS = frsp(gk_f(yS_));
    f5 = gk_l(src + 2, 0);
    zS = frsp(gk_f(zS_));
    f4 = ps_muls0(f4, xS);
    f6 = gk_l(src + 4, 0);
    f5 = ps_muls0(f5, xS);
    f7 = gk_l(src + 6, 0);
    f6 = ps_muls0(f6, yS);
    f8 = gk_l(src + 8, 0);
    gk_st(dst + 0, f4, 0);
    f7 = ps_muls0(f7, yS);
    f2 = gk_l(src + 10, 0);
    gk_st(dst + 2, f5, 0);
    f8 = ps_muls0(f8, zS);
    gk_st(dst + 4, f6, 0);
    f2 = ps_muls0(f2, zS);
    gk_st(dst + 6, f7, 0);
    gk_st(dst + 8, f8, 0);
    gk_st(dst + 10, f2, 0);
}
static inline void gk_PSMTXQuat(float* m, const float* q) {
    gk_ps c_zero, c_one = gk_f(1.0), c_two, scale, tmp0, tmp1, tmp2, tmp3, tmp4, tmp5, tmp6, tmp7, tmp8, tmp9;
    tmp0 = gk_l(q + 0, 0);
    tmp1 = gk_l(q + 2, 0);
    c_zero = fsubs(c_one, c_one);
    c_two = fadds(c_one, c_one);
    tmp2 = ps_mul(tmp0, tmp0);
    tmp5 = ps_merge10(tmp0, tmp0);
    tmp4 = ps_madd(tmp1, tmp1, tmp2);
    tmp3 = ps_mul(tmp1, tmp1);
    scale = ps_sum0(tmp4, tmp4, tmp4);
    tmp7 = ps_muls1(tmp5, tmp1);
    tmp9 = fres(scale);
    tmp4 = ps_sum1(tmp3, tmp4, tmp2);
    scale = ps_nmsub(scale, tmp9, c_two);
    tmp6 = ps_muls1(tmp1, tmp1);
    scale = ps_mul(tmp9, scale);
    tmp2 = ps_sum0(tmp2, tmp2, tmp2);
    scale = fmuls(scale, c_two);
    tmp8 = ps_madd(tmp0, tmp5, tmp6);
    tmp6 = ps_msub(tmp0, tmp5, tmp6);
    gk_st(m + 3, c_zero, 1);
    tmp2 = ps_nmsub(tmp2, scale, c_one);
    tmp4 = ps_nmsub(tmp4, scale, c_one);
    gk_st(m + 11, c_zero, 1);
    tmp8 = ps_mul(tmp8, scale);
    tmp6 = ps_mul(tmp6, scale);
    gk_st(m + 10, tmp2, 1);
    tmp5 = ps_madds0(tmp0, tmp1, tmp7);
    tmp1 = ps_merge00(tmp8, tmp4);
    tmp7 = ps_nmsub(tmp7, c_two, tmp5);
    tmp0 = ps_merge10(tmp4, tmp6);
    gk_st(m + 4, tmp1, 0);
    tmp5 = ps_mul(tmp5, scale);
    tmp7 = ps_mul(tmp7, scale);
    gk_st(m + 0, tmp0, 0);
    gk_st(m + 2, tmp5, 1);
    tmp3 = ps_merge10(tmp7, c_zero);
    tmp9 = ps_merge01(tmp7, tmp5);
    gk_st(m + 6, tmp3, 0);
    gk_st(m + 8, tmp9, 0);
}
static inline void gk_PSMTXReflect(float* m, const float* p, const float* n) {
    gk_ps c_one = gk_f(1.0), vn_xy, vn_z1, n2vn_xy, n2vn_z1, pdotn, tmp0, tmp1, tmp2, tmp3, tmp4, tmp5, tmp6, tmp7;
    vn_z1 = gk_l(n + 2, 1);
    vn_xy = gk_l(n + 0, 0);
    tmp0 = gk_l(p + 0, 0);
    n2vn_z1 = ps_nmadd(vn_z1, c_one, vn_z1);
    tmp1 = gk_l(p + 2, 1);
    n2vn_xy = ps_nmadd(vn_xy, c_one, vn_xy);
    tmp4 = ps_muls0(vn_xy, n2vn_z1);
    pdotn = ps_mul(n2vn_xy, tmp0);
    tmp2 = ps_muls0(vn_xy, n2vn_xy);
    pdotn = ps_sum0(pdotn, pdotn, pdotn);
    tmp3 = ps_muls1(vn_xy, n2vn_xy);
    gk_st(m + 8, tmp4, 0);
    tmp2 = ps_sum0(tmp2, tmp2, c_one);
    pdotn = ps_nmadd(n2vn_z1, tmp1, pdotn);
    tmp3 = ps_sum1(c_one, tmp3, tmp3);
    gk_st(m + 0, tmp2, 0);
    tmp5 = ps_muls0(vn_xy, pdotn);
    tmp6 = ps_merge00(n2vn_z1, pdotn);
    gk_st(m + 4, tmp3, 0);
    tmp7 = ps_merge00(tmp4, tmp5);
    tmp6 = ps_muls0(tmp6, vn_z1);
    tmp5 = ps_merge11(tmp4, tmp5);
    gk_st(m + 2, tmp7, 0);
    tmp6 = ps_sum0(tmp6, tmp6, c_one);
    gk_st(m + 6, tmp5, 0);
    gk_st(m + 10, tmp6, 0);
}

/* ---- mtxvec.c ---- */
static inline void gk_PSMTXMultVec(const float* m, const float* in, float* out) {
    gk_ps f0, f1, f2, f3, f4, f5, f6 = GK_Z, f8, f9, f10, f11, f12 = GK_Z;
    f0 = gk_l(in + 0, 0);
    f2 = gk_l(m + 0, 0);
    f1 = gk_l(in + 2, 1);
    f4 = ps_mul(f2, f0);
    f3 = gk_l(m + 2, 0);
    f5 = ps_madd(f3, f1, f4);
    f8 = gk_l(m + 4, 0);
    f6 = ps_sum0(f5, f6, f5);
    f9 = gk_l(m + 6, 0);
    f10 = ps_mul(f8, f0);
    gk_st(out + 0, f6, 1);
    f11 = ps_madd(f9, f1, f10);
    f2 = gk_l(m + 8, 0);
    f12 = ps_sum0(f11, f12, f11);
    f3 = gk_l(m + 10, 0);
    f4 = ps_mul(f2, f0);
    gk_st(out + 1, f12, 1);
    f5 = ps_madd(f3, f1, f4);
    f6 = ps_sum0(f5, f6, f5);
    gk_st(out + 2, f6, 1);
}
static inline void gk_PSMTXMultVecArray(const float* m, const float* srcBase, float* dstBase, uint32_t count) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
    f13 = gk_l(m + 0, 0);
    f12 = gk_l(m + 4, 0);
    uint32_t ctr = count - 1;
    f11 = gk_l(m + 2, 0);
    f0 = ps_merge00(f13, f12);
    dstBase -= 1;
    f10 = gk_l(m + 6, 0);
    f1 = ps_merge11(f13, f12);
    f4 = gk_l(m + 8, 0);
    f2 = ps_merge00(f11, f10);
    f5 = gk_l(m + 10, 0);
    f3 = ps_merge11(f11, f10);
    f6 = gk_l(srcBase + 0, 0);
    srcBase += 2;
    f7 = gk_l(srcBase, 1); /* psq_lu f7, 8(srcBase), 1, 0 */
    f8 = ps_madds0(f0, f6, f3);
    f9 = ps_mul(f4, f6);
    f8 = ps_madds1(f1, f6, f8);
    f10 = ps_madd(f5, f7, f9);
    do { /* mtctr count - 1; bdnz: the loop body runs count - 1 times (ctr 0 wraps: 2^32) */
        srcBase += 1;
        f6 = gk_l(srcBase, 0);
        f12 = ps_madds0(f2, f7, f8);
        srcBase += 2;
        f7 = gk_l(srcBase, 1);
        f13 = ps_sum0(f10, f9, f10);
        f8 = ps_madds0(f0, f6, f3);
        f9 = ps_mul(f4, f6);
        dstBase += 1;
        gk_st(dstBase, f12, 0);
        f8 = ps_madds1(f1, f6, f8);
        dstBase += 2;
        gk_st(dstBase, f13, 1);
        f10 = ps_madd(f5, f7, f9);
    } while (--ctr != 0);
    f12 = ps_madds0(f2, f7, f8);
    f13 = ps_sum0(f10, f9, f10);
    dstBase += 1;
    gk_st(dstBase, f12, 0);
    dstBase += 2;
    gk_st(dstBase, f13, 1);
}
static inline void gk_PSMTXMultVecSR(const float* mtx, const float* in, float* out) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
    f0 = gk_l(mtx + 0, 0);
    f6 = gk_l(in + 0, 0);
    f2 = gk_l(mtx + 4, 0);
    f8 = ps_mul(f0, f6);
    f4 = gk_l(mtx + 8, 0);
    f10 = ps_mul(f2, f6);
    f7 = gk_l(in + 2, 1);
    f12 = ps_mul(f4, f6);
    f3 = gk_l(mtx + 6, 0);
    f8 = ps_sum0(f8, f8, f8);
    f5 = gk_l(mtx + 10, 0);
    f10 = ps_sum0(f10, f10, f10);
    f1 = gk_l(mtx + 2, 0);
    f12 = ps_sum0(f12, f12, f12);
    f9 = ps_madd(f1, f7, f8);
    gk_st(out + 0, f9, 1);
    f11 = ps_madd(f3, f7, f10);
    gk_st(out + 1, f11, 1);
    f13 = ps_madd(f5, f7, f12);
    gk_st(out + 2, f13, 1);
}

/* ---- mtx44.c, mtx44vec.c (Mtx44 = float[4][4], as 16 floats) ---- */
static inline void gk_PSMTX44Identity(float* m) {
    gk_ps c1 = gk_f(1.0), c0 = gk_f(0.0);
    gk_stfs(m + 0, c1);
    gk_st(m + 1, c0, 0);
    gk_st(m + 3, c0, 0);
    gk_stfs(m + 5, c1);
    gk_st(m + 6, c0, 0);
    gk_st(m + 8, c0, 0);
    gk_stfs(m + 10, c1);
    gk_st(m + 11, c0, 0);
    gk_st(m + 13, c0, 0);
    gk_stfs(m + 15, c1);
}
static inline void gk_PSMTX44Copy(const float* src, float* dst) {
    for (int i = 0; i < 16; i += 2) gk_st(dst + i, gk_l(src + i, 0), 0);
}
static inline void gk_PSMTX44Concat(const float* a, const float* b, float* ab) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13;
    f0 = gk_l(a + 0, 0);
    f2 = gk_l(b + 0, 0);
    f6 = ps_muls0(f2, f0);
    f3 = gk_l(b + 4, 0);
    f4 = gk_l(b + 8, 0);
    f6 = ps_madds1(f3, f0, f6);
    f1 = gk_l(a + 2, 0);
    f5 = gk_l(b + 12, 0);
    f6 = ps_madds0(f4, f1, f6);
    f0 = gk_l(a + 4, 0);
    f6 = ps_madds1(f5, f1, f6);
    f1 = gk_l(a + 6, 0);
    f8 = ps_muls0(f2, f0);
    f8 = ps_madds1(f3, f0, f8);
    f0 = gk_l(a + 8, 0);
    f8 = ps_madds0(f4, f1, f8);
    f8 = ps_madds1(f5, f1, f8);
    f1 = gk_l(a + 10, 0);
    f10 = ps_muls0(f2, f0);
    f10 = ps_madds1(f3, f0, f10);
    f0 = gk_l(a + 12, 0);
    f10 = ps_madds0(f4, f1, f10);
    f10 = ps_madds1(f5, f1, f10);
    f1 = gk_l(a + 14, 0);
    f12 = ps_muls0(f2, f0);
    f2 = gk_l(b + 2, 0);
    f12 = ps_madds1(f3, f0, f12);
    f0 = gk_l(a + 0, 0);
    f12 = ps_madds0(f4, f1, f12);
    f3 = gk_l(b + 6, 0);
    f12 = ps_madds1(f5, f1, f12);
    f1 = gk_l(a + 2, 0);
    f7 = ps_muls0(f2, f0);
    f4 = gk_l(b + 10, 0);
    f7 = ps_madds1(f3, f0, f7);
    f5 = gk_l(b + 14, 0);
    f7 = ps_madds0(f4, f1, f7);
    f0 = gk_l(a + 4, 0);
    f7 = ps_madds1(f5, f1, f7);
    f1 = gk_l(a + 6, 0);
    f9 = ps_muls0(f2, f0);
    gk_st(ab + 0, f6, 0);
    f9 = ps_madds1(f3, f0, f9);
    f0 = gk_l(a + 8, 0);
    f9 = ps_madds0(f4, f1, f9);
    gk_st(ab + 4, f8, 0);
    f9 = ps_madds1(f5, f1, f9);
    f1 = gk_l(a + 10, 0);
    f11 = ps_muls0(f2, f0);
    gk_st(ab + 8, f10, 0);
    f11 = ps_madds1(f3, f0, f11);
    f0 = gk_l(a + 12, 0);
    f11 = ps_madds0(f4, f1, f11);
    gk_st(ab + 12, f12, 0);
    f11 = ps_madds1(f5, f1, f11);
    f1 = gk_l(a + 14, 0);
    f13 = ps_muls0(f2, f0);
    gk_st(ab + 2, f7, 0);
    f13 = ps_madds1(f3, f0, f13);
    gk_st(ab + 6, f9, 0);
    f13 = ps_madds0(f4, f1, f13);
    gk_st(ab + 10, f11, 0);
    f13 = ps_madds1(f5, f1, f13);
    gk_st(ab + 14, f13, 0);
}
static inline void gk_PSMTX44MultVec(const float* m, const float* src, float* dst) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f12, f13;
    f0 = gk_l(src + 0, 0);
    f2 = gk_l(m + 12, 0);
    f1 = gk_l(src + 2, 1);
    f4 = ps_mul(f0, f2);
    f3 = gk_l(m + 14, 0);
    f5 = ps_madd(f1, f3, f4);
    f12 = ps_merge11(f1, f1);
    f13 = ps_sum0(f5, f5, f5);
    f4 = gk_l(m + 0, 0);
    f13 = ps_merge00(f13, f13);
    f5 = gk_l(m + 2, 0);
    f13 = ps_div(f12, f13);
    f6 = gk_l(m + 4, 0);
    f7 = gk_l(m + 6, 0);
    f8 = gk_l(m + 8, 0);
    f9 = gk_l(m + 10, 0);
    f4 = ps_mul(f0, f4);
    f2 = ps_madd(f1, f5, f4);
    f6 = ps_mul(f0, f6);
    f3 = ps_madd(f1, f7, f6);
    f8 = ps_mul(f0, f8);
    f2 = ps_sum0(f2, f2, f2);
    f9 = ps_madd(f1, f9, f8);
    f2 = ps_sum1(f3, f2, f3);
    f3 = ps_sum0(f9, f9, f9);
    f2 = ps_mul(f2, f13);
    gk_st(dst + 0, f2, 0);
    f3 = ps_mul(f3, f13);
    gk_st(dst + 2, f3, 1);
}

/* ---- quat.c (Quaternion = x, y, z, w) ---- */
static inline void gk_PSQUATMultiply(const float* a, const float* b, float* ab) {
    gk_ps f0, f1, f2, f3, f4, f5, f6, f7, f8;
    f0 = gk_l(a + 0, 0);
    f1 = gk_l(a + 2, 0);
    f2 = gk_l(b + 0, 0);
    f5 = ps_neg(f0);
    f3 = gk_l(b + 2, 0);
    f6 = ps_neg(f1);
    f4 = ps_merge01(f5, f0);
    f7 = ps_muls0(f1, f2);
    f5 = ps_muls0(f5, f2);
    f1 = ps_merge01(f6, f1);
    f8 = ps_muls1(f4, f2);
    f7 = ps_madds0(f4, f3, f7);
    f2 = ps_muls1(f1, f2);
    f5 = ps_madds0(f1, f3, f5);
    f8 = ps_madds1(f6, f3, f8);
    f7 = ps_merge10(f7, f7);
    f2 = ps_madds1(f0, f3, f2);
    f5 = ps_merge10(f5, f5);
    f7 = ps_add(f7, f2);
    gk_st(ab + 0, f7, 0);
    f5 = ps_sub(f5, f8);
    gk_st(ab + 2, f5, 0);
}
static inline void gk_PSQUATNormalize(const float* src, float* unit) {
    gk_ps vv1, vv2, vv3, vv4 = GK_Z, vv5, vv6, vv7 = GK_Z, vv8 = GK_Z;
    gk_ps vv9 = gk_f((double)0.00001f), vvA = gk_f(0.5), vvB = gk_f(3.0);
    vv1 = gk_l(src + 0, 0);
    vv3 = ps_mul(vv1, vv1);
    vv2 = gk_l(src + 2, 0);
    vv6 = ps_sub(vv9, vv9);
    vv3 = ps_madd(vv2, vv2, vv3);
    vv3 = ps_sum0(vv3, vv3, vv3);
    vv4 = frsqrte(vv4, vv3);
    vv5 = ps_sub(vv3, vv9);
    vv7 = fmul(vv7, vv4, vv4);
    vv8 = fmul(vv8, vv4, vvA);
    vv7 = fnmsub(vv7, vv7, vv3, vvB);
    vv4 = fmul(vv4, vv7, vv8);
    vv4 = ps_sel(vv5, vv4, vv6);
    vv1 = ps_muls0(vv1, vv4);
    vv2 = ps_muls0(vv2, vv4);
    gk_st(unit + 0, vv1, 0);
    gk_st(unit + 2, vv2, 0);
}

#undef GK_Z
#endif /* FFCC_PORT_GEKKO_PSMATH_H */
