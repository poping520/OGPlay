#include "batch.h"

#include "reference.h"

#include <bit>

namespace fastarm {
namespace {

constexpr unsigned kZero = 15;  // Context::regs[15] holds zero inside a batch
constexpr unsigned kTemp = 16;  // Context::batch_temp
constexpr unsigned kOnes = 17;  // Context::batch_ones
constexpr std::uint32_t kKeepAll = 0xF0000000;
constexpr std::uint32_t kKeepCarryOverflow = 0x30000000;
constexpr std::uint32_t kTestZero = 0x10;  // in `keep`: the upper half of `taken` applies if the result is zero
constexpr std::uint32_t kPlain = 32U;  // logic shift that cancels the n & y term
constexpr std::uint32_t kNarrow = 1U << 23;
constexpr std::uint32_t kByte = 1U << 24;

constexpr std::uint32_t Registers(unsigned d, unsigned n, unsigned m) {
    return (m << 8) | (n << 13) | (d << 18);
}

// A value derived from one register: (((ror(m, shift)) & mask) ^ invert) + addend.
struct Operand {
    unsigned m = kZero;
    unsigned shift = 0;
    std::uint32_t mask = 0;
    std::uint32_t invert = 0;
    std::uint32_t addend = 0;

    static Operand Constant(std::uint32_t value) { return {.addend = value}; }

    static Operand Register(unsigned m) { return {.m = m, .mask = ~0U}; }

    // A bit field moved to bit 0 and extended.
    static Operand Field(unsigned m, unsigned shift, unsigned width, bool is_signed) {
        const std::uint32_t mask = width == 32 ? ~0U : (1U << width) - 1;
        const std::uint32_t sign = is_signed ? 1U << (width - 1) : 0;
        return {.m = m, .shift = shift & 31, .mask = mask, .invert = sign, .addend = 0U - sign};
    }

    static Operand Shifted(unsigned m, unsigned type, unsigned amount) {
        if (type == 0) return {.m = m, .shift = (32 - amount) & 31, .mask = ~0U << amount};
        if (type == 3) return {.m = m, .shift = amount, .mask = ~0U};
        if (amount == 0) return type == 1 ? Constant(0) : Field(m, 31, 1, true);  // LSR #32, ASR #32
        return Field(m, amount, 32 - amount, type == 2);
    }

    [[nodiscard]] bool IsPlain() const { return shift == 0 && mask == ~0U && invert == 0 && addend == 0; }

    // ~value and -value need no extra work: ~(v + a) = ~v - a.
    [[nodiscard]] Operand Not() const {
        Operand result = *this;
        result.invert = ~invert;
        result.addend = 0U - addend;
        return result;
    }

    [[nodiscard]] Operand Negated() const {
        Operand result = Not();
        result.addend += 1;
        return result;
    }
};

Element Add(unsigned d, unsigned n, const Operand& y) {
    return {ElementType::Alu, {Registers(d, n, y.m) | y.shift | (kPlain << 26), y.mask, y.invert, y.addend}};
}

Element Move(unsigned d, const Operand& y) {
    return Add(d, kZero, y);
}

// n | y and n ^ y; the operand must not have an addend.
Element Combine(unsigned d, unsigned n, const Operand& y, bool exclusive) {
    return {ElementType::Alu, {Registers(d, n, y.m) | y.shift | ((exclusive ? 1U : 0U) << 26), y.mask, y.invert, 0}};
}

struct Width {
    unsigned size;
    bool is_signed;
};

// [n + (m << shift) + addend]
Element Transfer(bool load, Width width, unsigned d, unsigned n, unsigned m, unsigned shift, std::uint32_t addend) {
    const std::uint32_t control = Registers(d, n, m) | shift | ((width.size - 1) << 30);
    if (!load) {
        const std::uint32_t size = width.size == 4 ? 0 : kNarrow | (width.size == 1 ? kByte : 0);
        return {ElementType::Store, {control | size, addend, 0, 0}};
    }
    const std::uint32_t mask = width.size == 4 ? ~0U : (1U << (width.size * 8)) - 1;
    return {ElementType::Load, {control, addend, mask, width.is_signed ? (mask >> 1) + 1 : 0}};
}

bool EncodeData(const Decoded& insn, ElementList& list) {
    const DataFields f(insn.word);
    if (f.Compare() || f.rd == 15 || f.register_shift || f.UsesCarry() || f.Rrx()) return false;
    Operand y;
    if (f.immediate) {
        y = Operand::Constant(insn.imm);
    } else if (f.rm == 15) {
        y = Operand::Constant(insn.pc_operand);
    } else {
        y = Operand::Shifted(f.rm, f.shift_type, f.shift_amount);
    }
    const unsigned d = f.rd;
    const unsigned n = f.rn;
    if (f.UsesRn() && n == 15) {
        if (f.opcode != 4 && f.opcode != 2) return false;
        if (f.opcode == 2) y = y.Negated();
        y.addend += insn.pc_operand;
        list.Add(Move(d, y));
        return true;
    }
    const bool constant = y.mask == 0;  // also a register shifted out entirely
    if (constant && insn.inverted) y.addend = ~y.addend;
    switch (f.opcode) {
    case 2: list.Add(Add(d, n, y.Negated())); return true;
    case 3:
        if (constant) {
            Operand negated = Operand::Register(n).Negated();
            negated.addend += y.addend;
            list.Add(Move(d, negated));
        } else {
            Operand negated = Operand::Register(n).Negated();
            unsigned base = y.m;
            if (!y.IsPlain()) {
                list.Add(Move(kTemp, y));
                base = kTemp;
            }
            list.Add(Add(d, base, negated));
        }
        return true;
    case 4: list.Add(Add(d, n, y)); return true;
    case 13: list.Add(Move(d, y)); return true;
    case 15: list.Add(Move(d, y.Not())); return true;
    default: break;
    }
    if (constant) {
        const std::uint32_t value = y.addend;
        Operand result = Operand::Register(n);
        if (f.opcode == 0) result.mask = value;
        if (f.opcode == 14) result.mask = ~value;
        if (f.opcode == 12) result.mask = ~value;
        if (f.opcode == 12 || f.opcode == 1) result.invert = value;
        list.Add(Move(d, result));
        return true;
    }
    if (y.addend != 0) {  // arithmetic shift: the bitwise forms need the value itself
        list.Add(Move(kTemp, y));
        y = Operand::Register(kTemp);
    }
    if (insn.inverted) y = y.Not();
    if (f.opcode == 12 || f.opcode == 1) {
        list.Add(Combine(d, n, y, f.opcode == 1));
        return true;
    }
    // n & ~y = (n | y) - y, and AND is the same with ~y. The temporary cannot hold two values.
    if (list.count != 0) return false;
    if (f.opcode == 0) y = y.Not();
    list.Add(Combine(kTemp, n, y, false));
    list.Add(Add(d, kTemp, y.Negated()));
    return true;
}

bool EncodeTransfer(const Decoded& insn, bool extra, ElementList& list) {
    const std::uint32_t word = insn.word;
    const bool p = Bit(word, 24);
    const bool up = Bit(word, 23);
    const bool load = Bit(word, 20);
    const bool writeback = !p || Bit(word, 21);
    const unsigned n = Bits(word, 19, 16);
    const unsigned d = Bits(word, 15, 12);
    if (d == 15) return false;
    Width width{4, false};
    if (!extra) {
        if (Bit(word, 22)) width.size = 1;
    } else {
        const unsigned kind = Bits(word, 6, 5);
        width = {kind == 2 ? 1U : 2U, kind != 1};
    }
    if (extra ? Bit(word, 22) : !Bit(word, 25)) {
        const std::uint32_t offset = up ? insn.imm : 0U - insn.imm;
        if (n == 15) {
            list.Add(Transfer(load, width, d, kZero, kZero, 0, insn.pc_operand + offset));
            return true;
        }
        list.Add(Transfer(load, width, d, n, kZero, 0, p ? offset : 0));
        if (writeback) list.Add(Add(n, n, Operand::Constant(offset)));
        return true;
    }
    const unsigned m = Bits(word, 3, 0);
    const unsigned type = extra ? 0 : Bits(word, 6, 5);
    const unsigned amount = extra ? Bits(word, 11, 8) : Bits(word, 11, 7);
    if (n == 15 || (type == 3 && amount == 0)) return false;
    if (p && up && !writeback && type == 0) {
        list.Add(Transfer(load, width, d, n, m, amount, 0));
        return true;
    }
    Operand offset = Operand::Shifted(m, type, amount);
    if (!up) offset = offset.Negated();
    list.Add(Add(kTemp, n, offset));
    list.Add(Transfer(load, width, d, p ? kTemp : n, kZero, 0, 0));
    if (writeback) list.Add(Move(n, Operand::Register(kTemp)));
    return true;
}

}  // namespace

bool EncodeElements(const Decoded& insn, ElementList& list) {
    const std::uint32_t word = insn.word;
    const unsigned rd = Bits(word, 15, 12);
    const unsigned rn = Bits(word, 19, 16);
    const unsigned rm = Bits(word, 3, 0);
    switch (insn.cls) {
    case Class::Nop: return true;
    case Class::DataProcessing: return EncodeData(insn, list);
    case Class::MoveWide: {
        const std::uint32_t imm = (rn << 12) | Bits(word, 11, 0);
        Operand value = Operand::Constant(imm);
        if (Bit(word, 22)) value = {.m = rd, .mask = 0xFFFF, .invert = imm << 16};
        list.Add(Move(rd, value));
        return true;
    }
    case Class::Extend: {
        const unsigned op1 = Bits(word, 24, 20);
        const unsigned width = (op1 & 1) != 0 ? 16 : 8;
        const unsigned rotate = Bits(word, 11, 10) * 8;
        if (rotate + width > 32) return false;
        list.Add(Add(rd, rn == 15 ? kZero : rn, Operand::Field(rm, rotate, width, op1 < 0x0C)));
        return true;
    }
    case Class::ExtractField:
        list.Add(Move(rd, Operand::Field(rm, Bits(word, 11, 7), Bits(word, 20, 16) + 1, !Bit(word, 22))));
        return true;
    case Class::InsertField: {
        const unsigned lsb = Bits(word, 11, 7);
        const unsigned width = Bits(word, 20, 16) - lsb + 1;
        const std::uint32_t mask = (width == 32 ? ~0U : (1U << width) - 1) << lsb;
        Operand kept = Operand::Register(rd);
        kept.mask = ~mask;
        if (rm == 15) {
            list.Add(Move(rd, kept));
            return true;
        }
        list.Add(Move(kTemp, kept));
        list.Add(Add(rd, kTemp, {.m = rm, .shift = (32 - lsb) & 31, .mask = mask}));
        return true;
    }
    case Class::Single: return EncodeTransfer(insn, false, list);
    case Class::SingleExtra: return EncodeTransfer(insn, true, list);
    case Class::Branch:  // followed by the trace
        if (Bit(word, 24)) list.Add(Move(14, Operand::Constant(insn.next)));
        return true;
    default: return false;
    }
}

bool EncodeFlags(const Decoded& insn, bool carry_live, Element& element) {
    const std::uint32_t word = insn.word;
    if (insn.cls != Class::DataProcessing) return false;
    const DataFields f(word);
    if (!f.s || f.register_shift || f.Rrx() || (f.UsesRn() && f.rn == 15) || (!f.immediate && f.rm == 15)) return false;
    Operand y = f.immediate ? Operand::Constant(insn.imm) : Operand::Shifted(f.rm, f.shift_type, f.shift_amount);
    const unsigned d = f.Compare() ? kTemp : f.rd;
    const auto make = [&](unsigned n, const Operand& operand, std::uint32_t keep) {
        element = {ElementType::Branch,
                   {Registers(d, n, operand.m) | operand.shift, operand.mask, operand.invert, operand.addend, 0, keep}};
        return true;
    };
    if (f.opcode == 2 || f.opcode == 10) return make(f.rn, y, 0);  // SUBS, CMP
    const bool shifter_carry = f.immediate ? Bits(word, 11, 8) != 0 : !f.PlainRegister();
    if (shifter_carry && carry_live) return false;
    // N and Z of a value v: -1 - ~v = v.
    if (f.opcode == 13) return make(kOnes, y.Not(), kKeepCarryOverflow);
    if (f.opcode == 15) return make(kOnes, y, kKeepCarryOverflow);
    if ((f.opcode == 0 || f.opcode == 8 || f.opcode == 14) && f.immediate) {
        Operand masked = Operand::Register(f.rn);
        masked.mask = f.opcode == 14 ? ~y.addend : y.addend;
        return make(kOnes, masked.Not(), kKeepCarryOverflow);
    }
    return false;
}

std::uint32_t ConditionMask(unsigned condition) noexcept {
    std::uint32_t mask = 0;
    for (std::uint32_t flags = 0; flags < 16; ++flags)
        mask |= ConditionPassed(condition, flags << 28) ? 1U << flags : 0;
    return mask;
}

Element EncodeBranch(unsigned condition) noexcept {
    return {ElementType::Branch, {Registers(kTemp, kZero, kZero), 0, 0, 0, ConditionMask(condition), kKeepAll}};
}

Element EncodeCompareBranch(std::uint32_t word) noexcept {
    const std::uint32_t taken = Bit(word, 20) ? 0x0000FFFF : 0xFFFF0000;
    return {ElementType::Branch, {Registers(kTemp, Bits(word, 19, 16), kZero), 0, 0, 0, taken, kKeepAll | kTestZero}};
}

Block EncodeBlock(const Decoded& insn) noexcept {
    const std::uint32_t word = insn.word;
    if (insn.cls == Class::Dual) {
        const unsigned rn = Bits(word, 19, 16);
        const std::uint32_t offset = Bit(word, 23) ? insn.imm : 0U - insn.imm;
        const bool indexed = Bit(word, 24);
        const bool writeback = !indexed || Bit(word, 21);
        const bool literal = rn == 15;
        const std::uint32_t lowest = (indexed ? offset : 0) + (literal ? insn.pc_operand : 0);
        const unsigned base = writeback ? rn : kTemp;
        return {2,
                !Bit(word, 5),
                {((literal ? kZero : rn) | (base << 8)) | (std::uint64_t{lowest} << 32),
                 Bits(word, 15, 12) | Bits(word, 11, 8) << 4, writeback ? offset : 0}};
    }
    const bool p = Bit(word, 24);
    const bool u = Bit(word, 23);
    const unsigned rn = Bits(word, 19, 16);
    const std::uint32_t list = Bits(word, 15, 0);
    const auto size = static_cast<std::uint32_t>(std::popcount(list)) * 4;
    const std::uint32_t offset = u ? (p ? 4U : 0U) : (p ? 0U : 4U) - size;
    std::uint64_t registers = 0;
    unsigned count = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (Bit(list, i)) registers |= std::uint64_t{i} << (4 * count++);
    }
    const unsigned base = Bit(word, 21) ? rn : kTemp;
    return {
        count, Bit(word, 20), {(rn | (base << 8)) | (std::uint64_t{offset} << 32), registers, u ? size : 0U - size}};
}

std::uint32_t ShapeIndex(const Element* elements, unsigned count) noexcept {
    // subtree[k]: shapes that start with a given prefix of k ordinary elements, itself included.
    constexpr std::uint32_t kOrdinary = 3;
    std::array<std::uint32_t, FA_BATCH_MAX + 1> subtree{};
    subtree[FA_BATCH_MAX] = 1;
    for (unsigned k = FA_BATCH_MAX; k-- > 0;)
        subtree[k] = 1 + kOrdinary * subtree[k + 1] + 1;  // the last one ends in a branch
    std::uint32_t index = 0;                              // of the empty shape
    for (unsigned k = 0; k < count; ++k)
        index += 1 + static_cast<std::uint32_t>(elements[k].type) * subtree[k + 1];
    return index;
}

}  // namespace fastarm
