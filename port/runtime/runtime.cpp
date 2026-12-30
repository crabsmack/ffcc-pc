// See runtime.h.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "runtime.h"

#include <aurora/card.h>
#include <dolphin/card.h>
#include <dolphin/dvd.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/pad.h>
#include <dolphin/si.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "../debug/play_record.h"
#include "../debug/trace.h"
#include "../p5/picture.h"
#include "../p6/net.h"
#include "../p6/rb.h"
#include "../p6/rb_section.h"
#include "../p6/savefile.h"
#include "../sdk/aurora_bridge.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "../plat.h"
#include "dvd_done.h"
#include "png.h"
#include "replay.h"

extern "C" int port_plant_color_le;   // port/dm/gc_addr.cpp (gc_color32, port/dm/gc_ptr.h)
extern "C" int port_plant_shadow_efb;   // port/dm/gc_addr.cpp (game/src/p_camera.cpp's shadow pass)
extern "C" int port_color32_log;                // port/dm/gc_addr.cpp (gc_color32's census)
extern "C" long long (*port_color32_row)(void);
extern "C" void port_msl_rand_restore(unsigned int state);   // rand.c (TARGET_PC): FFCC_RAND_SET
extern "C" int port_diag_row(long long* row);                 // below (FFCC_DIAG_LOG)
extern "C" void port_diag_printf(const char* fmt, ...);

namespace ffcc::runtime {
namespace {

constexpr int64_t kTimerClock = 40500000;     // OS_TIMER_CLOCK
constexpr int64_t kFieldTicks = 675675;       // port/sdk's default field (59.94 Hz)
constexpr long long kGcEpochUnix = 946684800; // 2000-01-01 00:00:00 UTC
constexpr uint32_t kHoldField = 0xFFFFFFF0u;  // a release field no run reaches: held until moved
constexpr uint32_t kCaptureW = 640, kCaptureH = 448;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

RowSource g_source = nullptr;
long long g_row = -1;  // the row whose frame is running (-1: before the first CPad::Frame)

// ---- pad replay ----
PadReplay g_pad;
bool g_pad_on = false;
bool g_card_latency_on = false;   // the card ops' Dolphin latency under load replay
long long g_card_ops_held = 0, g_card_fields_held = 0;
long long g_pad_reads = 0, g_pad_past_end = 0;
uint16_t g_last_buttons[4] = {};  // the skeleton's input columns

// ---- load replay + virtual clock ----
RefTrace g_ref;
LoadSchedule g_sched;
bool g_load_on = false, g_vclock_on = false;
struct Held {
    uint32_t seq;
    int release_frame;
    bool released;
    const void* block;  // the DVDCommandBlock (a synchronous wait on it releases it: port_load_replay_sync_wait)
};
std::map<uint32_t, Held> g_held;  // by seq
long long g_unmatched = 0, g_held_count = 0, g_default_count = 0;
long long g_vclock_advanced = 0, g_vclock_ahead_rows = 0, g_vclock_max_ahead = 0;
long long g_vclock_stall_fields = 0, g_vclock_stall_rows = 0;
uint32_t g_stall_target = 0;           // the in-frame stall still to apply (vclock_align)
OSThread* g_stall_thread = nullptr;
std::vector<std::string> g_schedule_log;
QueueProbe g_queue_probe = nullptr;
RowAction g_row_action = nullptr;
bool g_chain_on = true;   // FFCC_LOAD_REPLAY_CHAIN=0 turns the chained release off
long long g_chained = 0, g_sync_released = 0;
int g_skew_rows = 0;      // FFCC_LOAD_REPLAY_SKEW
long long g_skew_seq = -1;
bool g_skew_done = false;

// ---- capture ----
long long g_capture_row = -1;
std::string g_capture_png;
// FFCC_CAPTURE_ROWS: the rows still to capture after g_capture_row, ascending, each written to
// FFCC_CAPTURE_DIR/rowNNNNNN.png (empty for the single FFCC_CAPTURE_ROW capture)
std::vector<long long> g_capture_more;
std::string g_capture_dir;
long long g_captures_written = 0;
AuroraReadbackStream g_stream{};
bool g_capture_pending = false, g_capture_done = false;
int g_capture_tries = 0, g_capture_polls = 0;
uint32_t g_cap_w = 0, g_cap_h = 0;
long long g_cap_taken_row = -1;
constexpr u64 kCaptureKey = 0xFFCC0450ull;
// a key per capture: a readback stream keeps its last completed capture, so with one key a Get right
// after the next capture was requested would return the previous picture again (FFCC_CAPTURE_ROWS)
u64 capture_key() { return kCaptureKey | (u64(g_captures_written) << 32); }

// The per-field release table (a completion lands on the VI
// field where Dolphin's game observed it, measured from Dolphin's MEM1 at every field once per
// scenario): FFCC_LOAD_FIELDS="ROW:NTH:FIELD[,...]" (tools/port/run.py, from
// emu/corpus/<scenario>/load_fields.toml): the NTH DVD command issued in frame ROW (0-based)
// completes at field FIELD. Reads no reference hook sees (issued and completed inside a stall
// row) otherwise complete at the next field, ahead of Dolphin's. status load_replay_field_table.
// An entry is keyed by the port's own numbering of the row's DVD commands, so a port change that adds or drops a
// command before it in the row moves the key off its read (the sound replay dropped a sound
// file's read in mp2_dungeon's stall row 2878, and its last read's entry, nth 38, matched nothing): every entry
// reports whether it was applied (`applied`), and every table row how many commands it issued
// (status load_replay_field_rows "ROW:N", load_replay_field_missed "ROW:NTH:why"; tools/port/corpus.py fails a
// scenario on a missed entry or a count the scenario's load_fields.toml does not name).
struct FieldRelease { long long row; int nth; uint32_t field; long long ticks; };
std::vector<FieldRelease> g_field_table;       // read-only after init (tools/p6/state_census.py checks it)
// Each table entry's run state, by the entry's index, sized once at init: whether it was
// applied (1) or came too late (2), serialized in section held; and its done-replay override, the entry a held
// command points at (done_entry_index: -2-i). A slot per entry, so the index a snapshot saves names the same slot
// on every replay: the held section saved the override's position in a grow-only deque, a replay after a
// rollback pushed the same override again at the next position, and the held digest differed (mp4_field/
// same: 8 of 560 replayed fields). Slot i is written only from entry i and the done table's (read-only) entry.
struct FieldState { int applied; DoneEntry over; };
std::vector<FieldState> g_field_state;
std::map<long long, int> g_field_row_issued;   // the table's rows: DVD commands issued in each
long long g_issue_row = -2;
int g_issue_nth = 0;
long long g_field_released = 0, g_tick_released = 0;

// An entry "ROW:NTH:FIELD+TICKS": the completion lands TICKS virtual ticks after field FIELD's
// boundary, inside the field, delivered from an OSAlarm (port_irq_deliver_now).
struct TickRelease {
    OSAlarm alarm;  // first: the handler's OSAlarm* is the TickRelease*
    uint32_t seq;
    bool used;
};
TickRelease g_tick_rel[16];

void on_tick_release(OSAlarm* a, OSContext*) {
    TickRelease* t = reinterpret_cast<TickRelease*>(a);
    const uint32_t id = port_dvd_irq_id(t->seq);
    if (id && port_irq_deliver_now(id)) ++g_tick_released;
    t->used = false;
}

// The recorded completions (port/runtime/dvd_done.h has the rules): FFCC_DVD_REPLAY=path,
// the scenario's dvd_log.bin (tools/corpus/dvd_log.py, from the oracle's DVD log; tools/port/run.py passes it beside
// its reference). A command the table keys (its frame and its index there, the length checked) is held until the
// poll rule or the time rule delivers it; the busy-run hold, the next-field default and load_fields.toml's entries
// are then not consulted for it. Judged as applied (status dvd_replay_*, tools/port/corpus.py dvd_replay_problems):
// every frame the run finished issued the table's count of commands, every keyed command's length was the table's,
// and none was delivered by force (a wait the oracle's game never made).
DoneTable g_done;
bool g_done_on = false;
struct DoneHeld {
    uint32_t seq;
    const DoneEntry* e;
    long long poll_frame;   // the frame `polls` counts in
    uint32_t polls;         // busy polls in poll_frame
    int alarm;              // its g_done_alarm slot, -1 none
    bool deferred;          // the time rule fired before the observation's frame
};
std::map<const void*, DoneHeld> g_done_held;   // by command block: one command in flight per block
struct DoneAlarm {
    OSAlarm alarm;   // first: the handler's OSAlarm* is the DoneAlarm*
    const void* block;
    bool used;
};
DoneAlarm g_done_alarm[32];
long long g_done_issue_row = -2;   // the done replay's own numbering (a soft reset keeps the frame's count going,
int g_done_nth = 0;                // as the oracle's log does)
std::map<long long, int> g_done_issued;       // the table's frames: commands the port issued in each
long long g_done_matched = 0, g_done_by_poll = 0, g_done_by_time = 0, g_done_deferred = 0, g_done_forced = 0;
long long g_done_unkeyed = 0, g_done_unknown = 0;
std::vector<std::string> g_done_bad;          // "ROW:NTH:why" (the first 32)
DoneEntry g_done_skewed{};                    // FFCC_LOAD_REPLAY_SKEW under the done replay (the control): the
                                              // first command the oracle's game saw in a later frame, N frames later
long long g_done_overridden = 0;               // the overrides (g_field_state's) a command took
// The table numbers CFile's reads only (the game's file queue: CFile::Read and CFile::kick, the call sites the oracle's
// log records): the title movie's player (THPSimple) reads on its own, synchronously on the port where the console's
// were asynchronous (game/patches/src/THPSimple.cpp.patch), so its commands are neither side's numbers.
bool g_done_cfile_next = false;
long long g_done_other = 0;

void done_note_bad(long long row, int nth, const char* why) {
    if (g_done_bad.size() >= 32) return;
    char s[96];
    std::snprintf(s, sizeof s, "%lld:%d:%s", row, nth, why);
    g_done_bad.push_back(s);
}

void done_deliver(const void* block, long long* counter) {
    auto it = g_done_held.find(block);
    if (it == g_done_held.end()) return;
    DoneHeld h = it->second;
    g_done_held.erase(it);
    if (h.alarm >= 0) {
        OSCancelAlarm(&g_done_alarm[h.alarm].alarm);
        g_done_alarm[h.alarm].used = false;
    }
    const uint32_t id = port_dvd_irq_id(h.seq);
    if (id && port_irq_deliver_now(id)) ++*counter;
}

void on_done_alarm(OSAlarm* a, OSContext*) {
    DoneAlarm* t = reinterpret_cast<DoneAlarm*>(a);
    t->used = false;
    auto it = g_done_held.find(t->block);
    if (it == g_done_held.end()) return;
    it->second.alarm = -1;
    if (!done_time_delivers(*it->second.e, g_row)) {   // the oracle's game first saw it in a later frame
        it->second.deferred = true;
        ++g_done_deferred;
        return;
    }
    done_deliver(t->block, &g_done_by_time);
}

}  // namespace
// CSystem::ExecScenegraph's m_frameCounter++ (game/src/system.cpp, TARGET_PC): the end of game frame
// g_row, right before the next frame's CPad::Frame (the row hook). Measured on the oracle (N-W1;
// its trace hook moved to the store, USA 0x80021CA8, with DOLPHIN_TRACE_V1_PC): the
// store comes 36 CPU ticks (0.07 us) before the next row hook in every frame of mp2_town_talk (4,600
// rows), so the game's frame counter moves at the hook's phase in its field. The port's main thread
// reaches the store at the field's start (its frame's work takes no time) and the hook replay moved
// the clock only at the hook, so the JoyBus threads, which pace SendPpos by System.GetCounter() % 4, saw
// the new count a median 0.3 field early: their position cycle ran ~3.5 ms ahead of the oracle's and a
// GBA A reached the GameCube a frame early (mp2_town_talk row 3,239). With the GBA hook replay on,
// the next row's hook phase is applied here, when the port already stands in that row's field;
// FFCC_GBA_FRAME_END=0 leaves it to the hook (the control).
extern "C" void port_frame_end(void) {
    static const bool on = [] { const char* p = std::getenv("FFCC_GBA_FRAME_END"); return !(p && *p == '0'); }();
    if (!on || !g_load_on || !g_vclock_on || g_row < 0) return;
    const long long next = g_row + 1;
    if (size_t(next) >= g_ref.rows() || port_vi_fields() != g_ref.vi[size_t(next)]) return;
    // status gba_frame_end {applied}: the frame_end_off control proves by it that the replay ran in the
    // scenario's own run and not in the control's
    ffcc::status::count("gba_frame_end", "applied");
    port_gba_row_hook(next);
}

namespace {
uint32_t on_release(uint32_t seq, void* block, void*) {
    const LoadSchedule::Decision d = g_sched.issue(int(g_row));
    char line[160];
    if (g_row != g_issue_row) { g_issue_row = g_row; g_issue_nth = 0; }
    const int nth = g_issue_nth++;
    {
        long long drow;   // FFCC_DIAG_LOG's rows: each DVD command as the release table numbers it (a discovery aid)
        if (port_diag_row(&drow))
            port_diag_printf("[dvd] %lld seq %u nth %d t=%lld thread %p\n", drow, seq, nth,
                             (long long)port_vtime_since_boot(), (void*)OSGetCurrentThread());
    }
    if (auto it = g_field_row_issued.find(g_row); it != g_field_row_issued.end()) ++it->second;
    const bool cfile = g_done_cfile_next;   // set by CFile right before its DVDReadAsyncPrio (file.cpp)
    g_done_cfile_next = false;
    if (g_done_on && !cfile) ++g_done_other;   // the movie player's reads (THPSimple): not the table's
    if (g_done_on && cfile) {
        if (g_row != g_done_issue_row) { g_done_issue_row = g_row; g_done_nth = 0; }
        const int dn = g_done_nth++;
        if (g_row <= g_done.last_frame()) ++g_done_issued[g_row];
        const DoneEntry* e = g_done.find(g_row, dn);
        const uint32_t len = block ? static_cast<const DVDCommandBlock*>(block)->length : 0;
        if (!e) {
            if (g_row <= g_done.last_frame()) {   // more commands than the oracle's frame had
                ++g_done_unkeyed;
                done_note_bad(g_row, dn, "no such command on the oracle");
            } else {
                ++g_done_unknown;                  // past the table: the default below
            }
        } else if (e->length != len) {
            char why[64];
            std::snprintf(why, sizeof why, "length %u, the oracle's %u", len, e->length);
            done_note_bad(g_row, dn, why);
        } else if (e->flags & (kDoneObserved | kDoneKnown)) {
            ++g_done_matched;
            if (g_skew_rows && !g_skew_done && (e->flags & kDoneObserved) && e->obs_frame > e->frame &&
                (g_skew_seq < 0 || uint32_t(g_skew_seq) == seq)) {
                g_skew_done = true;
                g_done_skewed = *e;
                g_done_skewed.obs_frame += g_skew_rows;
                g_done_skewed.flags = uint16_t(g_done_skewed.flags & ~kDoneKnown);   // no tick: the poll rule only
                e = &g_done_skewed;
                char s[64];
                std::snprintf(s, sizeof s, "%u@%lld:obs%d+%d", seq, g_row, int(e->obs_frame) - g_skew_rows, g_skew_rows);
                ffcc::status::set("load_replay_skewed", s);
            }
            DoneHeld h{seq, e, g_row, 0, -1, false};
            // a load_fields.toml entry on the same command overrides the time rule's tick: the hand-swept moments of
            // the GBA scenarios' stall rows put the completion where the oracle's game acted on it, after CPU time the
            // port's game does not take (the last read of a stall row: 1.5-2.3 fields after the drive finished)
            size_t oslot = SIZE_MAX;
            for (size_t i = 0; i < g_field_table.size(); ++i) {
                const FieldRelease& f = g_field_table[i];
                if (f.row != g_row || f.nth != nth) continue;
                if (port_vi_fields() >= f.field) { g_field_state[i].applied = 2; continue; }
                g_field_state[i].applied = 1;
                ++g_field_released;
                oslot = i;
            }
            if (oslot != SIZE_MAX) {   // the entry's own slot (FieldState): its index the same on every replay
                DoneEntry& o = g_field_state[oslot].over;
                o = *e;
                o.done_field = g_field_table[oslot].field;
                o.done_ticks = uint32_t(g_field_table[oslot].ticks);
                o.flags = uint16_t(o.flags | kDoneKnown);
                e = h.e = &o;
                ++g_done_overridden;
            }
            if (e->flags & kDoneKnown) {
                for (int k = 0; k < int(sizeof g_done_alarm / sizeof g_done_alarm[0]); ++k) {
                    DoneAlarm& t = g_done_alarm[k];
                    if (t.used) continue;
                    t.used = true;
                    t.block = block;
                    h.alarm = k;
                    OSCreateAlarm(&t.alarm);
                    const OSTime epoch = port_virtual_ticks() - port_vtime_since_boot();
                    OSTime when = epoch + int64_t(e->done_field) * kFieldTicks + e->done_ticks;
                    if (when <= port_virtual_ticks()) when = port_virtual_ticks() + 1;   // already past: at once
                    OSSetAbsAlarm(&t.alarm, when, on_done_alarm);
                    break;
                }
            }
            g_done_held[block] = h;
            std::snprintf(line, sizeof line, "%u@%lld:done%u+%u/obs%d.%u", seq, g_row, e->done_field, e->done_ticks,
                          int(e->obs_frame), e->obs_polls);
            if (g_schedule_log.size() < 512) g_schedule_log.push_back(line);
            return kHoldField;
        }
    }
    for (size_t i = 0; i < g_field_table.size(); ++i) {
        const FieldRelease& f = g_field_table[i];
        if (f.row != g_row || f.nth != nth) continue;
        if (port_vi_fields() >= f.field) {   // issued at or after its field: the table's moment already passed
            g_field_state[i].applied = 2;
            continue;
        }
        g_field_state[i].applied = 1;
        ++g_field_released;
        if (f.ticks > 0) {
            TickRelease* t = nullptr;
            for (TickRelease& c : g_tick_rel)
                if (!c.used) { t = &c; break; }
            if (t) {
                t->used = true;
                t->seq = seq;
                OSCreateAlarm(&t->alarm);
                const OSTime epoch = port_virtual_ticks() - port_vtime_since_boot();
                OSSetAbsAlarm(&t->alarm, epoch + int64_t(f.field) * kFieldTicks + f.ticks, on_tick_release);
                std::snprintf(line, sizeof line, "%u@%lld:field%u+%lld", seq, g_row, f.field, f.ticks);
                if (g_schedule_log.size() < 512) g_schedule_log.push_back(line);
                return kHoldField;
            }
        }
        std::snprintf(line, sizeof line, "%u@%lld:field%u", seq, g_row, f.field);
        if (g_schedule_log.size() < 512) g_schedule_log.push_back(line);
        return f.field;
    }
    if (d.kind == LoadSchedule::Unmatched) {
        ++g_unmatched;
        std::fprintf(stderr, "[port] load replay: DVD command %u issued in frame %lld is past the reference's %d rows: "
                             "released at the next field\n", seq, g_row, g_sched.rows());
        std::snprintf(line, sizeof line, "%u@%lld:unmatched", seq, g_row);
    } else if (d.kind == LoadSchedule::Default || d.release_frame <= g_row) {
        ++g_default_count;
        std::snprintf(line, sizeof line, "%u@%lld:next", seq, g_row);
    } else {
        ++g_held_count;
        int rel = d.release_frame;
        // the control (FFCC_LOAD_REPLAY_SKEW=N[@SEQ]): one held completion (command SEQ, else
        // the first held one) is released N rows after its reference row; the corpus check must
        // catch it.
        if (g_skew_rows && !g_skew_done && (g_skew_seq < 0 || uint32_t(g_skew_seq) == seq)) {
            g_skew_done = true;
            rel += g_skew_rows;
            char s[64];
            std::snprintf(s, sizeof s, "%u@%lld:frame%d+%d", seq, g_row, d.release_frame, g_skew_rows);
            ffcc::status::set("load_replay_skewed", s);
        }
        g_held[seq] = Held{seq, rel, false, block};
        std::snprintf(line, sizeof line, "%u@%lld:frame%d", seq, g_row, rel);
        if (g_schedule_log.size() < 512) g_schedule_log.push_back(line);
        return kHoldField;
    }
    if (g_schedule_log.size() < 512) g_schedule_log.push_back(line);
    return 0;
}

// At row r's hook: every held completion whose frame is r goes out at the next field boundary.
// Chained release (FFCC_LOAD_REPLAY_CHAIN, default on): CFile reads its queue one handle at a
// time (CFile::kick: one DVDReadAsyncPrio per handle, the next only after the last completed), so a
// reference busy run [a, b] often covers several reads, while the schedule only knows the run's end.
// Holding the first read to b - lead pushed the queue's later reads past b (menus row 674: commands
// 59 and 60 issued after the run). So a held completion is released at the next field as soon as
// another handle waits behind it in the queue; only the run's last read is held to b - lead.
void release_due(long long row) {
    bool chain = g_chain_on && g_queue_probe && g_queue_probe() > 0;  // the oldest held one only
    for (auto& [seq, h] : g_held) {
        if (h.released) continue;
        if (h.release_frame > row) {
            if (!chain) continue;
            chain = false;
            ++g_chained;
        }
        const uint32_t id = port_dvd_irq_id(seq);
        if (id) port_irq_set_release(id, port_vi_fields() + 1);
        h.released = true;
    }
}

void vclock_align(long long row) {
    if (row < 0 || size_t(row) >= g_ref.rows()) return;
    const uint32_t target = g_ref.vi[size_t(row)];
    const uint32_t cur = port_vi_fields();
    if (cur < target) {
        const int64_t need = int64_t(target) * kFieldTicks - port_vtime_since_boot();
        if (need > 0) {
            port_vtime_advance(need);
            g_vclock_advanced += target - cur;
        }
    } else if (cur > target) {
        ++g_vclock_ahead_rows;
        if (cur - target > g_vclock_max_ahead) g_vclock_max_ahead = cur - target;
    }
    // A stall row: Dolphin's row r+1 comes more than 2 fields after row r when frame r
    // loaded synchronously. Those fields pass inside frame r, before its CGraphic::Flip, which
    // then ends one field before the next hook. Measured in Dolphin MEM1 dumps of the title boot:
    // Flip 0 ended at retrace 122 (VI 132) with hook 1 at VI 133, then m_frameRateOver = 0 and
    // m_lastRetraceCount = VI - 10 every row. Brought up only at hook r+1, the port's Flip saw a
    // 27-field gap, set m_frameRateOver, skipped its VIWaitForRetrace, and every later row's 2-field
    // alignment kept it there (no retrace wait, so no Aurora frame end either). The stall is now
    // applied at frame r's first VI read on the game thread: up to vi[r+1] - 1.
    g_stall_target = 0;
    if (size_t(row) + 1 < g_ref.rows()) {
        const uint32_t next = g_ref.vi[size_t(row) + 1];
        if (next > target + 2) {
            g_stall_target = next - 1;
            g_stall_thread = OSGetCurrentThread();
        }
    }
}

// port/sdk's VI read hook: VIGetRetraceCount / VIWaitForRetrace on the thread that ran the row's
// hook, once per stall row.
void on_vi_read() {
    if (!g_stall_target || OSGetCurrentThread() != g_stall_thread) return;
    const uint32_t t = g_stall_target;
    g_stall_target = 0;
    const uint32_t cur = port_vi_fields();
    if (cur >= t) return;
    const int64_t need = int64_t(t) * kFieldTicks - port_vtime_since_boot();
    if (need > 0) {
        port_vtime_advance(need);
        g_vclock_stall_fields += t - cur;
        ++g_vclock_stall_rows;
    }
}

std::string g_card_file;   // what mount_card mounted (card_file())
int g_card_hold = 0;       // FFCC_CARD_ASYNC_HOLD: 1 drain (a drain releases the held image), 2 exit (never)

// A drain releases card_tests' hold (FFCC_CARD_ASYNC_HOLD=drain); the hold "exit" stays.
void release_card_hold() {
    if (g_card_hold == 1) aurora_card_set_async_test_delay(0);
}

void mount_card(const std::string& user_dir) {
    // Aurora patch 0009 writes raw card images on a worker thread. Its own path
    // copies the whole 16 MiB image to a temp file, flushes and renames it on the game thread at
    // every write op: 54-71 ms per op in save_write at 4K (FFCC_SAMPLE: ~85% FlushFileBuffers).
    // Every CARD call still returns what it returns synchronously; only the disk write moves.
    // FFCC_CARD_SYNC=1 keeps Aurora's synchronous writes (the control). card_finish() drains it.
    const bool async = !env("FFCC_CARD_SYNC");
    aurora_card_set_async(async);
    // card_tests only: the worker holds each image this long, so an exit right after a write finds it
    // still pending (with FFCC_CARD_NO_DRAIN, the control, the write must then be missing).
    // FFCC_CARD_ASYNC_HOLD=drain holds it until a drain starts (card_finish, card_crash_flush release it);
    // =exit until the process ends (no drain can finish: the bound case). A wall-clock hold raced the game
    // to the exit row, which a loaded machine lost (the control "not caught").
    if (const char* d = env("FFCC_CARD_ASYNC_DELAY_MS")) aurora_card_set_async_test_delay(uint32_t(std::atoi(d)));
    if (const char* h = env("FFCC_CARD_ASYNC_HOLD")) {
        g_card_hold = !std::strcmp(h, "exit") ? 2 : !std::strcmp(h, "drain") ? 1 : 0;
        if (g_card_hold) aurora_card_set_async_test_delay(0xFFFFFFFFu);
        ffcc::status::set("card_async_hold", h);
    }
    ffcc::status::set("card_writes", async ? "async" : "sync");
    const char* card = env("FFCC_CARD");
    if (!card) {
        ffcc::status::set("card", "none");
        return;
    }
    // Aurora's CARDInit (lib/dolphin/card.cpp) mounts <userPath>/MemoryCard{A,B}.<region>.raw when
    // the load type is CARD_RAWIMAGE; region USA for the game id GCCE. The copy is the run's own:
    // the game's writes never reach FFCC_CARD.
    // FFCC_CARD_DIR (an online session's <user>/online/session, port/p6/netcli.cpp) is where the
    // copy goes and where Aurora mounts it from (patch 0055), so the run never writes FFCC_CARD's file
    // or anything else in the user dir. Unset: the user dir, as before.
    std::string dir = user_dir;
    if (const char* cd = env("FFCC_CARD_DIR")) {
        dir = cd;
        for (size_t i = 1; i <= dir.size(); ++i)   // every missing level (DIR may be nested)
            if (i == dir.size() || dir[i] == '/' || dir[i] == '\\') CreateDirectoryA(dir.substr(0, i).c_str(), nullptr);
        if (!aurora_card_set_dir(dir.c_str())) {
            std::fprintf(stderr, "[port] FFCC_CARD_DIR %s: the card was already initialised\n", cd);
            ffcc::status::set("card", "dir_failed");
            return;
        }
        ffcc::status::set("card_dir", cd);
    }
    const std::string dst = dir + FFCC_SEP "MemoryCardA.USA.raw";
    auto full = [](const char* p) {
        char b[1024];
        const DWORD n = GetFullPathNameA(p, sizeof b, b, nullptr);
        std::string s = n && n < sizeof b ? std::string(b, n) : std::string(p);
        for (char& ch : s) ch = ch == '/' ? '\\' : (ch >= 'A' && ch <= 'Z') ? char(ch + 32) : ch;   // MSL owns tolower
        return s;
    };
    // the user's one save for single player and online: FFCC_CARD may name a .gci, the
    // single-player save (<user>/USA/Card A/01-GCCE-FFCC.gci, port/p6/netcli.cpp's default online). The run's raw
    // card is then built from it (savefile::card_from_gci: card.py's build, the same bytes on every machine), a blank
    // one when the file isn't there yet (a player with no save); the .gci itself is only read
    const size_t clen = std::strlen(card);
    if (clen > 4 && (!std::strcmp(card + clen - 4, ".gci") || !std::strcmp(card + clen - 4, ".GCI"))) {
        ffcc::savefile::Bytes gci, img;
        const bool have = ffcc::savefile::read_file(card, gci);
        std::string why;
        if (!ffcc::savefile::card_from_gci(have ? &gci : nullptr, img, &why) || !ffcc::savefile::write_file_atomic(dst, img)) {
            std::fprintf(stderr, "[port] FFCC_CARD %s: no card made from it (%s)\n", card, why.empty() ? "write failed" : why.c_str());
            ffcc::status::set("card", "gci_failed");
            return;
        }
        ffcc::status::set("card_from_gci", have ? "save" : "none (a blank card)");
        ffcc::status::set("card_built_hash", ffcc::savefile::hex64(ffcc::savefile::fnv64(img)).c_str());
        g_card_file = dst;
        CARDSetLoadType(CARD_RAWIMAGE);
        ffcc::status::set("card", dst.c_str());
        ffcc::status::set("card_source", card);
        std::printf("[port] card: %s mounted in slot A as %s (built from the save%s)\n", card, dst.c_str(), have ? "" : ": none yet, blank");
        return;
    }
    // mounted in place (FFCC_CARD is DIR's own card: the control, the build before the session copy)
    const bool in_place = full(card) == full(dst.c_str());
    if (in_place) ffcc::status::set("card_in_place", 1LL);
    if (!in_place && !CopyFileA(card, dst.c_str(), FALSE)) {
        std::fprintf(stderr, "[port] FFCC_CARD %s: copy to %s failed (error %lu)\n", card, dst.c_str(), GetLastError());
        ffcc::status::set("card", "copy_failed");
        return;
    }
    SetFileAttributesA(dst.c_str(), FILE_ATTRIBUTE_NORMAL);
    g_card_file = dst;
    CARDSetLoadType(CARD_RAWIMAGE);
    ffcc::status::set("card", dst.c_str());
    ffcc::status::set("card_source", card);
    std::printf("[port] card: %s mounted in slot A as %s\n", card, dst.c_str());
}

void (*g_capture_hook)(long long) = nullptr;   // (net.cpp)

void try_capture() {
    if (g_capture_row < 0 || g_capture_pending || g_capture_done || g_row < g_capture_row) return;
    if (!g_stream) g_stream = AuroraReadbackCreateStream();
    u32 w = 0, h = 0;
    if (AuroraReadbackCaptureColor(g_stream, capture_key(), &w, &h)) {
        g_capture_pending = true;
        g_cap_w = w;
        g_cap_h = h;
        g_cap_taken_row = g_row;
        if (g_capture_hook) g_capture_hook(g_capture_row);
    } else if (++g_capture_tries >= 8) {
        g_capture_done = true;
        ffcc::status::set("capture_error", "AuroraReadbackCaptureColor refused 8 times");
    }
}

void poll_capture() {
    if (!g_capture_pending || g_capture_done) return;
    ++g_capture_polls;
    std::vector<uint8_t> rgba(size_t(g_cap_w) * g_cap_h * 4);
    AuroraReadbackDest dest{capture_key(), rgba.data(), u32(rgba.size()), GX_FALSE};
    if (!AuroraReadbackGet(g_stream, &dest, 1) || !dest.found) return;
    // widescreen: the picture at its own shape, 448 rows high (16:9: 796x448); else 640x448 as ever
    const float wsa = ffcc::p5::widescreen_aspect();
    const uint32_t cw = wsa > 0.0f ? uint32_t(kCaptureH * wsa + 0.5f) : kCaptureW;
    // FFCC_CAPTURE_NATIVE=1 (picture_tests at an internal resolution above 1x does its own
    // downscale and checks the size): the PNG at the EFB's own size; else box-resampled as above
    static const bool native = env("FFCC_CAPTURE_NATIVE") && !std::strcmp(env("FFCC_CAPTURE_NATIVE"), "1");
    const uint32_t ow = native ? g_cap_w : cw, oh = native ? g_cap_h : kCaptureH;
    const std::vector<uint8_t> rgb = resample_rgb(rgba.data(), g_cap_w, g_cap_h, g_cap_w * 4, ow, oh);
    const bool ok = write_png_rgb(g_capture_png.c_str(), rgb.data(), ow, oh);
    g_capture_done = true;
    g_capture_pending = false;
    char size[32];
    std::snprintf(size, sizeof size, "%ux%u", g_cap_w, g_cap_h);
    ffcc::status::set("capture_size", size);
    ffcc::status::set("capture_row", g_cap_taken_row);
    ffcc::status::set("capture_polls", g_capture_polls);
    if (!ok) ffcc::status::set("capture_error", "PNG write failed");
    if (ok) {
        ++g_captures_written;
        if (!g_capture_dir.empty()) {
            char item[64];
            std::snprintf(item, sizeof item, "%lld:%lld", g_capture_row, g_cap_taken_row);
            ffcc::status::push("capture_rows_taken", item);   // asked:taken
            ffcc::status::set("captures_written", g_captures_written);
        }
    }
    // FFCC_CAPTURE_ROWS: the next row (a row already passed while this readback was pending is
    // taken at the next present, and its taken row says so)
    if (!g_capture_more.empty()) {
        g_capture_row = g_capture_more.front();
        g_capture_more.erase(g_capture_more.begin());
        char name[48];
        std::snprintf(name, sizeof name, FFCC_SEP "row%06lld.png", g_capture_row);
        g_capture_png = g_capture_dir + name;
        g_capture_done = false;
        g_capture_tries = 0;
        g_capture_polls = 0;
    }
}

}  // namespace

const std::string& card_file() { return g_card_file; }

void card_crash_flush() {
    if (env("FFCC_CARD_NO_DRAIN")) {   // the control of card_tests' exit tests
        ffcc::status::set("card_crash_flush", "skipped");
        return;
    }
    // FFCC_CARD_CRASH_DRAIN_MS: the bound for a test (card_tests (g): a hang guard for the case that the drain
    // waits, a short one for the case that the bound holds); the product's is kCardCrashDrainMs
    release_card_hold();   // an atomic store: safe in the crash hook
    const char* b = env("FFCC_CARD_CRASH_DRAIN_MS");
    const unsigned bound = b ? unsigned(std::max(0, std::atoi(b))) : kCardCrashDrainMs;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    const bool ok = aurora_card_flush_for(bound);
    QueryPerformanceCounter(&t1);
    ffcc::status::set("card_crash_flush", ok ? "ok" : "timeout");
    ffcc::status::set("card_crash_flush_ms", (long long)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart));
    ffcc::status::set("card_crash_flush_bound_ms", (long long)bound);
}

void card_finish() {
    if (env("FFCC_CARD_NO_DRAIN")) {
        ffcc::status::set("card_async_drain", "skipped");
        return;
    }
    release_card_hold();
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    AuroraCardWriteStats st{};
    const bool ok = aurora_card_flush(&st);
    QueryPerformanceCounter(&t1);
    ffcc::status::set("card_async_ok", ok ? 1LL : 0LL);
    ffcc::status::set("card_async_images", (long long)st.images);
    ffcc::status::set("card_async_errors", (long long)st.errors);
    ffcc::status::set("card_async_pending", (long long)st.pending);
    ffcc::status::set("card_async_max_us", (long long)(st.max_ms * 1000.0));
    ffcc::status::set("card_async_total_us", (long long)(st.total_ms * 1000.0));
    ffcc::status::set("card_async_flush_us", (long long)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
}

long long g_overrun_count = 0, g_overrun_max = 0;   // the Goblin Wall would-overrun copies
long long g_bbcopy_count = 0, g_bbcopy_max = 0;     // every GetBackBufferRect copy

void set_row_source(RowSource source) { g_source = source; }
void set_file_queue_probe(QueueProbe probe) { g_queue_probe = probe; }
void set_row_action(RowAction action) { g_row_action = action; }
// trace v2's GBA-core block (rows.h GbaRowSource): registered by the port's GBA layer
GbaRowSource g_gba_row_source = nullptr;
void set_gba_row_source(GbaRowSource source) { g_gba_row_source = source; }
GbaRowSource gba_row_source() { return g_gba_row_source; }

// CFlat.m_stackStorage on the GameCube: measured in a Dolphin 2609b MEM1 dump of the title
// scenario (row 300, VI 1193): 0x80928A80, allocated once by CFlatRuntime::Init (cflat_runtime.cpp)
// in the boot's fixed allocation order; that dump's objects recompute the reference's vm_crc
// 0x2123d71d, and moving every m_id by 0x1000 changes it.
constexpr uint32_t kVmStackGcBase = 0x80928A80u;

uint32_t vm_stack_gc_base() {
    static const uint32_t base = [] {
        const char* v = env("FFCC_VM_STACK_GC_BASE");   // hex; "0" reports the port's own addresses
        return v ? uint32_t(std::strtoul(v, nullptr, 16)) : kVmStackGcBase;
    }();
    return base;
}
bool vm_log_wanted(uint32_t frame) {
    static const std::pair<long long, long long> range = [] {
        const char* v = env("FFCC_VM_LOG");   // FROM:TO (System frame counter), or one frame
        if (!v) return std::pair<long long, long long>{-1, -2};
        char* end = nullptr;
        const long long a = std::strtoll(v, &end, 10);
        const long long z = (end && *end == ':') ? std::strtoll(end + 1, nullptr, 10) : a;
        return std::pair<long long, long long>{a, z};
    }();
    return (long long)frame >= range.first && (long long)frame <= range.second;
}
bool vm_fop_wanted() {
    static const bool on = [] {
        const char* v = env("FFCC_VM_FOP");
        return v && *v && *v != '0';
    }();
    return on;
}
bool file_log_wanted(uint32_t frame) {
    static const std::pair<long long, long long> range = [] {
        const char* v = env("FFCC_FILE_LOG");   // FROM:TO (System frame counter), or one frame
        if (!v) return std::pair<long long, long long>{-1, -2};
        char* end = nullptr;
        const long long a = std::strtoll(v, &end, 10);
        const long long z = (end && *end == ':') ? std::strtoll(end + 1, nullptr, 10) : a;
        return std::pair<long long, long long>{a, z};
    }();
    return (long long)frame >= range.first && (long long)frame <= range.second;
}
void vm_log_line(const char* text) { std::fprintf(stderr, "[vm] %s\n", text); }
int heap_check_level() {
    static const int level = [] {
        const char* v = env("FFCC_HEAP_CHECK");   // row | alloc
        if (!v) return 0;
        return std::strcmp(v, "alloc") == 0 ? 2 : 1;
    }();
    return level;
}
int heap_fill_byte() {
    static const int fill = [] {
        const char* v = env("FFCC_HEAP_FILL");   // off | XX (hex byte); unset: off (the console's allocator)
        int b = -1;
        if (v && std::strcmp(v, "off") == 0) {
            b = -1;
        } else if (v) {
            char* end = nullptr;
            const long x = std::strtol(v, &end, 16);
            if (end && *end == 0 && end != v && x >= 0 && x <= 0xFF) b = int(x);
        }
        char text[8];
        std::snprintf(text, sizeof text, b < 0 ? "off" : "%02x", b);
        ffcc::status::set("heap_fill", text);
        return b;
    }();
    return fill;
}
bool heap_walk_wanted(long long row) {
    static const std::vector<std::pair<long long, long long>> ranges = [] {
        std::vector<std::pair<long long, long long>> out;   // ROW, FROM:TO, comma-separated
        const char* v = env("FFCC_HEAP_WALK");
        while (v && *v) {
            char* end = nullptr;
            const long long a = std::strtoll(v, &end, 10);
            if (end == v) break;
            long long z = a;
            if (*end == ':') z = std::strtoll(end + 1, &end, 10);
            out.push_back({a, z});
            if (*end != ',') break;
            v = end + 1;
        }
        return out;
    }();
    for (const auto& r : ranges)
        if (row >= r.first && row <= r.second) return true;
    return false;
}
bool heap_model_on() {
    static const bool on = [] {
        const char* v = env("FFCC_HEAP_MODEL");   // 0: off; default on
        const bool o = !(v && std::strcmp(v, "0") == 0);
        ffcc::status::set("heap_model", o ? "on" : "off");
        return o;
    }();
    return on;
}
const char* heap_model_stages() {
    static const char* v = env("FFCC_HEAP_MODEL_STAGES");   // a|b: model these stages instead of kStages
    return v;
}
long long heap_plant_row() {
    static const long long row = [] {
        const char* v = env("FFCC_PLANT");   // heap_read[:ROW]
        if (!v || std::strncmp(v, "heap_read", 9) != 0) return -1LL;
        return v[9] == ':' ? std::strtoll(v + 10, nullptr, 10) : 300LL;
    }();
    return row;
}
bool heap_log_wanted() {
    static const bool on = [] { const char* v = env("FFCC_HEAP_LOG"); return v && std::strcmp(v, "0") != 0; }();
    return on;
}
void heap_model_line(const char* text) { std::fprintf(stderr, "[heaplog] %s\n", text); }
long long heap_check_row() { return g_row; }
void heap_walk_line(const char* text) { std::fprintf(stderr, "[heapwalk] %s\n", text); }
void heap_log_line(const char* text) {
    std::fprintf(stderr, "[heap] %s\n", text);
    std::fflush(stderr);
}
long long current_row() { return g_row; }
void set_capture_hook(void (*hook)(long long row)) { g_capture_hook = hook; }

// port/p6/state.cpp: the load replay's held completions as a snapshot section, serialized (the
// std::map is never restored raw: the design notes). Every container of this file the game's path reads or the
// run's judging counts goes here: the load replay's held map, the done replay's held
// commands (the g_done_held: left out, a restore lost a held read, and the game waited on it for ever: the
// probe hung at dungeon row 70) and the per-frame issue counts both judge by (a replayed frame counted twice).
// tools/p6/state_census.toml [containers] names each container of the file and where it goes.
namespace {
struct HeldRec {   // a Held, field by field (the struct's padding is never in the blob: a digest reads every byte)
    uint32_t seq;
    int32_t release_frame;
    uint32_t released;
    uint32_t pad;
    uint64_t block;
};
struct DoneHeldRec {   // a DoneHeld with its entry as an index (the table's, -1 the skewed one, -2-i entry i's override)
    uint64_t block;
    uint32_t seq;
    int32_t entry;
    int64_t poll_frame;
    uint32_t polls;
    int32_t alarm;
    uint32_t deferred;
    uint32_t pad;
};
struct CountRec { int64_t key; int64_t n; };
template <class T>
void put(std::vector<uint8_t>& out, const T& v) {
    const size_t o = out.size();
    out.resize(o + sizeof(T));
    std::memcpy(out.data() + o, &v, sizeof(T));
}
template <class T>
bool get(const uint8_t* p, size_t n, size_t& o, T& v) {
    if (o + sizeof(T) > n) return false;
    std::memcpy(&v, p + o, sizeof(T));
    o += sizeof(T);
    return true;
}
int32_t done_entry_index(const DoneEntry* e) {
    if (e == &g_done_skewed) return -1;
    if (!g_done.entries.empty() && e >= g_done.entries.data() && e < g_done.entries.data() + g_done.entries.size())
        return int32_t(e - g_done.entries.data());
    for (size_t i = 0; i < g_field_state.size(); ++i)   // the field table entry's own slot: the same on every replay
        if (&g_field_state[i].over == e) return -2 - int32_t(i);
    return INT32_MIN;
}
const DoneEntry* done_entry_at(int32_t i) {
    if (i == -1) return &g_done_skewed;
    if (i >= 0) return size_t(i) < g_done.entries.size() ? &g_done.entries[size_t(i)] : nullptr;
    const size_t k = size_t(-2 - int64_t(i));   // g_field_state is sized once at init
    return i != INT32_MIN && k < g_field_state.size() ? &g_field_state[k].over : nullptr;
}
void put_counts(std::vector<uint8_t>& out, const std::map<long long, int>& m) {
    put(out, uint32_t(m.size()));
    for (const auto& [k, v] : m) put(out, CountRec{k, v});
}
bool get_counts(const uint8_t* p, size_t n, size_t& o, std::map<long long, int>& m) {
    uint32_t c = 0;
    if (!get(p, n, o, c)) return false;
    m.clear();
    for (uint32_t i = 0; i < c; ++i) {
        CountRec r;
        if (!get(p, n, o, r)) return false;
        m[r.key] = int(r.n);
    }
    return true;
}
}  // namespace

// The section: the held map, the done replay's held commands, the two issue counts, each field table entry's
// applied state, and the FFCC_RAND_SET / FFCC_WRITES lists' done flags (run state of tables loaded at startup,
// which state_census.toml had called read_only; one byte per entry, counted). Every part counted, so a restore
// knows the format's end: it returns the bytes it read (port/p6/rb_section.h).
void writes_done_save(std::vector<uint8_t>& out);   // with the write lists, below
bool writes_done_restore(const uint8_t* p, size_t n, size_t& o);
void rb_held_save(std::vector<uint8_t>& out) {
    out.clear();
    put(out, uint32_t(g_held.size()));
    for (auto& [seq, h] : g_held)
        put(out, HeldRec{h.seq, int32_t(h.release_frame), h.released ? 1u : 0u, 0u, uint64_t(uintptr_t(h.block))});
    put(out, uint32_t(g_done_held.size()));
    for (auto& [blk, h] : g_done_held)
        put(out, DoneHeldRec{uint64_t(uintptr_t(blk)), h.seq, done_entry_index(h.e), h.poll_frame, h.polls, h.alarm,
                             h.deferred ? 1u : 0u, 0u});
    put_counts(out, g_done_issued);
    put_counts(out, g_field_row_issued);
    put(out, uint32_t(g_field_state.size()));
    for (const FieldState& f : g_field_state) put(out, uint8_t(f.applied));
    writes_done_save(out);
}
size_t rb_held_restore(const uint8_t* p, size_t n) {
    size_t o = 0;
    uint32_t c = 0;
    g_held.clear();
    if (!get(p, n, o, c)) return PORT_RB_SHORT;
    for (uint32_t i = 0; i < c; ++i) {
        HeldRec r;
        if (!get(p, n, o, r)) return PORT_RB_SHORT;
        g_held[r.seq] = Held{r.seq, int(r.release_frame), r.released != 0, reinterpret_cast<const void*>(uintptr_t(r.block))};
    }
    g_done_held.clear();
    if (!get(p, n, o, c)) return PORT_RB_SHORT;
    for (uint32_t i = 0; i < c; ++i) {
        DoneHeldRec r;
        if (!get(p, n, o, r)) return PORT_RB_SHORT;
        const DoneEntry* e = done_entry_at(r.entry);
        if (!e) {   // never: an entry the save named is gone (counted: the run's status shows it)
            ffcc::status::count("rb_done_held_lost", "entry");
            continue;
        }
        g_done_held[reinterpret_cast<const void*>(uintptr_t(r.block))] =
            DoneHeld{r.seq, e, r.poll_frame, r.polls, r.alarm, r.deferred != 0};
    }
    if (!get_counts(p, n, o, g_done_issued) || !get_counts(p, n, o, g_field_row_issued)) return PORT_RB_SHORT;
    if (!get(p, n, o, c)) return PORT_RB_SHORT;
    if (c != g_field_state.size()) {   // never: another run's table (counted, as a lost entry)
        ffcc::status::count("rb_done_held_lost", "field_table");
        return PORT_RB_SHORT;
    }
    for (FieldState& f : g_field_state) {
        uint8_t a = 0;
        if (!get(p, n, o, a)) return PORT_RB_SHORT;
        f.applied = a;
    }
    if (!writes_done_restore(p, n, o)) return PORT_RB_SHORT;
    return o;
}
// the flip of this section, its owner's: one more held completion, seq 0xFFFFFFF0, never released.
// state.cpp hand-copied the old record after the blob; the counted format never read it, and the flip changed
// nothing.
void rb_held_plant(std::string& where) {
    g_held[0xFFFFFFF0u] = Held{0xFFFFFFF0u, 1 << 30, false, nullptr};
    where = "planted entry (seq 0xFFFFFFF0)";
}

// The soft reset (port/main.cpp): the DVD completions still held were dropped with the reboot
// (port_sdk_soft_reset), so they are no longer the replay's; an in-frame stall in progress belongs
// to a thread that is gone. Rows, the pad replay and the reference go on.
void on_reboot() {
    long long dropped = 0;
    for (auto& [seq, h] : g_held)
        if (!h.released) {
            h.released = true;
            ++dropped;
        }
    g_stall_target = 0;
    g_stall_thread = nullptr;
    g_issue_row = -2;
    g_issue_nth = 0;
    // the done replay's held commands were dropped with the reboot too, their alarms with them (the reset emptied
    // the alarm queue without touching the alarms: unlinking one now would write through stale links)
    for (auto& [blk, h] : g_done_held) {
        if (h.alarm >= 0) {
            g_done_alarm[h.alarm].alarm.handler = nullptr;
            g_done_alarm[h.alarm].used = false;
        }
        ++dropped;
    }
    g_done_held.clear();
    ffcc::status::set("soft_reset_held_dropped", dropped);
}

void init(const std::string& user_dir) {
    mount_card(user_dir);
    ffcc::status::set("goblin_wall_overrun", 0LL);   // present in every status, crash or not
    ffcc::status::set("back_buffer_copies", 0LL);
    // the planted control: the vertex colour words loaded in x64 byte order again (gc_color32)
    if (const char* p = env("FFCC_PLANT"); p && !std::strcmp(p, "color_le")) {
        port_plant_color_le = 1;
        ffcc::status::set("plant_color_le", 1LL);
    }
    // the census of gc_color32's sites (calls, asymmetric words, first row; port/dm/gc_ptr.h)
    if (const char* p = env("FFCC_COLOR32_LOG"); p && p[0] == '1') {
        port_color32_row = [] { return current_row(); };
        port_color32_log = 1;
    }
    // the planted control: the full-screen shadow map in the main EFB (p_camera.cpp), clipped
    if (const char* p = env("FFCC_PLANT"); p && !std::strcmp(p, "shadow_efb")) {
        port_plant_shadow_efb = 1;
        ffcc::status::set("plant_shadow_efb", 1LL);
    }

    if (const char* rtc = env("FFCC_RTC_START")) {
        const long long start = std::atoll(rtc);
        port_vtime_set_epoch((start - kGcEpochUnix) * kTimerClock);
        ffcc::status::set("rtc_start", start);
    }

    if (const char* pad = env("FFCC_PAD_REPLAY")) {
        if (!g_pad.load(pad)) {
            std::fprintf(stderr, "[port] FFCC_PAD_REPLAY %s: %s\n", pad, g_pad.error.c_str());
            ffcc::status::set("pad_replay_error", g_pad.error.c_str());
        }
        g_pad_on = true;  // even a bad file: the host's pads are never read under replay
        ffcc::status::set("pad_replay_rows", (long long)g_pad.rows);
    }

    if (const char* ref = env("FFCC_LOAD_REPLAY")) {
        if (!g_ref.load(ref)) {
            std::fprintf(stderr, "[port] FFCC_LOAD_REPLAY %s: %s\n", ref, g_ref.error.c_str());
            ffcc::status::set("load_replay_error", g_ref.error.c_str());
        } else {
            const char* lead = env("FFCC_LOAD_REPLAY_LEAD");
            g_sched.init(g_ref.io_busy, lead ? std::atoi(lead) : 1);
            g_load_on = true;
            if (const char* t = env("FFCC_LOAD_FIELDS")) {
                for (const char* p = t; p && *p;) {
                    char* e = nullptr;
                    FieldRelease f{};
                    f.row = std::strtoll(p, &e, 10);
                    if (e && *e == ':') f.nth = int(std::strtol(e + 1, &e, 10));
                    if (e && *e == ':') f.field = uint32_t(std::strtoul(e + 1, &e, 10));
                    if (e && *e == '+') f.ticks = std::strtoll(e + 1, &e, 10);
                    if (f.field) {
                        g_field_table.push_back(f);
                        g_field_row_issued.emplace(f.row, 0);
                    }
                    p = e && *e == ',' ? e + 1 : nullptr;
                }
            }
            g_field_state.assign(g_field_table.size(), FieldState{});   // once: the slots' addresses never move
            if (const char* dr = env("FFCC_DVD_REPLAY")) {   // the recorded completions (dvd_done.h)
                if (!g_done.load(dr)) {
                    std::fprintf(stderr, "[port] FFCC_DVD_REPLAY %s: %s\n", dr, g_done.error.c_str());
                    ffcc::status::set("dvd_replay_error", g_done.error.c_str());
                } else {
                    g_done_on = true;
                    ffcc::status::set("dvd_replay_entries", (long long)g_done.entries.size());
                }
            }
            if (const char* sk = env("FFCC_LOAD_REPLAY_SKEW")) {
                char* end = nullptr;
                g_skew_rows = int(std::strtol(sk, &end, 10));
                if (end && *end == '@') g_skew_seq = std::strtoll(end + 1, nullptr, 10);
                ffcc::status::set("load_replay_skew", sk);
            }
            const char* ch = env("FFCC_LOAD_REPLAY_CHAIN");
            g_chain_on = !(ch && !std::strcmp(ch, "0"));
            ffcc::status::set("load_replay_chain", g_chain_on ? "on" : "off");
            const char* vc = env("FFCC_VCLOCK");
            g_vclock_on = !(vc && !std::strcmp(vc, "free"));
            port_dvd_set_release_policy(on_release, nullptr);
            if (g_vclock_on) port_vi_set_read_hook(on_vi_read);
            const char* cl = env("FFCC_CARD_LATENCY");
            g_card_latency_on = !(cl && !std::strcmp(cl, "off"));
            ffcc::status::set("load_replay_rows", (long long)g_ref.rows());
            ffcc::status::set("load_replay_runs", (long long)g_sched.runs().size());
            ffcc::status::set("load_replay_lead", (long long)g_sched.lead());
        }
    }

    // the console's reset switch, from the movie (tools/port/run.py): virtual ticks since boot
    if (const char* t = env("FFCC_RESET_TAPS")) {
        long long n = 0;
        for (const char* p = t; p && *p;) {
            char* e = nullptr;
            const long long v = std::strtoll(p, &e, 10);
            if (e == p) break;
            port_sdk_add_reset_tap(v);
            ++n;
            p = (*e == ',') ? e + 1 : nullptr;
        }
        ffcc::status::set("reset_taps", n);
    }

    if (const char* r = env("FFCC_CAPTURE_ROW")) {
        g_capture_row = std::atoll(r);
        const char* png = env("FFCC_CAPTURE_PNG");
        g_capture_png = png ? png : "capture.png";
    } else if (const char* rs = env("FFCC_CAPTURE_ROWS")) {
        // FIX2 (tools/port/picture_tests.py): several rows in one run, "R1,R2,..." into
        // FFCC_CAPTURE_DIR/rowNNNNNN.png, each the same picture FFCC_CAPTURE_ROW would take
        std::vector<long long> rows;
        for (const char* p = rs; p && *p;) {
            char* e = nullptr;
            const long long v = std::strtoll(p, &e, 10);
            if (e == p) break;
            rows.push_back(v);
            p = (*e == ',') ? e + 1 : nullptr;
        }
        std::sort(rows.begin(), rows.end());
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
        const char* dir = env("FFCC_CAPTURE_DIR");
        g_capture_dir = dir ? dir : ".";
        if (!rows.empty()) {
            g_capture_row = rows.front();
            g_capture_more.assign(rows.begin() + 1, rows.end());
            char name[48];
            std::snprintf(name, sizeof name, FFCC_SEP "row%06lld.png", g_capture_row);
            g_capture_png = g_capture_dir + name;
        }
        ffcc::status::set("capture_rows_asked", (long long)rows.size());
    }
}

// headless runs (every run.py run) draw with blocking pipelines. Aurora's default skips a
// draw whose pipeline is still compiling, so a run's pictures depended on what the worker's
// pipeline cache held: the boss scenario's world map captured as the bare clear colour on a cold
// cache and drawn on a warm one, the dungeon's barrier half drawn (85). Pictures
// only; FFCC_DRAWS_BLOCKING=0/1 overrides (free play keeps the async default: no hitches).
bool draws_blocking() {
    static const int blocking = [] {
        const char* b = env("FFCC_DRAWS_BLOCKING");
        const char* h = env("FFCC_HEADLESS");
        const int on = b ? std::strcmp(b, "0") != 0 : (h && !std::strcmp(h, "1"));
        ffcc::status::set("draws_blocking", (long long)on);
        return on;
    }();
    return blocking != 0;
}

// before the game's first draw, not at the first frame hook. The game draws
// before its first pad read: CChara::makeFurTex (Mog's fur, 8 layers of 16,384 hairs as line strips
// and points, copied to a texture) runs at boot, so with blocking set only from frame() its draws
// were skipped while their pipelines compiled, 16,384-114,688 of them by the compile's timing
// (pipeline_skipped_draws, all "at row 0"), and the fur differed between identical runs.
// FFCC_DRAWS_BLOCKING_EARLY=0 restores the old order (the control).
void draws_blocking_early() {
    const char* e = env("FFCC_DRAWS_BLOCKING_EARLY");
    const bool early = !(e && !std::strcmp(e, "0"));
    ffcc::status::set("draws_blocking_early", (long long)(early && draws_blocking()));
    if (early && draws_blocking()) {
        AuroraSetDrawsBlocking(true);
        AuroraGXSync();   // processed now: nothing the game's GXInit does to the FIFO can drop it
    }
}

// FFCC_RAND_SET=ROW:STATE[,ROW:STATE...] (a discovery aid, rng19: E7's RNG probe):
// MSL rand's state (rand.c's `next`) set to STATE (hex) at the top of game frame ROW, before row ROW
// is written, so row ROW's rng reads STATE and frame ROW draws from it. Each write is applied once
// and listed in the status's rand_set ("ROW:STATE"). Unset (the default), nothing happens.
// `done` is run state: serialized in section held (writes_done_save), so a rollback past ROW applies the
// write again in the replay, as the first pass did.
namespace {
struct RandWrite { long long row; uint32_t state; bool done; };
std::vector<RandWrite>& rand_writes() {
    static std::vector<RandWrite> writes = [] {
        std::vector<RandWrite> w;
        const char* v = env("FFCC_RAND_SET");
        while (v && *v) {
            char* end = nullptr;
            const long long r = std::strtoll(v, &end, 10);
            if (!end || *end != ':') break;
            const unsigned long s = std::strtoul(end + 1, &end, 16);
            w.push_back({r, uint32_t(s), false});
            if (!end || *end != ',') break;
            v = end + 1;
        }
        return w;
    }();
    return writes;
}
}  // namespace
void rand_set(long long row) {
    for (RandWrite& w : rand_writes()) {
        if (w.done || w.row != row) continue;
        port_msl_rand_restore(w.state);
        w.done = true;
        char s[48];
        std::snprintf(s, sizeof s, "%lld:%08x", w.row, w.state);
        ffcc::status::push("rand_set", s);
    }
}

// FFCC_WRITES=ROW:TARGET:VALUE[,...]: named game-state writes at the hook of row
// ROW, before the row is written, the oracle's DOLPHIN_WRITES (tools/dolphin/patches/writes.diff) at the
// same point. TARGET: `rand` (VALUE hex: MSL rand's `next`), `hpN` (party slot N's CCaravanWork m_hp,
// N 0-3), `mhpN` (Game.m_monWorkArr[N].m_hp, N 0-63); VALUE for hp/mhp a decimal or `max` (the work's own
// m_maxHp at the write). Parsed here; applied by game_rows.cpp's row action (port_writes_take), which
// lists each in the status's `writes` ("ROW:TARGET:VALUE" as written, or "...: absent"). Unset: nothing.
// the oracle's patches/evwrites.diff, pin 2609b-t8: `ewN` (m_gameWork.m_eventWork[N],
// s16), `efN` (m_eventFlags[N], u8), `el` (m_chaliceElement), VALUE decimal: the dungeon's progress as JP's
// state peek has it (kinds 6, 7, 8).
// the oracle's patches/bosswrites.diff, pin 2609b-t9: `mpcd` (meteo_2's boss work's
// m_coreDamage, the hit counter its phase 103 reads), VALUE decimal (kind 9); `mstN` (Game.m_monObjects[N] enters prg
// state VALUE as CGPrgObj::changeStat does, unless it is in it already; its own cancel/change hooks not run: the event's
// own state at JP's moment, kind 10); `mbgN` (that object's m_bgColMask &= ~VALUE, kind 11: with mpcd:0 and mstN,
// damagedFuncMeteoParasiteC's phase branch).
// the oracle's patches/poswrites.diff, pin 2609b-t7: `posN`, `rotN`, `velN`, party slot
// N's kinematic state (kinds 3, 4, 5), VALUE the floats' bits in hex separated by '/': posN X/Y/Z
// (m_worldPosition; the colliders moved by the same delta), rotN BASE/TARGET (m_rotBaseY, m_rotTargetY), velN
// X/Y/Z (m_groundHitOffset).
namespace {
struct NamedWrite { long long row; int kind; int index; unsigned value; int is_max; bool done; unsigned words[3]; };
std::vector<NamedWrite>& named_writes() {
    static std::vector<NamedWrite> writes = [] {
        std::vector<NamedWrite> w;
        const char* v = env("FFCC_WRITES");
        while (v && *v) {
            char* end = nullptr;
            NamedWrite n{std::strtoll(v, &end, 10), 0, 0, 0u, 0, false, {0u, 0u, 0u}};
            if (!end || *end != ':') break;
            const char* t = end + 1;
            if (!std::strncmp(t, "pos", 3) || !std::strncmp(t, "rot", 3) || !std::strncmp(t, "vel", 3)) {
                n.kind = t[0] == 'p' ? 3 : (t[0] == 'r' ? 4 : 5);
                if (n.kind == 3 && t[3] == 'C') {   // posC, the chalice object's position
                    n.index = 8;
                    end = const_cast<char*>(t + 4);
                } else {
                    n.index = int(std::strtol(t + 3, &end, 10));
                }
                if (!end || *end != ':' || n.index < 0 || (n.index >= 4 && n.index != 8)) break;
                const int count = n.kind == 4 ? 2 : 3;
                const char* q = end + 1;
                int got = 0;
                for (; got < count; ++got) {
                    n.words[got] = unsigned(std::strtoul(q, &end, 16));
                    if (end == q) break;
                    q = end + (got + 1 < count && *end == '/' ? 1 : 0);
                }
                if (got != count) break;
                w.push_back(n);
                if (*end != ',') break;
                v = end + 1;
                continue;
            }
            if (!std::strncmp(t, "ew", 2) || !std::strncmp(t, "ef", 2) || !std::strncmp(t, "el:", 3)) {
                // the dungeon's progress state, written as JP's (kinds 6-8)
                n.kind = t[1] == 'w' ? 6 : (t[1] == 'f' ? 7 : 8);
                if (n.kind == 8) {
                    end = const_cast<char*>(t + 2);
                } else {
                    n.index = int(std::strtol(t + 2, &end, 10));
                    if (!end || *end != ':' || n.index < 0 || n.index >= 256) break;
                }
                n.value = unsigned(std::strtol(end + 1, &end, 10));
                w.push_back(n);
                if (!end || *end != ',') break;
                v = end + 1;
                continue;
            }
            if (!std::strncmp(t, "mpcd:", 5)) {
                // meteo_2's boss's core-damage counter (MeteoParasiteCBossWork::m_coreDamage,
                // fed by addHp; its phase 103 starts on the hit that takes it to 50), written as JP's (kind 9)
                n.kind = 9;
                n.value = unsigned(std::strtol(t + 5, &end, 10));
                w.push_back(n);
                if (!end || *end != ',') break;
                v = end + 1;
                continue;
            }
            if (!std::strncmp(t, "mst", 3) || !std::strncmp(t, "mbg", 3)) {
                // monster work N's object enters prg state S as changeStat does (kind 10), or
                // its m_bgColMask &= ~VALUE (kind 11)
                n.kind = t[1] == 's' ? 10 : 11;
                n.index = int(std::strtol(t + 3, &end, 10));
                if (!end || *end != ':' || n.index < 0 || n.index >= 64) break;
                n.value = unsigned(std::strtol(end + 1, &end, 10));
                w.push_back(n);
                if (!end || *end != ',') break;
                v = end + 1;
                continue;
            }
            if (!std::strncmp(t, "rand:", 5)) {
                n.kind = 0;
                t += 4;
            } else if (!std::strncmp(t, "hp", 2) || !std::strncmp(t, "mhp", 3)) {
                n.kind = t[0] == 'h' ? 1 : 2;
                n.index = int(std::strtol(t + (n.kind == 1 ? 2 : 3), &end, 10));
                if (!end || *end != ':' || n.index < 0 || n.index >= (n.kind == 1 ? 4 : 64)) break;
                t = end;
            } else {
                break;
            }
            ++t;
            if (n.kind != 0 && !std::strncmp(t, "max", 3)) {
                n.is_max = 1;
                end = const_cast<char*>(t + 3);
            } else {
                n.value = unsigned(std::strtoul(t, &end, n.kind == 0 ? 16 : 10));
            }
            w.push_back(n);
            if (!end || *end != ',') break;
            v = end + 1;
        }
        return w;
    }();
    return writes;
}
}  // namespace

// The next not yet applied write of `row` (kind 0 rand, 1 hp, 2 mhp, 3 pos, 4 rot, 5 vel; words: the
// pos/rot/vel floats' bits), marked applied; 0 when none is left.
extern "C" int port_writes_take(long long row, int* kind, int* index, unsigned* value, int* is_max,
                                unsigned* words) {
    for (NamedWrite& w : named_writes()) {
        if (w.done || w.row != row) continue;
        w.done = true;
        *kind = w.kind;
        *index = w.index;
        *value = w.value;
        *is_max = w.is_max;
        for (int k = 0; k < 3; ++k) words[k] = w.words[k];
        return 1;
    }
    return 0;
}

// The two write lists' `done` flags in section held (state_census's read_only scan found both
// lists written at run time): each list counted, one byte per write
void writes_done_save(std::vector<uint8_t>& out) {
    auto put_flags = [&](auto& list) {
        const uint32_t n = uint32_t(list.size());
        const size_t o = out.size();
        out.resize(o + 4 + n);
        std::memcpy(out.data() + o, &n, 4);
        for (uint32_t i = 0; i < n; ++i) out[o + 4 + i] = list[i].done ? 1 : 0;
    };
    put_flags(rand_writes());
    put_flags(named_writes());
}
bool writes_done_restore(const uint8_t* p, size_t n, size_t& o) {
    auto get_flags = [&](auto& list) {
        uint32_t c = 0;
        if (o + 4 > n) return false;
        std::memcpy(&c, p + o, 4);
        if (c != list.size() || o + 4 + c > n) return false;   // never: another run's lists
        for (uint32_t i = 0; i < c; ++i) list[i].done = p[o + 4 + i] != 0;
        o += 4 + c;
        return true;
    };
    return get_flags(rand_writes()) && get_flags(named_writes());
}

bool frame(long long row) {
    g_row = row;
    // FFCC_PLANT=crash:ROW: a write through null at the top of game frame ROW (card_tests: a card
    // write then a crash leaves the write on disk, Aurora patch 0009's crash drain)
    static const long long crash_row = [] {
        const char* p = env("FFCC_PLANT");
        return (p && !std::strncmp(p, "crash:", 6)) ? std::atoll(p + 6) : -1LL;
    }();
    if (row == crash_row) {
        std::fprintf(stderr, "[port] FFCC_PLANT=crash:%lld: writing through null\n", row);
        std::fflush(stderr);
        *static_cast<volatile int*>(nullptr) = 1;
    }
    rand_set(row);
    if (g_load_on) {
        if (g_vclock_on) vclock_align(row);
        // with the oracle's SI log (FFCC_GBA_SI_REPLAY) the hook moves on to the oracle's own hook
        // tick inside the field (port/sdk/gba.cpp); a no-op otherwise (single player unchanged)
        if (g_vclock_on) port_gba_row_hook(row);
        release_due(row);
    }
    // headless runs draw with blocking pipelines (draws_blocking() below); issued every frame
    // too: a FIFO command, a no-op while unchanged, and it survives a GXInit.
    if (draws_blocking()) AuroraSetDrawsBlocking(true);
    if (g_row_action) g_row_action(row);
    // the probe (port/p6/rb.h): an excursion's rows are replayed after the restore; written once
    if (port_rb_muted()) return true;
    ffcc::trace::Row r{};
    uint32_t bad = 0;
    if (g_source) {
        bad = g_source(&r);
    } else {
        // no game (ffcc-skeleton.exe): frame counters, and as input the buttons the last pad read
        // returned, which the game would have latched into Pad.m_padInputs[p].button[0]
        r.frame = uint32_t(row);
        r.game_frame = int32_t(row);
        for (int p = 0; p < 4; ++p) r.input[p] = g_last_buttons[p];
    }
    (void)bad;  // the producer block stays zero in the port's rows (trace_schema.toml)
    ffcc::playrec::row(row, r);   // a playtest build's recording: a digest about once a second
    return ffcc::trace::frame(r);
}

void before_present() { try_capture(); }
void after_present() { poll_capture(); }

void finish(void (*pump)()) {
    for (int i = 0; i < 16 && g_capture_pending && !g_capture_done && pump; ++i) {
        pump();
        poll_capture();
        if (!g_capture_done) Sleep(5);
    }
    if (g_capture_row >= 0 && !g_capture_done && !g_capture_pending)
        ffcc::status::set("capture_error", "the run ended before the capture row was presented");
    else if (g_capture_pending && !g_capture_done)
        ffcc::status::set("capture_error", "readback never completed");
    if (g_pad_on) {
        ffcc::status::set("pad_replay_reads", g_pad_reads);
        ffcc::status::set("pad_replay_past_end", g_pad_past_end);
    }
    if (g_load_on) {
        ffcc::status::set("load_replay_held", g_held_count);
        ffcc::status::set("load_replay_default", g_default_count);
        ffcc::status::set("load_replay_unmatched", g_unmatched);
        ffcc::status::set("load_replay_runs_unused", (long long)g_sched.runs_unused());
        ffcc::status::set("load_replay_chained", g_chained);
        ffcc::status::set("load_replay_sync_released", g_sync_released);
        ffcc::status::set("load_replay_field_table", (long long)g_field_table.size());
        ffcc::status::set("load_replay_field_released", g_field_released);
        ffcc::status::set("load_replay_tick_released", g_tick_released);
        // each table row the run finished, its command count; each of its entries not applied, and why
        for (const auto& [row, n] : g_field_row_issued) {
            if (row >= g_row) continue;
            char s[48];
            std::snprintf(s, sizeof s, "%lld:%d", row, n);
            ffcc::status::push("load_replay_field_rows", s);
        }
        for (size_t i = 0; i < g_field_table.size(); ++i) {
            const FieldRelease& f = g_field_table[i];
            const int applied = i < g_field_state.size() ? g_field_state[i].applied : 0;
            if (f.row >= g_row || applied == 1) continue;
            char s[96];
            std::snprintf(s, sizeof s, "%lld:%d:%s", f.row, f.nth,
                          applied == 2 ? "issued at or after its field" : "no such command in its row");
            ffcc::status::push("load_replay_field_missed", s);
        }
        long long never = 0;
        for (auto& [seq, h] : g_held) never += !h.released;
        ffcc::status::set("load_replay_never_released", never);
        if (g_done_on) {   // the recorded table judged as applied (tools/port/corpus.py)
            ffcc::status::set("dvd_replay_matched", g_done_matched);
            ffcc::status::set("dvd_replay_by_poll", g_done_by_poll);
            ffcc::status::set("dvd_replay_by_time", g_done_by_time);
            ffcc::status::set("dvd_replay_deferred", g_done_deferred);
            ffcc::status::set("dvd_replay_forced", g_done_forced);
            ffcc::status::set("dvd_replay_overridden", g_done_overridden);
            ffcc::status::set("dvd_replay_not_cfile", g_done_other);
            ffcc::status::set("dvd_replay_unkeyed", g_done_unkeyed);
            ffcc::status::set("dvd_replay_past_table", g_done_unknown);
            ffcc::status::set("dvd_replay_held_at_end", (long long)g_done_held.size());
            // every table frame the run finished: the port's command count against the oracle's
            long long frames_bad = 0;
            for (const auto& [f, fc] : g_done.frames) {
                if (f >= g_row) break;
                auto it = g_done_issued.find(f);
                const int n = it == g_done_issued.end() ? 0 : it->second;
                if (n == int(fc.second)) continue;
                if (++frames_bad <= 32) {
                    char s[64];
                    std::snprintf(s, sizeof s, "%lld:%d/%u", f, n, fc.second);
                    ffcc::status::push("dvd_replay_count_mismatch", s);
                }
            }
            for (const auto& [f, n] : g_done_issued) {   // frames the oracle issued nothing in
                if (f >= g_row || g_done.frames.count(f)) continue;
                if (++frames_bad <= 32) {
                    char s[64];
                    std::snprintf(s, sizeof s, "%lld:%d/0", f, n);
                    ffcc::status::push("dvd_replay_count_mismatch", s);
                }
            }
            ffcc::status::set("dvd_replay_frames_mismatched", frames_bad);
            for (const std::string& s : g_done_bad) ffcc::status::push("dvd_replay_bad", s.c_str());
        }
        for (const std::string& s : g_schedule_log) ffcc::status::push("load_replay_schedule", s.c_str());
        ffcc::status::set("vclock", g_vclock_on ? "ref" : "free");
        ffcc::status::set("vclock_advanced_fields", g_vclock_advanced);
        ffcc::status::set("vclock_ahead_rows", g_vclock_ahead_rows);
        ffcc::status::set("vclock_max_ahead", g_vclock_max_ahead);
        ffcc::status::set("vclock_stall_fields", g_vclock_stall_fields);
        ffcc::status::set("vclock_stall_rows", g_vclock_stall_rows);
        ffcc::status::set("card_latency", g_card_latency_on ? "ref" : "off");
        ffcc::status::set("card_ops_held", g_card_ops_held);
        ffcc::status::set("card_fields_held", g_card_fields_held);
    }
    ffcc::status::set("vi_fields", (long long)port_vi_fields());
    ffcc::status::set("goblin_wall_overrun", g_overrun_count);
    ffcc::status::set("goblin_wall_overrun_max_bytes", g_overrun_max);
}

}  // namespace ffcc::runtime

// The card ops' latency. Aurora's CARD completes every async op inside the
// call, so the game's callback runs in the same frame. Dolphin's EXI memory card takes fields. The
// game's memorycard.cpp (TARGET_PC) hands each callback here. Under load replay, unless
// FFCC_CARD_LATENCY=off, an op with a measured latency gets its callback delivered as a game
// interrupt that many fields after the field it was issued in (port_irq_expect/post: in order, on
// the game thread, in interrupt context as the EXI callback is). Other ops call back at once.
// Measured in Dolphin MEM1 dumps of the title boot (MemoryCardMan at 0x802F15E8): CARDMountAsync
// issued in frame 2 (VI 135) shows m_opDoneFlag 0 at VI 135-138 and 1 from VI 139, i.e. 4 fields.
// MEM1 dumps of save_load at every field (the dump's
// field row = the port's port_vi_fields()): the file list's second CARDMountAsync, issued in frame
// 875 (field 2347), m_opDoneFlag 0 at 2347-2351 and 1 at 2352; its first CARDReadAsync of 0xA000
// bytes (McCtrl::LoadMcList, m_state 8), issued in frame 880 (field 2357), 0 at 2357-2361 and 1 at
// 2362: 5 fields each, the replay's count (callback at issue field + 5). The game's card reads
// are all 0xA000 (LoadMcList, LoadDat); a read of another size would need its own measurement.
// MEM1 at every field of save_write's save over file 2 (m_state 9 = McWrite; the game's
// two writes, wm_menu.cpp: 0x4000 at 0 = header + icons, then 0xA000 at the slot): the 0x4000
// write shows m_opDoneFlag 0 at 3683-3697 and 1 at 3698 (state 6, GetStatus, at 3682), the 0xA000
// write 0 at 3707-3736 and 1 at 3737 (state 7, SetStatus, at 3706): Dolphin's EXI time 15 and 30
// fields from the field the op appears; the holds below are those EXI times, from the port's issue.
// issued the writes earlier than Dolphin and held them 18 / 31 as a compensation; measured where the fields before each write go (MEM1 at every field of save_load's
// save, m_state / m_opDoneFlag / rng): (1) the 0x4000 write follows SetMcIconImage's synchronous
// DVD read of the icon file in the same frame (stall row 2,349: 5,295 -> 5,300, the write first at
// 5,300; save_write's row 1,541: the write at 3,683): a read no reference row sees, released at its
// field by emu/corpus/<name>/load_fields.toml; (2) the 0xA000 write follows CARDSetStatus, which
// sleeps 5 fields in Dolphin (port_card_sync "setstatus" below), and runs in the next frame. Left
// over: the 0xA000 write is held 31, its EXI time 30 + 1 field. In save_write Dolphin issues it
// at 3,707, one field into frame 1,552 (MakeSaveData's CPU time after SetStatus returned late in
// field 3,706), the port at 3,706; in save_load at 5,324, the frame's own field, like the port.
// The port has no CPU time, so that field is a compensation: with 31 both scenarios
// equal Dolphin through the save (save_write every row; save_load to W11's 1,859 and, after the
// soft reset, through the reload's game_frame), with 30 save_write's rng differs from row 1,569.
// The op is named by the write's length in McWrite (game/patches/src/memorycard.cpp.patch);
// another length would need its own measurement.
namespace {
struct CardOp { const char* name; uint32_t fields; };
constexpr CardOp kCardLatency[] = {{"mount", 5}, {"read", 5}, {"write4000", 15}, {"writeA000", 31}, {"setstatus", 5}};

struct HeldCard {
    void (*cb)(int32_t, int32_t);
    int32_t chan, result;
};
HeldCard g_held_cards[16];
unsigned g_held_card_next = 0;

void deliver_card(void* arg) {
    const HeldCard* h = static_cast<const HeldCard*>(arg);
    h->cb(h->chan, h->result);
}
}  // namespace

namespace {
uint32_t card_fields(const char* op) {
    uint32_t fields = 0;
    for (const CardOp& c : kCardLatency)
        if (!std::strcmp(c.name, op)) fields = c.fields;
    // FFCC_CARD_LATENCY=OP=FIELDS[,OP=FIELDS...] overrides ops' latencies (a measurement aid)
    if (const char* v = std::getenv("FFCC_CARD_LATENCY")) {
        const size_t n = std::strlen(op);
        for (const char* p = v; p && *p; p = std::strchr(p, ',') ? std::strchr(p, ',') + 1 : nullptr)
            if (!std::strncmp(p, op, n) && p[n] == '=') fields = uint32_t(std::atoi(p + n + 1));
    }
    return fields;
}
}  // namespace

// A synchronous card call that waits for EXI on the console (memorycard.cpp's McSetStat: the SDK's
// CARDSetStatus writes the directory block and sleeps in __CARDSync; Aurora's returns at once):
// under load replay the calling thread sleeps for the op's fields from the field it was called in.
// Measured (Dolphin MEM1 at every field, MemoryCardMan.m_state 7 = SetStatus returned):
// save_load's frame 2,359 starts at field 5,318, m_state 7 first at 5,323; save_write's frame
// 1,551 starts at 3,701, m_state 7 at 3,706: 5 fields both.
extern "C" void port_card_sync(const char* op) {
    using namespace ffcc::runtime;
    const uint32_t fields = card_fields(op);
    if (env("FFCC_CARD_LOG"))
        std::fprintf(stderr, "[card] %s row %lld field %u (sync) fields %u\n", op, g_row, port_vi_fields(), fields);
    if (!g_load_on || !g_card_latency_on || fields == 0) return;
    port_sleep_until_field(port_vi_fields() + fields);
    ++g_card_ops_held;
    g_card_fields_held += fields;
}

extern "C" void port_card_callback(const char* op, int32_t chan, int32_t result, void (*cb)(int32_t, int32_t)) {
    using namespace ffcc::runtime;
    const uint32_t fields = card_fields(op);   // FFCC_CARD_LATENCY=off turns them all off (init)
    ffcc::net::card_op(op, result);   // a session's host commits the card once per save
    if (env("FFCC_CARD_LOG"))   // a discovery aid: each card op's row, field and held latency
        std::fprintf(stderr, "[card] %s row %lld field %u result %d fields %u\n", op, g_row, port_vi_fields(), int(result), fields);
    if (!g_load_on || !g_card_latency_on || fields == 0 || !cb) {
        if (cb) cb(chan, result);
        return;
    }
    HeldCard* h = &g_held_cards[g_held_card_next++ % 16];
    *h = HeldCard{cb, chan, result};
    const uint32_t id = port_irq_expect(port_vi_fields() + fields);
    port_irq_post(id, &deliver_card, h);
    ++g_card_ops_held;
    g_card_fields_held += fields;
}

// The game's CPad::Frame reads its pads here first (game/src/pad.cpp, TARGET_PC): under
// FFCC_PAD_REPLAY it gets the replay's record for the current frame and the host's PADRead is
// never called; returns 0 when no replay is set (the game calls PADRead).
extern "C" int port_pad_replay_read(PADStatus* status) {
    using namespace ffcc::runtime;
    if (!g_pad_on) return 0;
    ++g_pad_reads;
    if (g_row >= 0 && uint64_t(g_row) >= g_pad.rows) ++g_pad_past_end;
    for (int p = 0; p < 4; ++p) {
        const PadRecord r = g_pad.at(g_row, p);
        PADStatus s{};
        s.button = r.button;
        if (port_rb_perturb() && r.err == 0) s.button ^= 0x1F0F;   // the "perturb" excursion only
        s.stickX = r.stickX;
        s.stickY = r.stickY;
        s.substickX = r.substickX;
        s.substickY = r.substickY;
        s.triggerLeft = r.triggerL;
        s.triggerRight = r.triggerR;
        s.analogA = r.analogA;
        s.analogB = r.analogB;
        s.err = r.err;
        status[p] = s;
        g_last_buttons[p] = r.button;
    }
    return 1;
}

// The game's SIProbe calls (joybus.cpp's per-port thread, CPad::Frame's GBA check, the minigame's
// link probe; TARGET_PC) come here. Under FFCC_PAD_REPLAY the replay is the machine's controller
// ports: a port whose records have a connected pad (err 0) anywhere in the file holds a standard
// controller (SI_GC_CONTROLLER, what Dolphin's SI reports for the movie's pad: Joybus
// m_threadParams[0].m_padType 0x09000000 in MEM1 at fields 2,500 and 2,990 of save_load), every
// other port answers SI_ERROR_NO_RESPONSE (Dolphin's empty port; padType 0x40 there). Without a
// replay it is Aurora's SIProbe (the host's pads). Headless, Aurora's answered "no response" for
// port 0, so the character select (wm_menu.cpp CalcCharaSelect) saw no controller on player 1 and
// ignored the A press that picks the caravan member.
// a port holding an embedded GBA (FFCC_GBA_PORTS, port/sdk/gba.cpp) answers as a GBA first,
// with or without a replay.
extern "C" int port_gba_si_probe(s32 chan, u32* type);
extern "C" s32 port_gba_link_chan(s32 chan);   // port/sdk/gba.cpp
extern "C" u32 port_si_probe(s32 chan) {
    using namespace ffcc::runtime;
    chan = port_gba_link_chan(chan);   // the second JoyBus's channels 0-3 are the SDK's 4-7
    if (chan >= 4) {   // players 5-8's ports: a GBA there (L1's next step) or nothing; never Aurora's SI
        u32 gba_type;
        return port_gba_si_probe(chan, &gba_type) ? gba_type : u32(SI_ERROR_NO_RESPONSE);
    }
    if (u32 gba_type; port_gba_si_probe(chan, &gba_type)) return gba_type;
    if (!g_pad_on) return SIProbe(chan);
    static int present[4] = {-1, -1, -1, -1};
    if (chan < 0 || chan >= 4) return SI_ERROR_NO_RESPONSE;
    if (g_pad.flags & kPadPorts)   // a played run's recording: the ports as they were then
        return g_pad.at(g_row < 0 ? 0 : g_row, chan).err == 0 ? SI_GC_CONTROLLER : SI_ERROR_NO_RESPONSE;
    if (present[chan] < 0) {
        present[chan] = chan == 0 && g_pad.rows == 0 ? 1 : 0;   // an empty replay: pad 1 present (PadReplay::at)
        for (uint32_t r = 0; r < g_pad.rows && !present[chan]; ++r)
            if (g_pad.at(r, chan).err == 0) present[chan] = 1;
    }
    return present[chan] ? SI_GC_CONTROLLER : SI_ERROR_NO_RESPONSE;
}

// CGraphic::GetBackBufferRect (game/src/graphic.cpp, TARGET_PC) reports each EFB copy that
// would have overrun the GameCube's scratch buffer (the Goblin Wall bug); status goblin_wall_overrun.
extern "C" void port_goblin_wall_overrun(int excess_bytes) {
    using namespace ffcc::runtime;
    ++g_overrun_count;
    if (excess_bytes > g_overrun_max) g_overrun_max = excess_bytes;
    ffcc::status::set("goblin_wall_overrun", g_overrun_count);
    ffcc::status::set("goblin_wall_overrun_max_bytes", g_overrun_max);
}

// Every GetBackBufferRect copy: status back_buffer_copies and the largest copy's bytes as
// GX writes them (whole 4x4 tiles), so a run's goblin_wall_overrun of 0 says whether the copy path
// ran at all and how near the 0xD2000-byte buffer it came.
extern "C" void port_back_buffer_copy(int written_bytes) {
    using namespace ffcc::runtime;
    ++g_bbcopy_count;
    if (written_bytes > g_bbcopy_max) g_bbcopy_max = written_bytes;
    ffcc::status::set("back_buffer_copies", g_bbcopy_count);
    ffcc::status::set("back_buffer_copy_max_bytes", g_bbcopy_max);
}

// The game's last GXSetProjection as GXGetProjectionv returns it (the type, then the six values). A lens flare's
// calc reads it back into game memory (pppFrameLensFlare), so it is the matrix the game set, never the widened
// one, and it is kept here, with the state a rollback restores: Aurora's own copy is neither.
namespace {
float g_game_proj[7];
int g_game_proj_set = 0;
}  // namespace

extern "C" void port_gx_note_projection(const float* m, int ortho) {
    g_game_proj[0] = ortho ? 1.0f : 0.0f;
    g_game_proj[1] = m[0];                    // [0][0]
    g_game_proj[2] = ortho ? m[3] : m[2];     // [0][3] or [0][2]
    g_game_proj[3] = m[5];                    // [1][1]
    g_game_proj[4] = ortho ? m[7] : m[6];     // [1][3] or [1][2]
    g_game_proj[5] = m[10];                   // [2][2]
    g_game_proj[6] = m[11];                   // [2][3]
    g_game_proj_set = 1;
}

extern "C" int port_gx_noted_projection(float* out) {
    if (g_game_proj_set) std::memcpy(out, g_game_proj, sizeof g_game_proj);
    return g_game_proj_set;
}

// CFile::Read (game/src/file.cpp, TARGET_PC) reports each read larger than CFile's
// 0x100000-byte read buffer, the case the game's own "CFile.kick" warning prints; status list
// cfile_read_overruns, "path:bytes" (bytes rounded up to 32, as the read is). The walk's map (0,0)
// probe_only check reads it (tools/port/walk_console.toml).
extern "C" void port_cfile_read_overrun(const char* name, unsigned int bytes) {
    char item[160];
    std::snprintf(item, sizeof item, "%s:%u", name ? name : "?", bytes);
    ffcc::status::push("cfile_read_overruns", item);
    ffcc::status::flush();   // the overrun takes out the DVD callbacks next: keep it if a crash follows
}

// an access the game computes out of an array's bounds, as the console sees it
// (port/dm/console_wild.h). status console_wild_served / console_wild_unmapped: every access, by
// whether a table entry served it; list console_wild: each distinct "what:gc_address:region" once
// (up to 64); an unmapped one is also printed to stderr (its native access follows and may fault).
extern "C" void port_console_wild(const char* what, unsigned int gc_addr, const char* region, int served) {
    static std::map<std::string, long long> seen;
    static long long n_served = 0, n_unmapped = 0;
    char item[160];
    std::snprintf(item, sizeof item, "%s:%08x:%s", what ? what : "?", gc_addr, region ? region : "?");
    if (served) {
        ffcc::status::set("console_wild_served", ++n_served);
    } else {
        ffcc::status::set("console_wild_unmapped", ++n_unmapped);
    }
    if (seen[item]++ == 0 && seen.size() <= 64) {
        ffcc::status::push("console_wild", item);
        if (!served) {
            std::fprintf(stderr, "[console_wild] %s\n", item);
            ffcc::status::flush();   // the native access follows: keep the record if it faults
        }
    }
}

// the ChangeMap probe: FFCC_CHANGE_MAP=stage,map[,row] asks game_rows.cpp's row action to call
// Game.ChangeMap(stage, map, 0, 1) (what the CFlat syscall at cflat_r2system.cpp:593 does) at the
// hook of `row` (default 100: the title script has settled on its map 33 by row 68); returns 1 with
// the request when set.
// With a third field `load` (FFCC_CHANGE_MAP=stage,map,load) there is no row action: the running
// script's first loadMap syscall loads (stage, map) instead (port_change_map_redirect below). The
// walk uses that with `-f map_test` (the disc's dev script that loads one map, the default party
// and its camera): the map loads where a script's own map load does, after the boot script's
// objects are gone. The row form loads on top of the title script, whose characters
// (SetCharaAllocStage 1) and full-screen shadow (CCameraPcs::createFullShadow) sit in the map
// stage, 0.66 MB of its 5.25 MB (measured on stg015/map000): a state the game never loads
// a map in, so large maps ran out of the stage (the .otm reads' null pointers).
namespace {
bool parse_change_map(int* stage, int* map, long long* row, bool* at_load) {
    const char* v = std::getenv("FFCC_CHANGE_MAP");
    if (!v || !*v) return false;
    char* end = nullptr;
    const long s = std::strtol(v, &end, 10);
    if (!end || *end != ',') return false;
    *stage = int(s);
    *map = int(std::strtol(end + 1, &end, 10));
    *at_load = end && std::strcmp(end, ",load") == 0;
    *row = (end && *end == ',' && !*at_load) ? std::strtoll(end + 1, nullptr, 10) : 100;
    return true;
}
}  // namespace

extern "C" int port_change_map_probe(int* stage, int* map, long long* row) {
    bool at_load = false;
    return parse_change_map(stage, map, row, &at_load) && !at_load;
}

extern "C" void port_change_map_redirect(int* map_id, int* map_variant) {
    static bool done = false;
    if (done) return;
    done = true;
    int stage = 0, map = 0;
    long long row = 0;
    bool at_load = false;
    if (!parse_change_map(&stage, &map, &row, &at_load) || !at_load) return;
    char s[64];
    std::snprintf(s, sizeof s, "%d,%d@%lld from %d,%d", stage, map, ffcc::runtime::current_row(), *map_id,
                  *map_variant);
    ffcc::status::set("change_map", s);
    *map_id = stage;
    *map_variant = map;
}

// CGMonObj::InitFinished (game/src/monobj.cpp, TARGET_PC) picked a boss AI table for a
// monster class; status boss_inits lists "0xCLASS@row" (the first 64).
extern "C" void port_boss_init(int class_id) {
    static int n = 0;
    if (n++ >= 64) return;
    char s[48];
    std::snprintf(s, sizeof s, "0x%02X@%lld", class_id, ffcc::runtime::current_row());
    ffcc::status::push("boss_inits", s);
}

// The load replay vs a synchronous read (boss/dungeon/shop_smith hung at row 1,025): the
// game waits for `block` inside a frame (CFile::SyncCompleted, game/src/file.cpp TARGET_PC). A
// completion held to a later row can never arrive there (rows only advance when the frame ends),
// so the wait releases it at the next field; counted (status load_replay_sync_released). On
// Dolphin such a wait is a stall inside the frame, never an io_busy row.
extern "C" void port_load_replay_sync_wait(const void* block) {
    using namespace ffcc::runtime;
    // the done replay: a held command's time rule brings it at the oracle's tick (the spin advances to it); one
    // with no tick to come (deferred to an observation frame the run is not in, or no alarm) would never arrive
    // here, so it is delivered now and counted as forced (a wait the oracle's game did not make: a problem). Any
    // such command, not only `block`'s: the wait may be for a file queued behind the one in flight (CFile::kick)
    for (;;) {
        auto it = std::find_if(g_done_held.begin(), g_done_held.end(),
                               [](const auto& kv) { return kv.second.deferred || kv.second.alarm < 0; });
        if (it == g_done_held.end()) break;
        done_note_bad(it->second.e->frame, it->second.e->nth, "forced by a wait (deferred or no tick)");
        done_deliver(it->first, &g_done_forced);
    }
    for (auto& [seq, h] : g_held) {
        if (h.released || h.block != block) continue;
        const uint32_t id = port_dvd_irq_id(seq);
        if (id) port_irq_set_release(id, port_vi_fields() + 1);
        h.released = true;
        ++g_sync_released;
        char s[64];
        std::snprintf(s, sizeof s, "%u@%lld:frame%d", seq, g_row, h.release_frame);
        if (g_schedule_log.size() < 512) g_schedule_log.push_back(std::string(s) + ":sync");
    }
}

// The done replay's poll rule (port/runtime/dvd_done.h): the game is about to read `block`'s
// state (CFile::CheckQueue, game/src/file.cpp TARGET_PC: the game's only DVD poll). A held command the oracle's
// game observed at this poll is delivered first, so this read sees it done; any other poll counts as busy.
extern "C" void port_load_replay_poll(const void* block) {
    using namespace ffcc::runtime;
    if (!g_done_on) return;
    auto it = g_done_held.find(block);
    if (it == g_done_held.end()) return;
    DoneHeld& h = it->second;
    if (h.poll_frame != g_row) {
        h.poll_frame = g_row;
        h.polls = 0;
    }
    if (done_poll_delivers(*h.e, g_row, h.polls)) {
        done_deliver(block, &g_done_by_poll);
        return;
    }
    ++h.polls;
}

// CFile's next DVD command is one of its reads (game/src/file.cpp TARGET_PC, right before DVDReadAsyncPrio): the
// recorded completions' numbering.
extern "C" void port_load_replay_cfile_read(void) { ffcc::runtime::g_done_cfile_next = true; }

// A game index outside its array, handled as the GameCube's 32-bit address arithmetic lands it
// (game/src/cflat_r2system.cpp gc_caravan_job_type, TARGET_PC): status oob_indices {site: count}.
extern "C" void port_oob_index(const char* site, long long index) {
    (void)index;
    ffcc::status::count("oob_indices", site);
}

// FFCC_AX_LOG_PB=FROM:TO (a discovery aid; port/audio/dsp.cpp logs): true while the VI
// field count is in [FROM, TO]; *field = the count
extern "C" int port_ax_log_pb_wanted(uint32_t* field) {
    static const std::pair<long long, long long> range = [] {
        const char* v = std::getenv("FFCC_AX_LOG_PB");
        if (!v || !*v) return std::pair<long long, long long>{-1, -2};
        char* end = nullptr;
        const long long a = std::strtoll(v, &end, 10);
        const long long z = (end && *end == ':') ? std::strtoll(end + 1, nullptr, 10) : a;
        return std::pair<long long, long long>{a, z};
    }();
    if (range.first < 0) return 0;
    *field = port_vi_fields();
    return (long long)*field >= range.first && (long long)*field <= range.second;
}

// FFCC_DIAG_LOG=FROM:TO (a discovery aid): game-side TARGET_PC diagnostics (CGObject's
// draw decision, gobject.cpp) ask here whether the current row is in range; *row gets it.
extern "C" int port_diag_row(long long* row) {
    static const std::pair<long long, long long> range = [] {
        const char* v = std::getenv("FFCC_DIAG_LOG");
        if (!v || !*v) return std::pair<long long, long long>{-1, -2};
        char* end = nullptr;
        const long long a = std::strtoll(v, &end, 10);
        const long long z = (end && *end == ':') ? std::strtoll(end + 1, nullptr, 10) : a;
        return std::pair<long long, long long>{a, z};
    }();
    if (range.first < 0) return 0;
    *row = ffcc::runtime::current_row();
    return *row >= range.first && *row <= range.second;
}
// FFCC_PARTY_LOG=FROM:TO[:EVERY] (a discovery aid): game_rows.cpp's per-row
// line of what the TAS slices' stops read and the trace doesn't carry (party slots' carried object,
// prg state, script members, the map-jump quads they stand in, the live monsters' works) to stderr.
extern "C" int port_party_log_row(long long row) {
    static const long long* range = [] {
        static long long r[3] = {-1, -2, 1};
        const char* v = std::getenv("FFCC_PARTY_LOG");
        if (!v || !*v) return static_cast<const long long*>(r);
        char* end = nullptr;
        r[0] = std::strtoll(v, &end, 10);
        r[1] = (end && *end == ':') ? std::strtoll(end + 1, &end, 10) : r[0];
        if (end && *end == ':') r[2] = std::strtoll(end + 1, nullptr, 10);
        if (r[2] < 1) r[2] = 1;
        return static_cast<const long long*>(r);
    }();
    // a negative argument -1-R asks for row R ignoring EVERY (game_rows.cpp's state lines: every row)
    const bool every_row = row < 0;
    if (every_row) row = -1 - row;
    return range[0] >= 0 && row >= range[0] && row <= range[1] && (every_row || (row - range[0]) % range[2] == 0);
}
// FFCC_PARTY_GLOBALS=I,J,..: the script globals (m_permanentVarValues indices) the line adds.
extern "C" int port_party_log_globals(int* out, int cap) {
    static const std::vector<int> keys = [] {
        std::vector<int> k;
        const char* v = std::getenv("FFCC_PARTY_GLOBALS");
        while (v && *v) {
            char* end = nullptr;
            const long n = std::strtol(v, &end, 10);
            if (end == v) break;
            k.push_back(int(n));
            v = *end == ',' ? end + 1 : end;
        }
        return k;
    }();
    int n = 0;
    for (; n < cap && n < int(keys.size()); ++n) out[n] = keys[size_t(n)];
    return n;
}
extern "C" void port_party_log_line(const char* s) {
    std::fputs(s, stderr);
    std::fflush(stderr);
}
// a discovery aid: RedSound's GetAutoID (game/src/RedSound/RedSound.cpp) under FFCC_PARTY_LOG's
// range: "[aid] ROW ID RVA", RVA the caller's return address less the exe's base (look it up in ffcc.map).
#if defined(_WIN32)
extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif
extern "C" void port_red_autoid_note(unsigned int id, void* caller) {
    const long long row = ffcc::runtime::g_row;
    if (row < 0 || !port_party_log_row(-1 - row)) return;
#if defined(_WIN32)
    const uintptr_t base = reinterpret_cast<uintptr_t>(&__ImageBase);
#else
    const uintptr_t base = 0;
#endif
    std::fprintf(stderr, "[aid] %lld %u %llx\n", row, id, (unsigned long long)(reinterpret_cast<uintptr_t>(caller) - base));
    std::fflush(stderr);
}
// a discovery aid: a party object's HP gain (game/src/charaobj.cpp addHp) under FFCC_PARTY_LOG's
// range: "[pheal] ROW PORT DELTA HP_AFTER RVA", RVA the caller's return address less the exe's base (ffcc.map)
extern "C" void port_party_heal_note(int port, int delta, int hp_after, void* caller) {
    const long long row = ffcc::runtime::g_row;
    if (row < 0 || !port_party_log_row(-1 - row)) return;
#if defined(_WIN32)
    const uintptr_t base = reinterpret_cast<uintptr_t>(&__ImageBase);
#else
    const uintptr_t base = 0;
#endif
    std::fprintf(stderr, "[pheal] %lld %d %d %d %llx\n", row, port, delta, hp_after,
                 (unsigned long long)(reinterpret_cast<uintptr_t>(caller) - base));
    std::fflush(stderr);
}
// ...and CSound::PlaySe's calls (game/src/sound.cpp): "[se] ROW SE_NO PAN VOLUME RVA".
extern "C" void port_snd_play_note(int se_no, int pan, int volume, void* caller) {
    const long long row = ffcc::runtime::g_row;
    if (row < 0 || !port_party_log_row(-1 - row)) return;
#if defined(_WIN32)
    const uintptr_t base = reinterpret_cast<uintptr_t>(&__ImageBase);
#else
    const uintptr_t base = 0;
#endif
    std::fprintf(stderr, "[se] %lld %d %d %d %llx\n", row, se_no, pan, volume,
                 (unsigned long long)(reinterpret_cast<uintptr_t>(caller) - base));
    std::fflush(stderr);
}
// The host's stderr for those diagnostics (game TUs see MSL's stdio, not the host CRT's).
extern "C" void port_diag_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

// FFCC_RAND_LOG=FROM:TO (a discovery aid): every MSL rand() call in rows [FROM, TO] as a
// "[rand] row R ra +0xOFFSET" line on stderr (OFFSET from the exe's base: ffcc.map names it);
// game/src/MSL_C/PPCEABI/bare/H/rand.c (TARGET_PC) calls here with its return address.
extern "C" void port_rand_note(void* ra) {
    static const std::pair<long long, long long> range = [] {
        const char* v = std::getenv("FFCC_RAND_LOG");
        if (!v || !*v) return std::pair<long long, long long>{-1, -2};
        char* end = nullptr;
        const long long a = std::strtoll(v, &end, 10);
        const long long z = (end && *end == ':') ? std::strtoll(end + 1, nullptr, 10) : a;
        return std::pair<long long, long long>{a, z};
    }();
    const long long row = ffcc::runtime::current_row();
    if (row < range.first || row > range.second) return;
    static const uintptr_t base = uintptr_t(GetModuleHandleA(nullptr));
    // the callers above rand()'s: up to 5 frames (CMath::RandF's callers are what tell sites apart)
    void* frames[7] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 7, frames, nullptr);
    char line[256];
    int k = std::snprintf(line, sizeof line, "[rand] row %lld ra +0x%llx", row, (unsigned long long)(uintptr_t(ra) - base));
    for (USHORT i = 2; i < n && k > 0 && k < int(sizeof line) - 24; ++i)
        k += std::snprintf(line + k, sizeof line - k, " +0x%llx", (unsigned long long)(uintptr_t(frames[i]) - base));
    std::fprintf(stderr, "%s\n", line);
}
