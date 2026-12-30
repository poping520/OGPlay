#include <doctest/doctest.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <exception>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ogplay/app/library.h"
#include "ogplay/app/demo_games.h"
#include "apk_fixture.h"

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<std::uint64_t> sequence{};
        path = std::filesystem::temp_directory_path() /
               ("ogplay-gui-model-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "-" + std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        static_cast<void>(std::filesystem::remove_all(path, error));
    }

    std::filesystem::path path;
};

void Append(const std::filesystem::path& path, const std::string_view text) {
    std::ofstream output(path, std::ios::binary | std::ios::app);
    output << text;
    REQUIRE(output.good());
}

void Write(const std::filesystem::path& path, const std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(output);
}

std::string Read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

ogplay::app::LibraryMetadata Metadata() {
    return {
        .package = "org.example.game",
        .display_name = "示例游戏",
        .version_code = 42,
        .version_name = "1.2.3",
        .imported_at = "2026-08-13T12:00:00Z",
        .profile_id = "example_profile",
    };
}

}  // namespace

TEST_CASE("GUI config is strict and round-trips UTF-8 paths") {
    TemporaryDirectory tree;
    CHECK(ogplay::app::LoadLibraryConfig(tree.path) == ogplay::app::LibraryConfig{});

    const ogplay::app::LibraryConfig config{
        .profiles_dir = std::filesystem::absolute(tree.path / std::filesystem::path(std::u8string(u8"配置"))),
    };
    ogplay::app::SaveLibraryConfig(tree.path, config);
    CHECK(ogplay::app::LoadLibraryConfig(tree.path) == config);
    ogplay::app::SaveLibraryConfig(tree.path, config);
    CHECK(ogplay::app::LoadLibraryConfig(tree.path) == config);

    Write(tree.path / "config.toml", "schema = 1\n");
    try {
        static_cast<void>(ogplay::app::LoadLibraryConfig(tree.path));
        FAIL("damaged config should fail");
    } catch (const ogplay::app::LibraryError& error) {
        CHECK(error.Code() == ogplay::app::LibraryErrorCode::corrupt_config);
    }
}

TEST_CASE("Sizes saved before the screen presets keep showing as set") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    // Every settings save wrote the old 1280×720 default: it gives way to the presets.
    Write(tree.path / "config.toml", "schema = 2\nscreen_width = 1280\nscreen_height = 720\n");
    CHECK(LoadLibraryConfig(tree.path).values.empty());
    Write(tree.path / "config.toml", "schema = 2\nscreen_width = 960\nscreen_height = 720\n");
    CHECK(Setting(LoadLibraryConfig(tree.path), "screen_resolution") == SettingValue(std::string("custom")));
    Write(tree.path / "config.toml", "schema = 2\nscreen_resolution = \"1080p\"\nscreen_width = 960\n");
    CHECK(Setting(LoadLibraryConfig(tree.path), "screen_resolution") == SettingValue(std::string("1080p")));
    // A game's own size, even the old default, is the size the user chose for it.
    const auto game = tree.path / "game";
    std::filesystem::create_directories(game);
    Write(game / "settings.toml", "schema = 1\nscreen_width = 1280\n");
    const auto settings = LoadGameSettings(game);
    CHECK(settings.values.at("screen_resolution") == SettingValue(std::string("custom")));
    CHECK(settings.values.at("screen_width") == SettingValue(std::uint32_t{1280}));
}

TEST_CASE("Resolution and density saved before the automatic defaults give way to them") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto global = [&](const std::string& text) {
        Write(tree.path / "config.toml", "schema = 2\n" + text);
        const auto config = LoadLibraryConfig(tree.path);
        return std::pair{Setting(config, "screen_resolution"), Setting(config, "screen_density")};
    };
    const SettingValue automatic{std::string("auto")}, custom{std::string("custom")};
    // Every settings save wrote these defaults; the stored custom size stays unused.
    CHECK(global("screen_resolution = \"720p\"\nscreen_width = 960\ndensity_dpi = 320\n") ==
          std::pair{automatic, automatic});
    CHECK(global("screen_resolution = \"1080p\"\ndensity_dpi = 240\n") ==
          std::pair{SettingValue(std::string("1080p")), custom});
    // Written since: 720p is the user's choice.
    CHECK(global("screen_resolution = \"720p\"\nscreen_density = \"auto\"\ndensity_dpi = 320\n") ==
          std::pair{SettingValue(std::string("720p")), automatic});
    const auto game = tree.path / "game";
    std::filesystem::create_directories(game);
    Write(game / "settings.toml", "schema = 1\nscreen_resolution = \"720p\"\ndensity_dpi = 320\n");
    const auto settings = LoadGameSettings(game);
    CHECK(settings.values.at("screen_resolution") == SettingValue(std::string("720p")));
    CHECK(settings.values.at("screen_density") == custom);
}

TEST_CASE("GUI settings validate every configured directory before save") {
    TemporaryDirectory tree;
    const auto profiles = tree.path / "profiles";
    std::filesystem::create_directories(profiles);
    CHECK_NOTHROW(ogplay::app::ValidateLibraryConfigDirectories({}));
    CHECK_NOTHROW(ogplay::app::ValidateLibraryConfigDirectories({.profiles_dir = profiles}));
    try {
        ogplay::app::ValidateLibraryConfigDirectories({.profiles_dir = tree.path / "missing"});
        FAIL("missing Profile directory should fail");
    } catch (const ogplay::app::LibraryError& error) {
        CHECK(error.Code() == ogplay::app::LibraryErrorCode::not_found);
        CHECK(error.Path() == tree.path / "missing");
    }
}

TEST_CASE("GUI config recovers an interrupted replacement backup") {
    TemporaryDirectory tree;
    const auto profiles = std::filesystem::absolute(tree.path / "profiles");
    std::filesystem::create_directories(profiles);
    ogplay::app::SaveLibraryConfig(tree.path, {.profiles_dir = profiles});
    std::filesystem::rename(tree.path / "config.toml", tree.path / "config.toml.bak");
    // Shared-lock readers use the backup read-only; the next save republishes it.
    const auto recovered = ogplay::app::LoadLibraryConfig(tree.path);
    CHECK(recovered.profiles_dir == profiles);
    CHECK_FALSE(std::filesystem::exists(tree.path / "config.toml"));
    CHECK(std::filesystem::is_regular_file(tree.path / "config.toml.bak"));
    ogplay::app::SaveLibraryConfig(tree.path, recovered);
    CHECK(std::filesystem::is_regular_file(tree.path / "config.toml"));
    CHECK_FALSE(std::filesystem::exists(tree.path / "config.toml.bak"));
    CHECK(ogplay::app::LoadLibraryConfig(tree.path).profiles_dir == profiles);
}

TEST_CASE("GUI schema two validates typed settings without replacing good config") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryConfig config;
    SetSetting(config, "theme", std::string("light"));
    SetSetting(config, "supersample", std::uint32_t{3});
    SetSetting(config, "mute", true);
    SaveLibraryConfig(tree.path, config);
    CHECK(LoadLibraryConfig(tree.path) == config);
    CHECK(std::get<bool>(Setting(config, "show_exit_log")));
    CHECK_THROWS(SetSetting(config, "theme", std::string("unknown")));
    CHECK_THROWS(SetSetting(config, "supersample", std::uint32_t{5}));
    CHECK_THROWS(SetSetting(config, "mute", std::string("true")));
    CHECK_THROWS(SetSetting(config, "unknown", true));
    CHECK(LoadLibraryConfig(tree.path) == config);
    auto invalid = config;
    invalid.values["mcp_port"] = std::uint32_t{0};
    CHECK_THROWS(SaveLibraryConfig(tree.path, invalid));
    CHECK(LoadLibraryConfig(tree.path) == config);
    Write(tree.path / "config.toml", "schema = 2\nunknown = true\nmute = true\n");
    LibraryConfig known;
    SetSetting(known, "mute", true);
    CHECK(LoadLibraryConfig(tree.path) == known);
    for (const auto text :
         {"schema = 2\ntheme = true\n", "schema = 2\nsupersample = 0\n", "schema = 1\n", "schema = 3\n"}) {
        Write(tree.path / "config.toml", text);
        CHECK_THROWS(static_cast<void>(LoadLibraryConfig(tree.path)));
    }
}

TEST_CASE("game settings place every field in the global page's group and order") {
    using namespace ogplay::app;
    const auto& globals = SettingDefinitions();
    const auto& games = GameSettingDefinitions();
    const auto global_index = [&](std::string_view key) {
        return std::find_if(globals.begin(), globals.end(), [&](const auto& field) { return field.key == key; });
    };
    // Groups the launcher alone has; every other group is the same section on both pages.
    const std::array<std::string_view, 2> launcher_groups{"general", "diagnostics"};
    std::vector<std::string> global_groups, game_groups;
    for (const auto& field : globals) {
        const bool launcher_group =
            std::find(launcher_groups.begin(), launcher_groups.end(), field.group) != launcher_groups.end();
        if (launcher_group) CHECK_MESSAGE(field.global_only, field.key);
        if (global_groups.empty() || global_groups.back() != field.group) global_groups.push_back(field.group);
    }
    auto previous = globals.begin();
    std::vector<std::string_view> instance_only;
    for (const auto& field : games) {
        if (game_groups.empty() || game_groups.back() != field.group) game_groups.push_back(field.group);
        const auto global = global_index(field.key);
        if (global == globals.end()) {
            instance_only.push_back(field.key);
            continue;
        }
        // A shared field is the global definition itself: same group, label and limits, in the global order.
        CHECK_FALSE(global->global_only);
        CHECK(global->group == field.group);
        CHECK(global->label == field.label);
        CHECK(global->choices == field.choices);
        CHECK(global >= previous);
        previous = global;
    }
    for (const auto& field : globals)
        if (!field.global_only) CHECK_NOTHROW(static_cast<void>(FindGameSetting(field.key)));
    CHECK(instance_only ==
          std::vector<std::string_view>{"external_dir", "external_guest_dir", "ephemeral_sandbox", "mcp_manual_step"});
    // Each group is one block on each page, and the game page keeps the global page's group order.
    for (const auto* groups : {&global_groups, &game_groups}) {
        auto sorted = *groups;
        std::sort(sorted.begin(), sorted.end());
        CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
    }
    std::vector<std::string> shared_groups;
    for (const auto& group : global_groups)
        if (std::find(game_groups.begin(), game_groups.end(), group) != game_groups.end())
            shared_groups.push_back(group);
    CHECK(shared_groups == game_groups);
    CHECK(game_groups == std::vector<std::string>{"display", "data", "input", "audio", "device", "google",
                                                  "performance", "network", "developer"});
}

TEST_CASE("GUI instance settings persist only overrides with strict schema and backup recovery") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    const auto first = tree.path / "first", second = tree.path / "second";
    std::filesystem::create_directories(first);
    std::filesystem::create_directories(second);
    CHECK(LoadGameSettings(first).values.empty());
    GameSettings settings{{{"supersample", std::uint32_t{3}}, {"mute", false}, {"model", std::string("测试机型")}}};
    SaveGameSettings(first, settings);
    CHECK(LoadGameSettings(first) == settings);
    CHECK(LoadGameSettings(second).values.empty());
    auto bad = settings;
    bad.values["supersample"] = std::uint32_t{5};
    CHECK_THROWS(SaveGameSettings(first, bad));
    CHECK(LoadGameSettings(first) == settings);
    std::filesystem::rename(first / "settings.toml", first / "settings.toml.bak");
    CHECK(LoadGameSettings(first) == settings);
    CHECK(std::filesystem::exists(first / "settings.toml.bak"));
    SaveGameSettings(first, settings);
    CHECK_FALSE(std::filesystem::exists(first / "settings.toml.bak"));
    SaveGameSettings(first, {});
    CHECK(std::filesystem::file_size(first / "settings.toml") == std::string_view("schema = 1\n").size());
    Write(first / "settings.toml", "schema = 1\nunknown = true\nmute = false\n");
    CHECK(LoadGameSettings(first) == GameSettings{{{"mute", false}}});
    for (const auto text : {"schema = 2\n", "schema = 1\nmute = 1\n", "schema = 1\nsupersample = 0\n",
                            "schema = 1\nexternal_dir = \"relative\"\n", "schema = 1\nmute = true\nmute = false\n"}) {
        Write(first / "settings.toml", text);
        CHECK_THROWS(static_cast<void>(LoadGameSettings(first)));
    }
}

TEST_CASE("library import atomically copies APK metadata and optional icon") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    Write(source, "apk-bytes");
    const auto external = tree.path / "external-data";
    std::filesystem::create_directories(external);
    Write(external / "keep.dat", "external");

    ogplay::app::LibraryStore store(tree.path / "root");
    const std::vector<std::byte> icon{std::byte{0x89}, std::byte{0x50}};
    store.Import({.source_apk = source,
                  .metadata = Metadata(),
                  .icon_png = icon,
                  .external_dir = std::filesystem::absolute(external),
                  .external_mode = ogplay::app::ExternalDataMode::link},
                 true);

    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    CHECK_FALSE(entries[0].Damaged());
    REQUIRE(entries[0].metadata.has_value());
    CHECK(*entries[0].metadata == Metadata());
    CHECK_FALSE(entries[0].external_dir.has_value());  // only settings.toml names a linked pack
    const auto linked =
        ogplay::app::EffectiveGameEntry(entries[0], ogplay::app::LoadGameSettings(entries[0].directory));
    CHECK(linked.external_dir == std::filesystem::absolute(external));
    CHECK_FALSE(linked.external_owned);
    CHECK(entries[0].icon_png == icon);
    CHECK(std::filesystem::file_size(entries[0].directory / "app/base.apk") == 9);
    CHECK(std::filesystem::file_size(entries[0].directory / "app/icon.png") == 2);
    CHECK(std::filesystem::is_regular_file(external / "keep.dat"));
    CHECK_FALSE(std::filesystem::exists(store.EntriesRoot() / ".org.example.game.importing"));
}

TEST_CASE("library records a copied pack's place in instance.toml and a linked mount in settings.toml") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    const auto pack = tree.path / "pack";
    Write(source, "apk");
    Write(pack / "level.bin", "level");
    ogplay::app::LibraryStore store(tree.path / "root");
    const auto plain = store.Import({.source_apk = source, .metadata = Metadata()}, true);
    const auto copied = store.Import({.source_apk = source,
                                      .metadata = Metadata(),
                                      .external_dir = std::filesystem::absolute(pack),
                                      .external_guest_dir = "/sdcard/Games/Example"},
                                     true);
    const auto linked = store.Import({.source_apk = source,
                                      .metadata = Metadata(),
                                      .external_dir = std::filesystem::absolute(pack),
                                      .external_mode = ogplay::app::ExternalDataMode::link,
                                      .external_guest_dir = "/sdcard/Games/Example"},
                                     true);
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 3);
    const auto find = [&](const std::string& id) {
        return *std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return entry.key == id; });
    };
    CHECK(Read(find(plain).directory / "instance.toml").find("data_dir") == std::string::npos);
    CHECK_FALSE(std::filesystem::exists(find(plain).directory / "settings.toml"));
    CHECK(Read(find(copied).directory / "instance.toml").find("data_dir = \"/sdcard/Games/Example\"") !=
          std::string::npos);
    CHECK_FALSE(std::filesystem::exists(find(copied).directory / "settings.toml"));
    CHECK(find(copied).external_owned);
    CHECK(find(copied).external_guest_dir == "/sdcard/Games/Example");
    CHECK(Read(find(copied).directory / "storage/sdcard/Games/Example/level.bin") == "level");
    CHECK(Read(find(linked).directory / "instance.toml").find("data_dir") == std::string::npos);
    CHECK(ogplay::app::EffectiveGameEntry(find(linked), ogplay::app::LoadGameSettings(find(linked).directory))
              .external_guest_dir == "/sdcard/Games/Example");
}

TEST_CASE("library preserves Android version code zero") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    Write(source, "apk");
    auto metadata = Metadata();
    metadata.version_code = 0;
    ogplay::app::LibraryStore store(tree.path / "root");
    store.Import({.source_apk = source, .metadata = metadata}, true);
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    REQUIRE(entries[0].metadata.has_value());
    CHECK(entries[0].metadata->version_code == 0);
}

TEST_CASE("library assigns a distinct installation id to duplicate packages") {
    TemporaryDirectory tree;
    const auto first = tree.path / "first.apk";
    const auto second = tree.path / "second.apk";
    const auto third = tree.path / "third.apk";
    Write(first, "first");
    Write(second, "second");
    Write(third, "third");
    ogplay::app::LibraryStore store(tree.path / "root");
    store.Import({.source_apk = first, .metadata = Metadata()}, true);

    store.Import({.source_apk = second, .metadata = Metadata()}, true);
    auto missing_version = Metadata();
    missing_version.version_code = 0;
    missing_version.version_name.clear();
    store.Import({.source_apk = third, .metadata = missing_version}, true);
    CHECK(std::filesystem::file_size(store.EntriesRoot() / "org.example.game" / "app/base.apk") == 5);
    CHECK(std::filesystem::file_size(store.EntriesRoot() / "org.example.game-2" / "app/base.apk") == 6);
    CHECK(std::filesystem::file_size(store.EntriesRoot() / "org.example.game-3" / "app/base.apk") == 5);
}

TEST_CASE("library replacement updates only the selected copy and preserves its identity") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryStore store(tree.path / "root");
    const auto source = tree.path / "source.apk";
    Write(source, "old apk");
    const std::vector<std::byte> icon{std::byte{1}, std::byte{2}};
    const LibraryImport initial{.source_apk = source, .metadata = Metadata(), .icon_png = icon};
    const auto first = store.Import(initial, true);
    const auto second = store.Import(initial, true);
    const auto entry = store.EntriesRoot() / second;
    const auto sandbox = entry / "storage";
    const auto identity = Read(sandbox / "identity.toml");
    Write(sandbox / "data/save.dat", "saved progress");
    Write(entry / "settings.toml", "schema = 1\nexternal_guest_dir = \"/sdcard/Old\"\nfuture_option = true\n");
    Write(sandbox / "sdcard/Old/old.obb", "old pack");
    Write(entry / "run/last-run.log", "old log");
    const auto settings = Read(entry / "settings.toml");
    auto updated = Metadata();
    updated.version_code = 0;  // A downgrade is allowed, just like an upgrade.
    updated.version_name = "older";
    updated.display_name = "Updated";
    Write(source, "replacement apk");
    store.Replace(second, {.source_apk = source, .metadata = updated});
    CHECK(Read(entry / "app/base.apk") == "replacement apk");
    CHECK(Read(store.EntriesRoot() / first / "app/base.apk") == "old apk");
    CHECK(Read(entry / "settings.toml") == settings);
    CHECK(Read(sandbox / "sdcard/Old/old.obb") == "old pack");
    CHECK(Read(entry / "run/last-run.log") == "old log");
    CHECK(Read(sandbox / "identity.toml") == identity);
    CHECK(Read(sandbox / "data/save.dat") == "saved progress");
    CHECK_FALSE(std::filesystem::exists(entry / "app/icon.png"));
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 2);
    const auto selected =
        std::find_if(entries.begin(), entries.end(), [&](const auto& item) { return item.key == second; });
    REQUIRE(selected != entries.end());
    CHECK(selected->metadata == updated);
    // An icon from the next APK replaces the placeholder as well.
    store.Replace(second, initial);
    CHECK(Read(entry / "app/icon.png") == std::string("\1\2", 2));
    CHECK(store.Import(initial, true) == "org.example.game-3");
}

TEST_CASE("library import records a device preset and replacement keeps the instance's own") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryStore store(tree.path / "root");
    const auto source = tree.path / "source.apk";
    Write(source, "apk");
    LibraryImport request{.source_apk = source, .metadata = Metadata()};
    const auto plain = store.EntriesRoot() / store.Import(request, true);
    request.device_preset = "tegranote-p1640";
    const auto tegra = store.EntriesRoot() / store.Import(request, true);
    const GameSettings expected{{{"device_preset", std::string("tegranote-p1640")}}};
    CHECK(LoadGameSettings(plain) == GameSettings{});
    CHECK(LoadGameSettings(tegra) == expected);

    SaveGameSettings(plain, {{{"density_dpi", std::uint32_t{240}}}});
    store.Replace(plain.filename().string(), request);
    const auto replaced = LoadGameSettings(plain).values;
    CHECK(std::get<std::uint32_t>(replaced.at("density_dpi")) == 240);
    CHECK(std::get<std::string>(replaced.at("device_preset")) == "tegranote-p1640");
    const GameSettings own{{{"device_preset", std::string("nexus-7-2012")}}};
    SaveGameSettings(tegra, own);
    store.Replace(tegra.filename().string(), request);
    CHECK(LoadGameSettings(tegra) == own);

    request.device_preset = "unknown";
    CHECK_THROWS(static_cast<void>(store.Import(request, true)));
    CHECK(store.LoadEntries().size() == 2);
}

TEST_CASE("library replacement replaces a chosen data pack in copy link and move modes") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryStore store(tree.path / "root");
    const auto source = tree.path / "source.apk";
    const auto pack = tree.path / "pack";
    Write(source, "old apk");
    Write(pack / "new.obb", "new pack");
    auto mode = ExternalDataMode::copy;
    SUBCASE("copy") {
        mode = ExternalDataMode::copy;
    }
    SUBCASE("link") {
        mode = ExternalDataMode::link;
    }
    SUBCASE("move") {
        mode = ExternalDataMode::move;
    }
    const auto id = store.Import({.source_apk = source, .metadata = Metadata()}, true);
    const auto entry = store.EntriesRoot() / id;
    // A copied pack recorded at /sdcard/Old.
    Write(entry / "storage/sdcard/Old/old.obb", "old pack");
    Append(entry / "instance.toml", "data_dir = \"/sdcard/Old\"\n");
    SaveGameSettings(entry, {{{"max_fps", std::string("60")}}});
    const auto identity = Read(entry / "storage/identity.toml");
    store.Replace(id, {.source_apk = source, .metadata = Metadata(), .external_dir = pack, .external_mode = mode});
    const auto settings = LoadGameSettings(entry);
    CHECK(settings.values.at("max_fps") == SettingValue(std::string("60")));
    CHECK_FALSE(settings.values.contains("external_guest_dir"));
    // New data lands like files copied onto a phone: nothing already in storage is deleted.
    CHECK(Read(entry / "storage/sdcard/Old/old.obb") == "old pack");
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    const auto effective = EffectiveGameEntry(entries[0], settings);
    REQUIRE(effective.external_dir);
    CHECK(Read(*effective.external_dir / "new.obb") == "new pack");
    CHECK(effective.external_owned == (mode != ExternalDataMode::link));
    CHECK(effective.external_guest_dir == "/sdcard");
    CHECK(std::filesystem::exists(pack / "new.obb") == (mode != ExternalDataMode::move));
    CHECK(Read(entry / "storage/identity.toml") == identity);
    // An APK-only update also preserves a linked pack and its settings.
    const auto saved_settings = Read(entry / "settings.toml");
    store.Replace(id, {.source_apk = source, .metadata = Metadata()});
    CHECK(Read(entry / "settings.toml") == saved_settings);
    CHECK(Read(*effective.external_dir / "new.obb") == "new pack");
    CHECK_FALSE(std::filesystem::exists(entry / ".replace-backup"));
}

TEST_CASE("library replacement rejects invalid running and cancelled requests without changing the entry") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryStore store(tree.path / "root");
    const auto source = tree.path / "source.apk";
    Write(source, "old apk");
    const auto id = store.Import({.source_apk = source, .metadata = Metadata()}, true);
    const auto entry = store.EntriesRoot() / id;
    const auto metadata = Read(entry / "instance.toml");
    Write(entry / "storage/sdcard/keep.dat", "keep");
    Write(source, "new apk");
    const LibraryImport request{.source_apk = source, .metadata = Metadata()};
    SUBCASE("running") {
        const RunningLease lease(store.Root(), id);
        CHECK_THROWS_AS(store.Replace(id, request), LibraryError);
    }
    SUBCASE("another package") {
        auto other = request;
        other.metadata.package = "org.example.other";
        CHECK_THROWS_AS(store.Replace(id, other), LibraryError);
    }
    SUBCASE("missing APK") {
        std::filesystem::remove(source);
        CHECK_THROWS_AS(store.Replace(id, request), LibraryError);
    }
    SUBCASE("cancel before publication") {
        ImportProgress progress;
        progress.cancel_requested.store(true);
        CHECK_THROWS_AS(store.Replace(id, request, &progress), LibraryError);
    }
    SUBCASE("link into the data being replaced") {
        auto other = request;
        other.external_dir = entry / "storage";
        other.external_mode = ExternalDataMode::link;
        CHECK_THROWS_AS(store.Replace(id, other), LibraryError);
    }
    CHECK(Read(entry / "app/base.apk") == "old apk");
    CHECK(Read(entry / "instance.toml") == metadata);
    CHECK(Read(entry / "storage/sdcard/keep.dat") == "keep");
    CHECK(store.LoadEntries().size() == 1);
    CHECK_FALSE(std::filesystem::exists(entry / ".replace-backup"));
    for (const auto& item : std::filesystem::directory_iterator(store.EntriesRoot()))
        CHECK_FALSE(item.path().filename().string().ends_with(".importing"));
}

#ifndef _WIN32
TEST_CASE("library replacement rolls back files settings and data if publication fails") {
    using namespace ogplay::app;
    TemporaryDirectory tree;
    LibraryStore store(tree.path / "root");
    const auto source = tree.path / "source.apk";
    const auto pack = tree.path / "pack";
    Write(source, "old apk");
    Write(pack / "new.obb", "new pack");
    const auto id = store.Import({.source_apk = source, .metadata = Metadata()}, true);
    const auto entry = store.EntriesRoot() / id;
    Write(entry / "storage/sdcard/Old/old.obb", "old pack");
    Append(entry / "instance.toml", "data_dir = \"/sdcard/Old\"\n");
    SaveGameSettings(entry, {{{"max_fps", std::string("60")}}});
    const auto metadata = Read(entry / "instance.toml");
    const auto settings = Read(entry / "settings.toml");
    // The settings backup is swapped last. ELOOP forces a filesystem error after the
    // APK, metadata and settings have already been swapped, before any data lands.
    std::filesystem::create_symlink("settings.toml.bak", entry / "settings.toml.bak");
    Write(source, "new apk");
    CHECK_THROWS_AS(store.Replace(id, {.source_apk = source, .metadata = Metadata(), .external_dir = pack}),
                    LibraryError);
    CHECK(Read(entry / "app/base.apk") == "old apk");
    CHECK(Read(entry / "instance.toml") == metadata);
    CHECK(Read(entry / "settings.toml") == settings);
    CHECK(Read(entry / "storage/sdcard/Old/old.obb") == "old pack");
    CHECK_FALSE(std::filesystem::exists(entry / "storage/sdcard/new.obb"));
    CHECK(Read(pack / "new.obb") == "new pack");
    CHECK(std::filesystem::is_symlink(entry / "settings.toml.bak"));
    CHECK_FALSE(std::filesystem::exists(entry / ".replace-backup"));
    for (const auto& item : std::filesystem::directory_iterator(store.EntriesRoot()))
        CHECK_FALSE(item.path().filename().string().ends_with(".importing"));
}
#endif

TEST_CASE("concurrent library imports reject busy operations and can be retried") {
    TemporaryDirectory tree;
    const auto first = tree.path / "first.apk";
    const auto second = tree.path / "second.apk";
    Write(first, "first");
    Write(second, "second");
    ogplay::app::LibraryStore store(tree.path / "root");
    std::array<std::exception_ptr, 2> errors{};
    std::thread left([&] {
        try {
            store.Import({.source_apk = first, .metadata = Metadata()}, true);
        } catch (...) {
            errors[0] = std::current_exception();
        }
    });
    std::thread right([&] {
        try {
            store.Import({.source_apk = second, .metadata = Metadata()}, true);
        } catch (...) {
            errors[1] = std::current_exception();
        }
    });
    left.join();
    right.join();
    // Nonblocking OS locks explicitly reject the competing operation. Retrying
    // after it completes allocates the next free installation id.
    const std::array sources{first, second};
    for (std::size_t i = 0; i < errors.size(); ++i)
        if (errors[i]) {
            try {
                std::rethrow_exception(errors[i]);
            } catch (const ogplay::app::LibraryError& e) {
                CHECK(e.Code() == ogplay::app::LibraryErrorCode::busy);
            }
            store.Import({.source_apk = sources[i], .metadata = Metadata()}, true);
        }
    CHECK(std::filesystem::is_directory(store.EntriesRoot() / "org.example.game"));
    CHECK(std::filesystem::is_directory(store.EntriesRoot() / "org.example.game-2"));
    for (const auto id : {"org.example.game", "org.example.game-2"}) {
        const auto storage = store.EntriesRoot() / id / "storage";
        CHECK(std::filesystem::is_regular_file(storage / "identity.toml"));
        CHECK(std::filesystem::is_directory(storage / "data"));
        CHECK(std::filesystem::is_directory(storage / "sdcard"));
    }
}

TEST_CASE("library installation ids fill the smallest hole, counting storage left by removed entries") {
    TemporaryDirectory tree;
    ogplay::app::LibraryStore store(tree.path / "root");
    std::filesystem::create_directories(store.EntriesRoot() / "org.example.game");
    std::filesystem::create_directories(store.EntriesRoot() / "org.example.game-3" / "storage");
    std::filesystem::create_directories(store.EntriesRoot() / "org.example.game.similar");
    CHECK(store.NextInstallationId("org.example.game") == "org.example.game-2");
    std::filesystem::create_directories(store.EntriesRoot() / "org.example.game-2" / "storage");
    CHECK(store.NextInstallationId("org.example.game") == "org.example.game-4");
    std::filesystem::remove_all(store.EntriesRoot() / "org.example.game");
    CHECK(store.NextInstallationId("org.example.game") == "org.example.game");
}

TEST_CASE("library exposes corrupt entries instead of silently skipping them") {
    TemporaryDirectory tree;
    ogplay::app::LibraryStore store(tree.path / "root");
    Write(store.EntriesRoot() / "org.example.bad" / "instance.toml",
          "schema = 1\npackage = \"org.example.other\"\n"
          "display_name = \"Bad\"\nversion_code = 1\nversion_name = \"1\"\n"
          "imported_at = \"now\"\n");
    Write(store.EntriesRoot() / "org.example.bad" / "app/base.apk", "apk");
    Write(store.EntriesRoot() / "org.example.missing" / "instance.toml",
          "schema = 1\npackage = \"org.example.missing\"\n"
          "display_name = \"Missing\"\nversion_code = 1\nversion_name = \"1\"\n"
          "imported_at = \"now\"\nunknown = true\n");

    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].Damaged());
    CHECK(entries[1].Damaged());
    CHECK(entries[0].damage_reason->find("match") != std::string::npos);
    CHECK(entries[1].damage_reason->find("missing") != std::string::npos);
}

TEST_CASE("instance.toml is standard TOML with BCP 47 name tags and keeps keys a later version adds") {
    using namespace ogplay::app;
    for (const auto* tag : {"en", "fil", "zh-TW", "zh-Hant", "zh-Hant-HK", "es-419"}) {
        CAPTURE(tag);
        CHECK(IsLibraryLocaleTag(tag));
    }
    for (const auto* tag :
         {"", "e", "EN", "zh_TW", "zh-", "zh-tw", "zh-hant", "zh-Hant-", "es-41", "zh-TW-x", "de-1996"}) {
        CAPTURE(tag);
        CHECK_FALSE(IsLibraryLocaleTag(tag));
    }

    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    Write(source, "apk");
    LibraryStore store(tree.path / "root");
    auto metadata = Metadata();
    metadata.localized_names = {{"en", "Example"}, {"zh-Hant-HK", "示例遊戲"}, {"es-419", "Juego"}};
    const auto id = store.Import({.source_apk = source, .metadata = metadata}, true);
    const auto entry = store.EntriesRoot() / id;
    const auto text = Read(entry / "instance.toml");
    CHECK(text.find("\ndisplay_name = \"示例游戏\"\n") != std::string::npos);
    CHECK(text.find("\nlocalized_names.zh-Hant-HK = \"示例遊戲\"\n") != std::string::npos);
    CHECK(text.find("display_name.") == std::string::npos);
    auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    REQUIRE(entries[0].metadata.has_value());
    CHECK(entries[0].metadata->localized_names == metadata.localized_names);

    // A key a later OGPlay writes survives this version rewriting the file in place (moving a copied pack).
    Write(entry / "storage/sdcard/Old/old.obb", "old pack");
    Append(entry / "instance.toml", "data_dir = \"/sdcard/Old\"\nfuture.fact = [1, 2]\n");
    static_cast<void>(PatchGameSettings(store, id, {{{"external_guest_dir", std::string("/sdcard/New")}}}, {}));
    const auto rewritten = Read(entry / "instance.toml");
    CHECK(rewritten.find("\ndata_dir = \"/sdcard/New\"\n") != std::string::npos);
    CHECK(rewritten.find("\nfuture.fact = [1, 2]\n") != std::string::npos);
    entries = store.LoadEntries();
    REQUIRE(entries[0].metadata.has_value());
    CHECK(entries[0].metadata->unknown_values == std::map<std::string, std::string>{{"future.fact", "[1, 2]"}});

    // Not TOML (a key that is both a value and a table) and tags outside the grammar make the entry damaged.
    const std::string head = "schema = 1\npackage = \"org.example.old\"\ndisplay_name = \"Old\"\nversion_code = 1\n"
                             "version_name = \"1\"\nimported_at = \"now\"\n";
    Write(store.EntriesRoot() / "org.example.old" / "instance.toml", head + "display_name.zh = \"旧\"\n");
    Write(store.EntriesRoot() / "org.example.old" / "app/base.apk", "apk");
    Write(store.EntriesRoot() / "org.example.tag" / "instance.toml",
          "schema = 1\npackage = \"org.example.tag\"\ndisplay_name = \"Tag\"\nversion_code = 1\n"
          "version_name = \"1\"\nimported_at = \"now\"\nlocalized_names.zh_TW = \"標籤\"\n");
    Write(store.EntriesRoot() / "org.example.tag" / "app/base.apk", "apk");
    entries = store.LoadEntries();
    const auto damage = [&entries](const std::string& key) {
        const auto found = std::ranges::find(entries, key, &LibraryEntry::key);
        REQUIRE(found != entries.end());
        REQUIRE(found->Damaged());
        return *found->damage_reason;
    };
    CHECK(damage("org.example.old").find("both a value and a table") != std::string::npos);
    CHECK(damage("org.example.tag").find("localized name") != std::string::npos);
}

TEST_CASE("library removal never touches a linked folder and keeps storage unless asked") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    const auto external = tree.path / "external";
    Write(source, "apk");
    Write(external / "data.bin", "external");
    ogplay::app::LibraryStore store(tree.path / "root");
    const auto id = store.Import({.source_apk = source,
                                  .metadata = Metadata(),
                                  .external_dir = std::filesystem::absolute(external),
                                  .external_mode = ogplay::app::ExternalDataMode::link},
                                 true);
    const auto entry = store.EntriesRoot() / id;
    Write(entry / "storage/data/save.bin", "save");
    Write(entry / "run/last-run.log", "log");

    store.Remove(id);
    // Storage alone is left, and no longer listed.
    CHECK(store.LoadEntries().empty());
    CHECK(std::filesystem::is_regular_file(entry / "storage/data/save.bin"));
    for (const auto* gone : {"app", "run", "instance.toml", "settings.toml"})
        CHECK_FALSE(std::filesystem::exists(entry / gone));
    CHECK(std::filesystem::is_regular_file(external / "data.bin"));
    CHECK_THROWS_AS(store.Remove("../sandbox"), ogplay::app::LibraryError);
}

TEST_CASE("library cleans all stale import temporary directories") {
    TemporaryDirectory tree;
    ogplay::app::LibraryStore store(tree.path / "root");
    std::filesystem::create_directories(store.EntriesRoot() / ".damaged");
    std::filesystem::create_directories(store.EntriesRoot() / ".org.example.game.importing");

    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    CHECK_FALSE(std::filesystem::exists(store.EntriesRoot() / ".org.example.game.importing"));
    CHECK(entries[0].key == ".damaged");
    CHECK(entries[0].Damaged());
    store.Remove(".damaged");
    CHECK_FALSE(std::filesystem::exists(store.EntriesRoot() / ".damaged"));
}

TEST_CASE("invalid import leaves no temporary library entry") {
    TemporaryDirectory tree;
    ogplay::app::LibraryStore store(tree.path / "root");
    auto metadata = Metadata();
    metadata.display_name.clear();
    CHECK_THROWS_AS(store.Import({.source_apk = tree.path / "missing.apk", .metadata = metadata}, true),
                    ogplay::app::LibraryError);
    CHECK_FALSE(std::filesystem::exists(store.EntriesRoot() / ".org.example.game.importing"));
}

TEST_CASE("library copies a data pack into storage, mounts nothing and moves it with its mount") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    const auto external = tree.path / "download" / "Pack";
    Write(source, "apk");
    Write(external / "data" / "Level1.bin", "level-one");
    Write(external / "Readme.txt", "hi");
    Write(external / "100%" / "con.txt", "odd");
    std::filesystem::create_directories(external / "empty");
    ogplay::app::LibraryStore store(tree.path / "root");
    ogplay::app::ImportProgress progress;
    const auto id = store.Import({.source_apk = source,
                                  .metadata = Metadata(),
                                  .external_dir = std::filesystem::absolute(external),
                                  .external_guest_dir = "/sdcard/Pack"},
                                 true, &progress);

    CHECK(progress.total_bytes == 14);
    CHECK(progress.copied_bytes == 14);
    const auto entry = store.EntriesRoot() / id;
    const auto pack = entry / "storage" / "sdcard" / "Pack";
    CHECK_FALSE(std::filesystem::exists(entry / "settings.toml"));
    CHECK(Read(pack / "data" / "Level1.bin") == "level-one");
    CHECK(Read(pack / "Readme.txt") == "hi");
    CHECK(std::filesystem::is_directory(pack / "empty"));
    // Names land in storage's own host spelling, so the guest reads them back unchanged.
    CHECK(Read(pack / "100%25" / "%63on.txt") == "odd");
    CHECK_FALSE(std::filesystem::exists(tree.path / "root" / "import-staging" / "data-0"));

    // The library copy no longer depends on the selected download directory.
    std::filesystem::remove_all(tree.path / "download");
    auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    REQUIRE(entries[0].metadata.has_value());
    CHECK(entries[0].external_owned);
    CHECK(entries[0].external_dir == pack.lexically_normal());
    // It is already part of the instance's /sdcard: nothing is mounted for it.
    const auto launch = ogplay::app::ResolveLaunch(store, id);
    CHECK_FALSE(launch.options.external_directory.has_value());
    CHECK(launch.options.sandbox_directory == std::filesystem::absolute(entry / "storage").lexically_normal());

    // A different per-game directory links over it; the copy stays in storage.
    const auto other = tree.path / "other";
    std::filesystem::create_directories(other);
    const auto linked = ogplay::app::EffectiveGameEntry(entries[0], {{{"external_dir", other.generic_string()}}});
    CHECK_FALSE(linked.external_owned);
    CHECK(linked.external_dir == other);
    CHECK(linked.external_guest_dir == "/sdcard");

    // Mounting the copy elsewhere moves its files, even into a directory it held.
    for (const auto* guest : {"/sdcard/Games/pack/inner", "/sdcard/games"}) {
        CAPTURE(guest);
        static_cast<void>(
            ogplay::app::PatchGameSettings(store, id, {{{"external_guest_dir", std::string(guest)}}}, {}));
        entries = store.LoadEntries();
        CHECK(entries[0].external_guest_dir == guest);
        CHECK(Read(*entries[0].external_dir / "Readme.txt") == "hi");
        CHECK_FALSE(ogplay::app::LoadGameSettings(entry).values.contains("external_guest_dir"));
    }
    CHECK(Read(entry / "storage/sdcard/Games/Readme.txt") == "hi");
    CHECK_FALSE(std::filesystem::exists(pack));
    {
        const ogplay::app::RunningLease running(store.Root(), id);
        CHECK_THROWS_AS(
            ogplay::app::PatchGameSettings(store, id, {{{"external_guest_dir", std::string("/sdcard")}}}, {}),
            ogplay::app::LibraryError);
    }

    store.Remove(id);
    CHECK(Read(entry / "storage/sdcard/Games/Readme.txt") == "hi");
    CHECK_FALSE(std::filesystem::exists(entry / "instance.toml"));
}

TEST_CASE("owned external data import rejects links, overlap and cancellation") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    Write(source, "apk");
    ogplay::app::LibraryStore store(tree.path / "root");
    const auto owned = [&](const std::filesystem::path& external) {
        return ogplay::app::LibraryImport{
            .source_apk = source, .metadata = Metadata(), .external_dir = std::filesystem::absolute(external)};
    };
    const auto staged_files = [&] {
        std::size_t count = 0;
        const auto staging = tree.path / "root" / "import-staging";
        if (!std::filesystem::exists(staging)) return count;
        for (const auto& item : std::filesystem::recursive_directory_iterator(staging))
            if (item.is_regular_file() && item.path().extension() != ".lock") ++count;
        return count;
    };

    const auto linked = tree.path / "linked";
    Write(linked / "real.bin", "data");
    std::error_code symlink_error;
    // Windows hosts without symlink privilege skip only this case.
    std::filesystem::create_symlink(linked / "real.bin", linked / "alias.bin", symlink_error);
    if (!symlink_error) {
        CHECK_THROWS_AS(store.Import(owned(linked), true), ogplay::app::LibraryError);
    }

    CHECK_THROWS_AS(store.Import(owned(tree.path), true), ogplay::app::LibraryError);

    const auto plain = tree.path / "plain";
    Write(plain / "a.bin", "aaaa");
    ogplay::app::ImportProgress cancelled;
    cancelled.cancel_requested = true;
    try {
        static_cast<void>(store.Import(owned(plain), true, &cancelled));
        FAIL("cancelled import must not publish");
    } catch (const ogplay::app::LibraryError& error) {
        CHECK(std::string(error.what()).find("import_cancelled") != std::string::npos);
    }
    CHECK(store.LoadEntries().empty());
    CHECK(staged_files() == 0);

    // An interrupted import leaves an unlocked staging directory behind.
    Write(tree.path / "root" / "import-staging" / "data-7" / "partial.bin", "partial");
    CHECK(staged_files() == 1);
    static_cast<void>(store.Import(owned(plain), true));
    CHECK(staged_files() == 0);
    CHECK(Read(store.EntriesRoot() / "org.example.game" / "storage" / "sdcard" / "a.bin") == "aaaa");
}

TEST_CASE("re-import adopts storage left by a removed entry and keeps its id") {
    TemporaryDirectory tree;
    const auto source = tree.path / "source.apk";
    const auto pack = tree.path / "pack";
    Write(source, "apk");
    ogplay::app::LibraryStore store(tree.path / "root");
    const auto storage = store.EntriesRoot() / "org.example.game-2" / "storage";
    CHECK(store.Import({.source_apk = source, .metadata = Metadata()}, true) == "org.example.game");
    CHECK(store.Import({.source_apk = source, .metadata = Metadata()}, true) == "org.example.game-2");
    Write(storage / "data" / "save.bin", "progress");
    Write(storage / "sdcard" / "Pack" / "level.bin", "old level");
    Write(storage.parent_path() / "play" / "sessions.jsonl", "{\"start\":5,\"secs\":7}\n");
    const auto identity = Read(storage / "identity.toml");

    store.Remove("org.example.game-2");
    CHECK_FALSE(store.ReusableInstallationId("org.example.other").has_value());
    CHECK(store.ReusableInstallationId("org.example.game") == "org.example.game-2");
    // A data pack copied with the re-import joins what the storage kept.
    Write(pack / "level.bin", "new level");
    Write(pack / "extra.bin", "extra");
    CHECK(store.Import({.source_apk = source,
                        .metadata = Metadata(),
                        .external_dir = std::filesystem::absolute(pack),
                        .external_guest_dir = "/sdcard/pack"},
                       true) == "org.example.game-2");
    CHECK(Read(storage / "data" / "save.bin") == "progress");
    CHECK(std::filesystem::exists(storage.parent_path() / "play" / "sessions.jsonl"));
    CHECK(Read(storage / "identity.toml") == identity);
    CHECK(Read(storage / "sdcard" / "Pack" / "level.bin") == "new level");
    CHECK(Read(storage / "sdcard" / "Pack" / "extra.bin") == "extra");
    CHECK(store.LoadEntries().size() == 2);

    // Deleting saves frees the id; the next import starts from fresh storage.
    store.Remove("org.example.game-2", true);
    CHECK_FALSE(std::filesystem::exists(storage.parent_path()));
    CHECK_FALSE(store.ReusableInstallationId("org.example.game").has_value());
    CHECK(store.Import({.source_apk = source, .metadata = Metadata()}, true) == "org.example.game-2");
    CHECK_FALSE(std::filesystem::exists(storage / "data" / "save.bin"));

    // Storage whose identity names another package is never adopted.
    Write(store.EntriesRoot() / "org.example.game-5" / "storage" / "identity.toml",
          "schema = 1\npackage = \"org.example.other\"\n");
    store.Remove("org.example.game-2", true);
    CHECK_FALSE(store.ReusableInstallationId("org.example.game").has_value());
}

TEST_CASE("bundled demo games seed once while shown and come back when shown again") {
    using namespace ogplay::app;
    TemporaryDirectory root;
    const auto demos_dir = root.path / "demos";
    CHECK(FindBundledDemos(demos_dir, ProfileCatalog{}).empty());
    const auto apk = ogplay::test::MinimalApk();
    Write(demos_dir / "demo.apk", std::string_view(reinterpret_cast<const char*>(apk.data()), apk.size()));
    Write(demos_dir / "readme.txt", "not a demo");
    const auto demos = FindBundledDemos(demos_dir, ProfileCatalog{});
    REQUIRE(demos.size() == 1);
    CHECK(IsBundledDemo(demos, "org.example.game"));
    CHECK_FALSE(IsBundledDemo(demos, "org.example.other"));

    LibraryStore store(root.path / "library");
    // A new library shows demos by default, so the first start adds the demo.
    const auto first = SeedBundledDemos(store, demos, "2026-11-03T00:00:00Z");
    REQUIRE(first.size() == 1);
    CHECK(store.LoadEntries().size() == 1);
    CHECK(SeedBundledDemos(store, demos, "2026-11-03T00:00:01Z").empty());

    store.Remove(first.front());
    auto config = LoadLibraryConfig(store.Root());
    SetSetting(config, "show_demo_games", false);
    SaveLibraryConfig(store.Root(), config);
    CHECK(SeedBundledDemos(store, demos, "2026-11-03T00:00:02Z").empty());
    CHECK(store.LoadEntries().empty());
    SetSetting(config, "show_demo_games", true);
    SaveLibraryConfig(store.Root(), config);
    CHECK(SeedBundledDemos(store, demos, "2026-11-03T00:00:03Z") == first);
}
