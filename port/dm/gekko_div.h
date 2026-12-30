// Gekko's integer divides by zero, for the game code that divides by a value that can be 0.
//
// On the GameCube `divw` / `divwu` never trap: the PowerPC books leave rD undefined, and the oracle
// (Dolphin 2609b: Source/Core/Core/PowerPC/Interpreter/Interpreter_Integer.cpp divwx/divwux, Jit64's
// Jit_Integer.cpp divwx matching it) gives
//   divw  a / 0 (and 0x80000000 / -1):  a < 0 ? -1 : 0
//   divwu a / 0:                        0
// x64's idiv/div raise #DE instead (exit 0xC0000094). A site uses these only where the GameCube's
// own code divides without a guard (the instruction checked in the pin's asm), so the result is the
// console's, not a fix of the game.
#ifndef FFCC_PORT_DM_GEKKO_DIV_H
#define FFCC_PORT_DM_GEKKO_DIV_H

static inline int gekko_divw(int a, int b) {
    if (b == 0 || ((unsigned int)a == 0x80000000u && b == -1)) return a < 0 ? -1 : 0;
    return a / b;
}

static inline unsigned int gekko_divwu(unsigned int a, unsigned int b) {
    return b == 0 ? 0u : a / b;
}

#endif /* FFCC_PORT_DM_GEKKO_DIV_H */
