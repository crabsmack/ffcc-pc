// port/hud/view.h: what the overlays read of the game's state, between the overlay code (port
// flags) and port/runtime/game_hud.cpp (compiled with the game's flags: MSL's headers first, so
// nothing here may include a host C++ library header but <cstdint>). Registered by game_hud.cpp,
// linked only into ffcc.exe; the skeleton has no source and the overlays draw nothing.
#pragma once

#include <cstdint>

namespace ffcc::hud {

// GbaQue (the GameCube's mirror of the GBAs, game/include/ffcc/gbaque.h; 0x802F397C on the
// console) as bytes: GameCube offset o (o >= 0x30, past its four semaphores) is at gbaque + o, in
// the host's byte order (game_rows.cpp's gbaque_crc reads the same layout).
struct GameView {
    const uint8_t* gbaque = nullptr;
    float hud_alpha = 1.0f;   // how much of the game's hearts and names is drawn (CMesMenu::PortStageBlend): 0 while a cutscene, the results or the single-player menu hide them
    int link_running = 0;   // Joybus.IsThreadRunning(): CGbaPcs::calc keeps GbaQue current only then
    // players 5-8's GbaQue (the second instance, port/p7/seats_link.cpp; its channels 0-3 are
    // seats 4-7), the same layout as gbaque; null unless it exists (max_players 8, GBA ports 5-8)
    const uint8_t* gbaque2 = nullptr;
    int link2_running = 0;
    // the area's radar map as the GameCube loaded it for the GBAs (Joybus::LoadMap at each map
    // change while the threads run: dvd/gba/mSS_M.mcd in Joybus.m_fileBaseB, 0x5000 bytes, the file's
    // own length in m_fileBaseB_dup; GBA data, little-endian); null / 0 when none
    const uint8_t* map_file = nullptr;
    uint32_t map_len = 0;
    // the dungeon's bonus condition for player 1, as the game sends it to a GBA (joybus.cpp SendBonusStr); null outside dungeons
    const char* bonus = nullptr;
    // port/hud/menuview.h: the single-player menu's item icon table (singmenu.cpp s_ItemIcon,
    // 0x1F5 entries: the cell of solo30 an item's icon is), the game's own constant table
    const uint8_t* item_icons = nullptr;

    // H1's command lists (port/hud/mphud.h): per controller port, the player's caravan
    // (Game.m_scriptFoodBase[p]) through the game's own accessors, as the TV's ring reads it
    // (ringmenu.cpp: Attack / Defend by name for slots 0 and 1, GetCmdListItemName after); filled
    // only when the caller sets want_cmds. Ports 4-7: players 5-8 (PortFoodBase) while their
    // seats are linked (max_players 8, GBA ports 5-8)
    int char_id[8] = {};    // each player's character (CCaravanWork.m_id; online/portrait.h's faces), 0 when none
    int want_cmds = 0;
    struct Cmds {
        int present = 0;   // a caravan for this port
        int num = 0;       // GetNumCmdList()
        int sel = 0;       // m_currentCmdListIndex
        int item[8] = {};  // GetCmdListItem(k), k < num
        const char* label[8] = {};
        const uint8_t* raw = nullptr;   // the CCaravanWork object (the log's independent read)
    } cmds[8];
    int mog_stage = 0;           // Game.m_gameWork.IsMogStage(): the ring names its moogle commands
    int menu_stage_mode = 0;     // Game.m_gameWork.m_menuStageMode (GetNumCombi's switch)
    // byte offsets in CCaravanWork (the raw read of FFCC_HUD_LOG's R lines)
    uint32_t off_equip = 0, off_inv = 0, off_slot_ref = 0, off_extra = 0, off_sel = 0, off_num = 0;
};
using ViewSource = void (*)(GameView* view);
void set_view_source(ViewSource source);
// The registered source's view (an empty one in the skeleton).
void read_view(GameView* view);

// GbaQue's GameCube offsets the radar reads (gbaque.h's comments; GbaPInfo 0xDC bytes,
// GbaQueueMapEntity 0x14).
constexpr uint32_t kQuePlayerData = 0x454, kPInfoSize = 0xDC, kPInfoMapPos = 0x36;
constexpr uint32_t kQueEnemies = 0xB34, kQueMapItems = 0x2434, kEntitySize = 0x14;
constexpr uint32_t kQueMapItemCount = 0x2AF4, kQueScrInitEnd = 0x2AF8, kQueRadarType = 0x2D32;
constexpr uint32_t kQueSingleMode = 0x2D56;
constexpr int kEnemies = 64, kMapItems = 16;

}  // namespace ffcc::hud
