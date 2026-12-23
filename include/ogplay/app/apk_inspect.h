#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/app/library.h"
#include "ogplay/app/apk_visuals.h"
#include "ogplay/app/profiles.h"

namespace ogplay::app {

// Keep APK lengths and offsets representable by signed 32-bit guest file APIs.
[[nodiscard]] constexpr bool IsValidApkImportSize(std::uint64_t bytes) noexcept {
    return bytes > 0 && bytes < (1ULL << 31);
}

struct ApkImportAnalysis final {
    std::filesystem::path source_apk;
    ManifestSummary manifest;
    std::string display_name;
    std::vector<std::byte> icon_png;
    std::vector<ApplicationVisualFallback> visual_fallbacks;
    std::optional<ProfileSummary> profile;
    std::vector<std::string> abis;
    std::vector<std::string> profile_notes;
    std::map<std::string, std::string> localized_names;
    // Device presets that suit the APK, the recommended one first; empty for most games.
    std::vector<std::string> device_presets;
};

// The preset to suggest for a game that would otherwise run with current; none when nothing suits the APK in
// particular or current already does.
[[nodiscard]] OGPLAYCORE_API std::optional<std::string>
RecommendedDevicePreset(std::span<const std::string> device_presets, std::string_view current);

[[nodiscard]] OGPLAYCORE_API ApkImportAnalysis AnalyzeApkImport(
    std::span<const std::byte> apk_bytes,
    const std::filesystem::path& source_apk,
    const ProfileCatalog& profiles);

[[nodiscard]] OGPLAYCORE_API ApkImportAnalysis AnalyzeApkImportFile(
    const std::filesystem::path& source_apk,
    const ProfileCatalog& profiles);

// An installed APK's SDK range, the ABIs of its lib/ native libraries and the device presets that suit it, read on
// request (install info, the game settings page).
struct ApkTargets final {
    std::optional<std::uint32_t> min_sdk, target_sdk;
    std::vector<std::string> abis, device_presets;
};

[[nodiscard]] OGPLAYCORE_API ApkTargets ReadApkTargets(const std::filesystem::path& apk);

// external_dir is optional. A selected path must be an existing directory;
// copy mode imports it into the library, link mode records the path.
// imported_at is injected so tests never read wall time.
[[nodiscard]] OGPLAYCORE_API LibraryImport BuildLibraryImport(
    const ApkImportAnalysis& analysis,
    std::optional<std::filesystem::path> external_dir,
    std::string imported_at, std::string external_guest_dir = "/sdcard",
    ExternalDataMode external_mode = ExternalDataMode::copy);

}  // namespace ogplay::app

namespace ogplay::app {
using ApkInspection = ApkImportAnalysis;
[[nodiscard]] OGPLAYCORE_API ApkInspection InspectApk(const std::filesystem::path& source, const ProfileCatalog& profiles);
}
