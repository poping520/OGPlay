#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace ogplay::hal {

// One line of text as 8-bit coverage, top row first.
struct TextMask final {
    std::uint32_t width{}, height{};
    std::int32_t origin{};    // column where the line starts; what lies outside it is overhang and padding
    std::int32_t baseline{};  // row of the baseline
    float advance{};          // width of the line itself, in pixels
    std::vector<std::uint8_t> coverage;
};

enum class TextWeight : std::uint8_t { semibold, heavy };

// Sets UTF-8 text in the face of the host's close dialog: the system's fonts, with the launcher's SN Pro for Latin
// where the system has no rounded face. `size` is the em in pixels and `language` the BCP 47 tag that picks the CJK
// glyph forms. Characters no installed font has come out as the host draws them. Call it on the SDL thread; a host
// that cannot set the text throws.
[[nodiscard]] TextMask RasterizeHostText(std::string_view text, float size, TextWeight weight,
                                         std::string_view language);

}  // namespace ogplay::hal
