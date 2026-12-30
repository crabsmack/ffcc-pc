// port/runtime/reset.cpp: the game's RAM image, put back by the soft reset.
//
// On the console OSResetSystem's restart reboots the disc (__OSReboot: the apploader, the DOL's
// sections from the disc, its static constructors again; ClearArena zeroes the arena). Here the
// DOL's units (the game, MSL, the decomp's SDK C) keep their writable data in .gdata and .gbss and
// list their dynamic initializers in .gctor$m (port/compat/ffcc_reset_sections.h, forced by
// tools/port/build.py). A CRT initializer at .CRT$XCT (after MEM1's at XCB, before every C++
// constructor at XCU; the game's used to run first in XCU, link order) copies both sections and
// then runs the game's initializers in link order; port_reset_game_image() copies the sections
// back and runs them again. Measured in Dolphin (save_load's reference): the 2,000 rows after the
// reboot (row 2,844) repeat the cold boot's rows 0-481 exactly in every traced field but vi
// (+6,371), and rows 0-481 hold no input, so the game keeps nothing across it but the card.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "reset.h"

namespace {

using Init = void (*)(void);

#if defined(__linux__)
}  // namespace
// The ELF image: ffcc_reset_sections.h's gdata/gbss/gconst sections and the game units'
// initializers in gctor_array (tools/linux/inwsl.py renames their .init_array); lld defines the
// __start_/__stop_ symbols of sections named as C identifiers. Weak: absent when no unit has one.
extern "C" {
extern unsigned char __start_gdata[] __attribute__((weak)), __stop_gdata[] __attribute__((weak));
extern unsigned char __start_gbss[] __attribute__((weak)), __stop_gbss[] __attribute__((weak));
extern const Init __start_gctor_array[] __attribute__((weak)), __stop_gctor_array[] __attribute__((weak));
}
namespace {
#else
#pragma section(".gctor$a", read)
#pragma section(".gctor$z", read)
__declspec(allocate(".gctor$a")) const Init g_gctor_begin = nullptr;
__declspec(allocate(".gctor$z")) const Init g_gctor_end = nullptr;
#endif

// One output section of the image (lld-link emits a .gdata per set of flags; build.py makes all RW).
struct Image {
    unsigned char* base = nullptr;
    size_t size = 0;
    unsigned char* copy = nullptr;
};
constexpr int kMaxImages = 8;
Image g_images[kMaxImages];
int g_nimages = 0;
size_t g_data_bytes = 0, g_bss_bytes = 0;
long long g_inits = 0;

void run_inits() {
    g_inits = 0;
#if defined(__linux__)
    const Init* begin = __start_gctor_array;
    const Init* end = __stop_gctor_array;
#else
    const Init* begin = &g_gctor_begin + 1;
    const Init* end = &g_gctor_end;
#endif
    for (const Init* p = begin; p < end; ++p)
        if (*p) {
            (*p)();
            ++g_inits;
        }
}

#if defined(__linux__)
void snap(unsigned char* lo, unsigned char* hi, bool data) {
    if (!lo || hi <= lo) return;
    Image& im = g_images[g_nimages++];
    im.base = lo;
    im.size = size_t(hi - lo);
    im.copy = static_cast<unsigned char*>(std::malloc(im.size));
    if (!im.copy) {
        std::fprintf(stderr, "[port] FATAL: no memory for the game image snapshot (%zu bytes)\n", im.size);
        std::_Exit(4);
    }
    std::memcpy(im.copy, im.base, im.size);
    (data ? g_data_bytes : g_bss_bytes) += im.size;
}
void snapshot() {
    snap(__start_gdata, __stop_gdata, true);
    snap(__start_gbss, __stop_gbss, false);
}
#else
// Every section named .gdata or .gbss, copied (none in the skeleton exe).
void snapshot() {
    auto* mod = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(mod);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(mod + dos->e_lfanew);
    IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s) {
        char n[9] = {};
        std::memcpy(n, s->Name, 8);
        const bool data = !std::strcmp(n, ".gdata"), bss = !std::strcmp(n, ".gbss");
        // a read-only one (lld-link: a unit's first variable in it was const) is never written
        if ((!data && !bss) || !(s->Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
        if (g_nimages == kMaxImages) {
            std::fprintf(stderr, "[port] FATAL: more than %d game data sections\n", kMaxImages);
            std::_Exit(4);
        }
        Image& im = g_images[g_nimages++];
        im.base = mod + s->VirtualAddress;
        im.size = s->Misc.VirtualSize;
        im.copy = static_cast<unsigned char*>(std::malloc(im.size));
        if (!im.copy) {
            std::fprintf(stderr, "[port] FATAL: no memory for the %s snapshot (%zu bytes)\n", n, im.size);
            std::_Exit(4);
        }
        std::memcpy(im.copy, im.base, im.size);
        (data ? g_data_bytes : g_bss_bytes) += im.size;
    }
}
#endif

void startup() {
    snapshot();
    run_inits();
}

}  // namespace

#if defined(__linux__)
// after MEM1's (port/main.cpp, priority 101), before every default-priority C++ constructor
__attribute__((constructor(102), used)) static void ffcc_game_image_init(void) { startup(); }
#else
#pragma section(".CRT$XCT", read)
extern "C" __declspec(allocate(".CRT$XCT")) __attribute__((used)) void (*ffcc_game_image_init)(void) = startup;
#endif

void port_reset_game_image(void) {
    for (int i = 0; i < g_nimages; ++i) std::memcpy(g_images[i].base, g_images[i].copy, g_images[i].size);
    run_inits();
}

port_game_image port_game_image_info(void) { return port_game_image{g_data_bytes, g_bss_bytes, g_inits}; }
