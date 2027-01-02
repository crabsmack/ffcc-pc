// port/gba/panels.cpp: see panels.h
#include "panels.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "pane_layout.h"
#include "ppu/ppu.h"

namespace ffcc::panes::panels {
namespace {

constexpr uint32_t kGbaPause = 11;   // its SCREEN_PAUSE (screen.h)
constexpr uint32_t kGbaRadarType = 0x03002ED0;   // its gRadarType: map 0, monsters 1, scouter 2, treasure 3
constexpr uint32_t kGbaScouterHit = 0x03002DCC;   // its gScouterHit (radar.h): s8 enemy (-1 none), u8, s16 hp
constexpr uint32_t kGbaWindows = 0x030030B0;   // its gWindows[5] (window.h); the status window is 0: x 20, y 1 (tiles)
constexpr int kGbaEquip = 3;                   // its SCREEN_EQUIP (screen.h)
constexpr uint32_t kGbaBonusStr = 0x03002F20;   // its gBonusStr (session.h): char[2][65], "Bonus" and the condition

uint32_t over(uint32_t top, uint32_t under) {   // both straight alpha
    const int a = int(top >> 24), b = int(under >> 24) * (255 - a) / 255, sum = a + b;
    if (!sum) return 0u;
    uint32_t c = uint32_t(sum) << 24;
    for (int s = 0; s < 24; s += 8) c |= uint32_t((int(top >> s & 0xFF) * a + int(under >> s & 0xFF) * b) / sum) << s;
    return c;
}

// The bonus condition: below the map where the client writes it, on a see-through dark strip as wide as the map (map_x its
// left column), or along the map's bottom inside its frame, whose dark ground is enough (gba_bonus=map); a text wider than
// the map has the strip where it passes it
void shade_bonus(std::vector<uint32_t>& pixels, int map_x, bool on_map) {
    int x0 = kW, x1 = -1, y0 = kH, y1 = -1;   // the text
    for (int y = layout::kStatusH; y < kH; ++y)
        for (int x = 0; x < kW; ++x)
            if (pixels[size_t(y) * kW + size_t(x)] >> 24) {
                x0 = std::min(x0, x), x1 = std::max(x1, x);
                y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
    if (x1 < 0) return;
    const int up = on_map ? y1 + 2 - (layout::kStatusH - 4) : 0;   // the strip ends above the map's 3-line frame
    const int inset = on_map ? 3 : 0;
    const int left = std::max(0, std::min(map_x + inset, x0 - 2)), right = std::min(kW - 1, std::max(map_x + layout::kStatusX - 1 - inset, x1 + 2));
    const int top = std::max(on_map ? 0 : layout::kStatusH, y0 - 2 - up), bottom = std::min(kH - 1, y1 + 2 - up);
    for (int y = top; y <= bottom; ++y)
        for (int x = left; x <= right; ++x) {
            const int from = y + up;
            const uint32_t shade = on_map && x >= map_x && x < map_x + layout::kStatusX ? 0u : 0x90000000u;
            const uint32_t text = from >= layout::kStatusH && from < kH ? pixels[size_t(from) * kW + size_t(x)] : 0;
            uint32_t& to = pixels[size_t(y) * kW + size_t(x)];
            to = over(text, over(shade, up ? to : 0));
        }
    if (up)
        for (int y = std::max(bottom + 1, layout::kStatusH); y < kH; ++y) std::fill_n(&pixels[size_t(y) * kW], kW, 0u);
}

// one map for all: only the bonus text, on its strip at the pane's top, at the side of the window it belongs to
void only_bonus(std::vector<uint32_t>& pixels, bool right) {
    std::vector<uint32_t> was(pixels.begin() + layout::kStatusH * kW, pixels.end());
    std::fill(pixels.begin(), pixels.end(), 0u);
    int x0 = kW, x1 = -1, y0 = kH, y1 = -1;
    for (int y = 0; y < kH - layout::kStatusH; ++y)
        for (int x = 0; x < kW; ++x)
            if (was[size_t(y) * kW + size_t(x)] >> 24) {
                x0 = std::min(x0, x), x1 = std::max(x1, x);
                y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
    if (x1 < 0) return;
    const int pad = 4, w = std::min(kW, x1 - x0 + 1 + 2 * pad), h = std::min(kBonusLines, y1 - y0 + 1 + 4), left = right ? kW - w : 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int tx = x - pad + x0, ty = y - 2 + y0;
            const uint32_t t = tx >= 0 && tx < kW && ty >= 0 && ty < kH - layout::kStatusH ? was[size_t(ty) * kW + size_t(tx)] : 0;
            pixels[size_t(y) * kW + size_t(left + x)] = over(t, 0x90000000u);
        }
}

// one map for all with gba_bonus_font=gba, or where the game's lettering couldn't be read from the disc: the condition (the client's second line of text)
// in one line with a dark outline, at the pane's top, on the side of the window it belongs to
void one_line_bonus(std::vector<uint32_t>& pixels, bool right, int& capital, int& width) {
    std::vector<uint32_t> out(size_t(kW) * kBonusLine, 0u);
    constexpr int y0 = layout::kStatusH + 16;
    const auto inked = [&](int x, int y) { return pixels[size_t(y) * kW + size_t(x)] >> 24 != 0; };
    int x0 = kW, x1 = -1;
    for (int y = y0; y < y0 + 16; ++y)
        for (int x = 0; x < kW; ++x)
            if (inked(x, y)) x0 = std::min(x0, x), x1 = std::max(x1, x);
    int top = 16, base = 0;   // the first letter's lines, a capital's
    for (int x = x0; x <= x1; ++x) {
        bool any = false;
        for (int y = 0; y < 16; ++y)
            if (inked(x, y0 + y)) any = true, top = std::min(top, y), base = std::max(base, y);
        if (!any) break;
    }
    if (x1 >= 0) capital = base - top + 1;
    for (int x = x0; x <= x1 && x - x0 < kW - 2; ++x)
        for (int y = 0; y < 16; ++y)
            if (const int to = y + kBonusBase - 1 - base; to >= 0 && to < kBonusLine)
                out[size_t(to) * kW + size_t(x - x0 + 1)] = pixels[size_t(y0 + y) * kW + size_t(x)];
    std::fill(pixels.begin(), pixels.end(), 0u);
    width = 0;
    if (x1 < 0) return;   // no condition here
    const int w = width = std::min(kW, x1 - x0 + 3), left = right ? kW - w : 0;
    for (int y = 0; y < kBonusLine; ++y)
        for (int x = 0; x < w; ++x) {
            bool near = false;
            for (int j = std::max(0, y - 1); j <= std::min(kBonusLine - 1, y + 1) && !near; ++j)
                for (int i = std::max(0, x - 1); i <= std::min(w - 1, x + 1) && !near; ++i) near = out[size_t(j) * kW + size_t(i)] >> 24 != 0;
            pixels[size_t(y) * kW + size_t(left + x)] = over(out[size_t(y) * kW + size_t(x)], near ? 0xE0000000u : 0u);
        }
}

// A field menu's parts, brought together. The client lays them out over its whole screen: the list in the left 20 columns of
// tiles and the status window in the right 10, or one window anywhere, and a line of text on the lowest lines. Here the
// status window is beside the list (the option gba_stats; the equipment screen, whose choices change it, always has it), a
// right-hand player's are at the window's side, and the description is under the list on a see-through strip. They slide
// when a list opens over another.
void place_menu(Picture& p, bool right, const Style& style) {
    constexpr int kText = 144, kGap = 4;                   // the description's first line
    const int kList = p.status ? layout::kStatusX : kW;   // where the status window begins
    const bool stats = p.status && (style.stats || p.menu == kGbaEquip);
    int x0 = 20, x1 = 0, bottom = 0;   // the list's windows, in tiles and lines, from the tile maps: sprites (the hand) aside
    for (int bg = 0; bg < 3; ++bg) {
        uint16_t cnt, scroll;
        std::memcpy(&cnt, &p.io[size_t(0x08 + bg * 2)], 2);
        std::memcpy(&scroll, &p.io[size_t(0x12 + bg * 4)], 2);
        const size_t map = size_t(cnt >> 8 & 31) * 0x800;
        const int off = int(scroll & 255) - (scroll & 128 ? 256 : 0);
        for (int y = 0; y < 18; ++y)
            for (int x = 0; x < kList / 8; ++x) {
                uint16_t e;
                std::memcpy(&e, &p.vram[map + size_t(y * 32 + x) * 2], 2);
                if ((e & 0x3FF) == (bg < 2 ? 0x3FF : 0x2FF)) continue;
                x0 = std::min(x0, x), x1 = std::max(x1, x + 1);
                bottom = std::max(bottom, std::min(kText, (y + 1) * 8 - off));
            }
    }
    if (!x1) {   // nothing open yet
        p.placed = false;
        std::fill(p.pixels.begin(), p.pixels.end(), 0u);
        return;
    }
    const int end = x1 * 8;
    int t0 = kW, t1 = -1, top = kH, last = -1;   // the description
    for (int y = kText; y < kH; ++y)
        for (int x = 0; x < kW; ++x)
            if (p.pixels[size_t(y) * kW + size_t(x)] >> 24) t0 = std::min(t0, x), t1 = std::max(t1, x), top = std::min(top, y), last = std::max(last, y);
    const int list = !right ? std::min(0, 16 - x0 * 8) : std::max(0, (stats ? kList - kGap : kW) - end), status = right ? 0 : std::min(0, end + kGap - kList);
    // the text begins where the list does, unless it is too long for that
    const int text = t1 < 0 ? 0 : std::max(3 - t0, std::min(x0 * 8 + list + 2 - t0, kW - 4 - t1));
    // under the status window too where it is long enough to reach it
    const int line = std::max(bottom, stats && t1 + text + 3 >= kList + status ? 120 : 0) + 1;
    const int to[3] = {list, status, line};
    p.moving = false;
    for (int i = 0; i < 3; ++i) {
        p.at[i] = p.placed ? p.at[i] + std::clamp(to[i] - p.at[i], -8, 8) : to[i];
        p.moving |= p.at[i] != to[i];
    }
    p.placed = true;
    std::vector<uint32_t> out(kPixels, 0u);
    const auto put = [&](int x, int y, uint32_t c) {
        if (c >> 24 && x >= 0 && x < kW && y >= 0 && y < kH) out[size_t(y) * kW + size_t(x)] = over(c, out[size_t(y) * kW + size_t(x)]);
    };
    if (stats)
        for (int y = 0; y < kText; ++y)
            for (int x = kList; x < kW; ++x) put(x + p.at[1], y, p.pixels[size_t(y) * kW + size_t(x)]);
    if (t1 >= 0) {
        const int up = top - 2 - p.at[2], s0 = std::min(x0 * 8 + p.at[0], t0 + text - 3), s1 = std::max(end - 1 + p.at[0], t1 + text + 3);
        for (int y = top - 2; y <= last + 2; ++y)
            for (int x = s0; x <= s1; ++x) {
                put(x, y - up, 0x90000000u);
                if (y < kH && x >= text && x - text < kW) put(x, y - up, p.pixels[size_t(y) * kW + size_t(x - text)]);
            }
    }
    for (int y = 0; y < kText; ++y)
        for (int x = 0; x < kList; ++x) put(x + p.at[0], y, p.pixels[size_t(y) * kW + size_t(x)]);
    p.pixels.swap(out);
}

// one map for all: the enemy's data, apart from this player's bonus condition, for a card beside the map. In the map's look: the
// window's seven rows closer together, the item beside its "Items:", in light letters without the window's grey
constexpr int kCardRows = 6, kCardLine = 13, kCardPad = 4;
void take_card(Picture& p) {
    constexpr int kRow = 16, kText = 14, kGreyX = 12, kGreyY = 5, kGreyW = 134;   // the window's grey inside, on the GBA's screen at rest
    constexpr uint32_t kGrey = 0xFFC6C6C6u;
    int left = kGreyX, up = kGreyY;   // where it is now: a hit on this player shakes the GBA's picture
    for (int x = kGreyX - 5; x <= kGreyX + 5; ++x)
        if (p.pixels[size_t(60) * kW + size_t(x)] == kGrey) { left = x; break; }
    for (int y = 0; y <= kGreyY + 5; ++y)
        if (p.pixels[size_t(y) * kW + size_t(left)] == kGrey) { up = y; break; }
    ++p.card_made;
    p.card_h = kCardRows * kCardLine + 2 * kCardPad;
    std::vector<uint32_t> out(size_t(kW) * size_t(p.card_h), 0u);
    int widest = 0, items = 0;
    for (int row = 0; row <= kCardRows && p.enemy && !p.map; ++row) {
        const auto at = [&](int x, int y) { return p.pixels[size_t(up + 2 + row * kRow + y) * kW + size_t(left + x)]; };
        const auto lit = [](uint32_t c) { return (c & 0xFF) >= 0xF0 && (c >> 16 & 0xFF) >= 0xF0; };
        const auto dark = [](uint32_t c) { return (c & 0xFF) < 0x50; };
        bool white = false;   // the name and the HP are white with a dark edge, the rest dark with a light one
        int x0 = kGreyW, x1 = 0;
        for (int y = 0; y < kText; ++y)
            for (int x = 0; x < kGreyW; ++x) {
                const uint32_t c = at(x, y);
                white |= lit(c);
                if (lit(c) || dark(c)) x0 = std::min(x0, x), x1 = std::max(x1, x);
            }
        if (x1 < x0) continue;
        const int line = std::min(row, kCardRows - 1), to = row == kCardRows ? items + 6 : kCardPad + 1 + (row == 1 ? 0 : std::max(0, x0 - 4));
        for (int y = 0; y < kText; ++y)
            for (int x = x0; x <= x1; ++x) {
                const uint32_t c = at(x, y);
                const int tx = to + x - x0, ty = kCardPad - 1 + line * kCardLine + y;
                if (tx < 0 || tx >= kW) continue;
                uint32_t& o = out[size_t(ty) * kW + size_t(tx)];
                if (white ? lit(c) : dark(c)) o = 0xFFEEF9FDu;
                else if (white ? dark(c) : false) o = 0xC0000000u;
            }
        if (row == kCardRows - 1) items = to + x1 - x0;
        widest = std::max(widest, to + x1 - x0 + 1);
    }
    p.card_w = std::clamp(widest + kCardPad + 1, 130, kW);
    p.card.resize(size_t(p.card_w) * size_t(p.card_h));
    for (int y = 0; y < p.card_h; ++y)
        for (int x = 0; x < p.card_w; ++x) p.card[size_t(y) * size_t(p.card_w) + size_t(x)] = over(out[size_t(y) * kW + size_t(x)], 0x90000000u);
}

// What a player's own map shows (gba_map_label): the client never says, and only one player's is a map of the floor. In letters
// like the client's, white with a dark edge, 8 lines high
struct Glyph { char c; const char* row[8]; };
constexpr Glyph kGlyphs[] = {
    {'M', {"#...#", "#...#", "##.##", "##.##", "#.#.#", "#.#.#", "#...#", "#...#"}},
    {'E', {"####", "#...", "#...", "###.", "#...", "#...", "#...", "####"}},
    {'T', {"#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."}},
    {'a', {".....", ".##..", "...#.", "...#.", ".###.", "#..#.", "#..#.", ".####"}},
    {'e', {"....", ".##.", "#..#", "#..#", "####", "#...", "#..#", ".##."}},
    {'f', {"..#", ".#.", "###", ".#.", ".#.", ".#.", ".#.", ".#."}},
    {'i', {".", "#", ".", "#", "#", "#", "#", "#"}},
    {'m', {".....", "##.#.", "#.#.#", "#.#.#", "#.#.#", "#.#.#", "#.#.#", "#.#.#"}},
    {'n', {"...", "##.", "#.#", "#.#", "#.#", "#.#", "#.#", "#.#"}},
    {'o', {"....", ".##.", "#..#", "#..#", "#..#", "#..#", "#..#", ".##."}},
    {'p', {"....", "###.", "#..#", "#..#", "#..#", "###.", "#...", "#..."}},
    {'r', {"...", "#..", "#.#", "##.", "#..", "#..", "#..", "#.."}},
    {'s', {"....", ".##.", "#..#", "#...", ".##.", "...#", "#..#", ".##."}},
    {'t', {".#.", ".#.", "###", ".#.", ".#.", ".#.", ".#.", "..#"}},
    {'u', {"....", "#..#", "#..#", "#..#", "#..#", "#..#", "#.##", ".#.#"}},
    {'y', {"....", "#..#", "#..#", "#..#", ".#.#", "..#.", "..#.", ".#.."}},
    {' ', {"...", "...", "...", "...", "...", "...", "...", "..."}},
};
constexpr const char* kKinds[4] = {"Map", "Monsters", "Enemy info", "Treasure"};

void write_kind(Picture& p, int right, int top) {
    const auto glyph = [](char c) -> const Glyph& { return *std::find_if(std::begin(kGlyphs), std::end(kGlyphs) - 1, [c](const Glyph& g) { return g.c == c; }); };
    int w = 0;
    for (const char* c = kKinds[p.kind]; *c; ++c) w += int(std::strlen(glyph(*c).row[0])) + 1;
    for (const int edge : {1, 0}) {
        int x = right - w + edge;
        for (const char* c = kKinds[p.kind]; *c; ++c) {
            const Glyph& g = glyph(*c);
            for (int y = 0; y < 8; ++y)
                for (int i = 0; g.row[y][i]; ++i)
                    if (g.row[y][i] == '#') {
                        uint32_t& to = p.pixels[size_t(top + edge + y) * kW + size_t(x + i)];
                        to = over(edge ? 0xE6000000u : 0xFFFFFFFFu, to);
                    }
            x += int(std::strlen(g.row[0])) + 1;
        }
    }
}

// The scouter's window without the status window beside it: in the middle and at the bottom of a map's place, so that it is
// where the other players' maps are. Before an enemy is hit it is an empty grey box: nothing, or the map's frame and its name
void place_scouter(Picture& p, bool name) {
    constexpr int kEdge = 152;   // the status window's frame begins left of its own columns: not the scouter's
    int x0 = kEdge, x1 = -1, y0 = layout::kStatusH, y1 = -1;
    std::vector<uint32_t> was(p.pixels.begin(), p.pixels.begin() + layout::kStatusH * kW);
    for (int y = 0; y < layout::kStatusH; ++y) {
        for (int x = 0; x < kEdge; ++x)
            if (was[size_t(y) * kW + size_t(x)] >> 24) x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        std::fill_n(&p.pixels[size_t(y) * kW], layout::kStatusX, 0u);
    }
    if (x1 < 0) return;
    const int w = x1 - x0 + 1, h = y1 - y0 + 1, left = (layout::kStatusX - w) / 2, top = layout::kStatusH - h;
    if (p.enemy) {
        for (int y = 0; y < h; ++y) std::copy_n(&was[size_t(y0 + y) * kW + size_t(x0)], w, &p.pixels[size_t(top + y) * kW + size_t(left)]);
        return;
    }
    if (!name || w < 100 || h < 60) return;   // still opening
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int side = std::min({x, y, w - 1 - x, h - 1 - y}), cx = std::min(x, w - 1 - x), cy = std::min(y, h - 1 - y), corner = std::max(cx, cy);
            uint32_t c = 0x90000000u;
            if (corner < 7) c = side == 0 || corner == 6 ? 0xFF383430u : side == 1 || corner == 5 ? 0xFFBCB4B0u : 0xFF8C8680u;
            else if (side < 3) c = side == 1 ? 0xFFBCB4B0u : 0xFF383430u;
            p.pixels[size_t(top + y) * kW + size_t(left + x)] = c;
        }
    write_kind(p, left + w - 7, layout::kStatusH - 16);
}

}  // namespace

void draw(Picture& p, bool right, bool line, const Style& style) {
    const bool stats = style.stats && !style.shared;
    static gba::ppu::Renderer over_black, over_white;
    uint16_t io[gba::ppu::kIoHalfwords];
    std::memcpy(io, p.io.data(), sizeof io);
    io[0x00] &= uint16_t(~0x0800);   // DISPCNT: BG3 off
    io[0x28] |= 0x2000;              // BLDCNT: the backdrop colour can be mixed with, as BG3 could
    // the radar's screen frames the map with a copy of the backdrop in BG1 (backdrop.inc Bg_CopyBackdropToRadar: each map
    // entry BG3's plus 0xC4, in the same place): those entries empty (tile 0x3FF, as Bg_ClearMaps leaves them)
    // The map's layer (BG2) is as wide as the screen: on the lines where the copy was all that covered it, it is off too
    int copied[32] = {};   // per row of tiles: of the 30 seen, how many were the backdrop's
    for (size_t e = 0; e < 0x800; e += 2) {
        uint16_t bg1, bg3;
        std::memcpy(&bg1, &p.vram[0xE800 + e], 2);
        std::memcpy(&bg3, &p.vram[0xF800 + e], 2);
        if (bg1 != uint16_t(bg3 + 0xC4)) continue;
        bg1 = 0x3FF;
        std::memcpy(&p.vram[0xE800 + e], &bg1, 2);
        if (e % 64 < 60) ++copied[e / 64];
    }
    if (p.radar) {   // window 0 (the client uses none) over the status window's part: no map behind it, or nothing at all
        io[0x00] |= 0x2000;
        io[0x20] = uint16_t(layout::kStatusX << 8 | kW);       // WIN0H
        io[0x22] = uint16_t(layout::kStatusH);                 // WIN0V: from line 0
        io[0x24] = uint16_t(stats ? 0x3B : 0x00);              // WININ: everything but BG2, or nothing
    }
    uint16_t no_map[gba::ppu::kIoHalfwords];
    std::memcpy(no_map, io, sizeof io);
    no_map[0x00] &= uint16_t(~0x0400);
    for (size_t o = 0; o < p.oam.size(); o += 8) {   // the sign: 16 x 16 at 216, 144, a few pixels about when the screen shakes
        uint16_t a[2];
        std::memcpy(a, &p.oam[o], 4);
        const int y = a[0] & 0xFF, x = a[1] & 0x1FF;
        if ((a[0] & 0xC300) == 0 && (a[1] & 0xC000) == 0x4000 && std::abs(x - 216) <= 4 && std::abs(y - 144) <= 4) {
            a[0] = 0x0200;   // not drawn
            std::memcpy(&p.oam[o], a, 2);
        }
    }
    for (int white = 0; white < 2; ++white) {
        gba::ppu::Renderer& r = white ? over_white : over_black;
        p.pltt[0] = white ? 0xFF : 0;
        p.pltt[1] = white ? 0x7F : 0;
        r.reset();
        for (int y = 0; y < kH; ++y)
            r.draw_line(y, {p.vram.data(), p.pltt.data(), p.oam.data(), copied[y / 8] == 30 ? no_map : io,
                            uint8_t(y ? 0 : gba::ppu::kAffineAll)});
        r.finish_frame(io);
    }
    p.pixels.resize(kPixels);
    for (int i = 0; i < kPixels; ++i) {
        const uint32_t b = over_black.frame()[i], w = over_white.frame()[i];
        const int a = std::clamp(255 - (int(w >> 8 & 0xFF) - int(b >> 8 & 0xFF)), 0, 255);
        uint32_t c = 0;
        if (a)
            for (int s = 0; s < 24; s += 8) c |= uint32_t(std::min(255, int(b >> s & 0xFF) * 255 / a)) << s;
        p.pixels[size_t(i)] = c | uint32_t(a) << 24;
    }
    const bool name = style.label && !p.bonus.empty();   // in a dungeon: everywhere else every player's is the map
    if (style.shared && p.radar) {
        take_card(p);
    } else if (p.radar && !p.map && !stats) {
        place_scouter(p, name);
    } else if (p.radar && !p.map && !p.enemy) {   // the scouter's window before an enemy is hit: an empty grey box
        for (int y = 0; y < layout::kStatusH; ++y) std::fill_n(&p.pixels[size_t(y) * kW], layout::kStatusX, 0u);
        if (name) write_kind(p, layout::kStatusX - 7, layout::kStatusH - 16);
    }
    if (p.radar && p.map && name && !style.shared)   // above the bonus condition's line, which may fill it, or in its place
        write_kind(p, layout::kStatusX - 7, style.bonus_on_map && !style.bonus_apart ? layout::kStatusH - 32 : layout::kStatusH - 16);
    if (style.bonus_apart && p.radar) std::fill(p.pixels.begin() + layout::kStatusH * kW, p.pixels.end(), 0u);
    if (p.radar && !stats && right) {   // a right-hand player's: moved to the edge the status window leaves free
        const auto shift = [&](int from, int to, int most) {
            int last = -1;
            for (int y = from; y < to; ++y)
                for (int x = kW - 1; x > last; --x)
                    if (p.pixels[size_t(y) * kW + size_t(x)] >> 24) last = x;
            const int by = std::min(most, kW - 1 - last);
            if (last < 0 || by <= 0) return;
            for (int y = from; y < to; ++y) {
                uint32_t* row = &p.pixels[size_t(y) * kW];
                std::memmove(row + by, row, size_t(kW - by) * 4);
                std::fill_n(row, by, 0u);
            }
        };
        shift(0, layout::kStatusH, kW - layout::kStatusX);
        shift(layout::kStatusH, kH, kW - layout::kStatusX);   // the bonus condition's text: as far as it fits
    }
    if (line) one_line_bonus(p.pixels, right, p.capital, p.line_width);
    else if (p.menu) place_menu(p, right, style);
    else if (style.shared && p.radar) only_bonus(p.pixels, right);
    else if (p.radar) shade_bonus(p.pixels, !stats && right ? kW - layout::kStatusX : 0, style.bonus_on_map && p.map);   // never over enemy data
}

void take_bonus(Picture& p, const Globals& g) {
    const uint32_t mode = g.read32(g.gba, kGbaMode);
    p.field = mode == 0;
    p.bonus.clear();
    for (uint32_t i = 0; i < 64 && p.field; ++i) {
        const char ch = char(g.read8(g.gba, kGbaBonusStr + 65 + i));
        if (!ch) break;
        p.bonus += ch;
    }
}

void take(Picture& p, const gba::MemView& m, const Globals& g, bool bonus) {
    const uint32_t mode = g.read32(g.gba, kGbaMode), screen = g.read32(g.gba, kGbaScreen);
    const bool paused = mode == 0 && screen == kGbaPause;
    if (paused && p.taken) return;   // it only says "PAUSE", as the TV does: the map and the bonus stay as they were
    p.vram.assign(m.vram, m.vram + gba::ppu::kVramSize);
    p.pltt.assign(m.pltt, m.pltt + gba::ppu::kPlttSize);
    p.oam.assign(m.oam, m.oam + gba::ppu::kOamSize);
    p.io.assign(m.io, m.io + gba::ppu::kIoHalfwords * 2);
    p.see_tv = mode > 3 || paused;
    p.radar = mode == 0 && screen == 0;
    p.menu = mode == 0 && screen >= 1 && screen <= 10 ? int(screen) : 0;
    p.status = screen <= 5 && g.read32(g.gba, kGbaWindows + 16) == (1u << 16 | 20u);
    p.kind = int(g.read32(g.gba, kGbaRadarType) & 3);
    p.map = p.radar && p.kind != 2;
    const uint32_t hit = p.radar && !p.map ? g.read32(g.gba, kGbaScouterHit) : 0xFFu;
    p.enemy = int8_t(hit & 0xFF) >= 0 && int16_t(hit >> 16) > 0;
    if (bonus) take_bonus(p, g);
    ++p.taken;
}

void enlarge(const std::vector<uint32_t>& from, int w, int h, int k, std::vector<uint32_t>& to) {
    const size_t sw = size_t(w) * size_t(k);
    to.resize(sw * size_t(h) * size_t(k));
    for (int y = 0; y < h; ++y) {
        uint32_t* row = &to[size_t(y) * size_t(k) * sw];
        for (int x = 0; x < w; ++x) std::fill_n(row + x * k, k, from[size_t(y) * size_t(w) + size_t(x)]);
        for (int j = 1; j < k; ++j) std::memcpy(row + size_t(j) * sw, row, sw * 4);
    }
}

}  // namespace ffcc::panes::panels
