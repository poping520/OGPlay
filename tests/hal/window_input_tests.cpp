#include <future>
#include <initializer_list>
#include <thread>
#include <chrono>
#include <doctest/doctest.h>

#include <ostream>
#include <limits>
#include <stdexcept>
#include <vector>
#include <array>

#include <SDL3/SDL.h>
#include <atomic>
#include "ogplay/base/layered_frame.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/hal/window_input.h"
#include "../../src/hal/close_dialog_style.h"
#include "../../src/hal/ios/game_window.h"
#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/window_presenter.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#undef small
#endif

#if defined(_WIN32)
TEST_CASE("GPU present Windows HWND handoff freezes dimensions and reclaims SDL after retirement") {
    using namespace ogplay::hal;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = CreateSdlWindowInput();
    if (host->BackendName() != "windows") return;
    host->Open({.title = "OGPlay HWND handoff", .width = 160, .height = 100, .hidden = true});
    CHECK(host->PresentationPlatform() == NativeWindowPlatform::none);
    REQUIRE(host->CpuPresentationReady());
    const std::vector<std::uint8_t> hidden_frame(160 * 100 * 4, 255);
    CHECK_NOTHROW(host->PresentRgba8(hidden_frame, 160, 100));
    CHECK(host->State().present_count == 1);
    host->Show();
    REQUIRE(host->PresentationPlatform() == NativeWindowPlatform::hwnd);
    auto* sdl = SDL_GetWindowFromID(host->State().id);
    auto parent = static_cast<HWND>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(sdl), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    const auto window = host->PresentationWindow();
    REQUIRE(SDL_GetRenderer(sdl));
    ShowWindow(parent, SW_MINIMIZE);
    CHECK_FALSE(host->CpuPresentationReady());
    ShowWindow(parent, SW_RESTORE);
    REQUIRE(host->CpuPresentationReady());
    // Failure in the first UI preparation must not escape the event loop or retry before reclaim.
    window->QueueOwnerWork([] { throw std::runtime_error("test HWND preparation failure"); });
    window->Request();
    CHECK_NOTHROW(host->ServicePresentationWindow());
    CHECK_FALSE(window->Requested());
    CHECK_THROWS_WITH(window->RethrowPreparationFailure(), "test HWND preparation failure");
    CHECK_FALSE(window->Attach().handle);
    window->ReturnToCpu();
    host->ServicePresentationWindow();
    REQUIRE(host->CpuPresentationReady());
    CHECK_NOTHROW(window->RethrowPreparationFailure());
    window->Request();
    host->ServicePresentationWindow();
    CHECK(SDL_GetRenderer(sdl) == nullptr);
    auto first = window->Attach();
    REQUIRE(first.handle);
    CHECK(GetParent(static_cast<HWND>(first.handle)) == parent);
    CHECK(SendMessageW(static_cast<HWND>(first.handle), WM_NCHITTEST, 0, 0) == HTTRANSPARENT);
    CHECK_FALSE(first.prepare_on_owner);
    CHECK(first.pixel_width == 160);
    CHECK(first.pixel_height == 100);
    REQUIRE(SDL_SetWindowSize(sdl, 200, 120));
    REQUIRE(SDL_SyncWindow(sdl));
    host->ServicePresentationWindow();
    CHECK_FALSE(window->Current(first));
    CHECK_FALSE(window->Detached());
    CHECK(first.pixel_width == 160);
    // Return to the original size before the GL owner detaches. The target is still invalid.
    REQUIRE(SDL_SetWindowSize(sdl, 160, 100));
    REQUIRE(SDL_SyncWindow(sdl));
    host->ServicePresentationWindow();
    CHECK_FALSE(window->Current(first));
    window->Detach();
    host->ServicePresentationWindow();
    const auto replacement = window->Attach();
    REQUIRE(replacement.handle);
    CHECK(replacement.generation > first.generation);
    CHECK(replacement.pixel_width == 160);
    CHECK(replacement.pixel_height == 100);
    REQUIRE(SDL_SetWindowSize(sdl, 200, 120));
    REQUIRE(SDL_SyncWindow(sdl));
    host->ServicePresentationWindow();
    window->Detach();
    host->ServicePresentationWindow();
    auto resized = window->Attach();
    REQUIRE(resized.handle);
    CHECK(resized.generation > replacement.generation);
    CHECK(resized.pixel_width == 200);
    CHECK(resized.pixel_height == 120);
    ShowWindow(parent, SW_MINIMIZE);
    host->ServicePresentationWindow();
    CHECK_FALSE(window->Current(resized));
    window->Detach();
    host->ServicePresentationWindow();
    CHECK_FALSE(window->Attach().handle);
    ShowWindow(parent, SW_RESTORE);
    host->ServicePresentationWindow();
    auto restored = window->Attach();
    REQUIRE(restored.handle);
    CHECK(restored.generation > resized.generation);
    MSG queued_timer{};
    const auto timer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!PeekMessageW(&queued_timer, parent, WM_TIMER, WM_TIMER, PM_REMOVE) &&
           std::chrono::steady_clock::now() < timer_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(queued_timer.message == WM_TIMER);
    REQUIRE(queued_timer.wParam == reinterpret_cast<UINT_PTR>(GetPropW(parent, L"OGPlay.PresentationTarget")));
    REQUIRE(queued_timer.lParam != 0);
    window->QueueOwnerWork([] { throw std::runtime_error("test modal HWND failure"); });
    reinterpret_cast<TIMERPROC>(queued_timer.lParam)(parent, WM_TIMER, queued_timer.wParam, 0);
    CHECK_FALSE(window->Current(restored));
    CHECK_THROWS_WITH(window->RethrowPreparationFailure(), "test modal HWND failure");
    CHECK(IsWindow(static_cast<HWND>(restored.handle)));
    window->ReturnToCpu();
    host->ServicePresentationWindow();
    CHECK(SDL_GetRenderer(sdl) == nullptr);
    window->Detach();
    host->ServicePresentationWindow();
    CHECK(SDL_GetRenderer(sdl));
    CHECK(host->CpuPresentationReady());
    CHECK(GetPropW(parent, L"OGPlay.PresentationTarget") == nullptr);
    // Simulate a callback dequeued before KillTimer, but invoked after retirement.
    reinterpret_cast<TIMERPROC>(queued_timer.lParam)(parent, WM_TIMER, queued_timer.wParam, 0);
    CHECK(SDL_GetRenderer(sdl));
    window->Request();
    host->ServicePresentationWindow();
    auto closing = window->Attach();
    REQUIRE(closing.handle);
    host->Close();  // Must return with the attachment still alive.
    CHECK_FALSE(host->State().open);
    CHECK(IsWindow(static_cast<HWND>(closing.handle)));
    window->Detach();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (IsWindow(static_cast<HWND>(closing.handle)) && std::chrono::steady_clock::now() < deadline) {
        SDL_PumpEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_FALSE(IsWindow(static_cast<HWND>(closing.handle)));
}

TEST_CASE("GPU present Windows handoff keeps the last CPU frame on screen until the first swap") {
    using namespace ogplay::hal;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = CreateSdlWindowInput();
    if (host->BackendName() != "windows") return;
    host->Open({.title = "OGPlay HWND cover", .width = 160, .height = 100});
    std::vector<std::uint8_t> frame(160 * 100 * 4, 255);
    for (std::size_t pixel = 0; pixel < frame.size(); pixel += 4) {
        const bool top = pixel < frame.size() / 2;
        frame[pixel] = top ? 255 : 0;
        frame[pixel + 1] = 0;
        frame[pixel + 2] = top ? 0 : 255;
    }
    host->PresentRgba8(frame, 160, 100);
    const auto window = host->PresentationWindow();
    window->Request();
    host->ServicePresentationWindow();
    auto* sdl = SDL_GetWindowFromID(host->State().id);
    CHECK(SDL_GetRenderer(sdl) == nullptr);
    const auto target = window->Attach();
    REQUIRE(target.handle);
    // Nothing swaps here: the published child itself must show the frame.
    const auto dc = GetDC(static_cast<HWND>(target.handle));
    REQUIRE(dc);
    CHECK(GetPixel(dc, 80, 20) == RGB(255, 0, 0));
    CHECK(GetPixel(dc, 80, 80) == RGB(0, 0, 255));
    ReleaseDC(static_cast<HWND>(target.handle), dc);
    POINT origin{};
    REQUIRE(ClientToScreen(static_cast<HWND>(target.handle), &origin));
    const auto screen = GetDC(nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (GetPixel(screen, origin.x + 80, origin.y + 20) != RGB(255, 0, 0) &&
           std::chrono::steady_clock::now() < deadline) {
        host->PumpEvents();
        DwmFlush();
    }
    CHECK(GetPixel(screen, origin.x + 80, origin.y + 20) == RGB(255, 0, 0));
    CHECK(GetPixel(screen, origin.x + 80, origin.y + 80) == RGB(0, 0, 255));
    ReleaseDC(nullptr, screen);
    window->Detach();
    window->ReturnToCpu();
    host->ServicePresentationWindow();
    CHECK(host->CpuPresentationReady());
    host->Close();
}

TEST_CASE("GPU present Windows ANGLE presents all source formats with matching orientation and letterbox") {
    using namespace ogplay;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = hal::CreateSdlWindowInput();
    if (host->BackendName() != "windows") return;
    auto renderer = gles::AngleRenderer::d3d11;
    SUBCASE("D3D11") {}
    SUBCASE("Vulkan") {
        renderer = gles::AngleRenderer::vulkan;
    }
    host->Open({.title = "OGPlay ANGLE format presentation", .width = 160, .height = 100});
    // GetPixel samples the desktop. Keep the test target above other applications,
    // including when the fullscreen round trip returns focus to another window.
    REQUIRE(SDL_SetWindowAlwaysOnTop(SDL_GetWindowFromID(host->State().id), true));
    auto adapters = hal::EnumerateHostGpuAdapters(hal::GpuPreference::high_performance);
    if (renderer == gles::AngleRenderer::vulkan)
        std::erase_if(adapters, [](const auto& adapter) { return !hal::HostVulkanAdapterId(adapter.luid); });
    REQUIRE_FALSE(adapters.empty());
    const auto& adapter = adapters.front();
    auto window = host->PresentationWindow();
    window->Request();
    host->ServicePresentationWindow();
    std::atomic<int> ready{-1}, advance{-1}, cpu_ready{-1}, cpu_advance{-1};
    std::atomic<std::uint64_t> swapped_generation{};
    std::array<COLORREF, 2> colors{};
    auto producer = std::async(std::launch::async, [&] {
        auto display = gles::EglDisplayResources::Create(
            {renderer, gles::AngleDevice::hardware, adapter.luid, gles::AngleNativePlatform::win32}, {},
            gles::EglDisplayMode::window);
        if (!display->WindowCapable() || !display->Info().host_device ||
            display->Info().host_device->luid != adapter.luid)
            throw std::runtime_error("unexpected window display or adapter");
        auto presenter = gles::WindowPresenter::Create(display, window);
        int index = 0;
        for (auto format :
             {gles::EglColorFormat::rgba8888, gles::EglColorFormat::rgb888, gles::EglColorFormat::rgb565}) {
            auto surface = gles::EglSurfaceResources::Create(display, 8, 4, 0x305c, false, format);
            auto frame = gles::AngleFrame::CreateContext(display, 2, 0, format);
            frame.BindSurfaces(surface, surface);
            frame.ClearColor(.125F, .5F, .875F, 1);
            frame.Clear(0x4000);
            frame.SetScissorEnabled(true);
            frame.Scissor(0, 2, 8, 2);
            frame.ClearColor(.1F, .2F, .3F, 1);
            frame.Clear(0x4000);
            frame.SetScissorEnabled(false);
            auto pixels = frame.ReadRgba8();
            colors[0] = RGB(pixels[0], pixels[1], pixels[2]);
            colors[1] = RGB(pixels[96], pixels[97], pixels[98]);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            bool presented = false;
            while (!(presented = presenter->Present(surface, {})) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (!presented) throw std::runtime_error("ANGLE presentation did not acquire HWND");
            ready = index;
            while (advance.load() < index && std::chrono::steady_clock::now() < deadline) {
                hal::ServiceThreadWindowMaintenance();
                if (presenter->Present(surface, {})) swapped_generation = window->SurfaceGeneration();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (frame.ReadRgba8() != pixels) throw std::runtime_error("presenter altered guest pixels");
            presenter->Retire();
            window->ReturnToCpu();
            cpu_ready = index;
            while (cpu_advance.load() < index && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (cpu_advance.load() < index) throw std::runtime_error("SDL did not reclaim retired HWND");
            if (index < 2) window->Request();
            ++index;
        }
        presenter->Retire();
    });
    int checked = -1, cpu_checked = -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (producer.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
        host->PumpEvents();
        host->ServicePresentationWindow();
        if (ready.load() > checked) {
            DwmFlush();
            auto* sdl = SDL_GetWindowFromID(host->State().id);
            auto hwnd = static_cast<HWND>(
                SDL_GetPointerProperty(SDL_GetWindowProperties(sdl), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
            POINT origin{};
            REQUIRE(ClientToScreen(hwnd, &origin));
            const auto dc = GetDC(nullptr);  // Composited DXGI output is not in the window's GDI backing bitmap.
            const auto composed = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (GetPixel(dc, origin.x + 80, origin.y + 20) != colors[0] &&
                   std::chrono::steady_clock::now() < composed) {
                host->PumpEvents();
                host->ServicePresentationWindow();
                DwmFlush();
            }
            INFO("source format index " << ready.load());
            CHECK(GetPixel(dc, origin.x + 80, origin.y + 20) == colors[0]);
            CHECK(GetPixel(dc, origin.x + 80, origin.y + 80) == colors[1]);
            CHECK(GetPixel(dc, origin.x + 80, origin.y + 2) == RGB(0, 0, 0));
            ReleaseDC(nullptr, dc);
            if (renderer == gles::AngleRenderer::vulkan && ready == 0) {
                // Exercise the real WSI with a live producer. Publishing an HWND alone
                // does not prove a replacement swapchain can present to it.
                for (bool fullscreen : {true, false}) {
                    const auto generation = window->SurfaceGeneration();
                    REQUIRE(SDL_SetWindowFullscreen(sdl, fullscreen));
                    REQUIRE(SDL_SyncWindow(sdl));
                    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    while (swapped_generation <= generation && std::chrono::steady_clock::now() < limit) {
                        host->PumpEvents();
                        host->ServicePresentationWindow();
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    CHECK(swapped_generation > generation);
                }
            }
            checked = ready.load();
            advance = checked;
        }
        if (cpu_ready.load() > cpu_checked && host->CpuPresentationReady()) {
            const std::vector<std::uint8_t> cpu_pixels(160 * 100 * 4, 255);
            CHECK_NOTHROW(host->PresentRgba8(cpu_pixels, 160, 100));
            cpu_checked = cpu_ready.load();
            cpu_advance = cpu_checked;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(producer.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    CHECK_NOTHROW(producer.get());
    CHECK(checked == 2);
    CHECK(cpu_checked == 2);
    CHECK(host->State().present_count == 3);
    host->Close();
}
#endif

TEST_CASE("window orientation swaps the resized client and preserves its center") {
    using namespace ogplay::hal;
    const WindowGeometry work{0, 0, 1920, 1080};
    CHECK((OrientWindowToDesktop({600, 100, 450, 800}, WindowOrientation::landscape, work, {}) ==
           WindowGeometry{425, 275, 800, 450}));
    CHECK((OrientWindowToDesktop({425, 275, 800, 450}, WindowOrientation::portrait, work, {}) ==
           WindowGeometry{600, 100, 450, 800}));
    // A 180-degree guest rotation still requests the same client shape.
    const WindowGeometry landscape{425, 275, 800, 450};
    CHECK(OrientWindowToDesktop(landscape, WindowOrientation::landscape, work, {}) == landscape);
    CHECK(OrientWindowToDesktop(landscape, WindowOrientation::automatic, work, {}) == landscape);
    CHECK(OrientWindowToDesktop(landscape, WindowOrientation::portrait, work, {}, true, false) == landscape);
    CHECK(OrientWindowToDesktop(landscape, WindowOrientation::portrait, work, {}, false, true) == landscape);
    const WindowGeometry square{10, 10, 300, 300};
    CHECK(OrientWindowToDesktop(square, WindowOrientation::portrait, work, {}) == square);
}

TEST_CASE("window orientation rotates the unfitted request while the user has not resized") {
    using namespace ogplay::hal;
    const WindowGeometry work{0, 0, 1600, 900};
    // 720x1280 was shrunk to the work area at launch; landscape restores the full 1280x720 request.
    const WindowGeometry fitted_portrait{547, 0, 506, 900};
    CHECK((OrientWindowToDesktop(fitted_portrait, WindowOrientation::landscape, work, {}, false, false,
                                 WindowSize{720, 1280}) == WindowGeometry{160, 90, 1280, 720}));
    // A request of the other shape does not describe this window: exchange the current size.
    CHECK((OrientWindowToDesktop(fitted_portrait, WindowOrientation::landscape, work, {}, false, false,
                                 WindowSize{1280, 720}) == WindowGeometry{350, 197, 900, 506}));
}

TEST_CASE("window orientation fits decorations proportionally and clamps to the current work area") {
    using namespace ogplay::hal;
    // A secondary monitor can have a negative origin. Its available client is 1000x600.
    const WindowGeometry work{-1200, 40, 1020, 640};
    const WindowBorders borders{30, 10, 10, 10};
    CHECK((OrientWindowToDesktop({-900, 100, 720, 1280}, WindowOrientation::landscape, work, borders) ==
           WindowGeometry{-1190, 108, 1000, 562}));
    CHECK((OrientWindowToDesktop({-1100, 100, 1280, 720}, WindowOrientation::portrait, work, borders) ==
           WindowGeometry{-629, 70, 337, 600}));
    CHECK((OrientWindowToDesktop({-200, 500, 300, 600}, WindowOrientation::landscape, work, borders) ==
           WindowGeometry{-790, 370, 600, 300}));
    CHECK_THROWS_AS(static_cast<void>(FitWindowToDesktop({0, 0, 0, 100}, work, borders)), std::invalid_argument);
}

TEST_CASE("display layout preserves aspect ratio and centers black bars") {
    using ogplay::hal::FitDisplayRect;
    CHECK((FitDisplayRect(1280, 720, 1920, 1080) == ogplay::hal::DisplayRect{0, 0, 1920, 1080}));
    CHECK((FitDisplayRect(640, 480, 1280, 720) == ogplay::hal::DisplayRect{160, 0, 960, 720}));
    CHECK((FitDisplayRect(1080, 1920, 1280, 720) == ogplay::hal::DisplayRect{437, 0, 405, 720}));
    CHECK((FitDisplayRect(2, 2, 320, 180) == ogplay::hal::DisplayRect{70, 0, 180, 180}));
    CHECK_THROWS_AS(static_cast<void>(FitDisplayRect(0, 1, 1, 1)), std::invalid_argument);
}

TEST_CASE("display points map through content geometry and identify black bars") {
    using ogplay::hal::MapDisplayPoint;
    const auto origin = MapDisplayPoint(160, 0, 640, 480, 1280, 720);
    CHECK(origin.inside);
    CHECK(origin.x == doctest::Approx(0));
    CHECK(origin.y == doctest::Approx(0));

    const auto center = MapDisplayPoint(640, 360, 640, 480, 1280, 720);
    CHECK(center.inside);
    CHECK(center.x == doctest::Approx(320));
    CHECK(center.y == doctest::Approx(240));

    const auto left_bar = MapDisplayPoint(100, 360, 640, 480, 1280, 720);
    CHECK_FALSE(left_bar.inside);
    CHECK(left_bar.x == doctest::Approx(0));
    const auto right_bar = MapDisplayPoint(1200, 360, 640, 480, 1280, 720);
    CHECK_FALSE(right_bar.inside);
    CHECK(right_bar.x == doctest::Approx(640));
    CHECK_THROWS_AS(static_cast<void>(MapDisplayPoint(std::numeric_limits<float>::infinity(), 0, 1, 1, 1, 1)),
                    std::invalid_argument);
}

TEST_CASE("frame rate sampler reports deterministic presentation intervals") {
    ogplay::hal::FrameRateSampler sampler{1'000U, 500U};
    CHECK_FALSE(sampler.Observe(10U, 100U).has_value());
    CHECK_FALSE(sampler.Observe(39U, 599U).has_value());
    const auto first = sampler.Observe(40U, 600U);
    REQUIRE(first.has_value());
    CHECK(*first == doctest::Approx(60.0));
    const auto second = sampler.Observe(55U, 1'100U);
    REQUIRE(second.has_value());
    CHECK(*second == doctest::Approx(30.0));
    CHECK_THROWS_AS(static_cast<void>(sampler.Observe(54U, 1'200U)), std::invalid_argument);
    CHECK_THROWS_AS(ogplay::hal::FrameRateSampler(0U, 1U), std::invalid_argument);
}

namespace {

std::unique_ptr<ogplay::hal::WindowInput> OpenDummyWindow() {
    auto host = ogplay::hal::CreateSdlWindowInput(ogplay::hal::VideoBackend::dummy);
    host->Open({.title = "OGPlay HAL contract", .width = 320, .height = 180, .hidden = true, .resizable = false});
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    return host;
}

}  // namespace

TEST_CASE("SDL dummy window has an explicit lifecycle") {
    auto host = ogplay::hal::CreateSdlWindowInput(ogplay::hal::VideoBackend::dummy);
    CHECK(host->BackendName() == "dummy");
    CHECK_FALSE(host->State().open);
    CHECK_THROWS_AS(host->Show(), std::logic_error);
    CHECK_THROWS_AS(host->Open({.width = 0, .height = 180}), std::invalid_argument);
    CHECK_THROWS_AS(host->SetTitle("closed"), std::logic_error);
    CHECK_THROWS_AS(host->PumpEvents(), std::logic_error);
    CHECK_THROWS_AS(host->ResizeForOrientation(ogplay::hal::WindowOrientation::portrait), std::logic_error);
    const std::vector<std::uint8_t> icon(16U * 16U * 4U, 0xffU);
    const ogplay::hal::IconImage sizes[]{{icon, 16, 16}};
    CHECK_THROWS_AS(host->SetIcon(sizes), std::logic_error);

    host->Open({.title = "OGPlay HAL contract", .width = 320, .height = 180, .hidden = true, .resizable = false});
    const auto state = host->State();
    CHECK(state.open);
    CHECK(state.id != 0);
    CHECK(state.width == 320);
    CHECK(state.height == 180);
    host->SetTitle("OGPlay · FPS 60.0");
    auto* window = SDL_GetWindowFromID(state.id);
    REQUIRE(window != nullptr);
    CHECK(std::string_view{SDL_GetWindowTitle(window)} == "OGPlay · FPS 60.0");
    CHECK_THROWS_AS(host->SetTitle(std::string_view{"bad\0title", 9U}), std::invalid_argument);
    const ogplay::hal::IconImage mismatched[]{{icon, 16, 16}, {icon, 16, 8}};
    CHECK_THROWS_AS(host->SetIcon(mismatched), std::invalid_argument);
    CHECK_THROWS_AS(host->SetIcon({}), std::invalid_argument);
    CHECK((SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) != 0);
    // The dummy driver has no window icons: the request fails explicitly instead of passing silently.
    CHECK_THROWS_AS(host->SetIcon(sizes), std::runtime_error);
    CHECK((SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) != 0);
    host->Show();
    CHECK((SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) == 0);
    CHECK_THROWS_AS(host->Open({}), std::logic_error);
    host->PumpEvents();
    host->Close();
    CHECK_FALSE(host->State().open);
    host->Close();
}

TEST_CASE("SDL desktop fullscreen toggle follows the current window flags") {
    auto host = OpenDummyWindow();
    host->Show();
    auto* window = SDL_GetWindowFromID(host->State().id);
    REQUIRE(window != nullptr);
    for (bool fullscreen : {true, false}) {
        REQUIRE(host->ToggleFullscreen());
        REQUIRE(SDL_SyncWindow(window));
        CHECK(((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0) == fullscreen);
    }
}

TEST_CASE("SDL dummy window orientation updates State before presentation or input mapping") {
    using namespace ogplay::hal;
    auto host = OpenDummyWindow();
    const auto id = host->State().id;
    host->ResizeForOrientation(WindowOrientation::portrait);
    CHECK(host->State().id == id);
    CHECK(host->State().width == 180);
    CHECK(host->State().height == 320);
    const auto mapped = MapDisplayPoint(45, 240, 720, 1280, host->State().width, host->State().height);
    CHECK(mapped.inside);
    CHECK(mapped.x == 180);
    CHECK(mapped.y == 960);
    // The interface does not reapply sizes while the logical orientation is unchanged.
    host->ResizeForOrientation(WindowOrientation::portrait);
    CHECK(host->State().width == 180);
    CHECK(host->State().height == 320);
    host->ResizeForOrientation(WindowOrientation::landscape);
    CHECK(host->State().width == 320);
    CHECK(host->State().height == 180);
    host->ResizeForOrientation(WindowOrientation::automatic);
    CHECK(host->State().width == 320);
    const std::vector<std::uint8_t> pixels(4U * 2U * 4U, 255);
    host->PresentRgba8(pixels, 4, 2);
    CHECK(host->State().present_count == 1);
    auto* window = SDL_GetWindowFromID(id);
    REQUIRE(window != nullptr);
    REQUIRE(SDL_SetWindowFullscreen(window, true));
    REQUIRE(SDL_SyncWindow(window));
    const auto fullscreen = host->State();
    host->ResizeForOrientation(WindowOrientation::portrait);
    CHECK(host->State().width == fullscreen.width);
    CHECK(host->State().height == fullscreen.height);
}

TEST_CASE("SDL dummy window rotates its launch request until the user resizes it") {
    using namespace ogplay::hal;
    // The dummy display is 1024x768 without decorations: the portrait request is fitted at launch.
    auto host = CreateSdlWindowInput(VideoBackend::dummy);
    host->Open({.title = "OGPlay HAL rotation", .width = 400, .height = 1600, .hidden = true});
    CHECK(host->State().width == 192);
    CHECK(host->State().height == 768);
    host->ResizeForOrientation(WindowOrientation::landscape);
    CHECK(host->State().width == 1024);
    CHECK(host->State().height == 256);
    host->ResizeForOrientation(WindowOrientation::portrait);
    CHECK(host->State().width == 192);
    CHECK(host->State().height == 768);
    auto* window = SDL_GetWindowFromID(host->State().id);
    REQUIRE(window != nullptr);
    REQUIRE(SDL_SetWindowSize(window, 150, 300));
    REQUIRE(SDL_SyncWindow(window));
    // A user-chosen size keeps its scale from then on.
    host->ResizeForOrientation(WindowOrientation::landscape);
    CHECK(host->State().width == 300);
    CHECK(host->State().height == 150);
    host->ResizeForOrientation(WindowOrientation::portrait);
    CHECK(host->State().width == 150);
    CHECK(host->State().height == 300);
    host->Close();
}

TEST_CASE("a frame overlay covers its area at its own density and leaves with null") {
    using namespace ogplay::hal;
    auto host = CreateSdlWindowInput(VideoBackend::dummy);
    host->Open({.title = "OGPlay overlay", .width = 40, .height = 20, .hidden = true});
    const auto shown = host->ShownFrame(4, 2);
    CHECK(shown.width == 40);
    CHECK(shown.height == 20);
    std::vector<std::uint8_t> frame(4 * 2 * 4, 100);
    // The right half of the frame, five output pixels to a texel: opaque red over transparent.
    std::vector<std::uint8_t> picture(4 * 4 * 4, 0);
    for (std::size_t at = 0; at < 2 * 4 * 4; at += 4)
        picture[at] = picture[at + 3] = 255;
    host->SetFrameOverlay(std::make_shared<const FrameOverlay>(
        FrameOverlay{.area = {2, 0, 2, 2}, .rgba8 = std::move(picture), .width = 4, .height = 4}));
    auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(host->State().id));
    REQUIRE(renderer);
    const auto pixel = [&](const int x, const int y) {
        const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> image(SDL_RenderReadPixels(renderer, nullptr),
                                                                                SDL_DestroySurface);
        REQUIRE(image);
        std::array<std::uint8_t, 4> value{};
        REQUIRE(SDL_ReadSurfacePixel(image.get(), x, y, &value[0], &value[1], &value[2], &value[3]));
        return std::array<int, 3>{value[0], value[1], value[2]};
    };
    host->PresentRgba8(frame, 4, 2);
    CHECK(pixel(30, 3) == std::array<int, 3>{255, 0, 0});
    CHECK(pixel(30, 17) == std::array<int, 3>{100, 100, 100});
    CHECK(pixel(10, 3) == std::array<int, 3>{100, 100, 100});
    host->SetFrameOverlay(nullptr);
    host->PresentRgba8(frame, 4, 2);
    CHECK(pixel(30, 3) == std::array<int, 3>{100, 100, 100});
    host->Close();
    CHECK(host->ShownFrame(4, 2).width == 0);
}

namespace {
// The picture as the window shows it, one output pixel per frame pixel.
std::vector<std::uint8_t> ShownPixels(const ogplay::hal::WindowInput& host) {
    auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(host.State().id));
    REQUIRE(renderer);
    const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> raw(SDL_RenderReadPixels(renderer, nullptr),
                                                                          SDL_DestroySurface);
    REQUIRE(raw);
    const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> image(
        SDL_ConvertSurface(raw.get(), SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
    REQUIRE(image);
    std::vector<std::uint8_t> pixels;
    for (int y = 0; y < image->h; ++y) {
        const auto* row = static_cast<const std::uint8_t*>(image->pixels) + y * image->pitch;
        pixels.insert(pixels.end(), row, row + image->w * 4);
    }
    return pixels;
}

std::shared_ptr<const std::vector<std::uint8_t>> Gradient(int width, int height, int seed) {
    std::vector<std::uint8_t> pixels;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (const int value : {x * 7 + seed, y * 11 + seed, (x + y) * 5, (x * 13 + y * 3 + seed) % 256})
                pixels.push_back(static_cast<std::uint8_t>(value));
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(pixels));
}

void CheckLayersMatchFlattened(ogplay::hal::WindowInput& host, int width, int height) {
    using ogplay::base::FrameLayer;
    const ogplay::base::LayerRect all{0, 0, width, height};
    const auto w = static_cast<std::uint32_t>(width), h = static_cast<std::uint32_t>(height);
    const FrameLayer game{.producer = 1,
                          .rgba8 = Gradient(width, height, 3),
                          .width = w,
                          .height = h,
                          .frame = all,
                          .crop = all,
                          .opaque = true};
    FrameLayer hud{
        .producer = 2, .rgba8 = Gradient(width, height, 90), .width = w, .height = h, .frame = all, .crop = all};
    hud.holes = {{4, 2, 20, 9}, {15, 5, 30, 12}};
    const FrameLayer faded{.producer = 3,
                           .rgba8 = Gradient(10, 8, 40),
                           .width = 10,
                           .height = 8,
                           .frame = {-3, 6, 7, 14},
                           .crop = {1, 1, 9, 8},
                           .alpha = 0.5F};
    const auto check = [&](std::vector<FrameLayer> layers) {
        const ogplay::base::LayeredFrame frame(w, h, std::move(layers));
        // A GPU window reads back its next buffer; by then every buffer of its swap chain holds this frame.
        for (int i = 0; i < 4; ++i)
            host.PresentLayers(frame);
        const auto shown = ShownPixels(host);
        const auto& expected = frame.Flatten();
        REQUIRE(shown.size() == expected.size());
        int worst = 0;
        for (std::size_t i = 0; i < shown.size(); ++i)
            worst = std::max(worst, std::abs(int{shown[i]} - int{expected[i]}));
        INFO("largest channel difference " << worst);
        CHECK(worst <= 1);
    };
    check({game, hud, faded});
    hud.rgba8 = Gradient(width, height, 17);  // one producer posts, the other keeps its texture
    check({game, hud});
    check({game, faded});
    check({hud});
}
}  // namespace

TEST_CASE("window layers blend like the flattened frame") {
    auto host = ogplay::hal::CreateSdlWindowInput(ogplay::hal::VideoBackend::dummy);
    host->Open({.title = "OGPlay layers", .width = 64, .height = 48, .hidden = true});
    CheckLayersMatchFlattened(*host, 64, 48);
    host->Close();
}

#if defined(__APPLE__) && !TARGET_OS_IPHONE
TEST_CASE("Metal window layers blend like the flattened frame and upload only new pictures") {
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = ogplay::hal::CreateSdlWindowInput();
    if (host->BackendName() != "cocoa") return;
    host->Open({.title = "OGPlay layers", .width = 200, .height = 160, .hidden = true});
    auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(host->State().id));
    REQUIRE(renderer);
    CHECK(std::string_view(SDL_GetRendererName(renderer)) != SDL_SOFTWARE_RENDERER);
    int width{}, height{};
    REQUIRE(SDL_GetCurrentRenderOutputSize(renderer, &width, &height));
    const auto uploads = [] {
        return ogplay::base::PerfSnapshot()[static_cast<std::size_t>(ogplay::base::PerfCounter::present_uploads)];
    };
    const auto before = uploads();
    CheckLayersMatchFlattened(*host, width, height);
    CHECK(uploads() - before == 6);  // three pictures, a new HUD, and two that come back after leaving
    host->Close();
}
#endif

TEST_CASE("SDL window presents exact RGBA8 frames") {
    auto host = OpenDummyWindow();
    const std::vector<std::uint8_t> pixels{
        255, 0, 0, 0, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255,
    };

    CHECK_THROWS_AS(host->PresentRgba8({}, 0, 2), std::invalid_argument);
    CHECK_THROWS_AS(host->PresentRgba8(std::span{pixels}.first(15), 2, 2), std::invalid_argument);
    host->PresentRgba8(pixels, 2, 2);
    CHECK(host->State().present_count == 1);

    auto* window = SDL_GetWindowFromID(host->State().id);
    REQUIRE(window != nullptr);
    auto* renderer = SDL_GetRenderer(window);
    REQUIRE(renderer != nullptr);
    auto* surface = SDL_RenderReadPixels(renderer, nullptr);
    REQUIRE(surface != nullptr);
    Uint8 red{}, green{}, blue{}, alpha{};
    REQUIRE(SDL_ReadSurfacePixel(surface, 0, 0, &red, &green, &blue, &alpha));
    CHECK(red == 0);
    CHECK(green == 0);
    CHECK(blue == 0);
    CHECK(alpha == 255);
    REQUIRE(SDL_ReadSurfacePixel(surface, 70, 0, &red, &green, &blue, &alpha));
    CHECK(red == 255);
    CHECK(green == 0);
    CHECK(blue == 0);
    CHECK(alpha == 255);
    REQUIRE(SDL_ReadSurfacePixel(surface, 250, 0, &red, &green, &blue, &alpha));
    CHECK(red == 0);
    CHECK(green == 0);
    CHECK(blue == 0);
    CHECK(alpha == 255);
    SDL_DestroySurface(surface);
}

TEST_CASE("SDL events map to backend-independent keyboard and pointer events") {
    auto host = OpenDummyWindow();
    const auto window_id = host->State().id;

    SDL_Event key{};
    key.key.type = SDL_EVENT_KEY_DOWN;
    key.key.timestamp = 101;
    key.key.windowID = window_id;
    key.key.which = 7;
    key.key.scancode = SDL_SCANCODE_A;
    key.key.key = SDLK_A;
    key.key.mod = SDL_KMOD_LSHIFT | SDL_KMOD_CAPS;
    key.key.down = true;
    key.key.repeat = true;
    REQUIRE(SDL_PushEvent(&key));

    SDL_Event motion{};
    motion.motion.type = SDL_EVENT_MOUSE_MOTION;
    motion.motion.timestamp = 102;
    motion.motion.windowID = window_id;
    motion.motion.which = 8;
    motion.motion.x = 12.5F;
    motion.motion.y = 24.5F;
    motion.motion.xrel = 1.5F;
    motion.motion.yrel = -2.0F;
    REQUIRE(SDL_PushEvent(&motion));

    SDL_Event button{};
    button.button.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    button.button.timestamp = 103;
    button.button.windowID = window_id;
    button.button.which = 8;
    button.button.button = SDL_BUTTON_LEFT;
    button.button.down = true;
    button.button.x = 12.5F;
    button.button.y = 24.5F;
    REQUIRE(SDL_PushEvent(&button));

    SDL_Event wheel{};
    wheel.wheel.type = SDL_EVENT_MOUSE_WHEEL;
    wheel.wheel.timestamp = 104;
    wheel.wheel.windowID = window_id;
    wheel.wheel.which = 8;
    wheel.wheel.y = -1.5F;
    wheel.wheel.mouse_x = 30.0F;
    wheel.wheel.mouse_y = 40.0F;
    REQUIRE(SDL_PushEvent(&wheel));

    const auto events = host->PollEvents();
    REQUIRE(events.size() == 4);
    CHECK(events[3].type == ogplay::hal::InputEventType::pointer_wheel);
    CHECK(events[3].timestamp_ns == 104);
    CHECK(events[3].x == doctest::Approx(30.0F));
    CHECK(events[3].y == doctest::Approx(40.0F));
    CHECK(events[3].delta_y == doctest::Approx(-1.5F));
    CHECK(events[1].key_modifiers == events[0].key_modifiers);
    CHECK(events[2].key_modifiers == events[0].key_modifiers);
    CHECK(events[0].type == ogplay::hal::InputEventType::key);
    CHECK(events[0].timestamp_ns == 101);
    CHECK(events[0].code == SDL_SCANCODE_A);
    CHECK(events[0].pressed);
    CHECK(events[0].repeat);
    CHECK(events[0].key_symbol ==
          static_cast<std::int32_t>(SDL_GetKeyFromScancode(SDL_SCANCODE_A, SDL_KMOD_LSHIFT | SDL_KMOD_CAPS, true)));
    CHECK((events[0].key_modifiers & static_cast<std::uint32_t>(ogplay::hal::KeyModifier::left_shift)) != 0U);
    CHECK((events[0].key_modifiers & static_cast<std::uint32_t>(ogplay::hal::KeyModifier::caps_lock)) != 0U);
    CHECK(events[1].type == ogplay::hal::InputEventType::pointer_motion);
    CHECK(events[1].x == doctest::Approx(12.5F));
    CHECK(events[1].delta_y == doctest::Approx(-2.0F));
    CHECK(events[2].type == ogplay::hal::InputEventType::pointer_button);
    CHECK(events[2].code == static_cast<std::int32_t>(ogplay::hal::PointerButton::primary));
    CHECK(events[2].pressed);
}

TEST_CASE("SDL events map gamepad state and quit requests") {
    auto host = OpenDummyWindow();

    SDL_Event axis{};
    axis.gaxis.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    axis.gaxis.timestamp = 201;
    axis.gaxis.which = 42;
    axis.gaxis.axis = SDL_GAMEPAD_AXIS_LEFTX;
    axis.gaxis.value = -12345;
    REQUIRE(SDL_PushEvent(&axis));

    SDL_Event button{};
    button.gbutton.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    button.gbutton.timestamp = 202;
    button.gbutton.which = 42;
    button.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
    button.gbutton.down = true;
    REQUIRE(SDL_PushEvent(&button));

    SDL_Event quit{};
    quit.quit.type = SDL_EVENT_QUIT;
    quit.quit.timestamp = 203;
    REQUIRE(SDL_PushEvent(&quit));

    const auto events = host->PollEvents();
    REQUIRE(events.size() == 3);
    CHECK(events[0].type == ogplay::hal::InputEventType::gamepad_axis);
    CHECK(events[0].device_id == 42);
    CHECK(events[0].value == -12345);
    CHECK(events[1].type == ogplay::hal::InputEventType::gamepad_button);
    CHECK(events[1].pressed);
    CHECK(events[2].type == ogplay::hal::InputEventType::quit);
}

TEST_CASE("a window close request stays refusable") {
    auto host = OpenDummyWindow();
    SDL_Event close{};
    close.window.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    close.window.windowID = host->State().id;
    REQUIRE(SDL_PushEvent(&close));

    const auto events = host->PollEvents();
    REQUIRE(events.size() == 1);
    CHECK(events[0].type == ogplay::hal::InputEventType::close_requested);
    // SDL must not follow the last window's close request with an SDL_EVENT_QUIT.
    CHECK_FALSE(SDL_GetHintBoolean(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, true));
}

TEST_CASE("INP-9 SDL trackpad pinch maps windowless events to this window") {
    auto host = OpenDummyWindow();
    const auto window_id = host->State().id;
    SDL_Event event{};
    event.pinch.type = SDL_EVENT_PINCH_BEGIN;  // Cocoa sends pinches without a window
    event.pinch.timestamp = 201;
    REQUIRE(SDL_PushEvent(&event));
    event.pinch.type = SDL_EVENT_PINCH_UPDATE;
    event.pinch.timestamp = 202;
    event.pinch.scale = 1.25F;
    REQUIRE(SDL_PushEvent(&event));
    event.pinch.type = SDL_EVENT_PINCH_END;
    event.pinch.timestamp = 203;
    event.pinch.scale = 0;
    REQUIRE(SDL_PushEvent(&event));

    const auto events = host->PollEvents();
    // begin is only reported while the cursor is over the window.
    const bool focused = SDL_GetMouseFocus() == SDL_GetWindowFromID(window_id);
    REQUIRE(events.size() == (focused ? 3U : 2U));
    const auto& update = events[focused ? 1 : 0];
    const auto& end = events[focused ? 2 : 1];
    if (focused) CHECK(events[0].type == ogplay::hal::InputEventType::pinch_begin);
    CHECK(update.type == ogplay::hal::InputEventType::pinch_update);
    CHECK(update.window_id == window_id);
    CHECK(update.timestamp_ns == 202);
    CHECK(update.scale == doctest::Approx(1.25F));
    CHECK(end.type == ogplay::hal::InputEventType::pinch_end);
    CHECK(end.scale == 1.0F);
}

TEST_CASE("iOS close swipe requires one uninterrupted horizontal drag from the left edge") {
    using namespace ogplay::hal;
    using Type = InputEventType;
    ios::CloseSwipe swipe;
    const auto down = InputEvent{.type = Type::touch_down, .x = 32, .y = 100, .contact_id = 1};
    const auto up = InputEvent{.type = Type::touch_up, .x = 92, .y = 110, .contact_id = 1};
    CHECK_FALSE(swipe.Handle(down));
    CHECK(swipe.Handle(up));
    CHECK_FALSE(swipe.Handle(up));
    for (const auto type : {Type::touch_cancel, Type::input_reset, Type::app_background}) {
        swipe.Handle(down);
        CHECK_FALSE(swipe.Handle({.type = type, .contact_id = 1}));
        CHECK_FALSE(swipe.Handle(up));
    }
    swipe.Handle(down);
    swipe.Handle({.type = Type::touch_down, .contact_id = 2});
    CHECK_FALSE(swipe.Handle({.type = Type::touch_up, .x = 150, .contact_id = 2}));
    CHECK_FALSE(swipe.Handle(up));
    swipe.Handle({.type = Type::touch_down, .x = 40, .y = 100, .contact_id = 1});
    CHECK_FALSE(swipe.Handle({.type = Type::touch_up, .x = 200, .y = 100, .contact_id = 1}));
    swipe.Handle(down);
    CHECK_FALSE(swipe.Handle({.type = Type::touch_up, .x = 91, .y = 100, .contact_id = 1}));
    swipe.Handle(down);
    CHECK_FALSE(swipe.Handle({.type = Type::touch_up, .x = 100, .y = 180, .contact_id = 1}));
}

TEST_CASE("BND46 SDL touch input preserves identities filters synthesis and publishes cancellation") {
    using namespace ogplay::hal;
    auto host = OpenDummyWindow();
    SDL_Event event{};
    event.tfinger.type = SDL_EVENT_FINGER_DOWN;
    event.tfinger.windowID = host->State().id;
    event.tfinger.touchID = 0x100000001ULL;
    event.tfinger.fingerID = 0x200000001ULL;
    event.tfinger.x = 0.5F;
    event.tfinger.y = 0.25F;
    event.tfinger.pressure = 0.75F;
    REQUIRE(SDL_PushEvent(&event));
    event.tfinger.touchID = SDL_MOUSE_TOUCHID;
    REQUIRE(SDL_PushEvent(&event));
    event = {};
    event.button.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    event.button.windowID = host->State().id;
    event.button.which = SDL_TOUCH_MOUSEID;
    event.button.button = SDL_BUTTON_LEFT;
    event.button.down = true;
    REQUIRE(SDL_PushEvent(&event));
    event = {};
    event.window.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    event.window.windowID = host->State().id;
    REQUIRE(SDL_PushEvent(&event));
    const auto inputs = host->PollEvents();
    REQUIRE(inputs.size() == 2);
    CHECK(inputs[0].type == InputEventType::touch_down);
    CHECK(inputs[0].touch_device_id == 0x100000001ULL);
    CHECK(inputs[0].contact_id == 0x200000001ULL);
    CHECK(inputs[0].x == 160);
    CHECK(inputs[0].y == 45);
    CHECK(inputs[0].pressure == 0.75F);
    CHECK(inputs[1].type == InputEventType::input_reset);
    for (const auto type : {SDL_EVENT_MOUSE_REMOVED, SDL_EVENT_KEYBOARD_REMOVED, SDL_EVENT_WINDOW_RESIZED,
                            SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED}) {
        event = {};
        event.type = type;
        REQUIRE(SDL_PushEvent(&event));
        const auto reset = host->PollEvents();
        REQUIRE(reset.size() == 1);
        CHECK(reset[0].type == InputEventType::input_reset);
    }
}

TEST_CASE("BND46 SDL lifecycle watch survives queue flush and cancels stale input") {
    using namespace ogplay::hal;
    auto host = OpenDummyWindow();
    bool pushed = true;
    std::thread producer([&] {
        SDL_Event event{};
        for (const auto type :
             {SDL_EVENT_WILL_ENTER_BACKGROUND, SDL_EVENT_DID_ENTER_BACKGROUND, SDL_EVENT_DID_ENTER_FOREGROUND}) {
            event.type = type;
            pushed = SDL_PushEvent(&event) && pushed;
        }
    });
    producer.join();
    REQUIRE(pushed);
    host->PumpEvents();
    // Android termination may flush SDL's queue; lifecycle must not disappear.
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    SDL_Event key{};
    key.key.type = SDL_EVENT_KEY_DOWN;
    key.key.windowID = host->State().id;
    key.key.scancode = SDL_SCANCODE_A;
    key.key.down = true;
    REQUIRE(SDL_PushEvent(&key));
    const auto events = host->PollEvents();
    REQUIRE(events.size() == 2);
    CHECK(events[0].type == InputEventType::app_background);
    CHECK(events[1].type == InputEventType::app_foreground);
    CHECK(host->PollEvents().empty());
    REQUIRE(SDL_PushEvent(&key));
    const auto fresh = host->PollEvents();
    REQUIRE(fresh.size() == 1);
    CHECK(fresh[0].type == InputEventType::key);

    SDL_Event terminating{};
    terminating.type = SDL_EVENT_TERMINATING;
    REQUIRE(SDL_PushEvent(&terminating));
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    const auto stopped = host->PollEvents();
    REQUIRE(stopped.size() == 1);
    CHECK(stopped[0].type == InputEventType::quit);
}

TEST_CASE("BND46 SDL lifecycle watch reports overflow instead of losing transitions") {
    auto host = OpenDummyWindow();
    SDL_Event event{};
    for (int i = 0; i < 65; ++i) {
        event.type = i % 2 == 0 ? SDL_EVENT_WILL_ENTER_BACKGROUND : SDL_EVENT_DID_ENTER_FOREGROUND;
        REQUIRE(SDL_PushEvent(&event));
    }
    CHECK_THROWS_WITH(static_cast<void>(host->PollEvents()), "SDL lifecycle notification budget exhausted");
}

#if defined(_WIN32)
TEST_CASE("GUI-17 Windows window has game icons before its first show") {
    // Other HAL tests use the dummy backend; this contract requires a real HWND.
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = ogplay::hal::CreateSdlWindowInput();
    host->Open({.title = "OGPlay icon startup contract", .width = 160, .height = 90, .hidden = true});
    auto* window = SDL_GetWindowFromID(host->State().id);
    REQUIRE(window != nullptr);
    auto hwnd = static_cast<HWND>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    REQUIRE(hwnd != nullptr);
    CHECK_FALSE(IsWindowVisible(hwnd));
    const std::vector<std::uint8_t> pixels(32U * 32U * 4U, 0xffU);
    const ogplay::hal::IconImage icons[]{{pixels, 32, 32}};
    host->SetIcon(icons);
    const auto small = SendMessageW(hwnd, WM_GETICON, ICON_SMALL, 0);
    const auto big = SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0);
    REQUIRE(small != 0);
    REQUIRE(big != 0);
    CHECK_FALSE(IsWindowVisible(hwnd));
    host->Show();
    CHECK(IsWindowVisible(hwnd));
    CHECK(SendMessageW(hwnd, WM_GETICON, ICON_SMALL, 0) == small);
    CHECK(SendMessageW(hwnd, WM_GETICON, ICON_BIG, 0) == big);
    host->Close();
}
#endif

TEST_CASE("GPU present native window retires attachments before invalidation returns") {
    using namespace ogplay::hal;
    auto window = std::make_shared<NativeWindow>();
    window->Request();
    auto* handle = reinterpret_cast<void*>(std::uintptr_t{1});
    window->Publish(handle, 1);
    const auto old = window->Attach();
    REQUIRE(old.handle == handle);
    std::promise<void> entered;
    auto retired = std::async(std::launch::async, [&] {
        entered.set_value();
        window->Invalidate();
    });
    entered.get_future().wait();
    while (window->Current(old))
        std::this_thread::yield();
    CHECK(retired.wait_for(std::chrono::milliseconds(1)) == std::future_status::timeout);
    window->Detach();
    REQUIRE(retired.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    retired.get();
    window->Publish(handle, 2);
    CHECK(window->Attach().handle == nullptr);
    window->AllowPublication(2);
    window->Publish(handle, 1);
    CHECK(window->Attach().handle == nullptr);
    window->Publish(handle, 2);
    const auto rebuilt = window->Attach();
    CHECK(rebuilt.generation > old.generation);
    CHECK_FALSE(window->Current(old));
    CHECK(window->Current(rebuilt));
    window->ReturnToCpu();
    CHECK_FALSE(window->Returning());
    window->Detach();
    CHECK(window->Returning());
    window->Reclaimed();
    CHECK_FALSE(window->Requested());
    CHECK_FALSE(window->Returning());
}

TEST_CASE("GPU present invalidation retires the output of a parked GL thread itself") {
    using namespace ogplay::hal;
    NativeWindow window;
    window.Request();
    window.Publish(reinterpret_cast<void*>(std::uintptr_t{1}), 1);
    NativeWindow::Target target;
    std::thread::id retired_on;
    target = window.Attach([&] {
        CHECK_FALSE(window.Current(target));  // Publication is already withdrawn and its lock is free.
        retired_on = std::this_thread::get_id();
        window.Detach();
    });
    REQUIRE(window.Current(target));
    window.Invalidate();
    CHECK(window.Detached());
    CHECK(retired_on == std::this_thread::get_id());
    // A detached attachment leaves no callback behind for the next invalidation.
    retired_on = {};
    window.Invalidate();
    CHECK(retired_on == std::thread::id{});
}

TEST_CASE("GPU present owner invalidation is nonblocking and publishes immutable layer generations") {
    using namespace ogplay::hal;
    NativeWindow window;
    window.Request();
    auto* layer = reinterpret_cast<void*>(std::uintptr_t{2});
    window.Publish(layer, 1, true, false);
    const auto first = window.Attach();
    REQUIRE(first.handle == layer);
    CHECK(first.prepare_on_owner);
    CHECK_FALSE(first.flip_texture_y);
    bool prepared = false;
    window.QueueOwnerWork([&] { prepared = window.Current(first); });
    window.BeginInvalidation();  // Owner must return even while the GL thread is attached.
    CHECK_FALSE(window.Detached());
    CHECK_FALSE(window.Current(first));
    window.ServiceOwnerWork();
    CHECK_FALSE(prepared);
    window.Detach();
    REQUIRE(window.Detached());
    window.AllowPublication(2);
    window.Publish(layer, 2, true, false);  // Same address, new pixel size/backing scale.
    const auto resized = window.Attach();
    CHECK(resized.generation > first.generation);
    CHECK(window.Current(resized));
    CHECK_FALSE(window.Current(first));
    window.ReturnToCpu();
    CHECK_FALSE(window.Returning());
    window.Detach();
    REQUIRE(window.Returning());
    window.Reclaimed();
    window.Request();
    window.AllowPublication(3);
    window.Publish(layer, 3, true, false);
    const auto restored = window.Attach();
    CHECK(restored.generation > resized.generation);
    window.Detach();
}

TEST_CASE("GPU present HiDPI layout centers the same content in backing pixels") {
    using namespace ogplay::hal;
    CHECK((FitDisplayRect(1280, 720, 2560, 1600) == DisplayRect{0, 80, 2560, 1440}));
    CHECK((FitDisplayRect(720, 1280, 2560, 1600) == DisplayRect{830, 0, 900, 1600}));
    CHECK((FitDisplayRect(1280, 720, 1280, 800) == DisplayRect{0, 40, 1280, 720}));
}

TEST_CASE("Close dialog light takes the icon's dominant hue") {
    using namespace ogplay::hal::close_dialog;
    const auto icon = [](std::initializer_list<std::array<std::uint8_t, 4>> pixels) {
        std::vector<std::uint8_t> rgba;
        for (const auto& pixel : pixels)
            rgba.insert(rgba.end(), pixel.begin(), pixel.end());
        return GlowColor(rgba);
    };
    // Yellow beside blue stays blue; their average would be green. The result is at full brightness.
    CHECK(icon({{0, 0, 128, 255}, {0, 0, 128, 255}, {200, 200, 0, 255}}) == 0x0000ff);
    CHECK(icon({{255, 0, 0, 255}, {0, 255, 0, 0}, {0, 255, 0, 0}}) == 0xff0000);  // transparent green is not seen
    CHECK(icon({{90, 90, 90, 255}, {250, 250, 250, 255}}) == kNeutralGlow);
    CHECK(icon({}) == kNeutralGlow);
}

TEST_CASE("Close dialog icon is averaged into premultiplied BGRA") {
    using namespace ogplay::hal::close_dialog;
    using Pixels = std::vector<std::uint8_t>;
    // Red beside transparent green: the green must not tint the edge.
    const Pixels pair{200, 100, 50, 255, 0, 255, 0, 0};
    CHECK(PremultipliedBgra(pair, 2, 1, 1) == Pixels{25, 50, 100, 128});
    CHECK(PremultipliedBgra(Pixels{200, 100, 50, 255}, 1, 1, 2) ==
          Pixels{50, 100, 200, 255, 50, 100, 200, 255, 50, 100, 200, 255, 50, 100, 200, 255});
    CHECK(PremultipliedBgra({}, 0, 0, 1) == Pixels(4));
}

#if defined(__APPLE__)
TEST_CASE("GPU present macOS hands Metal layers back before rebuilding the SDL renderer") {
    using namespace ogplay::hal;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = CreateSdlWindowInput();
    if (host->BackendName() != "cocoa") return;
    host->Open({.title = "OGPlay Metal handoff contract", .width = 160, .height = 90, .hidden = true});
    CHECK(host->PresentationPlatform() == NativeWindowPlatform::none);
    host->Show();
    REQUIRE(host->PresentationPlatform() == NativeWindowPlatform::layer);
    auto* sdl = SDL_GetWindowFromID(host->State().id);
    REQUIRE(sdl);
    auto* renderer = SDL_GetRenderer(sdl);
    REQUIRE(renderer);
    INFO(SDL_GetRendererName(renderer));
    CHECK(std::string_view(SDL_GetRendererName(renderer)) == "metal");
    const auto window = host->PresentationWindow();
    window->Request();
    host->ServicePresentationWindow();
    CHECK(SDL_GetRenderer(sdl) == nullptr);
    auto first = window->Attach();
    REQUIRE(first.handle);
    CHECK(first.prepare_on_owner);
    window->BeginInvalidation();
    host->ServicePresentationWindow();
    CHECK_FALSE(window->Detached());
    CHECK_FALSE(window->Current(first));
    window->Detach();
    REQUIRE(SDL_SetWindowSize(sdl, 240, 150));
    REQUIRE(SDL_SyncWindow(sdl));
    host->PumpEvents();
    host->ServicePresentationWindow();
    const auto resized = window->Attach();
    REQUIRE(resized.handle);
    CHECK(resized.generation > first.generation);
    window->ReturnToCpu();
    host->ServicePresentationWindow();
    CHECK(SDL_GetRenderer(sdl) == nullptr);
    window->Detach();
    host->ServicePresentationWindow();
    REQUIRE(SDL_GetRenderer(sdl));
    CHECK(host->CpuPresentationReady());
    CHECK_FALSE(window->Returning());
    host->Close();
}
#endif

#if defined(__APPLE__)
TEST_CASE("GPU present macOS owner preparation survives a parked producer and retires on close") {
    using namespace ogplay;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = hal::CreateSdlWindowInput();
    if (host->BackendName() != "cocoa") return;
    host->Open({.title = "OGPlay Metal producer contract", .width = 160, .height = 90});
    auto window = host->PresentationWindow();
    window->Request();
    host->ServicePresentationWindow();
    auto producer = std::async(std::launch::async, [window] {
        auto display = gles::EglDisplayResources::Create({gles::AngleRenderer::metal, gles::AngleDevice::hardware}, {},
                                                         gles::EglDisplayMode::window);
        auto presenter = gles::WindowPresenter::Create(display, window);
        unsigned presented = 0;
        for (auto format :
             {gles::EglColorFormat::rgba8888, gles::EglColorFormat::rgb888, gles::EglColorFormat::rgb565}) {
            auto pixels = gles::EglSurfaceResources::Create(display, 8, 4, 0x305C, false, format);
            auto frame = gles::AngleFrame::CreateContext(display, 2, 0, format);
            frame.BindSurfaces(pixels, pixels);
            frame.ClearColor(0.25F, 0.5F, 0.75F, 1);
            frame.Clear(0x4000);
            const auto source_pixels = frame.ReadRgba8();
            gles::PresentationOverlay overlay{{2, 1, 4, 2}, std::vector<std::uint8_t>(4 * 2 * 4, 255), 1};
            const auto before = presented;
            for (unsigned attempt = 0; attempt < 50; ++attempt) {
                if (presenter->Present(pixels, overlay)) ++presented;
                // A normal native/VM wait must not cancel asynchronous owner preparation.
                hal::ServiceThreadWindowMaintenance();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (presented == before) throw std::runtime_error("Metal source format never presented");
            if (frame.ReadRgba8() != source_pixels) throw std::runtime_error("GPU HUD contaminated source readback");
        }
        presenter->Retire();
        return presented;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (producer.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
        host->PumpEvents();
        host->ServicePresentationWindow();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(producer.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    CHECK(producer.get() > 0);
    CHECK(window->Detached());
    host->Close();
}
#endif

#if defined(__linux__) && !defined(__ANDROID__)
TEST_CASE("Linux close confirmation stays a child popup and defaults to cancel") {
    using namespace ogplay::hal;
    if (!SDL_getenv("DISPLAY") && !SDL_getenv("WAYLAND_DISPLAY")) return;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = CreateSdlWindowInput();
    if (host->BackendName() != "x11" && host->BackendName() != "wayland") return;
    host->Open({.title = "OGPlay close confirmation", .width = 540, .height = 320});
    const std::vector<std::uint8_t> frame(16 * 16 * 4, 255);
    host->PresentRgba8(frame, 16, 16);
    auto* owner = SDL_GetWindowFromID(host->State().id);

    struct Observation {
        SDL_Window* parent;
        SDL_WindowID popup{};
    } observed{owner};

    const auto watch = +[](void* data, SDL_Event* event) {
        if (event->type == SDL_EVENT_WINDOW_SHOWN) {
            auto& state = *static_cast<Observation*>(data);
            auto* child = SDL_GetWindowFromID(event->window.windowID);
            if (child && SDL_GetWindowParent(child) == state.parent &&
                (SDL_GetWindowFlags(child) & SDL_WINDOW_POPUP_MENU))
                state.popup = event->window.windowID;
        }
        return true;
    };
    REQUIRE(SDL_AddEventWatch(watch, &observed));

    struct RemoveWatch {
        SDL_EventFilter callback;
        void* data;

        ~RemoveWatch() { SDL_RemoveEventWatch(callback, data); }
    } cleanup{watch, &observed};

    const CloseConfirmation text{.title = "关闭游戏",
                                 .message = "确定要关闭游戏吗？未保存的进度可能会丢失。",
                                 .confirm_label = "关闭",
                                 .cancel_label = "取消",
                                 .language = "zh-CN"};
    const auto key = [&](SDL_Keycode code, bool repeat = false) {
        SDL_Event event{};
        event.type = SDL_EVENT_KEY_DOWN;
        event.key.windowID = host->State().id;
        event.key.key = code;
        event.key.repeat = repeat;
        REQUIRE(SDL_PushEvent(&event));
    };
    key(SDLK_RIGHT, true);
    key(SDLK_RETURN);
    CHECK_FALSE(host->ConfirmClose(text));
    REQUIRE(observed.popup != 0);
    CHECK_FALSE(SDL_GetWindowFromID(observed.popup));
    host->PresentRgba8(frame, 16, 16);
    key(SDLK_TAB);
    key(SDLK_ESCAPE);
    CHECK_FALSE(host->ConfirmClose(text));
    key(SDLK_RIGHT);
    key(SDLK_SPACE);
    CHECK(host->ConfirmClose(text));
    CHECK(SDL_GetWindowFromID(host->State().id) == owner);
}

TEST_CASE("GPU present Wayland GL worker retires hidden targets and hands three generations back to SDL") {
    using namespace ogplay;
    using namespace std::chrono_literals;
    if (!SDL_getenv("WAYLAND_DISPLAY")) return;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = hal::CreateSdlWindowInput();
    if (host->BackendName() != "wayland") return;
    host->Open({.title = "OGPlay Wayland presentation", .width = 240, .height = 160});
    REQUIRE(host->PresentationPlatform() == hal::NativeWindowPlatform::wayland);
    auto window = host->PresentationWindow();
    auto* sdl = SDL_GetWindowFromID(host->State().id);
    auto* native = host->PresentationDisplay();
    REQUIRE(native);
    for (auto device : {gles::AngleDevice::hardware, gles::AngleDevice::swiftshader, gles::AngleDevice::hardware}) {
        const auto previous = window->SurfaceGeneration();
        window->Request();
        host->ServicePresentationWindow();
        REQUIRE_FALSE(SDL_GetRenderer(sdl));
        REQUIRE(window->SurfaceGeneration() > previous);
        int width{}, height{};
        REQUIRE(SDL_GetWindowSizeInPixels(sdl, &width, &height));
        auto target = window->Attach();
        window->Detach();
        REQUIRE(target.display == native);
        REQUIRE(target.handle == SDL_GetPointerProperty(SDL_GetWindowProperties(sdl),
                                                        SDL_PROP_WINDOW_WAYLAND_EGL_WINDOW_POINTER, nullptr));
        REQUIRE(target.pixel_width == static_cast<unsigned>(width));
        REQUIRE(target.pixel_height == static_cast<unsigned>(height));
        std::promise<void> swapped;
        auto ready = swapped.get_future();
        auto producer = std::async(std::launch::async, [&, device] {
            auto display = gles::EglDisplayResources::Create(
                {gles::AngleRenderer::vulkan, device, {}, gles::AngleNativePlatform::wayland, native}, {},
                gles::EglDisplayMode::window);
            auto presenter = gles::WindowPresenter::Create(display, window);
            for (const auto rgb : {gles::EglColorFormat::rgb888, gles::EglColorFormat::rgb565}) {
                const bool packed = rgb == gles::EglColorFormat::rgb565;
                if (packed && !display->SupportsRgb565Surface()) continue;
                if ((!packed && !display->SupportsRgbSurface()) || display->ConfigAttribute(0x3033, rgb) != 1 ||
                    display->ConfigAttribute(0x3020, rgb) != (packed ? 16 : 24) ||
                    display->ConfigAttribute(0x3021, rgb) != 0)
                    throw std::runtime_error("Wayland RGB pbuffer config missing or invalid");
                auto source = gles::EglSurfaceResources::Create(display, 8, 4, 0x305c, false, rgb);
                auto rgb_frame = gles::AngleFrame::CreateContext(display, 2, 0, rgb);
                rgb_frame.BindSurfaces(source, source);
                rgb_frame.ClearColor(.25F, .5F, .75F, 0);
                rgb_frame.Clear(0x4000);
                if (rgb_frame.GetIntegers(0x0D55, 1).at(0) != 0 || rgb_frame.ReadRgba8().at(3) != 255 ||
                    !presenter->Present(source, {}))
                    throw std::runtime_error("Wayland RGB rendering or presentation failed");
            }
            auto surface =
                gles::EglSurfaceResources::Create(display, 8, 4, 0x305c, false, gles::EglColorFormat::rgba8888);
            auto frame = gles::AngleFrame::CreateContext(display, 2, 0, gles::EglColorFormat::rgba8888);
            frame.BindSurfaces(surface, surface);
            frame.ClearColor(.125F, .5F, .875F, 1);
            frame.Clear(0x4000);
            auto pixels = frame.ReadRgba8();
            if (!presenter->Present(surface, {})) throw std::runtime_error("Wayland swap failed");
            swapped.set_value();
            const auto deadline = std::chrono::steady_clock::now() + 4s;
            while (window->Current(target) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            hal::ServiceThreadWindowMaintenance();
            if (!window->Detached() || presenter->Present(surface, {}))
                throw std::runtime_error("hidden Wayland target still attached");
            if (frame.ReadRgba8() != pixels) throw std::runtime_error("Wayland swap altered source");
            presenter->Retire();
            window->ReturnToCpu();
            return pixels;
        });
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (ready.wait_for(1ms) != std::future_status::ready &&
               producer.wait_for(0ms) != std::future_status::ready && std::chrono::steady_clock::now() < deadline)
            host->PumpEvents();
        if (producer.wait_for(0ms) == std::future_status::ready) producer.get();
        REQUIRE(ready.wait_for(0ms) == std::future_status::ready);
        REQUIRE(host->Hide());
        host->ServicePresentationWindow();
        REQUIRE(producer.wait_for(5s) == std::future_status::ready);
        auto pixels = producer.get();
        CHECK_FALSE(window->Current(target));
        host->Show();
        host->ServicePresentationWindow();
        REQUIRE(host->CpuPresentationReady());
        host->PresentRgba8(pixels, 8, 4);
        host->ResizeForOrientation(host->State().width > host->State().height ? hal::WindowOrientation::portrait
                                                                              : hal::WindowOrientation::landscape);
    }
    CHECK(host->State().present_count == 3);
}
#endif
