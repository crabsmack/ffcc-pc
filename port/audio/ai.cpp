// port/audio/ai.cpp: the AI (audio interface) DMA on virtual time (audio.h has the design
// and the environment). The decomp's ai.c is register-level, so this is new port code with the
// SDK's API (Aurora's <dolphin/ai.h>, AIInitDMA taking a uintptr_t under TARGET_PC).
//
// Timing (measured from Dolphin 2609b's source, read only):
// the DSP's audio DMA moves one 32-byte block (8 stereo s16 samples) per tick of a free-running
// 4 kHz clock that starts at boot: block k happens at k x 10,116 timebase ticks (486 MHz x 3,372 /
// 13.5 MHz CPU cycles / 12; SystemTimers.cpp AudioDMACallback, DSP.cpp UpdateAudioDMA). Enabling
// the DMA latches the start address and the block count; the next blocks play it; when the count
// runs out, the registers are latched again (whatever AIInitDMA set last) and the DMA interrupt
// fires. Dolphin also raises one interrupt 200 CPU cycles (~17 ticks) after the enable
// (DSP.cpp AUDIO_DMA_CONTROL_LEN). One AX buffer, 0x280 bytes, is 20 blocks: an interrupt every
// 202,320 ticks.
//
// Here each of those interrupts is an OSAlarm at its virtual tick: it fires when virtual time
// reaches it (the idle loop or port_vtime_advance, port/sdk/os_alarm.cpp), in interrupt context, so
// the callback (AX's __AXOutAiCallback, and whatever chains after it) runs at the same emulated
// time on every run and a held frame holds it too. The audio itself is a by-product: at each latch
// the buffer is copied (the AX pattern never writes a buffer while it plays: it renders the one
// that just finished), and when its blocks have played they go to the dump and the output ring.
#include <dolphin/ai.h>
#include <dolphin/os.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../gba/audio.h"
#include "../options.h"
#include "../p5/audio_listener.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "../test_window.h"
#include "audio.h"

namespace {

constexpr int64_t kBlockTicks = 10116;   // one 4 kHz DMA block
constexpr int64_t kKickTicks = 17;       // the enable's interrupt, 200 CPU cycles later
constexpr u32 kBlockBytes = 32;
constexpr int kBlockFrames = 8;          // stereo frames per block
constexpr int kRate = 32028;             // the WAV header's integer rate (Dolphin writes the same)

// ---- registers and the running DMA ------------------------------------------------------------
AIDCallback s_callback = nullptr;
bool s_init = false;
uintptr_t s_src = 0;       // AIInitDMA: start address
u32 s_len = 0;             //            length in bytes
bool s_enabled = false;
// The AX frame phase on the block grid, measured: Dolphin 2609b's title and dungeon DSP dumps
// (K6) start sounding at sample 400,048, the first sample of block 50,007, and a voice's first
// output sample opens an AX buffer (the port's dump shows the same), so Dolphin's 20-block
// buffers begin on blocks == 7 (mod 20). FFCC_AI_PHASE=n overrides, -1 = the port's own enable.
int64_t s_phase = 7;

int64_t s_seg_first = 0;   // first block of the latched buffer
int64_t s_seg_end = 0;     // its last block: the DMA-end interrupt fires at s_seg_end x kBlockTicks
std::vector<s16> s_seg;    // the latched buffer, as the AI reads it (R, L per frame)
int64_t s_emitted = 0;     // blocks 1..s_emitted have gone to the dump/ring

OSAlarm s_end_alarm;
OSAlarm s_kick_alarm;

struct Counters {
    uint64_t interrupts = 0, latches = 0, blocks = 0, silent_blocks = 0;
    uint64_t addr_over_4g = 0;
} s_n;

int64_t now() { return port_vtime_since_boot(); }

// ---- the dump: Dolphin's DSP dump layout (WaveFile.cpp: s16 LE, L then R, 32,028 Hz) -----------
std::FILE* s_dump = nullptr;
uint64_t s_ao_dump_frames = 0;
// FFCC_AUDIO_DUMP_MAX_MB (default 256 = 35 min of audio): a run spinning in a livelock moves virtual
// time ~100x faster than real time (measured 13 GB in a 900 s timeout); past the cap the
// dump stops growing and the blocks it drops are counted (status audio_dump_capped_blocks)
uint64_t s_dump_max_frames = (256ull << 20) / 4;
uint64_t s_ao_dump_capped = 0;
bool s_env_read = false;
bool s_out_wanted = false;
// FFCC_AUDIO_MIX_DUMP: what goes to the device, the GBAs mixed in (port/gba/audio.h), same
// layout as the dump; written whether or not a device is open, so the mix is testable headless
std::FILE* s_mix_dump = nullptr;
uint64_t s_ao_mix_frames = 0;

void wav_header(std::FILE* f, uint64_t frames) {
    const u32 data = u32(frames * 4);
    unsigned char h[44];
    auto w32 = [&](int o, u32 v) { for (int i = 0; i < 4; ++i) h[o + i] = (unsigned char)(v >> (8 * i)); };
    auto w16 = [&](int o, u32 v) { h[o] = (unsigned char)v; h[o + 1] = (unsigned char)(v >> 8); };
    std::memcpy(h, "RIFF", 4); w32(4, 36 + data); std::memcpy(h + 8, "WAVEfmt ", 8);
    w32(16, 16); w16(20, 1); w16(22, 2); w32(24, kRate); w32(28, kRate * 4); w16(32, 4); w16(34, 16);
    std::memcpy(h + 36, "data", 4); w32(40, data);
    std::fseek(f, 0, SEEK_SET);
    std::fwrite(h, 1, sizeof h, f);
    std::fseek(f, 0, SEEK_END);
}

// ---- the output ring (SDL3 pulls it on its own thread; the game only pushes) -------------------
// Everything named s_ao_* belongs to the device and the dumps, not the game: a rollback never restores it
// (port/p6/state.cpp kSkip). Restored, the lock went back to a state the SDL thread was not in (a crash or a hang,
// 2026-12-25) and the ring's position went back over what had already played.
uint64_t s_ao_underrun = 0, s_ao_dropped = 0;
uint64_t s_ao_dry = 0;          // times the ring ran dry (port_audio_out_stats)
// The cushion: the ring is kept about this full, so a short wait (an online game waits a few ms for the
// others' inputs, again and again) is played over instead of heard as a gap. It starts at 40 ms, grows by 16 ms each time
// the ring still runs dry, up to 136, and shrinks again after a minute without. The device's rate holds the level, by 0.5 %
// at most; after a gap nothing plays until the cushion is back, faded in, as the gap was faded out.
constexpr size_t kCushionMin = kRate * 40 / 1000, kCushionMax = kRate * 136 / 1000, kCushionStep = kRate * 16 / 1000;
constexpr size_t kEdgeFrames = 96;   // 3 ms
size_t s_ao_cushion = kCushionMin;
bool s_ao_filling = true;       // nothing plays until the cushion is there
size_t s_ao_calm = 0;           // frames played since the ring last ran dry
double s_ao_level = 0;          // the ring's fill, smoothed
std::atomic<bool> s_ao_mute_req{false};   // (port_audio_set_muted)
int64_t s_ao_hi = 0;   // the last block that went out: a replay's blocks up to it are not sent again
std::mutex s_ao_ring_mx;
std::vector<s16> s_ring;          // L, R frames
size_t s_ao_ring_r = 0, s_ao_ring_n = 0;
constexpr size_t kRingFrames = 8192;   // 256 ms
SDL_AudioStream* s_stream = nullptr;
std::vector<s16> s_pull;

void SDLCALL pull(void*, SDL_AudioStream* stream, int additional, int) {
    if (additional <= 0) return;
    const size_t want = size_t(additional) / 4;
    s_pull.assign(want * 2, 0);
    size_t got = 0;
    double ratio = 1.0;
    {
        std::lock_guard<std::mutex> lk(s_ao_ring_mx);
        const size_t cushion = std::max(s_ao_cushion, want + kCushionStep);   // a device that takes more at a time
        bool fade_in = false;
        if (s_ao_filling && s_ao_ring_n >= cushion) {
            s_ao_filling = false;
            fade_in = true;
            s_ao_level = double(s_ao_ring_n);
        }
        if (!s_ao_filling) got = want < s_ao_ring_n ? want : s_ao_ring_n;
        for (size_t i = 0; i < got; ++i) {
            const size_t j = (s_ao_ring_r + i) % kRingFrames;
            s_pull[2 * i] = s_ring[2 * j];
            s_pull[2 * i + 1] = s_ring[2 * j + 1];
        }
        s_ao_ring_r = (s_ao_ring_r + got) % kRingFrames;
        s_ao_ring_n -= got;
        s_ao_underrun += want - got;   // silence: the device never waits for the game
        const size_t edge = std::min(got, kEdgeFrames);
        for (size_t i = 0; fade_in && i < edge; ++i)
            for (int c = 0; c < 2; ++c) s_pull[2 * i + c] = s16(int(s_pull[2 * i + c]) * int(i) / int(edge));
        if (!s_ao_filling && got < want) {
            for (size_t i = 0; i < edge; ++i)
                for (int c = 0; c < 2; ++c) {
                    s16& v = s_pull[2 * (got - 1 - i) + c];
                    v = s16(int(v) * int(i) / int(edge));
                }
            s_ao_filling = true;
            s_ao_calm = 0;
            if (!s_ao_mute_req.load(std::memory_order_relaxed)) {
                ++s_ao_dry;
                s_ao_cushion = std::min(s_ao_cushion + kCushionStep, kCushionMax);
            }
        } else if (!s_ao_filling) {
            s_ao_calm += got;
            if (s_ao_calm >= size_t(kRate) * 60 && s_ao_cushion > kCushionMin) {
                s_ao_cushion = std::max(s_ao_cushion - kCushionStep, kCushionMin);
                s_ao_calm = 0;
            }
            s_ao_level += (double(s_ao_ring_n) - s_ao_level) * 0.05;
            ratio = 1.0 + std::clamp((s_ao_level - double(cushion)) / double(cushion) * 0.01, -0.005, 0.005);
        }
    }
    SDL_SetAudioStreamFrequencyRatio(stream, float(ratio));
    SDL_PutAudioStreamData(stream, s_pull.data(), int(want * 4));
}

void ring_push(const s16* lr, size_t frames) {
    std::lock_guard<std::mutex> lk(s_ao_ring_mx);
    for (size_t i = 0; i < frames; ++i) {
        if (s_ao_ring_n == kRingFrames) {   // the game is ahead of the device: drop the oldest
            s_ao_ring_r = (s_ao_ring_r + 1) % kRingFrames;
            s_ao_ring_n--;
            s_ao_dropped++;
        }
        const size_t j = (s_ao_ring_r + s_ao_ring_n) % kRingFrames;
        s_ring[2 * j] = lr[2 * i];
        s_ring[2 * j + 1] = lr[2 * i + 1];
        s_ao_ring_n++;
    }
}

void open_output() {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        ffcc::status::set("audio_out_error", SDL_GetError());
        return;
    }
    SDL_AudioSpec spec{SDL_AUDIO_S16LE, 2, kRate};
    s_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, pull, nullptr);
    if (!s_stream) {
        ffcc::status::set("audio_out_error", SDL_GetError());
        return;
    }
    // A check's run plays silence, so test windows are never heard
    // on the machine they run on: the device, its stream and the ring run as in
    // play, only the stream's gain is 0, so what a check measures (the mix, its dumps, the device's pull) is unchanged.
    // FFCC_TEST_WINDOW (port/test_window.h) is set by every check (tools/repo.py), never by play.py or the package;
    // FFCC_TEST_AUDIO=on keeps a check audible (to listen to one).
    const char* ta = std::getenv("FFCC_TEST_AUDIO");
    if (ffcc::testwin::on() && !(ta && !std::strcmp(ta, "on"))) {
        SDL_SetAudioStreamGain(s_stream, 0.0f);
        ffcc::status::set("audio_out_gain", "0 (a check's run: FFCC_TEST_WINDOW)");
    } else if (const int v = std::atoi(ffcc::options::get("volume").c_str()); v < 100) {
        // the volume option: only what the device plays, squared so that 50 sounds about half as loud
        SDL_SetAudioStreamGain(s_stream, float(v * v) / 10000.0f);
        ffcc::status::set("audio_out_gain", std::to_string(v * v / 10000.0).c_str());
    }
    s_ring.assign(kRingFrames * 2, 0);
    SDL_ResumeAudioStreamDevice(s_stream);
}

void read_env() {
    if (s_env_read) return;
    s_env_read = true;
    if (const char* p = std::getenv("FFCC_AUDIO_DUMP"); p && *p) {
        if (const char* m = std::getenv("FFCC_AUDIO_DUMP_MAX_MB"); m && *m)
            s_dump_max_frames = (uint64_t(std::strtoull(m, nullptr, 10)) << 20) / 4;
        s_dump = std::fopen(p, "wb+");
        if (s_dump) wav_header(s_dump, 0);
        else ffcc::status::set("audio_dump_error", p);
    }
    if (const char* ph = std::getenv("FFCC_AI_PHASE"); ph && *ph) s_phase = std::atoi(ph);
    const char* out = std::getenv("FFCC_AUDIO_OUT");
    const char* headless = std::getenv("FFCC_HEADLESS");
    s_out_wanted = out ? std::strcmp(out, "0") != 0 : !(headless && !std::strcmp(headless, "1"));
    if (s_out_wanted) open_output();
    if (const char* p = std::getenv("FFCC_AUDIO_MIX_DUMP"); p && *p) {
        s_mix_dump = std::fopen(p, "wb+");
        if (s_mix_dump) wav_header(s_mix_dump, 0);
        else ffcc::status::set("audio_mix_dump_error", p);
    }
    if (s_stream || s_mix_dump) ffcc::gba::audio::enable_mix();
}

// ---- the fast-forward key's mute (audio.h port_audio_set_muted) -------------------------
constexpr int kRampFrames = 160;     // 5 ms at 32 kHz: the fade out of a mute and the fade in after it
bool s_ao_muted = false;                // as applied to the blocks
int s_ao_gain = kRampFrames;            // 0..kRampFrames: the envelope, per frame
uint64_t s_ao_frames = 0;           // frames that went through to_output (the mix dump's index)
uint64_t s_ao_ff_mutes = 0, s_ao_ff_muted_blocks = 0, s_ao_ff_cut_frames = 0;
std::string s_ao_ff_spans;

// the device's queue at a mute: its next kRampFrames frames faded out, the rest dropped
void ring_cut() {
    std::lock_guard<std::mutex> lk(s_ao_ring_mx);
    const size_t keep = s_ao_ring_n < size_t(kRampFrames) ? s_ao_ring_n : size_t(kRampFrames);
    for (size_t i = 0; i < keep; ++i) {
        const size_t j = (s_ao_ring_r + i) % kRingFrames;
        const int g = int(keep - i - 1);   // keep-1 .. 0
        s_ring[2 * j] = s16(int(s_ring[2 * j]) * g / int(keep));
        s_ring[2 * j + 1] = s16(int(s_ring[2 * j + 1]) * g / int(keep));
    }
    s_ao_ff_cut_frames += s_ao_ring_n - keep;
    s_ao_ring_n = keep;
}

void mute_check() {
    const bool want = s_ao_mute_req.load(std::memory_order_relaxed);
    if (want == s_ao_muted) return;
    s_ao_muted = want;
    char s[32];
    std::snprintf(s, sizeof s, "%s%llu", want ? (s_ao_ff_spans.empty() ? "" : ",") : "-", (unsigned long long)s_ao_frames);
    s_ao_ff_spans += s;
    if (want) {
        ++s_ao_ff_mutes;
        if (s_stream) ring_cut();
    }
}

// every block on its way out, the GBAs mixed in: live ones go to the device; the mix dump
// gets every block, block for block with the dump (which keeps the GameCube's own)
void to_output(const s16* lr, bool live) {
    mute_check();
    s_ao_frames += kBlockFrames;
    if (s_ao_muted) ++s_ao_ff_muted_blocks;
    if (!s_stream && !s_mix_dump) return;
    s16 out[kBlockFrames * 2];
    std::memcpy(out, lr, sizeof out);
    ffcc::gba::audio::mix(out, kBlockFrames);
    if (s_ao_muted || s_ao_gain < kRampFrames) {   // the envelope: down while muted, up after
        for (int i = 0; i < kBlockFrames; ++i) {
            s_ao_gain += s_ao_muted ? (s_ao_gain > 0 ? -1 : 0) : (s_ao_gain < kRampFrames ? 1 : 0);
            out[2 * i] = s16(int(out[2 * i]) * s_ao_gain / kRampFrames);
            out[2 * i + 1] = s16(int(out[2 * i + 1]) * s_ao_gain / kRampFrames);
        }
    }
    if (s_stream && live && !s_ao_muted) ring_push(out, kBlockFrames);
    if (s_mix_dump && s_ao_mix_frames + kBlockFrames <= s_dump_max_frames) {
        std::fwrite(out, sizeof out, 1, s_mix_dump);
        s_ao_mix_frames += kBlockFrames;
    }
}

// blocks [s_emitted + 1, upto] go out: the latched buffer where it covers them, else silence
void emit_upto(int64_t upto) {
    s16 lr[kBlockFrames * 2];
    for (int64_t b = s_emitted + 1; b <= upto; ++b) {
        const bool live = !s_seg.empty() && b >= s_seg_first && b <= s_seg_end;
        if (live) {
            const s16* p = &s_seg[size_t(b - s_seg_first) * kBlockFrames * 2];
            for (int i = 0; i < kBlockFrames; ++i) {   // the AI's R, L -> L, R
                lr[2 * i] = p[2 * i + 1];
                lr[2 * i + 1] = p[2 * i];
            }
            s_n.blocks++;
        } else {
            std::memset(lr, 0, sizeof lr);
            s_n.silent_blocks++;
        }
        // a rollback's replay reaches blocks that already went out; a step back of a second or more is another run
        if (b <= s_ao_hi && s_ao_hi - b < 4000) continue;
        s_ao_hi = b;
        // the presentation: the device (and the mix dump) get the local listener's re-weighted
        // version of the block when there is one; the dump keeps the simulated one
        s16 aud[kBlockFrames * 2];
        if (live && port_snd_pres_block(b - s_seg_first, aud)) to_output(aud, live);
        else to_output(lr, live);
        if (!s_dump) continue;
        if (s_ao_dump_frames + kBlockFrames > s_dump_max_frames) {
            s_ao_dump_capped++;
            continue;
        }
        std::fwrite(lr, sizeof lr, 1, s_dump);
        s_ao_dump_frames += kBlockFrames;
    }
    if (upto > s_emitted) s_emitted = upto;
}

// the DMA registers are latched: the next `blocks` blocks after `after` play the buffer
void latch(int64_t after) {
    u32 blocks = s_len / kBlockBytes;
    if (blocks == 0) blocks = 1;
    s_seg.resize(size_t(blocks) * kBlockFrames * 2);
    if (s_src) std::memcpy(s_seg.data(), reinterpret_cast<const void*>(s_src), size_t(blocks) * kBlockBytes);
    else std::fill(s_seg.begin(), s_seg.end(), s16(0));
    s_seg_first = after + 1;
    s_seg_end = after + blocks;
    s_n.latches++;
    port_snd_pres_latch(s_src, blocks);   // its audible version, if the DSP made one (port/p5, host heap)
}

int64_t s_cb_time = -1;   // the interrupt being delivered: its scheduled virtual time (port_ai_callback_time)

void run_callback() {
    s_n.interrupts++;
    if (s_callback) s_callback();
}

void on_kick(OSAlarm*, OSContext*) {
    s_cb_time = now();
    run_callback();
}

void arm_end();

void on_end(OSAlarm*, OSContext*) {
    if (!s_enabled) return;
    s_cb_time = s_seg_end * kBlockTicks;   // its slot, also when the sound replay delivers it early
    emit_upto(s_seg_end);   // the buffer has played
    latch(s_seg_end);       // and the DMA reloads the registers: AIInitDMA's latest
    arm_end();
    run_callback();
}

void arm_end() {
    OSTime epoch = port_virtual_ticks() - port_vtime_since_boot();
    OSSetAbsAlarm(&s_end_alarm, epoch + s_seg_end * kBlockTicks, on_end);
}

}  // namespace

extern "C" {

void AIInit(u8* stack) {
    (void)stack;   // the SDK's callback stack: callbacks run on the interrupted fiber here
    read_env();
    if (s_init) return;
    s_callback = nullptr;
    OSCreateAlarm(&s_end_alarm);
    OSCreateAlarm(&s_kick_alarm);
    s_init = true;
}

void AIReset(void) { s_init = false; }

BOOL AICheckInit(void) { return s_init; }

AIDCallback AIRegisterDMACallback(AIDCallback callback) {
    BOOL e = OSDisableInterrupts();
    AIDCallback old = s_callback;
    s_callback = callback;
    OSRestoreInterrupts(e);
    return old;
}

void AIInitDMA(uintptr_t start_addr, u32 length) {
    BOOL e = OSDisableInterrupts();
    s_src = start_addr;
    s_len = length;
    OSRestoreInterrupts(e);
}

void AIStartDMA(void) {
    read_env();
    if (s_enabled) return;   // already running: the registers wait for the next latch
    s_enabled = true;
    const int64_t t = now();
    // the enable as Dolphin's boot reaches it: its AX buffers begin on blocks == s_phase (mod the
    // buffer's blocks); the port's boot takes no virtual time, so its enable is moved to the
    // block before the next such start (the blocks in between are silent, as Dolphin's are)
    int64_t after = t / kBlockTicks;
    const int64_t blocks = s_len / kBlockBytes;
    if (s_phase >= 0 && blocks > 0)
        while ((after + 1) % blocks != s_phase % blocks) after++;
    emit_upto(after);   // silence up to here
    latch(after);
    if (s_n.latches == 1) {
        ffcc::status::set("audio_dma_enable_tick", (long long)t);
        ffcc::status::set("audio_dma_first_block", (long long)(after + 1));
    }
    arm_end();
    OSTime epoch = port_virtual_ticks() - port_vtime_since_boot();
    const int64_t te = after > t / kBlockTicks ? after * kBlockTicks : t;
    OSSetAbsAlarm(&s_kick_alarm, epoch + te + kKickTicks, on_kick);
}

void AIStopDMA(void) {
    if (!s_enabled) return;
    s_enabled = false;
    OSCancelAlarm(&s_end_alarm);
    OSCancelAlarm(&s_kick_alarm);
    emit_upto(now() / kBlockTicks);   // what played until now
    s_seg.clear();
}

BOOL AIGetDMAEnableFlag(void) { return s_enabled; }

int64_t port_ai_next_interrupt(void) {
    if (!s_enabled) return -1;
    const int64_t end = s_seg_end * kBlockTicks;   // arm_end's alarm
    const int64_t t = now();
    return end >= t ? end : -1;
}

int64_t port_ai_callback_time(void) { return s_cb_time; }

int port_ai_deliver_next(void) {
    if (!s_enabled) return 0;
    return port_alarm_fire_early(&s_end_alarm);
}

u32 AIGetDMAStartAddr(void) {
    // THPSimple's OSPhysicalToCached(AIGetDMAStartAddr()) round trip: the AX buffers are statics
    // of the image (based at 0x84000000), so they fit; anything else is counted
    if (s_src > 0xFFFFFFFFu) s_n.addr_over_4g++;
    return u32(s_src);
}

u32 AIGetDMALength(void) { return s_len; }

u32 AIGetDMABytesLeft(void) {
    if (!s_enabled) return 0;
    const int64_t played = now() / kBlockTicks;
    const int64_t left = s_seg_end - played;
    return left > 0 ? u32(left) * kBlockBytes : 0;
}

const port_ax_knobs* port_ax_knobs_get(void) {
    static port_ax_knobs k{-1, -1, 0, 1.0, 0, 0};
    static bool read = false;
    if (!read) {
        read = true;
        if (const char* v = std::getenv("FFCC_AX_MUTE_VOICE"); v && *v) k.mute_voice = std::atoi(v);
        if (const char* v = std::getenv("FFCC_AX_DETUNE_VOICE"); v && *v) k.detune_voice = std::atoi(v);
        if (const char* v = std::getenv("FFCC_AX_DETUNE_CENTS"); v && *v && std::atof(v) != 0.0) {
            k.detune = std::pow(2.0, std::atof(v) / 1200.0);
            k.detune_on = 1;
        }
        if (const char* v = std::getenv("FFCC_AX_NO_AUX"); v && !std::strcmp(v, "1")) k.no_aux = 1;
        if (const char* v = std::getenv("FFCC_AX_LOG_KEYON"); v && !std::strcmp(v, "1")) k.log_keyon = 1;
        if (k.mute_voice >= 0) ffcc::status::set("audio_knob_mute_voice", (long long)k.mute_voice);
        if (k.detune_on) ffcc::status::set("audio_knob_detune_cents", std::getenv("FFCC_AX_DETUNE_CENTS"));
        if (k.no_aux) ffcc::status::set("audio_knob_no_aux", 1LL);
    }
    return &k;
}

void port_ax_log_keyon(uint64_t frame, int pb, unsigned type, uint32_t addr, uint32_t ratio) {
    const double field = double(now()) / 675675.0;
    OSReport("[ax] keyon frame %llu field %.2f pb %d type %u addr 0x%08x ratio 0x%05x\n", (unsigned long long)frame, field,
             pb, type, addr, ratio);
}

// OSResetSystem's __OSStopAudioSystem, then the reboot: the DMA stops (what played so far goes to
// the dump, which keeps running), and the AI's SDK state is VIInit's again (the game's AIInit and
// AXInit re-register the callback after the reboot).
void port_audio_reboot(void) {
    AIStopDMA();
    s_callback = nullptr;
    s_src = 0;
    s_len = 0;
    s_init = false;
}

void port_audio_set_muted(int on) { s_ao_mute_req.store(on != 0, std::memory_order_relaxed); }

port_audio_out_stats port_audio_out_stats_get(void) {
    std::lock_guard<std::mutex> lk(s_ao_ring_mx);
    return {s_stream ? 1 : 0, s_ao_dry, s_ao_dropped};
}

void port_audio_finish(void) {
    static bool done = false;
    if (done) return;
    done = true;
    emit_upto(now() / kBlockTicks);
    if (s_dump) {
        wav_header(s_dump, s_ao_dump_frames);
        std::fclose(s_dump);
        s_dump = nullptr;
    }
    if (s_mix_dump) {
        wav_header(s_mix_dump, s_ao_mix_frames);
        std::fclose(s_mix_dump);
        s_mix_dump = nullptr;
        ffcc::status::set("audio_mix_dump_samples", (long long)s_ao_mix_frames);
    }
    ffcc::gba::audio::finish();
    port_snd_pres_finish();   // the per-seat listener's counters (port/p5/audio_listener.h)
    const port_dsp_stats d = port_dsp_stats_get();
    ffcc::status::set("audio_dma_interrupts", (long long)s_n.interrupts);
    ffcc::status::set("audio_blocks", (long long)s_n.blocks);
    ffcc::status::set("audio_silent_blocks", (long long)s_n.silent_blocks);
    ffcc::status::set("audio_dump_samples", (long long)s_ao_dump_frames);
    ffcc::status::set("audio_dump_capped_blocks", (long long)s_ao_dump_capped);
    ffcc::status::set("audio_ax_frames", (long long)d.frames);
    ffcc::status::set("audio_voice_frames", (long long)d.voice_frames);
    ffcc::status::set("audio_voices_ended", (long long)d.voices_ended);
    ffcc::status::set("audio_loops", (long long)d.loops);
    ffcc::status::set("audio_unsupported", (long long)d.unsupported);
    ffcc::status::set("audio_compressor_frames", (long long)d.compressor_frames);
    ffcc::status::set("audio_clipped_samples", (long long)d.clipped_samples);
    ffcc::status::set("audio_addr_over_4g", (long long)s_n.addr_over_4g);
    ffcc::status::set("audio_out", (long long)(s_stream ? 1 : 0));
    if (s_ao_ff_mutes) {   // (port_audio_set_muted)
        ffcc::status::set("audio_ff_mutes", (long long)s_ao_ff_mutes);
        ffcc::status::set("audio_ff_muted_blocks", (long long)s_ao_ff_muted_blocks);
        ffcc::status::set("audio_ff_cut_frames", (long long)s_ao_ff_cut_frames);
        ffcc::status::set("audio_ff_spans", s_ao_ff_spans.c_str());
    }
    {
        std::lock_guard<std::mutex> lk(s_ao_ring_mx);
        ffcc::status::set("audio_ring_underrun_frames", (long long)s_ao_underrun);
        ffcc::status::set("audio_ring_dropped_frames", (long long)s_ao_dropped);
        ffcc::status::set("audio_ring_dry", (long long)s_ao_dry);
        ffcc::status::set("audio_ring_cushion_ms", (long long)(s_ao_cushion * 1000 / kRate));
    }
}

}  // extern "C"
