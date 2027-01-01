// port/compat/linux/android_app.cpp: see android_app.h. Everything here runs on the game's thread.
#if defined(__ANDROID__)
#include "android_app.h"

#include <SDL3/SDL.h>
#include <aurora/keep_running.h>
#include <android/native_window.h>
#include <dirent.h>
#include <dlfcn.h>
#include <nod.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "../../audio/audio.h"
#include "../../debug/played_log.h"
#include "../../options.h"
#include "../../runtime/pad_defaults.h"
#include "../../phone.h"
#include "../../status.h"
#include "android_disc.h"
#include "sha1.h"

extern "C" void Android_LockActivityMutex(void);   // SDL's own: the surface stays while it is held
extern "C" void Android_UnlockActivityMutex(void);

namespace ffcc::droid {
namespace {

constexpr long long kFieldNs = 1001000000LL / 60;
constexpr long long kTargetNs = 2 * kFieldNs * 4 / 5;   // a frame of the game is two fields; a fifth is left spare
constexpr long long kSayFrames = 1800;                  // the log's line, about once a minute

// The NDK marks these as newer than our API level (29), so they are asked for by name.
using Manager = void* (*)();
using Create = void* (*)(void*, const int32_t*, size_t, int64_t);
using Report = int (*)(void*, int64_t);
using SetRate = int32_t (*)(ANativeWindow*, float, int8_t);
Report s_report = nullptr;

struct Thread {   // one hint session each: the game may be in time while the renderer isn't
    const char* name;
    pid_t tid = 0;
    void* session = nullptr;
    long long cpu = 0, sum_ns = 0;
    long long reports = 0, refused = 0;
    void report(long long ns) {
        sum_ns += ns;
        if (!session || ns <= 0) return;
        ++reports;
        if (s_report(session, ns)) ++refused;
    }
} s_game{"game"}, s_render{"render"};

SDL_Window* s_window = nullptr;
float s_rate = 0.0f;
ANativeWindow* s_rated = nullptr;   // the surface that has the rate
bool s_started = false;
long long s_frames = 0;

// ---- the buttons on the screen (TouchControls.java): a GameCube controller of SDL's own making -------------
std::atomic<uint64_t> s_touch{0};     // shown << 48 | buttons << 32 | x << 16 | y, written by the screen's thread
std::atomic<uint32_t> s_tapped{0};    // pressed since the last look: a tap shorter than a frame counts
constexpr SDL_GamepadButton kTouch[] = {   // the bits, TouchControls.java's order: A, X, B, Y, Map, Start, L, R
    SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH,
    SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_MISC3, SDL_GAMEPAD_BUTTON_MISC4};   // L and R as an adapter's
SDL_JoystickID s_pad_id = 0;
SDL_Joystick* s_pad = nullptr;

void touch() {
    const uint64_t t = s_touch.load();
    const uint32_t buttons = static_cast<uint32_t>(t >> 32 & 0xFFFF) | s_tapped.exchange(0);
    const bool shown = t >> 48 & 1;
    if (shown && !s_pad) {
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.vendor_id = ffcc::pads::kTouchVendor, d.product_id = ffcc::pads::kTouchProduct;
        d.naxes = 2, d.axis_mask = 1u << SDL_GAMEPAD_AXIS_LEFTX | 1u << SDL_GAMEPAD_AXIS_LEFTY;
        for (const SDL_GamepadButton b : kTouch) d.button_mask |= 1u << b;
        d.nbuttons = static_cast<Uint16>(std::size(kTouch));   // in the mask's order, as SDL counts them
        d.name = "Touch";
        s_pad_id = SDL_AttachVirtualJoystick(&d);
        s_pad = s_pad_id ? SDL_OpenJoystick(s_pad_id) : nullptr;
        ffcc::pads::touch_pad(s_pad ? s_pad_id : 0);
        std::printf("[android] touch controls: %s\n", s_pad ? "on" : SDL_GetError());
        if (!s_pad) s_touch = 0;
    } else if (!shown && s_pad) {
        SDL_CloseJoystick(s_pad);
        SDL_DetachVirtualJoystick(s_pad_id);
        ffcc::pads::touch_gone(s_pad_id);
        s_pad = nullptr;
        std::printf("[android] touch controls: off\n");
    }
    if (!s_pad) return;
    for (int i = 0; i < static_cast<int>(std::size(kTouch)); ++i) SDL_SetJoystickVirtualButton(s_pad, i, buttons >> i & 1);
    SDL_SetJoystickVirtualAxis(s_pad, 0, static_cast<Sint16>(t >> 16));
    SDL_SetJoystickVirtualAxis(s_pad, 1, static_cast<Sint16>(t));
}

// ---- another app in front (GameActivity.java, on the screen's thread) --------------------------------------
std::atomic<bool> s_out{false};
bool s_online = false, s_away = false;   // s_away: as the game's thread has seen it
Uint64 s_since = 0;

long long cpu_ns(pid_t tid) {   // a thread's processor time: what it worked, its waits left out
    timespec t{};
    const clockid_t id = static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | 6u);   // the kernel's id of a thread's clock
    return clock_gettime(id, &t) ? 0 : t.tv_sec * 1000000000LL + t.tv_nsec;
}

pid_t thread_named(const char* name) {
    pid_t found = 0;
    DIR* d = opendir("/proc/self/task");
    while (const dirent* e = d ? readdir(d) : nullptr) {
        char path[64], comm[32] = "";
        std::snprintf(path, sizeof path, "/proc/self/task/%.16s/comm", e->d_name);
        FILE* f = std::fopen(path, "r");   // io: one short line
        if (!f) continue;
        if (std::fgets(comm, sizeof comm, f) && !std::strncmp(comm, name, std::strlen(name))) found = std::atoi(e->d_name);
        std::fclose(f);
    }
    if (d) closedir(d);
    return found;
}

void hints() {
    const char* off = std::getenv("FFCC_PERF_HINTS");   // 0: the comparison without them
    const char* why = off && !std::strcmp(off, "0") ? "off" : nullptr;
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    const auto manager = reinterpret_cast<Manager>(dlsym(lib, "APerformanceHint_getManager"));
    const auto create = reinterpret_cast<Create>(dlsym(lib, "APerformanceHint_createSession"));
    s_report = reinterpret_cast<Report>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    if (!why && (!manager || !create || !s_report)) why = "needs Android 13";
    void* m = why ? nullptr : manager();
    if (!why && !m) why = "no service";
    s_game.tid = gettid();
    s_render.tid = thread_named("Aurora render");   // Aurora's name for it, as far as Linux keeps one
    for (Thread* t : {&s_game, &s_render}) {
        if (t->tid) t->cpu = cpu_ns(t->tid);
        const int32_t id = t->tid;
        if (!why && id) t->session = create(m, &id, 1, kTargetNs);
    }
    if (!why) why = s_game.session && s_render.session ? "on" : s_game.session ? "the game only" : "refused";
    ffcc::status::set("perf_hints", why);
    std::printf("[android] performance hints %s: threads %d and %d, %.1f ms a frame\n", why, s_game.tid, s_render.tid, kTargetNs / 1e6);
}

}  // namespace

void start(SDL_Window* window, float display_hz) {
    s_window = window;
    // the pictures a second: every field without frame_rate, else what it makes (port/p5/frame_rate.cpp resolve())
    const std::string& fr = ffcc::options::get("frame_rate");
    s_rate = fr == "120" ? 120.0f : fr == "display" && display_hz > 1.0f ? display_hz : 60.0f;
    s_started = true;
    hints();
}

void logic_frame(long long busy_us, long long fields) {
    if (!s_started) return;
    const long long cpu = s_render.tid ? cpu_ns(s_render.tid) : 0;
    const long long drawn = cpu - s_render.cpu;
    s_render.cpu = cpu;
    if (fields < 1 || fields > 4) return;   // a load: the game itself waits
    s_game.report(busy_us * 1000 * 2 / fields);
    s_render.report(drawn * 2 / fields);
    if (++s_frames % kSayFrames) return;
    const long long game = cpu_ns(s_game.tid);
    std::printf("[android] the last %lld frames: game thread %.1f ms a frame (%.1f of it running), render thread %.1f; hints refused %lld of %lld\n",
                kSayFrames, s_game.sum_ns / 1e6 / kSayFrames, (game - s_game.cpu) / 1e6 / kSayFrames, s_render.sum_ns / 1e6 / kSayFrames,
                s_game.refused + s_render.refused, s_game.reports + s_render.reports);
    s_game.cpu = game;
    s_game.sum_ns = s_render.sum_ns = 0;
}

void event(const SDL_Event& e) {
    if (e.type == SDL_EVENT_DID_ENTER_FOREGROUND) s_rated = nullptr;   // back in front: a new surface, maybe at the old address
}

void online() {
    s_online = true;
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");   // else SDL stops the thread that asks it for events
    aurora_set_keep_running(true);
}

bool away() { return s_away; }

// The pictures a second the game makes, so that the screen runs at a rate that fits them. Asked for once a surface.
void pump() {
    // While away SDL isn't asked for events: each time would take it a tenth of a second. The pause it hasn't read yet is
    // dropped with the return
    if (const bool out = s_online && s_out; out != s_away) {
        s_away = out;
        port_audio_set_muted(out);
        if (out) s_since = SDL_GetTicks();
        if (out) std::printf("[android] another app is in front: the online game goes on\n");
        else std::printf("[android] back after %.1f s\n", double(SDL_GetTicks() - s_since) / 1000);
    }
    if (s_away) return;
    touch();
    if (!s_started || !s_window) return;
    static const auto set = reinterpret_cast<SetRate>(dlsym(dlopen("libnativewindow.so", RTLD_NOW), "ANativeWindow_setFrameRate"));   // Android 11
    Android_LockActivityMutex();
    auto* w = static_cast<ANativeWindow*>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(s_window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr));
    const bool ask = w && w != s_rated && set && s_rate > 0.0f;
    const int r = ask ? set(w, s_rate, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT) : 0;
    s_rated = w;
    Android_UnlockActivityMutex();
    if (ask) std::printf("[android] asked for a %.0f Hz screen: %s\n", s_rate, r ? "refused" : "taken");
}

void finish() {
    if (!s_started) return;
    for (const Thread* t : {&s_game, &s_render}) {
        ffcc::status::count("perf_hint_reports", t->name, t->reports);
        ffcc::status::count("perf_hint_refused", t->name, t->refused);
    }
}

bool picked(const char* path) { return !std::strncmp(path, "content:", 8); }

bool picked_stat(const char* path, unsigned long long& size, unsigned long long& mtime) {
    SDL_IOStream* io = SDL_IOFromFile(path, "rb");   // SDL asks Android for the file behind the address
    if (!io) return false;
    struct stat st{};
    const int fd = static_cast<int>(SDL_GetNumberProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1));
    const bool ok = fd >= 0 && !fstat(fd, &st);
    SDL_CloseIO(io);
    size = static_cast<unsigned long long>(st.st_size);
    mtime = static_cast<unsigned long long>(st.st_mtime);
    return ok;
}

bool picked_sha1(const char* path, char out_hex[41]) {   // of the disc in it, when the image is compressed
    FILE* f = open_picked(path, true);
    if (!f) return false;
    std::vector<unsigned char> buf(8u << 20);
    ffcc::sha1::Ctx c;
    while (const size_t n = std::fread(buf.data(), 1, buf.size(), f)) ffcc::sha1::update(c, buf.data(), n);
    const bool ok = std::feof(f) && !std::ferror(f);
    std::fclose(f);
    unsigned char digest[20];
    ffcc::sha1::finish(c, digest);
    for (int i = 0; i < 20; ++i) std::snprintf(out_hex + 2 * i, 3, "%02x", digest[i]);
    return ok;
}

namespace {

struct Decoded {   // a compressed image as a FILE of the plain disc
    NodHandle* h;
    int64_t at = 0;
};
int decoded_read(void* p, char* out, int n) {
    auto* d = static_cast<Decoded*>(p);
    const int64_t got = image_read(d->h, uint64_t(d->at), out, size_t(n));
    if (got > 0) d->at += got;
    return int(got);
}
fpos64_t decoded_seek(void* p, fpos64_t to, int whence) {
    auto* d = static_cast<Decoded*>(p);
    const int64_t size = int64_t(nod_disc_size(d->h));
    const int64_t at = (whence == SEEK_CUR ? d->at : whence == SEEK_END ? size : 0) + to;
    return at < 0 ? -1 : d->at = at;
}
int decoded_close(void* p) {
    auto* d = static_cast<Decoded*>(p);
    nod_free(d->h);
    delete d;
    return 0;
}

}  // namespace

FILE* open_picked(const char* path, bool in_order) {
    SDL_IOStream* io = SDL_IOFromFile(path, "rb");
    if (!io) return nullptr;
    const int fd = dup(static_cast<int>(SDL_GetNumberProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1)));
    SDL_CloseIO(io);
    if (fd < 0) return nullptr;
    if (!compressed(fd)) return fdopen(fd, "rb");
    NodHandle* h = open_image(fd, in_order);
    close(fd);
    return h ? funopen64(new Decoded{h}, decoded_read, nullptr, decoded_seek, decoded_close) : nullptr;
}

void menu(bool open) { SDL_SendAndroidMessage(0x8000, open); }   // GameActivity.java: the screen's buttons make way

// The player's own choices: <user>/settings.ini, option.NAME=VALUE (StartActivity.java, port/p5/options_menu.cpp)
static std::map<std::string, std::string> chosen() {
    std::map<std::string, std::string> out;
    const char* user = std::getenv("FFCC_USER_DIR");
    FILE* f = user ? std::fopen((std::string(user) + "/settings.ini").c_str(), "r") : nullptr;   // io: a few lines
    char line[1024];
    while (f && std::fgets(line, sizeof line, f)) {
        line[std::strcspn(line, "\r\n")] = 0;
        char* eq = std::strchr(line, '=');
        if (!eq || std::strncmp(line, "option.", 7)) continue;
        *eq = 0;
        out[line + 7] = eq + 1;
    }
    if (f) std::fclose(f);
    return out;
}

// A game the launcher didn't start (dev.env): a player's own options, else the registry's or a phone's; dev.env's stay.
void defaults() {
    const auto own = chosen();
    for (const auto& o : ffcc::options::registry()) {
        if (std::getenv(o.env.c_str()) || !o.play_if.empty()) continue;
        const std::string phone = ffcc::phone::default_of(o.name);
        std::string v = phone.empty() ? o.play : phone;
        if (const auto it = own.find(o.name); it != own.end() && std::find(o.values.begin(), o.values.end(), it->second) != o.values.end()) v = it->second;
        setenv(o.env.c_str(), v.c_str(), 1);
    }
}

const char* library() {
    static Dl_info me{};
    if (!me.dli_fname) dladdr(reinterpret_cast<const void*>(&library), &me);
    return me.dli_fname ? me.dli_fname : "";
}

}  // namespace ffcc::droid

// TouchControls.java's state (tools/android/native/app_main.cpp passes it on), on the screen's thread
extern "C" __attribute__((visibility("default"))) void ffcc_android_touch(int shown, int buttons, int x, int y) {
    ffcc::droid::s_tapped |= static_cast<uint32_t>(buttons);
    ffcc::droid::s_touch = static_cast<uint64_t>(shown != 0) << 48 | static_cast<uint64_t>(buttons & 0xFFFF) << 32 |
                           static_cast<uint64_t>(static_cast<uint16_t>(x)) << 16 | static_cast<uint16_t>(y);
}
extern "C" __attribute__((visibility("default"))) void ffcc_android_away(int out) { ffcc::droid::s_out = out != 0; }
extern "C" __attribute__((visibility("default"))) void ffcc_android_saw(const char* what) { ffcc::played::input("%s", what); }
#endif
