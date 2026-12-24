#pragma once

#include <array>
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
    std::string instance_id{};        // Windows PnP identity, independent of the session LUID.
    std::int32_t type_query_error{};  // D3DKMT NTSTATUS for automatic-only fallback candidates.
    bool operator==(const GpuAdapterInfo&) const = default;
};

std::string_view GpuPreferenceName(GpuPreference preference);
// Windows DXGI preference order, with unverified adapter types last. Other platforms
// keep their existing selection and return no DXGI identities.
std::vector<GpuAdapterInfo> EnumerateHostGpuAdapters(GpuPreference preference);
std::optional<GpuAdapterInfo> SelectHostGpuAdapter(GpuPreference preference);
// Borrowed host ID3D11Device only; no ownership transfer or guest pointers.
GpuAdapterInfo DescribeHostD3d11Device(void* device);

// Resolve a session DXGI adapter to the UUID pair expected by ANGLE. Inspect
// the actual device through the owning Vulkan instance, never by renderer text.
struct VulkanAdapterId final {
    std::array<std::uint8_t, 16> device, driver;
};

std::optional<VulkanAdapterId> HostVulkanAdapterId(std::uint64_t luid);
GpuAdapterInfo DescribeHostVulkanDevice(void* instance, void* physical_device, void* get_instance_proc_addr);

}  // namespace ogplay::hal
