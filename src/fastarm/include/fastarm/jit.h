#pragma once

#include "fastarm/cpu.h"

#include <cstddef>
#include <optional>

namespace fastarm {

// Caller-owned storage for one cache (arm64: 1 KiB to 128 MiB). Both aliases start at byte offset zero and are 4-byte aligned.
// EndWrite publishes the changed byte range, including instruction cache maintenance on the execution alias.
class CodeMemory {
public:
    virtual ~CodeMemory() = default;
    virtual std::byte* WriteAddress() noexcept = 0;
    virtual const std::byte* ExecuteAddress() const noexcept = 0;
    virtual std::size_t Size() const noexcept = 0;
    virtual void BeginWrite() noexcept = 0;
    virtual void EndWrite(std::size_t offset, std::size_t size) noexcept = 0;
};

// Shared translations for one address space. The memory and code must outlive this cache, which must
// outlive its CPUs. Only instructions wholly inside [first, end) use generated code (untagged byte addresses).
// CPUs may run concurrently. Mapping changes still require quiescence, including during callbacks.
// The first CPU to observe a new mapping generation discards the old translations.
class JitCache {
public:
    JitCache(AddressSpace& memory, CodeMemory& code, GuestAddress first = {}, std::uint64_t end = 1ULL << 32);
    ~JitCache();
    JitCache(const JitCache&) = delete;
    JitCache& operator=(const JitCache&) = delete;

    // Any thread, including Host callbacks. Write code first (aligned atomic words for concurrent
    // changes), then invalidate the changed byte range, clipped at 4 GiB. All subsequent Runs and
    // the calling CPU's next instruction see the change. Other CPUs may finish their current slice.
    // Does not clear exclusive reservations.
    void InvalidateCode(GuestAddress start, std::size_t size);

    struct Stats {
        std::uint64_t translations, used_bytes, capacity_bytes, flushes;
    };

    // Nonblocking process totals. Used bytes include stubs and retired code awaiting region reuse.
    [[nodiscard]] std::optional<Stats> TryStats() const;

private:
    friend class JitCpu;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// One guest thread. Same execution contract as Cpu. Translation counters credit the CPU that did the work.
class JitCpu {
public:
    // Optional per-CPU source for both trace collection and reference steps. All sources must
    // describe the same executable bytes, but fault reporting belongs to the calling CPU.
    explicit JitCpu(JitCache& cache, Host* host = nullptr, decltype(CpuOptions::register_svc) register_svc = nullptr,
                    bool integer_divide = false, const InstructionSource* instructions = nullptr);
    ~JitCpu();
    JitCpu(const JitCpu&) = delete;
    JitCpu& operator=(const JitCpu&) = delete;

    [[nodiscard]] CpuState& State() noexcept;
    [[nodiscard]] VfpState& Vfp() noexcept;
    RunResult Run(std::uint64_t budget);
    // Thread-safe shorthand for invalidating the shared cache.
    void InvalidateCode(GuestAddress start, std::size_t size);
    void ClearExclusive() noexcept;
    void RequestHalt() noexcept;
    [[nodiscard]] const CpuStats& Stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fastarm
