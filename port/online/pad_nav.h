// port/online/pad_nav.h: the launcher by controller. The directional buttons or the left stick move, A chooses, B closes a
// list or leaves a field, the shoulder buttons turn the pages, the right stick scrolls. Any controller; A and B are the
// buttons so labelled, as in the game (a PlayStation's cross and circle). The first press only shows where one is.
// ImGui does the moving; its own SDL backend reads one controller, by place and without the stick, so it gets none.
#pragma once

union SDL_Event;

namespace ffcc::pad_nav {

void start();                           // after ImGui's backend
void stop();
bool on_event(const SDL_Event& e);      // true: taken
void frame();                           // between the backend's NewFrame and ImGui's
int turn(int tab, int count);           // the page the shoulder buttons ask for
void page();                            // at the top of a page: the first item of it gets the focus if it was asked for

void passed_over(bool on);              // round an item a page must not start on (Reset): the next one gets the focus

}  // namespace ffcc::pad_nav
