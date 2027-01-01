// port/hud/warmup.cpp: the shader warm-up's progress indicator (see warmup.h). Own code on
// Aurora's ImGui (the background draw list, as port/hud/radar.cpp).
#include "warmup.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <aurora/imgui.h>
#include <aurora/present_readback.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../options.h"
#include "../phone.h"
#include "../status.h"

namespace ffcc::hud::warmup {
namespace {

enum class State { Idle, Holding, Ended };

State g_state = State::Idle;
uint32_t g_total = 0, g_left = 0;
long long g_ms = 0;
long long g_frames = 0;   // presents the panel was drawn into
AuroraImGuiInitCallback g_prev = nullptr;
ImFont* g_font = nullptr;
float g_font_px = 0.0f;

// FFCC_WARMUP_SHOT
std::string g_shot;
long long g_shot_ms = 2000;
float g_shot_frac = 0.4f;
enum class Shot { None, HoldArmed, HoldDone, AfterArmed, AfterDone };
Shot g_shot_state = Shot::None;
bool g_shot_pending = false;
std::string g_shot_which;
std::string g_shot_meta;
long long g_shots = 0;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

void init_imgui(const AuroraWindowSize* size) {
    if (g_prev) g_prev(size);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // nothing of ImGui's in the user dir
    io.LogFilename = nullptr;
    // the default font first, so it stays every other overlay's (Fonts[0], ImGui::GetFont())
    if (io.Fonts->Fonts.empty()) io.Fonts->AddFontDefault();
#if defined(__ANDROID__)
    const std::string path = "/system/fonts/Roboto-Regular.ttf";
#else
    char dir[MAX_PATH] = {};
    const UINT n = GetWindowsDirectoryA(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    const std::string path = std::string(dir) + "\\Fonts\\segoeui.ttf";
#endif
    const DWORD at = GetFileAttributesA(path.c_str());
    if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY)) return;
    const float h = size && size->native_fb_height ? float(size->native_fb_height) : 720.0f;
    g_font_px = std::clamp(std::round(30.0f * h / 1080.0f * ffcc::phone::kLarger), 16.0f, 96.0f);
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    g_font = io.Fonts->AddFontFromFileTTF(path.c_str(), g_font_px, &cfg);
}

void write_file(const std::string& path, const void* data, size_t n) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(data, 1, n, f);
        std::fclose(f);
    }
}

// Requests a present readback of the next present (Aurora patch 0011) for shot `which`.
bool request_shot(const char* which) {
    if (g_shot_pending || !aurora_present_readback_request()) return false;
    g_shot_pending = true;
    g_shot_which = which;
    g_shot_meta = "\"done\": " + std::to_string(g_total - std::min(g_left, g_total)) + ", \"total\": " +
                  std::to_string(g_total) + ", \"ms\": " + std::to_string(g_ms);
    return true;
}

std::string with_commas(uint32_t v) {
    std::string s = std::to_string(v);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
    return s;
}

}  // namespace

void configure(AuroraConfig& config) {
    ffcc::status::set("pipeline_hold_indicator_frames", 0LL);
    if (const char* p = env("FFCC_WARMUP_SHOT")) {
        g_shot = p;
        if (const char* m = env("FFCC_WARMUP_SHOT_MS")) g_shot_ms = std::atoll(m);
        if (const char* m = env("FFCC_WARMUP_SHOT_AT")) g_shot_frac = std::strtof(m, nullptr);
    }
    const char* headless = env("FFCC_HEADLESS");
    if ((headless && !std::strcmp(headless, "1")) || !ffcc::options::on("pipeline_warmup")) return;
    g_prev = config.imGuiInitCallback;
    config.imGuiInitCallback = &init_imgui;
}

void begin(uint32_t total) {
    g_state = State::Holding;
    g_total = g_left = total;
    g_ms = 0;
}

void progress(uint32_t left, long long ms) {
    g_left = left;
    g_ms = ms;
}

void end() {
    if (g_state == State::Holding) g_state = State::Ended;
}

void compose() {
    if (g_state == State::Ended && !g_shot.empty() && g_shot_state == Shot::HoldDone) {
        if (request_shot("after")) g_shot_state = Shot::AfterArmed;   // the first present after the hold
        return;
    }
    if (g_state != State::Holding || g_ms < 250) return;   // a warm start drains in < 1 s: no flash
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;   // no ImGui frame (no present target)
    const AuroraWindowSize ws = aurora_get_window_size();
    const float W = float(ws.native_fb_width), H = float(ws.native_fb_height);
    if (W <= 0 || H <= 0) return;
    const float s = std::max(0.5f, std::min(H / 1080.0f, W / 1920.0f * 1.25f)) * ffcc::phone::kLarger;
    ImFont* font = g_font ? g_font : ImGui::GetFont();
    if (!font) return;
    const float fs = 30.0f * s, fs2 = 24.0f * s;
    const float pw = std::round(std::min(W * 0.8f, 720.0f * s)), ph = std::round(170.0f * s);
    const ImVec2 p0(std::round((W - pw) * 0.5f), std::round((H - ph) * 0.5f)), p1(p0.x + pw, p0.y + ph);
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    list->AddRectFilled(p0, p1, IM_COL32(8, 16, 40, 235), 10.0f * s);
    list->AddRect(p0, p1, IM_COL32(160, 190, 240, 200), 10.0f * s, 0, std::max(1.0f, 1.5f * s));
    const float pad = std::round(32.0f * s);
    // the title
    const char* title = "Preparing shaders (first start only)";
    const ImVec2 ts = font->CalcTextSizeA(fs, 1e9f, 0.0f, title);
    list->AddText(font, fs, ImVec2(std::round(p0.x + (pw - ts.x) * 0.5f), p0.y + std::round(24.0f * s)),
                  IM_COL32(235, 240, 255, 255), title);
    // the bar
    const uint32_t done = g_total - std::min(g_left, g_total);
    const float frac = g_total ? float(done) / float(g_total) : 1.0f;
    const ImVec2 b0(p0.x + pad, p0.y + std::round(78.0f * s)), b1(p1.x - pad, b0.y + std::round(20.0f * s));
    list->AddRectFilled(b0, b1, IM_COL32(30, 44, 80, 255), 4.0f * s);
    if (frac > 0.0f)
        list->AddRectFilled(b0, ImVec2(b0.x + std::round((b1.x - b0.x) * frac), b1.y), IM_COL32(120, 190, 255, 255), 4.0f * s);
    list->AddRect(b0, b1, IM_COL32(160, 190, 240, 220), 4.0f * s, 0, std::max(1.0f, s));
    // "N of M" left, the seconds right
    const std::string count = with_commas(done) + " of " + with_commas(g_total);
    char secs[48];
    std::snprintf(secs, sizeof secs, "%lld s", g_ms / 1000);
    const float ty = b1.y + std::round(14.0f * s);
    list->AddText(font, fs2, ImVec2(b0.x, ty), IM_COL32(210, 222, 245, 255), count.c_str());
    const ImVec2 ss = font->CalcTextSizeA(fs2, 1e9f, 0.0f, secs);
    list->AddText(font, fs2, ImVec2(b1.x - ss.x, ty), IM_COL32(170, 185, 215, 255), secs);
    ++g_frames;
    if (!g_shot.empty() && g_shot_state == Shot::None && g_ms >= g_shot_ms && frac >= g_shot_frac && request_shot("hold"))
        g_shot_state = Shot::HoldArmed;
}

void after_present() {
    if (!g_shot_pending) return;
    uint32_t w = 0, h = 0;
    const int r = aurora_present_readback_get(nullptr, 0, &w, &h);
    if (r == 0) return;   // in flight
    if (r == 2) {
        std::vector<uint8_t> px(size_t(w) * h * 4);
        if (aurora_present_readback_get(px.data(), px.size(), &w, &h) == 1) {
            write_file(g_shot + "." + g_shot_which + ".rgba", px.data(), px.size());
            const std::string meta = "{\"width\": " + std::to_string(w) + ", \"height\": " + std::to_string(h) + ", " +
                                     g_shot_meta + "}\n";
            write_file(g_shot + "." + g_shot_which + ".json", meta.data(), meta.size());
            ++g_shots;
        }
    }
    g_shot_pending = false;
    if (g_shot_state == Shot::HoldArmed) g_shot_state = Shot::HoldDone;
    else if (g_shot_state == Shot::AfterArmed) g_shot_state = Shot::AfterDone;
}

ImFont* font() { return g_font; }

void finish() {
    ffcc::status::set("pipeline_hold_indicator_frames", g_frames);
    if (g_font) ffcc::status::set("pipeline_hold_font_px", static_cast<long long>(g_font_px));
    if (!g_shot.empty()) ffcc::status::set("pipeline_hold_shots", g_shots);
}

}  // namespace ffcc::hud::warmup
