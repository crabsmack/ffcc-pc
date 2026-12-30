/* port/compat/ffcc_compat.h: the one compat layer between the game's source and Aurora's SDK
 * headers. Force-included into every game unit by tools/port/build.py
 * (`-include`), after nothing else. The include path puts port/compat/include first (generated tag
 * aliases, the MSL stdio map), then Aurora's include/, then the decomp SDK headers Aurora lacks
 * (a fallback copy of game/include/dolphin minus every file Aurora has), then the game's
 * include/. The decomp's own include/dolphin is never on the path: mixing header sets changes the
 * C++ names of 29 game functions (K2 section 5).
 *
 * What it adds, each from K2's measurements (section 2):
 *   - the CodeWarrior/Gekko intrinsics (P0's shim: __cntlzw, __rlwinm, __lhbrx, __dcbz, ...);
 *   - the decomp's wider SDK include graph (game units reach DCFlushRange through gx.h):
 *     Aurora's dolphin.h and mtx44ext.h, always;
 *   - what the decomp's SDK headers declare and Aurora's don't (S16Vec2d, Mtx23);
 *   - the SDK's matrix library under its own names (PSMTX*, PSVEC*, PSQUAT*);
 *   - GXSetArray's SDK form (attr, base, stride) on Aurora's (attr, data, size, stride, le);
 *   - (the N3 layout gate's GC_LAYOUT_ASSERT is W7's port/dm/gc_layout.h)
 */
#ifndef FFCC_COMPAT_H
#define FFCC_COMPAT_H

#include "ffcc_intrinsics.h"

#include <dolphin/dolphin.h>
#include <dolphin/mtx/mtx44ext.h>

/* Aurora's types.h gives _MSC_VER compilers __declspec(align(n)), which only goes before a
 * declarator; the game writes it after (`static u8 x[0xC00] ATTRIBUTE_ALIGN(32);`), as GNU
 * attributes allow. clang takes the GNU form in both places. */
#undef ATTRIBUTE_ALIGN
#define ATTRIBUTE_ALIGN(num) __attribute__((aligned(num)))

/* ---- one object layout under both C++ ABIs (native Linux netplay with Windows peers) ----
 * The Itanium ABI (the Linux build) places a derived class's first members in a non-POD base's tail
 * padding; the Microsoft ABI (Windows) never does, and packs bitfields by their declared type. The
 * game's objects live in MEM1, which netplay peers digest, so a Windows and a Linux peer need the
 * same bytes there: a base class with tail padding fills it on Linux (FFCC_TAIL_PAD(sizeof - dsize),
 * its last member, under TARGET_PC), a bitfield struct takes FFCC_MS_BITFIELDS (the Microsoft packing
 * on Linux). tools/p8/abi_layout.py compares every record of the two builds. */
#if defined(_WIN32)
#define FFCC_TAIL_PAD(n)
#define FFCC_MS_BITFIELDS
#else
#define FFCC_TAIL_PAD(n) char ffcc_tail_pad_[n];
#define FFCC_MS_BITFIELDS __attribute__((ms_struct))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- types the decomp's dolphin/mtx.h declares and Aurora's does not ---- */
typedef struct { s16 x, y; } S16Vec2d, *S16Vec2dPtr;
typedef f32 Mtx23[2][3];

/* ---- SDK functions and names the decomp's headers declare and Aurora's don't (K2: 87 sites) ----
 * Aurora implements GXSetTevIndBumpXYZ (GXBump.cpp) without declaring it; the others are in
 * port/sdk/stubs.cpp (GXSetViewportv real, GXPeekZ / GXWaitDrawDone counted stubs). */
void GXSetTevIndBumpXYZ(GXTevStageID tev_stage, GXIndTexStageID ind_stage, GXIndTexMtxID matrix_sel);
void GXSetViewportv(const f32* viewport);
void GXPeekZ(u16 x, u16 y, u32* z);
void GXWaitDrawDone(void);
s32 CARDFormatAsync(s32 chan, CARDCallback callback);   /* Aurora defines it (card.cpp) without declaring it */
u32 GXReadGP0Metric(void);   /* GXPerf: performance counters (system.cpp's debug display) */
u32 GXReadGP1Metric(void);
#ifndef GX_CA_ONE
#define GX_CA_ONE ((GXTevAlphaArg)6)   /* the decomp's GXEnum.h: GX_CA_ONE = 6 (older SDK spelling of KONST) */
#endif

/* ---- the SDK's matrix library as the USA DOL links it ----
 * Aurora's mtx.h maps every PS name to its exact C (`PSMTXConcat` -> `C_MTXConcat`); the console runs
 * the SDK's paired-single asm, whose rounding differs in the last bits (frsqrte + one Newton step,
 * fused ps_madd, ps_sum order). The game calls the SDK's own names again: the decomp's src/mtx units
 * (tools/port/units.toml `sdk`, the game's float flags) with their PS asm in C under TARGET_PC
 * (port/gekko/psmath.h, bit-exact against the SDK's objects on the traced Dolphin), and the MTX* /
 * VEC* / QUAT* short names as the decomp's mtx.h maps them for the retail build (MTX_USE_PS). Aurora's
 * aurora_mtx.lib is then never pulled into the link (nothing references it). */
#undef PSMTXIdentity
#undef PSMTXCopy
#undef PSMTXConcat
#undef PSMTXTranspose
#undef PSMTXInverse
#undef PSMTXMultVec
#undef PSMTXMultVecArray
#undef PSMTXMultVecSR
#undef PSMTXQuat
#undef PSMTXReflect
#undef PSMTXTrans
#undef PSMTXTransApply
#undef PSMTXScale
#undef PSMTXScaleApply
#undef PSMTXRotRad
#undef PSMTXRotTrig
#undef PSMTXRotAxisRad
#undef PSVECAdd
#undef PSVECSubtract
#undef PSVECScale
#undef PSVECDotProduct
#undef PSVECCrossProduct
#undef PSQUATMultiply
#undef PSQUATNormalize
#undef MTXIdentity
#undef MTXCopy
#undef MTXConcat
#undef MTXTranspose
#undef MTXInverse
#undef MTXRotRad
#undef MTXRotTrig
#undef MTXRotAxisRad
#undef MTXTrans
#undef MTXTransApply
#undef MTXScale
#undef MTXScaleApply
#undef MTXQuat
#undef MTXReflect
#undef MTXMultVec
#undef MTXMultVecArray
#undef MTXMultVecSR
#undef MTXRotDeg
#undef MTXRotAxisDeg
#undef VECAdd
#undef VECSubtract
#undef VECScale
#undef VECNormalize
#undef VECSquareMag
#undef VECMag
#undef VECDotProduct
#undef VECCrossProduct
#undef VECSquareDistance
#undef VECDistance
#undef QUATMultiply
#undef QUATNormalize
#define MTXIdentity PSMTXIdentity
#define MTXCopy PSMTXCopy
#define MTXConcat PSMTXConcat
#define MTXTranspose PSMTXTranspose
#define MTXInverse PSMTXInverse
#define MTXRotRad PSMTXRotRad
#define MTXRotTrig PSMTXRotTrig
#define MTXRotAxisRad PSMTXRotAxisRad
#define MTXTrans PSMTXTrans
#define MTXTransApply PSMTXTransApply
#define MTXScale PSMTXScale
#define MTXScaleApply PSMTXScaleApply
#define MTXQuat PSMTXQuat
#define MTXReflect PSMTXReflect
#define MTXMultVec PSMTXMultVec
#define MTXMultVecArray PSMTXMultVecArray
#define MTXMultVecSR PSMTXMultVecSR
#define MTXRotDeg(m, axis, deg) PSMTXRotRad(m, axis, MTXDegToRad(deg))
#define MTXRotAxisDeg(m, axis, deg) PSMTXRotAxisRad(m, axis, MTXDegToRad(deg))
#define VECAdd PSVECAdd
#define VECSubtract PSVECSubtract
#define VECScale PSVECScale
#define VECNormalize PSVECNormalize
#define VECSquareMag PSVECSquareMag
#define VECMag PSVECMag
#define VECDotProduct PSVECDotProduct
#define VECCrossProduct PSVECCrossProduct
#define VECSquareDistance PSVECSquareDistance
#define VECDistance PSVECDistance
#define QUATMultiply PSQUATMultiply
#define QUATNormalize PSQUATNormalize
void PSMTXIdentity(Mtx m);
void PSMTXCopy(const Mtx src, Mtx dst);
void PSMTXConcat(const Mtx a, const Mtx b, Mtx ab);
void PSMTXTranspose(const Mtx src, Mtx xPose);
u32 PSMTXInverse(const Mtx src, Mtx inv);
void PSMTXRotRad(Mtx m, char axis, f32 rad);
void PSMTXRotTrig(Mtx m, char axis, f32 sinA, f32 cosA);
void PSMTXRotAxisRad(Mtx m, const Vec* axis, f32 rad);
void PSMTXTrans(Mtx m, f32 xT, f32 yT, f32 zT);
void PSMTXTransApply(const Mtx src, Mtx dst, f32 xT, f32 yT, f32 zT);
void PSMTXScale(Mtx m, f32 xS, f32 yS, f32 zS);
void PSMTXScaleApply(const Mtx src, Mtx dst, f32 xS, f32 yS, f32 zS);
void PSMTXQuat(Mtx m, const Quaternion* q);
void PSMTXReflect(Mtx m, const Vec* p, const Vec* n);
void PSMTXMultVec(const Mtx m, const Vec* src, Vec* dst);
void PSMTXMultVecArray(const Mtx m, const Vec* srcBase, Vec* dstBase, u32 count);
void PSMTXMultVecSR(const Mtx m, const Vec* src, Vec* dst);
void PSMTX44Identity(Mtx44 m);
void PSMTX44Copy(const Mtx44 src, Mtx44 dst);
void PSMTX44Concat(const Mtx44 a, const Mtx44 b, Mtx44 ab);
void PSMTX44MultVec(const Mtx44 m, const Vec* src, Vec* dst);
void PSVECAdd(const Vec* a, const Vec* b, Vec* ab);
void PSVECSubtract(const Vec* a, const Vec* b, Vec* a_b);
void PSVECScale(const Vec* src, Vec* dst, f32 scale);
f32 PSVECDotProduct(const Vec* a, const Vec* b);
void PSVECCrossProduct(const Vec* a, const Vec* b, Vec* axb);
void PSQUATMultiply(const Quaternion* a, const Quaternion* b, Quaternion* ab);
void PSQUATNormalize(const Quaternion* src, Quaternion* unit);

/* ---- GXSetArray ----
 * The SDK's GXSetArray(attr, base, stride) has no size: the GameCube reads vertex data straight
 * from memory by index. Aurora uploads the array, so it takes (attr, data, size, stride, le).
 * A game call with 3 arguments goes to ffcc_gx_set_array_unsized (port/compat/gx_array.cpp): a
 * conservative size (65,536 indices x stride, clipped to the end of MEM1 or of the host memory
 * region the array sits in) in GameCube byte order (le = false: the game swaps nothing for GX,
 * K1). Each call site is counted by file:line in the run's status (`gx_array_unsized`), the list
 * N3 tightens to true sizes; a site that knows its size calls the 5-argument form directly. */
void ffcc_gx_set_array_unsized(GXAttr attr, const void* base, u8 stride, const char* file, int line);
#define FFCC_GXSA_PICK(_1, _2, _3, _4, _5, NAME, ...) NAME
#define FFCC_GXSA_3(attr, base, stride) ffcc_gx_set_array_unsized((GXAttr)(attr), (base), (stride), __FILE__, __LINE__)
#define GXSetArray(...) FFCC_GXSA_PICK(__VA_ARGS__, FFCC_GXSA_5, FFCC_GXSA_BAD4, FFCC_GXSA_3, FFCC_GXSA_BAD2, \
                                       FFCC_GXSA_BAD1)(__VA_ARGS__)

/* ---- the matrix loads and sized arrays (P5 high frame rate, port/p5/frame_rate.cpp) ----
 * With the frame_rate option off these pass straight to Aurora. With it on, each load is recorded
 * under a stable key and tagged in the FIFO, so the frames between two logic frames can be drawn
 * from a replay of the recorded frame with the matrices blended; a skinned character mesh's
 * position/normal arrays are copied the same way. The game's memory is never written. */
#ifdef __cplusplus
void port_fr_set_array(int attr, const void* data, u32 size, u8 stride, bool le);
#else
void port_fr_set_array(int attr, const void* data, u32 size, u8 stride, _Bool le);
#endif
void port_fr_load_pos_mtx(const void* m, u32 id);
void port_fr_load_nrm_mtx(const void* m, u32 id);
void port_fr_load_tex_mtx(const void* m, u32 id, int type);
void port_fr_owner(const void* owner, int sub, int skinned);
void port_fr_obj_mtx(const void* mtx);
/* one item of the current owner (a particle object's own particles) and its age in logic
 * frames (has_age 0: ageless); a recycled slot is never blended with what it held before */
void port_fr_item(int item, int has_age, int age);
void port_fr_bump_mtx(const void* mtx);
void port_fr_born(const void* obj);                         /* a particle object is created */
void port_fr_particle(const void* obj, int sub, int age);   /* ... and draws */
void port_fr_tex_src(const void* src, const void* receiver);   /* what the next texture matrix is for, and on what */
void port_fr_shadow_view(const void* view);                 /* the full-screen shadow map's camera; null: done */
void port_fr_shadow_parts(const void* map0, const void* map1, const void* world);   /* a receiver's shadow matrices' parts */
void port_fr_shadow_tex(int map);                           /* the next texture matrix is that receiver's, of this map */
void port_fr_load_light(const void* light, u32 id);         /* p_light.cpp's lights, moved with the camera */
void port_fr_prog(const void* fn);   /* the particle program drawing (FFCC_FR_DEBUG) */   /* CLightPcs::SetBumpTexMatirx: as port_fr_obj_mtx */
#define FFCC_GXSA_5(attr, base, size, stride, le) port_fr_set_array((int)(attr), (base), (size), (stride), (le))
#define GXLoadPosMtxImm(m, id) port_fr_load_pos_mtx((m), (id))
#define GXLoadNrmMtxImm(m, id) port_fr_load_nrm_mtx((m), (id))
#define GXLoadTexMtxImm(m, id, type) port_fr_load_tex_mtx((m), (id), (int)(type))

/* ---- the projection and the viewport (widescreen, port/p5/picture.cpp) ----
 * The game's projections and viewports go through these: with the widescreen option off they pass
 * the game's values to Aurora unchanged; with it on, a perspective projection drawn to the whole
 * 640x448 screen is widened to the picture's aspect, and the 640x448 2D follows the 2D policy
 * (picture.cpp). The game's own copies (CameraPcs.m_screenMatrix, its on-screen test) never change. */
void port_gx_set_projection(const void* mtx, GXProjectionType type);
void port_gx_set_viewport(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz);
void port_gx_set_viewport_jitter(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz, u32 field);
#define GXSetProjection port_gx_set_projection
#define GXSetViewport port_gx_set_viewport
#define GXSetViewportJitter port_gx_set_viewport_jitter
/* the game's scissors follow its viewports: the menu's mapped into the centred 4:3 with them */
void port_gx_set_scissor(u32 left, u32 top, u32 wd, u32 ht);
#define GXSetScissor port_gx_set_scissor
/* a mapped menu viewport reads back as the game set it (a save and restore maps it once) */
void port_gx_get_viewportv(f32* vp);
#define GXGetViewportv port_gx_get_viewportv
/* the projection reads back as the game set it, not widened: a lens flare's calc keeps what it computes from it */
void port_gx_get_projectionv(f32* p);
#define GXGetProjectionv port_gx_get_projectionv

/* ---- texture loads (P-W1; port/p5/drawonly.cpp) ----
 * GXLoadTexObj writes the texture map's register ids into the object's top bytes, and the game's
 * texture objects live in its memory: which slot a texture was last bound to would then depend on
 * what was drawn (the picture options draw differently per peer). The wrapper puts the object's
 * bytes back after the load. */
void port_gx_load_tex_obj(GXTexObj* obj, GXTexMapID id);
#define GXLoadTexObj port_gx_load_tex_obj
/* and the ids Aurora gives texture and palette objects stay out of the game's memory */
void port_gx_init_tex_obj(GXTexObj* obj, const void* data, u16 width, u16 height, u32 format, GXTexWrapMode wrap_s,
                          GXTexWrapMode wrap_t, GXBool mipmap);
void port_gx_init_tex_obj_ci(GXTexObj* obj, const void* data, u16 width, u16 height, GXCITexFmt format,
                             GXTexWrapMode wrap_s, GXTexWrapMode wrap_t, GXBool mipmap, u32 tlut);
void port_gx_init_tlut_obj(GXTlutObj* obj, const void* data, GXTlutFmt format, u16 entries);
void port_gx_load_tlut(GXTlutObj* obj, u32 idx);
#define GXInitTexObj port_gx_init_tex_obj
#define GXInitTexObjCI port_gx_init_tex_obj_ci
#define GXInitTlutObj port_gx_init_tlut_obj
#define GXLoadTlut port_gx_load_tlut

/* ---- GXWGFifo ----
 * Aurora's GXVert.h makes GXWGFifo a store to 0xCC008000 (the GameCube's write-gather pipe), which
 * faults on PC. The game's direct FIFO writes (89) must go through Aurora's GX functions
 * instead (N1(d)); until then each such unit references this extern, which nothing defines: the
 * build counts the objects (`gxwgfifo_refs`) and the link names it unresolved. */
#undef GXWGFifo
extern volatile PPCWGPipe GXWGFifo;

#ifdef __cplusplus
}
#endif

/* ---- the sign-extension class ----
 * The game keeps GameCube addresses in signed 32-bit ints; MEM1 (0x80000000) and the image
 * (0x84000000) have the top bit set, so `(T*)i` sign-extends to 0xFFFFFFFF8xxxxxxx on x64 and
 * faults. Each such cast in game/ wraps its operand in gc_zext() under TARGET_PC
 * (tools/port/sext_scan.py lists the unwrapped ones; 0 = clean): a 32-bit integer becomes its
 * zero-extended value at pointer width (so the cast is same-width and -Wint-to-pointer-cast stays
 * quiet), a pointer passes through unchanged (macros take both). */
#ifdef __cplusplus
static inline __UINTPTR_TYPE__ gc_zext(int v) { return (unsigned int)v; }
static inline __UINTPTR_TYPE__ gc_zext(long v) { return (unsigned int)v; }
static inline __UINTPTR_TYPE__ gc_zext(unsigned int v) { return v; }
static inline __UINTPTR_TYPE__ gc_zext(unsigned long v) { return (unsigned int)v; }
template <class T> static inline T* gc_zext(T* p) { return p; }
#endif

/* ---- the u32-index class ----
 * On the GameCube `base + idx * size` with a u32 idx wraps modulo 2^32: idx 0xFFFFFFFF addresses the
 * element just before the array (a read the code may rely on). On x64 a u32 zero-extends to a 64-bit
 * offset of ~0xFFFFFFFF x size: a wild read. gc_idx() turns the u32 into the int the console's 32-bit
 * address arithmetic amounts to (two's complement), so `p[gc_idx(i)]` and `p + gc_idx(i)` land where
 * the GameCube's did, relative to p (tools/port/u32idx_scan.py lists the unwrapped sites). */
#ifdef __cplusplus
static inline int gc_idx(unsigned int i) { return (int)i; }
static inline int gc_idx(unsigned long i) { return (int)(unsigned int)i; }
static inline int gc_idx(int i) { return i; }
#endif

/* ---- LP64 (the Linux build) ----
 * Aurora's u64 is uint64_t, `unsigned long` on LP64 (`unsigned long long` on Windows and the console);
 * wm_menu.cpp passes an `unsigned long long*` serial to CARDGetSerialNo: the same 64 bits, another
 * C++ type there. */
#if defined(__linux__) && defined(__cplusplus)
static inline s32 CARDGetSerialNo(s32 chan, unsigned long long* serialNo) {
    return CARDGetSerialNo(chan, reinterpret_cast<u64*>(serialNo));
}
#endif

#endif /* FFCC_COMPAT_H */
