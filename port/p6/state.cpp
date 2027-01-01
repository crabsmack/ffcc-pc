// port/p6/state.cpp: the section table, the incremental snapshot ring and the partitioned
// digest (port/p6/state.h has the design and the switches).
//
// Incremental snapshots: each paged region (MEM1, ARAM, the statics' chunks) keeps a shadow (its
// contents at the newest save) and a hash per unit. A save logs, for every unit written since the
// newest save, the unit's previous contents (the shadow's) into the new slot's undo log, then updates
// the shadow and the unit's hash. A restore to slot t first puts back every unit written since the
// newest save (from the shadow), then applies the undo logs from the newest slot down to t + 1. The
// small sections (irq, dvd, held, the key queue, the stacks, the GBA clients) are full copies per slot.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "state.h"

#include <aurora/card.h>
#include <aurora/dvd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <thread>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif
#if defined(__linux__)
#include <sys/mman.h>
#endif

#include "../runtime/rows.h"
#include "../runtime/runtime.h"
#include "../sdk/aurora_bridge.h"
#include "rb_section.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "sim.h"
#include "../p5/drawonly.h"

extern "C" void* ARGetStorageAddress(void);
extern "C" unsigned int ARGetSize(void);
// port/p5/drawonly.cpp: the picture's host-side map cull, saved and restored with each slot
extern "C" size_t port_drawonly_rb_size(void);
extern "C" void port_drawonly_rb_save(unsigned char* out, size_t n);
extern "C" size_t port_drawonly_rb_restore(const unsigned char* p, size_t n);
namespace ffcc::gba {
int rb_save_chan(int c, std::vector<uint8_t>& out);
bool rb_restore_chan(int c, const uint8_t* blob, size_t n);
bool rb_can_restore_chan(int c, const uint8_t* blob, size_t n);
uint64_t rb_digest_chan(int c);
void rb_backend_save(std::vector<uint8_t>& out);
uint64_t rb_portable_digest(const uint8_t* blob, size_t n);
size_t rb_backend_restore(const uint8_t* p, size_t n);
bool rb_backend_plant(std::string& where);       // R2's flips, their owner's (port/gba/backend.cpp)
bool rb_plant_chan(int c, std::string& where);
void rb_retain_chan(int c, const uint64_t* hashes, size_t n);   // backend.cpp: the frames live slots name
void set_run_timing(bool on);   // backend.cpp: the native clients' run time, summed
double run_us();
namespace native {
bool blob_frame_hash(const uint8_t* blob, size_t size, uint64_t* hash);   // native.h
void inc_counts(uint64_t out[6]);   // native.h: the incremental saves' counters
std::string save_profile();         // native.h: a client save's mean time by part
bool digest_blob(const uint8_t* blob, size_t size, std::vector<uint64_t>& parts, uint64_t* master);   // native.h
std::string blob_stats_text(const uint8_t* blob, size_t size);   // native.h: a diagnostic
}
}  // namespace ffcc::gba

namespace {

constexpr uintptr_t kMem1 = 0x80000000u;
constexpr size_t kMem1Size = 0x01800000u;
constexpr size_t kPage = 4096;
using ffcc::state::kSlots;   // state.h (the histories a restore replays from are sized from it)
constexpr int kChans = 8;   // the native GBA clients: 0-3, and players 5-8's 4-7 (absent ones save nothing)

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}
double g_us = 0;
double now_us() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * g_us;
}

uint64_t hash64(const void* p, size_t n, uint64_t seed = 0xcbf29ce484222325ull) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    uint64_t h[4] = {seed, seed ^ 0x9E3779B97F4A7C15ull, seed ^ 0xC2B2AE3D27D4EB4Full, seed ^ 0x165667B19E3779F9ull};
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        std::memcpy(v, b + i, 32);
        for (int k = 0; k < 4; ++k) {
            h[k] = (h[k] ^ v[k]) * 0x100000001b3ull;
            h[k] ^= h[k] >> 31;
        }
    }
    for (; i < n; ++i) h[0] = (h[0] ^ b[i]) * 0x100000001b3ull;
    uint64_t r = h[0];
    for (int k = 1; k < 4; ++k) r = (r ^ h[k]) * 0x9E3779B97F4A7C15ull;
    return r ^ (r >> 29) ^ n;
}
uint64_t combine(const uint64_t* h, size_t n, uint64_t seed) { return hash64(h, n * 8, seed); }

struct Stat {
    std::vector<float> all;
    double sum = 0, max = 0;
    uint64_t n = 0;
    void add(double v) {
        sum += v, ++n, max = std::max(max, v);
        if (all.size() < 400000) all.push_back(float(v));
    }
    double pct(double q) const {
        if (all.empty()) return 0;
        std::vector<float> s = all;
        const size_t k = size_t(q * double(s.size() - 1));
        std::nth_element(s.begin(), s.begin() + long(k), s.end());
        return s[k];
    }
};
void put_stat(FILE* f, const char* name, const Stat& s) {
    std::fprintf(f, "\"%s\": {\"n\": %llu, \"mean\": %.3f, \"p50\": %.3f, \"p99\": %.3f, \"max\": %.3f},\n", name,
                 (unsigned long long)s.n, s.n ? s.sum / double(s.n) : 0.0, s.pct(0.5), s.pct(0.99), s.max);
}

// ---- a paged region: units of up to 4 KiB with a shadow and a hash each ------------------------------
struct Unit {
    uint8_t* p;
    uint32_t n;
    uint32_t off;   // in the shadow
};
struct Undo {        // one unit's contents at the previous save
    std::vector<uint32_t> unit;
    std::vector<uint64_t> hash;
    std::vector<uint8_t> data;   // unit sizes summed, in order
    void clear() { unit.clear(), hash.clear(), data.clear(); }
};
enum class Track { WriteWatch, Fault, Compare };
struct Region {
    std::string name;            // the section
    Track track = Track::Compare;
    std::vector<Unit> units;
    std::vector<uint8_t> shadow;
    std::vector<uint64_t> hash;  // per unit, of the shadow
    std::vector<uint64_t> phash; // statics: per unit, the portable view's hash of the shadow (cached)
    std::vector<uint8_t> pvalid;
    std::vector<uint64_t> pchunk;      // MEM1, ARAM: the portable view's hash per 4 KiB of the region (from
    std::vector<uint8_t> pchunk_ok;    // its own start, not the host's pages: ARAM's buffer is not page aligned)
    // statics: the portable view per symbol (the layouts differ between builds: a hash per symbol by its
    // key, summed); each unit's symbols, for invalidation
    struct PSym {
        uint8_t* p;
        size_t n;
        uint64_t key;
        std::string name;   // the key itself (the dumps name the symbols)
        uint64_t base = 0;  // its portable hash when the table was built (a symbol counts once it changed)
    };
    std::vector<PSym> psyms;
    std::vector<uint64_t> psym_hash;
    std::vector<uint8_t> psym_ok;
    std::vector<std::vector<uint32_t>> unit_syms;
    std::vector<uint8_t> dirty_mark;   // Fault: written since the newest save
    std::vector<uint32_t> dirty;       // scratch
    std::vector<int> part_of;          // per unit: the digest partition (index into parts)
    std::vector<int> parts;            // partition ids this region feeds
    uint8_t* base = nullptr;           // WriteWatch / Fault: the region's start (page aligned)
    size_t size = 0;
};
std::vector<Region> g_regions;   // mem1, aram, then each statics section

// ---- the statics' sections (the link map's table) -------------------------------------------------
struct StaticSym {
    uint8_t* p;
    size_t n;
    std::string owner, obj, name;
    std::string key;   // build-independent: object stem | variable name (tools/p6/mapstate.py, the 6th column)
};
bool token_match(const StaticSym& s, const std::string& tok) {
    if (tok.rfind("owner:", 0) == 0) return s.owner == tok.substr(6);
    if (tok.rfind("obj:", 0) == 0) return s.obj.find(tok.substr(4)) != std::string::npos;
    if (tok.rfind("sym:", 0) == 0) return s.name.find(tok.substr(4)) != std::string::npos;
    return false;
}
std::vector<std::string> split(const char* s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char* p = s; p && *p; ++p) {
        if (*p == ',') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += *p;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}
// In order: a symbol goes to the first section whose tokens match it (after the skip list).
const std::pair<const char*, const char*> kStaticSections[] = {
    {"aurora_ar", "obj:AR.cpp"},
    {"game", "owner:game"},
    {"sdk", "owner:sdk"},
    {"msl", "owner:msl"},
    {"port_sdk", "owner:port_sdk"},
    {"port_audio", "owner:port_audio"},
    {"port_runtime", "owner:port_runtime"},
    {"port_main", "owner:port_main"},
    {"port_dm", "owner:port_dm"},
};
// Never in a statics section: observers and presentation, the fiber registry, and what is serialized
// explicitly (irq.cpp, the DVD bridge, the held map, the key queue and its source)
const char* kSkip = "obj:port__sdk__fiber.cpp,obj:port__sdk__irq.cpp,obj:port__sdk__aurora_bridge.cpp,obj:port__status.cpp,"
                    "obj:port__gba__backend.cpp,"   // its channels serialized (gba_backend); the rest tooling
                    "obj:port__present_log.cpp,obj:port__pacer.cpp,obj:port__options.cpp,owner:port_p6,owner:port_debug,"
                    "owner:port_p5,owner:port_hud,sym:s_report@,sym:g_rb_blob@,sym:g_rb_saved@,sym:?g_held@,"
                    "sym:?g_keys@,sym:?g_key_next@,sym:?g_src,sym:?g_xfer@,"
                    // the run's screenshots (runtime.cpp's capture: an observer; restored with the state it
                    // re-took an earlier row into the next row's file, the first R6 cell)
                    "sym:?g_capture_,sym:?g_cap_,sym:?g_captures_written@,sym:?g_stream@,sym:poll_capture@,"
                    // main.cpp's pipeline warm-up observers (P5 FIX3: Aurora's compile threads' timing;
                    // measured, digest_tests: g_pipe_warm_row -1 in one process, 1188 in the other)
                    "sym:?g_pipe_,"
                    // a live present's observers: a quiet replay presents nothing, so a static only
                    // the live VI wait writes (main.cpp's g_present_efb, gba_pads' g_present_row) differs after a
                    // replay from a peer that presented the tick: R6's 3p-0ms fork at tick 134, the first present
                    "sym:?g_present_,"
                    // main.cpp's Aurora frame state: whether a frame is open, and frame_rate's
                    // ended live frame awaiting its slots, are Aurora's and the presentation's, not the game's. Restored,
                    // a replay began with no frame while the boundary's value said none was needed (a
                    // crash), or began a second frame over an open one (a hang in acquire_frame_slot)
                    "sym:?g_frame_begun@,sym:?g_in_vi_wait@,"
                    // main.cpp's online wait (an observer of the session's pumps; its std::string title was
                    // restored raw: tools/p6/state_census.py)
                    "sym:?g_nw@,"
                    // the diagnostics' switches, each read from the environment at its first use (runtime.cpp's rows and logs):
                    // a quiet replay records no row, so a first use inside a rewound field left them unread
                    "sym:vm_stack_gc_base,sym:vm_log_wanted,sym:vm_fop_wanted,sym:file_log_wanted,sym:port_ax_log_pb_wanted,"
                    "sym:port_diag_row,sym:port_party_log_row,sym:port_rand_note,"
                    // the sound output's own state (audio/ai.cpp): the device's thread shares it
                    "sym:s_ao_,"
                    // RetroAchievements (owner port_main by path): on online,
                    // the client sees the confirmed timeline only and is never rolled back; restored raw, its notice
                    // (std::string, std::vector members) and its record of what was evaluated would be put back
                    "obj:port__achievements__,"
                    // the launcher's own (its process never plays) and the lobby's listing of a game being played, whose
                    // strings and connections a rewind would put back raw
                    "obj:port__online__,"
                    // Android's clocks, screen and touch buttons (the pads' samples are what a rollback keeps)
                    "obj:port__compat__linux__android_app.cpp";

// ---- the small sections ----------------------------------------------------------------------------
struct FiberSave {
    void* fiber;   // its own object, which outlives the thread while a slot names it
    uint64_t id;
    int started;
    uint64_t* slot;
    uint64_t sp;
    uintptr_t top;
    std::vector<uint8_t> stack;
};
// an owed completion (completed on the host, delivered at a later boundary) in a slot.
// kind 0: a static closure (fn and arg in the exe's image: the card's held callbacks, port/runtime);
// kind 1: an Aurora DVD record (patch 0030) and its staged bytes, shared between slots (a completed
// record's bytes never change)
struct StageBlob {
    std::vector<uint8_t> bytes;
    uint64_t hash = 0;
};
struct OwedRec {
    port_irq_owed e{};
    int kind = 0;
    AuroraDvdRbRecord rec{};
    std::shared_ptr<const StageBlob> stage;
};
// The memory card (Aurora patch 0032): with async card
// writes (patch 0009) the image lives in memory and a CARD op changes it at once, so a rollback must
// take it back too. Per channel: the image's generation, the metadata (copied every save: ~80 KB) and
// the image, shared between slots while its generation stays (16 MiB copied only after a write)
struct CardImage {
    std::vector<uint8_t> bytes;
    uint64_t hash = 0;
};
struct CardSave {
    uint64_t gen = 0;   // 0: no raw async card on the channel
    std::shared_ptr<const CardImage> meta;   // the metadata bytes (CardImage: bytes + hash)
    std::shared_ptr<const CardImage> image;
};
struct Slot {
    uint32_t field = 0;
    bool valid = false;
    std::vector<Undo> undo;      // per region
    std::vector<OwedRec> owed;
    CardSave card[2];
    std::vector<uint8_t> irq, dvd, held, keys, backend;
    std::vector<uint8_t> draw;   // the picture's host-side map cull (port/p5/drawonly.cpp), not digested
    std::vector<FiberSave> fibers;
    std::vector<uint8_t> threads;   // the scheduler's thread records
    uint64_t next_fid = 0;
    std::vector<uint8_t> gba[kChans];
    int gba_saved[kChans] = {};
    // the finished frame each client's blob names (native.h blob_frame_hash), read once when the slot is saved
    // (the retain list was re-read from every slot's blob on every save, 24 slots x 8 clients)
    uint64_t gba_frame[kChans] = {};
    bool gba_frame_ok[kChans] = {};
    void* resume = nullptr;
    uint64_t churn = 0;
    std::vector<std::vector<uint64_t>> verify_hash;   // FFCC_RB_VERIFY: every unit's hash at the save
};
Slot g_ring[kSlots];
uint64_t s_verify_restore_bad = 0;
std::string s_verify_first;
int g_newest = -1;         // ring index of the newest slot
bool g_shadowed = false;   // the shadows were filled (the first save)
bool g_enabled = false, g_snap_every = false, g_verify = false;
uint32_t g_selftest_field = 0;
std::string g_selftest_report;

std::vector<std::string> g_part_names;
int g_part_irq, g_part_dvd, g_part_held, g_part_keys, g_part_backend, g_part_stacks, g_part_gba0, g_part_owed, g_part_card;
uint64_t s_card_exports = 0, s_card_restores = 0, s_card_changed = 0;
bool g_owed_on = true;   // save/restore legal while a completion is owed (FFCC_RB_OWED=0: refused, the old rule)
uint64_t s_owed_saves = 0, s_owed_restores = 0, s_owed_records = 0, s_owed_bytes_max = 0, s_owed_discarded = 0;

// stats
Stat s_save_gba_us, s_save_regions_us;   // a save's parts: the GBA blobs; MEM1 + ARAM + statics
Stat s_save_us, s_digest_us, s_save_digest, s_restore_us, s_dirty_mem1, s_dirty_aram, s_dirty_statics, s_bytes;
std::vector<uint8_t> g_gba_tmp[kChans];
// FFCC_RB_ROLLBACK (on_boundary)
uint32_t g_rb_depth = 0, g_rb_every = 0, g_rb_from = 600, g_rb_target = 0, g_rb_last = 0, g_rb_load = 0;
// FFCC_RB_ROLLBACK's 4th field, the windows' phase (a rollback where (field + PHASE) % EVERY == 0), so
// two runs' windows can cover every field between them (tools/p6/replay_state_tests.py's coverage legs)
uint32_t g_rb_phase = 0;
uint32_t g_rb_floor = 1;           // the replayed field saved (load + this; 0: none)
bool g_replay_saves_all = false;   // FFCC_RB_REPLAY_SAVES=all: every replayed field saved (before)
double g_rb_t0 = 0;
Stat s_rollback_ms;
// rb.json "profile" (R4's breakdown): each step of a save, of the digest after it and of a restore, MEM1 /
// ARAM / each statics section, and the fields between boundaries (replayed: drawn or quiet; live), each with the
// native GBA clients' share. Two QPC reads a step (~50 ns): always on with the table, so a failing R4 run's own
// report says where the time went (2026-12-10: R4 failed its first whole run and nothing said which part grew)
enum ProfStep {
    kSvChecks, kSvOwed, kSvGba, kSvMem1, kSvAram, kSvStatics, kSvCard, kSvSer, kSvStacks, kSvRetain,
    kDgClean, kDgRegions, kDgSer, kDgStacks, kDgOwed, kDgCard, kDgGba,
    kRsChecks, kRsDrain, kRsRevert, kRsUndo, kRsSer, kRsCard, kRsGba, kRsStacks, kProfN
};
const char* const kProfName[kProfN] = {
    "save_checks", "save_owed", "save_gba", "save_mem1", "save_aram", "save_statics", "save_card", "save_serialized",
    "save_stacks", "save_retain",
    "digest_clean", "digest_regions", "digest_serialized", "digest_stacks", "digest_owed", "digest_card", "digest_gba",
    "restore_checks", "restore_drain", "restore_revert", "restore_undo", "restore_serialized", "restore_card",
    "restore_gba", "restore_stacks"};
Stat s_prof[kProfN];
std::vector<Stat> s_region_save_us;   // per region (g_regions' order): the save's compare + copies
std::vector<double> s_region_bytes;   // per region: the bytes tracked
struct Lap {
    double t;
    double take() {   // the time since the last lap, not yet counted (a step in two pieces)
        const double n = now_us(), d = n - t;
        t = n;
        return d;
    }
    void lap(ProfStep k, double before = 0) { s_prof[k].add(before + take()); }
};
// the planted costs (the cost check's own control): FFCC_RB_PLANT_SAVE_US=N spins N us in every save that
// passes its refusal checks, FFCC_RB_PLANT_REPLAY_US=N in every replayed field (field_replay_ms); off unless set
void plant_spin(double us) {
    if (us <= 0) return;
    const double until = now_us() + us;
    while (now_us() < until) {
    }
}
double plant_us(const char* var) { return env(var) ? std::atof(env(var)) : 0.0; }
Stat s_field_replay_ms, s_field_replay_drawn_ms, s_field_replay_quiet_ms, s_field_live_ms;
Stat s_field_replay_gba_ms, s_field_live_gba_ms;
double g_field_t = 0, g_field_gba = 0;   // the last boundary's exit (now_us, ffcc::gba::run_us)
uint64_t s_rb_refused = 0, s_replay_saved = 0, s_replay_unsaved = 0;
// FFCC_RB_ROLLBACK_PERTURB=MASK (the measurement): the live fields a rollback will take back
// (the P before each rollback field) run with player 1's GBA keys XOR MASK, as a session's mispredicted
// remote row would; the replay applies the history's real keys. So the live run before an episode drew
// what the corrected one doesn't, as in a session, in one process and deterministic.
uint16_t g_rb_perturb = 0;
uint16_t g_rb_keys_at[256] = {};   // player 1's keys after each field's events (by field % 256)
uint64_t s_rb_perturbed = 0;
void rb_perturb_filter(SimInputs* in) {
    const uint32_t f = in->field;
    uint16_t keys = g_rb_keys_at[(f - 1) & 255];
    for (int k = 0; k < in->n[0]; ++k) keys = in->ev[0][k].keys;
    g_rb_keys_at[f & 255] = keys;
    const uint32_t into = g_rb_every ? (f + g_rb_phase) % g_rb_every : 0;
    if (ffcc::sim::replaying() || f < g_rb_from || into < g_rb_every - g_rb_depth || in->n[0] >= kSimEvents) return;
    if (!(port_gba_ports() & 1)) return;
    in->ev[0][in->n[0]++] = SimKeyEvent{port_vtime_since_boot(), uint16_t(keys ^ g_rb_perturb)};
    ++s_rb_perturbed;
}
uint64_t s_saves = 0, s_refused = 0, s_restores = 0, s_verify_missed = 0, s_fault_pages = 0;
std::map<std::string, uint64_t> s_refused_why;
double g_last_save = 0, g_last_digest = 0, g_last_restore = 0;

int part_id(const std::string& n) {
    for (size_t i = 0; i < g_part_names.size(); ++i)
        if (g_part_names[i] == n) return int(i);
    g_part_names.push_back(n);
    return int(g_part_names.size() - 1);
}

// ---- write faults (ARAM; MEM1 too on Linux, which has no write watch) ---------------------------------
// A tracked page is read-only from its save on; its first write faults, marks the unit and makes the
// page writable again. On Linux the protection is mprotect itself (the Win32 subset's VirtualProtect
// reads /proc/self/maps for the old protection: too slow, and not for a signal handler)
#if defined(__ANDROID__)
// FFCC_RB_MEM1_FAULTS=0: MEM1 and ARAM compared with the last save instead of protected (slow). For the emulator only, whose
// arm64 translation doesn't always deliver a write fault to the handler
bool g_no_faults = false;
#else
constexpr bool g_no_faults = false;
#endif
void page_protect(void* p, size_t n, bool ro) {
    if (g_no_faults) return;
#if defined(__linux__)
    mprotect(p, n, ro ? PROT_READ : PROT_READ | PROT_WRITE);   // (takes a tagged address)
#else
    DWORD old;
    VirtualProtect(p, n, ro ? PAGE_READONLY : PAGE_READWRITE, &old);
#endif
}
Region* g_aram = nullptr;
Region* g_fault_regions[2] = {};   // the regions tracked by faults (ARAM; MEM1 without a write watch)
// FFCC_RB_WATCH=ADDR (a diagnostic, fault-tracked regions only: MEM1 on Linux or with FFCC_RB_MEM1_FAULTS=1):
// each first write to ADDR's page after a save is logged (the writer's PC, image-relative, and the address)
// in the digest log (FFCC_RB_DIGEST_LOG, "# watch" lines)
uintptr_t g_watch_page = 0;
// arm64 Android tags heap pointers in their top byte, and a fault's address comes without it: ARAM (malloc'd) is compared
// untagged. Without this no ARAM fault found its region (measured on a Pixel 11 Pro, 2026-12-30: a crash at the first one;
// the emulator has no tags)
#if defined(__ANDROID__) && defined(__aarch64__)
constexpr uintptr_t kAddrBits = (uintptr_t(1) << 56) - 1;
#else
constexpr uintptr_t kAddrBits = ~uintptr_t(0);
#endif
struct WatchHit {
    uintptr_t pc, addr;
};
WatchHit g_watch[64];
int g_watch_n = 0;
LONG WINAPI write_fault(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->ExceptionRecord->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto a = uintptr_t(e->ExceptionRecord->ExceptionInformation[1]);
    for (Region* r : g_fault_regions) {
        if (!r) continue;
        const auto lo = uintptr_t(r->base) & kAddrBits;
        if (a < lo || a >= lo + r->size) continue;
        // units sit on absolute page boundaries (unit 0: the partial head), so a page's unit is its index
        // counted from the page holding the region's start
        const uintptr_t pg = a & ~uintptr_t(kPage - 1);
        const size_t u = (pg - (lo & ~uintptr_t(kPage - 1))) / kPage;
        if (pg == g_watch_page && g_watch_n < 64)   // FFCC_RB_WATCH: who writes this page (the first write per save)
            g_watch[g_watch_n++] = {uintptr_t(e->ExceptionRecord->ExceptionAddress), a};
        page_protect(reinterpret_cast<void*>(pg), kPage, false);
        if (u < r->dirty_mark.size()) r->dirty_mark[u] = 1;
        ++s_fault_pages;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
void protect_unit(Region& r, size_t u) {
    const Unit& x = r.units[u];
    if ((uintptr_t(x.p) & (kPage - 1)) || x.n != kPage) return;   // partial units: compared, not protected
    page_protect(x.p, kPage, true);
}
void protect_aram_unit(size_t u) { protect_unit(*g_aram, u); }

// ---- building the table --------------------------------------------------------------------------------
void add_paged(const std::string& name, uint8_t* p, size_t n, Track t, int parts_per_mib) {
    Region r;
    r.name = name;
    r.track = t;
    r.base = p;
    r.size = n;
    // units on absolute page boundaries (a partial head and tail)
    uint8_t* q = p;
    uint8_t* end = p + n;
    while (q < end) {
        uint8_t* next = reinterpret_cast<uint8_t*>((uintptr_t(q) + kPage) & ~uintptr_t(kPage - 1));
        if (next > end) next = end;
        r.units.push_back(Unit{q, uint32_t(next - q), uint32_t(q - p)});
        q = next;
    }
    if (parts_per_mib) {
        for (size_t i = 0; i < n / 0x100000u; ++i) r.parts.push_back(part_id(name + "_" + std::to_string(i)));
        for (auto& u : r.units) r.part_of.push_back(r.parts[std::min<size_t>(r.parts.size() - 1, (u.off) / 0x100000u)]);
    } else {
        r.parts.push_back(part_id(name));
        r.part_of.assign(r.units.size(), r.parts[0]);
    }
    r.hash.assign(r.units.size(), 0);
    r.dirty_mark.assign(r.units.size(), 0);
    g_regions.push_back(std::move(r));
}

// Host-pointer residue the masking can't see, measured in two processes (digest_tests.py, mp2_linkup):
// a 64-bit native pointer in a GameCube-layout field whose other half the game then overwrote (its
// struct keeps the 32-bit slot): 4 bytes each, by symbol + offset; zeroed in the portable view
std::vector<uintptr_t> g_residue;
// P-W1: the draw-only statics, read as 0 in the portable view (state.h add_drawonly):
// the fields port/p5/drawonly_game.cpp registers, and these whole symbols, by name. Each carries how it
// is proven draw-only:
//   g:  by the code: the GX register caches of the game's gxfunc.cpp (referenced only by its _GXSet*
//       wrappers, which read them only to skip a GX call), CBound's frustum statics (every reader,
//       CheckFrustum0, runs after CBound::SetFrustum in the same call: what is left between is never read)
//   d:  by the write check (port/p5/drawonly.cpp, FFCC_P5_DRAWONLY_CHECK): written only inside drawing
//       orders (the current draw material, MaterialMan's normal-array size, a light's ambient colour cache,
//       the particles' sorted draw list, the full-screen shadow's eye and target)
const char* kDrawOnlySyms[] = {
    "g:?s_GXSetTevColorIn_Reg@@", "g:?s_GXSetTevAlphaIn_Reg@@", "g:?s_GXSetTevColorOp_Reg@@", "g:?s_GXSetTevAlphaOp_Reg@@",
    "g:?s_GXSetTevOrder_Reg@@", "g:?s_GXSetTevSwapMode_Reg@@", "g:?s_GXSetTevSwapModeTable_Reg@@",
    "g:?s_GXSetAlphaCompare_Reg@@", "g:?s_GXSetBlendMode_Reg@@", "g:?s_GXSetNumTevStages_nStages@@",
    "g:s_f_vpos", "g:s_f_lvmtx",
    // the particles' GX caches (pppPart.cpp: read only to skip a GX blend, fog or projection call)
    "g:s_blend_mode", "g:s_fog_mode", "g:s_fog_blend_mode", "g:s_zoff",
    // a particle program's scratch matrices (pppRyjMegaBirthModel.cpp: used only inside its draw,
    // pppRyjDrawMegaBirthModel, each set there before it is read)
    "g:g_matTmp", "g:g_matKeep",
    // the C library's error number: pow and sqrt set it (a picture drawn in between does too), nothing in the game reads it
    "g:errno",
    "d:?g_drawMaterial@@", "d:?s_portNrmBytes@CMaterialMan@@", "d:?s_portNrmLE@CMaterialMan@@",
    "d:?color@?1??SetAmbientAlpha@CLightPcs@@", "d:?ppvDrawMng@@", "d:?g_shadow_pos@@", "d:?g_shadow_refpos@@",
};
struct DrawOnly {
    uintptr_t p;
    size_t n;
    std::string name;
};
std::vector<DrawOnly>& drawonly_list() {
    static auto* v = new std::vector<DrawOnly>;   // static init order: built on first use, never destroyed
    return *v;
}
std::vector<std::pair<uintptr_t, uintptr_t>> g_drawonly;   // [lo, hi) zeroed by mask_buf
std::vector<std::string> g_drawonly_names;                // each range's symbol or field
bool drawonly_masked() {
    static const bool on = !(env("FFCC_P5_DRAWONLY_MASK") && !std::strcmp(env("FFCC_P5_DRAWONLY_MASK"), "0"));
    return on;
}
const std::pair<const char*, uint32_t> kResidue[] = {
    {"?LightPcs@@3VCLightPcs@@A", 0x6e4}, {"?LightPcs@@3VCLightPcs@@A", 0x79c},
    {"?PartMng@@3VCPartMng@@A", 0x432c}, {"?PartMng@@3VCPartMng@@A", 0x44a4},
};

// The statics' portable view compares symbol by symbol, by key, so it leaves out
// what one build has and the other has not: the compilers' guards of a function's static (Microsoft's
// ?$TSS / ?$S, Itanium's "guard variable for ..."). FFCC_RB_STATICS_LIST=PATH writes the view's symbols
// (section, key, size): tools/p6/xbuild_digest.py compares the two builds' lists.
uint64_t symbol_hash(const uint8_t* p, size_t n, uint64_t key);   // the portable view, below
bool portable_symbol(const StaticSym& s) {
    if (s.name.find("?$TSS") != std::string::npos || s.name.rfind("?$S", 0) == 0) return false;
    if (s.name.rfind("guardvariablefor", 0) == 0) return false;
    return true;
}

void add_statics(const char* ranges) {
    FILE* f = std::fopen(ranges, "rb");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
    if (!f) {
        ffcc::status::set("rb_state_error", "FFCC_RB_RANGES unreadable");
        return;
    }
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    std::vector<StaticSym> syms;
    char line[2560];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long rva = 0, size = 0;
        char owner[128] = {}, obj[768] = {}, name[1024] = {}, key[512] = {};
        if (std::sscanf(line, "%llx %llx %127s %767s %1023s %511s", &rva, &size, owner, obj, name, key) < 4 || !size) continue;
        syms.push_back(StaticSym{base + rva, size_t(size), owner, obj, name, key[0] ? key : name});
    }
    std::fclose(f);
    std::vector<std::string> skip = split(kSkip);
    for (auto& t : split(env("FFCC_RB_SKIP_STATICS"))) skip.push_back(t);
    std::map<std::string, std::vector<std::pair<uint8_t*, size_t>>> by;
    std::map<std::string, std::vector<Region::PSym>> bysym;
    std::vector<std::string> listing;   // FFCC_RB_STATICS_LIST
    // a std container's bytes are a header pointing into the heap: never restored raw (a reallocation
    // inside a rollback window then frees what the header points at: measured, heap corruption in
    // mp4_field). The ones that are state are serialized sections (held, the key queue, the bridge, the
    // GBA channels); the rest are observers, tooling or constant after load
    // "?$allocator@": every other allocating std container by its allocator argument (cmd_request.cpp's
    // std::multimap was restored raw, which no name above matched); tools/p6/state_census.py checks the rest
    static const char* kContainers[] = {"?$vector@", "?$map@", "?$deque@", "?$basic_string@", "?$unordered_map@",
                                        "?$unordered_set@", "?$list@", "?$set@", "?$function@", "?$unique_ptr@",
                                        "?$shared_ptr@", "?$allocator@"};
    // a lock's bytes say which thread holds it now: restored, a free lock reads as held or a held one as free (the
    // sound ring's, 2026-12-25: a crash in the SDL thread and the game thread waiting for good)
    static const char* kLocks[] = {"mutex@std@@", "condition_variable", "Uonce_flag@std", "_RTL_SRWLOCK", "_RTL_CRITICAL_SECTION"};
    long long containers = 0, locks = 0;
    for (auto& s : syms)
        for (auto& [nm, off] : kResidue)
            if (s.name == nm && off + 4 <= s.n) g_residue.push_back(uintptr_t(s.p) + off);
    if (drawonly_masked()) {   // P-W1: the draw-only statics (kDrawOnlySyms, add_drawonly)
        long long nsym = 0, bytes = 0;
        for (auto& s : syms)
            for (const char* d : kDrawOnlySyms)   // decorated names by prefix, a file static's by its name
                if (d[2] == '?' ? s.name.rfind(d + 2, 0) == 0 : s.name == d + 2) {
                    g_drawonly.push_back({uintptr_t(s.p), uintptr_t(s.p) + s.n});
                    g_drawonly_names.push_back(std::string(d, 2) + s.name);
                    ++nsym, bytes += (long long)s.n;
                    break;
                }
        for (auto& d : drawonly_list()) {
            g_drawonly.push_back({d.p, d.p + d.n});
            g_drawonly_names.push_back(d.name);
            bytes += (long long)d.n;
        }
        ffcc::status::set("rb_state_drawonly_symbols", nsym);
        ffcc::status::set("rb_state_drawonly_fields", (long long)drawonly_list().size());
        ffcc::status::set("rb_state_drawonly_bytes", bytes);
    }
    for (auto& s : syms) {
        bool skipped = false;
        for (auto& t : skip) skipped = skipped || token_match(s, t);
        for (const char* c : kContainers) skipped = skipped || s.name.find(c) != std::string::npos;
        if (!skipped)
            for (const char* l : kLocks)
                if (s.name.find(l) != std::string::npos) {
                    skipped = true, ++locks;
                    break;
                }
        if (skipped) {
            containers += s.name.find("?$") != std::string::npos;
            continue;
        }
        for (auto& [sec, toks] : kStaticSections) {
            bool m = false;
            for (auto& t : split(toks)) m = m || token_match(s, t);
            if (m) {
                by[sec].push_back({s.p, s.n});
                if (portable_symbol(s)) {
                    bysym[sec].push_back({s.p, s.n, hash64(s.key.data(), s.key.size(), 0x5E7ull), s.key});
                    listing.push_back(std::string(sec) + " " + s.key + " " + std::to_string(s.n));
                }
                break;
            }
        }
    }
    ffcc::status::set("rb_state_templated_skipped", containers);
    ffcc::status::set("rb_state_locks_skipped", locks);
    for (auto& [sec, toks] : kStaticSections) {
        auto it = by.find(sec);
        if (it == by.end()) continue;
        auto& v = it->second;
        std::sort(v.begin(), v.end());
        Region r;
        r.name = sec;
        r.track = Track::Compare;
        r.parts.push_back(part_id(sec));
        uint32_t off = 0;
        uint8_t* cur = nullptr;
        size_t cur_n = 0;
        auto flush = [&]() {
            for (size_t o = 0; o < cur_n; o += kPage) {
                const uint32_t n = uint32_t(std::min(kPage, cur_n - o));
                r.units.push_back(Unit{cur + o, n, off});
                off += n;
            }
        };
        for (auto& [p, n] : v) {   // merged spans of the section's symbols
            if (cur && cur + cur_n >= p) {
                cur_n = size_t(std::max(cur + cur_n, p + n) - cur);
            } else {
                if (cur) flush();
                cur = p, cur_n = n;
            }
        }
        if (cur) flush();
        r.part_of.assign(r.units.size(), r.parts[0]);
        r.hash.assign(r.units.size(), 0);
        r.dirty_mark.assign(r.units.size(), 0);
        // the portable view's symbols and each unit's (units are in address order)
        r.psyms = std::move(bysym[sec]);
        for (auto& s : r.psyms) s.base = symbol_hash(s.p, s.n, s.key);
        r.psym_hash.assign(r.psyms.size(), 0);
        r.psym_ok.assign(r.psyms.size(), 0);
        r.unit_syms.assign(r.units.size(), {});
        for (uint32_t i = 0; i < r.psyms.size(); ++i) {
            const auto& s = r.psyms[i];
            auto it = std::upper_bound(r.units.begin(), r.units.end(), s.p, [](uint8_t* a, const Unit& u) { return a < u.p; });
            for (size_t u = size_t(it - r.units.begin()) - (it != r.units.begin() ? 1 : 0); u < r.units.size() && r.units[u].p < s.p + s.n; ++u)
                if (r.units[u].p + r.units[u].n > s.p) r.unit_syms[u].push_back(i);
        }
        g_regions.push_back(std::move(r));
    }
    if (const char* lp = env("FFCC_RB_STATICS_LIST"))
        if (FILE* lf = std::fopen(lp, "wb")) {
            for (auto& l : listing) std::fprintf(lf, "%s\n", l.c_str());
            std::fclose(lf);
        }
}

// ---- the small sections, serialized ------------------------------------------------------------------
void ser_irq(std::vector<uint8_t>& o) {
    uint32_t v[2];
    port_irq_rb_get(&v[0], &v[1]);
    o.assign(reinterpret_cast<uint8_t*>(v), reinterpret_cast<uint8_t*>(v) + 8);
}
void ser_dvd(std::vector<uint8_t>& o) {
    const size_t n = port_dvd_rb_save(nullptr, 0);
    o.resize(n * 4);
    port_dvd_rb_save(reinterpret_cast<uint32_t*>(o.data()), n);
}
void ser_keys(std::vector<uint8_t>& o) {
    o.resize(port_gba_keys_save(nullptr, 0));
    port_gba_keys_save(o.data(), o.size());
}
size_t restore_irq(const uint8_t* p, size_t n) {
    uint32_t v[2];
    if (n < sizeof v) return PORT_RB_SHORT;
    std::memcpy(v, p, sizeof v);
    port_irq_rb_set(v[0], v[1]);
    return sizeof v;
}

// Every serialized section's restore read its blob exactly (port/p6/rb_section.h): anything
// else is a format one side changed (the counted held section and R2's hand-copied plant). Counted in status
// rb_section_unread {section: bytes} / rb_section_short {section: restores} (tools/port/run.py fails the run), or,
// while R2's self-test plants a blob one byte long or short (g_read_claim), in the claim instead.
long long* g_read_claim = nullptr;
std::map<std::string, bool> s_read_reported;   // the first report of each section on stderr
void section_read(const char* sec, size_t len, size_t used) {
    if (used == len) return;
    if (g_read_claim) {
        ++*g_read_claim;
        return;
    }
    if (used == PORT_RB_SHORT) ffcc::status::count("rb_section_short", sec);
    else ffcc::status::count("rb_section_unread", sec, (long long)(len - used));
    if (!s_read_reported[sec]) {
        s_read_reported[sec] = true;
        std::fprintf(stderr, "[p6] restore of section %s: %s (blob %zu bytes)\n", sec,
                     used == PORT_RB_SHORT ? "the blob ended before its format" : "bytes left unread", len);
    }
}
// The serialized sections: each one's blob in a slot and its owner's restore (the order restore() applies them;
// the owed completions and the cards come between dvd and held)
using RestoreFn = size_t (*)(const uint8_t*, size_t);
struct SerSection {
    const char* name;
    std::vector<uint8_t> Slot::*blob;
    RestoreFn restore;
};
const SerSection kSerialized[] = {
    {"irq", &Slot::irq, restore_irq},
    {"dvd", &Slot::dvd, [](const uint8_t* p, size_t n) { return port_dvd_rb_restore(p, n); }},
    {"held", &Slot::held, ffcc::runtime::rb_held_restore},
    {"gba_bridge", &Slot::keys, [](const uint8_t* p, size_t n) { return port_gba_keys_restore(p, n); }},
    {"gba_backend", &Slot::backend, ffcc::gba::rb_backend_restore},
    {"drawonly", &Slot::draw, [](const uint8_t* p, size_t n) { return port_drawonly_rb_restore(p, n); }},
};
void restore_serialized(const SerSection& x, const Slot& s, const char* skip) {
    if (skip && !std::strcmp(skip, x.name)) return;
    const std::vector<uint8_t>& b = s.*x.blob;
    section_read(x.name, b.size(), x.restore(b.data(), b.size()));
}

// the address-free view of the parked stacks: per thread its id, depth and park site (image-relative)
uint64_t stacks_digest(bool portable = false) {
    const auto image = uintptr_t(GetModuleHandleW(nullptr));
    std::vector<uint64_t> v;
    for (size_t i = 0; i < port_fiber_count(); ++i) {
        uint64_t* slot;
        uintptr_t top;
        int started;
        uint64_t id;
        if (!port_fiber_info(i, &slot, &top, &started, &id)) continue;
        v.push_back(id);
        if (!started || !*slot) {
            v.push_back(0);
            continue;
        }
        // portable: no depth (the host main thread's stack holds the CRT's frames above main), no park site
        // (an offset in the image: another one in each build)
        if (portable) continue;
        v.push_back(top - *slot);
        uint64_t site = 0;
        std::memcpy(&site, reinterpret_cast<void*>(*slot + 232), 8);   // port_rb_park_switch's return address
        v.push_back(site - image);
    }
    return combine(v.data(), v.size(), 0x5743ull);
}
uint64_t* park_site_of_first() {
    for (size_t i = 0; i < port_fiber_count(); ++i) {
        uint64_t* slot;
        uintptr_t top;
        int started;
        uint64_t id;
        if (port_fiber_info(i, &slot, &top, &started, &id) && started && *slot)
            return reinterpret_cast<uint64_t*>(*slot + 232);
    }
    return nullptr;
}

// ---- dirty units ---------------------------------------------------------------------------------------
std::vector<void*> g_ww_addrs;
void find_dirty(Region& r, bool reset) {
    r.dirty.clear();
    if (r.track == Track::WriteWatch) {
        ULONG_PTR count = g_ww_addrs.size();
        ULONG gran = 0;
        if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0, r.base, r.size, g_ww_addrs.data(), &count, &gran) == 0)
            for (ULONG_PTR i = 0; i < count; ++i) r.dirty.push_back(uint32_t((uintptr_t(g_ww_addrs[i]) - uintptr_t(r.base)) / kPage));
        return;
    }
    for (size_t u = 0; u < r.units.size(); ++u) {
        const Unit& x = r.units[u];
        const bool fault_tracked = !g_no_faults && r.track == Track::Fault && !(uintptr_t(x.p) & (kPage - 1)) && x.n == kPage;
        if (fault_tracked ? r.dirty_mark[u] != 0 : std::memcmp(x.p, r.shadow.data() + x.off, x.n) != 0)
            r.dirty.push_back(uint32_t(u));
    }
}

// a save's (and a restore's revert's) parallel parts split over helper threads. One thread did
// it all, while the save + digest's p99 sat at its 1,000 us bound:
//   - the native GBA clients' saves (~110 us p50 for four): a client a chunk (save());
//   - the statics' compare (every Compare region against its shadow, ~3.2 MB): ~150 us mean, ~290 us p99;
//   - each dirty unit's two copies (the shadow into the undo log, the live bytes into the shadow) and its hash: MEM1's
//     ~110-280 dirty pages, ~1.1 us each.
// Each piece of work touches only its own state (a client's instance and blob; a verdict byte; an undo log's slice at
// an offset the calling thread laid out in unit order, the unit's shadow bytes and hash), so the blobs, undo logs,
// shadows and hashes are the bytes a single thread writes; the dirty lists are built in unit order on the calling
// thread. Chunks are claimed from a shared counter with the calling thread among the takers, so a helper the OS has
// not run yet only means fewer hands. A save or a revert holds the helpers awake for its span (Hold: they spin between
// its calls, then sleep); without a hold, each call wakes them and they sleep again 200 us after its last chunk.
// FFCC_RB_CMP_THREADS=N helpers (default 3, 1 with fewer than 8 hardware threads; 0: every piece on the calling thread, the control).
class Pool {
public:
    using Fn = void (*)(void* ctx, uint32_t i0, uint32_t i1);
    // fn(ctx, i0, i1) over [0, n) in chunks of `chunk`, returning when every chunk is done; on the calling thread alone
    // when there are no helpers or fewer than two chunks
    void parallel_for(uint32_t n, uint32_t chunk, Fn fn, void* ctx) {
        const uint64_t jobs = (uint64_t(n) + chunk - 1) / chunk;
        if (!start() || jobs < 2 || jobs >= kField) {
            if (n) fn(ctx, 0, n);
            return;
        }
        fn_ = fn, ctx_ = ctx, n_items_ = n, chunk_ = chunk;
        done_.store(0, std::memory_order_relaxed);
        gen_ = (gen_ + 1) & kGenMask;
        // the publish: fn_, ctx_ and what ctx points at are not touched again until every chunk of this generation is
        // done, and a claim names its generation and count, so a helper still holding an older value claims nothing
        claim_.store(gen_ << 40 | jobs << 20, std::memory_order_release);
        if (!hold_.load(std::memory_order_relaxed)) {   // within a Hold the helpers are awake already
            {
                std::lock_guard<std::mutex> l(m_);
                ++armed_;
            }
            cv_.notify_all();
        }
        work(gen_);
        while (done_.load(std::memory_order_acquire) < jobs) pause();
    }
    int helpers() { return start() ? n_ : 0; }
    // a span of several parallel_for calls (a save, a revert): the helpers woken at its start and kept awake (spinning
    // between the calls) until it ends, so no call waits on a wake. ~0.4 ms of a 16.7 ms field per helper.
    struct Hold {
        Pool& p;
        explicit Hold(Pool& p) : p(p) {
            if (!p.start()) return;
            p.hold_.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> l(p.m_);
                ++p.armed_;
            }
            p.cv_.notify_all();
        }
        ~Hold() { p.hold_.store(false, std::memory_order_release); }
    };

private:
    static constexpr uint64_t kField = 1u << 20, kGenMask = (1u << 24) - 1;   // claim_: gen 24 | count 20 | next 20
    static void pause() {
#if defined(_M_X64) || defined(__x86_64__)
        _mm_pause();
#endif
    }
    bool start() {
        if (n_ < 0) {
            const char* v = env("FFCC_RB_CMP_THREADS");
            // a helper spins through each save's span, so a two-core machine gets one, where three (its game
            // thread and the renderer's on two cores) took a fifth of its CPU
            const int hw = int(std::thread::hardware_concurrency());
            n_ = v ? std::max(0, std::min(16, std::atoi(v))) : hw >= 8 || hw <= 0 ? 3 : 1;
            for (int i = 0; i < n_; ++i) std::thread([this] { helper(); }).detach();
        }
        return n_ > 0;
    }
    void work(uint64_t gen) {
        uint64_t v = claim_.load(std::memory_order_acquire);
        for (;;) {
            const uint64_t j = v & (kField - 1), count = (v >> 20) & (kField - 1);
            if ((v >> 40) != gen || j >= count) return;
            if (!claim_.compare_exchange_weak(v, v + 1, std::memory_order_acq_rel, std::memory_order_acquire)) continue;
            const uint32_t i0 = uint32_t(j) * chunk_;
            fn_(ctx_, i0, std::min(n_items_, i0 + chunk_));
            done_.fetch_add(1, std::memory_order_acq_rel);
            v = claim_.load(std::memory_order_acquire);
        }
    }
    void helper() {
        uint64_t seen_armed = 0, seen_gen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait(l, [&] { return armed_ != seen_armed; });
                seen_armed = armed_;
            }
            // awake: take every generation published while a hold lasts (a save's or a revert's span), or for 200 us
            // after the last one, then sleep again
            double until = now_us() + 200.0;
            for (;;) {
                const uint64_t g = claim_.load(std::memory_order_acquire) >> 40;
                if (g != seen_gen) {
                    seen_gen = g;
                    work(g);
                    until = now_us() + 200.0;
                    continue;
                }
                if (!hold_.load(std::memory_order_acquire) && now_us() > until) break;
                for (int k = 0; k < 16; ++k) pause();
            }
            std::lock_guard<std::mutex> l(m_);
            seen_armed = armed_;   // the wakes this span answered: sleep until the next one
        }
    }
    int n_ = -1;
    Fn fn_ = nullptr;
    void* ctx_ = nullptr;
    uint32_t n_items_ = 0, chunk_ = 1;
    std::atomic<uint64_t> claim_{0};
    std::atomic<uint64_t> done_{0};
    std::atomic<bool> hold_{false};
    uint64_t gen_ = 0;   // the calling thread's only
    std::mutex m_;
    std::condition_variable cv_;
    uint64_t armed_ = 0;
};
// Never destroyed: its helpers are detached and may still wait on its mutex and condition variable while the process
// runs its static destructors at exit (a destroyed condition variable with waiters is undefined behaviour)
Pool& g_pool = *new Pool;

// r.dirty for every Compare region whose `want` is true, the compare split over g_pool (32 units, ~128 KiB a chunk)
struct CmpJob {
    uint32_t region, u0, u1;
};
struct CmpCtx {
    std::vector<CmpJob> jobs;
    std::vector<std::vector<uint8_t>> flags;   // per region: per unit, differs from its shadow
};
CmpCtx g_cmpctx;
void compare_statics(const std::vector<uint8_t>& want) {
    CmpCtx& c = g_cmpctx;
    c.jobs.clear();
    if (c.flags.size() < g_regions.size()) c.flags.resize(g_regions.size());
    for (size_t ri = 0; ri < g_regions.size(); ++ri) {
        Region& r = g_regions[ri];
        if (!want[ri] || r.track != Track::Compare) continue;
        c.flags[ri].assign(r.units.size(), 0);
        for (uint32_t u = 0; u < r.units.size(); u += 32)
            c.jobs.push_back({uint32_t(ri), u, std::min<uint32_t>(uint32_t(r.units.size()), u + 32)});
    }
    g_pool.parallel_for(uint32_t(c.jobs.size()), 1, [](void* p, uint32_t i0, uint32_t i1) {
        CmpCtx& c = *static_cast<CmpCtx*>(p);
        for (uint32_t j = i0; j < i1; ++j) {
            const CmpJob& jb = c.jobs[j];
            const Region& r = g_regions[jb.region];
            uint8_t* f = c.flags[jb.region].data();
            for (uint32_t u = jb.u0; u < jb.u1; ++u) {
                const Unit& x = r.units[u];
                f[u] = std::memcmp(x.p, r.shadow.data() + x.off, x.n) != 0;
            }
        }
    }, &c);
    for (size_t ri = 0; ri < g_regions.size(); ++ri) {
        Region& r = g_regions[ri];
        if (!want[ri] || r.track != Track::Compare) continue;
        r.dirty.clear();
        const std::vector<uint8_t>& f = c.flags[ri];
        for (uint32_t u = 0; u < f.size(); ++u)
            if (f[u]) r.dirty.push_back(u);
    }
}

// A save's dirty units of region r into its undo log u (appended in r.dirty's order: unit, hash, bytes) and its
// shadow, each unit's hash renewed: the copies and the hashes split over g_pool (8 units a chunk). The calling thread
// lays out the log first (each unit's offset in u.data), so each chunk writes only its own units' bytes.
struct SaveCtx {
    Region* r;
    Undo* u;
    size_t base;
    std::vector<size_t> at;   // each dirty unit's offset in u->data
};
SaveCtx g_savectx;
size_t save_dirty_units(Region& r, Undo& u) {
    SaveCtx& c = g_savectx;
    c.r = &r, c.u = &u, c.base = u.data.size();
    c.at.resize(r.dirty.size());
    size_t o = c.base;
    for (size_t i = 0; i < r.dirty.size(); ++i) {
        c.at[i] = o;
        o += r.units[r.dirty[i]].n;
        u.unit.push_back(r.dirty[i]);
        u.hash.push_back(r.hash[r.dirty[i]]);
    }
    u.data.resize(o);
    g_pool.parallel_for(uint32_t(r.dirty.size()), 8, [](void* p, uint32_t i0, uint32_t i1) {
        SaveCtx& c = *static_cast<SaveCtx*>(p);
        Region& r = *c.r;
        for (uint32_t i = i0; i < i1; ++i) {
            const uint32_t k = r.dirty[i];
            const Unit& x = r.units[k];
            std::memcpy(c.u->data.data() + c.at[i], r.shadow.data() + x.off, x.n);
            std::memcpy(r.shadow.data() + x.off, x.p, x.n);
            r.hash[k] = hash64(x.p, x.n, k);
        }
    }, &c);
    return o - c.base;
}

void fill_shadows() {
    for (Region& r : g_regions) {
        size_t total = 0;
        for (auto& u : r.units) total = std::max<size_t>(total, size_t(u.off) + u.n);
        r.shadow.resize(total);
        for (size_t u = 0; u < r.units.size(); ++u) {
            std::memcpy(r.shadow.data() + r.units[u].off, r.units[u].p, r.units[u].n);
            r.hash[u] = hash64(r.units[u].p, r.units[u].n, u);
        }
        std::fill(r.pvalid.begin(), r.pvalid.end(), 0);
        std::fill(r.pchunk_ok.begin(), r.pchunk_ok.end(), 0);
        std::fill(r.psym_ok.begin(), r.psym_ok.end(), 0);
        if (r.track == Track::WriteWatch) ResetWriteWatch(r.base, r.size);
        if (r.track == Track::Fault) {
            std::fill(r.dirty_mark.begin(), r.dirty_mark.end(), 0);
            for (size_t u = 0; u < r.units.size(); ++u) protect_unit(r, u);
        }
    }
    g_shadowed = true;
}

// ---- the digest ----------------------------------------------------------------------------------------
// Right after a save or a restore, before the game ran again (the field count unchanged, no flip), every
// shadow equals the live state: the digest then reads the hashes without comparing anything.
// Contract (the note): "clean" also needs no write to MEM1 or ARAM since the save, checked here (the
// write watch's count, the ARAM fault counter: ~60 us); the port's statics are taken as unchanged
// within the boundary (only the driver runs there, and it writes none of the table's statics).
bool g_clean = false;
uint32_t g_clean_fields = 0;
uint64_t g_clean_faults = 0;
void mark_clean() {
    g_clean = true;
    g_clean_fields = port_vi_fields();
    g_clean_faults = s_fault_pages;
}
bool is_clean() {
    if (g_no_faults || !g_clean || g_clean_fields != port_vi_fields() || g_clean_faults != s_fault_pages) return false;
    if (!g_regions.empty() && g_regions[0].track == Track::Fault) return true;   // MEM1 by faults: the count above
    void* addr[1];
    ULONG_PTR count = 1;
    ULONG gran = 0;
    if (GetWriteWatch(0, reinterpret_cast<void*>(kMem1), kMem1Size, addr, &count, &gran) != 0 || count != 0) return false;
    return true;
}

// ---- the portable view (the finding: two peers' raw digests never match) ---------------------------
// What a digest compares across processes must hold no host address. Game memory (MEM1, ARAM) holds
// none once Aurora's DVD handle is a token (patch 0027); the port's statics, the parked stacks' view
// and the GBA clients' blobs do (heap objects, the ARAM buffer, FILE*, the image's functions under
// ASLR). The portable view hashes them with every 8-byte-aligned word that looks like a host address
// read as 0: a value in [2^32, 2^48) (64-bit heap, stacks, DLLs: game data is 32-bit and its pointers
// are MEM1 addresses below 2^32) or inside the exe's image. A host pointer is the host's bookkeeping,
// not the game's outcome: what it points at is digested where it is state. The masked words are
// counted (status rb_state_portable_masked); a planted host pointer in MEM1 is the test's control.
uintptr_t g_img_lo = 0, g_img_hi = 0;
uint64_t s_masked = 0, s_game_masked = 0;
// The image window: both builds link their image at 0x84000000 (Windows /BASE, /DYNAMICBASE:NO; Linux
// --image-base, tools/linux/inwsl.py), each under 64 MiB, so every image address is in one fixed window
// on every peer, whichever build it runs: a test against that window reads the same bytes the same way
// on all of them (a test against this process's own image would not: a word of game data inside one
// build's image and outside the other's would be masked on one peer only).
using ffcc::runtime::kImgWinHi;   // port/runtime/rows.h
using ffcc::runtime::kImgWinLo;
// A value is a host address when it is in the image or above it, below 2^48 (the Linux build's heap
// follows its image, under 4 GB; 64-bit heaps, stacks, DLLs). Only the port's statics are read this
// way: in game memory (MEM1, ARAM) two big-endian floats read as one little-endian word land there too
// (1.0f, 0.5f ..). Measured: a test against this process's committed memory instead differed between
// processes on ARAM's and MEM1's data.
bool hostish(uint64_t v) {
    if (v >= g_img_lo && v < g_img_hi) return true;
    return v >= kImgWinLo && v < (1ull << 48);
}
// Game memory's portable view (MEM1): every aligned 4-byte word holding an address in the image window
// read as 0. The game's objects in MEM1 hold vtable pointers (8 bytes, the high half 0) and image
// addresses in 32-bit GameCube-layout slots, other values in each build (measured, mp2_linkup, Windows
// exe vs Linux ELF once the record layouts are one: 471 / 1,534 differing words at fields 6 / 300, every
// one of them such a word). A word of game data that reads so (a big-endian word whose last byte is
// 0x84-0x87) is masked on every peer alike; what MEM1's pages hold besides is hashed as it is.
uint64_t game_masked_hash(const uint8_t* p, size_t n, uint64_t seed) {
    uint32_t buf[kPage / 4];
    if (n > kPage) return hash64(p, n, seed);
    std::memcpy(buf, p, n);
    for (size_t i = 0; i < n / 4; ++i)
        if (buf[i] - uint32_t(kImgWinLo) < uint32_t(kImgWinHi - kImgWinLo)) buf[i] = 0, ++s_game_masked;
    return hash64(buf, n, seed);
}
// buf holds k bytes from host address `at`: the residue words and every host address in them zeroed
void mask_buf(uint8_t* buf, size_t k, uintptr_t at) {
    for (uintptr_t r : g_residue)
        if (at && r >= at && r + 4 <= at + k) std::memset(buf + (r - at), 0, 4);
    for (auto& [lo, hi] : g_drawonly)   // P-W1: the draw-only statics
        if (at && lo < at + k && hi > at) {
            const uintptr_t a = std::max(lo, at), b = std::min(hi, uintptr_t(at + k));
            std::memset(buf + (a - at), 0, b - a);
        }
    // 4-byte steps: the game's structs keep the GameCube's 4-byte packing, so a host pointer in one
    // can sit at any 4-byte boundary (measured: CPartMng, CLightPcs)
    for (size_t i = (4 - (at & 3)) & 3; i + 8 <= k;) {
        uint64_t v;
        std::memcpy(&v, buf + i, 8);
        if (hostish(v) && (((at + i) & 7) == 0 || !(v & 3))) {   // off 8: a pointer's low bits are 0
            std::memset(buf + i, 0, 8), ++s_masked;
            i += 8;
        } else {
            i += 4;
        }
    }
    // and, as in MEM1 (game_masked_hash), an image address in a 32-bit GameCube-layout slot: the
    // Windows exe's and the Linux ELF's differ
    for (size_t i = (4 - (at & 3)) & 3; i + 4 <= k; i += 4) {
        uint32_t v;
        std::memcpy(&v, buf + i, 4);
        if (v - uint32_t(kImgWinLo) < uint32_t(kImgWinHi - kImgWinLo)) std::memset(buf + i, 0, 4), ++s_masked;
    }
}
uint64_t masked_hash(const uint8_t* p, size_t n, uint64_t seed, uintptr_t align_base) {
    uint8_t buf[4096];
    uint64_t h = seed;
    for (size_t o = 0; o < n; o += sizeof buf) {
        const size_t k = std::min(sizeof buf, n - o);
        std::memcpy(buf, p + o, k);
        mask_buf(buf, k, align_base ? align_base + o : 0);
        h = hash64(buf, k, h);
    }
    return h ^ n;
}
// A statics symbol's portable hash: masked, its trailing zero bytes dropped (a symbol's size is the
// distance to the next one: alignment padding, other in each build), seeded by its key
uint64_t symbol_hash(const uint8_t* p, size_t n, uint64_t key) {
    static std::vector<uint8_t> buf;
    buf.assign(p, p + n);
    mask_buf(buf.data(), n, uintptr_t(p));
    size_t k = n;
    while (k && !buf[k - 1]) --k;
    return hash64(buf.data(), k, key) ^ (k * 0x9E3779B97F4A7C15ull);
}
// a statics unit's portable hash: of the live bytes when written since the shadow, else cached
uint64_t portable_unit(Region& r, size_t u, bool dirty) {
    Unit& x = r.units[u];
    if (dirty) return masked_hash(x.p, x.n, u, uintptr_t(x.p));
    if (r.pvalid.size() != r.units.size()) r.pvalid.assign(r.units.size(), 0), r.phash.assign(r.units.size(), 0);
    if (!r.pvalid[u]) {
        r.phash[u] = masked_hash(r.shadow.data() + x.off, x.n, u, uintptr_t(x.p));
        r.pvalid[u] = 1;
    }
    return r.phash[u];
}
void invalidate_portable(Region& r, size_t u) {
    if (u < r.pvalid.size()) r.pvalid[u] = 0;
    if (u < r.unit_syms.size())
        for (uint32_t s : r.unit_syms[u]) r.psym_ok[s] = 0;
    if (!r.pchunk_ok.empty() && u < r.units.size()) {   // the chunks the unit overlaps
        const size_t c0 = r.units[u].off / kPage, c1 = (r.units[u].off + r.units[u].n - 1) / kPage;
        for (size_t c = c0; c <= c1 && c < r.pchunk_ok.size(); ++c) r.pchunk_ok[c] = 0;
    }
}
// the unit holding a region offset (units on absolute page boundaries: unit 0 may be a partial head)
size_t unit_of_off(const Region& r, size_t off) {
    const size_t head = r.units[0].n;
    if (head == kPage) return off / kPage;
    return off < head ? 0 : 1 + (off - head) / kPage;
}
// MEM1's and ARAM's portable view: per 4 KiB chunk from the region's start, both masked alike
// (game_masked_hash); a chunk's hash is kept while no unit it overlaps is written (the save and the
// restore invalidate what they change: invalidate_portable). Into the partitions as the raw digest's
// units go (MEM1 per MiB).
// ARAM masked too: ARAM was hashed as it is until the first real session between
// the Windows exe and the Linux ELF stopped on ARAM alone. ARAM is filled from MEM1 by the game's
// DMAs (sound banks, the characters' animation banks, map and particle data, model streams), so a MEM1
// word the MEM1 view masks reaches ARAM unmasked (measured: a dead heap header's m_stage, Memory + 0x1CC8,
// in an animation bank's 32-byte DMA padding). ARAM is read only by DMAs back into MEM1 (masked there
// again), by the DSP as sample bytes and by the pose paging (presentation): the masked view drops nothing
// a peer could hold differently while agreeing on MEM1. FFCC_RB_ARAM_RAW=1 hashes ARAM as it is again.
bool aram_raw() {
    static const bool raw = env("FFCC_RB_ARAM_RAW") && *env("FFCC_RB_ARAM_RAW") == '1';
    return raw;
}
void paged_portable(Region& r, ffcc::state::Digest& d, bool clean, bool mem1) {
    const size_t nch = (r.size + kPage - 1) / kPage;
    if (r.pchunk.size() != nch) r.pchunk.assign(nch, 0), r.pchunk_ok.assign(nch, 0);
    std::vector<uint8_t> dirty(r.units.size(), g_shadowed ? 0 : 1);   // no save yet: nothing is known
    if (g_shadowed && !clean) {
        find_dirty(r, false);
        for (uint32_t u : r.dirty) dirty[u] = 1;
    }
    std::vector<uint64_t> h(nch);
    for (size_t c = 0; c < nch; ++c) {
        const size_t o = c * kPage, n = std::min(kPage, r.size - o);
        bool dd = false;
        for (size_t u = unit_of_off(r, o), u1 = unit_of_off(r, o + n - 1); u <= u1; ++u) dd = dd || dirty[u];
        if (!dd && r.pchunk_ok[c]) {
            h[c] = r.pchunk[c];
            continue;
        }
        h[c] = mem1 || !aram_raw() ? game_masked_hash(r.base + o, n, c) : hash64(r.base + o, n, c);
        if (!dd) r.pchunk[c] = h[c], r.pchunk_ok[c] = 1;
    }
    const size_t per = r.parts.size() > 1 ? 0x100000u / kPage : nch;
    for (size_t c0 = 0; c0 < nch; c0 += per) {
        const size_t pi = std::min(r.parts.size() - 1, c0 / per);
        uint64_t& p = d.parts[size_t(r.parts[pi])];
        p = combine(h.data() + c0, std::min(per, nch - c0), p ^ 0x9E37ull);
    }
}

// ---- the owed completions -------------------------------------------------------------------------
// A completion is owed from its command's issue to its delivery at a field boundary (irq.cpp). Taken at
// a boundary with the DVD worker drained (every queued read finished into its stage buffer, posted), so
// what a snapshot holds is the same in every process: per entry its id, release field and delivery
// record. The stage bytes of an exported record, by (irq arg, id): reused by every later save while the
// record stays owed.
std::map<std::pair<void*, uint32_t>, std::shared_ptr<const StageBlob>> g_stage_cache;
bool in_image(uint64_t p) { return p >= g_img_lo && p < g_img_hi; }

bool collect_owed(std::vector<OwedRec>& out, const char** why) {
    out.clear();
    if (!port_irq_rb_pending()) {
        g_stage_cache.clear();
        return true;
    }
    port_dvd_rb_drain();
    size_t uns = 0;
    std::vector<port_irq_owed> v(port_irq_rb_owed(nullptr, 0, &uns) + 8);
    if (uns) return (*why = "owed_unsolicited"), false;
    v.resize(std::min(v.size(), port_irq_rb_owed(v.data(), v.size(), &uns)));
    std::map<std::pair<void*, uint32_t>, std::shared_ptr<const StageBlob>> keep;
    const port_irq_fn dvd = port_dvd_rb_delivery_fn();
    for (const port_irq_owed& e : v) {
        if (!e.posted) return (*why = "owed_unposted"), false;   // a host op the drain does not cover
        OwedRec r;
        r.e = e;
        if (e.fn == dvd) {
            r.kind = 1;
            const auto key = std::make_pair(e.arg, e.id);
            uint32_t len = 0;
            if (!port_dvd_rb_export_owed(e.arg, &r.rec, nullptr, 0, &len)) return (*why = "owed_incomplete"), false;
            auto it = g_stage_cache.find(key);
            if (it != g_stage_cache.end() && it->second->bytes.size() == len) {
                r.stage = it->second;
            } else {
                auto b = std::make_shared<StageBlob>();
                b->bytes.resize(len);
                if (len) port_dvd_rb_export_owed(e.arg, &r.rec, b->bytes.data(), len, &len);
                b->hash = hash64(b->bytes.data(), b->bytes.size(), 0x57A6Eull);
                r.stage = b;
            }
            keep[key] = r.stage;
        } else if (in_image(uintptr_t(e.fn)) && in_image(uintptr_t(e.arg))) {
            r.kind = 0;
        } else {
            return (*why = "owed_unknown"), false;   // a closure on the heap: no way to re-arm it
        }
        out.push_back(std::move(r));
    }
    g_stage_cache.swap(keep);
    return true;
}

// The owed records' digest, process- and build-independent: MEM1 addresses as they are, an address in
// the image (the exe's functions and statics: other offsets in the Windows exe and the Linux ELF) as one
// constant, any other host address as another
uint64_t owed_digest(const std::vector<OwedRec>& v) {
    auto norm = [](uint64_t p) -> uint64_t {
        if (in_image(p)) return 1ull << 62;
        return p < (1ull << 32) ? p : 0xFFFFull;
    };
    std::vector<uint64_t> w;
    for (const OwedRec& r : v) {
        w.insert(w.end(), {r.e.id, r.e.release, uint64_t(r.e.posted), uint64_t(r.kind)});
        if (r.kind == 0) {
            w.insert(w.end(), {norm(uintptr_t(r.e.fn)), norm(uintptr_t(r.e.arg))});
            continue;
        }
        const AuroraDvdRbRecord& a = r.rec;
        w.insert(w.end(), {norm(a.block), norm(a.cbBlock), norm(a.callback), a.ticket, norm(a.stageDst), uint64_t(uint32_t(a.result)),
                           a.transferred, a.stageLen, uint64_t(a.completed) | uint64_t(a.voided) << 8,
                           r.stage ? r.stage->hash : 0});
    }
    return combine(w.data(), w.size(), 0x0EDull) ^ v.size();
}

uint64_t owed_digest_live() {
    std::vector<OwedRec> v;
    const char* why = nullptr;
    if (!collect_owed(v, &why)) return 0xBAD0EDull ^ hash64(why, std::strlen(why));
    return owed_digest(v);
}

// A restore: the abandoned timeline's owed completions dropped (their records freed: their commands
// were issued after the snapshot, the replay issues them again), the slot's re-armed as owed
void rearm_owed(const Slot& s, bool skip) {
    size_t uns = 0;
    const size_t n = port_irq_rb_owed(nullptr, 0, &uns);
    std::vector<port_irq_owed> cur(n + uns + 8);
    const size_t m = std::min(cur.size(), port_irq_rb_take(cur.data(), cur.size()));
    const port_irq_fn dvd = port_dvd_rb_delivery_fn();
    for (size_t i = 0; i < m; ++i)
        if (cur[i].fn == dvd) port_dvd_rb_free_owed(cur[i].arg);
    s_owed_discarded += m;
    g_stage_cache.clear();
    static const bool s_log = env("FFCC_IRQ_LOG") != nullptr;   // a diagnostic
    if (s_log) std::fprintf(stderr, "[p6] restore to %u: %zu owed dropped, %zu re-armed\n", s.field, m, skip ? 0 : s.owed.size());
    if (skip) return;   // the control (FFCC_RB_SKIP_SECTION=owed): nothing re-armed
    for (const OwedRec& r : s.owed) {
        port_irq_owed e = r.e;
        if (s_log) std::fprintf(stderr, "[p6]   re-arm %u release %u kind %d len %u\n", e.id, e.release, r.kind, r.rec.stageLen);
        if (r.kind == 1) {
            e.arg = port_dvd_rb_import_owed(&r.rec, r.stage && !r.stage->bytes.empty() ? r.stage->bytes.data() : nullptr);
            g_stage_cache[std::make_pair(e.arg, e.id)] = r.stage;
        }
        port_irq_rb_import(&e);
    }
    if (!s.owed.empty()) ++s_owed_restores;
}

// ---- the memory card (Aurora patch 0032) ---------------------------------------------------------------
struct CardCache {
    uint64_t gen = 0;
    std::shared_ptr<const CardImage> image, meta;
    std::vector<uint8_t> scratch;
};
CardCache g_card_cache[2];
// The channel's state now; the image exported only when its generation moved since the last export,
// the metadata shared (and its hash kept) while its bytes stay (R4's save cost: ~10 us a save)
void card_now(int c, CardSave& out) {
    out = CardSave{};
    out.gen = aurora_card_rb_generation(c);
    if (!out.gen) return;
    CardCache& k = g_card_cache[c];
    k.scratch.resize(aurora_card_rb_meta(c, nullptr, 0));
    aurora_card_rb_meta(c, k.scratch.data(), k.scratch.size());
    if (!k.meta || k.meta->bytes != k.scratch) {
        auto m = std::make_shared<CardImage>();
        m->bytes = k.scratch;
        // the digest reads the state blocks only: patch 0032's layout is [header, working header, then per
        // directory/BAT pair i: dir, bat, working dir, working bat] (8 KiB each) + current dir, BAT, dirty
        // (+ patch 0068's open state: opened, max block: a card opened on one peer and not on another
        // differs here, as their next CARD call's answer does);
        // the working copies are scratch filled before each metadata write (measured: they differ between
        // two peers on the same card at boot)
        constexpr size_t kB = 8192;
        uint64_t h = 0xCA7Eull;
        if (m->bytes.size() == 10 * kB + 3 || m->bytes.size() == 10 * kB + 6) {
            for (size_t blk : {0, 2, 3, 6, 7}) h = hash64(m->bytes.data() + blk * kB, kB, h);
            h = hash64(m->bytes.data() + 10 * kB, m->bytes.size() - 10 * kB, h);
        } else {
            h = hash64(m->bytes.data(), m->bytes.size(), h);
        }
        m->hash = h;
        k.meta = std::move(m);
    }
    out.meta = k.meta;
    if (k.gen != out.gen || !k.image) {
        auto img = std::make_shared<CardImage>();
        img->bytes.resize(aurora_card_rb_image(c, nullptr, 0));
        aurora_card_rb_image(c, img->bytes.data(), img->bytes.size());
        img->hash = hash64(img->bytes.data(), img->bytes.size(), 0xCA7Dull);
        k.gen = out.gen, k.image = std::move(img);
        ++s_card_exports;
    }
    out.image = k.image;
}
uint64_t card_digest(const CardSave* s) {
    uint64_t w[4] = {};
    for (int c = 0; c < 2; ++c) {
        w[2 * c] = s[c].meta ? s[c].meta->hash : 0;
        w[2 * c + 1] = s[c].image ? s[c].image->hash : 0;
    }
    return combine(w, 4, 0xCA7Full);
}
uint64_t card_digest_live() {
    CardSave s[2];
    for (int c = 0; c < 2; ++c) card_now(c, s[c]);
    return card_digest(s);
}
// A restore: the metadata always (a flag can change without the image), the image when its generation
// moved since the save; a channel mounted or unmounted inside the window can't be taken back (counted)
void card_restore(const Slot& s) {
    for (int c = 0; c < 2; ++c) {
        const CardSave& v = s.card[c];
        const uint64_t now = aurora_card_rb_generation(c);
        if (!v.gen || !now || !v.meta) {
            if (bool(v.gen) != bool(now)) ++s_card_changed;
            continue;
        }
        const bool image = now != v.gen;
        if (!aurora_card_rb_restore(c, v.meta->bytes.data(), v.meta->bytes.size(),
                                    image && v.image ? v.image->bytes.data() : nullptr,
                                    image && v.image ? v.image->bytes.size() : 0)) {
            ++s_card_changed;
            continue;
        }
        CardCache& k = g_card_cache[c];
        k.meta = v.meta;   // the live metadata is the slot's
        if (image) {
            ++s_card_restores;
            k.gen = aurora_card_rb_generation(c), k.image = v.image;   // the live image is the slot's
        }
    }
}

void digest_live(ffcc::state::Digest& d, bool portable = false) {
    const double a = now_us();
    d.parts.assign(g_part_names.size(), 0);
    std::vector<uint64_t> h;
    const bool clean = is_clean();
    Lap lp{a};
    auto lap = [&](ProfStep k) {   // R4's digest (the portable one, a session's desync check, is not profiled)
        if (!portable) lp.lap(k);
    };
    lap(kDgClean);
    for (Region& r : g_regions) {
        if (portable && r.track != Track::Compare) {   // MEM1, ARAM: by chunks of the region (paged_portable)
            paged_portable(r, d, clean, &r == &g_regions[0]);
            continue;
        }
        if (portable && !r.psyms.empty()) {   // a statics section: symbol by symbol, by key (symbol_hash)
            std::vector<uint8_t> sd(r.psyms.size(), g_shadowed ? 0 : 1);
            if (g_shadowed && !clean) {
                find_dirty(r, false);
                for (uint32_t u : r.dirty)
                    for (uint32_t s : r.unit_syms[u]) sd[s] = 1;
            }
            // a symbol counts once it differs from the table's start: a static one build writes and the other
            // keeps read-only (MSL's fdlibm tables, AX's cycle tables: writable in the Windows exe, .rodata
            // in the Linux ELF) is in one table only, and never changes; a sum is blind to the order
            uint64_t sum = 0;
            for (size_t i = 0; i < r.psyms.size(); ++i) {
                uint64_t hs;
                if (sd[i] || !r.psym_ok[i]) {
                    hs = symbol_hash(r.psyms[i].p, r.psyms[i].n, r.psyms[i].key);
                    if (!sd[i]) r.psym_hash[i] = hs, r.psym_ok[i] = 1;
                } else {
                    hs = r.psym_hash[i];
                }
                if (hs != r.psyms[i].base) sum += hs;
            }
            d.parts[size_t(r.parts[0])] = sum;
            continue;
        }
        h = r.hash;
        if (portable && r.track == Track::Compare) {   // the statics (game memory: as it is, see digest_portable)
            std::vector<uint8_t> dirty(r.units.size(), 0);
            if (!clean && g_shadowed) {
                find_dirty(r, false);
                for (uint32_t u : r.dirty) dirty[u] = 1;
            }
            for (size_t u = 0; u < r.units.size(); ++u)
                h[u] = (g_shadowed ? portable_unit(r, u, dirty[u] != 0)
                                   : masked_hash(r.units[u].p, r.units[u].n, u, uintptr_t(r.units[u].p)));
        } else if (clean) {
        } else if (g_shadowed) {
            find_dirty(r, false);
            for (uint32_t u : r.dirty) h[u] = hash64(r.units[u].p, r.units[u].n, u);
        } else {
            for (size_t u = 0; u < r.units.size(); ++u) h[u] = hash64(r.units[u].p, r.units[u].n, u);
        }
        // per partition: its units' hashes, in unit order
        size_t u0 = 0;
        while (u0 < h.size()) {
            size_t u1 = u0;
            while (u1 < h.size() && r.part_of[u1] == r.part_of[u0]) ++u1;
            uint64_t& p = d.parts[size_t(r.part_of[u0])];
            p = combine(h.data() + u0, u1 - u0, p ^ 0x9E37ull);
            u0 = u1;
        }
    }
    lap(kDgRegions);
    std::vector<uint8_t> b;
    ser_irq(b), d.parts[size_t(g_part_irq)] = hash64(b.data(), b.size());
    ser_dvd(b);
    port_dvd_rb_mask(b.data(), b.size());   // host_done: the host thread's timing, not state (the format's owner)
    d.parts[size_t(g_part_dvd)] = hash64(b.data(), b.size());
    ffcc::runtime::rb_held_save(b), d.parts[size_t(g_part_held)] = hash64(b.data(), b.size());
    ser_keys(b), d.parts[size_t(g_part_keys)] = hash64(b.data(), b.size());
    ffcc::gba::rb_backend_save(b), d.parts[size_t(g_part_backend)] = hash64(b.data(), b.size());
    lap(kDgSer);
    d.parts[size_t(g_part_stacks)] = stacks_digest(portable);
    lap(kDgStacks);
    d.parts[size_t(g_part_owed)] = owed_digest_live();
    lap(kDgOwed);
    d.parts[size_t(g_part_card)] = card_digest_live();
    lap(kDgCard);
    // each native client: the hash of its P4 blob (right after a save, the slot's; else a fresh one)
    for (int c = 0; c < kChans; ++c) {
        const Slot* s = (clean && g_newest >= 0) ? &g_ring[g_newest] : nullptr;
        const std::vector<uint8_t>* blob = nullptr;
        if (s && s->gba_saved[c] > 0) {
            blob = &s->gba[c];
        } else if (ffcc::gba::rb_save_chan(c, g_gba_tmp[c]) == 1) {
            blob = &g_gba_tmp[c];
        }
        // portable: P4's own per-section digest of the blob (its header holds the instance's host
        // address, its exec section is digested address-free: the parked stack's depth and bytes out)
        if (blob)
            d.parts[size_t(g_part_gba0 + c)] = portable ? ffcc::gba::rb_portable_digest(blob->data(), blob->size())
                                                        : hash64(blob->data(), blob->size());
    }
    lap(kDgGba);
    g_last_digest = now_us() - a;
    s_digest_us.add(g_last_digest);
}

// ---- save / restore ------------------------------------------------------------------------------------
int ring_index_of(uint32_t field) {
    for (int i = 0; i < kSlots; ++i)
        if (g_ring[i].valid && g_ring[i].field == field) return i;
    return -1;
}

bool verify_shadows() {   // FFCC_RB_VERIFY: after a save every shadow equals the live state
    bool ok = true;
    for (Region& r : g_regions)
        for (size_t u = 0; u < r.units.size(); ++u)
            if (std::memcmp(r.units[u].p, r.shadow.data() + r.units[u].off, r.units[u].n)) {
                ++s_verify_missed;
                ok = false;
                std::memcpy(r.shadow.data() + r.units[u].off, r.units[u].p, r.units[u].n);
                r.hash[u] = hash64(r.units[u].p, r.units[u].n, u);
            }
    return ok;
}

bool refuse(std::string* why, const char* w) {
    ++s_refused;
    ++s_refused_why[w];
    if (why) *why = w;
    return false;
}

// Puts back every unit written since the newest save (the shadow holds it)
void revert_to_shadow(const char* skip) {
    std::vector<uint8_t> want(g_regions.size());   // the statics' compare, split (compare_statics)
    for (size_t ri = 0; ri < g_regions.size(); ++ri) want[ri] = !(skip && g_regions[ri].name == skip);
    compare_statics(want);
    for (Region& r : g_regions) {
        if (skip && r.name == skip) continue;
        if (r.track != Track::Compare) find_dirty(r, true);
        for (uint32_t u : r.dirty) {
            Unit& x = r.units[u];
            if (r.track == Track::Fault) {   // writable until the save re-protects it (no fault on the copy)
                if (!(uintptr_t(x.p) & (kPage - 1)) && x.n == kPage) page_protect(x.p, kPage, false);
                r.dirty_mark[u] = 0;
            }
            std::memcpy(x.p, r.shadow.data() + x.off, x.n);
            if (r.track == Track::Fault) protect_unit(r, u);
        }
        if (r.track == Track::WriteWatch) ResetWriteWatch(r.base, r.size);
    }
}

}  // namespace

namespace ffcc::state {

bool enabled() { return g_enabled; }
// A diagnostic (FFCC_RB_DIGEST_LOG, net.cpp's FFCC_NET_GBA_SECTIONS): each native client's P4 sections' digests
// (ppu prog exec time hw io ewram iwram video host stats apu), " gN:h,h,..", to name the part of a gba_N difference
std::string gba_sections_text() {
    std::string out;
    for (int c = 0; c < kChans; ++c) {
        std::vector<uint8_t> b;
        std::vector<uint64_t> sp;
        uint64_t m = 0;
        if (ffcc::gba::rb_save_chan(c, b) != 1 || !ffcc::gba::native::digest_blob(b.data(), b.size(), sp, &m)) continue;
        char t[16];
        std::snprintf(t, sizeof t, " g%d", c);
        out += t;
        for (size_t i = 0; i < sp.size(); ++i) {
            std::snprintf(t, sizeof t, "%c%08x", i ? ',' : ':', unsigned(sp[i]));
            out += t;
        }
        // FFCC_RB_GBA_STATS=1, the stats section's counters too (which one a replay changed)
        static const bool s_stats = env("FFCC_RB_GBA_STATS") != nullptr;
        if (s_stats) out += ffcc::gba::native::blob_stats_text(b.data(), b.size());
    }
    return out;
}
bool owed_snapshots() { return g_enabled && g_owed_on; }
std::string card_info() {
    std::string s;
    for (int c = 0; c < 2; ++c) {
        CardSave cs;
        card_now(c, cs);
        char b[96];
        std::snprintf(b, sizeof b, "%sc%d gen=%llu meta=%016llx image=%016llx", c ? " " : "", c, (unsigned long long)cs.gen,
                      (unsigned long long)(cs.meta ? cs.meta->hash : 0), (unsigned long long)(cs.image ? cs.image->hash : 0));
        s += b;
        // per block, and the tail's bytes (3; 6 with Aurora patch 0068's open state)
        if (cs.meta && cs.meta->bytes.size() >= 10 * 8192 + 3 && cs.meta->bytes.size() <= 10 * 8192 + 6) {
            const uint8_t* m = cs.meta->bytes.data();
            for (int k = 0; k < 10; ++k) {
                std::snprintf(b, sizeof b, "%s%04x", k ? "," : " blocks=", unsigned(hash64(m + k * 8192, 8192) & 0xFFFF));
                s += b;
            }
            s += " tail=";
            for (size_t k = 10 * 8192; k < cs.meta->bytes.size(); ++k) {
                std::snprintf(b, sizeof b, "%02x", m[k]);
                s += b;
            }
        }
    }
    return s;
}
const std::vector<std::string>& part_names() { return g_part_names; }
double last_save_us() { return g_last_save; }
double last_digest_us() { return g_last_digest; }
double last_restore_us() { return g_last_restore; }
bool has(uint32_t field) { return ring_index_of(field) >= 0; }
uint32_t latest() { return g_newest >= 0 ? g_ring[g_newest].field : 0; }

void init() {
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    g_us = 1e6 / double(fq.QuadPart);
    g_snap_every = env("FFCC_RB_SNAP") && std::strcmp(env("FFCC_RB_SNAP"), "0");
    g_verify = env("FFCC_RB_VERIFY") && std::strcmp(env("FFCC_RB_VERIFY"), "0");
    if (const char* s = env("FFCC_RB_SELFTEST")) g_selftest_field = uint32_t(std::atoi(s));
    if (const char* w = env("FFCC_RB_WATCH")) g_watch_page = uintptr_t(std::strtoull(w, nullptr, 16)) & ~uintptr_t(kPage - 1);
    if (const char* r = env("FFCC_RB_STATE_REPORT")) g_selftest_report = r;
    if (const char* r = env("FFCC_RB_ROLLBACK")) {
        unsigned p = 0, e = 0, fr = 600, ph = 0;
        if (std::sscanf(r, "%u:%u:%u:%u", &p, &e, &fr, &ph) >= 2 && p >= 1 && p < unsigned(kSlots) - 2 && e > p) {
            g_rb_depth = p, g_rb_every = e, g_rb_from = fr, g_rb_phase = ph % e;
            g_snap_every = true;   // the ring holds every live field (replayed ones: the floor)
            if (const char* fl = env("FFCC_RB_FLOOR")) g_rb_floor = uint32_t(std::atoi(fl));
            g_replay_saves_all = env("FFCC_RB_REPLAY_SAVES") && !std::strcmp(env("FFCC_RB_REPLAY_SAVES"), "all");
            ffcc::sim::set_quiet_replays(!(env("FFCC_RB_QUIET") && !std::strcmp(env("FFCC_RB_QUIET"), "0")));
            if (const char* pm = env("FFCC_RB_ROLLBACK_PERTURB")) {
                g_rb_perturb = uint16_t(std::strtoul(pm, nullptr, 0));
                if (g_rb_perturb) ffcc::sim::set_input_filter(&rb_perturb_filter);
            }
            if (env("FFCC_RB_TRACE_ROLLBACK"))   // which field each capture row was taken in
                ffcc::runtime::set_capture_hook([](long long row) {
                    std::fprintf(stderr, "[p6] capture row=%lld field=%u\n", row, port_vi_fields());
                    std::fflush(stderr);
                });
        } else {
            ffcc::status::set("rb_state_error", "FFCC_RB_ROLLBACK is P:EVERY[:FROM[:PHASE]], P < 22 < EVERY");
        }
    }
    // FFCC_NET (the session): the table without the every-field save (its driver saves itself)
    const bool net = env("FFCC_NET") && std::strcmp(env("FFCC_NET"), "0");
    g_enabled = g_snap_every || g_selftest_field || env("FFCC_RB_PROBE") || net;
    ffcc::status::set("rb_state", g_enabled ? 1LL : 0LL);
    if (!g_enabled) return;
    ffcc::gba::set_run_timing(true);   // the profile's native-client share (measurement only)
    ffcc::sim::force_on();
    port_fiber_set_park_mode(1);   // a parked thread is exactly [park sp, top): the stacks section
    // Aurora patch 0022: one host DVD handle per disc file for the process's life, so a restored MEM1
    // never holds a freed one; FFCC_RB_STABLE_DVD=0 is the control (DVDClose's double free)
    const char* sd = env("FFCC_RB_STABLE_DVD");
    if (!(sd && !std::strcmp(sd, "0"))) {
        aurora_dvd_set_stable_handles(true);   // + patch 0027: the handle in MEM1 is a token
        ffcc::status::set("rb_stable_dvd", 1LL);
    }
    // Aurora patch 0028: a read's data lands in MEM1 when its completion is delivered (a boundary), not
    // on the DVD worker's time: MEM1 at a boundary is then the same in every process (the finding)
    const char* st = env("FFCC_RB_STAGED_DVD");
    const bool staged = !(st && !std::strcmp(st, "0"));
    aurora_dvd_set_staged_reads(staged);
    ffcc::status::set("rb_staged_dvd", staged ? 1LL : 0LL);
    // a snapshot holds the owed completions (Aurora patch 0030), so save and restore are
    // legal at any boundary; FFCC_RB_OWED=0: the old rule (refused while one is owed)
    const char* ow = env("FFCC_RB_OWED");
    g_owed_on = !(ow && !std::strcmp(ow, "0"));
    ffcc::status::set("rb_owed_snapshots", g_owed_on ? 1LL : 0LL);
}

// sections registered by others (a mod plugin's state), added to the table when it is built
struct Extra {
    std::string name;
    uint8_t* p;
    size_t n;
};
std::vector<Extra>& extras() {
    static auto* v = new std::vector<Extra>();   // heap: never in a statics section itself
    return *v;
}
void add_extras() {
    for (const Extra& e : extras()) {
        Region r;
        r.name = e.name;
        r.track = Track::Compare;
        r.parts.push_back(part_id(e.name));
        for (size_t o = 0; o < e.n; o += kPage) {
            const uint32_t n = uint32_t(std::min(kPage, e.n - o));
            r.units.push_back(Unit{e.p + o, n, uint32_t(o)});
        }
        r.part_of.assign(r.units.size(), r.parts[0]);
        r.hash.assign(r.units.size(), 0);
        r.dirty_mark.assign(r.units.size(), 0);
        g_regions.push_back(std::move(r));
    }
}

// The table, built at the first boundary where ARAM exists (the game's ARInit runs during its boot)
bool g_built = false, g_no_watch = false;
bool build() {
    if (g_built) return true;
    if (!ARGetStorageAddress()) return false;
    g_built = true;
    {   // the exe's image (the portable view masks addresses inside it)
        auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
#if defined(__linux__)
        g_img_lo = uintptr_t(base);
        g_img_hi = g_img_lo + ffcc_lite_image_size();   // port/compat/linux/win32_lite.cpp
#else
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        g_img_lo = uintptr_t(base);
        g_img_hi = g_img_lo + nt->OptionalHeader.SizeOfImage;
#endif
    }
    // the portable view masks one fixed window of image addresses (kImgWinLo..Hi): both builds link there
    if (g_img_lo < kImgWinLo || g_img_hi > kImgWinHi)
        ffcc::status::set("rb_state_error", "the image is outside the portable window 0x84000000-0x88000000");
    // MEM1: the write watch (main.cpp allocates it so when FFCC_RB_* asks); Linux has none: write faults
    // (every MEM1 page read-only from a save on, as ARAM's), FFCC_RB_MEM1_FAULTS=1 takes them on Windows too
    g_ww_addrs.resize(kMem1Size / kPage);
    bool watch = true;
    {   // the watch works only if MEM1 was allocated with it
        ULONG_PTR count = g_ww_addrs.size();
        ULONG gran = 0;
        watch = GetWriteWatch(0, reinterpret_cast<void*>(kMem1), kMem1Size, g_ww_addrs.data(), &count, &gran) == 0;
    }
    const char* mf = env("FFCC_RB_MEM1_FAULTS");
#if defined(__linux__)
    const bool faults = true;
#if defined(__ANDROID__)
    g_no_faults = mf && !std::strcmp(mf, "0");
#endif
#else
    const bool faults = mf && std::strcmp(mf, "0");
#endif
    if (!watch && !faults) {
        ffcc::status::set("rb_state_error", "MEM1 has no write watch (main.cpp early_mem1)");
        g_no_watch = true;   // every save refused: an untracked MEM1 can't be restored
    }
    add_paged("mem1", reinterpret_cast<uint8_t*>(kMem1), kMem1Size, faults ? Track::Fault : Track::WriteWatch, 1);
    ffcc::status::set("rb_state_mem1_tracking", faults ? "faults" : "write_watch");
    add_paged("aram", static_cast<uint8_t*>(ARGetStorageAddress()), ARGetSize(), Track::Fault, 0);
    if (const char* r = env("FFCC_RB_RANGES")) add_statics(r);
    else ffcc::status::set("rb_state_error", "FFCC_RB_RANGES not set: no statics in the table");
    add_extras();             // the plugins' sections, after the statics
    g_aram = &g_regions[1];   // the vector settled
    g_fault_regions[0] = g_aram;
    if (g_regions[0].track == Track::Fault) g_fault_regions[1] = &g_regions[0];
    g_part_irq = part_id("irq");
    g_part_dvd = part_id("dvd");
    g_part_held = part_id("held");
    g_part_keys = part_id("gba_bridge");
    g_part_backend = part_id("gba_backend");
    g_part_stacks = part_id("stacks");
    g_part_gba0 = part_id("gba_0");
    for (int c = 1; c < kChans; ++c) part_id("gba_" + std::to_string(c));
    g_part_owed = part_id("owed");   // last (the earlier partitions keep their indices)
    g_part_card = part_id("card_state");   // the memory card (Aurora patch 0032)
    // a restore puts the card's open state back with its bytes (Aurora patch 0068);
    // FFCC_CARD_RB_OPEN=0 is the control (a replay across the first CARD call reads them in the wrong order)
    {
        const bool open_state = !(env("FFCC_CARD_RB_OPEN") && !std::strcmp(env("FFCC_CARD_RB_OPEN"), "0"));
        aurora_card_rb_open_state(open_state);
        ffcc::status::set("rb_state_card_open_state", open_state ? "on" : "off");
    }
    AddVectoredExceptionHandler(1, write_fault);
    for (auto& s : g_ring) s.undo.resize(g_regions.size());
    return true;
}

void add_drawonly(const void* p, size_t n, const char* name) {
    if (!p || !n) return;
    drawonly_list().push_back(DrawOnly{uintptr_t(p), n, name ? name : ""});
}

size_t drawonly_count() { return g_drawonly.size(); }
uint64_t drawonly_hash(size_t i) {
    if (i >= g_drawonly.size()) return 0;
    return hash64(reinterpret_cast<const void*>(g_drawonly[i].first), g_drawonly[i].second - g_drawonly[i].first, 0x0D7ull);
}
const char* drawonly_name(size_t i) { return i < g_drawonly_names.size() ? g_drawonly_names[i].c_str() : ""; }
void* drawonly_ptr(size_t i) { return i < g_drawonly.size() ? reinterpret_cast<void*>(g_drawonly[i].first) : nullptr; }

bool add_section(const char* name, void* data, size_t size) {
    if (g_built || !name || !*name || !data || !size) return false;
    for (const Extra& e : extras())
        if (e.name == name) return false;
    extras().push_back(Extra{name, static_cast<uint8_t*>(data), size});
    return true;
}

void digest(Digest& out) {
    if (!build()) {
        out.parts.clear();
        return;
    }
    digest_live(out);
}

void digest_portable(Digest& out) {
    if (!build()) {
        out.parts.clear();
        return;
    }
    digest_live(out, true);
}

bool save(uint32_t field, std::string* why) {
    const double a = now_us();
    if (!build()) return refuse(why, "aram_not_ready");
    if (g_no_watch) return refuse(why, "no_write_watch");
    if (!g_owed_on && port_irq_rb_pending()) return refuse(why, "completion_owed");
    if (port_gba_rb_bridge_busy()) return refuse(why, "gba_bridge_busy");
    if (port_fiber_count() == 0) return refuse(why, "no_fibers");
    static const double s_plant_save = plant_us("FFCC_RB_PLANT_SAVE_US");
    plant_spin(s_plant_save);   // the planted cost (off unless set)
    // the profile's laps: only a save that is kept counts (a refusal returns before s_prof sees it)
    double lap_t[kSvGba + 1] = {now_us()};
    std::vector<OwedRec> owed;   // the owed completions (the DVD worker drained first)
    if (const char* ow = nullptr; g_owed_on && !collect_owed(owed, &ow)) return refuse(why, ow);
    lap_t[kSvOwed] = now_us();
    // the slot: after the newest; a second save at the newest slot's own field adds to that slot (its
    // undo log grows: entries apply newest first); a save behind the newest is refused
    const bool again = g_newest >= 0 && g_ring[g_newest].valid && g_ring[g_newest].field == field;
    if (!again && g_newest >= 0 && g_ring[g_newest].valid && g_ring[g_newest].field > field)
        return refuse(why, "behind_newest");
    // GBA clients first: a client not at a snapshot point refuses before anything changes
    Pool::Hold hold(g_pool);   // the helpers awake for this save's parallel parts
    // the clients' saves at once, a client a thread (g_pool): each reads and writes only its own instance
    // and blob (port/gba/native/runtime.cpp save: what saves share is atomic). A client that refuses still refuses the
    // save; the others' saves have then been made too (before, only those ahead of it: each is a base and its write
    // watch, consistent alone, as before)
    int saved[kChans] = {};
    g_pool.parallel_for(kChans, 1, [](void* p, uint32_t c0, uint32_t c1) {
        for (uint32_t c = c0; c < c1; ++c) static_cast<int*>(p)[c] = ffcc::gba::rb_save_chan(int(c), g_gba_tmp[c]);
    }, saved);
    for (int c = 0; c < kChans; ++c)
        if (saved[c] == 0) return refuse(why, "gba_not_at_snapshot_point");
    const double t_gba = now_us();
    s_save_gba_us.add(t_gba - a);
    s_prof[kSvChecks].add(lap_t[0] - a);
    s_prof[kSvOwed].add(lap_t[kSvOwed] - lap_t[0]);
    s_prof[kSvGba].add(t_gba - lap_t[kSvOwed]);
    if (s_region_save_us.size() != g_regions.size()) {
        s_region_save_us.assign(g_regions.size(), Stat{});
        s_region_bytes.assign(g_regions.size(), 0);
        for (size_t ri = 0; ri < g_regions.size(); ++ri)
            for (auto& u : g_regions[ri].units) s_region_bytes[ri] += u.n;
    }
    double statics_us = 0;
    const int idx = again ? g_newest : g_newest < 0 ? 0 : (g_newest + 1) % kSlots;
    Slot& s = g_ring[idx];
    for (int c = 0; c < kChans; ++c) s.gba[c].swap(g_gba_tmp[c]);
    std::memcpy(s.gba_saved, saved, sizeof saved);
    size_t bytes = 0;
    if (!g_shadowed) {
        fill_shadows();
        for (auto& u : s.undo) u.clear();   // the first slot: nothing before it
    } else {
        // the statics' dirty units found at once, the compare split over g_pool, where the loop below
        // reaches the first statics section (nothing between writes them); each region's copies and hashes split too
        // (save_dirty_units), but ARAM's (the fault-tracked units are re-protected one by one, below)
        bool compared = false;
        for (size_t ri = 0; ri < g_regions.size(); ++ri) {
            const double t_r = now_us();
            Region& r = g_regions[ri];
            Undo& u = s.undo[ri];
            if (!again) u.clear();
            if (r.track != Track::Compare) {
                find_dirty(r, true);
            } else if (!compared) {
                compare_statics(std::vector<uint8_t>(g_regions.size(), 1));
                compared = true;
            }
            if (r.track != Track::Fault) {
                bytes += 2 * save_dirty_units(r, u);
                for (uint32_t k : r.dirty) invalidate_portable(r, k);
            } else for (uint32_t k : r.dirty) {
                Unit& x = r.units[k];
                u.unit.push_back(k);
                u.hash.push_back(r.hash[k]);
                const size_t o = u.data.size();
                u.data.resize(o + x.n);
                std::memcpy(u.data.data() + o, r.shadow.data() + x.off, x.n);
                std::memcpy(r.shadow.data() + x.off, x.p, x.n);
                r.hash[k] = hash64(x.p, x.n, k);
                invalidate_portable(r, k);
                if (r.track == Track::Fault) {
                    r.dirty_mark[k] = 0;
                    protect_unit(r, k);
                }
                bytes += 2 * size_t(x.n);
            }
            (ri == 0 ? s_dirty_mem1 : r.track == Track::Fault ? s_dirty_aram : s_dirty_statics).add(double(r.dirty.size()));
            const double us = now_us() - t_r;
            s_region_save_us[ri].add(us);
            if (ri == 0) s_prof[kSvMem1].add(us);
            else if (r.track == Track::Fault) s_prof[kSvAram].add(us);
            else statics_us += us;
        }
        s_prof[kSvStatics].add(statics_us);
        if (g_verify && !verify_shadows()) ffcc::status::count("rb_state", "verify_missed_saves");
    }
    s_save_regions_us.add(now_us() - t_gba);
    Lap lp{now_us()};
    if (!owed.empty()) {
        ++s_owed_saves;
        s_owed_records += owed.size();
        uint64_t ob = 0;
        for (auto& r : owed) ob += r.stage ? r.stage->bytes.size() : 0;
        s_owed_bytes_max = std::max(s_owed_bytes_max, ob);
    }
    s.owed.swap(owed);
    for (int c = 0; c < 2; ++c) card_now(c, s.card[c]);
    lp.lap(kSvCard);
    ser_irq(s.irq);
    ser_dvd(s.dvd);
    ffcc::runtime::rb_held_save(s.held);
    ser_keys(s.keys);
    ffcc::gba::rb_backend_save(s.backend);
    s.draw.resize(port_drawonly_rb_size());
    port_drawonly_rb_save(s.draw.data(), s.draw.size());
    lp.lap(kSvSer);
    s.fibers.resize(port_fiber_count());
    for (size_t i = 0; i < s.fibers.size(); ++i) {
        FiberSave& f = s.fibers[i];
        port_fiber_info(i, &f.slot, &f.top, &f.started, &f.id);
        f.fiber = port_fiber_rb_ptr(i);
        f.sp = *f.slot;
        if (f.started && f.sp) f.stack.assign(reinterpret_cast<const uint8_t*>(f.sp), reinterpret_cast<const uint8_t*>(f.top));
        else f.stack.clear();
        bytes += f.stack.size();
    }
    for (int c = 0; c < kChans; ++c) bytes += saved[c] > 0 ? s.gba[c].size() : 0;
    s.resume = ffcc::sim::parked();
    s.churn = port_fiber_churn();
    s.next_fid = port_fiber_rb_next_id();
    s.threads.resize(port_os_rb_threads_save(nullptr, 0));
    port_os_rb_threads_save(s.threads.data(), s.threads.size());
    s.field = field;
    if (g_verify) {
        s.verify_hash.resize(g_regions.size());
        for (size_t ri = 0; ri < g_regions.size(); ++ri) s.verify_hash[ri] = g_regions[ri].hash;
    }
    s.valid = true;
    g_newest = idx;
    {   // the ended fibers no slot names any more
        static bool first = true;
        if (first || port_fiber_rb_dead()) {
            std::vector<void*> keep;
            for (const Slot& x : g_ring)
                if (x.valid)
                    for (const FiberSave& f : x.fibers) keep.push_back(f.fiber);
            port_fiber_rb_trim(keep.data(), keep.size());
            first = false;
        }
    }
    lp.lap(kSvStacks);
    // each native client keeps the finished frames these slots' blobs name, however many
    // frames it finishes before a restore (a catch-up burst ran more than its old ring of 32 in one probe)
    // each slot's frame hashes are read when it is saved (a slot's blob never changes after), so a save
    // parses only its own blobs, not every live slot's again
    for (int c = 0; c < kChans; ++c)
        s.gba_frame_ok[c] = s.gba_saved[c] > 0 && ffcc::gba::native::blob_frame_hash(s.gba[c].data(), s.gba[c].size(), &s.gba_frame[c]);
    for (int c = 0; c < kChans; ++c) {
        if (s.gba_saved[c] <= 0) continue;
        uint64_t live[kSlots];
        size_t nlive = 0;
        for (const Slot& x : g_ring)
            if (x.valid && x.gba_saved[c] > 0 && x.gba_frame_ok[c]) live[nlive++] = x.gba_frame[c];
        ffcc::gba::rb_retain_chan(c, live, nlive);
    }
    lp.lap(kSvRetain);
    ++s_saves;
    mark_clean();
    s_bytes.add(double(bytes));
    g_last_save = now_us() - a;
    s_save_us.add(g_last_save);
    return true;
}

bool restore(uint32_t field, void** resume, const char* skip, std::string* why) {
    const double a = now_us();
    const int t = ring_index_of(field);
    if (t < 0) return refuse(why, "no_slot");
    Slot& s = g_ring[t];
    // a thread started or ended since the slot (a refused correction ends the session in a desync); 0: refused,
    // as before (the control)
    static const bool s_threads = [] { const char* p = std::getenv("FFCC_RB_THREADS"); return !(p && *p == '0'); }();
    if (!s_threads && port_fiber_churn() != s.churn) return refuse(why, "fiber_churn");
    // FFCC_RB_OWED=0 (the old rule): a completion owed belongs to the abandoned timeline and Aurora's
    // DVD layer holds a record of it that a restore can't take back: refused: the
    // abandoned timeline's records are dropped and the slot's re-armed (rearm_owed, below)
    if (!g_owed_on && port_irq_rb_pending()) return refuse(why, "completion_owed");
    std::vector<void*> fibers;
    std::vector<uint64_t> fids;
    std::vector<int> fstarted;
    for (const FiberSave& f : s.fibers) fibers.push_back(f.fiber), fids.push_back(f.id), fstarted.push_back(f.started);
    if (!port_fiber_rb_can_restore(fibers.data(), fids.data(), fstarted.data(), fibers.size())) return refuse(why, "fiber_changed");
    // a native GBA client restarted since the slot (a JoyBoot's program start gives it a new fiber: the
    // play-like boot, measured "the stack top moved" at its 4 clients, then heap corruption) can't take the
    // slot's blob back: refused before anything changes, as the threads' churn above
    if (!(skip && !std::strcmp(skip, "gba")))
        for (int c = 0; c < kChans; ++c)
            if (s.gba_saved[c] > 0 && !ffcc::gba::rb_can_restore_chan(c, s.gba[c].data(), s.gba[c].size()))
                return refuse(why, "gba_client_restarted");
    Lap lp{a};
    lp.lap(kRsChecks);
    // the worker done with every command first (an unstaged read writes game memory; the revert below
    // must come after it)
    if (g_owed_on) port_dvd_rb_drain();
    lp.lap(kRsDrain);
    {
        Pool::Hold hold(g_pool);   // the helpers awake for the revert's compare
        revert_to_shadow(skip);
    }
    lp.lap(kRsRevert);
    // the undo logs from the newest slot down to t + 1
    for (int k = g_newest; k != t; k = (k - 1 + kSlots) % kSlots) {
        Slot& n = g_ring[k];
        for (size_t ri = 0; ri < g_regions.size(); ++ri) {
            Region& r = g_regions[ri];
            const Undo& u = n.undo[ri];
            size_t o = u.data.size();
            for (size_t j = u.unit.size(); j-- > 0;) {   // newest entries first (a slot saved twice)
                Unit& x = r.units[u.unit[j]];
                o -= x.n;
                if (!(skip && r.name == skip)) std::memcpy(x.p, u.data.data() + o, x.n);
                std::memcpy(r.shadow.data() + x.off, u.data.data() + o, x.n);
                r.hash[u.unit[j]] = u.hash[j];
                invalidate_portable(r, u.unit[j]);
            }
        }
        n.valid = false;
    }
    g_newest = t;
    lp.lap(kRsUndo);
    restore_serialized(kSerialized[0], s, skip);   // irq
    restore_serialized(kSerialized[1], s, skip);   // dvd
    if (g_owed_on) rearm_owed(s, skip && !std::strcmp(skip, "owed"));
    const double ser_us = lp.take();
    if (!(skip && !std::strcmp(skip, "card_state"))) card_restore(s);
    lp.lap(kRsCard);
    // held, gba_bridge, gba_backend, and the picture's map cull as it was at the slot: a restore inside a
    // town pass (calc before the boundary, draws after it) otherwise draws the rest of the pass with the
    // abandoned timeline's cull
    for (size_t i = 2; i < sizeof kSerialized / sizeof kSerialized[0]; ++i) restore_serialized(kSerialized[i], s, skip);
    lp.lap(kRsSer, ser_us);
    if (!(skip && !std::strcmp(skip, "gba")))
        for (int c = 0; c < kChans; ++c)
            if (s.gba_saved[c] > 0 && !ffcc::gba::rb_restore_chan(c, s.gba[c].data(), s.gba[c].size())) {
                // P4's blob is framed and strict (a section not read to its end refuses the whole client): a
                // refusal here is also a format one side changed, counted as one
                ffcc::status::count("rb_state", "gba_restore_failed");
                section_read("gba", s.gba[c].size(), PORT_RB_SHORT);
                std::fprintf(stderr, "[p6] restore of field %u: GBA client %d not restored\n", s.field, c);
            }
    lp.lap(kRsGba);
    if (const int n = port_fiber_rb_restore(fibers.data(), fstarted.data(), fibers.size(), s.next_fid))
        ffcc::status::count("rb_state", "threads_changed", n);
    port_os_rb_threads_restore(s.threads.data(), s.threads.size());
    if (!(skip && !std::strcmp(skip, "stacks")))
        for (auto& f : s.fibers) {
            if (!f.started || !f.sp) continue;
            std::memcpy(reinterpret_cast<void*>(f.sp), f.stack.data(), f.stack.size());
            *f.slot = f.sp;
        }
    lp.lap(kRsStacks);
    if (g_verify && !skip && s.verify_hash.size() == g_regions.size()) {   // the live state = the save's
        for (size_t ri = 0; ri < g_regions.size(); ++ri) {
            Region& r = g_regions[ri];
            for (size_t u = 0; u < r.units.size(); ++u) {
                const uint64_t h = hash64(r.units[u].p, r.units[u].n, u);
                if (h != s.verify_hash[ri][u] || r.hash[u] != h) {
                    if (!s_verify_restore_bad++ || s_verify_first.empty()) {
                        char b[160];
                        std::snprintf(b, sizeof b, "restore to %u (newest was %u): %s unit %zu at %p: live %s, table %s",
                                      field, latest(), r.name.c_str(), u, static_cast<void*>(r.units[u].p),
                                      h == s.verify_hash[ri][u] ? "ok" : "differs", r.hash[u] == s.verify_hash[ri][u] ? "ok" : "differs");
                        s_verify_first = b;
                        std::fprintf(stderr, "[p6] verify: %s\n", b);
                    }
                }
            }
        }
    }
    if (resume) *resume = s.resume;
    ++s_restores;
    if (skip) g_clean = false;   // the skipped section differs from its shadow
    else mark_clean();
    g_last_restore = now_us() - a;
    s_restore_us.add(g_last_restore);
    return true;
}

// ---- the mutation self-test and the skip controls ----------------------------------------------
namespace {
struct Mut {
    std::string section;
    std::vector<int> own;     // the section's partitions
    bool done = false, only_own = false, restored = false, named = false;
    std::vector<std::string> changed, reported;
    std::string where;
};
std::vector<int> parts_of(const std::string& sec) {
    for (Region& r : g_regions)
        if (r.name == sec) return r.parts;
    if (sec == "irq") return {g_part_irq};
    if (sec == "dvd") return {g_part_dvd};
    if (sec == "held") return {g_part_held};
    if (sec == "gba_bridge") return {g_part_keys};
    if (sec == "gba_backend") return {g_part_backend};
    if (sec == "stacks") return {g_part_stacks};
    if (sec == "owed") return {g_part_owed};
    if (sec == "card_state") return {g_part_card};
    if (sec == "gba") {
        std::vector<int> v;
        for (int c = 0; c < kChans; ++c)
            if (port_gba_chan_present(c)) v.push_back(g_part_gba0 + c);
        return v;
    }
    return {};
}
// One byte of the section changed in the live state; false: nothing to flip (e.g. no GBA)
bool flip(const std::string& sec, std::string& where) {
    g_clean = false;
    for (Region& r : g_regions)
        if (r.name == sec) {
            Unit& x = r.units[r.units.size() / 2];
            uint8_t* p = x.p + x.n / 2;
            char b[64];
            std::snprintf(b, sizeof b, "%p", static_cast<void*>(p));
            where = b;
            *p ^= 0x5A;   // ARAM: the write faults once, the handler marks the page
            return true;
        }
    if (sec == "irq") {
        uint32_t f, n;
        port_irq_rb_get(&f, &n);
        port_irq_rb_set(f, n ^ 0x40000000u);
        where = "next_id";
        return true;
    }
    // the serialized sections and the GBA clients: each format's owner plants its own change (
    // a flip here that hand-encoded another file's layout went stale when the layout changed, and R2's held
    // flip changed nothing)
    if (sec == "dvd") {
        where = port_dvd_rb_plant();
        return true;
    }
    if (sec == "held") {
        ffcc::runtime::rb_held_plant(where);
        return true;
    }
    if (sec == "gba_bridge") {
        where = port_gba_keys_rb_plant();
        return true;
    }
    if (sec == "gba_backend") return ffcc::gba::rb_backend_plant(where);
    if (sec == "owed") {   // the first owed completion's release field moved (restored by re-arming)
        if (!g_owed_on) return false;
        std::vector<port_irq_owed> v(port_irq_rb_owed(nullptr, 0, nullptr));
        if (v.empty()) return false;
        port_irq_rb_owed(v.data(), v.size(), nullptr);
        port_irq_set_release(v[0].id, v[0].release ^ 0x40000000u);
        where = "release of completion " + std::to_string(v[0].id);
        return true;
    }
    if (sec == "card_state") {   // one byte of the first mounted card's image (restored with the image)
        for (int c = 0; c < 2; ++c) {
            CardSave cs;
            card_now(c, cs);
            if (!cs.gen || !cs.image || cs.image->bytes.empty()) continue;
            std::vector<uint8_t> img = cs.image->bytes;
            img[img.size() / 2] ^= 0x5A;
            if (!aurora_card_rb_restore(c, cs.meta->bytes.data(), cs.meta->bytes.size(), img.data(), img.size())) return false;
            where = "card " + std::to_string(c) + " image middle";
            return true;
        }
        return false;
    }
    if (sec == "stacks") {
        uint64_t* site = park_site_of_first();
        if (!site) return false;
        *site ^= 0x10;   // the park site (restored before anything resumes)
        where = "first thread's park site";
        return true;
    }
    if (sec == "gba") {
        for (int c = 0; c < kChans; ++c) {
            std::vector<uint8_t> b;
            if (ffcc::gba::rb_save_chan(c, b) != 1) continue;   // the first client a save takes
            return ffcc::gba::rb_plant_chan(c, where);
        }
        return false;
    }
    return false;
}

// The format controls: each serialized section's restore given its saved blob one byte
// long (a byte past the format's end) and one byte short (the format's last byte missing) must report both,
// and each saved GBA client's blob both ways must be refused. The reports go to a claim, not the run's status;
// the caller restores the slot for real afterwards.
struct FormatCtl {
    std::string section;
    bool long_caught = false, short_caught = false;
};
std::vector<FormatCtl> format_controls(const Slot& s) {
    std::vector<FormatCtl> out;
    long long claim = 0;
    g_read_claim = &claim;
    auto one = [&](const char* name, auto&& restore_fn, const std::vector<uint8_t>& b) {
        FormatCtl c;
        c.section = name;
        std::vector<uint8_t> v = b;
        v.push_back(0x5A);
        long long before = claim;
        restore_fn(v);
        c.long_caught = claim > before;
        if (!b.empty()) {
            v.assign(b.begin(), b.end() - 1);
            before = claim;
            restore_fn(v);
            c.short_caught = claim > before;
        }
        out.push_back(c);
    };
    for (const SerSection& x : kSerialized)
        one(x.name, [&](const std::vector<uint8_t>& v) { section_read(x.name, v.size(), x.restore(v.data(), v.size())); },
            s.*x.blob);
    for (int c = 0; c < kChans; ++c)
        if (s.gba_saved[c] > 0) {
            const std::string name = "gba" + std::to_string(c);
            one(name.c_str(), [&](const std::vector<uint8_t>& v) {
                if (!ffcc::gba::rb_restore_chan(c, v.data(), v.size())) section_read("gba", v.size(), PORT_RB_SHORT);
            }, s.gba[c]);
        }
    g_read_claim = nullptr;
    return out;
}

std::vector<std::string> diff_names(const Digest& a, const Digest& b) {
    std::vector<std::string> v;
    for (size_t i = 0; i < a.parts.size() && i < b.parts.size(); ++i)
        if (a.parts[i] != b.parts[i]) v.push_back(g_part_names[i]);
    return v;
}

void json_list(FILE* f, const std::vector<std::string>& v) {
    std::fputc('[', f);
    for (size_t i = 0; i < v.size(); ++i) std::fprintf(f, "%s\"%s\"", i ? ", " : "", v[i].c_str());
    std::fputc(']', f);
}

bool selftest(uint32_t field) {
    FILE* f = g_selftest_report.empty() ? nullptr : std::fopen(g_selftest_report.c_str(), "wb");
    ffcc::state::Digest probe_build;
    ffcc::state::digest(probe_build);   // the table exists from here
    std::vector<std::string> secs;
    for (Region& r : g_regions) secs.push_back(r.name);
    for (const char* s : {"irq", "dvd", "held", "gba_bridge", "gba_backend", "stacks", "gba", "owed", "card_state"}) secs.push_back(s);
    std::string why;
    if (!save(field, &why)) {   // not savable here (a GBA client mid-frame, ...): the next field
        if (f) std::fclose(f);
        ffcc::status::count("rb_selftest_retries", why.c_str());
        return false;
    }
    Digest d0;
    digest_live(d0);
    std::vector<Mut> muts;
    bool all_ok = true;
    for (auto& sec : secs) {
        Mut m;
        m.section = sec;
        m.own = parts_of(sec);
        if (m.own.empty() || !flip(sec, m.where)) {
            muts.push_back(m);
            continue;
        }
        m.done = true;
        Digest d1;
        digest_live(d1);
        m.changed = diff_names(d0, d1);
        m.only_own = !m.changed.empty();
        for (auto& c : m.changed) {
            bool own = false;
            for (int p : m.own) own = own || g_part_names[size_t(p)] == c;
            m.only_own = m.only_own && own;
        }
        void* r = nullptr;
        restore(field, &r);
        Digest d2;
        digest_live(d2);
        m.restored = d2 == d0;
        // the control: the same flip, restored with this section skipped: the digest names it
        std::string w2;
        flip(sec, w2);
        restore(field, &r, sec.c_str());
        Digest d3;
        digest_live(d3);
        m.reported = diff_names(d0, d3);
        m.named = !m.reported.empty();
        for (auto& c : m.reported) {
            bool own = false;
            for (int p : m.own) own = own || g_part_names[size_t(p)] == c;
            m.named = m.named && own;
        }
        restore(field, &r);   // back to the saved state: the skipped section's flip undone too
        Digest d4;
        digest_live(d4);
        if (d4 != d0) all_ok = false;
        muts.push_back(m);
    }
    // the format controls (a blob one byte long and one short, per serialized section and client), then the
    // slot restored for real: the state must be the saved one again
    const std::vector<FormatCtl> fmt = g_newest >= 0 ? format_controls(g_ring[g_newest]) : std::vector<FormatCtl>{};
    {
        void* r = nullptr;
        restore(field, &r);
        Digest d5;
        digest_live(d5);
        if (d5 != d0) all_ok = false;
    }
    ffcc::status::set("rb_selftest", all_ok ? "done" : "state_changed");
    ffcc::status::set("rb_selftest_field", (long long)field);
    if (!f) return true;
    std::fprintf(f, "{\"field\": %u, \"row\": %lld, \"back_to_saved\": %s,\n\"table\": [\n", field, ffcc::runtime::current_row(),
                 all_ok ? "true" : "false");
    for (size_t i = 0; i < secs.size(); ++i) {
        const std::string& s = secs[i];
        const char* kind = "struct";
        size_t bytes = 0;
        for (Region& r : g_regions)
            if (r.name == s) {
                kind = r.track == Track::WriteWatch ? "mem1" : r.track == Track::Fault ? "aram" : "statics";
                for (auto& u : r.units) bytes += u.n;
            }
        if (s == "stacks") {
            kind = "stacks";
            for (auto& fs : g_ring[g_newest].fibers) bytes += fs.stack.size();
        } else if (s == "gba") {
            kind = "gba";
            for (int c = 0; c < kChans; ++c) bytes += g_ring[g_newest].gba_saved[c] > 0 ? g_ring[g_newest].gba[c].size() : 0;
        } else if (s == "irq") {
            bytes = g_ring[g_newest].irq.size();
        } else if (s == "dvd") {
            bytes = g_ring[g_newest].dvd.size();
        } else if (s == "held") {
            bytes = g_ring[g_newest].held.size();
        } else if (s == "gba_backend") {
            bytes = g_ring[g_newest].backend.size();
        } else if (s == "gba_bridge") {
            bytes = g_ring[g_newest].keys.size();
        } else if (s == "owed") {
            for (auto& r : g_ring[g_newest].owed) bytes += sizeof r.e + sizeof r.rec + (r.stage ? r.stage->bytes.size() : 0);
        } else if (s == "card_state") {
            for (auto& c : g_ring[g_newest].card) bytes += (c.meta ? c.meta->bytes.size() : 0) + (c.image ? c.image->bytes.size() : 0);
        }
        std::vector<std::string> pn;
        for (int p : parts_of(s)) pn.push_back(g_part_names[size_t(p)]);
        int clients = 0;
        for (int c = 0; c < kChans; ++c) clients += g_ring[g_newest].gba_saved[c] > 0;
        const bool empty = (s == "gba" && !clients) || (s == "owed" && g_ring[g_newest].owed.empty()) ||
                           (s == "card_state" && !g_ring[g_newest].card[0].gen && !g_ring[g_newest].card[1].gen);
        std::fprintf(f, "{\"name\": \"%s\", \"kind\": \"%s\", \"bytes\": %zu, \"clients\": %d, \"empty\": %s, \"parts\": ",
                     s.c_str(), kind, bytes, s == "gba" ? clients : 0, empty ? "true" : "false");
        json_list(f, pn);
        std::fprintf(f, "}%s\n", i + 1 < secs.size() ? "," : "");
    }
    std::fprintf(f, "],\n\"mutation\": {\"sections\": {\n");
    for (size_t i = 0; i < muts.size(); ++i) {
        const Mut& m = muts[i];
        std::fprintf(f, "\"%s\": {\"done\": %s, \"flipped_at\": \"%s\", \"own_part\": \"%s\", \"changed_parts\": ", m.section.c_str(),
                     m.done ? "true" : "false", m.where.c_str(),
                     m.own.empty() ? "" : g_part_names[size_t(m.own[0])].c_str());
        json_list(f, m.changed);
        std::fprintf(f, ", \"only_own\": %s, \"restored_equal\": %s}%s\n", m.only_own ? "true" : "false",
                     m.restored ? "true" : "false", i + 1 < muts.size() ? "," : "");
    }
    std::fprintf(f, "}},\n\"skip_controls\": {\n");
    for (size_t i = 0; i < muts.size(); ++i) {
        const Mut& m = muts[i];
        std::fprintf(f, "\"%s\": {\"named\": %s, \"reported\": ", m.section.c_str(), m.named ? "true" : "false");
        json_list(f, m.reported);
        std::fprintf(f, "}%s\n", i + 1 < muts.size() ? "," : "");
    }
    // each serialized section's and saved client's restore, a blob one byte long and one short
    std::fprintf(f, "},\n\"format_controls\": {\n");
    for (size_t i = 0; i < fmt.size(); ++i)
        std::fprintf(f, "\"%s\": {\"long_caught\": %s, \"short_caught\": %s}%s\n", fmt[i].section.c_str(),
                     fmt[i].long_caught ? "true" : "false", fmt[i].short_caught ? "true" : "false",
                     i + 1 < fmt.size() ? "," : "");
    std::fprintf(f, "}}\n");
    std::fclose(f);
    return true;
}
}  // namespace

// FFCC_RB_ROLLBACK=P:EVERY[:FROM[:PHASE]] (R4's cost): every EVERY fields from FROM (default 600), a rollback
// of P fields: the ring's slot P fields back restored and the P fields replayed quietly (their inputs
// from the history), timed from the restore's start to the boundary where the replay has caught up
// FFCC_RB_DIGEST_LOG=PATH: every field (after its save), the portable digest, one line "field owed
// part,part,..." (hex; owed 1: a host completion was owed, the line is still written); the first line
// "# parts" and the names. FFCC_RB_DUMP_MEM1=F1,F2,..: MEM1 at those fields to PATH.mem1.F.bin.
// FFCC_RB_PLANT_HOSTPTR=F (the test's control): from field F on, one MEM1 word (0x817FFFF0, the top
// of MEM1) holds a host heap pointer, rewritten every field: two processes must differ there.
// FFCC_RB_PLANT_BYTE=F (render_digest.py's control): one MEM1 byte flipped once at field F.
// FFCC_RB_PLANT_ARAM=F (xbuild_digest.py's ARAM control): from field F on, the word 8 KiB below ARAM's top planted.
// FFCC_NET_DUMP's statics (net.cpp): "section key contribution size" a symbol, 0 while it is as at the table's start
void dump_symbols(const char* path) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    for (Region& r : g_regions)
        for (auto& s : r.psyms) {
            const uint64_t hs = symbol_hash(s.p, s.n, s.key);
            std::fprintf(f, "%s %s %016llx %zx\n", r.name.c_str(), s.name.c_str(), (unsigned long long)(hs == s.base ? 0 : hs), s.n);
        }
    std::fclose(f);
}

// FFCC_P5_DRAWONLY_LIST=PATH[:EVERY[p]] (p: only the port's own presents; a discovery aid): every value the portable digest compares that a drawing order
// changes, sampled one scenegraph pass in EVERY (default 20): "static SYMBOL+OFFSET" and "mem1 SOURCE:LINE" (the heap block's
// allocation) with the block's first offsets, how often, by which order and at which field. What the picture decides must not be
// on it: each entry is kept out of the game's memory, named draw-only, or shown the same whatever the picture.
void draw_writes(int priority, int phase) {
    struct Seen { long long n = 0; uint32_t first = 0, last = 0; std::set<int> by; std::set<uint32_t> at; };
    static std::string path;
    static int every = 0;
    static std::map<std::string, Seen> seen;
    static std::vector<std::vector<uint8_t>> before;   // the statics' bytes, region after region, symbol after symbol
    static std::vector<uint8_t> mem;
    static long long pass = 0, sampled = 0;
    static bool open = false, presents_only = false;
    if (every < 0) return;
    if (!every) {
        const char* v = env("FFCC_P5_DRAWONLY_LIST");
        const char* c1 = env("FFCC_P5_DRAWONLY_CHECK");
        if (!v && !(c1 && *c1 == '1')) { every = -1; return; }
        if (!v) v = "p";   // the write check (port/p5/drawonly.cpp): every present, counted in its status
        path = v, every = 20;
        if (path == "p") path.clear(), every = 1;
        const size_t c = path.rfind(':');
        presents_only = v[std::strlen(v) - 1] == 'p';
        if (c != std::string::npos && c > 2) every = std::max(1, std::atoi(path.c_str() + c + 1)), path.resize(c);
    }
    if (priority < 0) {
        open = ++pass % every == 0;
        static size_t written = 0;
        sampled += open;
        if ((open && sampled % 50 == 0) || seen.size() != written)   // a new entry at once: a run may end at it
            if (FILE* f = path.empty() ? nullptr : std::fopen(path.c_str(), "wb")) {
                std::fprintf(f, "# passes sampled %lld of %lld\n", sampled, pass);
                for (auto& [k, s] : seen) {
                    std::fprintf(f, "%s n=%lld first=%u last=%u orders=", k.c_str(), s.n, s.first, s.last);
                    for (int o : s.by) std::fprintf(f, "%x,", unsigned(o));
                    std::fprintf(f, " at=");
                    for (uint32_t a : s.at) std::fprintf(f, "%x,", a);
                    std::fprintf(f, "\n");
                }
                std::fclose(f);
                written = seen.size();
            }
        return;
    }
    static const uint32_t from = uint32_t(env("FFCC_P5_DRAWONLY_LIST_FROM") ? std::atoll(env("FFCC_P5_DRAWONLY_LIST_FROM")) : 0);   // a field
    if (uint32_t(ffcc::sim::field()) < from) return;
    static long long outside[2] = {};
    static bool taken[2] = {};
    static bool deep = true;   // a present: MEM1 and the statics over 64 KiB at one in 8 (the copies cost 0.2 s a frame)
    if (priority >= kPresentVi) {   // the port's own present, outside the game's step: every EVERY-th one
        const int i = priority - kPresentVi;
        if (!phase) taken[i] = ++outside[i] % every == 0, deep = outside[i] % 8 == 0;
        if (!taken[i]) return;
    } else if (!open || presents_only) {
        return;
    } else {
        deep = true;
    }
    const uint32_t field = uint32_t(ffcc::sim::field());
    auto note = [&](const std::string& k, uint32_t at) {
        Seen& s = seen[k];
        if (!s.n++) {
            s.first = field;
            if (priority >= kPresentVi) ffcc::status::count("p5_drawonly_writes", ("present:" + k).c_str(), 1);
        }
        s.last = field, s.by.insert(priority);
        if (s.at.size() < 24) s.at.insert(at);
    };
    const auto* m = reinterpret_cast<const uint8_t*>(kMem1);
    static std::vector<uint8_t> now;
    size_t j = 0;
    for (Region& r : g_regions) {
        if (r.psyms.empty() || (r.name != "game" && r.name != "sdk" && r.name != "msl")) continue;
        for (auto& s : r.psyms) {
            if (before.size() <= j) before.emplace_back();
            if (!deep && s.n > 65536) {
                before[j].clear();
            } else if (!phase) {
                before[j].assign(s.p, s.p + s.n);
            } else if (before[j].size() == s.n && std::memcmp(before[j].data(), s.p, s.n)) {
                now.assign(s.p, s.p + s.n);
                mask_buf(now.data(), s.n, uintptr_t(s.p));   // the digest's view of both
                mask_buf(before[j].data(), s.n, uintptr_t(s.p));
                for (size_t o = 0; o < s.n; o += 4)
                    if (std::memcmp(&before[j][o], &now[o], std::min<size_t>(4, s.n - o))) note("static " + s.name, uint32_t(o));
            }
            ++j;
        }
    }
    if (!deep) return;
    if (!phase) {
        mem.assign(m, m + kMem1Size);
        return;
    }
    if (mem.empty()) return;   // FFCC_P5_DRAWONLY_LIST_FROM reached between an order's two calls
    for (size_t pg = 0; pg < kMem1Size; pg += 4096) {
        if (!std::memcmp(&mem[pg], m + pg, 4096)) continue;
        for (size_t o = pg; o < pg + 4096; o += 4) {
            uint32_t a, b;
            std::memcpy(&a, &mem[o], 4), std::memcpy(&b, m + o, 4);
            if (a == b || (b - uint32_t(kImgWinLo) < uint32_t(kImgWinHi - kImgWinLo) && a - uint32_t(kImgWinLo) < uint32_t(kImgWinHi - kImgWinLo))) continue;
            // the heap block it is in: the nearest header below (memory.h CBlock: marks at 0 and 0x3E, the line at 0x18, the source at 0x1A)
            size_t h = o & ~size_t(31);
            const size_t stop = h > (4u << 20) ? h - (4u << 20) : 0;
            auto mark = [&](size_t x) { uint16_t s, e; std::memcpy(&s, m + x, 2), std::memcpy(&e, m + x + 0x3E, 2); return s == 0x4B41 && e == 0x4D49; };
            while (h > stop && !mark(h)) h -= 32;
            if (!mark(h)) { note("mem1 ?", uint32_t(o)); continue; }
            uint16_t line;
            char src[0x25] = {};
            std::memcpy(&line, m + h + 0x18, 2), std::memcpy(src, m + h + 0x1A, 0x24);
            for (char* c = src; *c; ++c) if (*c <= ' ' || *c > '~') *c = '_';
            note("mem1 " + std::string(src) + ":" + std::to_string(line), uint32_t(o - h - 0x40));
        }
    }
}

void plant_present_write() {
    static bool left = port_drawonly_plant_is("present") != 0;
    static int calls = 0;
    if (!left || ++calls < 600) return;
    if (calls > 640) left = false;   // several: the presents that look at MEM1 see some
    reinterpret_cast<uint8_t*>(kMem1)[0x2FF0] ^= 1;   // unused low memory (below the DOL)
}

namespace {
FILE* g_dlog = nullptr;
bool g_dlog_tried = false;
void digest_log(uint32_t field) {
    const char* path = env("FFCC_RB_DIGEST_LOG");
    if (!path) return;
    if (!g_dlog && !g_dlog_tried) {
        g_dlog_tried = true;
        g_dlog = std::fopen(path, "wb");
        if (g_dlog) {
            std::fprintf(g_dlog, "# parts");
            for (auto& n : g_part_names) std::fprintf(g_dlog, " %s", n.c_str());
            std::fprintf(g_dlog, "\n");
        }
    }
    if (const char* pl = env("FFCC_RB_PLANT_HOSTPTR"); pl && field >= uint32_t(std::atoi(pl))) {
        // a 64-bit heap address (bit 40 set: the Linux build's heap sits under 4 GB, in the image window
        // MEM1's portable view masks, so its low half alone would read as 0)
        static const uint64_t s_heap = uint64_t(uintptr_t(std::malloc(64))) | (1ull << 40);
        std::memcpy(reinterpret_cast<void*>(kMem1 + kMem1Size - 16), &s_heap, 8);
    }
    // FFCC_RB_PLANT_BYTE=F (tools/port/render_digest.py's control): at field F, one game byte
    // (MEM1 0x817FFFE0, below the host-pointer plant's word) flipped once, as a "render-only" option that
    // wrote a texture object or a draw flag into MEM1 would: the digest must differ from field F on
    if (const char* pb = env("FFCC_RB_PLANT_BYTE"); pb && field == uint32_t(std::atoi(pb)))
        reinterpret_cast<volatile uint8_t*>(kMem1 + kMem1Size - 32)[0] ^= 0x01;
    // FFCC_RB_PLANT_ARAM=F (the control): from field F on, the word 8 KiB below ARAM's top holds
    // 0x5A5AC3C3 (outside the image window, so the masked view keeps it), rewritten every field: ARAM is still
    // compared. 8 KiB down, in a whole page: ARAM's buffer is not page aligned, its partial tail unit is
    // compared at the next save, not write-protected, so a plant there (after this field's save) showed a
    // field late (measured: 25,601 for 25,600)
    if (const char* pa = env("FFCC_RB_PLANT_ARAM"); pa && field >= uint32_t(std::atoi(pa)) && ARGetStorageAddress()) {
        const uint32_t v = 0x5A5AC3C3u;
        std::memcpy(static_cast<uint8_t*>(ARGetStorageAddress()) + ((ARGetSize() - 0x2000u) & ~3u), &v, 4);
    }
    if (const char* dm = env("FFCC_RB_DUMP_MEM1")) {
        for (auto& t : split(dm))
            if (uint32_t(std::atoi(t.c_str())) == field) {
                char p[1024];
                std::snprintf(p, sizeof p, "%s.mem1.%u.bin", path, field);
                if (FILE* f = std::fopen(p, "wb")) {
                    std::fwrite(reinterpret_cast<void*>(kMem1), 1, kMem1Size, f);
                    std::fclose(f);
                }
                std::snprintf(p, sizeof p, "%s.aram.%u.bin", path, field);
                if (ARGetStorageAddress())
                    if (FILE* f = std::fopen(p, "wb")) {
                        std::fwrite(ARGetStorageAddress(), 1, ARGetSize(), f);
                        std::fclose(f);
                    }
                // the statics' portable view symbol by symbol ("section key contribution size": 0 while the
                // symbol is as at the table's start): two builds compared
                std::snprintf(p, sizeof p, "%s.syms.%u.txt", path, field);
                if (FILE* f = std::fopen(p, "wb")) {
                    for (Region& r : g_regions)
                        for (auto& s : r.psyms) {
                            const uint64_t hs = symbol_hash(s.p, s.n, s.key);
                            std::fprintf(f, "%s %s %016llx %zx\n", r.name.c_str(), s.name.c_str(),
                                         (unsigned long long)(hs == s.base ? 0 : hs), s.n);
                        }
                    std::fclose(f);
                }
                // the statics sections (units in order, each "rva len" then bytes) and the GBA blobs
                const auto img = uintptr_t(GetModuleHandleW(nullptr));
                for (Region& r : g_regions) {
                    if (r.track != Track::Compare) continue;
                    std::snprintf(p, sizeof p, "%s.%s.%u.bin", path, r.name.c_str(), field);
                    if (FILE* f = std::fopen(p, "wb")) {
                        for (auto& u : r.units) {
                            const uint32_t h[2] = {uint32_t(uintptr_t(u.p) - img), u.n};
                            std::fwrite(h, 4, 2, f);
                            std::fwrite(u.p, 1, u.n, f);
                        }
                        std::fclose(f);
                    }
                }
                for (int c = 0; c < kChans; ++c) {
                    std::vector<uint8_t> b;
                    if (ffcc::gba::rb_save_chan(c, b) != 1) continue;
                    std::snprintf(p, sizeof p, "%s.gba%d.%u.bin", path, c, field);
                    if (FILE* f = std::fopen(p, "wb")) std::fwrite(b.data(), 1, b.size(), f), std::fclose(f);
                }
            }
    }
    if (!g_dlog) return;
    for (int i = 0; i < g_watch_n; ++i)
        std::fprintf(g_dlog, "# watch %u pc=+%llx addr=%llx\n", field, (unsigned long long)(g_watch[i].pc - g_img_lo),
                     (unsigned long long)g_watch[i].addr);
    g_watch_n = 0;
    // ARAM as it is, beside the masked view in the parts: the control that a route copies a
    // word the mask covers into ARAM (tools/p6/xbuild_digest.py: "aram_raw" differs, "aram" doesn't)
    if (g_aram)
        std::fprintf(g_dlog, "# araw %u %016llx\n", field, (unsigned long long)hash64(g_aram->base, g_aram->size, 0));
    ffcc::state::Digest d;
    ffcc::state::digest_portable(d);
    std::fprintf(g_dlog, "%u %d", field, port_irq_rb_pending() ? 1 : 0);
    for (size_t i = 0; i < d.parts.size(); ++i) std::fprintf(g_dlog, "%c%016llx", i ? ',' : ' ', (unsigned long long)d.parts[i]);
    std::fprintf(g_dlog, "%s\n", ffcc::state::gba_sections_text().c_str());
}
}  // namespace

namespace {
// the field that ended at this boundary, timed from the last boundary's exit (the game, Aurora, the native
// clients; the boundary's own save and digest are counted apart): a replayed one (drawn or quiet) or a live one
void field_profile() {
    const double t = now_us(), gba = ffcc::gba::run_us();
    if (g_field_t > 0) {
        const double ms = (t - g_field_t) / 1000.0, gms = (gba - g_field_gba) / 1000.0;
        if (g_rb_target) {
            s_field_replay_ms.add(ms);
            (ffcc::sim::last_step_drew() ? s_field_replay_drawn_ms : s_field_replay_quiet_ms).add(ms);
            s_field_replay_gba_ms.add(gms);
        } else {
            s_field_live_ms.add(ms);
            s_field_live_gba_ms.add(gms);
        }
    }
}
void field_profile_exit() {
    g_field_t = now_us();
    g_field_gba = ffcc::gba::run_us();
}
}  // namespace

void on_boundary(uint32_t field) {
    static const double s_plant_replay = plant_us("FFCC_RB_PLANT_REPLAY_US");
    if (g_rb_target) plant_spin(s_plant_replay);   // the planted cost (off unless set)
    field_profile();
    struct Exit {
        ~Exit() { field_profile_exit(); }
    } exit_mark;
    if (g_rb_target && env("FFCC_RB_TRACE_ROLLBACK")) std::fprintf(stderr, "[p6] replay at %u\n", field), std::fflush(stderr);
    if (g_rb_target && field == g_rb_target) {   // the replay caught up
        s_rollback_ms.add((now_us() - g_rb_t0) / 1000.0);
        g_rb_target = 0;
    }
    // a window with no snapshot at its load, in the digest log as a refused one (no replay re-runs there)
    if (g_rb_depth && !g_rb_target && field > g_rb_last && field >= g_rb_from && (field + g_rb_phase) % g_rb_every == 0 &&
        !has(field - g_rb_depth) && g_dlog && field > g_rb_depth)
        std::fprintf(g_dlog, "# rollback refused %u %u no_snapshot\n", field, field - g_rb_depth);
    if (g_rb_depth && !g_rb_target && field > g_rb_last && field >= g_rb_from && (field + g_rb_phase) % g_rb_every == 0 &&
        has(field - g_rb_depth)) {
        g_rb_last = field;   // once per field (the replay comes back to it)
        const double t0 = now_us();
        void* resume = nullptr;
        // the third shape: FFCC_RB_ROLLBACK_FRAME=1 starts the replay at the field that ended the game
        // frame before the one holding field - P (ffcc::sim::replay_start), as a session's episodes do
        uint32_t load = field - g_rb_depth;
        if (env("FFCC_RB_ROLLBACK_FRAME") && !std::strcmp(env("FFCC_RB_ROLLBACK_FRAME"), "1")) {
            const uint32_t f = ffcc::sim::replay_start(load);
            if (has(f)) load = f;
        }
        std::string rwhy;
        if (restore(load, &resume, nullptr, &rwhy)) {
            if (env("FFCC_RB_TRACE_ROLLBACK")) std::fprintf(stderr, "[p6] rollback %u -> %u\n", field, load), std::fflush(stderr);
            ffcc::sim::set_resume(resume);
            g_rb_target = field;
            g_rb_load = load;
            g_rb_t0 = t0;
            return;   // at field - P now: its slot holds this state already
        }
        ++s_rb_refused;
        // the window the port refused, in the digest log ("# rollback refused FIELD LOAD WHY"): the fields
        // it would have re-run can't be re-run from there (a session's episode can't load there either)
        if (g_dlog) std::fprintf(g_dlog, "# rollback refused %u %u %s\n", field, load, rwhy.empty() ? "?" : rwhy.c_str());
    }
    if (g_selftest_field && field == g_selftest_field) {
        if ((!g_owed_on && port_irq_rb_pending()) || !selftest(field)) ++g_selftest_field;   // the next savable field
    }
    // a replayed field is saved only at the driver's rollback floor. A later rollback
    // that lands inside the replayed span loads the floor (or the load slot, which the ring keeps) and
    // replays a little further, bounded by the prediction cap as before. Here the floor is the replayed
    // field load + FFCC_RB_FLOOR (default 1: the correction confirmed the mispredicted field, one save
    // in the replay; 0: the load slot is the floor, none); FFCC_RB_REPLAY_SAVES=all: every replayed
    // field (the cadence before, the control)
    const bool replaying = g_rb_target && field < g_rb_target;
    std::string refused;
    if (g_snap_every && replaying && !g_replay_saves_all && field != g_rb_load + g_rb_floor) {
        ++s_replay_unsaved;
    } else if (g_snap_every) {
        std::string why;
        if (replaying) ++s_replay_saved;
        if (save(field, &why)) {
            Digest d;
            digest_live(d);
            s_save_digest.add(g_last_save + g_last_digest);
        } else if (!replaying) {
            refused = why.empty() ? "?" : why;
        }
    }
    digest_log(field);
    // a live field whose save was refused can't be a replay's load: the digest log says so ("# refused F
    // WHY"), so tools/p6/replay_state_tests.py's coverage excuses the fields no window could re-run
    if (!refused.empty() && g_dlog) std::fprintf(g_dlog, "# refused %u %s\n", field, refused.c_str());
}

void finish(FILE* f) {
    ffcc::status::set("rb_state_saves", (long long)s_saves);
    ffcc::status::set("rb_state_restores", (long long)s_restores);
    ffcc::status::set("rb_state_refused", (long long)s_refused);
    ffcc::status::set("rb_state_verify_missed", (long long)s_verify_missed);
    ffcc::status::set("rb_state_portable_masked", (long long)s_masked);
    ffcc::status::set("rb_state_game_masked", (long long)s_game_masked);   // MEM1's image-window words
    ffcc::status::set("rb_state_owed_saves", (long long)s_owed_saves);
    ffcc::status::set("rb_state_owed_restores", (long long)s_owed_restores);
    ffcc::status::set("rb_state_card_exports", (long long)s_card_exports);     // images copied (a write since)
    ffcc::status::set("rb_state_card_restores", (long long)s_card_restores);   // images put back
    ffcc::status::set("rb_state_card_changed", (long long)s_card_changed);     // mount/unmount inside a window
    if (!f) return;
    std::fprintf(f, "\"state\": {\"saves\": %llu, \"restores\": %llu, \"refused\": %llu, \"verify_missed\": %llu, "
                    "\"aram_faults\": %llu, \"regions\": %zu, \"parts\": %zu,\n",
                 (unsigned long long)s_saves, (unsigned long long)s_restores, (unsigned long long)s_refused,
                 (unsigned long long)s_verify_missed, (unsigned long long)s_fault_pages, g_regions.size(),
                 g_part_names.size());
    std::fprintf(f, "\"refused_why\": {");
    bool first = true;
    for (auto& [k, v] : s_refused_why) std::fprintf(f, "%s\"%s\": %llu", first ? "" : ", ", k.c_str(), (unsigned long long)v), first = false;
    std::fprintf(f, "},\n");
    put_stat(f, "save_us", s_save_us);
    put_stat(f, "save_gba_us", s_save_gba_us);
    put_stat(f, "save_regions_us", s_save_regions_us);
    put_stat(f, "digest_us", s_digest_us);
    put_stat(f, "save_digest_us", s_save_digest);
    put_stat(f, "restore_us", s_restore_us);
    put_stat(f, "rollback_ms", s_rollback_ms);
    std::fprintf(f, "\"rollback_depth\": %u, \"rollback_every\": %u, \"rollback_refused\": %llu,\n", g_rb_depth, g_rb_every,
                 (unsigned long long)s_rb_refused);
    std::fprintf(f, "\"rollback_perturb\": %u, \"rollback_perturbed_fields\": %llu,\n", unsigned(g_rb_perturb),
                 (unsigned long long)s_rb_perturbed);
    // the replay's save cadence, and the GBA clients' incremental saves (port/gba/native/native.h)
    std::fprintf(f, "\"replay_saves\": \"%s\", \"rollback_floor\": %u, \"replayed_saved\": %llu, \"replayed_unsaved\": %llu,\n",
                 g_replay_saves_all ? "all" : "floor", g_rb_floor, (unsigned long long)s_replay_saved,
                 (unsigned long long)s_replay_unsaved);
    {
        uint64_t c[6] = {};
        ffcc::gba::native::inc_counts(c);
        std::fprintf(f, "\"gba_inc\": {\"saves\": %llu, \"incremental\": %llu, \"checked\": %llu, \"mismatch\": %llu, "
                        "\"blocks_taken\": %llu, \"blocks_compared\": %llu},\n",
                     (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[3],
                     (unsigned long long)c[4], (unsigned long long)c[5]);
        std::fprintf(f, "\"gba_save_profile_us\": %s,\n", ffcc::gba::native::save_profile().c_str());
        ffcc::status::set("gba_inc_mismatch", (long long)c[3]);
    }
    put_stat(f, "dirty_mem1_pages", s_dirty_mem1);
    put_stat(f, "dirty_aram_pages", s_dirty_aram);
    put_stat(f, "dirty_statics_chunks", s_dirty_statics);
    std::fprintf(f, "\"cmp_threads\": %d,\n", g_pool.helpers());   // the statics' compare helpers
    put_stat(f, "bytes_copied", s_bytes);
    std::fprintf(f, "\"verify_restore_bad\": %llu, \"verify_first\": \"%s\",\n", (unsigned long long)s_verify_restore_bad,
                 s_verify_first.c_str());
    std::fprintf(f, "\"owed\": {\"on\": %s, \"saves\": %llu, \"records\": %llu, \"stage_bytes_max\": %llu, \"restores\": %llu, "
                    "\"discarded\": %llu},\n",
                 g_owed_on ? "true" : "false", (unsigned long long)s_owed_saves, (unsigned long long)s_owed_records,
                 (unsigned long long)s_owed_bytes_max, (unsigned long long)s_owed_restores, (unsigned long long)s_owed_discarded);
    // the profile (each step's mean / p50 / p99 / max in us; the fields in ms)
    std::fprintf(f, "\"profile\": {\n");
    for (int k = 0; k < kProfN; ++k) put_stat(f, kProfName[k], s_prof[k]);
    put_stat(f, "field_replay_ms", s_field_replay_ms);
    put_stat(f, "field_replay_drawn_ms", s_field_replay_drawn_ms);
    put_stat(f, "field_replay_quiet_ms", s_field_replay_quiet_ms);
    put_stat(f, "field_replay_gba_ms", s_field_replay_gba_ms);
    put_stat(f, "field_live_ms", s_field_live_ms);
    put_stat(f, "field_live_gba_ms", s_field_live_gba_ms);
    std::fprintf(f, "\"regions\": [");
    for (size_t ri = 0; ri < s_region_save_us.size() && ri < g_regions.size(); ++ri) {
        const Stat& s = s_region_save_us[ri];
        std::fprintf(f, "%s{\"name\": \"%s\", \"bytes\": %.0f, \"save_mean_us\": %.3f, \"save_p99_us\": %.3f}", ri ? ", " : "",
                     g_regions[ri].name.c_str(), s_region_bytes[ri], s.n ? s.sum / double(s.n) : 0.0, s.pct(0.99));
    }
    std::fprintf(f, "]},\n");
    std::fprintf(f, "\"verify\": %s},\n", g_verify ? "true" : "false");
}

}  // namespace ffcc::state

// P-W1: add_drawonly for the files compiled with the game's flags (port/p5/drawonly_game.cpp)
extern "C" void port_state_add_drawonly(const void* p, size_t n, const char* name) { ffcc::state::add_drawonly(p, n, name); }
