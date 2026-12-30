/* port/compat/ffcc_reset_sections.h: the console's RAM image of the game, as sections the soft
 * reset can put back (save_load's OSResetSystem at row 2,844; port/runtime/reset.cpp).
 *
 * Force-included first by tools/port/build.py into every unit the DOL holds: the game, MSL, the
 * decomp's SDK C units. On the console a reset reboots the disc: the DOL's .data/.bss come back
 * from the disc and its static constructors run again. Here those units' writable data is in two
 * sections of ffcc.exe, .gdata (initialized) and .gbss (zero-initialized, stored as data), which
 * reset.cpp snapshots before any constructor runs and copies back at a reset, and their dynamic
 * initializers are listed in .gctor$m (not the CRT's .CRT$XCU), which reset.cpp runs at start-up
 * and again after the copy. The port's own code, Aurora and the CRT keep theirs (.data, .bss).
 *
 * Not covered: a function-local static with a dynamic initializer, whose guard variable the
 * compiler puts in the unit's .bss whatever the pragma says; build.py's `reset` analysis lists
 * the game objects defining one (guard symbols ?$TSS / ?$S) and fails the build if any remain.
 */
#ifndef FFCC_RESET_SECTIONS_H
#define FFCC_RESET_SECTIONS_H

#if defined(__linux__)
/* The Linux build (tools/linux/inwsl.py): ELF sections named as C identifiers, so the linker
 * defines __start_/__stop_ symbols for them (reset.cpp's ELF half). The units' dynamic initializers
 * stay in .init_array at compile time; inwsl.py renames that section to gctor_array in each object
 * of these units after compiling, so the loader never runs them and reset.cpp does, in link order. */
#pragma clang section bss="gbss" data="gdata" rodata="gconst"
#else
#pragma data_seg(".gdata")
#pragma bss_seg(".gbss")
/* const data of its own (never written, never restored): clang gives a unit's .gdata the
 * characteristics of the first variable it places there, and a const one made a read-only .gdata
 * that a later writable static of the unit shared (CGame::Calc's `static float a`: a write fault) */
#pragma const_seg(".gconst")
#ifdef __cplusplus
#pragma init_seg(".gctor$m")
#endif
#endif

#endif
