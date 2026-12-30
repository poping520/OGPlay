#pragma once

#include "ogplay/app/archive_import.h"
#include "ogplay/app/export.h"
#include "ogplay/app/library.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ogplay::app {

// Game data is an app's own /data/data/<package> directory, whole: which of its files are saves differs per game and
// is never guessed. Files a game keeps on /sdcard are not part of it.

struct GameDataItem final {
    std::string name;
    bool directory{};
    std::uint64_t files{}, bytes{};  // a directory's, with everything below it
};

// A directory of a source that stands for /data/data/<package>.
struct GameDataCandidate final {
    std::string archive;  // the source's own .tar.gz member that holds it (a Titanium Backup); empty: the source itself
    std::string root;     // the directory's path there; empty: the top
    std::string package;  // the package it was saved from; empty when the source does not say
    std::uint64_t files{}, bytes{};
    std::vector<GameDataItem> entries;  // what lies directly in it, directories first
    // Known only for OGPlay's own exports and copies of its storage directory.
    std::optional<std::string> android_id, serialno;
    std::optional<std::uint32_t> version_code;
    bool escaped_names{};  // names are spelled as storage host names
};

// A folder, ZIP, RAR, 7z or .tar.gz chosen as game data, and the directories in it that qualify: below
// data/data/<package> or data/user/<n>/<package>; a directory named like a package, or the source's top (through one
// wrapper), that holds shared_prefs, databases or app_*. A directory with only files/ is left to the user: a data
// pack's Android/data/<package> looks the same.
class OGPLAYCORE_API GameDataSource final {
public:
    // tree: the picked directory as opened by a host whose picks are handles; path is then not read.
    [[nodiscard]] static std::unique_ptr<GameDataSource>
    Open(const std::filesystem::path& path, std::string_view package, const std::filesystem::path& library_root,
         const ImportProgress* progress = nullptr, std::shared_ptr<ImportSource> tree = nullptr);
    // Game data of exactly this package packed along with a game; null when there is none.
    [[nodiscard]] static std::unique_ptr<GameDataSource> FindAttached(std::shared_ptr<ImportSource> source,
                                                                      std::string_view package,
                                                                      const std::filesystem::path& library_root);
    ~GameDataSource();
    GameDataSource(const GameDataSource&) = delete;
    GameDataSource& operator=(const GameDataSource&) = delete;

    // Best first: the app's own package, then the newest backup.
    [[nodiscard]] const std::vector<GameDataCandidate>& Candidates() const noexcept;
    // Links and special files the source holds; they are never imported.
    [[nodiscard]] std::size_t Skipped() const;
    // What lies directly in a directory of the source, for choosing the root by hand; nullopt when there is none.
    [[nodiscard]] std::optional<std::vector<GameDataItem>> List(std::string_view directory) const;
    // The directory chosen by hand; throws when it does not exist or is empty.
    [[nodiscard]] GameDataCandidate At(std::string_view directory) const;
    // Whether a file of the source belongs to a candidate or is a backup's own, so it is no part of a data pack.
    [[nodiscard]] bool Owns(std::string_view path) const;

private:
    friend class StagedGameData;
    struct Impl;
    explicit GameDataSource(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Removes the files the attached game data owns from a game archive's plan.
OGPLAYCORE_API void ExcludeGameData(ArchivePlan& plan, const std::vector<ImportFile>& files,
                                    const GameDataSource& game_data);

// A candidate extracted into the library's staging area and checked against the storage rules, ready to be swapped in.
// Data of another package is refused unless allowed.
class OGPLAYCORE_API StagedGameData final {
public:
    StagedGameData(const std::filesystem::path& library_root, std::string_view package, GameDataSource& source,
                   const GameDataCandidate& candidate, bool allow_other_package, ImportProgress* progress);
    ~StagedGameData();
    StagedGameData(StagedGameData&&) noexcept;
    StagedGameData& operator=(StagedGameData&&) noexcept;

private:
    friend OGPLAYCORE_API bool ImportGameData(LibraryStore&, std::string_view, StagedGameData, bool);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Replaces an instance's game data as a whole. The data it had is kept in library/<id>/data-backup until the next
// import, and an interruption puts it back before the next launch. restore_identity also takes over the ANDROID_ID and
// serial number the data was exported with. Refused while the game runs. Returns whether there is data to go back to.
OGPLAYCORE_API bool ImportGameData(LibraryStore& store, std::string_view key, StagedGameData data,
                                   bool restore_identity);
[[nodiscard]] OGPLAYCORE_API bool CanUndoGameDataImport(const std::filesystem::path& entry_directory);
// Puts back the data and device identity from before the last import; what was imported and played since is deleted.
OGPLAYCORE_API void UndoGameDataImport(LibraryStore& store, std::string_view key);

struct GameDataExport final {
    std::uint64_t files{}, bytes{};
};

// Writes an instance's game data to a new ZIP: data/data/<package>/... without cache, code_cache and lib, with storage
// host names (they are valid on every system), and ogplay-data.toml with the package, version and device identity.
// Refused while the game runs. No ZIP64: 4 GiB or 65535 entries and more are refused.
OGPLAYCORE_API GameDataExport ExportGameData(LibraryStore& store, std::string_view key,
                                             const std::filesystem::path& destination, std::string_view exported_at,
                                             ImportProgress* progress = nullptr);
// "<package>-<yyyymmdd>-<hhmmss>.zip" for a UTC timestamp.
[[nodiscard]] OGPLAYCORE_API std::string GameDataExportName(std::string_view package, std::string_view exported_at);

}  // namespace ogplay::app
