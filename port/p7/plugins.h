// port/p7/plugins.h: the native mod API's loader (the API: port/mods/ffcc_mod.h; the guide:
// docs/MODDING.md).
//
// Off unless mods are on (FFCC_MODS) and a mod's mod.toml names a plugin (`plugin = "x.dll"`, a file at
// the mod's own root). port/p7/mods.cpp loads each mod's plugin in the load order, right after that mod's
// loose files, and calls its ffcc_mod_init; what the plugins register is wired here:
//   - sim callbacks: through the step hooks (port/p6/sim.h set_step_hooks), run on the sim driver inside
//     every port_sim_step (before the game runs, after it parks), replayed fields included;
//   - present callbacks: present(), called where main.cpp composes the overlays (never in a quiet
//     replayed field: main.cpp skips the present there);
//   - builtins: port_mod_builtin, called by the CFlat interpreter for the reserved system indices
//     (game/src/cflat_runtime.cpp, TARGET_PC);
//   - files: handed back to mods.cpp, overlaid with the mod's loose files (the digest covers them);
//   - state: the section table (port/p6/state.h add_section), one section "mod:<mod>.<name>" each.
// Plugins need the sim step (FFCC_SIM_STEP=0 refuses them). A run with plugins is refused in a comparison
// run unless FFCC_MODS_COMPARE=1 (main.cpp, as mods with files).
//
// Status (only with a plugin): mods_plugins ("a,b": load order), mods_plugin_api (the port's version),
// mods_plugins_digest (FNV-1a 64 over each plugin's mod name, NUL, its DLL's bytes; for the seal),
// mods_builtins (indices registered, "-16384,-16385"), mods_sections ("mod:a.state,..."),
// mods_plugin_files, mods_cb_pre / mods_cb_post / mods_cb_present / mods_builtin_calls (calls made),
// mods_draws (draw_rect / draw_text calls drawn), mods_present_skipped (presents without an ImGui frame),
// mods_builtin_unbound (calls of a reserved index no plugin registered: the script gets 0; also without
// a plugin),
// mods_plugin_errors (registrations refused), and each plugin's own mod_<name>_<key> (set_status).
#pragma once

#include <aurora/aurora.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ffcc::plugins {

// Before aurora_initialize: with mods on (FFCC_MODS a directory), ImGui headless too (a plugin's present
// callbacks draw with it; the plugins themselves load later, after the disc opens).
void configure(AuroraConfig& config);

struct File {                     // a file a plugin registered
    std::string disc;             // "/dvd/cft/x.cft" as given (a leading '/' added)
    std::vector<uint8_t> data;    // add_file's bytes, or empty with `host`
    std::filesystem::path host;   // add_file_from's file
    bool from_host = false;
};

// Load `plugin` (a file at the mod's root) of mod `name` (its folder `root`) and run its init; the files
// it registered are appended to `files`. "" when loaded, else why (the run exits 7).
std::string load(const std::string& name, const std::filesystem::path& root, const std::string& plugin,
                 std::vector<File>& files);
// After every mod: the hooks and sections wired, the status set. "" or why not.
std::string start();
int count();                      // plugins loaded
void present(uint32_t field);     // main.cpp, at each present's overlay composition
void finish();                    // the counters into the status

// The game's side (port/p7/plugins_game.cpp, compiled with the game's flags, ffcc.exe only): a party
// member's field, read (set == nullptr) or written. 0 = done, else FFCC_MOD_E_ABSENT.
using PlayerFn = int (*)(int player, unsigned what, int32_t* get, const int32_t* set);
void set_player_source(PlayerFn fn);

}  // namespace ffcc::plugins

// The CFlat interpreter's call for a reserved system index (game/src/cflat_runtime.cpp): the bound
// builtin's value in *value (0 when none is bound); 1 when a plugin handled it.
extern "C" int port_mod_builtin(int index, const int* args, int argc, int* value);
