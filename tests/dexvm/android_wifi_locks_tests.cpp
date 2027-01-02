#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "boot_dex.h"
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/runtime/dexvm/access_flags.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/reflection.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "../fixtures/bitmap_decode_data.h"
#include "../runtime/host_network_fixture.h"

#include "android_value_fixture.h"
#include "interpreter_backends.h"

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

namespace {
VmObjectRef NewWifiManager(AndroidValueVm& f) {
    const auto name = f.vm.NewStringUtf8("wifi");
    const auto binder = f.Static("Landroid/os/ServiceManager;", "getService",
                                 "(Ljava/lang/String;)Landroid/os/IBinder;", {VmValue::Ref(name)})
                            .ref;
    const auto service = f.Static("Landroid/net/wifi/IWifiManager$Stub;", "asInterface",
                                  "(Landroid/os/IBinder;)Landroid/net/wifi/IWifiManager;", {VmValue::Ref(binder)})
                             .ref;
    const auto base = f.New("Landroid/content/Context;");
    const auto manager =
        f.New("Landroid/net/wifi/WifiManager;", "(Landroid/content/Context;Landroid/net/wifi/IWifiManager;)V",
              {VmValue::Ref(base), VmValue::Ref(service)});
    CHECK(f.linker.Class(f.model.ObjectClass(manager)).is_boot_dex);
    return manager;
}
}  // namespace

TEST_CASE("Offline WifiInfo requires ACCESS_WIFI_STATE and reports no connection") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto manager = NewWifiManager(f);
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        constexpr auto signature = "()Landroid/net/wifi/WifiInfo;";
        const auto denied = f.OnOutcome(manager, "getConnectionInfo", signature);
        REQUIRE(denied.exception.IsValid());
        CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");

        f.context->granted_permissions.insert("android.permission.ACCESS_WIFI_STATE");
        const auto info = f.On(manager, "getConnectionInfo", signature).ref;
        REQUIRE(info.IsValid());
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        const auto copy = f.New("Landroid/net/wifi/WifiInfo;", "(Landroid/net/wifi/WifiInfo;)V", {VmValue::Ref(info)});
        const auto copy_root = f.vm.ProtectReferences(std::array{copy});
        CHECK(f.On(manager, "getConnectionInfo", signature).ref != info);
        for (const auto value : {info, copy}) {
            CHECK(f.On(value, "getNetworkId", "()I").AsInt() == -1);
            CHECK_FALSE(f.On(value, "getMacAddress", "()Ljava/lang/String;").ref.IsValid());
            const auto state = f.On(value, "getSupplicantState", "()Landroid/net/wifi/SupplicantState;").ref;
            REQUIRE(state.IsValid());
            CHECK(f.vm.StringUtf8(f.On(state, "name", "()Ljava/lang/String;").ref) == "UNINITIALIZED");
        }

        f.context->offline_connectivity.reset();
        const auto missing = f.OnOutcome(manager, "getConnectionInfo", signature);
        REQUIRE(missing.exception.IsValid());
        CHECK(f.linker.Class(missing.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
    }
}

TEST_CASE("DhcpInfo and TrafficStats follow the connected Wi-Fi network") {
    using ogplay::test::host_network::HostTcpServer;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->granted_permissions.insert("android.permission.ACCESS_WIFI_STATE");
        const auto manager = NewWifiManager(f);
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto lease = [&] {
            const auto info = f.On(manager, "getDhcpInfo", "()Landroid/net/DhcpInfo;").ref;
            REQUIRE(info.IsValid());
            return f.vm.StringUtf8(f.On(info, "toString", "()Ljava/lang/String;").ref);
        };
        f.context->granted_permissions.insert("android.permission.ACCESS_NETWORK_STATE");
        const auto connectivity =
            f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                     {VmValue::Ref(f.vm.NewStringUtf8("connectivity"))})
                .ref;
        const auto connectivity_root = f.vm.ProtectReferences(std::array{connectivity});
        const auto link = [&] {
            const auto properties =
                f.On(connectivity, "getLinkProperties", "(I)Landroid/net/LinkProperties;", {VmValue::Int(1)}).ref;
            REQUIRE(properties.IsValid());
            return f.vm.StringUtf8(f.On(properties, "toString", "()Ljava/lang/String;").ref);
        };
        const auto dns_property = [&] {
            return f.vm.StringUtf8(f.Static("Landroid/os/SystemProperties;", "get",
                                            "(Ljava/lang/String;)Ljava/lang/String;",
                                            {VmValue::Ref(f.vm.NewStringUtf8("net.dns1"))})
                                       .ref);
        };
        const auto uid = VmValue::Int(static_cast<std::int32_t>(f.context->application_uid));
        const auto uid_bytes = [&](const char* name, const VmValue& owner) {
            return f.Static("Landroid/net/TrafficStats;", name, "(I)J", {owner}).AsLong();
        };
        const auto total = [&](const char* name) {
            return f.Static("Landroid/net/TrafficStats;", name, "()J").AsLong();
        };
        CHECK(lease() == "ipaddr 0.0.0.0 gateway 0.0.0.0 netmask 0.0.0.0 dns1 0.0.0.0 dns2 0.0.0.0 "
                         "DHCP server 0.0.0.0 lease 0 seconds");
        CHECK(dns_property().empty());
        CHECK(link().find("192.168.1") == std::string::npos);
        CHECK(uid_bytes("getUidRxBytes", uid) == 0);

        HostTcpServer server([](const std::intptr_t socket) {
            HostTcpServer::SendAll(socket, "echo:" + HostTcpServer::ReceiveSome(socket));
        });
        ogplay::test::host_network::RedirectHostNetwork host({"game.test"});
        VirtualFileSystem vfs;
        net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
        f.context->network = &stack;
        CHECK(lease() == "ipaddr 192.168.1.100 gateway 192.168.1.1 netmask 255.255.255.0 dns1 192.168.1.1 dns2 0.0.0.0 "
                         "DHCP server 192.168.1.1 lease 86400 seconds");
        CHECK(dns_property() == "192.168.1.1");
        const auto connected_link = link();
        CAPTURE(connected_link);
        CHECK(connected_link.find("wlan0") != std::string::npos);
        CHECK(connected_link.find("LinkAddresses: [192.168.1.100/24,]") != std::string::npos);
        CHECK(connected_link.find("0.0.0.0/0 -> 192.168.1.1") != std::string::npos);
        CHECK(connected_link.find("DnsAddresses: [192.168.1.1,]") != std::string::npos);

        const auto socket = stack.Socket(net::kAfInet, net::kSockStream, 0);
        const auto address =
            net::GuestSocketAddress::Inet4(ogplay::test::host_network::kRedirectAddress, server.Port());
        REQUIRE(stack.Connect(socket, address) == 0);
        const std::string ping = "ping";
        REQUIRE(stack.Send(socket, std::as_bytes(std::span{ping}), 0, nullptr) == 4);
        std::array<std::byte, 9> reply{};
        REQUIRE(stack.Receive(socket, reply, net::kMsgWaitAll, nullptr) == 9);
        CHECK(uid_bytes("getUidTxBytes", uid) == 4);
        CHECK(uid_bytes("getUidRxBytes", uid) == 9);
        CHECK(uid_bytes("getUidRxBytes", VmValue::Int(1000)) == 0);
        CHECK(total("getTotalTxBytes") == 4);
        CHECK(total("getTotalRxBytes") == 9);
        CHECK(total("getTotalRxPackets") == -1);
        f.context->network = nullptr;
    }
}

TEST_CASE("DVM-209 WifiLock Java state supports counted and uncounted ownership") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->granted_permissions.insert("android.permission.WAKE_LOCK");
        const auto manager = NewWifiManager(f);
        const auto tag = f.vm.NewStringUtf8("network lease");
        const auto lock = f.On(manager, "createWifiLock",
            "(ILjava/lang/String;)Landroid/net/wifi/WifiManager$WifiLock;",
            {VmValue::Int(3), VmValue::Ref(tag)}).ref;
        CHECK(f.linker.Class(f.model.ObjectClass(lock)).is_boot_dex);
        for (const auto name : {"acquire", "release", "isHeld", "setReferenceCounted"}) {
            const auto signature = std::string(name) == "isHeld" ? "()Z" :
                std::string(name) == "setReferenceCounted" ? "(Z)V" : "()V";
            const auto index = f.linker.FindVtableIndex(f.model.ObjectClass(lock), name, signature);
            REQUIRE(index.has_value());
            CHECK(f.linker.Method(f.linker.Class(f.model.ObjectClass(lock)).vtable[*index]).kind != MethodKind::intrinsic);
        }
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(1)});
        f.On(lock, "acquire", "()V");
        f.On(lock, "acquire", "()V");
        CHECK(f.vm.StringUtf8(f.On(lock, "toString", "()Ljava/lang/String;").ref).find("refcount = 2") != std::string::npos);
        f.On(lock, "release", "()V");
        CHECK(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "release", "()V");
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
        const auto extra = f.OnOutcome(lock, "release", "()V");
        REQUIRE(extra.exception.IsValid());
        CHECK(f.model.ObjectClass(extra.exception) == f.linker.ResolveDescriptor("Ljava/lang/RuntimeException;"));
        const auto uncounted = f.On(manager, "createWifiLock",
            "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$WifiLock;", {VmValue::Ref(tag)}).ref;
        f.On(uncounted, "setReferenceCounted", "(Z)V", {VmValue::Int(0)});
        f.On(uncounted, "release", "()V");
        f.On(uncounted, "acquire", "()V");
        f.On(uncounted, "acquire", "()V");
        CHECK(f.On(uncounted, "isHeld", "()Z").AsInt());
        f.On(uncounted, "release", "()V");
        f.On(uncounted, "release", "()V");
        CHECK_FALSE(f.On(uncounted, "isHeld", "()Z").AsInt());
        f.context->granted_permissions.insert("android.permission.ACCESS_WIFI_STATE");
        CHECK(f.On(manager, "isWifiEnabled", "()Z").AsInt());
        CHECK(f.On(manager, "getWifiState", "()I").AsInt() == 3);
    }
}

TEST_CASE("DVM-209 WifiLock mode changes preserve separate count and held state") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->granted_permissions.insert("android.permission.WAKE_LOCK");
        const auto manager = NewWifiManager(f);
        const auto lock = f.On(manager, "createWifiLock",
            "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$WifiLock;", {VmValue::Ref(VmObjectRef{})}).ref;
        f.On(lock, "acquire", "()V");
        f.On(lock, "acquire", "()V");
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(0)});
        f.On(lock, "release", "()V");
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(1)});
        CHECK(f.vm.StringUtf8(f.On(lock, "toString", "()Ljava/lang/String;").ref).find("refcount = 2") != std::string::npos);
        f.On(lock, "release", "()V");
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "release", "()V");
        f.On(lock, "acquire", "()V");
        CHECK(f.On(lock, "isHeld", "()Z").AsInt());
    }
}

TEST_CASE("DVM-209 WifiLock permissions quota and GC are bounded per manager") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto manager = NewWifiManager(f);
        const auto create = [&](VmObjectRef service, int mode = 1) {
            return f.On(service, "createWifiLock",
                "(ILjava/lang/String;)Landroid/net/wifi/WifiManager$WifiLock;",
                {VmValue::Int(mode), VmValue::Ref(f.vm.NewStringUtf8("quota"))}).ref;
        };
        const auto denied = create(manager);
        const auto rejection = f.OnOutcome(denied, "acquire", "()V");
        REQUIRE(rejection.exception.IsValid());
        CHECK(f.model.ObjectClass(rejection.exception) == f.linker.ResolveDescriptor("Ljava/lang/SecurityException;"));
        CHECK_FALSE(f.On(denied, "isHeld", "()Z").AsInt());
        f.context->granted_permissions.insert("android.permission.WAKE_LOCK");
        const auto invalid = create(manager, 4);
        CHECK(f.OnOutcome(invalid, "acquire", "()V").exception.IsValid());
        std::vector<VmObjectRef> locks;
        for (int i = 0; i < 50; ++i) {
            locks.push_back(create(manager));
            f.On(locks.back(), "acquire", "()V");
        }
        const auto overflow = create(manager);
        CHECK(f.OnOutcome(overflow, "acquire", "()V").exception.IsValid());
        CHECK_FALSE(f.On(overflow, "isHeld", "()Z").AsInt());
        const auto other_manager = NewWifiManager(f);
        const auto other = create(other_manager);
        f.On(other, "acquire", "()V");
        f.On(locks[0], "release", "()V");
        const auto replacement = create(manager);
        f.On(replacement, "acquire", "()V");
        f.vm.SetGcIntegration({{}, {}, [other](const VmRootVisitor& visit) { visit(other); }});
        static_cast<void>(f.vm.CollectGarbage("wifi lease owners"));
        f.vm.RunFinalization();
        CHECK(f.On(other, "isHeld", "()Z").AsInt());
        CHECK(f.vm.MarkReachable().IsMarked(other_manager));
        f.vm.SetGcIntegration({});
        static_cast<void>(f.vm.CollectGarbage("wifi lease release"));
    }
}

TEST_CASE("DVM-209 MulticastLock Java state and finalization preserve API19 semantics") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->granted_permissions.insert("android.permission.CHANGE_WIFI_MULTICAST_STATE");
        const auto manager = NewWifiManager(f);
        const auto create = [&] {
            return f.On(manager, "createMulticastLock",
                "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$MulticastLock;",
                {VmValue::Ref(f.vm.NewStringUtf8("discovery"))}).ref;
        };
        const auto lock = create();
        const auto klass = f.model.ObjectClass(lock);
        CHECK(f.linker.Class(klass).is_boot_dex);
        for (const auto name : {"acquire", "release", "isHeld", "setReferenceCounted"}) {
            const auto signature = std::string(name) == "isHeld" ? "()Z" :
                std::string(name) == "setReferenceCounted" ? "(Z)V" : "()V";
            const auto index = f.linker.FindVtableIndex(klass, name, signature);
            REQUIRE(index.has_value());
            CHECK(f.linker.Method(f.linker.Class(klass).vtable[*index]).kind != MethodKind::intrinsic);
        }
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(1)});
        f.On(lock, "acquire", "()V");
        f.On(lock, "acquire", "()V");
        CHECK(f.vm.StringUtf8(f.On(lock, "toString", "()Ljava/lang/String;").ref).find("refcount = 2") != std::string::npos);
        f.On(lock, "release", "()V");
        CHECK(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(0)});
        f.On(lock, "release", "()V");
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
        f.On(lock, "release", "()V");
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(1)});
        // Switching modes did not reset the remaining count of one.
        CHECK(f.vm.StringUtf8(f.On(lock, "toString", "()Ljava/lang/String;").ref).find("refcount = 1") != std::string::npos);
        f.On(lock, "release", "()V");
        const auto excess = f.OnOutcome(lock, "release", "()V");
        REQUIRE(excess.exception.IsValid());
        CHECK(f.model.ObjectClass(excess.exception) == f.linker.ResolveDescriptor("Ljava/lang/RuntimeException;"));
        const auto uncounted = create();
        f.On(uncounted, "setReferenceCounted", "(Z)V", {VmValue::Int(0)});
        f.On(uncounted, "release", "()V");
        f.On(uncounted, "acquire", "()V");
        f.On(uncounted, "acquire", "()V");
        f.On(uncounted, "release", "()V");
        CHECK_FALSE(f.On(uncounted, "isHeld", "()Z").AsInt());
        f.On(uncounted, "release", "()V");
        const auto abandoned = create();
        f.On(abandoned, "acquire", "()V");
        f.On(abandoned, "acquire", "()V");
        const auto object_class = f.linker.ResolveDescriptor("Ljava/lang/Object;");
        const auto object_finalize = f.linker.FindVtableIndex(object_class, "finalize", "()V");
        REQUIRE(object_finalize.has_value());
        CHECK((f.linker.Method(f.linker.Class(object_class).vtable[*object_finalize]).access_flags & kAccProtected) != 0U);
        f.On(abandoned, "finalize", "()V");
        CHECK_FALSE(f.On(abandoned, "isHeld", "()Z").AsInt());
        CHECK(f.vm.StringUtf8(f.On(abandoned, "toString", "()Ljava/lang/String;").ref).find("not refcounted") != std::string::npos);
        f.context->granted_permissions.insert("android.permission.ACCESS_WIFI_STATE");
        CHECK(f.On(manager, "isWifiEnabled", "()Z").AsInt());
    }
}

TEST_CASE("DVM-209 MulticastLock uses its own permission for acquisition and release") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto manager = NewWifiManager(f);
        const auto create = [&] {
            return f.On(manager, "createMulticastLock",
                "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$MulticastLock;",
                {VmValue::Ref(VmObjectRef{})}).ref;
        };
        f.context->granted_permissions.insert("android.permission.WAKE_LOCK");
        const auto denied = create();
        const auto rejection = f.OnOutcome(denied, "acquire", "()V");
        REQUIRE(rejection.exception.IsValid());
        CHECK(f.model.ObjectClass(rejection.exception) == f.linker.ResolveDescriptor("Ljava/lang/SecurityException;"));
        CHECK_FALSE(f.On(denied, "isHeld", "()Z").AsInt());
        f.context->granted_permissions.erase("android.permission.WAKE_LOCK");
        f.context->granted_permissions.insert("android.permission.CHANGE_WIFI_MULTICAST_STATE");
        const auto lock = create();
        f.On(lock, "acquire", "()V");
        CHECK(f.On(lock, "isHeld", "()Z").AsInt());
        f.context->granted_permissions.erase("android.permission.CHANGE_WIFI_MULTICAST_STATE");
        const auto release = f.OnOutcome(lock, "release", "()V");
        REQUIRE(release.exception.IsValid());
        CHECK(f.model.ObjectClass(release.exception) == f.linker.ResolveDescriptor("Ljava/lang/SecurityException;"));
        CHECK(f.On(lock, "isHeld", "()Z").AsInt());
        f.context->granted_permissions.insert("android.permission.CHANGE_WIFI_MULTICAST_STATE");
        f.On(lock, "setReferenceCounted", "(Z)V", {VmValue::Int(0)});
        f.On(lock, "release", "()V");
        CHECK_FALSE(f.On(lock, "isHeld", "()Z").AsInt());
    }
}

TEST_CASE("DVM-209 WifiLock and MulticastLock share quota and retain other owners") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->granted_permissions.insert("android.permission.WAKE_LOCK");
        f.context->granted_permissions.insert("android.permission.CHANGE_WIFI_MULTICAST_STATE");
        const auto manager = NewWifiManager(f);
        const auto create = [&](VmObjectRef service, bool multicast) {
            return multicast ? f.On(service, "createMulticastLock",
                "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$MulticastLock;",
                {VmValue::Ref(f.vm.NewStringUtf8("mixed"))}).ref :
                f.On(service, "createWifiLock",
                "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$WifiLock;",
                {VmValue::Ref(f.vm.NewStringUtf8("mixed"))}).ref;
        };
        std::vector<VmObjectRef> locks;
        for (int i = 0; i < 50; ++i) {
            locks.push_back(create(manager, i % 2 != 0));
            f.On(locks.back(), "acquire", "()V");
        }
        for (const bool multicast : {false, true}) {
            const auto overflow = create(manager, multicast);
            const auto rejected = f.OnOutcome(overflow, "acquire", "()V");
            REQUIRE(rejected.exception.IsValid());
            CHECK(f.model.ObjectClass(rejected.exception) == f.linker.ResolveDescriptor("Ljava/lang/UnsupportedOperationException;"));
            CHECK_FALSE(f.On(overflow, "isHeld", "()Z").AsInt());
        }
        const auto other_manager = NewWifiManager(f);
        const auto other = create(other_manager, true);
        f.On(other, "acquire", "()V");
        f.On(locks[1], "release", "()V");
        CHECK(f.On(locks[3], "isHeld", "()Z").AsInt());
        CHECK(f.On(locks[0], "isHeld", "()Z").AsInt());
        const auto replacement = create(manager, true);
        f.On(replacement, "acquire", "()V");
        f.vm.SetGcIntegration({{}, {}, [other](const VmRootVisitor& visit) { visit(other); }});
        static_cast<void>(f.vm.CollectGarbage("mixed lease owners"));
        f.vm.RunFinalization();
        CHECK(f.vm.MarkReachable().IsMarked(other_manager));
        CHECK(f.On(other, "isHeld", "()Z").AsInt());
        f.vm.SetGcIntegration({});
        static_cast<void>(f.vm.CollectGarbage("last multicast lease"));
    }
}

TEST_CASE("Wi-Fi Direct service answers every request as an unsupported device") {
    constexpr auto manager_type = "Landroid/net/wifi/p2p/WifiP2pManager;";
    constexpr auto initialize =
        "(Landroid/content/Context;Landroid/os/Looper;Landroid/net/wifi/p2p/WifiP2pManager$ChannelListener;)"
        "Landroid/net/wifi/p2p/WifiP2pManager$Channel;";
    const auto listener_signature = [](const char* listener) {
        return std::string("(Landroid/net/wifi/p2p/WifiP2pManager$Channel;Landroid/net/wifi/p2p/WifiP2pManager$") +
               listener + ";)V";
    };
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::vector<std::int32_t> failures;
        int peers = 0, connections = 0, groups = 0, persistent_groups = 0;
        auto listener_decl =
            IntrinsicClassBuilder::Class("Ltest/WifiP2pListener;", "Ljava/lang/Object;",
                                         {"Landroid/net/wifi/p2p/WifiP2pManager$ActionListener;",
                                          "Landroid/net/wifi/p2p/WifiP2pManager$PeerListListener;",
                                          "Landroid/net/wifi/p2p/WifiP2pManager$ConnectionInfoListener;",
                                          "Landroid/net/wifi/p2p/WifiP2pManager$GroupInfoListener;",
                                          "Landroid/net/wifi/p2p/WifiP2pManager$PersistentGroupInfoListener;"});
        listener_decl.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        listener_decl.VirtualMethod("onSuccess", "()V", [&](IntrinsicContext&) {
            failures.push_back(-1);
            return VmValue::Void();
        });
        listener_decl.VirtualMethod("onFailure", "(I)V", [&](IntrinsicContext& call) {
            failures.push_back(call.arguments[0].AsInt());
            return VmValue::Void();
        });
        const auto count_valid = [&listener_decl](const char* name, const char* signature, int& count, bool valid) {
            listener_decl.VirtualMethod(name, signature, [&count, valid](IntrinsicContext& call) {
                CHECK(call.arguments[0].ref.IsValid() == valid);
                ++count;
                return VmValue::Void();
            });
        };
        count_valid("onPeersAvailable", "(Landroid/net/wifi/p2p/WifiP2pDeviceList;)V", peers, true);
        count_valid("onConnectionInfoAvailable", "(Landroid/net/wifi/p2p/WifiP2pInfo;)V", connections, true);
        count_valid("onGroupInfoAvailable", "(Landroid/net/wifi/p2p/WifiP2pGroup;)V", groups, false);
        count_valid("onPersistentGroupInfoAvailable", "(Landroid/net/wifi/p2p/WifiP2pGroupList;)V", persistent_groups,
                    true);

        AndroidValueVm f(backend, {std::move(listener_decl).Build()});
        const auto binder =
            f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                     {VmValue::Ref(f.vm.NewStringUtf8("wifip2p"))})
                .ref;
        REQUIRE(binder.IsValid());
        const auto service =
            f.Static("Landroid/net/wifi/p2p/IWifiP2pManager$Stub;", "asInterface",
                     "(Landroid/os/IBinder;)Landroid/net/wifi/p2p/IWifiP2pManager;", {VmValue::Ref(binder)})
                .ref;
        const auto manager = f.New(manager_type, "(Landroid/net/wifi/p2p/IWifiP2pManager;)V", {VmValue::Ref(service)});
        const auto application = f.New("Landroid/content/Context;");
        const auto listener = f.New("Ltest/WifiP2pListener;");
        const auto roots = f.vm.ProtectReferences(std::array{service, manager, application, listener});
        const auto looper = f.Static("Landroid/os/Looper;", "getMainLooper", "()Landroid/os/Looper;");
        const std::vector arguments{VmValue::Ref(application), looper, VmValue::Ref(VmObjectRef{})};

        for (const auto permission : {"android.permission.ACCESS_WIFI_STATE", "android.permission.CHANGE_WIFI_STATE"}) {
            const auto denied = f.OnOutcome(manager, "initialize", initialize, arguments);
            REQUIRE(denied.exception.IsValid());
            CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
            CHECK(denied.exception_message.find(permission) != std::string::npos);
            f.context->granted_permissions.insert(permission);
        }
        const auto miracast = f.OnOutcome(manager, "setMiracastMode", "(I)V", {VmValue::Int(1)});
        REQUIRE(miracast.exception.IsValid());
        CHECK(f.linker.Class(miracast.exception_class).descriptor == "Ljava/lang/SecurityException;");

        const auto channel = f.On(manager, "initialize", initialize, arguments).ref;
        REQUIRE(channel.IsValid());
        const auto channel_root = f.vm.ProtectReferences(std::array{channel});
        const auto request = [&](const char* name, const char* type) {
            f.On(manager, name, listener_signature(type).c_str(), {VmValue::Ref(channel), VmValue::Ref(listener)});
        };
        constexpr std::array actions{"discoverPeers", "stopPeerDiscovery",  "cancelConnect",    "createGroup",
                                     "removeGroup",   "clearLocalServices", "discoverServices", "clearServiceRequests"};
        for (const auto action : actions)
            request(action, "ActionListener");
        request("requestPeers", "PeerListListener");
        request("requestConnectionInfo", "ConnectionInfoListener");
        request("requestGroupInfo", "GroupInfoListener");
        request("requestPersistentGroupInfo", "PersistentGroupInfoListener");
        CHECK(failures.empty());  // Replies arrive through the Looper, never inline.

        // The remaining actions carry payloads the unsupported state never reads.
        const auto async = f.linker.FindFieldRecursive(f.model.ObjectClass(channel), "mAsyncChannel",
                                                       "Lcom/android/internal/util/AsyncChannel;");
        REQUIRE(async.has_value());
        const VmObjectRef async_channel{f.model.InstanceSlots(channel)[f.linker.Field(*async).slot].bits};
        const auto put_listener =
            f.linker.FindDirectMethod(f.model.ObjectClass(channel), "putListener", "(Ljava/lang/Object;)I");
        REQUIRE(put_listener.has_value());
        constexpr std::array payload_actions{"CONNECT",
                                             "ADD_LOCAL_SERVICE",
                                             "REMOVE_LOCAL_SERVICE",
                                             "ADD_SERVICE_REQUEST",
                                             "REMOVE_SERVICE_REQUEST",
                                             "SET_DEVICE_NAME",
                                             "SET_WFD_INFO",
                                             "START_WPS",
                                             "START_LISTEN",
                                             "STOP_LISTEN",
                                             "DELETE_PERSISTENT_GROUP",
                                             "SET_CHANNEL"};
        for (const auto action : payload_actions) {
            const auto type = f.linker.ResolveDescriptor(manager_type);
            REQUIRE_FALSE(f.vm.EnsureClassInitialized(type).exception.IsValid());
            const auto field = f.linker.FindFieldRecursive(type, action, "I");
            REQUIRE(field.has_value());
            const auto code = f.linker.Class(type).static_storage[f.linker.Field(*field).slot];
            const auto key = f.vm.Call(*put_listener, std::array{VmValue::Ref(channel), VmValue::Ref(listener)});
            REQUIRE_FALSE(key.exception.IsValid());
            f.On(async_channel, "sendMessage", "(III)V",
                 {VmValue::Int(static_cast<std::int32_t>(code)), VmValue::Int(0), key.value});
        }
        for (int round = 0; round < 2; ++round)
            REQUIRE_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());

        // API 19 answers DELETE_PERSISTENT_GROUP with its request code and SET_CHANNEL not at all.
        CHECK(failures == std::vector<std::int32_t>(actions.size() + payload_actions.size() - 2, 1));
        CHECK(peers == 1);
        CHECK(connections == 1);
        CHECK(groups == 1);
        CHECK(persistent_groups == 1);
        CHECK(f.ledger.Unimplemented().empty());
    }
}
