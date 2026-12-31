#include "ogplay/base/perf_counters.h"

namespace ogplay::base {

std::string_view ToString(const PerfCounter counter) noexcept {
    switch (counter) {
    case PerfCounter::cpu_runs: return "cpu_runs";
    case PerfCounter::cpu_exit_host_call: return "cpu_exit_host_call";
    case PerfCounter::cpu_exit_budget: return "cpu_exit_budget";
    case PerfCounter::cpu_exit_halt: return "cpu_exit_halt";
    case PerfCounter::cpu_exit_other: return "cpu_exit_other";
    case PerfCounter::fast_host_calls: return "fast_host_calls";
    case PerfCounter::native_calls: return "native_calls";
    case PerfCounter::native_call_ns: return "native_call_ns";
    case PerfCounter::present_readbacks: return "present_readbacks";
    case PerfCounter::present_readback_ns: return "present_readback_ns";
    case PerfCounter::present_uploads: return "present_uploads";
    case PerfCounter::present_upload_ns: return "present_upload_ns";
    case PerfCounter::present_flattens: return "present_flattens";
    case PerfCounter::dxt_decodes: return "dxt_decodes";
    case PerfCounter::dxt_pixels: return "dxt_pixels";
    case PerfCounter::dxt_decode_ns: return "dxt_decode_ns";
    case PerfCounter::kCount: break;
    }
    return "unknown";
}

PerfCounterValues PerfSnapshot() noexcept {
    PerfCounterValues values{};
    for (std::size_t index = 0; index < kPerfCounterCount; ++index)
        values[index] = detail::perf_slots[index].value.load(std::memory_order_relaxed);
    return values;
}

}  // namespace ogplay::base
