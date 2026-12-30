// port/hud/menuart.cpp: the single-player menu's art from the disc (see menuart.h). Own code.
#include "menuart.h"

#include <aurora/imgui.h>
#include <dolphin/dvd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../runtime/png.h"
#include "../status.h"
#include "texture.h"

namespace ffcc::hud {
namespace {
TextureMaker g_make = &aurora_imgui_update_texture;
}
void set_texture_maker(TextureMaker make) { g_make = make; }
ImTextureID update_texture(ImTextureID old, uint32_t width, uint32_t height, const void* rgba8) { return g_make(old, width, height, rgba8); }
}  // namespace ffcc::hud

namespace ffcc::hud::menuart {
namespace {

bool g_tried = false, g_ok = false;
long long g_bytes = 0;
std::map<std::string, Image> g_tex;
Font g_fonts[2];
std::string g_dump;

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

bool read_file(const char* path, std::vector<uint8_t>& out) {
    DVDFileInfo fi{};
    if (!DVDOpen(path, &fi)) return false;
    out.assign((fi.length + 31u) & ~31u, 0);
    const s32 n = DVDReadPrio(&fi, out.data(), static_cast<s32>(out.size()), 0, 2);
    DVDClose(&fi);
    if (n < static_cast<s32>(fi.length)) return false;
    out.resize(fi.length);
    g_bytes += fi.length;
    return true;
}

// CChunkFile (game/src/chunkfile.cpp): a chunk is a 16-byte header (id, size, arg0, version) and its
// payload padded to 16; a scope is the payload of its parent (the root: the file's first header's
// size, low 24 bits, counted from the file's start)
struct Chunk {
    uint32_t id = 0, size = 0;
    const uint8_t* data = nullptr;   // the payload
};

std::vector<Chunk> children(const uint8_t* base, size_t scope, const uint8_t* end) {
    std::vector<Chunk> out;
    size_t off = 0;
    while (off + 16 <= scope && base + off + 16 <= end) {
        Chunk c;
        c.id = be32(base + off);
        c.size = be32(base + off + 4);
        c.data = base + off + 16;
        if (c.data + c.size > end) break;
        out.push_back(c);
        off += ((c.size + 15) / 16) * 16 + 16;
    }
    return out;
}

constexpr uint32_t id4(const char* s) {
    return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]);
}

uint32_t rgba(int r, int g, int b, int a) {
    return uint32_t(r & 255) | uint32_t(g & 255) << 8 | uint32_t(b & 255) << 16 | uint32_t(a & 255) << 24;
}

// ---- GX texture formats -------------------------------------------------------------------------
// The texture chunk's format byte (CTexture::Create) to GX's: 0 RGBA8, 1 RGB565, 2 C8, 3 C4, 5 I4,
// 6 CMPR, 7 IA8, 8 IA8, 9 I8, 10 CMPR
int gx_format(int chunk_format) {
    switch (chunk_format) {
    case 0: return 6;
    case 1: return 4;
    case 2: return 9;
    case 3: return 8;
    case 5: return 0;
    case 6: return 14;
    case 7: return 3;
    case 8: return 3;
    case 9: return 1;
    case 10: return 14;
    default: return 6;
    }
}

uint32_t rgb565(uint16_t v) {
    const int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return rgba(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, 255);
}

uint32_t rgb5a3(uint16_t v) {
    if (v & 0x8000) {
        const int r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return rgba(r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2, 255);
    }
    const int a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
    return rgba(r * 17, g * 17, b * 17, a << 5 | a << 2 | a >> 1);
}

// The game's TLUT for C4/C8 (CTexture::SetExternalTlut / GetExternalTlutColor): two IA8 tables of N
// entries; entry i of the first holds (g, r), of the second (a, b), in the file's byte order
uint32_t tlut_colour(const uint8_t* tl, size_t tl_len, int n, int i) {
    const size_t a = size_t(i) * 2, b = size_t(i + n) * 2;
    if (!tl || b + 1 >= tl_len) return rgba(i * 17, i * 17, i * 17, 255);
    return rgba(tl[a + 1], tl[a], tl[b + 1], tl[b]);
}

// Decodes level 0 of a w x h texture of GX format `fmt` (palette indices for C4/C8 when `indices`:
// the index in the red byte, alpha 255)
bool decode(int fmt, const uint8_t* src, size_t len, int w, int h, const uint8_t* tl, size_t tl_len, bool indices,
            std::vector<uint32_t>& out) {
    out.assign(size_t(w) * size_t(h), 0);
    int bw = 8, bh = 8, bytes = 32;   // block size and its bytes
    switch (fmt) {
    case 0: case 8: bw = 8; bh = 8; bytes = 32; break;           // I4, C4
    case 1: case 2: case 9: bw = 8; bh = 4; bytes = 32; break;   // I8, IA4, C8
    case 3: case 4: case 5: bw = 4; bh = 4; bytes = 32; break;   // IA8, RGB565, RGB5A3
    case 6: bw = 4; bh = 4; bytes = 64; break;                   // RGBA8
    case 14: bw = 8; bh = 8; bytes = 32; break;                  // CMPR
    default: return false;
    }
    const int bx_n = (w + bw - 1) / bw, by_n = (h + bh - 1) / bh;
    if (size_t(bx_n) * size_t(by_n) * size_t(bytes) > len) return false;
    const int n_tl = fmt == 9 ? 256 : 16;
    auto put = [&](int x, int y, uint32_t c) {
        if (x < w && y < h) out[size_t(y) * size_t(w) + size_t(x)] = c;
    };
    auto pal = [&](int i) { return indices ? rgba(i, 0, 0, 255) : tlut_colour(tl, tl_len, n_tl, i); };
    const uint8_t* p = src;
    for (int by = 0; by < by_n; ++by)
        for (int bx = 0; bx < bx_n; ++bx, p += bytes) {
            const int x0 = bx * bw, y0 = by * bh;
            switch (fmt) {
            case 0:   // I4
            case 8:   // C4
                for (int i = 0; i < 64; ++i) {
                    const int v = (p[i / 2] >> ((i & 1) ? 0 : 4)) & 15;
                    put(x0 + i % 8, y0 + i / 8, fmt == 0 ? rgba(v * 17, v * 17, v * 17, v * 17) : pal(v));
                }
                break;
            case 1:   // I8
            case 9:   // C8
                for (int i = 0; i < 32; ++i) put(x0 + i % 8, y0 + i / 8, fmt == 1 ? rgba(p[i], p[i], p[i], p[i]) : pal(p[i]));
                break;
            case 2:   // IA4
                for (int i = 0; i < 32; ++i) {
                    const int a = p[i] >> 4, l = p[i] & 15;
                    put(x0 + i % 8, y0 + i / 8, rgba(l * 17, l * 17, l * 17, a * 17));
                }
                break;
            case 3:   // IA8: alpha, intensity
                for (int i = 0; i < 16; ++i) put(x0 + i % 4, y0 + i / 4, rgba(p[i * 2 + 1], p[i * 2 + 1], p[i * 2 + 1], p[i * 2]));
                break;
            case 4:
                for (int i = 0; i < 16; ++i) put(x0 + i % 4, y0 + i / 4, rgb565(be16(p + i * 2)));
                break;
            case 5:
                for (int i = 0; i < 16; ++i) put(x0 + i % 4, y0 + i / 4, rgb5a3(be16(p + i * 2)));
                break;
            case 6:   // RGBA8: 16 AR pairs, then 16 GB pairs
                for (int i = 0; i < 16; ++i)
                    put(x0 + i % 4, y0 + i / 4, rgba(p[i * 2 + 1], p[32 + i * 2], p[32 + i * 2 + 1], p[i * 2]));
                break;
            case 14:   // CMPR: four 4x4 DXT1 sub-blocks, big-endian colours, indices MSB first
                for (int s = 0; s < 4; ++s) {
                    const uint8_t* q = p + s * 8;
                    const uint16_t c0 = be16(q), c1 = be16(q + 2);
                    uint32_t c[4];
                    c[0] = rgb565(c0);
                    c[1] = rgb565(c1);
                    auto ch = [](uint32_t v, int k) { return int(v >> (8 * k) & 255); };
                    if (c0 > c1) {
                        c[2] = rgba((2 * ch(c[0], 0) + ch(c[1], 0)) / 3, (2 * ch(c[0], 1) + ch(c[1], 1)) / 3,
                                    (2 * ch(c[0], 2) + ch(c[1], 2)) / 3, 255);
                        c[3] = rgba((ch(c[0], 0) + 2 * ch(c[1], 0)) / 3, (ch(c[0], 1) + 2 * ch(c[1], 1)) / 3,
                                    (ch(c[0], 2) + 2 * ch(c[1], 2)) / 3, 255);
                    } else {
                        c[2] = rgba((ch(c[0], 0) + ch(c[1], 0)) / 2, (ch(c[0], 1) + ch(c[1], 1)) / 2,
                                    (ch(c[0], 2) + ch(c[1], 2)) / 2, 255);
                        c[3] = 0;
                    }
                    const int sx = x0 + (s & 1) * 4, sy = y0 + (s >> 1) * 4;
                    for (int r = 0; r < 4; ++r)
                        for (int k = 0; k < 4; ++k) put(sx + k, sy + r, c[(q[4 + r] >> (6 - 2 * k)) & 3]);
                }
                break;
            }
        }
    return true;
}

// One TXTR chunk's payload (CTexture::Create: NAME, SIZE, IMAG, PALT, FMT)
bool texture(const Chunk& t, const uint8_t* end, bool indices, Image& img, int* fmt_out = nullptr) {
    const uint8_t* imag = nullptr;
    size_t imag_len = 0;
    const uint8_t* palt = nullptr;
    size_t palt_len = 0;
    int fmt = 6;
    for (const Chunk& c : children(t.data, t.size, end)) {
        if (c.id == id4("NAME")) {
            size_t n = 0;
            while (n < c.size && c.data[n]) ++n;
            img.name.assign(reinterpret_cast<const char*>(c.data), n);
        } else if (c.id == id4("SIZE") && c.size >= 8) {
            img.w = int(be32(c.data));
            img.h = int(be32(c.data + 4));
        } else if (c.id == id4("IMAG")) {
            imag = c.data;
            imag_len = c.size;
        } else if (c.id == id4("PALT")) {
            palt = c.data;
            palt_len = c.size;
        } else if (c.id == id4("FMT ") && c.size >= 1) {
            fmt = gx_format(c.data[0]);
        }
    }
    if (fmt_out) *fmt_out = fmt;
    if (!imag || img.w <= 0 || img.h <= 0 || img.w > 4096 || img.h > 4096) return false;
    return decode(fmt, imag, imag_len, img.w, img.h, palt, palt_len, indices, img.rgba);
}

void dump(const Image& img, const char* tag) {
    if (g_dump.empty() || img.rgba.empty()) return;
    std::vector<uint8_t> rgb(size_t(img.w) * size_t(img.h) * 3);
    for (size_t i = 0; i < img.rgba.size(); ++i) {
        const uint32_t c = img.rgba[i];
        const int a = int(c >> 24), bg = ((i % size_t(img.w)) / 8 + (i / size_t(img.w)) / 8) % 2 ? 96 : 64;
        for (int k = 0; k < 3; ++k) rgb[i * 3 + size_t(k)] = uint8_t((int(c >> (8 * k) & 255) * a + bg * (255 - a)) / 255);
    }
    const std::string path = g_dump + "/" + tag + img.name + ".png";
    ffcc::runtime::write_png_rgb(path.c_str(), rgb.data(), uint32_t(img.w), uint32_t(img.h));
}

std::vector<Image> set_images(const std::vector<uint8_t>& f) {
    std::vector<Image> all;
    if (f.size() < 16) return all;
    const uint8_t* end = f.data() + f.size();
    // CTextureSet::Create(void*): the root's 'TEX ' chunks, their 'SCEN' chunks, their 'TSET' chunks,
    // whose 'TXTR' chunks are the textures
    for (const Chunk& tx : children(f.data(), be32(f.data() + 4) & 0xFFFFFF, end)) {
        if (tx.id != id4("TEX ")) continue;
        for (const Chunk& sc : children(tx.data, tx.size, end)) {
            if (sc.id != id4("SCEN")) continue;
            for (const Chunk& ts : children(sc.data, sc.size, end)) {
                if (ts.id != id4("TSET")) continue;
                for (const Chunk& t : children(ts.data, ts.size, end)) {
                    if (t.id != id4("TXTR")) continue;
                    Image img;
                    if (!texture(t, end, false, img) || img.name.empty()) continue;
                    all.push_back(std::move(img));
                }
            }
        }
    }
    return all;
}

bool load_set(const char* path) {
    std::vector<uint8_t> f;
    if (!read_file(path, f)) return false;
    std::vector<Image> all = set_images(f);
    for (Image& img : all) {
        dump(img, "");
        g_tex[img.name] = std::move(img);
    }
    return !all.empty();
}

// The letters are about 20 lines high and drawn several times that. An index says how deep in the letter a texel is (the
// fringe, then the stroke to its centre), so enlarging the indices smoothly and colouring after gives smooth edges, where
// enlarging the coloured picture shows its texels.
constexpr int kUp = 4;

void enlarge(Font& f) {
    constexpr int kCols = 16;
    const int gw = f.gw, gh = f.gh, aw = f.index.w, ah = f.index.h;
    std::vector<int> cells;   // the atlas' cells that hold a character of ours
    Image small;
    for (Glyph& g : f.glyphs) {
        if (!g.ok) continue;
        const int x = gw * (g.index % f.cols), y = gh * (g.index / f.cols);
        if (x + gw > aw || y + gh > ah) {
            g.ok = false;
            continue;
        }
        g.index = int(cells.size());
        cells.push_back(y * aw + x);
    }
    const int rows = (int(cells.size()) + kCols - 1) / kCols;
    small.name = f.index.name;
    small.w = kCols * gw;
    small.h = rows * gh;
    small.rgba.assign(size_t(small.w) * size_t(small.h), 0u);
    f.smooth.assign(small.rgba.size() * kUp * kUp, 0);
    float weight[kUp][4];   // Mitchell and Netravali's cubic (B = C = 1/3)
    const auto near = [](float d) { return (7.0f * d * d * d - 12.0f * d * d + 16.0f / 3.0f) / 6.0f; };
    const auto far = [](float d) { return (-7.0f / 3.0f * d * d * d + 12.0f * d * d - 20.0f * d + 32.0f / 3.0f) / 6.0f; };
    for (int i = 0; i < kUp; ++i) {
        const float t = (float(i) + 0.5f) / float(kUp) - 0.5f, s = t < 0 ? t + 1.0f : t;
        weight[i][0] = far(1 + s);
        weight[i][1] = near(s);
        weight[i][2] = near(1 - s);
        weight[i][3] = far(2 - s);
    }
    std::vector<float> wide(size_t(gw) * kUp * size_t(gh));
    for (size_t c = 0; c < cells.size(); ++c) {
        const int cx = int(c) % kCols * gw, cy = int(c) / kCols * gh;
        const auto at = [&](int x, int y) { return f.index.rgba[size_t(cells[c] + y * aw + x)] & 15; };
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) small.rgba[size_t(cy + y) * size_t(small.w) + size_t(cx + x)] = at(x, y);
            for (int x = 0; x < gw * kUp; ++x) {
                const int i = x % kUp, x0 = x / kUp - (i * 2 + 1 < kUp ? 2 : 1);
                float v = 0;
                for (int k = 0; k < 4; ++k) v += weight[i][k] * float(at(std::clamp(x0 + k, 0, gw - 1), y));
                wide[size_t(y) * size_t(gw) * kUp + size_t(x)] = v;
            }
        }
        for (int y = 0; y < gh * kUp; ++y) {
            const int i = y % kUp, y0 = y / kUp - (i * 2 + 1 < kUp ? 2 : 1);
            uint8_t* out = &f.smooth[size_t(cy * kUp + y) * size_t(small.w) * kUp + size_t(cx * kUp)];
            for (int x = 0; x < gw * kUp; ++x) {
                float v = 0;
                for (int k = 0; k < 4; ++k) v += weight[i][k] * wide[size_t(std::clamp(y0 + k, 0, gh - 1)) * size_t(gw) * kUp + size_t(x)];
                out[x] = uint8_t(std::clamp(v, 0.0f, 15.0f) * 16.0f + 0.5f);
            }
        }
    }
    f.index = std::move(small);
    f.cols = kCols;
    for (Glyph& g : f.glyphs) {
        if (!g.ok) continue;
        const size_t cell = size_t(g.index / kCols * gh) * size_t(f.index.w) + size_t(g.index % kCols * gw);
        int x0 = gw, x1 = -1, y0 = gh, y1 = -1;
        for (int y = 0; y < gh; ++y)
            for (int x = 0; x < gw; ++x)
                if (f.index.rgba[cell + size_t(y) * size_t(f.index.w) + size_t(x)] >= 8) {
                    x0 = std::min(x0, x), x1 = std::max(x1, x);
                    y0 = std::min(y0, y), y1 = std::max(y1, y);
                }
        g.ink0 = x1 < 0 ? g.left : x0;
        g.ink1 = x1 < 0 ? g.left + g.width - 1 : x1;
        if (&g == &f.glyphs['H']) f.ink_top = y0, f.ink_bottom = y1;
    }
}

}  // namespace

bool read_font(const std::vector<uint8_t>& f, const char* name, Font& font) {
    if (f.size() < 16) return false;
    const uint8_t* end = f.data() + f.size();
    for (const Chunk& fc : children(f.data(), be32(f.data() + 4) & 0xFFFFFF, end)) {
        if (fc.id != id4("FONT")) continue;
        for (const Chunk& c : children(fc.data, fc.size, end)) {
            if (c.id == id4("INFO") && c.size >= 12) {
                font.gw = int(be32(c.data));
                font.gh = int(be32(c.data + 4));
                font.cols = int(be32(c.data + 8));
            } else if (c.id == id4("DATA")) {
                // 256 buckets of {u16 count; CFontGlyphEntry[count]} (8 bytes: u16 texture index, u8 code
                // high, metrics[2] {u8 left, u8 width}, pad); a byte character c: bucket c, code high 0
                const uint8_t* p = c.data;
                const uint8_t* e = c.data + c.size;
                for (int b = 0; b < 256 && p + 2 <= e; ++b) {
                    const int count = be16(p);
                    p += 2;
                    for (int k = 0; k < count && p + 8 <= e; ++k, p += 8)
                        if (p[2] == 0) {
                            font.glyphs[b].ok = true;
                            font.glyphs[b].index = be16(p);
                            // all of our text is outlined: metrics[1], what CFont::Draw takes for that (SetShadow(1)). In
                            // subfont.fnt those are whole cells, so its spacing is metrics[0]'s and the outline goes past it
                            const bool cell = p[6] >= font.gw;
                            font.glyphs[b].left = p[cell ? 3 : 5];
                            font.glyphs[b].width = p[cell ? 4 : 6];
                            font.glyphs[b].edge = cell ? 2 : 0;
                        }
                }
            } else if (c.id == id4("TXTR")) {
                // CTexture::Create on this chunk's own scope (a TXTR's children directly)
                Chunk t = c;
                texture(t, end, true, font.index);
                font.index.name = name;
            }
        }
    }
    font.ok = font.gw > 0 && font.gh > 0 && font.cols > 0 && font.gw <= 64 && font.gh <= 64 && font.cols <= 1024 && !font.index.rgba.empty();
    if (font.ok) enlarge(font);
    return font.ok;
}

namespace {

bool load_font(const char* path, Font& font) {
    std::vector<uint8_t> f;
    return read_file(path, f) && read_font(f, path, font);
}

}  // namespace

bool load() {
    if (g_tried) return g_ok;
    g_tried = true;
    if (const char* d = std::getenv("FFCC_MENU_ART_DUMP"); d && *d) g_dump = d;
    std::string why;
    if (!load_set("dvd/menu/solo2.tex")) why = "dvd/menu/solo2.tex";
    else if (!load_set("dvd/menu/solo1.tex")) why = "dvd/menu/solo1.tex";
    else if (!load_font("dvd/menu/gc22.fnt", g_fonts[0])) why = "dvd/menu/gc22.fnt";
    else if (!load_font("dvd/menu/subfont.fnt", g_fonts[1])) why = "dvd/menu/subfont.fnt";
    g_ok = why.empty();
    if (!g_ok) ffcc::status::set("menu_art_error", why.c_str());
    ffcc::status::set("menu_art_textures", static_cast<long long>(g_tex.size()));
    ffcc::status::set("menu_art_bytes", g_bytes);
    if (!g_dump.empty() && g_ok) {   // the font atlases with the list palette (white, dark shadow)
        for (Font& f : g_fonts) {
            Image img = f.index;
            for (uint32_t& c : img.rgba) {
                const int i = int(c & 15);
                static const uint8_t kA[16] = {0x00, 0x0A, 0x1E, 0x32, 0x46, 0x64, 0xD2, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
                const int l = i < 8 ? 254 : 254 - (254 - 32) * (i - 7) / 8;
                c = rgba(l, l, l, kA[i]);
            }
            img.name = f.index.name.substr(f.index.name.rfind('/') + 1);
            dump(img, "font-");
            Image idx = f.index;   // the palette indices as grey levels (index x 17)
            for (uint32_t& c : idx.rgba) c = rgba(int(c & 15) * 17, int(c & 15) * 17, int(c & 15) * 17, 255);
            idx.name = img.name;
            dump(idx, "font-index-");
        }
    }
    return g_ok;
}

bool loaded() { return g_ok; }

const Image* tex(const char* name) {
    auto it = g_tex.find(name);
    if (it == g_tex.end()) return nullptr;
    Image& img = it->second;
    if (!img.tex) img.tex = update_texture(0, uint32_t(img.w), uint32_t(img.h), img.rgba.data());
    return &img;
}

Font* font(int which) { return which >= 0 && which < 2 && g_fonts[which].ok ? &g_fonts[which] : nullptr; }

ImTextureID font_tex(Font& f, uint32_t highlight, uint32_t shadow) {
    const uint64_t key = uint64_t(highlight) << 32 | shadow;
    for (size_t i = 0; i < f.keys.size(); ++i)
        if (f.keys[i] == key) return f.tinted[i].tex;
    // CMenuPcs::loadFont's palette: index k < 8 the highlight colour, k >= 8 blended toward the shadow
    // colour by (k - 8) / 8; alpha the index's ramp (alpha1)
    static const uint8_t kAlpha[16] = {0x00, 0x0A, 0x1E, 0x32, 0x46, 0x64, 0xD2, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint32_t pal[241];   // by index x 16
    for (int n = 0; n <= 240; ++n) {
        const float k = float(n) / 16.0f;
        const int below = n / 16, next = std::min(below + 1, 15);
        int c[3];
        for (int j = 0; j < 3; ++j) {
            const int hi = int(highlight >> (24 - 8 * j) & 255), sh = int(shadow >> (24 - 8 * j) & 255);
            if (k < 8) c[j] = hi;
            else {
                const float blend = 1.0f - (k - 8.0f) / 8.0f;
                c[j] = int(float(hi) * blend + float(sh) * (1.0f - blend));
            }
        }
        if (highlight == kNoEdge) {   // the stroke alone: its depth is how much of it covers the texel
            pal[n] = rgba(int(shadow >> 24), int(shadow >> 16 & 255), int(shadow >> 8 & 255), int(255.0f * std::clamp((k - 7.0f) / 4.0f, 0.0f, 1.0f)));
            continue;
        }
        pal[n] = rgba(c[0], c[1], c[2], int(float(kAlpha[below]) + (k - float(below)) * float(kAlpha[next] - kAlpha[below])));
    }
    Image img;
    img.w = f.index.w * kUp;
    img.h = f.index.h * kUp;
    img.rgba.resize(f.smooth.size());
    for (size_t i = 0; i < img.rgba.size(); ++i) img.rgba[i] = pal[f.smooth[i]];
    img.tex = update_texture(0, uint32_t(img.w), uint32_t(img.h), img.rgba.data());
    f.keys.push_back(key);
    f.tinted.push_back(std::move(img));
    f.tinted.back().rgba.clear();
    f.tinted.back().rgba.shrink_to_fit();
    return f.tinted.back().tex;
}

Ink ink(const Font& f, const char* text, float margin) {
    Ink r{0.0f, float(f.ink_top), 0.0f, float(f.ink_bottom + 1)};
    float x = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        const Glyph& g = f.glyphs[*p].ok ? f.glyphs[*p] : f.glyphs[uint8_t('?')];
        if (x == 0) r.left = float(g.ink0 - g.left);
        r.right = x + float(g.ink1 + 1 - g.left);
        x += margin + float(g.width);
    }
    return r;
}

float text_width(const Font& f, const char* text, float margin) {
    float w = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        const Glyph& g = f.glyphs[*p].ok ? f.glyphs[*p] : f.glyphs[uint8_t('?')];
        w += margin + float(g.width);
    }
    return w;
}

float draw_text(ImDrawList* list, Font& f, const char* text, ImVec2 o, float x, float y, float k, float scale, float margin,
                uint32_t highlight, uint32_t shadow, float alpha) {
    if (!f.ok) return x;
    const ImTextureID t = font_tex(f, highlight, shadow);
    const float tw = float(f.index.w), th = float(f.index.h);
    const ImU32 tint = IM_COL32(255, 255, 255, int(255.0f * std::clamp(alpha, 0.0f, 1.0f)));
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        const Glyph& g = f.glyphs[*p].ok ? f.glyphs[*p] : f.glyphs[uint8_t('?')];
        if (!g.ok) continue;
        // CFont::Draw: u from the glyph's cell plus its left edge, half a texel in at the cell's edges
        const int before = std::min(g.edge, g.left), after = std::max(0, std::min(g.edge, f.gw - g.left - g.width));
        float u0 = float(g.left - before + f.gw * (g.index % f.cols));
        const float v0 = float(f.gh * (g.index / f.cols)) + 0.5f;
        float u1 = u0 + float(before + g.width + after);
        const float v1 = v0 + float(f.gh) - 1.0f;
        if (g.left == before) u0 += 0.5f;
        if (f.gw == g.left + g.width + after) u1 -= 0.5f;
        const float x0 = x - float(before) * scale, x1 = x + float(g.width + after) * scale, y1 = y + float(f.gh) * scale;
        list->AddImage(t, ImVec2(o.x + x0 * k, o.y + y * k), ImVec2(o.x + x1 * k, o.y + y1 * k), ImVec2(u0 / tw, v0 / th),
                       ImVec2(u1 / tw, v1 / th), tint);
        x += scale * (float(g.width) + margin);
    }
    return x;
}

std::vector<Image> read_set(const std::vector<uint8_t>& file) { return set_images(file); }

int textures() { return int(g_tex.size()); }
long long bytes_read() { return g_bytes; }

}  // namespace ffcc::hud::menuart
