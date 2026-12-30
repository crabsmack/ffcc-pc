// port/runtime: what the port's runtime does at the game's frame boundary and around it (
// N6). port/main.cpp calls it; the game reaches it through two TARGET_PC hooks (CPad::Frame's
// port_frame_hook and its PADRead, game/src/pad.cpp). Everything is driven by environment
// variables tools/port/run.py sets:
//
//   FFCC_TRACE...        the v1 trace rows (port/debug/trace.h): one row per CPad::Frame entry,
//                        filled from the game's own state (port/runtime/game_rows.cpp)
//   FFCC_PAD_REPLAY=f    FFCCPAD1 file: record k is what PADRead returns in game frame k; while it
//                        is set the host's controllers are never read (status pad_replay_*)
//   FFCC_LOAD_REPLAY=t   a v1 reference trace: asynchronous DVD completions are released at the
//                        frames its io_busy runs say (port/runtime/replay.h has the mapping;
//                        FFCC_LOAD_REPLAY_LEAD, default 1), and the VI field count is brought up to
//                        the reference's `vi` at each row (FFCC_VCLOCK=free turns that off)
//                        (status load_replay_*, vclock_*); FFCC_LOAD_REPLAY_SKEW=N[@SEQ] releases
//                        one held completion (DVD command SEQ, else the first held) N rows late:
//                        the negative control (status load_replay_skewed);
//                        FFCC_LOAD_REPLAY_CHAIN=0 turns off the chained release (a held read
//                        goes out at once while another read of the queue waits behind it; see
//                        release_due; status load_replay_chained)
//   FFCC_DVD_REPLAY=t    with FFCC_LOAD_REPLAY: the oracle's recorded DVD completions (FFCDVDR1,
//                        tools/corpus/dvd_log.py; port/runtime/dvd_done.h): each CFile read the table keys
//                        (frame, index, length) is delivered at the poll the oracle's game saw it done at,
//                        or at the oracle's completion tick from that frame on (status dvd_replay_*);
//                        a FFCC_LOAD_FIELDS entry on the same read re-times its tick
//   FFCC_CHANGE_MAP=s,m,load  the probe (the walk's, with -f map_test): the script's first
//                        loadMap syscall loads (s, m) (cflat_r2system.cpp; status change_map)
//   FFCC_CHANGE_MAP=s,m[,row]  the older form: Game.ChangeMap(s, m, 0, 1) at that row (default 100;
//                        game_rows.cpp) on top of the title script's map-stage objects
//   status stage_alloc_failures: CMemory stages out of memory (game_heap.cpp, its "[heap] FULL" log)
//   FFCC_FILE_LOG=A:B    the CFile queue at each row hook in frames A..B, to stderr (an aid)
//   FFCC_RAND_LOG=A:B    every MSL rand() call in rows A..B with 5 caller frames as exe offsets,
//                        to stderr ("[rand] row R ra +0x..."; ffcc.map names them) (an aid)
//   FFCC_RAND_SET=ROW:STATE[,ROW:STATE..]  MSL rand's state set to STATE (hex) at the top of game
//                        frame ROW, before row ROW is written (status rand_set "ROW:STATE"); E7's RNG
//                        probe, tools/e7/rngprobe.py (an aid; unset, nothing happens)
//   FFCC_WRITES=ROW:TARGET:VALUE[,..]  named game-state writes at row ROW's hook, before the row is
//                        written: rand (hex), hpN (party slot N's m_hp), mhpN (monster work N's m_hp),
//                        VALUE a number or `max` (m_maxHp); posN/rotN/velN (party slot N's position,
//                        heading/target, motion: the floats' bits in hex, '/'-separated; pin 2609b-t7+);
//                        ewN/efN (m_gameWork.m_eventWork[N] s16 / m_eventFlags[N] u8,
//                        the scripts' dungeon progress) and el (m_chaliceElement), VALUE decimal (
//                        pin 2609b-t8+); the oracle's DOLPHIN_WRITES (pin 2609b-t6+);
//                        a scenario's `writes`; status writes; unset, nothing happens
//   FFCC_PARTY_LOG=A:B[:N]  rows A..B (every N): game_rows.cpp's "[party]" line (party slots' carried object,
//                        prg state, script members, map-jump quad contacts, live monsters) and every row's
//                        "[pstate]" changes in the JP state peek's form (tools/dolphin/patches/e7-peek3.diff);
//                        FFCC_PARTY_GLOBALS=I,J,.. adds script globals by index (an aid)
//   FFCC_DIAG_LOG=A:B    rows A..B for ad-hoc TARGET_PC diagnostics in game code (port_diag_row,
//                        port_diag_printf: the host's stderr) (an aid)
//   SIProbe              the game's calls go to port_si_probe: under FFCC_PAD_REPLAY a standard
//                        controller on each port the replay has a pad on, else "no response"
//   FFCC_CARD_LATENCY    under load replay the card ops' measured latencies (mount 5, read 5
//                        fields; runtime.cpp's table) are on; =off turns them off, OP=N[,OP=N]
//                        overrides (an aid); FFCC_CARD_LOG=1: each op's row and field to stderr
//   status goblin_wall_overrun / _max_bytes, boss_inits: game hooks (graphic.cpp, monobj.cpp)
//   FFCC_RESET_TAPS=t,.. the console's reset switch from the movie (tools/port/run.py reset_taps:
//                        Dolphin's START+B+X held 3 s taps it for 0.5 s): virtual ticks since boot;
//                        OSGetResetButtonState reads it (port/sdk/os_misc.cpp), graphic.cpp's check
//                        then calls OSResetSystem: the soft reset (port/main.cpp)
//   FFCC_RTC_START=unix  the movie's recordingStartTime: OSGetTime's epoch (default 946684800,
//                        2000-01-01, the corpus movies' and Dolphin's default)
//   FFCC_CAPTURE_ROW=R   with FFCC_CAPTURE_PNG=path: the EFB at the first VIWaitForRetrace after
//                        row R's hook (before port/main.cpp ends that Aurora frame), i.e. what the
//                        game drew in frame R-1 and its Flip in frame R copies to the XFB: the
//                        picture Dolphin's frame dump maps to row R (the design notes section 3).
//                        Read back with AuroraReadbackCaptureColor, box-resampled to 640x448 RGB
//                        PNG (status capture_size = the backbuffer, capture_row = the row taken;
//                        a frame with no VI wait (CGraphic::Flip's frame-rate-over path) moves it
//                        to the next one)
//   FFCC_CAPTURE_ROWS=R1,R2,..  with FFCC_CAPTURE_DIR=dir (tools/port/picture_tests.py): the
//                        same capture at each row, into dir/rowNNNNNN.png; a row reached while the
//                        previous readback is pending is taken at the next present (status
//                        capture_rows_taken "asked:taken", captures_written)
//   FFCC_CARD=raw        the raw card image, copied into FFCC_USER_DIR as slot A's
//                        MemoryCardA.USA.raw and mounted as a raw image (status card_*)
//   FFCC_VM_STACK_GC_BASE=hex  CFlat objects' m_id is an address into the VM's stack storage; the
//                        rows report it as the GameCube address with this m_stackStorage base
//                        (default 0x80928A80, measured in Dolphin's MEM1; 0 = the port's own)
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rows.h"

namespace ffcc::runtime {

// After Aurora is up and the bridge installed, before the game's main.
void init(const std::string& user_dir);
// At the entry of the game's row-th CPad::Frame (row 0 = the first). False: stop the run (the
// trace writer's FFCC_TRACE_ROWS or FFCC_TRACE_STOP).
bool frame(long long row);
// headless runs draw with blocking pipelines (FFCC_HEADLESS=1, or FFCC_DRAWS_BLOCKING=0/1).
bool draws_blocking();
// In the first Aurora frame, before the game's main: blocking from the game's first draw (
// FFCC_DRAWS_BLOCKING_EARLY=0 is the control).
void draws_blocking_early();
// Around each Aurora frame end (port/main.cpp's VIWaitForRetrace hook).
void before_present();
void after_present();
// At a clean exit: finish a pending capture (pump() ends and begins one Aurora frame), write the
// status fields.
void finish(void (*pump)());
// At every exit that writes the status (port/main.cpp's finish): waits for the card worker (Aurora
// patch 0009) so the image the game last wrote is on disk before std::_Exit, and writes
// card_async_{images,errors,pending,max_ms,total_ms,flush_ms}.
void card_finish();
// The crash hook's best effort (port/main.cpp's on_crash: the crash reporter and the watchdog):
// waits at most kCardCrashDrainMs, taking no lock, for the ops the game saw complete; status
// card_crash_flush ok | timeout, card_crash_flush_ms (the wait) and card_crash_flush_bound_ms.
// FFCC_CARD_NO_DRAIN=1 skips both (the tests' control). FFCC_CARD_CRASH_DRAIN_MS replaces the bound (tests).
// wall: the product's give-up for a crash, so a crash handler never hangs on a stuck disk. card_tests
// no longer measures the disk against it: its drain case passes a hang guard and
// its bound case a short bound, so neither depends on how fast a loaded machine writes.
constexpr unsigned kCardCrashDrainMs = 5000;
void card_crash_flush();
// the run's mounted card image (FFCC_USER_DIR\MemoryCardA.USA.raw; "" without FFCC_CARD)
const std::string& card_file();

long long current_row();
// port/p6/net.cpp: called when a capture row's picture is taken (the row it was taken at), so a
// netplay peer can name the tick and state it came from
void set_capture_hook(void (*hook)(long long row));
// the load replay's held completions, serialized for a snapshot (port/p6/state.cpp); restore returns the
// bytes it read (PORT_RB_SHORT: the blob ended first, port/p6/rb_section.h); plant: R2's flip of the section
void rb_held_save(std::vector<uint8_t>& out);
size_t rb_held_restore(const uint8_t* p, size_t n);
void rb_held_plant(std::string& where);
// After the soft reset's SDK half, before the game's main runs again (port/main.cpp).
void on_reboot();

}  // namespace ffcc::runtime
