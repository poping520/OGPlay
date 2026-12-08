#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "ogplay/cpu/cpu.h"
#include "ogplay/runtime/boundary/boundary_symbol.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/core/boundary_fault.h"

namespace ogplay::base {
class Logger;
class CapabilityLedger;
}  // namespace ogplay::base

namespace ogplay::runtime {

struct BoundaryCallServices final {
    memory::AddressSpace& address_space;
    BoundaryFaultStore& faults;
    void* gpu_owner{};
    void (*record_gpu_call)(void*, std::size_t, const std::array<std::uint32_t, 4>&, bool, std::uint32_t){};

    base::Logger* logger{};
    base::CapabilityLedger* ledger{};

    void RecordFastFault(const cpu::A32HostCallContext& context) const noexcept { faults.RecordCurrent(context); }

    void RecordGpuCall(const std::size_t slot, const std::array<std::uint32_t, 4>& arguments, const bool gpu,
                       const std::uint32_t error = 0U) const {
        if (record_gpu_call != nullptr) {
            record_gpu_call(gpu_owner, slot, arguments, gpu, error);
        }
    }
};

// AAPCS32 scalar results. Only wide results may overwrite r1.
struct BoundaryResult final {
    std::uint32_t low{}, high{};
    bool wide{};

    constexpr BoundaryResult(std::uint32_t value = 0) : low(value) {}

    static constexpr BoundaryResult Wide(std::uint64_t value) {
        BoundaryResult result{static_cast<std::uint32_t>(value)};
        result.high = static_cast<std::uint32_t>(value >> 32U);
        result.wide = true;
        return result;
    }
};

using BoundarySlowInvokeFn = BoundaryResult (*)(void*, const A32CallFrame&);

struct BoundaryHotEntry final {
    cpu::HostCallResult (*invoke)(void*, cpu::A32HostCallContext&) noexcept {};
    void* self{};
    BoundarySlowInvokeFn slow{};
    bool gpu{};
    // Renewable native frames route these through the slow boundary, which
    // reports their progress category to the watchdog loop.
    bool renews_watchdog{};
};

template <typename Module, auto Method>
BoundaryResult InvokeBoundarySlow(void* userdata, const A32CallFrame& call) {
    return (static_cast<Module*>(userdata)->*Method)(call);
}

template <typename Module, auto Method, std::size_t ParameterCount, bool Gpu, bool LooperPoll = false,
          auto FastGate = nullptr>
cpu::HostCallResult InvokeBoundaryFast(void* userdata, cpu::A32HostCallContext& context) noexcept {
    if (userdata == nullptr) return cpu::HostCallResult::unhandled;
    auto& module = *static_cast<Module*>(userdata);
    // Reentrant callbacks need the CPU state published by the slow boundary.
    if constexpr (LooperPoll) {
        if (module.LooperCanInvokeGuest()) return cpu::HostCallResult::unhandled;
    }
    auto& services = module.CallServices();
    try {
        const A32CallFrame call(services.address_space, context, ParameterCount);
        // A per-call gate sends calls that may run guest code to the slow boundary
        // before the handler has any side effect.
        if constexpr (FastGate != nullptr) {
            if (!(module.*FastGate)(call)) return cpu::HostCallResult::unhandled;
        }
        const auto arguments = call.RegisterArguments();
        const BoundaryResult result = (module.*Method)(call);
        if constexpr (Gpu) {
            constexpr std::uint32_t kThunkStride = 4U;
            const auto slot = static_cast<std::size_t>((context.pc.Value() - kBionicHleThunkBegin) / kThunkStride);
            services.RecordGpuCall(slot, arguments, true, call.GlError());
        }
        context.registers[0] = result.low;
        if (result.wide) context.registers[1] = result.high;
        return cpu::HostCallResult::handled;
    } catch (...) {
        services.RecordFastFault(context);
        return cpu::HostCallResult::fault;
    }
}

}  // namespace ogplay::runtime
