// port/p5/post.h: the post-processing pass (Aurora patch 0045, aurora/post_process.h).
//
// Five presentation options, each its own registry row (port/options.cpp), all off by default and
// in play: fxaa (off|on), sharpen (off|0.25|0.5|0.75|1: AMD CAS sharpness), color_space
// (off|ntsc-m|ntsc-j|pal: the source's primaries and white with the game's CRT gamma, to sRGB),
// gamma (off|0.8|0.9|1.1|1.2|1.3: c^(1/g)), crt (off|scanlines|mask). The chain runs at the
// present's resample, after the game's picture is final and before the port's ImGui overlays, so
// nothing reaches the game (render-only, the design notes).
//
// Env (the check's knobs, tools/port/post_tests.py; none in play):
//   FFCC_POST_MODE=force   both passes on every present, effects as the options set (all off: the
//                          identity check); =held: only on presents repeating the held picture
//   FFCC_POST_PLANT=NAME[,NAME]  planted faults: shift, matrix_t, crt_phase, cas_sign, fxaa_flat, gamma
// Status: "post" (the settings as applied: "fxaa=on,sharpen=0.5,..." or "off"), "post_mode",
// "post_plant", "post_passes" (Aurora's count of passes recorded), "post_matrix" (color_space's 3x3).
//
// Photo mode (port/p5/photo.h) adjusts the five live: post_live_set(name, value) applies at once
// (the status keys above keep the run's options), post_restore() puts the options' values back.
#pragma once

#include <string>

namespace ffcc::p5 {
void post_configure();     // after aurora_initialize
void post_after_present(); // status post_passes
const std::string& post_live(const char* name);                           // fxaa, sharpen, color_space, gamma, crt
std::string post_live_set(const char* name, const std::string& value);    // the chain as applied ("off" or "k=v,..")
void post_restore();                                                      // the options' values again
}  // namespace ffcc::p5
