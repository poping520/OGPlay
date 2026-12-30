#include <doctest/doctest.h>
#include "apk_fixture.h"
#include "zip_fixture.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <thread>
#include "frontend/gui/rpc.h"
#include "ogplay/app/encoding.h"
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/app/apk_inspect.h"

namespace {

using ogplay::test::MinimalApk;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<std::uint64_t> sequence{};
        path = std::filesystem::temp_directory_path() /
               ("ogplay-gui-import-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "-" + std::to_string(sequence.fetch_add(1)));
        std::filesystem::create_directories(path);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        static_cast<void>(std::filesystem::remove_all(path, error));
    }

    std::filesystem::path path;
};

ogplay::app::ApkImportAnalysis Analysis() {
    ogplay::app::ApkImportAnalysis analysis;
    analysis.source_apk = std::filesystem::absolute("fixture.apk");
    analysis.manifest.package = "org.example.game";
    analysis.manifest.version_code = 42;
    analysis.manifest.version_name = "1.2.3";
    analysis.display_name = "示例游戏";
    analysis.icon_png = {std::byte{1}, std::byte{2}};
    return analysis;
}

}  // namespace

TEST_CASE("GUI import modal stays alive while a host dialog is pending") {
    CHECK_FALSE(ogplay::frontend::CanDismissImportModal(true));
    CHECK(ogplay::frontend::CanDismissImportModal(false));
}

TEST_CASE("GUI import builds exact metadata without inventing a Profile") {
    const auto request = ogplay::app::BuildLibraryImport(Analysis(), std::nullopt, "2026-08-13T00:00:00Z");
    CHECK(request.metadata.package == "org.example.game");
    CHECK(request.metadata.display_name == "示例游戏");
    CHECK(request.metadata.version_code == 42);
    CHECK(request.metadata.version_name == "1.2.3");
    CHECK_FALSE(request.metadata.profile_id.has_value());
    CHECK_FALSE(request.external_dir.has_value());
    CHECK(request.icon_png == std::vector<std::byte>{std::byte{1}, std::byte{2}});
}

TEST_CASE("GUI import analyzes a valid unmatched APK without native libraries") {
    const ogplay::app::ProfileCatalog catalog;
    const auto analysis = ogplay::app::AnalyzeApkImport(MinimalApk(), "selected.apk", catalog);
    CHECK(analysis.manifest.package == "org.example.game");
    CHECK(analysis.manifest.version_code == 9);
    CHECK(analysis.display_name == "org.example.game");
    CHECK_FALSE(analysis.profile.has_value());
    CHECK(analysis.icon_png.empty());
    CHECK(analysis.visual_fallbacks.size() == 2);
}

TEST_CASE("GUI import accepts optional external data only as a real directory") {
    TemporaryDirectory temporary;
    const auto external = temporary.path / "external";
    std::filesystem::create_directories(external);
    auto analysis = Analysis();
    analysis.profile = ogplay::app::ProfileSummary{"org.example.game"};

    const auto skipped = ogplay::app::BuildLibraryImport(analysis, std::nullopt, "2026-08-13T00:00:00Z");
    CHECK(skipped.metadata.profile_id == "org.example.game");
    CHECK_FALSE(skipped.external_dir.has_value());
    CHECK(skipped.external_guest_dir == "/sdcard");

    const auto selected =
        ogplay::app::BuildLibraryImport(analysis, external, "2026-08-13T00:00:00Z", "/sdcard/Games/Example");
    CHECK(selected.external_guest_dir == "/sdcard/Games/Example");
    CHECK_THROWS(static_cast<void>(ogplay::app::BuildLibraryImport(analysis, external, "now", "/data")));
    CHECK(selected.external_dir == std::filesystem::absolute(external).lexically_normal());
    CHECK_THROWS_AS(static_cast<void>(
                        ogplay::app::BuildLibraryImport(analysis, temporary.path / "missing", "2026-08-13T00:00:00Z")),
                    ogplay::app::LibraryError);
}

TEST_CASE("GUI import rejects missing APK and empty timestamp explicitly") {
    const ogplay::app::ProfileCatalog catalog;
    CHECK_THROWS_AS(static_cast<void>(ogplay::app::AnalyzeApkImportFile("missing.apk", catalog)),
                    ogplay::app::LibraryError);
    CHECK_THROWS_AS(static_cast<void>(ogplay::app::BuildLibraryImport(Analysis(), std::nullopt, "")),
                    ogplay::app::LibraryError);
}

TEST_CASE("GUI RPC imports a real minimal APK from the analyzed snapshot") {
    using namespace ogplay;
    using namespace ogplay::app;
    TemporaryDirectory temporary;
    ogplay::app::LibraryStore store(temporary.path);
    frontend::GuiRpcService rpc(
        store, temporary.path / "ogplay.exe",
        {[](const auto&) { return frontend::LibraryViewContext{}; },
         [](const auto&) {},
         [](const auto&) {},
         [](const auto& source) { return ogplay::app::AnalyzeApkImportFile(source, app::ProfileCatalog{}); },
         {},
         [] { return std::string("2026-09-22T00:00:00Z"); }});
    const auto call = [&](std::string_view method, std::string_view params) {
        app::JsonParseError error;
        auto document = app::JsonDocument::ParseStrict(rpc.Handle("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" +
                                                                  std::string(method) +
                                                                  "\",\"params\":" + std::string(params) + "}"),
                                                       error);
        REQUIRE(document);
        REQUIRE_FALSE(document->Root().Member("error"));
        return std::move(*document);
    };
    const auto poll = [&] {
        for (unsigned i = 0; i < 100000; ++i) {
            auto result = call("library.job.poll", R"({"job":"1"})");
            const auto state = result.Root().Member("result")->Member("state")->String();
            if (state != "analyzing" && state != "importing") return result;
            std::this_thread::yield();
        }
        throw std::runtime_error("job did not settle");
    };
    const auto bytes = MinimalApk();
    call("library.upload.begin", "{\"name\":\"fixture.apk\",\"size\":" + std::to_string(bytes.size()) + "}");
    call("library.upload.chunk", "{\"job\":\"1\",\"offset\":0,\"data\":\"" + app::EncodeBase64(bytes) + "\"}");
    call("library.upload.finish", R"({"job":"1"})");
    const auto ready = poll();
    CHECK(ready.Root().Member("result")->Member("state")->String() == "ready");
    CHECK(ready.Root().Member("result")->Member("summary")->Member("version_code")->UnsignedInteger() == 9);
    call("library.import", R"({"job":"1","new_instance":true,"external_guest_dir":"/sdcard/Games/Example"})");
    CHECK(poll().Root().Member("result")->Member("state")->String() == "imported");
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].metadata->package == "org.example.game");
    CHECK(entries[0].metadata->version_code == 9);
    // Without a data pack a mount means nothing, so none is recorded.
    CHECK_FALSE(ogplay::app::LoadGameSettings(entries[0].directory).values.contains("external_guest_dir"));
    CHECK_FALSE(entries[0].metadata->data_dir.has_value());
    const auto analyzed =
        ogplay::app::AnalyzeApkImportFile(entries[0].directory / "app/base.apk", app::ProfileCatalog{});
    CHECK(analyzed.manifest.version_code == 9);
    CHECK_FALSE(std::filesystem::exists(temporary.path / ".gui-import-1"));
    call("library.upload.begin", R"({"name":"broken.apk","size":1})");
    call("library.upload.chunk", R"({"job":"2","offset":0,"data":"YQ=="})");
    call("library.upload.finish", R"({"job":"2"})");
    bool failed = false;
    for (unsigned i = 0; i < 100000; ++i) {
        const auto status = call("library.job.poll", R"({"job":"2"})");
        if (status.Root().Member("result")->Member("state")->String() == "failed") {
            CHECK(status.Root().Member("result")->Member("failure")->Member("text"));
            failed = true;
            break;
        }
        std::this_thread::yield();
    }
    CHECK(failed);
    CHECK(store.LoadEntries().size() == 1);
    CHECK_FALSE(std::filesystem::exists(temporary.path / ".gui-import-2"));
}

TEST_CASE("GUI RPC describes a data directory for the mount preview") {
    using namespace ogplay;
    TemporaryDirectory temporary;
    app::LibraryStore store(temporary.path / "library");
    frontend::GuiRpcService rpc(
        store, temporary.path / "ogplay.exe",
        {[](const auto&) { return frontend::LibraryViewContext{}; },
         [](const auto&) {},
         [](const auto&) {},
         [](const auto& source) { return app::AnalyzeApkImportFile(source, app::ProfileCatalog{}); },
         {},
         [] { return std::string("2026-10-20T00:00:00Z"); }});
    const auto data = temporary.path / "Pack";
    std::filesystem::create_directories(data / "data" / "levels");
    std::ofstream(data / "data" / "levels" / "one.bin") << "1234";
    std::ofstream(data / "Readme.txt") << "hi";
    for (int index = 0; index < 9; ++index)
        std::ofstream(data / ("extra" + std::to_string(index) + ".dat")) << "x";
    const auto handle = [&](const std::filesystem::path& path) {
        app::JsonParseError error;
        auto document = app::JsonDocument::ParseStrict(
            rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"library.external.inspect","params":{"path":")" +
                       path.generic_string() + "\"}}"),
            error);
        REQUIRE(document);
        return std::move(*document);
    };
    const auto described = handle(data);
    const auto result = described.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("entry_count")->UnsignedInteger() == 11);
    CHECK(result->Member("files")->UnsignedInteger() == 11);
    CHECK(result->Member("bytes")->UnsignedInteger() == 15);
    CHECK(result->Member("truncated")->Bool() == false);
    const auto entries = result->Member("entries");
    REQUIRE(entries->Size() == 8);
    // Directories come first so the mount preview shows the layout's shape.
    CHECK(entries->Element(0)->Member("name")->String() == "data");
    CHECK(entries->Element(0)->Member("directory")->Bool() == true);
    CHECK(entries->Element(1)->Member("directory")->Bool() == false);
    CHECK(result->Member("suggested_guest_dir")->String() == "/sdcard/Pack");
    CHECK(handle(data / "missing").Root().Member("error"));
    const auto nested = temporary.path / "Android" / "data" / "com.example.game";
    std::filesystem::create_directories(nested);
    CHECK(handle(temporary.path).Root().Member("result")->Member("suggested_guest_dir")->IsNull());
    CHECK(handle(nested).Root().Member("result")->Member("suggested_guest_dir")->String() ==
          "/sdcard/Android/data/com.example.game");
}

TEST_CASE("GUI RPC moves game data in with a game, out to a file the user names, back in and undone") {
    using namespace ogplay;
    using namespace ogplay::app;
    TemporaryDirectory temporary;
    LibraryStore store(temporary.path / "library-root");
    const auto apk = MinimalApk();
    const auto pack = temporary.path / "pack.zip";
    const std::string data = "data/data/org.example.game/";
    test::WriteZip(pack, {{"game.apk", std::string(reinterpret_cast<const char*>(apk.data()), apk.size())},
                          {"Android/obb/org.example.game/main.9.org.example.game.obb", "obb"},
                          {data + "files/a.sav", "packed"}});
    const auto other = temporary.path / "other.zip";
    test::WriteZip(other, {{"data/data/org.other/files/a.sav", "other"}});
    std::optional<std::filesystem::path> destination = temporary.path / "saved.zip";
    std::string suggested;
    frontend::GuiRpcHost host;
    host.context = [](const auto&) { return frontend::LibraryViewContext{}; };
    host.launch = [](const auto&) {};
    host.open_directory = [](const auto&) {};
    host.analyze = [](const auto& source) { return AnalyzeApkImportFile(source, ProfileCatalog{}); };
    host.timestamp = [] { return std::string("2026-12-30T00:00:00Z"); };
    host.save = [&](const std::filesystem::path& file) {
        suggested = file.filename().string();
        if (destination) std::filesystem::copy_file(file, *destination);
        std::promise<std::optional<std::filesystem::path>> answer;
        answer.set_value(destination);
        return answer.get_future();
    };
    frontend::GuiRpcService rpc(store, temporary.path / "ogplay.exe", std::move(host));
    const auto raw = [&](std::string_view method, const std::string& params) {
        JsonParseError error;
        auto document = JsonDocument::ParseStrict(rpc.Handle("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" +
                                                             std::string(method) + "\",\"params\":" + params + "}"),
                                                  error);
        REQUIRE(document);
        return std::move(*document);
    };
    const auto call = [&](std::string_view method, const std::string& params) {
        auto document = raw(method, params);
        REQUIRE_FALSE(document.Root().Member("error"));
        return document;
    };
    const auto settle = [&](std::string_view poll, JsonDocument first) {
        const std::string job(*first.Root().Member("result")->Member("job")->String());
        for (unsigned i = 0; i < 20000; ++i) {
            auto result = call(poll, "{\"job\":\"" + job + "\"}");
            const auto state = *result.Root().Member("result")->Member("state")->String();
            if (state != "analyzing" && state != "opening" && !state.ends_with("ing")) return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        throw std::runtime_error("job did not settle");
    };
    const auto state = [](const JsonDocument& document) {
        return std::string(*document.Root().Member("result")->Member("state")->String());
    };
    const auto path_param = [](const std::filesystem::path& path) {
        const auto text = path.generic_u8string();
        return "\"" + std::string(reinterpret_cast<const char*>(text.data()), text.size()) + "\"";
    };

    const auto ready = settle("library.job.poll", call("library.analyze", "{\"path\":" + path_param(pack) + "}"));
    const auto summary = ready.Root().Member("result")->Member("summary");
    REQUIRE(summary);
    CHECK(summary->Member("game_data")->Member("files")->UnsignedInteger() == 1);
    CHECK(summary->Member("saves_kept")->Bool() == false);
    CHECK(summary->Member("archive")->Member("extras")->Size() == 0);
    // Picked on its own it goes before what came along; a bad pick changes nothing.
    const auto pick = [&](const std::string& id, const std::filesystem::path& path) {
        call("library.game_data_pick", "{\"job\":\"" + id + "\",\"path\":" + path_param(path) + "}");
        for (;;) {
            auto result = raw("library.job.poll", "{\"job\":\"" + id + "\"}");
            if (result.Root().Member("error") ||
                result.Root().Member("result")->Member("state")->String() != "analyzing")
                return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto unknown = temporary.path / "unknown.zip";
    test::WriteZip(unknown, {{"stuff/readme.txt", "x"}});
    CHECK(pick("1", other).Root().Member("error")->Member("message_id")->String() == "host.error.gameDataPackage");
    CHECK(pick("1", unknown).Root().Member("error")->Member("message_id")->String() == "host.error.gameDataUnknown");
    const auto own = temporary.path / "own.zip";
    test::WriteZip(own, {{data + "files/a.sav", "picked"}, {data + "files/b.sav", "more"}});
    const auto taken = pick("1", own);
    const auto chosen = taken.Root().Member("result")->Member("summary");
    CHECK(chosen->Member("picked_game_data")->Member("files")->UnsignedInteger() == 2);
    CHECK(chosen->Member("game_data")->Member("files")->UnsignedInteger() == 1);
    const auto dropped = call("library.game_data_pick", R"({"job":"1"})");
    CHECK(dropped.Root().Member("result")->Member("summary")->Member("picked_game_data")->IsNull());
    const auto imported =
        settle("library.job.poll", call("library.import", R"({"job":"1","new_instance":true,"game_data":true})"));
    REQUIRE(state(imported) == "imported");
    const auto entry = store.LoadEntries().front();
    const auto save = LibraryStoragePath(entry.directory) / "data/files/a.sav";
    const auto content = [&] {
        std::ifstream input(save, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    CHECK(content() == "packed");

    const std::string id = "\"installation_id\":\"" + entry.key + "\"";
    const auto saved = settle("library.game_data.poll", call("library.game_data.export", "{" + id + "}"));
    CHECK(state(saved) == "saved");
    CHECK(suggested.starts_with("org.example.game-"));
    CHECK(suggested.ends_with(".zip"));
    destination.reset();
    CHECK(state(settle("library.game_data.poll", call("library.game_data.export", "{" + id + "}"))) == "cancelled");

    const auto open = [&](const std::filesystem::path& path) {
        return settle("library.game_data.poll",
                      call("library.game_data.open", "{" + id + ",\"path\":" + path_param(path) + "}"));
    };
    std::ofstream(save, std::ios::binary | std::ios::trunc) << "played";
    auto opened = open(temporary.path / "saved.zip");
    REQUIRE(state(opened) == "ready");
    const auto job = [&] {
        return "\"job\":\"" + std::string(*opened.Root().Member("result")->Member("job")->String()) + "\"";
    };
    // Never launched, so there was no device identity to export yet.
    CHECK(opened.Root().Member("result")->Member("candidates")->Element(0)->Member("identity")->Bool() == false);
    const auto listed = call("library.game_data.list", "{" + job() + R"(,"directory":"data"})");
    CHECK(listed.Root().Member("result")->Member("candidate")->Member("files")->UnsignedInteger() == 1);
    CHECK(raw("library.game_data.import", "{" + job() + R"(,"candidate":0})").Root().Member("error"));
    const auto done = settle("library.game_data.poll",
                             call("library.game_data.import", "{" + job() + R"(,"candidate":0,"confirmed":true})"));
    CHECK(state(done) == "imported");
    CHECK(done.Root().Member("result")->Member("undo")->Bool() == true);
    CHECK(content() == "packed");
    call("library.game_data.undo", "{" + id + R"(,"confirmed":true})");
    CHECK(content() == "played");

    opened = open(other);
    REQUIRE(state(opened) == "ready");
    const auto refused = settle("library.game_data.poll",
                                call("library.game_data.import", "{" + job() + R"(,"candidate":0,"confirmed":true})"));
    CHECK(state(refused) == "failed");
    CHECK(refused.Root().Member("result")->Member("failure")->Member("id")->String() == "host.error.gameDataPackage");
    CHECK(content() == "played");

    // A plain APK takes the game data picked beside it.
    const auto plain = temporary.path / "game.apk";
    std::ofstream(plain, std::ios::binary)
        .write(reinterpret_cast<const char*>(apk.data()), static_cast<std::streamsize>(apk.size()));
    REQUIRE(state(settle("library.job.poll", call("library.analyze", "{\"path\":" + path_param(plain) + "}"))) ==
            "ready");
    REQUIRE(state(pick("2", own)) == "ready");
    const auto second =
        settle("library.job.poll", call("library.import", R"({"job":"2","new_instance":true,"game_data":true})"));
    REQUIRE(state(second) == "imported");
    const auto id2 = std::string(*second.Root().Member("result")->Member("installation_id")->String());
    std::ifstream input(LibraryStoragePath(store.EntriesRoot() / id2) / "data/files/a.sav", std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(input), {}) == "picked");
    input.close();
    // Only the lock files stay behind.
    for (const auto& left : std::filesystem::directory_iterator(store.Root() / "import-staging"))
        CHECK(left.path().extension() == ".lock");
}
