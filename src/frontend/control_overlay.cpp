#include "ogplay/frontend/control_overlay.h"
#include "ogplay/frontend/host_shortcuts.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/host_text.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#define STB_TRUETYPE_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>

namespace ogplay::frontend {
namespace {

using Color = std::array<std::uint8_t, 3>;
constexpr Color kZone{124, 156, 255};
constexpr Color kShade{0, 0, 0};
// The launcher's console skin (webui/packages/ui-kit/theme.css), as in the close dialog: cream key badges and light
// text on night blue, yellow for the key that matters now.
constexpr Color kNight{18, 23, 38}, kInk{242, 244, 250};
constexpr Color kKey{246, 233, 210}, kKeyInk{58, 47, 34};
constexpr Color kYellow{255, 194, 26}, kYellowInk{42, 32, 0};

struct Canvas final {
    std::span<std::uint8_t> pixels;
    std::uint32_t width, height;
    std::uint32_t origin_x{}, origin_y{};
    bool transparent{};

    void Blend(const std::int64_t x, const std::int64_t y, const Color color, const std::uint8_t alpha) const {
        const auto local_x = x - origin_x, local_y = y - origin_y;
        if (local_x < 0 || local_y < 0 || local_x >= width || local_y >= height) return;
        const auto offset = (static_cast<std::size_t>(local_y) * width + static_cast<std::size_t>(local_x)) * 4U;
        if (transparent)
            pixels[offset + 3] = static_cast<std::uint8_t>(
                alpha + (static_cast<unsigned>(pixels[offset + 3]) * (255U - alpha) + 127U) / 255U);
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const auto mixed = static_cast<unsigned>(pixels[offset + channel]) * (255U - alpha) +
                               static_cast<unsigned>(color[channel]) * alpha + 127U;
            pixels[offset + channel] = static_cast<std::uint8_t>(mixed / 255U);
        }
    }
};

// An anti-aliased rounded rectangle; positions are pixel edges.
void Plate(const Canvas& canvas, const float left, const float top, const float width, const float height,
           const float radius, const Color color, const std::uint8_t alpha) {
    const auto x0 = std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(left)));
    const auto y0 = std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(top)));
    const auto x1 = std::min<std::int64_t>(canvas.width, static_cast<std::int64_t>(std::ceil(left + width)));
    const auto y1 = std::min<std::int64_t>(canvas.height, static_cast<std::int64_t>(std::ceil(top + height)));
    for (auto y = y0; y < y1; ++y)
        for (auto x = x0; x < x1; ++x) {
            const float px = static_cast<float>(x) + 0.5F - left, py = static_cast<float>(y) + 0.5F - top;
            const float dx = std::max({radius - px, px - (width - radius), 0.0F});
            const float dy = std::max({radius - py, py - (height - radius), 0.0F});
            const float coverage = std::clamp(radius - std::hypot(dx, dy) + 0.5F, 0.0F, 1.0F);
            if (coverage > 0)
                canvas.Blend(x, y, color, static_cast<std::uint8_t>(std::lround(coverage * static_cast<float>(alpha))));
        }
}

// Every length of the hints derives from the text size.
struct HintFace final {
    float size;
    std::string_view language;

    [[nodiscard]] float KeyHeight() const { return size * 1.6F; }

    [[nodiscard]] hal::TextMask Set(const std::string_view text, const hal::TextWeight weight) const {
        return hal::RasterizeHostText(text, size, weight, language);
    }
};

// Centred by the capitals' height, which suits CJK too.
void Write(const Canvas& canvas, const hal::TextMask& text, const float left, const float center_y, const float size,
           const Color color) {
    const auto x0 = static_cast<std::int64_t>(std::lround(left)) - text.origin;
    const auto y0 = static_cast<std::int64_t>(std::lround(center_y + size * 0.35F)) - text.baseline;
    for (std::uint32_t row = 0; row < text.height; ++row)
        for (std::uint32_t column = 0; column < text.width; ++column)
            if (const auto coverage = text.coverage[static_cast<std::size_t>(row) * text.width + column]; coverage != 0)
                canvas.Blend(x0 + column, y0 + row, color, coverage);
}

// A key badge: a single letter makes a circle.
struct Badge final {
    hal::TextMask text;
    float width{};

    Badge(const HintFace& face, const std::string_view key)
        : text(face.Set(key, hal::TextWeight::heavy)),
          width(std::max(face.KeyHeight(), text.advance + face.size * 0.9F)) {}

    void Draw(const Canvas& canvas, const HintFace& face, const float left, const float center_y,
              const bool accent) const {
        const float height = face.KeyHeight();
        Plate(canvas, left, center_y - height / 2.0F, width, height, height / 2.0F, accent ? kYellow : kKey, 255);
        Write(canvas, text, left + (width - text.advance) / 2.0F, center_y, face.size, accent ? kYellowInk : kKeyInk);
    }
};

// The keys of one zone side by side, centred on a point and kept inside the frame.
void Badges(const Canvas& canvas, const HintFace& face, const std::span<const std::string> keys, const float center_x,
            const float center_y) {
    if (keys.empty()) return;
    const float gap = face.size * 0.25F, half_height = face.KeyHeight() / 2.0F;
    std::vector<Badge> badges;
    float width = -gap;
    for (const auto& key : keys)
        width += badges.emplace_back(face, key).width + gap;
    const auto inside = [](const float center, const float half, const std::uint32_t extent) {
        return std::clamp(center, half, std::max(half, static_cast<float>(extent) - half));
    };
    float left = inside(center_x, width / 2.0F, canvas.width) - width / 2.0F;
    const float middle = inside(center_y, half_height, canvas.height);
    for (const auto& badge : badges) {
        badge.Draw(canvas, face, left, middle, false);
        left += badge.width + gap;
    }
}

// Keys and what they do, on the banner.
struct BannerItem final {
    std::vector<std::string> keys;
    std::string text;
    bool accent{};
};

// Night-blue pills from the top left corner down, wrapped where the next item would pass `right`. Returns the bottom.
float Banner(const Canvas& canvas, const HintFace& face, const std::span<const BannerItem> items, const float left,
             const float top, const float right) {
    const float size = face.size, key_gap = size * 0.25F, text_gap = size * 0.45F, item_gap = size * 1.1F;
    const float pad = size * 0.35F, end_pad = size * 0.9F, height = face.KeyHeight() + 2.0F * pad;

    struct Set final {
        std::vector<Badge> badges;
        hal::TextMask text;
        float width{};
        bool accent{};
    };

    std::vector<Set> row;
    float row_width = 0, y = top;
    const auto flush = [&] {
        if (row.empty()) return;
        const float lead = row.front().badges.empty() ? end_pad : pad;
        Plate(canvas, left, y, lead + row_width + end_pad, height, height / 2.0F, kNight, 200);
        float x = left + lead;
        for (const auto& item : row) {
            float pen = x;
            for (const auto& badge : item.badges) {
                badge.Draw(canvas, face, pen, y + height / 2.0F, item.accent);
                pen += badge.width + key_gap;
            }
            if (!item.badges.empty()) pen += text_gap - key_gap;
            Write(canvas, item.text, pen, y + height / 2.0F, size, kInk);
            x += item.width + item_gap;
        }
        y += height + size * 0.4F;
        row.clear();
        row_width = 0;
    };
    for (const auto& item : items) {
        Set set{.badges = {}, .text = face.Set(item.text, hal::TextWeight::semibold), .accent = item.accent};
        for (const auto& key : item.keys)
            set.width += set.badges.emplace_back(face, key).width + key_gap;
        if (!item.keys.empty()) set.width += text_gap - key_gap;
        set.width += set.text.advance;
        if (!row.empty() && left + pad + row_width + item_gap + set.width + end_pad > right) flush();
        row_width += (row.empty() ? 0.0F : item_gap) + set.width;
        row.push_back(std::move(set));
    }
    flush();
    return y;
}

// The frame-rate counter is set in SN Pro SemiBold (the rounded face the launcher uses where SF Pro Rounded is not
// available), embedded as a digits-only subset. Glyphs are rasterized once per size as signed distance fields, which
// give both the anti-aliased figure and its outline.
constexpr unsigned char kCounterFont[] = {
#include "counter_font.inc"
};
constexpr std::string_view kCounterCharacters = "0123456789-";
// Lime figures with a dark outline on a dark pill stay readable over bright, white or busy game art.
constexpr Color kCounterText{163, 230, 53};

[[nodiscard]] const stbtt_fontinfo* CounterFont() {
    static const auto font = [] {
        std::optional<stbtt_fontinfo> info{stbtt_fontinfo{}};
        if (stbtt_InitFont(&*info, kCounterFont, stbtt_GetFontOffsetForIndex(kCounterFont, 0)) == 0) info.reset();
        return info;
    }();
    return font ? &*font : nullptr;
}

struct CounterGlyph final {
    std::int32_t width{}, height{}, x_offset{}, y_offset{};
    float advance{};
    std::vector<std::uint8_t> field;  // 128 on the edge, larger inside
};

// Every size derives from the figure height: about 1/30 of the frame's short side, at least 12 pixels.
struct CounterFace final {
    std::int64_t text_height{};
    float cell{};      // tabular advance: the widest figure (SN Pro's 3 and 9 are a little narrower)
    float ascent{};    // baseline below the top of the figures
    float outline{};   // pixels of dark edge around each figure
    float field_scale{};
    std::array<CounterGlyph, kCounterCharacters.size()> glyphs;
};

[[nodiscard]] const CounterFace* Face(const std::int64_t text_height) {
    thread_local std::optional<CounterFace> cached;
    if (cached && cached->text_height == text_height) return &*cached;
    const auto* font = CounterFont();
    if (font == nullptr) return nullptr;
    int x0{}, y0{}, x1{}, y1{};
    if (stbtt_GetCodepointBox(font, '0', &x0, &y0, &x1, &y1) == 0 || y1 <= y0) return nullptr;
    CounterFace face;
    face.text_height = text_height;
    const float scale = static_cast<float>(text_height) / static_cast<float>(y1 - y0);
    face.ascent = static_cast<float>(y1) * scale;
    face.outline = std::max(1.0F, static_cast<float>(text_height) * 0.08F);
    const int padding = static_cast<int>(std::ceil(face.outline)) + 2;
    face.field_scale = 127.0F / static_cast<float>(padding);
    for (std::size_t index = 0; index < kCounterCharacters.size(); ++index) {
        const int code = kCounterCharacters[index];
        auto& glyph = face.glyphs[index];
        int advance{}, bearing{};
        stbtt_GetCodepointHMetrics(font, code, &advance, &bearing);
        glyph.advance = static_cast<float>(advance) * scale;
        if (code != '-') face.cell = std::max(face.cell, glyph.advance);
        auto* field = stbtt_GetCodepointSDF(font, scale, code, padding, 128, face.field_scale, &glyph.width,
                                            &glyph.height, &glyph.x_offset, &glyph.y_offset);
        if (field != nullptr) {
            glyph.field.assign(field, field + static_cast<std::ptrdiff_t>(glyph.width) * glyph.height);
            stbtt_FreeSDF(field, nullptr);
        }
    }
    cached = std::move(face);
    return &*cached;
}

struct CounterLayout final {
    const CounterFace* face;
    std::int64_t text_width, text_height, pad_x, pad_y, inset;
};

// Rounded phone corners and cutouts clip a few percent of the short side.
[[nodiscard]] std::int64_t ScreenInset(const std::uint32_t width, const std::uint32_t height) {
    return std::max<std::int64_t>(4, static_cast<std::int64_t>(std::min(width, height)) / 30);
}

[[nodiscard]] CounterLayout Layout(const std::uint32_t width, const std::uint32_t height, const std::string_view text) {
    const auto short_side = static_cast<std::int64_t>(std::min(width, height));
    const auto text_height = std::max<std::int64_t>(12, short_side / 30);
    const auto* face = Face(text_height);
    float text_width{};
    if (face != nullptr)
        for (const char character : text) {
            const auto at = kCounterCharacters.find(character);
            text_width += at == std::string_view::npos ? 0.0F
                          : character == '-'           ? face->glyphs[at].advance
                                                       : face->cell;
        }
    return {face,
            std::lround(text_width),
            text_height,
            std::lround(static_cast<float>(text_height) * 0.55F),
            std::lround(static_cast<float>(text_height) * 0.35F),
            ScreenInset(width, height)};
}

void Zone(const Canvas& canvas, const input::ResolvedZoneView& zone, const float stroke) {
    const auto left = static_cast<std::int64_t>(std::floor(zone.center_x - zone.half_width));
    const auto right = static_cast<std::int64_t>(std::ceil(zone.center_x + zone.half_width));
    const auto top = static_cast<std::int64_t>(std::floor(zone.center_y - zone.half_height));
    const auto bottom = static_cast<std::int64_t>(std::ceil(zone.center_y + zone.half_height));
    for (auto y = std::max<std::int64_t>(top, 0); y < std::min<std::int64_t>(bottom, static_cast<std::int64_t>(canvas.height)); ++y) {
        for (auto x = std::max<std::int64_t>(left, 0); x < std::min<std::int64_t>(right, static_cast<std::int64_t>(canvas.width)); ++x) {
            const float dx = static_cast<float>(x) + 0.5F - zone.center_x;
            const float dy = static_cast<float>(y) + 0.5F - zone.center_y;
            float inside{};  // distance to the edge, positive inside
            if (zone.circle) {
                inside = zone.half_width - std::hypot(dx, dy);
            } else {
                inside = std::min(zone.half_width - std::abs(dx), zone.half_height - std::abs(dy));
            }
            const float edge = std::clamp(inside + 0.5F, 0.0F, 1.0F);
            if (edge <= 0) continue;
            const float outline = std::clamp(stroke - inside + 0.5F, 0.0F, 1.0F);
            canvas.Blend(x, y, kZone, static_cast<std::uint8_t>(std::lround(edge * (56.0F + 164.0F * outline))));
        }
    }
}

// A swipe from its start zone's center to where its finger lifts, with an arrowhead at that end, or
// at both ends when it is two-way.
void Arrow(const Canvas& canvas, const float x0, const float y0, const float x1, const float y1, const float stroke,
           const bool two_way) {
    const float length = std::hypot(x1 - x0, y1 - y0);
    if (length <= 0) return;
    const float ux = (x1 - x0) / length, uy = (y1 - y0) / length;
    const float head = std::min(length, stroke * 5.0F), wing = head * 0.6F;
    using Segment = std::array<float, 4>;
    std::vector<Segment> segments{{x0, y0, x1, y1}};
    const auto tip = [&](const float x, const float y, const float back) {
        const float base_x = x + ux * back, base_y = y + uy * back;
        segments.push_back({base_x - uy * wing, base_y + ux * wing, x, y});
        segments.push_back({base_x + uy * wing, base_y - ux * wing, x, y});
    };
    tip(x1, y1, -head);
    if (two_way) tip(x0, y0, head);
    const auto distance = [](const Segment& s, const float x, const float y) {
        const float dx = s[2] - s[0], dy = s[3] - s[1];
        const float along = std::clamp(((x - s[0]) * dx + (y - s[1]) * dy) / (dx * dx + dy * dy), 0.0F, 1.0F);
        return std::hypot(x - s[0] - along * dx, y - s[1] - along * dy);
    };
    const float half = stroke / 2.0F, edge = half + 1.0F, reach = edge + wing + 1.0F;
    const auto low = [&](const float a, const float b) {
        return std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(std::min(a, b) - reach)));
    };
    const auto high = [&](const float a, const float b, const std::uint32_t extent) {
        return std::min<std::int64_t>(extent, static_cast<std::int64_t>(std::ceil(std::max(a, b) + reach)));
    };
    for (auto y = low(y0, y1); y < high(y0, y1, canvas.height); ++y) {
        for (auto x = low(x0, x1); x < high(x0, x1, canvas.width); ++x) {
            const float px = static_cast<float>(x) + 0.5F, py = static_cast<float>(y) + 0.5F;
            float nearest = edge + 1.0F;
            for (const auto& segment : segments)
                nearest = std::min(nearest, distance(segment, px, py));
            if (nearest <= half)
                canvas.Blend(x, y, kZone, 235);
            else if (nearest <= edge)
                canvas.Blend(x, y, kShade, 150);
        }
    }
}

}  // namespace

std::string HintLabel(const input::InputSource& source, const HintWords& words) {
    const auto text = input::FormatInputSource(source);
    const auto name = std::string_view(text).substr(text.find(':') + 1);
    const auto word = [](const std::string_view first, const std::string_view second) {
        return std::string(first) + std::string(second);
    };
    if (source.kind == input::SourceKind::mouse_motion) return std::string(words.mouse);
    if (source.kind == input::SourceKind::wheel) return word(words.wheel, source.code > 0 ? "↑" : "↓");
    if (source.kind == input::SourceKind::mouse_button) {
        if (name == "left") return std::string(words.mouse_left);
        if (name == "right") return std::string(words.mouse_right);
        if (name == "middle") return std::string(words.mouse_middle);
        return word(words.mouse_side, name == "x1" ? " 1" : " 2");
    }
    if (name == "space") return std::string(words.space);

    // Apple keyboards and their system fonts carry signs for these keys; elsewhere the caps are lettered.
    struct Cap final {
        std::string_view name, apple, other;
    };

    static constexpr auto kCaps = std::to_array<Cap>({
        {"up", "↑", "↑"},
        {"down", "↓", "↓"},
        {"left", "←", "←"},
        {"right", "→", "→"},
        {"left_shift", "⇧", "Shift"},
        {"right_shift", "R⇧", "R Shift"},
        {"left_ctrl", "⌃", "Ctrl"},
        {"right_ctrl", "R⌃", "R Ctrl"},
        {"left_alt", "⌥", "Alt"},
        {"right_alt", "R⌥", "R Alt"},
        {"caps_lock", "⇪", "Caps"},
        {"enter", "⏎", "Enter"},
        {"backspace", "⌫", "Bksp"},
        {"tab", "Tab", "Tab"},
        {"escape", "Esc", "Esc"},
        {"page_up", "PgUp", "PgUp"},
        {"page_down", "PgDn", "PgDn"},
        {"home", "Home", "Home"},
        {"end", "End", "End"},
        {"insert", "Ins", "Ins"},
        {"delete", "Del", "Del"},
        {"minus", "-", "-"},
        {"equals", "=", "="},
        {"left_bracket", "[", "["},
        {"right_bracket", "]", "]"},
        {"backslash", "\\", "\\"},
        {"semicolon", ";", ";"},
        {"apostrophe", "'", "'"},
        {"grave", "~", "~"},
        {"comma", ",", ","},
        {"period", ".", "."},
        {"slash", "/", "/"},
    });
    const bool apple = hal::HostPlatformName() == "Darwin";
    for (const auto& cap : kCaps)
        if (cap.name == name) return std::string(apple ? cap.apple : cap.other);
    std::string upper(name);
    std::ranges::transform(upper, upper.begin(),
                           [](const char c) { return static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c); });
    return upper;
}

std::optional<PointerHint> PointerHintFor(const input::ControlMapper& mapper, const HintWords& words) {
    if (!mapper.LookActive()) return std::nullopt;
    PointerHint hint;
    for (const auto& source : mapper.LockSources())
        hint.keys.push_back(HintLabel(source, words));
    hint.locked = mapper.WantsRelativePointer();
    return hint;
}

static std::vector<BannerItem> BannerItems(const HintWords& words, const std::string_view mode) {
    std::vector<BannerItem> items{{{"F1"}, std::string(words.hide)}, {{"F2"}, std::string(words.key_settings)}};
    if (const auto shortcut = GameFullscreenShortcut(); shortcut != FullscreenShortcut::none)
        items.push_back({{shortcut == FullscreenShortcut::f11 ? "F11" : "⌃⌘F"}, std::string(words.fullscreen)});
    if (mode != input::kDefaultMode) items.push_back({{}, std::string(words.mode) + " " + std::string(mode)});
    return items;
}

static void PaintControlHints(const Canvas& canvas, const std::span<const input::ControlHint> hints,
                              const HintWords& words, const std::string_view mode,
                              const std::optional<PointerHint>& pointer, const std::optional<ScreenCorner> counter) {
    const auto short_side = static_cast<float>(std::min(canvas.width, canvas.height));
    const HintFace face{std::max(12.0F, std::round(short_side / 36.0F)), words.language};
    const float stroke = std::max(1.5F, short_side / 270.0F);
    for (const auto& hint : hints)
        Zone(canvas, hint.zone, stroke);
    for (const auto& hint : hints) {
        if (hint.swipe)
            Arrow(canvas, hint.zone.center_x, hint.zone.center_y, hint.zone.center_x + hint.swipe_x,
                  hint.zone.center_y + hint.swipe_y, stroke, hint.sources.size() == 2);
    }
    for (const auto& hint : hints) {
        const auto& zone = hint.zone;
        std::vector<std::string> keys;
        for (const auto& source : hint.sources)
            keys.push_back(HintLabel(source, words));
        if (hint.swipe) {
            // Each key sits just past the arrowhead it swipes to.
            const float length = std::hypot(hint.swipe_x, hint.swipe_y);
            const float past = length > 0 ? 1.0F + (face.KeyHeight() / 2.0F + face.size * 0.5F) / length : 1.0F;
            for (std::size_t i = 0; i < keys.size(); ++i) {
                const float along = i == 0 ? past : 1.0F - past;
                Badges(canvas, face, std::span(keys).subspan(i, 1), zone.center_x + hint.swipe_x * along,
                       zone.center_y + hint.swipe_y * along);
            }
        } else if (hint.stick && keys.size() == 4) {
            constexpr std::array<std::pair<float, float>, 4> kDirections{
                {{0.0F, -1.0F}, {-1.0F, 0.0F}, {0.0F, 1.0F}, {1.0F, 0.0F}}};
            for (std::size_t i = 0; i < 4; ++i)
                Badges(canvas, face, std::span(keys).subspan(i, 1),
                       zone.center_x + kDirections[i].first * zone.half_width * 0.62F,
                       zone.center_y + kDirections[i].second * zone.half_height * 0.62F);
        } else {
            Badges(canvas, face, keys, zone.center_x, zone.center_y);
        }
    }
    // The banner keeps clear of a counter in either top corner; "000" stands for any rate.
    const auto inset = static_cast<float>(ScreenInset(canvas.width, canvas.height));
    float top = inset, right = static_cast<float>(canvas.width) - inset;
    if (counter == ScreenCorner::top_left || counter == ScreenCorner::top_right) {
        const auto area = FrameRateArea(canvas.width, canvas.height, "000", *counter);
        if (counter == ScreenCorner::top_left)
            top = static_cast<float>(area.y + area.height) + face.size * 0.4F;
        else if (area.width != 0)
            right = static_cast<float>(area.x) - face.size * 0.5F;
    }
    top = Banner(canvas, face, BannerItems(words, mode), inset, top, right);
    if (pointer) {
        const BannerItem item{pointer->keys,
                              std::string(pointer->keys.empty() ? words.no_lock_key
                                          : pointer->locked     ? words.free_mouse
                                                                : words.lock_mouse),
                              true};
        Banner(canvas, face, std::span(&item, 1), inset, top, right);
    }
}

std::string FrameRateText(const std::optional<double> fps) {
    if (!fps.has_value() || !std::isfinite(*fps) || *fps < 0) return "--";
    return std::to_string(std::lround(std::min(*fps, 9999.0)));
}

OverlayArea FrameRateArea(const std::uint32_t width, const std::uint32_t height, const std::string_view text,
                          const ScreenCorner corner) {
    const auto layout = Layout(width, height, text);
    const auto plate_width = layout.text_width + 2 * layout.pad_x;
    const auto plate_height = layout.text_height + 2 * layout.pad_y;
    if (layout.face == nullptr || layout.text_width == 0 || plate_width + 2 * layout.inset > width ||
        plate_height + 2 * layout.inset > height)
        return {};
    const bool right = corner == ScreenCorner::top_right || corner == ScreenCorner::bottom_right;
    const bool bottom = corner == ScreenCorner::bottom_left || corner == ScreenCorner::bottom_right;
    return {static_cast<std::uint32_t>(right ? width - layout.inset - plate_width : layout.inset),
            static_cast<std::uint32_t>(bottom ? height - layout.inset - plate_height : layout.inset),
            static_cast<std::uint32_t>(plate_width), static_cast<std::uint32_t>(plate_height)};
}

static void PaintFrameRate(const Canvas& canvas, const std::uint32_t width, const std::uint32_t height,
                           const std::string_view text, const ScreenCorner corner) {
    const auto area = FrameRateArea(width, height, text, corner);
    if (area.width == 0) return;
    const auto layout = Layout(width, height, text);
    const auto& face = *layout.face;
    // A translucent pill with anti-aliased ends.
    const float radius = static_cast<float>(std::min(area.width, area.height)) / 2.0F;
    for (std::uint32_t row = 0; row < area.height; ++row)
        for (std::uint32_t column = 0; column < area.width; ++column) {
            const float px = static_cast<float>(column) + 0.5F, py = static_cast<float>(row) + 0.5F;
            const float cx = std::clamp(px, radius, static_cast<float>(area.width) - radius);
            const float coverage = std::clamp(radius - std::hypot(px - cx, py - radius) + 0.5F, 0.0F, 1.0F);
            if (coverage > 0)
                canvas.Blend(area.x + column, area.y + row, kShade, static_cast<std::uint8_t>(std::lround(coverage * 190.0F)));
        }
    // Figures sit centred in equal cells; everything stays inside the plate so SavedArea covers it.
    const auto right = static_cast<std::int64_t>(area.x + area.width), bottom = static_cast<std::int64_t>(area.y + area.height);
    const float baseline = static_cast<float>(area.y + layout.pad_y) + face.ascent;
    float pen = static_cast<float>(area.x + layout.pad_x);
    for (const char character : text) {
        const auto at = kCounterCharacters.find(character);
        if (at == std::string_view::npos) continue;
        const auto& glyph = face.glyphs[at];
        const float cell = character == '-' ? glyph.advance : face.cell;
        const auto left = static_cast<std::int64_t>(std::lround(pen + (cell - glyph.advance) / 2.0F)) + glyph.x_offset;
        const auto top = static_cast<std::int64_t>(std::lround(baseline)) + glyph.y_offset;
        pen += cell;
        for (std::int32_t row = 0; row < glyph.height; ++row)
            for (std::int32_t column = 0; column < glyph.width; ++column) {
                const auto x = left + column, y = top + row;
                if (x < static_cast<std::int64_t>(area.x) || x >= right || y < static_cast<std::int64_t>(area.y) || y >= bottom)
                    continue;
                const float distance =
                    (static_cast<float>(glyph.field[static_cast<std::size_t>(row * glyph.width + column)]) - 128.0F) /
                    face.field_scale;  // pixels, positive inside the figure
                const float outline = std::clamp(distance + face.outline + 0.5F, 0.0F, 1.0F);
                if (outline <= 0) continue;
                canvas.Blend(x, y, kShade, static_cast<std::uint8_t>(std::lround(outline * 200.0F)));
                const float coverage = std::clamp(distance + 0.5F, 0.0F, 1.0F);
                if (coverage > 0)
                    canvas.Blend(x, y, kCounterText, static_cast<std::uint8_t>(std::lround(coverage * 255.0F)));
            }
    }
}

void DrawFrameRate(const std::span<std::uint8_t> rgba8, const std::uint32_t width, const std::uint32_t height,
                   const std::string_view text, const ScreenCorner corner) {
    if (rgba8.size() < static_cast<std::size_t>(width) * height * 4) return;
    PaintFrameRate({rgba8, width, height}, width, height, text, corner);
}

gles::PresentationOverlay FrameRateTexture(std::uint32_t width, std::uint32_t height, std::string_view text,
                                           ScreenCorner corner, std::uint64_t generation) {
    const auto area = FrameRateArea(width, height, text, corner);
    gles::PresentationOverlay result{{area.x, area.y, area.width, area.height},
                                     std::vector<std::uint8_t>(static_cast<std::size_t>(area.width) * area.height * 4),
                                     generation};
    PaintFrameRate({result.rgba8, area.width, area.height, area.x, area.y, true}, width, height, text, corner);
    return result;
}

gles::PresentationOverlay ControlHintsTexture(const std::uint32_t frame_width, const std::uint32_t frame_height,
                                              const std::uint32_t width, const std::uint32_t height,
                                              const std::span<const input::ControlHint> hints, const HintWords& words,
                                              const std::string_view mode, const std::optional<PointerHint>& pointer,
                                              const std::optional<ScreenCorner> counter) {
    gles::PresentationOverlay result{.area = {0, 0, frame_width, frame_height},
                                     .rgba8 = std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 4),
                                     .width = width,
                                     .height = height};
    if (result.rgba8.empty() || frame_width == 0 || frame_height == 0) return result;
    const float scale_x = static_cast<float>(width) / static_cast<float>(frame_width);
    const float scale_y = static_cast<float>(height) / static_cast<float>(frame_height);
    std::vector<input::ControlHint> scaled(hints.begin(), hints.end());
    for (auto& hint : scaled) {
        hint.zone.center_x *= scale_x;
        hint.zone.half_width *= scale_x;
        hint.swipe_x *= scale_x;
        hint.zone.center_y *= scale_y;
        hint.zone.half_height *= scale_y;
        hint.swipe_y *= scale_y;
    }
    PaintControlHints({result.rgba8, width, height, 0, 0, true}, scaled, words, mode, pointer, counter);
    return result;
}

void AddFrameRate(gles::PresentationOverlay& hints, const std::string_view text, const ScreenCorner corner) {
    PaintFrameRate({hints.rgba8, hints.width, hints.height, 0, 0, true}, hints.width, hints.height, text, corner);
}

void SavedArea::Save(const std::span<const std::uint8_t> rgba8, const std::uint32_t width, const OverlayArea area) {
    const auto end = (static_cast<std::size_t>(area.y) + area.height) * width * 4U;
    area_ = area.width != 0 && area.height != 0 && area.x + area.width <= width && end <= rgba8.size()
                ? area
                : OverlayArea{};
    const auto row_bytes = static_cast<std::size_t>(area_.width) * 4U;
    pixels_.resize(row_bytes * area_.height);
    for (std::uint32_t row = 0; row < area_.height; ++row)
        std::memcpy(pixels_.data() + row * row_bytes,
                    rgba8.data() + ((static_cast<std::size_t>(area_.y) + row) * width + area_.x) * 4U, row_bytes);
}

void SavedArea::Restore(const std::span<std::uint8_t> rgba8, const std::uint32_t width) const {
    const auto row_bytes = static_cast<std::size_t>(area_.width) * 4U;
    for (std::uint32_t row = 0; row < area_.height; ++row)
        std::memcpy(rgba8.data() + ((static_cast<std::size_t>(area_.y) + row) * width + area_.x) * 4U,
                    pixels_.data() + row * row_bytes, row_bytes);
}

}  // namespace ogplay::frontend
