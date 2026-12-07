#include <doctest/doctest.h>

#include <array>
#include <ostream>

#include "ogplay/base/byte_order.h"
#include "ogplay/base/arithmetic.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/text.h"

TEST_CASE("base byte order and range helpers are overflow safe") {
    const std::array bytes{std::byte{0x78}, std::byte{0x56}, std::byte{0x34},
                           std::byte{0x12}};
    CHECK(ogplay::base::RangeFits(std::span{bytes}, 0U, 4U));
    CHECK_FALSE(ogplay::base::RangeFits(std::span{bytes}, 3U, 2U));
    CHECK(ogplay::base::ReadLittleEndian<std::uint32_t>(std::span{bytes}, 0U) == 0x12345678U);
    CHECK(ogplay::base::AlignUp(17U, 8U) == 24U);
    CHECK_FALSE(ogplay::base::AlignUp(UINT64_MAX, 8U).has_value());
}

TEST_CASE("base UTF helpers validate canonical text and preserve policies") {
    const std::string text = "A\xf0\x9f\x98\x80";
    const auto valid = ogplay::base::ValidateUtf8(text);
    CHECK(valid.IsValid());
    CHECK(valid.utf16_code_units == 3U);
    CHECK_FALSE(ogplay::base::IsValidUtf8("\xc0\x80"));
    CHECK(ogplay::base::TrimAsciiWhitespace(" \tvalue\v") == "value");

    const std::array utf16{char16_t{0xd800}, u'A'};
    CHECK_FALSE(ogplay::base::Utf16ToUtf8(std::span{utf16}, ogplay::base::InvalidUtf16Policy::reject).has_value());
    CHECK(*ogplay::base::Utf16ToUtf8(std::span{utf16}, ogplay::base::InvalidUtf16Policy::replace, '?') == "?A");
}

TEST_CASE("base Base64 and hex codecs expose policy without duplicating loops") {
    const std::array bytes{std::byte{'f'}, std::byte{'o'}, std::byte{'o'}};
    CHECK(ogplay::base::EncodeBase64(bytes) == "Zm9v");
    const std::array short_bytes{std::byte{0xfb}, std::byte{0xff}};
    CHECK(ogplay::base::EncodeBase64(short_bytes,
                                     {.alphabet = ogplay::base::Base64Alphabet::url_safe, .padding = false}) == "-_8");
    const auto decoded = ogplay::base::DecodeBase64("-_8", {.alphabet = ogplay::base::Base64Alphabet::url_safe});
    REQUIRE(decoded.has_value());
    CHECK(*decoded == std::vector<std::byte>(short_bytes.begin(), short_bytes.end()));
    CHECK(ogplay::base::EncodeHex(short_bytes, ogplay::base::HexCase::upper) == "FBFF");
    CHECK(ogplay::base::DecodeHex("fbFF") == std::vector<std::byte>(short_bytes.begin(), short_bytes.end()));
}
