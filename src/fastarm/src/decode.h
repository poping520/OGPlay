#pragma once

#include <cstdint>

// Decoding of A32, T16 and T32 into one form. Semantics live in reference.cpp.
//
// Inside the library a code address ("pc") carries the instruction set in bit 0: set for Thumb, as in BX. Nothing behind
// the decoder asks for the instruction set again; a trace may even contain both.
namespace fastarm {

inline std::uint32_t ReverseBytes(std::uint32_t x) {
    return (x << 24) | ((x << 8) & 0x00FF0000U) | ((x >> 8) & 0x0000FF00U) | (x >> 24);
}

constexpr std::uint32_t Bits(std::uint32_t value, unsigned high, unsigned low) {
    return (value >> low) & ((std::uint64_t{1} << (high - low + 1)) - 1);
}

constexpr bool Bit(std::uint32_t value, unsigned bit) {
    return ((value >> bit) & 1) != 0;
}

enum class Class : std::uint8_t {
    Unknown,  // Classify has not been asked
    Slow,     // reference interpreter
    Helper,   // reference semantics without leaving the kernel: register and status effects only
    Nop,
    DataProcessing,
    MoveWide,
    Multiply,
    MultiplyLong,
    Extend,
    HalfMultiply,  // SMULxy, SMLAxy, SMULWy, SMLAWy
    HighMultiply,  // SMMUL
    Unary,         // CLZ, REV, REV16, REVSH, RBIT
    Saturate,      // SSAT, USAT
    Pack,          // PKHBT, PKHTB
    ExtractField,
    InsertField,
    Single,       // LDR/STR/LDRB/STRB
    SingleExtra,  // halfword and signed transfers
    Dual,
    Multiple,
    Branch,          // B, BL, BLX <label>
    BranchRegister,  // BX, BLX
    CompareBranch,   // CBZ; CBNZ with bit 20. rn in 19:16
    TableBranch,     // TBB; TBH with bit 20. rn in 19:16, rm in 3:0
    Exclusive,       // A32 fields, explicit second register in 11:8, byte offset in imm
    Barrier,         // DSB, DMB, ISB or CLREX
    ThreadPointer,
    NeonData,       // Advanced SIMD, top nibble replaced with the condition
    NeonDuplicate,  // VDUP from a core register
    NeonMemory,
    // VFP. `word` is the A32 encoding, which T32 shares.
    VfpData,      // VFP registers only
    VfpCompare,   // VCMP, VCMPE
    VfpMove,      // VMOV between a core register and 32 bits of the file
    VfpMovePair,  // VMOV between two core registers and 64 bits of the file
    VfpFlags,     // VMRS APSR_nzcv, FPSCR
    VfpControl,   // other VMRS, VMSR
    VfpSingle,    // VLDR, VSTR
    VfpMultiple,  // VLDM, VSTM, VPUSH, VPOP
};

constexpr bool IsVfp(Class cls) {
    return cls >= Class::VfpData;
}

// An instruction of any set. `word` is the A32 instruction with the same effect, including the condition from an IT
// block. What A32 cannot express is in the other fields, and where they apply they win over the fields of `word`:
// - immediate operands, offsets and branch targets are in `imm`; for an immediate operand, word[11:8] only tells
//   whether a logical instruction takes the carry from imm[31];
// - LDRD and STRD have their second register in word[11:8];
// - halfword and signed transfers with a register offset have its left shift in word[11:8];
// - CompareBranch and TableBranch have no A32 equivalent.
struct Decoded {
    std::uint32_t pc = 0;    // of the instruction
    std::uint32_t next = 0;  // of the one behind it, which is what a call puts into lr
    std::uint32_t word = 0;
    std::uint32_t imm = 0;
    std::uint32_t pc_operand = 0;  // value of r15 as an operand
    Class cls{};                   // decided by Decode only where `word` does not tell
    std::uint8_t it = 0;           // ITSTATE for the instruction behind it
    bool inverted = false;         // ORR takes the complement of operand 2: ORN

    [[nodiscard]] bool Thumb() const { return (pc & 1) != 0; }
};

// `raw` as returned by AddressSpace::Fetch. `it` is the ITSTATE of the instruction, zero outside IT blocks.
[[nodiscard]] Decoded Decode(std::uint32_t pc, std::uint32_t raw, std::uint32_t it = 0);

// How to translate an instruction.
[[nodiscard]] Class Classify(const Decoded& instruction);

// ITSTATE is scattered over CPSR[15:10] and CPSR[26:25].
inline constexpr std::uint32_t kItMask = 0x0600FC00;

constexpr std::uint32_t ItOf(std::uint32_t cpsr) {
    return (cpsr >> 8 & 0xFC) | (cpsr >> 25 & 3);
}

constexpr std::uint32_t WithIt(std::uint32_t cpsr, std::uint32_t it) {
    return (cpsr & ~kItMask) | (it & 0xFC) << 8 | (it & 3) << 25;
}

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

// Registers of an unconditional instruction whose only effects are register results: it cannot fault, leave the trace
// or touch the flags. `pure` is false for everything else.
struct RegisterUse {
    bool pure = false;
    std::uint16_t reads = 0;
    std::uint16_t writes = 0;
};

[[nodiscard]] RegisterUse UseOf(std::uint32_t word, Class cls);

// Registers r0-r14 that an instruction may change, whether or not its condition passes.
[[nodiscard]] std::uint16_t MayWrite(std::uint32_t word, Class cls);

// Reads and writes of a data processing instruction, flag setting or not.
[[nodiscard]] RegisterUse DataUse(std::uint32_t word);

}  // namespace fastarm
