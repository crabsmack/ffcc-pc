// port/p5/movie.h: the movie filter (contract in movie.cpp). game/src/THPDraw.cpp's three
// texture loads go through port_thp_load_texobj under TARGET_PC.
#pragma once

#include <dolphin/gx.h>
#include <dolphin/mtx.h>

#ifdef __cplusplus
extern "C" {
#endif

// GXLoadTexObj(obj, map), or with movie_filter=smooth the same texture loaded from a host-side copy
// with linear filtering (the game's texture object untouched).
void port_thp_load_texobj(GXTexObj* obj, GXTexMapID map);

// GXSetProjection(proj, GX_ORTHOGRAPHIC), or with movie_filter=smooth the movie's ortho projection over
// width x height moved back by the 1/12 render pixel Aurora patch 0017 moves every vertex (movie.cpp).
void port_thp_set_projection(Mtx44 proj, f32 width, f32 height);

#ifdef __cplusplus
}
#endif
