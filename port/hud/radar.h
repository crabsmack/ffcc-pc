// port/hud/radar.h: the single-player TV radar. The option `tv_radar` (port/options.h):
//   off         nothing (the default of every run that does not name it)
//   faithful    what the original's single-player GBA radar showed (presentation; the
//               default in play): the Moogle's kind, GbaQue.m_radarType[0]
//               (single mode: every channel has it), filtered as GbaQueue::GetEnemyPos and
//               GetTreasurePos filter what they send the GBA (game/src/gbaque.cpp): relative to
//               the player's map position m_playerData[0].m_mapPosition (world x, z / 3), an entry
//               within |dx| < 0x50 and |dz| < 0x40; an enemy only with HP, its radar flag, and the
//               kind 1 (monster: every enemy) or 3 (treasure: enemies but m_kind 1); a treasure
//               (m_mapItems[0..m_mapItemCount)) only with its radar flag and the kind 3. Kinds 0
//               (map) and 2 (scouter) show no markers. Every kind shows the area map (the
//               original's radar screen: dvd/gba/mSS_M.mcd, which Joybus::LoadMap keeps in
//               Joybus.m_fileBaseB for the GBAs, decoded as the client's radarmap.c draws it).
//               Measured: two saves (a boss, a dungeon) both have the
//               Moogle's kind 0 (the map): no markers in single player.
//   all_in_one  information (off by default): every enemy and treasure in range, no kind filter
// It reads only: GbaQue's bytes through port/hud/view.h (game_hud.cpp), at each present (the
// VIWaitForRetrace hook, after the game's logic of the frame and after the EFB capture point),
// and draws with Aurora's ImGui into the background list, so the game's EFB, its captures and
// its state never see it. Shown while the JoyBus threads run (CGbaPcs::calc keeps GbaQue current
// then), the game is in single mode (GbaQue.m_singleMode), a stage script finished its init
// (m_scrInitEnd) and the player's mirror is active, and no GBA pane is up (a GBA in single player
// shows its own radar, in the same corner).
//
// Layout: the GBA radar's 160 x 128 window (the client's sMapX = x - 80, sMapY = y - 64: the
// player at its centre, one map unit = one GBA pixel, exactly the range the filter keeps) at the
// overlay scale (port/gba/panes.h overlay_scale(), the overlay_scale option), in the top right
// corner with the panes' margin; the map half-blended (white walkable ground), enemies red,
// treasure gold, the player a blue diamond. No name for the kind: the GBA's radar has none. Behind the
// single-player menu, a shop or the smith it is hidden, as the hearts are (view.h hud_alpha).
//
// Env (checks only):
//   FFCC_RADAR_LOG=PATH   a CSV per present: "S,row,HEX" GbaQue's radar bytes when they changed
//                         since the last S line (offsets 0x454 + 0x36, 4 bytes; 0xB34, 64 x 0x14;
//                         0x2434, 16 x 0x14; 0x2AF4, 1; 0x2AF8, 4; 0x2D32, 4; 0x2D56, 1, in that
//                         order, the host's byte order), "F,row,shown,kind,markers" (markers
//                         "E<i>:<dx>:<dz>" / "T<i>:<dx>:<dz>" joined by ';': what was drawn) and
//                         "M,row,FILECRC,ox,oy,w,h,INDEXCRC" at each map decoded (CRC-32s of the
//                         file's bytes and of the decoded palette indices, row-major)
//   FFCC_RADAR_PLANT=outside_filter   the C3 control: one marker the filter hides (the first
//                         enemy with HP and its radar flag out of the kind's filter or out of
//                         range, clamped into the window) drawn as well
//   FFCC_RADAR_KIND=K     the filter's kind K instead of the Moogle's (0-3): the C3 test of the
//                         monster and treasure filters on saves whose Moogle gave the map
// Status: bonus_condition_drawn (presents), bonus_condition_texts (each new text, "row:text"), tv_radar_presents, tv_radar_shown, tv_radar_markers (the sum over presents),
// tv_radar_maps (maps decoded), tv_radar_plant, tv_radar_kind_override.
#pragma once

#include <aurora/aurora.h>

namespace ffcc::hud::radar {

// Before aurora_initialize: reads the option; when on, ImGui runs (headless too, Aurora patch
// 0010) unless the panes already asked for it.
void configure(AuroraConfig& config);
bool on();   // tv_radar is not off
// The option bonus_condition=shown: in single player the dungeon's bonus condition by the hearts, where and as multiplayer's
// shared map has it (panes.h bonus_text). The original sent it to a GBA on port 2 in single player too. Seen and hidden with
// the game's own hearts, whatever tv_radar and the map button say.
bool bonus_shown();
void reread();   // tv_radar and bonus_condition changed during the game
// Each present between aurora_begin_frame and aurora_end_frame (`row`: the game frames so far).
void compose(long long row);
// At exit: the status counters, the log closed.
void finish();

}  // namespace ffcc::hud::radar
