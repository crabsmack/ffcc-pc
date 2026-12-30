// SPDX-License-Identifier: MPL-2.0
// port/gba/ppu/ppu.cpp: the native GBA picture processor (see ppu.h).
//
// The model (mGBA's software renderer's, which A5 matches pixel for pixel): a line is a row of
// 32-bit pixels, the color in the low 24 bits and the pixel's flags on top: its priority (bits
// 30-31), the layer index (28-29), "is a background" (27), "blend again after the sprites" (26),
// first target (25), second target / inside the OBJ window (24). A larger flag word is further
// back, so a layer drawn later lands under what is there unless the pixel above is a first target
// and the new one a second target, in which case the two blend. The row starts as the backdrop
// (marked unwritten), the line is cut into spans by the windows, and each span draws, for
// priorities 0..3, that priority's objects and then its backgrounds BG0..BG3. Objects are drawn
// first into a layer of their own (in OAM order, within the hardware's per-line cycle budget) and
// composited into the row at their priority. Text backgrounds read tiles per pixel; affine ones
// step a 24.8 position per pixel and the reference point per line; mosaic holds a source pixel
// over a block of pixels aligned to the screen.
#include "ppu.h"

#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace ffcc::gba::ppu {
namespace {

constexpr uint32_t kPriority = 0xC0000000, kIsBackground = 0x08000000, kUnwritten = 0xFC000000,
                   kReblend = 0x04000000, kTarget1 = 0x02000000, kTarget2 = 0x01000000, kObjwin = 0x01000000,
                   kOrderMask = 0xF8000000;
constexpr int kOffsetPriority = 30, kOffsetIndex = 28;
constexpr uint32_t kWhite = 0x00FFFFFF;
constexpr int kEnabledMax = 4;
constexpr int kVerticalTotal = 228;
constexpr int kObjLength = 1210, kObjHblankFreeLength = 954;
constexpr int kMaxWindows = 8;   // mGBA keeps 5; two wrapping windows can make more
constexpr int kPad = 32;   // row slack: an affine mosaic object may run past the span (and the screen)

enum Effect { kNone = 0, kAlpha = 1, kBrighten = 2, kDarken = 3 };
enum ObjMode { kObjNormal = 0, kObjSemi = 1, kObjWindow = 2 };

constexpr int kObjSizes[16][2] = {{8, 8},   {16, 16}, {32, 32}, {64, 64}, {16, 8}, {32, 8}, {32, 16}, {64, 32},
                                  {8, 16},  {8, 32},  {16, 32}, {32, 64}, {0, 0},  {0, 0}, {0, 0},   {0, 0}};

// window control bits
constexpr bool wc_bg(uint8_t c, int i) { return (c >> i) & 1; }
constexpr bool wc_obj(uint8_t c) { return (c >> 4) & 1; }
constexpr bool wc_blend(uint8_t c) { return (c >> 5) & 1; }

inline bool writable(uint32_t p) { return (p & 0xFE000000) != 0; }

// FFCC_GBA_PPU_SLOW=1 draws as the renderer did before this fix (every line's palettes converted,
// text backgrounds a pixel at a time): the control for the faster paths, which draw the same pixels
bool ppu_slow() {
    static const bool slow = [] {
        const char* v = std::getenv("FFCC_GBA_PPU_SLOW");
        return v && *v == '1';
    }();
    return slow;
}
inline uint16_t ld16(const uint8_t* m, uint32_t off) { return uint16_t(m[off] | m[off + 1] << 8); }
inline uint32_t ld32(const uint8_t* m, uint32_t off) {
    return uint32_t(m[off]) | uint32_t(m[off + 1]) << 8 | uint32_t(m[off + 2]) << 16 | uint32_t(m[off + 3]) << 24;
}

uint32_t from555(uint16_t v) {
    uint32_t c = uint32_t(v & 0x1F) << 3 | uint32_t((v >> 5) & 0x1F) << 11 | uint32_t((v >> 10) & 0x1F) << 19;
    return c | ((c >> 5) & 0x070707);
}

uint32_t brighten(uint32_t color, unsigned y) {
    uint32_t c = 0;
    for (uint32_t m : {0xFFu, 0xFF00u, 0xFF0000u}) {
        const uint32_t a = color & m;
        c |= (a + ((m - a) * y) / 16) & m;
    }
    return c;
}

uint32_t darken(uint32_t color, unsigned y) {
    uint32_t c = 0;
    for (uint32_t m : {0xFFu, 0xFF00u, 0xFF0000u}) {
        const uint32_t a = color & m;
        c |= (a - (a * y) / 16) & m;
    }
    return c;
}

// weightA * colorA + weightB * colorB, per 8-bit channel, / 16, saturated
uint32_t mix(unsigned wa, uint32_t ca, unsigned wb, uint32_t cb) {
    uint32_t c = 0, a = ca & 0xFF, b = cb & 0xFF;
    c |= ((a * wa + b * wb) / 16) & 0x1FF;
    if (c & 0x100) c = 0xFF;
    a = ca & 0xFF00, b = cb & 0xFF00;
    c |= ((a * wa + b * wb) / 16) & 0x1FF00;
    if (c & 0x10000) c = (c & 0xFF) | 0xFF00;
    a = ca & 0xFF0000, b = cb & 0xFF0000;
    c |= ((a * wa + b * wb) / 16) & 0x1FF0000;
    if (c & 0x1000000) c = (c & 0xFFFF) | 0xFF0000;
    return c;
}

int32_t ref_point(uint16_t lo, uint16_t hi) {   // BGxX/BGxY: 28 bits, sign-extended
    const uint32_t v = (uint32_t(hi) << 16 | lo) << 4;
    return int32_t(v) >> 4;
}

struct WinCtl {
    uint8_t packed = 0;
    int8_t priority = 0;
};

struct Span {
    uint8_t end;
    WinCtl ctl;
};

struct WinN {
    uint8_t h_start, h_end, v_start, v_end;
    WinCtl ctl;
};

struct Bg {
    int index;
    int* enabled;
    unsigned priority;
    uint32_t char_base, screen_base;
    bool mosaic, multipalette, overflow;
    int size;
    bool target1, target2;
    int hofs, vofs;
    int16_t dx, dmx, dy, dmy;
    int32_t sx, sy;
    uint32_t flags, objwin_flags;
    bool objwin_force, objwin_only, variant;
};

struct Sprite {
    uint16_t a, b, c;
    int16_t y, end_y, cycles;
    int index;
};

}  // namespace

struct Renderer::State {
    const uint8_t* vram;
    const uint8_t* oam;
    uint16_t dispcnt;
    int mode;
    bool objwin_enabled;
    uint16_t mosaic;
    Effect effect;
    bool t1_obj, t1_bd, t2_obj, t2_bd;
    unsigned blda, bldb, bldy;
    WinN win[2];
    WinCtl winout, objwin, current;
    Span spans[kMaxWindows];
    int n_spans;
    int start, end;
    bool force_target1;
    int sprite_cycles;
    Bg bg[4];
    const uint32_t* normal;    // the renderer's converted palettes (convert_palettes), 512 entries each
    const uint32_t* variant;
    const Sprite* sprites;     // the renderer's parsed OAM (clean_oam) and how many
    int n_sprites;
    uint32_t row[kWidth + kPad];
    uint32_t sprite_layer[kWidth + kPad];
};

namespace {
using State = Renderer::State;

int mosaic_bg_h(const State& r) { return r.mosaic & 0xF; }
int mosaic_bg_v(const State& r) { return (r.mosaic >> 4) & 0xF; }
int mosaic_obj_h(const State& r) { return (r.mosaic >> 8) & 0xF; }
int mosaic_obj_v(const State& r) { return (r.mosaic >> 12) & 0xF; }

// ---- the windows: cut the line into spans ------------------------------------------------------
// A window inserted over the spans so far (winout first, then window 1, then window 0 on top):
// the span it starts in is split, the spans it covers are replaced, the rest kept.
void insert_window(State& r, const WinN& w) {
    if (w.h_end == 0) return;
    int start_x = 0;
    for (int a = 0; a < r.n_spans; ++a) {
        if (w.h_start < r.spans[a].end) {
            const Span old = r.spans[a];
            if (w.h_start > start_x) {   // the window starts inside this span: keep its head
                for (int n = r.n_spans++; n > a; --n) r.spans[n] = r.spans[n - 1];
                r.spans[a].end = w.h_start;
                ++a;
            }
            r.spans[a].ctl = w.ctl;
            r.spans[a].end = w.h_end;
            if (w.h_end >= old.end) {   // drop the spans the window covers
                for (++a; r.n_spans > a + 1 && w.h_end >= r.spans[a].end; ++a) {
                    r.spans[a] = r.spans[a + 1];
                    --r.n_spans;
                }
            } else {                    // the window ends inside the old span: its tail follows
                ++a;
                for (int n = r.n_spans++; n > a; --n) r.spans[n] = r.spans[n - 1];
                r.spans[a] = old;
            }
            return;
        }
        start_x = r.spans[a].end;
    }
}

void add_window(State& r, const WinN& w) {
    if (w.h_end > kWidth || w.h_end < w.h_start) {   // wraps: two pieces
        WinN head = w, tail = w;
        head.h_start = 0;
        tail.h_end = kWidth;
        insert_window(r, head);
        insert_window(r, tail);
    } else {
        insert_window(r, w);
    }
}

// ---- blend flags per background, for the current span ------------------------------------------
void update_flags(State& r, Bg& bg) {
    uint32_t flags = bg.priority << kOffsetPriority | uint32_t(bg.index) << kOffsetIndex | kIsBackground;
    if (bg.target2) flags |= kTarget2;
    uint32_t objwin_flags = flags;
    if (r.effect == kAlpha) {
        if (r.blda == 0x10 && r.bldb == 0) {
            flags &= ~kTarget2;
            objwin_flags &= ~kTarget2;
        } else if (bg.target1) {
            if (wc_blend(r.current.packed)) flags |= kTarget1;
            if (wc_blend(r.objwin.packed)) objwin_flags |= kTarget1;
        }
    }
    bg.flags = flags;
    bg.objwin_flags = objwin_flags;
    bg.variant = bg.target1 && wc_blend(r.current.packed) && (r.effect == kBrighten || r.effect == kDarken);
}

void prepare_span(State& r) {
    if (r.objwin_enabled) {
        for (Bg& bg : r.bg) {
            bg.objwin_force = wc_bg(r.objwin.packed, bg.index) && wc_bg(r.current.packed, bg.index);
            bg.objwin_only = !wc_bg(r.objwin.packed, bg.index);
        }
    }
    static constexpr int kDrawn[8][4] = {{1, 1, 1, 1}, {1, 1, 1, 0}, {0, 0, 1, 1}, {0, 0, 1, 0},
                                         {0, 0, 1, 0}, {0, 0, 1, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
    for (Bg& bg : r.bg)
        if (kDrawn[r.mode][bg.index] && *bg.enabled == kEnabledMax) update_flags(r, bg);
}

// ---- compositing ----------------------------------------------------------------------------------
inline void comp_blend_objwin(const State& r, uint32_t* p, uint32_t color, uint32_t cur) {
    if (color >= cur) {
        if ((cur & kTarget1) && (color & kTarget2)) color = mix(r.blda, cur, r.bldb, color);
        else color = cur & (0x00FFFFFF | kReblend | kObjwin);
    } else {
        color = (color & ~kTarget2) | (cur & kObjwin);
    }
    *p = color;
}

inline void comp_blend(const State& r, uint32_t* p, uint32_t color, uint32_t cur) {
    if (color >= cur) {
        if ((cur & kTarget1) && (color & kTarget2)) color = mix(r.blda, cur, r.bldb, color);
        else color = cur & (0x00FFFFFF | kReblend | kObjwin);
    } else {
        color &= ~kTarget2;
    }
    *p = color;
}

inline void comp_noblend_objwin(uint32_t* p, uint32_t color, uint32_t cur) {
    *p = color < cur ? color | (cur & kObjwin) : cur & (0x00FFFFFF | kReblend | kObjwin);
}

inline void comp_noblend(uint32_t* p, uint32_t color, uint32_t cur) {
    *p = color >= cur ? cur & (0x00FFFFFF | kReblend | kObjwin) : color;
}

// One background's palette choice for the current span (mGBA's PREPARE_OBJWIN and the palette pick)
struct BgDraw {
    const uint32_t* palette;
    const uint32_t* objwin_palette;
    bool slow;    // the OBJ window is on: per-pixel window test
    bool blend;   // the background is a second target
};

BgDraw bg_draw(const State& r, const Bg& bg) {
    BgDraw d;
    d.palette = bg.variant ? r.variant : r.normal;
    d.objwin_palette = r.normal;
    d.slow = r.objwin_enabled;
    if (d.slow && bg.target1 && wc_blend(r.objwin.packed) && (r.effect == kBrighten || r.effect == kDarken))
        d.objwin_palette = r.variant;
    d.blend = (bg.flags & kTarget2) != 0;
    return d;
}

// A background pixel with palette index `idx` (non-zero) at x.
inline void put_bg(State& r, const Bg& bg, const BgDraw& d, int x, unsigned idx) {
    uint32_t* p = &r.row[x];
    const uint32_t cur = *p;
    if (!writable(cur)) return;
    if (d.slow) {
        if (!(bg.objwin_force || (!(cur & kObjwin)) == bg.objwin_only)) return;
        uint32_t color, flags = bg.flags;
        if (cur & kObjwin) {
            flags = bg.objwin_flags;
            color = d.objwin_palette[idx];
        } else if ((cur & (kIsBackground | kReblend)) == kReblend) {
            color = r.normal[idx];
        } else {
            color = d.palette[idx];
        }
        if (d.blend) comp_blend_objwin(r, p, color | flags, cur);
        else comp_noblend_objwin(p, color | flags, cur);
    } else {
        const uint32_t color = (cur & (kIsBackground | kReblend)) == kReblend ? r.normal[idx] : d.palette[idx];
        if (d.blend) comp_blend(r, p, color | bg.flags, cur);
        else comp_noblend(p, color | bg.flags, cur);
    }
}

// ---- text backgrounds -----------------------------------------------------------------------------
struct TextMap {
    const uint8_t* vram;
    unsigned y_base;   // the map row, in halfwords
    int size;
    uint16_t at(int local_x) const {
        unsigned x_base = unsigned(local_x) & 0xF8;
        if (size & 1) x_base += (unsigned(local_x) & 0x100) << 5;
        return ld16(vram, (y_base + (x_base >> 3)) << 1);
    }
};

constexpr uint16_t map_tile(uint16_t m) { return m & 0x3FF; }
constexpr bool map_hflip(uint16_t m) { return m & 0x400; }
constexpr bool map_vflip(uint16_t m) { return m & 0x800; }
constexpr unsigned map_palette(uint16_t m) { return (m & 0xF000) >> 12; }

void draw_text(State& r, Bg& bg, int y) {
    const int in_x = (r.start + bg.hofs) & 0x1FF;
    if (bg.mosaic) y -= y % (mosaic_bg_v(r) + 1);
    const int in_y = y + bg.vofs;
    unsigned y_base = unsigned(in_y) & 0xF8;
    if (bg.size == 2) y_base += unsigned(in_y) & 0x100;
    else if (bg.size == 3) y_base += (unsigned(in_y) & 0x100) << 1;
    const TextMap map{r.vram, (bg.screen_base >> 1) + (y_base << 2), bg.size};
    const BgDraw d = bg_draw(r, bg);
    const bool wide = bg.multipalette;
    auto row_of = [&](uint16_t m) { return map_vflip(m) ? 7 - (in_y & 7) : (in_y & 7); };

    if (bg.mosaic && mosaic_bg_h(r)) {
        // Mosaic: a source pixel is fetched at every block start (blocks aligned to the screen) and
        // held. Before the first fetch in the span, the held pixel comes from the block's start.
        const int h = mosaic_bg_h(r) + 1;
        int wait = (h - r.start + kWidth * h) % h;
        uint32_t carry = 0;
        unsigned pal = 0;
        int x = in_x & 7;
        if (wait) {
            int base_x = x - (h - wait);
            int back = 0;
            if (base_x < 0) back = (16 + base_x) >> 3;
            const uint16_t m = map.at(in_x - (back << 3));
            if (!wide) {
                const uint32_t cb = bg.char_base + (uint32_t(map_tile(m)) << 5) + (uint32_t(row_of(m)) << 2);
                if (cb < 0x10000) {
                    pal = map_palette(m) << 4;
                    const int bx = base_x - (back << 3);
                    // mGBA shifts by 4 * bx (or 4 * (7 - bx) flipped), its shift count taken mod 32
                    const unsigned shift = unsigned(4 * (map_hflip(m) ? 7 - bx : bx)) & 31;
                    carry = ((ld32(r.vram, cb) >> shift) & 0xF) * 0x11111111u;
                }
            } else {
                const uint32_t cb = bg.char_base + (uint32_t(map_tile(m)) << 6) + (uint32_t(row_of(m)) << 3);
                if (cb < 0x10000) carry = r.vram[cb + (map_hflip(m) ? 7 - x : x)];   // the span's own column
            }
        }
        int local_x = in_x, len = r.end - r.start, px = r.start;
        while (len) {
            const uint16_t m = map.at(local_x);
            local_x += 8;
            const int ly = row_of(m);
            const uint32_t cb = wide ? bg.char_base + (uint32_t(map_tile(m)) << 6) + (uint32_t(ly) << 3)
                                     : bg.char_base + (uint32_t(map_tile(m)) << 5) + (uint32_t(ly) << 2);
            uint32_t data = carry;
            for (; x < 8 && len; ++x, --len, ++px) {
                if (!wait) {
                    if (cb >= 0x10000) {
                        carry = 0;
                    } else {
                        const int c = map_hflip(m) ? 7 - x : x;
                        if (!wide) {
                            pal = map_palette(m) << 4;
                            data = carry = ((ld32(r.vram, cb) >> (4 * c)) & 0xF) * 0x11111111u;
                        } else {
                            data = carry = r.vram[cb + c];
                        }
                    }
                    wait = h;
                }
                --wait;
                unsigned pixel;
                if (!wide) {
                    pixel = data & 0xF;
                    data >>= 4;
                } else {
                    data |= data << 8;
                    pixel = data & 0xFF;
                    data >>= 8;
                }
                if (pixel) put_bg(r, bg, d, px, wide ? pixel : pal | pixel);
            }
            x = 0;
        }
        return;
    }

    // The first and last partial tiles of a span read 4-bit tiles past the background area too
    // (mGBA; the hardware doesn't); whole tiles there are skipped.
    const int m8 = in_x & 7;
    const int first_end = m8 ? (r.start + 8 - m8 < r.end ? r.start + 8 - m8 : r.end) : r.start;
    const int rest = r.end - first_end;
    const int last_start = r.end - (rest & 7);
    // the whole tiles between the partial ones a tile at a time (one map entry and one row of
    // texels per 8 pixels, as the per-pixel loop below reads them for each of the 8: the same pixels)
    auto whole_tiles = [&](int from, int to) {
        for (int px = from; px < to; px += 8) {
            const uint16_t m = map.at(in_x + (px - r.start));
            const int ly = row_of(m);
            const bool flip = map_hflip(m);
            if (!wide) {
                const uint32_t cb = bg.char_base + (uint32_t(map_tile(m)) << 5) + (uint32_t(ly) << 2);
                if (cb >= 0x10000) continue;
                const uint32_t t = ld32(r.vram, cb);
                if (!t) continue;
                const unsigned pal = map_palette(m) << 4;
                for (int k = 0; k < 8; ++k) {
                    const unsigned pixel = (t >> (4 * (flip ? 7 - k : k))) & 0xF;
                    if (pixel) put_bg(r, bg, d, px + k, pal | pixel);
                }
            } else {
                const uint32_t cb = bg.char_base + (uint32_t(map_tile(m)) << 6) + (uint32_t(ly) << 3);
                if (cb >= 0x10000) continue;
                for (int k = 0; k < 8; ++k) {
                    const unsigned pixel = r.vram[cb + (flip ? 7 - k : k)];
                    if (pixel) put_bg(r, bg, d, px + k, pixel);
                }
            }
        }
    };
    for (int px = r.start; px < r.end; ++px) {
        if (px == first_end && !ppu_slow()) {
            whole_tiles(first_end, last_start);
            px = last_start;
            if (px >= r.end) break;
        }
        const int lx = in_x + (px - r.start);
        const uint16_t m = map.at(lx);
        const int ly = row_of(m);
        int c = map_hflip(m) ? 7 - (lx & 7) : (lx & 7);   // the texel column
        // The first partial tile (when the span starts inside a tile): mGBA counts its flipped texels
        // (and 8-bit ones either way) from the span's end, which differs from the column when the
        // span also ends inside that tile
        if (px < first_end) {
            if (map_hflip(m)) {
                c = first_end - 1 - px;
            } else if (wide) {
                const int e2 = first_end - 4;
                if (e2 > r.start) {
                    c = px < e2 ? m8 + (px - r.start) : 4 + (px - e2);
                } else {
                    if ((m8 & 3) + (px - r.start) >= 4) continue;   // past the word mGBA loaded
                    c = 4 + (m8 & 3) + (px - r.start);
                }
            }
        }
        if (!wide) {
            const uint32_t cb = bg.char_base + (uint32_t(map_tile(m)) << 5) + (uint32_t(ly) << 2);
            const bool partial = px < first_end || px >= last_start;
            if (cb >= 0x10000 && !partial) continue;
            const unsigned pixel = (ld32(r.vram, cb) >> (4 * c)) & 0xF;
            if (pixel) put_bg(r, bg, d, px, map_palette(m) << 4 | pixel);
        } else {
            const uint32_t cb = bg.char_base + (uint32_t(map_tile(m)) << 6) + (uint32_t(ly) << 3);
            if (cb >= 0x10000) continue;
            const unsigned pixel = r.vram[cb + c];
            if (pixel) put_bg(r, bg, d, px, pixel);
        }
    }
}

// ---- affine backgrounds ---------------------------------------------------------------------------
void draw_affine(State& r, Bg& bg, int in_y) {
    const int32_t size_adj = 0x8000 << bg.size;
    const int32_t mask = size_adj - 1;
    int32_t x = bg.sx + (r.start - 1) * bg.dx;
    int32_t y = bg.sy + (r.start - 1) * bg.dy;
    int mosaic_h = 0, wait = 0;
    int32_t local_x = 0, local_y = 0;
    if (bg.mosaic) {
        const int v = mosaic_bg_v(r) + 1;
        mosaic_h = mosaic_bg_h(r) + 1;
        wait = (mosaic_h - r.start + kWidth * mosaic_h) % mosaic_h;
        const int32_t start_x = r.start - (r.start % mosaic_h);
        --mosaic_h;
        local_x = -(in_y % v) * bg.dmx;
        local_y = -(in_y % v) * bg.dmy;
        x += local_x;
        y += local_y;
        local_x += bg.sx + start_x * bg.dx;
        local_y += bg.sy + start_x * bg.dy;
    }
    const BgDraw d = bg_draw(r, bg);
    const uint8_t* screen = r.vram + bg.screen_base;
    const uint8_t* chars = r.vram + bg.char_base;
    unsigned pixel = 0;
    auto fetch = [&](int32_t lx, int32_t ly) {
        const uint8_t m = screen[(lx >> 11) + (((ly >> 7) & 0x7F0) << bg.size)];
        pixel = chars[(uint32_t(m) << 6) + ((ly & 0x700) >> 5) + ((lx & 0x700) >> 8)];
    };
    const bool mosaic = mosaic_h > 1;
    if (mosaic) {
        if (bg.overflow || !((x | y) & ~mask)) fetch(local_x & mask, local_y & mask);
    }
    for (int px = r.start; px < r.end; ++px) {
        x += bg.dx;
        y += bg.dy;
        if (!mosaic || !wait) {
            int32_t lx = x, ly = y;
            if (bg.overflow) {
                lx &= mask;
                ly &= mask;
            } else if ((x | y) & ~mask) {
                continue;
            }
            fetch(lx, ly);
            if (mosaic) wait = mosaic_h;
        } else {
            --wait;
        }
        if (pixel) put_bg(r, bg, d, px, pixel);
    }
}

// ---- objects ------------------------------------------------------------------------------------
int clean_oam(const uint8_t* oam, Sprite* out) {
    int n = 0;
    for (int i = 0; i < 128; ++i) {
        const uint16_t a = ld16(oam, uint32_t(i) * 8), b = ld16(oam, uint32_t(i) * 8 + 2), c = ld16(oam, uint32_t(i) * 8 + 4);
        const bool affine = a & 0x100;
        if (!affine && (a & 0x200)) continue;
        const int shape = a >> 14, size = b >> 14;
        int w = kObjSizes[shape * 4 + size][0], h = kObjSizes[shape * 4 + size][1];
        const int32_t x = int32_t(uint32_t(b & 0x1FF) << 23) >> 23;
        int cycles;
        if (affine) {
            const int dbl = (a >> 9) & 1;
            h <<= dbl;
            w <<= dbl;
            cycles = 8 + w * 2;
            if (x < 0) cycles += x;
        } else {
            cycles = w - 2;
            if (x < 0) {
                if (x + w < 0) continue;
                cycles += x >> 1;
            }
        }
        const int oy = a & 0xFF, ox = b & 0x1FF;
        if (oy >= kHeight && oy + h < kVerticalTotal) continue;
        if (ox >= kWidth && ox + w < 512) continue;
        int sy = oy;
        if (sy + h > 256) sy -= 256;
        out[n] = {a, b, c, int16_t(sy), int16_t(sy + h), int16_t(cycles), i};
        ++n;
    }
    return n;
}

struct SpriteCtx {
    State& r;
    uint32_t flags;
    const uint32_t* palette;
    const uint32_t* objwin_palette;
    const uint8_t* vram;   // OBJ VRAM (0x10000)
    unsigned char_base, mask_lo, mask_hi;
    int stride;
    bool wide;
    int kind;   // 0 normal, 1 normal with the per-pixel OBJ window palette, 2 an OBJ-window object
};

inline unsigned obj_texel(const SpriteCtx& s, int lx, int ly) {
    if (!s.wide) {
        const unsigned y_base = unsigned(ly & ~7) * unsigned(s.stride) + unsigned(ly & 7) * 4 + s.mask_hi;
        const unsigned x_base = unsigned(lx & ~7) * 4 + ((unsigned(lx) >> 1) & 2);
        const uint16_t t = ld16(s.vram, (y_base + ((x_base + s.char_base) & s.mask_lo)) & 0x7FFE);
        return (t >> ((lx & 3) << 2)) & 0xF;
    }
    const unsigned y_base = unsigned(ly & ~7) * unsigned(s.stride) + unsigned(ly & 7) * 8 + s.mask_hi;
    const unsigned x_base = unsigned(lx & ~7) * 8 + (unsigned(lx) & 6);
    const uint16_t t = ld16(s.vram, (y_base + ((x_base + s.char_base) & s.mask_lo)) & 0x7FFE);
    return (t >> ((lx & 1) << 3)) & 0xFF;
}

inline void obj_pixel(const SpriteCtx& s, int out_x, unsigned texel) {
    State& r = s.r;
    uint32_t& layer = r.sprite_layer[out_x];
    const uint32_t cur = layer;
    const uint32_t keep = kOrderMask | kReblend | kTarget1;
    if (s.kind == 2) {
        if (texel) r.row[out_x] |= kObjwin;
        else if (cur != kUnwritten && (cur & kOrderMask) > s.flags) layer = (cur & ~keep) | (s.flags & keep);
        return;
    }
    if ((cur & kOrderMask) > s.flags) {
        if (texel) {
            const uint32_t color = s.kind == 1 && (r.row[out_x] & kObjwin) ? s.objwin_palette[texel] : s.palette[texel];
            layer = color | s.flags;
        } else if (cur != kUnwritten) {
            layer = (cur & ~keep) | (s.flags & keep);
        }
    }
}

// One object over the current span at line y (already mosaic-adjusted); 1 if it is drawn.
int draw_sprite(State& r, const Sprite& sp, int y) {
    const uint16_t a = sp.a, b = sp.b, c = sp.c;
    const int width = kObjSizes[(a >> 14) * 4 + (b >> 14)][0], height = kObjSizes[(a >> 14) * 4 + (b >> 14)][1];
    const int start = r.start, end = r.end;
    const int mode = (a >> 10) & 3;
    const unsigned priority = (c >> 10) & 3;
    uint32_t flags = priority << kOffsetPriority;
    if ((wc_blend(r.current.packed) && r.t1_obj && r.effect == kAlpha) || mode == kObjSemi) flags |= kTarget1;
    if (mode == kObjWindow) flags |= kObjwin;
    if ((flags & kObjwin) && r.current.priority < r.objwin.priority) return 0;
    const int32_t x = int32_t(uint32_t(b & 0x1FF) << 23) >> 23;
    const bool one_d = r.dispcnt & 0x40;
    const bool wide = a & 0x2000;
    const unsigned align = wide && !one_d;
    const unsigned tile = c & 0x3FF;
    SpriteCtx s{r, 0, nullptr, nullptr, r.vram + 0x10000, (tile & ~align) * 0x20, one_d ? 0x7FFEu : 0x3FEu, 0,
                0, wide, 0};
    s.mask_hi = one_d ? 0 : s.char_base & 0x7C00;
    if (r.mode >= 3 && tile < 512) return 0;

    // mGBA compares the OBJ window's blend bit as 0/1 with the span's as the masked bit (0/0x20), so
    // the two differ unless both are clear
    const bool objwin_slow = r.objwin_enabled && (wc_blend(r.objwin.packed) || wc_blend(r.current.packed));
    bool variant = r.t1_obj && wc_blend(r.current.packed) && (r.effect == kBrighten || r.effect == kDarken);
    if (mode == kObjSemi || (r.t1_obj && r.effect == kAlpha) || objwin_slow) {
        bool target2 = r.t2_bd;
        for (const Bg& bg : r.bg) target2 = target2 || (bg.target2 && *bg.enabled);
        if (target2) {
            r.force_target1 = true;
            flags |= kReblend;
            variant = false;
        } else {
            flags &= ~kTarget1;
        }
    }
    const uint32_t* palette = &r.normal[0x100];
    const uint32_t* objwin_palette = palette;
    if (variant) {
        palette = &r.variant[0x100];
        if (wc_blend(r.objwin.packed)) objwin_palette = palette;
    }
    if (!wide) {
        palette += (c >> 12) << 4;
        objwin_palette += (c >> 12) << 4;
    }
    s.flags = flags;
    s.palette = palette;
    s.objwin_palette = objwin_palette;
    s.kind = (flags & kObjwin) ? 2 : objwin_slow ? 1 : 0;

    int in_y = y - int(a & 0xFF);
    s.stride = one_d ? (width >> (wide ? 0 : 1)) : 0x80;

    if (a & 0x100) {   // affine
        const int dbl = (a >> 9) & 1;
        const int total_w = width << dbl, total_h = height << dbl;
        const uint8_t* mat = r.oam + ((b >> 9) & 0x1F) * 32 + 6;
        const int16_t ma = int16_t(ld16(mat, 0)), mb = int16_t(ld16(mat, 8)), mc = int16_t(ld16(mat, 16)),
                      md = int16_t(ld16(mat, 24));
        if (in_y < 0) in_y += 256;
        int out_x = x >= start ? x : start;
        int condition = x + total_w;
        int in_x = out_x - x;
        if (end < condition) condition = end;
        int mosaic_h = 1;
        if (a & 0x1000) {
            mosaic_h = mosaic_obj_h(r) + 1;
            if (condition != end && condition % mosaic_h) condition += mosaic_h - (condition % mosaic_h);
        }
        int x_acc = ma * (in_x - 1 - (total_w >> 1)) + mb * (in_y - (total_h >> 1)) + (width << 7);
        int y_acc = mc * (in_x - 1 - (total_w >> 1)) + md * (in_y - (total_h >> 1)) + (height << 7);
        // skip the leading pixels outside the texture (mGBA's estimate: it may stop short)
        if (ma) {
            int32_t k = 0;
            if ((x_acc >> 8) < 0) k = (-x_acc - 1) / ma;
            else if ((x_acc >> 8) >= width) k = ((width << 8) - x_acc) / ma;
            x_acc += ma * k;
            y_acc += mc * k;
            out_x += k;
            in_x += k;
        }
        if (mc) {
            int32_t k = 0;
            if ((y_acc >> 8) < 0) k = (-y_acc - 1) / mc;
            else if ((y_acc >> 8) >= height) k = ((height << 8) - y_acc) / mc;
            x_acc += ma * k;
            y_acc += mc * k;
            out_x += k;
            in_x += k;
        }
        if (out_x < start || out_x >= condition) return 0;
        const unsigned wmask = ~unsigned(width - 1), hmask = ~unsigned(height - 1);
        if (mosaic_h > 1 && s.kind != 2) {
            int lx = x_acc >> 8, ly = y_acc >> 8;
            for (; out_x < condition; ++out_x) {
                x_acc += ma;
                y_acc += mc;
                if (out_x % mosaic_h == 0) {
                    lx = x_acc >> 8;
                    ly = y_acc >> 8;
                }
                if ((unsigned(lx) & wmask) || (unsigned(ly) & hmask)) continue;
                obj_pixel(s, out_x, obj_texel(s, lx, ly));
            }
        } else {
            for (; out_x < condition; ++out_x) {
                x_acc += ma;
                y_acc += mc;
                const int lx = x_acc >> 8, ly = y_acc >> 8;
                if ((unsigned(lx) & wmask) || (unsigned(ly) & hmask)) break;
                obj_pixel(s, out_x, obj_texel(s, lx, ly));
            }
        }
        return 1;
    }

    int out_x = x >= start ? x : start;
    int condition = x + width;
    int mosaic_h = 1;
    if (a & 0x1000) {
        mosaic_h = mosaic_obj_h(r) + 1;
        if (condition % mosaic_h) condition += mosaic_h - (condition % mosaic_h);
    }
    if (int(a & 0xFF) + height - 256 >= 0) in_y += 256;
    if (b & 0x2000) in_y = height - in_y - 1;
    if (end < condition) condition = end;
    int in_x = out_x - x, step = 1;
    if (b & 0x1000) {
        in_x = width - in_x - 1;
        step = -1;
    }
    const bool mosaic = mosaic_h > 1 && s.kind != 2;
    for (; out_x < condition; ++out_x, in_x += step) {
        int lx = in_x;
        if (mosaic) {
            lx = in_x - step * (out_x % mosaic_h);
            if (lx < 0) lx = 0;
            else if (lx > width - 1) lx = width - 1;
        }
        obj_pixel(s, out_x, obj_texel(s, lx, in_y));
    }
    return 1;
}

// mGBA's per-line object pass: every object on the line, in OAM order, within the cycle budget,
// each over every window span; returns the priorities that got objects.
int sprite_pass(State& r, int y) {
    int layers = 0;
    if (!(r.dispcnt & 0x1000)) return 0;
    const Sprite* sprites = r.sprites;   // clean_oam's list (Renderer::draw_line, cached by the raw OAM)
    const int n = r.n_sprites;
    const int mosaic_v = mosaic_obj_v(r) + 1;
    const int mosaic_y = y - (y % mosaic_v);
    int last = 0;
    for (int i = 0; i < n; ++i) {
        const Sprite& sp = sprites[i];
        int local_y = y;
        r.end = 0;
        r.sprite_cycles -= 2 * (sp.index - last);
        last = sp.index;
        if (r.sprite_cycles <= 0) break;
        if (y < sp.y || y >= sp.end_y) continue;
        if ((sp.a & 0x1000) && mosaic_v > 1) {
            local_y = mosaic_y;
            if (local_y < sp.y && sp.y < kHeight) local_y = sp.y;
            if (local_y >= (sp.end_y & 0xFF)) local_y = sp.end_y - 1;
        }
        for (int w = 0; w < r.n_spans; ++w) {
            r.current = r.spans[w].ctl;
            r.start = r.end;
            r.end = r.spans[w].end;
            if (!wc_obj(r.current.packed) && !r.objwin_enabled) continue;
            const int drawn = draw_sprite(r, sp, local_y);
            layers |= drawn << ((sp.c >> 10) & 3);
        }
        r.sprite_cycles -= sp.cycles;
    }
    return layers;
}

// The object layer's pixels of one priority into the row, over the current span.
void composite_sprites(State& r, unsigned priority) {
    const uint32_t flags = r.t2_obj ? kTarget2 : 0;
    auto mine = [&](uint32_t color) {
        return (color & kUnwritten) != kUnwritten && (color & kPriority) >> kOffsetPriority == priority;
    };
    if (r.objwin_enabled) {
        const bool disable = !wc_obj(r.objwin.packed);
        const bool only = !disable && !wc_obj(r.current.packed);
        if (disable && !wc_obj(r.current.packed)) return;
        for (int x = r.start; x < r.end; ++x) {
            const uint32_t color = r.sprite_layer[x] & ~kObjwin;
            const uint32_t cur = r.row[x];
            if (!mine(color)) continue;
            if (disable && (cur & kObjwin)) continue;
            if (only && !(cur & kObjwin)) continue;
            comp_blend_objwin(r, &r.row[x], color | flags, cur);
        }
        return;
    }
    if (!wc_obj(r.current.packed)) return;
    for (int x = r.start; x < r.end; ++x) {
        const uint32_t color = r.sprite_layer[x] & ~kObjwin;
        if (mine(color)) comp_blend(r, &r.row[x], color | flags, r.row[x]);
    }
}

uint32_t backdrop_for(const State& r, const WinCtl& ctl) {
    const bool plain = !r.t1_bd || r.effect == kNone || r.effect == kAlpha || !wc_blend(ctl.packed);
    return plain ? r.normal[0] : r.variant[0];
}

}  // namespace

// ---- the renderer ---------------------------------------------------------------------------------
Renderer::Renderer() : win0_priority_(0) { reset(); }

void Renderer::reset() {
    for (int& e : enabled_) e = 0;
    fresh_ = true;
    win_on_[0] = win_on_[1] = false;
    sx_[0] = sx_[1] = sy_[0] = sy_[1] = 0;
    prev_dispcnt_ = 0x0080;
    for (uint32_t& p : out_) p = kWhite;
}

void Renderer::get_state(uint8_t* out) const {
    auto put = [&](const void* p, size_t n) { std::memcpy(out, p, n), out += n; };
    put(enabled_, sizeof enabled_);
    const uint8_t fresh = fresh_, w0 = win_on_[0], w1 = win_on_[1];
    put(&fresh, 1);
    put(&prev_dispcnt_, 2);
    put(&w0, 1);
    put(&w1, 1);
    put(sx_, sizeof sx_);
    put(sy_, sizeof sy_);
    put(&win0_priority_, 1);
}

void Renderer::set_state(const uint8_t* in) {
    auto get = [&](void* p, size_t n) { std::memcpy(p, in, n), in += n; };
    get(enabled_, sizeof enabled_);
    uint8_t fresh, w0, w1;
    get(&fresh, 1);
    get(&prev_dispcnt_, 2);
    get(&w0, 1);
    get(&w1, 1);
    get(sx_, sizeof sx_);
    get(sy_, sizeof sy_);
    get(&win0_priority_, 1);
    fresh_ = fresh != 0, win_on_[0] = w0 != 0, win_on_[1] = w1 != 0;
}

void Renderer::finish_frame(const uint16_t* io) {
    sx_[0] = ref_point(io[0x14], io[0x15]);
    sy_[0] = ref_point(io[0x16], io[0x17]);
    sx_[1] = ref_point(io[0x1C], io[0x1D]);
    sy_[1] = ref_point(io[0x1E], io[0x1F]);
    for (int& e : enabled_)
        if (e > 0) e = kEnabledMax;
    for (int i = 0; i < 2; ++i) {
        const uint16_t v = io[0x22 + i];
        const int v_end = v & 0xFF, v_start = v >> 8;
        if (v_end >= kHeight && v_end < kVerticalTotal) win_on_[i] = false;
        if (v_start >= kHeight && v_start < kVerticalTotal && v_start > v_end) win_on_[i] = true;
    }
}

void Renderer::enable_bg(int i, bool active, int next_y, int mode) {
    const int was = enabled_[i];
    if (!active) {
        if (next_y == 0 || (was > 0 && was < kEnabledMax)) enabled_[i] = 0;
        else if (was == kEnabledMax) enabled_[i] = -2;
    } else if (!was) {
        enabled_[i] = next_y == 0 ? kEnabledMax : mode > 2 ? 2 : 1;
    } else if (was < 0) {
        enabled_[i] = kEnabledMax;
    }
}

namespace {
thread_local Renderer::State t_state;   // the working state of the line being drawn (one per thread)
}

void Renderer::convert_palettes(const uint8_t* pltt, int effect, unsigned bldy) {
    // the variant reads BLDY only when brightening or darkening (else it is the normal palette)
    const int fx = effect == kBrighten || effect == kDarken ? effect : 0;
    const unsigned y = fx ? bldy : 0;
    if (pal_valid_ && !ppu_slow() && fx == pal_effect_ && y == pal_bldy_ && plant_index_ == pal_plant_index_ &&
        plant_delta_ == pal_plant_delta_ && std::memcmp(pltt, pal_raw_, kPlttSize) == 0)
        return;
    for (int i = 0; i < 512; ++i) {
        uint16_t v = ld16(pltt, uint32_t(i) * 2);
        if (i == plant_index_) v = uint16_t(v + plant_delta_);
        pal_normal_[i] = from555(v);
        pal_variant_[i] = fx == kBrighten ? brighten(pal_normal_[i], y)
                        : fx == kDarken   ? darken(pal_normal_[i], y)
                                          : pal_normal_[i];
    }
    std::memcpy(pal_raw_, pltt, kPlttSize);
    pal_valid_ = true;
    pal_effect_ = fx, pal_bldy_ = y;
    pal_plant_index_ = plant_index_, pal_plant_delta_ = plant_delta_;
}

const uint32_t* debug_sprite_layer() { return t_state.sprite_layer; }
int debug_spans(uint8_t* end, uint8_t* packed, int8_t* priority) {
    for (int i = 0; i < t_state.n_spans; ++i)
        end[i] = t_state.spans[i].end, packed[i] = t_state.spans[i].ctl.packed, priority[i] = t_state.spans[i].ctl.priority;
    return t_state.n_spans;
}

void Renderer::draw_line(int y, const Line& in) {
    State& r = t_state;
    const uint16_t* io = in.io;
    uint32_t* out = &out_[y * kWidth];

    r.dispcnt = io[0] & 0xFFF7;
    r.mode = r.dispcnt & 7;
    // DISPCNT writes since the last line: a background switched on shows a few lines later, at once
    // during VBlank (and after a reset); switched off, at once
    if (r.dispcnt != prev_dispcnt_ || fresh_) {
        const int next_y = (fresh_ || y == 0) ? 0 : y;
        for (int i = 0; i < 4; ++i) enable_bg(i, (r.dispcnt >> (8 + i)) & 1, next_y, r.mode);
    }
    prev_dispcnt_ = r.dispcnt;
    fresh_ = false;
    // affine reference points reloaded by their writes
    if (in.affine_written & kBg2X) sx_[0] = ref_point(io[0x14], io[0x15]);
    if (in.affine_written & kBg2Y) sy_[0] = ref_point(io[0x16], io[0x17]);
    if (in.affine_written & kBg3X) sx_[1] = ref_point(io[0x1C], io[0x1D]);
    if (in.affine_written & kBg3Y) sy_[1] = ref_point(io[0x1E], io[0x1F]);
    // the windows' vertical state
    for (int i = 0; i < 2; ++i) {
        const uint16_t v = io[0x22 + i];
        if (y == (v >> 8)) win_on_[i] = true;
        if (y == (v & 0xFF)) win_on_[i] = false;
    }
    if (r.dispcnt & 0x80) {   // forced blank
        for (int x = 0; x < kWidth; ++x) out[x] = kWhite;
        return;
    }

    // registers
    r.vram = in.vram;
    r.oam = in.oam;
    r.objwin_enabled = r.dispcnt & 0x8000;
    r.mosaic = io[0x26];
    const uint16_t bldcnt = io[0x28];
    r.effect = Effect((bldcnt >> 6) & 3);
    r.t1_obj = bldcnt & 0x10;
    r.t1_bd = bldcnt & 0x20;
    r.t2_obj = bldcnt & 0x1000;
    r.t2_bd = bldcnt & 0x2000;
    r.blda = io[0x29] & 0x1F;
    if (r.blda > 0x10) r.blda = 0x10;
    r.bldb = (io[0x29] >> 8) & 0x1F;
    if (r.bldb > 0x10) r.bldb = 0x10;
    r.bldy = io[0x2A] & 0x1F;
    if (r.bldy > 0x10) r.bldy = 0x10;
    for (int i = 0; i < 2; ++i) {
        WinN& w = r.win[i];
        const uint16_t h = io[0x20 + i], v = io[0x22 + i];
        w.h_end = uint8_t(h);
        w.h_start = uint8_t(h >> 8);
        if (w.h_start > kWidth && w.h_start > w.h_end) w.h_start = 0;
        if (w.h_end > kWidth) {
            w.h_end = kWidth;
            if (w.h_start > kWidth) w.h_start = kWidth;
        }
        w.v_end = uint8_t(v);
        w.v_start = uint8_t(v >> 8);
        w.ctl.packed = uint8_t((i == 0 ? io[0x24] : io[0x24] >> 8) & 0x3F);
        w.ctl.priority = int8_t(i);
    }
    r.winout = {uint8_t(io[0x25] & 0x3F), 3};
    r.objwin = {uint8_t((io[0x25] >> 8) & 0x3F), 2};
    for (int i = 0; i < 4; ++i) {
        Bg& bg = r.bg[i];
        const uint16_t cnt = io[4 + i] & (i < 2 ? 0xDFFF : 0xFFFF);
        bg.index = i;
        bg.enabled = &enabled_[i];
        bg.priority = cnt & 3;
        bg.char_base = uint32_t((cnt >> 2) & 3) << 14;
        bg.mosaic = cnt & 0x40;
        bg.multipalette = cnt & 0x80;
        bg.screen_base = uint32_t((cnt >> 8) & 0x1F) << 11;
        bg.overflow = cnt & 0x2000;
        bg.size = cnt >> 14;
        bg.target1 = (bldcnt >> i) & 1;
        bg.target2 = (bldcnt >> (8 + i)) & 1;
        bg.hofs = io[8 + 2 * i] & 0x1FF;
        bg.vofs = io[9 + 2 * i] & 0x1FF;
        bg.dx = bg.dmx = bg.dy = bg.dmy = 0;
        bg.sx = bg.sy = 0;
        bg.objwin_force = bg.objwin_only = bg.variant = false;
        bg.flags = bg.objwin_flags = 0;
    }
    for (int i = 0; i < 2; ++i) {
        Bg& bg = r.bg[2 + i];
        const uint16_t* p = io + 0x10 + 8 * i;
        bg.dx = int16_t(p[0]);
        bg.dmx = int16_t(p[1]);
        bg.dy = int16_t(p[2]);
        bg.dmy = int16_t(p[3]);
        bg.sx = sx_[i];
        bg.sy = sy_[i];
    }
    // palettes: as read, and brightened/darkened for the first targets (converted when their input changed)
    convert_palettes(in.pltt, r.effect, r.bldy);
    r.normal = pal_normal_;
    r.variant = pal_variant_;

    // the window spans
    r.spans[0].end = kWidth;
    r.spans[0].ctl.priority = win0_priority_;
    r.n_spans = 1;
    if (r.dispcnt & 0xE000) {
        r.spans[0].ctl = r.winout;
        if ((r.dispcnt & 0x4000) && win_on_[1]) add_window(r, r.win[1]);
        if ((r.dispcnt & 0x2000) && win_on_[0]) add_window(r, r.win[0]);
    } else {
        r.spans[0].ctl.packed = 0xFF;
    }
    win0_priority_ = r.spans[0].ctl.priority;
    const int next_y = y == kHeight - 1 ? 0 : y + 1;
    for (int i = 0; i < 4; ++i) enable_bg(i, (r.dispcnt >> (8 + i)) & 1, next_y, r.mode);
    r.force_target1 = false;
    // the backdrop, per span; mGBA fills up to a multiple of 4 pixels first, even past a short span's
    // end (the next span then starts where that fill stopped)
    for (int w = 0, x = 0; w < r.n_spans; ++w) {
        const uint32_t bd = kUnwritten | kPriority | kIsBackground | backdrop_for(r, r.spans[w].ctl);
        for (; x & 3; ++x) r.row[x] = bd;
        for (; x < r.spans[w].end; ++x) r.row[x] = bd;
    }
    for (int x = kWidth; x < kWidth + kPad; ++x) r.row[x] = 0;
    for (uint32_t& p : r.sprite_layer) p = kUnwritten;

    r.sprite_cycles = (r.dispcnt & 0x20) ? kObjHblankFreeLength : kObjLength;
    if (r.dispcnt & 0x1000) {   // OAM parsed again only when it changed
        static_assert(sizeof(Sprite) <= 16 && alignof(Sprite) <= 8, "oam_clean_ holds 128 Sprites");
        Sprite* list = reinterpret_cast<Sprite*>(oam_clean_);
        if (!oam_valid_ || ppu_slow() || std::memcmp(in.oam, oam_raw_, kOamSize) != 0) {
            oam_n_ = clean_oam(in.oam, list);
            std::memcpy(oam_raw_, in.oam, kOamSize);
            oam_valid_ = true;
        }
        r.sprites = list;
        r.n_sprites = oam_n_;
    }
    const int layers = sprite_pass(r, y);

    // spans x priorities: objects, then BG0..BG3
    r.end = 0;
    for (int w = 0; w < r.n_spans; ++w) {
        r.start = r.end;
        r.end = r.spans[w].end;
        r.current = r.spans[w].ctl;
        prepare_span(r);
        for (unsigned pr = 0; pr < 4; ++pr) {
            if (layers & (1 << pr)) composite_sprites(r, pr);
            for (int i = 0; i < 4; ++i) {
                Bg& bg = r.bg[i];
                const bool on = enabled_[i] == kEnabledMax &&
                                (wc_bg(r.current.packed, i) || (r.objwin_enabled && wc_bg(r.objwin.packed, i))) &&
                                bg.priority == pr;
                if (!on) continue;
                if (i < 2) {
                    if (r.mode < 2) draw_text(r, bg, y);
                } else if (i == 2) {
                    if (r.mode == 0) draw_text(r, bg, y);
                    else if (r.mode == 1 || r.mode == 2) draw_affine(r, bg, y);
                } else {
                    if (r.mode == 0) draw_text(r, bg, y);
                    else if (r.mode == 2) draw_affine(r, bg, y);
                }
            }
        }
    }

    // after the spans: first targets with nothing under them blend with the backdrop; objects that
    // blend again get the brightness effect
    if ((r.force_target1 || r.bg[0].target1 || r.bg[1].target1 || r.bg[2].target1 || r.bg[3].target1) && r.t2_bd) {
        for (int w = 0, x = 0; w < r.n_spans; ++w) {
            const uint32_t bd = backdrop_for(r, r.spans[w].ctl);
            for (; x < r.spans[w].end; ++x)
                if (r.row[x] & kTarget1) r.row[x] = mix(r.bldb, bd, r.blda, r.row[x]);
        }
    }
    if (r.force_target1 && (r.effect == kDarken || r.effect == kBrighten)) {
        for (int w = 0, x = 0; w < r.n_spans; ++w) {
            const int end = r.spans[w].end;
            uint32_t mask = kReblend | kIsBackground, match = kReblend;
            const bool obj_blend = wc_blend(r.objwin.packed), win_blend = wc_blend(r.spans[w].ctl.packed);
            if (r.objwin_enabled && obj_blend != win_blend) {
                mask |= kObjwin;
                if (obj_blend) match |= kObjwin;
            } else if (!win_blend) {
                x = end;
                continue;
            }
            for (; x < end; ++x)
                if ((r.row[x] & mask) == match)
                    r.row[x] = r.effect == kDarken ? darken(r.row[x], r.bldy) : brighten(r.row[x], r.bldy);
        }
    }

    // the reference points step by a line
    if (r.mode != 0) {
        for (int i = 0; i < 2; ++i) {
            if (enabled_[2 + i] == kEnabledMax) {
                sx_[i] += r.bg[2 + i].dmx;
                sy_[i] += r.bg[2 + i].dmy;
            }
        }
    }
    for (int& e : enabled_)
        if (e != 0 && e < kEnabledMax) ++e;

    if (io[1] & 1) {   // STEREOCNT: green swapped between pixel pairs
        for (int x = 0; x < kWidth; x += 2) {
            out[x] = (r.row[x] & 0xFF00FF) | (r.row[x + 1] & 0xFF00);
            out[x + 1] = (r.row[x + 1] & 0xFF00FF) | (r.row[x] & 0xFF00);
        }
    } else {
        std::memcpy(out, r.row, kWidth * sizeof(uint32_t));
    }
}

}  // namespace ffcc::gba::ppu
