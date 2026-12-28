#pragma once

#include <cstdint>
#include <string>

namespace ogplay::hal {

// The machine this process runs on, for diagnostics only: never shown to the guest and never used to choose behaviour.
// Text the host does not report is empty. Holds nothing that identifies the user or one particular machine
// (no host name, user name, serial number or address).
struct HostSystemInfo final {
    std::string os;            // Name, version and build, e.g. "macOS 15.6 (24G84)".
    std::string device;        // Vendor and model, e.g. "MacBookPro18,1".
    std::string cpu;           // Marketing or SoC name, e.g. "Apple M1 Pro".
    std::string architecture;  // Of this build: arm64 or x86_64.
    std::uint32_t logical_cores{};
    std::uint64_t memory_mib{};
};

[[nodiscard]] HostSystemInfo DescribeHostSystem();

}  // namespace ogplay::hal
