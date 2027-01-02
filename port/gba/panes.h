// port/gba/panes.h: the GBA screens in small corner panes
// on the main window,
// one per player. Each embedded GBA's latest finished frame (port/gba/core.h finished_frame) is uploaded
// into its own ImGui texture, updated in place (Aurora patch 0010), and drawn at present, after
// the game's picture, by nearest neighbour at an integer scale in a corner of the window: P1 top
// left, P2 top right, P3 bottom left, P4 bottom right (the controller port's corner, whichever
// ports hold a GBA). The game's EFB, and so its own capture, never sees them: ImGui is
// composited in the present pass (Aurora's present_target.cpp), after the EFB has been copied.
//
// Geometry (in the present target's pixels, W x H = aurora_get_window_size().native_fb_*): the
// scale s is overlay_scale() below (the overlay_scale option; port/options.h): "auto"
// (the default) the same part of the picture on every screen, s = n = min(H, W x 9 / 16) / 720 (1.5
// at 1080p, 2 at 1440p, 3 at 4K), at least 1; "0.75", "1.5", "2": that many times n. All at most
// min(W / 492, H / 332) (two panes and three margins fit), at least 0.25. Margin m = round(4 s);
// a pane is pw x ph = round(240 s) x round(160 s) at (m, m), (W - m - pw, m), (m, H - m - ph),
// (W - m - pw, H - m - ph). The TV radar (port/hud/radar.h) uses the same scale.
//
// gba_screens: corner = the above. full: the same pane below the game's corner blocks
// (portrait, name, hearts), in the corner while a story scene's bars are up. panels: that place, the client's picture drawn
// again from its memory without its backdrop, its sign and the notice to look at the TV, with alpha; the radar screen's map
// fades out with a story scene's bars, and gba_stats=hidden leaves its status window out (a right-hand pane's map and bonus
// text moved to the edge), and the bonus text goes under the map on a see-through dark strip, along the map's bottom, or by its player's hearts (gba_bonus); gba_map_label names what the map shows. The places are port/gba/pane_layout.h's.
// One map for all (shared_map() below) is panels with, of each GBA, only its bonus text below its player's block (the
// scouter's enemy data stays a panel).
// Other programs (the minigame) and the boot keep their whole picture. The `hud` option, when on, draws the whole pictures itself.
//
// Timing: compose() runs at each present (main.cpp's VIWaitForRetrace hook, after the EFB capture
// point, before aurora_end_frame). A pane shows its core's latest finished frame at that moment,
// uploaded only when it is new (59.7275 Hz GBA frames against the game's presents: some presents
// repeat a frame, some GBA frames are never shown). Until a GBA's program has its own picture up
// (before and during the game's JoyBoot in play) its pane shows the boot status instead (boot_status,
// below).
//
// Env:
//   FFCC_GBA_PANES   unset or 1: on when a port holds a GBA (FFCC_GBA_PORTS); 0: off;
//                    test[:N]: N panes (default 4) of a synthetic picture changing every present,
//                    with no GBA cores (the cost of the panes alone: the pane delta)
//   FFCC_PANE_LOG=PATH      a CSV of every frame end (F,chan,frame,crc32,field), upload
//                           (U,chan,frame,crc32 of the uploaded bytes) and pane drawn
//                           (P,row,field,chan,shown frame,latest finished frame)
//   FFCC_PANE_READBACK_ROW=R, FFCC_PANE_READBACK=PREFIX   at the first present of row >= R, a
//                           present readback (Aurora patch 0011) to PREFIX.rgba, each pane's
//                           latest finished frame to PREFIX.p<chan>.rgba, PREFIX.json (sizes,
//                           scale, rects, frames)
//   FFCC_PANE_PLANT  the pane tests' planted controls: stale (each pane one frame behind),
//                    scale (drawn at s - 1, or s + 1 below s = 1.5), efb (solid rects drawn into
//                    the EFB with GX before the capture point), boot_late (the boot status kept 120
//                    GBA frames past the program's load: pane_tests --boot-status's control)
//   FFCC_PANE_TEST_SOLID=1  with FFCC_GBA_PANES=test: each pane one solid colour (the rect
//                    check: the readback's bounding box of that colour is the pane's rect)
#pragma once

#include <aurora/aurora.h>

struct ImDrawList;   // ImGui's (boot_status)
namespace ffcc::hud::menuart { struct Font; }

namespace ffcc::panes {

// Before aurora_initialize: reads the env and the GBA ports; when panes are on, sets
// config.imGuiInitCallback (ImGui headless too, Aurora patch 0010).
void configure(AuroraConfig& config);
void reread();   // gba_stats, gba_bonus, gba_bonus_font and gba_map_label, at the start and when changed during the game
bool bonus_lettered();   // gba_bonus=hearts: the bonus conditions need the game's lettering (menuart::load)
bool enabled();
// the overlays' scale for a W x H present target (window pixels per GBA pixel), above.
float overlay_scale(int width, int height);
// The panes' own scale: overlay_scale(), but with a GBA port 5-8 (players 5-8 beside players
// 1-4 in each corner, four panes across) at most what lets four panes and five margins fit across
// (auto: the largest integer, so 1 at 1080p, 2 at 1440p, 3 at 4K); the HUD's text keeps overlay_scale.
float pane_scale(int width, int height);
// The pane of controller port `chan` (0-7) at a W x H target (x, y, w, h), as compose() places it:
// ports 4-7 (players 5-8) beside ports 0-3's toward the middle.
void pane_rect(int chan, int width, int height, float r[4]);

// Online, whether `chan` is another player's GBA and not shown: each player's screen shows their
// own only. With gba_online=all, everybody's. Every GBA still
// runs on every machine. False offline and for a spectator. FFCC_NET_PANES=all: every player's shown, as gba_online=all.
bool other_seats(int chan);
// One map for everybody (drawn by port/hud/mphud.cpp), and per player only what is theirs: gba_maps=shared on one PC,
// gba_online=shared online.
bool shared_map();
// Where that map is: x, y, w, h. The middle of the bottom, or of the top (gba_map_place).
void shared_map_rect(int width, int height, float r[4]);
// The part of a width x height window the game's corner blocks sit in: x, y, w, h. The picture (`widescreen`), and with
// hud_placement=16:9 no more than its middle 16:9.
void block_area(int width, int height, float r[4]);
// What the port draws in a corner of its own (the TV radar, the HUD's strips) lines up with those blocks: block_area when the
// picture is 16:9 or wider, else the whole window (a 4:3 picture's bars stay in use), with hud_placement=16:9 no more than its middle 16:9.
void corner_area(int width, int height, float r[4]);
// With one map for all, a player's bonus condition in the area a (block_area), u pixels per unit of the picture's 448 lines:
// over the hearts of players 1 and 2 at the top (chan 0, 1), under the names of 3 and 4 (chan 2, 3). In the game's lettering
// (returns how far it reaches from its side, in those units), or where the GBA's own line goes (r: x and y; w and h given;
// capital: how many lines its first letter has, panels.h).
float bonus_text(::ImDrawList* list, hud::menuart::Font& font, const char* text, int chan, const float a[4], float u, float seen);
void bonus_place(int chan, const float a[4], float u, float scale, int capital, float r[4]);
// with the `hud` option on (port/hud/mphud.h) the HUD draws the GBA pictures where and when
// it shows them; the panes then stay configured (enabled(), ImGui up) but compose() draws nothing.
// Each present before the EFB capture point (only FFCC_PANE_PLANT=efb draws there).
void before_capture();
// Each present between aurora_begin_frame and aurora_end_frame (`row`: the game frames so far).
void compose(long long row);
// After aurora_end_frame: collects a present readback in flight.
void after_present();
// At exit: a readback still in flight is waited for briefly via `present` (one empty frame).
void finish(void (*present)());

// the boot status. From the moment a GBA port is configured until its program's
// own picture is up (two GBA frames finished since the program loaded), its pane shows a panel instead of
// the GBA's screen: "Connecting..." (no program and no image transfer yet: before the game's first JoyBus
// call, or the BIOS's intro and wait), "Loading the GBA program... NN%" with a bar (the JoyBoot's words sent
// so far, port_gba_boot_view), "Starting..." (the program loaded, its first frame not finished). Over the
// BIOS's own picture when it has one (dimmed), else on a dark panel. Drawn with ImGui at present, like the
// panes: never into the EFB, the game's or a GBA's memory, so traces and the corpus are unchanged. The panes
// (compose) and the native HUD's (port/hud/mphud.cpp) call it; it returns true when it drew the panel (the
// caller then draws no GBA picture there). The minigame's own JoyBoot (mgrNN.bin) shows it again.
// FFCC_PANE_LOG adds S,row,field,chan,phase,bytes,total lines (phase 1 connecting, 2 loading, 3 starting) at
// every present a pane's status shows, and a phase 0 line at the present it goes; status gba_boot_status_draws
// counts the panes it was drawn in.
bool boot_status(::ImDrawList* list, int chan, const float r[4], long long row);

}  // namespace ffcc::panes
