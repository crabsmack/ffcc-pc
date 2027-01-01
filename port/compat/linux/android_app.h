// port/compat/linux/android_app.h: what the port does only on Android (android_app.cpp); nothing anywhere else.
// Speed: Android sets the processor's clocks from what an app did before, too low for a game that rests between frames.
// Its performance hints (API 33) take the work a frame took and the time it had, for each thread that must be in time.
// Input: the buttons on the screen, as one more controller of SDL's. None of it reads or writes game state.
#pragma once

#include <cstdio>

struct SDL_Window;
union SDL_Event;

namespace ffcc::droid {
#if defined(__ANDROID__)
void defaults();                                       // the app: a player's options, a phone's where they differ
void start(SDL_Window* window, float display_hz);      // Aurora is up, the options read
void logic_frame(long long busy_us, long long fields);  // the game's frame ended: its work, and the fields it spanned
void event(const SDL_Event& e);
void pump();                                           // before the window's events are read
// An online game goes on while the player is in another app (OnlineService.java keeps the process): no window events, no
// picture, no sound, no buttons held
void online();                                         // before Aurora is up
bool away();
void finish();
bool picked(const char* path);   // a file the player chose in Android's picker: an address (content://), not a path
bool picked_stat(const char* path, unsigned long long& size, unsigned long long& mtime);
bool picked_sha1(const char* path, char out_hex[41]);
std::FILE* open_picked(const char* path, bool in_order = false);   // of the plain disc, also when the image is compressed; in_order: android_disc.h
void menu(bool open);                                  // the options menu came or went
const char* library();           // libffcc.so's path; the running program is Android's own
#else
inline void defaults() {}
inline void start(SDL_Window*, float) {}
inline void logic_frame(long long, long long) {}
inline void event(const SDL_Event&) {}
inline void pump() {}
inline void online() {}
inline bool away() { return false; }
inline void finish() {}
inline bool picked(const char*) { return false; }
inline bool picked_stat(const char*, unsigned long long&, unsigned long long&) { return false; }
inline bool picked_sha1(const char*, char*) { return false; }
inline std::FILE* open_picked(const char*, bool = false) { return nullptr; }
inline void menu(bool) {}
#endif
}  // namespace ffcc::droid
