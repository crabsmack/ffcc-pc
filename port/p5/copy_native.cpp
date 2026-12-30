// port/p5/copy_native.cpp: the blur family's low-resolution copy at the console's size.
//
// CGraphic::CreateSmallBackTexture (game/src/graphic.cpp) draws the picture at half size and copies it; the depth
// of field (RenderDOF), the screen blur (RenderBlur) and the characters' blur (pppBlurChara) magnify that copy over
// the screen, and its low resolution is the blur. Aurora scales a copy with the EFB, so at an internal resolution
// above 1x the copy had as many texels as the screen and blurred nothing (mog_paint's background at 2x: 1.35-1.45
// times Dolphin's detail, 1.00 at 1x). The game asks for the copy at its logical size here (Aurora patch 0066:
// GXAuroraSetCopyNative, a box-filtered copy of the scaled EFB); at 1x nothing changes. FFCC_PLANT=copy_scaled
// leaves the copy scaled (the planted control: picture_tests' FAR score at 2x). Status: copy_native_calls (the
// game's requests), copy_native_resized (copies Aurora made smaller than the EFB's scale would).
#include <aurora/copy_native.h>

#include <cstdlib>
#include <cstring>

#include "../status.h"

namespace {
int g_plant = -1;
long long g_calls = 0;
}  // namespace

extern "C" void port_copy_native(int on) {
    if (g_plant < 0) {
        const char* p = std::getenv("FFCC_PLANT");
        g_plant = p && std::strcmp(p, "copy_scaled") == 0;
    }
    if (g_plant) return;
    GXAuroraSetCopyNative(on ? 1 : 0);
    if (on) {
        ++g_calls;
        ffcc::status::set("copy_native_calls", g_calls);
    } else {
        ffcc::status::set("copy_native_resized", static_cast<long long>(GXAuroraCopyNativeCount()));
    }
}
