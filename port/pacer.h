// port/pacer.h: the real-time pacer ("a real-time pacer on the performance
// counter at 59.94 Hz presenting every field").
//
// The game's time is virtual (port/sdk: a VI field every 675,675 ticks of the 40.5 MHz clock,
// reached when every thread blocks), so a free run goes as fast as the host can. The pacer makes
// field n wait until wall time t0 + n * 1001/60000 s (QueryPerformanceCounter) before it is
// delivered, and does nothing else: it never touches virtual time, so game logic is the same paced
// or not. It runs at each virtual retrace (port_vi_set_hooks' on_retrace). Every field is
// presented because the port presents at each VIWaitForRetrace entry (main.cpp: Aurora re-presents
// the latched XFB when nothing new was drawn) and the game waits on every field (CGraphic::Flip).
//
// On: FFCC_PACER=1; off: FFCC_PACER=0; default on only in free play (a window, no load replay, no
// trace comparison): tools/port/run.py's headless runs, the corpus and the walk stay unpaced.
// FFCC_PACER_FROM=ROW (the paced segments): no waits before that row; the clock anchors at the
// first field after it. FFCC_PACER_RANGES=A-B,C-D,... (up to 32; the timing sample between records,
// tools/timing_sample.py): paced only while the row is in [A, B), [C, D), ...,
// unpaced (as fast as the host goes: virtual time, so the same game) between them; each range's
// first field anchors the clock anew (no late field counted at the switch). Status pacer_ranges.
// FFCC_PACER_STALL=ROW:COUNT:MS[,...] (up to 8; a planted control for the timing checks, never set in
// play): each logic frame of rows [ROW, ROW + COUNT) sleeps MS ms on the game thread at its start,
// counted as the frame's work (busy). Status pacer_stalls, pacer_stall_frames.
//
// A field reached after its deadline is late; one reached more than a field after its deadline is
// a missed field (the display would have scanned out the previous picture again; for the game's
// 2-field logic frames this is exactly a frame whose work took more than 33.37 ms). More than
// kReanchorFields late (a load stall): t0 moves so the next field is due a field from now.
//
// Status keys (port/status.h): pacer_on, pacer_fields, pacer_late_fields, pacer_missed_fields,
// pacer_reanchors, pacer_wait_ms, logic_frames, boot_first_visible_ms (process creation to the
// first field with the display unblanked: the first picture the game shows),
// boot_first_visible_row. FFCC_PACER_LOG=PATH: one CSV line per logic frame (CPad::Frame call),
// "row,start_us,busy_us,wait_us,missed_fields,fields" (start = QPC µs since the process started;
// busy = the frame's wall time minus the pacer's waits; fields = the VI fields the frame spanned,
// 2 at the game's full rate, more where the game itself waits, e.g. on a load, as on the
// console: virtual time is the same paced or not); the first line a '#' header with the QPC
// frequency and whether the pacer is on), written whether or not the pacer is on.
#pragma once

#include <cstdint>

namespace ffcc::pacer {
void init(bool free_play);         // reads FFCC_PACER / FFCC_PACER_LOG; free_play = a window, no replay
bool on();
void field(uint32_t retrace);      // at each virtual retrace (interrupt context): waits for its time
// Online play: a correction's replay may end past the field it began at, and its fields never reach field(), so this
// clock's count falls behind the game's. At each live retrace, before the high-frame-rate slots (timed by the game's
// count) ask for their times: the difference between the two. Without it each such correction made every slot due
// that much later: measured, four players, ~100 corrections: every frame waited 1.1 s whenever the extra pictures
// were on. Status pacer_shift, pacer_shift_moves, pacer_slot_ahead_max_ms (the longest wait asked for: a slot is never
// more than a frame or two away).
void align(uint32_t retrace);
void logic_frame(long long row);   // at each game frame start (port_frame_hook)
// port/p5/frame_rate.h: wait until fractional field f's wall time (the same anchor as the
// fields' deadlines; the wait counts as the pacer's); returns its due time in µs since the
// process started, or -1 when the pacer is off (nothing waited)
long long wait_field_time(double f);
// fractional field f's due time as wait_field_time returns it, without waiting (-1 when not paced)
long long field_time(double f);
long long now_us();
long long missed();                // the missed fields so far (above); 0 when nothing is paced
// Online play: the clock moves `us` later (every deadline after it), so a pause taken on purpose to let the other
// player's machine catch up isn't made up again by the next fields. Status pacer_slip_ms.
void slip(long long us);
// ...and by no more than the next field is late now (at most most_us): what a wait for another player's input left
void slip_late(long long most_us);
// port/p5/ffwd.h: the fast-forward key held. While on, fields aren't waited for (speed 0) or
// are due at speed x real time (their own clock, anchored at the press); none counts as late or missed,
// and wait_field_time waits for nothing. Off again: the clock anchors anew at the next field (no
// reanchor counted). Status pacer_ff_fields, pacer_ff_wait_ms.
void set_fast(bool on, double speed);
void finish();                     // status keys, the log flushed
// The run's totals so far (port/debug/played_log.cpp): fields delivered, those more than a field late, those
// fast-forwarded, and the time waited in all.
struct Counts {
    long long fields = 0, missed = 0, ff_fields = 0, wait_us = 0;
};
Counts counts();
bool selftest_slot_clock();        // for --fr-rate-selftest only: they replace the clock's state
bool selftest_long_run();
}  // namespace ffcc::pacer
