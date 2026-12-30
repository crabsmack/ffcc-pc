// port/hud/maptoggle.h: the "Show or hide the map" button (port/runtime/pad_defaults.h action(kMapAction): a controller's
// left shoulder, the keyboard's M, or what the launcher's Controls page gives it). It takes the map off this window's
// picture and puts it back: single player's radar (radar.cpp), the one map for all (mphud.cpp), a player's own (port/gba/
// panes.cpp, with the bonus condition on or under it). Only what is drawn here: the GBAs, the game and, online, the other
// players know nothing of it. One map for all, or online: one switch, any of this PC's players'; else each player's own.
#pragma once

namespace ffcc::hud::maptoggle {

void update();           // once a frame, after the window's events
bool hidden(int chan);   // player chan (0-7) sees no map now

}  // namespace ffcc::hud::maptoggle
