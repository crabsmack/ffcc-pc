// port/p7/mog.cpp: Mog in multiplayer, the host side (port/p7/mog.h): the option, the seats' Mog bits.
// Its statics are simulated state (the snapshot restores every port/ object's statics, owner
// port_main: tools/p6/mapstate.py), so a rollback takes a latched tap back with the rest.
#include "mog.h"

#include <dolphin/pad.h>

#include <cstdlib>
#include <cstring>

#include "../options.h"
#include "../sdk/port_sdk.h"
#include "../status.h"

namespace {
constexpr int kSeats = 8;
bool g_on = false;
bool g_all = false;
bool g_path = false;
bool g_observe = false;   // FFCC_MOG_OBSERVE=1 (or the option): the observer runs
const char* g_plant = "";
uint8_t g_bits[kSeats];    // the seat's last key word's Mog bits (a tap is its rising edge)
uint8_t g_tap[kSeats];     // a tap latched for the next game frame
uint8_t g_taken[kSeats];   // a latched tap's age in game frame starts (port_mog_frame_end)
long long g_taps = 0, g_taps_dropped = 0, g_hurry_rises = 0;
// pad_bits' host-side hold counters (live sampling only; never simulated: the bits it makes are)
int g_hold[4];
void (*g_flush)(void) = nullptr;
}  // namespace

extern "C" void port_mog_set_flush(void (*fn)(void)) { g_flush = fn; }

namespace ffcc::mog {

void init() {
    g_on = ffcc::options::get("mog_multiplayer") == "on";
    g_all = ffcc::options::get("mog_spell_counters") == "all";
    g_path = ffcc::options::on("mog_path");
    if (const char* p = std::getenv("FFCC_MOG_PLANT")) g_plant = p;
    const char* o = std::getenv("FFCC_MOG_OBSERVE");
    g_observe = g_on || (o && !std::strcmp(o, "1"));
    if (g_on) ffcc::status::set("mog_multiplayer", "on");
    port_gba_set_mog_hook(port_mog_keys);
    if (g_on && g_all) ffcc::status::set("mog_spell_counters", "all");
    if (*g_plant) ffcc::status::set("mog_plant", g_plant);
}

bool on() { return g_on; }

uint16_t pad_bits(int port, const PADStatus& pad) {
    if (!g_on || port < 0 || port >= 4) return 0;
    const bool held = pad.err == PAD_ERR_NONE && (pad.button & PAD_BUTTON_X);
    uint16_t out = 0;
    if (held) {
        ++g_hold[port];
        if (g_hold[port] >= kHoldFrames) out |= kHurryBit;
    } else {
        if (g_hold[port] > 0 && g_hold[port] < kHoldFrames) out |= kTapBit;   // released within the tap's frames
        g_hold[port] = 0;
    }
    return out;
}

void finish() {
    if (g_observe && g_flush) g_flush();
    if (!g_on) return;
    ffcc::status::count("mog_inputs", "tap", g_taps);
    ffcc::status::count("mog_inputs", "tap_dropped", g_taps_dropped);
    ffcc::status::count("mog_inputs", "hurry", g_hurry_rises);
}

}  // namespace ffcc::mog

extern "C" int port_mog_option(void) { return g_on ? 1 : 0; }
extern "C" int port_mog_observing(void) { return g_observe ? 1 : 0; }
extern "C" int port_mog_counters_all(void) { return g_all ? 1 : 0; }
extern "C" int port_mog_path_option(void) { return g_path ? 1 : 0; }

extern "C" void port_mog_keys(int chan, unsigned short keys) {
    if (!g_on || chan < 0 || chan >= kSeats) return;
    const uint8_t b = uint8_t(keys >> 14 & 3), was = g_bits[chan];
    g_bits[chan] = b;
    if ((b & 1) && !(was & 1)) {
        g_tap[chan] = 1;
        ++g_taps;
    }
    if ((b & 2) && !(was & 2)) ++g_hurry_rises;
}

extern "C" int port_mog_take_tap(int seat) {
    if (seat < 0 || seat >= kSeats || !g_tap[seat]) return 0;
    g_tap[seat] = 0;
    g_taken[seat] = 0;
    return 1;
}

extern "C" int port_mog_hurry(int seat) { return seat >= 0 && seat < kSeats && (g_bits[seat] & 2) ? 1 : 0; }

extern "C" void port_mog_frame_end(void) {
    if (!g_on) return;
    for (int s = 0; s < kSeats; ++s) {
        // called as each game frame starts: a tap waits kTapFrames game frames for its player to be free
        // to command (the original reads X only in the player's free state: a tap during an attack would
        // be lost), then is dropped
        if (g_tap[s] && g_taken[s]++ >= ffcc::mog::kTapFrames) {
            g_tap[s] = 0;
            g_taken[s] = 0;
            ++g_taps_dropped;
        }
    }
}

extern "C" void port_mog_status_set(const char* key, long long v) { ffcc::status::set(key, v); }
extern "C" void port_mog_status_count(const char* key, const char* name, long long d) { ffcc::status::count(key, name, d); }
extern "C" void port_mog_status_push(const char* key, const char* item) { ffcc::status::push(key, item); }

extern "C" int port_mog_plant(const char* name) { return g_on && *g_plant && !std::strcmp(g_plant, name) ? 1 : 0; }
