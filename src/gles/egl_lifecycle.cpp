#include "ogplay/gles/egl_lifecycle.h"

#include <array>
#include <bit>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>

#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/rgb_surface_storage.h"
#include <vector>

#if OGPLAY_HAS_ANGLE

#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES3/gl3.h>
#include <cstring>
#endif

namespace ogplay::gles {
EglDisplayMode ResolveEglDisplayMode(AngleBackend backend, EglDisplayMode requested) noexcept {
    if (requested == EglDisplayMode::headless) return requested;
    if (backend.renderer == AngleRenderer::vulkan &&
        (backend.native_platform == AngleNativePlatform::x11 ||
         backend.native_platform == AngleNativePlatform::wayland) &&
        backend.native_display)
        return requested;
    if (backend.device != AngleDevice::hardware) return EglDisplayMode::headless;
    if (backend.renderer == AngleRenderer::metal) return requested;
    if (backend.renderer == AngleRenderer::d3d11 && backend.native_platform == AngleNativePlatform::win32)
        return requested;
    if (backend.renderer == AngleRenderer::vulkan && (backend.native_platform == AngleNativePlatform::android ||
                                                      backend.native_platform == AngleNativePlatform::win32))
        return requested;
    return EglDisplayMode::headless;
}
namespace {

#if OGPLAY_HAS_ANGLE
std::mutex native_display_mutex;
struct DisplayReference final { std::size_t count{}; int major{}, minor{}; };
std::map<EglHandle, DisplayReference> native_display_references;
#endif

[[nodiscard]] std::string_view OperationName(const EglOperation operation) {
    switch (operation) {
    case EglOperation::unavailable:
        return "ANGLE EGL unavailable";
    case EglOperation::get_platform_display:
        return "eglGetPlatformDisplay";
    case EglOperation::initialize:
        return "eglInitialize";
    case EglOperation::choose_config:
        return "eglChooseConfig";
    case EglOperation::bind_api:
        return "eglBindAPI";
    case EglOperation::create_context:
        return "eglCreateContext";
    case EglOperation::create_surface:
        return "eglCreatePbufferSurface";
    case EglOperation::make_current:
        return "eglMakeCurrent";
    }
    return "unknown EGL operation";
}

[[nodiscard]] std::string ErrorMessage(const EglOperation operation,
                                       const std::uint32_t native_error) {
    std::ostringstream stream;
    stream << OperationName(operation);
    if (native_error != 0) {
        stream << " failed (EGL error 0x" << std::hex << std::uppercase
               << native_error << ')';
    }
    return stream.str();
}

[[noreturn]] void ThrowLastError(EglApi& api,
                                 const EglOperation operation) {
    throw EglLifecycleError(operation, api.GetError());
}

std::optional<hal::GpuAdapterInfo> QueryHostDevice(EglApi& api, EglHandle display, AngleBackend backend) {
    if (backend.device != AngleDevice::hardware || (backend.renderer != AngleRenderer::d3d11 && !backend.adapter_luid))
        return std::nullopt;
    auto info = api.DeviceInfo(display, backend.renderer);
    if (backend.adapter_luid && (!info || info->luid != *backend.adapter_luid))
        throw std::runtime_error(std::string(AngleBackendName(backend)) + " adapter mismatch: requested " +
                                 std::to_string(*backend.adapter_luid) + ", actual " +
                                 (info ? std::to_string(info->luid) + " (" + info->name + ")" : "unavailable"));
    return info;
}

#if OGPLAY_HAS_ANGLE

template <typename Target, typename Source>
[[nodiscard]] Target ReinterpretHandle(const Source source) noexcept {
    return reinterpret_cast<Target>(source);
}

[[nodiscard]] EGLint RendererAttribute(const AngleRenderer renderer) {
    switch (renderer) {
    case AngleRenderer::d3d11:
        return EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE;
    case AngleRenderer::vulkan:
        return EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE;
    case AngleRenderer::metal:
        return EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE;
    }
    throw std::invalid_argument("unknown ANGLE renderer");
}

[[nodiscard]] EGLint DeviceAttribute(const AngleDevice device) {
    switch (device) {
    case AngleDevice::hardware:
        return EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE;
    case AngleDevice::swiftshader:
        return EGL_PLATFORM_ANGLE_DEVICE_TYPE_SWIFTSHADER_ANGLE;
    }
    throw std::invalid_argument("unknown ANGLE device");
}

// EGL_OPENGL_ES3_BIT_KHR. ES3-capable configs are preferred, but ANGLE Vulkan exposes only
// ES2 on some drivers (Adreno 640, Vulkan 1.1.128). ES1/ES2 contexts still need a config
// there; an ES3 context then fails explicitly at creation.
constexpr EGLint kEs3RenderableBit = 0x0040;
constexpr EGLint kPbufferRenderableTypes[]{EGL_OPENGL_ES2_BIT | kEs3RenderableBit,
                                           EGL_OPENGL_ES2_BIT};

class NativeAngleEglApi final : public EglApi {
public:
    explicit NativeAngleEglApi(EglContextTrace trace, EglDisplayMode mode) noexcept : trace_(trace), mode_(mode) {}

    EglDisplayMode DisplayMode() const noexcept override { return mode_; }

    std::optional<hal::GpuAdapterInfo> DeviceInfo(EglHandle display, AngleRenderer renderer) const override {
        const auto query_display =
            reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
        const auto query_device =
            reinterpret_cast<PFNEGLQUERYDEVICEATTRIBEXTPROC>(eglGetProcAddress("eglQueryDeviceAttribEXT"));
        EGLAttrib device{};
        if (!query_display || !query_device ||
            !query_display(ReinterpretHandle<EGLDisplay>(display), EGL_DEVICE_EXT, &device) || !device)
            throw std::runtime_error("ANGLE display device query failed");
        const auto attribute = [&](EGLint key) {
            EGLAttrib value{};
            if (!query_device(reinterpret_cast<EGLDeviceEXT>(device), key, &value) || !value)
                throw std::runtime_error("ANGLE device attribute query failed: " + std::to_string(key));
            return reinterpret_cast<void*>(value);
        };
        if (renderer == AngleRenderer::vulkan)
            return hal::DescribeHostVulkanDevice(attribute(EGL_VULKAN_INSTANCE_ANGLE),
                                                 attribute(EGL_VULKAN_PHYSICAL_DEVICE_ANGLE),
                                                 attribute(EGL_VULKAN_GET_INSTANCE_PROC_ADDR));
        return hal::DescribeHostD3d11Device(attribute(EGL_D3D11_DEVICE_ANGLE));
    }
    EglHandle GetPlatformDisplay(const AngleBackend backend) override {
        static_cast<void>(AngleBackendName(backend));
        mode_ = ResolveEglDisplayMode(backend, mode_);
        if (driver_environment_.has_value()) {
            throw std::logic_error(
                "previous ANGLE display initialization is incomplete");
        }
#if OGPLAY_ANGLE_HAS_SWIFTSHADER
        if (backend.device == AngleDevice::swiftshader) {
            const auto icd = hal::HostExecutableDirectory() /
                             "vk_swiftshader_icd.json";
            if (!std::filesystem::is_regular_file(icd)) {
                throw std::runtime_error(
                    "ANGLE SwiftShader ICD is missing beside the executable");
            }
            const auto path = std::filesystem::absolute(icd).string();
            const std::array overrides{
                hal::HostEnvironmentOverride{
                    "VK_DRIVER_FILES", std::optional<std::string>(path)},
                hal::HostEnvironmentOverride{
                    "VK_ICD_FILENAMES", std::optional<std::string>(path)},
            };
            driver_environment_.emplace(overrides);
        }
#endif
        auto device = backend.device;
#if OGPLAY_ANGLE_HAS_SWIFTSHADER
        if (backend.device == AngleDevice::swiftshader) {
            device = AngleDevice::hardware;
        }
#endif
        // Vulkan pbuffers never need a window system surface. Request ANGLE's
        // headless Vulkan display mode so initialization does not depend on
        // xcb/wayland WSI being selected for the host.
        if (backend.renderer == AngleRenderer::vulkan) {
            if (backend.adapter_luid) {
                // The UUIDs are pointers. The EGLint attributes of EXT_platform_base truncate them on x64.
                // Win32 is ANGLE's default WSI. An explicit display key separates adapters in ANGLE's cache.
                vulkan_id_ = hal::HostVulkanAdapterId(*backend.adapter_luid);
                if (!vulkan_id_)
                    throw std::runtime_error("Vulkan adapter mismatch: no physical device for LUID " +
                                             std::to_string(*backend.adapter_luid));
                const auto get_display =
                    reinterpret_cast<PFNEGLGETPLATFORMDISPLAYPROC>(eglGetProcAddress("eglGetPlatformDisplay"));
                if (!get_display) throw std::runtime_error("ANGLE Vulkan requires pointer-sized display attributes");
                std::vector<EGLAttrib> attributes{EGL_PLATFORM_ANGLE_TYPE_ANGLE,
                                                  EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
                                                  EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE,
                                                  DeviceAttribute(device),
                                                  EGL_PLATFORM_ANGLE_DISPLAY_KEY_ANGLE,
                                                  static_cast<EGLAttrib>(*backend.adapter_luid),
                                                  EGL_PLATFORM_ANGLE_VULKAN_DEVICE_UUID_ANGLE,
                                                  reinterpret_cast<EGLAttrib>(vulkan_id_->device.data()),
                                                  EGL_PLATFORM_ANGLE_VULKAN_DRIVER_UUID_ANGLE,
                                                  reinterpret_cast<EGLAttrib>(vulkan_id_->driver.data())};
                if (mode_ == EglDisplayMode::headless)
                    attributes.insert(attributes.end(), {EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE,
                                                         EGL_PLATFORM_VULKAN_DISPLAY_MODE_HEADLESS_ANGLE});
                attributes.push_back(EGL_NONE);
                return ReinterpretHandle<EglHandle>(get_display(EGL_PLATFORM_ANGLE_ANGLE, nullptr, attributes.data()));
            }
            if (mode_ == EglDisplayMode::window && backend.native_platform == AngleNativePlatform::win32) {
                const EGLint attributes[]{EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
                                          EGL_NONE};
                return ReinterpretHandle<EglHandle>(
                    eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, nullptr, attributes));
            }
            EGLint platform = EGL_PLATFORM_VULKAN_DISPLAY_MODE_HEADLESS_ANGLE;
            void* native_display = nullptr;
            if (mode_ == EglDisplayMode::window) {
                if (backend.native_platform == AngleNativePlatform::android) {
                    platform = EGL_PLATFORM_ANDROID_KHR;
                } else {
                    platform = backend.native_platform == AngleNativePlatform::wayland ? EGL_PLATFORM_WAYLAND_KHR
                                                                                       : EGL_PLATFORM_X11_KHR;
                    native_display = backend.native_display;
                }
            }
            const EGLint attributes[]{EGL_PLATFORM_ANGLE_TYPE_ANGLE,
                                      RendererAttribute(backend.renderer),
                                      EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE,
                                      DeviceAttribute(device),
                                      EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE,
                                      platform,
                                      EGL_NONE};
            const auto display = ReinterpretHandle<EglHandle>(
                eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, native_display, attributes));
            if (display == 0) {
                driver_environment_.reset();
            }
            return display;
        }
        std::vector<EGLint> attributes{EGL_PLATFORM_ANGLE_TYPE_ANGLE, RendererAttribute(backend.renderer),
                                       EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, DeviceAttribute(device)};
        if (backend.adapter_luid) {
            const auto luid = *backend.adapter_luid;
            attributes.insert(attributes.end(), {EGL_PLATFORM_ANGLE_D3D_LUID_HIGH_ANGLE,
                                                 std::bit_cast<EGLint>(static_cast<std::uint32_t>(luid >> 32)),
                                                 EGL_PLATFORM_ANGLE_D3D_LUID_LOW_ANGLE,
                                                 std::bit_cast<EGLint>(static_cast<std::uint32_t>(luid))});
        }
        attributes.push_back(EGL_NONE);
        const auto display = ReinterpretHandle<EglHandle>(
            eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, nullptr, attributes.data()));
        if (display == 0) {
            driver_environment_.reset();
        }
        return display;
    }

    bool Initialize(const EglHandle display, int& major, int& minor) override {
        std::scoped_lock lock(native_display_mutex);
        auto& reference = native_display_references[display];
        if (reference.count != 0U) {
            ++reference.count;
            major = reference.major; minor = reference.minor;
            driver_environment_.reset();
            return true;
        }
        EGLint native_major{};
        EGLint native_minor{};
        const auto result = eglInitialize(ReinterpretHandle<EGLDisplay>(display),
                                          &native_major, &native_minor);
        driver_environment_.reset();
        major = native_major;
        minor = native_minor;
        if (result == EGL_TRUE) reference = {1U, major, minor};
        else native_display_references.erase(display);
        return result == EGL_TRUE;
    }

    bool ChoosePbufferConfig(const EglHandle display,
                             EglHandle& config) override {
        config = 0;
        for (const EGLint renderable : kPbufferRenderableTypes) {
            const EGLint attributes[]{EGL_SURFACE_TYPE,
                                      EGL_PBUFFER_BIT | (mode_ == EglDisplayMode::window ? EGL_WINDOW_BIT : 0),
                                      EGL_RENDERABLE_TYPE,
                                      renderable,
                                      EGL_RED_SIZE,
                                      8,
                                      EGL_GREEN_SIZE,
                                      8,
                                      EGL_BLUE_SIZE,
                                      8,
                                      EGL_ALPHA_SIZE,
                                      8,
                                      EGL_DEPTH_SIZE,
                                      24,
                                      EGL_STENCIL_SIZE,
                                      8,
                                      EGL_NONE};
            EGLConfig native_config{};
            EGLint count{};
            if (eglChooseConfig(ReinterpretHandle<EGLDisplay>(display), attributes,
                                &native_config, 1, &count) != EGL_TRUE) {
                return false;
            }
            if (count > 0) {
                config = ReinterpretHandle<EglHandle>(native_config);
                return true;
            }
        }
        return false;
    }

    bool BindOpenGlesApi() override {
        return eglBindAPI(EGL_OPENGL_ES_API) == EGL_TRUE;
    }

    EglHandle CreateContext(const EglHandle display, const EglHandle config,
                            const int client_version,
                            const EglHandle share_context) override {
        const EGLint attributes[]{EGL_CONTEXT_CLIENT_VERSION, client_version,
                                  EGL_NONE};
        const auto context = ReinterpretHandle<EglHandle>(
            eglCreateContext(ReinterpretHandle<EGLDisplay>(display), ReinterpretHandle<EGLConfig>(config),
                             ReinterpretHandle<EGLContext>(share_context), attributes));
        if (context && trace_.sink)
            trace_.sink(trace_.owner, "create", trace_.purpose, display, context, share_context);
        return context;
    }

    EglHandle CreatePbufferSurface(const EglHandle display,
                                   const EglHandle config,
                                   const std::uint32_t width,
                                   const std::uint32_t height) override {
        const EGLint attributes[]{EGL_WIDTH, static_cast<EGLint>(width),
                                  EGL_HEIGHT, static_cast<EGLint>(height),
                                  EGL_NONE};
        return ReinterpretHandle<EglHandle>(eglCreatePbufferSurface(
            ReinterpretHandle<EGLDisplay>(display),
            ReinterpretHandle<EGLConfig>(config), attributes));
    }

    bool MakeCurrent(const EglHandle display, const EglHandle draw_surface,
                     const EglHandle read_surface,
                     const EglHandle context) override {
        const auto previous = trace_.sink ? ReinterpretHandle<EglHandle>(eglGetCurrentContext()) : 0;
        const auto previous_display = previous ? ReinterpretHandle<EglHandle>(eglGetCurrentDisplay()) : 0;
        const bool bound =
            eglMakeCurrent(ReinterpretHandle<EGLDisplay>(display), ReinterpretHandle<EGLSurface>(draw_surface),
                           ReinterpretHandle<EGLSurface>(read_surface),
                           ReinterpretHandle<EGLContext>(context)) == EGL_TRUE;
        if (bound && trace_.sink) {
            if (context && (context != previous || display != previous_display))
                trace_.sink(trace_.owner, "make-current", trace_.purpose, display, context, previous);
            else if (!context && previous)
                trace_.sink(trace_.owner, "release-current", trace_.purpose, previous_display, previous, 0);
        }
        return bound;
    }

    bool DestroySurface(const EglHandle display,
                        const EglHandle surface) override {
        return eglDestroySurface(ReinterpretHandle<EGLDisplay>(display),
                                 ReinterpretHandle<EGLSurface>(surface)) == EGL_TRUE;
    }

    bool DestroyContext(const EglHandle display,
                        const EglHandle context) override {
        const bool destroyed = eglDestroyContext(ReinterpretHandle<EGLDisplay>(display),
                                                 ReinterpretHandle<EGLContext>(context)) == EGL_TRUE;
        if (destroyed && trace_.sink) trace_.sink(trace_.owner, "destroy", trace_.purpose, display, context, 0);
        return destroyed;
    }

    bool Terminate(const EglHandle display) override {
        std::scoped_lock lock(native_display_mutex);
        const auto found = native_display_references.find(display);
        if (found != native_display_references.end()) {
            if (--found->second.count != 0U) return true;
            native_display_references.erase(found);
        }
        return eglTerminate(ReinterpretHandle<EGLDisplay>(display)) == EGL_TRUE;
    }

    std::uint32_t GetError() override {
        return static_cast<std::uint32_t>(eglGetError());
    }

private:
    EglContextTrace trace_;
    EglDisplayMode mode_;
    std::optional<hal::ScopedHostEnvironment> driver_environment_;
    std::optional<hal::VulkanAdapterId> vulkan_id_;
};

#endif

}  // namespace

EglLifecycleError::EglLifecycleError(const EglOperation operation,
                                     const std::uint32_t native_error)
    : std::runtime_error(ErrorMessage(operation, native_error)),
      operation_(operation), native_error_(native_error) {}

EglOperation EglLifecycleError::Operation() const noexcept {
    return operation_;
}

std::uint32_t EglLifecycleError::NativeError() const noexcept {
    return native_error_;
}

EglLifecycle::EglLifecycle(EglApi& api, EglContextInfo info) noexcept
    : api_(&api), info_(std::move(info)) {}

std::shared_ptr<EglDisplayResources> EglDisplayResources::Create(const AngleBackend backend, EglContextTrace trace,
                                                                 EglDisplayMode mode) {
    auto result = std::shared_ptr<EglDisplayResources>(new EglDisplayResources);
    result->mode_ = mode;
    result->api_ = CreateNativeAngleEglApi(trace, mode);
    result->info_.backend = backend;
    result->display_ = result->api_->GetPlatformDisplay(backend);
    result->mode_ = result->api_->DisplayMode();
    result->info_.display_mode = result->mode_;
    if (!result->display_) ThrowLastError(*result->api_, EglOperation::get_platform_display);
    if (!result->api_->Initialize(result->display_, result->info_.egl_major,
                                  result->info_.egl_minor))
        ThrowLastError(*result->api_, EglOperation::initialize);
    result->initialized_ = true;
    result->info_.host_device = QueryHostDevice(*result->api_, result->display_, backend);
    if (!result->api_->ChoosePbufferConfig(result->display_, result->config_))
        ThrowLastError(*result->api_, EglOperation::choose_config);
#if OGPLAY_HAS_ANGLE
    const auto native_display = ReinterpretHandle<EGLDisplay>(result->display_);
    // The RGB config must serve the same client versions as the RGBA one.
    EGLint renderable{};
    if (!eglGetConfigAttrib(native_display, ReinterpretHandle<EGLConfig>(result->config_),
                            EGL_RENDERABLE_TYPE, &renderable))
        ThrowLastError(*result->api_, EglOperation::choose_config);
    renderable &= EGL_OPENGL_ES2_BIT | kEs3RenderableBit;
    // Alpha size in eglChooseConfig is a minimum. Select an exact RGB format
    // from the returned candidates instead of relabelling an RGBA config.
    const EGLint attributes[]{EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, renderable, EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLint count{};
    if (!eglChooseConfig(native_display, attributes, nullptr, 0, &count))
        ThrowLastError(*result->api_, EglOperation::choose_config);
    std::vector<EGLConfig> candidates(static_cast<std::size_t>(count));
    if (count && !eglChooseConfig(native_display, attributes, candidates.data(), count, &count))
        ThrowLastError(*result->api_, EglOperation::choose_config);
    for (const auto candidate : candidates) {
        const auto handle = ReinterpretHandle<EglHandle>(candidate);
        EGLint alpha{}, red{}, green{}, blue{}, samples{};
        if (!eglGetConfigAttrib(native_display, candidate, EGL_ALPHA_SIZE, &alpha) ||
            !eglGetConfigAttrib(native_display, candidate, EGL_RED_SIZE, &red) ||
            !eglGetConfigAttrib(native_display, candidate, EGL_GREEN_SIZE, &green) ||
            !eglGetConfigAttrib(native_display, candidate, EGL_BLUE_SIZE, &blue) ||
            !eglGetConfigAttrib(native_display, candidate, EGL_SAMPLES, &samples))
            ThrowLastError(*result->api_, EglOperation::choose_config);
        if (alpha == 0 && red == 8 && green == 8 && blue == 8 && samples == 0) {
            result->rgb_config_ = handle;
            break;
        }
    }
    const EGLint packed_attributes[]{EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,EGL_RED_SIZE,5,EGL_GREEN_SIZE,6,
        EGL_BLUE_SIZE,5,EGL_ALPHA_SIZE,0,EGL_NONE};
    EGLint packed_count{};
    EGLint packed_depth{-1}, packed_stencil{-1};
    if (eglChooseConfig(native_display,packed_attributes,nullptr,0,&packed_count)) {
        std::vector<EGLConfig> packed(static_cast<std::size_t>(packed_count));
        if (packed_count && eglChooseConfig(native_display,packed_attributes,packed.data(),packed_count,&packed_count)) {
            for (const auto candidate : packed) {
                EGLint r{},g{},b{},a{},samples{},depth{},stencil{};
                if (eglGetConfigAttrib(native_display,candidate,EGL_RED_SIZE,&r) &&
                    eglGetConfigAttrib(native_display,candidate,EGL_GREEN_SIZE,&g) &&
                    eglGetConfigAttrib(native_display,candidate,EGL_BLUE_SIZE,&b) &&
                    eglGetConfigAttrib(native_display,candidate,EGL_ALPHA_SIZE,&a) &&
                    eglGetConfigAttrib(native_display,candidate,EGL_SAMPLES,&samples) &&
                    eglGetConfigAttrib(native_display,candidate,EGL_DEPTH_SIZE,&depth) &&
                    eglGetConfigAttrib(native_display,candidate,EGL_STENCIL_SIZE,&stencil) &&
                    r==5 && g==6 && b==5 && a==0 && samples==0) {
                    // EGL sorts depth/stencil ascending. Retain the most capable
                    // native backing instead of discarding it for the first D0/S0.
                    if (stencil > packed_stencil ||
                        (stencil == packed_stencil && depth > packed_depth)) {
                        result->rgb565_config_=ReinterpretHandle<EglHandle>(candidate);
                        packed_depth=depth; packed_stencil=stencil;
                    }
                }
            }
        }
    }
    if (!result->rgb_config_ && backend.renderer == AngleRenderer::metal &&
        hal::HasRgbSurfaceStorage() &&
        (" " + result->Extensions() + " ").find(" EGL_ANGLE_iosurface_client_buffer ") != std::string::npos) {
        result->rgb_config_ = result->config_;
        result->rgb_client_buffer_ = true;
    }
#endif
    if (!result->rgb565_config_) result->InitializePackedRgbSupport();
    InitializeMultisampleSupport(result);
    return result;
}

EglDisplayResources::~EglDisplayResources() {
    if (initialized_) static_cast<void>(api_->Terminate(display_));
}

std::shared_ptr<EglSurfaceResources> EglSurfaceResources::Create(
    std::shared_ptr<EglDisplayResources> display, const std::uint32_t width,
    const std::uint32_t height, const std::uint32_t texture_format, const bool mipmap,
    const bool rgb) {
    return Create(std::move(display),width,height,texture_format,mipmap,
                  rgb ? EglColorFormat::rgb888 : EglColorFormat::rgba8888);
}

std::shared_ptr<EglSurfaceResources> EglSurfaceResources::Create(
    std::shared_ptr<EglDisplayResources> display, const std::uint32_t width,
    const std::uint32_t height, const std::uint32_t texture_format,
    const bool mipmap, const EglColorFormat format) {
    const bool rgb = format == EglColorFormat::rgb888;
    if (format == EglColorFormat::rgb565 && !display->SupportsRgb565Surface())
        throw EglLifecycleError(EglOperation::create_surface,0x3005U);
    if (format == EglColorFormat::rgb565 && (texture_format != 0x305CU || mipmap))
        throw EglLifecycleError(EglOperation::create_surface,0x3009U);
    auto result = std::shared_ptr<EglSurfaceResources>(new EglSurfaceResources);
    result->display_ = std::move(display);
    result->width_ = width; result->height_ = height;
    auto& api = result->display_->Api();
    if (rgb && !result->display_->SupportsRgbSurface())
        throw EglLifecycleError(EglOperation::create_surface, 0x3005U);
#if OGPLAY_HAS_ANGLE
    if (rgb && result->display_->rgb_client_buffer_) {
        if (texture_format != EGL_NO_TEXTURE || mipmap)
            throw EglLifecycleError(EglOperation::create_surface, EGL_BAD_MATCH);
        result->rgb_storage_ = hal::CreateRgbSurfaceStorage(width, height);
        const EGLint attributes[]{EGL_WIDTH, static_cast<EGLint>(width),
            EGL_HEIGHT, static_cast<EGLint>(height), EGL_IOSURFACE_PLANE_ANGLE, 0,
            EGL_TEXTURE_TARGET, EGL_TEXTURE_2D, EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA,
            EGL_TEXTURE_INTERNAL_FORMAT_ANGLE, 0x1907 /* GL_RGB */,
            EGL_TEXTURE_TYPE_ANGLE, 0x1401 /* GL_UNSIGNED_BYTE */, EGL_NONE};
        result->texture_bindable_ = result->display_->WindowCapable();
        result->surface_ = ReinterpretHandle<EglHandle>(eglCreatePbufferFromClientBuffer(
            ReinterpretHandle<EGLDisplay>(result->Display()), EGL_IOSURFACE_ANGLE,
            result->rgb_storage_->NativeBuffer(),
            ReinterpretHandle<EGLConfig>(result->display_->Config(true)), attributes));
    } else {
        EGLint bindable{};
        const bool rgba = format == EglColorFormat::rgba8888;
        const auto native_display = ReinterpretHandle<EGLDisplay>(result->Display());
        const auto config = ReinterpretHandle<EGLConfig>(result->display_->Config(format));
        if (result->display_->WindowCapable() && texture_format == EGL_NO_TEXTURE)
            eglGetConfigAttrib(native_display, config, rgba ? EGL_BIND_TO_TEXTURE_RGBA : EGL_BIND_TO_TEXTURE_RGB,
                               &bindable);
        auto storage_texture_format = bindable ? (rgba ? EGL_TEXTURE_RGBA : EGL_TEXTURE_RGB) : texture_format;
        // Win32 Vulkan may back an alpha-less RGB888 config with an RGBA texture.
        // Only change our private sampling attachment, never a guest texture request.
        const auto& backend = result->display_->Info().backend;
        if (rgb && !bindable && result->display_->WindowCapable() && texture_format == EGL_NO_TEXTURE &&
            backend.native_platform == AngleNativePlatform::win32 && backend.renderer == AngleRenderer::vulkan &&
            eglGetConfigAttrib(native_display, config, EGL_BIND_TO_TEXTURE_RGBA, &bindable) && bindable)
            storage_texture_format = EGL_TEXTURE_RGBA;
        result->texture_bindable_ = storage_texture_format != EGL_NO_TEXTURE;
        const EGLint attributes[]{EGL_WIDTH,
                                  static_cast<EGLint>(width),
                                  EGL_HEIGHT,
                                  static_cast<EGLint>(height),
                                  EGL_TEXTURE_FORMAT,
                                  static_cast<EGLint>(storage_texture_format),
                                  EGL_TEXTURE_TARGET,
                                  storage_texture_format == EGL_NO_TEXTURE ? EGL_NO_TEXTURE : EGL_TEXTURE_2D,
                                  EGL_MIPMAP_TEXTURE,
                                  mipmap ? EGL_TRUE : EGL_FALSE,
                                  EGL_NONE};
        result->surface_ = ReinterpretHandle<EglHandle>(
            eglCreatePbufferSurface(ReinterpretHandle<EGLDisplay>(result->Display()),
                                    ReinterpretHandle<EGLConfig>(result->display_->Config(format)), attributes));
    }
#else
    static_cast<void>(texture_format); static_cast<void>(mipmap);
    result->surface_ = api.CreatePbufferSurface(result->Display(), result->display_->Config(rgb), width, height);
#endif
    if (!result->surface_) ThrowLastError(api, EglOperation::create_surface);
    if (format == EglColorFormat::rgb565 && result->display_->UsesPackedRgbFramebuffer()) {
        result->packed_rgb_image_ = result->display_->CreatePackedRgbImage(width,height,result->rgb_storage_);
        if (result->display_->HasPackedDepthStencil())
            result->packed_depth_image_ = result->display_->CreatePackedDepthStencilImage(width,height,result->depth_storage_);
    }
    return result;
}

EglSurfaceResources::~EglSurfaceResources() {
    if (packed_depth_image_) display_->DestroyImage(packed_depth_image_);
    if (packed_rgb_image_) display_->DestroyImage(packed_rgb_image_);
    if (surface_) static_cast<void>(display_->Api().DestroySurface(Display(), surface_));
}

#if OGPLAY_HAS_ANGLE
namespace {
template <typename Function> Function EglExtension(const char* name) {
    const auto function = reinterpret_cast<Function>(eglGetProcAddress(name));
    if (!function) throw EglLifecycleError(EglOperation::unavailable, EGL_BAD_MATCH);
    return function;
}
void CheckEgl(const EGLBoolean result, EglApi& api) {
    if (result != EGL_TRUE) ThrowLastError(api, EglOperation::unavailable);
}
}
#endif

std::uint32_t CreateMultisampleFramebuffer(const EglColorFormat format, const std::int32_t depth_bits,
                                           const std::int32_t stencil_bits, const std::uint32_t samples,
                                           const std::uint32_t width, const std::uint32_t height) {
#if OGPLAY_HAS_ANGLE
    const auto storage =
        EglExtension<void (*)(GLenum, GLsizei, GLenum, GLsizei, GLsizei)>("glRenderbufferStorageMultisampleANGLE");
    GLint old_renderbuffer{};
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &old_renderbuffer);
    std::array<GLuint, 2> renderbuffers{};
    GLuint framebuffer{};
    glGenRenderbuffers(2, renderbuffers.data());
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    const auto attach = [&](const GLuint renderbuffer, const GLenum internal_format) {
        glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
        storage(GL_RENDERBUFFER, static_cast<GLsizei>(samples), internal_format, static_cast<GLsizei>(width),
                static_cast<GLsizei>(height));
    };
    attach(renderbuffers[0], format == EglColorFormat::rgb565   ? GL_RGB565
                             : format == EglColorFormat::rgb888 ? 0x8051U /* GL_RGB8 */
                                                                : 0x8058U /* GL_RGBA8 */);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffers[0]);
    if (depth_bits > 0 || stencil_bits > 0) {
        attach(renderbuffers[1], 0x88F0U /* GL_DEPTH24_STENCIL8 */);
        if (depth_bits > 0)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, renderbuffers[1]);
        if (stencil_bits > 0)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, renderbuffers[1]);
    }
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    // Attachments keep the storage; the names must never meet guest renderbuffer names.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(old_renderbuffer));
    glDeleteRenderbuffers(2, renderbuffers.data());
    const auto error = glGetError();
    if (!complete || error != GL_NO_ERROR) {
        glDeleteFramebuffers(1, &framebuffer);
        throw EglLifecycleError(EglOperation::create_surface,
                                error == GL_OUT_OF_MEMORY ? EGL_BAD_ALLOC : EGL_BAD_MATCH);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    return framebuffer;
#else
    static_cast<void>(format);
    static_cast<void>(depth_bits);
    static_cast<void>(stencil_bits);
    static_cast<void>(samples);
    static_cast<void>(width);
    static_cast<void>(height);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void ResolveMultisampleFramebuffer(const std::uint32_t source, const std::uint32_t target, const std::uint32_t width,
                                   const std::uint32_t height) {
#if OGPLAY_HAS_ANGLE
    const auto blit =
        EglExtension<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)>(
            "glBlitFramebufferANGLE");
    const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    if (scissor) glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(0x8CA8U /* GL_READ_FRAMEBUFFER */, source);
    glBindFramebuffer(0x8CA9U /* GL_DRAW_FRAMEBUFFER */, target);
    const auto right = static_cast<GLint>(width), top = static_cast<GLint>(height);
    blit(0, 0, right, top, 0, 0, right, top, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor) glEnable(GL_SCISSOR_TEST);
#else
    static_cast<void>(source);
    static_cast<void>(target);
    static_cast<void>(width);
    static_cast<void>(height);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

EglHandle EglDisplayResources::Config(EglColorFormat format) const noexcept {
    if (format == EglColorFormat::rgb888) return rgb_config_;
    if (format == EglColorFormat::rgb565) return rgb565_config_ ? rgb565_config_ : config_;
    return config_;
}

EglHandle EglDisplayResources::CreatePackedRgbImage(std::uint32_t width,std::uint32_t height,
    std::unique_ptr<hal::RgbSurfaceStorage>& storage) {
    return CreatePackedImage(width,height,storage,false);
}
EglHandle EglDisplayResources::CreatePackedDepthStencilImage(std::uint32_t width,std::uint32_t height,
    std::unique_ptr<hal::RgbSurfaceStorage>& storage) {
    return CreatePackedImage(width,height,storage,true);
}
EglHandle EglDisplayResources::CreatePackedImage(std::uint32_t width,std::uint32_t height,
    std::unique_ptr<hal::RgbSurfaceStorage>& storage, bool depth_stencil) {
#if OGPLAY_HAS_ANGLE
    storage = depth_stencil ? hal::CreatePackedDepthStencilStorage(packed_rgb_device_,width,height)
                            : hal::CreatePackedRgbSurfaceStorage(packed_rgb_device_,width,height);
    const EGLint attributes[]{EGL_TEXTURE_INTERNAL_FORMAT_ANGLE,depth_stencil ? GL_DEPTH24_STENCIL8 : GL_RGB565,EGL_NONE};
    const auto image = EglExtension<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR")(
        ReinterpretHandle<EGLDisplay>(display_),EGL_NO_CONTEXT,EGL_METAL_TEXTURE_ANGLE,
        storage->NativeBuffer(),attributes);
    if (!image) ThrowLastError(*api_,EglOperation::create_surface);
    return ReinterpretHandle<EglHandle>(image);
#else
    static_cast<void>(width);static_cast<void>(height);static_cast<void>(storage);static_cast<void>(depth_stencil);
    throw EglLifecycleError(EglOperation::unavailable,0);
#endif
}

void EglDisplayResources::InitializePackedRgbSupport() {
#if OGPLAY_HAS_ANGLE
    if (info_.backend.renderer != AngleRenderer::metal || !hal::HasPackedRgbSurfaceStorage() ||
        Extensions().find("EGL_ANGLE_metal_texture_client_buffer") == std::string::npos) return;
    const auto d=ReinterpretHandle<EGLDisplay>(display_);
    EGLAttrib device{},metal{};
    auto qd=EglExtension<PFNEGLQUERYDISPLAYATTRIBEXTPROC>("eglQueryDisplayAttribEXT");
    auto qa=EglExtension<PFNEGLQUERYDEVICEATTRIBEXTPROC>("eglQueryDeviceAttribEXT");
    if (!qd(d,EGL_DEVICE_EXT,&device) || !qa(reinterpret_cast<EGLDeviceEXT>(device),EGL_METAL_DEVICE_ANGLE,&metal)) return;
    packed_rgb_device_=reinterpret_cast<void*>(metal);
    const auto old_d=eglGetCurrentDisplay(); const auto old_c=eglGetCurrentContext();
    const auto old_draw=eglGetCurrentSurface(EGL_DRAW); const auto old_read=eglGetCurrentSurface(EGL_READ);
    EglHandle context{},surface{},image{},depth_image{};
    std::unique_ptr<hal::RgbSurfaceStorage> depth_storage;
    std::unique_ptr<hal::RgbSurfaceStorage> storage;
    bool supported{};
    try {
        context=api_->CreateContext(display_,config_,2,0);
        surface=api_->CreatePbufferSurface(display_,config_,2,2);
        if (!context || !surface || !api_->MakeCurrent(display_,surface,surface,context))
            throw EglLifecycleError(EglOperation::make_current,api_->GetError());
        const auto extensions=reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        if (!extensions || !std::strstr(extensions,"GL_OES_EGL_image") || !std::strstr(extensions,"GL_ANGLE_framebuffer_blit"))
            throw EglLifecycleError(EglOperation::unavailable,EGL_BAD_MATCH);
        image=CreatePackedRgbImage(2,2,storage);
        GLuint fbo{},rb{};glGenFramebuffers(1,&fbo);glGenRenderbuffers(1,&rb);
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);glBindRenderbuffer(GL_RENDERBUFFER,rb);
        auto bind=reinterpret_cast<void(*)(GLenum,void*)>(eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES"));
        bind(GL_RENDERBUFFER,reinterpret_cast<void*>(image));
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,rb);
        GLint r{},g{},b{},a{};
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_RED_SIZE,&r);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_GREEN_SIZE,&g);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_BLUE_SIZE,&b);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_ALPHA_SIZE,&a);
        const bool complete=glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE;
        glDisable(GL_DITHER);glClearColor(.1f,.2f,.3f,.2f);glClear(GL_COLOR_BUFFER_BIT);
        std::array<GLubyte,4> px{};glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px.data());
        supported=complete && r==5 && g==6 && b==5 && a==0 && px[0]>=24 && px[0]<=25 &&
            px[1]>=51 && px[1]<=53 && px[2]>=74 && px[2]<=75 && px[3]==255 && glGetError()==GL_NO_ERROR;
        if (supported) {
            GLuint depth_rb{};
            try {
                depth_image=CreatePackedDepthStencilImage(2,2,depth_storage);
                glGenRenderbuffers(1,&depth_rb);glBindRenderbuffer(GL_RENDERBUFFER,depth_rb);
                bind(GL_RENDERBUFFER,reinterpret_cast<void*>(depth_image));
                glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,depth_rb);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_STENCIL_ATTACHMENT,GL_RENDERBUFFER,depth_rb);
                GLint depth{},stencil{};
                glGetIntegerv(GL_DEPTH_BITS,&depth);glGetIntegerv(GL_STENCIL_BITS,&stencil);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE &&
                    glGetError()==GL_NO_ERROR && depth==24 && stencil==8) {
                    packed_depth_bits_=depth;packed_stencil_bits_=stencil;
                }
            } catch (const std::exception&) { for (unsigned drain=0;drain<8 && glGetError()!=GL_NO_ERROR;++drain) {} }
            if (depth_rb) glDeleteRenderbuffers(1,&depth_rb);
        }
        glDeleteFramebuffers(1,&fbo);glDeleteRenderbuffers(1,&rb);
    } catch (const std::exception&) { supported=false; }
    if (depth_image) DestroyImage(depth_image);
    depth_storage.reset();
    if (image) DestroyImage(image);
    storage.reset();
    if (old_c!=EGL_NO_CONTEXT) eglMakeCurrent(old_d,old_draw,old_read,old_c);
    else api_->MakeCurrent(display_,0,0,0);
    if (surface) api_->DestroySurface(display_,surface);
    if (context) api_->DestroyContext(display_,context);
    packed_rgb_framebuffer_=supported;
#endif
}

void EglDisplayResources::InitializeMultisampleSupport(const std::shared_ptr<EglDisplayResources>& display) {
#if OGPLAY_HAS_ANGLE
    constexpr GLsizei kSamples = 4;
    constexpr GLsizei kSize = 4;
    auto& api = display->Api();
    for (const auto format : {EglColorFormat::rgba8888, EglColorFormat::rgb888, EglColorFormat::rgb565}) {
        if ((format == EglColorFormat::rgb888 && !display->SupportsRgbSurface()) ||
            (format == EglColorFormat::rgb565 && !display->SupportsRgb565Surface()))
            continue;
        const auto old_display = eglGetCurrentDisplay();
        const auto old_context = eglGetCurrentContext();
        const auto old_draw = eglGetCurrentSurface(EGL_DRAW), old_read = eglGetCurrentSurface(EGL_READ);
        EglHandle context{};
        std::shared_ptr<EglSurfaceResources> surface;
        bool supported{};
        try {
            surface = EglSurfaceResources::Create(display, kSize, kSize, EGL_NO_TEXTURE, false, format);
            context = api.CreateContext(display->Display(), display->Config(format), 2, 0);
            if (!context || !api.MakeCurrent(display->Display(), surface->Surface(), surface->Surface(), context))
                throw EglLifecycleError(EglOperation::make_current, api.GetError());
            const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
            if (!extensions || !std::strstr(extensions, "GL_ANGLE_framebuffer_multisample") ||
                !std::strstr(extensions, "GL_ANGLE_framebuffer_blit") ||
                !std::strstr(extensions, "GL_OES_rgb8_rgba8") ||
                !std::strstr(extensions, "GL_OES_packed_depth_stencil"))
                throw EglLifecycleError(EglOperation::unavailable, EGL_BAD_MATCH);
            GLuint target{}, imported{};
            if (surface->PackedRgbImage()) {
                glGenFramebuffers(1, &target);
                glGenRenderbuffers(1, &imported);
                glBindFramebuffer(GL_FRAMEBUFFER, target);
                glBindRenderbuffer(GL_RENDERBUFFER, imported);
                EglExtension<void (*)(GLenum, void*)>("glEGLImageTargetRenderbufferStorageOES")(
                    GL_RENDERBUFFER, reinterpret_cast<void*>(surface->PackedRgbImage()));
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, imported);
            }
            const auto multisampled = CreateMultisampleFramebuffer(
                format, display->ConfigAttribute(EGL_DEPTH_SIZE, format),
                display->ConfigAttribute(EGL_STENCIL_SIZE, format), kSamples, kSize, kSize);
            GLint samples{};
            glGetIntegerv(GL_SAMPLES, &samples);
            glDisable(GL_DITHER);
            glClearColor(.1f, .2f, .3f, .2f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            ResolveMultisampleFramebuffer(multisampled, target, kSize, kSize);
            glBindFramebuffer(GL_FRAMEBUFFER, target);
            std::array<GLubyte, 4> pixel{};
            glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
            const bool pixel_supported =
                format == EglColorFormat::rgb565
                    ? pixel[0] >= 24 && pixel[0] <= 25 && pixel[1] >= 49 && pixel[1] <= 53 && pixel[2] >= 74 &&
                          pixel[2] <= 75 && pixel[3] == 255
                    : pixel[0] >= 24 && pixel[0] <= 27 && pixel[1] >= 50 && pixel[1] <= 53 && pixel[2] >= 73 &&
                          pixel[2] <= 78 &&
                          (format == EglColorFormat::rgba8888 ? pixel[3] >= 50 && pixel[3] <= 52 : pixel[3] == 255);
            supported = glGetError() == GL_NO_ERROR && samples == kSamples && pixel_supported;
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &multisampled);
            glDeleteFramebuffers(1, &target);
            glDeleteRenderbuffers(1, &imported);
        } catch (const std::exception&) {
            supported = false;
        }
        if (old_context != EGL_NO_CONTEXT)
            eglMakeCurrent(old_display, old_draw, old_read, old_context);
        else
            api.MakeCurrent(display->Display(), 0, 0, 0);
        if (context) api.DestroyContext(display->Display(), context);
        display->multisample_counts_[static_cast<std::size_t>(format)] = supported ? kSamples : 0U;
    }
#else
    static_cast<void>(display);
#endif
}

std::int32_t EglDisplayResources::ConfigAttribute(std::uint32_t name,EglColorFormat format) const {
#if OGPLAY_HAS_ANGLE
    if (format != EglColorFormat::rgb565) return ConfigAttribute(name,format==EglColorFormat::rgb888);
    if (!SupportsRgb565Surface()) throw EglLifecycleError(EglOperation::choose_config,EGL_BAD_CONFIG);
    if (packed_rgb_framebuffer_) {
        switch (name) {
        case EGL_RED_SIZE: case EGL_BLUE_SIZE:return 5;
        case EGL_GREEN_SIZE:return 6;
        case EGL_BUFFER_SIZE:return 16;
        case EGL_RENDERABLE_TYPE:case EGL_CONFORMANT:return EGL_OPENGL_ES2_BIT;
        case EGL_DEPTH_SIZE:return packed_depth_bits_;
        case EGL_STENCIL_SIZE:return packed_stencil_bits_;
        case EGL_ALPHA_SIZE:case EGL_SAMPLES:
        case EGL_SAMPLE_BUFFERS:case EGL_BIND_TO_TEXTURE_RGB:case EGL_BIND_TO_TEXTURE_RGBA:return 0;
        default:break;
        }
    }
    EGLint value{};CheckEgl(eglGetConfigAttrib(ReinterpretHandle<EGLDisplay>(display_),
        ReinterpretHandle<EGLConfig>(Config(format)),static_cast<EGLint>(name),&value),*api_);return value;
#else
    static_cast<void>(name);static_cast<void>(format);throw EglLifecycleError(EglOperation::unavailable,0);
#endif
}

std::string EglDisplayResources::Extensions() const {
#if OGPLAY_HAS_ANGLE
    const auto* text = eglQueryString(ReinterpretHandle<EGLDisplay>(display_), EGL_EXTENSIONS);
    if (!text) ThrowLastError(*api_, EglOperation::unavailable);
    return text;
#else
    return {};
#endif
}

std::int32_t EglDisplayResources::ConfigAttribute(const std::uint32_t name, const bool rgb) const {
#if OGPLAY_HAS_ANGLE
    if (rgb && !SupportsRgbSurface()) throw EglLifecycleError(EglOperation::choose_config, EGL_BAD_CONFIG);
    if (rgb && rgb_client_buffer_) {
        switch (name) {
        case EGL_ALPHA_SIZE: case EGL_BIND_TO_TEXTURE_RGB: case EGL_BIND_TO_TEXTURE_RGBA: return 0;
        case EGL_BUFFER_SIZE: return 24;
        default: break;
        }
    }
    EGLint value{};
    CheckEgl(eglGetConfigAttrib(ReinterpretHandle<EGLDisplay>(display_),
        ReinterpretHandle<EGLConfig>(Config(rgb)), static_cast<EGLint>(name), &value), *api_);
    return value;
#else
    static_cast<void>(name); static_cast<void>(rgb); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

EglHandle EglDisplayResources::CreateSync(const std::uint32_t type,
    const std::span<const std::int32_t> attributes) {
#if OGPLAY_HAS_ANGLE
    const auto sync = EglExtension<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR")(
        ReinterpretHandle<EGLDisplay>(display_), type, attributes.data());
    if (!sync) ThrowLastError(*api_, EglOperation::unavailable);
    return ReinterpretHandle<EglHandle>(sync);
#else
    static_cast<void>(type); static_cast<void>(attributes);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglDisplayResources::DestroySync(const EglHandle sync) {
#if OGPLAY_HAS_ANGLE
    CheckEgl(EglExtension<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLSyncKHR>(sync)), *api_);
#else
    static_cast<void>(sync); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
std::uint32_t EglDisplayResources::ClientWaitSync(const EglHandle sync,
    const std::uint32_t flags, const std::uint64_t timeout) {
#if OGPLAY_HAS_ANGLE
    const auto value = EglExtension<PFNEGLCLIENTWAITSYNCKHRPROC>("eglClientWaitSyncKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLSyncKHR>(sync), static_cast<EGLint>(flags), timeout);
    if (!value) ThrowLastError(*api_, EglOperation::unavailable);
    return static_cast<std::uint32_t>(value);
#else
    static_cast<void>(sync); static_cast<void>(flags); static_cast<void>(timeout);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
std::int32_t EglDisplayResources::SyncAttribute(const EglHandle sync, const std::uint32_t name) {
#if OGPLAY_HAS_ANGLE
    EGLint value{};
    CheckEgl(EglExtension<PFNEGLGETSYNCATTRIBKHRPROC>("eglGetSyncAttribKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLSyncKHR>(sync), static_cast<EGLint>(name), &value), *api_);
    return value;
#else
    static_cast<void>(sync); static_cast<void>(name); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglDisplayResources::WaitSync(const EglHandle sync, const std::uint32_t flags) {
#if OGPLAY_HAS_ANGLE
    CheckEgl(static_cast<EGLBoolean>(EglExtension<PFNEGLWAITSYNCKHRPROC>("eglWaitSyncKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLSyncKHR>(sync), static_cast<EGLint>(flags))), *api_);
#else
    static_cast<void>(sync); static_cast<void>(flags); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
EglHandle EglDisplayResources::CreateImage(const EglHandle context,
    const std::uint32_t target, const std::uint32_t buffer,
    const std::span<const std::int32_t> attributes) {
#if OGPLAY_HAS_ANGLE
    const auto image = EglExtension<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLContext>(context), target,
        ReinterpretHandle<EGLClientBuffer>(static_cast<std::uintptr_t>(buffer)), attributes.data());
    if (!image) ThrowLastError(*api_, EglOperation::unavailable);
    return ReinterpretHandle<EglHandle>(image);
#else
    static_cast<void>(context); static_cast<void>(target); static_cast<void>(buffer); static_cast<void>(attributes);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglDisplayResources::SignalSync(const EglHandle sync, const std::uint32_t mode) {
#if OGPLAY_HAS_ANGLE
    CheckEgl(EglExtension<PFNEGLSIGNALSYNCKHRPROC>("eglSignalSyncKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLSyncKHR>(sync), mode), *api_);
#else
    static_cast<void>(sync); static_cast<void>(mode); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglDisplayResources::DestroyImage(const EglHandle image) {
#if OGPLAY_HAS_ANGLE
    CheckEgl(EglExtension<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR")(
        ReinterpretHandle<EGLDisplay>(display_), ReinterpretHandle<EGLImageKHR>(image)), *api_);
#else
    static_cast<void>(image); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglDisplayResources::SwapInterval(const std::int32_t interval) {
#if OGPLAY_HAS_ANGLE
    CheckEgl(eglSwapInterval(ReinterpretHandle<EGLDisplay>(display_), interval), *api_);
#else
    static_cast<void>(interval); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglSurfaceResources::BindTexture(const bool bind) {
#if OGPLAY_HAS_ANGLE
    const auto display = ReinterpretHandle<EGLDisplay>(Display());
    const auto surface = ReinterpretHandle<EGLSurface>(surface_);
    CheckEgl(bind ? eglBindTexImage(display, surface, EGL_BACK_BUFFER) :
                   eglReleaseTexImage(display, surface, EGL_BACK_BUFFER), display_->Api());
#else
    static_cast<void>(bind); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglSurfaceResources::SetAttribute(const std::uint32_t name, const std::int32_t value) {
#if OGPLAY_HAS_ANGLE
    CheckEgl(eglSurfaceAttrib(ReinterpretHandle<EGLDisplay>(Display()),
        ReinterpretHandle<EGLSurface>(surface_), static_cast<EGLint>(name), value), display_->Api());
#else
    static_cast<void>(name); static_cast<void>(value); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
void EglSurfaceResources::SwapBuffers() {
#if OGPLAY_HAS_ANGLE
    CheckEgl(eglSwapBuffers(ReinterpretHandle<EGLDisplay>(Display()),
        ReinterpretHandle<EGLSurface>(surface_)), display_->Api());
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

EglLifecycle EglLifecycle::CreateContext(std::shared_ptr<EglDisplayResources> display,
    const int client_version, const EglHandle share_context, const bool rgb) {
    return CreateContext(std::move(display),client_version,share_context,
                         rgb ? EglColorFormat::rgb888 : EglColorFormat::rgba8888);
}

EglLifecycle EglLifecycle::CreateContext(std::shared_ptr<EglDisplayResources> display,
    const int client_version,const EglHandle share_context,const EglColorFormat format) {
    if (format == EglColorFormat::rgb565 && client_version > 2 && display->UsesPackedRgbFramebuffer())
        throw EglLifecycleError(EglOperation::create_context,0x3009U);
    const bool rgb = format == EglColorFormat::rgb888;
    if (format == EglColorFormat::rgb565 && !display->SupportsRgb565Surface())
        throw EglLifecycleError(EglOperation::create_context,0x3005U);
    auto& api = display->Api();
    EglLifecycle result(api, display->Info());
    result.registry_display_ = std::move(display);
    result.display_ = result.registry_display_->Display();
    result.info_.client_version = client_version;
    if (!api.BindOpenGlesApi()) ThrowLastError(api, EglOperation::bind_api);
    if (rgb && !result.registry_display_->SupportsRgbSurface())
        throw EglLifecycleError(EglOperation::create_context, 0x3005U);
    result.context_ = api.CreateContext(result.display_, result.registry_display_->Config(format),
                                        client_version, share_context);
    if (!result.context_) ThrowLastError(api, EglOperation::create_context);
    return result;
}

void EglLifecycle::BindSurfaces(std::shared_ptr<EglSurfaceResources> draw,
                               std::shared_ptr<EglSurfaceResources> read) {
    if (!registry_display_ || !draw || !read || draw->Display() != display_ ||
        read->Display() != display_) throw std::logic_error("EGL surface/display mismatch");
    if (!api_->MakeCurrent(display_, draw->Surface(), read->Surface(), context_))
        ThrowLastError(*api_, EglOperation::make_current);
    draw_ = std::move(draw); read_ = std::move(read);
    info_.width = draw_->Width(); info_.height = draw_->Height();
    current_ = true;
}

EglLifecycle EglLifecycle::CreatePbuffer(EglApi& api,
                                         const AngleBackend backend,
                                         const std::uint32_t width,
                                         const std::uint32_t height,
                                         const int client_version,
                                         const EglHandle share_context) {
    static_cast<void>(AngleBackendName(backend));
    constexpr auto kMaxDimension = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
    if (width == 0 || height == 0 || width > kMaxDimension ||
        height > kMaxDimension) {
        throw std::invalid_argument(
            "EGL pbuffer dimensions must fit a positive EGLint");
    }
    if (client_version < 1 || client_version > 3) {
        throw std::invalid_argument("EGL client version must be 1, 2 or 3");
    }
    EglLifecycle lifecycle(api, {.backend = backend,
                                 .client_version = client_version,
                                 .width = width,
                                 .height = height,
                                 .display_mode = api.DisplayMode()});
    lifecycle.display_ = api.GetPlatformDisplay(backend);
    lifecycle.info_.display_mode = api.DisplayMode();
    if (lifecycle.display_ == 0) {
        ThrowLastError(api, EglOperation::get_platform_display);
    }
    if (!api.Initialize(lifecycle.display_, lifecycle.info_.egl_major,
                        lifecycle.info_.egl_minor)) {
        ThrowLastError(api, EglOperation::initialize);
    }
    lifecycle.initialized_ = true;
    lifecycle.info_.host_device = QueryHostDevice(api, lifecycle.display_, backend);

    EglHandle config{};
    if (!api.ChoosePbufferConfig(lifecycle.display_, config) || config == 0) {
        ThrowLastError(api, EglOperation::choose_config);
    }
    if (!api.BindOpenGlesApi()) {
        ThrowLastError(api, EglOperation::bind_api);
    }
    lifecycle.context_ = api.CreateContext(
        lifecycle.display_, config, lifecycle.info_.client_version,
        share_context);
    if (lifecycle.context_ == 0) {
        ThrowLastError(api, EglOperation::create_context);
    }
    lifecycle.surface_ = api.CreatePbufferSurface(
        lifecycle.display_, config, width, height);
    if (lifecycle.surface_ == 0) {
        ThrowLastError(api, EglOperation::create_surface);
    }
    if (!api.MakeCurrent(lifecycle.display_, lifecycle.surface_,
                         lifecycle.surface_, lifecycle.context_)) {
        ThrowLastError(api, EglOperation::make_current);
    }
    lifecycle.current_ = true;
    return lifecycle;
}

EglLifecycle::~EglLifecycle() {
    Reset();
}

EglLifecycle::EglLifecycle(EglLifecycle&& other) noexcept
    : api_(std::exchange(other.api_, nullptr)), info_(std::move(other.info_)),
      display_(std::exchange(other.display_, 0)), context_(std::exchange(other.context_, 0)),
      surface_(std::exchange(other.surface_, 0)), initialized_(std::exchange(other.initialized_, false)),
      current_(std::exchange(other.current_, false)), registry_display_(std::move(other.registry_display_)),
      draw_(std::move(other.draw_)), read_(std::move(other.read_)) {}

EglLifecycle& EglLifecycle::operator=(EglLifecycle&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    Reset();
    api_ = std::exchange(other.api_, nullptr);
    info_ = std::move(other.info_);
    display_ = std::exchange(other.display_, 0);
    context_ = std::exchange(other.context_, 0);
    surface_ = std::exchange(other.surface_, 0);
    initialized_ = std::exchange(other.initialized_, false);
    current_ = std::exchange(other.current_, false);
    registry_display_ = std::move(other.registry_display_);
    draw_ = std::move(other.draw_); read_ = std::move(other.read_);
    return *this;
}

const EglContextInfo& EglLifecycle::Info() const noexcept {
    return info_;
}

bool EglLifecycle::IsCurrent() const noexcept {
    return current_;
}

EglHandle EglLifecycle::NativeDisplay() const noexcept { return display_; }
EglHandle EglLifecycle::NativeContext() const noexcept { return context_; }
EglHandle EglLifecycle::NativeSurface() const noexcept {
    return draw_ ? draw_->Surface() : surface_;
}

void EglLifecycle::BindCurrentOnCallingThread() {
    if (registry_display_) { BindSurfaces(draw_, read_); return; }
    if (api_ == nullptr || display_ == 0 || context_ == 0 || surface_ == 0) {
        throw std::logic_error("EGL lifecycle is not initialized");
    }
    if (current_) {
        throw std::logic_error("EGL lifecycle is already current");
    }
    if (!api_->MakeCurrent(display_, surface_, surface_, context_)) {
        ThrowLastError(*api_, EglOperation::make_current);
    }
    current_ = true;
}

void EglLifecycle::ReleaseCurrent() {
    if (api_ == nullptr || !current_) {
        throw std::logic_error("EGL lifecycle is not current");
    }
    if (!api_->MakeCurrent(display_, 0, 0, 0)) {
        ThrowLastError(*api_, EglOperation::make_current);
    }
    current_ = false;
    if (registry_display_) { draw_.reset(); read_.reset(); }
}

void EglLifecycle::Reset() noexcept {
    if (api_ == nullptr) {
        return;
    }
    if (current_) {
        static_cast<void>(api_->MakeCurrent(display_, 0, 0, 0));
    }
    if (surface_ != 0) {
        static_cast<void>(api_->DestroySurface(display_, surface_));
    }
    if (context_ != 0) {
        static_cast<void>(api_->DestroyContext(display_, context_));
    }
    if (initialized_) {
        static_cast<void>(api_->Terminate(display_));
    }
    api_ = nullptr;
    display_ = 0;
    context_ = 0;
    surface_ = 0;
    initialized_ = false;
    current_ = false;
    draw_.reset(); read_.reset(); registry_display_.reset();
}

bool IsNativeAngleEglAvailable() noexcept {
#if OGPLAY_HAS_ANGLE
    return true;
#else
    return false;
#endif
}

std::unique_ptr<EglApi> CreateNativeAngleEglApi(EglContextTrace trace, EglDisplayMode mode) {
#if OGPLAY_HAS_ANGLE
    return std::make_unique<NativeAngleEglApi>(trace, mode);
#else
    static_cast<void>(trace);
    static_cast<void>(mode);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

}  // namespace ogplay::gles
