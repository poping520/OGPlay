#pragma once

#include "direct_memory.h"
#include "fastarm/address_space.h"
#include "kernels.h"

#include <bit>
#include <cstddef>

// Private to the C++ kernels.
namespace fastarm::cpp_kernel {

using GuestWord [[gnu::may_alias]] = std::uint32_t;
using GuestHalf [[gnu::may_alias]] = std::uint16_t;
using GuestSignedHalf [[gnu::may_alias]] = std::int16_t;
using GuestByte = std::uint8_t;
using GuestSignedByte = std::int8_t;

inline constexpr unsigned kPortableOps = 0
#define FASTARM_OP(name, arity) +1
#include "micro_ops.def"
#undef FASTARM_OP
    ;

// Word layout: id, a, b, c, imm32. Conditional branches get one id per condition after the portable ops.
inline std::uint64_t Encode(const MicroOp& op) noexcept {
    std::uint64_t id = static_cast<std::uint64_t>(op.id);
    if (op.id == OpId::BCC) id = std::uint64_t{kPortableOps} + op.a;
    return id | (std::uint64_t{op.a} << 8) | (std::uint64_t{op.b} << 16) | (std::uint64_t{op.c} << 24) |
           (std::uint64_t{op.imm} << 32);
}

inline std::uint32_t PackFlags(std::uint32_t cpsr, std::uint32_t n, std::uint32_t z, std::uint32_t c,
                               std::uint32_t v) noexcept {
    return (cpsr & 0x0FFFFFFF) | (n & (1U << 31)) | (z == 0 ? 1U << 30 : 0) | (c << 29) | ((v >> 31) << 28);
}

inline void UnpackFlags(std::uint32_t cpsr, std::uint32_t& n, std::uint32_t& z, std::uint32_t& c,
                        std::uint32_t& v) noexcept {
    n = cpsr;
    z = ~cpsr & (1U << 30);
    c = (cpsr >> 29) & 1;
    v = cpsr << 3;
}

[[gnu::always_inline]] inline bool Condition(unsigned condition, std::uint32_t n, std::uint32_t z, std::uint32_t c,
                                             std::uint32_t v) noexcept {
    switch (condition) {
    case 0: return z == 0;
    case 1: return z != 0;
    case 2: return c != 0;
    case 3: return c == 0;
    case 4: return (n >> 31) != 0;
    case 5: return (n >> 31) == 0;
    case 6: return (v >> 31) != 0;
    case 7: return (v >> 31) == 0;
    case 8: return c != 0 && z != 0;
    case 9: return c == 0 || z == 0;
    case 10: return ((n ^ v) >> 31) == 0;
    case 11: return ((n ^ v) >> 31) != 0;
    case 12: return z != 0 && ((n ^ v) >> 31) == 0;
    default: return z == 0 || ((n ^ v) >> 31) != 0;
    }
}

}  // namespace fastarm::cpp_kernel
