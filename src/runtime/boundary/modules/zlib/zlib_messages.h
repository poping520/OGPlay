#pragma once

#include <array>
#include <string_view>

namespace ogplay::runtime::zlib_boundary {
inline constexpr std::array<std::string_view, 28> messages{
    "",
    "1.2.8",
    "buffer error",
    "data error",
    "file error",
    "header crc mismatch",
    "incompatible version",
    "incorrect data check",
    "incorrect header check",
    "incorrect length check",
    "insufficient memory",
    "invalid bit length repeat",
    "invalid block type",
    "invalid code -- missing end-of-block",
    "invalid code lengths set",
    "invalid distance code",
    "invalid distance too far back",
    "invalid distances set",
    "invalid literal/length code",
    "invalid literal/lengths set",
    "invalid stored block lengths",
    "invalid window size",
    "need dictionary",
    "stream end",
    "stream error",
    "too many length or distance symbols",
    "unknown compression method",
    "unknown header flags set",
};
}
