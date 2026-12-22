#include "ogplay/runtime/boundary/direct_presentation.h"
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include "ogplay/hal/clock.h"
#include "ogplay/frontend/run_apk_progress.h"
#include <future>
#include "ogplay/runtime/vfs/vfs.h"
#include <unordered_map>
#include <utility>
#include <vector>

#include "ogplay/cpu/interpreter.h"
#include "ogplay/cpu/dynarmic.h"
#include "ogplay/base/logger.h"
#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/gles_transfer_state.h"
#include "ogplay/memory/bus.h"
#include "ogplay/loader/link_namespace.h"
#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "ogplay/video/video_player.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/modules/gles1/gles1_dispatch.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/modules/gles1/gles1_query.h"
#include "runtime/boundary/modules/gles1/gles1_support.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/services/graphics_dispatch.h"
#include "runtime/boundary/services/frame_service.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"

#include "android_boundary_fixture.h"

using namespace ogplay::test::android_boundary;

TEST_CASE("composed frame recycling survives display rotation and late returns") {
    BoundaryFixture fixture;
    auto pixels = std::make_shared<ogplay::video::VideoFrame>();
    pixels->width = 3U;
    pixels->height = 4U;
    pixels->rgba8.assign(48U, 17U);
    fixture.boundary.PublishSharedFrame(pixels);
    REQUIRE(fixture.boundary.TakeLatestFrame());
    fixture.boundary.PublishBlankFrame(255U);
    auto portrait = fixture.boundary.TakeLatestFrame();
    REQUIRE(portrait);
    CHECK(portrait->width == 3U);
    CHECK(portrait->height == 4U);
    const auto* storage = portrait->rgba8.data();
    // A prior orientation can be returned after a new frame has been published.
    pixels = std::make_shared<ogplay::video::VideoFrame>();
    pixels->width = 4U;
    pixels->height = 3U;
    pixels->rgba8.assign(48U, 31U);
    fixture.boundary.PublishSharedFrame(pixels);
    CHECK_NOTHROW(fixture.boundary.RecycleFrame(std::move(*portrait)));
    fixture.boundary.PublishBlankFrame(0U);
    auto landscape = fixture.boundary.TakeLatestFrame();
    REQUIRE(landscape);
    CHECK(landscape->width == 4U);
    CHECK(landscape->height == 3U);
    CHECK(landscape->rgba8.data() == storage);
    CHECK(landscape->rgba8 == std::vector<std::uint8_t>(48U, 0U));
    landscape->rgba8.pop_back();
    CHECK_THROWS_AS(fixture.boundary.RecycleFrame(std::move(*landscape)), std::invalid_argument);
}

TEST_CASE("Android boundary supersamples without changing guest surface size") {
    CHECK_THROWS_AS(BoundaryFixture(0), std::invalid_argument);
    CHECK_THROWS_AS(BoundaryFixture(5), std::invalid_argument);
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;

    BoundaryFixture fixture(2);
    PrepareNativeEgl(fixture);
    CHECK(fixture.Call("libEGL.so", "eglMakeCurrent", {1, 3, 3, 4}) == 1);
    CHECK(fixture.Call("libEGL.so", "eglQuerySurface", {1, 3, 0x3057U, fixture.output.Value()}) == 1);
    CHECK(fixture.bus.Read32(fixture.output) == 4);
    CHECK(fixture.Call("libEGL.so", "eglQuerySurface", {1, 3, 0x3056U, fixture.output.Value()}) == 1);
    CHECK(fixture.bus.Read32(fixture.output) == 3);

    const auto targets = fixture.boundary.RenderTargets();
    REQUIRE(targets.size() == 1);
    CHECK(targets[0].width == 8);
    CHECK(targets[0].height == 6);

    static_cast<void>(fixture.Call("libGLESv2.so", "glViewport", {0, 0, 4, 3}));
    CHECK_THROWS_AS(fixture.Call("libGLESv2.so", "glViewport", {0x40000000U, 0, 4, 3}), std::overflow_error);
    static_cast<void>(fixture.Call("libGLESv2.so", "glClearColor",
                                   {std::bit_cast<std::uint32_t>(0.125F), std::bit_cast<std::uint32_t>(0.25F),
                                    std::bit_cast<std::uint32_t>(0.5F), std::bit_cast<std::uint32_t>(1.0F)}));
    static_cast<void>(fixture.Call("libGLESv2.so", "glClear", {0x00004000U}));
    CHECK(fixture.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1);
    const auto frame = fixture.boundary.TakeLatestFrame();
    REQUIRE(frame.has_value());
    CHECK(frame->width == 4);
    CHECK(frame->height == 3);
    CHECK(frame->rgba8.size() == 4U * 3U * 4U);
    CHECK(frame->rgba8[0] == doctest::Approx(32).epsilon(0.02));
    CHECK(frame->rgba8[1] == doctest::Approx(64).epsilon(0.02));
    CHECK(frame->rgba8[2] == doctest::Approx(128).epsilon(0.02));
    CHECK(fixture.Call("libEGL.so", "eglTerminate", {1}) == 1);
}

TEST_CASE("opaque video readback filter preserves GL drawing and resumes fresh base frames") {
    BoundaryFixture fixture;
    fixture.boundary.OpenManagedSurface();
    fixture.boundary.SetFrameReadbackFilter({nullptr, +[](void*) { return true; }});
    CHECK(fixture.Call("libGLESv2.so", "glClearColor",
                       {std::bit_cast<std::uint32_t>(1.0F), 0U, 0U, std::bit_cast<std::uint32_t>(1.0F)}) == 0U);
    CHECK(fixture.Call("libGLESv2.so", "glClear", {0x00004000U}) == 0U);
    fixture.boundary.PresentManagedSurface();
    CHECK_FALSE(fixture.boundary.TakeLatestFrame().has_value());
    CHECK(fixture.boundary.Stats().clears == 1U);
    fixture.boundary.SetFrameReadbackFilter({nullptr, +[](void*) { return false; }});
    fixture.boundary.PresentManagedSurface();
    const auto frame = fixture.boundary.TakeLatestFrame();
    REQUIRE(frame.has_value());
    CHECK(frame->rgba8[0] == 255U);
    CHECK(frame->rgba8[1] == 0U);
    CHECK(frame->sequence == 1U);
    fixture.boundary.SetFrameReadbackFilter({});
    fixture.boundary.CloseManagedSurface();
}

TEST_CASE("async window presentation warms once drains final frame and retires old GPU jobs") {
    BoundaryFixture fixture(1, nullptr, {}, true, {}, true);
    REQUIRE(fixture.Call("libEGL.so", "eglInitialize", {1U}) == 1U);
    REQUIRE(fixture.Call("libEGL.so", "eglCreateWindowSurface", {1U, 2U, 1U, 0U}) == 3U);
    fixture.bus.Write32(fixture.output, 0x3098U, 1U);
    fixture.bus.Write32(fixture.output.Add(4U), 2U, 1U);
    fixture.bus.Write32(fixture.output.Add(8U), 0x3038U, 1U);
    REQUIRE(fixture.Call("libEGL.so", "eglCreateContext", {1U, 2U, 0U, fixture.output.Value()}) == 4U);
    REQUIRE(fixture.Call("libEGL.so", "eglMakeCurrent", {1, 3, 3, 4}) == 1U);
    const auto clear = [&](float r, float g, float b) {
        CHECK(fixture.Call("libGLESv2.so", "glClearColor",
                           {std::bit_cast<std::uint32_t>(r), std::bit_cast<std::uint32_t>(g),
                            std::bit_cast<std::uint32_t>(b), std::bit_cast<std::uint32_t>(1.0F)}) == 0U);
        CHECK(fixture.Call("libGLESv2.so", "glClear", {0x4000U}) == 0U);
    };
    clear(1, 0, 0);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    const auto first = fixture.boundary.TakeLatestFrame();
    REQUIRE(first.has_value());
    CHECK(first->sequence == 1U);
    CHECK(first->rgba8[0] == 255U);
    CHECK_FALSE(fixture.boundary.TakeLatestFrame().has_value());
    clear(0, 1, 0);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    fixture.bus.Write32(fixture.stack, 0x1908U, 1U);
    fixture.bus.Write32(fixture.stack.Add(4U), 0x1401U, 1U);
    fixture.bus.Write32(fixture.stack.Add(8U), fixture.output.Value(), 1U);
    REQUIRE(fixture.Call("libGLESv2.so", "glReadPixels", {0, 0, 1, 1}) == 0U);
    CHECK(fixture.bus.Read8(fixture.output, 1U) == 0U);
    CHECK(fixture.bus.Read8(fixture.output.Add(1U), 1U) == 255U);
    CHECK(fixture.bus.Read8(fixture.output.Add(2U), 1U) == 0U);
    std::optional<ogplay::runtime::AndroidBoundaryFrame> last;
    const auto deadline = ogplay::hal::Clock::SteadyTimestampNs() + 3'000'000'000ULL;
    // No next swap: an idle/WHEN_DIRTY producer must still deliver its last frame.
    ogplay::frontend::PresentCappedFramesUntil(
        16'666'667, deadline, ogplay::hal::Clock::SteadyTimestampNs, [&] { last = fixture.boundary.TakeLatestFrame(); },
        [&] { return !last; }, [](std::uint64_t ns) { ogplay::hal::WaitHostEvents(ns, true); });
    REQUIRE(last.has_value());
    CHECK(last->sequence == 2U);
    CHECK(last->rgba8[0] == 0U);
    CHECK(last->rgba8[1] == 255U);
    clear(0, 0, 1);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    fixture.boundary.PublishSoftwareFrame(std::vector<std::uint8_t>(4U * 3U * 4U, 77));
    auto software = fixture.boundary.TakeLatestFrame();
    REQUIRE(software.has_value());
    CHECK(software->rgba8 == std::vector<std::uint8_t>(48U, 77U));
    CHECK_FALSE(fixture.boundary.TakeLatestFrame().has_value());

    const auto* storage = software->rgba8.data();
    const auto software_sequence = software->sequence;
    fixture.boundary.RecycleFrame(std::move(*software));
    fixture.boundary.PublishBlankFrame(0U);
    fixture.boundary.PublishBlankFrame(255U);
    const auto blank = fixture.boundary.TakeLatestFrame();
    REQUIRE(blank);
    CHECK(blank->sequence == software_sequence + 2U);
    CHECK(blank->rgba8.data() == storage);
    for (std::size_t i = 0; i < blank->rgba8.size(); ++i)
        CHECK(blank->rgba8[i] == (i % 4U == 3U ? 255U : 0U));
    CHECK_FALSE(fixture.boundary.TakeLatestFrame().has_value());
    clear(1, 0, 0);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    const auto restarted = fixture.boundary.TakeLatestFrame();
    REQUIRE(restarted.has_value());
    CHECK(restarted->rgba8[0] == 255U);
    clear(0, 0, 1);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    fixture.boundary.PublishBlankFrame(0U);
    const auto transparent = fixture.boundary.TakeLatestFrame();
    REQUIRE(transparent);
    CHECK(transparent->rgba8 == std::vector<std::uint8_t>(48U, 0U));
    CHECK_FALSE(fixture.boundary.TakeLatestFrame().has_value());

    // Warm a new collector and leave work pending before a context switch.
    clear(1, 0, 0);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    REQUIRE(fixture.boundary.TakeLatestFrame());
    clear(0, 0, 1);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    fixture.bus.Write32(fixture.output, 0x3098U, 1U);
    fixture.bus.Write32(fixture.output.Add(4U), 2U, 1U);
    fixture.bus.Write32(fixture.output.Add(8U), 0x3038U, 1U);
    const auto other_context = fixture.Call("libEGL.so", "eglCreateContext", {1U, 2U, 4U, fixture.output.Value()});
    REQUIRE(other_context != 0U);
    REQUIRE(fixture.Call("libEGL.so", "eglMakeCurrent", {1U, 3U, 3U, other_context}) == 1U);
    clear(0, 1, 0);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1U, 3U}) == 1U);
    const auto switched = fixture.boundary.TakeLatestFrame();
    REQUIRE(switched.has_value());
    CHECK(switched->rgba8[0] == 0U);
    CHECK(switched->rgba8[1] == 255U);
    CHECK_FALSE(fixture.boundary.TakeLatestFrame().has_value());
    CHECK(fixture.Call("libEGL.so", "eglMakeCurrent", {1, 0, 0, 0}) == 1U);
}

TEST_CASE("frame-rate cap holds guest window swaps to the period but not managed swaps") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    constexpr std::uint64_t kPeriodNs = 40'000'000U;
    BoundaryFixture fixture(1, nullptr, {}, true, {}, false, ogplay::gles::CompressedTextureFamily::all, kPeriodNs);
    PrepareNativeEgl(fixture);
    REQUIRE(fixture.Call("libEGL.so", "eglMakeCurrent", {1, 3, 3, 4}) == 1U);
    const auto now = [] { return ogplay::hal::Clock::SteadyTimestampNs(); };
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1U);
    const auto first = now();
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1U);
    REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1U);
    // Swaps from guest code are released one period apart, each after its frame is published.
    CHECK(now() - first >= 2U * kPeriodNs - 2'000'000U);
    CHECK(fixture.boundary.TakeLatestFrame().has_value());
    // Managed facades swap once per paced lifecycle frame and are not held a second time.
    const auto managed = now();
    for (int swap = 0; swap < 3; ++swap)
        REQUIRE(fixture.boundary.InvokeManagedEgl("eglSwapBuffers", std::array{1U, 3U}, 1U) == 1U);
    CHECK(now() - managed < kPeriodNs);
}

TEST_CASE("guest window swaps offer pacing to the session before the frame-rate cap") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    constexpr std::uint64_t kPeriodNs = 40'000'000U;
    BoundaryFixture fixture(1, nullptr, {}, true, {}, false, ogplay::gles::CompressedTextureFamily::all, kPeriodNs);

    struct Pacing {
        BoundaryFixture& fixture;
        std::vector<std::uint32_t> surfaces;
        std::vector<std::future<void>> others{};
        bool handled{true};
        bool unlocked{true};
    } pacing{fixture, {}};

    fixture.boundary.SetSurfaceHooks(
        {.owner = &pacing, .pace_swap = +[](void* owner, const std::uint32_t surface) {
             auto& state = *static_cast<Pacing*>(owner);
             state.surfaces.push_back(surface);
             // Another thread must be able to use EGL and the window while this swap waits.
             state.others.push_back(std::async(std::launch::async, [&state] {
                 static_cast<void>(
                     state.fixture.boundary.InvokeManagedEgl("eglDestroyContext", std::array{0U, 0U}, 2U));
                 state.fixture.boundary.UpdateSurfaceWindow({ogplay::memory::GuestAddress{0x1234}, 2, 2});
             }));
             state.unlocked =
                 state.unlocked && state.others.back().wait_for(std::chrono::seconds(2)) == std::future_status::ready;
             return state.handled;
         }});
    PrepareNativeEgl(fixture);
    REQUIRE(fixture.Call("libEGL.so", "eglMakeCurrent", {1, 3, 3, 4}) == 1U);
    const auto now = [] { return ogplay::hal::Clock::SteadyTimestampNs(); };
    const auto swap = [&](unsigned count) {
        const auto begin = now();
        for (unsigned i = 0; i < count; ++i)
            REQUIRE(fixture.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1U);
        return now() - begin;
    };
    swap(4);
    CHECK(pacing.surfaces == std::vector<std::uint32_t>(4, 3U));
    CHECK(pacing.unlocked);
    // A handled swap is not held a second time, so the cap has not started counting yet.
    pacing.handled = false;
    swap(1);
    CHECK(swap(2) >= 2U * kPeriodNs - 2'000'000U);
    CHECK(pacing.surfaces.size() == 7U);
    // Managed facades pace themselves, and a failed swap publishes no frame to pace.
    REQUIRE(fixture.boundary.InvokeManagedEgl("eglSwapBuffers", std::array{1U, 3U}, 1U) == 1U);
    CHECK(fixture.Call("libEGL.so", "eglSwapBuffers", {1, 99}) == 0U);
    const auto pbuffer = fixture.Call("libEGL.so", "eglCreatePbufferSurface", {1, 2, 0});
    if (pbuffer != 0U && fixture.Call("libEGL.so", "eglMakeCurrent", {1, pbuffer, pbuffer, 4}) == 1U)
        CHECK(fixture.Call("libEGL.so", "eglSwapBuffers", {1, pbuffer}) == 1U);
    CHECK(pacing.surfaces.size() == 7U);
    fixture.boundary.SetSurfaceHooks({});
    CHECK(fixture.Call("libEGL.so", "eglMakeCurrent", {1, 0, 0, 0}) == 1U);
}

TEST_CASE("API19 NDK window CPU lock publishes packed pixels and excludes EGL") {
    using namespace ogplay;
    BoundaryFixture f;
    const memory::GuestAddress identity{0x1234};
    std::shared_ptr<video::VideoFrame> frame;
    f.boundary.SetSurfaceHooks({
        &frame,
        +[](void*, std::uint64_t, memory::GuestAddress, runtime::SurfaceJavaReference) {
            return memory::GuestAddress{};
        },
        +[](void* owner, memory::GuestAddress target, std::shared_ptr<video::VideoFrame> pixels) {
            CHECK(target == memory::GuestAddress{0x1234});
            *static_cast<std::shared_ptr<video::VideoFrame>*>(owner) = std::move(pixels);
        },
    });
    f.boundary.UpdateSurfaceWindow({identity, 2, 1});
    const auto window = f.boundary.AcquireSurfaceWindow({identity, 2, 1}).Value();
    const auto dirty = f.output.Add(44);
    const auto lock = [&] {
        return f.Call("libandroid.so", "ANativeWindow_lock", {window, f.output.Value(), dirty.Value()});
    };
    const auto post = [&] { return f.Call("libandroid.so", "ANativeWindow_unlockAndPost", {window}); };
    REQUIRE(f.Call("libEGL.so", "eglInitialize", {1}) == 1);
    const auto surface = f.Call("libEGL.so", "eglCreateWindowSurface", {1, 2, identity.Value(), 0});
    REQUIRE(surface);
    CHECK(lock() == static_cast<std::uint32_t>(-22));
    REQUIRE(f.Call("libEGL.so", "eglDestroySurface", {1, surface}) == 1);
    CHECK(post() == static_cast<std::uint32_t>(-38));
    CHECK_THROWS(f.Call("libandroid.so", "ANativeWindow_lock", {window, 0, dirty.Value()}));
    CHECK_THROWS(f.Call("libandroid.so", "ANativeWindow_lock", {window, f.output.Value(), 1}));
    REQUIRE(lock() == 0);
    CHECK(lock() == static_cast<std::uint32_t>(-38));
    CHECK(f.bus.Read32(f.output) == 2);
    CHECK(f.bus.Read32(f.output.Add(4)) == 1);
    CHECK(f.bus.Read32(f.output.Add(8)) == 2);
    CHECK(f.bus.Read32(f.output.Add(12)) == 1);
    for (std::uint64_t i = 5; i < 11; ++i)
        CHECK(f.bus.Read32(f.output.Add(i * 4)) == 0);
    CHECK(f.bus.Read32(dirty) == 0);
    CHECK(f.bus.Read32(dirty.Add(4)) == 0);
    CHECK(f.bus.Read32(dirty.Add(8)) == 2);
    CHECK(f.bus.Read32(dirty.Add(12)) == 1);
    const memory::GuestAddress rgba{f.bus.Read32(f.output.Add(16))};
    constexpr std::array<std::uint8_t, 8> rgba_bytes{1, 2, 3, 4, 5, 6, 7, 8};
    f.memory.Write(rgba, std::as_bytes(std::span(rgba_bytes)));
    REQUIRE(post() == 0);
    REQUIRE(frame);
    CHECK(frame->width == 2);
    CHECK(frame->height == 1);
    CHECK(frame->rgba8 == std::vector<std::uint8_t>(rgba_bytes.begin(), rgba_bytes.end()));
    REQUIRE(lock() == 0);
    CHECK(f.bus.Read32(f.output.Add(16)) == rgba.Value());
    REQUIRE(post() == 0);
    // CPU ownership persists after posting, and applies to aliases of the holder.
    CHECK(f.Call("libEGL.so", "eglCreateWindowSurface", {1, 2, identity.Value(), 0}) == 0);
    CHECK(f.Call("libEGL.so", "eglGetError") == 0x3003);
    CHECK(f.Call("libandroid.so", "ANativeWindow_setBuffersGeometry", {window, 0, 0, 3}) ==
          static_cast<std::uint32_t>(-22));
    REQUIRE(f.Call("libandroid.so", "ANativeWindow_setBuffersGeometry", {window, 2, 1, 2}) == 0);
    REQUIRE(lock() == 0);
    CHECK(f.bus.Read32(f.output.Add(12)) == 2);
    f.memory.Write(memory::GuestAddress{f.bus.Read32(f.output.Add(16))}, std::as_bytes(std::span(rgba_bytes)));
    REQUIRE(post() == 0);
    CHECK(frame->rgba8 == std::vector<std::uint8_t>{1, 2, 3, 255, 5, 6, 7, 255});
    REQUIRE(f.Call("libandroid.so", "ANativeWindow_setBuffersGeometry", {window, 2, 1, 4}) == 0);
    REQUIRE(lock() == 0);
    CHECK(f.bus.Read32(f.output.Add(12)) == 4);
    const memory::GuestAddress rgb565{f.bus.Read32(f.output.Add(16))};
    f.memory.Write(rgb565, std::array{std::byte{0}, std::byte{0xf8}, std::byte{0xff}, std::byte{0x07}});
    REQUIRE(post() == 0);
    CHECK(frame->rgba8 == std::vector<std::uint8_t>{255, 0, 0, 255, 0, 255, 255, 255});
    REQUIRE(lock() == 0);
    f.boundary.RetireSurfaceWindow(identity);
    CHECK_THROWS(static_cast<void>(f.bus.Read32(rgb565)));
    CHECK(post() == static_cast<std::uint32_t>(-38));
    f.Call("libandroid.so", "ANativeWindow_release", {window});
    CHECK_THROWS(post());
}

namespace {
// Tests of the ownership states hand over on the first certified swap.
const ogplay::runtime::DirectPresentation::Handoff kImmediateHandoff{.steady_swaps = 1};
}  // namespace

TEST_CASE("GPU present keeps a lone splash on the CPU path until the producer swaps steadily") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    std::uint64_t now = 1'000'000'000;
    unsigned calls{};
    runtime::DirectPresentation direct(window, logger,
                                       [&](const auto&, const auto&, const auto&) {
                                           ++calls;
                                           return true;
                                       },
                                       {}, {.now = [&] { return now; }});
    const auto swap = [&](std::uint64_t scene, std::uint64_t gap_ms) {
        now += gap_ms * 1'000'000;
        return direct.TryPresent({}, {}, scene, 1, 1);
    };
    // The splash, then the first frames after a long load.
    CHECK_FALSE(swap(1, 0));
    now += 6'000'000'000;
    CHECK_FALSE(direct.ReclaimStalledHandoff());
    CHECK_FALSE(direct.OwnsWindow());
    CHECK_FALSE(swap(1, 0));
    CHECK_FALSE(swap(1, 100));
    // A changed scene, an uncertified composition and a slow producer start over.
    CHECK_FALSE(swap(2, 16));
    CHECK_FALSE(swap(2, 16));
    CHECK_FALSE(swap(0, 16));
    CHECK_FALSE(swap(2, 16));
    CHECK_FALSE(swap(2, 16));
    CHECK_FALSE(swap(2, 101));
    CHECK_FALSE(swap(2, 16));
    CHECK_FALSE(window->Requested());
    CHECK(calls == 0);
    CHECK(swap(2, 16));
    CHECK(calls == 1);
    // A stall after the first GPU frame leaves that picture on the window.
    now += 6'000'000'000;
    CHECK_FALSE(direct.ReclaimStalledHandoff());
    CHECK(direct.OwnsWindow());
}

TEST_CASE("GPU present returns the window when the producer stalls before its first GPU frame") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    std::uint64_t now = 1'000'000'000;
    bool ready = false;
    unsigned retired{};
    runtime::DirectPresentation direct(
        window, logger, [&](const auto&, const auto&, const auto&) { return ready; }, [&] { ++retired; },
        {.now = [&] { return now; }});
    const auto swaps = [&](unsigned count) {
        bool presented = false;
        while (count--) {
            now += 16'000'000;
            presented = direct.TryPresent({}, {}, 1, 1, 1);
        }
        return presented;
    };
    CHECK_FALSE(swaps(3));
    REQUIRE(window->Requested());
    now += 250'000'000;
    CHECK_FALSE(direct.ReclaimStalledHandoff());
    // A slow native target alone is not a stall: the producer is still swapping.
    CHECK_FALSE(swaps(20));
    CHECK_FALSE(direct.ReclaimStalledHandoff());
    now += 251'000'000;
    CHECK(direct.ReclaimStalledHandoff());
    CHECK(retired == 1);
    CHECK_FALSE(window->Requested());
    CHECK(direct.OwnsWindow());
    CHECK_FALSE(direct.NeedsCpuFrame());
    CHECK_FALSE(direct.ReclaimStalledHandoff());
    window->Reclaimed();
    CHECK_FALSE(direct.OwnsWindow());
    // The next attempt needs a longer run; a GPU frame restores the normal one.
    ready = true;
    CHECK_FALSE(swaps(11));
    CHECK(swaps(1));
    CHECK_FALSE(direct.TryPresent({}, {}, 0, 1, 1));
    direct.CpuFrameReady();
    window->Reclaimed();
    CHECK_FALSE(swaps(2));
    ready = false;
    CHECK_FALSE(swaps(1));
    REQUIRE(window->Requested());
    // A CPU consumer that arrives mid-handoff waits for a frame a stalled producer never sends.
    direct.SetConsumer("background_or_suspended");
    REQUIRE(direct.NeedsCpuFrame());
    now += 251'000'000;
    CHECK(direct.ReclaimStalledHandoff());
    CHECK(retired == 3);
    window->Reclaimed();
    CHECK_FALSE(direct.OwnsWindow());
}

TEST_CASE("GPU present switches only after success and a fresh CPU frame") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    bool success = false;
    unsigned calls{};
    runtime::DirectPresentation direct(
        window, logger,
        [&](const auto&, const auto&, const auto&) {
            ++calls;
            return success;
        },
        {}, kImmediateHandoff);
    CHECK_FALSE(direct.TryPresent({}, {}, 0, 1, 1));
    CHECK_FALSE(window->Requested());
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 2));
    direct.SetConsumer("mcp_session");
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
    CHECK(calls == 0);
    direct.SetConsumer({});
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
    CHECK(direct.Presented() == 0);
    success = true;
    CHECK(direct.TryPresent({}, {}, 1, 1, 1));
    CHECK(direct.Presented() == 1);
    CHECK(direct.OwnsWindow());
    CHECK_FALSE(direct.NeedsCpuFrame());
    CHECK_FALSE(direct.TryPresent({}, {}, 2, 1, 1));
    CHECK(direct.NeedsCpuFrame());
    CHECK(direct.OwnsWindow());
    direct.CpuFrameReady();
    CHECK(direct.OwnsWindow());
    CHECK(window->Returning());
    window->Reclaimed();
    CHECK(direct.TryPresent({}, {}, 2, 2, 1));
    direct.SetConsumer("control_hints");
    CHECK_FALSE(direct.TryPresent({}, {}, 2, 2, 1));
    direct.SetConsumer({});
    CHECK_FALSE(direct.TryPresent({}, {}, 2, 2, 1));
    CHECK(direct.NeedsCpuFrame());
    direct.CpuFrameReady();
    window->Reclaimed();
    CHECK(direct.TryPresent({}, {}, 2, 2, 1));
}

TEST_CASE("GPU present returns the window when its EGL producer retires without another swap") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    bool ready = false;
    unsigned retired{};
    runtime::DirectPresentation direct(
        window, logger, [&](const auto&, const auto&, const auto&) { return ready; }, [&] { ++retired; },
        kImmediateHandoff);
    auto display = gles::EglDisplayResources::Create({kNativeRenderer, gles::AngleDevice::hardware});
    auto producer = gles::EglSurfaceResources::Create(display, 4, 2);
    auto other = gles::EglSurfaceResources::Create(display, 4, 2);
    // The UI handoff is still pending when the Activity's surface goes away.
    CHECK_FALSE(direct.TryPresent(display, producer, 1, 1, 1));
    REQUIRE(window->Requested());
    REQUIRE(direct.OwnsWindow());
    direct.ProducerRetired(other);
    CHECK(direct.OwnsWindow());
    CHECK(retired == 0);
    direct.ProducerRetired(producer);
    CHECK(retired == 1);
    CHECK_FALSE(window->Requested());
    CHECK(window->Returning());
    window->Reclaimed();
    CHECK_FALSE(direct.OwnsWindow());
    // A presenting producer returns the same way, and a later producer may certify again.
    ready = true;
    CHECK(direct.TryPresent(display, other, 2, 2, 1));
    direct.ProducerRetired(other);
    CHECK(retired == 2);
    window->Reclaimed();
    CHECK_FALSE(direct.OwnsWindow());
    direct.ProducerRetired(other);
    CHECK(retired == 2);
}

TEST_CASE("GPU present UI preparation failure waits for a CPU frame and latches until recertification") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    bool ready = false;
    runtime::DirectPresentation direct(
        window, logger, [&](const auto&, const auto&, const auto&) { return ready; }, {}, kImmediateHandoff);
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
    REQUIRE(window->Requested());
    window->FailPreparation(std::make_exception_ptr(std::runtime_error("HWND setup failed")));
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
    REQUIRE(direct.NeedsCpuFrame());
    CHECK_FALSE(window->Returning());
    const auto transitions = logger.Snapshot({}, "runtime.present.transition");
    REQUIRE_FALSE(transitions.empty());
    CHECK(logger.RenderText(transitions.back()).find("HWND setup failed") != std::string::npos);
    direct.CpuFrameReady();
    CHECK(window->Returning());
    window->Reclaimed();
    ready = true;
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
    CHECK_FALSE(window->Requested());
    CHECK(direct.TryPresent({}, {}, 2, 1, 1));
}

TEST_CASE("GPU present UI can query and update consumers during GL retirement") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    std::promise<void> retiring, serviced;
    auto entered = retiring.get_future();
    auto reply = serviced.get_future();
    bool responsive = false;
    runtime::DirectPresentation direct(
        window, logger, [](const auto&, const auto&, const auto&) { return true; },
        [&] {
            // Model a synchronous DXGI message, with a timeout so a lock regression fails instead of hanging.
            retiring.set_value();
            responsive = reply.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        },
        kImmediateHandoff);
    REQUIRE(direct.TryPresent({}, {}, 1, 1, 1));
    direct.SetConsumer("capture");
    auto gl = std::async(std::launch::async, [&] { direct.CpuFrameReady(); });
    REQUIRE(entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(direct.OwnsWindow());
    direct.SetConsumer("suspended");
    CHECK_FALSE(window->Returning());
    serviced.set_value();
    gl.get();
    CHECK(responsive);
    CHECK(window->Returning());
    window->Reclaimed();
    CHECK_FALSE(direct.OwnsWindow());
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
}

TEST_CASE("GPU present stale consumer generation never suppresses readback") {
    using namespace ogplay;
    auto window = std::make_shared<hal::NativeWindow>();
    base::Logger logger;
    runtime::DirectPresentation* owner{};
    runtime::DirectPresentation direct(
        window, logger,
        [&](const auto&, const auto&, const auto&) {
            owner->SetConsumer("diagnostic_frames");
            return true;
        },
        {}, kImmediateHandoff);
    owner = &direct;
    CHECK_FALSE(direct.TryPresent({}, {}, 1, 1, 1));
    CHECK(direct.Presented() == 1);
    CHECK(direct.NeedsCpuFrame());
}

TEST_CASE("GPU present discards idle CPU storage while keeping leases and fresh fallback frames valid") {
    using namespace ogplay;
    const auto layout = gles::MakeSupersampleLayout(3, 2, 1);
    runtime::FrameService frames(layout, {}, false, {});
    auto pixels = std::make_shared<video::VideoFrame>();
    pixels->width = 3;
    pixels->height = 2;
    pixels->rgba8.assign(24, 73);
    frames.PublishSharedFrame(pixels);
    auto leased = frames.TakeLatestFrame();
    REQUIRE(leased);
    frames.ResetReadback(true);
    CHECK(leased->Pixels()[0] == 73);
    CHECK(leased->Pixels().size() == 24);
    frames.PublishBlankFrame(255);
    auto fallback = frames.TakeLatestFrame();
    REQUIRE(fallback);
    CHECK(fallback->sequence > leased->sequence);
    for (std::size_t i = 0; i < fallback->Pixels().size(); ++i)
        CHECK(fallback->Pixels()[i] == (i % 4 == 3 ? 255 : 0));
    frames.RecycleFrame(std::move(*fallback));
    frames.ResetReadback(true);
    frames.PublishSoftwareFrame(std::vector<std::uint8_t>(24, 91));
    CHECK(frames.TakeLatestFrame()->Pixels()[0] == 91);
    CHECK(leased->Pixels()[0] == 73);
}

TEST_CASE("GPU present one-shot requests capture only the next swap without becoming a CPU consumer") {
    using namespace ogplay;
    base::Logger logger;
    auto direct = std::make_shared<runtime::DirectPresentation>(
        std::make_shared<hal::NativeWindow>(), logger, [](const auto&, const auto&, const auto&) { return true; },
        std::function<void()>{}, kImmediateHandoff);
    std::uint64_t metadata{};
    std::atomic<std::uint64_t> delivered{};
    direct->SetCaptureHandler([&](runtime::AndroidBoundaryFrame frame) {
        CHECK(frame.consumer_only);
        CHECK(frame.Pixels()[0] == 255);
        delivered = frame.sequence;
    });
    direct->SetFrameHandler([&](auto width, auto height, auto sequence) {
        CHECK(width == 4);
        CHECK(height == 3);
        metadata = sequence;
    });
    BoundaryFixture f(1, nullptr, {}, true, {}, true, gles::CompressedTextureFamily::all, 0, {}, {}, {}, {}, direct);
    f.boundary.SetSurfaceHooks({.certify_presentation = +[](void*, memory::GuestAddress, std::uint32_t,
                                                            std::uint32_t) -> std::uint64_t { return 1; }});
    PrepareNativeEgl(f);
    REQUIRE(f.Call("libEGL.so", "eglMakeCurrent", {1, 3, 3, 4}) == 1);
    AuditGl(f, "glClearColor", {std::bit_cast<std::uint32_t>(1.F), 0, 0, std::bit_cast<std::uint32_t>(1.F)});
    AuditGl(f, "glClear", {0x4000});
    REQUIRE(f.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1);
    CHECK(metadata == 1);
    CHECK_FALSE(f.boundary.TakeLatestFrame());
    direct->RequestReadback();
    CHECK_FALSE(f.boundary.TakeLatestFrame());
    REQUIRE(f.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1);
    CHECK(metadata == 2);
    // Producer immediately draws the next frame; the queued capture stays red.
    AuditGl(f, "glClearColor", {0, std::bit_cast<std::uint32_t>(1.F), 0, std::bit_cast<std::uint32_t>(1.F)});
    AuditGl(f, "glClear", {0x4000});
    std::optional<runtime::AndroidBoundaryFrame> captured;
    const auto deadline = hal::Clock::SteadyTimestampNs() + 3'000'000'000ULL;
    while (delivered.load() != 2 && hal::Clock::SteadyTimestampNs() < deadline)
        hal::WaitHostEvents(1'000'000);
    CHECK(delivered == 2);
    captured = f.boundary.TakeLatestFrame();
    REQUIRE(captured);
    CHECK(captured->consumer_only);
    CHECK(captured->sequence == 2);
    CHECK(captured->Pixels()[0] == 255);
    CHECK(captured->Pixels()[1] == 0);
    CHECK(delivered == captured->sequence);
    REQUIRE(f.Call("libEGL.so", "eglSwapBuffers", {1, 3}) == 1);
    CHECK(metadata == 3);
    CHECK(direct->Presented() == 3);
    CHECK_FALSE(direct->ReadbackRequested());
    CHECK_FALSE(direct->NeedsCpuFrame());
    CHECK_FALSE(f.boundary.TakeLatestFrame());
    direct->SetFreezeCapture(true);
    CHECK(direct->TakeReadbackRequest());
    CHECK(direct->TakeReadbackRequest());
    direct->SetFreezeCapture(false);
    CHECK_FALSE(direct->TakeReadbackRequest());
    direct->RequestReadback(true);
    CHECK(direct->NeedsCpuFrame());
    CHECK_FALSE(direct->TryPresent({}, {}, 1, 1, 1));
    CHECK(direct->NeedsCpuFrame());
}

TEST_CASE("GPU present one-shot source pixels equal CPU readback for all native formats") {
    using namespace ogplay;
    for (auto format : {gles::EglColorFormat::rgba8888, gles::EglColorFormat::rgb888, gles::EglColorFormat::rgb565}) {
        CAPTURE(static_cast<int>(format));
        auto display = gles::EglDisplayResources::Create({kNativeRenderer, gles::AngleDevice::hardware});
        auto surface = gles::EglSurfaceResources::Create(display, 9, 5, 0x305C, false, format);
        auto frame = gles::AngleFrame::CreateContext(display, 2, 0, format);
        frame.BindSurfaces(surface, surface);
        frame.ClearColor(.125F, .5F, .875F, 1);
        frame.Clear(0x4000);
        frame.SetScissorEnabled(true);
        frame.Scissor(0, 0, 4, 2);
        frame.ClearColor(1, .25F, .5F, 1);
        frame.Clear(0x4000);
        frame.SetScissorEnabled(false);
        const auto expected = frame.ReadRgba8();
        const auto layout = gles::MakeSupersampleLayout(9, 5, 1);
        runtime::FrameService frames(layout, {}, true, {});
        const auto sequence = frames.RecordGpuPresent();
        frames.CaptureAngleFrame(frame, 9, 5, sequence);
        frame.ClearColor(0, 1, 0, 1);
        frame.Clear(0x4000);
        const auto next = frames.RecordGpuPresent();
        CHECK(next == sequence + 1);
        std::optional<runtime::AndroidBoundaryFrame> captured;
        const auto deadline = hal::Clock::SteadyTimestampNs() + 3'000'000'000ULL;
        while (!captured && hal::Clock::SteadyTimestampNs() < deadline) {
            captured = frames.TakeLatestFrame();
            hal::WaitHostEvents(1'000'000);
        }
        REQUIRE(captured);
        CHECK(captured->consumer_only);
        CHECK(captured->sequence == sequence);
        CHECK(captured->rgba8 == expected);
        CHECK_FALSE(frames.TakeLatestFrame());

        // A newer CPU composition has not been shown while GPU owns the window.
        // It may win the service mailbox, but must never suppress consumer delivery.
        const auto requested = frames.RecordGpuPresent();
        frames.PublishBlankFrame(255);
        const auto green = frame.ReadRgba8();
        std::promise<runtime::AndroidBoundaryFrame> delivered;
        auto future = delivered.get_future();
        frames.CaptureAngleFrame(frame, 9, 5, requested, [&](auto pixels) { delivered.set_value(std::move(pixels)); });
        REQUIRE(future.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        const auto pixels = future.get();
        CHECK(pixels.sequence == requested);
        CHECK(std::ranges::equal(pixels.Pixels(), green));
        const auto pending_cpu = frames.TakeLatestFrame();
        REQUIRE(pending_cpu);
        CHECK(pending_cpu->sequence == requested + 1);
        CHECK_FALSE(pending_cpu->consumer_only);
    }
}
