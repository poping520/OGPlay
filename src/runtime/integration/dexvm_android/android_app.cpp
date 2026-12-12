#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>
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
            const bool sealed = (context->sealed_apk_bytes.owner && source == context->package_resource_path) ||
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
            if (context->sealed_apk_bytes.owner && unit == vm.Linker().ApplicationUnit() &&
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
            auto& linker = call.vm.Linker();
            const auto units = unit == linker.ApplicationUnit() ? linker.ApplicationUnits() : std::span(&unit, 1);
            std::vector<std::string> names;
            std::unordered_set<std::string> seen;
            for (const auto member : units) {
                const auto& image = linker.Image(member);
                for (const auto& definition : image.classes) {
                    const auto& descriptor = image.types[definition.class_type_index].descriptor;
                    if (seen.insert(descriptor).second) names.push_back(dx::ClassNameCodec::ClassGetName(descriptor));
                }
            }
            const auto array_type = call.vm.Linker().ResolveDescriptor("[Ljava/lang/String;");
            const auto string_type = call.vm.Linker().ResolveDescriptor("Ljava/lang/String;");
            const auto array =
                call.vm.Model().NewObjectArray(array_type, string_type, static_cast<JniSize>(names.size()));
            const auto roots = call.vm.ProtectReferences(std::array{array});
            for (std::size_t i = 0; i < names.size(); ++i) {
                call.vm.Model().SetObjectElement(array, static_cast<JniSize>(i), call.vm.NewStringUtf8(names[i]));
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
    builder.VirtualMethod("watchRotation", "(Landroid/view/IRotationWatcher;)I", [context](dx::IntrinsicContext& call) {
        const auto watcher = dx::IntrinsicCall(call).NonNullRef(0, "rotation watcher");
        const auto binder = CallAndroidMethod(call.vm, watcher, "asBinder", "()Landroid/os/IBinder;").ref;
        context->device_state.display.watchers.push_back({binder, watcher});
        return dx::VmValue::Int(context->device_state.display.rotation);
    });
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

}  // namespace

[[noreturn]] void UnsupportedPending(dx::IntrinsicContext& call, const char* message) {
    if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.pending_intent", 0);
    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", message};
}

namespace {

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

}  // namespace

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
