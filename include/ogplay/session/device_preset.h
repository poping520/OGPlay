#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/gles/compressed_texture_capabilities.h"
#include "ogplay/loader/apk_manifest.h"
#include "ogplay/runtime/integration/dexvm_android.h"

namespace ogplay::session {

class DevicePresetError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// One data/devices/<id>.toml (schema 1; tools/validate_devices.py is the
// executable schema). The runtime consumes the Build identity (including
// [board]), the cpuinfo identity, the kernel options and the GL identity; cpu name/cores, display
// and memory are validated and kept for display or later consumers.
struct DevicePreset final {
    std::string id, label, description;
    runtime::SimulatedDeviceState::BuildIdentity build;

    struct Cpu final {
        std::string name;
        std::string cpuinfo_hardware;  // /proc/cpuinfo "Hardware"
        std::uint32_t midr{};          // implementer/variant/part/revision
        std::uint32_t cores{};
    } cpu;

    struct Gpu final {
        std::string vendor, renderer;  // GL_VENDOR / GL_RENDERER
        // Vendor texture family for applications that declare none.
        gles::CompressedTextureFamily compressed_textures{gles::CompressedTextureFamily::all};
    } gpu;

    struct Display final {
        std::uint32_t width{}, height{}, density_dpi{};
    } display;

    std::uint32_t ram_mb{};
    std::vector<std::string> kernel_config;  // /proc/config.gz lines; empty: the file does not exist
};

inline constexpr std::string_view kDefaultDevicePresetId = "gt-i9300";

[[nodiscard]] DevicePreset LoadDevicePresetText(std::string_view text, std::string_view expected_id);
// Reads <directory>/<id>.toml; the id must be lowercase kebab-case.
[[nodiscard]] DevicePreset LoadDevicePreset(const std::filesystem::path& directory, std::string_view id);

// Presets that suit an APK written for one vendor's devices, the recommended one first; empty for every other APK.
// Decided by the manifest alone: a required com.nvidia.nvsi.* feature, or supports-gl-texture naming only S3TC.
[[nodiscard]] std::span<const std::string_view> SuitableDevicePresets(const loader::AndroidManifestFacts& manifest);

}  // namespace ogplay::session
