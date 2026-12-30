// port/online/controls_page.h: the launcher's Controls page. For
// each of the four players on this PC: which controller is theirs (Automatic, in the order they connect, or one named
// controller), and what each button does, by the game's actions (what a GameCube's button is called shows only in a
// tooltip). Two views. The picture: the controller drawn, its buttons lit as they are held, and a line
// per button beside it with its action, the actions without one below. An action is picked first, then its button: pressed,
// or clicked in the picture ("which button is Mog", not "what is X for"). The list: an action a line, with its controller
// button and its key. There a click on a button waits for the next press on that device (Esc cancels); a press already used by
// another control of the same player moves here; a key the port itself uses (F11, the Options page's keys) is refused
// with its name. Every change is written at once to <user>/input.json, the file the game reads its controls from: the
// bindings, their defaults and the file are Aurora's (aurora/pad.hpp), the keyboard's defaults pad_defaults.h's.
// A controller's buttons belong to the controller, whichever player holds it; a keyboard layout to its player.
//
// Aurora itself isn't started here, so this page gives it the controllers SDL reports, from the first time the page
// is shown (until then the launcher only counts them: connected()).
//
// The test script (FFCC_LAUNCHER_TEST, launcher_ui.h): controls player N | assign auto|I | bind ROW pad|key | add ROW pad|key (beside what it has) | pick ROW (as in the picture) |
// clear ROW pad|key | reset pad|key | layout classic|enhanced; pad-attach (a virtual controller), pad-button I NAME 0|1, pad-axis I NAME VALUE,
// key SCANCODE_NAME ("Left_Shift": _ for a space), mouse X Y (a click). ROW: a b x y z l r start up down left right stick_up stick_down
// stick_left stick_right c_up c_down c_left c_right map command1-8. controls view picture|list; controls press PART (a click on
// it in the picture). PART: lt lb back ls_up ls_down ls_left ls_right ls_click d_up d_down d_left d_right
// rt rb start north west east south rs_up rs_down rs_left rs_right rs_click. With a script the launcher sees virtual controllers only.
// FFCC_LAUNCHER_PLANT=controls_nosave: changes stay out of the file (launcher_tests' control).
#pragma once

#include <string>

union SDL_Event;

namespace ffcc::controls_page {

struct Host {
    float scale;                                     // the display's
    std::string user_dir;
    std::string (*option)(const std::string& name);  // an option's value as the Options page has it ("" unknown)
    void (*set_option)(const std::string& name, const std::string& value);
};

// The two layouts to start from (the option controls_layout; pad_defaults.h has their buttons), as a line of two choices.
// Picking one gives every controller that layout; what the player had changed comes back with the layout it was changed in.
void layout_choice(const Host& h);

int connected();                      // how many controllers SDL knows, for the Play page: looked at twice a second
void script_hints();                  // a scripted run, before SDL_Init: no physical controller
void draw(const Host& h, bool locked);   // locked: a room is open
bool on_event(const SDL_Event& e);    // true: taken by a waiting button, not for the window
bool script(const Host& h, const std::string* w, int n, std::string& error);   // false: not one of its commands
std::string report();                 // JSON: {"opened", "loaded", "message", "waiting", "controllers", "players"}

}  // namespace ffcc::controls_page
