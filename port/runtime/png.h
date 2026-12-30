// port/runtime/png.h: the frame capture's picture (FFCC_CAPTURE_PNG): RGBA8 rows resampled to the
// size tools/port/title_diff.py scores (640x448 RGB) and written as a PNG with stored (uncompressed)
// deflate blocks: no zlib, byte-exact and decodable by any reader. Header-only, no OS calls besides
// stdio, so the tests use the same code.
#pragma once

#include <cstdint>
#include <cstdio>
#include <vector>

#include "../debug/crc32.h"

namespace ffcc::runtime {

// Area-average (box) resample of RGBA8 `src` (w x h, rows of `pitch` bytes) to RGB8 dw x dh. Equal
// sizes copy exactly; each destination pixel averages the source pixels its footprint covers
// (fractional edges weighted), so a 2x or 3x backbuffer comes down the way K4's references did.
inline std::vector<uint8_t> resample_rgb(const uint8_t* src, uint32_t w, uint32_t h, uint32_t pitch, uint32_t dw,
                                         uint32_t dh) {
    std::vector<uint8_t> out(size_t(dw) * dh * 3);
    if (!w || !h || !dw || !dh) return out;
    if (w == dw && h == dh) {
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c) out[(size_t(y) * dw + x) * 3 + c] = src[size_t(y) * pitch + x * 4 + c];
        return out;
    }
    const double sx = double(w) / dw, sy = double(h) / dh;
    for (uint32_t y = 0; y < dh; ++y) {
        const double y0 = y * sy, y1 = (y + 1) * sy;
        for (uint32_t x = 0; x < dw; ++x) {
            const double x0 = x * sx, x1 = (x + 1) * sx;
            double acc[3] = {0, 0, 0}, wsum = 0;
            for (uint32_t yy = uint32_t(y0); yy < h && yy < y1; ++yy) {
                const double wy = (yy + 1 < y1 ? yy + 1 : y1) - (yy > y0 ? yy : y0);
                for (uint32_t xx = uint32_t(x0); xx < w && xx < x1; ++xx) {
                    const double wx = (xx + 1 < x1 ? xx + 1 : x1) - (xx > x0 ? xx : x0);
                    const double wt = wx * wy;
                    const uint8_t* p = src + size_t(yy) * pitch + xx * 4;
                    for (int c = 0; c < 3; ++c) acc[c] += p[c] * wt;
                    wsum += wt;
                }
            }
            for (int c = 0; c < 3; ++c) {
                const double v = wsum > 0 ? acc[c] / wsum : 0;
                out[(size_t(y) * dw + x) * 3 + c] = uint8_t(v + 0.5 > 255 ? 255 : v + 0.5);
            }
        }
    }
    return out;
}

// The PNG bytes of an RGB8 image (colour type 2, 8 bits, filter 0 on every row).
inline std::vector<uint8_t> png_rgb(const uint8_t* rgb, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw;  // the filtered scanlines
    raw.reserve(size_t(h) * (w * 3 + 1));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb + size_t(y) * w * 3, rgb + size_t(y + 1) * w * 3);
    }
    std::vector<uint8_t> z = {0x78, 0x01};  // zlib header, no compression preset
    for (size_t off = 0; off < raw.size() || raw.empty();) {
        const size_t n = raw.size() - off < 65535 ? raw.size() - off : 65535;
        const bool last = off + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + long(off), raw.begin() + long(off + n));
        off += n;
        if (last) break;
    }
    uint32_t a = 1, b = 0;  // adler32
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    const uint32_t adler = b << 16 | a;
    for (int s = 24; s >= 0; s -= 8) z.push_back(uint8_t(adler >> s));

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        const uint32_t n = uint32_t(data.size());
        for (int s = 24; s >= 0; s -= 8) png.push_back(uint8_t(n >> s));
        const size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        ffcc::trace::Crc32 c;
        c.bytes(png.data() + start, png.size() - start);
        for (int s = 24; s >= 0; s -= 8) png.push_back(uint8_t(c.value >> s));
    };
    std::vector<uint8_t> ihdr;
    for (uint32_t v : {w, h})
        for (int s = 24; s >= 0; s -= 8) ihdr.push_back(uint8_t(v >> s));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    return png;
}

inline bool write_png_rgb(const char* path, const uint8_t* rgb, uint32_t w, uint32_t h) {
    const std::vector<uint8_t> png = png_rgb(rgb, w, h);
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    return std::fclose(f) == 0 && ok;
}

}  // namespace ffcc::runtime
