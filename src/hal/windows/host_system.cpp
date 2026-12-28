#include "ogplay/hal/host_system.h"

#include <cstdint>
#include <cstdlib>
#include <string>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../host_platform.h"

namespace ogplay::hal {
namespace {

// A REG_SZ value of HKEY_LOCAL_MACHINE as UTF-8, empty when absent.
std::string ReadMachineString(const wchar_t* key, const wchar_t* name) {
    DWORD bytes{};
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS)
        return {};
    std::wstring wide(bytes / sizeof(wchar_t) + 1U, L'\0');
    bytes = static_cast<DWORD>(wide.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, nullptr, wide.data(), &bytes) != ERROR_SUCCESS)
        return {};
    const auto size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string text(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, text.data(), size, nullptr, nullptr);
    text.pop_back();
    while (!text.empty() && text.back() == ' ')
        text.pop_back();
    return text;
}

}  // namespace

void DescribeHostPlatform(HostSystemInfo& info) {
    constexpr const wchar_t* kVersion = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    constexpr const wchar_t* kBios = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    // ProductName still says Windows 10 on Windows 11; the build number tells them apart.
    const auto build = ReadMachineString(kVersion, L"CurrentBuildNumber");
    info.os = std::strtoul(build.c_str(), nullptr, 10) >= 22000UL ? "Windows 11" : "Windows 10";
    if (const auto release = ReadMachineString(kVersion, L"DisplayVersion"); !release.empty()) info.os += " " + release;
    DWORD revision{}, bytes = sizeof(revision);
    const auto patched = RegGetValueW(HKEY_LOCAL_MACHINE, kVersion, L"UBR", RRF_RT_REG_DWORD, nullptr, &revision,
                                      &bytes) == ERROR_SUCCESS;
    info.os += " (build " + build + (patched ? "." + std::to_string(revision) : std::string{}) + ")";
    info.device = ReadMachineString(kBios, L"SystemManufacturer");
    if (const auto model = ReadMachineString(kBios, L"SystemProductName"); !model.empty())
        info.device += (info.device.empty() ? "" : " ") + model;
    info.cpu = ReadMachineString(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
}

}  // namespace ogplay::hal
