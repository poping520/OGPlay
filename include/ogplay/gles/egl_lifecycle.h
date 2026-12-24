#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>

#include "ogplay/gles/angle_backend.h"
#include "ogplay/hal/gpu_adapter.h"

namespace ogplay::hal { class RgbSurfaceStorage; }

namespace ogplay::gles {

using EglHandle = std::uintptr_t;
enum class EglDisplayMode { headless, window };
EglDisplayMode ResolveEglDisplayMode(AngleBackend backend, EglDisplayMode requested) noexcept;

enum class EglColorFormat { rgba8888, rgb888, rgb565 };

struct EglContextTrace final {
    using Sink = void (*)(void* owner, std::string_view action, std::string_view purpose, EglHandle display,
                          EglHandle context, EglHandle related) noexcept;
    void* owner{};
    Sink sink{};
    std::string_view purpose;
};

enum class EglOperation {
    unavailable,
    get_platform_display,
    initialize,
    choose_config,
    bind_api,
    create_context,
    create_surface,
    make_current,
};

class EglLifecycleError final : public std::runtime_error {
public:
    EglLifecycleError(EglOperation operation, std::uint32_t native_error);

    [[nodiscard]] EglOperation Operation() const noexcept;
    [[nodiscard]] std::uint32_t NativeError() const noexcept;

private:
    EglOperation operation_;
    std::uint32_t native_error_;
};

class EglApi {
public:
    virtual ~EglApi() = default;

    virtual EglDisplayMode DisplayMode() const noexcept { return EglDisplayMode::headless; }

    virtual std::optional<hal::GpuAdapterInfo> DeviceInfo(EglHandle, AngleRenderer) const { return std::nullopt; }

    [[nodiscard]] virtual EglHandle GetPlatformDisplay(
        AngleBackend backend) = 0;
    virtual bool Initialize(EglHandle display, int& major, int& minor) = 0;
    virtual bool ChoosePbufferConfig(EglHandle display,
                                     EglHandle& config) = 0;
    virtual bool BindOpenGlesApi() = 0;
    [[nodiscard]] virtual EglHandle CreateContext(EglHandle display,
                                                  EglHandle config,
                                                  int client_version,
                                                  EglHandle share_context) = 0;
    [[nodiscard]] virtual EglHandle CreatePbufferSurface(
        EglHandle display, EglHandle config, std::uint32_t width,
        std::uint32_t height) = 0;
    virtual bool MakeCurrent(EglHandle display, EglHandle draw_surface,
                             EglHandle read_surface,
                             EglHandle context) = 0;
    virtual bool DestroySurface(EglHandle display, EglHandle surface) = 0;
    virtual bool DestroyContext(EglHandle display, EglHandle context) = 0;
    virtual bool Terminate(EglHandle display) = 0;
    [[nodiscard]] virtual std::uint32_t GetError() = 0;
};

struct EglContextInfo final {
    AngleBackend backend{};
    int egl_major{};
    int egl_minor{};
    int client_version{};
    std::uint32_t width{};
    std::uint32_t height{};

    EglDisplayMode display_mode{EglDisplayMode::headless};
    std::optional<hal::GpuAdapterInfo> host_device{};
    bool operator==(const EglContextInfo&) const = default;
};

// Registry-owned display and surfaces. Contexts may outlive the handle of
// their share source, and surfaces are not owned by any particular context.
class EglDisplayResources final {
public:
    static std::shared_ptr<EglDisplayResources> Create(AngleBackend backend, EglContextTrace trace = {},
                                                       EglDisplayMode mode = EglDisplayMode::headless);
    ~EglDisplayResources();

    bool WindowCapable() const noexcept { return mode_ != EglDisplayMode::headless; }
    EglApi& Api() const noexcept { return *api_; }
    EglHandle Display() const noexcept { return display_; }
    EglHandle Config(bool rgb = false) const noexcept { return rgb ? rgb_config_ : config_; }
    EglHandle Config(EglColorFormat format) const noexcept;
    bool SupportsRgb565Surface() const noexcept { return rgb565_config_ != 0 || packed_rgb_framebuffer_; }
    bool UsesPackedRgbFramebuffer() const noexcept { return packed_rgb_framebuffer_; }
    EglHandle CreatePackedRgbImage(std::uint32_t width, std::uint32_t height,
                                  std::unique_ptr<hal::RgbSurfaceStorage>& storage);
    EglHandle CreatePackedDepthStencilImage(std::uint32_t width, std::uint32_t height,
        std::unique_ptr<hal::RgbSurfaceStorage>& storage);
    bool HasPackedDepthStencil() const noexcept { return packed_depth_bits_ != 0; }
    bool SupportsRgbSurface() const noexcept { return rgb_config_ != 0; }

    // Samples of a multisampled default framebuffer that a real ANGLE
    // render/resolve probe accepted for this format; zero when unavailable.
    std::uint32_t MultisampleCount(EglColorFormat format) const noexcept {
        return multisample_counts_[static_cast<std::size_t>(format)];
    }
    const EglContextInfo& Info() const noexcept { return info_; }
    std::string Extensions() const;
    std::int32_t ConfigAttribute(std::uint32_t name, bool rgb = false) const;
    std::int32_t ConfigAttribute(std::uint32_t name, EglColorFormat format) const;
    EglHandle CreateSync(std::uint32_t type, std::span<const std::int32_t> attributes);
    void DestroySync(EglHandle sync);
    std::uint32_t ClientWaitSync(EglHandle sync, std::uint32_t flags, std::uint64_t timeout);
    std::int32_t SyncAttribute(EglHandle sync, std::uint32_t name);
    void WaitSync(EglHandle sync, std::uint32_t flags);
    void SignalSync(EglHandle sync, std::uint32_t mode);
    EglHandle CreateImage(EglHandle context, std::uint32_t target, std::uint32_t buffer,
                          std::span<const std::int32_t> attributes);
    void DestroyImage(EglHandle image);
    void SwapInterval(std::int32_t interval);
private:
    EglDisplayResources() = default;
    EglDisplayMode mode_{};
    std::unique_ptr<EglApi> api_;
    EglHandle display_{};
    EglHandle config_{};
    EglHandle rgb_config_{};
    bool rgb_client_buffer_{};
    EglHandle rgb565_config_{};
    void* packed_rgb_device_{};
    bool packed_rgb_framebuffer_{};
    std::int32_t packed_depth_bits_{}, packed_stencil_bits_{};
    EglHandle CreatePackedImage(std::uint32_t width, std::uint32_t height,
        std::unique_ptr<hal::RgbSurfaceStorage>& storage, bool depth_stencil);
    friend class EglSurfaceResources;
    EglContextInfo info_{};
    bool initialized_{};
    void InitializePackedRgbSupport();
    static void InitializeMultisampleSupport(const std::shared_ptr<EglDisplayResources>& display);
    std::array<std::uint32_t, 3> multisample_counts_{};
};

class EglSurfaceResources final {
public:
    static std::shared_ptr<EglSurfaceResources> Create(
        std::shared_ptr<EglDisplayResources> display,
        std::uint32_t width, std::uint32_t height,
        std::uint32_t texture_format = 0x305CU, bool mipmap = false,
        bool rgb = false);
    static std::shared_ptr<EglSurfaceResources> Create(
        std::shared_ptr<EglDisplayResources> display, std::uint32_t width,
        std::uint32_t height, std::uint32_t texture_format, bool mipmap, EglColorFormat format);
    ~EglSurfaceResources();
    EglHandle Surface() const noexcept { return surface_; }
    EglHandle Display() const noexcept { return display_->Display(); }
    std::uint32_t Width() const noexcept { return width_; }
    std::uint32_t Height() const noexcept { return height_; }
    void BindTexture(bool bind);

    bool TextureBindable() const noexcept { return texture_bindable_; }
    void SetAttribute(std::uint32_t name, std::int32_t value);
    void SwapBuffers();
    EglHandle PackedRgbImage() const noexcept { return packed_rgb_image_; }
    EglHandle PackedDepthStencilImage() const noexcept { return packed_depth_image_; }
private:
    EglSurfaceResources() = default;
    std::shared_ptr<EglDisplayResources> display_;
    EglHandle surface_{};
    bool texture_bindable_{};
    std::unique_ptr<hal::RgbSurfaceStorage> rgb_storage_;
    EglHandle packed_rgb_image_{};
    EglHandle packed_depth_image_{};
    std::unique_ptr<hal::RgbSurfaceStorage> depth_storage_;
    std::uint32_t width_{}, height_{};
};

class EglLifecycle final {
public:
    static EglLifecycle CreateContext(std::shared_ptr<EglDisplayResources> display,
        int client_version, EglHandle share_context = 0, bool rgb = false);
    static EglLifecycle CreateContext(std::shared_ptr<EglDisplayResources> display,
        int client_version, EglHandle share_context, EglColorFormat format);
    void BindSurfaces(std::shared_ptr<EglSurfaceResources> draw,
                      std::shared_ptr<EglSurfaceResources> read);
    static EglLifecycle CreatePbuffer(EglApi& api, AngleBackend backend,
                                      std::uint32_t width,
                                      std::uint32_t height,
                                      int client_version = 2,
                                      EglHandle share_context = 0);

    ~EglLifecycle();
    EglLifecycle(const EglLifecycle&) = delete;
    EglLifecycle& operator=(const EglLifecycle&) = delete;
    EglLifecycle(EglLifecycle&& other) noexcept;
    EglLifecycle& operator=(EglLifecycle&& other) noexcept;

    [[nodiscard]] const EglContextInfo& Info() const noexcept;
    [[nodiscard]] bool IsCurrent() const noexcept;
    [[nodiscard]] EglHandle NativeDisplay() const noexcept;
    [[nodiscard]] EglHandle NativeContext() const noexcept;
    [[nodiscard]] EglHandle NativeSurface() const noexcept;
    void BindCurrentOnCallingThread();
    void ReleaseCurrent();
    void MarkNotCurrent() noexcept { current_ = false; draw_.reset(); read_.reset(); }
    const std::shared_ptr<EglSurfaceResources>& DrawSurface() const noexcept { return draw_; }
    const std::shared_ptr<EglSurfaceResources>& ReadSurface() const noexcept { return read_; }

private:
    EglLifecycle(EglApi& api, EglContextInfo info) noexcept;
    void Reset() noexcept;

    EglApi* api_{};
    EglContextInfo info_{};
    EglHandle display_{};
    EglHandle context_{};
    EglHandle surface_{};
    bool initialized_{};
    bool current_{};
    std::shared_ptr<EglDisplayResources> registry_display_;
    std::shared_ptr<EglSurfaceResources> draw_, read_;
};

// Private multisampled framebuffer of the current context; left bound.
[[nodiscard]] std::uint32_t CreateMultisampleFramebuffer(EglColorFormat format, std::int32_t depth_bits,
                                                         std::int32_t stencil_bits, std::uint32_t samples,
                                                         std::uint32_t width, std::uint32_t height);
// Resolves color into target and leaves source/target bound for read/draw.
void ResolveMultisampleFramebuffer(std::uint32_t source, std::uint32_t target, std::uint32_t width,
                                   std::uint32_t height);
[[nodiscard]] bool IsNativeAngleEglAvailable() noexcept;
[[nodiscard]] std::unique_ptr<EglApi> CreateNativeAngleEglApi(EglContextTrace trace = {},
                                                              EglDisplayMode mode = EglDisplayMode::headless);

}  // namespace ogplay::gles
