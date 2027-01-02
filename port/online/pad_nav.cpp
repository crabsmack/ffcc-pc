#include "pad_nav.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdlib>
#include <map>
#include <utility>

#include "imgui.h"
#include "backends/imgui_impl_sdl3.h"
#include "imgui_internal.h"

namespace ffcc::pad_nav {
namespace {

std::map<SDL_JoystickID, SDL_Gamepad*> g_pads;
bool g_way[2][4] = {};      // held: the buttons', the stick's up, down, left, right
bool g_sent[4] = {};
ImGuiKey g_a = ImGuiKey_None;   // what A was sent as
int g_turn = 0;
bool g_focus = false;

// Keys that Steam types: its desktop layout makes a controller's D-pad and stick the arrow keys, A Enter, B Space, and so on,
// as the player has it set, so every press counted twice and B chose what it had just left. As in the game (gba_pads.cpp): a key
// that goes down with a controller's press is that press's. SDL reads the keys first, so the queue's watch and the
// controllers' state tell, not the order. FFCC_KEYBOARD_WITH_PAD=1: every key counts (the tests' control).
std::atomic<Uint64> g_pressed{0};
bool g_key[SDL_SCANCODE_COUNT] = {};   // down, and not a controller's

bool SDLCALL watch(void*, SDL_Event* e) {
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
        (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && std::abs(int(e->gaxis.value)) > 12000)) g_pressed = SDL_GetTicksNS();
    return true;
}

bool typed(const SDL_KeyboardEvent& k) {
    static const char* all = SDL_getenv("FFCC_KEYBOARD_WITH_PAD");
    if ((all && *all == '1') || k.scancode <= 0 || k.scancode >= SDL_SCANCODE_COUNT) return false;
    bool& mine = g_key[k.scancode];
    if (!k.down) return !std::exchange(mine, false);
    if (mine) return false;
    const Uint64 at = g_pressed;
    bool pad = at && SDL_GetTicksNS() - at < 150 * SDL_NS_PER_MS;
    for (const auto& [id, p] : g_pads) {
        for (int b = 0; b <= SDL_GAMEPAD_BUTTON_MISC2; ++b) pad |= SDL_GetGamepadButton(p, SDL_GamepadButton(b));
        for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) pad |= std::abs(int(SDL_GetGamepadAxis(p, SDL_GamepadAxis(a)))) > 12000;
    }
    mine = !pad;
    return pad;
}

constexpr ImGuiKey kWay[4] = {ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight};

bool popup() { return ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel); }

// shown where the focus is? If not, the press shows it and does nothing else
bool shown() {
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    if (popup() || (g.NavCursorVisible && g.NavId)) return true;
    g_focus = true;
    return false;
}

void ways() {
    for (int i = 0; i < 4; ++i) {
        const bool on = g_way[0][i] || g_way[1][i];
        if (on == g_sent[i]) continue;
        g_sent[i] = on;
        if (!on || shown()) ImGui::GetIO().AddKeyEvent(kWay[i], on);
    }
}

// a text field wants to be typed in, not pressed
bool field() {
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    for (const ImGuiNavItemData* r : {&g.NavMoveResultLocal, &g.NavMoveResultLocalVisible, &g.NavMoveResultOther})
        if (r->ID && r->ID == g.NavId) return r->ItemFlags & ImGuiItemFlags_Inputable;
    return false;
}

enum class Does { Nothing, Choose, Back };

Does does(SDL_JoystickID which, SDL_GamepadButton b) {
    const auto it = g_pads.find(which);
    switch (it == g_pads.end() ? SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN : SDL_GetGamepadButtonLabel(it->second, b)) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return Does::Choose;
    case SDL_GAMEPAD_BUTTON_LABEL_B: case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return Does::Back;
    case SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN: break;
    default: return Does::Nothing;
    }
    return b == SDL_GAMEPAD_BUTTON_SOUTH ? Does::Choose : b == SDL_GAMEPAD_BUTTON_EAST ? Does::Back : Does::Nothing;
}

void button(SDL_JoystickID which, SDL_GamepadButton b, bool down) {
    ImGuiIO& io = ImGui::GetIO();
    if (b >= SDL_GAMEPAD_BUTTON_DPAD_UP && b <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
        g_way[0][b - SDL_GAMEPAD_BUTTON_DPAD_UP] = down;
        return ways();
    }
    if (b == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || b == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) {
        if (down && !popup()) g_turn += b == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER ? -1 : 1;
        return;
    }
    const Does d = does(which, b);
    if (d == Does::Back) io.AddKeyEvent(ImGuiKey_GamepadFaceRight, down);
    if (d != Does::Choose) return;
    if (!down) {
        if (g_a != ImGuiKey_None) io.AddKeyEvent(g_a, false);
        g_a = ImGuiKey_None;
    } else if (g_a == ImGuiKey_None && shown()) {
        io.AddKeyEvent(g_a = field() ? ImGuiKey_GamepadFaceUp : ImGuiKey_GamepadFaceDown, true);
    }
}

void axis(SDL_GamepadAxis a, int v) {
    const bool x = a == SDL_GAMEPAD_AXIS_LEFTX;
    if (x || a == SDL_GAMEPAD_AXIS_LEFTY) {
        for (const int s : {-1, 1}) {
            bool& on = g_way[1][(x ? 2 : 0) + (s > 0)];
            on = v * s > (on ? 12000 : 18000);
        }
        ways();
    } else if (a == SDL_GAMEPAD_AXIS_RIGHTY) {   // ImGui scrolls by its left stick
        const auto part = [&](int s) { return v * s > 8000 ? float(v * s - 8000) / (32767 - 8000) : 0.f; };
        ImGui::GetIO().AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, part(-1) > 0, part(-1));
        ImGui::GetIO().AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, part(1) > 0, part(1));
    }
}

void release() {
    for (auto& s : g_way)
        for (bool& w : s) w = false;
    ways();
    ImGuiIO& io = ImGui::GetIO();
    for (ImGuiKey k : {ImGuiKey_GamepadFaceDown, ImGuiKey_GamepadFaceUp, ImGuiKey_GamepadFaceRight, ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown})
        io.AddKeyEvent(k, false);
    g_a = ImGuiKey_None;
}

}  // namespace

void start() {
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    SDL_AddEventWatch(watch, nullptr);
    io.KeyRepeatDelay = 0.5f, io.KeyRepeatRate = 0.1f;   // moving takes 0.72 and 0.8 of these; ImGui's 0.2 s made two steps of a slow press
}

void stop() {
    SDL_RemoveEventWatch(watch, nullptr);
    for (bool& k : g_key) k = false;
    for (const auto& [id, p] : g_pads) SDL_CloseGamepad(p);
    g_pads.clear();
    for (auto& s : g_way)
        for (bool& w : s) w = false;
    for (bool& s : g_sent) s = false;
    g_a = ImGuiKey_None, g_turn = 0, g_focus = false;
}

bool on_event(const SDL_Event& e) {
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!g_pads.count(e.gdevice.which))
            if (SDL_Gamepad* p = SDL_OpenGamepad(e.gdevice.which)) g_pads[e.gdevice.which] = p;
        return false;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (const auto it = g_pads.find(e.gdevice.which); it != g_pads.end()) SDL_CloseGamepad(it->second), g_pads.erase(it);
        release();
        return false;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: button(e.gbutton.which, SDL_GamepadButton(e.gbutton.button), e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN); return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: axis(SDL_GamepadAxis(e.gaxis.axis), e.gaxis.value); return true;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return typed(e.key);
    case SDL_EVENT_WINDOW_FOCUS_LOST: release(); return false;
    default: return false;
    }
}

void frame() { ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_HasGamepad; }

int turn(int tab, int count) {
    if (!g_turn) return tab;
    tab = (tab + g_turn % count + count) % count;
    g_turn = 0, g_focus = true;
    return tab;
}

void page() {
    if (!g_focus) return;
    g_focus = false;
    ImGui::ClearActiveID();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    ImGui::SetNavWindow(w);
    ImGui::NavInitWindow(w, true);   // (a text field isn't opened by it, as by SetKeyboardFocusHere)
    ImGui::SetNavCursorVisible(true);
}

void passed_over(bool on) { on ? ImGui::PushItemFlag(ImGuiItemFlags_NoNavDefaultFocus, true) : ImGui::PopItemFlag(); }

}  // namespace ffcc::pad_nav
