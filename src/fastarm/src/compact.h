#pragma once

#include "kernels.h"

#include <cstdint>
#include <span>

// Compact traces: how ops are put together to handlers, see kernel_compact.inc.
namespace fastarm {

struct CompactOp {
    MicroOp op;
    std::uint32_t slot;   // where the trace has it
    bool joins;           // may share a handler with the op before it
    std::uint32_t shape;  // result: index in compact_shapes.def of the handler that starts here
};

// Splits a sequence of ops into the fewest shapes. Ops in the middle of a handler get the one that is best from there on:
// the slow path and SKIP can go on at any op.
void ChooseShapes(std::span<CompactOp> ops);

// For ops that ALU can do: their data for it, which has a shift amount where their own handlers expect it. Else zero.
[[nodiscard]] std::uint32_t AluParameters(const MicroOp& op) noexcept;

// The condition that an op tests, 16 if none.
[[nodiscard]] unsigned ConditionOf(const MicroOp& op) noexcept;

// The NZCV values that pass a condition, as a set.
[[nodiscard]] std::uint32_t ConditionMask(unsigned condition) noexcept;

}  // namespace fastarm
