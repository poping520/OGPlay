#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "runtime/integration/dexvm_android/rom_activity.h"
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
#include <map>
#include <memory>
#include <optional>
#include <set>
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
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/reflection.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "../fixtures/bitmap_decode_data.h"

#include "android_value_fixture.h"
#include "../runtime/storage/obb_test_image.h"
#include "interpreter_backends.h"

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("Context without package code uses the system class loader and delegates virtually") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        auto custom = IntrinsicClassBuilder::Class("Ltest/LoaderContext;", "Landroid/content/Context;");
        custom.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        custom.OverrideMethod("getClassLoader", "()Ljava/lang/ClassLoader;", [](IntrinsicContext& call) {
            return VmValue::Ref(call.vm.ClassLoaders().BootstrapLoader());
        });
        AndroidValueVm f(backend, {std::move(custom).Build()});
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto loader = f.On(base, "getClassLoader", "()Ljava/lang/ClassLoader;").ref;
        // MakeRomAppContext builds a LoadedApk with includeCode=false and a null base loader.
        // API 19 LoadedApk.getClassLoader uses the ROM system singleton for that combination.
        CHECK(loader == f.Static("Ljava/lang/ClassLoader;", "getSystemClassLoader", "()Ljava/lang/ClassLoader;").ref);
        CHECK(loader == f.vm.ClassLoaders().SystemLoader());
        CHECK(loader != f.vm.ClassLoaders().ApplicationLoader());
        CHECK(f.On(loader, "getParent", "()Ljava/lang/ClassLoader;").ref == f.vm.ClassLoaders().BootstrapLoader());
        for (const auto* type : {"Landroid/app/Application;", "Landroid/app/Activity;", "Landroid/app/Service;"}) {
            const auto object = f.New(type);
            const auto object_root = f.vm.ProtectReferences(std::array{object});
            f.On(object, "attachBaseContext", "(Landroid/content/Context;)V", {VmValue::Ref(base)});
            CHECK(f.On(object, "getClassLoader", "()Ljava/lang/ClassLoader;").ref == loader);
            // The framework object's defining loader is not its Context loader.
            CHECK(f.On(f.model.ClassObject(f.model.ObjectClass(object)), "getClassLoader", "()Ljava/lang/ClassLoader;")
                      .ref != loader);
            static_cast<void>(f.vm.CollectGarbage("context-class-loader"));
            CHECK(f.On(object, "getClassLoader", "()Ljava/lang/ClassLoader;").ref == loader);
        }
        const auto overridden = f.New("Ltest/LoaderContext;");
        const auto overridden_root = f.vm.ProtectReferences(std::array{overridden});
        const auto wrapper =
            f.New("Landroid/content/ContextWrapper;", "(Landroid/content/Context;)V", {VmValue::Ref(overridden)});
        const auto wrapper_root = f.vm.ProtectReferences(std::array{wrapper});
        const auto nested =
            f.New("Landroid/content/ContextWrapper;", "(Landroid/content/Context;)V", {VmValue::Ref(wrapper)});
        const auto nested_root = f.vm.ProtectReferences(std::array{nested});
        CHECK(f.On(nested, "getClassLoader", "()Ljava/lang/ClassLoader;").ref == f.vm.ClassLoaders().BootstrapLoader());
        const auto unattached =
            f.New("Landroid/content/ContextWrapper;", "(Landroid/content/Context;)V", {VmValue::Ref(VmObjectRef{})});
        const auto failure = f.OnOutcome(unattached, "getClassLoader", "()Ljava/lang/ClassLoader;");
        REQUIRE(failure.exception.IsValid());
        CHECK(f.linker.Class(failure.exception_class).descriptor == "Ljava/lang/NullPointerException;");
    }
}

TEST_CASE("Context class loader reflects BootDex system properties with API19 defaults") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto application = f.New("Landroid/app/Application;");
        const auto application_root = f.vm.ProtectReferences(std::array{application});
        f.On(application, "attachBaseContext", "(Landroid/content/Context;)V", {VmValue::Ref(base)});
        const auto loader = f.On(application, "getClassLoader", "()Ljava/lang/ClassLoader;").ref;
        const auto type = f.On(loader, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
                               {VmValue::Ref(f.vm.NewStringUtf8("android.os.SystemProperties"))})
                              .ref;
        CHECK(type == f.model.ClassObject(f.linker.ResolveDescriptor("Landroid/os/SystemProperties;")));
        CHECK(f.On(type, "getClassLoader", "()Ljava/lang/ClassLoader;").ref == f.vm.ClassLoaders().BootstrapLoader());
        const auto parameters = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Ljava/lang/Class;"),
                                                       f.linker.ResolveDescriptor("Ljava/lang/Class;"), 2);
        const auto parameters_root = f.vm.ProtectReferences(std::array{parameters});
        const auto string_class = f.model.ClassObject(f.linker.ResolveDescriptor("Ljava/lang/String;"));
        f.model.SetObjectElement(parameters, 0, string_class);
        f.model.SetObjectElement(parameters, 1, string_class);
        const auto method = f.On(type, "getMethod", "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;",
                                 {VmValue::Ref(f.vm.NewStringUtf8("get")), VmValue::Ref(parameters)})
                                .ref;
        const auto method_root = f.vm.ProtectReferences(std::array{method});
        CHECK(f.linker.Method(f.vm.Reflection().MethodMetadata(method).method).kind == MethodKind::interpreted);
        const auto arguments = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Ljava/lang/Object;"),
                                                      f.linker.ResolveDescriptor("Ljava/lang/Object;"), 2);
        const auto arguments_root = f.vm.ProtectReferences(std::array{arguments});
        f.model.SetObjectElement(arguments, 0, f.vm.NewStringUtf8("ro.serialno"));
        f.model.SetObjectElement(arguments, 1, f.vm.NewStringUtf8("Unknown"));
        const auto read = [&] {
            return f.vm.StringUtf8(f.On(method, "invoke", "(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;",
                                        {VmValue::Ref(type), VmValue::Ref(arguments)})
                                       .ref);
        };
        CHECK(read() == "Unknown");
        static_cast<void>(f.vm.CollectGarbage("context-properties-reflection"));
        CHECK(read() == "Unknown");
        f.model.SetObjectElement(arguments, 0, f.vm.NewStringUtf8("ro.build.version.sdk"));
        CHECK(read() == "19");
    }
}

TEST_CASE("Telephony subscriber identity is unavailable without a cellular subscription") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::vector<int> states;
        auto listener_type =
            IntrinsicClassBuilder::Class("Ltest/DevicePhoneListener;", "Landroid/telephony/PhoneStateListener;");
        listener_type.OverrideMethod("onServiceStateChanged", "(Landroid/telephony/ServiceState;)V",
                                     [&](IntrinsicContext& call) {
                                         states.push_back(ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                                              call.vm, call.arguments[0].ref, "getState", "()I")
                                                              .AsInt());
                                         return VmValue::Void();
                                     });
        AndroidValueVm f(backend, {std::move(listener_type).Build()});
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto phone_result = f.OnOutcome(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                                              {VmValue::Ref(f.vm.NewStringUtf8("phone"))});
        REQUIRE_MESSAGE(!phone_result.exception.IsValid(), phone_result.exception_message,
                        f.vm.DescribeThrowableCauses(phone_result.exception));
        const auto phone = phone_result.value.ref;
        REQUIRE(phone.IsValid());
        const auto phone_root = f.vm.ProtectReferences(std::array{phone});
        const auto type = f.model.ObjectClass(phone);
        CHECK(f.linker.Class(type).is_boot_dex);
        const auto index = f.linker.FindVtableIndex(type, "getSubscriberId", "()Ljava/lang/String;");
        REQUIRE(index.has_value());
        const auto flags = f.linker.Method(f.linker.Class(type).vtable[*index]).access_flags;
        CHECK((flags & kAccPublic) != 0U);
        CHECK((flags & (kAccFinal | kAccStatic)) == 0U);
        CHECK(f.On(phone, "getPhoneType", "()I").AsInt() == 1);
        CHECK(f.On(phone, "getSimState", "()I").AsInt() == 1);
        for (const auto events : {0, 1}) {
            CHECK_NOTHROW(f.On(phone, "listen", "(Landroid/telephony/PhoneStateListener;I)V",
                               {VmValue::Ref(VmObjectRef{}), VmValue::Int(events)}));
            CHECK(f.context->telephony_listeners.empty());
        }
        const auto denied = f.OnOutcome(phone, "getSubscriberId", "()Ljava/lang/String;");
        REQUIRE(denied.exception.IsValid());
        CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
        f.context->granted_permissions.insert("android.permission.READ_PHONE_STATE");
        CHECK_FALSE(f.On(phone, "getSubscriberId", "()Ljava/lang/String;").ref.IsValid());
        const auto listener = f.vm.NewIntrinsicInstance("Ltest/DevicePhoneListener;");
        const auto listener_root = f.vm.ProtectReferences(std::array{listener});
        const auto constructor = f.linker.FindDirectMethod(
            f.linker.ResolveDescriptor("Landroid/telephony/PhoneStateListener;"), "<init>", "()V");
        REQUIRE(constructor.has_value());
        REQUIRE_FALSE(f.vm.Call(*constructor, std::array{VmValue::Ref(listener)}).exception.IsValid());
        f.On(phone, "listen", "(Landroid/telephony/PhoneStateListener;I)V", {VmValue::Ref(listener), VmValue::Int(1)});
        CHECK(f.context->telephony_listeners.size() == 1);
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context).has_value());
        CHECK(states == std::vector{1});  // STATE_OUT_OF_SERVICE.
        f.On(phone, "listen", "(Landroid/telephony/PhoneStateListener;I)V", {VmValue::Ref(listener), VmValue::Int(0)});
        CHECK(f.context->telephony_listeners.empty());
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context).has_value());
        CHECK(states.size() == 1);
        static_cast<void>(f.vm.CollectGarbage("telephony-subscriber-absence"));
        CHECK_FALSE(f.On(phone, "getSubscriberId", "()Ljava/lang/String;").ref.IsValid());
    }
}

TEST_CASE("DVM-128 Settings.Secure reads the injected API 19 identity") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm fixture(backend);
        fixture.context->secure_settings.insert_or_assign("android_id", "0123456789abcdef");
        const auto resolver = fixture
                                  .On(fixture.New("Landroid/content/Context;"), "getContentResolver",
                                      "()Landroid/content/ContentResolver;")
                                  .ref;
        const auto key = fixture.vm.NewStringUtf8("android_id");
        const auto roots = fixture.vm.ProtectReferences(std::array{resolver, key});
        const auto read = [&] {
            return fixture
                .Static("Landroid/provider/Settings$Secure;", "getString",
                        "(Landroid/content/ContentResolver;Ljava/lang/String;)"
                        "Ljava/lang/String;",
                        {VmValue::Ref(resolver), VmValue::Ref(key)})
                .ref;
        };
        CHECK(fixture.vm.StringUtf8(read()) == "0123456789abcdef");
        static_cast<void>(fixture.vm.CollectGarbage("dvm128-secure-settings"));
        CHECK(fixture.vm.StringUtf8(read()) == "0123456789abcdef");

        const auto unknown = fixture.vm.NewStringUtf8("unknown_setting");
        CHECK_FALSE(fixture
                        .Static("Landroid/provider/Settings$Secure;", "getString",
                                "(Landroid/content/ContentResolver;Ljava/lang/String;)"
                                "Ljava/lang/String;",
                                {VmValue::Ref(resolver), VmValue::Ref(unknown)})
                        .ref.IsValid());

        const auto outcome =
            fixture.StaticOutcome("Landroid/provider/Settings$Secure;", "getString",
                                  "(Landroid/content/ContentResolver;Ljava/lang/String;)"
                                  "Ljava/lang/String;",
                                  {VmValue::Ref(VmObjectRef{}), VmValue::Ref(fixture.vm.NewStringUtf8("uncached"))});
        REQUIRE(outcome.exception.IsValid());
        CHECK(fixture.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/NullPointerException;");

        const auto null_name = fixture.StaticOutcome("Landroid/provider/Settings$Secure;", "getString",
                                                     "(Landroid/content/ContentResolver;Ljava/lang/String;)"
                                                     "Ljava/lang/String;",
                                                     {VmValue::Ref(resolver), VmValue::Ref(VmObjectRef{})});
        REQUIRE(null_name.exception.IsValid());
        CHECK(fixture.linker.Class(null_name.exception_class).descriptor == "Ljava/lang/NullPointerException;");
    }
}

TEST_CASE("Settings BootDex routes moved keys through the bounded store") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm fixture(backend);
        fixture.context->secure_settings.insert_or_assign("android_id", "0123456789abcdef");
        const auto resolver = fixture
                                  .On(fixture.New("Landroid/content/Context;"), "getContentResolver",
                                      "()Landroid/content/ContentResolver;")
                                  .ref;
        const auto android_id = fixture.vm.NewStringUtf8("android_id");
        const auto volume = fixture.vm.NewStringUtf8("volume_music");
        const auto text = fixture.vm.NewStringUtf8("17");
        const auto roots = fixture.vm.ProtectReferences(std::array{resolver, android_id, volume, text});

        const auto get_string = "(Landroid/content/ContentResolver;Ljava/lang/String;)"
                                "Ljava/lang/String;";
        const auto moved = fixture
                               .Static("Landroid/provider/Settings$System;", "getString", get_string,
                                       {VmValue::Ref(resolver), VmValue::Ref(android_id)})
                               .ref;
        CHECK(fixture.vm.StringUtf8(moved) == "0123456789abcdef");
        const auto denied =
            fixture.StaticOutcome("Landroid/provider/Settings$Secure;", "putString",
                                  "(Landroid/content/ContentResolver;Ljava/lang/String;Ljava/lang/String;)Z",
                                  {VmValue::Ref(resolver), VmValue::Ref(android_id), VmValue::Ref(text)});
        REQUIRE(denied.exception.IsValid());
        CHECK(fixture.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
        fixture.context->granted_permissions.insert("android.permission.WRITE_SETTINGS");

        CHECK(fixture
                  .Static("Landroid/provider/Settings$System;", "putString",
                          "(Landroid/content/ContentResolver;Ljava/lang/String;"
                          "Ljava/lang/String;)Z",
                          {VmValue::Ref(resolver), VmValue::Ref(volume), VmValue::Ref(text)})
                  .AsInt() == 1);
        const auto stored = fixture
                                .Static("Landroid/provider/Settings$System;", "getString", get_string,
                                        {VmValue::Ref(resolver), VmValue::Ref(volume)})
                                .ref;
        CHECK(fixture.vm.StringUtf8(stored) == "17");
        CHECK(fixture
                  .Static("Landroid/provider/Settings$System;", "getInt",
                          "(Landroid/content/ContentResolver;Ljava/lang/String;I)I",
                          {VmValue::Ref(resolver), VmValue::Ref(volume), VmValue::Int(3)})
                  .AsInt() == 17);

        const auto brightness = fixture.vm.NewStringUtf8("screen_brightness");
        const auto brightness_root = fixture.vm.ProtectReferences(std::array{brightness});
        const auto read_brightness = [&] {
            return fixture
                .Static("Landroid/provider/Settings$System;", "getInt",
                        "(Landroid/content/ContentResolver;Ljava/lang/String;)I",
                        {VmValue::Ref(resolver), VmValue::Ref(brightness)})
                .AsInt();
        };
        CHECK(read_brightness() == 102);
        constexpr auto put_string = "(Landroid/content/ContentResolver;Ljava/lang/String;Ljava/lang/String;)Z";
        fixture.Static("Landroid/provider/Settings$System;", "putString", put_string,
                       {VmValue::Ref(resolver), VmValue::Ref(brightness), VmValue::Ref(text)});
        CHECK(read_brightness() == 17);
        fixture.Static("Landroid/provider/Settings$System;", "putString", put_string,
                       {VmValue::Ref(resolver), VmValue::Ref(brightness), VmValue::Ref(VmObjectRef{})});
        CHECK(read_brightness() == 102);

        const auto system_class = fixture.linker.ResolveDescriptor("Landroid/provider/Settings$System;");
        const auto public_get = fixture.linker.FindDirectMethod(system_class, "getString", get_string);
        REQUIRE(public_get.has_value());
        CHECK(fixture.linker.Method(*public_get).kind == MethodKind::interpreted);
        const auto cache_class = fixture.linker.ResolveDescriptor("Landroid/provider/Settings$NameValueCache;");
        const auto store_get = fixture.linker.FindVtableIndex(cache_class, "getStringForUser",
                                                              "(Landroid/content/ContentResolver;Ljava/lang/String;I)"
                                                              "Ljava/lang/String;");
        REQUIRE(store_get.has_value());
        CHECK(fixture.linker.Method(fixture.linker.Class(cache_class).vtable[*store_get]).kind ==
              MethodKind::interpreted);
    }
}

TEST_CASE("DVM-116 ROM BackupManager reports disabled local backup service") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        int callbacks{};
        auto observer = IntrinsicClassBuilder::Class("Ltest/BackupObserver;", "Landroid/app/backup/RestoreObserver;");
        observer.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        const auto callback = [&callbacks](IntrinsicContext&) {
            ++callbacks;
            return VmValue::Void();
        };
        observer.VirtualMethod("restoreStarting", "(I)V", callback);
        observer.VirtualMethod("onUpdate", "(ILjava/lang/String;)V", callback);
        observer.VirtualMethod("restoreFinished", "(I)V", callback);
        AndroidValueVm f(backend, {std::move(observer).Build()});
        const auto activity = f.New("Landroid/app/Activity;");
        const auto base = f.New("Landroid/content/Context;");
        f.On(activity, "attachBaseContext", "(Landroid/content/Context;)V", {VmValue::Ref(base)});
        const auto manager =
            f.New("Landroid/app/backup/BackupManager;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto owner = f.model.ObjectClass(manager);
        CHECK(f.linker.Class(owner).is_boot_dex);
        const auto context = f.linker.FindFieldRecursive(owner, "mContext", "Landroid/content/Context;");
        REQUIRE(context.has_value());
        CHECK(f.model.InstanceSlots(manager)[f.linker.Field(*context).slot].bits == activity.Value());
        CHECK(f.vm.MarkReachable().IsMarked(activity));
        static_cast<void>(f.vm.CollectGarbage("dvm116-manager-context"));
        CHECK(f.model.ObjectClass(activity) == f.linker.ResolveDescriptor("Landroid/app/Activity;"));
        f.On(manager, "dataChanged", "()V");
        f.Static("Landroid/app/backup/BackupManager;", "dataChanged", "(Ljava/lang/String;)V",
                 {VmValue::Ref(f.vm.NewStringUtf8("org.example.fixture"))});
        f.Static("Landroid/app/backup/BackupManager;", "dataChanged", "(Ljava/lang/String;)V",
                 {VmValue::Ref(VmObjectRef{})});
        const auto receiver = f.New("Ltest/BackupObserver;");
        const auto observer_root = f.vm.ProtectReferences(std::array{receiver});
        CHECK(f.On(manager, "requestRestore", "(Landroid/app/backup/RestoreObserver;)I", {VmValue::Ref(receiver)})
                  .AsInt() == -1);
        CHECK(f.On(manager, "requestRestore", "(Landroid/app/backup/RestoreObserver;)I", {VmValue::Ref(VmObjectRef{})})
                  .AsInt() == -1);
        CHECK_FALSE(f.On(manager, "beginRestoreSession", "()Landroid/app/backup/RestoreSession;").ref.IsValid());
        CHECK(callbacks == 0);
        const auto hits = f.ledger.Unimplemented();
        REQUIRE(hits.size() == 1);
        CHECK(hits[0].id == "dexvm.backup_disabled");
        CHECK(hits[0].count == 6);
        const auto service = f.linker.FindFieldRecursive(owner, "sService", "Landroid/app/backup/IBackupManager;");
        REQUIRE(service.has_value());
        const auto slot = f.linker.Field(*service).slot;
        CHECK(f.linker.Class(owner).static_storage[slot] != 0);
        const auto null_context =
            f.New("Landroid/app/backup/BackupManager;", "(Landroid/content/Context;)V", {VmValue::Ref(VmObjectRef{})});
        const auto missing_context = f.OnOutcome(null_context, "dataChanged", "()V");
        REQUIRE(missing_context.exception.IsValid());
        CHECK(f.linker.Class(missing_context.exception_class).descriptor == "Ljava/lang/NullPointerException;");
    }
}

TEST_CASE("DVM-220 BootDex sensor clients share an honest empty device boundary") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::int32_t callbacks{};
        auto listener = IntrinsicClassBuilder::Class(
            "Ltest/SensorClient;", "Ljava/lang/Object;",
            {"Landroid/hardware/SensorListener;", "Landroid/hardware/SensorEventListener;"});
        listener.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        const auto callback = [&callbacks](IntrinsicContext&) {
            ++callbacks;
            return VmValue::Void();
        };
        listener.VirtualMethod("onSensorChanged", "(I[F)V", callback);
        listener.VirtualMethod("onAccuracyChanged", "(II)V", callback);
        listener.VirtualMethod("onSensorChanged", "(Landroid/hardware/SensorEvent;)V", callback);
        listener.VirtualMethod("onAccuracyChanged", "(Landroid/hardware/Sensor;I)V", callback);
        AndroidValueVm f(backend, {std::move(listener).Build()});
        for (const auto* name : {"Sensor", "SensorEvent", "SensorManager", "SystemSensorManager", "LegacySensorManager",
                                 "TriggerEvent", "TriggerEventListener"}) {
            const auto type = f.linker.ResolveDescriptor(std::string("Landroid/hardware/") + name + ";");
            CHECK(f.linker.Class(type).is_boot_dex);
        }
        for (const auto* name : {"SensorListener", "SensorEventListener"}) {
            const auto type = f.linker.ResolveDescriptor(std::string("Landroid/hardware/") + name + ";");
            CHECK(f.linker.Class(type).is_boot_dex);
            CHECK(f.linker.Class(type).is_interface);
            CHECK(f.linker.MethodsOf(type).size() == 2);
        }
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto service = [&] {
            return f
                .On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                    {VmValue::Ref(f.vm.NewStringUtf8("sensor"))})
                .ref;
        };
        const auto manager = service();
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto client = f.New("Ltest/SensorClient;");
        const auto client_root = f.vm.ProtectReferences(std::array{client});
        CHECK(f.linker.IsAssignable(f.linker.ResolveDescriptor("Landroid/hardware/SensorManager;"),
                                    f.model.ObjectClass(manager)));
        const auto get_list = [&](int type) {
            return f.On(manager, "getSensorList", "(I)Ljava/util/List;", {VmValue::Int(type)}).ref;
        };
        const auto list = get_list(1);
        CHECK(f.On(list, "size", "()I").AsInt() == 0);
        CHECK(get_list(1) == list);
        CHECK(f.On(get_list(-1), "size", "()I").AsInt() == 0);
        CHECK_FALSE(f.On(manager, "getDefaultSensor", "(I)Landroid/hardware/Sensor;", {VmValue::Int(1)}).ref.IsValid());
        const auto add = f.OnOutcome(list, "add", "(Ljava/lang/Object;)Z", {VmValue::Ref(VmObjectRef{})});
        REQUIRE(add.exception.IsValid());
        CHECK(f.linker.Class(add.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        CHECK(f.On(manager, "getSensors", "()I").AsInt() == 0);
        for (const auto mask : {1, 2, 128}) {
            CHECK(f.On(manager, "registerListener", "(Landroid/hardware/SensorListener;I)Z",
                       {VmValue::Ref(client), VmValue::Int(mask)})
                      .AsInt() == 0);
            CHECK(f.On(manager, "registerListener", "(Landroid/hardware/SensorListener;II)Z",
                       {VmValue::Ref(client), VmValue::Int(mask), VmValue::Int(3)})
                      .AsInt() == 0);
            f.On(manager, "unregisterListener", "(Landroid/hardware/SensorListener;I)V",
                 {VmValue::Ref(client), VmValue::Int(mask)});
        }
        f.On(manager, "unregisterListener", "(Landroid/hardware/SensorListener;)V", {VmValue::Ref(client)});
        CHECK(f.On(manager, "registerListener", "(Landroid/hardware/SensorEventListener;Landroid/hardware/Sensor;I)Z",
                   {VmValue::Ref(client), VmValue::Ref(VmObjectRef{}), VmValue::Int(3)})
                  .AsInt() == 0);
        f.On(manager, "unregisterListener", "(Landroid/hardware/SensorEventListener;)V", {VmValue::Ref(client)});
        CHECK(f.On(manager, "flush", "(Landroid/hardware/SensorEventListener;)Z", {VmValue::Ref(client)}).AsInt() == 0);
        for (const auto& failure :
             {f.OnOutcome(manager, "flush", "(Landroid/hardware/SensorEventListener;)Z", {VmValue::Ref(VmObjectRef{})}),
              f.OnOutcome(manager, "requestTriggerSensor",
                          "(Landroid/hardware/TriggerEventListener;Landroid/hardware/Sensor;)Z",
                          {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})})}) {
            REQUIRE(failure.exception.IsValid());
            CHECK(f.linker.Class(failure.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        }
        static_cast<void>(f.vm.CollectGarbage("sensor-client-empty-directory"));
        CHECK(service() == manager);
        CHECK(get_list(1) == list);
        CHECK(f.On(manager, "getSensors", "()I").AsInt() == 0);
        CHECK(callbacks == 0);
    }
}

TEST_CASE("DVM228 ActivityManager queries preserve guest memory units thresholds and ownership") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.vm.SetGcIntegration(
            {{}, {}, [&f](const VmRootVisitor& visit) { VisitAndroidSessionRoots(*f.context, visit); }});
        const auto base = f.New("Landroid/content/Context;");
        f.context->application_base_context = base;
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto service = [&] {
            return f
                .On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                    {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                .ref;
        };
        const auto manager = service();
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).is_boot_dex);
        const auto info = f.New("Landroid/app/ActivityManager$MemoryInfo;");
        const auto roots = f.vm.ProtectReferences(std::array{info});
        const auto field_slot = [&](const char* name, const char* type) {
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(info), name, type);
            REQUIRE(field.has_value());
            return f.linker.Field(*field).slot;
        };
        const auto number = [&](const char* name) {
            const auto slot = field_slot(name, "J");
            const auto values = f.model.InstanceSlots(info);
            return static_cast<std::uint64_t>(values[slot].bits) |
                   (static_cast<std::uint64_t>(values[slot + 1U].bits) << 32U);
        };
        const auto low = [&] { return f.model.InstanceSlots(info)[field_slot("lowMemory", "Z")].bits != 0; };
        const auto query = [&] {
            f.On(manager, "getMemoryInfo", "(Landroid/app/ActivityManager$MemoryInfo;)V", {VmValue::Ref(info)});
        };
        f.context->memory_snapshot.reset();  // Explicitly exercise missing facts, independent of fixture defaults.
        const auto absent =
            f.OnOutcome(manager, "getMemoryInfo", "(Landroid/app/ActivityManager$MemoryInfo;)V", {VmValue::Ref(info)});
        REQUIRE(absent.exception.IsValid());
        CHECK(f.linker.Class(absent.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        CHECK(number("availMem") == 0);
        CHECK_FALSE(f.ledger.Unimplemented().empty());
        f.context->memory_snapshot = MakeGuestMemorySnapshot({});
        query();
        CHECK(number("totalMem") == UINT64_C(1073741824));
        CHECK(number("availMem") == UINT64_C(805306368));
        CHECK(number("threshold") == UINT64_C(100663296));
        CHECK(number("hiddenAppThreshold") == UINT64_C(100663296));
        CHECK(number("secondaryServerThreshold") == UINT64_C(100663296));
        CHECK(number("visibleAppThreshold") == UINT64_C(62914560));
        CHECK(number("foregroundAppThreshold") == UINT64_C(50331648));
        CHECK_FALSE(low());
        GuestProcFacts pressure;
        pressure.memory_free_kb = 65536;
        pressure.memory_cached_kb = 32768;
        pressure.memory_pressure = {65536, 131072, 65536, 49152, 32768};
        f.context->memory_snapshot = MakeGuestMemorySnapshot(pressure);
        query();
        CHECK_FALSE(low());  // Exactly HOME + (CACHED-HOME)/2, strict comparison.
        pressure.memory_free_kb -= 1;
        f.context->memory_snapshot = MakeGuestMemorySnapshot(pressure);
        query();
        CHECK(low());
        CHECK(number("threshold") == UINT64_C(67108864));
        GuestProcFacts wide;
        wide.memory_total_kb = 8388608;
        wide.memory_free_kb = 4194304;
        f.context->memory_snapshot = MakeGuestMemorySnapshot(wide);
        query();
        CHECK(number("totalMem") == UINT64_C(8589934592));
        CHECK(number("availMem") == UINT64_C(6442450944));
        const auto null = f.OnOutcome(manager, "getMemoryInfo", "(Landroid/app/ActivityManager$MemoryInfo;)V",
                                      {VmValue::Ref(VmObjectRef{})});
        REQUIRE(null.exception.IsValid());
        CHECK(f.linker.Class(null.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        const auto wrapper =
            f.New("Landroid/content/ContextWrapper;", "(Landroid/content/Context;)V", {VmValue::Ref(base)});
        CHECK(f.On(wrapper, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                   {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                  .ref == manager);
        static_cast<void>(f.vm.CollectGarbage("activity-memory-service"));
        CHECK(service() == manager);
        query();
        CHECK(number("availMem") == UINT64_C(6442450944));
    }
}

TEST_CASE("DVM228 ActivityManager reports fresh current process facts and lifecycle importance") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::function<void()> during_create;
        auto activity_decl = IntrinsicClassBuilder::Class("Ltest/ProcessActivity;", "Landroid/app/Activity;");
        activity_decl.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        activity_decl.OverrideMethod("onCreate", "(Landroid/os/Bundle;)V", [&](IntrinsicContext&) {
            during_create();
            return VmValue::Void();
        });
        AndroidValueVm f(backend, {std::move(activity_decl).Build()});
        f.vm.SetGcIntegration(
            {{}, {}, [&f](const VmRootVisitor& visit) { VisitAndroidSessionRoots(*f.context, visit); }});
        f.context->package_name = "test.process";
        f.context->application_uid = 10234;
        const auto base = f.New("Landroid/content/Context;");
        f.context->application_base_context = base;
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                                  {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                                 .ref;
        const auto query = [&] { return f.On(manager, "getRunningAppProcesses", "()Ljava/util/List;").ref; };
        const auto first = query();
        const auto first_root = f.vm.ProtectReferences(std::array{first});
        const auto item = [&](VmObjectRef list) {
            CHECK(f.On(list, "size", "()I").AsInt() == 1);
            return f.On(list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
        };
        const auto info = item(first);
        CHECK(f.linker.Class(f.model.ObjectClass(info)).is_boot_dex);
        const auto field = [&](VmObjectRef object, const char* name, const char* type = "I") {
            const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(id.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*id).slot].bits;
        };
        CHECK(field(info, "pid") == f.Static("Landroid/os/Process;", "myPid", "()I").AsInt());
        CHECK(field(info, "uid") == f.Static("Landroid/os/Process;", "myUid", "()I").AsInt());
        CHECK(f.vm.StringUtf8(VmObjectRef(field(info, "processName", "Ljava/lang/String;"))) == "test.process");
        const auto packages = VmObjectRef(field(info, "pkgList", "[Ljava/lang/String;"));
        CHECK(f.model.ArrayLength(packages) == 1);
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(packages, 0)) == "test.process");
        CHECK(field(info, "flags") == 0);
        CHECK(field(info, "importance") == 400);
        CHECK(field(info, "lru") == 1);
        for (const auto* name :
             {"lastTrimLevel", "importanceReasonCode", "importanceReasonPid", "importanceReasonImportance"})
            CHECK(field(info, name) == 0);
        CHECK(field(info, "importanceReasonComponent", "Landroid/content/ComponentName;") == 0);
        f.context->application_process_name = "test.process:worker";
        // A newly pushed record during onCreate has not started/resumed, but is not stopped.
        const auto activity = f.New("Ltest/ProcessActivity;");
        f.context->rom_activities = std::make_shared<RomActivityState>();
        auto& stack = f.context->rom_activities->stack;
        stack.emplace_back();
        during_create = [&] {
            const auto list = query();
            const auto root = f.vm.ProtectReferences(std::array{list});
            CHECK(field(item(list), "importance") == 100);
        };
        f.On(activity, "onCreate", "(Landroid/os/Bundle;)V", {VmValue::Ref(VmObjectRef{})});
        const auto second = query();
        const auto second_root = f.vm.ProtectReferences(std::array{second});
        const auto created = item(second);
        CHECK(second != first);
        CHECK(created != info);
        CHECK(VmObjectRef(field(created, "pkgList", "[Ljava/lang/String;")) != packages);
        CHECK(f.vm.StringUtf8(VmObjectRef(field(created, "processName", "Ljava/lang/String;"))) ==
              "test.process:worker");
        CHECK(field(created, "flags") == 4);
        CHECK(field(created, "importance") == 100);
        CHECK(field(created, "lru") == 0);
        static_cast<void>(f.vm.CollectGarbage("activity-process-facts"));
        CHECK(field(item(first), "importance") == 400);  // Detached value snapshot survives GC.
        stack.back().stopped = true;
        stack.back().visible = false;
        const auto stopped = query();
        const auto stopped_root = f.vm.ProtectReferences(std::array{stopped});
        CHECK(field(item(stopped), "importance") == 400);
        CHECK(field(item(stopped), "lru") == 1);
        CHECK(field(item(stopped), "flags") == 4);
        stack.insert(stack.begin(), RomActivityState::Record{});
        stack.front().visible = true;
        const auto visible = query();
        const auto visible_root = f.vm.ProtectReferences(std::array{visible});
        CHECK(field(item(visible), "importance") == 200);
        CHECK(field(item(visible), "lru") == 0);
    }
}

TEST_CASE("Debug ROM forwards debugger tracing allocation and HPROF queries") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        constexpr auto debug = "Landroid/os/Debug;";
        CHECK(f.Static(debug, "isDebuggerConnected", "()Z").AsInt() == 0);
        f.Static(debug, "waitForDebugger", "()V");
        f.Static(debug, "stopMethodTracing", "()V");
        CHECK(f.Static(debug, "getThreadAllocCount", "()I").AsInt() == 0);
        CHECK(f.Static(debug, "getGlobalAllocSize", "()I").AsInt() == 0);
        CHECK(f.Static("Ldalvik/system/VMDebug;", "getAllocCount", "(I)I", {VmValue::Int(0)}).AsInt() == -1);
        CHECK(f.Static(debug, "getLoadedClassCount", "()I").AsInt() > 0);
        const auto dump = f.StaticOutcome(debug, "dumpHprofData", "(Ljava/lang/String;)V",
                                          {VmValue::Ref(f.vm.NewStringUtf8("/sdcard/a.hprof"))});
        REQUIRE(dump.exception.IsValid());
        CHECK(f.linker.Class(dump.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
    }
}

TEST_CASE("DVM-239 Debug MemoryInfo keeps original values Parcel and failure semantics") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto debug = f.linker.ResolveDescriptor("Landroid/os/Debug;");
        CHECK(f.linker.Class(debug).is_boot_dex);
        REQUIRE_FALSE(f.vm.EnsureClassInitialized(debug).exception.IsValid());
        auto* session = f.context->session;
        f.context->session = nullptr;
        for (const auto* name : {"getNativeHeapAllocatedSize", "getNativeHeapFreeSize", "getNativeHeapSize"}) {
            CAPTURE(std::string_view(name));
            const auto outcome = f.StaticOutcome("Landroid/os/Debug;", name, "()J", {});
            REQUIRE(outcome.exception.IsValid());
            CHECK(f.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        }
        f.context->session = session;
        f.context->read_process_memory = []() -> std::optional<GuestProcessMemorySnapshot> { return std::nullopt; };
        const auto info = f.New("Landroid/os/Debug$MemoryInfo;");
        const auto root = f.vm.ProtectReferences(std::array{info});
        CHECK(f.linker.Class(f.model.ObjectClass(info)).is_boot_dex);
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 0);
        const auto query = [&](VmObjectRef object) {
            return f.StaticOutcome("Landroid/os/Debug;", "getMemoryInfo", "(Landroid/os/Debug$MemoryInfo;)V",
                                   {VmValue::Ref(object)});
        };
        const auto missing_pss = f.StaticOutcome("Landroid/os/Debug;", "getPss", "()J");
        REQUIRE(missing_pss.exception.IsValid());
        CHECK(f.linker.Class(missing_pss.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        const auto absent = query(info);
        REQUIRE(absent.exception.IsValid());
        CHECK(f.linker.Class(absent.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 0);
        GuestProcessMemorySnapshot snapshot;
        snapshot.heaps = {{{20, 2, 10, 1, 5, 1, 0}, {30, 3, 20, 1, 5, 1, 0}, {40, 4, 20, 1, 10, 1, 0}}};
        snapshot.other_stats[0] = 4;
        snapshot.other_stats[2] = 4;
        f.context->process_memory_snapshot = snapshot;
        CHECK(f.Static("Landroid/os/Debug;", "getPss", "()J").AsLong() == 90);
        REQUIRE_FALSE(query(info).exception.IsValid());
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 90);
        CHECK(f.On(info, "getTotalUss", "()I").AsInt() == 70);
        CHECK(f.On(info, "getTotalPrivateDirty", "()I").AsInt() == 50);
        CHECK(f.On(info, "getTotalSwappablePss", "()I").AsInt() == 9);
        CHECK(f.On(info, "getOtherPss", "(I)I", {VmValue::Int(0)}).AsInt() == 4);
        const auto parcel = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
        const auto parcel_root = f.vm.ProtectReferences(std::array{parcel});
        f.On(info, "writeToParcel", "(Landroid/os/Parcel;I)V", {VmValue::Ref(parcel), VmValue::Int(0)});
        f.On(parcel, "setDataPosition", "(I)V", {VmValue::Int(0)});
        const auto copy = f.New("Landroid/os/Debug$MemoryInfo;");
        const auto copy_root = f.vm.ProtectReferences(std::array{copy});
        f.On(copy, "readFromParcel", "(Landroid/os/Parcel;)V", {VmValue::Ref(parcel)});
        CHECK(f.On(copy, "getTotalPss", "()I").AsInt() == 90);
        CHECK(f.On(copy, "getOtherPss", "(I)I", {VmValue::Int(0)}).AsInt() == 4);
        f.On(parcel, "recycle", "()V");
        f.context->process_memory_snapshot->heaps[1][0] = -1;
        const auto invalid = query(info);
        REQUIRE(invalid.exception.IsValid());
        CHECK(f.linker.Class(invalid.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 90);
        const auto null = query(VmObjectRef{});
        REQUIRE(null.exception.IsValid());
        CHECK(f.linker.Class(null.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        const auto model = MakeVirtualPrivateProcessMemorySnapshot(1025, 8192);
        CHECK(model.basis == GuestProcessMemoryBasis::virtual_private_committed);
        CHECK(model.heaps[0][0] == 2);
        CHECK(model.heaps[2][0] == 8);
        CHECK_THROWS(static_cast<void>(MakeVirtualPrivateProcessMemorySnapshot(UINT64_MAX, 0)));
        auto incoherent = model;
        incoherent.heaps[0][2] = 3;
        CHECK_THROWS(ValidateGuestProcessMemorySnapshot(incoherent));
        f.context->process_memory_snapshot = model;
        REQUIRE_FALSE(query(info).exception.IsValid());
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 10);
        CHECK(f.On(info, "getTotalUss", "()I").AsInt() == 10);
        CHECK(f.On(info, "getTotalSwappablePss", "()I").AsInt() == 0);
        CHECK(f.On(info, "getOtherPss", "(I)I", {VmValue::Int(0)}).AsInt() == 0);
        f.context->process_memory_snapshot.reset();
        int queries = 0;
        f.context->read_process_memory = [&] {
            ++queries;
            return std::optional{model};
        };
        REQUIRE_FALSE(query(info).exception.IsValid());
        CHECK(queries == 1);
        f.context->read_process_memory = []() -> std::optional<GuestProcessMemorySnapshot> { return std::nullopt; };
        const auto busy = query(info);
        REQUIRE(busy.exception.IsValid());
        CHECK(f.linker.Class(busy.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 10);
        f.context->read_process_memory = []() -> std::optional<GuestProcessMemorySnapshot> {
            return MakeVirtualPrivateProcessMemorySnapshot(UINT64_MAX, 0);
        };
        const auto overflow = query(info);
        REQUIRE(overflow.exception.IsValid());
        CHECK(f.linker.Class(overflow.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        CHECK(f.On(info, "getTotalPss", "()I").AsInt() == 10);
        auto excessive = model;
        excessive.heaps[0][3] = excessive.heaps[1][3] = INT32_MAX;
        CHECK_THROWS(ValidateGuestProcessMemorySnapshot(excessive));
    }
}

TEST_CASE("DVM-222 NFC discovery preserves API19 absence without transport") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::int32_t callbacks{};
        auto listener = IntrinsicClassBuilder::Class("Ltest/NdefClient;", "Ljava/lang/Object;",
                                                     {"Landroid/nfc/NfcAdapter$CreateNdefMessageCallback;",
                                                      "Landroid/nfc/NfcAdapter$OnNdefPushCompleteCallback;"});
        listener.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        listener.VirtualMethod("createNdefMessage", "(Landroid/nfc/NfcEvent;)Landroid/nfc/NdefMessage;",
                               [&callbacks](IntrinsicContext&) {
                                   ++callbacks;
                                   return VmValue::Ref(VmObjectRef{});
                               });
        listener.VirtualMethod("onNdefPushComplete", "(Landroid/nfc/NfcEvent;)V", [&callbacks](IntrinsicContext&) {
            ++callbacks;
            return VmValue::Void();
        });
        auto mock = IntrinsicClassBuilder::Class("Ltest/NoApplicationContext;", "Landroid/content/Context;");
        mock.OverrideMethod("getApplicationContext", "()Landroid/content/Context;",
                            [](IntrinsicContext&) { return VmValue::Ref(VmObjectRef{}); });
        AndroidValueVm f(backend, {std::move(listener).Build(), std::move(mock).Build()});
        f.vm.SetGcIntegration(
            {{}, {}, [&f](const VmRootVisitor& visit) { VisitAndroidSessionRoots(*f.context, visit); }});
        for (const auto* descriptor : {"Landroid/nfc/NfcAdapter;", "Landroid/nfc/NfcManager;", "Landroid/nfc/NfcEvent;",
                                       "Landroid/nfc/NdefMessage;", "Landroid/nfc/NdefRecord;"})
            CHECK(f.linker.Class(f.linker.ResolveDescriptor(descriptor)).is_boot_dex);
        const auto client = f.New("Ltest/NdefClient;");
        const auto base = f.New("Landroid/content/Context;");
        const auto roots = f.vm.ProtectReferences(std::array{client, base});
        for (const auto* descriptor : {"Landroid/nfc/NfcAdapter$CreateNdefMessageCallback;",
                                       "Landroid/nfc/NfcAdapter$OnNdefPushCompleteCallback;"}) {
            const auto type = f.linker.ResolveDescriptor(descriptor);
            CHECK(f.linker.Class(type).is_boot_dex);
            CHECK(f.linker.Class(type).is_interface);
            CHECK(f.linker.IsAssignable(type, f.model.ObjectClass(client)));
        }
        const auto service = [&] {
            return f
                .On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                    {VmValue::Ref(f.vm.NewStringUtf8("nfc"))})
                .ref;
        };
        const auto manager = service();
        REQUIRE(manager.IsValid());
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).descriptor == "Landroid/nfc/NfcManager;");
        CHECK_FALSE(f.On(manager, "getDefaultAdapter", "()Landroid/nfc/NfcAdapter;").ref.IsValid());
        CHECK_FALSE(f.Static("Landroid/nfc/NfcAdapter;", "getDefaultAdapter",
                             "(Landroid/content/Context;)Landroid/nfc/NfcAdapter;", {VmValue::Ref(base)})
                        .ref.IsValid());
        const auto pm = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        for (const auto* feature : {"android.hardware.nfc", "android.hardware.nfc.hce"})
            CHECK(f.On(pm, "hasSystemFeature", "(Ljava/lang/String;)Z", {VmValue::Ref(f.vm.NewStringUtf8(feature))})
                      .AsInt() == 0);
        const auto no_application = f.vm.NewIntrinsicInstance("Ltest/NoApplicationContext;");
        for (const auto context : {VmObjectRef{}, no_application}) {
            const auto result =
                f.StaticOutcome("Landroid/nfc/NfcAdapter;", "getDefaultAdapter",
                                "(Landroid/content/Context;)Landroid/nfc/NfcAdapter;", {VmValue::Ref(context)});
            REQUIRE(result.exception.IsValid());
            CHECK(f.linker.Class(result.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        }
        const auto legacy =
            f.StaticOutcome("Landroid/nfc/NfcAdapter;", "getDefaultAdapter", "()Landroid/nfc/NfcAdapter;");
        REQUIRE(legacy.exception.IsValid());
        CHECK(f.linker.Class(legacy.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        CHECK(f.ledger.Unimplemented().empty());
        static_cast<void>(f.vm.CollectGarbage("nfc-no-device"));
        CHECK(service() == manager);
        CHECK_FALSE(f.On(manager, "getDefaultAdapter", "()Landroid/nfc/NfcAdapter;").ref.IsValid());
        CHECK(callbacks == 0);
    }
}

TEST_CASE("DVM-341 USB manager preserves API19 absence without transport") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.vm.SetGcIntegration(
            {{}, {}, [&f](const VmRootVisitor& visit) { VisitAndroidSessionRoots(*f.context, visit); }});
        const auto base = f.New("Landroid/content/Context;");
        const auto roots = f.vm.ProtectReferences(std::array{base});
        const auto service = [&] {
            return f
                .On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                    {VmValue::Ref(f.vm.NewStringUtf8("usb"))})
                .ref;
        };
        const auto manager = service();
        REQUIRE(manager.IsValid());
        CHECK(service() == manager);
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).is_boot_dex);
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).descriptor == "Landroid/hardware/usb/UsbManager;");
        const auto devices = f.On(manager, "getDeviceList", "()Ljava/util/HashMap;").ref;
        REQUIRE(devices.IsValid());
        CHECK(f.On(devices, "size", "()I").AsInt() == 0);
        CHECK_FALSE(f.On(manager, "getAccessoryList", "()[Landroid/hardware/usb/UsbAccessory;").ref.IsValid());
        CHECK(f.ledger.Unimplemented().empty());
        for (const auto* type : {"UsbDevice", "UsbAccessory"}) {
            const auto argument = std::string("(Landroid/hardware/usb/") + type + ";";
            CHECK(f.On(manager, "hasPermission", (argument + ")Z").c_str(), {VmValue::Ref(VmObjectRef{})}).AsInt() ==
                  0);
            const auto invalid =
                f.OnOutcome(manager, "requestPermission", (argument + "Landroid/app/PendingIntent;)V").c_str(),
                            {VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
            REQUIRE(invalid.exception.IsValid());
            CHECK(f.linker.Class(invalid.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        }
        const auto denied = f.OnOutcome(manager, "setCurrentFunction", "(Ljava/lang/String;Z)V",
                                        {VmValue::Ref(f.vm.NewStringUtf8("mtp")), VmValue::Int(1)});
        REQUIRE(denied.exception.IsValid());
        CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
        CHECK_FALSE(f.On(manager, "openAccessory",
                         "(Landroid/hardware/usb/UsbAccessory;)Landroid/os/ParcelFileDescriptor;",
                         {VmValue::Ref(VmObjectRef{})})
                        .ref.IsValid());
        const auto file =
            f.OnOutcome(manager, "setMassStorageBackingFile", "(Ljava/lang/String;)V", {VmValue::Ref(VmObjectRef{})});
        REQUIRE(file.exception.IsValid());
        CHECK(f.linker.Class(file.exception_class).descriptor == "Ljava/lang/SecurityException;");
        CHECK(f.ledger.Unimplemented().empty());
        const auto property =
            f.Static("Landroid/os/SystemProperties;", "get", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                     {VmValue::Ref(f.vm.NewStringUtf8("sys.usb.config")), VmValue::Ref(f.vm.NewStringUtf8(""))})
                .ref;
        const auto functions = f.vm.StringUtf8(property);
        for (const auto* function : {"mtp", "adb", "rndis", "mt", ""}) {
            const auto pos = functions.find(function);
            const auto end = pos == std::string::npos ? pos : pos + std::string_view(function).size();
            const bool expected = pos != std::string::npos && (pos == 0 || functions[pos - 1] == ',') &&
                                  (end == functions.size() || functions[end] == ',');
            CHECK(f.On(manager, "isFunctionEnabled", "(Ljava/lang/String;)Z",
                       {VmValue::Ref(f.vm.NewStringUtf8(function))})
                      .AsInt() == expected);
        }
        const auto defaults =
            f.Static("Landroid/os/SystemProperties;", "get", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                     {VmValue::Ref(f.vm.NewStringUtf8("persist.sys.usb.config")), VmValue::Ref(f.vm.NewStringUtf8(""))})
                .ref;
        const auto default_functions = f.vm.StringUtf8(defaults);
        const auto comma = default_functions.find(',');
        CHECK(f.vm.StringUtf8(f.On(manager, "getDefaultFunction", "()Ljava/lang/String;").ref) ==
              (comma > 0 ? default_functions.substr(0, comma) : default_functions));
        static_cast<void>(f.vm.CollectGarbage("usb-no-device"));
        CHECK(service() == manager);
        CHECK(f.On(f.On(manager, "getDeviceList", "()Ljava/util/HashMap;").ref, "size", "()I").AsInt() == 0);
    }
}

TEST_CASE("DVM-136 API 19 OrientationEventListener preserves absent sensor semantics") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::int32_t orientation_callbacks{};
        auto listener =
            IntrinsicClassBuilder::Class("Ltest/OrientationListener;", "Landroid/view/OrientationEventListener;");
        listener.OverrideMethod("onOrientationChanged", "(I)V", [&orientation_callbacks](IntrinsicContext&) {
            ++orientation_callbacks;
            return VmValue::Void();
        });
        AndroidValueVm fixture(backend, {std::move(listener).Build()});

        const auto orientation_type = fixture.linker.ResolveDescriptor("Landroid/view/OrientationEventListener;");
        CHECK(fixture.linker.Class(orientation_type).is_boot_dex);
        const auto implementation_type =
            fixture.linker.ResolveDescriptor("Landroid/view/OrientationEventListener$SensorEventListenerImpl;");
        CHECK(fixture.linker.Class(implementation_type).is_boot_dex);

        const auto context = fixture.New("Landroid/content/Context;");
        const auto object = fixture.vm.NewIntrinsicInstance("Ltest/OrientationListener;");
        const auto constructor =
            fixture.linker.FindDirectMethod(orientation_type, "<init>", "(Landroid/content/Context;)V");
        REQUIRE(constructor.has_value());
        const std::array constructor_arguments{VmValue::Ref(object), VmValue::Ref(context)};
        const auto constructed = fixture.vm.Call(*constructor, constructor_arguments);
        REQUIRE_MESSAGE(!constructed.exception.IsValid(), constructed.exception_message);

        CHECK(fixture.On(object, "canDetectOrientation", "()Z").AsInt() == 0);
        static_cast<void>(fixture.On(object, "enable", "()V"));
        static_cast<void>(fixture.On(object, "enable", "()V"));
        static_cast<void>(fixture.On(object, "disable", "()V"));
        CHECK(orientation_callbacks == 0);
    }
}

TEST_CASE("DVM-156 ROM LocationManager queries and registers on a device with location off") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::vector<std::string> disabled;
        int location_callbacks = 0;
        auto listener = IntrinsicClassBuilder::Class("Ltest/LocationListener;", "Ljava/lang/Object;",
                                                     {"Landroid/location/LocationListener;"});
        listener.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        listener.VirtualMethod("onLocationChanged", "(Landroid/location/Location;)V", [&](IntrinsicContext&) {
            ++location_callbacks;
            return VmValue::Void();
        });
        listener.VirtualMethod("onStatusChanged", "(Ljava/lang/String;ILandroid/os/Bundle;)V",
                               [](IntrinsicContext&) { return VmValue::Void(); });
        listener.VirtualMethod("onProviderEnabled", "(Ljava/lang/String;)V",
                               [](IntrinsicContext&) { return VmValue::Void(); });
        listener.VirtualMethod("onProviderDisabled", "(Ljava/lang/String;)V", [&](IntrinsicContext& call) {
            disabled.push_back(call.vm.StringUtf8(call.arguments[0].ref));
            return VmValue::Void();
        });

        AndroidValueVm f(backend, {std::move(listener).Build()});
        f.context->package_name = "fixture";
        f.vm.SetGcIntegration(
            {{}, {}, [&f](const VmRootVisitor& visit) { VisitAndroidSessionRoots(*f.context, visit); }});
        const auto str = [&](std::string_view s) { return VmValue::Ref(f.vm.NewStringUtf8(s)); };
        const auto null = VmValue::Ref(VmObjectRef{});
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager =
            f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {str("location")}).ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        REQUIRE(manager.IsValid());
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).is_boot_dex);
        CHECK(f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {str("location")}).ref ==
              manager);
        const auto service = f.Static("Landroid/os/ServiceManager;", "getService",
                                      "(Ljava/lang/String;)Landroid/os/IBinder;", {str("location")})
                                 .ref;
        const auto service_root = f.vm.ProtectReferences(std::array{service});
        const auto criteria = f.New("Landroid/location/Criteria;");
        const auto criteria_root = f.vm.ProtectReferences(std::array{criteria});
        const auto list = [&](VmObjectRef items) {
            const auto root = f.vm.ProtectReferences(std::array{items});
            std::vector<std::string> names;
            const auto count = f.On(items, "size", "()I").AsInt();
            for (int i = 0; i < count; ++i)
                names.push_back(f.vm.StringUtf8(f.On(items, "get", "(I)Ljava/lang/Object;", {VmValue::Int(i)}).ref));
            return names;
        };
        const auto providers = [&](bool enabled) {
            return list(f.On(manager, "getProviders", "(Z)Ljava/util/List;", {VmValue::Int(enabled)}).ref);
        };
        const auto best = [&](bool enabled) {
            return f
                .On(manager, "getBestProvider", "(Landroid/location/Criteria;Z)Ljava/lang/String;",
                    {VmValue::Ref(criteria), VmValue::Int(enabled)})
                .ref;
        };
        const auto fail = [&](const VmCallOutcome& outcome, std::string_view type) {
            REQUIRE_MESSAGE(outcome.exception.IsValid(), outcome.exception_message);
            CHECK(f.linker.Class(outcome.exception_class).descriptor == type);
        };
        constexpr auto kSecurity = "Ljava/lang/SecurityException;";
        constexpr auto kBadArgument = "Ljava/lang/IllegalArgumentException;";
        constexpr auto kProviderBool = "(Ljava/lang/String;)Z";
        const auto callback = f.New("Ltest/LocationListener;");
        const auto callback_root = f.vm.ProtectReferences(std::array{callback});
        const auto subscribe = [&](std::string_view name, int interval) {
            return f.OnOutcome(
                manager, "requestLocationUpdates",
                "(Ljava/lang/String;JFLandroid/location/LocationListener;Landroid/os/Looper;)V",
                {str(name), VmValue::Long(interval), VmValue::Float(0.0F), VmValue::Ref(callback), null});
        };

        CHECK(list(f.On(manager, "getAllProviders", "()Ljava/util/List;").ref) ==
              std::vector<std::string>{"passive", "gps", "network"});
        CHECK(providers(false).empty());
        fail(subscribe("network", 0), kSecurity);
        fail(f.OnOutcome(manager, "isProviderEnabled", kProviderBool, {str("gps")}), kSecurity);

        f.context->granted_permissions = {"android.permission.ACCESS_COARSE_LOCATION"};
        CHECK(providers(false) == std::vector<std::string>{"network"});
        CHECK(providers(true).empty());
        CHECK_FALSE(best(true).IsValid());
        CHECK(f.vm.StringUtf8(best(false)) == "network");
        fail(subscribe("gps", 0), kSecurity);

        f.context->granted_permissions = {"android.permission.ACCESS_FINE_LOCATION"};
        CHECK(providers(true) == std::vector<std::string>{"passive"});
        CHECK(f.vm.StringUtf8(best(true)) == "passive");
        CHECK(f.vm.StringUtf8(best(false)) == "gps");
        for (const auto& [name, enabled] :
             std::array{std::pair{"gps", false}, std::pair{"network", false}, std::pair{"passive", true}}) {
            CHECK(f.On(manager, "isProviderEnabled", kProviderBool, {str(name)}).AsInt() == enabled);
            CHECK(f.On(service, "providerMeetsCriteria", "(Ljava/lang/String;Landroid/location/Criteria;)Z",
                       {str(name), VmValue::Ref(criteria)})
                      .AsInt() == (std::string_view(name) != "passive"));
        }
        const auto properties =
            f.On(service, "getProviderProperties",
                 "(Ljava/lang/String;)Lcom/android/internal/location/ProviderProperties;", {str("network")})
                .ref;
        REQUIRE(properties.IsValid());
        for (const auto& [field, expected] : std::array{
                 std::pair{"mRequiresNetwork", true},
                 std::pair{"mRequiresSatellite", false},
                 std::pair{"mRequiresCell", true},
                 std::pair{"mHasMonetaryCost", false},
                 std::pair{"mSupportsAltitude", false},
                 std::pair{"mSupportsSpeed", false},
                 std::pair{"mSupportsBearing", false},
             }) {
            const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(properties), field, "Z");
            REQUIRE(id.has_value());
            CHECK(f.model.InstanceSlots(properties)[f.linker.Field(*id).slot].bits == static_cast<unsigned>(expected));
        }
        f.On(criteria, "setAccuracy", "(I)V", {VmValue::Int(1)});
        CHECK(f.On(service, "providerMeetsCriteria", "(Ljava/lang/String;Landroid/location/Criteria;)Z",
                   {str("network"), VmValue::Ref(criteria)})
                  .AsInt() == 0);
        CHECK_FALSE(
            f.On(manager, "getLastKnownLocation", "(Ljava/lang/String;)Landroid/location/Location;", {str("gps")})
                .ref.IsValid());
        fail(subscribe("unknown", 0), kBadArgument);

        auto& registrations = f.context->location_registrations;
        for (const auto interval : {1000, 2000}) {
            const auto result = subscribe("network", interval);
            REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
            REQUIRE(registrations.receivers.size() == 1);
            const auto& requests = registrations.receivers.begin()->second.requests;
            REQUIRE(requests.size() == 1);
            static_cast<void>(f.vm.CollectGarbage("dvm156-retained-request"));
            CHECK(f.On(requests.at("network"), "getInterval", "()J").AsLong() == interval);
            REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context).has_value());
        }
        REQUIRE_FALSE(subscribe("gps", 3000).exception.IsValid());
        REQUIRE(registrations.receivers.size() == 1);
        CHECK(registrations.receivers.begin()->second.requests.size() == 2);
        for (int i = 0; i < 2; ++i)
            f.On(manager, "removeUpdates", "(Landroid/location/LocationListener;)V", {VmValue::Ref(callback)});
        CHECK(registrations.receivers.empty());
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context).has_value());
        CHECK(disabled == std::vector<std::string>{"network", "network", "gps"});
        CHECK(location_callbacks == 0);

        fail(f.OnOutcome(service, "removeTestProvider", "(Ljava/lang/String;)V", {str("gps")}), kSecurity);
        fail(f.OnOutcome(service, "reportLocation", "(Landroid/location/Location;Z)V", {null, VmValue::Int(0)}),
             kSecurity);
        fail(f.OnOutcome(service, "sendNiResponse", "(II)Z", {VmValue::Int(0), VmValue::Int(0)}), kSecurity);
        constexpr auto kExtraCommand = "(Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Z";
        fail(f.OnOutcome(service, "sendExtraCommand", kExtraCommand, {str("gps"), str("force_time_injection"), null}),
             kSecurity);
        f.context->granted_permissions.insert("android.permission.ACCESS_LOCATION_EXTRA_COMMANDS");
        CHECK(
            f.On(service, "sendExtraCommand", kExtraCommand, {str("gps"), str("force_time_injection"), null}).AsInt() ==
            1);
        CHECK(
            f.On(service, "sendExtraCommand", kExtraCommand, {str("gps"), str("force_xtra_injection"), null}).AsInt() ==
            0);

        const auto resolver = f.On(base, "getContentResolver", "()Landroid/content/ContentResolver;").ref;
        const auto resolver_root = f.vm.ProtectReferences(std::array{resolver});
        for (const auto& [key, value] :
             std::array{std::pair{"location_providers_allowed", ""}, std::pair{"location_mode", "0"},
                        std::pair{"allow_mock_location", "0"}}) {
            const auto result = f.Static("Landroid/provider/Settings$Secure;", "getString",
                                         "(Landroid/content/ContentResolver;Ljava/lang/String;)Ljava/lang/String;",
                                         {VmValue::Ref(resolver), str(key)})
                                    .ref;
            CHECK(f.vm.StringUtf8(result) == value);
        }
        for (const auto* name : {"gps", "network", "passive"}) {
            // Secure checks the allow-list; LMS separately force-enables passive.
            CHECK(f.Static("Landroid/provider/Settings$Secure;", "isLocationProviderEnabled",
                           "(Landroid/content/ContentResolver;Ljava/lang/String;)Z",
                           {VmValue::Ref(resolver), str(name)})
                      .AsInt() == 0);
        }

        const auto intent = f.New("Landroid/content/Intent;");
        const auto operation =
            f.Static("Landroid/app/PendingIntent;", "getBroadcast",
                     "(Landroid/content/Context;ILandroid/content/Intent;I)Landroid/app/PendingIntent;",
                     {VmValue::Ref(base), VmValue::Int(4), VmValue::Ref(intent), VmValue::Int(0)})
                .ref;
        const auto operation_root = f.vm.ProtectReferences(std::array{operation});
        const auto request = f.New("Landroid/location/LocationRequest;");
        const auto request_root = f.vm.ProtectReferences(std::array{request});
        f.On(request, "setProvider", "(Ljava/lang/String;)Landroid/location/LocationRequest;", {str("network")});
        constexpr auto kRequest = "(Landroid/location/LocationRequest;Landroid/location/ILocationListener;"
                                  "Landroid/app/PendingIntent;Ljava/lang/String;)V";
        fail(f.OnOutcome(service, "requestLocationUpdates", kRequest,
                         {null, null, VmValue::Ref(operation), str("fixture")}),
             kBadArgument);  // DEFAULT_LOCATION_REQUEST names fused, which this device omits.
        fail(f.OnOutcome(service, "requestLocationUpdates", kRequest,
                         {VmValue::Ref(request), null, VmValue::Ref(operation), str("fixture")}),
             "Ljava/lang/UnsupportedOperationException;");
        CHECK(registrations.receivers.empty());
        const auto hits = f.ledger.Unimplemented();
        REQUIRE(hits.size() == 1);
        CHECK(hits.front().id == "dexvm.location_pending_intent_delivery");

        constexpr auto kGeofence = "(Landroid/location/LocationRequest;Landroid/location/Geofence;"
                                   "Landroid/app/PendingIntent;Ljava/lang/String;)V";
        for (int i = 0; i < 2; ++i) {
            const auto fence =
                f.Static("Landroid/location/Geofence;", "createCircle", "(DDF)Landroid/location/Geofence;",
                         {VmValue::Double(0), VmValue::Double(0), VmValue::Float(10)})
                    .ref;
            const auto fence_root = f.vm.ProtectReferences(std::array{fence});
            f.On(service, "requestGeofence", kGeofence,
                 {null, VmValue::Ref(fence), VmValue::Ref(operation), str("fixture")});
        }
        CHECK(registrations.geofences.size() == 1);
        f.On(service, "removeGeofence", "(Landroid/location/Geofence;Landroid/app/PendingIntent;Ljava/lang/String;)V",
             {null, VmValue::Ref(operation), str("fixture")});
        CHECK(registrations.geofences.empty());
    }
}

TEST_CASE("Local device services enforce permissions and retain session changes") {
    AndroidValueVm f;
    const auto string = [&](const char* value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
    const auto service = [&](const char* name) {
        return f
            .Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                    {string(name)})
            .ref;
    };
    const auto denied = [&](const VmCallOutcome& outcome) {
        REQUIRE_MESSAGE(outcome.exception.IsValid(), outcome.exception_message);
        CHECK(f.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/SecurityException;");
    };
    const auto null = VmValue::Ref(VmObjectRef{});
    const auto zero = VmValue::Int(0);
    const auto one = VmValue::Int(1);
    const auto power = service("power");
    CHECK(f.On(power, "isScreenOn", "()Z").AsInt() == f.context->device_state.power.screen_on);
    denied(f.OnOutcome(power, "reboot", "(ZLjava/lang/String;Z)V", {zero, null, zero}));
    const auto token = f.New("Landroid/os/Binder;");
    const auto token_root = f.vm.ProtectReferences(std::array{token});
    constexpr auto acquire = "(Landroid/os/IBinder;ILjava/lang/String;Ljava/lang/String;Landroid/os/WorkSource;)V";
    denied(f.OnOutcome(power, "acquireWakeLock", acquire, {VmValue::Ref(token), one, string("fixture"), null, null}));
    f.context->granted_permissions.insert("android.permission.WAKE_LOCK");
    f.On(power, "acquireWakeLock", acquire, {VmValue::Ref(token), one, string("fixture"), null, null});
    CHECK(f.context->device_state.power.wake_locks.contains(token));
    f.On(power, "releaseWakeLock", "(Landroid/os/IBinder;I)V", {VmValue::Ref(token), zero});
    CHECK(f.context->device_state.power.wake_locks.empty());

    const auto audio = service("audio");
    const auto stream = VmValue::Int(3);
    CHECK(f.On(audio, "getStreamVolume", "(I)I", {stream}).AsInt() == 15);
    CHECK(f.On(audio, "getStreamMaxVolume", "(I)I", {stream}).AsInt() == 15);
    f.On(audio, "setStreamVolume", "(IIILjava/lang/String;)V", {stream, one, zero, null});
    CHECK(f.On(audio, "getStreamVolume", "(I)I", {stream}).AsInt() == 1);
    f.On(audio, "setRingerMode", "(I)V", {zero});
    CHECK(f.On(audio, "getRingerMode", "()I").AsInt() == 0);
    denied(f.OnOutcome(audio, "setRingtonePlayer", "(Landroid/media/IRingtonePlayer;)V", {null}));

    const auto content = service("content");
    denied(f.OnOutcome(content, "setMasterSyncAutomatically", "(Z)V", {one}));
    f.context->granted_permissions.insert("android.permission.READ_SYNC_SETTINGS");
    CHECK_FALSE(f.On(content, "getMasterSyncAutomatically", "()Z").AsInt());
    f.context->granted_permissions.insert("android.permission.WRITE_SYNC_SETTINGS");
    f.On(content, "setMasterSyncAutomatically", "(Z)V", {one});
    CHECK(f.On(content, "getMasterSyncAutomatically", "()Z").AsInt());

    const auto mount = service("mount");
    CHECK_FALSE(f.On(mount, "isObbMounted", "(Ljava/lang/String;)Z", {string("/sdcard/test.obb")}).AsInt());
    denied(f.OnOutcome(mount, "formatVolume", "(Ljava/lang/String;)I", {string("/sdcard")}));
    const auto obb =
        f.OnOutcome(mount, "mountObb",
                    "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/os/storage/IObbActionListener;I)V",
                    {null, null, null, null, zero});
    REQUIRE(obb.exception.IsValid());
    CHECK(f.linker.Class(obb.exception_class).descriptor == "Ljava/lang/NullPointerException;");

    const auto usb = service("usb");
    CHECK_FALSE(f.On(usb, "getCurrentAccessory", "()Landroid/hardware/usb/UsbAccessory;").ref.IsValid());
    denied(f.OnOutcome(usb, "denyUsbDebugging", "()V"));
    const auto accessibility = service("accessibility");
    const auto enabled =
        f.On(accessibility, "getEnabledAccessibilityServiceList", "(II)Ljava/util/List;", {one, zero}).ref;
    CHECK(f.On(enabled, "size", "()I").AsInt() == 0);
    denied(f.OnOutcome(accessibility, "temporaryEnableAccessibilityStateUntilKeyguardRemoved",
                       "(Landroid/content/ComponentName;Z)V", {null, zero}));
    const auto text = service("textservices");
    CHECK_FALSE(f.On(text, "isSpellCheckerEnabled", "()Z").AsInt());
    denied(f.OnOutcome(text, "setSpellCheckerEnabled", "(Z)V", {one}));
    denied(f.OnOutcome(service("backup"), "isBackupEnabled", "()Z"));
    const auto activity = service("activity");
    denied(f.OnOutcome(activity, "forceStopPackage", "(Ljava/lang/String;I)V", {null, zero}));
    denied(f.OnOutcome(activity, "killBackgroundProcesses", "(Ljava/lang/String;I)V", {null, zero}));
    denied(f.OnOutcome(activity, "killAllBackgroundProcesses", "()V"));
    f.context->granted_permissions.insert("android.permission.RESTART_PACKAGES");
    f.On(activity, "killBackgroundProcesses", "(Ljava/lang/String;I)V", {null, zero});
    denied(f.OnOutcome(activity, "killAllBackgroundProcesses", "()V"));
    f.context->granted_permissions.erase("android.permission.RESTART_PACKAGES");
    f.context->granted_permissions.insert("android.permission.KILL_BACKGROUND_PROCESSES");
    f.On(activity, "killBackgroundProcesses", "(Ljava/lang/String;I)V", {null, zero});
    f.On(activity, "killAllBackgroundProcesses", "()V");
    f.context->granted_permissions.erase("android.permission.KILL_BACKGROUND_PROCESSES");
    denied(f.OnOutcome(service("package"), "enterSafeMode", "()V"));
    denied(f.OnOutcome(service("phone"), "setRadioPower", "(Z)Z", {one}));
    CHECK(f.On(service("phone"), "getDataState", "()I").AsInt() == f.context->device_state.telephony.data_state);
    denied(f.OnOutcome(service("iphonesubinfo"), "getCompleteVoiceMailNumber", "()Ljava/lang/String;"));
}

TEST_CASE("ROM AppOpsManager uses the local AppOps service") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->requested_permissions.emplace_back("android.permission.GET_APP_OPS_STATS");
        f.context->requested_permissions.emplace_back("android.permission.UPDATE_APP_OPS_STATS");
        const auto context = f.New("Landroid/content/Context;");
        const auto manager = f.On(context, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                                  {VmValue::Ref(f.vm.NewStringUtf8("appops"))})
                                 .ref;
        REQUIRE(manager.IsValid());
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto package_ref = f.vm.NewStringUtf8(f.context->package_name);
        const auto package_root = f.vm.ProtectReferences(std::array{package_ref});
        const auto package = VmValue::Ref(package_ref);
        const auto uid = VmValue::Int(static_cast<std::int32_t>(f.context->application_uid));
        const auto expect_exception = [&](const VmCallOutcome& outcome, const char* type) {
            CHECK_MESSAGE((outcome.exception.IsValid() && f.linker.Class(outcome.exception_class).descriptor == type),
                          outcome.exception_message);
        };
        f.On(manager, "checkPackage", "(ILjava/lang/String;)V", {uid, package});
        expect_exception(f.OnOutcome(manager, "checkPackage", "(ILjava/lang/String;)V",
                                     {uid, VmValue::Ref(f.vm.NewStringUtf8("fixture.missing"))}),
                         "Ljava/lang/SecurityException;");

        const auto location = VmValue::Int(0);    // OP_COARSE_LOCATION
        const auto write_sms = VmValue::Int(15);  // OP_WRITE_SMS
        constexpr auto kOpQuery = "(IILjava/lang/String;)I";
        CHECK(f.On(manager, "checkOp", kOpQuery, {location, uid, package}).AsInt() == 0);   // MODE_ALLOWED
        CHECK(f.On(manager, "checkOp", kOpQuery, {write_sms, uid, package}).AsInt() == 1);  // MODE_IGNORED
        const auto invalid = f.OnOutcome(manager, "checkOp", kOpQuery, {VmValue::Int(999), uid, package});
        expect_exception(invalid, "Ljava/lang/IllegalArgumentException;");
        CHECK(invalid.exception_message == "Bad operation #999");

        const auto all_ops = VmValue::Ref(VmObjectRef{});
        expect_exception(f.OnOutcome(manager, "getPackagesForOps", "([I)Ljava/util/List;", {all_ops}),
                         "Ljava/lang/SecurityException;");
        expect_exception(f.OnOutcome(manager, "getOpsForPackage", "(ILjava/lang/String;[I)Ljava/util/List;",
                                     {uid, package, all_ops}),
                         "Ljava/lang/SecurityException;");
        expect_exception(f.OnOutcome(manager, "resetAllModes", "()V"), "Ljava/lang/SecurityException;");

        CHECK(f.On(manager, "startOp", kOpQuery, {location, uid, package}).AsInt() == 0);
        constexpr auto kFinishOp = "(IILjava/lang/String;)V";
        f.On(manager, "finishOp", kFinishOp, {location, uid, package});
        expect_exception(f.OnOutcome(manager, "finishOp", kFinishOp, {location, uid, package}),
                         "Ljava/lang/IllegalStateException;");
    }
}

TEST_CASE("ROM UserManager uses the local owner and application restrictions") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->requested_permissions.emplace_back("android.permission.MANAGE_USERS");
        const auto base = f.New("Landroid/content/Context;");
        const auto string = [&](const char* text) { return VmValue::Ref(f.vm.NewStringUtf8(text)); };
        const auto manager =
            f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {string("user")}).ref;
        REQUIRE(manager.IsValid());
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});

        const auto package = VmValue::Ref(f.vm.NewStringUtf8(f.context->package_name));
        const auto package_root = f.vm.ProtectReferences(std::array{package.ref});
        const auto owner = f.New("Landroid/os/UserHandle;", "(I)V", {VmValue::Int(0)});
        const auto key = string("choices");
        const auto roots = f.vm.ProtectReferences(std::array{owner, key.ref});
        constexpr auto kGetRestrictions = "(Ljava/lang/String;)Landroid/os/Bundle;";
        const auto get = [&] { return f.On(manager, "getApplicationRestrictions", kGetRestrictions, {package}).ref; };
        const auto initial = get();
        const auto initial_root = f.vm.ProtectReferences(std::array{initial});
        CHECK(f.On(initial, "isEmpty", "()Z").AsInt() == 1);
        CHECK(get() != initial);
        const auto global = f.On(manager, "getUserRestrictions", "()Landroid/os/Bundle;").ref;
        CHECK(f.On(global, "isEmpty", "()Z").AsInt() == 1);
        CHECK(f.On(manager, "getSerialNumberForUser", "(Landroid/os/UserHandle;)J", {VmValue::Ref(owner)}).AsLong() ==
              0);

        const auto bundle = f.New("Landroid/os/Bundle;");
        const auto bundle_root = f.vm.ProtectReferences(std::array{bundle});
        const auto values = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Ljava/lang/String;"),
                                                   f.linker.ResolveDescriptor("Ljava/lang/String;"), 1);
        const auto value_root = f.vm.ProtectReferences(std::array{values});
        f.model.SetObjectElement(values, 0, string("saved").ref);
        f.On(bundle, "putStringArray", "(Ljava/lang/String;[Ljava/lang/String;)V", {key, VmValue::Ref(values)});
        f.On(manager, "setApplicationRestrictions", "(Ljava/lang/String;Landroid/os/Bundle;Landroid/os/UserHandle;)V",
             {package, VmValue::Ref(bundle), VmValue::Ref(owner)});
        f.model.SetObjectElement(values, 0, string("changed input").ref);
        static_cast<void>(f.vm.CollectGarbage("app-restrictions-snapshot"));
        const auto get_choices = [&] {
            return f.On(get(), "getStringArray", "(Ljava/lang/String;)[Ljava/lang/String;", {key}).ref;
        };
        const auto first = get_choices();
        const auto first_root = f.vm.ProtectReferences(std::array{first});
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(first, 0)) == "saved");
        f.model.SetObjectElement(first, 0, string("changed output").ref);
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(get_choices(), 0)) == "saved");

        const auto denied = [&](const VmCallOutcome& outcome, const char* message) {
            REQUIRE_MESSAGE(outcome.exception.IsValid(), outcome.exception_message);
            CHECK(f.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/SecurityException;");
            CHECK(outcome.exception_message == message);
        };
        denied(f.OnOutcome(manager, "getUsers", "()Ljava/util/List;"),
               "You need MANAGE_USERS permission to: query users");
        denied(f.OnOutcome(manager, "getApplicationRestrictions", kGetRestrictions, {string("fixture.missing")}),
               "You need MANAGE_USERS permission to: Only system can get restrictions for other users/apps");
    }
}

TEST_CASE("ROM DropBoxManager filters local entries and denies log reads") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->requested_permissions.emplace_back("android.permission.READ_LOGS");
        f.context->preferences["__android.settings.global"].emplace("dropbox:fixture.disabled",
                                                                    std::string("disabled"));
        const auto base = f.New("Landroid/content/Context;");
        f.context->application_base_context = base;
        const auto string = [&](const char* text) { return VmValue::Ref(f.vm.NewStringUtf8(text)); };
        const auto manager =
            f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {string("dropbox")}).ref;
        REQUIRE(manager.IsValid());
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        constexpr auto kQueryTag = "(Ljava/lang/String;)Z";
        const auto tag = string("fixture.enabled");
        const auto tag_root = f.vm.ProtectReferences(std::array{tag.ref});
        CHECK(f.On(manager, "isTagEnabled", kQueryTag, {tag}).AsInt() == 1);
        CHECK(f.On(manager, "isTagEnabled", kQueryTag, {string("fixture.disabled")}).AsInt() == 0);
        f.On(manager, "addText", "(Ljava/lang/String;Ljava/lang/String;)V", {tag, string("text")});

        // DropBoxManager's public entry points cannot pass an IS_EMPTY entry to the service.
        const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(manager), "mService",
                                                       "Lcom/android/internal/os/IDropBoxManagerService;");
        REQUIRE(field.has_value());
        const auto service = VmObjectRef{f.model.InstanceSlots(manager)[f.linker.Field(*field).slot].bits};
        const auto entry =
            f.New("Landroid/os/DropBoxManager$Entry;", "(Ljava/lang/String;J)V", {tag, VmValue::Long(0)});
        const auto empty = f.OnOutcome(service, "add", "(Landroid/os/DropBoxManager$Entry;)V", {VmValue::Ref(entry)});
        REQUIRE(empty.exception.IsValid());
        CHECK(f.linker.Class(empty.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");

        const auto read = f.OnOutcome(manager, "getNextEntry", "(Ljava/lang/String;J)Landroid/os/DropBoxManager$Entry;",
                                      {tag, VmValue::Long(0)});
        REQUIRE(read.exception.IsValid());
        CHECK(f.linker.Class(read.exception_class).descriptor == "Ljava/lang/SecurityException;");
        CHECK(read.exception_message == "READ_LOGS permission required");
    }
}

TEST_CASE("Local AIDL coverage tracks unbound abstract methods") {
    AndroidValueVm f;
    constexpr std::string_view prefix = "Lorg/ogplay/framework/";
    bool checked_location = false, checked_accounts = false;
    for (const auto id : f.linker.AllClasses()) {
        const auto descriptor = f.linker.Class(id).descriptor;
        if (!std::string_view(descriptor).starts_with("Lorg/ogplay/framework/Local")) continue;
        const auto type = f.linker.ResolveDescriptor(descriptor);
        const auto& linked = f.linker.Class(type);
        const auto name = std::string_view(descriptor).substr(prefix.size(), descriptor.size() - prefix.size() - 1);
        checked_location |= name == "LocalLocationService";
        checked_accounts |= name == "LocalAccountService";
        std::set<std::string> gaps;
        const auto check_contract = [&](DexClassId owner) {
            for (const auto method_id : f.linker.Class(owner).own_virtual_methods) {
                const auto& method = f.linker.Method(method_id);
                if (!(method.access_flags & kAccAbstract)) continue;
                const auto slot = f.linker.FindVtableIndex(type, method.name, method.descriptor);
                if (!slot || (f.linker.Method(linked.vtable[*slot]).access_flags & kAccAbstract))
                    gaps.insert(method.name + method.descriptor);
            }
        };
        for (const auto interface : linked.interfaces)
            check_contract(interface);
        for (auto parent = linked.super; parent; parent = f.linker.Class(*parent).super)
            check_contract(*parent);

        if (!gaps.empty()) {
            std::string missing;
            for (const auto& gap : gaps)
                missing += "\n" + descriptor + "->" + gap;
            CHECK_MESSAGE(gaps.empty(), missing);
        }
    }
    CHECK(checked_location);
    CHECK(checked_accounts);
}

TEST_CASE("DVM-166 keyguard facade reads the replaceable platform snapshot") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm fixture(backend);
        const auto context = fixture.New("Landroid/content/Context;");
        const auto service_name = fixture.vm.NewStringUtf8("keyguard");
        const auto manager =
            fixture
                .On(context, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {VmValue::Ref(service_name)})
                .ref;
        REQUIRE(manager.IsValid());
        CHECK(fixture.model.ObjectClass(manager) == fixture.linker.ResolveDescriptor("Landroid/app/KeyguardManager;"));
        CHECK(fixture.On(manager, "isKeyguardLocked", "()Z").AsInt() == 0);
        CHECK(fixture.On(manager, "isKeyguardSecure", "()Z").AsInt() == 0);
        CHECK(fixture.On(manager, "inKeyguardRestrictedInputMode", "()Z").AsInt() == 0);

        const auto second =
            fixture
                .On(context, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {VmValue::Ref(service_name)})
                .ref;
        CHECK(second.IsValid());
        CHECK(second != manager);

        fixture.context->keyguard_state_provider = [] {
            return AndroidKeyguardState{.locked = true, .secure = true, .restricted_input = true};
        };
        CHECK(fixture.On(manager, "isKeyguardLocked", "()Z").AsInt() == 1);
        CHECK(fixture.On(manager, "isKeyguardSecure", "()Z").AsInt() == 1);
        CHECK(fixture.On(manager, "inKeyguardRestrictedInputMode", "()Z").AsInt() == 1);
    }
}

TEST_CASE("DVM-133 ContentResolver query returns null when no provider exists") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm fixture(backend);
        const auto resolver = fixture
                                  .On(fixture.New("Landroid/content/Context;"), "getContentResolver",
                                      "()Landroid/content/ContentResolver;")
                                  .ref;
        const auto uri_text = fixture.vm.NewStringUtf8("content://com.facebook.katana.provider.AttributionIdProvider");
        const auto uri =
            fixture
                .Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;", {VmValue::Ref(uri_text)})
                .ref;
        constexpr auto signature = "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;"
                                   "[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;";
        const std::vector<VmValue> absent_query{VmValue::Ref(uri), VmValue::Ref(VmObjectRef{}),
                                                VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{}),
                                                VmValue::Ref(VmObjectRef{})};
        CHECK_FALSE(fixture.On(resolver, "query", signature, absent_query).ref.IsValid());

        auto null_query = absent_query;
        null_query[0] = VmValue::Ref(VmObjectRef{});
        const auto outcome = fixture.OnOutcome(resolver, "query", signature, std::move(null_query));
        REQUIRE(outcome.exception.IsValid());
        CHECK(fixture.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/NullPointerException;");
    }
}

TEST_CASE("Activity top-level identity reports that it is not a child") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm fixture(backend);
        const auto activity = fixture.New("Landroid/app/Activity;");
        CHECK(fixture.On(activity, "isChild", "()Z").AsInt() == 0);
    }
}

TEST_CASE("DVM-241 offline connectivity distinguishes unsupported types and preserves original values") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->granted_permissions.insert("android.permission.ACCESS_NETWORK_STATE");
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto service_name = f.vm.NewStringUtf8("connectivity");
        const auto manager =
            f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", {VmValue::Ref(service_name)}).ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).is_boot_dex);
        const auto query = [&](int type) {
            return f.OnOutcome(manager, "getNetworkInfo", "(I)Landroid/net/NetworkInfo;", {VmValue::Int(type)});
        };
        const auto fail = [&](const VmCallOutcome& outcome, const char* exception) {
            REQUIRE(outcome.exception.IsValid());
            CHECK(f.linker.Class(outcome.exception_class).descriptor == exception);
        };
        for (const int type : {-1, 7, 9, 13, 15}) {
            const auto result = query(type);
            REQUIRE_FALSE(result.exception.IsValid());
            CHECK_FALSE(result.value.ref.IsValid());
        }
        CHECK(f.Static("Landroid/net/ConnectivityManager;", "isNetworkTypeValid", "(I)Z", {VmValue::Int(14)}).AsInt() ==
              1);
        CHECK(f.Static("Landroid/net/ConnectivityManager;", "isNetworkTypeValid", "(I)Z", {VmValue::Int(15)}).AsInt() ==
              0);
        const auto result = query(1);
        REQUIRE_FALSE(result.exception.IsValid());
        REQUIRE(result.value.ref.IsValid());
        const auto info = result.value.ref;
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        CHECK(f.linker.Class(f.model.ObjectClass(info)).is_boot_dex);
        CHECK_FALSE(f.On(info, "isConnected", "()Z").AsInt());
        CHECK_FALSE(f.On(info, "isConnectedOrConnecting", "()Z").AsInt());
        CHECK_FALSE(f.On(info, "isAvailable", "()Z").AsInt());
        CHECK(f.On(info, "getType", "()I").AsInt() == 1);
        CHECK(f.On(info, "getSubtype", "()I").AsInt() == 0);
        CHECK(f.vm.StringUtf8(f.On(info, "getTypeName", "()Ljava/lang/String;").ref) == "WIFI");
        const auto state = f.On(info, "getState", "()Landroid/net/NetworkInfo$State;").ref;
        CHECK(f.vm.StringUtf8(f.On(state, "name", "()Ljava/lang/String;").ref) == "DISCONNECTED");
        CHECK(f.On(info, "getReason", "()Ljava/lang/String;").ref == VmObjectRef{});
        const auto all = f.On(manager, "getAllNetworkInfo", "()[Landroid/net/NetworkInfo;").ref;
        const auto all_root = f.vm.ProtectReferences(std::array{all});
        REQUIRE(all.IsValid());
        const std::array expected_types{0, 1, 2, 3, 4, 5, 10, 11, 12, 14};
        REQUIRE(f.model.ArrayLength(all) == expected_types.size());
        for (std::size_t i = 0; i < expected_types.size(); ++i) {
            const auto expected_type = expected_types[i];
            CHECK(f.On(manager, "isNetworkSupported", "(I)Z", {VmValue::Int(expected_type)}).AsInt());
            const auto network = f.model.GetObjectElement(all, static_cast<JniSize>(i));
            CHECK(f.On(network, "getType", "()I").AsInt() == expected_type);
            if (expected_type != 1) {
                CHECK(f.On(network, "getSubtype", "()I").AsInt() == 0);
                CHECK(f.vm.StringUtf8(f.On(network, "getSubtypeName", "()Ljava/lang/String;").ref) == "UNKNOWN");
                CHECK_FALSE(f.On(network, "isAvailable", "()Z").AsInt());
            }
        }
        const auto listed = f.model.GetObjectElement(all, 1);
        CHECK(f.On(listed, "getType", "()I").AsInt() == 1);
        CHECK(f.On(listed, "getState", "()Landroid/net/NetworkInfo$State;").ref == state);
        const auto copy = f.New("Landroid/net/NetworkInfo;", "(Landroid/net/NetworkInfo;)V", {VmValue::Ref(info)});
        const auto copy_root = f.vm.ProtectReferences(std::array{copy});
        CHECK(copy != info);
        CHECK_FALSE(f.On(copy, "isConnected", "()Z").AsInt());
        const auto connected = f.Static("Landroid/net/NetworkInfo$DetailedState;", "valueOf",
                                        "(Ljava/lang/String;)Landroid/net/NetworkInfo$DetailedState;",
                                        {VmValue::Ref(f.vm.NewStringUtf8("CONNECTED"))})
                                   .ref;
        f.On(copy, "setDetailedState", "(Landroid/net/NetworkInfo$DetailedState;Ljava/lang/String;Ljava/lang/String;)V",
             {VmValue::Ref(connected), VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
        CHECK(f.On(copy, "isConnected", "()Z").AsInt() == 1);
        CHECK_FALSE(f.On(info, "isConnected", "()Z").AsInt());
        const auto fresh = query(1);
        REQUIRE_FALSE(fresh.exception.IsValid());
        CHECK(fresh.value.ref != info);
        const auto fresh_root = f.vm.ProtectReferences(std::array{fresh.value.ref});
        CHECK_FALSE(f.On(fresh.value.ref, "isConnected", "()Z").AsInt());
        const auto parcel = f.Static("Landroid/os/Parcel;", "obtain", "()Landroid/os/Parcel;").ref;
        const auto parcel_root = f.vm.ProtectReferences(std::array{parcel});
        f.On(info, "writeToParcel", "(Landroid/os/Parcel;I)V", {VmValue::Ref(parcel), VmValue::Int(0)});
        f.On(parcel, "setDataPosition", "(I)V", {VmValue::Int(0)});
        const auto info_type = f.model.ObjectClass(info);
        const auto creator_field = f.linker.FindFieldRecursive(info_type, "CREATOR", "Landroid/os/Parcelable$Creator;");
        REQUIRE(creator_field.has_value());
        const auto creator = VmObjectRef{f.linker.Class(info_type).static_storage[f.linker.Field(*creator_field).slot]};
        const auto roundtrip =
            f.On(creator, "createFromParcel", "(Landroid/os/Parcel;)Ljava/lang/Object;", {VmValue::Ref(parcel)}).ref;
        const auto roundtrip_root = f.vm.ProtectReferences(std::array{roundtrip});
        CHECK_FALSE(f.On(roundtrip, "isConnected", "()Z").AsInt());
        CHECK(f.On(roundtrip, "getState", "()Landroid/net/NetworkInfo$State;").ref == state);
        CHECK(f.On(roundtrip, "getType", "()I").AsInt() == 1);
        f.On(parcel, "recycle", "()V");
        static_cast<void>(f.vm.CollectGarbage());
        CHECK(f.vm.MarkReachable().IsMarked(info));
        CHECK_FALSE(f.On(manager, "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;").ref.IsValid());
        const auto wifi = f.On(base, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                               {VmValue::Ref(f.vm.NewStringUtf8("wifi"))})
                              .ref;
        REQUIRE(wifi.IsValid());
        const auto wifi_root = f.vm.ProtectReferences(std::array{wifi});
        fail(f.OnOutcome(wifi, "getConnectionInfo", "()Landroid/net/wifi/WifiInfo;"), "Ljava/lang/SecurityException;");
        fail(f.OnOutcome(wifi, "getWifiState", "()I"), "Ljava/lang/SecurityException;");
        f.context->granted_permissions.insert("android.permission.ACCESS_WIFI_STATE");
        CHECK(f.On(wifi, "isWifiEnabled", "()Z").AsInt());
        CHECK(f.On(wifi, "getWifiState", "()I").AsInt() == 3);
        fail(f.OnOutcome(wifi, "setWifiEnabled", "(Z)Z", {VmValue::Int(0)}), "Ljava/lang/SecurityException;");
        f.context->granted_permissions.insert("android.permission.CHANGE_WIFI_STATE");
        CHECK(f.On(wifi, "setWifiEnabled", "(Z)Z", {VmValue::Int(0)}).AsInt());
        CHECK_FALSE(f.On(wifi, "isWifiEnabled", "()Z").AsInt());
        CHECK(f.On(wifi, "setWifiEnabled", "(Z)Z", {VmValue::Int(1)}).AsInt());

        CHECK(f.vm.Network().Stack() == nullptr);
        f.context->offline_connectivity->wifi_type_supported = false;
        const auto unsupported = query(1);
        REQUIRE_FALSE(unsupported.exception.IsValid());
        CHECK_FALSE(unsupported.value.ref.IsValid());
        f.context->offline_connectivity.reset();
        fail(query(1), "Ljava/lang/UnsupportedOperationException;");
        fail(f.OnOutcome(wifi, "getWifiState", "()I"), "Ljava/lang/UnsupportedOperationException;");
        f.context->offline_connectivity = AndroidOfflineConnectivity{};
        // Online mode: the same facts with a connected Wi-Fi network at the device address.
        VirtualFileSystem online_vfs;
        net::GuestNetworkStack online(online_vfs, {.mode = net::NetworkMode::online});
        f.context->network = &online;
        const auto active = f.On(manager, "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;").ref;
        REQUIRE(active.IsValid());
        const auto active_root = f.vm.ProtectReferences(std::array{active});
        CHECK(f.On(active, "isConnected", "()Z").AsInt() == 1);
        CHECK(f.On(active, "getType", "()I").AsInt() == 1);
        CHECK(f.vm.StringUtf8(f.On(active, "getExtraInfo", "()Ljava/lang/String;").ref) == "\"OGPlay\"");
        CHECK(f.On(manager, "isActiveNetworkMetered", "()Z").AsInt() == 0);
        const auto online_wifi = query(1);
        REQUIRE_FALSE(online_wifi.exception.IsValid());
        CHECK(f.On(online_wifi.value.ref, "isConnected", "()Z").AsInt() == 1);
        const auto connection = f.On(wifi, "getConnectionInfo", "()Landroid/net/wifi/WifiInfo;").ref;
        const auto connection_root = f.vm.ProtectReferences(std::array{connection});
        CHECK(f.vm.StringUtf8(f.On(connection, "getSSID", "()Ljava/lang/String;").ref) == "\"OGPlay\"");
        // WifiInfo.getIpAddress packs the first octet in the low byte: 192.168.1.100.
        CHECK(static_cast<std::uint32_t>(f.On(connection, "getIpAddress", "()I").AsInt()) == 0x6401a8c0U);
        // Turning Wi-Fi off disconnects the device.
        CHECK(f.On(wifi, "setWifiEnabled", "(Z)Z", {VmValue::Int(0)}).AsInt());
        CHECK_FALSE(f.On(manager, "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;").ref.IsValid());
        CHECK(f.On(wifi, "setWifiEnabled", "(Z)Z", {VmValue::Int(1)}).AsInt());
        f.context->network = nullptr;
        f.context->granted_permissions.clear();
        fail(query(1), "Ljava/lang/SecurityException;");
        fail(f.OnOutcome(manager, "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;"),
             "Ljava/lang/SecurityException;");
        const auto hits = f.ledger.Unimplemented();
        REQUIRE(hits.size() == 1);
        CHECK(hits.front().id == "dexvm.connectivity_offline");
    }
}

TEST_CASE("WU7-4 ActivityManager memory classes share the VM heap limits in both backends") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto manager = f.New("Landroid/content/Context;");
        const auto root = f.vm.ProtectReferences(std::array{manager});
        const auto memory = f.On(manager, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;",
                                 {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                                .ref;
        REQUIRE(memory.IsValid());
        const auto mr = f.vm.ProtectReferences(std::array{memory});
        CHECK(f.On(memory, "getMemoryClass", "()I").AsInt() ==
              static_cast<std::int32_t>(f.model.HeapGrowthLimitBytes() / (1024U * 1024U)));
        CHECK(f.On(memory, "getLargeMemoryClass", "()I").AsInt() ==
              static_cast<std::int32_t>(f.model.MaximumHeapBytes() / (1024U * 1024U)));
        CHECK(f.Static("Landroid/app/ActivityManager;", "staticGetMemoryClass", "()I").AsInt() ==
              f.On(memory, "getMemoryClass", "()I").AsInt());
        CHECK(f.Static("Landroid/app/ActivityManager;", "staticGetLargeMemoryClass", "()I").AsInt() ==
              f.On(memory, "getLargeMemoryClass", "()I").AsInt());
    }
}

TEST_CASE("DVM-264 DEX platform service registry preserves supported absent and unsupported results") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend, {}, false, "platform_tables.dex");
        const auto context = ogplay::test::MakeRomAppContext(f.vm, f.context);
        const auto roots = f.vm.ProtectReferences(std::array{context});
        const auto service = [&](const char* name) {
            return f.StaticOutcome("Lfixture/PlatformTables;", "service",
                                   "(Landroid/content/Context;Ljava/lang/String;)Ljava/lang/Object;",
                                   {VmValue::Ref(context), VmValue::Ref(f.vm.NewStringUtf8(name))});
        };
        const auto display = service("display");
        REQUIRE_FALSE(display.exception.IsValid());
        REQUIRE(display.value.ref.IsValid());
        const auto display_root = f.vm.ProtectReferences(std::array{display.value.ref});
        CHECK(f.linker.Class(f.model.ObjectClass(display.value.ref)).descriptor ==
              "Landroid/hardware/display/DisplayManager;");
        CHECK(service("display").value.ref == display.value.ref);
        const auto screen = f.Static("Lfixture/PlatformTables;", "display",
                                     "(Landroid/hardware/display/DisplayManager;I)Landroid/view/Display;",
                                     {display.value, VmValue::Int(0)})
                                .ref;
        REQUIRE(screen.IsValid());
        CHECK(f.linker.Class(f.model.ObjectClass(screen)).is_boot_dex);
        CHECK(f.On(screen, "getDisplayId", "()I").AsInt() == 0);
        CHECK(f.On(screen, "getWidth", "()I").AsInt() == static_cast<int>(f.context->surface_width));
        const auto window = service("window");
        CHECK(f.On(window.value.ref, "getDefaultDisplay", "()Landroid/view/Display;").ref == screen);
        const auto all = f.On(display.value.ref, "getDisplays", "()[Landroid/view/Display;").ref;
        CHECK(f.model.ArrayLength(all) == 1);
        CHECK(f.model.GetObjectElement(all, 0) == screen);
        const auto presentation =
            f.On(display.value.ref, "getDisplays", "(Ljava/lang/String;)[Landroid/view/Display;",
                 {VmValue::Ref(f.vm.NewStringUtf8("android.hardware.display.category.PRESENTATION"))})
                .ref;
        CHECK(f.model.ArrayLength(presentation) == 0);
        CHECK_FALSE(f.Static("Lfixture/PlatformTables;", "display",
                             "(Landroid/hardware/display/DisplayManager;I)Landroid/view/Display;",
                             {display.value, VmValue::Int(1)})
                        .ref.IsValid());
        const auto absent = service("ogplay.nonexistent.service");
        REQUIRE_FALSE(absent.exception.IsValid());
        CHECK_FALSE(absent.value.ref.IsValid());
        const auto account = service("account");
        REQUIRE_FALSE(account.exception.IsValid());
        CHECK(account.value.ref.IsValid());
        CHECK(f.linker.Class(f.model.ObjectClass(account.value.ref)).is_boot_dex);
    }
}

TEST_CASE("Java System and Android SystemClock share the exact native monotonic and realtime reading") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        auto& process = f.context->session->Process();
        const auto clock_gettime = process.FindLibraryExport("libc.so", "clock_gettime");
        const auto gettimeofday = process.FindLibraryExport("libc.so", "gettimeofday");
        REQUIRE(clock_gettime);
        REQUIRE(gettimeofday);
        const auto guest_memory = process.GuestMemoryAccess();
        const auto storage = guest_memory.allocate(8);
        const auto native_time = [&](ogplay::memory::GuestAddress function, std::array<std::uint32_t, 4> arguments,
                                     const std::int64_t scale) {
            CHECK(process.Invoke({function, arguments, {}}).return_value == 0U);
            std::array<std::byte, 8> bytes{};
            guest_memory.read(storage, bytes);
            std::uint32_t seconds{}, remainder{};
            for (std::size_t i = 0; i < 4; ++i) {
                seconds |= std::to_integer<std::uint32_t>(bytes[i]) << (i * 8);
                remainder |= std::to_integer<std::uint32_t>(bytes[i + 4]) << (i * 8);
            }
            return seconds * scale + remainder;
        };
        const auto initial = f.context->uptime_nanos.load();
        AdvanceAndroidClock(*f.context, 16'000'000);
        CHECK(f.context->UptimeMillis() == initial / 1'000'000 + 16);
        AdvanceAndroidClock(*f.context, 1234);
        const auto now = f.Static("Ljava/lang/System;", "nanoTime", "()J").AsLong();
        CHECK(now == initial + 16'001'234);
        CHECK(f.Static("Landroid/os/SystemClock;", "elapsedRealtimeNanos", "()J").AsLong() == now);
        CHECK(f.Static("Landroid/os/SystemClock;", "uptimeMillis", "()J").AsLong() == now / 1'000'000);
        CHECK(native_time(*clock_gettime, {1, storage.Value()}, 1'000'000'000) == now);
        CHECK(native_time(*clock_gettime, {7, storage.Value()}, 1'000'000'000) == now);
        const auto wall = f.Static("Ljava/lang/System;", "currentTimeMillis", "()J").AsLong();
        CHECK(native_time(*clock_gettime, {0, storage.Value()}, 1'000'000'000) / 1'000'000 == wall);
        CHECK(native_time(*gettimeofday, {storage.Value(), 0}, 1'000'000) / 1000 == wall);
        guest_memory.release(storage, 8);
    }
}

TEST_CASE("DVM-264 DEX System properties include the frozen ROM keys and match guest uname") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend, {}, false, "platform_tables.dex");
        const auto os = f.vm.NewIntrinsicInstance("Llibcore/io/Posix;");
        const auto roots = f.vm.ProtectReferences(std::array{os});
        const auto identity = f.Static("Lfixture/PlatformTables;", "uname",
                                       "(Llibcore/io/Posix;)Llibcore/io/StructUtsname;", {VmValue::Ref(os)})
                                  .ref;
        const auto identity_root = f.vm.ProtectReferences(std::array{identity});
        for (const auto& [key, field] : std::array{std::pair{"os.name", "sysname"}, std::pair{"os.arch", "machine"},
                                                   std::pair{"os.version", "release"}}) {
            const auto value =
                f.Static("Lfixture/PlatformTables;", "property", "(Ljava/lang/String;)Ljava/lang/String;",
                         {VmValue::Ref(f.vm.NewStringUtf8(key))})
                    .ref;
            REQUIRE(value.IsValid());
            const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(identity), field, "Ljava/lang/String;");
            REQUIRE(id.has_value());
            const auto expected = VmObjectRef(f.model.InstanceSlots(identity)[f.linker.Field(*id).slot].bits);
            CHECK(f.vm.StringUtf8(value) == f.vm.StringUtf8(expected));
        }
        const auto properties = f.Static("Lfixture/PlatformTables;", "properties", "()Ljava/util/Properties;").ref;
        const auto property_root = f.vm.ProtectReferences(std::array{properties});
        // This list is extracted independently from the checked-in ROM evidence, not the runtime table.
        const auto keys = std::array{
            "android.icu.cldr.version",
            "android.icu.library.version",
            "android.icu.unicode.version",
            "file.encoding",
            "file.separator",
            "java.boot.class.path",
            "java.class.path",
            "java.class.version",
            "java.compiler",
            "java.ext.dirs",
            "java.home",
            "java.io.tmpdir",
            "java.runtime.name",
            "java.runtime.version",
            "java.specification.name",
            "java.specification.vendor",
            "java.specification.version",
            "java.vendor",
            "java.vendor.url",
            "java.version",
            "java.vm.name",
            "java.vm.specification.name",
            "java.vm.specification.vendor",
            "java.vm.specification.version",
            "java.vm.vendor",
            "java.vm.vendor.url",
            "java.vm.version",
            "line.separator",
            "os.arch",
            "os.name",
            "os.version",
            "path.separator",
            "user.home",
            "user.language",
            "user.name",
            "user.region",
        };
        for (const auto* key : keys) {
            INFO(key);
            CHECK(f.On(properties, "containsKey", "(Ljava/lang/Object;)Z", {VmValue::Ref(f.vm.NewStringUtf8(key))})
                      .AsInt() == 1);
        }
        // getProperties exposes the same live Properties object as get/setProperty.
        f.On(properties, "setProperty", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;",
             {VmValue::Ref(f.vm.NewStringUtf8("ogplay.live")), VmValue::Ref(f.vm.NewStringUtf8("updated"))});
        const auto live = f.Static("Lfixture/PlatformTables;", "property", "(Ljava/lang/String;)Ljava/lang/String;",
                                   {VmValue::Ref(f.vm.NewStringUtf8("ogplay.live"))})
                              .ref;
        CHECK(f.vm.StringUtf8(live) == "updated");
        static_cast<void>(f.vm.CollectGarbage("platform-properties"));
        CHECK(f.Static("Lfixture/PlatformTables;", "properties", "()Ljava/util/Properties;").ref == properties);
    }
}

TEST_CASE("DVM-266 ROM AppGlobals returns the default without an attached ActivityThread") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend, {}, false, "platform_tables.dex");
        CHECK(f.linker.Class(f.linker.ResolveDescriptor("Landroid/app/AppGlobals;")).is_boot_dex);
        const auto result = f.StaticOutcome("Lfixture/PlatformTables;", "coreSetting", "(Ljava/lang/String;I)I",
                                            {VmValue::Ref(f.vm.NewStringUtf8("missing")), VmValue::Int(37)});
        REQUIRE_FALSE(result.exception.IsValid());
        CHECK(result.value.AsInt() == 37);
    }
}

TEST_CASE("DVM-267 ROM Handler subclass receives a message through Looper") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend, {}, false, "platform_tables.dex");
        const auto looper = f.Static("Landroid/os/Looper;", "getMainLooper", "()Landroid/os/Looper;").ref;
        const auto listener = f.New("Lfixture/RomHandlerProbe;");
        const auto base = f.New("Landroid/os/Handler;", "(Landroid/os/Looper;)V", {VmValue::Ref(looper)});
        const auto handler = f.New("Landroid/hardware/input/InputManager$InputDeviceListenerDelegate;",
                                   "(Landroid/hardware/input/InputManager$InputDeviceListener;Landroid/os/Handler;)V",
                                   {VmValue::Ref(listener), VmValue::Ref(base)});
        f.Static("Lfixture/RomHandlerProbe;", "send", "(Landroid/os/Handler;)V", {VmValue::Ref(handler)});
        CHECK(f.Static("Lfixture/RomHandlerProbe;", "result", "()I").AsInt() == 0);
        CHECK_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
        CHECK(f.Static("Lfixture/RomHandlerProbe;", "result", "()I").AsInt() == 73);
        CHECK(f.ledger.Unimplemented().empty());
    }
}

TEST_CASE("DVM-267 ROM BroadcastReceiver subclass constructs and dispatches onReceive") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend, {}, false, "platform_tables.dex");
        const auto object = f.New("Landroid/media/MediaRouter$VolumeChangeReceiver;");
        const auto receiver =
            f.Static("Lfixture/RomReceiverProbe;", "receive",
                     "(Landroid/content/BroadcastReceiver;)Landroid/content/BroadcastReceiver;", {VmValue::Ref(object)})
                .ref;
        CHECK(receiver.IsValid());
        CHECK(f.linker.Class(f.model.ObjectClass(receiver)).descriptor ==
              "Landroid/media/MediaRouter$VolumeChangeReceiver;");
        CHECK(f.ledger.Unimplemented().empty());
    }
}

TEST_CASE("DVM-332 ContentObserver process tree dispatch and Settings changes") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        struct Event {
            VmObjectRef observer;
            bool self;
            VmObjectRef uri;
        };

        std::vector<Event> events;
        bool wants_self = false;
        auto probe = IntrinsicClassBuilder::Class("Ltest/ContentObserverProbe;", "Landroid/database/ContentObserver;");
        probe.InstanceField("mHandler", "Landroid/os/Handler;");  // A subclass shadow must not hide the ROM field.
        probe.Constructor("(Landroid/os/Handler;)V", [](IntrinsicContext& call) {
            const auto type = call.vm.Linker().ResolveDescriptor("Landroid/database/ContentObserver;");
            const auto ctor = call.vm.Linker().FindDirectMethod(type, "<init>", "(Landroid/os/Handler;)V");
            const std::array args{VmValue::Ref(call.receiver), call.arguments[0]};
            const auto result = call.vm.Call(*ctor, args);
            if (result.exception.IsValid()) call.vm.SetPendingException(result.exception);
            return VmValue::Void();
        });
        probe.OverrideMethod("deliverSelfNotifications", "()Z",
                             [&](IntrinsicContext&) { return VmValue::Int(wants_self); });
        probe.OverrideMethod("onChange", "(ZLandroid/net/Uri;)V", [&](IntrinsicContext& call) {
            events.push_back({call.receiver, call.arguments[0].AsInt() != 0, call.arguments[1].ref});
            return VmValue::Void();
        });
        AndroidValueVm f(backend, {std::move(probe).Build()});
        const auto resolver =
            f.On(f.New("Landroid/content/Context;"), "getContentResolver", "()Landroid/content/ContentResolver;").ref;
        const auto resolver_root = f.vm.ProtectReferences(std::array{resolver});
        const auto looper = f.Static("Landroid/os/Looper;", "getMainLooper", "()Landroid/os/Looper;").ref;
        const auto handler = f.New("Landroid/os/Handler;", "(Landroid/os/Looper;)V", {VmValue::Ref(looper)});
        const auto handler_root = f.vm.ProtectReferences(std::array{handler});
        const auto make_observer = [&](VmObjectRef h) {
            return f.New("Ltest/ContentObserverProbe;", "(Landroid/os/Handler;)V", {VmValue::Ref(h)});
        };
        const auto parent = make_observer(handler);
        const auto exact = make_observer(VmObjectRef{});
        const auto child = make_observer(handler);
        const auto observer_roots = f.vm.ProtectReferences(std::array{parent, exact, child});
        const auto uri = [&](const char* text) {
            return f
                .Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;",
                        {VmValue::Ref(f.vm.NewStringUtf8(text))})
                .ref;
        };
        const auto base_uri = uri("content://settings/system");
        const auto leaf_uri = uri("content://settings/system/accelerometer_rotation");
        const auto child_uri = uri("content://settings/system/accelerometer_rotation/child");
        const auto uris_root = f.vm.ProtectReferences(std::array{base_uri, leaf_uri, child_uri});
        constexpr auto reg_sig = "(Landroid/net/Uri;ZLandroid/database/ContentObserver;)V";
        constexpr auto unreg_sig = "(Landroid/database/ContentObserver;)V";
        const auto reg = [&](VmObjectRef u, bool descendants, VmObjectRef o) {
            f.On(resolver, "registerContentObserver", reg_sig,
                 {VmValue::Ref(u), VmValue::Int(descendants), VmValue::Ref(o)});
        };
        const auto unreg = [&](VmObjectRef o) {
            f.On(resolver, "unregisterContentObserver", unreg_sig, {VmValue::Ref(o)});
        };
        const auto notify = [&](VmObjectRef u, VmObjectRef sender = VmObjectRef{}) {
            events.clear();
            f.On(resolver, "notifyChange", "(Landroid/net/Uri;Landroid/database/ContentObserver;Z)V",
                 {VmValue::Ref(u), VmValue::Ref(sender), VmValue::Int(0)});
            CHECK(events.empty());  // Both Handler and no-Handler observers are asynchronous.
            CHECK_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
        };
        const auto count = [&](VmObjectRef o) {
            return std::count_if(events.begin(), events.end(), [&](const Event& e) { return e.observer == o; });
        };
        reg(base_uri, false, parent);
        reg(leaf_uri, false, exact);
        reg(child_uri, false, child);
        notify(leaf_uri);
        CHECK(count(parent) == 0);
        CHECK(count(exact) == 1);
        CHECK(count(child) == 1);  // Descendants receive ancestor notifications regardless of flag.
        for (const auto& e : events) {
            CHECK_FALSE(e.self);
            CHECK(e.uri == leaf_uri);
        }
        unreg(parent);
        reg(base_uri, true, parent);
        notify(child_uri);
        CHECK(count(parent) == 1);
        CHECK(count(exact) == 0);
        CHECK(count(child) == 1);
        notify(leaf_uri, exact);
        CHECK(count(exact) == 0);
        CHECK(count(parent) == 1);
        wants_self = true;
        notify(leaf_uri, exact);
        CHECK(count(exact) == 1);
        for (const auto& e : events)
            CHECK(e.self == (e.observer == exact));
        reg(leaf_uri, true, exact);  // Duplicate and multi-node registrations all disappear on unregister.
        reg(child_uri, false, exact);
        notify(leaf_uri);
        CHECK(count(exact) == 3);
        unreg(exact);
        unreg(exact);
        notify(leaf_uri);
        CHECK(count(exact) == 0);
        const auto fail = [&](const VmCallOutcome& result, const char* type) {
            REQUIRE(result.exception.IsValid());
            CHECK(f.linker.Class(result.exception_class).descriptor == type);
        };
        fail(f.OnOutcome(resolver, "registerContentObserver", reg_sig,
                         {VmValue::Ref(leaf_uri), VmValue::Int(0), VmValue::Ref(VmObjectRef{})}),
             "Ljava/lang/NullPointerException;");
        fail(f.OnOutcome(resolver, "registerContentObserver", reg_sig,
                         {VmValue::Ref(VmObjectRef{}), VmValue::Int(0), VmValue::Ref(exact)}),
             "Ljava/lang/IllegalArgumentException;");
        fail(f.OnOutcome(resolver, "unregisterContentObserver", unreg_sig, {VmValue::Ref(VmObjectRef{})}),
             "Ljava/lang/NullPointerException;");
        reg(leaf_uri, false, exact);
        const auto retained = make_observer(VmObjectRef{});
        reg(leaf_uri, false, retained);
        static_cast<void>(f.vm.CollectGarbage("content-observer-static-registry"));
        const auto other_resolver =
            f.On(f.New("Landroid/content/Context;"), "getContentResolver", "()Landroid/content/ContentResolver;").ref;
        const auto other_root = f.vm.ProtectReferences(std::array{other_resolver});
        events.clear();
        f.On(other_resolver, "notifyChange", "(Landroid/net/Uri;Landroid/database/ContentObserver;)V",
             {VmValue::Ref(leaf_uri), VmValue::Ref(VmObjectRef{})});
        CHECK(events.empty());
        CHECK_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
        CHECK(count(retained) == 1);  // Only the Java static tree retained this observer across GC.
        f.On(other_resolver, "unregisterContentObserver", unreg_sig, {VmValue::Ref(retained)});
        notify(VmObjectRef{});
        CHECK(count(parent) == 1);
        CHECK(count(exact) == 1);
        CHECK(count(child) == 1);
        CHECK(count(retained) == 0);
        for (const auto& hit : f.ledger.Unimplemented())
            CAPTURE(hit.id);
        for (const auto& hit : f.ledger.Unimplemented())
            CHECK_MESSAGE(false, hit.id);
        f.context->granted_permissions.insert("android.permission.WRITE_SETTINGS");
        const auto put = [&](const char* table, const char* value) {
            events.clear();
            const auto result = f.StaticOutcome(
                table, "putString", "(Landroid/content/ContentResolver;Ljava/lang/String;Ljava/lang/String;)Z",
                {VmValue::Ref(resolver), VmValue::Ref(f.vm.NewStringUtf8("accelerometer_rotation")),
                 VmValue::Ref(value ? f.vm.NewStringUtf8(value) : VmObjectRef{})});
            CHECK(events.empty());
            CHECK_FALSE(ogplay::test::android_value::DispatchFixtureMessages(f.vm, *f.context).has_value());
            return result;
        };
        CHECK(put("Landroid/provider/Settings$System;", "1").value.AsInt() == 1);
        CHECK(events.empty());  // The default is already 1.
        CHECK(put("Landroid/provider/Settings$System;", "0").value.AsInt() == 1);
        CHECK(count(exact) == 1);
        REQUIRE_FALSE(events.empty());
        CHECK(f.vm.StringUtf8(f.On(events[0].uri, "toString", "()Ljava/lang/String;").ref) ==
              "content://settings/system/accelerometer_rotation");
        CHECK(put("Landroid/provider/Settings$System;", "0").value.AsInt() == 1);
        CHECK(events.empty());
        CHECK(put("Landroid/provider/Settings$System;", nullptr).value.AsInt() == 1);
        CHECK(count(exact) == 1);  // Deleting the override exposes the default again.
        CHECK(put("Landroid/provider/Settings$System;", nullptr).value.AsInt() == 1);
        CHECK(events.empty());
        fail(put("Landroid/provider/Settings$Secure;", "1"), "Ljava/lang/SecurityException;");
        CHECK(events.empty());
        fail(put("Landroid/provider/Settings$Global;", "1"), "Ljava/lang/SecurityException;");
        CHECK(events.empty());
        unreg(parent);
        unreg(exact);
        unreg(child);
        notify(base_uri);
        CHECK(events.empty());
    }
}

TEST_CASE("ROM SmsManager uses local ISms and rejects SMS delivery") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        constexpr auto type = "Landroid/telephony/SmsManager;";
        const auto manager = f.Static(type, "getDefault", "()Landroid/telephony/SmsManager;").ref;
        const auto root = f.vm.ProtectReferences(std::array{manager});
        REQUIRE(manager.IsValid());
        CHECK(f.linker.Class(f.model.ObjectClass(manager)).is_boot_dex);
        CHECK(f.Static(type, "getDefault", "()Landroid/telephony/SmsManager;").ref == manager);
        const auto binder =
            f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                     {VmValue::Ref(f.vm.NewStringUtf8("isms"))})
                .ref;
        REQUIRE(binder.IsValid());
        CHECK(f.Static("Lcom/android/internal/telephony/ISms$Stub;", "asInterface",
                       "(Landroid/os/IBinder;)Lcom/android/internal/telephony/ISms;", {VmValue::Ref(binder)})
                  .ref == binder);
        const auto destination = f.vm.NewStringUtf8("+1234567890");
        const auto destination_root = f.vm.ProtectReferences(std::array{destination});
        const auto body = f.vm.NewStringUtf8("hello");
        const auto body_root = f.vm.ProtectReferences(std::array{body});
        const auto send = [&] {
            return f.OnOutcome(
                manager, "sendTextMessage",
                "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/app/PendingIntent;Landroid/app/PendingIntent;)V",
                {VmValue::Ref(destination), VmValue::Ref(VmObjectRef{}), VmValue::Ref(body),
                 VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})});
        };
        const auto denied = send();
        REQUIRE(denied.exception.IsValid());
        CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
        f.context->granted_permissions.insert("android.permission.SEND_SMS");
        const auto failure = send();
        REQUIRE(failure.exception.IsValid());
        CHECK(f.linker.Class(failure.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        const auto icc = f.OnOutcome(binder, "getAllMessagesFromIccEf", "(Ljava/lang/String;)Ljava/util/List;",
                                     {VmValue::Ref(f.vm.NewStringUtf8("fixture"))});
        REQUIRE(icc.exception.IsValid());
        CHECK(f.linker.Class(icc.exception_class).descriptor == "Ljava/lang/SecurityException;");
        f.context->granted_permissions.insert("android.permission.RECEIVE_SMS");
        const auto messages = f.On(binder, "getAllMessagesFromIccEf", "(Ljava/lang/String;)Ljava/util/List;",
                                   {VmValue::Ref(f.vm.NewStringUtf8("fixture"))})
                                  .ref;
        CHECK(f.On(messages, "size", "()I").AsInt() == 0);
        const auto hits = f.ledger.Unimplemented();
        CHECK(std::ranges::any_of(hits, [](const auto& hit) {
            return hit.id.starts_with("com.android.internal.telephony.ISms.sendText(") && hit.count == 1;
        }));
    }
}

TEST_CASE("ROM SmsMessage decodes a GSM deliver PDU without a phone process") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        // No SMSC, international originating address, GSM 7-bit DCS, five septets.
        constexpr std::array<std::uint8_t, 24> bytes{0x00, 0x04, 0x0a, 0x91, 0x21, 0x43, 0x65, 0x87,
                                                     0x09, 0x00, 0x00, 0x42, 0x10, 0x20, 0x30, 0x40,
                                                     0x50, 0x00, 0x05, 0xe8, 0x32, 0x9b, 0xfd, 0x06};
        const auto pdu =
            f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[B"), ogplay::runtime::JniPrimitiveKind::byte, 24);
        const auto pdu_root = f.vm.ProtectReferences(std::array{pdu});
        f.model.WriteByteRegion(pdu, 0, std::as_bytes(std::span{bytes}));
        constexpr auto type = "Landroid/telephony/SmsMessage;";
        const auto parsed =
            f.Static(type, "createFromPdu", "([B)Landroid/telephony/SmsMessage;", {VmValue::Ref(pdu)}).ref;
        REQUIRE(parsed.IsValid());
        const auto root = f.vm.ProtectReferences(std::array{parsed});
        CHECK(f.linker.Class(f.model.ObjectClass(parsed)).is_boot_dex);
        CHECK(f.vm.StringUtf8(f.On(parsed, "getOriginatingAddress", "()Ljava/lang/String;").ref) == "+1234567890");
        CHECK(f.vm.StringUtf8(f.On(parsed, "getMessageBody", "()Ljava/lang/String;").ref) == "hello");
        CHECK_FALSE(f.context->local_binder_services.contains("isms"));
    }
}

TEST_CASE("Local AccountManager enforces caller permissions and completes missing authenticator requests") {
    int error{};
    VmObjectRef result_bundle{};
    auto response_type = IntrinsicClassBuilder::Class("Ltest/AccountResponse;", "Ljava/lang/Object;",
                                                      {"Landroid/accounts/IAccountManagerResponse;"});
    response_type.VirtualMethod("onResult", "(Landroid/os/Bundle;)V", [&](IntrinsicContext& call) {
        result_bundle = call.arguments[0].ref;
        return VmValue::Void();
    });
    response_type.VirtualMethod("onError", "(ILjava/lang/String;)V", [&](IntrinsicContext& call) {
        error = call.arguments[0].AsInt();
        CHECK(call.vm.StringUtf8(call.arguments[1].ref) == "bind failure");
        return VmValue::Void();
    });
    AndroidValueVm f(InterpreterBackend::threaded, {std::move(response_type).Build()});
    const auto service =
        f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                 {VmValue::Ref(f.vm.NewStringUtf8("account"))})
            .ref;
    REQUIRE(service.IsValid());
    const auto response = f.vm.NewIntrinsicInstance("Ltest/AccountResponse;");
    const auto account_type = f.vm.NewStringUtf8("fixture.test");
    const auto roots = f.vm.ProtectReferences(std::array{service, response, account_type});
    constexpr auto accounts = "(Ljava/lang/String;)[Landroid/accounts/Account;";
    const auto denied = f.OnOutcome(service, "getAccounts", accounts, {VmValue::Ref(account_type)});
    REQUIRE(denied.exception.IsValid());
    CHECK(f.linker.Class(denied.exception_class).descriptor == "Ljava/lang/SecurityException;");
    f.context->granted_permissions.insert("android.permission.GET_ACCOUNTS");
    const auto list = f.On(service, "getAccounts", accounts, {VmValue::Ref(account_type)}).ref;
    CHECK(f.model.ArrayLength(list) == 0);
    const auto google = f.vm.NewStringUtf8("com.google");
    const auto google_root = f.vm.ProtectReferences(std::array{google});
    const auto query = [&](VmObjectRef type) {
        return f.On(service, "getAccounts", accounts, {VmValue::Ref(type)}).ref;
    };
    const auto check_account = [&](VmObjectRef array, std::string_view name) {
        REQUIRE(f.model.ArrayLength(array) == 1);
        const auto account = f.model.GetObjectElement(array, 0);
        const auto type = f.model.ObjectClass(account);
        CHECK(f.linker.Class(type).descriptor == "Landroid/accounts/Account;");
        const auto read = [&](const char* key) {
            const auto field = f.linker.FindFieldRecursive(type, key, "Ljava/lang/String;");
            REQUIRE(field.has_value());
            return f.vm.StringUtf8(VmObjectRef{f.model.InstanceSlots(account)[f.linker.Field(*field).slot].bits});
        };
        CHECK(read("name") == name);
        CHECK(read("type") == "com.google");
    };
    check_account(query(VmObjectRef{}), "OGPlayer@example.com");
    f.context->google_account = "test@example.org";
    check_account(query(google), "test@example.org");
    check_account(f.On(service, "getAccountsAsUser", "(Ljava/lang/String;I)[Landroid/accounts/Account;",
                       {VmValue::Ref(google), VmValue::Int(0)})
                      .ref,
                  "test@example.org");
    f.On(service, "getAccountsByFeatures",
         "(Landroid/accounts/IAccountManagerResponse;Ljava/lang/String;[Ljava/lang/String;)V",
         {VmValue::Ref(response), VmValue::Ref(google), VmValue::Ref(VmObjectRef{})});
    REQUIRE(result_bundle.IsValid());
    const auto bundle_root = f.vm.ProtectReferences(std::array{result_bundle});
    check_account(f.On(result_bundle, "getParcelableArray", "(Ljava/lang/String;)[Landroid/os/Parcelable;",
                       {VmValue::Ref(f.vm.NewStringUtf8("accounts"))})
                      .ref,
                  "test@example.org");
    f.context->google_play = false;
    CHECK(f.model.ArrayLength(query(google)) == 0);
    f.context->google_play = true;
    f.context->google_account.clear();
    CHECK(f.model.ArrayLength(query(VmObjectRef{})) == 0);

    const auto features = android_intrinsics::NewServiceArray(f.vm, "[Ljava/lang/String;", 1);
    f.model.SetObjectElement(features, 0, account_type);
    f.On(service, "getAccountsByFeatures",
         "(Landroid/accounts/IAccountManagerResponse;Ljava/lang/String;[Ljava/lang/String;)V",
         {VmValue::Ref(response), VmValue::Ref(account_type), VmValue::Ref(features)});
    CHECK(error == 1);
}

TEST_CASE("Local AudioSystem binds the ROM natives and reports injected PCM properties") {
    AndroidValueVm f;
    constexpr auto system = "Landroid/media/AudioSystem;";
    const auto type = f.linker.ResolveDescriptor(system);
    int natives = 0;
    for (const auto id : f.linker.Class(type).own_direct_methods) {
        const auto& method = f.linker.Method(id);
        if (!(method.access_flags & kAccNative)) continue;
        ++natives;
        CHECK_MESSAGE(method.kind == MethodKind::intrinsic, method.name);
    }
    CHECK(natives == 25);
    f.context->native_output_sample_rate = 44'100;
    f.context->native_output_buffer_frames = 512;
    CHECK(f.Static(system, "getPrimaryOutputSamplingRate", "()I").AsInt() == 44'100);
    CHECK(f.Static(system, "getPrimaryOutputFrameCount", "()I").AsInt() == 512);
    CHECK_FALSE(f.Static(system, "isMicrophoneMuted", "()Z").AsInt());
    const auto device_state = [&](int device) {
        return f
            .Static(system, "getDeviceConnectionState", "(ILjava/lang/String;)I",
                    {VmValue::Int(device), VmValue::Ref(f.vm.NewStringUtf8(""))})
            .AsInt();
    };
    CHECK(device_state(0x2) == 1);
    CHECK(device_state(std::bit_cast<int>(0x80000004U)) == 1);
    CHECK(device_state(0x4) == 0);
    CHECK(device_state(0x80) == 0);
    CHECK(f.Static(system, "muteMicrophone", "(Z)I", {VmValue::Int(1)}).AsInt() != 0);
    CHECK_FALSE(f.Static(system, "isMicrophoneMuted", "()Z").AsInt());
    const auto hits = f.ledger.Unimplemented();
    REQUIRE(hits.size() == 1);
    CHECK(hits.front().id == "dexvm.audio_system.muteMicrophone");
}

TEST_CASE("Java SystemClock and VMDebug CPU time share CLOCK_THREAD_CPUTIME without uptime") {
    AndroidValueVm f;
    auto& threads = f.context->session->Process().ThreadState();
    const auto before = threads.CpuTime(1).run_ns;
    const auto root = f.vm.ExecutionContext(1);
    f.vm.RunInExecutionContext(root, [&] {
        AdvanceAndroidClock(*f.context, 12'345'678);
        const auto nanos = f.Static("Ldalvik/system/VMDebug;", "threadCpuTimeNanos", "()J").AsLong();
        CHECK(nanos == static_cast<std::int64_t>(before + 12'345'678));
        CHECK(f.Static("Landroid/os/SystemClock;", "currentThreadTimeMillis", "()J").AsLong() == nanos / 1'000'000);
        CHECK(f.Static("Landroid/os/SystemClock;", "currentThreadTimeMicro", "()J").AsLong() == nanos / 1000);
        CHECK(f.Static("Landroid/os/SystemClock;", "currentThreadTimeMillis", "()J").AsLong() !=
              f.context->UptimeMillis());
        const auto clock_gettime = f.context->session->Process().FindLibraryExport("libc.so", "clock_gettime");
        REQUIRE(clock_gettime);
        const auto memory = f.context->session->Process().GuestMemoryAccess();
        const auto output = memory.allocate(8);
        CHECK(f.context->session->Process().Invoke({*clock_gettime, {3, output.Value()}, {}}).return_value == 0U);
        std::array<std::byte, 8> bytes{};
        memory.read(output, bytes);
        std::uint64_t sec{}, remainder{};
        for (unsigned i = 0; i < 4; ++i) {
            sec |= std::to_integer<std::uint64_t>(bytes[i]) << (i * 8);
            remainder |= std::to_integer<std::uint64_t>(bytes[4 + i]) << (i * 8);
        }
        CHECK(sec * 1'000'000'000 + remainder == static_cast<std::uint64_t>(nanos));
        memory.release(output, 8);
    });
}

TEST_CASE("OBB LocalMountService validates inputs ownership statuses and VFS unmount") {
    struct Result {
        std::string path;
        int nonce{}, status{};
    } result;

    auto callback = IntrinsicClassBuilder::Class("Ltest/ObbAction;", "Ljava/lang/Object;",
                                                 {"Landroid/os/storage/IObbActionListener;"});
    callback.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    callback.VirtualMethod("onObbResult", "(Ljava/lang/String;II)V", [&](IntrinsicContext& call) {
        result = {call.vm.StringUtf8(call.arguments[0].ref), call.arguments[1].AsInt(), call.arguments[2].AsInt()};
        return VmValue::Void();
    });
    AndroidValueVm f(InterpreterBackend::threaded, {std::move(callback).Build()});
    f.context->package_name = "org.example.obb";
    auto& vfs = *f.context->vfs;
    ogplay::test::obb::Image image;
    image.Footer(f.context->package_name);
    image.Publish(vfs);
    ogplay::test::obb::Image other;
    other.Footer("other.package");
    other.Publish(vfs, "/other.obb");
    ogplay::test::obb::Image bad;
    bad.Fat(4, 4);
    bad.Footer(f.context->package_name);
    bad.Publish(vfs, "/bad.obb");
    const auto service =
        f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                 {VmValue::Ref(f.vm.NewStringUtf8("mount"))})
            .ref;
    const auto listener = f.New("Ltest/ObbAction;");
    const auto roots = f.vm.ProtectReferences(std::array{service, listener});
    constexpr auto mount_sig =
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/os/storage/IObbActionListener;I)V";
    const auto null = VmValue::Ref(VmObjectRef{});
    const auto raw = VmValue::Ref(f.vm.NewStringUtf8("/raw.obb"));
    const auto canonical = VmValue::Ref(f.vm.NewStringUtf8("/main.obb"));
    const auto path_roots = f.vm.ProtectReferences(std::array{raw.ref, canonical.ref});
    const auto mount = [&](std::string_view path, VmValue key, int expected) {
        f.On(service, "mountObb", mount_sig,
             {raw, VmValue::Ref(f.vm.NewStringUtf8(path)), key, VmValue::Ref(listener), VmValue::Int(42)});
        CHECK(result.path == "/raw.obb");
        CHECK(result.nonce == 42);
        CHECK(result.status == expected);
    };
    mount("/missing", null, 20);
    mount("/other.obb", null, 25);
    mount("/main.obb", VmValue::Ref(f.vm.NewStringUtf8("")), 21);
    mount("/bad.obb", null, 21);
    const auto ledger = f.ledger.Unimplemented();
    CHECK(std::ranges::any_of(ledger, [](const auto& hit) { return hit.id == "storage.obb.encrypted"; }));
    mount("/main.obb", null, 1);
    mount("/main.obb", null, 24);
    CHECK(f.On(service, "isObbMounted", "(Ljava/lang/String;)Z", {raw}).AsInt() == 1);
    const auto root =
        f.vm.StringUtf8(f.On(service, "getMountedObbPath", "(Ljava/lang/String;)Ljava/lang/String;", {raw}).ref);
    CHECK(vfs.Stat(root + "/lower.txt").size == 3);
    const auto fd = vfs.Open(root + "/lower.txt", {.read = true});
    const auto unmount = [&](bool force, int expected) {
        f.On(service, "unmountObb", "(Ljava/lang/String;ZLandroid/os/storage/IObbActionListener;I)V",
             {raw, VmValue::Int(force), VmValue::Ref(listener), VmValue::Int(43)});
        CHECK(result.nonce == 43);
        CHECK(result.status == expected);
    };
    unmount(false, 22);
    unmount(true, 2);
    unmount(false, 23);
    CHECK_FALSE(f.On(service, "isObbMounted", "(Ljava/lang/String;)Z", {raw}).AsInt());
    CHECK_FALSE(f.On(service, "getMountedObbPath", "(Ljava/lang/String;)Ljava/lang/String;", {raw}).ref.IsValid());
    std::array<std::byte, 3> data{};
    CHECK(vfs.Read(fd, data) == 3);
    CHECK(data[0] == std::byte('x'));
    vfs.Close(fd);
    for (const auto index : {0U, 1U, 3U}) {
        std::vector<VmValue> args{raw, canonical, null, VmValue::Ref(listener), VmValue::Int(0)};
        args[index] = null;
        const auto outcome = f.OnOutcome(service, "mountObb", mount_sig, args);
        REQUIRE(outcome.exception.IsValid());
        CHECK(f.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/NullPointerException;");
    }
}

TEST_CASE("OBB ROM StorageManager delivers mount results through its Handler") {
    std::vector<int> statuses;
    auto listener_type =
        IntrinsicClassBuilder::Class("Ltest/ObbObserver;", "Landroid/os/storage/OnObbStateChangeListener;");
    listener_type.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    listener_type.VirtualMethod("onObbStateChange", "(Ljava/lang/String;I)V", [&](IntrinsicContext& call) {
        statuses.push_back(call.arguments[1].AsInt());
        return VmValue::Void();
    });
    AndroidValueVm f(InterpreterBackend::threaded, {std::move(listener_type).Build()});
    f.context->package_name = "org.example.obb";
    ogplay::test::obb::Image image;
    image.Footer(f.context->package_name);
    image.Publish(*f.context->vfs);
    const auto looper = f.Static("Landroid/os/Looper;", "getMainLooper", "()Landroid/os/Looper;").ref;
    REQUIRE(looper.IsValid());
    const auto manager =
        f.New("Landroid/os/storage/StorageManager;", "(Landroid/content/ContentResolver;Landroid/os/Looper;)V",
              {VmValue::Ref(VmObjectRef{}), VmValue::Ref(looper)});
    const auto listener = f.New("Ltest/ObbObserver;");
    const auto roots = f.vm.ProtectReferences(std::array{manager, listener});
    const auto raw = VmValue::Ref(f.vm.NewStringUtf8("/main.obb"));
    const auto path_root = f.vm.ProtectReferences(std::array{raw.ref});
    CHECK(f.On(manager, "mountObb",
               "(Ljava/lang/String;Ljava/lang/String;Landroid/os/storage/OnObbStateChangeListener;)Z",
               {raw, VmValue::Ref(VmObjectRef{}), VmValue::Ref(listener)})
              .AsInt());
    CHECK(statuses.empty());
    REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
    CHECK(statuses == std::vector{1});
    CHECK(f.On(manager, "isObbMounted", "(Ljava/lang/String;)Z", {raw}).AsInt());
}
