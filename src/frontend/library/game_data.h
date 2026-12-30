#pragma once

#include <filesystem>
#include <string_view>

namespace ogplay::app {

inline constexpr std::string_view kGameDataManifest = "ogplay-data.toml";

// Finishes or rolls back an import or undo that was interrupted. The caller holds the instance's running lock, and
// calls this before anything opens its storage (which would recreate a missing data directory).
void RecoverGameData(const std::filesystem::path& entry_directory);
// Drops the data kept for undo.
void DiscardGameDataBackup(const std::filesystem::path& entry_directory);

}  // namespace ogplay::app
