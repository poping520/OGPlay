#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "ogplay/cpu/cpu.h"
#include "ogplay/memory/bus.h"

namespace ogplay::cpu {

class ExecutionBudget;

class FastArmExecutionContext final {
public:
    explicit FastArmExecutionContext(std::size_t maximum_processors, std::shared_ptr<ExecutionBudget> budget = {});
    ~FastArmExecutionContext();
    [[nodiscard]] std::optional<std::vector<CpuCacheSnapshot>> TrySnapshot() const;

    FastArmExecutionContext(const FastArmExecutionContext&) = delete;
    FastArmExecutionContext& operator=(const FastArmExecutionContext&) = delete;

private:
    friend class FastArmCpu;
    class Impl;
    std::unique_ptr<Impl> impl_;
};

class FastArmCpu final : public Cpu {
public:
    explicit FastArmCpu(memory::MemoryBus& memory_bus);
    FastArmCpu(memory::MemoryBus& memory_bus, std::shared_ptr<FastArmExecutionContext> context);
    ~FastArmCpu() override;

    FastArmCpu(const FastArmCpu&) = delete;
    FastArmCpu& operator=(const FastArmCpu&) = delete;

    [[nodiscard]] RunResult Run(std::uint64_t tick_budget) override;
    [[nodiscard]] A32State GetState() const override;
    void SetState(const A32State& state) override;
    void RequestHalt() noexcept override;
    void InvalidateCodeRange(memory::GuestRange range) override;
    void SetHostCallHook(HostCallHook hook) noexcept override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::cpu
