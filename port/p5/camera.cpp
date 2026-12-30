// port/p5/camera.cpp: the split camera in towns, the game side (port/p5/camera.h; the design and its
// measurements). Compiled with the game's flags and
// headers (tools/port/build.py GAME_FLAG_PORT), linked only into ffcc.exe.
//
// At CGamePcs::calc1's order (0x19), after CCameraPcs::calc built the shared camera S for this pass and
// before any character moves or runs its on-screen test, every seat's view is derived from the
// simulated state alone (the party objects, CFlat's town mode, the TV-menu mode, S): no host state,
// so a rollback re-derives it, and under town_split it is a sim section anyway. The rest reads it:
// the picture's projection (picture.cpp), the draw-only culls (map.cpp, partMng.cpp), and under
// town_split the leash, the on-screen test and the fade (gobject.cpp).
#include "ffcc/cflat_runtime2.h"
#include "ffcc/game.h"
#include "ffcc/gobject.h"
#include "ffcc/math.h"
#include "ffcc/p_camera.h"
#include "ffcc/partyobj.h"

#include "../status.h"
#include "camera_shared.h"

extern "C" void port_p5_reapply_projection(void);   // picture.cpp: the projection with this pass's view
extern "C" float port_p5_ws_cull_scale(void);        // picture.cpp: widescreen's x factor (1 without)

namespace {

// The counters live on the host heap, like the views: the port's statics are digested by P6, and these
// differ between peers (the local seat's) and between a pass and its replay
struct Counters {
    long long passes, town, split, localApart, eventsHeld, eventsSplit, centredL, centredS, withControl, stale,
        unionExtra, leashOff, meControl;
    float maxLocal, maxPair;
    int lastAny;   // the object boundCheck just tested was inside some seat's view (B4)
};

// the rough edges: the 2D the game projects on the CPU, the camera-anchored particle sets
// and the map's camera fade, each from the local seat's view L. Kinds of 2D: 0 the off-screen player icon
// (CRingMenu::DrawIcon), 1 a memory capsule's name (CGItemObj::DrawOmoideName)
struct Rough {
    long long fix2d[2];        // 2D placements moved to L while split
    long long landed[2];       // ... whose place equals the anchor through the picture's own projection (< 0.5 px)
    long long missed[2];       // ... that do not (the control s_2d: the 2D left at S's place)
    long long iconShownL;      // off-screen icons drawn (the player outside L's picture)
    long long iconHiddenL;     // icons S would have drawn that L does not (the player inside L's picture)
    long long anchorMarks[3];  // camera-anchored sets marked in calc while split: rain, cam_dir, cam_dir2
    long long anchorSeen;      // draws of a marked set while split
    long long anchorDraws;     // ... drawn with S's projection (in front of L as they were in front of S)
    long long fadeObjs;        // map objects with the camera fade set (the scripts' semi-trans range), per pass
    long long fadeNearS, fadeNearL, fadeOnlyL, fadeOnlyS;   // inside the fade's near range of S / L / only L / only S
    long long fadeLight;       // the fade's spot light loaded at L's eye
    float maxMiss;             // the largest 2D miss in pixels
};
Rough& rough() {
    static Rough* r = new Rough{};
    return *r;
}
Counters& counters() {
    static Counters* c = new Counters{};
    return *c;
}
#define g_c counters()

bool has_control(const CGObject* o) {
    return o->m_weaponNodeFlagAll.m_bits1.m_shield && o->m_weaponNodeFlagAll.m_bits1.m_menuReady;
}

float len3(const float* v) {
    const float s = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    return s > 0.0f ? __builtin_sqrtf(s) : 0.0f;
}

// projected x, y of a world point through P x V (S), with a world translation subtracted first
bool project(const float* p, const float* minus, float& x, float& y) {
    Mtx44 pm;
    Mtx v;
    CameraPcs.GetViewMatrix(v);
    CameraPcs.GetProjectionMatrix(pm);
    float w[3] = {p[0] - minus[0], p[1] - minus[1], p[2] - minus[2]};
    float e[3];
    for (int r = 0; r < 3; ++r) e[r] = v[r][0] * w[0] + v[r][1] * w[1] + v[r][2] * w[2] + v[r][3];
    float c[4];
    for (int r = 0; r < 4; ++r) c[r] = pm[r][0] * e[0] + pm[r][1] * e[1] + pm[r][2] * e[2] + pm[r][3];
    if (c[3] <= 0.0f) return false;
    x = c[0] / c[3];
    y = c[1] / c[3];
    return true;
}

void publish() {
    static Counters last{};
    const long long* now = &g_c.passes;
    long long* prev = &last.passes;
    static const char* const names[] = {"passes", "town", "split", "local_apart", "events_held", "events_split",
                                        "centred_l", "centred_s", "with_control", "stale", "union_extra",
                                        "leash_off", "me_control"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (now[i] != prev[i]) ffcc::status::count("split_camera", names[i], now[i] - prev[i]);
        prev[i] = now[i];
    }
    {
        static Rough lastR{};
        Rough& r = rough();
        static const char* const rn[] = {"fix2d_icon", "fix2d_name", "landed_icon", "landed_name", "missed_icon",
                                         "missed_name", "icon_shown_l", "icon_hidden_l", "anchor_rain",
                                         "anchor_cam_dir", "anchor_cam_dir2", "anchor_seen", "anchor_draws",
                                         "fade_objs", "fade_near_s", "fade_near_l", "fade_only_l", "fade_only_s",
                                         "fade_light"};
        const long long* nr = &r.fix2d[0];
        long long* pr = &lastR.fix2d[0];
        for (unsigned i = 0; i < sizeof rn / sizeof rn[0]; ++i) {
            if (nr[i] != pr[i]) ffcc::status::count("split_camera", rn[i], nr[i] - pr[i]);
            pr[i] = nr[i];
        }
        static long long lastMiss = -1;
        const long long mm = static_cast<long long>(r.maxMiss * 10.0f + 0.5f);
        if (mm != lastMiss) ffcc::status::set("split_camera_max_miss_px_x10", lastMiss = mm);
    }
    static long long lastLocal = -1, lastPair = -1;
    const long long ml = static_cast<long long>(g_c.maxLocal * 10.0f + 0.5f);
    const long long mp = static_cast<long long>(g_c.maxPair * 10.0f + 0.5f);
    if (ml != lastLocal) ffcc::status::set("split_camera_max_local_x10", lastLocal = ml);
    if (mp != lastPair) ffcc::status::set("split_camera_max_pair_x10", lastPair = mp);
}

void compute() {
    PortCamViews* V = port_cam_views();
    if (!V) return;
    const int mode = port_cam_cfg_mode();
    const int plant = port_cam_cfg_plant();
    V->pass += 1;
    V->active = 0;
    V->leashOff = 0;
    V->present = 0;
    V->cullBack = 0.0f;
    for (int s = 0; s < kPortCamSeats; ++s)
        for (int k = 0; k < 3; ++k) V->delta[s][k] = V->viewOff[s][k] = 0.0f;
    ++g_c.passes;

    int seats = port_max_players();
    if (seats > kPortCamSeats) seats = kPortCamSeats;
    V->seats = seats;
    const bool town = CFlat.m_centerState == 1 && Game.m_currentMapId != 0x21 && Game.m_gameWork.m_menuStageMode == 0;
    if (!town) return;
    ++g_c.town;
    if (mode == 2) {
        V->leashOff = 1;
        ++g_c.leashOff;
    }

    float pos[kPortCamSeats][3];
    float mean[3] = {0.0f, 0.0f, 0.0f};
    int n = 0;
    bool control = false;
    for (int s = 0; s < seats; ++s) {
        CGPartyObj* o = PortPartyObj(s);
        if (!o) continue;
        V->present |= 1 << s;
        pos[s][0] = o->m_worldPosition.x;
        pos[s][1] = o->m_worldPosition.y;
        pos[s][2] = o->m_worldPosition.z;
        for (int k = 0; k < 3; ++k) mean[k] += pos[s][k];
        control = control || has_control(o);
        ++n;
    }
    if (n < 2) return;   // one player: the game's own camera already follows them
    for (int k = 0; k < 3; ++k) mean[k] /= static_cast<float>(n);

    // B3: the largest distance between two present players (ground plane), with or without control
    for (int a = 0; a < seats; ++a)
        for (int b = a + 1; b < seats; ++b) {
            if (!(V->present & (1 << a)) || !(V->present & (1 << b))) continue;
            const float d[3] = {pos[a][0] - pos[b][0], 0.0f, pos[a][2] - pos[b][2]};
            const float l = len3(d);
            if (l > g_c.maxPair) g_c.maxPair = l;
        }

    // no present player has control (a scripted event, a map change): the views stay S
    float maxd = 0.0f;
    for (int s = 0; s < seats; ++s) {
        if (!(V->present & (1 << s))) continue;
        float d[3] = {pos[s][0] - mean[0], pos[s][1] - mean[1], pos[s][2] - mean[2]};
        const float l = len3(d);
        if (l > maxd) maxd = l;
    }
    if (!control) {
        if (maxd > 1.0f) ++(plant == PORT_CAM_PLANT_NO_EVENTS ? g_c.eventsSplit : g_c.eventsHeld);
        if (plant != PORT_CAM_PLANT_NO_EVENTS) return;
    } else {
        ++g_c.withControl;
    }

    Mtx v;
    CameraPcs.GetViewMatrix(v);
    const float jitter = plant == PORT_CAM_PLANT_HOST_TIME ? port_cam_host_jitter() : 0.0f;
    for (int s = 0; s < seats; ++s) {
        if (!(V->present & (1 << s))) continue;
        for (int k = 0; k < 3; ++k) V->delta[s][k] = pos[s][k] - mean[k];
        V->delta[s][0] += jitter;
        for (int r = 0; r < 3; ++r)
            V->viewOff[s][r] = v[r][0] * V->delta[s][0] + v[r][1] * V->delta[s][1] + v[r][2] * V->delta[s][2];
    }
    V->active = maxd > 0.01f ? 1 : 0;
    if (!V->active) return;
    ++g_c.split;
    // the culls' apex pulled back so the frustum holds every seat's (each S's translated by <= maxd):
    // laterally maxd needs maxd * cot(half fov) of pull-back, along the axis maxd itself; + a margin
    Mtx44 pm;
    CameraPcs.GetProjectionMatrix(pm);
    const float cot = pm[0][0] > pm[1][1] ? pm[0][0] : pm[1][1];
    V->cullBack = maxd * (1.0f + cot) + 50.0f;

    const int me = port_cam_cfg_seat();
    if (V->present & (1 << me)) {
        const float l = len3(V->delta[me]);
        if (l > 1.0f) ++g_c.localApart;
        if (l > g_c.maxLocal) g_c.maxLocal = l;
        // where the local player is on the picture with L and with S (central third)
        float x, y;
        if (control && has_control(PortPartyObj(me))) {
            ++g_c.meControl;   // A5's denominator: the local player has control
            if (project(pos[me], V->delta[me], x, y) && x > -1.0f / 3 && x < 1.0f / 3 && y > -1.0f / 3 && y < 1.0f / 3)
                ++g_c.centredL;
            const float zero[3] = {0.0f, 0.0f, 0.0f};
            if (project(pos[me], zero, x, y) && x > -1.0f / 3 && x < 1.0f / 3 && y > -1.0f / 3 && y < 1.0f / 3)
                ++g_c.centredS;
        }
        // A1/the planted leak (split_camera only): the local view written into the game's camera and
        // never given back, so the simulation culls, maps the stick and mixes sound with it
        if (plant == PORT_CAM_PLANT_LEAK && mode == 1) {
            for (int r = 0; r < 3; ++r) CameraPcs.m_cameraMatrix[r][3] -= V->viewOff[me][r];
            CameraPcs.m_position.x += V->delta[me][0];
            CameraPcs.m_position.y += V->delta[me][1];
            CameraPcs.m_position.z += V->delta[me][2];
            CameraPcs.m_target.x += V->delta[me][0];
            CameraPcs.m_target.y += V->delta[me][1];
            CameraPcs.m_target.z += V->delta[me][2];
        }
    }
}

int corners_in(float (*screenMtx)[4], float px, float py, float pz, float r, const float* minus) {
    int mask = 0x1F;
    for (int k = 0; k < 8 && mask != 0; ++k) {
        Vec c;
        Vec4d p;
        c.x = px - minus[0] + ((k & 1) ? -r : r);
        c.y = py - minus[1] + ((k & 4) ? -r : r);
        c.z = pz - minus[2] + ((k & 2) ? -r : r);
        Math.MTX44MultVec4(screenMtx, &c, &p);
        if (p.w > 0.0f) mask &= ~0x10;
        if (mask == 0) break;
        const float iw = 1.0f / p.w;
        const float x = p.x * iw;
        const float y = p.y * iw;
        if (x > -1.0f) mask &= ~1;
        if (y > -1.0f) mask &= ~2;
        if (x < 1.0f) mask &= ~4;
        if (y < 1.0f) mask &= ~8;
    }
    return mask == 0;
}

}  // namespace

extern "C" {

int port_cam_mode(void) { return port_cam_cfg_mode(); }

}  // extern "C"

namespace {

// camera-anchored particle sets marked this pass (host heap, cleared at each pass's start)
struct Anchors {
    const void* mng[64];
    int n;
};
Anchors& anchors() {
    static Anchors* a = new Anchors{};
    return *a;
}

bool anchored(const void* mng) {
    const Anchors& a = anchors();
    for (int i = 0; i < a.n; ++i)
        if (a.mng[i] == mng) return true;
    return false;
}

float port_p5_ws_scale() { return port_p5_ws_cull_scale(); }

// A10's peeks (camera_shared.h): the local player's body at three heights and an 8x6 grid, in the EFB's
// logical 640x448 coordinates as the picture placed them (L, the bound's share of the offset, widescreen's x)
void probe() {
    if (!port_cam_split_active()) return;
    const PortCamViews* V = port_cam_views();
    const int me = port_cam_cfg_seat();
    CGPartyObj* o = (V->present & (1 << me)) ? PortPartyObj(me) : nullptr;
    if (!o) return;
    float off[3];
    port_cam_view_offset(off);
    Mtx v;
    Mtx44 pm;
    CameraPcs.GetViewMatrix(v);
    CameraPcs.GetProjectionMatrix(pm);
    const float k = port_p5_ws_scale();
    PortCamProbe p{};
    p.p22 = pm[2][2];
    p.p23 = pm[2][3];
    const float h = o->unk_0x188 > 1.0f ? o->unk_0x188 : 20.0f;
    static const float frac[kPortCamBodyPts] = {0.3f, 0.6f, 0.9f};
    float mid = 0.0f;
    for (int i = 0; i < kPortCamBodyPts; ++i) {
        const float w[3] = {o->m_worldPosition.x, o->m_worldPosition.y + h * frac[i], o->m_worldPosition.z};
        float e[3];
        for (int r = 0; r < 3; ++r) e[r] = v[r][0] * w[0] + v[r][1] * w[1] + v[r][2] * w[2] + v[r][3] - off[r];
        float c[4];
        for (int r = 0; r < 4; ++r) c[r] = pm[r][0] * e[0] + pm[r][1] * e[1] + pm[r][2] * e[2] + pm[r][3];
        p.bodyDepth[i] = -e[2];
        if (i == 1) mid = -e[2];
        if (c[3] <= 0.0f) continue;
        const float sx = 320.0f + 320.0f * k * c[0] / c[3], sy = 224.0f - 224.0f * c[1] / c[3];
        if (sx < 0.0f || sx > 639.0f || sy < 0.0f || sy > 447.0f) continue;
        p.bodyOn[i] = 1;
        p.x[i] = static_cast<unsigned short>(sx);
        p.y[i] = static_cast<unsigned short>(sy);
    }
    p.playerDepth = mid;
    int n = kPortCamBodyPts;
    for (int gy = 0; gy < kPortCamGridY; ++gy)
        for (int gx = 0; gx < kPortCamGridX; ++gx) {
            p.x[n] = static_cast<unsigned short>(40 + gx * 560 / (kPortCamGridX - 1));
            p.y[n] = static_cast<unsigned short>(40 + gy * 368 / (kPortCamGridY - 1));
            ++n;
        }
    p.n = n;
    port_cam_bound_capture(&p);
}

}  // namespace

extern "C" {

void port_cam_order(int priority, int phase) {
    if (port_cam_cfg_mode() == 0) return;
    if (priority < 0) {
        publish();
        port_cam_bound_publish();
        anchors().n = 0;
        return;
    }
    if (priority == 0x19 && phase == 0) {
        compute();
        // the scenery bound's share of the local offset for this pass's picture (host-side)
        const PortCamViews* V = port_cam_views();
        const int me = port_cam_cfg_seat();
        const int split = V && V->active && (V->present & (1 << me));
        const float zero[3] = {0.0f, 0.0f, 0.0f};
        port_cam_bound_pass(split, split ? V->delta[me] : zero);
        port_p5_reapply_projection();   // CCameraPcs::calc (0x18) set the projection before the views
    }
    if (priority == 0x49 && phase == 0) probe();   // the HUD starts: the 3D picture is complete
}

int port_cam_split_active(void) {
    if (port_cam_cfg_mode() == 0) return 0;
    const PortCamViews* V = port_cam_views();
    return V && V->active;
}

void port_cam_view_offset(float out[3]) {
    out[0] = out[1] = out[2] = 0.0f;
    if (!port_cam_split_active()) return;
    const PortCamViews* V = port_cam_views();
    const int me = port_cam_cfg_seat();
    if (!(V->present & (1 << me))) return;
    const float s = port_cam_bound_scale();   // pulled toward S while scenery blocks the local view
    for (int k = 0; k < 3; ++k) out[k] = V->viewOff[me][k] * s;
}

float port_cam_cull_back(void) {
    if (!port_cam_split_active()) return 0.0f;
    return port_cam_views()->cullBack;
}

// A seat's view L in the simulation (for the per-seat listener): S's view matrix with its
// translation moved by the seat's view offset, S's look-at moved by the seat's delta. Valid from
// CGamePcs::calc1 (0x19) on, for this pass; S itself (returns 0) when the views are not split or the
// seat has no player. Under town_split the inputs are the sim section, so this is simulated state.
int port_cam_seat_view(int seat, float view[3][4], float target[3], float eye[3]) {
    Mtx v;
    CameraPcs.GetViewMatrix(v);
    float d[3] = {0.0f, 0.0f, 0.0f}, o[3] = {0.0f, 0.0f, 0.0f};
    int split = 0;
    const PortCamViews* V = port_cam_views();
    if (port_cam_split_active() && seat >= 0 && seat < kPortCamSeats && (V->present & (1 << seat))) {
        for (int k = 0; k < 3; ++k) d[k] = V->delta[seat][k], o[k] = V->viewOff[seat][k];
        split = 1;
    }
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) view[r][c] = v[r][c] - (c == 3 ? o[r] : 0.0f);
    target[0] = CameraPcs.m_target.x + d[0];
    target[1] = CameraPcs.m_target.y + d[1];
    target[2] = CameraPcs.m_target.z + d[2];
    eye[0] = CameraPcs.m_position.x + d[0];
    eye[1] = CameraPcs.m_position.y + d[1];
    eye[2] = CameraPcs.m_position.z + d[2];
    return split;
}

int port_cam_leash_off(void) {
    if (port_cam_cfg_mode() != 2) return 0;
    const PortCamViews* V = port_cam_views();
    return V && V->leashOff;
}

int port_cam_in_any_view(float (*screenMtx)[4], float px, float py, float pz, float radius, int inViewS) {
    if (inViewS) return 1;
    if (port_cam_cfg_mode() != 2 || !port_cam_split_active()) return 0;
    const PortCamViews* V = port_cam_views();
    for (int s = 0; s < V->seats; ++s) {
        if (!(V->present & (1 << s))) continue;
        if (corners_in(screenMtx, px, py, pz, radius, V->delta[s])) {
            ++g_c.unionExtra;
            return 1;
        }
    }
    return 0;
}

int port_cam_union_on(void) {
    return port_cam_cfg_mode() == 2 && port_cam_cfg_plant() != PORT_CAM_PLANT_NO_UNION && port_cam_split_active();
}

float port_cam_fade_depth(float screenDepthS) {
    if (port_cam_cfg_mode() != 2 || port_cam_cfg_plant() == PORT_CAM_PLANT_NO_UNION || !port_cam_split_active())
        return screenDepthS;
    // clip w = -(view z); L's view point is S's minus viewOff, so w_L = w_S + viewOff.z
    const PortCamViews* V = port_cam_views();
    float d = screenDepthS;
    for (int s = 0; s < V->seats; ++s) {
        if (!(V->present & (1 << s))) continue;
        const float w = screenDepthS + V->viewOff[s][2];
        if (w < d) d = w;
    }
    return d;
}

// A: the render-only pose pass's wider set is every seat's view, not only the local one: the pass
// writes game memory (the known render-only digest gap, E-digest), so a set that depended on the
// local seat would give two peers with split_camera on different digests (measured before this:
// seat 0 vs seat 1 differed from tick 4,938 on mp2_apart, mem1_4 and "game")
int port_cam_bound_local(float (*screenMtx)[4], float px, float py, float pz, float radius) {
    if (port_cam_cfg_mode() != 1 || !port_cam_split_active()) return 0;
    const PortCamViews* V = port_cam_views();
    for (int s = 0; s < V->seats; ++s) {
        if (!(V->present & (1 << s))) continue;
        if (corners_in(screenMtx, px, py, pz, radius, V->delta[s])) return 1;
    }
    return 0;
}

// B4, per object per frame under town_split: inside some seat's view (the union test's own answer, or
// S's), shown and not faded out, but its bones were not computed this frame
void port_cam_note_any(int inAnyView) {
    if (port_cam_cfg_mode() == 2) g_c.lastAny = inAnyView;
}

void port_cam_stale(int shown, int calcRan) {
    if (port_cam_cfg_mode() != 2) return;
    if (g_c.lastAny && shown && !calcRan) ++g_c.stale;
    g_c.lastAny = 0;
}

// --- the rough edges: the picture's 2D, camera-anchored sets and camera fade from L ---------
int port_p5_picture_clip(const float view[3], float out[2]);   // picture.cpp

void port_cam_fix_view(int kind, float v[3]) {
    if (!port_cam_split_active() || port_cam_cfg_plant() == PORT_CAM_PLANT_S_2D) return;
    float off[3];
    port_cam_view_offset(off);
    if (off[0] == 0.0f && off[1] == 0.0f && off[2] == 0.0f) return;
    for (int k = 0; k < 3; ++k) v[k] -= off[k];
    ++rough().fix2d[kind & 1];
}

void port_cam_fix_clip(int kind, float c[4]) {
    if (!port_cam_split_active() || port_cam_cfg_plant() == PORT_CAM_PLANT_S_2D) return;
    float off[3];
    port_cam_view_offset(off);
    if (off[0] == 0.0f && off[1] == 0.0f && off[2] == 0.0f) return;
    // c = P (v_S, 1); L's view point is v_S - off, so c_L = c - P (off, 0)
    Mtx44 pm;
    CameraPcs.GetProjectionMatrix(pm);
    for (int r = 0; r < 4; ++r) c[r] -= pm[r][0] * off[0] + pm[r][1] * off[1] + pm[r][2] * off[2];
    ++rough().fix2d[kind & 1];
}

// The check: where the 2D was placed (clip x/w, y/w of the game's 4:3 projection) against its world anchor
// seen through the projection the picture itself loaded for this pass (picture.cpp, P x T(-off))
void port_cam_note_2d(int kind, const float world[3], float cx, float cy) {
    if (!port_cam_split_active()) return;
    float off[3];
    port_cam_view_offset(off);
    if (off[0] == 0.0f && off[1] == 0.0f && off[2] == 0.0f) return;
    Mtx v;
    CameraPcs.GetViewMatrix(v);
    float e[3];
    for (int r = 0; r < 3; ++r) e[r] = v[r][0] * world[0] + v[r][1] * world[1] + v[r][2] * world[2] + v[r][3];
    float p[2];
    if (!port_p5_picture_clip(e, p)) return;
    const float dx = (cx - p[0]) * 320.0f, dy = (cy - p[1]) * 224.0f;
    const float miss = __builtin_fabsf(dx) > __builtin_fabsf(dy) ? __builtin_fabsf(dx) : __builtin_fabsf(dy);
    Rough& r = rough();
    if (miss < 0.5f) ++r.landed[kind & 1];
    else ++r.missed[kind & 1];
    if (miss > r.maxMiss) r.maxMiss = miss;
}

void port_cam_note_icon(int shownL, int shownS) {
    if (!port_cam_split_active()) return;
    Rough& r = rough();
    if (shownL) ++r.iconShownL;
    if (shownS && !shownL) ++r.iconHiddenL;
}

void port_cam_anchor_mark(const void* mng, int kind) {
    if (port_cam_cfg_mode() == 0 || !mng) return;
    Anchors& a = anchors();
    if (anchored(mng)) return;
    if (a.n < 64) a.mng[a.n++] = mng;
    if (port_cam_split_active() && kind >= 0 && kind < 3) ++rough().anchorMarks[kind];
}

void port_p5_cam_anchor(int sView);   // picture.cpp: the main projection without (1) or with (0) the offset

int port_cam_anchor_begin(const void* mng) {
    if (!port_cam_split_active() || !anchored(mng)) return 0;
    ++rough().anchorSeen;
    if (port_cam_cfg_plant() == PORT_CAM_PLANT_S_ANCHOR) return 0;
    ++rough().anchorDraws;
    port_p5_cam_anchor(1);
    return 1;
}

void port_cam_anchor_end(int was) {
    if (was) port_p5_cam_anchor(0);
}

int port_cam_fade_offset(float off[3]) {
    off[0] = off[1] = off[2] = 0.0f;
    if (!port_cam_split_active()) return 0;
    port_cam_view_offset(off);
    return off[0] != 0.0f || off[1] != 0.0f || off[2] != 0.0f;
}

// Off unless FFCC_CAM_FADE=l: sorting an object into the other pass changes the draw order, and no
// town route reaches a camera fade (only castle_0 sets one) to measure its look or the digest under it
int port_cam_fade_from_l(void) { return port_cam_fade_l_on(); }

void port_cam_note_fade(int nearS, int nearL) {
    Rough& r = rough();
    ++r.fadeObjs;
    if (nearS) ++r.fadeNearS;
    if (nearL) ++r.fadeNearL;
    if (nearL && !nearS) ++r.fadeOnlyL;
    if (nearS && !nearL) ++r.fadeOnlyS;
}

void port_cam_note_fade_light(void) { ++rough().fadeLight; }

}  // extern "C"
