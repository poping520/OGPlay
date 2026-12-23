#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ogplay::gles {

// GL_OES_compressed_paletted_texture: a palette followed by the texel indices of
// |level| + 1 mip levels, all in one glCompressedTexImage2D call.
inline constexpr std::uint32_t kPalette4Rgb8 = 0x8b90U;
inline constexpr std::uint32_t kPalette8Rgb5A1 = 0x8b99U;

[[nodiscard]] constexpr bool IsPalettedFormat(const std::uint32_t format) noexcept {
    return format >= kPalette4Rgb8 && format <= kPalette8Rgb5A1;
}

// Palette entries already are ordinary GL pixels, so expansion is lossless and the
// texture keeps the entry's own format and type.
struct PalettedLayout final {
    std::uint32_t index_bits, entry_bytes;
    std::uint32_t format;  // GL_RGB or GL_RGBA; also the base internal format.
    std::uint32_t type;
};

[[nodiscard]] PalettedLayout DescribePalettedFormat(std::uint32_t format);

// Palette plus every level; 4-bit rows are padded to whole bytes.
[[nodiscard]] std::uint64_t PalettedImageBytes(std::uint32_t width, std::uint32_t height, std::uint32_t levels,
                                               std::uint32_t format);

// Tightly packed pixels of one level; width and height are those of level zero.
[[nodiscard]] std::vector<std::byte> DecodePalettedLevel(std::uint32_t width, std::uint32_t height, std::uint32_t level,
                                                         std::uint32_t format, std::span<const std::byte> data);

}  // namespace ogplay::gles
