// port/p5/audio_listener.cpp: town sounds from each player's own position, the game side
// (port/p5/audio_listener.h). Compiled with the game's flags and headers
// (tools/port/build.py GAME_FLAG_PORT), linked only into ffcc.exe.
//
// calc() is CSound::calcVolumePan (game/src/sound.cpp) with the listener as parameters: the camera's
// view matrix (the pan) and look-at (the distance). With S's own view and look-at it gives the game's
// numbers; that is checked on every simulated call (mismatch_s, expected 0). Both layers read the seats'
// listeners from the split camera (port_cam_seat_view: S translated by the seat's delta).
#include "ffcc/RedSound/RedExecute.h"
#include "ffcc/RedSound/RedGlobals.h"
#include "ffcc/game.h"
#include "ffcc/p_camera.h"
#include "ffcc/sound.h"

#include "../status.h"
#include "audio_listener.h"
#include "camera_shared.h"

namespace {

struct SimCounters {
    long long calls, split, raised, lowered, startsBySeat, keptBySeat, silenced, mismatchS, leak;
    // the episodes of a paused sound a seat would start while S's volume is 0, judged where the
    // simulation follows S (FFCC_SND_PLANT=s_rule): S then starts it (earlier: the rule starts it sooner)
    // or the seat stops hearing it first (only: a start only a seat's listener makes). earlierPasses sums
    // how much sooner; episodes still open at the run's end: the status's snd_sim_ep_open.
    long long episodes, epEarlier, epEarlierPasses, epOnly, epOnlyPasses;
    // calls where a seat 4-7's listener (players 5-8) is louder than every seat 0-3's, so a
    // player 5-8 decides the volume (B5's 8-seat part; 0 under FFCC_SND_PLANT=seats4, the 4-seat rule)
    long long byUpper;
};
// per CSound::m_seWork slot: the pass its open episode began (-1: none), the sound id
struct Episode {
    int since = -1, soundId = 0, last = -1;
};
Episode* episodes() {
    static Episode* e = new Episode[128];
    return e;
}
SimCounters& sc() {
    static SimCounters* c = new SimCounters{};
    return *c;
}

void publish_sim() {
    static SimCounters* last = new SimCounters{};
    const long long* now = &sc().calls;
    long long* prev = &last->calls;
    static const char* const names[] = {"calls", "split", "raised", "lowered", "starts_by_seat", "kept_by_seat",
                                        "silenced", "mismatch_s", "leak", "episodes", "ep_earlier",
                                        "ep_earlier_passes", "ep_only", "ep_only_passes", "by_upper"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (now[i] != prev[i]) ffcc::status::count("snd_sim", names[i], now[i] - prev[i]);
        prev[i] = now[i];
    }
    long long open = 0;   // episodes open now (at the run's end: never decided)
    for (int k = 0; k < 128; ++k) open += episodes()[k].since >= 0;
    if (open || sc().episodes) ffcc::status::set("snd_sim_ep_open", open);
}

// a sound id (and the seat that started it, its volume) once per id to a status list, up to `cap` ids
enum { kStartIds = 0, kStarted = 1 };
void note_id(int which, int soundId, int seat, int volume, int cap) {
    struct Seen {
        int ids[128];
        int n;
    };
    static Seen* seen[2] = {new Seen{}, new Seen{}};
    static const char* const keys[2] = {"snd_sim_start_ids", "snd_sim_started"};
    const char* key = keys[which];
    Seen* s = seen[which];
    for (int i = 0; i < s->n; ++i)
        if (s->ids[i] == soundId) return;
    if (s->n >= cap || s->n >= 128) return;
    s->ids[s->n++] = soundId;
    char buf[48];
    int n = 0;
    auto num = [&](unsigned v) {
        char tmp[12];
        int t = 0;
        do {
            tmp[t++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v && t < 11);
        while (t) buf[n++] = tmp[--t];
    };
    num(static_cast<unsigned>(soundId));
    if (seat >= 0) {
        buf[n++] = ' ';
        buf[n++] = 's';
        num(static_cast<unsigned>(seat));
    }
    buf[n++] = ' ';
    buf[n++] = 'v';
    num(static_cast<unsigned>(volume));
    if (const PortCamViews* V = port_cam_views()) {   // the scenegraph pass it happened in
        buf[n++] = ' ';
        buf[n++] = 'p';
        num(static_cast<unsigned>(V->pass));
    }
    buf[n] = 0;
    ffcc::status::push(key, buf);
}

// one line of tagged integers to a status list ("<tag><value> ..."), up to `cap` lines per key
void push_ints(const char* key, const char* tags, const int* vals, int count, int cap) {
    struct Cap {
        const char* key;
        int n;
    };
    static Cap* caps = new Cap[8]{};
    Cap* c = nullptr;
    for (int i = 0; i < 8 && !c; ++i)
        if (caps[i].key == key || !caps[i].key) c = &caps[i], c->key = key;
    if (!c || c->n >= cap) return;
    ++c->n;
    char buf[160];
    int n = 0;
    for (int i = 0; i < count && n < 140; ++i) {
        if (i) buf[n++] = ' ';
        if (tags[i] != '-') buf[n++] = tags[i];
        unsigned v = static_cast<unsigned>(vals[i] < 0 ? -vals[i] : vals[i]);
        if (vals[i] < 0) buf[n++] = '-';
        char tmp[12];
        int t = 0;
        do {
            tmp[t++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v && t < 11);
        while (t) buf[n++] = tmp[--t];
    }
    buf[n] = 0;
    ffcc::status::push(key, buf);
}

// every 64 calls; the rest at the run's end (port_audio_finish -> port_snd_pres_finish)
void maybe_publish(SimCounters& c) {
    if ((c.calls & 63) == 0) publish_sim();
}

// CSound::calcVolumePan (sound.cpp) with the listener's view matrix and look-at as parameters; the
// m_curMusicVolume clamp only when `clamp` (the hook runs before it)
void calc(CSound* snd, CSound::CSe3D* se3D, MtxPtr view, Vec* target, bool clamp, int& outVolume, int& outPan) {
    float distScale;
    float scaledDistSq;
    float scaledFarSq;
    float nearDist;
    int lineHit;
    int panX;
    int clampedPanX;
    float nearestDistance;
    float nearestT;
    Vec nearestPoint;

    if (se3D->m_lineIndex >= 0) {
        lineHit = snd->m_lines[se3D->m_lineIndex].Calc(&nearestPoint, &nearestDistance, (u32*)0, &nearestT, target,
                                                       se3D->m_farDistance);
        if (lineHit != 0) {
            PSMTXMultVec(view, &nearestPoint, &nearestPoint);
            if (nearestDistance < se3D->m_nearDistance) {
                outVolume = 0x7F;
            } else {
                nearDist = se3D->m_nearDistance;
                outVolume = 0x7F - (int)(127.0f * ((nearestDistance - nearDist) / (se3D->m_farDistance - nearDist)));
            }
            panX = (int)nearestPoint.x;
            clampedPanX = panX < -0x38 ? -0x38 : (panX <= 0x38 ? panX : 0x38);
            outPan = clampedPanX + 0x40;
        } else {
            outVolume = 0;
            outPan = 0x40;
        }
    } else if ((0.0f == se3D->m_nearDistance) && (0.0f == se3D->m_farDistance)) {
        outVolume = 0x7F;
        outPan = 0x40;
    } else {
        distScale = 1.0f;
        if (static_cast<int>(Game.m_gameWork.m_soundOptionFlag) != 0) {
            switch (Game.m_gameWork.m_bossArtifactStageIndex) {
            case 8:
            case 0xE:
                distScale = 5.0f;
                break;
            default:
                distScale = 3.0f;
                break;
            }
        }
        PSMTXMultVec(view, &se3D->m_position, &nearestPoint);
        scaledDistSq = distScale * PSVECSquareDistance(target, &se3D->m_position);
        scaledFarSq = distScale * (se3D->m_farDistance * (se3D->m_farDistance * distScale));
        if (scaledDistSq < scaledFarSq) {
            float scaledNearSq = distScale * (se3D->m_nearDistance * (se3D->m_nearDistance * distScale));
            if (scaledDistSq < scaledNearSq) {
                outVolume = 0x7F;
            } else {
                outVolume = 0x7F - (int)(127.0f * ((scaledDistSq - scaledNearSq) / (scaledFarSq - scaledNearSq)));
            }
        } else {
            outVolume = 0;
        }
        panX = Game.m_currentMapId == 0x21 ? (int)(nearestPoint.x / 2.5f) : (int)nearestPoint.x;
        clampedPanX = panX < -0x38 ? -0x38 : (panX <= 0x38 ? panX : 0x38);
        outPan = clampedPanX + 0x40;
    }
    if (clamp && outVolume > snd->m_curMusicVolume) outVolume = snd->m_curMusicVolume;
}

// a seat's listener (1 when its view is split from S this pass)
bool seat_listener(int seat, Mtx view, Vec& target) {
    float t[3], eye[3];
    if (!port_cam_seat_view(seat, view, t, eye)) return false;
    target.x = t[0];
    target.y = t[1];
    target.z = t[2];
    return true;
}

// ---- presentation: the gains for this AX frame ------------------------------------------------------
inline float mixfac(int v) { return v > 0 ? static_cast<float>(v + 1) : 0.0f; }   // _VolumeExecute's (v + 1)

int gains(PortSndPres* p) {
    if (port_cam_mode() == 0 || !port_cam_split_active()) return 0;
    PortSndPresStats& st = *port_snd_pres_stats();
    if (RedSoundPlayModeGet() != REDSOUND_SOUND_MODE_STEREO) {
        ++st.notStereo;
        return 0;
    }
    if (!p_VoiceData || !p_SoundControlBuffer) return 0;
    Mtx view;
    Vec target;
    if (!seat_listener(port_cam_cfg_seat(), view, target)) return 0;

    RedTrackDATA* base = RedSoundControlGet(REDSOUND_CONTROL_SE)->m_tracks;
    if (!base) return 0;
    const bool plantNoReweight = port_snd_plant() == 2;
    int any = 0;
    for (int i = 0; i < REDSOUND_VOICE_COUNT; ++i) {
        RedVoiceDATA* voice = RedVoiceDataGet(i);
        AXVPB* ax = voice->m_axVoice;
        RedTrackDATA* track = voice->m_track;
        if (!ax || !track || track < base || track >= base + REDSOUND_SE_TRACK_COUNT) continue;
        if (ax->index >= static_cast<u32>(kPortSndVoices)) continue;
        // the 3D sound this SE play belongs to (CSound::Frame's own pairing: m_playId)
        CSound::CSe3D* se = nullptr;
        for (int k = 0; k < 128; ++k) {
            CSound::CSe3D* c = &Sound.m_seWork[k];
            if (c->m_bits.m_active && !c->m_bits.m_paused && c->m_playId == track->m_seId) {
                se = c;
                break;
            }
        }
        if (!se) continue;
        int vL, pL;
        calc(&Sound, se, view, &target, true, vL, pL);
        const int vS = se->m_volume;
        const int pS = se->m_pan & 0x7F;
        pL &= 0x7F;
        const float fS = mixfac(vS);
        if (fS == 0.0f) {
            if (vL > 0) ++st.silentSim;   // nothing to scale: the simulation keeps it silent
            continue;
        }
        const u32 idx = ax->index;
        float vol = mixfac(vL) / fS;
        const bool fixedPan = (voice->m_waveData && (voice->m_waveData->m_pan & REDSOUND_PAN_BYTE_SIGN_BIT)) ||
                              (voice->m_voiceSwitch & REDSOUND_VOICE_SWITCH_PAIRED_PAN);
        float wl = 1.0f, wr = 1.0f;
        if (!fixedPan) {   // SetVoiceVolumeMix's stereo branch: L = T[pan], R = T[pan ^ 0x7F]
            const float sumS = float(RedPanningDataGet(pS)) + float(RedPanningDataGet(pS ^ REDSOUND_PAN_BYTE_MASK));
            if (sumS > 0.0f) {
                wl = float(RedPanningDataGet(pL)) / sumS;
                wr = float(RedPanningDataGet(pL ^ REDSOUND_PAN_BYTE_MASK)) / sumS;
            } else {
                ++st.noLevel;   // no level to recover (never seen): the volume alone
                wl = wr = 0.0f;
            }
        }
        const bool unity = vol == 1.0f && (fixedPan || pL == pS);
        if (plantNoReweight || unity) {   // the simulated sends as they are
            vol = 1.0f;
            p->fixedPan[idx] = 1;
            ++st.unity;
        } else {
            p->fixedPan[idx] = (fixedPan || (wl == 0.0f && wr == 0.0f)) ? 1 : 0;
        }
        p->vol[idx] = vol;
        p->panL[idx] = wl;
        p->panR[idx] = wr;
        p->on[idx] = 1;
        ++st.voiceFrames;
        any = 1;
    }
    return any;
}

// ---- the voice census (audio_listener.h port_snd_voice_pool) -----------------------------
// RedSound's voices as EntryVoiceSearch (RedExecute.cpp) sees them: it takes the first voice that is not
// playing with an envelope below 1; with none, the not-playing voice with the lowest envelope (a steal),
// else nothing (the note is dropped). busy = not takeable without a steal.
void census() {
    if (!p_VoiceData) return;
    RedTrackDATA* base = p_SoundControlBuffer ? RedSoundControlGet(REDSOUND_CONTROL_SE)->m_tracks : nullptr;
    int busy = 0, playing = 0, se = 0, se3d = 0;
    for (int i = 0; i < REDSOUND_VOICE_COUNT; ++i) {
        RedVoiceDATA* voice = RedVoiceDataGet(i);
        const bool pl = RedVoiceIsPlaying(voice);
        if (!pl && voice->m_envelopeLevel < 1) continue;
        ++busy;
        playing += pl ? 1 : 0;
        RedTrackDATA* track = voice->m_track;
        if (!base || !track || track < base || track >= base + REDSOUND_SE_TRACK_COUNT) continue;
        ++se;
        for (int k = 0; k < 128; ++k) {   // a 3D sound's voice (CSound::Frame's pairing, as gains())
            const CSound::CSe3D* c = &Sound.m_seWork[k];
            if (c->m_bits.m_active && c->m_playId == track->m_seId) {
                ++se3d;
                break;
            }
        }
    }
    port_snd_voice_note(busy, playing, se, se3d);
}

struct Register {
    Register() {
        port_snd_pres_register(gains, publish_sim);
        port_snd_census_register(census);
    }
} g_register;

}  // namespace

extern "C" {

int port_snd_sim_on(void) { return port_cam_mode() == 2 && port_cam_split_active(); }

int port_snd_sim_volume(void* sound, void* se3D, int volumeS) {
    CSound* snd = static_cast<CSound*>(sound);
    CSound::CSe3D* se = static_cast<CSound::CSe3D*>(se3D);
    SimCounters& c = sc();
    ++c.calls;
    // the formula's own check: S's view and look-at give the game's number
    {
        int v, p;
        calc(snd, se, CameraPcs.GetViewMatrix(), &CameraPcs.m_target, false, v, p);
        if (v != volumeS) ++c.mismatchS;
    }
    const PortCamViews* V = port_cam_views();
    const int plant = port_snd_plant();
    int best = -1, bestSeat = -1;
    if (plant == 1) {   // the planted leak: the local seat's listener alone
        Mtx view;
        Vec target;
        if (seat_listener(port_cam_cfg_seat(), view, target)) {
            int p;
            calc(snd, se, view, &target, false, best, p);
            bestSeat = port_cam_cfg_seat();
            ++c.leak;
        }
    } else {
        // seats4 (the control): the rule over seats 0-3 only, as if players 5-8 had no listener
        const int seats = plant == 4 ? 4 : kPortCamSeats;
        int bestLow = -1, bestHigh = -1;
        for (int s = 0; s < seats; ++s) {
            if (!V || !(V->present & (1 << s))) continue;
            Mtx view;
            Vec target;
            if (!seat_listener(s, view, target)) continue;
            int v, p;
            calc(snd, se, view, &target, false, v, p);
            if (v > best) best = v, bestSeat = s;
            int& side = s < 4 ? bestLow : bestHigh;
            if (v > side) side = v;
        }
        if (bestHigh >= 0 && bestHigh > bestLow) ++c.byUpper;
    }
    int ret = volumeS;
    if (best >= 0) {
        ++c.split;
        if (best > volumeS) ++c.raised;
        if (best < volumeS) ++c.lowered;
        if (volumeS <= 0 && best > 0) {
            if (se->m_bits.m_paused) {
                ++c.startsBySeat;   // the seat's rule starts it now; the original rule leaves it paused
                note_id(kStartIds, se->m_soundId, bestSeat, best, 32);
            } else {
                ++c.keptBySeat;   // a loop the original rule would stop at 0
            }
        }
        if (volumeS > 0 && best <= 0) ++c.silenced;
        if (plant != 3) ret = best;   // s_rule: the counters as above, the original rule's volume
    }
    // every sound that starts while the views are split, under whichever rule applies (s_rule's set
    // against the rule's: the sounds only a seat's listener starts)
    if (se->m_bits.m_paused && ret > 0) note_id(kStarted, se->m_soundId, -1, ret, 64);

    // each 3D sound's place, once per id (the route's design: which emitter a seat nears)
    {
        const int v[6] = {se->m_soundId, int(se->m_position.x), int(se->m_position.y), int(se->m_position.z),
                          int(se->m_nearDistance), int(se->m_farDistance)};
        static int* seenIds = new int[128]{};
        static int nSeen = 0;
        bool seen = false;
        for (int i = 0; i < nSeen && !seen; ++i) seen = seenIds[i] == se->m_soundId;
        if (!seen && nSeen < 128) {
            seenIds[nSeen++] = se->m_soundId;
            push_ints("snd_sim_emitters", "-xyznf", v, 6, 64);
        }
    }
    // the episodes (SimCounters): judged where the simulation follows S (s_rule); under the rule the seat
    // starts the sound at the episode's first call, so there is nothing left to compare
    const int slot = static_cast<int>(se - Sound.m_seWork);
    if (plant == 3 && slot >= 0 && slot < 128 && best >= 0) {
        Episode& e = episodes()[slot];
        const int pass = V ? int(V->pass) : 0;
        Mtx view;
        Vec t{};
        if (bestSeat >= 0) seat_listener(bestSeat, view, t);
        const int ev[6] = {se->m_soundId, bestSeat, pass, 0, int(t.x), int(t.z)};
        if (e.since >= 0 && e.soundId != se->m_soundId) e.since = -1;   // the slot reused: undecided
        if (e.since >= 0 && !se->m_bits.m_paused) {   // S started it in a pass that was not split
            ++c.epEarlier;
            c.epEarlierPasses += pass - e.since;
            e.since = -1;
        }
        if (se->m_bits.m_paused) {
            if (volumeS <= 0 && best > 0 && e.since < 0) {
                e.since = pass, e.soundId = se->m_soundId;
                ++c.episodes;
                push_ints("snd_sim_episodes", "-spbxz", ev, 6, 48);
            } else if (e.since >= 0 && volumeS > 0) {   // S starts it now: the seat was sooner
                ++c.epEarlier;
                c.epEarlierPasses += pass - e.since;
                const int r[6] = {se->m_soundId, bestSeat, pass, pass - e.since, int(t.x), int(t.z)};
                push_ints("snd_sim_episodes", "-sprxz", r, 6, 48);
                e.since = -1;
            } else if (e.since >= 0 && best <= 0) {   // nobody hears it any more: only a seat would have started it
                ++c.epOnly;
                c.epOnlyPasses += pass - e.since;
                const int r[6] = {se->m_soundId, bestSeat, pass, pass - e.since, int(t.x), int(t.z)};
                push_ints("snd_sim_episodes", "-spoxz", r, 6, 48);
                e.since = -1;
            }
        }
    }
    maybe_publish(c);
    return ret;
}

}  // extern "C"
