#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/app/library.h"
#include "ogplay/app/play_history.h"

namespace {
using namespace ogplay::app;

struct Fixture final {
    Fixture() {
        static std::atomic<std::uint64_t> sequence{};
        root = std::filesystem::temp_directory_path() /
               ("ogplay-play-history-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "-" + std::to_string(sequence.fetch_add(1)));
        directory = root / "play";
    }

    ~Fixture() {
        std::error_code error;
        static_cast<void>(std::filesystem::remove_all(root, error));
    }

    [[nodiscard]] PlayRecorder Recorder() {
        return PlayRecorder(
            directory, "0.7.0", [this](const std::string& message) { warnings.push_back(message); },
            [this] { return PlayWallTime{wall, 480}; });
    }

    // Loop turns ten seconds apart, on both clocks.
    void Play(PlayRecorder& recorder, const int turns, const bool playing = true) {
        for (int turn = 0; turn < turns; ++turn) {
            Advance(10);
            recorder.Tick(steady, true, playing);
        }
    }

    void Advance(const std::int64_t seconds) {
        steady += static_cast<std::uint64_t>(seconds) * 1'000'000'000U;
        wall += seconds;
    }

    void Write(const char* name, const std::string_view text) const {
        std::filesystem::create_directories(directory);
        std::ofstream(directory / name, std::ios::binary) << text;
    }

    [[nodiscard]] std::string Read(const char* name) const {
        std::ifstream input(directory / name, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    [[nodiscard]] bool Has(const char* name) const { return std::filesystem::exists(directory / name); }

    std::filesystem::path root, directory;
    std::vector<std::string> warnings;
    std::uint64_t steady{5'000'000'000};
    std::int64_t wall{1'798'599'089};
};

// Written by the first build that recorded play. Never edit: every later build must read these lines as they are.
constexpr std::string_view kFrozenLog =
    "{\"start\":1798599089,\"tz\":480,\"end\":1798600919,\"secs\":1800,\"exit\":\"closed\",\"ver\":\"0.7.0\"}\n"
    "{\"start\":1798700000,\"tz\":-210,\"end\":1798700061,\"secs\":60,\"exit\":\"interrupted\",\"ver\":\"0.7.0\"}\n";
}  // namespace

TEST_CASE("Play history keeps reading its frozen line format and skips what it cannot") {
    Fixture f;
    CHECK(LoadPlayTotals(f.directory) == PlayTotals{});
    f.Write("sessions.jsonl", kFrozenLog);
    const PlayTotals frozen{2, 1860, 1'798'599'089, 1'798'700'061};
    CHECK(LoadPlayTotals(f.directory) == frozen);
    const PlaySession first{1'798'599'089, 1800, 480, 1'798'600'919, "closed", "0.7.0"};
    const auto line = std::string(kFrozenLog.substr(0, kFrozenLog.find('\n')));
    CHECK(ParsePlaySession(line) == first);
    CHECK(FormatPlaySession(first) == line);

    // Only start and secs are required; later members and values are left alone.
    const auto later = ParsePlaySession(R"({"start":5,"secs":7,"exit":"teleported","mood":{"x":[1]}})");
    REQUIRE(later.has_value());
    CHECK(later->exit == "teleported");
    CHECK_FALSE(later->end.has_value());
    for (const auto* bad :
         {"", "{", "[]", R"({"start":5})", R"({"secs":5})", R"({"start":5,"secs":-1})", R"({"start":"5","secs":1})"})
        CHECK_FALSE(ParsePlaySession(bad).has_value());
    f.Write("sessions.jsonl",
            std::string(kFrozenLog) + "garbage\n\n{\"start\":1798800000,\"secs\":10}\n{\"start\":17988");
    CHECK(LoadPlayTotals(f.directory) == PlayTotals{3, 1870, 1'798'599'089, 1'798'800'000});
}

TEST_CASE("Play recorder measures played time only and writes one line per run") {
    Fixture f;
    auto recorder = f.Recorder();
    f.Advance(40);
    recorder.Tick(f.steady, false, true);
    // Nothing presented yet: loading is no play and leaves no trace.
    CHECK_FALSE(std::filesystem::exists(f.directory));
    f.Advance(1);
    recorder.Tick(f.steady, true, true);
    const auto start = f.wall;
    CHECK(LoadPlayTotals(f.directory).runs == 1);
    f.Play(recorder, 6);
    CHECK(LoadPlayTotals(f.directory).seconds == 60);
    f.Play(recorder, 2);
    CHECK(LoadPlayTotals(f.directory).seconds == 60);  // The next checkpoint is due after a minute...
    f.Play(recorder, 1, false);
    CHECK(LoadPlayTotals(f.directory).seconds == 90);  // ...or when the game is paused.
    f.Play(recorder, 30, false);
    f.Play(recorder, 1);  // The turn that resumes still ends a paused interval.
    f.Advance(3600);      // Asleep: a gap counts for at most 30 s.
    recorder.Tick(f.steady, true, true);
    f.Advance(5);
    recorder.Finish(f.steady, "closed");
    recorder.Finish(f.steady, "fault");
    recorder.Tick(f.steady, true, true);

    const auto line = f.Read("sessions.jsonl");
    REQUIRE(line.ends_with('\n'));
    CHECK(ParsePlaySession(line) == PlaySession{start, 125, 480, f.wall, "closed", "0.7.0"});
    CHECK_FALSE(f.Has("current.json"));
    CHECK(LoadPlayTotals(f.directory) == PlayTotals{1, 125, start, f.wall});
    CHECK(f.warnings.empty());

    auto unrecorded = PlayRecorder(std::nullopt, "0.7.0", {});
    unrecorded.Tick(1, true, true);
    unrecorded.Finish(2, "closed");
}

TEST_CASE("Play history survives killed runs, half-written lines and a lost summary") {
    Fixture f;
    f.Write("sessions.jsonl", std::string(kFrozenLog) + "{\"start\":17988");  // Power lost mid-line.
    const auto killed_at = f.wall += 1'000'000;
    {
        auto killed = f.Recorder();
        killed.Tick(f.steady, true, true);
        f.Play(killed, 7);
    }
    // Before anything runs again the killed run already counts, up to its last checkpoint.
    CHECK(LoadPlayTotals(f.directory) == PlayTotals{3, 1920, 1'798'599'089, killed_at + 60});
    const auto leftover = f.Read("current.json");
    auto next = f.Recorder();
    f.Advance(100);
    next.Tick(f.steady, true, true);
    f.Advance(20);
    next.Finish(f.steady, "exited");
    const PlayTotals all{4, 1940, 1'798'599'089, f.wall};
    CHECK(LoadPlayTotals(f.directory) == all);
    CHECK(f.Read("sessions.jsonl").starts_with(std::string(kFrozenLog) + "{\"start\":17988\n" + leftover + "\n"));

    // Killed between appending the line and dropping current.json: one run, not two.
    const auto log = f.Read("sessions.jsonl");
    const auto last = log.substr(log.rfind('\n', log.size() - 2) + 1);
    f.Write("current.json", last);
    CHECK(LoadPlayTotals(f.directory) == all);

    // The summary is only a cache: used while it fits the log, recomputed otherwise.
    const auto summary = f.Read("summary.json");
    for (const std::string_view broken : {"", "{\"schema\":99}", "not json"}) {
        f.Write("summary.json", broken);
        CHECK(LoadPlayTotals(f.directory) == all);
    }
    f.Write("summary.json", summary);
    f.Write("sessions.jsonl", kFrozenLog);
    std::filesystem::remove(f.directory / "current.json");
    CHECK(LoadPlayTotals(f.directory) == PlayTotals{2, 1860, 1'798'599'089, 1'798'700'061});
    CHECK(f.warnings.empty());
}

TEST_CASE("A play history that cannot be written only warns") {
    Fixture f;
    std::filesystem::create_directories(f.root);
    std::ofstream(f.directory) << "a file where the directory belongs";
    auto recorder = f.Recorder();
    recorder.Tick(f.steady, true, true);
    f.Play(recorder, 6);
    recorder.Finish(f.steady, "closed");
    CHECK(f.warnings.size() == 3);
}
