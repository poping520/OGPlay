#include "web_content_capture.h"
#include "ogplay/base/logger.h"

#include <d3d11.h>
#include <dispatcherqueue.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <wrl.h>
#include <algorithm>
#include <mutex>

namespace ogplay::hal::windows {
namespace {
using Microsoft::WRL::ComPtr;
namespace capture = winrt::Windows::Graphics::Capture;
namespace composition = winrt::Windows::UI::Composition;

class WgcCapture final : public WebContentCapture {
    struct State {
        std::mutex mutex;
        bool closed{}, visible{}, has_copy{}, retry_pending{}, retried{};
        unsigned generation{};
        // Only read and cleared on the owning STA.
        std::function<void()> restart;
        std::function<void(WebContentFrame)> deliver;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        ComPtr<ID3D11Texture2D> staging;
        int width{}, height{};
        WebContentFrame spare;

        void Frame(const capture::Direct3D11CaptureFramePool& pool, unsigned source) {
            std::lock_guard lock(mutex);
            if (closed || source != generation) return;
            const auto frame = pool.TryGetNextFrame();
            if (!frame) return;
            const auto size = frame.ContentSize();
            if (size.Width != width || size.Height != height) throw winrt::hresult_error(E_BOUNDS);
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> texture;
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&texture)));
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (desc.Width != static_cast<UINT>(width) || desc.Height != static_cast<UINT>(height))
                throw winrt::hresult_error(E_BOUNDS);
            context->CopyResource(staging.Get(), texture.Get());
            has_copy = true;
            if (visible) Readback();
            retried = retry_pending = false;
        }

        void Readback() {
            WebContentFrame output = std::move(spare);
            output.width = width;
            output.height = height;
            output.argb.resize(static_cast<std::size_t>(width) * height);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            winrt::check_hresult(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
            for (int y = 0; y < height; ++y) {
                const auto* row = reinterpret_cast<const std::uint32_t*>(static_cast<const std::byte*>(mapped.pData) +
                                                                         y * mapped.RowPitch);
                for (int x = 0; x < width; ++x) {
                    auto pixel = row[x];
                    const auto a = pixel >> 24U;
                    if (a && a < 255) {
                        const auto r = std::min(255U, ((pixel >> 16U) & 255U) * 255U / a);
                        const auto g = std::min(255U, ((pixel >> 8U) & 255U) * 255U / a);
                        const auto b = std::min(255U, (pixel & 255U) * 255U / a);
                        pixel = (a << 24U) | (r << 16U) | (g << 8U) | b;
                    }
                    output.argb[static_cast<std::size_t>(y) * width + x] = pixel;
                }
            }
            context->Unmap(staging.Get(), 0);
            deliver(std::move(output));
        }
    };

public:
    WgcCapture(HWND carrier, ICoreWebView2CompositionController* controller,
               std::function<void(WebContentFrame)> deliver)
        : state_(std::make_shared<State>()) {
        // One dispatcher queue per STA, also shared with subsequent views.
        static const auto queue = [] {
            winrt::Windows::System::DispatcherQueueController result{nullptr};
            if (!winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) {
                DispatcherQueueOptions options{sizeof(options), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
                winrt::check_hresult(CreateDispatcherQueueController(
                    options,
                    reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(winrt::put_abi(result))));
            }
            return result;
        }();
        compositor_ = composition::Compositor();
        root_ = compositor_.CreateContainerVisual();
        auto interop = compositor_.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
        winrt::check_hresult(interop->CreateDesktopWindowTarget(
            carrier, FALSE,
            reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(target_))));
        target_.Root(root_);
        winrt::check_hresult(controller->put_RootVisualTarget(winrt::get_unknown(root_)));
        state_->deliver = std::move(deliver);
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                               &state_->device, nullptr, &state_->context));
        ComPtr<IDXGIDevice> dxgi;
        winrt::check_hresult(state_->device.As(&dxgi));
        winrt::com_ptr<IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
        device_ = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
        Resize(1, 1);
        state_->restart = [this] { StartSession(); };
        StartSession();
    }

    ~WgcCapture() override {
        {
            std::lock_guard lock(state_->mutex);
            state_->closed = true;
            state_->deliver = {};
            state_->restart = {};
        }
        StopSession();
    }

    void Resize(int width, int height) override {
        {
            std::lock_guard lock(state_->mutex);
            if (width == state_->width && height == state_->height) return;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = static_cast<UINT>(width);
            desc.Height = static_cast<UINT>(height);
            desc.MipLevels = desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            state_->staging.Reset();
            winrt::check_hresult(state_->device->CreateTexture2D(&desc, nullptr, &state_->staging));
            state_->width = width;
            state_->height = height;
            state_->has_copy = state_->retry_pending = state_->retried = false;
        }
        root_.Size({static_cast<float>(width), static_cast<float>(height)});
        if (pool_)
            pool_.Recreate(device_, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2,
                           {width, height});
    }

    void SetVisible(bool visible) override {
        try {
            std::lock_guard lock(state_->mutex);
            state_->visible = visible;
            // Even the last visible frame might not have been consumed before
            // hiding. The staging texture is authoritative until the next resize.
            if (visible && state_->has_copy) state_->Readback();
        } catch (...) {
            Recover(state_, winrt::Windows::System::DispatcherQueue::GetForCurrentThread(), winrt::to_hresult());
        }
    }

    void Recycle(WebContentFrame frame) override {
        std::lock_guard lock(state_->mutex);
        if (frame.argb.capacity() > state_->spare.argb.capacity()) state_->spare = std::move(frame);
    }

private:
    static void LogFailure(winrt::hresult error) noexcept {
        static base::Logger logger;
        static const bool sink = [] {
            logger.AddSink(std::make_shared<base::ConsoleSink>());
            return true;
        }();
        logger.Write(base::LogLevel::warn, "hal.webview.capture", "WGC frame recovery failed", {},
                     {{"hresult", std::to_string(error.value)}});
    }

    // A failed frame may be the last one. Restart once on the STA unless
    // superseded by a good frame, resize or shutdown.
    static void Recover(const std::shared_ptr<State>& state, const winrt::Windows::System::DispatcherQueue& dispatcher,
                        winrt::hresult error) noexcept {
        try {
            {
                std::lock_guard lock(state->mutex);
                if (state->closed || state->retry_pending) return;
                if (state->retried) return LogFailure(error);
                state->retry_pending = true;
            }
            const std::weak_ptr<State> weak = state;
            if (!dispatcher.TryEnqueue([weak] {
                    const auto current = weak.lock();
                    if (!current) return;
                    {
                        std::lock_guard guard(current->mutex);
                        if (!current->retry_pending || current->closed) return;
                        current->retried = true;
                        current->retry_pending = false;
                    }
                    try {
                        current->restart();
                    } catch (...) {
                        LogFailure(winrt::to_hresult());
                    }
                }))
                LogFailure(error);
        } catch (...) {
            LogFailure(error);
        }
    }

    void StopSession() {
        if (!pool_) return;
        pool_.FrameArrived(token_);
        if (session_) session_.Close();
        session_ = nullptr;
        pool_.Close();
        pool_ = nullptr;
    }

    void StartSession() {
        unsigned generation;
        {
            std::lock_guard lock(state_->mutex);
            generation = ++state_->generation;
        }
        StopSession();
        auto item = capture::GraphicsCaptureItem::CreateFromVisual(root_);
        pool_ = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            device_, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2,
            {state_->width, state_->height});
        const std::weak_ptr<State> weak = state_;
        const auto dispatcher = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
        token_ = pool_.FrameArrived([weak, dispatcher, generation](const auto& pool, const auto&) noexcept {
            const auto state = weak.lock();
            if (!state) return;
            try {
                state->Frame(pool, generation);
            } catch (...) {
                Recover(state, dispatcher, winrt::to_hresult());
            }
        });
        session_ = pool_.CreateCaptureSession(item);
        session_.IsCursorCaptureEnabled(false);
        session_.StartCapture();
    }

    std::shared_ptr<State> state_;
    composition::Compositor compositor_{nullptr};
    composition::ContainerVisual root_{nullptr};
    composition::Desktop::DesktopWindowTarget target_{nullptr};
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device_{nullptr};
    capture::Direct3D11CaptureFramePool pool_{nullptr};
    capture::GraphicsCaptureSession session_{nullptr};
    winrt::event_token token_{};
};
}  // namespace

std::unique_ptr<WebContentCapture> CreateWebContentCapture(HWND carrier, ICoreWebView2CompositionController* controller,
                                                           std::function<void(WebContentFrame)> deliver) {
    return std::make_unique<WgcCapture>(carrier, controller, std::move(deliver));
}
}  // namespace ogplay::hal::windows
