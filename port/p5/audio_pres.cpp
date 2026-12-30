// port/p5/audio_pres.cpp: the per-peer listener's presentation side (port/p5/audio_listener.h): the
// audible frames keyed by the AX output buffer they belong to, handed to the AI when it plays that
// buffer. Port flags, in the skeleton too; the gains come from audio_listener.cpp (the game's flags)
// through a registered function. Everything lives on the host heap: P6 digests the port's statics by
// owner (port/p5 is skipped, but the rule is the), and these differ between peers.
#include "audio_listener.h"
#include "camera_shared.h"

#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "../status.h"

namespace {

struct Entry {
    uintptr_t addr = 0;
    bool valid = false;
    int16_t audible[2 * kPortSndFrame];
};

struct State {
    PortSndGainsFn fn = nullptr;
    void (*publishSim)(void) = nullptr;
    PortSndPres pres{};
    Entry entries[8];         // the AX output buffers (the SDK has 3), by address
    Entry* current = nullptr; // the frame being rendered
    int16_t seg[2 * kPortSndFrame];
    uint32_t segBlocks = 0;   // the latched buffer's audible version (0: none)
    PortSndPresStats stats{};
    PortSndPresStats published{};
};

State& st() {
    static State* s = new State{};
    return *s;
}

// the voice census (audio_listener.h): host heap, published whole at the run's end
struct Census {
    void (*fn)(void) = nullptr;
    long long frames = 0, sumBusy = 0, full = 0, ge48 = 0, ge56 = 0;
    int peakBusy = 0, peakPlaying = 0, peakSe = 0, peak3d = 0;
    long long peakFrame = -1;
};
Census& cs() {
    static Census* c = new Census{};
    return *c;
}

void census_publish() {
    Census& c = cs();
    if (!c.frames) return;
    const int pool = port_snd_voice_pool();
    ffcc::status::set("snd_voices_pool", (long long)pool);
    ffcc::status::set("snd_voices_frames", c.frames);
    ffcc::status::set("snd_voices_peak_busy", (long long)c.peakBusy);
    ffcc::status::set("snd_voices_peak_frame", c.peakFrame);
    ffcc::status::set("snd_voices_peak_playing", (long long)c.peakPlaying);
    ffcc::status::set("snd_voices_peak_se", (long long)c.peakSe);
    ffcc::status::set("snd_voices_peak_se3d", (long long)c.peak3d);
    ffcc::status::set("snd_voices_mean_busy_x100", c.sumBusy * 100 / c.frames);
    ffcc::status::set("snd_voices_min_free", (long long)(pool - c.peakBusy));
    ffcc::status::set("snd_voices_frames_full", c.full);
    ffcc::status::set("snd_voices_frames_ge48", c.ge48);
    ffcc::status::set("snd_voices_frames_ge56", c.ge56);
}

Entry* entry_for(uintptr_t addr, bool create) {
    State& s = st();
    for (Entry& e : s.entries)
        if (e.addr == addr) return &e;
    if (!create) return nullptr;
    for (Entry& e : s.entries)
        if (e.addr == 0) {
            e.addr = addr;
            return &e;
        }
    return &s.entries[0];   // more buffers than the SDK has: reuse (counted nowhere: never measured)
}

void publish() {
    State& s = st();
    PortSndPresStats& a = s.stats;
    PortSndPresStats& b = s.published;
    struct {
        const char* name;
        long long now, *prev;
    } rows[] = {{"frames", a.frames, &b.frames}, {"frames_on", a.framesOn, &b.framesOn},
                {"voice_frames", a.voiceFrames, &b.voiceFrames}, {"unity", a.unity, &b.unity},
                {"silent_sim", a.silentSim, &b.silentSim}, {"no_level", a.noLevel, &b.noLevel},
                {"not_stereo", a.notStereo, &b.notStereo}, {"mismatch_s", a.mismatchS, &b.mismatchS}};
    for (auto& r : rows) {
        if (r.now != *r.prev) ffcc::status::count("snd_pres", r.name, r.now - *r.prev);
        *r.prev = r.now;
    }
    // energies as integers (x1e-3 of s16^2 sums), set whole each time
    static const char* const en[3][2] = {{"snd_pres_sim_energy_l", "snd_pres_sim_energy_r"},
                                         {"snd_pres_delta_energy_l", "snd_pres_delta_energy_r"},
                                         {"snd_pres_aud_energy_l", "snd_pres_aud_energy_r"}};
    const double* src[3] = {a.simEnergy, a.deltaEnergy, a.audEnergy};
    for (int k = 0; k < 3; ++k)
        for (int c = 0; c < 2; ++c) ffcc::status::set(en[k][c], static_cast<long long>(src[k][c] / 1000.0));
}

}  // namespace

extern "C" {

int port_snd_plant(void) {
    static const int p = [] {
        const char* v = std::getenv("FFCC_SND_PLANT");
        if (!v || !*v) return 0;
        ffcc::status::set("snd_plant", v);
        if (!std::strcmp(v, "leak")) return 1;
        if (!std::strcmp(v, "no_reweight")) return 2;
        if (!std::strcmp(v, "s_rule")) return 3;
        if (!std::strcmp(v, "seats4")) return 4;   // the rule over seats 0-3 only
        return 0;
    }();
    return p;
}

void port_snd_pres_register(PortSndGainsFn fn, void (*publishSim)(void)) {
    st().fn = fn;
    st().publishSim = publishSim;
}

int port_snd_voice_pool(void) {
    static const int p = [] {
        const char* v = std::getenv("FFCC_SND_VOICES");
        const int n = v && *v ? std::atoi(v) : 0;
        return n > 0 ? n : 0;
    }();
    return p;
}

void port_snd_census_register(void (*fn)(void)) { cs().fn = fn; }

void port_snd_voice_note(int busy, int playing, int se, int se3d) {
    Census& c = cs();
    const int pool = port_snd_voice_pool();
    if (busy > c.peakBusy) c.peakBusy = busy, c.peakFrame = c.frames;
    if (playing > c.peakPlaying) c.peakPlaying = playing;
    if (se > c.peakSe) c.peakSe = se;
    if (se3d > c.peak3d) c.peak3d = se3d;
    c.sumBusy += busy;
    c.full += busy >= pool;
    c.ge48 += busy >= 48;
    c.ge56 += busy >= 56;
    ++c.frames;
}

void port_snd_pres_finish(void) {
    census_publish();
    State& s = st();
    if (!s.fn || port_cam_cfg_mode() == 0) return;
    publish();
    if (s.publishSim) s.publishSim();
}

PortSndPresStats* port_snd_pres_stats(void) { return &st().stats; }

PortSndPres* port_snd_pres_begin(uintptr_t out) {
    State& s = st();
    if (cs().fn && port_snd_voice_pool() > 0) cs().fn();   // the census, whatever the camera options
    if (!s.fn || port_cam_cfg_mode() == 0) return nullptr;   // both camera options off: the original frame
    s.current = nullptr;
    if (Entry* e = entry_for(out, false)) e->valid = false;
    s.stats.frames++;
    if ((s.stats.frames & 255) == 0) publish();
    PortSndPres& p = s.pres;
    std::memset(p.on, 0, sizeof p.on);
    if (!s.fn(&p)) return nullptr;
    s.stats.framesOn++;
    std::memset(p.bus, 0, sizeof p.bus);
    s.current = entry_for(out, true);
    return &p;
}

void port_snd_pres_commit(uintptr_t out) {
    State& s = st();
    Entry* e = s.current;
    if (!e || e->addr != out) return;
    std::memcpy(e->audible, s.pres.audible, sizeof e->audible);
    e->valid = true;
    s.current = nullptr;
}

void port_snd_pres_latch(uintptr_t src, uint32_t blocks) {
    State& s = st();
    s.segBlocks = 0;
    if (!s.fn) return;
    Entry* e = entry_for(src, false);
    if (!e || !e->valid) return;
    const uint32_t n = blocks * 8 <= kPortSndFrame ? blocks : kPortSndFrame / 8;
    std::memcpy(s.seg, e->audible, n * 8 * 2 * sizeof(int16_t));
    s.segBlocks = n;
    e->valid = false;   // played once
}

int port_snd_pres_block(int64_t index, int16_t* lr) {
    State& s = st();
    if (index < 0 || index >= static_cast<int64_t>(s.segBlocks)) return 0;
    const int16_t* p = &s.seg[index * 16];
    for (int i = 0; i < 8; ++i) {   // the AI's R, L -> L, R
        lr[2 * i] = p[2 * i + 1];
        lr[2 * i + 1] = p[2 * i];
    }
    return 1;
}

}  // extern "C"
