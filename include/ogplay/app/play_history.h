#pragma once
#include "ogplay/app/export.h"
#include "ogplay/app/json.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ogplay::app {

// How often and how long a library game was played, in library/<id>/play/:
//   sessions.jsonl  one line per run, append-only. The only file that cannot be rebuilt: its line format is frozen
//                   (see the library MODULE); lines are never rewritten and new facts only come as optional members.
//   current.json    the run in progress, as the line to append should its process die; replaced every minute.
//   summary.json    totals over the first log_bytes of sessions.jsonl, so listing a library never reads whole logs.
//                   A cache: missing, foreign or outdated ones are recomputed, and its format may change freely.
// Only the process that holds the entry's running lease writes; readers never do.

struct PlaySession final {
    std::int64_t start{};                  // First presented frame, Unix seconds; identifies the session in its log.
    std::int64_t seconds{};                // Time played by the monotonic clock, not end - start.
    std::optional<std::int32_t> timezone;  // Minutes east of UTC at the start, for the player's own calendar day.
    std::optional<std::int64_t> end;       // Last moment known to run, Unix seconds.
    std::string exit;                      // closed, exited, fault, crashed or interrupted; empty when unknown.
    std::string version;                   // The OGPlay build that measured it.

    bool operator==(const PlaySession&) const = default;
};

struct PlayTotals final {
    std::uint64_t runs{};
    std::uint64_t seconds{};
    std::int64_t first_played{};  // Unix seconds; both 0 without runs.
    std::int64_t last_played{};

    bool operator==(const PlayTotals&) const = default;
};

[[nodiscard]] OGPLAYCORE_API std::string FormatPlaySession(const PlaySession& session);
// None for a line without a valid start and seconds; unknown members are ignored.
[[nodiscard]] OGPLAYCORE_API std::optional<PlaySession> ParsePlaySession(std::string_view line);

// Everything recorded, including the run in progress or one whose process died. Unreadable files count as empty.
[[nodiscard]] OGPLAYCORE_API PlayTotals LoadPlayTotals(const std::filesystem::path& directory);
// The `play` value both the GUI and the CLI list; null without runs.
[[nodiscard]] OGPLAYCORE_API JsonWriter::Value PlayTotalsJson(JsonWriter& writer, const PlayTotals& totals);

struct PlayWallTime final {
    std::int64_t unix_seconds{};
    std::int32_t timezone{};
};

// The runs of one game or of several together, for the statistics page: whole logs are read, so only on request.
//   longest   seconds of the longest run
//   days      [day, seconds, runs] for each day with runs, oldest first; day counts from 1970-01-01 in the time zone of
//             the run's start (`timezone` when it has none), and a run past midnight belongs to the day it started
//   sessions  the newest runs first, at most `limit`; installation_id is the game's key
[[nodiscard]] OGPLAYCORE_API JsonWriter::Value
PlayHistoryJson(JsonWriter& writer, const std::vector<std::pair<std::string, std::filesystem::path>>& games,
                std::int32_t timezone, std::size_t limit = 1000);

[[nodiscard]] OGPLAYCORE_API PlayWallTime HostPlayWallTime();

// Measures and records one run. Nothing is written before the first presented frame, so a failed start is no run.
// A write failure is reported to warn and never reaches the game.
class OGPLAYCORE_API PlayRecorder final {
public:
    using Warn = std::function<void(const std::string&)>;

    // Without a directory nothing is recorded.
    PlayRecorder(std::optional<std::filesystem::path> directory, std::string version, Warn warn,
                 std::function<PlayWallTime()> wall_time = HostPlayWallTime);

    // Once per host loop turn. The time since the last call counts if the game was playing during it.
    void Tick(std::uint64_t steady_ns, bool presented, bool playing) noexcept;
    // Closes the session; later calls do nothing.
    void Finish(std::uint64_t steady_ns, std::string_view exit) noexcept;

private:
    void Advance(std::uint64_t steady_ns) noexcept;
    void Checkpoint();
    template <class Write>
    void Guarded(Write write) noexcept;

    std::optional<std::filesystem::path> directory_;
    Warn warn_;
    std::function<PlayWallTime()> wall_time_;
    PlaySession session_;
    std::uint64_t last_tick_ns_{};
    std::uint64_t played_ns_{};
    std::uint64_t checkpoint_ns_{};
    bool started_{};
    bool playing_{};
};

}  // namespace ogplay::app
