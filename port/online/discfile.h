// port/online/discfile.h: a file of the player's own disc image, read while the launcher runs (nothing of it is kept).
#pragma once
#include <stdint.h>

#include <vector>

namespace ffcc::discfile {

// path: from the disc's root ("dvd/menu/face.tex"). False when it isn't there, is larger than most, or can't be read.
bool read(const char* disc, const char* path, std::vector<uint8_t>* out, uint32_t most = 4u << 20);

}  // namespace ffcc::discfile
