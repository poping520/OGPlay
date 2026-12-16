#include "ogplay/gles/angle_readback.h"
#include "ogplay/gles/window_presenter.h"
#include "ogplay/hal/window_input.h"

#include <chrono>
#include <future>
#include <thread>

#include <SDL3/SDL.h>
#include <doctest/doctest.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

namespace {
using namespace ogplay;
using namespace std::chrono_literals;

bool MatchesWindow(SDL_Window* window, const std::vector<std::uint8_t>& pixels) {
    auto props = SDL_GetWindowProperties(window);
    auto* display = static_cast<Display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    auto xid = static_cast<Window>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    int width{}, height{};
    REQUIRE(SDL_GetWindowSizeInPixels(window, &width, &height));
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    do {
        auto* image = XGetImage(display, xid, 0, 0, static_cast<unsigned>(width), static_cast<unsigned>(height),
                                AllPlanes, ZPixmap);
        REQUIRE(image);
        auto matches = [&](int y, std::size_t offset) {
            auto color = XGetPixel(image, width / 2, y);
            return ((color >> 16) & 255) == pixels[offset] && ((color >> 8) & 255) == pixels[offset + 1] &&
                   (color & 255) == pixels[offset + 2];
        };
        const bool ok =
            matches(height / 4, 0) && matches(3 * height / 4, 96) && !(XGetPixel(image, width / 2, 1) & 0xffffff);
        XDestroyImage(image);
        if (ok) return true;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

void CheckX11(gles::AngleDevice device) {
    if (!SDL_getenv("DISPLAY")) return;
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    auto host = hal::CreateSdlWindowInput();
    if (host->BackendName() != "x11") return;
    host->Open({.title = "OGPlay X11 presentation", .width = 160, .height = 120});
    REQUIRE(host->PresentationPlatform() == hal::NativeWindowPlatform::x11);
    auto* sdl = SDL_GetWindowFromID(host->State().id);
    auto window = host->PresentationWindow();
    auto display = gles::EglDisplayResources::Create(
        {gles::AngleRenderer::vulkan, device, {}, gles::AngleNativePlatform::x11, host->PresentationDisplay()}, {},
        gles::EglDisplayMode::window);
    REQUIRE(display->WindowCapable());
    auto presenter = gles::WindowPresenter::Create(display, window);
    REQUIRE(display->SupportsRgbSurface());
    const auto rgba = gles::EglColorFormat::rgba8888;
    int round = 0;
    for (auto format :
         {rgba, gles::EglColorFormat::rgb888, display->SupportsRgb565Surface() ? gles::EglColorFormat::rgb565 : rgba}) {
        ++round;
        CAPTURE(static_cast<int>(format));
        auto surface = gles::EglSurfaceResources::Create(display, 8, 4, 0x305c, false, format);
        auto frame = gles::AngleFrame::CreateContext(display, 2, 0, format);
        frame.BindSurfaces(surface, surface);
        if (round == 1) {
            const auto renderer = frame.GetString(0x1F01U);
            MESSAGE("X11 Vulkan renderer: " << renderer);
            if (device == gles::AngleDevice::swiftshader) CHECK(renderer.find("SwiftShader") != std::string::npos);
        }
        if (format != rgba) {
            CHECK(display->ConfigAttribute(0x3033, format) == 1);  // EGL_SURFACE_TYPE = EGL_PBUFFER_BIT
            CHECK(display->ConfigAttribute(0x3020, format) == (format == gles::EglColorFormat::rgb888 ? 24 : 16));
            CHECK(display->ConfigAttribute(0x3021, format) == 0);
            CHECK(frame.GetIntegers(0x0D55, 1).at(0) == 0);  // GL_ALPHA_BITS
        }
        frame.ClearColor(.125F * static_cast<float>(round), .5F, .875F, format == rgba ? 1 : 0);
        frame.Clear(0x4000);
        frame.SetScissorEnabled(true);
        frame.Scissor(0, 2, 8, 2);
        frame.ClearColor(.1F, .2F, .3F, 1);
        frame.Clear(0x4000);
        frame.SetScissorEnabled(false);
        auto pixels = frame.ReadRgba8();
        CHECK(pixels.at(3 * 8 * 4 + 3) == 255);
        if (round == 1) {
            std::promise<std::vector<std::uint8_t>> captured;
            auto ready = captured.get_future();
            auto collector =
                gles::AsyncAngleReadback::Create(frame, [&](auto data) { captured.set_value(std::move(data)); });
            REQUIRE(collector);
            REQUIRE(collector->Enqueue(frame));
            REQUIRE(ready.wait_for(3s) == std::future_status::ready);
            CHECK(ready.get() == pixels);
        }
        window->Request();
        host->ServicePresentationWindow();
        REQUIRE_FALSE(SDL_GetRenderer(sdl));
        REQUIRE(presenter->Present(surface, {}));
        CHECK(MatchesWindow(sdl, pixels));
        if (round == 1) {
            // Cover just the first source row, then remove the HUD without recreating the presenter.
            gles::PresentationOverlay hud{{0, 0, 8, 1}, std::vector<std::uint8_t>(8 * 4, 255), 1};
            REQUIRE(presenter->Present(surface, hud));
            auto overlaid = pixels;
            overlaid[0] = overlaid[1] = overlaid[2] = 255;
            CHECK(MatchesWindow(sdl, overlaid));
            REQUIRE(presenter->Present(surface, {}));
            CHECK(MatchesWindow(sdl, pixels));
        }
        const auto generation = window->SurfaceGeneration();
        int width{}, height{};
        REQUIRE(SDL_GetWindowSize(sdl, &width, &height));
        REQUIRE(SDL_SetWindowSize(sdl, width + 4, height));
        REQUIRE(SDL_SyncWindow(sdl));
        host->PumpEvents();
        host->ServicePresentationWindow();
        CHECK_FALSE(window->Detached());
        hal::ServiceThreadWindowMaintenance();
        REQUIRE(window->Detached());
        host->ServicePresentationWindow();
        REQUIRE(window->SurfaceGeneration() > generation);
        REQUIRE(presenter->Present(surface, {}));
        CHECK(MatchesWindow(sdl, pixels));
        CHECK(frame.ReadRgba8() == pixels);
        presenter->Retire();
        window->ReturnToCpu();
        host->ServicePresentationWindow();
        REQUIRE(host->CpuPresentationReady());
        host->PresentRgba8(pixels, 8, 4);
        CHECK(MatchesWindow(sdl, pixels));
    }
    CHECK(host->State().present_count == 3);
}
}  // namespace

TEST_CASE("GPU present X11 Vulkan hands three surface generations back to SDL") {
    CheckX11(gles::AngleDevice::hardware);
}

TEST_CASE("GPU present X11 SwiftShader hands three surface generations back to SDL") {
    CheckX11(gles::AngleDevice::swiftshader);
}
