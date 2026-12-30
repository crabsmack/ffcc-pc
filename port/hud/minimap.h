// port/hud/minimap.h: the minimap renderer the overlays share (C3's single-player TV radar,
// port/hud/radar.h; H1's multiplayer HUD, port/hud/mphud.h): GbaQue's radar filter, the area map
// and the markers, drawn with Aurora's ImGui. Own code; the facts it follows are the decomp's
// GbaQueue::GetEnemyPos / GetTreasurePos / GetPlayerPos (game/src/gbaque.cpp) and the GBA client's
// radar map (game/gba/src/cli/main/radarmap.c), read for facts.
#pragma once

#include <imgui.h>

#include <cstdint>
#include <vector>

#include "view.h"

namespace ffcc::hud::minimap {

constexpr int kWinW = 160, kWinH = 128;          // the GBA radar's window (sMapX = x - 80, sMapY = y - 64)
constexpr int kRangeX = 0x50, kRangeZ = 0x40;    // GetEnemyPos / GetTreasurePos: |d| < range

int16_t s16(const uint8_t* p);
uint16_t u16(const uint8_t* p);
uint32_t u32(const uint8_t* p);

// GbaQue's player record c (GbaPInfo): active, the map position (world x, z / 3), the radar kind
bool player_active(const uint8_t* q, int chan);
void player_pos(const uint8_t* q, int chan, int* x, int* z);
int radar_kind(const uint8_t* q, int chan);

struct Marker {
    char type;   // 'E' enemy, 'T' treasure, 'P' player
    int index;   // the entry (enemy 0-63, treasure 0-15, player channel 0-3)
    int dx, dz;  // relative to the filter's base (filter()) or absolute map units (the HUD's)
};

// The markers channel `chan`'s GBA is sent: GetEnemyPos's and GetTreasurePos's filter, relative to
// m_playerData[chan].m_mapPosition with the kind `kind` (or no kind filter: `all`). A relative
// position is stored in a short, as the game does. planted (C3's control): the first enemy with HP
// and its radar flag the filter hides, clamped into the window; returns whether there was one.
bool filter(const uint8_t* q, int chan, int kind, bool all, std::vector<Marker>& out, Marker* planted);

const char* kind_name(int kind);

// The area map (dvd/gba/mSS_M.mcd as Joybus loaded it), decoded into palette indices and kept as a
// texture nearest-upscaled `up` times; one cache per overlay.
struct Map {
    uint32_t key = 0;   // CRC-32 of the file's bytes (0: none)
    int ox = 0, oy = 0, w = 0, h = 0, up = 1;   // origin (map units), size (pixels), texture upscale
    uint32_t index_crc = 0;
    ImTextureID tex = 0;
    bool ok = false;
};
// Decodes the map into colours (w x h: the palette << 4 | the colour in it); false if the file is not one.
bool decode(const uint8_t* d, size_t n, Map& m, std::vector<uint8_t>& idx);
// Brings `m` up to the view's file at upscale `up`; returns 1 when it decoded a new file, -1 when
// the file is not a map (m.ok false), 0 when nothing changed. shade false: only the passages, for a panel with its own ground.
int load(Map& m, const uint8_t* file, size_t len, int up, bool shade = true);
inline int load(Map& m, const GameView& v, int up, bool shade = true) { return load(m, v.map_file, v.map_len, up, shade); }

// Drawing (positions in the present target's pixels). draw_map: the map's window of map units
// [vx0, vx0 + vw) x [vy0, vy0 + vh) into the rect at p0, s pixels per map unit.
void draw_map(ImDrawList* list, const Map& m, ImVec2 p0, float s, int vx0, int vy0, int vw, int vh);
void draw_enemy(ImDrawList* list, ImVec2 at, float s);
void draw_treasure(ImDrawList* list, ImVec2 at, float s);
void draw_player(ImDrawList* list, ImVec2 at, float s, ImU32 colour);
ImU32 player_colour(int chan);   // 0-7 (players 5-8)

// The window (map units) around the players among the markers (absolute positions): their box plus the radar's reach, at
// least the radar's window, widened to the panel's shape aw:ah
struct Window {
    int cx = 0, cz = 0, ww = 0, wh = 0;
};
Window window_of(const std::vector<Marker>& ms, int aw, int ah);

// One map for everybody (panes::shared_map) into the rect r, in the GBA radar's look, s window pixels per GBA pixel: the area
// (file, len: its .mcd; map its cache), the gates and marks on it (objs: GbaQue's m_mapObjWork as LoadMapObj fills it, u8 count,
// +4 u32 drawn flags, +8 entries of 12: u8 type, +4 s16 x0, y0, x1, y1; radarmap Radar_DrawMapObjs's rows of 8 x 8 marks), then the
// markers. The launcher's preview draws by it too (port/online/gbapreview.cpp).
void draw_shared(ImDrawList* list, Map& map, const uint8_t* file, size_t len, const uint8_t* objs, const std::vector<Marker>& ms, const Window& win,
                 float s, const float r[4]);

}  // namespace ffcc::hud::minimap
