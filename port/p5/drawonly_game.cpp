// port/p5/drawonly_game.cpp: P-W1: the draw-only fields of the game's managers, named
// for the portable digest (read as 0 there; port/p6/state.h add_drawonly). Compiled with the game's
// flags (tools/port/build.py GAME_FLAG_PORT): the offsets are this build's own (the Windows exe and the
// Linux ELF alike).
//
// What the drawing leaves in the game's statics, measured (
// dungeon, widescreen=16:9 and draw_distance=far against off, 9 dumps; mp2_apart, split_camera=on):
//   CCameraPcs  the full-screen shadow's fit (drawShadowBegin, 0x2E): the shadow camera, the span, the
//               texture and depth matrices (drawShadowEnd 0x32, drawShadowChrBegin 0x39), the caster
//               rectangle and the blended depth; the shadow's texture objects (GXInitTexObj each frame)
//   CMaterialMan its per-draw state: the normal array, the TEV bits and stages, the shadow and
//               full-screen shadow matrices, texture slots and ids, the model-view matrix, the blend,
//               fog and colour of the material set last
//   CLightPcs   the GX light objects built for the draw (GXInitLight*: view-space positions, colours)
//               and how many were loaded
// Each one is judged by the write check (port/p5/drawonly.cpp: written only inside drawing orders).
#include "ffcc/materialman.h"
#include "ffcc/p_camera.h"
#include "ffcc/p_light.h"

#include "../gekko/ps.h"

extern "C" void port_state_add_drawonly(const void* p, unsigned long long n, const char* name);

struct PortDrawOnly {   // CMaterialMan's friend (materialman.h, TARGET_PC)
    static void add(const void* lo, const void* hi, const char* name) {
        const char* a = static_cast<const char*>(lo);
        const char* b = static_cast<const char*>(hi);
        if (b > a) port_state_add_drawonly(a, static_cast<unsigned long long>(b - a), name);
    }
    template <class T>
    static void whole(const T& x, const char* name) {
        add(&x, reinterpret_cast<const char*>(&x) + sizeof(T), name);
    }
    PortDrawOnly() {
        // CCameraPcs: the full-screen shadow's fit and what drawShadowEnd derives from it
        CCameraPcs& c = CameraPcs;
        whole(c.m_shadowCamera, "d:CameraPcs.m_shadowCamera");
        whole(c.m_fullScreenShadow.m_texObjs, "d:CameraPcs.m_fullScreenShadow.m_texObjs");
        whole(c.m_fullScreenShadow.m_span, "d:CameraPcs.m_fullScreenShadow.m_span");
        add(&c.m_fullScreenShadow.m_shadowTexMtx, reinterpret_cast<const char*>(&c.m_fullScreenShadow.m_depthScaleMtx) +
            sizeof(c.m_fullScreenShadow.m_depthScaleMtx), "d:CameraPcs.m_fullScreenShadow.m_shadowTexMtx..m_depthScaleMtx");
        add(&c.m_shadowRectBound, reinterpret_cast<const char*>(&c.m_fullScreenShadowDepth) + sizeof(c.m_fullScreenShadowDepth),
            "d:CameraPcs.m_shadowRectBound..m_fullScreenShadowDepth");
        // CMaterialMan: its per-draw state (not the vtable, the reflection vector, the under-water texture
        // and its matrix, set at load, nor its memory stage)
        CMaterialMan& m = MaterialMan;
        whole(m.m_normals, "d:MaterialMan.m_normals");
        whole(m.m_stdEnvTevBit, "d:MaterialMan.m_stdEnvTevBit");
        whole(m.m_activeEnvTevBit, "d:MaterialMan.m_activeEnvTevBit");
        whole(m.m_curEnvTevBit, "d:MaterialMan.m_curEnvTevBit");
        add(&m.m_vtxDescMode, &m.m_fullScreenShadowMtx0, "d:MaterialMan.m_vtxDescMode..m_numTevStage");
        add(&m.m_fullScreenShadowMtx0, &m.m_fullScreenShadowTexObj0, "d:MaterialMan.m_fullScreenShadowMtx0..1");
        add(&m.m_fullScreenShadowTexObj0, &m.m_manaParaboloidTexMapId, "d:MaterialMan.m_fullScreenShadowTexObj0..1");
        whole(m.m_manaParaboloidTexMapId, "d:MaterialMan.m_manaParaboloidTexMapId");
        whole(m.m_manaParaboloidTexCoordId, "d:MaterialMan.m_manaParaboloidTexCoordId");

        // the mana effect's texture objects: set by its draw (pppMana2) and reset to 0 by its destructor
        // in the particle calc (pppDestructMana2, 0x1D): read only by MaterialMan's material setup while
        // drawing (materialman.cpp, the GXLoadTexObj calls); proven by the code, not the write check
        whole(m.m_manaParaboloidTexObj0, "g:MaterialMan.m_manaParaboloidTexObj0");
        whole(m.m_manaParaboloidTexObj1, "g:MaterialMan.m_manaParaboloidTexObj1");
        // the mana reflection's alpha: set by the mana effect in the particle calc (pppMana2, 0x1D) and
        // read only by MaterialMan's material setup while drawing (the TEV colour, materialman.cpp)
        whole(m.m_reflectionAlpha, "g:MaterialMan.m_reflectionAlpha");
        add(&m.m_modelViewITMtx, &m.m_fullShadowTevColor, "d:MaterialMan.m_modelViewITMtx..m_bumpTexCoordIds");
        add(&m.m_fullShadowTevColor, &m.m_materialStage, "d:MaterialMan.m_fullShadowTevColor..m_color213");
        // CLightPcs: the GX light objects of the diffuse and scene lights, and the loaded count and mask
        CLightPcs& l = LightPcs;
        // the bump-map texture matrices of the object drawn last (SetBumpTexMatirx: COctTree::Draw,
        // CMapObj::Draw; measured: mp2_apart, split_camera=on, from tick 7,070)
        add(&l.m_bumpTexMtx0, &l.m_numDiffuse, "d:LightPcs.m_bumpTexMtx0..m_bumpIndTexMtx");
        add(&l.m_loadedLightCount, reinterpret_cast<const char*>(&l.m_loadedLightMask) + sizeof(l.m_loadedLightMask),
            "d:LightPcs.m_loadedLightCount..m_loadedLightMask");
        // the GX light objects: built by GXInitLight* (the map's calc sets its lights, 0x1E; CLightPcs::draw,
        // 0x2A; CMapObj::Draw places a scene light at the object it draws) and read only by
        // GXLoadLightObjImm (p_light.cpp): opaque GX state, proven by the code, not the write check
        for (int i = 0; i < 8; ++i) whole(l.m_diffuseLights[i].m_gxLightObj, "g:LightPcs.m_diffuseLights[].m_gxLightObj");
        for (int i = 0; i < 0x20; ++i) whole(l.m_sceneLights[i].m_gxLightObj, "g:LightPcs.m_sceneLights[].m_gxLightObj");
        // the map object drawn last's fade light (SetMapColorAlpha: CMapObj::Draw): built and loaded in the one
        // call, read nowhere else (which map objects are drawn follows the picture)
        whole(l.m_mapLightObj, "d:LightPcs.m_mapLightObj");
        // the paired-single formats (port/gekko/ps.h): set right before every use (CModel::CalcSkin and calcMatrix,
        // the fur's draw), so what stays is whichever model came last: a furry one the picture shows or not
        whole(gekko::g_gqr, "g:gekko::g_gqr");
    }
};

static PortDrawOnly s_portDrawOnly;   // at static initialization, before the table is built
