// port/options.h: the port's options, one registry compiled into the exe (port/options.cpp's
// kOptions; "The options framework").
//
// Each option has a name, a group (picture, controls, hud, textures), a class (presentation,
// controls, information), its values (the first is off), play's default (tools/port/play.py applies
// it; never a comparison run) and the one env var that sets it. An option whose env var is not set
// is off: nothing is on in a run unless the run names it (tools/port/run.py --option NAME=VALUE sets
// the env var). init() reads every option once, before Aurora starts, and reports each as it runs in
// the status's "options" map ({name: value}, every option); a value that is not one of the option's
// (or a path, where the option takes one) is an error: status option_error, exit 6.
// `ffcc.exe --options` prints the registry as JSON and exits 0 (print_registry).
//
// Two more columns serve the launcher's Options page (port/online/launcher_ui.cpp),
// which is generated from this registry so a new row appears there without launcher code:
// `needs`, the scripts mod (a folder name) a value other than off needs ("" none), and `desc`, one
// line for players. Both may be left out of a row (nullptr: shown as none / no description). A last column,
// `experimental`, names the values the first release ships as experimental: the launcher
// tags them, `--options` lists them, and tools/port/release_scope_tests.py checks the features that must carry it.
// `ffcc.exe --option NAME=VALUE` (repeatable) sets the option's env var for this run (apply_args,
// before init); the launcher's plan passes the player's choices that way.
#pragma once

#include <string>
#include <vector>

namespace ffcc::options {
// One registry row as the launcher reads it.
struct Info {
    std::string name, group, cls;
    std::string label;                 // the name players see ("Draw distance"), in the launcher and in the menu during the game
    std::vector<std::string> values;   // off first
    std::string play, play_if, env, needs, desc;
    bool path = false;
    std::vector<std::string> experimental;   // the values the launcher tags "Experimental"
};
// True when `value` is one of the option's experimental values.
inline bool is_experimental(const Info& o, const std::string& value) {
    for (const auto& x : o.experimental)
        if (x == value) return true;
    return false;
}
std::vector<Info> registry();
const char* label(const std::string& name);   // Info::label by name; "" for one with none
// A value as players see it: "all in one", and plain words for some (port/options.cpp kSaid)
std::string value_text(const std::string& name, std::string value);
// `--option NAME=VALUE` on the command line: each sets NAME's env var (overriding the environment).
// "" when every one names a registered option, else why not (nothing more is set after a bad one).
std::string apply_args(int argc, char** argv);
// Reads every option's env var; "" when all are valid, else why not (the first bad one).
std::string init();
// The option's value as the run has it ("off" or the registry's off value when not set).
const std::string& get(const char* name);
// The menu during the game (port/p5/options_menu.h) changed it: what get() gives from now on. The code that keeps a
// copy of the value is told by the menu.
void set_live(const char* name, const std::string& value);
// True when the option's value is not its off value.
bool on(const char* name);
// The registry's values of the option, off first (empty for an unknown name).
std::vector<std::string> values_of(const char* name);
// Every option of class `cls` as the run has it, "name=value,..." in registry order (the
// netplay session seals the "controls" class; presentation stays free per peer).
std::string class_image(const char* cls);
// What an online host's gameplay options change for every player, in the players' words ("Mog in the party", ..),
// from a controls-class image ("name=value,..."): only values that differ from the original game's (each option's
// first), in registry order; empty when there are none. The launcher's host page and a joiner's game both show it.
std::vector<std::string> shared_texts(const std::string& image);
// The registry as JSON on stdout: {"options": {name: {"group", "class", "values", "off",
// "play_default", "play_if", "env", "path", "needs", "desc", "experimental"}}} (experimental: a list of values).
void print_registry();
}  // namespace ffcc::options
