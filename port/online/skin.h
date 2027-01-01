// port/online/skin.h: the launcher's look: a map behind a framed sheet of parchment, name plates for tabs, raised buttons.
// The pictures are the game's own menu art, read from the player's disc image while the launcher runs and kept nowhere.
// Without a disc image the same places are plain shapes in like colours.
#pragma once
#include <imgui.h>

struct SDL_Renderer;

namespace ffcc::skin {

// ink on the parchment
constexpr unsigned kInkRgba = 0x33230FFF, kTitleRgba = 0x7A3210FF;
constexpr ImVec4 rgb(unsigned c, float a = 1) { return ImVec4(float(c >> 16 & 255) / 255, float(c >> 8 & 255) / 255, float(c & 255) / 255, a); }
constexpr ImVec4 kInk = rgb(0x33230F), kTitle = rgb(0x7A3210), kOk = rgb(0x35561F), kYou = rgb(0x1C6A06), kWarn = rgb(0x7E4300), kBad = rgb(0xA01C10),
                 kDim = rgb(0x553D1C);

void open(SDL_Renderer* ren, const char* disc, float scale);
bool art();       // the disc's pictures are there
void close();     // before the renderer goes
void theme();     // ImGui's colours
// a phone's layout: a lower frame, rows a finger hits; then every frame what the camera's hole takes at each side
void phone();
void safe(float left, float right);
float tabs_at();   // the tabs' distance from the top
// The options menu in the game (port/p5/options_menu.h): only panel() and groove(), inside a frame of Aurora's ImGui.
void open_in_game(const char* disc, float scale);
void panel(ImDrawList* dl, ImVec2 a, ImVec2 b);   // the framed sheet alone
void groove(ImDrawList* dl, ImVec2 a, ImVec2 b, float at, bool hot);   // the slider's look; at 0-1

// the whole window: the background and the framed sheet; inner: where a page goes
void backdrop(ImDrawList* dl, ImVec2 at, ImVec2 size, ImVec2* inner_min, ImVec2* inner_max);
// the tabs in one row over the frame; the one clicked, else on
int tabs(const char* const* names, int count, int on, ImVec2 at, float wide);
bool button(const char* label, ImVec2 size = ImVec2(0, 0), bool go = false);   // go: what a page is for (green)
// a new version, in the title's blue: what stands out most; then: a second line, or null; done: how far an update is, lit from the left (< 0: none runs)
bool news(const char* what, const char* then, ImVec2 size, bool click, float done = -1);
bool radio(const char* label, bool on);
bool slider(const char* id, int* value, int min, int max, float wide);   // a groove filled up to a round knob
float button_pad();   // a button's space beside its text, on each side
bool logo(ImDrawList* dl, ImVec2 at, float wide);   // false without art

}  // namespace ffcc::skin
