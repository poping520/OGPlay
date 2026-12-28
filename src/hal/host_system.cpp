#include "ogplay/hal/host_system.h"

#include <algorithm>

#include <SDL3/SDL_cpuinfo.h>

#include "host_platform.h"

namespace ogplay::hal {

HostSystemInfo DescribeHostSystem() {
    HostSystemInfo info;
    DescribeHostPlatform(info);
#if defined(__aarch64__) || defined(_M_ARM64)
    info.architecture = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    info.architecture = "x86_64";
#endif
    info.logical_cores = static_cast<std::uint32_t>(std::max(0, SDL_GetNumLogicalCPUCores()));
    info.memory_mib = static_cast<std::uint64_t>(std::max(0, SDL_GetSystemRAM()));
    return info;
}

}  // namespace ogplay::hal
