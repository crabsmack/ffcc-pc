// port/hud/menuview.h: the GBA menus in the single-player menu's place (the
// option menu_view).
// The GBA client still runs every menu: the same keys, the same request words to the GameCube,
// multiplayer's rules (no pause; the player's character follows the chalice while they are in a menu).
// This only draws, at present, after the EFB capture point, reading the clients by GBA symbol (either
// backend) and nothing of the game but GbaQue-free constants: presentation, free per peer.
//
// The option `menu_view` (port/options.h): off | large | native.
//   off     the panes / H1's panels as before.
//   large   (H2) online, while the local seat's menu has the input (gMenuHasInput == 1) or its client
//           is in a shop, the smithy or character making (gMode 1-3), that client's latest finished
//           frame centred on this peer's screen at the largest integer scale that fits, the field
//           dimmed behind it; that seat's corner pane / H1 panel is not drawn meanwhile.
//   native  (H3) the menu redrawn from the client's state in the single-player menu's art (its
//           textures and fonts from the disc, port/hud/menuart.h): online full screen over a
//           translucent backdrop. Screens not redrawn fall back to `large`. Redrawn: the field mode's menu (10), command list (1),
//           items (2), equipment (3), artifacts (4), stage artifacts (5), gil (6), favourites (7),
//           family (8), with the GBA's status window (STR, DEF, MAG, memories) beside 1-4; the
//           letters (9: the list and a letter's text; its dialogues are not) and the pause notice
//           (11) (mw2); the shop (gMode 2: its menu, the buy and sell lists with the info window and
//           the confirm), the smithy (gMode 3: the designs, a recipe and its confirm, the made
//           item's equip screen) and character making (gMode 1: name, gender, tribe and look,
//           trade, confirm, each with its refusal notice) (mw2): the help line at the
//           foot (an item's description: items, artifacts, the smithy's designs), character
//           making's banner, its L / R page buttons and the name's caret, and the letters' take
//           dialogue. Not redrawn: the radar and scouter, the letters' other dialogues (the take's
//           failure, answer, gift, send, error).
//           Online, while the local seat's menu is full screen (large or native), the other seats'
//           corner panes are not drawn (takes() answers true for them).
//
// Several players on one PC keep their GBAs' own menus whatever the option says: this menu is made for a
// whole screen.
//
// The local seat: online (FFCC_NET set) FFCC_NET_SEAT; FFCC_MENU_SEAT=S lays a corpus run out as seat
// S's online peer would (the checks; status menu_view_seat). Neither: local multiplayer.
//
// Env (checks and pictures):
//   FFCC_MENU_LOG=PATH   a CSV per present (tools/port/menu_tests.py reads it):
//     G,row,present,seat,client,menu,mode,screen,phase,frame,crc    each seat's client, read for the log
//                                                         apart from the drawing (crc: its latest
//                                                         finished frame's CRC-32)
//     M,row,present,seat,HEX     the client's raw state when it changed (menuview.cpp raw_state: the
//                                header words, gWindows, gSession, the screens' statics, LIST_BUF and
//                                DETAIL_BUF's heads), read for the log apart from the drawing
//     P,row,present,seat,src,frame,crc,x,y,w,h   a large panel drawn (src: whose picture)
//     D,row,present,seat,src,screen,phase,MODEL  a native screen drawn: MODEL = its boxes
//                                "name:cursor:key;key;..|..." (key: i<item id>, s<system text>,
//                                j<job>, r<relation>, a<artifact>, g<gil>, n<amount>, -: blank;
//                                mw2: s<text>=<value> the status, n<notice>, e<subject>.<sender>.<flags>
//                                a letter, t<CRC-32> a letter's line, p<price>, t<total>, q<quantity>,
//                                w<wearers>, m<item>x<needed>/<carried>, k<flags>.<kind>.<count>; a
//                                trailing ! a greyed row; character making: n<name hex>, c<letter
//                                hex> or c<gCMakeText index>, t<tribe>, l<look>: h<item>.<CRC-32>
//                                the help line's description, b<L|R> a page button, x<kind>.<value>
//                                the take dialogue's attachment, k<kind>.<taken> (box attach) a
//                                letter's attachment mark; the name box's cursor is the caret's
//                                letter). screen: the
//                                field's gScreen, else 10 * gMode + 10 + gScreen (character making
//                                20-24, shop 30-32, smith 40-42)
//     H,row,present,seat         online: seat's corner pane not drawn (the local menu is full screen)
//   FFCC_MENU_PLANT=wrong_panel   the local seat's panel / screen drawn from the next seat's client
//                  cursor_row     a native screen's cursors drawn one row down
//                  help_next      the help line describes the next item id
// The before/after pictures come from H1's FFCC_HUD_SHOTS (port/hud/mphud.h: a present readback and
// every GBA's latest frame at the given rows, with or without this option; tools/p5/menu_pictures.py).
// Status: menu_view, menu_view_seat, menu_view_presents, menu_view_large, menu_view_native,
// menu_view_native_screens {screen: presents}, menu_view_fallback, menu_view_plant, menu_art_*.
#pragma once

#include <aurora/aurora.h>

namespace ffcc::hud::menus {

void configure(AuroraConfig& config);   // before aurora_initialize
void load_art();                        // after the disc is open, before the game runs (native only)
bool on();
// Whether this present the menu view draws seat c's menu, or online hides seat c's pane behind the
// local seat's full-screen menu (the panes and H1's panels skip c then)
bool takes(int chan);
void compose(long long row);   // each present between aurora_begin_frame and aurora_end_frame, last
void after_present();
void finish(void (*present)());

}  // namespace ffcc::hud::menus
