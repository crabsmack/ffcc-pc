// a float or double converted to a 32-bit unsigned integer, as the console does it.
//
// MWCC compiles `(unsigned int)f` (and `(u32)`, `static_cast<unsigned int>`, an implicit conversion to an
// unsigned 32-bit lvalue) as a call to the runtime's __cvt_fp2unsigned (game/src/Runtime.PPCEABI.H/runtime.c):
// below 0 -> 0, at or above 2^32 -> 0xFFFFFFFF, NaN -> 0, else truncation. C leaves an out-of-range conversion
// undefined, and clang on x64 converts through a 64-bit signed truncation and keeps the low half: -0.5 * 2^24
// gives 0xFF800001 where the console gives 0. CGraphic::RenderDOF's near alpha (a point inside the near plane
// projects to a negative depth) came out 255 instead of 0, so the depth of field blurred the whole close-up of
// Mog's paint mode (picture_tests' mog_paint set).
//
// GC_F2U(x) is every such conversion in the game's C (the class; tools/port/fp2u_scan.py fails on a raw
// fptoui to i32/i64 in any unit compiled from the decomp, against the DOL's `bl __cvt_fp2unsigned` per function).
// Out of line: status "fp2u_clamped" counts each site (file:line) that clamped (the census), and
// FFCC_PLANT=fp2u_wrap returns x64's wrapped value instead (the planted control: the old behaviour).
#ifndef FFCC_PORT_DM_FP2U_H
#define FFCC_PORT_DM_FP2U_H

#ifdef __cplusplus
extern "C" {
#endif
unsigned int port_fp2u(double d, const char* file, int line);
#ifdef __cplusplus
}
#endif

#ifdef FFCC_FP2U_PLANT   // fp2u_scan.py --selftest only: a plain cast again (the earlier one)
#define GC_F2U(x) ((unsigned int)(x))
#else
#define GC_F2U(x) port_fp2u((double)(x), __FILE__, __LINE__)
#endif

#endif  // FFCC_PORT_DM_FP2U_H
