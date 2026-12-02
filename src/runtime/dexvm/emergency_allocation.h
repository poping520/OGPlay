#pragma once

#include "ogplay/runtime/dexvm/object_model.h"

namespace ogplay::runtime::dexvm {

// A scope always restores the context it entered, even across execution-lock
// handoff or an exception. Nested OOME construction shares the outer quota.
class EmergencyAllocationScope final {
public:
    EmergencyAllocationScope(EmergencyAllocationBudget& budget, std::uint64_t context_token) : budget_(budget) {
        budget_.context_token = context_token;
        if (budget_.depth++ == 0) budget_.remaining = 64U * 1024U;
    }

    ~EmergencyAllocationScope() { --budget_.depth; }

    EmergencyAllocationScope(const EmergencyAllocationScope&) = delete;
    EmergencyAllocationScope& operator=(const EmergencyAllocationScope&) = delete;

private:
    EmergencyAllocationBudget& budget_;
};

}  // namespace ogplay::runtime::dexvm
