#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "ogplay/frontend/control_overlay.h"
#include "ogplay/frontend/host_shortcuts.h"
#include "ogplay/hal/host_environment.h"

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

TEST_CASE("INP-4 hint overlay draws zones and labels only on the given copy") {
    constexpr std::uint32_t width = 320, height = 200;
    const std::vector<std::uint8_t> guest(static_cast<std::size_t>(width) * height * 4U, 10);
    auto copy = guest;
    input::ControlHint button{.zone = {.name = "fire", .center_x = 250, .center_y = 150, .half_width = 30,
                                       .half_height = 30, .circle = true},
                              .sources = {input::ParseInputSource("key:j"), input::ParseInputSource("mouse:right")}};
    input::ControlHint stick{.zone = {.name = "move", .center_x = 60, .center_y = 140, .half_width = 50,
                                      .half_height = 50, .circle = true},
                             .stick = true,
                             .sources = {input::ParseInputSource("key:up"), input::ParseInputSource("key:left"),
                                         input::ParseInputSource("key:down"), input::ParseInputSource("key:right")}};
    const std::vector hints{button, stick};
    frontend::DrawControlHints(copy, width, height, hints, "map");
    const auto pixel = [&](const std::uint32_t x, const std::uint32_t y) {
        return copy[(static_cast<std::size_t>(y) * width + x) * 4U + 2U];
    };
    CHECK(pixel(250, 121) > 100);   // circle outline (blue channel)
    CHECK(pixel(250, 160) != 10);   // inside the zone is tinted
    CHECK(pixel(150, 100) == 10);   // outside every zone and label stays untouched
    CHECK(std::ranges::count_if(copy, [](const std::uint8_t value) { return value == 255; }) > 50);  // label text
    CHECK(std::ranges::all_of(guest, [](const std::uint8_t value) { return value == 10; }));
    // A swipe draws an arrow from its start zone and its key past the arrowhead.
    input::ControlHint swipe{
        .zone = {.name = "swipe", .center_x = 200, .center_y = 60, .half_width = 6, .half_height = 6, .circle = true},
        .sources = {input::ParseInputSource("key:q")},
        .swipe = true,
        .swipe_x = -90,
        .swipe_y = 0};
    copy = guest;
    frontend::DrawControlHints(copy, width, height, std::vector{button, stick, swipe}, "map");
    CHECK(pixel(150, 60) > 150);  // on the line, outside every zone
    CHECK(pixel(150, 80) == 10);
    // Two-way adds an arrowhead at the start and the second key past it.
    const auto one_way = copy;
    swipe.sources.push_back(input::ParseInputSource("key:e"));
    copy = guest;
    frontend::DrawControlHints(copy, width, height, std::vector{button, stick, swipe}, "map");
    CHECK(pixel(150, 60) > 150);
    const auto past_start = [&](const std::vector<std::uint8_t>& image) {
        std::size_t changed = 0;
        for (std::uint32_t x = 208; x < 230; ++x)
            changed += image[(60U * width + x) * 4U + 2U] != 10;
        return changed;
    };
    CHECK(past_start(one_way) == 0);
    CHECK(past_start(copy) > 0);
    // A short buffer is ignored rather than overrun.
    std::vector<std::uint8_t> small(16, 10);
    frontend::DrawControlHints(small, width, height, hints, "default");
    CHECK(std::ranges::all_of(small, [](const std::uint8_t value) { return value == 10; }));
}

TEST_CASE("the fullscreen hint wraps above the pointer hint on narrow game frames") {
    constexpr std::uint32_t width = 200, height = 320;
    std::vector<std::uint8_t> pixels(width * height * 4, 0);
    frontend::DrawControlHints(pixels, width, height, {}, "default", "MOUSE");
    const auto has_text = [&](std::size_t y) {
        const auto row = std::span(pixels).subspan(y * width * 4, width * 4);
        return std::ranges::find(row, 255) != row.end();
    };
    CHECK(has_text(8));
    CHECK(has_text(20));
    CHECK(has_text(32));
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

TEST_CASE("INP-4 hint labels are short ASCII names") {
    CHECK(frontend::HintLabel(input::ParseInputSource("key:j")) == "J");
    CHECK(frontend::HintLabel(input::ParseInputSource("key:space")) == "SPC");
    CHECK(frontend::HintLabel(input::ParseInputSource("key:f5")) == "F5");
    CHECK(frontend::HintLabel(input::ParseInputSource("key:up")) == "\x01");
    CHECK(frontend::HintLabel(input::ParseInputSource("key:slash")) == "/");
    CHECK(frontend::HintLabel(input::ParseInputSource("mouse:right")) == "RMB");
    CHECK(frontend::HintLabel(input::ParseInputSource("mouse:x1")) == "X1");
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
    CHECK(frontend::HintLabel(input::ParseInputSource("key:grave")) == "~");
    CHECK(frontend::PointerHintLine(mapper) == "~ LOCK MOUSE");
    CHECK(mapper.TogglePointerLock());
    CHECK(frontend::PointerHintLine(mapper) == "~ FREE MOUSE");
    config.bindings.pop_back();
    CHECK(frontend::PointerHintLine(input::ControlMapper{config}) == "NO MOUSE LOCK KEY");
    CHECK(frontend::PointerHintLine(input::ControlMapper{}).empty());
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

TEST_CASE("GPU present full screen hints and FPS share CPU positions sizes and clean source pixels") {
    using namespace ogplay;
    const std::uint32_t width = 640, height = 480;
    const std::vector<input::ControlHint> hints{
        {{"zone", 480, 320, 45, 45, true}, false, {{input::SourceKind::key, kW}}}};
    for (auto corner : {frontend::ScreenCorner::top_left, frontend::ScreenCorner::bottom_right}) {
        const auto texture = frontend::ControlHintsTexture(width, height, hints, "default", "MOUSE", corner, "60", 7);
        CHECK(texture.area.x == 0);
        CHECK(texture.area.y == 0);
        CHECK(texture.area.width == width);
        CHECK(texture.area.height == height);
        CHECK(texture.generation == 7);
        std::vector<std::uint8_t> expected(width * height * 4);
        frontend::DrawFrameRate(expected, width, height, "60", corner);
        const auto area = frontend::FrameRateArea(width, height, "60", corner);
        frontend::DrawControlHints(expected, width, height, hints, "default", "MOUSE",
                                   corner == frontend::ScreenCorner::top_left ? area.y + area.height : 0);
        bool transparent{}, opaque{};
        for (std::size_t i = 0; i < expected.size(); i += 4) {
            CHECK(std::equal(expected.data() + i, expected.data() + i + 3, texture.rgba8.data() + i));
            transparent |= texture.rgba8[i + 3] == 0;
            opaque |= texture.rgba8[i + 3] == 255;
        }
        CHECK(transparent);
        CHECK(opaque);
    }
}
