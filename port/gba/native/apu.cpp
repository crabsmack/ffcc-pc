// port/gba/native/apu.cpp: the native GBA's sound output (apu.h has the model and its sources).
#include "apu.h"

#include <cstdlib>
#include <cstring>

namespace ffcc::gba::native {
namespace {

constexpr uint64_t kSeqCycles = 16777216 / 512;   // the frame sequencer: 512 Hz
constexpr int kMasterVolume = 0x100;              // mGBA's full volume (the emulated cores')

uint16_t rd16(const ApuHost& h, uint32_t o) { return uint16_t(h.io[o] | h.io[o + 1] << 8); }

const uint8_t kDuty[4][8] = {{0, 0, 0, 0, 0, 0, 0, 1}, {1, 0, 0, 0, 0, 0, 0, 1}, {1, 0, 0, 0, 0, 1, 1, 1}, {0, 1, 1, 1, 1, 1, 1, 0}};

uint32_t square_period(const ApuSquare& s) { return (2048u - (s.freq & 0x7FF)) * 16u; }

// a new frequency keeps the duty step's phase: the next step a new period after the last one (mGBA
// anchors its steps at the last one, src/gb/audio.c GBAudioRun; the psg cases), at once if that
// is past
void set_square_freq(ApuSquare& s, uint16_t f)
{
    const int64_t oldp = square_period(s);
    s.freq = uint16_t(f & 0x7FF);
    const int64_t t = int64_t(s.timer) + int64_t(square_period(s)) - oldp;
    s.timer = t < 1 ? 1u : uint32_t(t);
}
uint32_t wave_period(const ApuWave& w) { return (2048u - (w.freq & 0x7FF)) * 8u; }

// ---- the PSG ----------------------------------------------------------------------------------------
void advance(Apu& a, uint64_t cycles)
{
    if (!cycles)
        return;
    for (ApuSquare& s : a.sq) {
        if (!s.on)
            continue;
        uint64_t t = cycles;
        uint32_t p = square_period(s);
        while (t >= s.timer) {
            t -= s.timer;
            s.timer = p;
            s.step = uint8_t((s.step + 1) & 7);
        }
        s.timer -= uint32_t(t);
    }
    ApuWave& w = a.wave;
    if (w.on) {
        uint64_t t = cycles;
        uint32_t p = wave_period(w);
        uint32_t n = w.two_banks ? 64 : 32;
        while (t >= w.timer) {
            t -= w.timer;
            w.timer = p;
            w.pos = uint8_t((w.pos + 1) % n);
        }
        w.timer -= uint32_t(t);
    }
    ApuNoise& z = a.noise;
    if (z.on && z.period) {
        uint64_t t = cycles;
        // mGBA's LFSR (src/gb/audio.c, read to learn; the psg cases): reset to 0 at a trigger, the
        // new bit the XNOR of bits 0 and 1, shifted in at bit 14 (and 6 in 7-bit mode); the output is
        // that new bit (bit 14)
        while (t >= z.timer) {
            t -= z.timer;
            z.timer = z.period;
            const uint16_t x = uint16_t((z.lfsr ^ (z.lfsr >> 1) ^ 1) & 1);
            const uint16_t coeff = z.width7 ? 0x4040 : 0x4000;
            z.lfsr = uint16_t(z.lfsr >> 1);
            z.lfsr = uint16_t(x ? (z.lfsr | coeff) : (z.lfsr & ~coeff));
        }
        z.timer -= uint32_t(t);
    }
}

void envelope_tick(uint8_t& on, uint8_t& vol, uint8_t dir, uint8_t period, uint8_t& count)
{
    if (!on || !period)
        return;
    if (--count)
        return;
    count = period;
    if (dir && vol < 15)
        vol++;
    else if (!dir && vol > 0)
        vol--;
}

void sequencer(Apu& a)
{
    const uint32_t step = a.seq_step;
    a.seq_step = (a.seq_step + 1) & 7;
    if (!(step & 1)) {   // length, 256 Hz
        for (ApuSquare& s : a.sq)
            if (s.len_on && s.len && !--s.len)
                s.on = 0;
        if (a.wave.len_on && a.wave.len && !--a.wave.len)
            a.wave.on = 0;
        if (a.noise.len_on && a.noise.len && !--a.noise.len)
            a.noise.on = 0;
    }
    if (step == 2 || step == 6) {   // sweep, 128 Hz
        ApuSquare& s = a.sq[0];
        if (s.on && s.sweep_count && !--s.sweep_count) {
            s.sweep_count = s.sweep_period ? s.sweep_period : 8;
            if (s.sweep_on && s.sweep_period) {
                uint32_t d = s.shadow >> s.sweep_shift;
                uint32_t f = s.sweep_neg ? s.shadow - d : s.shadow + d;
                if (f > 2047) {
                    s.on = 0;
                } else if (s.sweep_shift) {
                    s.shadow = uint16_t(f);
                    set_square_freq(s, uint16_t(f));
                    if (!s.sweep_neg && f + (f >> s.sweep_shift) > 2047)
                        s.on = 0;
                }
            }
        }
    }
    if (step == 7) {   // envelopes, 64 Hz
        for (ApuSquare& s : a.sq)
            envelope_tick(s.on, s.vol, s.env_dir, s.env_period, s.env_count);
        envelope_tick(a.noise.on, a.noise.vol, a.noise.env_dir, a.noise.env_period, a.noise.env_count);
    }
}

// ---- Direct Sound -----------------------------------------------------------------------------------
uint32_t fifo_size(const Apu& a, int f) { return a.fifo_n[f]; }

void fifo_push(Apu& a, int f, uint32_t word)
{
    if (a.fifo_n[f] >= 8) {   // full: the oldest word is overwritten, as the hardware's ring does
        a.fifo_r[f] = uint8_t((a.fifo_r[f] + 1) & 7);
        a.fifo_n[f]--;
    }
    a.fifo[f][(a.fifo_r[f] + a.fifo_n[f]) & 7] = word;
    a.fifo_n[f]++;
}

// a timer overflow for FIFO f: the next byte plays; a FIFO holding fewer than four words asks its DMA.
// The request is decided on the words before this overflow's pop, and its words land after the pop
// (measured against mGBA, the timer0_fifo cases in port/gba/native/tests/bios_test.cpp: deciding
// after the pop asked one overflow early; mGBA's GBAAudioSampleFIFO checks first and schedules the DMA)
void fifo_step(Apu& a, const ApuHost& h, int f)
{
    const bool ask = fifo_size(a, f) < 4;
    if (!a.cur_left[f] && a.fifo_n[f]) {
        a.cur_word[f] = a.fifo[f][a.fifo_r[f]];
        a.fifo_r[f] = uint8_t((a.fifo_r[f] + 1) & 7);
        a.fifo_n[f]--;
        a.cur_left[f] = 4;
    }
    if (a.cur_left[f]) {
        a.sample[f] = int8_t(a.cur_word[f] & 0xFF);
        a.cur_word[f] >>= 8;
        a.cur_left[f]--;
    }
    if (ask && h.fifo_dma) {
        uint32_t w[4];
        int n = h.fifo_dma(h.ctx, f, w);
        for (int i = 0; i < n; i++)
            fifo_push(a, f, w[i]);
    }
}

// ---- output -----------------------------------------------------------------------------------------
int psg_level(const Apu& a, int ch)
{
    switch (ch) {
    case 0:
    case 1: {
        const ApuSquare& s = a.sq[ch];
        return s.on ? kDuty[s.duty & 3][s.step] * s.vol : 0;
    }
    case 2: {
        const ApuWave& w = a.wave;
        if (!w.on || !w.dac)
            return 0;
        uint32_t idx = w.pos;
        uint32_t bank = w.two_banks ? ((w.bank + idx / 32) & 1) : w.bank;
        uint8_t b = w.ram[bank * 16 + (idx % 32) / 2];
        int v = (idx & 1) ? (b & 0xF) : (b >> 4);
        if (w.force75)
            return v * 3 / 4;
        static const int kShift[4] = {4, 0, 1, 2};
        return w.vol ? v >> kShift[w.vol & 3] : 0;
    }
    default:
        return a.noise.on ? ((a.noise.lfsr >> 14) & 1) * a.noise.vol : 0;
    }
}

bool psg_on(const Apu& a, int ch)
{
    switch (ch) {
    case 0:
    case 1: return a.sq[ch].on;
    case 2: return a.wave.on && a.wave.dac;
    default: return a.noise.on;
    }
}

int bias_clamp(int sample, uint32_t bias)
{
    sample += int(bias);
    if (sample >= 0x400)
        sample = 0x3FF;
    else if (sample < 0)
        sample = 0;
    return ((sample - int(bias)) * kMasterVolume * 3) >> 4;
}

void output_sample(Apu& a, const ApuHost& h)
{
    const uint16_t l = rd16(h, 0x80), cnth = rd16(h, 0x82), x = rd16(h, 0x84);
    const uint32_t bias = rd16(h, 0x88) & 0x3FE;
    int left = 0, right = 0;
    if (x & 0x80) {
        for (int ch = 0; ch < 4; ch++) {
            // a channel stopped (its length, a sweep overflow, its DAC off) holds its last level, as
            // mGBA's does (its channel's sample is only recomputed while it plays: the psg cases)
            int v;
            if (psg_on(a, ch))
                a.held[ch] = int8_t(v = psg_level(a, ch));
            else
                v = a.held[ch];
            if (l & (0x1000 << ch)) left += v;
            if (l & (0x100 << ch)) right += v;
        }
        left = (left << 3) * (1 + ((l >> 4) & 7));
        right = (right << 3) * (1 + (l & 7));
        int shift = 4 - (cnth & 3);
        left >>= shift;
        right >>= shift;
        for (int f = 0; f < 2; f++) {
            int v = (a.sample[f] << 2) >> (((cnth >> (2 + f)) & 1) ? 0 : 1);
            if (cnth & (0x200 << (4 * f))) left += v;
            if (cnth & (0x100 << (4 * f))) right += v;
        }
    }
    a.out[2 * a.out_n] = int16_t(bias_clamp(left, bias));
    a.out[2 * a.out_n + 1] = int16_t(bias_clamp(right, bias));
    if (++a.out_n == sizeof a.out / sizeof a.out[0] / 2)
        apu_flush(a, h);
}

uint32_t interval(const ApuHost& h) { return 0x200u >> (rd16(h, 0x88) >> 14); }

// the next overflow of timer n after the last one handled (0: the timer isn't counting)
uint64_t next_overflow(const Apu& a, const ApuHost& h, int n)
{
    uint64_t period, start;
    if (!h.timer || !h.timer(h.ctx, n, &period, &start) || !period)
        return 0;
    uint64_t last = a.tm_last[n];
    uint64_t k = last >= start ? (last - start) / period + 1 : 1;
    return start + k * period;
}

void trigger_square(ApuSquare& s, uint16_t cnth, uint16_t cntx, bool sweep, uint16_t cntl)
{
    s.on = (cnth & 0xF800) != 0;   // the DAC: initial volume or an increasing envelope
    s.vol = uint8_t(cnth >> 12);
    s.env_dir = uint8_t((cnth >> 11) & 1);
    s.env_period = uint8_t((cnth >> 8) & 7);
    s.env_count = s.env_period;
    s.duty = uint8_t((cnth >> 6) & 3);
    if (!s.len)
        s.len = 64;
    s.len_on = uint8_t((cntx >> 14) & 1);
    s.freq = uint16_t(cntx & 0x7FF);
    s.timer = (2048u - s.freq) * 16u;
    if (sweep) {
        s.sweep_shift = uint8_t(cntl & 7);
        s.sweep_neg = uint8_t((cntl >> 3) & 1);
        s.sweep_period = uint8_t((cntl >> 4) & 7);
        s.shadow = s.freq;
        s.sweep_count = s.sweep_period ? s.sweep_period : 8;
        s.sweep_on = s.sweep_period || s.sweep_shift;
        if (s.sweep_shift && !s.sweep_neg && s.freq + (s.freq >> s.sweep_shift) > 2047)
            s.on = 0;
    }
}

}  // namespace

void apu_reset(Apu& a, uint64_t cycle)
{
    std::memset(&a, 0, sizeof a);
    a.cycle = cycle;
    a.next_sample = cycle + 0x200;
    a.next_seq = cycle + kSeqCycles;
    a.tm_last[0] = a.tm_last[1] = cycle;
    a.noise.lfsr = 0;
}

void apu_run(Apu& a, const ApuHost& h, uint64_t cycle)
{
    for (;;) {
        const uint16_t cnth = rd16(h, 0x82);
        uint64_t t = a.next_sample;
        int ev = 0;
        if (a.next_seq < t) t = a.next_seq, ev = 1;
        uint64_t ov[2] = {0, 0};
        for (int n = 0; n < 2; n++) {
            bool used = (((cnth >> 10) & 1) == n && (cnth & 0x300)) || (((cnth >> 14) & 1) == n && (cnth & 0x3000));
            if (used) ov[n] = next_overflow(a, h, n);
            if (ov[n] && ov[n] <= t) t = ov[n], ev = 2 + n;   // a FIFO step at a sample's cycle is heard in it
        }
        if (t > cycle)
            break;
        advance(a, t - a.cycle);
        a.cycle = t;
        if (ev == 0) {
            output_sample(a, h);
            a.next_sample += interval(h);
        } else if (ev == 1) {
            sequencer(a);
            a.next_seq += kSeqCycles;
        } else {
            int n = ev - 2;
            a.tm_last[n] = t;
            // a FIFO plays (and asks its DMA) only sent to an output, with the master enable on (the
            // timer0_fifo cases against mGBA: src/gba/timer.c steps a FIFO only then)
            if (rd16(h, 0x84) & 0x80) {
                if (((cnth >> 10) & 1) == n && (cnth & 0x300)) fifo_step(a, h, 0);
                if (((cnth >> 14) & 1) == n && (cnth & 0x3000)) fifo_step(a, h, 1);
            }
        }
    }
    if (cycle > a.cycle) {
        advance(a, cycle - a.cycle);
        a.cycle = cycle;
    }
}

void apu_write(Apu& a, const ApuHost& h, uint32_t off, uint16_t v, uint16_t mask)
{
    if (!(mask & 0xFF00))
        v = uint16_t(v & 0x7FFF);   // the trigger bit is the high byte's: not written, not a trigger
    const bool lo = mask & 0x00FF;
    // a channel's 11-bit frequency from the bytes this store wrote: its low byte (NRx3) is write-only,
    // so the I/O array holds 0 there and a byte store to NRx4 brings that 0 (measured on the
    // minigame's PSG music: the BIOS's CgbSound stores NRx3 and NRx4 as bytes; 0x738 played as 0x700)
    // (the planted control of tools/port/m4a_tests.py psg_part: FFCC_GBA_PLANT_PSG=freq_byte takes the
    // frequency from the stored value as before the fix)
    static const bool plant_freq = [] {
        const char* p = std::getenv("FFCC_GBA_PLANT_PSG");
        return p && std::strstr(p, "freq_byte");
    }();
    auto freq = [&](uint16_t old) {
        if (plant_freq)
            return uint16_t(v & 0x7FF);
        return uint16_t((lo ? (v & 0x00FF) : (old & 0x00FF)) | ((mask & 0xFF00) ? (v & 0x0700) : (old & 0x0700)));
    };
    switch (off) {
    case 0x62: if (lo) a.sq[0].len = uint16_t(64 - (v & 0x3F)); a.sq[0].duty = uint8_t((v >> 6) & 3); break;
    case 0x68: if (lo) a.sq[1].len = uint16_t(64 - (v & 0x3F)); a.sq[1].duty = uint8_t((v >> 6) & 3); break;
    case 0x64:
    case 0x6C: {
        int k = off == 0x64 ? 0 : 1;
        ApuSquare& s = a.sq[k];
        set_square_freq(s, freq(s.freq));
        s.len_on = uint8_t((v >> 14) & 1);
        if (v & 0x8000)
            trigger_square(s, rd16(h, k ? 0x68 : 0x62), uint16_t((v & 0xF800) | s.freq), k == 0, rd16(h, 0x60));
        if (!(rd16(h, k ? 0x68 : 0x62) & 0xF800))
            s.on = 0;
        break;
    }
    case 0x70:
        a.wave.two_banks = uint8_t((v >> 5) & 1);
        a.wave.bank = uint8_t((v >> 6) & 1);
        a.wave.dac = uint8_t((v >> 7) & 1);
        if (!a.wave.dac) a.wave.on = 0;
        break;
    case 0x72:
        if (lo) a.wave.len = uint16_t(256 - (v & 0xFF));
        a.wave.vol = uint8_t((v >> 13) & 3);
        a.wave.force75 = uint8_t((v >> 15) & 1);
        break;
    case 0x74:
        a.wave.freq = freq(a.wave.freq);
        a.wave.len_on = uint8_t((v >> 14) & 1);
        if (v & 0x8000) {
            a.wave.on = a.wave.dac;
            if (!a.wave.len) a.wave.len = 256;
            a.wave.pos = 0;
            a.wave.timer = wave_period(a.wave) + 24;   // mGBA's start delay, 6 GB cycles (src/gb/audio.c NR34)
        }
        break;
    case 0x78: if (lo) a.noise.len = uint16_t(64 - (v & 0x3F)); break;
    case 0x7C: {
        ApuNoise& z = a.noise;
        uint32_t r = v & 7, s = (v >> 4) & 15;
        z.period = r ? 32u * r << (s + 1) : 16u << (s + 1);
        z.width7 = uint8_t((v >> 3) & 1);
        z.len_on = uint8_t((v >> 14) & 1);
        if (v & 0x8000) {
            uint16_t env = rd16(h, 0x78);
            z.on = (env & 0xF800) != 0;
            z.vol = uint8_t(env >> 12);
            z.env_dir = uint8_t((env >> 11) & 1);
            z.env_period = uint8_t((env >> 8) & 7);
            z.env_count = z.env_period;
            if (!z.len) z.len = 64;
            z.lfsr = 0;   // mGBA's (the LFSR above)
            z.timer = z.period;
        }
        if (!(rd16(h, 0x78) & 0xF800))
            z.on = 0;
        break;
    }
    case 0x82:
        for (int f = 0; f < 2; f++)
            if (v & (0x800 << (4 * f))) {
                a.fifo_n[f] = a.fifo_r[f] = 0;
            }
        break;
    case 0x84:
        if (!(v & 0x80)) {
            for (ApuSquare& s : a.sq) s.on = 0;
            a.wave.on = 0;
            a.noise.on = 0;
        } else if (!a.master_on) {
            a.seq_step = 0;   // turned on: the frame sequencer's next step is step 0 (mGBA: frame = 7, then + 1)
        }
        a.master_on = (v & 0x80) ? 1 : 0;
        break;
    case 0x88:
        apu_flush(a, h);   // the samples so far at the old rate
        // the output grid stays anchored at cycle 0 (mGBA's: its sample event every 1,024 cycles
        // from reset, the slots of each at the interval)
        a.next_sample = (a.cycle / interval(h) + 1) * interval(h);
        break;
    default:
        if (off >= 0x90 && off < 0xA0) {   // wave RAM: the bank not playing
            uint32_t b = (a.wave.bank ^ 1) * 16 + (off - 0x90);
            a.wave.ram[b] = uint8_t(v);
            a.wave.ram[b + 1] = uint8_t(v >> 8);
        }
        break;
    }
}

void apu_fifo_write(Apu& a, int fifo, uint32_t word) { fifo_push(a, fifo & 1, word); }

void apu_flush(Apu& a, const ApuHost& h)
{
    const uint32_t hz = 16777216u / interval(h);
    if (a.out_n && h.post)
        h.post(h.ctx, a.out, a.out_n, a.rate ? a.rate : hz);
    a.out_n = 0;
    a.rate = hz;
}

}  // namespace ffcc::gba::native
