#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ogplay::runtime {
// Format-neutral scan result transported through the Android boundary hooks.
struct ObbMetadata final {
    std::string package;
    std::uint32_t version{}, flags{};
    std::array<std::byte, 8> salt{};
    std::uint64_t image_length{};
};
}  // namespace ogplay::runtime
