#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ogplay::base {

// Process-wide monotonic performance counters. Writers add with relaxed atomics,
// one cache line per counter; readers take a loose snapshot and derive rates
// from deltas between two snapshots. Durations are host steady nanoseconds.
enum class PerfCounter : std::uint8_t {
    cpu_runs,            // Cpu::Run calls that entered guest code
    cpu_exit_host_call,  // Run stopped at a host call the runner handles
    cpu_exit_budget,     // Run stopped at its tick budget
    cpu_exit_halt,       // Run stopped by an external halt request
    cpu_exit_other,      // faults, breakpoints and other stops
    fast_host_calls,     // host calls completed inside Run
    native_calls,        // DexVM invocations of guest native methods
    native_call_ns,
    present_readbacks,    // presentation frames read back from the GPU
    present_readback_ns,  // time the producing thread spent on the readback
    present_uploads,      // frames uploaded to the host window
    present_upload_ns,
    present_flattens,  // layered frames blended on the CPU: captures, or a renderer that cannot
    dxt_decodes,
    dxt_pixels,
    dxt_decode_ns,
    kCount,
};

inline constexpr std::size_t kPerfCounterCount = static_cast<std::size_t>(PerfCounter::kCount);
using PerfCounterValues = std::array<std::uint64_t, kPerfCounterCount>;

[[nodiscard]] std::string_view ToString(PerfCounter counter) noexcept;

namespace detail {
struct alignas(64) PerfSlot final {
    std::atomic<std::uint64_t> value{};
};

inline std::array<PerfSlot, kPerfCounterCount> perf_slots{};
}  // namespace detail

inline void PerfAdd(const PerfCounter counter, const std::uint64_t value = 1U) noexcept {
    detail::perf_slots[static_cast<std::size_t>(counter)].value.fetch_add(value, std::memory_order_relaxed);
}

[[nodiscard]] PerfCounterValues PerfSnapshot() noexcept;

}  // namespace ogplay::base
