// The memory-card save's encode, decode and checksum image on x64: the save
// struct (Mc::SaveDat) stays native in memory and is converted to the GameCube's big-endian layout
// (the generated port/dm/save_swap.cpp) at exactly these three steps. src/memorycard.cpp's
// EncodeData / DecodeData / CalcCrc call them under TARGET_PC (game/patches/src/memorycard.cpp.patch).
//
// The GameCube transform (memorycard.cpp EncodeData, :1818): each u32 from m_random (0x18) to the
// end of the 0xA000 slot is loaded big-endian, rotated left by m_rotateKey % 32 and stored
// byte-reversed (lwbrx), so a slot on the card holds rotl(v) little-endian for each big-endian word
// v of the image. The decomp's body runs that transform on the native struct (its loads are only
// big-endian on the console), so on x64 it is skipped and these functions do it explicitly.
#pragma once

#include <stddef.h>

#include "save_swap.h"

#ifdef __cplusplus
extern "C" {
#endif
// native Mc::SaveDat at buf[0, PORT_SAVE_DAT_SIZE) -> the card's bytes over buf[0, size)
void port_save_encode(void* buf, size_t size);
// the card's bytes over buf[0, size) -> native Mc::SaveDat at buf[0, PORT_SAVE_DAT_SIZE)
void port_save_decode(void* buf, size_t size);
// a big-endian copy of a native Mc::SaveDat (a static buffer, valid until the next call): what the
// GameCube's CalcCrc runs over
const unsigned char* port_save_be_image(const void* dat);
#ifdef __cplusplus
}
#endif
