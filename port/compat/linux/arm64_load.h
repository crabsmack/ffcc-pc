// port/compat/linux/arm64_load.h: the arm64 half of the null-read handler (debug.cpp). x86's re-runs the faulting
// instruction against a page of zeros; arm64's loads are few and regular, so this one says what the instruction writes and the
// handler writes the zeros itself. Encodings: the Arm Architecture Reference Manual, "Loads and Stores" (C4.1).
#pragma once
#include <cstdint>

namespace ffcc::debug {

struct Arm64Mem {
    bool load = false;      // a plain load: the fields below are set
    bool store = false;     // a store (or a prefetch-free atomic): never continued
    bool vec = false;       // the targets are vector registers
    int rt[4] = {-1, -1, -1, -1};
    int base = -1;          // the register written back, or -1
    int64_t add = 0;        // what writeback adds
    int add_reg = -1;       // ... or the register it adds (vector structure loads)
};

inline Arm64Mem arm64_mem(uint32_t w) {
    Arm64Mem m;
    const int rt = int(w & 31), rn = int(w >> 5 & 31), rt2 = int(w >> 10 & 31);
    const uint32_t size = w >> 30;
    if ((w & ~31u) == 0xD50B7420u) {   // DC ZVA: clears a block of memory
        m.store = true;
        return m;
    }
    if ((w & 0x3F000000u) == 0x08000000u) {   // exclusive, acquire and release
        (w >> 22 & 1 ? m.load : m.store) = true;
        m.rt[0] = rt;
        if ((w >> 21 & 1) && !(w >> 23 & 1) && size >= 2) m.rt[1] = rt2;   // LDXP
        return m;
    }
    if ((w & 0x3A000000u) == 0x28000000u) {   // pairs
        const uint32_t mode = w >> 23 & 3;
        m.vec = w >> 26 & 1;
        if (size == 3) return m;
        (w >> 22 & 1 ? m.load : m.store) = true;
        m.rt[0] = rt;
        m.rt[1] = rt2;
        if (mode == 1 || mode == 3) {
            const int64_t imm = int64_t(int32_t(w << 10) >> 25);   // bits 21:15, signed
            m.base = rn;
            m.add = imm * (m.vec ? int64_t(4) << size : size == 2 ? 8 : 4);
        }
        return m;
    }
    if ((w & 0x3A000000u) == 0x38000000u) {   // one register
        const uint32_t opc = w >> 22 & 3;
        const bool imm12 = w >> 24 & 1, regoff = w >> 21 & 1;
        m.vec = w >> 26 & 1;
        if (!imm12 && regoff && (w >> 10 & 3) != 2) {   // atomics and authenticated loads
            m.store = true;
            return m;
        }
        const bool is_load = m.vec ? (opc & 1) : opc != 0;
        if (!m.vec && size == 3 && opc >= 2) return m;   // PRFM: never faults
        (is_load ? m.load : m.store) = true;
        m.rt[0] = rt;
        if (!imm12 && !regoff && (w >> 10 & 1)) {   // post- and pre-index
            m.base = rn;
            m.add = int64_t(int32_t(w << 11) >> 23);   // bits 20:12, signed
        }
        return m;
    }
    if ((w & 0xBE000000u) == 0x0C000000u) {   // vector structures: LD1-LD4 of whole registers, LD1R-LD4R
        const bool single = w >> 24 & 1, q = w >> 30 & 1;
        const uint32_t op = w >> 12 & 15;
        if (!(w >> 22 & 1)) {
            m.store = true;
            return m;
        }
        int n = 0;
        int64_t bytes = 0;
        if (!single) {
            n = op == 7 ? 1 : (op == 10 || op == 8) ? 2 : (op == 6 || op == 4) ? 3 : (op == 2 || op == 0) ? 4 : 0;
            bytes = int64_t(n) * (q ? 16 : 8);
        } else if ((op >> 1) >= 6) {   // the replicating forms; a load of one lane keeps the others, so it is refused
            n = int((op >> 1 & 1) << 1 | (w >> 21 & 1)) + 1;
            bytes = int64_t(n) << (w >> 10 & 3);
        }
        if (!n) return m;
        m.load = m.vec = true;
        for (int i = 0; i < n; ++i) m.rt[i] = (rt + i) & 31;
        if (w >> 23 & 1) {
            m.base = rn;
            const int rm = int(w >> 16 & 31);
            if (rm == 31) m.add = bytes;
            else m.add_reg = rm;
        }
        return m;
    }
    return m;
}

}  // namespace ffcc::debug
