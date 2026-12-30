#ifndef _PPP_SCREENBREAK_H_
#define _PPP_SCREENBREAK_H_

#include "dolphin/gx.h"
#include "dolphin/mtx.h"
#include "dolphin/types.h"

struct _pppCtrlTable;
struct _pppPObject;
struct ScreenBreakPiece;

typedef _pppPObject pppScreenBreak;

struct PScreenBreak {
    s32 m_graphId;
    s32 m_dataValIndex;
    u8 m_initWork;
    u8 _pad9[3];
    float m_stepValue;
    float m_arg3;
    float m_graphPayload;
    float m_gravityScale;
    u8 m_pad1C[4];
    Vec m_gravityDir;
    u8 m_pad2C[4];
    float m_gravityAmount;
    u8 m_angleRand;
    u8 m_pad35[3];
    float m_speedBase;
    float m_speedRand;
};

#if TARGET_PC
#include "../../../port/dm/gc_ptr.h"  // GCPtr<T>: GameCube 32-bit pointer slots
#endif
struct VScreenBreak {
    float m_graphValue0;
    float m_graphValue1;
    float m_graphValue2;
#if TARGET_PC
    GCPtr<ScreenBreakPiece> m_pieces;
    GCPtr<GXTexObj> m_backBufferTexObj;
#else
    ScreenBreakPiece* m_pieces;
    GXTexObj* m_backBufferTexObj;
#endif
    u8 m_pad14[4];
    Vec m_extent;
    u8 m_backBufferReady;
    u8 m_pad25[3];
    GXColor m_color;
};

#ifdef __cplusplus
extern "C" {
#endif

void pppConScreenBreak(pppScreenBreak* screenBreak, _pppCtrlTable* ctrl);
void pppCon2ScreenBreak(pppScreenBreak* screenBreak, _pppCtrlTable* ctrl);
void pppDesScreenBreak(pppScreenBreak* screenBreak, _pppCtrlTable* ctrl);
void pppFrameScreenBreak(pppScreenBreak* screenBreak, PScreenBreak* step, _pppCtrlTable* ctrl);
void pppRenderScreenBreak(pppScreenBreak* screenBreak, PScreenBreak* step, _pppCtrlTable* ctrl);

#ifdef __cplusplus
}
#endif

#endif // _PPP_SCREENBREAK_H_
