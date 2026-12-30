// port/p5/frame_rate.h: the high frame rate by interpolation.
//  frame_rate.cpp is compiled with the port's
// flags; frame_rate_game.cpp (the game's camera and the planted control) with the game's.
//
// The game logic stays at 29.97 Hz on virtual time. Each live frame is drawn as before but kept off
// the screen (Aurora patch 0026: a silent frame); its FIFO bytes are recorded (the tap) together
// with every matrix load the game makes (GX wrappers below, a tag before each in the FIFO) under a
// stable key. Every picture is then a replay of the latest recorded frame: per logic frame n =
// round(rate x span) presents, the last the whole frame (no substitution: it equals the live frame
// pixel for pixel), the others at t = j/n with each tagged load blended from the previous frame's
// value for the same key (or moved with the interpolated camera when it has no match). No game
// code runs for an in-between frame and nothing is written to the game's memory.
#pragma once

#ifdef __cplusplus
#include <cstdint>
extern "C" {
#else
#include <stdbool.h>
#include <stdint.h>
#endif

// --- the game side (port/compat/ffcc_compat.h maps the game's GX calls here) -------------------
void port_fr_load_pos_mtx(const void* m, uint32_t id);
void port_fr_load_nrm_mtx(const void* m, uint32_t id);
void port_fr_load_tex_mtx(const void* m, uint32_t id, int type);
void port_fr_set_array(int attr, const void* data, uint32_t size, uint8_t stride, bool le);
// Who is drawing (TARGET_PC hooks): a character mesh (CChara::CModel, mesh index, skinned) or none
void port_fr_owner(const void* owner, int sub, int skinned);
// CMaterialMan::SetObjMatrix's model matrix: an object's own matrix names the loads that follow
void port_fr_obj_mtx(const void* mtx);
// an item of the current owner (a particle object's particles: its index) and its age in logic
// frames (has_age 0: none); a load is blended only with the previous frame's load of the same item
// whose age was not greater, so a slot the game recycles (young again) is never paired with what it
// held before
void port_fr_item(int item, int has_age, int age);
// A particle object draws: its birth (port_fr_born, when the game creates one) is part of its loads' key, so an
// address used again never pairs with the object before it; its age going back is then a loop
void port_fr_born(const void* obj);
void port_fr_particle(const void* obj, int sub, int age);
// What the next texture matrix is for (a map shadow) and what it falls on (its own matrix's address; a character is
// its owner), part of its key
void port_fr_tex_src(const void* src, const void* receiver);
// The full-screen shadow map is drawn from here on with this camera (null: it is done); a receiver's parts, copied
// here: the shadow map's two matrices from the world, and the receiver's own to the world; and the next texture
// matrix is that receiver's, of map 0 or 1. The copies are never the game's: the last receiver drawn differs with the
// picture's options, and a static in game/ is in the state two peers compare
void port_fr_shadow_view(const void* view);
void port_fr_shadow_parts(const void* map0, const void* map1, const void* world);
void port_fr_shadow_tex(int map);
// The scene's lights, in view space (p_light.cpp): moved with the in-between's camera
void port_fr_load_light(const void* light, uint32_t id);
// picture.cpp: every projection and viewport the GX gets
void port_fr_proj(const void* mtx, int type);
void port_fr_viewport(float left, float top, float width, float height);

#ifdef __cplusplus
}

namespace ffcc::fr {

struct Slot {
    long long row;       // the logic frame (the stream's row)
    int j, n;            // t = j / n (j == n: the whole frame)
    double field;        // when, in VI fields (fractional)
};

// frame_rate_game.cpp registers the game reads (never linked into the skeleton)
void register_game(void (*camera)(float out[12]), void (*plant_calcmatrix)());

bool on();                         // the option is on (and resolved to a rate)
void init(bool headless, float display_hz);   // after aurora_initialize: the option, the tap
void logic_frame(long long row, uint32_t field);   // CPad::Frame
bool stream_ready();                               // the live frame just ended holds a new picture
void live_frame_end(long long row, bool split);    // after the live frame's (silent) aurora_end_frame
bool next_slot(double field, Slot* out);           // the next slot due by this (fractional) field, if any
void draw(const Slot& s);                          // between aurora_begin_frame and aurora_end_frame
// the slots queued ahead. With ahead() > 0 (the default, 1) a slot is drawn from half a slot period
// before its time (draw_field: the game thread waits for that, as the pacer's wait) and its frame ended at once; Aurora's
// render worker presents it ahead() slot periods after its time (present_due; Aurora patch 0069), so the span's first
// in-between has the next logic frame and its own replay to draw in two slot periods instead of one. 0 (the control,
// FFCC_FR_AHEAD=0): drawn, waited for on the game thread, presented at its time, as before.
int ahead();
double draw_field(const Slot& s);
long long present_due(long long due_us);   // the present's due time (µs, pacer::now_us) from the slot's own; -1: -1
void before_end_frame(long long present_due_us);   // just before aurora_end_frame: the present's time and its tag
// where a present's time went on the game thread, in µs since the process started (pacer::now_us):
// slot = the slot's turn began, begun = aurora_begin_frame returned, drawn = its replay and overlays recorded (the
// wait for its due time follows), ended = aurora_end_frame returned; -1 where not measured. The FR log's columns.
// slotw / stagew = aurora_begin_frame's waits for a frame slot and a staging buffer (µs; patch 0071).
// an in-between whose present time has passed (field_us: the slot's field on the pacer's clock): not drawn, so a slow
// stretch costs pictures and never the game's speed (status frame_rate.skipped_late; FFCC_FR_SKIP_LATE=0 the control)
bool skip_late(const Slot& s, long long field_us, long long now_us);
// a machine that can't keep up. With frame_rate on every game frame is drawn twice at least (out of sight, then
// for the screen), so leaving pictures out isn't enough on a slow one (two cores, online: 67 % speed, 95-100 %
// with frame_rate off). While resting, the game's own frames are presented as with frame_rate off (30 a second); the
// frames are still recorded, so it can go on again at any VI wait. rest_decide(), at each game frame's VI wait:
// rest once the game ran more than a field late in 15 of its last 60 frames; try again after 5 s, twice as long each time
// that fails (60 s at most). Frames that waited for another player don't count (waited_ms, the session's stall time).
// Status frame_rate.rests, rest_spans. FFCC_FR_REST=0: never (the control); =1: always; =A-B: from row A to before row B
// (tests: tools/port/aspect_tests.py)
void rest_decide(long long waited_ms);
bool resting();
struct SlotTimes {
    long long slot = -1, begun = -1, drawn = -1, ended = -1, slotw = -1, stagew = -1;
};
void presented(const Slot& s, long long due_us, long long at_us, uint64_t seq, const SlotTimes& t = {});   // after it
// the live frame's silent end at the VI wait (before / after its aurora_end_frame): logged on its span's lines
void live_end_times(long long t0_us, long long t1_us);
// just before the live frame's silent end at the VI wait: a tag for its render worker times (the FR log's
// lw* columns; Aurora patch 0071)
void tag_live_end();
// a VI field boundary inside the game's logic frame, before its VI wait (the game waited, e.g. for a read:
// every thread blocked, so virtual time moved to the boundary): the FR log's gwait on the span that frame starts
void in_frame_retrace();
void reset();                                      // a soft reset / a restore: hold the next span
// a rollback's restore (port/p6/sim.h set_step_back_hook): reset(), and the frame being recorded
// (begun before the restore, the run it undid in it) is never kept as a span (status frame_rate.restores)
void restored();
// a game frame ended at a quiet replay's VI wait (never presented): its recording is dropped, so the next
// frame's stream holds that frame from its start only (status frame_rate.replayed_frames)
void replayed_frame_end();
void finish();                                     // status keys, the log flushed
// pictures presented so far, those shown more than a slot late, those left out for lateness (port/debug/played_log.cpp)
struct Shown {
    long long presents = 0, late = 0, skipped = 0;
};
Shown shown();
// port/p5/photo.h: with the option on, photo mode freezes the latest whole frame's stream (the
// frame its own tap recorded); spans() counts the frames taken so far (one more: a newer frame); the
// bytes stay valid until the next live frame ends (the caller copies them at once)
long long spans();
bool latest_stream(const uint8_t** data, uint32_t* size, long long* row);
// `ffcc.exe --fr-rot-selftest` (the rotations section, frame_rate.cpp): planted matrices through the rigid blend
// and the element-wise control; a JSON line on stdout, 0 when every case holds
int rot_selftest();
// `ffcc.exe --fr-rate-selftest` (the rate rule, frame_rate.cpp): the table of each value and
// display rate against the rule's rate and slots, a planted control; a JSON line on stdout, 0 when every row holds
int rate_selftest();

}  // namespace ffcc::fr
#endif
