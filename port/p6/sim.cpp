// port/p6/sim.cpp: the one sim step (port/p6/sim.h has the design and the switch).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "sim.h"

#include <aurora/resim.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../runtime/cmd_request.h"
#include "../runtime/gba_pads.h"
#include "../runtime/runtime.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "replay_plan.h"
#include "state.h"

namespace {

extern "C" int port_p6_quiet(void);
extern "C" int64_t port_p6_live_tick(void);
extern "C" void port_gba_native_set_quiet(int (*fn)(void));   // port/gba/native/runtime.cpp
extern "C" void port_gba_native_set_live_tick(int64_t (*fn)(void));
extern "C" void port_gba_native_replay_frames(uint64_t* skipped, uint64_t* drawn);

int g_on = -1;                       // -1: not read yet
void* g_driver = nullptr;            // the host driver fiber
void* g_resume = nullptr;            // the game fiber the next step enters
bool g_in_driver = false;
uint32_t g_field = 0;
uint64_t g_steps = 0, g_overflow = 0, g_events = 0, g_live_rows = 0;
ffcc::sim::TickFn g_tick = nullptr;
ffcc::sim::InputFn g_filter = nullptr;
port_rb_field_hook g_pre = nullptr;  // runs on the game fiber before it parks (the census)
ffcc::sim::StepFn g_step_pre = nullptr, g_step_post = nullptr;   // the plugins' sim callbacks
void (*g_step_back)() = nullptr;   // presentation told of a restore (port/main.cpp)
std::map<std::string, uint64_t> g_callers;
const char* g_caller = "offline";

// The offline source: the field's key replay events (their ticks), else the host pads now.
void offline_inputs(SimInputs* in) {
    if (!port_gba_ports()) return;
    const int64_t before = port_vtime_next_field();
    for (int c = 0; c < kSimSeats; ++c) {
        if (!port_gba_chan_present(c)) continue;   // 4-7: players 5-8's
        int64_t ticks[kSimEvents];
        uint16_t keys[kSimEvents];
        int n = port_gba_replay_take(c, before, ticks, keys, kSimEvents);
        if (n < 0) {   // more were due than a field's row holds: applied late (counted, never silent)
            ++g_overflow;
            n = kSimEvents;
        }
        for (int k = 0; k < n; ++k) in->ev[c][k] = SimKeyEvent{ticks[k], keys[k]};
        in->n[c] = uint8_t(n);
        g_events += uint64_t(n);
    }
    uint16_t rows[4];   // the host's pads: players 1-4 (players 5-8 have no host controller port)
    const unsigned changed = ffcc::gbapads::sample_rows(rows);
    const int64_t now = port_vtime_since_boot();
    for (int c = 0; c < 4; ++c)
        if ((changed >> c & 1) && in->n[c] < kSimEvents) {
            in->ev[c][in->n[c]++] = SimKeyEvent{now, rows[c]};
            ++g_live_rows;
        }
    // players 5-8's host pads (local play, GBA ports 5-8) set their keys directly, outside the
    // 4 sealed seats (nothing without GBA ports 5-8)
    ffcc::gbapads::sample_upper();
}

void apply(const SimInputs* in) {
    port_gba_keys_compact();   // the queue holds only this field's events from here on
    for (int c = 0; c < kSimSeats; ++c) {
        for (int k = 0; k < in->n[c]; ++k) port_gba_set_keys(c, in->ev[c][k].keys, in->ev[c][k].tick);
        port_cmd_seal(c, in->cmd[c]);
    }
}

// The input history (netplay's input history, keyed by tick): a field taken from the source once is
// replayed from here when a restore takes the driver back (the source's cursor only moves forward).
constexpr uint32_t kHist = 256;
// a restore replays from here, so the history must reach past the deepest restore
// (the snapshot table's slots), with room for the frame-start lookback (replay_start's kFrameBack)
static_assert(kHist > uint32_t(ffcc::state::kSlots) * 2, "sim.cpp kHist: the input history must outreach every restore");
SimInputs g_hist[kHist];
uint64_t g_hist_outrun = 0;   // replayed fields older than the history (none by the assert; counted, never silent)
uint32_t g_frontier = 0;   // the first field not yet taken from the source
// a session's replay can end before the frontier (an episode whose target is short of
// the tip: "rewind 6, replay 1"); the ticks after it run live and present. The driver names the field after
// the replay's last one (set_replay_end), and the last fields before it draw as the last before the frontier do
uint32_t g_replay_end = 0;  // 0: none (the replay runs to the frontier)
uint32_t live_from() { return (g_replay_end && g_replay_end < g_frontier) ? g_replay_end : g_frontier; }
// the EFB-to-texture copies each field's last run made, by destination (Aurora patch 0058). A quiet
// replayed field copies an EFB without its own draws, and a texture the game copies from the frame (a menu's
// background, a reflection) carries that into later frames. A replayed field whose last run made such a copy
// is drawn (replay_draws; FFCC_RB_DRAW_COPIES=0 off, =last only the last copy into each texture before the
// replay ends), so the textures the live frames sample are drawn copies. Keyed by field % kHist with the field itself (a
// stale slot is no copy); up to kCopyDests destinations a field (more: the field counts as copying everywhere).
constexpr int kCopyDests = 6;
uint32_t g_copy_field[kHist] = {};
bool g_copied[kHist] = {};
uint8_t g_copy_n[kHist] = {};                       // destinations recorded (kCopyDests + 1: overflow)
const void* g_copy_dest[kHist][kCopyDests] = {};
bool copies_into(uint32_t f, const void* d) {
    const uint32_t i = f % kHist;
    if (g_copy_field[i] != f || !g_copied[i]) return false;
    if (g_copy_n[i] > kCopyDests) return true;
    for (int k = 0; k < g_copy_n[i]; ++k)
        if (g_copy_dest[i][k] == d) return true;
    return false;
}
// field f made a copy into a texture that no later field before `end` copies into (in their last runs)
bool last_copy_before(uint32_t f, uint32_t end) {
    const uint32_t i = f % kHist;
    if (g_copy_field[i] != f || !g_copied[i]) return false;
    if (g_copy_n[i] > kCopyDests) return true;
    for (int k = 0; k < g_copy_n[i]; ++k) {
        bool later = false;
        for (uint32_t g = f + 1; g < end && !later; ++g) later = copies_into(g, g_copy_dest[i][k]);
        if (!later) return true;
    }
    return false;
}
// the third shape: whether a game frame started in each field's last run (CPad::Frame entered:
// the runtime's row advanced), keyed by field % kHist with the field itself; replay_start() reads it
uint32_t g_row_field[kHist] = {};
bool g_row_known[kHist] = {};
bool g_row_started[kHist] = {};
uint64_t g_copy_draws = 0;   // replayed fields drawn for a copy (status sim_copy_draws)
uint64_t g_copy_live_fields = 0;   // live fields that made a texture copy (status sim_copy_live_fields)
bool g_replaying = false;  // the field being run was run before (a rollback's replay)
bool g_quiet_replays = false;

// the replay's draws by plan (port/p6/replay_plan.h). Each field's last run as Aurora patch
// 0067 logged it (draws, samples, copies, clears, offscreen passes) with the field's VI wait, keyed by field % kHist
// with the field itself; the copies the game carries across frames, learned from every field run.
//   FFCC_RB_REPLAY_DRAWS=plan (the default: R6's sweep clean with it 3 times, every live frame drawn whole) |
//   q147 (the last FFCC_RB_DRAW_LAST fields and the copying fields, an earlier
//   rule) | off
//   FFCC_RB_GBA_FRAMES=0: the GBA pictures of the replay's last 2 fields drawn (the earlier one); else only
//   the GBA frames the live fields start from (port/gba/native/runtime.cpp frame_quiet)
//   FFCC_RB_PLANT_SKIP_COPY=1: the plant: in each replay, the latest copy the plan wants is not made (Aurora keeps
//   its texture's old content); the pictures after the replay must show it (tools/p6/rb_pictures.py)
enum class Rule { Plan, Q147, Off };
Rule g_rule = Rule::Plan;
ffcc::rplan::Field g_log[kHist];
uint32_t g_log_field[kHist] = {};
unsigned long long g_seq0[kHist] = {};   // Aurora's copy count at the field's last run's start (a restore's taint)
ffcc::rplan::Carried g_carried;
unsigned long long g_vi_at = ~0ull;   // Aurora's event count at this step's VI wait (~0: none yet)
std::vector<unsigned long long> g_flips;   // and at its late flips: a frame ends there too, the field goes on
bool g_step_draws = false;     // this step's field records its draws
bool g_step_restart = false;   // its VI wait restarts the frame (the plan's)
uint32_t g_last_step_field = 0;
uint32_t g_replay_first = 0;   // the first field of the latest replay (a restore's)
bool g_plant_skip = false, g_plant_done = false, g_plant_armed = false;
uint64_t g_plan_fields = 0, g_plan_drawn = 0, g_plan_why[3] = {}, g_plan_restarts = 0, g_plan_open = 0,
         g_log_overruns = 0, g_live_frames = 0, g_live_tainted[3] = {}, g_plants = 0;
std::vector<ffcc::rplan::Field> g_span;   // the plan's input, reused

const ffcc::rplan::Field* log_of(uint32_t f) {
    const uint32_t i = f % kHist;
    return g_log_field[i] == f ? &g_log[i] : nullptr;
}

// the field just run: its events from Aurora's log, the VI wait put in its place
void record_log(uint32_t field, unsigned long long ev0, unsigned long long ev1) {
    const uint32_t i = field % kHist;
    ffcc::rplan::Field& f = g_log[i];
    g_log_field[i] = field;
    f.ev.clear();
    f.known = true;
    f.id = field;   // a replay's rerun of a field adds no frame to Carried's proof
    size_t flip = 0;
    for (unsigned long long n = ev0; n <= ev1; ++n) {
        for (; flip < g_flips.size() && g_flips[flip] <= n; ++flip) {   // what follows is the next frame's (it was
            ffcc::rplan::Ev v;                                          // taken for a live present's, and left undrawn)
            v.kind = ffcc::rplan::kViWait;
            f.ev.push_back(v);
        }
        if (n == g_vi_at) {   // the game's last act in the field: what follows is a live present's (the port's
            ffcc::rplan::Ev v;   // overlays drawn into the frame it presents), which a replay never draws
            v.kind = ffcc::rplan::kViWait;
            f.ev.push_back(v);
            break;
        }
        if (n == ev1) break;
        AuroraGxCopyEvent a;
        if (!aurora_gx_copy_event(n, &a)) {   // out of Aurora's ring: the field is unknown (drawn, wants all)
            f.known = false;
            ++g_log_overruns;
            break;
        }
        ffcc::rplan::Ev e;
        e.kind = uint8_t(a.kind);
        e.flags = a.flags;
        e.dest = a.dest;
        e.x = a.x, e.y = a.y, e.w = a.w, e.h = a.h;
        f.ev.push_back(e);
    }
    g_carried.feed(f);
}

Rule read_rule() {
    const char* v = std::getenv("FFCC_RB_REPLAY_DRAWS");
    if (v && *v) return !std::strcmp(v, "off") ? Rule::Off : !std::strcmp(v, "q147") ? Rule::Q147 : Rule::Plan;
    // the controls and the suppressed replay name the switches: their rule, the earlier one
    if (std::getenv("FFCC_RB_DRAW_LAST") || std::getenv("FFCC_RB_DRAW_COPIES")) return Rule::Q147;
    // the plan is the default again (had held it back: row 2087's capture under it); R6's
    // sweep ran clean with it 3 times, every peer's live frames drawn whole, once its last copies needed no guess
    return Rule::Plan;
}

ffcc::sim::DriverFn g_custom = nullptr;

void WINAPI driver_main(void*) {
    if (g_custom) {
        g_custom();
        ffcc::status::set("sim_error", "the session driver returned");
        std::abort();
    }
    for (;;) {
        // at boundary g_field, every game fiber parked; g_resume = the one that parked here
        if (ffcc::state::enabled()) ffcc::state::on_boundary(g_field);   // FFCC_RB_SNAP / _SELFTEST / _ROLLBACK
        if (g_tick) g_tick(g_field);
        g_field = port_vi_fields() + 1;   // a restore took the field count back with the state
        SimInputs in;
        g_replaying = g_field < g_frontier;
        if (g_replaying && g_frontier - g_field < kHist) {
            in = g_hist[g_field % kHist];
        } else {
            if (g_replaying && !g_hist_outrun++) {   // the source's cursor only moves forward: this field's inputs are lost
                std::fprintf(stderr, "[p6] sim: replayed field %u is older than the input history (%u fields): its inputs are "
                                     "taken from the source again\n", g_field, kHist);
                ffcc::status::count("rb_sim", "history_outrun");
            }
            in.field = g_field;
            offline_inputs(&in);
            g_hist[g_field % kHist] = in;
            g_frontier = g_field + 1;
        }
        if (g_filter) g_filter(&in);
        port_sim_step(&in);
    }
}

void on_boundary(uint32_t field) {
    if (g_pre) g_pre(field);
    g_field = field;
    if (!g_driver) {
        g_driver = CreateFiberEx(256 * 1024, 4 * 1024 * 1024, FIBER_FLAG_FLOAT_SWITCH, driver_main, nullptr);
        if (!g_driver) {
            ffcc::status::set("sim_error", "CreateFiberEx(driver) failed");
            std::abort();
        }
    }
    g_in_driver = true;
    port_fiber_park_to(g_driver);   // back here when a step enters this fiber again
    g_in_driver = false;
}

bool env_on(const char* n) {
    const char* v = std::getenv(n);
    return v && *v && std::strcmp(v, "0") != 0;
}

}  // namespace

namespace ffcc::sim {

// The default since R1's corpus run (2026-12-01: every corpus scenario trace equal through the step,
// tools/p6/sim_tests.py); FFCC_SIM_STEP=0 runs the game without the driver (the comparison's off leg)
bool on() {
    if (g_on < 0) {
        const char* v = std::getenv("FFCC_SIM_STEP");
        g_on = (v && *v) ? (env_on("FFCC_SIM_STEP") ? 1 : 0) : 1;
    }
    return g_on == 1;
}
void force_on() { g_on = 1; }

void init() {
    ffcc::status::set("sim_step", on() ? "on" : "off");
    if (!on()) return;
    port_gba_native_set_quiet(&port_p6_quiet);
    g_rule = read_rule();
    if (!(std::getenv("FFCC_RB_GBA_FRAMES") && !std::strcmp(std::getenv("FFCC_RB_GBA_FRAMES"), "0")))
        port_gba_native_set_live_tick(&port_p6_live_tick);
    g_plant_skip = env_on("FFCC_RB_PLANT_SKIP_COPY");
    port_rb_set_field_hook(&on_boundary);
}

void set_pre_hook(port_rb_field_hook fn) { g_pre = fn; }
void set_step_hooks(StepFn pre, StepFn post) {
    g_step_pre = pre;
    g_step_post = post;
}
void set_step_back_hook(void (*fn)()) { g_step_back = fn; }
void set_tick_hook(TickFn fn) { g_tick = fn; }
void set_input_filter(InputFn fn) { g_filter = fn; }
void set_resume(void* fiber) { g_resume = fiber; }
void set_driver(DriverFn fn) { g_custom = fn; }
void* parked() { return port_fiber_handle_of_current(); }
bool in_driver() { return g_in_driver; }
uint32_t field() { return g_in_driver ? port_vi_fields() + 1 : g_field; }   // after a restore: the restored one
void set_replaying(bool on) { g_replaying = on; }
void set_replay_end(uint32_t field_after) { g_replay_end = field_after; }
bool g_drawn = false;   // a replayed field drew since the last VI wait (take_drawn)
bool g_step_drew = false;   // the last step's replay_draws() (last_step_drew)
bool last_step_drew() { return g_step_drew; }
bool take_drawn() {
    const bool d = g_drawn;
    g_drawn = false;
    return d;
}
void keep_drawn() { g_drawn = g_drawn || replay_draws(); }
uint32_t replay_start(uint32_t field) {   // the third shape (sim.h)
    static const bool off = std::getenv("FFCC_RB_FRAME_START") && !std::strcmp(std::getenv("FFCC_RB_FRAME_START"), "0");
    if (off) return field;
    for (uint32_t back = 0; back <= kFrameBack && back + 1 < field; ++back) {
        const uint32_t f = field - back, i = f % kHist;
        if (g_row_field[i] != f || !g_row_known[i]) return field;   // not run, or overwritten: unknown
        if (g_row_started[i]) return f - 1;   // the field that ended the frame before it
    }
    return field;
}
uint64_t steps() { return g_steps; }
void set_caller(const char* who) { g_caller = who; }
bool replaying() { return g_replaying; }
void set_quiet_replays(bool on) { g_quiet_replays = on; }
bool quiet() { return g_replaying && g_quiet_replays; }
bool replay_draws() { return quiet() && g_step_draws; }      // decided at the step's start (port_sim_step)
bool replay_restart() { return quiet() && g_step_restart; }  //
// Aurora patch 0067's log mark at the game's VI wait (port/main.cpp on_vi_wait, before it ends a frame); at a
// live one, the frame it ends is checked: drawn whole (no draw dropped, no content from after a restore or a plant)
void note_vi_wait(bool parks) {
    if (!on()) return;
    if (parks) g_vi_at = aurora_gx_copy_events();
    else g_flips.push_back(aurora_gx_copy_events());
    aurora_gx_copy_events_mark();
    if (quiet()) return;
    const unsigned t = aurora_gx_efb_taint();
    ++g_live_frames;
    for (int b = 0; b < 3; ++b)
        if (t & (1u << b)) ++g_live_tainted[b];
    static const bool s_log = env_on("FFCC_RB_PLAN_LOG");
    if (s_log && t) std::fprintf(stderr, "[rplan] live VI wait in field %u: frame taint %u\n", g_field, t);
}
// The earlier rule (FFCC_RB_REPLAY_DRAWS=q147): the replay's last FFCC_RB_DRAW_LAST (2) fields and the fields whose
// last run made an EFB-to-texture copy (FFCC_RB_DRAW_COPIES=0: none, =last: the last copy into each texture)
bool q147_draws() {
    static int k = -1;
    if (k < 0) {
        const char* v = std::getenv("FFCC_RB_DRAW_LAST");
        k = (v && *v) ? std::atoi(v) : 2;
    }
    if (!quiet()) return false;
    if (live_from() <= g_field + uint32_t(k)) return true;   // the field is one of the replay's last k
    // its last run made an EFB-to-texture copy (FFCC_RB_DRAW_COPIES=0: not drawn, the control)
    static const bool copies = !(std::getenv("FFCC_RB_DRAW_COPIES") && !std::strcmp(std::getenv("FFCC_RB_DRAW_COPIES"), "0"));
    // Default: every replayed field whose last run made a texture copy (R6 3-4 peers: 49 of 49 compared screens
    // equal). FFCC_RB_DRAW_COPIES=last: only a field that made the last copy into some texture before the
    // replay ends (measured worse: 2 of 10 cells had one screen unequal, the copies feed on themselves; and
    // only ~1/3 fewer drawn fields), kept for measuring
    static const bool last = std::getenv("FFCC_RB_DRAW_COPIES") && !std::strcmp(std::getenv("FFCC_RB_DRAW_COPIES"), "last");
    if (!copies) return false;
    if (last) return last_copy_before(g_field, live_from());
    return g_copy_field[g_field % kHist] == g_field && g_copied[g_field % kHist];
}

void finish() {
    if (!on()) return;
    ffcc::status::set("sim_steps", (long long)g_steps);
    ffcc::status::set("sim_key_events", (long long)g_events);
    ffcc::status::set("sim_live_rows", (long long)g_live_rows);
    ffcc::status::set("sim_overflow", (long long)g_overflow);
    ffcc::status::set("sim_copy_draws", (long long)g_copy_draws);
    ffcc::status::set("sim_copy_live_fields", (long long)g_copy_live_fields);
    // the replay's plan, the live frames' check, the GBA frames a replay drew
    ffcc::status::set("sim_replay_rule", g_rule == Rule::Plan ? "plan" : g_rule == Rule::Q147 ? "q147" : "off");
    ffcc::status::count("sim_plan", "fields", (long long)g_plan_fields);
    ffcc::status::count("sim_plan", "drawn", (long long)g_plan_drawn);
    ffcc::status::count("sim_plan", "drawn_picture", (long long)g_plan_why[0]);
    ffcc::status::count("sim_plan", "drawn_copy", (long long)g_plan_why[1]);
    ffcc::status::count("sim_plan", "drawn_unknown", (long long)g_plan_why[2]);
    ffcc::status::count("sim_plan", "restarts", (long long)g_plan_restarts);
    ffcc::status::count("sim_plan", "open", (long long)g_plan_open);
    ffcc::status::count("sim_plan", "log_overruns", (long long)g_log_overruns);
    ffcc::status::count("sim_plan", "carried", (long long)g_carried.size());
    ffcc::status::count("sim_plan", "plants", (long long)g_plants);
    ffcc::status::count("rb_live_frames", "checked", (long long)g_live_frames);
    ffcc::status::count("rb_live_frames", "dropped", (long long)g_live_tainted[0]);
    ffcc::status::count("rb_live_frames", "restored", (long long)g_live_tainted[1]);
    ffcc::status::count("rb_live_frames", "plant", (long long)g_live_tainted[2]);
    ffcc::status::count("rb_tainted_samples", "dropped", (long long)aurora_gx_tainted_samples(AURORA_GX_TAINT_DROPPED));
    ffcc::status::count("rb_tainted_samples", "restored", (long long)aurora_gx_tainted_samples(AURORA_GX_TAINT_RESTORED));
    ffcc::status::count("rb_tainted_samples", "plant", (long long)aurora_gx_tainted_samples(AURORA_GX_TAINT_PLANT));
    {
        uint64_t skipped = 0, drawn = 0;
        port_gba_native_replay_frames(&skipped, &drawn);
        ffcc::status::count("sim_gba_replay_frames", "skipped", (long long)skipped);
        ffcc::status::count("sim_gba_replay_frames", "drawn", (long long)drawn);
    }
    for (auto& [k, v] : g_callers) ffcc::status::count("sim_step_callers", k.c_str(), (long long)v);
}

}  // namespace ffcc::sim

extern "C" int port_sim_on(void) { return ffcc::sim::on() ? 1 : 0; }
// The GBA pictures: drawn again for the last 2 replayed fields, so the frame the clients finish just
// before the replay catches up is a real one (a GBA frame can straddle two fields): the picture and
// its CRC after a rollback are the unrolled run's (Q-c)
extern "C" int port_p6_quiet(void) { return (ffcc::sim::quiet() && live_from() > g_field + 2) ? 1 : 0; }
// in a quiet replayed field, the virtual tick the live fields start at (the boundary before field
// live_from(): boundary k falls at port_vtime_next_field() + (k - port_vi_fields() - 1) fields); else -1
extern "C" int64_t port_p6_live_tick(void) {
    if (!ffcc::sim::quiet()) return -1;
    const int64_t boundary = int64_t(live_from()) - 1;
    return port_vtime_next_field() + (boundary - int64_t(port_vi_fields()) - 1) * port_vi_field_ticks();
}

namespace {
// what the field about to run draws (and whether its VI wait restarts the frame), by the replay rule
void plan_step(uint32_t field) {
    g_step_draws = g_step_restart = false;
    if (!ffcc::sim::quiet() || g_rule == Rule::Off) return;
    if (g_rule == Rule::Q147) {
        g_step_draws = ffcc::sim::q147_draws();
        return;
    }
    const uint32_t end = live_from();
    if (end <= field) {   // not expected for a quiet field: drawn, as a field nothing is known about
        g_step_draws = true;
        return;
    }
    g_span.resize(end - field);
    for (uint32_t k = 0; k < end - field; ++k) {
        const ffcc::rplan::Field* l = log_of(field + k);
        if (l) {
            g_span[k] = *l;
        } else {
            g_span[k].known = false;
            g_span[k].ev.clear();
        }
    }
    // every texture's last copy before the live fields is wanted, whatever its history says. Predicting a copy
    // unused by the live frames ("carried" learned, then "proven frame-local" by distinct frames) failed on R6 three
    // times: a texture address an earlier effect had used copy-then-sample, reused by a new effect that copies once and
    // samples for ~700 frames, read as local; its quiet copy held the undrawn picture until the effect ended. The last
    // copy of each texture is all a later frame can see, so drawing it (and the draws it holds) needs no prediction
    // (FFCC_RB_PLAN_CARRIED=1: the history rule, kept as the measured control)
    static const bool s_carried = env_on("FFCC_RB_PLAN_CARRIED");
    const ffcc::rplan::Result r = s_carried
        ? ffcc::rplan::plan(g_span.data(), g_span.size(), &ffcc::rplan::Carried::fn, &g_carried)
        : ffcc::rplan::plan(g_span.data(), g_span.size(), [](const void*, void*) { return true; }, nullptr);
    g_step_draws = r.draw[0] != 0;
    g_step_restart = r.restart[0] != 0;
    ++g_plan_fields;
    if (g_step_draws) {
        ++g_plan_drawn;
        for (int b = 0; b < 3; ++b)
            if (r.why[0] & (1u << b)) ++g_plan_why[b];
    }
    if (g_step_restart) ++g_plan_restarts;
    if (field == g_replay_first && r.open) ++g_plan_open;
    // FFCC_RB_PLAN_LOG=1 (a diagnostic): each replayed field's decision, and at the replay's first field its span's logs
    static const bool s_log = env_on("FFCC_RB_PLAN_LOG");
    if (s_log) {
        std::fprintf(stderr, "[rplan] field %u end %u draw %d restart %d why %u copies %zu%s\n", field, end, int(g_step_draws),
                     int(g_step_restart), unsigned(r.why[0]), r.copies.size(), field == g_replay_first ? " (first)" : "");
        if (field == g_replay_first)
            for (uint32_t k = 0; k < g_span.size(); ++k) {
                std::string s;
                for (const auto& e : g_span[k].ev) {
                    static const char* kName = "?DSCXBEV";
                    s += kName[e.kind < 8 ? e.kind : 0];
                    if (e.flags & ffcc::rplan::kOffscreen) s += 'o';
                    if (e.kind == ffcc::rplan::kCopy || e.kind == ffcc::rplan::kSample)
                        s += std::to_string(uintptr_t(e.dest) & 0xFFFFFF);
                    if (e.kind == ffcc::rplan::kClear) s += "/" + std::to_string(e.flags & 31);
                    s += ' ';
                }
                std::fprintf(stderr, "[rplan]   %u%s: %s\n", field + k, g_span[k].known ? "" : " (unknown)", s.c_str());
            }
    }
    // the plant: the texture of the latest copy the plan wants (no later field of the replay has one) is copied into
    // by none of this field's copies, so it keeps an earlier frame's content (a first plant skipped only the wanted
    // copy: an earlier copy into the same texture in the field left it all but equal, unseen by 400 captures)
    if (g_plant_skip && !g_plant_done && !r.copies.empty() && r.copies[0].first == 0) {
        aurora_gx_plant_skip_copy(r.copies[0].second, ~0u);
        g_plant_done = g_plant_armed = true;
        ++g_plants;
    }
}
}  // namespace

extern "C" void port_sim_step(const SimInputs* in) {
    apply(in);
    // the frontier (the first field never run) for every driver: the offline one sets it from its input
    // history, a live session's (port/p6/net.cpp, its own driver) only here, so "the last replayed fields"
    // (port_p6_quiet, and the last replayed draws) are known in a session too (before: 0 there, so a session's
    // replays drew no GBA picture at all)
    if (!g_replaying && in->field + 1 > g_frontier) g_frontier = in->field + 1;
    g_field = in->field;   // a session's driver restores inside the boundary: the field now run
    // a step back (a restore): every copy made since this field's last run started, and the frame the
    // tip left recording, hold content from after it (Aurora patch 0067's taint, reported at the live VI waits)
    if (g_steps && in->field <= g_last_step_field) {
        const uint32_t i = in->field % kHist;
        aurora_gx_taint_copies_since(g_log_field[i] == in->field ? g_seq0[i] : 0, AURORA_GX_TAINT_RESTORED);
        g_replay_first = in->field;
        g_plant_done = false;
        if (g_step_back) g_step_back();
    }
    g_last_step_field = in->field;
    if (g_plant_armed) {   // the plant covers one field
        aurora_gx_plant_skip_copy(nullptr, 0);
        g_plant_armed = false;
    }
    // Aurora patch 0029: a quiet replayed field records no draws (its present is skipped, main.cpp),
    // but for the fields a later picture needs (the plan; before, the last fields and the copies)
    plan_step(in->field);
    const bool draws = ffcc::sim::replay_draws();
    ffcc::sim::g_step_drew = draws;
    aurora_gx_set_resim(ffcc::sim::quiet() && !draws);
    if (draws && live_from() > g_field + 2) ++g_copy_draws;   // drawn outside the replay's last 2 fields
    if (draws) ffcc::sim::g_drawn = true;   // the frame's VI wait ends it, quiet or not (take_drawn)
    // FFCC_RB_PLANT_REPLAY_STATE=1, the replay-state check's plant (tools/p6/replay_state_tests.py): a quiet
    // replayed field whose draws are skipped changes game state (one MEM1 byte, 0x817FFFD0), as a skipped draw whose
    // result the game read back would: the replayed digest must differ from the field's first run
    static const bool s_plant_state = env_on("FFCC_RB_PLANT_REPLAY_STATE");
    if (s_plant_state && ffcc::sim::quiet() && !draws) ++reinterpret_cast<volatile uint8_t*>(uintptr_t(0x817FFFD0u))[0];
    const unsigned long long copies0 = aurora_gx_tex_copies();
    aurora_gx_copy_events_mark();   // the field's first draw and samples are logged
    const unsigned long long ev0 = aurora_gx_copy_events();
    g_vi_at = ~0ull;
    g_flips.clear();
    const long long row0 = ffcc::runtime::current_row();
    ++g_steps;
    ++g_callers[g_caller];
    void* to = g_resume ? g_resume : port_fiber_handle_of_current();
    g_resume = nullptr;
    const uint32_t field = in->field;
    if (g_step_pre) g_step_pre(field);
    SwitchToFiber(to);   // the game runs to the next boundary, which parks it back to the driver
    {   // the texture copies this run of the field made, by destination
        const uint32_t i = field % kHist;
        g_row_field[i] = field;   // and whether a game frame started in it (replay_start)
        g_row_known[i] = true;
        g_row_started[i] = ffcc::runtime::current_row() != row0;
        const unsigned long long copies1 = aurora_gx_tex_copies();
        g_copy_field[i] = field;
        g_copied[i] = copies1 != copies0;
        g_copy_n[i] = 0;
        for (unsigned long long n = copies0; n < copies1; ++n) {
            const void* d = aurora_gx_tex_copy_dest(n);
            if (!d || g_copy_n[i] >= kCopyDests) {   // out of the ring, or too many: copies everywhere
                g_copy_n[i] = kCopyDests + 1;
                break;
            }
            bool seen = false;
            for (int k = 0; k < g_copy_n[i]; ++k) seen = seen || g_copy_dest[i][k] == d;
            if (!seen) g_copy_dest[i][g_copy_n[i]++] = d;
        }
    }
    if (!g_replaying && g_copied[field % kHist]) ++g_copy_live_fields;
    g_seq0[field % kHist] = copies0;   // this run's log, read by later replays' plans
    record_log(field, ev0, aurora_gx_copy_events());
    if (g_step_post) g_step_post(field);
}
