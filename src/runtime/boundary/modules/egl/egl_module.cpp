#include "ogplay/runtime/boundary/direct_presentation.h"
#include "ogplay/base/cpu_time.h"
#include "runtime/boundary/modules/egl/egl_module.h"
#include "ogplay/video/video_player.h"

#include <array>
#include <algorithm>
#include <iterator>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/angle_readback.h"
#include "ogplay/base/capability_ledger.h"
#include "ogplay/gles/guest_transfer.h"
#include "ogplay/memory/address_space.h"

namespace ogplay::runtime {
namespace {

constexpr std::uint32_t kFakeDisplay = 1U;
constexpr std::uint32_t kDefaultConfig = 2U;
constexpr std::uint32_t kRgbConfig = 0x10000U;
constexpr std::uint32_t kPackedRgbConfig = 0x10001U;
// Multisampled twins; EGL sorts configs without sample buffers first.
constexpr std::uint32_t kDefaultMultisampleConfig = 0x10002U;
constexpr std::uint32_t kRgbMultisampleConfig = 0x10003U;
constexpr std::uint32_t kPackedRgbMultisampleConfig = 0x10004U;
constexpr std::array kConfigs{kDefaultConfig,        kRgbConfig,
                              kPackedRgbConfig,      kDefaultMultisampleConfig,
                              kRgbMultisampleConfig, kPackedRgbMultisampleConfig};

bool IsMultisample(const std::uint32_t config) {
    return config >= kDefaultMultisampleConfig && config <= kPackedRgbMultisampleConfig;
}

gles::EglColorFormat ColorFormat(std::uint32_t config) {
    switch (config) {
    case kPackedRgbConfig:
    case kPackedRgbMultisampleConfig: return gles::EglColorFormat::rgb565;
    case kRgbConfig:
    case kRgbMultisampleConfig: return gles::EglColorFormat::rgb888;
    default: return gles::EglColorFormat::rgba8888;
    }
}

std::uint32_t ConfigId(std::uint32_t config) {
    return static_cast<std::uint32_t>(std::ranges::find(kConfigs, config) - kConfigs.begin()) + 1U;
}

constexpr std::uint32_t kEglSuccess = 0x3000U;
constexpr std::uint32_t kEglNotInitialized = 0x3001U;
constexpr std::uint32_t kEglBadAccess = 0x3002U;
constexpr std::uint32_t kEglBadAttribute = 0x3004U;
constexpr std::uint32_t kEglBadConfig = 0x3005U;
constexpr std::uint32_t kEglBadContext = 0x3006U;
constexpr std::uint32_t kEglBadCurrentSurface = 0x3007U;
constexpr std::uint32_t kEglBadDisplay = 0x3008U;
constexpr std::uint32_t kEglBadNativePixmap = 0x300AU;
constexpr std::uint32_t kEglBadAlloc = 0x3003U;
constexpr std::uint32_t kEglBadNativeWindow = 0x300BU;
constexpr std::uint32_t kEglBadParameter = 0x300CU;
constexpr std::uint32_t kEglBadSurface = 0x300DU;
constexpr std::uint32_t kEglBadMatch = 0x3009U;
constexpr std::uint32_t kEglWidth = 0x3057U;
constexpr std::uint32_t kEglHeight = 0x3056U;
constexpr std::uint32_t kEglDraw = 0x3059U;
constexpr std::uint32_t kEglRead = 0x305AU;
constexpr std::uint32_t kEglNone = 0x3038U;
constexpr std::uint32_t kEglVendor = 0x3053U;
constexpr std::uint32_t kEglVersion = 0x3054U;
constexpr std::uint32_t kEglExtensions = 0x3055U;
constexpr std::uint32_t kEglClientApis = 0x308DU;
constexpr std::uint32_t kEglConfigId = 0x3028U;
constexpr std::uint32_t kEglBufferSize = 0x3020U;
constexpr std::uint32_t kEglAlphaSize = 0x3021U;
constexpr std::uint32_t kEglBlueSize = 0x3022U;
constexpr std::uint32_t kEglGreenSize = 0x3023U;
constexpr std::uint32_t kEglRedSize = 0x3024U;
constexpr std::uint32_t kEglDepthSize = 0x3025U;
constexpr std::uint32_t kEglStencilSize = 0x3026U;
constexpr std::uint32_t kEglConfigCaveat = 0x3027U;
constexpr std::uint32_t kEglLevel = 0x3029U;
constexpr std::uint32_t kEglNativeRenderable = 0x302DU;
constexpr std::uint32_t kEglNativeVisualId = 0x302EU;
constexpr std::uint32_t kEglNativeVisualType = 0x302FU;
constexpr std::uint32_t kEglSamples = 0x3031U;
constexpr std::uint32_t kEglSampleBuffers = 0x3032U;
constexpr std::uint32_t kEglSurfaceType = 0x3033U;
constexpr std::uint32_t kEglTransparentType = 0x3034U;
constexpr std::uint32_t kEglTransparentBlueValue = 0x3035U;
constexpr std::uint32_t kEglTransparentGreenValue = 0x3036U;
constexpr std::uint32_t kEglTransparentRedValue = 0x3037U;
constexpr std::uint32_t kEglLuminanceSize = 0x303DU;
constexpr std::uint32_t kEglAlphaMaskSize = 0x303EU;
constexpr std::uint32_t kEglColorBufferType = 0x303FU;
constexpr std::uint32_t kEglRenderableType = 0x3040U;
constexpr std::uint32_t kEglConformant = 0x3042U;
constexpr std::uint32_t kEglContextClientType = 0x3097U;
constexpr std::uint32_t kEglContextClientVersion = 0x3098U;
constexpr std::uint32_t kEglLargestPbuffer = 0x3058U;
constexpr std::uint32_t kEglTextureFormat = 0x3080U;
constexpr std::uint32_t kEglTextureTarget = 0x3081U;
constexpr std::uint32_t kEglMipmapTexture = 0x3082U;
constexpr std::uint32_t kEglMipmapLevel = 0x3083U;
constexpr std::uint32_t kEglBackBuffer = 0x3084U;
constexpr std::uint32_t kEglRenderBuffer = 0x3086U;
constexpr std::uint32_t kEglHorizontalResolution = 0x3090U;
constexpr std::uint32_t kEglVerticalResolution = 0x3091U;
constexpr std::uint32_t kEglPixelAspectRatio = 0x3092U;
constexpr std::uint32_t kEglCoreNativeEngine = 0x305BU;
constexpr std::uint32_t kEglOpenVgImage = 0x3096U;
constexpr std::uint32_t kEglSwapBehavior = 0x3093U;
constexpr std::uint32_t kEglBufferDestroyed = 0x3095U;
constexpr std::uint32_t kEglMultisampleResolve = 0x3099U;
constexpr std::uint32_t kEglMultisampleResolveDefault = 0x309AU;
constexpr std::uint32_t kEglOpenGlEsApi = 0x30A0U;
constexpr std::uint32_t kEglDontCare = 0xFFFFFFFFU;
constexpr std::uint32_t kEglWindowBit = 0x0004U;
constexpr std::uint32_t kEglPbufferBit = 0x0001U;
constexpr std::uint32_t kEglOpenGlEsBit = 0x0001U;
constexpr std::uint32_t kEglOpenGlEs2Bit = 0x0004U;
constexpr auto kEglStringPage = kBoundaryEglStrings.Start();
constexpr std::size_t kMaximumProcNameBytes = 1024U;
constexpr std::size_t kMaximumAttributeWords = 64U;

struct PublishedString final {
    std::uint32_t name;
    std::uint32_t offset;
    std::string_view value;
};

constexpr std::array kPublishedStrings{
    // Android's libEGL wrapper answers these itself, whatever the GPU driver
    // (frameworks/native/opengl/libs/EGL/egl_display.cpp sVendorString/sVersionString).
    PublishedString{kEglVendor, 0U, "Android"},
    PublishedString{kEglVersion, 256U, "1.4 Android META-EGL"},
    PublishedString{kEglExtensions, 512U, ""},
    PublishedString{kEglClientApis, 2048U, "OpenGL_ES"},
};

[[nodiscard]] const PublishedString* FindPublishedString(const std::uint32_t name) noexcept {
    for (const auto& value : kPublishedStrings) {
        if (value.name == name) return &value;
    }
    return nullptr;
}

}  // namespace

// A frame returns to this bounded cache only after its last reader releases it.
class EglModule::SurfaceReadbackPool final {
public:
    [[nodiscard]] std::unique_ptr<video::VideoFrame> Take() {
        std::scoped_lock lock(mutex_);
        const auto slot = std::ranges::find_if(idle_, [](const auto& frame) { return frame != nullptr; });
        return slot != idle_.end() ? std::move(*slot) : std::make_unique<video::VideoFrame>();
    }

    void Recycle(std::unique_ptr<video::VideoFrame> frame) {
        std::scoped_lock lock(mutex_);
        const auto slot = std::ranges::find_if(idle_, [](const auto& candidate) { return !candidate; });
        if (slot != idle_.end()) *slot = std::move(frame);
    }

private:
    std::mutex mutex_;
    std::array<std::unique_ptr<video::VideoFrame>, 3> idle_;
};

EglModule::EglModule(BoundaryCallServices& calls, EglBoundaryContext& context) noexcept
    : calls_(calls), context_(context) {}

EglModule::~EglModule() {
    // Collectors publish through context_; join them before any member goes away.
    for (auto& [_, surface] : surfaces_) {
        RetirePresentation(std::move(surface.presentation));
        if (surface.window_connection && context_.disconnect_window)
            context_.disconnect_window(context_.native_window_owner, surface.native_window, *surface.window_connection);
    }
    RetireExtensionsLocked();
}

void EglModule::RetirePresentation(std::shared_ptr<SurfacePresentation> presentation) {
    // Stop joins the collector, which never takes mutex_; callers release it first anyway.
    if (presentation && presentation->readback) presentation->readback->Stop();
}

void EglModule::PublishPresentation(const PresentationTarget& target, std::vector<std::uint8_t> rgba8) noexcept {
    try {
        if (guest_graphics_retired_.load(std::memory_order_acquire)) return;
        auto pixels = std::make_shared<video::VideoFrame>();
        pixels->width = target.width;
        pixels->height = target.height;
        pixels->rgba8 =
            target.factor == 1U
                ? std::move(rgba8)
                : gles::ResolveSupersampledRgba8(
                      std::move(rgba8), gles::MakeSupersampleLayout(target.width, target.height, target.factor));
        // A window that changed or retired after the swap rejects the stale frame.
        static_cast<void>(context_.publish_surface_pixels(context_.native_window_owner, target.window, target.geometry,
                                                          std::move(pixels)));
    } catch (const std::exception&) {
        // The window went away between the swap and GPU completion; the frame is dropped,
        // as a BufferQueue drops buffers of an abandoned consumer.
    }
}

void EglModule::RetireExtensionsLocked() noexcept {
    if (!native_display_) return;
    for (const auto& [handle, native] : syncs_) {
        static_cast<void>(handle);
        try {
            native_display_->DestroySync(native);
        } catch (...) {
        }
    }
    for (const auto& [handle, native] : images_) {
        static_cast<void>(handle);
        try {
            native_display_->DestroyImage(native);
        } catch (...) {
        }
    }
    syncs_.clear();
    images_.clear();
}

std::vector<std::int32_t> EglModule::ReadAttributes(const GuestPtr<std::int32_t> address, const std::uint64_t tid) {
    std::vector<std::int32_t> result;
    if (!address.IsNull()) {
        for (std::size_t index = 0; index < kMaximumAttributeWords; index += 2) {
            const auto name = calls_.address_space.Read32(address.Address().Add(index * 4U), tid);
            if (name == kEglNone) {
                result.push_back(static_cast<std::int32_t>(kEglNone));
                return result;
            }
            result.push_back(std::bit_cast<std::int32_t>(name));
            result.push_back(
                std::bit_cast<std::int32_t>(calls_.address_space.Read32(address.Address().Add(index * 4U + 4U), tid)));
        }
        throw gles::EglLifecycleError(gles::EglOperation::unavailable, kEglBadAttribute);
    }
    result.push_back(static_cast<std::int32_t>(kEglNone));
    return result;
}

std::string EglModule::GuestExtensionsLocked() {
    std::string result = "EGL_KHR_get_all_proc_addresses ";
    EnsureNativeDisplayLocked();
    const auto native = " " + native_display_->Extensions() + " ";
    for (const auto name :
         {"EGL_KHR_fence_sync", "EGL_KHR_reusable_sync", "EGL_KHR_wait_sync", "EGL_KHR_image_base",
          "EGL_KHR_gl_texture_2D_image", "EGL_KHR_gl_texture_cubemap_image", "EGL_KHR_gl_renderbuffer_image"}) {
        if (native.find(" " + std::string(name) + " ") != std::string::npos) {
            result += name;
            result += ' ';
        }
    }
    if (context_.nv_system_time_ns) result += "EGL_NV_system_time ";
    return result;
}

std::string EglModule::QueryStringValue(const std::uint32_t name) {
    std::scoped_lock lock(mutex_);
    if (name == kEglExtensions) return GuestExtensionsLocked();
    const auto* published = FindPublishedString(name);
    if (published == nullptr) throw std::invalid_argument("invalid EGL query string name");
    return std::string(published->value);
}

void EglModule::LatchError(const std::uint64_t thread_id, const std::uint32_t error) {
    SetError(thread_id, error);
}

BoundaryCallServices& EglModule::CallServices() noexcept {
    return calls_;
}

void EglModule::RetireGuestGraphics() noexcept {
    guest_graphics_retired_.store(true, std::memory_order_release);
}

gles::AngleFrame* EglModule::CurrentFrameForHostThread(const std::thread::id host_thread,
                                                       const std::string_view operation) {
    static_cast<void>(operation);
    std::scoped_lock lock(mutex_);
    for (auto& [handle, context] : contexts_) {
        static_cast<void>(handle);
        if (context.current_host_thread == host_thread && context.current_draw_surface != 0U)
            return context.frame.get();
    }
    return nullptr;
}

gles::AngleFrame* EglModule::UnswappedFrameForHostThread(const std::thread::id host_thread) {
    if (!has_unswapped_context_.load(std::memory_order_acquire)) return nullptr;
    std::scoped_lock lock(mutex_);
    for (auto& [handle, context] : contexts_) {
        static_cast<void>(handle);
        if (context.current_host_thread != host_thread) continue;
        const auto surface = surfaces_.find(context.current_draw_surface);
        return surface != surfaces_.end() && surface->second.kind == SurfaceKind::pbuffer ? context.frame.get()
                                                                                          : nullptr;
    }
    return nullptr;
}

void EglModule::SaveActiveStateLocked() {
    const auto old = contexts_.find(active_shadow_context_);
    if (old == contexts_.end()) return;
    old->second.guest_state = context_.graphics.gl_context;
    old->second.gles1_state->CopyValuesFrom(context_.gles1_state);
    old->second.gles1_draw = context_.gles1_draw;
    old->second.gles1_legacy = context_.gles1_legacy;
}

void EglModule::RestoreStateLocked(const std::uint32_t handle) {
    if (active_shadow_context_ == handle) return;
    SaveActiveStateLocked();
    auto& state = contexts_.at(handle);
    context_.graphics.gl_context = state.guest_state;
    context_.gles1_state.CopyValuesFrom(*state.gles1_state);
    context_.gles1_draw = state.gles1_draw;
    context_.gles1_legacy = state.gles1_legacy;
    active_shadow_context_ = handle;
}

void EglModule::ActivateStateForHostThread(const std::thread::id host_thread) {
    std::scoped_lock lock(mutex_);
    for (const auto& [handle, state] : contexts_) {
        if (state.current_host_thread == host_thread) {
            RestoreStateLocked(handle);
            return;
        }
    }
}

bool EglModule::IsConfig(const std::uint32_t handle) {
    if (handle == kDefaultConfig) return true;
    std::scoped_lock lock(mutex_);
    return IsConfigLocked(handle);
}

bool EglModule::IsConfigLocked(const std::uint32_t handle) {
    if (std::ranges::find(kConfigs, handle) == kConfigs.end()) return false;
    EnsureNativeDisplayLocked();
    const auto format = ColorFormat(handle);
    if (IsMultisample(handle)) return native_display_->MultisampleCount(format) != 0U;
    return format == gles::EglColorFormat::rgba8888 ||
           (format == gles::EglColorFormat::rgb888 ? native_display_->SupportsRgbSurface()
                                                   : native_display_->SupportsRgb565Surface());
}

void EglModule::EnsureNativeDisplayLocked() {
    if (native_display_) return;
    const auto backend = context_.graphics.backend;
    const auto trace = EglContextLogging(context_.graphics.logger, "guest-egl");
    try {
        native_display_ = gles::EglDisplayResources::Create(backend, trace, context_.display_mode);
    } catch (const gles::EglLifecycleError& error) {
        if ((backend.native_platform != gles::AngleNativePlatform::x11 &&
             backend.native_platform != gles::AngleNativePlatform::wayland &&
             !(backend.native_platform == gles::AngleNativePlatform::win32 &&
               backend.renderer == gles::AngleRenderer::vulkan)) ||
            context_.display_mode != gles::EglDisplayMode::window)
            throw;
        if (context_.graphics.logger)
            context_.graphics.logger->Write(base::LogLevel::warn, "runtime.present.display",
                                            "Window EGL initialization failed, retrying headless", {},
                                            {{"reason", error.what()}});
        native_display_ = gles::EglDisplayResources::Create(backend, trace, gles::EglDisplayMode::headless);
    }
}

std::uint32_t EglModule::ConfigAttributeLocked(const std::uint32_t handle, const std::uint32_t attribute) {
    if (!IsConfigLocked(handle)) throw gles::EglLifecycleError(gles::EglOperation::choose_config, kEglBadConfig);
    if (attribute == kEglConfigId) return ConfigId(handle);
    if (attribute == kEglSurfaceType) return kEglWindowBit | kEglPbufferBit;
    if (IsMultisample(handle)) {
        switch (attribute) {
        case kEglSamples: return native_display_->MultisampleCount(ColorFormat(handle));
        case kEglSampleBuffers: return 1U;
        case 0x3039U:  // EGL_BIND_TO_TEXTURE_RGB
        case 0x303AU:  // EGL_BIND_TO_TEXTURE_RGBA
            return 0U;
        // The private default framebuffer serves ES2 contexts and the GLES1 path built on them.
        case kEglRenderableType:
        case kEglConformant: return kEglOpenGlEsBit | kEglOpenGlEs2Bit;
        default: break;
        }
    }
    auto value = static_cast<std::uint32_t>(native_display_->ConfigAttribute(attribute, ColorFormat(handle)));
    // GLES1 uses the existing GLES2 compatibility implementation.
    if ((attribute == kEglRenderableType || attribute == kEglConformant) && (value & kEglOpenGlEs2Bit))
        value |= kEglOpenGlEsBit;
    return value;
}

void EglModule::ReleaseThreadState(std::uint64_t tid) {
    {
        std::scoped_lock lock(mutex_);
        if (!threads_.contains(tid)) return;
    }
    auto& graphics = context_.graphics;
    std::scoped_lock execution_lock(graphics.execution_mutex);
    gles::AngleFrame* release_frame{};
    {
        std::scoped_lock lock(mutex_);
        const auto found = threads_.find(tid);
        if (found != threads_.end() && found->second.context != 0U) {
            auto& context = contexts_.at(found->second.context);
            release_frame = context.frame.get();
        }
    }
    if (release_frame != nullptr)
        release_frame->ReleaseCurrent();
    else if (graphics.managed_surface && graphics.gl_owner == std::this_thread::get_id())
        graphics.ReleaseManagedSurfaceFromCallingThread();
    {
        std::scoped_lock lock(mutex_);
        const auto found = threads_.find(tid);
        if (found != threads_.end() && found->second.context != 0U) {
            const auto context_handle = found->second.context;
            auto& context = contexts_.at(context_handle);
            context.current_thread.reset();
            context.current_host_thread.reset();
            context.current_draw_surface = 0U;
            context.current_bound_surface = 0U;
            --surfaces_.at(found->second.draw_surface).current_count;
            if (found->second.read_surface != found->second.draw_surface)
                --surfaces_.at(found->second.read_surface).current_count;
            if (active_shadow_context_ == context_handle) {
                SaveActiveStateLocked();
                active_shadow_context_ = 0U;
                graphics.ResetGuestGraphics();
            }
        }
        threads_.erase(tid);
        CollectRetiredObjectsLocked();
    }
    context_.api_routing.Release(tid);
}

void EglModule::ClearError(std::uint64_t tid) {
    std::scoped_lock lock(mutex_);
    if (auto it = threads_.find(tid); it != threads_.end()) it->second.error = kEglSuccess;
}

void EglModule::SetError(const std::uint64_t thread_id, const std::uint32_t error) {
    std::scoped_lock lock(mutex_);
    threads_[thread_id].error = error;
}

std::uint32_t EglModule::TakeError(const std::uint64_t thread_id) {
    std::scoped_lock lock(mutex_);
    auto& state = threads_[thread_id];
    const auto error = state.error;
    state.error = kEglSuccess;
    return error;
}

void EglModule::CollectRetiredObjectsLocked() {
    std::vector<std::uint32_t> groups;
    for (const auto& [handle, state] : contexts_) {
        static_cast<void>(handle);
        if (state.destroy_pending && !state.current_thread.has_value()) groups.push_back(state.share_group);
    }
    std::erase_if(contexts_, [](const auto& entry) {
        return entry.second.destroy_pending && !entry.second.current_thread.has_value();
    });
    std::erase_if(surfaces_, [&](const auto& entry) {
        const auto& surface = entry.second;
        if (!surface.destroy_pending || surface.current_count != 0U) return false;
        if (surface.window_connection && context_.disconnect_window)
            context_.disconnect_window(context_.native_window_owner, surface.native_window, *surface.window_connection);
        return true;
    });
    for (const auto group : groups) {
        const bool alive =
            std::ranges::any_of(contexts_, [group](const auto& entry) { return entry.second.share_group == group; });
        if (!alive && context_.graphics.retire_share_group != nullptr)
            context_.graphics.retire_share_group(context_.graphics.owner, group);
    }
    UpdateUnswappedLocked();
}

void EglModule::UpdateUnswappedLocked() {
    const auto unswapped = contexts_.size() > 1U && std::ranges::any_of(contexts_, [&](const auto& entry) {
                               const auto surface = surfaces_.find(entry.second.current_draw_surface);
                               return surface != surfaces_.end() && surface->second.kind == SurfaceKind::pbuffer;
                           });
    has_unswapped_context_.store(unswapped, std::memory_order_release);
}

std::uint32_t EglModule::PublishQueryString(const std::uint32_t name, const std::uint64_t thread_id) {
    const auto* published = FindPublishedString(name);
    if (published == nullptr) {
        SetError(thread_id, kEglBadParameter);
        return 0U;
    }
    std::scoped_lock lock(mutex_);
    if (!strings_mapped_) {
        if (calls_.address_space.PageSize() > kBoundaryEglStrings.Size()) {
            throw std::length_error("EGL string page exceeds its guest reservation");
        }
        const auto page = memory::GuestRange{kEglStringPage, calls_.address_space.PageSize()};
        calls_.address_space.Map(page, memory::PageProtection::read | memory::PageProtection::write);
        for (const auto& entry : kPublishedStrings) {
            const auto value = entry.name == kEglExtensions ? GuestExtensionsLocked() : std::string(entry.value);
            std::vector<std::byte> bytes(value.size() + 1U);
            for (std::size_t index = 0; index < value.size(); ++index) {
                bytes[index] = static_cast<std::byte>(static_cast<unsigned char>(value[index]));
            }
            calls_.address_space.Write(kEglStringPage.Add(entry.offset), bytes, thread_id);
        }
        calls_.address_space.Protect(page, memory::PageProtection::read);
        strings_mapped_ = true;
    }
    return kEglStringPage.Add(published->offset).Value();
}

std::uint32_t EglModule::ResolveProcAddress(const GuestCString name, const std::uint64_t thread_id) const {
    if (name.IsNull()) return 0U;
    const auto length = calls_.address_space.CStringLength(name.Address(), kMaximumProcNameBytes, thread_id);
    std::vector<std::byte> bytes(length);
    calls_.address_space.Read(name.Address(), bytes, thread_id);
    std::string requested(length, '\0');
    for (std::size_t index = 0; index < length; ++index) {
        requested[index] = static_cast<char>(std::to_integer<unsigned char>(bytes[index]));
    }
    for (std::size_t index = 0; index < context_.descriptors.size(); ++index) {
        const auto& descriptor = context_.descriptors[index];
        if (descriptor.library == "$egl.proc" && descriptor.name == requested) {
            return kBionicHleThunkBegin + static_cast<std::uint32_t>(index * 4U) + 1U;
        }
    }
    for (const auto& symbol : context_.symbols) {
        if (symbol.kind == BoundarySymbolKind::function && symbol.library == "libEGL.so" &&
            symbol.symbol == requested) {
            return symbol.address.Value();
        }
    }
    return 0U;
}

std::optional<AndroidSurfaceWindow> EglModule::WindowGeometry(memory::GuestAddress window) const {
    if (context_.native_window_geometry) return context_.native_window_geometry(context_.native_window_owner, window);
    return AndroidSurfaceWindow{};
}

#if defined(_MSC_VER)
#pragma warning(push)
// VS 18.8 reports the discarded fallback of exhaustive if-constexpr
// instantiations as unreachable.
#pragma warning(disable : 4702)
#endif
template <std::uint16_t FunctionId>
std::uint32_t EglModule::ExecuteExport(const A32CallFrame& call) {
    if constexpr (FunctionId == 0xF100U || FunctionId == 0xF101U) {
        const GraphicsBoundaryContext::GlesExecutionScope execution(context_.graphics, call);
        context_.graphics.ActivateCurrentContext();
        gles::EglHandle native{};
        {
            std::scoped_lock lock(mutex_);
            const auto image = images_.find(call.Argument(1));
            if (image == images_.end()) {
                context_.graphics.SetGuestError(call, 0x0501U);
                return 0U;
            }
            native = image->second;
        }
        try {
            context_.graphics.RequireFrame("glEGLImageTarget")
                .BindEglImage(call.Argument(0), native, FunctionId == 0xF101U);
        } catch (const gles::GlesApiError& error) {
            context_.graphics.SetGuestError(call, error.Code());
        }
        return 0U;
    }
    const auto args = call.RegisterArguments();
    const auto tid = call.ThreadId();
    auto& graphics = context_.graphics;
    if constexpr (FunctionId == 0U) return kFakeDisplay;
    if constexpr (FunctionId == 1U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (args[1] != 0U) graphics.Write32(args[1], 1U, tid);
        if (args[2] != 0U) graphics.Write32(args[2], 4U, tid);
        std::scoped_lock lock(mutex_);
        ++display_refs_;
        context_.api_routing.Activate();
        return 1U;
    }
    if constexpr (FunctionId == 2U) {
        const auto num_config = call.Argument(4);
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (num_config == 0U) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
        }
        if (args[2] != 0U && std::bit_cast<std::int32_t>(args[3]) < 0) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        try {
            const auto attributes = ReadAttributes(call.Pointer<std::int32_t>(1), tid);
            EnsureNativeDisplayLocked();
            std::vector<std::uint32_t> matches;
            for (const auto config : kConfigs) {
                if (!IsConfigLocked(config)) continue;
                bool match = true;
                for (std::size_t index = 0; index + 1U < attributes.size(); index += 2U) {
                    const auto attribute = static_cast<std::uint32_t>(attributes[index]);
                    const auto value = static_cast<std::uint32_t>(attributes[index + 1U]);
                    // Query before DONT_CARE so unknown attributes still fail.
                    const auto actual = ConfigAttributeLocked(config, attribute);
                    if (value == kEglDontCare) continue;
                    switch (attribute) {
                    case kEglRedSize:
                    case kEglGreenSize:
                    case kEglBlueSize:
                    case kEglAlphaSize:
                    case kEglBufferSize:
                    case kEglDepthSize:
                    case kEglStencilSize:
                    case kEglSamples:
                    case kEglSampleBuffers:
                    case kEglLuminanceSize:
                    case kEglAlphaMaskSize:
                        if (attributes[index + 1U] < 0)
                            throw gles::EglLifecycleError(gles::EglOperation::choose_config, kEglBadAttribute);
                        match &= actual >= value;
                        break;
                    case kEglSurfaceType:
                    case kEglRenderableType:
                    case kEglConformant: match &= (actual & value) == value; break;
                    case kEglConfigId:
                    case kEglLevel:
                    case kEglConfigCaveat:
                    case kEglTransparentType:
                    case kEglNativeVisualType:
                    case kEglColorBufferType:
                    case kEglNativeRenderable:
                    case kEglNativeVisualId:
                    case kEglTransparentRedValue:
                    case kEglTransparentGreenValue:
                    case kEglTransparentBlueValue: match &= actual == value; break;
                    case 0x3039U:
                    case 0x303AU:
                        if (value > 1U)
                            throw gles::EglLifecycleError(gles::EglOperation::choose_config, kEglBadAttribute);
                        match &= actual == value;
                        break;
                    default: throw gles::EglLifecycleError(gles::EglOperation::choose_config, kEglBadAttribute);
                    }
                }
                if (match) matches.push_back(config);
            }
            const auto count =
                args[2] == 0U ? matches.size() : std::min(matches.size(), static_cast<std::size_t>(args[3]));
            if (args[2] != 0U)
                for (std::size_t index = 0; index < count; ++index)
                    graphics.Write32(memory::GuestAddress{args[2]}.Add(index * 4U).Value(), matches[index], tid);
            graphics.Write32(num_config, static_cast<std::uint32_t>(count), tid);
            return 1U;
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
    }
    if constexpr (FunctionId == 3U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (args[3] == 0U) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        try {
            graphics.Write32(args[3], ConfigAttributeLocked(args[1], args[2]), tid);
            return 1U;
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
    }
    if constexpr (FunctionId == 4U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (!IsConfig(args[1])) {
            SetError(tid, kEglBadConfig);
            return 0U;
        }
        const auto window = memory::GuestAddress{args[2]};
        const auto geometry = WindowGeometry(window);
        if (window.IsNull() || !geometry) {
            SetError(tid, kEglBadNativeWindow);
            return 0U;
        }
        if (args[3] != 0U) {
            const auto reject = [&] {
                if (context_.ledger) context_.ledger->RecordUnimplemented("gles.egl_lifecycle", call.LinkRegister());
                SetError(tid, kEglBadAttribute);
                return 0U;
            };
            auto cursor = memory::GuestAddress{args[3]};
            bool terminated{};
            for (std::size_t word = 0; word < kMaximumAttributeWords; word += 2U) {
                const auto attribute = calls_.address_space.Read32(cursor, tid);
                if (attribute == kEglNone) {
                    terminated = true;
                    break;
                }
                const auto value = calls_.address_space.Read32(cursor.Add(4U), tid);
                if (attribute != kEglRenderBuffer || value != kEglBackBuffer) return reject();
                cursor = cursor.Add(8U);
            }
            if (!terminated) return reject();
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        const auto handle = next_surface_++;
        auto [surface, inserted] = surfaces_.emplace(
            handle, SurfaceState{kFakeDisplay, args[1], SurfaceKind::window,
                                 geometry->width ? geometry->width : graphics.layout.logical_width,
                                 geometry->height ? geometry->height : graphics.layout.logical_height});
        static_cast<void>(inserted);
        try {
            if (context_.connect_window && !context_.connect_window(context_.native_window_owner, window, *geometry)) {
                surfaces_.erase(surface);
                threads_[tid].error = kEglBadAlloc;
                return 0U;
            }
        } catch (...) {
            surfaces_.erase(surface);
            throw;
        }
        surface->second.native_window = window;
        surface->second.window_connection = *geometry;
        return handle;
    }
    if constexpr (FunctionId == 5U) {
        std::scoped_lock execution_lock(graphics.execution_mutex);
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (!IsConfig(args[1])) {
            SetError(tid, kEglBadConfig);
            return 0U;
        }
        std::uint32_t version = 1U;
        if (args[3] != 0U) {
            auto cursor = memory::GuestAddress{args[3]};
            bool terminated{};
            for (std::size_t word = 0; word < kMaximumAttributeWords; word += 2U) {
                const auto attribute = calls_.address_space.Read32(cursor, tid);
                if (attribute == kEglNone) {
                    terminated = true;
                    break;
                }
                if (attribute != kEglContextClientVersion) {
                    SetError(tid, kEglBadAttribute);
                    return 0U;
                }
                version = calls_.address_space.Read32(cursor.Add(4U), tid);
                cursor = cursor.Add(8U);
            }
            if (!terminated) {
                SetError(tid, kEglBadAttribute);
                return 0U;
            }
        }
        if (version < 1U || version > 3U) {
            SetError(tid, kEglBadAttribute);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        if (args[2] != 0U && LiveContextLocked(args[2]) == contexts_.end()) {
            threads_[tid].error = kEglBadContext;
            return 0U;
        }
        SaveActiveStateLocked();
        const auto handle = next_context_++;
        ContextState state;
        state.display = kFakeDisplay;
        state.config = args[1];
        state.client_version = version;
        state.share_context = args[2];
        state.share_group = args[2] == 0U ? handle : contexts_.at(args[2]).share_group;
        state.guest_state = GuestGlContext{handle};
        state.guest_state.SetShareGroup(state.share_group);
        state.guest_state.Shared().SetCapability(0x0BD0U, true);  // GL_DITHER default.
        state.gles1_state = std::make_unique<detail::AndroidBoundaryGles1State>();
        state.gles1_state->CopyValuesFrom(context_.gles1_state);
        state.gles1_state->Reset();
        if (args[2] != 0U) {
            const auto& source = contexts_.at(args[2]);
            state.guest_state.Shared().ShareObjectsFrom(source.guest_state.Shared());
            state.gles1_state->ShareBuffersFrom(*source.gles1_state);
        }
        state.gles1_draw = context_.gles1_draw;
        state.gles1_draw.Reset();
        try {
            EnsureNativeDisplayLocked();
            const auto share_native = args[2] == 0U ? gles::AngleFrame::ShareContext{}
                                                    : gles::AngleFrame::ShareContext(*contexts_.at(args[2]).frame);
            state.frame = std::make_unique<gles::AngleFrame>(gles::AngleFrame::CreateContext(
                native_display_, static_cast<int>(version == 1U ? 2U : version), share_native, ColorFormat(args[1]),
                graphics.compressed_texture_policy,
                IsMultisample(args[1]) ? native_display_->MultisampleCount(ColorFormat(args[1])) : 0U));
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
        contexts_.emplace(handle, std::move(state));
        UpdateUnswappedLocked();
        return handle;
    }
    if constexpr (FunctionId == 6U) {
        std::scoped_lock execution_lock(graphics.execution_mutex);
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        const bool release = args[1] == 0U && args[2] == 0U && args[3] == 0U;
        {
            std::scoped_lock lock(mutex_);
            if (!release && !InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
            if (release && threads_[tid].context == 0U) return 1U;
            if (!release) {
                const auto context = LiveContextLocked(args[3]);
                if (args[3] && context == contexts_.end()) {
                    threads_[tid].error = kEglBadContext;
                    return 0U;
                }
                if (!args[3] || !args[1] || !args[2]) {
                    threads_[tid].error = kEglBadMatch;
                    return 0U;
                }
                const auto draw = LiveSurfaceLocked(args[1]);
                const auto read = LiveSurfaceLocked(args[2]);
                if (draw == surfaces_.end() || read == surfaces_.end()) {
                    threads_[tid].error = kEglBadSurface;
                    return 0U;
                }
                if (draw->second.config != context->second.config || read->second.config != context->second.config) {
                    threads_[tid].error = kEglBadMatch;
                    return 0U;
                }
                if ((draw->second.kind == SurfaceKind::window && !WindowGeometry(draw->second.native_window)) ||
                    (read->second.kind == SurfaceKind::window && !WindowGeometry(read->second.native_window))) {
                    threads_[tid].error = kEglBadNativeWindow;
                    return 0U;
                }
                if (context->second.current_thread.has_value() && *context->second.current_thread != tid) {
                    threads_[tid].error = kEglBadAccess;
                    return 0U;
                }
            }
        }
        {
            std::scoped_lock lock(mutex_);
            auto& thread = threads_[tid];
            // A surface cannot simultaneously be current on another guest thread.
            if (!release)
                for (const auto& [other_tid, other] : threads_) {
                    if (other_tid == tid) continue;
                    if (other.draw_surface == args[1] || other.draw_surface == args[2] ||
                        other.read_surface == args[1] || other.read_surface == args[2]) {
                        threads_[tid].error = kEglBadAccess;
                        return 0U;
                    }
                }
            if (!release) {
                auto& target = contexts_.at(args[3]);
                try {
                    for (const auto handle : {args[1], args[2]}) {
                        auto& surface = surfaces_.at(handle);
                        if (!surface.backing)
                            surface.backing = gles::EglSurfaceResources::Create(
                                native_display_, surface.width * graphics.layout.factor,
                                surface.height * graphics.layout.factor, surface.texture_format, surface.mipmap,
                                ColorFormat(surface.config));
                    }
                    // The native switch unbinds the previous context; publish its samples first.
                    if (thread.context != 0U && thread.context != args[3])
                        contexts_.at(thread.context).frame->ResolveMultisample();
                    target.frame->BindSurfaces(surfaces_.at(args[1]).backing, surfaces_.at(args[2]).backing);
                } catch (const gles::EglLifecycleError& error) {
                    threads_[tid].error = error.NativeError();
                    return 0U;
                } catch (const gles::GlesApiError& error) {
                    threads_[tid].error = error.Code() == 0x0505U ? 0x3003U : kEglBadMatch;
                    return 0U;
                }
                if (!target.capabilities_reported) {
                    LogCompressedTextureCapabilities(*target.frame, graphics.logger);
                    target.capabilities_reported = true;
                }
                if (!target.viewport_initialized) {
                    const auto& surface = surfaces_.at(args[1]);
                    const std::array<std::int32_t, 4> logical{0, 0, static_cast<std::int32_t>(surface.width),
                                                              static_cast<std::int32_t>(surface.height)};
                    target.guest_state.Shared().SetViewport(logical);
                    target.guest_state.Shared().SetScissor(logical);
                    target.viewport_initialized = true;
                }
                graphics.frames.SetRenderTargetReady(true);
            } else if (thread.context != 0U) {
                contexts_.at(thread.context).frame->ReleaseCurrent();
            }
            if (thread.context != 0U && thread.context != args[3]) {
                auto& old = contexts_.at(thread.context);
                // eglMakeCurrent already switched the native binding. Do not
                // unbind here: that would unbind the new Context as well.
                old.frame->MarkNotCurrent();
                old.current_host_thread.reset();
                old.current_draw_surface = 0U;
            }
        }
        std::scoped_lock lock(mutex_);
        auto& state = threads_[tid];
        const auto previous_context = state.context;
        if (state.context != 0U) {
            contexts_.at(state.context).current_thread.reset();
        }
        if (state.draw_surface != 0U) --surfaces_.at(state.draw_surface).current_count;
        if (state.read_surface != 0U && state.read_surface != state.draw_surface)
            --surfaces_.at(state.read_surface).current_count;
        state.display = release ? 0U : args[0];
        state.draw_surface = release ? 0U : args[1];
        state.read_surface = release ? 0U : args[2];
        state.context = release ? 0U : args[3];
        if (!release) {
            contexts_.at(args[3]).current_thread = tid;
            contexts_.at(args[3]).current_host_thread = std::this_thread::get_id();
            contexts_.at(args[3]).current_draw_surface = args[1];
            ++surfaces_.at(args[1]).current_count;
            if (args[2] != args[1]) ++surfaces_.at(args[2]).current_count;
        }
        if (!release)
            RestoreStateLocked(args[3]);
        else if (active_shadow_context_ == previous_context) {
            SaveActiveStateLocked();
            active_shadow_context_ = 0U;
            graphics.gl_context.Reset();
        }
        CollectRetiredObjectsLocked();
        if (release)
            context_.api_routing.Release(tid);
        else
            context_.api_routing.Bind(tid, contexts_.at(args[3]).client_version);
        return 1U;
    }
    if constexpr (FunctionId == 7U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::uint32_t value{};
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
            const auto surface = LiveSurfaceLocked(args[1]);
            if (surface == surfaces_.end()) {
                threads_[tid].error = kEglBadSurface;
                return 0U;
            }
            switch (args[2]) {
            case kEglWidth: value = surface->second.width; break;
            case kEglHeight: value = surface->second.height; break;
            case kEglConfigId: value = ConfigId(surface->second.config); break;
            case kEglLargestPbuffer: value = 0U; break;
            case kEglMipmapTexture: value = surface->second.mipmap ? 1U : 0U; break;
            case kEglMipmapLevel: value = surface->second.mipmap_level; break;
            case kEglTextureFormat: value = surface->second.texture_format; break;
            case kEglTextureTarget: value = surface->second.texture_format == 0x305CU ? 0x305CU : 0x305FU; break;
            case kEglRenderBuffer: value = kEglBackBuffer; break;
            case kEglSwapBehavior: value = kEglBufferDestroyed; break;
            case kEglMultisampleResolve: value = kEglMultisampleResolveDefault; break;
            case kEglHorizontalResolution:
            case kEglVerticalResolution:
            case kEglPixelAspectRatio: value = kEglDontCare; break;
            default: threads_[tid].error = kEglBadAttribute; return 0U;
            }
        }
        if (args[3] == 0U) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        graphics.Write32(args[3], value, tid);
        return 1U;
    }
    if constexpr (FunctionId == 8U) {
        std::scoped_lock execution_lock(graphics.execution_mutex);
        if (guest_graphics_retired_.load(std::memory_order_acquire)) {
            SetError(tid, kEglBadNativeWindow);
            return 0U;
        }
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        SurfaceKind kind{};
        std::uint32_t width{}, height{};
        std::ptrdiff_t window_count{};
        std::shared_ptr<gles::EglSurfaceResources> draw, read;
        memory::GuestAddress queued_window;
        std::optional<AndroidSurfaceWindow> geometry;
        {
            std::scoped_lock lock(mutex_);
            const auto found = LiveSurfaceLocked(args[1]);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
            if (found == surfaces_.end()) {
                threads_[tid].error = kEglBadSurface;
                return 0U;
            }
            kind = found->second.kind;
            width = found->second.width;
            height = found->second.height;
            draw = found->second.backing;
            queued_window = found->second.native_window;
            if (kind == SurfaceKind::window) {
                window_count = std::ranges::count_if(surfaces_, [](const auto& item) {
                    return item.second.kind == SurfaceKind::window && !item.second.destroy_pending;
                });
                geometry = WindowGeometry(queued_window);
                if (!geometry) {
                    threads_[tid].error = kEglBadNativeWindow;
                    return 0U;
                }
            }
            if (threads_[tid].draw_surface != args[1]) {
                threads_[tid].error = kEglBadSurface;
                return 0U;
            }
            if (kind == SurfaceKind::window) read = surfaces_.at(threads_.at(tid).read_surface).backing;
        }
        auto* frame = graphics.CurrentFrame();
        if (frame == nullptr) {
            SetError(tid, kEglBadSurface);
            return 0U;
        }
        if (kind == SurfaceKind::window) {
            const auto target = frame->ClientVersion() >= 3 ? 0x8CA8U : 0x8D40U;
            const auto binding = static_cast<std::uint32_t>(
                frame->GetIntegers(frame->ClientVersion() >= 3 ? 0x8CAAU : 0x8CA6U, 1U).front());
            const auto restore = [&] {
                frame->BindFramebuffer(target, binding);
                frame->BindSurfaces(draw, read);
            };
            frame->ResolveMultisample();
            frame->BindSurfaces(draw, draw);
            try {
                frame->BindFramebuffer(target, 0U);
                const PresentationTarget presentation_target{queued_window, *geometry, width, height,
                                                             graphics.layout.factor};
                std::shared_ptr<SurfacePresentation> presentation;
                if (!geometry->identity.IsNull() && context_.publish_surface_pixels) {
                    std::scoped_lock lock(mutex_);
                    presentation = surfaces_.at(args[1]).presentation;
                }
                if (presentation &&
                    (!presentation->target.Same(presentation_target) || !presentation->readback->Matches(*frame))) {
                    {
                        std::scoped_lock lock(mutex_);
                        surfaces_.at(args[1]).presentation.reset();
                    }
                    RetirePresentation(std::move(presentation));
                }
                const auto direct = context_.direct_presentation;
                const bool unique =
                    !geometry->identity.IsNull() || (width == graphics.layout.logical_width &&
                                                     height == graphics.layout.logical_height && window_count == 1);
                const auto scene =
                    direct && unique && context_.certify_presentation
                        ? context_.certify_presentation(context_.native_window_owner, geometry->identity, width, height)
                        : 0;
                const bool needs_cpu = direct && direct->NeedsCpuFrame();
                const auto before_gpu_present = direct ? direct->Presented() : 0;
                bool gpu_presented = direct && direct->TryPresent(native_display_, draw, scene, geometry->generation,
                                                                  graphics.layout.factor);
                if ((gpu_presented || needs_cpu || (direct && direct->NeedsCpuFrame())) && presentation) {
                    {
                        std::scoped_lock lock(mutex_);
                        surfaces_.at(args[1]).presentation.reset();
                    }
                    RetirePresentation(std::move(presentation));
                }
                if (gpu_presented && scene != context_.certify_presentation(context_.native_window_owner,
                                                                            geometry->identity, width, height)) {
                    direct->InvalidateCertification();
                    gpu_presented = false;
                }
                if (direct && direct->NeedsCpuFrame()) {
                    graphics.frames.ResetReadback();
                    if (auto stale = graphics.frames.TakeLatestFrame()) graphics.frames.RecycleFrame(std::move(*stale));
                }
                const auto sequence =
                    direct && direct->Presented() != before_gpu_present ? graphics.frames.RecordGpuPresent() : 0;
                if (sequence) direct->FramePresented(width, height, sequence);
                if (gpu_presented) {
                    graphics.frames.ResetReadback(true);
                    surface_readbacks_.reset();
                    if (direct->TakeReadbackRequest()) {
                        try {
                            graphics.frames.CaptureAngleFrame(*frame, width, height, sequence,
                                                              [direct](AndroidBoundaryFrame captured) {
                                                                  direct->FrameCaptured(std::move(captured));
                                                              });
                        } catch (const std::exception& error) {
                            if (graphics.logger)
                                graphics.logger->Write(base::LogLevel::warn, "runtime.present.capture",
                                                       "readback failed", {}, {{"reason", error.what()}},
                                                       {.mode = base::RateLimitMode::none});
                        }
                    }
                } else if (presentation) {
                    // Like a BufferQueue swap: queue the frame behind a fence and return. The collector
                    // publishes it once the GPU completes; a surface change retires the pipeline first.
                    if (guest_graphics_retired_.load(std::memory_order_acquire) ||
                        !presentation->readback->Enqueue(*frame)) {
                        restore();
                        SetError(tid, kEglBadNativeWindow);
                        return 0U;
                    }
                } else if (!geometry->identity.IsNull() && context_.publish_surface_pixels) {
                    if (!surface_readbacks_) surface_readbacks_ = std::make_shared<SurfaceReadbackPool>();
                    auto pixels = std::shared_ptr<video::VideoFrame>(
                        surface_readbacks_->Take().release(),
                        [pool = std::weak_ptr(surface_readbacks_)](video::VideoFrame* frame) {
                            auto released = std::unique_ptr<video::VideoFrame>(frame);
                            if (const auto live = pool.lock()) live->Recycle(std::move(released));
                        });
                    pixels->width = width;
                    pixels->height = height;
                    if (graphics.layout.factor == 1U) {
                        frame->ReadRgba8(pixels->rgba8);
                    } else {
                        const auto layout = gles::MakeSupersampleLayout(width, height, graphics.layout.factor);
                        pixels->rgba8 = gles::ResolveSupersampledRgba8(frame->ReadRgba8(), layout);
                    }
                    if (guest_graphics_retired_.load(std::memory_order_acquire) ||
                        !context_.publish_surface_pixels(context_.native_window_owner, queued_window, *geometry,
                                                         std::move(pixels))) {
                        restore();
                        SetError(tid, kEglBadNativeWindow);
                        return 0U;
                    }
                    // The first frame of a target is synchronous; later swaps queue behind a fence.
                    if (context_.async_present_readback && !(direct && direct->NeedsCpuFrame())) {
                        auto readback = gles::AsyncAngleReadback::Create(
                            *frame,
                            [this, presentation_target](std::vector<std::uint8_t> rgba8) {
                                PublishPresentation(presentation_target, std::move(rgba8));
                            },
                            EglContextLogging(graphics.logger, "window-readback"));
                        if (readback) {
                            auto created = std::make_shared<SurfacePresentation>(
                                SurfacePresentation{presentation_target, std::move(readback)});
                            std::scoped_lock lock(mutex_);
                            surfaces_.at(args[1]).presentation = std::move(created);
                        }
                    }
                } else
                    graphics.PublishFrame();
                if (!gpu_presented && direct) direct->CpuFrameReady();
            } catch (...) {
                restore();
                throw;
            }
            restore();
        } else
            frame->Finish();
        {
            try {
                draw->SwapBuffers();
                std::scoped_lock lock(mutex_);
                auto& surface = surfaces_.at(args[1]);
                const auto current = geometry ? WindowGeometry(queued_window) : std::nullopt;
                if (current && current->width && current->height && current->identity == geometry->identity &&
                    current->generation == geometry->generation &&
                    (surface.width != current->width || surface.height != current->height)) {
                    auto resized = gles::EglSurfaceResources::Create(
                        native_display_, current->width * graphics.layout.factor,
                        current->height * graphics.layout.factor, surface.texture_format, surface.mipmap,
                        ColorFormat(surface.config));
                    const auto read_handle = threads_.at(tid).read_surface;
                    frame->BindSurfaces(resized, read_handle == args[1] ? resized : surfaces_.at(read_handle).backing);
                    surface.backing = std::move(resized);
                    surface.width = current->width;
                    surface.height = current->height;
                }
            } catch (const gles::EglLifecycleError& error) {
                SetError(tid, error.NativeError());
                return 0U;
            }
        }
        if (geometry && !geometry->identity.IsNull() && context_.surface_buffer_queued)
            context_.surface_buffer_queued(context_.native_window_owner, queued_window, *geometry);
        return 1U;
    }
    if constexpr (FunctionId == 9U) {
        std::scoped_lock execution_lock(graphics.execution_mutex);
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        const auto found = LiveContextLocked(args[1]);
        if (found == contexts_.end()) {
            threads_[tid].error = kEglBadContext;
            return 0U;
        }
        found->second.destroy_pending = true;
        CollectRetiredObjectsLocked();
        return 1U;
    }
    if constexpr (FunctionId == 10U) {
        std::scoped_lock execution_lock(graphics.execution_mutex);
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::shared_ptr<gles::EglSurfaceResources> retired;
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
            const auto found = LiveSurfaceLocked(args[1]);
            if (found == surfaces_.end()) {
                threads_[tid].error = kEglBadSurface;
                return 0U;
            }
            if (found->second.kind == SurfaceKind::window) retired = found->second.backing;
            found->second.destroy_pending = true;
            CollectRetiredObjectsLocked();
        }
        if (retired && context_.direct_presentation) context_.direct_presentation->ProducerRetired(retired);
        return 1U;
    }
    if constexpr (FunctionId == 11U) {
        std::scoped_lock execution_lock(graphics.execution_mutex);
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::vector<std::shared_ptr<gles::EglSurfaceResources>> retired;
        {
            std::scoped_lock lock(mutex_);
            // EGL 1.4 keeps resources that are current to any thread alive until
            // they are subsequently released. Termination does not unbind the
            // caller, invalidate another thread's current route, or fail merely
            // because this display was already terminated.
            if (!InitializedLocked()) return 1U;
            if (--display_refs_ != 0U) return 1U;
            RetireExtensionsLocked();
            for (auto& [handle, context] : contexts_) {
                static_cast<void>(handle);
                context.destroy_pending = true;
            }
            for (auto& [handle, surface] : surfaces_) {
                static_cast<void>(handle);
                if (surface.kind == SurfaceKind::window && surface.backing) retired.push_back(surface.backing);
                surface.destroy_pending = true;
            }
            CollectRetiredObjectsLocked();
            if (active_shadow_context_ != 0U && !contexts_.contains(active_shadow_context_)) {
                active_shadow_context_ = 0U;
                graphics.ResetGuestGraphics();
            }
        }
        if (context_.direct_presentation)
            for (const auto& surface : retired)
                context_.direct_presentation->ProducerRetired(surface);
        return 1U;
    }
    if constexpr (FunctionId == 12U) return TakeError(tid);
    if constexpr (FunctionId == 13U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
        }
        return PublishQueryString(args[1], tid);
    }
    if constexpr (FunctionId == 14U) {
        return ResolveProcAddress(call.CString(0), tid);
    }
    if constexpr (FunctionId == 15U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
        }
        if (args[3] == 0U) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        const auto size = std::bit_cast<std::int32_t>(args[2]);
        if (size < 0) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        try {
            EnsureNativeDisplayLocked();
            std::vector<std::uint32_t> configs;
            std::ranges::copy_if(kConfigs, std::back_inserter(configs),
                                 [this](const std::uint32_t config) { return IsConfigLocked(config); });
            const auto available = static_cast<std::uint32_t>(configs.size());
            const auto count = args[1] == 0U ? available : std::min(available, static_cast<std::uint32_t>(size));
            if (args[1] != 0U)
                for (std::uint32_t index = 0; index < count; ++index)
                    graphics.Write32(memory::GuestAddress{args[1]}.Add(index * 4U).Value(), configs[index], tid);
            graphics.Write32(args[3], count, tid);
            return 1U;
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
    }
    if constexpr (FunctionId == 16U) {
        std::scoped_lock lock(mutex_);
        return threads_[tid].context;
    }
    if constexpr (FunctionId == 17U) {
        std::scoped_lock lock(mutex_);
        if (args[0] == kEglDraw) return threads_[tid].draw_surface;
        if (args[0] == kEglRead) return threads_[tid].read_surface;
        threads_[tid].error = kEglBadParameter;
        return 0U;
    }
    if constexpr (FunctionId == 18U) {
        std::scoped_lock lock(mutex_);
        return threads_[tid].display;
    }
    if constexpr (FunctionId == 19U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::uint32_t value{};
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
            const auto context = LiveContextLocked(args[1]);
            if (context == contexts_.end()) {
                threads_[tid].error = kEglBadContext;
                return 0U;
            }
            if (args[2] == kEglConfigId)
                value = ConfigId(context->second.config);
            else if (args[2] == kEglContextClientType)
                value = kEglOpenGlEsApi;
            else if (args[2] == kEglContextClientVersion)
                value = context->second.client_version;
            else if (args[2] == kEglRenderBuffer)
                value = context->second.current_thread.has_value() ? kEglBackBuffer : kEglNone;
            else {
                threads_[tid].error = kEglBadAttribute;
                return 0U;
            }
        }
        if (args[3] == 0U) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        graphics.Write32(args[3], value, tid);
        return 1U;
    }
    if constexpr (FunctionId == 20U) {
        if (args[0] != kEglOpenGlEsApi) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        threads_[tid].bound_api = args[0];
        return 1U;
    }
    if constexpr (FunctionId == 21U) {
        std::scoped_lock lock(mutex_);
        return threads_[tid].bound_api;
    }
    if constexpr (FunctionId == 22U) {
        ReleaseThreadState(tid);
        return 1U;
    }
    if constexpr (FunctionId == 23U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        const auto interval = std::clamp(call.Scalar<std::int32_t>(1), 0, 1);
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        const auto current = threads_.find(tid);
        if (current == threads_.end() || current->second.draw_surface == 0U) {
            threads_[tid].error = kEglBadSurface;
            return 0U;
        }
        try {
            native_display_->SwapInterval(interval);
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
        surfaces_.at(current->second.draw_surface).swap_interval = static_cast<std::uint32_t>(interval);
        return 1U;
    }
    if constexpr (FunctionId == 24U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (!IsConfig(args[1])) {
            SetError(tid, kEglBadConfig);
            return 0U;
        }
        std::uint32_t texture_format{0x305CU}, texture_target{0x305CU};
        bool mipmap{};
        std::uint32_t width{};
        std::uint32_t height{};
        if (args[2] != 0U) {
            auto cursor = memory::GuestAddress{args[2]};
            bool terminated{};
            for (std::size_t word = 0U; word < kMaximumAttributeWords; word += 2U) {
                const auto attribute = calls_.address_space.Read32(cursor, tid);
                if (attribute == kEglNone) {
                    terminated = true;
                    break;
                }
                const auto value = calls_.address_space.Read32(cursor.Add(4U), tid);
                if (attribute == kEglWidth)
                    width = value;
                else if (attribute == kEglHeight)
                    height = value;
                else if (attribute == kEglTextureFormat)
                    texture_format = value;
                else if (attribute == kEglTextureTarget)
                    texture_target = value;
                else if (attribute == kEglMipmapTexture && value <= 1U)
                    mipmap = value != 0U;
                else if (attribute == kEglLargestPbuffer && value <= 1U) {
                } else {
                    SetError(tid, kEglBadAttribute);
                    return 0U;
                }
                cursor = cursor.Add(8U);
            }
            if (!terminated) {
                SetError(tid, kEglBadAttribute);
                return 0U;
            }
        }
        if ((texture_format != 0x305CU && texture_format != 0x305DU && texture_format != 0x305EU) ||
            (texture_target != 0x305CU && texture_target != 0x305FU)) {
            SetError(tid, kEglBadAttribute);
            return 0U;
        }
        if ((texture_format == 0x305CU) != (texture_target == 0x305CU) ||
            (texture_format != 0x305CU && IsMultisample(args[1]))) {
            SetError(tid, kEglBadMatch);
            return 0U;
        }
        if (width == 0U || height == 0U ||
            width > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) / graphics.layout.factor ||
            height > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) / graphics.layout.factor) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        const auto handle = next_surface_++;
        SurfaceState surface{kFakeDisplay, args[1], SurfaceKind::pbuffer, width, height};
        surface.texture_format = texture_format;
        surface.mipmap = mipmap;
        try {
            EnsureNativeDisplayLocked();
            surface.backing = gles::EglSurfaceResources::Create(native_display_, width * graphics.layout.factor,
                                                                height * graphics.layout.factor, texture_format, mipmap,
                                                                ColorFormat(args[1]));
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
        surfaces_.emplace(handle, std::move(surface));
        return handle;
    }
    if constexpr (FunctionId == 25U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (!IsConfig(args[1])) {
            SetError(tid, kEglBadConfig);
            return 0U;
        }
        if (args[3] != 0U && calls_.address_space.Read32(memory::GuestAddress{args[3]}, tid) != kEglNone) {
            SetError(tid, kEglBadAttribute);
            return 0U;
        }
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
        }
        SetError(tid, kEglBadNativePixmap);
        return 0U;
    }
    if constexpr (FunctionId == 26U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
            if (LiveSurfaceLocked(args[1]) == surfaces_.end()) {
                threads_[tid].error = kEglBadSurface;
                return 0U;
            }
        }
        SetError(tid, kEglBadNativePixmap);
        return 0U;
    }
    if constexpr (FunctionId == 27U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        if (LiveSurfaceLocked(args[1]) == surfaces_.end()) {
            threads_[tid].error = kEglBadSurface;
            return 0U;
        }
        if (args[2] == kEglMipmapLevel) {
            auto& surface = surfaces_.at(args[1]);
            if (surface.kind != SurfaceKind::pbuffer || !surface.mipmap) {
                threads_[tid].error = kEglBadMatch;
                return 0U;
            }
            try {
                surface.backing->SetAttribute(args[2], std::bit_cast<std::int32_t>(args[3]));
            } catch (const gles::EglLifecycleError& error) {
                threads_[tid].error = error.NativeError();
                return 0U;
            }
            surface.mipmap_level = args[3];
            return 1U;
        }
        if ((args[2] == kEglSwapBehavior && args[3] == kEglBufferDestroyed) ||
            (args[2] == kEglMultisampleResolve && args[3] == kEglMultisampleResolveDefault))
            return 1U;
        threads_[tid].error =
            (args[2] == kEglSwapBehavior || args[2] == kEglMultisampleResolve) ? kEglBadMatch : kEglBadAttribute;
        return 0U;
    }
    if constexpr (FunctionId == 28U || FunctionId == 29U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::scoped_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        if (LiveSurfaceLocked(args[1]) == surfaces_.end()) {
            threads_[tid].error = kEglBadSurface;
            return 0U;
        }
        if (args[2] != kEglBackBuffer) {
            threads_[tid].error = kEglBadParameter;
            return 0U;
        }
        auto& surface = surfaces_.at(args[1]);
        if (surface.kind != SurfaceKind::pbuffer || surface.texture_format == 0x305CU) {
            threads_[tid].error = kEglBadMatch;
            return 0U;
        }
        try {
            surface.backing->BindTexture(FunctionId == 28U);
            return 1U;
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
    }
    if constexpr (FunctionId == 30U || FunctionId == 32U) {
        {
            std::scoped_lock lock(mutex_);
            const auto current = threads_.find(tid);
            if (current == threads_.end() || current->second.context == 0U) return 1U;
            if (current->second.draw_surface == 0U) {
                threads_[tid].error = kEglBadCurrentSurface;
                return 0U;
            }
        }
        auto* frame = graphics.CurrentFrame();
        if (frame == nullptr) {
            SetError(tid, kEglBadCurrentSurface);
            return 0U;
        }
        frame->Finish();
        return 1U;
    }
    if constexpr (FunctionId == 31U) {
        if (args[0] != kEglCoreNativeEngine) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        return 1U;
    }
    if constexpr (FunctionId == 33U) {
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        if (!IsConfig(call.Argument(3))) {
            SetError(tid, kEglBadConfig);
            return 0U;
        }
        if (args[1] != kEglOpenVgImage || args[2] == 0U) {
            SetError(tid, kEglBadParameter);
            return 0U;
        }
        const auto attributes = call.Argument(4);
        if (attributes != 0U && calls_.address_space.Read32(memory::GuestAddress{attributes}, tid) != kEglNone) {
            SetError(tid, kEglBadAttribute);
            return 0U;
        }
        {
            std::scoped_lock lock(mutex_);
            if (!InitializedLocked()) {
                threads_[tid].error = kEglNotInitialized;
                return 0U;
            }
        }
        SetError(tid, kEglBadMatch);
        return 0U;
    }
    if constexpr (FunctionId >= 34U && FunctionId <= 41U) {
        std::unique_lock execution_lock(graphics.execution_mutex);
        graphics.ActivateCurrentContext();
        if (args[0] != kFakeDisplay) {
            SetError(tid, kEglBadDisplay);
            return 0U;
        }
        std::unique_lock lock(mutex_);
        if (!InitializedLocked()) {
            threads_[tid].error = kEglNotInitialized;
            return 0U;
        }
        try {
            EnsureNativeDisplayLocked();
            if constexpr (FunctionId == 34U) {
                if (args[1] != 0x30F9U && args[1] != 0x30FAU) {
                    threads_[tid].error = kEglBadAttribute;
                    return 0U;
                }
                const auto attributes = ReadAttributes(call.Pointer<std::int32_t>(2), tid);
                const auto native = native_display_->CreateSync(args[1], attributes);
                const auto handle = next_sync_++;
                syncs_.emplace(handle, native);
                return handle;
            } else if constexpr (FunctionId == 39U) {
                const auto context = LiveContextLocked(args[1]);
                if (context == contexts_.end()) {
                    threads_[tid].error = kEglBadContext;
                    return 0U;
                }
                // Only GL object names cross this bridge. A native-buffer/pixmap
                // guest address must never be reinterpreted as a host pointer.
                if (args[2] != 0x30B1U && args[2] != 0x30B9U && !(args[2] >= 0x30B3U && args[2] <= 0x30B8U)) {
                    threads_[tid].error = kEglBadParameter;
                    return 0U;
                }
                const auto attributes = ReadAttributes(call.Pointer<std::int32_t>(4), tid);
                const auto native =
                    native_display_->CreateImage(context->second.frame->NativeContext(), args[2], args[3], attributes);
                const auto handle = next_image_++;
                images_.emplace(handle, native);
                return handle;
            } else if constexpr (FunctionId == 40U) {
                const auto image = images_.find(args[1]);
                if (image == images_.end()) {
                    threads_[tid].error = kEglBadParameter;
                    return 0U;
                }
                native_display_->DestroyImage(image->second);
                images_.erase(image);
                return 1U;
            } else {
                const auto sync = syncs_.find(args[1]);
                if (sync == syncs_.end()) {
                    threads_[tid].error = kEglBadParameter;
                    return 0U;
                }
                if constexpr (FunctionId == 35U) {
                    native_display_->DestroySync(sync->second);
                    syncs_.erase(sync);
                    return 1U;
                } else if constexpr (FunctionId == 36U) {
                    const auto timeout = static_cast<std::uint64_t>(call.Argument(4)) |
                                         (static_cast<std::uint64_t>(call.Argument(5)) << 32U);
                    const auto native = sync->second;
                    auto display = native_display_;
                    lock.unlock();
                    execution_lock.unlock();
                    try {
                        return display->ClientWaitSync(native, args[2], timeout);
                    } catch (const gles::EglLifecycleError& error) {
                        SetError(tid, error.NativeError());
                        return 0U;
                    }
                } else if constexpr (FunctionId == 37U) {
                    auto output = gles::GuestBuffer::Prepare(calls_.address_space, memory::GuestAddress{args[3]}, 4U,
                                                             gles::GuestTransferDirection::output, false, tid);
                    const auto value = native_display_->SyncAttribute(sync->second, args[2]);
                    const auto word = std::bit_cast<std::uint32_t>(value);
                    for (std::size_t index = 0; index < 4; ++index)
                        output.WritableBytes()[index] = static_cast<std::byte>(word >> (index * 8U));
                    output.Commit();
                    return 1U;
                } else if constexpr (FunctionId == 41U) {
                    native_display_->SignalSync(sync->second, args[2]);
                    return 1U;
                } else {
                    native_display_->WaitSync(sync->second, args[2]);
                    return 1U;
                }
            }
        } catch (const gles::EglLifecycleError& error) {
            threads_[tid].error = error.NativeError();
            return 0U;
        }
    }
    throw std::logic_error("unbound concrete libEGL export");
}

// Pacing waits after a successful swap has published its frame and released every module lock,
// like a real swap blocking for the next free buffer.
void EglModule::PaceWindowSwap(const A32CallFrame& call) {
    // Managed (Java) facades already swap once per lifecycle frame, which the host loop paces.
    if (call.HostInvoked()) return;
    const auto surface = call.Argument(1);
    if (context_.pace_window_swap) {
        {
            std::scoped_lock lock(mutex_);
            const auto found = surfaces_.find(surface);
            if (found == surfaces_.end() || found->second.kind != SurfaceKind::window) return;
        }
        // A Java producer that swaps natively completes the same lifecycle frame.
        if (context_.pace_window_swap(context_.native_window_owner, surface)) return;
    }
    if (context_.frame_period_ns == 0) return;
    std::uint64_t wait{};
    {
        std::scoped_lock lock(mutex_);
        const auto found = surfaces_.find(surface);
        if (found == surfaces_.end() || found->second.kind != SurfaceKind::window) return;
        auto& pacer = found->second.pacer;
        if (pacer.PeriodNs() == 0) pacer = hal::FramePacer{context_.frame_period_ns};
        wait = pacer.Reserve(hal::Clock::SteadyTimestampNs());
    }
    base::OffCpuWait([&] { hal::SleepPreciseNs(wait); });
}

#define OGPLAY_DEFINE_EGL(name, id, count, method)                                                                     \
    std::uint32_t EglModule::method(const A32CallFrame& call) {                                                        \
        if constexpr (id != 12U) ClearError(call.ThreadId());                                                          \
        const auto result = ExecuteExport<id>(call);                                                                   \
        if constexpr (id == 8U) {                                                                                      \
            if (result != 0U) PaceWindowSwap(call);                                                                    \
        }                                                                                                              \
        return result;                                                                                                 \
    }
OGPLAY_EGL_BOUNDARY_EXPORTS(OGPLAY_DEFINE_EGL)
#define OGPLAY_DEFINE_IMAGE(name, id, count, method)                                                                   \
    std::uint32_t EglModule::method(const A32CallFrame& call) {                                                        \
        return ExecuteExport<id>(call);                                                                                \
    }
OGPLAY_GLES_IMAGE_EXPORTS(OGPLAY_DEFINE_IMAGE)
#undef OGPLAY_DEFINE_IMAGE
#undef OGPLAY_DEFINE_EGL
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace ogplay::runtime
