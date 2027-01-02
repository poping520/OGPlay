#include "runtime/storage/obb/obb_mount_manager.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
// DVM-80: API-family translation unit. Physical consolidation only.

#include "ogplay/base/byte_order.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/integration/native_activity_runtime.h"

// ---- migrated from android_os_AsyncTask.cpp ----
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <limits>

#include "catalog.h"
#include "rom_input.h"

namespace ogplay::runtime::android_intrinsics {
Decl Declare_android_os_Debug_MemoryInfo_Fields(const Context&, DebugMemoryInfoFields& fields) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/Debug$MemoryInfo;");
    builder.MergesBootClass();
    constexpr std::array names{"dalvikPss",          "dalvikSwappablePss", "dalvikPrivateDirty", "dalvikSharedDirty",
                               "dalvikPrivateClean", "dalvikSharedClean",  "dalvikSwappedOut",   "nativePss",
                               "nativeSwappablePss", "nativePrivateDirty", "nativeSharedDirty",  "nativePrivateClean",
                               "nativeSharedClean",  "nativeSwappedOut",   "otherPss",           "otherSwappablePss",
                               "otherPrivateDirty",  "otherSharedDirty",   "otherPrivateClean",  "otherSharedClean",
                               "otherSwappedOut"};
    fields.reserve(22);
    for (const auto* name : names)
        fields.push_back(builder.BoundInstanceField(name, "I", dx::kAccPublic));
    fields.push_back(builder.BoundInstanceField("otherStats", "[I", dx::kAccPrivate));
    return std::move(builder).Build();
}

static GuestProcessMemorySnapshot ReadDebugMemorySnapshot(dx::Interpreter& vm, const Context& context) {
    auto snapshot = context->process_memory_snapshot;
    try {
        if (!snapshot && context->read_process_memory) snapshot = context->read_process_memory();
        if (snapshot) ValidateGuestProcessMemorySnapshot(*snapshot);
    } catch (const std::exception& error) {
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", error.what()};
    }
    if (!snapshot) {
        if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented("dexvm.debug_process_memory", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "guest process memory facts are unavailable"};
    }
    return *snapshot;
}

Decl Declare_android_os_Debug_Natives(const Context& context, const DebugMemoryInfoFields& fields) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/Debug;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    const auto heap_query = [&](const char* name, std::uint64_t GuestNativeHeapStats::* field) {
        builder.StaticMethod(
            name, "()J",
            [context, field](dx::IntrinsicContext& call) {
                return dx::VmValue::Long(static_cast<std::int64_t>(ReadGuestNativeHeap(call.vm, context).*field));
            },
            dx::kAccPublic | dx::kAccStatic | dx::kAccNative);
    };
    heap_query("getNativeHeapSize", &GuestNativeHeapStats::peak_footprint);
    heap_query("getNativeHeapAllocatedSize", &GuestNativeHeapStats::allocated);
    heap_query("getNativeHeapFreeSize", &GuestNativeHeapStats::free);
    builder.StaticMethod(
        "getPss", "()J",
        [context](dx::IntrinsicContext& call) {
            const auto snapshot = ReadDebugMemorySnapshot(call.vm, context);
            std::int64_t pss = 0;
            for (const auto& heap : snapshot.heaps)
                pss += heap[0];
            return dx::VmValue::Long(pss);
        },
        dx::kAccPublic | dx::kAccStatic | dx::kAccNative);
    builder.StaticMethod(
        "getMemoryInfo", "(Landroid/os/Debug$MemoryInfo;)V",
        [context, fields](dx::IntrinsicContext& call) {
            const dx::IntrinsicCall api(call);
            const auto info = api.NonNullRef(0, "memoryInfo");
            const auto snapshot = ReadDebugMemorySnapshot(call.vm, context);
            const auto other = api.GetRef(fields.back(), info);
            if (!other.IsValid() || call.vm.Model().ArrayLength(other) != 147)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                      "MemoryInfo.otherStats has invalid shape"};
            // All validation precedes the first write; algorithms and ownership
            // of the result/array remain in the unmodified API19 value class.
            for (std::size_t heap = 0; heap < snapshot.heaps.size(); ++heap)
                for (std::size_t column = 0; column < 7; ++column)
                    api.SetInt(fields[heap * 7 + column], info, snapshot.heaps[heap][column]);
            for (std::size_t index = 0; index < snapshot.other_stats.size(); ++index)
                call.vm.Model().SetPrimitiveElement(other, static_cast<JniSize>(index),
                                                    static_cast<std::uint32_t>(snapshot.other_stats[index]));
            return dx::VmValue::Void();
        },
        dx::kAccPublic | dx::kAccStatic | dx::kAccNative);
    return std::move(builder).Build();
}

namespace {

using PropertyReader = std::string (*)(dx::Interpreter&, const Context&);

struct AndroidProperty final {
    std::string_view key;
    PropertyReader read;
};

constexpr std::uint64_t kBytesPerMiB = 1024U * 1024U;

using BuildIdentity = SimulatedDeviceState::BuildIdentity;

template <std::string BuildIdentity::* Field>
std::string BuildIdentityField(dx::Interpreter&, const Context& context) {
    return context->device_state.build_identity.*Field;
}

// Every property the simulated device defines. SystemProperties.get and the
// getprop command both read this table, so the two can never disagree.
constexpr std::array kAndroidProperties{
    AndroidProperty{"config.disable_renderscript",
                    [](dx::Interpreter&, const Context&) { return std::string("true"); }},
    AndroidProperty{"ro.build.version.sdk", [](dx::Interpreter&, const Context&) { return std::string("19"); }},
    AndroidProperty{"ro.build.version.release", [](dx::Interpreter&, const Context&) { return std::string("4.4.4"); }},
    AndroidProperty{"ro.build.version.codename", [](dx::Interpreter&, const Context&) { return std::string("REL"); }},
    AndroidProperty{"ro.build.type", [](dx::Interpreter&, const Context&) { return std::string("user"); }},
    AndroidProperty{"ro.build.tags", [](dx::Interpreter&, const Context&) { return std::string("release-keys"); }},
    AndroidProperty{"ro.build.display.id", BuildIdentityField<&BuildIdentity::display_id>},
    AndroidProperty{"ro.build.id", BuildIdentityField<&BuildIdentity::build_id>},
    AndroidProperty{"ro.build.version.incremental", BuildIdentityField<&BuildIdentity::incremental>},
    AndroidProperty{"ro.build.fingerprint", BuildIdentityField<&BuildIdentity::fingerprint>},
    AndroidProperty{"ro.build.product", BuildIdentityField<&BuildIdentity::build_product>},
    AndroidProperty{"ro.product.manufacturer", BuildIdentityField<&BuildIdentity::manufacturer>},
    AndroidProperty{"ro.product.brand", BuildIdentityField<&BuildIdentity::brand>},
    AndroidProperty{"ro.product.name", BuildIdentityField<&BuildIdentity::name>},
    AndroidProperty{"ro.product.model", BuildIdentityField<&BuildIdentity::model>},
    AndroidProperty{"ro.product.device", BuildIdentityField<&BuildIdentity::device>},
    AndroidProperty{"ro.product.board", BuildIdentityField<&BuildIdentity::board>},
    AndroidProperty{"ro.product.cpu.abi", BuildIdentityField<&BuildIdentity::cpu_abi>},
    AndroidProperty{"ro.hardware", BuildIdentityField<&BuildIdentity::hardware>},
    AndroidProperty{"ro.board.platform", BuildIdentityField<&BuildIdentity::board_platform>},
    AndroidProperty{"ro.serialno", BuildIdentityField<&BuildIdentity::serialno>},
    AndroidProperty{"persist.sys.language",
                    [](dx::Interpreter&, const Context& context) { return context->locale_language; }},
    AndroidProperty{"ro.product.locale.language",
                    [](dx::Interpreter&, const Context& context) { return context->locale_language; }},
    AndroidProperty{"persist.sys.country",
                    [](dx::Interpreter&, const Context& context) { return context->locale_region; }},
    AndroidProperty{"ro.product.locale.region",
                    [](dx::Interpreter&, const Context& context) { return context->locale_region; }},
    AndroidProperty{
        "sys.settings_system_version",
        [](dx::Interpreter&, const Context& context) { return std::to_string(context->settings_system_version); }},
    // ConnectivityService.updateDnsLocked; absent while no network is connected.
    AndroidProperty{"net.dns1",
                    [](dx::Interpreter&, const Context& context) {
                        if (!IsSimulatedWifiConnected(context)) return std::string{};
                        const auto& dns = context->network->Config().gateway_ipv4;
                        return std::to_string(dns[0]) + '.' + std::to_string(dns[1]) + '.' + std::to_string(dns[2]) +
                               '.' + std::to_string(dns[3]);
                    }},
    AndroidProperty{"gsm.sim.state", [](dx::Interpreter&, const Context&) { return std::string("ABSENT"); }},
    AndroidProperty{
        "gsm.operator.numeric",
        [](dx::Interpreter&, const Context& context) { return context->device_state.telephony.network_operator; }},
    AndroidProperty{"ro.opengles.version",
                    [](dx::Interpreter&, const Context&) { return std::to_string(kManagedGlesVersion); }},
    AndroidProperty{"ro.sf.lcd_density",
                    [](dx::Interpreter&, const Context& context) { return std::to_string(DeviceDensityDpi(context)); }},
    AndroidProperty{"dalvik.vm.heapgrowthlimit",
                    [](dx::Interpreter& vm, const Context&) {
                        return std::to_string(vm.Model().NormalHeapGrowthLimitBytes() / kBytesPerMiB) + "m";
                    }},
    AndroidProperty{"dalvik.vm.heapsize",
                    [](dx::Interpreter& vm, const Context&) {
                        return std::to_string(vm.Model().MaximumHeapBytes() / kBytesPerMiB) + "m";
                    }},
};

[[nodiscard]] std::string ReadAndroidProperty(dx::Interpreter& vm, const Context& context, const std::string& key) {
    for (const auto& property : kAndroidProperties)
        if (property.key == key) return property.read(vm, context);
    return {};
}

template <typename Integer>
[[nodiscard]] Integer ParseBuildProperty(const std::string_view value, const Integer fallback) {
    Integer parsed{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    return error == std::errc{} && end == value.data() + value.size() ? parsed : fallback;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> AndroidSystemProperties(dx::Interpreter& vm, const Context& context) {
    std::vector<std::pair<std::string, std::string>> properties;
    for (const auto& property : kAndroidProperties) {
        auto value = property.read(vm, context);
        if (!value.empty()) properties.emplace_back(property.key, std::move(value));
    }
    return properties;
}

}  // namespace ogplay::runtime::android_intrinsics

// ---- BootDex native boundary for android_os_SystemProperties.cpp ----

#include "catalog.h"

namespace ogplay::runtime::android_intrinsics {

Decl Declare_android_os_SystemProperties_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/SystemProperties;");
    builder.MergesBootClass();
    constexpr auto flags = dx::kAccPrivate | dx::kAccNative;
    builder.StaticMethod(
        "native_get", "(Ljava/lang/String;)Ljava/lang/String;",
        [context](dx::IntrinsicContext& call) {
            const auto key = call.vm.StringUtf8(call.arguments[0].ref);
            return MakeString(call, ReadAndroidProperty(call.vm, context, key));
        },
        flags);
    builder.StaticMethod(
        "native_get", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
        [context](dx::IntrinsicContext& call) {
            const auto value = ReadAndroidProperty(call.vm, context, call.vm.StringUtf8(call.arguments[0].ref));
            if (!value.empty()) return MakeString(call, value);
            return dx::VmValue::Ref(call.arguments[1].ref.IsValid() ? call.arguments[1].ref
                                                                    : call.vm.NewStringUtf8(""));
        },
        flags);
    builder.StaticMethod(
        "native_get_int", "(Ljava/lang/String;I)I",
        [context](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(ParseBuildProperty<std::int32_t>(
                ReadAndroidProperty(call.vm, context, call.vm.StringUtf8(call.arguments[0].ref)),
                call.arguments[1].AsInt()));
        },
        flags);
    builder.StaticMethod(
        "native_get_long", "(Ljava/lang/String;J)J",
        [context](dx::IntrinsicContext& call) {
            return dx::VmValue::Long(ParseBuildProperty<std::int64_t>(
                ReadAndroidProperty(call.vm, context, call.vm.StringUtf8(call.arguments[0].ref)),
                call.arguments[1].AsLong()));
        },
        flags);
    builder.StaticMethod(
        "native_get_boolean", "(Ljava/lang/String;Z)Z",
        [context](dx::IntrinsicContext& call) {
            const auto value = ReadAndroidProperty(call.vm, context, call.vm.StringUtf8(call.arguments[0].ref));
            if (value == "1" || value == "y" || value == "yes" || value == "true" || value == "on")
                return dx::VmValue::Int(1);
            if (value == "0" || value == "n" || value == "no" || value == "false" || value == "off")
                return dx::VmValue::Int(0);
            return dx::VmValue::Int(call.arguments[1].AsInt());
        },
        flags);
    const auto unsupported = [](dx::IntrinsicContext& call) -> dx::VmValue {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.system_properties_write", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "system property mutation and callbacks are unsupported"};
    };
    builder.StaticMethod("native_set", "(Ljava/lang/String;Ljava/lang/String;)V", unsupported, flags);
    // Read-only properties never publish a change. Java retains the callback list.
    builder.StaticMethod(
        "native_add_change_callback", "()V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); }, flags);
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

// ---- migrated from android_os_Bundle.cpp ----
// Bundle handlers store key/value pairs in the per-session bundle map
// keyed by the receiver object handle.

namespace ogplay::runtime::android_intrinsics {}  // namespace ogplay::runtime::android_intrinsics

// ---- migrated from android_os_CountDownTimer.cpp ----
#include "catalog.h"

namespace ogplay::runtime::android_intrinsics {}  // namespace ogplay::runtime::android_intrinsics

// ---- migrated from android_os_Environment.cpp ----
#include "catalog.h"

namespace ogplay::runtime::android_intrinsics {

static obb::ObbMountManager& MountManager(const Context& context) {
    // DexVmGuestBridge installs the session manager together with the guest VFS.
    if (!context->obb_mounts) throw std::runtime_error("OBB mounts require the session ObbMountManager");
    return *context->obb_mounts;
}

Decl Declare_local_MountService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalMountService;",
                                                    "Landroid/os/storage/IMountService$Stub;");
    builder.VirtualMethod(
        "getVolumeList", "()[Landroid/os/storage/StorageVolume;", [context](dx::IntrinsicContext& call) {
            const auto path = call.vm.NewStringUtf8(context->external_storage_root);
            const auto file =
                NewPlatformObject(call.vm, "Ljava/io/File;", "(Ljava/lang/String;)V", {dx::VmValue::Ref(path)});
            const auto file_root = call.vm.ProtectReferences(std::array{file});
            const auto user = NewPlatformObject(call.vm, "Landroid/os/UserHandle;", "(I)V", {dx::VmValue::Int(0)});
            const auto volume = NewPlatformObject(call.vm, "Landroid/os/storage/StorageVolume;",
                                                  "(Ljava/io/File;IZZZIZJLandroid/os/UserHandle;)V",
                                                  {dx::VmValue::Ref(file), dx::VmValue::Int(0), dx::VmValue::Int(1),
                                                   dx::VmValue::Int(0), dx::VmValue::Int(0), dx::VmValue::Int(0),
                                                   dx::VmValue::Int(0), dx::VmValue::Long(0), dx::VmValue::Ref(user)});
            const auto volume_root = call.vm.ProtectReferences(std::array{volume});
            auto& linker = call.vm.Linker();
            const auto array =
                call.vm.Model().NewObjectArray(linker.ResolveDescriptor("[Landroid/os/storage/StorageVolume;"),
                                               linker.ResolveDescriptor("Landroid/os/storage/StorageVolume;"), 1);
            call.vm.Model().SetObjectElement(array, 0, volume);
            return dx::VmValue::Ref(array);
        });
    builder.VirtualMethod(
        "getVolumeState", "(Ljava/lang/String;)Ljava/lang/String;", [context](dx::IntrinsicContext& call) {
            const auto path = dx::IntrinsicCall(call).NonNullRef(0, "mountPoint");
            const auto actual = call.vm.StringUtf8(path);
            const auto canonical = context->vfs ? context->vfs->CanonicalPath(context->external_storage_root)
                                                : context->external_storage_root;
            return MakeString(call,
                              actual == canonical || actual == context->external_storage_root ? "mounted" : "unknown");
        });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"changeEncryptionPassword", "(Ljava/lang/String;)I"},
             std::pair{"decryptStorage", "(Ljava/lang/String;)I"},
             std::pair{"encryptStorage", "(Ljava/lang/String;)I"},
             std::pair{"getEncryptionState", "()I"},
             std::pair{"verifyEncryptionPassword", "(Ljava/lang/String;)I"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CRYPT_KEEPER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"createSecureContainer", "(Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;IZ)I"},
             std::pair{"finalizeSecureContainer", "(Ljava/lang/String;)I"},
             std::pair{"fixPermissionsSecureContainer", "(Ljava/lang/String;ILjava/lang/String;)I"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ASEC_CREATE");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"destroySecureContainer", "(Ljava/lang/String;Z)I"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ASEC_DESTROY");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getSecureContainerFilesystemPath", "(Ljava/lang/String;)Ljava/lang/String;"},
             std::pair{"getSecureContainerList", "()[Ljava/lang/String;"},
             std::pair{"getSecureContainerPath", "(Ljava/lang/String;)Ljava/lang/String;"},
             std::pair{"isSecureContainerMounted", "(Ljava/lang/String;)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ASEC_ACCESS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"renameSecureContainer", "(Ljava/lang/String;Ljava/lang/String;)I"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ASEC_RENAME");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"mountSecureContainer", "(Ljava/lang/String;Ljava/lang/String;I)I"},
             std::pair{"unmountSecureContainer", "(Ljava/lang/String;Z)I"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ASEC_MOUNT_UNMOUNT");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"formatVolume", "(Ljava/lang/String;)I"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MOUNT_FORMAT_FILESYSTEMS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getStorageUsers", "(Ljava/lang/String;)[I"},
             std::pair{"mountVolume", "(Ljava/lang/String;)I"},
             std::pair{"unmountVolume", "(Ljava/lang/String;ZZ)V"},
             std::pair{"setUsbMassStorageEnabled", "(Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MOUNT_UNMOUNT_FILESYSTEMS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"shutdown", "(Landroid/os/storage/IMountShutdownObserver;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SHUTDOWN");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"finishMediaUpdate", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "WRITE_MEDIA_STORAGE");
    }
    builder.VirtualMethod("getMountedObbPath", "(Ljava/lang/String;)Ljava/lang/String;",
                          [context](dx::IntrinsicContext& call) {
                              const auto raw = dx::IntrinsicCall(call).NonNullRef(0, "rawPath");
                              const auto path = MountManager(context).MountedPath(call.vm.StringUtf8(raw));
                              return path ? MakeString(call, *path) : dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    builder.VirtualMethod("isObbMounted", "(Ljava/lang/String;)Z", [context](dx::IntrinsicContext& call) {
        const auto raw = dx::IntrinsicCall(call).NonNullRef(0, "rawPath");
        return dx::VmValue::Int(MountManager(context).IsMounted(call.vm.StringUtf8(raw)));
    });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isExternalStorageEmulated", "()Z"},
             std::pair{"isUsbMassStorageConnected", "()Z"},
             std::pair{"isUsbMassStorageEnabled", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    builder.VirtualMethod(
        "mountObb", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/os/storage/IObbActionListener;I)V",
        [context](dx::IntrinsicContext& call) {
            const auto raw = dx::IntrinsicCall(call).NonNullRef(0, "rawPath");
            const auto canonical = dx::IntrinsicCall(call).NonNullRef(1, "canonicalPath");
            const auto callback = dx::IntrinsicCall(call).NonNullRef(3, "token");
            const auto key = call.arguments[2].ref;
            const auto key_text = key.IsValid() ? std::optional(call.vm.StringUtf8(key)) : std::nullopt;
            const auto status = MountManager(context).Mount(
                call.vm.StringUtf8(raw), call.vm.StringUtf8(canonical),
                key_text ? std::optional<std::string_view>(*key_text) : std::nullopt, context->package_name);
            if (key.IsValid() && status == 21)
                if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("storage.obb.encrypted", 0);
            if (auto* logger = call.vm.Log())
                logger->Write(base::LogLevel::info, "runtime.storage.obb", "Deliver OBB mount callback", {},
                              {{"raw_path", call.vm.StringUtf8(raw)},
                               {"nonce", static_cast<std::int64_t>(call.arguments[4].AsInt())},
                               {"status", static_cast<std::int64_t>(status)}});
            // StorageManager has already addListener'ed the nonce. Its
            // ObbListenerDelegate posts to Handler, so the game callback runs in a
            // later Looper message, as with AOSP's asynchronous MountObbAction.
            return CallAndroidMethod(call.vm, callback, "onObbResult", "(Ljava/lang/String;II)V",
                                     {dx::VmValue::Ref(raw), call.arguments[4], dx::VmValue::Int(status)});
        });
    builder.VirtualMethod(
        "unmountObb", "(Ljava/lang/String;ZLandroid/os/storage/IObbActionListener;I)V",
        [context](dx::IntrinsicContext& call) {
            const auto path = dx::IntrinsicCall(call).NonNullRef(0, "rawPath");
            const auto callback = dx::IntrinsicCall(call).NonNullRef(2, "token");
            const auto status = MountManager(context).Unmount(call.vm.StringUtf8(path), call.arguments[1].AsInt() != 0);
            return CallAndroidMethod(call.vm, callback, "onObbResult", "(Ljava/lang/String;II)V",
                                     {dx::VmValue::Ref(path), call.arguments[3], dx::VmValue::Int(status)});
        });
    builder.VirtualMethod(
        "registerListener", "(Landroid/os/storage/IMountServiceListener;)V", [context](dx::IntrinsicContext& call) {
            context->device_state.mount_listeners.insert(dx::IntrinsicCall(call).NonNullRef(0, "listener"));
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("unregisterListener", "(Landroid/os/storage/IMountServiceListener;)V",
                          [context](dx::IntrinsicContext& call) {
                              context->device_state.mount_listeners.erase(call.arguments[0].ref);
                              return dx::VmValue::Void();
                          });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"mkdirs", "(Ljava/lang/String;Ljava/lang/String;)I"},
         }) {
        RejectUnsupportedServiceMethod(builder, "android.os.storage.IMountService", name, descriptor);
    }
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

// ---- migrated from android_os_Handler.cpp ----
#include "catalog.h"

namespace ogplay::runtime::android_intrinsics {

Decl Declare_android_os_Binder_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/Binder;");
    builder.MergesBootClass();
    constexpr auto public_native = dx::kAccPublic | dx::kAccStatic | dx::kAccFinal | dx::kAccNative;
    constexpr auto private_native = dx::kAccPrivate | dx::kAccFinal | dx::kAccNative;
    builder.StaticMethod(
        "getCallingPid", "()I", [](dx::IntrinsicContext&) { return dx::VmValue::Int(kGuestProcessId); }, public_native);
    builder.StaticMethod(
        "getCallingUid", "()I",
        [context](dx::IntrinsicContext&) {
            return dx::VmValue::Int(static_cast<std::int32_t>(context->application_uid));
        },
        public_native);
    const auto process_identity = [context] {
        return (static_cast<std::uint64_t>(context->application_uid) << 32U) | kGuestProcessId;
    };
    builder.StaticMethod(
        "clearCallingIdentity", "()J",
        [process_identity](dx::IntrinsicContext&) {
            return dx::VmValue::Long(std::bit_cast<std::int64_t>(process_identity()));
        },
        public_native);
    builder.StaticMethod(
        "restoreCallingIdentity", "(J)V",
        [process_identity](dx::IntrinsicContext& call) {
            if (std::bit_cast<std::uint64_t>(call.arguments[0].AsLong()) != process_identity())
                throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "invalid local Binder identity"};
            return dx::VmValue::Void();
        },
        public_native);
    builder.StaticMethod(
        "setThreadStrictModePolicy", "(I)V",
        [context](dx::IntrinsicContext& call) {
            context->binder_threads[call.vm.CurrentContextToken()].strict_mode_policy = call.arguments[0].AsInt();
            return dx::VmValue::Void();
        },
        public_native);
    builder.StaticMethod(
        "getThreadStrictModePolicy", "()I",
        [context](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(context->binder_threads[call.vm.CurrentContextToken()].strict_mode_policy);
        },
        public_native);
    builder.StaticMethod(
        "flushPendingCommands", "()V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); }, public_native);
    builder.StaticMethod(
        "joinThreadPool", "()V",
        [](dx::IntrinsicContext& call) -> dx::VmValue {
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("android.os.Binder.joinThreadPool()V", 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                  "remote Binder thread pool is unsupported"};
        },
        public_native);
    builder.DirectMethod("init", "()V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); }, private_native);
    builder.DirectMethod("destroy", "()V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); }, private_native);
    return std::move(builder).Build();
}

namespace {
constexpr char kLocalServiceManager[] = "Lorg/ogplay/framework/LocalServiceManager;";

struct LocalService {
    const char* name;
    const char* descriptor;
    const char* stub;
};

constexpr std::array kLocalServices{
    LocalService{"accessibility", "Lorg/ogplay/framework/LocalAccessibilityService;",
                 "Landroid/view/accessibility/IAccessibilityManager$Stub;"},
    LocalService{"account", "Lorg/ogplay/framework/LocalAccountService;", "Landroid/accounts/IAccountManager$Stub;"},
    LocalService{"activity", "Lorg/ogplay/framework/LocalActivityService;", "Landroid/app/ActivityManagerNative;"},
    LocalService{"alarm", "Lorg/ogplay/framework/LocalAlarmService;", "Landroid/app/IAlarmManager$Stub;"},
    LocalService{"appops", "Lorg/ogplay/framework/LocalAppOpsService;",
                 "Lcom/android/internal/app/IAppOpsService$Stub;"},
    LocalService{"audio", "Lorg/ogplay/framework/LocalAudioService;", "Landroid/media/IAudioService$Stub;"},
    LocalService{"backup", "Lorg/ogplay/framework/LocalBackupService;", "Landroid/app/backup/IBackupManager$Stub;"},
    LocalService{"clipboard", "Lorg/ogplay/framework/LocalClipboardService;", "Landroid/content/IClipboard$Stub;"},
    LocalService{"connectivity", "Lorg/ogplay/framework/LocalConnectivityService;",
                 "Landroid/net/IConnectivityManager$Stub;"},
    LocalService{"content", "Lorg/ogplay/framework/LocalContentService;", "Landroid/content/IContentService$Stub;"},
    LocalService{"display", "Lorg/ogplay/framework/LocalDisplayService;",
                 "Landroid/hardware/display/IDisplayManager$Stub;"},
    LocalService{"dropbox", "Lorg/ogplay/framework/LocalDropBoxService;",
                 "Lcom/android/internal/os/IDropBoxManagerService$Stub;"},
    LocalService{"input", "Lorg/ogplay/framework/LocalInputService;", "Landroid/hardware/input/IInputManager$Stub;"},
    LocalService{"input_method", "Lorg/ogplay/framework/LocalInputMethodService;",
                 "Lcom/android/internal/view/IInputMethodManager$Stub;"},
    LocalService{"iphonesubinfo", "Lorg/ogplay/framework/LocalPhoneSubscriberService;",
                 "Lcom/android/internal/telephony/IPhoneSubInfo$Stub;"},
    LocalService{"isms", "Lorg/ogplay/framework/LocalSmsService;", "Lcom/android/internal/telephony/ISms$Stub;"},
    LocalService{"location", "Lorg/ogplay/framework/LocalLocationService;", "Landroid/location/ILocationManager$Stub;"},
    LocalService{"media_router", "Lorg/ogplay/framework/LocalMediaRouterService;",
                 "Landroid/media/IMediaRouterService$Stub;"},
    LocalService{"mount", "Lorg/ogplay/framework/LocalMountService;", "Landroid/os/storage/IMountService$Stub;"},
    LocalService{"notification", "Lorg/ogplay/framework/LocalNotificationService;",
                 "Landroid/app/INotificationManager$Stub;"},
    LocalService{"package", "Lorg/ogplay/framework/LocalPackageService;", "Landroid/content/pm/IPackageManager$Stub;"},
    LocalService{"phone", "Lorg/ogplay/framework/LocalTelephonyService;",
                 "Lcom/android/internal/telephony/ITelephony$Stub;"},
    LocalService{"power", "Lorg/ogplay/framework/LocalPowerService;", "Landroid/os/IPowerManager$Stub;"},
    LocalService{"telephony.registry", "Lorg/ogplay/framework/LocalTelephonyRegistry;",
                 "Lcom/android/internal/telephony/ITelephonyRegistry$Stub;"},
    LocalService{"textservices", "Lorg/ogplay/framework/LocalTextServices;",
                 "Lcom/android/internal/textservice/ITextServicesManager$Stub;"},
    LocalService{"uimode", "Lorg/ogplay/framework/LocalUiModeService;", "Landroid/app/IUiModeManager$Stub;"},
    LocalService{"usb", "Lorg/ogplay/framework/LocalUsbService;", "Landroid/hardware/usb/IUsbManager$Stub;"},
    LocalService{"user", "Lorg/ogplay/framework/LocalUserManagerService;", "Landroid/os/IUserManager$Stub;"},
    LocalService{"vibrator", "Lorg/ogplay/framework/LocalVibratorService;", "Landroid/os/IVibratorService$Stub;"},
    LocalService{"wifi", "Lorg/ogplay/framework/LocalWifiService;", "Landroid/net/wifi/IWifiManager$Stub;"},
    LocalService{"wifip2p", "Lorg/ogplay/framework/LocalWifiP2pService;",
                 "Landroid/net/wifi/p2p/IWifiP2pManager$Stub;"},
    LocalService{"window", "Lorg/ogplay/framework/LocalWindowService;", "Landroid/view/IWindowManager$Stub;"},
};

dx::VmValue RequireLocalBinderCall(dx::Interpreter& vm, const dx::VmCallOutcome& outcome) {
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    return outcome.value;
}

dx::VmObjectRef ConstructLocalBinder(dx::Interpreter& vm, const char* descriptor, const char* base) {
    const auto binder = vm.NewIntrinsicInstance(descriptor);
    const auto root = vm.ProtectReferences(std::array{binder});
    const auto parent = vm.Linker().ResolveDescriptor(base);
    const auto init = vm.Linker().FindDirectMethod(parent, "<init>", "()V");
    if (!init) throw std::logic_error("local Binder base constructor is unavailable");
    static_cast<void>(RequireLocalBinderCall(vm, vm.Call(*init, std::array{dx::VmValue::Ref(binder)})));
    return binder;
}
}  // namespace

dx::VmObjectRef NewPlatformObject(dx::Interpreter& vm, const char* type, const char* signature,
                                  std::vector<dx::VmValue> arguments) {
    std::vector<dx::VmObjectRef> refs;
    for (const auto& arg : arguments)
        if (arg.kind == dx::VmValue::Kind::ref) refs.push_back(arg.ref);
    const auto roots = vm.ProtectReferences(refs);
    const auto owner = vm.Linker().ResolveDescriptor(type);
    static_cast<void>(RequireLocalBinderCall(vm, vm.EnsureClassInitialized(owner)));
    const auto object = vm.NewIntrinsicInstance(type);
    const auto root = vm.ProtectReferences(std::array{object});
    const auto init = vm.Linker().FindDirectMethod(owner, "<init>", signature);
    if (!init) throw std::logic_error("platform constructor is unavailable: " + std::string(type));
    arguments.insert(arguments.begin(), dx::VmValue::Ref(object));
    static_cast<void>(RequireLocalBinderCall(vm, vm.Call(*init, arguments)));
    return object;
}

dx::VmObjectRef GetLocalServiceInterface(dx::Interpreter& vm, const char* name, const char* stub,
                                         const char* interface_type) {
    auto& linker = vm.Linker();
    const auto manager = linker.ResolveDescriptor("Landroid/os/ServiceManager;");
    const auto get = linker.FindDirectMethod(manager, "getService", "(Ljava/lang/String;)Landroid/os/IBinder;");
    const auto convert = linker.FindDirectMethod(linker.ResolveDescriptor(stub), "asInterface",
                                                 std::string("(Landroid/os/IBinder;)") + interface_type);
    if (!get || !convert) throw std::logic_error("local Binder service entry is unavailable");
    const auto service_name = vm.NewStringUtf8(name);
    const auto binder = RequireLocalBinderCall(vm, vm.Call(*get, std::array{dx::VmValue::Ref(service_name)})).ref;
    return RequireLocalBinderCall(vm, vm.Call(*convert, std::array{dx::VmValue::Ref(binder)})).ref;
}

void RejectUnsupportedServiceMethod(dx::IntrinsicClassBuilder& builder, std::string_view owner, const char* name,
                                    const char* descriptor) {
    const auto signature = std::string(owner) + "." + name + descriptor;
    builder.VirtualMethod(name, descriptor, [signature](dx::IntrinsicContext& call) -> dx::VmValue {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented(signature, 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", signature};
    });
}

Decl Declare_local_ServiceManager_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class(kLocalServiceManager, "Landroid/os/ServiceManagerNative;");
    const auto lookup = [context](dx::IntrinsicContext& call) {
        const auto name = call.arguments[0].ref.IsValid() ? call.vm.StringUtf8(call.arguments[0].ref) : "null";
        if (const auto cached = context->local_binder_services.find(name);
            cached != context->local_binder_services.end())
            return dx::VmValue::Ref(cached->second);
        for (const auto& service : kLocalServices) {
            if (name != service.name) continue;
            const auto binder = ConstructLocalBinder(call.vm, service.descriptor, service.stub);
            return dx::VmValue::Ref(context->local_binder_services.try_emplace(name, binder).first->second);
        }
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.service_manager." + name, 0);
        return dx::VmValue::Ref(dx::VmObjectRef{});
    };
    builder.VirtualMethod("getService", "(Ljava/lang/String;)Landroid/os/IBinder;", lookup);
    builder.VirtualMethod("checkService", "(Ljava/lang/String;)Landroid/os/IBinder;", lookup);
    builder.VirtualMethod("listServices", "()[Ljava/lang/String;", [](dx::IntrinsicContext& call) {
        auto& linker = call.vm.Linker();
        const auto string_type = linker.ResolveDescriptor("Ljava/lang/String;");
        const auto array_type = linker.ResolveDescriptor("[Ljava/lang/String;");
        const auto count = std::size(kLocalServices);
        const auto result = call.vm.Model().NewObjectArray(array_type, string_type, static_cast<JniSize>(count));
        const auto root = call.vm.ProtectReferences(std::array{result});
        JniSize index = 0;
        for (const auto& service : kLocalServices)
            call.vm.Model().SetObjectElement(result, index++, call.vm.NewStringUtf8(service.name));
        return dx::VmValue::Ref(result);
    });
    DenyServiceMethod(builder, "addService", "(Ljava/lang/String;Landroid/os/IBinder;Z)V", "ADD_SERVICE");
    DenyServiceMethod(builder, "setPermissionController", "(Landroid/os/IPermissionController;)V",
                      "SET_PERMISSION_CONTROLLER");
    return std::move(builder).Build();
}

namespace {

constexpr char kUserHandle[] = "Landroid/os/UserHandle;";
constexpr char kUserInfo[] = "Landroid/content/pm/UserInfo;";
constexpr char kPackageManager[] = "Landroid/content/pm/PackageManager;";
constexpr char kGlobalSettings[] = "Landroid/provider/Settings$Global;";

dx::VmValue CallServiceStatic(dx::Interpreter& vm, const char* owner, const char* name, const char* descriptor,
                              std::span<const dx::VmValue> arguments = {}) {
    const auto method = vm.Linker().FindDirectMethod(vm.Linker().ResolveDescriptor(owner), name, descriptor);
    if (!method) throw std::logic_error(std::string(owner) + " method is unavailable: " + name);
    return RequireLocalBinderCall(vm, vm.Call(*method, arguments));
}

std::uint32_t ServiceStaticSlot(dx::Interpreter& vm, const char* owner, const char* name, const char* descriptor) {
    auto& linker = vm.Linker();
    const auto type = linker.ResolveDescriptor(owner);
    static_cast<void>(RequireLocalBinderCall(vm, vm.EnsureClassInitialized(type)));
    const auto field = linker.FindFieldRecursive(type, name, descriptor);
    if (!field) throw std::logic_error(std::string(owner) + " field is unavailable: " + name);
    const auto& definition = linker.Field(*field);
    return linker.Class(definition.owner).static_storage[definition.slot];
}

std::int32_t ServiceIntConstant(dx::Interpreter& vm, const char* owner, const char* name) {
    return static_cast<std::int32_t>(ServiceStaticSlot(vm, owner, name, "I"));
}

bool HasLocalServicePermission(dx::Interpreter& vm, const Context& context, const char* permission) {
    const auto activity = GetLocalServiceInterface(vm, "activity", "Landroid/app/ActivityManagerNative;",
                                                   "Landroid/app/IActivityManager;");
    const auto name =
        dx::VmObjectRef{ServiceStaticSlot(vm, "Landroid/Manifest$permission;", permission, "Ljava/lang/String;")};
    const auto result = CallAndroidMethod(vm, activity, "checkPermission", "(Ljava/lang/String;II)I",
                                          {dx::VmValue::Ref(name), dx::VmValue::Int(kGuestProcessId),
                                           dx::VmValue::Int(static_cast<std::int32_t>(context->application_uid))});
    return result.AsInt() == ServiceIntConstant(vm, kPackageManager, "PERMISSION_GRANTED");
}

void RequireManageUsers(dx::Interpreter& vm, const Context& context, const char* message) {
    const auto uid = static_cast<std::int32_t>(context->application_uid);
    if (uid != 0 && uid != ServiceIntConstant(vm, "Landroid/os/Process;", "SYSTEM_UID") &&
        !HasLocalServicePermission(vm, context, "MANAGE_USERS"))
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                              std::string("You need MANAGE_USERS permission to: ") + message};
}

std::int32_t UserOwner(dx::Interpreter& vm) {
    return ServiceIntConstant(vm, kUserHandle, "USER_OWNER");
}

dx::VmObjectRef NewOwnerUserInfo(dx::Interpreter& vm) {
    constexpr auto resources_type = "Landroid/content/res/Resources;";
    const auto flag = [&](const char* name) { return ServiceIntConstant(vm, kUserInfo, name); };
    const auto flags = flag("FLAG_ADMIN") | flag("FLAG_PRIMARY") | flag("FLAG_INITIALIZED");
    const auto owner_name = ServiceIntConstant(vm, "Lcom/android/internal/R$string;", "owner_name");
    const auto resources = CallServiceStatic(vm, resources_type, "getSystem", "()Landroid/content/res/Resources;").ref;
    const auto name =
        CallAndroidMethod(vm, resources, "getString", "(I)Ljava/lang/String;", {dx::VmValue::Int(owner_name)}).ref;
    const auto name_root = vm.ProtectReferences(std::array{name});
    return NewPlatformObject(vm, kUserInfo, "(ILjava/lang/String;I)V",
                             {dx::VmValue::Int(UserOwner(vm)), dx::VmValue::Ref(name), dx::VmValue::Int(flags)});
}

std::int32_t ApplicationRestrictionsPackageUid(dx::Interpreter& vm, dx::VmObjectRef package, std::int32_t user) {
    if (!package.IsValid()) return -1;
    const auto flags = ServiceIntConstant(vm, kPackageManager, "GET_UNINSTALLED_PACKAGES");
    const auto manager = GetLocalServiceInterface(vm, "package", "Landroid/content/pm/IPackageManager$Stub;",
                                                  "Landroid/content/pm/IPackageManager;");
    const auto info = CallAndroidMethod(vm, manager, "getApplicationInfo",
                                        "(Ljava/lang/String;II)Landroid/content/pm/ApplicationInfo;",
                                        {dx::VmValue::Ref(package), dx::VmValue::Int(flags), dx::VmValue::Int(user)})
                          .ref;
    // ApplicationPackageManager reports the local PMS's null result as NameNotFoundException.
    if (!info.IsValid()) return -1;
    const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(info), "uid", "I");
    if (!field) throw std::logic_error("ApplicationInfo.uid is unavailable");
    return static_cast<std::int32_t>(vm.Model().InstanceSlots(info)[vm.Linker().Field(*field).slot].bits);
}

std::int32_t RestrictionsCallingUser(dx::Interpreter& vm, const Context& context) {
    return CallServiceStatic(vm, kUserHandle, "getUserId", "(I)I",
                             std::array{dx::VmValue::Int(static_cast<std::int32_t>(context->application_uid))})
        .AsInt();
}

void CheckApplicationRestrictionsCaller(dx::Interpreter& vm, const Context& context, dx::VmObjectRef package,
                                        std::int32_t calling_user, std::int32_t user, const char* message) {
    if (user == calling_user) {
        const auto uid = ApplicationRestrictionsPackageUid(vm, package, calling_user);
        if (CallServiceStatic(vm, kUserHandle, "isSameApp", "(II)Z",
                              std::array{dx::VmValue::Int(static_cast<std::int32_t>(context->application_uid)),
                                         dx::VmValue::Int(uid)})
                .AsInt())
            return;
    }
    RequireManageUsers(vm, context, message);
}

std::u16string RestrictionsPackageName(dx::Interpreter& vm, dx::VmObjectRef package) {
    return package.IsValid() ? vm.Model().StringValue(package) : std::u16string{};
}

dx::VmValue ReadApplicationRestrictions(dx::IntrinsicContext& call, const Context& context, std::int32_t calling_user,
                                        std::int32_t user) {
    auto& vm = call.vm;
    const auto package = call.arguments[0].ref;
    CheckApplicationRestrictionsCaller(vm, context, package, calling_user, user,
                                       "Only system can get restrictions for other users/apps");
    if (user == UserOwner(vm)) {
        const auto& restrictions = context->application_restrictions;
        if (const auto entry = restrictions.find(RestrictionsPackageName(vm, package)); entry != restrictions.end())
            return dx::VmValue::Ref(NewAndroidBundle(vm, entry->second));
    }
    return dx::VmValue::Ref(NewAndroidBundle(vm));
}

dx::VmObjectRef SnapshotApplicationRestrictions(dx::Interpreter& vm, dx::VmObjectRef source) {
    // Keep the stored Bundle parcelled so each read can copy it without sharing mutable values.
    const auto parcel = CallServiceStatic(vm, "Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
    const auto parcel_root = vm.ProtectReferences(std::array{parcel});
    const auto recycle = [&] { static_cast<void>(CallAndroidMethod(vm, parcel, "recycle", "()V")); };
    dx::VmObjectRef snapshot;
    try {
        static_cast<void>(
            CallAndroidMethod(vm, parcel, "writeBundle", "(Landroid/os/Bundle;)V", {dx::VmValue::Ref(source)}));
        static_cast<void>(CallAndroidMethod(vm, parcel, "setDataPosition", "(I)V", {dx::VmValue::Int(0)}));
        const auto loader = CallAndroidMethod(vm, source, "getClassLoader", "()Ljava/lang/ClassLoader;").ref;
        snapshot = CallAndroidMethod(vm, parcel, "readBundle", "(Ljava/lang/ClassLoader;)Landroid/os/Bundle;",
                                     {dx::VmValue::Ref(loader)})
                       .ref;
    } catch (const dx::VmJavaThrow& error) {
        const auto exception_root = vm.ProtectReferences(std::array{error.existing});
        recycle();
        throw;
    }
    const auto snapshot_root = vm.ProtectReferences(std::array{snapshot});
    recycle();
    return snapshot;
}

bool DropBoxTagEnabled(dx::Interpreter& vm, const Context& context, dx::VmObjectRef tag) {
    auto base = context->application_base_context;
    if (!base.IsValid()) {
        constexpr auto activity_thread = "Landroid/app/ActivityThread;";
        const auto thread =
            CallServiceStatic(vm, activity_thread, "currentActivityThread", "()Landroid/app/ActivityThread;").ref;
        base = CallAndroidMethod(vm, thread, "getSystemContext", "()Landroid/app/ContextImpl;").ref;
    }
    const auto resolver = CallAndroidMethod(vm, base, "getContentResolver", "()Landroid/content/ContentResolver;").ref;
    const auto resolver_root = vm.ProtectReferences(std::array{resolver});
    const auto prefix =
        dx::VmObjectRef{ServiceStaticSlot(vm, kGlobalSettings, "DROPBOX_TAG_PREFIX", "Ljava/lang/String;")};
    auto key = vm.Model().StringValue(prefix);
    key.append(tag.IsValid() ? vm.Model().StringChars(tag) : std::u16string_view(u"null"));
    const auto value =
        CallServiceStatic(vm, kGlobalSettings, "getString",
                          "(Landroid/content/ContentResolver;Ljava/lang/String;)Ljava/lang/String;",
                          std::array{dx::VmValue::Ref(resolver), dx::VmValue::Ref(vm.Model().NewString(key))})
            .ref;
    return !value.IsValid() || vm.Model().StringChars(value) != u"disabled";
}

}  // namespace

Decl Declare_local_UserManagerService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalUserManagerService;",
                                                    "Landroid/os/IUserManager$Stub;");
    builder.VirtualMethod("getApplicationRestrictions", "(Ljava/lang/String;)Landroid/os/Bundle;",
                          [context](dx::IntrinsicContext& call) {
                              const auto user = RestrictionsCallingUser(call.vm, context);
                              return ReadApplicationRestrictions(call, context, user, user);
                          });
    builder.VirtualMethod("getApplicationRestrictionsForUser", "(Ljava/lang/String;I)Landroid/os/Bundle;",
                          [context](dx::IntrinsicContext& call) {
                              return ReadApplicationRestrictions(
                                  call, context, RestrictionsCallingUser(call.vm, context), call.arguments[1].AsInt());
                          });
    builder.VirtualMethod("setApplicationRestrictions", "(Ljava/lang/String;Landroid/os/Bundle;I)V",
                          [context](dx::IntrinsicContext& call) {
                              auto& vm = call.vm;
                              const auto package = call.arguments[0].ref;
                              const auto user = call.arguments[2].AsInt();
                              CheckApplicationRestrictionsCaller(
                                  vm, context, package, RestrictionsCallingUser(vm, context), user,
                                  "Only system can set restrictions for other users/apps");
                              if (user == UserOwner(vm)) {
                                  const auto source = dx::IntrinsicCall(call).NonNullRef(1, "restrictions");
                                  const auto name = RestrictionsPackageName(vm, package);
                                  const auto snapshot = SnapshotApplicationRestrictions(vm, source);
                                  context->application_restrictions.insert_or_assign(name, snapshot);
                              }
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("getUserRestrictions", "(I)Landroid/os/Bundle;", [](dx::IntrinsicContext& call) {
        return dx::VmValue::Ref(
            dx::VmObjectRef{ServiceStaticSlot(call.vm, "Landroid/os/Bundle;", "EMPTY", "Landroid/os/Bundle;")});
    });
    for (const auto* method : {"isRestricted", "isGuestEnabled", "hasRestrictionsChallenge"})
        builder.VirtualMethod(method, "()Z", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    builder.VirtualMethod("getUserSerialNumber", "(I)I", [](dx::IntrinsicContext& call) {
        return dx::VmValue::Int(call.arguments[0].AsInt() == UserOwner(call.vm) ? 0 : -1);
    });
    builder.VirtualMethod("getUserHandle", "(I)I", [](dx::IntrinsicContext& call) {
        return dx::VmValue::Int(call.arguments[0].AsInt() == 0 ? UserOwner(call.vm) : -1);
    });
    builder.VirtualMethod("getUsers", "(Z)Ljava/util/List;", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        RequireManageUsers(vm, context, "query users");
        const auto owner = NewOwnerUserInfo(vm);
        const auto root = vm.ProtectReferences(std::array{owner});
        const auto list = NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
        static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(owner)}));
        return dx::VmValue::Ref(list);
    });
    builder.VirtualMethod("getUserInfo", "(I)Landroid/content/pm/UserInfo;", [context](dx::IntrinsicContext& call) {
        RequireManageUsers(call.vm, context, "query user");
        return dx::VmValue::Ref(call.arguments[0].AsInt() == UserOwner(call.vm) ? NewOwnerUserInfo(call.vm)
                                                                                : dx::VmObjectRef{});
    });
    builder.VirtualMethod("getUserIcon", "(I)Landroid/graphics/Bitmap;", [context](dx::IntrinsicContext& call) {
        RequireManageUsers(call.vm, context, "read users");
        return dx::VmValue::Ref(dx::VmObjectRef{});
    });
    builder.VirtualMethod("checkRestrictionsChallenge", "(Ljava/lang/String;)I", [context](dx::IntrinsicContext& call) {
        RequireManageUsers(call.vm, context, "Only system can verify the restrictions pin");
        return dx::VmValue::Int(
            ServiceIntConstant(call.vm, "Landroid/os/UserManager;", "PIN_VERIFICATION_FAILED_NOT_SET"));
    });
    builder.VirtualMethod("wipeUser", "(I)V", [context](dx::IntrinsicContext& call) {
        RequireManageUsers(call.vm, context, "wipe user");
        return dx::VmValue::Void();  // API 19 has no implementation after the permission check.
    });
    for (const auto& [name, descriptor, message] : {
             std::array{"createUser", "(Ljava/lang/String;I)Landroid/content/pm/UserInfo;",
                        "Only the system can create users"},
             std::array{"removeUser", "(I)Z", "Only the system can remove users"},
             std::array{"setUserName", "(ILjava/lang/String;)V", "rename users"},
             std::array{"setUserIcon", "(ILandroid/graphics/Bitmap;)V", "update users"},
             std::array{"setGuestEnabled", "(Z)V", "enable guest users"},
             std::array{"setUserRestrictions", "(Landroid/os/Bundle;I)V", "setUserRestrictions"},
             std::array{"setRestrictionsChallenge", "(Ljava/lang/String;)Z",
                        "Only system can modify the restrictions pin"},
             std::array{"removeRestrictions", "()V", "Only system can remove restrictions"},
         }) {
        const auto capability = std::string("android.os.IUserManager.") + name + descriptor;
        builder.VirtualMethod(name, descriptor,
                              [context, message, capability](dx::IntrinsicContext& call) -> dx::VmValue {
                                  RequireManageUsers(call.vm, context, message);
                                  if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented(capability, 0);
                                  throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", capability};
                              });
    }
    return std::move(builder).Build();
}

Decl Declare_local_DropBoxService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalDropBoxService;",
                                                    "Lcom/android/internal/os/IDropBoxManagerService$Stub;");
    builder.VirtualMethod("isTagEnabled", "(Ljava/lang/String;)Z", [context](dx::IntrinsicContext& call) {
        return dx::VmValue::Int(DropBoxTagEnabled(call.vm, context, call.arguments[0].ref));
    });
    builder.VirtualMethod("add", "(Landroid/os/DropBoxManager$Entry;)V", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto entry = dx::IntrinsicCall(call).NonNullRef(0, "entry");
        const auto tag = CallAndroidMethod(vm, entry, "getTag", "()Ljava/lang/String;").ref;
        const auto tag_root = vm.ProtectReferences(std::array{tag});
        const auto flags = CallAndroidMethod(vm, entry, "getFlags", "()I").AsInt();
        if ((flags & ServiceIntConstant(vm, "Landroid/os/DropBoxManager;", "IS_EMPTY")) != 0)
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", ""};
        // Apply the ROM tag filter. Enabled entries are accepted into a sink with no stored records.
        static_cast<void>(DropBoxTagEnabled(vm, context, tag));
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("getNextEntry", "(Ljava/lang/String;J)Landroid/os/DropBoxManager$Entry;",
                          [context](dx::IntrinsicContext& call) {
                              if (!HasLocalServicePermission(call.vm, context, "READ_LOGS"))
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                                        "READ_LOGS permission required"};
                              return dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    return std::move(builder).Build();
}

Decl Declare_com_android_internal_os_BinderInternal_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lcom/android/internal/os/BinderInternal;");
    builder.MergesBootClass();
    builder.StaticMethod(
        "getContextObject", "()Landroid/os/IBinder;",
        [context](dx::IntrinsicContext& call) {
            constexpr auto key = "binder.context";
            if (const auto found = context->singletons.find(key); found != context->singletons.end())
                return dx::VmValue::Ref(found->second);
            const auto binder =
                ConstructLocalBinder(call.vm, kLocalServiceManager, "Landroid/os/ServiceManagerNative;");
            return dx::VmValue::Ref(context->singletons.try_emplace(key, binder).first->second);
        },
        dx::kAccPublic | dx::kAccStatic | dx::kAccFinal | dx::kAccNative);
    builder.StaticMethod(
        "handleGc", "()V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); },
        dx::kAccStatic | dx::kAccFinal | dx::kAccNative);
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {
Decl Declare_android_os_SystemClock_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/SystemClock;");
    builder.MergesBootClass();
    constexpr auto native_flags = dx::kAccPublic | dx::kAccStatic | dx::kAccNative;
    const auto millis = [context](dx::IntrinsicContext&) { return dx::VmValue::Long(context->UptimeMillis()); };
    builder.StaticMethod("uptimeMillis", "()J", millis, native_flags);
    builder.StaticMethod("elapsedRealtime", "()J", millis, native_flags);
    builder.StaticMethod(
        "elapsedRealtimeNanos", "()J",
        [context](dx::IntrinsicContext&) { return dx::VmValue::Long(context->uptime_nanos.load()); }, native_flags);
    const auto thread_time = [](dx::IntrinsicContext&) {
        const auto account = base::CurrentCpuTimeAccount();
        return account ? account->Sample().run_ns : 0U;
    };
    builder.StaticMethod(
        "currentThreadTimeMillis", "()J",
        [thread_time](dx::IntrinsicContext& call) {
            return dx::VmValue::Long(static_cast<std::int64_t>(thread_time(call) / 1'000'000));
        },
        native_flags);
    builder.StaticMethod(
        "currentThreadTimeMicro", "()J",
        [thread_time](dx::IntrinsicContext& call) {
            return dx::VmValue::Long(static_cast<std::int64_t>(thread_time(call) / 1000));
        },
        native_flags);
    builder.StaticMethod(
        "setCurrentTimeMillis", "(J)Z", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); }, native_flags);
    return std::move(builder).Build();
}
}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {

Decl Declare_android_os_Parcel_Natives(const Context& context) {
    using Backing = DexVmAndroidContext::ParcelBacking;
    constexpr std::size_t kMaxParcelBytes = 16U * 1024U * 1024U;
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/Parcel;");
    builder.MergesBootClass();

    const auto require = [context](const std::int32_t raw) -> Backing& {
        if (raw <= 0) throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "invalid Parcel token"};
        const auto found = context->parcel_backings.find(static_cast<std::uint32_t>(raw));
        if (found == context->parcel_backings.end())
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "stale Parcel token"};
        return found->second;
    };
    const auto resize = [](Backing& parcel, const std::size_t size) {
        if (size > kMaxParcelBytes)
            throw dx::VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "Parcel exceeds OGPlay limit"};
        parcel.bytes.resize(size);
        if (parcel.position > size) parcel.position = size;
        std::erase_if(parcel.binders, [size](const auto& record) {
            return record.offset >= size || record.span > size - record.offset;
        });
    };
    const auto write = [resize](Backing& parcel, const std::span<const std::byte> bytes) {
        if (bytes.size() > kMaxParcelBytes - parcel.position)
            throw dx::VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "Parcel exceeds OGPlay limit"};
        const auto end = parcel.position + bytes.size();
        if (end > parcel.bytes.size()) resize(parcel, end);
        std::erase_if(parcel.binders, [start = parcel.position, end](const auto& record) {
            return record.offset < end && start < record.offset + record.span;
        });
        std::copy(bytes.begin(), bytes.end(), parcel.bytes.begin() + static_cast<std::ptrdiff_t>(parcel.position));
        parcel.position = end;
    };
    const auto read = [](Backing& parcel, const std::size_t count) {
        if (count > parcel.bytes.size() - std::min(parcel.position, parcel.bytes.size()))
            return std::span<const std::byte>{};
        const auto start = parcel.position;
        parcel.position += count;
        return std::span<const std::byte>(parcel.bytes).subspan(start, count);
    };
    const auto write32 = [write](Backing& parcel, const std::uint32_t value) {
        const std::array bytes{std::byte(value), std::byte(value >> 8U), std::byte(value >> 16U),
                               std::byte(value >> 24U)};
        write(parcel, bytes);
    };
    const auto read32 = [read](Backing& parcel) {
        const auto bytes = read(parcel, 4U);
        if (bytes.empty()) return std::uint32_t{};
        return std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8U) | (std::uint32_t(bytes[2]) << 16U) |
               (std::uint32_t(bytes[3]) << 24U);
    };
    const auto write64 = [write](Backing& parcel, const std::uint64_t value) {
        std::array<std::byte, 8> bytes{};
        for (std::size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = std::byte(value >> (i * 8U));
        write(parcel, bytes);
    };
    const auto read64 = [read](Backing& parcel) {
        const auto bytes = read(parcel, 8U);
        std::uint64_t value{};
        for (std::size_t i = 0; i < bytes.size(); ++i)
            value |= std::uint64_t(bytes[i]) << (i * 8U);
        return value;
    };
    const auto native_flags = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;

    builder.StaticMethod(
        "nativeCreate", "()I",
        [context](dx::IntrinsicContext&) {
            const auto token = context->next_parcel_token;
            if (token > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
                throw dx::VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "Parcel token space exhausted"};
            context->parcel_backings.emplace(token, Backing{});
            ++context->next_parcel_token;
            return dx::VmValue::Int(static_cast<std::int32_t>(token));
        },
        native_flags);
    builder.StaticMethod(
        "nativeFreeBuffer", "(I)V",
        [require](dx::IntrinsicContext& call) {
            auto& parcel = require(call.arguments[0].AsInt());
            parcel.bytes.clear();
            parcel.position = 0;
            parcel.binders.clear();
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeDestroy", "(I)V",
        [context](dx::IntrinsicContext& call) {
            const auto token = static_cast<std::uint32_t>(call.arguments[0].AsInt());
            context->parcel_backings.erase(token);
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeDataSize", "(I)I",
        [require](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(static_cast<std::int32_t>(require(call.arguments[0].AsInt()).bytes.size()));
        },
        native_flags);
    builder.StaticMethod(
        "nativeDataAvail", "(I)I",
        [require](dx::IntrinsicContext& call) {
            const auto& p = require(call.arguments[0].AsInt());
            return dx::VmValue::Int(static_cast<std::int32_t>(p.bytes.size() - std::min(p.position, p.bytes.size())));
        },
        native_flags);
    builder.StaticMethod(
        "nativeDataPosition", "(I)I",
        [require](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(static_cast<std::int32_t>(require(call.arguments[0].AsInt()).position));
        },
        native_flags);
    builder.StaticMethod(
        "nativeDataCapacity", "(I)I",
        [require](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(static_cast<std::int32_t>(require(call.arguments[0].AsInt()).bytes.capacity()));
        },
        native_flags);
    builder.StaticMethod(
        "nativeSetDataSize", "(II)V",
        [require, resize](dx::IntrinsicContext& call) {
            if (call.arguments[1].AsInt() < 0) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "size"};
            resize(require(call.arguments[0].AsInt()), static_cast<std::size_t>(call.arguments[1].AsInt()));
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeSetDataPosition", "(II)V",
        [require](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto pos = call.arguments[1].AsInt();
            if (pos < 0 || static_cast<std::size_t>(pos) > p.bytes.size())
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "position"};
            p.position = static_cast<std::size_t>(pos);
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeSetDataCapacity", "(II)V",
        [require](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto size = call.arguments[1].AsInt();
            if (size < 0 || static_cast<std::size_t>(size) > kMaxParcelBytes)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "capacity"};
            p.bytes.reserve(static_cast<std::size_t>(size));
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativePushAllowFds", "(IZ)Z",
        [require](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const bool old = p.allow_fds;
            p.allow_fds = call.arguments[1].AsInt() != 0;
            return dx::VmValue::Int(old ? 1 : 0);
        },
        native_flags);
    builder.StaticMethod(
        "nativeRestoreAllowFds", "(IZ)V",
        [require](dx::IntrinsicContext& call) {
            require(call.arguments[0].AsInt()).allow_fds = call.arguments[1].AsInt() != 0;
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteInt", "(II)V",
        [require, write32](dx::IntrinsicContext& call) {
            write32(require(call.arguments[0].AsInt()), static_cast<std::uint32_t>(call.arguments[1].AsInt()));
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeReadInt", "(I)I",
        [require, read32](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(static_cast<std::int32_t>(read32(require(call.arguments[0].AsInt()))));
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteLong", "(IJ)V",
        [require, write64](dx::IntrinsicContext& call) {
            write64(require(call.arguments[0].AsInt()), static_cast<std::uint64_t>(call.arguments[1].AsLong()));
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeReadLong", "(I)J",
        [require, read64](dx::IntrinsicContext& call) {
            return dx::VmValue::Long(static_cast<std::int64_t>(read64(require(call.arguments[0].AsInt()))));
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteFloat", "(IF)V",
        [require, write32](dx::IntrinsicContext& call) {
            write32(require(call.arguments[0].AsInt()), std::bit_cast<std::uint32_t>(call.arguments[1].AsFloat()));
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeReadFloat", "(I)F",
        [require, read32](dx::IntrinsicContext& call) {
            return dx::VmValue::Float(std::bit_cast<float>(read32(require(call.arguments[0].AsInt()))));
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteDouble", "(ID)V",
        [require, write64](dx::IntrinsicContext& call) {
            write64(require(call.arguments[0].AsInt()), std::bit_cast<std::uint64_t>(call.arguments[1].AsDouble()));
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeReadDouble", "(I)D",
        [require, read64](dx::IntrinsicContext& call) {
            return dx::VmValue::Double(std::bit_cast<double>(read64(require(call.arguments[0].AsInt()))));
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteString", "(ILjava/lang/String;)V",
        [require, write32, write](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto ref = call.arguments[1].ref;
            if (!ref.IsValid()) {
                write32(p, 0xffffffffU);
                return dx::VmValue::Void();
            }
            const auto value = call.vm.Model().StringValue(ref);
            write32(p, static_cast<std::uint32_t>(value.size()));
            for (const auto unit : value) {
                const std::array bytes{std::byte(unit), std::byte(unit >> 8U)};
                write(p, bytes);
            }
            const std::array zero{std::byte{0}, std::byte{0}};
            write(p, zero);
            while ((p.position & 3U) != 0U) {
                const std::array pad{std::byte{0}};
                write(p, pad);
            }
            return dx::VmValue::Void();
        },
        native_flags);
    const auto readString = [read32, read](Backing& p) -> std::optional<std::u16string> {
        const auto length = read32(p);
        if (length > kMaxParcelBytes / 2U) return std::nullopt;
        // readString16Inplace consumes the terminator and padding in one read.
        const auto bytes = read(p, ((length + 1U) * 2U + 3U) & ~3U);
        if (bytes.empty()) return std::nullopt;
        std::u16string value;
        value.reserve(length);
        for (std::size_t i = 0; i < length; ++i)
            value.push_back(char16_t(std::uint16_t(bytes[2 * i]) | (std::uint16_t(bytes[2 * i + 1]) << 8U)));
        return value;
    };
    builder.StaticMethod(
        "nativeReadString", "(I)Ljava/lang/String;",
        [require, readString](dx::IntrinsicContext& call) {
            const auto value = readString(require(call.arguments[0].AsInt()));
            return dx::VmValue::Ref(value ? call.vm.Model().NewString(*value) : dx::VmObjectRef{});
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteByteArray", "(I[BII)V",
        [require, write32, write](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto array = call.arguments[1].ref;
            const auto offset = call.arguments[2].AsInt(), length = call.arguments[3].AsInt();
            if (!array.IsValid()) {
                write32(p, 0xffffffffU);
                return dx::VmValue::Void();
            }
            const auto total = call.vm.Model().ArrayLength(array);
            if (offset < 0 || length < 0 || offset > total || length > total - offset)
                throw dx::VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "byte array range"};
            write32(p, static_cast<std::uint32_t>(length));
            const auto bytes = call.vm.Model().ReadByteRegion(array, offset, length);
            write(p, bytes);
            while ((p.position & 3U) != 0U) {
                const std::array pad{std::byte{0}};
                write(p, pad);
            }
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeCreateByteArray", "(I)[B",
        [require, read32, read](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto length = read32(p);
            if (length > kMaxParcelBytes) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto bytes = read(p, (length + 3U) & ~3U);
            if (bytes.size() < length) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto result = call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[B"),
                                                                  JniPrimitiveKind::byte, static_cast<JniSize>(length));
            call.vm.Model().WriteByteRegion(result, 0, bytes.first(length));
            return dx::VmValue::Ref(result);
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteStrongBinder", "(ILandroid/os/IBinder;)V",
        [require, write](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto offset = p.position;
            std::array<std::byte, 16> flat{};
            write(p, flat);
            if (call.arguments[1].ref.IsValid()) p.binders.push_back({offset, flat.size(), call.arguments[1].ref});
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeReadStrongBinder", "(I)Landroid/os/IBinder;",
        [require, read](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto offset = p.position;
            if (read(p, 16U).empty()) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto it = std::find_if(p.binders.begin(), p.binders.end(),
                                         [offset](const auto& r) { return r.offset == offset; });
            return dx::VmValue::Ref(it == p.binders.end() ? dx::VmObjectRef{} : it->binder);
        },
        native_flags);
    builder.StaticMethod(
        "nativeHasFileDescriptors", "(I)Z", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); }, native_flags);
    const auto fd_unsupported = [](dx::IntrinsicContext& call) -> dx::VmValue {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.parcel.file_descriptors", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "Parcel file descriptors are unsupported"};
    };
    builder.StaticMethod("nativeWriteFileDescriptor", "(ILjava/io/FileDescriptor;)V", fd_unsupported, native_flags);
    builder.StaticMethod("nativeReadFileDescriptor", "(I)Ljava/io/FileDescriptor;", fd_unsupported, native_flags);
    constexpr auto package_native = dx::kAccStatic | dx::kAccNative;
    builder.StaticMethod(
        "openFileDescriptor", "(Ljava/lang/String;I)Ljava/io/FileDescriptor;",
        [](dx::IntrinsicContext& call) {
            const auto path_ref = dx::IntrinsicCall(call).NonNullRef(0, "path");
            const auto path = call.vm.StringUtf8(path_ref);
            const auto mode = call.arguments[1].AsInt();
            const auto access = mode & 0x30000000;
            try {
                const auto file = call.vm.IO().OpenFile(path, {.read = access != 0x20000000,
                                                               .write = access == 0x20000000 || access == 0x30000000,
                                                               .create = (mode & 0x08000000) != 0,
                                                               .truncate = (mode & 0x04000000) != 0,
                                                               .append = (mode & 0x02000000) != 0});
                const auto fd = call.vm.NewIntrinsicInstance("Ljava/io/FileDescriptor;");
                const auto root = call.vm.ProtectReferences(std::array{fd});
                call.vm.IO().SetDescriptor(fd, {dx::IoRuntime::DescriptorKind::vfs_path, path, 0, false, {}, {}, file});
                call.vm.IO().BindFileStream(fd, file, false);
                static_cast<void>(CallAndroidMethod(call.vm, fd, "setInt$", "(I)V", {dx::VmValue::Int(file->handle)}));
                return dx::VmValue::Ref(fd);
            } catch (const dx::IoRuntimeError& error) {
                throw dx::VmJavaThrow{"Ljava/io/FileNotFoundException;", error.what()};
            }
        },
        package_native);
    builder.StaticMethod(
        "dupFileDescriptor", "(Ljava/io/FileDescriptor;)Ljava/io/FileDescriptor;",
        [](dx::IntrinsicContext& call) {
            const auto original = dx::IntrinsicCall(call).NonNullRef(0, "fd");
            const auto handle = CallAndroidMethod(call.vm, original, "getInt$", "()I").AsInt();
            if (handle < 0) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "bad FileDescriptor"};
            try {
                static_cast<void>(call.vm.IO().ResolveDescriptor(original, handle));
                const auto fd = call.vm.NewIntrinsicInstance("Ljava/io/FileDescriptor;");
                const auto root = call.vm.ProtectReferences(std::array{fd});
                call.vm.IO().DuplicateDescriptor(original, fd);
                static_cast<void>(CallAndroidMethod(call.vm, fd, "setInt$", "(I)V",
                                                    {dx::VmValue::Int(call.vm.IO().Descriptor(fd).file->handle)}));
                return dx::VmValue::Ref(fd);
            } catch (const dx::IoRuntimeError& error) {
                throw dx::VmJavaThrow{"Ljava/io/IOException;", error.what()};
            }
        },
        package_native);
    builder.StaticMethod(
        "closeFileDescriptor", "(Ljava/io/FileDescriptor;)V",
        [](dx::IntrinsicContext& call) {
            const auto fd = dx::IntrinsicCall(call).NonNullRef(0, "fd");
            const auto handle = CallAndroidMethod(call.vm, fd, "getInt$", "()I").AsInt();
            if (handle >= 0) {
                static_cast<void>(CallAndroidMethod(call.vm, fd, "setInt$", "(I)V", {dx::VmValue::Int(-1)}));
                // AOSP Parcel ignores close(2) errors, unlike Posix.close.
                try {
                    static_cast<void>(call.vm.IO().ResolveDescriptor(fd, handle));
                    call.vm.IO().CloseDescriptor(fd);
                } catch (const dx::IoRuntimeError&) {
                }
            }
            return dx::VmValue::Void();
        },
        package_native);
    builder.StaticMethod(
        "clearFileDescriptor", "(Ljava/io/FileDescriptor;)V",
        [](dx::IntrinsicContext& call) {
            const auto fd = dx::IntrinsicCall(call).NonNullRef(0, "fd");
            call.vm.IO().ForgetDescriptor(fd);
            static_cast<void>(CallAndroidMethod(call.vm, fd, "setInt$", "(I)V", {dx::VmValue::Int(-1)}));
            return dx::VmValue::Void();
        },
        package_native);
    builder.StaticMethod(
        "nativeMarshall", "(I)[B",
        [require](dx::IntrinsicContext& call) {
            const auto& p = require(call.arguments[0].AsInt());
            if (!p.binders.empty())
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "cannot marshall Binder objects"};
            const auto result = call.vm.Model().NewPrimitiveArray(
                call.vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte, static_cast<JniSize>(p.bytes.size()));
            call.vm.Model().WriteByteRegion(result, 0, p.bytes);
            return dx::VmValue::Ref(result);
        },
        native_flags);
    builder.StaticMethod(
        "nativeUnmarshall", "(I[BII)V",
        [require, resize](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto array = call.arguments[1].ref;
            const auto offset = call.arguments[2].AsInt(), length = call.arguments[3].AsInt();
            if (!array.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "data"};
            const auto total = call.vm.Model().ArrayLength(array);
            if (offset < 0 || length < 0 || offset > total || length > total - offset)
                throw dx::VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "unmarshall range"};
            resize(p, static_cast<std::size_t>(length));
            const auto bytes = call.vm.Model().ReadByteRegion(array, offset, length);
            std::copy(bytes.begin(), bytes.end(), p.bytes.begin());
            p.position = 0;
            p.binders.clear();
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeAppendFrom", "(IIII)V",
        [require, write](dx::IntrinsicContext& call) {
            auto& target = require(call.arguments[0].AsInt());
            auto& source = require(call.arguments[1].AsInt());
            const auto offset = call.arguments[2].AsInt(), length = call.arguments[3].AsInt();
            if (offset < 0 || length < 0 || static_cast<std::size_t>(offset) > source.bytes.size() ||
                static_cast<std::size_t>(length) > source.bytes.size() - static_cast<std::size_t>(offset))
                throw dx::VmJavaThrow{"Ljava/lang/IndexOutOfBoundsException;", "append range"};
            const auto source_start = static_cast<std::size_t>(offset),
                       source_end = source_start + static_cast<std::size_t>(length);
            for (const auto& record : source.binders) {
                const bool overlaps = record.offset < source_end && source_start < record.offset + record.span;
                const bool contained = record.offset >= source_start && record.offset + record.span <= source_end;
                if (overlaps && !contained)
                    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "partial Binder record append"};
            }
            const auto source_records = source.binders;
            const auto target_start = target.position;
            const std::vector copy(source.bytes.begin() + offset, source.bytes.begin() + offset + length);
            write(target, copy);
            for (const auto& record : source_records)
                if (record.offset >= source_start && record.offset + record.span <= source_end)
                    target.binders.push_back({target_start + record.offset - source_start, record.span, record.binder});
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeWriteInterfaceToken", "(ILjava/lang/String;)V",
        [context, require, write32, write](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            // API19 STRICT_MODE_PENALTY_GATHER. Recording a mask does not run detectors.
            write32(p, static_cast<std::uint32_t>(
                           context->binder_threads[call.vm.CurrentContextToken()].strict_mode_policy) |
                           0x100U);
            const auto value = call.vm.Model().StringValue(call.arguments[1].ref);
            write32(p, static_cast<std::uint32_t>(value.size()));
            for (const auto unit : value) {
                const std::array bytes{std::byte(unit), std::byte(unit >> 8U)};
                write(p, bytes);
            }
            const std::array zero{std::byte{0}, std::byte{0}};
            write(p, zero);
            while ((p.position & 3U) != 0U) {
                const std::array pad{std::byte{0}};
                write(p, pad);
            }
            return dx::VmValue::Void();
        },
        native_flags);
    builder.StaticMethod(
        "nativeEnforceInterface", "(ILjava/lang/String;)V",
        [context, require, read32, readString](dx::IntrinsicContext& call) {
            auto& p = require(call.arguments[0].AsInt());
            const auto policy = read32(p);
            const auto actual = readString(p);
            if (!actual || *actual != call.vm.Model().StringValue(call.arguments[1].ref))
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Binder interface mismatch"};
            context->binder_threads[call.vm.CurrentContextToken()].strict_mode_policy =
                static_cast<std::int32_t>(policy);
            return dx::VmValue::Void();
        },
        native_flags);
    return std::move(builder).Build();
}

Decl Declare_local_PowerService_Class(const Context& context) {
    auto builder =
        dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalPowerService;", "Landroid/os/IPowerManager$Stub;");
    builder.VirtualMethod("isScreenOn", "()Z", [context](dx::IntrinsicContext&) {
        return dx::VmValue::Int(context->device_state.power.screen_on);
    });
    builder.VirtualMethod(
        "acquireWakeLock", "(Landroid/os/IBinder;ILjava/lang/String;Ljava/lang/String;Landroid/os/WorkSource;)V",
        [context](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "WAKE_LOCK");
            const auto lock = dx::IntrinsicCall(call).NonNullRef(0, "lock");
            const auto level = call.arguments[1].AsInt() & 0xffff;
            if (level != 1 && level != 6 && level != 10 && level != 26 && level != 32)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Invalid wake lock level"};
            static_cast<void>(dx::IntrinsicCall(call).NonNullRef(2, "tag"));
            if (call.arguments[4].ref.IsValid())
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "UPDATE_DEVICE_STATS is required"};
            context->device_state.power.wake_locks.insert(lock);
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("releaseWakeLock", "(Landroid/os/IBinder;I)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "WAKE_LOCK");
        context->device_state.power.wake_locks.erase(call.arguments[0].ref);
        return dx::VmValue::Void();
    });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setAttentionLight", "(ZI)V"},
             std::pair{"setTemporaryScreenAutoBrightnessAdjustmentSettingOverride", "(F)V"},
             std::pair{"setTemporaryScreenBrightnessSettingOverride", "(I)V"},
             std::pair{"setMaximumScreenOffTimeoutFromDeviceAdmin", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "DEVICE_POWER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"reboot", "(ZLjava/lang/String;Z)V"},
             std::pair{"shutdown", "(ZZ)V"},
             std::pair{"crash", "(Ljava/lang/String;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "REBOOT");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"acquireWakeLockWithUid", "(Landroid/os/IBinder;ILjava/lang/String;Ljava/lang/String;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "UPDATE_DEVICE_STATS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"userActivity", "(JII)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }

    for (const auto& [name, descriptor] : std::array{
             std::pair{"wakeUp", "(J)V"},
             std::pair{"goToSleep", "(JI)V"},
             std::pair{"nap", "(J)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext& call) -> dx::VmValue {
            if (call.arguments[0].AsLong() > context->UptimeMillis())
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "event time must not be in the future"};
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "DEVICE_POWER is required"};
        });
    }
    builder.VirtualMethod("isWakeLockLevelSupported", "(I)Z", [](dx::IntrinsicContext& call) {
        const auto level = call.arguments[0].AsInt();
        return dx::VmValue::Int(level == 1 || level == 6 || level == 10 || level == 26);
    });
    builder.VirtualMethod("updateWakeLockWorkSource", "(Landroid/os/IBinder;Landroid/os/WorkSource;)V",
                          [context](dx::IntrinsicContext& call) {
                              RequireServicePermission(context, "WAKE_LOCK");
                              const auto lock = dx::IntrinsicCall(call).NonNullRef(0, "lock");
                              if (call.arguments[1].ref.IsValid())
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                                        "UPDATE_DEVICE_STATS is required"};
                              if (!context->device_state.power.wake_locks.contains(lock))
                                  throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Wake lock not active"};
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("updateWakeLockUids", "(Landroid/os/IBinder;[I)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "WAKE_LOCK");
        const auto lock = dx::IntrinsicCall(call).NonNullRef(0, "lock");
        const auto uids = call.arguments[1].ref;
        if (uids.IsValid() && call.vm.Model().ArrayLength(uids))
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "UPDATE_DEVICE_STATS is required"};
        if (!context->device_state.power.wake_locks.contains(lock))
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Wake lock not active"};
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("setStayOnSetting", "(I)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "WRITE_SETTINGS");
        context->preferences["__android.settings.global"].insert_or_assign("stay_on_while_plugged_in",
                                                                           call.arguments[0].AsInt());
        return dx::VmValue::Void();
    });
    return std::move(builder).Build();
}

Decl Declare_local_VibratorService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalVibratorService;",
                                                    "Landroid/os/IVibratorService$Stub;");
    builder.VirtualMethod("hasVibrator", "()Z", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    builder.VirtualMethod("vibrate", "(ILjava/lang/String;JLandroid/os/IBinder;)V",
                          [context](dx::IntrinsicContext& call) {
                              const auto milliseconds = call.arguments[2].AsLong();
                              if (milliseconds < 0)
                                  throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "milliseconds"};
                              const auto uid = call.arguments[0].AsInt();
                              if (uid != static_cast<std::int32_t>(context->application_uid))
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "foreign vibration owner"};
                              context->last_vibration_millis = milliseconds;
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("vibratePattern", "(ILjava/lang/String;[JILandroid/os/IBinder;)V",
                          [context](dx::IntrinsicContext& call) {
                              RequireServicePermission(context, "VIBRATE");
                              if (static_cast<std::uint32_t>(call.arguments[0].AsInt()) != context->application_uid)
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Vibration UID mismatch"};
                              return dx::VmValue::Void();  // No actuator.
                          });
    builder.VirtualMethod("cancelVibrate", "(Landroid/os/IBinder;)V", [context](dx::IntrinsicContext&) {
        context->last_vibration_millis = 0;
        return dx::VmValue::Void();
    });
    return std::move(builder).Build();
}

Decl Declare_org_apache_harmony_dalvik_ddmc_DdmServer_Natives() {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/apache/harmony/dalvik/ddmc/DdmServer;");
    builder.MergesBootClass();
    // Dalvik has no connected DDMS transport. The Java process name is still retained by DdmHandleAppName.
    builder.StaticMethod(
        "nativeSendChunk", "(I[BII)V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); },
        dx::kAccStatic | dx::kAccPrivate | dx::kAccNative);
    return std::move(builder).Build();
}

Decl Declare_android_os_Process_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/Process;");
    builder.MergesBootClass();
    constexpr auto flags = dx::kAccPublic | dx::kAccStatic | dx::kAccFinal | dx::kAccNative;
    // getpriority/setpriority(PRIO_PROCESS, tid): the nice value is guest state only and
    // never reaches the host scheduler. The kernel clamps out-of-range values; an
    // unknown TID is ESRCH, which android_util_Process reports as this IAE.
    const auto require_threads = [context](dx::IntrinsicContext& call, const char* method) {
        if (context->thread_nice && context->set_thread_nice) return;
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented(method, 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "guest thread table unavailable"};
    };
    const auto no_thread = [] {
        return dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Given thread does not exist"};
    };
    const auto priority = [context, require_threads, no_thread](dx::IntrinsicContext& call) {
        require_threads(call, "android.os.Process.setThreadPriority");
        const auto tid = call.arguments.size() == 2 ? call.arguments[0].AsInt() : 0;
        const auto nice = std::clamp(call.arguments.back().AsInt(), -20, 19);
        if (!context->set_thread_nice(call.vm.CurrentContextToken(), tid, nice)) throw no_thread();
        return dx::VmValue::Void();
    };
    builder.StaticMethod(
        "getThreadPriority", "(I)I",
        [context, require_threads, no_thread](dx::IntrinsicContext& call) {
            require_threads(call, "android.os.Process.getThreadPriority");
            const auto nice = context->thread_nice(call.vm.CurrentContextToken(), call.arguments[0].AsInt());
            if (!nice) throw no_thread();
            return dx::VmValue::Int(*nice);
        },
        flags);
    builder.StaticMethod(
        "setArgV0", "(Ljava/lang/String;)V",
        [context](dx::IntrinsicContext& call) {
            const auto name = call.vm.StringUtf8(dx::IntrinsicCall(call).NonNullRef(0, "name"));
            if (!context->session) {
                if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("android.os.Process.setArgV0", 0);
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "guest process session unavailable"};
            }
            context->session->Process().VirtualProcesses().SetApplicationName(name);
            if (context->thread_id_for_context)
                context->session->Process().ThreadState().SetProcessComm(
                    context->thread_id_for_context(call.vm.CurrentContextToken()), name);
            return dx::VmValue::Void();
        },
        flags);
    builder.StaticMethod("setThreadPriority", "(I)V", priority, flags);
    builder.StaticMethod("setThreadPriority", "(II)V", priority, flags);
    const auto signal = [context](dx::IntrinsicContext& call) -> dx::VmValue {
        if (call.arguments[0].AsInt() != kGuestProcessId || call.arguments[1].AsInt() != 9) {
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("android.os.Process.sendSignal(II)V", 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "foreign process or unsupported signal"};
        }
        context->exit_requested = true;
        call.vm.Exit(0);
    };
    builder.StaticMethod("sendSignal", "(II)V", signal, flags);
    builder.StaticMethod("sendSignalQuiet", "(II)V", signal, flags);
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {

void RegisterAndroidValueStateTables(dexvm::Interpreter& vm, const std::shared_ptr<DexVmAndroidContext>& context) {
    if (context == nullptr) return;
    android_intrinsics::RegisterGraphicsStateTables(vm, context);
    android_intrinsics::RegisterSkiaStateTables(vm, context);
    vm.RegisterIntrinsicStateTable(
        {"android.value",
         [context](const dexvm::VmObjectRef owner, const dexvm::VmRootVisitor& visit) {
             if (const auto pending = context->pending_intents.find(owner.Value());
                 pending != context->pending_intents.end())
                 visit(pending->second.intent);
         },
         [context](const dexvm::VmObjectRef owner) { context->pending_intents.erase(owner.Value()); },
         {},
         [context](const dexvm::VmRootVisitor& visit) {
             for (const auto& [owner, record] : context->pending_intents)
                 visit(dexvm::VmObjectRef(owner));
         }});
    // The original Parcel.init owns the token in Java. Read that field for GC
    // instead of keeping a second owner-to-token table in the host.
    const auto parcel_type = vm.Linker().FindClass("Landroid/os/Parcel;");
    if (parcel_type) {
        vm.Linker().EnsureClassLinked(*parcel_type);
        const auto ptr = vm.Linker().FindFieldRecursive(*parcel_type, "mNativePtr", "I");
        const auto owns = vm.Linker().FindFieldRecursive(*parcel_type, "mOwnsNativeParcelObject", "Z");
        if (!ptr || !owns) throw std::logic_error("ROM Parcel ownership fields are unavailable");
        const auto parcel_token = [&model = vm.Model(), type = *parcel_type, ptr_slot = vm.Linker().Field(*ptr).slot,
                                   owns_slot = vm.Linker().Field(*owns).slot](dexvm::VmObjectRef ref) {
            if (model.ObjectClass(ref) != type || model.Kind(ref) != dexvm::VmObjectKind::vm_instance) return 0U;
            const auto slots = model.InstanceSlots(ref);
            return slots[owns_slot].bits != 0 ? slots[ptr_slot].bits : 0U;
        };
        vm.RegisterIntrinsicStateTable(
            {"android.parcel",
             [context, parcel_token](dexvm::VmObjectRef ref, const dexvm::VmRootVisitor& visit) {
                 if (context->parcel_backings.empty()) return;
                 const auto found = context->parcel_backings.find(parcel_token(ref));
                 if (found != context->parcel_backings.end())
                     for (const auto& record : found->second.binders)
                         if (record.binder.IsValid()) visit(record.binder);
             },
             [context, parcel_token](dexvm::VmObjectRef ref) {
                 if (!context->parcel_backings.empty()) context->parcel_backings.erase(parcel_token(ref));
             },
             {},
             {},
             [parcel = *parcel_type](const dexvm::DexClassId type) { return type == parcel; }});
    }
}

}  // namespace ogplay::runtime

namespace ogplay::runtime::android_intrinsics {
namespace {
// API 19 android_util_FileObserver.cpp. Only the ROM ObserverThread dispatches
// events. Never hold a VFS lock across a callback or the VM lock while parked.
void DispatchFileEvents(dx::IntrinsicContext& call, std::span<const std::byte> records) {
    constexpr std::size_t header = 16;
    while (records.size() >= header) {
        const auto wd = std::bit_cast<std::int32_t>(base::ReadLittleEndian<std::uint32_t>(records, 0));
        const auto mask = std::bit_cast<std::int32_t>(base::ReadLittleEndian<std::uint32_t>(records, 4));
        const auto length = base::ReadLittleEndian<std::uint32_t>(records, 12);
        if (length > records.size() - header) break;
        const auto name = records.subspan(header, length);
        records = records.subspan(header + length);
        try {
            dx::VmObjectRef path{};
            if (!name.empty()) {
                const auto end = std::find(name.begin(), name.end(), std::byte{});
                const std::string_view text(reinterpret_cast<const char*>(name.data()),
                                            static_cast<std::size_t>(end - name.begin()));
                path = call.vm.NewStringUtf8(text);
            }
            static_cast<void>(
                CallAndroidMethod(call.vm, call.receiver, "onEvent", "(IILjava/lang/String;)V",
                                  {dx::VmValue::Int(wd), dx::VmValue::Int(mask), dx::VmValue::Ref(path)}));
        } catch (const dx::VmJavaThrow& error) {
            GuestLog(call, base::LogLevel::error, "FileObserver callback: " + error.descriptor + " " + error.message);
        }
    }
    if (!records.empty()) GuestLog(call, base::LogLevel::error, "FileObserver: short inotify record");
}

void ObserveFiles(dx::IntrinsicContext& call, const Context& context, std::int32_t fd) {
    if (fd < 0 || !context->vfs) return;
    auto& vfs = *context->vfs;
    auto& vm = call.vm;
    auto& execution = vm.ExecutionLock();
    const auto token = vm.CurrentContextToken();
    const auto signal_thread = vm.NativeSignalThread(token);
    const auto stopping = [&] {
        if (vm.Threads().ShuttingDown() || context->process_stopping) return true;
        std::scoped_lock lock(context->scheduler_mutex);
        return context->scheduler_shutdown;
    };
    std::array<std::byte, 512> buffer;
    while (!stopping()) {
        std::size_t count{};
        const auto depth = execution.ReleaseForBlocking();
        try {
            VfsThreadBinding binding(vfs, vfs.CurrentDescriptorTable(),
                                     [&] { return stopping() || vm.NativeSignalDeliverable(signal_thread); });
            count = vfs.Read(fd, buffer);
        } catch (const VfsError& error) {
            execution.ReacquireAfterBlocking(depth);
            if (error.ErrorNumber() != 4) {
                GuestLog(call, base::LogLevel::error, std::string("FileObserver read: ") + error.what());
                return;
            }
            if (!stopping()) vm.DeliverNativeSignals(token);
            continue;
        } catch (...) {
            execution.ReacquireAfterBlocking(depth);
            throw;
        }
        execution.ReacquireAfterBlocking(depth);
        if (stopping()) break;
        if (count == 0) return;
        DispatchFileEvents(call, std::span(buffer).first(count));
    }
    // The ROM owns a single process-lifetime descriptor, with no Java close method.
    vfs.Close(fd);
}
}  // namespace

Decl Declare_android_os_FileObserver_ObserverThread_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/FileObserver$ObserverThread;");
    builder.MergesBootClass();
    constexpr auto flags = dx::kAccPrivate | dx::kAccNative;
    builder.DirectMethod(
        "init", "()I",
        [context](dx::IntrinsicContext&) {
            try {
                return dx::VmValue::Int(context->vfs ? context->vfs->OpenInotify(false, false) : -1);
            } catch (const VfsError&) {
                return dx::VmValue::Int(-1);
            }
        },
        flags);
    builder.DirectMethod(
        "startWatching", "(ILjava/lang/String;I)I",
        [context](dx::IntrinsicContext& call) {
            const auto fd = call.arguments[0].AsInt();
            if (fd < 0 || !context->vfs) return dx::VmValue::Int(-1);
            const auto path = call.vm.StringUtf8(call.arguments[1].ref);
            try {
                return dx::VmValue::Int(
                    context->vfs->AddInotifyWatch(fd, path, static_cast<std::uint32_t>(call.arguments[2].AsInt())));
            } catch (const VfsError&) {
                return dx::VmValue::Int(-1);
            }
        },
        flags);
    builder.DirectMethod(
        "stopWatching", "(II)V",
        [context](dx::IntrinsicContext& call) {
            try {
                if (context->vfs)
                    context->vfs->RemoveInotifyWatch(call.arguments[0].AsInt(), call.arguments[1].AsInt());
            } catch (const VfsError&) {
                // An already removed watch is harmless. The ROM ignores the result.
            }
            return dx::VmValue::Void();
        },
        flags);
    builder.DirectMethod(
        "observe", "(I)V",
        [context](dx::IntrinsicContext& call) {
            ObserveFiles(call, context, call.arguments[0].AsInt());
            return dx::VmValue::Void();
        },
        flags);
    return std::move(builder).Build();
}

Decl Declare_android_os_MessageQueue_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/MessageQueue;");
    builder.MergesBootClass();
    constexpr auto flags = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;
    builder.StaticMethod(
        "nativeInit", "()I",
        [context](dx::IntrinsicContext& call) {
            const auto token = context->next_message_queue_token++;
            if (token == 0 || token > 0x7fffffffU)
                throw dx::VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "MessageQueue tokens exhausted"};
            if (context->prepare_native_looper) context->prepare_native_looper(call.vm.CurrentContextToken());
            std::scoped_lock lock(context->scheduler_mutex);
            context->message_queues.emplace(token,
                                            std::make_shared<DexVmAndroidContext::MessageQueueState>(
                                                DexVmAndroidContext::MessageQueueState{call.vm.CurrentContextToken()}));
            return dx::VmValue::Int(static_cast<std::int32_t>(token));
        },
        flags);
    const auto require = [context](std::int32_t token) -> std::shared_ptr<DexVmAndroidContext::MessageQueueState> {
        const auto found = context->message_queues.find(static_cast<std::uint32_t>(token));
        if (found == context->message_queues.end())
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "stale MessageQueue token"};
        return found->second;
    };
    builder.StaticMethod(
        "nativeDestroy", "(I)V",
        [context, require](dx::IntrinsicContext& call) {
            {
                std::scoped_lock lock(context->scheduler_mutex);
                const auto queue = require(call.arguments[0].AsInt());
                queue->destroyed = true;
                queue->wake = true;
                context->message_queues.erase(static_cast<std::uint32_t>(call.arguments[0].AsInt()));
            }
            NotifyAndroidScheduler(*context);
            return dx::VmValue::Void();
        },
        flags);
    builder.StaticMethod(
        "nativeWake", "(I)V",
        [context, require](dx::IntrinsicContext& call) {
            std::uint64_t thread{};
            {
                std::scoped_lock lock(context->scheduler_mutex);
                const auto queue = require(call.arguments[0].AsInt());
                queue->wake = true;
                thread = queue->context_token;
            }
            if (context->wake_native_looper) context->wake_native_looper(thread);
            context->scheduler_changed.notify_all();
            return dx::VmValue::Void();
        },
        flags);
    builder.StaticMethod(
        "nativeIsIdling", "(I)Z",
        [context, require](dx::IntrinsicContext& call) {
            std::scoped_lock lock(context->scheduler_mutex);
            return dx::VmValue::Int(require(call.arguments[0].AsInt())->idling ? 1 : 0);
        },
        flags);
    builder.StaticMethod(
        "nativePollOnce", "(II)V",
        [context, require](dx::IntrinsicContext& call) {
            call.vm.RestartExecutionBudget();
            const auto looper = RegisterCurrentRomLooper(call.vm, context);
            PumpJavaSensorEvents(call.vm, context);
            PumpNativeLooperEvents(call.vm, *context, looper);
            PumpRomInputEvents(call.vm, context);
            if (call.vm.CurrentContextToken() == 1U) {
                PumpAndroidHostRequests(call.vm, context);
                PumpRomToastQueue(call.vm, context);
                PumpDueAlarms(call.vm, context);
                PumpSerialBroadcastTimeout(call.vm, context);
            }
            const auto timeout = call.arguments[1].AsInt();
            if (timeout != 0 && call.vm.CurrentContextToken() == 1U && context->on_first_main_idle) {
                auto publish = std::exchange(context->on_first_main_idle, {});
                publish(call.vm);
            }
            const auto now = context->UptimeMillis();
            const auto duration = std::max(timeout, 0);
            const auto deadline = now > std::numeric_limits<std::int64_t>::max() - duration
                                      ? std::numeric_limits<std::int64_t>::max()
                                      : now + duration;
            const auto token = call.arguments[0].AsInt();
            std::shared_ptr<DexVmAndroidContext::MessageQueueState> queue;
            {
                std::scoped_lock lock(context->scheduler_mutex);
                queue = require(token);
                if (queue->context_token != call.vm.CurrentContextToken())
                    throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "MessageQueue polled on another thread"};
            }
            if (context->native_activity &&
                context->native_activity->PumpCommands(call.vm, static_cast<std::uint32_t>(token)))
                return dx::VmValue::Void();
            auto& execution = call.vm.ExecutionLock();
            const auto signal_thread = call.vm.NativeSignalThread(call.vm.CurrentContextToken());
            // Main-queue idleness must not bypass pacing. Other Looper threads
            // can own an EGL producer, and a real poll wait settles that frame.
            const bool observe_blocking = call.vm.CurrentContextToken() != 1U && timeout != 0;
            const auto depth = execution.ReleaseForBlocking(observe_blocking);
            using std::chrono::nanoseconds;
            // Called with scheduler_mutex held on both poll paths. A producer
            // wake can change the earliest deadline without making it due yet.
            const auto poll_delay = [&] {
                queue->waiting_at_clock_cap = false;
                if (queue->wake || queue->destroyed || context->scheduler_shutdown ||
                    call.vm.ExecutionDeadlineExpired(queue->context_token) ||
                    call.vm.NativeSignalDeliverable(signal_thread) ||
                    (queue->context_token == 1U &&
                     (context->UptimeMillis() >= context->toast_deadline_millis.load() || context->AlarmDue() ||
                      context->UptimeMillis() >= context->serial_broadcast_deadline_millis.load())))
                    return nanoseconds::zero();
                auto next = queue->poll_deadline_millis;
                for (const auto& work : context->scheduled_work)
                    if (work.looper == looper) next = std::min(next, work.deadline_millis);
                if (next == std::numeric_limits<std::int64_t>::max()) return nanoseconds::max();
                const auto reading = context->uptime_nanos.Read();
                if (next <= reading.nanos / 1'000'000) return nanoseconds::zero();
                const auto left = next - reading.nanos / 1'000'000;
                queue->waiting_at_clock_cap = reading.capped;
                if (!reading.following || reading.capped) return nanoseconds::max();
                return nanoseconds(std::min<std::int64_t>(left, INT32_MAX) * 1'000'000 - reading.nanos % 1'000'000);
            };
            {
                std::scoped_lock lock(context->scheduler_mutex);
                queue->idling = timeout != 0;
                queue->poll_looper = looper;
                queue->poll_deadline_millis = timeout < 0 ? std::numeric_limits<std::int64_t>::max() : deadline;
            }
            context->scheduler_changed.notify_all();
            if (context->poll_native_looper) {
                context->poll_native_looper(call.vm.CurrentContextToken(), [&] {
                    std::scoped_lock lock(context->scheduler_mutex);
                    return poll_delay();
                });
            } else {
                std::unique_lock lock(context->scheduler_mutex);
                for (;;) {
                    auto delay = poll_delay();
                    if (delay == nanoseconds::zero()) break;
                    if (const auto end = call.vm.ExecutionDeadlineNs(queue->context_token)) {
                        const auto ticks = hal::Clock::SteadyTimestampNs();
                        if (ticks >= end) break;
                        delay = std::min(delay, nanoseconds(end - ticks));
                    }
                    base::OffCpuWait([&] {
                        if (delay == nanoseconds::max())
                            context->scheduler_changed.wait(lock);
                        else
                            context->scheduler_changed.wait_for(lock, delay);
                    });
                }
            }
            bool stopped{};
            {
                std::unique_lock lock(context->scheduler_mutex);
                queue->idling = false;
                queue->waiting_at_clock_cap = false;
                queue->wake = false;
                // A host stop claimed this idle main queue. Keep it parked until
                // the teardown path closes the scheduler.
                if (queue->context_token == 1U && context->process_stopping)
                    base::OffCpuWait([&] {
                        return context->scheduler_changed.wait(lock, [&] { return context->scheduler_shutdown; });
                    });
                stopped = context->scheduler_shutdown;
            }
            execution.ReacquireAfterBlocking(depth, observe_blocking);
            if (stopped) throw dx::DexVmError(dx::DexVmErrorReason::thread_stopped, "MessageQueue shutdown");
            call.vm.CheckExecutionDeadline();
            // Like an epoll_wait interrupted on device: run the handlers, then
            // return to MessageQueue.next, which polls again.
            if (call.vm.NativeSignalDeliverable(signal_thread))
                call.vm.DeliverNativeSignals(call.vm.CurrentContextToken());
            if (context->native_activity)
                context->native_activity->PumpCommands(call.vm, static_cast<std::uint32_t>(token));
            PumpJavaSensorEvents(call.vm, context);
            PumpNativeLooperEvents(call.vm, *context, looper);
            PumpRomInputEvents(call.vm, context);
            if (call.vm.CurrentContextToken() == 1U) {
                PumpAndroidHostRequests(call.vm, context);
                PumpRomToastQueue(call.vm, context);
                PumpDueAlarms(call.vm, context);
                PumpSerialBroadcastTimeout(call.vm, context);
            }
            return dx::VmValue::Void();
        },
        flags);
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {
Decl Declare_android_os_Trace_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/os/Trace;");
    builder.MergesBootClass();
    constexpr auto flags = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;
    builder.StaticMethod(
        "nativeGetEnabledTags", "()J",
        [context](dx::IntrinsicContext&) { return dx::VmValue::Long(context->trace_enabled ? 8 : 0); }, flags);
    builder.StaticMethod(
        "nativeSetAppTracingAllowed", "(Z)V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); }, flags);
    builder.StaticMethod(
        "nativeSetTracingEnabled", "(Z)V",
        [context](dx::IntrinsicContext& call) {
            context->trace_enabled = call.arguments[0].AsInt() != 0;
            return dx::VmValue::Void();
        },
        flags);
    const auto trace = [](const char* operation) {
        return [operation](dx::IntrinsicContext& call) {
            if (call.arguments[0].AsLong() != 8) {
                if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.trace.tag", 0);
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "unsupported native trace tag"};
            }
            std::string line = std::string("android.view.trace.") + operation;
            if (call.arguments.size() > 1) line += " " + call.vm.StringUtf8(call.arguments[1].ref);
            if (call.arguments.size() > 2) line += " value=" + std::to_string(call.arguments[2].AsInt());
            GuestLog(call, base::LogLevel::debug, line);
            return dx::VmValue::Void();
        };
    };
    builder.StaticMethod("nativeTraceBegin", "(JLjava/lang/String;)V", trace("begin"), flags);
    builder.StaticMethod("nativeTraceEnd", "(J)V", trace("end"), flags);
    builder.StaticMethod("nativeAsyncTraceBegin", "(JLjava/lang/String;I)V", trace("async.begin"), flags);
    builder.StaticMethod("nativeAsyncTraceEnd", "(JLjava/lang/String;I)V", trace("async.end"), flags);
    builder.StaticMethod("nativeTraceCounter", "(JLjava/lang/String;I)V", trace("counter"), flags);
    return std::move(builder).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
