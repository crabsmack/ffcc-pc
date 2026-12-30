// port/debug/dof_probe.cpp: FFCC_DOF_PROBE=DIR, a diagnostic of the depth of field.
//
// CGraphic::RenderDOF (game/src/graphic.cpp) copies the EFB's depth as Z8 (640x448, the top byte of Z24) and
// a half-size colour copy (320x224 RGBA8), then blends the half-size copy over every pixel whose Z8 is past
// the focus (far: Z8 > farAlpha) or before it (near: nearAlpha > Z8), the alphas the top byte of GXProject's
// depth of the focus distances. With the probe on, each call's parameters are logged when they change
// (stderr and status dof_probe_params), and at the rows of FFCC_DOF_PROBE_ROWS ("4456,4736") both copies
// are read back (Aurora's readback of texture copies) into DIR/dof<row>_z8.bin (GX Z8 tiles) and
// DIR/dof<row>_small.bin (GX RGBA8 tiles). FFCC_DOF_PROBE_SKIP=1 skips the blend passes (the picture without the
// depth of field), and so does FFCC_PLANT=dof_off without the probe (picture_tests' mog_paint control: the SHARP
// score's upper side). Nothing when unset.
#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../runtime/runtime.h"
#include "../status.h"

namespace {

int g_on = -1;
bool g_skip = false;
std::string g_dir;
std::set<long long> g_rows;
AuroraReadbackStream g_stream = 0;
long long g_pending_row = -1;
std::string g_last;
long long g_calls = 0;
constexpr u32 kZ8Bytes = 640 * 448;
constexpr u32 kSmallBytes = 320 * 224 * 4;

bool on() {
    if (g_on < 0) {
        const char* e = std::getenv("FFCC_DOF_PROBE");
        g_on = e && *e && std::strcmp(e, "0") != 0;
        if (g_on) g_dir = e;
        const char* s = std::getenv("FFCC_DOF_PROBE_SKIP");
        g_skip = s && *s && std::strcmp(s, "0") != 0;
        if (const char* r = std::getenv("FFCC_DOF_PROBE_ROWS")) {
            for (const char* p = r; *p;) {
                char* end = nullptr;
                long long v = std::strtoll(p, &end, 10);
                if (end == p) break;
                g_rows.insert(v);
                p = *end ? end + 1 : end;
            }
        }
    }
    return g_on != 0;
}

void write(const std::string& path, const void* p, size_t n) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(p, 1, n, f);
        std::fclose(f);
    }
}

}  // namespace

// Called by RenderDOF after its two copies; returns nonzero when the blend passes are to be skipped.
extern "C" int port_dof_probe(int mode, int blurWidth, float nearDist, float farDist, int nearAlpha, int farAlpha,
                              int hasNear, int hasFar, const void* small, const void* z8) {
    static int plant_off = -1;   // FFCC_PLANT=dof_off: picture_tests' control, the depth of field not drawn
    if (plant_off < 0) {
        const char* p = std::getenv("FFCC_PLANT");
        plant_off = p && std::strcmp(p, "dof_off") == 0;
    }
    if (plant_off) return 1;
    if (!on()) return 0;
    ++g_calls;
    char line[192];
    std::snprintf(line, sizeof line, "mode %d width %d near %.4f far %.4f nearAlpha %d farAlpha %d has %d%d", mode,
                  blurWidth, nearDist, farDist, nearAlpha, farAlpha, hasNear, hasFar);
    const long long row = ffcc::runtime::current_row();
    if (g_last != line) {
        g_last = line;
        std::fprintf(stderr, "[dof_probe] row %lld %s\n", row, line);
        ffcc::status::set("dof_probe_params", line);
        ffcc::status::set("dof_probe_params_row", row);
    }
    ffcc::status::set("dof_probe_calls", g_calls);
    if (g_rows.count(row) && g_pending_row < 0) {
        if (!g_stream) g_stream = AuroraReadbackCreateStream();
        AuroraReadbackCopySrc src[2] = {{0, z8}, {1, small}};
        if (AuroraReadbackCaptureCopies(g_stream, src, 2)) {
            g_pending_row = row;
        } else {
            std::fprintf(stderr, "[dof_probe] capture refused at row %lld\n", row);
        }
    }
    return g_skip ? 1 : 0;
}

// Each game frame (port_frame_hook): a pending capture's result, once Aurora has it.
extern "C" void port_dof_probe_poll(void) {
    if (g_pending_row < 0) return;
    std::vector<unsigned char> z(kZ8Bytes), s(kSmallBytes);
    AuroraReadbackDest d[2] = {{0, z.data(), kZ8Bytes, GX_FALSE}, {1, s.data(), kSmallBytes, GX_FALSE}};
    if (!AuroraReadbackGet(g_stream, d, 2)) return;
    const long long row = g_pending_row;
    g_pending_row = -1;
    std::fprintf(stderr, "[dof_probe] row %lld read back: z8 %d small %d\n", row, d[0].found, d[1].found);
    if (g_dir.size() > 1) {
        if (d[0].found) write(g_dir + "/dof" + std::to_string(row) + "_z8.bin", z.data(), z.size());
        if (d[1].found) write(g_dir + "/dof" + std::to_string(row) + "_small.bin", s.data(), s.size());
    }
}
