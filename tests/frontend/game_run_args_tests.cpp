#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include "ogplay/app/game_run.h"
#include "frontend/game/windows_backend.h"
using namespace ogplay::app;

namespace {
GameRunOptions RoundTrip(const GameRunOptions& options) {
    auto args = FormatGameRunArgs(options);
    std::vector<std::string_view> views(args.begin(), args.end());
    return ParseGameRunArgs(views);
}
}  // namespace

TEST_CASE("Game run args round trip every value and optional field") {
    GameRunOptions o;
    o.apk_path = std::filesystem::path(u8"/tmp/中文 空格/game.apk");
    CHECK(RoundTrip(o) == o);
    o.play_license_compat = true;
    CHECK(RoundTrip(o) == o);  // The preference survives even when its runtime prerequisites are absent.
    o.play_license = "licensed";
    CHECK(RoundTrip(o) == o);
    o.google_play = false;
    CHECK(RoundTrip(o) == o);
    o.google_play = true;
    o.external_directory = "/data";
    o.external_guest_directory = "/sdcard/data";
    o.obb_path = "/data/game.obb";
    o.profiles_directory = "/profiles";
    o.exit_after_frames = 120;
    o.mcp_port = std::uint16_t{15971};
    o.mcp_manual_step = true;
    o.dexvm_interpreter = InterpreterBackend::threaded;
    o.diagnostics_enabled = true;
    o.diagnostic_directory = "/diag";
    o.diagnostic_teardown_timeout = std::chrono::seconds(7);
    o.surface_width = 1024;
    o.surface_height = 600;
    o.density_dpi = 240;
    o.supersample_factor = 4;
    o.max_fps = 144;
    o.cpu_config = {8, 2400, {true, 123}};
    o.survey_gaps_output = "/survey.json";
    o.sandbox_directory = "/sandbox";
    o.installation_id = "org.example.app-1";
    o.input_config_path = "/input.toml";
    o.library_root = "/library";
    o.missing_data_report = "/missing.json";
    o.run_report = "/last-run.json";
    o.play_history = "/library/org.example.app-1/play";
    o.window_title = "狂野之血 · Title";
    o.window_icon = "/library/org.example.app-1/app/icon.png";
    o.window_icon_style = RunningIconStyle::cradle;
    CHECK(RoundTrip(o) == o);
    o.window_icon_style = RunningIconStyle::badge;
    CHECK(RoundTrip(o) == o);
    o.mcp_port.reset();
    o.mcp_manual_step = false;
    o.key_editor_port = std::uint16_t{1234};
    o.sandbox_directory.reset();
    o.ephemeral_sandbox = true;
    o.dexvm_interpreter = InterpreterBackend::switch_dispatch;
    CHECK(RoundTrip(o) == o);
    o.key_editor_port.reset();
    o.preflight = true;
    CHECK(RoundTrip(o) == o);
}

TEST_CASE("Windows ANGLE automatic selection probes only ASTC-only games and falls back before startup") {
    using ogplay::frontend::SelectWindowsBackend;
    using namespace ogplay::gles;
    const std::string ldr(kAstcLdrExtension), hdr(kAstcHdrExtension), etc(kEtc1Extension);
    int probes = 0;
    const auto choose = [&](std::vector<std::string> formats, std::optional<std::string> manual = {}) {
        return SelectWindowsBackend(manual, formats,
                                    [&] {
                                        ++probes;
                                        return true;
                                    })
            .renderer;
    };
    CHECK(choose({}) == "d3d11");
    CHECK(choose({etc}) == "d3d11");
    CHECK(choose({ldr, etc}) == "d3d11");
    CHECK(choose({hdr, "unknown"}) == "d3d11");
    CHECK(choose({ldr}, "d3d11") == "d3d11");
    CHECK(choose({etc}, "vulkan") == "vulkan");
    CHECK(probes == 0);
    CHECK(choose({ldr}) == "vulkan");
    CHECK(choose({hdr}) == "vulkan");
    CHECK(choose({ldr, hdr}) == "vulkan");
    CHECK(probes == 3);
    const auto missing = SelectWindowsBackend({}, std::array{ldr}, [] { return false; });
    CHECK(missing.renderer == "d3d11");
    CHECK(missing.reason == "vulkan_astc_unavailable");
    const auto failed =
        SelectWindowsBackend({}, std::array{ldr}, []() -> bool { throw std::runtime_error("EGL failed"); });
    CHECK(failed.renderer == "d3d11");
    CHECK(failed.failure == "EGL failed");
}

TEST_CASE("Windows ANGLE GPU matches stable identities and falls back in preference order") {
    using ogplay::hal::GpuAdapterInfo;
    std::array<GpuAdapterInfo, 2> devices{{{21, "same", "", 1, 2, "pnp/A"}, {42, "same", "", 1, 2, "pnp/B"}}};
    std::string reason;
    const auto choose = [&](std::optional<std::string> id, std::uint64_t unavailable = 0) {
        reason.clear();
        return ogplay::frontend::SelectWindowsGpu(
                   devices, id, [&](const auto& gpu) { return gpu.luid != unavailable; },
                   [&](auto failure) { reason = failure; })
            .luid;
    };
    CHECK(choose({}) == 21);
    CHECK(choose("pnp/B") == 42);
    devices[1].luid = 64;
    CHECK(choose("pnp/B") == 64);
    CHECK(reason.empty());
    CHECK(choose("pnp/missing") == 21);
    CHECK(reason == "adapter_not_found");
    CHECK(choose("pnp/A", 21) == 64);
    CHECK(reason == "no_matching_vulkan_luid");
    CHECK(choose({}, 21) == 64);
    CHECK(reason.empty());
}

TEST_CASE("Game run args validate the Windows ANGLE backend override") {
    GameRunOptions o;
    o.apk_path = "game.apk";
    CHECK_FALSE(RoundTrip(o).angle_backend);
    o.gpu_adapter = "pnp/PCI/VEN_1234&DEV_5678/ABC";
    for (const auto value : {"vulkan", "d3d11"}) {
        o.angle_backend = value;
#if defined(_WIN32)
        CHECK(RoundTrip(o) == o);
#else
        CHECK_THROWS_AS(RoundTrip(o), std::invalid_argument);
#endif
    }
    o.angle_backend = "metal";
    CHECK_THROWS_AS(RoundTrip(o), std::invalid_argument);
    const std::array<std::string_view, 5> duplicate{"game.apk", "--angle-backend", "vulkan", "--angle-backend",
                                                    "d3d11"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(duplicate)), std::invalid_argument);
}

TEST_CASE("Game run args take the window icon style only with an icon") {
    const std::array<std::string_view, 3> lone{"game.apk", "--window-icon-style", "badge"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(lone)), std::invalid_argument);
    const std::array<std::string_view, 5> unknown{"game.apk", "--window-icon", "/icon.png", "--window-icon-style",
                                                  "plain"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(unknown)), std::invalid_argument);
    const std::array<std::string_view, 3> icon{"game.apk", "--window-icon", "/icon.png"};
    const auto parsed = ParseGameRunArgs(icon);
    CHECK(parsed.window_icon == std::filesystem::path("/icon.png"));
    CHECK(parsed.window_icon_style == RunningIconStyle::badge);
}

TEST_CASE("Game run args validate direct facade values") {
    GameRunOptions o;
    o.apk_path = "game.apk";
    o.cpu_config.cores = 0;
    CHECK_THROWS_AS(static_cast<void>(FormatGameRunArgs(o)), std::invalid_argument);
    o.cpu_config.cores = 1;
    o.mcp_port = std::uint16_t{0};
    CHECK_THROWS_AS(RunGame(o), std::invalid_argument);
    o.mcp_port.reset();
    o.diagnostic_teardown_timeout = std::chrono::milliseconds(1);
    CHECK_THROWS_AS(static_cast<void>(FormatGameRunArgs(o)), std::invalid_argument);
    o.diagnostic_teardown_timeout.reset();
    o.max_fps = 1001;
    CHECK_THROWS_AS(static_cast<void>(FormatGameRunArgs(o)), std::invalid_argument);
    for (const auto value : {"0", "1001", "60fps"}) {
        const std::array<std::string_view, 3> args{"game.apk", "--max-fps", value};
        CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(args)), std::invalid_argument);
    }
}

#include <doctest/doctest.h>
#include "ogplay/app/game_run.h"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string_view>

TEST_CASE("game run options parse without payload or entry-specific argv") {
    using namespace ogplay::app;
    const std::array<std::string_view, 1> args{"game.apk"};
    const auto options = ParseGameRunArgs(args);
    CHECK(options.apk_path == "game.apk");
    CHECK_FALSE(options.profiles_directory.has_value());
    CHECK_FALSE(options.mcp_port.has_value());
    CHECK(options.cpu_config.cores == 1);
    CHECK(options.cpu_config.frequency_mhz == 1000);
    CHECK_FALSE(options.ephemeral_sandbox);
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs({})), std::invalid_argument);
}

TEST_CASE("game run options preserve UTF-8 paths and shared runtime controls") {
    using namespace ogplay::app;
    const std::array<std::string_view, 13> args{"游戏 路径/game.apk",
                                                "--profiles-dir",
                                                "配方 目录",
                                                "--input-config",
                                                "按键.toml",
                                                "--mcp",
                                                "--mcp-manual-step",
                                                "--cpu-cores",
                                                "2",
                                                "--cpu-limit-parallelism",
                                                "--ephemeral-sandbox",
                                                "--dexvm-interpreter",
                                                "switch"};
    const auto options = ParseGameRunArgs(args);
    CHECK(options.apk_path.generic_u8string() == u8"游戏 路径/game.apk");
    REQUIRE(options.profiles_directory.has_value());
    CHECK(options.profiles_directory->generic_u8string() == u8"配方 目录");
    REQUIRE(options.input_config_path.has_value());
    CHECK(options.input_config_path->generic_u8string() == u8"按键.toml");
    CHECK(options.mcp_port == 15971);
    CHECK(options.mcp_manual_step);
    CHECK(options.cpu_config.cores == 2);
    CHECK(options.cpu_config.execution.limit_parallelism);
    CHECK(options.ephemeral_sandbox);
}

TEST_CASE("game run options reject incompatible execution modes before loading data") {
    using namespace ogplay::app;
    const std::array<std::string_view, 3> preflight{"game.apk", "--mcp", "--preflight"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(preflight)), std::invalid_argument);
    const std::array<std::string_view, 2> manual{"game.apk", "--mcp-manual-step"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(manual)), std::invalid_argument);
    const std::array<std::string_view, 5> sandbox{"game.apk", "--ephemeral-sandbox", "--sandbox-dir", "sandbox",
                                                  "--preflight"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(sandbox)), std::invalid_argument);
}

TEST_CASE("surface dimensions validate CLI and facade boundaries") {
    for (const auto flag : {"--surface-width", "--surface-height"}) {
        for (const auto value : {"0", "4097", "-1", "2x", "99999999999999999999999999"}) {
            const std::vector<std::string_view> args{"game.apk", flag, value};
            CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(args)), std::invalid_argument);
        }
        const std::vector<std::string_view> args{"game.apk", flag, "4096"};
        CHECK_NOTHROW(static_cast<void>(ParseGameRunArgs(args)));
    }
    GameRunOptions options;
    options.apk_path = "game.apk";
    options.surface_width = 0;
    CHECK_THROWS_AS(ValidateGameRunOptions(options), std::invalid_argument);
    options.surface_width = 1024;
    options.surface_height = 4097;
    CHECK_THROWS_AS(ValidateGameRunOptions(options), std::invalid_argument);
}

TEST_CASE("density dpi defaults to xhdpi and validates CLI and facade boundaries") {
    using namespace ogplay::app;
    const std::array<std::string_view, 1> plain{"game.apk"};
    const auto defaults = ParseGameRunArgs(plain);
    CHECK(defaults.surface_width == 1280);
    CHECK(defaults.surface_height == 720);
    CHECK(defaults.density_dpi == 320);
    for (const auto& arg : FormatGameRunArgs(defaults)) {
        CHECK(arg != "--surface-width");
        CHECK(arg != "--surface-height");
        CHECK(arg != "--density-dpi");
    }
    for (const auto value : {"0", "71", "1281", "-1", "2x"}) {
        const std::vector<std::string_view> args{"game.apk", "--density-dpi", value};
        CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(args)), std::invalid_argument);
    }
    const std::vector<std::string_view> automatic{"game.apk", "--density-dpi", "auto"};
    CHECK(ParseGameRunArgs(automatic).density_auto);
    CHECK(RoundTrip(ParseGameRunArgs(automatic)) == ParseGameRunArgs(automatic));
    for (const auto [value, dpi] : {std::pair{"72", 72U}, {"160", 160U}, {"1280", 1280U}}) {
        const std::vector<std::string_view> args{"game.apk", "--density-dpi", value};
        CHECK(ParseGameRunArgs(args).density_dpi == dpi);
    }
    GameRunOptions options;
    options.apk_path = "game.apk";
    options.density_dpi = 71;
    CHECK_THROWS_AS(ValidateGameRunOptions(options), std::invalid_argument);
    options.density_dpi = 1281;
    CHECK_THROWS_AS(ValidateGameRunOptions(options), std::invalid_argument);
}

TEST_CASE("game_run_args ui-language round trips and rejects invalid or repeated values") {
    using namespace ogplay::app;
    const std::vector<std::string_view> plain{"game.apk"};
    CHECK_FALSE(ParseGameRunArgs(plain).ui_language);
    for (const auto tag : {"zh-CN", "en-US", "zh-TW", "ja-JP", "pt-BR"}) {
        const std::vector<std::string_view> args{"game.apk", "--ui-language", tag};
        const auto options = ParseGameRunArgs(args);
        CHECK(options.ui_language == ParseUiLanguage(tag));
        CHECK(RoundTrip(options) == options);
    }
    for (const auto tag : {"system", "zh", "de-DE", "", "en-us"}) {
        const std::vector<std::string_view> args{"game.apk", "--ui-language", tag};
        CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(args)), std::invalid_argument);
    }
    for (const auto& args :
         {std::vector<std::string_view>{"game.apk", "--ui-language"},
          std::vector<std::string_view>{"game.apk", "--ui-language", "zh-CN", "--ui-language", "en-US"}})
        CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(args)), std::invalid_argument);
    auto options = ParseGameRunArgs(plain);
    options.ui_language = static_cast<UiLanguage>(255);
    CHECK_THROWS_AS(ValidateGameRunOptions(options), std::invalid_argument);
}

TEST_CASE("game_run_args app-language defaults to UI and round trips independently") {
    const std::vector<std::string_view> defaults{"game.apk", "--ui-language", "zh-CN"};
    CHECK_FALSE(ParseGameRunArgs(defaults).app_language);
    for (const auto tag : {"ui", "zh-CN", "en-US", "ko-KR", "fr-FR"}) {
        const std::vector<std::string_view> args{"game.apk", "--ui-language", "zh-CN", "--app-language", tag};
        const auto options = ParseGameRunArgs(args);
        CHECK(options.app_language == ParseUiLanguage(tag));
        CHECK(options.ui_language == UiLanguage::zh_CN);
        CHECK(RoundTrip(options) == options);
    }
    for (const auto& args :
         {std::vector<std::string_view>{"game.apk", "--app-language"},
          std::vector<std::string_view>{"game.apk", "--app-language", "system"},
          std::vector<std::string_view>{"game.apk", "--app-language", "de-DE"},
          std::vector<std::string_view>{"game.apk", "--app-language", "ui", "--app-language", "en-US"}})
        CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(args)), std::invalid_argument);
    auto options = ParseGameRunArgs(defaults);
    options.app_language = static_cast<UiLanguage>(255);
    CHECK_THROWS_AS(ValidateGameRunOptions(options), std::invalid_argument);
}

TEST_CASE("A surface following the display keeps its short side and takes the display's aspect") {
    CHECK(SurfaceLongSide(480, 16, 9) == 854);
    CHECK(SurfaceLongSide(480, 5, 3) == 800);
    CHECK(SurfaceLongSide(720, 16, 9) == 1280);
    CHECK(SurfaceLongSide(2160, 20, 9) == 4096);
    CHECK_THROWS_AS(static_cast<void>(SurfaceLongSide(720, 9, 16)), std::invalid_argument);
    constexpr auto follow = SurfaceAdaptation::follow, limit = SurfaceAdaptation::limit;
    CHECK(AdaptSurfaceToDisplay({1280, 720}, {2376, 1080}, follow) == SurfaceSize{1584, 720});
    CHECK(AdaptSurfaceToDisplay({1280, 720}, {1080, 2376}, follow) == SurfaceSize{1584, 720});  // before the rotation
    CHECK(AdaptSurfaceToDisplay({720, 1280}, {2376, 1080}, follow) == SurfaceSize{720, 1584});
    CHECK(AdaptSurfaceToDisplay({1280, 720}, {2048, 1536}, follow) == SurfaceSize{960, 720});  // 4:3 tablet
    CHECK(AdaptSurfaceToDisplay({801, 481}, {2400, 1080}, follow) == SurfaceSize{1070, 481});  // rounded up to even
    CHECK(AdaptSurfaceToDisplay({720, 720}, {2376, 1080}, follow) == SurfaceSize{720, 720});
    CHECK(AdaptSurfaceToDisplay({1280, 720}, {0, 0}, follow) == SurfaceSize{1280, 720});
    // Presets never exceed the display: 1440p on a 1080-pixel-high phone becomes 1080p, aspect kept or followed.
    CHECK(AdaptSurfaceToDisplay({2560, 1440}, {2376, 1080}, limit) == SurfaceSize{1920, 1080});
    CHECK(AdaptSurfaceToDisplay({2560, 1440}, {2376, 1080}, follow) == SurfaceSize{2376, 1080});
    CHECK(AdaptSurfaceToDisplay({1280, 720}, {2376, 1080}, limit) == SurfaceSize{1280, 720});
    CHECK(AdaptSurfaceToDisplay({2560, 1440}, {2376, 1080}, SurfaceAdaptation::none) == SurfaceSize{2560, 1440});

    GameRunOptions options;
    options.apk_path = "game.apk";
    for (const auto mode : {limit, follow}) {
        options.surface_adaptation = mode;
        CHECK(RoundTrip(options) == options);
    }
    const auto args = FormatGameRunArgs(options);
    CHECK(std::find(args.begin(), args.end(), "--surface-adapt") != args.end());
    const std::array<std::string_view, 3> bad{"game.apk", "--surface-adapt", "stretch"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(bad)), std::invalid_argument);
}

TEST_CASE("Automatic and native resolutions take the display's size and the density follows it") {
    constexpr auto limit = SurfaceAdaptation::limit, follow = SurfaceAdaptation::follow;
    constexpr auto automatic = SurfaceResolution::automatic, native = SurfaceResolution::native;
    const auto size = [](SurfaceSize surface, SurfaceSize display, auto resolution, auto mode) {
        return AdaptSurfaceToDisplay(SurfaceSizeForDisplay(surface, display, resolution, mode), display, mode);
    };
    constexpr SurfaceSize wide{1280, 720}, iphone{1792, 828}, ipad{2388, 1668}, uhd{3840, 2160};
    CHECK(size(wide, {2376, 1080}, automatic, limit) == SurfaceSize{1920, 1080});
    CHECK(size(wide, iphone, automatic, limit) == wide);
    CHECK(size(wide, iphone, automatic, follow) == SurfaceSize{1558, 720});
    CHECK(size({720, 1280}, ipad, automatic, limit) == SurfaceSize{1080, 1920});
    CHECK(size({1560, 720}, uhd, automatic, limit) == SurfaceSize{2340, 1080});  // the chosen 19.5:9 is kept
    // Native: the display's pixels, whichever way it is turned, or the largest picture of the chosen aspect.
    CHECK(size(wide, iphone, native, follow) == iphone);
    CHECK(size({720, 1280}, {828, 1792}, native, follow) == SurfaceSize{828, 1792});
    CHECK(size(wide, ipad, native, follow) == ipad);
    CHECK(size(wide, iphone, native, limit) == SurfaceSize{1472, 828});
    CHECK(size({1600, 720}, iphone, native, limit) == SurfaceSize{1792, 806});  // 20:9 is wider than the display
    CHECK(size(wide, ipad, native, limit) == SurfaceSize{2386, 1342});
    CHECK(size(wide, uhd, native, follow) == uhd);
    CHECK(size(wide, {6016, 3384}, native, follow) == uhd);
    CHECK(size(wide, {5120, 2160}, native, follow) == SurfaceSize{4096, 1728});
    for (const auto resolution : {automatic, native}) {
        CHECK(size(wide, {0, 0}, resolution, follow) == wide);
        GameRunOptions chosen;
        chosen.apk_path = "game.apk";
        chosen.surface_resolution = resolution;
        chosen.surface_adaptation = follow;
        CHECK(RoundTrip(chosen) == chosen);
    }
    const std::array<std::string_view, 3> unknown{"game.apk", "--surface-resolution", "720p"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(unknown)), std::invalid_argument);
    for (const auto [side, dpi] : {std::pair{480U, 240U},
                                   {540U, 240U},
                                   {720U, 320U},
                                   {828U, 320U},
                                   {1080U, 480U},
                                   {1440U, 640U},
                                   {2160U, 960U}}) {
        CHECK(AutoDensityDpi({4000, side}) == dpi);
        CHECK(AutoDensityDpi({side, 4000}) == dpi);
    }
}

TEST_CASE("the FPS counter corner passes to the game process") {
    GameRunOptions options;
    options.apk_path = "game.apk";
    const auto hidden = FormatGameRunArgs(options);
    CHECK(std::find(hidden.begin(), hidden.end(), "--fps-overlay") == hidden.end());
    for (const auto corner :
         {OverlayCorner::top_left, OverlayCorner::top_right, OverlayCorner::bottom_left, OverlayCorner::bottom_right}) {
        options.fps_overlay = corner;
        CHECK(RoundTrip(options) == options);
        CHECK(ParseOverlayCorner(OverlayCornerName(corner)) == corner);
    }
    const std::array<std::string_view, 3> bad{"game.apk", "--fps-overlay", "center"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(bad)), std::invalid_argument);
}

TEST_CASE("Startup orientation adapts inherited dimensions and preserves explicit dimensions") {
    GameRunOptions defaults;
    ApplyStartupOrientation(defaults, 1);
    CHECK(defaults.surface_width == 720);
    CHECK(defaults.surface_height == 1280);
    for (const auto orientation : {-1, 0, 1, 7, 9, 12, 14}) {
        for (const bool explicit_size : {false, true}) {
            for (const auto width : {720U, 1280U, 1920U}) {
                GameRunOptions options;
                options.apk_path = "game.apk";
                options.surface_width = width;
                options.surface_height = 1080;
                options.surface_size_explicit = explicit_size;
                CHECK(RoundTrip(options) == options);
                ApplyStartupOrientation(options, orientation);
                const bool portrait = orientation == 1 || orientation == 7 || orientation == 9 || orientation == 12;
                const bool swapped = portrait && !explicit_size && width > 1080;
                CHECK(options.surface_width == (swapped ? 1080U : width));
                CHECK(options.surface_height == (swapped ? width : 1080U));
            }
        }
    }
    for (const auto flag : {"--surface-width", "--surface-height"}) {
        const std::array<std::string_view, 3> args{"game.apk", flag, "1280"};
        const auto options = ParseGameRunArgs(args);
        CHECK(options.surface_size_explicit);
        CHECK(RoundTrip(options) == options);
    }
}
