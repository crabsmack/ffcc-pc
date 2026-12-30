// port/p5/ffwd.h: the fast-forward key (the new game's
// intro cutscene can't be skipped).
//
// While the key (or the controller's button) is held the game runs unpaced: the pacer stops waiting
// (port/pacer.h set_fast; with fast_forward_speed a number, it paces at that many times real time
// instead), the sound going to the device is muted (port/audio/audio.h port_audio_set_muted: what the
// device already queued fades out over 5 ms, nothing is queued while held, the first 5 ms after it fade
// in), and at most one picture per display refresh is presented (the others end silent: Aurora patch
// 0026's silent frame, their GPU work still runs, so every EFB copy the game makes still happens). Every
// game frame and VI field still runs on the same virtual time, so the game's state after a fast-forward
// is the state without it (the pacer never touches virtual time, pacer.h): nothing of a cutscene's script
// is skipped, only waited for less. With the high frame rate (frame_rate) on, the in-between pictures are
// dropped and the whole frames presented at most at the display's rate.
//
// Options (port/options.cpp): fast_forward = off | Tab | Backquote | F4 | F3 (the key; play's default
// Tab), fast_forward_pad = off | rightstick | leftstick | back (the controller's button, any
// controller; play's default rightstick: the GameCube pad has no stick click, so FFCC never reads
// it), fast_forward_speed = max | 2 | 4 | 8 (max: as fast as the host runs).
//
// Netplay: refused (status ff_refused_online, once per press): a seat ahead of the others only waits on
// them once the prediction window is used (photo mode's measurement).
//
// Env (tests only):
//   FFCC_FF_SCRIPT=R0-R1[,R0-R1..]  presses the key (an SDL key event through the window's queue) at the
//            VI wait of game frame R0 and lets it go at R1's (the bound key; nothing when fast_forward is off)
//   FFCC_FF_PLANT=rng   the control: while held, the game's rand() runs once more each game frame (a
//            fast-forward that changes the game's state; the trace's rng must diverge)
// Status: ff_key, ff_pad, ff_speed, ff_presses, ff_refused_online, ff_spans ("R0-R1" per span: the first game frame run fast, the first one after
// it; a script's R0-R1 gives R0+1-R1+1, its presses landing at those rows' VI waits),
// ff_frames (game frames run while held), ff_presents, ff_skipped_presents, ff_wall_ms, ff_plant,
// ff_plant_calls; the pacer's pacer_ff_fields and pacer_ff_wait_ms; the audio's audio_ff_*.
#pragma once

union SDL_Event;

namespace ffcc::ffwd {

// ffwd_game.cpp: the plant's call of the game's rand() (never linked into the skeleton)
void register_game(void (*plant_rand)());

void init(bool headless, float display_hz);   // after the options; display_hz 0: 60
void on_event(const SDL_Event& ev);           // every window event (main.cpp pump())
void update();                                // after the events (main.cpp pump()): held or not
void before_pump(long long row);              // FFCC_FF_SCRIPT's presses
void logic_frame(long long row);              // each game frame (port_frame_hook): rows, the plant
bool active();                                // held, and not refused
bool skip_present();                          // active and the last present was less than a refresh ago
void presented();                             // after a present (aurora_end_frame, not a silent one)
void finish();                                // status

}  // namespace ffcc::ffwd
