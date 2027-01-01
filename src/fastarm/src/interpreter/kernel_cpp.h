#pragma once

#include "decode.h"
#include "direct_memory.h"
#include "fastarm/address_space.h"
#include "kernels.h"

#if defined(_M_X64) || defined(__x86_64__)
#include "kernel_x64.h"
#endif

#include <bit>
#include <cstddef>
#include <cstdlib>

// Private to the C++ kernels.
namespace fastarm::cpp_kernel {

// MSVC has no may_alias. Direct page accesses still go through the same
// naturally aligned, lock-free atomic_ref loads and stores as the reference core.
#if defined(_MSC_VER) && !defined(__clang__)
using GuestWord = std::uint32_t;
using GuestHalf = std::uint16_t;
using GuestSignedHalf = std::int16_t;
#else
using GuestWord [[gnu::may_alias]] = std::uint32_t;
using GuestHalf [[gnu::may_alias]] = std::uint16_t;
using GuestSignedHalf [[gnu::may_alias]] = std::int16_t;
#endif
using GuestByte = std::uint8_t;
using GuestSignedByte = std::int8_t;

#define FASTARM_CONDITIONS(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13)

inline constexpr unsigned kPortableOps = 0
#define FASTARM_OP(name, arity) +1
#include "micro_ops.def"
#undef FASTARM_OP
    ;

// The C++ tables omit the specialised and compact ops. Keep the original BCC numbers.
inline constexpr unsigned kCppOps = 0
#define FASTARM_CPP_OP(name) +1
#include "cpp_ops.def"
#undef FASTARM_CPP_OP
    ;

inline constexpr unsigned kFirstCppOp = static_cast<unsigned>(OpId::Count) - kCppOps;
static_assert(kPortableOps + 14 + kCppOps <= 256);

constexpr unsigned DispatchId(OpId id) noexcept {
    const auto index = static_cast<unsigned>(id);
    return index < kFirstCppOp ? index : kPortableOps + 14 + (index - kFirstCppOp);
}

// Word layout: id, a, b, c, imm32. Conditional branches get one id per condition after the portable ops.
inline std::uint64_t Encode(const MicroOp& op) noexcept {
    std::uint64_t id = DispatchId(op.id);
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

inline std::uint32_t ReverseBits(std::uint32_t x) {
#if defined(__clang__)
    return __builtin_bitreverse32(x);
#else
    x = ((x & 0x55555555U) << 1) | ((x >> 1) & 0x55555555U);
    x = ((x & 0x33333333U) << 2) | ((x >> 2) & 0x33333333U);
    x = ((x & 0x0F0F0F0FU) << 4) | ((x >> 4) & 0x0F0F0F0FU);
    return ReverseBytes(x);
#endif
}

#if defined(_MSC_VER)
__forceinline
#else
[[gnu::always_inline]] inline
#endif
    bool Condition(unsigned condition, std::uint32_t n, std::uint32_t z, std::uint32_t c, std::uint32_t v) noexcept {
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
