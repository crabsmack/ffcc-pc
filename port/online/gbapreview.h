// port/online/gbapreview.h: the picture on the launcher's GBA screens page, as the game would draw it with the options chosen
// there. The game's own GBA program (port/gba/native) runs in the launcher for a moment, read from the player's disc image,
// and is sent a small made-up session: a map, four players on it, stats, a bonus condition. What it shows is then drawn by the
// panes' own code (port/gba/panels.h, port/gba/panes.h, port/hud/minimap.h). Nothing read is kept or sent. Without a disc
// image, or with one whose files are not the game's, there is no picture, and the page draws its own.
#pragma once
#include <imgui.h>

#include <string>

struct ImDrawList;
struct SDL_Renderer;

namespace ffcc::gbapreview {

struct Look {
    bool shared = false;            // one map for all, else a player's own screen
    bool panels = true;             // gba_screens=panels, else the whole screen
    bool stats = false;             // gba_stats=shown
    bool bonus_on_map = false;      // gba_bonus=map
    bool hearts = true;             // gba_bonus=hearts
    bool label = true;              // gba_map_label
    std::string font = "bold";      // gba_bonus_font
    bool top = false;               // gba_map_place=top
    bool corner = false;            // gba_screens=corner: over the hearts
    bool one = false;               // online, only the player's own screen
    bool middle = false;            // ... in the middle, at the bottom or (own_top) the top
    bool own_top = false;
    float size = 0;                 // overlay_scale (0: auto)
};

enum class State { Off, Working, Ready, Failed };

// The first call starts reading, on a thread of its own; nothing is read before the page is opened.
void open(SDL_Renderer* ren, const char* disc);
State state();
const std::string& why();   // Failed: what was wrong
// Draws the picture into the rect; false when there is none.
bool draw(ImDrawList* list, const ImVec2& at, const ImVec2& size, const Look& look);
// Draws what the players' GBAs add to a whole 16:9 picture, in its places and at its size there (four players); false when there is none.
bool draw_screen(ImDrawList* list, const ImVec2& at, const ImVec2& size, const Look& look, bool close = false);
// close: a second, larger picture of it in the same frame (its own cache)

// The game's own lettering (its menus' bold one), for the launcher's title, tabs, headings and names; false without a disc image.
bool font_open(SDL_Renderer* ren, const char* disc);
bool font_ready();
bool font_has(const char* text);   // it is ready and has every letter of the text
// Text whose capitals are high pixels tall, their top left (right: top right) at at; its width. rgba: 0xRRGGBBAA. edge: with
// the game's dark outline, for a dark or busy ground; without it plain ink, for a light one
float font_text(ImDrawList* list, const char* text, const ImVec2& at, float high, unsigned rgba, bool right = false, float alpha = 1, bool edge = false);
float font_width(const char* text, float high);
// ImGui's choice, folding part and text with that lettering, ImGui's own where it can't be had.
bool radio(const char* label, bool on);
bool folding(const char* label);
void text(const ImVec4& colour, const char* text);

void close();   // before the renderer goes

}  // namespace ffcc::gbapreview
