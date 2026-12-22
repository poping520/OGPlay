#include "game_window.h"

#include <stdexcept>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <SDL3/SDL.h>

#include "window_chrome.h"

namespace ogplay::hal::windows {
namespace {
using Microsoft::WRL::ComPtr;
}  // namespace

void ApplyGameWindowChrome(void* const hwnd) noexcept {
    if (hwnd != nullptr) ApplyWindowChrome(static_cast<HWND>(hwnd));
}

}  // namespace ogplay::hal::windows

namespace ogplay::hal::windows {
namespace {
HWND CreatePresentationChild(HWND parent, int width, int height) {
    static const auto registered = [] {
        WNDCLASSW type{};
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"OGPlay.AngleTarget";
        type.lpfnWndProc = [](HWND window, UINT message, WPARAM wp, LPARAM lp) -> LRESULT {
            if (message == WM_NCHITTEST) return HTTRANSPARENT;
            if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
            if (message == WM_ERASEBKGND) return 1;
            return DefWindowProcW(window, message, wp, lp);
        };
        if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("cannot register presentation child window");
        return true;
    }();
    static_cast<void>(registered);
    auto child =
        CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_NOPARENTNOTIFY, L"OGPlay.AngleTarget", L"", WS_CHILD | WS_VISIBLE, 0,
                        0, width, height, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!child) throw std::runtime_error("cannot create presentation child window");
    return child;
}

void PaintPicture(HWND child, const SDL_Surface& picture, int width, int height) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = picture.pitch / 4;
    info.bmiHeader.biHeight = -picture.h;  // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    const HDC dc = GetDC(child);
    if (!dc) return;
    StretchDIBits(dc, 0, 0, width, height, 0, 0, picture.w, picture.h, picture.pixels, &info, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(child, dc);
    GdiFlush();
}

class HwndTarget final : public GameWindowTarget, public std::enable_shared_from_this<HwndTarget> {
public:
    HwndTarget(HWND hwnd, std::shared_ptr<NativeWindow> window) : hwnd_(hwnd), window_(std::move(window)) {
        if (!hwnd_ || GetWindowThreadProcessId(hwnd_, nullptr) != GetCurrentThreadId())
            throw std::logic_error("presentation HWND requires its UI owner");
        if (!SetPropW(hwnd_, L"OGPlay.PresentationTarget", this))
            throw std::runtime_error("cannot register presentation HWND owner");
        timer_ =
            SetTimer(hwnd_, reinterpret_cast<UINT_PTR>(this), 16, [](HWND hwnd, UINT, UINT_PTR id, DWORD) noexcept {
                // KillTimer does not remove an already queued WM_TIMER. Resolve the
                // live owner before touching the object encoded by the old timer ID.
                auto* owner = static_cast<HwndTarget*>(GetPropW(hwnd, L"OGPlay.PresentationTarget"));
                if (!owner || reinterpret_cast<UINT_PTR>(owner) != id) return;
                const auto window = owner->window_;
                try {
                    owner->Service();
                } catch (...) {
                    // Never unwind a C++ exception through the modal Win32 message loop.
                    window->FailPreparation(std::current_exception());
                }
            });
        if (!timer_) {
            RemovePropW(hwnd_, L"OGPlay.PresentationTarget");
            throw std::runtime_error("cannot install presentation HWND maintenance timer");
        }
    }

    ~HwndTarget() override {
        if (GetPropW(hwnd_, L"OGPlay.PresentationTarget") == this) RemovePropW(hwnd_, L"OGPlay.PresentationTarget");
        if (timer_) KillTimer(hwnd_, timer_);
        if (child_) DestroyWindow(child_);
    }

    // A new child has no picture until ANGLE's first swap, so it starts with the last CPU frame. DWM shows these GDI
    // pixels until that swap replaces them.
    void Cover(const SDL_Surface& picture) {
        if (!MeasureClient()) return;
        DwmFlush();  // Start right after a composition: the next one must not see the child half painted.
        child_ = CreatePresentationChild(hwnd_, width_, height_);
        PaintPicture(child_, picture, width_, height_);
        covered_ = true;
    }

    bool Release() override {
        covered_ = false;
        return Retire();
    }

    void CloseWhenDetached(std::function<void()> cleanup) override {
        cleanup_ = std::move(cleanup);
        keepalive_ = shared_from_this();
        window_->BeginInvalidation();
        Service();
    }

    void Service() override {
        if (servicing_) return;
        auto self = shared_from_this();
        servicing_ = true;

        struct Reset {
            bool& value;

            ~Reset() { value = false; }
        } reset{servicing_};

        if (cleanup_) {
            if (!Release()) return;
            KillTimer(hwnd_, std::exchange(timer_, 0));
            auto cleanup = std::move(cleanup_);
            keepalive_.reset();
            cleanup();
            return;
        }
        if (!window_->Requested() || window_->Returning()) {
            Release();
            return;
        }
        const auto width = width_, height = height_;
        const auto dpi = dpi_;
        const bool visible = MeasureClient();
        const bool current = visible && width == width_ && height == height_ && dpi == dpi_;
        if (!published_ || !current) {
            covered_ = covered_ && current;
            if (!Retire() || !visible) return;
            // A presented SDL flip chain can leave the parent in flip mode even
            // after its final COM reference is gone. ANGLE's bitblt chain gets a
            // fresh child that has never hosted a flip chain; the covering child is one.
            if (!std::exchange(covered_, false)) child_ = CreatePresentationChild(hwnd_, width_, height_);
            const auto generation = window_->SurfaceGeneration() + 1;
            window_->AllowPublication(generation);
            // D3D11's pbuffer texture origin is checked by the presentation regression.
            window_->Publish(child_, generation, false, false, static_cast<std::uint32_t>(width_),
                             static_cast<std::uint32_t>(height_));
            published_ = true;
        }
        window_->ServiceOwnerWork();
    }

private:
    // Keeps only a covering child, which no surface has used yet.
    bool Retire() {
        // Invalidation persists across ticks even if the parent returns to its old size.
        published_ = false;
        window_->BeginInvalidation();
        window_->ServiceOwnerWork();
        if (!window_->Detached()) return false;
        if (child_ && !covered_) DestroyWindow(std::exchange(child_, nullptr));
        return true;
    }

    // False without a drawable client area; the recorded geometry is then kept.
    bool MeasureClient() {
        RECT rect{};
        if (!IsWindowVisible(hwnd_) || IsIconic(hwnd_) || !GetClientRect(hwnd_, &rect) || rect.right <= 0 ||
            rect.bottom <= 0)
            return false;
        width_ = rect.right;
        height_ = rect.bottom;
        dpi_ = GetDpiForWindow(hwnd_);
        return true;
    }

    HWND hwnd_{};
    HWND child_{};
    UINT_PTR timer_{};
    LONG width_{}, height_{};
    UINT dpi_{};
    bool published_{}, covered_{}, servicing_{};
    std::shared_ptr<NativeWindow> window_;
    std::function<void()> cleanup_;
    std::shared_ptr<HwndTarget> keepalive_;
};
}  // namespace

std::shared_ptr<GameWindowTarget> CreateGameWindowTarget(void* hwnd, std::shared_ptr<NativeWindow> window,
                                                         const SDL_Surface* picture) {
    auto target = std::make_shared<HwndTarget>(static_cast<HWND>(hwnd), std::move(window));
    if (picture) target->Cover(*picture);
    return target;
}

void DestroyGameRenderer(void* opaque) {
    auto* renderer = static_cast<SDL_Renderer*>(opaque);
    const auto properties = SDL_GetRendererProperties(renderer);
    auto* chain =
        static_cast<IUnknown*>(SDL_GetPointerProperty(properties, SDL_PROP_RENDERER_D3D11_SWAPCHAIN_POINTER, nullptr));
    auto* device =
        static_cast<ID3D11Device*>(SDL_GetPointerProperty(properties, SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr));
    if (chain) chain->AddRef();
    if (device) device->AddRef();
    SDL_DestroyRenderer(renderer);
    if (device) {
        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(&context);
        context->ClearState();
        context->Flush();
        context.Reset();
        device->Release();
    }
    if (chain && chain->Release() != 0)
        throw std::runtime_error("SDL D3D11 swap chain still referenced after renderer retirement");
}
}  // namespace ogplay::hal::windows
