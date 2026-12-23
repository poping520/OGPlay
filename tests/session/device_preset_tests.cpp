#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ogplay/session/device_preset.h"

namespace {
using namespace ogplay;

const auto kDevices = std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/devices";
}  // namespace

TEST_CASE("Tegra device presets carry one consistent NVIDIA identity") {
    struct Expected final {
        std::string_view id, renderer, hardware;
        std::uint32_t midr;
    };

    for (const auto& expected : {Expected{"nexus-7-2012", "NVIDIA Tegra 3", "grouper", 0x412fc099U},
                                 Expected{"tegranote-p1640", "NVIDIA Tegra", "tegratab", 0x412fc0f2U}}) {
        CAPTURE(expected.id);
        const auto preset = session::LoadDevicePreset(kDevices, expected.id);
        CHECK(preset.gpu.vendor == "NVIDIA Corporation");
        CHECK(preset.gpu.renderer == expected.renderer);
        CHECK(preset.gpu.compressed_textures == gles::CompressedTextureFamily::s3tc);
        CHECK(preset.cpu.cpuinfo_hardware == expected.hardware);
        CHECK(preset.cpu.midr == expected.midr);
        CHECK(std::ranges::count(preset.kernel_config, "CONFIG_ARCH_TEGRA=y") == 1);
    }
    const auto standard = session::LoadDevicePreset(kDevices, session::kDefaultDevicePresetId);
    CHECK(standard.gpu.compressed_textures == gles::CompressedTextureFamily::all);
    CHECK(standard.kernel_config.empty());
}

TEST_CASE("Device preset kernel options and texture family are validated") {
    std::ifstream input(kDevices / "nexus-7-2012.toml", std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    const auto load = [&](const std::string_view from, const std::string_view to) {
        auto changed = text;
        const auto at = changed.find(from);
        REQUIRE(at != std::string::npos);
        changed.replace(at, from.size(), to);
        return session::LoadDevicePresetText(changed, "nexus-7-2012");
    };
    CHECK_NOTHROW(static_cast<void>(load("CONFIG_SMP=y", "CONFIG_HZ=100")));
    for (const auto* bad :
         {"SMP=y", "CONFIG_=y", "CONFIG_SMP", "CONFIG_SMP=", "CONFIG_S-P=y", "CONFIG_SMP=a b", "CONFIG_NEON=n"}) {
        CAPTURE(bad);
        CHECK_THROWS_AS(static_cast<void>(load("CONFIG_SMP=y", bad)), session::DevicePresetError);
    }
    CHECK_THROWS_AS(static_cast<void>(load("compressed_textures = \"s3tc\"", "compressed_textures = \"dxt\"")),
                    session::DevicePresetError);
}

TEST_CASE("Only manifests made for Tegra devices get a suitable device preset") {
    using Textures = std::vector<std::string>;
    const auto suitable = [](Textures textures, std::vector<loader::AndroidManifestFeature> features = {}) {
        loader::AndroidManifestFacts facts;
        facts.supported_gl_textures = std::move(textures);
        facts.required_features = std::move(features);
        return session::SuitableDevicePresets(facts);
    };
    const std::string dxt1{"GL_EXT_texture_compression_dxt1"}, etc1{"GL_OES_compressed_ETC1_RGB8_texture"};
    const auto by_texture = suitable({dxt1, "GL_EXT_texture_compression_dxt5", "GL_EXT_texture_compression_s3tc"});
    REQUIRE(by_texture.size() == 2);
    CHECK(by_texture.front() == "tegranote-p1640");
    for (const auto id : by_texture)
        CHECK(session::LoadDevicePreset(kDevices, id).gpu.vendor == "NVIDIA Corporation");
    CHECK_FALSE(suitable({}, {{"com.nvidia.nvsi.gpu.family_001"}}).empty());
    CHECK_FALSE(suitable({}, {{"com.nvidia.nvsi.version.v2"}}).empty());

    CHECK(suitable({}).empty());
    CHECK(suitable({etc1}).empty());
    CHECK(suitable({etc1, "GL_EXT_texture_compression_s3tc"}).empty());
    CHECK(suitable({dxt1, "GL_AMD_compressed_ATC_texture"}).empty());
    CHECK(suitable({}, {{"com.nvidia.nvsi.gpu.family_001", 0, false}}).empty());
    CHECK(suitable({}, {{std::nullopt, 0x20000}, {"android.hardware.touchscreen"}}).empty());
}
