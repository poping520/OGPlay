#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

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
