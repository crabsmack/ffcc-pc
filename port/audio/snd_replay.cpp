// port/audio/snd_replay.cpp: the sound driver at the oracle's AX ticks (snd_replay.h has the design).
#include "snd_replay.h"

#include <dolphin/os.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../runtime/runtime.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "audio.h"

extern "C" int port_diag_row(long long* row);            // port/runtime/runtime.cpp (FFCC_DIAG_LOG)
extern "C" void port_diag_printf(const char* fmt, ...);

namespace {

struct Tick {
    int32_t frame;   // the game frame the oracle's AX callback fell in (-1: before the first row hook)
    int32_t cnt;     // CRedSound calls that frame had made before it
    int32_t ring;    // the command ring's write index then (-1: unknown)
    int32_t master;  // m_RedMasterTime then
    int64_t time;    // when, in the 40.5 MHz timebase since boot (the port's virtual time)
};
static_assert(sizeof(Tick) == 24, "the file's tick record");

// An AX frame is 202,320 ticks (ai.cpp); the oracle's callback runs a little after its AI interrupt (the DSP's
// frame), so an oracle tick is the port's callback within half a frame of it
constexpr int64_t kHalfFrame = 202320 / 2;

bool g_loaded = false;
bool g_on = false;
std::vector<Tick> g_ticks;
std::vector<uint32_t> g_frame_first;   // per frame f + 1: its first call in g_calls
std::vector<uint32_t> g_frame_n;       //                  and how many
std::vector<uint8_t> g_calls;          // the CRedSound methods called (PortSndFn), frame by frame

long long g_row = -2;    // the port's frame of the last call
int g_cnt = 0;           // CRedSound calls made in it
int g_last_fn = -1;      // the last call's method in it
long long g_axn = 0;     // the port's AX callbacks so far
int g_cur_ring = -1;     // the oracle's write index for the tick _ExecuteCommand is applying
bool g_have_off = false; // the port's m_RedMasterTime less the oracle's at the first matched tick
int g_master_off = 0;    // (the port's AI DMA may start some frames before the oracle's: its boot takes no time)

struct Counters {
    long long calls = 0, fired = 0, early = 0, nofire = 0, fn_mismatch = 0, calls_beyond = 0;
    long long ticks = 0, matched = 0, unmatched = 0, master_mismatch = 0, tick_lagging = 0, tick_ahead = 0;
    long long exec_held = 0, exec_window_miss = 0;
} g_n;
std::string g_first_mismatch, g_first_master, g_first_lag, g_first_ahead, g_first_miss;

// the first few of a kind, for the status ("WHAT: row R a vs b; ...")
void note(std::string& slot, const char* what, long long row, long long a, long long b) {
    if (std::count(slot.begin(), slot.end(), ';') >= 5) return;
    char s[112];
    if (slot.empty()) std::snprintf(s, sizeof s, "%s: row %lld %lld vs %lld;", what, row, a, b);
    else std::snprintf(s, sizeof s, " row %lld %lld vs %lld;", row, a, b);
    slot += s;
}

bool read_all(std::FILE* f, void* p, size_t n) { return n == 0 || std::fread(p, 1, n, f) == n; }

// FFCC_SND_REPLAY: tools/corpus/snd_log.py's file. Little-endian: char magic[8] "FFCSNDR1", u32 version 1,
// u32 ticks, u32 frames (the first is frame -1), u32 calls, u32 0, u32 0; then per tick i32 frame, cnt, ring,
// master, i64 time; per frame u32 first call, u32 calls; per call u8 the method.
void load() {
    if (g_loaded) return;
    g_loaded = true;
    const char* path = std::getenv("FFCC_SND_REPLAY");
    if (!path || !*path) return;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        ffcc::status::set("snd_replay_error", "cannot open FFCC_SND_REPLAY");
        return;
    }
    char magic[8];
    uint32_t h[6];
    bool ok = read_all(f, magic, 8) && std::memcmp(magic, "FFCSNDR1", 8) == 0 && read_all(f, h, sizeof h) && h[0] == 1;
    if (ok) {
        g_ticks.resize(h[1]);
        g_frame_first.resize(h[2]);
        g_frame_n.resize(h[2]);
        g_calls.resize(h[3]);
        ok = read_all(f, g_ticks.data(), g_ticks.size() * sizeof(Tick));
        for (size_t i = 0; ok && i < g_frame_first.size(); ++i) {
            uint32_t fr[2];
            ok = read_all(f, fr, sizeof fr);
            g_frame_first[i] = fr[0];
            g_frame_n[i] = fr[1];
        }
        ok = ok && read_all(f, g_calls.data(), g_calls.size());
    }
    std::fclose(f);
    if (!ok) {
        g_ticks.clear();
        ffcc::status::set("snd_replay_error", "FFCC_SND_REPLAY: not a version 1 FFCSNDR1 file");
        return;
    }
    g_on = true;
    ffcc::status::set("snd_replay_ticks_in_file", (long long)g_ticks.size());
}

// the oracle's tick at (within half an AX frame of) virtual time t, else null
const Tick* tick_at(int64_t t) {
    static size_t hint = 0;
    if (g_ticks.empty()) return nullptr;
    if (hint >= g_ticks.size() || g_ticks[hint].time > t + kHalfFrame) {
        const auto it = std::lower_bound(g_ticks.begin(), g_ticks.end(), t - kHalfFrame,
                                         [](const Tick& a, int64_t v) { return a.time < v; });
        hint = size_t(it - g_ticks.begin());
    }
    while (hint < g_ticks.size() && g_ticks[hint].time < t - kHalfFrame) ++hint;
    if (hint < g_ticks.size() && g_ticks[hint].time <= t + kHalfFrame) return &g_ticks[hint];
    return nullptr;
}

// (frame, calls made) with a frame's end the next frame's start: (f, all of f's calls) -> (f + 1, 0)
void norm(long long& frame, int& cnt) {
    for (;;) {
        const long long fi = frame + 1;
        if (!(fi >= 0 && size_t(fi) < g_frame_n.size() && uint32_t(cnt) >= g_frame_n[size_t(fi)])) return;
        frame += 1;
        cnt = 0;
    }
}

// the oracle's tick t came before the port's call `cnt` of frame `row`
bool before(const Tick& t, long long row, int cnt) { return t.frame < row || (t.frame == row && t.cnt <= cnt); }

bool interrupts_enabled() {
    const BOOL e = OSDisableInterrupts();
    OSRestoreInterrupts(e);
    return e != FALSE;
}

}  // namespace

extern "C" {

void port_snd_sync(int fn) {
    load();
    const long long row = ffcc::runtime::current_row();
    if (row != g_row) {
        g_row = row;
        g_cnt = 0;
        g_last_fn = -1;
    }
    // the polls: CSound::WaitASync spins on ReportStandby until the driver's standby work is done, and
    // CMemory::IsCopyCompleted's callers on DMACheck until an ARAM copy is (memory.cpp): how many times depends
    // on how long that takes on each machine, so a run of them is one call on both sides (tools/corpus/snd_log.py
    // collapses the oracle's the same way)
    const bool repeat = (fn == PORT_SND_ReportStandby || fn == PORT_SND_DMACheck) && g_last_fn == fn;
    g_last_fn = fn;
    if (repeat) return;
    {
        long long drow;   // FFCC_DIAG_LOG's rows: each counted call (a discovery aid)
        if (port_diag_row(&drow)) port_diag_printf("[snd] %lld call %d fn %d t=%lld\n", drow, g_cnt, fn, (long long)port_vtime_since_boot());
    }
    if (!g_on) {
        ++g_cnt;
        return;
    }
    ++g_n.calls;
    const long long fi = row + 1;
    if (fi >= 0 && size_t(fi) < g_frame_n.size() && uint32_t(g_cnt) < g_frame_n[size_t(fi)]) {
        const int want = g_calls[g_frame_first[size_t(fi)] + uint32_t(g_cnt)];
        if (want != fn) {
            ++g_n.fn_mismatch;
            note(g_first_mismatch, "method (port, oracle)", row, fn, want);
        }
    } else {
        ++g_n.calls_beyond;
    }
    // the oracle's AX ticks before this call: the port's next AI interrupt each. Inside this field, time moves to
    // it; past the field's end the interrupt is delivered early instead (a field boundary mid-frame would end
    // Aurora's frame under the game's half-built one, port_gba_calc_hook): the oracle's frame ran into its second
    // field (its CPU time), the port's runs at its first field's start
    if (!port_in_interrupt() && interrupts_enabled()) {
        // (as many as the oracle had: a load frame's standby spin held its game for seconds of AX ticks)
        for (int guard = 0; guard < (1 << 20); ++guard) {
            const int64_t t = port_ai_next_interrupt();
            if (t < 0) break;
            const Tick* o = tick_at(t);
            if (!o || !before(*o, row, g_cnt)) break;
            const long long n0 = g_axn;
            if (t >= port_vtime_next_field()) {
                if (!port_ai_deliver_next()) break;
                ++g_n.early;
            } else {
                const int64_t now = port_vtime_since_boot();
                port_vtime_advance(t > now ? t - now : 0);
            }
            if (g_axn == n0) {
                ++g_n.nofire;
                break;
            }
            ++g_n.fired;
        }
    }
    ++g_cnt;
}

void port_snd_ax(int master) {
    load();
    ++g_axn;
    if (!g_on) return;
    ++g_n.ticks;
    const Tick* t = tick_at(port_ai_callback_time());   // its slot on the AI's grid, also when delivered early
    if (!t) {
        ++g_n.unmatched;
        g_cur_ring = -1;
        return;
    }
    ++g_n.matched;
    if (!g_have_off) {
        g_have_off = true;
        g_master_off = master - t->master;
        ffcc::status::set("snd_replay_master_offset", (long long)g_master_off);
    } else if (master - t->master != g_master_off) {
        // a callback lost or gained against the oracle's since the last change: until the game's first sound call in
        // a frame the port's AI starts and kicks off the oracle's (its boot takes no time; measured: three steps in
        // every TAS slice's first frames), and the driver's restart (a soft reset, a new game) zeroes both: counted
        // from the first call in a game frame, outside a restart
        if (g_row >= 0 && master != 0 && t->master != 0) {
            ++g_n.master_mismatch;
            note(g_first_master, "master time less the oracle's (now, before)", g_row, master - t->master, g_master_off);
        }
        g_master_off = master - t->master;
    }
    // where the port's game stands at this tick against where the oracle's stood
    long long row = ffcc::runtime::current_row();
    int cnt = row == g_row ? g_cnt : 0;
    long long of = t->frame;
    int oc = t->cnt;
    norm(row, cnt);
    norm(of, oc);
    if (row < of || (row == of && cnt < oc)) {
        ++g_n.tick_lagging;   // the oracle's game had made calls the port's has not yet
        note(g_first_lag, "tick before the oracle's calls (port frame, oracle frame)", row, row, of);
    } else if (row > of || cnt > oc) {
        ++g_n.tick_ahead;     // the port made calls the oracle made after this tick (the exec limit holds them)
        note(g_first_ahead, "tick after more calls than the oracle's (port frame, oracle frame)", row, row, of);
    }
    g_cur_ring = t->ring;
}

int port_snd_exec_stop(int old_idx, int now_idx, int ring) {
    if (!g_on || g_cur_ring < 0 || ring <= 0) return now_idx;
    const int w = g_cur_ring % ring;
    const int span = ((now_idx - old_idx) % ring + ring) % ring;
    const int at = ((w - old_idx) % ring + ring) % ring;
    if (at <= span) {
        if (w != now_idx) ++g_n.exec_held;
        return w;
    }
    ++g_n.exec_window_miss;
    note(g_first_miss, "oracle's write index outside the port's queue (oracle, port write)", g_row, w, now_idx);
    return now_idx;
}

void port_snd_finish(void) {
    if (!g_on) return;
    namespace st = ffcc::status;
    st::set("snd_replay_calls", g_n.calls);
    st::set("snd_replay_ticks", g_n.ticks);
    st::set("snd_replay_matched", g_n.matched);
    st::set("snd_replay_unmatched", g_n.unmatched);
    st::set("snd_replay_fired", g_n.fired);
    st::set("snd_replay_early", g_n.early);
    st::set("snd_replay_nofire", g_n.nofire);
    st::set("snd_replay_fn_mismatch", g_n.fn_mismatch);
    st::set("snd_replay_calls_beyond", g_n.calls_beyond);
    st::set("snd_replay_master_mismatch", g_n.master_mismatch);
    st::set("snd_replay_tick_lagging", g_n.tick_lagging);
    st::set("snd_replay_tick_ahead", g_n.tick_ahead);
    st::set("snd_replay_exec_held", g_n.exec_held);
    st::set("snd_replay_exec_window_miss", g_n.exec_window_miss);
    if (!g_first_mismatch.empty()) st::set("snd_replay_first_fn_mismatch", g_first_mismatch.c_str());
    if (!g_first_master.empty()) st::set("snd_replay_first_master_mismatch", g_first_master.c_str());
    if (!g_first_lag.empty()) st::set("snd_replay_first_lagging", g_first_lag.c_str());
    if (!g_first_ahead.empty()) st::set("snd_replay_first_ahead", g_first_ahead.c_str());
    if (!g_first_miss.empty()) st::set("snd_replay_first_window_miss", g_first_miss.c_str());
}

}  // extern "C"
