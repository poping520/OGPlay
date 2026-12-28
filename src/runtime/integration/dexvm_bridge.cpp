#include "runtime/storage/obb/obb_mount_manager.h"
#include "runtime/integration/dexvm_android/rom_window.h"
#include "ogplay/runtime/raster/bitmap.h"
#include "ogplay/runtime/integration/native_activity_runtime.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/debug/stall_diagnostics.h"

#include "ogplay/base/perf_counters.h"
#include "ogplay/base/text.h"
#include "ogplay/hal/clock.h"
#include "ogplay/runtime/jni/jni_utf.h"
#include "ogplay/runtime/dexvm/reflection.h"
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/dexvm/class_name_codec.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "dexvm_android/shared.h"
#include "dexvm_android/rom_activity.h"
#include "dexvm_android/rom_input.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/runtime/jni_guest/jni_guest_static_calls.h"
#include "ogplay/runtime/jni/jni_invocation.h"
#include "ogplay/runtime/jni/jni_field_store.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "ogplay/runtime/integration/apk_assets.h"

namespace ogplay::runtime {
namespace {

// Java ProcessManager and Posix waitpid/kill share the native virtual
// process kernel; Java threads use the application descriptor table.
void BindVirtualProcessServices(dexvm::CoreIntrinsicServices& services, AndroidGuestProcess& process,
                                const std::shared_ptr<DexVmAndroidContext>& android_context) {
    constexpr std::int32_t kEnoent = 2;
    auto& kernel = process.VirtualProcesses();
    if (android_context && !android_context->package_name.empty())
        kernel.SetApplicationName(android_context->package_name);
    services.spawn_process =
        [&process, &kernel](const std::vector<std::string>& command,
                            const std::optional<std::vector<std::string>>& environment,
                            const std::optional<std::string>& working_directory, const bool redirect_error_stream,
                            dexvm::CoreIntrinsicServices::SpawnedProcess& spawned) -> std::int32_t {
        std::vector<std::string> variables;
        if (environment) {
            variables = *environment;
        } else {
            for (const auto& entry : process.ProcessEnvironmentEntries())
                variables.push_back(entry.name + "=" + entry.value);
        }
        std::string search_path(kVirtualDefaultPath);
        for (const auto& variable : variables)
            if (variable.starts_with("PATH=")) search_path = variable.substr(5);
        const auto path = kernel.ResolveExecutable(command.front(), search_path);
        if (!path) return -kEnoent;
        auto& vfs = kernel.Vfs();
        const auto directory = working_directory.value_or(vfs.WorkingDirectory().value_or("/"));
        std::vector<std::int32_t> opened;
        const auto close_all = [&vfs](const std::vector<std::int32_t>& descriptors) {
            for (const auto descriptor : descriptors) {
                try {
                    vfs.Close(descriptor);
                } catch (const VfsError&) {
                }
            }
        };
        try {
            const auto input = vfs.CreatePipe();
            opened.insert(opened.end(), {input.read_descriptor, input.write_descriptor});
            const auto output = vfs.CreatePipe();
            opened.insert(opened.end(), {output.read_descriptor, output.write_descriptor});
            const auto errors = vfs.CreatePipe();
            opened.insert(opened.end(), {errors.read_descriptor, errors.write_descriptor});
            const auto pid = kernel.Spawn(
                kernel.ApplicationPid(), kVfsApplicationDescriptorTable, *path, command, std::move(variables),
                directory, [&] {
                    vfs.DuplicateTo(input.read_descriptor, 0);
                    vfs.DuplicateTo(output.write_descriptor, 1);
                    vfs.DuplicateTo(redirect_error_stream ? output.write_descriptor : errors.write_descriptor, 2);
                    for (const auto descriptor : opened)
                        vfs.Close(descriptor);
                });
            close_all({input.read_descriptor, output.write_descriptor, errors.write_descriptor});
            spawned = {pid, output.read_descriptor, input.write_descriptor, errors.read_descriptor};
            return pid;
        } catch (const VirtualProcessError& error) {
            close_all(opened);
            return -error.ErrorNumber();
        } catch (const VfsError& error) {
            close_all(opened);
            return -error.ErrorNumber();
        }
    };
    services.wait_process = [&kernel](const std::int32_t pid, const bool no_hang, std::int32_t& status) {
        try {
            const auto result = kernel.Wait(kernel.ApplicationPid(), pid > 0 ? pid : -1, no_hang);
            status = result.status;
            return result.pid;
        } catch (const VirtualProcessError& error) {
            return -error.ErrorNumber();
        }
    };
    services.kill_process = [&kernel](const std::int32_t pid, const std::int32_t signal) {
        try {
            kernel.Kill(pid, signal);
            return 0;
        } catch (const VirtualProcessError& error) {
            return -error.ErrorNumber();
        }
    };
}

}  // namespace

namespace {

constexpr std::uint64_t kRootThreadId = kGuestMainThreadId;
// API 19 Bionic stores pthread mutex owners in the high 16 bits of the mutex
// word and compares that value with pthread_internal_t::tid. Java threads take
// their TIDs from this reserved range, which clone(2) never hands out.
constexpr std::uint64_t kDexVmProcessThreadBase = kDexVmThreadIdBegin;
constexpr std::uint64_t kDexVmProcessThreadEnd = kDexVmThreadIdEnd;
// The final process slot is reserved for the OpenSL callback worker.
constexpr std::uint32_t kDexVmNativeContextSlots = kDexVmThreadMaximum - 1U;

namespace dx = ogplay::runtime::dexvm;

[[nodiscard]] std::string IndentDiagnostic(const std::string_view text, const std::string_view indent) {
    std::string result{indent};
    for (const char character : text) {
        result += character;
        if (character == '\n') result += indent;
    }
    return result;
}

struct DescriptorWalk final {
    const std::string& descriptor;
    std::size_t index{1};  // past '('

    [[nodiscard]] bool Done() const { return descriptor[index] == ')'; }

    [[nodiscard]] char Next() {
        const char shorty = descriptor[index];
        if (shorty == 'L' || shorty == '[') {
            while (descriptor[index] == '[')
                ++index;
            if (descriptor[index] == 'L') {
                index = descriptor.find(';', index) + 1;
            } else {
                ++index;
            }
            return 'L';
        }
        ++index;
        return shorty;
    }
};

[[nodiscard]] char ReturnShorty(const std::string& descriptor) {
    const auto close = descriptor.find(')');
    const char first = descriptor[close + 1];
    return (first == '[') ? 'L' : first;
}

void BindPlatformCoreHandlers(std::vector<dx::IntrinsicClassDecl>& catalog,
                              const std::shared_ptr<DexVmAndroidContext>& android_context) {
    struct Binding final {
        std::string_view owner;
        std::string_view name;
        std::string_view descriptor;
        dx::IntrinsicHandler implementation;
    };

    const Binding bindings[] = {
        {"Ljava/lang/Runtime;", "nativeExit", "(I)V",
         android_intrinsics::PlatformRuntimeNativeExitHandler(android_context)},
    };
    for (const auto& binding : bindings) {
        bool found = false;
        for (auto& declaration : catalog) {
            if (declaration.descriptor != binding.owner) continue;
            for (auto& method : declaration.methods) {
                if (method.name == binding.name && method.descriptor == binding.descriptor) {
                    method.implementation = binding.implementation;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            throw DexVmBridgeError("platform core handler target is not declared: " + std::string(binding.owner) + "." +
                                   std::string(binding.name) + std::string(binding.descriptor));
        }
    }
}

}  // namespace

std::vector<dx::IntrinsicClassDecl> BoundCoreIntrinsicCatalog(const std::shared_ptr<DexVmAndroidContext>& context,
                                                              const std::uint32_t cpu_cores) {
    auto services = AndroidCoreIntrinsicServices(context);
    services.cpu_cores = cpu_cores;
    auto catalog = dx::CoreIntrinsicCatalog(std::move(services));
    BindPlatformCoreHandlers(catalog, context);
    return catalog;
}

void VisitAndroidSessionRoots(const DexVmAndroidContext& context, const dx::VmRootVisitor& visit) {
    const auto root = [&](const dx::VmObjectRef ref) {
        if (ref.IsValid()) visit(ref);
    };
    root(context.application);
    root(context.application_base_context);
    for (const auto& [receiver, filter] : context.local_broadcast_filters) {
        root(receiver);
        root(filter);
    }
    for (const auto& item : context.local_serial_broadcasts) {
        for (const auto ref : {item.intent, item.result_to, item.data, item.extras, item.waiting})
            root(ref);
        for (const auto& target : item.targets)
            root(target.receiver);
    }
    for (const auto& [_, intent] : context.local_sticky_broadcasts)
        root(intent);
    for (const auto& [_, holder] : context.local_provider_holders)
        root(holder);
    for (const auto& observer : context.local_content_observers)
        root(observer.transport);
    for (const auto& [_, service] : context.rom_services) {
        for (const auto ref : {service.thread, service.token, service.component, service.bind_intent, service.binder})
            root(ref);
        for (const auto& connection : service.connections)
            root(connection.dispatcher);
    }
    for (const auto& [name, binding] : context.google_play_bindings) {
        root(binding.binder);
        for (const auto dispatcher : binding.connections)
            root(dispatcher);
    }
    for (const auto& [key, receiver] : context.location_registrations.receivers) {
        root(key.second);
        root(receiver.target);
        for (const auto& [_, request] : receiver.requests)
            root(request);
    }
    for (const auto& [binder, listener] : context.location_registrations.gps_listeners) {
        root(binder);
        root(listener);
    }
    for (const auto& fence : context.location_registrations.geofences) {
        root(fence.fence);
        root(fence.intent);
        root(fence.sender);
    }
    const auto& state = context.device_state;
    for (const auto& watcher : state.display.watchers) {
        root(watcher.binder);
        root(watcher.callback);
    }
    for (const auto& [callback, _] : context.telephony_listeners)
        root(callback);
    for (const auto listener : state.telephony.call_listeners)
        root(listener);
    for (const auto& entry : state.audio.focus) {
        root(entry.token);
        root(entry.dispatcher);
    }
    for (const auto& entry : state.audio.media_button_receivers) {
        root(entry.operation);
        root(entry.target);
        root(entry.component);
        root(entry.token);
        root(entry.remote_control_client);
    }
    for (const auto& mutes : state.audio.client_mutes)
        for (const auto& [token, _] : mutes)
            root(token);
    root(state.audio.mode_token);
    root(state.audio.volume_control_token);
    for (const auto observer : state.audio.route_observers)
        root(observer);
    for (const auto client : state.audio.media_router_clients)
        root(client);
    for (const auto token : state.power.wake_locks)
        root(token);
    for (const auto token : state.network.wifi_locks)
        root(token);
    for (const auto token : state.network.multicast_locks)
        root(token);
    for (const auto client : state.accessibility.clients)
        root(client);
    for (const auto& [window, connection] : state.accessibility.connections) {
        root(window);
        root(connection);
    }
    for (const auto& [observer, _] : state.sync_observers)
        root(observer);
    for (const auto listener : state.mount_listeners)
        root(listener);
    for (const auto token : state.uri_permission_owners)
        root(token);
    root(state.primary_clip);
    for (const auto listener : state.clipboard_listeners)
        root(listener);
    for (const auto& [_, notification] : state.notifications)
        root(notification);
    for (const auto& [_, queue] : context.java_sensor_queues) {
        root(queue.receiver);
        root(queue.scratch);
    }
    for (const auto& operation : context.alarm_operations)
        root(operation.token);
    for (const auto& toast : context.toasts)
        root(toast.callback);
    android_intrinsics::VisitRomActivityRoots(context, root);
    android_intrinsics::VisitRomInputRoots(context, root);
    if (context.rom_windows) {
        root(context.rom_windows->session);
        for (const auto& [_, client] : context.rom_windows->clients) {
            root(client.binder);
            root(client.attrs);
        }
        for (const auto& [_, surface] : context.rom_windows->surfaces)
            root(surface.locked_canvas);
    }
    for (const auto& [_, service] : context.local_binder_services)
        root(service);
    for (const auto& [client_token, client] : context.app_ops.clients) {
        root(client_token);
        root(client.token);
    }
    for (const auto& watch : context.app_ops.watches) {
        root(watch.binder);
        root(watch.callback);
    }
    for (const auto& [_, restrictions] : context.application_restrictions)
        root(restrictions);
    for (const auto& [_, value] : context.singletons)
        root(value);
    for (const auto& [_, value] : context.bitmap_lock_roots)
        root(value);
    {
        std::scoped_lock lock(context.scheduler_mutex);
        root(context.main_looper);
        for (const auto& work : context.scheduled_work) {
            root(work.looper);
            root(work.owner);
            root(work.target);
            root(work.payload);
            root(work.token);
        }
    }
}

void RegisterAndroidOwnerAttachedStateTable(dx::Interpreter& vm, const std::shared_ptr<DexVmAndroidContext>& context) {
    if (context == nullptr) return;
    vm.RegisterIntrinsicStateTable({"android.owner-attached",
                                    [context](dx::VmObjectRef owner, const dx::VmRootVisitor& visit) {
                                        if (const auto found = context->broadcast_receivers.find(owner.Value());
                                            found != context->broadcast_receivers.end())
                                            for (const auto receiver : found->second)
                                                visit(dx::VmObjectRef{receiver});
                                    },
                                    [context](dx::VmObjectRef owner) {
                                        const auto key = owner.Value();
                                        context->broadcast_receivers.erase(key);
                                        context->bitmaps.erase(key);
                                    },
                                    {}});
}

class DexVmGuestBridge::Impl final {
public:
    AndroidGuestCallSession* session{};
    base::CapabilityLedger* ledger{};
    base::Logger* logger{};
    DexVmBridgeConfig config;
    std::shared_ptr<DexVmAndroidContext> android_context;
    bool owns_process_memory_reader{};

    dx::DexClassLinker linker;
    std::unique_ptr<dx::JavaObjectModel> model;
    std::unique_ptr<DexVmIoVfsAdapter> io_file_system;
    std::unique_ptr<dx::Interpreter> vm;
    // Declared after vm so destruction stops every guest Java thread before
    // the interpreter and object model go away.
    std::unique_ptr<dx::VmThreadRuntime> threads;

    std::unordered_map<std::uint32_t, JniObjectIdentity> class_identities;
    std::unordered_map<std::uint64_t, dx::DexClassId> native_class_ids;
    std::unordered_map<std::uint32_t, dx::VmFieldId> field_identities;
    std::unordered_map<std::uint32_t, dx::VmMethodId> jni_to_vm_methods;
    std::unordered_map<std::uint32_t, JniMethodId> vm_to_jni_methods;
    std::set<std::pair<std::uint32_t, std::uint64_t>> dispatch_warnings;
    std::unordered_map<std::uint32_t, JniReference> class_global_refs;
    std::unordered_set<std::uint32_t> registering_classes;
    mutable std::mutex thread_contexts_mutex;
    std::mutex native_preparation_mutex;
    std::unordered_map<std::uint64_t, std::uint64_t> token_to_process_thread{{1, kRootThreadId}};
    std::unordered_map<std::uint64_t, std::uint64_t> process_thread_to_token{{kRootThreadId, 1}};
    std::unordered_map<std::uint64_t, std::uint32_t> process_thread_slots;
    // Identity of Java threads: a TID is assigned on first query (gettid/myTid)
    // without preparing native resources, and kept when a native context follows.
    std::unordered_map<std::uint64_t, std::uint64_t> token_to_tid{{1, kRootThreadId}};
    std::unordered_map<std::uint64_t, std::uint64_t> tid_to_token{{kRootThreadId, 1}};
    std::unordered_set<std::uint64_t> java_thread_tokens;
    std::unordered_map<std::uint64_t, dx::InterpreterExecutionContext> native_attachments;

    DexVmGuestBridge* owner{};
    std::unordered_map<std::uint64_t, memory::GuestAddress> asset_managers;

    memory::GuestAddress AssetManagerObject(dx::VmObjectRef object) {
        if (!object.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "assetManager is null"};
        if (linker.Class(model->ObjectClass(object)).descriptor != "Landroid/content/res/AssetManager;")
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "object is not an AssetManager"};
        if (!android_context)
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "AssetManager context is missing"};
        const auto source = ResolveResourceAssetManager(*vm, *android_context, object);
        const auto identity = model->ToIdentity(object).value;
        if (const auto found = asset_managers.find(identity); found != asset_managers.end()) return found->second;
        const auto manager = session->Process().RegisterAssetManager(source);
        try {
            asset_managers.emplace(identity, manager);
        } catch (...) {
            session->Process().UnregisterAssetManager(manager);
            throw;
        }
        return manager;
    }

    memory::GuestAddress AssetManagerFromJava(std::uint64_t thread, memory::GuestAddress env,
                                              AssetManagerJavaReference reference) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        if (!NativeEnvironment(thread, env) || session->Environment().ExceptionCheck(thread))
            return memory::GuestAddress{};
        try {
            return AssetManagerObject(FromReference(JniReference{reference.token}, thread));
        } catch (const dx::VmJavaThrow& error) {
            static_cast<void>(NativeApiException(thread, error));
        } catch (const std::exception& error) {
            static_cast<void>(
                NativeApiException(thread, dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", error.what()}));
        }
        return memory::GuestAddress{};
    }

    memory::GuestAddress SurfaceFromJava(std::uint64_t thread, memory::GuestAddress env,
                                         SurfaceJavaReference reference) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        if (!NativeEnvironment(thread, env) || session->Environment().ExceptionCheck(thread) || !android_context)
            return memory::GuestAddress{};
        try {
            const auto object = FromReference(JniReference{reference.token}, thread);
            if (!object.IsValid() || linker.Class(model->ObjectClass(object)).descriptor != "Landroid/view/Surface;")
                return memory::GuestAddress{};
            const auto window = android_intrinsics::ResolveRomSurfaceWindow(*vm, android_context, object);
            if (window) return session->Process().AcquireSurfaceWindow(*window);
        } catch (const dx::VmJavaThrow& error) {
            static_cast<void>(NativeApiException(thread, error));
        } catch (const std::exception& error) {
            static_cast<void>(
                NativeApiException(thread, dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", error.what()}));
        }
        return memory::GuestAddress{};
    }

    bool NativeEnvironment(std::uint64_t thread, memory::GuestAddress env) const {
        return env == session->GuestEnvironment() && session->Environment().IsThreadAttached(thread);
    }

    std::pair<dx::VmObjectRef, DexVmAndroidContext::BitmapState*>
    BitmapObject(std::uint64_t thread, BitmapJavaReference input, bool allow_recycled = false) {
        dx::VmObjectRef object;
        try {
            object = FromReference(JniReference{input.token}, thread);
        } catch (const DexVmBridgeError&) {
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "invalid JNI bitmap reference"};
        }
        const auto found = android_context->bitmaps.find(object.Value());
        if (found == android_context->bitmaps.end() || !found->second.pixels)
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "object is not a backed Bitmap"};
        if (found->second.recycled && !allow_recycled)
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "bitmap is recycled"};
        return {object, &found->second};
    }

    std::int32_t NativeApiException(std::uint64_t thread, const dx::VmJavaThrow& error) {
        const auto execution = ContextForJniThread(thread);
        const auto type = linker.ResolveDescriptor(error.descriptor);
        const auto initialized = vm->EnsureClassInitialized(execution, type);
        if (initialized.exception.IsValid()) {
            session->Environment().Throw(thread, PublishLocal(initialized.exception, thread));
            return -2;
        }
        const auto exception = model->NewInstance(type, linker.Class(type).instance_slots);
        const auto roots = vm->ProtectReferences(std::array{exception});
        const auto message = vm->NewStringUtf8(error.message);
        const auto message_root = vm->ProtectReferences(std::array{message});
        const auto constructor = linker.FindDirectMethod(type, "<init>", "(Ljava/lang/String;)V");
        if (!constructor) throw DexVmBridgeError("NDK exception constructor is missing");
        const auto result =
            vm->Call(execution, *constructor, std::array{dx::VmValue::Ref(exception), dx::VmValue::Ref(message)});
        session->Environment().Throw(thread,
                                     PublishLocal(result.exception.IsValid() ? result.exception : exception, thread));
        return -2;
    }

    std::int32_t BitmapInfo(std::uint64_t thread, memory::GuestAddress env, BitmapJavaReference input,
                            AndroidBitmapInfo& info) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        if (!NativeEnvironment(thread, env)) return -1;
        if (session->Environment().ExceptionCheck(thread)) return -2;
        try {
            const auto [object, state] = BitmapObject(thread, input);
            info = {static_cast<std::uint32_t>(state->width), static_cast<std::uint32_t>(state->height),
                    state->pixels->Stride(), state->pixels->Format(), 0};
            return 0;
        } catch (const dx::VmJavaThrow& error) {
            return NativeApiException(thread, error);
        }
    }

    std::int32_t BitmapLock(std::uint64_t thread, memory::GuestAddress env, BitmapJavaReference input,
                            memory::GuestAddress& address) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        if (!NativeEnvironment(thread, env)) return -1;
        if (session->Environment().ExceptionCheck(thread)) return -2;
        try {
            const auto [object, state] = BitmapObject(thread, input);
            android_context->bitmap_lock_roots.emplace(object.Value(), object);
            try {
                address = state->pixels->Lock();
            } catch (...) {
                if (state->pixels->Locks() == 0) android_context->bitmap_lock_roots.erase(object.Value());
                throw;
            }
            return 0;
        } catch (const std::bad_alloc&) {
            return -3;
        } catch (const dx::VmJavaThrow& error) {
            return NativeApiException(thread, error);
        }
    }

    std::int32_t BitmapUnlock(std::uint64_t thread, memory::GuestAddress env, BitmapJavaReference input) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        if (!NativeEnvironment(thread, env)) return -1;
        if (session->Environment().ExceptionCheck(thread)) return -2;
        try {
            const auto [object, state] = BitmapObject(thread, input, true);
            if (state->pixels->Locks() == 0)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "bitmap has no pixel lock"};
            state->pixels->Unlock();
            if (state->pixels->Locks() == 0) android_context->bitmap_lock_roots.erase(object.Value());
            return 0;
        } catch (const std::bad_alloc&) {
            return -3;
        } catch (const dx::VmJavaThrow& error) {
            return NativeApiException(thread, error);
        }
    }

    [[nodiscard]] JniObjectIdentity JniClassIdentity(const dx::DexClassId java_class) {
        const auto& linked = linker.Class(java_class);
        if (linked.is_array || dx::ClassNameCodec::IsPrimitive(linked.descriptor)) {
            return model->ToIdentity(model->ClassObject(java_class));
        }
        // Value transport needs the stable class identity, not a fresh scan of
        // every method and field on each object-array store. JNI resolution
        // still publishes newly materialized members via RegisterClassForNative.
        if (const auto found = class_identities.find(java_class.Value()); found != class_identities.end())
            return found->second;
        return RegisterClassForNative(java_class);
    }

    [[nodiscard]] dx::DexClassId DexClassIdentity(const JniObjectIdentity identity) const {
        if (const auto type = ClassForJniIdentity(identity)) return *type;
        throw DexVmBridgeError("JNI class identity is not published in DexVM");
    }

    [[nodiscard]] std::optional<dx::DexClassId> ClassForJniIdentity(const JniObjectIdentity identity) const {
        if (identity.domain == JniObjectDomain::host) {
            const auto found = native_class_ids.find(identity.value);
            if (found != native_class_ids.end()) return found->second;
        } else {
            const auto ref = model->FindIdentity(identity);
            if (ref.IsValid() && model->Kind(ref) == dx::VmObjectKind::class_object) {
                const auto type = model->ClassOfClassObject(ref);
                const auto& linked = linker.ClassHeader(type);
                if (linked.is_array || dx::ClassNameCodec::IsPrimitive(linked.descriptor)) return type;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<bool> JniAssignable(JniObjectIdentity target, JniObjectIdentity source) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        const auto target_class = ClassForJniIdentity(target);
        const auto source_class = ClassForJniIdentity(source);
        if (!target_class || !source_class) return std::nullopt;
        return linker.IsAssignable(*target_class, *source_class);
    }

    [[nodiscard]] std::optional<JniExternalClassInfo> DescribeJniArrayClass(JniObjectIdentity identity) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        const auto type = ClassForJniIdentity(identity);
        if (!type) return std::nullopt;
        const auto& linked = linker.Class(*type);
        JniExternalClassInfo info{.name = linked.descriptor, .superclass = {}, .interfaces = {}};
        if (!linked.is_array) return info;
        if (linked.super) info.superclass = JniClassIdentity(*linked.super);
        for (const auto descriptor : {"Ljava/lang/Cloneable;", "Ljava/io/Serializable;"}) {
            info.interfaces.push_back(JniClassIdentity(linker.ResolveDescriptor(descriptor)));
        }
        return info;
    }

    [[nodiscard]] std::optional<JniMethodId> FindJniArrayMethod(JniObjectIdentity identity, const std::string& name,
                                                                const std::string& descriptor, bool is_static) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        const auto type = DexClassIdentity(identity);
        std::optional<dx::VmMethodId> method;
        if (is_static) {
            method = linker.FindDirectMethod(type, name, descriptor);
        } else if (const auto index = linker.FindVtableIndex(type, name, descriptor)) {
            // Dalvik Jni.cpp:1627-1651 and oo/Array.cpp:354-373: arrays share Object's vtable.
            method = linker.Class(type).vtable[*index];
        }
        if (!method || linker.Method(*method).is_static != is_static) return std::nullopt;
        const auto owner = RegisterClassForNative(linker.Method(*method).owner);
        return session->Classes().GetMethodId(owner, name, descriptor, is_static);
    }

    [[nodiscard]] dx::DexClassId ObjectClassIdentity(const JniObjectIdentity identity) const {
        try {
            return DexClassIdentity(session->Objects().ClassOf(identity));
        } catch (const JniGuestBindingError&) {
            return dx::DexClassId(0);
        }
    }

    [[nodiscard]] std::pair<dx::DexClassId, dx::DexClassId>
    ObjectArrayClassIdentity(const JniObjectIdentity element_identity) {
        const auto element_class = DexClassIdentity(element_identity);
        const auto array_class = linker.ArrayClass(element_class);
        return {array_class, element_class};
    }

    [[nodiscard]] dx::VmObjectRef MonitorObject(const JniObjectIdentity identity) {
        for (const auto& [raw_class, registered] : class_identities) {
            if (registered == identity) {
                return model->ClassObject(dx::DexClassId(raw_class));
            }
        }
        return model->FromIdentity(identity);
    }

    // ---- reference conversion ------------------------------------------

    [[nodiscard]] JniReference PublishLocal(const dx::VmObjectRef ref, const std::uint64_t thread = kRootThreadId) {
        if (!ref.IsValid()) return JniReference{};
        const auto identity = model->Kind(ref) == dx::VmObjectKind::class_object
                                  ? JniClassIdentity(model->ClassOfClassObject(ref))
                                  : model->ToIdentity(ref);
        const auto java_class = model->ObjectClass(ref);
        if (java_class.IsValid()) {
            const auto class_identity = JniClassIdentity(java_class);
            session->Objects().EnsureRegistered(identity, class_identity);
        }
        return session->Environment().PublishLocalObject(thread, identity);
    }

    [[nodiscard]] std::uint64_t SignalThread(const std::uint64_t token) {
        const std::scoped_lock lock(thread_contexts_mutex);
        const auto found = token_to_process_thread.find(token);
        return found == token_to_process_thread.end() ? 0U : found->second;
    }

    void DeliverSignals(const std::uint64_t token) {
        const auto thread = SignalThread(token);
        if (thread == 0U) return;
        auto& execution_lock = vm->ExecutionLock();
        const auto depth = execution_lock.ReleaseForBlocking(false);
        try {
            session->Process().DeliverSignals(thread, token);
        } catch (const A32GuestCallCancelled&) {
            execution_lock.ReacquireAfterBlocking(depth, false);
            if (native_attachments.contains(thread)) throw;
            throw dx::DexVmError(dx::DexVmErrorReason::thread_stopped, "guest signal handler cancelled for teardown");
        } catch (const A32GuestCallExit&) {
            execution_lock.ReacquireAfterBlocking(depth, false);
            if (const auto code = session->NativeExitCode()) vm->Exit(*code);
            throw;
        } catch (...) {
            execution_lock.ReacquireAfterBlocking(depth, false);
            throw;
        }
        execution_lock.ReacquireAfterBlocking(depth, false);
    }

    [[nodiscard]] std::uint64_t ThreadIdForTokenLocked(const std::uint64_t token) {
        if (const auto found = token_to_process_thread.find(token); found != token_to_process_thread.end())
            return found->second;
        if (const auto found = token_to_tid.find(token); found != token_to_tid.end()) return found->second;
        if (!java_thread_tokens.contains(token))
            throw DexVmBridgeError("DexVM execution context has no guest thread identity");
        for (auto tid = kDexVmProcessThreadBase; tid < kDexVmProcessThreadEnd; ++tid) {
            if (tid_to_token.contains(tid) || process_thread_to_token.contains(tid)) continue;
            token_to_tid.emplace(token, tid);
            tid_to_token.emplace(tid, token);
            session->Process().ThreadState().Register(tid);
            return tid;
        }
        throw DexVmBridgeError("DexVM guest thread identity range is exhausted");
    }

    // Guest TID of a VM execution context; allocates no CPU, TLS, stack or JNI attachment.
    [[nodiscard]] std::uint64_t ThreadIdForToken(const std::uint64_t token) {
        const std::scoped_lock lock(thread_contexts_mutex);
        return ThreadIdForTokenLocked(token);
    }

    // Host-driven contexts without a guest identity have no CPU-time account.
    [[nodiscard]] std::optional<std::uint64_t> TryThreadIdForToken(const std::uint64_t token) {
        const std::scoped_lock lock(thread_contexts_mutex);
        if (!token_to_process_thread.contains(token) && !token_to_tid.contains(token) &&
            !java_thread_tokens.contains(token))
            return std::nullopt;
        return ThreadIdForTokenLocked(token);
    }

    [[nodiscard]] std::uint64_t ProcessThreadForToken(const std::uint64_t token) {
        {
            const std::scoped_lock lock(thread_contexts_mutex);
            if (const auto found = token_to_process_thread.find(token); found != token_to_process_thread.end())
                return found->second;
            if (!java_thread_tokens.contains(token))
                throw DexVmBridgeError("DexVM execution context has no native thread context");
        }
        // Java-only workers consume no native CPU/TLS slots. Allocate on their
        // first native operation, outside the VM lock (JNI attach/detach may
        // hold JavaVM/monitor locks and reenter the interpreter).
        auto& execution_lock = vm->ExecutionLock();
        const auto depth = execution_lock.ReleaseForBlocking();
        try {
            std::unique_lock preparing(native_preparation_mutex);
            std::optional<std::uint64_t> existing;
            {
                const std::scoped_lock lock(thread_contexts_mutex);
                if (const auto found = token_to_process_thread.find(token); found != token_to_process_thread.end())
                    existing = found->second;
                else if (!java_thread_tokens.contains(token))
                    throw DexVmBridgeError("DexVM execution context retired before native preparation");
            }
            if (existing) {
                preparing.unlock();
                execution_lock.ReacquireAfterBlocking(depth);
                return *existing;
            }
            std::uint32_t slot = kDexVmNativeContextSlots;
            std::uint64_t process_thread{};
            {
                const std::scoped_lock lock(thread_contexts_mutex);
                for (std::uint32_t candidate = 0; candidate < kDexVmNativeContextSlots; ++candidate) {
                    const auto used =
                        std::find_if(process_thread_slots.begin(), process_thread_slots.end(),
                                     [candidate](const auto& entry) { return entry.second == candidate; });
                    if (used == process_thread_slots.end()) {
                        slot = candidate;
                        break;
                    }
                }
                if (slot == kDexVmNativeContextSlots) {
                    throw DexVmBridgeError("DexVM native thread context pool is exhausted");
                }
                process_thread = ThreadIdForTokenLocked(token);
                process_thread_slots.emplace(process_thread, slot);
            }
            try {
                session->PrepareDexVmThread(process_thread, slot);
                const std::scoped_lock lock(thread_contexts_mutex);
                token_to_process_thread.emplace(token, process_thread);
                process_thread_to_token.emplace(process_thread, token);
            } catch (...) {
                const std::scoped_lock lock(thread_contexts_mutex);
                process_thread_slots.erase(process_thread);
                throw;
            }
            preparing.unlock();
            execution_lock.ReacquireAfterBlocking(depth);
            return process_thread;
        } catch (...) {
            execution_lock.ReacquireAfterBlocking(depth);
            throw;
        }
    }

    [[nodiscard]] dx::InterpreterExecutionContext ContextForJniThread(const std::uint64_t thread) {
        std::uint64_t token{};
        {
            const std::scoped_lock lock(thread_contexts_mutex);
            const auto found = process_thread_to_token.find(thread);
            if (found != process_thread_to_token.end()) token = found->second;
        }
        if (token == 0) {
            if (!session->Environment().IsThreadAttached(thread))
                throw DexVmBridgeError("Java invocation requires an attached JNI thread");
            if (native_attachments.size() >= 64) throw DexVmBridgeError("native JNI execution context limit exceeded");
            const auto context = vm->CreateExecutionContext();
            token = context.Token();
            try {
                threads->RegisterNativeContext(context, session->Environment().IsDaemonThread(thread),
                                               session->Environment().AttachedThreadName(thread));
            } catch (...) {
                vm->DiscardExecutionContext(context);
                throw;
            }
            const std::scoped_lock lock(thread_contexts_mutex);
            native_attachments.emplace(thread, context);
            process_thread_to_token.emplace(thread, token);
            token_to_process_thread.emplace(token, thread);
        }
        return vm->ExecutionContext(token);
    }

    [[nodiscard]] dx::VmObjectRef FromReference(const JniReference reference, const std::uint64_t thread) {
        if (reference.IsNull()) return dx::VmObjectRef{};
        const auto identity = session->Environment().ResolveObjectForHle(thread, reference);
        if (!identity.has_value()) {
            throw DexVmBridgeError("dexvm bridge cannot resolve a JNI reference");
        }
        if (const auto represented = ClassForJniIdentity(*identity); represented.has_value()) {
            return model->ClassObject(*represented);
        }
        return model->FromIdentity(*identity);
    }

    // ---- inbound (native -> interpreter) --------------------------------

    [[nodiscard]] std::optional<dx::VmFieldId> DexField(const JniResolvedField& field) const {
        const auto found = field_identities.find(field.id.Value());
        return found == field_identities.end() ? std::nullopt : std::optional<dx::VmFieldId>{found->second};
    }

    [[nodiscard]] std::optional<bool> EnsureJniClassInitialized(const JniObjectIdentity identity,
                                                                const std::uint64_t thread) {
        const auto java_class = ClassForJniIdentity(identity);
        if (!java_class.has_value()) return std::nullopt;
        if (linker.Class(*java_class).is_array) return true;
        const auto outcome = vm->EnsureClassInitialized(ContextForJniThread(thread), *java_class);
        if (!outcome.exception.IsValid()) return true;
        session->Environment().Throw(thread, PublishLocal(outcome.exception, thread));
        return false;
    }

    [[nodiscard]] JniReference AllocJniObject(std::uint64_t thread, JniReference class_ref) {
        const auto identity = session->Environment().ResolveObjectForHle(thread, class_ref);
        if (!identity) throw DexVmBridgeError("AllocObject requires a class reference");
        const auto type = ClassForJniIdentity(*identity);
        if (!type) throw DexVmBridgeError("AllocObject reference is not a VM class");
        JniReference reference;
        vm->RunInExecutionContext(ContextForJniThread(thread), [&] {
            const auto outcome = vm->AllocateJniObject(*type);
            const auto root = vm->ProtectReferences(std::array{outcome.exception, outcome.value.ref});
            if (outcome.exception.IsValid()) {
                session->Environment().Throw(thread, PublishLocal(outcome.exception, thread));
                return;
            }
            try {
                reference = PublishLocal(outcome.value.ref, thread);
            } catch (...) {
                // The zeroed object owns no native peers. Unpublished VM
                // storage is left unrooted for the ordinary collector.
                try {
                    session->Objects().Forget(model->ToIdentity(outcome.value.ref));
                } catch (const JniGuestBindingError&) {
                    // Registration itself may have failed before publication.
                }
                throw;
            }
        });
        return reference;
    }

    [[nodiscard]] JniValue ReadFieldSlots(const dx::LinkedField& field, const std::span<const dx::Slot> slots,
                                          const std::uint64_t thread) {
        if (field.slot + (field.is_wide ? 2U : 1U) > slots.size()) {
            throw DexVmBridgeError("DexVM JNI field slot is out of range: " + linker.Class(field.owner).descriptor +
                                   "." + field.name + field.descriptor + " slot=" + std::to_string(field.slot) +
                                   " slots=" + std::to_string(slots.size()));
        }
        if (field.is_ref) {
            return JniValue{PublishLocal(dx::VmObjectRef(slots[field.slot].bits), thread)};
        }
        if (field.is_wide) {
            dx::VmValue value;
            value.kind = dx::VmValue::Kind::wide;
            value.wide = static_cast<std::uint64_t>(slots[field.slot].bits) |
                         (static_cast<std::uint64_t>(slots[field.slot + 1U].bits) << 32U);
            return FromVmValue(value, field.descriptor.front(), thread);
        }
        return FromVmValue(dx::VmValue::Int(static_cast<std::int32_t>(slots[field.slot].bits)),
                           field.descriptor.front(), thread);
    }

    void WriteFieldSlots(const dx::LinkedField& field, const std::span<dx::Slot> slots, const JniValue& value,
                         const std::uint64_t thread) {
        if (field.slot + (field.is_wide ? 2U : 1U) > slots.size()) {
            throw DexVmBridgeError("DexVM JNI field slot is out of range: " + linker.Class(field.owner).descriptor +
                                   "." + field.name + field.descriptor + " slot=" + std::to_string(field.slot) +
                                   " slots=" + std::to_string(slots.size()));
        }
        const auto decoded = ToVmValue(value, thread);
        if (field.is_ref) {
            slots[field.slot] = {decoded.ref.Value(), dx::SlotTag::ref};
        } else if (field.is_wide) {
            slots[field.slot] = {static_cast<std::uint32_t>(decoded.wide), dx::SlotTag::wide_lo};
            slots[field.slot + 1U] = {static_cast<std::uint32_t>(decoded.wide >> 32U), dx::SlotTag::wide_hi};
        } else {
            slots[field.slot] = {decoded.cat1, dx::SlotTag::cat1};
        }
    }

    void RequireJniField(const dx::VmFieldId field, const std::uint64_t thread) {
        try {
            vm->RequireImplementedField(field, dx::GapSurveyChannel::jni);
        } catch (const dx::VmJavaThrow& error) {
            const auto error_class = linker.ResolveDescriptor(error.descriptor);
            session->Environment().ThrowNew(thread, RegisterClassForNative(error_class), error.message);
            throw JniFieldAccessPending{};
        }
    }

    [[nodiscard]] std::optional<JniValue>
    GetJniInstanceField(const JniObjectIdentity object, const JniResolvedField& resolved, const std::uint64_t thread) {
        const auto field_id = DexField(resolved);
        if (!field_id.has_value()) return std::nullopt;
        RequireJniField(*field_id, thread);
        const auto& field = linker.Field(*field_id);
        const auto instance = model->FromIdentity(object);
        return ReadFieldSlots(field, model->InstanceSlots(instance), thread);
    }

    [[nodiscard]] bool SetJniInstanceField(const JniObjectIdentity object, const JniResolvedField& resolved,
                                           const JniValue& value, const std::uint64_t thread) {
        const auto field_id = DexField(resolved);
        if (!field_id.has_value()) return false;
        RequireJniField(*field_id, thread);
        const auto& field = linker.Field(*field_id);
        const auto instance = model->FromIdentity(object);
        WriteFieldSlots(field, model->InstanceSlots(instance), value, thread);
        return true;
    }

    [[nodiscard]] std::optional<JniValue> GetJniStaticField(const JniResolvedField& resolved,
                                                            const std::uint64_t thread) {
        const auto field_id = DexField(resolved);
        if (!field_id.has_value()) return std::nullopt;
        RequireJniField(*field_id, thread);
        const auto& field = linker.Field(*field_id);
        auto& storage = linker.MutableClass(field.owner).static_storage;
        std::vector<dx::Slot> slots;
        slots.reserve(storage.size());
        for (const auto bits : storage)
            slots.push_back({bits, dx::SlotTag::cat1});
        return ReadFieldSlots(field, slots, thread);
    }

    [[nodiscard]] bool SetJniStaticField(const JniResolvedField& resolved, const JniValue& value,
                                         const std::uint64_t thread) {
        const auto field_id = DexField(resolved);
        if (!field_id.has_value()) return false;
        RequireJniField(*field_id, thread);
        const auto& field = linker.Field(*field_id);
        auto& storage = linker.MutableClass(field.owner).static_storage;
        std::vector<dx::Slot> slots;
        slots.reserve(storage.size());
        for (const auto bits : storage)
            slots.push_back({bits, dx::SlotTag::cat1});
        WriteFieldSlots(field, slots, value, thread);
        for (std::size_t index = 0; index < slots.size(); ++index) {
            storage[index] = slots[index].bits;
        }
        return true;
    }

    [[nodiscard]] JniFieldId FromReflectedField(std::uint64_t thread, JniReference reference) {
        const auto object = FromReference(reference, thread);
        if (linker.Class(model->ObjectClass(object)).descriptor != "Ljava/lang/reflect/Field;")
            throw DexVmBridgeError("FromReflectedField requires java.lang.reflect.Field");
        const auto field_id = vm->Reflection().FieldMetadata(object).field;
        const auto field = linker.Field(field_id);
        const auto declaring_identity = RegisterClassForNative(field.owner);
        const auto id =
            session->Classes().GetFieldId(declaring_identity, field.name, field.descriptor, field.is_static);
        if (!id) throw DexVmBridgeError("reflected field has no JNI ID");
        return *id;
    }

    [[nodiscard]] JniMethodId FromReflectedMethod(std::uint64_t thread, JniReference reference) {
        const auto object = FromReference(reference, thread);
        const auto type = linker.Class(model->ObjectClass(object)).descriptor;
        dx::VmMethodId method_id;
        if (type == "Ljava/lang/reflect/Method;")
            method_id = vm->Reflection().MethodMetadata(object).method;
        else if (type == "Ljava/lang/reflect/Constructor;")
            method_id = vm->Reflection().ConstructorMetadata(object).method;
        else
            throw DexVmBridgeError("FromReflectedMethod requires Method or Constructor");
        const auto method = linker.Method(method_id);
        static_cast<void>(RegisterClassForNative(method.owner));
        return vm_to_jni_methods.at(method_id.Value());
    }

    void CheckReflectedOwner(std::uint64_t thread, JniReference reference, dx::DexClassId declaring) {
        const auto supplied = model->ClassOfClassObject(FromReference(reference, thread));
        if (!linker.IsAssignable(declaring, supplied))
            throw DexVmBridgeError("JNI reflected member does not belong to supplied class");
    }

    [[nodiscard]] JniReference ToReflectedField(std::uint64_t thread, JniReference declaring_identity, JniFieldId id,
                                                bool is_static) {
        const auto resolved = session->Classes().ResolveField(id);
        const auto declaring = ClassForJniIdentity(resolved.declaring_class);
        if (!declaring || resolved.declaration.is_static != is_static)
            throw DexVmBridgeError("ToReflectedField class or static kind mismatch");
        CheckReflectedOwner(thread, declaring_identity, *declaring);
        static_cast<void>(RegisterClassForNative(*declaring));
        const auto field = DexField(resolved);
        if (!field) throw DexVmBridgeError("ToReflectedField has no VM field");
        for (const auto& meta : vm->Reflection().DeclaredFields(*declaring)) {
            if (meta.field == *field) return PublishLocal(vm->Reflection().MaterializeField(meta), thread);
        }
        throw DexVmBridgeError("ToReflectedField metadata is missing");
    }

    [[nodiscard]] JniReference ToReflectedMethod(std::uint64_t thread, JniReference declaring_identity, JniMethodId id,
                                                 bool is_static) {
        const auto resolved = session->Classes().ResolveMethod(id);
        const auto declaring = ClassForJniIdentity(resolved.declaring_class);
        if (!declaring || resolved.declaration.is_static != is_static)
            throw DexVmBridgeError("ToReflectedMethod class or static kind mismatch");
        CheckReflectedOwner(thread, declaring_identity, *declaring);
        const auto matches = [&](dx::VmMethodId method_id) {
            const auto& method = linker.Method(method_id);
            return method.name == resolved.declaration.name && method.descriptor == resolved.declaration.descriptor;
        };
        if (resolved.declaration.name == "<init>") {
            for (const auto& meta : vm->Reflection().DeclaredConstructors(*declaring))
                if (matches(meta.method)) return PublishLocal(vm->Reflection().MaterializeConstructor(meta), thread);
        } else {
            const auto meta = vm->Reflection().FindDeclaredMethodByDescriptor(*declaring, resolved.declaration.name,
                                                                              resolved.declaration.descriptor);
            if (meta) return PublishLocal(vm->Reflection().MaterializeMethod(*meta), thread);
        }
        throw DexVmBridgeError("ToReflectedMethod metadata is missing");
    }

    void BindField(const JniObjectIdentity identity, const dx::VmFieldId field_id) {
        const auto& field = linker.Field(field_id);
        const auto jni_id = session->Classes().GetFieldId(identity, field.name, field.descriptor, field.is_static);
        if (!jni_id.has_value() || session->Classes().ResolveField(*jni_id).declaring_class != identity) {
            throw DexVmBridgeError("cannot bind DexVM field to JNI registry");
        }
        field_identities.insert_or_assign(jni_id->Value(), field_id);
    }

    void PublishMissingFields(const dx::DexClassId class_id, const JniObjectIdentity identity) {
        auto& classes = session->Classes();
        const auto publish = [&](const dx::VmFieldId field_id) {
            const auto& field = linker.Field(field_id);
            const auto existing = classes.GetFieldId(identity, field.name, field.descriptor, field.is_static);
            if (!existing.has_value() || classes.ResolveField(*existing).declaring_class != identity) {
                static_cast<void>(
                    classes.RegisterField(identity, {field.name, field.descriptor,
                                                     "dexvm.f" + std::to_string(field_id.Value()), field.is_static}));
            }
            BindField(identity, field_id);
        };
        for (const auto field : linker.Class(class_id).own_instance_fields)
            publish(field);
        for (const auto field : linker.Class(class_id).own_static_fields)
            publish(field);
    }

    void BindMethod(JniMethodId jni_id, dx::VmMethodId vm_id) {
        jni_to_vm_methods.insert_or_assign(jni_id.Value(), vm_id);
        vm_to_jni_methods.insert_or_assign(vm_id.Value(), jni_id);
    }

    [[nodiscard]] std::optional<JniMethodId> SelectJniInstanceTarget(std::uint64_t thread,
                                                                     JniObjectIdentity dispatch_identity,
                                                                     JniMethodId declared_id, std::uint32_t guest_lr) {
        const dx::VmExecutionLockScope guard(vm->ExecutionLock());
        const auto dispatch = ClassForJniIdentity(dispatch_identity);
        if (!dispatch) throw DexVmBridgeError("JNI dispatch class has no VM class");
        const auto mapped = jni_to_vm_methods.find(declared_id.Value());
        if (mapped == jni_to_vm_methods.end())
            throw DexVmBridgeError("JNI instance method has no VM mapping: " + std::to_string(declared_id.Value()));
        const auto named = mapped->second;
        dx::VmMethodId selected;
        try {
            selected = linker.SelectJniInstanceTarget(*dispatch, named);
        } catch (const dx::JavaLinkageError& error) {
            const auto error_class = linker.ResolveDescriptor(error.Descriptor());
            session->Environment().ThrowNew(thread, RegisterClassForNative(error_class), error.what());
            return std::nullopt;
        }
        const auto& declared = linker.Method(named);
        const auto& target = linker.Method(selected);
        // The selected class may not have had any JNI members published yet.
        static_cast<void>(RegisterClassForNative(target.owner));
        const auto jni_id = vm_to_jni_methods.at(selected.Value());
        if (!linker.IsAssignable(declared.owner, *dispatch) &&
            dispatch_warnings.emplace(named.Value(), dispatch_identity.value).second) {
            const auto method_name = [this](const dx::LinkedMethod& method) {
                return linker.Class(method.owner).descriptor + "->" + method.name + method.descriptor;
            };
            const auto declared_name = method_name(declared);
            const auto selected_name = method_name(target);
            const auto& dispatch_name = linker.Class(*dispatch).descriptor;
            ledger->RecordWarning("jni.instance_dispatch." + declared_name + "@" + dispatch_name + "." +
                                      std::to_string(named.Value()) + "." + std::to_string(dispatch_identity.value),
                                  guest_lr);
            if (logger)
                logger->Write(base::LogLevel::warn, "runtime.jni.instance_dispatch",
                              "JNI instance call uses Dalvik dispatch across unrelated classes", {},
                              {{"declared_method", declared_name},
                               {"selected_method", selected_name},
                               {"dispatch_class", dispatch_name},
                               {"guest_lr", base::GuestAddress{guest_lr}}},
                              {.mode = base::RateLimitMode::none});
        }
        return jni_id;
    }

    void PublishMethod(const JniObjectIdentity identity, const dx::LinkedMethod& method) {
        const auto implementation = "dexvm.m" + std::to_string(method.id.Value());
        try {
            const auto id = session->Classes().RegisterMethod(
                identity, {method.name, method.descriptor, implementation, method.is_static});
            BindMethod(id, method.id);
        } catch (const JniClassRegistryError& error) {
            throw DexVmBridgeError("cannot publish DexVM method to JNI: " + linker.Class(method.owner).descriptor +
                                   "." + method.name + method.descriptor + ": " + error.what());
        }
        session->Invocations().RegisterHandler(implementation,
                                               [this, method_id = method.id](const JniInvocation& invocation) {
                                                   return InvokeInterpreted(method_id, invocation);
                                               });
    }

    void PublishMissingMethods(const dx::DexClassId class_id, const JniObjectIdentity identity) {
        auto& classes = session->Classes();
        for (const auto method_id : linker.MethodsOf(class_id)) {
            const auto& method = linker.Method(method_id);
            if (method.name == "<clinit>") continue;
            const auto existing = classes.GetMethodId(identity, method.name, method.descriptor, method.is_static);
            if (existing.has_value() && classes.ResolveMethod(*existing).declaring_class == identity) {
                BindMethod(*existing, method_id);
                continue;
            }
            PublishMethod(identity, method);
        }
    }

    void PublishDeferredNativeMembers(const JniObjectIdentity identity) {
        session->Classes().PublishDeferredMembers(identity, [&](const JniObjectIdentity declaring) {
            const auto class_id = native_class_ids.at(declaring.value);
            const auto& linked = linker.Class(class_id);
            const auto publish_field = [&](const dx::VmFieldId field_id) {
                const auto& field = linker.Field(field_id);
                const auto jni_id = session->Classes().RegisterField(
                    declaring,
                    {field.name, field.descriptor, "dexvm.f" + std::to_string(field_id.Value()), field.is_static});
                field_identities.insert_or_assign(jni_id.Value(), field_id);
            };
            for (const auto field : linked.own_instance_fields)
                publish_field(field);
            for (const auto field : linked.own_static_fields)
                publish_field(field);
            for (const auto method_id : linker.MethodsOf(class_id)) {
                const auto& method = linker.Method(method_id);
                if (method.name != "<clinit>") PublishMethod(declaring, method);
            }
        });
    }

    [[nodiscard]] JniObjectIdentity RegisterClassForNative(const dx::DexClassId class_id, const bool startup = false) {
        auto& classes = session->Classes();
        auto& invocations = session->Invocations();
        const auto& linked = linker.ClassHeader(class_id);
        if (const auto registered = class_identities.find(class_id.Value()); registered != class_identities.end()) {
            if (!startup) {
                PublishDeferredNativeMembers(registered->second);
                if (linker.GapSurveyEnabled()) {
                    PublishMissingMethods(class_id, registered->second);
                    PublishMissingFields(class_id, registered->second);
                }
            }
            return registered->second;
        }
        if (linked.is_array) {
            throw DexVmBridgeError("dexvm bridge cannot register an array JNI class");
        }
        const auto name = linked.descriptor.substr(1, linked.descriptor.size() - 2);
        const auto existing = classes.FindClass(name);
        const bool default_namespace =
            linked.defining_loader == dx::kBootstrapLoader || linked.defining_loader == dx::kApplicationLoader;
        if (default_namespace && existing && !native_class_ids.contains(existing->value)) {
            class_identities.emplace(class_id.Value(), *existing);
            native_class_ids.emplace(existing->value, class_id);
            PublishDeferredNativeMembers(*existing);
            PublishMissingMethods(class_id, *existing);
            PublishMissingFields(class_id, *existing);
            return *existing;
        }
        if (!registering_classes.emplace(class_id.Value()).second) {
            throw DexVmBridgeError("dexvm JNI class hierarchy contains a cycle");
        }
        const auto unregister = [this, class_id](void*) { registering_classes.erase(class_id.Value()); };
        const std::unique_ptr<void, decltype(unregister)> registration(this, unregister);
        JniClassDeclaration declaration;
        declaration.name = name;
        JniExternalClassInfo hierarchy;
        if (linked.super) hierarchy.superclass = RegisterClassForNative(*linked.super, startup);
        declaration.is_interface = linked.is_interface;
        hierarchy.interfaces.reserve(linked.direct_interfaces.size());
        for (const auto interface_id : linked.direct_interfaces) {
            const auto& interface_class = linker.ClassHeader(interface_id);
            if (!interface_class.is_interface) {
                throw dx::JavaLinkageError(dx::JavaLinkageKind::incompatible_class_change,
                                           "implemented type is not an interface: " + interface_class.descriptor);
            }
            hierarchy.interfaces.push_back(RegisterClassForNative(interface_id, startup));
        }
        // Preserve the registered class and hierarchy for passive JNI queries.
        // Newly registered boot members are only needed on explicit lookup.
        const bool defer_members = startup && linked.is_boot_dex;
        if (!defer_members) static_cast<void>(linker.Class(class_id));
        std::vector<std::pair<std::string, dx::VmMethodId>> handlers;
        const auto append_field = [&](const dx::VmFieldId field_id) {
            const auto& field = linker.Field(field_id);
            declaration.fields.push_back(
                {field.name, field.descriptor, "dexvm.f" + std::to_string(field_id.Value()), field.is_static});
        };
        if (!defer_members) {
            for (const auto field : linked.own_instance_fields)
                append_field(field);
            for (const auto field : linked.own_static_fields)
                append_field(field);
            for (const auto method_id : linker.MethodsOf(class_id)) {
                const auto& method = linker.Method(method_id);
                if (method.name == "<clinit>") continue;
                const auto implementation = "dexvm.m" + std::to_string(method_id.Value());
                declaration.methods.push_back({method.name, method.descriptor, implementation, method.is_static});
                handlers.emplace_back(implementation, method_id);
            }
        }
        JniObjectIdentity identity;
        try {
            identity = classes.RegisterVmClass(declaration, hierarchy, default_namespace && !existing, defer_members);
        } catch (const JniClassRegistryError& error) {
            throw DexVmBridgeError("cannot publish DexVM class to JNI: " + name + ": " + error.what());
        }
        registering_classes.erase(class_id.Value());
        class_identities.emplace(class_id.Value(), identity);
        native_class_ids.emplace(identity.value, class_id);
        if (defer_members) return identity;
        for (const auto field : linked.own_instance_fields)
            BindField(identity, field);
        for (const auto field : linked.own_static_fields)
            BindField(identity, field);
        for (const auto& [implementation, method_id] : handlers) {
            const auto& method = linker.Method(method_id);
            BindMethod(*classes.GetMethodId(identity, method.name, method.descriptor, method.is_static), method_id);
            invocations.RegisterHandler(implementation, [this, method_id](const JniInvocation& invocation) {
                return InvokeInterpreted(method_id, invocation);
            });
        }
        return identity;
    }

    [[nodiscard]] JniReference GlobalClassReference(const dx::DexClassId class_id, const std::uint64_t thread) {
        if (const auto found = class_global_refs.find(class_id.Value()); found != class_global_refs.end()) {
            return found->second;
        }
        auto identity = class_identities.find(class_id.Value());
        if (identity == class_identities.end()) {
            static_cast<void>(RegisterClassForNative(class_id));
            identity = class_identities.find(class_id.Value());
        }
        if (identity == class_identities.end()) {
            throw DexVmBridgeError("dexvm bridge cannot publish a class reference");
        }
        const auto reference = session->Environment().PublishGlobalObjectForHle(thread, identity->second);
        class_global_refs.emplace(class_id.Value(), reference);
        return reference;
    }

    void RegisterDexClasses() {
        // Native JNI sees the same code-defined intrinsic classes as the
        // interpreter. Existing session platform classes retain ownership;
        // missing classes are registered with handlers that route back into
        // the linked VM method. This keeps FindClass/GetMethodID honest and
        // avoids a second, title-specific platform registry. The recursive
        // registration path is also the single owner of superclass publication:
        // interpreted classes must retain intrinsic parents in JNI type checks.
        for (const auto class_id : linker.AllClasses()) {
            const auto& linked = linker.ClassHeader(class_id);
            if (linked.is_array || dx::ClassNameCodec::IsPrimitive(linked.descriptor)) continue;
            try {
                static_cast<void>(RegisterClassForNative(class_id, true));
            } catch (const dx::JavaLinkageError&) {
                // Eager JNI projection must not turn an unused, invalid Java class
                // into an assembly error. Its first Java/JNI use reports the linkage
                // error through the existing interpreter/resolver path.
            }
        }
    }

    // Read stored exception facts only: diagnostics must not execute guest getCause/toString.
    [[nodiscard]] std::string ExceptionChain(dx::VmObjectRef throwable) {
        std::string rendered;
        std::unordered_set<std::uint32_t> seen;
        try {
            for (unsigned depth = 0; throwable.IsValid() && depth < 8; ++depth) {
                if (!seen.insert(throwable.Value()).second) {
                    rendered += " | cause cycle";
                    return rendered;
                }
                if (depth != 0) rendered += " | caused by ";
                const auto type = model->ObjectClass(throwable);
                rendered += linker.Class(type).descriptor;
                const auto message = vm->ThrowableMessage(throwable);
                if (message.IsValid()) rendered += ": " + vm->StringUtf8(message).substr(0, 512);
                if (rendered.size() > 4096) {
                    rendered.resize(4096);
                    return rendered + " [truncated]";
                }
                throwable = vm->DiagnosticThrowableCause(throwable);
            }
            if (throwable.IsValid()) rendered += " | cause depth limit";
        } catch (...) {
            rendered += " [exception details unavailable]";
        }
        return rendered;
    }

    [[nodiscard]] JniValue InvokeInterpreted(const dx::VmMethodId method_id, const JniInvocation& invocation) {
        // A native method executes outside the interpreter lock. Every JNI
        // re-entry reacquires it so object-model and linker state still have
        // one writer, while unrelated Java threads may run between calls.
        const dx::VmExecutionLockScope execution_guard(vm->ExecutionLock());
        const auto& method = linker.Method(method_id);
        const auto context = ContextForJniThread(invocation.thread_id);
        std::vector<dx::VmValue> arguments;
        arguments.reserve(invocation.arguments.size() + 1);
        if (!method.is_static) {
            arguments.push_back(dx::VmValue::Ref(FromReference(invocation.receiver, invocation.thread_id)));
        }
        for (const auto& value : invocation.arguments) {
            arguments.push_back(ToVmValue(value, invocation.thread_id));
        }
        const dx::GapSurveyChannelScope survey_channel(dx::GapSurveyChannel::jni);
        dx::VmCallOutcome outcome;
        try {
            outcome = vm->Call(context, method_id, arguments);
        } catch (const dx::DexVmError& error) {
            // A native clone can be inside a Java callback when shutdown
            // stops its VM context. Preserve the control unwind recognized
            // by the clone owner instead of publishing a process failure.
            if (error.Reason() == dx::DexVmErrorReason::thread_stopped)
                throw A32GuestCallCancelled(invocation.thread_id);
            throw;
        }
        if (outcome.exception.IsValid()) {
            // JNI semantics: leave the exception pending for the caller.
            if (logger != nullptr) {
                std::string rendered = linker.Class(method.owner).descriptor + "." + method.name + " threw " +
                                       ExceptionChain(outcome.exception);
                for (const auto& entry : outcome.exception_stack) {
                    rendered +=
                        " | at " + entry.class_descriptor + "." + entry.method_name + " pc " + std::to_string(entry.pc);
                }
                logger->Write(base::LogLevel::warn, "runtime.dexvm", rendered);
            }
            const auto throwable = PublishLocal(outcome.exception, invocation.thread_id);
            session->Environment().Throw(invocation.thread_id, throwable);
            return DefaultReturn(method.return_shorty);
        }
        return FromVmValue(outcome.value, method.return_shorty, invocation.thread_id);
    }

    [[nodiscard]] dx::VmValue ToVmValue(const JniValue& value, const std::uint64_t thread) {
        if (std::holds_alternative<JniBoolean>(value)) {
            return dx::VmValue::Int(std::get<JniBoolean>(value) != 0 ? 1 : 0);
        }
        if (std::holds_alternative<JniByte>(value)) {
            return dx::VmValue::Int(std::get<JniByte>(value));
        }
        if (std::holds_alternative<JniChar>(value)) {
            return dx::VmValue::Int(std::get<JniChar>(value));
        }
        if (std::holds_alternative<JniShort>(value)) {
            return dx::VmValue::Int(std::get<JniShort>(value));
        }
        if (std::holds_alternative<JniInt>(value)) {
            return dx::VmValue::Int(std::get<JniInt>(value));
        }
        if (std::holds_alternative<JniLong>(value)) {
            return dx::VmValue::Long(std::get<JniLong>(value));
        }
        if (std::holds_alternative<JniFloat>(value)) {
            return dx::VmValue::Float(std::get<JniFloat>(value));
        }
        if (std::holds_alternative<JniDouble>(value)) {
            return dx::VmValue::Double(std::get<JniDouble>(value));
        }
        if (std::holds_alternative<JniReference>(value)) {
            return dx::VmValue::Ref(FromReference(std::get<JniReference>(value), thread));
        }
        throw DexVmBridgeError("dexvm bridge received a void argument");
    }

    [[nodiscard]] JniValue FromVmValue(const dx::VmValue& value, const char shorty, const std::uint64_t thread) {
        switch (shorty) {
        case 'V': return JniValue{};
        case 'Z': return JniValue{static_cast<JniBoolean>(value.cat1 != 0)};
        case 'B': return JniValue{static_cast<JniByte>(value.cat1 & 0xffU)};
        case 'C': return JniValue{static_cast<JniChar>(value.cat1 & 0xffffU)};
        case 'S': return JniValue{static_cast<JniShort>(value.cat1 & 0xffffU)};
        case 'I': return JniValue{static_cast<JniInt>(value.cat1)};
        case 'J': return JniValue{static_cast<JniLong>(value.wide)};
        case 'F': {
            JniFloat as_float{};
            const auto bits = value.cat1;
            std::memcpy(&as_float, &bits, sizeof(as_float));
            return JniValue{as_float};
        }
        case 'D': {
            JniDouble as_double{};
            const auto bits = value.wide;
            std::memcpy(&as_double, &bits, sizeof(as_double));
            return JniValue{as_double};
        }
        case 'L': {
            if (!value.ref.IsValid()) return JniValue{JniReference{}};
            return JniValue{PublishLocal(value.ref, thread)};
        }
        default: throw DexVmBridgeError("dexvm bridge cannot convert return shorty");
        }
    }

    [[nodiscard]] static JniValue DefaultReturn(const char shorty) {
        switch (shorty) {
        case 'V': return JniValue{};
        case 'Z': return JniValue{JniBoolean{}};
        case 'B': return JniValue{JniByte{}};
        case 'C': return JniValue{JniChar{}};
        case 'S': return JniValue{JniShort{}};
        case 'I': return JniValue{JniInt{}};
        case 'J': return JniValue{JniLong{}};
        case 'F': return JniValue{JniFloat{}};
        case 'D': return JniValue{JniDouble{}};
        default: return JniValue{JniReference{}};
        }
    }

    // ---- outbound (interpreter -> native) --------------------------------

    [[nodiscard]] dx::VmValue InvokeNative(const dx::LinkedMethod& method, const dx::VmObjectRef receiver,
                                           const std::span<const dx::VmValue> arguments) {
        const auto process_thread = ProcessThreadForToken(vm->CurrentContextToken());
        auto& environment = session->Environment();
        environment.PushLocalFrame(process_thread, arguments.size() + 8U);

        struct LocalFrameScope final {
            JniEnvironment* environment{};
            std::uint64_t thread{};

            ~LocalFrameScope() {
                try {
                    static_cast<void>(environment->PopLocalFrame(thread));
                } catch (const std::exception&) {
                }
            }
        } local_frame{&environment, process_thread};

        const auto& owner_class = linker.Class(method.owner);
        const auto class_name = owner_class.descriptor.substr(1, owner_class.descriptor.size() - 2);

        // AAPCS soft-float marshaling (04 §1 table): r0 = JNIEnv, r1 =
        // receiver or jclass, arguments from r2, 64-bit values on even
        // register pairs and 8-byte-aligned stack slots.
        std::vector<std::uint32_t> words;
        words.push_back(session->GuestEnvironment().Value());
        if (method.is_static) {
            words.push_back(GlobalClassReference(method.owner, process_thread).Value());
        } else {
            words.push_back(PublishLocal(receiver, process_thread).Value());
        }

        DescriptorWalk walk{method.descriptor};
        std::size_t argument_index = 0;
        std::vector<std::uint32_t> stack;
        const auto push_word = [&](const std::uint32_t word) {
            if (words.size() < 4) {
                words.push_back(word);
            } else {
                stack.push_back(word);
            }
        };
        const auto push_pair = [&](const std::uint64_t bits) {
            if (words.size() <= 2) {
                if (words.size() % 2 != 0) words.push_back(0);  // align pair
                words.push_back(static_cast<std::uint32_t>(bits));
                words.push_back(static_cast<std::uint32_t>(bits >> 32U));
            } else {
                if (stack.size() % 2 != 0) stack.push_back(0);
                while (words.size() < 4)
                    words.push_back(0);
                stack.push_back(static_cast<std::uint32_t>(bits));
                stack.push_back(static_cast<std::uint32_t>(bits >> 32U));
            }
        };
        while (!walk.Done()) {
            const char shorty = walk.Next();
            const auto& value = arguments[argument_index++];
            switch (shorty) {
            case 'J':
            case 'D': push_pair(value.wide); break;
            case 'L': push_word(PublishLocal(value.ref, process_thread).Value()); break;
            default: push_word(value.cat1); break;
            }
        }

        // The executor requires an 8-byte aligned stack tail.
        if (stack.size() % 2 != 0) stack.push_back(0);

        A32GuestCallFrame frame;
        std::size_t register_count = words.size() < 4 ? words.size() : 4;
        for (std::size_t index = 0; index < register_count; ++index) {
            frame.registers[index] = words[index];
        }
        frame.stack_words = stack;
        frame.thread_id = process_thread;
        frame.context_token = vm->CurrentContextToken();
        frame.native_class = class_name;
        frame.native_method = method.name;
        frame.native_descriptor = method.descriptor;
        // JNI native frames participate in watchdog renewal, but only
        // boundaries reporting observable advancement earn a new budget.
        frame.renewable_native_frame = true;

        auto diagnostics = session->Diagnostics();
        const auto diagnostic_call =
            diagnostics ? diagnostics->BeginNativeCall(vm->CurrentContextToken(), process_thread, method.id.Value())
                        : 0U;

        struct NativeDiagnosticScope final {
            std::shared_ptr<debug::DiagnosticState> state;
            std::uint64_t call{};
            bool threw{true};

            ~NativeDiagnosticScope() {
                if (state && call != 0U) state->EndNativeCall(call, threw);
            }
        } native_diagnostic{std::move(diagnostics), diagnostic_call};

        // Resolution: RegisterNatives mapping first, then Java_ exports. A
        // native body may be a process-lifetime loop, so it must not retain
        // the interpreter's single-writer lock. JNI callbacks reacquire the
        // lock at their bridge entry points.
        A32GuestCallResult result{};
        auto& execution_lock = vm->ExecutionLock();
        const auto found = class_identities.find(method.owner.Value());
        const auto identity = found == class_identities.end() ? std::nullopt : std::optional{found->second};
        bool notify_blocking = true;
        if (android_context) {
            std::scoped_lock lock(android_context->egl.pace_mutex);
            // A native renderer is still executing. Its futex waits are observed
            // separately; releasing the single-writer VM lock is not a park.
            notify_blocking = !android_context->egl.producers.contains(std::this_thread::get_id());
        }
        const dx::Interpreter::JniClassLoaderScope jni_loader(*vm, owner_class.defining_loader);
        const auto execution_depth = execution_lock.ReleaseForBlocking(notify_blocking);
        const auto native_start = hal::Clock::SteadyTimestampNs();

        struct NativeTiming final {
            std::uint64_t start;

            ~NativeTiming() {
                base::PerfAdd(base::PerfCounter::native_calls);
                base::PerfAdd(base::PerfCounter::native_call_ns, hal::Clock::SteadyTimestampNs() - start);
            }
        };
        try {
            const NativeTiming native_timing{native_start};
            bool invoked = false;
            if (identity) {
                const auto registered =
                    session->TryInvokeRegisteredNative(*identity, method.name, method.descriptor, frame);
                if (registered.has_value()) {
                    result = *registered;
                    invoked = true;
                }
            }
            if (!invoked) {
                const auto target = session->FindNativeExport(class_name, method.name, method.descriptor);
                if (!target.has_value()) {
                    if (ledger != nullptr) {
                        ledger->RecordUnimplemented("dexvm.native." + class_name + "." + method.name, 0);
                    }
                    throw dx::VmJavaThrow{"Ljava/lang/UnsatisfiedLinkError;",
                                          "native method has no registered mapping or export: " + class_name + "." +
                                              method.name + method.descriptor};
                }
                frame.target = *target;
                result = session->Invoke(frame);
            }
        } catch (const A32GuestCallCancelled&) {
            execution_lock.ReacquireAfterBlocking(execution_depth, notify_blocking);
            // Native-attached JNI contexts must unwind all the way to the
            // clone runner. Java-owned contexts use the VM stop protocol.
            if (native_attachments.contains(process_thread)) throw;
            throw dx::DexVmError(dx::DexVmErrorReason::thread_stopped, "guest native frame cancelled for teardown");
        } catch (const A32GuestCallExit&) {
            execution_lock.ReacquireAfterBlocking(execution_depth, notify_blocking);
            if (const auto code = session->NativeExitCode()) vm->Exit(*code);
            throw;
        } catch (const AndroidGuestCallSessionError& error) {
            execution_lock.ReacquireAfterBlocking(execution_depth, notify_blocking);
            std::string pending_details;
            if (const auto pending = environment.PendingExceptionMetadata(process_thread)) {
                if (pending->throwable.domain == JniObjectDomain::dex_vm) {
                    pending_details =
                        "\n  pending_exception=" + ExceptionChain(model->FindIdentity(pending->throwable));
                }
            }
            throw AndroidGuestProcessError("DexVM native invocation failed:\n"
                                           "  class=" +
                                           class_name + "\n  method=" + method.name + "\n  descriptor=" +
                                           method.descriptor + "\n  guest_thread=" + std::to_string(process_thread) +
                                           "\n  context_token=" + std::to_string(frame.context_token) +
                                           pending_details + "\n  cause:\n" + IndentDiagnostic(error.what(), "    "));
        } catch (...) {
            execution_lock.ReacquireAfterBlocking(execution_depth, notify_blocking);
            throw;
        }
        execution_lock.ReacquireAfterBlocking(execution_depth, notify_blocking);

        // Pending exception propagates into the interpreter.
        if (const auto pending = session->Environment().PendingExceptionMetadata(process_thread)) {
            session->Environment().ExceptionClear(process_thread);
            // ADR-0153: factory-created VM throwables already have identity;
            // re-entering Java must not reconstruct the pending exception.
            if (pending->throwable.domain == JniObjectDomain::dex_vm) {
                const auto existing = model->FromIdentity(pending->throwable);
                throw dx::VmJavaThrow{linker.Class(model->ObjectClass(existing)).descriptor, {}, existing};
            }
            if (pending->exception_class.value != 0) {
                const auto type = DexClassIdentity(pending->exception_class);
                const auto encoded = std::vector<std::uint8_t>(pending->modified_utf8_message.begin(),
                                                               pending->modified_utf8_message.end());
                throw dx::VmJavaThrow{
                    linker.Class(type).descriptor,
                    base::Utf16ToUtf8(DecodeJniModifiedUtf8(encoded), base::InvalidUtf16Policy::replace).value()};
            }
            const auto existing = model->FromIdentity(pending->throwable);
            throw dx::VmJavaThrow{linker.Class(model->ObjectClass(existing)).descriptor, {}, existing};
        }
        native_diagnostic.threw = false;

        const char shorty = ReturnShorty(method.descriptor);
        switch (shorty) {
        case 'V': return dx::VmValue::Void();
        case 'J':
        case 'D': {
            const auto bits = static_cast<std::uint64_t>(result.return_value) |
                              (static_cast<std::uint64_t>(result.return_value_high) << 32U);
            dx::VmValue value;
            value.kind = dx::VmValue::Kind::wide;
            value.wide = bits;
            return value;
        }
        case 'L': {
            const JniReference reference(result.return_value);
            return dx::VmValue::Ref(FromReference(reference, process_thread));
        }
        default: {
            dx::VmValue value;
            value.kind = dx::VmValue::Kind::cat1;
            value.cat1 = result.return_value;
            return value;
        }
        }
    }
};

DexVmGuestBridge::DexVmGuestBridge(AndroidGuestCallSession& session, std::vector<std::uint8_t> dex_bytes,
                                   const std::span<const dexvm::IntrinsicClassDecl> platform_catalog,
                                   const std::shared_ptr<DexVmAndroidContext>& android_context,
                                   base::CapabilityLedger& ledger, base::Logger* logger, const DexVmBridgeConfig config,
                                   std::vector<dexvm::DexFileBytes> boot_dex_files,
                                   std::vector<std::vector<std::uint8_t>> secondary_dex_bytes)
    : impl_(std::make_unique<Impl>()) {
    impl_->session = &session;
    impl_->ledger = &ledger;
    impl_->logger = logger;
    impl_->config = config;
    impl_->android_context = android_context;
    if (android_context && android_context->vfs) {
        // The only owner-side creation point: Java IMountService and the NDK
        // hooks below share this session manager.
        android_context->obb_mounts =
            std::make_shared<obb::ObbMountManager>(*android_context->vfs, android_context->application_uid, logger);
        session.Process().SetObbMountManager(android_context->obb_mounts);
    }
    impl_->owner = this;

    const auto target_sdk = android_context != nullptr ? android_context->target_sdk_version : 0U;
    const bool legacy_jni_references = UsesLegacyJniAppBugCompatibility(target_sdk);
    session.Environment().ConfigureLegacyLocalReferenceCompatibility(
        legacy_jni_references,
        [logger, target_sdk](const std::uint64_t thread, const JniReference reference, const JniObjectIdentity object) {
            if (logger == nullptr) return;
            logger->Write(base::LogLevel::warn, "runtime.jni.legacy_reference",
                          "APK is using Android's targetSdk <= 13 legacy JNI direct-"
                          "reference compatibility; retaining a local reference past "
                          "its native call violates modern JNI rules",
                          {.guest_thread = thread},
                          {{"target_sdk", static_cast<std::uint64_t>(target_sdk)},
                           {"reference", static_cast<std::uint64_t>(reference.Value())},
                           {"object", object.value}},
                          {.mode = base::RateLimitMode::none});
        });

    if (android_context) android_context->memory_snapshot = session.MemorySnapshot();
    auto services = AndroidCoreIntrinsicServices(android_context);
    services.cpu_cores = session.CpuConfig().cores;
    services.write_standard_stream = [bridge_state = impl_.get()](dx::Interpreter& vm, bool error,
                                                                  std::span<const std::byte> bytes) {
        bridge_state->session->Process().WriteStandardStream(
            error, bytes, bridge_state->ProcessThreadForToken(vm.CurrentContextToken()));
    };
    BindVirtualProcessServices(services, session.Process(), android_context);
    if (config.configure_core_services) config.configure_core_services(services);
    auto core_catalog = dx::CoreIntrinsicCatalog(std::move(services));
    BindPlatformCoreHandlers(core_catalog, android_context);
    impl_->linker.RegisterIntrinsics(core_catalog);
    if (!platform_catalog.empty()) {
        impl_->linker.RegisterIntrinsics(platform_catalog);
    }
    for (auto& boot_dex : boot_dex_files)
        impl_->linker.RegisterBootDex(std::move(boot_dex));
    impl_->linker.RegisterDex(std::move(dex_bytes), std::move(secondary_dex_bytes));
    impl_->linker.Link();

    auto* const bridge_state = impl_.get();
    impl_->model = std::make_unique<dx::JavaObjectModel>(
        session.Arrays(), config.heap,
        dx::JavaObjectInterop{
            &session.Objects().ObjectArrays(),
            [bridge_state](const dx::DexClassId java_class) { return bridge_state->JniClassIdentity(java_class); },
            [bridge_state](const JniObjectIdentity identity) { return bridge_state->DexClassIdentity(identity); },
            [bridge_state](const JniObjectIdentity identity) { return bridge_state->ObjectClassIdentity(identity); },
            [bridge_state](const JniObjectIdentity identity) {
                return bridge_state->ObjectArrayClassIdentity(identity);
            },
            [bridge_state](const dx::DexClassId java_class) -> std::optional<std::uint16_t> {
                bridge_state->linker.EnsureClassLinked(java_class);
                const auto& linked = bridge_state->linker.Class(java_class);
                if (linked.is_intrinsic || linked.is_array) {
                    return std::nullopt;
                }
                return linked.instance_slots;
            },
            [bridge_state](const JniPrimitiveKind kind) {
                const auto descriptor = [&]() -> const char* {
                    switch (kind) {
                    case JniPrimitiveKind::boolean: return "[Z";
                    case JniPrimitiveKind::byte: return "[B";
                    case JniPrimitiveKind::character: return "[C";
                    case JniPrimitiveKind::short_integer: return "[S";
                    case JniPrimitiveKind::integer: return "[I";
                    case JniPrimitiveKind::long_integer: return "[J";
                    case JniPrimitiveKind::float_value: return "[F";
                    case JniPrimitiveKind::double_value: return "[D";
                    }
                    throw DexVmBridgeError("JNI primitive array kind is invalid");
                }();
                return bridge_state->linker.ResolveDescriptor(descriptor);
            },
            [bridge_state](const JniObjectIdentity identity) { return bridge_state->ClassForJniIdentity(identity); }});

    impl_->vm = std::make_unique<dx::Interpreter>(impl_->linker, *impl_->model, this, ledger, config.interpreter);
    impl_->model->SetPrimitiveAllocationMutex(impl_->vm->ExecutionLock());
    impl_->vm->BindDefaultExecutionHost();
    impl_->vm->SetCpuTimeProvider([bridge_state](std::uint64_t token) -> std::shared_ptr<base::CpuTimeAccount> {
        const auto tid = bridge_state->TryThreadIdForToken(token);
        return tid ? bridge_state->session->Process().ThreadState().CpuTimeAccount(*tid) : nullptr;
    });
    impl_->vm->SetGuestMemoryAccess(session.Process().GuestMemoryAccess());
    if (android_context) {
        // getprop runs on a command thread; property values live in VM-owned
        // state, so read them under the execution lock.
        session.Process().VirtualProcesses().SetSystemPropertySource([bridge_state = impl_.get()] {
            auto& lock = bridge_state->vm->ExecutionLock();
            lock.Acquire();
            struct Release final {
                dx::VmExecutionLock& lock;
                ~Release() { lock.Release(); }
            } release{lock};
            return android_intrinsics::AndroidSystemProperties(*bridge_state->vm, bridge_state->android_context);
        });
        // Native code reads a startup snapshot of the same set through bionic.
        const dx::VmExecutionLockScope guard(impl_->vm->ExecutionLock());
        session.Process().PublishSystemProperties(
            android_intrinsics::AndroidSystemProperties(*impl_->vm, impl_->android_context));
    }
    session.DirectBuffers() = {
        [bridge_state](std::uint64_t thread, memory::GuestAddress address, std::int32_t capacity) {
            JniReference result;
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            bridge_state->vm->RunInExecutionContext(bridge_state->ContextForJniThread(thread), [&] {
                try {
                    const auto buffer = bridge_state->vm->Buffers().NewDirect(address, capacity);
                    result = bridge_state->session->Environment().PublishLocalObject(
                        thread, bridge_state->vm->Model().ToIdentity(buffer));
                } catch (const dx::VmJavaThrow& error) {
                    if (!error.existing.IsValid()) throw;
                    bridge_state->session->Environment().Throw(thread,
                                                               bridge_state->PublishLocal(error.existing, thread));
                }
            });
            return result;
        },
        [bridge_state](std::uint64_t, JniObjectIdentity object) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->vm->Buffers().DirectAddress(bridge_state->vm->Model().FindIdentity(object));
        },
        [bridge_state](std::uint64_t, JniObjectIdentity object) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->vm->Buffers().Capacity(bridge_state->vm->Model().FindIdentity(object));
        }};
    impl_->vm->SetClassInitializationPendingSource([bridge_state]() -> dx::VmObjectRef {
        std::optional<std::uint64_t> thread;
        {
            const std::scoped_lock lock(bridge_state->thread_contexts_mutex);
            const auto found = bridge_state->token_to_process_thread.find(bridge_state->vm->CurrentContextToken());
            if (found != bridge_state->token_to_process_thread.end()) thread = found->second;
        }
        if (!thread || !bridge_state->session->Environment().IsThreadAttached(*thread)) return dx::VmObjectRef{};
        auto& environment = bridge_state->session->Environment();
        const auto pending = environment.PendingExceptionMetadata(*thread);
        if (!pending) return dx::VmObjectRef{};
        const auto object = bridge_state->model->FromIdentity(pending->throwable);
        // Explicit post-clinit transfer; the VM installs the same identity before
        // wrapping non-Error failures (Dalvik Class.cpp:4485-4497).
        environment.ExceptionClear(*thread);
        return object;
    });
    if (android_context != nullptr) {
        impl_->vm->Network().Configure(android_context->network);
    }
    RegisterAndroidAudioTrackStateTable(*impl_->vm, android_context);
    RegisterAndroidSurfaceStreamStateTable(*impl_->vm, android_context);
    if (android_context) {
        android_context->prepare_native_looper = [bridge_state](std::uint64_t token) {
            static_cast<void>(bridge_state->session->PrepareThreadLooper(bridge_state->ProcessThreadForToken(token)));
        };
        android_context->poll_native_looper = [bridge_state](std::uint64_t token,
                                                             const std::function<bool()>& interrupted) {
            bridge_state->session->PollThreadLooper(bridge_state->ProcessThreadForToken(token), interrupted);
        };
        android_context->wake_native_looper = [bridge_state](std::uint64_t token) {
            std::optional<std::uint64_t> thread;
            {
                std::scoped_lock lock(bridge_state->thread_contexts_mutex);
                const auto found = bridge_state->token_to_process_thread.find(token);
                if (found != bridge_state->token_to_process_thread.end()) thread = found->second;
            }
            if (thread) bridge_state->session->WakeThreadLooper(*thread);
        };
        android_context->notify_native_loopers = [bridge_state] { bridge_state->session->NotifyLooperPollers(); };
        android_context->native_thread_for_context = [bridge_state](std::uint64_t token) {
            return bridge_state->ProcessThreadForToken(token);
        };
        android_context->thread_id_for_context = [bridge_state](std::uint64_t token) {
            return bridge_state->ThreadIdForToken(token);
        };
        android_context->thread_nice = [bridge_state](const std::uint64_t caller,
                                                      const std::int32_t tid) -> std::optional<std::int32_t> {
            if (tid < 0) return std::nullopt;
            const auto target = tid == 0
                                    ? bridge_state->ThreadIdForToken(caller)
                                    : (tid == kGuestProcessId ? kGuestMainThreadId : static_cast<std::uint64_t>(tid));
            try {
                const auto state = bridge_state->session->Process().ThreadState().State(target);
                if (state.status != GuestThreadStatus::running) return std::nullopt;
                return state.attributes.nice;
            } catch (const GuestThreadLifecycleError&) {
                return std::nullopt;
            }
        };
        android_context->set_thread_nice = [bridge_state](const std::uint64_t caller, const std::int32_t tid,
                                                          const std::int32_t nice) {
            if (tid < 0) return false;
            const auto target = tid == 0
                                    ? bridge_state->ThreadIdForToken(caller)
                                    : (tid == kGuestProcessId ? kGuestMainThreadId : static_cast<std::uint64_t>(tid));
            try {
                bridge_state->session->Process().ThreadState().UpdateAttributes(target,
                                                                                [nice](auto& a) { a.nice = nice; });
                return true;
            } catch (const GuestThreadLifecycleError&) {
                return false;
            }
        };
        // The Android main thread has a native Looper before Activity/JNI startup.
        static_cast<void>(session.PrepareThreadLooper(kRootThreadId));
    }
    RegisterAndroidValueStateTables(*impl_->vm, android_context);
    RegisterAndroidDatabaseStateTables(*impl_->vm, android_context);
    RegisterAndroidOwnerAttachedStateTable(*impl_->vm, android_context);
    if (android_context != nullptr && android_context->vfs != nullptr) {
        impl_->io_file_system = std::make_unique<DexVmIoVfsAdapter>(*android_context->vfs);
        impl_->vm->IO().SetFileSystem(impl_->io_file_system.get());
    }
    impl_->vm->SetLogger(logger);
    session.Objects().SetRuntimeClassResolver(
        [bridge_state](const JniObjectIdentity identity) -> std::optional<JniObjectIdentity> {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            bool known = bridge_state->model->Contains(identity) ||
                         bridge_state->session->Objects().ObjectArrays().Contains(identity);
            if (!known) {
                try {
                    static_cast<void>(bridge_state->session->Arrays().Kind(identity));
                    known = true;
                } catch (const JniArrayError& error) {
                    if (error.Reason() != JniArrayErrorReason::unknown_object) throw;
                }
            }
            // Do not import unknown external identities: their class resolver
            // uses this registry and would recurse without a storage fact.
            if (!known) return std::nullopt;
            const auto ref = bridge_state->model->FromIdentity(identity);
            const auto java_class = bridge_state->model->ObjectClass(ref);
            if (!java_class.IsValid()) throw DexVmBridgeError("JNI semantic object has no runtime class");
            const auto native_class = bridge_state->JniClassIdentity(java_class);
            // Registration and adoption share the execution lock with GC.
            bridge_state->session->Objects().EnsureRegistered(identity, native_class);
            return native_class;
        });
    impl_->threads = std::make_unique<dx::VmThreadRuntime>(*impl_->vm);
    RegisterAndroidSchedulerStateTable(*impl_->vm, android_context);
    const auto is_assignable = [bridge_state](JniObjectIdentity target, JniObjectIdentity source) {
        return bridge_state->JniAssignable(target, source);
    };
    session.Objects().ObjectArrays().SetAssignability(is_assignable);
    session.Classes().SetExternalClassHooks({
        [bridge_state](JniObjectIdentity identity) { return bridge_state->DescribeJniArrayClass(identity); },
        is_assignable,
        [bridge_state](JniObjectIdentity identity, const std::string& name, const std::string& descriptor,
                       bool is_static) {
            return bridge_state->FindJniArrayMethod(identity, name, descriptor, is_static);
        },
    });
    session.Invocations().SetVirtualDispatch(
        [bridge_state](std::uint64_t thread, JniObjectIdentity dispatch, JniMethodId method, std::uint32_t guest_lr) {
            return bridge_state->SelectJniInstanceTarget(thread, dispatch, method, guest_lr);
        });
    session.Environment().SetReflectionHooks(
        JniReflectionHooks{[bridge_state](std::uint64_t thread, JniReference object) {
                               const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
                               return bridge_state->FromReflectedMethod(thread, object);
                           },
                           [bridge_state](std::uint64_t thread, JniReference object) {
                               const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
                               return bridge_state->FromReflectedField(thread, object);
                           },
                           [bridge_state](std::uint64_t thread, JniReference owner, JniMethodId id, bool is_static) {
                               const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
                               return bridge_state->ToReflectedMethod(thread, owner, id, is_static);
                           },
                           [bridge_state](std::uint64_t thread, JniReference owner, JniFieldId id, bool is_static) {
                               const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
                               return bridge_state->ToReflectedField(thread, owner, id, is_static);
                           }});
    session.Fields().SetAccessHooks(JniFieldAccessHooks{
        [bridge_state](const JniObjectIdentity java_class, const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->EnsureJniClassInitialized(java_class, thread);
        },
        [bridge_state](const JniObjectIdentity object, const JniObjectIdentity, const JniResolvedField& field,
                       const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->GetJniInstanceField(object, field, thread);
        },
        [bridge_state](const JniObjectIdentity object, const JniObjectIdentity, const JniResolvedField& field,
                       const JniValue& value, const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->SetJniInstanceField(object, field, value, thread);
        },
        [bridge_state](const JniObjectIdentity, const JniResolvedField& field, const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->GetJniStaticField(field, thread);
        },
        [bridge_state](const JniObjectIdentity, const JniResolvedField& field, const JniValue& value,
                       const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            return bridge_state->SetJniStaticField(field, value, thread);
        }});
    if (android_context != nullptr) {
        android_context->threads = impl_->threads.get();
        impl_->vm->Monitors().SetNanoTimeSource([android_context] { return android_context->uptime_nanos.load(); });
        impl_->vm->Monitors().SetClockAdvance([android_context](const std::int64_t delta_millis) {
            AdvanceAndroidClock(*android_context, delta_millis * 1'000'000);
        });
        impl_->vm->Monitors().SetRealtimeSource(
            [android_context] { return static_cast<std::int64_t>(android_context->stall_clock->Ticks()); });
        android_context->clock_monitors = &impl_->vm->Monitors();
        android_context->clock_driver = std::this_thread::get_id();
        AttachAndroidClockObserver(*android_context, impl_->vm->ExecutionLock());
    }
    session.Environment().SetThreadDetachGuard([bridge_state](const std::uint64_t thread) {
        const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
        std::uint64_t token{};
        {
            const std::scoped_lock lock(bridge_state->thread_contexts_mutex);
            const auto found = bridge_state->process_thread_to_token.find(thread);
            if (found != bridge_state->process_thread_to_token.end()) token = found->second;
        }
        if (token == 0U) return;
        const auto snapshot = bridge_state->vm->ExecutionSnapshot(bridge_state->vm->ExecutionContext(token));
        // Dalvik Jni.cpp:2880-2891 / Thread.cpp:2013-2029: reject before detaching.
        if (snapshot.frame_depth != 0U || snapshot.native_depth != 0U)
            throw DexVmBridgeError("detaching thread with interp frames");
    });
    session.Environment().SetMonitorHooks(JniMonitorHooks{
        [bridge_state](const JniObjectIdentity identity, const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            if (identity.value == 0U) {
                throw JniMonitorError(JniMonitorErrorReason::invalid_object, "JNI monitor object is null");
            }
            bridge_state->vm->Monitors().Enter(bridge_state->MonitorObject(identity),
                                               bridge_state->ContextForJniThread(thread).Token());
        },
        [bridge_state](const JniObjectIdentity identity, const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            if (identity.value == 0U) {
                throw JniMonitorError(JniMonitorErrorReason::invalid_object, "JNI monitor object is null");
            }
            try {
                bridge_state->vm->Monitors().Exit(bridge_state->MonitorObject(identity),
                                                  bridge_state->ContextForJniThread(thread).Token());
            } catch (const dx::VmJavaThrow&) {
                throw JniMonitorError(JniMonitorErrorReason::not_owner, "JNI monitor exit by non-owner");
            }
        },
        [bridge_state](const std::uint64_t thread) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            std::uint64_t token{};
            {
                const std::scoped_lock lock(bridge_state->thread_contexts_mutex);
                const auto found = bridge_state->process_thread_to_token.find(thread);
                if (found == bridge_state->process_thread_to_token.end()) return std::size_t{};
                token = found->second;
            }
            const auto held = bridge_state->vm->Monitors().HeldCount(token);
            {
                const std::scoped_lock lock(bridge_state->thread_contexts_mutex);
                const auto attached = bridge_state->native_attachments.find(thread);
                if (attached != bridge_state->native_attachments.end()) {
                    bridge_state->vm->DiscardExecutionContext(attached->second);
                    bridge_state->threads->DetachNativeContext(token);
                    bridge_state->native_attachments.erase(attached);
                    bridge_state->process_thread_to_token.erase(thread);
                    bridge_state->token_to_process_thread.erase(token);
                }
            }
            bridge_state->vm->Monitors().ReleaseAll(token);
            return held;
        },
        [] { return std::size_t{}; },
        [bridge_state] {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            bridge_state->vm->Monitors().Shutdown();
            return std::size_t{};
        },
        [bridge_state](const JniObjectIdentity identity) {
            const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
            if (identity.value == 0U) return JniMonitorSnapshot{};
            const auto snapshot = bridge_state->vm->Monitors().Snapshot(bridge_state->MonitorObject(identity));
            std::uint64_t owner_thread{};
            if (snapshot.owner != 0U) {
                owner_thread = bridge_state->ProcessThreadForToken(snapshot.owner);
            }
            return JniMonitorSnapshot{owner_thread, snapshot.recursion, snapshot.waiting, 0, snapshot.shutting_down};
        }});
    impl_->vm->SetGcIntegration(
        dx::InterpreterGcIntegration{[&session](const std::function<void(JniObjectIdentity)>& visit) {
                                         session.Environment().VisitReferenceRoots(visit);
                                     },
                                     [&session, bridge_state](const JniObjectIdentity identity) {
                                         if (const auto found = bridge_state->asset_managers.find(identity.value);
                                             found != bridge_state->asset_managers.end()) {
                                             session.Process().UnregisterAssetManager(found->second);
                                             bridge_state->asset_managers.erase(found);
                                         }
                                         session.Environment().ClearWeakReferencesTo(identity);
                                         session.Objects().ForgetIfRegistered(identity);
                                     },
                                     [android_context](const dx::VmRootVisitor& visit) {
                                         if (android_context) VisitAndroidSessionRoots(*android_context, visit);
                                     }});

    session.Classes().SetMemberLoader([bridge_state](const JniObjectIdentity identity) {
        const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
        bridge_state->PublishDeferredNativeMembers(identity);
    });
    impl_->RegisterDexClasses();

    if (android_context != nullptr) {
        android_context->native_activity = std::make_shared<NativeActivityRuntime>(
            session, android_context,
            [bridge_state](dx::VmObjectRef ref, std::uint64_t thread) {
                return bridge_state->PublishLocal(ref, thread);
            },
            [bridge_state](JniReference ref, std::uint64_t thread) { return bridge_state->FromReference(ref, thread); },
            [bridge_state](std::uint64_t token) { return bridge_state->ProcessThreadForToken(token); },
            [bridge_state](dx::VmObjectRef object) { return bridge_state->AssetManagerObject(object); }, logger);
        session.Invocations().RegisterHandler(
            "activity.current",
            [bridge_state, weak_context = std::weak_ptr<DexVmAndroidContext>(android_context)](
                const JniInvocation& invocation) -> JniValue {
                const auto context = weak_context.lock();
                if (!context || context->threads == nullptr) {
                    throw DexVmBridgeError("activity.current requires a live DexVM");
                }
                const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
                return JniValue{bridge_state->PublishLocal(context->foreground_activity, invocation.thread_id)};
            });
    }

    if (android_context) {
        session.Process().SetDeviceLocaleProvider([android_context] {
            return DeviceLocale(android_context->locale_language, android_context->locale_region);
        });
        session.Process().SetSensorDirectory(android_context->sensor_directory, android_context->sensor_source);
        android_context->sensor_queues = &session.Process().SensorQueues();
        session.Process().SetSurfaceHooks(
            {bridge_state,
             +[](void* owner, std::uint64_t thread, memory::GuestAddress env, SurfaceJavaReference ref) {
                 return static_cast<Impl*>(owner)->SurfaceFromJava(thread, env, ref);
             },
             +[](void* owner, memory::GuestAddress identity, std::shared_ptr<video::VideoFrame> pixels) {
                 const auto& context = static_cast<Impl*>(owner)->android_context;
                 if (!context || !context->rom_windows) throw DexVmBridgeError("Surface producer has no live owner");
                 const auto id = android_intrinsics::WindowId{identity.Value()};
                 const bool opaque = context->rom_windows->system.OpaqueFormat(id);
                 context->rom_windows->system.Post(id, std::move(pixels), false, opaque, false, true);
             },
             {},
             +[](void* owner, std::uint32_t surface) {
                 auto& impl = *static_cast<Impl*>(owner);
                 return impl.android_context &&
                        PaceNativeEglSwap(*impl.android_context, impl.vm->ExecutionLock(), surface);
             },
             +[](void* owner, memory::GuestAddress window, std::uint32_t width, std::uint32_t height) {
                 const auto& context = static_cast<Impl*>(owner)->android_context;
                 if (!context || !context->rom_windows) return window.IsNull() ? std::uint64_t{1} : 0;
                 return context->rom_windows->system.CertifyEgl({window.Value()}, width, height);
             }});
        session.Process().SetMotionEventLookup(
            [events = android_intrinsics::RomInput(android_context).motions](memory::GuestAddress native_ptr) {
                return events->Find(static_cast<int>(native_ptr.Value()));
            });
        session.Process().SetAssetManagerHooks(
            {bridge_state,
             +[](void* owner, std::uint64_t thread, memory::GuestAddress env, AssetManagerJavaReference ref) {
                 return static_cast<Impl*>(owner)->AssetManagerFromJava(thread, env, ref);
             }});
        session.Process().SetBitmapHooks(
            {bridge_state,
             +[](void* owner, std::uint64_t thread, memory::GuestAddress env, BitmapJavaReference ref,
                 AndroidBitmapInfo& info) { return static_cast<Impl*>(owner)->BitmapInfo(thread, env, ref, info); },
             +[](void* owner, std::uint64_t thread, memory::GuestAddress env, BitmapJavaReference ref,
                 memory::GuestAddress& address) {
                 return static_cast<Impl*>(owner)->BitmapLock(thread, env, ref, address);
             },
             +[](void* owner, std::uint64_t thread, memory::GuestAddress env, BitmapJavaReference ref) {
                 return static_cast<Impl*>(owner)->BitmapUnlock(thread, env, ref);
             }});
    }

    if (android_context && !android_context->read_process_memory) {
        impl_->owns_process_memory_reader = true;
        android_context->read_process_memory = [bridge_state,
                                                logged = false]() mutable -> std::optional<GuestProcessMemorySnapshot> {
            const auto memory = bridge_state->session->Process().TryMemorySnapshot();
            if (!memory) return std::nullopt;
            std::uint64_t pages{};
            for (auto count : memory->pages_by_protection)
                pages += count;
            const auto snapshot = MakeVirtualPrivateProcessMemorySnapshot(
                bridge_state->model->AllocatedBytes(), pages * (UINT64_C(1) << memory::kGuestPageBits));
            if (!logged && bridge_state->logger) {
                bridge_state->logger->Write(base::LogLevel::info, "runtime.process_memory",
                                            "using virtual-private-committed process memory model", {},
                                            {{"dalvik_pss_kib", static_cast<std::uint64_t>(snapshot.heaps[0][0])},
                                             {"other_pss_kib", static_cast<std::uint64_t>(snapshot.heaps[2][0])}});
                logged = true;
            }
            return snapshot;
        };
    }

    session.Environment().SetExceptionDescriber([bridge_state](std::uint64_t thread, JniObjectIdentity identity) {
        const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
        const auto context = bridge_state->ContextForJniThread(thread);
        bridge_state->vm->RunInExecutionContext(context, [&] {
            const auto object = bridge_state->model->FromIdentity(identity);
            const auto root = bridge_state->vm->ProtectReferences(std::array{object});
            const auto type = bridge_state->model->ObjectClass(object);
            const auto slot = bridge_state->linker.FindVtableIndex(type, "printStackTrace", "()V");
            if (!slot) return;
            // Dalvik Exception.cpp:564-592 invokes the override and ignores Java exceptions.
            try {
                static_cast<void>(bridge_state->vm->Call(context, bridge_state->linker.Class(type).vtable[*slot],
                                                         std::array{dx::VmValue::Ref(object)}));
            } catch (const dx::VmJavaThrow&) {
            }
        });
    });
    session.Environment().SetThrowableFactory([bridge_state](std::uint64_t thread, JniObjectIdentity type,
                                                             const std::string& message) {
        auto& vm = *bridge_state->vm;
        const dx::VmExecutionLockScope guard(vm.ExecutionLock());
        const std::vector<std::uint8_t> encoded(message.begin(), message.end());
        const auto utf8 = base::Utf16ToUtf8(DecodeJniModifiedUtf8(encoded), base::InvalidUtf16Policy::replace).value();
        JniReference result;
        vm.RunInExecutionContext(bridge_state->ContextForJniThread(thread), [&] {
            const auto object = vm.MakeThrowable(bridge_state->DexClassIdentity(type), utf8);
            result = bridge_state->PublishLocal(object, thread);
        });
        return result;
    });
    session.Classes().SetClassResolver([bridge_state](const std::string& name) -> std::optional<JniObjectIdentity> {
        const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
        const bool is_array = name.starts_with('[');
        if (!is_array && !IsValidJniObjectClassName(name)) return std::nullopt;
        try {
            if (is_array) static_cast<void>(ParseJniFieldDescriptor(name));
            const auto java_class = bridge_state->linker.ResolveDescriptor(is_array ? name : "L" + name + ";");
            bridge_state->linker.EnsureClassLinked(java_class);
            if (is_array) return bridge_state->JniClassIdentity(java_class);
            return bridge_state->RegisterClassForNative(java_class);
        } catch (const JniSignatureError&) {
            return std::nullopt;
        } catch (const dx::JavaLinkageError& error) {
            const auto error_class = bridge_state->linker.ResolveDescriptor(error.Descriptor());
            const auto thread = bridge_state->ProcessThreadForToken(bridge_state->vm->CurrentContextToken());
            bridge_state->session->Environment().ThrowNew(thread, bridge_state->RegisterClassForNative(error_class),
                                                          error.what());
            return std::nullopt;
        } catch (const dx::DexVmError& error) {
            if (error.Reason() == dx::DexVmErrorReason::unknown_class) return std::nullopt;
            throw;
        }
    });
    session.Classes().SetFindClassResolver([bridge_state](std::uint64_t thread,
                                                          const std::string& name) -> std::optional<JniObjectIdentity> {
        auto& vm = *bridge_state->vm;
        const dx::VmExecutionLockScope guard(vm.ExecutionLock());
        std::optional<JniObjectIdentity> result;
        vm.RunInExecutionContext(bridge_state->ContextForJniThread(thread), [&] {
            try {
                auto loader = vm.JniClassLoader();
                if (!loader) loader = vm.ClassLoaders().RoleOf(vm.ClassLoaders().SystemLoader());
                const bool is_array = name.starts_with('[');
                auto class_name = name;
                if (is_array) {
                    static_cast<void>(ParseJniFieldDescriptor(class_name));
                } else {
                    // Dalvik's non-bootstrap lookup reaches ClassLoader.loadClass via dvmDescriptorToDot.
                    if (loader && *loader != dx::kBootstrapLoader) std::ranges::replace(class_name, '.', '/');
                    if (!IsValidJniObjectClassName(class_name)) return;
                }
                const auto type =
                    vm.Linker().ResolveDescriptor(is_array ? class_name : "L" + class_name + ";", loader.value());
                result = is_array ? bridge_state->JniClassIdentity(type) : bridge_state->RegisterClassForNative(type);
            } catch (const JniSignatureError&) {
            } catch (const dx::VmJavaThrow& error) {
                const auto throwable =
                    error.existing.IsValid() ? error.existing : vm.MakeThrowable(error.descriptor, error.message);
                bridge_state->session->Environment().Throw(thread, bridge_state->PublishLocal(throwable, thread));
            } catch (const dx::JavaLinkageError& error) {
                const auto throwable = vm.MakeThrowable(error.Descriptor(), error.what());
                bridge_state->session->Environment().Throw(thread, bridge_state->PublishLocal(throwable, thread));
            }
        });
        return result;
    });
    session.Environment().SetObjectAllocationHook([bridge_state](std::uint64_t thread, JniReference java_class) {
        const dx::VmExecutionLockScope guard(bridge_state->vm->ExecutionLock());
        return bridge_state->AllocJniObject(thread, java_class);
    });
    if (android_context && std::ranges::any_of(platform_catalog, [](const auto& declaration) {
            return declaration.descriptor == "Landroid/os/MessageQueue;";
        })) {
        auto& vm = *impl_->vm;
        if (android_context->sealed_apk_bytes.owner) {
            vm.ClassLoaders().SetApplicationLoaderFactory([&vm, path = android_context->package_resource_path] {
                auto& linker = vm.Linker();
                const auto type = linker.ResolveDescriptor("Landroid/app/ApplicationLoaders;");
                const auto get = linker.FindDirectMethod(type, "getDefault", "()Landroid/app/ApplicationLoaders;");
                if (!get) throw DexVmBridgeError("ApplicationLoaders.getDefault is unavailable");
                const auto owner = vm.Call(*get, {});
                if (owner.exception.IsValid())
                    throw dx::VmJavaThrow{linker.Class(owner.exception_class).descriptor, owner.exception_message,
                                          owner.exception};
                const auto apk = vm.NewStringUtf8(path);
                const auto roots = vm.ProtectReferences(std::array{owner.value.ref, apk});
                return android_intrinsics::CallAndroidMethod(
                           vm, owner.value.ref, "getClassLoader",
                           "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)Ljava/lang/ClassLoader;",
                           {dx::VmValue::Ref(apk), dx::VmValue::Ref(vm.NewStringUtf8("/data/app-lib")),
                            dx::VmValue::Ref(dx::VmObjectRef{})})
                    .ref;
            });
        }
        if (!android_context->standalone_dex_path.empty()) {
            vm.ClassLoaders().SetApplicationLoaderFactory([&vm] { return vm.ClassLoaders().SystemLoader(); });
        }
        session.Process().SetLooperDeadline([bridge_state](std::uint64_t tid) -> std::uint64_t {
            std::uint64_t token{};
            {
                std::scoped_lock lock(bridge_state->thread_contexts_mutex);
                auto it = bridge_state->process_thread_to_token.find(tid);
                if (it == bridge_state->process_thread_to_token.end()) return 0;
                token = it->second;
            }
            return bridge_state->vm->ExecutionDeadlineNs(token);
        });
        session.Process().SetSignalObserver([&vm] { vm.NotifyNativeSignal(); });
        try {
            PrepareAndroidMainLooper(*impl_->vm, android_context);
            if (android_context->sealed_apk_bytes.owner || !android_context->standalone_dex_path.empty()) {
                const auto loader = vm.ClassLoaders().ApplicationLoader();
                const auto thread = vm.Threads().CurrentThreadObject();
                static_cast<void>(android_intrinsics::CallAndroidMethod(
                    vm, thread, "setContextClassLoader", "(Ljava/lang/ClassLoader;)V", {dx::VmValue::Ref(loader)}));
            }
        } catch (...) {
            // The process outlives this constructor's VM state when startup fails.
            session.Process().SetLooperDeadline({});
            session.Process().SetSignalObserver({});
            android_context->threads = nullptr;
            android_context->clock_monitors = nullptr;
            android_context->prepare_native_looper = {};
            android_context->poll_native_looper = {};
            android_context->wake_native_looper = {};
            android_context->notify_native_loopers = {};
            android_context->sensor_queues = nullptr;
            android_context->java_sensor_queues.clear();
            android_context->native_thread_for_context = {};
            android_context->thread_id_for_context = {};
            android_context->thread_nice = {};
            android_context->set_thread_nice = {};
            session.Environment().SetThreadDetachGuard({});
            session.Environment().SetMonitorHooks({});
            session.Environment().SetReflectionHooks({});
            session.Invocations().SetVirtualDispatch({});
            session.DirectBuffers() = {};
            session.Environment().SetObjectAllocationHook({});
            session.Environment().SetExceptionDescriber({});
            session.Environment().SetThrowableFactory({});
            session.Classes().SetClassResolver({});
            session.Classes().SetFindClassResolver({});
            session.Classes().SetExternalClassHooks({});
            session.Classes().SetMemberLoader({});
            session.Objects().ObjectArrays().SetAssignability({});
            session.Objects().SetRuntimeClassResolver({});
            session.Fields().SetAccessHooks({});
            throw;
        }
    }
    session.Process().SetStringBackend(impl_->model.get());
}

std::unique_ptr<dx::NativeCleanupScope> DexVmGuestBridge::EnterResourceCleanup() {
    class Scope final : public dx::NativeCleanupScope {
    public:
        Scope(JniEnvironment& environment, const std::uint64_t thread, base::Logger* logger)
            : environment_(environment), thread_(thread), logger_(logger),
              original_(environment.ExceptionOccurred(thread)) {
            environment_.ExceptionClear(thread_);
        }

        ~Scope() override {
            try {
                // Any cleanup exception has already propagated to its caller;
                // never let it replace the saved native-side first exception.
                environment_.ExceptionClear(thread_);
                if (!original_.IsNull()) {
                    environment_.Throw(thread_, original_);
                    environment_.DeleteLocalRef(thread_, original_);
                }
            } catch (const std::exception& error) {
                if (logger_) logger_->Write(base::LogLevel::error, "runtime.dexvm.native_cleanup", error.what());
            }
        }

    private:
        JniEnvironment& environment_;
        std::uint64_t thread_;
        base::Logger* logger_;
        JniReference original_;
    };

    return std::make_unique<Scope>(impl_->session->Environment(),
                                   impl_->ProcessThreadForToken(impl_->vm->CurrentContextToken()), impl_->logger);
}

DexVmGuestBridge::~DexVmGuestBridge() {
    if (impl_->vm) {
        // Clearing waits for a getprop in flight, which needs the execution lock.
        const auto depth = impl_->vm->ExecutionLock().ReleaseForBlocking(false);
        impl_->session->Process().VirtualProcesses().SetSystemPropertySource({});
        impl_->vm->ExecutionLock().ReacquireAfterBlocking(depth, false);
    }
    if (impl_->android_context && impl_->owns_process_memory_reader) impl_->android_context->read_process_memory = {};
    if (impl_->android_context) {
        impl_->android_context->obb_mounts.reset();
        ShutdownAndroidScheduler(*impl_->android_context);
    }
    if (impl_->threads) impl_->threads->Shutdown();
    if (impl_->android_context) impl_->android_context->clock_monitors = nullptr;
    if (impl_->vm) impl_->vm->SetClassInitializationPendingSource({});
    impl_->session->Process().SetLooperDeadline({});
    impl_->session->Process().SetSignalObserver({});
    impl_->session->Process().SetBitmapHooks({});
    if (impl_->android_context) {
    }
    impl_->session->Process().SetDeviceLocaleProvider({});
    impl_->session->Process().SetSurfaceHooks({});
    impl_->session->Process().SetMotionEventLookup({});
    impl_->session->Process().SetAssetManagerHooks({});
    for (const auto& [_, manager] : impl_->asset_managers)
        impl_->session->Process().UnregisterAssetManager(manager);
    impl_->asset_managers.clear();
    if (impl_->android_context) {
        for (const auto& [_, bitmap] : impl_->android_context->bitmaps) {
            if (!bitmap.pixels) continue;
            try {
                bitmap.pixels->AbortLocks();
            } catch (const std::exception& error) {
                if (impl_->logger) impl_->logger->Write(base::LogLevel::error, "runtime.bitmap_ndk", error.what());
            }
        }
        impl_->android_context->bitmap_lock_roots.clear();
    }

    if (impl_->android_context) {
        impl_->android_context->resource_natives.reset();
        if (impl_->vm) ShutdownPendingIntents(*impl_->vm, *impl_->android_context);
    }
    if (impl_->android_context) ReleaseAndroidSurfaceStreams(*impl_->android_context);
    ReleaseAndroidDatabaseResources(impl_->android_context);
    if (impl_->vm && impl_->session->Running() && !impl_->session->NativeExitCode()) {
        try {
            impl_->vm->ReleaseGuestNativeResources(true);
        } catch (const dx::VmJavaThrow& error) {
            if (impl_->logger)
                impl_->logger->Write(base::LogLevel::error, "runtime.dexvm.native_cleanup",
                                     error.descriptor + ": " + error.message);
        } catch (const std::exception& error) {
            if (impl_->logger)
                impl_->logger->Write(base::LogLevel::error, "runtime.dexvm.native_cleanup", error.what());
        }
    }
    if (impl_->android_context) {
        ReleaseAndroidRasterResources(*impl_->android_context);
        impl_->android_context->native_activity.reset();
        impl_->android_context->threads = nullptr;
        impl_->android_context->prepare_native_looper = {};
        impl_->android_context->poll_native_looper = {};
        impl_->android_context->wake_native_looper = {};
        impl_->android_context->notify_native_loopers = {};
        impl_->android_context->sensor_queues = nullptr;
        impl_->android_context->java_sensor_queues.clear();
        impl_->android_context->native_thread_for_context = {};
        impl_->android_context->thread_id_for_context = {};
        impl_->android_context->thread_nice = {};
        impl_->android_context->set_thread_nice = {};
    }
    if (impl_->session) {
        impl_->session->Process().SetStringBackend(nullptr);
        impl_->session->Environment().SetThreadDetachGuard({});
        impl_->session->Environment().SetMonitorHooks({});
        impl_->session->Environment().SetReflectionHooks({});
        impl_->session->Invocations().SetVirtualDispatch({});
        impl_->session->DirectBuffers() = {};
        impl_->session->Environment().SetObjectAllocationHook({});
        impl_->session->Classes().SetClassResolver({});
        impl_->session->Classes().SetFindClassResolver({});
        impl_->session->Classes().SetExternalClassHooks({});
        impl_->session->Classes().SetMemberLoader({});
        impl_->session->Environment().SetExceptionDescriber({});
        impl_->session->Environment().SetThrowableFactory({});
        impl_->session->Objects().ObjectArrays().SetAssignability({});
        impl_->session->Objects().SetRuntimeClassResolver({});
        impl_->session->Fields().SetAccessHooks({});
    }
}

dexvm::Interpreter& DexVmGuestBridge::Vm() noexcept {
    return *impl_->vm;
}

dexvm::VmThreadRuntime& DexVmGuestBridge::Threads() noexcept {
    return *impl_->threads;
}

dexvm::DexClassLinker& DexVmGuestBridge::Linker() noexcept {
    return impl_->linker;
}

dexvm::JavaObjectModel& DexVmGuestBridge::Model() noexcept {
    return *impl_->model;
}

AndroidGuestCallSession& DexVmGuestBridge::Session() noexcept {
    return *impl_->session;
}

JniReference DexVmGuestBridge::PublishLocal(const dexvm::VmObjectRef ref) {
    return impl_->PublishLocal(ref);
}

dexvm::VmObjectRef DexVmGuestBridge::FromReference(const JniReference reference) {
    return impl_->FromReference(reference, kRootThreadId);
}

std::optional<JniObjectIdentity> DexVmGuestBridge::RegisteredClassIdentity(const dexvm::DexClassId java_class) const {
    const auto found = impl_->class_identities.find(java_class.Value());
    if (found == impl_->class_identities.end()) return std::nullopt;
    return found->second;
}

dexvm::VmValue DexVmGuestBridge::Invoke(const dexvm::LinkedMethod& method, const dexvm::VmObjectRef receiver,
                                        const std::span<const dexvm::VmValue> arguments) {
    return impl_->InvokeNative(method, receiver, arguments);
}

void DexVmGuestBridge::AttachThread(const std::uint64_t guest_thread_id, const std::uint64_t execution_token) {
    if (guest_thread_id < 2U) {
        throw DexVmBridgeError("DexVM child thread id is invalid");
    }
    const std::scoped_lock lock(impl_->thread_contexts_mutex);
    impl_->java_thread_tokens.emplace(execution_token);
}

bool DexVmGuestBridge::AnySignalPending() const noexcept {
    return impl_->session->Process().AnySignalPending();
}

std::uint64_t DexVmGuestBridge::SignalThread(const std::uint64_t execution_token) const {
    return impl_->SignalThread(execution_token);
}

bool DexVmGuestBridge::SignalDeliverable(const std::uint64_t native_thread) const {
    return impl_->session->Process().SignalDeliverable(native_thread);
}

void DexVmGuestBridge::DeliverSignals(const std::uint64_t execution_token) {
    impl_->DeliverSignals(execution_token);
}

void DexVmGuestBridge::DetachThread(const std::uint64_t guest_thread_id, const std::uint64_t execution_token) noexcept {
    static_cast<void>(guest_thread_id);
    if (impl_->android_context) {
        auto& egl = impl_->android_context->egl;
        {
            std::scoped_lock lock(egl.pace_mutex);
            egl.producers.erase(std::this_thread::get_id());
            egl.swap_timing.erase(std::this_thread::get_id());
        }
        egl.pace_changed.notify_all();
    }
    // SignalThread returns the process identity after releasing thread_contexts_mutex.
    if (const auto tid = impl_->SignalThread(execution_token); tid != 0U)
        impl_->session->Process().OnEglThreadExit(tid);
    // A monitor snapshot may prepare this context from another host. Finish
    // that preparation before retiring its token and native resources.
    const std::scoped_lock preparing(impl_->native_preparation_mutex);
    std::uint64_t process_thread{};
    {
        const std::scoped_lock lock(impl_->thread_contexts_mutex);
        impl_->java_thread_tokens.erase(execution_token);
        if (const auto identity = impl_->token_to_tid.find(execution_token); identity != impl_->token_to_tid.end()) {
            const auto tid = identity->second;
            if (!impl_->token_to_process_thread.contains(execution_token)) {
                auto& threads = impl_->session->Process().ThreadState();
                try {
                    threads.RequestExit(tid, 0);
                    static_cast<void>(threads.CompleteExit(tid));
                    static_cast<void>(threads.Reap(tid));
                } catch (const GuestThreadLifecycleError&) {
                }
            }
            impl_->tid_to_token.erase(tid);
            impl_->token_to_tid.erase(identity);
        }
        const auto found = impl_->token_to_process_thread.find(execution_token);
        if (found == impl_->token_to_process_thread.end()) return;
        process_thread = found->second;
    }
    impl_->session->ReleaseDexVmThread(process_thread);
    const std::scoped_lock lock(impl_->thread_contexts_mutex);
    impl_->token_to_process_thread.erase(execution_token);
    impl_->process_thread_to_token.erase(process_thread);
    impl_->process_thread_slots.erase(process_thread);
}

}  // namespace ogplay::runtime
