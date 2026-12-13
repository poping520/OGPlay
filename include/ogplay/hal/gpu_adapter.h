#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ogplay::hal {

enum class GpuPreference { high_performance, low_power, system_default };

struct GpuAdapterInfo final {
    std::uint64_t luid{};
    std::string name;
    std::string driver;
    std::uint32_t vendor_id{}, device_id{};
    bool operator==(const GpuAdapterInfo&) const = default;
};

std::string_view GpuPreferenceName(GpuPreference preference);
// Windows DXGI preference order, excluding software adapters. Other platforms
// keep their existing selection and return no DXGI identities.
std::vector<GpuAdapterInfo> EnumerateHostGpuAdapters(GpuPreference preference);
std::optional<GpuAdapterInfo> SelectHostGpuAdapter(GpuPreference preference);
// Borrowed host ID3D11Device only; no ownership transfer or guest pointers.
GpuAdapterInfo DescribeHostD3d11Device(void* device);

}  // namespace ogplay::hal
