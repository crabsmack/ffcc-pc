// port/p5/picture.h: the widescreen and draw distance (picture.cpp, port flags) and the render-only
// pose pass (poses.cpp, the game's flags). No host library headers: poses.cpp includes this with the
// game's include order.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// The negative controls (picture.cpp): the game's own test and fade, changed (default 1 and 750).
float port_p5_cull_x(void);
float port_p5_fade_dist(void);
// 0 when widescreen is off, else the clip-space x limit of the 4:3 on-screen test widened to the
// picture's aspect (16:9: 1.3333334, 21:9: 1.75).
float port_p5_ws_limit(void);
// 0 when draw distance is off, else the render fade distance (10,000: the camera's far plane).
float port_p5_dd_far(void);
// FFCC_P5_POSE_LEAK=1: the planted leak (the pose pass leaves the RNG advanced).
int port_p5_pose_leak(void);
// FFCC_P5_PART_ALPHA=0: the control of the particle colours' render alpha (poses.cpp): 0, else 1.
int port_p5_part_alpha_on(void);
// The 2D policy's view of the scenegraph (picture.cpp): the order running (priority), -1 outside.
void port_p5_ws_order(int priority, int phase);
// The 2D policy for the game's 640x448 orthographic projections, set by a game site around what it
// draws (0 = back to the order's policy; nothing when widescreen is off); returns the mode it
// replaces, which the site sets back after its draw.
enum { WS2D_ORDER = 0, WS2D_SPAN = 1, WS2D_CENTRE = 2, WS2D_LEFT = 3, WS2D_RIGHT = 4 };
int port_p5_ws_2d(int mode);
// The factor a draw-only frustum test's x scale takes so it covers the widened picture: (4/3)/aspect
// (1 when widescreen is off). Read by the game's draw-only culls (map objects, particles, shadows).
float port_p5_ws_cull_scale(void);
// A flat backdrop card (the new-game intro's sky, 3950 x 2949 units) made for the 4:3 view, which ends inside the
// widened one: 1 with `out` = `m` widened about the card's centre by the picture's own factor, else 0. `m` and `out`
// are 3x4 model-view matrices, lo/hi the model's bounds, p00/p11 the projection's scales. Draw-only.
int port_p5_ws_card(const float* m, const float* lo, const float* hi, float p00, float p11, float* out);
// The model-view matrix of the particle model being drawn (pppSetDrawEnv gives it, pppDrawMesh reads it).
void port_p5_part_mtx(const float* m);
const float* port_p5_part_mtx_get(void);
// The game's 640x448 2D drawn scaled by s about (cx, cy) (its own coordinates) until the next call; s = 1
// ends it. Draw-only (the local seat's message window larger, port/p7/npc_view.cpp).
void port_p5_2d_zoom(float cx, float cy, float s);

#ifdef __cplusplus
}

namespace ffcc::p5 {
float widescreen_aspect();   // 0 = off
bool widescreen_auto();
void picture_reread();       // widescreen, draw_distance and hud_placement changed during the game: between two frames
void set_display_aspect(float aspect);   // `auto`: the window's shape (port/main.cpp)
}  // namespace ffcc::p5
#endif
