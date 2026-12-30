// port/hud/mphud.h: the native multiplayer HUD.
// 
// The option `hud` (port/options.h): off (the classic GBA panes, port/gba/panes.h: every run that does
// not name it, and play's default) | native:
//   minimap   one, top centre: the area map (Joybus.m_fileBaseB, the radar's own file) and the
//             markers from the GameCube's GbaQue (port/hud/minimap.h), never from the clients (a
//             client in a menu stops getting positions): every active player (m_playerData[c]) in
//             its colour, and the enemies and treasure the players' GBAs are sent: the union over
//             the active channels c of GetEnemyPos / GetTreasurePos's filter for c (its kind
//             m_radarType[c], the window around c's position). The window: the players' bounding box
//             plus the GBA radar's reach (+-0x50, +-0x40), at least the radar's 160 x 128, centred on
//             the box's middle, scaled into the panel. Shown while the stage runs (the JoyBus threads
//             run, m_scrInitEnd, a player active); in single mode only when tv_radar is off (the C3
//             radar draws it then).
//   strips    per player with a GBA, at the window's edge beside the game's own corner block for
//             that player (portrait, name, hearts; P1 top left, P2 top right, P3 bottom left, P4
//             bottom right; in multiplayer the TV shows only the current command's name, in a
//             fight, at y 96 / 288 of 448: the list lived on the GBA): below that for P1/P2 (from
//             112/448 of the height), above the bottom block for P3/P4 (ending at 376/448);
// the radar role,
//             the command list from the GameCube's caravan
//             (Game.m_scriptFoodBase[p]: slots, the selection m_currentCmdListIndex; the selection
//             exists only there) with the selected slot marked, as the TV's ring names them.
//   panels    level 1 menus: when a player's client runs (port/gba/core.h runs_client: emulated or
//             native) and its menu has the input (gMenuHasInput == 1) or it is in a shop, the smithy
//             or character making (gMode 1-3), the client's own picture (its latest finished frame)
//             nearest-scaled at the pane's place (the player's corner, panes.h's geometry); the
//             strip hides then. Private information: the bonus objective (the client's gBonusStr) is
//             drawn only with its own player's open panel, on a band joined to the panel's inner
//             edge (never over the client's picture, which may show it too).
//   panes     outside the stage (the title, link-up, the world map: no field to draw), every GBA's
//             picture as the classic pane.
//   players 5-8 (GBA ports 5-8 at max_players 8, the second JoyBus): the 8-player layout:
// their markers from their own GbaQue (view.h gbaque2) on
//             the one minimap, in four more colours; their strips beside players 1-4's, one strip
//             further toward the middle; with players 5-8 configured every strip sits below / above
//             their corner blocks' second row (mesmenu.cpp: to y 144 / from 312 of 448) with rows 2 s
//             apart instead of 3 s; their panels and panes where panes.h's pane_rect puts them
//             (beside players 1-4's, four across).
// Everything reads only: GbaQue and the caravans through port/hud/view.h, the clients by GBA symbol
// (read8/read32 at to_native: either backend); drawn with Aurora's ImGui at present, after the EFB
// capture point, so the game's EFB and state never see it.
//
// Env (checks and pictures):
//   FFCC_HUD_LOG=PATH   a CSV per present (hud_tests.py reads it): Q (GbaQue's bytes the minimap
//                       reads when they changed: per channel m_active and m_mapPosition, the
//                       enemies, the treasure, m_mapItemCount, m_scrInitEnd, m_radarType,
//                       m_singleMode), F (the minimap drawn: shown, window, markers), C (a strip's
//                       command list drawn), R (the caravan's raw fields by byte offset), G (each
//                       client's globals and latest frame, read for the log), P (a panel or pane
//                       drawn: the CRC of the pixels drawn), B (private text drawn: where, whose),
//                       and with players 5-8 configured L (each strip / menu panel / pane drawn:
//                       L,row,present,port,kind,x,y,w,h; tools/p7/players_live.py --hud)
//   FFCC_HUD_PLANT=stale_marker   the minimap's first enemy marker from the previous present's GbaQue
//                  wrong_panel    each open panel shows the next GBA's picture and bonus text
//   FFCC_HUD_SHOTS=DIR, FFCC_HUD_SHOT_ROWS=R1,R2,..   at the first present of each row >= Ri (with the
//                       HUD on or off): a present readback DIR/rowNNNNNN.rgba, each GBA's latest
//                       frame DIR/rowNNNNNN.p<c>.rgba, GbaQue's bytes DIR/rowNNNNNN.que, the area map
//                       file DIR/rowNNNNNN.mcd and DIR/rowNNNNNN.json (sizes, the clients' globals,
//                       the command lists): the mock-ups' material (game output: under <artifacts>)
// Status: hud_presents, hud_minimap_shown, hud_markers, hud_strips, hud_panels_menu,
// hud_panels_pane, hud_private_drawn, hud_plant, hud_shots; with players 5-8 configured hud_seats
// {pN_strip|pN_menu|pN_pane: presents}.
#pragma once

#include <aurora/aurora.h>

namespace ffcc::hud::mp {

void configure(AuroraConfig& config);
bool on();
void compose(long long row);   // each present between aurora_begin_frame and aurora_end_frame
void after_present();          // collects a shot's readback
void finish(void (*present)());

}  // namespace ffcc::hud::mp
