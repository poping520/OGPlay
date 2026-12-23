#include "ogplay/app/apk_inspect.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "ogplay/hal/fs.h"
#include "ogplay/loader/apk.h"
#include "ogplay/loader/apk_manifest.h"
#include "ogplay/loader/apk_native.h"
#include "ogplay/session/device_preset.h"
#include "locks.h"
#include "profiles_private.h"

namespace ogplay::app {
namespace {

[[nodiscard]] hal::HostReadMapping MapApk(const std::filesystem::path& path) {
    try {
        const auto file = hal::OpenHostReadFile(path);
        if (!IsValidApkImportSize(file->Info().size)) {
            throw LibraryError(LibraryErrorCode::invalid_argument, "APK must be non-empty and smaller than 2 GiB",
                               UiMessage{"host.error.apkSize"}, path);
        }
        return file->Map();
    } catch (const std::system_error& error) {
        const auto code = error.code() == std::errc::no_such_file_or_directory ? LibraryErrorCode::not_found
                                                                               : LibraryErrorCode::io_error;
        throw LibraryError(code, "cannot open or map the selected APK", UiMessage{"host.error.openFile"}, path);
    }
}

// ABI directories under lib/ that hold at least one .so, sorted.
[[nodiscard]] std::vector<std::string> NativeAbis(const loader::ApkArchive& archive) {
    std::set<std::string> abis;
    for (const auto& entry : archive.entries) {
        if (!entry.name.starts_with("lib/") || !entry.name.ends_with(".so")) continue;
        const auto end = entry.name.find('/', 4);
        if (end != std::string::npos) abis.insert(entry.name.substr(4, end - 4));
    }
    return {abis.begin(), abis.end()};
}

[[nodiscard]] std::vector<std::string> DevicePresets(const loader::AndroidManifestFacts& manifest) {
    const auto presets = session::SuitableDevicePresets(manifest);
    return {presets.begin(), presets.end()};
}

}  // namespace

std::vector<std::string> LibraryStore::RefreshIcons() {
    auto library_lock = RequireLibraryLock(root_);
    std::vector<std::string> refreshed;
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(EntriesRoot(), error), end; !error && iterator != end;
         iterator.increment(error)) {
        const auto name = iterator->path().filename().u8string();
        std::error_code entry_error;
        if (name.empty() || name.front() == u8'.' || !iterator->is_directory(entry_error) ||
            !std::filesystem::is_directory(iterator->path() / "app", entry_error))
            continue;
        const auto directory = iterator->path();
        std::vector<std::byte> icon;
        try {
            const auto apk = MapApk(LibraryApkPath(directory));
            icon = ExtractApkApplicationVisuals(apk.bytes).icon_png;
        } catch (const std::exception&) {
            continue;  // damaged entries are reported by LoadEntries, not here
        }
        if (icon.empty()) continue;
        const auto target = LibraryIconPath(directory);
        std::ifstream current(target, std::ios::binary);
        const std::vector<char> existing{std::istreambuf_iterator<char>(current), {}};
        current.close();  // Windows requires the old icon's read handle to be closed before replacement.
        if (existing.size() == icon.size() &&
            std::equal(existing.begin(), existing.end(), icon.begin(),
                       [](const char left, const std::byte right) { return static_cast<std::byte>(left) == right; }))
            continue;
        const auto temporary = directory / "app" / ".icon.png.refresh";
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.write(reinterpret_cast<const char*>(icon.data()), static_cast<std::streamsize>(icon.size()));
            if (!output) throw LibraryError(LibraryErrorCode::io_error, "cannot write refreshed icon", temporary);
        }
        std::filesystem::rename(temporary, target, entry_error);
        if (entry_error) {
            std::filesystem::remove(temporary, entry_error);
            throw LibraryError(LibraryErrorCode::io_error, "cannot replace library icon", target);
        }
        const auto key = iterator->path().filename().u8string();
        refreshed.emplace_back(reinterpret_cast<const char*>(key.data()), key.size());
    }
    if (error) throw LibraryError(LibraryErrorCode::io_error, "cannot enumerate game library", EntriesRoot());
    return refreshed;
}

ApkImportAnalysis AnalyzeApkImport(const std::span<const std::byte> apk_bytes, const std::filesystem::path& source_apk,
                                   const ProfileCatalog& profiles) {
    if (source_apk.empty()) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "selected APK path must not be empty");
    }
    auto visuals = ExtractApkApplicationVisuals(apk_bytes);
    const auto archive = loader::ParseApkArchive(apk_bytes);
    const auto libraries = loader::ReadApkArmNativeLibraries(apk_bytes, archive);
    const auto manifest = loader::ReadAndroidManifest(apk_bytes, archive);
    const auto selection = session::SelectApkCompatibilityProfile(manifest, libraries, ProfileAccess::Get(profiles));
    ApkImportAnalysis result{
        .source_apk = std::filesystem::absolute(source_apk).lexically_normal(),
        .manifest = std::move(visuals.manifest),
        .display_name = std::move(visuals.display_name),
        .icon_png = std::move(visuals.icon_png),
        .visual_fallbacks = std::move(visuals.fallbacks),
        .profile = {},
        .abis = {},
        .profile_notes = {},
        .localized_names = std::move(visuals.localized_names),
        .device_presets = DevicePresets(manifest),
    };
    result.profile_notes = selection.applicability_notes;
    result.abis = NativeAbis(archive);
    if (selection.profile != nullptr) {
        result.profile = ProfileAccess::Summary(*selection.profile);
    }
    return result;
}

std::optional<std::string> RecommendedDevicePreset(const std::span<const std::string> device_presets,
                                                   const std::string_view current) {
    if (device_presets.empty() || std::ranges::find(device_presets, current) != device_presets.end())
        return std::nullopt;
    return device_presets.front();
}

ApkImportAnalysis AnalyzeApkImportFile(const std::filesystem::path& source_apk, const ProfileCatalog& profiles) {
    const auto apk = MapApk(source_apk);
    return AnalyzeApkImport(apk.bytes, source_apk, profiles);
}

LibraryImport BuildLibraryImport(const ApkImportAnalysis& analysis, std::optional<std::filesystem::path> external_dir,
                                 std::string imported_at, std::string external_guest_dir,
                                 const ExternalDataMode external_mode) {
    ValidateExternalGuestDirectory(external_guest_dir);
    if (imported_at.empty()) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "import timestamp must not be empty");
    }
    if (external_dir.has_value()) {
        *external_dir = std::filesystem::absolute(*external_dir).lexically_normal();
        std::error_code error;
        if (!std::filesystem::is_directory(*external_dir, error) || error) {
            throw LibraryError(LibraryErrorCode::not_found, "selected external data directory is unavailable",
                               *external_dir);
        }
    }
    LibraryMetadata metadata{
        .package = analysis.manifest.package,
        .display_name = analysis.display_name,
        .version_code = analysis.manifest.version_code,
        .version_name = analysis.manifest.version_name.value_or(""),
        .imported_at = std::move(imported_at),
        .profile_id =
            analysis.profile.has_value() ? std::optional<std::string>(analysis.profile->profile_id) : std::nullopt,
        .data_dir = {},
        .localized_names = analysis.localized_names,
        .unknown_values = {},
    };
    return {analysis.source_apk,
            std::move(metadata),
            analysis.icon_png,
            std::move(external_dir),
            external_mode,
            std::move(external_guest_dir),
            {}};
}

ApkTargets ReadApkTargets(const std::filesystem::path& apk) {
    const auto mapping = MapApk(apk);
    const auto archive = loader::ParseApkArchive(mapping.bytes);
    const auto manifest = loader::ReadAndroidManifest(mapping.bytes, archive);
    return {manifest.min_sdk, manifest.target_sdk, NativeAbis(archive), DevicePresets(manifest)};
}

ApkInspection InspectApk(const std::filesystem::path& path, const ProfileCatalog& profiles) {
    return AnalyzeApkImportFile(path, profiles);
}
}  // namespace ogplay::app
