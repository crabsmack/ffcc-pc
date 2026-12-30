#ifndef _PPP_YMMANA_H_
#define _PPP_YMMANA_H_

#include "ffcc/chara.h"
#include "ffcc/pppVec.h"

#include <dolphin/gx.h>
#include <dolphin/mtx.h>

struct _pppCtrlTable;
struct PYmMana;
struct CTexture;
struct CGObject;

struct pppYmManaStep {
    u8 m_pad00[4];
    s32 m_sourceTextureId2;
    s32 m_sourceTextureId1;
    s32 m_sourceTextureId0;
    s32 m_sourceTextureId3;
    s32 m_sourceTextureId4;
    s32 m_sourceTextureId5;
    u8 m_type;
    u8 m_pad1D[7];
    s32 m_envTextureId0;
    s32 m_envTextureId1;
    float m_waterScale;
    float m_waterOffset;
    float m_rippleLevel;
    u8 m_map21Flag;
    u8 m_pad39[3];
    GXColor m_baseColor;
};

#if TARGET_PC
#include "../../../port/dm/gc_ptr.h"  // GCPtr<T>: GameCube 32-bit pointer slots
#endif
struct VYmMana {
#if TARGET_PC
    GCPtr<CGObject> m_object;
    GCPtr<void> m_manager;
    GCPtr<CTexture> m_sourceTextures[6];
    GCPtr<GXTexObj> m_baseParaboloidTexObjs;
    GCPtr<void> m_paraboloidMap;
    GCPtr<GXTexObj> m_generatedTexObj0;
    GCPtr<GXTexObj> m_generatedTexObj1;
    GCPtr<void> m_generatedTexture0;
    GCPtr<void> m_generatedTexture1;
    GXColor m_runtimeColor;
    GCPtr<Vec> m_positions;
    GCPtr<Vec> m_normals;
    GCPtr<Vec> m_reflectionVec;
    GCPtr<float> m_waterHeightA;
    GCPtr<float> m_waterHeightB;
    GCPtr<u16> m_indices;
    GCPtr<Vec2d> m_texCoord0;
    GCPtr<Vec2d> m_texCoord1;
    GCPtr<GXColor> m_colors;
    GCPtr<void*> m_displayListCopies;
    GCPtr<Vec> m_meshReflectionVec;
    GCPtr<GXColor> m_meshColors;
    GCPtr<S16Vec2d> m_meshTexCoords0;
    GCPtr<S16Vec2d> m_meshTexCoords1;
    GCPtr<pppYmManaStep> m_step;
    GCPtr<GXTexObj> m_captureTexObjs;
    GCPtr<CTexture> m_envTexture0;
    GCPtr<CTexture> m_envTexture1;
#else
    CGObject* m_object;
    void* m_manager;
    CTexture* m_sourceTextures[6];
    GXTexObj* m_baseParaboloidTexObjs;
    void* m_paraboloidMap;
    GXTexObj* m_generatedTexObj0;
    GXTexObj* m_generatedTexObj1;
    void* m_generatedTexture0;
    void* m_generatedTexture1;
    GXColor m_runtimeColor;
    Vec* m_positions;
    Vec* m_normals;
    Vec* m_reflectionVec;
    float* m_waterHeightA;
    float* m_waterHeightB;
    u16* m_indices;
    Vec2d* m_texCoord0;
    Vec2d* m_texCoord1;
    GXColor* m_colors;
    void** m_displayListCopies;
    Vec* m_meshReflectionVec;
    GXColor* m_meshColors;
    S16Vec2d* m_meshTexCoords0;
    S16Vec2d* m_meshTexCoords1;
    pppYmManaStep* m_step;
    GXTexObj* m_captureTexObjs;
    CTexture* m_envTexture0;
    CTexture* m_envTexture1;
#endif
    u8 _pad84[4];
    Mtx m_waterMtx;
    Mtx m_reflectionMtx;
    u8 m_manaAlpha;
    u8 _padE9[3];
    u32 m_paraboloidMapSize;
    u32 m_displayListSize;
    u8 m_paraboloidReady;
    u8 _padF5[3];
#if TARGET_PC
    GCPtr<CGObject> m_attachedObject;
#else
    CGObject* m_attachedObject;
#endif
    GXColor m_shadowColor;
    GXColor m_baseColor;
};


#ifdef __cplusplus
extern "C" {
#endif

void pppConstructYmMana(PYmMana*, _pppCtrlTable*);
void pppDestructYmMana(PYmMana*, _pppCtrlTable*);
void pppFrameYmMana(PYmMana*, pppYmManaStep*, _pppCtrlTable*);
void pppRenderYmMana(PYmMana*, pppYmManaStep*, _pppCtrlTable*);

#ifdef __cplusplus
}
#endif

#endif // _PPP_YMMANA_H_
