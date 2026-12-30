/* port/gba/native/module/cli_pc.c: the client's ARM assembly in C, for the native build.
 * Compiled into the wasm32 module next to the decomp's units; the decomp's own build never sees it.
 * Written from the decomp's crt0.s and joy_reset.s (CC0), same behaviour:
 *
 * - intr_main: acknowledge the highest-priority pending interrupt (IE & IF, in crt0.s's order:
 *   serial first, then VBlank, HBlank, VCount, timers 0-3, DMA 0-3, keypad) by writing its IF bit,
 *   then jump through IntrTable; a game pak interrupt (cartridge removed) turns sound off and halts.
 *   The runtime calls gba_pc_intr_main where the BIOS's IRQ vector would run intr_main.
 * - JoyBus_HardReset: a JOY-bus-booted client with no cartridge (0x080000B2 != 0x96) in JOY-bus
 *   mode (RCNT >> 14 == 3) resets through SWI 0x26.
 * - start_vector's IRQ/user stacks and INTR_VECTOR have no native meaning (the runtime dispatches);
 *   intr_main exists as a symbol because AgbMain copies "its code" into gIntrMainRam (natively a
 *   function index: the copy reads the BIOS region, which reads as zero). */
#ifdef TARGET_PC
#include "global.h"

typedef void (*IntrFunc)(void);
extern const IntrFunc IntrTable[];

static const unsigned short sIntrOrder[] = {
    0x80, 0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x100, 0x200, 0x400, 0x800, 0x1000,
};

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
    for (i = 0; i < 12; i++) {
        bit = (u16)(pending & sIntrOrder[i]);
        if (bit)
            break;
    }
    if (i == 12)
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
#endif
