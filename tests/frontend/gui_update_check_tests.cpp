#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "frontend/gui/rpc.h"
#include "frontend/gui/update_check.h"
#include "ogplay/app/json.h"
#include "ogplay/app/library.h"

namespace {
using namespace ogplay;

constexpr std::int64_t kHour = 60LL * 60 * 1000;
constexpr std::int64_t kStart = 1'800'000'000'000;

struct TempRoot {
    static inline std::atomic<unsigned> sequence{};
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("ogplay-update-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
         std::to_string(sequence++));
    TempRoot() { std::filesystem::create_directories(path); }
    ~TempRoot() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

struct FakeRelease {
    std::int64_t now = kStart;
    std::optional<std::string> latest = "0.2.0";
    bool fail{};
    unsigned fetches{};

    std::unique_ptr<frontend::UpdateChecker> Checker(const std::filesystem::path& state) {
        return std::make_unique<frontend::UpdateChecker>(
            state, "0.1.0",
            [this](const std::function<bool()>&) -> std::optional<std::string> {
                ++fetches;
                if (fail) throw std::runtime_error("offline");
                return latest;
            },
            [this] { return now; });
    }
};

app::JsonDocument Decode(const std::string& response) {
    app::JsonParseError error;
    auto result = app::JsonDocument::ParseStrict(response, error);
    REQUIRE(result.has_value());
    return std::move(*result);
}
}  // namespace

TEST_CASE("Update check compares dotted release versions") {
    CHECK(frontend::IsNewerVersion("0.1.1", "0.1.0"));
    CHECK(frontend::IsNewerVersion("v0.2", "0.1.9"));
    CHECK(frontend::IsNewerVersion("1.0.0-beta", "0.9.9"));
    CHECK(frontend::IsNewerVersion("0.10.0", "0.9.0"));
    CHECK_FALSE(frontend::IsNewerVersion("0.1.0", "0.1.0"));
    CHECK_FALSE(frontend::IsNewerVersion("v0.1", "0.1.0"));
    CHECK_FALSE(frontend::IsNewerVersion("0.1.0", "0.2.0"));
    // Test builds are offered the release they lead to, not the one before it.
    CHECK(frontend::IsNewerVersion("0.7.0", "0.7.0-dev.57+b5b82aa5f"));
    CHECK_FALSE(frontend::IsNewerVersion("0.6.0", "0.7.0-dev.57+b5b82aa5f.dirty"));
    CHECK_FALSE(frontend::IsNewerVersion("0.7.0-beta", "0.7.0-dev.57+b5b82aa5f"));
    CHECK_FALSE(frontend::IsNewerVersion("0.7.0-beta", "0.7.0"));
    CHECK_FALSE(frontend::IsNewerVersion("nightly", "0.1.0"));
    CHECK_FALSE(frontend::IsNewerVersion("0..1", "0.1.0"));
}

TEST_CASE("Automatic update checks run at most once a day; checks by hand always run and count") {
    TempRoot root;
    const auto state = root.path / "update-check.json";
    FakeRelease release;
    {
        auto checker = release.Checker(state);
        CHECK(checker->Status().checked_at == std::nullopt);
        CHECK(checker->Check());
        checker->Wait();
        auto status = checker->Status();
        CHECK(status.current == "0.1.0");
        CHECK(status.latest == "0.2.0");
        CHECK(status.checked_at == kStart);
        CHECK(status.available);
        CHECK_FALSE(status.checking);
        CHECK_FALSE(status.failed);

        // Inside the day the automatic check is held off; a check by hand runs and restarts the day.
        release.now = kStart + 1 * kHour;
        CHECK_FALSE(checker->Check());
        CHECK(release.fetches == 1);
        release.now = kStart + 2 * kHour;
        CHECK(checker->Check(true));
        checker->Wait();
        CHECK(release.fetches == 2);
        CHECK(checker->Status().checked_at == kStart + 2 * kHour);
    }
    {
        // A later launcher start still knows about the update without asking.
        release.now = kStart + 25 * kHour;
        auto checker = release.Checker(state);
        CHECK(checker->Status().latest == "0.2.0");
        CHECK(checker->Status().available);
        CHECK_FALSE(checker->Check());
        CHECK(release.fetches == 2);

        release.now = kStart + 26 * kHour;
        release.latest = "0.1.0";
        CHECK(checker->Check());
        checker->Wait();
        CHECK(checker->Status().latest == "0.1.0");
        CHECK_FALSE(checker->Status().available);
        CHECK(release.fetches == 3);
    }
    {
        // A clock set back before the last check does not hold the next one off.
        release.now = kStart;
        auto checker = release.Checker(state);
        CHECK(checker->Check());
        checker->Wait();
        CHECK(release.fetches == 4);
    }
}

TEST_CASE("Update check failures keep the stored result and allow another try") {
    TempRoot root;
    const auto state = root.path / "update-check.json";
    FakeRelease release;
    release.fail = true;
    auto checker = release.Checker(state);
    CHECK(checker->Check());
    checker->Wait();
    auto status = checker->Status();
    CHECK(status.failed);
    CHECK(status.checked_at == std::nullopt);
    CHECK_FALSE(std::filesystem::exists(state));

    release.fail = false;
    release.latest = std::nullopt;  // the project has no release yet
    CHECK(checker->Check());
    checker->Wait();
    status = checker->Status();
    CHECK_FALSE(status.failed);
    CHECK(status.latest == std::nullopt);
    CHECK(status.checked_at == kStart);
    CHECK_FALSE(status.available);

    std::ofstream(state, std::ios::trunc) << "{broken";
    auto reread = release.Checker(state);
    CHECK(reread->Status().checked_at == std::nullopt);
}

TEST_CASE("GUI update RPC reports the check and opens only the fixed release page") {
    TempRoot root;
    app::LibraryStore store(root.path);
    FakeRelease release;
    auto checker = release.Checker(root.path / "update-check.json");
    std::string opened_url;
    frontend::GuiRpcHost host;
    host.context = [](const auto&) { return frontend::LibraryViewContext{}; };
    host.launch = [](const auto&) {};
    host.open_directory = [](const auto&) {};
    host.update_status = [&] { return checker->Status(); };
    host.check_update = [&] { return checker->Check(true); };
    host.open_url = [&](std::string_view url) { opened_url = url; };
    frontend::GuiRpcService rpc(store, root.path / "ogplay.exe", std::move(host));

    auto status = Decode(rpc.Handle(R"({"jsonrpc":"2.0","id":1,"method":"update.status"})"));
    auto result = status.Root().Member("result");
    REQUIRE(result);
    CHECK(result->Member("current")->String() == "0.1.0");
    CHECK(result->Member("latest")->IsNull());
    CHECK(result->Member("checked_at")->IsNull());
    CHECK(result->Member("available")->Bool() == false);
    CHECK_FALSE(result->Member("started"));

    auto check = Decode(rpc.Handle(R"({"jsonrpc":"2.0","id":2,"method":"update.check"})"));
    CHECK(check.Root().Member("result")->Member("started")->Bool() == true);
    checker->Wait();
    status = Decode(rpc.Handle(R"({"jsonrpc":"2.0","id":3,"method":"update.status"})"));
    result = status.Root().Member("result");
    CHECK(result->Member("latest")->String() == "0.2.0");
    CHECK(result->Member("checked_at")->Integer() == kStart);
    CHECK(result->Member("available")->Bool() == true);
    // update.check is a check by hand: the daily limit of the automatic check does not hold it off.
    check = Decode(rpc.Handle(R"({"jsonrpc":"2.0","id":4,"method":"update.check"})"));
    CHECK(check.Root().Member("result")->Member("started")->Bool() == true);
    checker->Wait();
    CHECK(release.fetches == 2);

    auto opened = Decode(rpc.Handle(R"({"jsonrpc":"2.0","id":5,"method":"update.open_release"})"));
    CHECK(opened.Root().Member("result")->Member("opened")->Bool() == true);
    CHECK(opened_url == "https://github.com/poping520/OGPlay/releases/latest");
    opened_url.clear();
    auto refused = Decode(rpc.Handle(
        R"({"jsonrpc":"2.0","id":6,"method":"update.open_release","params":{"url":"https://example.com"}})"));
    CHECK(refused.Root().Member("error"));
    CHECK(opened_url.empty());
}
