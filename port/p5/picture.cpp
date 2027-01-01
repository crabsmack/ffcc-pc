// port/p5/picture.cpp: the widescreen and draw distance options, the presentation side.
// 
//
// The game keeps its 4:3 on-screen test (CGObject::boundCheck) and its 750-unit distance fade: both
// decide game state (they gate CModel::CalcMatrix, whose bone dynamics draw from the shared
// RNG). These options are presentation-only by construction:
//   widescreen    off | 16:9 | 21:9 | auto (the display's shape). The game's projections are widened
//                 where they leave the game (the GX wrappers below: perspective matrices with a
//                 full-screen viewport get x scaled by (4/3)/aspect), the EFB takes the display's
//                 shape (Aurora patch 0019's display aspect), and the objects only the wider picture
//                 shows are drawn from render-only poses (port/p5/poses.cpp). 2D: see ws_2d below.
//   draw_distance off | far. The objects the game fades out beyond 750 view units are drawn to the
//                 camera's far plane (10,000) with the game's own 1-second fade there, from a render
//                 alpha kept outside the game and render-only poses (poses.cpp).
//   hud_placement edges | 16:9. With widescreen on a picture wider than 16:9, the corner
//                 blocks (WS2D_LEFT/RIGHT) go to the centred 16:9 rectangle's edges instead of the
//                 screen's, so on 21:9 or 32:9 they stay near the action; at 16:9 or narrower the same.
// Each reads its env var once (FFCC_WIDESCREEN, FFCC_DRAW_DISTANCE, FFCC_HUD_PLACEMENT: the options registry's,
// port/options.cpp); not set = off, so every comparison run has them off.
//
// The default-off negative controls (never options; tools/port/pose_tests.py runs them):
//   FFCC_P5_CULL_X=F     the game's own on-screen test at clip-space x limit F (1.3333334 = 16:9): the
//                        gameplay widescreen, which changes game state (dungeon row 2,939)
//   FFCC_P5_FADE_DIST=F  the game's own fade at F view units instead of 750: the gameplay draw
//                        distance (dungeon row 2,994)
//   FFCC_P5_POSE_LEAK=1  the render-only pose pass draws from the RNG and does not restore it: the
//                        invariant must trip (and the trace diverge)
//   FFCC_P5_WS_PLANT=menu_viewports  the menu's sub-viewports (the caravan select's characters) left as the game
//                        set them: stretched from the wide picture's left edge (widescreen_pictures.py's control)
//   FFCC_P5_WS_PLANT=menu_scissor  the menu's scissors left as the game set them while its viewports are mapped
//                        (the portraits cut to a sliver; widescreen_pictures.py's control)
//   FFCC_P5_WS_PLANT=rings_centred  the HUD's corner blocks left in the centred 4:3 (no edge
//                        anchoring): an unreviewed picture change widescreen_pictures.py must catch
#include "picture.h"

#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>

#include "camera.h"
#include "frame_rate.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

#include "../options.h"
#include "../status.h"

// port/runtime/runtime.cpp: the game's last projection, in the state a rollback restores
extern "C" void port_gx_note_projection(const float* m, int ortho);
extern "C" int port_gx_noted_projection(float* out);

namespace {

int g_order = -1;   // the scenegraph order running (its priority), -1 between orders

float env_float(const char* name, float dflt) {
    const char* v = std::getenv(name);
    if (!v || !*v) return dflt;
    char* end = nullptr;
    const float f = std::strtof(v, &end);
    return end != v ? f : dflt;
}

const char* env_str(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

struct Settings {
    float ws_aspect = 0.0f;   // 0 = off; else the picture's aspect (16/9, 21/9, or the display's)
    bool ws_auto = false;
    float dd_far = 0.0f;      // 0 = off; else the render fade distance (the camera's far plane)
    bool leak = false;
    bool plantRings = false;  // FFCC_P5_WS_PLANT=rings_centred
    bool plantMenuVp = false; // FFCC_P5_WS_PLANT=menu_viewports: the menu's sub-viewports left as the game set them
    bool plantMenuSc = false; // FFCC_P5_WS_PLANT=menu_scissor: the menu's scissors left as the game set them
    bool partAlpha = true;    // FFCC_P5_PART_ALPHA=0: the control (particle colours keep the game's fade)
    bool hud169 = false;      // hud_placement=16:9: the corner blocks at the centred 16:9's edges
};

Settings& settings() {
    static Settings s = [] {
        Settings r;
        if (const char* w = env_str("FFCC_WIDESCREEN")) {
            if (!std::strcmp(w, "16:9")) r.ws_aspect = 16.0f / 9.0f;
            else if (!std::strcmp(w, "21:9")) r.ws_aspect = 21.0f / 9.0f;
            else if (!std::strcmp(w, "auto")) { r.ws_auto = true; r.ws_aspect = 16.0f / 9.0f; }
            ffcc::status::set("widescreen", w);
        }
        if (const char* d = env_str("FFCC_DRAW_DISTANCE"); d && !std::strcmp(d, "far")) {
            r.dd_far = 10000.0f;
            ffcc::status::set("draw_distance", d);
        }
        if (const char* l = env_str("FFCC_P5_POSE_LEAK"); l && *l != '0') {
            r.leak = true;
            ffcc::status::set("p5_pose_leak", 1LL);
        }
        if (const char* a = env_str("FFCC_P5_PART_ALPHA"); a && *a == '0') {
            r.partAlpha = false;
            ffcc::status::set("p5_part_alpha_plant", 1LL);
        }
        if (const char* h = env_str("FFCC_HUD_PLACEMENT"); h && !std::strcmp(h, "16:9")) {
            r.hud169 = true;
            ffcc::status::set("hud_placement", h);
        }
        if (const char* p = env_str("FFCC_P5_WS_PLANT"); p && !std::strcmp(p, "rings_centred")) {
            r.plantRings = true;
            ffcc::status::set("p5_ws_plant", p);
        }
        if (const char* p = env_str("FFCC_P5_WS_PLANT"); p && !std::strcmp(p, "menu_viewports")) {
            r.plantMenuVp = true;
            ffcc::status::set("p5_ws_plant", p);
        }
        if (const char* p = env_str("FFCC_P5_WS_PLANT"); p && !std::strcmp(p, "menu_scissor")) {
            r.plantMenuSc = true;
            ffcc::status::set("p5_ws_plant", p);
        }
        return r;
    }();
    return s;
}

// --- the widened projection -------------------------------------------------------------------
// The game's last projection and whether its viewport is the whole 640x448 screen (the offscreen
// renders, fur 128x128, mana 128x128, light 64x64, shadow maps, set viewports of their own and keep
// their projections).
float g_proj[4][4];
GXProjectionType g_projType = GX_PERSPECTIVE;
bool g_haveProj = false;
bool g_fullViewport = true;
int g_2dOverride = 0;   // port_p5_ws_2d(): 0 the order's policy, else a WS2D_* mode
// port_p5_2d_zoom(): the game's 640x448 2D scaled by g_zoom about (g_zoomX, g_zoomY)
// in its own coordinates, for the draws between a zoom and its reset (the local seat's message window)
float g_zoom = 1.0f, g_zoomX = 0.0f, g_zoomY = 0.0f;
bool g_anchorS = false; // port_p5_cam_anchor(): a camera-anchored particle set draws with S's projection
// the split camera's picture projection for this pass (4:3, before widescreen's x scale): P x T(-off), the
// matrix the main perspective view was loaded with; A9's check projects 2D anchors through it
float g_picture[4][4];
bool g_havePicture = false;

bool near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

// The 2D policy for the game's 640x448 orthographic projections (C_MTXOrtho(m, 0, 448, 0, 640, ..)):
//   centre  the HUD and the menus (CMenuPcs::draw, priority 0x49) stay where the designers put them,
//           in the centred 4:3; so do 2D marks the game places with its own 4:3 projection
//   span    everything else across the whole width: fades, tints, the screen-copy effects (a
//           back-buffer copy drawn back as a 640x448 quad), the movie
//   left / right  centre's scale, moved to the left or right edge (the ring/corner HUD elements)
int policy_2d() {
    if (g_2dOverride) return g_2dOverride;
    return g_order == 0x49 ? WS2D_CENTRE : WS2D_SPAN;
}

// the wrappers keep the game's projection when widescreen, the split camera or a 2D zoom is on
bool active() { return settings().ws_aspect > 0.0f || port_cam_mode() != 0 || g_zoom != 1.0f; }

// FFCC_P5_WS_LOG=PATH (a diagnostic, never an option): each distinct projection the game sets (its order, type,
// whether the viewport is the whole screen, the x row as set and as drawn) and each distinct viewport (as set and as
// drawn), in the order first seen (at most 4,000 lines)
void ws_log_line(const char* line) {
    static FILE* f = [] {
        const char* p = env_str("FFCC_P5_WS_LOG");
        return p ? std::fopen(p, "w") : nullptr;
    }();
    static int lines = 0;
    static std::set<std::string> seen;   // each distinct line once
    static const bool all = env_str("FFCC_P5_WS_LOG_ALL") != nullptr;   // every event, in sequence (cap 400,000)
    if (!f || lines >= (all ? 400000 : 4000) || (all && g_order != 0x49) || (!all && !seen.insert(line).second)) return;
    std::fprintf(f, "%s\n", line);
    std::fflush(f);
    ++lines;
}

void ws_log(const float drawn[4][4]) {
    if (!env_str("FFCC_P5_WS_LOG")) return;
    char line[256];
    std::snprintf(line, sizeof line, "order %x type %d full %d set %.6f %.6f %.6f %.6f y %.6f %.6f drawn %.6f %.6f",
                  g_order, (int)g_projType, g_fullViewport ? 1 : 0, g_proj[0][0], g_proj[0][1], g_proj[0][2], g_proj[0][3],
                  g_proj[1][1], g_proj[1][2], drawn[0][0], drawn[0][3]);
    ws_log_line(line);
}

void ws_log_vp(float l, float t, float w, float h, float l2, float w2) {
    if (!env_str("FFCC_P5_WS_LOG")) return;
    char line[160];
    std::snprintf(line, sizeof line, "order %x viewport %.1f %.1f %.1f %.1f drawn %.1f %.1f", g_order, l, t, w, h, l2, w2);
    ws_log_line(line);
}

void ws_log_sc(const u32 s[4], const u32 d[4]) {
    if (!env_str("FFCC_P5_WS_LOG")) return;
    char line[160];
    std::snprintf(line, sizeof line, "order %x scissor %u %u %u %u drawn %u %u", g_order, s[0], s[1], s[2], s[3], d[0], d[2]);
    ws_log_line(line);
}

void apply_projection() {
    if (!g_haveProj) return;
    float m[4][4];
    std::memcpy(m, g_proj, sizeof m);
    // the game's 2D: C_MTXOrtho(m, 0, 448, 0, 640, ..) (the HUD, the menus, fades, the movie)
    const bool ortho2d = g_projType != GX_PERSPECTIVE && near(m[0][0], 2.0f / 640.0f, 1e-6f) && near(m[0][3], -1.0f, 1e-4f);
    if (ortho2d && g_zoom != 1.0f) {   // P = P x Z, Z: p -> c + s (p - c) in the game's 640x448
        for (int r = 0; r < 4; ++r) {
            m[r][3] += (1.0f - g_zoom) * (m[r][0] * g_zoomX + m[r][1] * g_zoomY);
            m[r][0] *= g_zoom;
            m[r][1] *= g_zoom;
        }
    }
    const float k = settings().ws_aspect > 0.0f ? (4.0f / 3.0f) / settings().ws_aspect : 1.0f;   // < 1: wider
    // the edge the left/right blocks are moved to, in clip space: the screen's (1), or with
    // hud_placement=16:9 the centred 16:9 rectangle's on a picture wider than 16:9
    const float edge = settings().hud169 && settings().ws_aspect > 0.0f
                           ? std::fmin(1.0f, (16.0f / 9.0f) / settings().ws_aspect) : 1.0f;
    // the split camera (camera.h): the main perspective view seen from the local seat's L, a translation
    // of S in view space (v_L = v_S - off), folded into the projection: P_L = P x T(-off)
    float off[3] = {0.0f, 0.0f, 0.0f};
    if (g_fullViewport && g_projType == GX_PERSPECTIVE) {
        port_cam_view_offset(off);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                g_picture[r][c] = c == 3 ? m[r][3] - (m[r][0] * off[0] + m[r][1] * off[1] + m[r][2] * off[2]) : m[r][c];
        g_havePicture = true;
        // a camera-anchored set (rain at the look-at, an effect in front of the camera) is drawn with S's
        // projection: L is S translated, so it then sits in front of L as it sat in front of S
        if (g_anchorS) off[0] = off[1] = off[2] = 0.0f;
    }
    if (off[0] != 0.0f || off[1] != 0.0f || off[2] != 0.0f) {
        if (settings().ws_aspect > 0.0f)
            for (int c = 0; c < 4; ++c) m[0][c] *= k;
        float full[4][4];
        std::memcpy(full, m, sizeof full);
        for (int r = 0; r < 4; ++r) full[r][3] = m[r][3] - (m[r][0] * off[0] + m[r][1] * off[1] + m[r][2] * off[2]);
        port_fr_proj(full, g_projType);
        (GXSetProjection)(m, g_projType);   // the type and the registers; then the full matrix over it
        GXSetProjectionFull(full);
        return;
    }
    if (g_fullViewport && settings().ws_aspect > 0.0f) {
        if (g_projType == GX_PERSPECTIVE) {
            for (int c = 0; c < 4; ++c) m[0][c] *= k;
        } else if (ortho2d) {
            switch (policy_2d()) {
            case WS2D_CENTRE:
                for (int c = 0; c < 4; ++c) m[0][c] *= k;
                break;
            case WS2D_LEFT:
                for (int c = 0; c < 4; ++c) m[0][c] *= k;
                m[0][3] -= edge - k;
                break;
            case WS2D_RIGHT:
                for (int c = 0; c < 4; ++c) m[0][c] *= k;
                m[0][3] += edge - k;
                break;
            default:
                break;
            }
        }
    }
    ws_log(m);
    port_fr_proj(m, g_projType);   // frame_rate.cpp: recorded and tagged when on
    (GXSetProjection)(m, g_projType);
}

// The menu's 3D in its sub-viewports (the caravan-select ("Set Out") screen's
// characters outside their slots at 16:9). CMenuPcs::draw (order 0x49) draws each slot's character into a
// viewport of its own (320x224 at x -56, 88, 232, 376; other menus use shifted 640x448 ones) with a 4:3
// projection, which the full-viewport rule above leaves alone; the viewport's x, in the game's 640-wide units,
// was then stretched across the wide picture from its left edge (a slot at x to 1.24x at 16:9), while the menu's
// 2D sits in the centred 4:3. So, with widescreen on and the menu's 2D centred, such a viewport is mapped into
// the centred 4:3 as the 2D is: x -> 320 + (x - 320) k, width x k (k = (4/3)/aspect); its projection stays the
// game's, so the characters keep their shape. Not the whole screen (the full-viewport rule), nor a rectangle at
// the origin (the off-screen renders: fur, mana, light, a 128x128 at 0,0 in the menu, copied to textures).
// A whole-size viewport shifted (the pause menu's portrait at 196,-92, the bonus screen's) maps the same way; its
// scissor (CMenuPcs::SetProjection sets each slot's, the bonus screen's around its circle) follows (menu_scissor).
bool g_vpOffscreen = false;   // the viewport in force is an off-screen render's (at the origin, not the whole screen)
bool g_vpMapped = false;      // the viewport in force was mapped into the centred 4:3 (menu_viewport)
float g_vpGame[2] = {0.0f, 640.0f}, g_vpDrawn[2] = {0.0f, 640.0f};   // its left and width: the game's, as drawn

bool menu_maps() { return g_order == 0x49 && settings().ws_aspect > 0.0f && policy_2d() == WS2D_CENTRE; }

void menu_viewport(f32& left, f32 top, f32& wd, f32 ht) {
    const bool full = near(left, 0.0f, 1.0f) && near(top, 0.0f, 1.0f) && near(wd, 640.0f, 1.0f) && near(ht, 448.0f, 1.0f);
    g_vpOffscreen = !full && near(left, 0.0f, 0.5f) && near(top, 0.0f, 0.5f);
    g_vpMapped = false;
    if (!menu_maps() || full || g_vpOffscreen) return;
    if (settings().plantMenuVp) return;   // FFCC_P5_WS_PLANT=menu_viewports: the control (as before)
    const float k = (4.0f / 3.0f) / settings().ws_aspect;
    g_vpGame[0] = left, g_vpGame[1] = wd;
    left = 320.0f + (left - 320.0f) * k;
    wd *= k;
    g_vpDrawn[0] = left, g_vpDrawn[1] = wd;
    g_vpMapped = true;
}

// The menu's scissors (the pause menu's and the bonus screen's portraits cut to a sliver where their
// mapped place overlapped the game's). CMenuPcs::SetProjection (wm_menu.cpp) sets each model slot's scissor with
// its viewport, in the game's 640x448 units, and Aurora stretches those across the wide picture from its left edge
// like a viewport; the bonus screen's is the portrait's circle (bonus_menu.cpp: the sprite's x + 12, 72 wide). So
// in the menu's order, with its 2D centred, a scissor that is not the whole screen maps into the centred 4:3 as the
// viewports and the 2D do (x -> 320 + (x - 320) k, width x k, rounded outward), except while an off-screen render's
// viewport is in force (fur's 128x128 at 0,0, copied to a texture). The game's own rectangle is kept and re-applied
// when the viewport or the order changes. Draw-only: the game never reads a scissor back.
u32 g_sc[4] = {0, 0, 640, 448};   // the game's last scissor
u32 g_scSent[4] = {0, 0, 640, 448};
bool g_scKnown = false;           // a game scissor was seen with widescreen on (before it: nothing to re-apply)

void apply_scissor(bool force) {
    u32 d[4] = {g_sc[0], g_sc[1], g_sc[2], g_sc[3]};
    const bool full = g_sc[0] == 0 && g_sc[1] == 0 && g_sc[2] >= 640 && g_sc[3] >= 448;
    if (menu_maps() && !full && !g_vpOffscreen && !settings().plantMenuSc) {
        const float k = (4.0f / 3.0f) / settings().ws_aspect;
        const float x0 = 320.0f + (static_cast<float>(g_sc[0]) - 320.0f) * k;
        const float x1 = 320.0f + (static_cast<float>(g_sc[0] + g_sc[2]) - 320.0f) * k;
        const float l = std::fmax(0.0f, std::floor(x0));
        d[0] = static_cast<u32>(l);
        d[2] = static_cast<u32>(std::fmax(0.0f, std::ceil(x1) - l));
    }
    if (!force && !std::memcmp(d, g_scSent, sizeof d)) return;
    std::memcpy(g_scSent, d, sizeof d);
    ws_log_sc(g_sc, d);
    (GXSetScissor)(d[0], d[1], d[2], d[3]);
}

// re-applied where what decides the scissor's mapping changes (the viewport, the order, the 2D policy)
void reapply_scissor() {
    if (g_scKnown && settings().ws_aspect > 0.0f) apply_scissor(false);
}

void note_viewport(float l, float t, float w, float h) {
    if (!g_haveProj) {
        g_fullViewport = near(l, 0.0f, 1.0f) && near(t, 0.0f, 1.0f) && near(w, 640.0f, 1.0f) && near(h, 448.0f, 1.0f);
        return;
    }
    const bool full = near(l, 0.0f, 1.0f) && near(t, 0.0f, 1.0f) && near(w, 640.0f, 1.0f) && near(h, 448.0f, 1.0f);
    if (full == g_fullViewport) return;
    g_fullViewport = full;
    apply_projection();
}

}  // namespace

extern "C" int port_p5_ws_2d(int mode) {
    const int was = g_2dOverride;
    // FFCC_P5_WS_PLANT=rings_centred (widescreen_pictures.py's control): the edge anchoring left out
    if (settings().plantRings && (mode == WS2D_LEFT || mode == WS2D_RIGHT)) mode = WS2D_CENTRE;
    if (settings().ws_aspect <= 0.0f || g_2dOverride == mode) return was;
    g_2dOverride = mode;
    apply_projection();
    reapply_scissor();
    return was;
}

namespace ffcc::p5 {

void picture_reread() {
    Settings& s = settings();
    const std::string &w = ffcc::options::get("widescreen"), &d = ffcc::options::get("draw_distance"), &h = ffcc::options::get("hud_placement");
    s.ws_auto = w == "auto";
    s.ws_aspect = w == "21:9" ? 21.0f / 9.0f : w == "off" ? 0.0f : 16.0f / 9.0f;
    s.dd_far = d == "far" ? 10000.0f : 0.0f;
    s.hud169 = h == "16:9";
}

float widescreen_aspect() { return settings().ws_aspect; }
bool widescreen_auto() { return settings().ws_auto; }

void set_display_aspect(float aspect) {
    // `auto`: the display's shape, never narrower than the original 4:3
    Settings& s = settings();
    if (!s.ws_auto) return;
    s.ws_aspect = aspect > 4.0f / 3.0f ? aspect : 0.0f;
}

}  // namespace ffcc::p5

extern "C" {

float port_p5_cull_x(void) {
    static const float x = [] {
        const float f = env_float("FFCC_P5_CULL_X", 1.0f);
        if (f != 1.0f) ffcc::status::set("p5_cull_x_milli", static_cast<long long>(f * 1000.0f + 0.5f));
        return f;
    }();
    return x;
}

float port_p5_fade_dist(void) {
    static const float d = [] {
        const float f = env_float("FFCC_P5_FADE_DIST", 750.0f);
        if (f != 750.0f) ffcc::status::set("p5_fade_dist", static_cast<long long>(f));
        return f;
    }();
    return d;
}

float port_p5_ws_limit(void) {
    const float a = settings().ws_aspect;
    return a > 0.0f ? a * 0.75f : 0.0f;   // clip-space x limit of the 4:3 test widened to the aspect
}

float port_p5_dd_far(void) { return settings().dd_far; }

float port_p5_ws_cull_scale(void) {
    const float a = settings().ws_aspect;
    return a > 0.0f ? (4.0f / 3.0f) / a : 1.0f;
}

int port_p5_ws_card(const float* m, const float* lo, const float* hi, float p00, float p11, float* out) {
    const float s = port_p5_ws_cull_scale();
    if (!(s < 1.0f) || !m) return 0;
    const float w = hi[0] - lo[0], h = hi[1] - lo[1];
    if (!(w > 0.0f) || !(h > 0.0f) || hi[2] - lo[2] > 0.001f * w) return 0;   // flat, facing its own z
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    float cx[4], cy[4];
    for (int i = 0; i < 4; ++i) {
        const float px = (i & 1) ? hi[0] : lo[0], py = (i & 2) ? hi[1] : lo[1], pz = lo[2];
        const float z = -(m[8] * px + m[9] * py + m[10] * pz + m[11]);
        if (z < 1.0f) return 0;
        cx[i] = p00 * (m[0] * px + m[1] * py + m[2] * pz + m[3]) / z;
        cy[i] = p11 * (m[4] * px + m[5] * py + m[6] * pz + m[7]) / z;
        x0 = std::fmin(x0, cx[i]); x1 = std::fmax(x1, cx[i]);
        y0 = std::fmin(y0, cy[i]); y1 = std::fmax(y1, cy[i]);
    }
    // it faces the camera (upright on the screen), is about as large as the 4:3 view, and is ahead rather than off
    // to a side. By its size, not its edges: scenery may hide those, and a card that a moving camera slides past
    // must not change width on the way.
    if (std::fabs(cy[1] - cy[0]) > 0.01f * std::fabs(cx[1] - cx[0])) return 0;
    if (std::fabs(cx[2] - cx[0]) > 0.01f * std::fabs(cy[2] - cy[0])) return 0;
    if (x1 - x0 < 1.6f || y1 - y0 < 1.2f || x1 - x0 >= 2.5f / s) return 0;
    if (x0 > -0.3f || x1 < 0.3f) return 0;
    const float k = 1.0f / s, mid = (lo[0] + hi[0]) * 0.5f;
    for (int r = 0; r < 3; ++r) {
        out[r * 4 + 0] = m[r * 4 + 0] * k;
        out[r * 4 + 1] = m[r * 4 + 1];
        out[r * 4 + 2] = m[r * 4 + 2];
        out[r * 4 + 3] = m[r * 4 + 3] - m[r * 4 + 0] * mid * (k - 1.0f);
    }
    return 1;
}

namespace { float g_partMtx[12]; bool g_partMtxSet = false; }
void port_p5_part_mtx(const float* m) {
    g_partMtxSet = m != nullptr;
    if (m) std::memcpy(g_partMtx, m, sizeof(g_partMtx));
}
const float* port_p5_part_mtx_get(void) { return g_partMtxSet ? g_partMtx : nullptr; }

int port_p5_pose_leak(void) { return settings().leak ? 1 : 0; }
int port_p5_part_alpha_on(void) { return settings().partAlpha ? 1 : 0; }

// The split camera's views are computed at 0x19, after CCameraPcs::calc set this pass's projection
void port_p5_reapply_projection(void) {
    if (active() && g_haveProj) apply_projection();
}

// camera.h: around a camera-anchored particle set's draw, the main projection without the offset
void port_p5_cam_anchor(int sView) {
    if (g_anchorS == (sView != 0)) return;
    g_anchorS = sView != 0;
    if (active() && g_haveProj) apply_projection();
}

// A9's check (camera.h): a point in S's view space through the picture's projection (P x T(-off)): clip x/w,
// y/w; 0 before the first perspective load or behind the camera
int port_p5_picture_clip(const float view[3], float out[2]) {
    if (!g_havePicture) return 0;
    float c[4];
    for (int r = 0; r < 4; ++r)
        c[r] = g_picture[r][0] * view[0] + g_picture[r][1] * view[1] + g_picture[r][2] * view[2] + g_picture[r][3];
    if (c[3] <= 0.0f) return 0;
    out[0] = c[0] / c[3];
    out[1] = c[1] / c[3];
    return 1;
}

void port_p5_ws_order(int priority, int phase) {
    const int was = g_order;
    g_order = phase == 0 ? priority : -1;
    if (was != g_order && settings().ws_aspect > 0.0f) {   // the 2D policy follows the order
        apply_projection();
        reapply_scissor();
    }
}

// --- the GX wrappers (port/compat/ffcc_compat.h maps the game's calls here) ---------------------
void port_gx_set_projection(const void* mtx, GXProjectionType type) {
    // kept always (a zoom can start between two projections: port_p5_2d_zoom re-applies the last one)
    std::memcpy(g_proj, mtx, sizeof g_proj);
    g_projType = type;
    g_haveProj = true;
    port_gx_note_projection(&g_proj[0][0], type == GX_ORTHOGRAPHIC);
    if (!active()) {
        port_fr_proj(mtx, type);
        (GXSetProjection)(mtx, type);
        return;
    }
    apply_projection();
}

// the game's GXGetProjectionv (port/compat/ffcc_compat.h): the matrix the game set, whatever the picture did to it
void port_gx_get_projectionv(f32* p) {
    if (!port_gx_noted_projection(p)) (GXGetProjectionv)(p);
}

// the game's 2D scaled by `s` about (cx, cy) until the next call (s = 1 ends it); the
// projection in force is re-applied at once. Draw-only: the game's matrices and state are untouched.
void port_p5_2d_zoom(float cx, float cy, float s) {
    if (s == g_zoom && (s == 1.0f || (cx == g_zoomX && cy == g_zoomY))) return;
    g_zoom = s, g_zoomX = cx, g_zoomY = cy;
    if (!g_haveProj) return;
    if (s != 1.0f || settings().ws_aspect > 0.0f || port_cam_mode() != 0) {
        apply_projection();
    } else {   // the zoom ended with nothing else active: the game's own projection back
        port_fr_proj(g_proj, g_projType);
        (GXSetProjection)(g_proj, g_projType);
    }
}

void port_gx_set_viewport(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) {
    f32 l = left, w = wd;
    menu_viewport(l, top, w, ht);
    ws_log_vp(left, top, wd, ht, l, w);
    (GXSetViewport)(l, top, w, ht, nearz, farz);
    port_fr_viewport(l, top, w, ht);
    if (active()) note_viewport(left, top, wd, ht);   // the game's own rectangle decides "full"
    reapply_scissor();
}

// the game's GXGetViewportv (port/compat/ffcc_compat.h): a mapped menu viewport reads back as the game set it, so a
// save and restore (pppYmMana's GXGetViewportv / GXSetViewportv) maps it once, and what the game computes from it
// (pppLensFlare, pppBlurChara) is the 4:3 picture's
void port_gx_get_viewportv(f32* vp) {
    (GXGetViewportv)(vp);
    if (g_vpMapped && vp[0] == g_vpDrawn[0] && vp[2] == g_vpDrawn[1]) vp[0] = g_vpGame[0], vp[2] = g_vpGame[1];
}

// the game's GXSetScissor (port/compat/ffcc_compat.h): passed through with widescreen off; with it on, the menu's
// mapped as its viewports are (apply_scissor)
void port_gx_set_scissor(u32 left, u32 top, u32 wd, u32 ht) {
    if (settings().ws_aspect <= 0.0f) {
        (GXSetScissor)(left, top, wd, ht);
        return;
    }
    g_sc[0] = left, g_sc[1] = top, g_sc[2] = wd, g_sc[3] = ht;
    g_scKnown = true;
    apply_scissor(true);
}

void port_gx_set_viewport_jitter(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz, u32 field) {
    f32 l = left, w = wd;
    menu_viewport(l, top, w, ht);
    ws_log_vp(left, top, wd, ht, l, w);
    (GXSetViewportJitter)(l, top, w, ht, nearz, farz, field);
    port_fr_viewport(l, top, w, ht);
    if (active()) note_viewport(left, top, wd, ht);
    reapply_scissor();
}

}  // extern "C"
