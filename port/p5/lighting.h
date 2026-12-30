// port/p5/lighting.h: the `lighting` option (port/options.cpp): per-vertex (the console's,
// the default) or per-pixel GX lighting (Aurora patch 0050, include/aurora/lighting.h).
// Presentation only: Aurora evaluates the light equations on the GPU and nothing is read back
// into the game.
#pragma once

namespace ffcc::p5 {
// Before aurora_initialize (before any shader is built): hands the option's value to Aurora.
// FFCC_PLANT=lighting_ignored (tools/port/lighting_tests.py's control): the option is reported as
// set, but Aurora is left at per-vertex, the shape of an option the renderer never reads.
void lighting_configure();
// At exit: status "lighting" (the mode Aurora was given), "lighting_lit_shaders",
// "lighting_pixel_shaders", "lighting_fallback_shaders", "gx_shaders", "gx_shader_sum" (hex: the sum
// of the 64-bit hashes of every GX shader source built; equal sums = the same shaders).
void lighting_status();
}  // namespace ffcc::p5
