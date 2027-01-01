#include "ogplay/runtime/boundary/android_boundary_hle.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/generated/gles1_catalog.h"
#include "ogplay/gles/generated/gles2_extensions_catalog.h"
#include "ogplay/gles/generated/gles1_extensions_catalog.h"
#include "ogplay/gles/generated/gles2_catalog.h"
#include "ogplay/gles/generated/gles3_catalog.h"
#include "ogplay/gles/guest_transfer.h"
#include "ogplay/gles/supersample.h"
#include "runtime/boundary/services/graphics_dispatch.h"
#include "runtime/boundary/services/android_boundary_services.h"
#include "runtime/boundary/services/graphics_boundary_context.h"
#include "runtime/boundary/services/frame_service.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/services/guest_gl_context.h"
#include "ogplay/runtime/bionic/guest_symbol_override_metadata.h"
#include "runtime/bionic/libc_override_module.h"
#include "runtime/bionic/libdl_override_module.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/core/boundary_fault.h"
#include "runtime/boundary/core/boundary_fast_router.h"
#include "runtime/boundary/core/boundary_thunk_arena.h"
#include "runtime/boundary/modules/android/android_exports.h"
#include "runtime/boundary/modules/android/android_module.h"
#include "runtime/boundary/modules/egl/egl_exports.h"
#include "runtime/boundary/modules/egl/egl_module.h"
#include "runtime/boundary/modules/gles1/gles1_completion.h"
#include "runtime/boundary/modules/gles1/gles1_dispatch.h"
#include "runtime/boundary/modules/gles1/gles1_module.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/modules/gles1/gles1_fixed.h"
#include "runtime/boundary/modules/gles1/gles1_query.h"
#include "runtime/boundary/modules/gles1/gles1_remaining.h"
#include "runtime/boundary/modules/gles2/gles2_module.h"
#include "runtime/boundary/modules/gles3/gles3_module.h"
#include "runtime/boundary/modules/log/log_exports.h"
#include "runtime/boundary/modules/log/log_module.h"
#include "runtime/boundary/modules/zlib/zlib_module.h"
#include "runtime/boundary/modules/module_catalog.h"
#include "runtime/boundary/modules/opensles/opensles_module.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"
#include "runtime/boundary/modules/opensles/opensles_exports.h"

#include "runtime/boundary/modules/bitmap/bitmap_module.h"
#include "runtime/boundary/modules/bitmap/bitmap_exports.h"

namespace ogplay::runtime {
namespace {
consteval std::size_t FindCoreEntry(std::string_view name, const auto& functions) {
    for (std::size_t i = 0; i < functions.size(); ++i)
        if (functions[i].name == name) return i;
    return functions.size();
}

constexpr std::size_t kMaximumShaderSourceCount = 1024;
constexpr std::size_t kMaximumShaderSourceBytes = 4U * 1024U * 1024U;

}  // namespace

class AndroidBoundaryHle::Impl final {
public:
    Impl(memory::AddressSpace& address_space, const gles::AngleBackend backend, const std::uint32_t width,
         const std::uint32_t height, const std::uint32_t supersample_factor, const AndroidBoundaryOptions options)
        : address_space_(address_space), backend_(backend),
          layout_(gles::MakeSupersampleLayout(width, height, supersample_factor)),
          symbols_(detail::BuildAndroidBoundarySymbols()),
          descriptors_(detail::BuildAndroidBoundaryDescriptors(symbols_)), provider_(symbols_),
          thunk_arena_(address_space_), fast_router_(thunk_arena_),
          frame_service_(layout_, descriptors_, options.async_present_readback,
                         EglContextLogging(options.logger, "frame-readback")),
          gles_dispatch_(address_space, gl_context_), gles1_state_(gl_context_.Shared()),
          gles1_draw_state_(options.allow_gles1_single_stage_texcoord_fallback, options.logger),
          call_services_{address_space_, fault_store_, this, &ServiceRecordGpuCall, options.logger, options.ledger},
          android_services_{address_space_}, graphics_context_{backend_,
                                                               layout_,
                                                               gl_context_,
                                                               api_routing_,
                                                               gles_dispatch_,
                                                               angle_frame_,
                                                               gl_owner_,
                                                               managed_surface_,
                                                               frame_service_,
                                                               graphics_execution_mutex_,
                                                               this,
                                                               &ServiceRequireFrame,
                                                               &ServiceInitializeGuestGlDefaults,
                                                               &ServiceReleaseManagedSurface,
                                                               &ServicePublishFrame,
                                                               &ServiceResetGuestGraphics,
                                                               &ServiceWrite32,
                                                               &ServiceWriteRequired32,
                                                               &ServiceReadCString,
                                                               &ServiceReadShaderSources,
                                                               &ServiceCurrentFrame,
                                                               &ServiceActivateContext},
          egl_context_{graphics_context_,
                       api_routing_,
                       symbols_,
                       descriptors_,
                       gles1_state_,
                       gles1_draw_state_,
                       gles1_legacy_state_,
                       this,
                       options.ledger,
                       +[](void* owner, memory::GuestAddress window) {
                           return static_cast<Impl*>(owner)->android_module_.NativeWindowGeometry(window);
                       },
                       +[](void* owner, memory::GuestAddress window, const AndroidSurfaceWindow& expected) {
                           static_cast<Impl*>(owner)->android_module_.NotifySurfaceBufferQueued(window, expected);
                       },
                       +[](void* owner, memory::GuestAddress window, const AndroidSurfaceWindow& expected,
                           std::shared_ptr<video::VideoFrame> pixels) {
                           return static_cast<Impl*>(owner)->android_module_.PublishSurfacePixels(window, expected,
                                                                                                  std::move(pixels));
                       },
                       +[](void* owner, memory::GuestAddress window, const AndroidSurfaceWindow& geometry) {
                           return static_cast<Impl*>(owner)->android_module_.ConnectEglWindow(window, geometry);
                       },
                       +[](void* owner, memory::GuestAddress window, const AndroidSurfaceWindow& geometry) {
                           static_cast<Impl*>(owner)->android_module_.DisconnectEglWindow(window, geometry);
                       },
                       +[](void* owner, std::uint32_t surface) {
                           return static_cast<Impl*>(owner)->android_module_.PaceWindowSwap(surface);
                       },
                       options.frame_period_ns,
                       options.async_present_readback,
                       options.display_mode,
                       options.direct_presentation,
                       +[](void* owner, memory::GuestAddress window, std::uint32_t width, std::uint32_t height) {
                           return static_cast<Impl*>(owner)->android_module_.CertifyPresentation(window, width, height);
                       }},
          android_module_(call_services_, android_services_, options.loopers, options.logger, options.ledger,
                          options.obb),
          bitmap_module_(call_services_), egl_module_(call_services_, egl_context_),
          gles1_module_(call_services_, graphics_context_, gles1_state_, gles1_legacy_state_, gles1_draw_state_,
                        gles1_dispatch_, gles1_extensions_dispatch_),
          gles2_module_(call_services_, graphics_context_), gles3_module_(call_services_, graphics_context_),
          log_context_{address_space_,          options.logger,           this,
                       &ServiceRecordFastFault, options.guest_file_owner, options.read_guest_file},
          log_module_(log_context_), open_sles_module_(call_services_, open_sles_mixer_, options.open_sles_callbacks,
                                                       options.open_sles_media, options.open_sles_pcm_device),
          zlib_module_(call_services_, options.zlib), libc_override_module_(call_services_),
          libdl_override_module_(call_services_, options.dynamic_link) {
        graphics_context_.compressed_texture_policy = options.compressed_texture_policy;
        graphics_context_.logger = options.logger;
        // EGL_NV_system_time ships with the Tegra driver.
        if (options.gl_vendor == "NVIDIA Corporation" && options.gl_renderer.starts_with("NVIDIA Tegra"))
            egl_context_.nv_system_time_ns = std::move(options.monotonic_nanos);
        gl_identity_ = {options.gl_vendor, options.gl_renderer};
        gles_dispatch_.SetGuestGlIdentity(gl_identity_);
        graphics_context_.submit_unswapped_work = &ServiceSubmitUnswappedWork;
        detail::BindAndroidBoundaryGles1Core(
            gles1_dispatch_, gles1_state_, address_space_, layout_.factor,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); },
            [this](const std::string_view operation) { return ServiceCurrentFrame(this, operation); });
        detail::BindAndroidBoundaryGles1Textures(
            gles1_dispatch_, gles1_state_, address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); },
            buffer_mappings_);
        detail::BindAndroidBoundaryGles1Draw(
            gles1_dispatch_, gles1_extensions_dispatch_, gles1_draw_state_, gles1_state_, gles1_legacy_state_,
            address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); });
        detail::BindAndroidBoundaryGles1MapBuffer(
            gles1_extensions_dispatch_, buffer_mappings_, gles1_state_, address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); });
        detail::BindAndroidBoundaryGles1FramebufferObject(
            gles1_extensions_dispatch_, gles1_state_, address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); });
        detail::BindAndroidBoundaryGles1Queries(
            gles1_dispatch_, gles1_query_strings_, [this](const std::uint32_t parameter) {
                // GLES1 reports the fixed-function profile; leaking the ANGLE
                // ES3 backend strings would mislead version-parsing engines.
                // The extension list advertises exactly what this boundary
                // implements.
                switch (parameter) {
                case 0x1F02U: return std::string{"OpenGL ES-CM 1.1"};
                case 0x1F03U: return Gles1ExtensionString(RequireFrame("glGetString"));
                default: return GuestGlString(RequireFrame("glGetString"), parameter, gl_identity_);
                }
            });
        detail::BindAndroidBoundaryGles1Legacy(
            gles1_dispatch_, gles1_legacy_state_, gles1_state_, gles1_draw_state_, address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); });
        detail::BindAndroidBoundaryGles1Completion(
            gles1_dispatch_, gles1_state_, gles1_legacy_state_, address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); });
        detail::BindAndroidBoundaryGles1Remaining(
            gles1_dispatch_, gles1_state_, gles1_legacy_state_, gles1_draw_state_, address_space_,
            [this](const std::string_view operation) -> gles::AngleFrame& { return RequireFrame(operation); });
        gles1_dispatch_.Seal();
        gles1_extensions_dispatch_.Seal();
        SealBindings();
    }

    [[nodiscard]] BoundaryCallServices& CallServices() noexcept { return call_services_; }

    void SetBitmapHooks(AndroidBitmapHooks hooks) { bitmap_module_.SetHooks(hooks); }

    void SetDeviceLocaleProvider(std::function<DeviceLocale()> provider) {
        android_services_.device_locale = std::move(provider);
    }

    void SetSurfaceHooks(AndroidSurfaceHooks hooks) { android_module_.SetSurfaceHooks(hooks); }

    void SetMotionEventLookup(AndroidMotionEventLookup lookup) {
        android_module_.SetMotionEventLookup(std::move(lookup));
    }

    memory::GuestAddress AcquireSurfaceWindow(const AndroidSurfaceWindow& surface) {
        return android_module_.AcquireSurfaceWindow(surface);
    }

    void UpdateSurfaceWindow(const AndroidSurfaceWindow& surface) { android_module_.UpdateSurfaceWindow(surface); }

    void RetireSurfaceWindow(memory::GuestAddress identity) { android_module_.RetireSurfaceWindow(identity); }

    void SetSensorDirectory(std::shared_ptr<const AndroidSensorDirectory> directory,
                            std::shared_ptr<AndroidSensorSource> source) {
        android_module_.SetSensorDirectory(std::move(directory), std::move(source));
    }

    AndroidSensorQueues& SensorQueues() { return android_module_; }

    void SetAssetManagerHooks(AndroidAssetManagerHooks hooks) { android_module_.SetAssetManagerHooks(hooks); }

    void RetireObbResources() { android_module_.RetireObbResources(); }

    memory::GuestAddress RegisterAssetManager(std::shared_ptr<AndroidAssetManagerSource> source) {
        return android_module_.RegisterAssetManager(std::move(source));
    }

    std::shared_ptr<const AndroidAssetSource> ResolveAsset(memory::GuestAddress token) {
        return android_module_.ResolveAsset(token);
    }

    void UnregisterAssetManager(memory::GuestAddress manager) { android_module_.UnregisterAssetManager(manager); }

    void MapThunks() {
        graphics_context_.buffer_mappings = &buffer_mappings_;
        gles_dispatch_.SetBufferMappings(buffer_mappings_);
        buffer_mappings_.SetDataObserver(
            this, +[](void* owner, std::uint32_t group, std::uint32_t target, std::uint32_t offset,
                      std::span<const std::byte> bytes, bool whole) {
                auto& self = *static_cast<Impl*>(owner);
                if (self.gl_context_.ShareGroup() != group || (target != 0x8892U && target != 0x8893U)) return;
                if (whole)
                    self.gles1_state_.SetBufferData(target, bytes);
                else
                    self.gles1_state_.SetBufferSubData(target, offset, bytes);
            });
        graphics_context_.retire_share_group = [](void* owner, const std::uint32_t group) {
            auto& self = *static_cast<Impl*>(owner);
            self.buffer_mappings_.RetireShareGroup(group);
            self.gles3_module_.RetireShareGroup(group);
        };
        thunk_arena_.Map(descriptors_.size());
        const auto* open_sles = AndroidBoundaryCatalog(AndroidApi::api19).FindModule("libOpenSLES.so");
        if (open_sles == nullptr) {
            throw std::logic_error("OpenSL ES module metadata is missing");
        }
        MapOpenSlesStaticAbi(address_space_, *open_sles);
        open_sles_module_.MapGuestObjectArena();
        buffer_mappings_.MapGuestArena();
        libdl_override_module_.MapErrorArena();
    }

    [[nodiscard]] cpu::HostCallHook FastHostCallHook() noexcept { return fast_router_.Hook(); }

    [[nodiscard]] cpu::HostCallHook RenewableFastHostCallHook() noexcept { return fast_router_.RenewableHook(); }

    void OpenManagedSurface() {
        if (angle_frame_.has_value()) {
            throw std::logic_error("Android boundary already has a current ANGLE frame");
        }
        angle_frame_.emplace(gles::AngleFrame::CreatePbuffer(
            backend_, layout_.render_width, layout_.render_height, 2, 0, graphics_context_.compressed_texture_policy,
            EglContextLogging(graphics_context_.logger, "managed-surface")));
        LogCompressedTextureCapabilities(*angle_frame_, graphics_context_.logger);
        gl_owner_ = std::this_thread::get_id();
        InitializeGuestGlDefaults();
        managed_surface_ = true;
        frame_service_.SetRenderTargetReady(true);
    }

    void BindManagedSurfaceOnCallingThread() {
        auto& frame = RequireFrame("bind managed surface");
        if (angle_frame_ && &frame == &*angle_frame_) implicit_managed_current_ = false;
    }

    void ReleaseManagedSurfaceFromCallingThread() {
        if (!angle_frame_.has_value()) {
            throw std::runtime_error("release managed surface has no current ANGLE frame");
        }
        if (!gl_owner_.has_value()) {
            return;
        }
        if (*gl_owner_ != std::this_thread::get_id()) {
            throw std::runtime_error("release managed surface violates GL context thread affinity");
        }
        angle_frame_->ReleaseCurrent();
        gl_owner_.reset();
        implicit_managed_current_ = false;
    }

    [[nodiscard]] bool ManagedSurfaceIsOpen() const noexcept { return managed_surface_ && angle_frame_.has_value(); }

    // The fixed-function profile's own extensions, then the backed ones it shares with GLES2.
    [[nodiscard]] static std::string Gles1ExtensionString(gles::AngleFrame& frame) {
        auto result = std::string{"GL_OES_texture_cube_map "
                                  "GL_OES_matrix_palette "
                                  "GL_OES_framebuffer_object "
                                  "GL_OES_rgb8_rgba8 "};
        for (const auto extension : frame.TextureCapabilities().gles1_extensions) {
            result.append(extension);
            result.push_back(' ');
        }
        const auto extensions = GuestGlesExtensions(frame);
        for (const std::string_view shared : {"GL_OES_mapbuffer", "GL_OES_EGL_image"}) {
            if (std::ranges::find(extensions, shared) == extensions.end()) continue;
            result.append(shared);
            result.push_back(' ');
        }
        return result;
    }

    [[nodiscard]] std::string ManagedEglString(const std::uint32_t parameter) {
        return egl_module_.QueryStringValue(parameter);
    }

    void OnEglThreadExit(std::uint64_t thread_id) noexcept {
        try {
            egl_module_.ReleaseThreadState(thread_id);
        } catch (const std::exception& error) {
            if (graphics_context_.logger)
                graphics_context_.logger->Write(base::LogLevel::error, "guest.egl", error.what(),
                                                {.guest_thread = thread_id});
        }
    }
    void LatchManagedEglError(const std::uint64_t thread_id, const std::uint32_t error) {
        egl_module_.LatchError(thread_id, error);
    }

    gles::ExternalTextureContext UseExternalTexture(const gles::ExternalTextureCall& call) {
        if (guest_graphics_retired_.load(std::memory_order_acquire))
            throw gles::ExternalTextureError(gles::ExternalTextureError::Reason::no_context, "guest graphics retired");
        auto* frame = egl_module_.CurrentFrameForHostThread(std::this_thread::get_id(), "SurfaceTexture");
        if (!frame && angle_frame_ && angle_frame_->IsCurrentOnCallingThread()) frame = &*angle_frame_;
        if (!frame)
            throw gles::ExternalTextureError(gles::ExternalTextureError::Reason::no_context,
                                             "SurfaceTexture has no current EGL context");
        const auto result = frame->UseExternalTexture(call);
        if (call.operation == gles::ExternalTextureCall::Operation::detach)
            gl_context_.Shared().DeleteTextures(std::span(&call.texture, 1));
        else if (call.operation != gles::ExternalTextureCall::Operation::query)
            gl_context_.Shared().BindTexture(0x8D65U, call.texture);
        return result;
    }

    [[nodiscard]] std::uint32_t InvokeManagedGles(const gles::GlesApi api, const std::string_view name,
                                                  const std::span<const std::uint32_t> arguments,
                                                  const std::uint64_t thread_id) {
        const auto function = gles::FindGlesFunction(api, name);
        if (!function.has_value()) {
            throw std::invalid_argument("managed GLES entry is outside the API 19 catalog: " + std::string(name));
        }
        return InvokeManagedGles(api, *function, arguments, thread_id);
    }

    [[nodiscard]] std::uint32_t InvokeManagedGles(const gles::GlesApi api, const gles::GlesThunkId function,
                                                  const std::span<const std::uint32_t> arguments,
                                                  const std::uint64_t thread_id) {
        const auto& entry = managed_gles_.at(static_cast<std::size_t>(api)).at(static_cast<std::size_t>(function));
        if (arguments.size() != entry.abi_word_count) {
            throw std::invalid_argument("managed GLES argument count does not match catalog: " +
                                        std::string(gles::DescribeGlesFunction(api, function).name));
        }
        if (guest_graphics_retired_.load(std::memory_order_acquire)) return 0U;
        const auto& binding = fast_router_.Entry(entry.slot);
        const A32CallFrame call(arguments, thread_id);
        const auto result = binding.slow(binding.self, call);
        RecordGpuCall(entry.slot, call.RegisterArguments(), binding.gpu, call.GlError());
        return result.low;
    }

    [[nodiscard]] std::uint32_t InvokeManagedEgl(const std::string_view name,
                                                 const std::span<const std::uint32_t> arguments,
                                                 const std::uint64_t thread_id) {
        const auto found = std::ranges::find_if(descriptors_, [&](const auto& descriptor) {
            return descriptor.library == "libEGL.so" && descriptor.name == name;
        });
        if (found == descriptors_.end()) {
            throw std::invalid_argument("managed EGL entry is outside the API 19 catalog: " + std::string(name));
        }
        if (arguments.size() != found->parameter_count) {
            throw std::invalid_argument("managed EGL argument count does not match catalog: " + std::string(name));
        }
        if (guest_graphics_retired_.load(std::memory_order_acquire)) return 0U;
        const auto index = static_cast<std::size_t>(std::distance(descriptors_.begin(), found));
        const auto& binding = fast_router_.Entry(index);
        const A32CallFrame call(arguments, thread_id);
        const auto result = binding.slow(binding.self, call);
        RecordGpuCall(index, call.RegisterArguments(), binding.gpu, call.GlError());
        return result.low;
    }

    void RetireGuestGraphics() noexcept {
        guest_graphics_retired_.store(true, std::memory_order_release);
        egl_module_.RetireGuestGraphics();
    }

    void PresentManagedSurface() {
        if (!managed_surface_ || !angle_frame_.has_value()) {
            throw std::logic_error("Android boundary managed surface is not open");
        }
        PublishFrame();
    }

    void CloseManagedSurface() {
        if (!managed_surface_ || !angle_frame_.has_value()) {
            throw std::logic_error("Android boundary managed surface is not open");
        }
        frame_service_.SetRenderTargetReady(false);
        gl_owner_.reset();
        implicit_managed_current_ = false;
        angle_frame_.reset();
        managed_surface_ = false;
        buffer_mappings_.RetireShareGroup(gl_context_.ShareGroup());
        gles3_module_.RetireShareGroup(gl_context_.ShareGroup());
        ResetGuestGraphics();
    }

    [[nodiscard]] SupervisorCallProgress HandleWithProgress(cpu::Cpu& cpu, const cpu::RunResult& stopped) {
        if (stopped.reason == cpu::RunStopReason::host_call_fault && stopped.immediate == 2U) {
            const auto state = cpu.GetState();
            auto pending = fault_store_.Take(state.ThreadId(), stopped.pc);
            if (!pending) return SupervisorCallProgress::not_handled;
            std::rethrow_exception(pending);
        }
        if (!thunk_arena_.IsMapped() || stopped.reason != cpu::RunStopReason::supervisor_call ||
            stopped.immediate != 2) {
            return SupervisorCallProgress::not_handled;
        }
        const auto* descriptor = detail::DecodeAndroidBoundaryThunk(stopped.pc.Value(), descriptors_);
        if (descriptor == nullptr) {
            return SupervisorCallProgress::not_handled;
        }
        const auto descriptor_index = static_cast<std::size_t>(descriptor - descriptors_.data());
        if (guest_graphics_retired_.load(std::memory_order_acquire) &&
            (descriptor->library == "libGLESv1_CM.so" || descriptor->library == "libGLESv2.so" ||
             descriptor->library == "$egl.proc")) {
            auto state = cpu.GetState();
            state.SetRegister(cpu::CoreRegister::r0, 0U);
            cpu.SetState(state);
            return SupervisorCallProgress::handled_idle;
        }
        const auto& binding = fast_router_.Entry(descriptor_index);
        auto state = cpu.GetState();
        const A32CallFrame call(address_space_, state, descriptor->parameter_count);
        const auto arguments = call.RegisterArguments();
        BoundaryResult result{};
        try {
            result = binding.slow(binding.self, call);
        } catch (const gles::GuestTransferError& error) {
            throw gles::GuestTransferError(
                "Android boundary guest transfer failed in " + std::string(descriptor->library) + "!" +
                std::string(descriptor->name) + ": " + error.what() + "; r0=" + std::to_string(arguments[0]) +
                " r1=" + std::to_string(arguments[1]) + " r2=" + std::to_string(arguments[2]) +
                " r3=" + std::to_string(arguments[3]) + " sp=" + std::to_string(state.Register(cpu::CoreRegister::sp)) +
                " lr=" + std::to_string(state.Register(cpu::CoreRegister::lr)) +
                " thread=" + std::to_string(state.ThreadId()));
        }
        RecordGpuCall(descriptor_index, arguments, binding.gpu, call.GlError());
        state.SetRegister(cpu::CoreRegister::r0, result.low);
        if (result.wide) state.SetRegister(cpu::CoreRegister::r1, result.high);
        cpu.SetState(state);

        return detail::ClassifyAndroidBoundaryProgress(descriptor->library, descriptor->name, result.low);
    }

    memory::GuestAddress PrepareThreadLooper(std::uint64_t tid) { return android_module_.PrepareThreadLooper(tid); }

    void PollThreadLooper(std::uint64_t tid, const AndroidLooperPollDelay& poll_delay) {
        android_module_.PollThreadLooper(tid, poll_delay);
    }

    void WakeThreadLooper(std::uint64_t tid) { android_module_.WakeThreadLooper(tid); }

    void NotifyLooperPollers() { android_module_.NotifyLooperPollers(); }

    void RetireThreadLooper(std::uint64_t tid) { android_module_.RetireThreadLooper(tid); }

    void ShutdownLoopers() { android_module_.ShutdownLoopers(); }

    void NotifyFileWrite() { android_module_.NotifyFileWrite(); }

    void RegisterNativeActivity(NativeActivityBoundaryResources resources) {
        android_module_.RegisterNativeActivity(std::move(resources));
    }

    void UnregisterNativeActivity(memory::GuestAddress activity) { android_module_.UnregisterNativeActivity(activity); }

    memory::GuestAddress SetNativeActivityWindow(memory::GuestAddress activity, bool active,
                                                 std::optional<AndroidSurfaceWindow> surface) {
        return android_module_.SetNativeActivityWindow(activity, active, surface);
    }

    void SetNativeActivityInput(memory::GuestAddress activity, bool active) {
        android_module_.SetNativeActivityInput(activity, active);
    }

    void PushInput(const AndroidBoundaryInput& input) { android_module_.PushInput(input); }

    void PushQueueInput(memory::GuestAddress queue, const AndroidBoundaryInput& input,
                        std::function<void(bool)> finish) {
        android_module_.PushQueueInput(queue, input, std::move(finish));
    }

    [[nodiscard]] std::optional<AndroidBoundaryFrame> TakeLatestFrame() { return frame_service_.TakeLatestFrame(); }

    // Host-decoded frames (e.g. video playback) enter the same store and
    // sequence as GL presents; the layout contract stays logical-sized.
    void PublishSoftwareFrame(std::vector<std::uint8_t> rgba8) {
        frame_service_.PublishSoftwareFrame(std::move(rgba8));
    }

    void PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels) {
        frame_service_.PublishSharedFrame(std::move(pixels));
    }

    void PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers) {
        frame_service_.PublishLayeredFrame(std::move(layers));
    }

    void PublishBlankFrame(std::uint8_t alpha) { frame_service_.PublishBlankFrame(alpha); }

    void RecycleFrame(AndroidBoundaryFrame&& frame) { frame_service_.RecycleFrame(std::move(frame)); }

    void SetFrameReadbackFilter(FrameReadbackFilter covered) { frame_service_.SetReadbackFilter(std::move(covered)); }

    std::vector<audio::OpenSlesConsumedBuffer> MixOpenSlesPcm16(const std::span<std::int16_t> output,
                                                                const std::uint32_t output_rate) {
        return open_sles_module_.MixAdditiveStereoPcm16(output, output_rate);
    }

    std::vector<audio::OpenSlesConsumedBuffer> MixOpenSlesIntoAccumulator(const std::span<std::int64_t> accumulator,
                                                                          const std::uint32_t output_rate) {
        return open_sles_module_.MixIntoAccumulator(accumulator, output_rate);
    }

    bool OpenSlesCallbackCurrent(const std::uint32_t object_key, const std::uint32_t generation) const {
        return open_sles_module_.CallbackCurrent(object_key, generation);
    }

    audio::OpenSlesPcmMixer& PcmPlayback() noexcept { return open_sles_mixer_; }

    [[nodiscard]] const BionicHleSymbolProvider& Symbols() const noexcept { return provider_; }

    std::optional<base::GpuStats> TryStats() const { return frame_service_.TryStats(); }

    [[nodiscard]] base::GpuStats Stats() const { return frame_service_.Stats(); }

    [[nodiscard]] std::vector<base::GpuRenderTarget> RenderTargets() const { return frame_service_.RenderTargets(); }

    [[nodiscard]] base::GpuCapabilities Capabilities() const {
        return {{}, {}, std::string(gles::AngleBackendName(backend_))};
    }

    [[nodiscard]] std::vector<base::GpuTraceEntry> Trace(const std::string_view filter, const std::size_t limit) const {
        return frame_service_.Trace(filter, limit);
    }

    [[nodiscard]] std::optional<std::vector<base::GpuTraceEntry>> TryTrace(const std::size_t limit) const {
        return frame_service_.TryTrace(limit);
    }

private:
    static void ServiceRecordFastFault(void* owner, const cpu::A32HostCallContext& context) noexcept {
        static_cast<Impl*>(owner)->fault_store_.RecordCurrent(context);
    }

    static void ServiceRecordGpuCall(void* owner, const std::size_t slot, const std::array<std::uint32_t, 4>& arguments,
                                     const bool gpu, const std::uint32_t error) {
        static_cast<Impl*>(owner)->RecordGpuCall(slot, arguments, gpu, error);
    }

    static gles::AngleFrame& ServiceRequireFrame(void* owner, const std::string_view operation) {
        return static_cast<Impl*>(owner)->RequireFrame(operation);
    }

    static bool HasNoContextQuerySemantics(const std::string_view operation) noexcept {
        return operation == "glGetString" || operation == "glGetError";
    }

    static gles::AngleFrame* ServiceCurrentFrame(void* owner, const std::string_view operation) {
        auto& self = *static_cast<Impl*>(owner);
        const auto caller = std::this_thread::get_id();
        if (auto* frame = self.egl_module_.CurrentFrameForHostThread(caller, operation); frame != nullptr) {
            if (HasNoContextQuerySemantics(operation) && !frame->IsCurrentOnCallingThread()) {
                throw std::runtime_error(std::string(operation) + ": EGL current binding mismatch");
            }
            return frame;
        }
        if (self.angle_frame_ && self.gl_owner_ == caller) {
            if (!self.angle_frame_->IsCurrentOnCallingThread()) {
                throw std::runtime_error(std::string(operation) + ": managed GL current binding mismatch");
            }
            return &*self.angle_frame_;
        }
        if (HasNoContextQuerySemantics(operation)) {
            // API19 gl_no_context logs once per thread, across both GLES libraries.
            static thread_local bool logged_no_context = false;
            if (!logged_no_context && self.graphics_context_.logger) {
                logged_no_context = true;
                self.graphics_context_.logger->Write(
                    base::LogLevel::warn, "runtime.gles.no_context",
                    "OpenGL ES call has no current context (logged once per host thread)", {},
                    {{"operation", std::string(operation)}});
            }
            return nullptr;
        }
        return &self.RequireFrame(operation);
    }

    static void ServiceActivateContext(void* owner) {
        static_cast<Impl*>(owner)->egl_module_.ActivateStateForHostThread(std::this_thread::get_id());
    }

    static void ServiceInitializeGuestGlDefaults(void* owner) {
        static_cast<Impl*>(owner)->InitializeGuestGlDefaults();
    }

    static void ServiceReleaseManagedSurface(void* owner) {
        static_cast<Impl*>(owner)->ReleaseManagedSurfaceFromCallingThread();
    }

    static void ServiceSubmitUnswappedWork(void* owner, const A32CallFrame& call) noexcept {
        auto& self = *static_cast<Impl*>(owner);
        if (self.backend_.renderer != gles::AngleRenderer::metal) return;
        const bool implicit = self.implicit_managed_current_ && self.gl_owner_ == std::this_thread::get_id() &&
                              self.angle_frame_->IsCurrentOnCallingThread();
        // The managed fallback and pbuffer contexts can stay current on a thread that never swaps.
        // Submit before another context can enter ANGLE and wait on this display's command buffer.
        auto* frame =
            implicit ? &*self.angle_frame_ : self.egl_module_.UnswappedFrameForHostThread(std::this_thread::get_id());
        if (frame == nullptr || !frame->IsCurrentOnCallingThread()) return;
        try {
            frame->Flush();
        } catch (const gles::GlesApiError& error) {
            self.graphics_context_.SetGuestError(call, error.Code());
        }
    }

    static void ServicePublishFrame(void* owner) { static_cast<Impl*>(owner)->PublishFrame(); }

    static void ServiceResetGuestGraphics(void* owner) { static_cast<Impl*>(owner)->ResetGuestGraphics(); }

    static void ServiceWrite32(void* owner, const std::uint32_t address, const std::uint32_t value,
                               const std::uint64_t thread_id) {
        static_cast<Impl*>(owner)->Write32(address, value, thread_id);
    }

    static void ServiceWriteRequired32(void* owner, const std::uint32_t address, const std::uint32_t value,
                                       const std::uint64_t thread_id, const std::string_view operation) {
        static_cast<Impl*>(owner)->WriteRequired32(address, value, thread_id, operation);
    }

    static std::string ServiceReadCString(void* owner, const std::uint32_t address, const std::size_t maximum_bytes,
                                          const std::uint64_t thread_id, const std::string_view operation) {
        return static_cast<Impl*>(owner)->ReadCString(address, maximum_bytes, thread_id, operation);
    }

    static std::vector<std::string> ServiceReadShaderSources(void* owner, const std::array<std::uint32_t, 4>& arguments,
                                                             const std::uint64_t thread_id) {
        return static_cast<Impl*>(owner)->ReadShaderSources(arguments, thread_id);
    }

    template <typename Module, auto Method, std::size_t ParameterCount, bool Gpu, bool LooperPoll = false,
              auto FastGate = nullptr>
    void BindExport(const BoundaryModuleDescriptor& module_descriptor, const std::string_view name, Module& module) {
        const auto found = std::find_if(module_descriptor.exports.begin(), module_descriptor.exports.end(),
                                        [&](const auto& export_) { return export_.name == name; });
        if (found == module_descriptor.exports.end() || found->parameter_count != ParameterCount) {
            throw std::logic_error("concrete boundary export metadata mismatch");
        }
        const auto slot = BoundaryThunkArena::SlotForAddress(found->address.Value() & ~UINT32_C(1));
        if (slot >= fast_router_.Entries().size() || fast_router_.Entry(slot).invoke != nullptr) {
            throw std::logic_error("boundary hot slot is invalid or already bound");
        }
        fast_router_.Entry(slot) = {&InvokeBoundaryFast<Module, Method, ParameterCount, Gpu, LooperPoll, FastGate>,
                                    &module, &InvokeBoundarySlow<Module, Method>, Gpu};
    }

    struct ProcForwarder final {
        Impl* owner{};
        std::string_view name;
        std::uint8_t parameter_count{};
        std::size_t slot{};
    };

    [[nodiscard]] const BoundaryHotEntry* ProcTarget(const ProcForwarder& proc, const std::uint64_t thread_id) const {
        const auto version = api_routing_.CurrentVersion(thread_id);
        if (!version.has_value() || *version < 1U || *version > 3U) {
            return nullptr;
        }
        const auto library = *version == 1U ? std::string_view{"libGLESv1_CM.so"} : std::string_view{"libGLESv2.so"};
        const auto found = std::ranges::find_if(descriptors_, [&](const auto& descriptor) {
            return descriptor.library == library && descriptor.name == proc.name;
        });
        if (found == descriptors_.end()) return nullptr;
        return &fast_router_.Entry(static_cast<std::size_t>(std::distance(descriptors_.begin(), found)));
    }

    static BoundaryResult InvokeProcSlow(void* userdata, const A32CallFrame& call) {
        const auto& proc = *static_cast<ProcForwarder*>(userdata);
        const auto* target = proc.owner->ProcTarget(proc, call.ThreadId());
        if (target == nullptr) return 0U;
        return target->slow(target->self, call);
    }

    static cpu::HostCallResult InvokeProcFast(void* userdata, cpu::A32HostCallContext& context) noexcept {
        if (userdata == nullptr) return cpu::HostCallResult::unhandled;
        const auto& proc = *static_cast<ProcForwarder*>(userdata);
        if (proc.owner->guest_graphics_retired_.load(std::memory_order_acquire)) {
            context.registers[0] = 0U;
            return cpu::HostCallResult::handled;
        }
        try {
            const A32CallFrame call(proc.owner->address_space_, context, proc.parameter_count);
            context.registers[0] = InvokeProcSlow(userdata, call).low;
            proc.owner->RecordGpuCall(proc.slot, call.RegisterArguments(), true, call.GlError());
            return cpu::HostCallResult::handled;
        } catch (...) {
            proc.owner->fault_store_.RecordCurrent(context);
            return cpu::HostCallResult::fault;
        }
    }

    template <typename Module, auto Method, std::size_t ParameterCount, bool Gpu>
    void BindOverride(const std::string_view library, const std::string_view name, Module& module) {
        const auto found = std::find_if(descriptors_.begin(), descriptors_.end(), [&](const auto& export_) {
            return export_.library == library && export_.name == name;
        });
        if (found == descriptors_.end() || found->parameter_count != ParameterCount) {
            throw std::logic_error("guest symbol override metadata mismatch");
        }
        const auto slot = static_cast<std::size_t>(std::distance(descriptors_.begin(), found));
        if (fast_router_.Entry(slot).invoke != nullptr) {
            throw std::logic_error("guest symbol override slot is already bound");
        }
        fast_router_.Entry(slot) = {&InvokeBoundaryFast<Module, Method, ParameterCount, Gpu>, &module,
                                    &InvokeBoundarySlow<Module, Method>, Gpu};
    }

    template <gles::GlesApi ExportApi, std::size_t Es1, std::size_t Es2>
    std::uint32_t InvokeSharedGlesCore(const A32CallFrame& call) {
        constexpr auto es1 = gles::generated::gles1::kFunctions[Es1];
        constexpr auto es2 = gles::generated::gles2::kFunctions[Es2];
        static_assert(es1.name == es2.name && es1.parameter_count == es2.parameter_count);
        const auto version = api_routing_.CurrentVersion(call.ThreadId());
        if constexpr (es1.name == "glGetString") {
            if (version == 0U) return 0U;
        }
        const auto current = version.value_or(0U);
        if (current == 1U || (current == 0U && ExportApi == gles::GlesApi::gles1))
            return gles1_module_.Invoke<gles::GlesApi::gles1, Es1>(call);
        return gles2_module_.Invoke<Es2>(call);
    }

    template <std::size_t Index>
    void BindGles1CoreEntry(const BoundaryModuleDescriptor& descriptor) {
        constexpr auto function = gles::generated::gles1::kFunctions[Index];
        constexpr auto other = FindCoreEntry(function.name, gles::generated::gles2::kFunctions);
        if constexpr (other != gles::generated::gles2::kFunctions.size()) {
            BindExport<Impl, &Impl::InvokeSharedGlesCore<gles::GlesApi::gles1, Index, other>, function.parameter_count,
                       true>(descriptor, function.name, *this);
        } else {
            BindExport<Gles1Module, &Gles1Module::Invoke<gles::GlesApi::gles1, Index>, function.parameter_count, true>(
                descriptor, function.name, gles1_module_);
        }
    }

    template <std::size_t... Index>
    void BindGles1Core(const BoundaryModuleDescriptor& descriptor, std::index_sequence<Index...>) {
        (BindGles1CoreEntry<Index>(descriptor), ...);
    }

    template <std::size_t Index>
    void BindGles1Extension(const BoundaryModuleDescriptor& descriptor) {
        constexpr auto function = gles::generated::gles1_extensions::kFunctions[Index];
        constexpr auto alias =
            Index >= 22U ? GlesCoreAlias(function.name, gles::generated::gles3::kFunctions) : kNoGlesAlias;
        if constexpr (alias != kNoGlesAlias) {
            static_assert(function.abi_word_count == gles::generated::gles3::kFunctions[alias].abi_word_count);
            BindExport<Gles3Module, &Gles3Module::template InvokeAlias<alias, gles::GlesApi::gles1_extensions, Index>,
                       function.abi_word_count, true>(descriptor, function.name, gles3_module_);
        } else {
            BindExport<Gles1Module, &Gles1Module::template Invoke<gles::GlesApi::gles1_extensions, Index>,
                       function.abi_word_count, true>(descriptor, function.name, gles1_module_);
        }
    }

    template <std::size_t... Index>
    void BindGles1Extensions(const BoundaryModuleDescriptor& descriptor, std::index_sequence<Index...>) {
        (BindGles1Extension<Index>(descriptor), ...);
    }

    template <std::size_t Index>
    void BindGles2Entry(const BoundaryModuleDescriptor& descriptor) {
        constexpr auto function = gles::generated::gles2::kFunctions[Index];
        constexpr auto other = FindCoreEntry(function.name, gles::generated::gles1::kFunctions);
        if constexpr (other != gles::generated::gles1::kFunctions.size()) {
            BindExport<Impl, &Impl::InvokeSharedGlesCore<gles::GlesApi::gles2, other, Index>, function.parameter_count,
                       true>(descriptor, function.name, *this);
        } else {
            BindExport<Gles2Module, &Gles2Module::Invoke<Index>, function.parameter_count, true>(
                descriptor, function.name, gles2_module_);
        }
    }

    template <std::size_t... Index>
    void BindGles2(const BoundaryModuleDescriptor& descriptor, std::index_sequence<Index...>) {
        (BindGles2Entry<Index>(descriptor), ...);
    }

    template <std::size_t Index>
    void BindGles2Extension(const BoundaryModuleDescriptor& descriptor) {
        constexpr auto function = gles::generated::gles2_extensions::kFunctions[Index];
        constexpr auto alias =
            Index >= 3U ? GlesCoreAlias(function.name, gles::generated::gles3::kFunctions) : kNoGlesAlias;
        if constexpr (alias != kNoGlesAlias) {
            static_assert(function.abi_word_count == gles::generated::gles3::kFunctions[alias].abi_word_count);
            BindExport<Gles3Module, &Gles3Module::template InvokeAlias<alias, gles::GlesApi::gles2_extensions, Index>,
                       function.abi_word_count, true>(descriptor, function.name, gles3_module_);
        } else {
            BindExport<Gles2Module, &Gles2Module::template InvokeExtension<Index>, function.abi_word_count, true>(
                descriptor, function.name, gles2_module_);
        }
    }

    template <std::size_t... Index>
    void BindGles2Extensions(const BoundaryModuleDescriptor& descriptor, std::index_sequence<Index...>) {
        (BindGles2Extension<Index>(descriptor), ...);
    }

    template <std::size_t... Index>
    void BindGles3(const BoundaryModuleDescriptor& descriptor, std::index_sequence<Index...>) {
        (BindExport<Gles3Module, &Gles3Module::template Invoke<static_cast<gles::GlesThunkId>(Index)>,
                    gles::generated::gles3::kFunctions[Index].abi_word_count, true>(
             descriptor, gles::generated::gles3::kFunctions[Index].name, gles3_module_),
         ...);
    }

    void SealBindings() {
        fast_router_.Resize(descriptors_.size());
        const auto& catalog = AndroidBoundaryCatalog(AndroidApi::api19);
        const auto require = [&](const std::string_view soname) -> const BoundaryModuleDescriptor& {
            const auto* descriptor = catalog.FindModule(soname);
            if (descriptor == nullptr) {
                throw std::logic_error("required concrete boundary module is missing");
            }
            return *descriptor;
        };
        const auto& android = require("libandroid.so");
#define OGPLAY_BIND_ANDROID(name, id, count, method)                                                                   \
    BindExport<AndroidModule, &AndroidModule::method, count, false, id == 7 || id == 34>(android, name,                \
                                                                                         android_module_);
        OGPLAY_ANDROID_BOUNDARY_EXPORTS(OGPLAY_BIND_ANDROID)
#undef OGPLAY_BIND_ANDROID
        const auto& bitmap = require("libjnigraphics.so");
#define OGPLAY_BIND_BITMAP(name, id, count, method)                                                                    \
    BindExport<BitmapModule, &BitmapModule::method, count, false>(bitmap, name, bitmap_module_);
        OGPLAY_BITMAP_BOUNDARY_EXPORTS(OGPLAY_BIND_BITMAP)
#undef OGPLAY_BIND_BITMAP
        const auto& egl = require("libEGL.so");
#define OGPLAY_BIND_EGL(name, id, count, method)                                                                       \
    BindExport<EglModule, &EglModule::method, count, true>(egl, name, egl_module_);
        OGPLAY_EGL_BOUNDARY_EXPORTS(OGPLAY_BIND_EGL)
        OGPLAY_EGL_API19_EXPORTS(OGPLAY_BIND_EGL)
#undef OGPLAY_BIND_EGL
#define OGPLAY_BIND_IMAGE(name, id, count, method)                                                                     \
    BindExport<EglModule, &EglModule::method, count, true>(require("libGLESv1_CM.so"), name, egl_module_);             \
    BindExport<EglModule, &EglModule::method, count, true>(require("libGLESv2.so"), name, egl_module_);
        OGPLAY_GLES_IMAGE_EXPORTS(OGPLAY_BIND_IMAGE)
#undef OGPLAY_BIND_IMAGE

        const auto& gles1 = require("libGLESv1_CM.so");
        BindGles1Core(gles1, std::make_index_sequence<gles::generated::gles1::kFunctions.size()>{});
        BindGles1Extensions(gles1, std::make_index_sequence<gles::generated::gles1_extensions::kFunctions.size()>{});
#define OGPLAY_BIND_GLES1_BOUNDS(name, id, count, method)                                                              \
    BindExport<Gles1Module, &Gles1Module::method, count, true>(gles1, name, gles1_module_);
        OGPLAY_GLES1_BOUNDS_EXPORTS(OGPLAY_BIND_GLES1_BOUNDS)
#undef OGPLAY_BIND_GLES1_BOUNDS
        const auto& gles2 = require("libGLESv2.so");
        BindGles2(gles2, std::make_index_sequence<gles::generated::gles2::kFunctions.size()>{});
        BindGles3(gles2, std::make_index_sequence<gles::generated::gles3::kFunctions.size()>{});
        BindGles2Extensions(gles2, std::make_index_sequence<gles::generated::gles2_extensions::kFunctions.size()>{});
        const auto& log = require("liblog.so");
#define OGPLAY_BIND_LOG(name, id, count, method)                                                                       \
    BindExport<LogModule, &LogModule::method, count, false>(log, name, log_module_);
        OGPLAY_LOG_BOUNDARY_EXPORTS(OGPLAY_BIND_LOG)
#undef OGPLAY_BIND_LOG
        const auto& zlib = require("libz.so");
#define OGPLAY_BIND_ZLIB(name, id, count, op)                                                                          \
    BindExport<ZlibModule, &ZlibModule::Invoke<zlib_boundary::Operation::op>, count, false, false,                     \
               &ZlibModule::CanRunFast<zlib_boundary::Operation::op>>(zlib, name, zlib_module_);
        OGPLAY_ZLIB_EXPORTS(OGPLAY_BIND_ZLIB)
#undef OGPLAY_BIND_ZLIB
        const auto& open_sles = require("libOpenSLES.so");
#define OGPLAY_BIND_OPENSLES(name, id, count, kind, method)                                                            \
    BindExport<OpenSlesModule, &OpenSlesModule::method, count, false>(open_sles, name, open_sles_module_);
        OGPLAY_OPENSLES_BOUNDARY_EXPORTS(OGPLAY_BIND_OPENSLES)
#undef OGPLAY_BIND_OPENSLES

#define OGPLAY_BIND_LIBC_OVERRIDE(library, symbol, id, count, method)                                                  \
    BindOverride<LibcOverrideModule, &LibcOverrideModule::method, count, false>(library, symbol, libc_override_module_);
        OGPLAY_LIBC_GUEST_SYMBOL_OVERRIDE_EXPORTS(OGPLAY_BIND_LIBC_OVERRIDE)
#undef OGPLAY_BIND_LIBC_OVERRIDE
#define OGPLAY_BIND_LIBDL_OVERRIDE(library, symbol, id, count, method)                                                 \
    BindOverride<LibdlOverrideModule, &LibdlOverrideModule::method, count, false>(library, symbol,                     \
                                                                                  libdl_override_module_);
        OGPLAY_LIBDL_GUEST_SYMBOL_OVERRIDE_EXPORTS(OGPLAY_BIND_LIBDL_OVERRIDE)
#undef OGPLAY_BIND_LIBDL_OVERRIDE
        const auto proc_count = static_cast<std::size_t>(std::ranges::count_if(
            descriptors_, [](const auto& descriptor) { return descriptor.library == "$egl.proc"; }));
        proc_forwarders_.reserve(proc_count);
        for (std::size_t slot = 0; slot < descriptors_.size(); ++slot) {
            const auto& descriptor = descriptors_[slot];
            if (descriptor.library != "$egl.proc") continue;
            proc_forwarders_.push_back({this, descriptor.name, descriptor.parameter_count, slot});
            auto& proc = proc_forwarders_.back();
            fast_router_.Entry(slot) = {&InvokeProcFast, &proc, &InvokeProcSlow, true};
        }
        for (std::size_t slot = 0; slot < descriptors_.size(); ++slot)
            fast_router_.Entry(slot).renews_watchdog =
                detail::RenewsAndroidBoundaryWatchdog(descriptors_[slot].library, descriptors_[slot].name);
        const auto hot = fast_router_.Entries();
        if (std::any_of(hot.begin(), hot.end(),
                        [](const auto& entry) { return entry.invoke == nullptr || entry.slow == nullptr; })) {
            throw std::logic_error("boundary seal left an export unbound");
        }
        ResolveManagedGles();
    }

    // Managed callers index the catalog by id, so no call repeats a name lookup.
    void ResolveManagedGles() {
        std::unordered_map<std::string_view, std::size_t> gles1_slots, gles2_slots;
        for (std::size_t slot = 0; slot < descriptors_.size(); ++slot) {
            const auto& descriptor = descriptors_[slot];
            if (descriptor.library == "libGLESv1_CM.so") gles1_slots.try_emplace(descriptor.name, slot);
            if (descriptor.library == "libGLESv2.so") gles2_slots.try_emplace(descriptor.name, slot);
        }
        for (const auto api : {gles::GlesApi::gles1, gles::GlesApi::gles1_extensions, gles::GlesApi::gles2,
                               gles::GlesApi::gles3, gles::GlesApi::gles2_extensions}) {
            const bool gles1 = api == gles::GlesApi::gles1 || api == gles::GlesApi::gles1_extensions;
            const auto& slots = gles1 ? gles1_slots : gles2_slots;
            auto& entries = managed_gles_.at(static_cast<std::size_t>(api));
            entries.reserve(gles::GlesFunctionCount(api));
            for (std::size_t id = 0; id < gles::GlesFunctionCount(api); ++id) {
                const auto function = gles::DescribeGlesFunction(api, static_cast<gles::GlesThunkId>(id));
                const auto found = slots.find(function.name);
                if (found == slots.end())
                    throw std::logic_error("managed GLES catalog entry has no boundary binding: " +
                                           std::string(function.name));
                entries.push_back({found->second, function.abi_word_count});
            }
        }
    }

    void InitializeGuestGlDefaults() {
        constexpr auto kDither = UINT32_C(0x0BD0);
        const auto maximum_dimension = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
        if (layout_.logical_width > maximum_dimension || layout_.logical_height > maximum_dimension) {
            throw std::overflow_error("guest GL logical drawable dimensions exceed GLsizei");
        }

        const auto logical_width = static_cast<std::int32_t>(layout_.logical_width);
        const auto logical_height = static_cast<std::int32_t>(layout_.logical_height);
        const std::array<std::int32_t, 4> logical{0, 0, logical_width, logical_height};

        auto& frame = RequireFrame("initialize GL defaults");
        const auto render_width = detail::ScaleAndroidBoundaryViewportComponent(logical_width, layout_.factor);
        const auto render_height = detail::ScaleAndroidBoundaryViewportComponent(logical_height, layout_.factor);
        frame.Viewport(0, 0, render_width, render_height);
        frame.Scissor(0, 0, render_width, render_height);
        frame.SetCapability(kDither, true);

        auto& shared = gl_context_.Shared();
        shared.SetViewport(logical);
        shared.SetScissor(logical);
        shared.SetCapability(kDither, true);
    }

    void Write32(const std::uint32_t address, const std::uint32_t value, const std::uint64_t thread_id) {
        if (address == 0) return;
        std::array<std::byte, 4> bytes{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            bytes[index] = static_cast<std::byte>(value >> (index * 8U));
        }
        address_space_.Write(memory::GuestAddress{address}, bytes, thread_id);
    }

    void WriteRequired32(const std::uint32_t address, const std::uint32_t value, const std::uint64_t thread_id,
                         const std::string_view operation) {
        if (address == 0) {
            throw std::invalid_argument(std::string(operation) + " requires a guest output pointer");
        }
        Write32(address, value, thread_id);
    }

    std::uint32_t Read32(const std::uint32_t address, const std::uint64_t thread_id,
                         const std::string_view operation) const {
        if (address == 0) {
            throw std::invalid_argument(std::string(operation) + " requires a guest input pointer");
        }
        std::array<std::byte, 4> bytes{};
        address_space_.Read(memory::GuestAddress{address}, bytes, thread_id);
        std::uint32_t value{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[index])) << (index * 8U);
        }
        return value;
    }

    std::string ReadString(const std::uint32_t address, const std::size_t byte_count, const std::uint64_t thread_id,
                           const std::string_view operation) const {
        if (address == 0) {
            throw std::invalid_argument(std::string(operation) + " requires a guest string pointer");
        }
        std::vector<std::byte> bytes(byte_count);
        if (!bytes.empty()) {
            address_space_.Read(memory::GuestAddress{address}, bytes, thread_id);
        }
        std::string result;
        result.reserve(bytes.size());
        for (const auto value : bytes) {
            result.push_back(static_cast<char>(std::to_integer<unsigned char>(value)));
        }
        return result;
    }

    std::string ReadCString(const std::uint32_t address, const std::size_t maximum_bytes, const std::uint64_t thread_id,
                            const std::string_view operation) const {
        if (address == 0) {
            throw std::invalid_argument(std::string(operation) + " requires a guest string pointer");
        }
        std::size_t length{};
        try {
            length = address_space_.CStringLength(memory::GuestAddress{address}, maximum_bytes, thread_id);
        } catch (const std::length_error&) {
            throw std::length_error(std::string(operation) + " guest string exceeds its byte limit");
        }
        std::string result(length, '\0');
        address_space_.Read(memory::GuestAddress{address}, std::as_writable_bytes(std::span(result)), thread_id);
        return result;
    }

    std::vector<std::string> ReadShaderSources(const std::array<std::uint32_t, 4>& args,
                                               const std::uint64_t thread_id) const {
        const auto signed_count = std::bit_cast<std::int32_t>(args[1]);
        if (signed_count < 0 || static_cast<std::size_t>(signed_count) > kMaximumShaderSourceCount) {
            throw std::invalid_argument("glShaderSource count is outside the supported range");
        }
        const auto count = static_cast<std::size_t>(signed_count);
        if (count == 0) return {};
        if (args[2] == 0) {
            throw std::invalid_argument("glShaderSource requires a guest string array");
        }
        std::vector<std::string> result;
        result.reserve(count);
        std::size_t total_bytes{};
        for (std::size_t index = 0; index < count; ++index) {
            const auto source_address =
                Read32(memory::GuestAddress{args[2]}.Add(index * 4U).Value(), thread_id, "glShaderSource");
            const auto length =
                args[3] == 0 ? -1
                             : std::bit_cast<std::int32_t>(Read32(memory::GuestAddress{args[3]}.Add(index * 4U).Value(),
                                                                  thread_id, "glShaderSource"));
            const auto remaining = kMaximumShaderSourceBytes - total_bytes;
            if (length >= 0 && static_cast<std::size_t>(length) > remaining) {
                throw std::length_error("glShaderSource exceeds its total byte limit");
            }
            auto source =
                length < 0 ? ReadCString(source_address, remaining, thread_id, "glShaderSource")
                           : ReadString(source_address, static_cast<std::size_t>(length), thread_id, "glShaderSource");
            if (source.size() > remaining) {
                throw std::length_error("glShaderSource exceeds its total byte limit");
            }
            total_bytes += source.size();
            result.push_back(std::move(source));
        }
        return result;
    }

    gles::AngleFrame& RequireFrame(const std::string_view operation) {
        if (auto* current = egl_module_.CurrentFrameForHostThread(std::this_thread::get_id(), operation);
            current != nullptr) {
            return *current;
        }
        if (!angle_frame_.has_value()) {
            throw std::runtime_error(std::string(operation) + " has no current ANGLE frame");
        }
        const auto caller = std::this_thread::get_id();
        if (!gl_owner_.has_value()) {
            angle_frame_->BindCurrentOnCallingThread();
            gl_owner_ = caller;
            implicit_managed_current_ = true;
        } else if (*gl_owner_ != caller) {
            throw std::runtime_error(std::string(operation) + " violates GL context thread affinity");
        }
        return *angle_frame_;
    }

    void PublishFrame() { frame_service_.PublishAngleFrame(RequireFrame("present")); }

    void ResetGuestGraphics() {
        gles_dispatch_.Reset();
        gles1_state_.Reset();
        gles1_legacy_state_.Reset();
        gles1_draw_state_.Reset();
    }

    void RecordGpuCall(const std::size_t descriptor_index, const std::array<std::uint32_t, 4>& args, const bool gpu,
                       const std::uint32_t error) {
        frame_service_.RecordGpuCall(descriptor_index, args, gpu, error);
    }

    memory::AddressSpace& address_space_;
    gles::AngleBackend backend_;
    gles::SupersampleLayout layout_;
    std::vector<BionicHleSymbol> symbols_;
    std::vector<detail::HleThunkDescriptor> descriptors_;
    BionicHleSymbolProvider provider_;
    BoundaryThunkArena thunk_arena_;
    BoundaryFastRouter fast_router_;

    struct ManagedGlesEntry {
        std::size_t slot{}, abi_word_count{};
    };

    std::array<std::vector<ManagedGlesEntry>, 5> managed_gles_;  // by GlesApi, then catalog id
    FrameService frame_service_;
    GuestGlContext gl_context_;
    GlApiRouting api_routing_;
    AndroidBoundaryGles gles_dispatch_;
    detail::AndroidBoundaryGles1State gles1_state_;
    detail::AndroidBoundaryGles1DrawState gles1_draw_state_;
    BufferMappingService buffer_mappings_{address_space_};
    GuestGlIdentity gl_identity_;
    detail::AndroidBoundaryGles1QueryStrings gles1_query_strings_{address_space_};
    detail::AndroidBoundaryGles1LegacyState gles1_legacy_state_;
    gles::GlesDispatchTable gles1_dispatch_{gles::GlesApi::gles1};
    gles::GlesDispatchTable gles1_extensions_dispatch_{gles::GlesApi::gles1_extensions};
    BoundaryFaultStore fault_store_;
    std::optional<gles::AngleFrame> angle_frame_;
    std::optional<std::thread::id> gl_owner_;
    bool implicit_managed_current_{};
    bool managed_surface_{};
    std::atomic<bool> guest_graphics_retired_{false};
    std::mutex graphics_execution_mutex_;
    BoundaryCallServices call_services_;
    AndroidBoundaryServices android_services_;
    GraphicsBoundaryContext graphics_context_;
    EglBoundaryContext egl_context_;
    AndroidModule android_module_;
    BitmapModule bitmap_module_;
    EglModule egl_module_;
    Gles1Module gles1_module_;
    Gles2Module gles2_module_;
    Gles3Module gles3_module_;
    std::vector<ProcForwarder> proc_forwarders_;
    LogBoundaryContext log_context_;
    LogModule log_module_;
    audio::OpenSlesPcmMixer open_sles_mixer_;
    OpenSlesModule open_sles_module_;
    ZlibModule zlib_module_;
    LibcOverrideModule libc_override_module_;
    LibdlOverrideModule libdl_override_module_;
};

AndroidBoundaryHle::AndroidBoundaryHle(memory::AddressSpace& address_space, const gles::AngleBackend backend,
                                       const std::uint32_t width, const std::uint32_t height,
                                       const std::uint32_t supersample_factor, const AndroidBoundaryOptions options)
    : impl_(std::make_unique<Impl>(address_space, backend, width, height, supersample_factor, options)) {}

AndroidBoundaryHle::~AndroidBoundaryHle() = default;

void AndroidBoundaryHle::MapThunks() {
    impl_->MapThunks();
}

void AndroidBoundaryHle::OpenManagedSurface() {
    impl_->OpenManagedSurface();
}

void AndroidBoundaryHle::BindManagedSurfaceOnCallingThread() {
    impl_->BindManagedSurfaceOnCallingThread();
}

void AndroidBoundaryHle::ReleaseManagedSurfaceFromCallingThread() {
    impl_->ReleaseManagedSurfaceFromCallingThread();
}

bool AndroidBoundaryHle::ManagedSurfaceIsOpen() const noexcept {
    return impl_->ManagedSurfaceIsOpen();
}

std::string AndroidBoundaryHle::ManagedEglString(const std::uint32_t parameter) {
    return impl_->ManagedEglString(parameter);
}

void AndroidBoundaryHle::OnEglThreadExit(std::uint64_t thread_id) noexcept {
    impl_->OnEglThreadExit(thread_id);
}

void AndroidBoundaryHle::LatchManagedEglError(const std::uint64_t thread_id, const std::uint32_t error) {
    impl_->LatchManagedEglError(thread_id, error);
}

gles::ExternalTextureContext AndroidBoundaryHle::UseExternalTexture(const gles::ExternalTextureCall& call) {
    return impl_->UseExternalTexture(call);
}

std::uint32_t AndroidBoundaryHle::InvokeManagedGles(const gles::GlesApi api, const std::string_view name,
                                                    const std::span<const std::uint32_t> arguments,
                                                    const std::uint64_t thread_id) {
    return impl_->InvokeManagedGles(api, name, arguments, thread_id);
}

std::uint32_t AndroidBoundaryHle::InvokeManagedGles(const gles::GlesApi api, const gles::GlesThunkId function,
                                                    const std::span<const std::uint32_t> arguments,
                                                    const std::uint64_t thread_id) {
    return impl_->InvokeManagedGles(api, function, arguments, thread_id);
}

std::uint32_t AndroidBoundaryHle::InvokeManagedEgl(const std::string_view name,
                                                   const std::span<const std::uint32_t> arguments,
                                                   const std::uint64_t thread_id) {
    return impl_->InvokeManagedEgl(name, arguments, thread_id);
}

void AndroidBoundaryHle::RetireGuestGraphics() noexcept {
    impl_->RetireGuestGraphics();
}

void AndroidBoundaryHle::PresentManagedSurface() {
    impl_->PresentManagedSurface();
}

void AndroidBoundaryHle::CloseManagedSurface() {
    impl_->CloseManagedSurface();
}

const BionicHleSymbolProvider& AndroidBoundaryHle::Symbols() const noexcept {
    return impl_->Symbols();
}

cpu::HostCallHook AndroidBoundaryHle::RenewableFastHostCallHook() noexcept {
    return impl_->RenewableFastHostCallHook();
}

cpu::HostCallHook AndroidBoundaryHle::FastHostCallHook() noexcept {
    return impl_->FastHostCallHook();
}

SupervisorCallProgress AndroidBoundaryHle::HandleWithProgress(cpu::Cpu& cpu, const cpu::RunResult& stopped) {
    return impl_->HandleWithProgress(cpu, stopped);
}

bool AndroidBoundaryHle::Handle(cpu::Cpu& cpu, const cpu::RunResult& stopped) {
    return HandleWithProgress(cpu, stopped) != SupervisorCallProgress::not_handled;
}

memory::GuestAddress AndroidBoundaryHle::PrepareThreadLooper(std::uint64_t tid) {
    return impl_->PrepareThreadLooper(tid);
}

void AndroidBoundaryHle::RetireThreadLooper(std::uint64_t tid) {
    impl_->RetireThreadLooper(tid);
}

void AndroidBoundaryHle::ShutdownLoopers() {
    impl_->ShutdownLoopers();
}

void AndroidBoundaryHle::NotifyFileWrite() {
    impl_->NotifyFileWrite();
}

void AndroidBoundaryHle::PushInput(const AndroidBoundaryInput& input) {
    impl_->PushInput(input);
}

void AndroidBoundaryHle::PushQueueInput(memory::GuestAddress queue, const AndroidBoundaryInput& input,
                                        std::function<void(bool)> finish) {
    impl_->PushQueueInput(queue, input, std::move(finish));
}

std::optional<AndroidBoundaryFrame> AndroidBoundaryHle::TakeLatestFrame() {
    return impl_->TakeLatestFrame();
}

void AndroidBoundaryHle::PublishSoftwareFrame(std::vector<std::uint8_t> rgba8) {
    impl_->PublishSoftwareFrame(std::move(rgba8));
}

void AndroidBoundaryHle::PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels) {
    impl_->PublishSharedFrame(std::move(pixels));
}

void AndroidBoundaryHle::PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers) {
    impl_->PublishLayeredFrame(std::move(layers));
}

void AndroidBoundaryHle::PublishBlankFrame(std::uint8_t alpha) {
    impl_->PublishBlankFrame(alpha);
}

void AndroidBoundaryHle::SetFrameReadbackFilter(FrameReadbackFilter covered) {
    impl_->SetFrameReadbackFilter(std::move(covered));
}

void AndroidBoundaryHle::RecycleFrame(AndroidBoundaryFrame&& frame) {
    impl_->RecycleFrame(std::move(frame));
}

std::vector<audio::OpenSlesConsumedBuffer> AndroidBoundaryHle::MixOpenSlesPcm16(const std::span<std::int16_t> output,
                                                                                const std::uint32_t output_rate) {
    return impl_->MixOpenSlesPcm16(output, output_rate);
}

std::vector<audio::OpenSlesConsumedBuffer>
AndroidBoundaryHle::MixOpenSlesIntoAccumulator(const std::span<std::int64_t> accumulator,
                                               const std::uint32_t output_rate) {
    return impl_->MixOpenSlesIntoAccumulator(accumulator, output_rate);
}

bool AndroidBoundaryHle::OpenSlesCallbackCurrent(const std::uint32_t object_key, const std::uint32_t generation) const {
    return impl_->OpenSlesCallbackCurrent(object_key, generation);
}

audio::OpenSlesPcmMixer& AndroidBoundaryHle::PcmPlayback() noexcept {
    return impl_->PcmPlayback();
}

base::GpuStats AndroidBoundaryHle::Stats() const {
    return impl_->Stats();
}

std::vector<base::GpuRenderTarget> AndroidBoundaryHle::RenderTargets() const {
    return impl_->RenderTargets();
}

base::GpuCapabilities AndroidBoundaryHle::Capabilities() const {
    return impl_->Capabilities();
}

std::vector<base::GpuTraceEntry> AndroidBoundaryHle::Trace(const std::string_view filter,
                                                           const std::size_t limit) const {
    return impl_->Trace(filter, limit);
}

std::optional<std::vector<base::GpuTraceEntry>> AndroidBoundaryHle::TryTrace(const std::size_t limit) const {
    return impl_->TryTrace(limit);
}

}  // namespace ogplay::runtime

namespace ogplay::runtime {
std::optional<base::GpuStats> AndroidBoundaryHle::TryStats() const {
    return impl_->TryStats();
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
void AndroidBoundaryHle::RegisterNativeActivity(NativeActivityBoundaryResources resources) {
    impl_->RegisterNativeActivity(std::move(resources));
}

void AndroidBoundaryHle::UnregisterNativeActivity(memory::GuestAddress activity) {
    impl_->UnregisterNativeActivity(activity);
}

memory::GuestAddress AndroidBoundaryHle::SetNativeActivityWindow(memory::GuestAddress activity, bool active,
                                                                 std::optional<AndroidSurfaceWindow> surface) {
    return impl_->SetNativeActivityWindow(activity, active, surface);
}

void AndroidBoundaryHle::SetNativeActivityInput(memory::GuestAddress activity, bool active) {
    impl_->SetNativeActivityInput(activity, active);
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
void AndroidBoundaryHle::SetBitmapHooks(AndroidBitmapHooks hooks) {
    impl_->SetBitmapHooks(hooks);
}

void AndroidBoundaryHle::SetSurfaceHooks(AndroidSurfaceHooks hooks) {
    impl_->SetSurfaceHooks(hooks);
}

void AndroidBoundaryHle::SetMotionEventLookup(AndroidMotionEventLookup lookup) {
    impl_->SetMotionEventLookup(std::move(lookup));
}

memory::GuestAddress AndroidBoundaryHle::AcquireSurfaceWindow(const AndroidSurfaceWindow& surface) {
    return impl_->AcquireSurfaceWindow(surface);
}

void AndroidBoundaryHle::UpdateSurfaceWindow(const AndroidSurfaceWindow& surface) {
    impl_->UpdateSurfaceWindow(surface);
}

void AndroidBoundaryHle::RetireSurfaceWindow(memory::GuestAddress identity) {
    impl_->RetireSurfaceWindow(identity);
}

void AndroidBoundaryHle::SetDeviceLocaleProvider(std::function<DeviceLocale()> provider) {
    impl_->SetDeviceLocaleProvider(std::move(provider));
}

void AndroidBoundaryHle::SetSensorDirectory(std::shared_ptr<const AndroidSensorDirectory> directory,
                                            std::shared_ptr<AndroidSensorSource> source) {
    impl_->SetSensorDirectory(std::move(directory), std::move(source));
}

AndroidSensorQueues& AndroidBoundaryHle::SensorQueues() {
    return impl_->SensorQueues();
}

void AndroidBoundaryHle::RetireObbResources() {
    impl_->RetireObbResources();
}

void AndroidBoundaryHle::SetAssetManagerHooks(AndroidAssetManagerHooks hooks) {
    impl_->SetAssetManagerHooks(hooks);
}

memory::GuestAddress AndroidBoundaryHle::RegisterAssetManager(std::shared_ptr<AndroidAssetManagerSource> source) {
    return impl_->RegisterAssetManager(std::move(source));
}

std::shared_ptr<const AndroidAssetSource> AndroidBoundaryHle::ResolveAsset(memory::GuestAddress token) {
    return impl_->ResolveAsset(token);
}

void AndroidBoundaryHle::UnregisterAssetManager(memory::GuestAddress manager) {
    impl_->UnregisterAssetManager(manager);
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
void AndroidBoundaryHle::PollThreadLooper(std::uint64_t tid, const AndroidLooperPollDelay& poll_delay) {
    impl_->PollThreadLooper(tid, poll_delay);
}

void AndroidBoundaryHle::WakeThreadLooper(std::uint64_t tid) {
    impl_->WakeThreadLooper(tid);
}

void AndroidBoundaryHle::NotifyLooperPollers() {
    impl_->NotifyLooperPollers();
}

}  // namespace ogplay::runtime
