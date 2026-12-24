#include <doctest/doctest.h>

#include "ogplay/gles/dxt.h"

#include <array>
#include <stdexcept>
#include <vector>

namespace {
using namespace ogplay::gles;
using Word = std::uint32_t;

TEST_CASE("DXT1 distinguishes opaque RGB black from transparent RGBA and uses both interpolation modes") {
    // Row indices 0,1,2,3. Red > blue, blue < red, and equal endpoints.
    const std::array<Word, 6> blocks{0x001ff800, 0xe4e4e4e4, 0xf800001f, 0xe4e4e4e4, 0xffffffff, 0xffffffff};
    for (const auto format : {kDxt1Rgb, kDxt1Rgba}) {
        std::array<Word, 12> out{};
        DecodeDxtRgba8(12, 1, format, std::as_bytes(std::span(blocks)), out);
        const auto black = format == kDxt1Rgb ? 0xff000000U : 0U;
        const std::array<Word, 12> expected{0xff0000ff, 0xffff0000, 0xff5500aa, 0xffaa0055, 0xffff0000, 0xff0000ff,
                                            0xff800080, black,      black,      black,      black,      black};
        CHECK(out == expected);
    }
}

TEST_CASE("DXT3 and DXT5 always use four colors and independent alpha selectors") {
    std::array<Word, 4> block{0x76543210, 0xfedcba98, 0xf800001f, 0xffffffff};
    std::array<Word, 16> out{};
    DecodeDxtRgba8(4, 4, kDxt3, std::as_bytes(std::span(block)), out);
    for (Word j = 0; j < 16; ++j)
        CHECK(out[j] == (0x005500aaU | ((17 * j) << 24)));
    const auto check = [&](Word a, Word b, std::array<Word, 8> ramp) {
        // Two repetitions of 0..7 packed in little-endian 3-bit fields.
        block[0] = a | (b << 8) | 0xc6880000U;
        block[1] = 0xfac688faU;
        DecodeDxtRgba8(4, 4, kDxt5, std::as_bytes(std::span(block)), out);
        for (Word j = 0; j < 16; ++j)
            CHECK(out[j] == (0x005500aaU | (ramp[j % 8] << 24)));
    };
    check(210, 0, {210, 0, 180, 150, 120, 90, 60, 30});
    check(10, 110, {10, 110, 30, 50, 70, 90, 0, 255});
    check(7, 7, {7, 7, 7, 7, 7, 7, 0, 255});
}

TEST_CASE("DXT crops partial rows and columns per array layer with unaligned input") {
    for (const auto format : {kDxt1Rgb, kDxt1Rgba, kDxt3, kDxt5}) {
        const auto step = DxtImageBytes(4, 4, format);
        std::vector<std::byte> blocks(1 + 8 * step);
        std::array<Word, 72> out{};
        out.fill(0xdeadbeefU);
        for (unsigned n = 0; n < 8; ++n)
            blocks[1 + (n + 1) * step - 7] = static_cast<std::byte>((n + 1) * 8);
        DecodeDxtRgba8(7, 5, format, std::span(blocks).subspan(1), std::span(out).subspan(1, 70), 2);
        CHECK(out.front() == 0xdeadbeefU);
        CHECK(out.back() == 0xdeadbeefU);
        for (unsigned j = 0; j < 70; ++j) {
            const auto red = 1 + j / 35 * 4 + (j % 35 / 7) / 4 * 2 + (j % 7) / 4;
            CHECK((out[1 + j] & 255) == (red * 255 + 15) / 31);
        }
    }
}

TEST_CASE("DXT requires exact compressed and output lengths and rejects overflow") {
    std::array<std::byte, 17> bytes{};
    std::array<Word, 16> out{};
    CHECK_THROWS_AS(DecodeDxtRgba8(4, 4, kDxt5, bytes, out), std::invalid_argument);
    CHECK_THROWS_AS(DecodeDxtRgba8(4, 4, kDxt5, std::span(bytes).first(15), out), std::invalid_argument);
    CHECK_THROWS_AS(DecodeDxtRgba8(4, 4, kDxt5, std::span(bytes).first(16), std::span(out).first(15)),
                    std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(DxtImageBytes(4, 4, 0)), std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(DxtImageBytes(UINT32_MAX, UINT32_MAX, kDxt1Rgb, 4)), std::length_error);
    CHECK_NOTHROW(DecodeDxtRgba8(0, 4, kDxt1Rgb, {}, {}));
}
}  // namespace
