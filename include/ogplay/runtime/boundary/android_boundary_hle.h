#pragma once
#include "ogplay/base/wait_event.h"
#include "ogplay/runtime/common/obb_metadata.h"

#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/boundary/device_locale.h"

#include <chrono>
#include <string>
#include <cstdint>
#include "ogplay/gles/external_texture.h"
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "ogplay/audio/open_sles_pcm_mixer.h"
#include "ogplay/cpu/cpu.h"
#include "ogplay/base/gpu_state.h"
#include "ogplay/base/layered_frame.h"
#include "ogplay/gles/angle_backend.h"
#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/gles/compressed_texture_capabilities.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/boundary/opensles_callback.h"
#include "ogplay/runtime/boundary/opensles_media.h"
#include "ogplay/runtime/boundary/bitmap_boundary.h"
#include "ogplay/runtime/boundary/asset_boundary.h"
#include "ogplay/runtime/boundary/sensor_directory.h"
#include "ogplay/runtime/common/supervisor_call_progress.h"

namespace ogplay::base {
class Logger;
class CapabilityLedger;
}  // namespace ogplay::base

namespace ogplay::video {
struct VideoFrame;
}

namespace ogplay::runtime {
class DirectPresentation;

// Recomputed under the Looper lock on each readiness check. Zero returns
// to Java, max waits for an event, a finite delay schedules a recheck.
using AndroidLooperPollDelay = std::function<std::chrono::nanoseconds()>;

enum class AndroidBoundaryInputType : std::uint8_t {
    key,
    pointer_motion,
    pointer_button,
};

inline constexpr std::int32_t kAndroidKeyPreDispatchFlag = 0x20000000;

// Android API19 axis values, in guest surface coordinates. Missing axes read
// as zero, as in AOSP PointerCoords; device capabilities are reported separately.
struct AndroidInputPointer final {
    std::int32_t id{};
    std::int32_t tool_type{1};
    std::array<float, 64> axes{};
};

struct AndroidInputSample final {
    std::int64_t event_time_ns{};
    std::vector<AndroidInputPointer> pointers;
};

struct AndroidBoundaryInput final {
    AndroidBoundaryInputType type{};
    std::int32_t code{};
    float x{};
    float y{};
    bool pressed{};
    std::int32_t device_id{};
    std::int32_t scan_code{};
    std::int32_t unicode_char{};
    std::int32_t meta_state{};
    std::int32_t repeat_count{};
    std::int64_t event_time_ms{};
    // Legacy single-pointer producers are normalized at ingress. A non-negative
    // action denotes a complete immutable snapshot shared by Java and NDK.
    std::int32_t action{-1};
    std::int32_t source{};
    std::int32_t flags{}, button_state{}, edge_flags{};
    std::int64_t event_time_ns{}, down_time_ns{};
    float x_offset{}, y_offset{}, x_precision{1}, y_precision{1};
    std::vector<AndroidInputPointer> pointers;
    std::vector<AndroidInputSample> history;
};

[[nodiscard]] AndroidBoundaryInput NormalizeAndroidInput(AndroidBoundaryInput input);

struct AndroidBoundaryFrame final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t sequence{};
    std::vector<std::uint8_t> rgba8;
    std::shared_ptr<const std::vector<std::uint8_t>> shared_rgba8{};
    bool consumer_only{};
    // Instead of pixels: Pixels() blends them on the CPU once, which presentation avoids.
    std::shared_ptr<const base::LayeredFrame> layers{};

    [[nodiscard]] std::span<const std::uint8_t> Pixels() const {
        if (layers) return layers->Flatten();
        return shared_rgba8 ? std::span<const std::uint8_t>(*shared_rgba8) : std::span<const std::uint8_t>(rgba8);
    }
};

struct BionicDynamicLinkHooks final {
    struct ArmExidx final {
        std::uint32_t address{};
        std::uint32_t entry_count{};
    };

    void* owner{};
    std::uint32_t (*open)(void*, std::string_view, std::uint32_t, std::uint64_t){};
    std::uint32_t (*symbol)(void*, std::uint32_t, std::string_view, std::uint64_t){};
    std::int32_t (*close)(void*, std::uint32_t, std::uint64_t){};
    ArmExidx (*find_exidx)(void*, std::uint32_t, std::uint64_t){};
    std::uint32_t (*address)(void*, memory::GuestAddress, memory::GuestAddress, std::uint64_t){};
};

enum class NativeActivityCommandType { finish, set_window_format, set_window_flags, show_ime, hide_ime };

struct NativeActivityCommand final {
    NativeActivityCommandType type;
    std::uint32_t first{}, second{};
};

// Activity/queue allocations remain owned until UnregisterNativeActivity.
// The asset manager is a separate process identity, shared with Java/JNI;
// windows have independent generations. No host address crosses the guest ABI.
struct NativeActivityBoundaryResources final {
    memory::GuestAddress activity;
    memory::GuestAddress assets;
    memory::GuestAddress queue;
    std::uint32_t width{}, height{};
    // May run on any guest thread. Enqueues and wakes only, with no VM access.
    std::function<bool(NativeActivityCommand)> post_command{};
};

struct SurfaceJavaReference final {
    std::uint32_t token{};
};

struct AndroidSurfaceWindow final {
    memory::GuestAddress identity{};
    std::uint32_t width{}, height{};
    std::uint64_t generation{};
};

struct AndroidSurfaceHooks final {
    void* owner{};
    memory::GuestAddress (*from_java)(void*, std::uint64_t, memory::GuestAddress, SurfaceJavaReference){};
    // May retain the pixels as an immutable frame or move the RGBA8 storage out
    // synchronously for the window base. Never acquires the VM lock.
    void (*publish)(void*, memory::GuestAddress, std::shared_ptr<video::VideoFrame>){};
    // Successful window swap only. Carries holder identity; must not acquire the VM lock.
    void (*buffer_queued)(void*, memory::GuestAddress){};
    // Successful guest-code window swap on the calling host thread. May block until the next
    // display frame, so it runs with no boundary lock held. False leaves pacing to the frame cap.
    bool (*pace_swap)(void*, std::uint32_t surface){};
    std::uint64_t (*certify_presentation)(void*, memory::GuestAddress, std::uint32_t, std::uint32_t){};
};

struct AndroidLooperHooks final {
    // nullopt: descriptor type is unsupported; bits use ALOOPER_EVENT_*.
    std::function<std::optional<std::uint32_t>(std::int32_t)> poll_events;
    std::function<bool(std::uint64_t)> thread_running;
    // nullopt: descriptor exhaustion, with neither pipe end retained. Other failures throw.
    std::function<std::optional<std::array<std::int32_t, 2>>()> create_pipe{};
    std::function<void(std::int32_t)> close_fd{};
    std::function<std::int32_t(std::uint64_t, memory::GuestAddress, std::int32_t, std::uint32_t, memory::GuestAddress)>
        invoke_callback{};
    std::function<void(std::int32_t, bool)> signal_pipe{};
    // Shared with descriptor and thread lifecycle sources when available.
    std::shared_ptr<base::WaitEvent> readiness{};
    std::function<bool(std::uint64_t)> signal_deliverable{};
    std::function<std::uint64_t(std::uint64_t)> execution_deadline{};
};

// Immutable snapshot of the Java MotionEvent that owns this mNativePtr, or null.
// Callable from any guest thread without the VM lock.
using AndroidMotionEventLookup =
    std::function<std::shared_ptr<const AndroidBoundaryInput>(memory::GuestAddress native_ptr)>;

struct AndroidObbHooks final {
    std::function<std::optional<ObbMetadata>(std::string_view)> scan;
    std::function<bool(std::string_view)> is_mounted;
    std::function<std::optional<std::string>(std::string_view)> mounted_path;
};

// Process services for the API19 zlib boundary. Failures carry guest errno;
// callbacks are synchronous on the calling guest thread, never a host process.
struct ZlibBoundaryHooks final {
    std::function<std::int32_t(std::string_view, std::uint32_t, std::uint32_t)> open;
    std::function<std::size_t(std::int32_t, std::span<std::byte>)> read;
    std::function<std::size_t(std::int32_t, std::span<const std::byte>)> write;
    std::function<std::int64_t(std::int32_t, std::int64_t, int)> seek;
    std::function<void(std::int32_t)> close;
    std::function<std::string(std::uint64_t, std::int32_t)> io_error;
    std::function<std::uint32_t(std::uint64_t, memory::GuestAddress, std::span<const std::uint32_t>)> invoke;
    std::function<std::uint32_t(std::uint64_t, std::string_view, std::span<const std::uint32_t>)> invoke_libc;
};

struct AndroidBoundaryOptions final {
    bool allow_gles1_single_stage_texcoord_fallback{true};
    base::Logger* logger{};
    void* guest_file_owner{};
    bool (*read_guest_file)(void*, std::string_view, std::vector<std::byte>&){};
    BionicDynamicLinkHooks dynamic_link{};
    OpenSlesCallbackSink open_sles_callbacks{};
    AndroidLooperHooks loopers{};
    base::CapabilityLedger* ledger{};
    bool async_present_readback{};
    gles::EglDisplayMode display_mode{gles::EglDisplayMode::headless};
    std::shared_ptr<DirectPresentation> direct_presentation{};
    gles::CompressedTexturePolicy compressed_texture_policy{};
    // Host frame-rate cap: guest-code eglSwapBuffers on a window surface returns no sooner than
    // one period after that surface's previous release. 0 leaves swaps unpaced.
    std::uint64_t frame_period_ns{};
    AndroidObbHooks obb{};
    ZlibBoundaryHooks zlib{};
    OpenSlesMediaHooks open_sles_media{};
    OpenSlesPcmDevice open_sles_pcm_device{};
    // GL_VENDOR / GL_RENDERER from the device preset; empty keeps ANGLE's strings.
    std::string gl_vendor;
    std::string gl_renderer;
    // The guest's CLOCK_MONOTONIC. EGL_NV_system_time reads it when the GPU identity is NVIDIA Tegra.
    std::function<std::uint64_t()> monotonic_nanos{};
};

struct FrameReadbackFilter final {
    void* owner{};
    bool (*covered)(void*){};
};

class AndroidBoundaryHle final : public base::GpuStateProvider {
public:
    AndroidBoundaryHle(memory::AddressSpace& address_space, gles::AngleBackend backend, std::uint32_t width,
                       std::uint32_t height, std::uint32_t supersample_factor = 1, AndroidBoundaryOptions options = {});
    ~AndroidBoundaryHle();
    AndroidBoundaryHle(const AndroidBoundaryHle&) = delete;
    AndroidBoundaryHle& operator=(const AndroidBoundaryHle&) = delete;

    void MapThunks();
    void SetBitmapHooks(AndroidBitmapHooks hooks);
    void SetSurfaceHooks(AndroidSurfaceHooks hooks);
    void SetMotionEventLookup(AndroidMotionEventLookup lookup);
    void RetireSurfaceWindow(memory::GuestAddress identity);
    memory::GuestAddress AcquireSurfaceWindow(const AndroidSurfaceWindow& surface);
    void UpdateSurfaceWindow(const AndroidSurfaceWindow& surface);
    void SetSensorDirectory(std::shared_ptr<const AndroidSensorDirectory> directory,
                            std::shared_ptr<AndroidSensorSource> source);
    AndroidSensorQueues& SensorQueues();
    void SetDeviceLocaleProvider(std::function<DeviceLocale()> provider);
    // Install before guest calls; clear only after workers stop, retiring assets.
    void SetAssetManagerHooks(AndroidAssetManagerHooks hooks);
    // Call once guest code has stopped, including library finalizers.
    void RetireObbResources();
    [[nodiscard]] memory::GuestAddress RegisterAssetManager(std::shared_ptr<AndroidAssetManagerSource> source);
    void UnregisterAssetManager(memory::GuestAddress manager);
    [[nodiscard]] std::shared_ptr<const AndroidAssetSource> ResolveAsset(memory::GuestAddress token);
    void OpenManagedSurface();
    void BindManagedSurfaceOnCallingThread();
    void ReleaseManagedSurfaceFromCallingThread();
    [[nodiscard]] bool ManagedSurfaceIsOpen() const noexcept;
    [[nodiscard]] std::string ManagedEglString(std::uint32_t parameter);
    void OnEglThreadExit(std::uint64_t thread_id) noexcept;
    void LatchManagedEglError(std::uint64_t thread_id, std::uint32_t error);
    [[nodiscard]] std::uint32_t InvokeManagedGles(gles::GlesApi api, std::string_view name,
                                                  std::span<const std::uint32_t> arguments,
                                                  std::uint64_t thread_id = 0);
    // For callers that resolved the catalog entry once, such as Java bindings.
    [[nodiscard]] std::uint32_t InvokeManagedGles(gles::GlesApi api, gles::GlesThunkId function,
                                                  std::span<const std::uint32_t> arguments,
                                                  std::uint64_t thread_id = 0);
    [[nodiscard]] std::uint32_t InvokeManagedEgl(std::string_view name, std::span<const std::uint32_t> arguments,
                                                 std::uint64_t thread_id = 0);
    // Permanently closes guest-facing graphics entry points for process
    // teardown. Calls already past the boundary may finish, but no later
    // GLES work is allowed to enter ANGLE.
    void RetireGuestGraphics() noexcept;
    gles::ExternalTextureContext UseExternalTexture(const gles::ExternalTextureCall& call);
    void PresentManagedSurface();
    void CloseManagedSurface();
    [[nodiscard]] const BionicHleSymbolProvider& Symbols() const noexcept;
    [[nodiscard]] cpu::HostCallHook FastHostCallHook() noexcept;
    // For renewable native frames: watchdog-renewing exports stay on the
    // slow boundary so HandleWithProgress classifies them.
    [[nodiscard]] cpu::HostCallHook RenewableFastHostCallHook() noexcept;
    [[nodiscard]] SupervisorCallProgress HandleWithProgress(cpu::Cpu& cpu, const cpu::RunResult& stopped);
    // Compatibility wrapper for boundary-only consumers.
    [[nodiscard]] bool Handle(cpu::Cpu& cpu, const cpu::RunResult& stopped);
    void NotifyFileWrite();
    memory::GuestAddress PrepareThreadLooper(std::uint64_t thread_id);
    void PollThreadLooper(std::uint64_t thread_id, const AndroidLooperPollDelay& poll_delay);
    void WakeThreadLooper(std::uint64_t thread_id);
    void NotifyLooperPollers();
    void RetireThreadLooper(std::uint64_t thread_id);
    void ShutdownLoopers();
    void PushInput(const AndroidBoundaryInput& input);
    void PushQueueInput(memory::GuestAddress queue, const AndroidBoundaryInput& input,
                        std::function<void(bool)> finish);
    void RegisterNativeActivity(NativeActivityBoundaryResources resources);
    void UnregisterNativeActivity(memory::GuestAddress activity);
    memory::GuestAddress SetNativeActivityWindow(memory::GuestAddress activity, bool active,
                                                 std::optional<AndroidSurfaceWindow> surface = std::nullopt);
    void SetNativeActivityInput(memory::GuestAddress activity, bool active);
    [[nodiscard]] std::optional<AndroidBoundaryFrame> TakeLatestFrame();
    // Publishes a host-composed RGBA frame (logical surface size) into the
    // same frame store and sequence as GL presents.
    void PublishSoftwareFrame(std::vector<std::uint8_t> rgba8);
    void PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels);
    void PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers);
    void PublishBlankFrame(std::uint8_t alpha);
    void RecycleFrame(AndroidBoundaryFrame&& frame);
    // Explicit upper-layer coverage certificate; true suppresses only host
    // present readback. Guest GL/readPixels execution is unaffected.
    void SetFrameReadbackFilter(FrameReadbackFilter covered);
    [[nodiscard]] std::vector<audio::OpenSlesConsumedBuffer> MixOpenSlesPcm16(std::span<std::int16_t> output,
                                                                              std::uint32_t output_rate);
    [[nodiscard]] std::vector<audio::OpenSlesConsumedBuffer>
    MixOpenSlesIntoAccumulator(std::span<std::int64_t> accumulator, std::uint32_t output_rate);
    [[nodiscard]] bool OpenSlesCallbackCurrent(std::uint32_t object_key, std::uint32_t generation) const;
    [[nodiscard]] audio::OpenSlesPcmMixer& PcmPlayback() noexcept;
    [[nodiscard]] std::optional<base::GpuStats> TryStats() const;
    [[nodiscard]] base::GpuStats Stats() const override;
    [[nodiscard]] std::vector<base::GpuRenderTarget> RenderTargets() const override;
    [[nodiscard]] base::GpuCapabilities Capabilities() const override;
    [[nodiscard]] std::vector<base::GpuTraceEntry> Trace(std::string_view filter, std::size_t limit) const override;
    [[nodiscard]] std::optional<std::vector<base::GpuTraceEntry>> TryTrace(std::size_t limit) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime
