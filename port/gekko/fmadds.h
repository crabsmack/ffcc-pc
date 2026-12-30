/* port/gekko/fmadds.h: the Gekko's fused multiply-add (fmadds, ps_madd, ps_madds0/1) as the oracle,
 * Dolphin 2609b, computes it: the one model for ps.h's madd() and axfx.h's kernels.
 *
 *   a*c + b rounded ONCE to single. Dolphin 2609b's Core.AccurateFmadds (default true:
 *   MainSettings.cpp; Jit64 fmaddXX, the interpreter alike) computes the double FMA and, when the
 *   double lands exactly on a single-precision tie (its low 29 fraction bits are 0x10000000),
 *   moves it one double ulp towards the exact value using the sum's exact error (2Sum), so the
 *   final rounding to single goes the way a single rounding of the exact value would. It differs
 *   from plain double rounding ((float)((double)a * c + b)) only on those ties, and from the
 *   hardware only when the single result is subnormal (the tie test looks at the bit position of
 *   a normal single).
 *
 * Plain C (valid C++ too), no intrinsics, so -ffp-contract never matters: a, c, b are singles, so
 * a*c is exact in double, and the one double sum's error is recovered exactly by 2Sum.
 */
#ifndef FFCC_PORT_GEKKO_FMADDS_H
#define FFCC_PORT_GEKKO_FMADDS_H

#include <stdint.h>

static inline uint64_t gekko_fmadds_dbits(double d) {
    uint64_t u;
    __builtin_memcpy(&u, &d, 8);
    return u;
}
static inline double gekko_fmadds_dfrom(uint64_t u) {
    double d;
    __builtin_memcpy(&d, &u, 8);
    return d;
}

static inline float gekko_fmadds(float a, float c, float b) {
    const double p = (double)a * (double)c; /* exact */
    const double bd = (double)b;
    double r = p + bd;
    const uint64_t u = gekko_fmadds_dbits(r);
    if ((u & 0x1FFFFFFFull) == 0x10000000ull) { /* a single-precision tie: which side is exact? */
        const double bv = r - p;                /* 2Sum (Moller, Knuth): err = (p + b) - r exactly */
        const double av = r - bv;
        const double err = (p - av) + (bd - bv);
        if (err != 0.0) r = gekko_fmadds_dfrom(((err > 0.0) == (r > 0.0)) ? u + 1 : u - 1);
    }
    return (float)r;
}

#endif /* FFCC_PORT_GEKKO_FMADDS_H */
