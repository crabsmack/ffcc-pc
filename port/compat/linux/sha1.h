// port/compat/linux/sha1.h: SHA-1 (FIPS 180-4) for the Linux build's disc check (port/main.cpp's
// sha1_file; Windows uses BCrypt). Header-only, the port's own code; checked against the pinned
// disc's SHA-1 on every Linux run (a wrong digest refuses the disc).
#pragma once
#include <cstdint>
#include <cstring>

namespace ffcc::sha1 {

struct Ctx {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint64_t bytes = 0;
    unsigned char buf[64];
    size_t n = 0;
};

inline uint32_t rol(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }

inline void block(Ctx& c, const unsigned char* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = c.h[0], b = c.h[1], d = c.h[3], e = c.h[4], cc = c.h[2];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) { f = (b & cc) | (~b & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ cc ^ d; k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDCu; }
        else { f = b ^ cc ^ d; k = 0xCA62C1D6u; }
        const uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol(b, 30); b = a; a = t;
    }
    c.h[0] += a; c.h[1] += b; c.h[2] += cc; c.h[3] += d; c.h[4] += e;
}

inline void update(Ctx& c, const void* data, size_t len) {
    const auto* p = static_cast<const unsigned char*>(data);
    c.bytes += len;
    if (c.n) {
        const size_t take = len < 64 - c.n ? len : 64 - c.n;
        std::memcpy(c.buf + c.n, p, take);
        c.n += take; p += take; len -= take;
        if (c.n == 64) { block(c, c.buf); c.n = 0; }
    }
    for (; len >= 64; p += 64, len -= 64) block(c, p);
    if (len) { std::memcpy(c.buf, p, len); c.n = len; }
}

inline void finish(Ctx& c, unsigned char out[20]) {
    const uint64_t bits = c.bytes * 8;
    const unsigned char one = 0x80, zero = 0;
    update(c, &one, 1);
    while (c.n != 56) update(c, &zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
    update(c, len, 8);
    for (int i = 0; i < 20; ++i) out[i] = static_cast<unsigned char>(c.h[i / 4] >> (24 - 8 * (i % 4)));
}

}  // namespace ffcc::sha1
