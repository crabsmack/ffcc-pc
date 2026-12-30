// port/audio/dsp.cpp: the host DSP ("keep the decomp's PPC-side AX and
// replace only the DSP microcode"). One call per 5 ms AX frame, from the decomp's __AXOutNewFrame
// (game/src/ax/AXOut.c under TARGET_PC), with the frame's command list as host pointers
// (AXHostCommandList, built by AXCL.c's __AXNextFrame in the SDK's command order). It reads the
// DSP's PB copies (__AXPB[0..63], which __AXSyncPBs has just filled) directly and writes back what
// the ucode writes back (state, current address, ADPCM history and pred/scale, SRC position and
// history, volume, depop, loop counter), so the SDK's write-back (AXVPB.c) gives RedSound the play
// point it reads (RedStream.cpp:752-760).
//
// Semantics: Dolphin 2609b's DSP-HLE AX for the GameCube ucode (the oracle; Source/Core/Core/HW/
// DSPHLE/UCodes/AX.cpp, AXVoice.h, Core/DSP/DSPAccelerator.cpp), read for behaviour only (GPL; no
// code copied): the command order (SETUP, SET_LR, PROCESS, MIX_AUXA/B, OUTPUT), the per-ms voice
// loop, the ARAM accelerator (ADPCM decode, frame headers, end/loop exceptions, the stream case that
// keeps the history), linear SRC with its 4-sample history, the signed volume envelope, the LPF,
// per-bus volume with optional ramp and the per-voice s16 clamp, s32 buses, s16 saturation at the
// output in the AI's R/L order. The mixer-control bits are the newer GC ucodes' (FFCC's: RedSound's
// 0x3 / 0x30 / 0x600 and AXSetVoiceMix's bits are these).
//
// Not done (counted in port_dsp_stats.unsupported, none used by FFCC):
// DPL2 mode's commands (surround is P4's), PB updates, polyphase SRC (no DSP coefficient
// ROM: Dolphin falls back to linear too), ITD, the compressor (RedSound turns it off at init).
#include <dolphin/ar.h>
#include <dolphin/ax.h>
#include <dolphin/ax/__ax.h>

#include <cstdio>
#include <cstring>

// port/runtime/runtime.cpp: FFCC_AX_LOG_PB's range test (this unit has the game's include path,
// where the MSVC <cstdlib> doesn't compile), and port/sdk/port_sdk.h's field count
extern "C" int port_ax_log_pb_wanted(uint32_t* field);

#include "audio.h"
#include "../p5/audio_listener.h"   // the per-peer listener's audible re-weight (presentation)

namespace {

constexpr int kSpms = 32;            // samples per ms at 32 kHz
constexpr int kMs = 5;               // ms per AX frame (wall: a unit of audio, not a bound)
constexpr int kFrame = kSpms * kMs;  // 160

port_dsp_stats g_stats{};

// ---- the control knobs (audio.h; parsed by ai.cpp) ----------------------------------------
const port_ax_knobs* g_knobs = nullptr;
bool g_was_on[AX_MAX_VOICES];   // the voice ran last frame (FFCC_AX_LOG_KEYON)

inline s16 clamp16(s64 v) { return v < -0x8000 ? s16(-0x8000) : v > 0x7FFF ? s16(0x7FFF) : s16(v); }

// ---- ARAM (Aurora's host buffer; ARQ fills it) --------------------------------------------------
const u8* g_aram = nullptr;
u32 g_aram_mask = 0;

void aram_bind() {
    if (g_aram) return;
    g_aram = static_cast<const u8*>(ARGetStorageAddress());
    u32 size = ARGetSize();
    // the DSP's ARAM reads wrap at the ARAM size (a power of two: 16 MiB)
    u32 mask = 1;
    while (mask < size) mask <<= 1;
    g_aram_mask = (size && (size & (size - 1)) == 0) ? size - 1 : (mask >> 1) - 1;
}

inline u8 aram(u32 byte_addr) { return g_aram ? g_aram[byte_addr & g_aram_mask] : 0; }

// ---- the ARAM accelerator, as the ucode drives it for one voice -------------------------------
// Addresses are in sample units of the format (nibbles for ADPCM). Loaded from the PB at each ms
// (the ucode's per-ms setup), stored back after it.
struct Accel {
    AXPB* pb;
    u32 start, end, cur;
    u16 format;
    s16 gain, yn1, yn2;
    u16 pred_scale;
    bool stopped;

    void load(AXPB* p) {
        pb = p;
        start = ((u32(p->addr.loopAddressHi) << 16) | p->addr.loopAddressLo) & 0x3FFFFFFF;
        end = ((u32(p->addr.endAddressHi) << 16) | p->addr.endAddressLo) & 0x3FFFFFFF;
        cur = ((u32(p->addr.currentAddressHi) << 16) | p->addr.currentAddressLo) & 0xBFFFFFFF;
        format = p->addr.format;
        yn1 = s16(p->adpcm.yn1);
        yn2 = s16(p->adpcm.yn2);
        gain = s16(p->adpcm.gain);
        pred_scale = p->adpcm.pred_scale & 0x7F;
        stopped = false;   // the setup writes YN2, which resumes reads
    }

    void store() const {
        pb->addr.currentAddressHi = u16(cur >> 16);
        pb->addr.currentAddressLo = u16(cur);
        pb->adpcm.yn1 = u16(yn1);
        pb->adpcm.yn2 = u16(yn2);
        pb->adpcm.pred_scale = pred_scale;
    }

    u16 raw_at_cur() const {
        switch (format & 3) {
        case 0: {   // 4-bit
            const u16 v = aram(cur >> 1);
            return (cur & 1) ? (v & 0xF) : (v >> 4);
        }
        case 1: return aram(cur);
        case 2: return u16((aram(cur * 2) << 8) | aram(cur * 2 + 1));
        default: return 0;
        }
    }

    // the end exception: a looping voice continues at the loop address with the loop's
    // pred/scale (and, unless it is a stream, the loop's history); a one-shot stops
    void end_reached() {
        if (pb->addr.loopFlag) {
            pred_scale = pb->adpcmLoop.loop_pred_scale & 0x7F;
            if (pb->type != 1) {
                yn1 = s16(pb->adpcmLoop.loop_yn1);
                yn2 = s16(pb->adpcmLoop.loop_yn2);
            } else {
                pb->pad[0]++;   // the stream's loop counter (the newer PB layout's word after lpf)
            }
            stopped = false;
            g_stats.loops++;
        } else {
            pb->state = 0;
            g_stats.voices_ended++;
        }
    }

    s16 read_sample() {
        if (stopped) return 0;
        const u16 decode = (format >> 2) & 3;
        s16 raw = (decode == 1 || decode == 3) ? s16(0) : s16(raw_at_cur());   // no MMIO input on GC AX
        const int ci = (pred_scale >> 4) & 7;
        const s32 c1 = s16(pb->adpcm.a[ci][0]);
        const s32 c2 = s16(pb->adpcm.a[ci][1]);
        s16 val = 0;
        u32 step = 0;
        if (decode == 0) {   // ADPCM
            raw &= 0xF;
            const s32 scale = 1 << (pred_scale & 0xF);
            if (raw >= 8) raw -= 16;
            const s32 v = scale * raw + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
            val = clamp16(v);
            step = 2;
            yn2 = yn1;
            yn1 = val;
            cur += 1;
            if ((end & 0xF) == 0x0 && cur == end) {
                cur = start + 1;   // end on a frame header: no exception, no pred/scale load
            } else if ((end & 0xF) == 0x1 && cur == end - 1) {
                cur = start;
            } else if ((cur & 15) == 0) {   // the next frame's header byte
                pred_scale = aram((cur & ~15u) >> 1);
                cur += 2;
                step += 2;
            }
        } else {   // PCM through the gain
            u32 shift = 0;
            switch ((format >> 4) & 3) {
            case 0: shift = 11; break;
            case 1: shift = 0; break;
            case 2: shift = 16; break;
            default: break;
            }
            const s32 v = ((s32(gain) * raw) >> shift) + (((c1 * yn1) >> shift) + ((c2 * yn2) >> shift));
            val = s16(v);
            yn2 = yn1;
            yn1 = val;
            step = 2;
            if (decode != 1) cur += 1;
            g_stats.unsupported += (decode != 2);
        }
        if (cur == end + step - 1) {
            cur = start;
            stopped = true;
            end_reached();
        }
        cur &= 0xBFFFFFFF;
        return val;
    }
};

// ---- sample-rate conversion: the ucode's linear interpolator over a 4-sample history ----------
// pos is 16.16; each output advances it by ratio and pulls a new input sample per whole step. The
// output interpolates the two OLDEST of the four history samples (the ucode's delay), with
// weights 0x10000 - frac and frac; at frac 0 it is the oldest sample itself. Returns pos & 0xFFFF.
u16 resample(Accel& acc, AXPB* pb, s16* out, int count, u32 ratio) {
    s16 hist[4];
    for (int k = 0; k < 4; ++k) hist[k] = s16(pb->src.last_samples[k]);
    u32 w = 0;   // next write slot == oldest sample
    u32 pos = pb->src.currentAddressFrac;
    const u16 sel = pb->srcSelect;
    if (sel == 0 || sel == 1) {   // polyphase without the DSP's coefficient ROM runs linear
        g_stats.unsupported += (sel == 0);
        for (int i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000) {
                hist[w++ & 3] = acc.read_sample();
                pos -= 0x10000;
            }
            const u32 frac = pos & 0xFFFF;
            if (frac) {
                const s32 s0 = hist[w & 3];
                const s32 s1 = hist[(w + 1) & 3];
                out[i] = s16((s0 * s32(0x10000 - frac) + s1 * s32(frac)) >> 16);
            } else {
                out[i] = hist[w & 3];
            }
        }
        for (int k = 0; k < 4; ++k) pb->src.last_samples[k] = u16(hist[(w + k) & 3]);
    } else {   // no SRC: one input sample per output sample
        for (int i = 0; i < count; ++i) out[i] = acc.read_sample();
        for (int k = 0; k < 4; ++k) pb->src.last_samples[k] = u16(out[count - 4 + k]);
    }
    return u16(pos & 0xFFFF);
}

// ---- buses ------------------------------------------------------------------------------------
enum Bus { kMainL, kMainR, kMainS, kAuxAL, kAuxAR, kAuxAS, kAuxBL, kAuxBR, kAuxBS, kBuses };
s32 g_bus[kBuses][kFrame];

// mix one ms of a voice into a bus: volume u16 (x/32768), clamp to s16 per sample, optional ramp
void mix_add(s32* bus, const s16* in, int count, u16* vol, u16 delta, bool ramp, s16* dpop) {
    u16 v = *vol;
    const u16 d = ramp ? delta : 0;
    for (int i = 0; i < count; ++i) {
        const s16 s = clamp16(s32((s64(in[i]) * v) >> 15));
        bus[i] += s;
        v = u16(v + d);
        *dpop = s;
    }
    *vol = v;
}

// the same, and the audible mix's difference into a host-side bus: each sample at the local listener's
// send `target` (a mixer volume, x/32768) less what the simulated send gives it (the presentation:
// the simulated bus gets exactly what mix_add gives it)
void mix_add_pres(s32* bus, const s16* in, int count, u16* vol, u16 delta, bool ramp, s16* dpop, float* pres, float target) {
    u16 v = *vol;
    const u16 d = ramp ? delta : 0;
    for (int i = 0; i < count; ++i) {
        const s16 s = clamp16(s32((s64(in[i]) * v) >> 15));
        bus[i] += s;
        pres[i] += float(in[i]) * (target - float(v)) * (1.0f / 32768.0f);   // 0 at the simulated send
        v = u16(v + d);
        *dpop = s;
    }
    *vol = v;
}

void process_ms(AXPB* pb, int voice, int ms, bool mute, PortSndPres* pres) {
    if (pb->state != 1) return;
    s16 smp[kSpms];
    Accel acc;
    acc.load(pb);
    u32 ratio = (u32(pb->src.ratioHi) << 16) | pb->src.ratioLo;
    if (g_knobs->detune_on && (g_knobs->detune_voice < 0 || AX_MAX_VOICES - 1 - g_knobs->detune_voice == voice))
        ratio = u32(double(ratio) * g_knobs->detune + 0.5);
    pb->src.currentAddressFrac = resample(acc, pb, smp, kSpms, ratio);
    acc.store();

    // the volume envelope: signed on GC, per-sample delta
    for (int i = 0; i < kSpms; ++i) {
        const s32 vol = s16(pb->ve.currentVolume);
        smp[i] = clamp16((s32(smp[i]) * vol) >> 15);
        pb->ve.currentVolume = u16(pb->ve.currentVolume + pb->ve.currentDelta);
    }
    if (pb->lpf.on) {
        s16 y = s16(pb->lpf.yn1);
        const s32 a0 = pb->lpf.a0, b0 = s16(pb->lpf.b0);
        for (int i = 0; i < kSpms; ++i) y = smp[i] = clamp16((a0 * s32(smp[i]) + b0 * s32(y)) >> 15);
        pb->lpf.yn1 = u16(y);
    }
    if (mute) return;

    const u16 mc = pb->mixerCtrl;
    AXPBMIX& m = pb->mix;
    AXPBDPOP& dp = pb->dpop;
    const int o = ms * kSpms;
    if (pres && pres->on[voice]) {   // only the dry L/R sends are re-weighted (the AUX sends feed the CPU's reverb)
        // the local listener's sends, from this ms's simulated ones (audio_listener.h, PortSndPres)
        const float vl = m.vL, vr = m.vR, k = pres->vol[voice];
        const float tl = pres->fixedPan[voice] ? vl * k : (vl + vr) * k * pres->panL[voice];
        const float tr = pres->fixedPan[voice] ? vr * k : (vl + vr) * k * pres->panR[voice];
        if (mc & 0x0001)
            mix_add_pres(&g_bus[kMainL][o], smp, kSpms, &m.vL, m.vDeltaL, mc & 0x0008, &dp.aL, &pres->bus[0][o], tl);
        if (mc & 0x0002)
            mix_add_pres(&g_bus[kMainR][o], smp, kSpms, &m.vR, m.vDeltaR, mc & 0x0008, &dp.aR, &pres->bus[1][o], tr);
    } else {
        if (mc & 0x0001) mix_add(&g_bus[kMainL][o], smp, kSpms, &m.vL, m.vDeltaL, mc & 0x0008, &dp.aL);
        if (mc & 0x0002) mix_add(&g_bus[kMainR][o], smp, kSpms, &m.vR, m.vDeltaR, mc & 0x0008, &dp.aR);
    }
    if (mc & 0x0004) mix_add(&g_bus[kMainS][o], smp, kSpms, &m.vS, m.vDeltaS, mc & 0x0008, &dp.aS);
    if (mc & 0x0010) mix_add(&g_bus[kAuxAL][o], smp, kSpms, &m.vAuxAL, m.vDeltaAuxAL, mc & 0x0040, &dp.aAuxAL);
    if (mc & 0x0020) mix_add(&g_bus[kAuxAR][o], smp, kSpms, &m.vAuxAR, m.vDeltaAuxAR, mc & 0x0040, &dp.aAuxAR);
    if (mc & 0x0080) mix_add(&g_bus[kAuxAS][o], smp, kSpms, &m.vAuxAS, m.vDeltaAuxAS, mc & 0x0100, &dp.aAuxAS);
    if (mc & 0x0200) mix_add(&g_bus[kAuxBL][o], smp, kSpms, &m.vAuxBL, m.vDeltaAuxBL, mc & 0x0800, &dp.aAuxBL);
    if (mc & 0x0400) mix_add(&g_bus[kAuxBR][o], smp, kSpms, &m.vAuxBR, m.vDeltaAuxBR, mc & 0x0800, &dp.aAuxBR);
    if (mc & 0x1000) mix_add(&g_bus[kAuxBS][o], smp, kSpms, &m.vAuxBS, m.vDeltaAuxBS, mc & 0x2000, &dp.aAuxBS);
}

// CMD SETUP: each bus starts at its depop value, moving by its delta per sample
void setup_buses(const AXSPB* st) {
    const u16* w = reinterpret_cast<const u16*>(st);   // 9 x {Hi, Lo, Delta}, in bus order
    for (int b = 0; b < kBuses; ++b) {
        s32 value;
        std::memcpy(&value, &w[3 * b], sizeof value);   // __AXDepopFade stores an s32 at &dpopXHi
        const s16 delta = s16(w[3 * b + 2]);
        if (value == 0) {
            std::memset(g_bus[b], 0, sizeof g_bus[b]);
        } else {
            for (int j = 0; j < kFrame; ++j) g_bus[b][j] = value + j * delta;
        }
    }
}

// CMD MIX_AUXA/B: the bus goes to the CPU (the write slot, L/R/S of 160 each), and the slot the
// CPU's effect finished two frames ago comes back into the main bus
void mix_aux(int first, s32* write, const s32* read) {
    for (int c = 0; c < 3; ++c) std::memcpy(write + c * kFrame, g_bus[first + c], sizeof g_bus[0]);
    if (g_knobs->no_aux) return;
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < kFrame; ++i) g_bus[kMainL + c][i] += read[c * kFrame + i];
}

}  // namespace

extern "C" {

void port_ax_dsp_frame(const AXHostCommandList* cl) {
    if (!g_knobs) g_knobs = port_ax_knobs_get();
    aram_bind();
    g_stats.frames++;
    // the presentation: 0 unless a camera option is on and some 3D sound is re-weighted this frame
    // (then the frame below is exactly the original's); its state is on the host heap (port/p5)
    PortSndPres* const pres = port_snd_pres_begin(reinterpret_cast<uintptr_t>(cl->out));

    setup_buses(cl->studio);
    switch (cl->mode) {
    case 0:   // CMD SET_LR: main L and R from the surround buffer, S cleared
        for (int i = 0; i < kFrame; ++i) {
            g_bus[kMainL][i] = g_bus[kMainR][i] = cl->sbuffer[i];
            g_bus[kMainS][i] = 0;
        }
        break;
    case 1:   // CMD SET_OPPOSITE_LR
        for (int i = 0; i < kFrame; ++i) {
            g_bus[kMainL][i] = -cl->sbuffer[i];
            g_bus[kMainR][i] = cl->sbuffer[i];
            g_bus[kMainS][i] = 0;
        }
        break;
    default:
        g_stats.unsupported++;
        break;
    }

    // CMD PB_ADDR + PROCESS: the PB list, __AXPB[0..63] in index order, voice by voice, ms by ms
    for (int v = 0; v < AX_MAX_VOICES; ++v) {
        AXPB* pb = &cl->pbs[v];
        if (pb->state != 1) {
            g_was_on[v] = false;
            continue;
        }
        if (!g_was_on[v] && g_knobs->log_keyon)   // FFCC_AX_LOG_KEYON=1: a voice's first frame
            port_ax_log_keyon(g_stats.frames, v, pb->type, (u32(pb->addr.currentAddressHi) << 16) | pb->addr.currentAddressLo,
                              (u32(pb->src.ratioHi) << 16) | pb->src.ratioLo);
        g_was_on[v] = true;
        g_stats.voice_frames++;
        const AXPBUPDATE& u = pb->update;
        if (u.updNum[0] | u.updNum[1] | u.updNum[2] | u.updNum[3] | u.updNum[4]) g_stats.unsupported++;
        // FFCC_AX_MUTE_VOICE counts in the order the SDK hands voices out: its free stack pops PB 63
        // first (__AXVPBInit pushes 0..63), so 0 = PB 63 (the title music's first stream channel)
        const bool mute = g_knobs->mute_voice >= 0 && v == AX_MAX_VOICES - 1 - g_knobs->mute_voice;
        for (int ms = 0; ms < kMs; ++ms) process_ms(pb, v, ms, mute, pres);
    }

    // FFCC_AX_LOG_PB=A:B (a discovery aid): in VI fields A..B, after each AX frame, every
    // running voice's index and current/end address (nibbles), comparable with Dolphin's __AXPB in a
    // MEM1 dump at a field (the DSP writes each PB back after its frame)
    {
        uint32_t f = 0;
        if (port_ax_log_pb_wanted(&f)) {
            char line[1024];
            int k = std::snprintf(line, sizeof line, "[axpb] field %u frame %llu", f, (unsigned long long)g_stats.frames);
            for (int v = 0; v < AX_MAX_VOICES && k > 0 && k < int(sizeof line) - 40; ++v) {
                const AXPB* pb = &cl->pbs[v];
                if (pb->state != 1) continue;
                k += std::snprintf(line + k, sizeof line - k, " %d:%x/%x", v,
                                   (unsigned)((pb->addr.currentAddressHi << 16) | pb->addr.currentAddressLo),
                                   (unsigned)((pb->addr.endAddressHi << 16) | pb->addr.endAddressLo));
            }
            std::fprintf(stderr, "%s\n", line);
        }
    }

    if (cl->mode != 2) {
        if (cl->auxAWrite) mix_aux(kAuxAL, cl->auxAWrite, cl->auxARead);
        if (cl->auxBWrite) mix_aux(kAuxBL, cl->auxBWrite, cl->auxBRead);
    }
    if (cl->compressor) g_stats.compressor_frames++;

    // CMD OUTPUT: S to the surround buffer, L/R saturated to s16, interleaved R then L
    for (int i = 0; i < kFrame; ++i) {
        cl->sbuffer[i] = g_bus[kMainS][i];
        const s32 l = g_bus[kMainL][i], r = g_bus[kMainR][i];
        const s16 l16 = clamp16(l), r16 = clamp16(r);
        g_stats.clipped_samples += (l16 != l) + (r16 != r);
        cl->out[2 * i + 0] = r16;
        cl->out[2 * i + 1] = l16;
    }
    if (pres) {   // the audible frame: the simulated buses plus the re-weight's difference, saturated alike
        PortSndPresStats* ps = port_snd_pres_stats();
        for (int i = 0; i < kFrame; ++i) {
            const s32 l = g_bus[kMainL][i], r = g_bus[kMainR][i];
            const float dl = pres->bus[0][i], dr = pres->bus[1][i];
            const s16 al = clamp16(s64(l) + s64(dl < 0 ? dl - 0.5f : dl + 0.5f));
            const s16 ar = clamp16(s64(r) + s64(dr < 0 ? dr - 0.5f : dr + 0.5f));
            pres->audible[2 * i + 0] = ar;
            pres->audible[2 * i + 1] = al;
            const double sl = clamp16(l), sr = clamp16(r);
            ps->simEnergy[0] += sl * sl;
            ps->simEnergy[1] += sr * sr;
            ps->deltaEnergy[0] += double(dl) * dl;
            ps->deltaEnergy[1] += double(dr) * dr;
            ps->audEnergy[0] += double(al) * al;
            ps->audEnergy[1] += double(ar) * ar;
        }
        port_snd_pres_commit(reinterpret_cast<uintptr_t>(cl->out));
    }
}

port_dsp_stats port_dsp_stats_get(void) { return g_stats; }

}  // extern "C"
