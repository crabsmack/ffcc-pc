// SPDX-License-Identifier: MPL-2.0
// port/gba/ppu/ppu.h: the native GBA picture processor. A scanline renderer for the GBA's
// tile modes (0, 1, 2): text and affine backgrounds, objects (affine and double size included), the
// two windows and the OBJ window, alpha blending and brightness, mosaic, and every per-scanline
// effect (HBlank DMA, VCount splits) through register state captured per line.
//
// The behaviour is GBATEK's, and where emulators differ, mGBA's software renderer's (the P4 oracle:
// A5 asks for frames pixel-equal to mGBA's), whose source (MPL-2.0) was read to learn it; this file
// is written for the port, and offered under mGBA's licence, MPL-2.0, as the conservative choice for
// code that reproduces that renderer's model (the flagged-pixel compositing). No mGBA header here:
// the renderer is a standalone component, fed by
//   - the emulated core (port/gba/core.cpp, FFCC_GBA_PPU_CHECK: the core's memory, compared with
//     mGBA's own frame in process), the synthetic scenes of tools/port/ppu_tests.py, and
//   - the native client's hardware layer: the instance's memory.
//
// The input of a scanline is a plain struct of pointers to the four memory regions and the I/O
// registers as they are when the line is drawn (the start of its HBlank), plus which affine
// reference-point registers were written since the previous line (a write reloads the internal
// reference point; the value alone can't tell). Between frames, finish_frame() at the start of
// VBlank (the windows' vertical state, the affine reference points). The output is the frame in
// mGBA's 32-bit color: 0x00BBGGRR with 8-bit channels (c8 = c5 << 3 | c5 >> 2) plus, in the top
// byte, the renderer's pixel flags (as mGBA's frame carries them; compare color with kColorMask).
#pragma once

#include <cstddef>
#include <cstdint>

namespace ffcc::gba::ppu {

constexpr int kWidth = 240, kHeight = 160;
constexpr uint32_t kVramSize = 0x18000, kPlttSize = 0x400, kOamSize = 0x400;
constexpr int kIoHalfwords = 0x30;            // DISPCNT (0x00) .. BLDY (0x54), halfword-indexed
constexpr uint32_t kColorMask = 0x00FFFFFF;   // the color part of an output pixel

// affine_written bits
enum : uint8_t { kBg2X = 1, kBg2Y = 2, kBg3X = 4, kBg3Y = 8, kAffineAll = 15 };

struct Line {
    const uint8_t* vram;    // 0x06000000, 96 KiB
    const uint8_t* pltt;    // 0x05000000, 1 KiB (BG then OBJ palettes)
    const uint8_t* oam;     // 0x07000000, 1 KiB
    const uint16_t* io;     // 0x04000000, at least kIoHalfwords halfwords; io[0] = DISPCNT
    uint8_t affine_written; // kBg2X | ... written since the previous line was drawn
};

class Renderer {
public:
    Renderer();
    // Power-on / program load: register state to its reset values, the frame white (mGBA's).
    void reset();
    // Draw line y (0..159) with the state of `in`.
    void draw_line(int y, const Line& in);
    // The start of VBlank (line 160), with the I/O registers as they are then.
    void finish_frame(const uint16_t* io);
    const uint32_t* frame() const { return out_; }
    uint32_t* frame() { return out_; }

    // Planted errors for the checks' controls: an offset added to one palette entry's 15-bit value
    // as this renderer reads it (index 0..511), 0 = none.
    void plant_palette(int index, int delta) { plant_index_ = index, plant_delta_ = delta; }

    struct State;   // the renderer's per-line working state (ppu.cpp)

    // The persistent state below (not the frame, not the plants) as kStateBytes bytes: the native
    // instances' snapshots keep it (the ppu section of port/gba/native/native.h). Not all of it
    // is reloaded at VBlank (a BG disabled late stays -2/-1, a window's flag only on some VCOUNTs,
    // fresh_), so it is saved rather than derived.
    static constexpr size_t kStateBytes = 4 * 4 + 1 + 2 + 2 + 4 * 4 + 1;
    void get_state(uint8_t* out) const;
    void set_state(const uint8_t* in);

private:
    void enable_bg(int i, bool active, int next_y, int mode);

    // persistent state (across lines and frames), as the hardware's / mGBA's renderer keeps it
    int enabled_[4];        // per BG: 0 off, 1..3 pending (enabled a few lines late), 4 on, -2/-1 just disabled
    bool fresh_;            // reset and no line drawn yet: DISPCNT writes take effect at once
    uint16_t prev_dispcnt_; // DISPCNT at the previous line (a change = a write)
    bool win_on_[2];        // window 0/1 vertical state
    int32_t sx_[2], sy_[2]; // BG2/BG3 internal reference points (24.8, sign-extended 28 bits)
    int8_t win0_priority_;  // the first window span's control priority, kept across lines (mGBA)
    int plant_index_ = -1, plant_delta_ = 0;
    uint32_t out_[kWidth * kHeight];

    // the palettes as colors, a cache of the line's input, never state (not in get_state). A
    // line converted all 512 entries (brightened or darkened too) every line, though the palette RAM rarely changes
    // within a frame. Kept per renderer (the working state is per thread, and the native clients share a thread),
    // keyed by the raw palette RAM it was converted from and all else the conversion reads (the effect, BLDY, the
    // plant): any difference converts again, so a line drawn from the cache has the same bytes as one converted.
    void convert_palettes(const uint8_t* pltt, int effect, unsigned bldy);
    bool pal_valid_ = false;
    int pal_effect_ = 0;
    unsigned pal_bldy_ = 0;
    int pal_plant_index_ = -1, pal_plant_delta_ = 0;
    uint8_t pal_raw_[kPlttSize];
    uint32_t pal_normal_[512], pal_variant_[512];
    // the same for the line's object list (OAM's visible entries, parsed), keyed by the raw OAM it was parsed from
    bool oam_valid_ = false;
    int oam_n_ = 0;
    uint8_t oam_raw_[kOamSize];
    alignas(8) uint8_t oam_clean_[128 * 16];
};

// The object layer of the line last drawn on this thread (240 flagged pixels; tests).
const uint32_t* debug_sprite_layer();
// Its window spans (up to 8): end x, control bits, control priority; returns how many.
int debug_spans(uint8_t* end, uint8_t* packed, int8_t* priority);

}  // namespace ffcc::gba::ppu
