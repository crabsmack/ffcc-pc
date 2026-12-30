// port/achievements/ra_read.cpp: the conditions' reads of RetroAchievements' view (achievements_game.h,
// ra_view.h): the image built once per game frame at the first read, a read answered with
// the leading bytes the view shows (0 outside it: rcheevos then disables an achievement that reads there),
// and FFCC_RA_VIEW_CHECK=1, the view held to the game's own state every frame: the trace row's fields the
// view covers (game_frame, timerA, script_time, scene, map, variant, single, paused, script_hash and the
// flags, inventory, caravan and monster digests) computed by port/debug/digest_gc.cpp from the view's
// bytes (MEM1 as the console has it, the oracle's own definitions) against the same fields from the native
// state (ra_view.cpp, game_rows.cpp's rules). Status ra_view_check_rows, ra_view_check_mismatches,
// ra_view_check_first ("row R field native view"), ra_view_reads, ra_view_reads_outside.
//
// Online: the conditions read a frame's view as it was captured when the frame ran
// (port_ra_capture), once its tick is confirmed (ach_port.cpp), never the state the game holds by then
// (port_ra_use). FFCC_RA_NET_PLANT's rows region (a test's, the online check's plant: the rows the frame's
// tick ran with, at RetroAchievements' 0x3000, 2 bytes per seat, big-endian) is shown only when given.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../debug/digest_gc.h"
#include "../status.h"
#include "ra_view.h"

namespace {

std::vector<uint8_t> g_img, g_mask;
bool g_valid = false;
int g_plant_built = -1;
long long g_reads = 0, g_outside = 0;
long long g_rows = 0, g_mismatches = 0;
std::string g_first;
std::vector<uint8_t> g_mem1;   // FFCC_RA_VIEW_CHECK only: a console MEM1 holding the view
const uint8_t* g_ext = nullptr;    // the captured view the reads come from (nullptr: the game's state now)
const uint8_t* g_plant_rows = nullptr;   // FFCC_RA_NET_PLANT's rows region (nullptr: not shown)
constexpr uint32_t kRowsAddr = 0x3000, kRowsSize = 16;

bool ready() {
    if (g_mask.empty()) {
        const uint32_t n = port_ra_view_size();
        if (!n) return false;
        g_img.assign(n, 0);
        g_mask.assign(n, 0);
        port_ra_view_mask(g_mask.data());
    }
    return true;
}

void build(int plant) {
    if (g_valid && g_plant_built == plant) return;
    port_ra_view_build(g_img.data(), plant);
    g_valid = true;
    g_plant_built = plant;
}

}  // namespace

extern "C" void port_ra_frame(void) { g_valid = false; }

extern "C" uint32_t port_ra_read(uint32_t address, uint8_t* buf, uint32_t n, int plant) {
    ++g_reads;
    if (!ready()) return 0;
    const uint32_t base = port_ra_view_addr(), size = uint32_t(g_img.size());
    uint32_t i = 0;
    for (; i < n; ++i) {
        const uint32_t a = address + i;
        if (g_plant_rows && a >= kRowsAddr && a - kRowsAddr < kRowsSize) {   // the online check's plant only
            buf[i] = g_plant_rows[a - kRowsAddr];
            continue;
        }
        if (a < base || a - base >= size || !g_mask[a - base]) break;
        if (g_ext) {   // a confirmed frame's view as captured (its layout plant built in)
            buf[i] = g_ext[a - base];
            continue;
        }
        if (!g_valid || g_plant_built != plant) build(plant);
        buf[i] = g_img[a - base];
    }
    if (i < n) ++g_outside;
    return i;
}

// the view now into `out` (port_ra_view_size() bytes; plant: FFCC_RA_LAYOUT_PLANT's order)
extern "C" int port_ra_capture(uint8_t* out, int plant) {
    if (!ready()) return 0;
    port_ra_view_build(out, plant);
    return 1;
}

// the reads from `img` (a captured view; nullptr: the game's state now) and the rows region from `rows`
// (16 bytes; nullptr: not shown) until called again
extern "C" void port_ra_use(const uint8_t* img, const uint8_t* rows) {
    g_ext = img;
    g_plant_rows = rows;
    g_valid = false;
}

extern "C" void port_ra_view_check(long long row) {
    static const int plant = [] {
        const char* p = std::getenv("FFCC_RA_LAYOUT_PLANT");
        return p && *p && std::strcmp(p, "0") ? 1 : 0;
    }();
    if (!ready()) return;
    if (g_mem1.empty()) g_mem1.assign(0x01800000u, 0);
    port_ra_frame();
    build(plant);
    const uint32_t base = port_ra_view_addr();
    std::memcpy(g_mem1.data() + base, g_img.data(), g_img.size());
    ffcc::trace::GcImage m{g_mem1.data(), uint32_t(g_mem1.size())};
    ffcc::trace::Row v;
    ffcc::trace::row_from_gc_image(m, 0, &v);
    RaNativeRow nr{};
    port_ra_view_native(&nr);
    struct Field {
        const char* name;
        long long native, view;
    } f[] = {{"game_frame", nr.game_frame, v.game_frame}, {"scene", nr.scene, v.scene},
             {"map", nr.map, v.map}, {"variant", nr.variant, v.variant},
             {"single", nr.single, v.single}, {"paused", nr.paused, v.paused},
             {"script_hash", nr.script_hash, v.script_hash}, {"timerA", nr.timerA, v.timerA},
             {"script_time", nr.script_time, v.script_time}, {"flags_crc", nr.flags_crc, v.flags_crc},
             {"inventory_crc", nr.inventory_crc, v.inventory_crc}, {"caravan_crc", nr.caravan_crc, v.caravan_crc},
             {"mon_crc", nr.mon_crc, v.mon_crc}};
    ++g_rows;
    bool bad = false;
    for (const Field& x : f) {
        if (x.native == x.view) continue;
        bad = true;
        ffcc::status::count("ra_view_check_fields", x.name);
        if (g_first.empty()) {
            char line[160];
            std::snprintf(line, sizeof line, "row %lld %s native %lld view %lld", row, x.name, x.native, x.view);
            g_first = line;
            std::fprintf(stderr, "[achievements] view check: %s\n", line);
        }
    }
    if (bad) ++g_mismatches;
    g_valid = false;   // the conditions build their own at their first read
}

extern "C" void port_ra_view_finish(void) {
    ffcc::status::set("ra_view_reads", g_reads);
    ffcc::status::set("ra_view_reads_outside", g_outside);
    if (g_rows) {
        ffcc::status::set("ra_view_check_rows", g_rows);
        ffcc::status::set("ra_view_check_mismatches", g_mismatches);
        ffcc::status::set("ra_view_check_first", g_first.c_str());
        long long shown = 0;
        for (uint8_t b : g_mask) shown += b;
        ffcc::status::set("ra_view_shown_bytes", shown);
    }
}
