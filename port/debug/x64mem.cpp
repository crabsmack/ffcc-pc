// See x64mem.h. Opcode tables per the Intel SDM vol. 2, appendix A (opcode maps).
#include "x64mem.h"

namespace ffcc::debug {
namespace {

// One-byte map: 1 = has a ModRM byte. Prefixes, REX (40-4F), VEX (C4 C5) and EVEX (62) are
// handled before this table is consulted; 0F escapes to the two-byte map.
constexpr bool one_byte_modrm(uint8_t op) {
    const uint8_t lo = op & 0x0F;
    if (op < 0x40)  // ALU blocks: xx0-xx3 and xx8-xxB take ModRM; 0F handled by the caller
        return (lo <= 0x3) || (lo >= 0x8 && lo <= 0xB);
    if (op == 0x63 || op == 0x69 || op == 0x6B) return true;  // movsxd, imul
    if (op >= 0x80 && op <= 0x8F) return true;  // grp1, test, xchg, mov, lea, mov seg, pop r/m
    if (op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0xC7) return true;  // shifts, mov imm
    if (op >= 0xD0 && op <= 0xD3) return true;  // shifts
    if (op >= 0xD8 && op <= 0xDF) return true;  // x87
    if (op == 0xF6 || op == 0xF7 || op == 0xFE || op == 0xFF) return true;  // grp3/4/5
    return false;
}

// Two-byte map (0F xx): everything that can touch memory takes ModRM except these.
constexpr bool two_byte_modrm(uint8_t op) {
    if (op == 0x05 || op == 0x06 || op == 0x07 || op == 0x08 || op == 0x09 || op == 0x0B || op == 0x0E)
        return false;  // syscall, clts, sysret, invd, wbinvd, ud2, femms
    if (op >= 0x30 && op <= 0x37) return false;  // wrmsr rdtsc rdmsr rdpmc sysenter sysexit getsec
    if (op == 0x77) return false;                // emms
    if (op >= 0x80 && op <= 0x8F) return false;  // jcc rel32
    if (op == 0xA0 || op == 0xA1 || op == 0xA2 || op == 0xA8 || op == 0xA9 || op == 0xAA) return false;
    if (op >= 0xC8 && op <= 0xCF) return false;  // bswap
    return true;
}

}  // namespace

const char* locate_name(Locate r) {
    switch (r) {
        case Locate::Ok: return "ok";
        case Locate::NoModrm: return "no ModRM (string op, moffs, xlat, ...)";
        case Locate::RegisterOnly: return "register-only ModRM";
        case Locate::RipRelative: return "RIP-relative";
        case Locate::Absolute: return "absolute disp32";
        case Locate::Segment: return "FS/GS override";
        case Locate::Bad: return "undecodable";
    }
    return "?";
}

Locate locate_mem_operand(const uint8_t* ip, MemOperand* out) {
    MemOperand m;
    const uint8_t* p = ip;
    bool segment = false;
    // Legacy prefixes (at most 14 bytes of them in a valid instruction).
    for (int i = 0; i < 14; ++i) {
        const uint8_t b = *p;
        if (b == 0x66 || b == 0xF2 || b == 0xF3 || b == 0xF0 || b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36) {
            ++p;
        } else if (b == 0x67) {
            m.addr32 = true;
            ++p;
        } else if (b == 0x64 || b == 0x65) {
            segment = true;
            ++p;
        } else {
            break;
        }
    }
    int rex_r = 0, rex_x = 0, rex_b = 0;
    if ((*p & 0xF0) == 0x40) {  // REX
        rex_r = (*p >> 2) & 1;
        rex_x = (*p >> 1) & 1;
        rex_b = *p & 1;
        ++p;
    }
    if (*p == 0xC5) {  // 2-byte VEX: C5 [R vvvv L pp] op modrm
        m.vex = true;
        rex_r = ((p[1] >> 7) & 1) ^ 1;
        m.map = 2;
        m.opcode = p[2];
        p += 3;
    } else if (*p == 0xC4) {  // 3-byte VEX: C4 [R X B mmmmm] [W vvvv L pp] op modrm
        m.vex = true;
        rex_r = ((p[1] >> 7) & 1) ^ 1;
        rex_x = ((p[1] >> 6) & 1) ^ 1;
        rex_b = ((p[1] >> 5) & 1) ^ 1;
        const int mm = p[1] & 0x1F;
        if (mm < 1 || mm > 3) return Locate::Bad;
        m.map = mm + 1;
        m.opcode = p[3];
        p += 4;
    } else if (*p == 0x62) {  // EVEX: 62 [R X B R' 0 m m m] [W vvvv 1 pp] [z L'L b V' aaa] op modrm
        m.vex = true;
        rex_r = ((p[1] >> 7) & 1) ^ 1;
        rex_x = ((p[1] >> 6) & 1) ^ 1;
        rex_b = ((p[1] >> 5) & 1) ^ 1;
        const int mm = p[1] & 0x07;
        if (mm < 1 || mm > 3) return Locate::Bad;  // maps 5/6 (FP16) not expected from the port
        m.map = mm + 1;
        m.opcode = p[4];
        p += 5;
    } else if (*p == 0x0F) {
        if (p[1] == 0x38 || p[1] == 0x3A) {
            m.map = p[1] == 0x38 ? 3 : 4;
            m.opcode = p[2];
            p += 3;
        } else {
            m.map = 2;
            m.opcode = p[1];
            if (!two_byte_modrm(m.opcode)) return Locate::NoModrm;
            p += 2;
        }
    } else {
        m.map = 1;
        m.opcode = *p;
        if (!one_byte_modrm(m.opcode)) return Locate::NoModrm;
        ++p;
    }
    const uint8_t modrm = *p++;
    const int mod = modrm >> 6, rm = modrm & 7;
    m.reg = ((modrm >> 3) & 7) | (rex_r << 3);
    if (mod == 3) return Locate::RegisterOnly;
    if (rm == 4) {  // SIB
        const uint8_t sib = *p++;
        m.scale = 1 << (sib >> 6);
        const int index = ((sib >> 3) & 7) | (rex_x << 3);
        if (index != 4) m.index = index;  // 100b without REX.X = no index
        if ((sib & 7) == 5 && mod == 0) {
            m.base = -1;  // disp32 [+ index*scale]
            if (m.index < 0) return Locate::Absolute;
        } else {
            m.base = (sib & 7) | (rex_b << 3);
        }
    } else if (rm == 5 && mod == 0) {
        return Locate::RipRelative;
    } else {
        m.base = rm | (rex_b << 3);
    }
    if (segment) return Locate::Segment;
    m.bytes = int(p - ip);
    *out = m;
    return Locate::Ok;
}

bool pure_load(const MemOperand& m) {
    if (m.vex) return true;  // VEX/EVEX ModRM.reg is a vector register, never a GPR address
    if (m.map == 1) return m.opcode == 0x8A || m.opcode == 0x8B || m.opcode == 0x63;
    if (m.map == 2) {
        const uint8_t o = m.opcode;
        if (o == 0xB6 || o == 0xB7 || o == 0xBE || o == 0xBF) return true;  // movzx, movsx
        if ((o >= 0x10 && o <= 0x17) || (o >= 0x28 && o <= 0x2F) || (o >= 0x50 && o <= 0x7F))
            return true;  // SSE: ModRM.reg is an xmm register (or a GPR only as a destination)
        if (o >= 0x40 && o <= 0x4F) return false;  // cmovcc keeps the old value when false
    }
    return m.map >= 3;  // 0F 38 / 0F 3A: SSE4/AES/SHA lanes in xmm registers
}

}  // namespace ffcc::debug
