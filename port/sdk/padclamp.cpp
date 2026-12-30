// port/sdk/padclamp.cpp: the GameCube SDK's PADClamp, for the game's CPad::Frame (game/src/pad.cpp,
// TARGET_PC). Aurora's PADClamp (lib/dolphin/pad/pad.cpp) rescales the stick after the dead zone
// (x * max / (127 - min)) before the octagon clamp, which the SDK doesn't: a raw stick of 50 clamps
// to 35 on the console and 22 under Aurora, so the party's walk (stickXF/YF = stick / 128) and every
// state that follows from it would leave Dolphin's. This is the SDK's arithmetic as the CC0 decomp
// has it (game/src/pad/Padclamp.c: ClampStick, ClampTrigger, the ClampRegion constants; that unit
// isn't compiled into the port, whose PAD library is Aurora's). Measured with run.py's pad model:
// with these clamps the 7 corpus references' input0 agree with their movies on all 84,650 rows
// (the stick's D-pad bits depend on the clamped value: debug flag 0x100, threshold 1).
#include <dolphin/pad.h>

namespace {

// ClampRegion (Padclamp.c): triggers 30..180; main stick min 15, max 72, xy 40; C-stick 15, 59, 31
void clamp_stick(s8* px, s8* py, int max, int xy, int min) {
    int x = *px, y = *py;
    const int sx = x >= 0 ? 1 : -1, sy = y >= 0 ? 1 : -1;
    x = x < 0 ? -x : x;
    y = y < 0 ? -y : y;
    x = x <= min ? 0 : x - min;
    y = y <= min ? 0 : y - min;
    if (x == 0 && y == 0) {
        *px = *py = 0;
        return;
    }
    if (xy * y <= xy * x) {
        const int d = xy * x + (max - xy) * y;
        if (xy * max < d) {
            x = s8(xy * max * x / d);
            y = s8(xy * max * y / d);
        }
    } else {
        const int d = xy * y + (max - xy) * x;
        if (xy * max < d) {
            x = s8(xy * max * x / d);
            y = s8(xy * max * y / d);
        }
    }
    *px = s8(sx * x);
    *py = s8(sy * y);
}

void clamp_trigger(u8* t, int min, int max) {
    if (*t <= min) {
        *t = 0;
    } else {
        if (*t > max) *t = u8(max);
        *t = u8(*t - min);
    }
}

}  // namespace

extern "C" void port_sdk_pad_clamp(PADStatus* status) {
    for (int i = 0; i < PAD_CHANMAX; ++i) {
        if (status[i].err != PAD_ERR_NONE) continue;
        clamp_stick(&status[i].stickX, &status[i].stickY, 72, 40, 15);
        clamp_stick(&status[i].substickX, &status[i].substickY, 59, 31, 15);
        clamp_trigger(&status[i].triggerLeft, 30, 180);
        clamp_trigger(&status[i].triggerRight, 30, 180);
    }
}
