// port/runtime/cft_code.h: the CFlat VM's bytecode fetch on PC (game/src/cflat_runtime.cpp
// CFlatRuntime::objectFrame). A .cft function's CODE is copied raw (big-endian, as on the disc); an
// instruction is one opcode byte, and opcodes below 0x0C carry a u32 operand at code + 1
// (unaligned), read big-endian here. Included by the game (compiled with the game's flags: no
// host library headers) and by port/tests/w12_cft_test.cpp.
#pragma once

// the operand of the instruction at `code` (opcodes 0x00-0x0B)
static inline unsigned int cft_operand(const unsigned char* code) {
    return (unsigned int)code[1] << 24 | (unsigned int)code[2] << 16 | (unsigned int)code[3] << 8 | code[4];
}
// the instruction's length (objectFrame: `step = code[0] < 0x0C ? 5 : 1`)
static inline int cft_length(unsigned char op) { return op < 0x0C ? 5 : 1; }
// the opcodes objectFrame's switch handles (0x38 and 0x3B fall to its no-op default)
static inline int cft_opcode_known(unsigned char op) {
    return op <= 0x37 || op == 0x39 || op == 0x3A || op == 0x3C || op == 0x3D || op == 0x3E || op == 0x3F;
}
// the opcodes whose operand's low 24 bits are a code offset in the same function (7 jump,
// 8 jump-if-false, 9 jump-if-true)
static inline int cft_is_jump(unsigned char op) { return op == 7 || op == 8 || op == 9; }
