// port/texture_packs.h: the texture packs a player has, for the launcher's Options page and the options during the game
// (the user's try-out of 2026-12-31): each folder of <user>/textures with a texture in Dolphin's format in it.
// GCCE01, the folder a pack for Dolphin comes in, is texture_pack's "on"; another one is named by its path.
#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace ffcc::texpacks {

struct Pack {
    std::string value, name;   // texture_pack's value, and the folder's name
};

namespace detail {
struct Look {
    int depth;
    bool found;
};
// stops at the first texture (tex1_*.dds or .png), so a large pack costs no more than a small one
inline SDL_EnumerationResult SDLCALL look(void* p, const char* dir, const char* name) {
    Look& l = *static_cast<Look*>(p);
    const size_t n = std::strlen(name);
    if (!SDL_strncasecmp(name, "tex1_", 5) && n > 9 && (!SDL_strcasecmp(name + n - 4, ".dds") || !SDL_strcasecmp(name + n - 4, ".png"))) {
        l.found = true;
        return SDL_ENUM_SUCCESS;
    }
    if (l.depth > 0 && !std::strchr(name, '.')) {   // a folder, or a file without an ending (which opens as none)
        Look in{l.depth - 1, false};
        SDL_EnumerateDirectory((std::string(dir) + name).c_str(), &look, &in);
        if (in.found) {
            l.found = true;
            return SDL_ENUM_SUCCESS;
        }
    }
    return SDL_ENUM_CONTINUE;
}
inline SDL_EnumerationResult SDLCALL names(void* p, const char*, const char* name) {
    static_cast<std::vector<std::string>*>(p)->push_back(name);
    return SDL_ENUM_CONTINUE;
}
}  // namespace detail

inline bool has_textures(const std::string& dir) {
    detail::Look l{4, false};
    SDL_EnumerateDirectory(dir.c_str(), &detail::look, &l);
    return l.found;
}

// GCCE01 first ("on"), then the others by name. A path with other than ASCII letters is left out: the option's own
// check of the folder (port/options.cpp) reads it in the system's code page.
inline std::vector<Pack> find(const std::string& user) {
    std::vector<std::string> dirs;
    std::string root = user + "/textures";
#ifdef _WIN32
    std::replace(root.begin(), root.end(), '\\', '/');   // the launcher and the game name a pack alike
#endif
    SDL_EnumerateDirectory(root.c_str(), &detail::names, &dirs);
    std::sort(dirs.begin(), dirs.end());
    std::vector<Pack> out;
    for (const std::string& d : dirs) {
        const std::string path = root + "/" + d;
        const bool main = !SDL_strcasecmp(d.c_str(), "GCCE01");
        const bool ascii = std::all_of(path.begin(), path.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
        if ((!main && !ascii) || !has_textures(path)) continue;
        if (main) out.insert(out.begin(), {"on", d});
        else out.push_back({path, d});
    }
    return out;
}

// the last folder of a path, for a value that is one
inline std::string folder_name(const std::string& path) {
    const size_t e = path.find_last_not_of("/\\");
    if (e == std::string::npos) return path;
    const size_t s = path.find_last_of("/\\", e);
    return path.substr(s == std::string::npos ? 0 : s + 1, e - (s == std::string::npos ? 0 : s + 1) + 1);
}

}  // namespace ffcc::texpacks
