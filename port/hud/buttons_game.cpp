// port/hud/buttons_game.cpp: the drawing half of buttons.h, compiled with the game's flags and headers (tools/port/build.py
// GAME_FLAG_PORT): the game's own rectangle, so that whatever moves the display (widescreen, the split camera) moves these.
#include "ffcc/gxfunc.h"
#include "ffcc/p_menu.h"

#include <dolphin/gx.h>
#include <dolphin/mtx.h>

#include "buttons.h"

extern "C" int port_button_draw(int tex, int button, int player, float cx, float cy, float size) {
    const GXTexObj* picture = port_button_texture(button, player);
    if (!picture) return 0;
    // as CTextureMan::SetTextureTev for a texture without a palette, through the game's wrappers, which remember what is set
    GXSetNumIndStages(0);
    GXSetNumTevStages(1);
    GXSetTevDirect(GX_TEVSTAGE0);
    _GXSetTevOp(GX_TEVSTAGE0, GX_MODULATE);
    _GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
    _GXSetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
    GXTexObj copy = *picture;
    GXLoadTexObj(&copy, GX_TEXMAP0);
    Mtx m;
    PSMTXScale(m, 1.0f / size, 1.0f / size, 1.0f);
    GXLoadTexMtxImm(m, GX_TEXMTX0, GX_MTX2x4);
    MenuPcs.DrawRect(0, cx - size * 0.5f, cy - size * 0.5f, size, size, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f);
    MenuPcs.SetTexture(static_cast<CMenuPcs::TEX>(tex));
    return 1;
}
