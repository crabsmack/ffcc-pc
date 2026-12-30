// port/runtime/cmd_request.cpp: see cmd_request.h (direct command buttons).
#include "cmd_request.h"

#include <SDL3/SDL.h>
#include <aurora/pad.hpp>
#include <dolphin/pad.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "../debug/play_record.h"
#include "../options.h"
#include "../status.h"
#include "pad_defaults.h"
#include "runtime.h"

namespace ffcc::cmdreq {
namespace {

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

struct Event {
    uint32_t row;
    uint8_t port, slot;
};

bool g_map_back = false;      // the option gba_menu_close=map (this PC's players)
bool g_direct = false;        // the option: the C-stick's directions and keys 1-8
bool g_live = false;          // the Controls page's command buttons are read (a player's own devices)
bool g_replay = false;        // FFCC_CMD_REPLAY: the requests from the file, no bindings
bool g_live_keys = false;     // keys 1-8 read from the host keyboard (live play only)
bool g_plant_wrong = false;   // FFCC_CMD_PLANT=wrong_slot
const char* g_record = nullptr;
const char* g_pad_record = nullptr;
FILE* g_log = nullptr;
Observer g_observer = nullptr;
std::multimap<uint32_t, Event> g_events;   // the replayed requests by row
std::vector<Event> g_made;                 // the requests made (FFCC_CMD_RECORD)
std::vector<uint8_t> g_pads;               // FFCC_PAD_RECORD's records
long long g_pad_rows = 0, g_pad_first_row = -1;
int g_req[4] = {-1, -1, -1, -1};           // this frame's request per port
bool g_taken[4];                           // the game read it (applied or rejected)
long long g_req_row = -1;
int g_prev[4] = {-1, -1, -1, -1};          // the binding held at the last frame (edges)
long long g_made_n = 0, g_applied_n = 0, g_dropped_n = 0;

void log_line(char kind, long long row, int port, int slot) {
    if (g_log) std::fprintf(g_log, "%c,%lld,%d,%d\n", kind, row, port, slot);
}

bool load_replay(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
    if (!f) return false;
    unsigned char h[16];
    bool ok = std::fread(h, 1, 16, f) == 16 && !std::memcmp(h, "FFCCCMD1", 8);
    const auto le32 = [](const unsigned char* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    if (ok) ok = le32(h + 8) == 1;
    const uint32_t n = ok ? le32(h + 12) : 0;
    for (uint32_t i = 0; ok && i < n; ++i) {
        unsigned char e[8];
        ok = std::fread(e, 1, 8, f) == 8;
        if (ok && e[4] < 4 && e[5] < 8) g_events.emplace(le32(e), Event{le32(e), e[4], e[5]});
    }
    std::fclose(f);
    return ok;
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
}

// The dropped requests of the frame that ended: made, never taken by the game's command().
void close_frame() {
    if (g_req_row < 0) return;
    for (int p = 0; p < 4; ++p)
        if (g_req[p] >= 0 && !g_taken[p]) {
            ++g_dropped_n;
            log_line('D', g_req_row, p, g_req[p]);
        }
}

// The C-stick binding of a pad: up 0, right 1, down 2, left 3 (the dominant axis past the threshold).
int stick_slot(const PADStatus& pad) {
    const int x = pad.substickX, y = pad.substickY;
    if (x * x + y * y < kStickThreshold * kStickThreshold) return -1;
    if (std::abs(y) >= std::abs(x)) return y > 0 ? 0 : 2;
    return x > 0 ? 1 : 3;
}

int key_slot() {
    if (!g_live_keys) return -1;
    int n = 0;
    const bool* keys = SDL_GetKeyboardState(&n);
    if (!keys) return -1;
    for (int k = 0; k < 8; ++k) {
        const int sc = SDL_SCANCODE_1 + k;   // 1..8 (SDL_SCANCODE_1 .. SDL_SCANCODE_8 are consecutive)
        if (sc < n && keys[sc]) return k;
    }
    return -1;
}

}  // namespace

void set_observer(Observer observer) { g_observer = observer; }

void log_text(const char* line) {
    if (g_log) std::fprintf(g_log, "%s\n", line);
}

int binding(const PADStatus& pad, int port) {
    if (g_replay) return -1;
    if (g_live && port >= 0 && port < 4) {
        // a stick held between two directions holds both: the first one pressed stays the one
        static int last[4] = {-1, -1, -1, -1};
        const auto& state = aurora::pad::gameplay_state(uint32_t(port));
        const auto held = [&](int i) { return state.value(ffcc::pads::action(i + 1)) >= 0.5f; };
        int& now = last[port];
        if (now < 0 || !held(now)) {
            now = -1;
            for (int i = 0; i < ffcc::pads::kCommands && now < 0; ++i)
                if (held(i)) now = i;
        }
        if (now >= 0) return now;
    }
    if (!g_direct) return -1;
    if (port == 0) {
        const int k = key_slot();
        if (k >= 0) return k;
    }
    return pad.err == PAD_ERR_NONE ? stick_slot(pad) : -1;
}

void init() {
    g_direct = ffcc::options::on("direct_commands");
    g_map_back = ffcc::options::get("gba_menu_close") == "map";
    if (const char* p = env("FFCC_CMD_LOG")) g_log = std::fopen(p, "w");
    const char* headless = env("FFCC_HEADLESS");
    const bool hidden = headless && !std::strcmp(headless, "1");
    g_live = env("FFCC_TEST_PADS") || (!env("FFCC_PAD_REPLAY") && !hidden);   // the test pads' buttons beside a replay too
    if (!g_direct) return;
    if (const char* r = env("FFCC_CMD_REPLAY")) {
        g_replay = true;
        if (!load_replay(r)) ffcc::status::set("cmd_replay_error", r);
        ffcc::status::set("cmd_replay_events", static_cast<long long>(g_events.size()));
    }
    g_live_keys = !g_replay && !env("FFCC_PAD_REPLAY") && !hidden;
    g_record = env("FFCC_CMD_RECORD");
    g_pad_record = env("FFCC_PAD_RECORD");
    if (const char* p = env("FFCC_CMD_PLANT"); p && !std::strcmp(p, "wrong_slot")) {
        g_plant_wrong = true;
        ffcc::status::set("cmd_plant", "wrong_slot");
    }
}

void finish() {
    close_frame();
    g_req_row = -1;
    if (g_log) {
        std::fflush(g_log);
        std::fclose(g_log);
        g_log = nullptr;
    }
    if (!g_direct && !g_made_n) return;
    ffcc::status::set("cmd_requests", g_made_n);
    ffcc::status::set("cmd_applied", g_applied_n);
    ffcc::status::set("cmd_dropped", g_dropped_n);
    if (g_record) {
        std::vector<uint8_t> out(reinterpret_cast<const uint8_t*>("FFCCCMD1"), reinterpret_cast<const uint8_t*>("FFCCCMD1") + 8);
        put32(out, 1);
        put32(out, uint32_t(g_made.size()));
        for (const Event& e : g_made) {
            put32(out, e.row);
            out.push_back(e.port);
            out.push_back(e.slot);
            out.push_back(0);
            out.push_back(0);
        }
        if (FILE* f = std::fopen(g_record, "wb")) {
            std::fwrite(out.data(), 1, out.size(), f);
            std::fclose(f);
        }
    }
    if (g_pad_record && g_pad_first_row == 0) {   // a file whose record k is row k (from the first frame)
        std::vector<uint8_t> out(reinterpret_cast<const uint8_t*>("FFCCPAD1"), reinterpret_cast<const uint8_t*>("FFCCPAD1") + 8);
        put32(out, 1);
        put32(out, uint32_t(g_pad_rows));
        put32(out, 4);
        put32(out, 12);
        put32(out, 0);
        put32(out, 0);
        out.insert(out.end(), g_pads.begin(), g_pads.end());
        if (FILE* f = std::fopen(g_pad_record, "wb")) {
            std::fwrite(out.data(), 1, out.size(), f);
            std::fclose(f);
        }
    }
}

}  // namespace ffcc::cmdreq

using namespace ffcc::cmdreq;

// P6 (port/p6/sim.h SimInputs.cmd): in a session every player's held command button is a sealed input, applied
// at the field boundary it belongs to; the field it goes down in makes the request the next game frame's
// port_cmd_input takes. Nothing from the local bindings or a replay file then, and no option decides it: every
// machine must apply the other players' requests. g_sealed and g_sealed_held are plain data among this file's
// statics, so the snapshot holds them (a request sealed in a rolled-back field comes back with the state).
static int g_sealed[4] = {-1, -1, -1, -1}, g_sealed_held[4] = {-1, -1, -1, -1};
static bool g_sealed_mode = false;
extern "C" void port_cmd_set_sealed_mode(int on) { g_sealed_mode = on != 0; }
static bool g_sealed_map[8] = {};   // each seat's gba_menu_close, as its rows say it
extern "C" int port_gba_map_back(int port) {
    if (port < 0 || port >= 8) return 0;
    return (g_sealed_mode ? g_sealed_map[port] : g_map_back) ? 1 : 0;
}
extern "C" void port_cmd_seal(int port, int slot) {
    if (!g_sealed_mode || port < 0 || port >= 8) return;
    if (slot < 0 || slot == kMapBack) g_sealed_map[port] = slot == kMapBack;
    if (slot >= kMapBack) slot = -1;
    if (port >= 4) return;
    if (slot >= 0 && slot < 8 && slot != g_sealed_held[port]) g_sealed[port] = slot;
    g_sealed_held[port] = slot;
}

static void take_requests(PADStatus* status, long long row);

extern "C" void port_cmd_input(PADStatus* status) {
    const long long row = ffcc::runtime::current_row();
    if (g_observer && g_log) g_observer(row, g_log);
    take_requests(status, row);
    ffcc::playrec::inputs(row, status, g_req);   // a playtest build's recording
}

static void take_requests(PADStatus* status, long long row) {
    close_frame();
    g_req_row = row;
    for (int p = 0; p < 4; ++p) {
        g_req[p] = -1;
        g_taken[p] = false;
    }
    if (g_sealed_mode) {   // the session's sealed requests only (applied at their field's boundary)
        for (int p = 0; p < 4; ++p) {
            g_req[p] = g_sealed[p];
            g_sealed[p] = -1;
        }
    } else if (g_replay) {
        const auto range = g_events.equal_range(uint32_t(row));
        for (auto it = range.first; it != range.second; ++it) g_req[it->second.port] = it->second.slot;
    } else {
        for (int p = 0; p < 4; ++p) {
            const int b = binding(status[p], p);
            if (b >= 0) {
                if (status[p].err == PAD_ERR_NONE) {   // a GameCube pad: A held, the C-stick centred
                    status[p].button |= PAD_BUTTON_A;
                    status[p].substickX = status[p].substickY = 0;
                }
                if (b != g_prev[p]) g_req[p] = b;
            }
            g_prev[p] = b;
        }
    }
    for (int p = 0; p < 4; ++p)
        if (g_req[p] >= 0) {
            ++g_made_n;
            log_line('R', row, p, g_req[p]);
            if (g_record) g_made.push_back(Event{uint32_t(row), uint8_t(p), uint8_t(g_req[p])});
        }
    if (g_pad_record) {
        if (g_pad_first_row < 0) g_pad_first_row = row;
        if (row - g_pad_first_row == g_pad_rows) {
            for (int p = 0; p < 4; ++p) {
                const PADStatus& s = status[p];
                g_pads.push_back(uint8_t(s.button));
                g_pads.push_back(uint8_t(s.button >> 8));
                g_pads.push_back(uint8_t(s.stickX));
                g_pads.push_back(uint8_t(s.stickY));
                g_pads.push_back(uint8_t(s.substickX));
                g_pads.push_back(uint8_t(s.substickY));
                g_pads.push_back(s.triggerLeft);
                g_pads.push_back(s.triggerRight);
                g_pads.push_back(s.analogA);
                g_pads.push_back(s.analogB);
                g_pads.push_back(uint8_t(s.err));
                g_pads.push_back(0);
            }
            ++g_pad_rows;
        }
    }
}

extern "C" int port_cmd_request(int port) {
    if (port < 0 || port >= 4) return -1;
    return g_req[port];
}

extern "C" int port_cmd_slot(int port, int slot, int num_slots) {
    (void)port;
    if (!g_plant_wrong || num_slots <= 0) return slot;
    return (slot + 1) % num_slots;
}

extern "C" void port_cmd_applied(int port, int slot) {
    if (port < 0 || port >= 4) return;
    g_taken[port] = true;
    ++g_applied_n;
    log_line('A', g_req_row, port, slot);
}

extern "C" void port_cmd_rejected(int port, int slot) {
    if (port < 0 || port >= 4) return;
    (void)slot;   // close_frame logs it as dropped (not taken)
}
