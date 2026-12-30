#include "dolphin.h"

// rand.c from Runtime library

static u32 next = 1;

#if TARGET_PC
void port_rand_note(void* ra);   // port/runtime/runtime.cpp: FFCC_RAND_LOG's caller log
#endif /* TARGET_PC */
u32 rand(void)
{
#if TARGET_PC
	port_rand_note(__builtin_return_address(0));
#endif /* TARGET_PC */
	next = 0x41C64E6D * next + 12345;
	return (next >> 16) & 0x7FFF;
}

void srand(u32 seed) { next = seed; }
#if TARGET_PC
// the v1 trace's rng field (Dolphin reads `next` at 0x8032DBF0; port/runtime/game_rows.cpp)
u32 port_msl_rand_state(void) { return next; }
// the render-only pose pass puts `next` back after it (port/p5/poses.cpp)
void port_msl_rand_restore(u32 state) { next = state; }
#endif /* TARGET_PC */
