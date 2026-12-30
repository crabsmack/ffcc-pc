// port/hud/buttonart.h: pictures of a controller's buttons and a keyboard's keys, drawn here at run time (shapes and lettering of our
// own: the same on every system, and nothing of the game's). What they stand for: buttons.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ffcc::hud::buttonart {

enum class Shape { Round, Bumper, Trigger, Key, Stick, Keys4 };
enum class Colour { Grey, Green, Red, Blue, Yellow, Pink };

struct Art {
    Shape shape = Shape::Round;
    Colour colour = Colour::Grey;
    // capitals, digits and a few signs; or one sign of its own: < > ^ v (arrows), and PlayStation's x o # t (lower case)
    std::string label;
    char way = 0;              // Stick: the direction, u d l r; 0 none
    std::string more[3] = {};  // Keys4: label is up's key, these are left's, down's and right's

    std::string key() const;
};

bool can_write(const std::string& label);   // every character of it has a shape
// size x size pixels, R G B A bytes; the colour goes on under transparent pixels, so that it can be scaled
std::vector<uint8_t> draw(const Art& art, int size);

}  // namespace ffcc::hud::buttonart
