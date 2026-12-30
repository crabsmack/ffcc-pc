// port/p6/rb.cpp: Rollback measurement prototypes: the census of the GameCube side's state
// per field and the save / excursion / restore / replay probe (port/p6/rb.h has the switches). The
// base design is X-Men 2's runner/rb_state.c + rb_probe.c; the snapshot here is a
// prototype in memory (copies, not a serialized blob) to find what a GameCube-side snapshot must hold
// and what it costs. Inert unless FFCC_RB_CENSUS or FFCC_RB_PROBE is set.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "rb.h"
#include "sim.h"
#include "state.h"

#include <aurora/dvd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../runtime/runtime.h"
#include "../sdk/aurora_bridge.h"
#include "../sdk/port_sdk.h"
#include "../status.h"

extern "C" void* ARGetStorageAddress(void);   // Aurora's lib/dolphin/AR.cpp (the ARAM buffer)
extern "C" unsigned int ARGetSize(void);
// port/gba/backend.cpp: the native GBA clients' snapshots, -1 when a port runs emulated
extern "C" int port_gba_rb_save(void);
extern "C" int port_gba_rb_restore(void);
extern "C" uint64_t port_gba_rb_digest(void);
extern "C" size_t port_gba_rb_bytes(void);
extern "C" void port_gba_rb_perturb_keys(void);

namespace {

constexpr uintptr_t kMem1 = 0x80000000u;
constexpr size_t kMem1Size = 0x01800000u;
constexpr size_t kPage = 4096;
constexpr int kMaxDepth = 64;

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

// a fast change hash: four FNV-like lanes over 64-bit words, folded (in-process comparison only)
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

struct Stat {
    double sum = 0, max = 0;
    uint64_t n = 0;
    std::vector<float> all;
    void add(double v) {
        sum += v, n++;
        if (v > max) max = v;
        if (all.size() < 200000) all.push_back(float(v));
    }
    double mean() const { return n ? sum / double(n) : 0; }
    double pct(double q) const {
        if (all.empty()) return 0;
        std::vector<float> s = all;
        size_t k = size_t(q * double(s.size() - 1));
        std::nth_element(s.begin(), s.begin() + long(k), s.end());
        return s[k];
    }
};

void put_stat(FILE* f, const char* name, const Stat& s, bool comma = true) {
    std::fprintf(f, "\"%s\": {\"n\": %llu, \"mean\": %.3f, \"p50\": %.3f, \"p99\": %.3f, \"max\": %.3f}%s\n", name,
                 (unsigned long long)s.n, s.mean(), s.pct(0.5), s.pct(0.99), s.max, comma ? "," : "");
}

// ---- the statics (FFCC_RB_RANGES) ------------------------------------------------------------
struct Sym {
    uint8_t* p;
    size_t n;
    std::string owner, obj, name;
    bool restore = false;
    uint64_t changed = 0;    // census windows in which it changed
    uint64_t carrier = 0;    // probe: replayed fields where it differed from the excursion's
    size_t off = 0;          // offset in the all-statics copy
};
std::vector<Sym> g_syms;
size_t g_all_bytes = 0;
struct Span {
    uint8_t* p;
    size_t n;
};
std::vector<Span> g_spans;    // the restored statics, merged
size_t g_span_bytes = 0;
std::vector<std::string> g_owners;   // the restored owners' names, for the digest partitions

bool token_match(const Sym& s, const std::string& tok) {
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

// The default restored set (K1's reading of the census): the game's
// globals, the SDK's and the CRT-for-the-game's, the port's SDK layer, audio, runtime (replay
// cursors) and main (the row counter); Aurora's ARAM allocator; the GBA backend's channels. Never the fiber registry, the irq
// containers (saved explicitly), observers (status, present log, pacer, debug, trace), this file.
const char* kDefaultRestore =
    "owner:game,owner:sdk,owner:msl,owner:port_sdk,owner:port_audio,owner:port_runtime,owner:port_main,owner:port_dm,"
    "obj:AR.cpp,obj:port__gba__backend.cpp";
const char* kAlwaysSkip = "obj:port__sdk__fiber.cpp,obj:port__sdk__irq.cpp,obj:port__status.cpp,obj:port__present_log.cpp,"
                          "obj:port__pacer.cpp,obj:port__options.cpp,owner:port_p6,owner:port_debug,owner:port_p5,owner:port_hud,"
                          "sym:s_ids@,sym:s_report@,sym:g_rb_blob@,sym:g_rb_saved@,"
                          // the GBA key queue (serialized: port_gba_keys_save) and the sim step's source
                          "sym:?g_keys@,sym:?g_key_next@,sym:?g_src";

bool load_ranges(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
    if (!f) return false;
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    char line[2048];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long rva = 0, size = 0;
        char owner[128] = {}, obj[768] = {}, name[1024] = {};
        if (std::sscanf(line, "%llx %llx %127s %767s %1023s", &rva, &size, owner, obj, name) < 4) continue;
        if (!size) continue;
        Sym s;
        s.p = base + rva;
        s.n = size_t(size);
        s.owner = owner, s.obj = obj, s.name = name;
        // the census and the carrier finder track every static but the presentation's pose buffers
        // and the debug layer's (11.6 MB of 14.8, never game state)
        if (s.owner == "port_p5" || s.owner == "port_debug") {
            s.off = SIZE_MAX;
        } else {
            s.off = g_all_bytes;
            g_all_bytes += s.n;
        }
        g_syms.push_back(std::move(s));
    }
    std::fclose(f);
    const std::vector<std::string> on = split(env("FFCC_RB_RESTORE") ? env("FFCC_RB_RESTORE") : kDefaultRestore);
    std::vector<std::string> off = split(kAlwaysSkip);
    for (auto& t : split(env("FFCC_RB_SKIP"))) off.push_back(t);
    for (Sym& s : g_syms) {
        bool r = false;
        for (auto& t : on) r = r || token_match(s, t);
        for (auto& t : off) r = r && !token_match(s, t);
        s.restore = r;
        if (r && std::find(g_owners.begin(), g_owners.end(), s.owner) == g_owners.end()) g_owners.push_back(s.owner);
    }
    // merged spans of the restored symbols (the table is in address order within a section)
    std::vector<std::pair<uint8_t*, size_t>> rs;
    for (Sym& s : g_syms)
        if (s.restore) rs.push_back({s.p, s.n});
    std::sort(rs.begin(), rs.end());
    for (auto& r : rs) {
        if (!g_spans.empty() && g_spans.back().p + g_spans.back().n >= r.first) {
            uint8_t* end = std::max(g_spans.back().p + g_spans.back().n, r.first + r.second);
            g_spans.back().n = size_t(end - g_spans.back().p);
        } else {
            g_spans.push_back({r.first, r.second});
        }
    }
    for (auto& s : g_spans) g_span_bytes += s.n;
    return true;
}

void copy_all_statics(std::vector<uint8_t>& out) {
    out.resize(g_all_bytes);
    for (const Sym& s : g_syms)
        if (s.off != SIZE_MAX) std::memcpy(out.data() + s.off, s.p, s.n);
}

// ---- ARAM ----------------------------------------------------------------------------------------
uint8_t* aram() { return static_cast<uint8_t*>(ARGetStorageAddress()); }
size_t aram_size() { return aram() ? size_t(ARGetSize()) : 0; }

// ---- the census (FFCC_RB_CENSUS=P) ---------------------------------------------------------------
struct Census {
    uint32_t period = 0;
    bool cost = false;
    uint64_t windows = 0, fields = 0, irq_pending_fields = 0, irq_pending_at_census = 0;
    std::vector<uint8_t> prev;   // all statics
    std::vector<uint64_t> mem1_pages, aram_pages;
    Stat mem1_dirty, aram_dirty, statics_dirty_bytes, statics_dirty_blocks, census_us, fibers, fiber_depth_max, fiber_bytes;
    uint64_t churn_windows = 0, last_churn = 0;
    Stat c_mem1, c_aram, c_statics, c_digest_mem1;
    std::vector<uint8_t> scratch;
    // write watch
    bool ww = false;
    Stat ww_pages, ww_us;
    std::vector<void*> ww_addrs;
} g_c;

uint32_t page_hashes(const uint8_t* p, size_t n, std::vector<uint64_t>& prev) {
    const size_t pages = n / kPage;
    uint32_t changed = 0;
    if (prev.size() != pages) {
        prev.assign(pages, 0);
        for (size_t i = 0; i < pages; ++i) prev[i] = hash64(p + i * kPage, kPage);
        return 0;
    }
    for (size_t i = 0; i < pages; ++i) {
        const uint64_t h = hash64(p + i * kPage, kPage);
        if (h != prev[i]) ++changed, prev[i] = h;
    }
    return changed;
}

void fiber_census() {
    const size_t n = port_fiber_count();
    g_c.fibers.add(double(n));
    if (!port_fiber_park_mode()) return;
    size_t deepest = 0, bytes = 0;
    for (size_t i = 0; i < n; ++i) {
        uint64_t* slot;
        uintptr_t top;
        int started;
        uint64_t id;
        if (!port_fiber_info(i, &slot, &top, &started, &id) || !started || !*slot) continue;
        const size_t d = size_t(top - *slot);
        deepest = std::max(deepest, d);
        bytes += d;
    }
    g_c.fiber_depth_max.add(double(deepest));
    g_c.fiber_bytes.add(double(bytes));
}

void census_field(uint32_t field) {
    ++g_c.fields;
    if (port_irq_rb_pending()) ++g_c.irq_pending_fields;
    if (g_c.ww) {
        ULONG_PTR count = g_c.ww_addrs.size();
        ULONG gran = 0;
        const double a = now_us();
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(kMem1), kMem1Size, g_c.ww_addrs.data(), &count,
                          &gran) == 0) {
            g_c.ww_us.add(now_us() - a);
            g_c.ww_pages.add(double(count));
        }
    }
    if (g_c.cost) {   // a full copy and a digest, every field
        if (g_c.scratch.size() < kMem1Size) g_c.scratch.resize(kMem1Size);
        double a = now_us();
        std::memcpy(g_c.scratch.data(), reinterpret_cast<void*>(kMem1), kMem1Size);
        double b = now_us();
        g_c.c_mem1.add(b - a);
        volatile uint64_t h = hash64(reinterpret_cast<void*>(kMem1), kMem1Size);
        (void)h;
        double c = now_us();
        g_c.c_digest_mem1.add(c - b);
        if (const size_t as = aram_size()) {
            if (g_c.scratch.size() < as) g_c.scratch.resize(as);
            a = now_us();
            std::memcpy(g_c.scratch.data(), aram(), as);
            g_c.c_aram.add(now_us() - a);
        }
        if (g_span_bytes) {
            if (g_c.scratch.size() < g_span_bytes) g_c.scratch.resize(g_span_bytes);
            a = now_us();
            size_t o = 0;
            for (auto& s : g_spans) std::memcpy(g_c.scratch.data() + o, s.p, s.n), o += s.n;
            g_c.c_statics.add(now_us() - a);
        }
    }
    if (!g_c.period || field % g_c.period) return;
    const double t0 = now_us();
    if (port_irq_rb_pending()) ++g_c.irq_pending_at_census;
    std::vector<uint8_t> cur;
    if (!g_syms.empty()) {
        copy_all_statics(cur);
        if (g_c.prev.size() == cur.size()) {
            double bytes = 0, blocks = 0;
            for (Sym& s : g_syms) {
                if (s.off == SIZE_MAX || !std::memcmp(cur.data() + s.off, g_c.prev.data() + s.off, s.n)) continue;
                ++s.changed, bytes += double(s.n);
                for (size_t o = 0; o < s.n; o += 64)   // the 64-byte blocks that changed (a delta's size)
                    if (std::memcmp(cur.data() + s.off + o, g_c.prev.data() + s.off + o, std::min<size_t>(64, s.n - o)))
                        blocks += double(std::min<size_t>(64, s.n - o));
            }
            g_c.statics_dirty_bytes.add(bytes);
            g_c.statics_dirty_blocks.add(blocks);
        }
        g_c.prev.swap(cur);
    }
    const uint32_t m = page_hashes(reinterpret_cast<const uint8_t*>(kMem1), kMem1Size, g_c.mem1_pages);
    const uint32_t r = aram() ? page_hashes(aram(), aram_size(), g_c.aram_pages) : 0;
    if (g_c.windows) {
        g_c.mem1_dirty.add(m);
        g_c.aram_dirty.add(r);
        if (port_fiber_churn() != g_c.last_churn) ++g_c.churn_windows;
    }
    g_c.last_churn = port_fiber_churn();
    fiber_census();
    ++g_c.windows;
    g_c.census_us.add(now_us() - t0);
}

// ---- the probe (FFCC_RB_PROBE=P:N[:mode]) ---------------------------------------------------------
enum class St { Idle, Excursion, Replay };
struct FiberSave {
    uint64_t id;
    int started;
    uint64_t* slot;
    uint64_t sp;
    uintptr_t top;
    std::vector<uint8_t> stack;
};
struct Snap {                // the probe's save point in the section table's ring (port/p6/state.h)
    uint32_t field = 0;
    void* resume = nullptr;   // the fiber that parked at that boundary: resumed by a restore
};
struct Digest {
    std::vector<uint64_t> parts;   // mem1 x24, aram, each restored owner, irq, fibers
};
struct Probe {
    uint32_t period = 0, depth = 0, from = 600;
    bool perturb_mode = false, on = false;
    long long rows_limit = -1;
    St st = St::Idle;
    uint32_t start = 0, step = 0, steps = 0;
    bool muted = false, perturb = false;
    Snap snap;
    Digest saved;
    Digest exc[kMaxDepth + 1];
    std::vector<uint8_t> exc_statics[kMaxDepth + 1];
    std::vector<uint64_t> exc_pages[kMaxDepth + 1];
    // counters
    uint64_t saves = 0, restores = 0, skipped_pending = 0, refused = 0, extended = 0, symmetry_bad = 0, compared = 0,
             mismatched = 0, irq_dropped = 0, aram_unsaved = 0, gba_restore_fail = 0, gba_unsavable = 0,
             inflight = 0;   // replayed fields not compared: a host read in flight in either pass
    Stat gba_save_us, gba_restore_us;
    std::map<std::string, uint64_t> part_mismatch;
    std::map<uint32_t, uint64_t> page_mismatch;   // MEM1 page -> mismatched fields
    std::string first_mismatch;
    Stat save_us, restore_us, digest_us, field_live, field_exc, field_replay, snap_bytes;
    double t_field_end = 0;
    St st_prev = St::Idle;
} g_p;

std::vector<std::string> part_names() { return ffcc::state::part_names(); }

// the section table's partitioned digest (port/p6/state.h)
void digest_now(Digest& d) {
    const double a = now_us();
    ffcc::state::Digest s;
    ffcc::state::digest(s);
    d.parts = std::move(s.parts);
    g_p.digest_us.add(now_us() - a);
}

void mem1_pages(std::vector<uint64_t>& out) {
    out.resize(kMem1Size / kPage);
    for (size_t i = 0; i < out.size(); ++i) out[i] = hash64(reinterpret_cast<uint8_t*>(kMem1) + i * kPage, kPage);
}

// On the sim driver, every game fiber parked: the section table's snapshot (port/p6/state.h)
bool do_save(uint32_t field) {
    const double a = now_us();
    std::string why;
    if (!ffcc::state::save(field, &why)) {
        ffcc::status::count("rb_probe_save_refused", why.c_str());
        return false;
    }
    g_p.snap.field = field;
    g_p.save_us.add(now_us() - a);
    return true;
}

// FFCC_RB_SKIP_SECTION=NAME: the planted control, that section left out of every restore
bool do_restore() {
    const double a = now_us();
    std::string why;
    void* resume = nullptr;
    if (!ffcc::state::restore(g_p.snap.field, &resume, env("FFCC_RB_SKIP_SECTION"), &why)) {
        ffcc::status::count("rb_probe_restore_refused", why.c_str());
        return false;
    }
    g_p.snap.resume = resume;
    g_p.restore_us.add(now_us() - a);
    return true;
}

void note_mismatch(uint32_t field, const Digest& want, const Digest& got) {
    ++g_p.mismatched;
    const auto names = part_names();
    std::string parts;
    for (size_t i = 0; i < want.parts.size() && i < got.parts.size(); ++i)
        if (want.parts[i] != got.parts[i]) {
            g_p.part_mismatch[names[i]]++;
            parts += names[i] + " ";
        }
    // the statics that differ: carriers when not restored, or state the replay ran differently
    std::vector<uint8_t> cur;
    copy_all_statics(cur);
    const auto& ex = g_p.exc_statics[g_p.step];
    std::string syms;
    int listed = 0;
    if (ex.size() == cur.size())
        for (int pass = 0; pass < 2; ++pass)   // the restored ones (state) first, then the rest (carriers)
            for (Sym& s : g_syms)
                if (s.off != SIZE_MAX && s.restore == (pass == 0) && std::memcmp(cur.data() + s.off, ex.data() + s.off, s.n)) {
                    ++s.carrier;
                    if (listed++ < 12) syms += s.owner + ":" + s.name + (s.restore ? "(r) " : " ");
                    // FFCC_RB_DIFF_LOG=1: a restored symbol's differing bytes (offset: excursion -> replay)
                    if (pass == 0 && g_p.first_mismatch.empty() && env("FFCC_RB_DIFF_LOG")) {
                        int k = 0;
                        for (size_t o = 0; o < s.n && k < 24; ++o)
                            if (cur[s.off + o] != ex[s.off + o]) {
                                const size_t a8 = o & ~size_t(7);
                                uint64_t qe = 0, qc = 0;
                                if (a8 + 8 <= s.n) std::memcpy(&qe, ex.data() + s.off + a8, 8), std::memcpy(&qc, cur.data() + s.off + a8, 8);
                                std::fprintf(stderr, "[p6] diff field %u %s +0x%zx: %02x -> %02x (qword +0x%zx: %016llx -> %016llx)\n",
                                             field, s.name.c_str(), o, ex[s.off + o], cur[s.off + o], a8,
                                             (unsigned long long)qe, (unsigned long long)qc);
                                ++k;
                            }
                    }
                }
    std::vector<uint64_t> pg;
    mem1_pages(pg);
    std::string pages;
    int np = 0;
    const auto& ep = g_p.exc_pages[g_p.step];
    if (ep.size() == pg.size())
        for (size_t i = 0; i < pg.size(); ++i)
            if (pg[i] != ep[i]) {
                g_p.page_mismatch[uint32_t(kMem1 + i * kPage)]++;
                if (np++ < 8) {
                    char b[16];
                    std::snprintf(b, sizeof b, "%08zx ", size_t(kMem1) + i * kPage);
                    pages += b;
                }
            }
    if (g_p.first_mismatch.empty()) {
        char head[160];
        std::snprintf(head, sizeof head, "field %u (start %u + %u), row %lld: ", field, g_p.start, g_p.step,
                      ffcc::runtime::current_row());
        g_p.first_mismatch = std::string(head) + "parts [" + parts + "] mem1 pages " + std::to_string(np) + " [" + pages +
                             "] statics [" + syms + "]";
    }
}

void probe_field(uint32_t field) {
    const double t_in = now_us();
    if (g_p.t_field_end > 0) {
        const double t = t_in - g_p.t_field_end;
        (g_p.st_prev == St::Excursion ? g_p.field_exc : g_p.st_prev == St::Replay ? g_p.field_replay : g_p.field_live).add(t);
    }
    switch (g_p.st) {
    case St::Idle: {
        if (field < g_p.from || field % g_p.period) break;
        if (g_p.rows_limit >= 0 && ffcc::runtime::current_row() + long(g_p.depth) + 24 >= g_p.rows_limit) break;
        // a snapshot holds the owed completions; FFCC_RB_OWED=0 (the old rule) skips such a field
        if (!ffcc::state::owed_snapshots() && port_irq_rb_pending()) {
            ++g_p.skipped_pending;
            break;
        }
        if (!aram()) ++g_p.aram_unsaved;
        if (!do_save(field)) {   // a completion owed, a GBA client not at a snapshot point: no probe here
            ++g_p.gba_unsavable;
            break;
        }
        ++g_p.saves;
        g_p.start = field;
        g_p.step = 0;
        digest_now(g_p.saved);
        copy_all_statics(g_p.exc_statics[0]);
        mem1_pages(g_p.exc_pages[0]);
        g_p.st = St::Excursion;
        // "same": the excursion is the run's own path (its rows written; a refused restore loses
        // nothing); "perturb": a path the run never takes (muted)
        g_p.muted = g_p.perturb_mode;
        g_p.perturb = g_p.perturb_mode;
        if (g_p.perturb_mode && port_gba_ports()) port_gba_rb_perturb_keys();
        break;
    }
    case St::Excursion: {
        ++g_p.step;
        if (!g_p.perturb_mode) {
            // FFCC_RB_OWED=0: with a host read in flight the bytes it writes land at host time, not
            // comparable: staged reads, the worker drained at the digest: comparable at any field
            if (!ffcc::state::owed_snapshots() && port_irq_rb_pending()) {
                g_p.exc[g_p.step].parts.clear();
            } else {
                digest_now(g_p.exc[g_p.step]);
                copy_all_statics(g_p.exc_statics[g_p.step]);
                mem1_pages(g_p.exc_pages[g_p.step]);
            }
        }
        if (g_p.step < g_p.depth) break;
        // FFCC_RB_OWED=0: a completion still owed: the excursion goes on (up to 16 fields more) until
        // none is: the restore re-arms the slot's, whatever is owed now
        if (!ffcc::state::owed_snapshots() && port_irq_rb_pending() &&
            g_p.step < std::min<uint32_t>(g_p.depth + 16, kMaxDepth)) {
            ++g_p.extended;
            break;
        }
        g_p.steps = g_p.step;
        g_p.st_prev = St::Excursion;
        g_p.t_field_end = 0;
        if (do_restore()) {   // back at the save point: the replay (same: muted, its rows written once)
            ffcc::sim::set_resume(g_p.snap.resume);
            ++g_p.restores;
            Digest d;
            digest_now(d);
            if (d.parts != g_p.saved.parts) {
                ++g_p.symmetry_bad;
                note_mismatch(field, g_p.saved, d);
            }
            g_p.st = St::Replay;
            g_p.step = 0;
            g_p.muted = !g_p.perturb_mode;
            g_p.perturb = false;
            break;
        }
        ++g_p.refused;
        g_p.st = St::Idle;
        if (g_p.perturb_mode) ffcc::status::set("rb_probe_trace_gap", 1LL);   // the perturbed rows stand
        g_p.muted = false;
        g_p.perturb = false;
        break;
    }
    case St::Replay: {
        ++g_p.step;
        if (!g_p.perturb_mode) {
            if ((!ffcc::state::owed_snapshots() && port_irq_rb_pending()) || g_p.exc[g_p.step].parts.empty()) {
                ++g_p.inflight;
            } else {
                Digest d;
                digest_now(d);
                ++g_p.compared;
                if (d.parts != g_p.exc[g_p.step].parts) note_mismatch(field, g_p.exc[g_p.step], d);
            }
        }
        if (g_p.step >= g_p.steps) {
            g_p.st = St::Idle;
            g_p.muted = false;
        }
        break;
    }
    }
    g_p.st_prev = g_p.st;
    ffcc::sim::set_caller(g_p.st == St::Idle ? "offline" : "probe");
    g_p.t_field_end = now_us();
}

}  // namespace

namespace ffcc::rb {

void init() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_us = 1e6 / double(f.QuadPart);
    if (const char* r = env("FFCC_RB_RANGES")) {
        if (!load_ranges(r)) ffcc::status::set("rb_error", "FFCC_RB_RANGES unreadable");
    }
    if (const char* c = env("FFCC_RB_CENSUS")) g_c.period = uint32_t(std::atoi(c));
    g_c.cost = env("FFCC_RB_CENSUS_COST") && !std::strcmp(env("FFCC_RB_CENSUS_COST"), "1");
    if (const char* ww = env("FFCC_RB_WRITE_WATCH"); ww && !std::strcmp(ww, "1")) {
        g_c.ww = true;
        g_c.ww_addrs.resize(kMem1Size / kPage);
    }
    if (const char* p = env("FFCC_RB_PROBE")) {
        unsigned per = 0, dep = 0;
        char mode[16] = "same";
        if (std::sscanf(p, "%u:%u:%15s", &per, &dep, mode) >= 2 && dep >= 1 && dep <= kMaxDepth && per > dep) {
            g_p.on = true;
            g_p.period = per;
            g_p.depth = dep;
            g_p.perturb_mode = !std::strcmp(mode, "perturb");
            if (const char* fr = env("FFCC_RB_FROM")) g_p.from = uint32_t(std::atoi(fr));
            if (const char* rl = env("FFCC_ROWS")) g_p.rows_limit = std::atoll(rl);
            ffcc::sim::force_on();   // the probe runs on the sim step's driver
        } else {
            ffcc::status::set("rb_error", "FFCC_RB_PROBE is P:N[:same|perturb] with 1 <= N <= 64 < P");
        }
    }
    // Aurora patch 0022: the DVD layer's per-open host object, whose pointer the game's DVDFileInfo
    // holds in MEM1, made stable (one per disc file, never freed), so a restored MEM1 never holds a
    // freed one; on with the probe unless FFCC_RB_STABLE_DVD=0 (the control: DVDClose's double free)
    const char* sd = env("FFCC_RB_STABLE_DVD");
    if (g_p.on && !(sd && !std::strcmp(sd, "0"))) aurora_dvd_set_stable_handles(true);
    ffcc::status::set("rb_stable_dvd", (g_p.on && !(sd && !std::strcmp(sd, "0"))) ? 1LL : 0LL);
    const bool park = g_p.on || (env("FFCC_RB_PARK") && !std::strcmp(env("FFCC_RB_PARK"), "1"));
    if (park) port_fiber_set_park_mode(1);
    if (g_c.period || g_c.cost || g_c.ww) {   // the census: on the game fiber at the boundary
        if (ffcc::sim::on()) ffcc::sim::set_pre_hook(&census_field);
        else port_rb_set_field_hook(&census_field);
    }
    if (g_p.on) ffcc::sim::set_tick_hook(&probe_field);   // the probe: on the driver
    ffcc::status::set("rb_on", (g_p.on || g_c.period || g_c.cost || g_c.ww) ? 1LL : 0LL);
}

bool muted() { return g_p.muted; }
int perturb() { return g_p.perturb ? 1 : 0; }

void finish() {
    ffcc::state::finish(nullptr);   // its status counters
    if (!(g_p.on || g_c.period || g_c.cost || g_c.ww || ffcc::state::enabled())) return;
    ffcc::status::set("rb_probe_saves", (long long)g_p.saves);
    ffcc::status::set("rb_probe_restores", (long long)g_p.restores);
    ffcc::status::set("rb_probe_mismatched", (long long)g_p.mismatched);
    ffcc::status::set("rb_probe_symmetry_bad", (long long)g_p.symmetry_bad);
    ffcc::status::set("rb_probe_refused", (long long)g_p.refused);
    const char* path = env("FFCC_RB_REPORT");
    if (!path) return;
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "{\n\"statics\": {\"symbols\": %zu, \"bytes\": %zu, \"restored_bytes\": %zu, \"restored_spans\": %zu},\n",
                 g_syms.size(), g_all_bytes, g_span_bytes, g_spans.size());
    std::fprintf(f, "\"restored_owners\": [");
    for (size_t i = 0; i < g_owners.size(); ++i) std::fprintf(f, "%s\"%s\"", i ? ", " : "", g_owners[i].c_str());
    std::fprintf(f, "],\n\"aram_bytes\": %zu,\n", aram_size());
    ffcc::state::finish(f);   // the section table's counters and costs ("state")
    // census
    std::fprintf(f, "\"census\": {\"period\": %u, \"windows\": %llu, \"fields\": %llu, \"irq_pending_fields\": %llu, "
                    "\"irq_pending_at_census\": %llu, \"churn_windows\": %llu, \"churn_total\": %llu,\n",
                 g_c.period, (unsigned long long)g_c.windows, (unsigned long long)g_c.fields,
                 (unsigned long long)g_c.irq_pending_fields, (unsigned long long)g_c.irq_pending_at_census,
                 (unsigned long long)g_c.churn_windows, (unsigned long long)port_fiber_churn());
    put_stat(f, "mem1_pages", g_c.mem1_dirty);
    put_stat(f, "aram_pages", g_c.aram_dirty);
    put_stat(f, "statics_changed_bytes", g_c.statics_dirty_bytes);
    put_stat(f, "statics_changed_block_bytes", g_c.statics_dirty_blocks);
    put_stat(f, "fibers", g_c.fibers);
    put_stat(f, "fiber_depth_max", g_c.fiber_depth_max);
    put_stat(f, "fiber_bytes", g_c.fiber_bytes);
    put_stat(f, "census_us", g_c.census_us);
    put_stat(f, "copy_mem1_us", g_c.c_mem1);
    put_stat(f, "digest_mem1_us", g_c.c_digest_mem1);
    put_stat(f, "copy_aram_us", g_c.c_aram);
    put_stat(f, "copy_statics_us", g_c.c_statics);
    put_stat(f, "write_watch_pages", g_c.ww_pages);
    put_stat(f, "write_watch_us", g_c.ww_us);
    std::fprintf(f, "\"changed\": [\n");
    bool first = true;
    for (const Sym& s : g_syms)
        if (s.changed) {
            std::fprintf(f, "%s[\"%s\", \"%s\", \"%s\", %zu, %llu, %d]", first ? "" : ",\n", s.owner.c_str(), s.obj.c_str(),
                         s.name.c_str(), s.n, (unsigned long long)s.changed, s.restore ? 1 : 0);
            first = false;
        }
    std::fprintf(f, "\n]},\n");
    // probe
    std::fprintf(f, "\"probe\": {\"on\": %d, \"period\": %u, \"depth\": %u, \"mode\": \"%s\", \"saves\": %llu, \"restores\": %llu, "
                    "\"skipped_pending\": %llu, \"refused\": %llu, \"extended\": %llu, \"symmetry_bad\": %llu, \"compared\": %llu, "
                    "\"mismatched\": %llu, \"irq_dropped\": %llu, \"aram_unsaved\": %llu,\n",
                 g_p.on ? 1 : 0, g_p.period, g_p.depth, g_p.perturb_mode ? "perturb" : "same", (unsigned long long)g_p.saves,
                 (unsigned long long)g_p.restores, (unsigned long long)g_p.skipped_pending,
                 (unsigned long long)g_p.refused, (unsigned long long)g_p.extended, (unsigned long long)g_p.symmetry_bad,
                 (unsigned long long)g_p.compared, (unsigned long long)g_p.mismatched, (unsigned long long)g_p.irq_dropped,
                 (unsigned long long)g_p.aram_unsaved);
    std::fprintf(f, "\"inflight_not_compared\": %llu,\n", (unsigned long long)g_p.inflight);
    std::string fm;
    for (char ch : g_p.first_mismatch) fm += (ch == '"' || ch == '\\') ? '_' : ch;
    std::fprintf(f, "\"first_mismatch\": \"%s\",\n\"part_mismatch\": {", fm.c_str());
    first = true;
    for (auto& kv : g_p.part_mismatch) {
        std::fprintf(f, "%s\"%s\": %llu", first ? "" : ", ", kv.first.c_str(), (unsigned long long)kv.second);
        first = false;
    }
    std::fprintf(f, "},\n\"page_mismatch\": {");
    first = true;
    for (auto& kv : g_p.page_mismatch) {
        std::fprintf(f, "%s\"%08x\": %llu", first ? "" : ", ", kv.first, (unsigned long long)kv.second);
        first = false;
    }
    std::fprintf(f, "},\n");
    put_stat(f, "save_us", g_p.save_us);
    put_stat(f, "restore_us", g_p.restore_us);
    put_stat(f, "gba_save_us", g_p.gba_save_us);
    put_stat(f, "gba_restore_us", g_p.gba_restore_us);
    std::fprintf(f, "\"gba_restore_fail\": %llu, \"gba_unsavable\": %llu,\n", (unsigned long long)g_p.gba_restore_fail,
                 (unsigned long long)g_p.gba_unsavable);
    put_stat(f, "digest_us", g_p.digest_us);
    put_stat(f, "snap_bytes", g_p.snap_bytes);
    put_stat(f, "field_live_us", g_p.field_live);
    put_stat(f, "field_excursion_us", g_p.field_exc);
    put_stat(f, "field_replay_us", g_p.field_replay);
    std::fprintf(f, "\"carriers\": [\n");
    first = true;
    for (const Sym& s : g_syms)
        if (s.carrier) {
            std::fprintf(f, "%s[\"%s\", \"%s\", \"%s\", %zu, %llu, %d]", first ? "" : ",\n", s.owner.c_str(), s.obj.c_str(),
                         s.name.c_str(), s.n, (unsigned long long)s.carrier, s.restore ? 1 : 0);
            first = false;
        }
    std::fprintf(f, "\n]}\n}\n");
    std::fclose(f);
}

}  // namespace ffcc::rb

extern "C" int port_rb_muted(void) { return (ffcc::rb::muted() || ffcc::sim::quiet()) ? 1 : 0; }
extern "C" int port_rb_perturb(void) { return ffcc::rb::perturb(); }
