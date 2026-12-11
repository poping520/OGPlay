#include <doctest/doctest.h>

#include <SDL3/SDL.h>

#include "frontend/game/frame_orientation.h"
#include "ogplay/input/control_mapper.h"

TEST_CASE("frame orientation waits for the logical display and rejects in-flight old frames") {
    using namespace ogplay;
    auto host = hal::CreateSdlWindowInput(hal::VideoBackend::dummy);
    host->Open({.width = 180, .height = 320, .hidden = true});
    frontend::FrameOrientation orientation{720, 1280};
    CHECK(orientation.Prepare(*host, 0, 720, 1280));
    // A new-shaped frame arriving before the logical display changes is also insufficient.
    CHECK_FALSE(orientation.Prepare(*host, 0, 1280, 720));
    CHECK_FALSE(orientation.Prepare(*host, 3, 720, 1280));
    CHECK(host->State().width == 180);
    CHECK(host->State().height == 320);
    CHECK(orientation.Prepare(*host, 3, 1280, 720));
    CHECK(host->State().width == 320);
    CHECK(host->State().height == 180);
    CHECK_FALSE(orientation.Prepare(*host, 3, 720, 1280));
    CHECK(host->State().width == 320);
    // A manual resize is preserved on subsequent frames and on a 180-degree flip.
    auto* window = SDL_GetWindowFromID(host->State().id);
    REQUIRE(SDL_SetWindowSize(window, 400, 250));
    REQUIRE(SDL_SyncWindow(window));
    CHECK(orientation.Prepare(*host, 1, 1280, 720));
    CHECK(host->State().width == 400);
    CHECK(host->State().height == 250);
    // A later portrait Activity follows exactly the same path as setRequestedOrientation.
    CHECK_FALSE(orientation.Prepare(*host, 2, 1280, 720));
    CHECK(orientation.Prepare(*host, 2, 720, 1280));
    CHECK(host->State().width == 250);
    CHECK(host->State().height == 400);
    CHECK(orientation.Prepare(*host, 2, 720, 720));
    CHECK(host->State().width == 250);
}

TEST_CASE("frame orientation commits window size and control mapping before the next input") {
    using namespace ogplay;
    auto host = hal::CreateSdlWindowInput(hal::VideoBackend::dummy);
    host->Open({.width = 180, .height = 320, .hidden = true});
    frontend::FrameOrientation orientation{720, 1280};
    input::ControlMapper mapper(input::DefaultControlConfig());
    mapper.SetSurface(720, 1280);
    REQUIRE(orientation.Prepare(*host, 3, 1280, 720));
    mapper.SetSurface(1280, 720);
    mapper.Accept({.type = hal::InputEventType::pointer_button,
                   .window_id = host->State().id,
                   .code = static_cast<std::int32_t>(hal::PointerButton::primary),
                   .x = 240,
                   .y = 45,
                   .pressed = true},
                  host->State());
    const auto outputs = mapper.Flush();
    REQUIRE(outputs.size() == 1);
    REQUIRE(outputs[0].touch.points.size() == 1);
    CHECK(outputs[0].touch.points[0].x == 960);
    CHECK(outputs[0].touch.points[0].y == 180);

    auto config = input::DefaultControlConfig();
    config.zones = {{.name = "aim", .anchor = input::Anchor::center, .radius = 10}};
    input::Binding look;
    look.action = input::ActionKind::look;
    look.sources = {input::ParseInputSource("mouse:motion")};
    look.zone = "aim";
    config.bindings.push_back(look);
    input::ControlMapper relative(config);
    relative.SetSurface(1280, 720);
    REQUIRE(relative.TogglePointerLock());
    // Rotate back while captured: the look origin must use the new guest dimensions immediately.
    REQUIRE(orientation.Prepare(*host, 0, 720, 1280));
    relative.SetSurface(720, 1280);
    REQUIRE(relative.WantsRelativePointer());
    relative.Accept({.type = hal::InputEventType::pointer_motion, .delta_x = 10, .delta_y = -5}, host->State());
    auto motion = relative.Flush();
    REQUIRE(motion.size() == 1);
    CHECK(motion[0].touch.points[0].x == 360);
    CHECK(motion[0].touch.points[0].y == 640);
    motion = relative.Flush();
    REQUIRE(motion.size() == 1);
    CHECK(motion[0].touch.points[0].x == 370);
    CHECK(motion[0].touch.points[0].y == 635);
}
