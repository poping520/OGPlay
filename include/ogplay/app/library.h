#pragma once
#include "ogplay/app/export.h"
#include "ogplay/app/game_run.h"
#include "ogplay/app/host.h"
#include "ogplay/app/ui_message.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <map>
#include <memory>
#include <variant>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ogplay::app {

enum class LibraryErrorCode : std::uint8_t {
    invalid_argument,
    io_error,
    duplicate_package,
    corrupt_config,
    not_found,
    busy,
    running,
};

// what() is English diagnostic text (CLI, logs); errors the launcher shows also carry a UiMessage.
class OGPLAYCORE_API LibraryError final : public std::runtime_error, public UiMessageSource {
public:
    LibraryError(LibraryErrorCode code, std::string message, std::filesystem::path path = {});
    LibraryError(LibraryErrorCode code, std::string message, UiMessage ui, std::filesystem::path path = {});

    [[nodiscard]] LibraryErrorCode Code() const noexcept;
    [[nodiscard]] const std::filesystem::path& Path() const noexcept;
    [[nodiscard]] const UiMessage& Message() const noexcept override;

private:
    LibraryErrorCode code_;
    std::filesystem::path path_;
    UiMessage ui_;
};

using SettingValue = std::variant<bool, std::uint32_t, std::string>;

struct LibraryConfig final {
    std::optional<std::filesystem::path> profiles_dir;
    std::map<std::string, SettingValue, std::less<>> values;

    bool operator==(const LibraryConfig&) const = default;
};

[[nodiscard]] OGPLAYCORE_API LibraryConfig LoadLibraryConfig(const std::filesystem::path& library_root);
OGPLAYCORE_API void ValidateLibraryConfigDirectories(const LibraryConfig& config);
OGPLAYCORE_API void SaveLibraryConfig(const std::filesystem::path& library_root, const LibraryConfig& config);

struct LibraryMetadata final {
    std::string package;
    std::string display_name;
    std::uint32_t version_code{};
    std::string version_name;
    std::string imported_at;
    std::optional<std::string> profile_id;
    // Where a copied or moved data pack was placed in the instance's /sdcard storage.
    std::optional<std::string> data_dir;
    // Every translated label in the APK by BCP 47 tag ("en", "zh-TW", "zh-Hant-HK", "es-419"), including ones equal
    // to display_name, the default; stored as instance.toml localized_names.<tag>.
    std::map<std::string, std::string> localized_names;
    // instance.toml keys this version does not know, with their TOML values as written, kept on in-place rewrites.
    std::map<std::string, std::string> unknown_values;

    bool operator==(const LibraryMetadata&) const = default;
};

// The BCP 47 subset instance.toml stores: a 2-3 letter lower-case language, an optional title-case script and an
// optional region of two upper-case letters or three digits ("en", "fil", "zh-TW", "zh-Hant-HK", "es-419").
[[nodiscard]] OGPLAYCORE_API bool IsLibraryLocaleTag(std::string_view tag);
// The name for a launcher language such as "en-US": exact locale, then the bare language, then
// another region of it, then the APK's default label.
[[nodiscard]] OGPLAYCORE_API std::string LocalizedDisplayName(const LibraryMetadata& metadata,
                                                              std::string_view language);

struct LibraryEntry final {
    std::string key;
    std::filesystem::path directory;
    std::optional<LibraryMetadata> metadata;
    std::vector<std::byte> icon_png;
    std::optional<std::string> damage_reason;
    // Resolved data pack. LoadEntries reports a copied pack inside the entry's storage (owned, at
    // instance.toml data_dir); EffectiveGameEntry applies a linked folder from settings.toml.
    std::optional<std::filesystem::path> external_dir;
    std::string external_guest_dir{"/sdcard"};
    bool external_owned{};

    [[nodiscard]] bool Damaged() const noexcept { return damage_reason.has_value(); }
};

// One directory per instance, library/<id>/: instance.toml, settings.toml and input.toml; app/ (base.apk,
// icon.png); storage/ (the instance's Android data, see SandboxStore); run/ (last-run.*, .running.lock);
// play/ (how often and how long it was played, see play_history.h).
[[nodiscard]] OGPLAYCORE_API std::filesystem::path LibraryApkPath(const std::filesystem::path& entry_directory);
[[nodiscard]] OGPLAYCORE_API std::filesystem::path LibraryIconPath(const std::filesystem::path& entry_directory);
[[nodiscard]] OGPLAYCORE_API std::filesystem::path LibraryStoragePath(const std::filesystem::path& entry_directory);
[[nodiscard]] OGPLAYCORE_API std::filesystem::path LibraryRunPath(const std::filesystem::path& entry_directory);
[[nodiscard]] OGPLAYCORE_API std::filesystem::path LibraryPlayPath(const std::filesystem::path& entry_directory);
// The host directory holding guest_dir (/sdcard or below) in the entry's storage; existing host
// directories are matched ignoring ASCII case, like the guest does.
[[nodiscard]] OGPLAYCORE_API std::filesystem::path LibraryStorageDirectory(const std::filesystem::path& entry_directory,
                                                                           std::string_view guest_dir);

enum class ExternalDataMode : std::uint8_t { copy, link, move };

// external_dir is the selected data pack: copy places it in the instance's storage at external_guest_dir,
// link records its host path (and a non-default mount) in settings.toml, move renames it into storage (a
// directory the caller extracted on the library volume, e.g. from a game archive).
struct LibraryImport final {
    std::filesystem::path source_apk;
    LibraryMetadata metadata;
    std::vector<std::byte> icon_png;
    std::optional<std::filesystem::path> external_dir;
    ExternalDataMode external_mode{ExternalDataMode::copy};
    std::string external_guest_dir{"/sdcard"};
    // Written to the game's settings.toml; an overwritten instance that set its own preset keeps it.
    std::optional<std::string> device_preset{};
};

// Shared with a polling caller; cancellation is honored until publication.
struct ImportProgress final {
    std::atomic_uint64_t total_bytes{};
    std::atomic_uint64_t copied_bytes{};
    std::atomic_bool cancel_requested{};
};

class OGPLAYCORE_API LibraryStore final {
public:
    explicit LibraryStore(std::filesystem::path library_root);

    [[nodiscard]] const std::filesystem::path& Root() const noexcept;
    [[nodiscard]] std::filesystem::path EntriesRoot() const;
    [[nodiscard]] std::string NextInstallationId(std::string_view package) const;
    // Smallest id whose storage outlived its removed library entry.
    [[nodiscard]] std::optional<std::string> ReusableInstallationId(std::string_view package) const;
    [[nodiscard]] std::vector<LibraryEntry> LoadEntries() const;
    std::string Import(const LibraryImport& request, bool new_instance = false, ImportProgress* progress = nullptr);
    // Overwrites an instance of the same package in place, like an app update without version or signature
    // checks: the APK, metadata and icon are replaced; saves and per-game settings stay. Without external_dir the
    // data pack and its mount stay too; with one a copied pack is merged into storage (overwriting same names) or
    // a folder is linked. Refused while running.
    void Replace(std::string_view key, const LibraryImport& request, ImportProgress* progress = nullptr);
    [[nodiscard]] bool IsRunning(std::string_view key) const;
    // Storage (saves and copied data) stays by default and is adopted by the next import of the package.
    void Remove(std::string_view key, bool delete_saves = false);
    // Android's "clear data" (SandboxStore::Clear), keeping a copied data pack, the storage identity,
    // game files, settings and logs. Refused while the game runs and for a damaged entry.
    void ClearSaves(std::string_view key);
    // Re-extracts each entry's icon.png from its own APK copy with the current icon
    // rule; returns the ids whose icon changed. Unreadable entries keep their icon.
    std::vector<std::string> RefreshIcons();

private:
    std::filesystem::path root_;
};

}  // namespace ogplay::app

namespace ogplay::app {
// label/pending are English for CLI and logs; the launcher words every field from its key in the web UI catalogs
// (setting.<key>.label, .defaultLabel, .hint), with unit (setting.unit.<unit>) and reserved, the reason a saved-only
// field is not wired yet (setting.reserved.<reserved>), as codes.
struct SettingDefinition {
    std::string key, group, label;
    SettingValue initial;
    std::vector<std::string> choices{};
    std::uint32_t minimum{}, maximum{};
    std::string pending{};
    bool directory{};
    std::string unit{};
    std::string reserved{};
    // Launcher-only: no game can override it. Every other global field is the default of a per-game value, and
    // GameSettingDefinitions() lists it in the same group.
    bool global_only{};
};

[[nodiscard]] OGPLAYCORE_API const std::vector<SettingDefinition>& SettingDefinitions();
// The launcher's name for a device preset, from the label of its bundled data/devices file; the id when unreadable.
[[nodiscard]] OGPLAYCORE_API std::string DevicePresetLabel(std::string_view id);
[[nodiscard]] OGPLAYCORE_API const SettingDefinition& FindSetting(std::string_view key);
[[nodiscard]] OGPLAYCORE_API SettingValue Setting(const LibraryConfig& config, std::string_view key);
OGPLAYCORE_API void SetSetting(LibraryConfig& config, std::string_view key, SettingValue value);
OGPLAYCORE_API void ValidateLibraryConfigValues(const LibraryConfig& config);
OGPLAYCORE_API void ValidateSettingValue(const SettingDefinition& field, const SettingValue& value);

// Missing keys inherit the global value (or the field default).
struct GameSettings final {
    std::map<std::string, SettingValue, std::less<>> values;
    bool operator==(const GameSettings&) const = default;
};

[[nodiscard]] OGPLAYCORE_API const std::vector<SettingDefinition>& GameSettingDefinitions();
[[nodiscard]] OGPLAYCORE_API const SettingDefinition& FindGameSetting(std::string_view key);
OGPLAYCORE_API void ValidateGameSettings(const GameSettings& settings, bool directories = false);
[[nodiscard]] OGPLAYCORE_API GameSettings LoadGameSettings(const std::filesystem::path& entry_directory);
OGPLAYCORE_API GameSettings PatchGameSettings(const LibraryStore& store, std::string_view id,
                                              const GameSettings& changes, std::span<const std::string> unset);
OGPLAYCORE_API void SaveGameSettings(const std::filesystem::path& entry_directory, const GameSettings& settings);
[[nodiscard]] OGPLAYCORE_API SettingValue EffectiveGameSetting(const GameSettings& settings,
                                                               const LibraryConfig& global, const LibraryEntry& entry,
                                                               std::string_view key);
[[nodiscard]] OGPLAYCORE_API LibraryConfig EffectiveGameConfig(const GameSettings& settings,
                                                               const LibraryConfig& global);
[[nodiscard]] OGPLAYCORE_API LibraryEntry EffectiveGameEntry(const LibraryEntry& entry, const GameSettings& settings);
}  // namespace ogplay::app

namespace ogplay::app {
enum class LaunchMode { normal, preflight, diagnostic };

struct ResolvedLaunch final {
    GameRunOptions options;
    std::optional<std::uint16_t> mcp_port;
    bool dashboard_auto_open{};
};

[[nodiscard]] OGPLAYCORE_API ResolvedLaunch ResolveLaunch(const LibraryStore& store, std::string_view installation_id,
                                                          LaunchMode mode = LaunchMode::normal);
// Value overload supports previews with an explicit global configuration.
[[nodiscard]] OGPLAYCORE_API ResolvedLaunch ResolveLaunch(const LibraryStore& store, const LibraryEntry& entry,
                                                          const LibraryConfig& config,
                                                          LaunchMode mode = LaunchMode::normal);

class OGPLAYCORE_API RunningLease final {
public:
    RunningLease(const std::filesystem::path& root, std::string_view installation_id);
    ~RunningLease();
    RunningLease(RunningLease&&) noexcept;
    RunningLease& operator=(RunningLease&&) noexcept;
    RunningLease(const RunningLease&) = delete;
    RunningLease& operator=(const RunningLease&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace ogplay::app
