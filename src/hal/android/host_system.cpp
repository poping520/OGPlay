#include "ogplay/hal/host_system.h"

#include <array>
#include <string>

#include <sys/system_properties.h>

#include "../host_platform.h"

namespace ogplay::hal {
namespace {

std::string ReadProperty(const char* name) {
    std::array<char, PROP_VALUE_MAX> value{};
    const auto length = __system_property_get(name, value.data());
    return length > 0 ? std::string(value.data(), static_cast<std::size_t>(length)) : std::string{};
}

std::string Join(std::string first, const std::string& second) {
    if (!first.empty() && !second.empty()) first += ' ';
    return first + second;
}

}  // namespace

void DescribeHostPlatform(HostSystemInfo& info) {
    info.os = "Android " + ReadProperty("ro.build.version.release") + " (API " + ReadProperty("ro.build.version.sdk") +
              ", " + ReadProperty("ro.build.display.id") + ")";
    info.device = Join(ReadProperty("ro.product.manufacturer"), ReadProperty("ro.product.model"));
    // ro.soc.* exists since API 31; older hosts only name the platform.
    info.cpu = Join(ReadProperty("ro.soc.manufacturer"), ReadProperty("ro.soc.model"));
    if (info.cpu.empty()) info.cpu = ReadProperty("ro.board.platform");
}

}  // namespace ogplay::hal
