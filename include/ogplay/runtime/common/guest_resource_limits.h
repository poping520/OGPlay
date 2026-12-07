#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace ogplay::runtime {

// One API 19 rlimit, as getrlimit and /proc/self/limits report it.
struct GuestResourceLimit final {
    std::string_view name;  // Linux 3.4 /proc/<pid>/limits label
    std::string_view unit;  // empty when the kernel prints none
    std::uint32_t soft{};
    std::uint32_t hard{};
};

inline constexpr std::uint32_t kGuestRlimInfinity = 0xffffffffU;

// The simulated API 19 phone, indexed by RLIMIT_*: kernel 3.4 defaults, init.rc
// `setrlimit 13 40 40`, and Android's 1024/4096 descriptor limit.
inline constexpr std::array<GuestResourceLimit, 16> kGuestResourceLimits{{
    {"Max cpu time", "seconds", kGuestRlimInfinity, kGuestRlimInfinity},
    {"Max file size", "bytes", kGuestRlimInfinity, kGuestRlimInfinity},
    {"Max data size", "bytes", kGuestRlimInfinity, kGuestRlimInfinity},
    {"Max stack size", "bytes", 8U << 20U, kGuestRlimInfinity},
    {"Max core file size", "bytes", 0, kGuestRlimInfinity},
    {"Max resident set", "bytes", kGuestRlimInfinity, kGuestRlimInfinity},
    {"Max processes", "processes", 8192, 8192},
    {"Max open files", "files", 1024, 4096},
    {"Max locked memory", "bytes", 64U << 10U, 64U << 10U},
    {"Max address space", "bytes", kGuestRlimInfinity, kGuestRlimInfinity},
    {"Max file locks", "locks", kGuestRlimInfinity, kGuestRlimInfinity},
    {"Max pending signals", "signals", 8192, 8192},
    {"Max msgqueue size", "bytes", 819200, 819200},
    {"Max nice priority", "", 40, 40},
    {"Max realtime priority", "", 0, 0},
    {"Max realtime timeout", "us", kGuestRlimInfinity, kGuestRlimInfinity},
}};

}  // namespace ogplay::runtime
