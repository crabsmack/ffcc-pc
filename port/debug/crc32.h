// The digest primitives of the v1 trace (tools/dolphin/trace_schema.py, "Digests"): zlib CRC-32
// (reflected polynomial 0xEDB88320, init and final xor 0xFFFFFFFF; crc32(0, ...) chaining) over
// the listed fields serialized big-endian one by one, and FNV-1a 32 for script_hash. The port
// feeds its own (host-order) fields through be16/be32/be64 in the schema's order; a range that
// the producer could not read goes in as zeros of the same length.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ffcc::trace {

// t[0]: zlib's table; t[k]: the same byte with k zero bytes after it (slicing by 8)
struct Crc32Tables {
    uint32_t t[8][256];
    constexpr Crc32Tables() : t{} {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i)
            for (int k = 1; k < 8; ++k) t[k][i] = t[0][t[k - 1][i] & 0xFF] ^ (t[k - 1][i] >> 8);
    }
};
inline constexpr Crc32Tables kCrc32{};

struct Crc32 {
    uint32_t value = 0;  // zlib's crc32() of nothing

    static const uint32_t* table() { return kCrc32.t[0]; }
    Crc32& bytes(const void* data, size_t n) {
        const uint32_t* t = table();
        const uint8_t* p = static_cast<const uint8_t*>(data);
        uint32_t c = value ^ 0xFFFFFFFFu;
        const auto& s = kCrc32.t;
        for (; n >= 8; n -= 8, p += 8) {   // eight bytes a step (little-endian hosts), the same value
            uint32_t a, b;
            __builtin_memcpy(&a, p, 4), __builtin_memcpy(&b, p + 4, 4);
            a ^= c;
            c = s[7][a & 0xFF] ^ s[6][a >> 8 & 0xFF] ^ s[5][a >> 16 & 0xFF] ^ s[4][a >> 24] ^
                s[3][b & 0xFF] ^ s[2][b >> 8 & 0xFF] ^ s[1][b >> 16 & 0xFF] ^ s[0][b >> 24];
        }
        for (size_t i = 0; i < n; ++i) c = t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
        value = c ^ 0xFFFFFFFFu;
        return *this;
    }
    Crc32& zeros(size_t n) {
        static const uint8_t z[64] = {};
        while (n) {
            const size_t k = n < sizeof(z) ? n : sizeof(z);
            bytes(z, k);
            n -= k;
        }
        return *this;
    }
    Crc32& be8(uint8_t v) { return bytes(&v, 1); }
    Crc32& be16(uint16_t v) {
        const uint8_t b[2] = {uint8_t(v >> 8), uint8_t(v)};
        return bytes(b, 2);
    }
    Crc32& be32(uint32_t v) {
        const uint8_t b[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
        return bytes(b, 4);
    }
    Crc32& be64(uint64_t v) {
        be32(uint32_t(v >> 32));
        return be32(uint32_t(v));
    }
    template <class T>
    Crc32& be16_array(const T* a, size_t n) {
        for (size_t i = 0; i < n; ++i) be16(uint16_t(a[i]));
        return *this;
    }
    template <class T>
    Crc32& be32_array(const T* a, size_t n) {
        for (size_t i = 0; i < n; ++i) be32(uint32_t(a[i]));
        return *this;
    }
};

// script_hash: FNV-1a 32 over the name's bytes up to its NUL (at most 256); "" = 0x811C9DC5.
inline uint32_t fnv1a32(const char* s, size_t max = 256) {
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < max && s && s[i]; ++i) h = (h ^ uint8_t(s[i])) * 0x01000193u;
    return h;
}

}  // namespace ffcc::trace
