#include "ogplay/session/device_preset.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <utility>

#include "ogplay/base/text.h"
#include "title_profile_toml.h"

namespace ogplay::session {
namespace {

using Table = detail::TomlValue::Table;

constexpr std::size_t kMaximumBytes = 16U * 1024U;
// PROP_VALUE_MAX - 1: the longest value bionic and SystemProperties accept.
constexpr std::size_t kPropertyBytes = 91;

[[noreturn]] void Fail(const std::string_view field, const std::string_view reason) {
    throw DevicePresetError("device preset " + std::string(field) + ": " + std::string(reason));
}

[[nodiscard]] const detail::TomlValue& Require(const Table& table, const std::string_view key,
                                               const std::string_view field) {
    const auto found = table.find(key);
    if (found == table.end()) Fail(field, "is missing");
    return found->second;
}

[[nodiscard]] const Table& Section(const Table& root, const std::string_view key,
                                   const std::initializer_list<std::string_view> keys) {
    const auto* table = std::get_if<Table>(&Require(root, key, key).value);
    if (table == nullptr) Fail(key, "must be a table");
    detail::ValidateExactTableKeys(*table, key, keys, keys);
    return *table;
}

[[nodiscard]] bool Printable(const std::string_view text, const bool ascii) {
    for (const auto character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U || byte == 0x7fU || (ascii && byte > 0x7eU)) return false;
    }
    return true;
}

[[nodiscard]] std::string Text(const Table& table, const std::string_view key, const std::string_view field,
                               const std::size_t maximum, const bool property = false) {
    const auto* value = std::get_if<std::string>(&Require(table, key, field).value);
    if (value == nullptr) Fail(field, "must be a string");
    if (value->empty() || value->size() > maximum || value->front() == ' ' || value->back() == ' ' ||
        !Printable(*value, property))
        Fail(field, property ? "must be 1.." + std::to_string(maximum) + " printable ASCII bytes without padding"
                             : "must be 1.." + std::to_string(maximum) + " bytes of unpadded text");
    return *value;
}

[[nodiscard]] std::uint32_t Integer(const Table& table, const std::string_view key, const std::string_view field,
                                    const std::int64_t minimum, const std::int64_t maximum) {
    const auto* value = std::get_if<std::int64_t>(&Require(table, key, field).value);
    if (value == nullptr) Fail(field, "must be an integer");
    if (*value < minimum || *value > maximum)
        Fail(field, "must be " + std::to_string(minimum) + ".." + std::to_string(maximum));
    return static_cast<std::uint32_t>(*value);
}

void Expect(const std::string& value, const std::string_view expected, const std::string_view field) {
    if (value != expected) Fail(field, "must be " + std::string(expected));
}

[[nodiscard]] bool IsPresetId(const std::string_view id) {
    if (id.empty() || id.size() > 64 || id.front() < 'a' || id.front() > 'z' || id.back() == '-') return false;
    char previous{};
    for (const auto character : id) {
        const bool alphanumeric = (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
        if (!alphanumeric && (character != '-' || previous == '-')) return false;
        previous = character;
    }
    return true;
}

[[nodiscard]] bool IsBuildToken(const std::string_view token) {
    if (token.empty()) return false;
    for (const auto character : token) {
        const bool allowed = (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
                             (character >= '0' && character <= '9') || character == '.' || character == '_' ||
                             character == '-';
        if (!allowed) return false;
    }
    return true;
}

// 0x + 8 lowercase hex digits; architecture bits 19:16 must be 0xf (CPUID scheme).
[[nodiscard]] std::uint32_t ParseMidr(const std::string& text) {
    std::uint32_t value{};
    bool valid = text.size() == 10 && text.starts_with("0x");
    for (std::size_t index = 2; valid && index < text.size(); ++index) {
        const auto character = text[index];
        const bool digit = character >= '0' && character <= '9';
        valid = digit || (character >= 'a' && character <= 'f');
        if (valid) value = (value << 4U) | static_cast<std::uint32_t>(digit ? character - '0' : character - 'a' + 10);
    }
    if (!valid || ((value >> 16U) & 0xfU) != 0xfU)
        Fail("cpu.midr", "must be 0x + 8 lowercase hex digits with architecture 0xf");
    return value;
}

[[nodiscard]] gles::CompressedTextureFamily ParseTextureFamily(const std::string_view text) {
    using Family = gles::CompressedTextureFamily;
    for (const auto family : {Family::all, Family::atc, Family::pvrtc, Family::s3tc})
        if (text == gles::CompressedTextureFamilyName(family)) return family;
    Fail("gpu.compressed_textures", "must be all, atc, pvrtc or s3tc");
}

// CONFIG_<NAME>=<value>; at most 64 unique lines of 128 printable bytes without spaces.
[[nodiscard]] std::vector<std::string> KernelConfig(const Table& table) {
    constexpr std::string_view field = "kernel.config", prefix = "CONFIG_";
    const auto* values = std::get_if<detail::TomlValue::Array>(&Require(table, "config", field).value);
    if (values == nullptr || values->size() > 64) Fail(field, "must be an array of at most 64 strings");
    std::vector<std::string> result;
    for (const auto& value : *values) {
        const auto* line = std::get_if<std::string>(&value.value);
        const auto equals = line == nullptr ? std::string::npos : line->find('=');
        bool valid = equals != std::string::npos && line->size() <= 128 && line->starts_with(prefix) &&
                     equals > prefix.size() && equals + 1U < line->size() && Printable(*line, true) &&
                     line->find(' ') == std::string::npos;
        for (std::size_t index = prefix.size(); valid && index < equals; ++index) {
            const auto character = (*line)[index];
            valid = (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
                    (character >= '0' && character <= '9') || character == '_';
        }
        if (!valid) Fail(field, "entries must be CONFIG_<NAME>=<value>");
        for (const auto& previous : result)
            if (std::string_view(previous).substr(0, equals + 1U) == std::string_view(*line).substr(0, equals + 1U))
                Fail(field, "repeats an option");
        result.push_back(*line);
    }
    return result;
}

// The fingerprint restates the other fields, as Android's build system composes it:
// <brand>/<name>/<device>:4.4.4/<build.id>/<build.version_incremental>:user/release-keys
void ValidateFingerprint(const runtime::SimulatedDeviceState::BuildIdentity& build) {
    if (!IsBuildToken(build.build_id)) Fail("build.id", "must be [A-Za-z0-9._-]+");
    if (!IsBuildToken(build.incremental)) Fail("build.version_incremental", "must be [A-Za-z0-9._-]+");
    const auto expected = build.brand + "/" + build.name + "/" + build.device + ":4.4.4/" + build.build_id + "/" +
                          build.incremental + ":user/release-keys";
    if (build.fingerprint != expected) Fail("build.fingerprint", "must be " + expected);
}

}  // namespace

DevicePreset LoadDevicePresetText(const std::string_view text, const std::string_view expected_id) {
    if (text.size() > kMaximumBytes) Fail("file", "exceeds 16 KiB");
    if (!base::IsValidUtf8(text)) Fail("file", "is not valid UTF-8");
    Table root;
    try {
        root = detail::ParseDataToml(text);
    } catch (const std::exception& error) {
        Fail("file", error.what());
    }
    detail::ValidateExactTableKeys(root, "device preset",
                                   {"schema", "id", "label", "description", "product", "build", "cpu", "board",
                                    "kernel", "gpu", "display", "memory"},
                                   {"schema", "id", "label", "description", "product", "build", "cpu", "board",
                                    "kernel", "gpu", "display", "memory"});
    static_cast<void>(Integer(root, "schema", "schema", 1, 1));
    DevicePreset preset;
    preset.id = Text(root, "id", "id", 64);
    if (!IsPresetId(preset.id) || preset.id != expected_id) Fail("id", "must be kebab-case and match the file name");
    preset.label = Text(root, "label", "label", 128);
    preset.description = Text(root, "description", "description", 512);

    const auto& product =
        Section(root, "product", {"manufacturer", "brand", "name", "model", "device", "board", "cpu_abi"});
    auto& build = preset.build;
    build.manufacturer = Text(product, "manufacturer", "product.manufacturer", kPropertyBytes, true);
    build.brand = Text(product, "brand", "product.brand", kPropertyBytes, true);
    build.name = Text(product, "name", "product.name", kPropertyBytes, true);
    build.model = Text(product, "model", "product.model", kPropertyBytes, true);
    build.device = Text(product, "device", "product.device", kPropertyBytes, true);
    build.board = Text(product, "board", "product.board", kPropertyBytes, true);
    build.cpu_abi = Text(product, "cpu_abi", "product.cpu_abi", kPropertyBytes, true);
    Expect(build.cpu_abi, "armeabi-v7a", "product.cpu_abi");

    const auto& build_table = Section(
        root, "build",
        {"product", "id", "version_incremental", "display_id", "fingerprint", "version_release", "version_sdk"});
    build.build_product = Text(build_table, "product", "build.product", kPropertyBytes, true);
    build.build_id = Text(build_table, "id", "build.id", kPropertyBytes, true);
    build.incremental = Text(build_table, "version_incremental", "build.version_incremental", kPropertyBytes, true);
    build.display_id = Text(build_table, "display_id", "build.display_id", kPropertyBytes, true);
    build.fingerprint = Text(build_table, "fingerprint", "build.fingerprint", kPropertyBytes, true);
    Expect(Text(build_table, "version_release", "build.version_release", kPropertyBytes, true), "4.4.4",
           "build.version_release");
    static_cast<void>(Integer(build_table, "version_sdk", "build.version_sdk", 19, 19));
    ValidateFingerprint(build);

    const auto& cpu = Section(root, "cpu", {"name", "cpuinfo_hardware", "midr", "cores"});
    preset.cpu = {Text(cpu, "name", "cpu.name", 128), Text(cpu, "cpuinfo_hardware", "cpu.cpuinfo_hardware", 64, true),
                  ParseMidr(Text(cpu, "midr", "cpu.midr", 10, true)), Integer(cpu, "cores", "cpu.cores", 1, 32)};
    const auto& board = Section(root, "board", {"hardware", "platform"});
    build.hardware = Text(board, "hardware", "board.hardware", kPropertyBytes, true);
    build.board_platform = Text(board, "platform", "board.platform", kPropertyBytes, true);
    const auto& gpu = Section(root, "gpu", {"vendor", "renderer", "compressed_textures"});
    preset.gpu = {Text(gpu, "vendor", "gpu.vendor", 128, true), Text(gpu, "renderer", "gpu.renderer", 128, true),
                  ParseTextureFamily(Text(gpu, "compressed_textures", "gpu.compressed_textures", 16, true))};
    preset.kernel_config = KernelConfig(Section(root, "kernel", {"config"}));
    const auto& display = Section(root, "display", {"width", "height", "density_dpi"});
    preset.display = {Integer(display, "width", "display.width", 240, 4096),
                      Integer(display, "height", "display.height", 240, 4096),
                      Integer(display, "density_dpi", "display.density_dpi", 72, 960)};
    preset.ram_mb = Integer(Section(root, "memory", {"ram_mb"}), "ram_mb", "memory.ram_mb", 128, 8192);
    return preset;
}

DevicePreset LoadDevicePreset(const std::filesystem::path& directory, const std::string_view id) {
    if (!IsPresetId(id)) throw DevicePresetError("device preset id is invalid: " + std::string(id));
    const auto path = directory / (std::string(id) + ".toml");
    std::ifstream input(path, std::ios::binary);
    if (!input) throw DevicePresetError("device preset is unavailable: " + std::string(id));
    std::string text;
    text.resize(kMaximumBytes + 1U);
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(input.gcount()));
    try {
        return LoadDevicePresetText(text, id);
    } catch (const DevicePresetError& error) {
        throw DevicePresetError(std::string(id) + ".toml: " + error.what());
    } catch (const std::exception& error) {  // exact-key failures from the shared TOML helper
        throw DevicePresetError(std::string(id) + ".toml: " + error.what());
    }
}

std::span<const std::string_view> SuitableDevicePresets(const loader::AndroidManifestFacts& manifest) {
    static constexpr std::array<std::string_view, 2> kTegra{"tegranote-p1640", "nexus-7-2012"};
    // NVIDIA's system information features exist on Tegra devices only.
    const bool nvidia_feature = std::ranges::any_of(manifest.required_features, [](const auto& feature) {
        return feature.required && feature.name && feature.name->starts_with("com.nvidia.nvsi.");
    });
    // S3TC beside ETC1 or another family is a build for several GPUs, not a Tegra one.
    const auto& textures = manifest.supported_gl_textures;
    const bool only_s3tc = !textures.empty() && std::ranges::all_of(textures, [](const auto& extension) {
        return gles::IsS3tcDeclaration(extension);
    });
    if (nvidia_feature || only_s3tc) return kTegra;
    return {};
}

}  // namespace ogplay::session
