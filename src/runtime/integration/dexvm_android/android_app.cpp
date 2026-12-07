#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#include "ogplay/loader/dex.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/dexvm/class_name_codec.h"
#include "ogplay/loader/binary_xml.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/integration/native_activity_runtime.h"

#include "catalog.h"
#include "rom_activity.h"
#include "rom_window.h"

namespace ogplay::runtime::android_intrinsics {

namespace {
void RequireNotificationPackage(dx::IntrinsicContext& call, const Context& context) {
    if (!call.arguments[0].ref.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "packageName"};
    if (call.vm.StringUtf8(call.arguments[0].ref) != context->package_name) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.notification_cancel", 0);
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                              "notification access is limited to the current application"};
    }
}
}  // namespace

namespace {
std::uint16_t ActivityFactSlot(dx::Interpreter& vm, dx::VmObjectRef object, const char* name, const char* type) {
    const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(object), name, type);
    if (!field) throw std::logic_error("ROM activity fact field is unavailable: " + std::string(name));
    return vm.Linker().Field(*field).slot;
}

dx::VmValue ActivityMemoryInfo(dx::IntrinsicContext& call, const Context& context) {
    const auto info = dx::IntrinsicCall(call).NonNullRef(0, "outInfo");
    if (!context->memory_snapshot) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.activity_memory_query", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "guest memory facts are not installed"};
    }
    const auto& memory = *context->memory_snapshot;
    const auto& policy = memory.pressure;
    constexpr std::uint64_t kBytesPerKiB = 1024;
    const auto available = memory.AvailableBytes();
    const auto threshold = policy.home_kb * kBytesPerKiB;
    const auto cached = policy.cached_kb * kBytesPerKiB;
    const auto slots = call.vm.Model().InstanceSlots(info);
    for (const auto& [name, value] : std::array{
             std::pair{"availMem", available},
             std::pair{"totalMem", memory.TotalBytes()},
             std::pair{"threshold", threshold},
             std::pair{"hiddenAppThreshold", cached},
             std::pair{"secondaryServerThreshold", policy.service_kb * kBytesPerKiB},
             std::pair{"visibleAppThreshold", policy.visible_kb * kBytesPerKiB},
             std::pair{"foregroundAppThreshold", policy.foreground_kb * kBytesPerKiB},
         }) {
        const auto slot = ActivityFactSlot(call.vm, info, name, "J");
        slots[slot] = {static_cast<std::uint32_t>(value), dx::SlotTag::wide_lo};
        slots[slot + 1U] = {static_cast<std::uint32_t>(value >> 32U), dx::SlotTag::wide_hi};
    }
    slots[ActivityFactSlot(call.vm, info, "lowMemory", "Z")] = {
        available < threshold + (cached - threshold) / 2U ? 1U : 0U, dx::SlotTag::cat1};
    return dx::VmValue::Void();
}

dx::VmValue RunningAppProcesses(dx::IntrinsicContext& call, const Context& context) {
    auto& vm = call.vm;
    const auto package = vm.NewStringUtf8(context->package_name);
    const auto package_root = vm.ProtectReferences(std::array{package});
    const auto packages = vm.Model().NewObjectArray(vm.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                    vm.Linker().ResolveDescriptor("Ljava/lang/String;"), 1);
    const auto packages_root = vm.ProtectReferences(std::array{packages});
    vm.Model().SetObjectElement(packages, 0, package);
    const auto name =
        context->application_process_name.empty() ? package : vm.NewStringUtf8(context->application_process_name);
    const auto info = NewPlatformObject(
        vm, "Landroid/app/ActivityManager$RunningAppProcessInfo;", "(Ljava/lang/String;I[Ljava/lang/String;)V",
        {dx::VmValue::Ref(name), dx::VmValue::Int(kGuestProcessId), dx::VmValue::Ref(packages)});
    const auto info_root = vm.ProtectReferences(std::array{info});
    const auto* activities = context->rom_activities.get();
    const std::span<const RomActivityState::Record> stack =
        activities ? std::span<const RomActivityState::Record>(activities->stack)
                   : std::span<const RomActivityState::Record>{};
    const bool top = !stack.empty() && !stack.back().stopped;
    const bool visible = std::ranges::any_of(stack, [](const auto& activity) { return activity.visible; });
    const auto importance = top ? 100U : visible ? 200U : 400U;
    const auto slots = vm.Model().InstanceSlots(info);
    for (const auto& [field, value] : std::array{
             std::pair{"uid", context->application_uid},
             std::pair{"flags", stack.empty() ? 0U : 4U},
             std::pair{"importance", importance},
             std::pair{"lru", importance == 400U ? 1U : 0U},
         })
        slots[ActivityFactSlot(vm, info, field, "I")] = {value, dx::SlotTag::cat1};
    const auto list = NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
    static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
    return dx::VmValue::Ref(list);
}
}  // namespace

Decl Declare_local_BackupService_Class(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalBackupService;",
                                                    "Landroid/app/backup/IBackupManager$Stub;");
    // There is deliberately no backup transport, queue or restore session.
    const auto disabled = [](dx::IntrinsicContext& call) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.backup_disabled", 0);
    };
    builder.VirtualMethod("dataChanged", "(Ljava/lang/String;)V", [disabled](dx::IntrinsicContext& call) {
        disabled(call);
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("beginRestoreSession",
                          "(Ljava/lang/String;Ljava/lang/String;)Landroid/app/backup/IRestoreSession;",
                          [disabled](dx::IntrinsicContext& call) {
                              disabled(call);
                              return dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"acknowledgeFullBackupOrRestore",
                       "(IZLjava/lang/String;Ljava/lang/String;Landroid/app/backup/IFullBackupRestoreObserver;)V"},
             std::pair{"backupNow", "()V"},
             std::pair{"fullBackup", "(Landroid/os/ParcelFileDescriptor;ZZZZZ[Ljava/lang/String;)V"},
             std::pair{"fullRestore", "(Landroid/os/ParcelFileDescriptor;)V"},
             std::pair{"getConfigurationIntent", "(Ljava/lang/String;)Landroid/content/Intent;"},
             std::pair{"getCurrentTransport", "()Ljava/lang/String;"},
             std::pair{"getDestinationString", "(Ljava/lang/String;)Ljava/lang/String;"},
             std::pair{"hasBackupPassword", "()Z"},
             std::pair{"isBackupEnabled", "()Z"},
             std::pair{"listAllTransports", "()[Ljava/lang/String;"},
             std::pair{"selectBackupTransport", "(Ljava/lang/String;)Ljava/lang/String;"},
             std::pair{"setAutoRestore", "(Z)V"},
             std::pair{"setBackupEnabled", "(Z)V"},
             std::pair{"setBackupPassword", "(Ljava/lang/String;Ljava/lang/String;)Z"},
             std::pair{"setBackupProvisioned", "(Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "BACKUP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"agentConnected", "(Ljava/lang/String;Landroid/os/IBinder;)V"},
             std::pair{"agentDisconnected", "(Ljava/lang/String;)V"},
             std::pair{"opComplete", "(I)V"},
             std::pair{"restoreAtInstall", "(Ljava/lang/String;I)V"},
             std::pair{"clearBackupData", "(Ljava/lang/String;Ljava/lang/String;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    return std::move(builder).Build();
}

namespace {

using AppOpsState = DexVmAndroidContext::AppOpsState;

constexpr char kAppOpsManager[] = "Landroid/app/AppOpsManager;";
constexpr char kProcess[] = "Landroid/os/Process;";

dx::VmValue AppOpsCallResult(dx::Interpreter& vm, const dx::VmCallOutcome& outcome) {
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    return outcome.value;
}

std::int32_t AppOpsConstant(dx::Interpreter& vm, const char* name, const char* owner = kAppOpsManager) {
    auto& linker = vm.Linker();
    const auto type = linker.ResolveDescriptor(owner);
    static_cast<void>(AppOpsCallResult(vm, vm.EnsureClassInitialized(type)));
    const auto field = linker.FindFieldRecursive(type, name, "I");
    if (!field) throw std::logic_error("AppOps constant is unavailable: " + std::string(name));
    const auto& definition = linker.Field(*field);
    return static_cast<std::int32_t>(linker.Class(definition.owner).static_storage[definition.slot]);
}

std::int32_t AppOpsStaticInt(dx::Interpreter& vm, const char* owner, const char* method, std::int32_t value) {
    auto& linker = vm.Linker();
    const auto entry = linker.FindDirectMethod(linker.ResolveDescriptor(owner), method, "(I)I");
    if (!entry) throw std::logic_error("AppOps Java method is unavailable: " + std::string(method));
    return AppOpsCallResult(vm, vm.Call(*entry, std::array{dx::VmValue::Int(value)})).AsInt();
}

std::int32_t VerifyAppOp(dx::Interpreter& vm, dx::VmValue argument) {
    const auto op = argument.AsInt();
    if (op < 0 || op >= AppOpsConstant(vm, "_NUM_OP"))
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Bad operation #" + std::to_string(op)};
    return op;
}

AppOpsState::Package AppOpsPackage(dx::Interpreter& vm, std::int32_t uid, dx::VmObjectRef package) {
    if (uid == 0) return {uid, u"root"};
    if (uid == AppOpsConstant(vm, "SHELL_UID", kProcess)) return {uid, u"com.android.shell"};
    return {uid, package.IsValid() ? vm.Model().StringValue(package) : std::u16string{}};
}

bool ValidateAppOpsPackage(dx::Interpreter& vm, const AppOpsState::Package& package) {
    const auto& [uid, name] = package;
    if (uid == 0) return true;
    const auto user = AppOpsStaticInt(vm, "Landroid/os/UserHandle;", "getUserId", uid);
    const auto pm = GetLocalServiceInterface(vm, "package", "Landroid/content/pm/IPackageManager$Stub;",
                                             "Landroid/content/pm/IPackageManager;");
    const auto package_name = vm.Model().NewString(name);
    const auto package_uid = CallAndroidMethod(vm, pm, "getPackageUid", "(Ljava/lang/String;I)I",
                                               {dx::VmValue::Ref(package_name), dx::VmValue::Int(user)})
                                 .AsInt();
    // ApplicationPackageManager converts the local PMS's negative result to NameNotFoundException.
    if (package_uid >= 0) return package_uid == uid;
    return name == u"media" && uid == AppOpsConstant(vm, "MEDIA_UID", kProcess);
}

AppOpsState::Client& AppOpsClient(AppOpsState& state, dx::VmObjectRef token) {
    if (!token.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "token"};
    const auto client =
        std::ranges::find_if(state.clients, [&](const auto& entry) { return entry.second.token == token; });
    if (client == state.clients.end())
        throw dx::VmJavaThrow{"Ljava/lang/ClassCastException;", "Not an AppOps client token"};
    return client->second;
}

dx::VmValue NoteOrStartAppOp(dx::IntrinsicContext& call, const Context& context, bool start) {
    auto& vm = call.vm;
    const auto op_args = call.arguments.subspan(start ? 1 : 0);
    const auto op = VerifyAppOp(vm, op_args[0]);
    const auto package = AppOpsPackage(vm, op_args[1].AsInt(), op_args[2].ref);
    if (!ValidateAppOpsPackage(vm, package)) return dx::VmValue::Int(AppOpsConstant(vm, "MODE_ERRORED"));

    const auto allowed = AppOpsConstant(vm, "MODE_ALLOWED");
    const auto switch_op = AppOpsStaticInt(vm, kAppOpsManager, "opToSwitch", op);
    const auto default_mode = AppOpsStaticInt(vm, kAppOpsManager, "opToDefaultMode", op);
    const auto switch_default =
        switch_op == op ? default_mode : AppOpsStaticInt(vm, kAppOpsManager, "opToDefaultMode", switch_op);
    auto& state = context->app_ops;
    auto* client = start ? &AppOpsClient(state, call.arguments[0].ref) : nullptr;
    const AppOpsState::OperationKey key{package, op};
    auto& operation = state.operations.try_emplace(key, AppOpsState::Operation{default_mode}).first->second;
    const auto mode =
        state.operations
            .try_emplace(AppOpsState::OperationKey{package, switch_op}, AppOpsState::Operation{switch_default})
            .first->second.mode;
    if (!start) operation.duration = 0;
    const auto now = context->WallTimeMillis();
    if (mode != allowed) {
        operation.reject_time = now;
        return dx::VmValue::Int(mode);
    }
    if (!start || operation.nesting == 0) {
        operation.time = now;
        operation.reject_time = 0;
        operation.duration = start ? -1 : 0;
    }
    if (client) {
        ++client->started[key];
        ++operation.nesting;
    }
    return dx::VmValue::Int(allowed);
}

dx::VmValue FinishAppOp(dx::IntrinsicContext& call, const Context& context) {
    auto& vm = call.vm;
    const auto op = VerifyAppOp(vm, call.arguments[1]);
    const auto package_ref = call.arguments[3].ref;
    const auto package = AppOpsPackage(vm, call.arguments[2].AsInt(), package_ref);
    if (!ValidateAppOpsPackage(vm, package)) return dx::VmValue::Void();

    auto& state = context->app_ops;
    auto& client = AppOpsClient(state, call.arguments[0].ref);
    const AppOpsState::OperationKey key{package, op};
    const auto started = client.started.find(key);
    if (started == client.started.end())
        throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;",
                              "Operation not started: uid" + std::to_string(package.first) +
                                  " pkg=" + (package_ref.IsValid() ? vm.StringUtf8(package_ref) : "null") +
                                  " op=" + std::to_string(op)};
    auto& operation = state.operations.at(key);
    if (--started->second == 0) client.started.erase(started);
    if (--operation.nesting == 0) {
        operation.duration = static_cast<std::int32_t>(context->WallTimeMillis() - operation.time);
        operation.time += operation.duration;
    }
    return dx::VmValue::Void();
}

dx::VmValue SetAppOpMode(dx::IntrinsicContext& call, const Context& context) {
    auto& vm = call.vm;
    const auto op = AppOpsStaticInt(vm, kAppOpsManager, "opToSwitch", VerifyAppOp(vm, call.arguments[0]));
    const auto package_ref = call.arguments[2].ref;
    const auto package = AppOpsPackage(vm, call.arguments[1].AsInt(), package_ref);
    if (!ValidateAppOpsPackage(vm, package)) return dx::VmValue::Void();
    const auto default_mode = AppOpsStaticInt(vm, kAppOpsManager, "opToDefaultMode", op);
    const auto mode = call.arguments[3].AsInt();
    auto& state = context->app_ops;
    const auto entry =
        state.operations.try_emplace(AppOpsState::OperationKey{package, op}, AppOpsState::Operation{default_mode})
            .first;
    auto& operation = entry->second;
    if (operation.mode == mode) return dx::VmValue::Void();
    operation.mode = mode;
    if (mode == default_mode && operation.time == 0 && operation.reject_time == 0 && operation.nesting == 0)
        state.operations.erase(entry);

    std::vector<dx::VmObjectRef> callbacks;
    for (const auto& watch : state.watches)
        if (watch.op == op) callbacks.push_back(watch.callback);
    if (package_ref.IsValid()) {
        const auto name = vm.Model().StringChars(package_ref);
        for (const auto& watch : state.watches)
            if (watch.package && *watch.package == name) callbacks.push_back(watch.callback);
    }
    // Snapshot before calling Java so observers can reenter and change registrations.
    const auto roots = vm.ProtectReferences(callbacks);
    for (const auto callback : callbacks) {
        try {
            static_cast<void>(CallAndroidMethod(vm, callback, "opChanged", "(ILjava/lang/String;)V",
                                                {dx::VmValue::Int(op), dx::VmValue::Ref(package_ref)}));
        } catch (const dx::VmJavaThrow& error) {
            if (error.descriptor != "Landroid/os/RemoteException;") throw;
        }
    }
    return dx::VmValue::Void();
}

}  // namespace

Decl Declare_local_AppOpsService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalAppOpsService;",
                                                    "Lcom/android/internal/app/IAppOpsService$Stub;");
    builder.VirtualMethod("checkPackage", "(ILjava/lang/String;)I", [](dx::IntrinsicContext& call) {
        const auto package = AppOpsPackage(call.vm, call.arguments[0].AsInt(), call.arguments[1].ref);
        return dx::VmValue::Int(
            AppOpsConstant(call.vm, ValidateAppOpsPackage(call.vm, package) ? "MODE_ALLOWED" : "MODE_ERRORED"));
    });
    builder.VirtualMethod("checkOperation", "(IILjava/lang/String;)I", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto op = VerifyAppOp(vm, call.arguments[0]);
        const auto switch_op = AppOpsStaticInt(vm, kAppOpsManager, "opToSwitch", op);
        const auto package = AppOpsPackage(vm, call.arguments[1].AsInt(), call.arguments[2].ref);
        const auto& operations = context->app_ops.operations;
        const auto entry = operations.find({package, switch_op});
        return dx::VmValue::Int(entry != operations.end() ? entry->second.mode
                                                          : AppOpsStaticInt(vm, kAppOpsManager, "opToDefaultMode", op));
    });
    builder.VirtualMethod("noteOperation", "(IILjava/lang/String;)I",
                          [context](dx::IntrinsicContext& call) { return NoteOrStartAppOp(call, context, false); });
    builder.VirtualMethod("startOperation", "(Landroid/os/IBinder;IILjava/lang/String;)I",
                          [context](dx::IntrinsicContext& call) { return NoteOrStartAppOp(call, context, true); });
    builder.VirtualMethod("finishOperation", "(Landroid/os/IBinder;IILjava/lang/String;)V",
                          [context](dx::IntrinsicContext& call) { return FinishAppOp(call, context); });
    builder.VirtualMethod(
        "getToken", "(Landroid/os/IBinder;)Landroid/os/IBinder;", [context](dx::IntrinsicContext& call) {
            const auto client = dx::IntrinsicCall(call).NonNullRef(0, "clientToken");
            auto& clients = context->app_ops.clients;
            if (const auto entry = clients.find(client); entry != clients.end())
                return dx::VmValue::Ref(entry->second.token);
            const auto token = NewPlatformObject(call.vm, "Landroid/os/Binder;", "()V", {});
            return dx::VmValue::Ref(clients.try_emplace(client, AppOpsState::Client{token, {}}).first->second.token);
        });
    builder.VirtualMethod(
        "startWatchingMode", "(ILjava/lang/String;Lcom/android/internal/app/IAppOpsCallback;)V",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto op = call.arguments[0].AsInt();
            const auto switch_op =
                op == AppOpsConstant(vm, "OP_NONE") ? op : AppOpsStaticInt(vm, kAppOpsManager, "opToSwitch", op);
            const auto package = call.arguments[1].ref;
            const auto callback = call.arguments[2].ref;
            const auto binder = CallAndroidMethod(vm, callback, "asBinder", "()Landroid/os/IBinder;").ref;
            auto& watches = context->app_ops.watches;
            const auto prior = std::ranges::find(watches, binder, &AppOpsState::Watch::binder);
            watches.push_back({binder, prior == watches.end() ? callback : prior->callback, switch_op,
                               package.IsValid() ? std::optional(vm.Model().StringValue(package)) : std::nullopt});
            return dx::VmValue::Void();
        });
    builder.VirtualMethod(
        "stopWatchingMode", "(Lcom/android/internal/app/IAppOpsCallback;)V", [context](dx::IntrinsicContext& call) {
            const auto binder =
                CallAndroidMethod(call.vm, call.arguments[0].ref, "asBinder", "()Landroid/os/IBinder;").ref;
            std::erase_if(context->app_ops.watches, [binder](const auto& watch) { return watch.binder == binder; });
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("setMode", "(IILjava/lang/String;I)V",
                          [context](dx::IntrinsicContext& call) { return SetAppOpMode(call, context); });
    for (const auto& [name, descriptor, permission] : {
             std::array{"getPackagesForOps", "([I)Ljava/util/List;", "android.permission.GET_APP_OPS_STATS"},
             std::array{"getOpsForPackage", "(ILjava/lang/String;[I)Ljava/util/List;",
                        "android.permission.GET_APP_OPS_STATS"},
             std::array{"resetAllModes", "()V", "android.permission.UPDATE_APP_OPS_STATS"},
         }) {
        const auto capability = std::string("com.android.internal.app.IAppOpsService.") + name + descriptor;
        builder.VirtualMethod(
            name, descriptor, [context, permission, capability](dx::IntrinsicContext& call) -> dx::VmValue {
                auto& vm = call.vm;
                const auto am = GetLocalServiceInterface(vm, "activity", "Landroid/app/ActivityManagerNative;",
                                                         "Landroid/app/IActivityManager;");
                const auto result =
                    CallAndroidMethod(vm, am, "checkPermission", "(Ljava/lang/String;II)I",
                                      {MakeString(call, permission), dx::VmValue::Int(kGuestProcessId),
                                       dx::VmValue::Int(static_cast<std::int32_t>(context->application_uid))});
                if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented(capability, 0);
                if (result.AsInt() != 0)
                    throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                          std::string("Permission required: ") + permission};
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", capability};
            });
    }
    return std::move(builder).Build();
}

namespace {

class DexFileDescriptor final {
public:
    DexFileDescriptor(VirtualFileSystem& vfs, std::string_view path, VfsOpenOptions options)
        : vfs_(vfs), fd_(vfs.Open(path, options)) {}

    ~DexFileDescriptor() {
        if (fd_ < 0) return;
        try {
            Close();
        } catch (const std::exception&) {
        }
    }

    DexFileDescriptor(const DexFileDescriptor&) = delete;
    DexFileDescriptor& operator=(const DexFileDescriptor&) = delete;

    [[nodiscard]] std::int32_t Get() const { return fd_; }

    void Close() { vfs_.Close(std::exchange(fd_, -1)); }

private:
    VirtualFileSystem& vfs_;
    std::int32_t fd_;
};

[[noreturn]] void DexFileIoFailure(dx::Interpreter& vm, std::string message,
                                   const char* type = "Ljava/io/IOException;") {
    if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented("dexvm.dex_file.io", 0);
    throw dx::VmJavaThrow{type, std::move(message)};
}

VirtualFileSystem& DexFileVfs(dx::Interpreter& vm, const Context& context) {
    if (!context->vfs) DexFileIoFailure(vm, "guest filesystem is unavailable");
    return *context->vfs;
}

void RequireReadableDexFile(VirtualFileSystem& vfs, std::string_view path) {
    const auto info = vfs.Stat(path);
    if (info.is_directory || info.is_character_device || (info.Mode() & 0444U) == 0)
        throw VfsError(13, "DEX source is not a readable regular file");
}

std::vector<std::uint8_t> ReadExternalDex(VirtualFileSystem& vfs, std::string_view path) {
    RequireReadableDexFile(vfs, path);
    const DexFileDescriptor fd(vfs, path, {.read = true});
    const auto size = vfs.DescriptorInfo(fd.Get()).size;
    if (size > std::numeric_limits<std::uint32_t>::max()) throw std::runtime_error("DEX source is too large");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    auto remaining = std::as_writable_bytes(std::span(bytes));
    while (!remaining.empty()) {
        const auto count = vfs.Read(fd.Get(), remaining);
        if (count == 0) throw std::runtime_error("DEX source changed while reading");
        remaining = remaining.subspan(count);
    }
    if (path.ends_with(".dex")) return bytes;

    const auto archive = std::as_bytes(std::span(bytes));
    const auto dex = loader::ReadApkEntry(archive, loader::ParseApkArchive(archive), "classes.dex");
    bytes.resize(dex.size());
    if (!dex.empty()) std::memcpy(bytes.data(), dex.data(), dex.size());
    return bytes;
}

void WriteDexOutput(VirtualFileSystem& vfs, std::string_view path, std::span<const std::uint8_t> bytes) {
    const auto canonical = vfs.CanonicalPath(path);
    const auto slash = canonical.rfind('/');
    const auto parent = std::string_view(canonical).substr(0, std::max<std::size_t>(1, slash));
    const auto directory = vfs.Stat(parent);
    if (!directory.is_directory || (directory.Mode() & 0222U) == 0)
        throw VfsError(13, "DEX output directory is not writable");
    try {
        if ((vfs.Stat(path).Mode() & 0222U) == 0) throw VfsError(13, "DEX output file is not writable");
    } catch (const VfsError& error) {
        if (error.ErrorNumber() != 2) throw;
    }
    DexFileDescriptor fd(vfs, path, {.write = true, .create = true, .truncate = true});
    if (vfs.Write(fd.Get(), std::as_bytes(bytes)) != bytes.size())
        throw std::runtime_error("incomplete DEX output write");
    fd.Close();
}

dx::DexUnitId DexFileCookie(dx::IntrinsicContext& call, std::size_t argument) {
    const auto cookie = dx::DexUnitId{static_cast<std::uint32_t>(call.arguments[argument].AsInt())};
    if (cookie.IsValid() && !call.vm.Linker().IsUserDex(cookie))
        throw dx::VmJavaThrow{"Ljava/lang/RuntimeException;", "invalid DexFile cookie"};
    return cookie;
}

}  // namespace

Decl Declare_dalvik_system_DexFile_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Ldalvik/system/DexFile;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    constexpr auto native = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;
    builder.StaticMethod(
        "openDexFileNative", "(Ljava/lang/String;Ljava/lang/String;I)I",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto source = vm.StringUtf8(dx::IntrinsicCall(call).NonNullRef(0, "sourceName"));
            const auto output = call.arguments[1].ref;
            const bool sealed = (context->sealed_apk_bytes && source == context->package_resource_path) ||
                                (!context->standalone_dex_path.empty() && source == context->standalone_dex_path);
            if (sealed && !output.IsValid())
                return dx::VmValue::Int(static_cast<std::int32_t>(vm.Linker().ApplicationUnit().value().value));
            auto& vfs = DexFileVfs(vm, context);
            try {
                const auto canonical = vfs.CanonicalPath(source);
                for (const auto& jar : context->boot_classpath) {
                    if (canonical == vfs.CanonicalPath(jar.guest_path))
                        throw std::runtime_error("Re-opening BOOTCLASSPATH DEX files is not allowed");
                }
                std::function<void(std::span<const std::uint8_t>)> write_output;
                if (output.IsValid()) {
                    const auto path = vm.StringUtf8(output);
                    write_output = [&vfs, path](std::span<const std::uint8_t> bytes) {
                        WriteDexOutput(vfs, path, bytes);
                    };
                }
                const auto unit = sealed ? vm.Linker().ApplicationUnit().value()
                                         : vm.Linker().OpenDex(ReadExternalDex(vfs, source), write_output);
                if (sealed && write_output) write_output(vm.Linker().DexBytes(unit));
                return dx::VmValue::Int(static_cast<std::int32_t>(unit.value));
            } catch (const dx::DexVmError& error) {
                if (error.Reason() != dx::DexVmErrorReason::invalid_code &&
                    error.Reason() != dx::DexVmErrorReason::invalid_image)
                    throw;
                DexFileIoFailure(vm, error.what());
            } catch (const std::runtime_error& error) {
                DexFileIoFailure(vm, error.what());
            }
        },
        native);
    builder.StaticMethod(
        "closeDexFile", "(I)V",
        [](dx::IntrinsicContext& call) {
            const auto unit = DexFileCookie(call, 0);
            if (unit.IsValid()) call.vm.Linker().CloseDex(unit);
            return dx::VmValue::Void();
        },
        native);
    builder.StaticMethod(
        "defineClassNative", "(Ljava/lang/String;Ljava/lang/ClassLoader;I)Ljava/lang/Class;",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            auto name = vm.StringUtf8(dx::IntrinsicCall(call).NonNullRef(0, "name"));
            std::replace(name.begin(), name.end(), '.', '/');
            const auto unit = DexFileCookie(call, 2);
            if (!unit.IsValid()) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto object = call.arguments[1].ref;
            const auto loader = vm.ClassLoaders().RoleOf(object);
            if (!loader) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "unknown class loader"};
            // The APK occupies the system path for resource queries. Its main
            // classes are defined by LoadedApk's separate application loader.
            if (context->sealed_apk_bytes && unit == vm.Linker().ApplicationUnit() &&
                *loader != dx::kApplicationLoader && object.IsValid() && object == vm.ClassLoaders().SystemLoader())
                return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto type = vm.Linker().DefineDexClass(unit, *loader, "L" + name + ";");
            return dx::VmValue::Ref(type ? vm.Model().ClassObject(*type) : dx::VmObjectRef{});
        },
        native);
    builder.StaticMethod(
        "getClassNameList", "(I)[Ljava/lang/String;",
        [](dx::IntrinsicContext& call) {
            const auto unit = DexFileCookie(call, 0);
            if (!unit.IsValid()) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto& image = call.vm.Linker().Image(unit);
            const auto array_type = call.vm.Linker().ResolveDescriptor("[Ljava/lang/String;");
            const auto string_type = call.vm.Linker().ResolveDescriptor("Ljava/lang/String;");
            const auto array =
                call.vm.Model().NewObjectArray(array_type, string_type, static_cast<JniSize>(image.classes.size()));
            const auto roots = call.vm.ProtectReferences(std::array{array});
            for (std::size_t i = 0; i < image.classes.size(); ++i) {
                const auto& descriptor = image.types[image.classes[i].class_type_index].descriptor;
                call.vm.Model().SetObjectElement(array, static_cast<JniSize>(i),
                                                 call.vm.NewStringUtf8(dx::ClassNameCodec::ClassGetName(descriptor)));
            }
            return dx::VmValue::Ref(array);
        },
        native);
    builder.StaticMethod(
        "isDexOptNeeded", "(Ljava/lang/String;)Z",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto path = vm.StringUtf8(dx::IntrinsicCall(call).NonNullRef(0, "fileName"));
            auto& vfs = DexFileVfs(vm, context);
            try {
                RequireReadableDexFile(vfs, path);
                const DexFileDescriptor fd(vfs, path, {.read = true});
            } catch (const VfsError& error) {
                DexFileIoFailure(vm, error.what(),
                                 error.ErrorNumber() == 2 ? "Ljava/io/FileNotFoundException;"
                                                          : "Ljava/io/IOException;");
            }
            return dx::VmValue::Int(0);
        },
        dx::kAccPublic | dx::kAccStatic | dx::kAccNative);
    return std::move(builder).Build();
}

Decl Declare_local_ActivityService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalActivityService;",
                                                    "Landroid/app/ActivityManagerNative;");
    builder.VirtualMethod(
        "attachApplication", "(Landroid/app/IApplicationThread;)V", [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto thread = dx::IntrinsicCall(call).NonNullRef(0, "applicationThread");
            SetRomApplicationThread(context, thread);
            const auto info = MakeApplicationInfo(call, context, true);
            const auto info_root = vm.ProtectReferences(std::array{info});
            const auto providers = ApplicationProviders(call, context, info);
            const auto providers_root = vm.ProtectReferences(std::array{providers});
            const auto resources = ResourceObject(call, context, false);
            const auto resources_root = vm.ProtectReferences(std::array{resources});
            const auto config =
                CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
            const auto config_root = vm.ProtectReferences(std::array{config});
            const auto compat_type = vm.Linker().ResolveDescriptor("Landroid/content/res/CompatibilityInfo;");
            const auto initialized = vm.EnsureClassInitialized(compat_type);
            if (initialized.exception.IsValid())
                throw dx::VmJavaThrow{vm.Linker().Class(initialized.exception_class).descriptor,
                                      initialized.exception_message, initialized.exception};
            const auto field = vm.Linker().FindFieldRecursive(compat_type, "DEFAULT_COMPATIBILITY_INFO",
                                                              "Landroid/content/res/CompatibilityInfo;");
            if (!field) throw std::logic_error("CompatibilityInfo default is unavailable");
            const auto compat =
                dx::VmObjectRef{vm.Linker().Class(compat_type).static_storage[vm.Linker().Field(*field).slot]};
            const auto process = vm.NewStringUtf8(
                context->application_process_name.empty() ? context->package_name : context->application_process_name);
            const auto null = dx::VmValue::Ref(dx::VmObjectRef{});
            const auto zero = dx::VmValue::Int(0);
            return CallAndroidMethod(
                vm, thread, "bindApplication",
                "(Ljava/lang/String;Landroid/content/pm/ApplicationInfo;Ljava/util/List;"
                "Landroid/content/ComponentName;Ljava/lang/String;Landroid/os/ParcelFileDescriptor;ZLandroid/os/Bundle;"
                "Landroid/app/IInstrumentationWatcher;Landroid/app/IUiAutomationConnection;IZZZ"
                "Landroid/content/res/Configuration;Landroid/content/res/CompatibilityInfo;Ljava/util/Map;Landroid/os/Bundle;)V",
                {dx::VmValue::Ref(process), dx::VmValue::Ref(info), dx::VmValue::Ref(providers), null, null, null, zero,
                 null, null, null, zero, zero, zero, zero, dx::VmValue::Ref(config), dx::VmValue::Ref(compat), null,
                 null});
        });
    builder.VirtualMethod(
        "getConfiguration", "()Landroid/content/res/Configuration;", [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto resources = ResourceObject(call, context, false);
            const auto configuration =
                CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
            return dx::VmValue::Ref(NewPlatformObject(vm, "Landroid/content/res/Configuration;",
                                                      "(Landroid/content/res/Configuration;)V",
                                                      {dx::VmValue::Ref(configuration)}));
        });
    builder.VirtualMethod("getMemoryInfo", "(Landroid/app/ActivityManager$MemoryInfo;)V",
                          [context](dx::IntrinsicContext& call) { return ActivityMemoryInfo(call, context); });
    builder.VirtualMethod("getRunningAppProcesses", "()Ljava/util/List;",
                          [context](dx::IntrinsicContext& call) { return RunningAppProcesses(call, context); });
    builder.VirtualMethod(
        "getDeviceConfigurationInfo", "()Landroid/content/pm/ConfigurationInfo;",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto resources = ResourceObject(call, context, false);
            const auto config =
                CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
            const auto config_root = vm.ProtectReferences(std::array{config});
            const auto info = NewPlatformObject(vm, "Landroid/content/pm/ConfigurationInfo;", "()V", {});
            const auto root = vm.ProtectReferences(std::array{info});
            const auto input = [&](const char* name) {
                return vm.Model().InstanceSlots(config)[ActivityFactSlot(vm, config, name, "I")].bits;
            };
            const auto set = [&](const char* name, std::uint32_t value) {
                vm.Model().InstanceSlots(info)[ActivityFactSlot(vm, info, name, "I")] = {value, dx::SlotTag::cat1};
            };
            const auto keyboard = input("keyboard"), navigation = input("navigation");
            set("reqTouchScreen", input("touchscreen"));
            set("reqKeyboardType", keyboard);
            set("reqNavigation", navigation);
            set("reqInputFeatures", (navigation == 2 || navigation == 3 ? 2U : 0U) | (keyboard > 1 ? 1U : 0U));
            set("reqGlEsVersion", kManagedGlesVersion);
            return dx::VmValue::Ref(info);
        });
    builder.VirtualMethod("checkPermission", "(Ljava/lang/String;II)I", [context](dx::IntrinsicContext& call) {
        const auto permission = call.arguments[0].ref;
        const auto same_process = call.arguments[1].AsInt() == kGuestProcessId &&
                                  static_cast<std::uint32_t>(call.arguments[2].AsInt()) == context->application_uid;
        return dx::VmValue::Int(permission.IsValid() && same_process &&
                                        context->granted_permissions.contains(call.vm.StringUtf8(permission))
                                    ? 0
                                    : -1);
    });
    AddLocalActivityBindingMethods(builder, context);
    AddRomActivityMethods(builder, context);
    AddLocalProviderMethods(builder, context);
    AddLocalIntentSenderMethods(builder, context);
    for (const auto& [name, descriptor] : std::array{
             std::pair{"bindBackupAgent", "(Landroid/content/pm/ApplicationInfo;I)Z"},
             std::pair{"clearPendingBackup", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "BACKUP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"crashApplication", "(IILjava/lang/String;Ljava/lang/String;)V"},
             std::pair{"finishHeavyWeightApp", "()V"},
             std::pair{"forceStopPackage", "(Ljava/lang/String;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "FORCE_STOP_PACKAGES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"createStack", "(IIIF)I"},
             std::pair{"getStackBoxInfo", "(I)Landroid/app/ActivityManager$StackBoxInfo;"},
             std::pair{"getStackBoxes", "()Ljava/util/List;"},
             std::pair{"moveTaskToStack", "(IIZ)V"},
             std::pair{"resizeStackBox", "(IF)V"},
             std::pair{"setFocusedStack", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MANAGE_ACTIVITY_STACKS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"dumpHeap", "(Ljava/lang/String;IZLjava/lang/String;Landroid/os/ParcelFileDescriptor;)Z"},
             std::pair{"hang", "(Landroid/os/IBinder;Z)V"},
             std::pair{"performIdleMaintenance", "()V"},
             std::pair{"profileControl", "(Ljava/lang/String;IZLjava/lang/String;Landroid/os/ParcelFileDescriptor;I)Z"},
             std::pair{"registerProcessObserver", "(Landroid/app/IProcessObserver;)V"},
             std::pair{"restart", "()V"},
             std::pair{"setActivityController", "(Landroid/app/IActivityController;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_ACTIVITY_WATCHER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getAssistContextExtras", "(I)Landroid/os/Bundle;"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "GET_TOP_ACTIVITY_INFO");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getContentProviderExternal",
                       "(Ljava/lang/String;ILandroid/os/IBinder;)Landroid/app/IActivityManager$ContentProviderHolder;"},
             std::pair{"removeContentProviderExternal", "(Ljava/lang/String;Landroid/os/IBinder;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ACCESS_CONTENT_PROVIDERS_EXTERNALLY");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getCurrentUser", "()Landroid/content/pm/UserInfo;"},
             std::pair{"getRunningUserIds", "()[I"},
             std::pair{"isUserRunning", "(IZ)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "INTERACT_ACROSS_USERS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getTaskThumbnails", "(I)Landroid/app/ActivityManager$TaskThumbnails;"},
             std::pair{"getTaskTopThumbnail", "(I)Landroid/graphics/Bitmap;"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "READ_FRAME_BUFFER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"goingToSleep", "()V"},
             std::pair{"setLockScreenShown", "(Z)V"},
             std::pair{"wakingUp", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "DEVICE_POWER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"inputDispatchingTimedOut", "(IZLjava/lang/String;)J"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "FILTER_EVENTS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"killPids", "([ILjava/lang/String;Z)Z"},
             std::pair{"killProcessesBelowForeground", "(Ljava/lang/String;)Z"},
             std::pair{"killUid", "(ILjava/lang/String;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "KILL_UID");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"noteWakeupAlarm", "(Landroid/content/IIntentSender;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "UPDATE_DEVICE_STATS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"registerUserSwitchObserver", "(Landroid/app/IUserSwitchObserver;)V"},
             std::pair{"stopUser", "(ILandroid/app/IStopUserCallback;)I"},
             std::pair{"switchUser", "(I)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "INTERACT_ACROSS_USERS_FULL");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"removeSubTask", "(II)Z"},
             std::pair{"removeTask", "(II)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "REMOVE_TASKS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"requestBugReport", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "DUMP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"resumeAppSwitches", "()V"},
             std::pair{"stopAppSwitches", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "STOP_APP_SWITCHES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setAlwaysFinish", "(Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_ALWAYS_FINISH");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setDebugApp", "(Ljava/lang/String;ZZ)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_DEBUG_APP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setFrontActivityScreenCompatMode", "(I)V"},
             std::pair{"setPackageAskScreenCompat", "(Ljava/lang/String;Z)V"},
             std::pair{"setPackageScreenCompatMode", "(Ljava/lang/String;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_SCREEN_COMPATIBILITY");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setProcessForeground", "(Landroid/os/IBinder;IZ)V"},
             std::pair{"setProcessLimit", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_PROCESS_LIMIT");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"shutdown", "(I)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SHUTDOWN");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"signalPersistentProcesses", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SIGNAL_PERSISTENT_PROCESSES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"unhandledBack", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "FORCE_BACK");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"updateConfiguration", "(Landroid/content/res/Configuration;)V"},
             std::pair{"updatePersistentConfiguration", "(Landroid/content/res/Configuration;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CHANGE_CONFIGURATION");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"activitySlept", "(Landroid/os/IBinder;)V"},
             std::pair{"backupAgentCreated", "(Ljava/lang/String;Landroid/os/IBinder;)V"},
             std::pair{"enterSafeMode", "()V"},
             std::pair{"finishInstrumentation", "(Landroid/app/IApplicationThread;ILandroid/os/Bundle;)V"},
             std::pair{"killApplicationProcess", "(Ljava/lang/String;I)V"},
             std::pair{"killApplicationWithAppId", "(Ljava/lang/String;ILjava/lang/String;)V"},
             std::pair{"notifyActivityDrawn", "(Landroid/os/IBinder;)V"},
             std::pair{"reportActivityFullyDrawn", "(Landroid/os/IBinder;)V"},
             std::pair{"reportAssistContextExtras", "(Landroid/os/IBinder;Landroid/os/Bundle;)V"},
             std::pair{"reportThumbnail", "(Landroid/os/IBinder;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V"},
             std::pair{"showBootMessage", "(Ljava/lang/CharSequence;Z)V"},
             std::pair{"showWaitingForDebugger", "(Landroid/app/IApplicationThread;Z)V"},
             std::pair{"startRunning", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V"},
             std::pair{"unbindBackupAgent", "(Landroid/content/pm/ApplicationInfo;)V"},
             std::pair{"unregisterProcessObserver", "(Landroid/app/IProcessObserver;)V"},
             std::pair{"unregisterUserSwitchObserver", "(Landroid/app/IUserSwitchObserver;)V"},
             std::pair{"unstableProviderDied", "(Landroid/os/IBinder;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"killAllBackgroundProcesses", "()V"},
             std::pair{"killBackgroundProcesses", "(Ljava/lang/String;I)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "KILL_BACKGROUND_PROCESSES");
            return dx::VmValue::Void();
        });
    }
    for (
        const auto& [name, descriptor] : std::array{

            std::pair{"handleApplicationWtf",
                      "(Landroid/os/IBinder;Ljava/lang/String;Landroid/app/ApplicationErrorReport$CrashInfo;)Z"},
            std::pair{
                "startInstrumentation",
                "(Landroid/content/ComponentName;Ljava/lang/String;ILandroid/os/Bundle;Landroid/app/IInstrumentationWatcher;Landroid/app/IUiAutomationConnection;I)Z"},
            std::pair{"startNextMatchingActivity",
                      "(Landroid/os/IBinder;Landroid/content/Intent;Landroid/os/Bundle;)Z"},
        }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"testIsSystemReady", "()Z"},
             std::pair{"getPackageAskScreenCompat", "(Ljava/lang/String;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(1); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getProcessLimit", "()I"},
             std::pair{"getFrontActivityScreenCompatMode", "()I"},
             std::pair{"getPackageScreenCompatMode", "(Ljava/lang/String;)I"},
             std::pair{"checkGrantUriPermission", "(ILjava/lang/String;Landroid/net/Uri;I)I"},
             std::pair{"checkUriPermission", "(Landroid/net/Uri;III)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(-1); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getProcessesInErrorState", "()Ljava/util/List;"},
             std::pair{"getRunningServiceControlPanel", "(Landroid/content/ComponentName;)Landroid/app/PendingIntent;"},
         }) {
        builder.VirtualMethod(name, descriptor,
                              [](dx::IntrinsicContext&) { return dx::VmValue::Ref(dx::VmObjectRef{}); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getRunningExternalApplications", "()Ljava/util/List;"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext& call) {
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {}));
        });
    }
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{"appNotRespondingViaProvider", "(Landroid/os/IBinder;)V"},
            std::pair{"clearApplicationUserData", "(Ljava/lang/String;Landroid/content/pm/IPackageDataObserver;I)Z"},
            std::pair{"grantUriPermission", "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/net/Uri;I)V"},
            std::pair{"openContentUri", "(Landroid/net/Uri;)Landroid/os/ParcelFileDescriptor;"},
            std::pair{"revokeUriPermission", "(Landroid/app/IApplicationThread;Landroid/net/Uri;I)V"},
            std::pair{
                "startActivities",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;[Landroid/content/Intent;[Ljava/lang/String;Landroid/os/IBinder;Landroid/os/Bundle;I)I"},
            std::pair{
                "startActivityAndWait",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;I)Landroid/app/IActivityManager$WaitResult;"},
            std::pair{
                "startActivityWithConfig",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;Landroid/os/IBinder;Ljava/lang/String;IILandroid/content/res/Configuration;Landroid/os/Bundle;I)I"},
        }) {
        RejectUnsupportedServiceMethod(builder, "android.app.IActivityManager", name, descriptor);
    }

    const auto pending = [context](dx::IntrinsicContext& call) -> const DexVmAndroidContext::PendingIntentRecord* {
        const auto it = context->pending_intents.find(call.arguments[0].ref.Value());
        return it == context->pending_intents.end() ? nullptr : &it->second;
    };
    builder.VirtualMethod("getPackageForIntentSender", "(Landroid/content/IIntentSender;)Ljava/lang/String;",
                          [pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              return record ? MakeString(call, record->creator_package)
                                            : dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    builder.VirtualMethod("getUidForIntentSender", "(Landroid/content/IIntentSender;)I",
                          [context, pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              if (!record) return dx::VmValue::Int(-1);
                              const auto* play = FindGooglePlaySystemPackage(context, record->creator_package);
                              return dx::VmValue::Int(play ? play->uid : static_cast<int>(context->application_uid));
                          });
    builder.VirtualMethod("isIntentSenderAnActivity", "(Landroid/content/IIntentSender;)Z",
                          [pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              return dx::VmValue::Int(record && record->kind == 2);
                          });
    builder.VirtualMethod(
        "isIntentSenderTargetedToPackage", "(Landroid/content/IIntentSender;)Z", [pending](dx::IntrinsicContext& call) {
            const auto* record = pending(call);
            if (!record) return dx::VmValue::Int(0);
            const auto pkg = CallAndroidMethod(call.vm, record->intent, "getPackage", "()Ljava/lang/String;");
            const auto component =
                CallAndroidMethod(call.vm, record->intent, "getComponent", "()Landroid/content/ComponentName;");
            return dx::VmValue::Int(!pkg.ref.IsValid() || !component.ref.IsValid());
        });
    builder.VirtualMethod("getIntentForIntentSender", "(Landroid/content/IIntentSender;)Landroid/content/Intent;",
                          [pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              if (!record) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return dx::VmValue::Ref(NewPlatformObject(call.vm, "Landroid/content/Intent;",
                                                                        "(Landroid/content/Intent;)V",
                                                                        {dx::VmValue::Ref(record->intent)}));
                          });
    builder.VirtualMethod("handleIncomingUser", "(IIIZZLjava/lang/String;Ljava/lang/String;)I",
                          [](dx::IntrinsicContext& call) {
                              const auto user = call.arguments[2].AsInt();
                              if (user == 0 || user == -2 || user == -3) return dx::VmValue::Int(0);
                              throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cross-user activity access"};
                          });
    builder.VirtualMethod(
        "getMyMemoryState", "(Landroid/app/ActivityManager$RunningAppProcessInfo;)V",
        [context](dx::IntrinsicContext& call) {
            const auto info = dx::IntrinsicCall(call).NonNullRef(0, "outInfo");
            auto& vm = call.vm;
            const auto list = RunningAppProcesses(call, context).ref;
            const auto root = vm.ProtectReferences(std::array{list});
            const auto process = CallAndroidMethod(vm, list, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(0)}).ref;
            for (const auto* field : {"pid", "uid", "importance", "lru", "importanceReasonCode"}) {
                const auto value = vm.Model().InstanceSlots(process)[ActivityFactSlot(vm, process, field, "I")];
                vm.Model().InstanceSlots(info)[ActivityFactSlot(vm, info, field, "I")] = value;
            }
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("getProcessMemoryInfo", "([I)[Landroid/os/Debug$MemoryInfo;", [](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto pids = dx::IntrinsicCall(call).NonNullRef(0, "pids");
        const auto count = vm.Model().ArrayLength(pids);
        const auto result = NewServiceArray(vm, "[Landroid/os/Debug$MemoryInfo;", count);
        const auto root = vm.ProtectReferences(std::array{result});
        const auto debug = vm.Linker().ResolveDescriptor("Landroid/os/Debug;");
        const auto get = vm.Linker().FindDirectMethod(debug, "getMemoryInfo", "(Landroid/os/Debug$MemoryInfo;)V");
        for (JniSize i = 0; i < count; ++i) {
            const auto info = NewPlatformObject(vm, "Landroid/os/Debug$MemoryInfo;", "()V", {});
            vm.Model().SetObjectElement(result, i, info);
            if (vm.Model().GetPrimitiveElement(pids, i) == kGuestProcessId) {
                const auto outcome = vm.Call(*get, std::array{dx::VmValue::Ref(info)});
                if (outcome.exception.IsValid()) throw dx::VmJavaThrow{"", "", outcome.exception};
            }
        }
        return dx::VmValue::Ref(result);
    });
    builder.VirtualMethod("getProcessPss", "([I)[J", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto pids = dx::IntrinsicCall(call).NonNullRef(0, "pids");
        const auto count = vm.Model().ArrayLength(pids);
        const auto result =
            vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[J"), JniPrimitiveKind::long_integer, count);
        auto memory = context->process_memory_snapshot;
        if (!memory && context->read_process_memory) memory = context->read_process_memory();
        if (memory) {
            std::uint64_t pss = 0;
            for (const auto& heap : memory->heaps)
                pss += static_cast<std::uint32_t>(heap[0]);
            for (JniSize i = 0; i < count; ++i)
                if (vm.Model().GetPrimitiveElement(pids, i) == kGuestProcessId)
                    vm.Model().SetPrimitiveElement(result, i, pss);
        }
        return dx::VmValue::Ref(result);
    });
    builder.VirtualMethod("getPersistedUriPermissions", "(Ljava/lang/String;Z)Landroid/content/pm/ParceledListSlice;",
                          [context](dx::IntrinsicContext& call) {
                              const auto pkg = dx::IntrinsicCall(call).NonNullRef(0, "package");
                              if (call.vm.StringUtf8(pkg) != context->package_name)
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Package UID mismatch"};
                              const auto list = NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {});
                              return dx::VmValue::Ref(
                                  NewPlatformObject(call.vm, "Landroid/content/pm/ParceledListSlice;",
                                                    "(Ljava/util/List;)V", {dx::VmValue::Ref(list)}));
                          });
    for (const auto* name : {"takePersistableUriPermission", "releasePersistableUriPermission"}) {
        builder.VirtualMethod(name, "(Landroid/net/Uri;I)V", [](dx::IntrinsicContext&) -> dx::VmValue {
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "No matching persistable URI permission"};
        });
    }
    builder.VirtualMethod(
        "startActivityAsUser",
        "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;"
        "Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;I)I",
        [](dx::IntrinsicContext& call) {
            if (call.arguments.back().AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cross-user activity start"};
            return CallAndroidMethod(
                call.vm, call.receiver, "startActivity",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;"
                "Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;)I",
                {call.arguments.begin(), std::prev(call.arguments.end())});
        });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"closeSystemDialogs", "(Ljava/lang/String;)V"},
             std::pair{"dismissKeyguardOnNextActivity", "()V"},
             std::pair{"handleApplicationStrictModeViolation",
                       "(Landroid/os/IBinder;ILandroid/os/StrictMode$ViolationInfo;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"convertFromTranslucent", "(Landroid/os/IBinder;)Z"},
             std::pair{"convertToTranslucent", "(Landroid/os/IBinder;)Z"},
             std::pair{"navigateUpTo", "(Landroid/os/IBinder;Landroid/content/Intent;ILandroid/content/Intent;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"handleApplicationCrash",
                       "(Landroid/os/IBinder;Landroid/app/ApplicationErrorReport$CrashInfo;)V"},
         }) {
        RejectUnsupportedServiceMethod(builder, "android.app.IActivityManager", name, descriptor);
    }

    builder.VirtualMethod("newUriPermissionOwner", "(Ljava/lang/String;)Landroid/os/IBinder;",
                          [context](dx::IntrinsicContext& call) {
                              const auto token = NewPlatformObject(call.vm, "Landroid/os/Binder;", "()V", {});
                              context->device_state.uri_permission_owners.insert(token);
                              return dx::VmValue::Ref(token);
                          });
    const auto require_uri_owner = [context](dx::IntrinsicContext& call) {
        if (!context->device_state.uri_permission_owners.contains(call.arguments[0].ref))
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown URI permission owner"};
    };
    builder.VirtualMethod("revokeUriPermissionFromOwner", "(Landroid/os/IBinder;Landroid/net/Uri;I)V",
                          [require_uri_owner](dx::IntrinsicContext& call) {
                              require_uri_owner(call);
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "grantUriPermissionFromOwner", "(Landroid/os/IBinder;ILjava/lang/String;Landroid/net/Uri;I)V",
        [context, require_uri_owner](dx::IntrinsicContext& call) -> dx::VmValue {
            require_uri_owner(call);
            if (static_cast<std::uint32_t>(call.arguments[1].AsInt()) != context->application_uid)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cannot grant permissions from another UID"};
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.uri_permission_grant", 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "Cross-process URI grants"};
        });
    builder.VirtualMethod("isUserAMonkey", "()Z", [context](dx::IntrinsicContext&) {
        return dx::VmValue::Int(context->device_state.user_is_monkey);
    });
    builder.VirtualMethod("setUserIsMonkey", "(Z)V", [context](dx::IntrinsicContext& call) {
        context->device_state.user_is_monkey = call.arguments[0].AsInt() != 0;
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("refContentProvider", "(Landroid/os/IBinder;II)Z",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Int(1); });
    builder.VirtualMethod("removeContentProvider", "(Landroid/os/IBinder;Z)V",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    builder.VirtualMethod("peekService", "(Landroid/content/Intent;Ljava/lang/String;)Landroid/os/IBinder;",
                          [context](dx::IntrinsicContext& call) {
                              const auto intent = dx::IntrinsicCall(call).NonNullRef(0, "intent");
                              for (const auto& [_, service] : context->rom_services) {
                                  if (!service.bind_intent.IsValid() || !service.published) continue;
                                  if (CallAndroidMethod(call.vm, service.bind_intent, "filterEquals",
                                                        "(Landroid/content/Intent;)Z", {dx::VmValue::Ref(intent)})
                                          .AsInt())
                                      return dx::VmValue::Ref(service.binder);
                              }
                              return dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    builder.VirtualMethod("getServices", "(II)Ljava/util/List;", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto list = NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
        const auto list_root = vm.ProtectReferences(std::array{list});
        int count = 0;
        for (const auto& [_, service] : context->rom_services) {
            if (count >= call.arguments[0].AsInt()) break;
            const auto info = NewPlatformObject(vm, "Landroid/app/ActivityManager$RunningServiceInfo;", "()V", {});
            const auto root = vm.ProtectReferences(std::array{info});
            const auto slots = vm.Model().InstanceSlots(info);
            const auto set = [&](const char* name, const char* type, std::uint32_t value, dx::SlotTag tag) {
                slots[ActivityFactSlot(vm, info, name, type)] = {value, tag};
            };
            set("service", "Landroid/content/ComponentName;", service.component.Value(), dx::SlotTag::ref);
            set("pid", "I", service.token.IsValid() ? kGuestProcessId : 0, dx::SlotTag::cat1);
            set("uid", "I", context->application_uid, dx::SlotTag::cat1);
            set("started", "Z", service.started ? 1U : 0U, dx::SlotTag::cat1);
            set("clientCount", "I", static_cast<std::uint32_t>(service.connections.size()), dx::SlotTag::cat1);
            const auto process = vm.NewStringUtf8(
                context->application_process_name.empty() ? context->package_name : context->application_process_name);
            set("process", "Ljava/lang/String;", process.Value(), dx::SlotTag::ref);
            static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
            ++count;
        }
        return dx::VmValue::Ref(list);
    });
    return std::move(builder).Build();
}

Decl Declare_local_UiModeService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalUiModeService;",
                                                    "Landroid/app/IUiModeManager$Stub;");
    builder.VirtualMethod("enableCarMode", "(I)V", [context](dx::IntrinsicContext& call) {
        context->device_state.car_mode = true;
        RecordUiDegraded(call.vm, "Car mode presentation");
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("disableCarMode", "(I)V", [context](dx::IntrinsicContext&) {
        context->device_state.car_mode = false;
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("setNightMode", "(I)V", [context](dx::IntrinsicContext& call) {
        const auto mode = call.arguments[0].AsInt();
        if (mode < 0 || mode > 2) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown night mode"};
        if (context->device_state.car_mode) context->device_state.night_mode = mode;
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("getNightMode", "()I", [context](dx::IntrinsicContext&) {
        return dx::VmValue::Int(context->device_state.night_mode);
    });
    builder.VirtualMethod("getCurrentModeType", "()I", [context](dx::IntrinsicContext&) {
        return dx::VmValue::Int(context->device_state.UiMode() & 0x0f);
    });
    return std::move(builder).Build();
}

namespace {
void ShowFrontToast(dx::Interpreter& vm, const Context& context) {
    if (context->toasts.empty()) {
        context->toast_deadline_millis = std::numeric_limits<std::int64_t>::max();
        return;
    }
    const auto record = context->toasts.front();
    static_cast<void>(CallAndroidMethod(vm, record.callback, "show", "()V", {}));
    const auto delay = record.duration == 1 ? 3500 : 2000;
    const auto now = context->UptimeMillis();
    context->toast_deadline_millis = std::min(now, std::numeric_limits<std::int64_t>::max() - delay) + delay;
    NotifyAndroidScheduler(*context);
}

void CancelToast(dx::Interpreter& vm, const Context& context,
                 std::deque<DexVmAndroidContext::ToastRecord>::iterator toast) {
    const auto callback = toast->callback;
    const auto roots = vm.ProtectReferences(std::array{callback});
    context->toasts.erase(toast);
    static_cast<void>(CallAndroidMethod(vm, callback, "hide", "()V", {}));
    ShowFrontToast(vm, context);
}
}  // namespace

void PumpRomToastQueue(dx::Interpreter& vm, const Context& context) {
    if (!context->toasts.empty() && context->UptimeMillis() >= context->toast_deadline_millis.load())
        CancelToast(vm, context, context->toasts.begin());
}

Decl Declare_local_NotificationService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalNotificationService;",
                                                    "Landroid/app/INotificationManager$Stub;");
    const auto require_owner = [context](dx::IntrinsicContext& call, std::size_t user) {
        RequireNotificationPackage(call, context);
        if (call.arguments[user].AsInt() != 0)
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "notification access outside the current user"};
    };
    const auto key = [](dx::IntrinsicContext& call, std::size_t tag_index, std::size_t id_index) {
        const auto tag = call.arguments[tag_index].ref;
        return std::pair{tag.IsValid() ? std::optional{call.vm.StringUtf8(tag)} : std::nullopt,
                         call.arguments[id_index].AsInt()};
    };
    builder.VirtualMethod("cancelNotificationWithTag", "(Ljava/lang/String;Ljava/lang/String;II)V",
                          [context, require_owner, key](dx::IntrinsicContext& call) {
                              require_owner(call, 3);
                              context->device_state.notifications.erase(key(call, 1, 2));
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("cancelAllNotifications", "(Ljava/lang/String;I)V",
                          [context, require_owner](dx::IntrinsicContext& call) {
                              require_owner(call, 1);
                              context->device_state.notifications.clear();
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("enqueueNotificationWithTag",
                          "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ILandroid/app/Notification;[II)V",
                          [context, require_owner, key](dx::IntrinsicContext& call) {
                              require_owner(call, 6);
                              const auto notification = call.arguments[4].ref;
                              if (!notification.IsValid())
                                  throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "null notification"};
                              auto& notifications = context->device_state.notifications;
                              const auto identity = key(call, 2, 3);
                              if (notifications.size() >= 50 && !notifications.contains(identity))
                                  return dx::VmValue::Void();
                              notifications.insert_or_assign(identity, notification);
                              const auto out = dx::IntrinsicCall(call).NonNullRef(5, "idOut");
                              call.vm.Model().SetPrimitiveElement(out, 0, static_cast<std::uint32_t>(identity.second));
                              RecordUiDegraded(call.vm, "Notification display");
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("enqueueToast", "(Ljava/lang/String;Landroid/app/ITransientNotification;I)V",
                          [context](dx::IntrinsicContext& c) {
                              const auto callback = c.arguments[1].ref;
                              if (!c.arguments[0].ref.IsValid() || !callback.IsValid()) return dx::VmValue::Void();
                              RequireNotificationPackage(c, context);
                              auto existing = std::ranges::find(context->toasts, callback,
                                                                &DexVmAndroidContext::ToastRecord::callback);
                              if (existing == context->toasts.end()) {
                                  if (context->toasts.size() >= 50U) return dx::VmValue::Void();
                                  context->toasts.push_back({callback, c.arguments[2].AsInt()});
                                  existing = std::prev(context->toasts.end());
                              } else {
                                  existing->duration = c.arguments[2].AsInt();
                              }
                              if (existing == context->toasts.begin()) ShowFrontToast(c.vm, context);
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "cancelToast", "(Ljava/lang/String;Landroid/app/ITransientNotification;)V", [context](dx::IntrinsicContext& c) {
            const auto callback = c.arguments[1].ref;
            if (!c.arguments[0].ref.IsValid() || !callback.IsValid()) return dx::VmValue::Void();
            RequireNotificationPackage(c, context);
            const auto existing =
                std::ranges::find(context->toasts, callback, &DexVmAndroidContext::ToastRecord::callback);
            if (existing != context->toasts.end()) CancelToast(c.vm, context, existing);
            return dx::VmValue::Void();
        });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getActiveNotifications",
                       "(Ljava/lang/String;)[Landroid/service/notification/StatusBarNotification;"},
             std::pair{"getHistoricalNotifications",
                       "(Ljava/lang/String;I)[Landroid/service/notification/StatusBarNotification;"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ACCESS_NOTIFICATIONS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"registerListener",
                       "(Landroid/service/notification/INotificationListener;Landroid/content/ComponentName;I)V"},
             std::pair{"setNotificationsEnabledForPackage", "(Ljava/lang/String;IZ)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MANAGE_NOTIFICATIONS");
    }
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{"cancelAllNotificationsFromListener", "(Landroid/service/notification/INotificationListener;)V"},
            std::pair{"cancelNotificationFromListener",
                      "(Landroid/service/notification/INotificationListener;Ljava/lang/String;Ljava/lang/String;I)V"},
            std::pair{
                "getActiveNotificationsFromListener",
                "(Landroid/service/notification/INotificationListener;)[Landroid/service/notification/StatusBarNotification;"},
            std::pair{"unregisterListener", "(Landroid/service/notification/INotificationListener;I)V"},
        }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) -> dx::VmValue {
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Disallowed call from unknown listener"};
        });
    }

    builder.VirtualMethod("areNotificationsEnabledForPackage", "(Ljava/lang/String;I)Z",
                          [context](dx::IntrinsicContext& call) {
                              RequireNotificationPackage(call, context);
                              if (static_cast<std::uint32_t>(call.arguments[1].AsInt()) != context->application_uid)
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Notification UID mismatch"};
                              return dx::VmValue::Int(1);
                          });
    return std::move(builder).Build();
}

Decl Declare_local_WindowService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalWindowService;",
                                                    "Landroid/view/IWindowManager$Stub;");
    const auto state = [context] {
        return context->keyguard_state_provider ? context->keyguard_state_provider() : AndroidKeyguardState{};
    };
    builder.VirtualMethod("isKeyguardLocked", "()Z",
                          [state](dx::IntrinsicContext&) { return dx::VmValue::Int(state().locked ? 1 : 0); });
    builder.VirtualMethod("isKeyguardSecure", "()Z",
                          [state](dx::IntrinsicContext&) { return dx::VmValue::Int(state().secure ? 1 : 0); });
    builder.VirtualMethod("inKeyguardRestrictedInputMode", "()Z", [state](dx::IntrinsicContext&) {
        return dx::VmValue::Int(state().restricted_input ? 1 : 0);
    });
    // Managed display rotation is fixed. No orientation events can occur.
    builder.VirtualMethod("watchRotation", "(Landroid/view/IRotationWatcher;)I",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    AddWindowManagerMethods(builder, context);
    return std::move(builder).Build();
}

namespace {
constexpr std::int32_t kIntentSenderBroadcast = 1;
constexpr std::int32_t kIntentSenderActivity = 2;
constexpr std::int32_t kIntentSenderService = 4;
constexpr std::int32_t kOneShot = 1 << 30;
constexpr std::int32_t kNoCreate = 1 << 29;
constexpr std::int32_t kCancelCurrent = 1 << 28;
constexpr std::int32_t kUpdateCurrent = 1 << 27;
constexpr std::int32_t kControlFlags = kNoCreate | kCancelCurrent | kUpdateCurrent;
constexpr std::int32_t kIntentFillFlags = 0xff;  // API19 FILL_IN_*.

[[noreturn]] void UnsupportedPending(dx::IntrinsicContext& call, const char* message) {
    if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.pending_intent", 0);
    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", message};
}

[[nodiscard]] dx::VmObjectRef AlarmOperationToken(dx::IntrinsicContext& call, const Context& context,
                                                  dx::VmObjectRef operation) {
    const auto token = CallAndroidMethod(call.vm, operation, "getTarget", "()Landroid/content/IIntentSender;").ref;
    if (!context->pending_intents.contains(token.Value()))
        UnsupportedPending(call, "alarm operation has no process token");
    return token;
}

[[nodiscard]] dx::VmObjectRef CopyPendingIntent(dx::Interpreter& vm, dx::VmObjectRef source) {
    const auto source_root = vm.ProtectReferences(std::array{source});
    const auto initialized = vm.EnsureClassInitialized(vm.Linker().ResolveDescriptor("Landroid/content/Intent;"));
    if (initialized.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(initialized.exception_class).descriptor, initialized.exception_message,
                              initialized.exception};
    const auto snapshot = vm.NewIntrinsicInstance("Landroid/content/Intent;");
    const auto roots = vm.ProtectReferences(std::array{snapshot});
    const auto init =
        vm.Linker().FindDirectMethod(vm.Model().ObjectClass(snapshot), "<init>", "(Landroid/content/Intent;)V");
    if (!init) throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant, "Intent copy constructor is not linked");
    const auto outcome = vm.Call(*init, std::vector{dx::VmValue::Ref(snapshot), dx::VmValue::Ref(source)});
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    return snapshot;
}

void PublishAlarmDeadlines(DexVmAndroidContext& context) {
    std::array deadlines{INT64_MAX, INT64_MAX};
    for (const auto& alarm : context.alarm_operations) {
        auto& deadline = deadlines[alarm.rtc];
        deadline = std::min(deadline, alarm.when);
    }
    std::scoped_lock lock(context.scheduler_mutex);
    for (std::size_t i = 0; i < deadlines.size(); ++i)
        context.alarm_deadlines[i].store(deadlines[i]);
}

void RemoveAlarm(DexVmAndroidContext& context, dx::VmObjectRef token) {
    std::erase_if(context.alarm_operations, [token](const auto& alarm) { return alarm.token == token; });
    PublishAlarmDeadlines(context);
}

int SendPendingIntent(dx::Interpreter& vm, const Context& context, dx::VmObjectRef token, int code,
                      dx::VmObjectRef fill, dx::VmObjectRef resolved_type, dx::VmObjectRef finished,
                      dx::VmObjectRef permission) {
    using V = dx::VmValue;
    const auto found = context->pending_intents.find(token.Value());
    if (context->pending_intents_stopping || found == context->pending_intents.end() || found->second.canceled)
        return -6;  // ActivityManager.START_CANCELED
    const auto record = found->second;
    const auto roots =
        vm.ProtectReferences(std::array{token, record.intent, fill, resolved_type, finished, permission});
    if (record.flags & kOneShot) {
        found->second.canceled = true;
        RemoveAlarm(*context, token);
    }
    const auto intent = CopyPendingIntent(vm, record.intent);
    const auto intent_root = vm.ProtectReferences(std::array{intent});
    constexpr int kFillInData = 2;
    if (!fill.IsValid() ||
        !(CallAndroidMethod(vm, intent, "fillIn", "(Landroid/content/Intent;I)I", {V::Ref(fill), V::Int(record.flags)})
              .AsInt() &
          kFillInData))
        resolved_type = record.resolved_type ? vm.NewStringUtf8(*record.resolved_type) : dx::VmObjectRef{};
    const auto type_root = vm.ProtectReferences(std::array{resolved_type});
    const auto am = GetLocalServiceInterface(vm, "activity", "Landroid/app/ActivityManagerNative;",
                                             "Landroid/app/IActivityManager;");
    const auto am_root = vm.ProtectReferences(std::array{am});
    const auto null = V::Ref(dx::VmObjectRef{});
    const auto thread = context->rom_activities ? context->rom_activities->application_thread : dx::VmObjectRef{};
    bool finish = finished.IsValid();
    try {
        switch (record.kind) {
        case kIntentSenderBroadcast:
            static_cast<void>(CallAndroidMethod(
                vm, am, "broadcastIntent",
                "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;"
                "Landroid/content/IIntentReceiver;ILjava/lang/String;Landroid/os/Bundle;Ljava/lang/String;IZZI)I",
                {V::Ref(thread), V::Ref(intent), V::Ref(resolved_type), V::Ref(finished), V::Int(code), null, null,
                 V::Ref(permission), V::Int(-1), V::Int(finish), V::Int(0), V::Int(0)}));
            finish = false;
            break;
        case kIntentSenderActivity:
            if (IsGooglePlayPackage(record.creator_package)) {
                static_cast<void>(CancelGooglePlayActivity(vm, context, record, -1));
                break;
            }
            static_cast<void>(CallAndroidMethod(
                vm, am, "startActivity",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;"
                "Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;)I",
                {V::Ref(thread), V::Ref(vm.NewStringUtf8(record.creator_package)), V::Ref(intent),
                 V::Ref(resolved_type), null, null, V::Int(-1), V::Int(0), null, null, null}));
            break;
        case kIntentSenderService:
            static_cast<void>(CallAndroidMethod(
                vm, am, "startService",
                "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;I)Landroid/content/ComponentName;",
                {V::Ref(thread), V::Ref(intent), V::Ref(resolved_type), V::Int(0)}));
            break;
        }
    } catch (const dx::VmJavaThrow& error) {
        // PendingIntentRecord logs a failed start/delivery and returns success for a live token.
        if (auto* logger = vm.Log())
            logger->Write(base::LogLevel::warn, "runtime.android.pending_intent", error.message);
    }
    if (finish) {
        const auto copy = CopyPendingIntent(vm, intent);
        static_cast<void>(CallAndroidMethod(vm, finished, "performReceive",
                                            "(Landroid/content/Intent;ILjava/lang/String;Landroid/os/Bundle;ZZI)V",
                                            {V::Ref(copy), V::Int(0), null, null, V::Int(0), V::Int(0), V::Int(0)}));
    }
    return 0;
}

[[nodiscard]] dx::VmValue GetPendingIntent(dx::IntrinsicContext& call, const Context& context) {
    dx::IntrinsicCall args(call);
    const auto kind = args.Int(0);
    const auto request_code = args.Int(4);
    const auto flags = args.Int(7);
    const auto intents = args.NonNullRef(5, "intents");
    if ((kind != kIntentSenderBroadcast && kind != kIntentSenderActivity && kind != kIntentSenderService) ||
        args.Int(9) != 0 || args.Ref(2).IsValid() || args.Ref(3).IsValid() || args.Ref(8).IsValid() ||
        call.vm.Model().ArrayLength(intents) != 1)
        UnsupportedPending(
            call, "only current-user PendingIntent tokens for one activity, broadcast or service are supported");
    const auto intent = call.vm.Model().GetObjectElement(intents, JniSize{0});
    const auto types = args.Ref(6);
    const auto type_ref = types.IsValid() && call.vm.Model().ArrayLength(types) == 1
                              ? call.vm.Model().GetObjectElement(types, 0)
                              : dx::VmObjectRef{};
    const auto resolved_type = type_ref.IsValid() ? std::optional(call.vm.StringUtf8(type_ref)) : std::nullopt;
    if (!intent.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "intent == null"};
    if (call.vm.Model().ObjectClass(intent) != call.vm.Linker().ResolveDescriptor("Landroid/content/Intent;"))
        UnsupportedPending(call, "PendingIntent requires an ordinary API19 Intent");
    if (context->pending_intents_stopping) UnsupportedPending(call, "PendingIntent process is stopping");
    if ((flags & ~(kControlFlags | kOneShot | kIntentFillFlags)) != 0)
        UnsupportedPending(call, "unsupported API19 PendingIntent flags");
    const auto package = call.vm.StringUtf8(args.NonNullRef(1, "packageName"));
    if (package.empty() || package != context->package_name)
        UnsupportedPending(call, "PendingIntent creator must be the current APK");
    // All ordinary Intent value semantics execute the original BootDex code.
    // Provider-based MIME inference would require a separate capability.
    const auto type = CallAndroidMethod(call.vm, intent, "getType", "()Ljava/lang/String;").ref;
    const auto data = CallAndroidMethod(call.vm, intent, "getData", "()Landroid/net/Uri;").ref;
    if (data.IsValid() && !call.vm.Linker().Class(call.vm.Model().ObjectClass(data)).is_boot_dex)
        UnsupportedPending(call, "custom PendingIntent Uri implementations are unsupported");
    if (!type.IsValid() && data.IsValid()) {
        const auto scheme = CallAndroidMethod(call.vm, data, "getScheme", "()Ljava/lang/String;").ref;
        if (scheme.IsValid() && call.vm.StringUtf8(scheme) == "content")
            UnsupportedPending(call, "PendingIntent content MIME inference is unsupported");
    }
    if (CallAndroidMethod(call.vm, intent, "getSelector", "()Landroid/content/Intent;").ref.IsValid())
        UnsupportedPending(call, "PendingIntent selector resolution is unsupported");

    // Context callbacks above may park. Recheck teardown before registry access.
    if (context->pending_intents_stopping) UnsupportedPending(call, "PendingIntent process is stopping");
    for (;;) {
        // Snapshot the weak registry before calls which can allocate/collect.
        // Temporary roots keep candidate wrappers alive only for this lookup.
        std::vector<DexVmAndroidContext::PendingIntentRecord> candidates;
        std::vector<dx::VmObjectRef> candidate_roots;
        for (const auto& [_, record] : context->pending_intents) {
            if (!record.canceled && record.creator_package == package && record.kind == kind &&
                record.request_code == request_code && record.flags == (flags & ~kControlFlags) &&
                record.resolved_type == resolved_type) {
                candidates.push_back(record);
                candidate_roots.push_back(record.object);
            }
        }
        const auto roots = call.vm.ProtectReferences(candidate_roots);
        dx::VmObjectRef existing;
        for (const auto& record : candidates) {
            if (CallAndroidMethod(call.vm, record.intent, "filterEquals", "(Landroid/content/Intent;)Z",
                                  {dx::VmValue::Ref(intent)})
                    .AsInt() != 0) {
                existing = record.object;
                break;
            }
        }
        if (existing.IsValid()) {
            if ((flags & kCancelCurrent) != 0) {
                context->pending_intents.at(existing.Value()).canceled = true;
                RemoveAlarm(*context, existing);
            } else {
                if ((flags & kUpdateCurrent) != 0) {
                    const auto snapshot = context->pending_intents.at(existing.Value()).intent;
                    static_cast<void>(CallAndroidMethod(call.vm, snapshot, "replaceExtras",
                                                        "(Landroid/content/Intent;)Landroid/content/Intent;",
                                                        {dx::VmValue::Ref(intent)}));
                }
                return dx::VmValue::Ref(existing);
            }
        }
        // API19 CANCEL_CURRENT|NO_CREATE returns the old (now canceled) token.
        if ((flags & kNoCreate) != 0) return dx::VmValue::Ref(existing);
        const auto snapshot = CopyPendingIntent(call.vm, intent);
        const auto snapshot_root = call.vm.ProtectReferences(std::array{snapshot});
        const auto object = NewPlatformObject(call.vm, "Lorg/ogplay/framework/LocalIntentSender;", "()V", {});
        // Copying the ROM Intent or allocating the wrapper can park this caller.
        // Candidate roots prevent their collection; retry if another caller has
        // published a new eligible token while this snapshot was being built.
        if (context->pending_intents_stopping) UnsupportedPending(call, "PendingIntent process is stopping");
        const bool published =
            std::any_of(context->pending_intents.begin(), context->pending_intents.end(), [&](const auto& entry) {
                const auto& record = entry.second;
                return !record.canceled && record.creator_package == package && record.kind == kind &&
                       record.request_code == request_code && record.flags == (flags & ~kControlFlags) &&
                       record.resolved_type == resolved_type &&
                       std::none_of(candidates.begin(), candidates.end(),
                                    [&](const auto& old) { return old.object == record.object; });
            });
        if (published) continue;
        context->pending_intents.emplace(
            object.Value(),
            DexVmAndroidContext::PendingIntentRecord{
                object, snapshot, package, kind, request_code, flags & ~kControlFlags, false, resolved_type, {}, 0});
        return dx::VmValue::Ref(object);
    }
}
}  // namespace

dx::VmObjectRef NewGooglePlayActivityIntent(dx::Interpreter& vm, const Context& context, std::string_view package,
                                            std::string_view activity, std::string_view kind, std::int64_t request_id) {
    const auto intent = NewPlatformObject(vm, "Landroid/content/Intent;", "()V", {});
    const auto intent_root = vm.ProtectReferences(std::array{intent});
    const auto package_name = vm.NewStringUtf8(package);
    const auto package_root = vm.ProtectReferences(std::array{package_name});
    static_cast<void>(
        CallAndroidMethod(vm, intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
                          {dx::VmValue::Ref(package_name), dx::VmValue::Ref(vm.NewStringUtf8(activity))}));
    const auto sender = NewPlatformObject(vm, "Lorg/ogplay/framework/LocalIntentSender;", "()V", {});
    const auto sender_root = vm.ProtectReferences(std::array{sender});
    context->pending_intents.emplace(sender.Value(), DexVmAndroidContext::PendingIntentRecord{
                                                         sender, intent, std::string(package), kIntentSenderActivity, 0,
                                                         0, false, std::nullopt, std::string(kind), request_id});
    return NewPlatformObject(vm, "Landroid/app/PendingIntent;", "(Landroid/content/IIntentSender;)V",
                             {dx::VmValue::Ref(sender)});
}

void AddLocalIntentSenderMethods(dx::IntrinsicClassBuilder& builder, const Context& context) {
    builder.VirtualMethod("getIntentSender",
                          "(ILjava/lang/String;Landroid/os/IBinder;Ljava/lang/String;I[Landroid/content/Intent;"
                          "[Ljava/lang/String;ILandroid/os/Bundle;I)Landroid/content/IIntentSender;",
                          [context](dx::IntrinsicContext& call) { return GetPendingIntent(call, context); });
    builder.VirtualMethod("cancelIntentSender", "(Landroid/content/IIntentSender;)V",
                          [context](dx::IntrinsicContext& call) {
                              const auto token = call.arguments[0].ref;
                              const auto found = context->pending_intents.find(token.Value());
                              if (found == context->pending_intents.end())
                                  UnsupportedPending(call, "PendingIntent has no process token");
                              found->second.canceled = true;
                              RemoveAlarm(*context, token);
                              return dx::VmValue::Void();
                          });
}

Decl Declare_local_IntentSender_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalIntentSender;",
                                                    "Landroid/content/IIntentSender$Stub;");
    builder.Constructor("()V", [](dx::IntrinsicContext& call) {
        const auto parent = call.vm.Linker().ResolveDescriptor("Landroid/content/IIntentSender$Stub;");
        const auto init = call.vm.Linker().FindDirectMethod(parent, "<init>", "()V");
        if (!init) throw std::logic_error("IIntentSender Stub constructor is unavailable");
        const auto result = call.vm.Call(*init, std::array{dx::VmValue::Ref(call.receiver)});
        if (result.exception.IsValid()) call.vm.SetPendingException(result.exception);
        return dx::VmValue::Void();
    });
    builder.VirtualMethod(
        "send", "(ILandroid/content/Intent;Ljava/lang/String;Landroid/content/IIntentReceiver;Ljava/lang/String;)I",
        [context](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(SendPendingIntent(call.vm, context, call.receiver, call.arguments[0].AsInt(),
                                                      call.arguments[1].ref, call.arguments[2].ref,
                                                      call.arguments[3].ref, call.arguments[4].ref));
        });
    return std::move(builder).Build();
}

void PumpDueAlarms(dx::Interpreter& vm, const Context& context) {
    if (context->pending_intents_stopping || !context->AlarmDue()) return;
    const auto elapsed = context->UptimeMillis();
    const auto wall = context->WallTimeMillis();

    struct Due {
        dx::VmObjectRef token;
        int count;
        std::int64_t deadline;
    };

    std::vector<Due> due;
    std::vector<dx::VmObjectRef> tokens;
    std::erase_if(context->alarm_operations, [&](auto& alarm) {
        const auto now = alarm.rtc ? wall : elapsed;
        if (alarm.when > now) return false;
        const auto late = now - alarm.when;
        const auto missed = alarm.interval > 0 ? late / alarm.interval : 0;
        const auto count = missed < INT32_MAX ? static_cast<int>(missed) + 1 : INT32_MAX;
        due.push_back({alarm.token, count, elapsed - late});
        tokens.push_back(alarm.token);
        if (alarm.interval <= 0) return true;
        const auto until_next = alarm.interval - late % alarm.interval;
        if (until_next > INT64_MAX - now) return true;
        alarm.when = now + until_next;
        return false;
    });
    PublishAlarmDeadlines(*context);
    const auto roots = vm.ProtectReferences(tokens);
    std::stable_sort(due.begin(), due.end(), [](const auto& a, const auto& b) { return a.deadline < b.deadline; });
    for (const auto& alarm : due) {
        if (context->pending_intents_stopping) break;
        const auto extra = NewPlatformObject(vm, "Landroid/content/Intent;", "()V", {});
        const auto root = vm.ProtectReferences(std::array{extra});
        static_cast<void>(CallAndroidMethod(
            vm, extra, "putExtra", "(Ljava/lang/String;I)Landroid/content/Intent;",
            {dx::VmValue::Ref(vm.NewStringUtf8("android.intent.extra.ALARM_COUNT")), dx::VmValue::Int(alarm.count)}));
        const dx::VmObjectRef none{};
        static_cast<void>(SendPendingIntent(vm, context, alarm.token, 0, extra, none, none, none));
    }
}

Decl Declare_local_AlarmService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalAlarmService;",
                                                    "Landroid/app/IAlarmManager$Stub;");
    builder.VirtualMethod("remove", "(Landroid/app/PendingIntent;)V", [context](dx::IntrinsicContext& call) {
        const auto operation = call.arguments[0].ref;
        if (!operation.IsValid()) return dx::VmValue::Void();
        RemoveAlarm(*context, AlarmOperationToken(call, context, operation));
        return dx::VmValue::Void();
    });
    builder.VirtualMethod(
        "set", "(IJJJLandroid/app/PendingIntent;Landroid/os/WorkSource;)V", [context](dx::IntrinsicContext& call) {
            if (call.arguments[5].ref.IsValid()) RequireServicePermission(context, "UPDATE_DEVICE_STATS");
            const auto operation = call.arguments[4].ref;
            if (!operation.IsValid()) return dx::VmValue::Void();
            constexpr int kRtcWakeup = 0;
            constexpr int kElapsedRealtime = 3;
            const auto type = call.arguments[0].AsInt();
            if (type < kRtcWakeup || type > kElapsedRealtime)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                      "Invalid alarm type " + std::to_string(type)};

            const auto token = AlarmOperationToken(call, context, operation);
            if (context->pending_intents_stopping || context->pending_intents.at(token.Value()).canceled)
                return dx::VmValue::Void();
            RemoveAlarm(*context, token);
            const auto when = std::max<std::int64_t>(0, call.arguments[1].AsLong());
            context->alarm_operations.push_back({token, when, call.arguments[3].AsLong(), type <= 1});
            PublishAlarmDeadlines(*context);
            NotifyAndroidScheduler(*context);
            return dx::VmValue::Void();
        });
    DenyServiceMethod(builder, "setTime", "(J)V", "SET_TIME");
    DenyServiceMethod(builder, "setTimeZone", "(Ljava/lang/String;)V", "SET_TIME_ZONE");
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {

Decl Declare_android_app_NativeActivity_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/app/NativeActivity;", "Landroid/app/Activity;");
    builder.MergesBootClass();
    const auto bind = [&](const char* name, const char* signature) {
        builder.DirectMethod(
            name, signature,
            [context, name](dx::IntrinsicContext& call) {
                if (!context->native_activity) {
                    if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.native_activity", 0);
                    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                          "NativeActivity requires the current guest process"};
                }
                return context->native_activity->Call(call, name);
            },
            dx::kAccPrivate | dx::kAccNative);
    };
    bind(
        "loadNativeCode",
        "(Ljava/lang/String;Ljava/lang/String;Landroid/os/MessageQueue;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ILandroid/content/res/AssetManager;[B)I");
    for (const auto* name : {"unloadNativeCode", "onStartNative", "onResumeNative", "onPauseNative", "onStopNative",
                             "onConfigurationChangedNative", "onLowMemoryNative", "onSurfaceDestroyedNative"})
        bind(name, "(I)V");
    bind("onSaveInstanceStateNative", "(I)[B");
    bind("onWindowFocusChangedNative", "(IZ)V");
    bind("onSurfaceCreatedNative", "(ILandroid/view/Surface;)V");
    bind("onSurfaceChangedNative", "(ILandroid/view/Surface;III)V");
    bind("onSurfaceRedrawNeededNative", "(ILandroid/view/Surface;)V");
    bind("onInputQueueCreatedNative", "(II)V");
    bind("onInputQueueDestroyedNative", "(II)V");
    bind("onContentRectChangedNative", "(IIIII)V");
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {
void ShutdownPendingIntents(dexvm::Interpreter& vm, DexVmAndroidContext& context) {
    const dexvm::VmExecutionLockScope guard(vm.ExecutionLock());
    context.pending_intents_stopping = true;
    context.alarm_operations.clear();
    android_intrinsics::PublishAlarmDeadlines(context);
    context.pending_intents.clear();
}
}  // namespace ogplay::runtime
