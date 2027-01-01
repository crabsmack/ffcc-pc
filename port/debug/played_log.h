// port/debug/played_log.h: what a played run's log says about the machine and the run.
//
// A player's report comes with the run's log and little else, so the log answers the first questions by itself:
//
//   [diag] build ... / system ... / graphics ... / displays ... / sound ... / options ...   once, at the start: the
//       package's commit, the OS, CPU, memory and power, the GPU with its driver, each display's mode, the window, the
//       sound driver, the options that are on
//   [event] T s, frame F: ...   what happened when: a map entered, the window's focus, size and display, a controller
//       or a sound device plugged in or out, the screenshot, full screen, photo mode and fast-forward keys, a stall of 250 ms or
//       more and where its time went; 500 lines, then every 100th
//   [diag] at T s, last 300 s ... / [diag] end (WHY) ...   every 5 minutes and at the end: the speed, late frames, the
//       worst frame, the game's, the drawing's and the window's time per frame (p50/p99/max), how late the pacer's
//       waits woke, the pictures of the high frame rate shown late or left out, how often the sound ran dry, free memory, power
//       The wait for other players is a little short (each wait's last 2 ms poll isn't in it): "NET stats" has it whole.
//   [crash] played T s ...   after a crash's report, then "[crash] input T s, frame F: ..." for the last 32 inputs: fingers and
//       where they were, buttons, keys, the focus. Only a crash writes them, and no key pressed while text is typed is among them.
//       The last 5-minute line survives a crash or a kill.
//
// Nothing personal: no path, user, computer, display or sound device name (a headset's name can be its owner's); only
// hardware product names and numbers. An option whose value is a folder is shown as "(a folder)".
//
// Played runs only (main.cpp: a window, no replay, trace comparison, row bound or check's window): every other run
// prints none of it. FFCC_PLAYED_LOG=1 turns it on in a check's run (tools/p8/launcher_tests.py played), =0 off;
// FFCC_PLAYED_LOG_PERIOD_S the summary's period. It only reads: nothing here reaches the game's state, and as part of
// port/debug its own is never in a rollback snapshot (port/p6/state.cpp kSkip).
#pragma once

#include <cstdint>
#include <string>

union SDL_Event;

namespace ffcc::played {

void adapter(const char* message);   // Aurora's "Graphics adapter information" log line, before start()
void start(bool played);             // after Aurora, the options and the pacer are up: the header
bool on();
std::string os_name();             // the operating system and its version; no computer's name in it
void event(const char* fmt, ...);    // "[event] T s, frame F: ..."
void input(const char* fmt, ...);    // for the crash report's last inputs; any thread
void sdl_event(const SDL_Event& ev);   // main.cpp's pump: window, display, sound and controller events, and the inputs
void logic_frame(long long row);     // at each game frame's start (a rollback's replayed frames are skipped)
void stepped();                      // the game ran on (a retrace): what follows is not the last wait's
void waited_late(long long us);      // the pacer: a wait ended this long after its time
void hold_begin(const char* what);   // photo mode or the options menu (null: it says so itself): the game stands still, none of it counts
void hold_end();
void crash_note();                   // the crash hook
void finish(const char* reason);     // the end's summary

// The time of a part of the frame, the pacer's waits inside it left out; a part inside another counts once.
enum Part { kDraw, kWindow, kParts };
class Timed {
public:
    explicit Timed(Part part);
    ~Timed();
    Timed(const Timed&) = delete;
    Timed& operator=(const Timed&) = delete;

private:
    long long t0_ = -1, inner0_ = 0;
    Part part_;
};

}  // namespace ffcc::played
