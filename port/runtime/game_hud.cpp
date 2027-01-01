// port/runtime/game_hud.cpp: the game-state reads of the controls and overlays, compiled with the
// game's flags and headers (tools/port/build.py GAME_FLAG_PORT) and linked only into ffcc.exe
// (SKELETON_SKIP). It registers:
//   - H1's command lists (port/hud/mphud.h), in the same view when the caller asks (want_cmds):
//     per port the caravan's slots through the game's accessors and the labels the TV's ring uses,
//     and the CCaravanWork object with its fields' offsets for the HUD log's raw read;
//   - the radar's view of GbaQue (port/hud/view.h; C3's TV radar): GbaQue's bytes at their
//     GameCube offsets (shifted past the semaphores as game_rows.cpp's gbaque_crc reads them) and
//     whether the JoyBus threads run (CGbaPcs::calc updates GbaQue only then), and the area's radar
//     map file Joybus loaded for the GBAs (m_fileBaseB, its length m_fileBaseB_dup);
//   - the command-list observer of FFCC_CMD_LOG (port/runtime/cmd_request.h; C1's tests): at each
//     row, per player with a caravan, a line when the list changes:
//     L,row,port,num,index,item0;item1;...,extra0;extra1;...,inv0;inv1;... (item = GetCmdListItem's
//     code, the ring's Attack/Defend included; inv = the inventory's first 10 items; kind = the item
//     table's m_kind as command() reads it, after a ':').
#include "ffcc/game.h"
#include "ffcc/gbaque.h"
#include "ffcc/gobjwork.h"
#include "ffcc/joybus.h"
#include "ffcc/mesmenu.h"
#include "ffcc/p_menu.h"

// No host C++ library headers here (the game's flags put MSL's first): only <cstdint> via view.h
// and cmd_request.h.
#include "../hud/view.h"
#include "cmd_request.h"

extern "C" int port_results_up(void);   // game/src/bonus_menu.cpp

namespace {

constexpr unsigned long kGcQueSemaphores = 0x30;
constexpr unsigned long kQueShift = 4 * sizeof(OSSemaphore) - kGcQueSemaphores;

void view(ffcc::hud::GameView* v) {
    v->gbaque = reinterpret_cast<const uint8_t*>(&GbaQue) + kQueShift;
    v->link_running = Joybus.IsThreadRunning() ? 1 : 0;
    if (const CMesMenu* m = MenuPcs.GetMesMenu(0)) v->hud_alpha = m->PortStageBlend();
    if (port_results_up()) v->hud_alpha = 0.0f;
    // the single-player menu, a shop or the smith: the game puts its hearts away behind them, and so go the map and the bonus
    if (Game.m_gameWork.m_menuStageMode != 0 && Game.m_gameWork.m_singleShopOrSmithMenuActiveFlag != 0) v->hud_alpha = 0.0f;
    // players 5-8's GbaQue and link (the second instance: seats 4-7)
    const bool seats8 = port_max_players() > 4 && port_link_seats_exist();
    if (seats8) {
        v->gbaque2 = reinterpret_cast<const uint8_t*>(&PortGbaQue(4)) + kQueShift;
        v->link2_running = PortJoybus(4).IsThreadRunning() ? 1 : 0;
    }
    v->map_file = reinterpret_cast<const uint8_t*>(Joybus.m_fileBaseB);
    v->map_len = Joybus.m_fileBaseB ? Joybus.m_fileBaseB_dup : 0;
    if (v->map_len > 0x5000) v->map_len = 0x5000;
    if (const CCaravanWork* w = Game.m_scriptFoodBase[0]; w && Game.m_gameWork.IsBonusStage()) {
        const int i = w->m_bonusCondition * 2 + 1;
        if (i < Game.m_cFlatDataArr[1].GetTable(7).m_numEntries) v->bonus = Game.GetBonusName(i);
    }
    {   // singmenu.cpp's constant s_ItemIcon (internal to its unit) through its accessor, copied once
        static unsigned char s_icons[0x1F5];
        static bool s_have = false;
        if (!s_have) {
            for (int i = 0; i < 0x1F5; ++i) s_icons[i] = static_cast<unsigned char>(MenuPcs.GetItemIcon(i));
            s_have = true;
        }
        v->item_icons = s_icons;
    }
    for (int i = 0; i < (seats8 ? 8 : 4); ++i) {
        const CCaravanWork* w = i < 4 ? Game.m_scriptFoodBase[i] : PortFoodBase(i);
        v->char_id[i] = w ? w->m_id : 0;
    }
    if (!v->want_cmds) return;
    // H1's command lists: what the TV's ring names (ringmenu.cpp), per port
    v->mog_stage = Game.m_gameWork.IsMogStage() ? 1 : 0;
    v->menu_stage_mode = Game.m_gameWork.m_menuStageMode;
    for (int i = 0; i < (seats8 ? 8 : 4); ++i) {
        ffcc::hud::GameView::Cmds& c = v->cmds[i];
        CCaravanWork* w = i < 4 ? Game.m_scriptFoodBase[i] : PortFoodBase(i);
        if (!w) continue;
        const uint8_t* base = reinterpret_cast<const uint8_t*>(w);
        if (i == 0 || !v->off_sel) {
            v->off_equip = unsigned(reinterpret_cast<const uint8_t*>(&w->m_equipment[0]) - base);
            v->off_inv = unsigned(reinterpret_cast<const uint8_t*>(&w->m_inventoryItems[0]) - base);
            v->off_slot_ref = unsigned(reinterpret_cast<const uint8_t*>(&w->m_commandListInventorySlotRef[0]) - base);
            v->off_extra = unsigned(reinterpret_cast<const uint8_t*>(&w->m_commandListExtra[0]) - base);
            v->off_sel = unsigned(reinterpret_cast<const uint8_t*>(&w->m_currentCmdListIndex) - base);
            v->off_num = unsigned(reinterpret_cast<const uint8_t*>(&w->m_numCmdListSlots) - base);
        }
        c.present = 1;
        c.raw = base;
        c.num = w->GetNumCmdList();
        if (c.num < 0) c.num = 0;
        if (c.num > 8) c.num = 8;
        c.sel = w->m_currentCmdListIndex;
        for (int k = 0; k < c.num; ++k) {
            c.item[k] = w->GetCmdListItem(k);   // as CCaravanWork's own scroll reads every slot (gobjwork.cpp)
            if (v->mog_stage) c.label[k] = Game.GetRingName(k + 0x1E);
            else if (k < 2) c.label[k] = Game.GetRingName(k == 0 ? 1 : 9);
            else c.label[k] = c.item[k] > 0 ? w->GetCmdListItemName(k) : nullptr;
        }
    }
}

// command() reads the kind as the first u16 of the item table's 0x30-byte rows (SCfdItemRow,
// partyobj.cpp)
struct ItemRow {
    unsigned short m_kind;
    unsigned char rest[0x2E];
};

void put_dec(char*& p, long long v) {
    char t[24];
    int k = 0;
    const bool neg = v < 0;
    unsigned long long u = neg ? 0ULL - (unsigned long long)v : (unsigned long long)v;
    do { t[k++] = char('0' + u % 10); u /= 10; } while (u);
    if (neg) *p++ = '-';
    while (k) *p++ = t[--k];
}
void put_str(char*& p, const char* s) {
    while (*s) *p++ = *s++;
}

char g_last[4][400];

void observe(long long row) {
    for (int i = 0; i < 4; ++i) {
        CCaravanWork* w = Game.m_scriptFoodBase[i];
        char line[400];
        char* p = line;
        if (w) {
            const int num = w->GetNumCmdList();
            put_dec(p, num);
            put_str(p, ",");
            put_dec(p, w->m_currentCmdListIndex);
            put_str(p, ",");
            for (int k = 0; k < num && k < 8; ++k) {
                if (k) put_str(p, ";");
                const int item = w->GetCmdListItem(k);
                put_dec(p, item);
                if (item > 0 && Game.m_itemTable) {
                    put_str(p, ":");
                    put_dec(p, reinterpret_cast<const ItemRow*>(Game.m_itemTable)[item].m_kind);
                }
            }
            put_str(p, ",");
            for (int k = 0; k < num && k < 8; ++k) {
                if (k) put_str(p, ";");
                put_dec(p, w->m_commandListExtra[k]);
            }
            // the inventory's first items (id:kind), what a list could hold
            put_str(p, ",");
            int shown = 0;
            for (int k = 0; k < 64 && shown < 10; ++k) {
                const int item = w->m_itemView.m_items[k];
                if (item <= 0) continue;
                if (shown++) put_str(p, ";");
                put_dec(p, item);
                if (Game.m_itemTable) {
                    put_str(p, ":");
                    put_dec(p, reinterpret_cast<const ItemRow*>(Game.m_itemTable)[item].m_kind);
                }
            }
        }
        *p = 0;
        bool same = true;
        for (int k = 0; k < 400; ++k) {
            if (g_last[i][k] != line[k]) same = false;
            if (!line[k] || !same) break;
        }
        if (same) continue;
        for (int k = 0; k < 400; ++k) {
            g_last[i][k] = line[k];
            if (!line[k]) break;
        }
        char out[460];
        char* q = out;
        put_str(q, "L,");
        put_dec(q, row);
        put_str(q, ",");
        put_dec(q, i);
        put_str(q, ",");
        put_str(q, line);
        *q = 0;
        ffcc::cmdreq::log_text(out);
    }
}

void observe_cb(long long row, void*) { observe(row); }

struct Register {
    Register() {
        ffcc::hud::set_view_source(&view);
        ffcc::cmdreq::set_observer(&observe_cb);
    }
} s_register;

}  // namespace
