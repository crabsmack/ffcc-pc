// port/p5/audio_listener.h: town sounds from each player's own position. No host library headers: the game's
// sound.cpp, the port's DSP (port/audio/dsp.cpp, the game's flags) and the AI (port/audio/ai.cpp)
// include this.
//
// Two layers, the same split as the camera's (port/p5/camera.h):
//
// 1. The simulation (sealed: part of town_split, the "controls" class). CSound::calcVolumePan's
//    volume, which decides whether a 3D sound starts (a paused ambient loop starts once it is not 0)
//    and stops (a loop at 0 is stopped), is the loudest over every present seat's listener: the
//    formula evaluated with each seat's view and look-at (port_cam_seat_view, valid from the pass's
//    0x19 order on; CSoundPcs::calc runs at 0x25). The pan stays the shared camera S's. Computed from
//    simulated state only (the "split_cam" section, CameraPcs, the sound's own fields), so identical on
//    every peer and after a rollback. Inert unless town_split is on and the views are split: then
//    sound.cpp never calls past port_snd_sim_on().
//
// 2. Presentation (free per peer; split_camera or town_split). The host DSP re-weights each 3D
//    sound's dry left/right send from the local seat's listener in the audible mix only: per AX voice
//    a gain pair (local volume and pan through RedSound's pan law, over the simulated ones), applied
//    to a host-side copy of the main bus. The simulated buses, the AX output buffer in MEM1, ARAM, the
//    AUX (reverb) sends and the dump (FFCC_AUDIO_DUMP) stay exactly as computed; what reaches the
//    device and FFCC_AUDIO_MIX_DUMP is the re-weighted copy. Its state lives on the host heap
//    nothing of it is in a digested static.
//
// Test plants (never options): FFCC_SND_PLANT=
//   leak         the simulation's volume from the LOCAL seat's listener alone (host state in the sim:
//                two peers with different seats must differ in the digest)
//   no_reweight  the presentation's gains forced to 1 (the audible mix equals the simulated one: two
//                seats' mixes must then be equal, so the "differs" check must fail)
//   s_rule       town_split with the original rule (S's volume) kept: the baseline that shows which
//                sounds only a seat's listener starts (the counters as with the rule)
//   seats4       the rule over seats 0-3's listeners only (players 5-8 ignored): at 8 players the
//                simulation then differs from the rule's (B5's 8-seat control)
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- the simulation (audio_listener.cpp, the game's flags) ----------------------------------------
// 1 when the loudest-seat rule applies this pass (town_split on, the views split).
int port_snd_sim_on(void);
// CSound::calcVolumePan's hook, before its m_curMusicVolume clamp: the loudest of the seats' volumes
// for the sound (CSound*, CSound::CSe3D*), given S's volume. Only called when port_snd_sim_on().
int port_snd_sim_volume(void* sound, void* se3D, int volumeS);

// ---- presentation (audio_pres.cpp, the port's flags; linked into the skeleton too) ---------------
enum { kPortSndVoices = 64, kPortSndFrame = 160 };
// Per AX voice (PB index), the dry sends the local listener would give it, from the simulated ones
// (vL, vR: the PB's mixer volumes): with a pan of its own (fixed by the wave, or a paired voice)
// L' = vL x vol, R' = vR x vol; else the voice's level before the pan is recovered from both sends
// (vL + vR over RedSound's pan law at S's pan, which never nears 0 where one channel does) and panned
// again: L' = (vL + vR) x vol x panL, R' = (vL + vR) x vol x panR. vol = the local volume's factor over
// the simulated one (RedSound's (v + 1)).
typedef struct PortSndPres {
    float vol[kPortSndVoices];
    float panL[kPortSndVoices], panR[kPortSndVoices];
    unsigned char fixedPan[kPortSndVoices];
    unsigned char on[kPortSndVoices];   // 1: the voice is re-weighted this frame
    float bus[2][kPortSndFrame];     // the audible mix's difference to the simulated main L, R
    int16_t audible[2 * kPortSndFrame];   // the frame as the device gets it (the AI's R, L order)
} PortSndPres;
// The DSP, at the start of an AX frame whose output goes to `out`: the gains for this frame, or 0 when
// nothing is re-weighted (then the frame is exactly the original's). Clears the delta buses.
PortSndPres* port_snd_pres_begin(uintptr_t out);
// The DSP, after the frame's output (audible filled): the frame at `out` has an audible version.
void port_snd_pres_commit(uintptr_t out);
// The AI, when it latches a buffer at `src` (`blocks` 8-frame blocks).
void port_snd_pres_latch(uintptr_t src, uint32_t blocks);
// The AI, for block `index` of the latched buffer: 1 and `lr` (L, R; 8 frames) replaced by the audible
// version when there is one.
int port_snd_pres_block(int64_t index, int16_t* lr);

// The game side registers the gains' computation and its counters' publisher (so the skeleton, which
// has no game, links).
typedef int (*PortSndGainsFn)(PortSndPres* p);
void port_snd_pres_register(PortSndGainsFn fn, void (*publish)(void));
// port_audio_finish (ai.cpp): both layers' counters to the status JSON.
void port_snd_pres_finish(void);
// The presentation's counters (host heap), filled by both sides; published to the status JSON.
typedef struct PortSndPresStats {
    long long frames, framesOn, voiceFrames, unity, silentSim, noLevel, notStereo, mismatchS;
    double simEnergy[2], deltaEnergy[2], audEnergy[2];   // sums over the frames with a re-weight
} PortSndPresStats;
PortSndPresStats* port_snd_pres_stats(void);
int port_snd_plant(void);   // 0 none, 1 leak, 2 no_reweight, 3 s_rule, 4 seats4

// ---- the voice census (the headroom; measurement only, any camera option or none) ----------
// FFCC_SND_VOICES=N turns it on with a pool of N voices (64: RedSound's REDSOUND_VOICE_COUNT, the AX PBs;
// a smaller N is the census's control: the same voices against a pool they overflow). Each AX frame the
// game side counts RedSound's voices as EntryVoiceSearch sees them (busy: playing, a stream, or an
// envelope not yet below 1, so a new note would take it only by stealing) and notes them here; the peaks
// go to the status JSON (snd_voices_*). 0: off.
int port_snd_voice_pool(void);
void port_snd_voice_note(int busy, int playing, int se, int se3d);
void port_snd_census_register(void (*fn)(void));

#ifdef __cplusplus
}
#endif
