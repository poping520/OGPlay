#pragma once
#include "ogplay/runtime/boundary/google_account.h"
#include "ogplay/runtime/boundary/device_locale.h"

#include "ogplay/base/capability_ledger.h"
#include "ogplay/runtime/common/guest_call_limits.h"
#include "ogplay/runtime/common/api19_identity.h"

#include "ogplay/runtime/common/guest_cpu_config.h"
#include "ogplay/runtime/common/guest_memory_facts.h"
#include "ogplay/runtime/common/guest_mmap_layout.h"

#include <atomic>
#include "ogplay/cpu/cpu.h"
#include <cstdint>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ogplay/audio/encoded_music.h"
#include "ogplay/audio/java_sound_pool_mixer.h"
#include "ogplay/loader/module_loader.h"
#include "ogplay/runtime/execution/guest_thread_runner.h"
#include "ogplay/runtime/framework/framework_asset.h"
#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "ogplay/runtime/integration/guest_process_environment.h"
#include "ogplay/runtime/jni/jni_class_registry.h"
#include "ogplay/runtime/jni/jni_environment.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::hal {
class HostNetwork;
}

namespace ogplay::runtime {
namespace obb {
class ObbMountManager;
}

enum class GuestFinalizationPolicy : std::uint8_t {
    permitted,
    forbidden,
};

namespace debug {
class DiagnosticState;
}

namespace dexvm {
class GuestMemoryRuntime;
struct GuestMemoryAccess;
}  // namespace dexvm

struct JniDirectBufferHooks;
class JniInvocationEngine;
class JniNativeRegistry;
class JniStringBackend;
class JavaPayloadProvider;
class JniFieldStore;
class JniGuestObjectRegistry;
class FrameworkScreenPolicyState;
class VirtualProcessKernel;
struct FrameworkLocaleConfig;

struct AndroidGuestPlatformConfig final {
    std::string installation_id{"ogplay-installation"};
    // API 19 Settings.Secure.ANDROID_ID: sandbox-stable 64-bit lowercase hex.
    std::string android_id{"0000000000000000"};
    std::string version_name{"unknown"};
    std::string operator_name{"offline"};
    std::string line_number;
    std::string host_name{"generic"};
    std::string user_agent{"OGPlay"};
    std::string mac_address{"00:00:00:00:00:00"};
    // Developer diagnostic switch. Production defaults to the bounded,
    // offline WebView policy so unsupported web requests fail through the
    // Android callback surface instead of terminating the guest.
    bool strict_webview_errors{};
    // Installed Play Store and GMS for a signed-in user who cancels every purchase and sign-in.
    // Off removes the Google Play environment.
    bool google_play{true};
    std::string google_account{ogplay::runtime::kDefaultGoogleAccount};
    // LVL response code: 0 LICENSED, 1 NOT_LICENSED or 0x101 ERROR_CONTACTING_SERVER.
    std::int32_t play_license_response{1};
    bool play_license_compat{};
    // In-app billing available (default) or BILLING_UNAVAILABLE.
    bool play_billing_available{true};
    // disabled/loopback keep the device offline; online uses the host egress (runtime/net).
    net::NetworkMode network_mode{net::NetworkMode::disabled};
    // OGPlayJSSE engine: host TLS with host roots, or guest libssl with the bundled CA set.
    // Guest wall-clock origin: CLOCK_REALTIME = origin + session uptime.
    std::int64_t wall_epoch_millis{kAndroidWallEpochMillis};
    // Test seam: the online egress instead of the operating system's (not owned).
    hal::HostNetwork* host_network{};
};

class AndroidGuestPlatformState final {
public:
    void SetUniqueCode(std::int32_t value);
    void RequestBackground();
    void SetFullyLoaded();
    void SetKeyboard(bool visible, std::span<const JniChar> text);
    void RequestManagedSwap();
    void RecordOfflineTracking();
    void IncreaseLaunchCount();
    [[nodiscard]] std::optional<std::int32_t> UniqueCode() const;
    [[nodiscard]] bool BackgroundRequested() const;
    [[nodiscard]] bool FullyLoaded() const;
    [[nodiscard]] bool KeyboardVisible() const;
    [[nodiscard]] std::vector<JniChar> KeyboardText() const;
    [[nodiscard]] std::uint64_t ManagedSwapRequests() const;
    [[nodiscard]] std::uint64_t OfflineTrackingCount() const;
    [[nodiscard]] std::int32_t LaunchCount() const;

private:
    mutable std::mutex mutex_;
    std::optional<std::int32_t> unique_code_;
    std::vector<JniChar> keyboard_text_;
    std::uint64_t managed_swap_requests_{};
    std::uint64_t offline_tracking_count_{};
    std::int32_t launch_count_{};
    bool background_requested_{};
    bool fully_loaded_{};
    bool keyboard_visible_{};
};

struct AndroidGuestMovieRequest final {
    std::uint64_t sequence{};
    std::uint64_t thread_id{};
    std::vector<JniChar> name;
};

class AndroidGuestMovieState final {
public:
    void Request(std::uint64_t thread_id, std::span<const JniChar> name);
    [[nodiscard]] std::optional<AndroidGuestMovieRequest> Latest() const;
    [[nodiscard]] std::uint64_t RequestCount() const;

private:
    mutable std::mutex mutex_;
    std::optional<AndroidGuestMovieRequest> latest_;
    std::uint64_t request_count_{};
};

class AndroidGuestLegacyMediaState final {
public:
    void Record(std::string_view method);
    void SetMasterVolume(float volume);
    void SetMusicVolume(std::int32_t resource, float volume);
    [[nodiscard]] float MasterVolume() const;
    [[nodiscard]] float MusicVolume(std::int32_t resource) const;
    [[nodiscard]] std::uint64_t CallbackCount(std::string_view method) const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::uint64_t, std::less<>> callback_counts_;
    std::map<std::int32_t, float> music_volumes_;
    float master_volume_{1.0F};
};

class AndroidGuestProcessState final {
public:
    void RequestExit() noexcept;
    [[nodiscard]] bool ExitRequested() const noexcept;
    [[nodiscard]] std::uint64_t ExitRequestCount() const noexcept;

private:
    std::atomic<bool> exit_requested_{};
    std::atomic<std::uint64_t> exit_request_count_{};
};

void BindAndroidGuestJavaAudioHandlers(JniInvocationEngine& invocations, audio::JavaSoundPoolState& sound_pool,
                                       audio::JavaSoundPoolMixer* mixer = nullptr);

void BindAndroidGuestJavaMediaHandlers(JniInvocationEngine& invocations, JniEnvironment& environment,
                                       JniStringBackend& strings, JniPrimitiveArrayStore& arrays,
                                       AndroidGuestMovieState& movie_state, AndroidGuestLegacyMediaState& media_state,
                                       const audio::JavaSoundPoolMixer::EncodedResourceLoader& resource_loader);

void BindAndroidGuestJavaMovieHandlers(JniInvocationEngine& invocations, JniEnvironment& environment,
                                       JniStringBackend& strings, AndroidGuestMovieState& movie_state);

void BindAndroidGuestJavaDisplayHandlers(JniInvocationEngine& invocations, FrameworkScreenPolicyState& screen_policy);

void BindAndroidGuestJavaProcessHandlers(JniInvocationEngine& invocations, AndroidGuestProcessState& process_state);

void BindAndroidGuestJavaLocaleHandlers(JniInvocationEngine& invocations, const FrameworkLocaleConfig& locale);

void BindAndroidGuestJavaPlatformHandlers(JniInvocationEngine& invocations, JniEnvironment& environment,
                                          JniStringBackend& strings, JniPrimitiveArrayStore& arrays,
                                          AndroidGuestPlatformState& state, const AndroidGuestPlatformConfig& config);

void InstallAndroidGuestFrameworkPlatform(JniClassRegistry& classes);

struct AndroidGuestCallSessionRequest final {
    std::uint32_t api{19};
    std::string root_module;
    std::span<const loader::Elf32ModuleInput> modules;
    gles::AngleBackend backend;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t maximum_ticks_per_call{kDefaultMaximumTicksPerCall};
    std::uint32_t supersample_factor{1};
    VirtualFileSystem* filesystem{};
    std::function<void(std::string_view)> progress;
    std::optional<FrameworkDirectAssetImplementations> direct_assets{};
    AndroidBoundaryOptions boundary_options{};
    audio::JavaSoundPoolMixer::EncodedResourceLoader sound_resource_loader{};
    A32GuestCallSliceObserver guest_call_slice_observer{};
    AndroidGuestPlatformConfig platform{};
    GuestProcFacts proc_facts{};
    std::shared_ptr<debug::DiagnosticState> diagnostics;
    // Unset means observe every host thread; set limits the external observer
    // to this host thread without suppressing internal safety observers.
    std::optional<std::thread::id> guest_call_slice_observer_thread;
};

// Creates the Android-native process substrate before any APK application
// module is admitted. system_modules must contain libc.so and its already
// selected API-level dependency closure; APK application ELFs are deliberately
// outside this request and are added by the later app-loading layer.
struct AndroidGuestProcessRequest final {
    std::uint32_t api{19};
    std::span<const loader::Elf32ModuleInput> system_modules;
    gles::AngleBackend backend;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t maximum_ticks_per_call{kDefaultMaximumTicksPerCall};
    std::uint32_t supersample_factor{1};
    VirtualFileSystem* filesystem{};
    std::function<void(std::string_view)> progress;
    std::optional<FrameworkDirectAssetImplementations> direct_assets{};
    AndroidBoundaryOptions boundary_options{};
    audio::JavaSoundPoolMixer::EncodedResourceLoader sound_resource_loader{};
    A32GuestCallSliceObserver guest_call_slice_observer{};
    AndroidGuestPlatformConfig platform{};
    GuestProcFacts proc_facts{};
    std::shared_ptr<debug::DiagnosticState> diagnostics;
    std::shared_ptr<const GuestProcessEnvironment> initial_environment;
    std::optional<std::thread::id> guest_call_slice_observer_thread;
    std::function<std::uint64_t()> monotonic_nanos{};
    // Called on the waiting host thread after a native nanosleep (time slept) or a futex
    // wait that reached its timeout (the timeout).
    std::function<void(std::chrono::nanoseconds)> native_sleep_observer{};
    // Placement of non-fixed mappings, including worker stacks; fixed for the process lifetime.
    GuestMmapLayout mmap_layout{GuestMmapLayout::top_down};
};

class AndroidGuestProcessError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct AndroidGuestApplicationModuleSource final {
    std::string name;
    std::span<const std::byte> image;
    std::string guest_path{};
};

struct AndroidGuestApplicationLoad final {
    std::size_t root_module_index{};
    std::vector<std::string> initialized_modules;
    memory::GuestAddress load_bias{};
    std::optional<memory::GuestRange> mapped_range;
};

struct GuestNativeHeapStats final {
    std::uint64_t peak_footprint;
    std::uint64_t allocated;
    std::uint64_t free;
};

// One stable slot per linked method, owned by its VM bridge. Only the
// process may access the mutable resolution, under its dynamic linker lock.
class NativeMethodBinding final {
public:
    NativeMethodBinding(std::string_view owner, std::string_view method, std::string_view signature)
        : class_name(owner), name(method), descriptor(signature) {}

    const std::string class_name;
    const std::string name;
    const std::string descriptor;

private:
    friend class AndroidGuestProcess;
    std::optional<JniObjectIdentity> identity_;
    std::uint64_t generation_{};
    std::size_t modules_{};
    memory::GuestAddress target_{};
    bool registered_{};
};

class AndroidGuestProcess final : public base::GpuStateProvider {
public:
    static constexpr std::uint64_t kRootThreadId = kGuestMainThreadId;

    [[nodiscard]] static std::unique_ptr<AndroidGuestProcess> Start(const AndroidGuestProcessRequest& request);
    ~AndroidGuestProcess();
    AndroidGuestProcess(const AndroidGuestProcess&) = delete;
    AndroidGuestProcess& operator=(const AndroidGuestProcess&) = delete;

    [[nodiscard]] A32GuestCallResult Invoke(const A32GuestCallFrame& frame);
    // Observe the first native worker failure without entering guest code.
    void RethrowAsyncFailure();
    [[nodiscard]] std::vector<base::CapabilityWarningHit> CapabilityWarnings() const;
    [[nodiscard]] std::vector<base::UnimplementedHit> Unimplemented() const;
    [[nodiscard]] std::optional<std::vector<base::UnimplementedHit>> TryUnimplemented(std::size_t limit = 128) const;
    [[nodiscard]] std::optional<A32GuestCallResult>
    TryInvokeNative(NativeMethodBinding& method, std::optional<JniObjectIdentity> identity, A32GuestCallFrame frame);
    void PrepareDexVmThread(std::uint64_t thread_id, std::uint32_t allocation_slot);
    void ReleaseDexVmThread(std::uint64_t thread_id) noexcept;
    memory::GuestAddress PrepareThreadLooper(std::uint64_t thread_id);
    void PollThreadLooper(std::uint64_t thread_id, const AndroidLooperPollDelay& poll_delay);
    void WakeThreadLooper(std::uint64_t thread_id);
    void NotifyLooperPollers();
    [[nodiscard]] dexvm::GuestMemoryAccess GuestMemoryAccess() const;
    [[nodiscard]] const GuestMemoryMappings& MemoryMappings() const noexcept;
    // Best effort API19 ZipFileRO central-directory mapping; failures are recorded.
    void MapApplicationArchiveDirectory(std::string_view path);
    void ProtectGuestReadOnly(memory::GuestAddress address, std::uint32_t size);
    void SetBitmapHooks(AndroidBitmapHooks hooks);
    void SetAssetManagerHooks(AndroidAssetManagerHooks hooks);
    void SetObbMountManager(std::shared_ptr<obb::ObbMountManager> manager);
    void SetSurfaceHooks(AndroidSurfaceHooks hooks);
    void SetMotionEventLookup(AndroidMotionEventLookup lookup);
    void RetireSurfaceWindow(memory::GuestAddress identity);
    memory::GuestAddress AcquireSurfaceWindow(const AndroidSurfaceWindow& surface);
    void UpdateSurfaceWindow(const AndroidSurfaceWindow& surface);
    void SetSensorDirectory(std::shared_ptr<const AndroidSensorDirectory> directory,
                            std::shared_ptr<AndroidSensorSource> source);
    AndroidSensorQueues& SensorQueues();
    void SetDeviceLocaleProvider(std::function<DeviceLocale()> provider);
    [[nodiscard]] memory::GuestAddress RegisterAssetManager(std::shared_ptr<AndroidAssetManagerSource> source);
    void UnregisterAssetManager(memory::GuestAddress manager);
    [[nodiscard]] std::shared_ptr<const AndroidAssetSource> ResolveAsset(memory::GuestAddress token);
    [[nodiscard]] memory::GuestAddress FindModuleExport(std::size_t module_index, std::string_view name) const;
    // Runs guest mallinfo on the given thread; empty when libc does not export it.
    [[nodiscard]] std::optional<GuestNativeHeapStats> QueryNativeHeap(std::uint64_t thread_id,
                                                                      std::uint64_t context_token);
    // Query an already-loaded library by identity; does not load missing libraries.
    [[nodiscard]] std::optional<memory::GuestAddress> FindLibraryExport(std::string_view library,
                                                                        std::string_view symbol) const;
    [[nodiscard]] memory::GuestAddress GuestEnvironment() const noexcept;
    [[nodiscard]] memory::GuestAddress GuestJavaVm() const noexcept;
    [[nodiscard]] JniEnvironment& Environment() noexcept;
    [[nodiscard]] JniClassRegistry& Classes() noexcept;
    [[nodiscard]] JniInvocationEngine& Invocations() noexcept;
    [[nodiscard]] JniFieldStore& Fields() noexcept;
    [[nodiscard]] JniNativeRegistry& Natives() noexcept;
    [[nodiscard]] JniGuestObjectRegistry& Objects() noexcept;
    [[nodiscard]] JniStringBackend& Strings() noexcept;
    void SetStringBackend(JniStringBackend* backend) noexcept;
    [[nodiscard]] JniPrimitiveArrayStore& Arrays() noexcept;
    [[nodiscard]] dexvm::GuestMemoryRuntime& GuestMemory() noexcept;
    [[nodiscard]] JniDirectBufferHooks& DirectBuffers() noexcept;
    [[nodiscard]] audio::JavaSoundPoolState& SoundPoolState() noexcept;
    [[nodiscard]] audio::JavaSoundPoolMixer& SoundPoolMixer() noexcept;
    [[nodiscard]] audio::EncodedMusicMixer& EncodedMusic() noexcept;
    [[nodiscard]] std::uint64_t OpenSlesCallbackDropCount() const noexcept;
    [[nodiscard]] audio::OpenSlesPcmMixer& PcmPlayback() noexcept;
    void SetAuxiliaryAudioMix(std::function<void(std::span<std::int64_t>, std::uint32_t)> mix);
    [[nodiscard]] VirtualFileSystem* Filesystem() noexcept;
    // The process's guest socket stack; shared by ARM syscalls and libcore.io.Posix.
    [[nodiscard]] net::GuestNetworkStack* Network() noexcept;
    // In-process virtual processes of this guest process (fork/exec/wait,
    // built-in commands); shared by native syscalls and Java ProcessManager.
    [[nodiscard]] VirtualProcessKernel& VirtualProcesses() noexcept;
    [[nodiscard]] GuestThreadLifecycle& ThreadState() noexcept;
    // Publishes the system property set to the native prop_area read by bionic.
    void PublishSystemProperties(std::span<const std::pair<std::string, std::string>> properties);
    [[nodiscard]] const GuestCpuConfig& CpuConfig() const noexcept;
    [[nodiscard]] const GuestMemorySnapshot& MemorySnapshot() const noexcept;
    void WriteStandardStream(bool error, std::span<const std::byte> bytes, std::uint64_t thread);
    [[nodiscard]] std::optional<std::string> ProcessEnvironmentValue(std::string_view name) const;
    [[nodiscard]] std::vector<GuestProcessEnvironmentEntry> ProcessEnvironmentEntries() const;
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
    gles::ExternalTextureContext UseExternalTexture(const gles::ExternalTextureCall& call);
    void PresentManagedSurface();
    void CloseManagedSurface();
    void PushInput(const AndroidBoundaryInput& input);
    void PushQueueInput(memory::GuestAddress queue, const AndroidBoundaryInput& input,
                        std::function<void(bool)> finish);
    [[nodiscard]] memory::GuestAddress AllocateNativeActivityStorage(std::uint32_t size);
    void ReleaseNativeActivityStorage(memory::GuestAddress address, std::uint32_t size);
    void RegisterNativeActivity(NativeActivityBoundaryResources resources);
    void UnregisterNativeActivity(memory::GuestAddress activity);
    memory::GuestAddress SetNativeActivityWindow(memory::GuestAddress activity, bool active,
                                                 std::optional<AndroidSurfaceWindow> surface = std::nullopt);
    void SetNativeActivityInput(memory::GuestAddress activity, bool active);

    [[nodiscard]] std::optional<AndroidBoundaryFrame> TakeLatestFrame();
    void PublishSoftwareFrame(std::vector<std::uint8_t> rgba8);
    void PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels);
    void PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers);
    void PublishBlankFrame(std::uint8_t alpha);
    void RecycleFrame(AndroidBoundaryFrame&& frame);
    void SetFrameReadbackFilter(FrameReadbackFilter covered);
    [[nodiscard]] std::size_t RenderStereoAudio(std::span<std::int16_t> output, std::uint32_t sample_rate);
    [[nodiscard]] std::size_t InterruptBlockingWaits();
    // Idempotently enters process teardown: native waits are interrupted,
    // guest graphics are retired, and renewable JNI frames become cancellable.
    void BeginTeardown() noexcept;
    // Synchronous owner-only root cleanup; nested calls share a finite budget.
    void RunTeardownCleanup(const std::function<void()>& cleanup);
    // Graceful root callbacks retain existing worker/graphics dependencies.
    // Both phases share the same non-renewable cleanup deadline.
    void RunGracefulCleanup(const std::function<void()>& cleanup);
    [[nodiscard]] std::uint64_t CleanupDeadlineNs() const noexcept;
    // Join native workers before a callback may enter libc exit destructors.
    void QuiesceNativeWorkers();
    // Pending guest signals of a thread that is not executing guest code. The
    // owner thread runs the handlers at its current guest stack; the callback
    // runs on the sender after each accepted signal.
    [[nodiscard]] bool AnySignalPending() const noexcept;
    [[nodiscard]] bool SignalDeliverable(std::uint64_t thread_id) const;
    void DeliverSignals(std::uint64_t thread_id, std::uint64_t context_token);
    void SetSignalObserver(std::function<void()> observer);
    void SetLooperDeadline(std::function<std::uint64_t(std::uint64_t)> deadline);
    [[nodiscard]] std::optional<std::int32_t> NativeExitCode() const;
    // Read-only process termination signal; does not change native exit admission.
    [[nodiscard]] std::optional<std::uint32_t> NativeTerminationSignal() const;
    void Stop(GuestFinalizationPolicy policy = GuestFinalizationPolicy::permitted);
    [[nodiscard]] bool Running() const noexcept;
    [[nodiscard]] bool ExitRequested() const noexcept;
    [[nodiscard]] std::size_t ApplicationModuleCount() const noexcept;
    [[nodiscard]] std::size_t LoadedGuestModuleCount() const noexcept;
    [[nodiscard]] std::size_t AttachedJniThreadCount() const;
    [[nodiscard]] bool HasLoadedModule(std::string_view name) const;
    // Install once before application execution. The callback owns its source
    // snapshot and performs ELF loading only, without ClassLoader/JNI_OnLoad.
    void
    SetNativeLibraryLoadHandler(std::function<AndroidGuestApplicationLoad(std::string_view, std::uint64_t)> handler);
    [[nodiscard]] AndroidGuestApplicationLoad
    LoadApplicationModules(std::string_view root_module, std::span<const AndroidGuestApplicationModuleSource> modules,
                           std::uint64_t thread_id = 1U);
    [[nodiscard]] std::optional<std::uint32_t> InitializeExplicitJniLibrary(std::string_view root_module,
                                                                            std::uint64_t thread_id);
    [[nodiscard]] std::optional<AndroidGuestMovieRequest> LatestMovieRequest() const;
    [[nodiscard]] std::shared_ptr<debug::DiagnosticState> Diagnostics() const;

    [[nodiscard]] std::optional<base::GpuStats> TryStats() const;
    [[nodiscard]] bool IsNativeThreadWaiting(std::uint64_t thread) const;
    // True while the TID names a registered guest thread that has not exited (root, DexVM, clone).
    [[nodiscard]] bool IsGuestThreadLive(std::uint64_t thread) const;
    [[nodiscard]] std::optional<memory::MemoryStatistics> TryMemorySnapshot() const;
    [[nodiscard]] std::optional<std::vector<cpu::CpuCacheSnapshot>> TryCpuSnapshot() const;
    [[nodiscard]] base::GpuStats Stats() const override;
    [[nodiscard]] std::vector<base::GpuRenderTarget> RenderTargets() const override;
    [[nodiscard]] base::GpuCapabilities Capabilities() const override;
    [[nodiscard]] std::vector<base::GpuTraceEntry> Trace(std::string_view filter, std::size_t limit) const override;
    [[nodiscard]] std::optional<std::vector<base::GpuTraceEntry>> TryGlesTrace(std::size_t limit) const;

private:
    class Impl;
    explicit AndroidGuestProcess(std::unique_ptr<Impl> impl) noexcept;
    [[nodiscard]] static std::unique_ptr<AndroidGuestProcess>
    StartLegacy(const AndroidGuestCallSessionRequest& request);
    void InitializeJniLibrary();
    std::unique_ptr<Impl> impl_;
    friend class AndroidGuestCallSession;
};

class AndroidGuestCallSessionError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class AndroidGuestCallSession final : public base::GpuStateProvider {
public:
    [[nodiscard]] static std::unique_ptr<AndroidGuestCallSession> Start(const AndroidGuestCallSessionRequest& request);
    // Compatibility facade for Java/DexVM services that still consume the
    // call-session interface while application startup owns a rootless shell.
    [[nodiscard]] static std::unique_ptr<AndroidGuestCallSession>
    AdoptProcess(std::unique_ptr<AndroidGuestProcess> process);
    ~AndroidGuestCallSession();
    AndroidGuestCallSession(const AndroidGuestCallSession&) = delete;
    AndroidGuestCallSession& operator=(const AndroidGuestCallSession&) = delete;

    [[nodiscard]] A32GuestCallResult Invoke(const A32GuestCallFrame& frame);
    void RethrowAsyncFailure();
    // Empty means no registration or JNI export. Once a target is resolved, any
    // execution failure is propagated and must not be treated as a miss.
    [[nodiscard]] std::optional<A32GuestCallResult>
    TryInvokeNative(NativeMethodBinding& method, std::optional<JniObjectIdentity> identity, A32GuestCallFrame frame);
    void PrepareDexVmThread(std::uint64_t thread_id, std::uint32_t allocation_slot);
    void ReleaseDexVmThread(std::uint64_t thread_id) noexcept;
    memory::GuestAddress PrepareThreadLooper(std::uint64_t thread_id);
    void PollThreadLooper(std::uint64_t thread_id, const AndroidLooperPollDelay& poll_delay);
    void WakeThreadLooper(std::uint64_t thread_id);
    void NotifyLooperPollers();
    [[nodiscard]] memory::GuestAddress GuestEnvironment() const noexcept;
    [[nodiscard]] memory::GuestAddress GuestJavaVm() const noexcept;
    [[nodiscard]] JniEnvironment& Environment() noexcept;
    [[nodiscard]] JniClassRegistry& Classes() noexcept;
    [[nodiscard]] JniInvocationEngine& Invocations() noexcept;
    [[nodiscard]] JniFieldStore& Fields() noexcept;
    [[nodiscard]] JniNativeRegistry& Natives() noexcept;
    [[nodiscard]] JniGuestObjectRegistry& Objects() noexcept;
    [[nodiscard]] JniStringBackend& Strings() noexcept;
    [[nodiscard]] JniPrimitiveArrayStore& Arrays() noexcept;
    [[nodiscard]] dexvm::GuestMemoryRuntime& GuestMemory() noexcept;
    [[nodiscard]] JniDirectBufferHooks& DirectBuffers() noexcept;
    [[nodiscard]] audio::JavaSoundPoolState& SoundPoolState() noexcept;
    [[nodiscard]] audio::JavaSoundPoolMixer& SoundPoolMixer() noexcept;
    [[nodiscard]] audio::EncodedMusicMixer& EncodedMusic() noexcept;
    [[nodiscard]] std::uint64_t OpenSlesCallbackDropCount() const noexcept;
    [[nodiscard]] audio::OpenSlesPcmMixer& PcmPlayback() noexcept;
    void SetAuxiliaryAudioMix(std::function<void(std::span<std::int64_t>, std::uint32_t)> mix);
    [[nodiscard]] VirtualFileSystem* Filesystem() noexcept;
    // The process's guest socket stack; shared by ARM syscalls and libcore.io.Posix.
    [[nodiscard]] net::GuestNetworkStack* Network() noexcept;
    [[nodiscard]] const GuestCpuConfig& CpuConfig() const noexcept;
    [[nodiscard]] const GuestMemorySnapshot& MemorySnapshot() const noexcept;
    [[nodiscard]] AndroidGuestProcess& Process() noexcept;
    void InitializeJniLibrary();
    void OpenManagedSurface();
    void BindManagedSurfaceOnCallingThread();
    void ReleaseManagedSurfaceFromCallingThread();
    [[nodiscard]] bool ManagedSurfaceIsOpen() const noexcept;
    [[nodiscard]] std::string ManagedEglString(std::uint32_t parameter);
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
    void PresentManagedSurface();
    void CloseManagedSurface();
    void PushInput(const AndroidBoundaryInput& input);
    [[nodiscard]] std::optional<AndroidBoundaryFrame> TakeLatestFrame();
    void PublishSoftwareFrame(std::vector<std::uint8_t> rgba8);
    void PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels);
    void PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers);
    void PublishBlankFrame(std::uint8_t alpha);
    void RecycleFrame(AndroidBoundaryFrame&& frame);
    void SetFrameReadbackFilter(FrameReadbackFilter covered);
    [[nodiscard]] std::size_t RenderStereoAudio(std::span<std::int16_t> output, std::uint32_t sample_rate);
    [[nodiscard]] std::size_t InterruptBlockingWaits();
    void BeginTeardown() noexcept;
    // Synchronous owner-only root cleanup; nested calls share a finite budget.
    void RunTeardownCleanup(const std::function<void()>& cleanup);
    void RunGracefulCleanup(const std::function<void()>& cleanup);
    [[nodiscard]] std::uint64_t CleanupDeadlineNs() const noexcept;
    // Join native workers before a callback may enter libc exit destructors.
    void QuiesceNativeWorkers();
    [[nodiscard]] std::optional<std::int32_t> NativeExitCode() const;
    void Stop(GuestFinalizationPolicy policy = GuestFinalizationPolicy::permitted);
    [[nodiscard]] bool Running() const noexcept;
    [[nodiscard]] bool ExitRequested() const noexcept;
    [[nodiscard]] std::optional<AndroidGuestMovieRequest> LatestMovieRequest() const;
    [[nodiscard]] std::shared_ptr<debug::DiagnosticState> Diagnostics() const;

    [[nodiscard]] base::GpuStats Stats() const override;
    [[nodiscard]] std::vector<base::GpuRenderTarget> RenderTargets() const override;
    [[nodiscard]] base::GpuCapabilities Capabilities() const override;
    [[nodiscard]] std::vector<base::GpuTraceEntry> Trace(std::string_view filter, std::size_t limit) const override;

private:
    explicit AndroidGuestCallSession(std::unique_ptr<AndroidGuestProcess> process) noexcept;
    std::unique_ptr<AndroidGuestProcess> process_;
};

}  // namespace ogplay::runtime
