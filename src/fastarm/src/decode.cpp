#include "decode.h"

namespace fastarm {
namespace {

Class ClassifyData(std::uint32_t word) {
    const DataFields f(word);
    if (f.rd == 15 && f.s && !f.Compare()) return Class::Slow;
    if (f.register_shift) {
        if (f.rm == 15 || Bits(word, 11, 8) == 15 || (f.UsesRn() && f.rn == 15) || (!f.Compare() && f.rd == 15)) {
            return Class::Slow;
        }
        if (f.s && f.Logical()) return Class::Slow;  // carry depends on the amount
    }
    if (f.Rrx() && f.s && f.Logical()) return Class::Slow;
    if (!f.immediate && f.rm == 15 && !f.PlainRegister()) return Class::Slow;
    if (f.UsesRn() && f.rn == 15) {
        const bool add = f.opcode == 4;
        const bool subtract_immediate = f.opcode == 2 && f.immediate;
        if (f.s || !(add || subtract_immediate) || (!f.immediate && f.rm == 15)) return Class::Slow;
    }
    return Class::DataProcessing;
}

Class ClassifySingle(std::uint32_t word, bool extra) {
    const bool p = Bit(word, 24);
    const bool w = Bit(word, 21);
    const bool load = Bit(word, 20);
    const unsigned rn = Bits(word, 19, 16);
    const unsigned rt = Bits(word, 15, 12);
    const bool register_offset = extra ? !Bit(word, 22) : Bit(word, 25);
    if (!p && w) return Class::Slow;
    const bool writeback = !p || w;
    if (writeback && (rn == 15 || rn == rt)) return Class::Slow;
    if (register_offset && Bits(word, 3, 0) == 15) return Class::Slow;
    if (rn == 15 && register_offset && !Bit(word, 23)) return Class::Slow;
    if (rt == 15 && (extra || !load || Bit(word, 22))) return Class::Slow;
    return extra ? Class::SingleExtra : Class::Single;
}

// Can HELPER run an instruction that has no dedicated translation? It cannot read pc, write pc or touch memory.
// Encodings that turn out to be unsupported are still reported precisely.
bool IsRegisterOnly(std::uint32_t word) {
    const unsigned group = Bits(word, 27, 25);
    if (word >> 28 == 15) return false;
    if (group == 3) return Bit(word, 4);
    if (group > 1) return false;
    if (group == 0 && Bit(word, 4) && Bit(word, 7)) return Bits(word, 6, 5) == 0 && !Bit(word, 24);
    if (Bits(word, 24, 23) == 2 && !Bit(word, 20)) {
        const unsigned op2 = Bits(word, 7, 4);
        return group == 1 || op2 == 0 || op2 == 5 || (op2 & 9) == 8;
    }
    const DataFields f(word);
    if (!f.Compare() && f.rd == 15) return false;
    return !(f.UsesRn() && f.rn == 15) && (f.immediate || f.rm != 15);
}

Class ClassifyCommon(std::uint32_t word) {
    const unsigned rd = Bits(word, 15, 12);
    const unsigned rm = Bits(word, 3, 0);
    switch (Bits(word, 27, 25)) {
    case 0:
        if (Bit(word, 4) && Bit(word, 7)) {
            const unsigned op = Bits(word, 24, 21);
            const unsigned kind = Bits(word, 6, 5);
            if (kind == 0) {
                const unsigned high = Bits(word, 19, 16);
                if (high == 15 || Bits(word, 11, 8) == 15 || rm == 15) return Class::Slow;
                if (op == 0 || (op == 1 && rd != 15)) return Class::Multiply;
                if (op == 3 && !Bit(word, 20) && rd != 15) return Class::Multiply;
                if (op >= 4 && op <= 7 && !Bit(word, 20) && rd != 15 && rd != high) return Class::MultiplyLong;
                return Class::Slow;
            }
            if (!Bit(word, 20) && kind != 1) {
                const unsigned rn = Bits(word, 19, 16);
                const bool writeback = !Bit(word, 24) || Bit(word, 21);
                if ((rd & 1) != 0 || rd == 14 || rn == 15 || (!Bit(word, 22) && rm == 15)) return Class::Slow;
                if (!Bit(word, 24) && Bit(word, 21)) return Class::Slow;
                return writeback && (rn == rd || rn == rd + 1) ? Class::Slow : Class::Dual;
            }
            return ClassifySingle(word, true);
        }
        if (Bits(word, 24, 23) == 2 && !Bit(word, 20)) {
            const unsigned op = Bits(word, 22, 21);
            const unsigned op2 = Bits(word, 7, 4);
            if (op == 1 && (op2 == 1 || op2 == 3) && rm != 15) return Class::BranchRegister;
            if (op == 3 && op2 == 1 && rm != 15 && rd != 15) return Class::Unary;
            if ((op2 & 9) == 8 && (op == 0 || op == 3) && rm != 15 && Bits(word, 11, 8) != 15 &&
                Bits(word, 19, 16) != 15 && (op == 3 || rd != 15)) {
                return Class::HalfMultiply;
            }
            return Class::Slow;
        }
        return ClassifyData(word);
    case 1: {
        const unsigned op = Bits(word, 24, 20);
        if (op == 0x10 || op == 0x14) return rd == 15 ? Class::Slow : Class::MoveWide;
        if (op == 0x12) return (word & 0x0FFFFF00) == 0x0320F000 ? Class::Nop : Class::Slow;
        if (op == 0x16) return Class::Slow;
        return ClassifyData(word);
    }
    case 2: return ClassifySingle(word, false);
    case 3: {
        if (!Bit(word, 4)) return ClassifySingle(word, false);
        const unsigned op1 = Bits(word, 24, 20);
        const unsigned op2 = Bits(word, 7, 5);
        if (op1 == 0x15 && op2 == 0 && rd == 15 && rm != 15 && Bits(word, 11, 8) != 15 && Bits(word, 19, 16) != 15) {
            return Class::HighMultiply;
        }
        if (rd == 15) return Class::Slow;
        const bool signed_field = op1 == 0x1A || op1 == 0x1B;
        const bool unsigned_field = op1 == 0x1E || op1 == 0x1F;
        if ((signed_field || unsigned_field) && (op2 & 3) == 2) {
            return rm != 15 && Bits(word, 11, 7) + Bits(word, 20, 16) < 32 ? Class::ExtractField : Class::Slow;
        }
        if ((op1 == 0x1C || op1 == 0x1D) && (op2 & 3) == 0) {
            return Bits(word, 20, 16) >= Bits(word, 11, 7) ? Class::InsertField : Class::Slow;
        }
        if (rm == 15) return Class::Slow;
        if (op2 == 3 && Bits(word, 9, 8) == 0 && (op1 == 0x0A || op1 == 0x0B || op1 == 0x0E || op1 == 0x0F)) {
            return Class::Extend;
        }
        const bool reverse = (op1 == 0x0B || op1 == 0x0F) && (op2 == 1 || op2 == 5);
        return reverse && (word & 0x000F0F00) == 0x000F0F00 ? Class::Unary : Class::Slow;
    }
    case 4: {
        const unsigned rn = Bits(word, 19, 16);
        const std::uint32_t list = Bits(word, 15, 0);
        const bool w = Bit(word, 21);
        if (Bit(word, 22) || rn == 15 || list == 0) return Class::Slow;
        if (Bit(word, 20)) return w && Bit(list, rn) ? Class::Slow : Class::Multiple;
        if (Bit(list, 15) || (w && Bit(list, rn) && (list & ((1U << rn) - 1)) != 0)) return Class::Slow;
        return Class::Multiple;
    }
    case 5: return Class::Branch;
    default: return Class::Slow;
    }
}

}  // namespace

Class Classify(std::uint32_t word) {
    if (word >> 28 == 15) {
        const bool preload = (word & 0x0D30F000) == 0x0510F000 || (word & 0x0D70F000) == 0x0450F000;
        return preload && !(Bit(word, 25) && Bit(word, 4)) ? Class::Nop : Class::Slow;
    }
    const Class cls = ClassifyCommon(word);
    return cls == Class::Slow && IsRegisterOnly(word) ? Class::Helper : cls;
}

std::uint32_t FormOf(std::uint32_t word, Class cls) {
    switch (cls) {
    case Class::DataProcessing: {
        const DataFields f(word);
        if (f.immediate) return word & ~0xFFFU;
        return f.register_shift || f.PlainRegister() ? word : (word & ~0xF80U) | 0x80;
    }
    case Class::MoveWide: return word & ~0xF0FFFU;
    case Class::Single: return Bit(word, 25) ? word : word & ~0xFFFU;
    case Class::Branch: return word & ~0xFFFFFFU;
    default: return word;
    }
}

RegisterUse DataUse(std::uint32_t word) {
    const DataFields f(word);
    RegisterUse use;
    if (f.UsesRn()) use.reads |= 1U << f.rn;
    if (!f.immediate) use.reads |= 1U << f.rm;
    if (f.register_shift) use.reads |= 1U << Bits(word, 11, 8);
    if (!f.Compare()) use.writes |= 1U << f.rd;
    use.pure = !f.s && !f.UsesCarry() && !f.Rrx() && f.rd != 15;
    return use;
}

RegisterUse UseOf(std::uint32_t word, Class cls) {
    const auto bit = [word](unsigned low) { return static_cast<std::uint16_t>(1U << Bits(word, low + 3, low)); };
    if (cls == Class::Nop) return {.pure = true};
    if (word >> 28 != 14) return {};
    switch (cls) {
    case Class::DataProcessing: return DataUse(word);
    case Class::MoveWide: return {true, Bit(word, 22) ? bit(12) : std::uint16_t{0}, bit(12)};
    case Class::Multiply:
        return {!Bit(word, 20), static_cast<std::uint16_t>(bit(0) | bit(8) | (Bits(word, 24, 21) != 0 ? bit(12) : 0)),
                bit(16)};
    case Class::Extend: return {true, static_cast<std::uint16_t>(bit(0) | bit(16)), bit(12)};
    case Class::Unary:
    case Class::ExtractField: return {true, bit(0), bit(12)};
    case Class::InsertField: return {true, static_cast<std::uint16_t>(bit(0) | bit(12)), bit(12)};
    default: return {};
    }
}

}  // namespace fastarm
