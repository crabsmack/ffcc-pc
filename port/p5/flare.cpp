// port/p5/flare.cpp: see flare.h.
#include "flare.h"

#include <aurora/depth_probe.h>
#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>   // the EFB peeks (FFCC_FLARE_PEEK, the check only)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../options.h"
#include "../runtime/runtime.h"
#include "../status.h"
#include "picture.h"

namespace {

struct Calc {
    int x0, y0, step, n;
    unsigned ref_z;
    unsigned sample_count;
    unsigned source_alpha;
    unsigned picture_alpha;   // the game's formula over the grid in the widened picture, every sample visible
};

bool g_on = false;
unsigned g_flags = 0;        // FFCC_FLARE_PLANT: GX_AURORA_DEPTH_PROBE_IGNORE / _ZERO / _DISCARD
bool g_skip = false;         // FFCC_FLARE_PLANT=skip: the draw left out
int g_shift_x = 0, g_shift_y = 0;   // FFCC_FLARE_SHIFT=dx,dy: the probe's grid moved (the check only)
bool g_peek = false;         // FFCC_FLARE_PEEK=1: the same samples read back by Aurora's EFB peeks (logged)
AuroraReadbackStream g_stream = 0;
struct Pending {
    long long row;
    unsigned n, ref_z, sample_count, source_alpha, stub;
};
std::vector<Pending> g_pending;   // captures not yet collected (a stream keeps only its latest result)
FILE* g_log = nullptr;
std::mutex g_mu;   // the game thread only, in practice; the table is cheap to guard
std::unordered_map<const void*, Calc>* g_calcs = nullptr;
long long g_n_calcs = 0, g_n_probes = 0, g_n_skipped = 0;

// The console's alpha (pppFrameLensFlare) for `visible` of the grid's samples
unsigned console_alpha(unsigned visible, unsigned sample_count, unsigned source_alpha) {
    visible &= 0xFFu;
    unsigned a = visible == sample_count ? 255u : (visible * (255u / sample_count)) & 0xFFu;
    return static_cast<unsigned>(static_cast<int>(static_cast<float>(a) * (static_cast<float>(source_alpha) / 128.0f))) & 0xFFu;
}

// FFCC_FLARE_PEEK: collect what has arrived, then read the probe's samples back at this point of the
// stream (the EFB as drawn before the flare, as the snapshot); logged "peek,row,visible,on_screen,
// console_alpha,stub,scale" when it arrives (rows later)
void peek(const Calc& c, unsigned stub) {
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        std::vector<u32> z(it->n);
        std::vector<AuroraReadbackDest> dests(it->n);
        for (unsigned i = 0; i < it->n; ++i)
            dests[i] = {static_cast<u64>(it->row) << 16 | i, &z[i], sizeof(u32), GX_FALSE};
        if (it->n && AuroraReadbackGet(g_stream, dests.data(), it->n)) {
            unsigned visible = 0, found = 0;
            for (unsigned i = 0; i < it->n; ++i) {
                if (!dests[i].found) continue;
                ++found;
                if (it->ref_z <= (z[i] & 0xFFFFFFu)) ++visible;
            }
            const unsigned a = console_alpha(visible, it->sample_count, it->source_alpha);
            if (g_log && found == it->n)
                std::fprintf(g_log, "peek,%lld,%u,%u,%u,%u,%.4f\n", it->row, visible, it->n, a, it->stub,
                             it->stub ? static_cast<double>(a) / it->stub : 0.0);
            it = g_pending.erase(it);
        } else if (g_pending.size() > 32) {
            it = g_pending.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<AuroraReadbackPeekRequest> req;
    const long long row = ffcc::runtime::current_row();
    for (int j = 0; j < c.n; ++j) {
        for (int i = 0; i < c.n; ++i) {
            const int x = static_cast<s16>(c.x0 + i * c.step), y = static_cast<s16>(c.y0 + j * c.step);
            if (x < 0 || y < 0 || x > 0x280 || y > 0x1C0) continue;   // the game's own test
            AuroraReadbackPeekRequest r{};
            r.key = static_cast<u64>(row) << 16 | req.size();
            r.kind = AURORA_READBACK_PEEK_Z;
            r.x = static_cast<u16>(x > 639 ? 639 : x);
            r.y = static_cast<u16>(y > 447 ? 447 : y);
            req.push_back(r);
        }
    }
    if (!req.empty() && AuroraReadbackCapturePeeks(g_stream, req.data(), static_cast<u32>(req.size())))
        g_pending.push_back({row, static_cast<unsigned>(req.size()), c.ref_z, c.sample_count, c.source_alpha, stub});
}

}  // namespace

extern "C" void port_p5_flare_calc(const void* work, int x0, int y0, int step, int width, unsigned ref_z, int count,
                                   unsigned source_alpha, unsigned game_alpha, float projected_x) {
    const float k = port_p5_ws_cull_scale();
    const bool wide = k != 1.0f;
    if (!g_on && !g_log && !wide) return;
    ++g_n_calcs;
    Calc c{};
    c.x0 = x0;
    c.y0 = y0;
    c.step = step;
    // the game's loop: from centre - width/2 while <= centre + width/2, by step
    c.n = step > 0 ? (2 * (width >> 1)) / step + 1 : 0;
    c.ref_z = ref_z;
    c.sample_count = static_cast<unsigned>((count + 1) * (count + 1));
    c.source_alpha = source_alpha;
    c.picture_alpha = game_alpha;
    if (wide && c.n > 0 && c.sample_count != 0 && projected_x > -30000.0f && projected_x < 30000.0f) {
        c.x0 = static_cast<int>(320.0f + (projected_x - 320.0f) * k) - (width >> 1);
        unsigned visible = 0;
        for (int j = 0; j < c.n; ++j) {
            for (int i = 0; i < c.n; ++i) {
                const int x = static_cast<s16>(c.x0 + i * c.step), y = static_cast<s16>(c.y0 + j * c.step);
                if (x >= 0 && y >= 0 && x <= 0x280 && y <= 0x1C0) ++visible;   // the game's own test
            }
        }
        c.picture_alpha = console_alpha(visible, c.sample_count, source_alpha);
    }
    if (g_on || wide) {
        std::lock_guard lock{g_mu};
        (*g_calcs)[work] = c;
    }
    if (g_log)
        std::fprintf(g_log, "calc,%lld,%p,%d,%d,%d,%d,%u,%u,%u,%u\n", ffcc::runtime::current_row(), work, c.x0, c.y0,
                     c.step, c.n, c.ref_z, c.sample_count, c.source_alpha, game_alpha);
}

extern "C" unsigned port_p5_flare_alpha(const void* work, unsigned game_alpha) {
    if (port_p5_ws_cull_scale() == 1.0f || !g_calcs) return game_alpha;
    std::lock_guard lock{g_mu};
    const auto it = g_calcs->find(work);
    return it == g_calcs->end() ? game_alpha : it->second.picture_alpha;
}

extern "C" int port_p5_flare_begin(const void* work, unsigned game_alpha) {
    if (!g_on || game_alpha == 0) return 0;
    Calc c{};
    {
        std::lock_guard lock{g_mu};
        const auto it = g_calcs->find(work);
        if (it == g_calcs->end()) {
            ++g_n_skipped;
            return 0;
        }
        c = it->second;
    }
    if (c.n <= 0 || c.sample_count == 0) {
        ++g_n_skipped;
        return 0;
    }
    c.x0 += g_shift_x;
    c.y0 += g_shift_y;
    GXAuroraDepthProbe p{};
    p.x0 = c.x0;
    p.y0 = c.y0;
    p.step = c.step;
    p.n = static_cast<unsigned>(c.n);
    p.limX = 0x280;   // the game's own test: x <= 640, y <= 448
    p.limY = 0x1C0;
    p.refZ = c.ref_z;
    p.sampleCount = c.sample_count;
    p.stubAlpha = game_alpha;
    p.alphaScale = static_cast<float>(c.source_alpha) / 128.0f;
    p.logicalW = 640.0f;
    p.logicalH = 448.0f;
    p.xScale = port_p5_ws_cull_scale();   // the widened projection's factor, 1 without widescreen
    p.flags = g_flags;
    if (g_peek) peek(c, game_alpha);   // before the probe: the EFB at the same point as its snapshot
    GXAuroraSetDepthProbe(&p);
    ++g_n_probes;
    if (g_log)
        std::fprintf(g_log, "draw,%lld,%p,%d,%d,%d,%d,%u,%u,%u,%u\n", ffcc::runtime::current_row(), work, c.x0, c.y0,
                     c.step, c.n, c.ref_z, c.sample_count, c.source_alpha, game_alpha);
    return g_skip ? 2 : 1;   // FFCC_FLARE_PLANT=skip: the game's draw left out (the probe still set and ended)
}

extern "C" void port_p5_flare_end(void) { GXAuroraSetDepthProbe(nullptr); }

namespace ffcc::p5 {

void flare_configure() {
    g_on = ffcc::options::get("lens_flare") == "occluded";
    const char* plant = std::getenv("FFCC_FLARE_PLANT");
    if (plant && !std::strcmp(plant, "ignore")) g_flags = GX_AURORA_DEPTH_PROBE_IGNORE;
    if (plant && !std::strcmp(plant, "zero")) g_flags = GX_AURORA_DEPTH_PROBE_ZERO;
    if (plant && !std::strcmp(plant, "discard")) g_flags = GX_AURORA_DEPTH_PROBE_DISCARD;
    g_skip = plant && !std::strcmp(plant, "skip");
    if (const char* s = std::getenv("FFCC_FLARE_SHIFT")) std::sscanf(s, "%d,%d", &g_shift_x, &g_shift_y);
    if (const char* path = std::getenv("FFCC_FLARE_LOG"); path && *path) {
        g_log = std::fopen(path, "w");
        if (g_log) std::fprintf(g_log, "kind,row,work,x0,y0,step,n,refz,count,source_alpha,game_alpha\n");
    }
    const char* pk = std::getenv("FFCC_FLARE_PEEK");
    g_peek = g_on && g_log && pk && !std::strcmp(pk, "1");
    if (g_peek) g_stream = AuroraReadbackCreateStream();
    g_calcs = new std::unordered_map<const void*, Calc>;   // never destroyed (exit paths)
    std::string st = g_on ? "occluded" : "off";
    if (g_on && plant && *plant) st += std::string(",") + plant;
    if (g_on && (g_shift_x || g_shift_y)) st += ",shift";
    ffcc::status::set("lens_flare", st.c_str());
}

void flare_reread() {
    g_on = ffcc::options::get("lens_flare") == "occluded";
    ffcc::status::set("lens_flare", g_on ? "occluded" : "off");
}

void flare_status() {
    static long long s_last = -1;
    const long long draws = static_cast<long long>(GXAuroraDepthProbeDraws());
    const long long sum = g_n_calcs + g_n_probes + g_n_skipped + draws;
    if (sum == s_last) return;
    s_last = sum;
    ffcc::status::set("flare_calcs", g_n_calcs);
    ffcc::status::set("flare_probes", g_n_probes);
    ffcc::status::set("flare_skipped", g_n_skipped);
    ffcc::status::set("flare_probe_draws", draws);
    if (g_log) std::fflush(g_log);
}

}  // namespace ffcc::p5
