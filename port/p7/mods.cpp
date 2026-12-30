// port/p7/mods.cpp: loose-file overrides (port/p7/mods.h). Off unless FFCC_MODS is set.
#include "mods.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <aurora/dvd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "../options.h"
#include "../status.h"
#include "plugins.h"

namespace fs = std::filesystem;

namespace ffcc::mods {
namespace {

struct File {
    std::string disc;   // "/dvd/cft/param.cfd"
    fs::path host;
    unsigned long long size = 0;
    const std::vector<uint8_t>* mem = nullptr;   // a plugin's add_file bytes instead of `host`
    std::string mod;    // the mod it comes from (a built-in option mod's refusal names it)
    bool builtin = false;   // from a built-in option mod (one may replace its base's files)
};

std::vector<File> g_files;              // stable: Aurora keeps the userData pointers
std::vector<AuroraOverlayFile> g_overlay;
std::vector<ffcc::plugins::File> g_plugin_files;   // what the plugins registered (stable once loaded)
unsigned long long g_digest = 0;

// An open overlay file: a host file, or a plugin's bytes in memory
struct Handle {
    FILE* f = nullptr;
    const std::vector<uint8_t>* mem = nullptr;
    int64_t pos = 0;
};
void* ov_open(void* user) {
    const File* f = static_cast<const File*>(user);
    if (f->mem) return new Handle{nullptr, f->mem, 0};
#ifdef _WIN32
    FILE* fp = _wfopen(f->host.c_str(), L"rb");
#else
    FILE* fp = std::fopen(f->host.c_str(), "rb");
#endif
    return fp ? new Handle{fp, nullptr, 0} : nullptr;
}
void ov_close(void* p) {
    Handle* h = static_cast<Handle*>(p);
    if (h->f) std::fclose(h->f);
    delete h;
}
int64_t ov_read(void* p, uint8_t* buf, size_t len) {
    Handle* h = static_cast<Handle*>(p);
    if (h->mem) {
        const int64_t left = int64_t(h->mem->size()) - h->pos;
        const size_t n = left <= 0 ? 0 : std::min(len, size_t(left));
        if (n) std::memcpy(buf, h->mem->data() + h->pos, n);
        h->pos += int64_t(n);
        return int64_t(n);
    }
    const size_t n = std::fread(buf, 1, len, h->f);
    return std::ferror(h->f) ? -1 : int64_t(n);
}
int64_t ov_seek(void* p, int64_t off, int32_t whence) {
    Handle* h = static_cast<Handle*>(p);
    if (h->mem) {
        const int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? h->pos : int64_t(h->mem->size());
        if (base + off < 0) return -1;
        h->pos = base + off;
        return h->pos;
    }
#ifdef _WIN32
    if (_fseeki64(h->f, off, whence) != 0) return -1;
    return _ftelli64(h->f);
#else
    if (fseeko(h->f, off, whence) != 0) return -1;
    return ftello(h->f);
#endif
}

void fnv(unsigned long long& h, const void* p, size_t n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ULL;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    return s;
}

std::vector<std::string> mod_names(const fs::path& dir) {
    std::vector<std::string> names;
    std::ifstream order(dir / "order.txt");
    if (order) {
        for (std::string line; std::getline(order, line);) {
            line = trim(line.substr(0, line.find('#')));
            if (!line.empty()) names.push_back(line);
        }
        return names;
    }
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_directory()) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

// mod.toml's `name`, `version`, `plugin`, `option` and `base` (one `key = "value"` a line; anything else is ignored)
struct Meta {
    std::string text;     // "Name@1.0"
    std::string plugin;   // the plugin DLL, a file at the mod's own root
    std::string option;   // "name=value[,name=value...]": loaded only while every option has its value
    std::string base;     // a built-in's base, another built-in folder loaded before it (its files replaced)
};

// options whose values other than off are a mod's (a mod.toml `option =
// "npc_talk=concurrent"`): on without such a mod loaded, the run stops (exit 7) instead of running
// the game's own scripts under the option's name
constexpr const char* kModOptions[] = {"npc_talk"};
std::string option_unmet(const std::string& provided) {
    for (const char* o : kModOptions) {
        if (!ffcc::options::on(o)) continue;
        const std::string want = std::string(o) + "=" + ffcc::options::get(o);
        if (("," + provided + ",").find("," + want + ",") == std::string::npos)
            return want + ": no mod provides it (tools/p7/npc_talk.py build; play.py builds it)";
    }
    return "";
}
Meta meta(const fs::path& toml) {
    std::ifstream in(toml);
    if (!in) return {};
    std::string name, version, plugin, option, base;
    for (std::string line; std::getline(in, line);) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"') v = v.substr(1, v.find('"', 1) - 1);
        if (key == "name") name = v;
        else if (key == "version") version = v;
        else if (key == "plugin") plugin = v;
        else if (key == "option") option = v;
        else if (key == "base") base = v;
    }
    return Meta{name + (version.empty() ? "" : "@" + version), plugin, option, base};
}

// A mod.toml `option` as its "NAME=VALUE" pairs, sorted (a built-in may serve several options at once)
std::vector<std::string> option_set(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t e = s.find(',', i);
        if (e == std::string::npos) e = s.size();
        const std::string kv = trim(s.substr(i, e - i));
        if (!kv.empty()) out.push_back(kv);
        i = e + 1;
    }
    std::sort(out.begin(), out.end());
    return out;
}
// True when the option NAME=VALUE names has that value in this run
bool holds(const std::string& kv) {
    const size_t eq = kv.find('=');
    if (eq == std::string::npos) return false;
    const std::string n = kv.substr(0, eq);
    return ffcc::options::get(n.c_str()) == kv.substr(eq + 1);
}

std::string lower(std::string key) {
    for (char& c : key)   // ASCII only: the CRT's tolower would clash with the game's MSL one at link
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return key;
}

// the release package's built-in option mods, <exe dir>/option-mods/<mod>/
// (tools/port/package.py builds them from the disc and ships them hollowed; the front door refills them
// with the exe). FFCC_MODS_BUILTIN=DIR names another folder, "-" none (a test's control). A dev build's
// bin/ has none, so its runs are unchanged.
fs::path builtin_dir() {
    if (const char* e = std::getenv("FFCC_MODS_BUILTIN"); e && *e) return std::string(e) == "-" ? fs::path() : fs::path(e);
    char p[4096] = {};
    const DWORD n = GetModuleFileNameA(nullptr, p, sizeof p - 1);
    if (!n) return {};
    return fs::path(std::string(p, n)).parent_path() / "option-mods";
}

struct Builtin {
    std::string name;
    fs::path root;
    bool base = false;   // loaded as another built-in's base (its own `option` not asked)
};
std::vector<std::string> builtin_names(const fs::path& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return names;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_directory()) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}
// The options a built-in option mod may serve: every registry row with a `needs` mod (port/options.cpp:
// max_players, npc_talk, mog_multiplayer), on, as "NAME=VALUE", sorted; less those `user` (the user's mods folder,
// empty: none) provides by a mod.toml `option`
std::vector<std::string> builtin_wants(const fs::path& user) {
    std::vector<std::string> wants;
    for (const auto& o : ffcc::options::registry())
        if (!o.needs.empty() && ffcc::options::on(o.name.c_str())) wants.push_back(o.name + "=" + ffcc::options::get(o.name.c_str()));
    std::error_code ec;
    if (!wants.empty() && !user.empty() && fs::is_directory(user, ec))
        for (const std::string& name : mod_names(user))
            for (const std::string& kv : option_set(meta(user / name / "mod.toml").option))
                wants.erase(std::remove(wants.begin(), wants.end(), kv), wants.end());
    std::sort(wants.begin(), wants.end());
    return wants;
}
// The built-in option mods to load: the one folder whose mod.toml `option` is exactly the wanted set (each
// combination of the served options has its own folder in the package, built over the scripts of the others: the
// mods replace the same scripts, so two built over the disc can't be stacked), after its `base` chain (a folder
// whose files it was built over: npc_talk_players8 over players8). None when no folder matches.
std::vector<Builtin> builtin_wanted(const std::vector<std::string>& wants) {
    std::vector<Builtin> out;
    const fs::path dir = builtin_dir();
    if (wants.empty()) return out;
    for (const std::string& name : builtin_names(dir)) {
        const Meta m = meta(dir / name / "mod.toml");
        if (option_set(m.option) != wants) continue;
        out.push_back(Builtin{name, dir / name, false});
        for (std::string b = m.base; !b.empty() && out.size() < 8; b = meta(dir / b / "mod.toml").base)
            out.insert(out.begin(), Builtin{b, dir / b, true});
        return out;
    }
    return out;
}

}  // namespace

bool builtin_serves(const std::string& kv) {
    const fs::path dir = builtin_dir();
    for (const std::string& name : builtin_names(dir)) {
        const std::vector<std::string> set = option_set(meta(dir / name / "mod.toml").option);
        if (std::find(set.begin(), set.end(), kv) != set.end()) return true;
    }
    return false;
}

std::string init() {
    const char* env = std::getenv("FFCC_MODS");
    const bool user_mods = env && *env;
    std::error_code ec;
    // the options on that a built-in option mod serves are served from there
    // when the user's mods don't provide them (one folder for the whole set, after its base); with neither,
    // nothing changes from before
    const std::vector<std::string> wants = builtin_wants(user_mods ? fs::path(env) : fs::path());
    const std::vector<Builtin> builtins = builtin_wanted(wants);
    if (builtins.empty() && !wants.empty() && !builtin_names(builtin_dir()).empty()) {
        std::string w;
        for (const std::string& kv : wants) w += (w.empty() ? "" : ",") + kv;
        status::set("mods_builtin_unmet", w.c_str());   // a package without this combination's folder
    }
    if (!user_mods && builtins.empty()) return option_unmet("");
    if (user_mods && !fs::is_directory(fs::path(env), ec)) return "FFCC_MODS is not a directory: " + std::string(env);
    std::map<std::string, File> by_path;   // lower-case disc path -> the winning file (later mods win)
    std::map<std::string, size_t> by_plugin;   // lower-case disc path -> its g_plugin_files index
    std::string list, metas, provided, unloaded, builtin_list;
    long long skipped = 0;
    g_plugin_files.clear();
    std::vector<Builtin> mods;   // name, folder: the user's in order, then the built-ins (a base before its mod)
    if (user_mods)
        for (const std::string& name : mod_names(fs::path(env))) mods.push_back(Builtin{name, fs::path(env) / name, false});
    const size_t n_user = mods.size();
    for (const Builtin& b : builtins) mods.push_back(b);
    for (size_t k = 0; k < mods.size(); ++k) {
        const std::string& name = mods[k].name;
        const fs::path& root = mods[k].root;
        const bool builtin = k >= n_user;
        if (!fs::is_directory(root, ec)) return "mod not found: " + name;
        const Meta m = meta(root / "mod.toml");
        if (!m.option.empty() && !mods[k].base) {   // an option's mod, loaded only while each option has its value
            const std::vector<std::string> set = option_set(m.option);
            if (!std::all_of(set.begin(), set.end(), holds)) {
                unloaded += (unloaded.empty() ? "" : ",") + name;
                continue;
            }
            for (const std::string& kv : set)
                if (("," + provided + ",").find("," + kv + ",") == std::string::npos)
                    provided += (provided.empty() ? "" : ",") + kv;
        }
        if (builtin && !m.plugin.empty()) return "built-in option mod " + name + " names a plugin (not allowed)";
        list += (list.empty() ? "" : ",") + name;
        if (builtin) builtin_list += (builtin_list.empty() ? "" : ",") + name;
        if (!m.text.empty()) metas += (metas.empty() ? "" : ",") + name + "=" + m.text;
        for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file()) continue;
            if (it.depth() == 0) {   // the mod's own root: mod.toml, notes, a plugin; never a disc file
                ++skipped;
                continue;
            }
            const std::string rel = "/" + fs::relative(it->path(), root, ec).generic_string();
            const std::string key = lower(rel);
            const unsigned long long size = it->file_size(ec);
            if (size > 0xFFFFFFFFULL) return "file larger than 4 GiB: " + it->path().string();
            // a built-in option mod is built over the disc's files (or its base's): over another mod's file it
            // would undo that mod
            if (builtin && by_path.count(key) && !by_path[key].builtin)
                return "the built-in " + name + " mod replaces " + rel + ", which the mod " + by_path[key].mod +
                       " replaces too: build " + name + " over your mods (tools/p7/npc_talk.py build --base) into your "
                       "mods folder";
            by_path[key] = File{rel, it->path(), size, nullptr, name, builtin};
            by_plugin.erase(key);
        }
        if (ec) return "cannot read mod " + name + ": " + ec.message();
        if (!m.plugin.empty()) {   // the mod's plugin, after its loose files (its own files win over them)
            const size_t first = g_plugin_files.size();
            if (const std::string why = ffcc::plugins::load(name, root, m.plugin, g_plugin_files); !why.empty()) return why;
            for (size_t i = first; i < g_plugin_files.size(); ++i) {
                const ffcc::plugins::File& pf = g_plugin_files[i];
                const std::string key = lower(pf.disc);
                unsigned long long size = pf.data.size();
                if (pf.from_host) size = fs::file_size(pf.host, ec);
                if (ec || size > 0xFFFFFFFFULL) return "plugin file unreadable or over 4 GiB: " + pf.disc;
                by_path[key] = File{pf.disc, pf.host, size, nullptr, name};
                by_plugin[key] = i;
            }
        }
    }
    if (const std::string why = option_unmet(provided); !why.empty()) return why;
    if (const std::string why = ffcc::plugins::start(); !why.empty()) return why;
    for (auto& [key, i] : by_plugin)   // the plugins' files settled: their bytes in place of a host file
        if (!g_plugin_files[i].from_host) by_path[key].mem = &g_plugin_files[i].data;
    g_files.clear();
    g_files.reserve(by_path.size());
    unsigned long long h = 1469598103934665603ULL, bytes = 0;
    std::vector<char> buf(1 << 16);
    for (auto& [key, f] : by_path) {
        g_files.push_back(f);
        fnv(h, key.data(), key.size() + 1);
        fnv(h, &f.size, sizeof f.size);
        if (f.mem) {
            fnv(h, f.mem->data(), f.mem->size());
        } else {
            std::ifstream in(f.host, std::ios::binary);
            while (in) {
                in.read(buf.data(), std::streamsize(buf.size()));
                fnv(h, buf.data(), size_t(in.gcount()));
            }
        }
        bytes += f.size;
    }
    g_digest = g_files.empty() ? 0 : h;
    static const AuroraOverlayCallbacks cbs{&ov_open, &ov_close, &ov_read, &ov_seek};
    aurora_dvd_overlay_callbacks(&cbs);
    g_overlay.clear();
    for (File& f : g_files) g_overlay.push_back(AuroraOverlayFile{f.disc.c_str(), &f, size_t(f.size)});
    std::vector<s32> nums(g_overlay.size(), -1);
    aurora_dvd_overlay_files(g_overlay.data(), g_overlay.size(), nums.data());
    int replaced = 0, added = 0, refused = 0;
    for (s32 n : nums) {
        if (n < 0) ++refused;
        else if (n < aurora_dvd_base_entry_count()) ++replaced;
        else ++added;
    }
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", g_digest);
    if (user_mods) status::set("mods_dir", env);
    if (!builtin_list.empty()) {   // the option mods served from the exe's option-mods folder
        status::set("mods_builtin", builtin_list.c_str());
        status::set("mods_builtin_dir", builtin_dir().string().c_str());
    }
    status::set("mods_list", list.c_str());
    status::set("mods_meta", metas.c_str());
    status::set("mods_skipped", skipped);
    status::set("mods_files", static_cast<long long>(g_files.size()));
    status::set("mods_replaced", static_cast<long long>(replaced));
    status::set("mods_added", static_cast<long long>(added));
    status::set("mods_refused", static_cast<long long>(refused));
    status::set("mods_bytes", static_cast<long long>(bytes));
    status::set("mods_digest", hex);
    if (!unloaded.empty()) status::set("mods_option_unloaded", unloaded.c_str());   // their option off
    if (!provided.empty()) status::set("mods_options", provided.c_str());
    return refused ? std::to_string(refused) + " mod file(s) refused by the DVD overlay" : "";
}

unsigned long long digest() { return g_digest; }
int files() { return int(g_files.size()); }
int plugins() { return ffcc::plugins::count(); }

}  // namespace ffcc::mods
