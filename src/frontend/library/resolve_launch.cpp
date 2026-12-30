#include "ogplay/app/library.h"
#include "screen_settings.h"
#include <algorithm>

namespace ogplay::app {
namespace {
void RequireDirectory(const std::filesystem::path& path, std::string_view name) {
    if (!std::filesystem::is_directory(path))
        throw LibraryError(LibraryErrorCode::not_found, std::string(name) + " is unavailable", path);
}
}  // namespace

ResolvedLaunch ResolveLaunch(const LibraryStore& store, std::string_view id, LaunchMode mode) {
    const auto entries = store.LoadEntries();
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.key == id; });
    if (entry == entries.end()) throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist");
    return ResolveLaunch(store, *entry, LoadLibraryConfig(store.Root()), mode);
}

ResolvedLaunch ResolveLaunch(const LibraryStore& store, const LibraryEntry& source_entry, const LibraryConfig& global,
                             LaunchMode mode) {
    if (source_entry.directory.lexically_normal() != (store.EntriesRoot() / source_entry.key).lexically_normal())
        throw LibraryError(LibraryErrorCode::invalid_argument, "entry is outside library");
    if (mode != LaunchMode::normal && mode != LaunchMode::preflight && mode != LaunchMode::diagnostic)
        throw std::invalid_argument("unknown launch mode");
    const auto settings = LoadGameSettings(source_entry.directory);
    const auto config = EffectiveGameConfig(settings, global);
    const auto entry = EffectiveGameEntry(source_entry, settings);
    ValidateLibraryConfigValues(config);
    if (entry.Damaged() || !entry.metadata)
        throw LibraryError(LibraryErrorCode::corrupt_config, "damaged library entry cannot be launched",
                           entry.directory);
    if (config.profiles_dir) RequireDirectory(*config.profiles_dir, "Profile directory");
    // A copied pack is already part of the instance's storage; only a linked folder is mounted.
    if (entry.external_dir && !entry.external_owned) RequireDirectory(*entry.external_dir, "external data directory");
    ResolvedLaunch result;
    auto& o = result.options;
    o.apk_path = std::filesystem::absolute(LibraryApkPath(entry.directory)).lexically_normal();
    if (!std::filesystem::is_regular_file(o.apk_path))
        throw LibraryError(LibraryErrorCode::not_found, "library APK copy is missing", o.apk_path);
    o.profiles_directory = config.profiles_dir;
    if (!entry.external_owned) o.external_directory = entry.external_dir;
    if (o.external_directory) o.external_guest_directory = entry.external_guest_dir;
    const auto text = [&](std::string_view key) {
        return std::get<std::string>(EffectiveGameSetting(settings, global, entry, key));
    };
#if defined(_WIN32)
    if (const auto backend = text("angle_backend"); backend != "automatic") o.angle_backend = backend;
    if (const auto gpu = text("gpu_adapter"); gpu != "automatic") o.gpu_adapter = gpu;
#endif
    const auto screen =
        ResolveScreenSize(text("screen_resolution"), text("screen_aspect"),
                          std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "screen_width")),
                          std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "screen_height")));
    // A size this game sets itself is shown exactly as set; presets and global sizes follow the game's orientation.
    const auto own = settings.values.find("screen_resolution");
    o.surface_size_explicit = own != settings.values.end() && std::get<std::string>(own->second) == "custom";
    o.surface_width = screen.width;
    o.surface_height = screen.height;
    o.surface_adaptation = screen.adaptation;
    o.surface_resolution = screen.resolution;
    o.density_auto = text("screen_density") == "auto";
    if (!o.density_auto)
        o.density_dpi = std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "density_dpi"));
    o.supersample_factor = std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "supersample"));
    if (const auto max_fps = std::get<std::string>(EffectiveGameSetting(settings, global, entry, "max_fps"));
        max_fps != "unlimited")
        o.max_fps = static_cast<std::uint32_t>(std::stoul(max_fps));
    if (std::get<bool>(EffectiveGameSetting(settings, global, entry, "fps_overlay")))
        o.fps_overlay = ParseOverlayCorner(
            std::get<std::string>(EffectiveGameSetting(settings, global, entry, "fps_overlay_position")));
    o.cpu_config.cores = std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "cpu_cores"));
    o.cpu_config.frequency_mhz =
        std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "cpu_frequency_mhz"));
    o.cpu_config.execution.limit_parallelism =
        std::get<bool>(EffectiveGameSetting(settings, global, entry, "cpu_limit_parallelism"));
    o.cpu_config.execution.max_mticks_per_second =
        std::get<std::uint32_t>(EffectiveGameSetting(settings, global, entry, "cpu_max_mticks_per_second"));
    o.google_play = std::get<bool>(EffectiveGameSetting(settings, global, entry, "google_play"));
    o.google_account = std::get<std::string>(EffectiveGameSetting(settings, global, entry, "google_play_account"));
    o.play_license = std::get<std::string>(EffectiveGameSetting(settings, global, entry, "google_play_license"));
    o.play_license_compat = o.google_play && o.play_license == "licensed" &&
                            std::get<bool>(EffectiveGameSetting(settings, global, entry, "google_play_license_compat"));
    o.play_billing_available =
        std::get<std::string>(EffectiveGameSetting(settings, global, entry, "google_play_billing")) == "available";
    o.device_preset = std::get<std::string>(EffectiveGameSetting(settings, global, entry, "device_preset"));
    o.network = std::get<std::string>(EffectiveGameSetting(settings, global, entry, "network_policy"));
    const auto interpreter = std::get<std::string>(Setting(config, "interpreter"));
    if (interpreter != "default")
        o.dexvm_interpreter =
            interpreter == "switch" ? InterpreterBackend::switch_dispatch : InterpreterBackend::threaded;
    const bool mcp = std::get<bool>(Setting(config, "mcp_enabled"));
    const bool manual = std::get<bool>(EffectiveGameSetting(settings, global, entry, "mcp_manual_step"));
    if (mode != LaunchMode::preflight) {
        if (manual && !mcp)
            throw UiError<std::invalid_argument>(UiMessage{"host.error.mcpManualNeedsMcp"},
                                                 "MCP manual stepping requires MCP");
        if (mcp) {
            o.mcp_port = static_cast<std::uint16_t>(std::get<std::uint32_t>(Setting(config, "mcp_port")));
            result.mcp_port = o.mcp_port;
            result.dashboard_auto_open = std::get<bool>(Setting(config, "dashboard_auto_open"));
        }
        o.mcp_manual_step = manual;
    }
    o.preflight = mode == LaunchMode::preflight;
    o.diagnostics_enabled = mode == LaunchMode::diagnostic;
    o.ephemeral_sandbox = std::get<bool>(EffectiveGameSetting(settings, global, entry, "ephemeral_sandbox"));
    if (!o.ephemeral_sandbox)
        o.sandbox_directory = std::filesystem::absolute(LibraryStoragePath(entry.directory)).lexically_normal();
    o.installation_id = entry.key;
    o.library_root = store.Root();
    o.input_config_path = std::filesystem::absolute(entry.directory / "input.toml").lexically_normal();
    // ADR-0146: what the game failed to find, read by the launcher after exit.
    // GUI-23: how the run went, read back by the library list and the attention filter.
    if (mode != LaunchMode::preflight) {
        const auto run = std::filesystem::absolute(LibraryRunPath(entry.directory)).lexically_normal();
        o.missing_data_report = run / "last-run-missing.json";
        o.run_report = run / "last-run.json";
        o.play_history = std::filesystem::absolute(LibraryPlayPath(entry.directory)).lexically_normal();
    }
    // The window is named in the launcher's language, like the library tile.
    o.ui_language = ResolveUiLanguage(std::get<std::string>(Setting(global, "language")));
    const auto app_language = std::get<std::string>(Setting(config, "locale"));
    if (app_language != "ui") o.app_language = ParseUiLanguage(app_language);
    o.window_title = LocalizedDisplayName(*entry.metadata, UiLanguageTag(*o.ui_language));
    // The running window carries the game's own icon with the OGPlay mark; entries without one keep the default.
    if (const auto icon = LibraryIconPath(entry.directory); std::filesystem::is_regular_file(icon)) {
        o.window_icon = std::filesystem::absolute(icon).lexically_normal();
        o.window_icon_style = ParseRunningIconStyle(std::get<std::string>(Setting(global, "running_icon")))
                                  .value_or(RunningIconStyle::badge);
    }
    ValidateGameRunOptions(o);
    return result;
}
}  // namespace ogplay::app
