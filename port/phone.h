// port/phone.h: what differs on a phone (Android's app): the options offered and their defaults, for the app's start
// (compat/linux/android_app.cpp), the launcher (online/launcher_ui.cpp) and the options menu (p5/options_menu.cpp).
// FFCC_LAUNCHER_PHONE=WIDTHxHEIGHT+HOLE (pixels; HOLE: the camera's, left) draws the launcher's phone layout on a PC, for its pictures.
#pragma once

#include <cstdlib>
#include <string>

namespace ffcc::phone {

#if defined(__ANDROID__)
inline constexpr bool on() { return true; }
#else
inline bool on() {
    static const bool preview = std::getenv("FFCC_LAUNCHER_PHONE") != nullptr;
    return preview;
}
#endif

// the game's own messages (notices, the waiting and the shader boxes): a PC's sizes are under 2 mm on a phone; and what they call this device
#if defined(__ANDROID__)
inline constexpr float kLarger = 1.5f;
#define FFCC_THIS_DEVICE "this phone"
#else
inline constexpr float kLarger = 1.0f;
#define FFCC_THIS_DEVICE "this PC"
#endif

// what each costs was measured on a phone; "" where it is the PC's
inline const char* default_of(const std::string& option) {
    static const struct {
        const char *name, *value;
    } k[] = {{"frame_rate", "60"}, {"resolution", "2x"}, {"msaa", "off"}, {"anisotropy", "4x"}, {"shadow_resolution", "2x"},
             {"resampler", "bilinear"}, {"screenshot_key", "off"}, {"photo_mode", "off"}};
    for (const auto& d : k)
        if (option == d.name) return d.value;
    return "";
}

// not the ones that are a key, or a folder no app can open
inline bool offered(const std::string& option) {
    for (const char* n : {"screenshot_key", "photo_mode", "options_menu", "texture_pack", "texture_dump"})
        if (option == n) return false;
    return true;
}

}  // namespace ffcc::phone
