#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace ogplay::runtime {
struct GuestInotifyLimit final {
    std::string_view name;
    std::uint32_t value;
};

// Shared by the VFS admission checks and the read-only guest proc files.
inline constexpr std::array<GuestInotifyLimit, 3> kGuestInotifyLimits{{
    {"max_user_instances", 128},
    {"max_user_watches", 8192},
    {"max_queued_events", 16384},
}};
}  // namespace ogplay::runtime
