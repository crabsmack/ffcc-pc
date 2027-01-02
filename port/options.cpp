// port/options.cpp: see options.h. kOptions below is the registry: one row per option, read by the
// exe and, as text, by tools/port/options.py (play.py's defaults without running the exe), so keep
// each row on one line in this exact shape. Adding an option is one row here plus the code that
// reads ffcc::options::get("name"); tools/phases/p5.py's OPTIONS lists the values its criteria run.
// The launcher's Options page lists every row that has a desc (its needs and desc columns).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "options.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "phone.h"
#include "status.h"

namespace {
struct Option {
    const char* name;
    const char* group;    // picture | controls | hud | textures
    const char* cls;      // presentation | controls | information
    const char* values;   // "|"-separated; the first is off (what a run gets when nothing names it)
    const char* play;     // play's default (tools/port/play.py)
    const char* play_if;  // play's default applies only when this path exists under play's user dir ("" always)
    const char* env;      // the one env var that sets it
    bool path;            // a directory path is a value too (it must exist)
    const char* needs;    // the scripts mod (its folder name) a value other than off needs: the launcher offers those
                          // values only where it finds the mod ("" or left out: none)
    const char* desc;     // one line for players: the launcher's Options page (none: not offered to players, whatever their settings.ini says)
    const char* experimental;   // "|"-separated values that are experimental (release 1): the
                                // launcher tags them "Experimental"; never play's default ("" or left out: none)
};

// clang-format off
constexpr Option kOptions[] = {
    // name            group       class           values    play   play_if            env                  path   needs   desc   experimental
    {"texture_pack", "textures", "presentation", "off|on", "on", "textures/GCCE01", "FFCC_TEXTURE_PACK", true, "", "Loads a texture pack made for Dolphin: on is the one in user/textures/GCCE01, and other packs go in folders beside it"},   // T2-T4: on = <user>/textures/GCCE01
    {"texture_dump", "textures", "presentation", "off|on", "off", "", "FFCC_TEXTURE_DUMP", false, "", "Writes every texture the game draws to user/texture_dumps once (for making a texture pack)"},                // T1, T3: <user>/texture_dumps/
    {"widescreen", "picture", "presentation", "off|16:9|21:9|auto", "auto", "", "FFCC_WIDESCREEN", false, "", "A wider picture than the GameCube's 4:3: 16:9, 21:9, or auto (the window's shape)"},      // E1, E2 (port/p5/picture.cpp)
    {"draw_distance", "picture", "presentation", "off|far", "far", "", "FFCC_DRAW_DISTANCE", false, "", "far draws scenery and characters farther away than the GameCube did"},             // E3 (port/p5/poses.cpp)
    {"frame_rate", "picture", "presentation", "off|60|120|auto|display", "auto", "", "FFCC_FRAME_RATE", false, "", "Smoother motion than the game's 30 frames a second, with about 33 ms more input delay. auto: your display's rate, up to 120; 60, 120: fixed (120 suits G-Sync and FreeSync); display: its full rate", "display"},             // E7 (port/p5/frame_rate.cpp "the rate rule"; auto 2-4 slots as the display holds, display uncapped; off in play: +33 ms latency)
    {"direct_commands", "controls", "controls", "off|on", "off", "", "FFCC_DIRECT_COMMANDS", false, "", ""},   // no desc: the Controls page's command buttons do this, with any button. C1: port/runtime/cmd_request.h
    {"overlay_scale", "controls", "presentation", "auto|0.75|1.5|2", "auto", "", "FFCC_OVERLAY_SCALE", false, "", "How big the maps, GBA screens and radar are. auto follows the picture's size; the others make them smaller or larger than that"},       // C2: port/gba/panes.h overlay_scale()
    {"gba_maps", "hud", "presentation", "each|shared", "shared", "", "FFCC_GBA_MAPS", false, "", "Several players on one PC. shared: one map for everyone, with what each player's GBA shows; each: every player's own GBA screen"},   // port/gba/panes.h
    {"gba_online", "hud", "presentation", "own|shared|all", "own", "", "FFCC_GBA_ONLINE", false, "", "Online. own: only your GBA screen; shared: one map for everyone, with what each player's GBA shows; all: every player's GBA screen"},   // port/gba/panes.h
    {"gba_screens", "hud", "presentation", "corner|full|panels", "panels", "", "FFCC_GBA_SCREENS", false, "", "Multiplayer: how a player's own GBA screen is shown over the game. panels: only its map and windows, the game visible around them; full: the whole screen; corner: the whole screen in the window's corner, over the hearts"},   // port/gba/panes.h
    {"gba_stats", "hud", "presentation", "shown|hidden", "hidden", "", "FFCC_GBA_STATS", false, "", "Multiplayer, with GBA screens on panels: the status panel (STR, DEF, MAG, memories) beside the map and menus. hidden: only on the Equip screen"},   // port/gba/panes.cpp
    {"gba_bonus", "hud", "presentation", "below|map|hearts", "hearts", "", "FFCC_GBA_BONUS", false, "", "Multiplayer, with GBA screens on panels: where each player's bonus condition is written. hearts: by their hearts, online the other players' too; map: on their own map; below: under it, on a see-through dark strip"},   // port/gba/panes.cpp
    {"gba_map_label", "hud", "presentation", "off|on", "on", "", "FFCC_GBA_MAP_LABEL", false, "", "Multiplayer, in a dungeon: names what your GBA's map shows (map, monsters, treasure or enemy info), which is different for each player"},   // port/gba/panels.cpp
    {"gba_bonus_font", "hud", "presentation", "gba|thin|bold", "bold", "", "FFCC_GBA_BONUS_FONT", false, "", "The lettering of the bonus conditions by the players' hearts. bold, thin: the game's own; gba: the GBA's, with one shared map only"},   // port/gba/panes.cpp
    {"gba_own_place", "hud", "presentation", "bottom|top|side", "bottom", "", "FFCC_GBA_OWN_PLACE", false, "", "Online, with only your GBA screen: where it is. bottom, top: in the middle; side: by your hearts"},   // port/gba/panes.cpp
    {"gba_map_place", "hud", "presentation", "top|bottom", "bottom", "", "FFCC_GBA_MAP_PLACE", false, "", "Where the shared map is: the middle of the bottom or of the top"},   // port/hud/mphud.cpp
    {"gba_menu_close", "hud", "presentation", "stay|map", "map", "", "FFCC_GBA_MENU_CLOSE", false, "", "Multiplayer. map: the menu button opens your GBA's menu straight away, and closing it shows the map again; stay: as in the original, your GBA stays on the section you closed, and B there opens the menu"},   // port/runtime/cmd_request.h port_gba_map_back
    {"party_start", "controls", "presentation", "press|hold", "hold", "", "FFCC_PARTY_START", false, "", "Multiplayer, choosing characters. hold: while a player hasn't chosen, Start has to be held for a second to begin without them; press: one press begins, as in the original"},   // port/runtime/gba_pads.cpp hold_start
    {"button_prompts", "hud", "presentation", "gamecube|auto|xbox|playstation|switch|keyboard", "auto", "", "FFCC_BUTTON_PROMPTS", false, "", "The buttons the game's texts show. auto: your controller's, or your keyboard's while you use that; gamecube: the original's"},   // port/hud/buttons.h
    {"controls_layout", "controls", "presentation", "classic|enhanced", "classic", "", "FFCC_CONTROLS_LAYOUT", false, "", "classic: as on the GameCube; enhanced: a button for each of the first commands"},   // port/runtime/pad_defaults.h; on the launcher's Play and Controls pages
    {"tv_radar", "controls", "presentation", "off|faithful|all_in_one", "faithful", "", "FFCC_TV_RADAR", false, "", "Single player: the radar in the corner. original: what your GBA showed; all in one: every monster and chest"},  // C3: port/hud/radar.h (all_in_one: information, off)
    {"bonus_condition", "hud", "presentation", "hidden|shown", "shown", "", "FFCC_BONUS_CONDITION", false, "", "Single player: shows by your hearts what earns bonus points in this dungeon"},   // port/hud/radar.h
    {"volume", "sound", "presentation", "100..0", "100", "", "FFCC_VOLUME", false, "", "The volume of everything, from the title screen on. The game's own sound settings still apply"},   // port/audio/ai.cpp
    {"hud", "hud", "presentation", "off|native", "off", "", "FFCC_HUD", false, "", "Multiplayer: native draws each player's map, commands and status in the window instead of the GBA screens"},                                    // port/hud/mphud.h (off = the panes)
    {"menu_view", "hud", "presentation", "off|large|native", "native", "", "FFCC_MENU_VIEW", false, "", "Your menus online (items, shops, the smithy): native draws them over the whole window, large enlarges the GBA screen. Several players on one PC use their GBAs' own menus"},              // H2, H3: port/hud/menuview.h
    {"resolution", "picture", "presentation", "window|1x|2x|3x|4x", "window", "", "FFCC_RESOLUTION", false, "", "The resolution the game is drawn at. window: your window's; 1x to 4x: that many times the GameCube's 640x448"},   // the EFB at 640x448 x N (window: follows the window)
    {"msaa", "picture", "presentation", "off|4x", "4x", "", "FFCC_MSAA", false, "", "Multisample anti-aliasing: smoother edges"},                               // Aurora's msaa (WebGPU: 1 or 4)
    {"pipeline_warmup", "picture", "presentation", "off|on", "on", "", "FFCC_PIPELINE_WARMUP", false, "", "Prepares the graphics before the game starts, so nothing stutters or pops in (the first start takes longer)"},         // play's starter seed + the boot held until the warm-up drains
    {"lighting", "picture", "presentation", "vertex|pixel", "vertex", "", "FFCC_LIGHTING", false, "", "per pixel: torches, lamps and spells light the scene more smoothly; original: as on the GameCube", "pixel"},    // per-pixel GX lighting (port/p5/lighting.h; vertex in play)
    {"shadow_resolution", "picture", "presentation", "game|auto|2x|4x|8x", "auto", "", "FFCC_SHADOW_RESOLUTION", false, "", "Sharper shadows. auto: in step with the picture's resolution; 2x to 8x: that many times the GameCube's; game: the GameCube's"},   // the game's GXCreateFrameBuffer passes at N times their size (port/p5/shadow.h, Aurora patch 0062)
    {"anisotropy", "picture", "presentation", "off|4x|16x", "16x", "", "FFCC_ANISOTROPY", false, "", "Anisotropic filtering: floors and paths seen at a glancing angle stay sharp"},              // E8: Aurora patch 0040, the linear-filtered textures
    {"resampler", "picture", "presentation", "bilinear|area", "area", "", "FFCC_RESAMPLER", false, "", "How a picture drawn larger than the window is shrunk to fit. smooth uses every pixel, for cleaner edges; simple only some"},           // E9: the EFB into the window; area only downscales (patch 0041)
    {"screenshot_key", "controls", "presentation", "off|F12|F11|F10|F9|PrintScreen", "F12", "", "FFCC_SCREENSHOT_KEY", false, "", "The key that saves a screenshot (a PNG in user/screenshots). F11 then no longer switches full screen"},  // E10: port/p5/screenshot.h, PNG to <user>/screenshots/
    {"hud_placement", "picture", "presentation", "edges|16:9", "16:9", "", "FFCC_HUD_PLACEMENT", false, "", "On screens wider than 16:9: where the hearts and the map go. edges: the screen's corners; 16:9: the corners of the middle 16:9"},       // E11: the corner blocks at the screen's edges or the centred 16:9's (port/p5/picture.cpp)
    {"movie_filter", "picture", "presentation", "game|smooth", "smooth", "", "FFCC_MOVIE_FILTER", false, "", "smooth scales the opening movie smoothly instead of in blocks"},      // E14: the opening movie's textures bilinear (port/p5/movie.h)
    {"photo_mode", "controls", "presentation", "off|F8|F7|F6|F5", "F8", "", "FFCC_PHOTO_MODE", false, "", "The key that pauses the game into photo mode: a free camera, the HUD hidden (not online)"},       // E16: the key that pauses into photo mode (port/p5/photo.h; F8 in play)
    {"options_menu", "controls", "presentation", "off|Escape|F1|F2|F3|F4", "Escape", "", "FFCC_OPTIONS_MENU", false, "", "The key that opens these options during the game; on a controller, hold the right stick's click"},   // port/p5/options_menu.h
    {"fast_forward", "controls", "presentation", "off|Tab|Backquote|F4|F3", "off", "", "FFCC_FAST_FORWARD", false, "", ""},   // not in release 1, so no desc. E17: hold the key to run the game unpaced (cutscenes, talk), muted, every frame still run; refused online (port/p5/ffwd.h)
    {"fast_forward_pad", "controls", "presentation", "off|rightstick|leftstick|back", "off", "", "FFCC_FAST_FORWARD_PAD", false, "", ""},   // not in release 1. E17: the controller's button held for the same (rightstick: a stick click, no GameCube button)
    {"fast_forward_speed", "controls", "presentation", "max|2|4|8", "max", "", "FFCC_FAST_FORWARD_SPEED", false, "", ""},   // not in release 1. E17: how fast while held: max = as fast as this PC runs the game, else N x real time
    {"max_players", "controls", "controls", "4|8", "4", "", "FFCC_MAX_PLAYERS", false, "players8", "8: up to eight play together, on one PC or online", "8"},                         // up to 8 players (port/p7/players.h: off by default)
    {"player_hp_scaling", "controls", "controls", "game|extended", "game", "", "FFCC_PLAYER_HP_SCALING", false, "", "With 5-8 players: extended keeps raising monster HP past the game's 4-player step", "extended"}, // extended = monster HP's step continued past 4 players (gameplay: off)
    {"party_circle", "controls", "controls", "game|scaled", "game", "", "FFCC_PARTY_CIRCLE", false, "", "With 5-8 players: scaled widens the chalice circle and the field camera", "scaled"},          // scaled = the chalice circle and the field camera x sqrt(N/4) for 5-8 players (gameplay: off)
    {"fxaa", "picture", "presentation", "off|on", "off", "", "FFCC_FXAA", false, "", "FXAA: smooths jagged edges of the finished picture, foliage included"},                                // port/p5/post.h (Aurora 0045; post effects off in play)
    {"sharpen", "picture", "presentation", "off|0.25|0.5|0.75|1", "off", "", "FFCC_SHARPEN", false, "", "Contrast-adaptive sharpening of the finished picture (higher is sharper)"},            // AMD CAS sharpness
    {"color_space", "picture", "presentation", "off|ntsc-m|ntsc-j|pal", "off", "", "FFCC_COLOR_SPACE", false, "", "The colours of a CRT television of that standard"},  // the source's primaries + CRT gamma 2.35 to sRGB
    {"gamma", "picture", "presentation", "off|0.8|0.9|1.1|1.2|1.3", "off", "", "FFCC_GAMMA", false, "", "Above 1 brightens the dark parts of the picture, below 1 darkens them"},           // c^(1/g)
    {"crt", "picture", "presentation", "off|scanlines|mask", "off", "", "FFCC_CRT", false, "", "A CRT look: scanlines, or scanlines with an aperture-grille mask"},                       // 224 scanlines (+ aperture mask)
    {"lens_flare", "picture", "presentation", "off|occluded", "occluded", "", "FFCC_LENS_FLARE", false, "", "The glare of the sun and lamps, hidden behind walls and objects as on the GameCube"},        // port/p5/flare.h (Aurora 0046): flares hidden by what is in front, as on the console
    {"npc_talk", "controls", "controls", "off|concurrent", "off", "", "FFCC_NPC_TALK", false, "npc_talk", "concurrent: several players can talk to the same merchant, smith or simple town NPC at once", "concurrent"},  // concurrent = the npc_talk script mod (tools/p7/npc_talk.py) loaded: merchants, smiths and simple NPCs talk to several players at once (gameplay: off)
    {"mes_windows", "hud", "presentation", "all|own", "all", "", "FFCC_MES_WINDOWS", false, "", "Online: all shows every player's message windows; own shows yours larger and the others' as small boxes"},                // all by default: own = online, this peer's player's message window whole, the others' as small indicators (draw only; off line every window)
    {"split_camera", "picture", "presentation", "off|on", "off", "", "FFCC_SPLIT_CAMERA", false, "", "Online, in towns: your picture follows your own character", "on"},              // variant A: in towns each peer's picture follows its own player (port/p5/camera.h)
    {"town_split", "controls", "controls", "off|on", "off", "", "FFCC_TOWN_SPLIT", false, "", "Multiplayer: players may walk apart in towns", "on"},              // variant B: players walk apart in towns, sealed (gameplay: off)
    {"mog_multiplayer", "controls", "controls", "off|on", "off", "", "FFCC_MOG", false, "mog", "Mog joins a multiplayer party of 2-4: he carries the chalice on request and casts spells", "on"},                     // Mog in multiplayer (port/p7/mog.h; the script mod tools/p7/mog_s2.py; gameplay: off)
    {"mog_path", "controls", "presentation", "game|remembered", "game", "", "FFCC_MOG_PATH", false, "", "Single player: when Mog falls far behind he walks the way you went, instead of straight at you into walls", "remembered"},   // port/p7/mog_game.h PortMogPath. class presentation: single player only, so online peers needn't share it
    {"mog_spell_counters", "controls", "controls", "leader|all", "leader", "", "FFCC_MOG_COUNTERS", false, "", "Mog's spells charge from the hits his leader takes, or from every player's (more spells)", "all"},   // Mog's spell counters from the leader's hits (single player's rate) or every player's
    {"gba_fast_boot", "controls", "controls", "off|on", "on", "", "FFCC_GBA_FAST_BOOT", false, "", "Multiplayer: the GBAs load their program as soon as the title is up instead of after the console's 15 s transfer (off: the console's wait and the GBA's start-up logo)", ""},   // port/sdk/gba.cpp hle_boot; controls class, so sealed online; never in comparison mode or the real boot
};

// What players see in place of the name: the launcher's pages and the menu during the game.
struct Label {
    const char *name, *label;
};
constexpr Label kLabels[] = {
    {"texture_pack", "Texture pack"}, {"texture_dump", "Texture dump"}, {"widescreen", "Widescreen"}, {"draw_distance", "Draw distance"},
    {"frame_rate", "Frame rate"}, {"overlay_scale", "Overlay scale"}, {"gba_maps", "GBA maps"}, {"gba_online", "GBA online"},
    {"gba_screens", "GBA screens"}, {"gba_stats", "GBA stats"}, {"gba_bonus", "GBA bonus"}, {"gba_bonus_font", "GBA bonus font"}, {"gba_map_label", "GBA map name"},
    {"gba_own_place", "GBA own place"}, {"gba_map_place", "GBA map place"}, {"gba_menu_close", "GBA menu close"}, {"party_start", "Start without everyone"},
    {"button_prompts", "Button prompts"}, {"controls_layout", "Controller layout"}, {"tv_radar", "TV radar"},
    {"bonus_condition", "Bonus condition"}, {"volume", "Volume"}, {"hud", "HUD"}, {"menu_view", "Menu view"}, {"resolution", "Resolution"},
    {"msaa", "MSAA"}, {"pipeline_warmup", "Graphics warm-up"}, {"lighting", "Lighting"}, {"shadow_resolution", "Shadow resolution"},
    {"anisotropy", "Anisotropy"}, {"resampler", "Resampler"}, {"screenshot_key", "Screenshot"}, {"hud_placement", "HUD placement"},
    {"movie_filter", "Movie filter"}, {"photo_mode", "Photo mode"}, {"options_menu", "Options menu"}, {"max_players", "Max players"},
    {"player_hp_scaling", "Player HP scaling"}, {"party_circle", "Party circle"}, {"fxaa", "FXAA"}, {"sharpen", "Sharpen"},
    {"color_space", "Color space"}, {"gamma", "Gamma"}, {"crt", "CRT"}, {"lens_flare", "Lens flare"}, {"npc_talk", "NPC talk"},
    {"mes_windows", "Message windows"}, {"split_camera", "Split camera"}, {"town_split", "Town split"},
    {"mog_multiplayer", "Mog in multiplayer"}, {"mog_path", "Mog path"}, {"mog_spell_counters", "Mog spell counters"},
    {"gba_fast_boot", "GBA fast boot"},
};
// clang-format on

constexpr const char* label_of(std::string_view name) {
    for (const Label& l : kLabels)
        if (name == l.name) return l.label;
    return nullptr;
}
constexpr bool all_labelled() {   // every option players are offered
    for (const Option& o : kOptions)
        if (o.desc && *o.desc && !label_of(o.name)) return false;
    return true;
}
static_assert(all_labelled(), "an option with a description needs its name in kLabels");

std::vector<std::string> split(const char* s) {   // "a|b|c"; a part "100..0" is every number from the first to the last
    std::vector<std::string> out;
    std::string cur;
    for (const char* p = s;; ++p) {
        if (*p == '|' || *p == 0) {
            int from = 0, to = 0;
            if (std::sscanf(cur.c_str(), "%d..%d", &from, &to) == 2)
                for (int step = to < from ? -1 : 1; from != to; from += step) out.push_back(std::to_string(from));
            out.push_back(cur.find("..") == std::string::npos ? cur : std::to_string(to));
            cur.clear();
            if (!*p) break;
        } else {
            cur += *p;
        }
    }
    return out;
}

std::map<std::string, std::string>& values() {
    static auto* v = new std::map<std::string, std::string>;   // never destroyed (exit paths read it)
    return *v;
}

const Option* find(const char* name) {
    for (const auto& o : kOptions)
        if (!std::strcmp(o.name, name)) return &o;
    return nullptr;
}

bool is_dir(const std::string& p) {
    const DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

void json_str(std::string& out, const char* s) {
    out += '"';
    for (const char* p = s; *p; ++p) {
        if (*p == '"' || *p == '\\') out += '\\';
        out += *p;
    }
    out += '"';
}
}  // namespace

namespace ffcc::options {

std::vector<Info> registry() {
    std::vector<Info> out;
    for (const auto& o : kOptions) {
        Info i;
        i.name = o.name, i.group = o.group, i.cls = o.cls, i.values = split(o.values), i.play = o.play;
        i.play_if = o.play_if, i.env = o.env, i.path = o.path;
        const char* label = label_of(o.name);
        i.label = label ? label : o.name;
        i.needs = o.needs ? o.needs : "", i.desc = o.desc ? o.desc : "";
        if (i.name == "frame_rate" && ffcc::phone::on())   // measured: 120 came out at 80 a second, unevenly
            i.desc = "Smoother motion than the game's 30 frames a second, with about 33 ms more input delay. auto is 60. 120 may look uneven";
        if (o.experimental && *o.experimental) i.experimental = split(o.experimental);
        out.push_back(std::move(i));
    }
    return out;
}

const char* label(const std::string& name) {
    const char* l = label_of(name);
    return l ? l : "";
}

std::string value_text(const std::string& name, std::string value) {
    static constexpr const char* kSaid[][3] = {   // settings.ini, --option and online play keep the registry's words
        {"lens_flare", "occluded", "on"}, {"resampler", "area", "smooth"}, {"resampler", "bilinear", "simple"},
        {"lighting", "vertex", "original"}, {"lighting", "pixel", "per pixel"}, {"tv_radar", "faithful", "original"},
        {"mog_spell_counters", "leader", "one player's hits"}, {"mog_spell_counters", "all", "everyone's hits"},
    };
    for (const auto& s : kSaid)
        if (name == s[0] && value == s[1]) return s[2];
    for (char& c : value)
        if (c == '_') c = ' ';
    return value;
}

std::string apply_args(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--option")) continue;
        if (i + 1 >= argc) return "--option needs NAME=VALUE";
        const std::string kv = argv[++i];
        const size_t eq = kv.find('=');
        const Option* o = eq == std::string::npos ? nullptr : find(kv.substr(0, eq).c_str());
        if (eq == std::string::npos || eq == 0 || eq + 1 == kv.size()) return "--option " + kv + ": want NAME=VALUE";
        if (!o) return "--option " + kv + ": no option " + kv.substr(0, eq) + " (ffcc.exe --options lists them)";
#ifdef _WIN32
        _putenv_s(o->env, kv.c_str() + eq + 1);   // init() checks the value
#else
        setenv(o->env, kv.c_str() + eq + 1, 1);
#endif
    }
    return "";
}

std::string init() {
    std::string why;
    for (const auto& o : kOptions) {
        const auto vals = split(o.values);
        const char* e = std::getenv(o.env);
        std::string v = e && *e ? e : vals[0];
        bool ok = false;
        for (const auto& x : vals) ok = ok || x == v;
        if (!ok && o.path && is_dir(v)) ok = true;
        if (!ok && why.empty())
            why = std::string(o.env) + "=" + v + ": not a value of option " + o.name + " (" + o.values +
                  (o.path ? " or an existing directory)" : ")");
        if (!ok) v = vals[0];   // reported off; the run fails before the game starts
        values()[o.name] = v;
        ffcc::status::put("options", o.name, v.c_str());
    }
    return why;
}

const std::string& get(const char* name) {
    static const std::string off = "off";
    const auto it = values().find(name);
    if (it != values().end()) return it->second;
    const Option* o = find(name);
    static std::map<std::string, std::string> offs;
    if (!o) return off;
    return offs.emplace(name, split(o->values)[0]).first->second;
}

void set_live(const char* name, const std::string& value) {
    if (!find(name)) return;
    values()[name] = value;
    ffcc::status::put("options_live", name, value.c_str());
}

bool on(const char* name) {
    const Option* o = find(name);
    return o && get(name) != split(o->values)[0];
}

std::vector<std::string> values_of(const char* name) {
    const Option* o = find(name);
    return o ? split(o->values) : std::vector<std::string>{};
}

std::string class_image(const char* cls) {
    std::string out;
    for (const auto& o : kOptions)
        if (!std::strcmp(o.cls, cls)) out += std::string(out.empty() ? "" : ",") + o.name + "=" + get(o.name);
    return out;
}

std::vector<std::string> shared_texts(const std::string& image) {
    struct Words {
        const char *name, *value, *text;
    };
    // gba_fast_boot is left out: it only shortens the GBAs' start, and it is on by default, so it would be the one line
    // in every session. An option without words here is shown as its label and value.
    static const Words words[] = {
        {"direct_commands", "on", "one-button commands"},
        {"max_players", "8", "up to 8 players"},
        {"player_hp_scaling", "extended", "tougher monsters with 5-8 players"},
        {"party_circle", "scaled", "a wider chalice circle with 5-8 players"},
        {"npc_talk", "concurrent", "several players can talk to a merchant at once"},
        {"town_split", "on", "players can walk apart in towns"},
        {"mog_multiplayer", "on", "Mog in the party"},
        {"mog_spell_counters", "all", "Mog's spells charge from every player's hits"},
        {"gba_fast_boot", "on", ""},
    };
    std::vector<std::string> out;
    const std::string img = "," + image + ",";
    for (const auto& o : kOptions) {
        if (std::strcmp(o.cls, "controls")) continue;
        const std::string key = std::string(",") + o.name + "=";
        const size_t at = img.find(key);
        if (at == std::string::npos) continue;
        const size_t from = at + key.size();
        const std::string v = img.substr(from, img.find(',', from) - from);
        if (v == split(o.values)[0]) continue;
        const char* label = label_of(o.name);
        std::string text = std::string(label ? label : o.name) + ": " + value_text(o.name, v);
        for (const Words& w : words)
            if (!std::strcmp(w.name, o.name) && v == w.value) text = w.text;
        if (!text.empty()) out.push_back(text);
    }
    return out;
}

void print_registry() {
    std::string out = "{\"options\": {";
    bool first = true;
    for (const auto& o : kOptions) {
        out += first ? "\n " : ",\n ";
        first = false;
        json_str(out, o.name);
        out += ": {\"group\": ";
        json_str(out, o.group);
        out += ", \"class\": ";
        json_str(out, o.cls);
        out += ", \"values\": [";
        const auto vals = split(o.values);
        for (size_t i = 0; i < vals.size(); ++i) {
            if (i) out += ", ";
            json_str(out, vals[i].c_str());
        }
        out += "], \"off\": ";
        json_str(out, vals[0].c_str());
        out += ", \"play_default\": ";
        json_str(out, o.play);
        out += ", \"play_if\": ";
        json_str(out, o.play_if);
        out += ", \"env\": ";
        json_str(out, o.env);
        out += o.path ? ", \"path\": true" : ", \"path\": false";
        out += ", \"needs\": ";
        json_str(out, o.needs ? o.needs : "");
        out += ", \"desc\": ";
        json_str(out, o.desc ? o.desc : "");
        out += ", \"experimental\": [";
        if (o.experimental && *o.experimental) {
            const auto ex = split(o.experimental);
            for (size_t i = 0; i < ex.size(); ++i) {
                if (i) out += ", ";
                json_str(out, ex[i].c_str());
            }
        }
        out += "]}";
    }
    out += "\n}}\n";
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
}

}  // namespace ffcc::options
