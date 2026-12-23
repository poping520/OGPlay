#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <vector>

#include "ogplay/gles/paletted.h"

using namespace ogplay::gles;

TEST_CASE("Paletted decoder expands every entry type with 4-bit and 8-bit indices") {
    struct Expected final {
        std::uint32_t entry_bytes, format, type;
    };

    const std::array<Expected, 5> entries{{{3U, 0x1907U, 0x1401U},
                                           {4U, 0x1908U, 0x1401U},
                                           {2U, 0x1907U, 0x8363U},
                                           {2U, 0x1908U, 0x8033U},
                                           {2U, 0x1908U, 0x8034U}}};
    for (std::uint32_t format = 0x8b90U; format <= 0x8b99U; ++format) {
        CAPTURE(format);
        const auto& entry = entries[(format - 0x8b90U) % 5U];
        const bool wide = format >= 0x8b95U;
        const auto layout = DescribePalettedFormat(format);
        CHECK(layout.index_bits == (wide ? 8U : 4U));
        CHECK(layout.entry_bytes == entry.entry_bytes);
        CHECK(layout.format == entry.format);
        CHECK(layout.type == entry.type);

        // Every palette byte differs from its neighbours, so a wrong index or stride shows.
        const auto palette_bytes = (wide ? 256U : 16U) * entry.entry_bytes;
        std::vector<std::byte> data;
        for (std::uint32_t index = 0; index < palette_bytes; ++index)
            data.push_back(static_cast<std::byte>(index * 7U + index / 256U));
        // 3x2 texels: 4-bit rows start on a byte and lead with the high nibble.
        const std::array<std::uint32_t, 6> indices{1U, 15U, 2U, 0U, 9U, wide ? 200U : 14U};
        if (wide)
            for (const auto index : indices)
                data.push_back(static_cast<std::byte>(index));
        else
            for (const auto packed : {0x1fU, 0x2cU, 0x09U, 0xecU})
                data.push_back(static_cast<std::byte>(packed));
        REQUIRE(PalettedImageBytes(3U, 2U, 1U, format) == data.size());

        std::vector<std::byte> expected;
        for (const auto index : indices)
            for (std::uint32_t byte = 0; byte < entry.entry_bytes; ++byte)
                expected.push_back(data[index * entry.entry_bytes + byte]);
        CHECK(DecodePalettedLevel(3U, 2U, 0U, format, data) == expected);
        CHECK_THROWS_AS(
            static_cast<void>(DecodePalettedLevel(3U, 2U, 0U, format, std::span(data).first(data.size() - 1U))),
            std::invalid_argument);
    }
}

TEST_CASE("Paletted decoder walks mip levels down to one texel and rejects other formats") {
    // 4x2 -> 2x1 -> 1x1 after a 16-entry RGB565 palette: 4 + 1 + 1 index bytes.
    std::vector<std::byte> data(32U);
    for (std::uint32_t index = 0; index < 32U; ++index)
        data[index] = static_cast<std::byte>(index);
    for (const auto packed : {0x11U, 0x11U, 0x11U, 0x11U, 0x23U, 0x40U})
        data.push_back(static_cast<std::byte>(packed));
    CHECK(PalettedImageBytes(4U, 2U, 3U, 0x8b92U) == data.size());
    const auto bytes = [](const std::initializer_list<int> values) {
        std::vector<std::byte> result;
        for (const auto value : values)
            result.push_back(static_cast<std::byte>(value));
        return result;
    };
    CHECK(DecodePalettedLevel(4U, 2U, 0U, 0x8b92U, data).size() == 16U);
    CHECK(DecodePalettedLevel(4U, 2U, 1U, 0x8b92U, data) == bytes({4, 5, 6, 7}));
    CHECK(DecodePalettedLevel(4U, 2U, 2U, 0x8b92U, data) == bytes({8, 9}));
    CHECK(DecodePalettedLevel(0U, 0U, 0U, 0x8b92U, data).empty());
    CHECK_FALSE(IsPalettedFormat(0x8b8fU));
    CHECK_FALSE(IsPalettedFormat(0x8b9aU));
    CHECK_THROWS_AS(static_cast<void>(DescribePalettedFormat(0x8b9aU)), std::invalid_argument);
}
