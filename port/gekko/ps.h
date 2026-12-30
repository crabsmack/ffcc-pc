// port/gekko/ps.h: the Gekko's paired-single quantized loads and stores, and its fused
// multiply-add, in C for the game's inline-asm sites under TARGET_PC.
//
// What the asm relies on, as the hardware (and Dolphin, the oracle) defines it:
//   GQRn (mtspr GQRn): LD_SCALE bits 29:24, LD_TYPE 18:16, ST_SCALE 13:8, ST_TYPE 2:0; types
//     0 float, 4 u8, 5 u16, 6 s8, 7 s16 (1-3 reserved: read as float here, as Dolphin does);
//     scales are 6-bit two's complement (-32..31).
//   psq_l  rD, d(rA), W, I: ps0 = load(EA) as GQR I's LD_TYPE, times 2^-LD_SCALE (not for float);
//     ps1 = W ? 1.0 : the next element (EA + element size). Memory is big-endian: these loads
//     read big-endian bytes, so the data they read stays in GameCube order on the PC.
//   psq_st rS, d(rA), W, I: ps0 (and ps1 unless W) times 2^ST_SCALE (a single multiply), clamped
//     to the type's range and truncated toward zero (Dolphin's ScaleAndClamp), stored big-endian.
//   ps_madd / fmadds: a*c + b with one rounding on the Gekko. Here: fmadds.h's gekko_fmadds, the
//     model axfx.h shares: Dolphin 2609b's AccurateFmadds (default on) bit for bit, i.e. the double
//     FMA with a single-precision tie nudged towards the exact value (2Sum) before the rounding to
//     single, so a double-rounding tie rounds as the hardware's single rounding does (found
//     the oracle uses it; moved madd() onto it from plain double rounding).
//   Single-precision results fill both ps slots (fmuls, fdivs: HID2[PSE]), so a scalar float used
//     as a ps operand is the same value in ps0 and ps1.
//
// The GQRs are one global set for every fiber: the GameCube saves them per thread in OSContext.
// The game sets GQR5-7 right before each use (CChara::gqrInit) on the main thread (and THP's
// decoder saves and restores GQR5/6 around its own use), so one set is enough for the boot.
#ifndef FFCC_PORT_GEKKO_PS_H
#define FFCC_PORT_GEKKO_PS_H

#include <stdint.h>

#include "fmadds.h"  // gekko_fmadds: the fused multiply-add model shared with axfx.h

namespace gekko {

inline uint32_t g_gqr[8] = {0, 0, 0, 0, 0, 0, 0, 0};

inline void mtspr_gqr(int n, uint32_t v) { g_gqr[n & 7] = v; }

// 2^e as a float, exactly (e in -126..127), without the CRT's ldexpf
inline float pow2f(int e) {
    uint32_t bits = static_cast<uint32_t>(e + 127) << 23;
    float f;
    __builtin_memcpy(&f, &bits, 4);
    return f;
}
inline int scale6(uint32_t field) { return (field & 0x20) ? static_cast<int>(field & 0x3F) - 64 : static_cast<int>(field & 0x3F); }
inline uint32_t ld_type(uint32_t g) { return (g >> 16) & 7; }
inline int ld_scale(uint32_t g) { return scale6(g >> 24); }
inline uint32_t st_type(uint32_t g) { return g & 7; }
inline int st_scale(uint32_t g) { return scale6(g >> 8); }
inline uint32_t type_size(uint32_t t) { return (t == 4 || t == 6) ? 1u : (t == 5 || t == 7) ? 2u : 4u; }

inline uint32_t rd_be32(const unsigned char* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
inline uint16_t rd_be16(const unsigned char* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
inline void wr_be16(unsigned char* p, uint16_t v) { p[0] = static_cast<unsigned char>(v >> 8); p[1] = static_cast<unsigned char>(v); }
inline void wr_be32(unsigned char* p, uint32_t v) {
    p[0] = static_cast<unsigned char>(v >> 24); p[1] = static_cast<unsigned char>(v >> 16);
    p[2] = static_cast<unsigned char>(v >> 8); p[3] = static_cast<unsigned char>(v);
}

// one quantized element at p (big-endian), dequantized as GQR value g says
inline float load_q(const void* addr, uint32_t g) {
    const unsigned char* p = static_cast<const unsigned char*>(addr);
    float v;
    switch (ld_type(g)) {
    case 4: v = static_cast<float>(p[0]); break;
    case 5: v = static_cast<float>(rd_be16(p)); break;
    case 6: v = static_cast<float>(static_cast<int8_t>(p[0])); break;
    case 7: v = static_cast<float>(static_cast<int16_t>(rd_be16(p))); break;
    default: {   // 0 (and the reserved 1-3): a big-endian single, unscaled
        uint32_t u = rd_be32(p);
        __builtin_memcpy(&v, &u, 4);
        return v;
    }
    }
    return v * pow2f(-ld_scale(g));   // exact: an integer of <= 16 bits times a power of two
}

template <class T>
inline T clamp_trunc(float x, float lo, float hi) {
    if (x != x) return 0;   // NaN: x64's cvttss2si gives 0x80000000, whose low 8/16 bits are 0
    if (x < lo) x = lo;
    if (x > hi) x = hi;
    return static_cast<T>(static_cast<int32_t>(x));
}

// one element stored at p (big-endian), quantized as GQR value g says
inline void store_q(void* addr, float v, uint32_t g) {
    unsigned char* p = static_cast<unsigned char*>(addr);
    const uint32_t t = st_type(g);
    if (t < 4) {
        uint32_t u;
        __builtin_memcpy(&u, &v, 4);
        wr_be32(p, u);
        return;
    }
    const float x = v * pow2f(st_scale(g));
    switch (t) {
    case 4: p[0] = clamp_trunc<uint8_t>(x, 0.0f, 255.0f); break;
    case 5: wr_be16(p, clamp_trunc<uint16_t>(x, 0.0f, 65535.0f)); break;
    case 6: p[0] = static_cast<unsigned char>(clamp_trunc<int8_t>(x, -128.0f, 127.0f)); break;
    default: wr_be16(p, static_cast<uint16_t>(clamp_trunc<int16_t>(x, -32768.0f, 32767.0f))); break;
    }
}

struct PS {
    float ps0, ps1;
};

// psq_l rD, 0(addr), W, I
inline PS psq_l(const void* addr, int w, int i) {
    const uint32_t g = g_gqr[i & 7];
    PS r;
    r.ps0 = load_q(addr, g);
    r.ps1 = w ? 1.0f : load_q(static_cast<const unsigned char*>(addr) + type_size(ld_type(g)), g);
    return r;
}
// psq_l with W=1: the one element, as a scalar
inline float psq_l1(const void* addr, int i) { return load_q(addr, g_gqr[i & 7]); }

// psq_st rS, 0(addr), W, I
inline void psq_st(void* addr, PS v, int w, int i) {
    const uint32_t g = g_gqr[i & 7];
    store_q(addr, v.ps0, g);
    if (!w) store_q(static_cast<unsigned char*>(addr) + type_size(st_type(g)), v.ps1, g);
}
inline void psq_st1(void* addr, float v, int i) { store_q(addr, v, g_gqr[i & 7]); }

// a*c + b, fused as Dolphin 2609b computes it (see the header comment)
inline float madd(float a, float c, float b) { return gekko_fmadds(a, c, b); }

}  // namespace gekko

#endif  // FFCC_PORT_GEKKO_PS_H
