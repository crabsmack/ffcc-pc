/*
 * ffcc_native_shim.h -- P0 native-compile probe, forced include (-include / /FI).
 *
 * Maps the CodeWarrior/Gekko intrinsics the FFCC-Decomp game source calls to
 * portable C, and nothing else. Deliberately NOT handled here, so the probe
 * counts them: `asm` functions and blocks (PPC code has no host meaning),
 * `__declspec(section ...)`, CW `#pragma`s (they only warn), 64-bit pointer
 * truncation, LLP64 `unsigned long` vs size_t, and every C++ dialect issue.
 *
 * Accuracy notes for verification (Gekko vs host):
 *  - __frsqrte is the Gekko's estimate as measured on the oracle (port/gekko/frsqrte.h),
 *    so the game's own Newton loops start where retail's do (an exact 1/sqrt
 *    start can round differently: inferred, not yet seen in the corpus). __fres is
 *    still exact 1/x (no game caller).
 *  - __dcbz zeroes a 32-byte cache line: that one changes memory, so it is real.
 *    The other cache ops and sync/isync are no-ops on a coherent host.
 *
 * Header-free on purpose: including host headers here would itself create the
 * size_t / stddef conflicts the probe is measuring.
 */
#ifndef FFCC_NATIVE_SHIM_H
#define FFCC_NATIVE_SHIM_H

#if defined(__clang__) || defined(__GNUC__)
#define FFCC_SHIM_INLINE static inline __attribute__((always_inline, unused))
#define FFCC_BSWAP16(x) __builtin_bswap16(x)
#define FFCC_BSWAP32(x) __builtin_bswap32(x)
#define FFCC_SQRT(x) __builtin_sqrt(x)
#define FFCC_FABS(x) __builtin_fabs(x)
#define FFCC_FABSF(x) __builtin_fabsf(x)
#else /* MSVC */
#define FFCC_SHIM_INLINE static __forceinline
#ifdef __cplusplus
extern "C" {
#endif
unsigned short __cdecl _byteswap_ushort(unsigned short);
unsigned long __cdecl _byteswap_ulong(unsigned long);
double __cdecl sqrt(double);
double __cdecl fabs(double);
#ifdef __cplusplus
}
#endif
#define FFCC_BSWAP16(x) _byteswap_ushort(x)
#define FFCC_BSWAP32(x) ((unsigned int)_byteswap_ulong(x))
#define FFCC_SQRT(x) sqrt(x)
#define FFCC_FABS(x) fabs(x)
#define FFCC_FABSF(x) ((float)fabs((double)(x)))
#endif

/* ---- count leading zeros / rotate-and-mask ---- */
FFCC_SHIM_INLINE int __cntlzw(unsigned int x) {
#if defined(__clang__) || defined(__GNUC__)
    return x ? __builtin_clz(x) : 32;
#else
    int n = 0;
    if (x == 0) return 32;
    while (!(x & 0x80000000u)) { x <<= 1; n++; }
    return n;
#endif
}

FFCC_SHIM_INLINE unsigned int ffcc_ppc_mask(int mb, int me) {
    unsigned int m1 = 0xFFFFFFFFu >> mb;
    unsigned int m2 = (me >= 31) ? 0u : (0xFFFFFFFFu >> (me + 1));
    return (mb <= me) ? (m1 & ~m2) : (m1 | ~m2);
}
FFCC_SHIM_INLINE unsigned int ffcc_rotl32(unsigned int x, int sh) {
    sh &= 31;
    return sh ? ((x << sh) | (x >> (32 - sh))) : x;
}
FFCC_SHIM_INLINE int __rlwinm(int rs, int sh, int mb, int me) {
    return (int)(ffcc_rotl32((unsigned int)rs, sh) & ffcc_ppc_mask(mb, me));
}
FFCC_SHIM_INLINE int __rlwnm(int rs, int sh, int mb, int me) { /* shift from a register */
    return (int)(ffcc_rotl32((unsigned int)rs, sh) & ffcc_ppc_mask(mb, me));
}
FFCC_SHIM_INLINE int __abs(int x) { return x < 0 ? -x : x; }
FFCC_SHIM_INLINE int __rlwimi(int ra, int rs, int sh, int mb, int me) {
    unsigned int m = ffcc_ppc_mask(mb, me);
    return (int)((ffcc_rotl32((unsigned int)rs, sh) & m) | ((unsigned int)ra & ~m));
}

/* ---- byte-reversed loads/stores (lhbrx zero-extends) ----
 * The PowerPC instructions' own semantics, independent of the host: lhbrx/lwbrx load the bytes at
 * base+off as a LITTLE-endian value, sthbrx/stwbrx store v little-endian. On the big-endian Gekko
 * that is "byte-reversed"; on x64 it is a plain native load/store.
 *
 * every caller in game/ uses them to produce or consume
 * little-endian bytes (the GBA's wire order in joybus.cpp/gbaque.cpp; the PC dev tool's packets in
 * util.h's ConvertEndian*, FS_USB/ME_USB/p_usb/cflat_runtime2; memorycard.cpp's card transform, dead
 * on the port: port/dm/save_codec.h), always on native memory or on bytes copied unchanged from
 * the wire. The P0 shim's value-swap (load natively, then swap) was the Gekko's result only on a
 * big-endian host: on x64 `*(u16*)(cmd + 2) = __lhbrx(&crc, 0)` put the CRC on the wire big-endian.
 * tools/port/slotorder_scan.py keeps the callers to that class; tools/port/wire_tests.py checks the bytes. */
FFCC_SHIM_INLINE unsigned int __lhbrx(const void* base, int off) {
    const unsigned char* p = (const unsigned char*)base + off;
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}
FFCC_SHIM_INLINE unsigned int __lwbrx(const void* base, int off) {
    const unsigned char* p = (const unsigned char*)base + off;
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}
FFCC_SHIM_INLINE void __sthbrx(unsigned short v, void* base, int off) {
    unsigned char* p = (unsigned char*)base + off;
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}
FFCC_SHIM_INLINE void __stwbrx(unsigned int v, void* base, int off) {
    unsigned char* p = (unsigned char*)base + off;
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/* ---- float intrinsics (see accuracy notes) ---- */
/* the measured Gekko estimate (port/gekko/frsqrte.h), not 1/sqrt: the game's own Newton
 * loops (gobject GObjSqrtf, pppCrystal/2, GXLight, and sqrtf via port/gekko/sqrtf.h) start from it */
#include "../gekko/frsqrte.h"
FFCC_SHIM_INLINE double __frsqrte(double x) { return gekko_frsqrte(x); }
FFCC_SHIM_INLINE float __fres(float x) { return 1.0f / x; }
FFCC_SHIM_INLINE double __fabs(double x) { return FFCC_FABS(x); }
FFCC_SHIM_INLINE float __fabsf(float x) { return FFCC_FABSF(x); }
FFCC_SHIM_INLINE double __fnabs(double x) { return -FFCC_FABS(x); }
FFCC_SHIM_INLINE double __fsel(double a, double b, double c) { return a >= 0.0 ? b : c; }
FFCC_SHIM_INLINE float __fsels(float a, float b, float c) { return a >= 0.0f ? b : c; }

/* ---- cache and ordering ---- */
FFCC_SHIM_INLINE void __dcbz(void* base, int off) {
    unsigned char* p = (unsigned char*)((unsigned long long)((unsigned char*)base + off) & ~31ull);
    int i;
    for (i = 0; i < 32; i++) p[i] = 0;
}
FFCC_SHIM_INLINE void __dcbf(void* base, int off) { (void)base; (void)off; }
FFCC_SHIM_INLINE void __dcbst(void* base, int off) { (void)base; (void)off; }
FFCC_SHIM_INLINE void __dcbi(void* base, int off) { (void)base; (void)off; }
FFCC_SHIM_INLINE void __icbi(void* base, int off) { (void)base; (void)off; }
FFCC_SHIM_INLINE void __sync(void) {}
FFCC_SHIM_INLINE void __isync(void) {}
FFCC_SHIM_INLINE void __eieio(void) {}

#endif /* FFCC_NATIVE_SHIM_H */
