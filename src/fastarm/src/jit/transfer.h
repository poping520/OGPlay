#pragma once

#include "trace.h"

#include <bit>

namespace fastarm::jit {

// Only immediate transfers have a reusable displacement. Scale is the ARM64
// offset unit (a double VFP register still only requires guest word alignment).
struct Transfer {
    int offset;
    int size;
    int scale;
    bool load;
};

inline Transfer Describe(const Instruction& insn) {
    const auto w = insn.word;
    const bool up = Bit(w, 23), pre = Bit(w, 24), load = Bit(w, 20);
    const int imm = static_cast<int>(insn.imm);
    const int offset = up ? imm : -imm;
    switch (insn.cls) {
    case Class::Single:
    case Class::SingleExtra:
    case Class::Dual: {
        const bool extra = insn.cls != Class::Single;
        const bool dual = insn.cls == Class::Dual;
        if (extra ? !Bit(w, 22) : Bit(w, 25)) return {};
        const int size = dual ? 8 : extra ? (Bits(w, 6, 5) == 2 ? 1 : 2) : (Bit(w, 22) ? 1 : 4);
        return {pre ? offset : 0, size, dual ? 4 : size, dual ? !Bit(w, 5) : load};
    }
    case Class::Multiple: {
        const int size = 4 * std::popcount(w & 65535);
        return {up ? (pre ? 4 : 0) : (pre ? -size : 4 - size), size, 4, load};
    }
    case Class::VfpSingle: {
        const int size = Bit(w, 8) ? 8 : 4;
        return {offset, size, size, load};
    }
    case Class::VfpMultiple: return {up ? 0 : -imm, imm & (Bit(w, 8) ? ~7 : ~3), Bit(w, 8) ? 8 : 4, load};
    default: return {};
    }
}

// Track only definite constant changes. MayWrite includes the base even
// for a single or dual transfer without writeback, so handle those here.
inline bool Adjust(const Instruction& insn, unsigned rn, int& delta) {
    const auto w = insn.word;
    const auto base = Bits(w, 19, 16);
    const bool always = w >> 28 == 14 && !insn.it_state;
    if (insn.cls == Class::DataProcessing) {
        if (Bits(w, 15, 12) != rn) return true;
        const DataFields f(w);
        if (f.Compare()) return true;
        if (!always || base != rn || !f.immediate || (f.opcode != 2 && f.opcode != 4) || insn.imm > 4095) return false;
        delta += f.opcode == 4 ? int(insn.imm) : -int(insn.imm);
        return true;
    }
    int amount = insn.imm;
    if (insn.cls >= Class::Single && insn.cls <= Class::Dual) {
        const bool dual = insn.cls == Class::Dual;
        if ((dual ? !Bit(w, 5) : Bit(w, 20)) && (Bits(w, 15, 12) == rn || (dual && Bits(w, 11, 8) == rn))) return false;
        if (base != rn || (Bit(w, 24) && !Bit(w, 21))) return true;
        if (insn.cls == Class::Single ? Bit(w, 25) : !Bit(w, 22)) return false;
    } else if (insn.cls == Class::Multiple || insn.cls == Class::VfpMultiple) {
        if (insn.cls == Class::Multiple) {
            if (Bit(w, 20) && Bit(w, rn)) return false;
            amount = 4 * std::popcount(w & 65535);
        }
        if (base != rn || !Bit(w, 21)) return true;
    } else
        return !Bit(MayWrite(w, insn.cls), rn);
    if (!always) return false;
    delta += Bit(w, 23) ? amount : -amount;
    return true;
}

}  // namespace fastarm::jit
