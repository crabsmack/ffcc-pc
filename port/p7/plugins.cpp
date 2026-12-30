// port/p7/plugins.cpp: the native mod API's loader and hooks (port/p7/plugins.h).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef __linux__
#include <dlfcn.h>
#endif

#include "plugins.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "../mods/ffcc_mod.h"
#include "../p6/sim.h"
#include "../p6/state.h"
#include "../status.h"

namespace fs = std::filesystem;

struct FfccMod {
    std::string name;
    fs::path root;
    HMODULE dll = nullptr;
    std::vector<ffcc::plugins::File>* files = nullptr;   // the load's output while its init runs
};

namespace ffcc::plugins {
namespace {

enum class Ctx { None, Init, Sim, Present };

struct Cb {
    FfccMod* mod;
    void* fn;
    void* user;
};
struct Builtin {
    FfccMod* mod = nullptr;
    FfccBuiltinFn fn = nullptr;
    void* user = nullptr;
};
// Everything the loader changes after init lives on the heap (the pointer below is constant from the
// start), so none of it is in the statics sections: the call counters are observers, not game state.
struct State {
    Ctx ctx = Ctx::None;
    FfccMod* init_mod = nullptr;
    std::vector<std::unique_ptr<FfccMod>> mods;
    std::vector<Cb> pre, post, present;
    Builtin builtins[FFCC_MOD_BUILTIN_COUNT];
    std::vector<std::string> sections, builtin_names;
    unsigned long long digest = 1469598103934665603ULL;
    long long n_pre = 0, n_post = 0, n_present = 0, n_builtin = 0, n_unbound = 0, n_errors = 0, n_files = 0, n_draws = 0;
    PlayerFn player = nullptr;
};
State& S() {
    static State* s = new State();
    return *s;
}

void fnv(unsigned long long& h, const void* p, size_t n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ULL;
}

int refuse(FfccMod* mod, const char* what, int code) {
    ++S().n_errors;
    std::fprintf(stderr, "[mod %s] %s refused (%d)\n", mod ? mod->name.c_str() : "?", what, code);
    ffcc::status::count("mods_plugin_errors", what);
    return code;
}

bool in_init(FfccMod* mod) { return S().ctx == Ctx::Init && mod && mod == S().init_mod; }

std::string disc_path(const char* p) {
    std::string s = p ? p : "";
    for (char& c : s)
        if (c == '\\') c = '/';
    if (!s.empty() && s.front() != '/') s.insert(s.begin(), '/');
    return s;
}

// ---- the API ---------------------------------------------------------------------------------------
int api_on_frame(FfccMod* mod, uint32_t phase, FfccFrameFn fn, void* user) {
    if (!in_init(mod)) return refuse(mod, "on_frame", FFCC_MOD_E_CONTEXT);
    if (!fn || phase > FFCC_FRAME_POST) return refuse(mod, "on_frame", FFCC_MOD_E_ARG);
    (phase == FFCC_FRAME_PRE ? S().pre : S().post).push_back(Cb{mod, reinterpret_cast<void*>(fn), user});
    return FFCC_MOD_OK;
}
int api_on_present(FfccMod* mod, FfccPresentFn fn, void* user) {
    if (!in_init(mod)) return refuse(mod, "on_present", FFCC_MOD_E_CONTEXT);
    if (!fn) return refuse(mod, "on_present", FFCC_MOD_E_ARG);
    S().present.push_back(Cb{mod, reinterpret_cast<void*>(fn), user});
    return FFCC_MOD_OK;
}
int api_add_builtin(FfccMod* mod, int32_t index, FfccBuiltinFn fn, void* user) {
    if (!in_init(mod)) return refuse(mod, "add_builtin", FFCC_MOD_E_CONTEXT);
    const int32_t k = FFCC_MOD_BUILTIN_BASE - index;
    if (!fn || k < 0 || k >= FFCC_MOD_BUILTIN_COUNT) return refuse(mod, "add_builtin", FFCC_MOD_E_ARG);
    Builtin& b = S().builtins[k];
    if (b.fn) return refuse(mod, "add_builtin", FFCC_MOD_E_TAKEN);
    b = Builtin{mod, fn, user};
    S().builtin_names.push_back(std::to_string(index));
    return FFCC_MOD_OK;
}
int api_add_file(FfccMod* mod, const char* path, const void* data, uint32_t size) {
    if (!in_init(mod)) return refuse(mod, "add_file", FFCC_MOD_E_CONTEXT);
    const std::string d = disc_path(path);
    if (d.size() < 2 || (size && !data)) return refuse(mod, "add_file", FFCC_MOD_E_ARG);
    File f;
    f.disc = d;
    f.data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    mod->files->push_back(std::move(f));
    ++S().n_files;
    return FFCC_MOD_OK;
}
int api_add_file_from(FfccMod* mod, const char* path, const char* in_mod) {
    if (!in_init(mod)) return refuse(mod, "add_file_from", FFCC_MOD_E_CONTEXT);
    const std::string d = disc_path(path);
    if (d.size() < 2 || !in_mod || !*in_mod) return refuse(mod, "add_file_from", FFCC_MOD_E_ARG);
    const fs::path rel = fs::path(in_mod).lexically_normal();
    std::error_code ec;
    if (rel.is_absolute() || rel.empty() || *rel.begin() == ".." || !fs::is_regular_file(mod->root / rel, ec))
        return refuse(mod, "add_file_from", FFCC_MOD_E_ARG);
    File f;
    f.disc = d;
    f.host = mod->root / rel;
    f.from_host = true;
    mod->files->push_back(std::move(f));
    ++S().n_files;
    return FFCC_MOD_OK;
}
int api_add_state(FfccMod* mod, const char* name, void* data, uint32_t size) {
    if (!in_init(mod)) return refuse(mod, "add_state", FFCC_MOD_E_CONTEXT);
    if (!name || !*name || !data || !size) return refuse(mod, "add_state", FFCC_MOD_E_ARG);
    for (const char* p = name; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_'))
            return refuse(mod, "add_state", FFCC_MOD_E_ARG);
    const std::string sec = "mod:" + mod->name + "." + name;
    for (auto& s : S().sections)
        if (s == sec) return refuse(mod, "add_state", FFCC_MOD_E_TAKEN);
    if (!ffcc::state::add_section(sec.c_str(), data, size)) return refuse(mod, "add_state", FFCC_MOD_E_CONTEXT);
    S().sections.push_back(sec);
    return FFCC_MOD_OK;
}
void api_log(FfccMod* mod, const char* text) {
    std::fprintf(stderr, "[mod %s] %s\n", mod ? mod->name.c_str() : "?", text ? text : "");
}
void api_set_status(FfccMod* mod, const char* key, int64_t value) {
    if (!mod || !key) return;
    ffcc::status::set(("mod_" + mod->name + "_" + key).c_str(), static_cast<long long>(value));
}
int api_player_get(int32_t player, uint32_t what, int32_t* out) {
    if (S().ctx != Ctx::Sim) return FFCC_MOD_E_CONTEXT;
    if (!out || player < 0 || player > 3 || what > FFCC_PLAYER_GIL) return FFCC_MOD_E_ARG;
    return S().player ? S().player(player, what, out, nullptr) : FFCC_MOD_E_ABSENT;
}
int api_player_set(int32_t player, uint32_t what, int32_t value) {
    if (S().ctx != Ctx::Sim) return FFCC_MOD_E_CONTEXT;
    if (player < 0 || player > 3 || what > FFCC_PLAYER_GIL) return FFCC_MOD_E_ARG;
    return S().player ? S().player(player, what, nullptr, &value) : FFCC_MOD_E_ABSENT;
}
void* api_gc_ptr(uint32_t addr, uint32_t size) {
    if (S().ctx != Ctx::Sim) return nullptr;
    const uint64_t lo = 0x80000000ull, hi = 0x81800000ull;   // MEM1, mapped at its GameCube address
    if (addr < lo || uint64_t(addr) + size > hi) return nullptr;
    return reinterpret_cast<void*>(uintptr_t(addr));
}
ImU32 col(uint32_t rgba) { return IM_COL32(rgba >> 24, (rgba >> 16) & 0xFF, (rgba >> 8) & 0xFF, rgba & 0xFF); }
void api_draw_rect(float x, float y, float w, float h, uint32_t rgba) {
    if (S().ctx != Ctx::Present) return;
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), col(rgba));
    ++S().n_draws;
}
void api_draw_text(float x, float y, uint32_t rgba, const char* text) {
    if (S().ctx != Ctx::Present || !text) return;
    ImGui::GetBackgroundDrawList()->AddText(ImVec2(x, y), col(rgba), text);
    ++S().n_draws;
}

const FfccModApi kApi = {
    FFCC_MOD_API_VERSION, sizeof(FfccModApi), &api_on_frame, &api_on_present, &api_add_builtin, &api_add_file,
    &api_add_file_from, &api_add_state, &api_log, &api_set_status, &api_player_get, &api_player_set,
    &api_gc_ptr, &api_draw_rect, &api_draw_text,
};

// ---- the hooks -------------------------------------------------------------------------------------
void run_frame(const std::vector<Cb>& cbs, uint32_t field, uint32_t phase, long long& n) {
    const FfccFrame f{field, phase};
    S().ctx = Ctx::Sim;
    for (const Cb& c : cbs) reinterpret_cast<FfccFrameFn>(c.fn)(c.user, &f);
    S().ctx = Ctx::None;
    ++n;
}
void step_pre(uint32_t field) { run_frame(S().pre, field, FFCC_FRAME_PRE, S().n_pre); }
void step_post(uint32_t field) { run_frame(S().post, field, FFCC_FRAME_POST, S().n_post); }

void init_imgui(const AuroraWindowSize*) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // nothing of ImGui's in the user dir
    io.LogFilename = nullptr;
}

}  // namespace

void configure(AuroraConfig& config) {
    const char* dir = std::getenv("FFCC_MODS");
    std::error_code ec;
    if (!dir || !*dir || !fs::is_directory(dir, ec)) return;
    if (!config.imGuiInitCallback) config.imGuiInitCallback = &init_imgui;
}

std::string load(const std::string& name, const fs::path& root, const std::string& plugin, std::vector<File>& files) {
    const fs::path rel = fs::path(plugin).lexically_normal();
    std::error_code ec;
    if (rel.is_absolute() || rel.has_parent_path() || !fs::is_regular_file(root / rel, ec))
        return "plugin not found (a file at the mod's own root): " + name + "/" + plugin;
    const fs::path dll = root / rel;
    auto mod = std::make_unique<FfccMod>();
    mod->name = name;
    mod->root = root;
#ifdef __linux__
    // Linux: a plugin is a shared object (.so), loaded with its own symbols kept local
    mod->dll = dlopen(dll.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!mod->dll) return "plugin " + name + "/" + plugin + " not loadable (" + dlerror() + ")";
    auto ver = reinterpret_cast<FfccModVersionFn>(dlsym(mod->dll, "ffcc_mod_api_version"));
    auto init = reinterpret_cast<FfccModInitFn>(dlsym(mod->dll, "ffcc_mod_init"));
#else
    mod->dll = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod->dll) return "plugin " + name + "/" + plugin + " not loadable (error " + std::to_string(GetLastError()) + ")";
    auto ver = reinterpret_cast<FfccModVersionFn>(reinterpret_cast<void*>(GetProcAddress(mod->dll, "ffcc_mod_api_version")));
    auto init = reinterpret_cast<FfccModInitFn>(reinterpret_cast<void*>(GetProcAddress(mod->dll, "ffcc_mod_init")));
#endif
    if (!ver || !init) return "plugin " + name + "/" + plugin + " exports no ffcc_mod_api_version / ffcc_mod_init";
    if (ver() != FFCC_MOD_API_VERSION)
        return "plugin " + name + " built for API version " + std::to_string(ver()) + ", the port has " +
               std::to_string(FFCC_MOD_API_VERSION);
    {   // the seal's digest: the mod's name and its DLL's bytes
        fnv(S().digest, name.c_str(), name.size() + 1);
        std::ifstream in(dll, std::ios::binary);
        std::vector<char> buf(1 << 16);
        while (in) {
            in.read(buf.data(), std::streamsize(buf.size()));
            fnv(S().digest, buf.data(), size_t(in.gcount()));
        }
    }
    mod->files = &files;
    S().ctx = Ctx::Init;
    S().init_mod = mod.get();
    const int rc = init(&kApi, mod.get());
    S().ctx = Ctx::None;
    S().init_mod = nullptr;
    mod->files = nullptr;
    if (rc != 0) return "plugin " + name + " init failed (" + std::to_string(rc) + ")";
    S().mods.push_back(std::move(mod));
    return "";
}

std::string start() {
    State& s = S();
    if (s.mods.empty()) return "";
    if (!ffcc::sim::on()) return "plugins need the sim step (FFCC_SIM_STEP=0)";
    ffcc::sim::set_step_hooks(s.pre.empty() ? nullptr : &step_pre, s.post.empty() ? nullptr : &step_post);
    std::string names, sections, builtins;
    for (auto& m : s.mods) names += (names.empty() ? "" : ",") + m->name;
    for (auto& x : s.sections) sections += (sections.empty() ? "" : ",") + x;
    for (auto& x : s.builtin_names) builtins += (builtins.empty() ? "" : ",") + x;
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", s.digest);
    ffcc::status::set("mods_plugins", names.c_str());
    ffcc::status::set("mods_plugin_api", static_cast<long long>(FFCC_MOD_API_VERSION));
    ffcc::status::set("mods_plugins_digest", hex);
    ffcc::status::set("mods_builtins", builtins.c_str());
    ffcc::status::set("mods_sections", sections.c_str());
    ffcc::status::set("mods_plugin_files", s.n_files);
    return "";
}

int count() { return int(S().mods.size()); }

void present(uint32_t field) {
    State& s = S();
    if (s.present.empty()) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) {
        ffcc::status::count("mods_present_skipped", ctx ? "no_frame" : "no_context");
        return;
    }
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const FfccPresent p{field, size.x, size.y};
    s.ctx = Ctx::Present;
    for (const Cb& c : s.present) reinterpret_cast<FfccPresentFn>(c.fn)(c.user, &p);
    s.ctx = Ctx::None;
    ++s.n_present;
}

void finish() {
    State& s = S();
    if (s.n_unbound) ffcc::status::set("mods_builtin_unbound", s.n_unbound);   // a script calls one, no plugin
    if (s.mods.empty()) return;
    ffcc::status::set("mods_cb_pre", s.n_pre);
    ffcc::status::set("mods_cb_post", s.n_post);
    ffcc::status::set("mods_cb_present", s.n_present);
    ffcc::status::set("mods_draws", s.n_draws);   // draw_rect + draw_text calls drawn
    ffcc::status::set("mods_builtin_calls", s.n_builtin);
    ffcc::status::set("mods_builtin_unbound", s.n_unbound);
}

void set_player_source(PlayerFn fn) { S().player = fn; }

}  // namespace ffcc::plugins

extern "C" int port_mod_builtin(int index, const int* args, int argc, int* value) {
    using namespace ffcc::plugins;
    *value = 0;
    const int k = FFCC_MOD_BUILTIN_BASE - index;
    auto& s = S();
    if (k < 0 || k >= FFCC_MOD_BUILTIN_COUNT || !s.builtins[k].fn) {
        ++s.n_unbound;
        return 0;
    }
    const auto saved = s.ctx;
    s.ctx = Ctx::Sim;
    *value = s.builtins[k].fn(s.builtins[k].user, reinterpret_cast<const int32_t*>(args), argc);
    s.ctx = saved;
    ++s.n_builtin;
    return 1;
}
