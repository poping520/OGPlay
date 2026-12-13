#include "ogplay/hal/gpu_adapter.h"

#include <bit>
#include <stdexcept>
#include <utility>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

namespace ogplay::hal {
namespace {
using Microsoft::WRL::ComPtr;

void Check(HRESULT result, const char* operation) {
    if (FAILED(result)) throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(result));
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
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) result.push_back(Describe(adapter.Get()));
    }
    if (result.empty()) throw std::runtime_error("no hardware GPU adapter is available");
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
}  // namespace ogplay::hal
