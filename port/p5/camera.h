// port/p5/camera.h: the split camera in towns. No host library headers: camera.cpp (the game's flags) and the game's own
// files include this.
//
// Two options (port/options.cpp):
//   split_camera off|on  (presentation, free per peer; variant A) each peer's picture follows its own
//                        player in towns; the game's simulation is untouched (its shared camera S keeps
//                        driving the on-screen test, the fade, the stick and the scripts)
//   town_split   off|on  (controls class: sealed in a session's config; variant B) players can walk apart
//                        in towns: the town leash is relaxed while the town mode is on
//                        (CFlat.m_centerState == 1, never on the world map), and the game's on-screen test
//                        and its distance fade take every seat's view, computed in the simulation (the
//                        choice (b)); the picture follows the local player as with split_camera
//
// A seat's view L is the shared camera S translated by delta = (the seat's player) - (the mean of the
// present players), eye and look-at alike: the same direction, fov, z rotation and yaw (so the stick
// still maps as the player sees it). Stateless: computed at every scenegraph pass from the simulated
// state alone (port_cam_order, at CGamePcs::calc1 0x19, after CCameraPcs::calc and before the
// characters move); under town_split the views are a sim section of the snapshot ("split_cam").
// L = S (delta 0) outside the town mode, on the world map, with the TV menus up, and while no present
// player has control (scripted events take every player's control; A6).
//
// The picture takes L in the projection only: the game builds every model-view matrix with S, and
// the main perspective projection is multiplied by the view-space translation (picture.cpp), so the
// map, characters, particles and shadows are seen from L without any game memory written from L.
// The draw-only culls (the map's frustum, particle sets, the full-screen shadow's casters) cover
// every seat's view while a split is on (their frustum's apex pulled back: port_cam_cull_back).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

int port_cam_mode(void);        // 0 off, 1 split_camera (A), 2 town_split (B)
// The scenegraph hook (from port_p5_order): priority -1 a new pass; (0x19, 0) the views computed.
void port_cam_order(int priority, int phase);
// 1 while this pass's views are split (some seat's delta is not 0).
int port_cam_split_active(void);
// The local seat's view-space offset R * delta (the projection's translation; 0 0 0 when not split):
// what the picture's main perspective projection takes in the drawing orders.
void port_cam_view_offset(float out[3]);
// The draw-only culls: how far their frustum's apex is pulled back along the view axis so it covers
// every seat's view this pass (0 when not split).
float port_cam_cull_back(void);
// A seat's view L (the per-seat listener will read it): the view matrix (S's with the seat's
// translation), the look-at and the eye. Returns 1 when the seat's view is split from S this pass,
// 0 when it is S (out are S's). Under town_split it is simulated state (the "split_cam" section).
int port_cam_seat_view(int seat, float view[3][4], float target[3], float eye[3]);
// B (town_split): the leash is off for this pass (town mode, the option on).
int port_cam_leash_off(void);
// B: the 8-corner on-screen test of CGObject::boundCheck against every seat's view: 1 when inside one
// or inViewS (the game's own test, S's). screenMtx: projection x view of S (boundCheck's). Measured
// whether or not the simulation takes it (B4's control leaves it out).
int port_cam_in_any_view(float (*screenMtx)[4], float px, float py, float pz, float radius, int inViewS);
// B: the simulation takes the union test and the seats' fade depth this pass.
int port_cam_union_on(void);
// B: the depth the game's distance fade uses: the smallest over the seats' views (m_screenDepth is S's).
float port_cam_fade_depth(float screenDepthS);
// A: the render-only pose pass's wider set, same shape: inside any seat's view (not only the local
// one, so every peer poses the same objects; the pass writes game memory).
int port_cam_bound_local(float (*screenMtx)[4], float px, float py, float pz, float radius);
// B4: the object boundCheck just tested was inside some seat's view (any of them, or S's); then, from
// CGObject::update, whether it is shown and its bones were computed this frame: counted when it is
// inside a view, shown and not computed.
void port_cam_note_any(int inAnyView);
void port_cam_stale(int shown, int calcRan);

// the rough edges. Presentation only:
// each runs in a drawing order (or marks a particle set from its calc, host-side) and writes no game memory.
// A9, the 2D the game projects on the CPU with S: moved to where L shows its anchor. kind 0 the off-screen
// player icon (CRingMenu::DrawIcon), 1 a memory capsule's name (CGItemObj::DrawOmoideName).
void port_cam_fix_view(int kind, float v[3]);    // a point in S's view space -> L's (v - off)
void port_cam_fix_clip(int kind, float c[4]);    // S's clip (P x V_S x p) -> L's (c - P (off, 0))
// the check: the place the 2D took (clip x/w, y/w) against the anchor through the picture's own projection
void port_cam_note_2d(int kind, const float world[3], float cx, float cy);
void port_cam_note_icon(int shownL, int shownS);
// camera-anchored particle sets (rain at the camera's look-at, effects in front of the camera): marked
// in their calc (kind 0 rain, 1 ConstrainCameraDir, 2 ConstrainCameraDir2), drawn with S's
// projection so they sit in front of L as they sat in front of S
void port_cam_anchor_mark(const void* mng, int kind);
int port_cam_anchor_begin(const void* mng);
void port_cam_anchor_end(int was);
// the map's camera fade (CMapObj's near-camera semi-transparency, the scripts' SetMeshCameraSemiTransRange):
// the local view offset when split (1), whether the fade follows L (off unless FFCC_CAM_FADE=l: unmeasured,
// no town route reaches a camera fade), the counts
int port_cam_fade_offset(float off[3]);
int port_cam_fade_from_l(void);
void port_cam_note_fade(int nearS, int nearL);
void port_cam_note_fade_light(void);

#ifdef __cplusplus
}
#endif
