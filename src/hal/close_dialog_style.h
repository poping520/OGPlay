#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// The close confirmation's look, shared by the hosts that draw it: the launcher's console skin
// (webui/packages/ui-kit/theme.css) on a night-blue card lit by the game icon's colour. Android repeats the palette in
// CloseDialog.java. Colours are 0xRRGGBB.
namespace ogplay::hal::close_dialog {

inline constexpr std::uint32_t kScrim = 0x090c16, kCardTop = 0x1a2136, kCardBottom = 0x121726;
inline constexpr std::uint32_t kInk = 0xf2f4fa, kSoft = 0xc4cadb, kMuted = 0x9ea6bb;
inline constexpr std::uint32_t kYellow = 0xffc21a, kYellowLit = 0xffd04d, kYellowInk = 0x2a2000;
inline constexpr std::uint32_t kDanger = 0xff5a52, kDangerInk = 0x2b0705;
inline constexpr std::uint32_t kKey = 0xf6e9d2, kKeyInk = 0x3a2f22;
inline constexpr std::uint32_t kNeutralGlow = 0x8f97ad;
inline constexpr std::uint32_t kBrandGlow = 0x2f7bff;  // the OGPlay mark, where there is no game icon
inline constexpr float kScrimAlpha = .58F, kGlassAlpha = .09F, kEdgeAlpha = .12F;
inline constexpr float kGlowAlpha = .34F, kGlowMidAlpha = .12F;  // centre and halfway; clear at the rim
inline constexpr float kGlowRadius = .72F;                       // of the card's width

// The dominant colour of RGBA8 pixels at full brightness: the hue with the most vivid pixels. An average over all of
// them would turn a yellow and blue icon green. A grey or empty picture gives a neutral light.
[[nodiscard]] inline std::uint32_t GlowColor(const std::span<const std::uint8_t> rgba) {
    struct Hue {
        double red{}, green{}, blue{}, weight{};
    };

    std::array<Hue, 12> hues{};
    for (std::size_t at = 0; at + 4 <= rgba.size(); at += 4) {
        const double red = rgba[at], green = rgba[at + 1], blue = rgba[at + 2];
        const double high = std::max({red, green, blue});
        const double range = high - std::min({red, green, blue});
        if (range < 24) continue;
        const double sector = high == red     ? (green - blue) / range + 6
                              : high == green ? (blue - red) / range + 2
                                              : (red - green) / range + 4;
        const double weight = range * rgba[at + 3] / 255.0;
        auto& hue = hues[static_cast<std::size_t>(std::lround(sector * 2)) % hues.size()];
        hue.red += red * weight;
        hue.green += green * weight;
        hue.blue += blue * weight;
        hue.weight += weight;
    }
    const Hue& hue = *std::ranges::max_element(hues, {}, &Hue::weight);
    if (hue.weight <= static_cast<double>(rgba.size())) return kNeutralGlow;
    const double peak = std::max({hue.red, hue.green, hue.blue});
    const auto channel = [peak](const double value) {
        return static_cast<std::uint32_t>(std::lround(value / peak * 255));
    };
    return channel(hue.red) << 16 | channel(hue.green) << 8 | channel(hue.blue);
}

// A picture as premultiplied BGRA rows (cairo's ARGB32 and Direct2D's B8G8R8A8), scaled to side x side by averaging the
// pixels each one covers: the running icon arrives several times larger than it is drawn.
[[nodiscard]] inline std::vector<std::uint8_t> PremultipliedBgra(const std::span<const std::uint8_t> rgba,
                                                                 const std::size_t width, const std::size_t height,
                                                                 const std::size_t side) {
    std::vector<std::uint8_t> result(side * side * 4);
    if (width == 0 || height == 0 || rgba.size() < width * height * 4) return result;
    const double step_x = static_cast<double>(width) / static_cast<double>(side);
    const double step_y = static_cast<double>(height) / static_cast<double>(side);
    const auto covered = [](const std::size_t at, const double from, const double to) {
        return std::min(to, static_cast<double>(at + 1)) - std::max(from, static_cast<double>(at));
    };
    for (std::size_t y = 0; y < side; ++y) {
        const double top = static_cast<double>(y) * step_y, bottom = top + step_y;
        for (std::size_t x = 0; x < side; ++x) {
            const double left = static_cast<double>(x) * step_x, right = left + step_x;
            double red{}, green{}, blue{}, alpha{};
            for (auto row = static_cast<std::size_t>(top); row < height && static_cast<double>(row) < bottom; ++row) {
                for (auto column = static_cast<std::size_t>(left);
                     column < width && static_cast<double>(column) < right; ++column) {
                    const auto* pixel = &rgba[(row * width + column) * 4];
                    const double weight = covered(row, top, bottom) * covered(column, left, right) * pixel[3] / 255.0;
                    red += pixel[0] * weight;
                    green += pixel[1] * weight;
                    blue += pixel[2] * weight;
                    alpha += 255.0 * weight;
                }
            }
            const auto channel = [area = step_x * step_y](const double sum) {
                return static_cast<std::uint8_t>(std::clamp(std::lround(sum / area), 0L, 255L));
            };
            auto* out = &result[(y * side + x) * 4];
            out[0] = channel(blue);
            out[1] = channel(green);
            out[2] = channel(red);
            out[3] = channel(alpha);
        }
    }
    return result;
}

// The card on macOS, Windows and Linux, in points (device-independent pixels).
namespace desktop {

inline constexpr float kCardWidth = 404, kMinCardWidth = 300;
inline constexpr float kWindowMargin = 16;  // least gap between the card and the game window's edge
inline constexpr float kPadding = 24, kCardRadius = 24;
inline constexpr float kIconSize = 80;  // the running icon carries its own transparent margin
inline constexpr float kIconInset = 8;  // that margin, taken back so the plate lines up with the text
inline constexpr float kHeader = kIconSize - kIconInset * 2, kHeaderGap = 18, kTextGap = 16, kNameGap = 3;
inline constexpr float kPillsTop = 24, kPillHeight = 46, kPillGap = 12;
inline constexpr float kKeyHeight = 30, kEscKeyWidth = 40, kKeyInset = 8, kKeyGap = 8, kLabelInset = 14;
inline constexpr float kFocusGap = 3;  // between a pill and its two-point focus ring
inline constexpr float kTitleSize = 21, kNameSize = 13, kMessageSize = 14, kMessageLine = 22, kLabelSize = 15;
inline constexpr float kEscSize = 12;
inline constexpr float kShadowOffset = 14;
inline constexpr float kFadeSeconds = .18F, kRiseSeconds = .26F, kRise = 10;

[[nodiscard]] inline float CardWidth(const float window_width) {
    return std::clamp(window_width - kWindowMargin * 2, kMinCardWidth, kCardWidth);
}

[[nodiscard]] inline float CardHeight(const float message_height) {
    return kPadding * 2 + kHeader + kHeaderGap + message_height + kPillsTop + kPillHeight;
}

// A window smaller than the least card shrinks the whole card.
[[nodiscard]] inline float CardScale(const float window_width, const float window_height, const float card_width,
                                     const float card_height) {
    return std::clamp(
        std::min((window_width - kWindowMargin * 2) / card_width, (window_height - kWindowMargin * 2) / card_height),
        .4F, 1.0F);
}

// The card's soft shadow for hosts without a blur: rounded rectangles grown by `spread` and filled over one another,
// widest first, add up to a Gaussian edge.
struct ShadowStep {
    float spread{};
    float alpha{};
};

inline constexpr float kShadowSpread = 44;
inline constexpr float kShadowMargin = kShadowSpread + kShadowOffset + 2;  // transparent border that holds it

[[nodiscard]] inline std::array<ShadowStep, 31> ShadowSteps() {
    std::array<ShadowStep, 31> steps{};
    float covered = 0;
    float spread = kShadowSpread;
    for (auto& step : steps) {
        const float wanted = .3F * std::erfc(spread / (22.0F * 1.41421356F));  // half of the shadow's .6 opacity
        step = {spread, (wanted - covered) / (1.0F - covered)};
        covered = wanted;
        spread -= 2;
    }
    return steps;
}

}  // namespace desktop

}  // namespace ogplay::hal::close_dialog
