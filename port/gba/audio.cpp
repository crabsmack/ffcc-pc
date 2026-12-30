// port/gba/audio.cpp: GBA sound, the capture and the play mix (audio.h has the design).
#include "audio.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../status.h"
#include "core.h"

namespace ffcc::gba::audio {
namespace {

constexpr double kOutHz = 108000000.0 / 3372.0;   // the AI's rate (port/audio/ai.cpp)
constexpr double kFieldHz = 59.94;
constexpr int kPrimeFields = 2, kMaxFields = 8;

struct Capture {
    std::FILE* pcm = nullptr;
    std::FILE* idx = nullptr;
    std::FILE* m4a = nullptr;
    std::FILE* m4s = nullptr;
    std::FILE* m4m = nullptr;   // any other program's engine (the minigame's): audio.h gbaP.m4m
    bool tried = false;
    uint64_t frames = 0;   // sample frames written (the index's "before")
};

struct Chan {
    Capture cap;
    // counters (status gba_audio_pN_*)
    uint64_t frames = 0, nonzero = 0, reads = 0, m4a_frames = 0;
    int32_t peak = 0;
    uint32_t hz = 32768;
    // the mix FIFO (stereo frames at hz), its read phase in input frames
    std::vector<int16_t> fifo;
    double pos = 0;
    bool primed = false;
    uint64_t underruns = 0, dropped = 0, mixed = 0;
};

Chan g_ch[kChans];
std::string g_dir;
bool g_env = false;
bool g_mix = false;        // enable_mix() called and volume > 0
int g_volume = 50;         // percent
unsigned g_mute = 0;       // bit p: player p+1 muted
int g_core_volume = -1;
uint32_t (*g_load_frames)(int chan) = nullptr;   // set_load_frames (the backend's; none: 0)

void read_env() {
    if (g_env) return;
    g_env = true;
    if (const char* d = std::getenv("FFCC_TRACE_GBA_AUDIO"); d && *d) g_dir = d;
    if (const char* v = std::getenv("FFCC_GBA_VOLUME"); v && *v) {
        g_volume = std::atoi(v);
        if (g_volume < 0) g_volume = 0;
        if (g_volume > 200) g_volume = 200;
    }
    if (const char* m = std::getenv("FFCC_GBA_MUTE"); m && *m) {
        for (const char* p = m; *p; ++p)
            if (*p >= '1' && *p <= '4') g_mute |= 1u << (*p - '1');
    }
    if (const char* c = std::getenv("FFCC_GBA_CORE_VOLUME"); c && *c) {
        g_core_volume = std::atoi(c);
        if (g_core_volume < 0) g_core_volume = 0;
        if (g_core_volume > 256) g_core_volume = 256;
    }
}

Capture* cap(int chan) {
    read_env();
    if (chan < 0 || chan >= kChans || g_dir.empty()) return nullptr;
    Capture& c = g_ch[chan].cap;
    if (!c.tried) {
        c.tried = true;
        const std::string base = g_dir + "/gba" + std::to_string(chan + 1);
        c.pcm = std::fopen((base + ".pcm").c_str(), "wb");
        c.idx = std::fopen((base + ".idx").c_str(), "wb");
        c.m4a = std::fopen((base + ".m4a").c_str(), "wb");
        c.m4s = std::fopen((base + ".m4s").c_str(), "wb");
        c.m4m = std::fopen((base + ".m4m").c_str(), "wb");
        if (!c.pcm || !c.idx || !c.m4a || !c.m4s || !c.m4m) ffcc::status::set("gba_audio_capture_error", base.c_str());
    }
    return c.pcm && c.idx ? &c : nullptr;
}

void put_le(uint8_t* b, uint64_t v, int n) {
    for (int i = 0; i < n; ++i) b[i] = uint8_t(v >> (8 * i));
}

void record(Capture& c, uint32_t frame, uint32_t count, const int16_t* lr) {
    if (lr) {   // s16 LE whatever the host (the oracle writes host order on x86: the same bytes)
        std::vector<uint8_t> b(size_t(count) * 4);
        for (size_t i = 0; i < size_t(count) * 2; ++i) put_le(&b[2 * i], uint16_t(lr[i]), 2);
        std::fwrite(b.data(), 1, b.size(), c.pcm);
    }
    uint8_t rec[16];
    put_le(rec, frame, 4);
    put_le(rec + 4, count, 4);
    put_le(rec + 8, c.frames, 8);
    std::fwrite(rec, 1, sizeof rec, c.idx);
    if (lr) c.frames += count;
}

size_t fifo_frames(const Chan& c) { return c.fifo.size() / 2; }

}  // namespace

void post(int chan, uint32_t gba_frame, const int16_t* lr, size_t frames) {
    read_env();
    if (chan < 0 || chan >= kChans || !lr || frames == 0) return;
    Chan& c = g_ch[chan];
    c.reads++;
    c.frames += frames;
    for (size_t i = 0; i < frames; ++i) {
        const int32_t l = lr[2 * i], r = lr[2 * i + 1];
        if (l | r) c.nonzero++;
        const int32_t a = l < 0 ? -l : l, b = r < 0 ? -r : r;
        if (a > c.peak) c.peak = a;
        if (b > c.peak) c.peak = b;
    }
    if (Capture* k = cap(chan)) record(*k, gba_frame, uint32_t(frames), lr);
    if (!g_mix || (g_mute >> chan & 1)) return;
    c.fifo.insert(c.fifo.end(), lr, lr + frames * 2);
    const size_t cap_frames = size_t(c.hz * kMaxFields / kFieldHz);
    if (fifo_frames(c) > cap_frames) {   // the game ran ahead of the device's pull: drop the oldest
        const size_t drop = fifo_frames(c) - size_t(c.hz * kPrimeFields / kFieldHz);
        c.fifo.erase(c.fifo.begin(), c.fifo.begin() + std::ptrdiff_t(drop * 2));
        c.dropped += drop;
        c.pos = 0;
    }
}

void rate(int chan, uint32_t hz) {
    read_env();
    if (chan < 0 || chan >= kChans || hz == 0) return;
    g_ch[chan].hz = hz;
    if (Capture* k = cap(chan)) record(*k, 0xFFFFFFFFu, hz, nullptr);
}

void set_load_frames(uint32_t (*fn)(int chan)) { g_load_frames = fn; }

uint32_t stream_rate(int chan) {
    return chan >= 0 && chan < kChans ? g_ch[chan].hz : 32768;
}

bool m4a_wanted() {
    read_env();
    return !g_dir.empty();
}

void m4a(int chan, uint32_t gba_frame, uint32_t pcm_crc, uint32_t sound_info) {
    Capture* k = cap(chan);
    if (!k || !k->m4a) return;
    uint8_t rec[12];
    put_le(rec, gba_frame, 4);
    put_le(rec + 4, pcm_crc, 4);
    put_le(rec + 8, sound_info, 4);
    std::fwrite(rec, 1, sizeof rec, k->m4a);
    g_ch[chan].m4a_frames++;
}

void m4a_frame(int chan, uint32_t gba_frame, bool native, uint32_t client_si) {
    Capture* k = cap(chan);
    if (!k || !k->m4a) return;
    constexpr uint32_t kSoundInfoPtr = 0x03007FF0, kIdent = 0x68736D53, kPcmBuffer = 0x350, kPcmBytes = 1584 * 2;
    const uint32_t si = read32(chan, kSoundInfoPtr);
    const bool ram = (si >> 24 == 0x02 && (si & 0xFFFFFF) + kPcmBuffer + kPcmBytes <= 0x40000) ||
                     (si >> 24 == 0x03 && (si & 0xFFFFFF) + kPcmBuffer + kPcmBytes <= 0x8000) ||
                     (native && si >= 0x10000000u && si < 0x10040000u);   // the native host region
    if (!ram || read32(chan, si) != kIdent) return;
    uint8_t pcm[kPcmBytes];
    for (uint32_t i = 0; i < kPcmBytes; ++i) pcm[i] = read8(chan, si + kPcmBuffer + i);
    uint32_t crc = 0xFFFFFFFFu;   // CRC-32 (zlib's), as core.cpp's doCrc32
    for (uint8_t b : pcm) {
        crc ^= b;
        for (int j = 0; j < 8; ++j) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    m4a(chan, gba_frame, ~crc, si);
    const bool client = si == client_si;
    std::FILE* out = client ? k->m4s : k->m4m;
    if (!out) return;
    std::vector<uint8_t> rec(8);
    put_le(rec.data(), gba_frame, 4);
    put_le(rec.data() + 4, si, 4);
    if (client) {
        for (const M4aRegion& r : kM4aRegions)
            for (uint32_t i = 0; i < r.size; ++i) rec.push_back(read8(chan, r.addr + i));
    } else {
        // another program's engine (the minigame's, any of its images, either backend): its regions
        // from its own pointers (audio.h gbaP.m4m), so no per-image address table is needed
        auto bytes = [&](uint32_t a, uint32_t n) { for (uint32_t i = 0; i < n; ++i) rec.push_back(read8(chan, a + i)); };
        std::vector<uint32_t> players;
        for (uint32_t p = read32(chan, si + 0x24); p && players.size() < kM4mMaxPlayers; p = read32(chan, p + 0x3C)) {
            if (std::find(players.begin(), players.end(), p) != players.end()) break;
            players.push_back(p);
        }
        uint32_t tracks = 0;
        for (uint32_t p : players) tracks += read8(chan, p + 0x08);
        uint8_t hdr[12];
        put_le(hdr, g_load_frames ? g_load_frames(chan) : 0, 4);
        put_le(hdr + 4, players.size(), 4);
        put_le(hdr + 8, tracks, 4);
        rec.insert(rec.end(), hdr, hdr + 12);
        bytes(si, 0x350);
        bytes(read32(chan, si + 0x1C), 0x100);
        for (uint32_t p : players) bytes(p, 0x40);
        for (uint32_t p : players) bytes(read32(chan, p + 0x2C), uint32_t(read8(chan, p + 0x08)) * 0x50);
        bytes(players.empty() ? 0 : read32(chan, players[0] + 0x18), 0x10);
    }
    // the block of the PCM buffer this frame's SoundDriverMain mixed (its offset from pcmDmaCounter,
    // which m4aSoundVSync has not yet stepped at the frame end): u32 offset, then kM4aBlock bytes of
    // each half (the L/FIFO A half, the R/FIFO B half), zero past pcmSamplesPerVBlank
    const uint32_t cnt = read8(chan, si + 4), period = read8(chan, si + 0x0B);
    const uint32_t spv = read32(chan, si + 0x10);
    const uint32_t off = cnt > 1 ? (period - (cnt - 1)) * spv : 0;
    uint8_t o4[4];
    put_le(o4, off, 4);
    rec.insert(rec.end(), o4, o4 + 4);
    for (uint32_t half : {0u, 1584u})
        for (uint32_t i = 0; i < kM4aBlock; ++i)
            rec.push_back(i < spv && off + i < 1584 ? pcm[half + off + i] : 0);
    if (!client) {   // the record's length first (its layout varies with the players and tracks)
        uint8_t len[4];
        put_le(len, rec.size() + 4, 4);
        rec.insert(rec.begin(), len, len + 4);
    }
    std::fwrite(rec.data(), 1, rec.size(), out);
}

int core_volume() {
    read_env();
    return g_core_volume;
}

void enable_mix() {
    read_env();
    g_mix = g_volume > 0 && g_mute != 0xF;
}

void mix(int16_t* lr, size_t frames) {
    if (!g_mix) return;
    const double gain = g_volume / 100.0;
    for (int ch = 0; ch < kChans; ++ch) {
        Chan& c = g_ch[ch];
        if (c.fifo.empty() || (g_mute >> ch & 1)) continue;
        if (!c.primed) {
            if (fifo_frames(c) < size_t(c.hz * kPrimeFields / kFieldHz)) continue;
            c.primed = true;
            c.pos = 0;
        }
        const double step = c.hz / kOutHz;
        const size_t n = fifo_frames(c);
        size_t i = 0;
        for (; i < frames; ++i) {
            const size_t k = size_t(c.pos);
            if (k + 1 >= n) break;
            const double f = c.pos - double(k);
            for (int s = 0; s < 2; ++s) {
                const double a = c.fifo[2 * k + s], b = c.fifo[2 * (k + 1) + s];
                const double v = lr[2 * i + s] + (a + (b - a) * f) * gain;
                lr[2 * i + s] = int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            c.pos += step;
        }
        c.mixed += i;
        if (i < frames) {   // the FIFO ran dry: silence until it has primed again
            c.underruns++;
            c.primed = false;
        }
        const size_t used = size_t(c.pos);
        if (used) {
            const size_t u = used < n ? used : n;
            c.fifo.erase(c.fifo.begin(), c.fifo.begin() + std::ptrdiff_t(u * 2));
            c.pos -= double(u);
        }
    }
}

void finish() {
    static bool done = false;
    if (done) return;
    done = true;
    read_env();
    bool any = false;
    for (int ch = 0; ch < kChans; ++ch) {
        Chan& c = g_ch[ch];
        if (c.cap.pcm) std::fclose(c.cap.pcm);
        if (c.cap.idx) std::fclose(c.cap.idx);
        if (c.cap.m4a) std::fclose(c.cap.m4a);
        if (c.cap.m4s) std::fclose(c.cap.m4s);
        if (c.cap.m4m) std::fclose(c.cap.m4m);
        c.cap.pcm = c.cap.idx = c.cap.m4a = c.cap.m4s = c.cap.m4m = nullptr;
        if (!c.reads && !exists(ch)) continue;
        any = true;
        char key[64];
        auto put = [&](const char* name, long long v) {
            std::snprintf(key, sizeof key, "gba_audio_p%d_%s", ch + 1, name);
            ffcc::status::set(key, v);
        };
        put("frames", (long long)c.frames);
        put("nonzero", (long long)c.nonzero);
        put("peak", (long long)c.peak);
        put("rate", (long long)c.hz);
        put("reads", (long long)c.reads);
        put("m4a_frames", (long long)c.m4a_frames);
        if (g_mix) {
            put("mixed", (long long)c.mixed);
            put("underruns", (long long)c.underruns);
            put("dropped", (long long)c.dropped);
        }
    }
    if (any) {
        ffcc::status::set("gba_audio_volume", (long long)g_volume);
        ffcc::status::set("gba_audio_mute", (long long)g_mute);
        ffcc::status::set("gba_audio_mix", (long long)(g_mix ? 1 : 0));
        ffcc::status::set("gba_audio_core_volume", (long long)g_core_volume);
        ffcc::status::set("gba_audio_capture", (long long)(g_dir.empty() ? 0 : 1));
    }
}

}  // namespace ffcc::gba::audio
