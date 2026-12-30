/* port/gba/native/module/mgr_pc.c: the minigame's ARM assembly in C, for the native build.
 * Compiled into the wasm32 module next to the decomp's units; the decomp's own build never sees it.
 * Written from the decomp's gba/src/mgr/crt0.s and joy_reset.s (CC0), same behaviour:
 *
 * - intr_main: acknowledge the highest-priority pending interrupt (IE & IF, in the minigame's
 *   crt0.s order: serial, VBlank, VCount, HBlank, DMA 0-3, then keypad; the timers have no slot)
 *   by writing its IF bit, then jump through IntrTable by that slot; nothing of the first eight
 *   pending: slot 8 with IF written as (pending & keypad), possibly 0, as crt0.s's fall-through
 *   does; a game pak interrupt (cartridge removed) turns sound off and halts.
 * - JoyBus_HardReset: as the client's (SWI 0x26 when JOY-booted with no cartridge in JOY-bus mode).
 * - start_vector's stacks and INTR_VECTOR have no native meaning (the runtime dispatches);
 *   intr_main exists as a symbol because InitGame copies "its code" into gIntrMainRam.
 * - newlib's ARM syscalls (libc/arm/syscalls.c, libcfunc.c: Angel semihosting SWIs, ARM inline
 *   asm): linked on the GBA through vsprintf's stdio but never called by the minigame (it only
 *   formats into a string); natively each traps, so a call would show as a trap, not pass silently. */
#ifdef TARGET_PC
#include "global.h"

typedef void (*IntrFunc)(void);
extern const IntrFunc IntrTable[];

/* m4a's music player count (m4a_internal.h GBA_PC_NUM_MUSIC_PLAYERS_VAR): mgr00's 3; the runtime
 * sets each image's at load (tools/p4/mgr_variants.py) */
u16 gba_pc_num_music_players = 3;

static const unsigned short sIntrOrder[] = {0x80, 0x1, 0x4, 0x2, 0x100, 0x200, 0x400, 0x800};

void gba_pc_intr_main(void)
{
    u32 ieif = *(vu32 *)0x04000200;
    u32 pending = ieif & (ieif >> 16);
    u32 i;
    u16 bit = 0;

    if (pending & 0x2000) {
        *(vu8 *)0x04000084 = (u8)(pending & 0x2000);   /* strneb r0, [r3, #-0x17C]: writes 0 */
        gba_pc_halt_forever();
    }
    for (i = 0; i < 8; i++) {
        bit = (u16)(pending & sIntrOrder[i]);
        if (bit)
            break;
    }
    if (i == 8)
        bit = (u16)(pending & 0x1000);
    REG_IF = bit;
    IntrTable[i]();
}

void intr_main(void)
{
}

void JoyBus_HardReset(void)
{
    if (*(vu8 *)0x080000B2 == 0x96)
        return;
    if ((REG_RCNT >> 14) != 3)
        return;
    gba_pc_HardReset();
}

/* newlib's syscalls (never reached by the minigame: see the header) */
struct stat;
int _read(int f, char *p, int n) { (void)f; (void)p; (void)n; __builtin_trap(); }
int _write(int f, const char *p, int n) { (void)f; (void)p; (void)n; __builtin_trap(); }
int _lseek(int f, int o, int w) { (void)f; (void)o; (void)w; __builtin_trap(); }
int _close(int f) { (void)f; __builtin_trap(); }
int _fstat(int f, struct stat *s) { (void)f; (void)s; __builtin_trap(); }
void *_sbrk(int n) { (void)n; __builtin_trap(); }
int isatty(int f) { (void)f; __builtin_trap(); }
void abort(void) { __builtin_trap(); }
/* vfprintf's %Lf reads a long double: 64 bits on the GBA's GCC, 128 on wasm32, whose conversion is a
 * compiler-rt call; the minigame formats no floating point, so never reached */
double __trunctfdf2(long double x) { (void)x; __builtin_trap(); }
#endif
