// port/sdk/stubs.cpp: the one stub file. SDK functions the game calls that neither Aurora
// nor port/sdk implements, each with a documented neutral result; plus the few small real gaps
// next to them (C_MTX44*, ARQSetChunkSize, the GX FIFO queries). Every function here is in the
// table below (tools/port/build.py reads it: stubs.listed), and every stub counts its calls in the
// status JSON's map `stub_calls` (port/status.h), which a boot dumps. The exact
// implementations (C_MTX44*) don't count.
//
// Neutral results (P1 stubs sound, GBA and THP's game-side player; P2 replaces them; AX and AI
// and AXFX are real: the decomp's AX and AXFX (game/src/ax, axfx: the build's
// sdk units) on port/audio/; THPSimple: the decomp's player on Aurora's decoders,
// game/patches/src/THPSimple.cpp.patch):
//   AXART  no-ops.
//   (GBA isn't here: port/sdk/gba.cpp keeps its no-device answer for ports without a GBA.)
//   GX    GXInitFifoLimits no-op; GXGetFifoStatus an idle, empty FIFO; GXWaitDrawDone waits
//          through Aurora's GXDrawDone; GXPeekZ the far plane (0xFFFFFF: nothing drawn there).
//
// Compiled with the game's flags (tools/port/build.py: the decomp's ax.h/axfx.h/axart.h come from
// the fallback headers, Aurora's ai.h/gba.h/gx.h/arq.h from Aurora).
#include <dolphin/arq.h>
#include <dolphin/ax.h>
#include <dolphin/axart.h>
#include <dolphin/gba.h>
#include <dolphin/gx.h>
#include <dolphin/mtx/mtx44ext.h>

#include <cstring>

#include "../status.h"

// FFCC_STUB_TABLE_BEGIN (tools/port/build.py: stubs.listed; keep one STUB_ENTRY per function)
#define FFCC_STUB_TABLE(STUB_ENTRY)                                                                    \
    /* AXART 2 */ STUB_ENTRY(AXARTInit) STUB_ENTRY(AXARTQuit)                                          \
    /* GX 4 */ STUB_ENTRY(GXInitFifoLimits) STUB_ENTRY(GXGetFifoStatus) STUB_ENTRY(GXWaitDrawDone)     \
    STUB_ENTRY(GXPeekZ) STUB_ENTRY(GXReadGP0Metric) STUB_ENTRY(GXReadGP1Metric)                        \
    /* real: ARQ 1, GX 1 */ STUB_ENTRY(ARQSetChunkSize) STUB_ENTRY(GXSetViewportv)
// FFCC_STUB_TABLE_END

#define STUB_CALL(name) ffcc::status::count("stub_calls", #name)

extern "C" {
// declarations Aurora's headers lack (the decomp's SDK has them)
void GXWaitDrawDone(void);
void GXPeekZ(u16 x, u16 y, u32* z);
}

extern "C" {

// ---- AXART -------------------------------------------------------------------------------------
void AXARTInit(void) { STUB_CALL(AXARTInit); }
void AXARTQuit(void) { STUB_CALL(AXARTQuit); }

// ---- GBA: real (port/sdk/gba.cpp on the embedded mGBA cores, port/gba/) -----------

// ---- GX ----------------------------------------------------------------------------------------
void GXInitFifoLimits(GXFifoObj* fifo, u32 hiWaterMark, u32 loWaterMark) {
    (void)fifo, (void)hiWaterMark, (void)loWaterMark;
    STUB_CALL(GXInitFifoLimits);
}
void GXGetFifoStatus(GXFifoObj* fifo, GXBool* overhi, GXBool* underlow, u32* fifoCount, GXBool* cpu_write,
                     GXBool* gp_read, GXBool* fifowrap) {
    (void)fifo;
    STUB_CALL(GXGetFifoStatus);
    if (overhi) *overhi = GX_FALSE;
    if (underlow) *underlow = GX_TRUE;   // empty: below the low watermark
    if (fifoCount) *fifoCount = 0;
    if (cpu_write) *cpu_write = GX_FALSE;
    if (gp_read) *gp_read = GX_FALSE;
    if (fifowrap) *fifowrap = GX_FALSE;
}
void GXWaitDrawDone(void) {
    STUB_CALL(GXWaitDrawDone);
    GXDrawDone();   // Aurora: flush and drain the FIFO (the game pairs this with GXSetDrawDone)
}
void GXPeekZ(u16 x, u16 y, u32* z) {
    (void)x, (void)y;
    STUB_CALL(GXPeekZ);
    if (z) *z = 0xFFFFFF;   // the far plane (Z24 max)
}

// GXPerf counters: 0 (no GP performance counters on PC; only the debug display reads them)
u32 GXReadGP0Metric(void) {
    STUB_CALL(GXReadGP0Metric);
    return 0;
}
u32 GXReadGP1Metric(void) {
    STUB_CALL(GXReadGP1Metric);
    return 0;
}

// ---- real: ARQ, GX ---------------------------------------------------------------------------
void ARQSetChunkSize(u32 size) { (void)size; }   // Aurora's ARQ transfers whole requests

// the SDK's vector form: {left, top, width, height, near, far}
void GXSetViewportv(const f32* v) { GXSetViewport(v[0], v[1], v[2], v[3], v[4], v[5]); }

// the C_MTX44 forms (and the PS ones) are the decomp's own src/mtx units now, their PS asm in C
// with the Gekko's arithmetic (port/gekko/psmath.h)

}  // extern "C"
