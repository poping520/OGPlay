#pragma once

#include <array>
#include <cstdint>
#include <vector>

// Random A32 programs for differential testing. Registers: r0-r8 free, r9-r11 and sp pointers into the data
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

class RandomProgram {
public:
    explicit RandomProgram(std::uint64_t seed) : random_(seed) {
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
            registers[i] = Interesting();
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

    std::uint32_t Interesting() {
        constexpr std::uint32_t kValues[] = {0, 1, 2, 31, 32, 33, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF, 0xFF};
        return random_.Below(2) == 0 ? kValues[random_.Below(11)] : random_.Next();
    }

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
            Emit(Condition() | 0x06000000 | (random_.Below(2) << 22) | common | (random_.Below(4) << 7) |
                 (random_.Below(4) == 0 ? 1U << 5 : 0) | index);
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

    void Instruction(std::uint32_t remaining) {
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
    std::vector<std::uint32_t> words_;
    std::uint32_t pad_ = 0;
};

}  // namespace fastarm::test
