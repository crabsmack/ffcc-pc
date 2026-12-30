// port/online/portrait.cpp: see portrait.h
#include "portrait.h"

#include <stdlib.h>
#include <string.h>

#include "discfile.h"

namespace ffcc::portrait {

namespace {

constexpr int kCharacters = 32;   // 4 tribes, 2 each, 4 looks: the sheet's first rows

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

}  // namespace

int of_character(int id) {
    if (id < 100) return kUnknown;
    const int t = id % 100 + (id - 100) / 100 * 4;   // ringmenu.cpp's iconCol
    return id % 100 < 4 && t < kCharacters ? t : kUnknown;
}

std::string text(const std::vector<int>& faces) {
    std::string t;
    for (int f : faces) t += (t.empty() ? "" : ",") + (f < 0 ? std::string("-") : std::to_string(f));
    return t.empty() ? "-" : t;
}

std::vector<int> parse(const std::string& word) {
    std::vector<int> v;
    if (word.empty() || word == "-") return v;
    size_t at = 0;
    while (at <= word.size() && v.size() < 8) {
        const size_t c = word.find(',', at);
        const std::string w = word.substr(at, c == std::string::npos ? c : c - at);
        int f = kUnknown;
        if (!w.empty() && w.size() <= 2 && w.find_first_not_of("0123456789") == std::string::npos) f = atoi(w.c_str());
        v.push_back(f < kCharacters ? f : kUnknown);
        if (c == std::string::npos) break;
        at = c + 1;
    }
    return v;
}

bool load(const char* disc, std::vector<uint8_t>* rgba) {
    constexpr int W = kAcross * kSide, H = kDown * kSide;
    std::vector<uint8_t> tex;
    if (!discfile::read(disc, "dvd/menu/face.tex", &tex)) return false;
    // TEX > SCEN > TSET > TXTR: chunks of a 16-byte head (name, size) and data filled up to 16 bytes
    const uint8_t *image = nullptr, *palette = nullptr;
    bool fits = false, c8 = false;
    for (size_t o = 0x40; o + 16 <= tex.size();) {
        const size_t n = be32(&tex[o + 4]);
        if (n > tex.size() - o - 16) break;
        const uint8_t* d = &tex[o + 16];
        if (!memcmp(&tex[o], "SIZE", 4) && n >= 8) fits = be32(d) == (uint32_t)W && be32(d + 4) == (uint32_t)H;
        if (!memcmp(&tex[o], "FMT ", 4) && n >= 1) c8 = d[0] == 2;
        if (!memcmp(&tex[o], "PALT", 4) && n >= 1024) palette = d;
        if (!memcmp(&tex[o], "IMAG", 4) && n >= size_t(W) * H) image = d;
        o += 16 + ((n + 15) & ~size_t(15));
    }
    if (!image || !palette || !fits || !c8) return false;
    // 8 x 4 blocks of palette numbers; two IA8 palettes: the first holds green and red, the second alpha and blue
    rgba->assign(size_t(W) * H * 4, 0);
    for (int by = 0; by < H; by += 4)
        for (int bx = 0; bx < W; bx += 8)
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 8; ++x) {
                    const uint8_t *a = palette + 2 * *image++, *b = a + 512;
                    uint8_t* o = &(*rgba)[(size_t(by + y) * W + bx + x) * 4];
                    o[0] = a[1], o[1] = a[0], o[2] = b[1], o[3] = b[0];
                }
    return true;
}

}  // namespace ffcc::portrait
