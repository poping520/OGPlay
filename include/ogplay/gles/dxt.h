#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ogplay::gles {
inline constexpr std::uint32_t kDxt1Rgb = 0x83f0U;
inline constexpr std::uint32_t kDxt1Rgba = 0x83f1U;
inline constexpr std::uint32_t kDxt3 = 0x83f2U;
inline constexpr std::uint32_t kDxt5 = 0x83f3U;

[[nodiscard]] constexpr bool IsDxtFormat(std::uint32_t format) noexcept {
    return format >= kDxt1Rgb && format <= kDxt5;
}

// Each array layer starts a new row of blocks. Zero extents have no payload.
[[nodiscard]] std::size_t DxtImageBytes(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                                        std::uint32_t layers = 1);
void DecodeDxtRgba8(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                    std::span<const std::byte> compressed, std::span<std::uint32_t> rgba, std::uint32_t layers = 1);
}  // namespace ogplay::gles
