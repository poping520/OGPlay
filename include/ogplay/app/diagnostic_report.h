#pragma once
#include "ogplay/app/export.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace ogplay::app {

class LibraryStore;

// A GitHub issue body holds 65,536 characters; the rest is left to what the user writes around the report.
inline constexpr std::size_t kDiagnosticReportMaximumBytes = 50'000;

// What a user pastes into an issue about one installation. Field names are English for every UI language.
struct DiagnosticReport final {
    std::string title;     // Issue title: the game and its version.
    std::string markdown;  // Valid UTF-8, at most kDiagnosticReportMaximumBytes, user directories written as ~.
};

// Build, host, game, changed settings, last run and an excerpt of its log. Works for a game that never ran, runs
// right now or is damaged; what cannot be read is said to be unavailable. Never sends anything.
[[nodiscard]] OGPLAYCORE_API DiagnosticReport BuildDiagnosticReport(const LibraryStore& store,
                                                                    std::string_view installation_id);

// The start, the first fault with its surroundings and the end of a run log, in order, with omitted lines counted.
// The fault comes first when max_bytes cannot hold all three.
[[nodiscard]] OGPLAYCORE_API std::string ExcerptRunLog(std::string_view log, std::size_t max_bytes);

// Writes home and any /Users/<name>, /home/<name> or <drive>:\Users\<name> as ~.
[[nodiscard]] OGPLAYCORE_API std::string RedactUserPaths(std::string_view text, std::string_view home);

// SHA-256 of the entry's APK, computed once and kept beside it, where replacing the APK discards it.
[[nodiscard]] OGPLAYCORE_API std::string LibraryApkSha256(const std::filesystem::path& entry_directory);

// Called before a run writes its files: last-run.log and last-run.json become last-run.1.*, older ones move up, and
// at most `keep` runs stay, the coming one included; 0 leaves everything as it is. False when a file could not be moved; the launch goes on.
OGPLAYCORE_API bool RotateRunLogs(const std::filesystem::path& run_directory, std::uint32_t keep) noexcept;

}  // namespace ogplay::app
