// port/p5/flare.h: lens-flare occlusion restored on the GPU (Aurora patch 0046,
// aurora/depth_probe.h).
//
// pppFrameLensFlare (game logic) peeks the EFB's Z on a grid around the flare's projected centre
// with GXPeekZ and keeps the visible fraction as the flare's alpha (LensFlareWork::m_alpha, MEM1).
// The port's GXPeekZ answers "far" (port/sdk/stubs.cpp), so the game's alpha counts every on-screen
// sample visible, and that is what it keeps: the option changes nothing the game computes. With
// `lens_flare=occluded`, the calc's grid and inputs are remembered outside the game (a host table
// keyed by the work area), and pppRenderLensFlare's draw runs under an Aurora depth probe that
// counts the samples the EFB depth shows visible in the draw's shader, applies the game's alpha
// formula to them and scales the draw's alpha by that over the alpha the game kept.
//
// Widescreen: the game's grid sits where the flare is in its own 4:3 picture, and what it computes from that is its
// state, the same on every peer. The probe and the drawn alpha take the grid moved to where the flare is in the
// widened picture (port_p5_flare_alpha), so a flare in the picture's added sides is drawn too.
//
// Option lens_flare: off | occluded (presentation). Env (checks only):
//   FFCC_FLARE_PLANT=ignore  the probe set but ignored by the shader (scale 1): the control
//   FFCC_FLARE_PLANT=zero    the shader's scale 0: the flare's contribution removed (the check's baseline)
//   FFCC_FLARE_SHIFT=dx,dy   the probe's grid moved by (dx, dy) logical pixels: a flare made to sit
//                            behind geometry where the corpus has none (tools/port/flare_tests.py)
//   FFCC_FLARE_PEEK=1        (with FFCC_FLARE_LOG) the probe's samples also read back by Aurora's EFB
//                            peeks at the same point of the frame; logged "peek,row,visible,on_screen,
//                            console_alpha,stub,scale" when they arrive: the CPU's version of the
//                            shader's sum, for the check
//   FFCC_FLARE_LOG=PATH      one CSV line per calc and per probed draw: kind,row,work,x0,y0,step,n,
//                            refz,count,source_alpha,game_alpha (the scenario search, post_tests'
//                            flare part)
// Status: flare_calcs (calcs seen), flare_probes (draws probed), flare_probe_draws (Aurora's count of
// draws recorded with a probe), flare_skipped (draws without a remembered calc).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// pppFrameLensFlare, after its peek loop: the grid it walked and its inputs (all as the game used
// them). Always called (the table is the port's, not the game's); cheap.
void port_p5_flare_calc(const void* work, int x0, int y0, int step, int width, unsigned ref_z, int count,
                        unsigned source_alpha, unsigned game_alpha, float projected_x);
// pppRenderLensFlare: the alpha to draw with. The game's own unless widescreen is on.
unsigned port_p5_flare_alpha(const void* work, unsigned game_alpha);
// pppRenderLensFlare, around its draw: begin returns 1 when a probe was set (end must follow).
int port_p5_flare_begin(const void* work, unsigned game_alpha);
void port_p5_flare_end(void);

#ifdef __cplusplus
}

namespace ffcc::p5 {
void flare_configure();   // after aurora_initialize
void flare_reread();      // lens_flare changed during the game: between two frames
void flare_status();      // per present: the counters into the status record
}  // namespace ffcc::p5
#endif
