// port/compat/linux/android_disc.h: a disc image as the player has it, plain or compressed (RVZ, WIA, GCZ, CISO), read as the
// plain disc, through nod. Android only: the game's checks of the disc (android_app.cpp), and the app's before the game's library
// is complete (tools/android/native/image.cpp).
#pragma once
#if defined(__ANDROID__)
#include <cstddef>
#include <cstdint>

struct NodHandle;

namespace ffcc::droid {
bool compressed(int fd);                        // it doesn't begin as a GameCube disc does
NodHandle* open_image(int fd, bool in_order);   // fd stays the caller's; in_order: read from start to end, decoded ahead on more threads
int64_t image_read(NodHandle* h, uint64_t at, void* out, size_t n);   // fewer than n at the end; below 0: it can't be decoded
}  // namespace ffcc::droid
#endif
