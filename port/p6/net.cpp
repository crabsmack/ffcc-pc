// port/p6/net.cpp: the netplay facade (port/p6/net.h has the design and the switches).
//
// Shape (X-Men 2's runner/netplay/): seats and the per-seat 14-bit row, recomp-net's session on a
// LAN / LAN hub transport (loopback unattended), and either recomp-net's delay-sync admission (lockstep,
// R7) or its rollback episode driver (rb_driver.h) in INCREMENTAL shape: every tick, live or replayed,
// runs through port_sim_step on the sim driver fiber, with every game fiber parked between ticks;
// snapshots are the section table's (port/p6/state.h), keyed by tick in rbengine's ring; digests are
// the section table's partitions, folded into recomp-net's three wire partitions (mem1, sim, gba) and
// logged in full per confirmed tick so a desync is named by its section.
#define _CRT_SECURE_NO_WARNINGS
#include "net.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <chrono>
#include <thread>

#include "recomp_net/rb_driver.h"
#include "recomp_net/sched.h"
#include "recomp_net/session.h"
#include "recomp_net/transport.h"
#include "retcomm_rbengine/mono_ms.h"
#include "retcomm_rbengine/snap_ring.h"

#include <aurora/card.h>

#include "../achievements/ach_port.h"
#include "../achievements/host_sdl.h"
#include "../debug/debug.h"
#include "../options.h"
#include "../pacer.h"
#include "../phone.h"
#include "../p7/mods.h"
#include "../runtime/cmd_request.h"
#include "../runtime/gba_pads.h"
#include "../runtime/runtime.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "loopguard.h"
#include "saves.h"
#include "sim.h"
#include "state.h"

namespace port_sdk {
[[noreturn]] void die(int code, const char* fmt, ...);   // port/sdk/internal.h
}

namespace {

constexpr int kMaxSeats = RNET_RB_MAX_SLOTS;          // 8 (N seats, 4 tested)
constexpr uint16_t kRowMask = 0xFFFF;                 // keys 0-9, command request + 1 in 10-13, Mog 14-15
constexpr uint16_t kKeyMask = 0x03FF;
// port/p7/mog.h: bit 14 "Mog: take or give the chalice" (a tap), bit 15 "Mog: hurry" (held); they
// travel with the seat's keys (port_gba_set_keys hands them to Mog, never to the GBA). Never set with
// mog_multiplayer off, which the session seals (a controls-class option)
constexpr uint16_t kSeatKeys = kKeyMask | 0xC000;
constexpr int64_t kFieldTicks = 675675;               // a VI field in virtual ticks (port/sdk/vi.cpp)
constexpr int kExitNet = 74;                          // the process's exit code when the session fails

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}
int env_int(const char* n, int def) {
    const char* v = env(n);
    return v ? std::atoi(v) : def;
}
bool env_on(const char* n) {
    const char* v = env(n);
    return v && std::strcmp(v, "0") != 0;
}
// How long a seat waits for the others before giving up: forever unless FFCC_NET_WAIT_S > 0
// (friends start their games minutes apart)
bool waited_too_long(uint32_t since) {
    // wall: 0 = no bound (the product); tests set their own (netwait_tests, a seat alone exits 74)
    static const int limit_s = env_int("FFCC_NET_WAIT_S", 0);
    return limit_s > 0 && rbe_mono_ms() - since > uint32_t(limit_s) * 1000u;
}

// --- configuration ------------------------------------------------------------------------------
struct Config {
    bool on = false, rollback = true, hub = false;
    bool spectator = false;          // recomp-net's observer, seat == seats (FFCC_NET_SPECTATOR=1)
    int seat = 0, seats = 2, delay = 2, prediction = 6;
    int spectators = 0;              // FFCC_NET_SPECTATORS, the host waits for them before tick 0
    uint32_t session_id = 1;
    std::string bind = "127.0.0.1:0", peer;
    std::string keys = "none";       // replay | live | none
    uint32_t test_period = 0, test_hold = 0;
    uint16_t test_mask = 0;
    int timeline_every = 1, linger_ms = 1500;
    long long plant_tick = -1;
    long long quiesce_at = -1;
    // from the coordinated stop's approach on, a tick runs only on every seat's real row
    // (hold_for_stop); FFCC_NET_STOP_HOLD=0 is the control (the driver invents rows through the drain, as before)
    bool stop_hold = true;
    uint32_t test_from = 0;          // FFCC_NET_TEST_PAD's 4th field: the first tick its keys are pressed on
    // FFCC_NET_INJECT_TICKS=A[-B]: recomp-net's misprediction injector held but on
    // ticks A..B, so a test's forced misprediction lands on the tick it is about (the save's), not
    // wherever every Nth row falls
    long long inject_from = -1, inject_to = -1;
    uint32_t plant_addr = 0x80001900u;
    bool plant_under = false;        // FFCC_NET_PLANT_UNDER_RESTORE=1: the plant waits for an owed correction
} g_cfg;

FILE* g_log = nullptr;
void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_log) {
        std::vfprintf(g_log, fmt, ap);
        std::fflush(g_log);
    } else {
        std::vfprintf(stderr, fmt, ap);
    }
    va_end(ap);
}

// `player`: what the player reads when the end is no fault (someone quit): the launcher shows a line that starts
// "[net] session over: " as a plain message, any other as a stop with its exit code and log
[[noreturn]] void fail(const char* why, const char* player = nullptr) {
    logf("NET FAIL %s\n", why);
    std::fprintf(stderr, "[netplay] stopped: %s\n", why);
    std::fflush(stderr);
    ffcc::status::set("net_error", why);
    if (player) port_sdk::die(kExitNet, "[net] session over: %s", player);
    port_sdk::die(kExitNet, "[net] %s", why);
}

// a session whose peers no longer run the same game ends here, said as what it
// is, instead of running on a state no peer shares until something crashes (4 seats, 60 ms + 5 %: a
// diverged peer exited 73, "OSSleepThread(): current thread is not running", after "RB tip NOT
// restored"). Exit kExitDesync; status net_error / net_desync_tick; the message is for the player.
constexpr int kExitDesync = 75;
[[noreturn]] void fail_desync(uint32_t tick, const char* detail) {
    char why[256];
    std::snprintf(why, sizeof why, "desync detected at tick %u (%s)", tick, detail);
    logf("NET DESYNC tick=%u %s\n", tick, detail);
    ffcc::status::set("net_error", why);
    ffcc::status::set("net_desync_tick", (long long)tick);
    port_sdk::die(kExitDesync,
                  "[net] %s: this player's game no longer matches the other players', so the session "
                  "stopped. Everyone should leave and start a new session (from the last save).",
                  why);
}

bool loopback(const std::string& hp) {
    if (hp.empty()) return true;
    const std::string host = hp.substr(0, hp.rfind(':'));
    return host.empty() || host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

// --- the local seat's scripted keys (the corpus movie's GBA key events, FFCC_GBA_KEY_REPLAY) ----
struct KeyEvent {
    int64_t tick;
    uint8_t chan;
    uint16_t keys;
};
std::vector<KeyEvent> g_script;   // this seat's channel only, in order
bool load_script(const char* path, int chan) {
    FILE* f = std::fopen(path, "rb");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
    if (!f) return false;
    char magic[8];
    uint32_t hdr[3];
    bool ok = std::fread(magic, 1, 8, f) == 8 && !std::memcmp(magic, "FFCCGBK1", 8) && std::fread(hdr, 4, 3, f) == 3;
    for (uint32_t i = 0; ok && i < hdr[1]; ++i) {
        int64_t t;
        uint8_t c, pad;
        uint16_t k;
        if (std::fread(&t, 8, 1, f) != 1 || std::fread(&c, 1, 1, f) != 1 || std::fread(&pad, 1, 1, f) != 1 ||
            std::fread(&k, 2, 1, f) != 1) {
            ok = false;
            break;
        }
        if (c == chan) g_script.push_back({t, c, k});
    }
    std::fclose(f);
    return ok;
}

int64_t g_t0 = 0;      // virtual time of field F0's boundary
uint32_t g_f0 = 0;     // the session's first field (netplay tick 0)

// The script's row for field G: the key state at the field's end, plus any key pressed by an event
// inside the field that the end state lost (a press shorter than a field still reaches the GBA).
uint16_t script_row(uint32_t field) {
    const int64_t a = g_t0 + int64_t(field - g_f0) * kFieldTicks, b = a + kFieldTicks;
    uint16_t state = 0, pressed_inside = 0;
    for (const KeyEvent& e : g_script) {
        if (e.tick >= b) break;
        if (e.tick >= a) pressed_inside |= uint16_t(e.keys & ~state);
        state = e.keys;
    }
    return uint16_t((state | pressed_inside) & kSeatKeys);
}

// FFCC_NET_KEYS=rows (tools/p6/net_tests.py --seats plays the play-like routes, every player's
// GBA keys scripted by the game's row): FFCC_NET_KEY_ROWS holds this seat's "ROW KEYS" lines (row
// ascending, KEYS hex KEYINPUT bits); the row sent is the keys of the newest line at or before the live
// game's row when the tick is sampled (D ticks before it runs).
std::vector<std::pair<long long, uint16_t>> g_key_rows;
bool load_key_rows(const char* path) {
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    long long row = 0;
    unsigned keys = 0;
    while (std::fscanf(f, "%lld %x", &row, &keys) == 2) g_key_rows.emplace_back(row, uint16_t(keys));
    std::fclose(f);
    std::stable_sort(g_key_rows.begin(), g_key_rows.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    return true;
}
uint16_t rows_row() {
    const long long r = ffcc::runtime::current_row();
    auto it = std::upper_bound(g_key_rows.begin(), g_key_rows.end(), r,
                               [](long long v, const std::pair<long long, uint16_t>& e) { return v < e.first; });
    return it == g_key_rows.begin() ? 0 : uint16_t(std::prev(it)->second & kKeyMask);
}

// FFCC_NET_KEYS=ticks: a recorded session played back. FFCC_NET_KEY_TICKS names a log holding a
// session's "NET rows t=T ... rows=R0,R1,.." lines (FFCC_NET_RECORD_ROWS, record_rows()); this seat sends, for wire
// tick T, its own column of the newest line at or before T: the rows the recorded session ran tick T with.
std::vector<std::pair<uint32_t, uint16_t>> g_key_ticks;
bool load_key_ticks(const char* path, int seat) {
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IOFBF, 1 << 20);   // a session's log, MBs: 1 MiB reads (tools/port/lowio_scan.py)
    char line[4096];   // TL lines run ~700 chars; a longer one is read in pieces, none starting "NET rows"
    while (std::fgets(line, sizeof line, f)) {
        const char* p = std::strstr(line, "NET rows t=");
        if (!p) continue;
        unsigned t = 0;
        if (std::sscanf(p, "NET rows t=%u", &t) != 1) continue;
        const char* r = std::strstr(p, " rows=");
        if (!r) continue;
        r += 6;
        for (int i = 0; i < seat && r; ++i) r = std::strchr(r, ','), r = r ? r + 1 : nullptr;
        unsigned keys = 0;
        if (!r || std::sscanf(r, "%x", &keys) != 1) continue;
        g_key_ticks.emplace_back(t, uint16_t(keys));
    }
    std::fclose(f);
    std::stable_sort(g_key_ticks.begin(), g_key_ticks.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    return !g_key_ticks.empty();
}
// The sample taken at sim tick T fills wire T + the session's committed delay, and wire W runs at tick W (recomp-net:
// prepare_local_tip / try_admit store it at sim + D; rollback with the real delay and delay mode admit wire W at sim W).
// The scheduler raises D during a session (measured: 2 at the start, 6 by tick 1,556 of a 60 ms session), so playback
// looks the row up at T + D as it is at each sample (host_sample_local sets this), never at T (6 ticks late, measured)
uint32_t g_sample_ahead = 0;
uint16_t tick_row(uint32_t tick) {
    auto it = std::upper_bound(g_key_ticks.begin(), g_key_ticks.end(), tick,
                               [](uint32_t v, const std::pair<uint32_t, uint16_t>& e) { return v < e.first; });
    return it == g_key_ticks.begin() ? 0 : std::prev(it)->second;
}

// a real session's seat is played from this PC's own first controller and keyboard (pad port 1,
// whatever the seat): the row it holds now, with the command slot whose button is held (pad_defaults.h) in bits 10-13.
// sample_rows()'s "changed" isn't asked: what it last reported is restored with a rollback, so a key let go right after
// one looked unchanged, and stayed held until the next press.
uint16_t live_row() {
    uint16_t rows[4] = {};
    ffcc::gbapads::sample_rows(rows);
    static const bool map_back = ffcc::options::get("gba_menu_close") == "map";
    int command = ffcc::gbapads::command(0);
    if (command < 0 && map_back) command = ffcc::cmdreq::kMapBack;   // cmd_request.h port_gba_map_back
    return uint16_t((rows[0] & kSeatKeys) | (command + 1) << 10);
}

// The user's console lines (the front door shows "[netplay]" lines; everything else goes to the log).
void say(const char* fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[netplay] %s\n", b);
    std::fflush(stderr);
}
// While no tick has run: every 5 s, what this seat waits for
void say_waiting(uint32_t since, const char* what) {
    static uint32_t last = 0;
    const uint32_t now = rbe_mono_ms();
    if (last && now - last < 5000) return;
    last = now;
    say("waiting for %s (%u s)", what, (now - since) / 1000);
}
// the window's wait (net.h set_wait_hook): called at most every 15 ms while no tick has run,
// then once with what = nullptr when the game starts
ffcc::net::WaitHook g_wait_hook = nullptr;
ffcc::net::EndHook g_end_hook = nullptr;   // a spectator's clean end (main.cpp's leave)
uint32_t g_wait_hook_last = 0;
void waiting(uint32_t since, const char* what) {
    say_waiting(since, what);
    if (!g_wait_hook) return;
    const uint32_t now = rbe_mono_ms();
    if (g_wait_hook_last && now - g_wait_hook_last < 15) return;
    g_wait_hook_last = now ? now : 1;
    g_wait_hook(what, now - since);
}
void wait_over() {
    if (g_wait_hook && g_wait_hook_last) g_wait_hook(nullptr, 0);
}
// as the game starts, a joiner is told what the host's gameplay options change for everyone, for 8 s. The seal
// has passed, so this seat's own values are the host's. Shown only: nothing is sent or sealed. In the log always; on the
// picture never in a headless run.
void host_settings_notice() {
    if (g_cfg.seat == 0 || g_cfg.spectator) return;
    std::string all;
    for (const std::string& s : ffcc::options::shared_texts(ffcc::options::class_image("controls")))
        all += (all.empty() ? "" : ", ") + s;
    logf("NET host settings shown: %s\n", all.empty() ? "(none)" : all.c_str());
    const char* headless = env("FFCC_HEADLESS");
    if (all.empty() || (headless && !std::strcmp(headless, "1"))) return;
    const char* lines[2] = {"The host's settings, for every player:", all.c_str()};
    host_notice(lines, 2, 8000);
}

// recomp-net's receive diagnostics (tools/p6/patches/recomp_net/0010): the first datagram from
// each new address and every refused one, with why, in the game's log and the session log, so a session
// that never connected is explained by the host's log alone
void rx_diag(const char* line, void*) {
    say("received: %s", line);
    logf("NET rx %s\n", line);
}

uint16_t follow_row(int seat);   // FFCC_NET_KEYS=follow, and a seat whose player is gone (below)

// with 3 or 4 seats: when a guest is gone the others' games go on in a new recomp-net session among themselves
// (regroup_host / regroup_guest, below), whose tick 0 is the game tick g_base. recomp-net counts its own session's ticks;
// everything this file keeps across sessions (the timeline, the saves, the achievements, the plants, the status, the
// recorded rows) counts game ticks, and only these helpers and the driver's callbacks turn one into the other. g_base is
// 0 until a seat is gone, so nothing changes in a session nobody leaves.
uint32_t g_base = 0;                      // the game tick this session's tick 0 is
uint32_t g_absent = 0;                    // the seats whose player is gone (bit s); the host's row carries their buttons
uint32_t g_absent_since[kMaxSeats] = {};  // ... and the game tick each one's follower took over at
bool absent(int s) { return ((g_absent >> s) & 1u) != 0; }
// The buttons of a seat whose player is gone. B a few times first: a menu its player left open on the GBA closes
uint16_t absent_row(int s, uint32_t tick) {
    const uint32_t n = tick - g_absent_since[s];
    return n < 64 ? (n % 16 < 4 ? 0x2 : 0) : follow_row(s);
}

// The row this seat sends for wire tick `tick` (it is applied at that tick on every peer).
uint16_t local_row(uint32_t tick) {
    uint16_t r = 0;
    if (g_cfg.keys == "replay") r = script_row(g_f0 + tick);
    else if (g_cfg.keys == "live") r = live_row();
    else if (g_cfg.keys == "rows") r = rows_row();
    else if (g_cfg.keys == "ticks") r = tick_row(tick + g_sample_ahead);
    else if (g_cfg.keys == "follow") r = follow_row(g_cfg.seat);
    if (g_cfg.test_period && tick >= g_cfg.test_from && tick % g_cfg.test_period < g_cfg.test_hold) r |= g_cfg.test_mask;
    return uint16_t(r & kRowMask);
}

// --- the session ---------------------------------------------------------------------------------
RNetSession* g_session = nullptr;
RNetRbDriver* g_drv = nullptr;
RbeSnapRing* g_ring = nullptr;
uint32_t g_session_id = 0;            // the session's id (g_cfg.session_id's until a seat is gone: next_id, below)
// the driver's counts of the sessions before this one, for the summary
struct Past {
    uint32_t episodes = 0, invents = 0, desyncs = 0;
} g_past;
template <class F> uint32_t count_all(F f, uint32_t past) { return past + (g_drv ? uint32_t(f(g_drv)) : 0u); }
int g_local_slot = 0, g_slot_count = 2, g_delay = 2, g_prediction = 6;
uint16_t g_rows[kMaxSeats] = {};      // the rows published for the tick about to run
uint32_t g_last_tick = 0;             // the tick last published (a game tick, as every tick here but the driver's own)

// recomp-net's ticks as game ticks (g_base, above). Its "confirmed through" is 0 before anything is confirmed too: in a
// session begun at g_base that reads as the tick before it (everything before g_base is final)
uint32_t drv_sim() { return g_base + rnet_rb_driver_sim_tick(g_drv); }
uint32_t drv_confirmed() {
    const uint32_t c = rnet_rb_driver_confirmed_through(g_drv);
    if (!g_base || c == UINT32_MAX) return c;
    return c ? g_base + c : g_base - 1;
}
uint32_t sim_now() { return g_drv ? drv_sim() : rnet_session_sim_tick(g_session); }

// FFCC_NET_KEYS=follow: this seat plays itself, for a player trying online alone: it walks the
// path of the first other player, attacks a monster near both, and presses A when player 1 taps L and R together (menus, messages). An input source like a hand on the pad: it reads the game on this machine only and sends ordinary rows.
// FFCC_NET_FOLLOW_CMD=FILE: "SERIAL HEXKEYS TICKS", read twice a second; a new serial's keys go first (menus);
// HEXKEYS "auto"/"idle" turns the follower on and off.
extern "C" void port_follow_view(int seat, float* v);                    // port/p7/seats_link.cpp
extern "C" unsigned short port_follow_dir(float dx, float dz, float yaw);
struct Follower {
    uint32_t n = 0, cmd_until = 0, stuck = 0, turn_until = 0, held = 0, confirm_at = 0;
    uint16_t cmd_keys = 0;
    long cmd_serial = -1;
    bool idle = false;
    float map = -1, variant = -1, lx = 0, lz = 0;
    std::vector<std::pair<float, float>> path;   // the leader's steps not reached yet
} g_follow[kMaxSeats];
uint16_t follow_row(int seat) {
    constexpr uint16_t kA = 0x1;
    constexpr float kNear = 22.0f, kStep = 8.0f;
    auto& [n, cmd_until, stuck, turn_until, held, confirm_at, cmd_keys, cmd_serial, idle, map, variant, lx, lz, path] = g_follow[seat];
    ++n;
    static const char* s_cmd = env("FFCC_NET_FOLLOW_CMD");
    if (s_cmd && seat == g_cfg.seat && n % 30 == 0) {
        if (FILE* f = std::fopen(s_cmd, "rb")) {   // io: one short line: a small read is fine (tools/port/lowio_scan.py)
            long serial = -1;
            char w[16] = "";
            unsigned ticks = 0;
            if (std::fscanf(f, "%ld %15s %u", &serial, w, &ticks) >= 2 && serial != cmd_serial) {
                cmd_serial = serial;
                if (!std::strcmp(w, "auto")) idle = false;
                else if (!std::strcmp(w, "idle")) idle = true;
                else cmd_keys = uint16_t(std::strtoul(w, nullptr, 16) & kSeatKeys), cmd_until = n + ticks;
                logf("NET follow: command %ld %s %u\n", serial, w, ticks);
            }
            std::fclose(f);
        }
    }
    if (n < cmd_until) return cmd_keys;
    // player 1's L and R together (each alone turns the command list, so both leave it where it was; Select opens
    // player 1's own menu): a tap is this seat's A; held for half a second, its command list confirmed (Select, then
    // A: "Prepare your command lists" before a dungeon)
    const bool both = seat != 0 && (g_rows[0] & 0x300) == 0x300;
    if (both && ++held == 30) {
        cmd_keys = 0x4, cmd_until = n + 5, confirm_at = n + 120;
        logf("NET follow: Select, then A for player 1's held L+R\n");
    } else if (!both) {
        if (held && held < 30) {
            cmd_keys = kA, cmd_until = n + 5;
            logf("NET follow: A for player 1's L+R\n");
        }
        held = 0;
    }
    if (confirm_at && n >= confirm_at) confirm_at = 0, cmd_keys = kA, cmd_until = n + 5;
    if (idle) return 0;
    float v[11] = {};
    port_follow_view(seat, v);
    if (v[0] == 0.0f) {
        path.clear();
        return 0;
    }
    const auto dist = [](float ax, float az, float bx, float bz) { return std::sqrt((ax - bx) * (ax - bx) + (az - bz) * (az - bz)); };
    const float x = v[1], z = v[2], tx = v[3], tz = v[4], yaw = v[5];
    if (v[9] != map || v[10] != variant || (!path.empty() && dist(path.back().first, path.back().second, tx, tz) > 150.0f)) {
        path.clear();
        map = v[9], variant = v[10];
        logf("NET follow: map %d:%d\n", int(map), int(variant));
    }
    if (path.empty() || dist(path.back().first, path.back().second, tx, tz) > kStep) path.push_back({tx, tz});
    if (n % 300 == 0) logf("NET follow: me %.0f %.0f leader %.0f %.0f dist %.0f steps %zu monster %d\n", x, z, tx, tz, dist(x, z, tx, tz), path.size(), int(v[6]));
    if (v[6] != 0.0f) {
        const uint32_t ph = n % 20;
        if (dist(x, z, v[7], v[8]) > 18.0f) return port_follow_dir(v[7] - x, v[8] - z, yaw);
        return ph < 2 ? port_follow_dir(v[7] - x, v[8] - z, yaw) : ph < 6 ? kA : 0;
    }
    if (dist(x, z, tx, tz) < kNear) {
        path.clear();
        stuck = 0;
        return 0;
    }
    // the farthest step already within reach drops the ones before it (a corner cut only where the leader walked)
    for (size_t i = path.size(); i-- > 0;)
        if (dist(x, z, path[i].first, path[i].second) < kStep) {
            path.erase(path.begin(), path.begin() + long(i) + 1);
            break;
        }
    if (path.empty()) path.push_back({tx, tz});
    if (n % 30 == 0) {
        stuck = dist(x, z, lx, lz) < 2.0f ? stuck + 1 : 0;
        lx = x, lz = z;
        if (stuck >= 2) turn_until = n + 30;
    }
    float dx = path.front().first - x, dz = path.front().second - z;
    if (n < turn_until) {   // against something: around it, one side then the other
        const float a = (stuck & 2) ? 1.2f : -1.2f, s = std::sin(a), c = std::cos(a), t = dx * c - dz * s;
        dz = dx * s + dz * c, dx = t;
    }
    return port_follow_dir(dx, dz, yaw);
}

bool g_running_seen = false;
uint64_t g_live = 0, g_replayed = 0, g_snap_saves = 0, g_snap_refused = 0, g_snap_loads = 0, g_load_refused = 0;
uint64_t g_stall_ms = 0;
// the session's own waits, measured, so a wall-clock gate's margin is a number
// (the summary's start_wait_ms ... wm_still_max_ms)
uint32_t g_admit_first_ms = 0;   // the first poll_admit: recomp-net's mod-set clock starts at this seat's first poll
uint32_t g_start_wait_ms = 0;    // from that poll to tick 0 admitted (the mod-set gate, then nothing else holds tick 0)
uint32_t g_card_apply_ms = 0;    // a guest's write of the host's card (between its last card ack and its first poll)
uint32_t g_boot_noted_ms = 0;    // tick 0's digest published here (the boot digest gate's hold starts)
uint32_t g_boot_wait_ms = 0;     // ... to the gate settled (agreed, mismatch or timed out)
const char* g_boot_result = "none";
uint32_t g_wm_gap_max = 0;       // the most this peer ran past the watermark, before the stop
uint32_t g_wm_still_max = 0;     // the longest the watermark held, in ms, before the stop
uint32_t g_chain_stuck = 0, g_chain_moved = 0;   // "NET chain stuck" lines, and those whose tick confirmed later
// this seat's own gaps between two pumps of the session (a field that took long: a page-in
// starved under load, a pipeline compiled), the longest and how many passed kSelfStallMs
uint32_t g_last_pump_ms = 0, g_self_gap_max_ms = 0, g_self_stalls = 0, g_self_resumed_ms = 0;
std::string g_last_refusal;
std::string g_seal_why;   // seal_check's first difference (a guest refusing the host's configuration)

uint32_t g_local_tip = 0;             // the highest wire tick of this session its own row was sampled for (the end's linger)
void host_sample_local(rnet_u32 tick, RNetInputSample* out, void*) {
    std::memset(out, 0, sizeof *out);
    if (tick > g_local_tip) g_local_tip = tick;
    g_sample_ahead = g_session ? uint32_t(rnet_session_committed_delay(g_session)) : uint32_t(g_cfg.delay);   // tick_row
    const uint16_t r = local_row(g_base + tick);
    static const bool s_log = env_on("FFCC_NET_SAMPLE_LOG");   // a diagnostic, each non-zero sample's wire
    if (s_log && r) logf("NET sample t=%u row=%04x D=%u\n", g_base + tick, r, g_sample_ahead);
    out->tick = tick;
    out->size = 2;
    out->bytes[0] = uint8_t(r & 0xFF);
    out->bytes[1] = uint8_t(r >> 8);
    if (g_absent && g_cfg.seat == 0) {   // the seats whose players are gone, in seat order (at most two: kRegroupSeats)
        for (int s = 1; s < g_slot_count && s < kMaxSeats && out->size < 4; ++s)
            if (absent(s)) out->bytes[out->size++] = uint8_t(absent_row(s, g_base + tick) & 0xFF);
        while (out->size < 4) out->bytes[out->size++] = 0;
    }
    out->valid = 1;
}
uint16_t decode(const RNetInputSample* in) {
    if (!in || !in->valid || in->size < 2) return 0;
    return uint16_t((in->bytes[0] | (in->bytes[1] << 8)) & kRowMask);
}
void host_publish(rnet_u32 tick, const RNetInputSample* by_slot, int slots, void*) {   // delay-sync
    g_last_tick = tick;
    std::memset(g_rows, 0, sizeof g_rows);
    for (int i = 0; i < slots && i < kMaxSeats; ++i) g_rows[i] = decode(&by_slot[i]);
}

// --- R8: the host-authoritative card -------------------------------------------------------------
// The host's mounted card image goes to every guest before tick 0 (recomp-net's STATE transfer, op
// SRAM: admission stalls until every guest has it, X-Men 2's sram_barrier); a guest puts it in place
// of its own run's copy (FFCC_USER_DIR\MemoryCardA.USA.raw, read by Aurora at the game's CARDMount,
// field ~135, long after tick 0) and never writes a card: Aurora patch 0031 holds every peer's card
// writes, and only the host commits them, once per save the game makes (its McWrite's last write,
// "writeA000", READY) when that save's tick is confirmed; a restore drops the saves recorded at or
// after the restored tick (the replay records them again). The image's hash joins every digest
// (part "card"), so the boot digest at tick 0 compares the cards: a guest that kept a different card
// (FFCC_NET_CARD_APPLY=0, the control) is refused there by recomp-net (boot_digest_mismatch).
// port/p6/saves.h: the session plays from a copy of the card (FFCC_CARD_DIR); before the
// host ships, every guest uploads a hello (the visit's save, the shared village's copy)
// with recomp-net's guest-to-host op MEMCARD; with a mode on, the host waits for them and ships its card
// in an envelope ("FFCCSES1": the decision, or a refusal before tick 0); each confirmed save's image goes
// to saves::on_confirmed (the player's own files are written only there).
struct Card {
    bool mounted = false, done = false, sent = false, apply = true, applied = false;
    bool uploaded = false;              // guest: its hello sent (or skipped)
    bool fetch_open = false;            // host: a request for a guest's village copy in flight
    bool fetch_started = false;         // host: that request's transfer begun
    bool fetch_pending = false;         // guest: its answer to that request not yet begun
    uint32_t fetches = 0;
    std::string refusal;                // host: shipped a refusal; fail once the guests have it
    std::vector<uint8_t> image, wire;   // wire: the host's packed image, alive until the transfer ends
    std::vector<uint8_t> upload;        // guest: the hello (then a fetch's answer), alive until its transfer ends
    uint64_t hash = 0;
    uint32_t done_field = 0, done_ms = 0;
    std::vector<uint32_t> pending;   // the ticks of saves not yet confirmed
    std::vector<std::vector<uint8_t>> pending_images;   // the card image as each pending save left it
    uint64_t saves = 0, commits = 0, recorded = 0, dropped = 0;
} g_card;

uint64_t fnv64(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? size_t(n) : 0);
    const bool ok = n >= 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

// The wire form of a card image: recomp-net's STATE transfer carries at most 8 MiB and a card is 16 MiB,
// mostly erased blocks (27 of 2,048 8 KiB blocks not one repeated byte in a card with one save): "FFCCCRD1", the
// image size, the block size, then per block a kind byte (0 = filled with the next byte, 1 = the block's
// bytes follow). 16 MiB -> ~226 KB for that card.
constexpr size_t kCardBlock = 8192;
std::vector<uint8_t> card_pack(const std::vector<uint8_t>& img) {
    std::vector<uint8_t> out(8 + 8);
    std::memcpy(out.data(), "FFCCCRD1", 8);
    const uint32_t total = uint32_t(img.size()), block = uint32_t(kCardBlock);
    std::memcpy(out.data() + 8, &total, 4), std::memcpy(out.data() + 12, &block, 4);
    for (size_t off = 0; off < img.size(); off += kCardBlock) {
        const size_t n = std::min(kCardBlock, img.size() - off);
        const uint8_t* p = img.data() + off;
        size_t k = 1;
        while (k < n && p[k] == p[0]) ++k;
        if (k == n) {
            out.push_back(0), out.push_back(p[0]);
        } else {
            out.push_back(1);
            out.insert(out.end(), p, p + n);
        }
    }
    return out;
}
bool card_unpack(const uint8_t* p, size_t n, std::vector<uint8_t>& img) {
    uint32_t total = 0, block = 0;
    if (n < 16 || std::memcmp(p, "FFCCCRD1", 8)) return false;
    std::memcpy(&total, p + 8, 4), std::memcpy(&block, p + 12, 4);
    if (block != kCardBlock || total > (64u << 20)) return false;
    img.assign(total, 0);
    size_t at = 16;
    for (size_t off = 0; off < total; off += kCardBlock) {
        const size_t len = std::min(kCardBlock, size_t(total) - off);
        if (at >= n) return false;
        const uint8_t kind = p[at++];
        if (kind == 0 && at < n) {
            std::memset(img.data() + off, p[at++], len);
        } else if (kind == 1 && at + len <= n) {
            std::memcpy(img.data() + off, p + at, len);
            at += len;
        } else {
            return false;
        }
    }
    return at == n;
}

void invalidate();
// true once the card is settled on this peer (no card mounted anywhere: at once)
bool card_barrier() {
    Card& c = g_card;
    if (c.done) return true;
    if (!rnet_session_is_running(g_session)) return false;
    // a 4-seat session under load never started: seat 3 never sent its hello, and its log could not say
    // whether its session never ran or the hello was skipped; now each is a line
    static bool said_running = false;
    if (!said_running) said_running = true, logf("NET session running f=%u\n", ffcc::sim::field());
    // R13-R15: a guest's hello to the host, once, before the host's card (the host waits for every one)
    if (g_cfg.seat != 0 && !g_cfg.spectator && !c.uploaded) {   // a spectator says no hello (the host waits for seats)
        c.upload = ffcc::saves::guest_upload();
        if (c.upload.empty() || rnet_session_state_inbound_mask(g_session)) {
            c.uploaded = true;
            logf("NET saves hello skipped bytes=%zu inbound=%x f=%u\n", c.upload.size(),
                 unsigned(rnet_session_state_inbound_mask(g_session)), ffcc::sim::field());
        } else if (rnet_session_state_begin(g_session, RNET_STATE_OP_MEMCARD, uint8_t(g_cfg.seat), c.upload.data(),
                                          c.upload.size()) == 0) {
            c.uploaded = true;
            logf("NET saves hello sent bytes=%zu f=%u\n", c.upload.size(), ffcc::sim::field());
        }
    }
    // a guest's answer to the host's request for its newer village copy, once its inbound request is done
    if (g_cfg.seat != 0 && c.fetch_pending && !rnet_session_state_inbound_mask(g_session) &&
        rnet_session_state_begin(g_session, RNET_STATE_OP_MEMCARD, uint8_t(g_cfg.seat), c.upload.data(), c.upload.size()) == 0) {
        c.fetch_pending = false;
        logf("NET saves fetch answered bytes=%zu f=%u\n", c.upload.size(), ffcc::sim::field());
    }
    rnet_u8 op = 0, slot = 0;
    const void* data = nullptr;
    size_t size = 0;
    int from = -1;
    if (g_cfg.seat == 0) {   // the guests' hellos (MEMCARD): every one taken before the card ships
        while (rnet_session_state_take_ready_from(g_session, &from, &op, &slot, &data, &size)) {
            if (op != RNET_STATE_OP_MEMCARD || from == 0) break;
            ffcc::saves::host_upload(from, static_cast<const uint8_t*>(data), size);
            logf("NET saves hello from=%d bytes=%zu f=%u\n", from, size, ffcc::sim::field());
            rnet_session_state_finish_from(g_session, from, 0);
            from = -1;
        }
    }
    // the host's request for a guest's newer village copy (an envelope with no card, op SRAM): begun,
    // then finished once every guest has it; the answer comes as that seat's MEMCARD (taken above)
    if (g_cfg.seat == 0 && c.fetch_open) {
        if (!c.fetch_started) {
            if (rnet_session_state_begin(g_session, RNET_STATE_OP_SRAM, 0, c.wire.data(), c.wire.size()) != 0) {
                if (rnet_session_state_inbound_mask(g_session)) return false;
                fail("the shared village's fetch request could not start");
            }
            c.fetch_started = true;
            logf("NET saves fetch asked wire=%zu f=%u\n", c.wire.size(), ffcc::sim::field());
            return false;
        }
        if (from != 0 || op != RNET_STATE_OP_SRAM) return false;
        rnet_session_state_finish_from(g_session, 0, 0);
        c.fetch_open = c.fetch_started = false;
        from = -1;
        logf("NET saves fetch request delivered f=%u\n", ffcc::sim::field());
    }
    if (g_cfg.seat == 0 && !c.sent) {
        if (!ffcc::saves::host_ready()) return false;   // a mode on: every guest's hello first
        // FFCC_NET_SPECTATORS=N, the spectators this host expects: the card (and so the
        // match's first tick) waits until N observers have reached it, so one slow to start is answered with
        // START at sim 0 (recomp-net patch 0019) and follows from tick 0; measured before: R10's spectator came
        // after the host's START and never left READY (63a9d18)
        if (g_cfg.spectators > 0 &&
            __builtin_popcount(unsigned(rnet_session_observers_seen(g_session))) < g_cfg.spectators) {
            static bool said = false;
            if (!said) said = true, logf("NET waiting for %d spectator(s) before the card f=%u\n", g_cfg.spectators,
                                         ffcc::sim::field());
            return false;
        }
        // the host's image as mounted (one byte, 0, when this host has no card: a guest with one then
        // differs at the boot digest)
        if (!c.mounted || !read_file(ffcc::runtime::card_file(), c.image) || c.image.empty()) c.image.assign(1, 0);
        std::string meta;
        if (ffcc::saves::on()) {
            const std::vector<uint8_t> before = c.image;
            int fetch = -1;
            c.refusal = ffcc::saves::host_decide(c.image, meta, &fetch);
            if (fetch >= 0) {   // nothing decided yet: ask that seat first (begun at the next call)
                c.wire = ffcc::saves::envelope(meta, {});
                c.fetch_open = true;
                ++c.fetches;
                return false;
            }
            if (c.refusal.empty() && c.image != before) {   // adopted or merged: this run's copy too
                FILE* f = std::fopen(ffcc::runtime::card_file().c_str(), "wb");
                if (!f || std::fwrite(c.image.data(), 1, c.image.size(), f) != c.image.size()) fail("the session's card could not be put in place");
                std::fclose(f);
            }
            c.wire = ffcc::saves::envelope(meta, c.refusal.empty() ? card_pack(c.image) : std::vector<uint8_t>{});
        } else {
            c.wire = card_pack(c.image);
        }
        if (rnet_session_state_begin(g_session, RNET_STATE_OP_SRAM, 0, c.wire.data(), c.wire.size()) != 0) {
            if (rnet_session_state_inbound_mask(g_session)) return false;   // a guest's hello still arriving
            fail("the card transfer could not start");
        }
        c.sent = true;
        logf("NET card ship bytes=%zu wire=%zu hash=%016llx f=%u%s%s\n", c.image.size(), c.wire.size(),
             (unsigned long long)fnv64(c.image.data(), c.image.size()), ffcc::sim::field(),
             c.refusal.empty() ? "" : " refused: ", c.refusal.c_str());
    }
    if (from < 0 && !rnet_session_state_take_ready_from(g_session, &from, &op, &slot, &data, &size)) return false;
    if (op == RNET_STATE_OP_MEMCARD) {   // the guest's own hello done (or a stray one): not the card
        rnet_session_state_finish_from(g_session, from, 0);
        return false;
    }
    if (op == RNET_STATE_OP_SRAM && g_cfg.seat == 0 && !c.refusal.empty()) {
        rnet_session_state_finish_from(g_session, from, 0);
        fail(c.refusal.c_str());   // every guest has the reason
    }
    if (op == RNET_STATE_OP_SRAM && g_cfg.seat != 0) {
        std::vector<uint8_t> host;
        const uint8_t* p = static_cast<const uint8_t*>(data);
        size_t n = size;
        std::string meta;
        const bool env_ = ffcc::saves::open_envelope(p, n, meta);   // p, n: the packed card inside
        if (const std::string why = ffcc::saves::guest_check(env_, meta); !why.empty()) {
            rnet_session_state_finish_from(g_session, from, 0);
            fail(why.c_str());
        }
        if (env_ && ffcc::saves::fetch_request(meta)) {   // the host asks for a village copy; the card comes next
            c.upload = ffcc::saves::guest_fetch(meta);   // empty: another seat is asked
            c.fetch_pending = !c.upload.empty();
            ++c.fetches;
            rnet_session_state_finish_from(g_session, from, 0);
            logf("NET saves fetch request%s f=%u\n", c.fetch_pending ? " (this seat)" : "", ffcc::sim::field());
            return false;
        }
        if (!card_unpack(p, n, host)) host.assign(1, 0);
        if (env_) {
            if (const std::string why = ffcc::saves::guest_settle(meta, host); !why.empty()) {
                rnet_session_state_finish_from(g_session, from, 0);
                fail(why.c_str());
            }
        }
        if (c.apply && c.mounted && host.size() > 1) {
            // the host's image replaces this run's copy before the game mounts it
            const uint32_t w0 = rbe_mono_ms();
            FILE* f = std::fopen(ffcc::runtime::card_file().c_str(), "wb");
            if (!f || std::fwrite(host.data(), 1, host.size(), f) != host.size()) fail("the host's card could not be put in place");
            std::fclose(f);
            g_card_apply_ms = rbe_mono_ms() - w0;
            c.image.swap(host);
            c.applied = true;
            logf("NET card applied bytes=%zu wire=%zu hash=%016llx f=%u ms=%u\n", c.image.size(), size,
                 (unsigned long long)fnv64(c.image.data(), c.image.size()), ffcc::sim::field(), g_card_apply_ms);
        } else {
            if (!c.mounted || !read_file(ffcc::runtime::card_file(), c.image) || c.image.empty()) c.image.assign(1, 0);
            logf("NET card kept local bytes=%zu (host's %zu; FFCC_NET_CARD_APPLY=%d) f=%u\n", c.image.size(), host.size(),
                 c.apply ? 1 : 0, ffcc::sim::field());
        }
    }
    rnet_session_state_finish_from(g_session, from, 0);
    if (op != RNET_STATE_OP_SRAM) return false;
    c.done = true;
    c.hash = fnv64(c.image.data(), c.image.size());
    c.done_field = ffcc::sim::field();
    c.done_ms = rbe_mono_ms();
    logf("NET card settled role=%s hash=%016llx bytes=%zu f=%u\n", (g_cfg.spectator ? "spectator" : g_cfg.seat == 0 ? "host" : "guest"),
         (unsigned long long)c.hash, c.image.size(), c.done_field);
    invalidate();
    return true;
}

// The host commits the saves confirmed through `conf` (a guest only counts them).
void card_confirm(uint32_t conf) {
    Card& c = g_card;
    if (!c.mounted || c.pending.empty()) return;
    size_t k = 0;
    for (size_t i = 0; i < c.pending.size(); ++i) {
        const uint32_t t = c.pending[i];
        if (t > conf) {   // it waits. Never moved onto itself: that empties a vector on Linux, and the save was lost
            if (k != i) c.pending_images[k] = std::move(c.pending_images[i]);
            c.pending[k++] = t;
            continue;
        }
        ++c.saves;
        if (g_cfg.seat == 0) {
            const u32 n = aurora_card_commit();
            c.commits += n ? 1 : 0;
            logf("NET card commit t=%u conf=%u channels=%u f=%u\n", t, conf, unsigned(n), ffcc::sim::field());
        } else {
            logf("NET card save confirmed t=%u conf=%u (guest: not written) f=%u\n", t, conf, ffcc::sim::field());
        }
        ffcc::saves::on_confirmed(c.pending_images[i], t);   // R13-R15: the player's own files
    }
    c.pending.resize(k);
    c.pending_images.resize(k);
}

void card_drop_from(uint32_t tick) {   // a restore to `tick`: its replay records them again
    Card& c = g_card;
    size_t k = 0;
    for (size_t i = 0; i < c.pending.size(); ++i) {
        if (c.pending[i] >= tick) continue;
        if (k != i) c.pending_images[k] = std::move(c.pending_images[i]);   // never onto itself (card_confirm)
        c.pending[k++] = c.pending[i];
    }
    c.dropped += c.pending.size() - k;
    c.pending.resize(k);
    c.pending_images.resize(k);
}

// --- digests and the timeline (confirmed ticks) -------------------------------------------------
// Each part 64-bit from the section table, folded to 32 for the wire and the log.
uint32_t fold(uint64_t v) { return uint32_t(v ^ (v >> 32)); }
struct Wire {
    uint32_t master = 0, mem1 = 0, sim = 0, gba = 0;
    bool owed = false;   // a host completion owed: MEM1 not in the master (below)
    std::vector<uint32_t> parts;
};
std::vector<int> g_part_group;   // per part_names() index: 0 mem1, 1 sim, 2 gba
bool g_digest = false;
// The wire's three partitions: MEM1's, the GBA clients', the rest of the sim (the table's names are
// known once it has been built: at the first digest)
// FFCC_NET_DIGEST_EXCLUDE: partitions left out of the master and the wire partitions (still logged):
// the ones whose bytes differ between two processes in the same state (host pointers, paths; measured
// on two peers in lockstep, 2026-12-01: every tick). Default: those measured: + port_dm, which
// differs between the Windows package under Wine and on Windows at tick 0 (the only included part that
// did; MEM1 equal once the image has a fixed base): a host heap address in its statics, inferred
// the parts compared are the portable view's (state::digest_portable), equal between
// a Windows and a Linux peer on every tick (tools/p6/xbuild_digest.py); still left out: the port's own
// statics (host tooling: mutexes, paths, image tables), the game's statics (host stack bytes copied into
// CGame / CLightPcs, measured between the builds) and Aurora's AR.cpp (the ARAM buffer's heap address,
// below 4 GB under Wine)
// left the GBA clients' blobs out: with them compared, R6's 3-4 peer cells forked (4-40
// per cell, the game's partitions equal): the difference was the client's picture (the P4 "ppu"
// section), which a quiet replayed field doesn't draw, so a peer that replayed a tick far from its tip and
// one that drew it (FFCC_RB_DRAW_LAST) held different pictures over one state; the portable digest now
// leaves the picture out (port/gba/native/runtime.cpp digest_blob_portable) and the clients are compared
// again: R6's 3p and 4p 0 ms 0 forks (434 / 530 episodes), a 2-seat session's deterministic POST FORK at
// tick 2650 gone
const char* kNotPortable = "aurora_ar,port_sdk,port_audio,port_runtime,port_main,port_dm,game";
void name_parts(size_t n) {
    const auto& names = ffcc::state::part_names();
    const std::string ex = std::string(",") + (env("FFCC_NET_DIGEST_EXCLUDE") ? env("FFCC_NET_DIGEST_EXCLUDE") : kNotPortable) + ",";
    g_part_group.assign(n, 1);
    std::string all, out;
    for (size_t i = 0; i < n && i < names.size(); ++i) {
        const std::string& s = names[i];
        g_part_group[i] = s.rfind("mem1", 0) == 0 ? 0 : s.rfind("gba_", 0) == 0 && s != "gba_bridge" && s != "gba_backend" ? 2 : 1;
        if (ex.find("," + s + ",") != std::string::npos) {
            g_part_group[i] = -1;
            out += (out.empty() ? "" : ",") + s;
        }
        all += (i ? "," : "") + s;
    }
    all += ",card";   // the mounted card image's hash (the last part of every TL line)
    logf("NET parts %s\n", all.c_str());
    logf("NET excluded %s\n", out.c_str());
}
// The state only changes in a step, a restore or a plant: one digest per boundary serves the
// timeline and the driver's FRAME_COMMIT / POST / BASELINE alike.
Wire g_cached;
bool g_cached_valid = false;
void invalidate() { g_cached_valid = false; }
void digest(Wire& w) {
    if (g_cached_valid) {
        w = g_cached;
        return;
    }
    w = Wire{};
    if (!g_digest) return;
    ffcc::state::Digest d;
    ffcc::state::digest_portable(d);   // what two peers' processes, and builds, compare (state.h)
    if (g_part_group.size() != d.parts.size()) name_parts(d.parts.size());
    // While a host completion is owed, Aurora's DVD worker may already have written the read's bytes
    // into MEM1 or not, on host time (two peers in lockstep, tick 6: 12 KB of MEM1 differ, the game
    // equal: it reads them only after the completion): with FFCC_RB_OWED=0 MEM1 is left out of that
    // tick's master and wire partitions (the TL line says owed=1). By default reads are staged
    // (Aurora 0028: MEM1 changes at the delivery) and the owed records are a partition ("owed"), so
    // MEM1 stays in. Both peers owe the same completions at the same tick.
    w.owed = port_irq_rb_pending() != 0;
    const bool mem1_out = w.owed && !ffcc::state::owed_snapshots();
    uint64_t h[3] = {0xcbf29ce484222325ull, 0xcbf29ce484222325ull, 0xcbf29ce484222325ull}, m = 0xcbf29ce484222325ull;
    w.parts.resize(d.parts.size());
    for (size_t i = 0; i < d.parts.size(); ++i) {
        w.parts[i] = fold(d.parts[i]);
        const int g = i < g_part_group.size() ? g_part_group[i] : 1;
        if (g < 0 || (g == 0 && mem1_out)) continue;   // not portable across processes: logged, not compared
        h[g] = (h[g] ^ d.parts[i]) * 0x100000001b3ull;
        m = (m ^ d.parts[i]) * 0x100000001b3ull;
    }
    // the card every peer mounted (0 until it is settled, before tick 0), in the master and "sim"
    w.parts.push_back(fold(g_card.hash));
    h[1] = (h[1] ^ g_card.hash) * 0x100000001b3ull;
    m = (m ^ g_card.hash) * 0x100000001b3ull;
    w.master = fold(m), w.mem1 = fold(h[0]), w.sim = fold(h[1]), w.gba = fold(h[2]);
    g_cached = w;
    g_cached_valid = true;
}

// The timeline: per tick the state BEFORE it runs (its digest) and the rows it ran with, as its last
// run (live or replayed) left them; printed once the tick is confirmed.
constexpr uint32_t kTl = 16384;   // a whole corpus scenario's ticks (~4 MB): a fork's tick stays printable at exit
struct TlEntry {
    uint32_t tick = UINT32_MAX;
    uint32_t field = 0;
    // the game's row at the boundary before the tick (runtime current_row(): the trace rows
    // before it were written by earlier ticks), so the end can name the trace rows its confirmed ticks made
    long long row = -1;
    Wire w;
    uint16_t rows[kMaxSeats] = {};
    bool has_rows = false;
};
TlEntry g_tl[kTl];
uint32_t g_tl_printed = 0;   // the next tick to print
uint64_t g_tl_lines = 0, g_tl_gaps = 0;

void maybe_dump(uint32_t tick);
// FFCC_NET_TRACE=LO:HI (diagnostics): every run of a tick in [LO, HI], live or replayed, logged as
// "TR" lines: the state before it (master, the wire parts, the gba group's parts) and then the rows it
// ran with (step()), so a timeline difference is traced to the run that made it
uint32_t g_trace_lo = 1, g_trace_hi = 0;
uint32_t g_slow_from = 0, g_slow_ms = 0, g_slow_count = UINT32_MAX;   // FFCC_NET_SLOW_FROM (step())
bool tracing(uint32_t tick) { return tick >= g_trace_lo && tick <= g_trace_hi; }
void tl_state(uint32_t tick) {   // at the boundary before `tick` runs
    maybe_dump(tick);
    TlEntry& e = g_tl[tick % kTl];
    if (e.tick != tick) e = TlEntry{}, e.tick = tick;
    e.field = ffcc::sim::field();
    e.row = ffcc::runtime::current_row();
    digest(e.w);
    // FFCC_NET_GBA_SECTIONS=1 (a diagnostic): each client's P4 sections at this boundary, to name what a gba
    // part's fork is (the last line of a tick is the run its TL line keeps)
    static const bool s_gs = env_on("FFCC_NET_GBA_SECTIONS");
    if (s_gs) logf("GS t=%u%s\n", tick, ffcc::state::gba_sections_text().c_str());
    if (tracing(tick)) {   // the gba_* parts by name (whether or not the session digest compares them)
        const auto& names = ffcc::state::part_names();
        std::string gp;
        for (size_t i = 0; i < e.w.parts.size() && i < names.size(); ++i) {
            if (names[i].compare(0, 4, "gba_")) continue;
            char b[24];
            std::snprintf(b, sizeof b, "%s%08x", gp.empty() ? "" : ",", e.w.parts[i]);
            gp += b;
        }
        logf("TR state t=%u f=%u m=%08x w=%08x,%08x,%08x gba=%s\n", tick, e.field, e.w.master, e.w.mem1, e.w.sim, e.w.gba,
             gp.c_str());
    }
}
void tl_rows(uint32_t tick) {
    TlEntry& e = g_tl[tick % kTl];
    if (e.tick != tick) e = TlEntry{}, e.tick = tick;
    std::memcpy(e.rows, g_rows, sizeof g_rows);
    e.has_rows = true;
}
bool g_tl_unconfirmed = false;   // at exit: the ticks past the watermark, as "TLU" lines
// The session's inputs and sync
// rows, recorded by default: FFCC_NET_RECORD_ROWS=1 (the front door's default, port/p6/netcli.cpp) logs every
// confirmed tick's rows, every seat's, as "NET rows t= f= row= rows=" lines, a line only when they changed from the
// last one logged (the first confirmed tick always): the session's inputs, by the tick they ran at (the same on every
// seat), with the field and the game's trace row beside them (the sync rows). Unconfirmed ticks (TLU) are never
// recorded. FFCC_NET_KEYS=ticks plays a seat's keys back from such a log (FFCC_NET_KEY_TICKS, tick_row()).
int g_record_rows = -1;
uint16_t g_recorded[kMaxSeats] = {};
bool g_recorded_any = false;
uint64_t g_rows_lines = 0;
void record_rows(const TlEntry& e) {
    if (g_record_rows < 0) g_record_rows = env_on("FFCC_NET_RECORD_ROWS") ? 1 : 0;
    if (!g_record_rows || g_tl_unconfirmed || !e.has_rows) return;
    if (g_recorded_any && !std::memcmp(g_recorded, e.rows, sizeof g_recorded)) return;
    std::memcpy(g_recorded, e.rows, sizeof g_recorded);
    g_recorded_any = true;
    char rows[8 * 5 + 1] = {};
    for (int i = 0, n = 0; i < g_slot_count && i < kMaxSeats; ++i)
        n += std::snprintf(rows + n, sizeof rows - n, "%s%04x", i ? "," : "", e.rows[i]);
    logf("NET rows t=%u f=%u row=%lld rows=%s\n", e.tick, e.field, (long long)e.row, rows);
    ++g_rows_lines;
}
void tl_flush(uint32_t confirmed) {   // every tick < `confirmed` whose state and rows are final
    for (; g_tl_printed < confirmed; ++g_tl_printed) {
        const TlEntry& e = g_tl[g_tl_printed % kTl];
        if (e.tick != g_tl_printed) {
            ++g_tl_gaps;
            continue;
        }
        record_rows(e);
        if (g_tl_printed % uint32_t(g_cfg.timeline_every)) continue;
        char rows[8 * 5 + 1] = {};
        for (int i = 0, n = 0; i < g_slot_count && i < kMaxSeats; ++i)
            n += std::snprintf(rows + n, sizeof rows - n, "%s%04x", i ? "," : "", e.has_rows ? e.rows[i] : 0xFFFF);
        std::string parts;
        for (size_t i = 0; i < e.w.parts.size(); ++i) {
            char b[12];
            std::snprintf(b, sizeof b, "%s%08x", i ? "," : "", e.w.parts[i]);
            parts += b;
        }
        logf("%s t=%u f=%u m=%08x w=%08x,%08x,%08x owed=%d rows=%s parts=%s\n", g_tl_unconfirmed ? "TLU" : "TL", e.tick,
             e.field, e.w.master, e.w.mem1, e.w.sim, e.w.gba, e.w.owed ? 1 : 0, rows, parts.c_str());
        ++g_tl_lines;
    }
}

// R6's tick-aligned screenshots: a capture row's picture is the presented frame of the tick being run
// when it was taken, possibly a predicted run a later episode corrects. The line names that tick, the
// digest it started from and the rows it ran with on this run, so the harness compares pictures only
// where both equal the confirmed timeline's ("equal where the digests are").
void on_capture(long long row) {
    const uint32_t tick = g_last_tick;
    const TlEntry& e = g_tl[tick % kTl];
    if (e.tick != tick) return;
    char rows[8 * 5 + 1] = {};
    for (int i = 0, n = 0; i < g_slot_count && i < kMaxSeats; ++i)
        n += std::snprintf(rows + n, sizeof rows - n, "%s%04x", i ? "," : "", e.has_rows ? e.rows[i] : 0xFFFF);
    logf("NET capture row=%lld t=%u f=%u m=%08x rows=%s replay=%d\n", row, tick, e.field, e.w.master, rows,
         ffcc::sim::quiet() ? 1 : 0);
}

// --- R5's plant ------------------------------------------------------------------------------------
bool g_planted = false;
// FFCC_NET_PLANT_GBA=TICK:CHAN:OFFSET:SEAT (the control of the GBA clients' compare): that seat
// alone flips one byte of native client CHAN's EWRAM at OFFSET before the first tick from TICK on
long long g_gplant_tick = -1;
int g_gplant_chan = 0;
unsigned g_gplant_off = 0;
bool g_gplanted = false;
}  // namespace
extern "C" int port_gba_plant_ewram_flip(int chan, unsigned offset);   // port/gba/backend.cpp
extern "C" void* ARGetStorageAddress(void);   // Aurora's lib/dolphin/AR.cpp (the ARAM buffer)
extern "C" unsigned int ARGetSize(void);
namespace {
uint32_t g_planted_tick = 0, g_gplanted_tick = 0;   // the ticks the plants were made at (plants_again)
bool g_replant = false, g_greplant = false;
void maybe_plant_gba(uint32_t tick) {
    if (g_gplanted || g_gplant_tick < 0 || tick < uint64_t(g_gplant_tick) || port_irq_rb_pending()) return;
    g_gplanted = true;
    g_gplanted_tick = tick;
    const int ok = port_gba_plant_ewram_flip(g_gplant_chan, g_gplant_off);
    invalidate();
    logf("NET PLANT GBA t=%u f=%u chan=%d ewram+%x %s\n", tick, ffcc::sim::field(), g_gplant_chan, g_gplant_off,
         ok ? "flipped" : "NO CLIENT");
}
// a plant is part of this seat's run of its tick, live or replayed. A rollback restore to a
// snapshot from before the planted tick erased it (R5's 4-peer session in the soak: seat 3 took 2 episodes and a
// load after its flip at 1200, and no digest ever differed: "partition None"), so a restore that goes back past it
// re-arms it, and the replay flips it again before that tick runs (step). FFCC_NET_REPLANT=0: the old one-shot (control).
void plant_flip() {
    volatile uint8_t* p = reinterpret_cast<volatile uint8_t*>(uintptr_t(g_cfg.plant_addr));
    *p = uint8_t(*p ^ 0x01);
    invalidate();
}
// R5's plant under a restore, its premise made by the plant, not by the link's timing. The case
// needs a restore to a tick before the plant made after it; it once hung on a race: the last
// forced tick before the plant (1199) was deferred by the driver (cushion_rebuild after 1198's episode) to the seat's
// next row, 1200, outside FFCC_NET_INJECT_TICKS's window, so nothing was mispredicted at 1199, every correction came
// before the plant, and the one-shot control's plant survived. FFCC_NET_PLANT_UNDER_RESTORE=1: the plant is made at the
// first tick from T on at which a forced misprediction this seat ran (its invented row, corrupted) is still owed its
// correction: that correction restores the mispredicted tick, before the plant, and comes after it by construction.
// Read from the driver's own injector lines (recomp-net patches 0001, 0003, 0006: armed at the tick it is for, then made
// unless a "deferred" or "cancelled" line follows); past the window with none owed the plant is made anyway, logged
// "the premise not met" (the harness's net_tests.replant_report repeats such a session, never judges it)
long long g_inj_armed = -1, g_inj_owed = -1;
void inject_heard(const char* line) {   // h_log: the driver's injector lines
    unsigned slot = 0, sim = 0;
    const char* p = std::strstr(line, "rbe: forced late row slot=");
    if (p && std::sscanf(p, "rbe: forced late row slot=%u sim=%u", &slot, &sim) == 2)
        g_inj_armed = (long long)g_base + sim;
    else if (std::strstr(line, "rbe: injected mispredict deferred") || std::strstr(line, "rbe: injected mispredict cancelled"))
        g_inj_armed = -1;
}
void inject_ran(uint32_t tick) {   // a live tick ran: an injection armed for it was made
    if (g_inj_armed < 0 || uint32_t(g_inj_armed) != tick) return;
    g_inj_armed = -1;
    if (g_inj_owed < 0) g_inj_owed = tick;
    if (g_cfg.plant_under) logf("NET inject ran t=%u (a forced misprediction: its correction owed)\n", tick);
}
void inject_restored(uint32_t tick) {   // a restore to `tick`: the owed correction at or after it is being made
    if (g_inj_owed >= 0 && tick <= uint32_t(g_inj_owed)) g_inj_owed = -1;
}
void maybe_plant(uint32_t tick) {
    maybe_plant_gba(tick);
    // at the first tick from T on with no completion owed (MEM1 is in that tick's digest)
    if (g_planted || g_cfg.plant_tick < 0 || tick < uint32_t(g_cfg.plant_tick) || port_irq_rb_pending()) return;
    const bool owed = g_inj_owed >= 0 && uint32_t(g_inj_owed) < tick;
    if (g_cfg.plant_under && !owed) {
        if (g_cfg.inject_to >= 0 && (long long)tick <= g_cfg.inject_to + 1) return;   // the window may force one yet
        logf("NET PLANT under a restore: no forced misprediction owed at tick %u (the injector's window %lld-%lld past): "
             "the premise not met\n", tick, g_cfg.inject_from, g_cfg.inject_to);
    }
    plant_flip();
    g_planted = true;
    g_planted_tick = tick;
    if (g_cfg.plant_under && owed)
        logf("NET PLANT t=%u f=%u addr=%08x (a correction owed from tick %lld)\n", tick, ffcc::sim::field(), g_cfg.plant_addr,
             g_inj_owed);
    else
        logf("NET PLANT t=%u f=%u addr=%08x\n", tick, ffcc::sim::field(), g_cfg.plant_addr);
}
// a restore to `tick` (the state before it runs): a plant made at a later tick is gone from that state
void plants_restored(uint32_t tick) {
    static const bool on = env_int("FFCC_NET_REPLANT", 1) != 0;
    if (!on) return;
    if (g_planted && tick < g_planted_tick) g_replant = true;
    if (g_gplanted && tick < g_gplanted_tick) g_greplant = true;
}
// before tick `tick` runs (live or replayed): a plant the restore erased, made again at its tick
void plants_again(uint32_t tick) {
    if (g_replant && tick == g_planted_tick) {
        plant_flip();
        g_replant = false;
        logf("NET PLANT again t=%u f=%u addr=%08x (a restore before it had erased it)\n", tick, ffcc::sim::field(),
             g_cfg.plant_addr);
    }
    if (g_greplant && tick == g_gplanted_tick) {
        const int ok = port_gba_plant_ewram_flip(g_gplant_chan, g_gplant_off);
        g_greplant = false;
        logf("NET PLANT GBA again t=%u chan=%d ewram+%x %s\n", tick, g_gplant_chan, g_gplant_off, ok ? "flipped" : "NO CLIENT");
    }
}

// FFCC_NET_DUMP=T:PATH (a diagnostic): MEM1 as it stands before tick T, written raw to PATH, so two
// peers' bytes can be compared where their digests differ; ARAM beside it to PATH.aram.
void maybe_dump(uint32_t tick) {
    static long long at = -2;
    static std::string path;
    if (at == -2) {
        at = -1;
        if (const char* d = env("FFCC_NET_DUMP")) {
            const char* colon = std::strchr(d, ':');
            if (colon) at = std::atoll(d), path = colon + 1;
        }
    }
    if (at < 0 || tick != uint32_t(at)) return;
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(reinterpret_cast<const void*>(uintptr_t(0x80000000u)), 1, 24u << 20, f);
        std::fclose(f);
        if (void* ar = ARGetStorageAddress())
            if (FILE* g = std::fopen((path + ".aram").c_str(), "wb")) {
                std::fwrite(ar, 1, ARGetSize(), g);
                std::fclose(g);
            }
        ffcc::state::dump_symbols((path + ".syms").c_str());
        logf("NET dump t=%u f=%u %s\n", tick, ffcc::sim::field(), path.c_str());
    }
    at = -1;
}

// FFCC_NET_END_STALL=MS[:FRAMES] (R5's "end" cases): once, after the first live tick that leaves at most
// FRAMES (default 0) game frames before FFCC_ROWS ends the run, this seat stops MS: a seat that has sealed its rows
// to the end (its input tip runs a delay and the driver's runway ahead of its sim) and stalls before running its last
// ticks. A peer that judged it at the end from that tip left, and this seat, waking to its BYE, stopped "a peer left".
// wall: a plant's delay, not a bound
}  // namespace
extern "C" long long port_rows_left(void);   // port/main.cpp
namespace {
void join_after(const char* spec);   // the plants' anchor, below
void maybe_end_stall(uint32_t tick, bool replay) {
    static long long ms = -2, frames = 0;
    if (ms == -2) {
        long long m = 0, f = 0;
        const char* p = env("FFCC_NET_END_STALL");
        const int n = p ? std::sscanf(p, "%lld:%lld", &m, &f) : 0;
        ms = n >= 1 && m > 0 ? m : -1, frames = n >= 2 ? f : 0;
    }
    if (ms < 0 || replay) return;
    const long long left = port_rows_left();
    if (left < 0 || left > frames) return;
    logf("NET end stall plant: %lld ms after tick %u (%lld game frames left; this seat's tip %u)\n", ms, tick, left,
         g_local_tip);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    ms = -1;
}

// --- one step ---------------------------------------------------------------------------------------
uint32_t g_stepped_ms = 0;   // when the last tick ended (go_on_alone: how long the game stood)
uint32_t g_ran_to = 0;       // one past the highest tick ever run here (come_to: what is run again)
void step(uint32_t tick, bool replay) {
    plants_again(tick);   // a plant a restore erased, before its tick runs (when no snapshot of it was made)
    SimInputs in;
    in.field = ffcc::sim::field();
    const int64_t now = port_vtime_since_boot();
    for (int s = 0; s < g_slot_count && s < kSimSeats; ++s) {
        // a seat whose channel holds no GBA (the game reads "no controller"); seats 4-7 are players 5-8's
        // GBAs (channels 4-7: max_players 8 and GBA ports 5-8)
        if (!port_gba_chan_present(s)) continue;
        in.n[s] = 1;
        in.ev[s][0] = SimKeyEvent{now, uint16_t(g_rows[s] & kSeatKeys)};
        in.cmd[s] = int8_t(int((g_rows[s] >> 10) & 0xF) - 1);   // the command slot whose button is held, -1 = none
    }
    if (tracing(tick)) {
        char rows[8 * 5 + 1] = {};
        for (int i = 0, n = 0; i < g_slot_count && i < kMaxSeats; ++i)
            n += std::snprintf(rows + n, sizeof rows - n, "%s%04x", i ? "," : "", g_rows[i]);
        logf("TR run t=%u f=%u rp=%d now=%lld rows=%s\n", tick, in.field, replay ? 1 : 0, (long long)now, rows);
    }
    ffcc::sim::set_replaying(replay);
    ffcc::sim::set_caller("live");
    invalidate();
    port_sim_step(&in);   // back at the next boundary
    invalidate();
    replay ? ++g_replayed : ++g_live;
    if (tick >= g_ran_to) g_ran_to = tick + 1;
    g_stepped_ms = rbe_mono_ms();
    // FFCC_NET_SLOW_FROM=TICK:MS (the linger's control): from TICK on this seat spends MS more on
    // every live tick, as a slow peer would (a CPU-rendered Linux seat under load: hundreds of ms a field);
    // TICK:MS:N: N live ticks only, a hitch (one long field: a shader compile, a loaded disk)
    if (g_slow_ms && !replay && tick >= g_slow_from && tick - g_slow_from < g_slow_count) {
        // the class: FFCC_NET_SLOW_AFTER=PATH|TEXT starts the plant's first sleep once another
        // seat's log holds TEXT (join_after), so a bound that runs on that seat's clock is outlasted however late that
        // seat came. R5's slow tick-0 control: the host's 4 s boot-digest bound starts when the host reaches its gate,
        // and a host more than 2 s behind seat 1 met seat 1's digest inside it (not caught, nothing wrong)
        static bool anchored = false;
        if (!anchored) {
            anchored = true;
            if (const char* sa = env("FFCC_NET_SLOW_AFTER")) join_after(sa);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(g_slow_ms));
    }
    maybe_end_stall(tick, replay);
}

void wait_a_little() {
    // the game thread loops here by design (the peers' inputs, the start): progress for FFCC_WATCHDOG
    ffcc::debug::alive();
    if (g_session) rnet_session_wait_recv(g_session, 2);
}

// a gap between this seat's pumps longer than this is this seat's own stall
// wall: what counts as this seat's own stall (it only restarts the peers' silence clock), not a bound anything fails on
constexpr uint32_t kSelfStallMs = 2000;
// Every pump of the session. After a stall of this seat's own (the gap since its last pump), the peers' silence
// clock restarts from now: what they sent meanwhile was read just now, and what they did not send they could not
// (a bound starts when the awaited party can answer). Measured (4 seats under
// `loadgen.py --cpus 16 --disk 2 --mb 128`): every seat stalled ~23 s at once (a starved page-in), and the first
// to wake found its peers 23 s silent and ended the session ("a peer left or went silent for 15 s"), as each of
// the others then did. A peer that is really gone is still caught, silent_s after this seat woke.
// FFCC_NET_SELF_STALL_TOUCH=0 is the control (the old clock).
// a self stall says what this seat and the machine did meanwhile. Each pump reads the host
// counters (ffcc::debug::host_counters, a few system calls); a stall's line "NET self stall host:" gives its wall span
// (UTC ms, comparable across the seats: tools/p6/net_tests.py's stall_report finds the stalls every seat shared), the
// game thread's CPU over it (a thread that ran was busy, not paused), the process's page faults and I/O, the
// machine's CPU busy share over it, and memory at its end. Measured before: eight seats' stalls at 00662cc were
// dated by their sim ticks alone, and what paused them was unknown.
ffcc::debug::HostCounters g_pump_hc{};
// ... and the episode-control datagrams a full queue refused (recomp-net counts them, patch 0019/0024), dated: a refusal
// is read at the pump that made it, so the harness tells refusals in a stall's aftermath from the rest
uint32_t g_ctrl_dropped_seen = 0;
// For judging a real session
// from its log afterwards: every FFCC_NET_STATS_MS (default 5,000;
// 0: off) of wall time, one "NET stats" line: where the session is (sim tick, field, confirmed through), its delay D and
// the driver's round-trip estimate, each other seat's input lead (its newest row's wire tick less ours) and silence
// (ms since its last datagram), the episodes, replayed ticks, invented rows and the admission's stall time so far, the
// datagrams this seat received and sent over the stretch (recomp-net patch 0025 counts the sends) and the machine over
// it (the game thread's CPU, every CPU's busy share, memory available).
struct StatsMark {
    unsigned long long wall_ms = 0, thread_cpu_ms = 0, sys_busy_ms = 0, sys_total_ms = 0;
    uint64_t tx = 0, tx_bytes = 0, resim = 0, stall_ms = 0;
    uint32_t rx = 0, field = 0, episodes = 0;   // rx: recomp-net's 32-bit count (the difference wraps with it)
} g_stats_mark;
uint32_t g_stats_every_ms = 0, g_stats_last_ms = 0;
void stats_line(const ffcc::debug::HostCounters& hc, uint32_t now) {
    if (!g_stats_every_ms || !g_session || (g_stats_last_ms && now - g_stats_last_ms < g_stats_every_ms)) return;
    const bool first = !g_stats_last_ms;
    g_stats_last_ms = now | 1u;
    RNetSessionStats st{};
    rnet_session_get_stats(g_session, &st);
    rnet_u64 tx = 0, txb = 0;
    rnet_session_tx_stats(g_session, &tx, &txb);
    const uint32_t sim = sim_now();
    const uint32_t field = ffcc::sim::field();
    const uint32_t eps = g_drv ? rnet_rb_driver_episode_count(g_drv) : 0u;
    const uint64_t resim = g_drv ? rnet_rb_driver_resim_ticks(g_drv) : 0u;
    StatsMark& m = g_stats_mark;
    const double span_s = first || hc.wall_ms <= m.wall_ms ? 0.0 : double(hc.wall_ms - m.wall_ms) / 1000.0;
    std::string seats;
    for (int s = 0; s < g_slot_count && s < kMaxSeats; ++s) {
        if (s == g_local_slot || absent(s)) continue;
        rnet_u32 tip = 0;
        const bool has = rnet_session_remote_tip(g_session, s, &tip) != 0;
        const rnet_u64 age = rnet_session_peer_rx_age_ms(g_session, s);
        char b[64];
        std::snprintf(b, sizeof b, "%s%d:%lld:%lld", seats.empty() ? "" : ",", s,
                      has ? (long long)(g_base + tip) - (long long)sim : -9999LL, age == RNET_PEER_RX_NEVER ? -1LL : (long long)age);
        seats += b;
    }
    const unsigned long long busy = hc.sys_busy_ms - m.sys_busy_ms, total = hc.sys_total_ms - m.sys_total_ms;
    const ffcc::debug::HostMemory mem = ffcc::debug::host_memory();
    logf("NET stats wall=%llu span_s=%.1f t=%u f=%u fields=%u confirmed=%u mode=%s D=%u rtt_ms=%u episodes=%u (+%u) "
         "replayed=%llu (+%llu) invents=%u stall_ms=%llu (+%llu) self_stalls=%u rx=%llu (+%llu) tx=%llu (+%llu, %llu KB) "
         "seats=%s cpu_ms=%llu busy_pct=%llu avail_mb=%llu load_pct=%u link_ms=%u\n",
         hc.wall_ms, span_s, sim, field, first ? 0u : field - m.field,
         g_drv ? drv_confirmed() : sim, g_cfg.rollback ? "rollback" : "delay",
         unsigned(rnet_session_committed_delay(g_session)), g_drv ? rnet_rb_driver_rtt_estimate_ms(g_drv) : 0u, eps,
         first ? 0u : eps - m.episodes, (unsigned long long)resim, first ? 0ull : (unsigned long long)(resim - m.resim),
         g_drv ? rnet_rb_driver_invent_count(g_drv) : 0u, (unsigned long long)g_stall_ms,
         first ? 0ull : (unsigned long long)(g_stall_ms - m.stall_ms), g_self_stalls, (unsigned long long)st.packets_rx,
         first ? 0ull : (unsigned long long)uint32_t(st.packets_rx - m.rx), (unsigned long long)tx,
         first ? 0ull : (unsigned long long)(tx - m.tx), first ? 0ull : (unsigned long long)((txb - m.tx_bytes) >> 10),
         seats.empty() ? "-" : seats.c_str(), first ? 0ull : hc.thread_cpu_ms - m.thread_cpu_ms,
         !first && total ? busy * 100 / total : 0ull, mem.avail_mb, mem.load_pct,
         unsigned(rnet_session_link_rtt_ms(g_session)));
    m.wall_ms = hc.wall_ms, m.thread_cpu_ms = hc.thread_cpu_ms, m.sys_busy_ms = hc.sys_busy_ms;
    m.sys_total_ms = hc.sys_total_ms, m.rx = st.packets_rx, m.tx = tx, m.tx_bytes = txb, m.resim = resim;
    m.stall_ms = g_stall_ms, m.field = field, m.episodes = eps;
}
// The gap is from the end of one pump to the end of the next: a stall that fell inside a pump (the machine
// paused the process mid-pump) is the seat's as much as one between pumps. Measured: in D5d's every-seat control (all
// eight seats suspended 10 s together) seats 0 and 6, the hub among them, logged no stall when the gap was counted
// from the pump's start: their suspension fell inside a pump (the hub relays for seven seats in each)
// The host with a seat that no longer answers: what it still sends to a closed port comes back, on Windows, as an
// error on the next receive, and the library ends a pass over the socket at the first one. One such error per send
// held the other players' rows back until the game stood still, so the rest of the socket is read here, without
// sending this seat's own rows again. (The library learns a seat's address before it looks at the session's id, so a late
// datagram of a seat already dropped is enough to bring that address back.)
bool can_regroup();
void pump_past_errors() {
    if (g_cfg.seat != 0 || !can_regroup()) return;
    bool quiet = g_absent != 0;
    for (int s = 1; s < g_cfg.seats && !quiet; ++s) quiet = rnet_session_peer_rx_age_ms(g_session, s) > 500;
    if (!quiet || !rnet_session_wait_recv(g_session, 0)) return;
    rnet_session_set_input_send_suppress(g_session, 1);
    for (int i = 0; i < 512 && rnet_session_wait_recv(g_session, 0); ++i) rnet_session_pump(g_session);
    rnet_session_set_input_send_suppress(g_session, 0);
}
void pump() {
    rnet_session_pump(g_session);
    pump_past_errors();
    const uint32_t after = rbe_mono_ms();
    const uint32_t gap = g_last_pump_ms ? after - g_last_pump_ms : 0;
    const ffcc::debug::HostCounters hc = ffcc::debug::host_counters();
    g_last_pump_ms = after;
    if (gap > g_self_gap_max_ms) g_self_gap_max_ms = gap;
    if (gap > kSelfStallMs) {
        ++g_self_stalls;
        g_self_resumed_ms = g_last_pump_ms | 1u;
        static const bool touch = env_int("FFCC_NET_SELF_STALL_TOUCH", 1) != 0;
        if (touch) rnet_session_touch_peer_liveness(g_session);
        logf("NET self stall %u ms (this seat's own: no pump meanwhile) at sim %u f=%u%s\n", gap,
             sim_now(), ffcc::sim::field(),
             touch ? "; the peers' silence clock restarts" : "");
        const ffcc::debug::HostCounters& a = g_pump_hc;   // read at the end of the pump before the gap
        const ffcc::debug::HostMemory m = ffcc::debug::host_memory();
        const unsigned long long total = hc.sys_total_ms - a.sys_total_ms, busy = hc.sys_busy_ms - a.sys_busy_ms;
        logf("NET self stall host: wall %llu-%llu thread_cpu_ms %llu faults %llu io_kb %llu sys_busy_pct %llu "
             "avail_mb %llu load_pct %u commit_mb %llu of %llu hard_faults %llu\n",
             hc.wall_ms - gap, hc.wall_ms, a.wall_ms ? hc.thread_cpu_ms - a.thread_cpu_ms : 0ull,
             a.wall_ms ? hc.proc_faults - a.proc_faults : 0ull, a.wall_ms ? (hc.proc_io - a.proc_io) >> 10 : 0ull,
             a.wall_ms && total ? busy * 100 / total : 0ull, m.avail_mb, m.load_pct, m.commit_mb, m.commit_limit_mb,
             m.hard_faults);
    }
    g_pump_hc = hc;
    stats_line(hc, after);   // every FFCC_NET_STATS_MS
    if (const uint32_t d = rnet_session_rb_ctrl_dropped(g_session); d != g_ctrl_dropped_seen) {
        logf("NET episode wire refused %u (%u this session) at sim %u wall %llu\n", d - g_ctrl_dropped_seen, d,
             sim_now(), hc.wall_ms);
        g_ctrl_dropped_seen = d;
    }
}

// FFCC_NET_SELF_STALL_PLANT=TICK:MS (R5's "self_stall"): once, at sim >= TICK, waiting for a peer that has been
// silent >= 500 ms (it stopped first), this seat stops MS without pumping: its own stall began after its peers'
// last datagram, as the seat that ended the loaded sessions' stall did (the old clock then counts the peers silent
// for the whole of this seat's own stall; a datagram that arrived while it slept would be read, and stamped, at its
// wake). wall: a plant's delay, not a bound
void maybe_self_stall_plant(uint32_t sim) {
    static long long tick = -2;
    static int ms = 0;
    if (tick == -2) {
        unsigned t = 0, m = 0;
        const char* p = env("FFCC_NET_SELF_STALL_PLANT");
        tick = p && std::sscanf(p, "%u:%u", &t, &m) == 2 ? (long long)t : -1;
        ms = int(m);
    }
    if (tick < 0 || sim < uint64_t(tick) || !g_session) return;
    for (int s = 0; s < g_cfg.seats; ++s) {
        if (s == g_cfg.seat) continue;
        const rnet_u64 age = rnet_session_peer_rx_age_ms(g_session, s);
        if (age != RNET_PEER_RX_NEVER && age < 500) return;
    }
    tick = -1;
    logf("NET self stall plant: %d ms at sim %u (the peers silent >= 500 ms)\n", ms, sim);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// delay mode's END markers (recomp-net patch 0017), read by delay_read_ends (below) in play and at the end
uint32_t g_end_mask = 0;               // seats whose END marker is in
uint32_t g_end_tick[kMaxSeats] = {};   // ... and the last tick each said it ran

// keep playing on a drop: the host plays on when no other player is left, because they left,
// went silent, or their game stopped matching (the host's copy is the session's). FFCC_NET_KEEP_PLAYING=1 (netcli sets it);
// 0: the session ends there, as before.
bool g_alone = false;
bool keep_playing() {
    static const bool on = env_on("FFCC_NET_KEEP_PLAYING");
    return on && g_running_seen && g_cfg.seat == 0 && !g_cfg.spectator;
}
[[noreturn]] void go_on_alone(const char* why, const std::string& who, bool left);   // below run_rollback

// ... and with 3 or 4 seats the players who are left go on together (regroup_host, regroup_guest). Every seat's answer
// comes from the session's configuration (a host that relays to a spectator it wasn't told of ends the session, and its
// goodbye ends the guests' wait for its word). Five seats and more, a spectator,
// delay mode and a harness's coordinated stop keep the old end (the host's row has room for two followers, a spectator
// has no way back into a new session, and delay mode has no snapshot to come back to the host's tick with).
constexpr int kRegroupSeats = 4;
bool can_regroup() {
    static const bool on = env_on("FFCC_NET_KEEP_PLAYING");
    return on && g_running_seen && !g_alone && g_drv && g_cfg.hub && !g_cfg.spectator && !g_cfg.spectators &&
           g_cfg.seats > 2 && g_cfg.seats <= kRegroupSeats && g_cfg.quiesce_at < 0 &&
           !(g_cfg.seat == 0 && rnet_session_observers_seen(g_session));
}
void regroup_host(uint32_t gone, uint32_t wrong, const char* why);   // below go_on_alone
// A guest that finds another guest gone, or the confirmed states apart, waits this long for the host's word about it
// (the host sees the same within a second or two); after it, the session ends as before
// wall: a bound on the host's word, not on play (the guest's game runs on, or stands on the missing rows, meanwhile)
uint32_t g_word_since = 0, g_word_fork_since = 0;
bool word_due(uint32_t* since, const char* what) {
    static const uint32_t word_ms = uint32_t(std::max(0, env_int("FFCC_NET_WORD_MS", 20000)));
    const uint32_t now = rbe_mono_ms();
    if (!*since) *since = now ? now : 1u, logf("NET waits for the host's word: %s\n", what);
    return now - *since < word_ms;
}
// wall: check_peers' silence rule, for the end's linger and a regroup too (a seat silent that long has left)
uint64_t silent_after_ms() {
    static const int silent_s = std::max(1, env_int("FFCC_NET_SILENT_S", 15));
    return uint64_t(silent_s) * 1000u;
}
// "Player 3", "Player 3 and player 4"
std::string player_names(uint32_t seats) {
    std::string t;
    for (int s = 0; s < kMaxSeats; ++s)
        if ((seats >> s) & 1u) t += (t.empty() ? "Player " : " and player ") + std::to_string(s + 1);
    return t;
}

// A peer that sends nothing for FFCC_NET_SILENT_S (default 15 s; was 5) has left. A peer pumps the network
// only between fields, so one long field (a pipeline compiled on a CPU Vulkan, a machine under load) is
// silence to the others: measured mixed and Linux-only sessions stopped at tick 5-22 by a 5 s limit
// (2 of 6 starts) that ran 3,000+ ticks clean otherwise
void check_peers(uint32_t tick) {
    if (!g_session || !g_running_seen || g_alone) return;
    // the plant at the verdict every wait loop reaches: it sat in the admission stall's loop only, so a seat
    // waiting in another one (the load hold, at tick 300 of a launcher's mp2_dungeon session) never planted its stall,
    // and R6's case ended "went silent" with seat 0's plant unused
    maybe_self_stall_plant(tick);
    // a verdict on the peers' silence only right after reading the socket: when this seat itself was away
    // since its last pump (its stall fell between that pump and here: R5's self_stall plant measured it, the old order
    // ended the session "seat 1 20525 ms" with this seat's own 20 s unseen), pump now (it counts the gap and restarts
    // the clock)
    if (rbe_mono_ms() - g_last_pump_ms > kSelfStallMs) pump();
    // wall: a peer's silence, raised from 5 s for load (above); a seat stalled 15 s in one field is
    // past what a loaded machine was measured to do (the review);
    // counted from this seat's own last stall (pump())
    static const int silent_s = std::max(1, env_int("FFCC_NET_SILENT_S", 15));
    // per seat: recomp-net's aggregate answer counts any seat's traffic as everyone's, so at 3+ seats a
    // seat gone silent never tripped it while the others talked (measured: 4 seats under load, seat 3 ended "went
    // silent" and the 3 others waited at sim 1933 for its rows until the harness stopped them 120 s later)
    static const bool per_seat = env_int("FFCC_NET_SILENT_PER_SEAT", 1) != 0;
    const bool regroups = can_regroup();
    const rnet_u32 gone = per_seat || regroups ? rnet_session_disconnected_peers(g_session, uint32_t(silent_s) * 1000u) : 0u;
    if (!gone) g_word_since = 0;
    if (gone || (!regroups && rnet_session_peer_disconnected(g_session, uint32_t(silent_s) * 1000u))) {
        // a guest: another guest is gone, and the host will say how the session goes on
        if (regroups && g_cfg.seat != 0 && !(gone & 1u) && word_due(&g_word_since, (player_names(gone) + " is gone").c_str()))
            return;
        // which seat, how long each was silent, and this seat's own longest stall: the log names the
        // stalled party (before, "a peer" on every seat left it unknown which one had stopped)
        std::string ages;
        for (int s = 0; s < g_cfg.seats; ++s) {
            if (s == g_cfg.seat || absent(s)) continue;
            const rnet_u64 age = rnet_session_peer_rx_age_ms(g_session, s);
            char b[64];
            std::snprintf(b, sizeof b, "%sseat %d %s", ages.empty() ? "" : ", ", s,
                          age == RNET_PEER_RX_NEVER ? "never heard" : (std::to_string(age) + " ms").c_str());
            ages += b;
        }
        logf("NET silent peers: %s; this seat's longest own stall %u ms (%u over %u ms)\n", ages.c_str(),
             g_self_gap_max_ms, g_self_stalls, kSelfStallMs);
        // which seat left (its BYE) and which went silent, whether it had run its last tick first (its END
        // marker), and, in delay mode, what this seat's admission waited for: a seat the others left behind at the end
        // says so ("seat 0 left after its last tick 7535; this seat waited at tick 7535: wait_confirm")
        std::string who, quit;
        bool only_quits = true;   // every one of them said goodbye (its BYE), none before its own end or gone silent
        for (int s = 0; s < g_cfg.seats; ++s) {
            if (s == g_cfg.seat || !rnet_session_peer_slot_disconnected(g_session, s, uint32_t(silent_s) * 1000u)) continue;
            uint32_t last = 0;
            const bool ended = g_drv ? rnet_rb_driver_peer_ended(g_drv, s, &last) != 0
                                     : s < kMaxSeats && ((g_end_mask >> s) & 1u) != 0;
            if (!g_drv && ended) last = g_end_tick[s];
            last += g_base;
            if (!rnet_session_peer_gone(g_session, s) || ended) only_quits = false;
            quit += (quit.empty() ? "Player " : " and player ") + std::to_string(s + 1);
            who += (who.empty() ? "" : ", ") + std::string("seat ") + std::to_string(s) +
                   (rnet_session_peer_gone(g_session, s) ? " left" : " silent") +
                   (ended ? " after its last tick " + std::to_string(last) : std::string());
        }
        if (!g_drv) who += std::string(who.empty() ? "" : "; ") + "this seat waited at tick " + std::to_string(tick) +
                           ": " + rnet_admit_stall_name(rnet_session_last_stall(g_session));
        char why[384];
        std::snprintf(why, sizeof why, "a peer left or went silent for %d s at tick %u (%s)", silent_s, tick, who.c_str());
        // for a spectator the players leaving is the session's end, not a failure
        if (g_cfg.spectator && g_end_hook) {
            logf("NET spectator: the session is over (%s)\n", why);
            say("the players left: the session is over (tick %u)", tick);
            ffcc::status::set("net_spectator_end", why);
            g_end_hook("session_over");
        }
        if (keep_playing()) {
            bool nobody = true;
            for (int s = 0; s < g_cfg.seats; ++s)
                nobody &= s == g_cfg.seat || absent(s) || rnet_session_peer_slot_disconnected(g_session, s, uint32_t(silent_s) * 1000u) != 0;
            if (nobody) go_on_alone(why, quit, true);
            if (regroups) {
                regroup_host(gone, 0, why);
                return;
            }
        }
        // a guest the host's game no longer matched is told so, whichever of the two noticed first
        if (g_drv && g_cfg.seat != 0 && rnet_session_peer_gone(g_session, 0)) {
            const uint32_t conf = drv_confirmed();
            if (conf != UINT32_MAX && drv_sim() > conf + 160) fail_desync(conf + 1, "the host stopped at a different game");
        }
        if (only_quits && !quit.empty())
            fail(why, (quit + " left the game, so the online session has ended.").c_str());
        fail(why);
    }
}

// --- the end's messages in delay mode ------------------------------------------------
// The END markers (recomp-net patch 0017: "I ran my last tick") are a delay session's only episode-control datagrams.
// A seat still admitting ticks while the others are at their end reads them too: before, only the end's linger did, so
// a seat stalled short of the end let its queue fill (measured, R7 4p-60ms-2loss at 61a7f58: 26,624 "RB_SYNC dropped"
// on the seat stalled one tick short) and could not say whom it waited behind. (g_end_mask: above check_peers.)
void delay_read_ends() {
    rnet_u32 epoch, a, b, c;
    rnet_u8 slot, op, flags;
    while (rnet_session_take_rb_sync(g_session, &epoch, &a, &b, &c, &slot, &op, &flags)) {
        const int from = rnet_session_rb_last_take_from(g_session);
        if (op == RNET_RB_SYNC_OP_END && from >= 0 && from < kMaxSeats && !(g_end_mask & (1u << from))) {
            g_end_mask |= 1u << from;
            g_end_tick[from] = a;
            logf("NET end: seat %d ran its last tick (%u)\n", from, a);
        }
    }
}
// The seats at their end, said once while this seat waits short of it: whom it waits behind and why (its admission's
// last stall reason), so a seat stuck one tick short is named by its own log
void say_waits_behind_ends(uint32_t tick) {
    static uint32_t said = 0;
    if (!g_end_mask || g_end_mask == said) return;
    said = g_end_mask;
    std::string who;
    for (int s = 0; s < kMaxSeats; ++s)
        if (g_end_mask & (1u << s)) who += " seat " + std::to_string(s) + " (" + std::to_string(g_end_tick[s]) + ")";
    logf("NET end: this seat waits at tick %u (admission: %s) while these seats are at their end:%s\n", tick,
         rnet_admit_stall_name(rnet_session_last_stall(g_session)), who.c_str());
}

// FFCC_NET_PLANT_CONFIRM_HOLD=SEAT[:FRAMES] (R7's "confirm_hold" case): once a live tick leaves at
// most FRAMES (default 2) game frames before FFCC_ROWS ends the run, that seat sends its input confirm for a tick only
// once it has run that tick (recomp-net patch 0022's hold): the others then run each tick just after it, and play goes
// on, but its last tick's confirm is never sent in play, as R7's 4p-60ms-2loss lost one at the end: only its end's
// serve (rnet_session_serve_end) can send it. 2 frames: the confirms already sent when it arms reach a delay (2 ticks)
// past it, and the last frames hold more ticks than that (measured, mp4_field at 600 rows: armed at 1787, last 1793).
int g_hold_seat = -2;
long long g_hold_frames = 2;
bool g_hold_armed = false;
void maybe_confirm_hold(uint32_t tick) {
    if (g_hold_seat == -2) {
        int seat = -1;
        long long frames = 2;
        const char* p = env("FFCC_NET_PLANT_CONFIRM_HOLD");
        const int n = p ? std::sscanf(p, "%d:%lld", &seat, &frames) : 0;
        g_hold_seat = n >= 1 ? seat : -1;
        if (n >= 2) g_hold_frames = frames;
    }
    if (g_hold_seat != g_cfg.seat || g_hold_armed) return;
    const long long left = port_rows_left();
    if (left < 0 || left > g_hold_frames) return;
    g_hold_armed = true;
    rnet_session_set_confirm_hold(g_session, tick + 1);
    logf("NET PLANT confirm hold: this seat's input confirm for each tick from %u on sent only once it has run it "
         "(%lld game frames left)\n", tick + 1, left);
}

// --- delay-sync: lockstep admission, no snapshot ------------------------------------------------
[[noreturn]] void run_delay() {
    uint32_t stall_since = 0;
    for (;;) {
        pump();
        delay_read_ends();   // the END markers read while playing too
        const uint32_t tick = rnet_session_sim_tick(g_session);
        if (!card_barrier() || !rnet_session_try_admit(g_session, tick)) {
            uint32_t a, b;
            if (rnet_session_input_desync(g_session, &a, nullptr, &b)) {
                char why[96];
                std::snprintf(why, sizeof why, "input desync at tick %u", a);
                fail(why);
            }
            if (!stall_since) stall_since = rbe_mono_ms();
            if (!g_running_seen && waited_too_long(stall_since)) fail("no peer within FFCC_NET_WAIT_S");
            if (!g_running_seen) waiting(stall_since, g_cfg.seat == 0 ? "the other players" : "the host and the others");
            if (g_running_seen) say_waits_behind_ends(tick);
            check_peers(tick);
            wait_a_little();
            continue;
        }
        if (stall_since) g_stall_ms += rbe_mono_ms() - stall_since, stall_since = 0;
        if (!g_running_seen) {
            g_running_seen = true;
            wait_over();
            host_settings_notice();
            logf("NET running t=%u f=%u\n", tick, ffcc::sim::field());
            say("everyone is in: the game runs (seat %d of %d)", g_cfg.seat, g_cfg.seats);
        }
        maybe_plant(tick);
        tl_state(tick);
        tl_rows(tick);
        ffcc::ach::net_tick(tick, g_rows, g_slot_count);   // the frames it runs, under it
        step(tick, false);
        maybe_confirm_hold(tick);   // the plant (nothing unless FFCC_NET_PLANT_CONFIRM_HOLD names this seat)
        rnet_session_advance(g_session);
        card_confirm(tick);   // in lockstep a tick is confirmed once run
        tl_flush(tick + 1);   // in lockstep every admitted tick is confirmed: its rows came from every seat
        ffcc::ach::net_confirmed(tick + 1);   // its frames' achievements
    }
}

// --- rollback: recomp-net's episode driver, INCREMENTAL ---------------------------------------------
// inside a replay (between the driver's resim_begin and resim_end) a tick is saved only
// at the driver's rollback floor, the shared frontier (rnet_rb_driver_confirmed_through: no episode
// loads below it but a fork repair), and only when the ring lacks it (the load tick is kept by the
// load). A later episode whose mismatch falls inside the replayed span loads the floor or the load
// slot (rb_snap_floor: the deepest snapshot at or below the mismatch) and replays a little further.
// FFCC_NET_REPLAY_SAVES=all: every replayed tick saved (the cadence before).
bool g_in_resim = false;
int g_replay_saves_all = -1;
uint64_t g_replay_saved = 0, g_replay_unsaved = 0;
// (the driver's callbacks take its session's ticks: the snapshot ring is keyed by them, anew for each session; the state's
// own slots by field)
int h_snap_save(void*, uint32_t wire) {
    const uint32_t tick = g_base + wire;
    // a plant a restore erased, made again before its tick's snapshot (so every snapshot of that tick
    // holds it, as the first did); a replay that saves none makes it again in step()
    plants_again(tick);
    if (g_replay_saves_all < 0) g_replay_saves_all = env("FFCC_NET_REPLAY_SAVES") && !std::strcmp(env("FFCC_NET_REPLAY_SAVES"), "all");
    if (g_in_resim && !g_replay_saves_all) {
        if (wire != rnet_rb_driver_confirmed_through(g_drv) || ffcc::state::has(g_f0 + tick)) {
            ++g_replay_unsaved;
            return 0;
        }
        ++g_replay_saved;
    }
    std::string why;
    if (!ffcc::state::save(g_f0 + tick, &why)) {
        ++g_snap_refused;
        return 0;
    }
    uint8_t* rec = static_cast<uint8_t*>(std::malloc(8));   // the ring's record: which field holds it
    const uint32_t f = g_f0 + tick;
    std::memcpy(rec, &f, 4), std::memcpy(rec + 4, &tick, 4);
    if (!rbe_snap_ring_store(g_ring, wire, rec, 8)) {
        std::free(rec);
        return 0;
    }
    ++g_snap_saves;
    return 1;
}
int h_snap_has(void*, uint32_t wire) {
    return rbe_snap_ring_has(g_ring, wire) && ffcc::state::has(g_f0 + g_base + wire);
}
int h_snap_load(void*, uint32_t wire) {
    if (!h_snap_has(nullptr, wire)) return 0;
    const uint32_t tick = g_base + wire;
    void* resume = nullptr;
    std::string why;
    invalidate();
    if (!ffcc::state::restore(g_f0 + tick, &resume, nullptr, &why)) {
        ++g_load_refused;
        logf("NET restore refused t=%u: %s\n", tick, why.c_str());
        return 0;
    }
    rbe_snap_ring_drop_after(g_ring, wire);
    ffcc::sim::set_resume(resume);
    card_drop_from(tick);   // saves made at or after `tick` are made again by the replay
    plants_restored(tick);  // a plant made at a later tick is made again by the replay
    inject_restored(tick);  // an owed forced misprediction's correction
    ++g_snap_loads;
    return 1;
}
int h_snap_oldest(void*, uint32_t* oldest) {
    if (!rbe_snap_ring_count(g_ring)) return 0;
    *oldest = rbe_snap_ring_oldest_tick(g_ring);
    return 1;
}
void h_snap_drop_after(void*, uint32_t wire) { rbe_snap_ring_drop_after(g_ring, wire); }
// the third shape (recomp-net patch 0014): a replay starts at the field that ended the
// game frame before the one holding the load tick (ffcc::sim::replay_start), since the EFB is not in a
// snapshot and the game resets it only at its frame's end. The driver pre-rolls from there when every row
// of the stretch is authoritative (else it loads the load tick as before: "RB frame pre-roll skipped").
// FFCC_RB_FRAME_START=0: never (the control)
uint32_t h_replay_from(void*, uint32_t load) {
    const uint32_t f0 = g_f0 + g_base, f = ffcc::sim::replay_start(f0 + load);
    return f >= f0 && f < f0 + load ? f - f0 : load;
}
void h_publish(void*, uint32_t wire, const RNetRbFrame* rows, int slots, int) {
    g_last_tick = g_base + wire;
    std::memset(g_rows, 0, sizeof g_rows);
    for (int i = 0; i < slots && i < kMaxSeats; ++i) g_rows[i] = uint16_t(rows[i].buttons & kRowMask);
    if (!g_absent) return;
    const uint8_t gone[2] = {uint8_t(rows[0].stick_x), uint8_t(rows[0].stick_y)};   // h_decode: the host's row holds them
    for (int i = 1, n = 0; i < slots && i < kMaxSeats; ++i)
        if (absent(i)) g_rows[i] = n < 2 ? gone[n++] : 0;
}
void h_resim_begin(void*) { g_in_resim = true; }
void h_resim_end(void*) { g_in_resim = false; }
uint32_t h_digest_master(void*) {
    Wire w;
    digest(w);
    return w.master;
}
void h_digest_parts(void*, RNetRbDigestParts* out) {
    Wire w;
    digest(w);
    out->master = w.master, out->part[0] = w.mem1, out->part[1] = w.sim, out->part[2] = w.gba;
}
// The rows recomp-net compares and corrects are the buttons and one stick, and no player has a stick here: the host's holds
// the buttons (8 bits each) of the seats whose players are gone (host_sample_local), 0 while nobody is
void h_decode(void*, int slot, const RNetInputSample* in, RNetRbFrame* out) {
    out->buttons = decode(in);
    out->stick_x = out->stick_y = 0;
    if (g_absent && slot == 0 && in && in->valid && in->size >= 4)
        out->stick_x = int8_t(in->bytes[2]), out->stick_y = int8_t(in->bytes[3]);
    out->analog = out->rx = out->ry = 0;
}
void h_sanitize(void*, int slot, RNetRbFrame* f) {
    if (f->buttons == 0xFFFF) f->buttons = 0;   // a foreign neutral (active low) -> ours
    f->buttons &= kRowMask;
    if (!g_absent || slot != 0) f->stick_x = f->stick_y = 0;
    f->analog = f->rx = f->ry = 0;
}
void h_neutral(void*, int, RNetRbFrame* out) { out->buttons = 0, out->stick_x = out->stick_y = 0; }   // active high: nothing held
void h_boot_noted(void*) {
    g_boot_noted_ms = rbe_mono_ms();
    Wire w;
    digest(w);
    std::string parts;   // every partition, as a TL line's (a boot digest mismatch is named by its part)
    for (size_t i = 0; i < w.parts.size(); ++i) {
        char b[12];
        std::snprintf(b, sizeof b, "%s%08x", i ? "," : "", w.parts[i]);
        parts += b;
    }
    logf("NET boot digest m=%08x w=%08x,%08x,%08x f=%u parts=%s\n", w.master, w.mem1, w.sim, w.gba, ffcc::sim::field(),
         parts.c_str());
    logf("NET boot card %s\n", ffcc::state::card_info().c_str());
}
void h_return_to_lobby(void*) {
    const char* r = g_drv ? rnet_rb_driver_refusal(g_drv) : nullptr;
    g_last_refusal = r ? r : "refused";
}
// A driver line that means this peer's machine is no longer on the timeline: the abort could not
// put the live state back ("RB tip NOT restored": the engine sits on the load tick's state while the
// sim clock says otherwise). Acted on by run_rollback before the next tick runs.
uint32_t g_desync_tick = 0;
const char* g_desync_why = nullptr;
void h_log(void*, const char* line) {
    logf("RB %s", line);
    inject_heard(line);   // the injector's armed tick, for the plant under a restore
    // the boot digest gate's wait, from this seat's tick-0 digest to the gate's verdict (its lines are
    // recomp-net's harness contract: "RB boot digest agreed", "TIMED OUT", "BOOT DIGEST MISMATCH")
    if (g_boot_noted_ms && !std::strcmp(g_boot_result, "none")) {
        const char* r = std::strstr(line, "RB boot digest agreed")       ? "agreed"
                        : std::strstr(line, "RB boot digest TIMED OUT")  ? "timed_out"
                        : std::strstr(line, "RB BOOT DIGEST MISMATCH")   ? "mismatch"
                                                                         : nullptr;
        if (r) {
            g_boot_result = r;
            g_boot_wait_ms = rbe_mono_ms() - g_boot_noted_ms;
            logf("NET boot digest wait %u ms (%s)\n", g_boot_wait_ms, r);
        }
    }
    if (!g_desync_why && std::strstr(line, "RB tip NOT restored")) {
        g_desync_tick = g_drv ? drv_sim() : 0u;
        g_desync_why = "an aborted correction could not restore this peer's state";
    }
}
uint32_t h_now(void*) { return rbe_mono_ms(); }

// R7's fallback over a load (replaced by the owed records): while a host completion (a DVD read, a
// card op) is owed, a tick is admitted only once every remote seat's real row for it is here: lockstep,
// no invented row to mispredict. On with FFCC_RB_OWED=0 (a snapshot can't be taken or restored while
// owed) or FFCC_NET_LOAD_LOCKSTEP=1; off by default (snapshots hold the owed completions).
uint64_t g_lockstep_ticks = 0, g_lockstep_wait_ms = 0, g_owed_ticks = 0;
bool load_lockstep() {
    static const bool on = !ffcc::state::owed_snapshots() || env_on("FFCC_NET_LOAD_LOCKSTEP");
    return on;
}
}  // namespace
extern "C" int port_gba_rb_boot_pending(void);   // port/gba/backend.cpp
namespace {
uint64_t g_boot_lockstep_ticks = 0;
bool hold_for_load() {
    // a GBA client not started yet (the play-like boot's JoyBoot ahead): its start gives the client a new
    // fiber, so no snapshot from before it can be restored after it (state.cpp "gba_client_restarted");
    // those ticks are admitted with every remote seat's real row only, so no episode loads before the start
    // (measured on the play-like route: rollbacks across the JoyBoot at ~field 890 corrupted the heap)
    const bool boot = port_gba_rb_boot_pending() != 0;
    if (!boot && !load_lockstep()) return false;
    if (rnet_rb_driver_episode_active(g_drv)) return false;
    if (!boot && !port_irq_rb_pending()) return false;
    const uint32_t wire = rnet_sched_wire_for_sim(rnet_rb_driver_sim_tick(g_drv));
    for (int s = 0; s < g_slot_count; ++s) {
        if (s == g_local_slot || absent(s)) continue;
        RNetInputSample smp;
        if (!rnet_session_peek_remote_input(g_session, s, wire, &smp)) return true;
    }
    return false;
}

// the coordinated stop (FFCC_NET_QUIESCE_AT, a harness's ledger) closes new
// episodes, so a tick run on an invented row after it can never be corrected: one late remote row and the seats run
// different games for the rest of the run, with nothing confirmed past it (measured: at 63a9d18, seat 1 ran tick
// 7,517 on seat 0's predicted 0x20 while seat 0 had pressed 0x40, "confirmed through 7516 of 8371"; at e4ef897,
// "7755 of 8371", the same at seat 0's release). From P+1 ticks before the stop (so no tick still predicted when it
// begins) until the end, a live tick is admitted only once every remote seat's real row for it is here, as
// hold_for_load does; a seat that has ended (its END marker, recomp-net patch 0017) is not waited for.
uint64_t g_stop_hold_ticks = 0, g_stop_hold_ms = 0;
// the stop is near: from P+1 ticks before FFCC_NET_QUIESCE_AT, or once it has begun (also no forced misprediction
// from here: recomp-net's injector held, as at the boot, so none lands where no episode may correct it)
bool stop_near() {
    if (!g_cfg.stop_hold || g_cfg.quiesce_at < 0 || g_cfg.spectator) return false;
    return rnet_rb_driver_quiesce_state(g_drv) != RNET_RB_QUIESCE_NONE ||
           (long long)drv_sim() + g_prediction + 1 >= g_cfg.quiesce_at;
}
// the stop is asked only once the confirmed timeline reaches the tick before it
// (every seat's digest equal through FFCC_NET_QUIESCE_AT - 1) and no episode is open here. The hold makes every
// tick from P+1 before the stop run on real rows, but a misprediction just before that window is found only when its
// row arrives, and its correction can wait behind another episode's replay and tip-hold (up to its 12-tick runway):
// measured, at 02a1d44, 6 seats: the host reached 7,200 in a tip-hold ("stage=tiphold"), asked the stop, and
// every seat then logged "RB drain: correction not opened mismatch=7192 slot=2", all six ending "confirmed through
// 7191 of 7670"; the 8-seat session ended at 7,192 the same way. Waiting costs nothing: the seats run on
// under the hold (real rows only) and episodes still open until the stop is asked. A stop a real desync keeps from
// confirming is never asked, and the desync rule (watch_watermark, active until the stop) names it.
// FFCC_NET_STOP_READY=0: the control (the stop asked at the tick, as before).
uint64_t g_stop_ready_wait = 0;   // ticks this seat ran past FFCC_NET_QUIESCE_AT before the stop could be asked
bool stop_ready() {
    static const bool on = env_int("FFCC_NET_STOP_READY", 1) != 0;
    if (!on) return true;
    const uint32_t conf = rnet_rb_driver_confirmed_through(g_drv);
    const bool ready = !rnet_rb_driver_episode_active(g_drv) && conf != UINT32_MAX &&
                       (long long)conf + 1 >= g_cfg.quiesce_at;
    const uint32_t sim = rnet_rb_driver_sim_tick(g_drv);
    if (ready) {
        logf("NET stop asked at sim=%u: confirmed through %u (the stop tick %lld; %llu ticks run past it waiting)\n", sim,
             conf, g_cfg.quiesce_at, (unsigned long long)g_stop_ready_wait);
    } else {
        static uint32_t last = UINT32_MAX;
        if (sim != last) last = sim, ++g_stop_ready_wait;
    }
    return ready;
}
int g_stop_wait_seat = -1;   // the seat whose row the stop's hold waits for
bool hold_for_stop() {
    g_stop_wait_seat = -1;
    if (!stop_near() || rnet_rb_driver_episode_active(g_drv)) return false;
    const uint32_t sim = rnet_rb_driver_sim_tick(g_drv);
    const uint32_t wire = rnet_sched_wire_for_sim(sim);
    for (int s = 0; s < g_slot_count; ++s) {
        if (s == g_local_slot || absent(s)) continue;
        uint32_t last = 0;
        if (rnet_rb_driver_peer_ended(g_drv, s, &last)) continue;
        RNetInputSample smp;
        if (!rnet_session_peek_remote_input(g_session, s, wire, &smp)) {
            g_stop_wait_seat = s;
            return true;
        }
    }
    return false;
}

// what "heard" means for the end's waits (the self-stall's 2 s: a seat pumping less often than
// that is in a stall of its own, the silence rule's), and how long a seat heard but still is waited for at the end
// wall: both, the end's bound on a seat heard but still (the harness's 60 s: seatwatch.CONFIRM_IDLE_S)
constexpr uint64_t kEndHeardMs = 2000;
uint32_t end_idle_ms() {
    static const uint32_t ms = uint32_t(std::max(0, env_int("FFCC_NET_END_IDLE_MS", 10000)));
    return ms;
}
// The stop's hold waits for a seat's real row. A seat that is heard but whose input tip and last commit
// stay still for FFCC_NET_END_IDLE_MS while this seat holds for it will not send that row (stuck in a wait of its own):
// the session ends here, naming it, instead of waiting for the harness's watch (or, for a player, for ever). A seat
// quiet past kEndHeardMs is the silence rule's. FFCC_NET_END_IDLE_MS=0: the wait as before.
void stop_hold_watch() {
    static int seat = -1;
    static uint64_t sig = 0;
    static uint32_t moved = 0, last_call = 0;
    const int s = g_stop_wait_seat;
    const uint32_t idle = end_idle_ms(), now = rbe_mono_ms();
    // a hold that ended since the last call (this seat ran ticks meanwhile) starts its clock again
    // wall: the gap that says the hold ended between two calls, not a bound
    if (s < 0 || now - last_call > 1000) seat = -1;
    last_call = now;
    if (s < 0) return;
    rnet_u32 tip = 0;
    uint32_t ran = 0;
    rnet_session_remote_tip(g_session, s, &tip);
    rnet_rb_driver_peer_committed(g_drv, s, &ran);
    const uint64_t cur = (uint64_t(tip) << 32) | ran;
    const rnet_u64 age = rnet_session_peer_rx_age_ms(g_session, s);
    if (s != seat || cur != sig || age == RNET_PEER_RX_NEVER || age > kEndHeardMs) {
        seat = s, sig = cur, moved = now;
        return;
    }
    if (!idle || now - moved < idle) return;
    char why[256];
    std::snprintf(why, sizeof why, "seat %d is heard (%llu ms ago) but sent no row for tick %u at the coordinated stop "
                  "for %u ms (its input tip %u, ran %u)", s, (unsigned long long)age, rnet_rb_driver_sim_tick(g_drv),
                  now - moved, unsigned(tip), ran);
    logf("NET stop: %s -- this seat leaves\n", why);
    fail(why);
}

// R5's report when the driver's own stays silent: the FRAME_COMMIT chain's agreed watermark (every
// peer's digest equal through it) stuck while this peer runs on. The driver says "RB chain stall" with
// two seats; with more it tries a repair episode and says nothing while it can't open one (measured: 4
// seats, a planted flip at 1200, silent until a BASELINE FORK at 2621), so the facade names the tick:
// "NET chain stuck tick=T" (T = the first tick past the watermark) once the watermark has not moved for
// 1 s while the sim ran 30 ticks past it.
// wall time alone can't tell stuck from slow, so the line is a suspicion, not a verdict:
// - never once the coordinated stop has begun (the drain freezes the watermark by design, as the desync
//   rule below says; the R5 control counted 3 such lines at tick 7,470, the session's end);
// - when the watermark later passes T, "NET chain moved tick=T after N ms" says the tick confirmed: it was
//   slow, not stuck. A reader counts only a stuck tick that never confirmed (net_tests' driver_report).
// FFCC_NET_STUCK_MS / FFCC_NET_STUCK_GAP (defaults 1000, 30): the rule's bounds (a plant lowers them).
// a fork the session ended on. The desync rule (watch_watermark) waits for 20 s of
// play with the confirmed watermark held, to let a correction repair it; a fork in a session's last 20 s never reached
// it: the desync session (seat 1's MEM1 flipped at tick 2000) ended exit 0 on both seats, "NET end confirmed
// through 1999 of 4196", the driver's "RB chain stall tick=2000" its only sign (a passing run named it at sim 3768,
// 20,033 ms). At the end there is no later correction to wait for: a fork of the confirmed chain the driver still
// holds open (recomp-net patch 0026: past its settle, still mismatched) at or below the end's watermark + 1 is the
// desync, named as one (status net_error / net_desync_tick / net_desync_at_end, exit kExitDesync via main.cpp).
// FFCC_NET_END_FORK=0: as before (the control).
uint32_t g_end_desync = 0;   // the tick named at the end; 0 none
void end_fork(uint32_t confirmed) {
    static const bool on = env_int("FFCC_NET_END_FORK", 1) != 0;
    uint32_t tick = 0;
    int slot = -1;
    if (!on || !g_drv || !g_cfg.rollback || g_cfg.spectator || g_end_desync) return;
    const bool fork = rnet_rb_driver_chain_fork(g_drv, &tick, &slot) != 0;
    tick += g_base;
    if (!fork || (confirmed != UINT32_MAX && confirmed >= tick)) return;
    // a harness's coordinated stop (FFCC_NET_QUIESCE_AT): a fork at or past it is not a desync, as for the rule above
    // (the drain freezes the watermark there by design; R5's stop-hold control invents rows past it and forks at the
    // stop + 9, measured in the soak at e45768a)
    if (g_cfg.quiesce_at >= 0 && (long long)tick >= g_cfg.quiesce_at) {
        logf("NET end: the fork at tick %u is at or past the coordinated stop %lld: not a desync\n", tick,
             g_cfg.quiesce_at);
        return;
    }
    g_end_desync = tick;
    char why[256];
    std::snprintf(why, sizeof why, "desync detected at tick %u (seat %d's confirmed state differs from this seat's from "
                  "that tick, and the session ended before a correction or the 20 s rule)", tick, slot);
    logf("NET DESYNC tick=%u at the end: seat %d's commit differs from this seat's; confirmed through %u\n", tick, slot,
         confirmed);
    ffcc::status::set("net_error", why);
    ffcc::status::set("net_desync_tick", (long long)tick);
    ffcc::status::set("net_desync_at_end", 1LL);
    std::fprintf(stderr, "[net] %s: this player's game no longer matched the other players' when the session ended. "
                 "Start the next session from the last save.\n", why);
    std::fflush(stderr);
}

uint32_t g_wm = UINT32_MAX, g_wm_since = 0, g_wm_reported = UINT32_MAX, g_stuck_tick = UINT32_MAX, g_stuck_ms = 0;
// the desync rule's clock counts the time this seat RAN ticks while the watermark held: a gap of
// kSelfStallMs or more between two ticks run (this seat's own stall, or a wait in which it ran nothing: on the peers'
// rows, a load) is not counted. Measured (the control: 60 ms + 5 % loss, harness silence): seat 1 slept 45 s
// inside one tick; on waking, before it had even pumped, the rule saw its watermark 45 s still and 84 ticks behind and
// ended a healthy session "desync detected at tick 1755". On a lossy link 60+ ticks behind is routine (a lost commit
// holds the two-seat watermark until the ring ages it out: wm_gap_max 129), so the 20 s was the whole rule.
// FFCC_NET_DESYNC_RUN_CLOCK=0: the wall clock (the control).
uint32_t g_wm_prev_ms = 0, g_wm_ran_ms = 0, g_wm_unrun_ms = 0;
void watch_watermark(uint32_t conf) {
    const uint32_t now = rbe_mono_ms(), sim = drv_sim();
    const uint32_t gap = g_wm_prev_ms ? now - g_wm_prev_ms : 0;
    g_wm_prev_ms = now;
    const bool stopping = rnet_rb_driver_quiesce_state(g_drv) != RNET_RB_QUIESCE_NONE;
    if (!stopping && sim > conf && sim - conf > g_wm_gap_max) g_wm_gap_max = sim - conf;
    if (conf != g_wm) {
        if (!stopping && g_wm != UINT32_MAX && now - g_wm_since > g_wm_still_max) g_wm_still_max = now - g_wm_since;
        if (g_stuck_tick != UINT32_MAX && conf != UINT32_MAX && conf >= g_stuck_tick) {
            ++g_chain_moved;
            logf("NET chain moved tick=%u after %u ms (confirmed: slow, not stuck)\n", g_stuck_tick, now - g_stuck_ms);
            g_stuck_tick = UINT32_MAX;
        }
        g_wm = conf, g_wm_since = now, g_wm_ran_ms = 0, g_wm_unrun_ms = 0, g_word_fork_since = 0;
        return;
    }
    if (gap < kSelfStallMs) g_wm_ran_ms += gap;
    else g_wm_unrun_ms += gap;
    static const bool run_clock = env_int("FFCC_NET_DESYNC_RUN_CLOCK", 1) != 0;
    const uint32_t still = run_clock ? g_wm_ran_ms : now - g_wm_since;   // the rules' clock (above)
    // wall: a suspicion only (above): the line counts only if its tick never confirms, and never in the stop
    static const int stuck_ms = env_int("FFCC_NET_STUCK_MS", 1000), stuck_gap = env_int("FFCC_NET_STUCK_GAP", 30);
    if (!stopping && g_wm_reported != conf && sim > conf + uint32_t(stuck_gap) && still > uint32_t(stuck_ms)) {
        g_wm_reported = conf;
        g_stuck_tick = conf + 1, g_stuck_ms = g_wm_since;
        ++g_chain_stuck;
        logf("NET chain stuck tick=%u sim=%u for %u ms (%u ms of it running ticks)\n", conf + 1, sim, now - g_wm_since,
             g_wm_ran_ms);
    }
    // stuck for FFCC_NET_DESYNC_MS (20 s) while this peer ran on (a lockstep load hold doesn't
    // advance the sim): the peers' states differ and no correction repaired it. A legitimate stall
    // (an owed correction, a late row) clears within a second or two (R6's cells); 20 s of play on a
    // state the others don't share is a desync, and the session ends with the tick named.
    // wall: it needs this peer well past the watermark too (below), so a peer merely slowed by load (which
    // holds the others back as well) does not trip it; 20 s is ~10x the stalls measured (R6's cells)
    static int desync_ms = -1;
    if (desync_ms < 0) desync_ms = env_int("FFCC_NET_DESYNC_MS", 20000);
    // Not once a coordinated stop has begun: the drain freezes the watermark by design (measured: 4 seats,
    // 60 ms + 2 %, every peer's watermark held at the quiesce tick 6279 while the run went on to its rows
    // limit, and a first version of this rule ended all four with 75)
    // and past the chain's ring (RNET_HC_RING, 128 ticks), not 60: with two seats a lost commit is not asked for
    // again and holds the watermark until the ring ages it out (wm_gap_max 129), which at 5 ticks a second takes longer
    // than the 20 s: equal states were named a desync. FFCC_NET_DESYNC_GAP=60: as before (the control).
    static const uint32_t desync_gap = uint32_t(env_int("FFCC_NET_DESYNC_GAP", 160));
    if (desync_ms > 0 && sim > conf + desync_gap && still > uint32_t(desync_ms) &&
        rnet_rb_driver_quiesce_state(g_drv) == RNET_RB_QUIESCE_NONE) {
        // a guest leaves it to the host, whose copy is the session's: every seat comes to the host's tick, and one
        // whose state differs there is the one that leaves (this one, if it is)
        if (can_regroup() && g_cfg.seat != 0 && word_due(&g_word_fork_since, "the confirmed states stopped agreeing")) return;
        logf("NET desync rule: watermark %u held %u ms while this seat ran ticks (%u ms of wall time; %u ms of gaps "
             "of %u ms or more not counted%s), sim %u\n", conf, g_wm_ran_ms, now - g_wm_since, g_wm_unrun_ms,
             kSelfStallMs, run_clock ? "" : "; the wall-clock control counts them", sim);
        if (keep_playing() && g_cfg.seats == 2) go_on_alone("the players' confirmed states stopped agreeing", "Player 2", false);
        if (can_regroup() && g_cfg.seat == 0) {
            regroup_host(0, 0, "the players' confirmed states stopped agreeing");
            return;
        }
        fail_desync(conf + 1, "the players' confirmed states stopped agreeing and no correction repaired it");
    }
}

// the control: FFCC_NET_REPLAY_END=0 counts the drawn replay fields from the frontier only (before this fix)
const bool g_replay_end_off = env("FFCC_NET_REPLAY_END") && !std::strcmp(env("FFCC_NET_REPLAY_END"), "0");
// The seat that runs ahead holds each tick back a few ms so the others' rows arrive in time (recomp-net's
// "timesync_pace"). The pacer's deadlines are absolute, so the next field made each such pause up again and the seat
// stayed ahead, waiting at its prediction limit over and over: measured between two PCs over
// a slow link, 8.1 s of pauses asked for in 150 s, one seat's lead of the other's rows growing from 4 to 13 ticks. So the
// pacer's clock moves by each pause. FFCC_NET_PACE_SLIP=0: as before (the control).
void pace_slip(bool stalled) {
    static const bool on = env_int("FFCC_NET_PACE_SLIP", 1) != 0;
    static long long from = -1;
    const char* tag = stalled && on ? rnet_rb_driver_stall_tag(g_drv) : nullptr;
    const bool pause = tag && !std::strcmp(tag, "timesync_pace");
    if (pause && from < 0) from = ffcc::pacer::now_us();
    if (!pause && from >= 0) ffcc::pacer::slip(ffcc::pacer::now_us() - from), from = -1;
}

// the episode wire read in a wait that pumps the session without polling (recomp-net patch
// 0019); FFCC_NET_PUMP_WIRE=0 is the control (the waits leave it queued, as before: datagrams refused)
void pump_wire() {
    static const bool on = env_int("FFCC_NET_PUMP_WIRE", 1) != 0;
    if (on) rnet_rb_driver_pump_wire(g_drv);
}
void join_after(const char* spec);   // the plants' anchor, below
bool regroup_poll();                 // a guest: the host's word about a seat that is gone, below
[[noreturn]] void run_rollback() {
    uint32_t stall_since = 0, hold_since = 0, stop_since = 0;
    for (;;) {
        pump();
        if (!card_barrier()) {   // the host's card on every peer before tick 0
            if (!stall_since) stall_since = rbe_mono_ms();
            if (waited_too_long(stall_since)) fail("no peer within FFCC_NET_WAIT_S (the card transfer)");
            waiting(stall_since, g_cfg.seat == 0 ? "the other players" : "the host");
            // every wait that pumps the session without polling reads the episode wire too
            // (recomp-net patch 0019), so its queues never fill behind this seat's back
            pump_wire();
            wait_a_little();
            continue;
        }
        if (g_cfg.seat != 0 && can_regroup() && regroup_poll()) continue;   // in a new session now
        if (g_running_seen && hold_for_load()) {
            if (!hold_since) hold_since = rbe_mono_ms();
            pump_wire();   // as at the card barrier (no episode is open here)
            check_peers(drv_sim());
            wait_a_little();
            continue;
        }
        if (hold_since) g_lockstep_wait_ms += rbe_mono_ms() - hold_since, hold_since = 0;
        if (g_running_seen && hold_for_stop()) {   // no invented row the stop can't correct
            if (!stop_since) stop_since = rbe_mono_ms(), ++g_stop_hold_ticks;
            // this wait too pumps without polling, so it reads the episode wire as the
            // others do (pump_wire is a no-op during a replay, recomp-net patch 0019)
            pump_wire();
            stop_hold_watch();   // a seat heard but still past FFCC_NET_END_IDLE_MS ends it, named
            check_peers(drv_sim());
            wait_a_little();
            continue;
        }
        if (stop_since) g_stop_hold_ms += rbe_mono_ms() - stop_since, stop_since = 0;
        // the coordinated stop (a harness's ledger): from tick FFCC_NET_QUIESCE_AT on, no new episode here
        // and every peer told so; live goes on until the rows limit ends the run: asked only once every
        // tick before it is confirmed (stop_ready), so no correction is still owed when the stop closes episodes
        if (g_cfg.quiesce_at >= 0 && rnet_rb_driver_quiesce_state(g_drv) == RNET_RB_QUIESCE_NONE &&
            drv_sim() >= uint32_t(g_cfg.quiesce_at) && stop_ready())
            rnet_rb_driver_request_quiesce(g_drv);
        const bool owed = port_irq_rb_pending() != 0;
        // the plant before the admit: the admit saves tick T's snapshot, and state.cpp's digest takes the
        // state as clean (equal to that save) for the rest of the boundary
        if (g_running_seen && !rnet_rb_driver_episode_active(g_drv)) maybe_plant(drv_sim());
        // recomp-net patch 0012: no forced misprediction in the boot's lockstep window (hold_for_load)
        {   // and outside FFCC_NET_INJECT_TICKS's window
            const long long sim = (long long)drv_sim();
            // the plant under a restore made, its premise met: no more forced mispredictions after it
            const bool outside = (g_cfg.inject_from >= 0 && (sim < g_cfg.inject_from || sim > g_cfg.inject_to)) ||
                                 (g_cfg.plant_under && g_planted);
            // a test's explicit window (FFCC_NET_INJECT_TICKS) may reach into the stop's approach
            rnet_rb_driver_set_inject_hold(g_drv, port_gba_rb_boot_pending() || outside || (g_cfg.inject_from < 0 && stop_near()));
        }
        if (!g_admit_first_ms) {   // the mod-set gate's clock starts at this seat's first poll
            // FFCC_NET_SLOW_START_MS=MS (the plant): this seat reaches its first poll MS later, as a guest
            // whose write of the host's card a loaded disk held would
            // counted from another seat's first poll when FFCC_NET_SLOW_START_AFTER=PATH|TEXT names it (that
            // seat's log line below): the host's 4 s bounds run from ITS first poll, so a plant on this seat's own clock
            // was late by 6 s only if the host was on time
            if (const char* sa = env("FFCC_NET_SLOW_START_AFTER")) join_after(sa);
            // wall: a plant's delay (0 = none), not a bound: nothing fails on it
            if (const int ms = env_int("FFCC_NET_SLOW_START_MS", 0); ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            g_admit_first_ms = rbe_mono_ms() | 1u;
            logf("NET first poll f=%u\n", ffcc::sim::field());
        }
        const RNetRbAdmit a = rnet_rb_driver_poll_admit(g_drv);
        pace_slip(a == RNET_RB_ADMIT_STALL);
        if (a == RNET_RB_ADMIT_LIVE && owed) {
            ++g_owed_ticks;   // live ticks run while a completion was owed
            if (load_lockstep()) ++g_lockstep_ticks;
        }
        if (a == RNET_RB_ADMIT_LIVE && port_gba_rb_boot_pending()) ++g_boot_lockstep_ticks;
        if (!g_last_refusal.empty()) {
            // a refused seal names the first difference where this seat found it (a guest: seal_check), and
            // tells the host where to look
            std::string why = "the match was refused: " + g_last_refusal;
            if (g_last_refusal.find("mod_set") != std::string::npos)
                why += !g_seal_why.empty() ? " (the session's configuration differs from the host's: " + g_seal_why + ")"
                                           : " (a player's session configuration differs from this one: their log names it)";
            fail(why.c_str());
        }
        if (g_desync_why) {   // before another tick runs
            // the host's own state is still the run of the rows it ran, and the session's copy: it goes on from there
            const char* const why = g_desync_why;
            if (keep_playing() && g_cfg.seats == 2) go_on_alone(why, "Player 2", false);
            if (g_cfg.seat == 0 && can_regroup()) {
                g_desync_why = nullptr;
                regroup_host(0, 0, why);
                continue;
            }
            fail_desync(g_desync_tick, why);
        }
        if (a == RNET_RB_ADMIT_STALL) {
            if (!stall_since) stall_since = rbe_mono_ms();
            if (!g_running_seen && waited_too_long(stall_since)) fail("no peer within FFCC_NET_WAIT_S");
            if (!g_running_seen) waiting(stall_since, g_cfg.seat == 0 ? "the other players" : "the host and the others");
            check_peers(drv_sim());
            wait_a_little();
            continue;
        }
        if (stall_since) {
            const uint32_t waited = rbe_mono_ms() - stall_since;
            g_stall_ms += waited, stall_since = 0;
            // 2026-12-26: what the wait left late is not made up again. Made up, the next frames ran late, the high frame
            // rate took this PC for too slow and stopped its in-between pictures, and this seat was soon ahead of the
            // others again, waiting again. FFCC_NET_STALL_SLIP=0: as before (the control)
            static const bool slips = env_int("FFCC_NET_STALL_SLIP", 1) != 0;
            if (slips && g_running_seen) ffcc::pacer::slip_late(1000ll * waited);
        }
        if (!g_running_seen) {
            g_running_seen = true;
            wait_over();
            host_settings_notice();
            g_start_wait_ms = rbe_mono_ms() - g_admit_first_ms;
            logf("NET running t=%u f=%u\n", g_last_tick, ffcc::sim::field());
            logf("NET start wait %u ms (the first poll to tick 0: the mod-set gate)\n", g_start_wait_ms);
            say("everyone is in: the game runs (seat %d of %d)", g_cfg.seat, g_cfg.seats);
        }
        const uint32_t tick = g_last_tick;
        if (a == RNET_RB_ADMIT_LIVE) inject_ran(tick);   // a forced misprediction made at this tick
        tl_state(tick);
        tl_rows(tick);
        // this run's frames captured under the tick (a replay's run replaces the earlier run's)
        ffcc::ach::net_tick(tick, g_rows, g_slot_count);
        {   // a replay that ends before the tip (live ticks follow it) draws its last fields too
            uint32_t last = 0;
            const bool ends = a == RNET_RB_ADMIT_REPLAY && rnet_rb_driver_replay_last(g_drv, &last) && (last += g_base) >= tick;
            ffcc::sim::set_replay_end(ends && !g_replay_end_off ? g_f0 + last + 1 : 0);
        }
        step(tick, a == RNET_RB_ADMIT_REPLAY);
        rnet_rb_driver_finish_frame(g_drv);
        const uint32_t conf = drv_confirmed();
        card_confirm(conf);
        tl_flush(conf + 1);
        ffcc::ach::net_confirmed(conf + 1);   // the achievements on the confirmed ticks only
        watch_watermark(conf);
    }
}

// The host alone. The game stands at a tick's boundary whatever the driver was doing (a wait, a correction part
// way), and nobody is left to agree with, so the next field simply runs: this seat's own row, and the follower's for each
// seat whose player is gone. Every tick is final, so a save is written at once. A guest still there (its game stopped
// matching, or its link came back) is told goodbye again for as long as it talks.
[[noreturn]] void go_on_alone(const char* why, const std::string& who, bool left) {
    g_alone = true;
    g_in_resim = false;
    ffcc::sim::set_replay_end(0);
    uint32_t tick = ffcc::sim::field() - g_f0;
    logf("NET alone from tick %u: %s\n", tick, why);
    say("%s: the game goes on without the other players", why);
    ffcc::status::set("net_alone_tick", (long long)tick);
    ffcc::status::set("net_alone_why", why);
    rnet_session_send_bye(g_session);
    const char* headless = env("FFCC_HEADLESS");
    if (!(headless && !std::strcmp(headless, "1"))) {
        const std::string first = who + (left ? (who.find(" and ") != std::string::npos ? " are gone. The game goes on."
                                                                                        : " is gone. The game goes on.")
                                              : "'s game stopped matching yours. Yours goes on.");
        const char* lines[2] = {first.c_str(), "Their character follows you. L and R together press A for them."};
        host_notice(lines, 2, 10000);
    }
    if (tick) card_confirm(tick - 1), tl_flush(tick), ffcc::ach::net_confirmed(tick);
    for (int s = 0; s < g_slot_count && s < kMaxSeats; ++s) {
        if (s == g_cfg.seat || absent(s)) continue;   // a seat that was gone before keeps its follower
        g_absent |= 1u << s, g_absent_since[s] = tick, g_follow[s] = {};
    }
    g_sample_ahead = 0;   // a recorded row belongs to the tick it is asked for: nothing is sent ahead any more
    if (g_stepped_ms) ffcc::pacer::slip_late(1000ll * (rbe_mono_ms() - g_stepped_ms));   // the wait is not made up
    uint32_t heard = 0;
    for (;; ++tick) {
        ffcc::debug::alive();
        if (tick % 60 == 0) {
            rnet_session_pump(g_session);
            RNetSessionStats st{};
            rnet_session_get_stats(g_session, &st);
            if (st.packets_rx != heard) heard = st.packets_rx, rnet_session_send_bye(g_session);
        }
        uint16_t rows[kMaxSeats] = {};
        rows[g_cfg.seat] = local_row(tick);
        for (int s = 0; s < g_slot_count && s < kMaxSeats; ++s)
            if (s != g_cfg.seat) rows[s] = absent_row(s, tick);
        g_last_tick = tick;
        std::memcpy(g_rows, rows, sizeof g_rows);
        tl_state(tick);
        tl_rows(tick);
        ffcc::ach::net_tick(tick, g_rows, g_slot_count);
        step(tick, false);
        card_confirm(tick);
        tl_flush(tick + 1);
        ffcc::ach::net_confirmed(tick + 1);
    }
}

// --- the others' games go on when one of 3 or 4 players is gone ------------------------------------------------
// recomp-net's session ends for every seat with the first that leaves it. So the ones left stop at one tick, the host's, and
// start a new recomp-net session there, over the same ports, without the seat that is gone:
//   1. The host finds a seat gone (its goodbye, its silence), or the confirmed states apart (nobody named yet). It stands
//      at a tick boundary, B, whatever its driver was doing, and its state there is the run of the rows its timeline
//      holds: that is the session's copy from now on. It sends the plan: B, the last rows, its state's digest at B, who is
//      in the next session (recomp-net's STATE transfer, which repeats until received).
//   2. A guest comes to B with those rows (come_to): from its newest snapshot no later than the first row that differs,
//      or straight on when it is behind. It answers with its own digest at B.
//   3. A seat whose digest differs runs another game, and is gone too; one that leaves or falls silent meanwhile the
//      same. The host sends the plan again without it (B stays: its game does not move) until every seat left agrees.
//   4. The host says goodbye on the old session, the word to go, and every seat opens the new one: an id made from the
//      old one's and the seats left, recomp-net's own start barrier, its tick 0 the game tick B. The seats that are gone
//      are unoccupied in it, and their buttons (follow_row) come with the host's row.
//   5. A seat lost while the new session starts: the host opens another without it. A guest whose host is gone from a
//      starting session looks for it in the only other one there can be, the two of them alone (4 seats at most).
// Nothing left but the host: go_on_alone. The host gone: the session ends for everyone, as before.
constexpr uint32_t kPlanRows = 256;   // more ticks than any seat runs past the confirmed ones (the driver's runway: ~20)
struct PlanHead {
    char magic[8];
    uint32_t session, serial, base, rows, alive, gone, wrong, delay, seats;
    uint32_t digest[4];   // master, mem1, sim, gba
};
struct Report {
    char magic[8];
    uint32_t session, serial, came;
    uint32_t digest[4];
};
struct Plan {
    PlanHead h{};
    std::vector<uint16_t> rows;   // h.rows ticks up to h.base, h.seats each
    uint32_t first() const { return h.base - h.rows; }
    const uint16_t* row(uint32_t tick) const { return &rows[size_t(tick - first()) * h.seats]; }
};
// wall: how long a seat that is heard may take over the plan, or the new session over its start; the silence rule's own
// 15 s names a seat that is not heard at all
uint32_t regroup_ms() {
    static const uint32_t ms = uint32_t(std::max(1000, env_int("FFCC_NET_REGROUP_MS", 45000)));
    return ms;
}
constexpr uint32_t kHostQuietMs = 5000;   // wall: a host not heard this long has gone on (its goodbyes were lost)
void digest_here(uint32_t out[4]) {
    Wire w;
    invalidate();
    digest(w);
    out[0] = w.master, out[1] = w.mem1, out[2] = w.sim, out[3] = w.gba;
}
// The next session's id: every seat makes the same one, and no late datagram of the old session is taken for the new one's
uint32_t next_id(uint32_t id, uint32_t alive) {
    uint32_t h = 0x811C9DC5u;
    for (const uint32_t v : {id, alive, 0x4E455854u})
        for (int i = 0; i < 4; ++i) h = (h ^ ((v >> (8 * i)) & 0xFFu)) * 0x01000193u;
    return h && h != id ? h : id + 1u + alive;
}
void open_session(uint32_t id, uint32_t alive, int delay);   // below
void start_driver(uint32_t alive);

// Everything before `base` is final: the timeline printed, the saves written, the achievements judged
void settle(uint32_t base) {
    if (base) card_confirm(base - 1);
    tl_flush(base);
    ffcc::ach::net_confirmed(base);
}
// The old session closed and the next one opened. Whatever counts the old one's ticks, datagrams or episodes starts anew
void switch_session(uint32_t id, uint32_t alive, uint32_t base, int delay) {
    if (g_drv) {
        g_past.episodes += rnet_rb_driver_episode_count(g_drv), g_past.invents += rnet_rb_driver_invent_count(g_drv);
        g_past.desyncs += rnet_rb_driver_desync_count(g_drv);
        rnet_rb_driver_shutdown(g_drv);
        rnet_rb_driver_destroy(g_drv);
        g_drv = nullptr;
    }
    if (g_session) rnet_session_destroy(g_session);
    g_session = nullptr;
    rbe_snap_ring_clear(g_ring);
    for (int s = 1; s < g_cfg.seats && s < kMaxSeats; ++s)
        if (!((alive >> s) & 1u) && !absent(s)) g_absent_since[s] = base, g_follow[s] = {};
    g_absent = ((1u << g_cfg.seats) - 1u) & ~alive;
    g_base = base;
    g_local_tip = 0;
    g_in_resim = false;
    ffcc::sim::set_replay_end(0);
    g_inj_armed = g_inj_owed = -1;
    g_last_refusal.clear();
    g_desync_why = nullptr;
    g_wm = g_wm_reported = g_stuck_tick = UINT32_MAX;
    g_wm_since = g_stuck_ms = g_wm_prev_ms = g_wm_ran_ms = g_wm_unrun_ms = 0;
    g_word_since = g_word_fork_since = 0;
    g_stats_mark.tx = g_stats_mark.tx_bytes = g_stats_mark.resim = 0;
    g_stats_mark.rx = g_stats_mark.episodes = 0;
    g_ctrl_dropped_seen = 0;
    g_last_pump_ms = 0;
    open_session(id, alive, delay);
    start_driver(alive);
}
// The new session runs: said once, on the screen too (never in a headless run)
void regrouped(uint32_t gone, uint32_t wrong, uint32_t t0) {
    static int n = 0;
    ++n;
    logf("NET regrouped at tick %u: seats gone %x (stopped matching %x), absent now %x, session %u D=%d, %u ms\n", g_base,
         gone, wrong, g_absent, g_session_id, g_delay, rbe_mono_ms() - t0);
    ffcc::status::set("net_regroups", (long long)n);
    ffcc::status::set("net_regroup_tick", (long long)g_base);
    ffcc::status::set("net_absent", (long long)g_absent);
    if (g_stepped_ms) ffcc::pacer::slip_late(1000ll * (rbe_mono_ms() - g_stepped_ms));   // the wait is not made up
    if (!(gone | wrong)) return;
    const std::string who = player_names(gone | wrong);
    const bool two = who.find(" and ") != std::string::npos;
    const std::string first = gone ? who + (two ? " are gone. The game goes on." : " is gone. The game goes on.")
                                   : who + (two ? "'s games" : "'s game") + " stopped matching. The game goes on without them.";
    say("%s", first.c_str());
    const char* headless = env("FFCC_HEADLESS");
    if (headless && !std::strcmp(headless, "1")) return;
    const char* lines[2] = {first.c_str(), g_cfg.seat == 0 ? "Their character follows you. L and R together press A for them."
                                                            : "Their character follows player 1."};
    host_notice(lines, 2, 10000);
}
// The host's goodbye on a session it leaves for the next: read there as the word to go. Sent again, and the session
// pumped a little longer, since a datagram still queued when the session closes is lost
void say_go() {
    for (int i = 0; i < 3; ++i) {
        rnet_session_send_bye(g_session);
        const uint32_t t0 = rbe_mono_ms();
        while (rbe_mono_ms() - t0 < 80) rnet_session_pump(g_session), wait_a_little();   // wall: a send's spacing
    }
}

void regroup_host(uint32_t gone, uint32_t wrong, const char* why) {
    static uint32_t serial = 0;
    const uint32_t t0 = rbe_mono_ms(), all = (1u << g_cfg.seats) - 1u, old_id = g_session_id;
    g_in_resim = false;
    ffcc::sim::set_replay_end(0);
    Plan p;
    std::memcpy(p.h.magic, "FFCCRGP1", 8);
    p.h.session = old_id, p.h.base = ffcc::sim::field() - g_f0, p.h.seats = uint32_t(g_cfg.seats);
    p.h.delay = rnet_session_committed_delay(g_session);
    p.h.rows = std::min(p.h.base, kPlanRows);
    digest_here(p.h.digest);
    for (uint32_t t = p.first(); t < p.h.base; ++t) {
        const TlEntry& e = g_tl[t % kTl];
        if (e.tick != t || !e.has_rows) fail("the session's last rows are not held here (a seat is gone)");
        p.rows.insert(p.rows.end(), e.rows, e.rows + g_cfg.seats);
    }
    logf("NET regroup at tick %u: %s; seats gone %x\n", p.h.base, why, gone);
    say("%s: the others go on", why);
    uint32_t agreed = 0, sent_ms = 0, serial_ms = 0;
    bool fresh = true, send = true;
    for (;;) {
        const uint32_t guests = all & ~1u & ~g_absent & ~(gone | wrong);
        if (!guests) go_on_alone(why, player_names(gone | wrong), gone != 0);
        if (fresh) ++serial, agreed = 0, serial_ms = rbe_mono_ms(), fresh = false, send = true;
        if (send) {
            p.h.serial = serial, p.h.alive = guests | 1u, p.h.gone = gone, p.h.wrong = wrong;
            std::vector<uint8_t> b(sizeof p.h + p.rows.size() * 2);
            std::memcpy(b.data(), &p.h, sizeof p.h);
            if (!p.rows.empty()) std::memcpy(b.data() + sizeof p.h, p.rows.data(), p.rows.size() * 2);
            rnet_session_state_finish_from(g_session, RNET_STATE_FROM_ALL, 0);
            if (rnet_session_state_begin(g_session, RNET_STATE_OP_MENU, 0, b.data(), b.size()) == 0) {
                send = false, sent_ms = rbe_mono_ms();
                for (int s = 1; s < g_cfg.seats; ++s)   // a seat that is only silent, or runs another game, is still told
                    if (rnet_session_peer_gone(g_session, s)) rnet_session_state_drop_peer(g_session, s);
                logf("NET regroup plan %u: seats %x go on, gone %x, stopped matching %x\n", serial, p.h.alive, gone, wrong);
            }
        }
        pump();
        rnet_u8 op = 0, slot = 0;
        const void* data = nullptr;
        size_t size = 0;
        int from = -1;
        while (rnet_session_state_take_ready_from(g_session, &from, &op, &slot, &data, &size)) {
            Report r{};
            const bool report = from > 0 && op == RNET_STATE_OP_MEMCARD && size == sizeof r &&
                                !std::memcmp(data, "FFCCRGR1", 8);
            if (report) std::memcpy(&r, data, sizeof r);
            rnet_session_state_finish_from(g_session, from, 0);
            if (!report || r.session != old_id || !((guests >> from) & 1u)) continue;
            if (r.serial != serial) {   // it answered an older plan, and its answer may have ended this one's transfer
                send = true;
                continue;
            }
            const bool same = r.came && !std::memcmp(r.digest, p.h.digest, sizeof r.digest);
            logf("NET regroup: seat %d %s at tick %u (m=%08x, the host's %08x)\n", from,
                 same ? "agrees" : r.came ? "DIFFERS" : "could not come to the host's tick", p.h.base, r.digest[0],
                 p.h.digest[0]);
            if (same) agreed |= 1u << from;
            else wrong |= 1u << from, fresh = true;
        }
        const uint32_t now = rbe_mono_ms();
        for (int s = 1; s < g_cfg.seats; ++s) {
            if (!((guests >> s) & 1u) || ((wrong >> s) & 1u)) continue;
            const bool out = rnet_session_peer_slot_disconnected(g_session, s, silent_after_ms()) != 0;
            if (!out && (((agreed >> s) & 1u) || now - serial_ms < regroup_ms())) continue;
            logf("NET regroup: seat %d %s\n", s, out ? "is gone too" : "gave no answer");
            gone |= 1u << s, fresh = true;
        }
        if (fresh) continue;
        if (agreed == guests) break;
        if (!rnet_session_state_pending_receivers(g_session) && now - sent_ms > 2000) send = true;   // wall: a re-send
        wait_a_little();
    }
    settle(p.h.base);
    for (;;) {   // the new session, and another when a seat is lost before it starts
        const uint32_t alive = all & ~g_absent & ~(gone | wrong), opened = rbe_mono_ms();
        say_go();
        switch_session(next_id(old_id, alive), alive, p.h.base, int(p.h.delay));
        uint32_t lost = 0;
        while (!lost && !rnet_session_is_running(g_session)) {
            pump();
            const uint32_t now = rbe_mono_ms();
            for (int s = 1; s < g_cfg.seats; ++s) {
                if (!((alive >> s) & 1u)) continue;
                // never heard: recomp-net allows a first datagram 90 s, for a seat still loading; these seats were just here
                const bool never = rnet_session_peer_rx_age_ms(g_session, s) == RNET_PEER_RX_NEVER;
                if (rnet_session_peer_slot_disconnected(g_session, s, silent_after_ms()) ||
                    (never && now - opened > silent_after_ms()))
                    lost |= 1u << s;
            }
            if (!lost && now - opened > regroup_ms()) lost = alive & ~1u;
            if (!lost) wait_a_little();
        }
        if (!lost) break;
        logf("NET regroup: seats %x lost while the new session started\n", lost);
        gone |= lost;
        if (!(alive & ~1u & ~lost)) go_on_alone(why, player_names(gone | wrong), true);
    }
    regrouped(gone, wrong, t0);
}

// A guest's way to the host's tick: this seat's game as the host ran it. False: it could not (why)
bool come_to(const Plan& p, std::string* why) {
    const uint32_t base = p.h.base, stood = ffcc::sim::field() - g_f0;
    g_in_resim = false;
    uint32_t from = std::min(stood, base);
    if (from < p.first()) {
        *why = "it stood at tick " + std::to_string(stood) + ", before the host's rows";
        return false;
    }
    for (uint32_t t = p.first(); t < from; ++t) {
        const TlEntry& e = g_tl[t % kTl];
        if (e.tick != t || !e.has_rows || std::memcmp(e.rows, p.row(t), p.h.seats * 2)) from = t;   // ends the loop
    }
    const uint32_t old_tip = g_ran_to;
    if (from < stood) {
        uint32_t w = from >= g_base ? from - g_base : 0;
        while (w && !h_snap_has(nullptr, w)) --w;
        if (from < g_base || !h_snap_has(nullptr, w)) {
            *why = "no snapshot at or before tick " + std::to_string(from) + " (it stood at " + std::to_string(stood) + ")";
            return false;
        }
        if (const uint32_t f = h_replay_from(nullptr, w); f < w && h_snap_has(nullptr, f)) w = f;   // the frame's start
        if (!h_snap_load(nullptr, w)) {
            *why = "the snapshot of tick " + std::to_string(g_base + w) + " was refused";
            return false;
        }
    }
    const uint32_t at = ffcc::sim::field() - g_f0;
    logf("NET regroup: from tick %u, first different row %u, back to %u, on to %u\n", stood, from, at, base);
    for (uint32_t t = at; t < base; ++t) {
        ffcc::debug::alive();
        const bool again = t < old_tip;
        uint16_t rows[kMaxSeats] = {};
        if (t >= p.first()) std::memcpy(rows, p.row(t), p.h.seats * 2);
        else std::memcpy(rows, g_tl[t % kTl].rows, sizeof rows);
        g_last_tick = t;
        std::memcpy(g_rows, rows, sizeof g_rows);
        tl_state(t);
        tl_rows(t);
        ffcc::ach::net_tick(t, g_rows, g_slot_count);
        ffcc::sim::set_replay_end(again ? g_f0 + std::min(old_tip, base) : 0);
        step(t, again);
    }
    ffcc::sim::set_replay_end(0);
    return true;
}
bool read_plan(const void* data, size_t size, Plan* p) {
    if (size < sizeof p->h || std::memcmp(data, "FFCCRGP1", 8)) return false;
    std::memcpy(&p->h, data, sizeof p->h);
    const PlanHead& h = p->h;
    if (h.session != g_session_id || h.seats != uint32_t(g_cfg.seats) || h.rows > h.base || h.rows > kPlanRows ||
        size != sizeof h + size_t(h.rows) * h.seats * 2)
        return false;
    p->rows.resize(size_t(h.rows) * h.seats);
    if (!p->rows.empty()) std::memcpy(p->rows.data(), static_cast<const uint8_t*>(data) + sizeof h, p->rows.size() * 2);
    return true;
}
// a plan the host has sent, taken off the session
bool take_plan(Plan* p) {
    rnet_u8 op = 0, slot = 0;
    const void* data = nullptr;
    size_t size = 0;
    int from = -1;
    bool got = false;
    while (!got && rnet_session_state_take_ready_from(g_session, &from, &op, &slot, &data, &size)) {
        got = from == 0 && op == RNET_STATE_OP_MENU && read_plan(data, size, p);
        rnet_session_state_finish_from(g_session, from, 0);   // or this seat's own answer, delivered
    }
    return got;
}
void regroup_guest(Plan p) {
    const uint32_t me = 1u << g_cfg.seat, t0 = rbe_mono_ms();
    Report r{};
    std::memcpy(r.magic, "FFCCRGR1", 8);
    bool here = false, same = false;
    for (bool go = false; !go;) {
        logf("NET regroup plan %u: the host stands at tick %u; seats %x go on, gone %x, stopped matching %x\n", p.h.serial,
             p.h.base, p.h.alive, p.h.gone, p.h.wrong);
        if (p.h.wrong & me) fail_desync(p.h.base, "the others go on with the host's copy of the game");
        if (!(p.h.alive & me))
            fail("the host lost this seat and the others went on",
                 "nothing arrived from " FFCC_THIS_DEVICE " for too long, so the other players went on without it.");
        if (!here) {   // the host's tick is the same in every plan of one regroup
            std::string why;
            here = true;
            r.came = come_to(p, &why) ? 1u : 0u;
            digest_here(r.digest);
            same = r.came && !std::memcmp(r.digest, p.h.digest, sizeof r.digest);
            logf("NET regroup: this seat %s at tick %u (m=%08x, the host's %08x)%s%s\n",
                 same ? "agrees" : r.came ? "DIFFERS" : "could not come to the host's tick", p.h.base, r.digest[0],
                 p.h.digest[0], why.empty() ? "" : ": ", why.c_str());
        }
        r.session = p.h.session, r.serial = p.h.serial;
        bool told = false, again = false;
        while (!go && !again) {
            pump();
            again = take_plan(&p);
            if (again) break;
            if (!told) told = rnet_session_state_begin(g_session, RNET_STATE_OP_MEMCARD, uint8_t(g_cfg.seat), &r, sizeof r) == 0;
            const rnet_u64 quiet = rnet_session_peer_rx_age_ms(g_session, 0);
            go = rnet_session_peer_gone(g_session, 0) || (quiet != RNET_PEER_RX_NEVER && quiet >= kHostQuietMs);
            if (!go && rbe_mono_ms() - t0 > 4 * regroup_ms()) fail("the host's word to go on never came (a seat is gone)");
            if (!go) wait_a_little();
        }
    }
    if (!same) fail_desync(p.h.base, "this seat's state is not the host's where the others go on");
    settle(p.h.base);
    const uint32_t two = 1u | me, opened = rbe_mono_ms();
    uint32_t alive = p.h.alive;
    for (;;) {
        switch_session(next_id(p.h.session, alive), alive, p.h.base, int(p.h.delay));
        const uint32_t t1 = rbe_mono_ms();
        bool leave = false;
        while (!leave && !rnet_session_is_running(g_session)) {
            pump();
            const uint32_t now = rbe_mono_ms();
            const rnet_u64 quiet = rnet_session_peer_rx_age_ms(g_session, 0);
            leave = rnet_session_peer_gone(g_session, 0) ||
                    (now - t1 > kHostQuietMs && (quiet == RNET_PEER_RX_NEVER || quiet >= kHostQuietMs));
            if (now - opened > 2 * regroup_ms() || (leave && alive == two && rnet_session_peer_gone(g_session, 0)))
                fail("the host did not start the session again (a seat was gone)",
                     "the host left, so the online session has ended.");
            if (!leave) wait_a_little();
        }
        if (!leave) break;
        // the host is not in this one: the other session it can be in has this seat and the host alone
        alive = alive == two ? p.h.alive : two;
        logf("NET regroup: the host is not in this session; trying seats %x\n", alive);
    }
    regrouped((p.h.alive & ~alive) | p.h.gone, p.h.wrong, t0);
}
bool regroup_poll() {
    Plan p;
    if (!take_plan(&p)) return false;
    regroup_guest(std::move(p));
    return true;
}

// FFCC_NET_JOIN_AFTER=PATH|TEXT (the late plant's anchor): this seat opens its session only once
// the file PATH (another seat's FFCC_NET_LOG) holds TEXT, then FFCC_NET_JOIN_LATE_MS more. A late plant counted on this
// process's own clock was late only if the others were on time: under load the host started more than the plant's 4 s
// after the spectator, met it before START, and the "late" case failed with nothing wrong (its control's 20 s the
// same way). No bound of its own: a host that never gets there is the harness's watch's (tools/seatwatch.py); this seat
// says it waits every 10 s (a sign of life to the watch).
void join_after(const char* spec) {
    const std::string s(spec);
    const size_t bar = s.rfind('|');
    if (bar == std::string::npos || bar + 1 >= s.size()) fail("FFCC_NET_JOIN_AFTER: PATH|TEXT");
    const std::string path = s.substr(0, bar), text = s.substr(bar + 1);
    std::string tail;   // the bytes read past the last search's start (TEXT may straddle two reads)
    long off = 0;
    const uint32_t t0 = rbe_mono_ms();
    uint32_t said = t0;
    for (;;) {
        // io: a plant's poll of another seat's log, only the bytes added since the last (64 KiB reads; no game data)
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            if (std::ftell(f) < off) off = 0, tail.clear();   // the file written anew
            std::fseek(f, off, SEEK_SET);
            char buf[65536];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) {
                tail.append(buf, n);
                off += long(n);
                if (tail.find(text) != std::string::npos) {
                    std::fclose(f);
                    logf("NET join after \"%s\" in the other seat's log, %u ms waited\n", text.c_str(), rbe_mono_ms() - t0);
                    return;
                }
                if (tail.size() > text.size()) tail.erase(0, tail.size() - text.size());
            }
            std::fclose(f);
        }
        // wall: a plant's sign of life every 10 s, not a bound (nothing fails on it)
        if (rbe_mono_ms() - said >= 10000) said = rbe_mono_ms(), logf("NET join waits for \"%s\" (%u s)\n", text.c_str(),
                                                                      (rbe_mono_ms() - t0) / 1000);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// --- start ------------------------------------------------------------------------------------------
// alive: the seats in it (bit s), 0 = every one
void open_session(uint32_t id, uint32_t alive, int delay) {
    RNetConfig rc;
    rnet_config_init_defaults(&rc);
    rc.slot_count = uint8_t(g_cfg.seats);
    rc.local_slot = uint8_t(g_cfg.seat);
    if (g_cfg.spectator) rc.wire_slot = uint8_t(g_cfg.seats);   // past the seats (the hub learns it, peers drop it)
    rc.input_delay = uint8_t(delay);
    rc.session_id = id;
    rc.occupied_mask = alive;
    RNetHostVTable host{};
    host.sample_local = host_sample_local;
    host.publish = host_publish;
    host.ctx = nullptr;
    g_session = rnet_session_create(&rc, &host);
    if (!g_session) fail("rnet_session_create failed");
    // the spectators this host waits for receive the card as the seats do (their lost chunks sent again)
    if (g_cfg.seat == 0 && g_cfg.spectators > 0) rnet_session_set_observer_receivers(g_session, 1);
    if (env_int("FFCC_NET_RX_DIAG", 1)) rnet_set_rx_diag(&rx_diag, nullptr);
    // recomp-net patch 0025: in delay mode a seat's re-sends of one confirm or one input
    // tip back off while it waits (4 / 8 ms doubling to FFCC_NET_RESEND_CAP_MS, default 32); 0 is the control
    // (upstream's fixed 4 / 8 ms). Rollback mode keeps upstream's spacing: its driver's sends are another path.
    if (!g_cfg.rollback) {
        // wall: a re-send's spacing (the most a repeated datagram waits), not a bound anything waits on or fails
        const int cap = env_int("FFCC_NET_RESEND_CAP_MS", 32);
        rnet_session_set_resend_backoff(g_session, cap > 0 ? rnet_u32(cap) : 0u);
        logf("NET resend backoff cap_ms=%d%s\n", cap > 0 ? cap : 0, cap > 0 ? "" : " (off: 4 / 8 ms)");
    }
    // wall: how often a diagnostic line is logged, not a bound anything waits on or fails
    g_stats_every_ms = uint32_t(std::max(0, env_int("FFCC_NET_STATS_MS", 5000)));
    int rc2 = -1;
    // a later session (alive) opens the port the one before it has just closed: tried for 2 s
    // wall: a bound on the socket's release, not on play
    for (int tries = alive ? 20 : 1; tries-- > 0 && rc2 != 0;) {
        if (g_cfg.hub && g_cfg.seat == 0) rc2 = rnet_session_start_lan_hub(g_session, g_cfg.bind.c_str());
        else rc2 = rnet_session_start_lan(g_session, g_cfg.bind.c_str(), g_cfg.peer.empty() ? nullptr : g_cfg.peer.c_str());
        if (rc2 != 0 && tries > 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (rc2 != 0) {   // in the player's words
        char why[200];
        std::snprintf(why, sizeof why, "the LAN transport failed to start: can't open UDP %s (another program has it, the "
                      "address is not this PC's, or Windows reserves that port: try another with --bind)", g_cfg.bind.c_str());
        fail(why);
    }
    g_local_slot = g_cfg.seat, g_slot_count = g_cfg.seats, g_delay = delay, g_prediction = g_cfg.prediction;
    g_session_id = id;
}
void start_session() {
    // FFCC_NET_JOIN_LATE_MS=MS (the plant): this seat opens its session MS later, as a process slow to start
    // under load (R10 at 63a9d18: the spectator reached the host after the seats' START)
    // (counted from FFCC_NET_JOIN_AFTER's text in another seat's log when it is set, join_after)
    if (const char* ja = env("FFCC_NET_JOIN_AFTER")) join_after(ja);
    // wall: a plant's delay (0 = none), not a bound: nothing fails on it
    if (const int ms = env_int("FFCC_NET_JOIN_LATE_MS", 0); ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    open_session(g_cfg.session_id, 0, g_cfg.delay);
}

// what reaches game state and must be the same on every peer (the controls class, the player
// count, the GBA backend, the BIOS route, the GBA ports); presentation options stay free per peer.
std::string g_seal;
// the mods in play (port/p7/mods.h): the overlay's digest (every winning file's path, size and
// bytes), its file count and the plugins loaded; "0000000000000000/0/0" without mods
std::string mods_image() {
    char b[64];
    std::snprintf(b, sizeof b, "%016llx/%d/%d", ffcc::mods::digest(), ffcc::mods::files(), ffcc::mods::plugins());
    return b;
}
std::string seal_image() {
    auto e = [](const char* n, const char* def) { return std::string(env(n) ? env(n) : def); };
    return "ffcc-netplay-config/1\nplayers=" + std::to_string(g_cfg.seats) +
           "\ncontrols_class=" + ffcc::options::class_image("controls") +
           "\ngba_backend=" + e("FFCC_GBA_NATIVE", "emulated") +
           "\nbios_route=" + e("FFCC_GBA_BIOS", "none") + "/" + e("FFCC_GBA_BOOT", "hle") +
           "\ngba_ports=" + e("FFCC_GBA_PORTS", "") + "\nmods=" + mods_image() + "\n";
}
// the first difference, named for the player ("gameplay option npc_talk: the host's concurrent,
// yours off"); "" when none is found line by line
std::string seal_diff(const std::string& host, const std::string& ours) {
    auto fields = [](const std::string& s, char sep) {
        std::map<std::string, std::string> m;
        std::vector<std::string> order;
        size_t i = 0;
        while (i < s.size()) {
            size_t e = s.find(sep, i);
            if (e == std::string::npos) e = s.size();
            const std::string kv = s.substr(i, e - i);
            const size_t eq = kv.find('=');
            if (eq != std::string::npos) m[kv.substr(0, eq)] = kv.substr(eq + 1), order.push_back(kv.substr(0, eq));
            i = e + 1;
        }
        return std::make_pair(m, order);
    };
    auto [h, ho] = fields(host, '\n');
    auto [o, oo] = fields(ours, '\n');
    for (const std::string& k : ho) {
        if (o[k] == h[k]) continue;
        if (k == "controls_class") {
            auto [hc, hco] = fields(h[k], ',');
            auto [oc, oco] = fields(o[k], ',');
            for (const std::string& n : hco)
                if (oc[n] != hc[n]) return "gameplay option " + n + ": the host's " + hc[n] + ", yours " + (oc.count(n) ? oc[n] : "none");
            for (const std::string& n : oco)
                if (!hc.count(n)) return "gameplay option " + n + ": yours " + oc[n] + ", the host's none (another build?)";
        }
        if (k == "mods") return "the mods in play differ (the host's " + h[k] + ", yours " + o[k] + "): the same mods folder on every PC";
        return k + ": the host's " + h[k] + ", yours " + (o.count(k) ? o[k] : "none");
    }
    return "";
}

int seal_check(const char* want, char* reason, uint32_t cap) {
    if (want && g_seal == want) return 0;
    const std::string d = want ? seal_diff(want, g_seal) : "";
    g_seal_why = d.empty() ? "not found line by line (the log has both)" : d;
    std::snprintf(reason, cap, "session configuration differs from the host's%s%s", d.empty() ? "" : ": ", d.c_str());
    logf("NET seal refused: host's\n%sours\n%s", want ? want : "(none)\n", g_seal.c_str());
    return 1;
}

// alive: the seats of a later session (0: the first one, every seat)
void start_driver(uint32_t alive) {
    if (!g_ring) g_ring = rbe_snap_ring_create(uint32_t(env_int("FFCC_NET_SNAP_DEPTH", 22)));   // within the table's 24 slots
    g_drv = rnet_rb_driver_create();
    RNetRbDriverConfig cfg{};
    cfg.session = &g_session;
    cfg.local_slot = &g_local_slot;
    cfg.slot_count = &g_slot_count;
    cfg.input_delay = &g_delay;
    cfg.input_prediction = &g_prediction;
    cfg.occupied_mask = alive;
    cfg.replay_mode = RNET_RB_REPLAY_INCREMENTAL;
    cfg.part_names[0] = "mem1";
    cfg.part_names[1] = "sim";
    cfg.part_names[2] = "gba";
    cfg.snap_depth = rbe_snap_ring_depth(g_ring);
    cfg.log_prefix = "ffcc_net";
    cfg.env_alias = "FFCC_RB";
    cfg.inject_flip_bits = uint16_t(env_int("FFCC_NET_INJECT_BITS", 0x0040));   // GBA Up: the menus read it
    RNetRbHost h{};
    h.snap_save = h_snap_save, h.snap_load = h_snap_load, h.snap_has = h_snap_has, h.snap_oldest = h_snap_oldest;
    h.snap_drop_after = h_snap_drop_after, h.publish = h_publish, h.resim_begin = h_resim_begin;
    h.resim_end = h_resim_end, h.digest_master = h_digest_master, h.digest_parts = h_digest_parts;
    h.decode_sample = h_decode, h.sanitize_row = h_sanitize, h.neutral_row = h_neutral;
    h.boot_digest_noted = h_boot_noted, h.request_return_to_lobby = h_return_to_lobby, h.log = h_log, h.now_ms = h_now;
    h.replay_from = h_replay_from;   // recomp-net patch 0014
    // identity: one build (the exe's own fingerprint is the same file on every peer here)
    rnet_rb_driver_set_identity(g_drv, 0x46464343u, 0x47434345u);
    // the session config seal through recomp-net's mod-set handshake (X-Men 2's shape): a peer whose
    // image differs from the host's is refused before tick 0 ("mod_set_mismatch"). A later session's seats have passed it
    if (!alive) rnet_rb_driver_set_modset(g_drv, g_seal.c_str(), &seal_check, nullptr);
    if (!rnet_rb_driver_start(g_drv, &cfg, &h)) fail("the rollback driver refused to start");
}

// The driver fiber's body (sim::set_driver): from the first boundary on, the session owns the game.
void driver_main() {
    g_f0 = ffcc::sim::field();
    g_t0 = port_vtime_since_boot();
    logf("NET start seat=%d seats=%d mode=%s D=%d P=%d F0=%u t0=%lld transport=%s session=%u bind=%s peer=%s keys=%s "
         "script_events=%zu digest=%d\n",
         g_cfg.seat, g_cfg.seats, g_cfg.rollback ? "rollback" : "delay", g_cfg.delay, g_cfg.prediction, g_f0,
         (long long)g_t0, g_cfg.hub ? "hub" : "lan", g_cfg.session_id, g_cfg.bind.c_str(), g_cfg.peer.c_str(),
         g_cfg.keys.c_str(), g_script.size(), g_digest ? 1 : 0);
    g_seal = seal_image();
    {
        std::string flat = g_seal;
        for (char& ch : flat) ch = ch == '\n' ? ';' : ch;
        logf("NET seal %s\n", flat.c_str());
    }
    start_session();
    ffcc::runtime::set_capture_hook(&on_capture);
    port_cmd_set_sealed_mode(1);   // the requests only from the sealed rows (bits 10-13), never a local binding
    if (g_cfg.rollback) {
        ffcc::sim::set_quiet_replays(true);
        start_driver(0);
        run_rollback();
    }
    run_delay();
}

bool g_active = false;

}  // namespace

namespace ffcc::net {

bool active() { return g_active; }
bool seat_here(int seat) { return g_active && seat >= 0 && seat < g_cfg.seats && (!g_alone || seat == g_cfg.seat) && !absent(seat); }
// What check_peers does on the other seats when this one says goodbye. A guest: the host alone goes on by itself, and with
// others left they go on together only where can_regroup says so (3-4 seats, nobody watching)
bool quit_ends_game() {
    if (!g_active || g_alone || g_cfg.spectator) return false;
    int guests = 0;
    for (int s = 1; s < g_cfg.seats; ++s) guests += s != g_cfg.seat && !absent(s);
    if (g_cfg.seat == 0) return guests > 0;
    return !env_on("FFCC_NET_KEEP_PLAYING") || (guests > 0 && !can_regroup());
}
bool host_saves() { return g_active && !g_alone && g_cfg.seat != 0; }
long long stall_ms() { return static_cast<long long>(g_stall_ms); }
bool spectator() { return g_active && g_cfg.spectator; }
unsigned desync_at_end() { return g_end_desync; }

void set_wait_hook(WaitHook hook) { g_wait_hook = hook; }
void set_end_hook(EndHook hook) { g_end_hook = hook; }

void card_op(const char* op, int result) {
    if (!g_active || !g_card.mounted || !op || std::strcmp(op, "writeA000") || result != 0) return;
    g_card.pending.push_back(g_last_tick);   // the save's last write: one save, at the tick being run
    {   // the image as this save left it (the commit at confirmation may already hold later writes)
        std::vector<uint8_t> img(aurora_card_rb_image(0, nullptr, 0));
        if (!img.empty()) aurora_card_rb_image(0, img.data(), img.size());
        g_card.pending_images.push_back(std::move(img));
    }
    ++g_card.recorded;
    logf("NET card save t=%u f=%u%s\n", g_last_tick, ffcc::sim::field(), ffcc::sim::replaying() ? " (replay)" : "");
}

void init() {
    if (!env_on("FFCC_NET")) return;
    Config& c = g_cfg;
    c.on = true;
    if (const char* m = env("FFCC_NET_MODE")) c.rollback = std::strcmp(m, "delay") != 0;
    c.seat = env_int("FFCC_NET_SEAT", 0);
    c.seats = env_int("FFCC_NET_SEATS", 2);
    // a spectator owns no seat. recomp-net's observer (local_slot == slot_count, a wire
    // slot past the seats that the LAN hub fans out to): its driver pins lockstep, admits a tick only on every
    // seat's wire row, never predicts, opens or follows an episode, and sends no input
    c.spectator = env_on("FFCC_NET_SPECTATOR");
    if (c.spectator) c.seat = c.seats;
    c.delay = env_int("FFCC_NET_DELAY", 2);
    c.prediction = env_int("FFCC_NET_PREDICTION", 6);
    c.session_id = uint32_t(std::strtoul(env("FFCC_NET_SESSION_ID") ? env("FFCC_NET_SESSION_ID") : "1", nullptr, 0));
    if (const char* v = env("FFCC_NET_BIND")) c.bind = v;
    if (const char* v = env("FFCC_NET_PEER")) c.peer = v;
    const char* t = env("FFCC_NET_TRANSPORT");
    c.hub = t ? !std::strcmp(t, "hub") : c.seats > 2;
    c.keys = env("FFCC_NET_KEYS") ? env("FFCC_NET_KEYS") : (env("FFCC_GBA_KEY_REPLAY") ? "replay" : "none");
    if (const char* tp = env("FFCC_NET_TEST_PAD")) {
        unsigned a = 0, b = 0, m = 0, from = 0;   // PERIOD[:HOLD[:MASK[:FROM]]]
        const int n = std::sscanf(tp, "%u:%u:%x:%u", &a, &b, &m, &from);
        c.test_period = a, c.test_hold = n >= 2 ? b : a / 2, c.test_mask = uint16_t(n >= 3 ? m : 0x0040);
        c.test_from = n >= 4 ? from : 0;
    }
    c.timeline_every = env_int("FFCC_NET_TIMELINE_EVERY", 1);
    if (c.timeline_every < 1) c.timeline_every = 1;
    // wall: how long a seat that ends alone keeps answering; a seat that ends with the others waits for them
    // (linger(), up to FFCC_NET_LINGER_MAX_MS), so no session result depends on it
    c.linger_ms = env_int("FFCC_NET_LINGER_MS", 1500);
    if (const char* tr = env("FFCC_NET_TRACE")) {   // LO:HI
        unsigned lo = 0, hi = 0;
        if (std::sscanf(tr, "%u:%u", &lo, &hi) == 2) g_trace_lo = lo, g_trace_hi = hi;
    }
    if (const char* sl = env("FFCC_NET_SLOW_FROM")) {   // TICK:MS[:N]
        unsigned from = 0, ms = 0, n = 0;
        const int got = std::sscanf(sl, "%u:%u:%u", &from, &ms, &n);
        if (got >= 2) g_slow_from = from, g_slow_ms = ms;
        if (got == 3) g_slow_count = n;
    }
    if (const char* q = env("FFCC_NET_QUIESCE_AT")) c.quiesce_at = std::atoll(q);
    c.stop_hold = env_int("FFCC_NET_STOP_HOLD", 1) != 0;
    c.spectators = env_int("FFCC_NET_SPECTATORS", 0);
    if (const char* it = env("FFCC_NET_INJECT_TICKS")) {   // A or A-B
        long long a = -1, b = -1;
        const int got = std::sscanf(it, "%lld-%lld", &a, &b);
        if (got >= 1 && a >= 0) c.inject_from = a, c.inject_to = got == 2 && b >= a ? b : a;
    }
    c.plant_under = env_int("FFCC_NET_PLANT_UNDER_RESTORE", 0) != 0;
    if (const char* p = env("FFCC_NET_PLANT")) {
        unsigned long long tk = 0;
        unsigned addr = 0;
        int only = -1;   // TICK:ADDR:SEAT: that seat alone plants (a harness that gives every seat one environment)
        const int n = std::sscanf(p, "%llu:%x:%d", &tk, &addr, &only);
        c.plant_tick = (n >= 3 && only != c.seat) ? -1 : (long long)tk;
        if (n >= 2) c.plant_addr = addr;
    }
    if (const char* p = env("FFCC_NET_PLANT_GBA")) {   // TICK:CHAN:OFFSET(hex):SEAT
        unsigned long long tk = 0;
        int ch = 0, only = -1;
        unsigned off = 0;
        if (std::sscanf(p, "%llu:%d:%x:%d", &tk, &ch, &off, &only) >= 3 && (only < 0 || only == c.seat))
            g_gplant_tick = (long long)tk, g_gplant_chan = ch, g_gplant_off = off;
    }
    // FFCC_NET_INJECT_SEATS=1,3: recomp-net's misprediction injector (FFCC_RB_FORCE_MISPREDICT, read by the
    // driver at its creation) on those seats only, for a harness that gives every seat one environment
    // (two seats opening episodes at one tick wedge the driver)
    if (const char* is = env("FFCC_NET_INJECT_SEATS")) {
        const std::string list = std::string(",") + is + ",";
        if (list.find("," + std::to_string(c.seat) + ",") == std::string::npos) {
#ifdef _WIN32
            _putenv_s("FFCC_RB_FORCE_MISPREDICT", "");
#else
            unsetenv("FFCC_RB_FORCE_MISPREDICT");
#endif
        }
    }
    if (const char* lp = env("FFCC_NET_LOG")) g_log = std::fopen(lp, "w");

    ffcc::status::set("net", 1LL);
    ffcc::status::set("net_mode", c.rollback ? "rollback" : "delay");
    ffcc::status::set("net_seat", (long long)c.seat);
    ffcc::status::set("net_seats", (long long)c.seats);
    ffcc::status::set("net_spectator", c.spectator ? 1LL : 0LL);
    if (c.spectator) {
        c.keys = "none";
        if (c.seats < 2 || c.seats >= kMaxSeats) fail("a spectator follows 2-7 players (FFCC_NET_SEATS): the relay's 8 slots hold its own");
        if (!c.hub) fail("a spectator needs the LAN hub (FFCC_NET_TRANSPORT=hub): the host relays to it");
        if (!c.rollback) fail("a spectator runs the players' session in rollback mode (it pins lockstep itself)");
        if (const char* m = env("FFCC_NET_SAVES"); m && std::strcmp(m, "off")) fail("a spectator never saves (FFCC_NET_SAVES)");
    } else if (c.seats < 2 || c.seats > kMaxSeats || c.seat < 0 || c.seat >= c.seats) {
        fail("FFCC_NET_SEAT/SEATS out of range");
    }
    if (!env_on("FFCC_NET_ALLOW_REMOTE") && (!loopback(c.bind) || !loopback(c.peer)))
        fail("a non-loopback address without FFCC_NET_ALLOW_REMOTE=1 (test sessions are loopback only)");
    if (!c.hub && c.seats > 2) fail("more than 2 seats need the LAN hub");
    if (c.keys == "replay") {
        const char* kp = env("FFCC_GBA_KEY_REPLAY");
        if (!kp || !load_script(kp, c.seat)) fail("FFCC_NET_KEYS=replay without a readable FFCC_GBA_KEY_REPLAY");
    }
    if (c.keys == "rows") {
        const char* kp = env("FFCC_NET_KEY_ROWS");
        if (!kp || !load_key_rows(kp)) fail("FFCC_NET_KEYS=rows without a readable FFCC_NET_KEY_ROWS");
    }
    if (c.keys == "ticks") {   // a recorded session's rows played back
        const char* kp = env("FFCC_NET_KEY_TICKS");
        if (!kp || !load_key_ticks(kp, c.seat)) fail("FFCC_NET_KEYS=ticks without a log of NET rows lines (FFCC_NET_KEY_TICKS)");
    }
    if (!ffcc::sim::on()) fail("netplay needs the sim step (FFCC_SIM_STEP is 0)");
    // "all" (netcli's default): the minigame's GBA program natively too; "cli" leaves it emulated, which a
    // correction can't rewind (a harness's control)
    if (const char* n = env("FFCC_GBA_NATIVE"); c.rollback && (!n || (std::strcmp(n, "all") && std::strcmp(n, "cli"))))
        fail("rollback needs the native GBA clients (FFCC_GBA_NATIVE=all; the emulated client has no snapshot, Y5)");
    g_digest = ffcc::state::enabled();
    if (c.rollback && !g_digest) fail("rollback needs the section table (port/p6/state.h not enabled)");
    // every peer's card writes held (Aurora patch 0031); the host commits once per confirmed save
    g_card.mounted = !ffcc::runtime::card_file().empty();
    g_card.apply = env_int("FFCC_NET_CARD_APPLY", 1) != 0;
    if (g_card.mounted) {
        if (env("FFCC_CARD_SYNC")) fail("a session's card needs Aurora's async writes (FFCC_CARD_SYNC is set)");
        aurora_card_set_hold(true);
    }
    // R13-R15 (port/p6/saves.h): the session's online-save mode and this player's own files
    if (const std::string why = ffcc::saves::init(c.seat, c.seats, c.session_id, g_card.mounted); !why.empty()) fail(why.c_str());
    // the loopback guard (port/p6/loopguard.h): unattended sessions never leave this machine
    if (!env_on("FFCC_NET_ALLOW_REMOTE")) {
        const int n = ffcc_loopguard_install();
        ffcc::status::set("net_loopguard_hooks", (long long)n);
    }
    ffcc::sim::set_driver(&driver_main);
    g_active = true;
}

// wall: check_peers' silence rule, the same 15 s (a seat silent that long has left, in the linger too)
static uint64_t silent_ms() { return silent_after_ms(); }

// The control (FFCC_NET_LINGER_RULE=tip): the earlier one. Every other seat's own rows reached our last sampled
// tick, less `slack`, or it has left (BYE) or gone silent. A seat counts only once it is occupied (remote_tip says so).
// Its fault: a tip is what a seat has SAMPLED, a delay ahead of what it has run; a seat that sealed its last
// rows and then stalled before running its last ticks counted as at the end, and our BYE stopped it mid-match.
static bool abandoned(int s);   // a seat the end left behind (below)
static bool peers_at_end_tip(uint32_t slack, int* behind_seat, uint32_t* behind_tip) {
    for (int s = 0; s < g_slot_count; ++s) {
        if (s == g_local_slot) continue;
        rnet_u32 tip = 0;
        if (!rnet_session_remote_tip(g_session, s, &tip)) continue;   // unoccupied
        if (abandoned(s) || rnet_session_peer_slot_disconnected(g_session, s, silent_ms())) continue;
        if (tip + slack < g_local_tip) {
            *behind_seat = s;
            *behind_tip = tip;
            return false;
        }
    }
    return true;
}

// the session's end by what each seat says it has done. A seat at the common end sends its
// END marker ("I ran my last tick and run no more", recomp-net patch 0017; re-sent every 50 ms while it lingers) and
// waits for every other seat's, or for the seat to leave (BYE) or go silent (the silence rule). In a hub session a
// guest whose host has left waits for no one: the host relays every datagram. Rollback: the driver's end_pump reads
// the markers (and the peers' commits, and answers their commit requests); delay mode (no driver): read here.
// and in delay mode a seat at its end serves its last input confirms (recomp-net patch 0022's
// serve_end): a seat admits a tick only with every seat's confirm for it, and confirms were re-sent only by a seat still
// admitting ticks, so one lost copy of a confirm for the last ticks left the seat that lost it waiting there for ever
// (R7 4p-60ms-2loss at 61a7f58: three seats at their end, seat 3 alive at tick 7535). FFCC_NET_END_SERVE=0: the control.
uint32_t g_end_sent_ms = 0;
void end_begin() {
    if (g_drv) {
        rnet_rb_driver_end(g_drv);
        return;
    }
    logf("NET end: our last tick %u -- telling every peer\n", g_last_tick);
}
void end_pump() {
    if (g_drv) {
        rnet_rb_driver_end_pump(g_drv);
        return;
    }
    delay_read_ends();
    static const bool serve = env_int("FFCC_NET_END_SERVE", 1) != 0;
    if (serve) rnet_session_serve_end(g_session);
    const uint32_t now = rbe_mono_ms();
    if (!g_end_sent_ms || now - g_end_sent_ms >= 50) {
        rnet_session_send_rb_sync(g_session, 0u, g_last_tick, rnet_session_sim_tick(g_session), 0u, rnet_u8(g_cfg.seat),
                                  RNET_RB_SYNC_OP_END, 0u);
        g_end_sent_ms = now | 1u;
    }
}
bool peer_ended(int s) { return g_drv ? rnet_rb_driver_peer_ended(g_drv, s, nullptr) != 0 : ((g_end_mask >> s) & 1u) != 0; }

// the end's wait is bounded for a seat that is heard but no longer moves. A seat at the common end
// waited for every other seat's END marker until the seat left (BYE), went silent (the silence rule: the product's 15 s,
// a harness's 1,800 s) or FFCC_NET_LINGER_MAX_MS passed (30 s; a harness's 1,800 s). A seat stuck short of its end but
// alive (R7's seat 3: pumping, its datagrams arriving, its input tip still) was none of these, so in a harness the three
// seats at their end waited until their own watchdogs killed them (exit 4, "crash", at 121 s). Now a seat that is heard
// (a datagram within kEndHeardMs) while neither its input tip nor its last commit has moved for FFCC_NET_END_IDLE_MS
// (10 s; a harness raises it with the silence rule, tools/seatwatch.py) is left behind, named in this seat's log and
// status (net_end_abandoned); this seat then ends as at any end (its BYE), and the seat left behind, still waiting, gets
// "a peer left ... after its last tick" (check_peers): that seat's failure, named, and no crash of the others. A seat
// quiet past kEndHeardMs (starved at a page-in, a long replay) is not judged by this rule: the silence rule's.
// FFCC_NET_END_IDLE_MS=0: the control (wait as before). (kEndHeardMs, end_idle_ms: above hold_for_stop, which uses them.)
uint32_t g_end_abandoned = 0;      // seats this seat's end left behind (heard, not moving)
std::string g_end_abandoned_why;
static bool abandoned(int s) { return s >= 0 && s < 32 && ((g_end_abandoned >> s) & 1u) != 0; }
struct EndWatch {
    uint64_t sig[32] = {};
    uint32_t moved_ms[32] = {};
    bool seen[32] = {};
};
// Each linger pump while some other seat isn't at its end: every such seat's progress (its input tip, and in rollback the
// last tick it committed), and how long it has been still while heard
static void end_watch(EndWatch* w, uint32_t el) {
    const uint32_t idle = end_idle_ms();
    for (int s = 0; s < g_slot_count && s < 32; ++s) {
        if (s == g_local_slot || abandoned(s)) continue;
        rnet_u32 tip = 0;
        if (!rnet_session_remote_tip(g_session, s, &tip)) continue;   // unoccupied
        if (peer_ended(s) || rnet_session_peer_slot_disconnected(g_session, s, silent_ms())) continue;
        uint32_t ran = 0;
        if (g_drv) rnet_rb_driver_peer_committed(g_drv, s, &ran);
        const uint64_t sig = (uint64_t(tip) << 32) | ran;
        const rnet_u64 age = rnet_session_peer_rx_age_ms(g_session, s);
        const bool quiet = age == RNET_PEER_RX_NEVER || age > kEndHeardMs;
        if (!w->seen[s] || sig != w->sig[s] || quiet) {
            w->seen[s] = true, w->sig[s] = sig, w->moved_ms[s] = el;
            continue;
        }
        if (!idle || el - w->moved_ms[s] < idle) continue;
        g_end_abandoned |= 1u << s;
        char b[200];
        std::snprintf(b, sizeof b, "seat %d (heard %llu ms ago; its input tip %u%s; nothing moved for %u ms)", s,
                      (unsigned long long)age, unsigned(tip), g_drv ? (", ran " + std::to_string(ran)).c_str() : "",
                      el - w->moved_ms[s]);
        g_end_abandoned_why += (g_end_abandoned_why.empty() ? "" : "; ") + std::string(b);
        logf("NET end: %s never reached its end -- this seat leaves without it\n", b);
    }
}

// behind_tick: the highest tick that seat has sent a commit for (what it has run; its input tip in delay mode)
static bool peers_ended(int* behind_seat, uint32_t* behind_tick) {
    const bool relay_gone = g_cfg.hub && g_cfg.seat != 0 && rnet_session_peer_slot_disconnected(g_session, 0, silent_ms());
    for (int s = 0; s < g_slot_count; ++s) {
        if (s == g_local_slot) continue;
        rnet_u32 tip = 0;
        if (!rnet_session_remote_tip(g_session, s, &tip)) continue;   // unoccupied
        if (relay_gone || peer_ended(s) || abandoned(s) || rnet_session_peer_slot_disconnected(g_session, s, silent_ms()))
            continue;
        uint32_t ran = tip;
        if (g_drv && !rnet_rb_driver_peer_committed(g_drv, s, &ran)) ran = 0;
        *behind_seat = s;
        *behind_tick = ran;
        return false;
    }
    return true;
}

// the end's confirmation wait. A seat at the common end stays (answering the peers' commit
// requests and asking for its own lost ones, the driver's end_pump) until it has confirmed through its last tick less
// one and every peer's END marker says the same of that peer (recomp-net patch 0020: the marker carries what its seat
// confirmed; a peer predating it isn't waited for). The wait gives up when nothing anywhere has confirmed more for
// FFCC_NET_LINGER_CONFIRM_IDLE_MS (a peer gone or forked: the session's other rules say which), never on a count of
// ticks or a time from the end: confirmations move one asked tick at a time (250 ms) under loss, however many.
struct EndConfirm {
    uint64_t sum = UINT64_MAX;   // this seat's confirmed + every peer's reported: moves while anyone confirms more
    uint32_t moved_ms = 0;       // linger's clock when it last moved
    bool waited = false, gave_up = false;
    std::string short_of;        // the seats still short (the last look)
};
static bool end_confirmed(bool by_end, uint32_t el, EndConfirm* c) {
    static const bool on = env_int("FFCC_NET_LINGER_CONFIRM", 1) != 0;
    if (!on || !by_end || !g_drv) return true;
    // wall: the confirmation wait's idle bound (nothing confirmed anywhere this long: give up, as before); the
    // harness raises it with the silence rule (tools/seatwatch.py harness_env), whose watch then judges a stuck seat
    static const uint32_t idle_ms = uint32_t(std::max(0, env_int("FFCC_NET_LINGER_CONFIRM_IDLE_MS", 10000)));
    const uint32_t own = drv_confirmed();
    uint64_t sum = own;
    std::string shortv;
    if (own + 1 < g_last_tick) shortv += " this seat at " + std::to_string(own) + " of " + std::to_string(g_last_tick);
    for (int s = 0; s < g_slot_count; ++s) {
        if (s == g_local_slot) continue;
        rnet_u32 tip = 0;
        if (!rnet_session_remote_tip(g_session, s, &tip)) continue;                    // unoccupied
        if (rnet_session_peer_slot_disconnected(g_session, s, silent_ms())) continue;   // left (its BYE or silence)
        uint32_t last = 0, through = 0;
        if (!rnet_rb_driver_peer_ended(g_drv, s, &last)) continue;
        if (!rnet_rb_driver_peer_end_confirmed(g_drv, s, &through)) continue;           // predates patch 0020
        sum += through;
        if (through + 1 < last)
            shortv += " seat " + std::to_string(s) + " at " + std::to_string(through) + " of " + std::to_string(last);
    }
    // the observers this seat relays to (the hub's host: every spectator's rows pass through it) still need
    // it until they have their end: each reports what it confirmed (recomp-net patch 0021). Observers refused after
    // tick 0 (patch 0019's "late" mask) follow nothing and aren't waited for; one that never reports, the idle rule ends
    // OFF by default (FFCC_NET_LINGER_OBSERVERS=1 turns it on): measured at 68146b6, the host waited 61 s and the
    // spectator still confirmed only through 7524 of 7534: its own chain waited for a corrected commit it never got, so the
    // relay leaving is not what leaves it short (open)
    static const bool observers = env_int("FFCC_NET_LINGER_OBSERVERS", 0) != 0;
    if (observers && g_cfg.hub && g_cfg.seat == 0) {
        const uint32_t obs = rnet_session_observers_seen(g_session) & ~rnet_session_observers_late(g_session);
        for (int o = 0; o < 32; ++o) {
            if (!(obs & (1u << o))) continue;
            uint32_t through = 0;
            if (!rnet_rb_driver_observer_end_confirmed(g_drv, o, &through)) {
                shortv += " observer " + std::to_string(o) + " (no report yet)";
                continue;
            }
            sum += through;
            if (through + 1 < g_last_tick)
                shortv += " observer " + std::to_string(o) + " at " + std::to_string(through) + " of " +
                          std::to_string(g_last_tick);
        }
    }
    // a seat that left takes its count out of the sum: no progress, so the clock runs on (2026-12-27: it started again and
    // the last seat waited twice as long)
    if (c->sum == UINT64_MAX || sum > c->sum) c->moved_ms = el;
    c->sum = sum;
    c->short_of = shortv;
    if (shortv.empty()) return true;
    if (!c->waited) logf("NET end waits for every seat to confirm its end:%s\n", shortv.c_str());
    c->waited = true;
    if (el - c->moved_ms >= idle_ms) {
        c->gave_up = true;
        return true;
    }
    return false;
}

// The end of a session. A seat's BYE ends the session for the others at once (check_peers:
// "a peer left"), so a seat that reaches a planned common end (FFCC_ROWS: every seat stops at the same
// row) first keeps serving its rows (lost datagrams re-sent, episodes answered) until every other seat
// has run to that end too, then FFCC_NET_LINGER_MS more (default 1,500), at most FFCC_NET_LINGER_MAX_MS
// (default 30,000). A fixed 1.5 s ended lossy sessions early: the other seat, still a few ticks short,
// got the BYE and stopped "a peer left or went silent" (exit 74; 2 % loss and the injector). Any
// other end (a player quits) lingers FFCC_NET_LINGER_MS alone: the others won't reach this seat's tick.
// "the others are at the end" is each seat's END marker (peers_ended), not its input tip; while the
// seat lingers the driver's end_pump reads the peers' commits (this seat's watermark can still reach the end),
// answers their commit requests and asks for a lost one of theirs. FFCC_NET_LINGER_RULE=tip: the old rule (control).
static void linger(const char* why) {
    // the planned ends every seat shares: its rows (FFCC_ROWS) and its trace stop (FFCC_TRACE_ROWS / FFCC_TRACE_STOP:
    // a session ending there held no end and confirmed nothing more); a quit, a crash or a refusal is no common end
    const bool common_end = why && (std::strcmp(why, "rows") == 0 || std::strcmp(why, "trace") == 0) &&
                            env_int("FFCC_NET_LINGER_WAIT", 1) != 0;
    static const bool tip_rule = env("FFCC_NET_LINGER_RULE") && !std::strcmp(env("FFCC_NET_LINGER_RULE"), "tip");
    const bool by_end = common_end && !tip_rule && !g_cfg.spectator;
    // wall: the wait for the others to reach this seat's end; past it the seat exits anyway (its own rows are
    // done), so a slow peer costs only this wait
    const uint32_t max_ms = uint32_t(std::max(0, env_int("FFCC_NET_LINGER_MAX_MS", 30000)));
    const uint32_t slack = uint32_t(std::max(0, env_int("FFCC_NET_LINGER_SLACK", 1)));
    const uint32_t t0 = rbe_mono_ms();
    uint32_t at_end = 0;   // ms (since t0) when every other seat had reached the end; 0 = not yet
    bool reached = !common_end;
    int behind = -1;
    uint32_t behind_tip = 0;
    EndConfirm confirm;
    EndWatch watch;   // a seat heard but still past FFCC_NET_END_IDLE_MS is left behind
    // a linger that pumps by pump_wire (a spectator's; a seat leaving alone; the tip rule's control)
    // reads the peers' commits into their chains, but the confirmed watermark moved only at a tick's finish or in the end's
    // end_pump, so it stayed where this party's last tick left it: the spectator ran every tick equal to the players'
    // and ended "confirmed through 7524 of 7534" (the players 7533), its last ~10 ticks' commits read in its linger and
    // never counted. Each pump now folds them in (recomp-net patch 0027); FFCC_NET_LINGER_FOLD=0: the control (as before)
    static const bool fold = env_int("FFCC_NET_LINGER_FOLD", 1) != 0;
    const uint32_t confirmed_at_last = g_drv ? drv_confirmed() : 0;
    if (by_end) end_begin();
    for (;;) {
        // a designed wait, bounded by the rules below (a seat's END, BYE, silence, or stillness while heard;
        // FFCC_NET_LINGER_MAX_MS), so progress for the game's watchdog: R7's three seats at their end were killed by it
        // at 121 s ("no trace row", exit 4) while they waited for the fourth
        ffcc::debug::alive();
        pump();
        if (by_end) end_pump();
        else {
            pump_wire();   // a spectator's (or the tip rule's) linger drains the episode wire too
            if (fold && g_drv) rnet_rb_driver_fold_commits(g_drv);   // and counts the commits it read
        }
        // a spectator at its end tells its host what it has confirmed (recomp-net patch 0021), so the
        // host, its relay, stays until it has its end
        if (g_cfg.spectator && g_drv) rnet_rb_driver_observer_end_report(g_drv);
        const uint32_t el = rbe_mono_ms() - t0;
        if (!reached && common_end) end_watch(&watch, el);
        if (!reached && (by_end ? peers_ended(&behind, &behind_tip) : peers_at_end_tip(slack, &behind, &behind_tip))) {
            reached = true;
            at_end = el;
        }
        // the end by the state it protects, not a fixed linger: a lossy link's last commits
        // are asked for one tick per 250 ms, so a seat could leave (BYE) while another was still short of its end
        // (R6 2p-60ms-5loss: seat 1 "confirmed through 4138 of 4196" after its 1.5 s). Each seat stays until it has
        // confirmed its own end and every peer's END marker says the same (recomp-net patch 0020), while any of them
        // still moves within FFCC_NET_LINGER_CONFIRM_IDLE_MS; FFCC_NET_LINGER_CONFIRM=0: the fixed linger (control)
        if (reached && el - at_end >= uint32_t(g_cfg.linger_ms) && end_confirmed(by_end, el, &confirm)) break;
        if (el >= std::max(max_ms, uint32_t(g_cfg.linger_ms))) break;
        rnet_session_wait_recv(g_session, 5);
    }
    const uint32_t ms = rbe_mono_ms() - t0;
    ffcc::status::set("net_linger_ms", (long long)ms);
    ffcc::status::set("net_linger_wait_ms", (long long)(common_end ? (reached ? at_end : ms) : 0));
    ffcc::status::set("net_linger_capped", (long long)(common_end && !reached));
    ffcc::status::set("net_linger_rule", common_end ? (by_end ? "end" : "tip") : "alone");
    // which seats' END markers are in (or why a seat was not waited for) and what each had run (its last commit
    // read: under the tip rule, the control, what it had run when this seat judged it at the end)
    std::string ended;
    if (common_end) {
        for (int s = 0; s < g_slot_count; ++s) {
            if (s == g_local_slot) continue;
            uint32_t ran = 0;
            const bool has_ran = g_drv && rnet_rb_driver_peer_committed(g_drv, s, &ran);
            ended += " seat " + std::to_string(s) + (peer_ended(s) ? " ended" :
                     rnet_session_peer_slot_disconnected(g_session, s, silent_ms()) ? " left" :
                     abandoned(s) ? " abandoned" : " playing") +
                     (has_ran ? " ran " + std::to_string(ran) : std::string());
        }
    }
    // the seats this end left behind (heard, still), and why
    ffcc::status::set("net_end_abandoned", (long long)g_end_abandoned);
    if (g_end_abandoned) ffcc::status::set("net_end_abandoned_why", g_end_abandoned_why.c_str());
    if (!g_drv && g_session) {   // patch 0022: the confirms this seat's end served, and those its plant withheld in play
        ffcc::status::set("net_end_served", (long long)rnet_session_end_served(g_session));
        ffcc::status::set("net_confirm_held", (long long)rnet_session_confirm_held(g_session));
    }
    if (by_end) {
        uint32_t answered = 0, asked = 0, ignored = 0;
        if (g_drv) rnet_rb_driver_end_stats(g_drv, &answered, &asked, &ignored);
        ended += "; commit requests answered " + std::to_string(answered) + ", asked " + std::to_string(asked) +
                 ", episode wire dropped " + std::to_string(ignored);
        if (!g_drv) ended += "; input confirms served " + std::to_string(rnet_session_end_served(g_session));
        ffcc::status::set("net_end_answered", (long long)answered);
        ffcc::status::set("net_end_asked", (long long)asked);
        ffcc::status::set("net_end_dropped", (long long)ignored);
        // whether the end waited for a seat's confirmations, and whether it gave up (nothing confirmed
        // anywhere for FFCC_NET_LINGER_CONFIRM_IDLE_MS: a peer gone or forked)
        if (confirm.waited)
            ended += confirm.gave_up ? "; confirmations GAVE UP short of:" + confirm.short_of
                                     : "; waited for every seat to confirm its end";
        ffcc::status::set("net_end_confirm_waited", (long long)confirm.waited);
        ffcc::status::set("net_end_confirm_gave_up", (long long)confirm.gave_up);
    }
    if (common_end)
        logf("NET linger %s: %u ms (others at the end after %u ms; tip %u%s; rule %s%s)\n", reached ? "done" : "CAPPED", ms,
             reached ? at_end : ms, g_local_tip, reached ? "" : (" seat " + std::to_string(behind) + " at " +
                                                                 std::to_string(behind_tip)).c_str(),
             by_end ? "end" : "tip", ended.c_str());
    // what a pump_wire linger's reads added to the watermark (its control's end is the first number)
    if (g_drv && !by_end) {
        uint32_t overflow = 0;
        const uint32_t held = rnet_rb_driver_commits_held(g_drv, &overflow);
        const uint32_t after = drv_confirmed();
        logf("NET end fold: confirmed through %u at the last tick, %u after the linger (fold %s; commits still held %u, "
             "let in early %u)\n", confirmed_at_last, after, fold ? "on" : "off", held, overflow);
        ffcc::status::set("net_end_confirmed_at_last", (long long)confirmed_at_last);
        ffcc::status::set("net_end_fold", (long long)fold);
    }
}

// FFCC_NET_PLANT_END_SILENT=SEAT (R5's "end_silent" case): that seat, at a common end, stays in the
// session (pumping, so it is heard) but neither announces its end nor serves anything, as R7's seat 3 sat one tick short
// of it, alive: the others' end must leave it behind after FFCC_NET_END_IDLE_MS, not wait for their watchdogs. It leaves
// when the others have gone (their BYE: check_peers ends it "a peer left ... after its last tick", exit 74), or after
// FFCC_NET_LINGER_MAX_MS. Never set outside a test.
static void end_silent_plant() {
    logf("NET PLANT end silent: seat %d at its end (tick %u) announces nothing and serves nothing\n", g_cfg.seat,
         g_last_tick);
    // wall: the plant's own cap (the linger's), not a bound a result is judged by: the others' end is the subject
    const uint32_t max_ms = uint32_t(std::max(0, env_int("FFCC_NET_LINGER_MAX_MS", 30000)));
    const uint32_t t0 = rbe_mono_ms();
    while (rbe_mono_ms() - t0 < max_ms) {
        ffcc::debug::alive();
        pump();
        if (g_drv) pump_wire();   // the episode wire read and dropped (no END marker, no commit answered)
        else delay_read_ends();
        check_peers(sim_now());
        rnet_session_wait_recv(g_session, 5);
    }
    logf("NET PLANT end silent: %u ms and the others still here\n", rbe_mono_ms() - t0);
}

void finish(const char* why) {
    if (!g_active) return;
    if (g_session && !g_alone) {   // the peers still running get the last rows (lost datagrams re-sent), then BYE
        static const int silent_seat = env_int("FFCC_NET_PLANT_END_SILENT", -1);
        const bool common_end = why && (!std::strcmp(why, "rows") || !std::strcmp(why, "trace"));
        if (silent_seat == g_cfg.seat && common_end && !g_cfg.spectator) end_silent_plant();
        else linger(why);
        rnet_session_send_bye(g_session);
    }
    {   // the link simulator's totals (recomp-net patch 0022): a run with any overflow ran a link
        // other than the configured one (its datagrams past the queue's cap delivered undelayed); a harness judges it
        RNetLinkSimStats ls{};
        if (rnet_link_sim_stats(&ls)) {
            ffcc::status::set("net_sim_held", (long long)ls.held);
            ffcc::status::set("net_sim_dropped", (long long)ls.dropped);
            ffcc::status::set("net_sim_overflow", (long long)ls.overflow);
            ffcc::status::set("net_sim_peak", (long long)ls.peak);
            ffcc::status::set("net_sim_cap", (long long)ls.max);
            logf("NET link simulator latency_ms=%u loss_pct=%u held=%llu dropped=%llu overflow=%llu peak=%u cap=%u\n",
                 ls.latency_ms, ls.loss_pct, (unsigned long long)ls.held, (unsigned long long)ls.dropped,
                 (unsigned long long)ls.overflow, ls.peak, ls.max);
        }
    }
    const uint32_t confirmed = g_alone ? g_last_tick : g_drv ? drv_confirmed() : 0;
    // the ticks the linger confirmed (end_pump read the peers' last commits) are confirmed ticks: their
    // TL lines, and their saves committed, before a visitor's gains go home (its own confirmed saves only)
    if (g_drv) {
        tl_flush(confirmed + 1);
        card_confirm(confirmed);
        ffcc::ach::net_confirmed(confirmed + 1);   // what the end confirmed; never the ticks past it
        // and the trace rows those ticks made (the rows before the game's row at the boundary after the
        // last confirmed tick): what two seats' traces may be compared over (tools/p6/net_tests.py _judge)
        const TlEntry& after = g_tl[(confirmed + 1) % kTl];
        const long long rows = after.tick == confirmed + 1 ? after.row : -1;
        logf("NET end confirmed through %u of %u (the last tick, left in; the trace rows before %lld)\n", confirmed,
             g_last_tick, rows);
        ffcc::status::set("net_end_confirmed", (long long)confirmed);
        ffcc::status::set("net_end_last_tick", (long long)g_last_tick);
        ffcc::status::set("net_end_confirmed_rows", rows);
        if (g_stuck_tick != UINT32_MAX && confirmed != UINT32_MAX && confirmed >= g_stuck_tick) {
            ++g_chain_moved;   // a suspicion the end's commits cleared (the same line as in play)
            logf("NET chain moved tick=%u after %u ms (confirmed: slow, not stuck; at the end)\n", g_stuck_tick,
                 rbe_mono_ms() - g_stuck_ms);
            g_stuck_tick = UINT32_MAX;
        }
        if (!g_alone) end_fork(confirmed);   // a fork the session ended on, named
    }
    ffcc::saves::finish();   // a visitor's gains go home (its own confirmed saves only)
    // what this peer ran past the watermark (a fork stops it: R5 names the partition from these)
    g_tl_unconfirmed = true;
    tl_flush(g_last_tick + 1);
    {   // what reached this seat's socket (recomp-net patch 0010)
        unsigned rx = 0, refused = 0, sources = 0;
        rnet_rx_diag_counts(&rx, &refused, &sources);
        ffcc::status::set("net_rx_datagrams", (long long)rx);
        ffcc::status::set("net_rx_refused", (long long)refused);
        ffcc::status::set("net_rx_sources", (long long)sources);
        // and what it sent (recomp-net patch 0025: the socket's sends, a hub host's relays included)
        rnet_u64 tx = 0, txb = 0;
        if (g_session) rnet_session_tx_stats(g_session, &tx, &txb);
        ffcc::status::set("net_tx_datagrams", (long long)tx);
        ffcc::status::set("net_tx_bytes", (long long)txb);
        logf("NET rx summary datagrams=%u refused=%u sources=%u tx_datagrams=%llu tx_bytes=%llu\n", rx, refused, sources,
             (unsigned long long)tx, (unsigned long long)txb);
        if (!rx) say("nothing at all arrived on %s: no other player's packet reached this PC", g_cfg.bind.c_str());
    }
    ffcc::status::set("net_live_ticks", (long long)g_live);
    ffcc::status::set("net_rows_lines", (long long)g_rows_lines);   // the recorded rows' lines
    ffcc::status::set("net_replayed_ticks", (long long)g_replayed);
    ffcc::status::set("net_snap_saves", (long long)g_snap_saves);
    ffcc::status::set("net_snap_refused", (long long)g_snap_refused);
    ffcc::status::set("net_snap_loads", (long long)g_snap_loads);
    ffcc::status::set("net_load_refused", (long long)g_load_refused);
    ffcc::status::set("net_replay_saved", (long long)g_replay_saved);       // at the floor
    ffcc::status::set("net_replay_unsaved", (long long)g_replay_unsaved);
    ffcc::status::set("net_stall_ms", (long long)g_stall_ms);
    ffcc::status::set("net_start_wait_ms", (long long)g_start_wait_ms);   // the session's own waits
    ffcc::status::set("net_card_apply_ms", (long long)g_card_apply_ms);
    ffcc::status::set("net_boot_wait_ms", (long long)g_boot_wait_ms);
    ffcc::status::set("net_boot_result", g_boot_result);
    ffcc::status::set("net_wm_gap_max", (long long)g_wm_gap_max);
    ffcc::status::set("net_wm_still_max_ms", (long long)g_wm_still_max);
    ffcc::status::set("net_chain_stuck", (long long)g_chain_stuck);
    ffcc::status::set("net_chain_moved", (long long)g_chain_moved);
    ffcc::status::set("net_timeline_lines", (long long)g_tl_lines);
    ffcc::status::set("net_timeline_gaps", (long long)g_tl_gaps);
    ffcc::status::set("net_f0", (long long)g_f0);
    ffcc::status::set("net_lockstep_ticks", (long long)g_lockstep_ticks);
    ffcc::status::set("net_boot_lockstep_ticks", (long long)g_boot_lockstep_ticks);
    ffcc::status::set("net_lockstep_wait_ms", (long long)g_lockstep_wait_ms);
    ffcc::status::set("net_stop_hold_ticks", (long long)g_stop_hold_ticks);
    ffcc::status::set("net_stop_hold_ms", (long long)g_stop_hold_ms);
    ffcc::status::set("net_stop_ready_wait", (long long)g_stop_ready_wait);
    if (g_session) {   // episode-control datagrams a full queue refused; the observers the host met
        ffcc::status::set("net_rb_ctrl_dropped", (long long)rnet_session_rb_ctrl_dropped(g_session));
        // the queues' capacity, the most one held at once, and what each kind brought (recomp-net patch 0024)
        RNetRbCtrlStats cs{};
        rnet_session_rb_ctrl_stats(g_session, &cs);
        static const char* const kinds[RNET_RB_CTRL_KINDS] = {"sync", "seal", "base", "post", "resolved"};
        ffcc::status::set("net_rb_ctrl_cap", (long long)cs.cap);
        ffcc::status::set("net_rb_ctrl_peak", (long long)cs.peak);
        ffcc::status::set("net_rb_ctrl_peak_kind", kinds[cs.peak_kind >= 0 && cs.peak_kind < RNET_RB_CTRL_KINDS ? cs.peak_kind : 0]);
        for (int k = 0; k < RNET_RB_CTRL_KINDS; ++k) {
            ffcc::status::put("net_rb_ctrl_rx", kinds[k], std::to_string(cs.rx[k]).c_str());
            ffcc::status::put("net_rb_ctrl_refused", kinds[k], std::to_string(cs.drop[k]).c_str());
        }
        ffcc::status::set("net_observers_seen", (long long)rnet_session_observers_seen(g_session));
        ffcc::status::set("net_observers_started_late", (long long)rnet_session_observers_started(g_session));
        ffcc::status::set("net_observers_refused", (long long)rnet_session_observers_late(g_session));
        // an observer's lost rows asked for and the hub's answers (recomp-net patch 0028)
        RNetObsRowStats ob{};
        rnet_session_observer_rows(g_session, &ob);
        const std::pair<const char*, rnet_u32> obs_rows[] = {
            {"window_drops", ob.window_drops}, {"requests", ob.requests}, {"answer_rows", ob.answer_rows},
            {"plant_n", ob.plant_n}, {"plant_dropped", ob.plant_dropped}, {"plant_released", ob.plant_released},
            {"plant_late_copies", ob.plant_late_copies}, {"plant_recovered", ob.plant_recovered},
            {"requests_seen", ob.requests_seen}, {"answers", ob.answers},
            {"rows_sent", ob.rows_sent}, {"rows_unavailable", ob.rows_unavailable}};
        for (const auto& [k, v] : obs_rows) ffcc::status::put("net_observer_rows", k, std::to_string(v).c_str());
        if (g_cfg.spectator || ob.requests_seen)
            logf("NET observer rows: refused outside the window %u, requests %u, rows from answers %u; plant %u rows, "
                 "%u copies refused, %u released, %u late copies, %u recovered; as host: requests %u seen, %u answer "
                 "packets, %u rows sent, %u first rows not held\n", ob.window_drops, ob.requests, ob.answer_rows, ob.plant_n,
                 ob.plant_dropped, ob.plant_released, ob.plant_late_copies, ob.plant_recovered, ob.requests_seen,
                 ob.answers, ob.rows_sent, ob.rows_unavailable);
    }
    ffcc::status::set("net_owed_ticks", (long long)g_owed_ticks);
    ffcc::status::set("net_owed_snapshots", ffcc::state::owed_snapshots() ? 1LL : 0LL);
    ffcc::status::set("net_sim_steps", (long long)ffcc::sim::steps());
    {   // R8
        const Card& c = g_card;
        u32 held = 0, commits = 0;
        aurora_card_hold_stats(&held, &commits);
        char hx[24];
        std::snprintf(hx, sizeof hx, "%016llx", (unsigned long long)c.hash);
        ffcc::status::set("net_card_role", (g_cfg.spectator ? "spectator" : g_cfg.seat == 0 ? "host" : "guest"));
        ffcc::status::set("net_card_mounted", c.mounted ? 1LL : 0LL);
        ffcc::status::set("net_card_settled", c.done ? 1LL : 0LL);
        ffcc::status::set("net_card_applied", c.applied ? 1LL : 0LL);
        ffcc::status::set("net_card_hash", hx);
        ffcc::status::set("net_card_bytes", (long long)c.image.size());
        ffcc::status::set("net_card_settled_field", (long long)c.done_field);
        ffcc::status::set("net_village_fetches", (long long)c.fetches);
        ffcc::status::set("net_card_saves", (long long)c.saves);           // confirmed saves
        ffcc::status::set("net_card_saves_recorded", (long long)c.recorded);   // incl. replays
        ffcc::status::set("net_card_saves_dropped", (long long)c.dropped);
        ffcc::status::set("net_card_saves_pending", (long long)c.pending.size());
        ffcc::status::set("net_card_commits", (long long)c.commits);
        ffcc::status::set("net_card_held_ops", (long long)held);
        ffcc::status::set("net_card_aurora_commits", (long long)commits);
        logf("NET card summary role=%s settled=%d applied=%d saves=%llu recorded=%llu dropped=%llu pending=%zu commits=%llu "
             "held_ops=%u\n", (g_cfg.spectator ? "spectator" : g_cfg.seat == 0 ? "host" : "guest"), c.done ? 1 : 0, c.applied ? 1 : 0,
             (unsigned long long)c.saves, (unsigned long long)c.recorded, (unsigned long long)c.dropped, c.pending.size(),
             (unsigned long long)c.commits, unsigned(held));
    }
    {
        unsigned hooks = 0, allowed = 0, refused = 0;
        char first[96];
        ffcc_loopguard_stats(&hooks, &allowed, &refused, first, sizeof first);
        ffcc::status::set("net_loopguard_allowed", (long long)allowed);
        ffcc::status::set("net_loopguard_refused", (long long)refused);
        if (refused) ffcc::status::set("net_loopguard_first_refused", first);
        logf("NET loopguard hooks=%u allowed=%u refused=%u%s%s\n", hooks, allowed, refused, refused ? " first=" : "", first);
    }
    if (g_drv) {
        ffcc::status::set("net_episodes", (long long)count_all(rnet_rb_driver_episode_count, g_past.episodes));
        ffcc::status::set("net_invents", (long long)count_all(rnet_rb_driver_invent_count, g_past.invents));
        ffcc::status::set("net_desyncs", (long long)count_all(rnet_rb_driver_desync_count, g_past.desyncs));
        ffcc::status::set("net_confirmed", (long long)confirmed);
    }
    logf("NET summary live=%llu replayed=%llu sim_steps=%llu saves=%llu refused=%llu loads=%llu load_refused=%llu "
         "stall_ms=%llu lockstep=%llu lockstep_wait_ms=%llu owed_ticks=%llu tl=%llu gaps=%llu episodes=%u invents=%u "
         "desyncs=%u confirmed=%u start_wait_ms=%u card_apply_ms=%u boot_wait_ms=%u wm_gap_max=%u wm_still_max_ms=%u "
         "chain_stuck=%u chain_moved=%u self_gap_max_ms=%u self_stalls=%u stop_holds=%llu stop_hold_ms=%llu stop_ready_wait=%llu\n",
         (unsigned long long)g_live, (unsigned long long)g_replayed, (unsigned long long)ffcc::sim::steps(),
         (unsigned long long)g_snap_saves, (unsigned long long)g_snap_refused, (unsigned long long)g_snap_loads,
         (unsigned long long)g_load_refused, (unsigned long long)g_stall_ms, (unsigned long long)g_lockstep_ticks,
         (unsigned long long)g_lockstep_wait_ms, (unsigned long long)g_owed_ticks, (unsigned long long)g_tl_lines,
         (unsigned long long)g_tl_gaps,
         count_all(rnet_rb_driver_episode_count, g_past.episodes), count_all(rnet_rb_driver_invent_count, g_past.invents),
         count_all(rnet_rb_driver_desync_count, g_past.desyncs), confirmed, g_start_wait_ms, g_card_apply_ms, g_boot_wait_ms,
         g_wm_gap_max, g_wm_still_max, g_chain_stuck, g_chain_moved, g_self_gap_max_ms, g_self_stalls,
         (unsigned long long)g_stop_hold_ticks, (unsigned long long)g_stop_hold_ms,
         (unsigned long long)g_stop_ready_wait);
    if (g_log) std::fflush(g_log);
}

}  // namespace ffcc::net
