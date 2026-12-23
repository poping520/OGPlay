#include "ogplay/gles/paletted.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

#include "ogplay/gles/guest_transfer.h"

namespace ogplay::gles {
namespace {

[[nodiscard]] std::uint32_t LevelExtent(const std::uint32_t base, const std::uint32_t level) {
    if (base == 0U) return 0U;
    return level >= 32U ? 1U : std::max(base >> level, 1U);
}

[[nodiscard]] std::uint64_t IndexRowBytes(const std::uint32_t width, const std::uint32_t index_bits) {
    return index_bits == 4U ? (static_cast<std::uint64_t>(width) + 1U) / 2U : width;
}

}  // namespace

PalettedLayout DescribePalettedFormat(const std::uint32_t format) {
    if (!IsPalettedFormat(format)) throw std::invalid_argument("paletted texture format is invalid");
    // The 4-bit and 8-bit enums list the same five entry types in the same order.
    constexpr std::array<PalettedLayout, 5> entries{{
        {0U, 3U, 0x1907U, 0x1401U},  // RGB8
        {0U, 4U, 0x1908U, 0x1401U},  // RGBA8
        {0U, 2U, 0x1907U, 0x8363U},  // R5_G6_B5
        {0U, 2U, 0x1908U, 0x8033U},  // RGBA4
        {0U, 2U, 0x1908U, 0x8034U},  // RGB5_A1
    }};
    const auto index = format - kPalette4Rgb8;
    auto layout = entries[index % entries.size()];
    layout.index_bits = index < entries.size() ? 4U : 8U;
    return layout;
}

std::uint64_t PalettedImageBytes(const std::uint32_t width, const std::uint32_t height, const std::uint32_t levels,
                                 const std::uint32_t format) {
    const auto layout = DescribePalettedFormat(format);
    if (width > 0x7fffffffU || height > 0x7fffffffU || levels > 32U)
        throw std::length_error("paletted texture dimensions exceed GLsizei");
    std::uint64_t bytes = static_cast<std::uint64_t>(layout.entry_bytes) << layout.index_bits;
    for (std::uint32_t level = 0; level < levels; ++level)
        bytes += IndexRowBytes(LevelExtent(width, level), layout.index_bits) * LevelExtent(height, level);
    return bytes;
}

std::vector<std::byte> DecodePalettedLevel(const std::uint32_t width, const std::uint32_t height,
                                           const std::uint32_t level, const std::uint32_t format,
                                           const std::span<const std::byte> data) {
    const auto layout = DescribePalettedFormat(format);
    if (data.size() < PalettedImageBytes(width, height, level + 1U, format))
        throw std::invalid_argument("paletted texture data is truncated");
    const auto level_width = LevelExtent(width, level), level_height = LevelExtent(height, level);
    const auto pixels = static_cast<std::uint64_t>(level_width) * level_height;
    if (pixels > kDefaultGuestTransferLimit / layout.entry_bytes)
        throw std::length_error("decoded paletted texture exceeds the image limit");
    const auto row_bytes = static_cast<std::size_t>(IndexRowBytes(level_width, layout.index_bits));
    const auto indices = data.subspan(static_cast<std::size_t>(PalettedImageBytes(width, height, level, format)));
    std::vector<std::byte> result(static_cast<std::size_t>(pixels * layout.entry_bytes));
    auto* output = result.data();
    for (std::size_t y = 0; y < level_height; ++y) {
        const auto row = indices.subspan(y * row_bytes, row_bytes);
        for (std::size_t x = 0; x < level_width; ++x, output += layout.entry_bytes) {
            // The first texel of a 4-bit pair is the high nibble.
            const auto index = layout.index_bits == 8U
                                   ? std::to_integer<std::size_t>(row[x])
                                   : (std::to_integer<std::size_t>(row[x / 2U]) >> (x % 2U == 0U ? 4U : 0U)) & 15U;
            std::memcpy(output, data.data() + index * layout.entry_bytes, layout.entry_bytes);
        }
    }
    return result;
}

}  // namespace ogplay::gles
