#include <algorithm>
#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <thread>
#include "ogplay/app/encoding.h"
#include "frontend/gui/rpc.h"
#include "zip_fixture.h"
#include "apk_fixture.h"
#include "frontend/gui/rpc_error.h"
#include "ogplay/app/library.h"

namespace {
using namespace ogplay;
using namespace ogplay::app;

struct Fixture {
    static inline std::atomic<unsigned> sequence{};
    std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("ogplay-gui-rpc-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
         std::to_string(sequence++));
    ogplay::app::LibraryStore store{root};
    frontend::LibraryViewContext context;
    unsigned launches{}, opens{}, reads{}, minimized{};
    std::vector<frontend::GuiDashboard> dashboards;
    std::string opened_dashboard;
    std::string opened_editor;
    bool fail_launch{};
    bool fail_template_launch{};
    std::optional<frontend::LaunchPlan> plan;
    std::filesystem::path opened;
    std::vector<std::string> demo_packages, device_presets;
    unsigned demo_seeds{};
    std::vector<UiLanguage> language_changes;
    std::string resumed, stopped, opened_url;
    frontend::GuiPlatform platform;
    frontend::GuiRpcService rpc{
        store,
        root / "ogplay.exe",
        {[this](const auto&) {
             ++reads;
             return context;
         },
         [this](const auto& value) {
             if (fail_template_launch)
                 throw frontend::GuiTextError({"host.error.iconMissing", {{"path", "/missing/icon.png"}}});
             if (fail_launch) throw std::runtime_error("spawn failed");
             ++launches;
             plan = value;
         },
         [this](const auto& path) {
             ++opens;
             opened = path;
         },
         [this](const auto& path) {
             ogplay::app::ApkImportAnalysis result;
             result.device_presets = device_presets;
             result.source_apk = path;
             result.display_name = "导入游戏";
             result.manifest.package = "org.example.game";
             result.manifest.version_code = 0;
             return result;
         },
         [](frontend::GuiPick) {
             return std::async(std::launch::deferred,
                               []() -> std::optional<std::filesystem::path> { return std::nullopt; });
         },
         [] { return std::string("2026-09-22T00:00:00Z"); },
         [this] { ++minimized; },
         {},
         {},
         [] { return frontend::LoadCredits(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data"); },
         [](std::string_view id) {
             return frontend::ReadCreditNotices(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data", id);
         },
         [this] { return dashboards; },
         [this](std::string_view id) { opened_dashboard = id; },
         [this](std::string_view id) { opened_editor = id; },
         [this] { return demo_packages; },
         [this] { ++demo_seeds; },
         [this](UiLanguage language) { language_changes.push_back(language); },
         {},
         {},
         [this](std::string_view id) { resumed = id; },
         [this](std::string_view id) { stopped = id; },
         [this](std::string_view url) { opened_url = url; }},
        platform};

    explicit Fixture(frontend::GuiPlatform value = frontend::GuiPlatform::Desktop()) : platform(std::move(value)) {
        std::filesystem::create_directories(root);
        std::ofstream(root / "ogplay.exe") << "fixture";
        const auto entry = root / "library/org.example.game";
        std::filesystem::create_directories(entry / "app");
        std::ofstream(entry / "app/base.apk") << "fixture";
        std::ofstream(entry / "instance.toml")
            << "schema = 1\npackage = \"org.example.game\"\ndisplay_name = \"游戏 <script>\"\n"
               "version_code = 1\nversion_name = \"1.0\"\nimported_at = \"now\"\n";
        const auto profiles = root / "profiles";
        std::filesystem::create_directories(profiles);
        ogplay::app::SaveLibraryConfig(root, {.profiles_dir = profiles});
    }

    ~Fixture() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
};

app::JsonDocument Decode(const std::string& response) {
    app::JsonParseError error;
    auto result = app::JsonDocument::ParseStrict(response, error);
    REQUIRE(result.has_value());
    return std::move(*result);
}
}  // namespace

TEST_CASE("GUI RPC rejects unknown schema before host operations") {
    Fixture fixture;
    for (
        const auto* request :
        {R"({"jsonrpc":"2.0","id":1,"method":"library.launch","params":{"installation_id":"org.example.game","argv":[]}})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.list","extra":true})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.list","params":{"extra":true}})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.launch","params":{}})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.open_dir","params":{"installation_id":"org.example.game","kind":"arbitrary"}})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.list","params":[]})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.list","method":"library.launch"})",
         R"({"jsonrpc":"2.0","id":1,"method":"runtime.execute"})", "{"}) {
        const auto result = Decode(fixture.rpc.Handle(request));
        CHECK(result.Root().Member("error").has_value());
    }
    CHECK(fixture.reads == 0);
    CHECK(fixture.launches == 0);
    CHECK(fixture.opens == 0);
}

TEST_CASE("GUI settings RPC applies validated patches and rejects stale writes") {
    Fixture fixture;
    const auto get = [&] { return Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"settings.get"})")); };
    auto initial = get();
    const auto result = initial.Root().Member("result");
    REQUIRE(result.has_value());
    CHECK(result->Member("schema")->UnsignedInteger() == 2);
    // Release builds hide reserved rows; the field list itself stays complete.
#ifdef NDEBUG
    CHECK(result->Member("reserved_visible")->Bool() == std::optional<bool>{false});
#else
    CHECK(result->Member("reserved_visible")->Bool() == std::optional<bool>{true});
#endif
    // angle_backend and gpu_adapter are listed on Windows only.
    CHECK(result->Member("fields")->Size() ==
          ogplay::app::SettingDefinitions().size() - (fixture.platform.name == "Windows" ? 0U : 2U));
    // Unpolished settings stay in the list, flagged hidden, so their values still validate and save.
    std::vector<std::string> hidden;
    for (std::size_t index = 0; index < result->Member("fields")->Size(); ++index) {
        const auto field = result->Member("fields")->Element(index);
        if (field->Member("hidden")->Bool() == std::optional<bool>{true})
            hidden.emplace_back(*field->Member("key")->String());
    }
    CHECK(hidden == std::vector<std::string>{"cartridge", "supersample", "dashboard_auto_open"});
    const auto revision = std::string(*result->Member("revision")->String());
    const auto update = [&](std::string_view token, std::string_view key, auto value) {
        app::JsonWriter writer;
        const auto request = writer.Object(), params = writer.Object(), values = writer.Object();
        writer.AddString(request, "jsonrpc", "2.0");
        writer.AddUnsignedInteger(request, "id", 2);
        writer.AddString(request, "method", "settings.set");
        writer.AddString(params, "revision", token);
        if constexpr (std::is_same_v<decltype(value), unsigned>)
            writer.AddUnsignedInteger(values, key, value);
        else
            writer.AddString(values, key, value);
        writer.Add(params, "values", values);
        writer.Add(request, "params", params);
        return Decode(fixture.rpc.Handle(writer.Serialize(request)));
    };
    CHECK(update(revision, "theme", "light").Root().Member("result").has_value());
    auto saved = ogplay::app::LoadLibraryConfig(fixture.root);
    CHECK(saved.profiles_dir == fixture.root / "profiles");
    CHECK(std::get<std::string>(ogplay::app::Setting(saved, "theme")) == "light");
    CHECK(update(revision, "theme", "dark").Root().Member("error").has_value());
    auto current = get();
    const auto token = std::string(*current.Root().Member("result")->Member("revision")->String());
    CHECK(update(token, "supersample", 5u).Root().Member("error").has_value());
    CHECK(update(token, "supersample", "2").Root().Member("error").has_value());
    CHECK(update(token, "unknown", "value").Root().Member("error").has_value());
    CHECK(
        update(token, "profiles_dir", (fixture.root / "missing").generic_string()).Root().Member("error").has_value());
    CHECK(ogplay::app::LoadLibraryConfig(fixture.root) == saved);
    CHECK(Decode(fixture.rpc.Handle(
                     R"({"jsonrpc":"2.0","id":3,"method":"settings.open_dir","params":{"kind":"library"}})"))
              .Root()
              .Member("result")
              .has_value());
    CHECK(fixture.opened == fixture.root);
    CHECK(
        Decode(fixture.rpc.Handle(
                   R"({"jsonrpc":"2.0","id":3,"method":"settings.open_dir","params":{"kind":"library","path":"C:/"}})"))
            .Root()
            .Member("error")
            .has_value());
    CHECK(fixture.opens == 1);
    const auto preview = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":4,"method":"settings.icon_preview"})"));
    for (const auto* style : {"cradle", "badge"})
        CHECK(preview.Root().Member("result")->Member(style)->String()->starts_with("data:image/png;base64,"));
    CHECK(Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":5,"method":"settings.icon_preview","params":{"x":1}})"))
              .Root()
              .Member("error")
              .has_value());
    app::JsonWriter writer;
    const auto analyze = writer.Object(), params = writer.Object();
    writer.AddString(analyze, "jsonrpc", "2.0");
    writer.AddUnsignedInteger(analyze, "id", 4);
    writer.AddString(analyze, "method", "library.analyze");
    writer.AddString(params, "path", (fixture.root / "library/org.example.game/app/base.apk").generic_string());
    writer.Add(analyze, "params", params);
    REQUIRE(Decode(fixture.rpc.Handle(writer.Serialize(analyze))).Root().Member("result"));
    CHECK(update(token, "theme", "dark").Root().Member("error").has_value());
    CHECK(ogplay::app::LoadLibraryConfig(fixture.root) == saved);
    std::ofstream(fixture.root / "config.toml", std::ios::binary) << "schema = 99\n";
    CHECK(get().Root().Member("error").has_value());
    CHECK(update(token, "theme", "dark").Root().Member("error").has_value());
    CHECK(std::filesystem::file_size(fixture.root / "config.toml") == 12);
}

TEST_CASE("GUI minimizes only after a successful launch when requested") {
    Fixture fixture;
    const auto* launch =
        R"({"jsonrpc":"2.0","id":1,"method":"library.launch","params":{"installation_id":"org.example.game"}})";
    REQUIRE(Decode(fixture.rpc.Handle(launch)).Root().Member("result"));
    CHECK(fixture.minimized == 0);
    auto config = ogplay::app::LoadLibraryConfig(fixture.root);
    ogplay::app::SetSetting(config, "minimize_on_launch", true);
    ogplay::app::SaveLibraryConfig(fixture.root, config);
    fixture.fail_launch = true;
    CHECK(Decode(fixture.rpc.Handle(launch)).Root().Member("error").has_value());
    CHECK(fixture.minimized == 0);
    fixture.fail_launch = false;
    CHECK(Decode(fixture.rpc.Handle(launch)).Root().Member("result").has_value());
    CHECK(fixture.minimized == 1);
}

TEST_CASE("GUI instance settings RPC isolates instances and uses the same preview and launch plan") {
    Fixture fixture;
    const auto first = fixture.root / "library/org.example.game", second = fixture.root / "library/org.example.game-2";
    std::filesystem::copy(first, second, std::filesystem::copy_options::recursive);
    const auto get = [&](std::string_view id) {
        app::JsonWriter writer;
        const auto request = writer.Object(), params = writer.Object();
        writer.AddString(request, "jsonrpc", "2.0");
        writer.AddUnsignedInteger(request, "id", 1);
        writer.AddString(request, "method", "game_settings.get");
        writer.AddString(params, "installation_id", id);
        writer.Add(request, "params", params);
        return Decode(fixture.rpc.Handle(writer.Serialize(request)));
    };
    const auto set = [&](std::string_view revision, std::string_view values) {
        auto parsed = Decode(std::string(values));
        app::JsonWriter writer;
        const auto request = writer.Object(), params = writer.Object();
        writer.AddString(request, "jsonrpc", "2.0");
        writer.AddUnsignedInteger(request, "id", 2);
        writer.AddString(request, "method", "game_settings.set");
        writer.AddString(params, "installation_id", "org.example.game");
        writer.AddString(params, "revision", revision);
        writer.Add(params, "values", writer.Copy(parsed.Root()));
        writer.Add(request, "params", params);
        return Decode(fixture.rpc.Handle(writer.Serialize(request)));
    };
    auto initial = get("org.example.game");
    REQUIRE(initial.Root().Member("result"));
    CHECK(initial.Root().Member("result")->Member("reserved_visible")->Bool().has_value());
    std::vector<std::string> hidden;
    const auto fields = initial.Root().Member("result")->Member("fields");
    for (std::size_t index = 0; index < fields->Size(); ++index)
        if (fields->Element(index)->Member("hidden")->Bool() == std::optional<bool>{true})
            hidden.emplace_back(*fields->Element(index)->Member("key")->String());
    CHECK(hidden == std::vector<std::string>{"supersample"});  // still saved and launched, as below
    const auto revision = std::string(*initial.Root().Member("result")->Member("revision")->String());
    for (const auto values : {R"({"supersample":5})", R"({"unknown":true})", R"({"supersample":"2"})",
                              R"({"mcp_manual_step":true})", R"({"mute":null})", R"({"external_dir":"relative"})",
                              R"({"external_guest_dir":"/sdcard/../data"})", R"({"external_guest_dir":"/system"})"})
        CHECK(set(revision, values).Root().Member("error").has_value());
    CHECK_FALSE(std::filesystem::exists(first / "settings.toml"));
    auto changed =
        set(revision, R"({"supersample":3,"mcp_enabled":true,"mcp_manual_step":true,"ephemeral_sandbox":true})");
    REQUIRE(changed.Root().Member("result"));
    CHECK(ogplay::app::LoadGameSettings(second).values.empty());
    CHECK(set(revision, "{}").Root().Member("error").has_value());
    const auto preview = changed.Root().Member("result")->Member("previews")->Member("normal")->Member("argv");
    REQUIRE(
        Decode(
            fixture.rpc.Handle(
                R"({"jsonrpc":"2.0","id":3,"method":"library.launch","params":{"installation_id":"org.example.game"}})"))
            .Root()
            .Member("result"));
    REQUIRE(fixture.plan);
    REQUIRE(preview->Size() == fixture.plan->argv.size());
    for (std::size_t i = 0; i < preview->Size(); ++i)
        CHECK(preview->Element(i)->String() == fixture.plan->argv[i]);
    const auto current = std::string(*changed.Root().Member("result")->Member("revision")->String());
    auto global = ogplay::app::LoadLibraryConfig(fixture.root);
    ogplay::app::SetSetting(global, "supersample", std::uint32_t{4});
    ogplay::app::SaveLibraryConfig(fixture.root, global);
    CHECK(set(current, "{}").Root().Member("error").has_value());
    auto reload = get("org.example.game");
    const auto fresh = std::string(*reload.Root().Member("result")->Member("revision")->String());
    REQUIRE(set(fresh, "{}").Root().Member("result"));
    CHECK(ogplay::app::LoadGameSettings(first).values.empty());
    CHECK(get("../org.example.game").Root().Member("error").has_value());
    std::ofstream(first / "settings.toml") << "schema = 99\n";
    CHECK(get("org.example.game").Root().Member("error").has_value());
    REQUIRE(get("org.example.game-2").Root().Member("result"));
    CHECK(set(fresh, "{}").Root().Member("error").has_value());
}

TEST_CASE("GUI game settings save past a linked pack that went away but reject a new missing one") {
    Fixture fixture;
    const auto directory = fixture.root / "library/org.example.game";
    const auto pack = (fixture.root / "pack").generic_string();
    std::filesystem::create_directories(pack);
    ogplay::app::SaveGameSettings(directory, {{{"external_dir", pack}}});
    std::filesystem::remove(pack);
    const auto save = [&](std::string_view values) {
        const auto got = Decode(fixture.rpc.Handle(
            R"({"jsonrpc":"2.0","id":1,"method":"game_settings.get","params":{"installation_id":"org.example.game"}})"));
        app::JsonWriter writer;
        const auto parsed = Decode(std::string(values));
        const auto request = writer.Object(), params = writer.Object();
        writer.AddString(request, "jsonrpc", "2.0");
        writer.AddUnsignedInteger(request, "id", 2);
        writer.AddString(request, "method", "game_settings.set");
        writer.AddString(params, "installation_id", "org.example.game");
        writer.AddString(params, "revision", *got.Root().Member("result")->Member("revision")->String());
        writer.Add(params, "values", writer.Copy(parsed.Root()));
        writer.Add(request, "params", params);
        return Decode(fixture.rpc.Handle(writer.Serialize(request)));
    };
    CHECK(save(R"({"external_dir":")" + pack + R"(","supersample":2})").Root().Member("result"));
    CHECK(save(R"({"external_dir":")" + pack + R"(-other"})").Root().Member("error"));
}

TEST_CASE("GUI library facts use instance external directory and isolate broken settings") {
    Fixture fixture;
    const auto directory = fixture.root / "library/org.example.game";
    std::ofstream(directory / "instance.toml", std::ios::app) << "profile_id = \"org.example.game\"\n";
    const auto list = [&] { return Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"library.list"})")); };
    auto before = list();
    CHECK(before.Root().Member("result")->Member("items")->Element(0)->Member("status")->String() == "ready");
    const auto external = fixture.root / "external";
    std::filesystem::create_directories(external);
    ogplay::app::SaveGameSettings(directory, {{{"external_dir", external.generic_string()}}});
    auto after = list();
    CHECK(after.Root().Member("result")->Member("items")->Element(0)->Member("status")->String() == "ready");
    REQUIRE(
        Decode(
            fixture.rpc.Handle(
                R"({"jsonrpc":"2.0","id":2,"method":"library.open_dir","params":{"installation_id":"org.example.game","kind":"external"}})"))
            .Root()
            .Member("result"));
    CHECK(fixture.opened == external);
    std::filesystem::copy(directory, fixture.root / "library/org.example.game-2",
                          std::filesystem::copy_options::recursive);
    fixture.context.profile_errors["org.example.game"] = "bad override";
    auto unavailable = list();
    const auto items = unavailable.Root().Member("result")->Member("items");
    REQUIRE(items->Size() == 2);
    CHECK(items->Element(0)->Member("status")->String() == "profile_catalog_unavailable");
    CHECK(items->Element(1)->Member("can_launch")->Bool() == true);
    std::ofstream(directory / "settings.toml") << "schema = 99\n";
    auto damaged = list();
    CHECK(damaged.Root().Member("result")->Member("items")->Element(0)->Member("status")->String() == "damaged");
    CHECK(damaged.Root().Member("result")->Member("items")->Element(1)->Member("can_launch")->Bool() == true);
}

TEST_CASE("GUI RPC serializes model facts and enforces launch eligibility") {
    Fixture fixture;
    auto list = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":"list","method":"library.list"})"));
    CHECK(list.Root().Member("id")->String() == "list");
    const auto items = list.Root().Member("result")->Member("items");
    REQUIRE(items->Size() == 1);
    CHECK(items->Element(0)->Member("status")->String() == "ready");
    CHECK(items->Element(0)->Member("profile")->IsNull());
    CHECK(items->Element(0)->Member("display_name")->String() == "游戏 <script>");
    CHECK(items->Element(0)->Member("can_launch")->Bool() == true);
    CHECK(items->Element(0)->Member("version_name")->String() == "1.0");
    CHECK(items->Element(0)->Member("version_code")->UnsignedInteger() == 1);
    CHECK(items->Element(0)->Member("imported_at")->String() == "now");
    CHECK(items->Element(0)->Member("game_directory")->String()->ends_with("/library/org.example.game"));
    CHECK(items->Element(0)->Member("data_directory")->String()->ends_with("/library/org.example.game/storage/data"));
    CHECK(items->Element(0)->Member("log_directory")->String()->ends_with("/library/org.example.game/run"));
    CHECK_FALSE(items->Element(0)->Member("sandbox_path").has_value());
    // Facts only: codes, ids and paths; the launcher writes every sentence.
    CHECK(items->Element(0)->Member("damage_reason")->IsNull());
    CHECK_FALSE(items->Element(0)->Member("detail").has_value());
    CHECK_FALSE(items->Element(0)->Member("version").has_value());
    CHECK(items->Element(0)->Member("external")->Member("status")->String() == "not_required");
    CHECK(items->Element(0)->Member("external")->Member("value")->String() == "");
    CHECK(items->Element(0)->Member("external")->Member("owned")->Bool() == false);
    const auto* launch =
        R"({"jsonrpc":"2.0","id":2,"method":"library.launch","params":{"installation_id":"org.example.game"}})";
    auto started = Decode(fixture.rpc.Handle(launch));
    CHECK(started.Root().Member("result").has_value());
    REQUIRE(fixture.plan.has_value());
    const auto id = std::find(fixture.plan->argv.begin(), fixture.plan->argv.end(), "--installation-id");
    REQUIRE(id + 1 < fixture.plan->argv.end());
    CHECK(*(id + 1) == "org.example.game");
    CHECK(fixture.plan->log_path == fixture.root / "library/org.example.game/run/last-run.log");
    fixture.context.running_packages = {"org.example.game"};
    CHECK(Decode(fixture.rpc.Handle(launch)).Root().Member("error").has_value());
    fixture.context.running_packages.clear();
    fixture.context.profile_catalog_error = "unavailable";
    CHECK(Decode(fixture.rpc.Handle(launch)).Root().Member("error").has_value());
    CHECK(fixture.launches == 1);
}

TEST_CASE("GUI about RPC opens the OGPlay repository and takes no URL from the page") {
    Fixture fixture;
    auto opened = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"about.open_repository"})"));
    CHECK(opened.Root().Member("result")->Member("opened")->Bool() == true);
    CHECK(fixture.opened_url == "https://github.com/poping520/OGPlay");
    fixture.opened_url.clear();
    auto refused = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":2,"method":"about.open_repository","params":{"url":"https://example.com"}})"));
    CHECK(refused.Root().Member("error"));
    CHECK(fixture.opened_url.empty());
}

TEST_CASE("GUI about RPC lists the shipped open-source projects and reads each license on request") {
    Fixture fixture;
    auto list = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"about.credits"})"));
    const auto projects = list.Root().Member("result")->Member("projects");
    REQUIRE(projects);
    REQUIRE(projects->Size() > 10);
    std::vector<std::string> ids;
    std::map<std::string, std::string> parents;
    for (std::size_t index = 0; index < projects->Size(); ++index) {
        ids.emplace_back(*projects->Element(index)->Member("id")->String());
        if (ids.back() == "dynarmic") {
            CHECK(projects->Element(index)->Member("url")->String() == "https://git.eden-emu.dev/eden-emu/dynarmic");
            const auto original = projects->Element(index)->Member("original_url");
            REQUIRE(original);
            CHECK(original->String() == "https://github.com/merryhime/dynarmic");
        } else {
            CHECK_FALSE(projects->Element(index)->Member("original_url"));
        }
        if (const auto parent = projects->Element(index)->Member("parent")) parents[ids.back()] = *parent->String();
    }
    // Only what OGPlay gets through another project nests; its own dependencies stay top level.
    CHECK(parents.at("oaknut") == "dynarmic");
    CHECK(parents.at("zycore") == "zydis");
    CHECK(parents.at("draco") == "three");
    CHECK(std::find(ids.begin(), ids.end(), "zlib-host") != ids.end());
    CHECK_FALSE(parents.contains("zlib-host"));
    for (const auto* id : {"dynarmic", "boost", "three", "aosp"})
        CHECK_FALSE(parents.contains(id));
    // SN Pro ships everywhere: the in-game FPS counter draws its digits.
    for (const auto* id : {"sdl", "angle", "dynarmic", "ffmpeg", "preact", "aosp", "sn-pro"})
        CHECK(std::find(ids.begin(), ids.end(), id) != ids.end());
    // Every listed project has readable, non-empty texts; that is the whole point of the page.
    for (const auto& id : ids) {
        auto notices = Decode(
            fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":2,"method":"about.notices","params":{"id":")" + id + R"("}})"));
        const auto texts = notices.Root().Member("result")->Member("notices");
        REQUIRE_MESSAGE(texts, id);
        REQUIRE(texts->Size() > 0);
        for (std::size_t index = 0; index < texts->Size(); ++index)
            CHECK_FALSE(texts->Element(index)->Member("text")->String()->empty());
    }
    CHECK(Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":3,"method":"about.notices","params":{"id":"nope"}})"))
              .Root()
              .Member("error"));
    CHECK(Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":4,"method":"about.credits","params":{"x":1}})"))
              .Root()
              .Member("error"));
}

TEST_CASE("GUI credits apply optional platform declarations to lists and notices") {
    Fixture fixture;
    std::ofstream(fixture.root / "credits.json") << R"({"schema":1,"projects":[
      {"id":"common","name":"Common","version":"","url":"","notices":[{"title":"License","text":"common"}]},
      {"id":"windows","name":"Windows","version":"","url":"","platforms":["Windows"],"notices":[{"title":"License","text":"windows"}]},
      {"id":"macos","name":"macOS","version":"","url":"","platforms":["Darwin"],"notices":[{"title":"License","text":"macos"}]},
      {"id":"linux","name":"Linux","version":"","url":"","platforms":["Linux"],"notices":[{"title":"License","text":"linux"}]},
      {"id":"multi","name":"Multi","version":"","url":"","platforms":["Windows","Darwin","Linux"],"parent":"common","notices":[{"title":"License","text":"multi"}]}
    ]})";
#if defined(_WIN32)
    const std::string selected = "windows";
#elif defined(__APPLE__)
    const std::string selected = "macos";
#else
    const std::string selected = "linux";
#endif
    const auto projects = frontend::LoadCredits(fixture.root);
    REQUIRE(projects.size() == 3);
    CHECK(projects[0].id == "common");
    CHECK(projects[1].id == selected);
    CHECK(projects[2].id == "multi");
    CHECK(projects[2].parent == "common");
    for (const auto* id : {"windows", "macos", "linux"}) {
        if (selected == id) {
            const auto notices = frontend::ReadCreditNotices(fixture.root, id);
            REQUIRE(notices.size() == 1);
            CHECK(notices[0].second == selected);
        } else {
            CHECK_THROWS_AS(static_cast<void>(frontend::ReadCreditNotices(fixture.root, id)), std::invalid_argument);
        }
    }
}

TEST_CASE("GUI credits reject malformed platform declarations") {
    Fixture fixture;
    for (const auto* platforms :
         {"null", "[]", R"("Windows")", "[17]", R"([""])", R"(["Plan9"])", R"(["Windows",17])"}) {
        INFO(platforms);
        std::ofstream(fixture.root / "credits.json")
            << R"({"schema":1,"projects":[{"id":"test","name":"Test","version":"","url":"","platforms":)" << platforms
            << R"(,"notices":[{"title":"License","text":"text"}]}]})";
        CHECK_THROWS_AS(static_cast<void>(frontend::LoadCredits(fixture.root)), std::runtime_error);
    }
}

TEST_CASE("GUI credits read optional repository origins without replacing the current source") {
    Fixture fixture;
    const auto write = [&](std::string_view extra) {
        std::ofstream(fixture.root / "credits.json")
            << R"({"schema":1,"projects":[{"id":"fork","name":"Fork","version":"","url":"https://example.org/current",)"
            << extra << R"("notices":[{"title":"License","text":"text"}]}]})";
    };
    write(R"("original_url":"https://example.org/original",)");
    auto projects = frontend::LoadCredits(fixture.root);
    REQUIRE(projects.size() == 1);
    CHECK(projects[0].url == "https://example.org/current");
    CHECK(projects[0].original_url == "https://example.org/original");
    write("");
    projects = frontend::LoadCredits(fixture.root);
    REQUIRE(projects.size() == 1);
    CHECK(projects[0].url == "https://example.org/current");
    CHECK(projects[0].original_url.empty());
    for (const auto* extra : {R"("original_url":null,)", R"("original_url":17,)"}) {
        write(extra);
        CHECK_THROWS_AS(static_cast<void>(frontend::LoadCredits(fixture.root)), std::runtime_error);
    }
}

TEST_CASE("GUI RPC opens only an existing instance directory") {
    Fixture fixture;
    const auto open = [&](std::string_view kind) {
        return Decode(fixture.rpc.Handle(
            R"({"jsonrpc":"2.0","id":1,"method":"library.open_dir","params":{"installation_id":"org.example.game","kind":")" +
            std::string(kind) + "\"}}"));
    };
    CHECK(open("game").Root().Member("result").has_value());
    CHECK(fixture.opened == fixture.root / "library/org.example.game");
    CHECK(open("log").Root().Member("result").has_value());
    CHECK(fixture.opened == fixture.root / "library/org.example.game/run");
    // Game data exists only once the game has run; the old sandbox kind is gone.
    CHECK(open("data").Root().Member("error").has_value());
    CHECK(open("sandbox").Root().Member("error").has_value());
    CHECK_FALSE(std::filesystem::exists(fixture.root / "library/org.example.game/storage"));
    const auto traversal = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":1,"method":"library.open_dir","params":{"installation_id":"../../","kind":"log"}})"));
    CHECK(traversal.Root().Member("error")->Member("code")->Integer() == -32004);
    CHECK(fixture.opens == 2);
}

TEST_CASE("GUI RPC measures APK, data pack and game data storage on request") {
    Fixture fixture;
    const auto directory = fixture.root / "library/org.example.game";
    const auto storage = [&] {
        return Decode(fixture.rpc.Handle(
            R"({"jsonrpc":"2.0","id":1,"method":"library.storage","params":{"installation_id":"org.example.game"}})"));
    };
    auto before = storage();
    auto result = before.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("apk_bytes")->Integer() ==
          static_cast<std::int64_t>(std::filesystem::file_size(directory / "app/base.apk")));
    // No data pack configured and the game has not run yet: nothing to measure.
    CHECK(result->Member("external_bytes")->IsNull());
    CHECK(result->Member("external_guest_dir")->IsNull());
    CHECK(result->Member("data_bytes")->IsNull());

    const auto external = fixture.root / "external";
    std::filesystem::create_directories(external / "nested");
    std::ofstream(external / "a.bin", std::ios::binary) << std::string(100, 'a');
    std::ofstream(external / "nested/b.bin", std::ios::binary) << std::string(23, 'b');
    ogplay::app::SaveGameSettings(directory, {{{"external_dir", external.generic_string()},
                                               {"external_guest_dir", std::string("/sdcard/Android/obb")}}});
    const auto sandbox = directory / "storage/data";
    std::filesystem::create_directories(sandbox);
    std::ofstream(sandbox / "save.dat", std::ios::binary) << std::string(7, 's');
    // Files the game writes on /sdcard are not game data.
    std::filesystem::create_directories(directory / "storage/sdcard");
    std::ofstream(directory / "storage/sdcard/shared.dat", std::ios::binary) << std::string(5, 'x');
    auto after = storage();
    result = after.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("external_bytes")->Integer() == 123);
    CHECK(result->Member("external_guest_dir")->String() == "/sdcard/Android/obb");
    CHECK(result->Member("data_bytes")->Integer() == 7);
    CHECK(Decode(fixture.rpc.Handle(
                     R"({"jsonrpc":"2.0","id":1,"method":"library.storage","params":{"installation_id":"nope"}})"))
              .Root()
              .Member("error"));
    CHECK(
        Decode(
            fixture.rpc.Handle(
                R"({"jsonrpc":"2.0","id":1,"method":"library.storage","params":{"installation_id":"org.example.game","x":1}})"))
            .Root()
            .Member("error"));
}

TEST_CASE("GUI RPC reads play history for one game or the whole library") {
    Fixture fixture;
    const auto play = fixture.root / "library/org.example.game/play";
    std::filesystem::create_directories(play);
    std::ofstream(play / "sessions.jsonl") << "{\"start\":1798599089,\"tz\":480,\"secs\":1800,\"exit\":\"closed\"}\n";
    const auto call = [&](const std::string& params) {
        return Decode(
            fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"library.play_history","params":)" + params + "}"));
    };
    for (const std::string params : {"{}", R"({"installation_id":"org.example.game"})"}) {
        const auto response = call(params);
        const auto result = response.Root().Member("result");
        REQUIRE(result);
        const auto session = result->Member("history")->Member("sessions")->Element(0);
        REQUIRE(session);
        CHECK(session->Member("installation_id")->String() == "org.example.game");
        CHECK(session->Member("seconds")->Integer() == 1800);
    }
    CHECK(call(R"({"installation_id":"nope"})").Root().Member("error")->Member("code")->Integer() == -32004);
    CHECK(call(R"({"limit":1})").Root().Member("error"));
}

TEST_CASE("GUI RPC reads the installed APK's SDK range and ABIs on request") {
    Fixture fixture;
    const auto apk_info = [&] {
        return Decode(fixture.rpc.Handle(
            R"({"jsonrpc":"2.0","id":1,"method":"library.apk_info","params":{"installation_id":"org.example.game"}})"));
    };
    // The fixture's placeholder bytes are no APK: an error, which the dialog answers by leaving the tags out.
    CHECK(apk_info().Root().Member("error"));
    const auto bytes = ogplay::test::MinimalApk();
    std::ofstream(fixture.root / "library/org.example.game/app/base.apk", std::ios::binary | std::ios::trunc)
        .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    auto read = apk_info();
    const auto result = read.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("min_sdk")->IsNull());
    CHECK(result->Member("target_sdk")->IsNull());
    CHECK(result->Member("abis")->Size() == 0);
    CHECK(result->Member("device_presets")->Size() == 0);
}

TEST_CASE("GUI RPC hides demo games with the setting, and removing one turns demos off") {
    Fixture fixture;
    fixture.demo_packages = {"org.example.game"};
    const auto list = [&] { return Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"library.list"})")); };
    const auto shown = [&] {
        return std::get<bool>(ogplay::app::Setting(ogplay::app::LoadLibraryConfig(fixture.root), "show_demo_games"));
    };
    auto visible = list();
    REQUIRE(visible.Root().Member("result")->Member("items")->Size() == 1);
    CHECK(visible.Root().Member("result")->Member("items")->Element(0)->Member("builtin_demo")->Bool() == true);

    auto config = ogplay::app::LoadLibraryConfig(fixture.root);
    ogplay::app::SetSetting(config, "show_demo_games", false);
    ogplay::app::SaveLibraryConfig(fixture.root, config);
    CHECK(list().Root().Member("result")->Member("items")->Size() == 0);
    // Hidden only from the list: the entry and its directories stay.
    CHECK(std::filesystem::exists(fixture.root / "library/org.example.game/instance.toml"));

    // Turning demos back on restores missing demos through the host.
    const auto settings = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":2,"method":"settings.get"})"));
    const auto revision = std::string(*settings.Root().Member("result")->Member("revision")->String());
    const auto set = [&](const std::string& rev, bool value) {
        app::JsonWriter writer;
        const auto request = writer.Object(), params = writer.Object(), values = writer.Object();
        writer.AddString(request, "jsonrpc", "2.0");
        writer.AddUnsignedInteger(request, "id", 3);
        writer.AddString(request, "method", "settings.set");
        writer.AddString(params, "revision", rev);
        writer.AddBool(values, "show_demo_games", value);
        writer.Add(params, "values", values);
        writer.Add(request, "params", params);
        return Decode(fixture.rpc.Handle(writer.Serialize(request)));
    };
    const auto on = set(revision, true);
    REQUIRE(on.Root().Member("result"));
    CHECK(fixture.demo_seeds == 1);
    CHECK(list().Root().Member("result")->Member("items")->Size() == 1);
    // Saving with demos already on does not seed again.
    REQUIRE(set(std::string(*on.Root().Member("result")->Member("revision")->String()), true).Root().Member("result"));
    CHECK(fixture.demo_seeds == 1);

    const auto removed = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":4,"method":"library.remove","params":{"installation_id":"org.example.game","confirmed":true}})"));
    REQUIRE(removed.Root().Member("result"));
    CHECK(removed.Root().Member("result")->Member("demo_hidden")->Bool() == true);
    CHECK_FALSE(shown());
}

TEST_CASE("GUI RPC exposes missing metadata as null facts") {
    Fixture fixture;
    std::ofstream(fixture.root / "library/org.example.game/instance.toml") << "broken";
    const auto response = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"library.list"})"));
    const auto item = response.Root().Member("result")->Member("items")->Element(0);
    CHECK(item->Member("status")->String() == "damaged");
    CHECK_FALSE(item->Member("damage_reason")->String()->empty());
    CHECK(item->Member("version_name")->IsNull());
    CHECK(item->Member("version_code")->IsNull());
    CHECK(item->Member("imported_at")->IsNull());
    CHECK(item->Member("can_launch")->Bool() == false);
}

namespace {
std::string ImportCall(Fixture& fixture, std::string_view method, std::string_view params) {
    return fixture.rpc.Handle("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" + std::string(method) +
                              "\",\"params\":" + std::string(params) + "}");
}

std::string PollImport(Fixture& fixture) {
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        auto response = ImportCall(fixture, "library.job.poll", R"({"job":"1"})");
        const auto document = Decode(response);
        REQUIRE_FALSE(document.Root().Member("error"));
        const auto state = document.Root().Member("result")->Member("state")->String();
        if (state != "analyzing" && state != "importing") return response;
        std::this_thread::yield();
    }
    FAIL("import job did not settle");
    return {};
}

void UploadFixture(Fixture& fixture) {
    auto started = Decode(ImportCall(fixture, "library.upload.begin", R"({"name":"游戏.APK","size":7})"));
    REQUIRE(started.Root().Member("result"));
    REQUIRE(Decode(ImportCall(fixture, "library.upload.chunk", R"({"job":"1","offset":0,"data":"Zml4dHVyZQ=="})"))
                .Root()
                .Member("result"));
    REQUIRE(Decode(ImportCall(fixture, "library.upload.finish", R"({"job":"1"})")).Root().Member("result"));
}
}  // namespace

TEST_CASE("GUI import snapshot creates a distinct instance and rejects repeated commit") {
    Fixture fixture;
    UploadFixture(fixture);
    const auto ready = Decode(PollImport(fixture));
    const auto summary = ready.Root().Member("result")->Member("summary");
    REQUIRE(summary);
    REQUIRE(summary->Member("existing")->Size() == 1);
    CHECK(summary->Member("existing")->Element(0)->Member("installation_id")->String() == "org.example.game");
    CHECK(summary->Member("existing")->Element(0)->Member("version_name")->String() == "1.0");
    CHECK(summary->Member("version_code")->UnsignedInteger() == 0);
    CHECK_FALSE(summary->Member("requires_external").has_value());
    CHECK_FALSE(
        Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":false})")).Root().Member("result"));
    REQUIRE(
        Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true})")).Root().Member("result"));
    const auto completed = Decode(PollImport(fixture));
    CHECK(completed.Root().Member("result")->Member("installation_id")->String() == "org.example.game-2");
    CHECK_FALSE(
        Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true})")).Root().Member("result"));
    CHECK(fixture.store.LoadEntries().size() == 2);
    CHECK_FALSE(std::filesystem::exists(fixture.root / ".gui-import-1"));
    CHECK(std::filesystem::file_size(fixture.root / "library/org.example.game-2/app/base.apk") == 7);
}

TEST_CASE("GUI settings name every device preset from its data file") {
    Fixture fixture;
    const auto settings = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"settings.get"})"));
    const auto fields = settings.Root().Member("result")->Member("fields");
    std::set<std::string> labels;
    for (std::size_t index = 0; index < fields->Size(); ++index) {
        const auto field = fields->Element(index);
        if (field->Member("key")->String() != "device_preset") {
            CHECK_FALSE(field->Member("choice_labels").has_value());
            continue;
        }
        const auto choices = field->Member("choices");
        for (std::size_t choice = 0; choice < choices->Size(); ++choice) {
            const std::string id(*choices->Element(choice)->String());
            const std::string label(*field->Member("choice_labels")->Member(id)->String());
            CHECK_MESSAGE(label != id, id);
            CHECK_MESSAGE(labels.insert(label).second, label);  // told apart in the list
        }
    }
    CHECK(labels.contains("Galaxy S4 (GT-I9500)"));
    CHECK(ogplay::app::DevicePresetLabel("no-such-preset") == "no-such-preset");
}

TEST_CASE("GUI import suggests a device preset and writes it only when asked") {
    Fixture fixture;
    fixture.device_presets = {"tegranote-p1640", "nexus-7-2012"};
    const auto entry = fixture.root / "library/org.example.game";
    ogplay::app::SaveGameSettings(entry, {{{"device_preset", std::string("gt-i9505")}}});
    UploadFixture(fixture);
    const auto suggested = [&] {
        const auto poll = Decode(PollImport(fixture));
        const auto summary = poll.Root().Member("result")->Member("summary");
        REQUIRE(summary);
        CHECK(summary->Member("existing")->Element(0)->Member("own_device_preset")->Bool() == true);
        const auto preset = summary->Member("recommended_device_preset");
        if (preset->IsNull()) return std::string();
        CHECK(preset->Member("label")->String() == "Tegra Note 7 (Tegra 4)");
        return std::string(*preset->Member("id")->String());
    };
    CHECK(suggested() == "tegranote-p1640");
    // A global preset that already suits the game leaves nothing to suggest.
    auto config = ogplay::app::LoadLibraryConfig(fixture.root);
    ogplay::app::SetSetting(config, "device_preset", std::string("nexus-7-2012"));
    ogplay::app::SaveLibraryConfig(fixture.root, config);
    CHECK(suggested().empty());

    CHECK(Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true,"device_preset":"gt-i9500"})"))
              .Root()
              .Member("error"));
    REQUIRE(Decode(ImportCall(fixture, "library.import",
                              R"({"job":"1","new_instance":true,"device_preset":"tegranote-p1640"})"))
                .Root()
                .Member("result"));
    const auto completed = Decode(PollImport(fixture));
    REQUIRE(completed.Root().Member("result")->Member("state")->String() == "imported");
    const auto settings = ogplay::app::LoadGameSettings(fixture.root / "library/org.example.game-2");
    CHECK(std::get<std::string>(settings.values.at("device_preset")) == "tegranote-p1640");
}

TEST_CASE("GUI import overwrites an instance in place, keeping saves and settings") {
    Fixture fixture;
    const auto entry = fixture.root / "library/org.example.game";
    // A copied pack lives in the instance's storage at the place instance.toml records.
    std::filesystem::create_directories(entry / "storage/sdcard/Old");
    std::ofstream(entry / "storage/sdcard/Old/old.obb") << "old";
    std::ofstream(entry / "instance.toml", std::ios::app) << "data_dir = \"/sdcard/Old\"\n";
    ogplay::app::SaveGameSettings(entry, {{{"density_dpi", std::uint32_t{240}}}});
    const auto saves = entry / "storage/data";
    std::filesystem::create_directories(saves);
    std::ofstream(saves / "save.dat") << "save";
    const auto upload = [&](std::string_view job) {
        REQUIRE(Decode(ImportCall(fixture, "library.upload.begin", R"({"name":"new.apk","size":7})"))
                    .Root()
                    .Member("result"));
        REQUIRE(Decode(ImportCall(fixture, "library.upload.chunk",
                                  "{\"job\":\"" + std::string(job) + "\",\"offset\":0,\"data\":\"dXBkYXRlZA==\"}"))
                    .Root()
                    .Member("result"));
        REQUIRE(Decode(ImportCall(fixture, "library.upload.finish", "{\"job\":\"" + std::string(job) + "\"}"))
                    .Root()
                    .Member("result"));
    };
    const auto settle = [&](std::string_view job) {
        for (unsigned attempt = 0; attempt < 100000; ++attempt) {
            auto document = Decode(ImportCall(fixture, "library.job.poll", "{\"job\":\"" + std::string(job) + "\"}"));
            REQUIRE_FALSE(document.Root().Member("error"));
            const auto state = document.Root().Member("result")->Member("state")->String();
            if (state != "analyzing" && state != "importing") return document;
            std::this_thread::yield();
        }
        FAIL("import job did not settle");
        return Decode("{}");
    };
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream stream(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    };
    upload("1");
    CHECK(settle("1").Root().Member("result")->Member("state")->String() == "ready");
    // Wrong targets and mixed requests are refused while the analysis stays ready to retry.
    for (const auto params : {R"({"job":"1","replace":"org.example.other"})",
                              R"({"job":"1","replace":"org.example.game","new_instance":true})",
                              R"({"job":"1","replace":"org.example.game","external_guest_dir":"/sdcard"})"})
        CHECK(Decode(ImportCall(fixture, "library.import", params)).Root().Member("error"));
    {
        const ogplay::app::RunningLease running(fixture.root, "org.example.game");
        CHECK(Decode(ImportCall(fixture, "library.import", R"({"job":"1","replace":"org.example.game"})"))
                  .Root()
                  .Member("error"));
    }
    REQUIRE(Decode(ImportCall(fixture, "library.import", R"({"job":"1","replace":"org.example.game"})"))
                .Root()
                .Member("result"));
    const auto replaced = settle("1");
    CHECK(replaced.Root().Member("result")->Member("state")->String() == "imported");
    CHECK(replaced.Root().Member("result")->Member("installation_id")->String() == "org.example.game");
    auto entries = fixture.store.LoadEntries();
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].metadata->display_name == "导入游戏");
    CHECK(entries[0].metadata->version_code == 0);
    CHECK(read(entry / "app/base.apk") == "updated");
    CHECK(read(entry / "storage/sdcard/Old/old.obb") == "old");
    CHECK(read(saves / "save.dat") == "save");
    CHECK(entries[0].external_guest_dir == "/sdcard/Old");
    CHECK(std::get<std::uint32_t>(ogplay::app::LoadGameSettings(entry).values.at("density_dpi")) == 240);
    // A data pack chosen with the overwrite lands in storage like files copied onto a phone.
    const auto pack = fixture.root.parent_path() / (fixture.root.filename().string() + "-pack");

    struct PackCleanup {
        std::filesystem::path path;

        ~PackCleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{pack};

    std::filesystem::create_directories(pack);
    std::ofstream(pack / "new.obb") << "new";
    upload("2");
    CHECK(settle("2").Root().Member("result")->Member("state")->String() == "ready");
    REQUIRE(Decode(ImportCall(fixture, "library.import",
                              R"({"job":"2","replace":"org.example.game","external_dir":")" + pack.generic_string() +
                                  R"(","external_guest_dir":"/sdcard/New"})"))
                .Root()
                .Member("result"));
    CHECK(settle("2").Root().Member("result")->Member("state")->String() == "imported");
    CHECK(read(entry / "storage/sdcard/New/new.obb") == "new");
    CHECK(read(entry / "storage/sdcard/Old/old.obb") == "old");
    CHECK(read(pack / "new.obb") == "new");
    CHECK(read(saves / "save.dat") == "save");
    entries = fixture.store.LoadEntries();
    CHECK(entries[0].external_guest_dir == "/sdcard/New");
    CHECK_FALSE(ogplay::app::LoadGameSettings(entry).values.contains("external_guest_dir"));
    for (const auto& item : std::filesystem::directory_iterator(fixture.root / "library"))
        CHECK_FALSE(item.path().filename().string().ends_with(".importing"));
}

TEST_CASE("GUI import rejects malformed upload and cancelled jobs without publishing") {
    Fixture fixture;
    for (const auto params : {R"({"name":"x.xapk","size":1})", R"({"name":"x.apk","size":0})",
                              R"({"name":"x.apk","size":2147483648})", R"({"name":"x.apk","size":7,"extra":true})"})
        CHECK(Decode(ImportCall(fixture, "library.upload.begin", params)).Root().Member("error"));
    // Start the largest permitted upload without allocating or transferring its contents.
    REQUIRE(Decode(ImportCall(fixture, "library.upload.begin", R"({"name":"x.apk","size":2147483647})"))
                .Root()
                .Member("result"));
    CHECK(Decode(ImportCall(fixture, "library.upload.chunk", R"({"job":"1","offset":1,"data":"YQ=="})"))
              .Root()
              .Member("error"));
    CHECK(Decode(ImportCall(fixture, "library.upload.chunk", R"({"job":"1","offset":0,"data":"?"})"))
              .Root()
              .Member("error"));
    CHECK(Decode(ImportCall(fixture, "library.upload.finish", R"({"job":"1"})")).Root().Member("error"));
    CHECK(Decode(ImportCall(fixture, "library.job.poll", R"({"job":"unknown"})")).Root().Member("error"));
    REQUIRE(Decode(ImportCall(fixture, "library.job.cancel", R"({"job":"1"})")).Root().Member("result"));
    CHECK_FALSE(std::filesystem::exists(fixture.root / ".gui-import-1"));
    CHECK(Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true})")).Root().Member("error"));
    CHECK(fixture.store.LoadEntries().size() == 1);
}

TEST_CASE("GUI import takes the APK and data pack out of a game archive") {
    Fixture fixture;
    bool replacing = false;
    SUBCASE("another copy") {}
    SUBCASE("replace the existing copy") {
        replacing = true;
    }
    const std::string target = replacing ? R"("replace":"org.example.game")" : R"("new_instance":true)";
    const auto original = fixture.root / "library/org.example.game";
    const auto old_pack = original / "storage/sdcard/Android/obb/org.example.game";
    std::filesystem::create_directories(old_pack);
    std::ofstream(old_pack / "old.obb") << "old";
    std::ofstream(original / "instance.toml", std::ios::app) << "data_dir = \"/sdcard/Android/obb/org.example.game\"\n";
    const auto pack = fixture.root / "pack.zip";
    std::filesystem::create_directories(fixture.root);
    ogplay::test::WriteZip(pack, {{"game.apk", "apk-a"},
                                  {"game_Mod.apk", "apk-b"},
                                  {"org.example.game/main.3.org.example.game.obb", "expansion"},
                                  {"picture/cover.png", "png"}});
    const auto bad = fixture.root / "unsupported.zip";
    ogplay::test::WriteZip(
        bad, {{"game.apk", "apk-a"}, {"org.example.game/main.3.org.example.game.obb", "data", false, 0, 2}});
    const auto poll = [&](std::string_view job) {
        for (unsigned attempt = 0; attempt < 100000; ++attempt) {
            auto document = Decode(ImportCall(fixture, "library.job.poll", "{\"job\":\"" + std::string(job) + "\"}"));
            REQUIRE_FALSE(document.Root().Member("error"));
            const auto state = document.Root().Member("result")->Member("state")->String();
            if (state != "analyzing" && state != "importing") return document;
            std::this_thread::yield();
        }
        FAIL("import job did not settle");
        return Decode("{}");
    };
    const auto analyze = [&](const std::string& params) {
        const auto started = Decode(ImportCall(fixture, "library.analyze", params));
        REQUIRE(started.Root().Member("result"));
        return poll(*started.Root().Member("result")->Member("job")->String());
    };
    const auto path = "\"" + pack.generic_string() + "\"";  // temp paths need no JSON escapes
    auto ready = analyze("{\"path\":" + path + "}");
    auto archive = ready.Root().Member("result")->Member("summary")->Member("archive");
    REQUIRE(archive);
    CHECK(archive->Member("apk")->String() == "game.apk");
    CHECK(archive->Member("apks")->Size() == 2);
    CHECK(archive->Member("data")->Member("guest_dir")->String() == "/sdcard/Android/obb/org.example.game");
    CHECK(archive->Member("data")->Member("files")->UnsignedInteger() == 1);
    CHECK(archive->Member("extras")->Element(0)->Member("name")->String() == "picture");
    REQUIRE(Decode(ImportCall(fixture, "library.job.cancel", R"({"job":"1"})")).Root().Member("result"));

    // Another APK from the same archive, the pictures taken along: everything then mounts at /sdcard.
    ready = analyze("{\"path\":" + path + ",\"apk\":\"game_Mod.apk\"}");
    archive = ready.Root().Member("result")->Member("summary")->Member("archive");
    CHECK(archive->Member("apk")->String() == "game_Mod.apk");
    CHECK(Decode(ImportCall(fixture, "library.import", R"({"job":"2","new_instance":true,"external_dir":"/tmp"})"))
              .Root()
              .Member("error"));
    REQUIRE(Decode(ImportCall(fixture, "library.import", R"({"job":"2",)" + target + R"(,"extras":["picture"]})"))
                .Root()
                .Member("result"));
    const auto done = poll("2");
    REQUIRE(done.Root().Member("result")->Member("state")->String() == "imported");
    const std::string id(*done.Root().Member("result")->Member("installation_id")->String());
    CHECK(id == (replacing ? "org.example.game" : "org.example.game-2"));
    const auto entry = fixture.root / "library" / id;
    CHECK(std::filesystem::file_size(entry / "app/base.apk") == 5);
    CHECK(std::filesystem::exists(entry / "storage/sdcard/Android/obb/org.example.game/main.3.org.example.game.obb"));
    CHECK(std::filesystem::exists(entry / "storage/sdcard/picture/cover.png"));
    // New data is added to storage; nothing already there is deleted.
    CHECK(std::filesystem::exists(old_pack / "old.obb"));
    std::ifstream settings(entry / "settings.toml");
    const std::string text{std::istreambuf_iterator<char>(settings), {}};
    CHECK(text.find("external_guest_dir") == std::string::npos);  // /sdcard is the default

    const auto imported_count = fixture.store.LoadEntries().size();
    const auto bad_ready = analyze("{\"path\":\"" + bad.generic_string() + "\"}");
    REQUIRE(bad_ready.Root().Member("result")->Member("state")->String() == "ready");
    REQUIRE(Decode(ImportCall(fixture, "library.import", R"({"job":"3",)" + target + "}")).Root().Member("result"));
    const auto failure = poll("3");
    const auto failed = failure.Root().Member("result");
    REQUIRE(failed->Member("state")->String() == "failed");
    CHECK(failed->Member("failure")->Member("id")->String() == "host.error.archiveMethod");
    CHECK(failed->Member("failure")->Member("params")->Member("detail")->String() == "Reduce1");
    CHECK_FALSE(failed->Member("progress"));
    CHECK(fixture.store.LoadEntries().size() == imported_count);
    CHECK(std::filesystem::file_size(entry / "app/base.apk") == 5);
    CHECK(std::filesystem::exists(entry / "storage/sdcard/picture/cover.png"));
}

TEST_CASE("GUI import takes the data pack out of a separately picked archive") {
    Fixture fixture;
    UploadFixture(fixture);
    REQUIRE(Decode(PollImport(fixture)).Root().Member("result")->Member("state")->String() == "ready");
    const auto pack = fixture.root / "data.zip", apk = fixture.root / "other.zip";
    ogplay::test::WriteZip(pack, {{"org.example.game/main.3.org.example.game.obb", "expansion"},
                                  {"game.apk", "ignored"},
                                  {"picture/cover.png", "png"}});
    ogplay::test::WriteZip(apk, {{"AndroidManifest.xml", "manifest"}});
    const auto attach = [&](const std::filesystem::path& path) {
        return Decode(
            ImportCall(fixture, "library.data_pack", R"({"job":"1","path":")" + path.generic_string() + "\"}"));
    };
    CHECK(attach(apk).Root().Member("error"));
    auto attached = attach(pack);
    auto result = attached.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("data")->Member("guest_dir")->String() == "/sdcard/Android/obb/org.example.game");
    CHECK(result->Member("data")->Member("files")->UnsignedInteger() == 1);
    REQUIRE(result->Member("extras")->Size() == 1);
    CHECK(result->Member("extras")->Element(0)->Member("name")->String() == "picture");
    CHECK(Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true,"external_dir":"/tmp"})"))
              .Root()
              .Member("error"));
    // Detached, the job takes no data; attached again, the archive's data and the chosen extra come in.
    REQUIRE(Decode(ImportCall(fixture, "library.data_pack", R"({"job":"1"})")).Root().Member("result"));
    CHECK(Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true,"extras":["picture"]})"))
              .Root()
              .Member("error"));
    REQUIRE(attach(pack).Root().Member("result"));
    REQUIRE(Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true,"extras":["picture"]})"))
                .Root()
                .Member("result"));
    const auto done = Decode(PollImport(fixture));
    REQUIRE(done.Root().Member("result")->Member("state")->String() == "imported");
    const auto entry =
        fixture.root / "library" / std::string(*done.Root().Member("result")->Member("installation_id")->String());
    CHECK(std::filesystem::exists(entry / "storage/sdcard/Android/obb/org.example.game/main.3.org.example.game.obb"));
    CHECK(std::filesystem::exists(entry / "storage/sdcard/picture/cover.png"));
    CHECK_FALSE(std::filesystem::exists(entry / "storage/sdcard/game.apk"));
}

TEST_CASE("GUI import takes only the package's own directories out of a picked data directory") {
    Fixture fixture;
    UploadFixture(fixture);
    REQUIRE(Decode(PollImport(fixture)).Root().Member("result")->Member("state")->String() == "ready");
    // Outside the library root: a data pack may not overlap the library.
    const std::filesystem::path picked = fixture.root.string() + "-pick";

    struct Cleanup {
        std::filesystem::path path;

        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{picked};

    const auto write = [&](const std::filesystem::path& relative, std::string_view text) {
        std::filesystem::create_directories((picked / relative).parent_path());
        std::ofstream(picked / relative, std::ios::binary) << text;
    };
    write("Android/data/org.example.game/files/a.pak", "pak");
    write("Android/obb/org.example.game/main.1.org.example.game.obb", "obb");
    write("Android/data/com.other/x", "other");
    const auto attach = [&](const std::filesystem::path& path) {
        return Decode(
            ImportCall(fixture, "library.data_pack", R"({"job":"1","path":")" + path.generic_string() + "\"}"));
    };
    auto attached = attach(picked / "Android");
    auto result = attached.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("kind")->String() == "directory");
    CHECK(result->Member("package")->String() == "org.example.game");
    const auto data = result->Member("data");
    CHECK(data->Member("guest_dir")->String() == "/sdcard/Android");
    REQUIRE(data->Member("entries")->Size() == 2);
    CHECK(data->Member("entries")->Element(0)->Member("name")->String() == "data/org.example.game");
    CHECK(data->Member("entries")->Element(1)->Member("name")->String() == "obb/org.example.game");
    CHECK(result->Member("extras")->Element(0)->Member("name")->String() == "data/com.other");
    // Linking refers to the host directory at the planned mount; extras only come with a copy.
    CHECK(Decode(ImportCall(fixture, "library.import",
                            R"({"job":"1","new_instance":true,"external_mode":"link","extras":["data/com.other"]})"))
              .Root()
              .Member("error"));
    REQUIRE(
        Decode(ImportCall(fixture, "library.import", R"({"job":"1","new_instance":true})")).Root().Member("result"));
    auto done = Decode(PollImport(fixture));
    REQUIRE(done.Root().Member("result")->Member("state")->String() == "imported");
    auto entry =
        fixture.root / "library" / std::string(*done.Root().Member("result")->Member("installation_id")->String());
    CHECK(std::filesystem::exists(entry / "storage/sdcard/Android/data/org.example.game/files/a.pak"));
    CHECK(std::filesystem::exists(entry / "storage/sdcard/Android/obb/org.example.game/main.1.org.example.game.obb"));
    CHECK_FALSE(std::filesystem::exists(entry / "storage/sdcard/Android/data/com.other"));
    CHECK(std::filesystem::exists(picked / "Android/data/com.other/x"));  // copied, never moved

    // With only the data directory present, picking Android links the package directory itself.
    std::filesystem::remove_all(picked / "Android/obb");
    auto started = Decode(ImportCall(fixture, "library.upload.begin", R"({"name":"game.apk","size":7})"));
    REQUIRE(started.Root().Member("result"));
    REQUIRE(Decode(ImportCall(fixture, "library.upload.chunk", R"({"job":"2","offset":0,"data":"Zml4dHVyZQ=="})"))
                .Root()
                .Member("result"));
    REQUIRE(Decode(ImportCall(fixture, "library.upload.finish", R"({"job":"2"})")).Root().Member("result"));
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        if (Decode(ImportCall(fixture, "library.job.poll", R"({"job":"2"})"))
                .Root()
                .Member("result")
                ->Member("state")
                ->String() == "ready")
            break;
        std::this_thread::yield();
    }
    attached = Decode(ImportCall(fixture, "library.data_pack",
                                 R"({"job":"2","path":")" + (picked / "Android").generic_string() + "\"}"));
    result = attached.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("data")->Member("guest_dir")->String() == "/sdcard/Android/data/org.example.game");
    REQUIRE(Decode(ImportCall(fixture, "library.import", R"({"job":"2","new_instance":true,"external_mode":"link"})"))
                .Root()
                .Member("result"));
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        done = Decode(ImportCall(fixture, "library.job.poll", R"({"job":"2"})"));
        if (done.Root().Member("result")->Member("state")->String() != "importing") break;
        std::this_thread::yield();
    }
    REQUIRE(done.Root().Member("result")->Member("state")->String() == "imported");
    entry = fixture.root / "library" / std::string(*done.Root().Member("result")->Member("installation_id")->String());
    std::ifstream settings(entry / "settings.toml");
    const std::string text{std::istreambuf_iterator<char>(settings), {}};
    CHECK(text.find("/sdcard/Android/data/org.example.game") != std::string::npos);
    CHECK(text.find("Android/data/org.example.game\"") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(entry / "storage/sdcard/Android"));
}

TEST_CASE("GUI import invalid external directory preserves ready analysis for retry") {
    Fixture fixture;
    UploadFixture(fixture);
    PollImport(fixture);
    CHECK(Decode(ImportCall(fixture, "library.import",
                            R"({"job":"1","new_instance":true,"external_dir":"missing-directory-fixture"})"))
              .Root()
              .Member("error"));
    CHECK(Decode(PollImport(fixture)).Root().Member("result")->Member("state")->String() == "ready");
    REQUIRE(Decode(ImportCall(fixture, "library.job.cancel", R"({"job":"1"})")).Root().Member("result"));
}

TEST_CASE("GUI Dashboard RPC only opens tracked ready instances") {
    Fixture fixture;
    const auto open = [&] {
        return Decode(fixture.rpc.Handle(
            R"({"jsonrpc":"2.0","id":1,"method":"dashboard.open","params":{"installation_id":"game"}})"));
    };
    CHECK(open().Root().Member("error").has_value());
    fixture.dashboards.push_back(
        {"game", 123, static_cast<std::uint16_t>(15971), "starting", "waiting", "disabled", "starting"});
    CHECK(open().Root().Member("error").has_value());
    fixture.dashboards[0].status = "ready";
    CHECK(open().Root().Member("result").has_value());
    CHECK(fixture.opened_dashboard == "game");
    auto list = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"dashboard.list"})"));
    CHECK(list.Root().Member("result")->Member("items")->Size() == 1);
    CHECK(
        Decode(
            fixture.rpc.Handle(
                R"({"jsonrpc":"2.0","id":1,"method":"dashboard.open","params":{"installation_id":"game","url":"http://example.org"}})"))
            .Root()
            .Member("error")
            .has_value());
    fixture.dashboards.clear();
    CHECK(open().Root().Member("error").has_value());
    CHECK(fixture.reads == 0);
}

TEST_CASE("GUI RPC removes only the confirmed stopped installation") {
    Fixture fixture;
    const auto entry = fixture.store.EntriesRoot() / "org.example.game";
    const auto sibling = fixture.store.EntriesRoot() / "org.example.game-2";
    const auto sandbox = entry / "storage" / "data";
    const auto external = fixture.root / "external";
    std::filesystem::create_directories(sibling);
    std::ofstream(sibling / "instance.toml") << "damaged";
    std::filesystem::create_directories(sandbox);
    std::filesystem::create_directories(external);
    std::ofstream(sandbox / "save.dat") << "save";
    std::ofstream(external / "data.obb") << "data";
    std::ofstream(fixture.root / "original.apk") << "source";
    for (const auto* params :
         {R"({"installation_id":"org.example.game"})", R"({"installation_id":"org.example.game","confirmed":false})",
          R"({"installation_id":"org.example.game","confirmed":1})",
          R"({"installation_id":"org.example.game","confirmed":true,"path":"../sandbox"})",
          R"({"installation_id":"org.example.game","confirmed":true,"delete_saves":"yes"})",
          R"({"installation_id":"../sandbox","confirmed":true})", R"({"installation_id":"absent","confirmed":true})"}) {
        const auto response = Decode(fixture.rpc.Handle(
            std::string(R"({"jsonrpc":"2.0","id":1,"method":"library.remove","params":)") + params + "}"));
        CHECK(response.Root().Member("error").has_value());
        CHECK(std::filesystem::exists(entry / "app/base.apk"));
    }
    const auto request =
        R"({"jsonrpc":"2.0","id":1,"method":"library.remove","params":{"installation_id":"org.example.game","confirmed":true}})";
    fixture.context.running_packages = {"org.example.game"};
    std::ofstream(entry / "settings.toml") << "invalid TOML [";
    CHECK(Decode(fixture.rpc.Handle(request)).Root().Member("error").has_value());
    CHECK(std::filesystem::exists(entry / "app/base.apk"));
    fixture.context.running_packages.clear();
    {
        ogplay::app::RunningLease externally_running(fixture.root, "org.example.game");
        auto rejected = Decode(fixture.rpc.Handle(request));
        REQUIRE(rejected.Root().Member("error"));
        CHECK(rejected.Root().Member("error")->Member("code")->Integer() == -32002);
        CHECK(std::filesystem::exists(entry / "app/base.apk"));
    }
    const auto removed = Decode(fixture.rpc.Handle(request));
    REQUIRE(removed.Root().Member("result").has_value());
    CHECK(removed.Root().Member("result")->Member("removed")->Bool() == true);
    // Only the storage stays, for the next import of the package.
    CHECK_FALSE(std::filesystem::exists(entry / "instance.toml"));
    CHECK_FALSE(std::filesystem::exists(entry / "app"));
    CHECK_FALSE(std::filesystem::exists(entry / "settings.toml"));
    CHECK(std::filesystem::is_directory(sibling));
    CHECK(std::filesystem::exists(sandbox / "save.dat"));
    CHECK(std::filesystem::exists(external / "data.obb"));
    CHECK(std::filesystem::exists(fixture.root / "original.apk"));
    CHECK(Decode(fixture.rpc.Handle(request)).Root().Member("error").has_value());

    const auto sibling_saves = sibling / "storage";
    std::filesystem::create_directories(sibling_saves);
    std::ofstream(sibling_saves / "save.dat") << "save";
    const auto with_saves = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":1,"method":"library.remove","params":{"installation_id":"org.example.game-2","confirmed":true,"delete_saves":true}})"));
    REQUIRE(with_saves.Root().Member("result").has_value());
    CHECK_FALSE(std::filesystem::exists(sibling));
    CHECK_FALSE(std::filesystem::exists(sibling_saves));
    CHECK(std::filesystem::exists(sandbox / "save.dat"));
}

TEST_CASE("GUI RPC clears the saves of a confirmed stopped installation and keeps its identity") {
    Fixture fixture;
    const auto entry = fixture.store.EntriesRoot() / "org.example.game";
    // Storage as the runtime writes it: identity.toml, then guest paths 1:1 under data/ and sdcard/.
    const auto sandbox = entry / "storage";
    const std::string meta = "schema = 1\npackage = \"org.example.game\"\nandroid_id = \"0123456789abcdef\"\n";
    for (const auto* root : {"data/files", "sdcard/Android/data/org.example.game/files", "sdcard/vendor"})
        std::filesystem::create_directories(sandbox / root);
    std::ofstream(sandbox / "identity.toml") << meta;
    std::ofstream(sandbox / "data/files/save.dat") << "save";
    std::ofstream(sandbox / "sdcard/Android/data/org.example.game/files/cache.bin") << "cache";
    std::ofstream(sandbox / "sdcard/vendor/profile.sav") << "profile";
    // What Android's clear data removes: the app's private and app-specific external files.
    const auto saved = [&] {
        std::size_t count{};
        for (const auto* root : {"data", "sdcard/Android/data/org.example.game"})
            count += static_cast<std::size_t>(
                std::distance(std::filesystem::recursive_directory_iterator(sandbox / root), {}));
        return count;
    };
    REQUIRE(saved() == 4);
    for (const auto* params :
         {R"({"installation_id":"org.example.game"})", R"({"installation_id":"org.example.game","confirmed":false})",
          R"({"installation_id":"org.example.game","confirmed":true,"delete_saves":true})",
          R"({"installation_id":"../sandbox","confirmed":true})", R"({"installation_id":"absent","confirmed":true})"}) {
        const auto response = Decode(fixture.rpc.Handle(
            std::string(R"({"jsonrpc":"2.0","id":1,"method":"library.clear_data","params":)") + params + "}"));
        CHECK(response.Root().Member("error").has_value());
    }
    CHECK(saved() == 4);
    const auto request =
        R"({"jsonrpc":"2.0","id":1,"method":"library.clear_data","params":{"installation_id":"org.example.game","confirmed":true}})";
    fixture.context.running_packages = {"org.example.game"};
    CHECK(Decode(fixture.rpc.Handle(request)).Root().Member("error")->Member("code")->Integer() == -32002);
    fixture.context.running_packages.clear();
    {
        ogplay::app::RunningLease externally_running(fixture.root, "org.example.game");
        CHECK(Decode(fixture.rpc.Handle(request)).Root().Member("error").has_value());
    }
    CHECK(saved() == 4);
    const auto cleared = Decode(fixture.rpc.Handle(request));
    REQUIRE(cleared.Root().Member("result").has_value());
    CHECK(cleared.Root().Member("result")->Member("cleared")->Bool() == true);
    CHECK(saved() == 0);
    // Shared storage outside the app's own directories stays, as on a device.
    CHECK(std::filesystem::exists(sandbox / "sdcard/vendor/profile.sav"));
    std::ifstream input(sandbox / "identity.toml");
    CHECK(std::string(std::istreambuf_iterator<char>(input), {}) == meta);
    CHECK(std::filesystem::exists(entry / "app/base.apk"));
    CHECK(std::filesystem::exists(entry / "instance.toml"));
}

TEST_CASE("INP-7 GUI opens the key editor only for a running instance whose editor is ready") {
    Fixture fixture;
    const auto open = [&] {
        return Decode(fixture.rpc.Handle(
            R"({"jsonrpc":"2.0","id":1,"method":"controls.open","params":{"installation_id":"game"}})"));
    };
    auto response = open();
    REQUIRE(response.Root().Member("error").has_value());
    CHECK(response.Root().Member("error")->Member("code")->Integer() == -32004);
    fixture.dashboards.push_back(
        {"game", 123, std::nullopt, "disabled", "MCP off", "starting", "host.keyEditor.waiting"});
    CHECK(open().Root().Member("error")->Member("code")->Integer() == -32002);
    CHECK(fixture.opened_editor.empty());
    fixture.dashboards[0].editor_status = "ready";
    CHECK(open().Root().Member("result")->Member("opened")->Bool() == true);
    CHECK(fixture.opened_editor == "game");
    const auto list = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"dashboard.list"})"));
    const auto item = list.Root().Member("result")->Member("items")->Element(0);
    CHECK(item->Member("key_editor_status")->String() == "ready");
    CHECK_FALSE(item->Member("token").has_value());
    CHECK(
        Decode(
            fixture.rpc.Handle(
                R"({"jsonrpc":"2.0","id":1,"method":"controls.open","params":{"installation_id":"game","token":"x"}})"))
            .Root()
            .Member("error")
            .has_value());
}

TEST_CASE("gui_rpc system_language accompanies get and set and notifies only on actual change") {
    Fixture fixture;
    const auto get = [&] { return Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"settings.get"})")); };
    auto initial = get();
    const auto result = *initial.Root().Member("result");
    CHECK(result.Member("system_language")->String() == UiLanguageTag(SystemUiLanguage()));
    CHECK(result.Member("values")->Member("language")->String() == "system");
    for (const auto language : {"zh-CN", "en-US", "system", "system"}) {
        auto current = get();
        const auto config = LoadLibraryConfig(fixture.root);
        const auto previous = ResolveUiLanguage(std::get<std::string>(Setting(config, "language")));
        const auto count = fixture.language_changes.size();
        app::JsonWriter writer;
        const auto request = writer.Object(), params = writer.Object(), values = writer.Object();
        writer.AddString(request, "jsonrpc", "2.0");
        writer.AddInteger(request, "id", 2);
        writer.AddString(request, "method", "settings.set");
        writer.AddString(params, "revision", *current.Root().Member("result")->Member("revision")->String());
        writer.AddString(values, "language", language);
        writer.Add(params, "values", values);
        writer.Add(request, "params", params);
        auto saved = Decode(fixture.rpc.Handle(writer.Serialize(request)));
        const auto response = saved.Root().Member("result");
        REQUIRE(response);
        CHECK(response->Member("system_language")->String() == UiLanguageTag(SystemUiLanguage()));
        CHECK(response->Member("values")->Member("language")->String() == language);
        const auto next = ResolveUiLanguage(language);
        CHECK(fixture.language_changes.size() == count + (next != previous ? 1U : 0U));
        if (next != previous) CHECK(fixture.language_changes.back() == next);
    }
    CHECK(std::get<std::string>(Setting(LoadLibraryConfig(fixture.root), "language")) == "system");
}

TEST_CASE("gui_rpc errors name the message and the next step, with parameters kept apart") {
    Fixture fixture;
    fixture.context.running_packages = {"org.example.game"};
    const auto document = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":3,"method":"library.launch","params":{"installation_id":"org.example.game"}})"));
    const auto error = document.Root().Member("error");
    REQUIRE(error);
    CHECK(error->Member("message_id")->String() == "host.error.notLaunchable");
    CHECK(error->Member("params")->Member("status")->String() == "running");
    CHECK(error->Member("next_step_id")->String() == "host.next.checkLaunchState");
    CHECK(fixture.launches == 0);
    fixture.context.running_packages.clear();
    fixture.fail_template_launch = true;
    const auto exception = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":4,"method":"library.launch","params":{"installation_id":"org.example.game"}})"));
    const auto failure = exception.Root().Member("error");
    REQUIRE(failure);
    CHECK(failure->Member("message_id")->String() == "host.error.iconMissing");
    CHECK(failure->Member("next_step_id")->String() == "host.next.checkLibrary");
    CHECK(failure->Member("params")->Member("path")->String() == "/missing/icon.png");
}

namespace {
bool HasField(const app::JsonValue& fields, std::string_view key) {
    for (std::size_t index = 0; index < fields.Size(); ++index)
        if (fields.Element(index)->Member("key")->String() == key) return true;
    return false;
}

std::optional<std::int64_t> ErrorCode(Fixture& fixture, const std::string& request) {
    const auto response = Decode(fixture.rpc.Handle(request));
    const auto error = response.Root().Member("error");
    return error ? error->Member("code")->Integer() : std::nullopt;
}
}  // namespace

TEST_CASE("gui_platform Windows ANGLE settings persist, inherit and drive launch previews") {
    for (const auto* name : {"Windows", "Darwin", "Linux"}) {
        auto platform = frontend::GuiPlatform::Desktop();
        platform.name = name;
        Fixture fixture(platform);
        const bool windows = platform.name == "Windows";
        const auto game = fixture.root / "library/org.example.game";
        const auto read = [&](bool instance) {
            return Decode(fixture.rpc.Handle(
                instance
                    ? R"({"jsonrpc":"2.0","id":1,"method":"game_settings.get","params":{"installation_id":"org.example.game"}})"
                    : R"({"jsonrpc":"2.0","id":1,"method":"settings.get"})"));
        };
        const auto save = [&](bool instance, std::string values) {
            const auto page = read(instance);
            const auto result = page.Root().Member("result");
            REQUIRE(result);
            CHECK(HasField(*result->Member("fields"), "angle_backend") == windows);
            CHECK(HasField(*result->Member("fields"), "gpu_adapter") == windows);
            app::JsonWriter writer;
            const auto request = writer.Object(), params = writer.Object();
            writer.AddString(request, "jsonrpc", "2.0");
            writer.AddUnsignedInteger(request, "id", 2);
            writer.AddString(request, "method", instance ? "game_settings.set" : "settings.set");
            if (instance) writer.AddString(params, "installation_id", "org.example.game");
            writer.AddString(params, "revision", *result->Member("revision")->String());
            writer.Add(params, "values", writer.Copy(Decode(values).Root()));
            writer.Add(request, "params", params);
            return Decode(fixture.rpc.Handle(writer.Serialize(request)));
        };
        const auto preview = [&](std::string_view flag = "--angle-backend") -> std::string {
            const auto page = read(true);
            const auto argv = page.Root().Member("result")->Member("previews")->Member("normal")->Member("argv");
            REQUIRE(argv);
            REQUIRE(argv->Size() > 0);
            for (std::size_t i = 1; i < argv->Size(); ++i)
                if (argv->Element(i - 1)->String() == flag) return std::string(*argv->Element(i)->String());
            return {};
        };
        CHECK(preview().empty());
        CHECK(preview("--gpu-adapter").empty());
        CHECK(save(false, R"({"gpu_adapter":"pnp/A"})").Root().Member("result").has_value() == windows);
#if defined(_WIN32)
        if (windows) {
            CHECK(preview("--gpu-adapter") == "pnp/A");
            REQUIRE(save(true, R"({"gpu_adapter":"automatic"})").Root().Member("result"));
            CHECK(preview("--gpu-adapter").empty());
            REQUIRE(save(true, R"({"gpu_adapter":"pnp/B"})").Root().Member("result"));
            CHECK(preview("--gpu-adapter") == "pnp/B");
            REQUIRE(save(true, "{}").Root().Member("result"));
            CHECK(preview("--gpu-adapter") == "pnp/A");
            REQUIRE(save(false, R"({"gpu_adapter":"automatic"})").Root().Member("result"));
            CHECK(preview("--gpu-adapter").empty());
        }
#endif
        CHECK(save(false, R"({"angle_backend":"vulkan"})").Root().Member("result").has_value() == windows);
        if (!windows) {
            CHECK(save(true, R"({"angle_backend":"d3d11"})").Root().Member("error"));
            app::SaveGameSettings(game, {{{"angle_backend", std::string("vulkan")}}});
            CHECK(preview().empty());
            continue;
        }
#if defined(_WIN32)
        CHECK(preview() == "vulkan");
        REQUIRE(save(true, R"({"angle_backend":"automatic"})").Root().Member("result"));
        CHECK(preview().empty());
        REQUIRE(save(true, R"({"angle_backend":"d3d11"})").Root().Member("result"));
        CHECK(preview() == "d3d11");
        REQUIRE(save(true, "{}").Root().Member("result"));
        CHECK(preview() == "vulkan");
        std::ofstream(game / "settings.toml") << "schema = 1\nangle_backend = \"software-only\"\n";
        CHECK(preview() == "vulkan");
        std::ofstream(fixture.root / "config.toml") << "schema = 2\nangle_backend = \"hardware-only\"\n";
        CHECK(preview().empty());
#endif
    }
}

TEST_CASE("gui_platform android returns to the one running game and starts no second one beside it") {
    Fixture fixture(frontend::GuiPlatform::Android());
    const auto other = fixture.root / "library/org.example.other";
    std::filesystem::create_directories(other / "app");
    std::ofstream(other / "app/base.apk") << "fixture";
    std::ofstream(other / "instance.toml") << "schema = 1\npackage = \"org.example.other\"\ndisplay_name = \"另一个\"\n"
                                              "version_code = 1\nversion_name = \"1.0\"\nimported_at = \"now\"\n";
    fixture.context.running_packages = {"org.example.game"};
    const auto call = [&](std::string_view method, std::string_view id) {
        return "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" + std::string(method) +
               "\",\"params\":{\"installation_id\":\"" + std::string(id) + "\"}}";
    };
    CHECK(Decode(fixture.rpc.Handle(call("library.resume", "org.example.game"))).Root().Member("result").has_value());
    CHECK(fixture.resumed == "org.example.game");
    CHECK(Decode(fixture.rpc.Handle(call("library.stop", "org.example.game"))).Root().Member("result").has_value());
    CHECK(fixture.stopped == "org.example.game");
    // Only a running game can be gone back to or closed; another one does not start while it runs.
    CHECK(ErrorCode(fixture, call("library.resume", "org.example.other")) == -32001);
    CHECK(ErrorCode(fixture, call("library.launch", "org.example.other")) == -32003);
    CHECK(fixture.launches == 0);
    fixture.context.running_packages.clear();
    CHECK(Decode(fixture.rpc.Handle(call("library.launch", "org.example.other"))).Root().Member("result").has_value());
    CHECK(fixture.launches == 1);

    Fixture desktop;
    CHECK(ErrorCode(desktop, call("library.resume", "org.example.game")) == -32601);
    CHECK(ErrorCode(desktop, call("library.stop", "org.example.game")) == -32601);
}

TEST_CASE("gui_platform desktop offers every launcher capability") {
    Fixture fixture;
    const auto response = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"host.features"})"));
    const auto features = response.Root().Member("result")->Member("features");
    REQUIRE(features.has_value());
    CHECK(features->Size() == 9);
    for (const auto key : features->Keys())
        CHECK(features->Member(key)->Bool() == std::optional<bool>{true});
    CHECK(ErrorCode(fixture, R"({"jsonrpc":"2.0","id":1,"method":"host.features","params":{"x":1}})") == -32602);
}

TEST_CASE("gui_platform android leaves out desktop and developer capabilities") {
    Fixture fixture(frontend::GuiPlatform::Android());
    const auto features = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"host.features"})"));
    const auto result = features.Root().Member("result");
    CHECK(result->Member("platform")->String() == ogplay::app::HostPlatformName());
    for (const auto* name : {"key_editor", "dashboard", "mcp", "launch_modes", "open_directory", "desktop_window",
                             "path_settings", "file_upload", "developer"})
        CHECK(result->Member("features")->Member(name)->Bool() == std::optional<bool>{false});

    // Left-out capabilities have no methods: the same answer as a method that never existed.
    for (
        const auto* request :
        {R"({"jsonrpc":"2.0","id":1,"method":"controls.open","params":{"installation_id":"org.example.game"}})",
         R"({"jsonrpc":"2.0","id":1,"method":"dashboard.list"})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.open_dir","params":{"installation_id":"org.example.game","kind":"log"}})",
         R"({"jsonrpc":"2.0","id":1,"method":"settings.open_dir","params":{"kind":"library"}})",
         R"({"jsonrpc":"2.0","id":1,"method":"settings.icon_preview"})",
         R"({"jsonrpc":"2.0","id":1,"method":"library.upload.begin","params":{"name":"a.apk","size":1}})"})
        CHECK(ErrorCode(fixture, request) == -32601);
    CHECK(fixture.opens == 0);
    // A picked directory may be a temporary copy here, so it is never kept by reference.
    CHECK(
        ErrorCode(
            fixture,
            R"({"jsonrpc":"2.0","id":1,"method":"library.data_mount.apply","params":{"installation_id":"org.example.game","external_guest_dir":"/sdcard","external_dir":"/tmp"}})") ==
        -32602);

    const auto settings = Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"settings.get"})"));
    const auto fields = *settings.Root().Member("result")->Member("fields");
    const auto values = *settings.Root().Member("result")->Member("values");
    CHECK(HasField(fields, "language"));
    CHECK(HasField(fields, "cpu_cores"));  // the global default of a per-game value
    for (const auto* key : {"mcp_enabled", "mcp_port", "dashboard_auto_open", "interpreter", "profiles_dir",
                            "window_mode", "minimize_on_launch", "running_icon", "angle_backend", "keymap"}) {
        CHECK_FALSE(HasField(fields, key));
        CHECK_FALSE(values.Member(key).has_value());
    }
    CHECK(fields.Size() == values.Size());
    const auto set = [&](std::string_view key, bool value) {
        app::JsonWriter writer;
        const auto root = writer.Object(), params = writer.Object(), patch = writer.Object();
        writer.AddString(root, "jsonrpc", "2.0");
        writer.AddInteger(root, "id", 2);
        writer.AddString(root, "method", "settings.set");
        writer.AddBool(patch, key, value);
        writer.Add(params, "values", patch);
        writer.Add(params, "revision", writer.Copy(*settings.Root().Member("result")->Member("revision")));
        writer.Add(root, "params", params);
        return writer.Serialize(root);
    };
    CHECK(ErrorCode(fixture, set("mcp_enabled", true)) == -32602);
    CHECK(std::get<bool>(ogplay::app::Setting(ogplay::app::LoadLibraryConfig(fixture.root), "mcp_enabled")) == false);
    CHECK(ErrorCode(fixture, set("show_exit_log", false)) == std::nullopt);

    const auto game = Decode(fixture.rpc.Handle(
        R"({"jsonrpc":"2.0","id":1,"method":"game_settings.get","params":{"installation_id":"org.example.game"}})"));
    const auto game_result = game.Root().Member("result");
    CHECK(HasField(*game_result->Member("fields"), "cpu_cores"));
    for (const auto* key : {"mcp_manual_step", "mcp_enabled", "ephemeral_sandbox", "external_dir", "supersample"}) {
        CHECK_FALSE(HasField(*game_result->Member("fields"), key));
        CHECK_FALSE(game_result->Member("inherited")->Member(key).has_value());
    }
    CHECK(game_result->Member("previews")->Size() == 1);
    const auto argv = game_result->Member("previews")->Member("normal")->Member("argv");
    REQUIRE(argv->Size() > 0);
    CHECK(argv->Element(0)->String()->ends_with("base.apk"));

    CHECK(
        ErrorCode(
            fixture,
            R"({"jsonrpc":"2.0","id":1,"method":"library.launch","params":{"installation_id":"org.example.game","mode":"preflight"}})") ==
        -32602);
    CHECK(fixture.launches == 0);
    CHECK(
        ErrorCode(
            fixture,
            R"({"jsonrpc":"2.0","id":1,"method":"library.launch","params":{"installation_id":"org.example.game"}})") ==
        std::nullopt);
    REQUIRE(fixture.plan.has_value());
    // The game is entered in-process: options only, no executable, no key editor token or port.
    CHECK(std::find(fixture.plan->argv.begin(), fixture.plan->argv.end(), "--run-game") == fixture.plan->argv.end());
    CHECK(fixture.plan->argv.front().ends_with("base.apk"));
    CHECK(fixture.plan->control_token.empty());
    CHECK_FALSE(fixture.plan->key_editor_port.has_value());
    CHECK_FALSE(fixture.plan->mcp_port.has_value());
}

TEST_CASE("gui_rpc setting schema has its wording in the web UI source catalog") {
    // The host sends keys and codes only; settings.ts words them as setting.<key>.label/.hint,
    // settings.group.<group>, setting.unit.<unit> and setting.reserved.<reserved>.
    std::ifstream file(std::filesystem::path(OGPLAY_SOURCE_DIR) / "webui/apps/gui/shared/messages/zh-CN.ts");
    REQUIRE(file);
    const std::string catalog{std::istreambuf_iterator<char>(file), {}};
    const auto has = [&](const std::string& id) { return catalog.find("\"" + id + "\":") != std::string::npos; };
    std::set<std::string> keys;
    for (const auto* definitions : {&app::SettingDefinitions(), &app::GameSettingDefinitions()}) {
        for (const auto& field : *definitions) {
            keys.insert(field.key);
            CHECK_MESSAGE(has("setting." + field.key + ".label"), field.key);
            CHECK_MESSAGE(has("settings.group." + field.group), field.key);
            if (!field.unit.empty()) CHECK_MESSAGE(has("setting.unit." + field.unit), field.key);
            if (!field.reserved.empty()) CHECK_MESSAGE(has("setting.reserved." + field.reserved), field.key);
            CHECK(field.label.find_first_of("\xE4\xE5\xE6\xE7\xE8\xE9") == std::string::npos);  // English for CLI
        }
    }
    // Every field message belongs to a field the host still has.
    for (std::size_t at = catalog.find("\"setting."); at != std::string::npos;
         at = catalog.find("\"setting.", at + 1)) {
        const auto start = at + 9, end = catalog.find('.', start);
        const auto key = catalog.substr(start, end - start);
        if (key == "unit" || key == "reserved" || key == "choice") continue;
        CHECK_MESSAGE(keys.contains(key), key);
    }
}

TEST_CASE("GUI RPC builds the diagnostic report and opens the issue form with only a title") {
    Fixture fixture;
    const auto call = [&](const std::string& method, const std::string& extra = "") {
        return Decode(fixture.rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":")" + method +
                                         R"(","params":{"installation_id":"org.example.game")" + extra + "}}"));
    };
    auto built = call("library.diagnostic_report");
    const auto result = built.Root().Member("result");
    REQUIRE(result);
    const std::string title(*result->Member("title")->String());
    CHECK_FALSE(title.empty());
    // The placeholder APK is no APK: that fact is reported as unavailable and the rest stays.
    CHECK(result->Member("markdown")->String()->find("**APK**: unavailable") != std::string_view::npos);
    CHECK(result->Member("markdown")->String()->find("`org.example.game`") != std::string_view::npos);
    CHECK(call("library.open_issue").Root().Member("result")->Member("opened")->Bool() == true);
    CHECK(fixture.opened_url.starts_with(
        "https://github.com/poping520/OGPlay/issues/new?template=game-issue.yml&title="));
    CHECK(fixture.opened_url.find(' ') == std::string::npos);
    fixture.opened_url.clear();
    CHECK(call("library.open_issue", R"(,"url":"https://example.com")").Root().Member("error"));
    CHECK(fixture.opened_url.empty());
}
