// port/gba/panels.h: the GBA client's picture taken apart (the option gba_screens=panels, port/gba/panes.h): its map, status
// window, bonus condition and menus without its backdrop, drawn again from the GBA's memory, with alpha. No window, no
// textures and no options here: the panes (panes.cpp) and the launcher's preview (port/online/gbapreview.cpp) both draw by it.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core.h"

namespace ffcc::panes::panels {

constexpr int kW = 240, kH = 160, kPixels = kW * kH;
constexpr uint32_t kGbaScreen = 0x03003090;   // its gScreen: in the field mode, 0 the radar (map, monsters, treasure, enemy data)
constexpr uint32_t kGbaMode = 0x03003094;   // the client's gMode (screen.h): the field 0, character making, shop, smithy 1-3;
                                            // MODE_CONTROLLER 4 only says to look at the TV (mode.c CtrlMode_Update)
constexpr int kBonusLines = 32;   // the bonus text's strip alone: two lines of text and its edges
constexpr int kBonusLine = 18;    // one map for all: the bonus condition alone, a line of text and its outline
constexpr int kBonusBase = 14;    // the line its letters stand on
constexpr int kCardMost = 134;    // the enemy's data: as wide as it gets but for a long item name

// The client's screen is four layers: BG3 the patterned backdrop in the player's colour, BG2 the radar's map (black and
// white, mixed half and half with what is behind it), BG1 and BG0 the frames, windows and text, and the sprites. Drawn
// again from the memory its last frame was drawn from, without BG3 and without the "GameCube / GBA" sign at the bottom
// right, once over black and once over white: how much a pixel differs is how much of the game shows through it. The
// GBAs are only read. A program that isn't the client (the link-up, the minigame) keeps its whole picture.
struct Picture {
    std::vector<uint8_t> vram, pltt, oam, io;   // as the last finished frame left them (take)
    bool radar = false;                         // it shows the map and status, which a story scene hides (its text is there)
    bool map = false;                           // the radar screen with the map, not the scouter's enemy data
    bool enemy = false;                         // the scouter's: an enemy was hit and lives, so there is data to show
    bool see_tv = false;                        // its screen says "Please look at the TV screen.": nothing to show here
    uint64_t taken = 0;
    int menu = 0;                               // a field menu: its screen (1-10), else 0
    bool status = false;                        // and the status window is beside it
    bool placed = false, moving = false;        // place_menu: its windows are on their way to at[]
    int at[3] = {};                             // how far right the list and the status window are, the description's line
    int capital = 10, line_width = 0;           // one_line_bonus: the lines of its first letter, and its width
    int kind = 0;                               // the radar's: 0 the map, 1 monsters, 2 enemy data, 3 treasure
    bool field = false;                         // it is in the field, whatever screen it shows there: its bonus condition counts
    std::string bonus;                          // the bonus condition, as its client was sent it ("" outside dungeons)
    std::vector<uint32_t> pixels;               // RGBA, straight alpha, kW x kH
    std::vector<uint32_t> card;                 // one map for all: the enemy's data, card_w x card_h, drawn beside the map
    int card_w = 0, card_h = 0;
    uint64_t card_made = 0;
};

struct Style {
    bool stats = true;           // the option gba_stats: the status window beside the map
    bool bonus_on_map = false;   // gba_bonus=map: the bonus condition along the bottom of the map
    bool shared = false;         // one map for everybody, drawn apart: here only what is this player's own
    bool bonus_apart = false;    // gba_bonus=hearts: the bonus condition is written by the player's hearts (panes.cpp), not here
    bool label = false;          // gba_map_label: what this map shows, in its corner, and a frame for enemy data to come
};

// A client's globals, by their GBA addresses
struct Globals {
    const void* gba;
    uint8_t (*read8)(const void* gba, uint32_t addr);
    uint32_t (*read32)(const void* gba, uint32_t addr);
};

// What a client shows now: its picture's memory and its state; bonus: its bonus condition's text too.
void take(Picture& p, const gba::MemView& m, const Globals& g, bool bonus);
// Only its bonus condition: another player's GBA, whose picture isn't shown.
void take_bonus(Picture& p, const Globals& g);
// Draws p.pixels from what was taken; the memory taken is edited, so once per take. right: a right-hand player's. line: the
// bonus condition alone, in one line.
void draw(Picture& p, bool right, bool line, const Style& style);
// The pixels k x k as large: the blending image draw is a filtered one
void enlarge(const std::vector<uint32_t>& from, int w, int h, int k, std::vector<uint32_t>& to);

}  // namespace ffcc::panes::panels
