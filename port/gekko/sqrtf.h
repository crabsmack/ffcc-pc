/* port/gekko/sqrtf.h: the game's sqrtf as retail runs it.
 *
 * MWCC inlines MSL's `extern inline float sqrtf` (game/include/math.h, the `__MWERKS__` branch, USA
 * variant) at every call: frsqrte, three Newton steps in double, then (float)(x * guess). The retail
 * asm of every game unit that calls sqrtf has that sequence (maphit FindIntersection 0x80026DEC:
 *   frsqrte g, x
 *   3 x { fmul t, g, g ; fmul g, 0.5, g ; fnmsub t, x, t, 3.0 ; fmul g, g, t }
 *   fmul r, x, g ; frsp r
 * and the same in gobject, partyobj, math, monobj_boss, p_light, wind, pppColum, cflat_runtime2).
 * The port compiled `sqrtf` to the host's correctly rounded vsqrtss. The two can differ when the
 * Newton result, which starts from the Gekko's estimate, lands on the other side of a single's
 * rounding midpoint (inferred; no corpus row has shown it yet). Measured 2026-11-30 (debug, every
 * scenario): this file alone leaves every first divergence where it was; shop_smith 2,190 and
 * save_load 5,025 were maphit's radialA contraction (maphit.cpp FindIntersection), not sqrtf.
 *
 * The estimate is the measured model (port/gekko/frsqrte.h); the double ops are IEEE double (the
 * Gekko's fmul has no operand rounding in double precision); fnmsub is one fused rounding,
 * -(x * t - 3.0) == fma(-x, t, 3.0). x <= 0 follows the USA inline: x < 0 -> NAN, NaN -> NAN,
 * else x (+-0, and the infinities never reach it: +inf > 0 takes the Newton path as retail does).
 */
#ifndef FFCC_PORT_GEKKO_SQRTF_H
#define FFCC_PORT_GEKKO_SQRTF_H

#include "frsqrte.h"

static inline float gekko_sqrtf_nan(void) {
    const uint32_t b = 0x7FFFFFFFu; /* MSL's __float_nan (float.c) */
    float f;
    __builtin_memcpy(&f, &b, 4);
    return f;
}

/* One Newton step as the asm has it: fmul t, g, g ; fmul g, 0.5, g ; fnmsub t, x, t, 3.0 ; fmul g, g, t.
 * gekko_sqrtf writes its three steps out, as the retail inline does (no loop): tools/port/fma_scan.py counts
 * the port's fused ops per function at -O0, where a loop's body is counted once. */
static inline double gekko_sqrtf_step(double xd, double guess) {
    const double t = guess * guess;
    const double half_guess = 0.5 * guess;
    const double u = __builtin_fma(-xd, t, 3.0);
    return half_guess * u;
}

static inline float gekko_sqrtf(float x) {
    if (x > 0.0f) {
        const double xd = (double)x;
        double guess = gekko_frsqrte(xd);
        guess = gekko_sqrtf_step(xd, guess);
        guess = gekko_sqrtf_step(xd, guess);
        guess = gekko_sqrtf_step(xd, guess);
        return (float)(xd * guess);
    }
    if ((double)x < 0.0) {
        return gekko_sqrtf_nan();
    }
    {
        uint32_t b;
        __builtin_memcpy(&b, &x, 4);
        if ((b & 0x7F800000u) == 0x7F800000u && (b & 0x007FFFFFu) != 0) {
            return gekko_sqrtf_nan();
        }
    }
    return x;
}

/* The SDK's sqrtf (game/include/dolphin/math.h, the __MWERKS__ branch) inlined where the source
 * says `#pragma fp_contract off` (src/mtx/quat.c C_QUATMtx; retail 0x80185F98): the same three
 * Newton steps, unfused,
 *   fmul t, g, g ; fmul g, 0.5, g ; fmul t, x, t ; fsub t, 3.0, t ; fmul g, g, t
 * then fmul, frsp (the volatile float y), and x itself for x <= 0 (that header returns x, MSL's
 * math.h returns NAN for x < 0). One operation per statement, so -ffp-contract=on cannot fuse. */
static inline float gekko_sqrtf_sdk_unfused(float x) {
    if (x > 0.0f) {
        const double xd = (double)x;
        double guess = gekko_frsqrte(xd);
        for (int i = 0; i < 3; ++i) {
            double t = guess * guess;
            const double half_guess = 0.5 * guess;
            t = xd * t;
            t = 3.0 - t;
            guess = half_guess * t;
        }
        const double r = xd * guess;
        return (float)r;
    }
    return x;
}

#endif /* FFCC_PORT_GEKKO_SQRTF_H */
