// port/p5/camera_host.cpp: the split camera's host side (port/p5/camera.h): the options, the local seat,
// the plants and, under town_split, the views' sim section in the snapshot. Port flags; the game side
// is camera.cpp (the game's flags).
#include "camera_shared.h"

#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>   // A10's EFB depth peeks (Aurora's readback)

#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>

#include "../options.h"
#include "../p6/state.h"
#include "../status.h"

namespace {

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}

// The views live on the host heap (never in the port's statics, which P6 digests: a render-only
// picture state there would differ between peers). Under town_split they are the "split_cam" section.
PortCamViews* g_views = nullptr;

PortCamViews* views() {
    if (!g_views) g_views = new (std::nothrow) PortCamViews{};
    return g_views;
}

// town_split is sealed (controls class), so every peer of a session registers the section or none
// does. The section table is built at the first field boundary, before options::init's caller is
// reachable from here, so the env var the option reads decides (the same value the option takes).
struct Register {
    Register() {
        const char* v = env("FFCC_TOWN_SPLIT");
        if (v && !std::strcmp(v, "on")) ffcc::state::add_section("split_cam", views(), sizeof(PortCamViews));
    }
} g_register;

}  // namespace

extern "C" {

PortCamViews* port_cam_views(void) { return views(); }

int port_cam_cfg_mode(void) {
    static const int m = [] {
        if (ffcc::options::on("town_split")) return 2;
        if (ffcc::options::on("split_camera")) return 1;
        return 0;
    }();
    return m;
}

// The seat whose player the picture follows: a session's own (FFCC_NET_SEAT), else FFCC_CAMERA_SEAT
// (a test's choice, default 0).
int port_cam_cfg_seat(void) {
    static const int s = [] {
        const char* net = env("FFCC_NET");
        const char* v = (net && std::strcmp(net, "0")) ? env("FFCC_NET_SEAT") : env("FFCC_CAMERA_SEAT");
        const int r = v ? std::atoi(v) : 0;
        return r < 0 || r >= kPortCamSeats ? 0 : r;
    }();
    return s;
}

// The negative controls (never options): FFCC_CAM_PLANT=
//   leak        A1/A3: the local seat's view written into the game's camera after CCameraPcs::calc and
//               never given back (the simulation then culls, maps sticks and mixes sound with L)
//   no_events   A6: the views stay split while no player has control (scripted events)
//   no_union    B4: town_split's leash relaxed but the on-screen test and fade left as S's
//   host_time   B2: a host-clock term added to the views (sim state that differs between peers)
//   s_2d        A9: the 2D the game projects on the CPU left at S's place (the off-screen icon, names)
//   s_anchor: camera-anchored particle sets (rain, effects in front of the camera) drawn from L,
//               so they sit in front of S, not of the local view
//   no_bound    A10: the scenery bound measures (its peeks, its counts) but never pulls the picture back
//   s_view      A10's comparison: the picture is S's (the offset's share 0) while the peeks measure it
int port_cam_cfg_plant(void) {
    static const int p = [] {
        const char* v = env("FFCC_CAM_PLANT");
        int r = PORT_CAM_PLANT_NONE;
        if (!v) return r;
        if (!std::strcmp(v, "leak")) r = PORT_CAM_PLANT_LEAK;
        else if (!std::strcmp(v, "no_events")) r = PORT_CAM_PLANT_NO_EVENTS;
        else if (!std::strcmp(v, "no_union")) r = PORT_CAM_PLANT_NO_UNION;
        else if (!std::strcmp(v, "host_time")) r = PORT_CAM_PLANT_HOST_TIME;
        else if (!std::strcmp(v, "s_2d")) r = PORT_CAM_PLANT_S_2D;
        else if (!std::strcmp(v, "s_anchor")) r = PORT_CAM_PLANT_S_ANCHOR;
        else if (!std::strcmp(v, "no_bound")) r = PORT_CAM_PLANT_NO_BOUND;
        else if (!std::strcmp(v, "s_view")) r = PORT_CAM_PLANT_S_VIEW;
        ffcc::status::set("cam_plant", v);
        return r;
    }();
    return p;
}

// the map's camera fade from L, off unless FFCC_CAM_FADE=l (unmeasured: no town route reaches one)
int port_cam_fade_l_on(void) {
    static const int on = [] {
        const char* v = env("FFCC_CAM_FADE");
        const int r = v && !std::strcmp(v, "l");
        if (r) ffcc::status::set("cam_fade", v);
        return r;
    }();
    return on;
}

// B2's planted host-time term: the host's clock and the views' heap address (both differ per process).
float port_cam_host_jitter(void) {
    const unsigned long long t = static_cast<unsigned long long>(std::clock()) ^
                                 (reinterpret_cast<unsigned long long>(g_views) >> 4);
    return static_cast<float>((t * 2654435761ull >> 8) & 0xFF) * 0.01f;
}

}  // extern "C"

// --- A10, the scenery bound (the canopy) ----------------------------------------------
// L is S translated, and near trees or a town's edge the translated eye can sit inside a canopy or behind
// it (the town's rail camera is authored to avoid that; L has no rail). The picture itself says when: EFB
// depth peeks, captured where the HUD starts (the 3D complete), at three points of the local player's
// body and on an 8x6 grid. Cover = a quarter of the grid nearer than kCoverFrac x the player's depth (an
// eye in or right behind scenery); occluded = two of the body's points behind something nearer than the
// player by more than kOccMargin (counted only: S's own eye sees the player as hidden there too, measured
// with the s_view control). While covered the picture's share of the local offset (s: 1 L, 0 S) is pulled
// toward S; it returns only after the local player has moved kMoveBack units from where the last cover
// was seen (no breathing in place). Presentation only: s scales the picture's offset (the projection, the
// 2D, the anchored sets, the fade), never the views the simulation reads (town_split's union test and
// sound keep the unscaled L); host heap; read back a few frames late (Aurora's readback). The GPU's
// timing decides when, so the picture is not deterministic run to run: nothing compared reads it.
namespace {

constexpr float kOccMargin = 12.0f;    // view units: a body point nearer than this behind its peek is hidden
constexpr float kCoverFrac = 0.45f;    // a grid point nearer than this x the player's depth is cover
constexpr float kCoverShare = 0.25f;   // the grid's share of cover that blocks
constexpr float kMoveBack = 15.0f;     // world units the local player moves before the cap recovers
constexpr int kNPts = kPortCamBodyPts + kPortCamGridX * kPortCamGridY;

struct Bound {
    AuroraReadbackStream stream = 0;
    bool unavailable = false;
    unsigned serial = 0, judged = 0;
    struct Meta {
        unsigned serial;
        PortCamProbe p;
    } ring[8]{};
    float s = 1.0f, cap = 1.0f;
    float blockDelta[3]{};
    bool haveBlock = false;
    long long captures = 0, results = 0, occluded = 0, cover = 0, blocked = 0, pulled = 0, sMilli = 0,
              splitPasses = 0, bodyVisible = 0, bodyDepthOk = 0, refused = 0;
};
Bound& bound() {
    static Bound* b = new Bound{};
    return *b;
}

float view_depth(unsigned z24, float p22, float p23) {
    // EFB z (0..1) = 1 - p22 - p23 / z_view (GXProject with a 0..1 viewport), so z_view = p23 / (1 - p22 - z)
    const float z = static_cast<float>(z24 & 0xFFFFFFu) / 16777215.0f;
    const float den = 1.0f - p22 - z;
    if (den == 0.0f) return 1.0e9f;
    return -(p23 / den);
}

void judge(Bound& b) {
    if (!b.stream) return;
    // the newest capture whose results arrived (a stream keeps only its latest completed capture)
    for (int k = 0; k < 8; ++k) {
        const Bound::Meta& m = b.ring[k];
        if (m.serial == 0 || m.serial <= b.judged) continue;
        unsigned z[kNPts]{};
        AuroraReadbackDest d[kNPts];
        for (int i = 0; i < m.p.n; ++i) d[i] = {static_cast<u64>(m.serial) << 8 | static_cast<u64>(i), &z[i], sizeof(u32), GX_FALSE};
        if (!AuroraReadbackGet(b.stream, d, static_cast<u32>(m.p.n))) continue;
        b.judged = m.serial;
        ++b.results;
        int hidden = 0, on = 0, coverPts = 0, gridPts = 0;
        for (int i = 0; i < m.p.n; ++i) {
            if (!d[i].found) continue;
            const float vd = view_depth(z[i], m.p.p22, m.p.p23);
            if (i < kPortCamBodyPts) {
                if (!m.p.bodyOn[i]) continue;
                ++on;
                if (vd < m.p.bodyDepth[i] - kOccMargin) ++hidden;
                else ++b.bodyVisible;
                if (vd > m.p.bodyDepth[i] - kOccMargin && vd < m.p.bodyDepth[i] + kOccMargin) ++b.bodyDepthOk;
            } else {
                ++gridPts;
                if (vd < kCoverFrac * m.p.playerDepth) ++coverPts;
            }
        }
        const bool occ = on >= 2 && hidden >= 2;
        const bool cov = gridPts > 0 && coverPts >= kCoverShare * static_cast<float>(gridPts);
        if (occ) ++b.occluded;
        if (cov) ++b.cover;
        // only cover pulls the picture back: a player hidden under a canopy overhead is hidden from S's eye as
        // much (measured: the s_view control), so pulling toward S does not show it
        if (cov) {
            ++b.blocked;
            if (port_cam_cfg_plant() != PORT_CAM_PLANT_NO_BOUND && port_cam_cfg_plant() != PORT_CAM_PLANT_S_VIEW) {
                const float lower = (b.s < b.cap ? b.s : b.cap) - 0.15f;
                b.cap = lower < 0.0f ? 0.0f : lower;
            }
            b.haveBlock = true;   // blockDelta set by the caller (this pass's delta)
            b.blockDelta[0] = 1.0e9f;
        }
        return;
    }
}

}  // namespace

extern "C" {

void port_cam_bound_pass(int split, const float delta[3]) {
    Bound& b = bound();
    if (!split) {
        b.s = b.cap = 1.0f;
        b.haveBlock = false;
        return;
    }
    ++b.splitPasses;
    judge(b);
    if (b.haveBlock && b.blockDelta[0] == 1.0e9f)
        for (int k = 0; k < 3; ++k) b.blockDelta[k] = delta[k];
    if (b.haveBlock && b.cap < 1.0f) {
        const float d[3] = {delta[0] - b.blockDelta[0], 0.0f, delta[2] - b.blockDelta[2]};
        if (d[0] * d[0] + d[2] * d[2] > kMoveBack * kMoveBack) b.cap = b.cap + 0.02f > 1.0f ? 1.0f : b.cap + 0.02f;
    }
    const float step = b.cap - b.s;
    b.s += step < -0.06f ? -0.06f : (step > 0.03f ? 0.03f : step);
    if (port_cam_cfg_plant() == PORT_CAM_PLANT_S_VIEW) b.s = 0.0f;   // the measurement's S picture
    if (b.s < 0.99f) ++b.pulled;
    b.sMilli += static_cast<long long>(b.s * 1000.0f + 0.5f);
}

float port_cam_bound_scale(void) { return bound().s; }

void port_cam_bound_capture(const PortCamProbe* p) {
    Bound& b = bound();
    if (b.unavailable || !p || p->n <= 0) return;
    if (!b.stream) b.stream = AuroraReadbackCreateStream();
    if (!b.stream) {
        b.unavailable = true;
        return;
    }
    const unsigned serial = ++b.serial;
    AuroraReadbackPeekRequest r[kNPts];
    for (int i = 0; i < p->n && i < kNPts; ++i) {
        r[i] = {};
        r[i].key = static_cast<u64>(serial) << 8 | static_cast<u64>(i);
        r[i].kind = AURORA_READBACK_PEEK_Z;
        r[i].x = p->x[i];
        r[i].y = p->y[i];
    }
    if (!AuroraReadbackCapturePeeks(b.stream, r, static_cast<u32>(p->n))) {
        ++b.refused;   // readback unavailable (Aurora refuses it with MSAA) or the request invalid
        return;
    }
    ++b.captures;
    b.ring[serial & 7] = {serial, *p};
}

void port_cam_bound_publish(void) {
    Bound& b = bound();
    static long long last[13] = {-1};
    const long long now[13] = {b.captures, b.results, b.occluded, b.cover, b.blocked, b.pulled, b.sMilli,
                               b.splitPasses, b.bodyVisible, b.bodyDepthOk, b.refused, 0, 0};
    static const char* const names[] = {"bound_captures", "bound_results", "bound_occluded", "bound_cover",
                                        "bound_blocked", "bound_pulled", "bound_s_milli", "bound_split_passes",
                                        "bound_body_visible", "bound_body_depth_ok", "bound_refused"};
    for (int i = 0; i < 11; ++i) {
        if (now[i] == last[i]) continue;
        ffcc::status::set(names[i], now[i]);
        last[i] = now[i];
    }
}

}  // extern "C"

extern "C" {

}  // extern "C"
