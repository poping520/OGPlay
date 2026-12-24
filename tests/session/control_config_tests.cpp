#include <doctest/doctest.h>
#include <filesystem>
#include <string>
#include "ogplay/session/control_config.h"
using namespace ogplay;

TEST_CASE("user input merges only with built-in defaults and skips unknown file keys") {
    const auto empty = session::BuildControlConfig({});
    CHECK(empty.zones.empty());
    CHECK(empty.bindings.size() == input::DefaultControlConfig().bindings.size());
    const auto user = session::LoadControlOverrideText(R"(schema = 1
[[zone]]
name = "primary"
anchor = "bottom_right"
x = -40
y = -40
r = 50
[[binding]]
source = "key:space"
action = "button"
zone = "primary"
press = "tap"
[[binding]]
source = "key:escape"
action = "none"
)");
    const auto config = session::BuildControlConfig(user);
    REQUIRE(config.bindings.size() == 1);
    CHECK(config.bindings.front().sources.front() == input::ParseInputSource("key:space"));
    input::ControlMapper mapper(config);
    mapper.SetSurface(1024, 600);
    mapper.Accept({.type = hal::InputEventType::key, .code = input::ParseInputSource("key:space").code,
                   .pressed = true}, {true, 1, 1024, 600});
    const auto frame = mapper.Flush();
    REQUIRE(frame.size() == 1);
    CHECK(frame[0].touch.points[0].x == 1024 - 40 - 50);
    const auto unknown = session::LoadControlOverrideText(
        "schema = 1\ntemplate = \"stick_action\"\n[[zone]]\nname = \"fire\"\nanchor = \"center\"\nr = 40\nlegacy = 1\n");
    REQUIRE(unknown.zones.size() == 1);
    CHECK(unknown.zones.front().name == "fire");
    const auto unplaced = session::LoadControlOverrideText(
        "schema = 1\n[[binding]]\nsource = \"key:j\"\naction = \"button\"\nzone = \"missing\"\n");
    CHECK_THROWS_WITH_AS(static_cast<void>(session::BuildControlConfig(unplaced)),
                        doctest::Contains("unplaced zone"), input::ControlConfigError);
    base::JsonParseError error;
    const auto legacy = base::JsonDocument::ParseStrict(R"({"template":"stick_action"})", error);
    REQUIRE(legacy.has_value());
    CHECK_THROWS_AS(static_cast<void>(session::DecodeControlLayerJson(legacy->Root())), input::ControlConfigError);
}

TEST_CASE("INP-5 user layers round-trip through TOML and JSON") {
    const auto layer = session::LoadControlOverrideText(R"(schema = 1

[[zone]]
name = "move"
anchor = "bottom_left"
x = 20.25
y = -20
r = 80

[[zone]]
name = "menu"
anchor = "top_right"
x = -10
y = 10
w = 60
h = 40

[[binding]]
source = "keys:up,left,down,right"
action = "stick"
zone = "move"
radius = 0.9
settle_frames = 3
ramp_frames = 5

[[binding]]
source = "key:escape"
action = "key"
mode = "default"
key = "menu"

[[binding]]
source = "key:tab"
action = "mode"
mode = "*"
target = "map"
switch = "hold"

[[binding]]
source = "key:l"
action = "none"

[[binding]]
source = "mouse:right"
action = "button"
zone = "menu"
press = "repeat"
repeat_frames = 4
)");
    const auto text = session::FormatControlLayer(layer);
    const auto reparsed = session::LoadControlOverrideText(text);
    CHECK(session::FormatControlLayer(reparsed) == text);
    CHECK(text.find("x = 20.25") != std::string::npos);
    CHECK(text.find("source = \"keys:up,left,down,right\"") != std::string::npos);
    CHECK(text.find("key = \"menu\"") != std::string::npos);
    REQUIRE(reparsed.bindings.size() == 5);
    CHECK(reparsed.bindings[0].binding.stick_settle_frames == 3);
    CHECK(reparsed.bindings[3].unbind);

    base::JsonWriter writer;
    const auto json = writer.Serialize(session::WriteControlLayerJson(writer, layer));
    base::JsonParseError error;
    const auto document = base::JsonDocument::ParseStrict(json, error);
    REQUIRE(document.has_value());
    CHECK(session::FormatControlLayer(session::DecodeControlLayerJson(document->Root())) == text);
    const auto bad =
        base::JsonDocument::ParseStrict(R"({"zone":[{"name":"a","anchor":"center","r":5,"extra":1}]})", error);
    REQUIRE(bad.has_value());
    CHECK_THROWS_AS(static_cast<void>(session::DecodeControlLayerJson(bad->Root())), input::ControlConfigError);
}

TEST_CASE("INP-5 saving replaces the file and missing files are empty layers") {
    const auto directory = std::filesystem::temp_directory_path() / "ogplay-inp5-save";
    std::filesystem::remove_all(directory);
    const auto path = directory / "nested" / "input.toml";
    CHECK(session::LoadControlOverrideIfPresent(path).zones.empty());
    session::ControlLayer layer;
    layer.zones.push_back({.name = "fire", .anchor = input::Anchor::center, .radius = 20});
    session::SaveControlLayer(path, layer);
    session::SaveControlLayer(path, layer);
    CHECK(session::LoadControlOverrideIfPresent(path).zones.size() == 1);
    CHECK_FALSE(std::filesystem::exists(directory / "nested" / "input.toml.tmp"));
    std::filesystem::remove_all(directory);
}

TEST_CASE("INP-10 look and wheel bindings round-trip through TOML and JSON") {
    const auto layer = session::LoadControlOverrideText(R"(schema = 1

[[zone]]
name = "view"
anchor = "right"
x = -20
y = 0
w = 400
h = 300

[[zone]]
name = "weapon"
anchor = "top_right"
x = -10
y = 10
r = 40

[[binding]]
source = "mouse:motion"
action = "look"
zone = "view"
sensitivity = 1.5
sensitivity_y = 0.75
invert_y = true
settle_frames = 1
max_offset_x = 120
max_offset_y = 0
regrip = "handoff"

[[binding]]
source = "wheel:up"
action = "button"
zone = "weapon"
press = "tap"
release_pointer = true

[[binding]]
source = "key:grave"
action = "lock"
mode = "*"
)");
    REQUIRE(layer.bindings.size() == 3);
    const auto& look = layer.bindings[0].binding;
    CHECK(look.action == input::ActionKind::look);
    CHECK(look.look_sensitivity_x == doctest::Approx(1.5F));
    CHECK(look.look_sensitivity_y == doctest::Approx(0.75F));
    CHECK(look.look_invert_y);
    CHECK(look.look_max_offset_x == doctest::Approx(120));
    CHECK(look.look_handoff);
    CHECK(layer.bindings[1].binding.release_pointer);
    CHECK(layer.bindings[1].binding.sources[0] == input::ParseInputSource("wheel:up"));
    CHECK(layer.bindings[2].binding.action == input::ActionKind::lock);

    const auto text = session::FormatControlLayer(layer);
    CHECK(text.find("invert_y = true") != std::string::npos);
    CHECK(session::FormatControlLayer(session::LoadControlOverrideText(text)) == text);
    base::JsonWriter writer;
    const auto json = writer.Serialize(session::WriteControlLayerJson(writer, layer));
    base::JsonParseError error;
    const auto document = base::JsonDocument::ParseStrict(json, error);
    REQUIRE(document.has_value());
    CHECK(session::FormatControlLayer(session::DecodeControlLayerJson(document->Root())) == text);
    const auto config = session::BuildControlConfig(layer);
    CHECK_NOTHROW(input::ControlMapper{config});

    CHECK_THROWS_AS(static_cast<void>(session::LoadControlOverrideText(
                        "schema = 1\n[[zone]]\nname = \"v\"\nanchor = \"center\"\nr = 9\n[[binding]]\n"
                        "source = \"mouse:motion\"\naction = \"look\"\nzone = \"v\"\ninvert_y = 1\n")),
                    input::ControlConfigError);
}

TEST_CASE("INP-11 swipes round-trip through TOML and JSON") {
    const std::string head = "schema = 1\n[[zone]]\nname = \"swipe_1\"\nanchor = \"center\"\nr = 18\n"
                             "[[binding]]\nsource = \"wheel:up\"\naction = \"swipe\"\nzone = \"swipe_1\"\n";
    const auto layer = session::LoadControlOverrideText(head + "dx = -95.84\ndy = 72.22\nduration_ms = 250\n");
    REQUIRE(layer.bindings.size() == 1);
    const auto& swipe = layer.bindings[0].binding;
    CHECK(swipe.action == input::ActionKind::swipe);
    CHECK(swipe.swipe_dx == doctest::Approx(-95.84F));
    CHECK(swipe.swipe_dy == doctest::Approx(72.22F));
    CHECK(swipe.swipe_ms == 250);
    const auto text = session::FormatControlLayer(layer);
    CHECK(text.find("dx = -95.84\ndy = 72.22\nduration_ms = 250\n") != std::string::npos);
    CHECK(session::FormatControlLayer(session::LoadControlOverrideText(text)) == text);
    base::JsonWriter writer;
    const auto json = writer.Serialize(session::WriteControlLayerJson(writer, layer));
    base::JsonParseError error;
    const auto document = base::JsonDocument::ParseStrict(json, error);
    REQUIRE(document.has_value());
    CHECK(session::FormatControlLayer(session::DecodeControlLayerJson(document->Root())) == text);
    CHECK_NOTHROW(input::ControlMapper{session::BuildControlConfig(layer)});
    const auto two_way = session::LoadControlOverrideText(head + "dx = 5\nreverse_source = \"key:e\"\n");
    CHECK(two_way.bindings[0].binding.sources ==
          std::vector{input::ParseInputSource("wheel:up"), input::ParseInputSource("key:e")});
    const auto two_way_text = session::FormatControlLayer(two_way);
    CHECK(two_way_text.find("source = \"wheel:up\"\nreverse_source = \"key:e\"\n") != std::string::npos);
    CHECK(session::FormatControlLayer(session::LoadControlOverrideText(two_way_text)) == two_way_text);
    CHECK_THROWS_AS(static_cast<void>(session::LoadControlOverrideText(head + "dx = 5\nduration_ms = 1.5\n")),
                    input::ControlConfigError);
}
