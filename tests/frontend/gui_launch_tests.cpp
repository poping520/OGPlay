#include <doctest/doctest.h>
#include "frontend/gui/dashboard.h"

#include <array>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "frontend/gui/launch.h"
#include "ogplay/app/diagnostic_report.h"
#include "ogplay/app/library.h"

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<std::uint64_t> sequence{};
        path = std::filesystem::temp_directory_path() /
               ("ogplay-gui-launch-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "-" + std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        static_cast<void>(std::filesystem::remove_all(path, error));
    }

    std::filesystem::path path;
};

void Write(const std::filesystem::path& path, const std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    REQUIRE(output.good());
}

ogplay::app::LibraryEntry Entry(const std::filesystem::path& directory, const std::filesystem::path& external) {
    ogplay::app::LibraryEntry entry;
    entry.key = "org.example.game";
    entry.directory = directory;
    entry.metadata = ogplay::app::LibraryMetadata{
        .package = entry.key,
        .display_name = "Game",
        .version_code = 7,
        .version_name = "1",
        .imported_at = "now",
        .profile_id = "org.example.game",
    };
    entry.external_dir = external;
    return entry;
}

// The key editor port is picked per launch; compare everything else.
std::vector<std::string> WithoutEditorPort(std::vector<std::string> argv) {
    const auto it = std::find(argv.begin(), argv.end(), "--key-editor-port");
    if (it != argv.end() && std::next(it) != argv.end()) argv.erase(it, std::next(it, 2));
    return argv;
}

}  // namespace

TEST_CASE("GUI global launch settings forward only supported CLI controls") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay";
    const auto directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig config;
    // The launcher defaults to a networked device.
    const auto defaults = WithoutEditorPort(BuildLaunchPlan(cli, tree.path, entry, config).argv);
    const auto default_network = std::find(defaults.begin(), defaults.end(), "--network");
    REQUIRE(default_network != defaults.end());
    REQUIRE(std::next(default_network) != defaults.end());
    CHECK(*std::next(default_network) == "allow");
    SetSetting(config, "network_policy", std::string("disabled"));
    auto baseline = WithoutEditorPort(BuildLaunchPlan(cli, tree.path, entry, config).argv);
    CHECK(baseline.size() + 2 == defaults.size());
    SetSetting(config, "volume", std::uint32_t{25});
    CHECK(WithoutEditorPort(BuildLaunchPlan(cli, tree.path, entry, config).argv) == baseline);
    // The network policy reaches the runtime as --network.
    SetSetting(config, "network_policy", std::string("allow"));
    const auto networked = WithoutEditorPort(BuildLaunchPlan(cli, tree.path, entry, config).argv);
    REQUIRE(networked.size() == baseline.size() + 2);
    for (const auto& [flag, value] : std::vector<std::pair<std::string, std::string>>{{"--network", "allow"}}) {
        const auto it = std::find(networked.begin(), networked.end(), flag);
        REQUIRE(it != networked.end());
        REQUIRE(std::next(it) != networked.end());
        CHECK(*std::next(it) == value);
    }
    baseline = networked;
    SetSetting(config, "supersample", std::uint32_t{2});
    SetSetting(config, "interpreter", std::string("threaded"));
    SetSetting(config, "mcp_enabled", true);
    SetSetting(config, "mcp_port", std::uint32_t{12345});
    const auto argv = BuildLaunchPlan(cli, tree.path, entry, config).argv;
    CHECK(argv.size() == baseline.size() + 6);
    CHECK(std::find(argv.begin(), argv.end(), "--key-editor-port") == argv.end());  // shares the MCP port
    for (const auto& [flag, value] : std::vector<std::pair<std::string, std::string>>{
             {"--supersample", "2"}, {"--dexvm-interpreter", "threaded"}, {"--mcp-port", "12345"}}) {
        const auto it = std::find(argv.begin(), argv.end(), flag);
        REQUIRE(it != argv.end());
        REQUIRE(std::next(it) != argv.end());
        CHECK(*std::next(it) == value);
    }
}

TEST_CASE("GUI instance launch overrides inherit and emit valid CLI mode combinations") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game",
               external = tree.path / "external";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    std::filesystem::create_directories(external);
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig global;
    SetSetting(global, "supersample", std::uint32_t{4});
    SetSetting(global, "mcp_enabled", true);
    SetSetting(global, "dashboard_auto_open", true);
    GameSettings settings{{{"supersample", std::uint32_t{2}},
                           {"mcp_manual_step", true},
                           {"ephemeral_sandbox", true},
                           {"external_dir", external.generic_string()},
                           {"model", std::string("reserved")}}};
    SaveGameSettings(directory, settings);
    const auto has = [](const auto& args, const auto& value) {
        return std::find(args.begin(), args.end(), value) != args.end();
    };
    const auto normal_plan = BuildLaunchPlan(cli, tree.path, entry, global);
    CHECK(normal_plan.mcp_port == 15971);
    CHECK(normal_plan.dashboard_auto_open);
    CHECK_FALSE(BuildLaunchPlan(cli, tree.path, entry, global, LaunchMode::preflight).mcp_port);
    CHECK_FALSE(BuildLaunchPlan(cli, tree.path, entry, global, LaunchMode::preflight).dashboard_auto_open);
    const auto normal = normal_plan.argv;
    CHECK(has(normal, "2"));
    CHECK_FALSE(has(normal, "4"));
    CHECK_FALSE(has(normal, "reserved"));
    CHECK(has(normal, "--external-dir"));
    CHECK(has(normal, external.generic_string()));
    CHECK(has(normal, "--mcp-port"));
    CHECK(has(normal, "--mcp-manual-step"));
    CHECK(has(normal, "--ephemeral-sandbox"));
    CHECK_FALSE(has(normal, "--sandbox-dir"));
    const auto preflight = BuildLaunchPlan(cli, tree.path, entry, global, LaunchMode::preflight).argv;
    CHECK(has(preflight, "--preflight"));
    CHECK_FALSE(has(preflight, "--mcp-port"));
    CHECK_FALSE(has(preflight, "--mcp-manual-step"));
    CHECK(has(BuildLaunchPlan(cli, tree.path, entry, global, LaunchMode::diagnostic).argv, "--diag"));
    SetSetting(global, "mcp_enabled", false);
    CHECK_THROWS(static_cast<void>(BuildLaunchPlan(cli, tree.path, entry, global)));
    CHECK_NOTHROW(static_cast<void>(BuildLaunchPlan(cli, tree.path, entry, global, LaunchMode::preflight)));
    SaveGameSettings(directory, {});
    const auto inherited = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    CHECK(has(inherited, "4"));
    CHECK(has(inherited, "--sandbox-dir"));
    CHECK_FALSE(has(inherited, "--external-dir"));
    entry.external_dir = external;
    SaveGameSettings(directory, {{{"external_dir", std::string()}}});
    CHECK_FALSE(has(BuildLaunchPlan(cli, tree.path, entry, global).argv, "--external-dir"));
}

TEST_CASE("GUI LaunchPlan emits only the documented run-apk arguments") {
    TemporaryDirectory temporary;
    const auto cli = temporary.path / "bin" / "ogplay";
    const auto entry_dir = temporary.path / "library" / "org.example.game";
    const auto profiles = temporary.path / "profiles";
    const auto external = temporary.path / "external";
    Write(cli, "exe");
    Write(entry_dir / "app/base.apk", "apk");
    std::filesystem::create_directories(profiles);
    std::filesystem::create_directories(external);
    const auto plan =
        ogplay::frontend::BuildLaunchPlan(cli, temporary.path, Entry(entry_dir, external), {.profiles_dir = profiles});
    REQUIRE(plan.argv.size() == 45);
    CHECK(plan.kept_runs == 3);
    CHECK(plan.argv[1] == "--run-game");
    CHECK(plan.argv[3] == "--profiles-dir");
    CHECK(plan.argv[5] == "--external-dir");
    CHECK(plan.argv[7] == "--external-guest-dir");
    CHECK(plan.argv[8] == "/sdcard");
    CHECK(plan.argv[9] == "--cpu-cores");
    CHECK(plan.argv[10] == "1");
    CHECK(plan.argv[11] == "--cpu-frequency-mhz");
    CHECK(plan.argv[12] == "1000");
    CHECK(plan.argv[13] == "--surface-adapt");
    CHECK(plan.argv[14] == "limit");
    CHECK(plan.argv[15] == "--surface-resolution");
    CHECK(plan.argv[16] == "auto");
    CHECK(plan.argv[17] == "--density-dpi");
    CHECK(plan.argv[18] == "auto");
    CHECK(plan.argv[19] == "--max-fps");
    CHECK(plan.argv[20] == "60");
    CHECK(plan.argv[21] == "--play-license");
    CHECK(plan.argv[22] == "licensed");
    CHECK(plan.argv[23] == "--network");
    CHECK(plan.argv[24] == "allow");
    CHECK(plan.argv[25] == "--key-editor-port");
    CHECK(plan.argv[26] == std::to_string(*plan.key_editor_port));
    CHECK(plan.argv[27] == "--sandbox-dir");
    CHECK(plan.argv[28] == std::filesystem::absolute(entry_dir / "storage").lexically_normal().generic_string());
    CHECK(plan.argv[29] == "--library-root");
    CHECK(plan.argv[30] == std::filesystem::absolute(temporary.path).generic_string());
    CHECK(plan.argv[31] == "--installation-id");
    CHECK(plan.argv[32] == "org.example.game");
    CHECK(plan.argv[33] == "--input-config");
    CHECK(plan.argv[35] == "--missing-data-report");
    CHECK(plan.argv[36] ==
          std::filesystem::absolute(entry_dir / "run" / "last-run-missing.json").lexically_normal().generic_string());
    CHECK(plan.argv[37] == "--run-report");
    CHECK(plan.argv[38] ==
          std::filesystem::absolute(entry_dir / "run" / "last-run.json").lexically_normal().generic_string());
    CHECK(plan.argv[39] == "--play-history");
    CHECK(plan.argv[40] == std::filesystem::absolute(entry_dir / "play").lexically_normal().generic_string());
    // The window caption shows the library name, not the stored base.apk.
    CHECK(plan.argv[41] == "--ui-language");
    CHECK(plan.argv[42] == ogplay::app::UiLanguageTag(ogplay::app::SystemUiLanguage()));
    CHECK(plan.argv[43] == "--window-title");
    CHECK(plan.argv[44] == "Game");
    CHECK(plan.package == "org.example.game");
    CHECK(plan.log_path == std::filesystem::absolute(entry_dir / "run" / "last-run.log"));
}

TEST_CASE("INP-5 GUI LaunchPlan always names the instance key layout file") {
    TemporaryDirectory temporary;
    const auto cli = temporary.path / "bin" / "ogplay";
    const auto entry_dir = temporary.path / "library" / "org.example.game";
    const auto external = temporary.path / "external";
    Write(cli, "exe");
    Write(entry_dir / "app/base.apk", "apk");
    std::filesystem::create_directories(external);
    const auto plan = ogplay::frontend::BuildLaunchPlan(cli, temporary.path, Entry(entry_dir, external), {});
    REQUIRE(plan.argv.size() >= 2);
    const auto input = std::find(plan.argv.begin(), plan.argv.end(), "--input-config");
    REQUIRE(input != plan.argv.end());
    REQUIRE(std::next(input) != plan.argv.end());
    CHECK(*std::next(input) == std::filesystem::absolute(entry_dir / "input.toml").lexically_normal().generic_string());
}

TEST_CASE("GUI LaunchPlan fails before spawn for every missing required input") {
    TemporaryDirectory temporary;
    const auto cli = temporary.path / "ogplay";
    const auto entry_dir = temporary.path / "entry";
    Write(cli, "exe");
    Write(entry_dir / "app/base.apk", "apk");
    const auto entry = Entry(entry_dir, temporary.path / "missing-external");
    CHECK_THROWS_AS(static_cast<void>(ogplay::frontend::BuildLaunchPlan(cli, temporary.path, entry, {})),
                    ogplay::app::LibraryError);
    auto damaged = entry;
    damaged.damage_reason = "broken";
    CHECK_THROWS_AS(static_cast<void>(ogplay::frontend::BuildLaunchPlan(cli, temporary.path, damaged, {})),
                    ogplay::app::LibraryError);

    auto valid = Entry(entry_dir, temporary.path / "external");
    std::filesystem::create_directories(*valid.external_dir);
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::frontend::BuildLaunchPlan(temporary.path / "missing-cli", temporary.path, valid, {})),
        ogplay::app::LibraryError);
    std::filesystem::remove(entry_dir / "app/base.apk");
    CHECK_THROWS_AS(static_cast<void>(ogplay::frontend::BuildLaunchPlan(cli, temporary.path, valid, {})),
                    ogplay::app::LibraryError);
    Write(entry_dir / "app/base.apk", "apk");
    CHECK_THROWS_AS(static_cast<void>(ogplay::frontend::BuildLaunchPlan(
                        cli, temporary.path, valid, {.profiles_dir = temporary.path / "missing-profiles"})),
                    ogplay::app::LibraryError);
    CHECK_THROWS_AS(static_cast<void>(ogplay::frontend::BuildLaunchPlan(cli, {}, valid, {})),
                    ogplay::app::LibraryError);
}

TEST_CASE("BND-42 GUI persists and forwards bounded CPU configuration") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    GameSettings settings{{{"cpu_cores", std::uint32_t{4}}, {"cpu_frequency_mhz", std::uint32_t{1500}}}};
    SaveGameSettings(directory, settings);
    const auto plan = BuildLaunchPlan(cli, tree.path, entry, {});
    for (const auto& [flag, value] : {std::pair{"--cpu-cores", "4"}, std::pair{"--cpu-frequency-mhz", "1500"}}) {
        const auto found = std::find(plan.argv.begin(), plan.argv.end(), flag);
        REQUIRE(found != plan.argv.end());
        REQUIRE(std::next(found) != plan.argv.end());
        CHECK(*std::next(found) == value);
    }
    settings.values["cpu_cores"] = std::uint32_t{33};
    CHECK_THROWS(ValidateGameSettings(settings));
    settings.values["cpu_cores"] = std::uint32_t{1};
    settings.values["cpu_frequency_mhz"] = std::uint32_t{0};
    CHECK_THROWS(ValidateGameSettings(settings));
}

TEST_CASE("BND-43 GUI persists optional execution limits independently of nominal frequency") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    GameSettings settings{{{"cpu_limit_parallelism", true}, {"cpu_max_mticks_per_second", std::uint32_t{20}}}};
    SaveGameSettings(directory, settings);
    const auto plan = BuildLaunchPlan(cli, tree.path, entry, {});
    CHECK(std::find(plan.argv.begin(), plan.argv.end(), "--cpu-limit-parallelism") != plan.argv.end());
    const auto rate = std::find(plan.argv.begin(), plan.argv.end(), "--cpu-max-mticks-per-second");
    REQUIRE(rate != plan.argv.end());
    REQUIRE(std::next(rate) != plan.argv.end());
    CHECK(*std::next(rate) == "20");
    settings.values["cpu_max_mticks_per_second"] = std::uint32_t{10001};
    CHECK_THROWS(ValidateGameSettings(settings));
    SaveGameSettings(directory, {});
    const auto defaults = BuildLaunchPlan(cli, tree.path, entry, {}).argv;
    CHECK(std::find(defaults.begin(), defaults.end(), "--cpu-limit-parallelism") == defaults.end());
    CHECK(std::find(defaults.begin(), defaults.end(), "--cpu-max-mticks-per-second") == defaults.end());
}

TEST_CASE("GUI passes the Google Play switch only when the effective setting turns it off") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    const auto defaults = BuildLaunchPlan(cli, tree.path, entry, {}).argv;
    CHECK(std::find(defaults.begin(), defaults.end(), "--no-google-play") == defaults.end());
    LibraryConfig global;
    SetSetting(global, "google_play", false);
    const auto inherited = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    CHECK(std::find(inherited.begin(), inherited.end(), "--no-google-play") != inherited.end());
    SaveGameSettings(directory, {{{"google_play", true}}});
    const auto overridden = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    CHECK(std::find(overridden.begin(), overridden.end(), "--no-google-play") == overridden.end());
    SaveGameSettings(directory, {{{"google_play", false}}});
    const auto disabled = BuildLaunchPlan(cli, tree.path, entry, {}).argv;
    CHECK(std::find(disabled.begin(), disabled.end(), "--no-google-play") != disabled.end());
    const std::array<std::string_view, 2> args{"game.apk", "--no-google-play"};
    CHECK_FALSE(ParseGameRunArgs(args).google_play);
    const std::array<std::string_view, 1> plain{"game.apk"};
    CHECK(ParseGameRunArgs(plain).google_play);
}

TEST_CASE("GUI passes the Play license answer only when it differs from not licensed") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    // The launcher answers Licensed by default; the CLI default stays not-licensed, so the plan names it.
    const auto defaults = BuildLaunchPlan(cli, tree.path, entry, {}).argv;
    const auto default_flag = std::find(defaults.begin(), defaults.end(), "--play-license");
    REQUIRE(default_flag != defaults.end());
    REQUIRE(std::next(default_flag) != defaults.end());
    CHECK(*std::next(default_flag) == "licensed");
    LibraryConfig global;
    SetSetting(global, "google_play_license", std::string("error-contacting-server"));
    const auto inherited = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    const auto inherited_flag = std::find(inherited.begin(), inherited.end(), "--play-license");
    REQUIRE(inherited_flag != inherited.end());
    REQUIRE(std::next(inherited_flag) != inherited.end());
    CHECK(*std::next(inherited_flag) == "error-contacting-server");
    // A game choosing the CLI default passes no flag.
    SaveGameSettings(directory, {{{"google_play_license", std::string("not-licensed")}}});
    const auto unlicensed = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    CHECK(std::find(unlicensed.begin(), unlicensed.end(), "--play-license") == unlicensed.end());
    const std::array<std::string_view, 3> args{"game.apk", "--play-license", "error-contacting-server"};
    CHECK(ParseGameRunArgs(args).play_license == "error-contacting-server");
    const std::array<std::string_view, 1> plain{"game.apk"};
    CHECK(ParseGameRunArgs(plain).play_license == "not-licensed");
    const std::array<std::string_view, 3> invalid{"game.apk", "--play-license", "1"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(invalid)), std::invalid_argument);
}

TEST_CASE("GUI enables local Play license verification only for effective licensed games") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig global;
    const auto enabled = [&] {
        const auto args = BuildLaunchPlan(cli, tree.path, entry, global).argv;
        return std::find(args.begin(), args.end(), "--play-license-compat") != args.end();
    };
    CHECK_FALSE(enabled());
    SetSetting(global, "google_play_license_compat", true);
    CHECK(enabled());
    SaveGameSettings(directory, {{{"google_play_license_compat", false}}});
    CHECK_FALSE(enabled());
    SaveGameSettings(directory, {{{"google_play_license", std::string("not-licensed")}}});
    CHECK_FALSE(enabled());
    SaveGameSettings(directory, {{{"google_play_license", std::string("error-contacting-server")}}});
    CHECK_FALSE(enabled());
    SaveGameSettings(directory, {});
    CHECK(enabled());  // The inherited preference was retained.
    SetSetting(global, "google_play", false);
    CHECK_FALSE(enabled());
    SetSetting(global, "google_play", true);
    CHECK(enabled());
    const std::array<std::string_view, 4> args{"game.apk", "--play-license", "licensed", "--play-license-compat"};
    const auto options = ParseGameRunArgs(args);
    CHECK(options.play_license_compat);
    const auto formatted = FormatGameRunArgs(options);
    const std::vector<std::string_view> views(formatted.begin(), formatted.end());
    CHECK(ParseGameRunArgs(views).play_license_compat);
}

TEST_CASE("GUI inherits and overrides the simulated Google account including an empty name") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig global;
    const auto launch = [&] {
        const auto args = BuildLaunchPlan(cli, tree.path, entry, global).argv;
        REQUIRE(args.size() >= 3);
        const std::vector<std::string_view> views(args.begin() + 2, args.end());
        return ParseGameRunArgs(views);
    };
    CHECK(launch().google_account == "OGPlayer@example.com");
    SetSetting(global, "google_play_account", std::string("custom@example.org"));
    CHECK(launch().google_account == "custom@example.org");
    SaveGameSettings(directory, {{{"google_play_account", std::string()}}});
    CHECK(launch().google_account.empty());
    SaveGameSettings(directory, {{{"google_play_account", std::string("game@example.org")}}});
    CHECK(launch().google_account == "game@example.org");
    SetSetting(global, "google_play", false);
    const auto disabled = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    CHECK(std::find(disabled.begin(), disabled.end(), "game@example.org") == disabled.end());
    CHECK_THROWS_AS(SetSetting(global, "google_play_account", std::string("bad name")), std::invalid_argument);
    const std::array<std::string_view, 3> invalid{"game.apk", "--google-account", "--no-google-play"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(invalid)), std::invalid_argument);
}

TEST_CASE("GUI passes the Play billing answer only when it is unavailable") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay", directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    const auto defaults = BuildLaunchPlan(cli, tree.path, entry, {}).argv;
    CHECK(std::find(defaults.begin(), defaults.end(), "--play-billing") == defaults.end());
    LibraryConfig global;
    SetSetting(global, "google_play_billing", std::string("unavailable"));
    const auto inherited = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    const auto flag = std::find(inherited.begin(), inherited.end(), "--play-billing");
    REQUIRE(flag != inherited.end());
    REQUIRE(std::next(flag) != inherited.end());
    CHECK(*std::next(flag) == "unavailable");
    const std::array<std::string_view, 3> args{"game.apk", "--play-billing", "unavailable"};
    CHECK_FALSE(ParseGameRunArgs(args).play_billing_available);
    const std::array<std::string_view, 1> plain{"game.apk"};
    CHECK(ParseGameRunArgs(plain).play_billing_available);
    // A game overriding the global choice back to available passes no flag.
    SaveGameSettings(directory, {{{"google_play_billing", std::string("available")}}});
    const auto available = BuildLaunchPlan(cli, tree.path, entry, global).argv;
    CHECK(std::find(available.begin(), available.end(), "--play-billing") == available.end());
    const std::array<std::string_view, 3> invalid{"game.apk", "--play-billing", "0"};
    CHECK_THROWS_AS(static_cast<void>(ParseGameRunArgs(invalid)), std::invalid_argument);
}

TEST_CASE("GUI launch tracker rejects duplicates and returns exact exits") {
    ogplay::frontend::LaunchTracker tracker;
    tracker.Begin("org.example.b", "b.log");
    tracker.Begin("org.example.a", "a.log");
    CHECK(tracker.IsRunning("org.example.a"));
    CHECK(tracker.RunningPackages() == std::vector<std::string>{"org.example.a", "org.example.b"});
    CHECK_THROWS_AS(tracker.Begin("org.example.a", "again.log"), ogplay::app::LibraryError);
    const auto result = tracker.Finish("org.example.a", 17);
    CHECK(result.package == "org.example.a");
    CHECK(result.exit_code == 17);
    CHECK(result.log_path == "a.log");
    CHECK_FALSE(tracker.IsRunning("org.example.a"));
}

TEST_CASE("GUI launch log tail is bounded by lines and bytes") {
    TemporaryDirectory temporary;
    const auto log = temporary.path / "last-run.log";
    Write(log, "one\ntwo\nthree\nfour\n");
    CHECK(ogplay::frontend::ReadLogTail(log, 2, 1024) == "three\nfour\n");
    CHECK(ogplay::frontend::ReadLogTail(log, 20, 5) == "four\n");
    Write(log, "prefix\n中文\n");
    CHECK(ogplay::frontend::ReadLogTail(log, 20, 5) == "文\n");
    CHECK(ogplay::frontend::ReadLogTail(temporary.path / "missing") == "");
    Write(log, "info boot\nfatal guest.liblog mono assertion\nerror guest.liblog Unity [EGL] Failed to create surface\n"
               "info APK session stopped presented=0\nerror guest exited before the first presented frame\n");
    const auto tail = ogplay::frontend::ReadLogTail(log);
    CHECK(tail.find("fatal guest.liblog mono assertion") != std::string::npos);
    CHECK(tail.find("Unity [EGL] Failed to create surface") != std::string::npos);
}

TEST_CASE("GUI Dashboard probe rejects foreign process and malformed protocol") {
    using ogplay::frontend::DecodeDashboardProbe;
    const std::string good = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n";
    const std::string body = R"({"jsonrpc":"2.0","id":1,"result":{"schema_version":1,"process_id":123}})";
    CHECK(DecodeDashboardProbe(good + body, 123).ready);
    CHECK_FALSE(DecodeDashboardProbe(good + body, 124).ready);
    CHECK_FALSE(DecodeDashboardProbe(good + body, 0).ready);
    CHECK_FALSE(DecodeDashboardProbe("HTTP/1.1 404 Not Found\r\n\r\n" + body, 123).ready);
    CHECK_FALSE(DecodeDashboardProbe(good + "{}", 123).ready);
    CHECK_FALSE(DecodeDashboardProbe(good + "{", 123).ready);
    CHECK_FALSE(DecodeDashboardProbe(good + body + std::string(8192, ' '), 123).ready);
    CHECK_FALSE(DecodeDashboardProbe(good + R"({"id":1,"result":{"schema_version":1,"process_id":123}})", 123).ready);
    CHECK_FALSE(
        DecodeDashboardProbe(good + R"({"jsonrpc":"2.0","id":1,"result":{"schema_version":2,"process_id":123}})", 123)
            .ready);
}

TEST_CASE("INP-7 GUI LaunchPlan gives every game a key editor port and a token outside argv") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto cli = tree.path / "ogplay";
    const auto directory = tree.path / "library" / "org.example.game";
    Write(cli, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig config;
    const auto plan = BuildLaunchPlan(cli, tree.path, entry, config);
    REQUIRE(plan.key_editor_port.has_value());
    CHECK(*plan.key_editor_port != 0);
    CHECK(plan.control_token.size() == 32);
    CHECK(std::find(plan.argv.begin(), plan.argv.end(), plan.control_token) == plan.argv.end());
    CHECK(BuildLaunchPlan(cli, tree.path, entry, config).control_token != plan.control_token);
    SetSetting(config, "mcp_enabled", true);
    SetSetting(config, "mcp_port", std::uint32_t{12345});
    const auto with_mcp = BuildLaunchPlan(cli, tree.path, entry, config);
    CHECK(with_mcp.key_editor_port == std::optional<std::uint16_t>{std::uint16_t{12345}});
    const auto preflight = BuildLaunchPlan(cli, tree.path, entry, config, LaunchMode::preflight);
    CHECK_FALSE(preflight.key_editor_port);
    CHECK(preflight.control_token.empty());
    CHECK(std::find(preflight.argv.begin(), preflight.argv.end(), "--key-editor-port") == preflight.argv.end());
}

TEST_CASE("display user settings resolve game over global over defaults") {
    using namespace ogplay::frontend;
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto executable = tree.path / "ogplay";
    const auto directory = tree.path / "library/org.example.game";
    Write(executable, "exe");
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig global;
    auto launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK_FALSE(launch.options.surface_size_explicit);
    CHECK(launch.options.surface_width == 1280);
    CHECK(launch.options.surface_height == 720);
    CHECK(launch.options.surface_resolution == SurfaceResolution::automatic);
    CHECK(launch.options.density_auto);
    CHECK(launch.options.density_dpi == 320);
    CHECK(launch.options.supersample_factor == 1);
    CHECK(launch.options.max_fps == 60);
    // The FPS counter is off by default; its corner follows the global setting unless the game sets its own.
    CHECK_FALSE(launch.options.fps_overlay.has_value());
    SetSetting(global, "fps_overlay", true);
    CHECK(ResolveLaunch(LibraryStore(tree.path), entry, global).options.fps_overlay == OverlayCorner::top_right);
    SaveGameSettings(directory, {{{"fps_overlay_position", std::string("bottom-right")}}});
    CHECK(ResolveLaunch(LibraryStore(tree.path), entry, global).options.fps_overlay == OverlayCorner::bottom_right);
    SaveGameSettings(directory, {{{"fps_overlay", false}}});
    CHECK_FALSE(ResolveLaunch(LibraryStore(tree.path), entry, global).options.fps_overlay.has_value());
    SaveGameSettings(directory, {});
    SetSetting(global, "fps_overlay", false);
    // Presets: a short side and an aspect; 跟随屏幕 leaves the long side to the game process.
    CHECK(launch.options.surface_adaptation == (FindSetting("screen_aspect").initial == SettingValue("screen")
                                                    ? SurfaceAdaptation::follow
                                                    : SurfaceAdaptation::limit));
    SetSetting(global, "screen_aspect", std::string("16:9"));
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.surface_adaptation == SurfaceAdaptation::limit);
    SaveGameSettings(directory,
                     {{{"screen_resolution", std::string("480p")}, {"screen_aspect", std::string("19.5:9")}}});
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK_FALSE(launch.options.surface_size_explicit);
    CHECK(launch.options.surface_resolution == SurfaceResolution::fixed);
    CHECK(launch.options.surface_width == 1040);
    CHECK(launch.options.surface_height == 480);
    SaveGameSettings(directory,
                     {{{"screen_resolution", std::string("1440p")}, {"screen_aspect", std::string("screen")}}});
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.surface_adaptation == SurfaceAdaptation::follow);
    CHECK(launch.options.surface_height == 1440);
    SaveGameSettings(directory, {{{"screen_resolution", std::string("native")}}});
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.surface_resolution == SurfaceResolution::native);
    CHECK_FALSE(launch.options.surface_size_explicit);
    SaveGameSettings(directory, {});
    // A size typed in is used as set: no limit, no aspect.
    SetSetting(global, "screen_resolution", std::string("custom"));
    CHECK(ResolveLaunch(LibraryStore(tree.path), entry, global).options.surface_adaptation == SurfaceAdaptation::none);
    SetSetting(global, "screen_width", std::uint32_t{960});
    SetSetting(global, "screen_height", std::uint32_t{540});
    SetSetting(global, "screen_density", std::string("custom"));
    SetSetting(global, "density_dpi", std::uint32_t{240});
    SetSetting(global, "supersample", std::uint32_t{2});
    SetSetting(global, "max_fps", std::string("30"));
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.max_fps == 30);
    CHECK_FALSE(launch.options.surface_size_explicit);
    CHECK(launch.options.surface_width == 960);
    CHECK(launch.options.surface_height == 540);
    CHECK(launch.options.density_dpi == 240);
    CHECK(launch.options.supersample_factor == 2);
    SaveGameSettings(directory, {{{"screen_width", std::uint32_t{1024}},
                                  {"screen_height", std::uint32_t{600}},
                                  {"density_dpi", std::uint32_t{160}},
                                  {"supersample", std::uint32_t{3}},
                                  {"max_fps", std::string("unlimited")}}});
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.max_fps == 0);
    CHECK(launch.options.surface_size_explicit);
    CHECK(launch.options.surface_width == 1024);
    CHECK(launch.options.surface_height == 600);
    CHECK(launch.options.density_dpi == 160);
    CHECK(launch.options.supersample_factor == 3);
    const auto argv = FormatGameRunArgs(launch.options);
    CHECK(std::find(argv.begin(), argv.end(), "--surface-width") != argv.end());
    CHECK(std::find(argv.begin(), argv.end(), "600") != argv.end());
    const auto density = std::find(argv.begin(), argv.end(), "--density-dpi");
    REQUIRE(density != argv.end());
    CHECK(*std::next(density) == "160");
    SaveGameSettings(directory, {});
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK_FALSE(launch.options.surface_size_explicit);
    CHECK(launch.options.surface_width == 960);
    CHECK(launch.options.density_dpi == 240);
    SaveGameSettings(directory, {{{"screen_width", std::uint32_t{1280}}}});
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.surface_size_explicit);
    ApplyStartupOrientation(launch.options, 1);
    CHECK(launch.options.surface_width == 1280);
    CHECK(launch.options.surface_height == 540);
    CHECK_THROWS(SetSetting(global, "screen_width", std::uint32_t{0}));
    CHECK_THROWS(SetSetting(global, "screen_height", std::uint32_t{4097}));
    CHECK_THROWS(SetSetting(global, "density_dpi", std::uint32_t{71}));
    CHECK_THROWS(ValidateGameSettings({{{"screen_width", std::uint32_t{0}}}}));
    CHECK_THROWS(ValidateGameSettings({{{"screen_height", std::uint32_t{4097}}}}));
    CHECK_THROWS(ValidateGameSettings({{{"density_dpi", std::uint32_t{1281}}}}));
}

TEST_CASE("VFS-09 external guest mount is per installation and resolves user overrides") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryStore store(tree.path);
    const auto directory = store.EntriesRoot() / "org.example.game";
    const auto external = tree.path / "external";
    std::filesystem::create_directories(external);
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, external);
    CHECK(ResolveLaunch(store, entry, {}).options.external_guest_directory == "/sdcard");
    GameSettings settings{{{"external_guest_dir", std::string("/sdcard/Other")}}};
    SaveGameSettings(directory, settings);
    const auto resolved = ResolveLaunch(store, entry, {});
    CHECK(resolved.options.external_guest_directory == "/sdcard/Other");
    const auto args = FormatGameRunArgs(resolved.options);
    const std::vector<std::string_view> views(args.begin(), args.end());
    CHECK(ParseGameRunArgs(views) == resolved.options);
    for (const auto invalid : {"/", "/data/other", "/sdcard2/game", "/sdcard/../data", "/sdcard/a/./b", "/sdcard//a",
                               "relative", "/sdcard/a\\b"}) {
        settings.values["external_guest_dir"] = std::string(invalid);
        CHECK_THROWS(ValidateGameSettings(settings));
    }
    settings.values = {{"external_dir", std::string()}};
    SaveGameSettings(directory, settings);
    CHECK_FALSE(ResolveLaunch(store, entry, {}).options.external_guest_directory);
}

TEST_CASE("running icon follows the entry icon and the global style") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto directory = tree.path / "library/org.example.game";
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryConfig global;
    CHECK_FALSE(ResolveLaunch(LibraryStore(tree.path), entry, global).options.window_icon.has_value());
    Write(directory / "app/icon.png", "png");
    auto launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    REQUIRE(launch.options.window_icon.has_value());
    CHECK(launch.options.window_icon->filename() == "icon.png");
    CHECK(launch.options.window_icon_style == RunningIconStyle::badge);
    const auto default_argv = FormatGameRunArgs(launch.options);
    CHECK(std::find(default_argv.begin(), default_argv.end(), "--window-icon-style") == default_argv.end());
    SetSetting(global, "running_icon", std::string("cradle"));
    launch = ResolveLaunch(LibraryStore(tree.path), entry, global);
    CHECK(launch.options.window_icon_style == RunningIconStyle::cradle);
    const auto argv = FormatGameRunArgs(launch.options);
    const auto style = std::find(argv.begin(), argv.end(), "--window-icon-style");
    REQUIRE(style != argv.end());
    CHECK(*std::next(style) == "cradle");
    CHECK_THROWS(SetSetting(global, "running_icon", std::string("plain")));
}

TEST_CASE("gui_launch resolves UI language for the process and localized window name") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto directory = tree.path / "library/org.example.game";
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    entry.metadata->localized_names = {{"zh", "中文游戏"}, {"en", "English Game"}};
    LibraryConfig config;
    LibraryStore store(tree.path);
    const auto executable = tree.path / "ogplay";
    Write(executable, "exe");
    for (const auto tag : {"zh-CN", "zh-TW", "en-US", "system"}) {
        SetSetting(config, "language", std::string(tag));
        const auto resolved = ResolveLaunch(store, entry, config);
        const auto language = ResolveUiLanguage(tag);
        CHECK(resolved.options.ui_language == language);
        if (language == UiLanguage::zh_CN || language == UiLanguage::zh_TW || language == UiLanguage::en_US)
            CHECK(resolved.options.window_title == (language == UiLanguage::en_US ? "English Game" : "中文游戏"));
        const auto args = FormatGameRunArgs(resolved.options);
        const auto flag = std::find(args.begin(), args.end(), "--ui-language");
        REQUIRE(flag != args.end());
        CHECK(*std::next(flag) == UiLanguageTag(language));
        CHECK(ogplay::frontend::BuildLaunchPlan(executable, tree.path, entry, config).ui_language == language);
    }
}

TEST_CASE("gui_launch app language inherits global settings with an explicit follow UI choice") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto directory = tree.path / "library/org.example.game";
    Write(directory / "app/base.apk", "apk");
    auto entry = Entry(directory, {});
    entry.external_dir.reset();
    LibraryStore store(tree.path);
    LibraryConfig config;
    SetSetting(config, "language", std::string("zh-CN"));
    CHECK(std::get<std::string>(Setting(config, "locale")) == "ui");
    CHECK_FALSE(ResolveLaunch(store, entry, config).options.app_language);
    SetSetting(config, "locale", std::string("en-US"));
    CHECK(ResolveLaunch(store, entry, config).options.app_language == UiLanguage::en_US);
    GameSettings settings;
    settings.values["locale"] = std::string("zh-CN");
    SaveGameSettings(directory, settings);
    auto launch = ResolveLaunch(store, entry, config);
    CHECK(launch.options.app_language == UiLanguage::zh_CN);
    CHECK(launch.options.ui_language == UiLanguage::zh_CN);
    settings.values["locale"] = std::string("ui");
    SaveGameSettings(directory, settings);
    CHECK_FALSE(ResolveLaunch(store, entry, config).options.app_language);
    settings.values.clear();
    SaveGameSettings(directory, settings);
    CHECK(ResolveLaunch(store, entry, config).options.app_language == UiLanguage::en_US);
    SetSetting(config, "locale", std::string("ja-JP"));
    CHECK(ResolveLaunch(store, entry, config).options.app_language == UiLanguage::ja_JP);
    SetSetting(config, "locale", std::string("en-US"));
    CHECK_THROWS(SetSetting(config, "locale", std::string("de-DE")));
    settings.values["locale"] = std::string("invalid");
    CHECK_THROWS(SaveGameSettings(directory, settings));
    Write(directory / "settings.toml", "schema = 1\nlocale = \"\"\n");
    CHECK_FALSE(LoadGameSettings(directory).values.contains("locale"));
    CHECK(ResolveLaunch(store, entry, config).options.app_language == UiLanguage::en_US);
    // The former reserved device_preset row saved an empty string; it now means the inherited preset.
    CHECK(ResolveLaunch(store, entry, config).options.device_preset == "gt-i9300");
    Write(directory / "settings.toml", "schema = 1\ndevice_preset = \"\"\n");
    CHECK_FALSE(LoadGameSettings(directory).values.contains("device_preset"));
    SetSetting(config, "device_preset", std::string("gt-i9500"));
    CHECK(ResolveLaunch(store, entry, config).options.device_preset == "gt-i9500");
    CHECK_THROWS(SetSetting(config, "device_preset", std::string("pixel")));
}

TEST_CASE("run logs rotate with their reports and keep the configured number") {
    TemporaryDirectory temporary;
    const auto& run = temporary.path;
    const auto read = [&](const char* name) {
        std::ifstream input(run / name);
        std::string text;
        std::getline(input, text);
        return text;
    };
    for (const auto* text : {"1", "2", "3", "4"}) {
        REQUIRE(ogplay::app::RotateRunLogs(run, 3));
        Write(run / "last-run.log", text);
        Write(run / "last-run.json", text);
    }
    for (const std::string extension : {".log", ".json"}) {
        CHECK(read(("last-run" + extension).c_str()) == "4");
        CHECK(read(("last-run.1" + extension).c_str()) == "3");
        CHECK(read(("last-run.2" + extension).c_str()) == "2");
        CHECK_FALSE(std::filesystem::exists(run / ("last-run.3" + extension)));
    }
    // A preflight is no run; a lower limit also removes what the higher one kept.
    CHECK(ogplay::app::RotateRunLogs(run, 0));
    CHECK(read("last-run.log") == "4");
    CHECK(ogplay::app::RotateRunLogs(run, 1));
    CHECK(std::filesystem::is_empty(run));
}

TEST_CASE("run log excerpt keeps start, fault and end within its limit") {
    std::string log;
    for (int i = 0; i < 5000; ++i)
        log += i == 2500 ? "t error [f=1] frontend.run_apk.fault the fault\n" : "line " + std::to_string(i) + "\n";
    const auto excerpt = ogplay::app::ExcerptRunLog(log, 50'000);
    CHECK(excerpt.starts_with("line 0\n"));
    CHECK(excerpt.ends_with("line 4999\n"));
    CHECK(excerpt.find("line 2499\nt error [f=1] frontend.run_apk.fault the fault\nline 2501\n") != std::string::npos);
    CHECK(excerpt.find("lines omitted") != std::string::npos);
    // Too small for everything: the fault stays.
    const auto small = ogplay::app::ExcerptRunLog(log, 400);
    CHECK(small.size() <= 400);
    CHECK(small.find("the fault") != std::string::npos);
    CHECK(ogplay::app::ExcerptRunLog(std::string(1'000'000, 'x'), 2000).size() <= 2000);
}

TEST_CASE("diagnostic report hides user folders and leaves guest paths alone") {
    using ogplay::app::RedactUserPaths;
    CHECK(RedactUserPaths("/srv/people/ann/lib /srv/people/anna/lib", "/srv/people/ann") ==
          "~/lib /srv/people/anna/lib");
    CHECK(RedactUserPaths("a=/home/bob b=D:/Users/Bob Lee/x", "") == "a=~ b=~/x");
    CHECK(RedactUserPaths("/data/home/save /data/data/org.example/files", "/data") ==
          "/data/home/save /data/data/org.example/files");
}
