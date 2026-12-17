#include "runtime/integration/dexvm_android/catalog.h"
#include "ogplay/session/android_app_process.h"
#include "../loader/apk_manifest_fixture.h"
#include "../runtime/resources_test_support.h"
#include "runtime/integration/dexvm_android/shared.h"
#include "dexvm/resource_fixture.h"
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
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/base/sha256.h"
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
#include "../fixtures/bitmap_decode_data.h"

#include "android_value_fixture.h"
#include "interpreter_backends.h"

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("DVM-142 PackageManager reflection resolves the BootDex ResolveInfo family") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);

        for (const auto* descriptor : {
                 "Landroid/content/pm/PackageItemInfo;",
                 "Landroid/content/pm/ApplicationInfo;",
                 "Landroid/content/pm/ComponentInfo;",
                 "Landroid/content/pm/ActivityInfo;",
                 "Landroid/content/pm/ServiceInfo;",
                 "Landroid/content/pm/ProviderInfo;",
                 "Landroid/content/pm/ResolveInfo;",
             }) {
            CHECK(f.New(descriptor).IsValid());
        }

        const auto pattern = f.vm.NewStringUtf8("/example");
        CHECK(f.New("Landroid/os/PatternMatcher;", "(Ljava/lang/String;I)V", {VmValue::Ref(pattern), VmValue::Int(0)})
                  .IsValid());
        CHECK(f.New("Landroid/content/pm/PathPermission;", "(Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;)V",
                    {VmValue::Ref(pattern), VmValue::Int(0), VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})})
                  .IsValid());

        const auto class_array = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Ljava/lang/Class;"),
                                                        f.linker.ResolveDescriptor("Ljava/lang/Class;"), 1);
        f.model.SetObjectElement(class_array, 0, f.model.ClassObject(f.linker.ResolveDescriptor("Ljava/lang/String;")));
        const auto package_manager_class =
            f.model.ClassObject(f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager;"));
        const auto reflected = f.OnOutcome(
            package_manager_class, "getMethod", "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;",
            {VmValue::Ref(f.vm.NewStringUtf8("hasSystemFeature")), VmValue::Ref(class_array)});
        REQUIRE_MESSAGE(!reflected.exception.IsValid(), reflected.exception_message);
        CHECK(reflected.value.ref.IsValid());
    }
}

TEST_CASE("PackageManager getInstallerPackageName reports direct-load provenance") {
    constexpr auto kQuery = "(Ljava/lang/String;)Ljava/lang/String;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        const auto base = f.New("Landroid/content/Context;");
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto package = f.On(base, "getPackageName", "()Ljava/lang/String;").ref;
        const auto roots = f.vm.ProtectReferences(std::array{base, manager, package});
        const auto query = [&](VmObjectRef name) {
            return f.OnOutcome(manager, "getInstallerPackageName", kQuery, {VmValue::Ref(name)});
        };
        const auto current = query(package);
        REQUIRE_MESSAGE(!current.exception.IsValid(), current.exception_message);
        CHECK_FALSE(current.value.ref.IsValid());

        // API19 throws IllegalArgumentException, including for null input.
        for (const auto* name : {"org.example.missing", "android", ""}) {
            const auto unknown = query(f.vm.NewStringUtf8(name));
            REQUIRE(unknown.exception.IsValid());
            CHECK(f.linker.Class(unknown.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
            CHECK(unknown.exception_message == std::string("Unknown package: ") + name);
        }
        const auto null_name = query(VmObjectRef{});
        REQUIRE(null_name.exception.IsValid());
        CHECK(f.linker.Class(null_name.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        CHECK(null_name.exception_message == "Unknown package: null");
        CHECK_FALSE(f.On(manager, "getInstallerPackageName", kQuery, {VmValue::Ref(package)}).ref.IsValid());

        // An unconfigured Context must never make the empty string a package.
        f.context->package_name.clear();
        const auto empty = query(f.vm.NewStringUtf8(""));
        REQUIRE(empty.exception.IsValid());
        CHECK(f.linker.Class(empty.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
    }
}

TEST_CASE("DVM-180 getPackageInfo returns current-package Activity metadata") {
    using ogplay::loader::AndroidManifestActivityComponent;
    using ogplay::loader::AndroidManifestComponentKind;
    constexpr auto kApplicationTheme = 0x01030006;
    constexpr auto kActivityTheme = 0x01030007;
    constexpr auto kGetActivities = 0x00000001;
    constexpr auto kGetMetaData = 0x00000080;
    constexpr auto kGetPermissions = 0x00001000;
    constexpr auto kGetPackageInfo = "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        f.context->package_version_code = 7U;
        f.context->package_version_name = "1.2.3";
        f.context->requested_permissions = {"android.permission.INTERNET"};
        f.context->granted_permissions.insert("android.permission.CAMERA");
        f.context->activity_components = {
            {AndroidManifestComponentKind::activity,
             "org.example.game.Main",
             std::nullopt,
             true,
             {{{"android.intent.action.MAIN"}, {"android.intent.category.LAUNCHER"}, false}},
             kActivityTheme,
             true},
            {AndroidManifestComponentKind::activity,
             "org.example.game.Hidden",
             std::nullopt,
             true,
             {},
             std::nullopt,
             std::nullopt},
            {AndroidManifestComponentKind::activity,
             ".Disabled",
             std::nullopt,
             false,
             {{{"android.intent.action.VIEW"}, {}, false}},
             std::nullopt,
             false},
            {AndroidManifestComponentKind::activity,
             ".ForcedPrivate",
             std::nullopt,
             true,
             {{{"android.intent.action.SEND"}, {}, false}},
             std::nullopt,
             false},
            {AndroidManifestComponentKind::activity_alias,
             "org.example.game.Alias",
             std::optional<std::string>{"org.example.game.Main"},
             true,
             {{{"android.intent.action.MAIN"}, {"android.intent.category.DEFAULT"}, false}},
             kActivityTheme,
             std::nullopt},
        };

        f.context->activity_inventory_known = true;
        f.context->activity_components.front().non_localized_label = "Game";
        f.context->activity_components.back().label_res = 0x7f030001U;
        f.context->activity_components.front().hardware_accelerated = true;
        f.context->activity_components.back().hardware_accelerated = true;
        f.context->receiver_inventory_known = true;
        f.context->receiver_components = {{.name = "org.example.game.Listener"}};

        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto package = f.vm.NewStringUtf8("org.example.game");
        const auto pm_class = f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager;");
        CHECK(f.linker.FindFieldRecursive(pm_class, "GET_ACTIVITIES", "I").has_value());
        const auto field = [&](const VmObjectRef object, const std::string& name, const std::string& descriptor) {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, descriptor);
            REQUIRE(found.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*found).slot];
        };
        const auto ref_field = [&](const VmObjectRef object, const std::string& name, const std::string& descriptor) {
            const auto slot = field(object, name, descriptor);
            if (slot.bits == 0U) return VmObjectRef{};
            REQUIRE(slot.tag == SlotTag::ref);
            return VmObjectRef{static_cast<std::uint32_t>(slot.bits)};
        };
        const auto bool_field = [&](const VmObjectRef object, const std::string& name) {
            const auto slot = field(object, name, "Z");
            REQUIRE(slot.tag == SlotTag::cat1);
            return slot.bits != 0U;
        };
        const auto query = [&](const std::int32_t flags) {
            return f.On(manager, "getPackageInfo", kGetPackageInfo, {VmValue::Ref(package), VmValue::Int(flags)});
        };
        const auto activity_at = [&](const VmObjectRef array, const JniSize index) {
            REQUIRE(array.IsValid());
            REQUIRE(f.model.ArrayLength(array) > index);
            return f.model.GetObjectElement(array, index);
        };
        const auto name_of = [&](const VmObjectRef info) {
            return f.vm.StringUtf8(ref_field(info, "name", "Ljava/lang/String;"));
        };

        const auto none = query(0);
        CHECK_FALSE(ref_field(none.ref, "activities", "[Landroid/content/pm/ActivityInfo;").IsValid());
        CHECK_FALSE(ref_field(none.ref, "requestedPermissions", "[Ljava/lang/String;").IsValid());
        CHECK(
            field(ref_field(none.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;"), "theme", "I").bits ==
            0);

        f.context->application_theme = kApplicationTheme;
        const auto permissions_only = query(kGetPermissions);
        CHECK_FALSE(ref_field(permissions_only.ref, "activities", "[Landroid/content/pm/ActivityInfo;").IsValid());
        const auto permissions = ref_field(permissions_only.ref, "requestedPermissions", "[Ljava/lang/String;");
        REQUIRE(permissions.IsValid());
        REQUIRE(f.model.ArrayLength(permissions) == 1);
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(permissions, 0)) == "android.permission.INTERNET");

        const auto activities_only = query(kGetActivities);
        const auto activities_root = f.vm.ProtectReferences(std::array{activities_only.ref});
        CHECK_FALSE(ref_field(activities_only.ref, "requestedPermissions", "[Ljava/lang/String;").IsValid());
        auto activities = ref_field(activities_only.ref, "activities", "[Landroid/content/pm/ActivityInfo;");
        REQUIRE(activities.IsValid());
        REQUIRE(f.model.ArrayLength(activities) == 4);
        const auto main = activity_at(activities, 0);
        const auto hidden = activity_at(activities, 1);
        const auto forced_private = activity_at(activities, 2);
        const auto alias = activity_at(activities, 3);
        CHECK(f.vm.StringUtf8(ref_field(main, "nonLocalizedLabel", "Ljava/lang/CharSequence;")) == "Game");
        CHECK(field(main, "labelRes", "I").bits == 0);
        CHECK(field(alias, "labelRes", "I").bits == 0x7f030001U);
        CHECK_FALSE(ref_field(alias, "nonLocalizedLabel", "Ljava/lang/CharSequence;").IsValid());
        CHECK_FALSE(ref_field(hidden, "nonLocalizedLabel", "Ljava/lang/CharSequence;").IsValid());
        CHECK(field(main, "flags", "I").bits == 0x200);
        CHECK(field(alias, "flags", "I").bits == 0x200);
        CHECK(field(hidden, "flags", "I").bits == 0);
        CHECK(field(forced_private, "flags", "I").bits == 0);
        for (const auto listed : {main, hidden, alias}) {
            const auto component = f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                                         {VmValue::Ref(package), VmValue::Ref(f.vm.NewStringUtf8(name_of(listed)))});
            const auto root = f.vm.ProtectReferences(std::array{component});
            const auto direct =
                f.On(manager, "getActivityInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;",
                     {VmValue::Ref(component), VmValue::Int(0)})
                    .ref;
            REQUIRE(direct.IsValid());
            CHECK(field(direct, "flags", "I").bits == field(listed, "flags", "I").bits);
        }
        const auto with_receivers = query(0x2);
        const auto receiver =
            activity_at(ref_field(with_receivers.ref, "receivers", "[Landroid/content/pm/ActivityInfo;"), 0);
        CHECK(field(receiver, "flags", "I").bits == 0);
        CHECK(name_of(main) == "org.example.game.Main");
        CHECK(name_of(hidden) == "org.example.game.Hidden");
        CHECK(name_of(forced_private) == "org.example.game.ForcedPrivate");
        CHECK(name_of(alias) == "org.example.game.Alias");
        CHECK(f.vm.StringUtf8(ref_field(main, "packageName", "Ljava/lang/String;")) == "org.example.game");
        CHECK(bool_field(main, "enabled"));
        CHECK(bool_field(main, "exported"));
        CHECK_FALSE(bool_field(hidden, "exported"));
        CHECK_FALSE(bool_field(forced_private, "exported"));
        CHECK(bool_field(alias, "exported"));
        CHECK_FALSE(ref_field(main, "targetActivity", "Ljava/lang/String;").IsValid());
        CHECK(f.vm.StringUtf8(ref_field(alias, "targetActivity", "Ljava/lang/String;")) == "org.example.game.Main");
        const auto application = ref_field(alias, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        REQUIRE(application.IsValid());
        CHECK(f.vm.StringUtf8(ref_field(application, "packageName", "Ljava/lang/String;")) == "org.example.game");
        CHECK(ref_field(activities_only.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;") == application);
        CHECK(field(application, "theme", "I").bits == kApplicationTheme);
        CHECK(field(main, "theme", "I").bits == kActivityTheme);
        CHECK(field(alias, "theme", "I").bits == kActivityTheme);
        CHECK(field(hidden, "theme", "I").bits == 0);
        CHECK(f.On(hidden, "getThemeResource", "()I").AsInt() == kApplicationTheme);

        const auto combined = query(kGetActivities | kGetPermissions | kGetMetaData);
        CHECK(f.model.ArrayLength(ref_field(combined.ref, "activities", "[Landroid/content/pm/ActivityInfo;")) == 4);
        CHECK(f.model.ArrayLength(ref_field(combined.ref, "requestedPermissions", "[Ljava/lang/String;")) == 1);
        CHECK(ref_field(ref_field(combined.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;"), "metaData",
                        "Landroid/os/Bundle;")
                  .IsValid());
        CHECK_FALSE(ref_field(ref_field(activities_only.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;"),
                              "metaData", "Landroid/os/Bundle;")
                        .IsValid());

        const auto flags_4097 = query(kGetActivities | kGetPermissions);
        CHECK(f.model.ArrayLength(ref_field(flags_4097.ref, "activities", "[Landroid/content/pm/ActivityInfo;")) == 4);

        const auto mutated_name = f.vm.NewStringUtf8("mutated.Name");
        const auto name_slot = f.linker.FindFieldRecursive(f.model.ObjectClass(main), "name", "Ljava/lang/String;");
        REQUIRE(name_slot.has_value());
        f.model.InstanceSlots(main)[f.linker.Field(*name_slot).slot] = {mutated_name.Value(), SlotTag::ref};
        f.model.SetObjectElement(activities, 0, VmObjectRef{});
        const auto again = query(kGetActivities);
        const auto fresh = ref_field(again.ref, "activities", "[Landroid/content/pm/ActivityInfo;");
        REQUIRE(f.model.ArrayLength(fresh) == 4);
        CHECK(name_of(f.model.GetObjectElement(fresh, 0)) == "org.example.game.Main");
        CHECK(f.model.GetObjectElement(fresh, 0).IsValid());

        f.context->activity_components = {
            {AndroidManifestComponentKind::activity,
             ".OnlyDisabled",
             std::nullopt,
             false,
             {},
             std::nullopt,
             std::nullopt},
        };
        const auto disabled_only = query(kGetActivities);
        const auto disabled_array = ref_field(disabled_only.ref, "activities", "[Landroid/content/pm/ActivityInfo;");
        REQUIRE(disabled_array.IsValid());
        CHECK(f.model.ArrayLength(disabled_array) == 0);

        f.context->activity_components.clear();
        const auto empty = query(kGetActivities);
        CHECK_FALSE(ref_field(empty.ref, "activities", "[Landroid/content/pm/ActivityInfo;").IsValid());

        const auto unknown =
            f.OnOutcome(manager, "getPackageInfo", kGetPackageInfo,
                        {VmValue::Ref(f.vm.NewStringUtf8("org.example.missing")), VmValue::Int(kGetActivities)});
        REQUIRE(unknown.exception.IsValid());
        CHECK(f.linker.Class(unknown.exception_class).descriptor ==
              "Landroid/content/pm/PackageManager$NameNotFoundException;");
        const auto no_gids = query(0x100);
        CHECK_FALSE(ref_field(no_gids.ref, "gids", "[I").IsValid());
        static_cast<void>(f.vm.CollectGarbage());
    }
}

TEST_CASE("DVM-240 installed applications use sealed facts independent values and API19 flags") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->google_play = false;
        auto& context = *f.context;
        context.package_name = "org.example.game";
        context.package_resource_path = "/data/app/org.example.game-1.apk";
        context.application_class_name = "org.example.GameApplication";
        context.application_process_name = "org.example.game:main";
        context.application_uid = 10042;
        context.target_sdk_version = 19;
        context.application_theme = 0x01030006;
        context.application_meta_data.emplace("fixture.setting", std::string("sealed"));
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto query = [&](int flags) {
            return f.OnOutcome(manager, "getInstalledApplications", "(I)Ljava/util/List;", {VmValue::Int(flags)});
        };
        const auto unsupported = [&](const VmCallOutcome& result) {
            REQUIRE(result.exception.IsValid());
            CHECK(f.linker.Class(result.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        };
        const auto field = [&](VmObjectRef object, const char* name, const char* descriptor) -> Slot& {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, descriptor);
            REQUIRE(found.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*found).slot];
        };
        const auto ref = [&](VmObjectRef object, const char* name) {
            return VmObjectRef{field(object, name, "Ljava/lang/String;").bits};
        };
        unsupported(query(0));  // Populated fields alone do not seal the inventory.
        context.package_inventory_known = true;
        const auto packages = f.On(manager, "getInstalledPackages", "(I)Ljava/util/List;", {VmValue::Int(0)}).ref;
        const auto packages_root = f.vm.ProtectReferences(std::array{packages});
        REQUIRE(f.On(packages, "size", "()I").AsInt() == 1);
        const auto entry = f.On(packages, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
        CHECK(f.vm.StringUtf8(ref(entry, "packageName")) == context.package_name);
        const auto plain = query(0);
        REQUIRE_FALSE(plain.exception.IsValid());
        const auto list = plain.value.ref;
        const auto list_root = f.vm.ProtectReferences(std::array{list});
        CHECK(f.linker.Class(f.model.ObjectClass(list)).descriptor == "Ljava/util/ArrayList;");
        CHECK(f.linker.Class(f.model.ObjectClass(list)).is_boot_dex);
        CHECK(f.On(list, "size", "()I").AsInt() == 1);
        const auto iterator = f.On(list, "iterator", "()Ljava/util/Iterator;").ref;
        const auto iterator_root = f.vm.ProtectReferences(std::array{iterator});
        CHECK(f.On(iterator, "hasNext", "()Z").AsInt() == 1);
        const auto info = f.On(iterator, "next", "()Ljava/lang/Object;").ref;
        CHECK(f.On(iterator, "hasNext", "()Z").AsInt() == 0);
        CHECK(f.vm.StringUtf8(ref(info, "packageName")) == context.package_name);
        CHECK(f.vm.StringUtf8(ref(info, "sourceDir")) == context.package_resource_path);
        CHECK(f.vm.StringUtf8(ref(info, "dataDir")) == "/data/data/org.example.game");
        CHECK(field(info, "uid", "I").bits == 10042);
        CHECK(field(info, "targetSdkVersion", "I").bits == 19);
        CHECK((field(info, "flags", "I").bits & (1U << 23)) != 0);
        CHECK(field(info, "metaData", "Landroid/os/Bundle;").bits == 0);
        const auto stable = f.On(base, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;").ref;
        const auto package = f.vm.NewStringUtf8(context.package_name);
        const auto package_root = f.vm.ProtectReferences(std::array{package});
        const auto direct =
            f.On(manager, "getApplicationInfo", "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;",
                 {VmValue::Ref(package), VmValue::Int(0)})
                .ref;
        const auto direct_root = f.vm.ProtectReferences(std::array{direct});
        CHECK(info != stable);
        CHECK(info != direct);
        for (const auto application : {info, stable, direct})
            CHECK(field(application, "theme", "I").bits == 0x01030006);
        for (const auto* name : {"packageName", "className", "processName", "sourceDir", "publicSourceDir", "dataDir",
                                 "nativeLibraryDir"}) {
            CHECK(f.vm.StringUtf8(ref(info, name)) == f.vm.StringUtf8(ref(stable, name)));
            CHECK(f.vm.StringUtf8(ref(info, name)) == f.vm.StringUtf8(ref(direct, name)));
        }
        CHECK(f.vm.StringUtf8(f.On(base, "getPackageCodePath", "()Ljava/lang/String;").ref) ==
              context.package_resource_path);
        CHECK((field(stable, "flags", "I").bits & (1U << 23)) != 0);
        CHECK((field(direct, "flags", "I").bits & (1U << 23)) != 0);
        const auto replacement = f.vm.NewStringUtf8("/invalid.apk");
        field(info, "sourceDir", "Ljava/lang/String;") = {replacement.Value(), SlotTag::ref};
        f.On(list, "clear", "()V");
        context.application_enabled = false;
        const auto detailed = query(0x80);
        REQUIRE_FALSE(detailed.exception.IsValid());
        const auto detailed_list = detailed.value.ref;
        const auto detailed_root = f.vm.ProtectReferences(std::array{detailed_list});
        REQUIRE(f.On(detailed_list, "size", "()I").AsInt() == 1);
        const auto detailed_info = f.On(detailed_list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
        CHECK(field(detailed_info, "enabled", "Z").bits == 0);
        CHECK(f.vm.StringUtf8(ref(detailed_info, "sourceDir")) == context.package_resource_path);
        CHECK(f.vm.StringUtf8(ref(stable, "sourceDir")) == context.package_resource_path);
        const auto metadata = VmObjectRef{field(detailed_info, "metaData", "Landroid/os/Bundle;").bits};
        REQUIRE(metadata.IsValid());
        const auto key = f.vm.NewStringUtf8("fixture.setting");
        const auto key_root = f.vm.ProtectReferences(std::array{key});
        CHECK(f.vm.StringUtf8(
                  f.On(metadata, "getString", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(key)}).ref) ==
              "sealed");
        f.On(metadata, "putString", "(Ljava/lang/String;Ljava/lang/String;)V",
             {VmValue::Ref(key), VmValue::Ref(replacement)});
        const auto fresh = query(0x80);
        REQUIRE_FALSE(fresh.exception.IsValid());
        const auto fresh_root = f.vm.ProtectReferences(std::array{fresh.value.ref});
        const auto fresh_info = f.On(fresh.value.ref, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
        CHECK(fresh_info != detailed_info);
        const auto fresh_metadata = VmObjectRef{field(fresh_info, "metaData", "Landroid/os/Bundle;").bits};
        CHECK(
            f.vm.StringUtf8(
                f.On(fresh_metadata, "getString", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(key)}).ref) ==
            "sealed");
        static_cast<void>(f.vm.CollectGarbage());
        CHECK(f.vm.MarkReachable().IsMarked(fresh_info));
        CHECK(f.vm.MarkReachable().IsMarked(fresh_metadata));
        context.activity_inventory_known = true;
        context.receiver_inventory_known = true;
        context.service_inventory_known = true;
        context.activity_components = {
            {ogplay::loader::AndroidManifestComponentKind::activity, "org.example.game.Main"}};
        context.receiver_components = {{.name = "org.example.game.Main"}};
        context.service_components = {{.name = "org.example.game.Main"}};
        context.activity_components.front().meta_data = {{"fixture.setting", std::string("sealed")}};
        context.receiver_components.front().meta_data = {{"fixture.setting", std::string("sealed")}};
        context.service_components.front().meta_data = {{"fixture.setting", std::string("sealed")}};
        const auto component =
            f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                  {VmValue::Ref(package), VmValue::Ref(f.vm.NewStringUtf8("org.example.game.Main"))});
        const auto foreign = f.vm.NewStringUtf8("other.package");
        const auto query_roots = f.vm.ProtectReferences(std::array{component, foreign});
        const auto hit_count = [&] {
            std::uint64_t total = 0;
            for (const auto& hit : f.ledger.Unimplemented())
                total += hit.count;
            return total;
        };
        const auto before = hit_count();
        const auto bundle = [&](VmObjectRef object) {
            return VmObjectRef{field(object, "metaData", "Landroid/os/Bundle;").bits};
        };
        const auto equal_metadata = [&](VmObjectRef left, VmObjectRef right, int flags) {
            const auto a = bundle(left), b = bundle(right);
            if ((flags & 0x80) == 0) {
                CHECK_FALSE(a.IsValid());
                CHECK_FALSE(b.IsValid());
            } else {
                REQUIRE(a.IsValid());
                REQUIRE(b.IsValid());
                CHECK(a != b);
                CHECK(f.On(a, "size", "()I").AsInt() == 1);
                CHECK(f.On(b, "size", "()I").AsInt() == 1);
                CHECK(f.vm.StringUtf8(
                          f.On(a, "getString", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(key)}).ref) ==
                      "sealed");
                CHECK(f.vm.StringUtf8(
                          f.On(b, "getString", "(Ljava/lang/String;)Ljava/lang/String;", {VmValue::Ref(key)}).ref) ==
                      "sealed");
            }
        };
        const auto equal_application = [&](VmObjectRef left, VmObjectRef right, int flags) {
            CHECK(left != right);
            for (const auto* name : {"packageName", "sourceDir"})
                CHECK(f.vm.StringUtf8(ref(left, name)) == f.vm.StringUtf8(ref(right, name)));
            for (const auto* name : {"uid", "flags"})
                CHECK(field(left, name, "I").bits == field(right, name, "I").bits);
            CHECK(field(left, "enabled", "Z").bits == field(right, "enabled", "Z").bits);
            equal_metadata(left, right, flags);
        };

        struct QuerySpec {
            const char* method;
            const char* signature;
            bool component;
            bool package_info;
        };

        const auto specs = {
            QuerySpec{"getApplicationInfo", "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;", false, false},
            QuerySpec{"getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;", false, true},
            QuerySpec{"getActivityInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;", true,
                      false},
            QuerySpec{"getReceiverInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;", true,
                      false},
            QuerySpec{"getServiceInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ServiceInfo;", true,
                      false}};
        for (const auto& spec : specs) {
            const auto invoke = [&](int flags, VmObjectRef target) {
                return f.OnOutcome(manager, spec.method, spec.signature, {VmValue::Ref(target), VmValue::Int(flags)});
            };
            // Independently cover application-disabled and component-disabled filtering.
            for (int disabled : {0, 1, 2}) {
                context.application_enabled = disabled != 1;
                context.activity_components.front().enabled = disabled != 2;
                context.receiver_components.front().enabled = disabled != 2;
                context.service_components.front().enabled = disabled != 2;
                for (int flags : {0, 0x80}) {
                    auto accepted_flags = flags;
                    if (spec.component && disabled != 0) {
                        const auto hidden = invoke(flags | 0x2000, component);
                        REQUIRE(hidden.exception.IsValid());
                        CHECK(f.linker.Class(hidden.exception_class).descriptor ==
                              "Landroid/content/pm/PackageManager$NameNotFoundException;");
                        accepted_flags |= 0x200;
                    }
                    const auto a = invoke(accepted_flags, spec.component ? component : package);
                    REQUIRE_FALSE(a.exception.IsValid());
                    const auto a_root = f.vm.ProtectReferences(std::array{a.value.ref});
                    const auto b = invoke(accepted_flags | 0x2000, spec.component ? component : package);
                    REQUIRE_FALSE(b.exception.IsValid());
                    const auto b_root = f.vm.ProtectReferences(std::array{b.value.ref});
                    CHECK(a.value.ref != b.value.ref);
                    auto app_a = a.value.ref, app_b = b.value.ref;
                    if (spec.component || spec.package_info) {
                        app_a = VmObjectRef{
                            field(a.value.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;").bits};
                        app_b = VmObjectRef{
                            field(b.value.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;").bits};
                        CHECK(f.vm.StringUtf8(ref(a.value.ref, "packageName")) ==
                              f.vm.StringUtf8(ref(b.value.ref, "packageName")));
                    }
                    equal_application(app_a, app_b, flags);
                    if (spec.component) {
                        CHECK(f.vm.StringUtf8(ref(a.value.ref, "name")) == f.vm.StringUtf8(ref(b.value.ref, "name")));
                        CHECK(field(a.value.ref, "enabled", "Z").bits == field(b.value.ref, "enabled", "Z").bits);
                        CHECK(field(a.value.ref, "flags", "I").bits == field(b.value.ref, "flags", "I").bits);
                        equal_metadata(a.value.ref, b.value.ref, flags);
                    }
                }
            }
            if (!spec.component) {
                const auto absent = invoke(0x2000, foreign);
                REQUIRE(absent.exception.IsValid());
                CHECK(f.linker.Class(absent.exception_class).descriptor ==
                      "Landroid/content/pm/PackageManager$NameNotFoundException;");
            }
        }
        for (bool enabled : {true, false}) {
            context.application_enabled = enabled;
            for (int flags : {0, 0x80}) {
                const auto a = query(flags);
                REQUIRE_FALSE(a.exception.IsValid());
                const auto a_root = f.vm.ProtectReferences(std::array{a.value.ref});
                const auto b = query(flags | 0x2000);
                REQUIRE_FALSE(b.exception.IsValid());
                const auto b_root = f.vm.ProtectReferences(std::array{b.value.ref});
                CHECK(a.value.ref != b.value.ref);
                CHECK(f.On(b.value.ref, "size", "()I").AsInt() == 1);
                equal_application(f.On(a.value.ref, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref,
                                  f.On(b.value.ref, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref, flags);
            }
        }
        CHECK(hit_count() == before);
        context.application_enabled = true;
        context.activity_components.front().enabled = true;
        context.receiver_components.front().enabled = true;
        context.service_components.front().enabled = true;
        for (const auto& spec : specs) {
            // GET_INTENT_FILTERS is unused by generatePackageInfo; application
            // and component getters also ignore GET_ACTIVITIES and 0x40.
            const auto ignored = spec.package_info ? 0x20 : 0x41;
            const auto result =
                f.OnOutcome(manager, spec.method, spec.signature,
                            {VmValue::Ref(spec.component ? component : package), VmValue::Int(ignored)});
            REQUIRE_MESSAGE(!result.exception.IsValid(), result.exception_message);
            CHECK(result.value.ref.IsValid());
        }
        CHECK_FALSE(query(1 | 0x40 | 0x200 | 0x4000).exception.IsValid());
        CHECK(hit_count() == before);
        context.required_shared_libraries = {"fixture.shared"};
        unsupported(query(0x400));
        CHECK(hit_count() == before + 1);
        context.required_shared_libraries.clear();
        context.package_inventory_known = false;
        unsupported(query(0));
        context.package_inventory_known = true;
        context.package_resource_path.clear();
        unsupported(query(0));
        context.package_resource_path = "host-relative.apk";
        unsupported(query(0));
        context.package_resource_path = "/data/app/org.example.game-1.apk";
        context.package_name.clear();
        unsupported(query(0));
        const auto hits = f.ledger.Unimplemented();
        REQUIRE(hits.size() == 1);
        CHECK(hits.front().id == "dexvm.installed_applications");
        CHECK(hits.front().count == 6);  // Includes the initial missing inventory.
    }
}

TEST_CASE("ROM PackageManager parses archive bytes independently of installed Manifest facts") {
    constexpr auto signature = "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const std::array entries{std::pair{std::string("AndroidManifest.xml"), ogplay::test::PackageManifestFixture()}};
        const auto bytes = ogplay::test::resources::Zip(entries);
        f.context->vfs->PutFile("/data/archive.apk", bytes, false);
        const auto query = [&](const char* path) {
            return f
                .On(manager, "getPackageArchiveInfo", signature,
                    {VmValue::Ref(f.vm.NewStringUtf8(path)), VmValue::Int(0)})
                .ref;
        };
        const auto info = query("/data/archive.apk");
        REQUIRE(info.IsValid());
        const auto root = f.vm.ProtectReferences(std::array{info});
        const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(info), "packageName", "Ljava/lang/String;");
        REQUIRE(field);
        CHECK(f.vm.StringUtf8(VmObjectRef{f.model.InstanceSlots(info)[f.linker.Field(*field).slot].bits}) ==
              "org.example.game");
        CHECK_FALSE(query("/data/missing.apk").IsValid());
        const std::array invalid{std::byte{'b'}, std::byte{'a'}, std::byte{'d'}};
        f.context->vfs->PutFile("/data/invalid.apk", invalid, false);
        CHECK_FALSE(query("/data/invalid.apk").IsValid());
    }
}

TEST_CASE("PackageManager getPermissionInfo queries definitions, not requests") {
    constexpr auto kQuery = "(Ljava/lang/String;I)Landroid/content/pm/PermissionInfo;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        f.context->permission_inventory_known = true;
        f.context->requested_permissions = {"external.REQUESTED"};
        f.context->granted_permissions.insert("external.REQUESTED");
        ogplay::test::ResourceFixture(*f.context)
            .entries.push_back({.resource_id = 0x7f050001U,
                                .type_name = "string",
                                .entry_name = "permission_value",
                                .string_value = "resolved",
                                .value_type = 0x03U});
        ogplay::loader::AndroidManifestPermissionDefinition definition;
        definition.name = "org.example.game.C2D_MESSAGE";
        definition.package_name = "org.example.game";
        definition.protection_level = 2;
        definition.group = "org.example.GROUP";
        definition.flags = 1;
        definition.description_res = 0x7f030002U;
        definition.meta_data = {
            {"permission.string", std::string("ready")},
            {"permission.null", ogplay::loader::AndroidManifestMetaDataNullString{}},
            {"permission.units", std::string("a\0\xed\xa0\x80", 5)},
            {"permission.bool", true},
            {"permission.int", std::int32_t{42}},
            {"permission.value", ogplay::loader::AndroidManifestMetaDataValueReference{0x7f050001U}},
            {"permission.resource", ogplay::loader::AndroidManifestMetaDataResourceReference{0x7f030001U}}};
        auto ignored = definition;
        ignored.registered = false;
        ignored.protection_level = 4;
        auto duplicate = definition;
        duplicate.registered = false;
        duplicate.protection_level = 0x102;
        f.context->defined_permissions = {ignored, definition, duplicate};
        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto roots = f.vm.ProtectReferences(std::array{manager});
        const auto query = [&](const char* name, const int flags) {
            return f.OnOutcome(manager, "getPermissionInfo", kQuery,
                               {VmValue::Ref(f.vm.NewStringUtf8(name)), VmValue::Int(flags)});
        };
        const auto field = [&](const VmObjectRef object, const char* name, const char* descriptor) {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, descriptor);
            REQUIRE(found.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*found).slot].bits;
        };
        const auto ref_field = [&](const VmObjectRef object, const char* name, const char* descriptor) {
            return VmObjectRef{static_cast<std::uint32_t>(field(object, name, descriptor))};
        };
        const auto string_field = [&](const VmObjectRef object, const char* name) {
            return f.vm.StringUtf8(ref_field(object, name, "Ljava/lang/String;"));
        };
        const auto get_string = [&](const VmObjectRef bundle, const char* key) {
            return f
                .On(bundle, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                    {VmValue::Ref(f.vm.NewStringUtf8(key))})
                .ref;
        };
        const auto plain = query("org.example.game.C2D_MESSAGE", 0);
        REQUIRE_FALSE(plain.exception.IsValid());
        CHECK(string_field(plain.value.ref, "name") == "org.example.game.C2D_MESSAGE");
        CHECK(string_field(plain.value.ref, "packageName") == "org.example.game");
        CHECK(string_field(plain.value.ref, "group") == "org.example.GROUP");
        CHECK(field(plain.value.ref, "protectionLevel", "I") == 2);
        CHECK(field(plain.value.ref, "flags", "I") == 1);
        CHECK(field(plain.value.ref, "descriptionRes", "I") == 0x7f030002U);
        CHECK_FALSE(ref_field(plain.value.ref, "metaData", "Landroid/os/Bundle;").IsValid());
        const auto with_meta = query("org.example.game.C2D_MESSAGE", 0x80);
        REQUIRE_FALSE(with_meta.exception.IsValid());
        const auto info = with_meta.value.ref;
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        const auto metadata = ref_field(info, "metaData", "Landroid/os/Bundle;");
        REQUIRE(metadata.IsValid());
        CHECK(f.vm.StringUtf8(get_string(metadata, "permission.string")) == "ready");
        CHECK_FALSE(get_string(metadata, "permission.null").IsValid());
        CHECK(f.On(metadata, "containsKey", "(Ljava/lang/String;)Z",
                   {VmValue::Ref(f.vm.NewStringUtf8("permission.null"))})
                  .AsInt() == 1);
        CHECK(f.model.StringValue(get_string(metadata, "permission.units")) == std::u16string({u'a', 0, 0xd800}));
        CHECK(f.vm.StringUtf8(get_string(metadata, "permission.value")) == "resolved");
        CHECK(
            f.On(metadata, "getBoolean", "(Ljava/lang/String;)Z", {VmValue::Ref(f.vm.NewStringUtf8("permission.bool"))})
                .AsInt() == 1);
        CHECK(f.On(metadata, "getInt", "(Ljava/lang/String;)I", {VmValue::Ref(f.vm.NewStringUtf8("permission.int"))})
                  .AsInt() == 42);
        CHECK(
            f.On(metadata, "getInt", "(Ljava/lang/String;)I", {VmValue::Ref(f.vm.NewStringUtf8("permission.resource"))})
                .AsInt() == static_cast<std::int32_t>(0x7f030001U));
        const auto again = query("org.example.game.C2D_MESSAGE", 0x80);
        REQUIRE_FALSE(again.exception.IsValid());
        CHECK(again.value.ref != info);
        CHECK(ref_field(again.value.ref, "metaData", "Landroid/os/Bundle;") != metadata);
        const auto missing = f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;");
        CHECK(query("external.REQUESTED", 0).exception_class == missing);
        CHECK(query("other.package.Permission", 0).exception_class == missing);
        const auto ignored_flag = query("org.example.game.C2D_MESSAGE", 0x200);
        REQUIRE_FALSE(ignored_flag.exception.IsValid());
        CHECK(field(ignored_flag.value.ref, "flags", "I") == field(plain.value.ref, "flags", "I"));
        f.context->permission_inventory_known = false;
        const auto unavailable = query("org.example.game.C2D_MESSAGE", 0);
        REQUIRE(unavailable.exception.IsValid());
        CHECK(f.linker.Class(unavailable.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        const auto hits = f.ledger.Unimplemented();
        CHECK(std::any_of(hits.begin(), hits.end(),
                          [](const auto& hit) { return hit.id == "dexvm.permission_info" && hit.count == 1; }));
        static_cast<void>(f.vm.CollectGarbage("permission-info"));
        CHECK(f.vm.StringUtf8(get_string(ref_field(info, "metaData", "Landroid/os/Bundle;"), "permission.string")) ==
              "ready");
    }
}

TEST_CASE("PackageManager getServiceInfo uses current Manifest service facts") {
    constexpr auto kQuery = "(Landroid/content/ComponentName;I)Landroid/content/pm/ServiceInfo;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        f.context->application_process_name = "org.example.game:app";
        f.context->service_inventory_known = true;
        f.context->application_meta_data.emplace("application.key", std::string("app"));
        ogplay::test::ResourceFixture(*f.context)
            .entries.push_back({.resource_id = 0x7f050001U,
                                .type_name = "string",
                                .entry_name = "service_value",
                                .string_value = "resolved",
                                .value_type = 0x03U});
        ogplay::test::ResourceFixture(*f.context)
            .entries.push_back({.resource_id = 0x7f050002U,
                                .type_name = "float",
                                .entry_name = "floating",
                                .value_type = 0x04U,
                                .value_data = 0x40066666U});
        ogplay::test::ResourceFixture(*f.context)
            .entries.push_back({.resource_id = 0x7f050003U,
                                .type_name = "dimen",
                                .entry_name = "ignored",
                                .value_type = 0x05U,
                                .value_data = 0x00000e02U});
        ogplay::loader::AndroidManifestServiceComponent push;
        push.name = "org.example.game.PushService";
        push.exported = true;
        push.process_name = "org.example.game:push";
        push.permission = "org.example.SERVICE";
        push.flags = 3;
        push.meta_data = {{"service.string", std::string("ready")},
                          {"service.bool", true},
                          {"service.int", std::int32_t{42}},
                          {"service.float", 2.1F},
                          {"service.float-ref", ogplay::loader::AndroidManifestMetaDataValueReference{0x7f050002U}},
                          {"service.ignored", ogplay::loader::AndroidManifestMetaDataValueReference{0x7f050003U}},
                          {"service.value", ogplay::loader::AndroidManifestMetaDataValueReference{0x7f050001U}},
                          {"service.resource", ogplay::loader::AndroidManifestMetaDataResourceReference{0x7f030001U}}};
        ogplay::loader::AndroidManifestServiceComponent disabled;
        disabled.name = "org.example.game.DisabledService";
        disabled.enabled = false;
        ogplay::loader::AndroidManifestServiceComponent no_meta;
        no_meta.name = "org.example.game.NoMetaService";
        f.context->service_components = {push, disabled, no_meta};
        auto earlier = push;
        earlier.process_name = "org.example.game:old";
        earlier.enabled = false;
        f.context->service_components.insert(f.context->service_components.begin(), earlier);
        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto component = [&](const char* package, const char* name) {
            return f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                         {VmValue::Ref(f.vm.NewStringUtf8(package)), VmValue::Ref(f.vm.NewStringUtf8(name))});
        };
        const auto present = component("org.example.game", "org.example.game.PushService");
        const auto empty = component("org.example.game", "org.example.game.NoMetaService");
        const auto hidden = component("org.example.game", "org.example.game.DisabledService");
        const auto absent = component("org.example.game", "org.example.game.Absent");
        const auto foreign = component("other.package", "org.example.game.PushService");
        const auto roots = f.vm.ProtectReferences(std::array{manager, present, empty, hidden, absent, foreign});
        const auto query = [&](const VmObjectRef name, const int flags) {
            return f.OnOutcome(manager, "getServiceInfo", kQuery, {VmValue::Ref(name), VmValue::Int(flags)});
        };
        const auto field = [&](const VmObjectRef object, const char* name, const char* descriptor) {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, descriptor);
            REQUIRE(found.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*found).slot].bits;
        };
        const auto ref_field = [&](const VmObjectRef object, const char* name, const char* descriptor) {
            return VmObjectRef{static_cast<std::uint32_t>(field(object, name, descriptor))};
        };
        const auto string_field = [&](const VmObjectRef object, const char* name) {
            return f.vm.StringUtf8(ref_field(object, name, "Ljava/lang/String;"));
        };
        const auto bundle_string = [&](const VmObjectRef bundle, const char* key) {
            return f
                .On(bundle, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                    {VmValue::Ref(f.vm.NewStringUtf8(key))})
                .ref;
        };
        const auto plain = query(present, 0);
        REQUIRE_FALSE(plain.exception.IsValid());
        CHECK(string_field(plain.value.ref, "name") == "org.example.game.PushService");
        CHECK(string_field(plain.value.ref, "packageName") == "org.example.game");
        CHECK(string_field(plain.value.ref, "processName") == "org.example.game:push");
        CHECK(string_field(plain.value.ref, "permission") == "org.example.SERVICE");
        CHECK(field(plain.value.ref, "enabled", "Z") == 1);
        CHECK(field(plain.value.ref, "exported", "Z") == 1);
        CHECK(field(plain.value.ref, "flags", "I") == 3);
        CHECK_FALSE(ref_field(plain.value.ref, "metaData", "Landroid/os/Bundle;").IsValid());
        const auto with_meta = query(present, 0x80);
        REQUIRE_FALSE(with_meta.exception.IsValid());
        const auto info = with_meta.value.ref;
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        const auto metadata = ref_field(info, "metaData", "Landroid/os/Bundle;");
        REQUIRE(metadata.IsValid());
        CHECK(f.vm.StringUtf8(bundle_string(metadata, "service.string")) == "ready");
        CHECK(f.vm.StringUtf8(bundle_string(metadata, "service.value")) == "resolved");
        CHECK(f.On(metadata, "getFloat", "(Ljava/lang/String;)F", {VmValue::Ref(f.vm.NewStringUtf8("service.float"))})
                  .AsFloat() == doctest::Approx(2.1F));
        CHECK(
            f.On(metadata, "getFloat", "(Ljava/lang/String;)F", {VmValue::Ref(f.vm.NewStringUtf8("service.float-ref"))})
                .AsFloat() == doctest::Approx(2.1F));
        CHECK_FALSE(f.On(metadata, "containsKey", "(Ljava/lang/String;)Z",
                         {VmValue::Ref(f.vm.NewStringUtf8("service.ignored"))})
                        .AsInt());
        CHECK_FALSE(bundle_string(metadata, "application.key").IsValid());
        CHECK(f.On(metadata, "getBoolean", "(Ljava/lang/String;)Z", {VmValue::Ref(f.vm.NewStringUtf8("service.bool"))})
                  .AsInt() == 1);
        CHECK(f.On(metadata, "getInt", "(Ljava/lang/String;)I", {VmValue::Ref(f.vm.NewStringUtf8("service.int"))})
                  .AsInt() == 42);
        CHECK(f.On(metadata, "getInt", "(Ljava/lang/String;)I", {VmValue::Ref(f.vm.NewStringUtf8("service.resource"))})
                  .AsInt() == static_cast<std::int32_t>(0x7f030001U));
        const auto app = ref_field(info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        const auto app_meta = ref_field(app, "metaData", "Landroid/os/Bundle;");
        REQUIRE(app_meta.IsValid());
        CHECK(f.vm.StringUtf8(bundle_string(app_meta, "application.key")) == "app");
        CHECK_FALSE(bundle_string(app_meta, "service.string").IsValid());
        const auto again = query(present, 0x80);
        REQUIRE_FALSE(again.exception.IsValid());
        CHECK(again.value.ref != info);
        CHECK(ref_field(again.value.ref, "metaData", "Landroid/os/Bundle;") != metadata);
        CHECK_FALSE(ref_field(query(empty, 0x80).value.ref, "metaData", "Landroid/os/Bundle;").IsValid());
        const auto missing = f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;");
        CHECK(query(absent, 0).exception_class == missing);
        CHECK(query(foreign, 0).exception_class == missing);
        CHECK(query(hidden, 0).exception_class == missing);
        const auto include_disabled = query(hidden, 0x200);
        REQUIRE_FALSE(include_disabled.exception.IsValid());
        CHECK(field(include_disabled.value.ref, "enabled", "Z") == 0);
        const auto combined = query(present, 0x280);
        REQUIRE_FALSE(combined.exception.IsValid());
        CHECK(ref_field(combined.value.ref, "metaData", "Landroid/os/Bundle;").IsValid());
        f.context->application_enabled = false;
        CHECK(query(present, 0).exception_class == missing);
        const auto disabled_app = query(present, 0x200);
        REQUIRE_FALSE(disabled_app.exception.IsValid());
        CHECK(field(ref_field(disabled_app.value.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;"),
                    "enabled", "Z") == 0);
        f.context->required_shared_libraries = {"fixture.shared"};
        const auto unsupported = query(present, 0x400);
        REQUIRE(unsupported.exception.IsValid());
        CHECK(f.linker.Class(unsupported.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        f.context->service_inventory_known = false;
        const auto unavailable = query(present, 0);
        REQUIRE(unavailable.exception.IsValid());
        CHECK(f.linker.Class(unavailable.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        const auto hits = f.ledger.Unimplemented();
        CHECK(std::any_of(hits.begin(), hits.end(),
                          [](const auto& hit) { return hit.id == "dexvm.service_info" && hit.count == 2; }));
        static_cast<void>(f.vm.CollectGarbage("service-info"));
        CHECK(f.vm.StringUtf8(bundle_string(ref_field(info, "metaData", "Landroid/os/Bundle;"), "service.string")) ==
              "ready");
    }
}

TEST_CASE("PackageManager getReceiverInfo uses current Manifest receiver facts") {
    constexpr auto kQuery = "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        f.context->application_process_name = "org.example.game:app";
        f.context->receiver_inventory_known = true;
        f.context->application_meta_data.emplace("application.key", std::string("app"));
        ogplay::test::ResourceFixture(*f.context)
            .entries.push_back({.resource_id = 0x7f050001U,
                                .type_name = "string",
                                .entry_name = "receiver_value",
                                .string_value = "resolved",
                                .value_type = 0x03U});
        f.context->receiver_components = {
            {.name = "org.example.game.CoreReceiver",
             .enabled = true,
             .intent_filters = {{}},
             .process_name = "org.example.game:push",
             .permission = "org.example.RECEIVE",
             .meta_data = {{"receiver.string", std::string("ready")},
                           {"receiver.bool", true},
                           {"receiver.int", std::int32_t{42}},
                           {"receiver.value", ogplay::loader::AndroidManifestMetaDataValueReference{0x7f050001U}},
                           {"receiver.resource",
                            ogplay::loader::AndroidManifestMetaDataResourceReference{0x7f030001U}}}},
            {.name = "org.example.game.DisabledReceiver", .enabled = false, .process_name = "org.example.game:app"},
        };
        auto earlier = f.context->receiver_components.front();
        earlier.process_name = "org.example.game:old";
        earlier.enabled = false;
        f.context->receiver_components.insert(f.context->receiver_components.begin(), earlier);
        const auto manager = ogplay::runtime::android_intrinsics::CallAndroidMethod(
                                 f.vm, ogplay::test::MakeRomAppContext(f.vm, f.context), "getPackageManager",
                                 "()Landroid/content/pm/PackageManager;")
                                 .ref;
        const auto component = [&](const char* package, const char* name) {
            return f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                         {VmValue::Ref(f.vm.NewStringUtf8(package)), VmValue::Ref(f.vm.NewStringUtf8(name))});
        };
        const auto present = component("org.example.game", "org.example.game.CoreReceiver");
        const auto disabled = component("org.example.game", "org.example.game.DisabledReceiver");
        const auto absent = component("org.example.game", "org.example.game.Absent");
        const auto foreign = component("other.package", "org.example.game.CoreReceiver");
        const auto roots = f.vm.ProtectReferences(std::array{manager, present, disabled, absent, foreign});
        const auto query = [&](const VmObjectRef name, const int flags) {
            return f.OnOutcome(manager, "getReceiverInfo", kQuery, {VmValue::Ref(name), VmValue::Int(flags)});
        };
        const auto ref_field = [&](const VmObjectRef object, const char* name, const char* descriptor) {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, descriptor);
            REQUIRE(found.has_value());
            const auto slot = f.model.InstanceSlots(object)[f.linker.Field(*found).slot];
            return VmObjectRef{static_cast<std::uint32_t>(slot.bits)};
        };
        const auto bool_field = [&](const VmObjectRef object, const char* name) {
            const auto found = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, "Z");
            REQUIRE(found.has_value());
            return f.model.InstanceSlots(object)[f.linker.Field(*found).slot].bits != 0;
        };
        const auto string_field = [&](const VmObjectRef object, const char* name) {
            const auto value = ref_field(object, name, "Ljava/lang/String;");
            REQUIRE(value.IsValid());
            return f.vm.StringUtf8(value);
        };
        const auto bundle_string = [&](const VmObjectRef bundle, const char* key) {
            return f
                .On(bundle, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                    {VmValue::Ref(f.vm.NewStringUtf8(key))})
                .ref;
        };
        const auto no_meta = query(present, 0);
        REQUIRE_FALSE(no_meta.exception.IsValid());
        REQUIRE(no_meta.value.ref.IsValid());
        CHECK(string_field(no_meta.value.ref, "name") == "org.example.game.CoreReceiver");
        CHECK(string_field(no_meta.value.ref, "processName") == "org.example.game:push");
        CHECK(string_field(no_meta.value.ref, "permission") == "org.example.RECEIVE");
        CHECK(bool_field(no_meta.value.ref, "enabled"));
        CHECK(bool_field(no_meta.value.ref, "exported"));
        CHECK_FALSE(ref_field(no_meta.value.ref, "metaData", "Landroid/os/Bundle;").IsValid());

        const auto with_meta = query(present, 0x80);
        REQUIRE_FALSE(with_meta.exception.IsValid());
        const auto info = with_meta.value.ref;
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        const auto metadata = ref_field(info, "metaData", "Landroid/os/Bundle;");
        REQUIRE(metadata.IsValid());
        CHECK(f.vm.StringUtf8(bundle_string(metadata, "receiver.string")) == "ready");
        CHECK(f.vm.StringUtf8(bundle_string(metadata, "receiver.value")) == "resolved");
        CHECK_FALSE(bundle_string(metadata, "application.key").IsValid());
        CHECK(f.On(metadata, "getBoolean", "(Ljava/lang/String;)Z", {VmValue::Ref(f.vm.NewStringUtf8("receiver.bool"))})
                  .AsInt() == 1);
        CHECK(f.On(metadata, "getInt", "(Ljava/lang/String;)I", {VmValue::Ref(f.vm.NewStringUtf8("receiver.int"))})
                  .AsInt() == 42);
        CHECK(f.On(metadata, "getInt", "(Ljava/lang/String;)I", {VmValue::Ref(f.vm.NewStringUtf8("receiver.resource"))})
                  .AsInt() == static_cast<std::int32_t>(0x7f030001U));
        const auto app = ref_field(info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        const auto app_meta = ref_field(app, "metaData", "Landroid/os/Bundle;");
        REQUIRE(app_meta.IsValid());
        CHECK(f.vm.StringUtf8(bundle_string(app_meta, "application.key")) == "app");
        CHECK_FALSE(bundle_string(app_meta, "receiver.string").IsValid());

        const auto again = query(present, 0x80);
        REQUIRE_FALSE(again.exception.IsValid());
        CHECK(again.value.ref != info);
        CHECK(ref_field(again.value.ref, "metaData", "Landroid/os/Bundle;") != metadata);
        CHECK(query(absent, 0).exception_class ==
              f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
        CHECK(query(foreign, 0).exception_class ==
              f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
        CHECK(query(disabled, 0).exception_class ==
              f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
        const auto include_disabled = query(disabled, 0x200);
        REQUIRE_FALSE(include_disabled.exception.IsValid());
        CHECK_FALSE(bool_field(include_disabled.value.ref, "enabled"));
        f.context->application_enabled = false;
        CHECK(query(present, 0).exception_class ==
              f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
        const auto disabled_app = query(present, 0x200);
        REQUIRE_FALSE(disabled_app.exception.IsValid());
        CHECK_FALSE(bool_field(
            ref_field(disabled_app.value.ref, "applicationInfo", "Landroid/content/pm/ApplicationInfo;"), "enabled"));
        f.context->required_shared_libraries = {"fixture.shared"};
        const auto unsupported = query(present, 0x400);
        REQUIRE(unsupported.exception.IsValid());
        CHECK(f.linker.Class(unsupported.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        f.context->receiver_inventory_known = false;
        const auto unavailable = query(present, 0);
        REQUIRE(unavailable.exception.IsValid());
        CHECK(f.linker.Class(unavailable.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        const auto hits = f.ledger.Unimplemented();
        CHECK(std::any_of(hits.begin(), hits.end(),
                          [](const auto& hit) { return hit.id == "dexvm.receiver_info" && hit.count == 2; }));
        static_cast<void>(f.vm.CollectGarbage("receiver-info"));
        CHECK(f.vm.StringUtf8(bundle_string(ref_field(info, "metaData", "Landroid/os/Bundle;"), "receiver.string")) ==
              "ready");
    }
}

namespace {

auto PackageField(AndroidValueVm& f, VmObjectRef object, const char* name, const char* type) {
    const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
    REQUIRE(id.has_value());
    return f.model.InstanceSlots(object)[f.linker.Field(*id).slot].bits;
}

VmObjectRef PackageRef(AndroidValueVm& f, VmObjectRef object, const char* name, const char* type) {
    return VmObjectRef{static_cast<std::uint32_t>(PackageField(f, object, name, type))};
}

}  // namespace

TEST_CASE("PackageManager exposes user-disabled system package metadata through ROM") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->package_name = "org.example.game";
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        constexpr auto gsf = "com.google.android.gsf";
        const auto package = f.vm.NewStringUtf8(gsf);
        const auto package_root = f.vm.ProtectReferences(std::array{package});
        constexpr auto package_info = "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;";
        const auto info = f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(package), VmValue::Int(0)}).ref;
        REQUIRE(info.IsValid());
        const auto info_root = f.vm.ProtectReferences(std::array{info});
        CHECK(f.vm.StringUtf8(PackageRef(f, info, "packageName", "Ljava/lang/String;")) == gsf);
        const auto application = PackageRef(f, info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        REQUIRE(application.IsValid());
        CHECK(PackageField(f, application, "enabled", "Z") == 0);
        constexpr auto flag_system = 1U << 0;
        CHECK((PackageField(f, application, "flags", "I") & flag_system) != 0);
        CHECK(f.On(manager, "getApplicationEnabledSetting", "(Ljava/lang/String;)I", {VmValue::Ref(package)}).AsInt() ==
              3);

        const auto vending = f.vm.NewStringUtf8("com.android.vending");
        const auto vending_root = f.vm.ProtectReferences(std::array{vending});
        const auto store = f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(vending), VmValue::Int(0)}).ref;
        const auto store_root = f.vm.ProtectReferences(std::array{store});
        const auto store_app = PackageRef(f, store, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        CHECK(PackageField(f, store_app, "enabled", "Z") == 1);
        CHECK((PackageField(f, store_app, "flags", "I") & flag_system) != 0);
        CHECK(PackageField(f, store_app, "uid", "I") == 10002);
        CHECK(PackageField(f, store_app, "targetSdkVersion", "I") == 19);
        CHECK(PackageField(f, store, "versionCode", "I") == 80290013);
        CHECK(f.vm.StringUtf8(PackageRef(f, store, "versionName", "Ljava/lang/String;")) == "4.9.13");
        CHECK_FALSE(PackageRef(f, store, "sharedUserId", "Ljava/lang/String;").IsValid());
        CHECK(f.vm.StringUtf8(PackageRef(f, store_app, "sourceDir", "Ljava/lang/String;")) ==
              "/system/priv-app/Phonesky.apk");
        CHECK(f.On(manager, "getApplicationEnabledSetting", "(Ljava/lang/String;)I", {VmValue::Ref(vending)}).AsInt() ==
              0);
        REQUIRE(f.On(manager, "getApplicationInfo", "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;",
                     {VmValue::Ref(vending), VmValue::Int(0)})
                    .ref.IsValid());
        CHECK_FALSE(PackageRef(f, store, "signatures", "[Landroid/content/pm/Signature;").IsValid());
        // Play services clients compare the store and GMS signing certificates locally.
        const auto signed_store =
            f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(vending), VmValue::Int(0x2040)}).ref;
        REQUIRE(signed_store.IsValid());
        const auto signed_store_root = f.vm.ProtectReferences(std::array{signed_store});
        const auto store_signatures = PackageRef(f, signed_store, "signatures", "[Landroid/content/pm/Signature;");
        REQUIRE(store_signatures.IsValid());
        REQUIRE(f.model.ArrayLength(store_signatures) == 1);
        const auto store_der = f.On(f.model.GetObjectElement(store_signatures, 0), "toByteArray", "()[B").ref;
        CHECK(ogplay::base::Sha256(f.model.ReadByteRegion(store_der, 0, f.model.ArrayLength(store_der))) ==
              "f0fd6c5b410f25cb25c3b53346c8972fae30f8ee7411df910480ad6b2d60db83");
        const auto gms = f.vm.NewStringUtf8("com.google.android.gms");
        const auto gms_root = f.vm.ProtectReferences(std::array{gms});
        const auto play_services =
            f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(gms), VmValue::Int(0x40)}).ref;
        const auto gms_info_root = f.vm.ProtectReferences(std::array{play_services});
        REQUIRE(play_services.IsValid());
        CHECK(PackageField(f, play_services, "versionCode", "I") == 233013000);
        // Client libraries compare versionCode / 1000 with GOOGLE_PLAY_SERVICES_VERSION_CODE (12451000 since 2018).
        CHECK(PackageField(f, play_services, "versionCode", "I") / 1000 >= 12451000 / 1000);
        CHECK(f.vm.StringUtf8(PackageRef(f, play_services, "versionName", "Ljava/lang/String;")) ==
              "23.30.13 (000300-552628474)");
        const auto gms_app = PackageRef(f, play_services, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        CHECK(PackageField(f, gms_app, "enabled", "Z") == 1);
        CHECK((PackageField(f, gms_app, "flags", "I") & flag_system) != 0);
        CHECK(PackageField(f, gms_app, "uid", "I") == 10003);
        CHECK(f.vm.StringUtf8(PackageRef(f, gms_app, "sourceDir", "Ljava/lang/String;")) ==
              "/system/priv-app/PrebuiltGmsCore.apk");
        CHECK(f.On(manager, "getApplicationEnabledSetting", "(Ljava/lang/String;)I", {VmValue::Ref(gms)}).AsInt() == 0);
        const auto gms_signatures = PackageRef(f, play_services, "signatures", "[Landroid/content/pm/Signature;");
        REQUIRE(f.model.ArrayLength(gms_signatures) == 1);
        CHECK(f.On(f.model.GetObjectElement(gms_signatures, 0), "equals", "(Ljava/lang/Object;)Z",
                   {VmValue::Ref(f.model.GetObjectElement(store_signatures, 0))})
                  .AsInt() == 1);
        CHECK(f.On(manager, "getPackageUid", "(Ljava/lang/String;I)I", {VmValue::Ref(gms), VmValue::Int(0)}).AsInt() ==
              10003);
        const auto pm = ogplay::runtime::android_intrinsics::GetLocalServiceInterface(
            f.vm, "package", "Landroid/content/pm/IPackageManager$Stub;", "Landroid/content/pm/IPackageManager;");
        CHECK(f.On(pm, "isPackageAvailable", "(Ljava/lang/String;I)Z", {VmValue::Ref(gms), VmValue::Int(0)}).AsInt() ==
              1);
        constexpr auto get_meta_data = 0x80;
        for (const auto name : {package, vending, gms}) {
            const auto with_metadata =
                f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(name), VmValue::Int(get_meta_data)}).ref;
            REQUIRE(with_metadata.IsValid());
            const auto app_info =
                PackageRef(f, with_metadata, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
            REQUIRE(app_info.IsValid());
            CHECK_FALSE(PackageRef(f, app_info, "metaData", "Landroid/os/Bundle;").IsValid());

            const auto direct_app_info =
                f.On(manager, "getApplicationInfo", "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;",
                     {VmValue::Ref(name), VmValue::Int(get_meta_data)})
                    .ref;
            REQUIRE(direct_app_info.IsValid());
            CHECK_FALSE(PackageRef(f, direct_app_info, "metaData", "Landroid/os/Bundle;").IsValid());

            const auto with_signatures =
                f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(name), VmValue::Int(0xC0)}).ref;
            REQUIRE(with_signatures.IsValid());
            CHECK(PackageRef(f, with_signatures, "signatures", "[Landroid/content/pm/Signature;").IsValid() ==
                  (name != package));
        }
        const auto with_services =
            f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(vending), VmValue::Int(0x04)}).ref;
        const auto service_root = f.vm.ProtectReferences(std::array{with_services});
        const auto services = PackageRef(f, with_services, "services", "[Landroid/content/pm/ServiceInfo;");
        REQUIRE(services.IsValid());
        int index = 0;
        for (const auto& service : ogplay::runtime::android_intrinsics::GooglePlayServices()) {
            if (service.package != "com.android.vending") continue;
            REQUIRE(index < f.model.ArrayLength(services));
            const auto item = f.model.GetObjectElement(services, index++);
            CHECK(f.vm.StringUtf8(PackageRef(f, item, "name", "Ljava/lang/String;")) == service.name);
            CHECK(f.vm.StringUtf8(PackageRef(f, item, "packageName", "Ljava/lang/String;")) == service.package);
        }
        CHECK(f.model.ArrayLength(services) == index);
        f.context->package_inventory_known = true;
        f.context->package_resource_path = "/data/app/org.example.game-1.apk";
        f.context->application_meta_data.emplace("fixture.setting", std::string("sealed"));
        const std::array<std::string_view, 4> package_names{f.context->package_name, gsf, "com.android.vending",
                                                            "com.google.android.gms"};
        for (const auto* method : {"getInstalledApplications", "getInstalledPackages"}) {
            CAPTURE(method);
            const auto list = f.On(manager, method, "(I)Ljava/util/List;", {VmValue::Int(get_meta_data)}).ref;
            const auto list_root = f.vm.ProtectReferences(std::array{list});
            REQUIRE(f.On(list, "size", "()I").AsInt() == 4);
            for (std::size_t i = 0; i < package_names.size(); ++i) {
                const auto item =
                    f.On(list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(static_cast<std::int32_t>(i))}).ref;
                REQUIRE(item.IsValid());
                CHECK(f.vm.StringUtf8(PackageRef(f, item, "packageName", "Ljava/lang/String;")) == package_names[i]);
                const auto app_info =
                    std::string_view(method) == "getInstalledPackages"
                        ? PackageRef(f, item, "applicationInfo", "Landroid/content/pm/ApplicationInfo;")
                        : item;
                REQUIRE(app_info.IsValid());
                const auto metadata = PackageRef(f, app_info, "metaData", "Landroid/os/Bundle;");
                if (i == 0) {
                    REQUIRE(metadata.IsValid());
                    const auto value = f.On(metadata, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                                            {VmValue::Ref(f.vm.NewStringUtf8("fixture.setting"))})
                                           .ref;
                    CHECK(f.vm.StringUtf8(value) == "sealed");
                } else {
                    CHECK_FALSE(metadata.IsValid());
                }
            }
        }
        const auto packages = f.On(manager, "getInstalledPackages", "(I)Ljava/util/List;", {VmValue::Int(0x02)}).ref;
        const auto packages_root = f.vm.ProtectReferences(std::array{packages});
        REQUIRE(f.On(packages, "size", "()I").AsInt() == 4);
        for (std::size_t i = 0; i < package_names.size(); ++i) {
            const auto item = f.On(packages, "get", "(I)Ljava/lang/Object;", {VmValue::Int(static_cast<int>(i))}).ref;
            CHECK(f.vm.StringUtf8(PackageRef(f, item, "packageName", "Ljava/lang/String;")) == package_names[i]);
            if (i != 0) CHECK_FALSE(PackageRef(f, item, "receivers", "[Landroid/content/pm/ActivityInfo;").IsValid());
        }
        f.context->google_play = false;
        for (const auto name : {package, vending, gms}) {
            for (const auto* method : {"getPackageInfo", "getApplicationInfo"}) {
                const auto result = f.OnOutcome(manager, method,
                                                std::string_view(method) == "getPackageInfo"
                                                    ? package_info
                                                    : "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;",
                                                {VmValue::Ref(name), VmValue::Int(0)});
                CHECK(result.exception_class ==
                      f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
            }
        }
        for (const auto* method : {"getInstalledApplications", "getInstalledPackages"}) {
            const auto list = f.On(manager, method, "(I)Ljava/util/List;", {VmValue::Int(0)}).ref;
            CHECK(f.On(list, "size", "()I").AsInt() == 1);
        }
        f.context->google_play = true;

        constexpr auto get_signatures = 0x40;
        const auto gsf_info =
            f.On(manager, "getPackageInfo", package_info, {VmValue::Ref(package), VmValue::Int(get_signatures)}).ref;
        REQUIRE(gsf_info.IsValid());
        CHECK_FALSE(PackageRef(f, gsf_info, "signatures", "[Landroid/content/pm/Signature;").IsValid());
        const auto unknown = f.OnOutcome(manager, "getPackageInfo", package_info,
                                         {VmValue::Ref(f.vm.NewStringUtf8("other.package")), VmValue::Int(0)});
        CHECK(unknown.exception_class ==
              f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
    }
}

TEST_CASE("PackageManager projects Manifest components, configurations and URI grants") {
    using namespace ogplay::loader;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        auto& context = *f.context;
        context.package_name = "fixture.app";
        context.package_resource_path = "/data/app/fixture.app-1.apk";
        context.package_inventory_known = true;
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto text = [&](const char* value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
        const auto package = text("fixture.app");
        const auto package_root = f.vm.ProtectReferences(std::array{package.ref});
        const auto query = [&](int flags) {
            return f
                .On(manager, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;",
                    {package, VmValue::Int(flags)})
                .ref;
        };

        struct Projection {
            const char* field;
            const char* type;
            const char* first;
        };

        const std::array components{
            Projection{"receivers", "[Landroid/content/pm/ActivityInfo;", "fixture.app.Receiver"},
            Projection{"services", "[Landroid/content/pm/ServiceInfo;", "fixture.app.Service"},
            Projection{"providers", "[Landroid/content/pm/ProviderInfo;", "fixture.app.Provider"},
        };
        constexpr int projections = 0x2 | 0x4 | 0x8 | 0x10 | 0x100 | 0x4000;
        const auto absent = query(projections);
        const auto absent_root = f.vm.ProtectReferences(std::array{absent});
        for (const auto& item : components)
            CHECK_FALSE(PackageRef(f, absent, item.field, item.type).IsValid());
        CHECK_FALSE(PackageRef(f, absent, "instrumentation", "[Landroid/content/pm/InstrumentationInfo;").IsValid());
        CHECK_FALSE(PackageRef(f, absent, "configPreferences", "[Landroid/content/pm/ConfigurationInfo;").IsValid());
        CHECK_FALSE(PackageRef(f, absent, "reqFeatures", "[Landroid/content/pm/FeatureInfo;").IsValid());

        context.receiver_components = {{.name = "fixture.app.Receiver"},
                                       {.name = "fixture.app.Disabled", .enabled = false}};
        context.service_components = {{.name = "fixture.app.Service", .process_name = "fixture.app:service"},
                                      {.name = "fixture.app.Disabled", .enabled = false}};
        context.provider_components = {
            {.name = "fixture.app.Provider",
             .authority = "fixture.provider",
             .grant_uri_permissions = true,
             .uri_permission_patterns = {{"/read/", 1}},
             .intent_filters = {{{"fixture.PROVIDE"}, {"android.intent.category.DEFAULT"}, false}}},
            {.name = "fixture.app.Disabled", .authority = "fixture.disabled", .enabled = false},
        };
        context.instrumentation = {{.name = "fixture.app.Runner",
                                    .target_package = "fixture.target",
                                    .handle_profiling = true,
                                    .functional_test = true,
                                    .meta_data = {{"fixture.key", std::string("value")}}}};
        context.package_configurations = {{.keyboard = 2, .input_features = 3}, {.gl_es_version = 0x20000}};
        context.package_required_features = {{.name = "fixture.feature", .required = false},
                                             {.gl_es_version = 0x20000}};
        context.requested_permissions = {"android.permission.INTERNET", "android.permission.READ_EXTERNAL_STORAGE",
                                         "android.permission.WRITE_EXTERNAL_STORAGE", "android.permission.READ_LOGS"};
        context.granted_permissions = {"android.permission.INTERNET", "android.permission.READ_EXTERNAL_STORAGE",
                                       "android.permission.WRITE_EXTERNAL_STORAGE"};
        context.application_enabled = false;  // Package arrays still use each component's enabled flag.
        const auto unrequested = query(0);
        const auto unrequested_root = f.vm.ProtectReferences(std::array{unrequested});
        const auto enabled = query(projections);
        const auto enabled_root = f.vm.ProtectReferences(std::array{enabled});
        const auto all = query(projections | 0x200 | 0x800 | 0x80 | 0x400);
        const auto all_root = f.vm.ProtectReferences(std::array{all});
        for (const auto& item : components) {
            CHECK_FALSE(PackageRef(f, unrequested, item.field, item.type).IsValid());
            const auto projected = PackageRef(f, enabled, item.field, item.type);
            REQUIRE(projected.IsValid());
            REQUIRE(f.model.ArrayLength(projected) == 1);
            const auto first = f.model.GetObjectElement(projected, 0);
            CHECK(f.vm.StringUtf8(PackageRef(f, first, "name", "Ljava/lang/String;")) == item.first);
            const auto both = PackageRef(f, all, item.field, item.type);
            REQUIRE(f.model.ArrayLength(both) == 2);
            CHECK(f.vm.StringUtf8(PackageRef(f, f.model.GetObjectElement(both, 1), "name", "Ljava/lang/String;")) ==
                  "fixture.app.Disabled");
        }
        const auto plain_provider =
            f.model.GetObjectElement(PackageRef(f, enabled, "providers", "[Landroid/content/pm/ProviderInfo;"), 0);
        CHECK_FALSE(PackageRef(f, plain_provider, "uriPermissionPatterns", "[Landroid/os/PatternMatcher;").IsValid());
        const auto provider =
            f.model.GetObjectElement(PackageRef(f, all, "providers", "[Landroid/content/pm/ProviderInfo;"), 0);
        const auto patterns = PackageRef(f, provider, "uriPermissionPatterns", "[Landroid/os/PatternMatcher;");
        REQUIRE(patterns.IsValid());
        REQUIRE(f.model.ArrayLength(patterns) == 1);
        const auto pattern = f.model.GetObjectElement(patterns, 0);
        CHECK(f.vm.StringUtf8(f.On(pattern, "getPath", "()Ljava/lang/String;").ref) == "/read/");
        CHECK(f.On(pattern, "getType", "()I").AsInt() == 1);
        const auto instrumentation = PackageRef(f, all, "instrumentation", "[Landroid/content/pm/InstrumentationInfo;");
        REQUIRE(f.model.ArrayLength(instrumentation) == 1);
        const auto runner = f.model.GetObjectElement(instrumentation, 0);
        CHECK(f.vm.StringUtf8(PackageRef(f, runner, "targetPackage", "Ljava/lang/String;")) == "fixture.target");
        CHECK(PackageField(f, runner, "functionalTest", "Z") == 1);
        CHECK(PackageRef(f, runner, "metaData", "Landroid/os/Bundle;").IsValid());
        const auto features = PackageRef(f, all, "reqFeatures", "[Landroid/content/pm/FeatureInfo;");
        REQUIRE(f.model.ArrayLength(features) == 2);
        CHECK(PackageField(f, f.model.GetObjectElement(features, 0), "flags", "I") == 0);
        CHECK(PackageField(f, f.model.GetObjectElement(features, 1), "reqGlEsVersion", "I") == 0x20000);
        const auto configs = PackageRef(f, all, "configPreferences", "[Landroid/content/pm/ConfigurationInfo;");
        REQUIRE(f.model.ArrayLength(configs) == 2);
        CHECK(PackageField(f, f.model.GetObjectElement(configs, 0), "reqInputFeatures", "I") == 3);
        CHECK(PackageField(f, f.model.GetObjectElement(configs, 1), "reqGlEsVersion", "I") == 0x20000);
        CHECK_FALSE(PackageRef(f, unrequested, "gids", "[I").IsValid());
        const auto gids = PackageRef(f, all, "gids", "[I");
        REQUIRE(f.model.ArrayLength(gids) == 3);
        CHECK(f.model.GetPrimitiveElement(gids, 0) == 3003);
        CHECK(f.model.GetPrimitiveElement(gids, 1) == 1028);
        CHECK(f.model.GetPrimitiveElement(gids, 2) == 1015);
        const auto app = PackageRef(f, all, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        CHECK_FALSE(PackageRef(f, app, "sharedLibraryFiles", "[Ljava/lang/String;").IsValid());

        context.required_shared_libraries = {"javax.obex"};
        context.optional_shared_libraries = {"fixture.optional", "android.test.runner"};
        const auto with_libraries = query(0x400);
        const auto libraries_app =
            PackageRef(f, with_libraries, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        const auto libraries = PackageRef(f, libraries_app, "sharedLibraryFiles", "[Ljava/lang/String;");
        REQUIRE(f.model.ArrayLength(libraries) == 2);
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(libraries, 0)) == "/system/framework/javax.obex.jar");
        CHECK(f.vm.StringUtf8(f.model.GetObjectElement(libraries, 1)) == "/system/framework/android.test.runner.jar");

        context.receiver_components.erase(context.receiver_components.begin());
        context.service_components.erase(context.service_components.begin());
        context.provider_components.erase(context.provider_components.begin());
        const auto disabled = query(projections);
        const auto disabled_root = f.vm.ProtectReferences(std::array{disabled});
        for (const auto& item : components) {
            const auto array = PackageRef(f, disabled, item.field, item.type);
            REQUIRE(array.IsValid());
            CHECK(f.model.ArrayLength(array) == 0);
        }
    }
}

TEST_CASE("PackageManager GET_SIGNATURES caches DER and failures, and returns fresh guest values") {
    const auto path = std::filesystem::path{OGPLAY_SOURCE_DIR};
    const auto signed_apk = ogplay::test::resources::ReadSource(path / "samples/sweetshop/out/ogplay-sweetshop.apk");
    const auto unsigned_apk = ogplay::test::resources::ReadSource(path / "tests/fixtures/ui/rom_window.apk");
    // SHA-256 of the original DER from the fixture's META-INF/ANDROIDD.RSA:
    // openssl pkcs7 -inform DER -print_certs | openssl x509 -outform DER | shasum -a 256
    constexpr auto digest = "cd334e85f922986744ce0d596094f36bfc091d44f3cd636a1733ec00d40537fb";
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        auto& context = *f.context;
        context.package_name = "fixture.app";
        context.package_resource_path = "/data/app/fixture.app-1.apk";
        context.package_inventory_known = true;
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto package = f.vm.NewStringUtf8(context.package_name);
        const auto roots = f.vm.ProtectReferences(std::array{manager, package});
        const auto query = [&](int flags) {
            return f.OnOutcome(manager, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;",
                               {VmValue::Ref(package), VmValue::Int(flags)});
        };
        // Avoid the resource fixture remounting its staging bytes on each call.
        context.apk_bytes = {};
        const auto load = [&](auto bytes) {
            context.sealed_apk_bytes =
                ogplay::test::OwnedMapping(std::make_shared<const std::vector<std::byte>>(bytes.begin(), bytes.end()));
            context.archive = ogplay::loader::ParseApkArchive(context.ApkBytes());
        };
        const auto first_is_signed = backend == InterpreterBackend::switch_dispatch;
        load(first_is_signed ? unsigned_apk.bytes : signed_apk.bytes);
        const auto plain = query(0);
        REQUIRE_FALSE(plain.exception.IsValid());
        CHECK_FALSE(PackageRef(f, plain.value.ref, "signatures", "[Landroid/content/pm/Signature;").IsValid());
        load(first_is_signed ? signed_apk.bytes : unsigned_apk.bytes);
        const auto first = query(0x40);
        const auto first_root = f.vm.ProtectReferences(std::array{first.value.ref, first.exception});
        // Replacing the synthetic fixture backing bytes after the first lookup
        // reveals an accidental reparse of either the success or failure.
        load(first_is_signed ? unsigned_apk.bytes : signed_apk.bytes);
        const auto second = query(0x40);
        if (!first_is_signed) {
            REQUIRE(first.exception.IsValid());
            CHECK(first.exception_class == f.linker.ResolveDescriptor("Ljava/lang/UnsupportedOperationException;"));
            CHECK(second.exception_class == first.exception_class);
            CHECK(second.exception_message == first.exception_message);
            CHECK(first.exception_message.find("no META-INF JAR signature block") != std::string::npos);
            REQUIRE(f.ledger.Unimplemented().size() == 1);
            CHECK(f.ledger.Unimplemented().front().id == "dexvm.package_signatures");
            CHECK(f.ledger.Unimplemented().front().count == 2);
            continue;
        }
        REQUIRE_MESSAGE(!first.exception.IsValid(), first.exception_message);
        REQUIRE_MESSAGE(!second.exception.IsValid(), second.exception_message);
        const auto second_root = f.vm.ProtectReferences(std::array{second.value.ref});
        const auto a = PackageRef(f, first.value.ref, "signatures", "[Landroid/content/pm/Signature;");
        const auto b = PackageRef(f, second.value.ref, "signatures", "[Landroid/content/pm/Signature;");
        REQUIRE(a.IsValid());
        REQUIRE(b.IsValid());
        CHECK(a != b);
        REQUIRE(f.model.ArrayLength(a) == 1);
        REQUIRE(f.model.ArrayLength(b) == 1);
        CHECK(f.model.GetObjectElement(a, 0) != f.model.GetObjectElement(b, 0));
        for (const auto array : {a, b}) {
            const auto bytes = f.On(f.model.GetObjectElement(array, 0), "toByteArray", "()[B").ref;
            CHECK(ogplay::base::Sha256(f.model.ReadByteRegion(bytes, 0, f.model.ArrayLength(bytes))) == digest);
        }
        CHECK(f.ledger.Unimplemented().empty());
    }
}

TEST_CASE("Local PackageManager returns null for unavailable components and permissions") {
    constexpr auto kDisabledName = "fixture.app.Disabled";
    constexpr auto kGetDisabledComponents = 0x200;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        auto& c = *f.context;
        c.package_name = "fixture.app";
        c.activity_inventory_known = c.receiver_inventory_known = c.service_inventory_known =
            c.permission_inventory_known = true;
        c.activity_components = {{.name = kDisabledName, .enabled = false}};
        c.receiver_components = {{.name = kDisabledName, .enabled = false}};
        c.service_components = {{.name = kDisabledName, .enabled = false}};

        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto service = PackageRef(f, manager, "mPM", "Landroid/content/pm/IPackageManager;");
        REQUIRE(service.IsValid());
        const auto service_root = f.vm.ProtectReferences(std::array{service});
        const auto check_null = [](const VmCallOutcome& outcome) {
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
            CHECK(outcome.value.kind == VmValue::Kind::ref);
            CHECK_FALSE(outcome.value.ref.IsValid());
        };
        const auto zero = VmValue::Int(0);
        for (const auto& [package, name, flags] : std::array{
                 std::tuple{c.package_name.c_str(), "fixture.app.Missing", 0},
                 std::tuple{c.package_name.c_str(), kDisabledName, 0},
                 std::tuple{"other.package", kDisabledName, kGetDisabledComponents},
             }) {
            CAPTURE(package);
            CAPTURE(name);
            const auto package_ref = f.vm.NewStringUtf8(package);
            const auto package_root = f.vm.ProtectReferences(std::array{package_ref});
            const auto component = f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                                         {VmValue::Ref(package_ref), VmValue::Ref(f.vm.NewStringUtf8(name))});
            const auto component_root = f.vm.ProtectReferences(std::array{component});
            for (const auto& [method, descriptor] : std::array{
                     std::pair{"getActivityInfo",
                               "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;"},
                     std::pair{"getReceiverInfo",
                               "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;"},
                     std::pair{"getServiceInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ServiceInfo;"},
                 }) {
                CAPTURE(method);
                check_null(
                    f.OnOutcome(service, method, descriptor, {VmValue::Ref(component), VmValue::Int(flags), zero}));
            }
        }
        const auto permission = VmValue::Ref(f.vm.NewStringUtf8("fixture.app.MissingPermission"));
        check_null(f.OnOutcome(service, "getPermissionInfo", "(Ljava/lang/String;I)Landroid/content/pm/PermissionInfo;",
                               {permission, zero}));
        CHECK(f.ledger.Unimplemented().empty());
    }
}

TEST_CASE("PMS entry points silently ignore bits outside their API19 masks") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        f.context->google_play = false;
        auto& c = *f.context;
        c.package_name = "fixture.app";
        c.package_resource_path = "/data/app/fixture.app-1.apk";
        c.package_inventory_known = c.activity_inventory_known = c.receiver_inventory_known =
            c.service_inventory_known = c.permission_inventory_known = true;
        c.activity_components = {{.name = "fixture.app.Entry", .intent_filters = {{{"fixture.ACTIVITY"}}}}};
        c.receiver_components = {{.name = "fixture.app.Entry", .intent_filters = {{{"fixture.RECEIVER"}}}}};
        c.service_components = {{.name = "fixture.app.Entry"}};
        c.provider_components = {{.name = "fixture.app.Entry",
                                  .authority = "fixture.authority",
                                  .intent_filters = {{{"fixture.PROVIDER"}, {"android.intent.category.DEFAULT"}}}}};
        c.instrumentation = {{.name = "fixture.app.Entry", .target_package = c.package_name}};
        c.defined_permissions = {{.name = "fixture.app.Permission", .package_name = c.package_name}};
        c.granted_permissions.insert("fixture.app.Permission");
        const auto base = f.New("Landroid/content/Context;");
        const auto base_root = f.vm.ProtectReferences(std::array{base});
        const auto manager = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
        const auto manager_root = f.vm.ProtectReferences(std::array{manager});
        const auto service = PackageRef(f, manager, "mPM", "Landroid/content/pm/IPackageManager;");
        const auto text = [&](std::string_view value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
        const auto package = text(c.package_name);
        const auto name = text("fixture.app.Entry");
        const auto component = VmValue::Ref(
            f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V", {package, name}));
        const auto action_intent = [&](std::string_view action) {
            return VmValue::Ref(f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {text(action)}));
        };
        const auto activity = action_intent("fixture.ACTIVITY");
        const auto receiver = action_intent("fixture.RECEIVER");
        const auto provider = action_intent("fixture.PROVIDER");
        const auto explicit_service = action_intent("fixture.SERVICE");
        const auto authority = text("fixture.authority");
        const auto permission = text("fixture.app.Permission");
        const auto permissions = VmValue::Ref(f.model.NewObjectArray(
            f.linker.ResolveDescriptor("[Ljava/lang/String;"), f.linker.ResolveDescriptor("Ljava/lang/String;"), 1));
        f.model.SetObjectElement(permissions.ref, 0, permission.ref);
        const auto roots = f.vm.ProtectReferences(std::array{package.ref, name.ref, component.ref, activity.ref,
                                                             receiver.ref, provider.ref, explicit_service.ref,
                                                             authority.ref, permission.ref, permissions.ref});
        f.On(explicit_service.ref, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;",
             {component});
        const auto int_flag = VmValue::Int(0);
        const auto no_ref = VmValue::Ref(VmObjectRef{});
        const auto package_queries = [&](const char* method, const char* descriptor, std::vector<VmValue> args,
                                         std::size_t index, int ignored, auto inspect) {
            CAPTURE(method);
            const auto plain = f.OnOutcome(manager, method, descriptor, args);
            REQUIRE_MESSAGE(!plain.exception.IsValid(), plain.exception_message);
            const auto plain_root = f.vm.ProtectReferences(std::array{plain.value.ref});
            args[index] = VmValue::Int(ignored);
            const auto extra = f.OnOutcome(manager, method, descriptor, args);
            REQUIRE_MESSAGE(!extra.exception.IsValid(), extra.exception_message);
            const auto extra_root = f.vm.ProtectReferences(std::array{extra.value.ref});
            CHECK(inspect(plain.value.ref) == inspect(extra.value.ref));
        };
        const auto name_field = [&](VmObjectRef value) {
            REQUIRE(value.IsValid());
            return f.vm.StringUtf8(PackageRef(f, value, "name", "Ljava/lang/String;"));
        };
        const auto package_field = [&](VmObjectRef value) {
            REQUIRE(value.IsValid());
            return f.vm.StringUtf8(PackageRef(f, value, "packageName", "Ljava/lang/String;"));
        };
        const auto first = [&](VmObjectRef list) {
            REQUIRE(f.On(list, "size", "()I").AsInt() == 1);
            return f.On(list, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
        };
        package_queries("getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;", {package, int_flag},
                        1, 0x20 | 0x10000, package_field);
        package_queries("getInstalledPackages", "(I)Ljava/util/List;", {int_flag}, 0, 0x20 | 0x10000,
                        [&](VmObjectRef value) { return package_field(first(value)); });
        package_queries("getPackagesHoldingPermissions", "([Ljava/lang/String;I)Ljava/util/List;",
                        {permissions, int_flag}, 1, 0x20 | 0x10000,
                        [&](VmObjectRef value) { return package_field(first(value)); });
        package_queries("getApplicationInfo", "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;",
                        {package, int_flag}, 1, 0x41, package_field);
        package_queries("getInstalledApplications", "(I)Ljava/util/List;", {int_flag}, 0, 0x41,
                        [&](VmObjectRef value) { return package_field(first(value)); });
        for (const auto& [method, descriptor] : std::array{
                 std::pair{"getActivityInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;"},
                 std::pair{"getReceiverInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;"},
                 std::pair{"getServiceInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ServiceInfo;"},
                 std::pair{"getProviderInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ProviderInfo;"},
                 std::pair{"getInstrumentationInfo",
                           "(Landroid/content/ComponentName;I)Landroid/content/pm/InstrumentationInfo;"},
             })
            package_queries(method, descriptor, {component, int_flag}, 1, 0x41, name_field);
        package_queries("resolveContentProvider", "(Ljava/lang/String;I)Landroid/content/pm/ProviderInfo;",
                        {authority, int_flag}, 1, 0x41, name_field);
        package_queries("getPermissionInfo", "(Ljava/lang/String;I)Landroid/content/pm/PermissionInfo;",
                        {permission, int_flag}, 1, 0x641, name_field);
        package_queries("queryPermissionsByGroup", "(Ljava/lang/String;I)Ljava/util/List;", {no_ref, int_flag}, 1,
                        0x641, [&](VmObjectRef value) { return name_field(first(value)); });
        package_queries("queryInstrumentation", "(Ljava/lang/String;I)Ljava/util/List;", {package, int_flag}, 1, 0x41,
                        [&](VmObjectRef value) { return name_field(first(value)); });
        package_queries("queryContentProviders", "(Ljava/lang/String;II)Ljava/util/List;", {no_ref, int_flag, int_flag},
                        2, 0x41, [&](VmObjectRef value) { return name_field(first(value)); });
        for (const auto& [method, intent, field, type] : std::array{
                 std::tuple{"queryIntentActivities", activity, "activityInfo", "Landroid/content/pm/ActivityInfo;"},
                 std::tuple{"queryBroadcastReceivers", receiver, "activityInfo", "Landroid/content/pm/ActivityInfo;"},
                 std::tuple{"queryIntentServices", explicit_service, "serviceInfo", "Landroid/content/pm/ServiceInfo;"},
                 std::tuple{"queryIntentContentProviders", provider, "providerInfo",
                            "Landroid/content/pm/ProviderInfo;"},
             })
            package_queries(method, "(Landroid/content/Intent;I)Ljava/util/List;", {intent, int_flag}, 1, 0x101,
                            [&](VmObjectRef value) { return name_field(PackageRef(f, first(value), field, type)); });
        for (const auto& [method, intent, field, type] : std::array{
                 std::tuple{"resolveActivity", activity, "activityInfo", "Landroid/content/pm/ActivityInfo;"},
                 std::tuple{"resolveService", explicit_service, "serviceInfo", "Landroid/content/pm/ServiceInfo;"},
             })
            package_queries(method, "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;", {intent, int_flag},
                            1, 0x101, [&](VmObjectRef value) { return name_field(PackageRef(f, value, field, type)); });

        // The local AIDL entry applies the same mask independently of the Java wrapper.
        const auto direct =
            f.On(service, "getActivityInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
                 {component, VmValue::Int(1), int_flag})
                .ref;
        CHECK(name_field(direct) == "fixture.app.Entry");
        CHECK(f.ledger.Unimplemented().empty());
        c.required_shared_libraries = {"fixture.unresolved"};
        const auto unsupported =
            f.OnOutcome(manager, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;",
                        {package, VmValue::Int(0x400)});
        REQUIRE(unsupported.exception_class == f.linker.ResolveDescriptor("Ljava/lang/UnsupportedOperationException;"));
        CHECK(unsupported.exception_message.find("GET_SHARED_LIBRARY_FILES") != std::string::npos);
        REQUIRE(f.ledger.Unimplemented().size() == 1);
        CHECK(f.ledger.Unimplemented().front().id == "dexvm.package_info_activities");

        c.required_shared_libraries.clear();
        c.device_state.application_enabled_setting = 4;
        const auto disabled =
            f.OnOutcome(manager, "getActivityInfo",
                        "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;", {component, int_flag});
        CHECK(disabled.exception_class ==
              f.linker.ResolveDescriptor("Landroid/content/pm/PackageManager$NameNotFoundException;"));
        const auto until_used =
            f.On(manager, "getActivityInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/ActivityInfo;",
                 {component, VmValue::Int(0x8000)})
                .ref;
        CHECK(name_field(until_used) == "fixture.app.Entry");
        const auto app = PackageRef(f, until_used, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        CHECK(PackageField(f, app, "enabled", "Z") == 1);
    }
}

TEST_CASE("Google Play GMS resource context follows device settings") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        for (const bool enabled : {true, false}) {
            AndroidValueVm f(backend);
            f.context->google_play = enabled;
            if (enabled) {
                const auto apk = ogplay::test::resources::ReadSource(std::filesystem::path(OGPLAY_SOURCE_DIR) /
                                                                     "data/android/19/priv-app/PrebuiltGmsCore.apk");
                f.context->vfs->PutFile("/system/priv-app/PrebuiltGmsCore.apk", apk.bytes, false);
            }
            const auto thread = f.New("Landroid/app/ActivityThread;");
            const auto thread_root = f.vm.ProtectReferences(std::array{thread});
            const auto context = f.On(thread, "getSystemContext", "()Landroid/app/ContextImpl;").ref;
            const auto context_root = f.vm.ProtectReferences(std::array{context});
            const auto text = [&](const char* str) { return VmValue::Ref(f.vm.NewStringUtf8(str)); };
            for (const int flags : {4, 0, 3}) {
                const auto outcome =
                    f.OnOutcome(context, "createPackageContext", "(Ljava/lang/String;I)Landroid/content/Context;",
                                {text("com.google.android.gms"), VmValue::Int(flags)});
                INFO(outcome.exception_message);
                if (!enabled) {
                    REQUIRE(outcome.exception.IsValid());
                    CHECK(f.linker.Class(outcome.exception_class).descriptor ==
                          "Landroid/content/pm/PackageManager$NameNotFoundException;");
                    continue;
                }
                REQUIRE_FALSE(outcome.exception.IsValid());
                REQUIRE(outcome.value.ref.IsValid());
                if (flags != 4) continue;
                const auto remote = outcome.value.ref;
                const auto remote_root = f.vm.ProtectReferences(std::array{remote});
                CHECK(f.On(remote, "isRestricted", "()Z").AsInt() == 1);
                const auto resources = f.On(remote, "getResources", "()Landroid/content/res/Resources;").ref;
                const auto local = f.On(context, "getResources", "()Landroid/content/res/Resources;").ref;
                const auto lookup = [&](VmObjectRef owner, const char* name) {
                    return f
                        .On(owner, "getIdentifier", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I",
                            {text(name), text("drawable"), text("com.google.android.gms")})
                        .AsInt();
                };
                CHECK(lookup(local, "ic_plusone_standard") == 0);
                CHECK(lookup(resources, "unknown_drawable") == 0);
                for (auto prefix : {"ic_plusone_", "global_count_bubble_"}) {
                    for (auto size : {"small", "medium", "standard", "tall"}) {
                        const auto name = std::string(prefix) + size;
                        INFO(name);
                        const auto id = lookup(resources, name.c_str());
                        REQUIRE(id != 0);
                        const auto drawable = f.On(resources, "getDrawable", "(I)Landroid/graphics/drawable/Drawable;",
                                                   {VmValue::Int(id)})
                                                  .ref;
                        REQUIRE(drawable.IsValid());
                        CHECK(f.On(drawable, "getIntrinsicWidth", "()I").AsInt() > 0);
                    }
                }
            }
        }
    }
}

TEST_CASE("PMS and AMS permission decisions share framework-res install-time grants") {
    AndroidValueVm f;
    auto& context = *f.context;
    context.package_name = "fixture.app";
    context.package_resource_path = "/data/app/fixture.app-1.apk";
    context.package_inventory_known = true;
    const auto framework = ogplay::test::resources::ReadSource(context.framework_resource_apk);
    context.vfs->PutFile("/system/framework/framework-res.apk", framework.bytes, false);
    const auto platform =
        ogplay::loader::ReadAndroidManifest(framework.bytes, ogplay::loader::ParseApkArchive(framework.bytes));
    ogplay::loader::AndroidManifestFacts manifest;
    manifest.package = context.package_name;
    for (const auto& permission : platform.defined_permissions)
        manifest.requested_permissions.push_back(permission.name);
    manifest.requested_permissions.push_back("fixture.app.SIGNATURE");
    manifest.requested_permissions.push_back("third.party.UNKNOWN");
    manifest.defined_permissions.push_back({"fixture.app.SIGNATURE", "fixture.app", 2});
    context.requested_permissions = manifest.requested_permissions;
    context.granted_permissions = ogplay::session::ResolveAndroidAppPermissions(manifest, *context.vfs);
    for (const auto& permission : platform.defined_permissions) {
        const auto level = permission.protection_level;
        CHECK(context.granted_permissions.contains(permission.name) == ((level & 0x20U) == 0 && (level & 0xfU) <= 1U));
    }
    CHECK(context.granted_permissions.contains("android.permission.INTERNET"));
    CHECK(context.granted_permissions.contains("android.permission.CAMERA"));
    CHECK_FALSE(context.granted_permissions.contains("android.permission.CHANGE_COMPONENT_ENABLED_STATE"));
    CHECK_FALSE(context.granted_permissions.contains("android.permission.READ_LOGS"));
    CHECK(context.granted_permissions.contains("fixture.app.SIGNATURE"));
    CHECK(context.granted_permissions.contains("third.party.UNKNOWN"));

    const auto base = f.New("Landroid/content/Context;");
    const auto base_root = f.vm.ProtectReferences(std::array{base});
    const auto pm = f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
    const auto pm_root = f.vm.ProtectReferences(std::array{pm});
    const auto package = VmValue::Ref(f.vm.NewStringUtf8(context.package_name));
    const auto package_root = f.vm.ProtectReferences(std::array{package.ref});
    const auto info = f.On(pm, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;",
                           {package, VmValue::Int(0x1000)})
                          .ref;
    const auto info_root = f.vm.ProtectReferences(std::array{info});
    const auto flags = PackageRef(f, info, "requestedPermissionsFlags", "[I");
    const auto am = f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                             {VmValue::Ref(f.vm.NewStringUtf8("activity"))})
                        .ref;
    const auto am_root = f.vm.ProtectReferences(std::array{am});
    for (JniSize i = 0; i < static_cast<JniSize>(context.requested_permissions.size()); ++i) {
        const auto& name = context.requested_permissions[static_cast<std::size_t>(i)];
        const auto permission = VmValue::Ref(f.vm.NewStringUtf8(name));
        const auto permission_root = f.vm.ProtectReferences(std::array{permission.ref});
        const auto expected = context.granted_permissions.contains(name) ? 0 : -1;
        CHECK(f.On(pm, "checkPermission", "(Ljava/lang/String;Ljava/lang/String;)I", {permission, package}).AsInt() ==
              expected);
        CHECK(f.On(am, "checkPermission", "(Ljava/lang/String;II)I",
                   {permission, VmValue::Int(kGuestProcessId), VmValue::Int(static_cast<int>(context.application_uid))})
                  .AsInt() == expected);
        CHECK(((f.model.GetPrimitiveElement(flags, i) & 2U) != 0) == (expected == 0));
    }
    // A requested platform permission must never pass the service permission guard.
    CHECK_THROWS_AS(ogplay::runtime::android_intrinsics::RequireServicePermission(f.context, "READ_LOGS"), VmJavaThrow);
    VirtualFileSystem missing;
    CHECK_THROWS_AS(static_cast<void>(ogplay::session::ResolveAndroidAppPermissions(manifest, missing)),
                    ogplay::session::AndroidAppProcessError);
    const std::array invalid{std::byte{0}};
    missing.PutFile("/system/framework/framework-res.apk", invalid, false);
    CHECK_THROWS_AS(static_cast<void>(ogplay::session::ResolveAndroidAppPermissions(manifest, missing)),
                    ogplay::session::AndroidAppProcessError);
}

TEST_CASE("PMS enabled settings validate names and expose one effective component state") {
    AndroidValueVm f;
    auto& c = *f.context;
    c.package_name = "fixture.app";
    c.package_resource_path = "/data/app/fixture.app-1.apk";
    c.package_inventory_known = c.receiver_inventory_known = c.service_inventory_known = c.activity_inventory_known =
        true;
    c.target_sdk_version = 19;
    c.receiver_components = {{.name = "fixture.app.Receiver", .enabled = false}};
    c.service_components = {{.name = "fixture.app.Service", .enabled = true}};
    const auto pm = f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                             {VmValue::Ref(f.vm.NewStringUtf8("package"))})
                        .ref;
    const auto pm_root = f.vm.ProtectReferences(std::array{pm});
    const auto component = [&](const char* package, const char* name) {
        return f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                     {VmValue::Ref(f.vm.NewStringUtf8(package)), VmValue::Ref(f.vm.NewStringUtf8(name))});
    };
    const auto receiver = component("fixture.app", "fixture.app.Receiver");
    const auto service = component("fixture.app", "fixture.app.Service");
    const auto missing = component("fixture.app", "fixture.app.Missing");
    const auto foreign = component("com.android.vending", "unknown.StoreComponent");
    const auto unknown = component("unknown.app", "unknown.Component");
    const auto roots = f.vm.ProtectReferences(std::array{receiver, service, missing, foreign, unknown});
    const auto set = [&](VmObjectRef target, int state, int flags = 1, int user = 0) {
        return f.OnOutcome(pm, "setComponentEnabledSetting", "(Landroid/content/ComponentName;III)V",
                           {VmValue::Ref(target), VmValue::Int(state), VmValue::Int(flags), VmValue::Int(user)});
    };
    const auto get = [&](VmObjectRef target, int user = 0) {
        return f
            .On(pm, "getComponentEnabledSetting", "(Landroid/content/ComponentName;I)I",
                {VmValue::Ref(target), VmValue::Int(user)})
            .AsInt();
    };
    const auto expect = [&](const VmCallOutcome& result, const char* type) {
        REQUIRE_MESSAGE(result.exception.IsValid(), result.exception_message);
        CHECK(f.linker.Class(result.exception_class).descriptor == type);
    };
    constexpr auto iae = "Ljava/lang/IllegalArgumentException;";
    constexpr auto security = "Ljava/lang/SecurityException;";
    CHECK(get(receiver) == 0);
    CHECK(get(foreign) == 0);
    CHECK(get(VmObjectRef{}, 2) == 2);
    CHECK_FALSE(set(VmObjectRef{}, 99, 0, 2).exception.IsValid());
    expect(set(receiver, 5), iae);
    expect(set(foreign, 5), iae);  // State validation precedes package ownership.
    expect(set(unknown, 1), iae);
    expect(f.OnOutcome(pm, "getComponentEnabledSetting", "(Landroid/content/ComponentName;I)I",
                       {VmValue::Ref(unknown), VmValue::Int(0)}),
           iae);
    expect(set(foreign, 1), security);
    expect(set(missing, 1), iae);
    c.target_sdk_version = 15;
    CHECK_FALSE(set(missing, 1).exception.IsValid());
    CHECK(get(missing) == 1);
    c.target_sdk_version = 19;
    CHECK_FALSE(set(receiver, 3).exception.IsValid());
    CHECK_FALSE(set(receiver, 4).exception.IsValid());
    CHECK(get(receiver) == 0);
    CHECK_FALSE(set(receiver, 1).exception.IsValid());
    CHECK(get(receiver) == 1);
    CHECK(ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Receiver", false));
    CHECK_FALSE(set(service, 2).exception.IsValid());
    CHECK(get(service) == 2);
    CHECK_FALSE(ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Service", true));
    CHECK_FALSE(set(service, 0).exception.IsValid());
    CHECK(get(service) == 0);
    CHECK(ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Service", true));
    CHECK_FALSE(set(receiver, 1, 0).exception.IsValid());  // Same setting never kills the process.
    CHECK_FALSE(c.exit_requested);

    const auto app_setting = [&](int state, int flags = 1) {
        return f.OnOutcome(pm, "setApplicationEnabledSetting", "(Ljava/lang/String;IIILjava/lang/String;)V",
                           {VmValue::Ref(f.vm.NewStringUtf8(c.package_name)), VmValue::Int(state), VmValue::Int(flags),
                            VmValue::Int(0), VmValue::Ref(VmObjectRef{})});
    };
    expect(app_setting(-1), iae);
    CHECK_FALSE(app_setting(2).exception.IsValid());
    CHECK_FALSE(
        ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Receiver", false));
    CHECK(ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Receiver", false,
                                                                         0x200));
    CHECK_FALSE(app_setting(4).exception.IsValid());
    CHECK(ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Receiver", false,
                                                                         0x8000));
    CHECK_FALSE(app_setting(0).exception.IsValid());
    c.application_enabled = false;
    CHECK_FALSE(
        ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Receiver", false));
    CHECK_FALSE(app_setting(1).exception.IsValid());
    CHECK(ogplay::runtime::android_intrinsics::IsPackageComponentEnabled(f.context, "fixture.app.Receiver", false));
    CHECK_FALSE(app_setting(1, 0).exception.IsValid());
    CHECK_FALSE(c.exit_requested);

    // PackageParser component arrays and ComponentInfo.enabled retain Manifest values.
    const auto info =
        f.On(pm, "getReceiverInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
             {VmValue::Ref(receiver), VmValue::Int(0), VmValue::Int(0)})
            .ref;
    REQUIRE(info.IsValid());
    CHECK(PackageField(f, info, "enabled", "Z") == 0);
    const auto package_info = f.On(pm, "getPackageInfo", "(Ljava/lang/String;II)Landroid/content/pm/PackageInfo;",
                                   {VmValue::Ref(f.vm.NewStringUtf8(c.package_name)), VmValue::Int(2), VmValue::Int(0)})
                                  .ref;
    const auto package_root = f.vm.ProtectReferences(std::array{package_info});
    CHECK(f.model.ArrayLength(PackageRef(f, package_info, "receivers", "[Landroid/content/pm/ActivityInfo;")) == 0);
}

TEST_CASE("PMS changed enabled settings without DONT_KILL_APP stop the current process") {
    for (bool application : {false, true}) {
        AndroidValueVm f;
        f.context->package_name = "fixture.app";
        f.context->receiver_components = {{.name = "fixture.app.Receiver", .enabled = false}};
        const auto pm =
            f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                     {VmValue::Ref(f.vm.NewStringUtf8("package"))})
                .ref;
        const auto root = f.vm.ProtectReferences(std::array{pm});
        try {
            if (application) {
                static_cast<void>(f.OnOutcome(pm, "setApplicationEnabledSetting",
                                              "(Ljava/lang/String;IIILjava/lang/String;)V",
                                              {VmValue::Ref(f.vm.NewStringUtf8("fixture.app")), VmValue::Int(2),
                                               VmValue::Int(0), VmValue::Int(0), VmValue::Ref(VmObjectRef{})}));
            } else {
                const auto component =
                    f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                          {VmValue::Ref(f.vm.NewStringUtf8("fixture.app")),
                           VmValue::Ref(f.vm.NewStringUtf8("fixture.app.Receiver"))});
                static_cast<void>(
                    f.OnOutcome(pm, "setComponentEnabledSetting", "(Landroid/content/ComponentName;III)V",
                                {VmValue::Ref(component), VmValue::Int(1), VmValue::Int(0), VmValue::Int(0)}));
            }
            FAIL("changed setting must stop the VM");
        } catch (const DexVmError& error) {
            CHECK(error.Reason() == DexVmErrorReason::thread_stopped);
        }
        CHECK(f.context->exit_requested);
        CHECK(f.vm.ExitCode() == 0);
    }
}

TEST_CASE("PMS preferred activities installer provenance and size checks preserve API19 failures") {
    AndroidValueVm f;
    f.context->package_name = "fixture.app";
    f.context->target_sdk_version = 19;
    const auto pm = f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                             {VmValue::Ref(f.vm.NewStringUtf8("package"))})
                        .ref;
    const auto filter = f.New("Landroid/content/IntentFilter;");
    const auto roots = f.vm.ProtectReferences(std::array{pm, filter});
    const auto null = VmValue::Ref(VmObjectRef{});
    const auto zero = VmValue::Int(0);
    const auto text = [&](const char* value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
    const auto expect = [&](const VmCallOutcome& result, const char* type) {
        REQUIRE_MESSAGE(result.exception.IsValid(), result.exception_message);
        CHECK(f.linker.Class(result.exception_class).descriptor == type);
    };
    const auto add = [&] {
        return f.OnOutcome(
            pm, "addPreferredActivity",
            "(Landroid/content/IntentFilter;I[Landroid/content/ComponentName;Landroid/content/ComponentName;I)V",
            {VmValue::Ref(filter), zero, null, null, zero});
    };
    const auto replace = [&] {
        return f.OnOutcome(
            pm, "replacePreferredActivity",
            "(Landroid/content/IntentFilter;I[Landroid/content/ComponentName;Landroid/content/ComponentName;)V",
            {VmValue::Ref(filter), zero, null, null});
    };
    CHECK_FALSE(add().exception.IsValid());
    expect(replace(), "Ljava/lang/IllegalArgumentException;");
    f.On(filter, "addAction", "(Ljava/lang/String;)V", {text("fixture.ACTION")});
    expect(add(), "Ljava/lang/SecurityException;");
    expect(replace(), "Ljava/lang/SecurityException;");
    CHECK_FALSE(f.OnOutcome(pm, "clearPackagePreferredActivities", "(Ljava/lang/String;)V", {text("fixture.app")})
                    .exception.IsValid());
    expect(f.OnOutcome(pm, "clearPackagePreferredActivities", "(Ljava/lang/String;)V", {text("other.app")}),
           "Ljava/lang/SecurityException;");
    f.context->target_sdk_version = 7;
    CHECK_FALSE(add().exception.IsValid());
    CHECK_FALSE(replace().exception.IsValid());
    CHECK_FALSE(f.OnOutcome(pm, "clearPackagePreferredActivities", "(Ljava/lang/String;)V", {text("other.app")})
                    .exception.IsValid());
    f.context->target_sdk_version = 19;
    f.On(filter, "addDataAuthority", "(Ljava/lang/String;Ljava/lang/String;)V", {text("fixture.host"), null});
    expect(replace(), "Ljava/lang/IllegalArgumentException;");
    f.context->granted_permissions.insert("android.permission.SET_PREFERRED_APPLICATIONS");
    expect(add(), "Ljava/lang/UnsupportedOperationException;");
    const auto install = [&](VmValue target, VmValue installer) {
        return f.OnOutcome(pm, "setInstallerPackageName", "(Ljava/lang/String;Ljava/lang/String;)V",
                           {target, installer});
    };
    expect(install(text("missing.app"), null), "Ljava/lang/IllegalArgumentException;");
    expect(install(text("fixture.app"), text("missing.installer")), "Ljava/lang/IllegalArgumentException;");
    expect(install(text("fixture.app"), text("com.android.vending")), "Ljava/lang/SecurityException;");
    CHECK_FALSE(install(text("fixture.app"), text("fixture.app")).exception.IsValid());
    CHECK(
        f.vm.StringUtf8(
            f.On(pm, "getInstallerPackageName", "(Ljava/lang/String;)Ljava/lang/String;", {text("fixture.app")}).ref) ==
        "fixture.app");
    CHECK_FALSE(install(text("fixture.app"), null).exception.IsValid());
    CHECK_FALSE(f.On(pm, "getInstallerPackageName", "(Ljava/lang/String;)Ljava/lang/String;", {text("fixture.app")})
                    .ref.IsValid());
    f.context->device_state.installer_package_name["fixture.app"] = "com.android.vending";
    expect(install(text("fixture.app"), null), "Ljava/lang/SecurityException;");
    expect(f.OnOutcome(pm, "clearApplicationUserData",
                       "(Ljava/lang/String;Landroid/content/pm/IPackageDataObserver;I)V",
                       {text("fixture.app"), null, zero}),
           "Ljava/lang/SecurityException;");
    const auto size = [&] {
        return f.OnOutcome(pm, "getPackageSizeInfo", "(Ljava/lang/String;ILandroid/content/pm/IPackageStatsObserver;)V",
                           {text("fixture.app"), zero, null});
    };
    expect(size(), "Ljava/lang/SecurityException;");
    f.context->granted_permissions.insert("android.permission.GET_PACKAGE_SIZE");
    expect(size(), "Ljava/lang/UnsupportedOperationException;");
}

TEST_CASE("PMS queryIntentActivityOptions orders specifics and removes duplicate actions and caller") {
    AndroidValueVm f;
    auto& c = *f.context;
    c.package_name = "fixture.app";
    c.package_resource_path = "/data/app/fixture.app-1.apk";
    c.package_inventory_known = c.activity_inventory_known = true;
    using namespace ogplay::loader;
    for (const auto* name : {"fixture.app.First", "fixture.app.Second", "fixture.app.Third"}) {
        AndroidManifestActivityComponent activity;
        activity.name = name;
        activity.intent_filters = {{{"fixture.BASE", std::string(name).ends_with("Third") ? "fixture.B" : "fixture.A"},
                                    {"android.intent.category.DEFAULT"},
                                    false}};
        c.activity_components.push_back(std::move(activity));
    }
    const auto pm = f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                             {VmValue::Ref(f.vm.NewStringUtf8("package"))})
                        .ref;
    const auto intent =
        f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("fixture.BASE"))});
    const auto specific =
        f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {VmValue::Ref(f.vm.NewStringUtf8("fixture.A"))});
    const auto make_component = [&](const char* name) {
        return f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                     {VmValue::Ref(f.vm.NewStringUtf8("fixture.app")), VmValue::Ref(f.vm.NewStringUtf8(name))});
    };
    const auto second = make_component("fixture.app.Second"), caller = make_component("fixture.app.Third");
    const auto roots = f.vm.ProtectReferences(std::array{pm, intent, specific, second, caller});
    f.On(specific, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;", {VmValue::Ref(second)});
    const auto specifics = f.model.NewObjectArray(f.linker.ResolveDescriptor("[Landroid/content/Intent;"),
                                                  f.linker.ResolveDescriptor("Landroid/content/Intent;"), 1);
    const auto specifics_root = f.vm.ProtectReferences(std::array{specifics});
    f.model.SetObjectElement(specifics, 0, specific);
    const auto query = [&](VmObjectRef from, VmObjectRef items, int flags = 0, int user = 0) {
        return f
            .On(pm, "queryIntentActivityOptions",
                "(Landroid/content/ComponentName;[Landroid/content/Intent;[Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
                {VmValue::Ref(from), VmValue::Ref(items), VmValue::Ref(VmObjectRef{}), VmValue::Ref(intent),
                 VmValue::Ref(VmObjectRef{}), VmValue::Int(flags), VmValue::Int(user)})
            .ref;
    };
    const auto generic = query(VmObjectRef{}, VmObjectRef{}, 0x40);
    const auto generic_root = f.vm.ProtectReferences(std::array{generic});
    CHECK(f.On(generic, "size", "()I").AsInt() == 2);
    const auto result = query(caller, specifics);
    const auto result_root = f.vm.ProtectReferences(std::array{result});
    CHECK(f.On(result, "size", "()I").AsInt() == 1);
    const auto ri = f.On(result, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
    CHECK(PackageField(f, ri, "specificIndex", "I") == 0);
    const auto ai = PackageRef(f, ri, "activityInfo", "Landroid/content/pm/ActivityInfo;");
    // API19 reuses the first generic result matching the specific action, even for an explicit specific.
    CHECK(f.vm.StringUtf8(PackageRef(f, ai, "name", "Ljava/lang/String;")) == "fixture.app.First");
    CHECK_FALSE(PackageRef(f, ri, "filter", "Landroid/content/IntentFilter;").IsValid());
    CHECK(f.On(query(VmObjectRef{}, specifics, 0, 1), "size", "()I").AsInt() == 0);
    // Implicit specifics resolve through the same local resolver.
    f.On(specific, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;",
         {VmValue::Ref(VmObjectRef{})});
    const auto implicit = query(caller, specifics, 0x40);
    const auto implicit_root = f.vm.ProtectReferences(std::array{implicit});
    CHECK(f.On(implicit, "size", "()I").AsInt() == 1);
    static_cast<void>(f.vm.CollectGarbage("activity-options"));
    const auto implicit_ri = f.On(implicit, "get", "(I)Ljava/lang/Object;", {VmValue::Int(0)}).ref;
    CHECK(PackageRef(f, implicit_ri, "filter", "Landroid/content/IntentFilter;").IsValid());
}
