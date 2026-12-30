// port/hud/warmup.h: the shader warm-up's progress indicator.
// The pipeline_warmup option (port/options.h; play's default on,
// off in every comparison run) holds the boot in port/main.cpp until Aurora's background pipeline
// warm-up drains: a first start on a cold machine held ~80 s with nothing in the window but black
// (the measurement; with MSAA 4x each pipeline compiles twice, ~3,800 queued). While that hold
// runs, this draws, centred in the window with Aurora's ImGui (the background draw list, at
// present, as the panes and the HUD do; presentation only: nothing of the game has run yet), a
// panel "Preparing shaders (first start only)", a bar and "N of M" (pipelines compiled of those
// queued when the hold began) with the seconds held. It is drawn from the hold's first ~250 ms on
// (a warm start drains in < 1 s: no flash) and never once the hold has ended.
//
// The text uses a TTF the system has (Segoe UI, C:\Windows\Fonts\segoeui.ttf) rasterized at the
// window's height when ImGui starts, added after ImGui's default font so every other overlay keeps
// the default; without it the default font, scaled. Only windowed runs with the option on load it
// (configure); headless runs never set an ImGui callback here (Aurora patch 0010's headless ImGui
// stays off), so a comparison run's frames, readbacks and status are as before.
//
// Status (finish): pipeline_hold_indicator_frames (presents the indicator was drawn into; 0 in
// every run without a hold), and with FFCC_WARMUP_SHOT the shots taken.
//
// Env (checks only):
//   FFCC_WARMUP_SHOT=PREFIX  two present readbacks (Aurora patch 0011, the composited picture the
//                            window gets): PREFIX.hold.rgba at the first indicator frame at or after
//                            FFCC_WARMUP_SHOT_MS of the hold (default 2000) with at least the fraction
//                            FFCC_WARMUP_SHOT_AT compiled (default 0.4: the bar visibly filled),
//                            PREFIX.after.rgba at the first present after the hold (after the hold's
//                            shot has been read back); each with PREFIX.<which>.json {"width",
//                            "height", "done", "total", "ms"} (the hold's progress when requested)
#pragma once

#include <aurora/aurora.h>

#include <cstdint>

struct ImFont;

namespace ffcc::hud::warmup {

// Before aurora_initialize: the font (windowed, pipeline_warmup on).
void configure(AuroraConfig& config);
// The hold began with `total` pipelines queued.
void begin(uint32_t total);
// Each hold iteration, before its present: pipelines still queued, milliseconds held.
void progress(uint32_t left, long long ms);
// The hold is over (drained, capped): nothing is drawn after this.
void end();
// At each present, after the game's overlays (inside Aurora's ImGui frame): the panel while holding.
void compose();
// After each present: collects a shot's readback (FFCC_WARMUP_SHOT).
void after_present();
// At exit: the status counters.
void finish();
// The panel's font (Segoe UI at the window's height), or nullptr: P8's netplay wait panel (netwait.h) too.
ImFont* font();

}  // namespace ffcc::hud::warmup
