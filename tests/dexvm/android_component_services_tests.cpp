#include "runtime/integration/dexvm_android/shared.h"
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
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/encoding.h"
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
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "../fixtures/bitmap_decode_data.h"

#include "android_value_fixture.h"
#include "interpreter_backends.h"

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

namespace {

constexpr int kMatchDefaultOnly = 0x10000;
constexpr int kGetDisabledComponents = 0x200;

void SetIntentComponent(AndroidValueVm& f, const VmObjectRef intent, const char* package, const char* name) {
    f.On(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
         {VmValue::Ref(f.vm.NewStringUtf8(package)), VmValue::Ref(f.vm.NewStringUtf8(name))});
}

std::uint64_t UnimplementedCount(AndroidValueVm& f) {
    std::uint64_t count = 0;
    for (const auto& hit : f.ledger.Unimplemented())
        count += hit.count;
    return count;
}

int QueryListSize(AndroidValueVm& f, const VmCallOutcome& outcome) {
    REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
    return f.On(outcome.value.ref, "size", "()I").AsInt();
}

VmObjectRef OnlyQueryResult(AndroidValueVm& f, const VmCallOutcome& outcome) {
    const auto root = f.vm.ProtectReferences(std::array{outcome.value.ref});
    REQUIRE(QueryListSize(f, outcome) == 1);
    return f.On(outcome.value.ref, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
}

void CheckExplicitResolveInfo(AndroidValueVm& f, const VmObjectRef result, const char* expected_name,
                              const bool service = false) {
    REQUIRE(result.IsValid());
    const auto root = f.vm.ProtectReferences(std::array{result});
    const auto type = f.model.ObjectClass(result);
    CHECK(f.linker.Class(type).descriptor == "Landroid/content/pm/ResolveInfo;");
    const auto field =
        f.linker.FindFieldRecursive(type, service ? "serviceInfo" : "activityInfo",
                                    service ? "Landroid/content/pm/ServiceInfo;" : "Landroid/content/pm/ActivityInfo;");
    REQUIRE(field.has_value());
    const auto info_slot = f.linker.Field(*field).slot;
    const auto defaults = f.New("Landroid/content/pm/ResolveInfo;");
    const auto actual = f.model.InstanceSlots(result);
    const auto expected = f.model.InstanceSlots(defaults);
    REQUIRE(actual.size() == expected.size());
    for (std::size_t i = 0; i < actual.size(); ++i) {
        if (i != info_slot) CHECK(actual[i].bits == expected[i].bits);
    }
    const auto info = VmObjectRef{static_cast<std::uint32_t>(actual[info_slot].bits)};
    REQUIRE(info.IsValid());
    const auto name = f.linker.FindFieldRecursive(f.model.ObjectClass(info), "name", "Ljava/lang/String;");
    REQUIRE(name.has_value());
    CHECK(f.vm.StringUtf8(VmObjectRef{static_cast<std::uint32_t>(
              f.model.InstanceSlots(info)[f.linker.Field(*name).slot].bits)}) == expected_name);
}

}  // namespace

TEST_CASE("DVM-112 resolveService matches and sorts current-package service filters") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "example";
        const auto base = f.New("Landroid/content/Context;");
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto intent = f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                  {VmValue::Ref(f.vm.NewStringUtf8("example.SERVICE"))});
        const auto roots = f.vm.ProtectReferences(std::array{base, manager, intent});
        auto query = [&](VmObjectRef value, int flags = 0) {
            return f.OnOutcome(manager, "resolveService", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
                               {VmValue::Ref(value), VmValue::Int(flags)});
        };
        auto fail = [&](const VmCallOutcome& result, const char* type = "Ljava/lang/UnsupportedOperationException;") {
            REQUIRE(result.exception.IsValid());
            CHECK(f.linker.Class(result.exception_class).descriptor == type);
        };
        auto absent = [&] {
            const auto result = query(intent);
            REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
            CHECK_FALSE(result.value.ref.IsValid());
        };
        const auto query_all = [&](VmObjectRef value, int flags = 0) {
            return f.OnOutcome(manager, "queryIntentServices", "(Landroid/content/Intent;I)Ljava/util/List;",
                               {VmValue::Ref(value), VmValue::Int(flags)});
        };
        const auto ref_field = [&](VmObjectRef object, const char* name, const char* type) {
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(field);
            return VmObjectRef{
                static_cast<std::uint32_t>(f.model.InstanceSlots(object)[f.linker.Field(*field).slot].bits)};
        };
        const auto int_field = [&](VmObjectRef object, const char* name) {
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, "I");
            REQUIRE(field);
            return static_cast<int>(f.model.InstanceSlots(object)[f.linker.Field(*field).slot].bits);
        };
        const auto service_name = [&](VmObjectRef result) {
            return f.vm.StringUtf8(ref_field(ref_field(result, "serviceInfo", "Landroid/content/pm/ServiceInfo;"),
                                             "name", "Ljava/lang/String;"));
        };
        fail(query_all(VmObjectRef{}), "Ljava/lang/NullPointerException;");
        fail(query(VmObjectRef{}), "Ljava/lang/NullPointerException;");
        fail(query(intent));  // Missing inventory is not an empty installed-service list.
        f.context->service_inventory_known = true;
        absent();
        CHECK(QueryListSize(f, query_all(intent, 0x40)) == 0);
        f.context->service_components = {
            {"example.Plain", true, {}},
            {"example.Other", true, {{{"example.OTHER"}, {}, false}}},
            {"example.Disabled", false, {{{"example.SERVICE"}, {}, false}}},
        };
        absent();
        f.context->service_components.push_back(
            {"example.Candidate", true, {{{"example.SERVICE"}, {"example.EXTRA"}, false}}});
        // An Intent without categories matches a filter which declares categories.
        const auto candidate = OnlyQueryResult(f, query_all(intent));
        CHECK(service_name(candidate) == "example.Candidate");
        CHECK_FALSE(ref_field(candidate, "filter", "Landroid/content/IntentFilter;").IsValid());
        CHECK(QueryListSize(f, query_all(intent, kMatchDefaultOnly)) == 0);
        auto& filter = f.context->service_components.back().intent_filters.front();
        filter.has_data = true;
        filter.data = {{.scheme = "content", .host = "example", .path_prefix = "/items/"}};
        absent();  // No data cannot match a filter requiring content data.
        filter.data.clear();
        filter.has_data = false;
        filter.priority = 7;
        filter.icon = 123;
        filter.label = std::string("Service label");
        const auto with_filter = OnlyQueryResult(f, query_all(intent, 0x40));
        const auto filter_root = f.vm.ProtectReferences(std::array{with_filter});
        CHECK(int_field(with_filter, "priority") == 7);
        CHECK(int_field(with_filter, "match") >= 0);
        CHECK(int_field(with_filter, "icon") == 123);
        CHECK(f.vm.StringUtf8(ref_field(with_filter, "nonLocalizedLabel", "Ljava/lang/CharSequence;")) ==
              "Service label");
        const auto resolved_filter = ref_field(with_filter, "filter", "Landroid/content/IntentFilter;");
        REQUIRE(resolved_filter.IsValid());
        CHECK(f.On(resolved_filter, "hasAction", "(Ljava/lang/String;)Z",
                   {VmValue::Ref(f.vm.NewStringUtf8("example.SERVICE"))})
                  .AsInt() == 1);
        f.context->application_enabled = false;
        absent();
        f.context->application_enabled = true;
        const auto empty = f.New("Landroid/content/Intent;");
        const auto empty_root = f.vm.ProtectReferences(std::array{empty});
        CHECK(QueryListSize(f, query_all(empty)) == 0);
        f.On(empty, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("example"))});
        CHECK(QueryListSize(f, query_all(empty)) == 2);
        f.On(intent, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("example.EXTRA"))});
        CHECK(QueryListSize(f, query_all(intent)) == 1);
        f.On(intent, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("example.MISSING"))});
        absent();
        f.On(intent, "removeCategory", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("example.MISSING"))});
        f.On(intent, "removeCategory", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("example.EXTRA"))});
        // MIME/data are passed to the ROM matcher, including the resolved type.
        filter.has_data = true;
        filter.data = {{.mime_type = "image/*", .scheme = "content", .host = "example", .path_prefix = "/items/"}};
        const auto uri = f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;",
                                  {VmValue::Ref(f.vm.NewStringUtf8("content://example/items/1"))})
                             .ref;
        const auto uri_root = f.vm.ProtectReferences(std::array{uri});
        f.On(intent, "setDataAndType", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(uri), VmValue::Ref(f.vm.NewStringUtf8("image/png"))});
        CHECK(QueryListSize(f, query_all(intent)) == 1);
        f.On(intent, "setType", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("text/plain"))});
        absent();
        f.On(intent, "setDataAndType", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
        filter.has_data = false;
        filter.data.clear();
        // Duplicate filters/components keep the first matching filter; priority chooses the winner.
        f.context->service_components.back().intent_filters.push_back({.actions = {"example.SERVICE"}, .priority = 99});
        f.context->service_components.push_back({.name = "example.Remote",
                                                 .intent_filters = {{.actions = {"example.SERVICE"},
                                                                     .categories = {"android.intent.category.DEFAULT"},
                                                                     .priority = 9}},
                                                 .process_name = "example:clservice"});
        f.context->service_components.push_back(
            {.name = "example.Candidate", .intent_filters = {{.actions = {"example.SERVICE"}, .priority = 100}}});
        CHECK(QueryListSize(f, query_all(intent)) == 2);
        const auto implicit_resolved = query(intent);
        REQUIRE_FALSE(implicit_resolved.exception.IsValid());
        const auto implicit_resolved_root = f.vm.ProtectReferences(std::array{implicit_resolved.value.ref});
        CHECK(service_name(implicit_resolved.value.ref) == "example.Remote");
        const auto remote_info =
            ref_field(implicit_resolved.value.ref, "serviceInfo", "Landroid/content/pm/ServiceInfo;");
        CHECK(f.vm.StringUtf8(ref_field(remote_info, "processName", "Ljava/lang/String;")) == "example:clservice");
        CHECK(service_name(OnlyQueryResult(f, query_all(intent, kMatchDefaultOnly))) == "example.Remote");
        // Only missing inventory has been rejected; successful positive matches do not add ledger hits.
        REQUIRE(f.ledger.Unimplemented().size() == 1);
        CHECK(f.ledger.Unimplemented()[0].id == "dexvm.service_resolution");
        CHECK(f.ledger.Unimplemented()[0].count == 1);
        f.context->package_name = "example";
        f.context->service_components = {{"example.Local", true, {}}, {"example.Disabled", false, {}}};
        SetIntentComponent(f, intent, "example", "example.Local");
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query_all(intent, kMatchDefaultOnly)), "example.Local", true);
        const auto resolved = query(intent, kMatchDefaultOnly);
        REQUIRE_MESSAGE(!resolved.exception.IsValid(), resolved.exception_message);
        CheckExplicitResolveInfo(f, resolved.value.ref, "example.Local", true);
        CheckExplicitResolveInfo(f, query(intent, kMatchDefaultOnly | 0x40).value.ref, "example.Local", true);
        SetIntentComponent(f, intent, "example", "example.Absent");
        CHECK(QueryListSize(f, query_all(intent, kMatchDefaultOnly)) == 0);
        absent();
        SetIntentComponent(f, intent, "example", "example.Disabled");
        CHECK(QueryListSize(f, query_all(intent, kMatchDefaultOnly)) == 0);
        absent();
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query_all(intent, kMatchDefaultOnly | kGetDisabledComponents)),
                                 "example.Disabled", true);
        f.context->service_inventory_known = false;
        fail(query_all(intent, kMatchDefaultOnly));
        SetIntentComponent(f, intent, "external", "external.Service");
        const auto before = UnimplementedCount(f);
        CHECK(QueryListSize(f, query_all(intent, kMatchDefaultOnly)) == 0);
        absent();
        CHECK(UnimplementedCount(f) == before);
    }
}

TEST_CASE("DVM-144 failed service binding retains a Context owned dispatcher until unbind") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        int callbacks = 0;
        auto declaration = IntrinsicClassBuilder::Class("Ltest/AbsentConnection;", "Ljava/lang/Object;",
                                                        {"Landroid/content/ServiceConnection;"});
        declaration.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        const auto callback = [&callbacks](IntrinsicContext&) {
            ++callbacks;
            return VmValue::Void();
        };
        declaration.VirtualMethod("onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V",
                                  callback);
        declaration.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V", callback);
        AndroidValueVm f(backend, {std::move(declaration).Build()});
        const auto base = f.New("Landroid/content/Context;");
        const auto wrapper =
            f.New("Landroid/content/ContextWrapper;", "(Landroid/content/Context;)V", {VmValue::Ref(base)});
        const auto connection = f.New("Ltest/AbsentConnection;");
        const auto intent = f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                  {VmValue::Ref(f.vm.NewStringUtf8("example.ABSENT"))});
        const auto roots = f.vm.ProtectReferences(std::array{base, wrapper, intent});
        f.context->service_inventory_known = true;
        for (int i = 0; i < 2; ++i)
            CHECK(f.On(wrapper, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                       {VmValue::Ref(intent), VmValue::Ref(connection), VmValue::Int(1)})
                      .AsInt() == 0);
        CHECK(f.vm.MarkReachable().IsMarked(connection));
        CHECK(callbacks == 0);
        static_cast<void>(f.vm.CollectGarbage("absent-bind"));
        CHECK(f.vm.MarkReachable().IsMarked(connection));
        f.On(wrapper, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});

        const auto twice =
            f.OnOutcome(wrapper, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
        REQUIRE(twice.exception.IsValid());
        CHECK(f.linker.Class(twice.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        f.context->service_components = {{"example.Local", true, {{{"example.ABSENT"}, {}, false}}}};
        const auto local =
            f.OnOutcome(wrapper, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                        {VmValue::Ref(intent), VmValue::Ref(connection), VmValue::Int(1)});
        REQUIRE(local.exception.IsValid());
        CHECK(f.linker.Class(local.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        f.On(wrapper, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
    }
}

TEST_CASE("Play licensing bind answers the configured LVL response in SDK format") {
    constexpr auto action = "com.android.vending.licensing.ILicensingService";
    constexpr auto transact_signature = "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z";
    constexpr int interface_transaction = 0x5f4e5446;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        int connected = 0;
        int disconnected = 0;
        VmObjectRef delivered_binder;
        int listener_code = -1;
        bool version2 = false;
        VmObjectRef payload;  // checkLicenseV2 Bundle; read before anything can collect it.
        std::string signed_data, signature;
        auto connection_decl = IntrinsicClassBuilder::Class("Ltest/PlayLicensingConnection;", "Ljava/lang/Object;",
                                                            {"Landroid/content/ServiceConnection;"});
        connection_decl.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        connection_decl.VirtualMethod("onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V",
                                      [&](IntrinsicContext& call) {
                                          ++connected;
                                          delivered_binder = call.arguments[1].ref;
                                          return VmValue::Void();
                                      });
        connection_decl.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V",
                                      [&](IntrinsicContext&) {
                                          ++disconnected;
                                          return VmValue::Void();
                                      });
        auto listener_decl = IntrinsicClassBuilder::Class("Ltest/PlayLicensingListener;", "Landroid/os/Binder;");
        listener_decl.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        listener_decl.VirtualMethod(
            "onTransact", "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z", [&](IntrinsicContext& call) {
                if (call.arguments[0].AsInt() != 1) return VmValue::Int(1);
                const auto data = call.arguments[1].ref;
                static_cast<void>(ogplay::runtime::android_intrinsics::CallAndroidMethod(
                    call.vm, data, "enforceInterface", "(Ljava/lang/String;)V",
                    {VmValue::Ref(
                        call.vm.NewStringUtf8(version2 ? "com.android.vending.licensing.ILicenseV2ResultListener"
                                                       : "com.android.vending.licensing.ILicenseResultListener"))}));
                listener_code =
                    ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readInt", "()I").AsInt();
                if (version2) {
                    if (ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readInt", "()I")
                            .AsInt() == 1)
                        payload = ogplay::runtime::android_intrinsics::NewPlatformObject(
                            call.vm, "Landroid/os/Bundle;", "(Landroid/os/Parcel;)V", {VmValue::Ref(data)});
                    return VmValue::Int(1);
                }
                const auto first = ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readString",
                                                                                          "()Ljava/lang/String;")
                                       .ref;
                const auto second = ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readString",
                                                                                           "()Ljava/lang/String;")
                                        .ref;
                signed_data = call.vm.StringUtf8(first);
                signature = call.vm.StringUtf8(second);
                return VmValue::Int(1);
            });
        AndroidValueVm f(backend, {std::move(connection_decl).Build(), std::move(listener_decl).Build()});

        const auto application = f.New("Landroid/content/Context;");
        const auto connection = f.New("Ltest/PlayLicensingConnection;");
        const auto intent =
            f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(action))});
        const auto roots = f.vm.ProtectReferences(std::array{application, connection, intent});
        f.context->service_inventory_known = true;
        f.context->package_name = "org.example.game";
        f.context->service_components = {{"org.example.game.LocalService", true, {}}};
        const auto bind = [&](VmObjectRef target, int flags) {
            return f.OnOutcome(application, "bindService",
                               "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                               {VmValue::Ref(target), VmValue::Ref(connection), VmValue::Int(flags)});
        };
        const auto expect_bind = [&](VmObjectRef target, int flags, bool expected) {
            const auto result = bind(target, flags);
            REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
            CHECK(result.value.AsInt() == expected);
        };
        const auto expect_rejected = [&](VmObjectRef target, int flags) {
            const auto result = bind(target, flags);
            REQUIRE(result.exception.IsValid());
            CHECK(f.linker.Class(result.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        };
        const auto set_package = [&](const char* package) {
            f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
                 {VmValue::Ref(f.vm.NewStringUtf8(package))});
        };
        const auto drain = [&] {
            const auto error = ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context);
            REQUIRE_MESSAGE(!error.has_value(), error.value_or(""));
        };
        const auto unbind = [&] {
            f.On(application, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
        };

        expect_bind(intent, 0, false);
        set_package("org.example.other");
        expect_bind(intent, 1, false);
        set_package("com.android.vending");
        f.On(intent, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("org.example.EXTRA"))});
        // API19 ActiveServices returns 0 for an unmatched category; ROM ContextImpl
        // converts that to false, without binding a service or delivering callbacks.
        expect_bind(intent, 1, false);
        drain();
        CHECK(f.context->google_play_bindings.empty());
        CHECK(f.context->rom_services.empty());
        CHECK(connected == 0);
        CHECK(disconnected == 0);
        f.On(intent, "removeCategory", "(Ljava/lang/String;)V",
             {VmValue::Ref(f.vm.NewStringUtf8("org.example.EXTRA"))});
        expect_rejected(intent, 0x41);
        CHECK(f.context->google_play_bindings.empty());
        // Switched off, the bind resolves like a phone without Play.
        f.context->google_play = false;
        expect_bind(intent, 1, false);
        CHECK(f.context->google_play_bindings.empty());
        f.context->google_play = true;

        const auto local = f.New("Landroid/content/Intent;");
        const auto local_root = f.vm.ProtectReferences(std::array{local});
        f.On(local, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("org.example.game")),
              VmValue::Ref(f.vm.NewStringUtf8("org.example.game.LocalService"))});
        expect_bind(local, 0, true);
        expect_rejected(intent, 1);
        unbind();
        CHECK(f.context->rom_services.empty());

        expect_bind(intent, 1, true);
        expect_bind(intent, 1, true);
        expect_rejected(local, 0);
        drain();
        REQUIRE(connected == 1);
        CHECK(disconnected == 0);
        REQUIRE(delivered_binder.IsValid());

        const auto listener = f.New("Ltest/PlayLicensingListener;");
        const auto parcel = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
        const auto parcel_roots = f.vm.ProtectReferences(std::array{delivered_binder, listener, parcel});
        REQUIRE(f.On(delivered_binder, "transact", transact_signature,
                     {VmValue::Int(interface_transaction), VmValue::Ref(VmObjectRef{}), VmValue::Ref(parcel),
                      VmValue::Int(0)})
                    .AsInt() == 1);
        CHECK(f.vm.StringUtf8(f.On(parcel, "readString", "()Ljava/lang/String;").ref) == action);
        // Calls the service does not know are refused and recorded; Binder's own transactions are not.
        CHECK(f.On(delivered_binder, "transact", transact_signature,
                   {VmValue::Int(3), VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{}), VmValue::Int(1)})
                  .AsInt() == 0);
        const auto refused = f.ledger.Unimplemented();
        CHECK(std::ranges::count_if(
                  refused, [](const auto& hit) { return hit.id.starts_with("google_play.transaction."); }) == 1);
        CHECK(std::ranges::any_of(refused, [&](const auto& hit) {
            return hit.id == std::string("google_play.transaction.") + action + ".3" && hit.count == 1;
        }));
        f.context->package_version_code = 42;
        const auto check_license = [&](std::int64_t nonce) {
            listener_code = -1;
            f.On(parcel, "setDataPosition", "(I)V", {VmValue::Int(0)});
            f.On(parcel, "writeInterfaceToken", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(action))});
            f.On(parcel, "writeLong", "(J)V", {VmValue::Long(nonce)});
            f.On(parcel, "writeString", "(Ljava/lang/String;)V",
                 {VmValue::Ref(f.vm.NewStringUtf8("org.example.game"))});
            f.On(parcel, "writeStrongBinder", "(Landroid/os/IBinder;)V", {VmValue::Ref(listener)});
            REQUIRE(f.On(delivered_binder, "transact", transact_signature,
                         {VmValue::Int(1), VmValue::Ref(parcel), VmValue::Ref(VmObjectRef{}), VmValue::Int(1)})
                        .AsInt() == 1);
            CHECK(listener_code == -1);
            drain();
        };
        // responseCode|nonce|packageName|versionCode|userId|timestamp[:extras] (LVL ResponseData.parse).
        const auto fields = [&] {
            std::vector<std::string> result;
            const auto main = signed_data.substr(0, signed_data.find(':'));
            for (std::size_t begin = 0;;) {
                const auto end = main.find('|', begin);
                result.push_back(main.substr(begin, end - begin));
                if (end == std::string::npos) return result;
                begin = end + 1;
            }
        };
        const auto check_signature = [&] {
            CHECK(signature.size() == 344);  // Base64 of a 2048-bit RSA signature.
            const auto bytes = ogplay::base::DecodeBase64(signature);
            REQUIRE(bytes.has_value());
            CHECK(bytes->size() == 256);
        };

        check_license(-7);  // Default: NOT_LICENSED with signed data that cannot verify.
        CHECK(listener_code == 1);
        auto parts = fields();
        REQUIRE(parts.size() == 6);
        CHECK(parts[0] == "1");
        CHECK(parts[1] == "-7");
        CHECK(parts[2] == "org.example.game");
        CHECK(parts[3] == "42");
        CHECK(ogplay::base::DecodeBase64(parts[4]).value_or(std::vector<std::byte>{}).size() == 25);
        CHECK(std::stoll(parts[5]) <= f.context->WallTimeMillis());
        CHECK(signed_data.find(':') == std::string::npos);
        check_signature();

        f.context->play_license_response = 0;
        check_license(1579380448);
        CHECK(listener_code == 0);
        parts = fields();
        REQUIRE(parts.size() == 6);
        CHECK(parts[0] == "0");
        CHECK(parts[1] == "1579380448");
        const auto timestamp = std::stoll(parts[5]);
        CHECK(signed_data.substr(signed_data.find(':')) == ":VT=" + std::to_string(timestamp + 86'400'000) + "&GT=" +
                                                               std::to_string(timestamp + 604'800'000) + "&GR=10");
        check_signature();

        f.context->play_license_response = 0x101;
        check_license(7);
        CHECK(listener_code == 0x101);  // SDK ERROR_CONTACTING_SERVER; no signed response is required.
        CHECK(signed_data.empty());
        CHECK(signature.empty());

        // checkLicenseV2 answers the same setting with a Bundle that is never null.
        version2 = true;
        const auto check_license_v2 = [&](int response) {
            f.context->play_license_response = response;
            listener_code = -1;
            payload = VmObjectRef{};
            f.On(parcel, "setDataPosition", "(I)V", {VmValue::Int(0)});
            f.On(parcel, "writeInterfaceToken", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(action))});
            f.On(parcel, "writeString", "(Ljava/lang/String;)V",
                 {VmValue::Ref(f.vm.NewStringUtf8("org.example.game"))});
            f.On(parcel, "writeStrongBinder", "(Landroid/os/IBinder;)V", {VmValue::Ref(listener)});
            f.On(parcel, "writeInt", "(I)V", {VmValue::Int(0)});
            REQUIRE(f.On(delivered_binder, "transact", transact_signature,
                         {VmValue::Int(2), VmValue::Ref(parcel), VmValue::Ref(VmObjectRef{}), VmValue::Int(1)})
                        .AsInt() == 1);
            CHECK(listener_code == -1);
            drain();
            REQUIRE(payload.IsValid());
        };
        check_license_v2(0);
        CHECK(listener_code == 0);
        {
            const auto payload_root = f.vm.ProtectReferences(std::array{payload});
            const auto jws = f.vm.StringUtf8(f.On(payload, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                                                  {VmValue::Ref(f.vm.NewStringUtf8("LICENSE_DATA"))})
                                                 .ref);
            const auto first = jws.find('.');
            const auto second = jws.find('.', first + 1);
            REQUIRE(second != std::string::npos);
            const auto decode = [](std::string text) {
                std::ranges::replace(text, '-', '+');
                std::ranges::replace(text, '_', '/');
                text.append((4 - text.size() % 4) % 4, '=');
                const auto bytes = ogplay::base::DecodeBase64(text);
                REQUIRE(bytes.has_value());
                return std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            };
            CHECK(jws.find_first_of("+/=") == std::string::npos);
            CHECK(decode(jws.substr(0, first)) == R"({"alg":"RS256","typ":"JWT"})");
            CHECK(decode(jws.substr(first + 1, second - first - 1))
                      .starts_with(R"({"packageName":"org.example.game","versionCode":42,)"));
            CHECK(decode(jws.substr(second + 1)).size() == 256);
        }
        check_license_v2(1);
        CHECK(listener_code == 2);
        {
            const auto payload_root = f.vm.ProtectReferences(std::array{payload});
            const auto paywall = f.On(payload, "getParcelable", "(Ljava/lang/String;)Landroid/os/Parcelable;",
                                      {VmValue::Ref(f.vm.NewStringUtf8("PAYWALL_INTENT"))})
                                     .ref;
            REQUIRE(paywall.IsValid());
            const auto paywall_root = f.vm.ProtectReferences(std::array{paywall});
            CHECK(f.vm.StringUtf8(f.On(paywall, "getTargetPackage", "()Ljava/lang/String;").ref) ==
                  "com.android.vending");
        }
        check_license_v2(0x101);
        CHECK(listener_code == 0x101);
        CHECK(f.On(payload, "isEmpty", "()Z").AsInt() == 1);
        unbind();
        CHECK(f.context->google_play_bindings.empty());
    }
}

TEST_CASE("DVM-193 receiver queries match independent filters and return BootDex results") {
    using ogplay::loader::AndroidManifestIntentFilter;
    using ogplay::loader::AndroidManifestReceiverComponent;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        f.context->receiver_inventory_known = true;
        const AndroidManifestIntentFilter plain{.actions = {"RECEIVE"},
                                                .categories = {"org.example.game", "EXTRA"},
                                                .priority = 5,
                                                .label = std::string("Receiver label"),
                                                .icon = 0x7f030001U};
        auto default_filter = plain;
        default_filter.categories.push_back("android.intent.category.DEFAULT");
        default_filter.label = std::uint32_t{0x7f050001U};
        auto high = plain;
        high.priority = 10;
        auto negative = plain;
        negative.priority = -7;
        auto disabled = AndroidManifestReceiverComponent{
            .name = "org.example.game.Disabled", .enabled = false, .intent_filters = {high}};
        f.context->receiver_components = {
            {.name = "org.example.game.First",
             .intent_filters = {plain, high},
             .process_name = "org.example.game:receiver",
             .permission = "org.example.PROTECTED"},
            {.name = "org.example.game.Tie", .intent_filters = {plain}},
            {.name = "org.example.game.Default", .exported = false, .intent_filters = {default_filter}},
            {.name = "org.example.game.High", .intent_filters = {high}},
            {.name = "org.example.game.Negative", .intent_filters = {negative}},
            {.name = "org.example.game.Split",
             .intent_filters = {{.actions = {"RECEIVE"}, .categories = {"org.example.game"}},
                                {.actions = {"RECEIVE"}, .categories = {"EXTRA"}},
                                {.actions = {"OTHER"}, .categories = {"org.example.game", "EXTRA"}}}},
            disabled};
        f.context->receiver_components.back().intent_filters.front().has_data = true;
        auto repeated = f.context->receiver_components.front();
        repeated.intent_filters = {high};
        repeated.intent_filters.front().has_data = true;
        repeated.process_name = "org.example.game:later";
        f.context->receiver_components.insert(f.context->receiver_components.end() - 1, repeated);
        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto intent =
            f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("RECEIVE"))});
        const auto roots = f.vm.ProtectReferences(std::array{manager, intent});
        const auto add_category = [&](const char* category) {
            f.On(intent, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;",
                 {VmValue::Ref(f.vm.NewStringUtf8(category))});
        };
        add_category("org.example.game");
        add_category("EXTRA");
        const auto query = [&](VmObjectRef value, int flags = 0) {
            return f.OnOutcome(manager, "queryBroadcastReceivers", "(Landroid/content/Intent;I)Ljava/util/List;",
                               {VmValue::Ref(value), VmValue::Int(flags)});
        };
        const auto size = [&](VmObjectRef list) { return f.On(list, "size", "()I").AsInt(); };
        const auto field = [&](VmObjectRef object, const char* name, const char* type) {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(found.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*found).slot].bits;
        };
        const auto ref_field = [&](VmObjectRef object, const char* name, const char* type) {
            return VmObjectRef{static_cast<std::uint32_t>(field(object, name, type))};
        };
        const auto result = query(intent);
        REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
        const auto list = result.value.ref;
        const auto list_root = f.vm.ProtectReferences(std::array{list});
        CHECK(f.linker.Class(f.model.ObjectClass(list)).descriptor == "Ljava/util/ArrayList;");
        REQUIRE(size(list) == 5);
        const auto item = [&](int index) {
            return f.On(list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(index)}).ref;
        };
        const std::array names{"High", "Default", "First", "Tie", "Negative"};
        for (int i = 0; i < 5; ++i) {
            const auto resolve = item(i);
            CHECK(f.linker.Class(f.model.ObjectClass(resolve)).descriptor == "Landroid/content/pm/ResolveInfo;");
            const auto info = ref_field(resolve, "activityInfo", "Landroid/content/pm/ActivityInfo;");
            CHECK(f.linker.Class(f.model.ObjectClass(info)).descriptor == "Landroid/content/pm/ActivityInfo;");
            CHECK(f.vm.StringUtf8(ref_field(info, "name", "Ljava/lang/String;")) ==
                  std::string("org.example.game.") + names[static_cast<std::size_t>(i)]);
            CHECK(field(resolve, "match", "I") == 0x108000U);
            CHECK(field(resolve, "preferredOrder", "I") == 0U);
            CHECK(field(resolve, "system", "Z") == 0U);
            CHECK(static_cast<std::int32_t>(field(resolve, "specificIndex", "I")) == -1);
            CHECK_FALSE(ref_field(resolve, "filter", "Landroid/content/IntentFilter;").IsValid());
            CHECK_FALSE(ref_field(info, "metaData", "Landroid/os/Bundle;").IsValid());
            CHECK(ref_field(info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;").IsValid());
        }
        CHECK(field(item(2), "priority", "I") == 5U);  // first matching filter, not max priority
        CHECK(field(item(1), "isDefault", "Z") == 1U);
        CHECK(field(item(2), "isDefault", "Z") == 0U);  // broadcasts need no DEFAULT
        CHECK(field(item(1), "labelRes", "I") == 0x7f050001U);
        CHECK(field(item(2), "icon", "I") == 0x7f030001U);
        CHECK(f.vm.StringUtf8(ref_field(item(2), "nonLocalizedLabel", "Ljava/lang/CharSequence;")) == "Receiver label");
        const auto first_info = ref_field(item(2), "activityInfo", "Landroid/content/pm/ActivityInfo;");
        CHECK(f.vm.StringUtf8(ref_field(first_info, "permission", "Ljava/lang/String;")) == "org.example.PROTECTED");
        CHECK(f.vm.StringUtf8(ref_field(first_info, "processName", "Ljava/lang/String;")) ==
              "org.example.game:receiver");
        CHECK(field(first_info, "exported", "Z") == 1U);
        CHECK(field(ref_field(item(1), "activityInfo", "Landroid/content/pm/ActivityInfo;"), "exported", "Z") == 0U);
        const auto default_only = OnlyQueryResult(f, query(intent, kMatchDefaultOnly));
        const auto default_info = ref_field(default_only, "activityInfo", "Landroid/content/pm/ActivityInfo;");
        CHECK(f.vm.StringUtf8(ref_field(default_info, "name", "Ljava/lang/String;")) == "org.example.game.Default");
        CHECK(field(default_only, "isDefault", "Z") == 1U);
        static_cast<void>(f.vm.CollectGarbage("receiver-query-results"));
        CHECK(size(list) == 5);
        CHECK(field(item(2), "priority", "I") == 5U);
        f.context->application_enabled = false;
        CHECK(size(query(intent).value.ref) == 0);
        f.context->application_enabled = true;
        add_category("MISSING");
        CHECK(size(query(intent).value.ref) == 0);
        f.On(intent, "removeCategory", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("MISSING"))});
        f.On(intent, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("ABSENT"))});
        CHECK(size(query(intent).value.ref) == 0);
        f.On(intent, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("RECEIVE"))});
        f.On(intent, "removeCategory", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("EXTRA"))});
        CHECK(size(query(intent).value.ref) == 6);  // Split now matches its first filter

        const auto unsupported = [&](const VmCallOutcome& outcome) {
            CHECK(outcome.exception_class == f.linker.ResolveDescriptor("Ljava/lang/UnsupportedOperationException;"));
        };
        // Enabling this disabled receiver would require resolving its data filter.
        unsupported(query(intent, 0x200));
        for (const int flags : {0x80, kMatchDefaultOnly | 0x80, -1}) {
            const auto result = query(intent, flags);
            REQUIRE_FALSE(result.exception.IsValid());
            CHECK(result.value.ref.IsValid());
        }
        f.context->receiver_inventory_known = false;
        unsupported(query(intent));
        f.context->receiver_inventory_known = true;
        const auto empty_intent = f.New("Landroid/content/Intent;");
        const auto empty_root = f.vm.ProtectReferences(std::array{empty_intent});
        unsupported(query(empty_intent));
        f.On(empty_intent, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8(""))});
        unsupported(query(empty_intent));
        CHECK(query(VmObjectRef{}).exception_class == f.linker.ResolveDescriptor("Ljava/lang/NullPointerException;"));
        for (const auto& [setter, signature, value] :
             {std::tuple{"setType", "(Ljava/lang/String;)Landroid/content/Intent;", f.vm.NewStringUtf8("text/plain")},
              std::tuple{"setData", "(Landroid/net/Uri;)Landroid/content/Intent;",
                         f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;",
                                  {VmValue::Ref(f.vm.NewStringUtf8("content://example/item"))})
                             .ref}}) {
            f.On(intent, setter, signature, {VmValue::Ref(value)});
            unsupported(query(intent));
            f.On(intent, setter, signature, {VmValue::Ref(VmObjectRef{})});
        }
        f.On(empty_intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("other.package"))});
        f.On(empty_intent, "setType", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("text/plain"))});
        const auto package_hits = UnimplementedCount(f);
        CHECK(QueryListSize(f, query(empty_intent)) == 0);
        f.On(intent, "setSelector", "(Landroid/content/Intent;)V", {VmValue::Ref(empty_intent)});
        CHECK(QueryListSize(f, query(intent)) == 0);
        CHECK(UnimplementedCount(f) == package_hits);
        f.On(empty_intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;", {VmValue::Ref(VmObjectRef{})});
        f.On(empty_intent, "setType", "(Ljava/lang/String;)Landroid/content/Intent;", {VmValue::Ref(VmObjectRef{})});
        unsupported(query(intent));
        SetIntentComponent(f, empty_intent, "org.example.game", "org.example.game.Default");
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query(intent, kMatchDefaultOnly)), "org.example.game.Default");
        SetIntentComponent(f, intent, "org.example.game", "org.example.game.First");
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query(intent, kMatchDefaultOnly)), "org.example.game.First");
        SetIntentComponent(f, intent, "org.example.game", "org.example.game.Missing");
        CHECK(QueryListSize(f, query(intent, kMatchDefaultOnly)) == 0);  // Outer component wins over selector.
        SetIntentComponent(f, intent, "org.example.game", "org.example.game.Disabled");
        CHECK(QueryListSize(f, query(intent, kMatchDefaultOnly)) == 0);
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query(intent, kMatchDefaultOnly | kGetDisabledComponents)),
                                 "org.example.game.Disabled");
        f.context->receiver_inventory_known = false;
        unsupported(query(intent, kMatchDefaultOnly));
        SetIntentComponent(f, intent, "external", "external.Receiver");
        const auto before = UnimplementedCount(f);
        CHECK(QueryListSize(f, query(intent, kMatchDefaultOnly)) == 0);
        CHECK(UnimplementedCount(f) == before);
        f.context->receiver_inventory_known = true;
        f.On(intent, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;",
             {VmValue::Ref(VmObjectRef{})});
        f.On(intent, "setSelector", "(Landroid/content/Intent;)V", {VmValue::Ref(VmObjectRef{})});
        f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8("org.example.game"))});
        CHECK(size(query(intent).value.ref) == 6);
        // An unresolved candidate must not be reported as an empty/partial list.
        f.context->receiver_components.back().enabled = true;
        f.context->receiver_components.back().intent_filters.front().has_data = true;
        unsupported(query(intent));
        f.context->receiver_components.back().intent_filters.front().actions = {"UNRELATED"};
        CHECK(size(query(intent).value.ref) == 6);
        f.context->receiver_components.clear();
        CHECK(size(query(intent).value.ref) == 0);
        const auto hits = f.ledger.Unimplemented();
        CHECK(std::any_of(hits.begin(), hits.end(),
                          [&](const auto& hit) { return hit.id == "dexvm.receiver_query" && hit.count > 0; }));
    }
}

TEST_CASE("PackageManager resolves explicit components and matches local activity filters") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "fixture";
        f.context->activity_inventory_known = true;
        f.context->activity_components = {
            {.name = "fixture.Local",
             .intent_filters = {{.actions = {"fixture.OPEN"},
                                 .categories = {"android.intent.category.DEFAULT"},
                                 .has_data = true,
                                 .data = {{.mime_type = "image/*",
                                           .scheme = "content",
                                           .host = "fixture",
                                           .path_prefix = "/photos/"}}}}},
            {.name = "fixture.Disabled", .enabled = false, .intent_filters = {{.actions = {"fixture.DISABLED"}}}},
            {.name = "fixture.Launcher",
             .intent_filters = {{.actions = {"android.intent.action.MAIN"},
                                 .categories = {"android.intent.category.LAUNCHER"}}}},
            {.name = "fixture.Default",
             .intent_filters = {{.actions = {"fixture.DEFAULT"}, .categories = {"android.intent.category.DEFAULT"}}}}};
        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto intent = f.New("Landroid/content/Intent;");
        const auto intent_root = f.vm.ProtectReferences(std::array{intent});
        const auto query = [&](int flags = kMatchDefaultOnly) {
            return f.OnOutcome(manager, "queryIntentActivities", "(Landroid/content/Intent;I)Ljava/util/List;",
                               {VmValue::Ref(intent), VmValue::Int(flags)});
        };
        const auto unsupported = [&](const VmCallOutcome& outcome) {
            CHECK(outcome.exception_class == f.linker.ResolveDescriptor("Ljava/lang/UnsupportedOperationException;"));
        };
        const auto text = [&](const char* value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
        const auto ref_field = [&](VmObjectRef object, const char* name, const char* type) {
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(field);
            return VmObjectRef{
                static_cast<std::uint32_t>(f.model.InstanceSlots(object)[f.linker.Field(*field).slot].bits)};
        };
        const auto activity_names = [&](int flags) {
            const auto result = query(flags);
            const auto root = f.vm.ProtectReferences(std::array{result.value.ref});
            const int size = QueryListSize(f, result);
            std::vector<std::string> names;
            for (int i = 0; i < size; ++i) {
                const auto item = f.On(result.value.ref, "get", "(I)Ljava/lang/Object;", {VmValue::Int(i)}).ref;
                const auto info = ref_field(item, "activityInfo", "Landroid/content/pm/ActivityInfo;");
                names.emplace_back(f.vm.StringUtf8(ref_field(info, "name", "Ljava/lang/String;")));
            }
            return names;
        };
        CHECK(QueryListSize(f, query(0)) == 0);
        f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;", {text("fixture")});
        CHECK(activity_names(0) == std::vector<std::string>{"fixture.Default", "fixture.Launcher"});
        CHECK(activity_names(kMatchDefaultOnly) == std::vector<std::string>{"fixture.Default"});
        f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;", {text("external")});
        CHECK(QueryListSize(f, query(0)) == 0);
        f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;", {VmValue::Ref(VmObjectRef{})});
        f.On(intent, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;", {text("fixture.OPEN")});
        const auto uri = f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;",
                                  {text("content://fixture/photos/1")})
                             .ref;
        const auto uri_root = f.vm.ProtectReferences(std::array{uri});
        f.On(intent, "setDataAndType", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(uri), text("image/png")});
        REQUIRE(QueryListSize(f, query()) == 1);
        const auto resolved =
            f.On(manager, "resolveActivity", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
                 {VmValue::Ref(intent), VmValue::Int(kMatchDefaultOnly)})
                .ref;
        REQUIRE(resolved.IsValid());
        f.On(intent, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;", {text("fixture.MISSING")});
        CHECK(QueryListSize(f, query()) == 0);

        SetIntentComponent(f, intent, "fixture", "fixture.Local");
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query()), "fixture.Local");
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query(kMatchDefaultOnly | 1)), "fixture.Local");
        f.context->activity_inventory_known = false;
        unsupported(query());
        f.context->activity_inventory_known = true;
        SetIntentComponent(f, intent, "fixture", "fixture.Missing");
        CHECK(QueryListSize(f, query()) == 0);
        SetIntentComponent(f, intent, "fixture", "fixture.Disabled");
        CHECK(QueryListSize(f, query()) == 0);
        CheckExplicitResolveInfo(f, OnlyQueryResult(f, query(kMatchDefaultOnly | kGetDisabledComponents)),
                                 "fixture.Disabled");
        SetIntentComponent(f, intent, "external", "external.Activity");
        f.context->activity_inventory_known = false;
        const auto before = UnimplementedCount(f);
        CHECK(QueryListSize(f, query()) == 0);
        CHECK(UnimplementedCount(f) == before);
    }
}

TEST_CASE("DVM-195 getActivityInfo returns only the requested activity metadata") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "fixture";
        f.context->activity_inventory_known = true;
        f.context->application_meta_data.emplace("android.app.lib_name", std::string("application"));
        ogplay::loader::AndroidManifestActivityComponent component;
        component.name = "fixture.Native";
        component.meta_data.push_back({"android.app.lib_name", std::string("activity")});
        f.context->activity_components.push_back(component);
        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto name =
            f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                  {VmValue::Ref(f.vm.NewStringUtf8("fixture")), VmValue::Ref(f.vm.NewStringUtf8("fixture.Native"))});
        const auto root = f.vm.ProtectReferences(std::array{manager, name});
        const auto query = [&](int flags) {
            return f.OnOutcome(manager, "getActivityInfo",
                               "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;",
                               {VmValue::Ref(name), VmValue::Int(flags)});
        };
        const auto field = [&](VmObjectRef object, const char* name, const char* type) {
            const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(id.has_value());
            return VmObjectRef(
                static_cast<std::uint32_t>(f.model.InstanceSlots(object)[f.linker.Field(*id).slot].bits));
        };
        const auto plain = query(0);
        REQUIRE_FALSE(plain.exception.IsValid());
        CHECK_FALSE(field(plain.value.ref, "metaData", "Landroid/os/Bundle;").IsValid());
        const auto full = query(0x80);
        REQUIRE_FALSE(full.exception.IsValid());
        const auto metadata = field(full.value.ref, "metaData", "Landroid/os/Bundle;");
        const auto library = f.On(metadata, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                                  {VmValue::Ref(f.vm.NewStringUtf8("android.app.lib_name"))})
                                 .ref;
        CHECK(f.vm.StringUtf8(library) == "activity");
        const auto app = field(full.value.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        CHECK(f.vm.StringUtf8(field(app, "nativeLibraryDir", "Ljava/lang/String;")) == "/data/app-lib");
        component.launch_mode = 2;
        component.meta_data.front().value = std::string("last declaration");
        f.context->activity_components.push_back(component);
        const auto duplicate = query(0x80);
        REQUIRE_FALSE(duplicate.exception.IsValid());
        const auto duplicate_metadata = field(duplicate.value.ref, "metaData", "Landroid/os/Bundle;");
        CHECK(f.vm.StringUtf8(f.On(duplicate_metadata, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                                   {VmValue::Ref(f.vm.NewStringUtf8("android.app.lib_name"))})
                                  .ref) == "last declaration");
        const auto mode = f.linker.FindFieldRecursive(f.model.ObjectClass(duplicate.value.ref), "launchMode", "I");
        REQUIRE(mode.has_value());
        CHECK(f.model.InstanceSlots(duplicate.value.ref)[f.linker.Field(*mode).slot].bits == 2);
        const auto package_info =
            f.On(manager, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;",
                 {VmValue::Ref(f.vm.NewStringUtf8("fixture")), VmValue::Int(1)})
                .ref;
        const auto activities = field(package_info, "activities", "[Landroid/content/pm/ActivityInfo;");
        REQUIRE(f.model.ArrayLength(activities) == 2);
        CHECK(f.model.InstanceSlots(f.model.GetObjectElement(activities, 0))[f.linker.Field(*mode).slot].bits == 0);
        CHECK(f.model.InstanceSlots(f.model.GetObjectElement(activities, 1))[f.linker.Field(*mode).slot].bits == 2);
        CHECK_FALSE(query(1).exception.IsValid());
        f.context->activity_components.back().enabled = false;
        CHECK(query(0).exception.IsValid());
        CHECK_FALSE(query(0x200).exception.IsValid());
        auto alias = component;
        alias.kind = ogplay::loader::AndroidManifestComponentKind::activity_alias;
        alias.name = "fixture.Alias";
        alias.target_activity = component.name;
        alias.launch_mode = 1;  // Snapshot differs from the registered target.
        f.context->activity_components.push_back(alias);
        const auto alias_name =
            f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                  {VmValue::Ref(f.vm.NewStringUtf8("fixture")), VmValue::Ref(f.vm.NewStringUtf8("fixture.Alias"))});
        const auto alias_info =
            f.On(manager, "getActivityInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;",
                 {VmValue::Ref(alias_name), VmValue::Int(0)})
                .ref;
        CHECK(f.model.InstanceSlots(alias_info)[f.linker.Field(*mode).slot].bits == 1);
        f.context->activity_inventory_known = false;
        CHECK(query(0).exception.IsValid());
    }
}

TEST_CASE("DVM-263 ROM Application keeps component callbacks on the guest object") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto app = f.New("Landroid/app/Application;");
        const auto root = f.vm.ProtectReferences(std::array{app});
        CHECK(f.linker.Class(f.model.ObjectClass(app)).is_boot_dex);
        for (const auto method : {"registerComponentCallbacks", "unregisterComponentCallbacks"})
            REQUIRE_FALSE(f.OnOutcome(app, method, "(Landroid/content/ComponentCallbacks;)V", {VmValue::Ref(app)})
                              .exception.IsValid());
        CHECK(f.ledger.Unimplemented().empty());
    }
}

TEST_CASE("ROM ActivityThread initializes its application thread and instrumentation state") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "test.application";
        const auto thread = f.New("Landroid/app/ActivityThread;");
        const auto root = f.vm.ProtectReferences(std::array{thread});
        CHECK(f.linker.Class(f.model.ObjectClass(thread)).is_boot_dex);
        const auto app_thread =
            f.On(thread, "getApplicationThread", "()Landroid/app/ActivityThread$ApplicationThread;").ref;
        REQUIRE(app_thread.IsValid());
        CHECK(f.linker.IsAssignable(f.linker.ResolveDescriptor("Landroid/app/IApplicationThread;"),
                                    f.model.ObjectClass(app_thread)));
        const auto base = f.New("Landroid/content/Context;");
        const auto info = f.On(base, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;").ref;
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        const auto compat_type = f.linker.ResolveDescriptor("Landroid/content/res/CompatibilityInfo;");
        REQUIRE_FALSE(f.vm.EnsureClassInitialized(compat_type).exception.IsValid());
        const auto compat_field = f.linker.FindFieldRecursive(compat_type, "DEFAULT_COMPATIBILITY_INFO",
                                                              "Landroid/content/res/CompatibilityInfo;");
        REQUIRE(compat_field);
        const auto compat = VmObjectRef{f.linker.Class(compat_type).static_storage[f.linker.Field(*compat_field).slot]};
        const auto loaded = f.New("Landroid/app/LoadedApk;",
                                  "(Landroid/app/ActivityThread;Landroid/content/pm/ApplicationInfo;"
                                  "Landroid/content/res/CompatibilityInfo;Ljava/lang/ClassLoader;ZZ)V",
                                  {VmValue::Ref(thread), VmValue::Ref(info), VmValue::Ref(compat),
                                   VmValue::Ref(VmObjectRef{}), VmValue::Int(0), VmValue::Int(0)});
        const auto loaded_root = f.vm.ProtectReferences(std::array{loaded});
        const auto app_context =
            f.Static("Landroid/app/ContextImpl;", "createAppContext",
                     "(Landroid/app/ActivityThread;Landroid/app/LoadedApk;)Landroid/app/ContextImpl;",
                     {VmValue::Ref(thread), VmValue::Ref(loaded)})
                .ref;
        REQUIRE(app_context.IsValid());
        const auto app_root = f.vm.ProtectReferences(std::array{app_context});
        CHECK(f.vm.StringUtf8(f.On(app_context, "getPackageName", "()Ljava/lang/String;").ref) ==
              f.context->package_name);
        CHECK(f.On(app_context, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;").ref == info);
        const auto files = f.On(app_context, "getFilesDir", "()Ljava/io/File;").ref;
        CHECK(f.vm.StringUtf8(f.On(files, "getPath", "()Ljava/lang/String;").ref) ==
              "/data/data/" + f.context->package_name + "/files");
    }
}

TEST_CASE("ROM ActivityThread attaches to the local activity service and binds an APK") {
    int received = 0;
    int sticky_received = 0;
    int created = 0, started = 0, destroyed = 0, bound = 0, unbound = 0, connected = 0, disconnected = 0;
    int start_id = 0;
    std::vector<std::string_view> service_events;
    auto service_class = IntrinsicClassBuilder::Class("Ltest/RomService;", "Landroid/app/Service;");
    service_class.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    service_class.OverrideMethod("onCreate", "()V", [&](IntrinsicContext& call) {
        const auto slot = call.vm.Linker().FindVtableIndex(call.vm.Model().ObjectClass(call.receiver), "getBaseContext",
                                                           "()Landroid/content/Context;");
        REQUIRE(slot);
        const auto outcome =
            call.vm.Call(call.vm.Linker().Class(call.vm.Model().ObjectClass(call.receiver)).vtable[*slot],
                         std::array{VmValue::Ref(call.receiver)});
        REQUIRE_FALSE(outcome.exception.IsValid());
        CHECK(call.vm.Linker().Class(call.vm.Model().ObjectClass(outcome.value.ref)).descriptor ==
              "Landroid/app/ContextImpl;");
        service_events.push_back("onCreate");
        start_id = 0;
        ++created;
        return VmValue::Void();
    });
    service_class.OverrideMethod("onStartCommand", "(Landroid/content/Intent;II)I", [&](IntrinsicContext& call) {
        service_events.push_back("onStartCommand");
        CHECK(call.arguments[2].AsInt() == ++start_id);
        ++started;
        return VmValue::Int(2);
    });
    service_class.OverrideMethod("onDestroy", "()V", [&](IntrinsicContext&) {
        service_events.push_back("onDestroy");
        ++destroyed;
        return VmValue::Void();
    });
    service_class.OverrideMethod(
        "onBind", "(Landroid/content/Intent;)Landroid/os/IBinder;", [&](IntrinsicContext& call) {
            service_events.push_back("onBind");
            ++bound;
            const auto binder = call.vm.NewIntrinsicInstance("Landroid/os/Binder;");
            const auto root = call.vm.ProtectReferences(std::array{binder});
            const auto init = call.vm.Linker().FindDirectMethod(call.vm.Model().ObjectClass(binder), "<init>", "()V");
            REQUIRE(init);
            const auto result = call.vm.Call(*init, std::array{VmValue::Ref(binder)});
            REQUIRE_FALSE(result.exception.IsValid());
            return VmValue::Ref(binder);
        });
    service_class.OverrideMethod("onUnbind", "(Landroid/content/Intent;)Z", [&](IntrinsicContext&) {
        service_events.push_back("onUnbind");
        ++unbound;
        return VmValue::Int(0);
    });
    auto connection_class = IntrinsicClassBuilder::Class("Ltest/RomConnection;", "Ljava/lang/Object;",
                                                         {"Landroid/content/ServiceConnection;"});
    connection_class.VirtualMethod("onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V",
                                   [&](IntrinsicContext& call) {
                                       CHECK(call.arguments[1].ref.IsValid());
                                       ++connected;
                                       return VmValue::Void();
                                   });
    connection_class.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V",
                                   [&](IntrinsicContext&) {
                                       service_events.push_back("onServiceDisconnected");
                                       ++disconnected;
                                       return VmValue::Void();
                                   });
    auto receiver_class = IntrinsicClassBuilder::Class("Ltest/RomReceiver;", "Landroid/content/BroadcastReceiver;");
    receiver_class.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    receiver_class.VirtualMethod(
        "onReceive", "(Landroid/content/Context;Landroid/content/Intent;)V", [&](IntrinsicContext& call) {
            const auto type = call.vm.Model().ObjectClass(call.receiver);
            const auto method = call.vm.Linker().FindVtableIndex(type, "isInitialStickyBroadcast", "()Z");
            REQUIRE(method);
            const auto result =
                call.vm.Call(call.vm.Linker().Class(type).vtable[*method], std::array{VmValue::Ref(call.receiver)});
            REQUIRE_FALSE(result.exception.IsValid());
            if (result.value.AsInt()) ++sticky_received;
            ++received;
            return VmValue::Void();
        });
    int provider_creates = 0;
    auto provider_class = IntrinsicClassBuilder::Class("Ltest/RomProvider;", "Landroid/content/ContentProvider;");
    provider_class.Constructor("()V", [](IntrinsicContext& call) {
        const auto type = call.vm.Linker().ResolveDescriptor("Landroid/content/ContentProvider;");
        const auto init = call.vm.Linker().FindDirectMethod(type, "<init>", "()V");
        REQUIRE(init);
        const auto result = call.vm.Call(*init, std::array{VmValue::Ref(call.receiver)});
        if (result.exception.IsValid()) call.vm.SetPendingException(result.exception);
        return VmValue::Void();
    });
    provider_class.OverrideMethod("onCreate", "()Z", [&](IntrinsicContext& call) {
        const auto type = call.vm.Model().ObjectClass(call.receiver);
        const auto slot = call.vm.Linker().FindVtableIndex(type, "getContext", "()Landroid/content/Context;");
        REQUIRE(slot);
        const auto result =
            call.vm.Call(call.vm.Linker().Class(type).vtable[*slot], std::array{VmValue::Ref(call.receiver)});
        REQUIRE_FALSE(result.exception.IsValid());
        const auto app = result.value.ref;
        const auto app_root = call.vm.ProtectReferences(std::array{app});
        const auto base_slot = call.vm.Linker().FindVtableIndex(call.vm.Model().ObjectClass(app), "getBaseContext",
                                                                "()Landroid/content/Context;");
        REQUIRE(base_slot);
        const auto base = call.vm.Call(call.vm.Linker().Class(call.vm.Model().ObjectClass(app)).vtable[*base_slot],
                                       std::array{VmValue::Ref(app)});
        REQUIRE_FALSE(base.exception.IsValid());
        CHECK(call.vm.Linker().Class(call.vm.Model().ObjectClass(base.value.ref)).descriptor ==
              "Landroid/app/ContextImpl;");
        ++provider_creates;
        return VmValue::Int(1);
    });
    provider_class.OverrideMethod("getType", "(Landroid/net/Uri;)Ljava/lang/String;", [](IntrinsicContext& call) {
        return VmValue::Ref(call.vm.NewStringUtf8("vnd.android.cursor.item/vnd.test"));
    });
    AndroidValueVm f(InterpreterBackend::threaded,
                     {std::move(receiver_class).Build(), std::move(service_class).Build(),
                      std::move(provider_class).Build(), std::move(connection_class).Build()});
    f.context->package_name = "test.application";
    f.context->application_class_name = "android.app.Application";
    f.context->package_resource_path = "/data/app/test.application-1.apk";
    f.context->package_inventory_known = true;
    f.context->service_inventory_known = true;
    f.context->service_components = {{"test.RomService", true}};
    f.context->provider_components = {{.name = "test.RomProvider",
                                       .authority = "test.application.data;test.alias",
                                       .enabled = false,
                                       .grant_uri_permissions = true}};
    const auto local_pm =
        f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                 {VmValue::Ref(f.vm.NewStringUtf8("package"))})
            .ref;
    const auto local_pm_root = f.vm.ProtectReferences(std::array{local_pm});
    const auto provider_component = f.New(
        "Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
        {VmValue::Ref(f.vm.NewStringUtf8("test.application")), VmValue::Ref(f.vm.NewStringUtf8("test.RomProvider"))});
    f.On(local_pm, "setComponentEnabledSetting", "(Landroid/content/ComponentName;III)V",
         {VmValue::Ref(provider_component), VmValue::Int(1), VmValue::Int(1), VmValue::Int(0)});
    const auto thread = f.New("Landroid/app/ActivityThread;");
    const auto root = f.vm.ProtectReferences(std::array{thread});
    const auto attach = f.linker.FindDirectMethod(f.model.ObjectClass(thread), "attach", "(Z)V");
    REQUIRE(attach);
    const auto outcome = f.vm.Call(*attach, std::array{VmValue::Ref(thread), VmValue::Int(0)});
    REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message,
                    f.vm.DescribeThrowableCauses(outcome.exception));
    const auto error = ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context);
    REQUIRE_MESSAGE(!error.has_value(), error.value_or(""));
    const auto application =
        f.Static("Landroid/app/ActivityThread;", "currentApplication", "()Landroid/app/Application;").ref;
    REQUIRE(application.IsValid());
    CHECK(f.context->session->Process().VirtualProcesses().ApplicationName() == f.context->package_name);
    const auto manager = f.On(application, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                              {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                             .ref;
    const auto manager_root = f.vm.ProtectReferences(std::array{manager});
    const auto device = f.On(manager, "getDeviceConfigurationInfo", "()Landroid/content/pm/ConfigurationInfo;").ref;
    REQUIRE(device.IsValid());
    CHECK(f.vm.StringUtf8(f.On(device, "getGlEsVersion", "()Ljava/lang/String;").ref) == "2.0");
    const auto pm = f.On(application, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
    const auto info = f.On(pm, "resolveContentProvider", "(Ljava/lang/String;I)Landroid/content/pm/ProviderInfo;",
                           {VmValue::Ref(f.vm.NewStringUtf8("test.alias")), VmValue::Int(0)})
                          .ref;
    REQUIRE(info.IsValid());
    const auto grant_field = f.linker.FindFieldRecursive(f.model.ObjectClass(info), "grantUriPermissions", "Z");
    REQUIRE(grant_field);
    CHECK(f.model.InstanceSlots(info)[f.linker.Field(*grant_field).slot].bits == 1);
    CHECK(provider_creates == 1);
    REQUIRE(f.context->local_provider_holders.contains("test.application.data"));
    CHECK(f.context->local_provider_holders.at("test.application.data") ==
          f.context->local_provider_holders.at("test.alias"));
    const auto resolver = f.On(application, "getContentResolver", "()Landroid/content/ContentResolver;").ref;
    const auto resolver_root = f.vm.ProtectReferences(std::array{resolver});
    const auto uri = f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;",
                              {VmValue::Ref(f.vm.NewStringUtf8("content://test.alias/item"))})
                         .ref;
    const auto uri_root = f.vm.ProtectReferences(std::array{uri});
    CHECK(
        f.vm.StringUtf8(f.On(resolver, "getType", "(Landroid/net/Uri;)Ljava/lang/String;", {VmValue::Ref(uri)}).ref) ==
        "vnd.android.cursor.item/vnd.test");
    const auto receiver = f.vm.NewIntrinsicInstance("Ltest/RomReceiver;");
    const auto receiver_root = f.vm.ProtectReferences(std::array{receiver});
    const auto action = f.vm.NewStringUtf8("test.application.EVENT");
    const auto action_root = f.vm.ProtectReferences(std::array{action});
    const auto filter = f.New("Landroid/content/IntentFilter;", "(Ljava/lang/String;)V", {VmValue::Ref(action)});
    const auto filter_root = f.vm.ProtectReferences(std::array{filter});
    const auto intent = f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(action)});
    const auto intent_root = f.vm.ProtectReferences(std::array{intent});
    CHECK_FALSE(f.On(application, "registerReceiver",
                     "(Landroid/content/BroadcastReceiver;Landroid/content/IntentFilter;)Landroid/content/Intent;",
                     {VmValue::Ref(receiver), VmValue::Ref(filter)})
                    .ref.IsValid());
    f.On(application, "sendBroadcast", "(Landroid/content/Intent;)V", {VmValue::Ref(intent)});
    REQUIRE_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
    CHECK(received == 1);
    f.On(application, "unregisterReceiver", "(Landroid/content/BroadcastReceiver;)V", {VmValue::Ref(receiver)});
    f.On(application, "sendBroadcast", "(Landroid/content/Intent;)V", {VmValue::Ref(intent)});
    REQUIRE_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
    CHECK(received == 1);
    constexpr auto register_signature =
        "(Landroid/content/BroadcastReceiver;Landroid/content/IntentFilter;)Landroid/content/Intent;";
    const auto battery_filter = f.New("Landroid/content/IntentFilter;", "(Ljava/lang/String;)V",
                                      {VmValue::Ref(f.vm.NewStringUtf8("android.intent.action.BATTERY_CHANGED"))});
    const auto battery_root = f.vm.ProtectReferences(std::array{battery_filter});
    const auto battery = f.On(application, "registerReceiver", register_signature,
                              {VmValue::Ref(VmObjectRef{}), VmValue::Ref(battery_filter)})
                             .ref;
    REQUIRE(battery.IsValid());
    CHECK(f.On(battery, "getBooleanExtra", "(Ljava/lang/String;Z)Z",
               {VmValue::Ref(f.vm.NewStringUtf8("present")), VmValue::Int(1)})
              .AsInt() == 0);
    f.context->granted_permissions.insert("android.permission.BROADCAST_STICKY");
    f.On(application, "sendStickyBroadcast", "(Landroid/content/Intent;)V", {VmValue::Ref(intent)});
    CHECK(f.On(application, "registerReceiver", register_signature, {VmValue::Ref(receiver), VmValue::Ref(filter)})
              .ref.IsValid());
    REQUIRE_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
    CHECK(received == 2);
    CHECK(sticky_received == 1);
    f.On(application, "unregisterReceiver", "(Landroid/content/BroadcastReceiver;)V", {VmValue::Ref(receiver)});
    f.On(application, "removeStickyBroadcast", "(Landroid/content/Intent;)V", {VmValue::Ref(intent)});
    CHECK_FALSE(
        f.On(application, "registerReceiver", register_signature, {VmValue::Ref(VmObjectRef{}), VmValue::Ref(filter)})
            .ref.IsValid());
    f.context->receiver_inventory_known = true;
    f.context->receiver_components = {{.name = "test.RomReceiver", .enabled = false}};
    const auto manifest_receiver = f.New(
        "Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
        {VmValue::Ref(f.vm.NewStringUtf8("test.application")), VmValue::Ref(f.vm.NewStringUtf8("test.RomReceiver"))});
    const auto receiver_component_root = f.vm.ProtectReferences(std::array{manifest_receiver});
    CHECK_FALSE(f.On(local_pm, "getReceiverInfo",
                     "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
                     {VmValue::Ref(manifest_receiver), VmValue::Int(0), VmValue::Int(0)})
                    .ref.IsValid());
    f.On(pm, "setComponentEnabledSetting", "(Landroid/content/ComponentName;II)V",
         {VmValue::Ref(manifest_receiver), VmValue::Int(1), VmValue::Int(1)});
    CHECK(
        f.On(pm, "getComponentEnabledSetting", "(Landroid/content/ComponentName;)I", {VmValue::Ref(manifest_receiver)})
            .AsInt() == 1);
    CHECK(f.On(pm, "getReceiverInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;",
               {VmValue::Ref(manifest_receiver), VmValue::Int(0)})
              .ref.IsValid());
    const auto explicit_broadcast = f.New("Landroid/content/Intent;");
    const auto broadcast_root = f.vm.ProtectReferences(std::array{manifest_receiver, explicit_broadcast});
    f.On(explicit_broadcast, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;",
         {VmValue::Ref(manifest_receiver)});
    const auto receivers = f.On(pm, "queryBroadcastReceivers", "(Landroid/content/Intent;I)Ljava/util/List;",
                                {VmValue::Ref(explicit_broadcast), VmValue::Int(0)})
                               .ref;
    CHECK(f.On(receivers, "size", "()I").AsInt() == 1);
    constexpr auto pending_intent = "Landroid/app/PendingIntent;";
    constexpr auto create_pending = "(Landroid/content/Context;ILandroid/content/Intent;I)Landroid/app/PendingIntent;";
    const auto broadcast =
        f.Static(pending_intent, "getBroadcast", create_pending,
                 {VmValue::Ref(application), VmValue::Int(1), VmValue::Ref(explicit_broadcast), VmValue::Int(0)})
            .ref;
    f.On(broadcast, "send", "()V");
    REQUIRE(f.context->local_serial_broadcasts.size() == 1);
    const auto delivery_token = f.context->local_serial_broadcasts.front().waiting;
    REQUIRE(delivery_token.IsValid());
    CHECK(delivery_token !=
          f.On(thread, "getApplicationThread", "()Landroid/app/ActivityThread$ApplicationThread;").ref);
    const auto broadcast_error = ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context);
    REQUIRE_MESSAGE(!broadcast_error.has_value(), broadcast_error.value_or(""));
    CHECK(received == 3);
    CHECK(f.context->local_serial_broadcasts.empty());
    const auto component = f.New(
        "Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
        {VmValue::Ref(f.vm.NewStringUtf8("test.application")), VmValue::Ref(f.vm.NewStringUtf8("test.RomService"))});
    const auto component_root = f.vm.ProtectReferences(std::array{component});
    const auto request = f.New("Landroid/content/Intent;");
    const auto request_root = f.vm.ProtectReferences(std::array{request});
    f.On(request, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;",
         {VmValue::Ref(component)});
    const auto start_service = [&] {
        REQUIRE(f.On(application, "startService", "(Landroid/content/Intent;)Landroid/content/ComponentName;",
                     {VmValue::Ref(request)})
                    .ref.IsValid());
    };
    const auto stop_service = [&] {
        REQUIRE(f.On(application, "stopService", "(Landroid/content/Intent;)Z", {VmValue::Ref(request)}).AsInt() == 1);
    };
    const auto bind_service = [&](VmObjectRef connection, int flags) {
        REQUIRE(f.On(application, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                     {VmValue::Ref(request), VmValue::Ref(connection), VmValue::Int(flags)})
                    .AsInt() == 1);
    };
    const auto unbind_service = [&](VmObjectRef connection) {
        f.On(application, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
    };
    const auto dispatch_service_messages = [&] {
        const auto error = ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context);
        REQUIRE_MESSAGE(!error.has_value(), error.value_or(""));
    };
    constexpr int bind_auto_create = 1;
    constexpr int bind_debug_unbind = 2;
    const auto connection = f.vm.NewIntrinsicInstance("Ltest/RomConnection;");
    const auto connection_root = f.vm.ProtectReferences(std::array{connection});
    const auto observer = f.vm.NewIntrinsicInstance("Ltest/RomConnection;");
    const auto observer_root = f.vm.ProtectReferences(std::array{observer});

    f.On(pm, "setComponentEnabledSetting", "(Landroid/content/ComponentName;II)V",
         {VmValue::Ref(component), VmValue::Int(2), VmValue::Int(1)});
    CHECK_FALSE(f.On(pm, "resolveService", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
                     {VmValue::Ref(request), VmValue::Int(0)})
                    .ref.IsValid());
    CHECK_FALSE(f.On(application, "startService", "(Landroid/content/Intent;)Landroid/content/ComponentName;",
                     {VmValue::Ref(request)})
                    .ref.IsValid());
    CHECK_FALSE(f.On(application, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                     {VmValue::Ref(request), VmValue::Ref(observer), VmValue::Int(1)})
                    .AsInt());
    unbind_service(observer);
    f.On(pm, "setComponentEnabledSetting", "(Landroid/content/ComponentName;II)V",
         {VmValue::Ref(component), VmValue::Int(0), VmValue::Int(1)});
    CHECK(f.On(pm, "resolveService", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
               {VmValue::Ref(request), VmValue::Int(0)})
              .ref.IsValid());
    bind_service(observer, bind_debug_unbind);
    dispatch_service_messages();
    REQUIRE(f.context->rom_services.size() == 1);
    CHECK_FALSE(f.context->rom_services.begin()->second.token.IsValid());
    CHECK(service_events.empty());
    CHECK(connected == 0);
    unbind_service(observer);
    dispatch_service_messages();
    CHECK(f.context->rom_services.empty());
    CHECK(service_events.empty());
    CHECK(connected == 0);

    start_service();
    start_service();
    const auto pending_service =
        f.Static(pending_intent, "getService", create_pending,
                 {VmValue::Ref(application), VmValue::Int(2), VmValue::Ref(request), VmValue::Int(0)})
            .ref;
    f.On(pending_service, "send", "()V");
    dispatch_service_messages();
    CHECK(created == 1);
    CHECK(started == 3);
    bind_service(connection, bind_auto_create);
    dispatch_service_messages();
    CHECK(bound == 1);
    CHECK(connected == 1);
    bind_service(observer, bind_debug_unbind);
    dispatch_service_messages();
    CHECK(bound == 1);
    CHECK(connected == 2);
    stop_service();
    dispatch_service_messages();
    CHECK(destroyed == 0);
    unbind_service(connection);
    dispatch_service_messages();
    CHECK(unbound == 1);
    CHECK(destroyed == 1);
    CHECK(disconnected == 1);
    CHECK(f.context->rom_services.empty());
    unbind_service(observer);

    service_events.clear();
    bind_service(observer, 0);
    start_service();
    dispatch_service_messages();
    CHECK(service_events == std::vector<std::string_view>{"onCreate", "onBind", "onStartCommand"});
    CHECK(connected == 3);

    service_events.clear();
    stop_service();
    dispatch_service_messages();
    CHECK(service_events == std::vector<std::string_view>{"onServiceDisconnected", "onUnbind", "onDestroy"});
    CHECK(disconnected == 2);
    CHECK(f.context->rom_services.empty());
    unbind_service(observer);
}

TEST_CASE("ROM ActivityThread resolves implicit local services") {
    int started = 0, bound = 0, connected = 0;
    auto service = IntrinsicClassBuilder::Class("Ltest/ImplicitService;", "Landroid/app/Service;");
    service.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    const auto check_original_intent = [](IntrinsicContext& call) {
        const auto intent = call.arguments[0].ref;
        CHECK_FALSE(
            android_intrinsics::CallAndroidMethod(call.vm, intent, "getComponent", "()Landroid/content/ComponentName;")
                .ref.IsValid());
        CHECK(call.vm.StringUtf8(
                  android_intrinsics::CallAndroidMethod(call.vm, intent, "getAction", "()Ljava/lang/String;").ref) ==
              "test.SERVICE");
    };
    service.OverrideMethod("onStartCommand", "(Landroid/content/Intent;II)I", [&](IntrinsicContext& call) {
        check_original_intent(call);
        ++started;
        return VmValue::Int(2);
    });
    service.OverrideMethod("onBind", "(Landroid/content/Intent;)Landroid/os/IBinder;", [&](IntrinsicContext& call) {
        check_original_intent(call);
        ++bound;
        return VmValue::Ref(android_intrinsics::NewPlatformObject(call.vm, "Landroid/os/Binder;", "()V", {}));
    });
    auto connection_class = IntrinsicClassBuilder::Class("Ltest/ImplicitConnection;", "Ljava/lang/Object;",
                                                         {"Landroid/content/ServiceConnection;"});
    connection_class.VirtualMethod(
        "onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V", [&](IntrinsicContext& call) {
            const auto name = android_intrinsics::CallAndroidMethod(call.vm, call.arguments[0].ref, "flattenToString",
                                                                    "()Ljava/lang/String;")
                                  .ref;
            CHECK(call.vm.StringUtf8(name) == "test.application/test.ImplicitService");
            CHECK(call.arguments[1].ref.IsValid());
            ++connected;
            return VmValue::Void();
        });
    connection_class.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V",
                                   [](IntrinsicContext&) { return VmValue::Void(); });
    AndroidValueVm f(InterpreterBackend::threaded, {std::move(service).Build(), std::move(connection_class).Build()});
    f.context->package_name = "test.application";
    f.context->application_class_name = "android.app.Application";
    f.context->package_resource_path = "/data/app/test.application-1.apk";
    f.context->package_inventory_known = true;
    f.context->service_inventory_known = true;
    f.context->service_components = {
        {.name = "test.ImplicitService", .intent_filters = {{.actions = {"test.SERVICE"}}}}};
    const auto thread = f.New("Landroid/app/ActivityThread;");
    const auto thread_root = f.vm.ProtectReferences(std::array{thread});
    const auto attach = f.linker.FindDirectMethod(f.model.ObjectClass(thread), "attach", "(Z)V");
    REQUIRE(attach);
    const auto outcome = f.vm.Call(*attach, std::array{VmValue::Ref(thread), VmValue::Int(0)});
    REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message,
                    f.vm.DescribeThrowableCauses(outcome.exception));
    const auto dispatch = [&] {
        const auto error = DispatchFixtureMessages(f.vm, *f.context);
        REQUIRE_MESSAGE(!error.has_value(), error.value_or(""));
    };
    dispatch();
    const auto application =
        f.Static("Landroid/app/ActivityThread;", "currentApplication", "()Landroid/app/Application;").ref;
    const auto intent =
        f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("test.SERVICE"))});
    const auto roots = f.vm.ProtectReferences(std::array{application, intent});
    SUBCASE("implicit start dispatches onStartCommand and stop resolves the same component") {
        const auto component = f.On(application, "startService",
                                    "(Landroid/content/Intent;)Landroid/content/ComponentName;", {VmValue::Ref(intent)})
                                   .ref;
        REQUIRE(component.IsValid());
        CHECK(f.vm.StringUtf8(f.On(component, "flattenToString", "()Ljava/lang/String;").ref) ==
              "test.application/test.ImplicitService");
        dispatch();
        CHECK(started == 1);
        CHECK(f.On(application, "stopService", "(Landroid/content/Intent;)Z", {VmValue::Ref(intent)}).AsInt() == 1);
        dispatch();
        CHECK(f.context->rom_services.empty());
    }
    SUBCASE("implicit start refuses a secondary process and records the rejection") {
        f.context->service_components.front().process_name = "test.application:clservice";
        CHECK_FALSE(f.On(application, "startService", "(Landroid/content/Intent;)Landroid/content/ComponentName;",
                         {VmValue::Ref(intent)})
                        .ref.IsValid());
        dispatch();
        CHECK(started == 0);
        CHECK(f.context->rom_services.empty());
        CHECK(std::ranges::any_of(f.ledger.Unimplemented(), [](const auto& hit) {
            return hit.id == "dexvm.service_resolution" && hit.count == 1;
        }));
    }
    SUBCASE("implicit bind preserves the component for pending and auto-create connections") {
        const auto connection = f.vm.NewIntrinsicInstance("Ltest/ImplicitConnection;");
        const auto connection_root = f.vm.ProtectReferences(std::array{connection});
        for (const int flags : {0, 1}) {
            CHECK(f.On(application, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                       {VmValue::Ref(intent), VmValue::Ref(connection), VmValue::Int(flags)})
                      .AsInt() == 1);
            dispatch();
        }
        CHECK(bound == 1);
        CHECK(connected == 1);
        f.On(application, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
        dispatch();
        CHECK(f.context->rom_services.empty());
    }
    CHECK_FALSE(f.On(intent, "getComponent", "()Landroid/content/ComponentName;").ref.IsValid());
}

TEST_CASE("Google Play billing services resolve bind and answer a signed-in store through Parcel") {
    constexpr auto transact = "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        VmObjectRef delivered;
        int connected = 0;
        std::string component_name;
        auto declaration = IntrinsicClassBuilder::Class("Ltest/BillingConnection;", "Ljava/lang/Object;",
                                                        {"Landroid/content/ServiceConnection;"});
        declaration.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        declaration.VirtualMethod("onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V",
                                  [&](IntrinsicContext& call) {
                                      delivered = call.arguments[1].ref;
                                      ++connected;
                                      component_name = call.vm.StringUtf8(
                                          ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                              call.vm, call.arguments[0].ref, "getClassName", "()Ljava/lang/String;")
                                              .ref);
                                      return VmValue::Void();
                                  });
        declaration.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V",
                                  [](IntrinsicContext&) { return VmValue::Void(); });
        AndroidValueVm f(backend, {std::move(declaration).Build()});
        f.context->service_inventory_known = true;
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto connection = f.New("Ltest/BillingConnection;");
        const auto connection_root = f.vm.ProtectReferences(std::array{connection});
        const auto second = f.New("Ltest/BillingConnection;");
        const auto second_root = f.vm.ProtectReferences(std::array{second});
        const auto bind = [&](VmObjectRef intent, VmObjectRef conn) {
            return f
                .On(base, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                    {VmValue::Ref(intent), VmValue::Ref(conn), VmValue::Int(1)})
                .AsInt();
        };
        const auto unbind = [&](VmObjectRef conn) {
            f.On(base, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(conn)});
        };
        const auto drain = [&] {
            const auto error = DispatchFixtureMessages(f.vm, *f.context);
            REQUIRE_MESSAGE(!error, error.value_or(""));
        };
        for (const bool legacy : {false, true}) {
            const auto name = legacy ? "com.android.vending.billing.MarketBillingService"
                                     : "com.android.vending.billing.InAppBillingService";
            const auto action = std::string(name) + ".BIND";
            const auto descriptor = legacy ? "com.android.vending.billing.IMarketBillingService"
                                           : "com.android.vending.billing.IInAppBillingService";
            const auto intent =
                f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(action))});
            const auto intent_root = f.vm.ProtectReferences(std::array{intent});
            const auto query = [&] {
                return f
                    .On(manager, "queryIntentServices", "(Landroid/content/Intent;I)Ljava/util/List;",
                        {VmValue::Ref(intent), VmValue::Int(0)})
                    .ref;
            };
            f.context->google_play = false;
            CHECK(f.On(query(), "size", "()I").AsInt() == 0);
            CHECK(bind(intent, connection) == 0);
            unbind(connection);
            f.context->google_play = true;
            const auto list = query();
            const auto list_root = f.vm.ProtectReferences(std::array{list});
            REQUIRE(f.On(list, "size", "()I").AsInt() == 1);
            const auto result = f.On(list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
            const auto result_root = f.vm.ProtectReferences(std::array{result});
            const auto service_field = f.linker.FindFieldRecursive(f.model.ObjectClass(result), "serviceInfo",
                                                                   "Landroid/content/pm/ServiceInfo;");
            REQUIRE(service_field);
            const auto info = VmObjectRef{f.model.InstanceSlots(result)[f.linker.Field(*service_field).slot].bits};
            for (const auto& [field, expected] :
                 {std::pair{"name", name}, std::pair{"packageName", "com.android.vending"}}) {
                const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(info), field, "Ljava/lang/String;");
                REQUIRE(id);
                CHECK(f.vm.StringUtf8(VmObjectRef{f.model.InstanceSlots(info)[f.linker.Field(*id).slot].bits}) ==
                      expected);
            }
            REQUIRE(f.On(manager, "resolveService", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
                         {VmValue::Ref(intent), VmValue::Int(0)})
                        .ref.IsValid());
            const auto previous = connected;
            REQUIRE(bind(intent, connection) == 1);
            REQUIRE(bind(intent, connection) == 1);
            drain();
            CHECK(connected == previous + 1);
            CHECK(component_name == name);
            const auto binder = delivered;
            REQUIRE(binder.IsValid());
            // An explicit binding shares the component's Binder with the implicit binding.
            const auto package = f.vm.NewStringUtf8("com.android.vending");
            const auto package_root = f.vm.ProtectReferences(std::array{package});
            const auto class_name = f.vm.NewStringUtf8(name);
            f.On(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
                 {VmValue::Ref(package), VmValue::Ref(class_name)});
            REQUIRE(bind(intent, second) == 1);
            drain();
            CHECK(delivered == binder);
            static_cast<void>(f.vm.CollectGarbage("play-billing-bound"));
            CHECK(f.vm.MarkReachable().IsMarked(binder));
            f.context->package_name = "org.example.game";
            const auto string_arg = [&](const char* text) { return VmValue::Ref(f.vm.NewStringUtf8(text)); };
            // Sends one transaction and returns the reply Bundle (or null for an int reply in *code).
            const auto call_billing = [&](int transaction, const std::function<void(VmObjectRef)>& write,
                                          int* code) -> VmObjectRef {
                const auto data = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
                const auto data_root = f.vm.ProtectReferences(std::array{data});
                const auto reply = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
                const auto reply_root = f.vm.ProtectReferences(std::array{reply});
                f.On(data, "writeInterfaceToken", "(Ljava/lang/String;)V", {string_arg(descriptor)});
                write(data);
                f.On(data, "setDataPosition", "(I)V", {VmValue::Int(0)});
                REQUIRE(f.On(binder, "transact", transact,
                             {VmValue::Int(transaction), VmValue::Ref(data), VmValue::Ref(reply), VmValue::Int(0)})
                            .AsInt() == 1);
                f.On(reply, "setDataPosition", "(I)V", {VmValue::Int(0)});
                f.On(reply, "readException", "()V");
                VmObjectRef bundle;
                if (code != nullptr)
                    *code = f.On(reply, "readInt", "()I").AsInt();
                else {
                    REQUIRE(f.On(reply, "readInt", "()I").AsInt() == 1);
                    bundle = f.New("Landroid/os/Bundle;", "(Landroid/os/Parcel;)V", {VmValue::Ref(reply)});
                }
                f.On(data, "recycle", "()V");
                f.On(reply, "recycle", "()V");
                return bundle;
            };
            const auto response_code = [&](VmObjectRef bundle) {
                return f.On(bundle, "getInt", "(Ljava/lang/String;)I", {string_arg("RESPONSE_CODE")}).AsInt();
            };
            // IAB v3 arguments: apiVersion, packageName, then per method strings (and the SKU Bundle).
            const auto v3 = [&](int api, const char* package, std::vector<const char*> strings, bool sku_bundle) {
                return [=, &f](VmObjectRef data) {
                    f.On(data, "writeInt", "(I)V", {VmValue::Int(api)});
                    f.On(data, "writeString", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(package))});
                    for (const auto* text : strings)
                        f.On(data, "writeString", "(Ljava/lang/String;)V",
                             {VmValue::Ref(text ? f.vm.NewStringUtf8(text) : VmObjectRef{})});
                    if (sku_bundle) f.On(data, "writeInt", "(I)V", {VmValue::Int(0)});
                };
            };
            const auto v2 = [&](const char* request, const char* package) {
                return [=, &f](VmObjectRef data) {
                    const auto bundle = f.New("Landroid/os/Bundle;");
                    const auto root = f.vm.ProtectReferences(std::array{bundle});
                    for (const auto& [key, value] :
                         {std::pair{"BILLING_REQUEST", request}, std::pair{"PACKAGE_NAME", package},
                          std::pair{"ITEM_ID", "fixture.sku"}})
                        f.On(bundle, "putString", "(Ljava/lang/String;Ljava/lang/String;)V",
                             {VmValue::Ref(f.vm.NewStringUtf8(key)), VmValue::Ref(f.vm.NewStringUtf8(value))});
                    f.On(bundle, "putInt", "(Ljava/lang/String;I)V",
                         {VmValue::Ref(f.vm.NewStringUtf8("API_VERSION")), VmValue::Int(2)});
                    f.On(data, "writeInt", "(I)V", {VmValue::Int(1)});
                    f.On(bundle, "writeToParcel", "(Landroid/os/Parcel;I)V", {VmValue::Ref(data), VmValue::Int(0)});
                };
            };
            const auto list_size = [&](VmObjectRef bundle, const char* key) {
                const auto list =
                    f.On(bundle, "getStringArrayList", "(Ljava/lang/String;)Ljava/util/ArrayList;", {string_arg(key)})
                        .ref;
                return list.IsValid() ? f.On(list, "size", "()I").AsInt() : -1;
            };
            const auto check_play_activity = [&](VmObjectRef bundle, const char* key) {
                const auto pending =
                    f.On(bundle, "getParcelable", "(Ljava/lang/String;)Landroid/os/Parcelable;", {string_arg(key)}).ref;
                REQUIRE(pending.IsValid());
                const auto root = f.vm.ProtectReferences(std::array{pending});
                CHECK(f.vm.StringUtf8(f.On(pending, "getTargetPackage", "()Ljava/lang/String;").ref) ==
                      "com.android.vending");
                CHECK(f.On(pending, "isActivity", "()Z").AsInt() == 1);
            };

            // Per-title fallback: every request is refused with BILLING_UNAVAILABLE.
            f.context->play_billing_available = false;
            if (legacy) {
                const auto bundle = call_billing(1, v2("CHECK_BILLING_SUPPORTED", "org.example.game"), nullptr);
                const auto root = f.vm.ProtectReferences(std::array{bundle});
                CHECK(f.On(bundle, "size", "()I").AsInt() == 1);
                CHECK(response_code(bundle) == 3);
            } else {
                int code = -1;
                static_cast<void>(call_billing(1, v3(3, "org.example.game", {"inapp"}, false), &code));
                CHECK(code == 3);
                const auto bundle = call_billing(4, v3(3, "org.example.game", {"inapp", nullptr}, false), nullptr);
                const auto root = f.vm.ProtectReferences(std::array{bundle});
                CHECK(f.On(bundle, "size", "()I").AsInt() == 1);
                CHECK(response_code(bundle) == 3);
            }

            // Default: a working store with nothing owned, an empty catalogue and a purchase screen.
            f.context->play_billing_available = true;
            if (legacy) {
                const auto bundle1 = call_billing(1, v2("CHECK_BILLING_SUPPORTED", "org.example.game"), nullptr);
                const auto bundle1_root = f.vm.ProtectReferences(std::array{bundle1});
                CHECK(response_code(bundle1) == 0);
                CHECK(f.On(bundle1, "containsKey", "(Ljava/lang/String;)Z", {string_arg("REQUEST_ID")}).AsInt() == 0);
                const auto bundle2 = call_billing(1, v2("RESTORE_TRANSACTIONS", "org.example.game"), nullptr);
                const auto bundle2_root = f.vm.ProtectReferences(std::array{bundle2});
                CHECK(response_code(bundle2) == 0);
                const auto restore_id =
                    f.On(bundle2, "getLong", "(Ljava/lang/String;)J", {string_arg("REQUEST_ID")}).AsLong();
                CHECK(restore_id > 0);
                const auto bundle3 = call_billing(1, v2("REQUEST_PURCHASE", "org.example.game"), nullptr);
                const auto bundle3_root = f.vm.ProtectReferences(std::array{bundle3});
                CHECK(response_code(bundle3) == 0);
                CHECK(f.On(bundle3, "getLong", "(Ljava/lang/String;)J", {string_arg("REQUEST_ID")}).AsLong() ==
                      restore_id + 1);
                check_play_activity(bundle3, "PURCHASE_INTENT");
                const auto bundle4 = call_billing(1, v2("REQUEST_PURCHASE", "other.package"), nullptr);
                const auto bundle4_root = f.vm.ProtectReferences(std::array{bundle4});
                CHECK(response_code(bundle4) == 5);
                const auto bundle5 = call_billing(1, v2("UNKNOWN_REQUEST", "org.example.game"), nullptr);
                const auto bundle5_root = f.vm.ProtectReferences(std::array{bundle5});
                CHECK(response_code(bundle5) == 5);
            } else {
                int code = -1;
                static_cast<void>(call_billing(1, v3(3, "org.example.game", {"inapp"}, false), &code));
                CHECK(code == 0);
                static_cast<void>(call_billing(1, v3(3, "org.example.game", {"subs"}, false), &code));
                CHECK(code == 0);
                static_cast<void>(call_billing(1, v3(5, "org.example.game", {"inapp"}, false), &code));
                CHECK(code == 3);
                static_cast<void>(call_billing(1, v3(3, "other.package", {"inapp"}, false), &code));
                CHECK(code == 5);
                static_cast<void>(call_billing(5, v3(3, "org.example.game", {"token"}, false), &code));
                CHECK(code == 8);
                // A missing SKU Bundle is an invalid request.
                const auto bundle6 = call_billing(2, v3(3, "org.example.game", {"inapp"}, true), nullptr);
                const auto bundle6_root = f.vm.ProtectReferences(std::array{bundle6});
                CHECK(response_code(bundle6) == 5);
                CHECK(list_size(bundle6, "DETAILS_LIST") == -1);
                // Every requested product is described once, in request order, with the fields and JSON types
                // client libraries read; a SKU described as inapp is not a subscription as well.
                const auto details = [&](const char* type, const std::vector<const char*>& skus) {
                    const auto reply = call_billing(
                        2,
                        [&](VmObjectRef data) {
                            v3(3, "org.example.game", {type}, false)(data);
                            const auto list = f.New("Ljava/util/ArrayList;");
                            const auto request = f.New("Landroid/os/Bundle;");
                            const auto roots = f.vm.ProtectReferences(std::array{list, request});
                            for (const auto* sku : skus)
                                f.On(list, "add", "(Ljava/lang/Object;)Z", {string_arg(sku)});
                            f.On(request, "putStringArrayList", "(Ljava/lang/String;Ljava/util/ArrayList;)V",
                                 {string_arg("ITEM_ID_LIST"), VmValue::Ref(list)});
                            f.On(data, "writeInt", "(I)V", {VmValue::Int(1)});
                            f.On(request, "writeToParcel", "(Landroid/os/Parcel;I)V",
                                 {VmValue::Ref(data), VmValue::Int(0)});
                        },
                        nullptr);
                    const auto reply_root = f.vm.ProtectReferences(std::array{reply});
                    CHECK(response_code(reply) == (skus.empty() ? 5 : 0));
                    std::vector<std::string> ids;
                    const auto count = list_size(reply, "DETAILS_LIST");
                    if (count < 0) return ids;
                    const auto list = f.On(reply, "getStringArrayList", "(Ljava/lang/String;)Ljava/util/ArrayList;",
                                           {string_arg("DETAILS_LIST")})
                                          .ref;
                    const auto list_root = f.vm.ProtectReferences(std::array{list});
                    for (int index = 0; index < count; ++index) {
                        const auto text = f.On(list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(index)}).ref;
                        const auto json = f.New("Lorg/json/JSONObject;", "(Ljava/lang/String;)V", {VmValue::Ref(text)});
                        const auto json_root = f.vm.ProtectReferences(std::array{json});
                        const auto field = [&](const char* key) {
                            return f.vm.StringUtf8(
                                f.On(json, "getString", "(Ljava/lang/String;)Ljava/lang/String;", {string_arg(key)})
                                    .ref);
                        };
                        CHECK(field("type") == type);
                        CHECK(field("price") == "$0.99");
                        CHECK(field("price_currency_code") == "USD");
                        CHECK(f.On(json, "getLong", "(Ljava/lang/String;)J", {string_arg("price_amount_micros")})
                                  .AsLong() == 990000);
                        CHECK_FALSE(field("title").empty());
                        CHECK_FALSE(field("description").empty());
                        CHECK(f.On(json, "has", "(Ljava/lang/String;)Z", {string_arg("subscriptionPeriod")}).AsInt() ==
                              (std::string(type) == "subs" ? 1 : 0));
                        ids.push_back(field("productId"));
                    }
                    return ids;
                };
                using Ids = std::vector<std::string>;
                CHECK(details("inapp", {"coins.b", "coins.a", "coins.b", "odd\"\\\n"}) ==
                      Ids{"coins.b", "coins.a", "odd\"\\\n"});
                CHECK(details("subs", {"coins.a", "vip.month", "coins.b"}) == Ids{"vip.month"});
                CHECK(details("inapp", {"coins.a"}) == Ids{"coins.a"});
                CHECK(details("inapp", {}).empty());
                const auto bundle7 = call_billing(4, v3(3, "org.example.game", {"inapp", nullptr}, false), nullptr);
                const auto bundle7_root = f.vm.ProtectReferences(std::array{bundle7});
                CHECK(response_code(bundle7) == 0);
                for (const auto* key :
                     {"INAPP_PURCHASE_ITEM_LIST", "INAPP_PURCHASE_DATA_LIST", "INAPP_DATA_SIGNATURE_LIST"})
                    CHECK(list_size(bundle7, key) == 0);
                const auto bundle8 =
                    call_billing(3, v3(3, "org.example.game", {"fixture.sku", "inapp", "payload"}, false), nullptr);
                const auto bundle8_root = f.vm.ProtectReferences(std::array{bundle8});
                CHECK(response_code(bundle8) == 0);
                check_play_activity(bundle8, "BUY_INTENT");
            }
            unbind(connection);
            REQUIRE(f.context->google_play_bindings.size() == 1);
            unbind(second);
            CHECK(f.context->google_play_bindings.empty());
            f.context->google_play = false;
            CHECK(bind(intent, connection) == 0);
            unbind(connection);
        }
    }
}

TEST_CASE("Google Play advertising ID resolves binds and answers ROM Parcel transactions") {
    constexpr auto descriptor = "com.google.android.gms.ads.identifier.internal.IAdvertisingIdService";
    constexpr auto service_name = "com.google.android.gms.ads.identifier.service.AdvertisingIdService";
    constexpr auto package_name = "com.google.android.gms";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        VmObjectRef delivered;
        std::string connected_package, connected_class;
        auto declaration = IntrinsicClassBuilder::Class("Ltest/AdvertisingIdConnection;", "Ljava/lang/Object;",
                                                        {"Landroid/content/ServiceConnection;"});
        declaration.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        declaration.VirtualMethod(
            "onServiceConnected", "(Landroid/content/ComponentName;Landroid/os/IBinder;)V",
            [&](IntrinsicContext& call) {
                delivered = call.arguments[1].ref;
                for (const auto& [method, target] :
                     {std::pair{"getPackageName", &connected_package}, std::pair{"getClassName", &connected_class}})
                    *target = call.vm.StringUtf8(ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                                     call.vm, call.arguments[0].ref, method, "()Ljava/lang/String;")
                                                     .ref);
                return VmValue::Void();
            });
        declaration.VirtualMethod("onServiceDisconnected", "(Landroid/content/ComponentName;)V",
                                  [](IntrinsicContext&) { return VmValue::Void(); });
        AndroidValueVm f(backend, {std::move(declaration).Build()});
        f.context->service_inventory_known = true;
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto connection = f.New("Ltest/AdvertisingIdConnection;");
        const auto connection_root = f.vm.ProtectReferences(std::array{connection});
        const auto intent =
            f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                  {VmValue::Ref(f.vm.NewStringUtf8("com.google.android.gms.ads.identifier.service.START"))});
        const auto intent_root = f.vm.ProtectReferences(std::array{intent});
        f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8(package_name))});
        const auto bind = [&] {
            return f
                .On(base, "bindService", "(Landroid/content/Intent;Landroid/content/ServiceConnection;I)Z",
                    {VmValue::Ref(intent), VmValue::Ref(connection), VmValue::Int(1)})
                .AsInt();
        };
        const auto query_size = [&] {
            const auto list = f.On(manager, "queryIntentServices", "(Landroid/content/Intent;I)Ljava/util/List;",
                                   {VmValue::Ref(intent), VmValue::Int(0)})
                                  .ref;
            return f.On(list, "size", "()I").AsInt();
        };
        const auto resolve = [&] {
            return f
                .On(manager, "resolveService", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
                    {VmValue::Ref(intent), VmValue::Int(0)})
                .ref;
        };
        f.context->google_play = false;
        CHECK(query_size() == 0);
        CHECK_FALSE(resolve().IsValid());
        CHECK(bind() == 0);
        f.context->google_play = true;
        CHECK(query_size() == 1);
        const auto resolved = resolve();
        REQUIRE(resolved.IsValid());
        const auto resolved_root = f.vm.ProtectReferences(std::array{resolved});
        const auto field = [&](VmObjectRef object, const char* name, const char* type) {
            const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(id);
            return f.model.InstanceSlots(object)[f.linker.Field(*id).slot].bits;
        };
        const auto info = VmObjectRef{field(resolved, "serviceInfo", "Landroid/content/pm/ServiceInfo;")};
        CHECK(f.vm.StringUtf8(VmObjectRef{field(info, "packageName", "Ljava/lang/String;")}) == package_name);
        CHECK(f.vm.StringUtf8(VmObjectRef{field(info, "name", "Ljava/lang/String;")}) == service_name);
        REQUIRE(bind() == 1);
        const auto error = DispatchFixtureMessages(f.vm, *f.context);
        REQUIRE_MESSAGE(!error, error.value_or(""));
        REQUIRE(delivered.IsValid());
        CHECK(connected_package == package_name);
        CHECK(connected_class == service_name);
        CHECK_FALSE(f.On(delivered, "queryLocalInterface", "(Ljava/lang/String;)Landroid/os/IInterface;",
                         {VmValue::Ref(f.vm.NewStringUtf8(descriptor))})
                        .ref.IsValid());
        for (const int transaction : {1, 2, 6, 42, 0x5f4e5446}) {
            const auto data = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
            const auto data_root = f.vm.ProtectReferences(std::array{data});
            const auto reply = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
            const auto reply_root = f.vm.ProtectReferences(std::array{reply});
            f.On(data, "writeInterfaceToken", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8(descriptor))});
            if (transaction == 2) f.On(data, "writeInt", "(I)V", {VmValue::Int(1)});
            const auto result =
                f.On(delivered, "transact", "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z",
                     {VmValue::Int(transaction), VmValue::Ref(data), VmValue::Ref(reply), VmValue::Int(0)});
            CHECK(result.AsInt() == (transaction == 42 ? 0 : 1));
            if (transaction == 1 || transaction == 2 || transaction == 6) {
                f.On(reply, "readException", "()V");
                if (transaction == 1)
                    CHECK(f.vm.StringUtf8(f.On(reply, "readString", "()Ljava/lang/String;").ref) ==
                          "00000000-0000-0000-0000-000000000000");
                else
                    CHECK(f.On(reply, "readInt", "()I").AsInt() == (transaction == 2 ? 1 : 0));
            } else if (transaction == 0x5f4e5446) {
                // INTERFACE_TRANSACTION is handled by the unmodified ROM Binder.onTransact.
                CHECK(f.vm.StringUtf8(f.On(reply, "readString", "()Ljava/lang/String;").ref) == descriptor);
            }
            CHECK(f.On(reply, "dataAvail", "()I").AsInt() == 0);
            f.On(data, "recycle", "()V");
            f.On(reply, "recycle", "()V");
        }
        CHECK(std::ranges::count_if(f.ledger.Unimplemented(), [](const auto& hit) {
                  return hit.id.starts_with("google_play.transaction.");
              }) == 1);
        f.On(base, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
        f.On(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8(package_name)), VmValue::Ref(f.vm.NewStringUtf8(service_name))});
        CHECK(query_size() == 1);
        REQUIRE(bind() == 1);
        f.On(base, "unbindService", "(Landroid/content/ServiceConnection;)V", {VmValue::Ref(connection)});
        for (const auto action :
             {"com.google.android.c2dm.intent.REGISTER", "com.google.android.gms.auth.api.signin.service.START"}) {
            f.On(intent, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;",
                 {VmValue::Ref(VmObjectRef{})});
            f.On(intent, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;",
                 {VmValue::Ref(f.vm.NewStringUtf8(action))});
            CHECK(query_size() == 0);
            CHECK_FALSE(resolve().IsValid());
            CHECK(bind() == 0);
        }
        f.On(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
             {VmValue::Ref(f.vm.NewStringUtf8(package_name)),
              VmValue::Ref(f.vm.NewStringUtf8("com.google.android.gms.chimera.GmsService"))});
        CHECK(query_size() == 0);
        CHECK_FALSE(resolve().IsValid());
        CHECK(bind() == 0);
        CHECK_FALSE(f.On(manager, "resolveContentProvider", "(Ljava/lang/String;I)Landroid/content/pm/ProviderInfo;",
                         {VmValue::Ref(f.vm.NewStringUtf8("com.google.android.gms.chimera")), VmValue::Int(0)})
                        .ref.IsValid());
    }
}

TEST_CASE("AMS records application crash details and leaves process exit to RuntimeInit") {
    AndroidValueVm f;
    const auto am = f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                             {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                        .ref;
    const auto crash = f.New("Landroid/app/ApplicationErrorReport$CrashInfo;");
    const auto roots = f.vm.ProtectReferences(std::array{am, crash});
    for (const auto& [name, text] :
         std::array{std::pair{"exceptionClassName", "java.lang.IllegalStateException"},
                    std::pair{"exceptionMessage", "fixture crash"}, std::pair{"throwFileName", "Fixture.java"},
                    std::pair{"throwClassName", "fixture.Crasher"}, std::pair{"throwMethodName", "run"}}) {
        const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(crash), name, "Ljava/lang/String;");
        REQUIRE(field);
        f.model.InstanceSlots(crash)[f.linker.Field(*field).slot] = {f.vm.NewStringUtf8(text).Value(), SlotTag::ref};
    }
    f.On(am, "handleApplicationCrash", "(Landroid/os/IBinder;Landroid/app/ApplicationErrorReport$CrashInfo;)V",
         {VmValue::Ref(VmObjectRef{}), VmValue::Ref(crash)});
    CHECK_FALSE(f.context->exit_requested);
    const auto records = f.logger.Snapshot(ogplay::base::LogLevel::error, "runtime.android.application_crash");
    REQUIRE(records.size() == 1);
    const auto field = [&](const char* key, const char* value) {
        return std::ranges::any_of(records.front().fields, [&](const auto& entry) {
            return entry.key == key && std::get<std::string>(entry.value) == value;
        });
    };
    CHECK(field("exception_class", "java.lang.IllegalStateException"));
    CHECK(field("message", "fixture crash"));
    CHECK(field("file", "Fixture.java"));
    CHECK(field("class", "fixture.Crasher"));
    CHECK(field("method", "run"));
    const auto warnings = f.ledger.Warnings();
    CHECK(std::ranges::any_of(warnings, [](const auto& hit) {
        return hit.id == "android.app.IActivityManager.handleApplicationCrash" && hit.count == 1;
    }));
    const auto unimplemented = f.ledger.Unimplemented();
    CHECK(std::ranges::none_of(
        unimplemented, [](const auto& hit) { return hit.id.find("handleApplicationCrash") != std::string::npos; }));
}
