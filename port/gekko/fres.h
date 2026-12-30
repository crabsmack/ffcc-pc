/* port/gekko/fres.h: the Gekko's fres (reciprocal estimate, single precision) as the oracle computes
 * it, for the C translation of the SDK's paired-single PSMTXInverse.
 *
 * Provenance: MEASURED, not transcribed. tools/gekko/fpest.c (built with the decomp's MWCC GC/1.3.2)
 * ran fres on the traced Dolphin 2609b (tools/dolphin, the pinned build) on 2026-11-27 (the run,
 * <artifacts>/gekko/fpest.bin) over every top-18-bit mantissa prefix at exponent 127 (low 5 bits 0
 * and 1), 4,096 prefixes at 8 more exponents (1, 2, 125, 126, 130, 200, 252, 253) and 32 specials;
 * tools/gekko/fpest_fit.py --fres derived this table from those outputs alone
 * (Dolphin's own source is never read for it). The model reproduces all 557,088
 * measured results bit for bit; a planted control (one B + 2) fails 17,280 of them; the C build is
 * checked by tools/gekko/frsqrte_tests.py (port/tests/p2w15_fres_test.c). Method:
 *.
 *
 * What the measurement shows: the estimate depends on the top 15 mantissa bits only; the result is a
 * single with exponent 253 - e; for each of the 32 segments of the top 5 bits the 24-bit mantissa
 * (implicit bit included) is (B - S * j + 1) >> 1 exactly, j the next 10 bits. Specials: +-0 ->
 * +-inf, +-inf -> +-0, NaN -> quieted, a result exponent <= 0 -> a signed 0; a denormal input gives
 * the largest single (measured for 0x00000001 only; the other denormals are inferred alike).
 *
 * The input is the single in the FPR (the SDK only feeds fres single results). Plain C (valid C++),
 * no host math: exact integer arithmetic on the bits.
 */
#ifndef FFCC_PORT_GEKKO_FRES_H
#define FFCC_PORT_GEKKO_FRES_H

#include <stdint.h>

#ifndef GEKKO_FRES_CONST
#define GEKKO_FRES_CONST const /* the planted control (port/tests/p2w15_fres_test.c) drops it */
#endif
/* [top 5 mantissa bits] = {B, S}: m24 = (B - S * (mantissa bits 8..17) + 1) >> 1 */
static GEKKO_FRES_CONST uint32_t gekko_fres_seg[32][2] = {
    {0x1ffefff, 0x3e1}, {0x1f06fff, 0x3a7}, {0x1e1d3ff, 0x371}, {0x1d40fff, 0x340},
    {0x1c70fff, 0x313}, {0x1bac3ff, 0x2ea}, {0x1af1fff, 0x2c4}, {0x1a40fff, 0x2a0},
    {0x1998fff, 0x27f}, {0x18f93ff, 0x261}, {0x1860fff, 0x245}, {0x17cffff, 0x22a},
    {0x17457ff, 0x212}, {0x16c0fff, 0x1fb}, {0x16427ff, 0x1e5}, {0x15c93ff, 0x1d1},
    {0x1554fff, 0x1be}, {0x14e57ff, 0x1ac}, {0x147abff, 0x19b}, {0x1413bff, 0x18b},
    {0x13b0fff, 0x17c}, {0x1351fff, 0x16e}, {0x12f5bff, 0x15b}, {0x129efff, 0x15b},
    {0x12487ff, 0x143}, {0x11f7bff, 0x143}, {0x11a6fff, 0x12d}, {0x115bbff, 0x12d},
    {0x11107ff, 0x11a}, {0x10c9fff, 0x11a}, {0x10837ff, 0x108}, {0x10417ff, 0x106},
};

/* fres(single bits) -> single bits */
static inline uint32_t gekko_fres_bits(uint32_t x) {
    const uint32_t sign = x & 0x80000000u;
    const uint32_t e = (x >> 23) & 0xFF;
    const uint32_t m = x & 0x7FFFFF;
    if (e == 0xFF) return m ? (x | 0x400000u) : sign;     /* NaN: quieted; +-inf: +-0 */
    if (e == 0) return m ? (sign | 0x7F7FFFFFu) : (sign | 0x7F800000u);
    if (e >= 253) return sign;                            /* result exponent <= 0: a signed 0 */
    {
        const uint32_t* seg = gekko_fres_seg[m >> 18];
        const uint32_t m24 = (seg[0] - seg[1] * ((m >> 8) & 0x3FF) + 1) >> 1;
        return sign | ((253 - e) << 23) | (m24 & 0x7FFFFF);
    }
}

static inline float gekko_fres(float x) {
    uint32_t b;
    __builtin_memcpy(&b, &x, 4);
    b = gekko_fres_bits(b);
    __builtin_memcpy(&x, &b, 4);
    return x;
}

#endif /* FFCC_PORT_GEKKO_FRES_H */
