// port/runtime/reset.h: the game's RAM image for the soft reset (reset.cpp).
#pragma once

#include <cstddef>

struct port_game_image {
    size_t data_bytes, bss_bytes;   // .gdata, .gbss
    long long initializers;         // the game's dynamic initializers run at the last start
};

// .gdata and .gbss back to the bytes the loader mapped, then the game's initializers again.
void port_reset_game_image(void);
port_game_image port_game_image_info(void);
