#include "ogplay/app/play_history.h"

#include "ogplay/hal/clock.h"
#include "ogplay/hal/fs.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace ogplay::app {
namespace {

constexpr std::string_view kSessions = "sessions.jsonl", kCurrent = "current.json", kSummary = "summary.json";
constexpr std::uint64_t kSummarySchema = 1;
constexpr std::uint64_t kSecondNs = 1'000'000'000;
constexpr std::uint64_t kCheckpointNs = 60 * kSecondNs;
// A longer gap between two loop turns is the machine asleep, not play.
constexpr std::uint64_t kMaximumTickNs = 30 * kSecondNs;

// Totals over a prefix of the log, and what is needed to go on from there.
struct Summary final {
    PlayTotals totals;
    std::uint64_t log_bytes{};
    std::int64_t last_start{};
};

[[nodiscard]] std::string ReadFrom(const std::filesystem::path& path, const std::uint64_t offset = 0) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    input.seekg(static_cast<std::streamoff>(offset));
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::uint64_t FileSize(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return error ? 0 : static_cast<std::uint64_t>(size);
}

void ReplaceFile(const std::filesystem::path& path, const std::string_view text) {
    auto temporary = path;
    temporary += ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.close();
        if (!output) throw std::runtime_error("cannot write " + path.filename().string());
    }
    if (const auto error = hal::ReplaceHostFileAtomic(temporary, path))
        throw std::system_error(error, "cannot replace " + path.filename().string());
}

void Count(Summary& summary, const PlaySession& session) {
    auto& totals = summary.totals;
    if (totals.runs++ == 0) totals.first_played = session.start;
    totals.seconds += static_cast<std::uint64_t>(session.seconds);
    totals.last_played = session.end.value_or(session.start);
    summary.last_start = session.start;
}

[[nodiscard]] std::optional<Summary> ReadSummary(const std::filesystem::path& directory) {
    JsonParseError error;
    const auto document = JsonDocument::ParseStrict(ReadFrom(directory / kSummary), error);
    if (!document) return std::nullopt;
    const auto root = document->Root();
    const auto natural = [&](const std::string_view name) {
        const auto value = root.Member(name);
        return value ? value->UnsignedInteger() : std::nullopt;
    };
    const auto integer = [&](const std::string_view name) {
        const auto value = root.Member(name);
        return value ? value->Integer() : std::nullopt;
    };
    const auto runs = natural("runs"), seconds = natural("secs"), bytes = natural("log_bytes");
    const auto first = integer("first_played"), last = integer("last_played"), start = integer("last_start");
    if (natural("schema") != kSummarySchema || !runs || !seconds || !bytes || !first || !last || !start)
        return std::nullopt;
    return Summary{{*runs, *seconds, *first, *last}, *bytes, *start};
}

void WriteSummary(const std::filesystem::path& directory, const Summary& summary) {
    JsonWriter writer;
    const auto root = writer.Object();
    writer.AddUnsignedInteger(root, "schema", kSummarySchema);
    writer.AddUnsignedInteger(root, "log_bytes", summary.log_bytes);
    writer.AddUnsignedInteger(root, "runs", summary.totals.runs);
    writer.AddUnsignedInteger(root, "secs", summary.totals.seconds);
    writer.AddInteger(root, "first_played", summary.totals.first_played);
    writer.AddInteger(root, "last_played", summary.totals.last_played);
    writer.AddInteger(root, "last_start", summary.last_start);
    ReplaceFile(directory / kSummary, writer.Serialize(root));
}

// The whole log: the cached prefix plus what was appended since, or all of it when the cache does not fit the log.
[[nodiscard]] Summary Summarize(const std::filesystem::path& directory) {
    const auto log = directory / kSessions;
    const auto size = FileSize(log);
    auto summary = ReadSummary(directory).value_or(Summary{});
    if (summary.log_bytes > size) summary = {};
    if (summary.log_bytes == size) return summary;
    const auto text = ReadFrom(log, summary.log_bytes);
    for (std::size_t begin = 0; begin < text.size();) {
        const auto end = std::min(text.find('\n', begin), text.size());
        if (const auto session = ParsePlaySession(std::string_view(text).substr(begin, end - begin)))
            Count(summary, *session);
        begin = end + 1;
    }
    summary.log_bytes += text.size();
    return summary;
}

// The session in current.json unless the log already has it (the process died between the two steps of Append).
[[nodiscard]] std::optional<PlaySession> Unrecorded(const std::filesystem::path& directory, const Summary& summary) {
    auto session = ParsePlaySession(ReadFrom(directory / kCurrent));
    if (session && summary.totals.runs != 0 && session->start == summary.last_start) return std::nullopt;
    return session;
}

// Every recorded run in the order it was written, as LoadPlayTotals counts them.
[[nodiscard]] std::vector<PlaySession> LoadPlaySessions(const std::filesystem::path& directory) {
    std::vector<PlaySession> sessions;
    std::istringstream log(ReadFrom(directory / kSessions));
    for (std::string line; std::getline(log, line);)
        if (auto session = ParsePlaySession(line)) sessions.push_back(std::move(*session));
    if (auto session = ParsePlaySession(ReadFrom(directory / kCurrent));
        session && (sessions.empty() || session->start != sessions.back().start))
        sessions.push_back(std::move(*session));
    return sessions;
}

// Moves current.json into the log. Every step can be the last one: the log line counts once, whatever is left behind.
void AppendCurrent(const std::filesystem::path& directory) {
    const auto log = directory / kSessions;
    if (const auto session = Unrecorded(directory, Summarize(directory))) {
        auto line = FormatPlaySession(*session) + "\n";
        // A line cut short by a power loss is closed first, so it costs only itself.
        if (const auto size = FileSize(log); size != 0 && ReadFrom(log, size - 1) != "\n") line.insert(0, "\n");
        std::ofstream output(log, std::ios::binary | std::ios::app);
        output.write(line.data(), static_cast<std::streamsize>(line.size()));
        output.close();
        if (!output) throw std::runtime_error("cannot append to the play history");
    }
    std::error_code error;
    static_cast<void>(std::filesystem::remove(directory / kCurrent, error));
    WriteSummary(directory, Summarize(directory));
}

}  // namespace

std::string FormatPlaySession(const PlaySession& session) {
    JsonWriter writer;
    const auto root = writer.Object();
    writer.AddInteger(root, "start", session.start);
    if (session.timezone) writer.AddInteger(root, "tz", *session.timezone);
    if (session.end) writer.AddInteger(root, "end", *session.end);
    writer.AddInteger(root, "secs", session.seconds);
    if (!session.exit.empty()) writer.AddString(root, "exit", session.exit);
    if (!session.version.empty()) writer.AddString(root, "ver", session.version);
    return writer.Serialize(root);
}

std::optional<PlaySession> ParsePlaySession(const std::string_view line) {
    JsonParseError error;
    const auto document = JsonDocument::ParseStrict(line, error);
    if (!document) return std::nullopt;
    const auto root = document->Root();
    const auto integer = [&](const std::string_view name) {
        const auto value = root.Member(name);
        return value ? value->Integer() : std::nullopt;
    };
    const auto text = [&](const std::string_view name) {
        const auto value = root.Member(name);
        return std::string(value ? value->String().value_or("") : "");
    };
    const auto start = integer("start"), seconds = integer("secs");
    if (!start || !seconds || *seconds < 0) return std::nullopt;
    PlaySession session{.start = *start,
                        .seconds = *seconds,
                        .timezone = {},
                        .end = integer("end"),
                        .exit = text("exit"),
                        .version = text("ver")};
    if (const auto zone = integer("tz"); zone && *zone > -24 * 60 && *zone < 24 * 60)
        session.timezone = static_cast<std::int32_t>(*zone);
    return session;
}

PlayTotals LoadPlayTotals(const std::filesystem::path& directory) {
    auto summary = Summarize(directory);
    if (const auto session = Unrecorded(directory, summary)) Count(summary, *session);
    return summary.totals;
}

JsonWriter::Value PlayTotalsJson(JsonWriter& writer, const PlayTotals& totals) {
    if (totals.runs == 0) return writer.Null();
    const auto object = writer.Object();
    writer.AddUnsignedInteger(object, "runs", totals.runs);
    writer.AddUnsignedInteger(object, "seconds", totals.seconds);
    writer.AddInteger(object, "first_played", totals.first_played);
    writer.AddInteger(object, "last_played", totals.last_played);
    return object;
}

JsonWriter::Value PlayHistoryJson(JsonWriter& writer,
                                  const std::vector<std::pair<std::string, std::filesystem::path>>& games,
                                  const std::int32_t timezone, const std::size_t limit) {
    struct Day final {
        std::int64_t seconds{};
        std::uint64_t runs{};
    };

    std::map<std::int64_t, Day> days;
    std::vector<std::pair<PlaySession, const std::string*>> newest;
    std::int64_t longest{};
    for (const auto& [key, directory] : games) {
        for (auto& session : LoadPlaySessions(directory)) {
            const auto local = std::chrono::sys_seconds{std::chrono::seconds(session.start)} +
                               std::chrono::minutes(session.timezone.value_or(timezone));
            auto& day = days[std::chrono::floor<std::chrono::days>(local).time_since_epoch().count()];
            day.seconds += session.seconds;
            ++day.runs;
            longest = std::max(longest, session.seconds);
            newest.emplace_back(std::move(session), &key);
        }
    }
    const auto shown = std::min(limit, newest.size());
    std::partial_sort(newest.begin(), newest.begin() + static_cast<std::ptrdiff_t>(shown), newest.end(),
                      [](const auto& left, const auto& right) { return left.first.start > right.first.start; });

    const auto result = writer.Object();
    writer.AddInteger(result, "longest", longest);
    const auto day_values = writer.Array();
    for (const auto& [day, sum] : days) {
        const auto value = writer.Array();
        writer.Append(value, writer.Integer(day));
        writer.Append(value, writer.Integer(sum.seconds));
        writer.Append(value, writer.UnsignedInteger(sum.runs));
        writer.Append(day_values, value);
    }
    writer.Add(result, "days", day_values);
    const auto sessions = writer.Array();
    for (std::size_t index = 0; index < shown; ++index) {
        const auto& [session, key] = newest[index];
        const auto value = writer.Object();
        writer.AddString(value, "installation_id", *key);
        writer.AddInteger(value, "start", session.start);
        writer.AddInteger(value, "end", session.end.value_or(session.start + session.seconds));
        writer.AddInteger(value, "timezone", session.timezone.value_or(timezone));
        writer.AddInteger(value, "seconds", session.seconds);
        writer.AddString(value, "exit", session.exit);
        writer.Append(sessions, value);
    }
    writer.Add(result, "sessions", sessions);
    return result;
}

PlayWallTime HostPlayWallTime() {
    const auto seconds = hal::Clock::HostUnixTimeMillis() / 1000;
    const auto now = static_cast<std::time_t>(seconds);
    std::tm local{}, utc{};
#ifdef _WIN32
    localtime_s(&local, &now);
    gmtime_s(&utc, &now);
#else
    localtime_r(&now, &local);
    gmtime_r(&now, &utc);
#endif
    // Both are the same instant, so their dates are at most a day apart.
    const auto days =
        local.tm_year != utc.tm_year ? (local.tm_year > utc.tm_year ? 1 : -1) : local.tm_yday - utc.tm_yday;
    return {seconds, (days * 24 + local.tm_hour - utc.tm_hour) * 60 + local.tm_min - utc.tm_min};
}

PlayRecorder::PlayRecorder(std::optional<std::filesystem::path> directory, std::string version, Warn warn,
                           std::function<PlayWallTime()> wall_time)
    : directory_(std::move(directory)), warn_(std::move(warn)), wall_time_(std::move(wall_time)) {
    session_.version = std::move(version);
}

template <class Write>
void PlayRecorder::Guarded(Write write) noexcept {
    try {
        try {
            write();
        } catch (const std::exception& error) {
            if (warn_) warn_(error.what());
        }
    } catch (...) { /* play statistics never change how the game runs */
    }
}

void PlayRecorder::Advance(const std::uint64_t steady_ns) noexcept {
    if (playing_ && steady_ns > last_tick_ns_) played_ns_ += std::min(steady_ns - last_tick_ns_, kMaximumTickNs);
    last_tick_ns_ = steady_ns;
}

void PlayRecorder::Checkpoint() {
    session_.seconds = static_cast<std::int64_t>((played_ns_ + kSecondNs / 2) / kSecondNs);
    session_.end = wall_time_().unix_seconds;
    ReplaceFile(*directory_ / kCurrent, FormatPlaySession(session_));
}

void PlayRecorder::Tick(const std::uint64_t steady_ns, const bool presented, const bool playing) noexcept {
    if (!directory_) return;
    if (!started_) {
        if (!presented) return;
        started_ = true;
        last_tick_ns_ = checkpoint_ns_ = steady_ns;
        playing_ = playing;
        Guarded([&] {
            const auto now = wall_time_();
            session_.start = now.unix_seconds;
            session_.timezone = now.timezone;
            session_.exit = "interrupted";
            std::filesystem::create_directories(*directory_);
            // Left by a run whose process died.
            if (std::filesystem::exists(*directory_ / kCurrent)) AppendCurrent(*directory_);
            Checkpoint();
        });
        return;
    }
    Advance(steady_ns);
    // A paused game may be killed without notice: phones do that to apps in the background.
    const bool paused = playing_ && !playing;
    playing_ = playing;
    if (!paused && (!playing || steady_ns - checkpoint_ns_ < kCheckpointNs)) return;
    checkpoint_ns_ = steady_ns;
    Guarded([&] { Checkpoint(); });
}

void PlayRecorder::Finish(const std::uint64_t steady_ns, const std::string_view exit) noexcept {
    if (!directory_ || !started_) return;
    Advance(steady_ns);
    Guarded([&] {
        session_.exit = exit;
        Checkpoint();
        AppendCurrent(*directory_);
    });
    directory_.reset();
}

}  // namespace ogplay::app
