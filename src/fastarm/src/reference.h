#pragma once

#include "context.h"
#include "decode.h"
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

// Straightforward semantics of one instruction. Addresses have the format of Decoded::pc. Context::nzcv holds the ITSTATE,
// which must be the one the instruction was decoded with. On any status but Ok/Supervisor no register changes.
[[nodiscard]] StepResult ReferenceStep(Context& context, Host* host, const Decoded& instruction);

}  // namespace fastarm
