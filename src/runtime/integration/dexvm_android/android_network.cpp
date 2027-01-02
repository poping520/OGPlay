// DVM-80: API-family translation unit. Physical consolidation only.

// ---- migrated from android_net_ConnectivityManager.cpp ----
#include "catalog.h"

#include <charconv>

#include "ogplay/runtime/integration/apk_assets.h"
#include "ogplay/runtime/net/guest_network.h"

namespace ogplay::runtime::android_intrinsics {
namespace {
std::map<int, std::string> ReadFrameworkNetworkTypes(const DexVmAndroidContext& context) {
    const resources::AssetManager framework(FrameworkResourceApk(context));
    const auto& table = framework.resources();
    const auto id = table.identifierForName("networkAttributes", "array", "android");
    std::map<int, std::string> types;
    for (const auto& row : resources::getArrayStringResource(table, id)) {
        if (!row) continue;
        // NetworkConfig: name, network type, radio type, priority, restore time, dependency.
        const std::string entry(row->begin(), row->end());
        const auto first = entry.find(',');
        if (first == std::string::npos) continue;
        const auto second = entry.find(',', first + 1);
        if (second == std::string::npos) continue;
        int type{};
        const auto [end, error] = std::from_chars(entry.data() + first + 1, entry.data() + second, type);
        if (error != std::errc{} || end != entry.data() + second) continue;
        const auto name = entry.substr(0, first);
        if (type == 1 && name == "wifi")
            types.emplace(type, "WIFI");
        else if ((name == "mobile" || name.starts_with("mobile_")) && entry.substr(second + 1, 2) == "0,")
            types.emplace(type, name);
    }
    if (!types.contains(0) || !types.contains(1))
        throw resources::ResourceError("framework networkAttributes lacks mobile or Wi-Fi");
    return types;
}

std::map<int, std::string> SupportedNetworkTypes(const Context& context, AndroidOfflineConnectivity& facts) {
    if (facts.network_types.empty()) facts.network_types = ReadFrameworkNetworkTypes(*context);
    auto types = facts.network_types;
    if (!facts.wifi_type_supported) types.erase(1);
    return types;
}

AndroidOfflineConnectivity& RequireOfflineConnectivity(dx::IntrinsicContext& call, const Context& context,
                                                       bool network_permission) {
    if (network_permission) RequireServicePermission(context, "ACCESS_NETWORK_STATE");
    if (!context->offline_connectivity) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.connectivity_offline", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "connectivity facts are absent"};
    }
    return *context->offline_connectivity;
}

constexpr std::string_view kWifiSsid = "OGPlay";

dx::VmValue CallAndroidStatic(dx::Interpreter& vm, const char* type, const char* name, const char* signature,
                              std::vector<dx::VmValue> arguments) {
    const auto id = vm.Linker().ResolveDescriptor(type);
    const auto initialized = vm.EnsureClassInitialized(id);
    if (initialized.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(initialized.exception_class).descriptor, initialized.exception_message,
                              initialized.exception};
    const auto method = vm.Linker().FindDirectMethod(id, name, signature);
    if (!method) throw dx::DexVmError(dx::DexVmErrorReason::unresolved_reference, name);
    const auto outcome = vm.Call(*method, arguments);
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    return outcome.value;
}

dx::VmObjectRef NewInet4Address(dx::Interpreter& vm, const std::array<std::uint8_t, 4>& address) {
    const auto bytes = vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte, 4);
    const auto root = vm.ProtectReferences(std::array{bytes});
    vm.Model().WriteByteRegion(bytes, 0, std::as_bytes(std::span{address}));
    return CallAndroidStatic(vm, "Ljava/net/InetAddress;", "getByAddress", "([B)Ljava/net/InetAddress;",
                             {dx::VmValue::Ref(bytes)})
        .ref;
}

// The DHCP lease of the connected Wi-Fi network, the same facts getDhcpInfo
// and net.dns1 report; empty properties for a network that is not connected.
dx::VmObjectRef NewLinkProperties(dx::Interpreter& vm, const Context& context, const bool connected) {
    const auto properties = NewPlatformObject(vm, "Landroid/net/LinkProperties;", "()V", {});
    if (!connected) return properties;
    const auto root = vm.ProtectReferences(std::array{properties});
    const auto call = [&](const char* name, const char* signature, const dx::VmObjectRef argument) {
        const auto argument_root = vm.ProtectReferences(std::array{argument});
        static_cast<void>(CallAndroidMethod(vm, properties, name, signature, {dx::VmValue::Ref(argument)}));
    };
    const auto& lease = context->network->Config();
    call("setInterfaceName", "(Ljava/lang/String;)V", vm.NewStringUtf8("wlan0"));
    const auto device = NewInet4Address(vm, lease.device_ipv4);
    const auto device_root = vm.ProtectReferences(std::array{device});
    call("addLinkAddress", "(Landroid/net/LinkAddress;)Z",
         NewPlatformObject(vm, "Landroid/net/LinkAddress;", "(Ljava/net/InetAddress;I)V",
                           {dx::VmValue::Ref(device), dx::VmValue::Int(24)}));
    const auto gateway = NewInet4Address(vm, lease.gateway_ipv4);
    const auto gateway_root = vm.ProtectReferences(std::array{gateway});
    call("addRoute", "(Landroid/net/RouteInfo;)V",
         NewPlatformObject(vm, "Landroid/net/RouteInfo;", "(Ljava/net/InetAddress;)V", {dx::VmValue::Ref(gateway)}));
    call("addDns", "(Ljava/net/InetAddress;)V", gateway);
    return properties;
}

// The SDK compile stubs hide these constructors/setters. The native fact
// factory invokes the original BootDex methods; it does not reimplement them.
dx::VmObjectRef NewOfflineNetworkInfo(dx::IntrinsicContext& call, int network_type, std::string_view name,
                                      const bool connected = false) {
    auto& vm = call.vm;
    auto& linker = vm.Linker();
    const auto propagate = [&](const dx::VmCallOutcome& outcome) {
        if (outcome.exception.IsValid())
            throw dx::VmJavaThrow{linker.Class(outcome.exception_class).descriptor, outcome.exception_message,
                                  outcome.exception};
    };
    const auto type = linker.ResolveDescriptor("Landroid/net/NetworkInfo;");
    propagate(vm.EnsureClassInitialized(type));
    const auto info = vm.NewIntrinsicInstance("Landroid/net/NetworkInfo;");
    const auto root = vm.ProtectReferences(std::array{info});
    const auto type_name = vm.NewStringUtf8(name);
    const auto type_name_root = vm.ProtectReferences(std::array{type_name});
    const auto subtype_name = vm.NewStringUtf8(network_type == 1 ? "" : "UNKNOWN");
    const auto strings_root = vm.ProtectReferences(std::array{subtype_name});
    const auto constructor = linker.FindDirectMethod(type, "<init>", "(IILjava/lang/String;Ljava/lang/String;)V");
    if (!constructor)
        throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant, "NetworkInfo constructor is unavailable");
    propagate(
        vm.Call(*constructor, std::array{dx::VmValue::Ref(info), dx::VmValue::Int(network_type), dx::VmValue::Int(0),
                                         dx::VmValue::Ref(type_name), dx::VmValue::Ref(subtype_name)}));
    const auto detailed_type = linker.ResolveDescriptor("Landroid/net/NetworkInfo$DetailedState;");
    propagate(vm.EnsureClassInitialized(detailed_type));
    const auto field = linker.FindFieldRecursive(detailed_type, connected ? "CONNECTED" : "DISCONNECTED",
                                                 "Landroid/net/NetworkInfo$DetailedState;");
    if (!field) throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant, "NetworkInfo state is unavailable");
    const auto state = dx::VmObjectRef{linker.Class(detailed_type).static_storage[linker.Field(*field).slot]};
    // WifiStateMachine reports the quoted SSID as the connected network's extra info.
    const auto extra = connected ? vm.NewStringUtf8("\"" + std::string(kWifiSsid) + "\"") : dx::VmObjectRef{};
    const auto extra_root = vm.ProtectReferences(std::array{extra});
    static_cast<void>(CallAndroidMethod(
        vm, info, "setDetailedState", "(Landroid/net/NetworkInfo$DetailedState;Ljava/lang/String;Ljava/lang/String;)V",
        {dx::VmValue::Ref(state), dx::VmValue::Ref(dx::VmObjectRef{}), dx::VmValue::Ref(extra)}));
    static_cast<void>(CallAndroidMethod(vm, info, "setIsAvailable", "(Z)V", {dx::VmValue::Int(connected ? 1 : 0)}));
    return info;
}
}  // namespace

// Online mode: the device is on a connected Wi-Fi network while the user keeps Wi-Fi enabled.
bool IsSimulatedWifiConnected(const Context& context) {
    return context->offline_connectivity && context->offline_connectivity->wifi_type_supported &&
           context->network != nullptr && context->network->Mode() == net::NetworkMode::online &&
           context->device_state.network.wifi_enabled;
}

void EnsureLocalConnectivityBroadcast(dx::IntrinsicContext& call, const Context& context) {
    constexpr auto action = "android.net.conn.CONNECTIVITY_CHANGE";
    if (!context->offline_connectivity || !context->offline_connectivity->wifi_type_supported ||
        context->local_sticky_broadcasts.contains(action))
        return;
    const bool connected = IsSimulatedWifiConnected(context);
    auto& vm = call.vm;
    const auto intent = NewPlatformObject(vm, "Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                          {dx::VmValue::Ref(vm.NewStringUtf8(action))});
    const auto intent_root = vm.ProtectReferences(std::array{intent});
    const auto network = NewOfflineNetworkInfo(call, 1, "WIFI", connected);
    const auto network_root = vm.ProtectReferences(std::array{network});
    static_cast<void>(CallAndroidMethod(vm, intent, "putExtra",
                                        "(Ljava/lang/String;Landroid/os/Parcelable;)Landroid/content/Intent;",
                                        {MakeString(call, "networkInfo"), dx::VmValue::Ref(network)}));
    static_cast<void>(CallAndroidMethod(vm, intent, "putExtra", "(Ljava/lang/String;I)Landroid/content/Intent;",
                                        {MakeString(call, "networkType"), dx::VmValue::Int(1)}));
    if (!connected)
        static_cast<void>(CallAndroidMethod(vm, intent, "putExtra", "(Ljava/lang/String;Z)Landroid/content/Intent;",
                                            {MakeString(call, "noConnectivity"), dx::VmValue::Int(1)}));
    context->local_sticky_broadcasts.try_emplace(action, intent);
}

Decl Declare_local_ConnectivityService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalConnectivityService;",
                                                    "Landroid/net/IConnectivityManager$Stub;");
    builder.VirtualMethod("getProxy", "()Landroid/net/ProxyProperties;", [context](dx::IntrinsicContext& call) {
        static_cast<void>(RequireOfflineConnectivity(call, context, false));
        return dx::VmValue::Ref(dx::VmObjectRef{});
    });
    builder.VirtualMethod("getActiveNetworkInfo", "()Landroid/net/NetworkInfo;", [context](dx::IntrinsicContext& call) {
        static_cast<void>(RequireOfflineConnectivity(call, context, true));
        if (!IsSimulatedWifiConnected(context)) return dx::VmValue::Ref(dx::VmObjectRef{});
        return dx::VmValue::Ref(NewOfflineNetworkInfo(call, 1, "WIFI", true));
    });
    const auto networks = [context](dx::IntrinsicContext& call) {
        return SupportedNetworkTypes(context, RequireOfflineConnectivity(call, context, true));
    };
    builder.VirtualMethod(
        "getNetworkInfo", "(I)Landroid/net/NetworkInfo;", [networks, context](dx::IntrinsicContext& call) {
            const auto types = networks(call);
            const auto type = types.find(call.arguments[0].AsInt());
            return dx::VmValue::Ref(type == types.end()
                                        ? dx::VmObjectRef{}
                                        : NewOfflineNetworkInfo(call, type->first, type->second,
                                                                type->first == 1 && IsSimulatedWifiConnected(context)));
        });
    builder.VirtualMethod(
        "getAllNetworkInfo", "()[Landroid/net/NetworkInfo;", [networks, context](dx::IntrinsicContext& call) {
            const auto types = networks(call);
            auto& vm = call.vm;
            const auto array = NewServiceArray(vm, "[Landroid/net/NetworkInfo;", static_cast<JniSize>(types.size()));
            const auto root = vm.ProtectReferences(std::array{array});
            JniSize index = 0;
            for (const auto& [type, name] : types)
                vm.Model().SetObjectElement(
                    array, index++,
                    NewOfflineNetworkInfo(call, type, name, type == 1 && IsSimulatedWifiConnected(context)));
            return dx::VmValue::Ref(array);
        });
    builder.VirtualMethod("getProvisioningOrActiveNetworkInfo", "()Landroid/net/NetworkInfo;",
                          [context](dx::IntrinsicContext& call) {
                              static_cast<void>(RequireOfflineConnectivity(call, context, true));
                              if (!IsSimulatedWifiConnected(context)) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return dx::VmValue::Ref(NewOfflineNetworkInfo(call, 1, "WIFI", true));
                          });
    builder.VirtualMethod(
        "getActiveLinkProperties", "()Landroid/net/LinkProperties;", [context](dx::IntrinsicContext& call) {
            static_cast<void>(RequireOfflineConnectivity(call, context, true));
            if (!IsSimulatedWifiConnected(context)) return dx::VmValue::Ref(dx::VmObjectRef{});
            return dx::VmValue::Ref(NewLinkProperties(call.vm, context, true));
        });
    builder.VirtualMethod("isNetworkSupported", "(I)Z", [networks](dx::IntrinsicContext& call) {
        return dx::VmValue::Int(networks(call).contains(call.arguments[0].AsInt()));
    });
    builder.VirtualMethod("getLinkProperties", "(I)Landroid/net/LinkProperties;",
                          [networks, context](dx::IntrinsicContext& call) {
                              const auto type = call.arguments[0].AsInt();
                              if (!networks(call).contains(type)) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return dx::VmValue::Ref(
                                  NewLinkProperties(call.vm, context, type == 1 && IsSimulatedWifiConnected(context)));
                          });
    builder.VirtualMethod(
        "getAllNetworkState", "()[Landroid/net/NetworkState;", [networks, context](dx::IntrinsicContext& call) {
            const auto types = networks(call);
            auto& vm = call.vm;
            const auto array = NewServiceArray(vm, "[Landroid/net/NetworkState;", static_cast<JniSize>(types.size()));
            const auto array_root = vm.ProtectReferences(std::array{array});
            JniSize index = 0;
            for (const auto& [type, name] : types) {
                const bool connected = type == 1 && IsSimulatedWifiConnected(context);
                const auto info = NewOfflineNetworkInfo(call, type, name, connected);
                const auto info_root = vm.ProtectReferences(std::array{info});
                const auto properties = NewLinkProperties(vm, context, connected);
                const auto properties_root = vm.ProtectReferences(std::array{properties});
                const auto capabilities = NewPlatformObject(vm, "Landroid/net/LinkCapabilities;", "()V", {});
                const auto state = NewPlatformObject(
                    vm, "Landroid/net/NetworkState;",
                    "(Landroid/net/NetworkInfo;Landroid/net/LinkProperties;Landroid/net/LinkCapabilities;)V",
                    {dx::VmValue::Ref(info), dx::VmValue::Ref(properties), dx::VmValue::Ref(capabilities)});
                vm.Model().SetObjectElement(array, index++, state);
            }
            return dx::VmValue::Ref(array);
        });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"captivePortalCheckComplete", "(Landroid/net/NetworkInfo;)V"},
             std::pair{"captivePortalCheckCompleted", "(Landroid/net/NetworkInfo;Z)V"},
             std::pair{"checkMobileProvisioning", "(I)I"},
             std::pair{"findConnectionTypeForIface", "(Ljava/lang/String;)I"},
             std::pair{"getActiveNetworkInfoForUid", "(I)Landroid/net/NetworkInfo;"},
             std::pair{"getMobileProvisioningUrl", "()Ljava/lang/String;"},
             std::pair{"getMobileRedirectedProvisioningUrl", "()Ljava/lang/String;"},
             std::pair{"requestNetworkTransitionWakelock", "(Ljava/lang/String;)V"},
             std::pair{"setAirplaneMode", "(Z)V"},
             std::pair{"setDataDependency", "(IZ)V"},
             std::pair{"setGlobalProxy", "(Landroid/net/ProxyProperties;)V"},
             std::pair{"setProvisioningNotificationVisible", "(ZILjava/lang/String;Ljava/lang/String;)V"},
             std::pair{"supplyMessenger", "(ILandroid/os/Messenger;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CONNECTIVITY_INTERNAL");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setPolicyDataEnable", "(IZ)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MANAGE_NETWORK_POLICY");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"reportInetCondition", "(II)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "STATUS_BAR");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"markSocketAsUser", "(Landroid/os/ParcelFileDescriptor;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CONNECTIVITY_INTERNAL");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getActiveLinkQualityInfo", "()Landroid/net/LinkQualityInfo;"},
             std::pair{"getActiveNetworkQuotaInfo", "()Landroid/net/NetworkQuotaInfo;"},
             std::pair{"getLinkQualityInfo", "(I)Landroid/net/LinkQualityInfo;"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_NETWORK_STATE");
            return dx::VmValue::Ref(dx::VmObjectRef{});
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getGlobalProxy", "()Landroid/net/ProxyProperties;"},
             std::pair{"getLegacyVpnInfo", "()Lcom/android/internal/net/LegacyVpnInfo;"},
             std::pair{"getVpnConfig", "()Lcom/android/internal/net/VpnConfig;"},
             std::pair{"establishVpn", "(Lcom/android/internal/net/VpnConfig;)Landroid/os/ParcelFileDescriptor;"},
         }) {
        builder.VirtualMethod(name, descriptor,
                              [](dx::IntrinsicContext&) { return dx::VmValue::Ref(dx::VmObjectRef{}); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"protectVpn", "(Landroid/os/ParcelFileDescriptor;)Z"},
             std::pair{"updateLockdownVpn", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isActiveNetworkMetered", "()Z"},
         }) {
        // Wi-Fi is unmetered; with no active network API 19 reports metered.
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_NETWORK_STATE");
            return dx::VmValue::Int(IsSimulatedWifiConnected(context) ? 0 : 1);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isTetheringSupported", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_NETWORK_STATE");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getLastTetherError", "(Ljava/lang/String;)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_NETWORK_STATE");
            return dx::VmValue::Int(3);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"tether", "(Ljava/lang/String;)I"},
             std::pair{"untether", "(Ljava/lang/String;)I"},
             std::pair{"setUsbTethering", "(Z)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_NETWORK_STATE");
            return dx::VmValue::Int(3);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"requestRouteToHost", "(IILjava/lang/String;)Z"},
             std::pair{"requestRouteToHostAddress", "(I[BLjava/lang/String;)Z"},
             std::pair{"setRadio", "(IZ)Z"},
             std::pair{"setRadios", "(Z)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_NETWORK_STATE");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"startUsingNetworkFeature", "(ILjava/lang/String;Landroid/os/IBinder;)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_NETWORK_STATE");
            return dx::VmValue::Int(3);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"stopUsingNetworkFeature", "(ILjava/lang/String;)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_NETWORK_STATE");
            return dx::VmValue::Int(-1);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getAllLinkQualityInfo", "()[Landroid/net/LinkQualityInfo;"},
             std::pair{"getTetherableBluetoothRegexs", "()[Ljava/lang/String;"},
             std::pair{"getTetherableIfaces", "()[Ljava/lang/String;"},
             std::pair{"getTetherableUsbRegexs", "()[Ljava/lang/String;"},
             std::pair{"getTetherableWifiRegexs", "()[Ljava/lang/String;"},
             std::pair{"getTetheredIfaces", "()[Ljava/lang/String;"},
             std::pair{"getTetheringErroredIfaces", "()[Ljava/lang/String;"},
         }) {
        const auto element = std::string_view(descriptor).substr(std::string_view(descriptor).find(')') + 1);
        builder.VirtualMethod(name, descriptor, [context, element](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "ACCESS_NETWORK_STATE");
            return dx::VmValue::Ref(NewServiceArray(call.vm, element.data()));
        });
    }

    builder.VirtualMethod("startLegacyVpn", "(Lcom/android/internal/net/VpnProfile;)V",
                          [context](dx::IntrinsicContext& call) -> dx::VmValue {
                              static_cast<void>(RequireOfflineConnectivity(call, context, true));
                              throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;",
                                                    "Missing active network connection"};
                          });
    builder.VirtualMethod("prepareVpn", "(Ljava/lang/String;Ljava/lang/String;)Z", [](dx::IntrinsicContext& call) {
        if (call.arguments[1].ref.IsValid())
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "CONTROL_VPN is required"};
        return dx::VmValue::Int(0);  // No package has been approved.
    });
    builder.VirtualMethod("getNetworkPreference", "()I", [context](dx::IntrinsicContext& call) {
        static_cast<void>(RequireOfflineConnectivity(call, context, true));
        return dx::VmValue::Int(context->device_state.network.preference);
    });
    builder.VirtualMethod("setNetworkPreference", "(I)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "CHANGE_NETWORK_STATE");
        const auto& facts = RequireOfflineConnectivity(call, context, false);
        if (facts.wifi_type_supported && call.arguments[0].AsInt() == 1) context->device_state.network.preference = 1;
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("getMobileDataEnabled", "()Z", [context](dx::IntrinsicContext& call) {
        static_cast<void>(RequireOfflineConnectivity(call, context, true));
        return dx::VmValue::Int(context->device_state.network.mobile_data_enabled);
    });
    builder.VirtualMethod("setMobileDataEnabled", "(Z)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "CHANGE_NETWORK_STATE");
        context->device_state.network.mobile_data_enabled = call.arguments[0].AsInt() != 0;
        return dx::VmValue::Void();
    });
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {

Decl Declare_local_WifiService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalWifiService;",
                                                    "Landroid/net/wifi/IWifiManager$Stub;");
    builder.VirtualMethod("getWifiServiceMessenger", "()Landroid/os/Messenger;",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Ref(dx::VmObjectRef{}); });
    builder.VirtualMethod("getWifiEnabledState", "()I", [context](dx::IntrinsicContext& call) {
        static_cast<void>(RequireOfflineConnectivity(call, context, false));
        RequireServicePermission(context, "ACCESS_WIFI_STATE");
        return dx::VmValue::Int(context->device_state.network.wifi_enabled ? 3 : 1);
    });
    builder.VirtualMethod("setWifiEnabled", "(Z)Z", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "CHANGE_WIFI_STATE");
        const auto& facts = RequireOfflineConnectivity(call, context, false);
        if (!facts.wifi_type_supported) return dx::VmValue::Int(0);
        context->device_state.network.wifi_enabled = call.arguments[0].AsInt() != 0;
        return dx::VmValue::Int(1);
    });
    builder.VirtualMethod("getConnectionInfo", "()Landroid/net/wifi/WifiInfo;", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "ACCESS_WIFI_STATE");
        static_cast<void>(RequireOfflineConnectivity(call, context, false));
        auto& vm = call.vm;
        const auto info = NewPlatformObject(vm, "Landroid/net/wifi/WifiInfo;", "()V", {});
        if (!IsSimulatedWifiConnected(context)) return dx::VmValue::Ref(info);
        const auto root = vm.ProtectReferences(std::array{info});
        // The emulated access point: a completed association with the device address.
        const auto ssid = CallAndroidStatic(vm, "Landroid/net/wifi/WifiSsid;", "createFromAsciiEncoded",
                                            "(Ljava/lang/String;)Landroid/net/wifi/WifiSsid;",
                                            {MakeString(call, std::string(kWifiSsid))})
                              .ref;
        const auto ssid_root = vm.ProtectReferences(std::array{ssid});
        static_cast<void>(
            CallAndroidMethod(vm, info, "setSSID", "(Landroid/net/wifi/WifiSsid;)V", {dx::VmValue::Ref(ssid)}));
        static_cast<void>(
            CallAndroidMethod(vm, info, "setBSSID", "(Ljava/lang/String;)V", {MakeString(call, "02:00:00:00:00:01")}));
        static_cast<void>(CallAndroidMethod(vm, info, "setNetworkId", "(I)V", {dx::VmValue::Int(0)}));
        static_cast<void>(CallAndroidMethod(vm, info, "setRssi", "(I)V", {dx::VmValue::Int(-55)}));
        static_cast<void>(CallAndroidMethod(vm, info, "setLinkSpeed", "(I)V", {dx::VmValue::Int(72)}));
        static_cast<void>(CallAndroidMethod(vm, info, "setMacAddress", "(Ljava/lang/String;)V",
                                            {MakeString(call, "02:00:00:00:00:00")}));
        const auto inet = NewInet4Address(vm, context->network->Config().device_ipv4);
        const auto inet_root = vm.ProtectReferences(std::array{inet});
        static_cast<void>(
            CallAndroidMethod(vm, info, "setInetAddress", "(Ljava/net/InetAddress;)V", {dx::VmValue::Ref(inet)}));
        const auto completed_type = vm.Linker().ResolveDescriptor("Landroid/net/wifi/SupplicantState;");
        const auto initialized = vm.EnsureClassInitialized(completed_type);
        if (initialized.exception.IsValid())
            throw dx::VmJavaThrow{vm.Linker().Class(initialized.exception_class).descriptor,
                                  initialized.exception_message, initialized.exception};
        const auto completed_field =
            vm.Linker().FindFieldRecursive(completed_type, "COMPLETED", "Landroid/net/wifi/SupplicantState;");
        if (completed_field) {
            const auto completed = dx::VmObjectRef{
                vm.Linker().Class(completed_type).static_storage[vm.Linker().Field(*completed_field).slot]};
            static_cast<void>(CallAndroidMethod(vm, info, "setSupplicantState", "(Landroid/net/wifi/SupplicantState;)V",
                                                {dx::VmValue::Ref(completed)}));
        }
        return dx::VmValue::Ref(info);
    });
    builder.VirtualMethod(
        "acquireWifiLock", "(Landroid/os/IBinder;ILjava/lang/String;Landroid/os/WorkSource;)Z",
        [context](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "WAKE_LOCK");
            const auto mode = call.arguments[1].AsInt();
            if (mode < 1 || mode > 3)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Invalid Wifi lock mode"};
            if (call.arguments[3].ref.IsValid())
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "UPDATE_DEVICE_STATS is required"};
            context->device_state.network.wifi_locks.insert(dx::IntrinsicCall(call).NonNullRef(0, "binder"));
            return dx::VmValue::Int(1);
        });
    builder.VirtualMethod("releaseWifiLock", "(Landroid/os/IBinder;)Z", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "WAKE_LOCK");
        return dx::VmValue::Int(context->device_state.network.wifi_locks.erase(call.arguments[0].ref) != 0);
    });
    builder.VirtualMethod(
        "acquireMulticastLock", "(Landroid/os/IBinder;Ljava/lang/String;)V", [context](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "CHANGE_WIFI_MULTICAST_STATE");
            context->device_state.network.multicast_locks.push_back(dx::IntrinsicCall(call).NonNullRef(0, "binder"));
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("releaseMulticastLock", "()V", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "CHANGE_WIFI_MULTICAST_STATE");
        context->device_state.network.multicast_locks.clear();
        return dx::VmValue::Void();
    });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"captivePortalCheckComplete", "()V"},
             std::pair{"setCountryCode", "(Ljava/lang/String;Z)V"},
             std::pair{"startWifi", "()V"},
             std::pair{"stopWifi", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CONNECTIVITY_INTERNAL");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getBatchedScanResults", "(Ljava/lang/String;)Ljava/util/List;"},
             std::pair{"getConfiguredNetworks", "()Ljava/util/List;"},
             std::pair{"getScanResults", "(Ljava/lang/String;)Ljava/util/List;"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "ACCESS_WIFI_STATE");
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {}));
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isDualBandSupported", "()Z"},
             std::pair{"isBatchedScanSupported", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isScanAlwaysAvailable", "()Z"},
             std::pair{"pingSupplicant", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_WIFI_STATE");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getFrequencyBand", "()I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_WIFI_STATE");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getWifiApEnabledState", "()I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_WIFI_STATE");
            return dx::VmValue::Int(11);
        });
    }
    // API19 WifiService.getDhcpInfo never answers null: without a lease every field is zero.
    builder.VirtualMethod("getDhcpInfo", "()Landroid/net/DhcpInfo;", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "ACCESS_WIFI_STATE");
        auto& vm = call.vm;
        const auto info = NewPlatformObject(vm, "Landroid/net/DhcpInfo;", "()V", {});
        if (!IsSimulatedWifiConnected(context)) return dx::VmValue::Ref(info);
        const auto set = [&](const char* name, const std::uint32_t value) {
            const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(info), name, "I");
            if (!field) throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant, "DhcpInfo field is missing");
            vm.Model().InstanceSlots(info)[vm.Linker().Field(*field).slot] = {value, dx::SlotTag::cat1};
        };
        // NetworkUtils.inetAddressToInt: the first octet is the low byte. The
        // simulated router also serves DHCP and DNS.
        const auto& lease = context->network->Config();
        const auto address = [](const std::array<std::uint8_t, 4>& ip) {
            return ip[0] | std::uint32_t{ip[1]} << 8U | std::uint32_t{ip[2]} << 16U | std::uint32_t{ip[3]} << 24U;
        };
        set("ipAddress", address(lease.device_ipv4));
        for (const auto* name : {"gateway", "dns1", "serverAddress"})
            set(name, address(lease.gateway_ipv4));
        set("netmask", 0x00FFFFFFU);
        set("leaseDuration", 86400);
        return dx::VmValue::Ref(info);
    });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getWifiApConfiguration", "()Landroid/net/wifi/WifiConfiguration;"},
             std::pair{"getConfigFile", "()Ljava/lang/String;"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "ACCESS_WIFI_STATE");
            return dx::VmValue::Ref(dx::VmObjectRef{});
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"disableNetwork", "(I)Z"},
             std::pair{"enableNetwork", "(IZ)Z"},
             std::pair{"removeNetwork", "(I)Z"},
             std::pair{"requestBatchedScan",
                       "(Landroid/net/wifi/BatchedScanSettings;Landroid/os/IBinder;Landroid/os/WorkSource;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_WIFI_STATE");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"saveConfiguration", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_WIFI_STATE");
            return dx::VmValue::Int(1);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"disconnect", "()V"},
             std::pair{"reconnect", "()V"},
             std::pair{"reassociate", "()V"},
             std::pair{"pollBatchedScan", "()V"},
             std::pair{"setFrequencyBand", "(IZ)V"},
             std::pair{"stopBatchedScan", "(Landroid/net/wifi/BatchedScanSettings;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "CHANGE_WIFI_STATE");
            return dx::VmValue::Void();
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"addOrUpdateNetwork", "(Landroid/net/wifi/WifiConfiguration;)I"},
             std::pair{"addToBlacklist", "(Ljava/lang/String;)V"},
             std::pair{"clearBlacklist", "()V"},
             std::pair{"setWifiApConfiguration", "(Landroid/net/wifi/WifiConfiguration;)V"},
             std::pair{"setWifiApEnabled", "(Landroid/net/wifi/WifiConfiguration;Z)V"},
         }) {
        const auto signature = std::string("android.net.wifi.IWifiManager.") + name + descriptor;
        builder.VirtualMethod(name, descriptor, [context, signature](dx::IntrinsicContext& call) -> dx::VmValue {
            RequireServicePermission(context, "CHANGE_WIFI_STATE");
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented(signature, 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", signature};
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"enableTdls", "(Ljava/lang/String;Z)V"},
             std::pair{"enableTdlsWithMacAddress", "(Ljava/lang/String;Z)V"},
         }) {
        RejectUnsupportedServiceMethod(builder, "android.net.wifi.IWifiManager", name, descriptor);
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getWifiStateMachineMessenger", "()Landroid/os/Messenger;"},
         }) {
        const auto signature = std::string("android.net.wifi.IWifiManager.") + name + descriptor;
        builder.VirtualMethod(name, descriptor, [context, signature](dx::IntrinsicContext& call) -> dx::VmValue {
            RequireServicePermission(context, "CHANGE_WIFI_STATE");
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented(signature, 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", signature};
        });
    }

    builder.VirtualMethod("startScan", "(Landroid/os/WorkSource;)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "CHANGE_WIFI_STATE");
        if (call.arguments[0].ref.IsValid())
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "UPDATE_DEVICE_STATS is required"};
        return dx::VmValue::Void();  // No visible access points.
    });
    builder.VirtualMethod("initializeMulticastFiltering", "()V", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "CHANGE_WIFI_MULTICAST_STATE");
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("updateWifiLockWorkSource", "(Landroid/os/IBinder;Landroid/os/WorkSource;)V",
                          [context](dx::IntrinsicContext& call) {
                              RequireServicePermission(context, "WAKE_LOCK");
                              if (call.arguments[1].ref.IsValid())
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                                        "UPDATE_DEVICE_STATS is required"};
                              if (!context->device_state.network.wifi_locks.contains(call.arguments[0].ref))
                                  throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Wifi lock not active"};
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("isMulticastEnabled", "()Z", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "ACCESS_WIFI_STATE");
        return dx::VmValue::Int(!context->device_state.network.multicast_locks.empty());
    });
    return std::move(builder).Build();
}

namespace {
constexpr auto kWifiP2pHandler = "Lorg/ogplay/framework/LocalWifiP2pHandler;";

// WifiP2pManager message codes relative to Protocol.BASE_WIFI_P2P_MANAGER.
constexpr std::int32_t kWifiP2pBase = 0x22000;
constexpr std::int32_t kWifiP2pUnsupported = 1;

struct WifiP2pReply {
    std::int32_t request;
    std::int32_t reply;
};

// P2pNotSupportedState: every action fails with P2P_UNSUPPORTED.
constexpr std::array kWifiP2pFailures{
    WifiP2pReply{1, 2},    // DISCOVER_PEERS
    WifiP2pReply{4, 5},    // STOP_DISCOVERY
    WifiP2pReply{7, 8},    // CONNECT
    WifiP2pReply{10, 11},  // CANCEL_CONNECT
    WifiP2pReply{13, 14},  // CREATE_GROUP
    WifiP2pReply{16, 17},  // REMOVE_GROUP
    WifiP2pReply{28, 29},  // ADD_LOCAL_SERVICE
    WifiP2pReply{31, 32},  // REMOVE_LOCAL_SERVICE
    WifiP2pReply{34, 35},  // CLEAR_LOCAL_SERVICES
    WifiP2pReply{37, 38},  // ADD_SERVICE_REQUEST
    WifiP2pReply{40, 41},  // REMOVE_SERVICE_REQUEST
    WifiP2pReply{43, 44},  // CLEAR_SERVICE_REQUESTS
    WifiP2pReply{46, 47},  // DISCOVER_SERVICES
    WifiP2pReply{51, 52},  // SET_DEVICE_NAME
    WifiP2pReply{54, 54},  // DELETE_PERSISTENT_GROUP: API 19 echoes the request code.
    WifiP2pReply{59, 60},  // SET_WFD_INFO
    WifiP2pReply{62, 63},  // START_WPS
    WifiP2pReply{65, 66},  // START_LISTEN
    WifiP2pReply{68, 69},  // STOP_LISTEN
};

dx::VmValue HandleWifiP2pMessage(dx::IntrinsicContext& call) {
    auto& vm = call.vm;
    const auto message = dx::IntrinsicCall(call).NonNullRef(0, "message");
    const auto field = [&](const char* name, const char* descriptor) {
        const auto id = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(message), name, descriptor);
        if (!id) throw dx::DexVmError(dx::DexVmErrorReason::unresolved_reference, name);
        return vm.Model().InstanceSlots(message)[vm.Linker().Field(*id).slot].bits;
    };
    const auto code = static_cast<std::int32_t>(field("what", "I"));
    const auto listener_key = static_cast<std::int32_t>(field("arg2", "I"));
    const dx::VmObjectRef target{field("replyTo", "Landroid/os/Messenger;")};
    const auto target_root = vm.ProtectReferences(std::array{target});
    const auto reply = [&](std::int32_t what, std::int32_t reason, dx::VmObjectRef payload) {
        if (!target.IsValid()) return;
        const auto payload_root = vm.ProtectReferences(std::array{payload});
        const auto answer =
            CallAndroidStatic(vm, "Landroid/os/Message;", "obtain",
                              "(Landroid/os/Handler;IIILjava/lang/Object;)Landroid/os/Message;",
                              {dx::VmValue::Ref(dx::VmObjectRef{}), dx::VmValue::Int(kWifiP2pBase + what),
                               dx::VmValue::Int(reason), dx::VmValue::Int(listener_key), dx::VmValue::Ref(payload)})
                .ref;
        const auto answer_root = vm.ProtectReferences(std::array{answer});
        static_cast<void>(CallAndroidMethod(vm, target, "send", "(Landroid/os/Message;)V", {dx::VmValue::Ref(answer)}));
    };

    const auto request = code - kWifiP2pBase;
    for (const auto& failure : kWifiP2pFailures) {
        if (failure.request != request) continue;
        reply(failure.reply, kWifiP2pUnsupported, dx::VmObjectRef{});
        return dx::VmValue::Void();
    }
    // DefaultState answers queries from its initial, empty state.
    switch (request) {
    case 19:  // REQUEST_PEERS
        reply(20, 0, NewPlatformObject(vm, "Landroid/net/wifi/p2p/WifiP2pDeviceList;", "()V", {}));
        break;
    case 21:  // REQUEST_CONNECTION_INFO
        reply(22, 0, NewPlatformObject(vm, "Landroid/net/wifi/p2p/WifiP2pInfo;", "()V", {}));
        break;
    case 23:  // REQUEST_GROUP_INFO
        reply(24, 0, dx::VmObjectRef{});
        break;
    case 57:  // REQUEST_PERSISTENT_GROUP_INFO
        reply(58, 0, NewPlatformObject(vm, "Landroid/net/wifi/p2p/WifiP2pGroupList;", "()V", {}));
        break;
    case 49:    // PING
    case 71:    // SET_CHANNEL
        break;  // API 19 sends no reply in this state.
    default:
        if (auto* ledger = vm.Ledger())
            ledger->RecordUnimplemented("dexvm.wifi_p2p.message." + std::to_string(code), 0);
        break;
    }
    return dx::VmValue::Void();
}
}  // namespace

// API19 core/jni/android_net_TrafficStats.cpp over the session socket stack, the
// process's only traffic. Host sockets expose no packet counts: those types answer
// UNSUPPORTED (-1), as the original does without the kernel's qtaguid files.
Decl Declare_android_net_TrafficStats_Natives(const Context& context) {
    constexpr auto flags = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;
    constexpr std::int64_t kUnsupported = -1;
    const auto stat = [context](const bool counted, const std::int32_t type) {
        if (type != 0 && type != 2) return dx::VmValue::Long(kUnsupported);  // RX_BYTES, TX_BYTES
        if (!counted || context->network == nullptr) return dx::VmValue::Long(0);
        const auto traffic = context->network->Traffic();
        return dx::VmValue::Long(static_cast<std::int64_t>(type == 0 ? traffic.received_bytes : traffic.sent_bytes));
    };
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/net/TrafficStats;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod(
        "nativeGetTotalStat", "(I)J",
        [stat](dx::IntrinsicContext& call) { return stat(true, call.arguments[0].AsInt()); }, flags);
    builder.StaticMethod(
        "nativeGetIfaceStat", "(Ljava/lang/String;I)J",
        [stat](dx::IntrinsicContext& call) {
            const auto interface = call.vm.StringUtf8(dx::IntrinsicCall(call).NonNullRef(0, "iface"));
            if (interface == "lo") return dx::VmValue::Long(kUnsupported);  // Loopback is not counted.
            return stat(interface == "wlan0", call.arguments[1].AsInt());
        },
        flags);
    builder.StaticMethod(
        "nativeGetUidStat", "(II)J",
        [stat, context](dx::IntrinsicContext& call) {
            return stat(call.arguments[0].AsInt() == static_cast<std::int32_t>(context->application_uid),
                        call.arguments[1].AsInt());
        },
        flags);
    return std::move(builder).Build();
}

Decl Declare_local_WifiP2pHandler_Class(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class(kWifiP2pHandler, "Landroid/os/Handler;");
    builder.Constructor("(Landroid/os/Looper;)V", [](dx::IntrinsicContext& call) {
        return CallAndroidStatic(call.vm, "Landroid/os/Handler;", "<init>", "(Landroid/os/Looper;)V",
                                 {dx::VmValue::Ref(call.receiver), call.arguments[0]});
    });
    builder.VirtualMethod("handleMessage", "(Landroid/os/Message;)V", HandleWifiP2pMessage);
    return std::move(builder).Build();
}

// The simulated phone has no android.hardware.wifi.direct feature, so the service
// stays in API 19's P2pNotSupportedState and never broadcasts P2P state changes.
Decl Declare_local_WifiP2pService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalWifiP2pService;",
                                                    "Landroid/net/wifi/p2p/IWifiP2pManager$Stub;");
    builder.VirtualMethod("getMessenger", "()Landroid/os/Messenger;", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "ACCESS_WIFI_STATE");
        RequireServicePermission(context, "CHANGE_WIFI_STATE");
        auto& handler = context->singletons["wifi_p2p_handler"];
        if (!handler.IsValid())
            handler = NewPlatformObject(call.vm, kWifiP2pHandler, "(Landroid/os/Looper;)V",
                                        {dx::VmValue::Ref(EnsureMainLooper(call.vm, context))});
        return dx::VmValue::Ref(NewPlatformObject(call.vm, "Landroid/os/Messenger;", "(Landroid/os/Handler;)V",
                                                  {dx::VmValue::Ref(handler)}));
    });
    DenyServiceMethod(builder, "setMiracastMode", "(I)V", "CONNECTIVITY_INTERNAL");
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics
