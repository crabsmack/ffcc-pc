// port/online/portrait.h: the characters' portraits in the launcher's rooms and its list of games. The pictures are the
// game's own (dvd/menu/face.tex: 8 across, 13 down, 48 x 48 each), read from the player's own disc image while the
// launcher runs and never kept or sent. What the launchers send each other is a portrait's number; without a disc image
// nothing is drawn.
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

namespace ffcc::portrait {

constexpr int kAcross = 8, kDown = 13, kSide = 48;
constexpr int kNone = -1, kUnknown = 102;   // kUnknown: the sheet's question mark

int of_character(int id);                             // a character's m_id (CharaDat, CCaravanWork), as the game's HUD picks its face
std::string text(const std::vector<int>& faces);      // "3,17,-": one word on the wire; "-" for none at all
std::vector<int> parse(const std::string& word);      // anyone's text: 8 at most, what isn't a character's face is kUnknown

// the sheet from a disc image: kAcross * kSide by kDown * kSide pixels, bytes R G B A; false when it isn't there
bool load(const char* disc, std::vector<uint8_t>* rgba);

}  // namespace ffcc::portrait
