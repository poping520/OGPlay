#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ogplay::gles {

inline constexpr std::uint32_t kPrivateBufferNameBegin = 0xF0000000U;

[[nodiscard]] constexpr bool IsPrivateBufferName(const std::uint32_t name) noexcept {
    return name >= kPrivateBufferNameBegin;
}

// The intended share group must be current. Allocation restores the target binding.
[[nodiscard]] std::vector<std::uint32_t> GeneratePrivateBufferNames(std::size_t count, std::uint32_t target);
void DeletePrivateBufferNames(std::span<const std::uint32_t> names);

}  // namespace ogplay::gles
