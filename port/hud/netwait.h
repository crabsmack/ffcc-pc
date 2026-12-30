// port/hud/netwait.h: the online session's waiting screen (while
// a seat waited for the others the game window read "Not responding", because the
// session's wait loop never returned to the frame loop that pumps the window's events).
//
// port/p6/net.h's wait hook (main.cpp net_wait) calls progress() every ~15 ms while the session waits
// for its peers before the first tick, then pumps the window's events and presents a frame; compose()
// draws, centred in that frame with Aurora's ImGui (the background draw list, as port/hud/warmup.h),
// a panel "Waiting for the other players", the seconds waited, this seat ("You are player N of M") and
// "Close this window to stop.". Presentation only: nothing of the game runs during the wait (no tick
// has run yet), and headless runs never draw it.
//
// Status (finish): net_wait_indicator_frames (presents the panel was drawn into).
#pragma once

namespace ffcc::hud::netwait {

// The wait goes on: what this seat waits for, milliseconds waited, this seat and the number of seats.
void progress(const char* what, unsigned waited_ms, int seat, int seats);
// The game started (the session ran its first tick): nothing is drawn after this.
void end();
// At each present inside Aurora's ImGui frame: the panel while waiting.
void compose();
// At exit: the status counter.
void finish();

}  // namespace ffcc::hud::netwait
