// port/p6/sim.h: the one sim step (
// §5.2). The game owns its loop, so it runs as a coroutine of a host "driver" fiber: at the start of
// every VI field boundary (the tick, before the boundary's host deliveries) the running game fiber
// parks to the driver, every OS thread of the game is then parked, and the driver decides the next
// field's sealed inputs and calls port_sim_step, which applies them at the boundary and switches into
// the game until the next boundary parks it again. Offline play, the determinism probe (its replays),
// and the live netplay driver (port/p6/net.cpp, later) all run the game through this one step.
//
//   FFCC_SIM_STEP=0|1   on by default (every corpus scenario trace equal through it,
//                       tools/p6/sim_tests.py); 0 runs the game without the driver (the comparison's
//                       off leg); the probe and the snapshot switches (port/p6/state.h) need it on
//
// Inputs per field: per GBA seat the key events of the field. Offline these are the corpus's key
// replay events falling in the field (their oracle-timed ticks kept) or the host pads sampled at the
// boundary (one event at the boundary's tick); netplay gives one row per seat (14 bits: KEYINPUT bits
// 0-9, the command request + 1 in bits 10-13). The single-player pad is not a netplay input:
// its replay and live reads stay at the game's PADRead (the replay cursor is state).
#pragma once

#include <cstdint>

struct SimKeyEvent {
    int64_t tick;    // virtual ticks since boot (port_vtime_since_boot)
    uint16_t keys;   // KEYINPUT bits, 1 = pressed
};

constexpr int kSimSeats = 8;   // players 5-8's GBAs are channels 4-7 (port/sdk/gba.cpp)
constexpr int kSimEvents = 16;   // key events per seat per field (the corpus's shortest gap: 4 fields)

struct SimInputs {
    uint32_t field = 0;                  // the boundary these inputs are applied at
    uint8_t n[kSimSeats] = {};           // events per seat
    SimKeyEvent ev[kSimSeats][kSimEvents] = {};
    // The command-list slot whose button each seat holds (0-7, -1 none; a session's row bits
    // 10-13 minus 1): sealed at this boundary, taken by the next game frame (port/runtime/cmd_request.h;
    // the session turns port_cmd_set_sealed_mode on; offline the bindings at PADRead stay)
    int8_t cmd[kSimSeats] = {-1, -1, -1, -1, -1, -1, -1, -1};
};

namespace ffcc::sim {

void init();       // after the runtime's init, before OSInit (rb::init may turn it on first)
bool on();
void force_on();   // the probe needs the driver
// The driver's per-boundary hook (the probe), run on the driver with every game fiber parked, before
// the field's inputs are taken: it may save, or restore and set_resume() the fiber that saved.
using TickFn = void (*)(uint32_t field);
void set_tick_hook(TickFn fn);
// A filter on the field's sealed inputs (the probe's perturbation), run after the source.
using InputFn = void (*)(SimInputs* in);
void set_input_filter(InputFn fn);
// The live session's own loop (the netplay driver): set before the first boundary, it runs on the
// driver fiber instead of the offline loop and owns it from then on: at each boundary it decides the
// field's sealed inputs (save / restore through port/p6/state.h as its rollback needs, set_resume after
// a restore) and calls port_sim_step, which returns at the next boundary (field() tells which). It
// never returns. The offline loop's input history and source are then unused: inputs are the session's.
using DriverFn = void (*)();
void set_driver(DriverFn fn);
void set_resume(void* fiber);        // the fiber the next step enters (a restore's)
void* parked();                      // the game fiber parked at this boundary
bool in_driver();                    // the driver runs (every game fiber parked)
uint32_t field();                    // the boundary the driver stands at
uint64_t steps();
// A replayed field (its inputs from the history: a rollback took the driver back). With quiet replays
// on (a rollback's cost and the live session; never the probe, whose replays are its comparison)
// quiet() is true during one: the present, the pacer, the GBA pictures and the trace rows are skipped.
bool replaying();
void set_replaying(bool on);         // a session driver marks the field it is about to step as replayed
void set_quiet_replays(bool on);
bool quiet();
// the last FFCC_RB_DRAW_LAST (default 2) fields of a quiet replay record their draws (Aurora
// patch 0029's resim off) and, at their VI wait, the frame recorded so far is ended silently and a new one
// begun (port/main.cpp), so the first frame presented after the replay is drawn from the replay, as the
// unrolled run drew it: not the mispredicted run's draws with the replay's clears and copies over them.
// a replayed field whose last run made an EFB-to-texture copy (Aurora patch 0058) draws too, so a
// texture the game copied from a frame holds a drawn copy (FFCC_RB_DRAW_COPIES=0: the control); status
// sim_copy_draws counts the replayed fields drawn for that alone.
// by default (FFCC_RB_REPLAY_DRAWS=plan) the fields that draw, and the VI waits that
// restart the frame, are planned from the fields' last runs (port/p6/replay_plan.h): only draws a later picture needs.
// The rule above is FFCC_RB_REPLAY_DRAWS=q147 (also when FFCC_RB_DRAW_LAST or FFCC_RB_DRAW_COPIES is set).
bool replay_draws();
bool replay_restart();   // the plan's: this quiet field's VI wait restarts the frame (port/main.cpp on_vi_wait)
// at the game's VI wait (port/main.cpp, before a frame ends): Aurora patch 0067's log mark, and at a live one the check
// of the frame it ends (status rb_live_frames: frames ending with a dropped draw, restored content or a plant in them)
void note_vi_wait(bool parks = true);   // parks: the field ends there; false at a late flip (port/main.cpp), which the field's drawing follows
void keep_drawn();   // after a late flip's take_drawn: the step still draws
// The last step's replay_draws() (port/p6/state.cpp's profile splits replayed fields into drawn and quiet)
bool last_step_drew();
// a session driver whose replay ends before the frontier (its live ticks follow) names
// the field after the replay's last one; replay_draws and the GBA pictures then count "the last fields" from
// there. 0: none (the replay runs to the frontier; the offline driver never sets it).
void set_replay_end(uint32_t field_after);
// its third shape: the game runs a frame over two fields (a CPad::Frame row every
// second field in mp4_field), and the EFB is not part of a snapshot: a replay's first field draws onto the
// EFB the tip left, which the game only resets at the end of its frame (the copy to the XFB clears it). A
// replay that starts at a frame's first field draws that frame over the mispredicted run's picture. The
// field a replay loading `field` should start at instead: the one that ended the game frame before the
// frame holding `field` (the latest field <= field whose last run entered CPad::Frame, less one), at most
// kFrameBack fields back; `field` when unknown. FFCC_RB_FRAME_START=0 always gives `field` (the control).
constexpr uint32_t kFrameBack = 4;
uint32_t replay_start(uint32_t field);
// A replayed field drew (replay_draws) since the last VI wait. The game reaches its VI wait once a frame,
// so a drawn field (a copying one) can be followed by a quiet one that holds the frame's VI wait: that
// wait then ends the frame silently too (port/main.cpp), or the recording grows over a long replay
// (measured: abort in gfx::push, 4 peers 60 ms + 5 %, a 21-field replay). take_drawn() reads and clears.
bool take_drawn();
void set_caller(const char* who);   // who the next steps count for: status sim_step_callers (offline,
                                     // probe: a probe's excursion and replay; live: netplay)
// Runs on the game fiber at each boundary before it parks (the census), with the sim step on.
void set_pre_hook(void (*fn)(uint32_t field));
// port/p7/plugins.h: the mod plugins' sim callbacks, on the driver inside every port_sim_step:
// `pre` after the step's inputs are applied, before the game runs; `post` when the game has parked at
// the next boundary (before that boundary's save). A replayed field runs them again (they are sim).
using StepFn = void (*)(uint32_t field);
void set_step_hooks(StepFn pre, StepFn post);
// a step back (the first step of a replay: a restore took the game back) tells presentation
// (port/main.cpp: frame_rate's recorded frames hold the run the restore undid), before the step's game code runs
void set_step_back_hook(void (*fn)());
void finish();

}  // namespace ffcc::sim

// The one step: apply `in` at this boundary and run the game until the next boundary parks it. Called
// on the driver fiber only.
extern "C" void port_sim_step(const SimInputs* in);
