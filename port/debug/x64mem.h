// A table-driven locator for the memory operand of one x64 instruction (port/debug's own; no
// third-party decoder). The null-read handler does not emulate instructions: it re-runs the
// faulting one with its address register moved onto a read-only zero page and single-steps it,
// so the instruction's own semantics (width, sign/zero extension, flags, SSE/AVX lanes) apply to
// a value of 0. What it needs from the bytes is only where the ModRM/SIB are and which general
// register(s) form the address; the instruction length is never needed.
//
// Covered: legacy prefixes (66 67 F2 F3 F0 2E 3E 26 36; 64/65 refused), REX, the one-byte map,
// 0F, 0F 38, 0F 3A, VEX (C4/C5) and EVEX (62) encodings, every ModRM memory form (base,
// base+disp, SIB with index and scale, index without base). Refused (they crash with the report):
// RIP-relative and absolute (no register to move), FS/GS segment overrides, opcodes without a
// ModRM that touch memory (string ops, moffs MOV, XLAT), register-only ModRM.
#pragma once

#include <cstdint>

namespace ffcc::debug {

struct MemOperand {
    int base = -1;        // 0..15 (rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8..r15) or -1
    int index = -1;       // same numbering, -1 if none
    int scale = 1;
    int reg = -1;         // ModRM.reg (with REX.R / VEX.R): the other operand of most forms
    bool addr32 = false;  // 0x67 prefix
    bool vex = false;     // VEX or EVEX encoded
    int map = 0;          // 1 = one-byte, 2 = 0F, 3 = 0F 38, 4 = 0F 3A (VEX/EVEX: their mmmmm)
    uint8_t opcode = 0;
    int bytes = 0;        // bytes up to and including ModRM/SIB (not the full length)
};

enum class Locate { Ok, NoModrm, RegisterOnly, RipRelative, Absolute, Segment, Bad };

Locate locate_mem_operand(const uint8_t* ip, MemOperand* out);
const char* locate_name(Locate r);

// The instruction's ModRM.reg operand is only written (a plain load: mov/movzx/movsx/movsxd,
// SSE/AVX loads), so moving an address register that is also ModRM.reg cannot skew the result.
bool pure_load(const MemOperand& m);

}  // namespace ffcc::debug
