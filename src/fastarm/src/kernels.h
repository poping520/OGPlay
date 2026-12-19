#pragma once

#include "context.h"

#include <array>
#include <cstdint>

namespace fastarm {

enum class OpId : std::uint8_t {
#define FASTARM_OP(name, arity) name,
#define FASTARM_FUSED_OP(name, arity) name,
#include "micro_ops.def"
#undef FASTARM_OP
    Count
};

inline constexpr std::array<std::uint8_t, static_cast<std::size_t>(OpId::Count)> kOpArity = {
#define FASTARM_OP(name, arity) arity,
#define FASTARM_FUSED_OP(name, arity) arity,
#include "micro_ops.def"
#undef FASTARM_OP
};

inline constexpr unsigned kTempRegister = 15;

// An encoded op is one 64-bit word: handler selection in the low half, imm in the high half.
struct MicroOp {
    OpId id;
    std::uint8_t a = 0;
    std::uint8_t b = 0;
    std::uint8_t c = 0;
    std::uint32_t imm = 0;
};

struct Kernel {
    bool fused;  // accepts FASTARM_FUSED_OP
    std::uint64_t (*encode)(const MicroOp& op) noexcept;
    void (*run)(Context* context);
};

[[nodiscard]] const Kernel& GotoKernel() noexcept;
[[nodiscard]] const Kernel& TailCallKernel() noexcept;
#if FASTARM_HAS_ARM64_KERNEL
[[nodiscard]] const Kernel& Arm64Kernel() noexcept;
#endif

}  // namespace fastarm
