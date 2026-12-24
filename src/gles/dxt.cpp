#include "ogplay/gles/dxt.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace ogplay::gles {
namespace {
using Word = std::uint32_t;
static_assert(std::endian::native == std::endian::little);

template <class T>
T Load(const std::byte* p) {
    T v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

// Evaluate each channel in 565 precision, rounding only the final UNORM8 value.
// The weighted sums are small (at most 3 * 63).
template <Word Maximum>
constexpr auto kUnorm = [] {
    std::array<Word, Maximum + 1> values{};
    for (Word n = 0; n <= Maximum; ++n)
        values[n] = (255 * n + Maximum / 2) / Maximum;
    return values;
}();

template <Word Weight>
Word Rgb(Word r, Word g, Word b) {
    return kUnorm<31 * Weight>[r] | (kUnorm<63 * Weight>[g] << 8) | (kUnorm<31 * Weight>[b] << 16);
}

template <Word Format>
void Block(const std::byte* src, Word* dst, Word stride) {
    constexpr bool bc1 = Format <= kDxt1Rgba;
    constexpr Word opaque = 0xff000000U;
    constexpr Word alpha = bc1 ? opaque : 0;
    const auto* colors = src + (bc1 ? 0 : 8);
    const Word c0 = Load<std::uint16_t>(colors), c1 = Load<std::uint16_t>(colors + 2);
    const Word r0 = c0 >> 11, g0 = (c0 >> 5) & 63, b0 = c0 & 31;
    const Word r1 = c1 >> 11, g1 = (c1 >> 5) & 63, b1 = c1 & 31;
    Word palette[4];
    palette[0] = Rgb<1>(r0, g0, b0) | alpha;
    palette[1] = Rgb<1>(r1, g1, b1) | alpha;
    if (bc1 && c0 <= c1) {
        palette[2] = Rgb<2>(r0 + r1, g0 + g1, b0 + b1) | opaque;
        palette[3] = Format == kDxt1Rgb ? opaque : 0;
    } else {
        palette[2] = Rgb<3>(2 * r0 + r1, 2 * g0 + g1, 2 * b0 + b1) | alpha;
        palette[3] = Rgb<3>(r0 + 2 * r1, g0 + 2 * g1, b0 + 2 * b1) | alpha;
    }

    std::uint64_t bits{};
    Word opacity[8];
    if constexpr (!bc1) bits = Load<std::uint64_t>(src);
    if constexpr (Format == kDxt5) {
        const Word a = bits & 255U, b = (bits >> 8) & 255U;
        bits >>= 16;
        opacity[0] = a << 24;
        opacity[1] = b << 24;
        if (a > b) {
            for (Word j = 1; j < 7; ++j)
                opacity[j + 1] = (((7 - j) * a + j * b) / 7) << 24;
        } else {
            for (Word j = 1; j < 5; ++j)
                opacity[j + 1] = (((5 - j) * a + j * b) / 5) << 24;
            opacity[6] = 0;
            opacity[7] = opaque;
        }
    }
    Word indices = Load<Word>(colors + 4);
    for (Word y = 0; y < 4; ++y) {
        const auto pixel = [&](Word x) {
            Word p = palette[(indices >> (2 * x)) & 3];
            if constexpr (Format == kDxt3) p |= static_cast<Word>((bits >> (4 * x)) & 15) * 0x11000000U;
            if constexpr (Format == kDxt5) p |= opacity[(bits >> (3 * x)) & 7];
            return p;
        };
        auto* row = dst + y * stride;
        row[0] = pixel(0);
        row[1] = pixel(1);
        row[2] = pixel(2);
        row[3] = pixel(3);
        indices >>= 8;
        bits >>= Format == kDxt5 ? 12 : 16;
    }
}

template <Word Format>
void Decode(Word width, Word height, const std::byte* src, Word* dst, Word layers) {
    constexpr auto step = Format <= kDxt1Rgba ? 8 : 16;
    const auto full = width & ~3U;
    for (Word layer = 0; layer < layers; ++layer) {
        for (Word y = 0; y < height; y += 4) {
            const Word rows = std::min(4U, height - y);
            Word x = 0;
            if (rows == 4) {
                for (; x < full; x += 4, src += step)
                    Block<Format>(src, dst + x, width);
            }
            for (; x < width; x += 4, src += step) {
                Word edge[16];
                Block<Format>(src, edge, 4);
                for (Word j = 0; j < rows; ++j)
                    std::copy_n(edge + 4 * j, std::min(4U, width - x), dst + x + j * width);
            }
            dst += rows * width;
        }
    }
}
}  // namespace

std::size_t DxtImageBytes(Word width, Word height, Word format, Word layers) {
    if (!IsDxtFormat(format)) throw std::invalid_argument("unknown DXT format");
    if (!width || !height || !layers) return 0;
    const auto blocks = ((width + 3ULL) / 4) * ((height + 3ULL) / 4);
    const auto bytes = format <= kDxt1Rgba ? 8U : 16U;
    if (blocks > std::numeric_limits<std::size_t>::max() / bytes / layers) throw std::length_error("DXT size overflow");
    return static_cast<std::size_t>(blocks * bytes * layers);
}

void DecodeDxtRgba8(Word width, Word height, Word format, std::span<const std::byte> compressed, std::span<Word> rgba,
                    Word layers) {
    if (compressed.size() != DxtImageBytes(width, height, format, layers))
        throw std::invalid_argument("DXT block count mismatch");
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    if (layers && pixels > (std::numeric_limits<Word>::max() / sizeof(Word)) / layers)
        throw std::length_error("DXT pixel count overflow");
    if (rgba.size() != pixels * layers) throw std::invalid_argument("DXT output size mismatch");
    if (rgba.empty()) return;
    switch (format) {
    case kDxt1Rgb: return Decode<kDxt1Rgb>(width, height, compressed.data(), rgba.data(), layers);
    case kDxt1Rgba: return Decode<kDxt1Rgba>(width, height, compressed.data(), rgba.data(), layers);
    case kDxt3: return Decode<kDxt3>(width, height, compressed.data(), rgba.data(), layers);
    case kDxt5: return Decode<kDxt5>(width, height, compressed.data(), rgba.data(), layers);
    }
}
}  // namespace ogplay::gles
