#include "ogplay/hal/host_system.h"

#include <fstream>
#include <string>
#include <string_view>

#include <sys/utsname.h>

#include "../host_platform.h"

namespace ogplay::hal {
namespace {

std::string FirstLine(const char* path) {
    std::ifstream input(path);
    std::string line;
    std::getline(input, line);
    return line;
}

// The value of the first "key<separator>value" line, without surrounding blanks and quotes.
std::string ReadKey(const char* path, const std::string_view key, const char separator) {
    std::ifstream input(path);
    constexpr const char* kBlanks = " \t\"";
    for (std::string line; std::getline(input, line);) {
        const auto split = line.find(separator);
        if (split == std::string::npos) continue;
        const auto name_end = line.find_last_not_of(kBlanks, split == 0 ? 0 : split - 1);
        if (name_end == std::string::npos || std::string_view(line).substr(0, name_end + 1) != key) continue;
        const auto begin = line.find_first_not_of(kBlanks, split + 1);
        if (begin == std::string::npos) return {};
        return line.substr(begin, line.find_last_not_of(kBlanks) - begin + 1);
    }
    return {};
}

}  // namespace

void DescribeHostPlatform(HostSystemInfo& info) {
    info.os = ReadKey("/etc/os-release", "PRETTY_NAME", '=');
    if (info.os.empty()) info.os = "Linux";
    utsname kernel{};
    if (uname(&kernel) == 0) info.os += std::string(" (") + kernel.release + ")";
    const auto vendor = FirstLine("/sys/class/dmi/id/sys_vendor");
    info.device = FirstLine("/sys/class/dmi/id/product_name");
    if (!vendor.empty()) info.device = info.device.empty() ? vendor : vendor + " " + info.device;
    info.cpu = ReadKey("/proc/cpuinfo", "model name", ':');
}

}  // namespace ogplay::hal
