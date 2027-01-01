// port/audio/audio.h: the port's audio layer, its own API. The game sees only the SDK:
// the AI functions (ai.cpp, Aurora's <dolphin/ai.h>) and the decomp's PPC-side AX (game/src/ax/,
// compiled as the build's "sdk" units), whose DSP microcode is replaced by dsp.cpp.
//
//   ai.cpp   the AI DMA on virtual time: Dolphin's 4 kHz block grid (10,116 timebase ticks a
//            block of 8 stereo samples), the DMA-end interrupt every NumBlocks blocks through an
//            OSAlarm (so it fires at its virtual tick, in interrupt context, like the SDK's other
//            interrupts), the FFCC_AUDIO_DUMP writer, and the SDL3 output ring.
//   dsp.cpp  the host DSP: one 5 ms AX frame per call from __AXOutNewFrame (port_ax_dsp_frame,
//            declared in the decomp's dolphin/ax/__ax.h under TARGET_PC).
//
// Environment (read once, at the first AI/DSP call):
//   FFCC_AUDIO_DUMP=path.wav   s16 stereo L/R at 32,028 Hz (the header's integer rate; the true
//                              rate is 108 MHz / 3,372 = 32,028.47 Hz), one 8-sample block per
//                              4 kHz block from boot, zeros while no DMA runs: Dolphin 2609b's
//                              DSP dump layout (DumpAudio), so sample s <-> field s / 32,028.47 x 59.94
//   FFCC_AUDIO_DUMP_MAX_MB=n   the dump stops growing at n MiB (default 256, 35 min); dropped blocks are
//                              counted (audio_dump_capped_blocks): a livelocked run's virtual time
//                              runs ~100x real time (13 GB in a 900 s timeout, measured)
//   FFCC_AUDIO_MIX_DUMP=path.wav  what goes to the device: the dump's blocks with the GBAs mixed in
//                              (port/gba/audio.h: FFCC_GBA_VOLUME, FFCC_GBA_MUTE); the
//                              dump above never carries the GBAs
//   FFCC_AUDIO_PLANT=n         a check's fault: n seconds in, the device stops taking sound for good; port_audio_watch must open
//                              it anew (-n: nobody does, the control)
//   FFCC_AUDIO_OUT=0|1         play through SDL3 (default: on unless FFCC_HEADLESS=1). The device
//                              pulls from a ring; it never drives game timing (underruns = silence).
//                              A check's run (FFCC_TEST_WINDOW set, port/test_window.h) plays it at
//                              gain 0, silent; FFCC_TEST_AUDIO=on keeps it audible
//   FFCC_AX_MUTE_VOICE=n       negative control: the n-th voice of the SDK's free stack (PB 63 - n;
//                              0 = PB 63, the first one handed out) is decoded but not mixed
//   FFCC_AX_DETUNE_CENTS=c     negative control: every voice's resampling ratio x 2^(c/1200)
//                              (only voice FFCC_AX_DETUNE_VOICE=n if set, counted as MUTE_VOICE)
//   FFCC_AX_NO_AUX=1           negative control: the AUX A/B returns are not mixed back
//   FFCC_AI_PHASE=n            the AX buffers start on blocks == n (mod the buffer's blocks): 7 is
//                              Dolphin's, measured (ai.cpp); -1 = wherever the port's enable falls

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// main.cpp's finish(): completes the dump up to the current virtual time and records the audio
// counters in the status JSON (audio_*). Safe to call more than once and when audio never started.
void port_audio_finish(void);
// The soft reset (port/main.cpp): the DMA stopped, the AI's SDK state back to before AIInit.
void port_audio_reboot(void);
// the fast-forward key (port/p5/ffwd.h): what goes to the device muted while on. On: what the
// device already queued is cut to its next 5 ms, faded out; no block is queued while on. Off: the next
// 5 ms fade in. The mix dump (FFCC_AUDIO_MIX_DUMP) gets the same envelope block for block (5 ms down
// from the first block muted, zeros, 5 ms up); the dump (FFCC_AUDIO_DUMP, the simulated sound) never
// changes. Status audio_ff_mutes, audio_ff_muted_blocks, audio_ff_cut_frames, audio_ff_spans ("F0-F1":
// the mix dump's frame where each mute began and ended).
void port_audio_set_muted(int on);
// The option volume as it is now, on the device's stream: at the start, and when the menu during the game changes it.
void port_audio_volume_changed(void);
// Each pump: opens the sound device anew when it is gone.
void port_audio_watch(void);
// A short sound at the volume as it is now, heard while the game stands still too (the options during the game).
void port_audio_volume_sound(void);
// The game stands still for the options menu: the few frames it still draws for a change stay silent, as while muted.
void port_audio_set_held(int on);
// The next AI DMA interrupt (the AX frame's callback: RedSound's AX tick) in virtual ticks since boot, -1 while
// the DMA is off (port/audio/snd_replay.cpp moves time to it).
int64_t port_ai_next_interrupt(void);
// The interrupt the AI is delivering (or last delivered): its scheduled virtual time, which an early delivery
// keeps (the AX callback's place on the AI's grid). -1 before the first.
int64_t port_ai_callback_time(void);
// Delivers the next AI DMA interrupt now, before its time (port_alarm_fire_early): for the sound replay, an AX
// tick the oracle ran before a game call in a frame's second field, which the port's frame reaches in its first
// (snd_replay.cpp). The blocks are index-based, so the buffer played, latched and dumped is the same. Nonzero
// when it ran.
int port_ai_deliver_next(void);

// The output device's side so far (port/debug/played_log.cpp): how often the ring ran dry while the game played sound
// (not at the start, nor while fast-forward mutes it), and the frames dropped because the game ran ahead.
typedef struct port_audio_out_stats {
    int open;
    uint64_t dry, dropped;
} port_audio_out_stats;
port_audio_out_stats port_audio_out_stats_get(void);

// The DSP's counters (dsp.cpp), read by port_audio_finish.
typedef struct port_dsp_stats {
    uint64_t frames;            // AX frames run
    uint64_t voice_frames;      // (voice, frame) pairs with the voice running
    uint64_t voices_ended;      // one-shot voices that reached their end address
    uint64_t loops;             // loop-address wraps (stream wraps included)
    uint64_t unsupported;       // frames that asked for something this DSP doesn't do (DPL2 mode,
                                // PB updates, a non-ADPCM/PCM format): mixed without it
    uint64_t compressor_frames; // frames with the compressor on (not implemented: never on with sound
                                // in FFCC, RedSound turns it off at init)
    uint64_t clipped_samples;   // output samples saturated to s16
} port_dsp_stats;
port_dsp_stats port_dsp_stats_get(void);

// The control knobs, parsed from the environment by ai.cpp (dsp.cpp is compiled with the game's
// headers, which have no host <cmath>/<cstdlib>).
typedef struct port_ax_knobs {
    int mute_voice;     // FFCC_AX_MUTE_VOICE, -1 none
    int detune_voice;   // FFCC_AX_DETUNE_VOICE, -1 every voice
    int detune_on;
    double detune;      // 2^(FFCC_AX_DETUNE_CENTS / 1200)
    int no_aux;         // FFCC_AX_NO_AUX=1
    int log_keyon;      // FFCC_AX_LOG_KEYON=1: each voice's first frame to the log (frame, PB, type, address, ratio)
} port_ax_knobs;
const port_ax_knobs* port_ax_knobs_get(void);
void port_ax_log_keyon(uint64_t frame, int pb, unsigned type, uint32_t addr, uint32_t ratio);

#ifdef __cplusplus
}
#endif
