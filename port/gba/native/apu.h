// port/gba/native/apu.h: the native GBA's sound output: Direct Sound A/B (the FIFOs, fed by
// the special-timing DMA channels at each overflow of their timer) and the four PSG channels from
// the NR registers, mixed as the GBA's SOUNDCNT_H / SOUNDBIAS say, at the output rate SOUNDBIAS's
// resolution sets (32,768 Hz at reset, 65,536 Hz once m4a's SoundInit sets it), as the emulated
// cores' mGBA APU outputs (the capture, audio.h) so the two compare under G1's metric.
//
// References: GBATEK ("GBA Sound Controller", "Sound Channels 1-4", "DMA Sound A/B"), mGBA's APU
// (MPL-2.0, src/gba/audio.c and src/gb/audio.c: read to learn the output scale, FIFO and sampling
// rules; no code copied). The m4a engine's own state lives in the program's memory; this is the
// hardware behind it. All of it is in one struct (Apu), so a snapshot is a copy of it (
// register it as the "apu" section).
#pragma once

#include <cstddef>
#include <cstdint>

namespace ffcc::gba::native {

struct ApuSquare {
    uint8_t on, duty, step, vol, env_dir, env_period, env_count, len_on;
    uint16_t freq, len;
    uint32_t timer;          // GBA cycles to the next duty step
    uint8_t sweep_period, sweep_shift, sweep_neg, sweep_count, sweep_on, pad[3];
    uint16_t shadow;
};
struct ApuWave {
    uint8_t on, dac, bank, two_banks, vol, force75, pos, len_on;
    uint16_t freq, len;
    uint32_t timer;
    uint8_t ram[32];         // two banks of 16 bytes (32 four-bit samples each)
};
struct ApuNoise {
    uint8_t on, vol, env_dir, env_period, env_count, len_on, width7, pad;
    uint16_t len, lfsr;
    uint32_t timer, period;
};

struct Apu {
    uint64_t cycle;            // the APU has run to this cycle
    uint64_t next_sample;      // the next output sample's cycle
    uint64_t next_seq;         // the next frame-sequencer step (512 Hz)
    uint32_t seq_step;
    uint32_t master_on;        // SOUNDCNT_X bit 7 as last written (an off-to-on write restarts the sequencer)
    int8_t held[4];            // each PSG channel's last level while it played (a stopped one holds it)
    uint32_t fifo[2][8];       // the Direct Sound FIFOs (words)
    uint8_t fifo_r[2], fifo_n[2];
    uint32_t cur_word[2];      // the word being played, its bytes left
    uint8_t cur_left[2];
    int8_t sample[2];          // the FIFO's current output sample (held between timer overflows)
    uint64_t tm_last[2];       // the last overflow handled per timer
    ApuSquare sq[2];
    ApuWave wave;
    ApuNoise noise;
    uint32_t rate;             // output Hz (0: not reported yet)
    int16_t out[2 * 2048];     // output not yet handed to the host
    uint32_t out_n;
};

// What the runtime gives the APU.
struct ApuHost {
    void* ctx;
    const uint8_t* io;         // the instance's I/O registers (0x400 bytes, as written)
    // timer n's state: counting (enabled, not cascaded), its period in cycles, its start cycle
    bool (*timer)(void* ctx, int n, uint64_t* period, uint64_t* start);
    // the FIFO's DMA (channel 1 or 2 in special timing aimed at FIFO A/B): up to 4 words, their count
    int (*fifo_dma)(void* ctx, int fifo, uint32_t words[4]);
    // output: n stereo frames at `rate` Hz
    void (*post)(void* ctx, const int16_t* lr, size_t n, uint32_t rate);
};

void apu_reset(Apu& a, uint64_t cycle);
// run the APU to `cycle` (timer overflows, FIFO DMA, output samples)
void apu_run(Apu& a, const ApuHost& h, uint64_t cycle);
// a sound register written (offset 0x60-0xAF; the I/O array already holds the new value; FIFO
// words go through apu_fifo_write); call apu_run up to the write's cycle first
// `mask`: the bytes the store wrote (0x00FF, 0xFF00 or 0xFFFF): a byte store to NRx3 neither
// retriggers the channel nor reloads a length its other byte holds
void apu_write(Apu& a, const ApuHost& h, uint32_t off, uint16_t value, uint16_t mask);
void apu_fifo_write(Apu& a, int fifo, uint32_t word);
// hand the output collected so far to the host
void apu_flush(Apu& a, const ApuHost& h);

}  // namespace ffcc::gba::native
