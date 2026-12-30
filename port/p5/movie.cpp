// port/p5/movie.cpp: the movie filter: smoothing for the
// game's movies, an option.
//
// The game draws its THP movie (dvd/movie/ffcc_op.thp, the opening, 640x448: wm_menu.cpp opens it;
// THPSimple.cpp's THPSimpleDrawCurrentFrame calls THPGXYuv2RgbDraw) from three I8 textures, Y at the
// movie's size and U, V at half, each sampled with GX_NEAR (game/src/THPDraw.cpp). At 1x that is the
// console's picture (Y 1:1, chroma doubled); above 1x (resolution 2x-4x, or `window` in a large window)
// every texel is a visible block. movie_filter (port/options.cpp: game | smooth; env FFCC_MOVIE_FILTER):
//   game    the game's texture objects, as before (the off value)
//   smooth  each of the three is loaded from a host-side copy initialised with GX_LINEAR filters, so
//           the GPU interpolates Y and the chroma between texels (bilinear); and the movie's projection
//           cancels Aurora patch 0017's pixel centre for its quad (below)
// Render-only: the game's texture objects and its projection matrix (locals on the game thread's
// stack, in the snapshot of the parked stacks) are never written by the option; the copies are the
// port's own statics. Status: movie_filter, movie_filter_loads (texture loads from the copies),
// movie_filter_centre (the projection's shift, in the game's pixels).
//
// The pixel centre. Patch 0017 moves every vertex 1/12 render pixel left and up (the console's 7/12
// pixel centre, as Dolphin). Under the game's GX_NEAR that changes no texel (game at 7/12 vs 1/2: equal
// on every pixel), but a bilinear Y sampled 1:1 then takes 1/12 of the neighbouring texel at every edge:
// measured on title_movie rows 3,600 / 4,500 / 5,400 at 1x: luma
// within 2 LSB of the game's on 0.98206 of the pixels (max 18.2), and with the centre at 1/2 (the
// plant pixel_center_half) on 0.99999 (max 3.5): the chroma's interpolation costs nothing, the offset all
// of it. So with smooth the movie's ortho projection is moved back by the same 1/12 render pixel (1/(12
// s) of the game's pixel at render scale s: the EFB's fb_height over the movie's 448): this quad samples
// at texel centres, every other draw keeps the console's centre.
//
// Env (the check's controls, tools/port/visual_pictures.py --part movie): FFCC_MOVIE_PLANT=nearest
// keeps smooth's copies at GX_NEAR (the copy path taken, the filter not changed): its blockiness must
// fail the bound; FFCC_MOVIE_PLANT=centre keeps 0017's centre for the movie: its 1x luma must fail.
#include "movie.h"

#include <aurora/aurora.h>
#include <dolphin/gx.h>
#include <dolphin/mtx.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../options.h"
#include "../status.h"

namespace {

struct Settings {
    bool smooth = false;
    bool plantNearest = false;
    bool plantCentre = false;
};

Settings& settings() {
    static Settings s = [] {
        Settings r;
        r.smooth = ffcc::options::get("movie_filter") == "smooth";
        const char* p = std::getenv("FFCC_MOVIE_PLANT");
        r.plantNearest = p && !std::strcmp(p, "nearest");
        r.plantCentre = p && !std::strcmp(p, "centre");
        if (r.smooth) ffcc::status::set("movie_filter", "smooth");
        if (p && *p) ffcc::status::set("movie_filter_plant", p);
        return r;
    }();
    return s;
}

GXTexObj g_copy[GX_MAX_TEXMAP];   // the host-side copies (never the game's)
long long g_loads = 0;
Mtx44 g_proj;                     // the movie's projection with smooth (never the game's matrix)
float g_shift = -1.0f;

}  // namespace

extern "C" void port_gx_load_tex_obj(GXTexObj* obj, GXTexMapID id);   // drawonly.cpp: the object's id is kept there

extern "C" void port_thp_load_texobj(GXTexObj* obj, GXTexMapID map) {
    const Settings& s = settings();
    if (!s.smooth || map < 0 || map >= GX_MAX_TEXMAP) {
        port_gx_load_tex_obj(obj, map);
        return;
    }
    GXTexObj& c = g_copy[map];
    std::memcpy(&c, obj, sizeof c);
    const GXTexFilter f = s.plantNearest ? GX_NEAR : GX_LINEAR;
    GXInitTexObjLOD(&c, f, f, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
    port_gx_load_tex_obj(&c, map);
    ffcc::status::set("movie_filter_loads", ++g_loads);
}

extern "C" void port_thp_set_projection(Mtx44 proj, f32 width, f32 height) {
    const Settings& s = settings();
    if (!s.smooth || s.plantCentre) {
        GXSetProjection(proj, GX_ORTHOGRAPHIC);
        return;
    }
    // THPGXYuv2RgbSetup's C_MTXOrtho(0, height, 0, width) moved by d game pixels right and down: patch
    // 0017's clip-space move (-(1/6) / render width, +(1/6) / render height) cancelled exactly
    // (the render scale: the EFB's height over the movie's logical one, Aurora's viewport mapping)
    const AuroraWindowSize ws = aurora_get_window_size();
    const float sc = ws.fb_height && height > 0.0f ? float(ws.fb_height) / height : 1.0f;
    const float d = 1.0f / (12.0f * sc);
    C_MTXOrtho(g_proj, -d, height - d, -d, width - d, 0.0f, -1.0f);
    GXSetProjection(g_proj, GX_ORTHOGRAPHIC);
    if (d != g_shift) {
        g_shift = d;
        char text[32];
        std::snprintf(text, sizeof text, "%.5f", d);
        ffcc::status::set("movie_filter_centre", text);
    }
}
