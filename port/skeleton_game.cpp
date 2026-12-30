// port/skeleton_game.cpp: a stand-in for the game's main, linked only into ffcc-skeleton.exe
// (tools/port/build.py). It runs frames the way the game's loop does (one CPad::Frame hook and pad
// read, one VIWaitForRetrace each), so port/main.cpp's whole path (MEM1, the disc check, Aurora,
// OSInit, FFCC_ROWS, the status JSON, port/runtime's rows, pad replay, capture) runs and can be
// tested before the game itself links.
#include <dolphin/pad.h>
#include <dolphin/vi.h>

#include <cstdlib>

extern "C" void port_frame_hook(void);
extern "C" void port_vi_init(void);
extern "C" int port_pad_replay_read(PADStatus* status);

void ffcc_game_main(int, char**) {
    port_vi_init();
    const char* r = std::getenv("FFCC_ROWS");
    const long long frames = r && *r ? std::atoll(r) + 1 : 60;   // FFCC_ROWS ends the run inside the hook
    for (long long i = 0; i < frames; ++i) {
        port_frame_hook();
        PADStatus pads[4];
        if (!port_pad_replay_read(pads)) PADRead(pads);   // as CPad::Frame (game/src/pad.cpp)
        VIWaitForRetrace();
        VIWaitForRetrace();   // the game's CGraphic::Flip waits for 2 retraces per frame
    }
}

// port/achievements/ra_view.cpp reads the game's globals (ffcc.exe only): the skeleton has no game, so its
// RetroAchievements view is empty (every read shows nothing)
#include "achievements/ra_view.h"
extern "C" uint32_t port_ra_view_addr(void) { return 0; }
extern "C" uint32_t port_ra_view_size(void) { return 0; }
extern "C" void port_ra_view_mask(uint8_t*) {}
extern "C" void port_ra_view_build(uint8_t*, int) {}
extern "C" void port_ra_view_native(RaNativeRow*) {}
extern "C" void port_ra_view_map(uint32_t*, uint32_t*) {}
