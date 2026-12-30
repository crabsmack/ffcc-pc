// port/p5/photo.h: photo mode.
// 
//
// The option photo_mode (port/options.cpp: off | F8 | F7 | F6 | F5)
// names the key. A press arms it; the game draws its next frame as usual while the frame's FIFO
// stream is recorded (Aurora patch 0026's tap: this module's own, or the high frame rate's when
// frame_rate is on) with a tag at each scenegraph order's start and end; at the end of that frame's
// last drawing order (CGraphicPcs::drawEnd, 0x4B) the frame is presented as usual and the game stops
// there: the photo session runs inside that order, on the game's thread, so nothing of the game runs
// (no calc, no VI field, no virtual time) until it ends. Pausing there, before the next pass's calc,
// keeps the game's memory exactly as the recorded frame drew it, which the replays read (vertex arrays,
// textures). Each picture of the session replays the frozen stream (aurora_replay) through a free
// camera: Aurora patch 0061 folds the camera into the projection of every perspective draw with the
// full 640x448 viewport (the main view: shadows, light maps and fur keep theirs), so the scene keeps
// the view space it was built in; the HUD's orders (the menus, CMenuPcs::draw 0x49) are skipped in the
// replay (patch 0029's draw skip between their tags); the port's overlays (GBA panes, native HUD, radar,
// menu view) are not drawn. Leaving presents the frozen frame once more as the game drew it (the
// identity camera, the HUD), then the game goes on from the same instruction: its camera, its state and
// its timeline never saw the session. Nothing is written to the game's memory (the digest).
//
// Netplay: refused (status photo_refused_online): a seat stopped inside its frame stops its sim step,
// which every peer waits on (measured; FFCC_PHOTO_NET=allow
// lets a test measure it).
//
// Controls (the help panel in the window's corner; never in a capture):
//   keyboard  W/S A/D move, E/Q up/down (world up), Shift x4, Alt x0.25; arrows or the right mouse
//             button look; the left mouse button orbits the point the game's camera looked at; the
//             wheel or +/- the field of view; Z/C roll; R reset; Tab the game's HUD; 1-5 FXAA, sharpen,
//             colour space, gamma, CRT (each cycles its option's values live; 0 puts the options'
//             back); Enter or the screenshot key captures (port/p5/screenshot.h: PNG under
//             <user>/screenshots/, the window's size); H the help; the photo key or Escape leaves
//   pad       left stick move, right stick look, triggers down/up, shoulders roll, d-pad up/down the
//             field of view, d-pad left/right picks a post effect / its next value, A capture, X reset,
//             Y help, Back the HUD, B leaves (the game resumes once every button is up)
//
// Env (tests only):
//   FFCC_PHOTO_SCRIPT=ROW:STEP,STEP..[;ROW:..]  presses the key (an SDL key event through the window's
//            queue) at the VI wait of game frame ROW, then runs the steps instead of live input, one
//            present each: id (identity camera, HUD), nohud, hud, orbit:YAW[:PITCH], look:YAW[:PITCH],
//            move:X:Y:Z (camera-local units), zoom:F, roll:DEG, reset, post:NAME:VALUE, shot (a capture,
//            then presents until it is written), wait:N, sleep:MS (wall time), exit (also implied at the end)
//   FFCC_PHOTO_PLANT=noop   the free camera never reaches Aurora (the pictures check's control)
//   FFCC_PHOTO_HUD=0xNN[,..]  the orders whose draws are the HUD (default 0x49)
//   FFCC_PHOTO_NET=allow    photo mode in a netplay session (the measurement of what it does)
// Status: photo_key, photo_presses, photo_refused_online, photo_sessions, photo_rows, photo_presents,
// photo_view_presents (a moved camera reached Aurora), photo_view_draws (Aurora patch 0061's count),
// photo_hud_hidden_presents, photo_hud_skipped (HUD order spans skipped in replays), photo_post_changes,
// photo_captures, photo_stream_bytes, photo_split_discarded, photo_paused_ms, photo_plant.
#pragma once

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif
// The scenegraph's order boundaries (port/p5/poses.cpp's port_p5_order): the tags, the freeze
void port_photo_order(int priority, int phase);
#ifdef __cplusplus
}

union SDL_Event;

namespace ffcc::photo {

constexpr uint32_t kTagBase = 0xF0790000u;   // a port tag of this module: base | priority << 1 | phase
inline bool is_tag(uint32_t id) { return (id & 0xFFFF0000u) == kTagBase; }

// photo_game.cpp: the game's view (3x4, world to view) and the camera's look-at point, read only
void register_game(void (*camera)(float view[12], float target[3]));

void init(bool headless);
// The session itself (port/main.cpp): presents the frozen frame through the camera until it ends
void set_session_hook(void (*session)());
void on_event(const SDL_Event& ev);         // every window event (port/main.cpp pump())
void before_pump(long long row);            // FFCC_PHOTO_SCRIPT's presses
void frame_boundary();                      // a VI wait ended an Aurora frame (the recording restarts)
void on_split();                            // port_gx_split_frame: the frame is not whole
void on_reset();                            // a soft reset: disarmed

// inside a session (port/main.cpp)
bool begin_session(long long row);          // the frozen stream taken: false = nothing to show
bool tick();                                // input or the script; false once left (the exit presented)
void draw();                                // the frozen frame replayed through the camera
void overlay();                             // the help panel (never on a capture)
const char* kind();                         // the present log's kind of this present
void presented();                           // after aurora_end_frame
void end_session();
void finish();                              // status

}  // namespace ffcc::photo
#endif
