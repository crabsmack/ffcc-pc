// port/hud/menuart.h: the single-player menu's art (port/hud/menuview.h), loaded from the
// disc at run time and never stored anywhere else: the texture sets dvd/menu/solo2.tex and solo1.tex
// (the textures singmenu.cpp's tables name: solo1 ... solo64; CTextureSet's chunk layout,
// game/src/textureman.cpp) and the fonts dvd/menu/gc22.fnt (the menus' main font, FontMan's internal
// 22) and dvd/menu/subfont.fnt (the item lists' font, singmenu.cpp m_fonts[4]); CFont's layout
// (game/src/fontman.cpp: FONT { INFO, DATA, TXTR }), its palettes built as CMenuPcs::loadFont builds
// them (p_menu.cpp: 16 indices, the highlight colour for 0-7, blended to the shadow colour for 8-15,
// alpha from the index's ramp).
//
// Own code (the formats as the decomp reads them; GX texture formats as the GameCube's hardware
// defines them: I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4/C8 with the game's two-IA8 TLUT, CMPR).
// load() reads the files through the SDK's synchronous DVD calls (Aurora's DVDOpen / DVDReadPrio /
// DVDClose: unhooked, no completion, no game memory touched) once, at start-up before the game runs;
// the pictures are uploaded to ImGui at first use, inside a frame.
//
// FFCC_MENU_ART_DUMP=DIR: every decoded texture and font atlas written there as a PNG at load (game
// output: under <artifacts>, never in git).
#pragma once

#include <imgui.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ffcc::hud::menuart {

struct Image {
    std::string name;
    int w = 0, h = 0;
    std::vector<uint32_t> rgba;   // R, G, B, A bytes (little-endian 0xAABBGGRR)
    ImTextureID tex = 0;
};

// The glyph of one character (CFontGlyphEntry, metrics[0]: no shadow)
struct Glyph {
    bool ok = false;
    int index = 0, left = 0, width = 0;
    int edge = 0;   // how far its outline is drawn past left and width, on each side
    int ink0 = 0, ink1 = 0;   // the first and last column of its stroke in the cell
};

struct Font {
    bool ok = false;
    int gw = 0, gh = 0, cols = 0;
    Glyph glyphs[256];
    Image index;                    // the atlas' palette indices (0-15) in the red byte: the characters' cells only
    std::vector<uint8_t> smooth;    // the same kUp times larger each way, indices x 16: what is drawn
    int ink_top = 0, ink_bottom = 0;   // the lines a capital's stroke takes
    std::vector<Image> tinted;      // per palette (highlight, shadow): built at first use
    std::vector<uint64_t> keys;
};

// Reads the files (once; false and a status menu_art_error when one is missing or bad).
bool load();
bool loaded();
// A font from its file's bytes, for a program that reads the disc itself (the launcher's preview); false for a damaged one.
bool read_font(const std::vector<uint8_t>& file, const char* name, Font& font);
// The textures of one set from its file's bytes, likewise; empty for a damaged one.
std::vector<Image> read_set(const std::vector<uint8_t>& file);
// A texture of the sets by its name ("solo25"), uploaded at first use; nullptr when absent.
const Image* tex(const char* name);
// 0: gc22 (the menus' font), 1: subfont (the lists')
Font* font(int which);
// As a highlight: no outline, only the stroke in the shadow colour, for text on a light ground.
constexpr uint32_t kNoEdge = 0x01010100;
// The atlas of `f` with palette (highlight, shadow) as loadFont builds it, uploaded at first use.
ImTextureID font_tex(Font& f, uint32_t highlight, uint32_t shadow);
// Where the strokes of `text`, drawn at (0, 0) at scale 1, begin and end; its lines are a capital's.
struct Ink { float left, top, right, bottom; };
Ink ink(const Font& f, const char* text, float margin);
// Width of `text` in font pixels at scale 1 with `margin` (CFont::GetWidth: (margin + width) a glyph).
float text_width(const Font& f, const char* text, float margin);
// Draws `text` at canvas (x, y) (the glyphs' top) on a canvas at `o` with `k` screen pixels per canvas
// pixel, the glyph scale `scale`, colours 0xRRGGBBAA; returns the canvas x after it.
float draw_text(ImDrawList* list, Font& f, const char* text, ImVec2 o, float x, float y, float k, float scale, float margin,
                uint32_t highlight, uint32_t shadow, float alpha);
// Counts for the status: textures decoded, fonts, bytes read
int textures();
long long bytes_read();

}  // namespace ffcc::hud::menuart
