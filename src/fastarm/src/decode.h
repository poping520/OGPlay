#pragma once

#include <cstdint>

// A32 decoding shared by the translator parts. Semantics live in reference.cpp.
namespace fastarm {

constexpr std::uint32_t Bits(std::uint32_t value, unsigned high, unsigned low) {
    return (value >> low) & ((std::uint64_t{1} << (high - low + 1)) - 1);
}

constexpr bool Bit(std::uint32_t value, unsigned bit) {
    return ((value >> bit) & 1) != 0;
}

enum class Class : std::uint8_t {
    Slow,    // reference interpreter
    Helper,  // reference semantics without leaving the kernel: register and status effects only
    Nop,
    DataProcessing,
    MoveWide,
    Multiply,
    MultiplyLong,
    Extend,
    HalfMultiply,  // SMULxy, SMLAxy
    HighMultiply,  // SMMUL
    Unary,         // CLZ, REV, REV16, REVSH, RBIT
    ExtractField,
    InsertField,
    Single,       // LDR/STR/LDRB/STRB
    SingleExtra,  // halfword and signed transfers
    Dual,
    Multiple,
    Branch,
    BranchRegister,
};

struct DataFields {
    explicit DataFields(std::uint32_t word)
        : opcode(Bits(word, 24, 21)), s(Bit(word, 20)), rn(Bits(word, 19, 16)), rd(Bits(word, 15, 12)),
          rm(Bits(word, 3, 0)), immediate(Bit(word, 25)), register_shift(!immediate && Bit(word, 4)),
          shift_type(Bits(word, 6, 5)), shift_amount(Bits(word, 11, 7)) {}

    [[nodiscard]] bool Compare() const { return opcode >= 8 && opcode <= 11; }

    [[nodiscard]] bool Logical() const { return (0xF303U >> opcode & 1) != 0; }

    [[nodiscard]] bool UsesRn() const { return opcode != 13 && opcode != 15; }

    [[nodiscard]] bool UsesCarry() const { return opcode >= 5 && opcode <= 7; }

    [[nodiscard]] bool PlainRegister() const {
        return !immediate && !register_shift && shift_type == 0 && shift_amount == 0;
    }

    [[nodiscard]] bool Rrx() const { return !immediate && !register_shift && shift_type == 3 && shift_amount == 0; }

    unsigned opcode;
    bool s;
    unsigned rn;
    unsigned rd;
    unsigned rm;
    bool immediate;
    bool register_shift;
    unsigned shift_type;
    unsigned shift_amount;
};

[[nodiscard]] Class Classify(std::uint32_t word);

// The instruction without its immediate values: equal forms run the same specialised handlers.
[[nodiscard]] std::uint32_t FormOf(std::uint32_t word, Class cls);

// Registers of an unconditional instruction whose only effects are register results: it cannot fault, leave the trace
// or touch the flags. `pure` is false for everything else.
struct RegisterUse {
    bool pure = false;
    std::uint16_t reads = 0;
    std::uint16_t writes = 0;
};

[[nodiscard]] RegisterUse UseOf(std::uint32_t word, Class cls);

// Reads and writes of a data processing instruction, flag setting or not.
[[nodiscard]] RegisterUse DataUse(std::uint32_t word);

}  // namespace fastarm
