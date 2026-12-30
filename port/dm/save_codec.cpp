// The memory-card save's encode/decode/checksum image on x64 (see save_codec.h).
#include "save_codec.h"

#include <stdint.h>
#include <string.h>

namespace {

constexpr size_t kRandomOffset = 0x18;   // offsetof(Mc::SaveDat, m_random): the first encoded word
constexpr size_t kRotateKeyOffset = 0x11;  // offsetof(Mc::SaveDat, m_rotateKey): a byte, never encoded

inline uint32_t rotl(uint32_t v, unsigned r) { return r ? (v << r) | (v >> (32 - r)) : v; }
inline uint32_t rotr(uint32_t v, unsigned r) { return r ? (v >> r) | (v << (32 - r)) : v; }

unsigned char g_image[PORT_SAVE_DAT_SIZE];

}  // namespace

extern "C" void port_save_encode(void* buf, size_t size) {
    unsigned char* b = static_cast<unsigned char*>(buf);
    if (size < PORT_SAVE_DAT_SIZE) {
        return;
    }
    port_save_to_be(b);
    const unsigned rot = b[kRotateKeyOffset] % 32;
    for (size_t off = kRandomOffset; off + 4 <= size; off += 4) {
        uint32_t v;
        memcpy(&v, b + off, 4);
        v = rotl(__builtin_bswap32(v), rot);   // big-endian load, rotate
        memcpy(b + off, &v, 4);                 // little-endian store (the GameCube's lwbrx + stw)
    }
}

extern "C" void port_save_decode(void* buf, size_t size) {
    unsigned char* b = static_cast<unsigned char*>(buf);
    if (size < PORT_SAVE_DAT_SIZE) {
        return;
    }
    const unsigned rot = b[kRotateKeyOffset] % 32;
    for (size_t off = kRandomOffset; off + 4 <= size; off += 4) {
        uint32_t v;
        memcpy(&v, b + off, 4);                 // little-endian load (lwbrx)
        v = __builtin_bswap32(rotr(v, rot));    // rotate back, big-endian store
        memcpy(b + off, &v, 4);
    }
    port_save_from_be(b);
}

extern "C" const unsigned char* port_save_be_image(const void* dat) {
    memcpy(g_image, dat, sizeof(g_image));
    port_save_to_be(g_image);
    return g_image;
}
