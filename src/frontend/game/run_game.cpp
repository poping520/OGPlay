#include "ogplay/runtime/boundary/direct_presentation.h"
#include "ogplay/hal/motion_sensors.h"
#include "run_game.h"
#include "windows_backend.h"
#include "ogplay/gles/angle_frame.h"
#include "run_game_vfs.h"
#include "frame_orientation.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "ogplay/base/perf_counters.h"
#include "ogplay/agent/control_editor.h"
#include "ogplay/agent/mcp_protocol.h"
#include "ogplay/agent/mcp_session_control.h"
#include "ogplay/agent/dashboard.h"
#include "ogplay/audio/encoded_music.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/logger.h"
#include "ogplay/base/text.h"
#include "ogplay/base/version.h"
#include "ogplay/frontend/control_requests.h"
#include "ogplay/frontend/mcp_http_server.h"
#include "ogplay/frontend/control_overlay.h"
#include "ogplay/frontend/host_shortcuts.h"
#include "ogplay/frontend/mcp_input_dispatch.h"
#include "ogplay/frontend/data_directory.h"
#include "ogplay/session/device_preset.h"
#include "ogplay/frontend/run_apk_progress.h"
#include "ogplay/hal/audio.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/host_system.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/hal/window_input.h"
#include "ogplay/input/control_mapper.h"
#include "ogplay/session/control_config.h"
#include "ogplay/loader/apk.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/integration/android_link_preflight.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/session/profile_apk.h"
#include "ogplay/frontend/user_data_dir.h"
#include "ogplay/app/play_history.h"
#include "ogplay/app/run_report.h"
#include "ogplay/runtime/dexvm/gap_survey.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/debug/stall_diagnostics.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/video/ffmpeg_video_player.h"
#include "ogplay/video/buffered_video_player.h"
#include "ogplay/session/title_profile.h"
#include "ogplay/session/android_app_process.h"
#include "ogplay/session/audio_output_pump.h"
#include "ogplay/session/android_input_mapping.h"

namespace ogplay::frontend {
namespace {

std::string PathUtf8(const std::filesystem::path& path) {
    const auto text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

constexpr hal::AudioStreamConfig kDesktopAudioOutputSpec{48000U, 2U, hal::AudioSampleFormat::signed_16_le};

constexpr base::RateLimitPolicy kUnrestrictedLog{.mode = base::RateLimitMode::none};

// About 20 background wakeups per second, with at most 50 ms of polling delay
// for foreground notifications, MCP requests and quit broadcasts.
constexpr std::uint64_t kBackgroundIdleWaitNs = 50'000'000;

std::vector<std::byte> ReadBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("cannot open " + PathUtf8(path));
    const auto size = input.tellg();
    if (size <= 0) throw std::runtime_error("input file is empty: " + PathUtf8(path));
    std::vector<std::byte> result(static_cast<std::size_t>(size));
    input.seekg(0);
    input.read(reinterpret_cast<char*>(result.data()), size);
    if (!input) throw std::runtime_error("input file was truncated: " + PathUtf8(path));
    return result;
}

struct OwnedSystemLibrary final {
    std::string name;
    std::vector<std::byte> image;
};

std::vector<OwnedSystemLibrary> ReadSystemLibraries(const std::filesystem::path& directory,
                                                    const runtime::BionicProfile& profile) {
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error) || error) {
        throw std::runtime_error("bundled Android library directory is unavailable: " + PathUtf8(directory));
    }
    std::vector<OwnedSystemLibrary> result;
    for (const auto name : profile.guest_libraries) {
        const auto path = directory / name;
        if (std::filesystem::is_regular_file(path, error) && !error) {
            result.push_back({std::string(name), ReadBytes(path)});
        } else {
            error.clear();
        }
    }
    return result;
}

gles::AngleBackend NativeBackend(std::string_view renderer, const std::optional<hal::GpuAdapterInfo>& adapter) {
    if (renderer == "d3d11" || renderer == "vulkan") {
        return {renderer == "vulkan" ? gles::AngleRenderer::vulkan : gles::AngleRenderer::d3d11,
                gles::AngleDevice::hardware, adapter ? std::optional(adapter->luid) : std::nullopt};
    }
    if (renderer == "metal") {
        return {gles::AngleRenderer::metal, gles::AngleDevice::hardware};
    }
    throw std::logic_error("unknown configured ANGLE renderer");
}

std::string Utf16ToUtf8(const std::span<const runtime::JniChar> text) {
    return *base::Utf16ToUtf8(text, base::InvalidUtf16Policy::replace, 0xfffdU);
}

template <typename Guest>
void PublishPresentedFrame(agent::FrameSnapshotStore* frames, runtime::AndroidBoundaryFrame frame, Guest& guest) {
    if (frames == nullptr) {
        guest.RecycleFrame(std::move(frame));
        return;
    }
    auto previous = frames->Publish(
        {frame.width, frame.height, frame.sequence, std::move(frame.rgba8), std::move(frame.shared_rgba8)});
    if (previous.has_value()) {
        guest.RecycleFrame({previous->width, previous->height, previous->sequence, std::move(previous->rgba8),
                            std::move(previous->shared_rgba8)});
    }
}

template <typename Guest>
void ReleaseCapturedFrame(agent::FrameSnapshotStore* frames, Guest& guest) {
    if (frames == nullptr) return;
    if (auto frame = frames->Take(); frame.has_value()) {
        guest.RecycleFrame(
            {frame->width, frame->height, frame->sequence, std::move(frame->rgba8), std::move(frame->shared_rgba8)});
    }
}

// GUI-23: what the session knew about its end when it returned or threw.
struct SessionOutcome final {
    std::optional<RunEnd> end;
    bool loop_entered{};
    std::optional<std::string> fault;
    std::optional<std::string> exit_error;
};

[[nodiscard]] std::string DescribeFailure(const std::exception_ptr& failure,
                                          std::vector<base::LogField>* fields = nullptr) {
    try {
        std::rethrow_exception(failure);
    } catch (const runtime::dexvm::VmJavaThrow& error) {
        return error.descriptor + ": " + error.message;
    } catch (const std::exception& error) {
        auto description = DescribeRunFault(error);
        if (fields) *fields = std::move(description.fields);
        return description.message;
    } catch (...) {
        return "unknown failure";
    }
}

void WriteRunReport(base::Logger& logger, const std::filesystem::path& file, const app::LastRunReport& report) {
    try {
        app::WriteLastRunReport(file, report);
    } catch (const std::exception& error) {
        // A diagnostic report never changes how the game session ends.
        try {
            logger.Write(base::LogLevel::warn, "frontend.run_report", error.what(), {}, {{"path", PathUtf8(file)}},
                         kUnrestrictedLog);
        } catch (...) {
        }
    }
}

// The first records of every run, so a log that reaches us alone says which build, machine and settings made it.
void LogSessionStart(base::Logger& logger, const app::GameRunOptions& options, const std::string& started_at) {
    try {
        logger.Write(base::LogLevel::info, "frontend.session", "OGPlay session started", {},
                     {{"version", std::string(base::Version())}, {"started_at", started_at}}, kUnrestrictedLog);
        const auto host = hal::DescribeHostSystem();
        const auto known = [](const std::string& text) { return text.empty() ? std::string("unknown") : text; };
        logger.Write(base::LogLevel::info, "frontend.session", "host system", {},
                     {{"os", known(host.os)},
                      {"device", known(host.device)},
                      {"cpu", known(host.cpu)},
                      {"architecture", known(host.architecture)},
                      {"logical_cores", static_cast<std::uint64_t>(host.logical_cores)},
                      {"memory_mib", host.memory_mib}},
                     kUnrestrictedLog);
        std::string arguments;
        auto logged_options = options;
        if (!logged_options.google_account.empty() && logged_options.google_account != runtime::kDefaultGoogleAccount)
            logged_options.google_account = "<redacted>";
        for (const auto& argument : app::FormatGameRunArgs(logged_options)) {
            if (!arguments.empty()) arguments += ' ';
            arguments += argument.find(' ') == std::string::npos ? argument : '"' + argument + '"';
        }
        logger.Write(base::LogLevel::info, "frontend.session", "run options", {}, {{"arguments", arguments}},
                     kUnrestrictedLog);
    } catch (const std::exception& error) {
        logger.Write(base::LogLevel::warn, "frontend.session", "session facts incomplete", {},
                     {{"reason", std::string(error.what())}}, kUnrestrictedLog);
    }
}

// The guest's sensor stream: live host motion input when the host has sensors, otherwise the static pose.
std::shared_ptr<runtime::AndroidSensorSource>
MakeGuestSensorSource(const std::shared_ptr<hal::MotionSensors>& motion_sensors,
                      const std::shared_ptr<runtime::DexVmAndroidContext>& dex_context,
                      std::function<std::int64_t()> sensor_clock, base::CapabilityLedger& dexvm_ledger,
                      base::Logger& logger) {
    if (!motion_sensors)
        return runtime::MakeStaticAndroidSensorSource(dex_context->sensor_directory, std::move(sensor_clock));
    runtime::AndroidMotionInput motion_input;
    motion_input.snapshot = [motion_sensors] {
        const auto host = motion_sensors->Snapshot();
        runtime::AndroidMotionSnapshot snapshot;
        snapshot.rotation = host.rotation;
        for (std::size_t i = 0; i < snapshot.samples.size(); ++i) {
            snapshot.samples[i] = {host.samples[i].available, host.samples[i].ready, host.samples[i].values};
        }
        return snapshot;
    };
    motion_input.guest_rotation = [ctx = std::weak_ptr(dex_context)] {
        const auto context = ctx.lock();
        return context ? context->display_rotation_for_input.load() : 0;
    };
    motion_input.set_needed = [motion_sensors](bool needed) { motion_sensors->SetNeeded(needed); };
    motion_input.missing_type = [&dexvm_ledger, &logger](int type) {
        dexvm_ledger.RecordUnimplemented("dexvm.motion_sensors.host_type_" + std::to_string(type), 0);
        logger.Write(base::LogLevel::warn, "frontend.motion_sensors", "host sensor absent; using static pose", {},
                     {{"type", static_cast<std::int64_t>(type)}});
    };
    return runtime::MakeLiveAndroidSensorSource(dex_context->sensor_directory, std::move(sensor_clock),
                                                std::move(motion_input));
}

}  // namespace

static int RunGameSession(GameRunOptions options, base::Logger& logger, bool status_to_stderr,
                          RunApkExitState& exit_state, SessionOutcome& outcome, app::PlayRecorder& play,
                          base::CapabilityLedger& dexvm_ledger,
                          std::vector<base::UnimplementedHit>& process_unimplemented) {
    const auto Write = [stream = status_to_stderr ? stderr : stdout](std::string_view text) {
        static_cast<void>(std::fwrite(text.data(), sizeof(char), text.size(), stream));
        static_cast<void>(std::fflush(stream));
    };
    // Moved into the Android context below; all readers share this read-only mapping.
    auto apk_mapping = [&] {
        try {
            return hal::OpenHostReadFile(options.apk_path)->Map();
        } catch (const std::exception& error) {
            throw std::runtime_error("cannot map APK " + PathUtf8(options.apk_path) + ": " + error.what());
        }
    }();
    const auto apk_bytes = apk_mapping.bytes;
    if (apk_bytes.empty()) throw std::runtime_error("APK is empty: " + PathUtf8(options.apk_path));
    const auto archive = loader::ParseApkArchive(apk_bytes);
    const auto manifest = loader::ReadAndroidManifest(apk_bytes, archive);
    logger.Write(base::LogLevel::info, "frontend.session", "game package", {},
                 {{"package", manifest.package},
                  {"version_name", manifest.version_name.value_or("none")},
                  {"version_code", static_cast<std::uint64_t>(manifest.version_code)},
                  {"min_sdk", static_cast<std::uint64_t>(manifest.min_sdk.value_or(0))},
                  {"target_sdk", static_cast<std::uint64_t>(manifest.target_sdk.value_or(0))},
                  {"apk_bytes", static_cast<std::uint64_t>(apk_bytes.size())}},
                 kUnrestrictedLog);
    if (manifest.launcher_activity) {
        const auto launcher = loader::ResolveLauncherComponent(manifest);
        if (const auto* activity =
                loader::FindAndroidManifestActivityComponent(manifest.activity_components, launcher.component_name))
            app::ApplyStartupOrientation(options, activity->screen_orientation);
    }
    auto [apk_path, external_directory, external_guest_directory, obb_path, profiles_directory, exit_after_frames,
          mcp_port, key_editor_port, dexvm_interpreter, diagnostic_directory, diagnostic_teardown_timeout,
          diagnostics_enabled, angle_backend, requested_gpu, supersample_factor, max_fps, surface_width, surface_height,
          density_dpi, cpu_config, mcp_manual_step, preflight, survey_gaps_output, sandbox_directory, installation_id,
          ephemeral_sandbox, input_config_path, library_root, missing_data_report, run_report, play_history,
          window_title, window_icon, window_icon_style, ui_language, app_language, surface_size_explicit,
          surface_adaptation, surface_resolution, density_auto, fps_overlay, google_play, google_account, play_license,
          play_license_compat, play_billing_available, network, device_preset] = std::move(options);
    if (density_auto) density_dpi = app::AutoDensityDpi({surface_width, surface_height});
    const auto language = ui_language ? *ui_language : app::SystemUiLanguage();
    const auto guest_language = app_language.value_or(language);
    const auto bundled_data = HostBundledDataPaths();
    logger.Write(base::LogLevel::info, "frontend.game", "runtime payload selected", {},
                 {{"data_root", PathUtf8(bundled_data.root)}});
    const auto device = session::LoadDevicePreset(bundled_data.root / "devices", device_preset);
    logger.Write(base::LogLevel::info, "frontend.game", "device preset selected", {},
                 {{"device_preset", device.id},
                  {"model", device.build.model},
                  {"cpu_hardware", device.cpu.cpuinfo_hardware},
                  {"gl_renderer", device.gpu.renderer}});
    const auto profiles = profiles_directory
                              ? session::TitleProfileCatalog::LoadDirectory(*profiles_directory)
                              : session::TitleProfileCatalog::LoadOptionalDirectory(bundled_data.profiles_directory);
    const auto libraries = loader::ReadApkArmNativeLibraries(apk_bytes, archive);
    const loader::ApkNativeLibraryInventory native_inventory{libraries};
    const auto compatibility = session::SelectApkCompatibilityProfile(manifest, libraries, profiles);
    session::TitleProfile generic_profile;
    generic_profile.schema = 4;
    generic_profile.identity.package = manifest.package;
    constexpr std::uint32_t api_level = 19;
    const auto* selected_profile = compatibility.profile;
    const auto& profile = selected_profile != nullptr ? *selected_profile : generic_profile;
    if (obb_path.has_value()) {
        const auto filename = PathUtf8(obb_path->filename());
        const auto suffix = "." + manifest.package + ".obb";
        const auto prefix_length = filename.starts_with("main.") ? 5U : filename.starts_with("patch.") ? 6U : 0U;
        if (prefix_length == 0U || !filename.ends_with(suffix) || filename.size() <= prefix_length + suffix.size()) {
            throw std::invalid_argument("--obb filename must be main.<version>.<package>.obb or "
                                        "patch.<version>.<package>.obb for the APK package");
        }
        const auto version =
            std::string_view(filename).substr(prefix_length, filename.size() - prefix_length - suffix.size());
        if (version.empty() || !std::ranges::all_of(version, [](const char ch) { return ch >= '0' && ch <= '9'; })) {
            throw std::invalid_argument("--obb filename has an invalid version");
        }
    }
    // Declared before the filesystem so the overlay outlives every node
    // that flushes into it.
    const auto sandbox = OpenSandbox({sandbox_directory, ephemeral_sandbox, installation_id}, manifest.package);
    // User key layout (ADR-0134): --input-config, else beside the persistent sandbox; an
    // ephemeral sandbox edits in memory only. A missing file is an empty layout.
    if (!input_config_path.has_value() && !sandbox.temporary_root)
        input_config_path = sandbox.root / (sandbox.installation_id + ".input.toml");
    auto user_controls = input_config_path.has_value() ? session::LoadControlOverrideIfPresent(*input_config_path)
                                                       : session::ControlLayer{};
    // Input configuration errors (unknown fields, unplaced or oversized zones) stop the
    // launch before the guest starts.
    const auto control_config = session::BuildControlConfig(user_controls);
    if (surface_width != 0 && surface_height != 0) {
        input::ControlMapper probe(control_config);
        probe.SetSurface(surface_width, surface_height);
    }
    runtime::VirtualFileSystem filesystem;
    if (obb_path.has_value()) {
        filesystem.MountHostFile(runtime::VfsSource::obb, "/sdcard/Android/obb/" + manifest.package, *obb_path);
    }
    MountExternalDirectory(external_directory, filesystem, external_guest_directory,
                           sandbox.temporary_root ? runtime::VfsHostWrites::overlay : runtime::VfsHostWrites::in_place);
    AttachSandbox(sandbox, manifest.package, filesystem, logger);
    filesystem.SetWorkingDirectory("/");
    std::optional<MissingDataRecorder> missing_data;
    if (missing_data_report && !preflight)
        missing_data.emplace(filesystem, logger, *missing_data_report, external_directory,
                             external_guest_directory.value_or("/sdcard"));
    const auto& bionic = runtime::SelectBionicProfile(api_level);
    const auto system_directory = bundled_data.root / bionic.data_directory / "lib";
    const auto owned_system = ReadSystemLibraries(system_directory, bionic);
    std::vector<runtime::BionicModuleSource> system_sources;
    system_sources.reserve(owned_system.size());
    for (const auto& source : owned_system) {
        system_sources.push_back({source.name, source.image});
    }
    const auto process_abi = native_inventory.Empty() ? std::optional<loader::AndroidArmAbi>{}
                                                      : std::optional{loader::ResolveApkProcessAbi(native_inventory)};
    logger.Write(base::LogLevel::info, "frontend.run_apk", "APK startup facts selected", {},
                 {{"package", manifest.package},
                  {"profile", selected_profile != nullptr ? profile.identity.package : "none"},
                  {"abi", process_abi ? std::string(loader::ToString(*process_abi)) : "none"},
                  {"api_level", static_cast<std::uint64_t>(api_level)},
                  {"lifecycle", std::string("dex_activity")},
                  {"surface_width", static_cast<std::uint64_t>(surface_width)},
                  {"surface_height", static_cast<std::uint64_t>(surface_height)},
                  {"density_dpi", static_cast<std::uint64_t>(density_dpi)},
                  {"native_libraries", static_cast<std::uint64_t>(native_inventory.Libraries().size())}},
                 kUnrestrictedLog);
    if (preflight) {
        runtime::AndroidImportAudit audit;
        if (process_abi)
            audit = runtime::AuditAndroidNativeImports(
                loader::ApkSelectedNativeLibraries(native_inventory, *process_abi), bionic, system_sources);
        for (const auto& gap : audit.gaps) {
            Write("OGPlay: preflight import: library=" + gap.library +
                  " referenced=" + (gap.relocation_referenced ? "true" : "false") +
                  " binding=" + (gap.weak ? "weak" : "strong") + " symbol=" + gap.symbol + "\n");
            logger.Write(!gap.relocation_referenced ? base::LogLevel::info
                         : gap.weak                 ? base::LogLevel::warn
                                                    : base::LogLevel::error,
                         "frontend.preflight", "unresolved native import", {},
                         {{"library", gap.library},
                          {"symbol", gap.symbol},
                          {"weak", gap.weak},
                          {"relocation_referenced", gap.relocation_referenced}},
                         kUnrestrictedLog);
        }
        Write("OGPlay: preflight imports: strong_missing=" + std::to_string(audit.strong_missing) +
              " weak_missing=" + std::to_string(audit.weak_missing) +
              " unused_strong_missing=" + std::to_string(audit.unused_strong_missing) +
              " unused_weak_missing=" + std::to_string(audit.unused_weak_missing) + "\n");
        logger.Write(audit.strong_missing ? base::LogLevel::error : base::LogLevel::info, "frontend.preflight",
                     "native import audit completed", {},
                     {{"strong_missing", static_cast<std::uint64_t>(audit.strong_missing)},
                      {"weak_missing", static_cast<std::uint64_t>(audit.weak_missing)}},
                     kUnrestrictedLog);
        if (audit.strong_missing) return 1;
        Write("OGPlay: preflight ready: package=" + manifest.package + " rootless=true abi=" +
              (process_abi.has_value() ? std::string(loader::ToString(*process_abi)) : std::string("none")) +
              " api=" + std::to_string(api_level) + " lifecycle=" + std::string("dex_activity") + " native=" +
              std::to_string(native_inventory.Libraries().size()) + " surface=" + std::to_string(surface_width) + "x" +
              std::to_string(surface_height) + " density=" + std::to_string(density_dpi) +
              " profile=" + (selected_profile != nullptr ? profile.identity.package : "none") +
              " sandbox=" + sandbox.Describe() + "\n");
        return 0;
    }
    std::unique_ptr<agent::FrameSnapshotStore> mcp_frames;
    std::unique_ptr<agent::McpInputQueue> mcp_inputs;
    std::unique_ptr<agent::McpSessionControl> mcp_session;
    auto diagnostic_state = (diagnostics_enabled || mcp_port.has_value())
                                ? std::make_shared<runtime::debug::DiagnosticState>()
                                : std::shared_ptr<runtime::debug::DiagnosticState>{};
    // The key editor reads presented frames too (control.frame), so frame and input stores
    // exist in every windowed session; only MCP adds the session control.
    mcp_frames = std::make_unique<agent::FrameSnapshotStore>();
    mcp_inputs = std::make_unique<agent::McpInputQueue>();
    if (mcp_port.has_value()) mcp_session = std::make_unique<agent::McpSessionControl>();

    if (installation_id && window_icon) {
        try {
            hal::SetGameApplicationIdentity(*installation_id, *window_icon,
                                            app::RunningIconStyleName(window_icon_style));
        } catch (const std::exception& error) {
            logger.Write(base::LogLevel::warn, "frontend.run_apk.icon", "taskbar identity unavailable", {},
                         {{"reason", std::string(error.what())}}, kUnrestrictedLog);
        }
    }
    // Finish the expensive composition before creating any native window.
    std::vector<app::RgbaImage> icons;
    if (window_icon) {
        try {
            constexpr std::array<std::uint32_t, 9> kIconSizes{512, 256, 64, 48, 40, 32, 24, 20, 16};
            icons = app::ComposeRunningIcons(ReadBytes(*window_icon),
                                             ReadBytes(bundled_data.root / "branding" / "ogplay-cartridge.png"),
                                             window_icon_style, kIconSizes);
        } catch (const std::exception& error) {
            logger.Write(base::LogLevel::warn, "frontend.run_apk.icon", "running icon unavailable; keeping the default",
                         {}, {{"reason", std::string(error.what())}}, kUnrestrictedLog);
        }
    }
    auto window = hal::CreateSdlWindowInput();
    // Preset sizes never exceed the display, and 跟随屏幕 (follow) takes its aspect: a fullscreen window (Android)
    // has no side bars and a desktop window the monitor's shape. The guest reads this size from DisplayMetrics, so
    // it is settled before the window and the session exist. Sizes the user typed in stay as set.
    if (surface_adaptation != app::SurfaceAdaptation::none) {
        if (const auto display = window->DisplaySize()) {
            const app::SurfaceSize screen{display->width, display->height};
            app::SurfaceSize fitted{surface_width, surface_height};
            fitted = app::SurfaceSizeForDisplay(fitted, screen, surface_resolution, surface_adaptation);
            fitted = app::AdaptSurfaceToDisplay(fitted, screen, surface_adaptation);
            if (density_auto) density_dpi = app::AutoDensityDpi(fitted);
            logger.Write(base::LogLevel::info, "frontend.run_apk", "surface adapted to the display", {},
                         {{"surface_width", static_cast<std::uint64_t>(fitted.width)},
                          {"surface_height", static_cast<std::uint64_t>(fitted.height)},
                          {"density_dpi", static_cast<std::uint64_t>(density_dpi)},
                          {"display_width", static_cast<std::uint64_t>(display->width)},
                          {"display_height", static_cast<std::uint64_t>(display->height)}},
                         kUnrestrictedLog);
            surface_width = fitted.width;
            surface_height = fitted.height;
        } else {
            logger.Write(base::LogLevel::warn, "frontend.run_apk", "display size unknown; keeping the surface size", {},
                         {}, kUnrestrictedLog);
        }
    }
    const auto base_title = "OGPlay · " + window_title.value_or(PathUtf8(apk_path.filename()));
    std::optional<hal::GpuAdapterInfo> gpu_adapter;
#if defined(_WIN32)
    const auto adapters = hal::EnumerateHostGpuAdapters(hal::GpuPreference::high_performance);
    for (const auto& adapter : adapters) {
        if (adapter.type_query_error)
            logger.Write(base::LogLevel::warn, "frontend.gpu.enumeration",
                         "D3DKMT adapter type unavailable, keeping DXGI adapter as last resort", {},
                         {{"name", adapter.name},
                          {"luid", adapter.luid},
                          {"ntstatus", static_cast<std::int64_t>(adapter.type_query_error)}},
                         kUnrestrictedLog);
    }
    const auto select_gpu = [&](bool vulkan) {
        return SelectWindowsGpu(
            adapters, requested_gpu,
            [&](const auto& adapter) { return !vulkan || hal::HostVulkanAdapterId(adapter.luid).has_value(); },
            [&](const char* reason) {
                logger.Write(
                    base::LogLevel::warn, "frontend.gpu.fallback",
                    "requested GPU unavailable, using automatic selection", {},
                    {{"requested", *requested_gpu}, {"backend", vulkan ? "vulkan" : "d3d11"}, {"reason", reason}},
                    kUnrestrictedLog);
            });
    };
    const auto selection = SelectWindowsBackend(angle_backend, manifest.supported_gl_textures, [&] {
        auto adapter = select_gpu(true);
        auto backend = NativeBackend("vulkan", adapter);
        backend.native_platform = gles::AngleNativePlatform::win32;
        const auto mode = mcp_manual_step || hal::HostEnvironmentValue("OGPLAY_VULKAN_READBACK") == "1"
                              ? gles::EglDisplayMode::headless
                              : gles::EglDisplayMode::window;
        auto trial =
            gles::AngleFrame::CreatePbuffer(backend, 1, 1, 2, {}, {gles::CompressedTextureFamily::all, true}, {}, mode);
        const auto& extensions = trial.TextureCapabilities().extensions;
        if (std::ranges::find(extensions, gles::kAstcLdrExtension) == extensions.end()) return false;
        gpu_adapter = std::move(adapter);
        return true;
    });
    logger.Write(selection.failure.empty() ? base::LogLevel::info : base::LogLevel::warn, "frontend.gpu.backend",
                 "ANGLE backend selected", {},
                 {{"mode", angle_backend ? "manual" : "automatic"},
                  {"backend", selection.renderer},
                  {"reason", selection.reason},
                  {"failure", selection.failure}},
                 kUnrestrictedLog);
    angle_backend = selection.renderer;
    if (!gpu_adapter) gpu_adapter = select_gpu(angle_backend == "vulkan");
#else
    gpu_adapter = hal::SelectHostGpuAdapter(hal::GpuPreference::high_performance);
#endif
    if (gpu_adapter) {
        logger.Write(
            base::LogLevel::info, "frontend.gpu.selection", "game GPU selected", {},
            {{"policy", requested_gpu && *requested_gpu == gpu_adapter->instance_id ? "manual" : "high-performance"},
             {"name", gpu_adapter->name},
             {"luid", gpu_adapter->luid},
             {"driver", gpu_adapter->driver},
             {"vendor_id", static_cast<std::uint64_t>(gpu_adapter->vendor_id)},
             {"device_id", static_cast<std::uint64_t>(gpu_adapter->device_id)}},
            kUnrestrictedLog);
    }
    window->Open({.title = base_title,
                  .width = surface_width,
                  .height = surface_height,
                  .hidden = mcp_manual_step || window_icon.has_value(),
                  .resizable = true});
    const auto renderer_adapter = window->RendererAdapter();
    logger.Write(base::LogLevel::info, "frontend.gpu.sdl", "SDL renderer device", {},
                 {{"renderer", window->RendererName()},
                  {"name", renderer_adapter ? renderer_adapter->name : "unavailable"},
                  {"luid", renderer_adapter ? renderer_adapter->luid : 0U},
                  {"driver", renderer_adapter ? renderer_adapter->driver : "unavailable"},
                  {"cross_adapter", gpu_adapter && renderer_adapter && gpu_adapter->luid != renderer_adapter->luid}},
                 kUnrestrictedLog);
    logger.Write(
        base::LogLevel::info, "frontend.run_apk", "SDL window opened", {},
        {{"hidden", mcp_manual_step},
         {"supersample", static_cast<std::uint64_t>(supersample_factor)},
         {"max_fps", static_cast<std::uint64_t>(max_fps)},
         {"cpu_cores", static_cast<std::uint64_t>(cpu_config.cores)},
         {"cpu_frequency_mhz", static_cast<std::uint64_t>(cpu_config.frequency_mhz)},
         {"cpu_limit_parallelism", cpu_config.execution.limit_parallelism},
         {"cpu_max_mticks_per_second", static_cast<std::uint64_t>(cpu_config.execution.max_mticks_per_second)}},
        kUnrestrictedLog);
    // A native handle is required to set the icons; keep it hidden until this completes.
    if (!icons.empty()) {
        try {
            std::vector<hal::IconImage> sizes;
            for (const auto& icon : icons)
                sizes.push_back({icon.pixels, icon.width, icon.height});
            window->SetIcon(sizes);
            logger.Write(base::LogLevel::info, "frontend.run_apk.icon", "running icon set", {},
                         {{"style", std::string(app::RunningIconStyleName(window_icon_style))}}, kUnrestrictedLog);
        } catch (const std::exception& error) {
            logger.Write(base::LogLevel::warn, "frontend.run_apk.icon", "running icon unavailable; keeping the default",
                         {}, {{"reason", std::string(error.what())}}, kUnrestrictedLog);
        }
    }
    // Publish the window to the taskbar only after its initial icon is ready (or has failed).
    if (window_icon && !mcp_manual_step) window->Show();
    bool quit{};
    auto& presented = exit_state.presented;
    std::uint32_t guest_width = surface_width;
    std::uint32_t guest_height = surface_height;
    hal::RealtimeClock frame_rate_clock;
    hal::FrameRateSampler frame_rate{frame_rate_clock.TicksPerSecond(), frame_rate_clock.TicksPerSecond() / 2U};
    std::string fps_text = FrameRateText(std::nullopt);
    const auto fps_corner = [&]() -> std::optional<ScreenCorner> {
        if (!fps_overlay) return std::nullopt;
        switch (*fps_overlay) {
        case app::OverlayCorner::top_right: return ScreenCorner::top_right;
        case app::OverlayCorner::bottom_left: return ScreenCorner::bottom_left;
        case app::OverlayCorner::bottom_right: return ScreenCorner::bottom_right;
        case app::OverlayCorner::top_left: break;
        }
        return ScreenCorner::top_left;
    }();
    const auto update_frame_rate = [&] {
        if (const auto fps = frame_rate.Observe(presented, frame_rate_clock.Ticks()); fps.has_value()) {
            fps_text = FrameRateText(*fps);
        }
    };
    input::ControlMapper control_mapper(control_config);
    if (guest_width != 0 && guest_height != 0) control_mapper.SetSurface(guest_width, guest_height);
    McpPointerDispatcher mcp_pointer;
    {
        const auto payload_root = bundled_data.root / bionic.data_directory;
        auto system_font_source = MountApi19SystemPayload(filesystem, payload_root, google_play);
        // Null on hosts without motion sensors; the guest then sees the static pose.
        const auto motion_sensors = hal::CreateMotionSensors(logger);
        std::shared_ptr<runtime::DexVmAndroidContext> dex_context;
        {
            dex_context = runtime::AssembleAndroidContext(runtime::ReadBootClasspath(payload_root / "framework"));
            dex_context->system_font_source = std::move(system_font_source);
            // The guest wall clock starts at the host's UTC time, then follows the session uptime.
            dex_context->wall_epoch_millis = hal::Clock::HostUnixTimeMillis() - dex_context->UptimeMillis();
            dex_context->native_output_sample_rate = kDesktopAudioOutputSpec.sample_rate;
            dex_context->native_output_buffer_frames = session::AudioOutputPump::kChunkFrames;
            dex_context->native_output_target_queued_frames = session::AudioOutputPump::kTargetQueuedFrames;
            dex_context->sensor_directory = runtime::StaticAndroidSensorDirectory();
            const auto sensor_clock = [ctx = std::weak_ptr(dex_context)] {
                const auto context = ctx.lock();
                return context ? context->uptime_nanos.load() : std::int64_t{0};
            };
            dex_context->sensor_source =
                MakeGuestSensorSource(motion_sensors, dex_context, sensor_clock, dexvm_ledger, logger);
            dex_context->framework_resource_apk = payload_root / "framework/framework-res.apk";
            dex_context->apk_bytes = std::move(apk_mapping);
            dex_context->icu_common_data = payload_root / "icu/icudt51l.dat";
            dex_context->archive = archive;
            dex_context->package_name = manifest.package;
            dex_context->surface_width = surface_width;
            dex_context->surface_height = surface_height;
            // fontScale stays 1.0, so scaledDensity equals density.
            dex_context->ui_density = static_cast<float>(density_dpi) / 160.0F;
            dex_context->ui_scaled_density = dex_context->ui_density;
            dex_context->host_display_sleep_inhibited = window->State().display_sleep_inhibited;
            dex_context->api_level = static_cast<std::int32_t>(api_level);
            dex_context->device_state.build_identity = device.build;
            dex_context->device_state.build_identity.serialno = sandbox.serialno;
            // Tags are language-REGION, the device's locale as Android reports it.
            const auto guest_tag = app::UiLanguageTag(guest_language);
            dex_context->locale_language = std::string(guest_tag.substr(0, 2));
            dex_context->locale_region = std::string(guest_tag.substr(3));
            // Java File/streams resolve through the same guest VFS as
            // native fopen (external mounts, /apk assets).
            dex_context->vfs = &filesystem;
            // A failed runtime SDK self-check is reported before guest playback.
            if (video::FfmpegAvailable()) {
                dex_context->video_source_player_factory = [realtime = !mcp_manual_step](auto source) {
                    auto player = video::OpenFfmpegVideo(std::move(source));
                    return realtime ? video::MakeBufferedVideoPlayer(std::move(player)) : std::move(player);
                };
            } else {
                logger.Write(base::LogLevel::warn, "frontend.run_apk",
                             "video decoding is unavailable: " + video::FfmpegUnavailableReason(), {}, {},
                             kUnrestrictedLog);
            }
        }
        std::unique_ptr<hal::AudioOutput> audio_output;
        std::unique_ptr<session::AudioOutputPump> audio_pump;
        audio_output = hal::CreateSdlAudioOutput(kDesktopAudioOutputSpec);
        audio_output->Start();
        std::uint64_t active_frame{};
        // Realtime guest uptime follows host time inside the lifecycle, so the host frame-rate cap
        // (off for deterministic manual stepping, 0 = unlimited) only paces steps and display frames;
        // native render threads and SurfaceHolder canvases wait at their posts.
        std::uint64_t step_deadline_ns{};
        const auto frame_period_ns = mcp_manual_step ? 0 : hal::FramePeriodNs(max_fps);
        dex_context->frame_period_ns = frame_period_ns;
        RunApkGuestCallProgress call_progress{logger};
        HostEventThreadGate event_thread_gate;
        constexpr std::uint64_t kGuestCallEventPumpHz = 250U;
        HostEventPumpGate capped_ui_gate{4'000'000};
        HostEventPumpGate pump_gate{frame_rate_clock.TicksPerSecond() / kGuestCallEventPumpHz};
        const auto pump_host_events = [&] {
            // DexVM Java threads reuse the native guest-call observer. SDL
            // event pumping and the progress gate it mutates belong only to
            // the host thread that opened and drives the window.
            if (!event_thread_gate.IsOwnerThread()) return;
            if (pump_gate.ShouldPump(frame_rate_clock.Ticks())) {
                window->PumpEvents();
            }
        };
        const auto runtime_progress = [&](const std::string_view stage) {
            pump_host_events();
            logger.Write(base::LogLevel::info, "runtime.guest_session", stage, {}, {}, kUnrestrictedLog);
        };
        const auto guest_slice_observer = [&](const std::uint64_t consumed_ticks) {
            if (!event_thread_gate.IsOwnerThread()) return;
            pump_host_events();
            call_progress.Observe(consumed_ticks);
        };
        call_progress.Begin(0U, 0U);

        // Keep the frame/MCP loop independent of lifecycle storage.
        struct LifecycleDriver final {
            std::function<session::LifecycleFrameState()> start;
            std::function<session::LifecycleFrameState()> suspend;
            std::function<session::LifecycleFrameState()> resume;
            std::function<session::LifecycleFrameState()> step;
            std::function<session::LifecycleFrameState(session::DexProcessStopReason)> stop;
            std::function<session::LifecycleFrameState()> state;
            std::function<void(const runtime::AndroidBoundaryInput&)> queue_input;
            std::function<void()> cancel_input;
        };

        LifecycleDriver driver;
        const auto dex_entry = loader::ReadApkEntry(dex_context->ApkBytes(), archive, "classes.dex");
        std::vector<std::uint8_t> dex_bytes(dex_entry.size());
        std::memcpy(dex_bytes.data(), dex_entry.data(), dex_entry.size());
        runtime::DexVmBridgeConfig bridge_config;
        if (dexvm_interpreter.has_value()) {
            bridge_config.interpreter.backend = *dexvm_interpreter == app::InterpreterBackend::threaded
                                                    ? runtime::dexvm::InterpreterBackend::threaded
                                                    : runtime::dexvm::InterpreterBackend::switch_dispatch;
        }
        if (diagnostics_enabled && bridge_config.interpreter.diagnostics.trace_capacity == 0U) {
            bridge_config.interpreter.diagnostics.trace_capacity = 256U;
        }
        const std::string backend_source = dexvm_interpreter.has_value() ? "command_line" : "default";
        logger.Write(
            base::LogLevel::info, "frontend.run_apk", "DexVM interpreter selected", {},
            {{"backend", bridge_config.interpreter.backend == runtime::dexvm::InterpreterBackend::threaded ? "threaded"
                                                                                                           : "switch"},
             {"source", backend_source}},
            kUnrestrictedLog);
        session::AndroidAppProcessRequest app_request;
        app_request.proc_facts.cpu = {
            cpu_config.cores,
            cpu_config.frequency_mhz,
            {cpu_config.execution.limit_parallelism, cpu_config.execution.max_mticks_per_second},
            {device.cpu.cpuinfo_hardware, device.cpu.midr}};
        app_request.proc_facts.kernel_config = device.kernel_config;
        app_request.manifest = manifest;
        app_request.native_libraries = libraries;
        app_request.system_libraries = system_sources;
        app_request.boot_dex_files = runtime::BootClasspathDexFiles(dex_context->boot_classpath);
        app_request.dex_bytes = std::move(dex_bytes);
        app_request.secondary_dex_bytes = runtime::ApplicationSecondaryDexFiles(dex_context->ApkBytes(), archive);
        logger.Write(base::LogLevel::info, "frontend.run_apk", "Application DEX group loaded", {},
                     {{"dex_count", static_cast<std::uint64_t>(1U + app_request.secondary_dex_bytes.size())}},
                     kUnrestrictedLog);
        // Explorer queries the HWND icon after Show. Service pending window messages
        // during startup, before guest execution starts pumping events.
        pump_host_events();
        app_request.context = dex_context;
        app_request.api_level = api_level;
        app_request.surface_width = surface_width;
        app_request.surface_height = surface_height;
        app_request.supersample_factor = supersample_factor;
        app_request.backend = NativeBackend(angle_backend.value_or(OGPLAY_NATIVE_ANGLE_RENDERER), gpu_adapter);
        switch (window->PresentationPlatform()) {
        case hal::NativeWindowPlatform::window:
            app_request.backend.native_platform = gles::AngleNativePlatform::android;
            break;
        case hal::NativeWindowPlatform::layer:
            app_request.backend.native_platform = gles::AngleNativePlatform::metal_layer;
            break;
        case hal::NativeWindowPlatform::hwnd:
            app_request.backend.native_platform = gles::AngleNativePlatform::win32;
            break;
        case hal::NativeWindowPlatform::x11:
            app_request.backend.native_platform = gles::AngleNativePlatform::x11;
            app_request.backend.native_display = window->PresentationDisplay();
            break;
        case hal::NativeWindowPlatform::wayland:
            app_request.backend.native_platform = gles::AngleNativePlatform::wayland;
            app_request.backend.native_display = window->PresentationDisplay();
            break;
        case hal::NativeWindowPlatform::none: break;
        }
        // Uncapped frames can skip WaitHostEvents entirely or only take its precise-sleep path.
        // WebKitGTK still needs the host UI thread to dispatch queued page creation and updates.
        const bool pump_linux_web_content = !mcp_manual_step && frame_period_ns == 0U &&
                                            (app_request.backend.native_platform == gles::AngleNativePlatform::x11 ||
                                             app_request.backend.native_platform == gles::AngleNativePlatform::wayland);
        app_request.filesystem = &filesystem;
        app_request.progress = runtime_progress;
        std::shared_ptr<runtime::DirectPresentation> direct_presentation;
        if (!mcp_manual_step && window->PresentationPlatform() != hal::NativeWindowPlatform::none) {
            direct_presentation = std::make_shared<runtime::DirectPresentation>(window->PresentationWindow(), logger);
            direct_presentation->SetConsumer("starting");
            direct_presentation->SetFrameHandler([store = mcp_frames.get()](auto width, auto height, auto sequence) {
                store->PublishMetadata({width, height, sequence});
            });
            direct_presentation->SetCaptureHandler([store = mcp_frames.get()](runtime::AndroidBoundaryFrame frame) {
                static_cast<void>(store->Publish({frame.width, frame.height, frame.sequence, std::move(frame.rgba8),
                                                  std::move(frame.shared_rgba8)}));
            });
            mcp_frames->SetCaptureRequest([weak = std::weak_ptr(direct_presentation)](bool fallback) {
                if (const auto direct = weak.lock()) direct->RequestReadback(fallback);
            });
        }
        const bool force_readback = app_request.backend.native_platform == gles::AngleNativePlatform::win32 &&
                                    app_request.backend.renderer == gles::AngleRenderer::vulkan &&
                                    hal::HostEnvironmentValue("OGPLAY_VULKAN_READBACK") == "1";
        app_request.boundary_options = {.async_present_readback = !mcp_manual_step,
                                        .display_mode = direct_presentation && !force_readback
                                                            ? gles::EglDisplayMode::window
                                                            : gles::EglDisplayMode::headless,
                                        .direct_presentation = direct_presentation,
                                        .compressed_texture_policy = device.gpu.compressed_textures,
                                        .frame_period_ns = frame_period_ns,
                                        .gl_vendor = device.gpu.vendor,
                                        .gl_renderer = device.gpu.renderer};
        app_request.guest_call_slice_observer = guest_slice_observer;
        app_request.guest_call_slice_observer_thread = std::this_thread::get_id();
        app_request.platform = {
            .installation_id = sandbox.installation_id,
            .android_id = sandbox.android_id,
            .version_name = manifest.version_name.value_or("unknown"),
            .line_number = {},
            .google_play = google_play,
            .google_account = google_account,
            .play_license_response = play_license == "licensed"                  ? 0
                                     : play_license == "error-contacting-server" ? 0x101
                                                                                 : 1,
            .play_license_compat = google_play && play_license == "licensed" && play_license_compat,
            .play_billing_available = play_billing_available,
            .network_mode = runtime::net::ParseNetworkMode(network).value_or(runtime::net::NetworkMode::disabled),
            .wall_epoch_millis = dex_context->wall_epoch_millis};
        app_request.dexvm = bridge_config;
        app_request.ledger = &dexvm_ledger;
        app_request.logger = &logger;
        app_request.diagnostics = diagnostic_state;
        app_request.configure_dex_vm = [&, dex_context](runtime::dexvm::Interpreter& vm) {
            if (survey_gaps_output.has_value()) {
                vm.Linker().EnableGapSurvey([dex_context] { return dex_context->UptimeMillis(); });
                Write("OGPlay: GAP SURVEY RUN — called unimplemented members and "
                      "unresolved platform classes answer neutrally and are "
                      "recorded. This is a "
                      "diagnostic work queue, not a compatibility result.\n");
                logger.Write(base::LogLevel::warn, "frontend.run_apk", "gap survey enabled; run is diagnostic only", {},
                             {}, kUnrestrictedLog);
            }
        };
        app_request.host.flush_persistent_state = [&filesystem] { filesystem.FlushAll(); };
        app_request.host.pump_host_events = pump_host_events;
        app_request.host.before_guest_shutdown = [&] {
            if (audio_pump) {
                audio_pump->Stop();
                audio_pump->RethrowWorkerFailure();
            }
        };
        app_request.host.before_process_stop = [&] { call_progress.Begin(active_frame, 0U); };
        auto app_process = session::AndroidAppProcess::Create(std::move(app_request));

        // Capture on both normal and exceptional exits, before the process owner is destroyed.
        struct ProcessLedgerSnapshot final {
            runtime::AndroidGuestProcess& process;
            std::vector<base::UnimplementedHit>& hits;

            ~ProcessLedgerSnapshot() {
                try {
                    hits = process.Unimplemented();
                } catch (...) { /* preserve the session outcome */
                }
            }
        } process_ledger_snapshot{app_process->NativeProcess(), process_unimplemented};
        std::shared_ptr<runtime::debug::DiagCoordinator> diagnostic_coordinator;
        if (diagnostics_enabled && diagnostic_state) {
            diagnostic_coordinator = runtime::debug::DiagCoordinator::Start(
                diagnostic_state, {.output_directory = diagnostic_directory,
                                   .teardown_timeout = diagnostic_teardown_timeout,
                                   .logger = &logger});
            Write("OGPlay: diagnostics ready; control=" + PathUtf8(diagnostic_coordinator->ControlFile()) + "\n");
            if (mcp_session) {
                std::weak_ptr<runtime::debug::DiagCoordinator> weak = diagnostic_coordinator;
                mcp_session->SetDiagnosticSnapshotHandler([weak] {
                    const auto coordinator = weak.lock();
                    if (!coordinator) return std::optional<std::string>{};
                    const auto files = coordinator->RequestSnapshotAndWait("mcp", std::chrono::seconds(5));
                    return files ? std::optional<std::string>{PathUtf8(files->json)} : std::optional<std::string>{};
                });
            }
        }
        // Stop/join the HTTP worker before app_process unbinds diagnostic providers.
        // All Dashboard sources below outlive this scope-owned transport.
        // The channel outlives the server so no worker waits on a destroyed queue.
        auto control_channel = std::make_shared<agent::ControlEditorChannel>();
        bool control_frozen{};
        std::unique_ptr<McpHttpServer> mcp_server;
        // The launcher passes its token through the environment (never argv); a bare CLI run
        // gets a fresh one. The editor page receives it in the URL fragment, which browsers
        // never send to the server.
        std::string control_token;
        const auto inherited_token = hal::HostEnvironmentValue("OGPLAY_CONTROL_TOKEN");
        const bool generated_token = !inherited_token || inherited_token->empty();
        if (generated_token) {
            std::array<std::byte, 16> entropy{};
            hal::FillSecureRandom(entropy);
            control_token = base::EncodeHex(entropy, base::HexCase::lower);
        } else {
            control_token = *inherited_token;
        }
        // The editor page is optional: without built assets /controls/ answers 404 and the RPC stays usable.
        const auto control_assets = bundled_data.root / "webui" / "controls";
        std::error_code control_assets_error;
        const bool control_page = std::filesystem::is_directory(control_assets, control_assets_error);
        const auto control_http = [&] {
            return ControlHttpConfig{control_channel, control_token,
                                     control_page ? control_assets : std::filesystem::path{}};
        };
        std::optional<std::string> editor_url;
        const auto announce_editor = [&] {
            editor_url = "http://127.0.0.1:" + std::to_string(mcp_server->Port()) + "/controls/";
            if (!control_page)
                Write("OGPlay: key editor page missing (build webui); RPC at " + *editor_url + "rpc" +
                      (generated_token ? " token=" + control_token : std::string{}) + "\n");
            else if (generated_token)
                Write("OGPlay: key editor at " + *editor_url + "#token=" + control_token + "\n");
            else
                Write("OGPlay: key editor at " + *editor_url + " (token from launcher)\n");
        };
        if (mcp_port) {
            agent::DashboardSources sources;
            sources.metadata = {{"package", manifest.package},
                                {"installation_id", sandbox.installation_id},
                                {"profile", selected_profile ? profile.identity.package : "generic"},
                                {"api_level", std::to_string(api_level)},
                                {"supersample", std::to_string(supersample_factor)},
                                {"max_fps", max_fps ? std::to_string(max_fps) : "unlimited"},
                                {"mode", mcp_manual_step ? "manual-step" : "free-running"},
                                {"ffmpeg_available", video::FfmpegAvailable() ? "true" : "false"},
                                {"ffmpeg_reason", video::FfmpegUnavailableReason()}};
            sources.diagnostics = diagnostic_state.get();
            sources.session = mcp_session.get();
            sources.logger = &logger;
            sources.ledger = &dexvm_ledger;
            sources.process_unimplemented = [&] { return app_process->NativeProcess().TryUnimplemented(129); };
            sources.dexvm = [&] { return app_process->DexVm().Vm().TrySnapshot(); };
            sources.jni = [&] { return app_process->NativeProcess().Environment().TrySnapshot(); };
            sources.memory = [&] { return app_process->NativeProcess().TryMemorySnapshot(); };
            sources.cpu = [&] { return app_process->NativeProcess().TryCpuSnapshot(); };
            sources.gpu_errors_available = true;  // Per-call boundary-reported GL errors.
            sources.gpu = [&] { return app_process->NativeProcess().TryStats(); };
            sources.filesystem = [&] { return filesystem.TrySnapshot(); };
            sources.audio = [&] {
                return runtime::TrySnapshotAndroidAudioTracks(app_process->DexVm().Vm(), *app_process->Context());
            };
            sources.ui = [&] {
                return runtime::TrySnapshotAndroidUi(app_process->DexVm().Vm(), *app_process->Context());
            };
            sources.video = [&] { return runtime::TrySnapshotAndroidVideo(*app_process->Context()); };
            if (app_process->NativeLibraries())
                sources.libraries = [&] { return app_process->NativeLibraries()->TrySnapshot(); };
            DashboardHttpConfig dashboard{std::make_shared<agent::DashboardService>(std::move(sources)),
                                          bundled_data.root / "webui" / "dashboard"};
            if (mcp_manual_step || diagnostics_enabled)
                mcp_server = McpHttpServer::Start(*mcp_port, *mcp_frames, *mcp_inputs, *mcp_session,
                                                  std::move(dashboard), control_http());
            else
                mcp_server =
                    McpHttpServer::Start(*mcp_port, *mcp_frames, *mcp_inputs, std::move(dashboard), control_http());
            Write("OGPlay: MCP ready at " + mcp_server->Endpoint() + "\n");
            Write("OGPlay: Dashboard ready at http://127.0.0.1:" + std::to_string(mcp_server->Port()) + "/dash/\n");
            announce_editor();
        } else if (key_editor_port) {
            mcp_server = McpHttpServer::StartKeyEditor(*key_editor_port, *mcp_frames, *mcp_inputs, control_http());
            announce_editor();
        }
        auto* guest = &app_process->NativeProcess();
        const auto capture_exit = [&] {
            exit_state.java_exit_code = app_process->DexVm().Vm().ExitCode();
            exit_state.native_exit_code = guest->NativeExitCode();
            exit_state.termination_signal = guest->NativeTerminationSignal();
            exit_state.guest_exit = guest->ExitRequested() || runtime::SessionExitRequested(*dex_context) ||
                                    exit_state.java_exit_code.has_value() || exit_state.native_exit_code.has_value() ||
                                    exit_state.termination_signal.has_value();
        };
        auto* dex_lifecycle = &app_process->ActivityLifecycle();
        dex_lifecycle->SetRealtimeVideoClock(!mcp_manual_step);
        {
            driver = {[&] {
                          app_process->StartApplication();
                          return app_process->StartLauncherActivity();
                      },
                      [&] { return dex_lifecycle->Suspend(); },
                      [&] { return dex_lifecycle->Resume(); },
                      [&] { return dex_lifecycle->StepFrame(); },
                      [&](const session::DexProcessStopReason reason) { return app_process->Stop(reason); },
                      [&] { return dex_lifecycle->State(); },
                      [&](const runtime::AndroidBoundaryInput& input) { dex_lifecycle->QueueInput(input); },
                      [&] { dex_lifecycle->CancelInput(); }};
        }
        // Written before rethrowing: a survey run usually ends on the first
        // gap that no stub can paper over, and that harvest is exactly what
        // the next batch needs. Written on a startup failure, once before teardown (which
        // can hang on guest audio threads) and again after it with the final counts.
        const auto write_survey = [&] {
            if (!survey_gaps_output.has_value()) return;
            const auto hits = app_process->DexVm().Linker().GapSurveyHits();
            std::ofstream report(*survey_gaps_output, std::ios::binary);
            report << runtime::dexvm::RenderGapSurveyJson(hits, PathUtf8(apk_path.filename()));
            Write("OGPlay: gap survey wrote " + std::to_string(hits.size()) + " entries to " +
                  survey_gaps_output->string() + "\n");
        };
        logger.Write(base::LogLevel::info, "frontend.run_apk", "starting Activity lifecycle", {}, {}, kUnrestrictedLog);
        try {
            static_cast<void>(driver.start());
        } catch (...) {
            capture_exit();
            write_survey();
            throw;
        }
        if (audio_output) {
            audio_pump = std::make_unique<session::AudioOutputPump>(
                [guest](const std::span<std::int16_t> output, const std::uint32_t rate) {
                    return guest->RenderStereoAudio(output, rate);
                },
                audio_output.get(), kDesktopAudioOutputSpec.sample_rate, kDesktopAudioOutputSpec.channels,
                [guest] { static_cast<void>(guest->PcmPlayback().InterruptBlockingWaits()); });
            if (mcp_manual_step) {
                audio_pump->StartManual([guest] { return guest->PcmPlayback().BlockingWriterCount() != 0U; });
            } else
                audio_pump->StartRealtime();
        }
        agent::McpLifecycleState mcp_lifecycle{agent::McpLifecycleState::running};
        std::optional<std::string> guest_fault;
        std::exception_ptr failure;
        std::uint64_t permitted_steps{};
        std::uint64_t last_audio_ticks = driver.state().clock_ticks;
        std::uint64_t last_input_ticks = last_audio_ticks;
        const auto publish_session = [&] {
            if (!mcp_session) return;
            const auto state = driver.state();
            agent::McpSessionSnapshot snapshot{
                .lifecycle = mcp_lifecycle,
                .frame = state.frame,
                .guest_ticks = state.clock_ticks,
                .presented_frame = {},
                .movie_request = {},
                .process_exit = guest->ExitRequested(),
                .guest_fault = guest_fault,
                .successful_presents = presented,
            };
            if (const auto frame = mcp_frames->LatestMetadata(); frame) {
                snapshot.presented_frame = frame->sequence;
            }
            if (const auto movie = guest->LatestMovieRequest(); movie) {
                snapshot.movie_request = agent::McpMovieRequestSnapshot{movie->sequence, Utf16ToUtf8(movie->name)};
            }
            mcp_session->Publish(std::move(snapshot));
        };
        bool host_background = false;
        bool host_suspended_session = false;
        bool awaiting_resume_frame = false;
        publish_session();
        const auto perf_start = base::PerfSnapshot();
        const auto perf_start_ns = hal::Clock::SteadyTimestampNs();
        const auto log_perf = [&] {
            const auto end = base::PerfSnapshot();
            std::vector<base::LogField> fields{
                {"seconds", static_cast<double>(hal::Clock::SteadyTimestampNs() - perf_start_ns) / 1e9},
                {"presented", presented},
                {"gpu_presents", direct_presentation ? direct_presentation->Presented() : 0U}};
            for (std::size_t index = 0; index < end.size(); ++index)
                fields.push_back({std::string(base::ToString(static_cast<base::PerfCounter>(index))),
                                  end[index] - perf_start[index]});
            logger.Write(base::LogLevel::info, "frontend.run_apk.perf", "APK session performance totals", {},
                         std::move(fields), kUnrestrictedLog);
        };
        Write(mcp_manual_step ? "OGPlay: APK guest execution started in MCP manual-step mode.\n"
                              : "OGPlay: APK guest execution started; close the window to stop.\n");
        // F1 hints are a picture of their own over the frame; the guest frame and MCP/editor snapshots stay clean.
        HostShortcutFilter host_keys;
        HostTextKeyFilter host_text_keys;
        bool hints_visible{};
        const HintWords hint_words{
            .language = app::UiLanguageTag(language),
            .hide = app::Text(language, app::UiText::hint_hide),
            .key_settings = app::Text(language, app::UiText::hint_key_settings),
            .fullscreen = app::Text(language, app::UiText::hint_fullscreen),
            .lock_mouse = app::Text(language, app::UiText::hint_lock_mouse),
            .free_mouse = app::Text(language, app::UiText::hint_free_mouse),
            .no_lock_key = app::Text(language, app::UiText::hint_no_lock_key),
            .mode = app::Text(language, app::UiText::hint_mode),
            .space = app::Text(language, app::UiText::hint_space),
            .mouse = app::Text(language, app::UiText::hint_mouse),
            .mouse_left = app::Text(language, app::UiText::hint_mouse_left),
            .mouse_right = app::Text(language, app::UiText::hint_mouse_right),
            .mouse_middle = app::Text(language, app::UiText::hint_mouse_middle),
            .mouse_side = app::Text(language, app::UiText::hint_mouse_side),
            .wheel = app::Text(language, app::UiText::hint_wheel),
        };
        SavedArea fps_area;
        std::vector<std::uint8_t> fps_frame;
        // A look binding holds the pointer in relative mode while the guest runs normally; editing,
        // suspension, background and failure give the cursor back.
        bool pointer_relative{};
        const auto sync_pointer = [&] {
            const bool wanted = !failure && !control_frozen && !host_background &&
                                mcp_lifecycle == agent::McpLifecycleState::running &&
                                control_mapper.WantsRelativePointer();
            if (wanted == pointer_relative) return;
            pointer_relative = wanted;
            if (!window->SetRelativePointer(wanted)) {
                logger.Write(base::LogLevel::warn, "frontend.run_apk.relative_pointer",
                             "host refused the relative pointer mode", {}, {{"enabled", wanted}}, kUnrestrictedLog);
            }
        };
        // F2: a launcher that polled control.status recently opens its own editor window;
        // otherwise the default browser opens the same page.
        constexpr std::uint64_t kLauncherPollWindowNs = 3'000'000'000ULL;
        constexpr std::uint64_t kEditorIdleResumeNs = 8'000'000'000ULL;
        std::uint64_t edit_requests{}, close_requests{}, launcher_seen_ns{}, editor_seen_ns{};
        const auto open_key_editor = [&] {
            try {
                if (!mcp_server) {
                    mcp_server = McpHttpServer::StartKeyEditor(0, *mcp_frames, *mcp_inputs, control_http());
                    announce_editor();
                }
                const auto now = hal::Clock::SteadyTimestampNs();
                editor_seen_ns = now;
                if (launcher_seen_ns != 0 && now - launcher_seen_ns < kLauncherPollWindowNs) {
                    ++edit_requests;
                    logger.Write(base::LogLevel::info, "frontend.run_apk.key_editor",
                                 "key editor requested from the launcher", {}, {{"requests", edit_requests}},
                                 kUnrestrictedLog);
                    return;
                }
                hal::OpenUrlInBrowser(*editor_url + "#token=" + control_token);
                logger.Write(base::LogLevel::info, "frontend.run_apk.key_editor", "key editor opened in the browser",
                             {}, {}, kUnrestrictedLog);
            } catch (const std::exception& error) {
                logger.Write(base::LogLevel::error, "frontend.run_apk.key_editor", "cannot open the key editor", {},
                             {{"reason", std::string(error.what())}}, kUnrestrictedLog);
                Write(std::string("OGPlay: cannot open the key editor: ") + error.what() + "\n");
            }
        };
        FrameOrientation frame_orientation{surface_width, surface_height};
        std::uint64_t observed_gpu_count{}, overlay_generation{};
        bool gpu_owned_window{};
        // Newest CPU frame of a handoff with no GPU frame yet; the producer may never swap again.
        std::optional<runtime::AndroidBoundaryFrame> handoff_frame;
        const auto drop_handoff_frame = [&] {
            if (handoff_frame) guest->RecycleFrame(std::move(*std::exchange(handoff_frame, std::nullopt)));
        };
        // The hints without the counter, whose figures change twice a second.
        gles::PresentationOverlay hint_picture;
        hal::DisplayRect hint_shown;
        std::string hint_key;
        std::string overlay_text;
        std::uint32_t overlay_width{}, overlay_height{};
        bool overlay_hints{};
        std::optional<std::uint64_t> freeze_sequence;
        std::uint64_t freeze_requested_ns{};
        const auto freeze_capture_pending = [&] {
            if (!control_frozen || !freeze_sequence) return false;
            const auto metadata = mcp_frames->LatestMetadata();
            const auto pixels = mcp_frames->PixelSequence();
            return !metadata || pixels == 0 || pixels < metadata->sequence;
        };
        const auto sync_overlay = [&] {
            bool changed = overlay_text != fps_text || overlay_width != guest_width || overlay_height != guest_height ||
                           overlay_hints != hints_visible;
            if (hints_visible) {
                // Without a window to show it the picture stays as it is.
                auto shown = window->ShownFrame(guest_width, guest_height);
                if (shown.width == 0) shown = hint_shown;
                if (shown.width == 0) shown = {0, 0, guest_width, guest_height};
                const auto hints = control_mapper.Hints();
                const auto pointer = PointerHintFor(control_mapper, hint_words);
                std::string key(control_mapper.Mode());
                if (pointer) {
                    key += pointer->locked ? ":locked" : ":free";
                    for (const auto& lock : pointer->keys)
                        key += ":" + lock;
                }
                for (const auto& hint : hints) {
                    key += ":" + hint.zone.name + ":" + std::to_string(hint.zone.center_x) + ":" +
                           std::to_string(hint.zone.center_y) + ":" + std::to_string(hint.zone.half_width) + ":" +
                           std::to_string(hint.zone.half_height) + ":" + std::to_string(hint.zone.circle) + ":" +
                           std::to_string(hint.stick) + ":" + std::to_string(hint.swipe) + ":" +
                           std::to_string(hint.swipe_x) + ":" + std::to_string(hint.swipe_y);
                    for (const auto& source : hint.sources)
                        key += ":" + input::FormatInputSource(source);
                }
                if (changed || shown.width != hint_shown.width || shown.height != hint_shown.height ||
                    key != hint_key) {
                    if (hint_picture.rgba8.empty() || overlay_width != guest_width || overlay_height != guest_height ||
                        shown.width != hint_shown.width || shown.height != hint_shown.height || key != hint_key) {
                        try {
                            hint_picture =
                                ControlHintsTexture(guest_width, guest_height, shown.width, shown.height, hints,
                                                    hint_words, control_mapper.Mode(), pointer, fps_corner);
                        } catch (const std::exception& error) {
                            hints_visible = false;
                            logger.Write(base::LogLevel::error, "frontend.run_apk.key_hints",
                                         "cannot draw the key hints", {}, {{"reason", std::string(error.what())}},
                                         kUnrestrictedLog);
                        }
                        hint_shown = shown;
                        hint_key = std::move(key);
                    }
                    changed = true;
                }
            }
            if (!hints_visible) hint_picture = {};
            if (!changed) return;
            overlay_text = fps_text;
            overlay_width = guest_width;
            overlay_height = guest_height;
            overlay_hints = hints_visible;
            std::shared_ptr<gles::PresentationOverlay> overlay;
            if (hints_visible) {
                overlay = std::make_shared<gles::PresentationOverlay>(hint_picture);
                overlay->generation = ++overlay_generation;
                if (fps_corner) AddFrameRate(*overlay, fps_text, *fps_corner);
            }
            // The CPU path draws a counter without hints into the frame itself.
            window->SetFrameOverlay(overlay);
            if (!direct_presentation) return;
            if (!overlay)
                overlay = std::make_shared<gles::PresentationOverlay>(
                    fps_corner
                        ? FrameRateTexture(guest_width, guest_height, fps_text, *fps_corner, ++overlay_generation)
                        : gles::PresentationOverlay{});
            direct_presentation->SetOverlay(std::move(overlay));
        };
        const auto sync_direct_presentation = [&] {
            if (!direct_presentation) return;
            std::string reason;
            if (host_background || mcp_lifecycle != agent::McpLifecycleState::running)
                reason = "background_or_suspended";
            direct_presentation->SetConsumer(std::move(reason));
            sync_overlay();
        };
        const auto present_latest = [&] {
            sync_direct_presentation();
            if (direct_presentation) {
                static_cast<void>(direct_presentation->ReclaimStalledHandoff());
                window->ServicePresentationWindow();
                const auto count = direct_presentation->Presented();
                const bool changed = count != observed_gpu_count;
                presented += count - observed_gpu_count;
                if (changed && awaiting_resume_frame) {
                    awaiting_resume_frame = false;
                    logger.Write(base::LogLevel::info, "frontend.lifecycle", "first Metal frame after resume", {},
                                 {{"presented", presented}}, kUnrestrictedLog);
                }
                observed_gpu_count = count;
                update_frame_rate();
                if (changed) {
                    gpu_owned_window = true;
                    drop_handoff_frame();
                }
                if (direct_presentation->OwnsWindow()) {
                    // CPU overlay composition resumes from a fresh fallback frame.
                    std::vector<std::uint8_t>{}.swap(fps_frame);
                    if (auto frame = guest->TakeLatestFrame()) {
                        if (frame->consumer_only) {
                            PublishPresentedFrame(mcp_frames.get(), std::move(*frame), *guest);
                            direct_presentation->CaptureReady();
                        } else if (gpu_owned_window) {
                            guest->RecycleFrame(std::move(*frame));
                        } else {
                            drop_handoff_frame();
                            handoff_frame = std::move(frame);
                        }
                    }
                    // Direct swaps publish geometry without a CPU frame. Apply the same logical
                    // rotation check before changing the window and its touch mapping.
                    if (const auto metadata = mcp_frames->LatestMetadata();
                        metadata && frame_orientation.Prepare(*window, dex_context->display_rotation_for_input.load(),
                                                              metadata->width, metadata->height)) {
                        guest_width = metadata->width;
                        guest_height = metadata->height;
                        control_mapper.SetSurface(guest_width, guest_height);
                    }
                    if (exit_after_frames && presented >= *exit_after_frames) {
                        quit = true;
                        exit_state.host_requested = true;
                    }
                    return changed;
                }
                window->ServicePresentationWindow();
                // Frames composed after the first GPU present were recycled. A window returned
                // without a swap (retired producer) may show a still UI, so recompose it once.
                if (std::exchange(gpu_owned_window, false)) dex_lifecycle->RecomposeFrame();
                dex_lifecycle->CollectPendingFrame();
            }
            if (!window->CpuPresentationReady()) return false;
            bool did_present = false;
            auto frame = guest->TakeLatestFrame();
            if (!frame) frame = std::exchange(handoff_frame, std::nullopt);
            if (frame.has_value()) {
                if (frame->consumer_only) {
                    PublishPresentedFrame(mcp_frames.get(), std::move(*frame), *guest);
                    return false;
                }
                drop_handoff_frame();
                // This atomic mirrors the current logical display under the VM lock; Activity
                // requests and in-flight frame sizes alone are not authoritative.
                if (!frame_orientation.Prepare(*window, dex_context->display_rotation_for_input.load(), frame->width,
                                               frame->height)) {
                    guest->RecycleFrame(std::move(*frame));
                    return false;
                }
                guest_width = frame->width;
                guest_height = frame->height;
                control_mapper.SetSurface(guest_width, guest_height);
                // Overlays go on the presented picture only: MCP captures and the recycled frame stay clean.
                sync_overlay();
                if (hints_visible) {
                    window->PresentRgba8(frame->Pixels(), frame->width, frame->height);  // under the overlay
                } else if (fps_corner && frame->shared_rgba8) {
                    fps_frame.assign(frame->Pixels().begin(), frame->Pixels().end());
                    DrawFrameRate(fps_frame, frame->width, frame->height, fps_text, *fps_corner);
                    window->PresentRgba8(fps_frame, frame->width, frame->height);
                } else if (fps_corner) {
                    // The frame is ours: draw on it and put back the few rows the counter covers.
                    fps_area.Save(frame->rgba8, frame->width,
                                  FrameRateArea(frame->width, frame->height, fps_text, *fps_corner));
                    DrawFrameRate(frame->rgba8, frame->width, frame->height, fps_text, *fps_corner);
                    window->PresentRgba8(frame->rgba8, frame->width, frame->height);
                    fps_area.Restore(frame->rgba8, frame->width);
                } else {
                    window->PresentRgba8(frame->Pixels(), frame->width, frame->height);
                }
                ++presented;
                did_present = true;
                if (awaiting_resume_frame) {
                    awaiting_resume_frame = false;
                    logger.Write(base::LogLevel::info, "frontend.lifecycle", "first frame after resume", {},
                                 {{"presented", presented}}, kUnrestrictedLog);
                }
                update_frame_rate();
                PublishPresentedFrame(mcp_frames.get(), std::move(*frame), *guest);
                if (direct_presentation) {
                    direct_presentation->CaptureReady();
                    static_cast<void>(direct_presentation->TakeReadbackRequest());
                }
                if (exit_after_frames.has_value() && presented >= *exit_after_frames) {
                    quit = true;
                    exit_state.host_requested = true;
                }
            }
            return did_present;
        };
        const bool measure_frames = hal::HostEnvironmentValue("OGPLAY_FRAME_BENCHMARK") == "1";
        std::array<std::uint64_t, 4096> frame_samples{};
        std::array<std::uint64_t, 4096> step_samples{}, present_samples{};
        std::uint64_t active_step_ns{}, active_present_ns{};
        std::size_t frame_sample_count{};
        std::uint64_t active_frame_ns{};
        auto last_sample_ns = perf_start_ns;
        const auto present_measured = [&] {
            const auto started_ns = measure_frames ? hal::Clock::SteadyTimestampNs() : 0;
            const bool did_present = present_latest();
            if (measure_frames) {
                const auto now = hal::Clock::SteadyTimestampNs();
                const auto elapsed_ns = now - started_ns;
                if (now - last_sample_ns >= 5000000000ULL) {
                    last_sample_ns = now;
                    const auto counters = base::PerfSnapshot();
                    const auto readbacks = static_cast<std::size_t>(base::PerfCounter::present_readbacks);
                    logger.Write(base::LogLevel::info, "frontend.present_sample", "cumulative presentation counters",
                                 {},
                                 {{"elapsed_ns", now - perf_start_ns},
                                  {"presented", presented},
                                  {"gpu_presents", direct_presentation ? direct_presentation->Presented() : 0U},
                                  {"readbacks", counters[readbacks] - perf_start[readbacks]}},
                                 kUnrestrictedLog);
                }
                active_present_ns += elapsed_ns;
                active_frame_ns += elapsed_ns;
                if (did_present) {
                    const auto index = frame_sample_count++ % frame_samples.size();
                    frame_samples[index] = active_frame_ns;
                    step_samples[index] = active_step_ns;
                    present_samples[index] = active_present_ns;
                    active_step_ns = active_present_ns = active_frame_ns = 0;
                }
            }
            return did_present;
        };
        // The frame loop stops while the dialog is up. A dialog the host cannot show must not
        // leave the user with a window that will not close.
        const auto confirm_close = [&] {
            host_keys.Reset();
            host_text_keys.Reset();
            control_mapper.Reset();
            mcp_pointer.Cancel(mcp_inputs.get());
            driver.cancel_input();
            if (audio_pump) audio_pump->SetSuspended(true);
            bool confirmed = true;
            const auto icon = std::ranges::find(icons, 256U, &app::RgbaImage::width);
            try {
                confirmed = window->ConfirmClose({
                    .title = app::Text(language, app::UiText::close_game_title),
                    .message = app::Text(language, app::UiText::close_game_message),
                    .confirm_label = app::Text(language, app::UiText::close_game_confirm),
                    .cancel_label = app::Text(language, app::UiText::close_game_cancel),
                    .library_label = app::Text(language, app::UiText::close_game_library),
                    .library_message = app::Text(language, app::UiText::close_game_library_message),
                    .language = app::UiLanguageTag(language),
                    .game_name = window_title ? std::string_view(*window_title) : std::string_view{},
                    .icon = icon != icons.end() ? hal::IconImage{icon->pixels, icon->width, icon->height}
                                                : hal::IconImage{},
                });
            } catch (const std::exception& error) {
                logger.Write(base::LogLevel::warn, "frontend.run_apk.close_confirmation",
                             "close confirmation unavailable; closing the game", {},
                             {{"reason", std::string(error.what())}}, kUnrestrictedLog);
            }
            if (!confirmed && audio_pump && mcp_lifecycle == agent::McpLifecycleState::running) {
                audio_pump->SetSuspended(false);
            }
            return confirmed;
        };
        outcome.loop_entered = true;
        bool host_text_input{};
        while (!quit && !guest->ExitRequested() && !(dex_context && runtime::SessionExitRequested(*dex_context))) {
            if (pump_linux_web_content) hal::PumpWebContentEvents();
            play.Tick(hal::Clock::SteadyTimestampNs(), presented != 0,
                      !host_background && !failure && !control_frozen &&
                          mcp_lifecycle == agent::McpLifecycleState::running);
            const bool wants_text = !host_background && !failure &&
                                    mcp_lifecycle == agent::McpLifecycleState::running &&
                                    dex_context->host_ime_visible.load();
            if (wants_text != host_text_input) {
                host_text_input = wants_text;
                if (!window->SetTextInput(wants_text))
                    logger.Write(base::LogLevel::warn, "frontend.run_apk", "SDL text input request failed");
            }
            bool close_answered = false;
            if (motion_sensors) motion_sensors->Pump(!host_background);
            sync_direct_presentation();
            const auto events = window->PollEvents();
            for (std::size_t index = 0; index < events.size(); ++index) {
                const auto& event = events[index];
                using Type = hal::InputEventType;
                if (event.type == Type::quit) {
                    quit = true;
                    exit_state.host_requested = true;
                } else if (event.type == Type::close_requested) {
                    // Repeated clicks queued before the dialog opened get one answer. After a
                    // failure nothing is left to lose, so the window closes directly.
                    if (quit || close_answered) continue;
                    close_answered = true;
                    if (failure || confirm_close()) {
                        quit = true;
                        exit_state.host_requested = true;
                    }
                } else if (event.type == Type::input_reset || event.type == Type::app_background) {
                    host_keys.Reset();
                    host_text_keys.Reset();
                    control_mapper.Reset();
                    mcp_pointer.Cancel(mcp_inputs.get());
                    if (!failure) driver.cancel_input();
                    if (event.type == Type::app_background) {
                        host_background = true;
                        if (motion_sensors) motion_sensors->Pump(false);
                        if (!failure && mcp_lifecycle == agent::McpLifecycleState::running) {
                            const auto suspended = driver.suspend();
                            if (audio_pump) audio_pump->SetSuspended(true);
                            mcp_lifecycle = agent::McpLifecycleState::suspended;
                            host_suspended_session = true;
                            logger.Write(base::LogLevel::info, "frontend.lifecycle", "background suspended", {},
                                         {{"guest_ticks", suspended.clock_ticks}, {"presented", presented}},
                                         kUnrestrictedLog);
                            publish_session();
                        }
                    }
                } else if (event.type == Type::app_foreground) {
                    host_background = false;
                    if (motion_sensors) motion_sensors->Pump(true);
                    if (!failure && host_suspended_session) {
                        const auto resumed = driver.resume();
                        if (window->BackendName() == "uikit") {
                            // Keep the last drawable while NativeActivity rebuilds its window.
                            constexpr std::uint64_t kResumeWindowGraceNs = 500'000'000;
                            dex_lifecycle->RecomposeFrame(hal::Clock::SteadyTimestampNs() + kResumeWindowGraceNs);
                            awaiting_resume_frame = true;
                        }
                        if (audio_pump) audio_pump->SetSuspended(false);
                        mcp_lifecycle = agent::McpLifecycleState::running;
                        host_suspended_session = false;
                        logger.Write(base::LogLevel::info, "frontend.lifecycle", "foreground resumed", {},
                                     {{"guest_ticks", resumed.clock_ticks}, {"presented", presented}},
                                     kUnrestrictedLog);
                        publish_session();
                    }
                } else if (event.type == Type::text_input || event.type == Type::text_editing) {
                    if (host_text_input && base::IsValidUtf8(event.text)) {
                        static_cast<void>(host_text_keys.Filter(event, host_text_input, false));
                        runtime::QueueAndroidTextEvent(*dex_context, event.text, event.type == Type::text_editing);
                    }
                } else if (const auto text_key = host_text_keys.Filter(event, host_text_input,
                                                                       index + 1 < events.size() &&
                                                                           events[index + 1].type == Type::text_input);
                           text_key != HostTextKey::pass) {
                    if (text_key == HostTextKey::enter) runtime::QueueAndroidTextEnter(*dex_context);
                } else if (const auto decision = host_keys.Filter(event); decision.consumed) {
                    if (decision.shortcut == HostShortcut::toggle_hints) {
                        hints_visible = !hints_visible;
                        logger.Write(base::LogLevel::info, "frontend.run_apk.key_hints", "key hints toggled", {},
                                     {{"visible", hints_visible}}, kUnrestrictedLog);
                    } else if (decision.shortcut == HostShortcut::open_key_editor) {
                        open_key_editor();
                    } else if (decision.shortcut == HostShortcut::toggle_fullscreen && !window->ToggleFullscreen()) {
                        logger.Write(base::LogLevel::warn, "frontend.run_apk.fullscreen",
                                     "host refused to toggle fullscreen", {}, {}, kUnrestrictedLog);
                    }
                } else if (mcp_lifecycle == agent::McpLifecycleState::suspended || failure || control_frozen) {
                    continue;
                } else {
                    control_mapper.Accept(event, window->State());
                }
            }
            if (freeze_capture_pending() && direct_presentation &&
                hal::Clock::SteadyTimestampNs() - freeze_requested_ns > 500'000'000ULL)
                direct_presentation->RequestReadback(true);
            if (!freeze_capture_pending() || hal::Clock::SteadyTimestampNs() - freeze_requested_ns > 2'000'000'000ULL)
                control_channel->ServePending([&](const std::string_view method, const base::JsonValue params) {
                    if (method == "control.frame" && freeze_capture_pending())
                        return agent::ControlError(-32011, "timed out waiting for the frozen guest frame");
                    return HandleControlRequest(
                        method, params,
                        {
                            .mapper = control_mapper,
                            .frozen = control_frozen,
                            .user = user_controls,
                            .config_path = input_config_path,
                            .frames = mcp_frames.get(),
                            .surface_width = guest_width,
                            .surface_height = guest_height,
                            .freeze =
                                [&] {
                                    freeze_sequence.reset();
                                    if (direct_presentation && direct_presentation->OwnsWindow()) {
                                        const auto metadata = mcp_frames->LatestMetadata();
                                        freeze_sequence = metadata ? metadata->sequence : 0;
                                        freeze_requested_ns = hal::Clock::SteadyTimestampNs();
                                        logger.Write(base::LogLevel::info, "frontend.run_apk.freeze_capture",
                                                     "freeze requested", {},
                                                     {{"sequence", *freeze_sequence},
                                                      {"pixels", mcp_frames->PixelSequence()},
                                                      {"steady_ns", freeze_requested_ns}},
                                                     kUnrestrictedLog);
                                        direct_presentation->SetFreezeCapture(true);
                                        direct_presentation->RequestReadback();
                                    }
                                    control_mapper.Reset();
                                    mcp_pointer.Cancel(mcp_inputs.get());
                                    if (!failure) driver.cancel_input();
                                },
                            .deliver =
                                [&](const std::vector<input::ControlOutput>& outputs) {
                                    for (const auto& output : outputs)
                                        if (const auto input = session::MapControlOutput(output))
                                            driver.queue_input(*input);
                                },
                            .edit_requests = edit_requests,
                            .close_requests = close_requests,
                            .close = [&] { ++close_requests; },
                            .seen =
                                [&](const bool launcher) {
                                    (launcher ? launcher_seen_ns : editor_seen_ns) = hal::Clock::SteadyTimestampNs();
                                },
                            .ui_language = app::UiLanguageTag(language),
                        });
                });
            // An editor page polls control.status while open; a window closed without
            // control.resume (crash, killed browser) must not leave the game frozen.
            if (control_frozen && hal::Clock::SteadyTimestampNs() - editor_seen_ns > kEditorIdleResumeNs) {
                control_frozen = false;
                logger.Write(base::LogLevel::warn, "frontend.run_apk.key_editor",
                             "key editor stopped responding; resuming the game", {}, {}, kUnrestrictedLog);
            }
            sync_pointer();
            if (freeze_sequence && !freeze_capture_pending()) {
                // Close the lease on resume or once pixels catch up. An independent GL producer
                // may still swap while guest steps are frozen. Later metadata must not rearm
                // the expired timeout and repeatedly force an otherwise healthy window to CPU.
                direct_presentation->SetFreezeCapture(false);
                freeze_sequence.reset();
            }
            bool frame_presented = false;
            try {
                if (audio_pump) audio_pump->RethrowWorkerFailure();
                if (mcp_session) {
                    if (const auto command = mcp_session->TakeNextCommand(); command) {
                        using Command = agent::McpSessionCommand;
                        if (command->type == Command::Type::shutdown) {
                            quit = true;
                            exit_state.host_requested = true;
                        } else if (!failure && command->type == Command::Type::step) {
                            permitted_steps += command->frames;
                        } else if (!failure && command->type == Command::Type::suspend) {
                            control_mapper.Reset();
                            mcp_pointer.Cancel(mcp_inputs.get());
                            if (mcp_lifecycle == agent::McpLifecycleState::running) static_cast<void>(driver.suspend());
                            host_suspended_session = false;
                            if (audio_pump) audio_pump->SetSuspended(true);
                            mcp_lifecycle = agent::McpLifecycleState::suspended;
                            publish_session();
                        } else if (!failure && command->type == Command::Type::resume) {
                            if (host_background)
                                host_suspended_session = true;
                            else {
                                if (mcp_lifecycle == agent::McpLifecycleState::suspended)
                                    static_cast<void>(driver.resume());
                                if (audio_pump) audio_pump->SetSuspended(false);
                                mcp_lifecycle = agent::McpLifecycleState::running;
                            }
                            publish_session();
                        }
                    }
                }
                const bool can_step =
                    !failure &&
                    (!control_frozen || (direct_presentation && direct_presentation->NeedsCpuFrame()) ||
                     (freeze_capture_pending() &&
                      (!mcp_frames->LatestMetadata() || mcp_frames->LatestMetadata()->sequence <= *freeze_sequence))) &&
                    mcp_lifecycle == agent::McpLifecycleState::running && (!mcp_manual_step || permitted_steps != 0U);
                const bool wait_for_producers =
                    can_step && !quit && !host_background && !mcp_manual_step && frame_period_ns == 0U;
                const bool advance = can_step && (mcp_manual_step || dex_lifecycle->ReadyForFrame(wait_for_producers));
                if (!advance || quit) {
                    if (!quit && !failure && !mcp_manual_step) {
                        static_cast<void>(present_latest());
                        publish_session();
                    }
                    // An unsettled producer already consumed the bounded wait in ReadyForFrame.
                    if (wait_for_producers) continue;
                    hal::WaitHostEvents(host_background ? kBackgroundIdleWaitNs : 1'000'000);
                    continue;
                }
                if (frame_period_ns != 0U) {
                    // The frame-rate cap paces steps; after a stall resume without a burst.
                    const auto now = hal::Clock::SteadyTimestampNs();
                    if (step_deadline_ns > now)
                        hal::WaitHostEvents(step_deadline_ns - now);
                    else if (step_deadline_ns + frame_period_ns < now)
                        step_deadline_ns = now;
                    step_deadline_ns += frame_period_ns;
                }
                mcp_pointer.Pump(mcp_inputs.get(), control_mapper);
                // Swipes are paced in the guest time that passed since the last input frame.
                const auto input_ticks = driver.state().clock_ticks;
                const auto input_elapsed_ns =
                    static_cast<std::uint64_t>(static_cast<double>(input_ticks - last_input_ticks) * 1e9 /
                                               static_cast<double>(dex_lifecycle->TicksPerSecond()));
                last_input_ticks = input_ticks;
                for (const auto& output : control_mapper.Flush(input_elapsed_ns)) {
                    if (const auto input = session::MapControlOutput(output)) driver.queue_input(*input);
                }
                active_frame = driver.state().frame + 1U;
                exit_state.frame = active_frame;
                if (mcp_manual_step && audio_pump) audio_pump->SetManualStepActive(true);
                const auto frame_started_ns = measure_frames ? hal::Clock::SteadyTimestampNs() : 0;
                try {
                    static_cast<void>(driver.step());
                } catch (...) {
                    if (mcp_manual_step && audio_pump) audio_pump->SetManualStepActive(false);
                    throw;
                }
                if (measure_frames) active_step_ns += hal::Clock::SteadyTimestampNs() - frame_started_ns;
                if (mcp_manual_step && audio_pump) audio_pump->SetManualStepActive(false);
                const auto stepped = driver.state();
                if (mcp_manual_step && audio_pump) {
                    const auto tick_delta = stepped.clock_ticks - last_audio_ticks;
                    auto frames = audio_pump->FramesForTicks(tick_delta, dex_lifecycle->TicksPerSecond());
                    std::vector<std::int16_t> offline_audio;
                    while (frames != 0U) {
                        const auto chunk = std::min<std::uint64_t>(frames, 1024U);
                        offline_audio.assign(static_cast<std::size_t>(chunk) * 2U, 0);
                        static_cast<void>(audio_pump->MixOffline(offline_audio));
                        frames -= chunk;
                    }
                    last_audio_ticks = stepped.clock_ticks;
                }
                if (mcp_manual_step) --permitted_steps;
                if (measure_frames) active_frame_ns += hal::Clock::SteadyTimestampNs() - frame_started_ns;
                frame_presented = present_measured();
                const auto stats = guest->Stats();
                LogProfileFrameProgress(logger, stepped.frame, stepped.clock_ticks, presented, stats.draws,
                                        stats.clears);
                publish_session();
                // Consume late readbacks before the next iteration queries producer readiness
                // or releases another swap. Keep the original absolute step deadline.
                PresentCappedFramesUntil(
                    frame_period_ns, step_deadline_ns, hal::Clock::SteadyTimestampNs,
                    [&] {
                        dex_lifecycle->CollectPendingFrame();
                        static_cast<void>(present_measured());
                    },
                    [&] { return !quit && !guest->ExitRequested() && !runtime::SessionExitRequested(*dex_context); },
                    [&](const std::uint64_t ns) {
                        hal::WaitHostEvents(ns, capped_ui_gate.ShouldPump(hal::Clock::SteadyTimestampNs()));
                    });
            } catch (const std::exception& error) {
                const auto description = DescribeRunFault(error);
                if (!failure) {
                    capture_exit();
                    failure = std::current_exception();
                    outcome.fault = description.message;
                    try {
                        logger.Write(base::LogLevel::error, "frontend.run_apk.fault", description.message,
                                     {.frame = driver.state().frame}, description.fields, kUnrestrictedLog);
                    } catch (...) { /* logging must not replace the original fault */
                    }
                }
                guest_fault = description.message;
                mcp_lifecycle = agent::McpLifecycleState::failed;
                permitted_steps = 0U;
                publish_session();
                if (!mcp_manual_step) quit = true;
            }
            if (frame_period_ns == 0U && ShouldIdleSleepAfterFrameStep(frame_presented)) {
                hal::WaitHostEvents(1'000'000);
            }
        }
        if (measure_frames && frame_sample_count) {
            const auto count = std::min(frame_sample_count, frame_samples.size());
            std::sort(frame_samples.begin(), frame_samples.begin() + static_cast<std::ptrdiff_t>(count));
            std::sort(step_samples.begin(), step_samples.begin() + static_cast<std::ptrdiff_t>(count));
            std::sort(present_samples.begin(), present_samples.begin() + static_cast<std::ptrdiff_t>(count));
            logger.Write(base::LogLevel::info, "frontend.frame_timing", "presented active frame timing", {},
                         {{"samples", static_cast<std::uint64_t>(count)},
                          {"median_ns", frame_samples[count / 2]},
                          {"step_median_ns", step_samples[count / 2]},
                          {"present_median_ns", present_samples[count / 2]},
                          {"presented_samples", static_cast<std::uint64_t>(frame_sample_count)}},
                         kUnrestrictedLog);
        }
        if (direct_presentation) {
            const auto timing = window->PresentationWindow()->DrawableWaits();
            logger.Write(base::LogLevel::info, "frontend.drawable_timing", "Metal drawable acquisition timing", {},
                         {{"count", timing.count},
                          {"total_ns", timing.total_ns},
                          {"maximum_ns", timing.maximum_ns},
                          {"over_frame_budget", timing.over_budget}},
                         kUnrestrictedLog);
        }
        // Snapshot guest facts before Stop can add a host teardown request.
        exit_state.frame = driver.state().frame;
        if (!failure) capture_exit();
        // Judged before teardown: an onDestroy error after the user closed a running game is not a failed run.
        const auto run_end = ClassifyRunEnd(exit_state, failure != nullptr);
        outcome.end = run_end;
        // Closed here, not after teardown: a hang or a kill during the guest's shutdown is no interrupted play.
        play.Finish(hal::Clock::SteadyTimestampNs(), RunEndName(run_end));
        control_channel->Close();
        ReleaseCapturedFrame(mcp_frames.get(), *guest);
        // onPause may join an AudioTrack producer. Keep its consumer alive even
        // after manual stepping has stopped advancing the offline mixer.
        if (audio_pump) {
            audio_pump->SetSuspended(false);
            if (mcp_manual_step) audio_pump->StartRealtime();
        }
        write_survey();
        logger.Write(base::LogLevel::info, "frontend.run_apk", "stopping Activity lifecycle",
                     {.frame = driver.state().frame}, {}, kUnrestrictedLog);
        // Guest pause/stop/destroy callbacks may take seconds; the window would sit frozen meanwhile.
        if (!failure && !window->Hide())
            logger.Write(base::LogLevel::warn, "frontend.run_apk", "window stays visible during shutdown", {}, {},
                         kUnrestrictedLog);
        try {
            static_cast<void>(driver.stop(failure ? session::DexProcessStopReason::runtime_failure
                                                  : session::DexProcessStopReason::host_shutdown));
            if (!failure) mcp_lifecycle = agent::McpLifecycleState::stopped;
        } catch (const std::exception& error) {
            logger.Write(base::LogLevel::error, "frontend.run_apk.teardown", error.what(), {}, {}, kUnrestrictedLog);
            if (!failure) {
                outcome.exit_error = error.what();
                failure = std::current_exception();
            }
            if (!guest_fault) guest_fault = error.what();
            mcp_lifecycle = agent::McpLifecycleState::failed;
        }
        if (diagnostics_enabled) {
            const auto music = guest->EncodedMusic().Stats();
            logger.Write(
                base::LogLevel::info, "frontend.run_apk.media", "MediaPlayer voice usage", {},
                {{"created_players", music.created_players}, {"peak_reserved_voices", music.peak_reserved_voices}},
                kUnrestrictedLog);
        }
        for (const auto& hit : dexvm_ledger.Warnings()) {
            if (hit.id.starts_with(base::kUiDegradedWarningPrefix))
                logger.Write(base::LogLevel::warn, "frontend.run_apk.ui_degraded", hit.id, {},
                             {{"count", static_cast<std::int64_t>(hit.count)}}, kUnrestrictedLog);
            // Every Play Store / GMS interaction of the run, for triaging Play-related prompts and stalls.
            if (hit.id.starts_with(base::kGooglePlayWarningPrefix))
                logger.Write(base::LogLevel::info, "frontend.run_apk.google_play",
                             hit.id.substr(base::kGooglePlayWarningPrefix.size()), {},
                             {{"count", static_cast<std::int64_t>(hit.count)}}, kUnrestrictedLog);
        }
        if (audio_pump) {
            audio_pump->Stop();
            try {
                audio_pump->RethrowWorkerFailure();
            } catch (...) {
                if (!failure) failure = std::current_exception();
            }
        }
        if (audio_output) audio_output->Stop();
        publish_session();
        if (missing_data) missing_data->Write(run_end);
        write_survey();
        log_perf();
        if (failure) std::rethrow_exception(failure);
    }
    if (hal::HostEnvironmentValue("OGPLAY_FRAME_BENCHMARK") == "1") {
        const auto samples = window->PresentationWindow()->HostPresents();
        if (!samples.timestamps.empty()) {
            auto durations = samples.durations;
            std::sort(durations.begin(), durations.end());
            const auto csv = [](const auto& values) {
                std::string text;
                for (auto value : values) {
                    if (!text.empty()) text += ',';
                    text += std::to_string(value);
                }
                return text;
            };
            logger.Write(base::LogLevel::info, "frontend.present_timing", "host window present timing", {},
                         {{"count", static_cast<std::uint64_t>(durations.size())},
                          {"p50_ns", durations[durations.size() / 2]},
                          {"p95_ns", durations[(durations.size() - 1) * 95 / 100]},
                          {"max_ns", durations.back()},
                          {"timestamps_ns", csv(samples.timestamps)},
                          {"durations_ns", csv(samples.durations)}},
                         kUnrestrictedLog);
        }
    }
    window->Close();
    logger.Write(base::LogLevel::info, "frontend.run_apk", "APK session stopped", {}, {{"presented", presented}},
                 kUnrestrictedLog);
    Write("OGPlay: stopped after " + std::to_string(presented) + " presented frames.\n");
    return ReportRunApkExit(logger, exit_state);
}

int RunGame(GameRunOptions options, base::Logger& logger, bool status_to_stderr) {
    RunApkExitState exit_state;
    SessionOutcome outcome;
    base::CapabilityLedger dexvm_ledger;
    std::vector<base::UnimplementedHit> process_unimplemented;
    const auto log_unimplemented = [&] {
        try {
            const auto log_hits = [&](std::string_view source, const std::vector<base::UnimplementedHit>& hits) {
                for (const auto& hit : hits) {
                    std::vector<base::LogField> fields{{"count", hit.count}, {"ledger", std::string(source)}};
                    if (hit.first_lr != 0) fields.push_back({"first_lr", base::GuestAddress{hit.first_lr}});
                    logger.Write(base::LogLevel::warn, "frontend.run_apk.unimplemented", hit.id, {}, std::move(fields),
                                 kUnrestrictedLog);
                }
            };
            log_hits("dexvm", dexvm_ledger.Unimplemented());
            log_hits("process", process_unimplemented);
        } catch (...) { /* logging must not replace the session outcome */
        }
    };
    // GUI-23: an unfinished report first, so a process that dies mid-run still leaves one.
    const auto report_path = options.preflight ? std::nullopt : options.run_report;
    app::LastRunReport report;
    report.version = std::string(base::Version());
    report.started_at = hal::Clock::UtcTimestamp();
    LogSessionStart(logger, options, report.started_at);
    if (report_path) WriteRunReport(logger, *report_path, report);
    // Automation that steps or limits the run is not play.
    const bool played = !options.preflight && !options.mcp_manual_step && !options.exit_after_frames;
    app::PlayRecorder play(
        played ? options.play_history : std::nullopt, *report.version, [&logger](const std::string& message) {
            logger.Write(base::LogLevel::warn, "frontend.play_history", message, {}, {}, kUnrestrictedLog);
        });
    const auto finish = [&](const std::optional<int> code, const std::exception_ptr& failure) {
        const auto end = outcome.end                                     ? *outcome.end
                         : !failure                                      ? ClassifyRunEnd(exit_state, false)
                         : outcome.loop_entered || exit_state.guest_exit ? ClassifyRunEnd(exit_state, true)
                                                                         : RunEnd::startup_failed;
        // Only a session that threw before it judged its own end is still open.
        play.Finish(hal::Clock::SteadyTimestampNs(), RunEndName(end));
        if (!report_path) return;
        report.finished = true;
        report.ended_at = hal::Clock::UtcTimestamp();
        report.end = std::string(RunEndName(end));
        report.exit_code = code;
        report.presented = exit_state.presented;
        for (const auto& hit : dexvm_ledger.Warnings())
            if (hit.id == "google_play.license.local_rejected" && hit.count > 0)
                report.suggestions.emplace_back("play_license_compat");
        if (end == RunEnd::closed || end == RunEnd::exited) {
            report.exit_error = outcome.exit_error;
            if (!report.exit_error && failure) report.exit_error = DescribeFailure(failure);
        } else {
            report.error = outcome.fault;
            if (!report.error && failure) report.error = DescribeFailure(failure);
        }
        WriteRunReport(logger, *report_path, report);
    };
    try {
        const auto code = RunGameSession(std::move(options), logger, status_to_stderr, exit_state, outcome, play,
                                         dexvm_ledger, process_unimplemented);
        log_unimplemented();
        finish(code, nullptr);
        return code;
    } catch (...) {
        const auto failure = std::current_exception();
        log_unimplemented();
        // Native invocation may wrap its exit exception. Use the original
        // process facts captured before teardown, never parse error text.
        if (!exit_state.termination_signal && !exit_state.native_exit_code) {
            if (!outcome.fault && !outcome.exit_error) {
                try {
                    std::vector<base::LogField> fields;
                    const auto message = DescribeFailure(failure, &fields);
                    logger.Write(base::LogLevel::error, "frontend.run_apk.fault", message, {}, std::move(fields),
                                 kUnrestrictedLog);
                } catch (...) { /* logging must not replace the original fault */
                }
            }
            finish(std::nullopt, failure);
            throw;
        }
        const auto code = ReportRunApkExit(logger, exit_state);
        finish(code, failure);
        return code;
    }
}
}  // namespace ogplay::frontend
