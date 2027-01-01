// port/p5/photo.cpp: photo mode (contract in photo.h).
#include "photo.h"

#include <SDL3/SDL.h>
#include <aurora/aurora.h>
#include <aurora/frame_replay.h>
#include <aurora/replay_view.h>
#include <aurora/resim.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../debug/played_log.h"
#include "../options.h"
#include "../p6/net.h"
#include "../status.h"
#include "frame_rate.h"
#include "post.h"
#include "screenshot.h"

extern "C" int port_closing(void);   // port/main.cpp

namespace ffcc::photo {
namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDeg = kPi / 180.0f;
constexpr const char* kEffects[] = {"fxaa", "sharpen", "color_space", "gamma", "crt"};
constexpr const char* kEffectNames[] = {"FXAA", "sharpen", "colour", "gamma", "CRT"};

struct KeyName {
    const char* name;
    SDL_Scancode code;
};
constexpr KeyName kKeys[] = {{"F8", SDL_SCANCODE_F8}, {"F7", SDL_SCANCODE_F7}, {"F6", SDL_SCANCODE_F6}, {"F5", SDL_SCANCODE_F5}};

enum class State { Idle, Armed, Session };

SDL_Scancode g_key = SDL_SCANCODE_UNKNOWN;
bool g_headless = true;
State g_state = State::Idle;
void (*g_session)() = nullptr;
void (*g_camera)(float view[12], float target[3]) = nullptr;

// the recording (this module's tap; the high frame rate's own stream when frame_rate is on)
std::mutex g_lock;
std::vector<uint8_t> g_buf;     // the frame being recorded (since the last boundary)
bool g_boundary = false;        // a frame began after the arm: g_buf holds it from its start
bool g_split = false;           // the frame was split (port_gx_split_frame): not whole
bool g_tapOn = false;
std::vector<uint8_t> g_frozen;  // the session's stream

// the plant, the HUD's orders, netplay
bool g_plantNoop = false;
std::vector<int> g_hudOrders = {0x49};
bool g_netAllow = false;

// the camera: in the frozen view's space (the game's camera at the origin looking down -z), the free
// camera's eye e and its axes (Q's columns: right, up, back), and the field of view's zoom
float g_e[3] = {0, 0, 0};
float g_q[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
float g_zoom = 1.0f;
float g_up[3] = {0, 1, 0};        // world up in the frozen view's space
float g_pivot[3] = {0, 0, -300};  // the game camera's look-at point there
bool g_hideHud = true;
bool g_help = true;
bool g_exiting = false;
int g_exitPresents = 0;
int g_effect = 0;                 // the pad's selected post effect
long long g_row = -1;
const char* g_kind = "ph";
std::string g_title;
bool g_haveTitle = false;
std::vector<SDL_Gamepad*> g_pads;
bool g_padPrev[SDL_GAMEPAD_BUTTON_COUNT] = {};
float g_mouseLook[2] = {0, 0}, g_mouseOrbit[2] = {0, 0}, g_wheel = 0;
uint64_t g_lastNs = 0, g_lastPresentNs = 0, g_sessionStartNs = 0;
uint64_t g_viewDraws0 = 0;

// the script (tests)
struct Entry {
    long long row;
    std::vector<std::string> steps;
};
std::vector<Entry> g_script;
size_t g_scriptNext = 0;           // the next entry to press
std::vector<std::string> g_steps;  // the steps of the coming / running session
bool g_scripted = false;
size_t g_step = 0;
int g_waitLeft = 0;
int g_shotWait = 0;
long long g_shotsBefore = 0;

struct Counters {
    long long presses, refused, sessions, presents, viewPresents, hudHidden, hudSkipped, postChanges, captures,
        streamBytes, splitDiscarded, pausedMs, replayRefused;
} g_c;

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}

// --- the recording --------------------------------------------------------------------------------
void tap(const uint8_t* data, uint32_t size, void*) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_state != State::Armed) return;
    g_buf.insert(g_buf.end(), data, data + size);
}

void set_tap(bool on) {
    if (ffcc::fr::on() || on == g_tapOn) return;   // the high frame rate keeps its own tap
    aurora_set_fifo_tap(on ? &tap : nullptr, nullptr);
    g_tapOn = on;
}

void arm() {
    if (g_state != State::Idle) return;
    if (ffcc::net::active() && !g_netAllow) {
        ++g_c.refused;
        ffcc::status::set("photo_refused_online", g_c.refused);
        ffcc::played::event("the photo mode key (does nothing online)");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_buf.clear();
        g_boundary = false;
        g_split = false;
        g_state = State::Armed;
    }
    set_tap(true);
}

void disarm() {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_state = State::Idle;
        g_buf.clear();
        g_boundary = false;
    }
    set_tap(false);
}

// --- the camera -----------------------------------------------------------------------------------
void rot(const float* axis, float a, float* m) {   // row-major 3x3, a rotation by a about the unit axis
    const float c = std::cos(a), s = std::sin(a), t = 1.0f - c;
    const float x = axis[0], y = axis[1], z = axis[2];
    const float r[9] = {t * x * x + c,     t * x * y - s * z, t * x * z + s * y,
                        t * x * y + s * z, t * y * y + c,     t * y * z - s * x,
                        t * x * z - s * y, t * y * z + s * x, t * z * z + c};
    std::memcpy(m, r, sizeof r);
}
void mul3(const float* a, const float* b, float* o) {
    float r[9];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i * 3 + j] = a[i * 3 + 0] * b[0 * 3 + j] + a[i * 3 + 1] * b[1 * 3 + j] + a[i * 3 + 2] * b[2 * 3 + j];
    std::memcpy(o, r, sizeof r);
}
void apply3(const float* m, const float* v, float* o) {
    float r[3];
    for (int i = 0; i < 3; ++i) r[i] = m[i * 3 + 0] * v[0] + m[i * 3 + 1] * v[1] + m[i * 3 + 2] * v[2];
    std::memcpy(o, r, sizeof r);
}
void col(int c, float* o) {
    for (int i = 0; i < 3; ++i) o[i] = g_q[i * 3 + c];
}
void normalize(float* v) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-9f)
        for (int i = 0; i < 3; ++i) v[i] /= l;
}
void orthonormalize() {   // Gram-Schmidt on Q's columns (back first, then up, right = up x back)
    float x[3], y[3], z[3];
    col(0, x), col(1, y), col(2, z);
    normalize(z);
    const float d = y[0] * z[0] + y[1] * z[1] + y[2] * z[2];
    for (int i = 0; i < 3; ++i) y[i] -= d * z[i];
    normalize(y);
    x[0] = y[1] * z[2] - y[2] * z[1];
    x[1] = y[2] * z[0] - y[0] * z[2];
    x[2] = y[0] * z[1] - y[1] * z[0];
    for (int i = 0; i < 3; ++i) g_q[i * 3 + 0] = x[i], g_q[i * 3 + 1] = y[i], g_q[i * 3 + 2] = z[i];
}
void reset_camera() {
    std::memset(g_e, 0, sizeof g_e);
    const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    std::memcpy(g_q, id, sizeof id);
    g_zoom = 1.0f;
}
bool identity() {
    const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    return g_e[0] == 0 && g_e[1] == 0 && g_e[2] == 0 && g_zoom == 1.0f && std::memcmp(g_q, id, sizeof id) == 0;
}
void move_local(float x, float y, float z) {
    const float d[3] = {x, y, z};
    float w[3];
    apply3(g_q, d, w);
    for (int i = 0; i < 3; ++i) g_e[i] += w[i];
}
void move_up(float a) {
    for (int i = 0; i < 3; ++i) g_e[i] += g_up[i] * a;
}
void look(float yaw, float pitch) {   // about world up through the eye, then about the camera's right
    float r[9];
    rot(g_up, yaw, r);
    mul3(r, g_q, g_q);
    const float xr[3] = {1, 0, 0};
    rot(xr, pitch, r);
    mul3(g_q, r, g_q);
    orthonormalize();
}
void roll(float a) {
    const float zr[3] = {0, 0, 1};
    float r[9];
    rot(zr, a, r);
    mul3(g_q, r, g_q);
    orthonormalize();
}
void orbit(float yaw, float pitch) {   // about the game camera's look-at point
    float right[3], r1[9], r2[9], r[9];
    col(0, right);
    rot(g_up, yaw, r1);
    rot(right, pitch, r2);
    mul3(r1, r2, r);
    float d[3] = {g_e[0] - g_pivot[0], g_e[1] - g_pivot[1], g_e[2] - g_pivot[2]};
    apply3(r, d, d);
    for (int i = 0; i < 3; ++i) g_e[i] = g_pivot[i] + d[i];
    mul3(r, g_q, g_q);
    orthonormalize();
}
void zoom(float f) { g_zoom = std::clamp(g_zoom * f, 0.25f, 8.0f); }

// The view handed to Aurora (patch 0061): post = the frozen view space into the free camera's
// (Q^T (x - e)), pre = the zoom of clip x and y
void view_of(AuroraReplayView& v) {
    std::memset(&v, 0, sizeof v);
    for (int r = 0; r < 3; ++r) {
        float t = 0.0f;
        for (int c = 0; c < 3; ++c) {
            v.post[r * 4 + c] = g_q[c * 3 + r];
            t += g_q[c * 3 + r] * g_e[c];
        }
        v.post[r * 4 + 3] = -t;
    }
    v.post[15] = 1.0f;
    v.pre[0] = g_zoom;
    v.pre[5] = g_zoom;
    v.pre[10] = 1.0f;
    v.pre[15] = 1.0f;
    v.vp_left = 0.0f;
    v.vp_top = 0.0f;
    v.vp_width = 640.0f;
    v.vp_height = 448.0f;
}

// --- the post effects -------------------------------------------------------------------------------
void post_cycle(int i) {
    const auto vals = ffcc::options::values_of(kEffects[i]);
    if (vals.empty()) return;
    const std::string& cur = ffcc::p5::post_live(kEffects[i]);
    size_t k = 0;
    while (k < vals.size() && vals[k] != cur) ++k;
    ffcc::p5::post_live_set(kEffects[i], vals[(k + 1) % vals.size()]);
    ++g_c.postChanges;
}

// --- the replay hooks -------------------------------------------------------------------------------
bool hud_order(int pri) {
    for (int o : g_hudOrders)
        if (o == pri) return true;
    return false;
}

void hook_tag(uint32_t id, void*) {
    if (!is_tag(id) || !g_hideHud) return;
    const int pri = static_cast<int>((id >> 1) & 0xFF);
    if (!hud_order(pri)) return;
    if ((id & 1) == 0) {
        aurora_gx_set_resim(true);   // patch 0029: the order's draws decoded, not recorded
        ++g_c.hudSkipped;
    } else {
        aurora_gx_set_resim(false);
    }
}

// --- input ------------------------------------------------------------------------------------------
void leave() {
    g_exiting = true;
    g_exitPresents = 0;
}

void open_pads() {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; ++i)
        if (SDL_Gamepad* p = SDL_OpenGamepad(ids[i])) g_pads.push_back(p);
    SDL_free(ids);
    std::memset(g_padPrev, 0, sizeof g_padPrev);
}

void close_pads() {
    for (SDL_Gamepad* p : g_pads) SDL_CloseGamepad(p);
    g_pads.clear();
}

bool pad_button(SDL_GamepadButton b) {
    for (SDL_Gamepad* p : g_pads)
        if (SDL_GetGamepadButton(p, b)) return true;
    return false;
}

float pad_axis(SDL_GamepadAxis a) {   // -1..1 with a dead zone (triggers 0..1)
    float best = 0.0f;
    for (SDL_Gamepad* p : g_pads) {
        const float v = SDL_GetGamepadAxis(p, a) / 32767.0f;
        if (std::fabs(v) > std::fabs(best)) best = v;
    }
    const float dz = 0.2f;
    if (std::fabs(best) < dz) return 0.0f;
    return (best - (best > 0 ? dz : -dz)) / (1.0f - dz);
}

bool any_held() {   // keys or buttons the game could see on resume
    for (SDL_GamepadButton b = SDL_GAMEPAD_BUTTON_SOUTH; b < SDL_GAMEPAD_BUTTON_COUNT; b = SDL_GamepadButton(b + 1))
        if (pad_button(b)) return true;
    int n = 0;
    const bool* k = SDL_GetKeyboardState(&n);
    if (!k) return false;
    const SDL_Scancode watch[] = {g_key, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_RETURN, SDL_SCANCODE_W, SDL_SCANCODE_A,
                                  SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_E, SDL_SCANCODE_Q};
    for (SDL_Scancode s : watch)
        if (s > 0 && s < n && k[s]) return true;
    return false;
}

void live_input(float dt) {
    int n = 0;
    const bool* k = SDL_GetKeyboardState(&n);
    auto key = [&](SDL_Scancode s) { return k && s < n && k[s]; };
    const float speed = std::max(150.0f, std::sqrt(g_pivot[0] * g_pivot[0] + g_pivot[1] * g_pivot[1] + g_pivot[2] * g_pivot[2])) *
                        0.8f * (key(SDL_SCANCODE_LSHIFT) || key(SDL_SCANCODE_RSHIFT) ? 4.0f : 1.0f) *
                        (key(SDL_SCANCODE_LALT) || key(SDL_SCANCODE_RALT) ? 0.25f : 1.0f);
    float mx = 0, my = 0, mz = 0, up = 0, yaw = 0, pitch = 0, rl = 0;
    if (key(SDL_SCANCODE_W)) mz -= 1;
    if (key(SDL_SCANCODE_S)) mz += 1;
    if (key(SDL_SCANCODE_A)) mx -= 1;
    if (key(SDL_SCANCODE_D)) mx += 1;
    if (key(SDL_SCANCODE_E)) up += 1;
    if (key(SDL_SCANCODE_Q)) up -= 1;
    if (key(SDL_SCANCODE_LEFT)) yaw += 1;
    if (key(SDL_SCANCODE_RIGHT)) yaw -= 1;
    if (key(SDL_SCANCODE_UP)) pitch += 1;
    if (key(SDL_SCANCODE_DOWN)) pitch -= 1;
    if (key(SDL_SCANCODE_Z)) rl += 1;
    if (key(SDL_SCANCODE_C)) rl -= 1;
    // the pad
    mx += pad_axis(SDL_GAMEPAD_AXIS_LEFTX);
    mz += pad_axis(SDL_GAMEPAD_AXIS_LEFTY);
    yaw -= pad_axis(SDL_GAMEPAD_AXIS_RIGHTX) * 1.5f;
    pitch -= pad_axis(SDL_GAMEPAD_AXIS_RIGHTY) * 1.5f;
    up += pad_axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) - pad_axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
    if (pad_button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) rl += 1;
    if (pad_button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) rl -= 1;
    float zf = 1.0f;
    if (pad_button(SDL_GAMEPAD_BUTTON_DPAD_UP)) zf *= std::pow(1.6f, dt);
    if (pad_button(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) zf /= std::pow(1.6f, dt);
    if (key(SDL_SCANCODE_EQUALS) || key(SDL_SCANCODE_KP_PLUS)) zf *= std::pow(1.6f, dt);
    if (key(SDL_SCANCODE_MINUS) || key(SDL_SCANCODE_KP_MINUS)) zf /= std::pow(1.6f, dt);
    // edges of the pad's buttons
    bool now[SDL_GAMEPAD_BUTTON_COUNT];
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) now[b] = pad_button(SDL_GamepadButton(b));
    auto pressed = [&](SDL_GamepadButton b) { return now[b] && !g_padPrev[b]; };
    if (pressed(SDL_GAMEPAD_BUTTON_SOUTH)) ffcc::shot::request(), ++g_c.captures;
    if (pressed(SDL_GAMEPAD_BUTTON_WEST)) reset_camera();
    if (pressed(SDL_GAMEPAD_BUTTON_NORTH)) g_help = !g_help;
    if (pressed(SDL_GAMEPAD_BUTTON_BACK)) g_hideHud = !g_hideHud;
    if (pressed(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) g_effect = (g_effect + 1) % 5;
    if (pressed(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) post_cycle(g_effect);
    if (pressed(SDL_GAMEPAD_BUTTON_EAST)) leave();
    std::memcpy(g_padPrev, now, sizeof now);

    move_local(mx * speed * dt, my * speed * dt, mz * speed * dt);
    move_up(up * speed * dt);
    if (yaw != 0 || pitch != 0) look(yaw * 1.2f * dt, pitch * 1.2f * dt);
    if (rl != 0) roll(rl * 0.8f * dt);
    if (g_mouseLook[0] != 0 || g_mouseLook[1] != 0) look(-g_mouseLook[0] * 0.004f, -g_mouseLook[1] * 0.004f);
    if (g_mouseOrbit[0] != 0 || g_mouseOrbit[1] != 0) orbit(-g_mouseOrbit[0] * 0.006f, -g_mouseOrbit[1] * 0.006f);
    if (g_wheel != 0) zf *= std::pow(1.1f, g_wheel);
    if (zf != 1.0f) zoom(zf);
    g_mouseLook[0] = g_mouseLook[1] = g_mouseOrbit[0] = g_mouseOrbit[1] = g_wheel = 0;
}

float arg(const std::vector<std::string>& p, size_t i, float d = 0.0f) {
    return i < p.size() ? static_cast<float>(std::atof(p[i].c_str())) : d;
}

std::vector<std::string> split(const std::string& s, char c) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a <= s.size()) {
        const size_t b = s.find(c, a);
        out.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    return out;
}

// one scripted step per present (shot and wait hold the script for more presents)
void script_step() {
    if (g_waitLeft > 0) {
        --g_waitLeft;
        g_kind = "ph_wait";
        return;
    }
    if (g_shotWait > 0) {
        if (ffcc::shot::taken() > g_shotsBefore || --g_shotWait == 0) g_shotWait = 0;
        else {
            g_kind = "ph_wait";
            return;
        }
    }
    if (g_step >= g_steps.size()) {
        leave();
        return;
    }
    const std::vector<std::string> p = split(g_steps[g_step++], ':');
    const std::string& s = p[0];
    g_kind = "ph";
    if (s == "id") {
        reset_camera();
        g_hideHud = false;
        g_kind = "ph_id";
    } else if (s == "nohud") {
        g_hideHud = true;
        g_kind = "ph_nohud";
    } else if (s == "hud") {
        g_hideHud = false;
        g_kind = "ph_hud";
    } else if (s == "orbit") {
        orbit(arg(p, 1) * kDeg, arg(p, 2) * kDeg);
        g_kind = "ph_orbit";
    } else if (s == "look") {
        look(arg(p, 1) * kDeg, arg(p, 2) * kDeg);
        g_kind = "ph_look";
    } else if (s == "move") {
        move_local(arg(p, 1), arg(p, 2), arg(p, 3));
        g_kind = "ph_move";
    } else if (s == "zoom") {
        zoom(arg(p, 1, 1.0f));
        g_kind = "ph_zoom";
    } else if (s == "roll") {
        roll(arg(p, 1) * kDeg);
        g_kind = "ph_roll";
    } else if (s == "reset") {
        reset_camera();
        g_kind = "ph_reset";
    } else if (s == "post" && p.size() >= 3) {
        ffcc::p5::post_live_set(p[1].c_str(), p[2]);
        ++g_c.postChanges;
        g_kind = "ph_post";
    } else if (s == "shot") {
        g_shotsBefore = ffcc::shot::taken();
        ffcc::shot::request();
        ++g_c.captures;
        g_shotWait = 60;
        g_kind = "ph_shot";
    } else if (s == "wait") {
        g_waitLeft = std::max(0, static_cast<int>(arg(p, 1, 1.0f)) - 1);
        g_kind = "ph_wait";
    } else if (s == "sleep") {   // wall time held (the netplay measurement: a seat paused this long)
        SDL_Delay(static_cast<Uint32>(std::max(0.0f, arg(p, 1))));
        g_kind = "ph_wait";
    } else if (s == "exit") {
        leave();
    } else {
        ffcc::status::push("photo_script_unknown", s.c_str());
    }
}

}  // namespace

void register_game(void (*camera)(float view[12], float target[3])) { g_camera = camera; }

void init(bool headless) {
    g_headless = headless;
    const std::string& v = ffcc::options::get("photo_mode");
    for (const auto& k : kKeys)
        if (v == k.name) g_key = k.code;
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    ffcc::status::set("photo_key", v.c_str());
    if (const char* p = env("FFCC_PHOTO_PLANT"); p && !std::strcmp(p, "noop")) {
        g_plantNoop = true;
        ffcc::status::set("photo_plant", p);
    }
    if (const char* h = env("FFCC_PHOTO_HUD")) {
        g_hudOrders.clear();
        for (const std::string& s : split(h, ','))
            if (!s.empty()) g_hudOrders.push_back(static_cast<int>(std::strtol(s.c_str(), nullptr, 0)));
    }
    g_netAllow = env("FFCC_PHOTO_NET") && !std::strcmp(env("FFCC_PHOTO_NET"), "allow");
    if (const char* s = env("FFCC_PHOTO_SCRIPT")) {
        for (const std::string& e : split(s, ';')) {
            const size_t c = e.find(':');
            if (c == std::string::npos) continue;
            Entry en;
            en.row = std::atoll(e.substr(0, c).c_str());
            for (const std::string& st : split(e.substr(c + 1), ','))
                if (!st.empty()) en.steps.push_back(st);
            g_script.push_back(en);
        }
    }
}

void set_session_hook(void (*session)()) { g_session = session; }

void on_event(const SDL_Event& ev) {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    if (g_state != State::Session) {
        if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.scancode == g_key) {
            ++g_c.presses;
            ffcc::status::set("photo_presses", g_c.presses);
            arm();
        }
        return;
    }
    // in a session
    switch (ev.type) {
    case SDL_EVENT_KEY_DOWN: {
        if (ev.key.repeat) break;
        const SDL_Scancode s = ev.key.scancode;
        if (s == g_key || s == SDL_SCANCODE_ESCAPE) leave();
        else if (s == SDL_SCANCODE_R) reset_camera();
        else if (s == SDL_SCANCODE_TAB) g_hideHud = !g_hideHud;
        else if (s == SDL_SCANCODE_H) g_help = !g_help;
        else if (s == SDL_SCANCODE_RETURN || s == SDL_SCANCODE_KP_ENTER) {
            if (!ffcc::shot::is_key(s)) ffcc::shot::request(), ++g_c.captures;
        } else if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_5) post_cycle(s - SDL_SCANCODE_1);
        else if (s == SDL_SCANCODE_0) {
            ffcc::p5::post_restore();
            ++g_c.postChanges;
        }
        if (ffcc::shot::is_key(s)) ++g_c.captures;   // the screenshot module takes it (its own on_event)
        break;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (ev.motion.state & SDL_BUTTON_RMASK) g_mouseLook[0] += ev.motion.xrel, g_mouseLook[1] += ev.motion.yrel;
        else if (ev.motion.state & SDL_BUTTON_LMASK) g_mouseOrbit[0] += ev.motion.xrel, g_mouseOrbit[1] += ev.motion.yrel;
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        g_wheel += ev.wheel.y;
        break;
    default:
        break;
    }
}

void before_pump(long long row) {
    while (g_scriptNext < g_script.size() && g_script[g_scriptNext].row <= row) {
        const Entry& e = g_script[g_scriptNext++];
        if (g_key == SDL_SCANCODE_UNKNOWN) continue;
        g_steps = e.steps;
        g_scripted = true;
        if (!SDL_WasInit(SDL_INIT_EVENTS)) SDL_InitSubSystem(SDL_INIT_EVENTS);   // headless: as the screenshot test's
        for (const bool down : {true, false}) {
            SDL_Event ev;
            std::memset(&ev, 0, sizeof ev);
            ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            ev.key.timestamp = SDL_GetTicksNS();
            ev.key.scancode = g_key;
            ev.key.down = down;
            if (!SDL_PushEvent(&ev)) ffcc::status::set("photo_error", SDL_GetError());
        }
    }
}

void frame_boundary() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_state != State::Armed) return;
    if (g_split) ++g_c.splitDiscarded;
    g_buf.clear();
    g_split = false;
    g_boundary = true;
}

void on_split() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_state == State::Armed && g_boundary) g_split = true;
}

void on_reset() {
    if (g_state == State::Armed) disarm();
}

bool begin_session(long long row) {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (ffcc::fr::on()) {
            const uint8_t* d = nullptr;
            uint32_t n = 0;
            g_frozen.clear();
            if (ffcc::fr::latest_stream(&d, &n, nullptr)) g_frozen.assign(d, d + n);
        } else {
            g_frozen.swap(g_buf);
            g_buf.clear();
        }
        g_state = State::Session;
    }
    set_tap(false);
    if (g_frozen.empty()) {
        disarm();
        return false;
    }
    g_row = row;
    ++g_c.sessions;
    ffcc::status::push("photo_rows", std::to_string(row).c_str());
    g_c.streamBytes += static_cast<long long>(g_frozen.size());
    reset_camera();
    g_hideHud = true;
    g_exiting = false;
    g_exitPresents = 0;
    g_step = 0;
    g_waitLeft = g_shotWait = 0;
    g_mouseLook[0] = g_mouseLook[1] = g_mouseOrbit[0] = g_mouseOrbit[1] = g_wheel = 0;
    g_up[0] = 0, g_up[1] = 1, g_up[2] = 0;
    g_pivot[0] = 0, g_pivot[1] = 0, g_pivot[2] = -300;
    if (g_camera) {   // world up and the look-at point in the frozen view's space
        float v[12], t[3];
        g_camera(v, t);
        float up[3] = {v[1], v[5], v[9]};
        const float l = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (l > 0.5f && l < 2.0f) {
            normalize(up);
            std::memcpy(g_up, up, sizeof up);
        }
        float p[3];
        for (int r = 0; r < 3; ++r) p[r] = v[r * 4 + 0] * t[0] + v[r * 4 + 1] * t[1] + v[r * 4 + 2] * t[2] + v[r * 4 + 3];
        if (p[2] < -1.0f && p[2] > -5000.0f && std::isfinite(p[0]) && std::isfinite(p[1])) std::memcpy(g_pivot, p, sizeof p);
    }
    if (!g_scripted) open_pads();
    g_lastNs = g_lastPresentNs = g_sessionStartNs = SDL_GetTicksNS();
    g_viewDraws0 = aurora_replay_view_draws();
    if (SDL_Window* w = g_headless ? nullptr : aurora_get_window()) {
        const char* t = SDL_GetWindowTitle(w);
        g_title = t ? t : "";
        g_haveTitle = true;
        SDL_SetWindowTitle(w, (g_title + " - photo mode").c_str());
    }
    return true;
}

bool tick() {
    if (port_closing() && !g_exiting) leave();   // the window was closed during a save: the game goes on until it is written
    const uint64_t now = SDL_GetTicksNS();
    const float dt = g_headless ? 1.0f / 60.0f : std::clamp(float(now - g_lastNs) * 1e-9f, 0.0f, 0.1f);
    g_lastNs = now;
    if (g_exiting) {
        // the exit picture: the frozen frame as the game drew it; then the game resumes once nothing the
        // game could read is held (at most 1 s)
        if (g_exitPresents > 0 && (g_scripted || !any_held() || g_exitPresents > 60)) return false;
        reset_camera();
        g_hideHud = false;
        if (g_exitPresents == 0) ffcc::p5::post_restore();
        ++g_exitPresents;
        g_kind = "ph_exit";
        return true;
    }
    if (g_scripted) script_step();
    else {
        g_kind = "ph";
        live_input(dt);
    }
    if (g_exiting) return tick();
    return true;
}

void draw() {
    const bool moved = !identity();
    AuroraReplayView v;
    view_of(v);
    aurora_set_replay_view(moved && !g_plantNoop ? &v : nullptr);
    aurora_gx_set_resim(false);
    AuroraReplayHooks h{};
    h.tag = &hook_tag;
    if (!aurora_replay(g_frozen.data(), static_cast<uint32_t>(g_frozen.size()), &h)) ++g_c.replayRefused;
    aurora_gx_set_resim(false);
    aurora_set_replay_view(nullptr);
    ++g_c.presents;
    if (moved) ++g_c.viewPresents;
    if (g_hideHud) ++g_c.hudHidden;
}

void overlay() {
    if (!g_help || g_exiting || ffcc::shot::busy()) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    if (!ws.native_fb_width || !ws.native_fb_height) return;
    ImFont* font = ImGui::GetFont();
    if (!font) return;
    const float s = std::max(0.75f, float(ws.native_fb_height) / 1080.0f);
    const float fs = 18.0f * s;
    char state[256];
    std::snprintf(state, sizeof state, "zoom x%.2f   HUD %s   post: %s", g_zoom, g_hideHud ? "hidden" : "shown",
                  [] {
                      static std::string t;
                      t.clear();
                      for (int i = 0; i < 5; ++i) {
                          const std::string& v = ffcc::p5::post_live(kEffects[i]);
                          if (!v.empty() && v != "off") t += std::string(t.empty() ? "" : ", ") + kEffectNames[i] + " " + v;
                      }
                      return t.empty() ? "off" : t.c_str();
                  }());
    char padline[160];
    std::snprintf(padline, sizeof padline, "Pad: sticks move/look, triggers down/up, shoulders roll, d-pad FOV / post (%s), "
                  "A capture, X reset, Y help, Back HUD, B leave", kEffectNames[g_effect]);
    const char* lines[] = {
        "PHOTO MODE (the game is paused)",
        "Move W/S A/D, up/down E/Q (Shift faster, Alt slower); look: arrows or right mouse; orbit: left mouse",
        "Field of view: wheel or +/-; roll Z/C; R reset; Tab HUD; 1-5 FXAA, sharpen, colour, gamma, CRT; 0 as set",
        "Capture: Enter or the screenshot key; H hides this; leave: the photo key or Esc",
        padline,
        state,
    };
    float w = 0.0f;
    for (const char* l : lines) w = std::max(w, font->CalcTextSizeA(fs, 1e9f, 0.0f, l).x);
    const float pad = 10.0f * s, lh = fs * 1.25f;
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    const ImVec2 p0(12.0f * s, 12.0f * s), p1(p0.x + w + 2 * pad, p0.y + lh * 6 + 2 * pad);
    list->AddRectFilled(p0, p1, IM_COL32(8, 12, 24, 200), 6.0f * s);
    for (int i = 0; i < 6; ++i)
        list->AddText(font, fs, ImVec2(p0.x + pad, p0.y + pad + lh * i), i == 0 ? IM_COL32(255, 230, 140, 255) : IM_COL32(230, 235, 245, 255),
                      lines[i]);
}

const char* kind() { return g_kind; }

void presented() {
    if (g_headless) return;
    // the session's pace: about the display's 60 Hz (a present may also wait on vsync)
    const uint64_t period = 16'666'667ull, now = SDL_GetTicksNS();
    if (now - g_lastPresentNs < period) SDL_DelayPrecise(period - (now - g_lastPresentNs));
    g_lastPresentNs = SDL_GetTicksNS();
}

void end_session() {
    close_pads();
    if (g_haveTitle) {
        if (SDL_Window* w = aurora_get_window()) SDL_SetWindowTitle(w, g_title.c_str());
        g_haveTitle = false;
    }
    ffcc::p5::post_restore();
    aurora_set_replay_view(nullptr);
    g_c.pausedMs += static_cast<long long>((SDL_GetTicksNS() - g_sessionStartNs) / 1'000'000ull);
    const uint64_t draws = aurora_replay_view_draws() - g_viewDraws0;
    ffcc::status::count("photo", "view_draws", static_cast<long long>(draws));
    g_frozen.clear();
    g_frozen.shrink_to_fit();
    g_scripted = false;
    g_steps.clear();
    disarm();
    finish();
}

void finish() {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    ffcc::status::set("photo_sessions", g_c.sessions);
    ffcc::status::set("photo_presents", g_c.presents);
    ffcc::status::set("photo_view_presents", g_c.viewPresents);
    ffcc::status::set("photo_view_draws", static_cast<long long>(aurora_replay_view_draws()));
    ffcc::status::set("photo_hud_hidden_presents", g_c.hudHidden);
    ffcc::status::set("photo_hud_skipped", g_c.hudSkipped);
    ffcc::status::set("photo_post_changes", g_c.postChanges);
    ffcc::status::set("photo_captures", g_c.captures);
    ffcc::status::set("photo_stream_bytes", g_c.streamBytes);
    ffcc::status::set("photo_split_discarded", g_c.splitDiscarded);
    ffcc::status::set("photo_paused_ms", g_c.pausedMs);
    ffcc::status::set("photo_replay_refused", g_c.replayRefused);
}

}  // namespace ffcc::photo

extern "C" void port_photo_order(int priority, int phase) {
    using namespace ffcc::photo;
    if (g_state != State::Armed || priority < 0) return;
    if (!g_boundary) return;
    GXAuroraPortTag(kTagBase | (static_cast<uint32_t>(priority) & 0xFF) << 1 | static_cast<uint32_t>(phase & 1));
    if (priority == 0x4B && phase == 1) {   // CGraphicPcs::drawEnd: the frame is drawn, the next pass not begun
        bool whole;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            whole = !g_split && (ffcc::fr::on() || !g_buf.empty());
        }
        if (whole && g_session) g_session();
    }
}
