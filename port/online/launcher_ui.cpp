// port/online/launcher_ui.cpp: the launcher's window (see launcher_ui.h). The Online page follows X-Men
// 2's platform/native/launcher.cpp (the author's other port, MIT): host with a code, join with a code, a
// status that marks what was measured.
#define _CRT_SECURE_NO_WARNINGS
#include "launcher_ui.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>
#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_sdlrenderer3.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/wait.h>
#endif

#include "../achievements/achievements.h"
#include "../achievements/http.h"
#include "../gba/pane_layout.h"   // the GBA's size
#include "../achievements/options.h"
#include "../compat/linux/android_app.h"
#include "../debug/played_log.h"   // os_name
#include "../options.h"
#include "../phone.h"
#include "../p6/savefile.h"
#include "../p6/saves.h"   // staying()
#include "../texture_packs.h"
#include "controls_page.h"
#include "pad_nav.h"
#include "gamelist.h"
#include "gbapreview.h"
#include "joincode.h"
#include "listing.h"
#include "logbundle.h"
#include "portrait.h"
#include "public_repo.h"
#include "room.h"
#include "saveimport.h"
#include "skin.h"
#include "updater.h"

namespace saveimport = ffcc::saveimport;
using ffcc::updater::release_newer, ffcc::updater::release_number;

namespace {

// ---- settings (<user>/online.ini) ---------------------------------------------------------------------
const bool kPhone = ffcc::phone::on();   // Android's app: its layout, and what can't apply there left out
const char* const kHere = kPhone ? "this phone" : "this PC";
std::string g_ini;
std::map<std::string, std::string> g_set;

std::string user_dir() {
    const char* u = getenv("FFCC_USER_DIR");
    return u && *u ? u : ".";
}

void ini_load() {
    g_ini = user_dir() + "/online.ini";
    // io: the launcher's own ini, a few lines: small reads are fine (tools/port/lowio_scan.py)
    FILE* f = fopen(g_ini.c_str(), "rb");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        const size_t eq = s.find('=');
        if (eq != std::string::npos && s[0] != '#') g_set[s.substr(0, eq)] = s.substr(eq + 1);
    }
    fclose(f);
}

std::string ini_get(const char* k, const char* def) {
    auto it = g_set.find(k);
    return it == g_set.end() ? def : it->second;
}

void ini_save() {
    FILE* f = fopen(g_ini.c_str(), "wb");
    if (!f) return;
    fprintf(f, "# the launcher's online settings, as last used (port/online/launcher_ui.h)\n");
    for (const auto& kv : g_set) fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    fclose(f);
}

// ---- the game's options ----------------------------------------------------------
// Every row of the registry (port/options.cpp, ffcc::options::registry()) with a description is a control on the
// Options page, generated here, so a new option appears without launcher code. One without isn't offered: it stays off. A player's choice that differs from the
// default is kept in <user>/settings.ini as `option.NAME=VALUE` (the default: play's, tools/port/play.py's
// rule: its play_if path must exist under the user dir), the mods folder as `mods=DIR`; every other line
// (the front door's `disc=`) is kept as it was. The plan passes each value other than off as
// `--option NAME=VALUE` (ffcc.exe's flag, the same env the command line's options set) and `--mods DIR`.
// Online the host's controls-class options (the session seals them) go to every guest in the
// room's GO; a guest's own picture, HUD and key options stay its own.
std::vector<ffcc::options::Info> g_reg;
std::map<std::string, std::string> g_choice;   // name -> the player's value (only where it differs from the default)
std::vector<std::string> g_settings_keep;      // settings.ini's other lines
std::string g_mods_dir;                         // "" = <user>/mods
char g_mods_buf[400] = "";
bool g_touch = true;                            // a phone: buttons on the screen while no controller is connected (settings.ini touch=)

std::string settings_path() { return user_dir() + "/settings.ini"; }

std::string native_path(std::string p) {
#ifdef _WIN32
    for (char& c : p)
        if (c == '/') c = '\\';
#endif
    return p;
}

bool is_dir(const std::string& p) {
    SDL_PathInfo info;
    return SDL_GetPathInfo(p.c_str(), &info) && info.type == SDL_PATHTYPE_DIRECTORY;
}

std::string exe_dir() {
    const char* b = SDL_GetBasePath();   // with its trailing separator
    std::string s = b ? b : "./";
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    return s;
}

const ffcc::options::Info* opt_find(const std::string& name) {
    for (const auto& o : g_reg)
        if (o.name == name) return &o;
    return nullptr;
}

std::string mods_dir() { return g_mods_dir.empty() ? user_dir() + "/mods" : g_mods_dir; }

void settings_load() {
    for (auto& o : ffcc::options::registry())
        if (!o.desc.empty() && !(kPhone && !ffcc::phone::offered(o.name))) g_reg.push_back(o);
    // io: the settings file, a few KB: small reads are fine (tools/port/lowio_scan.py)
    FILE* f = fopen(settings_path().c_str(), "rb");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (s.empty() || s.compare(0, 18, "; ffcc-pc settings") == 0) continue;
        if (s.compare(0, 7, "option.") == 0 && s.find('=') != std::string::npos) {
            const size_t eq = s.find('=');
            if (opt_find(s.substr(7, eq - 7))) g_choice[s.substr(7, eq - 7)] = s.substr(eq + 1);
        } else if (s.compare(0, 5, "mods=") == 0) {
            g_mods_dir = s.substr(5);
        } else if (kPhone && s.compare(0, 6, "touch=") == 0) {
            g_touch = s != "touch=off";
        } else {
            g_settings_keep.push_back(s);
        }
    }
    fclose(f);
    snprintf(g_mods_buf, sizeof g_mods_buf, "%s", g_mods_dir.c_str());
}

void write_text(const std::string& path, const std::string& text);

void settings_save() {
    std::string t = "; ffcc-pc settings: the disc (the front door's) and the launcher's options (the Options page)\n";
    for (const std::string& s : g_settings_keep) t += s + "\n";
    if (!g_mods_dir.empty()) t += "mods=" + g_mods_dir + "\n";
    if (!g_touch) t += "touch=off\n";
    for (const auto& o : g_reg)
        if (g_choice.count(o.name) && g_choice[o.name] != "?") t += "option." + o.name + "=" + g_choice[o.name] + "\n";
    write_text(settings_path(), t);
}

std::string opt_default(const ffcc::options::Info& o) {
    if (const std::string v = kPhone ? ffcc::phone::default_of(o.name) : ""; !v.empty()) return v;
    return o.play_if.empty() || is_dir(user_dir() + "/" + o.play_if) ? o.play : o.values[0];
}

bool valid_value(const ffcc::options::Info& o, const std::string& v) {
    if (std::find(o.values.begin(), o.values.end(), v) != o.values.end()) return true;
    return o.path && is_dir(v);
}

// the scripts mod an option's values other than off need: the package's built-in option mods
// (<exe dir>/option-mods/<mod>, port/p7/mods.cpp) or the mods folder in use
bool mod_found(const std::string& mod) {
    return mod.empty() || is_dir(exe_dir() + "/option-mods/" + mod) || is_dir(mods_dir() + "/" + mod);
}

bool usable(const ffcc::options::Info& o, const std::string& v) { return v == o.values[0] || mod_found(o.needs); }

std::string opt_value(const ffcc::options::Info& o) {
    auto it = g_choice.find(o.name);
    const std::string v = it != g_choice.end() && valid_value(o, it->second) ? it->second : opt_default(o);
    return usable(o, v) ? v : o.values[0];
}

void opt_set(const ffcc::options::Info& o, const std::string& v) {
    if (v == opt_default(o)) g_choice.erase(o.name);
    else g_choice[o.name] = v;
}

// the host's gameplay options for the room's GO: every controls-class option, "name=value,..."
std::string controls_image() {
    std::string s;
    for (const auto& o : g_reg)
        if (o.cls == "controls") s += (s.empty() ? "" : ",") + o.name + "=" + opt_value(o);
    return s.empty() ? "-" : s;
}

std::map<std::string, std::string> parse_image(const std::string& img) {
    std::map<std::string, std::string> m;
    size_t i = 0;
    while (img != "-" && i < img.size()) {
        size_t e = img.find(',', i);
        if (e == std::string::npos) e = img.size();
        const std::string kv = img.substr(i, e - i);
        const size_t eq = kv.find('=');
        if (eq != std::string::npos) m[kv.substr(0, eq)] = kv.substr(eq + 1);
        i = e + 1;
    }
    return m;
}

// The plan's option flags. `host` (a guest's): the host's gameplay options, which replace this player's for
// the controls class (an option the host's launcher didn't name is off). "" when they can start, else why not.
std::string plan_options(std::vector<std::string>& p, const std::map<std::string, std::string>* host) {
    for (const auto& o : g_reg) {
        std::string v = opt_value(o);
        if (host && o.cls == "controls") {
            auto it = host->find(o.name);
            v = it != host->end() ? it->second : o.values[0];
            if (!valid_value(o, v)) return "The host plays with " + o.label + ": " + ffcc::options::value_text(o.name, v) + ", which this game doesn't know.";
            if (!usable(o, v))
                return "The host plays with " + o.label + ": " + ffcc::options::value_text(o.name, v) + ", which needs the " + o.needs +
                       " scripts mod: this game has none (ask the host to turn it off on the Options page).";
        }
        if (v != o.values[0]) p.insert(p.end(), {"--option", o.name + "=" + v});
    }
    if (!g_mods_dir.empty()) p.insert(p.end(), {"--mods", g_mods_dir});
    if (kPhone) p.insert(p.end(), {"--option", "options_menu=Escape"});   // Android's Back opens it
    return "";
}

// a folder in the system's file manager (made first when it isn't there)
void open_folder(const std::string& dir) {
    SDL_CreateDirectory(dir.c_str());
    std::string url = "file:///";
    for (char c : dir) {
        if (c == '\\') c = '/';
        if (c == ' ') url += "%20";
        else if (c == '%') url += "%25";
        else if (c == '#') url += "%23";
        else if (!(url.size() == 8 && c == '/')) url += c;
    }
    if (!SDL_OpenURL(url.c_str())) fprintf(stderr, "[launcher] opening %s: %s\n", url.c_str(), SDL_GetError());
}

// ---- this PC's addresses ------------------------------------------------------------------------------
struct LocalAddr {
    std::string ip, what;
    uint32_t a;
};

bool virtual_adapter(const std::string& name) {   // Hyper-V / WSL, VirtualBox, VMware, Docker: unreachable
    static const char* const marks[] = {"vEthernet", "Hyper-V", "VirtualBox", "VMware", "docker", "virbr", "veth", "br-", "Loopback"};
    for (const char* m : marks)
        if (name.find(m) != std::string::npos) return true;
    return false;
}

std::vector<LocalAddr> local_addresses() {
    std::vector<LocalAddr> out;
    auto add = [&](uint32_t a, const std::string& name) {
        if ((a >> 24) == 127 || (a >> 16) == 0xA9FE) return;
        char ip[32];
        snprintf(ip, sizeof ip, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
        const JoinAddrKind k = joinaddr_kind(a);
        const std::string what = k == JA_VPN ? "a VPN such as Tailscale (" + name + ")"
                                 : k == JA_LAN ? "this network (" + name + ")"
                                               : "the internet (" + name + ")";
        out.push_back({ip, what, a});
    };
#ifdef _WIN32
    ULONG size = 16384;
    std::vector<uint8_t> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size) == ERROR_BUFFER_OVERFLOW)
        buf.resize(size);
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size) == NO_ERROR) {
        for (IP_ADAPTER_ADDRESSES* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            char name[256] = "", desc[256] = "";
            WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name, sizeof name, nullptr, nullptr);
            WideCharToMultiByte(CP_UTF8, 0, a->Description, -1, desc, sizeof desc, nullptr, nullptr);
            if (virtual_adapter(name) || virtual_adapter(desc)) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
                const uint8_t* b = (const uint8_t*)&((sockaddr_in*)u->Address.lpSockaddr)->sin_addr;
                add((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3], name);
            }
        }
    }
#else
    struct ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs* i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK) ||
                virtual_adapter(i->ifa_name))
                continue;
            add(ntohl(((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr), i->ifa_name);
        }
        freeifaddrs(ifs);
    }
#endif
    return out;
}

// ---- state --------------------------------------------------------------------------------------------
enum Tab { TAB_PLAY, TAB_ONLINE, TAB_OPTIONS, TAB_GBA, TAB_CONTROLS, TAB_ACHIEVEMENTS, TAB_COUNT };
enum Press { PRESS_NONE, PRESS_PLAY, PRESS_HOST, PRESS_JOIN, PRESS_START, PRESS_CANCEL, PRESS_QUIT, PRESS_DISC,
             PRESS_RA_SIGNIN, PRESS_RA_SIGNOUT, PRESS_REPORT, PRESS_LIST, PRESS_LIST_JOIN, PRESS_UPDATE, PRESS_UPDATE_CANCEL, PRESS_UPDATE_NOW };

// The Achievements page's sign-in: on a thread of its own (a request to RetroAchievements),
// its answer taken on the UI thread; the password lives only in the page's field and this request
struct RaSignIn {
    std::atomic<bool> done{false};
    bool ok = false;
    AchSignIn out;
    std::thread t;
};

// The Play page's "Import a save..." (saveimport.h). The picker is SDL3's (the system's own dialog; on Linux the XDG
// portal or zenity), which may answer on another thread: its answer waits here under the lock until the next frame.
// On the heap: a picker still open when the window closes answers into it later (it is then never freed).
struct Pick {
    std::mutex m;
    bool open = false;
    std::string path;    // the file chosen ("" none yet)
    std::string error;   // the picker failed (none on this system): the window offers a typed path instead
    std::string where;   // the folder it starts in (Dolphin's GC folder when there is one)
    SDL_DialogFileFilter filters[2] = {{"GameCube saves and memory cards (*.gci, *.raw)", "gci;raw"}, {"All files", "*"}};
};

struct Import {
    Pick* pick = new Pick;
    std::string state;     // "" | "done" | "same" | "ask" (replace yours?) | "kept" | "refused" | "failed"
    std::string why;       // refused / failed: the reason, one sentence
    std::string source, kind, backup, message;
    saveimport::Save pending;   // "ask": the save waiting for the player's answer
    std::string mine;           // "ask": the save in use, described
    bool typed = false;         // the picker failed: a field for the file's path
    char typed_path[512] = "";
    bool refresh = true;        // the save in use: read again (after an import)
    int cur = 0;                // the save in use: 0 none, 1 a USA save, -1 a file the game can't use
    std::string cur_line;
    // the migration: the separate online card of earlier versions (<user>/MemoryCardA.USA.raw), never changed by
    // the default: 0 none (or no USA save on it), 1 it holds a save other than the one in use, 2 the same save
    int legacy = 0;
    std::string legacy_line;
};

// The characters of a save, for "Bring my own character": read again when the file changes
struct Characters {
    struct One {
        bool there = false;
        int face = -1;           // its portrait (portrait.h)
        std::string name, why;   // why: it can't visit ("" = it can)
    };
    struct File {
        bool used = false;
        std::string town, identity;   // identity: the save's own id as JOIN's visitor word has it (room.h)
        int free_places = 0;
        uint64_t saved = 0;               // when, by the game's clock
        std::vector<int> faces;           // the portraits, the likeliest to be played first: its last party, then the others
        One first;                        // ... that likeliest one
        One member[ffcc::savefile::kMembers];
    };
    std::string path;
    SDL_Time modified = -1;
    double next = 0;       // when to look at the file again
    std::string why;       // no characters to bring: the reason
    File file[ffcc::savefile::kSaves];
    int newest = -1;
    ffcc::saves::Staying staying;   // a long visit going on
};

struct State {
    int tab = TAB_ONLINE, want_tab = -1;
    int mode = 1;   // online: 0 host, 1 join; every start opens on Join
    int players = 2;
    // rollback is the only mode players see: no lockstep choice; a
    // host's sessions are rollback (delay mode stays a test tool: the game's --lockstep, never offered here)
    int delay = -1;    // -1 auto
    char port[8] = "7000", code[200] = "", reply[200] = "";
    bool router = true;
    RoomHost* room = nullptr;
    RoomJoin* join = nullptr;
    double full_since = 0;
    std::string error;
    Press press = PRESS_NONE;
    std::vector<LocalAddr> addrs;
    std::string result;               // "start" | "quit" | "disc" (Change...: the front door asks again) | "update" (it swaps the files) | ""
    std::vector<std::string> plan;    // the game's flags
    int local_players = 1;            // on this PC (the Play page), as chosen: local_players() has the limit
    bool local_picked = false;        // ... by the player; until then as many as controllers are connected
    int pads = 0;                     // the controllers connected
    // a newer release on GitHub (news_*): asked for on a thread of its own, at every start and each hour after
    struct News {
        std::mutex m;
        bool done = false;
        std::string version;          // "" no answer
    };
    std::shared_ptr<News> news;
    Uint64 news_at = 0;               // SDL_GetTicks() when it was asked for
    bool news_on = true;              // the player's choice, kept (online.ini)
    std::string latest;               // the newest release known, "1.4"
    std::string friends;              // a newer one a host was on: this version couldn't join it
    std::shared_ptr<ffcc::updater::Job> update, update_was;   // the update being made ready (updater.h), and one cancelled
    bool update_held = false;         // it is ready and a lobby is open: the button asks for the restart
    ffcc::updater::Status update_st;  // as last seen (the button, the JSON report)
    std::string update_page;          // the download page opened, or its address in a test
    // the online saves (host: 0 its own save, 1 shared village) and the file of the host's save visitors join
    int saves = 0, visit_into = 0;
    // a guest's: plays in the host's save, or brings a character of its own (whether a guest does is its own choice: the
    // host's room turns the visit on when one asks)
    bool bring = false;
    bool bring_auto = true;   // not chosen yet: a character of its own when there is one to bring
    int visit_file = 0, visit_member = 0;   // visit_file: 0 the newest, 1-4
    Characters chars;
    // an advanced option: the host plays online from a
    // separate online card (--online-card, MemoryCardA.USA.raw) instead of its save; off by default (online.ini)
    bool online_card = false;
    char village[40] = "new", visit_save[400] = "";
    // the open list (gamelist.h): a host's post, a guest's view of it. relays empty: neither is offered
    std::vector<std::string> relays;
    bool list_show = true;                  // the host's choice, kept (online.ini)
    char list_name[27] = "";                // the lobby's name; empty: the village's,
    std::string village_name;               // the town of the save file played, as the room opened
    char list_pass[33] = "", guest_pass[33] = "";   // the host's for this opening, a guest's for the game it picked: neither is kept
    std::string list_locked;                // the picked game waits for its password: its id
    ffcc::gamelist::Game list_picked;       // ... as the list had it (the JSON report)
    bool list_focus = false;                // ... and the page puts the cursor there
    SDL_Texture* faces = nullptr;           // the characters' portraits, from the disc image (portrait.h)
    SDL_Renderer* ren = nullptr;
    bool gba_real = false;                  // the GBA page's preview as last drawn: the game's own picture (gbapreview.h), or the page's drawing
    float gba_rect[4] = {};                 // ... and where
    int gba_tab = -1;                       // the test script's: 0 one PC, 1 online
    std::shared_ptr<ffcc::gamelist::Host> post;
    std::shared_ptr<ffcc::gamelist::List> list;
    ffcc::gamelist::HostStatus post_st;     // as last seen (the page, the JSON report)
    std::vector<ffcc::gamelist::Game> games;
    std::string list_pick, list_host;       // the game to join: its id, its name
    bool list_joined = false;               // the room being joined came from the list: the reply code goes there too
    struct Knock {                          // the host's side: who tried to join and couldn't (told until somebody gets in)
        std::string text;
        double blocked = 0;                 // when a player who couldn't reach this PC sent their reply code
        size_t in = 0;
        int wrong = 0, version = 0;
    } knock;
    double list_at = -1e9;
    double list_seen = -1e9;                // when a page last showed it
    float players_right = 0, players_clear = 0;   // the Players row's right edge; a phone's: how far Start is from it
    int list_rows = 0, scrollbars = 0;      // lobbies wholly in sight and scrollbars, as last drawn (the JSON report)
    std::vector<std::string> shown;   // the Options page's options as it last drew them (the JSON report: the check)
    std::vector<std::string> tagged;  // ... and those it drew an "Experimental" tag under (the check)
    std::string host_options;         // a guest's: the host's gameplay options from GO
    std::string shared_shown;         // a host's: the settings its page last listed for every player
    bool open_advanced = false;       // the test script's: unfold Advanced
    std::string open_section;         // and this part of the Options page
    float scroll_to = -1;             // the test script's `scroll Y` (the page's scroll, for pictures)
    Import imp;                       // the Play page's "Import a save..."
    SDL_Window* win = nullptr;        // the picker's parent
    // the Achievements page: the name and password fields, a sign-in running, what it said
    char ra_user[80] = "", ra_pass[128] = "";
    std::unique_ptr<RaSignIn> ra;
    std::string ra_msg;
    int ra_ok = -1;   // the last sign-in: -1 none, 0 refused, 1 signed in
    // "Report a problem" (port/online/logbundle.h): the last zip made, the new issue's address, whether a browser took it
    ffcc::logbundle::Result bundle;
    bool bundle_made = false;
    std::string issue_url;
    bool issue_opened = false;
    int report_scroll = 0;            // frames left to scroll to what the button did
};

const ImVec4 C_TITLE = ffcc::skin::kTitle, C_OK = ffcc::skin::kOk, C_WARN = ffcc::skin::kWarn, C_BAD = ffcc::skin::kBad, C_DIM = ffcc::skin::kDim,
             C_YOU = ffcc::skin::kYou;
float g_s = 1;
float px(float v) { return v * g_s; }

// a character's portrait (portrait.h), then the same line goes on; nothing without a disc image
void face_draw(const State& S, ImDrawList* dl, int face, ImVec2 at, float side, float lean = 0);
bool face_image(const State& S, int face, float side, float up = 0) {   // up: a hop, over its place
    if (!S.faces || face < 0 || face > ffcc::portrait::kUnknown) return false;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    face_draw(S, ImGui::GetWindowDrawList(), face, ImVec2(at.x, at.y - up), side);
    ImGui::Dummy(ImVec2(side, side));
    ImGui::SameLine(0, px(4));
    return true;
}

// a place without a portrait: a ring; brighter and with a question mark for a player who has picked no character yet
void slot_ring(ImDrawList* dl, ImVec2 at, float side, bool taken) {
    const ImVec2 c(at.x + side / 2, at.y + side / 2);
    const float alpha = ImGui::GetStyle().Alpha, r = side * 0.38f;
    const auto grey = [&](float a) { return ImGui::GetColorU32(ImVec4(0.42f, 0.30f, 0.12f, a)); };   // GetColorU32 applies the style's alpha
    dl->AddCircleFilled(c, r, grey(taken ? 0.22f : 0.08f), 40);
    dl->AddCircle(c, r, grey(taken ? 0.85f : 0.38f), 40, std::max(1.f, side * 0.045f));
    if (!taken) return;
    const float high = roundf(side * 0.36f);
    if (ffcc::gbapreview::font_has("?")) {
        const float w = ffcc::gbapreview::font_width("?", high);
        ffcc::gbapreview::font_text(dl, "?", ImVec2(c.x - w / 2, c.y - high / 2), high, ffcc::skin::kInkRgba, false, alpha);
    } else {
        const ImVec2 s = ImGui::CalcTextSize("?");
        dl->AddText(ImVec2(c.x - s.x / 2, c.y - s.y / 2), ImGui::GetColorU32(ImGuiCol_Text), "?");
    }
}

// ... drawn at a place, over what is there
// lean: turned by so many radians about the middle of its foot
void face_draw(const State& S, ImDrawList* dl, int face, ImVec2 at, float side, float lean) {
    namespace pt = ffcc::portrait;
    if (!S.faces || face < 0 || face > pt::kUnknown) return;
    if (face == pt::kUnknown) return slot_ring(dl, at, side, true);
    const float u = 1.f / pt::kAcross, v = 1.f / pt::kDown;
    const ImVec2 uv(float(face % pt::kAcross) * u, float(face / pt::kAcross) * v);
    if (lean == 0) {
        dl->AddImage((ImTextureID)(intptr_t)S.faces, at, ImVec2(at.x + side, at.y + side), uv, ImVec2(uv.x + u, uv.y + v),
                     ImGui::GetColorU32(ImVec4(1, 1, 1, 1)));
        return;
    }
    const float c = cosf(lean), s = sinf(lean);
    const auto turned = [&](float x, float y) {   // from the foot's middle
        return ImVec2(at.x + side / 2 + x * c - y * s, at.y + side + x * s + y * c);
    };
    dl->AddImageQuad((ImTextureID)(intptr_t)S.faces, turned(-side / 2, -side), turned(side / 2, -side), turned(side / 2, 0), turned(-side / 2, 0), uv,
                     ImVec2(uv.x + u, uv.y), ImVec2(uv.x + u, uv.y + v), ImVec2(uv.x, uv.y + v), ImGui::GetColorU32(ImVec4(1, 1, 1, 1)));
}

// A lobby's portraits move a little. Waiting: now and then a hop goes along them, one after the other. Playing: they sway from
// side to side as if walking. at: the player's place in the row; row: the lobby's, so that not all move together.
struct Motion {
    float up = 0, lean = 0;
};
double g_motion_clock = -1;   // the test script's `clock SECONDS`, for pictures of a moment
Motion lobby_motion(bool playing, int row, int at) {
    const float t = (float)fmod(g_motion_clock >= 0 ? g_motion_clock : ImGui::GetTime(), 3600.0), pi = 3.14159265f;
    Motion m;
    if (playing) {
        const float step = t * 2 * pi * 0.8f + (float)row * 1.3f + (float)at * 1.9f;
        m.lean = sinf(step) * 0.10f;
        m.up = fabsf(cosf(step)) * px(1.5f);
        return m;
    }
    const float round = fmodf(t + (float)row * 1.7f, 5.0f) - (float)at * 0.14f;   // a hop of 0.32 s every 5 s
    if (round > 0 && round < 0.32f) m.up = sinf(round / 0.32f * pi) * px(5);
    return m;
}

// One of a room's players, the same on the host's page and a guest's: green for who is in, brighter for this PC's player, a
// ring for a free place; its character's name ("Player N" until it has picked one) and its ping to the host once measured
struct Player {
    bool in = false, me = false, host = false, visiting = false;
    int face = -1, ping = -1;
    std::string name;
};
void player_line(const State& S, int p, const Player& who) {
    const float side = S.faces ? px(40) : ImGui::GetTextLineHeight(), top = ImGui::GetCursorPosY(), left = ImGui::GetCursorPosX();
    const float middle = top + (side - ImGui::GetTextLineHeight()) / 2, text = left + (S.faces ? px(52) : 0);
    if (S.faces) {
        const ImVec2 to = ImGui::GetCursorScreenPos();
        if (who.in) face_draw(S, ImGui::GetWindowDrawList(), who.face < 0 ? ffcc::portrait::kUnknown : who.face, ImVec2(to.x, to.y - lobby_motion(false, 0, p).up), side);
        else slot_ring(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), side, false);
    }
    const auto at = [&](float x) { ImGui::SetCursorPos(ImVec2(x, middle)); };
    at(text);
    if (!who.in) ImGui::TextColored(C_DIM, "Open");
    else {
        const ImVec4 c = who.me ? C_YOU : C_OK;
        ffcc::gbapreview::text(c, who.name.empty() ? ("Player " + std::to_string(p + 1)).c_str() : who.name.c_str());
        std::string t = who.me ? "you" : "";
        if (who.host || who.visiting || t.empty()) t += (t.empty() ? "" : ", ") + std::string(who.host ? "the host" : who.visiting ? "visiting" : "joined");
        at(text + px(130));
        ImGui::TextColored(c, "%s", t.c_str());
        if (who.ping >= 0) {
            at(text + px(260));
            ImGui::TextColored(who.ping < 80 ? c : who.ping < 160 ? C_WARN : C_BAD, "%d ms", who.ping);
        }
    }
    ImGui::SetCursorPosY(top + side + ImGui::GetStyle().ItemSpacing.y / 2);
    ImGui::Dummy(ImVec2(0, 0));
}

// a join code, large enough to read out: the launcher's third font (at its own size, not a small one scaled up)
void code_text(const std::string& code) {   // the next item goes beside it, centred on it
    const auto& fonts = ImGui::GetIO().Fonts->Fonts;
    const bool big = fonts.Size > 2;
    if (big) ImGui::PushFont(fonts[2]);
    ImGui::AlignTextToFramePadding();
    const float high = ImGui::GetFrameHeight(), y = ImGui::GetCursorPosY();
    ImGui::TextColored(C_TITLE, "%s", code.c_str());
    if (big) ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetCursorPosY(y + (high - ImGui::GetFrameHeight()) / 2);
}

// a section's heading, or with a value one fact ("Village: Tipa", without the line): in the game's own lettering when there is a disc image to take it from
void heading(const char* text, const char* value = "") {
    if (!ffcc::gbapreview::font_ready()) {
        ImGui::SeparatorText((std::string(text) + (*value ? "  " : "") + value).c_str());
        return;
    }
    ImGui::Dummy(ImVec2(0, px(2)));
    const float high = px(12), line = px(22), wide = ImGui::GetContentRegionAvail().x;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float w = ffcc::gbapreview::font_text(dl, text, ImVec2(at.x + px(2), at.y + (line - high) / 2), high, ffcc::skin::kTitleRgba);
    if (*value) w += px(8) + ffcc::gbapreview::font_text(dl, value, ImVec2(at.x + px(10) + w, at.y + (line - high) / 2), high, ffcc::skin::kInkRgba);
    const float y = floorf(at.y + line / 2);
    if (!*value && w + px(14) < wide) dl->AddRectFilled(ImVec2(at.x + w + px(14), y), ImVec2(at.x + wide, y + std::max(1.f, floorf(px(1)))), ImGui::GetColorU32(ImGuiCol_Separator));
    ImGui::Dummy(ImVec2(wide, line));
}

// a tab, its name in the game's lettering
bool tab_item(const char* name, ImGuiTabItemFlags flags) {
    using namespace ffcc::gbapreview;
    if (!font_has(name)) return ImGui::BeginTabItem(name, nullptr, flags);
    const float high = px(10.5f), w = font_width(name, high);
    ImGui::SetNextItemWidth(w + px(20));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));
    const bool open = ImGui::BeginTabItem(name, nullptr, flags);
    ImGui::PopStyleColor();
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    font_text(ImGui::GetWindowDrawList(), name, ImVec2(roundf((a.x + b.x - w) / 2), roundf((a.y + b.y - high) / 2)), high, open ? ffcc::skin::kTitleRgba : ffcc::skin::kInkRgba, false,
              ImGui::GetStyle().Alpha);
    return open;
}

// a small padlock in the text's colour, then the same line goes on
void padlock() {
    const float h = ImGui::GetTextLineHeight(), w = h * 0.62f;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImU32 c = ImGui::GetColorU32(C_TITLE);
    ImDrawList* d = ImGui::GetWindowDrawList();
    d->AddRectFilled(ImVec2(p.x, p.y + h * 0.48f), ImVec2(p.x + w, p.y + h * 0.92f), c, px(1.5f));
    d->PathArcTo(ImVec2(p.x + w / 2, p.y + h * 0.46f), w * 0.31f, 3.14159f, 2 * 3.14159f, 10);
    d->PathStroke(c, 0, px(1.8f));
    ImGui::Dummy(ImVec2(w, h));
    ImGui::SameLine(0, px(5));
}

void mark_line(int kind, const char* fmt, ...) {   // kind: 1 ok, 0 warning, -1 bad, 2 info
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ImGui::TextColored(kind == 1 ? C_OK : kind == 0 ? C_WARN : kind == -1 ? C_BAD : C_DIM, "%s",
                       kind == 1 ? "OK" : kind == 0 ? "!" : kind == -1 ? "X" : "-");
    ImGui::SameLine(px(34));
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(buf);
    ImGui::PopTextWrapPos();
}

void wrapped(const ImVec4& c, const char* fmt, ...) {
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(buf);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

const char* via_text(JoinAddrKind k) { return k == JA_LAN ? "on your network" : k == JA_VPN ? "over a VPN" : "over the internet"; }

void dots() {
    const int n = (int)(SDL_GetTicks() / 400) % 4;
    ImGui::SameLine(0, 0);
    ImGui::TextUnformatted(n == 0 ? "" : n == 1 ? "." : n == 2 ? ".." : "...");
}

void field_label(const char* t) {
    ImGui::AlignTextToFramePadding();
    ffcc::gbapreview::text(ImGui::GetStyle().Colors[ImGuiCol_Text], t);
    ImGui::SameLine(px(170));
}

std::string ip_of(const std::string& ep) { return ep.substr(0, ep.rfind(':')); }

// what the list calls the host's game: its village
std::string lobby_name(const State& S) {
    const std::string n = ffcc::gamelist::clean_name(S.list_name[0] ? S.list_name : S.village_name);
    return n.empty() ? "New village" : n;
}

// ---- the plan -----------------------------------------------------------------------------------------
std::string bind_host() {
    const char* b = getenv("FFCC_ROOM_BIND");
    return b && *b ? b : "0.0.0.0";
}

void add_common(State& S, std::vector<std::string>& p, int seats, uint32_t session, const std::string& mode, int delay) {
    (void)S;
    p.push_back("--session");
    p.push_back(std::to_string(session));
    if (mode == "lockstep") p.push_back("--lockstep");
    if (delay >= 0) {
        p.push_back("--input-delay");
        p.push_back(std::to_string(delay));
    }
    (void)seats;
}

// how many play on this PC (online.ini "local_players"): 5-8 only with the option max_players=8
int local_players(const State& S) {
    const ffcc::options::Info* o = opt_find("max_players");
    return std::max(1, std::min(o && opt_value(*o) == "8" ? 8 : 4, S.local_picked ? S.local_players : S.pads));
}

bool make_plan(State& S) {
    S.plan.clear();
    if (S.press == PRESS_PLAY) {
        if (const int n = local_players(S); n > 1) S.plan = {"--players", std::to_string(n)};   // a GBA each (port/main.cpp)
        S.error = plan_options(S.plan, nullptr);
        return S.error.empty();
    }
    if (S.room) {
        RoomHostStatus st;
        room_host_status(S.room, &st);
        const int seats = st.seats;
        S.plan = {"--netplay", seats > 2 ? "hub" : "lan", "--seat", "0", "--seats", std::to_string(seats), "--bind",
                  bind_host() + ":" + S.port};
        if (seats == 2 && !st.guests.empty()) {   // lan: the host dials its guest too (a hole through its NAT)
            S.plan.push_back("--peer");
            S.plan.push_back(joinaddr_text(st.guests[0].addr));
        }
        add_common(S, S.plan, seats, st.session, "rollback", S.delay);
        if (S.saves == 1) S.plan.insert(S.plan.end(), {"--saves", "village", "--village", S.village[0] ? S.village : "new"});
        if (st.saves == "visit") {
            S.plan.insert(S.plan.end(), {"--saves", "visit"});
            if (S.visit_into > 0) S.plan.insert(S.plan.end(), {"--visit-into", std::to_string(S.visit_into - 1)});
        }
        if (S.list_show && S.post) {   // it stays in the open list while it is played
            ffcc::gamelist::Post p;
            p.name = lobby_name(S), p.version = room_version(), p.release = room_release(), p.saves = S.saves == 1 ? "village" : "own", p.options = controls_image();
            p.seats = std::max(S.players, seats), p.faces = {st.face};
            for (const RoomGuest& g : st.guests) p.faces.push_back(g.face);
            if (ffcc::listing::leave_note(user_dir(), p, S.relays)) S.plan.push_back("--listed");
        }
        if (S.online_card && S.saves != 1) S.plan.push_back("--online-card");   // a shared village has its own card
        S.error = plan_options(S.plan, nullptr);
        return S.error.empty();
    }
    if (S.join) {
        RoomJoinStatus st;
        room_join_status(S.join, &st);
        S.plan = {"--netplay", st.seats > 2 ? "hub" : "lan", "--seat", std::to_string(st.seat), "--seats",
                  std::to_string(st.seats), "--bind", bind_host() + ":" + std::to_string(st.local_port), "--peer",
                  joinaddr_text(st.host)};
        add_common(S, S.plan, st.seats, st.session, st.mode, st.delay);
        if (st.saves == "village") {   // the host's village: by its id, or whatever it plays (a new one)
            S.plan.insert(S.plan.end(), {"--saves", "village"});
            if (st.village != "-" && st.village != "new") S.plan.insert(S.plan.end(), {"--village", st.village});
        } else if (st.saves == "visit") {
            S.plan.insert(S.plan.end(), {"--saves", "visit"});
            if (!S.bring) {   // another guest brings one
                S.plan.push_back("--visit-none");
            } else {
                S.plan.insert(S.plan.end(), {"--visit-member", std::to_string(S.visit_member)});
                if (S.visit_save[0]) S.plan.insert(S.plan.end(), {"--visit-save", S.visit_save});
                if (S.visit_file > 0) S.plan.insert(S.plan.end(), {"--visit-file", std::to_string(S.visit_file - 1)});
            }
        }
        S.host_options = st.options;
        const std::map<std::string, std::string> host = parse_image(st.options);
        if (st.options != "-") fprintf(stderr, "[launcher] the host's gameplay options: %s\n", st.options.c_str());
        // a host whose launcher sent none (an older one): this player's own, as before (the session's seal
        // then refuses a difference, and the stop's box names it)
        // the planted control (launcher_tests.py): FFCC_LAUNCHER_PLANT=ignore_host keeps this player's own (the seal refuses)
        const char* plant = getenv("FFCC_LAUNCHER_PLANT");
        const bool ignore = plant && !strcmp(plant, "ignore_host");
        S.error = plan_options(S.plan, st.options == "-" || ignore ? nullptr : &host);
        return S.error.empty();
    }
    return false;
}

// ---- the characters of a save ---------------------------------------------------------------------------
std::string save_file();
std::string online_card_file();
bool load_bytes(const std::string& path, saveimport::Bytes& out);

std::string plain_text(const std::string& s) {   // a name from a save: printable ASCII only
    std::string o;
    for (char c : s) o += c >= 0x20 && c < 0x7F ? c : '?';
    return o;
}

void characters_read(Characters& C, const std::string& path) {
    namespace sf = ffcc::savefile;
    for (auto& f : C.file) f = {};
    C.newest = -1, C.why.clear();
    sf::Bytes img, file;
    if (!load_bytes(path, img)) {
        C.why = "There is no save yet to bring a character from: play and save once first.";
        return;
    }
    if (!sf::get_ffcc(img, file)) {
        C.why = "The save can't be read.";
        return;
    }
    C.newest = sf::newest_save(file);
    if (C.newest < 0) C.why = "The save holds no saved game yet.";
    for (int n = 0; n < sf::kSaves; ++n) {
        sf::Bytes dat;
        if (!sf::decode(sf::slot_bytes(file, n), dat) || !sf::crc_ok(dat)) continue;
        Characters::File& f = C.file[n];
        f.used = true;
        f.saved = sf::save_time(dat);
        const char* town = (const char*)dat.data() + sf::sd::town;
        f.town = plain_text(std::string(town, strnlen(town, 16)));
        char id[40];
        snprintf(id, sizeof id, "%llx.%x", (unsigned long long)sf::get<uint64_t>(dat, sf::sd::mc_serial),
                 (unsigned)sf::get<uint32_t>(dat, sf::sd::mc_random));
        f.identity = id;
        for (int m = 0; m < sf::kMembers; ++m) {
            Characters::One& c = f.member[m];
            c.there = sf::member_exists(dat, m);
            if (!c.there) {
                ++f.free_places;
                continue;
            }
            const size_t at = sf::member(m);
            c.face = ffcc::portrait::of_character(sf::get<uint16_t>(dat, at));   // CharaDat's m_id
            c.name = plain_text(sf::member_name(dat, m));
            c.why = dat[at + sf::cd::is_guest] ? "a guest in your village" : dat[at + sf::cd::is_away] ? "away visiting"
                    : !dat[at + sf::cd::has_id] ? "not saved yet" : "";
        }
        bool taken[sf::kMembers] = {};
        auto take = [&](int m) {
            if (m < 0 || m >= sf::kMembers || taken[m] || !f.member[m].there || dat[sf::member(m) + sf::cd::is_away]) return;
            taken[m] = true, f.faces.push_back(f.member[m].face);
            if (f.faces.size() == 1) f.first = f.member[m];
        };
        for (int i = 0; i < 4; ++i) take(sf::get<int32_t>(dat, sf::sd::party + 4 * size_t(i)));
        for (int m = 0; m < sf::kMembers; ++m) take(m);
    }
}

// the save the chosen character comes from, read again when it changed (looked at once a second)
void characters_refresh(State& S) {
    Characters& C = S.chars;
    const std::string path = S.visit_save[0] ? S.visit_save : save_file();
    const double now = SDL_GetTicks() / 1000.0;
    if (path == C.path && now < C.next) return;
    C.next = now + 1;
    C.staying = ffcc::saves::staying(user_dir() + "/online");
    SDL_PathInfo info{};
    const SDL_Time modified = SDL_GetPathInfo(path.c_str(), &info) ? info.modify_time : 0;
    if (path == C.path && modified == C.modified) return;
    C.path = path, C.modified = modified;
    characters_read(C, path);
}

const Characters::File* visit_source(const State& S) {
    const int n = S.visit_file > 0 ? S.visit_file - 1 : S.chars.newest;
    return n >= 0 && n < ffcc::savefile::kSaves && S.chars.file[n].used ? &S.chars.file[n] : nullptr;
}

// the chosen character when it can visit; one that isn't there or can't gives way to the first that can
const Characters::One* visitor(State& S) {
    const Characters::File* f = visit_source(S);
    if (!f) return nullptr;
    auto can = [&](int m) { return f->member[m].there && f->member[m].why.empty(); };
    if (S.visit_member < 0 || S.visit_member >= ffcc::savefile::kMembers || !can(S.visit_member)) {
        int first = 0;
        while (first < ffcc::savefile::kMembers && !can(first)) ++first;
        if (first == ffcc::savefile::kMembers) return nullptr;
        S.visit_member = first;
    }
    return &f->member[S.visit_member];
}

// ---- the rooms ----------------------------------------------------------------------------------------
void host_open(State& S) {
    S.error.clear();
    const int port = atoi(S.port);
    if (port < 1 || port > 65535) {
        S.error = "The port is a number from 1 to 65535 (7000 if unsure).";
        return;
    }
    std::vector<uint32_t> local;
    for (int kind : {JA_LAN, JA_VPN, JA_INTERNET})
        for (const LocalAddr& a : S.addrs)
            if (joinaddr_kind(a.a) == kind) local.push_back(a.a);
    RoomStart rs;
    rs.mode = "rollback";   // the only mode offered
    rs.delay = S.delay;
    rs.saves = S.saves == 1 ? "village" : "off";   // "off" turns into a visit in the room when a guest brings a character
    S.village_name.clear();
    if (S.saves != 1) {   // the save visitors would join, as port/p6/netcli.cpp chooses the session's card
        Characters mine;
        SDL_PathInfo info{};
        const bool card = S.online_card || (!SDL_GetPathInfo(save_file().c_str(), &info) && SDL_GetPathInfo(online_card_file().c_str(), &info));
        characters_read(mine, card ? online_card_file() : save_file());
        const int into = S.visit_into > 0 ? S.visit_into - 1 : mine.newest;
        if (into >= 0 && mine.file[into].used)
            S.village_name = mine.file[into].town, rs.village_save = mine.file[into].identity, rs.free_places = mine.file[into].free_places, rs.face = mine.file[into].first.face, rs.name = mine.file[into].first.name;
    } else if (S.village[0] && strcmp(S.village, "new")) {
        Characters theirs;
        characters_read(theirs, user_dir() + "/online/villages/" + S.village + ".raw");
        if (theirs.newest >= 0) rs.face = theirs.file[theirs.newest].first.face, rs.name = theirs.file[theirs.newest].first.name;
    }
    rs.village = S.saves == 1 && S.village[0] ? S.village : "-";
    for (char& c : rs.village)   // one word on the wire
        if (c == ' ') c = '_';
    rs.village_name = S.village_name.empty() ? "New village" : S.village_name;
    rs.options = controls_image();   // the host's gameplay options go to every guest
    S.room = room_host_open((uint16_t)port, S.players, S.router, local, rs);
    S.full_since = 0;
}

void join_open(State& S, const std::string& code) {
    S.error.clear();
    std::vector<JoinAddr> addrs;
    std::string why;
    if (!joincode_decode(code, 7000, &addrs, &why)) {
        S.error = why;
        return;
    }
    std::string who, name;
    int face = ffcc::portrait::kUnknown;
    if (S.bring) {
        S.chars.next = 0;
        characters_refresh(S);
        if (S.chars.staying.on) who = "staying";
        else if (const Characters::One* c = visitor(S)) who = visit_source(S)->identity, face = c->face, name = c->name;
        else {
            S.error = S.chars.why.empty() ? "No character in that save can visit now." : S.chars.why;
            return;
        }
    }
    std::vector<uint32_t> local;
    for (const LocalAddr& a : S.addrs) local.push_back(a.a);
    S.join = room_join_open(addrs, local, who, face, name);
}

void punch(State& S) {
    std::vector<JoinAddr> addrs;
    std::string why;
    if (!S.room) return;
    if (!joincode_decode(S.reply, 7000, &addrs, &why)) {
        S.error = why;
        return;
    }
    S.error.clear();
    room_host_punch(S.room, addrs);
}

void rooms_close(State& S) {
    room_host_close(&S.room);
    room_join_close(&S.join);
    S.full_since = 0;
    if (S.post) S.post->close(), S.post.reset();   // withdraws the game from the open list
    if (S.list) S.list->cancel();
    S.list_joined = false;
    S.knock = {};
}

// ---- the open list ------------------------------------------------------------------------------------
bool list_asking(const State& S) { return S.list && S.list->step().state == ffcc::gamelist::JoinStep::ASKING; }

void list_refresh(State& S) {
    const double now = SDL_GetTicks() / 1000.0;
    if (S.relays.empty() || S.join || list_asking(S) || now - S.list_at < 3) return;
    if (S.list) S.list->close();
    S.list = ffcc::gamelist::list_open(S.relays, room_version());
    S.list_at = now;
}

void list_join(State& S) {
    if (!S.list || S.join || S.room || list_asking(S)) return;
    for (const auto& g : S.games)
        if (g.id == S.list_pick && g.version == room_version() && !g.playing) {
            S.error.clear();
            S.list_host = g.name, S.list_picked = g;
            if (g.locked && !S.guest_pass[0]) S.list_locked = g.id, S.list_focus = true;   // the page asks for it
            else S.list->ask(g.id, g.locked ? S.guest_pass : ""), S.list_locked.clear();
            memset(S.guest_pass, 0, sizeof S.guest_pass);
            return;
        }
}

// every frame: the host's post follows its room, a guest's answer opens its room
// Two home routers that let nothing in: no more tries help, another way round does
constexpr const char* kNoWay = "Your two connections can't reach each other. Try it the other way round, with the other player hosting, or both use a VPN such as Tailscale.";
constexpr double kNoWaySays = 15, kNoWayEnds = 60;   // seconds: a join from the list; the host sends toward the player for 60

void knock_pump(State& S, const RoomHostStatus& st) {
    State::Knock& k = S.knock;
    const double now = SDL_GetTicks() / 1000.0;
    if (st.guests.size() > k.in) k.text.clear(), k.blocked = 0;
    k.in = st.guests.size();
    if (S.post_st.wrong > k.wrong) k.text = "Somebody tried to join with a wrong password.";
    if (st.other_version > k.version) k.text = "Somebody on another version tried to join.";
    k.wrong = S.post_st.wrong, k.version = st.other_version;
    if (k.blocked && now - k.blocked > kNoWaySays) k.text = std::string("Somebody tried to join. ") + kNoWay, k.blocked = 0;
}

void list_pump(State& S) {
    namespace gl = ffcc::gamelist;
    if (S.room && !S.relays.empty()) {
        RoomHostStatus st;
        room_host_status(S.room, &st);
        if (S.list_show && !S.post && st.state == RoomHostStatus::OPEN) S.post = gl::host_open(S.relays);
        if (S.post) {
            gl::Post p;
            p.name = lobby_name(S);
            p.version = room_version(), p.release = room_release(), p.saves = S.saves == 1 ? "village" : "own", p.options = controls_image();
            p.players = (int)st.guests.size() + 1, p.seats = S.players, p.code = st.code;
            p.open = S.list_show && st.state == RoomHostStatus::OPEN && !st.code.empty() && p.players < p.seats;
            p.pass = S.list_pass;
            p.faces = {st.face};
            for (const RoomGuest& g : st.guests) p.faces.push_back(g.face);
            S.post->set(p);
            S.post_st = S.post->status();
            for (const std::string& r : S.post->take_replies()) {
                std::vector<JoinAddr> all, to;
                std::string why;
                if (!joincode_decode(r, 7000, &all, &why)) continue;
                const bool test = bind_host() == "127.0.0.1";   // a room that only this PC reaches (the tests)
                for (const JoinAddr& a : all)   // from a stranger: internet addresses only, never one on this network
                    if ((joinaddr_kind(a.ip) == JA_INTERNET || (test && a.ip >> 24 == 127)) && a.port >= 1024 && to.size() < 2) to.push_back(a);
                if (!to.empty()) room_host_punch(S.room, to);
                if (!S.knock.blocked) S.knock.blocked = SDL_GetTicks() / 1000.0;
            }
        }
        knock_pump(S, st);
    }
    if (!S.list) return;
    S.games = S.list->games();
    const gl::JoinStep j = S.list->step();
    if (j.state == gl::JoinStep::FAILED) {
        S.error = j.why;
        if (j.password) S.list_locked = j.id, S.list_focus = true;   // to try again
        S.list->cancel();
    } else if (j.state == gl::JoinStep::CODE && !S.join && !S.list_joined) {
        S.list_joined = true;
        join_open(S, j.code);
        if (!S.join) S.list->cancel(), S.list_joined = false;
    } else if (S.list_joined && S.join) {   // not found at once: the reply code goes to the host by itself
        RoomJoinStatus st;
        room_join_status(S.join, &st);
        if (st.state == RoomJoinStatus::SEARCHING && st.searching_s > 1.5 && !st.reply_code.empty()) S.list->reply(st.reply_code);
    }
    // nobody looks at it any more: no connection stays open for it
    if (!S.join && !list_asking(S) && (SDL_GetTicks() / 1000.0 - S.list_seen > 60 || SDL_GetTicks() / 1000.0 - S.list_at > 600)) S.list->close(), S.list.reset(), S.games.clear();
}

// every frame: true when a room has started (the plan is made from it)
bool rooms_pump(State& S) {
    if (S.room) {
        room_host_pump(S.room);
        RoomHostStatus st;
        room_host_status(S.room, &st);
        if (st.state == RoomHostStatus::FAILED) {
            S.error = st.why;
            rooms_close(S);
            return false;
        }
        if (st.state == RoomHostStatus::STARTED) return true;
        if (st.state == RoomHostStatus::OPEN && (int)st.guests.size() + 1 >= S.players) {
            const double now = SDL_GetTicks() / 1000.0;
            if (!S.full_since) S.full_since = now;
            else if (now - S.full_since >= 1.0) room_host_start(S.room);
        } else {
            S.full_since = 0;
        }
    }
    if (S.join) {
        room_join_pump(S.join);
        RoomJoinStatus st;
        room_join_status(S.join, &st);
        const bool no_way = S.list_joined && st.state == RoomJoinStatus::SEARCHING && st.searching_s > kNoWayEnds;
        if (st.state == RoomJoinStatus::FAILED || no_way) {
            S.error = no_way ? kNoWay : st.why;
            // "The host has another version (theirs: 1.7, yours: 1.6).": a newer one brings the update's button
            constexpr char kTheirs[] = "(theirs: ";
            if (const size_t at = S.error.find(kTheirs); at != std::string::npos) {
                const std::string v = S.error.substr(at + sizeof kTheirs - 1, S.error.find(',', at) - at - (sizeof kTheirs - 1));
                if (release_number(v) && release_newer(v, room_release())) S.friends = v;
            }
            rooms_close(S);
            return false;
        }
        if (st.state == RoomJoinStatus::GO) return true;
    }
    return false;
}

// ---- the pages ----------------------------------------------------------------------------------------
// One folder: its path and a button that opens it in the file manager.
void folder_line(const char* label, const std::string& dir, const char* id) {
    field_label(label);
    if (ffcc::skin::button(id)) open_folder(dir);
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(C_DIM, "%s", native_path(dir).c_str());
    ImGui::PopTextWrapPos();
}

// ---- importing a save (saveimport.h) -------------------------------------------
// The file goes to <user>/USA/Card A/01-GCCE-FFCC.gci, the save single player reads. A save already there is never
// lost: the window asks first, and the old file stays beside the new one as 01-GCCE-FFCC.gci.<local time>.bak.
// Files go through SDL (UTF-8 paths on Windows too: a picker's path may hold any character).
std::string save_file() { return saveimport::card_dir(user_dir()) + "/" + saveimport::kFileName; }

bool load_bytes(const std::string& path, saveimport::Bytes& out) {
    size_t n = 0;
    void* p = SDL_LoadFile(path.c_str(), &n);   // io: one read of the whole file (a card is 16 MiB)
    if (!p) return false;
    out.assign((const uint8_t*)p, (const uint8_t*)p + n);
    SDL_free(p);
    return true;
}

// the bytes to PATH through a temporary file beside it, then read back: "" or why not
std::string store_bytes(const std::string& path, const saveimport::Bytes& b) {
    const std::string tmp = path + ".tmp";
    SDL_IOStream* io = SDL_IOFromFile(tmp.c_str(), "wb");
    if (!io) return "can't write " + native_path(tmp) + " (" + SDL_GetError() + ")";
    const bool wrote = SDL_WriteIO(io, b.data(), b.size()) == b.size() && SDL_FlushIO(io);
    if (!SDL_CloseIO(io) || !wrote) {
        SDL_RemovePath(tmp.c_str());
        return "can't write " + native_path(tmp) + " (" + SDL_GetError() + ")";
    }
    if (!SDL_RenamePath(tmp.c_str(), path.c_str())) {
        const std::string why = SDL_GetError();
        SDL_RemovePath(tmp.c_str());
        return "can't replace " + native_path(path) + " (" + why + ")";
    }
    saveimport::Bytes back;
    if (!load_bytes(path, back) || back != b) return native_path(path) + " doesn't read back as written";
    return "";
}

std::string base_name(const std::string& p) {
    if (ffcc::droid::picked(p.c_str())) return "the file you chose";   // Android gives an address, no name
    const size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

// "YYYY-MM-DD-HHMMSS", this PC's local time (the backup's name)
std::string stamp_now() {
    SDL_Time t = 0;
    SDL_DateTime d{};
    if (!SDL_GetCurrentTime(&t) || !SDL_TimeToDateTime(t, &d, true)) return "backup";
    char b[40];
    snprintf(b, sizeof b, "%04d-%02d-%02d-%02d%02d%02d", d.year, d.month, d.day, d.hour, d.minute, d.second);
    return b;
}

std::string online_card_file() { return user_dir() + "/MemoryCardA.USA.raw"; }

void save_refresh(Import& I) {
    I.refresh = false;
    saveimport::Bytes cur;
    saveimport::Save s;
    {   // the online card of earlier versions, offered here (Import reads a raw card)
        saveimport::Bytes card;
        saveimport::Save o;
        I.legacy = 0, I.legacy_line.clear();
        if (load_bytes(online_card_file(), card) && saveimport::read(card, "MemoryCardA.USA.raw", &o).empty()) {
            saveimport::Bytes mine;
            I.legacy = load_bytes(save_file(), mine) && mine == o.gci ? 2 : 1;
            I.legacy_line = saveimport::describe(o);
        }
    }
    if (!load_bytes(save_file(), cur)) {
        I.cur = 0;
        I.cur_line.clear();
        return;
    }
    const std::string why = saveimport::check_gci(cur, &s);
    I.cur = why.empty() ? 1 : -1;
    I.cur_line = why.empty() ? saveimport::describe(s) : why;
}

// the import's last step: the save to its place (the backup first when one is there); state "done" or "failed"
void save_write(Import& I, const saveimport::Save& s) {
    const std::string dir = saveimport::card_dir(user_dir()), dest = save_file();
    I.backup.clear();
    saveimport::Bytes old;
    // the planted controls (tools/p8/launcher_tests.py): FFCC_LAUNCHER_PLANT=import_flip writes one byte changed
    // (the byte-equality judge must catch it), import_nobackup replaces a save without keeping it (the backup's)
    const char* plant = getenv("FFCC_LAUNCHER_PLANT");
    if (!SDL_CreateDirectory(dir.c_str())) {
        I.state = "failed", I.why = "Can't make " + native_path(dir) + " (" + SDL_GetError() + ").";
        return;
    }
    if (load_bytes(dest, old) && !(plant && !strcmp(plant, "import_nobackup"))) {
        std::string name = saveimport::backup_name(stamp_now());
        for (int k = 2; is_dir(dir) && SDL_GetPathInfo((dir + "/" + name).c_str(), nullptr); ++k)   // two in one second
            name = saveimport::backup_name(stamp_now() + "-" + std::to_string(k));
        const std::string why = store_bytes(dir + "/" + name, old);
        if (!why.empty()) {   // no backup, no replace
            I.state = "failed", I.why = "Your save was left as it was: the backup " + why + ".";
            return;
        }
        I.backup = dir + "/" + name;
    }
    saveimport::Bytes b = s.gci;
    if (plant && !strcmp(plant, "import_flip")) b[b.size() / 2] ^= 0x01;
    const std::string why = store_bytes(dest, b);
    if (!why.empty()) {
        I.state = "failed", I.why = "The save wasn't imported: " + why + "." + (I.backup.empty() ? "" : " Your old save is in " +
                                    native_path(I.backup) + ".");
        I.refresh = true;
        return;
    }
    I.state = "done";
    I.why.clear();
    I.message = "Imported (" + saveimport::describe(s) + ")" +
                (s.kind == "raw" ? " from the memory card " : " from ") + base_name(I.source) + "." +
                (I.backup.empty() ? "" : " Your old save is kept as " + base_name(I.backup) + ".");
    fprintf(stderr, "[launcher] imported %s (%s) to %s%s%s\n", I.source.c_str(), s.kind.c_str(), dest.c_str(),
            I.backup.empty() ? "" : ", the old save kept as ", I.backup.c_str());
    I.refresh = true;
}

// a file chosen (the picker, the typed path, the test script's `import PATH`)
void save_import(Import& I, const std::string& path) {
    I.state.clear(), I.why.clear(), I.message.clear(), I.backup.clear(), I.kind.clear();
    I.source = path;
    saveimport::Bytes data;
    if (!load_bytes(path, data)) {
        I.state = "refused", I.why = "Can't read " + native_path(path) + " (" + SDL_GetError() + ").";
        return;
    }
    saveimport::Save s;
    const std::string why = saveimport::read(data, base_name(path), &s);
    fprintf(stderr, "[launcher] import %s: %s\n", path.c_str(), why.empty() ? s.kind.c_str() : why.c_str());
    if (!why.empty()) {
        I.state = "refused", I.why = why;
        return;
    }
    I.kind = s.kind;
    saveimport::Bytes cur;
    if (load_bytes(save_file(), cur)) {
        if (cur == s.gci) {
            I.state = "same", I.message = "That save is already the one your game uses: nothing changed.";
            return;
        }
        saveimport::Save mine;
        const std::string mwhy = saveimport::check_gci(cur, &mine);
        I.mine = mwhy.empty() ? saveimport::describe(mine) : "a file this game can't use: " + mwhy;
        I.pending = std::move(s);
        I.state = "ask";
        return;
    }
    save_write(I, s);
}

void save_confirm(Import& I, bool replace) {
    if (I.state != "ask") return;
    if (replace) {
        save_write(I, I.pending);
    } else {
        I.state = "kept", I.message = "Your save was kept: nothing was imported.";
    }
    I.pending = saveimport::Save{};
}

void SDLCALL picked(void* ud, const char* const* list, int) {
    Pick* p = (Pick*)ud;
    std::lock_guard<std::mutex> g(p->m);
    p->open = false;
    if (!list) p->error = SDL_GetError();
    else if (list[0]) p->path = list[0];
}

// Dolphin's GameCube folder, when there is one (the picker starts there): its cards (MemoryCardA.*.raw) and GCI folders
std::string dolphin_gc() {
    std::vector<std::string> c;
#ifdef _WIN32
    if (const char* d = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS)) c.push_back(std::string(d) + "Dolphin Emulator/GC");
    if (const char* a = getenv("APPDATA")) c.push_back(std::string(a) + "/Dolphin Emulator/GC");
#else
    if (const char* h = SDL_GetUserFolder(SDL_FOLDER_HOME)) {
        c.push_back(std::string(h) + ".local/share/dolphin-emu/GC");
        c.push_back(std::string(h) + ".dolphin-emu/GC");
    }
#endif
    for (const std::string& d : c)
        if (is_dir(d)) return native_path(d);
    return "";
}

#if !defined(__ANDROID__)
bool SDL_SendAndroidMessage(Uint32, int) { return false; }   // the phone's layout on a PC (port/phone.h)
#endif
enum : Uint32 { MSG_EXPORT = 0x8001, MSG_SHARE = 0x8002, MSG_LOBBY = 0x8003 };   // LauncherActivity.java

void pick_open(State& S) {
    Pick* p = S.imp.pick;
    {
        std::lock_guard<std::mutex> g(p->m);
        if (p->open) return;
        p->open = true;
        p->path.clear(), p->error.clear();
        p->where = dolphin_gc();
    }
    SDL_ShowOpenFileDialog(picked, p, S.win, kPhone ? nullptr : p->filters, kPhone ? 0 : 2, p->where.empty() ? nullptr : p->where.c_str(), false);
}

// every frame: the picker's answer
void pick_pump(State& S) {
    Pick* p = S.imp.pick;
    std::string path, error;
    {
        std::lock_guard<std::mutex> g(p->m);
        path.swap(p->path);
        error.swap(p->error);
    }
    if (!error.empty()) {
        S.imp.typed = true;
        S.imp.state = "failed", S.imp.why = "No file picker opened (" + error + "): type the file's path below.";
    }
    if (!path.empty()) save_import(S.imp, path);
}

bool pick_open_now(const State& S) {
    std::lock_guard<std::mutex> g(S.imp.pick->m);
    return S.imp.pick->open;
}

void save_picker(State& S, const char* hint);
void save_answer(State& S);

void save_section(State& S) {
    Import& I = S.imp;
    if (I.refresh) save_refresh(I);
    // one
    // save for both; the Online page's host plays from it and its saves come back into it
    characters_refresh(S);
    const bool asking = I.state == "ask", busy = pick_open_now(S), drawn = I.cur == 1 && S.chars.newest >= 0;
    const float row = ImGui::GetCursorPosY(), beside = ImGui::GetContentRegionAvail().x - px(120), line = row + (drawn && S.faces ? (px(36) - ImGui::GetFrameHeight()) / 2 : 0);
    if (drawn) {   // the village saved last: who lives there
        const Characters::File& f = S.chars.file[S.chars.newest];
        field_label("Your save");
        const float side = px(36), y = ImGui::GetCursorPosY();
        const float end = beside - (kPhone ? px(136) : 0);   // a phone's Export...: what doesn't fit before it is left out
        for (int face : f.faces)
            if (!kPhone || ImGui::GetCursorPosX() + side <= end) face_image(S, face, side);
        ImGui::SetCursorPosY(y + (S.faces ? (side - ImGui::GetFrameHeight()) / 2 : 0));
        ImGui::AlignTextToFramePadding();
        if (!kPhone || ImGui::GetCursorPosX() + ImGui::CalcTextSize(f.town.c_str()).x * 1.15f <= end) ffcc::gbapreview::text(ImGui::GetStyleColorVec4(ImGuiCol_Text), f.town.c_str());
        else ImGui::NewLine();
        if (S.faces) ImGui::SetCursorPosY(y + side + px(2));
    } else {
        field_label("Your save");
        if (I.cur == 1) ImGui::TextUnformatted(I.cur_line.c_str());
        else if (I.cur == -1) wrapped(C_WARN, "%s can't be used: %s", saveimport::kFileName, I.cur_line.c_str());
        else ImGui::TextUnformatted("None yet");
    }
    const float below = ImGui::GetCursorPosY();
    if (kPhone && I.cur == 1) {   // no folder to open: the save goes where the player says
        ImGui::SetCursorPos(ImVec2(beside - px(130), line));
        if (ffcc::skin::button("Export...", ImVec2(px(120), 0))) SDL_SendAndroidMessage(MSG_EXPORT, 0);
    }
    ImGui::SetCursorPos(ImVec2(beside, line));
    ImGui::BeginDisabled(asking || busy || S.room || S.join);
    if (ffcc::skin::button("Import...", ImVec2(px(120), 0))) pick_open(S);
    if (!kPhone && ImGui::IsItemHovered()) ImGui::SetTooltip("A .gci or .raw file. You can also drop it on this window.");
    ImGui::EndDisabled();
    ImGui::SetCursorPosY(std::max(below, ImGui::GetCursorPosY()));
    if (busy) {
        ImGui::SetCursorPosX(px(170));
        ImGui::TextColored(C_DIM, kPhone ? "Choose a .gci or .raw file." : "Choose the file in the window that opened.");
    }
    if (I.legacy == 1) {   // the separate online card of earlier versions, offered (it is never changed)
        mark_line(2, "Your online card from earlier versions (MemoryCardA.USA.raw) holds another save: %s. Online play now "
                     "uses your save above; the card is kept as it is.", I.legacy_line.c_str());
        ImGui::SetCursorPosX(px(34));
        ImGui::BeginDisabled(asking || busy || S.room || S.join);
        if (ffcc::skin::button("Use the online card's save...")) save_import(I, online_card_file());
        ImGui::EndDisabled();
    }
    save_answer(S);
}

void save_picker(State& S, const char* hint) {
    const bool busy = pick_open_now(S);
    ImGui::BeginDisabled(S.imp.state == "ask" || busy || S.room || S.join);
    if (ffcc::skin::button("Import a save...")) pick_open(S);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(C_DIM, "%s", busy ? "Choose the file in the window that opened." : hint);
    ImGui::PopTextWrapPos();
}

void save_answer(State& S) {
    Import& I = S.imp;
    const bool asking = I.state == "ask";
    if (I.typed && !asking) {
        ImGui::SetNextItemWidth(px(480));
        ImGui::InputTextWithHint("##savepath", "the .gci or .raw file's full path", I.typed_path, sizeof I.typed_path);
        ImGui::SameLine();
        ImGui::BeginDisabled(!I.typed_path[0]);
        if (ffcc::skin::button("Import##typed")) save_import(I, I.typed_path);
        ImGui::EndDisabled();
    }
    if (asking) {
        wrapped(C_WARN, "Replace your save with the one in %s? Yours: %s. The one you chose: %s. Yours is kept beside it "
                        "(USA\\Card A\\%s).", base_name(I.source).c_str(), I.mine.c_str(),
                saveimport::describe(I.pending).c_str(), saveimport::backup_name("<date>").c_str());
        if (ffcc::skin::button("Replace", ImVec2(px(120), 0))) save_confirm(I, true);
        ImGui::SameLine();
        if (ffcc::skin::button("Keep mine", ImVec2(px(120), 0))) save_confirm(I, false);
    } else if (I.state == "done") {
        mark_line(1, "%s", I.message.c_str());
    } else if (I.state == "same" || I.state == "kept") {
        mark_line(2, "%s", I.message.c_str());
    } else if (I.state == "refused") {
        mark_line(-1, "Not imported: %s", I.why.c_str());
    } else if (I.state == "failed") {
        mark_line(-1, "%s", I.why.c_str());
    }
}

// "Report a problem" 1/2: the user dir's logs in one zip beside the program (logbundle.h),
// with folders, names, addresses, join codes and the RetroAchievements account taken out. FFCC_LOGBUNDLE_DIR: the
// folder to write it in (a test's);
// FFCC_LOGBUNDLE_NOREDACT=1: nothing taken out (the check's control: tools/p8/launcher_tests.py's bundle part)
void save_logs(State& S) {
    namespace lb = ffcc::logbundle;
    lb::Redactions r;
    r.off = getenv("FFCC_LOGBUNDLE_NOREDACT") != nullptr;
    if (!r.off) {
        const std::string pkg = exe_dir().size() > 4 ? exe_dir().substr(0, exe_dir().find_last_of("/\\")) : "";
        r.paths.emplace_back(user_dir(), "<user>");
        if (!pkg.empty()) r.paths.emplace_back(pkg, "<package>");
#ifdef _WIN32
        const char* home = getenv("USERPROFILE");
        const char* name = getenv("USERNAME");
        const char* pc = getenv("COMPUTERNAME");
#else
        const char* home = getenv("HOME");
        const char* name = getenv("USER");
        const char* pc = getenv("HOSTNAME");
#endif
        if (home && *home) r.paths.emplace_back(home, "<home>");
        if (name && *name) r.words.emplace_back(name, "<name>");
        if (pc && *pc) r.words.emplace_back(pc, "<pc>");
        const std::string token = options_ini_get("achievements", "token", ""), account = options_ini_get("achievements", "user", "");
        if (!token.empty()) r.words.emplace_back(token, "<sign-in>");
        if (!account.empty()) r.words.emplace_back(account, "<account>");
    }
    char stamp[32];
    const time_t now = time(nullptr);
    struct tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &now);
#else
    localtime_r(&now, &lt);
#endif
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &lt);
    std::vector<std::string> dirs;
    if (const char* d = getenv("FFCC_LOGBUNDLE_DIR"); d && *d) dirs.emplace_back(d);
    else {
        const std::string e = exe_dir();
        const size_t cut = e.find_last_of("/\\");
        if (cut != std::string::npos) dirs.push_back(e.substr(0, cut));   // the package's folder: beside the program
        dirs.push_back(user_dir());
    }
    S.bundle = lb::make(user_dir(), dirs, stamp, room_build(), r);
    S.bundle_made = true;
    fprintf(stderr, "[launcher] problem report: %s (%zu files, %lld bytes, %d places taken out)%s%s\n",
            S.bundle.ok ? S.bundle.path.c_str() : "not saved", S.bundle.files.size(), S.bundle.bytes, S.bundle.redacted,
            S.bundle.ok ? "" : ": ", S.bundle.error.c_str());
}

const char* const ISSUE_PAGE = "https://github.com/" FFCC_PUBLIC_REPO "/issues/new";

std::string percent(const std::string& s, const char* keep) {
    std::string o;
    for (const char c : s) {
        char b[4];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c && strchr(keep, c))) o += c;
        else snprintf(b, sizeof b, "%%%02X", (unsigned char)c), o += b;
    }
    return o;
}

// the version, the system and the questions: nothing else goes into the address
std::string issue_url() {
    return std::string(ISSUE_PAGE) + "?body=" +
           percent("**Game version:** " + room_build() + "\n**System:** " + ffcc::played::os_name() +
                       "\n\n**What happened?**\n\n\n**Where in the game?** (place, how many players, online or not)\n\n\n"
                       "**The zip:** drag it here from the folder that opened\n",
                   "-._~");
}

// the zip's folder in the file manager, the zip selected
void show_in_folder(const std::string& file) {
    const std::string dir = file.substr(0, file.find_last_of("/\\"));
#ifdef _WIN32
    char win[MAX_PATH] = "";
    GetWindowsDirectoryA(win, sizeof win);
    const std::string args = "/select,\"" + native_path(file) + "\"";
    if ((INT_PTR)ShellExecuteA(nullptr, "open", (std::string(win) + "\\explorer.exe").c_str(), args.c_str(), nullptr, SW_SHOWNORMAL) <= 32)
        open_folder(dir);
#else
    // the file managers' own call selects the file; without one the folder opens. The address holds only letters, digits
    // and -._~/%, so the shell reads nothing into it
    const std::string call = "dbus-send --session --print-reply --reply-timeout=3000 --dest=org.freedesktop.FileManager1 "
                             "--type=method_call /org/freedesktop/FileManager1 org.freedesktop.FileManager1.ShowItems "
                             "array:string:'file://" + percent(file, "-._~/") + "' string:'' >/dev/null 2>&1";
    const int rc = system(call.c_str());
    if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc) != 0) open_folder(dir);
#endif
}

// "Report a problem" 2/2: the zip, its folder, and a new issue in the browser with the version and the system filled in.
// The player drags the zip in: the game itself never sends anything. A scripted launcher (FFCC_LAUNCHER_TEST) opens
// nothing: the address and the folder are in its report.
void report_problem(State& S) {
    save_logs(S);
    S.issue_url = issue_url();
    S.report_scroll = 3;
    fprintf(stderr, "[launcher] report page %s\n", S.issue_url.c_str());
    if (const char* t = getenv("FFCC_LAUNCHER_TEST"); t && *t) {
        S.issue_opened = true;
        return;
    }
    if (S.bundle.ok) show_in_folder(S.bundle.path);
    S.issue_opened = SDL_OpenURL(S.issue_url.c_str());   // last: the browser comes up over the folder
    if (!S.issue_opened) fprintf(stderr, "[launcher] no browser opened: %s\n", SDL_GetError());
}

// ---- the Controls page (port/online/controls_page.h) ----------------------------
std::string option_named(const std::string& name) {
    const ffcc::options::Info* o = opt_find(name);
    return o ? opt_value(*o) : "";
}
ffcc::controls_page::Host controls_host() {
    return {g_s, user_dir(), option_named, [](const std::string& name, const std::string& v) {
                if (const ffcc::options::Info* o = opt_find(name)) opt_set(*o, v);
            }};
}

std::string start_text(const State& S) {
    const int n = local_players(S);
    return n > 1 ? "Start, " + std::to_string(n) + " players###start" : "Start game###start";
}

void list_page(State& S);
bool news_shown(const State& S);
void news_get(State& S, ImVec2 size);

// what "Report a problem" did
void report_result(State& S) {
    if (S.bundle.ok) {
        wrapped(C_OK, "Now drag the zip into the new issue on GitHub, and say what happened.");
        wrapped(C_DIM, "GitHub issues are public: anyone can read the issue and open the zip. Folder names, your user and computer "
                       "names, network addresses, join codes and your RetroAchievements sign-in were taken out of it.");
        wrapped(C_DIM, "The zip, also for sending it another way: %s (%.1f MB)", native_path(S.bundle.path).c_str(),
                S.bundle.bytes / 1048576.0);
    } else {
        wrapped(C_WARN, "The zip could not be saved: %s.", S.bundle.error.c_str());
        wrapped(C_DIM, "You can still say what happened in the new issue. GitHub issues are public.");
    }
    if (!S.issue_opened) wrapped(C_WARN, "Your browser did not open. The issue page: %s", ISSUE_PAGE);
    if (S.report_scroll > 0) --S.report_scroll, ImGui::SetScrollHereY(1.0f);
}

ImFont* small_font() {
    const auto& fonts = ImGui::GetIO().Fonts->Fonts;
    return fonts.Size > 1 ? fonts[1] : nullptr;
}

// how many play on this device
void players_pick(State& S, float gap) {
    const float x = ImGui::GetCursorPosX();
    for (int n = 1, most = option_named("max_players") == "8" ? 8 : 4; n <= most; ++n) {
        if (kPhone && n == 5) ImGui::SetCursorPosX(x);
        else if (n > 1) ImGui::SameLine(0, gap);
        if (ffcc::skin::radio((std::to_string(n) + "##players").c_str(), n == local_players(S))) S.local_players = n, S.local_picked = true;
        S.players_right = ImGui::GetItemRectMax().x;
    }
}

std::string pads_line(const State& S) { return S.pads == 1 ? "1 controller connected" : std::to_string(S.pads) + " controllers connected"; }

void play_page(State& S) {
    // the disc was chosen and checked in the front door's window before this one (the game's files are completed from it
    // first); Change... closes this window with the plan "disc", and the front door asks again
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float top = ImGui::GetCursorPosY(), wide = ImGui::GetContentRegionAvail().x, high = px(!kPhone ? 128 : news_shown(S) ? 112 : 76);
    const float logo = (kPhone ? px(76) : high) * 576 / 224;
    // a phone's top row is the logo, Players and Start: on a 16:9 screen all three are narrower, on a squarer one the logo goes
    static float four = 0;   // what the players take without gaps, as last drawn
    float bw = px(200), beside = logo + px(30), apart = px(16);
    const auto room = [&] { return wide - bw - px(14) - beside - four; };
    if (kPhone && room() < 3 * apart) bw = px(170), beside = logo + px(20);
    const bool bare = kPhone && room() < 3 * px(4);
    if (bare) beside = 0;
    if (kPhone) apart = std::clamp(room() / 3, px(2), px(16));
    const float left = wide - px(kPhone ? 0 : 40) - bw;
    if (!bare && !ffcc::skin::logo(ImGui::GetWindowDrawList(), ImVec2(at.x + px(2), at.y), logo)) {
        const auto& fonts = ImGui::GetIO().Fonts->Fonts;
        ImGui::SetCursorPosY(top + px(26));
        if (fonts.Size > 2) ImGui::PushFont(fonts[2]);
        ImGui::TextColored(C_TITLE, "Final Fantasy\nCrystal Chronicles");
        if (fonts.Size > 2) ImGui::PopFont();
    }
    if (kPhone) {   // a low screen: beside the logo, so that the lobbies are in sight
        const float x = beside;
        ImGui::SetCursorPos(ImVec2(x, top));
        ffcc::gbapreview::text(ImGui::GetStyle().Colors[ImGuiCol_Text], "Players");
        ImGui::SetCursorPos(ImVec2(x, top + px(22)));
        const float from = ImGui::GetCursorScreenPos().x;
        players_pick(S, apart);
        four = S.players_right - from - 3 * apart;
        S.players_clear = at.x + left - S.players_right;
        ImGui::SetCursorPosX(x);
        const int n = local_players(S);
        ImGui::PushFont(small_font());
        if (n > 1 && n > S.pads) ImGui::TextColored(C_DIM, "Each player needs a controller.");
        else if (S.pads) ImGui::TextColored(C_DIM, "%s", pads_line(S).c_str());
        ImGui::PopFont();
    }
    ImGui::SetCursorPos(ImVec2(left, top + px(kPhone ? 0 : 8)));
    ImGui::BeginDisabled(S.room || S.join);
    if (ffcc::skin::button(start_text(S).c_str(), ImVec2(bw, px(kPhone ? 52 : 42)), true)) S.press = PRESS_PLAY;
    ImGui::EndDisabled();
    if (news_shown(S)) {
        ImGui::SetCursorPos(ImVec2(left, top + px(56)));
        news_get(S, ImVec2(bw, px(kPhone ? 54 : 66)));
    } else if (!kPhone) {
        // the keys while playing, as the options have them
        std::vector<std::string> keys;
        if (const std::string k = option_named("options_menu"); !k.empty() && k != "off") keys.push_back((k == "Escape" ? "Esc" : k) + " options");
        if (option_named("screenshot_key") != "F11") keys.push_back("F11 full screen");
        const std::pair<const char*, const char*> uses[] = {{"screenshot_key", " screenshot"}, {"photo_mode", " photo mode"}};
        for (const auto& [name, what] : uses)
            if (const std::string k = option_named(name); !k.empty() && k != "off") keys.push_back(k + what);
        for (size_t i = 0; i < keys.size(); ++i) {
            ImGui::SetCursorPos(ImVec2(left + (bw - ImGui::CalcTextSize(keys[i].c_str()).x) / 2, top + px(58) + float(i) * px(22)));
            ImGui::TextColored(C_DIM, "%s", keys[i].c_str());
        }
    }
    ImGui::SetCursorPosY(top + high + px(kPhone ? 4 : 14));
    if (!kPhone) {
        field_label("Players");
        players_pick(S, apart);
        ImGui::SameLine(0, px(26));
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(C_DIM, "%s", pads_line(S).c_str());
        if (const int n = local_players(S); n > 1 && n > S.pads) {
            ImGui::SetCursorPosX(px(170));
            ImGui::TextColored(C_DIM, "The keyboard can be player 1, its number pad player 2.");
        }
    }
    const auto gap = [] { if (!kPhone) ImGui::Dummy(ImVec2(0, px(4))); };
    gap();
    const char* disc = getenv("FFCC_DISC");
    field_label("Your game");
    const char* called = kPhone ? getenv("FFCC_DISC_NAME") : nullptr;   // StartActivity.java
    ImGui::TextUnformatted(called && *called ? called : disc && *disc ? base_name(disc).c_str() : "(the disc given on the command line)");
    if (!kPhone && disc && *disc && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", native_path(disc).c_str());
    ImGui::SameLine(0, px(12));
    if (ImGui::GetCursorPosX() + ImGui::CalcTextSize("Verified").x < wide - px(130)) ImGui::TextColored(C_OK, "Verified");
    ImGui::SameLine(wide - px(120));
    if (ffcc::skin::button("Change...", ImVec2(px(120), 0))) S.press = PRESS_DISC;
    gap();
    save_section(S);
    gap();
    // where the logs are, the fallback named (the front door's FFCC_USER_DIR_KIND)
    const char* kind = getenv("FFCC_USER_DIR_KIND");
    if (kind && !strcmp(kind, "fallback"))
        wrapped(C_WARN, "The game's folder can't be written to, so your saves, settings and logs are in %s instead.",
                native_path(user_dir()).c_str());
    if (kPhone) {   // Android shows no app's folder: the log is shared from the strip below
        if (!S.relays.empty() && !S.room && !S.join) list_page(S);
        return;
    }
    field_label("Your files");
    const std::pair<const char*, std::string> folders[] = {{"Logs", "/logs"}, {"Screenshots", "/screenshots"}, {"Saves, settings", ""}};
    for (const auto& [name, sub] : folders) {
        if (&sub != &folders[0].second) ImGui::SameLine();
        if (ffcc::skin::button(name)) open_folder(user_dir() + sub);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", native_path(user_dir() + sub).c_str());
    }
    ImGui::SameLine();
    if (ffcc::skin::button("Report a problem")) S.press = PRESS_REPORT;
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Saves the logs as a zip and opens a GitHub issue.");
    if (S.bundle_made) report_result(S);
    ImGui::Dummy(ImVec2(0, px(4)));
    if (!S.relays.empty() && !S.room && !S.join) list_page(S);
}

// the Options page's headings: gameplay (the controls class: the host's online) first by its own, then the
// registry's groups (an unknown group gets its own heading: a new group needs no launcher code either)
std::string opt_heading(const ffcc::options::Info& o) {
    if (o.cls == "controls") return "Gameplay";
    if (o.group == "picture") return "Picture";
    if (o.group == "hud") return "HUD and menus";
    if (o.group == "controls") return kPhone ? "Overlays" : "Keys and overlays";
    if (o.group == "textures") return "Textures";
    std::string g = o.group;
    if (!g.empty()) g[0] = (char)toupper((unsigned char)g[0]);
    return g;
}

// looked for again every two seconds, so a pack put there while the launcher is open appears
const std::vector<ffcc::texpacks::Pack>& found_packs() {
    static std::vector<ffcc::texpacks::Pack> packs;
    static uint64_t at = 0;
    if (const uint64_t now = SDL_GetTicks(); !at || now - at > 2000) packs = ffcc::texpacks::find(user_dir()), at = now + 1;
    return packs;
}

void option_row(State& S, const ffcc::options::Info& o, bool tag = true) {   // tag: say which values are experimental
    const std::string v = opt_value(o), def = opt_default(o);
    const bool mod_ok = mod_found(o.needs);
    S.shown.push_back(o.name);
    ImGui::PushID(o.name.c_str());
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(g_choice.count(o.name) ? C_TITLE : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s", o.label.c_str());
    const float left = px(kPhone ? 160 : 200), wide = px(kPhone ? 190 : 250);
    ImGui::SameLine(left);
    ImGui::SetNextItemWidth(wide);
    // a path option (texture_pack): "a folder..." keeps the typed folder as the choice ("?" while empty); the
    // game gets it once it exists, the default until then (opt_value)
    const auto ch = g_choice.find(o.name);
    const bool folder = o.path && ch != g_choice.end() &&
                        std::find(o.values.begin(), o.values.end(), ch->second) == o.values.end();
    // the packs in <user>/textures by name; "on" (GCCE01) loads nothing while that folder has no pack
    const std::vector<ffcc::texpacks::Pack>* packs = o.name == "texture_pack" ? &found_packs() : nullptr;
    const bool main_pack = packs && !packs->empty() && packs->front().value == "on";
    const bool listed = folder && packs && std::any_of(packs->begin(), packs->end(), [&](const auto& p) { return p.value == ch->second; });
    const std::string preview = listed ? ffcc::texpacks::folder_name(ch->second)
                                : folder ? "a folder"
                                : packs && v == "on" && !main_pack ? "off"
                                : ffcc::options::value_text(o.name, v) + (v == def ? "  (default)" : "");
    if (o.name == "volume") {
        int n = atoi(v.c_str());
        if (ffcc::skin::slider("##v", &n, 0, 100, wide)) opt_set(o, std::to_string(n));
        ImGui::SameLine();
        ImGui::Text("%d%%", n);
    } else if (ImGui::BeginCombo("##v", preview.c_str())) {
        for (const std::string& x : o.values) {
            const bool ok = usable(o, x) && !(packs && x == "on" && !main_pack);
            const std::string label = ffcc::options::value_text(o.name, x) + (x == def && ok ? "  (default)" : "") +
                                      (ffcc::options::is_experimental(o, x) ? "  (Experimental)" : "") +
                                      (ok ? "" : packs ? "  (no pack in textures/GCCE01)" : "  (needs a mod)");
            if (ImGui::Selectable(label.c_str(), x == v && !folder, ok ? 0 : ImGuiSelectableFlags_Disabled)) opt_set(o, x);
            if (x == v && !folder) ImGui::SetItemDefaultFocus();   // by key or controller, a list starts at what is chosen
        }
        if (packs)
            for (const auto& p : *packs)
                if (p.value != "on" && ImGui::Selectable(p.name.c_str(), ch != g_choice.end() && ch->second == p.value)) opt_set(o, p.value);
        if (o.path && ImGui::Selectable("a folder...", folder && !listed) && (!folder || listed)) g_choice[o.name] = "?";
        ImGui::EndCombo();
    }
    if (packs && packs->empty() && !folder) {
        ImGui::SetCursorPosX(px(200));
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_WARN, "No texture pack found. Put one made for Dolphin (its GCCE01 folder) here:");
        ImGui::PopTextWrapPos();
        ImGui::SetCursorPosX(px(200));
        if (ffcc::skin::button("Open the folder")) open_folder(user_dir() + "/textures");
    }
    if (folder && !listed) {
        char buf[400];
        snprintf(buf, sizeof buf, "%s", ch->second == "?" ? "" : ch->second.c_str());
        ImGui::SetCursorPosX(px(200));
        ImGui::SetNextItemWidth(px(420));
        if (ImGui::InputTextWithHint("##path", "the folder's full path", buf, sizeof buf)) g_choice[o.name] = buf[0] ? buf : "?";
        if (!valid_value(o, g_choice[o.name])) {
            ImGui::SetCursorPosX(px(200));
            ImGui::TextColored(C_WARN, "No such folder: the game uses %s until it exists.", def.c_str());
        }
    }
    if (!o.desc.empty() && !(packs && packs->empty() && !folder)) {
        if (kPhone) ImGui::SameLine(left + wide + px(12));   // beside it: a low screen
        else ImGui::SetCursorPosX(left);
        if (kPhone) ImGui::PushFont(small_font());
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_DIM, "%s", o.desc.c_str());
        ImGui::PopTextWrapPos();
        if (kPhone) ImGui::PopFont();
    }
    // release 1: shipped to try, off by default. The planted control (tools/p8/launcher_tests.py):
    // FFCC_LAUNCHER_PLANT=untag:NAME draws that option without its tag (the page's judge must fail)
    const char* plant = getenv("FFCC_LAUNCHER_PLANT");
    const bool untag = plant && !strncmp(plant, "untag:", 6) && o.name == plant + 6;
    if (!o.experimental.empty() && !untag) {
        S.tagged.push_back(o.name);
    }
    if (!o.experimental.empty() && !untag && tag) {
        std::string vals;
        for (const std::string& x : o.experimental) vals += (vals.empty() ? "" : ", ") + ffcc::options::value_text(o.name, x);
        ImGui::SetCursorPosX(kPhone ? left + wide + px(12) : left);
        if (kPhone) ImGui::PushFont(small_font());
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_WARN, "Experimental: %s", vals.c_str());
        ImGui::PopTextWrapPos();
        if (kPhone) ImGui::PopFont();
    }
    if (!mod_ok) {
        ImGui::SetCursorPosX(px(200));
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_WARN, "Needs the %s scripts mod, which isn't in your mods folder.", o.needs.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::PopID();
    ImGui::Spacing();
}

void options_page(State& S) {
    S.shown.clear();
    S.tagged.clear();
    ImGui::BeginDisabled(S.room || S.join);
    ffcc::pad_nav::passed_over(true);
    if (ffcc::skin::button("Reset all to defaults")) g_choice.clear();
    ImGui::SameLine();
    ImGui::TextColored(C_DIM, "%zu changed", g_choice.size());
    if (release_number(room_release())) {
        const char* t = "Check for new versions";
        ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(t).x - ImGui::GetFrameHeight() - px(14));
        ImGui::Checkbox(t, &S.news_on);
    }
    ffcc::pad_nav::passed_over(false);
    std::vector<std::string> heads;
    for (const auto& o : g_reg)
        if (std::find(heads.begin(), heads.end(), opt_heading(o)) == heads.end()) heads.push_back(opt_heading(o));
    std::stable_sort(heads.begin(), heads.end(), [](const std::string& a, const std::string& b) {
        auto rank = [](const std::string& h) { return h == "Picture" ? 0 : h.compare(0, 8, "Gameplay") == 0 ? 3 : 1; };
        return rank(a) < rank(b);
    });
    // the planted control (tools/p8/launcher_tests.py): FFCC_LAUNCHER_PLANT=hide:NAME leaves one option off the page
    const char* plant = getenv("FFCC_LAUNCHER_PLANT");
    const std::string hide = plant && !strncmp(plant, "hide:", 5) ? plant + 5 : "";
    // folded until opened. Experimental: an option with only experimental values beside its default, and the ones few have tried
    const auto experimental = [&](const ffcc::options::Info& o) {
        if (plant && !strncmp(plant, "untag:", 6) && o.name == plant + 6) return false;   // drawn among the others, untagged
        for (const char* n : {"fxaa", "sharpen", "color_space", "gamma", "crt", "hud", "texture_dump"})
            if (o.name == n) return true;
        return !o.experimental.empty() && o.experimental.size() + 1 == o.values.size();
    };
    const auto section = [&](const std::string& h, int changed) {
        if (S.open_section == h || S.open_section == "all") ImGui::SetNextItemOpen(true);
        const bool open = ffcc::gbapreview::folding(h.c_str());
        if (changed) {   // seen while it is folded too
            const std::string n = std::to_string(changed) + " changed";
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax(), w = ImGui::CalcTextSize(n.c_str());
            ImGui::GetWindowDrawList()->AddText(ImVec2(b.x - w.x - px(12), (a.y + b.y - w.y) / 2), ImGui::GetColorU32(C_TITLE), n.c_str());
        }
        return open;
    };
    heads.push_back("Experimental");
    for (const std::string& h : heads) {
        const bool ex = h == "Experimental";
        const auto here = [&](const ffcc::options::Info& o) { return (ex ? experimental(o) : opt_heading(o) == h && !experimental(o)) && o.name != hide && o.name != "controls_layout"; };   // the Controls page's
        int n = 0, changed = 0;
        for (const auto& o : g_reg)
            if (here(o)) ++n, changed += (int)g_choice.count(o.name);
        if (!n || !section(h, changed)) continue;
        if (kPhone && h == "Overlays") {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Touch controls");
            ImGui::SameLine(px(160));
            for (const bool to : {true, false}) {
                if (ffcc::skin::radio(to ? "on  (default)" : "off", g_touch == to)) g_touch = to;
                if (to) ImGui::SameLine(0, px(20));
            }
            ImGui::SameLine(px(160 + 190 + 12));
            ImGui::TextColored(C_DIM, "Buttons on the screen while no controller is connected");
            ImGui::Spacing();
        }
        for (const auto& o : g_reg)
            if (here(o)) option_row(S, o, !ex);
    }
    const bool folders = !kPhone && section("Folders", 0);
    S.open_section.clear();
    if (folders) {
    field_label("Mods folder");
    ImGui::SetNextItemWidth(px(330));
    if (ImGui::InputTextWithHint("##mods", native_path(user_dir() + "/mods").c_str(), g_mods_buf, sizeof g_mods_buf))
        g_mods_dir = g_mods_buf;
    ImGui::SameLine();
    if (ffcc::skin::button("Open##mods")) open_folder(mods_dir());
    ImGui::SetCursorPosX(px(170));
    wrapped(C_DIM, "One sub-folder per mod, each mirroring the disc; left empty: %s, used when it exists.",
            native_path(user_dir() + "/mods").c_str());
    folder_line("Texture pack", user_dir() + "/textures/GCCE01", "Open##tex");
    ImGui::SetCursorPosX(px(170));
    wrapped(C_DIM, "One texture pack made for Dolphin goes here. More packs: a folder each beside it, chosen under Texture pack.");
    }
    ImGui::EndDisabled();
}

// ---- the GBA screens page ------------------------------------------------------------------------------
// A drawing of a GBA screen with these options, on a plain ground: plain shapes made here (no game art in the package).
// Where the game puts the screens is port/gba/pane_layout.h's.
struct Mock {
    ImDrawList* dl;
    ImVec2 at;     // the drawing's top left in the window
    float f;       // window pixels per GBA pixel
    ImVec2 p(float x, float y) const { return ImVec2(at.x + x * f, at.y + y * f); }
    void rect(float x0, float y0, float x1, float y1, ImU32 c, float round = 0) const { dl->AddRectFilled(p(x0, y0), p(x1, y1), c, round * f); }
    void frame(float x0, float y0, float x1, float y1, ImU32 c, float w) const { dl->AddRect(p(x0, y0), p(x1, y1), c, 0, 0, std::max(1.0f, w * f)); }
    void text(float x, float y, float size, ImU32 c, const char* t) const { dl->AddText(ImGui::GetFont(), size * f, p(x, y), c, t); }
};
const ImU32 kBlue = IM_COL32(64, 82, 214, 255), kRed = IM_COL32(204, 62, 48, 255);   // players 1 and 2

void mock_map(const Mock& m, float x, bool panels) {   // 160 x 128
    m.rect(x, 0, x + 160, 128, IM_COL32(0, 0, 0, panels ? 128 : 110));
    const ImU32 way = IM_COL32(206, 206, 206, panels ? 176 : 200);
    m.rect(x + 62, 20, x + 92, 108, way);
    m.rect(x + 20, 44, x + 62, 70, way);
    m.rect(x + 92, 60, x + 140, 80, way);
    m.dl->AddCircleFilled(m.p(x + 72, 66), 4 * m.f, kRed);
    m.dl->AddCircleFilled(m.p(x + 82, 66), 4 * m.f, kBlue);
    m.frame(x + 1, 1, x + 159, 127, IM_COL32(176, 180, 188, 255), 2);
}

// a GBA showing its map screen, as the options have it
void mock_gba(const Mock& m, const std::string& screens, bool stats, bool bonus_on_map, bool hearts) {
    const bool panels = screens == "panels";
    if (!panels) {
        m.rect(0, 0, 240, 160, kBlue);
        for (int i = 0; i < 20; ++i)   // the backdrop's pattern
            for (int j = 0; j < 14; ++j)
                if ((i + j) % 2) m.rect(float(i) * 12, float(j) * 12, std::min(240.0f, float(i) * 12 + 12), std::min(160.0f, float(j) * 12 + 12), IM_COL32(255, 255, 255, 18));
        m.rect(216, 146, 232, 156, IM_COL32(126, 96, 208, 255), 3);   // the "GameCube / GBA" sign
        m.rect(220, 148, 228, 154, IM_COL32(150, 214, 240, 255));
    }
    mock_map(m, 0, panels);
    if (stats || !panels) {
        const ImU32 ink = IM_COL32(60, 40, 20, 255);
        m.rect(161, 8, 239, 120, IM_COL32(244, 222, 172, 255), 3);
        m.frame(161, 8, 239, 120, kBlue, 3);
        const char* rows[4][2] = {{"STR", "40"}, {"DEF", "43"}, {"MAG", "42"}, {"Memories", ""}};
        for (int i = 0; i < 4; ++i) {
            m.text(168, 16 + 18 * float(i), 13, ink, rows[i][0]);
            m.text(216, 16 + 18 * float(i), 13, ink, rows[i][1]);
        }
        m.text(216, 92, 13, ink, "46");
    }
    if (panels && hearts) return;   // by the hearts
    const bool on_map = panels && bonus_on_map;
    const float up = on_map ? 33.0f : 0.0f;
    if (panels && !on_map) m.rect(0, 128, 160, 159, IM_COL32(0, 0, 0, 144));
    m.text(6, 128 - up, 13, IM_COL32(250, 200, 90, 255), "Bonus");
    m.text(6, 142 - up, 13, IM_COL32(255, 255, 255, 255), "Pick up money");
}

// The players' corners of the picture (portrait, name, hearts), where the game has them: x and y of its 448 lines
void preview_corners(const State& S, ImDrawList* dl, const ImVec2& at, const ImVec2& size) {
    static const ImU32 kRing[4] = {IM_COL32(104, 92, 236, 255), IM_COL32(214, 66, 40, 255), IM_COL32(58, 168, 92, 255), IM_COL32(226, 178, 44, 255)};
    const float u = size.y / 448;
    int face[4] = {2, 31, 9, 20};
    std::string name[4] = {"Player 1", "Player 2", "Player 3", "Player 4"};
    if (S.chars.newest >= 0) {   // the player's own caravan, when it has four
        int n = 0;
        const Characters::File& f = S.chars.file[S.chars.newest];
        for (const auto& c : f.member) n += c.there;
        for (int m = 0, k = 0; n >= 4 && m < ffcc::savefile::kMembers && k < 4; ++m)
            if (f.member[m].there) face[k] = f.member[m].face, name[k++] = f.member[m].name;
    }
    for (int c = 0; c < 4; ++c) {
        const bool right = c & 1;
        const float top = at.y + (c & 2 ? 351.5f * u : 0), dir = right ? -1.f : 1.f, x0 = right ? at.x + size.x : at.x;
        const ImVec2 mid(x0 + dir * 40 * u, top + 48 * u);
        dl->AddCircleFilled(mid, 25 * u, IM_COL32(236, 226, 196, 255));
        dl->AddCircle(mid, 24 * u, kRing[c], 0, std::max(1.5f, 4 * u));
        face_draw(S, dl, face[c], ImVec2(mid.x - 24 * u, mid.y - 25 * u), 48 * u);
        for (int h = 0; h < 6; ++h) {
            const float hx = x0 + dir * (86 + 19 * float(h)) * u, hy = top + 34 * u, r = 4.3f * u;
            const ImU32 red = IM_COL32(232, 92, 84, 255);
            dl->AddCircleFilled(ImVec2(hx - r * 0.85f, hy - r * 0.4f), r, red);
            dl->AddCircleFilled(ImVec2(hx + r * 0.85f, hy - r * 0.4f), r, red);
            dl->AddTriangleFilled(ImVec2(hx - r * 1.75f, hy + r * 0.1f), ImVec2(hx + r * 1.75f, hy + r * 0.1f), ImVec2(hx, hy + r * 2), red);
        }
        const float high = 12 * u;
        const ImVec2 to(x0 + dir * 74 * u, top + 58 * u);
        if (ffcc::gbapreview::font_ready()) ffcc::gbapreview::font_text(dl, name[c].c_str(), to, high, 0xFDF9EEFF, right, 1, true);
        else dl->AddText(ImGui::GetFont(), high * 1.4f, ImVec2(right ? to.x - ImGui::GetFont()->CalcTextSizeA(high * 1.4f, 1e9f, 0, name[c].c_str()).x : to.x, to.y), IM_COL32(255, 255, 255, 255), name[c].c_str());
    }
}

// The page has a tab for each way to play with others: what is chosen first there (the maps) decides which choices follow, and
// the preview shows that tab: the whole picture, and beside it a player's own screen up close.
void gba_page(State& S) {
    const ffcc::options::Info *maps = opt_find("gba_maps"), *online = opt_find("gba_online"), *screens = opt_find("gba_screens"), *stats = opt_find("gba_stats"), *bonus = opt_find("gba_bonus"), *size = opt_find("overlay_scale"),
                              *font = opt_find("gba_bonus_font"), *place = opt_find("gba_map_place"), *own = opt_find("gba_own_place"), *closed = opt_find("gba_menu_close"), *menus = opt_find("menu_view"), *hud = opt_find("hud"), *name = opt_find("gba_map_label");
    if (!maps || !online || !screens || !stats || !bonus || !size || !font || !place || !own || !menus || !name) return;
    namespace gp = ffcc::gbapreview;
    namespace lay = ffcc::panes::layout;
    characters_refresh(S);
    gp::open(S.ren, getenv("FFCC_DISC"));   // the first time: reads the game's own GBA screen for it
    if (!ImGui::BeginTabBar("gbawhere")) return;
    static const char* const kTabs[2] = {"Local", "Online"};
    for (int tab = 0; tab < 2; ++tab) {
        if (!tab_item(kTabs[tab], S.gba_tab == tab ? ImGuiTabItemFlags_SetSelected : 0)) continue;
        const ffcc::options::Info* which = tab ? online : maps;
        const std::string shown = opt_value(*which);
        const bool panels = opt_value(*screens) == "panels";
        gp::Look look;
        look.shared = shown == "shared", look.one = shown == "own", look.panels = panels, look.corner = opt_value(*screens) == "corner";
        look.stats = opt_value(*stats) != "hidden", look.bonus_on_map = opt_value(*bonus) == "map", look.hearts = opt_value(*bonus) == "hearts", look.label = opt_value(*name) == "on", look.font = opt_value(*font);
        look.top = opt_value(*place) == "top", look.middle = opt_value(*own) != "side", look.own_top = opt_value(*own) == "top", look.size = opt_value(*size) == "auto" ? 0.f : (float)atof(opt_value(*size).c_str());

        const float w = px(310), h = w * 9 / 16;
        const ImVec2 at = ImGui::GetCursorScreenPos(), to(at.x + w, at.y + h);
        ImGui::Dummy(ImVec2(w, h));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(at, to, true);
        dl->AddRectFilled(at, to, IM_COL32(58, 64, 78, 255));   // where the game would show
        preview_corners(S, dl, at, ImVec2(w, h));
        S.gba_real = gp::draw_screen(dl, at, ImVec2(w, h), look);
        const bool mock = !S.gba_real && gp::state() != gp::State::Working;   // for a moment nothing, not a drawing that is replaced
        if (mock) {
            const float f = h / 720, s = lay::scale(look.size, 1280, 720);
            if (look.shared) {
                mock_map(Mock{dl, ImVec2(at.x + w / 2 - 80 * s * f, look.top ? at.y + 4 * s * f : to.y - 132 * s * f), s * f}, 0, true);
                const char* text[4] = {"Pick up money", "Use items", "Dodge attacks", "Use items"};
                const float high = 20 * h / 448, edge = 5 * h / 448;
                for (int c = 0; c < 4; ++c) {
                    const float tw = ImGui::GetFont()->CalcTextSizeA(high, 1e9f, 0, text[c]).x;
                    dl->AddText(ImGui::GetFont(), high, ImVec2(c & 1 ? to.x - edge - tw : at.x + edge, c & 2 ? to.y - edge - high : at.y + edge), IM_COL32(255, 255, 255, 255), text[c]);
                }
            } else {
                const int lines = panels && (look.hearts || (look.bonus_on_map && !look.stats)) ? lay::kStatusH : lay::kGbaH;
                for (int c = 0; c < (look.one ? 1 : 4); ++c) {
                    float r[4];
                    const float area[4] = {0, 0, 1280, 720};
                    if (look.one && look.middle && !look.corner) lay::middle(area, s, look.own_top, lines, 0, panels && !look.stats ? lay::kStatusX : lay::kGbaW, r);
                    else lay::rect(c, 1280, 720, s, !look.corner, false, look.one, lines, true, look.one ? 0 : lines, !look.one, r);
                    mock_gba(Mock{dl, ImVec2(at.x + r[0] * f, at.y + r[1] * f), s * f}, opt_value(*screens), look.stats, look.bonus_on_map, look.hearts);
                }
            }
        }
        S.gba_rect[0] = at.x, S.gba_rect[1] = at.y, S.gba_rect[2] = w, S.gba_rect[3] = h;
        dl->PopClipRect();
        dl->AddRect(at, to, IM_COL32(255, 255, 255, 60));
        ImGui::SameLine(0, px(16));
        ImGui::BeginGroup();
        // a piece of it large enough to read: one screen, or a player's corner
        const bool map_only = !look.shared && panels && !look.stats;   // then only the map's part of the screen has something on it
        const float k = map_only && (look.bonus_on_map || look.hearts) ? px(1.1f) : px(0.88f), cw = look.shared ? px(324) : (map_only ? 160 : 240) * k, ch = look.shared ? px(130) : (map_only && (look.bonus_on_map || look.hearts) ? 128 : 160) * k;
        const ImVec2 c = ImGui::GetCursorScreenPos(), ce(c.x + cw, c.y + ch);
        ImGui::Dummy(ImVec2(cw, ch));
        dl->PushClipRect(c, ce, true);
        dl->AddRectFilled(c, ce, IM_COL32(58, 64, 78, 255));
        if (look.shared) {
            const ImVec2 big(px(1040), px(585));
            preview_corners(S, dl, c, big);
            if (!gp::draw_screen(dl, c, big, look, true) && mock) dl->AddText(ImGui::GetFont(), px(26), ImVec2(c.x + px(6), c.y + px(4)), IM_COL32(255, 255, 255, 255), "Pick up money");
        } else if (!gp::draw(dl, c, ImVec2(lay::kGbaW * k, lay::kGbaH * k), look) && mock) {
            mock_gba(Mock{dl, c, k}, opt_value(*screens), look.stats, look.bonus_on_map, look.hearts);
        }
        dl->PopClipRect();
        dl->AddRect(c, ce, IM_COL32(255, 255, 255, 60));
        ImGui::TextColored(C_DIM, look.shared ? "Player 1's corner up close" : look.one ? "Your map up close" : "Player 1's map up close");
        ImGui::BeginDisabled(S.room || S.join);
        if (!look.shared) ImGui::SameLine(0, px(20));
        ffcc::pad_nav::passed_over(true);
        const bool reset = ffcc::skin::button("Reset these to defaults");
        ffcc::pad_nav::passed_over(false);
        if (reset)
            for (const auto* o : {maps, online, screens, stats, bonus, name, place, own, font, size, closed, menus}) opt_set(*o, opt_default(*o));
        ImGui::EndGroup();
        if (hud && opt_value(*hud) != "off") wrapped(C_WARN, "The HUD option (Options page) is on: the game draws its own panels instead of the GBA screens.");

        const auto choice = [&](const char* label, const ffcc::options::Info* o, std::initializer_list<std::pair<const char*, const char*>> vals) {
            const std::string v = opt_value(*o);
            ImGui::PushID(o->name.c_str());
            field_label(label);
            bool first = true;
            for (const auto& [value, text] : vals) {
                if (!first) ImGui::SameLine();
                first = false;
                if (ffcc::skin::radio(text, v == value)) opt_set(*o, value);
            }
            ImGui::PopID();
        };
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, px(3)));   // so that the page fits the window
        if (tab) choice("Show", online, {{"own", "Only your map"}, {"shared", "One shared map"}, {"all", "Everyone's maps"}});
        else choice("Show", maps, {{"shared", "One shared map"}, {"each", "A map for each player"}});
        if (look.shared) {
            choice("Place", place, {{"bottom", "Bottom middle"}, {"top", "Top middle"}});
            choice("Bonus text", font, {{"bold", "Bold"}, {"thin", "Thin"}, {"gba", "GBA lettering"}});
        } else {
            if (look.one && !look.corner) choice("Place", own, {{"bottom", "Bottom middle"}, {"top", "Top middle"}, {"side", "By your hearts"}});
            choice("Look", screens, {{"panels", "See-through"}, {"full", "Whole GBA screen"}, {"corner", "Over the hearts"}});
            if (panels) {
                choice("Stats panel", stats, {{"shown", "Shown"}, {"hidden", "Hidden"}});
                choice("Bonus", bonus, {{"hearts", "By the hearts"}, {"map", "On the map"}, {"below", "Below the map"}});
                choice("Map's name", name, {{"on", "Shown in dungeons"}, {"off", "Hidden"}});
            }
        }
        choice("Size", size, {{"0.75", "Small"}, {"auto", "Normal"}, {"1.5", "Large"}, {"2", "Largest"}});
        choice("Menu closed", closed, {{"map", "Back to the map"}, {"stay", "Stay on that screen"}});
        if (tab) choice("Menus", menus, {{"native", "Full screen"}, {"large", "GBA screen, enlarged"}, {"off", "GBA screen"}});
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        wrapped(C_DIM, tab ? (look.one ? "Show, Place and Menus are for online play only." : "Show and Menus are for online play only.") : "Show is for local play only.");
        ImGui::EndTabItem();
    }
    S.gba_tab = -1;
    ImGui::EndTabBar();
}

void host_report(State& S, const RoomHostStatus& st) {
    heading("What was measured");
    const std::string port = S.port;
    if (st.how == "upnp" || st.how == "nat-pmp") {
        const char* via = st.how == "upnp" ? "UPnP" : "NAT-PMP";
        if (st.behind)
            mark_line(0, "Your router forwarded UDP %s (%s), but %s. Players outside can't reach that forward: they can send you "
                         "a reply code (below), or all of you can join one VPN such as Tailscale.",
                      port.c_str(), via, st.behind_why.c_str());
        else
            mark_line(1, "Your router accepted the forward of UDP %s (%s); its outside address is %s. A router's yes is not "
                         "proof: some routers accept and still drop the packets.",
                      port.c_str(), via, ip_of(st.router_ep).c_str());
    } else if (st.how == "env") {
        mark_line(2, "Test address %s (RNET_HOST_RELAY_ENDPOINT): no router asked.", st.router_ep.c_str());
    } else {
        mark_line(0, "%s Players on your network or on a VPN with you can join; for others forward UDP %s on your router "
                     "to %s, or have them send you their reply code.",
                  S.router ? "No router answered UPnP or NAT-PMP." : "You chose not to ask your router.", port.c_str(), kHere);
    }
    if (st.stun_state == "answered") {
        mark_line(st.behind ? 0 : 1, "A STUN server (%s) sees %s at %s.", st.stun_server.c_str(), kHere, st.stun_ep.c_str());
        if (ip_of(st.stun_ep) == ip_of(st.router_ep) && st.stun_ep.substr(st.stun_ep.rfind(':') + 1) != port)
            mark_line(0, "Your NAT changed the port on the way out (%s became %s): the code holds both.", port.c_str(),
                      st.stun_ep.substr(st.stun_ep.rfind(':') + 1).c_str());
    } else if (st.stun_state == "no answer") {
        mark_line(0, "The STUN server (%s) didn't answer: %s's public address is unknown.", st.stun_server.c_str(), kHere);
    } else if (st.stun_state == "asking") {
        ImGui::Text("Asking a STUN server for %s's public address", kHere);
        dots();
    }
    int outside = 0;
    for (const RoomArrival& a : st.arrivals)
        if (a.kind == JA_INTERNET && a.what == "JOIN") {
            mark_line(1, "A guest's packet arrived from %s (over the internet) after %.0f s: %s is reachable.",
                      joinaddr_text(a.from).c_str(), a.at_s, kHere);
            ++outside;
            break;
        }
    if (!outside)
        mark_line(2, "Nothing has arrived from the internet yet. No server here can test %s from outside: the first "
                     "guest's join is the test, and it shows here when it arrives.", kHere);
    int shown = 0;
    for (const RoomArrival& a : st.arrivals) {
        if (shown++ >= 5) break;
        ImGui::TextColored(C_DIM, "    %5.1f s  %s  %s (%s)", a.at_s, joinaddr_text(a.from).c_str(), a.what.c_str(), via_text(a.kind));
    }
    if (st.refused) ImGui::TextColored(C_WARN, "    %d datagrams refused (another version, the room full, not the room's protocol)", st.refused);
}

// what the host's gameplay options change for every player, by name: before the code goes out and while the room is
// open. A joiner's game shows the same list as it starts (port/p6/net.cpp host_settings_notice)
void shared_settings(State& S) {
    std::string img = controls_image();
    if (S.players > 4) {   // 5-8 seats set it themselves (port/p6/netcli.cpp)
        const size_t at = img.find("max_players=4");
        if (at != std::string::npos) img[at + 12] = '8';
    }
    std::string all;
    for (const std::string& s : ffcc::options::shared_texts(img)) all += (all.empty() ? "" : ", ") + s;
    S.shared_shown = all;
    if (!all.empty()) wrapped(C_TITLE, "Your gameplay options, changed from the original game's: %s.", all.c_str());
}

// the save's files, the last saved first; pick: 0 until another one than that is chosen, then 1-4
void file_list(const State& S, const char* id, int* pick) {
    const Characters& C = S.chars;
    std::vector<int> order;
    for (int n = 0; n < ffcc::savefile::kSaves; ++n)
        if (C.file[n].used) order.push_back(n);
    if (order.empty()) return;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return C.file[a].saved > C.file[b].saved; });
    if (*pick > 0 && !C.file[*pick - 1].used) *pick = 0;
    const int now = *pick > 0 ? *pick - 1 : order[0];
    const auto label = [&](int n) { return "File " + std::to_string(n + 1) + (C.file[n].town.empty() ? "" : ": " + C.file[n].town); };
    const auto when = [&](int n) {   // the game's clock: 40.5 MHz ticks since 2000, this PC's local time
        const time_t s = time_t(C.file[n].saved / 40500000) + 946684800;
        const tm* d = gmtime(&s);
        char b[40] = "";
        if (d) strftime(b, sizeof b, "saved %Y-%m-%d %H:%M", d);
        return std::string(b);
    };
    field_label("Save file");
    ImGui::SetNextItemWidth(px(330));
    if (!ImGui::BeginCombo(id, label(now).c_str())) return;
    for (int n : order) {
        if (ImGui::Selectable(label(n).c_str(), n == now)) *pick = n == order[0] ? 0 : n + 1;
        if (n == now) ImGui::SetItemDefaultFocus();
        const std::string at = when(n);
        ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(at.c_str()).x);
        ImGui::TextColored(C_DIM, "%s", at.c_str());
    }
    ImGui::EndCombo();
}

// the host's choice to be in the open list, before its room opens and while it waits
void list_choice(State& S) {
    if (S.relays.empty()) return;
    ImGui::SetCursorPosX(px(170));
    ImGui::Checkbox("Show this game as a lobby", &S.list_show);
    if (!S.list_show) {
        ImGui::SetCursorPosX(px(170));
        wrapped(C_DIM, "Only players you send the code to can join.");
        return;
    }
    field_label("Lobby name");
    ImGui::SetNextItemWidth(px(330));
    ImGui::InputTextWithHint("##listname", S.village_name.empty() ? "New village" : S.village_name.c_str(), S.list_name, sizeof S.list_name);
    field_label("Password");
    ImGui::SetNextItemWidth(px(330));
    ImGui::InputTextWithHint("##listpass", "none", S.list_pass, sizeof S.list_pass);
    ImGui::SetCursorPosX(px(170));
    wrapped(C_DIM, "Players who join learn %s's internet address.", kHere);
    if (!S.post) return;
    ImGui::SetCursorPosX(px(170));
    const auto& st = S.post_st;
    if (st.posted) ImGui::TextColored(C_OK, "The lobby is open.");
    else if (st.links.waiting) ImGui::TextColored(C_DIM, "Opening the lobby...");
    else if (st.links.open && st.links.why.empty()) ImGui::TextColored(C_DIM, "The lobby isn't shown now.");
    else ImGui::TextColored(C_WARN, "The lobby list can't be reached now. The code above works without it.");
}

void host_page(State& S) {
    if (!S.room) {
        // the host's own save, the one single player uses; a separate online card is an advanced option below.
        // A shared village (port/p6/saves.h) stays a choice of the command line
        characters_refresh(S);
        if (S.saves == 1 || S.online_card || S.visit_save[0]) {
            field_label("Save");
            ImGui::TextUnformatted(S.saves == 1 ? "A shared village" : S.online_card ? "My online card" : S.visit_save);
        } else {
            const int n = S.visit_into > 0 ? S.visit_into - 1 : S.chars.newest;
            if (n < 0) {
                field_label("Save file");
                ImGui::TextUnformatted("None yet: start a new game");
            } else {
                file_list(S, "##into", &S.visit_into);
                S.village_name = S.chars.file[n].town;
                if (S.faces && S.chars.file[n].used && !S.chars.file[n].faces.empty()) {
                    ImGui::SetCursorPosX(px(170));
                    int k = 0;
                    for (int f : S.chars.file[n].faces) face_image(S, f, px(36), lobby_motion(false, 0, k++).up);   // who is in that save
                    ImGui::NewLine();
                }
            }
            ImGui::SetCursorPosX(px(170));
            save_picker(S, kPhone ? "a .gci or .raw file" : "or drop a .gci or .raw file here");
            save_answer(S);
        }
        list_choice(S);
        ImGui::SetCursorPosX(px(170));
        ImGui::Checkbox("Ask my router to open the port (UPnP / NAT-PMP)", &S.router);
        if (S.open_advanced) ImGui::SetNextItemOpen(true), S.open_advanced = false;
        if (ffcc::gbapreview::folding("Advanced")) {
            field_label("Input delay");
            ImGui::SetNextItemWidth(px(260));
            {
                const char* items = "Automatic\0000 frames\0001 frame\0002 frames\0003 frames\0"
                                    "4 frames\0005 frames\0006 frames\0007 frames\0008 frames\0";
                int d = S.delay + 1;
                if (ImGui::Combo("##delay", &d, items)) S.delay = d - 1;
            }
            field_label("Port (UDP)");
            ImGui::SetNextItemWidth(px(120));
            ImGui::InputText("##port", S.port, sizeof S.port, ImGuiInputTextFlags_CharsDecimal);
            // four seats, always; 5-8 stay experimental
            ImGui::SetCursorPosX(px(170));
            bool eight = S.players > 4;
            if (ImGui::Checkbox("Room for up to 8 players (Experimental)", &eight)) S.players = eight ? 8 : 4;
            if (eight) {
                ImGui::SetCursorPosX(px(170));
                ImGui::PushTextWrapPos(0);
                ImGui::TextColored(C_WARN, "More than 4 players works, but is less tested. Players 5-8 play on the second GBA link; "
                                           "every player uses this package's 5-8 player scripts.");
                ImGui::PopTextWrapPos();
            }
            ImGui::SetCursorPosX(px(170));
            ImGui::Checkbox("Use a separate online card instead of my save", &S.online_card);
            ImGui::SetCursorPosX(px(170));
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(C_DIM, "Online sessions then play and save there; your single-player save is left alone.");
            ImGui::PopTextWrapPos();
        }
        ImGui::Spacing();
        wrapped(C_DIM, "Set by you for everyone: the gameplay options.");
        wrapped(C_DIM, "Set by each player for themselves: picture, sound, controls and GBA screens.");
        shared_settings(S);
        return;
    }
    RoomHostStatus st;
    room_host_status(S.room, &st);
    if (st.state == RoomHostStatus::OPENING) {
        ImGui::Spacing();
        ImGui::Text("%s UDP port %s (%s)", S.router ? "Asking your router to open" : "Opening", S.port, st.stage.c_str());
        dots();
        return;
    }
    if (st.state == RoomHostStatus::OPEN || st.state == RoomHostStatus::STARTING || st.state == RoomHostStatus::STARTED) {
        if (st.code.empty()) {
            ImGui::Text("Measuring %s's addresses", kHere);
            dots();
            return;
        }
        heading("Your join code");
        code_text(st.code);
        if (ffcc::skin::button("Copy")) SDL_SetClipboardText(st.code.c_str());
        ImGui::TextColored(C_DIM, "Send it to the other players. It holds your addresses.");
#ifdef _WIN32
        ImGui::TextColored(C_DIM, "If Windows asks whether the game may use the network, allow it (private and public).");
#endif
        heading("Village:", S.village_name.empty() ? "New village" : S.village_name.c_str());
        heading("Players");
        for (int p = 0; p < std::max(S.players <= 4 ? S.players : 4, (int)st.guests.size() + 1); p++) {
            const bool in = p <= (int)st.guests.size();
            const RoomGuest* g = in && p ? &st.guests[p - 1] : nullptr;
            player_line(S, p, {in, !p, !p, g && g->visits, g ? g->face : st.face, g ? g->ping : -1, g ? g->name : st.name});
        }
        if (st.state != RoomHostStatus::OPEN) ImGui::TextColored(C_OK, "Starting the game with %d players...", st.seats);
        else if ((int)st.guests.size() + 1 >= S.players) ImGui::TextColored(C_OK, "The game is full: starting...");
        else
            ImGui::TextColored(st.guests.empty() ? C_DIM : C_TITLE, "%s",
                               st.guests.empty() ? "Waiting for the first player." : "Press Start now to play with the players who are in.");
        if (!S.knock.text.empty()) wrapped(C_WARN, "%s", S.knock.text.c_str());
        shared_settings(S);
        ImGui::Spacing();
        list_choice(S);
        ImGui::Spacing();
        if (!ffcc::gbapreview::folding("A player can't reach you?")) return;
        wrapped(C_DIM, "Their launcher shows a reply code after a few seconds. Paste it here.");
        ImGui::SetNextItemWidth(px(330));
        ImGui::InputTextWithHint("##reply", "FFR-...", S.reply, sizeof S.reply, ImGuiInputTextFlags_CharsUppercase);
        ImGui::SameLine();
        if (ffcc::skin::button("Paste##r")) {
            if (char* t = SDL_GetClipboardText()) {
                snprintf(S.reply, sizeof S.reply, "%s", t);
                SDL_free(t);
            }
        }
        ImGui::SameLine();
        if (ffcc::skin::button("Send toward them")) punch(S);
        if (!st.punching.empty()) {
            std::string to;
            for (const JoinAddr& a : st.punching) to += (to.empty() ? "" : ", ") + joinaddr_text(a);
            ImGui::TextColored(C_DIM, "Sending toward %s (for a minute)", to.c_str());
        }
        host_report(S, st);
    }
}

// whose save a guest plays in: the first thing on the Join side
void join_as(State& S) {
    characters_refresh(S);
    ImGui::BeginDisabled(S.join || list_asking(S));
    if (S.bring_auto) S.bring = S.chars.staying.on || visitor(S);
    field_label("Play as");
    if (ffcc::skin::radio("My own character", S.bring)) S.bring = true, S.bring_auto = false;
    ImGui::SameLine(0, px(20));
    if (ffcc::skin::radio("A character from the host's save", !S.bring)) S.bring = false, S.bring_auto = false;
    if (!S.bring) {
        ImGui::SetCursorPosX(px(170));
        wrapped(C_DIM, "Your own save isn't touched.");
        ImGui::EndDisabled();
        return;
    }
    const Characters& C = S.chars;
    if (C.staying.on) {
        field_label("Character");
        ImGui::TextColored(C_TITLE, "%s", C.staying.name.empty() ? "the one visiting now" : C.staying.name.c_str());
        ImGui::SetCursorPosX(px(170));
        wrapped(C_DIM, "Still in a host's village: join that host again and it comes home after the session.");
    } else {
        int files = 0;
        for (const auto& f : C.file) files += f.used;
        if (files > 1) {
            file_list(S, "##vfile", &S.visit_file);
        } else {
            S.visit_file = 0;
        }
        const Characters::One* who = visitor(S);
        const Characters::File* f = visit_source(S);
        const float side = S.faces ? px(32) : ImGui::GetTextLineHeight(), gap = S.faces ? px(8) : 0;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, std::max(ImGui::GetStyle().FramePadding.y, (side + px(4) - ImGui::GetTextLineHeight()) / 2)));
        field_label("Character");
        // a character: its portrait, then its name, in the box as in the open list
        const auto draw = [&](ImDrawList* dl, const Characters::One* c, const std::string& text, ImVec2 at, float high) {
            if (c) face_draw(S, dl, c->face, ImVec2(at.x, at.y + (high - side) / 2), side);
            dl->AddText(ImVec2(at.x + (S.faces && c ? side + gap : 0), at.y + (high - ImGui::GetTextLineHeight()) / 2),
                        ImGui::GetColorU32(ImGuiCol_Text), text.c_str());
        };
        if (!f) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(C_WARN, "%s", C.why.c_str());
            ImGui::PopTextWrapPos();
        } else {
            const ImVec2 box = ImGui::GetCursorScreenPos();
            const float high = ImGui::GetFrameHeight(), left = ImGui::GetStyle().FramePadding.x;
            ImDrawList* page = ImGui::GetWindowDrawList();
            ImGui::SetNextItemWidth(px(330));
            const bool open = ImGui::BeginCombo("##vmember", "", ImGuiComboFlags_HeightLargest);
            draw(page, who, who ? who->name : "none can visit now", ImVec2(box.x + left, box.y), high);
            if (open) {
                for (int m = 0; m < ffcc::savefile::kMembers; ++m) {
                    const Characters::One& c = f->member[m];
                    if (!c.there) continue;
                    const ImVec2 at = ImGui::GetCursorScreenPos();
                    ImGui::BeginDisabled(!c.why.empty());
                    if (ImGui::Selectable(("##m" + std::to_string(m)).c_str(), m == S.visit_member, 0, ImVec2(0, side + px(4)))) S.visit_member = m;
                    if (m == S.visit_member) ImGui::SetItemDefaultFocus();
                    draw(ImGui::GetWindowDrawList(), &c, c.name + (c.why.empty() ? "" : "  (" + c.why + ")"), at, side + px(4));
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
        }
        ImGui::PopStyleVar();
    }
    ImGui::SetCursorPosX(px(170));
    wrapped(C_DIM, "It comes home after the session with what it had at the host's last save in the game.");
    ImGui::EndDisabled();
}

// where a version is downloaded: a release's own page by its name ("1.0"), else the list of them
std::string release_page(const std::string& name) {
    return "https://github.com/" FFCC_PUBLIC_REPO "/releases" + (release_number(name) ? "/tag/v" + name : std::string());
}

// ---- a newer release: the launcher asks GitHub which is the newest, and says so when it isn't this one ----------
std::string news_version(const State& S) {   // "" none
    const std::string mine = room_release(), a = S.news_on ? S.latest : "", b = release_newer(S.friends, a) ? S.friends : a;
    return release_number(mine) && release_newer(b, mine) ? b : "";
}
bool news_shown(const State& S) { return S.update || !news_version(S).empty(); }

bool theirs() {   // RecompLauncher keeps its own installs up to date
    const char* r = getenv("RECOMPLAUNCHER");
    return r && *r;
}
// The front door swaps the files: without it (it names the user folder's kind), or when it has just put the old version
// back, there is only the download page
bool can_update() { return getenv("FFCC_USER_DIR_KIND") && !theirs() && !getenv("FFCC_UPDATE_FAILED"); }

void release_open(State& S, const std::string& name) {   // a scripted launcher opens nothing: its report has the address
    S.update_page = release_page(name);
    if (!getenv("FFCC_LAUNCHER_TEST")) SDL_OpenURL(S.update_page.c_str());
}

void update_start(State& S) {
    if (S.update || !can_update()) return;
    S.error.clear(), S.update_page.clear();
    S.update_held = false, S.update_st = {};
    S.update = ffcc::updater::start(room_release(), S.update_was);
    S.update_was.reset();
}

void update_cancel(State& S) {
    if (!S.update) return;
    ffcc::updater::cancel(S.update);
    S.update_was = std::move(S.update);   // its thread ends by itself, and takes its files along
    S.update_st = {ffcc::updater::Status::CANCELLED};
}

void update_pump(State& S) {
    using ffcc::updater::Status;
    if (!S.update) return;
    S.update_st = ffcc::updater::status(S.update);
    if (S.update_st.state == Status::READY) {
        S.update_held = S.room || S.join || S.ra || S.imp.state == "ask" || list_asking(S);
        if (!S.update_held) S.result = "update";
    } else if (S.update_st.state == Status::FAILED && ffcc::updater::finished(S.update, 0)) {
        S.error = S.update_st.why;
        fprintf(stderr, "[launcher] update: %s (%s)\n", S.update_st.why.c_str(), S.update_st.detail.c_str());
        if (S.update_st.page) release_open(S, S.update_st.version.empty() ? news_version(S) : S.update_st.version);
        S.update.reset();
    }
}

void news_pump(State& S) {
    if (S.news) {
        std::lock_guard lock(S.news->m);
        if (S.news->done && !S.news->version.empty()) {
            S.latest = S.news->version;
            g_set["latest"] = S.latest, g_set["latest_at"] = std::to_string((long long)time(nullptr));
            S.news->version.clear();
        }
        if (!S.news->done || SDL_GetTicks() - S.news_at < 3600 * 1000) return;
    }
    if (!S.news_on || !release_number(room_release())) return;
    const char* url = getenv("FFCC_UPDATE_URL");   // the tests' own server; a scripted launcher never asks the real one
    if (!url && getenv("FFCC_LAUNCHER_TEST")) return;
    const long long ago = (long long)time(nullptr) - atoll(ini_get("latest_at", "0").c_str());
    if (!url && ago >= 0 && ago < 600) return;   // a player who starts it again and again (GitHub answers 60 times an hour)
    S.news = std::make_shared<State::News>();
    S.news_at = SDL_GetTicks();
    http_request_async(url ? url : "https://api.github.com/repos/" FFCC_PUBLIC_REPO "/releases/latest", "", "", "ffcc-pc/" + room_release(), [n = S.news](HttpResult r) {
        // "tag_name":"v1.4": inside another string of the answer its quotes would carry backslashes
        std::string v;
        size_t at = r.status == 200 ? r.body.find("\"tag_name\":") : std::string::npos;
        if (at != std::string::npos && (at = r.body.find('"', at + 11)) != std::string::npos) v = r.body.substr(at + 1, std::min<size_t>(r.body.find('"', at + 1) - at - 1, 24));
        if (!v.empty() && v[0] == 'v') v.erase(0, 1);
        if (r.status != 200) fprintf(stderr, "[online] the newest version isn't known: %s\n", r.status ? ("HTTP " + std::to_string(r.status)).c_str() : r.error.c_str());
        std::lock_guard lock(n->m);
        n->done = true;
        if (release_number(v)) n->version = v;
    });
}

void news_get(State& S, ImVec2 size) {   // one button; on one line without a size
    const bool two = size.x > 0;
    if (S.update) {
        const std::string how = S.update_held ? "Restart to update" : "Updating  " + std::to_string(S.update_st.percent) + "%";
        const char* then = S.update_held ? nullptr : "Cancel";
        if (!two) size = ImVec2(px(230), px(34));   // (as wide at every percentage)
        if (ffcc::skin::news((two || !then ? how : how + "   " + then).c_str(), two ? then : nullptr, size, true, S.update_held ? -1 : float(S.update_st.percent) / 100))
            S.press = S.update_held ? PRESS_UPDATE_NOW : PRESS_UPDATE_CANCEL;
        return;
    }
    const std::string v = news_version(S);
    if (can_update()) {
        if (ffcc::skin::news(("Update to " + v).c_str(), nullptr, size, true)) S.press = PRESS_UPDATE;
        return;
    }
    const std::string out = "Version " + v + " is out!", then = theirs() ? "In RecompLauncher" : "Download";
    if (ffcc::skin::news(two ? out.c_str() : (out + "  " + (theirs() ? "Update in RecompLauncher" : "Download")).c_str(), two ? then.c_str() : nullptr, size, !theirs()))
        release_open(S, v);
}

// the sheet's lowest line: this version on the Play page (which has the newer one under Start game), a newer one on the others
bool has_strip(const State& S) { return S.tab == TAB_PLAY || news_shown(S); }
void strip(State& S, bool buttons) {
    if (!has_strip(S)) return;
    ImGui::SetCursorPos(ImVec2(px(S.tab == TAB_PLAY ? 2 : 8), ImGui::GetWindowHeight() - px(buttons || (kPhone && S.tab == TAB_PLAY) ? 38 : 32)));
    ImGui::AlignTextToFramePadding();
    if (S.tab != TAB_PLAY) {
        news_get(S, ImVec2(0, 0));
        return;
    }
    ImGui::TextColored(C_DIM, "Version %s", room_release().c_str());
    if (kPhone) {   // the log goes where the player sends it
        ImGui::SetCursorPos(ImVec2(px(18) + ImGui::GetItemRectSize().x, ImGui::GetWindowHeight() - px(38)));
        if (ffcc::skin::button("Share the log", ImVec2(px(130), px(32)))) SDL_SendAndroidMessage(MSG_SHARE, 0);
    }
    if (buttons || S.relays.empty()) return;   // under the lobbies: the way to one's own
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - px(170), ImGui::GetWindowHeight() - px(38)));
    if (ffcc::skin::button("Create a lobby", ImVec2(px(150), px(32)), true)) S.want_tab = TAB_ONLINE, S.mode = 0;
}

std::string open_for(long long since) {
    const long long m = std::max(0LL, (long long)time(nullptr) - since) / 60;
    return m < 1 ? "just now" : m < 60 ? std::to_string(m) + " min" : std::to_string(m / 60) + " h " + std::to_string(m % 60) + " min";
}

// a post's gameplay options, as this program knows them: names and values of its own registry only
std::string list_options(const std::string& image) {
    std::string known, all;
    for (const auto& [name, value] : parse_image(image)) {
        const ffcc::options::Info* o = opt_find(name);
        if (o && !o->path && std::find(o->values.begin(), o->values.end(), value) != o->values.end()) known += (known.empty() ? "" : ",") + name + "=" + value;
    }
    if (known.empty()) return "";
    for (const std::string& s : ffcc::options::shared_texts(known)) all += (all.empty() ? "" : ", ") + s;
    return all;
}

void list_page(State& S) {
    heading("Lobbies");
    S.list_seen = SDL_GetTicks() / 1000.0;
    const bool busy = S.join || list_asking(S);
    // the page asks for it as it opens; from then on the relays send every change and a lost link is opened again
    if (!S.list && S.press == PRESS_NONE) S.press = PRESS_LIST;
    const auto links = S.list ? S.list->links() : ffcc::gamelist::Links{};
    const std::string mine = room_version(), mine_release = room_release();
    if (list_asking(S)) {
        ImGui::Text("Asking %s", S.list_host.c_str());
        dots();
    } else if (S.list && !S.list->loading() && !links.open && !links.waiting) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(C_WARN, "The lobbies can't be reached now.");
        ImGui::SameLine();
        if (ffcc::skin::button("Try again")) S.press = PRESS_LIST;
    } else if (!S.list || S.list->loading()) {
        ImGui::TextColored(C_DIM, "Looking");
        dots();
    } else if (S.games.empty()) {
        ImGui::TextColored(C_DIM, "No lobbies right now.");
    }
    if (S.games.empty()) return;
    const float side = S.faces ? px(32) : 0, row = std::max(ImGui::GetFrameHeight(), side) + 2 * ImGui::GetStyle().CellPadding.y;
    // (a phone's page scrolls as one: no list with a scrollbar of its own in it)
    if (!ImGui::BeginTable("games", 5, (kPhone ? 0 : ImGuiTableFlags_ScrollY) | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp,
                           ImVec2(0, kPhone ? 0 : std::max(ImGui::GetContentRegionAvail().y - (S.list_locked.empty() ? 0 : px(40)), row * (S.tab == TAB_PLAY ? 2 : 4)))))   // all the page has left
        return;
    if (!kPhone) ImGui::TableSetupScrollFreeze(0, S.tab == TAB_PLAY ? 0 : 1);
    float wide = ImGui::CalcTextSize("Lobby").x;   // the first column: as wide as the longest name (26 letters at most)
    for (const auto& g : S.games) wide = std::max(wide, ImGui::CalcTextSize(g.name.c_str()).x + (g.locked ? px(16) : 0));
    constexpr bool kPlayersFirst = true;
    const float faces = S.faces ? 4 * side + px(24) : px(80);
    const auto lobby = [&] { ImGui::TableSetupColumn("Lobby", ImGuiTableColumnFlags_WidthFixed, wide + px(24)); };
    if (!kPlayersFirst) lobby();
    ImGui::TableSetupColumn("Players", ImGuiTableColumnFlags_WidthFixed, faces);
    if (kPlayersFirst) lobby();
    static const struct { const char* name; float weight; } kColumns[] = {{"Status", 1.2f}, {"Version", 1.2f}, {"##join", 0.8f}};
    for (const auto& c : kColumns) ImGui::TableSetupColumn(c.name, ImGuiTableColumnFlags_WidthStretch, c.weight);
    if (S.tab != TAB_PLAY) ImGui::TableNextRow(ImGuiTableRowFlags_Headers, ImGui::GetFrameHeight());   // (little room there)
    for (int c = 0; c < ImGui::TableGetColumnCount() && S.tab != TAB_PLAY; ++c) {
        if (!ImGui::TableSetColumnIndex(c) || ImGui::TableGetColumnName(c)[0] == '#') continue;
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + px(2));
        ffcc::gbapreview::text(C_TITLE, ImGui::TableGetColumnName(c));
    }
    S.list_rows = 0;
    for (size_t i = 0; i < S.games.size(); ++i) {
        const auto& g = S.games[i];
        const bool same = g.version == mine, can = same && !g.playing;
        ImGui::PushID((int)i);
        ImGui::TableNextRow(0, side);
        S.list_rows += ImGui::GetCursorScreenPos().y + side <= ImGui::GetWindowDrawList()->GetClipRectMax().y;
        const float down = std::max(0.f, (side - ImGui::GetFrameHeight()) / 2);   // text and button beside a taller picture
        ImGui::BeginDisabled(!can || busy);
        auto cell = [&](const std::string& t) {
            ImGui::TableNextColumn();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + down);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(t.c_str());
        };
        ImGui::TableSetColumnIndex(kPlayersFirst ? 1 : 0);
        {
            const float y = ImGui::GetCursorPosY();
            ImGui::SetCursorPosY(y + down + ImGui::GetStyle().FramePadding.y);
            if (g.locked) {
                padlock();
                ImGui::SetCursorPosY(y + down + ImGui::GetStyle().FramePadding.y);
            }
            ImGui::TextUnformatted(g.name.c_str());   // anyone's text: the game's lettering lacks some of its characters
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            const std::string o = list_options(g.options);
            ImGui::SetTooltip("%s%s", g.locked ? "Needs a password. " : "",
                              o.empty() ? "The original game's gameplay settings" : ("Gameplay settings: " + o).c_str());
        }
        ImGui::TableSetColumnIndex(kPlayersFirst ? 0 : 1);
        if (!S.faces || g.seats > 4) {   // no disc image to take the portraits from, or more players than there is room for
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + down);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%d of %d", g.players, g.seats);
        } else {
            const float y = ImGui::GetCursorPosY();
            for (int f = 0; f < std::min(g.seats, 4); ++f) {   // the host first; a free place is a faint ring
                if (f) ImGui::SameLine(0, px(1));
                ImGui::SetCursorPosY(y);
                if (f < g.players) {
                    const Motion m = lobby_motion(g.playing, (int)i, f);
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    face_draw(S, ImGui::GetWindowDrawList(), f < (int)g.faces.size() ? g.faces[f] : ffcc::portrait::kUnknown, ImVec2(p.x, p.y - m.up), side, m.lean);
                    ImGui::Dummy(ImVec2(side, side));
                } else {
                    slot_ring(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), side, false);
                    ImGui::Dummy(ImVec2(side, side));
                }
            }
        }
        ImGui::TableSetColumnIndex(1);
        cell(g.playing ? "Playing" : "Open");
        if (same) {
            cell(g.release);
        } else {   // another version: its name opens the releases page
            ImGui::EndDisabled();
            cell("");
            ImGui::SameLine(0, 0);
            if (ImGui::TextLink(g.release.c_str())) SDL_OpenURL(release_page(g.release).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open this version's download page");
            ImGui::BeginDisabled(!can || busy);
        }
        ImGui::TableNextColumn();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + down);
        if (can && ffcc::skin::button("Join!", ImVec2(0, 0), true)) S.list_pick = g.id, S.press = PRESS_LIST_JOIN;
        if (can && ImGui::IsItemHovered()) ImGui::SetTooltip("The host learns your internet address.");
        ImGui::EndDisabled();
        if (!same && can_update() && release_number(mine_release) && release_number(g.release) && release_newer(g.release, mine_release)) {
            ImGui::BeginDisabled(busy || S.update);
            if (ffcc::skin::button("Update", ImVec2(0, 0), true)) S.press = PRESS_UPDATE;
            ImGui::EndDisabled();
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
    if (S.list_locked.empty() || busy) return;
    const auto it = std::find_if(S.games.begin(), S.games.end(), [&](const auto& g) { return g.id == S.list_locked && !g.playing; });
    if (it == S.games.end()) {   // it started or went away
        S.list_locked.clear();
        return;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(C_TITLE, "Password for %s", it->name.c_str());
    ImGui::SameLine();
    ImGui::SetNextItemWidth(px(200));
    if (S.list_focus) ImGui::SetKeyboardFocusHere();
    S.list_focus = false;
    bool go = ImGui::InputText("##guestpass", S.guest_pass, sizeof S.guest_pass, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    go |= ffcc::skin::button("Join!##locked", ImVec2(0, 0), true);
    ImGui::SameLine();
    if (ffcc::skin::button("Cancel##locked")) S.list_locked.clear();
    else if (go && S.guest_pass[0]) S.list_pick = S.list_locked, S.press = PRESS_LIST_JOIN;
}

void join_room(State& S, const RoomJoinStatus& st);

void join_page(State& S) {
    if (S.join) {
        RoomJoinStatus st;
        room_join_status(S.join, &st);
        if (st.state == RoomJoinStatus::SEATED || st.state == RoomJoinStatus::GO) {
            join_room(S, st);
            return;
        }
    }
    join_as(S);
    field_label("Join code");
    ImGui::BeginDisabled(S.join || list_asking(S));
    ImGui::SetNextItemWidth(px(330));
    bool go = ImGui::InputTextWithHint("##code", "FFC-...  from the host", S.code, sizeof S.code, ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ffcc::skin::button("Paste")) {
        if (char* t = SDL_GetClipboardText()) {
            snprintf(S.code, sizeof S.code, "%s", t);
            SDL_free(t);
        }
    }
    if (S.code[0]) {
        ImGui::SameLine();
        go |= ffcc::skin::button("Join!##code", ImVec2(0, 0), true);
        if (go) S.press = PRESS_JOIN;
    }
    ImGui::EndDisabled();
    if (!S.join) {
        if (!S.error.empty()) {
            ImGui::SetCursorPosX(px(170));
            wrapped(C_BAD, "%s", S.error.c_str());
        }
        if (!S.relays.empty()) list_page(S);
        return;
    }
    ImGui::Spacing();
    RoomJoinStatus st;
    room_join_status(S.join, &st);
    if (st.state == RoomJoinStatus::SEARCHING) {
        ImGui::Text("Looking for the host (%.0f s)", st.searching_s);
        dots();
        if (S.list_joined) {   // the list has passed the reply code on already
            if (st.searching_s > kNoWaySays) wrapped(C_WARN, "%s", kNoWay);
            return;
        }
        if (st.searching_s > 5) {
            ImGui::Spacing();
            mark_line(0, "Not found yet. If the host's PC can't be reached, send the host your reply code: their launcher then "
                         "sends toward you, which gets through many home routers.");
            code_text(st.reply_code);
            if (ffcc::skin::button("Copy")) SDL_SetClipboardText(st.reply_code.c_str());
            if (st.searching_s > kNoWayEnds) wrapped(C_WARN, "%s", kNoWay);
        }
        if (!st.stun_ep.empty()) ImGui::TextColored(C_DIM, "A STUN server sees %s at %s.", kHere, st.stun_ep.c_str());
        if (st.punched) mark_line(1, "The host's packets reached %s: trying the address they came from.", kHere);
    }
}

// a guest in the room: who is in
void join_room(State& S, const RoomJoinStatus& st) {
    heading("Village:", st.village_name.c_str());
    heading("Players");
    for (int p = 0; p < std::max(std::min(st.players, 4), st.here); ++p) {
        const bool in = p < st.here;
        const size_t n = size_t(p);
        player_line(S, p, {in, p == st.seat, !p, n < st.visiting.size() && st.visiting[n] == '1', n < st.faces.size() ? st.faces[n] : -1,
                           n < st.pings.size() ? st.pings[n] : -1, n < st.names.size() ? st.names[n] : ""});
    }
    ImGui::Spacing();
    if (st.state == RoomJoinStatus::GO) {
        ImGui::TextColored(C_OK, "Starting the game...");
    } else {
        ImGui::TextUnformatted("Waiting for the host to start the game");
        dots();
    }
}

void online_page(State& S) {
    ImGui::BeginDisabled(S.room || S.join || list_asking(S));
    if (ffcc::gbapreview::radio("Host a game", S.mode == 0)) S.mode = 0;
    ImGui::SameLine(0, px(30));
    if (ffcc::gbapreview::radio("Join a game", S.mode == 1)) S.mode = 1;
    ImGui::EndDisabled();
    ImGui::Spacing();
    if (S.mode == 0) host_page(S);
    else join_page(S);
}

// ---- the Achievements page -------------------------------------------------------
void ra_signin_start(State& S) {
    if (S.ra || !S.ra_user[0] || !S.ra_pass[0]) return;
    S.ra = std::make_unique<RaSignIn>();
    RaSignIn* r = S.ra.get();
    const std::string user = S.ra_user;
    std::string pass = S.ra_pass;
    memset(S.ra_pass, 0, sizeof S.ra_pass);   // the password goes with this one request, nowhere else
    S.ra_msg = "Signing in" ;
    r->t = std::thread([r, user, pass]() mutable {
        r->ok = achievements_sign_in(user, pass, &r->out);
        std::fill(pass.begin(), pass.end(), '\0');
        r->done = true;
    });
}

void ra_signin_take(State& S) {   // the UI thread: a finished sign-in's answer kept (the name and token, never the password)
    if (!S.ra || !S.ra->done) return;
    S.ra->t.join();
    if (S.ra->ok && achievements_remember(S.ra->out)) {
        S.ra_ok = 1;
        S.ra_msg = "Signed in as " + S.ra->out.display_name + ".";
    } else {
        S.ra_ok = 0;
        S.ra_msg = S.ra->ok ? "Signed in, but the settings file could not be written." : "Not signed in: " + S.ra->out.error;
    }
    S.ra.reset();
}

void achievements_page(State& S) {
    heading("RetroAchievements");
    wrapped(C_DIM, "Casual mode only. Your password is sent once, to RetroAchievements, and never kept.");
    ImGui::Dummy(ImVec2(0, px(6)));
    const std::string user = achievements_signed_in_user();
    if (!user.empty()) {
        mark_line(1, "Signed in as %s.", user.c_str());
        bool on = achievements_enabled_ini();
        if (ImGui::Checkbox("Achievements on", &on)) achievements_set_enabled_ini(on);
        if (ffcc::skin::button("Sign out")) S.press = PRESS_RA_SIGNOUT;
    } else {
        field_label("Name");
        ImGui::SetNextItemWidth(px(300));
        ImGui::InputText("##ra_user", S.ra_user, sizeof S.ra_user);
        field_label("Password");
        ImGui::SetNextItemWidth(px(300));
        ImGui::InputText("##ra_pass", S.ra_pass, sizeof S.ra_pass, ImGuiInputTextFlags_Password);
        ImGui::BeginDisabled(S.ra != nullptr || !S.ra_user[0] || !S.ra_pass[0]);
        if (ffcc::skin::button("Sign in")) S.press = PRESS_RA_SIGNIN;
        ImGui::EndDisabled();
    }
    if (S.ra) {
        mark_line(2, "%s", S.ra_msg.c_str());
        dots();
    } else if (!S.ra_msg.empty()) {
        mark_line(S.ra_ok == 1 ? 1 : -1, "%s", S.ra_msg.c_str());
    }
}

bool can_cancel(const State& S) { return S.room || S.join || list_asking(S); }
bool has_footer(const State& S) { return S.tab == TAB_PLAY ? can_cancel(S) : S.tab != TAB_ONLINE && S.tab != TAB_GBA ? true : S.tab == TAB_GBA || S.mode == 0 || can_cancel(S); }

// why joining failed stands under the code's field (join_page), everything else above the page's buttons
bool error_at_code(const State& S) { return S.tab == TAB_ONLINE && S.mode == 1 && !S.room && !S.join; }
bool foot_error(const State& S) { return !S.error.empty() && !error_at_code(S); }

void footer(State& S) {
    const float h = ImGui::GetWindowHeight(), bw = px(150), high = px(kPhone ? 40 : 32);
    const bool buttons = has_footer(S);
    if (foot_error(S)) {
        ImGui::SetCursorPosY(h - px(buttons ? 92 : has_strip(S) ? 76 : 42));
        wrapped(C_BAD, "%s", S.error.c_str());
    }
    strip(S, buttons);
    if (!buttons) return;
    ImGui::SetCursorPosY(h - px(52));
    ImGui::Separator();
    const bool online = S.tab == TAB_ONLINE || S.room || S.join, cancel = can_cancel(S), act = !online || !cancel || S.room;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - (act && cancel ? 2 : 1) * bw - px(act && cancel ? 30 : 20));
    if (!online) {
        if (ffcc::skin::button(start_text(S).c_str(), ImVec2(bw, high), true)) S.press = PRESS_PLAY;
    } else if (S.room) {
        RoomHostStatus hs{};
        room_host_status(S.room, &hs);
        ImGui::BeginDisabled(hs.state != RoomHostStatus::OPEN || hs.guests.empty());
        if (ffcc::skin::button("Start now", ImVec2(bw, high), true)) S.press = PRESS_START;
        ImGui::EndDisabled();
    } else if (act) {
        if (ffcc::skin::button("Host", ImVec2(bw, high), true)) S.press = PRESS_HOST;
    }
    if (!cancel) return;
    if (act) ImGui::SameLine(0, px(10));
    if (ffcc::skin::button("Cancel", ImVec2(bw, high))) S.press = PRESS_CANCEL;
}

// ---- a phone (port/phone.h) -----------------------------------------------------------------------------
int g_preview[3] = {};   // FFCC_LAUNCHER_PHONE: width, height, the camera's hole

void phone_edges(SDL_Window* win, float wide, float* left, float* right) {
    SDL_Rect r{};
    if (g_preview[0]) *left = float(g_preview[2]);
    else if (SDL_GetWindowSafeArea(win, &r)) *left = float(r.x), *right = std::max(0.f, wide - float(r.x + r.w));
}

// A finger drags the page under it, and the page runs on a little. What it pressed is let go: a drag chooses nothing.
void finger() {
    static ImGuiWindow* page = nullptr;
    static bool dragging = false;
    static float speed = 0;
    ImGuiIO& io = ImGui::GetIO();
    ImGuiContext& g = *ImGui::GetCurrentContext();
    if (ImGui::IsMouseClicked(0)) {
        for (page = g.HoveredWindow; page && page->ScrollMax.y <= 0;) page = page->Flags & ImGuiWindowFlags_ChildWindow ? page->ParentWindow : nullptr;
        dragging = false, speed = 0;
    }
    if (page && !page->WasActive) page = nullptr;   // a list that closed
    if (!page) return;
    if (ImGui::IsMouseDown(0)) {
        const ImVec2 d(io.MousePos.x - io.MouseClickedPos[0].x, io.MousePos.y - io.MouseClickedPos[0].y);
        if (!dragging && fabsf(d.y) > px(8) && fabsf(d.y) > fabsf(d.x)) dragging = true, ImGui::ClearActiveID();
        if (dragging) speed = speed * 0.6f + io.MouseDelta.y * 0.4f;
    } else {
        speed = dragging ? speed * powf(0.03f, io.DeltaTime) : 0;
        if (fabsf(speed) < 0.5f) page = nullptr;
    }
    const float by = ImGui::IsMouseDown(0) ? dragging ? io.MouseDelta.y : 0 : speed;
    if (page && by != 0) ImGui::SetScrollY(page, std::clamp(page->Scroll.y - by, 0.f, page->ScrollMax.y));
}

// The keyboard covers the lower half of the screen: the page moves up until its field shows
float g_lift = 0;

void keyboard(ImGuiContext* g, ImGuiViewport* v, ImGuiPlatformImeData* d) {   // in place of ImGui's own (Platform_SetImeDataFn)
    static bool secret = false;
    SDL_Window* win = SDL_GetWindowFromID(SDL_WindowID(intptr_t(v->PlatformHandle)));
    const bool pass = g->InputTextState.Flags & ImGuiInputTextFlags_Password;
    if (SDL_TextInputActive(win) && (!d->WantVisible || pass != secret)) SDL_StopTextInput(win);
    if (!d->WantVisible) return;
    secret = pass;
    g_lift = std::max(0.f, d->InputPos.y + d->InputLineHeight - v->Pos.y - v->Size.y * 0.36f);
    const SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetNumberProperty(p, SDL_PROP_TEXTINPUT_TYPE_NUMBER, pass ? SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN : SDL_TEXTINPUT_TYPE_TEXT);   // it learns no password
    SDL_SetNumberProperty(p, SDL_PROP_TEXTINPUT_CAPITALIZATION_NUMBER, SDL_CAPITALIZE_NONE);
    SDL_SetBooleanProperty(p, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false);
    if (!SDL_TextInputActive(win)) SDL_StartTextInputWithProperties(win, p);
    SDL_DestroyProperties(p);
}

float lifted(SDL_Window* win) {
    static bool was = false;
    const bool up = SDL_ScreenKeyboardShown(win);
    if (was && !up && ImGui::GetIO().WantTextInput) ImGui::ClearActiveID();   // closed by the player: the next tap opens it again
    was = up;
    return up ? g_lift : 0;
}

void lift(ImDrawData* all, float by) {
    for (ImDrawList* l : all->CmdLists) {
        for (ImDrawVert& v : l->VtxBuffer) v.pos.y -= by;
        for (ImDrawCmd& c : l->CmdBuffer) c.ClipRect.y -= by, c.ClipRect.w -= by;
    }
}

// Android's Back: out of a list, out of a room, to the first page, out of the app
void back(State& S) {
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) ImGui::ClosePopupToLevel(0, true);
    else if (S.room || S.join || list_asking(S)) S.press = PRESS_CANCEL;
    else if (S.tab != TAB_PLAY) S.want_tab = TAB_PLAY;
    else S.press = PRESS_QUIT;
}

void draw(State& S) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar();
    ImVec2 a, b;
    float left = 0, right = 0;
    if (kPhone) phone_edges(S.win, vp->Size.x, &left, &right), ffcc::skin::safe(left, right);
    ffcc::skin::backdrop(ImGui::GetWindowDrawList(), vp->Pos, vp->Size, &a, &b);
    if (S.want_tab >= 0) S.tab = S.want_tab;
    S.want_tab = -1;
    S.tab = ffcc::pad_nav::turn(S.tab, TAB_COUNT);
    static const char* const kNames[TAB_COUNT] = {"Play", "Online", "Options", "GBA screens", "Controls", "Achievements"};
    S.tab = ffcc::skin::tabs(kNames, TAB_COUNT, S.tab, ImVec2(vp->Pos.x + left + px(12), vp->Pos.y + ffcc::skin::tabs_at()), vp->Size.x - left - right - px(24));
    ImGui::SetCursorScreenPos(a);
    ImGui::BeginChild("sheet", ImVec2(b.x - a.x, b.y - a.y), ImGuiChildFlags_NavFlattened);   // (the arrow keys and a controller go from the tabs into the page and below it)
    ImGui::PushID(S.tab);   // each page keeps its own place
    ImGui::BeginChild("page", ImVec2(0, ImGui::GetWindowHeight() - px(has_footer(S) ? foot_error(S) ? 100.f : 58.f : (foot_error(S) ? 46.f : 0.f) + (has_strip(S) ? 42.f : 0.f))), ImGuiChildFlags_NavFlattened);
    ffcc::pad_nav::page();
    if (S.scroll_to >= 0) ImGui::SetScrollY(px(S.scroll_to)), S.scroll_to = -1;
    if (S.tab == TAB_PLAY) play_page(S);
    else if (S.tab == TAB_OPTIONS) options_page(S);
    else if (S.tab == TAB_GBA) gba_page(S);
    else if (S.tab == TAB_CONTROLS) ffcc::controls_page::draw(controls_host(), S.room || S.join);
    else if (S.tab == TAB_ACHIEVEMENTS) achievements_page(S);
    else online_page(S);
    ImGui::EndChild();
    ImGui::PopID();
    footer(S);
    ImGui::EndChild();
    ImGui::End();
}

constexpr float kWide = 860, kHigh = 690, kLeastWide = 760, kLeastHigh = 560, kPhoneHigh = 432;

// ---- the test script (FFCC_LAUNCHER_TEST) -------------------------------------------------------------
struct Script {
    std::vector<std::string> lines;
    size_t at = 0;
    double wait_until = 0, file_until = 0;   // file_until: code-from / reply-from's deadline
    std::string waiting;
    bool on = false, timed_out = false;
};

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> w;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') ++i;
        size_t e = i;
        while (e < s.size() && s[e] != ' ') ++e;
        if (e > i) w.push_back(s.substr(i, e - i));
        i = e;
    }
    return w;
}

std::string read_first_line(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    char buf[512] = "";
    if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
    fclose(f);
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

void write_text(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "wb")) {
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
        remove(path.c_str());
        rename(tmp.c_str(), path.c_str());
    }
}

bool condition(State& S, const std::string& what) {
    RoomHostStatus hs{};
    RoomJoinStatus js{};
    if (S.room) room_host_status(S.room, &hs);
    if (S.join) room_join_status(S.join, &js);
    if (what == "open") return S.room && hs.state != RoomHostStatus::OPENING && !hs.code.empty();
    if (what.compare(0, 6, "guests") == 0) return S.room && (int)hs.guests.size() >= atoi(what.c_str() + 6);
    if (what == "seated") return S.join && (js.state == RoomJoinStatus::SEATED || js.state == RoomJoinStatus::GO);
    if (what == "searching") return S.join && js.state == RoomJoinStatus::SEARCHING && js.searching_s > 1;
    if (what == "punched") return S.join && js.punched;
    if (what == "knock") return !S.knock.text.empty();
    if (what == "listed") return S.post && S.post_st.posted > 0;   // a relay took the host's post
    if (what.compare(0, 5, "games") == 0) return S.list && (int)S.games.size() >= atoi(what.c_str() + 5);
    if (what == "joinable")   // a game of this version is shown
        return S.list && std::any_of(S.games.begin(), S.games.end(), [](const auto& g) { return g.version == room_version() && !g.playing; });
    if (what == "preview") return ffcc::gbapreview::state() == ffcc::gbapreview::State::Ready || ffcc::gbapreview::state() == ffcc::gbapreview::State::Failed;
    if (what == "error") return !S.error.empty();
    if (what == "news") return news_shown(S);
    if (what == "update-held") return S.update_held;
    if (what.compare(0, 7, "updated") == 0) return S.update_st.percent >= atoi(what.c_str() + 7);
    if (what == "go") return !S.result.empty();
    if (what == "ra-done") return !S.ra && S.ra_ok >= 0;   // a sign-in answered
    if (what.compare(0, 5, "file:") == 0) {   // another launcher's file (its report at its exit) exists
        FILE* f = fopen(what.c_str() + 5, "rb");
        if (f) fclose(f);
        return f != nullptr;
    }
    return false;
}

void shot(SDL_Renderer* r, const std::string& path) {
    if (!r) return;
    if (SDL_Surface* s = SDL_RenderReadPixels(r, nullptr)) {
        SDL_SaveBMP(s, path.c_str());
        SDL_DestroySurface(s);
    }
}

// one command (or a held wait); false when the script has ended the run
void script_step(Script& sc, State& S, SDL_Renderer* r) {
    const double now = SDL_GetTicks() / 1000.0;
    if (!sc.waiting.empty()) {
        if (condition(S, sc.waiting)) sc.waiting.clear(), sc.wait_until = 0;
        // a room that failed (S.error: set only when the room closes) never meets another condition; with
        // the waits unbounded the run ends here, its error in the report, not at the harness's bound
        else if (sc.waiting != "error" && !S.error.empty()) S.result = "quit";
        else if (now > sc.wait_until) {
            sc.timed_out = true;
            S.error = "test: timed out waiting for " + sc.waiting;
            S.result = "quit";
        }
        return;
    }
    if (sc.wait_until > now) return;   // `wait sleep`
    if (sc.at >= sc.lines.size()) return;
    std::vector<std::string> w = words(sc.lines[sc.at++]);
    if (w.empty() || w[0][0] == '#') return;
    // `once FILE CMD...`: CMD only when FILE doesn't exist yet (it is made then): a window opened again with the
    // same script (the Play page's Change..., the front door's disc window, then this window again) goes on
    if (w[0] == "once" && w.size() > 2) {
        if (FILE* f = fopen(w[1].c_str(), "rb")) {
            fclose(f);
            return;
        }
        write_text(w[1], "once\n");
        w.erase(w.begin(), w.begin() + 2);
    }
    const std::string a1 = w.size() > 1 ? w[1] : "", a2 = w.size() > 2 ? w[2] : "";
    // a test password is echoed masked, as the client masks it in its requests
    fprintf(stderr, "[launcher-test] %s\n", w[0] == "ra-password" ? "ra-password *" : sc.lines[sc.at - 1].c_str());
    if (w[0] == "tab")
        S.want_tab = a1 == "play" ? TAB_PLAY : a1 == "options" ? TAB_OPTIONS : a1 == "gba" ? TAB_GBA : a1 == "controls" ? TAB_CONTROLS : a1 == "achievements" ? TAB_ACHIEVEMENTS : TAB_ONLINE;
    else if (ffcc::controls_page::script(controls_host(), w.data(), (int)w.size(), S.error)) {}
    else if (w[0] == "ra-user") snprintf(S.ra_user, sizeof S.ra_user, "%s", a1.c_str());
    else if (w[0] == "ra-password") snprintf(S.ra_pass, sizeof S.ra_pass, "%s", a1.c_str());
    else if (w[0] == "ra-enabled") achievements_set_enabled_ini(a1 != "0");
    else if (w[0] == "option") {   // option NAME VALUE (as the page's combo picks it; "default" = the default)
        if (const ffcc::options::Info* o = opt_find(a1)) opt_set(*o, a2 == "default" ? opt_default(*o) : a2);
        else S.error = "test: no option " + a1;
    } else if (w[0] == "options-reset") g_choice.clear();
    else if (w[0] == "mods") g_mods_dir = a1, snprintf(g_mods_buf, sizeof g_mods_buf, "%s", a1.c_str());
    else if (w[0] == "advanced") S.open_advanced = true;
    else if (w[0] == "section") S.open_section = a1;   // the Options page's part to unfold
    else if (w[0] == "scroll") S.scroll_to = (float)atof(a1.c_str());
    else if (w[0] == "mode") S.mode = a1 == "join";
    else if (w[0] == "size") SDL_SetWindowSize(S.win, int(px(float(atof(a1.c_str())))), int(px(float(atof(a2.c_str())))));   // no smaller than the window's least
    else if (w[0] == "clock") g_motion_clock = atof(a1.c_str());
    else if (w[0] == "gba-tab") S.gba_tab = a1 == "online";
    else if (w[0] == "field") {
        if (a1 == "players") S.players = std::max(2, std::min(8, atoi(a2.c_str())));   // 5-8 experimental
        else if (a1 == "local_players") S.local_players = atoi(a2.c_str()), S.local_picked = true;   // the Play page's
        else if (a1 == "news") S.news_on = a2 != "0";
        else if (a1 == "news_age") S.news_at -= Uint64(atoi(a2.c_str())) * 1000;   // as if asked for that long ago
        else if (a1 == "netmode" && a2 != "rollback") S.error = "test: netmode " + a2 + " is not offered (rollback only)";
        else if (a1 == "delay") S.delay = a2 == "auto" ? -1 : atoi(a2.c_str());
        else if (a1 == "port") snprintf(S.port, sizeof S.port, "%s", a2.c_str());
        else if (a1 == "router") S.router = a2 != "0";
        else if (a1 == "code") snprintf(S.code, sizeof S.code, "%s", a2.c_str());
        else if (a1 == "online_card") S.online_card = a2 == "separate";   // the Advanced checkbox
        else if (a1 == "saves") S.saves = a2 == "village" ? 1 : 0;
        else if (a1 == "list_show") S.list_show = a2 != "0";
        else if (a1 == "list_name") snprintf(S.list_name, sizeof S.list_name, "%s", sc.lines[sc.at - 1].substr(sc.lines[sc.at - 1].find(a2)).c_str());
        else if (a1 == "list_pass") snprintf(S.list_pass, sizeof S.list_pass, "%s", a2.c_str());
        else if (a1 == "guest_pass") snprintf(S.guest_pass, sizeof S.guest_pass, "%s", a2.c_str()), S.list_locked.clear();   // (its field, being typed in, would put its own text back)
        else if (a1 == "bring") S.bring = a2 != "0", S.bring_auto = false;
        else if (a1 == "visitor") S.visit_member = atoi(a2.c_str()) - 1;
        else if (a1 == "visit_file") S.visit_file = a2 == "newest" ? 0 : atoi(a2.c_str());
    } else if (w[0] == "code-from" || w[0] == "reply-from") {
        const std::string t = read_first_line(a1);
        if (t.empty()) {
            --sc.at;   // not there yet: try again next frame
            // FILE [SECONDS] (default 60; 0 = no bound: the harness's watch bounds it)
            // wall: a test script's wait for another launcher's file, set by the test (never in a player's run)
            const double fs = a2.empty() ? 60 : atof(a2.c_str());
            if (!sc.file_until) sc.file_until = fs > 0 ? now + fs : 1e300;
            else if (now > sc.file_until) S.error = "test: no file " + a1, S.result = "quit";
            return;
        }
        sc.file_until = 0;
        if (w[0] == "code-from") snprintf(S.code, sizeof S.code, "%s", t.c_str());
        else {
            snprintf(S.reply, sizeof S.reply, "%s", t.c_str());
            punch(S);
        }
    } else if (w[0] == "code-to" && S.room) {
        RoomHostStatus st;
        room_host_status(S.room, &st);
        write_text(a1, st.code + "\n");
    } else if (w[0] == "reply-to" && S.join) {
        RoomJoinStatus st;
        room_join_status(S.join, &st);
        write_text(a1, st.reply_code + "\n");
    } else if (w[0] == "list-join") {   // list-join N: the Join button of the N-th game (1-based; a grey one does nothing); or its name's start
        size_t n = (size_t)atoi(a1.c_str());
        for (size_t i = 0; i < S.games.size() && !n; ++i)
            if (!a1.empty() && !S.games[i].name.compare(0, a1.size(), a1)) n = i + 1;
        if (n >= 1 && n <= S.games.size()) S.list_pick = S.games[n - 1].id, S.press = PRESS_LIST_JOIN;
    } else if (w[0] == "press") {
        S.press = a1 == "play" ? PRESS_PLAY : a1 == "host" ? PRESS_HOST : a1 == "join" ? PRESS_JOIN : a1 == "start" ? PRESS_START
                  : a1 == "cancel" ? PRESS_CANCEL : a1 == "disc" ? PRESS_DISC : a1 == "ra-signin" ? PRESS_RA_SIGNIN
                  : a1 == "ra-signout" ? PRESS_RA_SIGNOUT : a1 == "report" ? PRESS_REPORT : a1 == "list" ? PRESS_LIST
                  : a1 == "update" ? PRESS_UPDATE : a1 == "update-cancel" ? PRESS_UPDATE_CANCEL : a1 == "update-now" ? PRESS_UPDATE_NOW : PRESS_QUIT;
    } else if (w[0] == "wait") {
        const double secs = a2.empty() ? 60 : atof(a2.c_str());
        if (a1 == "sleep") sc.wait_until = now + (a2.empty() ? 1 : secs);
        else {
            sc.waiting = a1;
            // SECONDS <= 0: no bound: a condition on another launcher (its room open, a seat, an error) is a
            // wait on that process, which a starved start holds for minutes under load; the harness's watch bounds it
            // wall: a test script's own bound, set by the test (never in a player's run)
            sc.wait_until = secs > 0 ? now + secs : 1e300;
        }
    } else if (w[0] == "shot") {
        shot(r, a1);
    } else if (w[0] == "import") {   // import PATH (the rest of the line): as if the picker had answered PATH
        std::string p;
        for (size_t i = 1; i < w.size(); ++i) p += (i > 1 ? " " : "") + w[i];
        save_import(S.imp, p);
    } else if (w[0] == "use-online-card") {   // the Play page's "Use the online card's save..." button
        save_import(S.imp, online_card_file());
    } else if (w[0] == "confirm") {   // confirm replace|keep: the Replace / Keep mine buttons
        save_confirm(S.imp, a1 == "replace");
    }
}

// ---- the JSON report (FFCC_LAUNCHER_JSON) -------------------------------------------------------------
std::string jstr(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if ((unsigned char)c < 0x20) o += ' ';
        else o += c;
    }
    return o + "\"";
}

std::string report(State& S, long long frames, const RoomHostStatus* hs, const RoomJoinStatus* js) {
    std::string o = "{\"result\": " + jstr(S.result) + ", \"error\": " + jstr(S.error) + ", \"frames\": " + std::to_string(frames) +
                    ", \"version\": " + jstr(room_version()) + ", \"plan\": [";
    for (size_t i = 0; i < S.plan.size(); ++i) o += (i ? ", " : "") + jstr(S.plan[i]);
    o += "], \"local\": [";   // this PC's addresses as the Online page has them (local_addresses())
    for (size_t i = 0; i < S.addrs.size(); ++i)
        o += (i ? ", " : "") + std::string("{\"ip\": ") + jstr(S.addrs[i].ip) + ", \"what\": " + jstr(S.addrs[i].what) + "}";
    o += "]";
    // the Options page as it last drew (shown), every registry option's value, default and whether its
    // mod was found; the settings file, the logs folder
    o += ", \"shown\": [";
    for (size_t i = 0; i < S.shown.size(); ++i) o += (i ? ", " : "") + jstr(S.shown[i]);
    o += "], \"tagged\": [";   // the options drawn with an "Experimental" tag
    for (size_t i = 0; i < S.tagged.size(); ++i) o += (i ? ", " : "") + jstr(S.tagged[i]);
    o += "], \"options\": {";
    for (size_t i = 0; i < g_reg.size(); ++i) {
        const auto& r = g_reg[i];
        o += (i ? ", " : "") + jstr(r.name) + ": {\"value\": " + jstr(opt_value(r)) + ", \"default\": " + jstr(opt_default(r)) +
             ", \"chosen\": " + (g_choice.count(r.name) ? "true" : "false") + ", \"mod_found\": " +
             (mod_found(r.needs) ? "true" : "false") + ", \"heading\": " + jstr(opt_heading(r)) + ", \"experimental\": [";
        for (size_t k = 0; k < r.experimental.size(); ++k) o += (k ? ", " : "") + jstr(r.experimental[k]);
        o += "]}";
    }
    o += "}, \"settings\": " + jstr(settings_path()) + ", \"logs\": " + jstr(user_dir() + "/logs") +
         ", \"user_dir_kind\": " + jstr(getenv("FFCC_USER_DIR_KIND") ? getenv("FFCC_USER_DIR_KIND") : "") +
         ", \"host_options\": " + jstr(S.host_options) + ", \"shared_shown\": " + jstr(S.shared_shown);
    // the Play page's import: its last state, why, the file it read, its kind, where the save went and its backup
    const Import& I = S.imp;
    o += ", \"save\": {\"state\": " + jstr(I.state) + ", \"why\": " + jstr(I.why) + ", \"message\": " + jstr(I.message) +
         ", \"source\": " + jstr(I.source) + ", \"kind\": " + jstr(I.kind) + ", \"path\": " + jstr(save_file()) +
         ", \"backup\": " + jstr(I.backup) + ", \"mine\": " + jstr(I.mine) + ", \"current\": " + std::to_string(I.cur) +
         ", \"legacy\": " + std::to_string(I.legacy) + ", \"legacy_line\": " + jstr(I.legacy_line) + "}";
    {   // the Join side's choice: the characters the page offered (of the file in use), the one chosen
        std::string names;
        const Characters::File* f = visit_source(S);
        for (int m = 0; f && m < ffcc::savefile::kMembers; ++m)
            if (f->member[m].there)
                names += (names.empty() ? "" : ", ") + std::string("{\"place\": ") + std::to_string(m + 1) + ", \"name\": " +
                         jstr(f->member[m].name) + ", \"why\": " + jstr(f->member[m].why) + "}";
        o += std::string(", \"join_as\": {\"bring\": ") + (S.bring ? "true" : "false") + ", \"visitor\": " +
             std::to_string(S.visit_member + 1) + ", \"staying\": " +
             (S.chars.staying.on ? "true" : "false") + ", \"why\": " + jstr(S.chars.why) + ", \"characters\": [" + names + "]}";
    }
    {   // the open list: the games the page showed, the host's post
        std::string games, picked;
        auto all = S.games;
        all.push_back(S.list_picked);
        for (size_t i = 0; i < all.size(); ++i) {
            const auto& g = all[i];
            const std::string t = std::string("{\"name\": ") + jstr(g.name) + ", \"version\": " + jstr(g.version) +
                     ", \"players\": " + std::to_string(g.players) + ", \"seats\": " + std::to_string(g.seats) + ", \"saves\": " + jstr(g.saves) +
                     ", \"options\": " + jstr(list_options(g.options)) + ", \"open_for\": " + jstr(open_for(g.since)) + ", \"joinable\": " +
                     (g.version == room_version() && !g.playing ? "true" : "false") + ", \"playing\": " + (g.playing ? "true" : "false") +
                     ", \"locked\": " + (g.locked ? "true" : "false") + ", \"faces\": " + jstr(ffcc::portrait::text(g.faces)) + ", \"release\": " + jstr(g.release) + "}";
            if (i + 1 < all.size()) games += (games.empty() ? "" : ", ") + t;
            else picked = t;
        }
        o += ", \"list\": {\"relays\": " + std::to_string(S.relays.size()) + ", \"show\": " + (S.list_show ? "true" : "false") + ", \"name\": " +
             jstr(S.list_name) + ", \"posted\": " + std::to_string(S.post_st.posted) + ", \"asked\": " + std::to_string(S.post_st.asked) +
             ", \"answered\": " + std::to_string(S.post_st.answered) + ", \"why\": " + jstr(S.post_st.links.why) + ", \"knock\": " + jstr(S.knock.text) + ", \"joined\": " +
             (S.list_joined ? "true" : "false") + ", \"games\": [" + games + "], \"picked\": " + picked + ", \"in_sight\": " + std::to_string(S.list_rows) +
             ", \"scrollbars\": " + std::to_string(S.scrollbars) + ", \"players_clear\": " + std::to_string(int(S.players_clear)) + "}";
    }
    o += std::string(", \"online_card\": ") + (S.online_card ? "\"separate\"" : "\"shared\"");   //
    // the last "Report a problem"
    {
        std::string files;
        for (size_t i = 0; i < S.bundle.files.size(); ++i) files += (i ? ", " : "") + jstr(S.bundle.files[i]);
        o += ", \"bundle\": {\"made\": " + std::string(S.bundle_made ? "true" : "false") + ", \"ok\": " +
             (S.bundle.ok ? "true" : "false") + ", \"path\": " + jstr(S.bundle.path) + ", \"error\": " +
             jstr(S.bundle.error) + ", \"bytes\": " + std::to_string(S.bundle.bytes) + ", \"redacted\": " +
             std::to_string(S.bundle.redacted) + ", \"files\": [" + files + "], \"page\": " + jstr(S.issue_url) + "}";
    }
    // the Achievements page: who is signed in (the settings file), on or off, the last sign-in's answer
    o += ", \"achievements\": {\"user\": " + jstr(achievements_signed_in_user()) + ", \"enabled\": " +
         (achievements_enabled_ini() ? "true" : "false") + ", \"signin\": " + std::to_string(S.ra_ok) +
         ", \"message\": " + jstr(S.ra_msg) + "}";
    o += ", \"here\": {\"players\": " + std::to_string(local_players(S)) + ", \"picked\": " + (S.local_picked ? "true" : "false") + ", \"pads\": " + std::to_string(S.pads) + "}";
    o += ", \"news\": {\"on\": " + std::string(S.news_on ? "true" : "false") + ", \"latest\": " + jstr(S.latest) + ", \"shown\": " + (news_shown(S) ? "true" : "false") + "}";
    {
        static const char* const kStates[] = {"working", "ready", "failed", "cancelled"};
        const auto& u = S.update_st;
        const bool any = S.update || S.update_was || !u.why.empty();
        o += ", \"update\": {\"state\": " + jstr(any ? kStates[u.state] : "") + ", \"percent\": " + std::to_string(u.percent) + ", \"version\": " + jstr(u.version) +
             ", \"why\": " + jstr(u.why) + ", \"detail\": " + jstr(u.detail) + ", \"page\": " + jstr(S.update_page) + "}, \"release\": " + jstr(room_release());
    }
    o += ", \"controls\": " + ffcc::controls_page::report();
    o += std::string(", \"gba_preview\": {\"real\": ") + (S.gba_real ? "true" : "false") + ", \"why\": " + jstr(ffcc::gbapreview::why()) + ", \"rect\": [";
    for (int i = 0; i < 4; ++i) o += (i ? ", " : "") + std::to_string((int)S.gba_rect[i]);
    o += "]}";
    if (hs) {
        o += ", \"host\": {\"how\": " + jstr(hs->how) + ", \"router_ep\": " + jstr(hs->router_ep) + ", \"stun_server\": " +
             jstr(hs->stun_server) + ", \"stun_state\": " + jstr(hs->stun_state) + ", \"stun_ep\": " + jstr(hs->stun_ep) +
             ", \"behind\": " + (hs->behind ? "true" : "false") + ", \"behind_why\": " + jstr(hs->behind_why) + ", \"code\": " +
             jstr(hs->code) + ", \"seats\": " + std::to_string(hs->seats) + ", \"session\": " + std::to_string(hs->session) +
             ", \"refused\": " + std::to_string(hs->refused) + ", \"outside_joins\": " + std::to_string(hs->outside_joins) +
             ", \"punching\": " + std::to_string(hs->punching.size()) + ", \"arrivals\": [";
        for (size_t i = 0; i < hs->arrivals.size(); ++i)
            o += (i ? ", " : "") + std::string("{\"from\": ") + jstr(joinaddr_text(hs->arrivals[i].from)) + ", \"what\": " +
                 jstr(hs->arrivals[i].what) + ", \"at_s\": " + std::to_string(hs->arrivals[i].at_s) + "}";
        o += "], \"saves\": " + jstr(hs->saves) + ", \"guests\": [";
        for (size_t i = 0; i < hs->guests.size(); ++i)
            o += (i ? ", " : "") + jstr(joinaddr_text(hs->guests[i].addr));
        o += "]}";
    }
    if (js)
        o += ", \"join\": {\"host\": " + jstr(joinaddr_text(js->host)) + ", \"seat\": " + std::to_string(js->seat) + ", \"seats\": " +
             std::to_string(js->seats) + ", \"session\": " + std::to_string(js->session) + ", \"mode\": " + jstr(js->mode) +
             ", \"local_port\": " + std::to_string(js->local_port) + ", \"reply_code\": " + jstr(js->reply_code) +
             ", \"punched\": " + (js->punched ? "true" : "false") + ", \"searching_s\": " + std::to_string(js->searching_s) + "}";
    return o + "}\n";
}

int run_launcher(int argc, char** argv) {
    std::string plan_path = user_dir() + "/launcher-plan.txt";
    for (int i = 1; i + 1 < argc; ++i)
        if (!strcmp(argv[i], "--plan")) plan_path = argv[i + 1];
    remove(plan_path.c_str());
    ini_load();
    State S;
    S.players = atoi(ini_get("players", "4").c_str()) > 4 ? 8 : 4;
    S.local_players = atoi(ini_get("local_players", "1").c_str());
    S.local_picked = S.local_players > 1 || ini_get("local_picked", "0") == "1";   // (1.2 wrote a 1 nobody had picked)
    S.news_on = ini_get("news", "1") != "0";
    if (const std::string v = ini_get("latest", ""); release_number(v)) S.latest = v;
    if (const char* v = getenv("FFCC_UPDATE_FAILED"); v && *v)   // the front door put the old version back
        S.error = std::string("The update to ") + v + " didn't work. This is still " + room_release() + ".";
    // an online.ini from before keeps "netmode=lockstep": never read (the host's sessions are rollback)
    S.delay = atoi(ini_get("delay", "-1").c_str());
    S.router = ini_get("router", "1") != "0";
    S.online_card = ini_get("online_card", "shared") == "separate";
    S.bring_auto = ini_get("join_as", "").empty();
    S.bring = ini_get("join_as", "") == "own";
    S.visit_member = atoi(ini_get("visitor", "1").c_str()) - 1;
    S.visit_file = std::max(0, std::min(4, atoi(ini_get("visit_file", "0").c_str())));
    S.relays = ffcc::gamelist::relays(ini_get("relays", ""));
    S.list_show = ini_get("list_show", "1") != "0";
    snprintf(S.list_name, sizeof S.list_name, "%s", ffcc::gamelist::clean_name(ini_get("list_name", "")).c_str());
    snprintf(S.port, sizeof S.port, "%s", ini_get("port", "7000").c_str());
    snprintf(S.code, sizeof S.code, "%s", ini_get("code", "").c_str());
    settings_load();
    {
        const std::string t = ini_get("tab", "play");
        S.tab = t == "play" ? TAB_PLAY : t == "options" ? TAB_OPTIONS : t == "controls" ? TAB_CONTROLS : t == "achievements" ? TAB_ACHIEVEMENTS : TAB_ONLINE;
    }
    S.want_tab = S.tab;
    S.addrs = local_addresses();

    Script sc;
    if (const char* t = getenv("FFCC_LAUNCHER_TEST"); t && *t) {
        sc.on = true;
        // io: a test script of a few lines: small reads are fine (tools/port/lowio_scan.py)
        FILE* f = fopen(t, "rb");
        char line[512];
        while (f && fgets(line, sizeof line, f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            sc.lines.push_back(s);
        }
        if (f) fclose(f);
    }
    if (sc.on) ffcc::controls_page::script_hints();
    if (kPhone) SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (kPhone) SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");   // a lobby answers while its code is sent in another app
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "[launcher] SDL_Init: %s\n", SDL_GetError());
        return 30;
    }
    const float ds = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    g_s = ds > 0.5f ? ds : 1.0f;
    if (const char* e = getenv("FFCC_LAUNCHER_SCALE")) g_s = (float)atof(e);
    int wide = (int)px(kWide), high = (int)px(kHigh);
    if (const char* p = getenv("FFCC_LAUNCHER_PHONE"); p && sscanf(p, "%dx%d+%d", &g_preview[0], &g_preview[1], &g_preview[2]) >= 2) wide = g_preview[0], high = g_preview[1];
    SDL_Window* win = SDL_CreateWindow("Final Fantasy Crystal Chronicles (ffcc-pc)", wide, high,
                                       SDL_WINDOW_RESIZABLE | (kPhone && !g_preview[0] ? SDL_WINDOW_FULLSCREEN : sc.on ? SDL_WINDOW_HIDDEN : 0));
    if (!win) {
        fprintf(stderr, "[launcher] SDL_CreateWindow: %s\n", SDL_GetError());
        return 30;
    }
    S.win = win;
    if (!kPhone) {   // smaller, and Start would lie over the logo and Join! outside; never larger than the screen
        SDL_Rect room{};
        const bool known = SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &room) && room.w > 0 && room.h > 0;
        SDL_SetWindowMinimumSize(win, known ? std::min(int(px(kLeastWide)), room.w) : int(px(kLeastWide)), known ? std::min(int(px(kLeastHigh)), room.h) : int(px(kLeastHigh)));
    }
    if (kPhone) {   // as large as a low screen allows; on a tablet no larger than its letters ask for
        SDL_GetWindowSizeInPixels(win, &wide, &high);
        g_s = float(std::min(wide, high)) / kPhoneHigh;
        if (!g_preview[0]) g_s = std::min(g_s, ds * 1.15f);
        ffcc::skin::phone();
    }
    SDL_Renderer* ren = SDL_CreateRenderer(win, nullptr);
    if (ren) SDL_SetRenderVSync(ren, 1);
    S.ren = ren;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;   // and the controller's (pad_nav.h)
    ffcc::skin::open(ren, getenv("FFCC_DISC"), g_s);
    ffcc::skin::theme();
    {
#ifdef _WIN32
        char dir[MAX_PATH] = {};
        const UINT n = GetWindowsDirectoryA(dir, MAX_PATH);
        const std::string font = n ? std::string(dir) + "\\Fonts\\segoeui.ttf" : "";
#else
        const std::string font = kPhone ? "/system/fonts/Roboto-Regular.ttf" : "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
#endif
        FILE* ff = font.empty() ? nullptr : fopen(font.c_str(), "rb");
        if (ff) {
            fclose(ff);
            io.Fonts->AddFontFromFileTTF(font.c_str(), 18.0f * g_s);
            io.Fonts->AddFontFromFileTTF(font.c_str(), 15.0f * g_s);   // the Controls page's picture: small text, not scaled down
            io.Fonts->AddFontFromFileTTF(font.c_str(), 28.0f * g_s);   // the join code
        } else {
            ImFontConfig cfg;
            cfg.SizePixels = 13.0f * g_s;
            io.Fonts->AddFontDefault(&cfg);
        }
    }
    if (ren) {
        std::vector<uint8_t> px4;
        if (ffcc::portrait::load(getenv("FFCC_DISC"), &px4)) {
            constexpr int w = ffcc::portrait::kAcross * ffcc::portrait::kSide, h = ffcc::portrait::kDown * ffcc::portrait::kSide;
            S.faces = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
            if (S.faces) SDL_UpdateTexture(S.faces, nullptr, px4.data(), w * 4), SDL_SetTextureBlendMode(S.faces, SDL_BLENDMODE_BLEND);
        }
        ffcc::gbapreview::font_open(ren, getenv("FFCC_DISC"));
        ImGui_ImplSDL3_InitForSDLRenderer(win, ren);
        ImGui_ImplSDLRenderer3_Init(ren);
    } else {
        ImGui_ImplSDL3_InitForOther(win);
        unsigned char* px_ = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&px_, &w, &h);
    }
    fprintf(stderr, "[launcher] version %s, %zu local addresses, renderer %s\n", room_version().c_str(), S.addrs.size(),
            ren ? SDL_GetRendererName(ren) : "none");
    long long frames = 0;
    bool kept = false;   // the front door knows that this window has opened
    RoomHostStatus last_hs{};
    RoomJoinStatus last_js{};
    bool had_host = false, had_join = false, lobby = false;
    if (kPhone) ImGui::GetPlatformIO().Platform_SetImeDataFn = &keyboard;
    ffcc::pad_nav::start();
    while (S.result.empty()) {
        const float up = kPhone ? lifted(win) : 0;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (ffcc::controls_page::on_event(e)) continue;   // the press a Controls button waits for
            if (ffcc::pad_nav::on_event(e)) continue;
            if (kPhone && e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_AC_BACK) {
                back(S);
                continue;
            }
            if (e.type == SDL_EVENT_MOUSE_MOTION) e.motion.y += up;
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) e.button.y += up;
            if (kPhone && e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) io.AddMousePosEvent(e.button.x, e.button.y);   // SDL sends no motion for a second tap at the same place
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (kPhone && e.type == SDL_EVENT_MOUSE_BUTTON_UP) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);   // a finger that left points at nothing
            // a save dropped on the window, as if picked
            if (e.type == SDL_EVENT_DROP_FILE && e.drop.data && !S.room && !S.join && S.imp.state != "ask" && (S.tab == TAB_PLAY || S.tab == TAB_ONLINE))
                save_import(S.imp, e.drop.data);
            if (kPhone && e.type == SDL_EVENT_RENDER_DEVICE_RESET) S.result = "again";   // Android took the pictures: a new window has them
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) S.press = PRESS_QUIT;
        }
        if (sc.on) script_step(sc, S, ren);
        pick_pump(S);
        if (S.result.empty() && rooms_pump(S)) {
            if (make_plan(S)) S.result = "start";
            else rooms_close(S);   // a guest that can't take the host's options (S.error says why)
        }
        if (S.result.empty()) list_pump(S);
        S.pads = ffcc::controls_page::connected();
        news_pump(S);
        if (S.result.empty()) update_pump(S);
        ra_signin_take(S);
        if (S.room) room_host_status(S.room, &last_hs), had_host = true;
        if (S.join) room_join_status(S.join, &last_js), had_join = true;
        switch (S.press) {
        case PRESS_PLAY:
            if (make_plan(S)) S.result = "start";
            break;
        case PRESS_HOST:
            if (!S.room && !S.join) host_open(S);
            break;
        case PRESS_JOIN:
            if (!S.room && !S.join && !list_asking(S)) join_open(S, S.code);
            break;
        case PRESS_LIST:
            if (!S.room) list_refresh(S);
            break;
        case PRESS_LIST_JOIN:
            S.want_tab = TAB_ONLINE, S.mode = 1;   // (pressed on the Play page: its password, the character and the room are there)
            list_join(S);
            break;
        case PRESS_START:
            if (S.room) room_host_start(S.room);
            break;
        case PRESS_CANCEL:
            rooms_close(S);
            break;
        case PRESS_QUIT:
            S.result = "quit";
            break;
        case PRESS_DISC:
            if (!S.room && !S.join) S.result = "disc";
            break;
        case PRESS_RA_SIGNIN:
            ra_signin_start(S);
            break;
        case PRESS_RA_SIGNOUT:
            achievements_sign_out();
            S.ra_msg = "Signed out.", S.ra_ok = -1;
            break;
        case PRESS_REPORT:
            report_problem(S);
            break;
        case PRESS_UPDATE:
            update_start(S);
            break;
        case PRESS_UPDATE_CANCEL:
            update_cancel(S);
            break;
        case PRESS_UPDATE_NOW:
            if (S.update && S.update_st.state == ffcc::updater::Status::READY) S.result = "update";
            break;
        default:
            break;
        }
        S.press = PRESS_NONE;
        if (kPhone && lobby != (S.room || S.join)) lobby = !lobby, SDL_SendAndroidMessage(MSG_LOBBY, lobby);
        if (kPhone && (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED)) {   // another app is in front: nothing to draw on
            SDL_Delay(16);
            continue;
        }
        if (ren) ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ffcc::pad_nav::frame();
        if (!ren) io.DisplaySize = ImVec2(px(kWide), px(kHigh));
        ImGui::NewFrame();
        if (kPhone) finger();
        draw(S);
        S.scrollbars = 0;
        for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) S.scrollbars += w->Active && w->ScrollbarY;
        ImGui::Render();
        if (ren) {
            SDL_SetRenderDrawColor(ren, 74, 98, 86, 255);
            SDL_RenderClear(ren);
            if (up > 0) lift(ImGui::GetDrawData(), up);
            ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), ren);
            SDL_RenderPresent(ren);
        } else {
            SDL_Delay(16);
        }
        if (++frames >= 3 && !kept) kept = ffcc::updater::came_up();
    }
    for (int i = 0; !kept && !(kept = ffcc::updater::came_up()) && i < 40; ++i) SDL_Delay(50);   // (or closed at once: it had opened)
    if (S.result != "update") update_cancel(S);
    // remember the settings, write the plan
    g_set.erase("mode");
    g_set["news"] = S.news_on ? "1" : "0";
    g_set["players"] = S.players > 4 ? "8" : "4";
    if (S.local_picked) g_set["local_players"] = std::to_string(local_players(S)), g_set["local_picked"] = "1";
    else g_set.erase("local_players");
    g_set.erase("netmode");   // no longer a choice
    g_set["delay"] = std::to_string(S.delay);
    g_set["router"] = S.router ? "1" : "0";
    g_set["online_card"] = S.online_card ? "separate" : "shared";   // the advanced option
    if (!S.bring_auto) g_set["join_as"] = S.bring ? "own" : "host";
    g_set["visitor"] = std::to_string(S.visit_member + 1);
    g_set["visit_file"] = std::to_string(S.visit_file);
    g_set["list_show"] = S.list_show ? "1" : "0";
    g_set["list_name"] = S.list_name;
    g_set["port"] = S.port;
    g_set["code"] = S.code;
    g_set["tab"] = S.tab == TAB_PLAY ? "play" : S.tab == TAB_OPTIONS ? "options" : S.tab == TAB_CONTROLS ? "controls" : S.tab == TAB_ACHIEVEMENTS ? "achievements" : "online";
    if (S.ra && S.ra->t.joinable()) S.ra->t.join();   // a sign-in still running: its answer is dropped
    if (!sc.timed_out) ini_save(), settings_save();
    std::string plan = S.result + "\n";
    for (const std::string& a : S.plan) plan += a + "\n";
    write_text(plan_path, plan);
    fprintf(stderr, "[launcher] %s%s%s\n", S.result.c_str(), S.plan.empty() ? "" : ": ", [&] {
        std::string t;
        for (const std::string& a : S.plan) t += a + " ";
        return t;
    }().c_str());
    if (const char* j = getenv("FFCC_LAUNCHER_JSON"); j && *j)
        write_text(j, report(S, frames, had_host ? &last_hs : nullptr, had_join ? &last_js : nullptr));
    rooms_close(S);
    if (!pick_open_now(S)) delete S.imp.pick;   // a picker still open answers into it later: then it stays
    S.imp.pick = nullptr;
    if (ren) ImGui_ImplSDLRenderer3_Shutdown();
    ffcc::pad_nav::stop();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    ffcc::gbapreview::close();
    ffcc::skin::close();
    if (ren) SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    if (S.list) S.list->close();
    ffcc::gamelist::flush(700);   // the window is gone: the game's post leaves the list
    if (S.update_was && !ffcc::updater::finished(S.update_was, 1500)) {   // a download that hangs: not waited for
        fflush(nullptr);
        std::_Exit(sc.timed_out ? 31 : 0);
    }
    S.update.reset();   // lets go of the staged files: the front door is next
    return sc.timed_out ? 31 : 0;
}

}  // namespace

int launcher_entry(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--joincode-selftest")) return joincode_selftest();
        if (!strcmp(argv[i], "--gamelist-selftest")) return ffcc::gamelist::selftest();
        if (!strcmp(argv[i], "--router-check")) return room_router_check(i + 1 < argc ? atoi(argv[i + 1]) : 7000);
        if (!strcmp(argv[i], "--launcher")) return run_launcher(argc, argv);
    }
    return -1;
}
