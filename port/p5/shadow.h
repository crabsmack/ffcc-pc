// port/p5/shadow.h: the shadow_resolution option (Aurora patch 0062,
// aurora/framebuffer_scale.h).
//
// The game's full-screen shadow (CCameraPcs::drawShadowBegin/End, game/src/p_camera.cpp) draws depth
// from the light into a 480x480 square and copies it as a GX_TF_Z8 texture that every shadowed surface
// samples GX_NEAR. The port draws that square in Aurora's offscreen framebuffer (GXCreateFrameBuffer),
// which stayed 480x480 at every internal resolution. With shadow_resolution above game, Aurora renders
// the game's GXCreateFrameBuffer passes at N times their size (the copy N times larger on each axis,
// sampled with the same normalised coordinates); the game's caster set, GetShadowRect, its matrices and
// everything in MEM1 stay as they are (presentation only).
//
// Option shadow_resolution: game | auto | 2x | 4x | 8x (game first: what a run gets when nothing names
// it; auto = the internal resolution's scale, rounded up). Env (checks only):
//   FFCC_SHADOW_PLANT=ignore  the option read and reported, but Aurora's scale left at 1: the control
// Status: shadow_resolution (the value), shadow_scale (what Aurora was given: 0 auto, 1 game, N),
// shadow_passes, shadow_passes_scaled, shadow_copies, shadow_last_scale, shadow_target ("WxH", the last
// pass's target), shadow_logical ("WxH", what the game asked for), shadow_copy ("WxH", the last copy's
// logical size), shadow_copy_host ("WxH", its host texture's size).
#pragma once

namespace ffcc::p5 {
void shadow_configure();   // after aurora_initialize
void shadow_status();      // per present and at the end: the counters into the status record
}  // namespace ffcc::p5
