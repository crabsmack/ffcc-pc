// gx_modes.cpp: the SDK render-mode objects the game names and Aurora declares without defining.
//  Aurora's GXFrameBuffer.cpp defines GXNtsc480IntDf, GXNtsc480Int, GXPal528IntDf and
// GXMpal480IntDf; its GXFrameBuffer.h also declares GXNtsc480Prog, which graphic.cpp uses for the
// progressive-scan mode (CGraphic::Init: `mode ? &GXNtsc480Prog : &GXNtsc480IntDf`).
//
// Values: the SDK's documented GXNtsc480Prog (GXFrameBuf.c of the Dolphin SDK, as libogc's
// TVNtsc480Prog): NTSC progressive, a 640x480 EFB and XFB, the 640x480 VI window at origin (40, 0),
// single-field XFB, no field rendering, no AA, the centre sample pattern and the progressive
// vertical filter {0, 0, 21, 22, 21, 0, 0} (no deflicker), the same field order as Aurora's
// GXNtsc480Int above it.
#include <dolphin/gx.h>
#include <dolphin/vi.h>

extern "C" {
GXRenderModeObj GXNtsc480Prog = {
    VI_TVMODE_NTSC_PROG,
    640,
    480,
    480,
    40,
    0,
    640,
    480,
    VI_XFBMODE_SF,
    0,
    0,
    {6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6},
    {0, 0, 21, 22, 21, 0, 0},
};
}
