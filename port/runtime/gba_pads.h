// port/runtime/gba_pads.h: the host's controllers drive the embedded GBAs' keys.
//
// In multiplayer the GBAs are the controllers (a GC pad on port 1
// makes the title single player; with GBAs every player's input comes over the link). So in live
// play, each controller port holding a GBA (FFCC_GBA_PORTS) reads that port's host controller as
// Aurora resolves it (an SDL gamepad assigned to the port, the port's keyboard profile, both
// merged; Aurora's input.json rebinds them) and turns the GameCube controls Aurora reports into the
// GBA's 10 keys (the table in gba_pads.cpp, documented in docs/PLAY.md "Controls: GBA keys"),
// handed to the core through port_gba_set_keys(chan, keys, -1) once per VI field (sample()), the
// only key entry the cores have (port/sdk/gba.cpp). The GameCube pad the game reads on a GBA port is
// "no controller" (mask()), as on the console, where a GBA occupies the port. Nothing happens on a
// port without a GBA: single player is unchanged.
//
// Players 5-8 (GBA ports 5-8 at max_players 8): Aurora has 4 pad ports, so their controllers
// are the SDL gamepads no Aurora port holds, given in connection order to GBA ports 5-8 once every
// GBA port 1-4 has its controller, each kept by its player (an unplugged one waits for the next free
// controller); read raw with Aurora's default layout into the same gba_keys() (gba_pads.cpp
// extra_pads). No keyboard for them. Status gba_pad_extra {assigned, lost}, gba_pad_extra_log
// "row:port", and their key changes in gba_pad_keys p5-p8 / gba_pad_log as players 1-4's.
//
// Live only: off under FFCC_PAD_REPLAY or FFCC_GBA_KEY_REPLAY (run.py's replays drive the cores).
//
// The test driver (tools/port/pad_tests.py; off unless FFCC_TEST_PADS is set, so play never sees
// it): FFCC_TEST_PADS=FILE, one action per line, "ROW ACTION ARGS" (# comments), each done at game
// frame ROW's VIWaitForRetrace, just before Aurora pumps SDL's events:
//   ROW attach N              attach virtual SDL gamepad N (1-8; SDL_AttachVirtualJoystick, type
//                             gamepad, 15 buttons, 6 axes, triggers at rest; all one model,
//                             "FFCC test pad"): Aurora sees a hotplugged controller and assigns it
//                             (pads past the GBA ports 1-4's go to players 5-8, above)
//   ROW attach N touch        ... as the buttons on a phone's screen (pad_defaults.h touch_pad)
//   ROW detach N              detach it (SDL_DetachVirtualJoystick: a hot unplug)
//   ROW button N NAME 0|1     SDL's gamepad button name (a, b, x, y, back, start, leftshoulder,
//                             rightshoulder, dpup, dpdown, dpleft, dpright, ...)
//   ROW axis N NAME VALUE     SDL's gamepad axis name (leftx, lefty, rightx, righty, lefttrigger,
//                             righttrigger), VALUE -32768..32767 (SDL: +y is down)
//   ROW key SCANCODE 0|1      a keyboard key (SDL scancode number) as an SDL key event
//   ROW gbakeys N HEX         GBA N's keys (1-8, KEYINPUT bits as below, 1 = pressed) set directly,
//                             no host pad (port_gba_set_keys): players 5-8 (GBA ports 5-8 at
//                             max_players 8) have no host controller port, so scripted sessions use this
// Headless, the driver initializes SDL's joystick + gamepad subsystems itself with
// SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS (Aurora initializes them only with a window).
// Status: gba_pad_live, gba_pad_keys {pN: changes}, gba_test_pad_actions, gba_test_pad_errors,
// gba_pad_log (with FFCC_TEST_PADS: "row:port:gc buttons:ext:stick x:stick y:gba keys" per change).
// Planted control (pad_tests): FFCC_GBA_PLANT_DROP_KEYS=P drops port P's keys on the way (that
// player stays neutral).
#pragma once

#include <cstdint>
#include <string>

struct PADStatus;

namespace ffcc::gbapads {

void pre_aurora();                  // before aurora_initialize: the test driver's SDL subsystems
void init(bool headless);           // after aurora_initialize and the runtime's init: ports, defaults
void before_pump(long long row);    // VIWaitForRetrace, before aurora_update: the test driver's actions
bool test_action(const char* line);  // one "ACTION ARGS" now (the options menu's script: rows stand still in it); false: not understood
// The options menu: every controller from one layout ("classic", "enhanced") to the other, with <dir>/input.json as the
// launcher's Controls page leaves it. Each player keeps their controller
void set_layout(const std::string& dir, const std::string& from, const std::string& to);
void sample();                      // each VI retrace, before port_gba_field: host -> GBA keys
// The host pads' GBA key rows now (live play only) in rows[seat], and the seats whose row changed (a mask);
// sample() applies those at once, the sim step (port/p6/sim.cpp) at its boundary.
unsigned sample_rows(uint16_t rows[4]);
int command(int port);   // the command-list slot whose button player `port` (0-3) held at the last sample_rows, -1 none
bool host_input();       // this PC's own controllers and keyboard play (no replay), or the test pads
// Players 5-8's controllers (local play, max_players 8): their GBAs' keys set now (port_gba_set_keys,
// as the test driver's gbakeys), outside the sim step's sealed inputs; sample() calls it, and the sim
// step's offline source at its boundary (port/p6/sim.cpp). Online a session's seats 4-7 are
// sealed seats like 0-3, each playing from its own PC's first controller (port/p6/net.cpp), never this.
void sample_upper();

// The mapping (exposed for tests): a GameCube pad as Aurora reports it -> GBA KEYINPUT bits
// (1 = pressed: A 0x1, B 0x2, Select 0x4, Start 0x8, Right 0x10, Left 0x20, Up 0x40, Down 0x80,
// R 0x100, L 0x200).
uint16_t gba_keys(const PADStatus& pad);
void single_pad(PADStatus& pad);     // single player's pad: a GBA's Select opens the menu too
constexpr int kStickThreshold = 64;   // of the stick's 127: past it the stick is an 8-way D-pad

}  // namespace ffcc::gbapads

// The title's character screen, each time it is drawn (wm_menu.cpp DrawCMakeMenu): the players' GBAs there, those who have chosen
// and those making a character, as masks. Returns the line for its message bar while the party waits for somebody, null for
// the game's own. Until then a Start counts only when held for a second (the option party_start=hold)
extern "C" const char* port_party_waits(int connected, int chosen, int making);

// CPad::Frame (game/src/pad.cpp, TARGET_PC) after PADRead: a port holding a GBA reads as no
// GameCube controller (the console's SI has the GBA there), replay or live.
extern "C" void port_gba_pad_mask(PADStatus* status);
