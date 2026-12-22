#pragma once

#include "context.h"

#include <cstdint>

// VFPv3 instructions. Semantics are computed with integers only, so they need neither the host's floating-point unit
// nor its environment.
namespace fastarm {

enum class VfpOp : std::uint8_t {
    Unsupported,
    Mla,   // d + n * m, rounded twice
    Mls,   // d + -(n * m)
    Nmla,  // -d + -(n * m)
    Nmls,  // -d + n * m
    Mul,
    Nmul,
    Add,
    Sub,
    Div,
    Immediate,
    Move,
    Abs,
    Neg,
    Sqrt,
    Compare,
    CompareZero,
    FromHalf,
    ToHalf,
    ToDouble,
    ToSingle,
    FromInt,
    ToInt,
    FromFixed,
    ToFixed,
};

// Fields of a data processing instruction. Registers are numbers of words in VfpState::regs.
struct VfpFields {
    VfpOp op = VfpOp::Unsupported;
    bool wide = false;       // the operation is on double-precision values
    bool is_signed = false;  // integer or fixed-point operand
    bool option = false;  // Compare: signalling; ToInt: rounds towards zero; FromHalf, ToHalf: upper half of the word
    std::uint8_t d = 0;
    std::uint8_t n = 0;
    std::uint8_t m = 0;
    std::uint8_t width = 32;      // of a fixed-point value
    std::uint8_t fraction = 0;    // bits of it
    std::uint32_t immediate = 0;  // Immediate: the value, or its upper half
};

[[nodiscard]] VfpFields DecodeVfpData(std::uint32_t word) noexcept;

// Word in VfpState::regs of the register made of a four-bit field and a single bit.
constexpr std::uint8_t VfpWord(std::uint32_t field, bool extra, bool wide) {
    return static_cast<std::uint8_t>(wide ? ((extra ? 16 : 0) + field) * 2 : field * 2 + (extra ? 1 : 0));
}

// Word that VMOV between a core register and S<n> or half of D<n> refers to.
constexpr std::uint8_t VfpMoveWord(std::uint32_t word) {
    const std::uint32_t field = word >> 16 & 15;
    const bool extra = (word >> 7 & 1) != 0;
    if ((word >> 8 & 1) == 0) return VfpWord(field, extra, false);
    return static_cast<std::uint8_t>(VfpWord(field, extra, true) + (word >> 21 & 1));
}

// Executes a data processing instruction regardless of its condition. False if it is not supported.
[[nodiscard]] bool ExecuteVfpData(Context& context, std::uint32_t word) noexcept;

// FPSCR.Len: the instructions that have a vector form work on several registers. Only ExecuteVfpData supports that.
inline constexpr std::uint32_t kFpscrLength = 7U << 16;
// Bits that exist: no trapped exceptions.
inline constexpr std::uint32_t kFpscrMask = 0xFFF7009F;
inline constexpr std::uint32_t kFpscrFlags = 0x0800009F;    // cumulative exceptions
inline constexpr std::uint32_t kFpscrRounding = 0x04C00000;  // AHP, RMode
inline constexpr std::uint32_t kFpscrControl = 0x07C00000;   // AHP, DN, FZ, RMode: the same bits of the host's FPCR

}  // namespace fastarm
