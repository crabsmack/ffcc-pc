// port/achievements/ach_port.h: RetroAchievements in casual mode, ffcc-pc's side of the shared client
// (port/achievements/achievements.cpp).
//
// Off unless a player signed in: the launcher's Achievements tab (port/online/launcher_ui.cpp) signs in
// with the password once and keeps the name and RetroAchievements' token in <user>/achievements.ini,
// never the password. Without them nothing is read, sent or drawn: no request at start for anyone who
// hasn't signed in. Casual mode only (hardcore is switched off before anything is sent).
//
// The rules:
//   - played runs only: a window, no pad/load replay, no trace reference, no row bound (FFCC_ROWS: play.py --smoke), no check's cloaked window
//     (FFCC_TEST_WINDOW). A harness, a TAS or a corpus run never signs in to a real account; its only
//     server is the test server (FFCC_RA_FAKE=DIR);
//   - online too (it
//     is casual mode only): each seat its own client and login (its own <user>/achievements.ini;
//     a seat not signed in has none), a spectator none (status achievements_off "spectator"). The conditions are
//     evaluated on confirmed ticks only: each game frame's view (and FFCC_RA_NET_PLANT's rows) is captured as the
//     frame runs, under the tick it ran in (net_tick); a later run of that tick (a rollback's replay) replaces the
//     captures from that tick on; once the session confirms a tick (net_confirmed: every seat's real row, the
//     confirmed timeline every peer shares), its frames are evaluated, in order, and dropped. A predicted or
//     replayed run is never evaluated as such, so a misprediction never unlocks anything; what the session never
//     confirms (its end past the last confirmed tick, a desync's tail) is never evaluated;
//   - evaluated once per game frame, at its start (port_frame_hook, after the previous frame's logic):
//     the trace row's point, not a present (frame_rate's interpolated presents never evaluate);
//   - a soft reset is a console reset: rc_client_reset (progress from the start, as an emulator's reset);
//     online, an event in its tick's captures, applied in order once that tick is confirmed;
//   - photo mode stops the game inside a frame (no logic, no frame hook): nothing to do; the port has no
//     quick saves or rewind, so there is no progress to carry.
//
// The memory the conditions read: port/achievements/ra_view.cpp.
//
// Testing (tools/port/achieve_tests.py): FFCC_RA_FAKE=DIR, FFCC_RA_USER / FFCC_RA_TOKEN (a run without an
// achievements.ini), FFCC_RA_LAYOUT_PLANT=1 (the byte-order control), FFCC_RA_SKIP_RESTORE=1 (the reset's
// control), FFCC_RA_VIEW_CHECK=1 (the view's digests against the native rows' every frame). Online, with the
// test server only (FFCC_RA_FAKE): FFCC_RA_NET_LIVE=1 (the control: every run's frames evaluated as they run,
// predicted and replayed ones too), FFCC_RA_NET_PLANT=1 (the rows each frame's tick ran with shown at
// RetroAchievements' 0x3000, 2 bytes per seat, big-endian: a condition on an injected misprediction),
// FFCC_RA_NET_RESET_AT=T (a soft reset's event at tick T, on every run of it).
// Status: achievements_off (why off), achievements (the client's counters, when on), achievements_hash,
// ra_view_check_* (ra_view.cpp); online: ach_net ("confirmed" | "live"), ach_net_frames (evaluated),
// ach_net_ticks (the confirmed ticks that held a frame or a reset), ach_net_last_tick, ach_net_resets,
// ach_net_replaced (captures a later run of their tick replaced), ach_net_rerun_ignored (frames of a tick already
// evaluated, run again: a replay's pre-roll), ach_net_unconfirmed (captures left at the end, never evaluated),
// ach_net_dropped (past the cap), ach_net_peak (the most frames held), ach_net_eval_hash (FNV-1a over each
// evaluated frame's tick, row, view and rows: equal on every seat that evaluated the same frames).
#pragma once

#include <cstdint>
#include <string>

namespace ffcc::ach {

// main.cpp, after the runtime's init: signs in from <user>/achievements.ini (or the test server's switches)
// and loads the set for the disc at disc_path (its rc_hash GameCube hash); online: a netplay session
// (FFCC_NET), spectator: this process follows it without a seat (none for it)
void start(bool played, bool online, bool spectator, const char* disc_path);
void frame(long long row);   // port_frame_hook: the view check (FFCC_RA_VIEW_CHECK) and the conditions
void reset();                // the soft reset (main.cpp on_reset)
void compose();              // at each present inside Aurora's ImGui frame: the notices
void finish();               // main.cpp finish (after the session's own finish): the counters, status keys
// port/p6/net.cpp (nothing unless online and signed in): at the boundary before each run of `tick` (live or
// replayed), with the rows it runs with; and once every tick before `through` is confirmed
void net_tick(uint32_t tick, const uint16_t* rows, int seats);
void net_confirmed(uint32_t through);

// The disc's RetroAchievements hash input (rc_hash's GameCube hash: the header and apploader, then
// main.dol's segments); false and why if the file can't be read. `--ra-hash DISC` prints the MD5.
bool disc_hash_input(const char* disc_path, std::string* out, std::string* why);
int hash_entry(int argc, char** argv);   // main.cpp: `ffcc.exe --ra-hash DISC` (0 = printed); -1 if not asked

}  // namespace ffcc::ach
