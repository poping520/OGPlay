#pragma once

#include "context.h"
#include "fastarm/cpu.h"

namespace fastarm {

enum class StepStatus : std::uint8_t { Ok, Supervisor, Breakpoint, MemoryFault, Unsupported };

struct StepResult {
    StepStatus status = StepStatus::Ok;
    bool wrote_pc = false;  // next_pc comes from the instruction, even if it happens to be the next one
    std::uint32_t next_pc = 0;
    std::uint32_t fault_address = 0;
    AccessType fault_access = AccessType::Read;
    std::uint32_t svc_immediate = 0;
};

// ARM condition test; nzcv uses CPSR bit positions.
[[nodiscard]] bool ConditionPassed(std::uint32_t condition, std::uint32_t nzcv) noexcept;

// Straightforward A32 semantics for one instruction at `pc`. On any status but Ok/Supervisor no register changes.
[[nodiscard]] StepResult ReferenceStep(Context& context, Host* host, std::uint32_t pc, std::uint32_t insn);

}  // namespace fastarm
