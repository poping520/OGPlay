#include "ogplay/app/diagnostic_report.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iterator>
#include <optional>
#include <vector>

#include "ogplay/app/apk_inspect.h"
#include "ogplay/app/library.h"
#include "ogplay/app/run_report.h"
#include "ogplay/base/sha256.h"
#include "ogplay/base/text.h"
#include "ogplay/base/version.h"
#include "ogplay/hal/fs.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/host_system.h"

namespace ogplay::app {
namespace {

constexpr std::size_t kLineLimit = 400;
constexpr std::size_t kHeadLines = 40, kFaultLinesBefore = 30, kFaultLinesAfter = 80, kTailLines = 150;
// A log can grow without bound; its start and end are what the excerpt needs.
constexpr std::uintmax_t kLogHeadBytes = 256U * 1024U, kLogTailBytes = 4U * 1024U * 1024U;
constexpr std::uint32_t kMaximumKeptRuns = 100;

// Cut to the limit at a character boundary; bytes that are no UTF-8 become '?'.
std::string CleanText(std::string_view text, const std::size_t limit) {
    const bool cut = text.size() > limit;
    if (cut) {
        auto end = limit;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
            --end;
        text = text.substr(0, end);
    }
    std::string result(text);
    if (!base::IsValidUtf8(result))
        for (auto& character : result)
            if (static_cast<unsigned char>(character) >= 0x80U) character = '?';
    if (cut) result += "…";
    return result;
}

// Inline code: game and host text can neither mention a GitHub user nor break the list.
std::string Code(std::string_view text) {
    auto clean = CleanText(text, kLineLimit);
    for (auto& character : clean)
        if (character == '`')
            character = '\'';
        else if (static_cast<unsigned char>(character) < 0x20U)
            character = ' ';
    return clean.empty() ? "unavailable" : "`" + clean + "`";
}

// A fence longer than any run of backticks inside.
std::string Fenced(const std::string_view text) {
    std::size_t longest = 0, run = 0;
    for (const char character : text)
        longest = std::max(longest, run = character == '`' ? run + 1 : 0);
    const std::string fence(std::max<std::size_t>(3, longest + 1), '`');
    return fence + "text\n" + std::string(text) + (text.ends_with('\n') ? "" : "\n") + fence + "\n";
}

std::string ReadRunLog(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    input.seekg(0, std::ios::end);
    const auto end = input.tellg();
    if (end <= 0) return {};
    const auto size = static_cast<std::uintmax_t>(static_cast<std::streamoff>(end));
    const auto read = [&](const std::uintmax_t offset, const std::uintmax_t count) {
        std::string text(static_cast<std::size_t>(count), '\0');
        input.seekg(static_cast<std::streamoff>(offset));
        input.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, input.gcount())));
        return text;
    };
    if (size <= kLogHeadBytes + kLogTailBytes) return read(0, size);
    return read(0, kLogHeadBytes) + "\n... " + std::to_string(size - kLogHeadBytes - kLogTailBytes) +
           " bytes omitted ...\n" + read(size - kLogTailBytes, kLogTailBytes);
}

// The renderer ANGLE named in the run; the last field of its record.
std::string LogRenderer(const std::string_view log) {
    constexpr std::string_view kField = " renderer=";
    const auto record = log.find(" runtime.gpu.device ");
    if (record == std::string_view::npos) return "not recorded in the last run";
    const auto line = log.substr(record, log.find('\n', record) - record);
    const auto field = line.find(kField);
    return field == std::string_view::npos ? "not recorded in the last run" : Code(line.substr(field + kField.size()));
}

std::string ValueText(const SettingValue& value) {
    if (const auto* flag = std::get_if<bool>(&value)) return *flag ? "true" : "false";
    if (const auto* number = std::get_if<std::uint32_t>(&value)) return std::to_string(*number);
    return std::get<std::string>(value);
}

// Every effective value of the game that is not the default; the data pack has a line of its own.
std::string ChangedSettings(const LibraryStore& store, const LibraryEntry& entry) {
    const auto saved = LoadGameSettings(entry.directory);
    const auto global = LoadLibraryConfig(store.Root());
    std::string result;
    for (const auto& field : GameSettingDefinitions()) {
        if (!field.reserved.empty() || field.key == "external_dir" || field.key == "external_guest_dir") continue;
        const auto value = EffectiveGameSetting(saved, global, entry, field.key);
        if (value == field.initial || field.key == "google_play_account") continue;
        result += (result.empty() ? "" : ", ") + Code(field.key + "=" + ValueText(value));
    }
    return result.empty() ? "none" : result;
}

std::string DataPack(const LibraryEntry& entry) {
    if (!entry.external_dir) return "none";
    std::error_code error;
    const bool present = std::filesystem::is_directory(*entry.external_dir, error) && !error;
    return std::string(entry.external_owned ? "copied" : "linked") + ", mounted at " + Code(entry.external_guest_dir) +
           (present ? "" : ", **folder missing**");
}

std::optional<std::chrono::sys_seconds> ParseUtc(const std::string_view text) {
    if (text.size() != 20 || text[10] != 'T' || text[19] != 'Z') return std::nullopt;
    const auto number = [&](const std::size_t at, const std::size_t count) -> std::optional<unsigned> {
        unsigned value{};
        const auto* begin = text.data() + at;
        const auto parsed = std::from_chars(begin, begin + count, value);
        return parsed.ec == std::errc{} && parsed.ptr == begin + count ? std::optional(value) : std::nullopt;
    };
    const auto year = number(0, 4), month = number(5, 2), day = number(8, 2), hour = number(11, 2),
               minute = number(14, 2), second = number(17, 2);
    if (!year || !month || !day || !hour || !minute || !second) return std::nullopt;
    const std::chrono::year_month_day date{std::chrono::year(static_cast<int>(*year)), std::chrono::month(*month),
                                           std::chrono::day(*day)};
    if (!date.ok()) return std::nullopt;
    return std::chrono::sys_days(date) + std::chrono::hours(*hour) + std::chrono::minutes(*minute) +
           std::chrono::seconds(*second);
}

std::string RunLine(const LastRunReport& run, const bool running) {
    auto line = "**" + std::string(LastRunOutcome(run, running)) + "**, started " + Code(run.started_at);
    if (run.ended_at) {
        const auto start = ParseUtc(run.started_at), end = ParseUtc(*run.ended_at);
        if (start && end) line += ", ran " + std::to_string((*end - *start).count()) + " s";
        line += ", " + std::to_string(run.presented) + " frames presented";
    }
    if (run.exit_code) line += ", exit code " + std::to_string(*run.exit_code);
    return line;
}

std::string EarlierRuns(const std::filesystem::path& directory) {
    std::string result;
    for (std::uint32_t index = 1; index < kMaximumKeptRuns; ++index) {
        const auto run = LoadLastRunReport(directory / ("last-run." + std::to_string(index) + ".json"));
        if (!run) break;
        result += (result.empty() ? "" : ", ") + std::string(LastRunOutcome(*run, false));
    }
    return result;
}

}  // namespace

std::string ExcerptRunLog(const std::string_view log, const std::size_t max_bytes) {
    std::vector<std::string_view> lines;
    for (std::size_t begin = 0; begin < log.size();) {
        const auto end = std::min(log.find('\n', begin), log.size());
        auto line = log.substr(begin, end - begin);
        if (line.ends_with('\r')) line.remove_suffix(1);
        lines.push_back(line);
        begin = end + 1;
    }
    // Room for the markers between the three parts.
    constexpr std::size_t kMarkers = 160;
    if (max_bytes <= kMarkers) return {};
    std::vector<bool> kept(lines.size());
    std::size_t used = kMarkers;
    // False once the budget is spent. "…" and the newline are counted for every line.
    const auto keep = [&](const std::size_t index) -> bool {
        if (kept[index]) return true;
        const auto cost = std::min(lines[index].size(), kLineLimit) + 4;
        if (used + cost > max_bytes) return false;
        used += cost;
        kept[index] = true;
        return true;
    };
    const auto find = [&](const std::string_view category) {
        return static_cast<std::size_t>(
            std::find_if(lines.begin(), lines.end(),
                         [&](const auto line) { return line.find(category) != std::string_view::npos; }) -
            lines.begin());
    };
    auto fault = find(" frontend.run_apk.fault ");
    if (fault == lines.size()) fault = find(" frontend.run_apk.teardown ");
    if (fault != lines.size()) {
        for (auto i = fault; i < std::min(lines.size(), fault + kFaultLinesAfter) && keep(i); ++i) {
        }
        for (auto i = fault; i > 0 && fault - i < kFaultLinesBefore && keep(i - 1); --i) {
        }
    }
    for (std::size_t i = 0; i < std::min(lines.size(), kHeadLines) && keep(i); ++i) {
    }
    for (auto i = lines.size(); i > 0 && lines.size() - i < kTailLines && keep(i - 1); --i) {
    }

    std::string result;
    std::size_t omitted = 0;
    const auto mark = [&] {
        if (omitted) result += "... " + std::to_string(omitted) + " lines omitted ...\n";
        omitted = 0;
    };
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!kept[i]) {
            ++omitted;
            continue;
        }
        mark();
        result += CleanText(lines[i], kLineLimit) + '\n';
    }
    mark();
    return result;
}

std::string RedactUserPaths(const std::string_view text, const std::string_view home) {
    std::string source(text);
    const auto alphanumeric = [](const char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    // "/", "/data" and other roots without a user below them stay as they are.
    if (std::count_if(home.begin(), home.end(), [](const char c) { return c == '/' || c == '\\'; }) >= 2)
        for (const char separator : {'/', '\\'}) {
            std::string spelling(home);
            for (auto& character : spelling)
                if (character == '/' || character == '\\') character = separator;
            for (auto at = source.find(spelling); at != std::string::npos; at = source.find(spelling, at + 1)) {
                const auto next = at + spelling.size();
                // A longer name that begins like this one.
                if (next < source.size() && (alphanumeric(source[next]) || source[next] == '-' || source[next] == '_'))
                    continue;
                source.replace(at, spelling.size(), "~");
            }
        }
    constexpr std::array<std::string_view, 3> kRoots{"/Users/", "\\Users\\", "/home/"};
    std::string result;
    result.reserve(source.size());
    for (std::size_t at = 0; at < source.size();) {
        const auto rest = std::string_view(source).substr(at);
        const auto root = std::find_if(kRoots.begin(), kRoots.end(),
                                       [&](const auto candidate) { return rest.starts_with(candidate); });
        // A home folder below something else (/data/home/x) belongs to the game.
        if (root == kRoots.end() || (*root == "/home/" && at > 0 && alphanumeric(source[at - 1]))) {
            result.push_back(source[at++]);
            continue;
        }
        // A name may hold blanks when a separator closes it; otherwise it ends at the first one.
        const auto name = rest.substr(root->size());
        auto length = std::min(name.find_first_of("/\\\"'\r\n<>|:*?"), name.size());
        if (length == name.size() || (name[length] != '/' && name[length] != '\\'))
            length = std::min(name.find_first_of(" \t,;)]\"'\r\n<>|:*?"), length);
        if (length == 0) {
            result.push_back(source[at++]);
            continue;
        }
        if (result.size() >= 2 && result.back() == ':' && alphanumeric(result[result.size() - 2]))
            result.resize(result.size() - 2);  // The drive: C:\Users\name.
        result += '~';
        at += root->size() + length;
    }
    return result;
}

std::string LibraryApkSha256(const std::filesystem::path& entry_directory) {
    const auto apk = hal::OpenHostReadFile(LibraryApkPath(entry_directory));
    const auto size = std::to_string(apk->Info().size);
    const auto cache = LibraryApkPath(entry_directory).parent_path() / "apk.sha256";
    {
        std::ifstream input(cache);
        std::string hash, hashed_size;
        if (input >> hash >> hashed_size && hash.size() == 64 && hashed_size == size &&
            hash.find_first_not_of("0123456789abcdef") == std::string::npos)
            return hash;
    }
    auto hash = base::Sha256(apk->Map().bytes);
    // Only a cache: a library that cannot be written still gets its report.
    std::ofstream(cache, std::ios::trunc) << hash << ' ' << size << '\n';
    return hash;
}

bool RotateRunLogs(const std::filesystem::path& run_directory, const std::uint32_t keep) noexcept {
    if (keep == 0) return true;
    try {
        bool moved = true;
        const auto file = [&](const std::uint32_t index, const std::string_view extension) {
            return run_directory /
                   ("last-run" + (index ? "." + std::to_string(index) : std::string{}) + std::string(extension));
        };
        for (const std::string_view extension : {".log", ".json"}) {
            // Everything past the limit goes, also what a larger limit kept before.
            for (auto index = kMaximumKeptRuns; index-- > 0;) {
                const auto source = file(index, extension);
                std::error_code error;
                if (!std::filesystem::exists(source, error)) continue;
                if (index + 1 < keep)
                    std::filesystem::rename(source, file(index + 1, extension), error);
                else
                    std::filesystem::remove(source, error);
                moved = moved && !error;
            }
        }
        return moved;
    } catch (...) {
        return false;
    }
}

DiagnosticReport BuildDiagnosticReport(const LibraryStore& store, const std::string_view installation_id) {
    auto entries = store.LoadEntries();
    const auto found =
        std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return entry.key == installation_id; });
    if (found == entries.end()) throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist");
    auto entry = *found;
    // One unreadable fact must not cost the others: a broken entry is what a report is for.
    const auto attempt = [](const auto& read) -> std::string {
        try {
            return read();
        } catch (const std::exception& error) {
            return "unavailable: " + Code(error.what());
        }
    };
    const auto settings = attempt([&] {
        entry = EffectiveGameEntry(entry, LoadGameSettings(entry.directory));
        return ChangedSettings(store, entry);
    });
    const auto run_directory = LibraryRunPath(entry.directory);
    const auto run = LoadLastRunReport(run_directory / "last-run.json");
    const auto log = ReadRunLog(run_directory / "last-run.log");
    const auto running = store.IsRunning(entry.key);
    const auto host = hal::DescribeHostSystem();
    const std::string version(base::Version());

    DiagnosticReport report;
    std::string text = "### OGPlay diagnostic report\n\n";
    const auto line = [&](const std::string_view name, const std::string& value) {
        text.append("- **").append(name).append("**: ").append(value).append("\n");
    };
    // The launcher may have been updated since the run.
    line("OGPlay", run && run->version && *run->version != version
                       ? Code(*run->version) + " (launcher now " + Code(version) + ")"
                       : Code(version));
    if (entry.metadata) {
        const auto& game = *entry.metadata;
        const auto shown = game.version_name.empty() ? std::to_string(game.version_code) : game.version_name;
        report.title = CleanText(game.display_name + " " + shown, 200);
        line("Game", Code(game.display_name) + " " + Code(shown) + " (versionCode " +
                         std::to_string(game.version_code) + "), " + Code(game.package));
    } else {
        report.title = entry.key;
        line("Game", Code(entry.key));
    }
    if (entry.damage_reason) line("Damaged entry", Code(*entry.damage_reason));
    line("APK", attempt([&] {
             const auto apk = LibraryApkPath(entry.directory);
             std::string abis;
             for (const auto& abi : ReadApkTargets(apk).abis)
                 abis += (abis.empty() ? "" : ", ") + abi;
             return "SHA-256 " + Code(LibraryApkSha256(entry.directory)) + ", " +
                    std::to_string(std::filesystem::file_size(apk)) + " bytes, ABI " +
                    Code(abis.empty() ? std::string("none") : abis);
         }));
    line("Data pack", DataPack(entry));
    line("Host", Code(host.os) + ", " + Code(host.device) + ", " + Code(host.cpu) + " " + host.architecture + ", " +
                     std::to_string(host.logical_cores) + " cores, " + std::to_string(host.memory_mib) + " MiB");
    line("Graphics", LogRenderer(log));
    line("Changed settings", settings);
    line("Last run", run ? RunLine(*run, running) : "none recorded");
    if (const auto earlier = EarlierRuns(run_directory); !earlier.empty()) line("Earlier runs", earlier);
    if (run)
        for (const auto* error : {&run->error, &run->exit_error})
            if (*error) text += "\n**Error**\n\n" + Fenced(CleanText(**error, 4096));

    if (!log.empty()) {
        const std::string open = "\n<details><summary>Run log excerpt</summary>\n\n", close = "\n</details>\n";
        // Two fences, as long as the longest line could make them.
        const auto overhead = text.size() + open.size() + close.size() + 2 * kLineLimit + 16;
        if (overhead < kDiagnosticReportMaximumBytes)
            text += open + Fenced(ExcerptRunLog(log, kDiagnosticReportMaximumBytes - overhead)) + close;
    }
    auto home = hal::HostEnvironmentValue("HOME");
    if (!home || home->empty()) home = hal::HostEnvironmentValue("USERPROFILE");
    report.title = RedactUserPaths(report.title, home.value_or(""));
    report.markdown = RedactUserPaths(text, home.value_or(""));
    return report;
}

}  // namespace ogplay::app
