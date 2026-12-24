#include "ogplay/hal/gpu_adapter.h"

#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/shared_library.h"
#include <algorithm>
#include <bit>
#include <memory>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <stdexcept>
#include <utility>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <d3dkmthk.h>
#include <wrl/client.h>

namespace ogplay::hal {
namespace {
using Microsoft::WRL::ComPtr;

void Check(HRESULT result, const char* operation) {
    if (FAILED(result)) throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(result));
}

// Indirect displays can report the same PnP key and name as the physical GPU.
std::optional<std::string> HardwareInstance(LUID luid, std::int32_t& type_query_error) {
    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = luid;
    const auto opened = D3DKMTOpenAdapterFromLuid(&open);
    if (opened < 0) {
        type_query_error = opened;
        return std::string{};
    }
    D3DKMT_ADAPTERTYPE type{};
    D3DKMT_QUERYADAPTERINFO query{open.hAdapter, KMTQAITYPE_ADAPTERTYPE, &type, sizeof(type)};
    const auto status = D3DKMTQueryAdapterInfo(&query);
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    if (status < 0) {
        D3DKMTCloseAdapter(&close);
        type_query_error = status;
        return std::string{};
    }
    if (!type.RenderSupported || type.SoftwareDevice || type.IndirectDisplayDevice || type.Paravirtualized) {
        D3DKMTCloseAdapter(&close);
        return std::nullopt;
    }
    wchar_t path[512]{};
    UINT size = std::size(path);
    D3DKMT_QUERY_PHYSICAL_ADAPTER_PNP_KEY key{};
    key.PnPKeyType = D3DKMT_PNP_KEY_HARDWARE;
    key.pDest = path;
    key.pCchDest = &size;
    query.Type = KMTQAITYPE_PHYSICALADAPTERPNPKEY;
    query.pPrivateDriverData = &key;
    query.PrivateDriverDataSize = sizeof(key);
    const auto result = D3DKMTQueryAdapterInfo(&query);
    D3DKMTCloseAdapter(&close);
    // Keep render hardware without a persistent key available for automatic selection.
    if (result < 0) return std::string{};
    std::wstring_view registry(path);
    const auto start = registry.find(L"\\Enum\\");
    const auto end = registry.rfind(L'\\');
    if (start == registry.npos || end <= start + 6) return std::string{};
    std::string id = "pnp/";
    for (const auto c : registry.substr(start + 6, end - start - 6)) {
        if (c <= 0x20 || c > 0x7e) return std::string{};
        id += c == L'\\' ? '/' : static_cast<char>(c >= L'a' && c <= L'z' ? c - 32 : c);
    }
    return id;
}

GpuAdapterInfo Describe(IDXGIAdapter1* adapter) {
    DXGI_ADAPTER_DESC1 desc{};
    Check(adapter->GetDesc1(&desc), "IDXGIAdapter1::GetDesc1");
    const auto length = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 0) throw std::runtime_error("GPU description is not convertible to UTF-8");
    std::string name(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name.data(), length, nullptr, nullptr);
    name.pop_back();
    LARGE_INTEGER version{};
    std::string driver;
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
        const auto value = static_cast<std::uint64_t>(version.QuadPart);
        driver = std::to_string((value >> 48) & 0xffff) + "." + std::to_string((value >> 32) & 0xffff) + "." +
                 std::to_string((value >> 16) & 0xffff) + "." + std::to_string(value & 0xffff);
    }
    return {static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(desc.AdapterLuid.HighPart)) << 32 |
                desc.AdapterLuid.LowPart,
            std::move(name), std::move(driver), desc.VendorId, desc.DeviceId};
}
}  // namespace

std::vector<GpuAdapterInfo> EnumerateHostGpuAdapters(GpuPreference preference) {
    DXGI_GPU_PREFERENCE native{};
    switch (preference) {
    case GpuPreference::high_performance: native = DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE; break;
    case GpuPreference::low_power: native = DXGI_GPU_PREFERENCE_MINIMUM_POWER; break;
    case GpuPreference::system_default: native = DXGI_GPU_PREFERENCE_UNSPECIFIED; break;
    default: throw std::invalid_argument("unknown GPU preference");
    }
    ComPtr<IDXGIFactory6> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1 (GPU preference)");
    std::vector<GpuAdapterInfo> result;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        const auto status = factory->EnumAdapterByGpuPreference(index, native, IID_PPV_ARGS(&adapter));
        if (status == DXGI_ERROR_NOT_FOUND) break;
        Check(status, "EnumAdapterByGpuPreference");
        DXGI_ADAPTER_DESC1 desc{};
        Check(adapter->GetDesc1(&desc), "IDXGIAdapter1::GetDesc1");
        if (desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)) continue;
        std::int32_t type_query_error{};
        if (auto id = HardwareInstance(desc.AdapterLuid, type_query_error)) {
            result.push_back(Describe(adapter.Get()));
            result.back().instance_id = std::move(*id);
            result.back().type_query_error = type_query_error;
        }
    }
    if (result.empty()) throw std::runtime_error("no hardware GPU adapter is available");
    // Preserve DXGI preference within both groups, including hardware without a PnP key.
    std::stable_partition(result.begin(), result.end(),
                          [](const auto& adapter) { return adapter.type_query_error == 0; });
    return result;
}

GpuAdapterInfo DescribeHostD3d11Device(void* device) {
    if (!device) throw std::invalid_argument("D3D11 device is null");
    ComPtr<IDXGIDevice> dxgi;
    Check(static_cast<ID3D11Device*>(device)->QueryInterface(IID_PPV_ARGS(&dxgi)), "D3D11 QueryInterface");
    ComPtr<IDXGIAdapter> adapter;
    Check(dxgi->GetAdapter(&adapter), "IDXGIDevice::GetAdapter");
    ComPtr<IDXGIAdapter1> adapter1;
    Check(adapter.As(&adapter1), "IDXGIAdapter1 QueryInterface");
    return Describe(adapter1.Get());
}

namespace {
VkPhysicalDeviceIDProperties DeviceIds(PFN_vkGetPhysicalDeviceProperties2 query, VkPhysicalDevice device) {
    VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids};
    query(device, &properties);
    return ids;
}

template <class T>
T VulkanProc(PFN_vkGetInstanceProcAddr get, VkInstance instance, const char* name) {
    auto proc = get(instance, name);
    if (!proc) throw std::runtime_error(std::string("missing Vulkan entry point: ") + name);
    return std::bit_cast<T>(proc);
}
}  // namespace

std::optional<VulkanAdapterId> HostVulkanAdapterId(std::uint64_t luid) {
    static const auto loader = OpenSharedLibrary(HostExecutableDirectory() / "vulkan-1.dll");
    static const auto get =
        loader
            ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(ResolveSharedLibrarySymbol(loader, "vkGetInstanceProcAddr"))
            : nullptr;
    if (!get) throw std::runtime_error("cannot load ANGLE Vulkan loader");
    const auto create = VulkanProc<PFN_vkCreateInstance>(get, nullptr, "vkCreateInstance");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    VkInstance instance{};
    if (create(&info, nullptr, &instance) != VK_SUCCESS)
        throw std::runtime_error("cannot create Vulkan adapter query instance");
    const auto destroy = VulkanProc<PFN_vkDestroyInstance>(get, instance, "vkDestroyInstance");
    const auto release = [destroy](VkInstance handle) { destroy(handle, nullptr); };
    const std::unique_ptr<VkInstance_T, decltype(release)> owner(instance, release);
    const auto enumerate = VulkanProc<PFN_vkEnumeratePhysicalDevices>(get, instance, "vkEnumeratePhysicalDevices");
    const auto query = VulkanProc<PFN_vkGetPhysicalDeviceProperties2>(get, instance, "vkGetPhysicalDeviceProperties2");
    std::uint32_t count{};
    if (enumerate(instance, &count, nullptr) != VK_SUCCESS) throw std::runtime_error("cannot count Vulkan adapters");
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance, &count, devices.data()) != VK_SUCCESS)
        throw std::runtime_error("cannot enumerate Vulkan adapters");
    devices.resize(count);
    for (const auto device : devices) {
        const auto ids = DeviceIds(query, device);
        if (ids.deviceLUIDValid && std::bit_cast<std::uint64_t>(ids.deviceLUID) == luid)
            return VulkanAdapterId{std::to_array(ids.deviceUUID), std::to_array(ids.driverUUID)};
    }
    return std::nullopt;
}

GpuAdapterInfo DescribeHostVulkanDevice(void* instance, void* physical_device, void* get_instance_proc_addr) {
    const auto query = VulkanProc<PFN_vkGetPhysicalDeviceProperties2>(
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(get_instance_proc_addr), static_cast<VkInstance>(instance),
        "vkGetPhysicalDeviceProperties2");
    const auto ids = DeviceIds(query, static_cast<VkPhysicalDevice>(physical_device));
    if (!ids.deviceLUIDValid) throw std::runtime_error("ANGLE Vulkan device has no valid LUID");
    const auto luid = std::bit_cast<std::uint64_t>(ids.deviceLUID);
    for (auto& adapter : EnumerateHostGpuAdapters(GpuPreference::system_default))
        if (adapter.luid == luid) return std::move(adapter);
    throw std::runtime_error("ANGLE Vulkan device has no hardware DXGI adapter");
}
}  // namespace ogplay::hal
