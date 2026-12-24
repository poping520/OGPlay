#include "ogplay/hal/gpu_adapter.h"

#include <stdexcept>
#include <utility>

namespace ogplay::hal {

std::string_view GpuPreferenceName(GpuPreference preference) {
    switch (preference) {
    case GpuPreference::high_performance: return "high-performance";
    case GpuPreference::low_power: return "low-power";
    case GpuPreference::system_default: return "system";
    }
    throw std::invalid_argument("unknown GPU preference");
}

std::optional<GpuAdapterInfo> SelectHostGpuAdapter(GpuPreference preference) {
    auto adapters = EnumerateHostGpuAdapters(preference);
    if (adapters.empty()) return std::nullopt;
    return std::move(adapters.front());
}

#if !defined(_WIN32)
std::vector<GpuAdapterInfo> EnumerateHostGpuAdapters(GpuPreference preference) {
    static_cast<void>(GpuPreferenceName(preference));
    return {};
}

GpuAdapterInfo DescribeHostD3d11Device(void*) {
    throw std::logic_error("D3D11 device inspection requires Windows");
}

std::optional<VulkanAdapterId> HostVulkanAdapterId(std::uint64_t) {
    throw std::logic_error("DXGI adapter selection requires Windows");
}

GpuAdapterInfo DescribeHostVulkanDevice(void*, void*, void*) {
    throw std::logic_error("DXGI device inspection requires Windows");
}
#endif

}  // namespace ogplay::hal
