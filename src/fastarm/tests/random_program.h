#pragma once

#include <array>
#include <cstdint>
#include <vector>

// Random programs for differential testing. Registers: r0-r8 free, r9-r11 and sp pointers into the data
// area, r12 loop counter, lr used by calls.
namespace fastarm::test {

inline constexpr std::uint32_t kCodeBase = 0x00010000;
inline constexpr std::uint32_t kDataBase = 0x20000000;
inline constexpr std::uint32_t kDataSize = 0x8000;

class Random {
public:
    explicit Random(std::uint64_t seed) : state_(seed * 0x9E3779B97F4A7C15ULL + 1) {}

    std::uint32_t Next() {
        state_ ^= state_ << 13;
        state_ ^= state_ >> 7;
        state_ ^= state_ << 17;
        return static_cast<std::uint32_t>(state_ >> 16);
    }

    std::uint32_t Below(std::uint32_t limit) { return Next() % limit; }

private:
    std::uint64_t state_;
};

inline std::uint32_t InterestingValue(Random& random) {
    constexpr std::uint32_t kValues[] = {0, 1, 2, 31, 32, 33, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF, 0xFF};
    return random.Below(2) == 0 ? kValues[random.Below(11)] : random.Next();
}

// A program as the tests load it.
struct Program {
    std::vector<std::uint16_t> code;
    std::array<std::uint32_t, 16> registers{};
    std::uint32_t cpsr = 0x10;
    std::array<std::uint32_t, 64> vfp{};
    std::uint32_t fpscr = 0;
};

// Bit patterns around the borders of the formats, and ordinary numbers of similar size, which cancel and round.
inline std::uint32_t InterestingSingle(Random& random) {
    constexpr std::uint32_t kValues[] = {0,          1,          0x007FFFFF, 0x00800000, 0x00800001, 0x3F800000,
                                         0x3F800001, 0x3F7FFFFF, 0x7F7FFFFF, 0x7F800000, 0x7FC00000, 0x7FC12345,
                                         0x7F800001, 0x7FA00000, 0x4F000000, 0x4EFFFFFF, 0x4F800000, 0x34000000,
                                         0x3F000000, 0x477FE000, 0x477FF000, 0x33800000, 0x38800000, 0x387FC000};
    const std::uint32_t sign = random.Below(2) << 31;
    switch (random.Below(4)) {
    case 0: return sign | kValues[random.Below(24)];
    case 1: return random.Next();
    case 2: return sign | (random.Next() & 0x00FFFFFF);  // small and denormal
    default: return sign | (0x3C000000 + (random.Next() & 0x07FFFFFF));
    }
}

inline std::uint64_t InterestingDouble(Random& random) {
    constexpr std::uint64_t kValues[] = {
        0,
        1,
        0x000FFFFFFFFFFFFF,
        0x0010000000000000,
        0x3FF0000000000000,
        0x3FF0000000000001,
        0x7FEFFFFFFFFFFFFF,
        0x7FF0000000000000,
        0x7FF8000000000000,
        0x7FF8000012345678,
        0x7FF0000000000001,
        0x41DFFFFFFFC00000,  // 2^31 - 1
        0x41E0000000000000,
        0x41DFFFFFFFE00000,  // 2^31 - 0.5
        0x41EFFFFFFFE00000,
        0x41F0000000000000,
        0x3810000000000000,  // smallest normal single
        0x380FFFFFE0000000,
        0x36A0000000000000,  // smallest single
        0x3690000000000000,
        0x47EFFFFFE0000000,  // greatest single
        0x47EFFFFFF0000000,
        0x3FE0000000000000,
        0x3FF8000000000000,
    };
    const std::uint64_t sign = std::uint64_t{random.Below(2)} << 63;
    const std::uint64_t bits = std::uint64_t{random.Next()} << 32 | random.Next();
    switch (random.Below(4)) {
    case 0: return sign | kValues[random.Below(24)];
    case 1: return bits;
    case 2: return sign | ((0x3800000000000000 + (bits & 0x01FFFFFFFFFFFFFF)));  // around the range of singles
    default: return sign | (0x3F80000000000000 + (bits & 0x00FFFFFFFFFFFFFF));
    }
}

inline std::array<std::uint32_t, 64> RandomVfpRegisters(Random& random) {
    std::array<std::uint32_t, 64> registers{};
    for (unsigned i = 0; i < 64; i += 2) {
        if (random.Below(2) == 0) {
            registers[i] = InterestingSingle(random);
            registers[i + 1] = InterestingSingle(random);
        } else {
            const std::uint64_t value = InterestingDouble(random);
            registers[i] = static_cast<std::uint32_t>(value);
            registers[i + 1] = static_cast<std::uint32_t>(value >> 32);
        }
    }
    return registers;
}

// An unconditional VFP instruction; the encoding is the same for A32 and T32. Registers are taken from a few neighbours
// so that results get used, in either precision.
// `vectors`: short vectors may be enabled. Half-precision conversions are left out then: they stay scalar, but Dynarmic
// repeats them.
inline std::uint32_t RandomVfp(Random& random, std::uint32_t pointer, bool vectors) {
    constexpr std::uint32_t kBase = 0xEE000A00;
    const std::uint32_t wide = random.Below(3) == 0 ? 1U << 8 : 0;
    const auto field = [&random](unsigned low, unsigned extra, bool is_wide) {
        std::uint32_t number = random.Below(3) == 0 ? random.Below(32) : random.Below(is_wide ? 5 : 10);
        if (is_wide && random.Below(8) == 0) number |= 16;
        return is_wide ? (number & 15) << low | (number >> 4) << extra : (number >> 1) << low | (number & 1) << extra;
    };
    const bool is_wide = wide != 0;
    const std::uint32_t d = field(12, 22, is_wide);
    const std::uint32_t n = field(16, 7, is_wide);
    const std::uint32_t m = field(0, 5, is_wide);
    const std::uint32_t core = random.Below(9);
    const std::uint32_t kind = random.Below(32);
    if (kind < 12) {
        constexpr std::uint32_t kOps[] = {0x00300000, 0x00300040, 0x00200000, 0x00000000, 0x00000040, 0x00200040,
                                          0x00100000, 0x00100040, 0x00800000, 0x00300000, 0x00200000, 0x00000000};
        return kBase | wide | kOps[kind] | d | n | m;
    }
    switch (kind) {
    case 12: return kBase | wide | 0x00B00040 | random.Below(2) << 7 | random.Below(2) << 16 | d | m;
    case 13: return kBase | wide | 0x00B00000 | random.Below(16) << 16 | random.Below(16) | d;
    case 14: {  // between the precisions
        return kBase | wide | 0x00B700C0 | field(12, 22, !is_wide) | m;
    }
    case 15:
        if (vectors) return 0xEEF1FA10;
        return kBase | 0x00B20040 | random.Below(2) << 16 | random.Below(2) << 7 | field(12, 22, false) |
               field(0, 5, false);
    case 16: return kBase | wide | 0x00B80040 | random.Below(2) << 7 | d | field(0, 5, false);
    case 17: return kBase | wide | 0x00BC0040 | random.Below(2) << 16 | random.Below(2) << 7 | field(12, 22, false) | m;
    case 18: {
        const std::uint32_t word_sized = random.Below(2);
        const std::uint32_t imm = random.Below(word_sized != 0 ? 32 : 17);
        return kBase | wide | 0x00BA0040 | random.Below(2) << 18 | random.Below(2) << 16 | word_sized << 7 | d |
               imm >> 1 | (imm & 1) << 5;
    }
    case 19: return kBase | wide | 0x00B40040 | random.Below(2) << 7 | (random.Below(3) == 0 ? d | 1U << 16 : d | m);
    case 20: return 0xEEF1FA10;  // vmrs APSR_nzcv, fpscr
    case 21:
        switch (random.Below(5)) {
        case 0: return 0xEE000A10 | random.Below(2) << 20 | field(16, 7, false) | core << 12;
        case 1: return 0xEE000B10 | random.Below(2) << 20 | random.Below(2) << 21 | field(16, 7, true) | core << 12;
        case 2: return 0xEC400B10 | random.Below(2) << 20 | field(0, 5, true) | core << 12 | (core + 1) % 9 << 16;
        case 3: {
            const std::uint32_t pair = random.Below(31);
            return 0xEC400A10 | random.Below(2) << 20 | pair >> 1 | (pair & 1) << 5 | core << 12 | (core + 1) % 9 << 16;
        }
        default: return 0xEEF10A10 | core << 12;  // vmrs
        }
    default: break;
    }
    const std::uint32_t load = random.Below(2) << 20;
    if (kind < 30) {
        const std::uint32_t literal = random.Below(16) == 0 ? 15 : pointer;
        return 0xED000A00 | wide | (literal == 15 ? 1U << 20 | 1U << 23 : load | random.Below(2) << 23) |
               literal << 16 | d | random.Below(random.Below(8) == 0 ? 256 : 12);
    }
    const std::uint32_t first = random.Below(is_wide ? 20 : 24);
    const std::uint32_t count = 1 + random.Below(8);
    constexpr std::uint32_t kModes[] = {1U << 23, 1U << 23 | 1U << 21, 1U << 24 | 1U << 21};
    const std::uint32_t registers =
        is_wide ? (first & 15) << 12 | (first >> 4) << 22 : (first >> 1) << 12 | (first & 1) << 22;
    const std::uint32_t words = is_wide ? count * 2 + (random.Below(8) == 0 ? 1 : 0) : count;
    return 0xEC000A00 | wide | kModes[random.Below(3)] | load | pointer << 16 | registers | words;
}

// Value of FPSCR without flags: any rounding mode, flushing and NaN handling.
inline std::uint32_t RandomFpscr(Random& random, bool vectors) {
    std::uint32_t value = random.Below(2) == 0 ? 0 : random.Below(32) << 22;
    if (vectors && random.Below(2) == 0) value |= (1 + random.Below(3)) << 16;
    return value;
}

class RandomProgram {
public:
    explicit RandomProgram(std::uint64_t seed, bool vfp = false)
        : random_(seed), vfp_(vfp), vectors_(vfp && seed % 16 == 0) {
        const std::uint32_t body = 8 + random_.Below(60);
        Emit(0xE3A0C000 | (1 + random_.Below(5)));  // mov r12, #n
        const std::size_t loop = words_.size();
        std::vector<std::size_t> calls;
        for (std::uint32_t i = 0; i < body; ++i) {
            if (random_.Below(16) == 0) {
                calls.push_back(words_.size());
                Emit(0);
            } else {
                Instruction(body - i);
            }
        }
        Emit(0xE25CC001);  // subs r12, r12, #1
        Emit(0x1A000000 | BranchOffset(words_.size(), loop));
        Emit(0xEF000000);  // svc #0
        while (pad_ > 0) {
            Emit(0xEF000000);
            --pad_;
        }
        const std::size_t leaf = words_.size();
        for (std::uint32_t i = random_.Below(4); i > 0; --i)
            DataProcessing();
        Emit(0xE12FFF1E);  // bx lr
        const std::size_t framed = words_.size();
        Emit(0xE92D4030);  // push {r4, r5, lr}
        for (std::uint32_t i = random_.Below(4); i > 0; --i)
            DataProcessing();
        Emit(0xEB000000 | BranchOffset(words_.size(), leaf));
        Emit(0xE8BD8030);  // pop {r4, r5, pc}
        for (const std::size_t call : calls) {
            const std::uint32_t condition = random_.Below(4) == 0 ? random_.Below(14) : 14;
            words_[call] = (condition << 28) | 0x0B000000 | BranchOffset(call, random_.Below(2) == 0 ? leaf : framed);
        }
        for (std::size_t i = 0; i < registers.size(); ++i)
            registers[i] = InterestingValue(random_);
        for (unsigned i : {9U, 10U, 11U, 13U})
            registers[i] = kDataBase + 0x1000 * (1 + random_.Below(6)) + 4 * Small();
        registers[15] = kCodeBase;
        flags = random_.Next() & 0xF80F0000;
    }

    [[nodiscard]] const std::vector<std::uint32_t>& Words() const { return words_; }

    std::array<std::uint32_t, 16> registers{};
    std::uint32_t flags = 0;

private:
    static std::uint32_t BranchOffset(std::size_t from, std::size_t to) {
        return static_cast<std::uint32_t>(static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from) - 2) &
               0xFFFFFF;
    }

    void Emit(std::uint32_t word) { words_.push_back(word); }

    std::uint32_t Small() { return random_.Below(8); }

    std::uint32_t Free() { return random_.Below(9); }

    std::uint32_t Any() { return random_.Below(10) == 0 ? 9 + random_.Below(6) : Free(); }

    std::uint32_t Pointer() { return random_.Below(4) == 3 ? 13 : 9 + random_.Below(3); }

    std::uint32_t Condition() { return (random_.Below(4) == 0 ? random_.Below(14) : 14U) << 28; }

    void DataProcessing() {
        const std::uint32_t opcode = random_.Below(16);
        const bool compare = opcode >= 8 && opcode <= 11;
        const std::uint32_t s = compare || random_.Below(2) == 0 ? 1U << 20 : 0;
        const std::uint32_t rd = compare ? 0 : Free();
        const std::uint32_t rn = opcode == 13 || opcode == 15 ? 0 : Any();
        std::uint32_t word = Condition() | (opcode << 21) | s | (rn << 16) | (rd << 12);
        switch (random_.Below(4)) {
        case 0: word |= (1U << 25) | (random_.Next() & 0xFFF); break;
        case 1: word |= Any(); break;
        case 2: word |= (random_.Below(32) << 7) | (random_.Below(4) << 5) | Any(); break;
        default: word |= (Free() << 8) | (random_.Below(4) << 5) | (1U << 4) | Any(); break;
        }
        Emit(word);
    }

    void Multiply() {
        const std::uint32_t lo = random_.Below(4);
        const std::uint32_t hi = 4 + random_.Below(4);
        const std::uint32_t operands = (Free() << 8) | 0x90 | Free();
        switch (random_.Below(6)) {
        case 0: Emit(Condition() | (random_.Below(2) << 20) | (hi << 16) | operands); break;
        case 1: Emit(Condition() | 0x00200000 | (random_.Below(2) << 20) | (hi << 16) | (lo << 12) | operands); break;
        case 2: Emit(Condition() | 0x00600000 | (hi << 16) | (lo << 12) | operands); break;
        default:
            Emit(Condition() | 0x00800000 | (random_.Below(4) << 21) | (random_.Below(4) == 0 ? 1U << 20 : 0) |
                 (hi << 16) | (lo << 12) | operands);
            break;
        }
    }

    void Media() {
        const std::uint32_t rd = Free() << 12;
        const std::uint32_t rm = Free();
        switch (random_.Below(8)) {
        case 0: Emit(Condition() | 0x03000000 | (random_.Below(16) << 16) | rd | random_.Below(4096)); break;
        case 1:
            Emit(0xE3000000 | (random_.Below(16) << 16) | rd | random_.Below(4096));
            Emit(0xE3400000 | (random_.Below(16) << 16) | rd | random_.Below(4096));
            break;
        case 2: Emit(Condition() | 0x03400000 | (random_.Below(16) << 16) | rd | random_.Below(4096)); break;
        case 3: {
            constexpr std::uint32_t kExtend[] = {0x06A00070, 0x06B00070, 0x06E00070, 0x06F00070};
            const std::uint32_t rn = random_.Below(2) == 0 ? 15 : Free();
            Emit(Condition() | kExtend[random_.Below(4)] | (rn << 16) | rd | (random_.Below(4) << 10) | rm);
            break;
        }
        case 4: {
            const std::uint32_t lsb = random_.Below(32);
            const std::uint32_t width = random_.Below(32 - lsb);
            Emit(Condition() | (random_.Below(2) == 0 ? 0x07A00050U : 0x07E00050U) | (width << 16) | rd | (lsb << 7) |
                 rm);
            break;
        }
        case 5: {
            const std::uint32_t lsb = random_.Below(32);
            const std::uint32_t msb = lsb + random_.Below(32 - lsb);
            Emit(Condition() | 0x07C00010 | (msb << 16) | rd | (lsb << 7) | (random_.Below(3) == 0 ? 15 : rm));
            break;
        }
        case 6: Emit(Condition() | 0x016F0F10 | rd | rm); break;
        default: Emit(Condition() | 0x06BF0F30 | rd | rm); break;
        }
    }

    // DSP multiplies, saturation, parallel arithmetic, packing, GE selection and status register transfers.
    void Dsp() {
        const std::uint32_t low = random_.Below(4);
        const std::uint32_t high = 4 + random_.Below(4);
        const std::uint32_t n = Free();
        const std::uint32_t m = Free();
        const std::uint32_t media = (high << 16) | (m << 8) | 0x10 | n;
        const std::uint32_t accumulator = (random_.Below(2) == 0 ? 15 : low) << 12;
        const std::uint32_t variant = random_.Below(4) << 5;
        const std::uint32_t common = (n << 16) | (low << 12) | m;
        switch (random_.Below(14)) {
        case 0: {  // SMLAxy, SMLAWy, SMULWy, SMLALxy, SMULxy; those without accumulation need a zero field
            const std::uint32_t op = random_.Below(4);
            const bool accumulates = op != 3 && (op != 1 || (variant & 0x20) == 0);
            Emit(Condition() | 0x01000080 | (op << 21) | variant | (high << 16) | (accumulates ? low << 12 : 0) |
                 (m << 8) | n);
            break;
        }
        case 1: Emit(Condition() | 0x01000050 | (random_.Below(4) << 21) | common); break;
        case 2: Emit(Condition() | 0x00400090 | (high << 16) | (low << 12) | (m << 8) | n); break;  // UMAAL
        case 3: Emit(Condition() | 0x07000000 | media | accumulator | variant); break;              // SMLAD, SMLSD
        case 4: Emit(Condition() | 0x07400000 | media | (low << 12) | variant); break;              // SMLALD, SMLSLD
        case 5: Emit(Condition() | 0x07500000 | media | accumulator | (variant & 0x20)); break;     // SMMLA, SMMUL
        case 6: Emit(Condition() | 0x075000C0 | media | (low << 12) | (variant & 0x20)); break;     // SMMLS
        case 7: Emit(Condition() | 0x07800000 | media | accumulator); break;                        // USADA8, USAD8
        case 8:
        case 9: {
            constexpr std::uint32_t kKinds[] = {1, 2, 3, 5, 6, 7};
            constexpr std::uint32_t kShapes[] = {0, 1, 2, 3, 4, 7};
            Emit(Condition() | 0x06000F10 | (kKinds[random_.Below(6)] << 20) | (kShapes[random_.Below(6)] << 5) |
                 common);
            if (random_.Below(2) == 0) Emit(Condition() | 0x06800FB0 | common);  // SEL
            break;
        }
        case 10: Emit(Condition() | 0x06800010 | (random_.Below(2) << 6) | (random_.Below(32) << 7) | common); break;
        case 11:
            if (random_.Below(2) == 0) {  // SSAT, USAT
                Emit(Condition() | 0x06A00010 | (random_.Below(2) << 22) | (random_.Below(32) << 16) | (low << 12) |
                     (random_.Below(32) << 7) | (random_.Below(2) << 6) | m);
            } else {
                Emit(Condition() | 0x06A00F30 | (random_.Below(2) << 22) | (random_.Below(16) << 16) | (low << 12) | m);
            }
            break;
        case 12: {
            constexpr std::uint32_t kUnary[] = {0x06BF0FB0, 0x06FF0FB0, 0x06FF0F30};
            if (random_.Below(2) == 0) {
                Emit(Condition() | kUnary[random_.Below(3)] | (low << 12) | m);
            } else {  // SXTAB16, UXTAB16, SXTB16, UXTB16
                Emit(Condition() | 0x06800070 | (random_.Below(2) << 22) | ((random_.Below(2) == 0 ? 15 : n) << 16) |
                     (low << 12) | (random_.Below(4) << 10) | m);
            }
            break;
        }
        default:
            switch (random_.Below(3)) {
            case 0: Emit(Condition() | 0x010F0000 | (low << 12)); break;                         // MRS
            case 1: Emit(Condition() | 0x0120F000 | ((1 + random_.Below(3)) << 18) | m); break;  // MSR register
            default:
                Emit(Condition() | 0x0320F000 | ((1 + random_.Below(3)) << 18) | (random_.Below(16) << 8) |
                     random_.Below(256));
                break;
            }
            break;
        }
    }

    void Memory() {
        const std::uint32_t rt = Free();
        const std::uint32_t up = random_.Below(2) << 23;
        const std::uint32_t load = random_.Below(2) << 20;
        const bool unaligned = random_.Below(12) == 0;
        const std::uint32_t offset = unaligned ? random_.Below(64) : 4 * random_.Below(16);
        // Pre, offset or post indexing.
        constexpr std::uint32_t kModes[] = {1U << 24, 1U << 24, (1U << 24) | (1U << 21), 0};
        const std::uint32_t mode = kModes[random_.Below(4)];
        const std::uint32_t common = up | load | mode | (Pointer() << 16) | (rt << 12);
        switch (random_.Below(7)) {
        case 6: {  // LDRD, STRD with a register offset
            const std::uint32_t index = ((rt & 6) + 2) % 8;
            Emit(0xE2000000 | (Free() << 16) | (index << 12) | 0x1C);
            Emit(Condition() | 0x000000D0 | up | mode | (Pointer() << 16) | ((rt & 6) << 12) | (random_.Below(2) << 5) |
                 index);
            break;
        }
        case 0: Emit(Condition() | 0x04000000 | (random_.Below(2) << 22) | common | offset); break;
        case 1: {
            const std::uint32_t index = (rt + 1) % 9;
            Emit(0xE2000000 | (Free() << 16) | (index << 12) | (unaligned ? 0x1F : 0x1C));  // and index, x, #mask
            const std::uint32_t shift = random_.Below(8) == 0
                                            ? 3U << 5  // RRX
                                            : random_.Below(4) << 7 | (random_.Below(4) == 0 ? 1U << 5 : 0);
            Emit(Condition() | 0x06000000 | (random_.Below(2) << 22) | common | shift | index);
            break;
        }
        case 2:
            Emit(Condition() | 0x00400090 | common | ((offset >> 4) << 8) | (offset & 15) |
                 ((load != 0 ? 1 + random_.Below(3) : 1) << 5));
            break;
        case 3:
            Emit(Condition() | 0x004000D0 | up | mode | (Pointer() << 16) | ((rt & 6) << 12) | ((offset >> 4) << 8) |
                 (offset & 12) | (random_.Below(2) << 5));
            break;
        default: {
            std::uint32_t list = random_.Next() & 0x1FF;
            if (list == 0) list = 1;
            Emit(Condition() | 0x08000000 | (random_.Below(4) << 23) | (random_.Below(2) << 21) | load |
                 (Pointer() << 16) | list);
            break;
        }
        }
    }

    void Vfp() {
        if (random_.Below(24) == 0) {
            const std::uint32_t fpscr = RandomFpscr(random_, vectors_);
            const std::uint32_t rd = Free() << 12;
            Emit(0xE3000000 | rd | (random_.Below(4) == 0 ? random_.Below(256) : 0));  // movw
            Emit(0xE3400000 | rd | (fpscr >> 28) << 16 | (fpscr >> 16 & 0xFFF));       // movt
            Emit(0xEEE10A10 | rd);                                                     // vmsr
            return;
        }
        for (std::uint32_t i = 1 + random_.Below(10); i > 0; --i)
            Emit((RandomVfp(random_, Pointer(), vectors_) & 0x0FFFFFFF) |
                 (random_.Below(16) == 0 ? random_.Below(14) << 28 : 14U << 28));
    }

    void Instruction(std::uint32_t remaining) {
        if (vfp_ && random_.Below(3) == 0) return Vfp();
        switch (random_.Below(13)) {
        case 12: Dsp(); break;
        case 0:
        case 1:
        case 2:
        case 3:
        case 4: DataProcessing(); break;
        case 5: Multiply(); break;
        case 6: Media(); break;
        case 7: {  // short forward branch
            const std::uint32_t distance = random_.Below(remaining < 6 ? remaining : 6);
            if (pad_ < distance) pad_ = distance;
            Emit(Condition() | 0x0A000000 | distance);
            break;
        }
        case 8: {  // pc-relative
            if (random_.Below(2) == 0) {
                Emit(0xE28F0000 | (Free() << 12) | random_.Below(256));
            } else {
                Emit(0xE51F0000 | (Free() << 12) | (4 * random_.Below(4)));
            }
            break;
        }
        default: Memory(); break;
        }
    }

    Random random_;
    bool vfp_;
    bool vectors_;
    std::vector<std::uint32_t> words_;
    std::uint32_t pad_ = 0;
};

// Random Thumb program of 16- and 32-bit instructions with IT blocks, table branches and calls into A32 code and back.
// Same register conventions; low registers become pointers right before the 16-bit transfers that need one.
class RandomThumbProgram {
public:
    explicit RandomThumbProgram(std::uint64_t seed, bool vfp = false)
        : random_(seed ^ 0x5EED0000), vfp_(vfp), vectors_(vfp && seed % 16 == 0) {
        if (random_.Below(2) == 0) Narrow(0xBF00);
        const std::uint32_t body = 8 + random_.Below(60);
        // mov.w r12, #n; enough rounds to get traces promoted for some of the programs.
        Wide(0xF04F0C00 | (random_.Below(3) == 0 ? 20 + random_.Below(60) : 1 + random_.Below(5)));
        const std::size_t loop = code_.size();
        for (std::uint32_t i = 0; i < body; ++i) {
            starts_.push_back(code_.size());
            Item();
        }
        const std::size_t end = code_.size();
        Wide(0xF1BC0C01);  // subs.w r12, r12, #1
        Wide(ConditionalBranch(1, code_.size(), loop));
        Narrow(0xDF00);  // svc #0
        const std::size_t leaf = code_.size();
        for (std::uint32_t i = random_.Below(4); i > 0; --i)
            Plain();
        Narrow(random_.Below(8) == 0 ? 0x46F7 : 0x4770);  // mov pc, lr; bx lr. The former does not get back to A32
        const std::size_t framed = code_.size();
        Narrow(0xB530);  // push {r4, r5, lr}
        for (std::uint32_t i = random_.Below(4); i > 0; --i)
            Plain();
        Wide(LongBranch(0xF000D000, code_.size(), leaf));
        if (random_.Below(2) == 0) {
            Narrow(0xBD30);  // pop {r4, r5, pc}
        } else {
            Wide(0xE8BD4030);  // pop.w {r4, r5, lr}
            Narrow(random_.Below(2) == 0 ? 0x46F7 : 0x4770);
        }
        if (code_.size() % 2 != 0) Narrow(0xBF00);
        const std::size_t arm = code_.size();
        Arm(0xE0910000 | random_.Below(2) << 20);  // add(s) r0, r1, r0
        Arm(0xE12FFF1E);                           // bx lr
        const std::size_t arm_framed = code_.size();
        Arm(0xE92D4008);  // push {r3, lr}
        Arm(0xFA000000 | (static_cast<std::uint32_t>(leaf - code_.size() - 4) >> 1 & 0xFFFFFF) |
            (leaf % 2 != 0 ? 1U << 24 : 0));  // blx leaf
        Arm(0xE8BD8008);                      // pop {r3, pc}
        for (const std::size_t call : calls_) {
            constexpr std::uint32_t kLink = 0xF000D000;
            constexpr std::uint32_t kLinkExchange = 0xF000C000;
            switch (random_.Below(4)) {
            case 0: Patch(call, LongBranch(kLink, call, leaf)); break;
            case 1: Patch(call, LongBranch(kLink, call, framed)); break;
            case 2: Patch(call, LongBranch(kLinkExchange, call & ~std::size_t{1}, arm)); break;
            default: Patch(call, LongBranch(kLinkExchange, call & ~std::size_t{1}, arm_framed)); break;
            }
        }
        starts_.push_back(end);
        for (const Jump& jump : jumps_)
            Resolve(jump);
        for (std::size_t i = 0; i < registers.size(); ++i)
            registers[i] = InterestingValue(random_);
        for (unsigned i : {9U, 10U, 11U, 13U})
            registers[i] = kDataBase + 0x1000 * (1 + random_.Below(6)) + 4 * random_.Below(8);
        // Near the end of the data, where transfers fault sooner or later.
        if (random_.Below(4) == 0)
            registers[9 + random_.Below(3)] = kDataBase + kDataSize - 4 * (1 + random_.Below(24));
        registers[15] = kCodeBase;
        flags = random_.Next() & 0xF80F0000;
    }

    [[nodiscard]] const std::vector<std::uint16_t>& Code() const { return code_; }

    std::array<std::uint32_t, 16> registers{};
    std::uint32_t flags = 0;

private:
    enum class Form : std::uint8_t { Short, Medium, Long, Compare, TableByte, TableHalf };

    struct Jump {
        std::size_t place;
        std::size_t item;    // counted from the items after this one
        std::size_t origin;  // start of the table for table entries
        Form form;
    };

    void Narrow(std::uint32_t half) { code_.push_back(static_cast<std::uint16_t>(half)); }

    void Wide(std::uint32_t word) {
        Narrow(word >> 16);
        Narrow(word & 0xFFFF);
    }

    void Arm(std::uint32_t word) {
        Narrow(word & 0xFFFF);
        Narrow(word >> 16);
    }

    void Patch(std::size_t place, std::uint32_t word) {
        code_[place] = static_cast<std::uint16_t>(word >> 16);
        code_[place + 1] = static_cast<std::uint16_t>(word);
    }

    // In bytes from the pc operand of an instruction.
    static std::uint32_t Offset(std::size_t from, std::size_t to) {
        return static_cast<std::uint32_t>(static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from) - 2) * 2;
    }

    static std::uint32_t LongBranch(std::uint32_t opcode, std::size_t from, std::size_t to) {
        const std::uint32_t offset = Offset(from, to);
        const std::uint32_t s = offset >> 24 & 1;
        const std::uint32_t j1 = (offset >> 23 & 1) ^ s ^ 1;
        const std::uint32_t j2 = (offset >> 22 & 1) ^ s ^ 1;
        return opcode | s << 26 | (offset >> 12 & 0x3FF) << 16 | j1 << 13 | j2 << 11 | (offset >> 1 & 0x7FF);
    }

    static std::uint32_t ConditionalBranch(std::uint32_t condition, std::size_t from, std::size_t to) {
        const std::uint32_t offset = Offset(from, to);
        return 0xF0008000 | (offset >> 20 & 1) << 26 | condition << 22 | (offset >> 12 & 0x3F) << 16 |
               (offset >> 18 & 1) << 13 | (offset >> 19 & 1) << 11 | (offset >> 1 & 0x7FF);
    }

    void AddJump(Form form, std::uint32_t reach, std::size_t origin = 0) {
        jumps_.push_back({code_.size(), starts_.size() + random_.Below(reach), origin, form});
    }

    void Resolve(const Jump& jump) {
        const std::size_t target = starts_[jump.item < starts_.size() ? jump.item : starts_.size() - 1];
        const std::uint32_t offset = Offset(jump.place, target);
        std::uint16_t& half = code_[jump.place];
        switch (jump.form) {
        case Form::Short: half = static_cast<std::uint16_t>(half | (offset >> 1 & 0xFF)); break;
        case Form::Medium: half = static_cast<std::uint16_t>(half | (offset >> 1 & 0x7FF)); break;
        case Form::Long: Patch(jump.place, LongBranch(0xF0009000, jump.place, target)); break;
        case Form::Compare:
            half = offset > 126 ? 0xBF00
                                : static_cast<std::uint16_t>(half | (offset >> 6) << 9 | (offset >> 1 & 0x1F) << 3);
            break;
        case Form::TableByte: {  // two entries per halfword, the second jumps to the same place
            const std::size_t distance = target - jump.origin;
            half = static_cast<std::uint16_t>(distance * 0x101);
            break;
        }
        case Form::TableHalf: half = static_cast<std::uint16_t>(target - jump.origin); break;
        }
    }

    std::uint32_t Low() { return random_.Below(8); }

    std::uint32_t Free() { return random_.Below(9); }

    std::uint32_t Any() { return random_.Below(10) == 0 ? 9 + random_.Below(6) : Free(); }

    // Any register that may be an operand of a 32-bit instruction.
    std::uint32_t AnyButSp() {
        const std::uint32_t r = Any();
        return r == 13 ? 12 : r;
    }

    std::uint32_t Pointer() { return random_.Below(4) == 3 ? 13 : 9 + random_.Below(3); }

    std::uint32_t Scatter12(std::uint32_t value) {
        return (value >> 11 & 1) << 26 | (value >> 8 & 7) << 12 | (value & 0xFF);
    }

    void NarrowAlu() {
        switch (random_.Below(9)) {
        case 0: Narrow(random_.Below(0x1800)); break;          // shift by immediate
        case 1: Narrow(0x1800 | random_.Below(0x800)); break;  // three operands
        case 2:
        case 3: Narrow(0x2000 | random_.Below(0x2000)); break;  // immediate
        case 4:
        case 5: Narrow(0x4000 | random_.Below(0x400)); break;  // two registers
        case 6: {                                              // high registers
            const std::uint32_t rd = Free();
            const std::uint32_t op = random_.Below(3);
            const std::uint32_t rm = op == 1 ? 8 + random_.Below(6) : Any();  // CMP needs one of r8-r14
            Narrow(0x4400 | op << 8 | (rd >> 3) << 7 | rm << 3 | (rd & 7));
            break;
        }
        case 7: Narrow(0xB200 | random_.Below(0x100)); break;  // extensions
        default: {
            constexpr std::uint32_t kReverse[] = {0xBA00, 0xBA40, 0xBAC0};
            Narrow(kReverse[random_.Below(3)] | random_.Below(64));
            break;
        }
        }
    }

    void WideData() {
        constexpr std::uint32_t kOps[] = {0, 1, 2, 3, 4, 8, 10, 11, 13, 14};
        const std::uint32_t op = kOps[random_.Below(10)];
        std::uint32_t rd = Free();
        std::uint32_t rn = AnyButSp();
        std::uint32_t s = random_.Below(2);
        if ((op == 0 || op == 4 || op == 8 || op == 13) && random_.Below(4) == 0) {
            rd = 15;
            s = 1;
        } else if ((op == 2 || op == 3) && random_.Below(2) == 0) {
            rn = 15;
        }
        const std::uint32_t common = op << 21 | s << 20 | rn << 16 | rd << 8;
        if (random_.Below(2) == 0) {
            Wide(0xF0000000 | common | Scatter12(random_.Below(4096)));
        } else {
            const std::uint32_t shift = random_.Below(2) == 0 ? 0 : random_.Below(8) << 12 | random_.Below(16) << 4;
            Wide(0xEA000000 | common | shift | AnyButSp());
        }
    }

    void WideOther() {
        const std::uint32_t rd = Free() << 8;
        const std::uint32_t rn = Free() << 16;
        const std::uint32_t rm = Free();
        const std::uint32_t ra = (random_.Below(2) == 0 ? 15 : Free()) << 12;
        const std::uint32_t low = random_.Below(4);
        const std::uint32_t high = 4 + random_.Below(4);
        switch (random_.Below(16)) {
        case 0: Wide(0xF2000000 | rn | rd | Scatter12(random_.Below(4096))); break;                       // addw
        case 1: Wide(0xF2A00000 | rn | rd | Scatter12(random_.Below(4096))); break;                       // subw
        case 2: Wide(0xF2400000 | random_.Below(16) << 16 | rd | Scatter12(random_.Below(4096))); break;  // movw
        case 3: Wide(0xF2C00000 | random_.Below(16) << 16 | rd | Scatter12(random_.Below(4096))); break;  // movt
        case 4: {                                                                                         // bit fields
            const std::uint32_t lsb = random_.Below(32);
            const std::uint32_t width = random_.Below(32 - lsb);
            const std::uint32_t place = (lsb >> 2) << 12 | (lsb & 3) << 6;
            if (random_.Below(2) == 0) {
                Wide((random_.Below(2) == 0 ? 0xF3400000U : 0xF3C00000U) | rn | rd | place | width);
            } else {
                Wide(0xF3600000 | (random_.Below(3) == 0 ? 15U << 16 : rn) | rd | place | (lsb + width));
            }
            break;
        }
        case 5:  // ssat, usat and the pairs
            Wide((random_.Below(2) == 0 ? 0xF3000000U : 0xF3800000U) | random_.Below(2) << 21 | rn | rd |
                 random_.Below(8) << 12 | random_.Below(4) << 6 | random_.Below(16));
            break;
        case 6:
        case 7: Wide(0xFA00F000 | random_.Below(8) << 20 | rn | rd | rm); break;  // shifts by register
        case 8:
            Wide(0xFA00F080 | random_.Below(6) << 20 | (random_.Below(2) == 0 ? 15U << 16 : rn) | rd |
                 random_.Below(4) << 4 | rm);
            break;
        case 9: {
            constexpr std::uint32_t kShapes[] = {0, 1, 2, 4, 5, 6};
            constexpr std::uint32_t kKinds[] = {0, 1, 2, 4, 5, 6};
            Wide(0xFA80F000 | kShapes[random_.Below(6)] << 20 | rn | rd | kKinds[random_.Below(6)] << 4 | rm);
            if (random_.Below(2) == 0) Wide(0xFAA0F080 | rn | rd | rm);  // sel
            break;
        }
        case 10:
            if (random_.Below(2) == 0) {
                Wide(0xFA80F080 | rn | rd | random_.Below(4) << 4 | rm);  // qadd, qsub, qdadd, qdsub
            } else {
                constexpr std::uint32_t kUnary[] = {0xFA90F080, 0xFA90F090, 0xFA90F0A0, 0xFA90F0B0, 0xFAB0F080};
                Wide(kUnary[random_.Below(5)] | rm << 16 | rd | rm);
            }
            break;
        case 11: {  // mul, mla, mls
            const bool subtract = random_.Below(3) == 0;
            Wide(0xFB000000 | rn | (subtract ? Free() << 12 : ra) | rd | (subtract ? 0x10 : 0) | rm);
            break;
        }
        case 12: {  // smla and relatives
            const std::uint32_t op = 1 + random_.Below(7);
            const std::uint32_t variant = op == 1 ? random_.Below(4) : op == 7 ? 0 : random_.Below(2);
            Wide(0xFB000000 | op << 20 | rn | (op == 6 ? Free() << 12 : ra) | rd | variant << 4 | rm);
            break;
        }
        case 13:
        case 14: {
            constexpr std::uint32_t kLong[] = {0xFB800000, 0xFBA00000, 0xFBC00000, 0xFBE00000, 0xFBE00060, 0xFBC00080,
                                               0xFBC00090, 0xFBC000A0, 0xFBC000B0, 0xFBC000C0, 0xFBC000D0, 0xFBD000C0};
            Wide(kLong[random_.Below(12)] | rn | low << 12 | high << 8 | rm);
            break;
        }
        default:
            if (random_.Below(2) == 0) {
                Wide(0xEAC00000 | rn | rd | random_.Below(8) << 12 | random_.Below(8) << 5 | rm);  // pkh
            } else if (random_.Below(2) == 0) {
                Wide(0xF3EF8000 | rd);            // mrs
                Wide(0xF0200020 | rd << 8 | rd);  // bic rd, rd, #0x20: Dynarmic shows T, which reads as zero
            } else {
                Wide(0xF3808000 | rn | (1 + random_.Below(3)) << 10);  // msr
            }
            break;
        }
    }

    // Register operations only.
    void Plain() {
        const std::uint32_t kind = random_.Below(10);
        if (kind < 5) {
            NarrowAlu();
        } else if (kind < 8) {
            WideData();
        } else {
            WideOther();
        }
    }

    void Memory() {
        const bool unaligned = random_.Below(12) == 0;
        const std::uint32_t offset = unaligned ? random_.Below(64) : 4 * random_.Below(16);
        const std::uint32_t pointer = Pointer();
        const std::uint32_t rt = Free();
        // strb, ldrb, strh, ldrh, str, ldr, ldrsb, ldrsh
        constexpr std::uint32_t kWide[] = {0xF8000000, 0xF8100000, 0xF8200000, 0xF8300000,
                                           0xF8400000, 0xF8500000, 0xF9100000, 0xF9300000};
        const std::uint32_t transfer = kWide[random_.Below(8)] | pointer << 16 | rt << 12;
        switch (random_.Below(9)) {
        case 0: {  // 16-bit, register pointer
            const std::uint32_t base = Low();
            Narrow(0x4600 | pointer << 3 | base);  // mov base, pointer
            if (random_.Below(2) == 0) {
                constexpr std::uint32_t kOps[] = {0x6000, 0x6800, 0x7000, 0x7800, 0x8000, 0x8800};
                Narrow(kOps[random_.Below(6)] | random_.Below(16) << 6 | base << 3 | Low());
            } else {
                const std::uint32_t index = (base + 1) % 8;
                Narrow(0x2000 | index << 8 | (unaligned ? offset : offset & ~3U));
                Narrow(0x5000 | random_.Below(8) << 9 | index << 6 | base << 3 | Low());
            }
            break;
        }
        case 1: Narrow(0x9000 | random_.Below(2) << 11 | Low() << 8 | random_.Below(32)); break;
        case 2: Wide(transfer | 1U << 23 | offset); break;
        case 3: {
            constexpr std::uint32_t kModes[] = {0xC00, 0xD00, 0xF00, 0x900, 0xB00, 0xE00};
            Wide(transfer | kModes[random_.Below(6)] | offset);
            break;
        }
        case 4: {
            const std::uint32_t index = (rt + 1) % 8;
            Narrow(0x2000 | index << 8 | offset);
            if (random_.Below(2) == 0) {  // index and result in the same register
                Narrow(random_.Below(2) << 11 | (1 + random_.Below(3)) << 6 | index << 3 | index);  // lsls, lsrs
                Wide((transfer & ~(15U << 12)) | index << 12 | index);
            } else {
                Wide(transfer | random_.Below(4) << 4 | index);
            }
            break;
        }
        case 5: {  // ldrd, strd
            constexpr std::uint32_t kModes[] = {0x01800000, 0x01000000, 0x01A00000, 0x01200000, 0x00A00000, 0x00200000};
            const std::uint32_t load = random_.Below(2) << 20;
            const std::uint32_t second = (rt + 1 + random_.Below(8)) % 9;
            Wide(0xE8400000 | kModes[random_.Below(6)] | load | pointer << 16 | rt << 12 | second << 8 |
                 random_.Below(16));
            break;
        }
        case 6: {  // push, pop, stm, ldm
            const std::uint32_t list = 1 + random_.Below(255);
            if (random_.Below(2) == 0) {
                Narrow((random_.Below(2) == 0 ? 0xB400U : 0xBC00U) | list);
            } else {
                const std::uint32_t base = Low();
                Narrow(0x4600 | pointer << 3 | base);
                Narrow(0xC000 | random_.Below(2) << 11 | base << 8 | list);
            }
            break;
        }
        default: {
            const std::uint32_t list = random_.Below(0x200) | 3;
            Wide((random_.Below(2) == 0 ? 0xE8800000U : 0xE9000000U) | random_.Below(2) << 21 | random_.Below(2) << 20 |
                 pointer << 16 | list);
            break;
        }
        }
    }

    void ItBlock() {
        const std::uint32_t condition = random_.Below(8) == 0 ? 14 : random_.Below(14);
        const std::uint32_t size = 1 + random_.Below(4);
        std::uint32_t mask = 8U >> (size - 1);
        for (std::uint32_t i = 1; i < size; ++i) {
            const std::uint32_t other = condition == 14 ? 0 : random_.Below(2);
            mask |= ((condition & 1) ^ other) << (4 - i);
        }
        Narrow(0xBF00 | condition << 4 | mask);
        for (std::uint32_t i = 0; i < size; ++i) {
            const std::uint32_t kind = random_.Below(12);
            const std::size_t before = code_.size();
            if (i + 1 == size && kind == 0) {
                AddJump(random_.Below(2) == 0 ? Form::Medium : Form::Long, 6);
                if (jumps_.back().form == Form::Medium) {
                    Narrow(0xE000);
                } else {
                    Wide(0);
                }
            } else if (i + 1 == size && kind == 1) {
                calls_.push_back(code_.size());
                Wide(0);
            } else if (vfp_ && kind > 7) {
                Wide(RandomVfp(random_, Pointer(), vectors_));
            } else if (kind < 5) {
                const std::uint32_t rt = Free();
                Wide((random_.Below(2) == 0 ? 0xF8C00000U : 0xF8D00000U) | Pointer() << 16 | rt << 12 |
                     4 * random_.Below(16));
            } else {
                do {  // one instruction exactly
                    code_.resize(before);
                    Plain();
                } while (code_.size() - before != (code_[before] >= 0xE800 ? 2U : 1U));
            }
        }
    }

    void TableBranch() {
        const bool half = random_.Below(2) == 0;
        const std::uint32_t index = Low();
        const std::uint32_t entries = half ? 4 : 8;
        Wide(0xF0000000 | (index + 1) % 8 << 16 | index << 8 | (entries - 1));  // and.w index, x, #mask
        Wide(0xE8DFF000 | (half ? 0x10 : 0) | index);
        const std::size_t origin = code_.size();
        for (std::uint32_t i = 0; i < 4; ++i) {
            AddJump(half ? Form::TableHalf : Form::TableByte, 5, origin);
            Narrow(0);
        }
    }

    void Vfp() {
        if (random_.Below(24) == 0) {
            const std::uint32_t fpscr = RandomFpscr(random_, vectors_);
            const std::uint32_t rd = Free();
            Wide(0xF2400000 | rd << 8 | (random_.Below(4) == 0 ? random_.Below(256) : 0));  // movw, movt, vmsr
            Wide(0xF2C00000 | rd << 8 | (fpscr >> 28) << 16 | (fpscr >> 27 & 1) << 26 | (fpscr >> 24 & 7) << 12 |
                 (fpscr >> 16 & 0xFF));
            Wide(0xEEE10A10 | rd << 12);
            return;
        }
        for (std::uint32_t i = 1 + random_.Below(10); i > 0; --i)
            Wide(RandomVfp(random_, Pointer(), vectors_));
    }

    void Item() {
        if (vfp_ && random_.Below(3) == 0) return Vfp();
        switch (random_.Below(16)) {
        case 0:
        case 1: Memory(); break;
        case 2: Memory(); break;
        case 3:
            AddJump(Form::Short, 5);
            Narrow(0xD000 | random_.Below(14) << 8);
            break;
        case 4:
            AddJump(Form::Compare, 3);
            Narrow(0xB100 | random_.Below(2) << 11 | Low());
            break;
        case 5:
        case 6: ItBlock(); break;
        case 7:
            if (random_.Below(3) == 0) {
                TableBranch();
            } else if (random_.Below(3) == 0) {
                AddJump(Form::Medium, 4);
                Narrow(0xE000);
            } else {
                calls_.push_back(code_.size());
                Wide(0);
            }
            break;
        case 8:  // pc-relative
            switch (random_.Below(4)) {
            case 0: Narrow(0x4800 | Low() << 8 | random_.Below(8)); break;
            case 1: Narrow(0xA000 | random_.Below(0x1000)); break;
            case 2: Wide(0xF85F0000 | random_.Below(2) << 23 | Free() << 12 | 4 * random_.Below(4)); break;
            default: Wide(0xE95F0000 | random_.Below(2) << 23 | 0x2300 | random_.Below(2)); break;  // ldrd r2, r3
            }
            break;
        case 9: {  // what compilers emit around branches
            const std::uint32_t rd = Low();
            Narrow(0x0000 | (16 + random_.Below(16)) << 6 | Low() << 3 | rd);  // lsls rd, rm, #n
            AddJump(Form::Short, 5);
            Narrow(0xD000 | random_.Below(6) << 8);
            break;
        }
        default: Plain(); break;
        }
    }

    Random random_;
    bool vfp_;
    bool vectors_;
    std::vector<std::uint16_t> code_;
    std::vector<std::size_t> starts_;
    std::vector<std::size_t> calls_;
    std::vector<Jump> jumps_;
};

inline Program MakeProgram(std::uint64_t seed, bool thumb, bool vfp = false) {
    Program program;
    if (thumb) {
        const RandomThumbProgram random(seed, vfp);
        program = {random.Code(), random.registers, random.flags | 0x30};
    } else {
        const RandomProgram random(seed, vfp);
        program = {{}, random.registers, random.flags | 0x10};
        for (const std::uint32_t word : random.Words()) {
            program.code.push_back(static_cast<std::uint16_t>(word));
            program.code.push_back(static_cast<std::uint16_t>(word >> 16));
        }
    }
    if (vfp) {
        Random random(seed + 0x1234567);
        program.vfp = RandomVfpRegisters(random);
        program.fpscr = RandomFpscr(random, seed % 16 == 0) | (random.Next() & 0xF000009F);
    }
    return program;
}

}  // namespace fastarm::test
