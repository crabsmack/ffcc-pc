// port/hud/minimap.cpp: the shared minimap renderer (see minimap.h). Moved out of the
// radar.cpp (C3) so the multiplayer HUD draws the same map and markers.
#include "minimap.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "../debug/crc32.h"
#include "texture.h"

namespace ffcc::hud::minimap {

int16_t s16(const uint8_t* p) {
    int16_t v;
    std::memcpy(&v, p, 2);
    return v;
}
uint16_t u16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}
uint32_t u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

bool player_active(const uint8_t* q, int chan) {
    return int8_t(q[kQuePlayerData + uint32_t(chan) * kPInfoSize + 3]) != 0;   // m_playerData[c].m_active
}

void player_pos(const uint8_t* q, int chan, int* x, int* z) {
    const uint8_t* p = q + kQuePlayerData + uint32_t(chan) * kPInfoSize + kPInfoMapPos;
    *x = s16(p);
    *z = s16(p + 2);
}

int radar_kind(const uint8_t* q, int chan) { return int(int8_t(q[kQueRadarType + uint32_t(chan)])); }

bool filter(const uint8_t* q, int chan, int kind, bool all, std::vector<Marker>& out, Marker* planted) {
    out.clear();
    int bxi = 0, bzi = 0;
    player_pos(q, chan, &bxi, &bzi);
    const int16_t bx = int16_t(bxi), bz = int16_t(bzi);
    bool have_plant = false;
    for (int i = 0; i < kEnemies; ++i) {
        const uint8_t* e = q + kQueEnemies + size_t(i) * kEntitySize;
        const int kind_e = int8_t(e[1]);
        const int radar = int8_t(e[2]);
        const uint16_t hp = u16(e + 4);
        const int dx = int16_t(s16(e + 8) - bx), dz = int16_t(s16(e + 10) - bz);
        const bool in_range = std::abs(dx) < kRangeX && std::abs(dz) < kRangeZ;
        const bool by_kind = all || kind == 1 || (kind == 3 && kind_e != 1);
        if (in_range && hp != 0 && radar != 0 && by_kind) {
            out.push_back(Marker{'E', i, dx, dz});
        } else if (planted && !have_plant && hp != 0 && radar != 0) {
            *planted = Marker{'E', i, std::clamp(dx, -kRangeX + 1, kRangeX - 1), std::clamp(dz, -kRangeZ + 1, kRangeZ - 1)};
            have_plant = true;
        }
    }
    const int count = std::clamp(int(int8_t(q[kQueMapItemCount])), 0, kMapItems);
    for (int i = 0; i < count; ++i) {
        const uint8_t* t = q + kQueMapItems + size_t(i) * kEntitySize;
        const int radar = int8_t(t[2]);
        const int dx = int16_t(s16(t + 8) - bx), dz = int16_t(s16(t + 10) - bz);
        const bool in_range = std::abs(dx) < kRangeX && std::abs(dz) < kRangeZ;
        if (in_range && radar != 0 && (all || kind == 3)) out.push_back(Marker{'T', i, dx, dz});
    }
    return have_plant;
}

const char* kind_name(int kind) {
    switch (kind) {
    case 0: return "Map";
    case 1: return "Monster radar";
    case 2: return "Scouter";
    case 3: return "Treasure radar";
    default: return "Radar";
    }
}

// ---- the area map (dvd/gba/mSS_M.mcd as Joybus loaded it) -----------------------------------
// A 32-byte header ("MCD ", "0.38", u32 tile offset, u32 map offset, u32, u16 width, u16 height in
// pixels), the tiles as one GBA BIOS LZ77 stream (type 0x10) of 4bpp 8x8 tiles, and at the map
// offset: s16 x, s16 y (the map's origin, map units), u32 data offset (from there), a u8 entry
// count per tile row, then the rows: bit 15 set = a run of (e & 0x3FF) tiles ((e >> 10) & 3),
// else a BG entry (tile 0-9, h flip 10, v flip 11, palette 12-15). Radar_LoadPalette: in palette 1 colours 2, 6 and 10
// are white, in palette 2 only 9 and 10; 0 transparent, the rest black, drawn half-blended. (Every entry was read as
// palette 1 until 2026-12-25: parts of the passages were black.)
namespace {
bool lz77(const uint8_t* d, size_t n, size_t off, std::vector<uint8_t>& out) {
    if (off + 4 > n || d[off] != 0x10) return false;
    const uint32_t size = u32(d + off) >> 8;
    out.clear();
    out.reserve(size);
    size_t p = off + 4;
    while (out.size() < size) {
        if (p >= n) return false;
        const uint8_t flags = d[p++];
        for (int bit = 0; bit < 8 && out.size() < size; ++bit) {
            if (flags & (0x80 >> bit)) {
                if (p + 1 >= n) return false;
                const int disp = ((d[p] & 0xF) << 8 | d[p + 1]) + 1, len = (d[p] >> 4) + 3;
                p += 2;
                if (size_t(disp) > out.size()) return false;
                for (int i = 0; i < len; ++i) out.push_back(out[out.size() - disp]);
            } else {
                if (p >= n) return false;
                out.push_back(d[p++]);
            }
        }
    }
    out.resize(size);
    return true;
}
}  // namespace

bool decode(const uint8_t* d, size_t n, Map& m, std::vector<uint8_t>& idx) {
    if (n < 0x20 || std::memcmp(d, "MCD ", 4) != 0) return false;
    const uint32_t tile_off = u32(d + 8), map_off = u32(d + 12);
    const int w = u16(d + 0x14), h = u16(d + 0x16);
    std::vector<uint8_t> tiles;
    if (!w || !h || w > 2048 || h > 2048 || size_t(map_off) + 8 > n || !lz77(d, n, tile_off, tiles)) return false;
    const int tw = w / 8, th = h / 8;
    m.ox = s16(d + map_off);
    m.oy = s16(d + map_off + 2);
    const uint32_t data_off = u32(d + map_off + 4);
    if (size_t(map_off) + 8 + size_t(th) > n) return false;
    const uint8_t* row_len = d + map_off + 8;
    size_t p = size_t(map_off) + data_off;
    idx.assign(size_t(tw) * 8 * size_t(th) * 8, 0);
    std::vector<uint16_t> line;
    for (int ty = 0; ty < th; ++ty) {
        line.clear();
        for (int k = 0; k < row_len[ty]; ++k) {
            if (p + 2 > n) return false;
            const uint16_t e = u16(d + p);
            p += 2;
            if (e & 0x8000) line.insert(line.end(), e & 0x3FF, uint16_t(((e >> 10) & 3) | 0x1000));
            else line.push_back(e);
        }
        for (int tx = 0; tx < tw && tx < int(line.size()); ++tx) {
            const uint16_t e = line[size_t(tx)];
            const size_t t = e & 0x3FF;
            if ((t + 1) * 32 > tiles.size()) continue;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const uint8_t b = tiles[t * 32 + size_t(y) * 4 + size_t(x) / 2];
                    const uint8_t v = x & 1 ? b >> 4 : b & 0xF;
                    const int px = e & 0x400 ? 7 - x : x, py = e & 0x800 ? 7 - y : y;
                    idx[size_t(ty * 8 + py) * size_t(tw * 8) + size_t(tx * 8 + px)] = uint8_t(v | (e >> 12) << 4);
                }
        }
    }
    m.w = tw * 8;
    m.h = th * 8;
    return true;
}

int load(Map& m, const uint8_t* file, size_t len, int up, bool shade) {
    const uint32_t key = file && len >= 0x20 ? ffcc::trace::Crc32{}.bytes(file, len).value : 0;
    up = std::clamp(up, 1, 4);
    if (key == m.key && up == m.up && (m.tex || !m.ok)) return 0;
    const ImTextureID old = m.tex;
    m = Map{};
    m.key = key;
    m.up = up;
    m.tex = old;   // reused by the next upload (updated in place, Aurora patch 0010)
    std::vector<uint8_t> idx;
    if (!key || !decode(file, len, m, idx)) {
        m.ok = false;
        return key ? -1 : 0;
    }
    m.ok = true;
    m.index_crc = ffcc::trace::Crc32{}.bytes(idx.data(), idx.size()).value;
    // the texture: half-blended, nearest-upscaled so ImGui's sampling stays sharp
    const int tw = m.w * up, th = m.h * up;
    std::vector<uint32_t> px(size_t(tw) * size_t(th));
    for (int y = 0; y < th; ++y)
        for (int x = 0; x < tw; ++x) {
            const uint8_t e = idx[size_t(y / up) * size_t(m.w) + size_t(x / up)], c = e & 0xF;
            const bool white = c == 10 || (e >> 4 == 2 ? c == 9 : c == 2 || c == 6);
            px[size_t(y) * size_t(tw) + size_t(x)] = c == 0 ? 0u : white ? 0x8CFFFFFFu : shade ? 0x6E000000u : 0u;
        }
    m.tex = update_texture(old, uint32_t(tw), uint32_t(th), px.data());
    return 1;
}

void draw_map(ImDrawList* list, const Map& m, ImVec2 p0, float s, int vx0, int vy0, int vw, int vh) {
    if (!m.ok || !m.tex) return;
    vx0 -= m.ox;   // the window, map pixels
    vy0 -= m.oy;
    const int ix0 = std::max(0, vx0), iy0 = std::max(0, vy0);
    const int ix1 = std::min(m.w, vx0 + vw), iy1 = std::min(m.h, vy0 + vh);
    if (ix1 > ix0 && iy1 > iy0)
        list->AddImage(m.tex, ImVec2(p0.x + float(ix0 - vx0) * s, p0.y + float(iy0 - vy0) * s),
                       ImVec2(p0.x + float(ix1 - vx0) * s, p0.y + float(iy1 - vy0) * s),
                       ImVec2(float(ix0) / float(m.w), float(iy0) / float(m.h)),
                       ImVec2(float(ix1) / float(m.w), float(iy1) / float(m.h)));
}

void draw_enemy(ImDrawList* list, ImVec2 at, float s) {
    list->AddCircleFilled(at, 2.5f * s, IM_COL32(235, 60, 50, 255));
    list->AddCircle(at, 2.5f * s, IM_COL32(40, 0, 0, 255), 0, std::max(1.0f, s * 0.5f));
}

void draw_treasure(ImDrawList* list, ImVec2 at, float s) {
    list->AddRectFilled(ImVec2(at.x - 2.5f * s, at.y - 2.5f * s), ImVec2(at.x + 2.5f * s, at.y + 2.5f * s),
                        IM_COL32(250, 200, 40, 255), 1.0f * s);
}

void draw_player(ImDrawList* list, ImVec2 at, float s, ImU32 colour) {
    const ImVec2 a(at.x, at.y - 3.5f * s), b(at.x + 3.5f * s, at.y), c(at.x, at.y + 3.5f * s), d(at.x - 3.5f * s, at.y);
    list->AddQuadFilled(a, b, c, d, colour);
    list->AddQuad(a, b, c, d, IM_COL32(0, 30, 60, 255), std::max(1.0f, s * 0.5f));
}

ImU32 player_colour(int chan) {
    // players 1-4, then 5-8: their own colours, apart from 1-4's
    static const ImU32 k[8] = {IM_COL32(80, 200, 255, 255), IM_COL32(255, 120, 200, 255), IM_COL32(120, 230, 110, 255),
                               IM_COL32(255, 150, 40, 255),  IM_COL32(250, 240, 90, 255),  IM_COL32(170, 130, 255, 255),
                               IM_COL32(60, 220, 200, 255),  IM_COL32(240, 80, 70, 255)};
    return k[chan & 7];
}

Window window_of(const std::vector<Marker>& ms, int aw, int ah) {
    int x0 = 0, x1 = 0, z0 = 0, z1 = 0;
    bool any = false;
    for (const Marker& m : ms) {
        if (m.type != 'P') continue;
        if (!any) {
            x0 = x1 = m.dx;
            z0 = z1 = m.dz;
            any = true;
        }
        x0 = std::min(x0, m.dx);
        x1 = std::max(x1, m.dx);
        z0 = std::min(z0, m.dz);
        z1 = std::max(z1, m.dz);
    }
    Window w;
    w.cx = (x0 + x1) >> 1;
    w.cz = (z0 + z1) >> 1;
    w.ww = std::max(kWinW, x1 - x0 + 2 * kRangeX);
    w.wh = std::max(kWinH, z1 - z0 + 2 * kRangeZ);
    if (w.ww * ah < w.wh * aw) w.ww = (w.wh * aw + ah - 1) / ah;
    else w.wh = (w.ww * ah + aw - 1) / aw;
    return w;
}

namespace {
const ImU32 kGbaPlayer[8] = {IM_COL32(56, 160, 248, 255),  IM_COL32(240, 48, 40, 255),   IM_COL32(88, 216, 48, 255),
                             IM_COL32(248, 168, 32, 255),  IM_COL32(250, 240, 90, 255),  IM_COL32(170, 130, 255, 255),
                             IM_COL32(60, 220, 200, 255),  IM_COL32(255, 120, 200, 255)};
// its sprite frame's colours on the GBA: 14 (the way in) green, 12 (a gate) tan; the other types seldom seen, as 12
ImU32 map_mark_colour(int type) { return type == 14 ? IM_COL32(64, 224, 160, 255) : IM_COL32(236, 200, 176, 255); }
ImU32 map_mark_edge(int type) { return type == 14 ? IM_COL32(8, 104, 72, 255) : IM_COL32(136, 80, 16, 255); }
}  // namespace

void draw_shared(ImDrawList* list, Map& map, const uint8_t* file, size_t len, const uint8_t* objs, const std::vector<Marker>& ms, const Window& win,
                 float s, const float r[4]) {
    const float pw = r[2], line = std::max(1.0f, s);
    const ImVec2 p0(r[0], r[1]), p1(r[0] + r[2], r[1] + r[3]);
    const float k = pw / float(win.ww);   // pixels per map unit
    const int vx0 = win.cx - win.ww / 2, vz0 = win.cz - win.wh / 2;
    const auto at = [&](int x, int z) { return ImVec2(p0.x + float(x - vx0) * k, p0.y + float(z - vz0) * k); };
    list->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 128));
    load(map, file, len, int(std::lround(k)), false);
    list->PushClipRect(p0, p1, true);
    draw_map(list, map, p0, k, vx0, vz0, win.ww, win.wh);
    const ImU32 edge = IM_COL32(16, 24, 24, 255);
    for (int i = 0; i < std::min<int>(objs[0], 32); ++i) {
        const uint8_t* e = objs + 8 + size_t(i) * 12;
        if (!(u32(objs + 4) >> i & 1)) continue;
        const int x0 = s16(e + 4), z0 = s16(e + 6), dx = s16(e + 8) - x0, dz = s16(e + 10) - z0;
        const int len = std::max(std::abs(dx), std::abs(dz)), n = (len + 4) / 8;
        for (int j = 0; j <= n; ++j) {
            const ImVec2 c = at(x0 + (n ? dx * j / n : 0), z0 + (n ? dz * j / n : 0));
            const float h = 3.0f * std::min(s, k);
            list->AddRectFilled(ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), map_mark_colour(e[0]));
            list->AddRect(ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), map_mark_edge(e[0]), 0, 0, std::max(1.0f, s * 0.75f));
        }
    }
    for (const Marker& m : ms) {
        const ImVec2 c = at(m.dx, m.dz);
        const float h = 3.0f * s;
        if (m.type == 'E')
            for (int pass = 0; pass < 2; ++pass) {   // a cross, dark edges under it
                const ImU32 col = pass ? IM_COL32(248, 176, 120, 255) : edge;
                const float t = (pass ? 1.2f : 2.6f) * s;
                list->AddLine(ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), col, t);
                list->AddLine(ImVec2(c.x - h, c.y + h), ImVec2(c.x + h, c.y - h), col, t);
            }
        else if (m.type == 'T') draw_treasure(list, c, s);
    }
    for (const Marker& m : ms)   // the players last, on top
        if (m.type == 'P') {
            list->AddCircleFilled(at(m.dx, m.dz), 4.0f * s, edge);
            list->AddCircleFilled(at(m.dx, m.dz), 3.2f * s, kGbaPlayer[m.index & 7]);
        }
    list->PopClipRect();
    list->AddRect(p0, p1, IM_COL32(48, 52, 56, 255), 0, 0, 3 * line);
    list->AddRect(p0, p1, IM_COL32(176, 180, 188, 255), 0, 0, line);
}

}  // namespace ffcc::hud::minimap
