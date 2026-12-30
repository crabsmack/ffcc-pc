// port/p5/drawonly.h: P-W1: the picture options' draw-only state kept outside the game's memory
// (drawonly.cpp). No host library headers: the game's files include this with the game's include order.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// CMapMng::SetViewMtx: the picture's (widened) scaled view matrices, or nullptr when the picture's cull
// is the game's (no picture option widens it this pass)
void port_map_cull_set(const float (*primary)[4], const float (*secondary)[4]);
// 1 while the picture's map cull differs from the game's (the two are computed, the picture's kept here)
int port_map_cull_dual(void);
// FFCC_P5_DRAWONLY_PLANT=mapcull: the widened cull written into the game's memory (the control)
int port_map_cull_plant(void);
// the picture's scaled view matrix: 0 primary (the octrees), 1 secondary (the map objects)
void port_map_cull_mtx(int which, float (*out)[4]);
// COctTree::SetDrawFlag: a buffer of count bytes for the picture's node flags of tree (its index in
// g_MapMng.m_octTreeArray, pool its node array), filled by the caller, then done (valid, how many differ
// from the game's); off: the game's flags are the picture's
unsigned char* port_oct_render_bits(int tree, const void* pool, int count);
void port_oct_render_done(int tree, int valid, int differ);
void port_oct_render_off(int tree);
// the draw sites: node's draw flag as the picture has it (gameBit when the picture's is the game's)
int port_oct_drawn(int tree, const void* pool, int node, int gameBit);
// CMapObj::SetDrawFlag / CMapObj::Draw: the same for the map objects' m_showFlags & 4
void port_mapobj_render(int index, int valid, int bit, int gameBit);
int port_mapobj_drawn(int index, int gameBit);

// A draw-only value lent to the game's memory for a draw: the n bytes at p saved, value written; every
// lent value goes back (last in, first out) at port_drawonly_return (the split camera's particle sort
// depths, read by pppSetDrawEnv while the set draws)
void port_drawonly_lend(void* p, const void* value, unsigned n);
void port_drawonly_return(void);
// The split camera's particle sets (partMng.cpp): a set marked as drawn this pass only for the split
// camera; its draw keeps the bytes it may write (pppPart.cpp pppPortKeepSplitSet: n bytes at p, any size)
// and puts them back after (keep_return: every kept range, last in first out)
void port_drawonly_split_mark(const void* mng);
int port_drawonly_split_is(const void* mng);
void port_drawonly_split_clear(void);
void port_drawonly_keep(void* p, unsigned n);
void port_drawonly_keep_return(void);
// The write check (FFCC_P5_DRAWONLY_CHECK=1): the scenegraph's boundaries (system.cpp), priority -1 at
// a pass's start, flags the order's (flags & 1: it draws), phase 0 before the order, 1 after
void port_drawonly_order(int priority, unsigned flags, int phase);
// 1 when FFCC_P5_DRAWONLY_PLANT names this control (texobj, mapcull, lend, matlend)
int port_drawonly_plant_is(const char* name);

#ifdef __cplusplus
}
#endif
