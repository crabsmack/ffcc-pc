// port/hud/menuview.cpp: the GBA menus in the single-player menu's place (see menuview.h). Own code on
// Aurora's ImGui; the client's globals by its symbols (the decomp's gba/config/GCCE01/cli/symbols.txt,
// the USA client; P4's native layout equal to it); the art from the disc (menuart.h).
#include "menuview.h"

#include <aurora/imgui.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#include "../debug/crc32.h"
#include "../gba/core.h"
#include "../gba/panes.h"
#include "../options.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "buttons.h"
#include "menuart.h"
#include "radar.h"
#include "view.h"

namespace ffcc::hud::menus {
namespace {

constexpr int kW = 240, kH = 160, kPixels = kW * kH;
constexpr int kPorts = 8;

// ---- the client's globals (USA ffcc_cli.bin, symbols.txt) ---------------------------------------
constexpr uint32_t kMenuHasInput = 0x03002ACC;   // u8
constexpr uint32_t kMode = 0x03003094;           // u32: FIELD 0, CMAKE 1, SHOP 2, SMITH 3
constexpr uint32_t kScreen = 0x03003090;         // s32 (screen.h)
constexpr uint32_t kScreenPhase = 0x030032F4;    // s32: INIT 0, MAIN 1, EXIT 2
constexpr uint32_t kSubMode = 0x030032EC;        // s32
constexpr uint32_t kSubState = 0x030030A4;       // s32
constexpr uint32_t kWindows = 0x030030B0;        // struct Window[5], 0x70 each
constexpr uint32_t kSession = 0x03002CA0;        // struct Session, 0x12C
constexpr uint32_t kStatics = 0x03002770;        // the screens' statics: sArtifact* .. sTmpArtifact*
constexpr uint32_t kListBuf = 0x02038800;        // LIST_BUF (USA)
constexpr uint32_t kDetailBuf = 0x0203B800;      // DETAIL_BUF (USA)
constexpr uint32_t kSystemText = 0x02028D44;     // gSystemText_En: char*[66]
constexpr uint32_t kItemNames = 0x02029C10;      // gItemNames_En: char*[501]
constexpr uint32_t kJobNames = 0x0202924C;       // gJobNames_En: char*[8]
constexpr uint32_t kTribeNames = 0x02028CF4;     // gTribeNames_En: char*[4]
constexpr uint32_t kStatNames = 0x020292EC;      // gStatNames_En: char*[19]
constexpr uint32_t kNoticeText = 0x02029468;     // gNoticeText_En: char*[7]
constexpr uint32_t kDataFlags = 0x03002AEC;      // u32 (xfer.h DATA_*)
constexpr uint32_t kMsgScreenId = 0x030032F8;    // s8
constexpr uint32_t kSavedScreen = 0x030032E8;    // s32
constexpr uint32_t kLetterAttachKind = 0x0300309C;   // s8
constexpr uint32_t kCMakeData = 0x03002FB0;      // struct CMakeData, 0x1C
constexpr uint32_t kNameChars = 0x02028C4C;      // gNameCharTables: char*[15] (USA)
constexpr uint32_t kLookNames = 0x0202965C;      // gLookNames_En: char*[32]
constexpr uint32_t kCMakeText = 0x020298DC;      // gCMakeText_En: char*[27]
constexpr uint32_t kLanguage = 0x03002C98;       // gLanguage: u32, the GameCube's language (session.c)
constexpr uint32_t kItemDescIds = 0x02022E7F;    // gItemDescIds: s8[501][2] (the description, its "+n")
constexpr uint32_t kItemDescs = 0x0202B35C;      // gItemDescs_En: char*[61]
constexpr uint32_t kPlusText = 0x0202326C;       // sPlusText
constexpr uint32_t kTenText = 0x02023270;        // sTenText
constexpr uint32_t kLetterText = 0x02029AF8;     // gLetterText_En: char*[14]

// The raw state (the log's M line, and what the model is built from): offsets into it
constexpr size_t kRawHead = 0;                       // menu, mode, screen, phase, submode, substate: u32 LE each
constexpr size_t kRawWin = 24, kWinSize = 0x70, kRawWinLen = 5 * kWinSize;
constexpr size_t kRawSes = kRawWin + kRawWinLen, kSesLen = 0x12C;
constexpr size_t kRawStat = kRawSes + kSesLen, kStatLen = 0xE0;
constexpr size_t kRawList = kRawStat + kStatLen, kListLen = 0x800;      // the lists: letters, shop, smith (mw2)
constexpr size_t kRawDetail = kRawList + kListLen, kDetailLen = 0x200;  // the letter's body (mw2)
constexpr size_t kRawExtra = kRawDetail + kDetailLen, kExtraLen = 64;   // msg id, data flags, saved screen,
                                                                        // letter attach kind, gCMakeData (mw2),
                                                                        // gLanguage
constexpr size_t kRawLen = kRawExtra + kExtraLen;
constexpr size_t kExMsgId = kRawExtra + 0, kExDataFlags = kRawExtra + 4, kExSaved = kRawExtra + 8,
                 kExAttachKind = kRawExtra + 12, kExCMake = kRawExtra + 16, kCMakeLen = 0x20,
                 kExLanguage = kRawExtra + 48;

// Session fields (session.h)
constexpr size_t kSesStats = 1, kSesRelType = 4, kSesRelValue = 8, kSesRelNames = 12, kSesFavorites = 84,
                 kSesCmdCount = 93, kSesEquip = 94, kSesMemories = 98, kSesItems = 100, kSesUnkE4 = 228,
                 kSesCmdSlots = 244, kSesGil = 260, kSesArtifacts = 264, kSesStageArtifacts = 288, kSesJob = 297;
// statics (offsets from kStatics, symbols.txt)
constexpr size_t kStArtifactTop = 0x04, kStCmdCandCount = 0x44, kStCmdTop = 0x48, kStEquipTop = 0x56, kStItemTop = 0x5C,
                 kStLetterState = 0x68, kStLetterTop = 0x6C, kStLetterSel = 0x70, kStLetterSubState = 0x72,
                 kStLetterSubPhase = 0x73,
                 kStGilAmount = 0x90, kStInfoItem = 0xA5, kStShopTop = 0xA7, kStInfoMode = 0xAA, kStShopQuantity = 0xAB,
                 kStSmithTop = 0xB0, kStSmithSel = 0xB3, kStSmithCanForge = 0xB4, kStSmithVariant = 0xBA,
                 kStSmithKnown = 0xC0, kStFavoriteOrder = 0xD0,
                 kStCMakeCursor = 0x12, kStCMakeName = 0x18, kStCMakePage = 0x29, kStCMakeNameLen = 0x2A,
                 kStCMakeCharRow = 0x2B;
// Window fields
constexpr size_t kWinCursor = 2, kWinRows = 14, kWinItems = 24;
// xfer.h
constexpr uint32_t kDataLetter = 0x4, kDataLetterList = 0x8, kDataSellList = 0x20, kDataBuyList = 0x40, kDataSmithList = 0x80;

enum Screen : int {
    kRadar = 0, kCmdList = 1, kItems = 2, kEquip = 3, kArtifacts = 4, kTmpArtifacts = 5, kGil = 6, kFavorites = 7,
    kFamily = 8, kLetters = 9, kMenu = 10, kPause = 11,
};
// gMode (screen.h)
enum GbaMode : int { kField = 0, kCMake = 1, kShop = 2, kSmith = 3 };
// The model's screen id (the log's D line and the status' counts): the field's 0-11, then the other
// modes' screens at 10 * mode + 10: character making 20-24, shop 30-32, smith 40-42
int model_screen(int mode, int screen) { return mode == kField ? screen : mode * 10 + 10 + screen; }

enum class Mode { Off, Large, Native };
enum class Plant { None, WrongPanel, CursorRow, HelpNext };

Mode g_mode = Mode::Off;
Plant g_plant = Plant::None;
int g_seat = -1;          // the local seat (online, or FFCC_MENU_SEAT); -1: local multiplayer
unsigned g_ports = 0;
FILE* g_log = nullptr;
long long g_presents = 0, g_large = 0, g_native = 0, g_fallback = 0, g_hidden = 0;
constexpr int kModelScreens = 64;
long long g_by_screen[kModelScreens] = {};
std::vector<uint8_t> g_last_raw[kPorts];
ImTextureID g_tex[kPorts] = {};
uint64_t g_tex_frame[kPorts] = {};
int g_tex_src[kPorts] = {-1, -1, -1, -1, -1, -1, -1, -1};
// takes(): decided once a present (the panes and H1 ask before compose draws)
long long g_takes_row = -1;
unsigned g_takes = 0;
unsigned g_hides = 0;   // online: the other seats' panes while the local seat's menu is full screen

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

uint32_t crc_of(const void* p, size_t n) { return ffcc::trace::Crc32{}.bytes(p, n).value; }

// ---- reading a client ----------------------------------------------------------------------------
uint8_t r8(int c, uint32_t a) { return gba::read8(c, a); }
uint32_t r32(int c, uint32_t a) { return gba::read32(c, a); }

struct Client {
    bool client = false;
    int menu = 0, mode = 0, screen = 0, phase = 0;
    const uint32_t* fb = nullptr;
    uint64_t frame = 0;
};

Client read_client(int c) {
    Client k;
    if (!gba::exists(c)) return k;
    k.fb = gba::finished_frame(c, &k.frame);
    k.client = gba::runs_client(c);
    if (!k.client) return k;
    k.menu = r8(c, kMenuHasInput);
    k.mode = int(r32(c, kMode));
    k.screen = int(int32_t(r32(c, kScreen)));
    k.phase = int(int32_t(r32(c, kScreenPhase)));
    return k;
}

bool menu_open(const Client& k) { return k.client && (k.menu == 1 || (k.mode >= 1 && k.mode <= 3)); }

void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[off + size_t(i)] = uint8_t(v >> (8 * i));
}

// The raw state: single objects word by word (gWindows, gSession, the buffers); the statics byte by
// byte (each is its own object, placed apart natively: core.h read8 maps each GBA address)
void raw_state(int c, std::vector<uint8_t>& b) {
    b.assign(kRawLen, 0);
    put32(b, kRawHead + 0, r8(c, kMenuHasInput));
    put32(b, kRawHead + 4, r32(c, kMode));
    put32(b, kRawHead + 8, r32(c, kScreen));
    put32(b, kRawHead + 12, r32(c, kScreenPhase));
    put32(b, kRawHead + 16, r32(c, kSubMode));
    put32(b, kRawHead + 20, r32(c, kSubState));
    for (size_t i = 0; i < kRawWinLen; i += 4) put32(b, kRawWin + i, r32(c, kWindows + uint32_t(i)));
    for (size_t i = 0; i + 4 <= kSesLen; i += 4) put32(b, kRawSes + i, r32(c, kSession + uint32_t(i)));
    for (size_t i = 0; i < kStatLen; ++i) b[kRawStat + i] = r8(c, kStatics + uint32_t(i));
    for (size_t i = 0; i < kListLen; i += 4) put32(b, kRawList + i, r32(c, kListBuf + uint32_t(i)));
    for (size_t i = 0; i < kDetailLen; i += 4) put32(b, kRawDetail + i, r32(c, kDetailBuf + uint32_t(i)));
    put32(b, kExMsgId, uint32_t(int32_t(int8_t(r8(c, kMsgScreenId)))));
    put32(b, kExDataFlags, r32(c, kDataFlags));
    put32(b, kExSaved, r32(c, kSavedScreen));
    put32(b, kExAttachKind, uint32_t(int32_t(int8_t(r8(c, kLetterAttachKind)))));
    for (size_t i = 0; i < kCMakeLen; ++i) b[kExCMake + i] = r8(c, kCMakeData + uint32_t(i));
    put32(b, kExLanguage, r32(c, kLanguage));
}

// little-endian field readers over the raw state (0 beyond its end)
int s8a(const std::vector<uint8_t>& b, size_t o) { return o < b.size() ? int(int8_t(b[o])) : 0; }
int u8a(const std::vector<uint8_t>& b, size_t o) { return o < b.size() ? b[o] : 0; }
int s16a(const std::vector<uint8_t>& b, size_t o) { return o + 1 < b.size() ? int(int16_t(uint16_t(b[o] | b[o + 1] << 8))) : 0; }
int u16a(const std::vector<uint8_t>& b, size_t o) { return o + 1 < b.size() ? int(b[o] | b[o + 1] << 8) : 0; }
uint32_t u32a(const std::vector<uint8_t>& b, size_t o) {
    return o + 3 < b.size() ? uint32_t(b[o]) | uint32_t(b[o + 1]) << 8 | uint32_t(b[o + 2]) << 16 | uint32_t(b[o + 3]) << 24 : 0;
}
int head(const std::vector<uint8_t>& b, int k) { return int(int32_t(u32a(b, kRawHead + size_t(k) * 4))); }   // menu, mode, screen, phase, submode, substate

// A NUL-ended string inside the raw state's [off, end) (at most `max` bytes)
std::string raw_str(const std::vector<uint8_t>& b, size_t off, size_t max, size_t end) {
    std::string s;
    for (size_t i = 0; i < max && off + i < end && off + i < b.size(); ++i) {
        const char ch = char(b[off + i]);
        if (!ch) break;
        s += ch;
    }
    return s;
}

// Whether the client's state is one the native view redraws (else H2's picture online, the corner
// panel locally). The same rule as tools/port/menu_tests.py native_state().
bool native_state(const std::vector<uint8_t>& b) {
    const int menu = head(b, 0), mode = head(b, 1), screen = head(b, 2), phase = head(b, 3);
    switch (mode) {
    case kField:
        if (menu != 1) return false;
        switch (screen) {
        case kMenu: case kCmdList: case kItems: case kEquip: case kArtifacts: case kTmpArtifacts: case kGil: case kFavorites:
        case kFamily: case kPause:
            return true;
        case kLetters: {   // the list, the letter's text, and taking its attachment; the other dialogues
                           // (its failure, answer, gift, send) are not redrawn
            if (phase != 2) return true;   // letter.c runs in the EXIT phase; before its setup: the backdrop
            const int state = s8a(b, kRawStat + kStLetterState);
            return state == 0 || (state == 1 && (s8a(b, kRawStat + kStLetterSubPhase) < 0 || s8a(b, kRawStat + kStLetterSubState) == 0));
        }
        default:
            return false;
        }
    case kShop:
    case kSmith:
        return screen >= 0 && screen <= 2;
    case kCMake:   // name, gender, tribe and look, trade, confirm (not 5: done, idle)
        return screen >= 0 && screen <= 4;
    default:
        return false;
    }
}

int win_cursor(const std::vector<uint8_t>& b, int w) { return s8a(b, kRawWin + size_t(w) * kWinSize + kWinCursor); }
int win_rows(const std::vector<uint8_t>& b, int w) { return s16a(b, kRawWin + size_t(w) * kWinSize + kWinRows); }
int win_enabled(const std::vector<uint8_t>& b, int w, int i) { return s16a(b, kRawWin + size_t(w) * kWinSize + kWinItems + size_t(i) * 8); }
int ses_item(const std::vector<uint8_t>& b, int idx) { return s16a(b, kRawSes + kSesItems + size_t(idx & 63) * 2); }
int ses_equip(const std::vector<uint8_t>& b, int k) { return s8a(b, kRawSes + kSesEquip + size_t(k)); }
int ses_cmd_slot(const std::vector<uint8_t>& b, int k) { return s16a(b, kRawSes + kSesCmdSlots + size_t(k) * 2); }

// Session_IsItemInUse (session.c): a command slot (2-7) or an equipment slot holds the index
bool in_use(const std::vector<uint8_t>& b, int idx) {
    if (idx < 64 && ses_item(b, idx) <= 0) return false;
    for (int i = 2; i < 8; ++i)
        if (ses_cmd_slot(b, i) == idx) return true;
    if (idx < 64)
        for (int i = 0; i < 4; ++i)
            if (ses_equip(b, i) == idx) return true;
    return false;
}

// Strings by table, cached (the client's own tables: constant)
std::map<uint64_t, std::string> g_strings;
std::string read_str(int c, uint32_t table, int idx) {
    const uint64_t key = uint64_t(table) << 32 | uint32_t(idx);
    if (auto it = g_strings.find(key); it != g_strings.end()) return it->second;
    const uint32_t p = r32(c, table + uint32_t(idx) * 4);
    std::string s;
    if (p)
        for (int i = 0; i < 64; ++i) {
            const char ch = char(r8(c, p + uint32_t(i)));
            if (!ch) break;
            s += ch;
        }
    g_strings[key] = s;
    return s;
}

// ---- the screen model: what a redrawn screen shows (menuview.h's D line) -------------------------
struct Row {
    std::string key;    // i<item>, s<system text>, j<job>, r<relation>, a<artifact>, g<gil>, n<amount>, - blank
    std::string text;   // what is drawn
    int item = 0;       // the item id for an icon (0 none)
    bool enabled = true, mark = false;
    int gauge = -1;     // favourites: 0-10
    std::string right;  // a right-aligned value
    int align = 0;      // the letter's lines: 0 left, 1 centred, 2 right (letter.c's 0x1D / 0x1E / 0x1C)
};
struct Box {
    std::string name;
    float x = 0, y = 0, w = 0, h = 0;   // canvas (640 x 448)
    int cols = 1;
    int cursor = -1;
    std::vector<Row> rows;
    int digit_row = -1;           // gil: the cursor marks a digit of this row's right-hand number
    bool cursor_hidden = false;   // gil: the digit cursor while the confirm window has the keys
    bool text_only = false;       // a letter's body, a notice: no icons, the rows fitted to the width
    int grid = 0;                 // character making's letters: cells row by row, `grid` a row
    bool caret = false;           // character making's name: the cursor is a letter position (a caret)
};
struct Model {
    int screen = -1, phase = 0;
    std::string title;
    std::vector<Box> boxes;
};

Row sys_row(int c, int idx) {
    Row r;
    r.key = "s" + std::to_string(idx);
    r.text = read_str(c, kSystemText, idx);
    return r;
}
Row item_row(int c, int id) {
    if (id <= 0) return Row{"-"};
    Row r;
    r.key = "i" + std::to_string(id);
    r.text = read_str(c, kItemNames, id);
    r.item = id;
    return r;
}

Row text_row(const std::string& key, const std::string& text, const std::string& right = "") {
    Row r;
    r.key = key;
    r.text = text;
    r.right = right;
    return r;
}

// A window of the client's own choices (gWindows[w]: rows, cursor, each item's enabled flag) with the
// given system texts
Box choice_box(int c, const std::vector<uint8_t>& b, const char* name, int w, std::initializer_list<int> texts, float x, float y,
               float width) {
    Box bx{name, x, y, width, 0, 1, win_cursor(b, w)};
    int k = 0;
    for (int t : texts) {
        Row r = sys_row(c, t);
        r.enabled = win_enabled(b, w, k++) != 0;
        bx.rows.push_back(r);
    }
    return bx;
}

// The GBA's status window (widget.c StatusWin_*: STR, DEF, MAG, then the memories), beside the command
// list, items, equipment and artifacts
Box status_box(int c, const std::vector<uint8_t>& b) {
    Box bx{"status", 424, 80, 176, 0, 1, -1};
    for (int i = 0; i < 3; ++i) {
        const int v = s8a(b, kRawSes + kSesStats + size_t(i));
        Row r = sys_row(c, 6 + i);
        r.key = "s" + std::to_string(6 + i) + "=" + std::to_string(v);
        r.right = std::to_string(v);
        bx.rows.push_back(r);
    }
    const int mem = u16a(b, kRawSes + kSesMemories);
    Row r = sys_row(c, 1);
    r.key = "s1=" + std::to_string(mem);
    r.right = std::to_string(mem);
    bx.rows.push_back(r);
    return bx;
}

std::string price(uint32_t v) { return std::to_string(v); }

std::string read_cstr(int c, uint32_t a, int max) {
    std::string s;
    for (int i = 0; i < max; ++i) {
        const char ch = char(r8(c, a + uint32_t(i)));
        if (!ch) break;
        s += ch;
    }
    return s;
}

// Msg_GetItemDesc (the client's msg.c, USA): the text gItemDescIds[item][0] of gItemDescs_En (the UK
// spellings 57-60 when gLanguage has 0x10 and no other language), then sPlusText and the number
// gItemDescIds[item][1] when it is above 0 (sTenText past 9). The client's other languages' tables are
// not read (the view draws English, as every other string here). The tables are the client's own, read
// at run time (nothing of them in the port).
std::string item_desc(int c, uint32_t lang, int item) {
    if (item <= 0 || item > 500) return "";
    int id = int(int8_t(r8(c, kItemDescIds + uint32_t(item) * 2)));
    const int num = int(int8_t(r8(c, kItemDescIds + uint32_t(item) * 2 + 1)));
    if ((lang & 0xF) == 0 && (lang & 0x10)) {
        if (id == 5 || id == 6) id += 52;
        else if (id == 43) id = 59;
        else if (id == 45) id = 60;
    }
    std::string s = read_str(c, kItemDescs, id);
    if (num > 0) {
        s += read_cstr(c, kPlusText, 4);
        s += num > 9 ? read_cstr(c, kTenText, 4) : std::string(1, char('0' + num));
    }
    return s;
}

// The GBA's help line under a list (widget.c HelpWin_PrintItemDesc: one line of text in the frame at
// the screen's foot): keyed by the item and its text's CRC-32 ("-" blank: no item)
Box help_box(int c, const std::vector<uint8_t>& b, int item) {
    Box bx{"help", 48, 364, 544, 0, 1, -1};
    bx.text_only = true;
    if (g_plant == Plant::HelpNext && item > 0) ++item;   // the control: the next item's description
    if (item <= 0) {
        bx.rows.push_back(Row{"-"});
        return bx;
    }
    const std::string s = item_desc(c, u32a(b, kExLanguage), item);
    char key[24];
    std::snprintf(key, sizeof key, "h%d.%08X", item, crc_of(s.data(), s.size()));
    bx.rows.push_back(Row{key, s});
    return bx;
}

// Lines `first`.. of the NUL-separated string `idx` of a list of descriptions in the client's memory at
// `base` (shop.c InfoWin_GetDescLine; read for the drawing only, not part of the model's keys)
std::vector<std::string> desc_lines(int c, uint32_t base, int idx) {
    std::vector<std::string> out;
    uint32_t p = base;
    for (int i = 0; i < idx; ++i) {
        int guard = 0;
        while (r8(c, p) && guard++ < 512) ++p;
        ++p;
    }
    std::string line;
    for (int i = 0; i < 512; ++i) {
        const char ch = char(r8(c, p + uint32_t(i)));
        if (!ch) break;
        if (ch == '\n') {
            out.push_back(line);
            line.clear();
            continue;
        }
        line += ch;
    }
    if (!line.empty()) out.push_back(line);
    return out;
}

// The shop (shop.c): the top menu (Buy / Sell / Cancel), the buy list (BuyList in LIST_BUF: ids, then
// the prices), the sell list (the inventory; LIST_BUF: ItemInfo[64], then the prices), the info
// window beside the list (InfoWin_*: the item under sInfoItem, its price, and while buying the
// quantity, the gil carried and the total), the confirm window (Buy or Sell / Cancel)
Model build_shop(int c, const std::vector<uint8_t>& b, Model m, int screen, int sub_mode, int sub_state) {
    m.title = screen == 1 ? read_str(c, kSystemText, 11) : screen == 2 ? read_str(c, kSystemText, 12) : "";
    if (m.phase != 1) return m;
    const uint32_t flags = u32a(b, kExDataFlags);
    const uint32_t gil = u32a(b, kRawSes + kSesGil);
    if (screen == 0) {
        m.boxes.push_back(choice_box(c, b, "shop", 0, {11, 12, 4}, 392, 96, 200));
        return m;
    }
    const bool buy = screen == 1;
    const int top = s8a(b, kRawStat + kStShopTop), rows = win_rows(b, 1);
    const int count = u8a(b, kRawList);   // the buy list's length
    const size_t buy_prices = kRawList + 4 + size_t((count + 1) & ~1) * 2;
    const size_t sell_prices = kRawList + 64 * 8;
    int empty = 0;
    for (int i = 0; i < 64; ++i) empty += ses_item(b, i) == -1 ? 1 : 0;
    Box ls{buy ? "buy" : "sell", 32, 80, 336, 0, 1, win_cursor(b, 1)};
    const bool have = buy ? (flags & kDataBuyList) != 0 : true;
    if (!have) ls.cursor = -1;
    for (int i = 0; have && i < rows && i < 11; ++i) {
        const int idx = top + i;
        Row r;
        if (buy) {
            if (idx < 0 || idx >= count) break;   // ShopList_DrawIcons: rows end at the list's length
            const int id = s16a(b, kRawList + 4 + size_t(idx) * 2);
            r = item_row(c, id);
            const uint32_t p = u32a(b, buy_prices + size_t(idx) * 4);
            r.enabled = gil >= p && empty != 0;   // Shop_CanBuy
            if (id > 0) r.right = price(p);
        } else {
            const int id = ses_item(b, idx);
            r = item_row(c, id);
            r.mark = in_use(b, idx);
            r.enabled = id > 158 && !r.mark;   // Shop_CanSell
        }
        if (!r.enabled && r.key != "-") r.key += "!";
        ls.rows.push_back(r);
    }
    Box info{"info", 384, 80, 224, 0, 1, -1};
    const int it = s8a(b, kRawStat + kStInfoItem);
    if (have) {
        const int id = buy ? (it >= 0 && it < count ? s16a(b, kRawList + 4 + size_t(it) * 2) : 0) : ses_item(b, it);
        info.rows.push_back(item_row(c, id));
        const uint32_t p = buy ? u32a(b, buy_prices + size_t(std::max(it, 0)) * 4) : u32a(b, sell_prices + size_t(std::max(it, 0) & 63) * 4);
        if ((buy && id > 0) || (!buy && id > 158 && (flags & kDataSellList))) {
            info.rows.push_back(text_row("p" + price(p), "", price(p)));
        } else if (!buy && id > 0 && id <= 158) {
            info.rows.push_back(sys_row(c, 38));   // cannot be sold
        }
        if (buy && s8a(b, kRawStat + kStInfoMode) == 1 && id > 0) {   // the quantity (InfoWin_PrintNextRow mode 1)
            const int q = s8a(b, kRawStat + kStShopQuantity);
            info.rows.push_back(sys_row(c, 14));
            info.rows.push_back(text_row("g" + price(gil), read_str(c, kSystemText, 21), price(gil)));
            info.rows.push_back(text_row("t" + price(p * uint32_t(q)), "", price(p * uint32_t(q))));
            info.rows.push_back(text_row("q" + std::to_string(q), read_str(c, kSystemText, 15), std::to_string(q)));
        } else if (id > 0) {   // the description's lines (drawn, not keyed)
            const uint32_t base = buy ? kListBuf + uint32_t(buy_prices - kRawList) + uint32_t(count) * 4 : kListBuf + 0x300;
            if (buy || ses_item(b, it) > 158)
                for (const std::string& line : desc_lines(c, base, it)) {
                    Row r{"", line};
                    r.key = "";
                    info.rows.push_back(r);
                }
        }
    }
    m.boxes.push_back(ls);
    m.boxes.push_back(info);
    const int confirm_mode = buy ? 2 : 1;
    if (sub_mode == confirm_mode && sub_state == 1)
        m.boxes.push_back(choice_box(c, b, "confirm", 2, {buy ? 11 : 12, 4}, 392, 300, 200));
    return m;
}

// Item_FormatWearer (smith.c): who can wear a design's result, from its ItemInfo flags
std::string wearer(int c, int flags) {
    const int lo = flags & 15, hi = flags & 0x30;
    std::string s;
    if (hi) {
        for (int i = 0; i < 4 && lo; ++i)
            if (lo >> i & 1) {
                s = read_str(c, kTribeNames, i) + "s";
                break;
            }
        s += read_str(c, kSystemText, hi == 16 ? 27 : 28);
    } else if (lo == 15) {
        s = read_str(c, kSystemText, 29);
    } else {
        for (int i = 0; i < 4; ++i)
            if (lo >> i & 1) {
                s = read_str(c, kTribeNames, i);
                break;
            }
    }
    return s;
}

// The smithy (smith.c): the designs (LIST_BUF: the count, the inventory slots, Recipe[count], then the
// known designs' bits; greyed when not known), a design's recipe (its result, who wears it, the price
// against the gil carried, the materials needed against those carried) and its confirm (Make /
// Cancel), the made item's equip screen (its stat, the confirm, the two accessory slots)
Model build_smith(int c, const std::vector<uint8_t>& b, Model m, int screen, int sub_mode, int sub_state) {
    m.title = screen == 1 ? read_str(c, kSystemText, 25) : screen == 2 ? read_str(c, kSystemText, 26) : "";
    if (m.phase != 1) return m;
    const uint32_t flags = u32a(b, kExDataFlags);
    const int count = s8a(b, kRawList);
    size_t recipes = size_t(std::max(count, 0) + 1);
    if (recipes & 3) recipes = ((recipes >> 2) + 1) << 2;
    const int sel = s8a(b, kRawStat + kStSmithSel), variant = s8a(b, kRawStat + kStSmithVariant) & 3;
    const size_t rec = kRawList + recipes + size_t(std::max(sel, 0)) * 56;
    const int result = s16a(b, rec + 16 + size_t(variant) * 2);
    const uint32_t gil = u32a(b, kRawSes + kSesGil);
    if (screen == 0) {
        Box ls{"designs", 48, 80, 360, 0, 1, (flags & kDataSmithList) ? win_cursor(b, 0) : -1};
        const int top = s8a(b, kRawStat + kStSmithTop), rows = win_rows(b, 0);
        for (int i = 0; (flags & kDataSmithList) && i < rows && i < 11 && i + top < count; ++i) {
            const int slot = s8a(b, kRawList + 1 + size_t(top + i));
            const int id = slot >= 0 ? ses_item(b, slot) : -1;
            bool known = false;
            if (id >= 401) {
                const int k = id - 401;
                known = (u32a(b, kRawStat + kStSmithKnown + size_t(k / 32 & 3) * 4) >> (k % 32) & 1) != 0;
            }
            Row r = item_row(c, id);
            r.enabled = known;
            if (!known && r.key != "-") r.key += "!";
            ls.rows.push_back(r);
        }
        // the design under the cursor's description (Smith_GetItem: the list's slot, its item if > 0),
        // once the list is there (SmithTopScreen_Main prints it after the rows)
        if (flags & kDataSmithList) {
            const int idx = top + win_cursor(b, 0);
            int item = -1;
            if (count > idx) {
                // the GBA's own indexing, a negative slot included (gSession.items[-1] is the memories)
                const int slot = s8a(b, size_t(ptrdiff_t(kRawList) + 1 + idx));
                const int v = s16a(b, size_t(ptrdiff_t(kRawSes + kSesItems) + ptrdiff_t(slot) * 2));
                if (v > 0) item = v;
            }
            m.boxes.push_back(help_box(c, b, item));
        }
        m.boxes.push_back(ls);
        return m;
    }
    const int iflags = u16a(b, rec + 24 + size_t(variant) * 8), icount = u16a(b, rec + 26 + size_t(variant) * 8),
              ikind = u16a(b, rec + 28 + size_t(variant) * 8);
    if (screen == 1) {
        Box f{"recipe", 48, 80, 544, 0, 1, -1};
        Row r = item_row(c, result);
        const bool can = s8a(b, kRawStat + kStSmithCanForge) != 0;
        r.enabled = can;
        if (!can) r.key += "!";
        f.rows.push_back(r);
        f.rows.push_back(text_row("w" + std::to_string(iflags & 0x3F), read_str(c, kSystemText, 17), wearer(c, iflags)));
        const uint32_t p = u32a(b, rec);
        Row pr = text_row("p" + price(p) + "/g" + price(gil), read_str(c, kSystemText, 22), price(p) + " / " + price(gil));
        pr.enabled = p <= gil;
        f.rows.push_back(pr);
        for (int k = 0; k < 3; ++k) {
            const int id = s16a(b, rec + 4 + size_t(k) * 2);
            if (id == 0) break;
            const int need = s16a(b, rec + 10 + size_t(k) * 2);
            int have = 0;
            for (int j = 0; j < 64; ++j) have += ses_item(b, j) == id ? 1 : 0;
            Row mr = item_row(c, id);
            mr.key = "m" + std::to_string(id) + "x" + std::to_string(need) + "/" + std::to_string(have);
            mr.right = std::to_string(need) + " / " + std::to_string(have);
            mr.enabled = need <= have;
            f.rows.push_back(mr);
        }
        m.boxes.push_back(f);
        if (sub_mode == 1 && sub_state == 1) m.boxes.push_back(choice_box(c, b, "confirm", 1, {25, 4}, 80, 330, 200));
        return m;
    }
    // screen 2: the made item and its stat (SmithEquipScreen_PrintNextRow)
    Box e{"made", 208, 88, 384, 0, 1, -1};
    e.rows.push_back(item_row(c, result));
    Row st;
    st.key = "k" + std::to_string(iflags) + "." + std::to_string(ikind) + "." + std::to_string(icount);
    if (iflags & 0x3000) {
        st.text = ikind > 0 ? read_str(c, kStatNames, ikind - 1) : "";
        if (icount != 0 && ikind != 16) st.right = "+" + std::to_string(icount);
    } else {
        st.text = read_str(c, kSystemText, (iflags & 0x100) ? 16 : 63);
        st.right = std::to_string(icount);
    }
    e.rows.push_back(st);
    if ((iflags & 0xE00) && ikind != 0) e.rows.push_back(text_row("", read_str(c, kStatNames, ikind - 1)));
    m.boxes.push_back(e);
    if (sub_mode == 1 && sub_state == 1) m.boxes.push_back(choice_box(c, b, "confirm", 1, {26, 4}, 48, 300, 200));
    if (sub_mode == 2 && sub_state == 1) {   // SmithEquip_OpenSlots: the two slots (window 3)
        Box sl{"slots", 256, 300, 336, 0, 1, win_cursor(b, 3)};
        for (int i = 0; i < 2; ++i) {
            const int slot = s8a(b, kRawSes + kSesEquip + 3 + size_t(i));
            sl.rows.push_back(item_row(c, u8a(b, kRawSes + kSesUnkE4 + size_t(slot))));
        }
        m.boxes.push_back(sl);
    }
    return m;
}

// The letters (letter.c; it runs in the EXIT phase, its own state in sLetterState and gSubState):
// the list (LIST_BUF: LetterListHeader, LetterEntry[count], then the subjects and senders) and a
// letter's text (DETAIL_BUF, its lines). The other states are not redrawn (native_state).
Model build_letters(int c, const std::vector<uint8_t>& b, Model m) {
    if (m.phase != 2 || head(b, 5) != 1) return m;   // its setup, a state opening or closing
    const uint32_t flags = u32a(b, kExDataFlags);
    const int state = s8a(b, kRawStat + kStLetterState);
    const int count = int(int32_t(u32a(b, kRawList))), subjects = int(int32_t(u32a(b, kRawList + 4)));
    const size_t entries = kRawList + 16, end = kRawList + kListLen;
    if (state == 0) {
        Box ls{"letters", 32, 72, 576, 0, 1, (flags & kDataLetterList) ? win_cursor(b, 0) : -1};
        const int rows = std::min(win_rows(b, 0), 11), top = u8a(b, kRawStat + kStLetterTop);
        const int n = std::min(count, rows);
        for (int i = 0; (flags & kDataLetterList) && i < n; ++i) {
            const int idx = top + i;
            if (idx >= count) {
                ls.rows.push_back(Row{"-"});
                continue;
            }
            const size_t e = entries + size_t(idx) * 8;
            const int subj = u8a(b, e + 4), sender = u8a(b, e + 5), fl = u8a(b, e + 6);
            const size_t names = entries + size_t(std::max(count, 0)) * 8, senders = names + size_t(std::max(subjects, 0)) * 24;
            Row r;
            r.key = "e" + std::to_string(subj) + "." + std::to_string(sender) + "." + std::to_string(fl & 0x1F);
            r.text = raw_str(b, names + size_t(subj) * 24, 24, end);
            r.right = raw_str(b, senders + size_t(sender) * 16, 16, end);
            r.enabled = !(fl & 4);   // replied: LetterList_GetRowPalette's grey
            r.mark = (fl & 1) == 0;  // not read yet
            ls.rows.push_back(r);
        }
        m.boxes.push_back(ls);
        return m;
    }
    // state 1: the letter's text, line by line (LetterRead_PrintNextLine: a leading 0x1D, 0x1E or 0x1C
    // sets the alignment, which carries to the lines after it)
    Box tx{"letter", 48, 72, 544, 0, 1, -1};
    tx.text_only = true;
    if (flags & kDataLetter) {
        std::string body = raw_str(b, kRawDetail, kDetailLen, kRawDetail + kDetailLen);
        int align = 0;
        size_t at = 0;
        for (int line = 0; line < 12; ++line) {
            const size_t nl = body.find('\n', at);
            std::string s = body.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            if (!s.empty() && (s[0] == 0x1D || s[0] == 0x1E || s[0] == 0x1C)) {
                align = s[0] == 0x1D ? 0 : s[0] == 0x1E ? 1 : 2;
                s.erase(0, 1);
            }
            char key[16];
            std::snprintf(key, sizeof key, "t%08X", crc_of(s.data(), s.size()));
            Row r{key, s};
            r.align = align;
            tx.rows.push_back(r);
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
    }
    m.boxes.push_back(tx);
    const int sel = s16a(b, kRawStat + kStLetterSel);
    const size_t e = entries + size_t(std::clamp(sel, 0, 99)) * 8;
    const uint32_t att = u32a(b, e);
    const int fl = u8a(b, e + 6);
    // the attachment's mark (LetterRead_DrawAttachIcon: an item or gil attached, its frame once taken):
    // its icon and name or the gil, greyed once taken; once the letter is there (LetterRead_Main)
    if ((flags & kDataLetter) && (fl & 0x18)) {
        Box ab{"attach", 400, 330, 208, 0, 1, -1};
        Row r;
        r.key = "k" + std::to_string(fl & 0x18) + "." + std::to_string((fl >> 1) & 1);
        if ((fl & 8) && att <= 500) {
            r.text = read_str(c, kItemNames, int(att));
            r.item = int(att);
        } else if (!(fl & 8)) {
            r.text = std::to_string(att) + " " + read_str(c, kSystemText, 5);
        }
        r.enabled = !(fl & 2);
        ab.rows.push_back(r);
        m.boxes.push_back(ab);
    }
    // taking the attachment (LetterTake_*: its sub-state 0), drawn while it has the keys (its MAIN; the
    // window opening and closing are not redrawn): the question (gLetterText 0, the item's name or the
    // gil and system text 5, "?"), then Yes / No (system texts 2, 3) with gWindows[1]'s cursor (1-2)
    if (s8a(b, kRawStat + kStLetterSubState) == 0 && s8a(b, kRawStat + kStLetterSubPhase) == 1) {
        std::string q = read_str(c, kLetterText, 0);
        if (fl & 8) q += att <= 500 ? read_str(c, kItemNames, int(att)) : std::string();
        else q += std::to_string(att) + " " + read_str(c, kSystemText, 5);
        q += "?";
        Box tk{"take", 104, 168, 432, 0, 1, win_cursor(b, 1)};
        tk.rows.push_back(Row{"x" + std::to_string(fl & 0x18) + "." + std::to_string(att), q});
        tk.rows.push_back(sys_row(c, 2));
        tk.rows.push_back(sys_row(c, 3));
        m.boxes.push_back(tk);
    }
    return m;
}

std::string hex_of(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string h;
    for (unsigned char ch : s) {
        h += kHex[ch >> 4];
        h += kHex[ch & 15];
    }
    return h;
}

Box notice_box(int c, int id) {
    Box nb{"notice", 160, 200, 320, 0, 1, -1};
    nb.text_only = true;
    Row r{"n" + std::to_string(id), id >= 0 && id < 7 ? read_str(c, kNoticeText, id) : ""};
    r.align = 1;
    nb.rows.push_back(r);
    return nb;
}

// Character making (cmake.c, gMode 1): the name (gNameCharTables' page of 5 x 12 letters, the cursor
// sCMakeCursor, the End button at its row 5, the name typed so far), the gender, the tribe and then
// its looks, the family trade (two columns of four), the confirm (the four choices, then Yes / No);
// each screen's notice while the GameCube refuses a choice (NOTICE_NAME_TAKEN .. JOB_TAKEN)
Model build_cmake(int c, const std::vector<uint8_t>& b, Model m, int screen, int sub_mode, int sub_state) {
    static const int kTitles[5] = {1, 2, 3, 6, 20};
    if (screen >= 0 && screen <= 4) {   // the title on the GBA's banner (Obj_DrawBanner), every phase
        const int t = screen == 4 && sub_mode == 0 ? 21 : kTitles[screen];
        m.title = read_str(c, kCMakeText, t);
        Box bn{"banner", 32, 6, 0, 52, 1, -1};
        bn.rows.push_back(text_row("c" + std::to_string(t), m.title));
        m.boxes.push_back(bn);
    }
    if (m.phase != 1) return m;
    const int look = u8a(b, kExCMake + 17), tribe = look & 3, kind = (look >> 2) & 3, job = u8a(b, kExCMake + 24);
    const bool female = (look & 0x80) != 0;
    switch (screen) {
    case 0: {
        const std::string name = raw_str(b, kRawStat + kStCMakeName, 16, kRawStat + kStatLen);
        const int x = s8a(b, kRawStat + kStCMakeCursor), y = s8a(b, kRawStat + kStCMakeCursor + 1);
        // the name's caret: the GBA's blinking mark under the next letter (CMakeNameScreen_DrawCursor:
        // once the rows are printed, no notice up, the name not full at 7)
        const int len = s8a(b, kRawStat + kStCMakeNameLen), char_row = s8a(b, kRawStat + kStCMakeCharRow);
        Box nm{"name", 160, 72, 320, 0, 1, char_row > 4 && sub_state == 0 && len != 7 ? len : -1};
        nm.caret = true;
        nm.rows.push_back(Row{"n" + hex_of(name), name});
        m.boxes.push_back(nm);
        const int page = std::clamp(s8a(b, kRawStat + kStCMakePage), 0, 2);
        Box g{"chars", 48, 136, 544, 0, 1, y >= 0 && y <= 4 && x >= 0 && x < 12 ? y * 12 + x : -1};
        g.grid = 12;
        for (int line = 0; line < 5; ++line) {
            const uint32_t p = r32(c, kNameChars + uint32_t(page * 5 + line) * 4);
            for (int col = 0; col < 12; ++col) {
                const unsigned char ch = p ? r8(c, p + uint32_t(col)) : 0;
                char key[8];
                std::snprintf(key, sizeof key, "c%02X", ch);
                g.rows.push_back(Row{key, ch > ' ' ? std::string(1, char(ch)) : ""});
            }
        }
        Box end{"end", 432, 330, 160, 0, 1, y == 5 ? 0 : -1};
        end.rows.push_back(text_row("c0", read_str(c, kCMakeText, 0)));
        m.boxes.push_back(end);
        // the GBA's L and R page buttons at the letters' sides (sprites 40 and 41, blinking; drawn steady)
        Box pg{"pages", 4, 200, 632, 0, 1, -1};
        pg.rows.push_back(text_row("bL", "L"));
        pg.rows.push_back(text_row("bR", "R"));
        m.boxes.push_back(pg);
        m.boxes.push_back(g);   // last: the box with the keys (the letters, or End by its cursor)
        if (sub_state >= 1 && sub_state <= 3) m.boxes.push_back(notice_box(c, 0));
        break;
    }
    case 1: {
        Box g{"gender", 224, 160, 192, 0, 1, win_cursor(b, 0)};
        for (int k = 7; k <= 8; ++k) g.rows.push_back(text_row("c" + std::to_string(k), read_str(c, kCMakeText, k)));
        m.boxes.push_back(g);
        break;
    }
    case 2: {
        Box t{"tribe", 64, 120, 224, 0, 1, win_cursor(b, 0)};
        for (int k = 0; k < 4; ++k) t.rows.push_back(text_row("t" + std::to_string(k), read_str(c, kTribeNames, k)));
        m.boxes.push_back(t);
        if (sub_mode == 1 && (sub_state == 2 || sub_state >= 4)) {
            Box l{"look", 304, 120, 288, 0, 1, win_cursor(b, 1)};
            const int base = (win_cursor(b, 0) & 3) * 8 + (female ? 4 : 0);
            for (int k = 0; k < 4; ++k) l.rows.push_back(text_row("l" + std::to_string(base + k), read_str(c, kLookNames, base + k)));
            m.boxes.push_back(l);
        }
        if (sub_state >= 4) m.boxes.push_back(notice_box(c, 1));
        break;
    }
    case 3: {
        Box j{"trade", 96, 112, 448, 0, 2, win_cursor(b, 0)};
        for (int k = 0; k < 8; ++k) j.rows.push_back(text_row("j" + std::to_string(k), read_str(c, kJobNames, k)));
        m.boxes.push_back(j);
        if (sub_state >= 1 && sub_state <= 3) m.boxes.push_back(notice_box(c, 2));
        break;
    }
    case 4: {
        Box s{"summary", 64, 96, 512, 0, 1, sub_mode == 0 ? win_cursor(b, 0) : -1};
        const std::string name = raw_str(b, kExCMake, 17, kExCMake + 17);
        s.rows.push_back(text_row("n" + hex_of(name), read_str(c, kCMakeText, 23), name));
        s.rows.push_back(text_row(female ? "c8" : "c7", read_str(c, kCMakeText, 24), read_str(c, kCMakeText, female ? 8 : 7)));
        const int li = tribe * 8 + (female ? 4 : 0) + kind;
        s.rows.push_back(text_row("t" + std::to_string(tribe) + ".l" + std::to_string(li), read_str(c, kCMakeText, 25),
                                  read_str(c, kTribeNames, tribe) + ", " + read_str(c, kLookNames, li)));
        s.rows.push_back(text_row("c" + std::to_string(12 + (job & 7)), read_str(c, kCMakeText, 26), read_str(c, kCMakeText, 12 + (job & 7))));
        m.boxes.push_back(s);
        if (sub_mode != 0) {   // "Yes / No" (one string on the GBA, its two words here)
            const std::string yn = read_str(c, kCMakeText, 22);
            const size_t sp = yn.find(' '), w2 = yn.find_first_not_of(' ', sp == std::string::npos ? yn.size() : sp);
            Box cf{"confirm", 352, 330, 200, 0, 1, win_cursor(b, 1)};
            cf.rows.push_back(text_row("c22.0", yn.substr(0, sp)));
            cf.rows.push_back(text_row("c22.1", w2 == std::string::npos ? "" : yn.substr(w2)));
            m.boxes.push_back(cf);
        }
        break;
    }
    default:
        break;
    }
    return m;
}

// Builds the model from client c's raw state b (the same rules tools/port/menu_tests.py derives on its
// own from the log's M lines)
Model build(int c, const std::vector<uint8_t>& b) {
    Model m;
    const int mode = head(b, 1), screen = head(b, 2);
    m.screen = model_screen(mode, screen);
    m.phase = head(b, 3);
    const int sub_mode = head(b, 4), sub_state = head(b, 5);
    if (mode == kShop) return build_shop(c, b, m, screen, sub_mode, sub_state);
    if (mode == kSmith) return build_smith(c, b, m, screen, sub_mode, sub_state);
    if (mode == kCMake) return build_cmake(c, b, m, screen, sub_mode, sub_state);
    if (mode != kField) return m;
    static const int kTitle[11] = {44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 0};
    m.title = screen >= 0 && screen <= 9 ? read_str(c, kSystemText, kTitle[screen]) : "";
    if (screen == kLetters) return build_letters(c, b, m);
    if (m.phase != 1) return m;   // a screen opening or closing: the backdrop and title only
    if (screen >= kCmdList && screen <= kArtifacts) m.boxes.push_back(status_box(c, b));
    switch (screen) {
    case kPause:   // the notice (widget.c MsgScreen_*: Msg_GetNotice(gMsgScreenId))
        m.boxes.push_back(notice_box(c, s8a(b, kExMsgId)));
        break;
    case kMenu: {   // menu.c: ten entries, two columns of five: entry k = system text 44 + k
        Box bx{"menu", 64, 96, 512, 256, 2, win_cursor(b, 0)};
        for (int k = 0; k < 10; ++k) bx.rows.push_back(sys_row(c, 44 + k));
        m.boxes.push_back(bx);
        break;
    }
    case kCmdList: {   // cmdlist.c: the slots (window 2), the picker (window 1) while gSubMode
        Box sl{"slots", 48, 88, 280, 0, 1, win_cursor(b, 2)};
        const int n = s8a(b, kRawSes + kSesCmdCount);
        for (int r = 0; r < n && r < 8; ++r) {
            if (r == 0) sl.rows.push_back(sys_row(c, 9));
            else if (r == 1) sl.rows.push_back(sys_row(c, 36));
            else {
                const int id = ses_cmd_slot(b, r);
                int item = -1;
                if (id >= 0) item = id < 64 ? ses_item(b, id) : id < 160 ? id + 95 : s16a(b, kRawSes + kSesStageArtifacts + size_t(id - 160) * 2);
                sl.rows.push_back(item_row(c, item));
            }
        }
        m.boxes.push_back(sl);
        if (sub_mode) {
            Box pk{"picker", 336, 88, 256, 0, 1, win_cursor(b, 1)};
            const int count = s16a(b, kRawStat + kStCmdCandCount), top = int(int32_t(u32a(b, kRawStat + kStCmdTop)));
            const int rows = win_rows(b, 1);
            for (int i = 0; i < rows && i < 11; ++i) {
                int idx = i;
                if (count > rows) {
                    idx = (top + i) % count;
                    if (idx < 0) idx += count;
                }
                if (idx == 0) pk.rows.push_back(sys_row(c, 10));
                else if (idx >= count) pk.rows.push_back(Row{"-"});
                else {
                    int id = s16a(b, kRawList + size_t(idx - 1) * 2);
                    if (id < 64) id = ses_item(b, id);
                    else if (id < 160) id += 95;
                    else id = s16a(b, kRawSes + kSesStageArtifacts + size_t(id - 160) * 2);
                    pk.rows.push_back(item_row(c, id));
                }
            }
            m.boxes.push_back(pk);
        }
        break;
    }
    case kItems: {   // item.c: the 64-slot ring from sItemTop (window 1), the actions (window 2)
        Box ls{"items", 48, 80, 320, 0, 1, win_cursor(b, 1)};
        const int top = int(int32_t(u32a(b, kRawStat + kStItemTop)));
        const int rows = win_rows(b, 1);
        for (int i = 0; i < rows && i < 11; ++i) {
            int idx = (top + i) % 64;
            if (idx < 0) idx += 64;
            Row r = item_row(c, ses_item(b, idx));
            r.mark = in_use(b, idx);
            ls.rows.push_back(r);
        }
        // the help line: the description of the item under the cursor (ItemScreen_PrintDesc)
        int at = (top + win_cursor(b, 1)) % 64;
        if (at < 0) at += 64;
        m.boxes.push_back(help_box(c, b, ses_item(b, at)));
        m.boxes.push_back(ls);
        if (sub_mode) {
            Box ac{"actions", 392, 80, 200, 0, 1, win_cursor(b, 2)};
            const int n = win_rows(b, 2);
            for (int k = 0; k < n && k < 11; ++k) {
                Row r = sys_row(c, k < n - 1 ? 33 + k : 4);
                r.enabled = win_enabled(b, 2, k) != 0;
                ac.rows.push_back(r);
            }
            m.boxes.push_back(ac);
        }
        break;
    }
    case kEquip: {   // equip.c: the four slots (window 2), the picker of DETAIL_BUF's list (window 1)
        Box sl{"slots", 48, 88, 280, 0, 1, win_cursor(b, 2)};
        const int n = win_rows(b, 2);
        for (int r = 0; r < n && r < 4; ++r) {
            const int e = ses_equip(b, r);
            sl.rows.push_back(item_row(c, e >= 0 ? ses_item(b, e) : -1));
        }
        m.boxes.push_back(sl);
        if (sub_mode == 1) {
            Box pk{"picker", 336, 88, 256, 0, 1, win_cursor(b, 1)};
            const int count = u8a(b, kRawDetail) + 1, top = s8a(b, kRawStat + kStEquipTop), rows = win_rows(b, 1);
            for (int i = 0; i < rows && i < 11; ++i) {
                const int idx = i + top;
                if (idx == 0) pk.rows.push_back(sys_row(c, 10));
                else if (idx >= count) pk.rows.push_back(Row{"-"});
                else {
                    const int inv = u8a(b, kRawDetail + size_t(idx));
                    Row r = item_row(c, ses_item(b, inv));
                    r.mark = in_use(b, inv);
                    pk.rows.push_back(r);
                }
            }
            m.boxes.push_back(pk);
        }
        break;
    }
    case kArtifacts: {   // artifact.c: 73 artifacts from sArtifactTop, owned by gSession.artifacts' bits
        Box ls{"artifacts", 48, 80, 360, 0, 1, win_cursor(b, 1)};
        const int top = s8a(b, kRawStat + kStArtifactTop), rows = win_rows(b, 1);
        for (int i = 0; i < rows && i < 11; ++i) {
            const int n = top + i;
            const bool owned = n >= 0 && n < 96 && (u32a(b, kRawSes + kSesArtifacts + size_t(n >> 5) * 4) >> (n & 31) & 1);
            ls.rows.push_back(owned ? item_row(c, n + 159) : sys_row(c, 41));
        }
        {   // the help line (ArtifactScreen_PrintDesc): an owned artifact's description, else system text 0
            const int n = top + win_cursor(b, 1);
            const bool owned = n >= 0 && n < 96 && (u32a(b, kRawSes + kSesArtifacts + size_t(n >> 5) * 4) >> (n & 31) & 1);
            if (owned) {
                m.boxes.push_back(help_box(c, b, n + 159));
            } else {
                Box h{"help", 48, 364, 544, 0, 1, -1};
                h.text_only = true;
                h.rows.push_back(sys_row(c, 0));
                m.boxes.push_back(h);
            }
        }
        m.boxes.push_back(ls);
        break;
    }
    case kTmpArtifacts: {   // tmpartifact.c: the stage's four artifacts
        Box ls{"stage", 48, 80, 360, 0, 1, -1};
        const int rows = win_rows(b, 1);
        for (int i = 0; i < rows && i < 4; ++i) {
            const int v = s16a(b, kRawSes + kSesStageArtifacts + size_t(i) * 2);
            ls.rows.push_back(item_row(c, v > 0 ? v : -1));
        }
        m.boxes.push_back(ls);
        break;
    }
    case kGil: {   // gil.c: the gil carried, the amount to put down (digit cursor), the confirm window
        Box g{"gil", 160, 96, 320, 0, 1, win_cursor(b, 0)};
        Row have = sys_row(c, 21);
        have.key = "g" + std::to_string(u32a(b, kRawSes + kSesGil));
        have.right = std::to_string(u32a(b, kRawSes + kSesGil));
        Row put = sys_row(c, 34);   // "Drop": the amount to put down (the GBA shows it unlabelled)
        put.key = "n" + std::to_string(u32a(b, kRawStat + kStGilAmount));
        put.right = std::to_string(u32a(b, kRawStat + kStGilAmount));
        g.rows = {have, put};
        g.digit_row = 1;   // the cursor is the amount's digit (0: the ones), not a row
        if (sub_mode) g.cursor_hidden = true;
        m.boxes.push_back(g);
        if (sub_mode) {
            Box cf{"confirm", 248, 224, 160, 0, 1, win_cursor(b, 1)};
            for (int k = 0; k < 2; ++k) {
                Row r = sys_row(c, k == 0 ? 34 : 4);
                r.enabled = win_enabled(b, 1, k) != 0;
                cf.rows.push_back(r);
            }
            m.boxes.push_back(cf);
        }
        break;
    }
    case kFavorites: {   // favorite.c: the eight foods by the order sorted at setup, each score's gauge
        Box ls{"favorites", 64, 80, 512, 0, 1, -1};
        for (int i = 0; i < 8; ++i) {
            const int o = s8a(b, kRawStat + kStFavoriteOrder + size_t(i)) & 7;
            Row r = item_row(c, o + 381);
            r.gauge = (u8a(b, kRawSes + kSesFavorites + size_t(o)) + 9) / 10;
            ls.rows.push_back(r);
        }
        m.boxes.push_back(ls);
        break;
    }
    case kFamily: {   // family.c: the family's job, then each relation (its kind and name)
        Box ls{"family", 64, 88, 512, 0, 1, -1};
        const int job = s8a(b, kRawSes + kSesJob);
        Row j;
        j.key = "j" + std::to_string(job);
        j.text = job >= 0 && job < 8 ? read_str(c, kJobNames, job) : "";
        ls.rows.push_back(j);
        for (int i = 0; i < 4; ++i) {
            const int t = s8a(b, kRawSes + kSesRelType + size_t(i));
            if (t <= 0) {
                ls.rows.push_back(Row{"-"});
                continue;
            }
            Row r = sys_row(c, t + 53);
            r.key = "r" + std::to_string(t);
            char name[19] = {};
            for (int k = 0; k < 18; ++k) name[k] = char(b[kRawSes + kSesRelNames + size_t(i) * 18 + size_t(k)]);
            r.right = name;
            r.gauge = std::min(10, int(u8a(b, kRawSes + kSesRelValue + size_t(i))) / 10);
            ls.rows.push_back(r);
        }
        m.boxes.push_back(ls);
        break;
    }
    default:
        break;
    }
    return m;
}

std::string model_line(const Model& m) {
    std::string s;
    for (size_t i = 0; i < m.boxes.size(); ++i) {
        const Box& bx = m.boxes[i];
        s += (i ? "|" : "") + bx.name + ":" + std::to_string(bx.cursor) + ":";
        bool first = true;
        for (const Row& r : bx.rows) {
            if (r.key.empty()) continue;   // drawn only (a description's lines): not part of the model
            s += (first ? "" : ";") + r.key;
            first = false;
        }
    }
    return s;
}

// ---- drawing ------------------------------------------------------------------------------------
struct Canvas {
    ImDrawList* list = nullptr;
    ImVec2 o;      // the screen position of canvas (0, 0)
    float k = 1;   // screen pixels per canvas pixel
    int player = 0;   // whose menu it is
    ImVec2 at(float x, float y) const { return ImVec2(o.x + x * k, o.y + y * k); }
};

// A texture of the art by name at canvas (x, y, w, h); flip: 8 mirrors x, 4 mirrors y (DrawRect's flags)
void image(const Canvas& cv, const char* name, float x, float y, float w, float h, int flip = 0, float alpha = 1.0f,
           float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1) {
    const menuart::Image* t = menuart::tex(name);
    if (!t || !t->tex) return;
    if (flip & 8) std::swap(u0, u1);
    if (flip & 4) std::swap(v0, v1);
    cv.list->AddImage(t->tex, cv.at(x, y), cv.at(x + w, y + h), ImVec2(u0, v0), ImVec2(u1, v1),
                      IM_COL32(255, 255, 255, int(255.0f * alpha)));
}

// DrawSingWin's window (singmenu.cpp): 32x32 corners (solo25, mirrored per corner), the edges
// (solo27 top and bottom, solo26 left and right), the fill (solo28)
void window(const Canvas& cv, float x, float y, float w, float h, float alpha = 1.0f) {
    const float x1 = x + w - 32, y1 = y + h - 32;
    for (int i = 0; i < 4; ++i) image(cv, "solo25", (i & 1) ? x1 : x, (i & 2) ? y1 : y, 32, 32, ((i & 1) ? 8 : 0) | ((i & 2) ? 4 : 0), alpha);
    image(cv, "solo27", x + 32, y, w - 64, 32, 0, alpha);
    image(cv, "solo27", x + 32, y1, w - 64, 32, 4, alpha);
    image(cv, "solo26", x, y + 32, 32, h - 64, 0, alpha);
    image(cv, "solo26", x1, y + 32, 32, h - 64, 8, alpha);
    image(cv, "solo28", x + 32, y + 32, w - 64, h - 64, 0, alpha);
}

// The glyphs' indices are coverage: 1-7 the outer fringe, 8-15 the stroke toward its centre
// (font-index dump, measured on subfont.fnt); loadFont's pair (first colour 0-7, blended to the second
// over 8-15) so draws a stroke of the second colour edged in the first. The pairs below are loadFont's
// palettes 7, 8, 6 and 10 with the edge dark and the stroke light.
constexpr uint32_t kWhiteShadow = 0x2A1C0EFF, kWhite = 0xFDF9EEFF;      // the list text
constexpr uint32_t kGreyShadow = 0x3E3027FF, kGrey = 0x9E9B9BFF;        // disabled
constexpr uint32_t kCreamShadow = 0x180A00FF, kCream = 0xFDF9EEFF;      // titles
constexpr uint32_t kYellowShadow = 0x391A05FF, kYellow = 0xF6FA92FF;    // the selection

// `stroke`: the letters' colour, `edge`: their outline's
void text(const Canvas& cv, int font, const std::string& s, float x, float y, float scale, uint32_t stroke, uint32_t edge, float alpha = 1.0f) {
    if (menuart::Font* f = menuart::font(font)) menuart::draw_text(cv.list, *f, s.c_str(), cv.o, x, y, cv.k, scale, 1.0f, edge, stroke, alpha);
}
float text_w(int font, const std::string& s, float scale) {
    const menuart::Font* f = menuart::font(font);
    return f ? menuart::text_width(*f, s.c_str(), 1.0f) * scale : 0.0f;
}

// The item's icon (singmenu.cpp DrawSingleIcon: solo30, 8 x 8 cells of 32 x 32, the cell
// s_ItemIcon[item], the game's own table read through the view)
void icon(const Canvas& cv, const GameView& v, int item, float x, float y, float size) {
    if (!v.item_icons || item <= 0 || item >= 0x1F5) return;
    const menuart::Image* t = menuart::tex("solo30");
    if (!t || !t->tex || t->w <= 0) return;
    const int cell = v.item_icons[item], cols = std::max(1, t->w / 32);
    const float u0 = float((cell % cols) * 32) / float(t->w), v0 = float((cell / cols) * 32) / float(t->h);
    cv.list->AddImage(t->tex, cv.at(x, y), cv.at(x + size, y + size), ImVec2(u0, v0),
                      ImVec2(u0 + 32.0f / float(t->w), v0 + 32.0f / float(t->h)));
}

constexpr float kRowH = 30.0f;

// Character making's letters: cells row by row, the cursor's cell lit
void draw_grid(const Canvas& cv, const Box& bx, bool focus) {
    const int n = int(bx.rows.size()), lines = (n + bx.grid - 1) / bx.grid;
    const float h = bx.h > 0 ? bx.h : float(lines) * kRowH + 40.0f;
    window(cv, bx.x, bx.y, bx.w, h);
    const float cw = (bx.w - 48.0f) / float(bx.grid);
    for (int i = 0; i < n; ++i) {
        const float x = bx.x + 24.0f + float(i % bx.grid) * cw, y = bx.y + 20.0f + float(i / bx.grid) * kRowH;
        const bool sel = i == bx.cursor;
        if (sel) {
            image(cv, "solo16", x - 2, y - 2, cw, kRowH - 2, 0, focus ? 1.0f : 0.55f, 0, 0.5f, 1, 1);
            cv.list->AddRect(cv.at(x - 2, y - 2), cv.at(x - 2 + cw, y + kRowH - 4), IM_COL32(255, 240, 160, focus ? 200 : 90), 3.0f * cv.k);
        }
        const std::string& t = bx.rows[size_t(i)].text;
        if (t.empty()) continue;
        const float w = text_w(1, t, 0.85f);
        text(cv, 1, t, x + (cw - w) * 0.5f - 2, y + 1, 0.85f, sel ? kYellow : kWhite, sel ? kYellowShadow : kWhiteShadow);
    }
}

// Character making's banner (the GBA's Obj_DrawBanner behind the title): the title on a framed plaque
// in the top band, sized to the title
void draw_banner(const Canvas& cv, const Box& bx) {
    const std::string& t = bx.rows.empty() ? std::string() : bx.rows[0].text;
    const float tw = text_w(0, t, 1.0f), w = std::max(240.0f, tw + 96.0f);
    window(cv, bx.x, bx.y, w, bx.h);
    image(cv, "solo60", bx.x + 20, bx.y + bx.h - 14, w - 40, 8, 0, 0.9f, 0, 0.5f, 1, 1);   // the plaque's rule
    text(cv, 0, t, bx.x + (w - tw) * 0.5f, bx.y + 12, 1.0f, kCream, kCreamShadow);
}

// Character making's L and R page buttons: a small framed key at each side of the letters, the letter
// and an arrow pointing outward inside it
void draw_pages(const Canvas& cv, const Box& bx) {
    for (size_t i = 0; i < bx.rows.size() && i < 2; ++i) {
        const bool right = i == 1;
        const float x = right ? bx.x + bx.w - 40 : bx.x, y = bx.y;
        cv.list->AddRectFilled(cv.at(x, y), cv.at(x + 40, y + 40), IM_COL32(60, 44, 20, 230), 8.0f * cv.k);
        cv.list->AddRect(cv.at(x, y), cv.at(x + 40, y + 40), IM_COL32(236, 206, 120, 255), 8.0f * cv.k, 0, 2.0f * cv.k);
        const std::string t = bx.rows[i].text, mine = buttons::name(right ? PORT_BUTTON_GBA_R : PORT_BUTTON_GBA_L, cv.player);   // this player's own button for it
        if (!mine.empty() && mine != t) {
            const float w = text_w(1, mine, 0.85f), s = 0.85f * std::min(1.0f, 34.0f / w);
            text(cv, 1, mine, x + 20 - text_w(1, mine, s) * 0.5f, y + 6 + (0.85f - s) * 14, s, kYellow, kYellowShadow);
            continue;
        }
        const float lx = right ? x + 14 : x + 26;   // the letter's centre; the arrow on the outer side
        text(cv, 1, t, lx - text_w(1, t, 0.85f) * 0.5f, y + 6, 0.85f, kYellow, kYellowShadow);
        const float ax = right ? x + 28 : x + 12, ay = y + 20, d = right ? 1.0f : -1.0f;
        const ImVec2 top = cv.at(ax, ay - 6), bottom = cv.at(ax, ay + 6), tip = cv.at(ax + 7 * d, ay);   // clockwise (ImGui's AA fill)
        if (right) cv.list->AddTriangleFilled(top, tip, bottom, IM_COL32(250, 210, 90, 255));
        else cv.list->AddTriangleFilled(top, bottom, tip, IM_COL32(250, 210, 90, 255));
    }
}

void draw_box(const Canvas& cv, const GameView& v, const Box& bx, bool focus) {
    if (bx.grid > 0) {
        draw_grid(cv, bx, focus);
        return;
    }
    if (bx.name == "banner") {
        draw_banner(cv, bx);
        return;
    }
    if (bx.name == "pages") {
        draw_pages(cv, bx);
        return;
    }
    const int per_col = (int(bx.rows.size()) + bx.cols - 1) / std::max(1, bx.cols);
    const float h = bx.h > 0 ? bx.h : float(per_col) * kRowH + 40.0f;
    window(cv, bx.x, bx.y, bx.w, h);
    const float col_w = (bx.w - 32.0f) / float(bx.cols);
    for (size_t i = 0; i < bx.rows.size(); ++i) {
        const Row& r = bx.rows[i];
        const int col = int(i) / std::max(1, per_col), line = int(i) % std::max(1, per_col);
        const float x = bx.x + 16.0f + float(col) * col_w, y = bx.y + 20.0f + float(line) * kRowH;
        const bool digits = bx.digit_row >= 0;
        const bool sel = !digits && !bx.caret && int(i) == bx.cursor;
        if (bx.caret && i == 0 && bx.cursor >= 0) {   // the name's caret: a bar under the next letter's place
            const std::string head = r.text.substr(0, std::min(r.text.size(), size_t(bx.cursor)));
            const float cx = x + 8.0f + text_w(1, head, 0.85f), cw = std::max(10.0f, text_w(1, "M", 0.85f));
            cv.list->AddRectFilled(cv.at(cx, y + kRowH - 6), cv.at(cx + cw, y + kRowH - 3), IM_COL32(250, 210, 90, 255));
        }
        if (digits && int(i) == bx.digit_row && bx.cursor >= 0 && !bx.cursor_hidden) {
            // the GBA's digit cursor (gil.c: a mark under digit `cursor` of the amount, 0 the ones)
            std::string s = r.right;
            while (int(s.size()) <= bx.cursor) s.insert(s.begin(), '0');
            const float w = text_w(1, s, 0.85f), x_end = x + col_w - 24.0f;
            const float d0 = x_end - text_w(1, s.substr(s.size() - size_t(bx.cursor)), 0.85f);
            const float dw = text_w(1, s.substr(s.size() - size_t(bx.cursor) - 1, 1), 0.85f);
            cv.list->AddRectFilled(cv.at(d0 - dw, y + kRowH - 6), cv.at(d0, y + kRowH - 3), IM_COL32(250, 210, 90, 255));
            text(cv, 1, r.text, x + 8.0f, y + 1, 0.85f, kWhite, kWhiteShadow);
            text(cv, 1, s, x_end - w, y + 1, 0.85f, kYellow, kYellowShadow);
            continue;
        }
        if (sel) {   // the selection: the list bar's lit half (solo16, ITEM_TEX_LIST's v + h)
            image(cv, "solo16", x, y - 2, col_w - 8, kRowH - 2, 0, focus ? 1.0f : 0.55f, 0, 0.5f, 1, 1);
            cv.list->AddRect(cv.at(x, y - 2), cv.at(x + col_w - 8, y + kRowH - 4), IM_COL32(255, 240, 160, focus ? 200 : 90), 3.0f * cv.k);
        }
        float tx = x + 8.0f;
        if (r.item > 0) {
            icon(cv, v, r.item, x + 2, y - 1, 26);
            tx = x + 34.0f;
        }
        if (r.mark) cv.list->AddCircleFilled(cv.at(x - 6, y + 12), 3.0f * cv.k, IM_COL32(250, 210, 90, 255));
        const uint32_t hi = !r.enabled ? kGrey : sel ? kYellow : kWhite, sh = !r.enabled ? kGreyShadow : sel ? kYellowShadow : kWhiteShadow;
        const float right_w = r.right.empty() ? 0.0f : text_w(1, r.right, 0.85f) + 16.0f;
        const float x_end = x + col_w - 24.0f - (r.gauge >= 0 ? 84.0f : 0.0f);
        if (!r.text.empty()) {   // fitted to the room left of the right-hand value (a long line shrinks)
            const float room = x_end - right_w - tx;
            float s = 0.85f;
            const float w = text_w(1, r.text, s);
            if (w > room && w > 0) s = std::max(0.5f, s * room / w);
            float at = tx;
            if (bx.text_only && r.align) {
                const float ww = text_w(1, r.text, s);
                at = r.align == 1 ? tx + std::max(0.0f, (room - ww) * 0.5f) : tx + std::max(0.0f, room - ww);
            }
            text(cv, 1, r.text, at, y + 1, s, hi, sh);
        }
        if (!r.right.empty()) {
            const float w = text_w(1, r.right, 0.85f);
            text(cv, 1, r.right, x_end - w, y + 1, 0.85f, hi, sh);
        }
        if (r.gauge >= 0) {   // favourites, family: a 10-step gauge at the row's right
            const float gx = x + col_w - 100.0f, gy = y + 9;
            cv.list->AddRectFilled(cv.at(gx, gy), cv.at(gx + 80, gy + 10), IM_COL32(20, 20, 40, 200), 2.0f * cv.k);
            cv.list->AddRectFilled(cv.at(gx, gy), cv.at(gx + 8.0f * float(r.gauge), gy + 10), IM_COL32(240, 170, 60, 255), 2.0f * cv.k);
        }
    }
}

// The single-player menu's base (DrawSingleBase: solo1 bands at the top and bottom, solo48 between)
void backdrop(const Canvas& cv, float alpha_mid, float alpha_bands) {
    image(cv, "solo48", 0, 64, 640, 320, 0, alpha_mid);
    image(cv, "solo1", 0, 0, 640, 64, 0, alpha_bands);
    image(cv, "solo1", 0, 384, 640, 64, 4, alpha_bands);
}

void draw_model(const Canvas& cv, const GameView& v, const Model& m, float alpha_mid) {
    backdrop(cv, alpha_mid, 1.0f);
    if (m.boxes.empty() || m.boxes[0].name != "banner") text(cv, 0, m.title, 40, 22, 1.0f, kCream, kCreamShadow);
    for (size_t i = 0; i < m.boxes.size(); ++i) draw_box(cv, v, m.boxes[i], i + 1 == m.boxes.size());
}

// ---- layouts -------------------------------------------------------------------------------------
void init_imgui(const AuroraWindowSize*) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
}

int seat_count() {
    int n = 0;
    for (int c = 0; c < kPorts; ++c) n += (g_ports >> c & 1) ? 1 : 0;
    return n;
}

// The seat whose client is drawn for seat c (the wrong_panel plant: the next seat with a GBA)
int source_of(int c) {
    if (g_plant != Plant::WrongPanel) return c;
    for (int i = 1; i < kPorts; ++i) {
        const int s = (c + i) % kPorts;
        if (g_ports >> s & 1) return s;
    }
    return c;
}

void decide_takes(long long row) {
    if (row == g_takes_row) return;
    g_takes_row = row;
    g_takes = 0;
    g_hides = 0;
    if (g_mode == Mode::Off) return;
    // Only where it can have the whole screen: several players on one PC keep their own GBA's menus
    if (g_seat >= 0 && g_seat < kPorts && (g_ports >> g_seat & 1)) {
        const Client k = read_client(g_seat);
        // the menu button goes from the map straight to the menu (gba_pads.cpp open_menu): the map isn't shown large in between
        static const bool straight = ffcc::options::get("gba_menu_close") == "map";
        static int g_present_wait = 0;   // fields left for that
        if (!menu_open(k)) g_present_wait = straight ? 45 : 0;
        else if (k.mode != kField || k.screen != kRadar) g_present_wait = 0;
        else if (g_present_wait > 0) --g_present_wait;
        if (menu_open(k) && !g_present_wait && k.fb && k.frame) g_takes |= 1u << g_seat;
    }
    // Online, while the local seat's menu is full screen, the other seats' corner panes are not drawn:
    // only this player's own menu is on their screen.
    if (g_seat >= 0 && (g_takes >> g_seat & 1))
        for (int c = 0; c < kPorts; ++c)
            if ((g_ports >> c & 1) && c != g_seat) g_hides |= 1u << c;
}

}  // namespace

void configure(AuroraConfig& config) {
    const std::string& v = ffcc::options::get("menu_view");
    g_mode = v == "large" ? Mode::Large : v == "native" ? Mode::Native : Mode::Off;
    if (g_mode == Mode::Off) return;
    g_ports = port_gba_ports() | (unsigned(port_gba_upper_ports()) & 0xF) << 4;
    if (env("FFCC_NET")) {
        if (const char* s = env("FFCC_NET_SEAT")) g_seat = std::atoi(s);
    } else if (const char* s = env("FFCC_MENU_SEAT")) {
        g_seat = std::atoi(s);
    }
    ffcc::status::set("menu_view", v.c_str());
    ffcc::status::set("menu_view_seat", static_cast<long long>(g_seat));
    if (!config.imGuiInitCallback) config.imGuiInitCallback = &init_imgui;
    if (const char* p = env("FFCC_MENU_LOG")) g_log = std::fopen(p, "w");
    if (const char* p = env("FFCC_MENU_PLANT")) {
        g_plant = !std::strcmp(p, "wrong_panel")  ? Plant::WrongPanel
                  : !std::strcmp(p, "cursor_row") ? Plant::CursorRow
                  : !std::strcmp(p, "help_next")  ? Plant::HelpNext
                                                  : Plant::None;
        if (g_plant != Plant::None) ffcc::status::set("menu_view_plant", p);
    }
}

void load_art() {
    if (g_mode == Mode::Native || ffcc::panes::shared_map() || ffcc::panes::bonus_lettered() || radar::bonus_shown() || env("FFCC_MENU_ART_DUMP")) menuart::load();
}

bool on() { return g_mode != Mode::Off; }

bool takes(int chan) {
    if (g_mode == Mode::Off || chan < 0 || chan >= kPorts) return false;
    decide_takes(port_vi_fields());
    return ((g_takes | g_hides) >> chan & 1) != 0;
}

void compose(long long row) {
    if (g_mode == Mode::Off) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    const int width = int(ws.native_fb_width), height = int(ws.native_fb_height);
    if (width <= 0 || height <= 0) return;
    decide_takes(port_vi_fields());
    ++g_presents;
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    GameView v;
    bool have_view = false;

    // the log's sources: each seat's client and, when it changed, its raw state, read apart from the drawing
    if (g_log)
        for (int c = 0; c < kPorts; ++c) {
            if (!(g_ports >> c & 1)) continue;
            uint64_t fr = 0;
            const uint32_t* fb = gba::finished_frame(c, &fr);
            const Client k = read_client(c);
            std::fprintf(g_log, "G,%lld,%lld,%d,%d,%d,%d,%d,%d,%llu,%08X\n", row, g_presents, c, k.client ? 1 : 0, k.menu, k.mode,
                         k.screen, k.phase, static_cast<unsigned long long>(fr), fb ? crc_of(fb, kPixels * 4) : 0u);
            if (k.client) {
                std::vector<uint8_t> raw;
                raw_state(c, raw);
                if (raw != g_last_raw[c]) {
                    g_last_raw[c] = raw;
                    static const char* kHex = "0123456789ABCDEF";
                    std::string s;
                    s.reserve(raw.size() * 2);
                    for (uint8_t x : raw) {
                        s += kHex[x >> 4];
                        s += kHex[x & 15];
                    }
                    std::fprintf(g_log, "M,%lld,%lld,%d,%s\n", row, g_presents, c, s.c_str());
                }
            }
        }

    for (int c = 0; c < kPorts; ++c) {
        if (!(g_hides >> c & 1)) continue;
        ++g_hidden;
        if (g_log) std::fprintf(g_log, "H,%lld,%lld,%d\n", row, g_presents, c);
    }
    for (int c = 0; c < kPorts; ++c) {
        if (!(g_takes >> c & 1)) continue;
        const int src = source_of(c);
        const Client k = read_client(src);
        if (!k.fb || !k.frame) continue;
        std::vector<uint8_t> raw;
        if (k.client) raw_state(src, raw);
        const bool native = g_mode == Mode::Native && k.client && native_state(raw) && menuart::loaded();
        if (native) {
            if (!have_view) {
                read_view(&v);
                have_view = true;
            }
            Model m = build(src, raw);
            if (g_plant == Plant::CursorRow)
                for (Box& bx : m.boxes)
                    if (bx.cursor >= 0) bx.cursor += 1;
            Canvas cv;
            cv.list = list;
            // the field dimmed, the 4:3 canvas at the window's height
            const float rw = float(width), rh = float(height);
            list->AddRectFilled(ImVec2(0, 0), ImVec2(rw, rh), IM_COL32(0, 0, 0, 96));
            cv.k = std::min(rw / 640.0f, rh / 448.0f);
            cv.o = ImVec2(std::round((rw - 640.0f * cv.k) * 0.5f), std::round((rh - 448.0f * cv.k) * 0.5f));
            list->PushClipRect(ImVec2(0, 0), ImVec2(rw, rh), true);
            cv.player = c;
            draw_model(cv, v, m, 0.72f);
            list->PopClipRect();
            ++g_native;
            if (m.screen >= 0 && m.screen < kModelScreens) ++g_by_screen[m.screen];
            if (g_log) std::fprintf(g_log, "D,%lld,%lld,%d,%d,%d,%d,%s\n", row, g_presents, c, src, m.screen, m.phase, model_line(m).c_str());
            continue;
        }
        // the client's picture centred at the largest integer scale, the field dimmed behind it
        if (g_mode == Mode::Native) ++g_fallback;
        const int s = std::max(1, std::min(width / kW, height / kH));
        const float pw = float(kW * s), ph = float(kH * s);
        const float x = std::floor((float(width) - pw) * 0.5f), y = std::floor((float(height) - ph) * 0.5f);
        list->AddRectFilled(ImVec2(0, 0), ImVec2(float(width), float(height)), IM_COL32(0, 0, 0, 150));
        if (k.frame != g_tex_frame[c] || src != g_tex_src[c] || !g_tex[c]) {
            g_tex[c] = aurora_imgui_update_texture(g_tex[c], kW, kH, k.fb);
            g_tex_frame[c] = k.frame;
            g_tex_src[c] = src;
        }
        aurora_imgui_add_image_nearest(list, g_tex[c], x, y, pw, ph);
        ++g_large;
        if (g_log)
            std::fprintf(g_log, "P,%lld,%lld,%d,%d,%llu,%08X,%d,%d,%d,%d\n", row, g_presents, c, src,
                         static_cast<unsigned long long>(k.frame), crc_of(k.fb, kPixels * 4), int(x), int(y), int(pw), int(ph));
    }
}

void after_present() {}

void finish(void (*)()) {
    if (g_mode == Mode::Off) return;
    ffcc::status::set("menu_view_presents", g_presents);
    ffcc::status::set("menu_view_large", g_large);
    ffcc::status::set("menu_view_native", g_native);
    ffcc::status::set("menu_view_fallback", g_fallback);
    ffcc::status::set("menu_view_hidden_panes", g_hidden);
    static const char* kField[12] = {"radar", "cmd_list", "items", "equip", "artifacts", "tmp_artifacts", "gil",
                                     "favorites", "family", "letters", "menu", "pause"};
    static const char* kOther[2][3] = {{"shop", "shop_buy", "shop_sell"}, {"smith", "smith_forge", "smith_equip"}};
    static const char* kCMakeNames[5] = {"cmake_name", "cmake_gender", "cmake_tribe", "cmake_trade", "cmake_confirm"};
    for (int i = 0; i < kModelScreens; ++i) {
        if (!g_by_screen[i]) continue;
        std::string name = i < 12 ? kField[i] : "screen" + std::to_string(i);
        if (i >= 20 && i < 25) name = kCMakeNames[i - 20];
        if (i >= 30 && i < 33) name = kOther[0][i - 30];
        if (i >= 40 && i < 43) name = kOther[1][i - 40];
        ffcc::status::count("menu_view_native_screens", name.c_str(), g_by_screen[i]);
    }
    if (g_log) {
        std::fflush(g_log);
        std::fclose(g_log);
        g_log = nullptr;
    }
}

}  // namespace ffcc::hud::menus
