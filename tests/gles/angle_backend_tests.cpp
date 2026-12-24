#include <doctest/doctest.h>

#include <stdexcept>
#include <ostream>

#include "ogplay/gles/angle_backend.h"
#include "ogplay/gles/angle_frame.h"
#include "ogplay/hal/gpu_adapter.h"
#include <future>

using ogplay::gles::AngleBackend;
using ogplay::gles::AngleBackendAvailability;
using ogplay::gles::AngleBackendPreference;
using ogplay::gles::AngleDevice;
using ogplay::gles::AngleHostPlatform;
using ogplay::gles::AngleRenderer;

TEST_CASE("ANGLE backend order is deterministic per host platform") {
    const auto windows = ogplay::gles::AngleBackendCandidates(
        AngleHostPlatform::windows);
    REQUIRE(windows.size() == 3);
    CHECK(windows[0] == AngleBackend{AngleRenderer::d3d11,
                                     AngleDevice::hardware});
    CHECK(windows[1] == AngleBackend{AngleRenderer::vulkan,
                                     AngleDevice::hardware});
    CHECK(windows[2] == AngleBackend{AngleRenderer::vulkan,
                                     AngleDevice::swiftshader});

    const auto linux = ogplay::gles::AngleBackendCandidates(AngleHostPlatform::linux);
    REQUIRE(linux.size() == 2);
    CHECK(linux[0] == AngleBackend{AngleRenderer::vulkan, AngleDevice::hardware});
    CHECK(linux[1] == AngleBackend{AngleRenderer::vulkan,
                                   AngleDevice::swiftshader});

    const auto macos = ogplay::gles::AngleBackendCandidates(AngleHostPlatform::macos);
    REQUIRE(macos.size() == 2);
    CHECK(macos[0] == AngleBackend{AngleRenderer::metal, AngleDevice::hardware});
    CHECK(macos[1] == AngleBackend{AngleRenderer::vulkan,
                                   AngleDevice::swiftshader});
}

TEST_CASE("ANGLE automatic selection uses only reported availability") {
    AngleBackendAvailability availability{};
    availability.d3d11_hardware = true;
    availability.vulkan_hardware = true;
    availability.swiftshader_vulkan = true;

    CHECK(ogplay::gles::SelectAngleBackend(
              AngleHostPlatform::windows, AngleBackendPreference::automatic,
              availability) ==
          AngleBackend{AngleRenderer::d3d11, AngleDevice::hardware});

    availability.d3d11_hardware = false;
    CHECK(ogplay::gles::SelectAngleBackend(
              AngleHostPlatform::windows, AngleBackendPreference::automatic,
              availability) ==
          AngleBackend{AngleRenderer::vulkan, AngleDevice::hardware});

    availability.vulkan_hardware = false;
    CHECK(ogplay::gles::SelectAngleBackend(
              AngleHostPlatform::linux, AngleBackendPreference::automatic,
              availability) ==
          AngleBackend{AngleRenderer::vulkan, AngleDevice::swiftshader});

    availability.swiftshader_vulkan = false;
    availability.metal_hardware = true;
    CHECK(ogplay::gles::SelectAngleBackend(
              AngleHostPlatform::macos, AngleBackendPreference::automatic,
              availability) ==
          AngleBackend{AngleRenderer::metal, AngleDevice::hardware});
}

TEST_CASE("ANGLE preference never silently crosses hardware and software") {
    AngleBackendAvailability availability{};
    availability.d3d11_hardware = true;
    availability.swiftshader_vulkan = true;

    CHECK(ogplay::gles::SelectAngleBackend(
              AngleHostPlatform::windows, AngleBackendPreference::hardware_only,
              availability) ==
          AngleBackend{AngleRenderer::d3d11, AngleDevice::hardware});
    CHECK(ogplay::gles::SelectAngleBackend(
              AngleHostPlatform::windows, AngleBackendPreference::software_only,
              availability) ==
          AngleBackend{AngleRenderer::vulkan, AngleDevice::swiftshader});

    availability.d3d11_hardware = false;
    CHECK_FALSE(ogplay::gles::SelectAngleBackend(
        AngleHostPlatform::windows, AngleBackendPreference::hardware_only,
        availability));
}

TEST_CASE("ANGLE invalid policy inputs fail explicitly") {
    CHECK(ogplay::gles::AngleBackendName(
              {AngleRenderer::metal, AngleDevice::hardware})
              .compare("metal/hardware") == 0);
    CHECK(ogplay::gles::AngleBackendName(
              {AngleRenderer::vulkan, AngleDevice::swiftshader})
              .compare("vulkan/swiftshader") == 0);

    const auto invalid_platform = [] {
        static_cast<void>(ogplay::gles::AngleBackendCandidates(
            static_cast<AngleHostPlatform>(99)));
    };
    const auto invalid_device = [] {
        static_cast<void>(ogplay::gles::AngleBackendName(
            {AngleRenderer::metal, AngleDevice::swiftshader}));
    };
    const auto unknown_device = [] {
        static_cast<void>(ogplay::gles::AngleBackendName(
            {AngleRenderer::vulkan, static_cast<AngleDevice>(99)}));
    };
    CHECK_THROWS_AS(invalid_platform(), std::invalid_argument);
    CHECK_THROWS_AS(invalid_device(), std::invalid_argument);
    CHECK_THROWS_AS(unknown_device(), std::invalid_argument);
}

TEST_CASE("GPU selection rejects DXGI identities for incompatible backends") {
    using namespace ogplay::gles;
    CHECK_THROWS_AS(static_cast<void>(AngleBackendName({AngleRenderer::vulkan, AngleDevice::swiftshader, 1})),
                    std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(AngleBackendName({AngleRenderer::metal, AngleDevice::hardware, 1})),
                    std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(AngleBackendName({AngleRenderer::d3d11, AngleDevice::hardware, 0})),
                    std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(AngleBackendName({AngleRenderer::d3d11, AngleDevice::swiftshader, 1})),
                    std::invalid_argument);
    CHECK(AngleBackendName({AngleRenderer::d3d11, AngleDevice::hardware, 1}) == "d3d11/hardware");
    CHECK_THROWS_AS(ogplay::hal::GpuPreferenceName(static_cast<ogplay::hal::GpuPreference>(99)), std::invalid_argument);
}

TEST_CASE("GPU present Linux Vulkan requires the session display and honors headless requests") {
    using namespace ogplay::gles;
    int display{};
    for (auto platform : {AngleNativePlatform::x11, AngleNativePlatform::wayland}) {
        for (auto device : {AngleDevice::hardware, AngleDevice::swiftshader}) {
            AngleBackend backend{AngleRenderer::vulkan, device, {}, platform};
            CHECK(ResolveEglDisplayMode(backend, EglDisplayMode::window) == EglDisplayMode::headless);
            backend.native_display = &display;
            CHECK(ResolveEglDisplayMode(backend, EglDisplayMode::window) == EglDisplayMode::window);
            CHECK(ResolveEglDisplayMode(backend, EglDisplayMode::headless) == EglDisplayMode::headless);
        }
    }
}

TEST_CASE("GPU present native platform injection enables Windows Vulkan only for hardware windows") {
    using namespace ogplay::gles;
    const AngleBackend vulkan{AngleRenderer::vulkan, AngleDevice::hardware, 1, AngleNativePlatform::win32};
    CHECK(ResolveEglDisplayMode(vulkan, EglDisplayMode::window) == EglDisplayMode::window);
    CHECK(ResolveEglDisplayMode(vulkan, EglDisplayMode::headless) == EglDisplayMode::headless);
    CHECK(ResolveEglDisplayMode({AngleRenderer::vulkan, AngleDevice::swiftshader, {}, AngleNativePlatform::win32},
                                EglDisplayMode::window) == EglDisplayMode::headless);
    CHECK(ResolveEglDisplayMode({AngleRenderer::d3d11, AngleDevice::hardware, {}, AngleNativePlatform::win32},
                                EglDisplayMode::window) == EglDisplayMode::window);
    CHECK(ResolveEglDisplayMode({AngleRenderer::vulkan, AngleDevice::hardware, {}, AngleNativePlatform::android},
                                EglDisplayMode::window) == EglDisplayMode::window);
    CHECK(ResolveEglDisplayMode({AngleRenderer::vulkan, AngleDevice::hardware}, EglDisplayMode::window) ==
          EglDisplayMode::headless);
    CHECK(ResolveEglDisplayMode({AngleRenderer::d3d11, AngleDevice::hardware, {}, AngleNativePlatform::win32},
                                EglDisplayMode::headless) == EglDisplayMode::headless);
}

#if defined(_WIN32)
TEST_CASE("GPU selection Windows policies preserve actual adapter identity across contexts") {
    using namespace ogplay::hal;
    using namespace ogplay::gles;
    const auto high = EnumerateHostGpuAdapters(GpuPreference::high_performance);
    REQUIRE_FALSE(high.empty());
    CHECK(SelectHostGpuAdapter(GpuPreference::high_performance) == high.front());
    for (const auto preference :
         {GpuPreference::high_performance, GpuPreference::low_power, GpuPreference::system_default}) {
        const auto selected = SelectHostGpuAdapter(preference);
        REQUIRE(selected);
        INFO(GpuPreferenceName(preference));
        INFO(selected->name);
        CHECK(selected->luid != 0);
    }
    auto renderer = AngleRenderer::d3d11;
    SUBCASE("D3D11") {}
    SUBCASE("Vulkan") {
        renderer = AngleRenderer::vulkan;
    }
    bool verified = false;
    for (const auto& adapter : high) {
        INFO(adapter.name);
        INFO(adapter.luid);
        const AngleBackend backend{renderer, AngleDevice::hardware, adapter.luid, AngleNativePlatform::win32};
        if (renderer == AngleRenderer::vulkan && !HostVulkanAdapterId(adapter.luid)) {
            CHECK_THROWS_WITH_AS(EglDisplayResources::Create(backend), doctest::Contains("adapter mismatch"),
                                 std::runtime_error);
            continue;
        }
        auto display = EglDisplayResources::Create(backend);
        verified = true;
        REQUIRE(display->Info().host_device);
        CHECK(display->Info().host_device->luid == adapter.luid);
        CHECK(display->Info().host_device->name == adapter.name);
        auto frame = AngleFrame::CreateContext(display, 2);
        auto pixels = EglSurfaceResources::Create(display, 8, 4);
        frame.BindSurfaces(pixels, pixels);
        REQUIRE(frame.HostDevice());
        CHECK(frame.HostDevice()->luid == adapter.luid);
        frame.ClearColor(0, 1, 0, 1);
        frame.Clear(0x4000);
        const auto rgba = frame.ReadRgba8();
        REQUIRE(rgba.size() == 8 * 4 * 4);
        CHECK(rgba[0] == 0);
        CHECK(rgba[1] == 255);
        // Collector-style shared context creation must retain the same display/device.
        auto shared = std::async(std::launch::async, [&] {
            auto collector = AngleFrame::CreatePbuffer(backend, 1, 1, 2, ogplay::gles::AngleFrame::ShareContext(frame));
            if (collector.NativeDisplay() != frame.NativeDisplay() || !collector.HostDevice() ||
                collector.HostDevice()->luid != adapter.luid)
                throw std::runtime_error("collector selected a different GPU");
        });
        CHECK_NOTHROW(shared.get());
    }
    CHECK(verified);
}

TEST_CASE("GPU selection Windows refuses ANGLE silent fallback for an absent adapter") {
    using namespace ogplay::gles;
    // ANGLE accepts a nonexistent LUID and selects its default device; OGPlay
    // must detect that mismatch and retire the initialized display.
    AngleBackend missing{AngleRenderer::d3d11, AngleDevice::hardware, ~std::uint64_t{0}};
    SUBCASE("D3D11") {}
    SUBCASE("Vulkan") {
        missing.renderer = AngleRenderer::vulkan;
    }
    CHECK_THROWS_WITH_AS(EglDisplayResources::Create(missing), doctest::Contains("adapter mismatch"),
                         std::runtime_error);
}
#endif
