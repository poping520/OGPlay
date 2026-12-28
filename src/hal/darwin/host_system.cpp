#include "ogplay/hal/host_system.h"

#include <string>

#include <sys/sysctl.h>

#include "../host_platform.h"

namespace ogplay::hal {
namespace {

std::string ReadSysctl(const char* name) {
    std::size_t size{};
    if (sysctlbyname(name, nullptr, &size, nullptr, 0) != 0 || size == 0) return {};
    std::string value(size, '\0');
    if (sysctlbyname(name, value.data(), &size, nullptr, 0) != 0) return {};
    value.resize(size);
    while (!value.empty() && value.back() == '\0')
        value.pop_back();
    return value;
}

}  // namespace

void DescribeHostPlatform(HostSystemInfo& info) {
    info.os = (kIosHost ? "iOS " : "macOS ") + ReadSysctl("kern.osproductversion") + " (" +
              ReadSysctl("kern.osversion") + ")";
    // iOS names the model in hw.machine and publishes no CPU brand.
    info.device = ReadSysctl(kIosHost ? "hw.machine" : "hw.model");
    info.cpu = ReadSysctl("machdep.cpu.brand_string");
}

}  // namespace ogplay::hal
