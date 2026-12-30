// port/achievements/ra_view.cpp: the game's globals as RetroAchievements' GameCube sets read them
// (ra_view.h). Compiled with the game's flags and headers (tools/port/build.py
// GAME_FLAG_PORT), linked only into ffcc.exe. The tables are tools/port/gen_ra_view.py's, from the decomp
// headers laid out twice (native and 32-bit): each run a field's values from the native object to the
// console's big-endian bytes, each bits entry a bitfield word repacked in MWCC's order.
#include "ffcc/game.h"

#include "../runtime/digest_native.h"
#include "../debug/crc32.h"
#include "ra_view.h"

#include "ra_view_game.inc"

static_assert(sizeof(CGame) == RA_VIEW_GAME_NATIVE_SIZE, "CGame's native layout changed: run tools/port/gen_ra_view.py");

namespace {

const unsigned char* native() { return reinterpret_cast<const unsigned char*>(&Game); }

}  // namespace

extern "C" uint32_t port_ra_view_addr(void) { return RA_VIEW_GAME_GC_ADDR; }
extern "C" uint32_t port_ra_view_size(void) { return RA_VIEW_GAME_GC_SIZE; }

extern "C" void port_ra_view_mask(uint8_t* mask) {
    __builtin_memset(mask, 0, RA_VIEW_GAME_GC_SIZE);
    for (const RaRun& r : kRaRunsGame) __builtin_memset(mask + r.gc, 1, size_t(r.width) * r.count);
    for (int i = 0; i < RA_VIEW_GAME_BITS; ++i) __builtin_memset(mask + kRaBitsGame[i].gc, 1, 4);
}

extern "C" void port_ra_view_build(uint8_t* img, int plant) {
    const unsigned char* n = native();
    for (const RaRun& r : kRaRunsGame) {
        const unsigned char* s = n + r.nat;
        uint8_t* d = img + r.gc;
        if (r.width == 1 || plant) {   // bytes as they are (plant: a wider value in the native order)
            __builtin_memcpy(d, s, size_t(r.width) * r.count);
            continue;
        }
        for (uint32_t e = 0; e < r.count; ++e, s += r.width, d += r.width)
            for (uint32_t k = 0; k < r.width; ++k) d[k] = s[r.width - 1 - k];   // the console's big-endian value
    }
    for (int i = 0; i < RA_VIEW_GAME_BITS; ++i) {
        const RaBits& b = kRaBitsGame[i];
        uint32_t w;
        __builtin_memcpy(&w, n + b.nat, 4);
        if (plant) {
            __builtin_memcpy(img + b.gc, &w, 4);
            continue;
        }
        const RaBitPattern& p = kRaBitPatternsGame[b.pattern];
        uint32_t o = 0;
        for (int k = 0; k < p.n; ++k) {
            const uint32_t m = p.f[k].width >= 32 ? 0xFFFFFFFFu : (1u << p.f[k].width) - 1;
            o |= ((w >> p.f[k].lo) & m) << p.f[k].gc_lo;
        }
        img[b.gc] = uint8_t(o >> 24), img[b.gc + 1] = uint8_t(o >> 16), img[b.gc + 2] = uint8_t(o >> 8), img[b.gc + 3] = uint8_t(o);
    }
}

extern "C" void port_ra_view_map(uint32_t* map, uint32_t* variant) {
    *map = Game.m_currentMapId;
    *variant = Game.m_currentMapVariantId;
}

// the same fields as port/runtime/game_rows.cpp's fill(), from the same state
extern "C" void port_ra_view_native(RaNativeRow* r) {
    using namespace ffcc::runtime;
    const CGame::CGameWork& gw = Game.m_gameWork;
    r->game_frame = gw.m_frameCounter;
    r->scene = Game.m_currentSceneId;
    r->map = Game.m_currentMapId;
    r->variant = Game.m_currentMapVariantId;
    r->single = gw.m_menuStageMode;
    r->paused = gw.m_gamePaused;
    r->script_hash = ffcc::trace::fnv1a32(Game.m_currentScriptName, sizeof Game.m_currentScriptName);
    r->timerA = gw.m_timerA;
    r->script_time = gw.m_scriptGlobalTime;
    r->flags_crc = flags_crc(gw, Game.m_caravanWorkArr);
    r->inventory_crc = inventory_crc(Game.m_caravanWorkArr);
    r->caravan_crc = caravan_crc(Game.m_caravanWorkArr);
    r->mon_crc = mon_crc(Game.m_monWorkArr);
}
