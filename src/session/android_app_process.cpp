#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/session/android_app_process.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <future>
#include <thread>
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "ogplay/base/logger.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/debug/stall_diagnostics.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/integration/native_activity_runtime.h"

namespace ogplay::session {
namespace {

[[noreturn]] void Fail(const std::string& message) {
    throw AndroidAppProcessError(message);
}

[[nodiscard]] std::string Descriptor(std::string name) {
    if (name.empty()) Fail("Android app process class name is empty");
    std::replace(name.begin(), name.end(), '.', '/');
    return "L" + name + ";";
}

[[nodiscard]] bool IsAndroidId(const std::string_view value) {
    return value.size() == 16U && std::ranges::all_of(value, [](const char character) {
               return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
           });
}

struct SystemModulePlan final {
    runtime::BionicModuleSet modules;
    std::vector<loader::Elf32ModuleInput> inputs;
};

std::string_view ThreadStatusName(const runtime::dexvm::VmThreadStatus status) {
    using S = runtime::dexvm::VmThreadStatus;
    switch (status) {
    case S::created: return "created";
    case S::running: return "running";
    case S::finished: return "finished";
    case S::stopped: return "stopped";
    case S::failed: return "failed";
    }
    return "unknown";
}

std::string_view WaitStateName(const runtime::dexvm::VmThreadWaitState state) {
    using S = runtime::dexvm::VmThreadWaitState;
    switch (state) {
    case S::none: return "none";
    case S::sleeping: return "sleeping";
    case S::joining: return "joining";
    case S::monitor: return "monitor";
    }
    return "unknown";
}

[[nodiscard]] SystemModulePlan BuildSystemModules(const std::uint32_t api_level,
                                                  const std::span<const runtime::BionicModuleSource> sources) {
    const auto libc =
        std::find_if(sources.begin(), sources.end(), [](const auto& source) { return source.name == "libc.so"; });
    if (libc == sources.end()) {
        Fail("Android app process requires the API 19 libc.so source");
    }
    std::vector<runtime::BionicModuleSource> dependencies;
    dependencies.reserve(sources.size() - 1U);
    for (const auto& source : sources) {
        if (source.name != "libc.so") dependencies.push_back(source);
    }
    auto modules =
        runtime::BuildBionicModuleSet(runtime::SelectBionicProfile(api_level), "libc.so", libc->image, dependencies);
    auto inputs = modules.Inputs();
    return {std::move(modules), std::move(inputs)};
}

// Owns the root VM/JNI thread from process initialization through finalization.
// Activity and input commands are submitted to the local services.
class AndroidMainThread final {
public:
    explicit AndroidMainThread(std::shared_ptr<runtime::DexVmAndroidContext> context) : context_(std::move(context)) {}

    ~AndroidMainThread() {
        if (thread_.joinable()) {
            try {
                Join();
            } catch (...) {
            }
        }
    }

    void Start(const std::function<runtime::dexvm::Interpreter&()>& initialize,
               std::function<void(runtime::dexvm::Interpreter&)> attach,
               std::function<void(runtime::dexvm::Interpreter&)> publish, std::function<void()> cleanup) {
        thread_ = std::thread(
            [this, initialize, attach = std::move(attach), publish = std::move(publish), cleanup = std::move(cleanup)] {
                runtime::dexvm::Interpreter* vm{};
                try {
                    vm = &initialize();
                } catch (...) {
                    std::scoped_lock lock(mutex_);
                    failure_ = std::current_exception();
                    initialized_ = true;
                    changed_.notify_all();
                    return;
                }
                bool start{};
                {
                    std::unique_lock lock(mutex_);
                    initialized_ = true;
                    changed_.notify_all();
                    changed_.wait(lock, [this] { return start_application_ || stopping_; });
                    start = !stopping_;
                }
                if (start) {
                    try {
                        attach(*vm);
                        context_->on_first_main_idle = [this, &publish](runtime::dexvm::Interpreter& main) {
                            publish(main);
                            std::scoped_lock lock(mutex_);
                            application_ready_ = true;
                            changed_.notify_all();
                        };
                        const auto looper = vm->Linker().ResolveDescriptor("Landroid/os/Looper;");
                        const auto loop = vm->Linker().FindDirectMethod(looper, "loop", "()V");
                        if (!loop) throw std::logic_error("ROM Looper.loop is not linked");
                        const auto result = vm->Call(*loop, {});
                        if (result.exception.IsValid()) {
                            std::string message = vm->Linker().Class(result.exception_class).descriptor;
                            if (!result.exception_message.empty()) message += ": " + result.exception_message;
                            for (const auto& entry : result.exception_stack)
                                message += "\n  at " + entry.class_descriptor + "." + entry.method_name + " (pc " +
                                           std::to_string(entry.pc) + ")";
                            message += vm->DescribeThrowableCauses(result.exception);
                            throw DexActivityLifecycleError(std::move(message));
                        }
                        throw std::logic_error("main Looper returned");
                    } catch (...) {
                        std::scoped_lock lock(mutex_);
                        if (!stopping_) failure_ = std::current_exception();
                        changed_.notify_all();
                    }
                    context_->on_first_main_idle = {};
                }
                {
                    std::unique_lock lock(mutex_);
                    changed_.wait(lock, [this] { return stopping_; });
                }
                try {
                    cleanup();
                } catch (...) {
                    cleanup_failure_ = std::current_exception();
                }
            });
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return initialized_; });
        if (failure_) std::rethrow_exception(failure_);
    }

    void BindApplication() {
        std::unique_lock lock(mutex_);
        start_application_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return application_ready_ || failure_; });
        if (failure_) std::rethrow_exception(failure_);
    }

    void RethrowFailure() {
        std::scoped_lock lock(mutex_);
        if (failure_) std::rethrow_exception(failure_);
    }

    void Join() {
        if (!thread_.joinable()) return;
        {
            std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        runtime::ShutdownAndroidScheduler(*context_);
        changed_.notify_all();
        thread_.join();
        if (cleanup_failure_) std::rethrow_exception(cleanup_failure_);
    }

private:
    std::shared_ptr<runtime::DexVmAndroidContext> context_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool initialized_{}, start_application_{}, application_ready_{}, stopping_{};
    std::exception_ptr failure_, cleanup_failure_;
};

}  // namespace

std::unordered_set<std::string> ResolveAndroidAppPermissions(const loader::AndroidManifestFacts& manifest,
                                                             runtime::VirtualFileSystem& filesystem) {
    constexpr auto path = "/system/framework/framework-res.apk";
    try {
        const auto bytes = runtime::DexVmIoVfsAdapter(filesystem).ReadFile(path);
        if (!bytes) throw std::runtime_error("cannot read framework-res.apk");
        const auto platform = loader::ReadAndroidManifest(*bytes, loader::ParseApkArchive(*bytes));
        if (platform.package != "android" || platform.defined_permissions.empty())
            throw std::runtime_error("framework-res.apk has no platform permission definitions");
        std::unordered_set<std::string> granted;
        for (const auto& name : manifest.requested_permissions) {
            const auto definition = std::ranges::find(platform.defined_permissions, name,
                                                      &loader::AndroidManifestPermissionDefinition::name);
            if (definition != platform.defined_permissions.end()) {
                const auto level = definition->protection_level;
                if ((level & 0x20U) != 0 || (level & 0xfU) > 1U) continue;
            }
            // APK-owned definitions share the caller's certificate. Unknown definitions deliberately
            // remain compatible with a phone on which their defining application is installed.
            granted.insert(name);
        }
        return granted;
    } catch (const std::exception& error) {
        throw AndroidAppProcessError(std::string("Platform permission configuration: ") + path + ": " + error.what());
    }
}

gles::CompressedTexturePolicy ResolveManifestCompressedTexturePolicy(const loader::AndroidManifestFacts& manifest,
                                                                     const gles::CompressedTextureFamily device) {
    using Family = gles::CompressedTextureFamily;
    gles::CompressedTexturePolicy policy{device};
    bool atc{}, pvrtc{}, s3tc{}, unknown{};
    for (const auto& extension : manifest.supported_gl_textures) {
        if (extension == gles::kAstcLdrExtension || extension == gles::kAstcHdrExtension)
            policy.astc = true;
        else if (extension == gles::kAtcExtension)
            atc = true;
        else if (extension == gles::kPvrtcExtension)
            pvrtc = true;
        else if (gles::IsS3tcDeclaration(extension))
            s3tc = true;
        else if (extension != gles::kEtc1Extension)
            unknown = true;
    }
    if (!unknown && int{atc} + int{pvrtc} + int{s3tc} == 1)
        policy.family = atc ? Family::atc : pvrtc ? Family::pvrtc : Family::s3tc;
    return policy;
}

class AndroidAppProcess::Impl final {
public:
    explicit Impl(AndroidAppProcessRequest request)
        : manifest(std::move(request.manifest)), inventory(std::move(request.native_libraries)),
          context(std::move(request.context)), host(std::move(request.host)), diagnostics(request.diagnostics) {
        if (request.api_level != 19 || request.dex_bytes.empty() || !context || request.filesystem == nullptr ||
            request.surface_width == 0 || request.surface_height == 0 || request.maximum_ticks_per_call == 0 ||
            request.ledger == nullptr) {
            Fail("Android app process request is incomplete");
        }
        if (!IsAndroidId(request.platform.android_id)) {
            Fail("Android app process requires a 64-bit lowercase hex "
                 "ANDROID_ID");
        }
        state = AndroidAppProcessState::package_ready;
        const auto launcher = loader::ResolveLauncherComponent(manifest);
        launcher_descriptor = Descriptor(launcher.activity_class);
        launcher_component_name = launcher.component_name;
        application_descriptor = Descriptor(manifest.application_class);

        auto system = BuildSystemModules(request.api_level, request.system_libraries);
        auto guest_environment = std::make_shared<const runtime::GuestProcessEnvironment>(
            runtime::GuestProcessEnvironment::Api19(context->external_storage_root));
        const auto android_id = request.platform.android_id;
        const auto strict_webview_errors = request.platform.strict_webview_errors;
        const auto google_play = request.platform.google_play;
        const auto google_account = request.platform.google_account;
        const auto play_license_response = request.platform.play_license_response;
        const auto play_license_compat = request.platform.play_license_compat;
        const auto play_billing_available = request.platform.play_billing_available;
        const auto device_family = request.boundary_options.compressed_texture_policy.family;
        request.boundary_options.compressed_texture_policy =
            ResolveManifestCompressedTexturePolicy(manifest, device_family);
        if (request.logger != nullptr) {
            std::string declarations, unknown;
            const auto append = [](std::string& list, const std::string& extension) {
                if (!list.empty()) list.push_back(' ');
                list += extension;
            };
            for (const auto& extension : manifest.supported_gl_textures) {
                append(declarations, extension);
                if (extension != gles::kEtc1Extension && extension != gles::kAtcExtension &&
                    extension != gles::kPvrtcExtension && extension != gles::kAstcLdrExtension &&
                    extension != gles::kAstcHdrExtension && !gles::IsS3tcDeclaration(extension))
                    append(unknown, extension);
            }
            const auto [family, astc] = request.boundary_options.compressed_texture_policy;
            using Family = gles::CompressedTextureFamily;
            const auto* source = ResolveManifestCompressedTexturePolicy(manifest).family != Family::all ? "manifest"
                                 : device_family != Family::all                                         ? "device"
                                                                                                        : "default";
            request.logger->Write(base::LogLevel::info, "session.app_process", "compressed texture policy", {},
                                  {{"family", std::string(gles::CompressedTextureFamilyName(family))},
                                   {"source", source},
                                   {"astc_declared", astc},
                                   {"declared_extensions", declarations}},
                                  {base::RateLimitMode::none});
            if (!unknown.empty())
                request.logger->Write(base::LogLevel::warn, "session.app_process",
                                      "declared texture extensions are never announced", {}, {{"extensions", unknown}},
                                      {base::RateLimitMode::none});
        }
        const auto mmap_layout = runtime::SelectGuestMmapLayout(manifest.target_sdk.value_or(0U));
        if (request.logger != nullptr && mmap_layout == runtime::GuestMmapLayout::legacy) {
            request.logger->Write(base::LogLevel::info, "session.app_process", "legacy bottom-up mmap layout selected",
                                  {}, {{"target_sdk", static_cast<std::uint64_t>(*manifest.target_sdk)}},
                                  {base::RateLimitMode::none});
        }
        request.boundary_options.logger = request.logger;
        request.boundary_options.open_sles_pcm_device = {context->native_output_buffer_frames,
                                                         context->native_output_sample_rate};
        if (!request.sound_resource_loader && context != nullptr) {
            const auto android_context = context;
            request.sound_resource_loader = [android_context](const audio::EncodedAudioSource& source) {
                return runtime::LoadEncodedAudioWindow(*android_context, source);
            };
        }
        main_thread = std::make_unique<AndroidMainThread>(context);
        main_thread->Start(
            [&]() -> runtime::dexvm::Interpreter& {
                try {
                    if (request.guest_call_slice_observer_thread)
                        request.guest_call_slice_observer_thread = std::this_thread::get_id();
                    auto native_process = runtime::AndroidGuestProcess::Start(
                        {request.api_level,
                         system.inputs,
                         request.backend,
                         request.surface_width,
                         request.surface_height,
                         request.maximum_ticks_per_call,
                         request.supersample_factor,
                         request.filesystem,
                         std::move(request.progress),
                         std::nullopt,
                         request.boundary_options,
                         std::move(request.sound_resource_loader),
                         std::move(request.guest_call_slice_observer),
                         std::move(request.platform),
                         request.proc_facts,
                         request.diagnostics,
                         std::move(guest_environment),
                         request.guest_call_slice_observer_thread,
                         [context = context] { return context->uptime_nanos.load(); },
                         [context = context](const std::chrono::nanoseconds slept) {
                             if (std::this_thread::get_id() == context->clock_driver)
                                 runtime::AdvanceAndroidClockForDriverSleep(*context, slept.count());
                         },
                         mmap_layout});
                    session = runtime::AndroidGuestCallSession::AdoptProcess(std::move(native_process));
                    state = AndroidAppProcessState::native_process_ready;

                    if (!inventory.Empty()) selected_abi = loader::ResolveApkProcessAbi(inventory);
                    selected = std::make_unique<loader::ApkSelectedNativeLibraries>(
                        inventory, selected_abi.value_or(loader::AndroidArmAbi::armeabi_v7a));
                    if (request.filesystem) {
                        for (const auto& library : selected->Libraries()) {
                            if (library.abi != selected->Abi()) continue;
                            // The guest file reads the inventory's buffer instead of keeping a copy.
                            request.filesystem->PutReadOnlyFile(
                                runtime::NativeLibraryLoader::SyntheticGuestPath(library.soname), library.image.size(),
                                [image = library.image](const std::uint64_t offset,
                                                        const std::span<std::byte> destination) {
                                    if (offset >= image.size()) return std::size_t{};
                                    const auto bytes = image.Span().subspan(static_cast<std::size_t>(offset));
                                    const auto count = std::min(bytes.size(), destination.size());
                                    std::copy_n(bytes.begin(), count, destination.begin());
                                    return count;
                                });
                        }
                    }
                    request.filesystem->SetApplicationOwner("/data/data/" + manifest.package, context->application_uid);
                    request.filesystem->AddPathAlias("/data/data/" + manifest.package + "/lib", "/data/app-lib");
                    // Bionic's tmpfile() only tries this directory and /tmp. API 19 applications cannot
                    // write here and get null; native libraries that then exit run on with the app's cache.
                    request.filesystem->AddPathAlias("/data/local/tmp", "/data/data/" + manifest.package + "/cache");
                    native_libraries = std::make_unique<runtime::NativeLibraryLoader>(
                        session->Process(), *selected, runtime::SelectBionicProfile(request.api_level),
                        request.system_libraries, request.logger);
                    native_libraries->PublishSystemLibraries();
                    context->session = session.get();
                    context->network = session->Network();
                    context->pcm_playback = &session->PcmPlayback();
                    context->encoded_audio_playback = &session->SoundPoolMixer();
                    context->encoded_music = &session->EncodedMusic();
                    runtime::SyncAudioStreamGains(*context);
                    const auto android_context = context;
                    session->SetAuxiliaryAudioMix(
                        [android_context](const std::span<std::int64_t> accumulator, const std::uint32_t rate) {
                            static_cast<void>(runtime::MixVideoPcmIntoAccumulator(*android_context, accumulator, rate));
                            runtime::MixAndroidTonesIntoAccumulator(*android_context, accumulator, rate);
                        });
                    context->native_libraries = native_libraries.get();
                    context->package_name = manifest.package;
                    context->secure_settings.insert_or_assign("android_id", android_id);
                    context->package_resource_path = "/data/app/" + manifest.package + "-1.apk";
                    if (!context->apk_bytes.bytes.empty()) {
                        const auto bytes = std::exchange(context->apk_bytes, {});
                        context->sealed_apk_bytes = bytes;
                        request.filesystem->PutReadOnlyFile(
                            context->package_resource_path, bytes.bytes.size(),
                            [bytes](std::uint64_t offset, std::span<std::byte> destination) {
                                if (offset >= bytes.bytes.size()) return std::size_t{};
                                const auto start = static_cast<std::size_t>(offset);
                                const auto count = std::min(destination.size(), bytes.bytes.size() - start);
                                std::copy_n(bytes.bytes.data() + start, count, destination.begin());
                                return count;
                            });
                    }
                    session->Process().MapApplicationArchiveDirectory(context->package_resource_path);
                    context->package_version_code = manifest.version_code;
                    context->package_version_name = manifest.version_name.value_or("");
                    context->target_sdk_version = manifest.target_sdk.value_or(0U);
                    context->strict_webview_errors = strict_webview_errors;
                    context->google_play = google_play;
                    context->google_account = google_account;
                    context->play_license_response = play_license_response;
                    context->play_license_compat = google_play && play_license_response == 0 && play_license_compat;
                    context->play_billing_available = play_billing_available;
                    context->application_class_name = manifest.application_class;
                    context->application_process_name = manifest.application_process_name;
                    context->application_label = manifest.application_label;
                    context->application_icon = manifest.application_icon.value_or(0U);
                    context->application_theme = manifest.application_theme.value_or(0U);
                    context->activity_themes.clear();
                    for (const auto& component : manifest.activity_components) {
                        auto theme = component.theme.value_or(0U);
                        if (theme == 0) theme = context->application_theme;
                        context->activity_themes.insert_or_assign(component.name, theme);
                    }
                    context->application_meta_data.clear();
                    for (const auto& item : manifest.application_meta_data) {
                        context->application_meta_data.emplace(item.name, item.value);
                    }
                    context->requested_permissions = manifest.requested_permissions;
                    context->defined_permissions = manifest.defined_permissions;
                    context->permission_inventory_known = true;
                    context->activity_components = manifest.activity_components;
                    context->service_components = manifest.service_components;
                    context->receiver_components = manifest.receiver_components;
                    context->provider_components = manifest.provider_components;
                    context->instrumentation = manifest.instrumentation;
                    context->package_configurations = manifest.configurations;
                    context->package_required_features = manifest.required_features;
                    context->required_shared_libraries = manifest.required_libraries;
                    context->optional_shared_libraries = manifest.optional_libraries;
                    context->application_enabled = manifest.application_enabled;
                    context->application_large_heap = manifest.application_large_heap;
                    context->package_inventory_known = true;
                    context->activity_inventory_known = true;
                    context->service_inventory_known = true;
                    context->receiver_inventory_known = true;
                    context->granted_permissions = ResolveAndroidAppPermissions(manifest, *request.filesystem);
                    context->system_features.insert("android.hardware.touchscreen");
                    context->system_features.insert(request.surface_width >= request.surface_height
                                                        ? "android.hardware.screen.landscape"
                                                        : "android.hardware.screen.portrait");
                    context->surface_width = request.surface_width;
                    context->input_devices = {
                        {runtime::kAndroidKeyboardDeviceId,
                         "OGPlay virtual keyboard",
                         "ogplay:keyboard",
                         runtime::kAndroidKeyboardSource,
                         2,
                         {}},
                        {runtime::kAndroidTouchDeviceId,
                         "OGPlay mapped touch",
                         "ogplay:touch",
                         runtime::kAndroidTouchSource,
                         0,
                         {{0, runtime::kAndroidTouchSource, 0, static_cast<float>(request.surface_width - 1)},
                          {1, runtime::kAndroidTouchSource, 0, static_cast<float>(request.surface_height - 1)},
                          {2, runtime::kAndroidTouchSource, 0, 1}}}};
                    context->surface_height = request.surface_height;
                    context->api_level = static_cast<std::int32_t>(request.api_level);
                    context->vfs = request.filesystem;

                    if (const auto* entry = loader::FindAndroidManifestActivityComponent(context->activity_components,
                                                                                         launcher_component_name))
                        context->requested_activity_orientation.store(entry->screen_orientation);
                    auto catalog = runtime::AndroidIntrinsicCatalog(context);
                    bridge = std::make_unique<runtime::DexVmGuestBridge>(
                        *session, std::move(request.dex_bytes), catalog, context, *request.ledger, request.logger,
                        request.dexvm, std::move(request.boot_dex_files), std::move(request.secondary_dex_bytes));
                    auto& vm = bridge->Vm();
                    auto& linker = bridge->Linker();
                    const auto runtime_init = linker.ResolveDescriptor("Lcom/android/internal/os/RuntimeInit;");
                    const auto redirect = linker.FindDirectMethod(runtime_init, "redirectLogStreams", "()V");
                    if (!redirect) Fail("RuntimeInit.redirectLogStreams is unavailable");
                    const auto streams = vm.Call(*redirect, {});
                    if (streams.exception.IsValid())
                        Fail("RuntimeInit.redirectLogStreams failed: " + streams.exception_message +
                             vm.DescribeThrowableCauses(streams.exception));
                    // RuntimeInit.commonInit publishes the default HttpURLConnection user agent; native
                    // SDKs read System.getProperty("http.agent") and dereference it. Only this step runs:
                    // the rest of commonInit (crash handler, time zone, logging, socket tagger) is not adopted.
                    const auto user_agent_method =
                        linker.FindDirectMethod(runtime_init, "getDefaultUserAgent", "()Ljava/lang/String;");
                    const auto java_system = linker.ResolveDescriptor("Ljava/lang/System;");
                    const auto set_property = linker.FindDirectMethod(
                        java_system, "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
                    if (!user_agent_method || !set_property)
                        Fail("RuntimeInit.getDefaultUserAgent or System.setProperty is unavailable");
                    const auto user_agent = vm.Call(*user_agent_method, {});
                    if (user_agent.exception.IsValid())
                        Fail("RuntimeInit.getDefaultUserAgent failed: " + user_agent.exception_message +
                             vm.DescribeThrowableCauses(user_agent.exception));
                    const auto key = vm.NewStringUtf8("http.agent");
                    const auto roots = vm.ProtectReferences(std::array{key, user_agent.value.ref});
                    const auto published =
                        vm.Call(*set_property, std::array{runtime::dexvm::VmValue::Ref(key),
                                                          runtime::dexvm::VmValue::Ref(user_agent.value.ref)});
                    if (published.exception.IsValid())
                        Fail("System.setProperty(http.agent) failed: " + published.exception_message +
                             vm.DescribeThrowableCauses(published.exception));
                    context->threads = &bridge->Threads();
                    if (request.configure_dex_vm) {
                        request.configure_dex_vm(bridge->Vm());
                    }

                    return bridge->Vm();
                } catch (...) {
                    const auto failure = std::current_exception();
                    bridge.reset();
                    if (session && session->Running()) session->Stop(runtime::GuestFinalizationPolicy::forbidden);
                    std::rethrow_exception(failure);
                }
            },
            [this](runtime::dexvm::Interpreter& vm) { AttachDexApplicationThread(vm, *context); },
            [this](runtime::dexvm::Interpreter& vm) { PublishDexApplication(vm, *context, application_descriptor); },
            [this] { FinalizeMainThread(); });

        DexActivityLifecycleBindings bindings;
        bindings.bridge = bridge.get();
        bindings.context = context;
        bindings.launcher_descriptor = launcher_descriptor;
        bindings.launcher_component_name = launcher_component_name;
        bindings.open_surface = [this] {
            session->OpenManagedSurface();
            session->ReleaseManagedSurfaceFromCallingThread();
        };
        bindings.close_surface = [this] { session->CloseManagedSurface(); };
        bindings.flush_persistent_state = host.flush_persistent_state;
        bindings.diagnostics = request.diagnostics;
        bindings.logger = request.logger;
        bindings.check_main_thread = [this] { main_thread->RethrowFailure(); };
        bindings.finalize_guest = [this] {
            std::exception_ptr failure;
            try {
                if (host.before_guest_shutdown) host.before_guest_shutdown();
                if (host.before_process_stop) host.before_process_stop();
            } catch (...) {
                failure = std::current_exception();
            }
            bridge->Vm().SetDefaultExecutionDeadline(hal::Clock::SteadyTimestampNs());
            session->BeginTeardown();
            bridge->Threads().RequestShutdown();
            main_thread->Join();
            if (failure) std::rethrow_exception(failure);
        };
        lifecycle = std::make_unique<DexActivityLifecycle>(std::move(bindings));
        BindDiagnostics();
        state = AndroidAppProcessState::dex_vm_ready;
    }

    ~Impl() {
        if (session) session->SetFrameReadbackFilter({});
        if (!diagnostics) return;
        diagnostics->SetNativeMethodResolver({});
        diagnostics->SetDexVmProvider({});
        diagnostics->SetMonitorProvider({});
        diagnostics->SetPacerProvider({});
        diagnostics->SetGlesProvider({});
    }

    void FinalizeMainThread() {
        auto& vm = bridge->Vm();
        vm.SetDefaultExecutionDeadline(0);
        auto& environment = session->Environment();
        if (environment.IsThreadAttached(1) && environment.ExceptionCheck(1)) {
            environment.ExceptionDescribe(1);
            environment.ExceptionClear(1);
        }
        std::exception_ptr failure;
        const auto attempt = [&](const auto& action) {
            try {
                action();
            } catch (...) {
                if (!failure) failure = std::current_exception();
            }
        };
        const bool live = !vm.ExitCode() && !session->NativeExitCode();
        runtime::RetireGuestEglSurface(*context);
        session->BeginTeardown();
        attempt([&] { static_cast<void>(session->InterruptBlockingWaits()); });
        attempt([&] { session->QuiesceNativeWorkers(); });
        attempt([&] { bridge->Threads().Shutdown(); });
        attempt([&] { runtime::ShutdownLocalServices(*context); });
        attempt([&] { runtime::ReleaseAndroidMediaResources(*context); });
        attempt([&] { runtime::ShutdownPendingIntents(vm, *context); });
        if (live) {
            attempt([&] {
                session->RunTeardownCleanup([&] {
                    vm.RunWithExecutionDeadline(session->CleanupDeadlineNs(), [&] {
                        vm.ReleaseGuestNativeResources(true);
                        if (context->native_activity) context->native_activity->Release();
                    });
                });
            });
        }
        attempt([&] { session->Stop(runtime::GuestFinalizationPolicy::forbidden); });
        context->foreground_activity = runtime::dexvm::VmObjectRef{};
        if (failure) std::rethrow_exception(failure);
    }

    void BindDiagnostics() {
        if (!diagnostics) return;
        diagnostics->SetNativeMethodResolver([this](const std::uint64_t id) {
            try {
                const auto& method =
                    bridge->Linker().Method(runtime::dexvm::VmMethodId(static_cast<std::uint32_t>(id)));
                const auto& owner = bridge->Linker().Class(method.owner);
                return owner.descriptor + "." + method.name + method.descriptor;
            } catch (...) {
                return std::string{};
            }
        });
        diagnostics->SetDexVmProvider([this]() -> std::optional<runtime::debug::DiagnosticDexVmSnapshot> {
            const auto trace = bridge->Vm().TryTrace(128U);
            const auto stacks = bridge->Vm().TryStackSnapshot();
            const auto threads = bridge->Threads().TrySnapshot();
            if (!trace || !stacks || !threads) return std::nullopt;
            runtime::debug::DiagnosticDexVmSnapshot result;
            result.events.reserve(trace->size());
            for (const auto& event : *trace) {
                result.events.push_back({event.sequence, event.context_token, event.tick, event.dex_pc,
                                         std::string(runtime::dexvm::DexVmTraceKindName(event.kind)),
                                         event.class_descriptor + "." + event.method_name + event.method_descriptor});
            }
            std::unordered_map<std::uint64_t, const runtime::dexvm::DexVmThreadStack*> stack_by_context;
            for (const auto& stack : *stacks) {
                stack_by_context.emplace(stack.context_token, &stack);
            }
            result.threads.reserve(threads->size());
            for (const auto& thread : *threads) {
                runtime::debug::DiagnosticJavaThread diagnostic{thread.id, thread.context_token, thread.name,
                                                                std::string(ThreadStatusName(thread.status)),
                                                                std::string(WaitStateName(thread.wait_state))};
                if (const auto found = stack_by_context.find(thread.context_token); found != stack_by_context.end()) {
                    diagnostic.ticks = found->second->ticks;
                    diagnostic.pending_exception = found->second->pending_exception;
                    diagnostic.frames.reserve(found->second->frames.size());
                    for (const auto& frame : found->second->frames) {
                        diagnostic.frames.push_back(
                            {frame.class_descriptor + "." + frame.method_name + frame.method_descriptor, frame.dex_pc});
                    }
                }
                result.threads.push_back(std::move(diagnostic));
            }
            return result;
        });
        diagnostics->SetMonitorProvider([this]() -> std::optional<std::vector<runtime::debug::DiagnosticMonitor>> {
            const auto monitors = bridge->Vm().Monitors().TrySnapshotAll();
            if (!monitors) return std::nullopt;
            std::vector<runtime::debug::DiagnosticMonitor> result;
            result.reserve(monitors->size());
            for (const auto& monitor : *monitors) {
                result.push_back(
                    {monitor.object, monitor.owner, monitor.recursion, monitor.entry_waiters, monitor.notify_wait_set});
            }
            return result;
        });
        diagnostics->SetPacerProvider([this]() -> std::optional<runtime::debug::DiagnosticPacer> {
            const auto pacer = runtime::TryEglSwapPacerSnapshot(*context);
            if (!pacer) return std::nullopt;
            return runtime::debug::DiagnosticPacer{pacer->attached, pacer->driver_blocked, pacer->shutdown,
                                                   pacer->surface_retired, pacer->generation};
        });
        diagnostics->SetGlesProvider([this]() -> std::optional<std::vector<runtime::debug::DiagnosticGlesEvent>> {
            const auto trace = session->Process().TryGlesTrace(128U);
            if (!trace) return std::nullopt;
            std::vector<runtime::debug::DiagnosticGlesEvent> result;
            result.reserve(trace->size());
            for (const auto& event : *trace) {
                const auto argument = [&event](const char* name) {
                    const auto found = event.arguments.find(name);
                    return found == event.arguments.end() ? 0U : static_cast<std::uint32_t>(std::stoul(found->second));
                };
                result.push_back(
                    {event.call, argument("r0"), argument("r1"), argument("r2"), argument("r3"), event.error});
            }
            return result;
        });
    }

    loader::AndroidManifestFacts manifest;
    loader::ApkNativeLibraryInventory inventory;
    std::optional<loader::AndroidArmAbi> selected_abi;
    std::unique_ptr<loader::ApkSelectedNativeLibraries> selected;
    std::unique_ptr<runtime::AndroidGuestCallSession> session;
    std::unique_ptr<runtime::NativeLibraryLoader> native_libraries;
    std::shared_ptr<runtime::DexVmAndroidContext> context;
    std::unique_ptr<runtime::DexVmGuestBridge> bridge;
    std::unique_ptr<AndroidMainThread> main_thread;
    std::unique_ptr<DexActivityLifecycle> lifecycle;
    AndroidAppProcessHost host;
    std::shared_ptr<runtime::debug::DiagnosticState> diagnostics;
    std::string application_descriptor;
    std::string launcher_descriptor;
    std::string launcher_component_name;
    AndroidAppProcessState state{AndroidAppProcessState::created};
};

std::unique_ptr<AndroidAppProcess> AndroidAppProcess::Create(AndroidAppProcessRequest request) {
    try {
        return std::unique_ptr<AndroidAppProcess>(new AndroidAppProcess(std::make_unique<Impl>(std::move(request))));
    } catch (const AndroidAppProcessError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidAppProcessError("Android app process prepare failed: " + std::string(error.what()));
    }
}

AndroidAppProcess::AndroidAppProcess(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

AndroidAppProcess::~AndroidAppProcess() {
    if (!impl_ || impl_->state == AndroidAppProcessState::stopped) return;
    try {
        static_cast<void>(Stop());
    } catch (...) {
    }
}

void AndroidAppProcess::StartApplication() {
    if (impl_->state != AndroidAppProcessState::dex_vm_ready) {
        Fail("Application startup requires DexVmReady state");
    }
    try {
        impl_->main_thread->BindApplication();
    } catch (...) {
        if (!impl_->bridge->Vm().ExitCode().has_value()) throw;
        static_cast<void>(Stop());
        return;
    }
    impl_->state = AndroidAppProcessState::application_started;
}

LifecycleFrameState AndroidAppProcess::StartLauncherActivity() {
    if (impl_->state == AndroidAppProcessState::stopped && impl_->bridge->Vm().ExitCode().has_value())
        return impl_->lifecycle->State();
    if (impl_->state != AndroidAppProcessState::application_started) {
        Fail("launcher startup requires ApplicationStarted state");
    }
    const auto result = impl_->lifecycle->Start();
    impl_->state = impl_->bridge->Vm().ExitCode().has_value() ? AndroidAppProcessState::stopped
                                                              : AndroidAppProcessState::activity_resumed;
    return result;
}

LifecycleFrameState AndroidAppProcess::Stop(const DexProcessStopReason reason) {
    if (impl_->state == AndroidAppProcessState::stopped) {
        return impl_->lifecycle->State();
    }
    try {
        const auto result = impl_->lifecycle->Stop(reason);
        impl_->state = AndroidAppProcessState::stopped;
        return result;
    } catch (...) {
        if (!impl_->session->Environment().IsThreadAttached(1)) impl_->state = AndroidAppProcessState::stopped;
        throw;
    }
}

AndroidAppProcessState AndroidAppProcess::State() const noexcept {
    return impl_->state;
}

std::optional<loader::AndroidArmAbi> AndroidAppProcess::SelectedAbi() const noexcept {
    return impl_->selected_abi;
}

runtime::AndroidGuestProcess& AndroidAppProcess::NativeProcess() noexcept {
    return impl_->session->Process();
}

runtime::DexVmGuestBridge& AndroidAppProcess::DexVm() noexcept {
    return *impl_->bridge;
}

DexActivityLifecycle& AndroidAppProcess::ActivityLifecycle() noexcept {
    return *impl_->lifecycle;
}

runtime::NativeLibraryLoader* AndroidAppProcess::NativeLibraries() noexcept {
    return impl_->native_libraries.get();
}

const std::shared_ptr<runtime::DexVmAndroidContext>& AndroidAppProcess::Context() const noexcept {
    return impl_->context;
}

}  // namespace ogplay::session
