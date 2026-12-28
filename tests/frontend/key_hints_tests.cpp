#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ogplay/frontend/control_overlay.h"
#include "ogplay/frontend/host_shortcuts.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/host_text.h"

namespace {

using namespace ogplay;
using frontend::HostShortcut;

hal::InputEvent Key(const std::int32_t code, const bool pressed, const std::uint32_t modifiers = 0,
                    const bool repeat = false) {
    hal::InputEvent event{.type = hal::InputEventType::key, .code = code};
    event.pressed = pressed;
    event.repeat = repeat;
    event.key_modifiers = modifiers;
    return event;
}

constexpr std::int32_t kF1 = 58, kF2 = 59, kS = 22, kW = 26, kLeftCtrl = 224, kLeftMeta = 227;
constexpr auto kCtrl = static_cast<std::uint32_t>(hal::KeyModifier::left_control);
constexpr auto kCmd = static_cast<std::uint32_t>(hal::KeyModifier::left_meta);
constexpr frontend::HintWords kWords{.language = "zh-CN",
                                     .hide = "隐藏提示",
                                     .key_settings = "按键设置",
                                     .fullscreen = "全屏",
                                     .lock_mouse = "锁定鼠标",
                                     .free_mouse = "放开鼠标",
                                     .no_lock_key = "未设置鼠标锁定键",
                                     .mode = "模式",
                                     .space = "空格",
                                     .mouse = "鼠标",
                                     .mouse_left = "左键",
                                     .mouse_right = "右键",
                                     .mouse_middle = "中键",
                                     .mouse_side = "侧键",
                                     .wheel = "滚轮"};

}  // namespace

TEST_CASE("INP-4 F1 and F2 are host shortcuts and never reach the guest") {
    frontend::HostShortcutFilter filter;
    auto decision = filter.Filter(Key(kF1, true));
    CHECK(decision.consumed);
    CHECK(decision.shortcut == HostShortcut::toggle_hints);
    decision = filter.Filter(Key(kF1, true, 0, true));
    CHECK(decision.consumed);
    CHECK(decision.shortcut == HostShortcut::none);  // auto-repeat does not toggle again
    CHECK(filter.Filter(Key(kF1, false)).consumed);
    decision = filter.Filter(Key(kF2, true));
    CHECK(decision.shortcut == HostShortcut::open_key_editor);
    CHECK(filter.Filter(Key(kF2, false)).consumed);
    CHECK_FALSE(filter.Filter(Key(60, true)).consumed);  // F3 is an ordinary key again
    CHECK_FALSE(filter.Filter(Key(60, false)).consumed);
    CHECK_FALSE(filter.Filter(Key(kW, true)).consumed);
    CHECK_FALSE(filter.Filter(Key(kW, false)).consumed);
    CHECK_FALSE(filter.Filter({.type = hal::InputEventType::pointer_button, .code = 0, .pressed = true}).consumed);
}

TEST_CASE("game fullscreen shortcuts reserve F11 only on Windows and Linux") {
    constexpr std::int32_t kF11 = 68;
    frontend::HostShortcutFilter filter;
    const bool reserve = hal::HostPlatformName() == "Windows" || hal::HostPlatformName() == "Linux";
    CHECK((frontend::GameFullscreenShortcut() == frontend::FullscreenShortcut::f11) == reserve);
    for (int press = 0; press < 2; ++press) {
        const auto down = filter.Filter(Key(kF11, true));
        CHECK(down.consumed == reserve);
        CHECK(down.shortcut == (reserve ? HostShortcut::toggle_fullscreen : HostShortcut::none));
        const auto repeat = filter.Filter(Key(kF11, true, 0, true));
        CHECK(repeat.consumed == reserve);
        CHECK(repeat.shortcut == HostShortcut::none);
        const auto up = filter.Filter(Key(kF11, false));
        CHECK(up.consumed == reserve);
        CHECK(up.shortcut == HostShortcut::none);
    }
    CHECK(filter.Filter(Key(kF11, true, kCtrl)).shortcut == HostShortcut::none);
    CHECK(filter.Filter(Key(kF11, false)).consumed);
}

TEST_CASE("INP-4 Ctrl and Cmd chords stay on the host whatever the release order") {
    frontend::HostShortcutFilter filter;
    // Ctrl alone is an ordinary key; the chord key is the host's from press to release.
    CHECK_FALSE(filter.Filter(Key(kLeftCtrl, true, kCtrl)).consumed);
    CHECK(filter.Filter(Key(kS, true, kCtrl)).consumed);
    CHECK_FALSE(filter.Filter(Key(kLeftCtrl, false)).consumed);  // modifier released first
    CHECK(filter.Filter(Key(kS, true, 0, true)).consumed);       // repeats follow the press
    CHECK(filter.Filter(Key(kS, false)).consumed);
    CHECK_FALSE(filter.Filter(Key(kS, true)).consumed);           // a fresh press is the guest's
    // A guest key keeps its repeat and release when Ctrl joins later.
    CHECK_FALSE(filter.Filter(Key(kS, true, kCtrl, true)).consumed);
    CHECK_FALSE(filter.Filter(Key(kS, false, kCtrl)).consumed);
    // Cmd/Win itself and Cmd chords belong to the host.
    CHECK(filter.Filter(Key(kLeftMeta, true, kCmd)).consumed);
    CHECK(filter.Filter(Key(kW, true, kCmd)).consumed);
    CHECK(filter.Filter(Key(kLeftMeta, false)).consumed);
    CHECK(filter.Filter(Key(kW, false)).consumed);
    // A reset forgets held host keys.
    CHECK(filter.Filter(Key(kF1, true)).consumed);
    filter.Reset();
    CHECK_FALSE(filter.Filter(Key(kF1, false)).consumed);
}

TEST_CASE("host text input keeps text keys and Return on the soft keyboard path") {
    using frontend::HostTextKey;
    constexpr std::int32_t kA = 4, kReturn = 40, kBackspace = 42;
    const auto text = [](const hal::InputEventType type, const char* value) {
        hal::InputEvent event{.type = type};
        event.text = value;
        return event;
    };
    frontend::HostTextKeyFilter filter;
    // SDL sends the raw key right before the text it produced; the guest sees only the text.
    CHECK(filter.Filter(Key(kA, true), true, true) == HostTextKey::consumed);
    CHECK(filter.Filter(Key(kA, true, 0, true), true, true) == HostTextKey::consumed);
    CHECK(filter.Filter(Key(kA, false), true, false) == HostTextKey::consumed);
    CHECK(filter.Filter(Key(kBackspace, true), true, false) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kBackspace, false), true, false) == HostTextKey::pass);
    // Return is the soft keyboard's Enter once per press; its repeats and release stay on the host.
    CHECK(filter.Filter(Key(kReturn, true), true, false) == HostTextKey::enter);
    CHECK(filter.Filter(Key(kReturn, true, 0, true), true, false) == HostTextKey::consumed);
    CHECK(filter.Filter(Key(kReturn, false), false, false) == HostTextKey::consumed);
    CHECK(filter.Filter(Key(kReturn, true, kCmd), true, false) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kReturn, false, kCmd), true, false) == HostTextKey::pass);
    // An IME composition owns Return until it ends.
    CHECK(filter.Filter(text(hal::InputEventType::text_editing, "ni"), true, false) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kReturn, true), true, false) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kReturn, false), true, false) == HostTextKey::pass);
    CHECK(filter.Filter(text(hal::InputEventType::text_editing, ""), true, false) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kReturn, true), true, false) == HostTextKey::enter);
    CHECK(filter.Filter(Key(kReturn, false), true, false) == HostTextKey::consumed);
    // Without host text input every key reaches the guest.
    CHECK(filter.Filter(Key(kA, true), false, true) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kA, false), false, false) == HostTextKey::pass);
    CHECK(filter.Filter(Key(kReturn, true), false, false) == HostTextKey::pass);
}

TEST_CASE("INP-4 the hint picture is transparent outside zones, keys and the banner at the shown size") {
    // A 320x200 guest frame shown at twice its size.
    constexpr std::uint32_t frame_width = 320, frame_height = 200, width = 640, height = 400;
    const auto draw = [&](const std::vector<input::ControlHint>& hints) {
        return frontend::ControlHintsTexture(frame_width, frame_height, width, height, hints, kWords, "map",
                                             std::nullopt, std::nullopt);
    };
    const auto alpha = [&](const gles::PresentationOverlay& picture, const std::uint32_t x, const std::uint32_t y) {
        return static_cast<int>(picture.rgba8[(static_cast<std::size_t>(y) * width + x) * 4U + 3U]);
    };
    const input::ControlHint button{
        .zone = {.name = "fire", .center_x = 250, .center_y = 150, .half_width = 30, .half_height = 30, .circle = true},
        .sources = {input::ParseInputSource("key:j")}};
    input::ControlHint swipe{
        .zone = {.name = "swipe", .center_x = 200, .center_y = 60, .half_width = 6, .half_height = 6, .circle = true},
        .sources = {input::ParseInputSource("key:q")},
        .swipe = true,
        .swipe_x = -90,
        .swipe_y = 0};
    const auto one_way = draw({button, swipe});
    CHECK(one_way.area == hal::DisplayRect{0, 0, frame_width, frame_height});
    CHECK(one_way.width == width);
    CHECK(one_way.height == height);
    REQUIRE(one_way.rgba8.size() == static_cast<std::size_t>(width) * height * 4U);
    CHECK(alpha(one_way, 500, 240) > 200);   // circle outline
    CHECK(alpha(one_way, 500, 340) == 56);   // inside the zone is tinted
    CHECK(alpha(one_way, 500, 291) == 255);  // the key badge covers it
    CHECK(alpha(one_way, 300, 120) > 200);   // the swipe's line, outside every zone
    CHECK(alpha(one_way, 300, 200) == 0);
    CHECK(alpha(one_way, 24, 24) > 0);  // the banner
    for (std::size_t at = 0; at < one_way.rgba8.size(); at += 4)
        for (std::size_t channel = 0; channel < 3; ++channel)
            if (one_way.rgba8[at + channel] > one_way.rgba8[at + 3]) FAIL("not premultiplied");
    // Two-way adds a second key past the start.
    CHECK(alpha(one_way, 424, 120) == 0);
    swipe.sources.push_back(input::ParseInputSource("key:e"));
    CHECK(alpha(draw({button, swipe}), 424, 120) == 255);
}

TEST_CASE("the hint banner wraps on narrow frames and leaves the frame-rate counter its corner") {
    using frontend::ScreenCorner;
    const auto rows = [](const std::uint32_t width, const std::uint32_t height,
                         const std::optional<frontend::PointerHint>& pointer,
                         const std::optional<ScreenCorner> corner) {
        const auto picture = frontend::ControlHintsTexture(width, height, width, height, {}, kWords,
                                                           input::kDefaultMode, pointer, corner);
        // First row and count of the pills, along a column through their left end.
        const auto column = std::min(width, height) / 30 + 12;
        std::pair<std::uint32_t, int> found{height, 0};
        for (std::uint32_t y = 0, previous = 0; y < height; ++y) {
            const auto alpha = picture.rgba8[(static_cast<std::size_t>(y) * width + column) * 4U + 3U];
            if (alpha != 0 && previous == 0) {
                if (found.second++ == 0) found.first = y;
            }
            previous = alpha;
        }
        return found;
    };
    CHECK(rows(1280, 720, std::nullopt, std::nullopt).second == 1);
    CHECK(rows(1280, 720, frontend::PointerHint{{"~"}, false}, std::nullopt).second == 2);
    CHECK(rows(200, 320, std::nullopt, std::nullopt).second >= 2);
    const auto counter = frontend::FrameRateArea(1280, 720, "60", ScreenCorner::top_left);
    CHECK(rows(1280, 720, std::nullopt, ScreenCorner::top_left).first >= counter.y + counter.height);
}

TEST_CASE("the FPS counter sits in its corner of the presented copy and the frame can be put back") {
    using OverlayCorner = frontend::ScreenCorner;
    CHECK(frontend::FrameRateText(59.6) == "60");
    CHECK(frontend::FrameRateText(std::nullopt) == "--");
    constexpr std::uint32_t width = 1280, height = 720;
    const std::vector<std::uint8_t> guest(static_cast<std::size_t>(width) * height * 4U, 10);
    for (const auto corner :
         {OverlayCorner::top_left, OverlayCorner::top_right, OverlayCorner::bottom_left, OverlayCorner::bottom_right}) {
        const auto area = frontend::FrameRateArea(width, height, "60", corner);
        REQUIRE(area.width > 0);
        const bool right = corner == OverlayCorner::top_right || corner == OverlayCorner::bottom_right;
        const bool bottom = corner == OverlayCorner::bottom_left || corner == OverlayCorner::bottom_right;
        // Inset from both edges of its corner, inside that quarter of the picture.
        CHECK((right ? width - area.x - area.width : area.x) >= 16);
        CHECK((bottom ? height - area.y - area.height : area.y) >= 16);
        CHECK((right ? area.x >= width / 2 : area.x + area.width <= width / 2));
        CHECK((bottom ? area.y >= height / 2 : area.y + area.height <= height / 2));
        auto frame = guest;
        frontend::SavedArea saved;
        saved.Save(frame, width, area);
        frontend::DrawFrameRate(frame, width, height, "60", corner);
        std::size_t changed_inside{}, changed_outside{};
        for (std::uint32_t y = 0; y < height; ++y)
            for (std::uint32_t x = 0; x < width; ++x) {
                const bool inside = x >= area.x && x < area.x + area.width && y >= area.y && y < area.y + area.height;
                if (frame[(static_cast<std::size_t>(y) * width + x) * 4U] != 10) ++(inside ? changed_inside : changed_outside);
            }
        CHECK(changed_inside > area.width * area.height / 2);
        CHECK(changed_outside == 0);
        saved.Restore(frame, width);
        CHECK(frame == guest);
    }
    // Too small a frame, or a short buffer, is left alone.
    CHECK(frontend::FrameRateArea(40, 20, "60", OverlayCorner::top_left) == frontend::OverlayArea{});
    std::vector<std::uint8_t> small(16, 10);
    frontend::DrawFrameRate(small, width, height, "60", OverlayCorner::top_left);
    CHECK(std::ranges::all_of(small, [](const std::uint8_t value) { return value == 10; }));
}

TEST_CASE("INP-4 hint labels name keys as the host's keyboard shows them") {
    const auto label = [](const std::string_view source) {
        return frontend::HintLabel(input::ParseInputSource(source), kWords);
    };
    const bool apple = hal::HostPlatformName() == "Darwin";
    CHECK(label("key:j") == "J");
    CHECK(label("key:space") == "空格");
    CHECK(label("key:f5") == "F5");
    CHECK(label("key:up") == "↑");
    CHECK(label("key:slash") == "/");
    CHECK(label("key:left_ctrl") == (apple ? "⌃" : "Ctrl"));
    CHECK(label("key:right_shift") == (apple ? "R⇧" : "R Shift"));
    CHECK(label("mouse:right") == "右键");
    CHECK(label("mouse:x1") == "侧键 1");
    CHECK(label("wheel:down") == "滚轮↓");
}

TEST_CASE("INP-10 the hint banner names the mouse lock keys for a crosshair") {
    input::ControlConfig config = input::DefaultControlConfig();
    config.zones = {{.name = "aim", .anchor = input::Anchor::center, .radius = 10}};
    input::Binding look;
    look.action = input::ActionKind::look;
    look.sources = {input::ParseInputSource("mouse:motion")};
    look.zone = "aim";
    config.bindings.push_back(look);
    input::Binding lock;
    lock.action = input::ActionKind::lock;
    lock.mode = std::string(input::kEveryMode);
    lock.sources = {input::ParseInputSource("key:grave")};
    config.bindings.push_back(lock);
    input::ControlMapper mapper(config);
    mapper.SetSurface(800, 480);
    auto hint = frontend::PointerHintFor(mapper, kWords);
    REQUIRE(hint);
    CHECK(hint->keys == std::vector<std::string>{"~"});
    CHECK_FALSE(hint->locked);
    CHECK(mapper.TogglePointerLock());
    CHECK(frontend::PointerHintFor(mapper, kWords)->locked);
    config.bindings.pop_back();
    CHECK(frontend::PointerHintFor(input::ControlMapper{config}, kWords)->keys.empty());
    CHECK_FALSE(frontend::PointerHintFor(input::ControlMapper{}, kWords));
}

TEST_CASE("GPU present FPS texture uses CPU bounds and transparent premultiplied pixels") {
    using namespace ogplay::frontend;
    constexpr unsigned width = 640, height = 480;
    for (auto corner :
         {ScreenCorner::top_left, ScreenCorner::top_right, ScreenCorner::bottom_left, ScreenCorner::bottom_right}) {
        const auto area = FrameRateArea(width, height, "60", corner);
        const auto texture = FrameRateTexture(width, height, "60", corner, 1);
        CHECK(texture.area.x == area.x);
        CHECK(texture.area.y == area.y);
        CHECK(texture.area.width == area.width);
        CHECK(texture.area.height == area.height);
        REQUIRE(texture.rgba8.size() == static_cast<std::size_t>(area.width) * area.height * 4);
        std::vector<std::uint8_t> black(static_cast<std::size_t>(width) * height * 4, 0);
        DrawFrameRate(black, width, height, "60", corner);
        bool transparent = false, opaque = false;
        for (unsigned y = 0; y < area.height; ++y)
            for (unsigned x = 0; x < area.width; ++x) {
                const auto i = (static_cast<std::size_t>(y) * area.width + x) * 4;
                const auto j = (static_cast<std::size_t>(area.y + y) * width + area.x + x) * 4;
                for (unsigned c = 0; c < 3; ++c) {
                    CHECK(texture.rgba8[i + c] == black[j + c]);
                    CHECK(texture.rgba8[i + c] <= texture.rgba8[i + 3]);
                }
                transparent |= texture.rgba8[i + 3] == 0;
                opaque |= texture.rgba8[i + 3] > 240;
            }
        CHECK(transparent);
        CHECK(opaque);
    }
}

TEST_CASE("the frame-rate counter joins the hint picture in its own area") {
    using namespace ogplay::frontend;
    constexpr std::uint32_t width = 1280, height = 720;
    for (const auto corner : {ScreenCorner::top_left, ScreenCorner::top_right, ScreenCorner::bottom_right}) {
        const auto hints =
            ControlHintsTexture(width, height, width, height, {}, kWords, input::kDefaultMode, std::nullopt, corner);
        auto both = hints;
        AddFrameRate(both, "60", corner);
        const auto area = FrameRateArea(width, height, "60", corner);
        const auto alone = FrameRateTexture(width, height, "60", corner, 1);
        bool clear = true, same = true;
        for (std::uint32_t y = 0; y < height; ++y)
            for (std::uint32_t x = 0; x < width; ++x) {
                const auto at = (static_cast<std::size_t>(y) * width + x) * 4U;
                const bool inside = x >= area.x && x < area.x + area.width && y >= area.y && y < area.y + area.height;
                if (!inside) {
                    same &= both.rgba8[at + 3] == hints.rgba8[at + 3];
                    continue;
                }
                clear &= hints.rgba8[at + 3] == 0;
                const auto counter = (static_cast<std::size_t>(y - area.y) * area.width + x - area.x) * 4U;
                same &= std::equal(&both.rgba8[at], &both.rgba8[at] + 4, &alone.rgba8[counter]);
            }
        CHECK(clear);
        CHECK(same);
    }
}

TEST_CASE("host text comes out as a sharp line with its pen and baseline inside the mask") {
    for (const std::string_view language : {"zh-CN", "ja-JP", "ko-KR", "en-US"}) {
        const auto mask = hal::RasterizeHostText("F1 隐藏提示", 32, hal::TextWeight::semibold, language);
        REQUIRE(mask.coverage.size() == static_cast<std::size_t>(mask.width) * mask.height);
        CHECK(mask.advance > 100);
        CHECK(mask.origin >= 0);
        CHECK(static_cast<float>(mask.width) >= static_cast<float>(mask.origin) + mask.advance);
        CHECK(mask.baseline > 0);
        CHECK(mask.baseline < static_cast<std::int32_t>(mask.height));
        // Ink stands on the baseline: the capital F covers the rows right above it.
        const auto row =
            std::span(mask.coverage).subspan((static_cast<std::size_t>(mask.baseline) - 3) * mask.width, mask.width);
        CHECK(std::ranges::max(row) > 200);
    }
}
