// port/hud/maptoggle.cpp: see maptoggle.h.
#include "maptoggle.h"

#include <aurora/pad.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "../gba/panes.h"
#include "../runtime/gba_pads.h"
#include "../runtime/pad_defaults.h"
#include "../status.h"

namespace ffcc::hud::maptoggle {
namespace {

bool g_hidden[4], g_down[4];

bool one_switch() {
    static const bool one = [] {
        const char* net = std::getenv("FFCC_NET");
        return (net && *net && std::strcmp(net, "0") != 0) || ffcc::panes::shared_map();
    }();
    return one;
}

}  // namespace

void update() {
    if (!ffcc::gbapads::host_input()) return;
    for (int p = 0; p < 4; ++p) {
        const bool down = aurora::pad::gameplay_state(uint32_t(p)).value(ffcc::pads::action(ffcc::pads::kMapAction)) >= 0.5f;
        if (down && !g_down[p] && !ffcc::pads::map_input_taken(uint32_t(p))) {
            bool& h = g_hidden[one_switch() ? 0 : p];
            h = !h;
            ffcc::status::count("map_toggle", h ? "hidden" : "shown");
        }
        g_down[p] = down;
    }
}

bool hidden(int chan) {
    const int c = one_switch() ? 0 : chan;
    return c >= 0 && c < 4 && g_hidden[c];
}

}  // namespace ffcc::hud::maptoggle
