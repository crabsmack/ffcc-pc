/* port/gekko/frsqrte.h: the Gekko's frsqrte (reciprocal square root estimate) as the oracle computes
 * it, for C translations of the SDK's paired-single PSVECNormalize / PSVECMag.
 *
 * Provenance: MEASURED, not transcribed. tools/gekko/fpest.c (built with the decomp's MWCC GC/1.3.2)
 * ran frsqrte on the traced Dolphin 2609b (tools/dolphin, the pinned build) on 2026-11-27 over every
 * top-18-bit mantissa prefix at both exponent parities (low bits 0 and all ones), 4,096 prefixes at 8
 * more exponents and 32 specials; tools/gekko/fpest.py read the results from MEM1 and
 * tools/gekko/fpest_fit.py derived this table from them alone
 * (Dolphin's own source is never read for it). The model reproduces all 1,081,376 measured
 * results bit for bit; a planted control (one base + 1) fails 33,792 of them (frsqrte_tests.py). Method:
 *.
 *
 * What the measurement shows: the estimate depends on the exponent's parity and the top 15 mantissa
 * bits only; for each parity the 16 segments of the top 4 bits are exactly linear in the next 11
 * bits; the result has 26 significant mantissa bits. Specials: +-0 -> +-inf, negative -> the default
 * NaN 0x7FF8..., +inf -> +0, NaN -> itself quieted, denormals normalized first.
 *
 * Plain C (valid C++), no host math: the result is exact integer arithmetic on the bits.
 */
#ifndef FFCC_PORT_GEKKO_FRSQRTE_H
#define FFCC_PORT_GEKKO_FRSQRTE_H

#include <stdint.h>

/* [parity][top 4 mantissa bits] = {base, step}: mant26 = base - step * (mantissa bits 37..47);
 * parity 0: an odd biased exponent (x in [1, 2) * 4^k), 1: even */
#ifndef GEKKO_FRSQRTE_CONST
#define GEKKO_FRSQRTE_CONST const /* the planted control (port/tests/p2w11_frsqrte_test.c) drops it */
#endif
static GEKKO_FRSQRTE_CONST uint32_t gekko_frsqrte_seg[2][16][2] = {
    {{0x3ffa000, 0x07a4}, {0x3c29000, 0x0700}, {0x38aa000, 0x0670}, {0x3572000, 0x05f2}, {0x3279000, 0x0584},
     {0x2fb7000, 0x0524}, {0x2d26000, 0x04cc}, {0x2ac0000, 0x047e}, {0x2881000, 0x043a}, {0x2665000, 0x03fa},
     {0x2468000, 0x03c2}, {0x2287000, 0x038e}, {0x20c1000, 0x035e}, {0x1f12000, 0x0332}, {0x1d79000, 0x030a},
     {0x1bf4000, 0x02e6}},
    {{0x1a7e800, 0x0568}, {0x17cb800, 0x04f3}, {0x1552800, 0x048d}, {0x130c000, 0x0435}, {0x10f2000, 0x03e7},
     {0x0eff000, 0x03a2}, {0x0d2e000, 0x0365}, {0x0b7c000, 0x032e}, {0x09e5000, 0x02fc}, {0x0867000, 0x02d0},
     {0x06ff000, 0x02a8}, {0x05ab800, 0x0283}, {0x046a000, 0x0261}, {0x0339800, 0x0243}, {0x0218800, 0x0226},
     {0x0105800, 0x020b}},
};

static inline uint64_t gekko_frsqrte_bits(uint64_t b) {
    const uint64_t m52 = (1ull << 52) - 1;
    const uint64_t sign = b >> 63;
    int64_t e = (int64_t)((b >> 52) & 0x7FF);
    uint64_t m = b & m52;
    if (e == 0x7FF) {
        if (m) return b | (1ull << 51);                     /* NaN: quieted */
        return sign ? 0x7FF8000000000000ull : 0;            /* -inf: NaN, +inf: +0 */
    }
    if (e == 0 && m == 0) return sign ? 0xFFF0000000000000ull : 0x7FF0000000000000ull;
    if (sign) return 0x7FF8000000000000ull;
    if (e == 0) {                                           /* denormal: normalize */
        int sh = 0;
        while (!(m & (1ull << 52))) {
            m <<= 1;
            ++sh;
        }
        m &= m52;
        e = 1 - sh;
    }
    {
        const int p = (e & 1) ? 0 : 1;
        const uint32_t* seg = gekko_frsqrte_seg[p][m >> 48];
        const uint64_t mant26 = (uint64_t)(seg[0] - seg[1] * (uint32_t)((m >> 37) & 0x7FF));
        const int64_t oe = (3 * 1023 - 1 - e) >> 1;
        return ((uint64_t)oe << 52) | (mant26 << 26);
    }
}

static inline double gekko_frsqrte(double x) {
    uint64_t b;
    __builtin_memcpy(&b, &x, 8);
    b = gekko_frsqrte_bits(b);
    __builtin_memcpy(&x, &b, 8);
    return x;
}

#endif /* FFCC_PORT_GEKKO_FRSQRTE_H */
