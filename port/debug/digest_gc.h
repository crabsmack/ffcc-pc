// The v1 game block computed from a big-endian GameCube MEM1 image (24 MiB, physical address 0 =
// effective 0x80000000): the executable form of the digest definitions in
// tools/dolphin/trace_schema.py, with the USA addresses.
// The port fills its rows from its own native structs with crc32.h; this file is the reference
// those per-field serializers are checked against (a Dolphin MEM1 dump in, Dolphin's row out),
// and documents each digest's exact byte order in code.
#pragma once

#include <cstdint>

#include "trace_v1.gen.h"

namespace ffcc::trace {

struct GcImage {
    const uint8_t* ram;  // physical MEM1, big-endian as on the console
    uint32_t size;

    bool valid(uint32_t addr, uint32_t len) const {
        return (addr & 0x80000000u) && uint64_t(addr & 0x3FFFFFFFu) + len <= size;
    }
    const uint8_t* ptr(uint32_t addr, uint32_t len) const { return valid(addr, len) ? ram + (addr & 0x3FFFFFFFu) : nullptr; }
    uint8_t u8(uint32_t a) const { const uint8_t* p = ptr(a, 1); return p ? p[0] : 0; }
    uint16_t u16(uint32_t a) const { const uint8_t* p = ptr(a, 2); return p ? uint16_t(p[0] << 8 | p[1]) : 0; }
    uint32_t u32(uint32_t a) const {
        const uint8_t* p = ptr(a, 4);
        return p ? uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3] : 0;
    }
};

// Fills every game-block field of `row` from the image (frame_crc over the XFB at xfb_addr, an
// effective address, 0 = not computed); the producer block gets only bad_reads. Returns the
// bad_reads bits (a non-null pointer outside MEM1, a capped list).
uint32_t row_from_gc_image(const GcImage& mem, uint32_t xfb_addr, Row* row);

}  // namespace ffcc::trace
