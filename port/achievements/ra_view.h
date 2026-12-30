// port/achievements/ra_view.h: RetroAchievements' view of the game's memory (see
// achievements_game.h and tools/port/gen_ra_view.py). Shared by ra_view.cpp (the game's flags: it reads the
// game's globals, ffcc.exe only; port/skeleton_game.cpp has stand-ins) and ra_read.cpp (the port's flags:
// the per-frame image, the reads, FFCC_RA_VIEW_CHECK). Plain C types only (the game's flags put MSL first).
#pragma once

#include <cstdint>

// the generated tables' records (ra_view_game.inc)
struct RaRun {
    uint32_t gc, nat;
    uint8_t width;
    uint32_t count;
};
struct RaBitField {
    uint8_t lo, width, gc_lo;
};
struct RaBitPattern {
    uint8_t n;
    RaBitField f[32];
};
struct RaBits {
    uint32_t gc, nat;
    uint16_t pattern;
};

// the trace row's fields the view holds, as the game's own state gives them (port/runtime/game_rows.cpp's
// rules), to set beside the same fields digest_gc.cpp computes from the view
struct RaNativeRow {
    int32_t game_frame, scene, timerA, script_time;
    uint32_t map, variant, script_hash, flags_crc, inventory_crc, caravan_crc, mon_crc;
    uint8_t single, paused;
};

extern "C" {
uint32_t port_ra_view_addr(void);                     // RetroAchievements' address of the first byte (Game)
uint32_t port_ra_view_size(void);                     // the region's GameCube size (0: no view, the skeleton)
void port_ra_view_mask(uint8_t* mask);                // 1 for each byte the view shows
void port_ra_view_build(uint8_t* img, int plant);     // the console's bytes now (plant: the native order)
void port_ra_view_native(RaNativeRow* r);             // the native row's fields now
void port_ra_view_map(uint32_t* map, uint32_t* variant);   // the map the game is on (port/debug/played_log.cpp)
}
