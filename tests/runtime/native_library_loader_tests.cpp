#include "runtime/boundary/core/boundary_symbols.h"
#include "ogplay/runtime/dexvm/big_int_runtime.h"
#include <set>
#include "ogplay/runtime/integration/native_activity_runtime.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "runtime/integration/dexvm_android/shared.h"
#include "../fixtures/bitmap_decode_data.h"
#include <chrono>
#include <cstdlib>
#include <atomic>
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "../dexvm/boot_dex.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <future>
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include <thread>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include "ogplay/runtime/dexvm/reflection.h"

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/byte_order.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/logger.h"
#include "ogplay/loader/elf.h"
#include "ogplay/runtime/dexvm/access_flags.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "ogplay/runtime/integration/native_library_loader.h"
#include "ogplay/runtime/integration/apk_assets.h"
#include "ogplay/runtime/jni/jni.h"
#include "ogplay/runtime/jni/jni_java_vm.h"
#include "ogplay/runtime/jni/jni_field_store.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "ogplay/runtime/jni/jni_object_array.h"
#include "ogplay/runtime/jni_guest/jni_guest_abi.h"
#include "ogplay/runtime/jni_guest/jni_guest_static_calls.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/cpu/interpreter.h"
#include "ogplay/memory/bus.h"
#include "ogplay/session/android_app_process.h"
#include "ogplay/session/dex_activity_lifecycle.h"
#include "ogplay/video/fake_video_player.h"

#include "native_library_fixture.h"
#include "resources_test_support.h"
#include "runtime/boundary/modules/module_catalog.h"
#include "../interpreter_backends.h"

using namespace ogplay::test::native_library;

TEST_CASE("native library path lookup is side effect free and returns loadable APK and system paths") {
    using namespace ogplay;
    FixtureProcess fixture;
    auto other_abi = Library("liba.so", AppElf({"liba.so", "libwrongabi.so", std::nullopt}));
    other_abi.abi = loader::AndroidArmAbi::armeabi;
    loader::ApkNativeLibraryInventory inventory{{
        Library("liba.so", AppElf({"liba.so", "", std::nullopt})),
        std::move(other_abi),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    auto system_image = AppElf({"liba.so", "", std::nullopt});
    auto bundled_image = AppElf({"libbundled.so", "", std::nullopt});
    const runtime::BionicModuleSource system[]{{"liba.so", system_image}, {"libbundled.so", bundled_image}};
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), system);
    const auto count = fixture.process->ApplicationModuleCount();
    const auto apk_path = libraries.FindLibraryPath("a");
    const auto system_path = libraries.FindLibraryPath("bundled");
    REQUIRE(apk_path == "/data/app-lib/liba.so");
    REQUIRE(system_path == "/system/lib/libbundled.so");
    CHECK(libraries.FindLibraryPath("GLESv3") == "/system/lib/libGLESv3.so");
    CHECK_FALSE(libraries.FindLibraryPath("missing"));
    for (const auto name : {"", "../a", "a/b", "a\\b", "/system/lib/liba.so"}) {
        CHECK_FALSE(libraries.FindLibraryPath(name));
    }
    CHECK_FALSE(libraries.FindLibraryPath(std::string_view{"a\0suffix", 8}));
    CHECK(libraries.Records().empty());
    CHECK(fixture.process->ApplicationModuleCount() == count);

    const auto access = fixture.process->GuestMemoryAccess();
    const auto symbols = runtime::detail::BuildAndroidBoundarySymbols();
    const runtime::BionicHleSymbolProvider provider(symbols);
    for (const auto& path : {*apk_path, *system_path}) {
        const auto records_before = libraries.Records().size();
        const auto scratch = access.allocate(static_cast<std::uint32_t>(path.size() + 1U));
        std::vector<std::byte> bytes(path.size() + 1U);
        for (std::size_t i = 0; i < path.size(); ++i)
            bytes[i] = static_cast<std::byte>(path[i]);
        access.write(scratch, bytes);
        runtime::A32GuestCallFrame frame{*provider.Lookup("libdl.so", "dlopen"), {scratch.Value(), 1U, 0U, 0U}, {}};
        CHECK(fixture.process->Invoke(frame).return_value != 0U);
        access.release(scratch, static_cast<std::uint32_t>(bytes.size()));
        CHECK(libraries.Records().size() == records_before);
        CHECK(libraries.LoadPath(path, 7U).canonical_path == path);
    }
}

TEST_CASE("native library loader appends dependency constructors and one explicit JNI_OnLoad") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{{
        Library("liba.so", AppElf({"liba.so", "libb.so", 0x00010006U})),
        Library("libb.so", AppElf({"libb.so", "", 0x00010004U})),
        Library("libplain.so", AppElf({"libplain.so", "", std::nullopt})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected);

    const auto first = libraries.LoadLibrary("a", 7U);
    CHECK(first.initialized_modules == std::vector<std::string>{"libb.so", "liba.so"});
    CHECK(first.jni_version == 0x00010006U);
    CHECK(fixture.process->ApplicationModuleCount() == 2U);
    CHECK(fixture.process->HasLoadedModule("liba.so"));
    CHECK(fixture.process->HasLoadedModule("libb.so"));

    const auto repeated = libraries.LoadPath(runtime::NativeLibraryLoader::SyntheticGuestPath("liba.so"), 7U);
    CHECK(repeated.handle == first.handle);
    CHECK(repeated.already_loaded);
    CHECK_FALSE(repeated.recursive);
    CHECK(repeated.initialized_modules.empty());
    const auto registry_snapshot = libraries.TrySnapshot();
    REQUIRE(registry_snapshot);
    CHECK(registry_snapshot->total == libraries.Records().size());
    auto records = libraries.Records();
    REQUIRE(records.size() == 1U);
    CHECK(records[0].jni_on_load_calls == 1U);

    const auto dependency = libraries.LoadLibrary("b", 7U);
    CHECK(dependency.initialized_modules.empty());
    CHECK(dependency.jni_version == 0x00010004U);
    records = libraries.Records();
    REQUIRE(records.size() == 2U);
    CHECK(records[0].jni_on_load_calls == 1U);
    CHECK(records[1].jni_on_load_calls == 1U);
    const auto plain = libraries.LoadLibrary("plain", 7U);
    CHECK_FALSE(plain.jni_version.has_value());
    records = libraries.Records();
    REQUIRE(records.size() == 3U);
    CHECK(records[2].jni_on_load_calls == 0U);
    CHECK_THROWS_WITH_AS(static_cast<void>(libraries.LoadLibrary("a", 8U)),
                         "native library is already associated with another ClassLoader: "
                         "/data/app-lib/liba.so",
                         runtime::NativeLibraryLoadError);

    fixture.process->Stop();
    CHECK_FALSE(fixture.process->Running());
    CHECK(fixture.process->AttachedJniThreadCount() == 0U);
}

TEST_CASE("native library loader resolves Bionic dependencies after rootless startup") {
    using namespace ogplay;
    FixtureProcess fixture;
    auto application = AppElf({"libusesystem.so", "libstdc++.so", runtime::kJniVersion1_6});
    auto libstdcpp = AppElf({"libstdc++.so", "", std::nullopt});
    loader::ApkNativeLibraryInventory inventory{{
        Library("libusesystem.so", application),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    const runtime::BionicModuleSource system[]{{"libstdc++.so", libstdcpp}};
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), system);

    const auto loaded = libraries.LoadLibrary("usesystem", 7U);
    CHECK(loaded.initialized_modules == std::vector<std::string>{"libstdc++.so", "libusesystem.so"});
    CHECK(fixture.process->HasLoadedModule("libstdc++.so"));
    CHECK(fixture.process->HasLoadedModule("libusesystem.so"));
    CHECK(loaded.jni_version == runtime::kJniVersion1_6);
}

TEST_CASE("native library loader resolves APK modules by inventory or ELF SONAME") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{{
        Library("libconsumer-alias.so", AppElf({"libconsumer-alias.so", "Tales.final.so", std::nullopt})),
        Library("libconsumer-inventory.so", AppElf({"libconsumer-inventory.so", "libTales.final.so", std::nullopt})),
        Library("libTales.final.so", AppElf({"Tales.final.so", "", std::nullopt})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected);

    SUBCASE("explicit load keeps the inventory identity") {
        const auto loaded = libraries.LoadLibrary("Tales.final", 3U);
        CHECK(loaded.initialized_modules == std::vector<std::string>{"libTales.final.so"});
        REQUIRE(libraries.Records().size() == 1U);
        CHECK(libraries.Records()[0].soname == "libTales.final.so");
        CHECK(fixture.process->HasLoadedModule("libTales.final.so"));
        CHECK(fixture.process->HasLoadedModule("Tales.final.so"));
    }

    SUBCASE("DT_NEEDED resolves the ELF SONAME alias") {
        const auto loaded = libraries.LoadLibrary("consumer-alias", 3U);
        CHECK(loaded.initialized_modules == std::vector<std::string>{"libTales.final.so", "libconsumer-alias.so"});
        CHECK(fixture.process->ApplicationModuleCount() == 2U);
    }

    SUBCASE("DT_NEEDED resolves the inventory basename") {
        const auto loaded = libraries.LoadLibrary("consumer-inventory", 3U);
        CHECK(loaded.initialized_modules == std::vector<std::string>{"libTales.final.so", "libconsumer-inventory.so"});
        CHECK(fixture.process->ApplicationModuleCount() == 2U);
    }
}

TEST_CASE("native library loader reuses a loaded API19 DT_NEEDED basename") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{{
        Library("libapp.so", AppElf({"libapp.so", "D:/ndk/libdep.so", std::nullopt})),
        Library("libdep.so", AppElf({"libalias.so", "", std::nullopt})),
        Library("libother.so", AppElf({"libother.so", "D:/ndk/libalias.so", std::nullopt})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected);

    SUBCASE("the loaded library is reused under its file name") {
        const auto dependency = libraries.LoadLibrary("dep", 7U);
        REQUIRE(dependency.initialized_modules == std::vector<std::string>{"libdep.so"});
        const auto loaded = libraries.LoadLibrary("app", 7U);
        CHECK(loaded.initialized_modules == std::vector<std::string>{"libapp.so"});
        CHECK(fixture.process->ApplicationModuleCount() == 2U);
    }
    SUBCASE("an unloaded library is not selected by the path basename") {
        CHECK_THROWS_WITH_AS(static_cast<void>(libraries.LoadLibrary("app", 7U)),
                             "required ELF module is unavailable: D:/ndk/libdep.so", runtime::NativeLibraryLoadError);
        CHECK(fixture.process->ApplicationModuleCount() == 0U);
    }
    SUBCASE("a SONAME alias is not a loaded file name") {
        static_cast<void>(libraries.LoadLibrary("dep", 7U));
        CHECK_THROWS_WITH_AS(static_cast<void>(libraries.LoadLibrary("other", 7U)),
                             "required ELF module is unavailable: D:/ndk/libalias.so", runtime::NativeLibraryLoadError);
    }
    SUBCASE("a bundled system library is resident by basename before its first mapping") {
        FixtureProcess fresh;
        loader::ApkNativeLibraryInventory system_app{{
            Library("libapp.so", AppElf({"libapp.so", "D:/ndk/libstdc++.so", std::nullopt})),
        }};
        const auto system_selected = loader::SelectApkNativeLibraries(system_app, loader::AndroidArmAbi::armeabi_v7a);
        const auto image = AppElf({"libstdc++.so", "", std::nullopt});
        const runtime::BionicModuleSource system[]{{"libstdc++.so", image}};
        runtime::NativeLibraryLoader system_loader(*fresh.process, system_selected, runtime::SelectBionicProfile(19),
                                                   system);
        REQUIRE_FALSE(fresh.process->HasLoadedModule("libstdc++.so"));
        const auto loaded = system_loader.LoadLibrary("app", 7U);
        CHECK(loaded.initialized_modules == std::vector<std::string>{"libstdc++.so", "libapp.so"});
    }
}

TEST_CASE("native library loader keeps malformed unresolved and bad JNI failures stable") {
    using namespace ogplay;
    FixtureProcess fixture;
    std::vector<std::byte> malformed(4, std::byte{});
    loader::ApkNativeLibraryInventory inventory{{
        Library("libbad.so", std::move(malformed)),
        Library("libmissing.so", AppElf({"libmissing.so", "libabsent.so", std::nullopt})),
        Library("libversion.so", AppElf({"libversion.so", "", 0x00090009U})),
        Library("liberr.so", AppElf({"liberr.so", "", 0xffffffffU})),
        Library("libalias.so", AppElf({"libother.so", "", std::nullopt})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected);

    try {
        static_cast<void>(libraries.LoadLibrary("bad", 3U));
        FAIL("malformed ELF load unexpectedly succeeded");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::malformed_elf);
    }
    try {
        static_cast<void>(libraries.LoadLibrary("missing", 3U));
        FAIL("unresolved dependency load unexpectedly succeeded");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::unresolved_dependency);
        const auto first_message = std::string(error.what());
        try {
            static_cast<void>(libraries.LoadLibrary("missing", 3U));
            FAIL("failed library retry unexpectedly succeeded");
        } catch (const runtime::NativeLibraryLoadError& repeated) {
            CHECK(repeated.Reason() == error.Reason());
            CHECK(repeated.what() == first_message);
        }
    }
    try {
        static_cast<void>(libraries.LoadLibrary("version", 3U));
        FAIL("invalid JNI version unexpectedly succeeded");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::invalid_jni_version);
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            static_cast<void>(libraries.LoadLibrary("err", 3U));
            FAIL("JNI_ERR unexpectedly succeeded");
        } catch (const runtime::NativeLibraryLoadError& error) {
            CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::jni_on_load_failure);
            CHECK_FALSE(error.PendingThrowable());
            CHECK(std::string_view(error.what()).find("JNI_ERR") != std::string_view::npos);
        }
    }
    const auto alias = libraries.LoadLibrary("alias", 3U);
    CHECK(alias.initialized_modules == std::vector<std::string>{"libalias.so"});
    CHECK(fixture.process->HasLoadedModule("libalias.so"));
    CHECK(fixture.process->HasLoadedModule("libother.so"));
    CHECK_THROWS_AS(static_cast<void>(libraries.LoadPath("C:/host/libbad.so", 3U)), runtime::NativeLibraryLoadError);
    CHECK(libraries.Records().size() == 5U);
}

TEST_CASE("JNI_OnLoad transfers a pending throwable once before Java continues") {
    using namespace ogplay;
    using namespace runtime;
    using namespace runtime::dexvm;
    ApplicationProcess fixture(InterpreterBackend::threaded, std::nullopt, "aps5.dex");
    auto& vm = fixture.bridge->Vm();
    auto& env = fixture.session->Environment();
    const auto owner = vm.Linker().ResolveDescriptor("Lfixture/Aps5;");
    const auto method = vm.Linker().FindDirectMethod(owner, "catchOnLoad", "(Ljava/lang/String;)Ljava/lang/Throwable;");
    REQUIRE(method);
    const auto original = vm.MakeThrowable("Ljava/lang/NoSuchMethodError;", "missing native method");
    const auto throwable = env.NewGlobalRef(1, fixture.bridge->PublishLocal(original));
    REQUIRE_FALSE(throwable.IsNull());
    const auto load = [&](const std::string& path) {
        return vm.Call(*method, std::array{VmValue::Ref(vm.NewStringUtf8(path))});
    };

    const std::string plain = "/data/data/fixture/files/libplainerr.so";
    fixture.filesystem.PutFile(plain, AppElf({"libplainerr.so", "", 0xffffffffU}), false);
    const auto no_pending = load(plain);
    REQUIRE(no_pending.exception.IsValid());
    CHECK(vm.Linker().Class(no_pending.exception_class).descriptor == "Ljava/lang/UnsatisfiedLinkError;");
    CHECK_FALSE(env.ExceptionCheck(1));

    for (const auto result : {0xffffffffU, 0x00010006U, 0x00090009U}) {
        const auto name = "libpending" + std::to_string(result) + ".so";
        const auto path = "/data/data/fixture/files/" + name;
        auto image = AppElf({.soname = name, .dependency = {}, .jni_version = result, .constructor = false});
        // Root-thread JNI_OnLoad calls JNIEnv::Throw(global) and returns the supplied bits.
        const std::array code{
            0xe92d4010U,
            0xe59f0010U,
            0xe59f1010U,
            0xe59fc010U,
            0xe12fff3cU,
            0xe59f000cU,
            0xe8bd8010U,
            fixture.session->GuestEnvironment().Value(),
            throwable.Value(),
            EnvironmentThunk("Throw"),
            result,
        };
        for (std::size_t i = 0; i < code.size(); ++i)
            Put32(image, 0x1000U + 4U * i, code[i]);
        fixture.filesystem.PutFile(path, image, false);
        const auto caught = load(path);
        REQUIRE_MESSAGE(!caught.exception.IsValid(), caught.exception_message);
        CHECK(caught.value.ref == original);
        CHECK_FALSE(env.ExceptionCheck(1));
        const auto records = fixture.libraries->Records();
        const auto failed = std::ranges::find(records, name, &NativeLibraryRecord::soname);
        REQUIRE(failed != records.end());
        CHECK(failed->state == NativeLibraryLoadState::failed);
        const auto retry = load(path);
        REQUIRE(retry.exception.IsValid());
        CHECK(vm.Linker().Class(retry.exception_class).descriptor == "Ljava/lang/UnsatisfiedLinkError;");
        CHECK_FALSE(env.ExceptionCheck(1));
    }
    // A failed load must not claim an exception that predates JNI_OnLoad.
    const std::string prior = "/data/data/fixture/files/libprior.so";
    fixture.filesystem.PutFile(prior, AppElf({"libprior.so", "", 0xffffffffU}), false);
    env.Throw(1, throwable);
    try {
        static_cast<void>(fixture.libraries->LoadPath(prior, fixture.context->application_class_loader_token));
        FAIL("JNI_ERR unexpectedly succeeded");
    } catch (const NativeLibraryLoadError& error) {
        CHECK(error.Reason() == NativeLibraryLoadErrorReason::jni_on_load_failure);
        CHECK_FALSE(error.PendingThrowable());
    }
    REQUIRE(env.PendingExceptionMetadata(1));
    CHECK(env.PendingExceptionMetadata(1)->throwable == vm.Model().ToIdentity(original));
    env.ExceptionClear(1);
    env.DeleteGlobalRef(1, throwable);
}

TEST_CASE("DexVM System load APIs support nested JNI OnLoad Java reentry") {
    using namespace ogplay;
    auto backend = runtime::dexvm::InterpreterBackend::threaded;
    for (const auto selected_backend : test::InterpreterBackends()) {
        SUBCASE(selected_backend == runtime::dexvm::InterpreterBackend::threaded ? "threaded interpreter"
                                                                                 : "switch interpreter") {
            backend = selected_backend;
        }
    }
    auto libc = LibcElf();
    auto a = AppElf({"liba.so", "libc.so", runtime::kJniVersion1_6, true, true});
    auto b = AppElf({"libb.so", "", runtime::kJniVersion1_4});
    auto path = AppElf({"libPath.so", "", runtime::kJniVersion1_4});
    auto vfs = AppElf({"libvfs.so", "", runtime::kJniVersion1_6});
    auto bundled = AppElf({"libbundled.so", "", std::nullopt});
    std::array module_inputs{
        loader::Elf32ModuleInput{"liba.so", a, memory::GuestAddress{0x20000000U}},
        loader::Elf32ModuleInput{"libc.so", libc, memory::GuestAddress{0x10000000U}},
    };
    runtime::VirtualFileSystem filesystem;
    filesystem.PutFile("/data/data/fixture/files/libvfs.so", vfs, false);
    filesystem.AddPathAlias("/data/data/fixture/lib", "/data/app-lib");
    auto session = runtime::AndroidGuestCallSession::Start(
        {19, "liba.so", module_inputs, {}, 64, 36, UINT64_C(200000), 1, &filesystem, {}});
    loader::ApkNativeLibraryInventory inventory{{
        Library("liba.so", a),
        Library("libb.so", b),
        Library("libPath.so", path),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    const runtime::BionicModuleSource system[]{{"libbundled.so", bundled}};
    runtime::NativeLibraryLoader libraries(session->Process(), selected, runtime::SelectBionicProfile(19), system);
    auto context = std::make_shared<runtime::DexVmAndroidContext>();
    test::BindBootDexArchive(*context);
    context->session = session.get();
    context->native_libraries = &libraries;
    base::CapabilityLedger ledger;
    auto catalog = runtime::AndroidIntrinsicCatalog(context);
    auto bridge = std::make_unique<runtime::DexVmGuestBridge>(
        *session, ReadDexFixture("aps5.dex"), catalog, context, ledger, nullptr,
        runtime::DexVmBridgeConfig{.interpreter = {.backend = backend},
                                   .configure_core_services = test::BindCoreBootFixtureFacts},
        test::ReadBootDex());
    context->threads = &bridge->Threads();

    const auto aps5_class = bridge->Linker().FindClass("Lfixture/Aps5;");
    REQUIRE(aps5_class.has_value());
    const auto method = [&](const std::string_view name, const std::string_view descriptor) {
        const auto found = bridge->Linker().FindDirectMethod(*aps5_class, std::string(name), std::string(descriptor));
        REQUIRE(found.has_value());
        return *found;
    };
    const auto expect_link_error = [&](const runtime::dexvm::VmCallOutcome& outcome) {
        REQUIRE(outcome.exception.IsValid());
        CHECK(bridge->Linker().Class(outcome.exception_class).descriptor == "Ljava/lang/UnsatisfiedLinkError;");
    };

    const auto nested = bridge->Vm().Call(method("start", "()V"), {});
    REQUIRE_MESSAGE(!nested.exception.IsValid(), nested.exception_message);
    auto records = libraries.Records();
    REQUIRE(records.size() == 2U);
    CHECK(records[0].soname == "liba.so");
    CHECK(records[0].jni_on_load_calls == 1U);
    CHECK(records[1].soname == "libb.so");
    CHECK(records[1].jni_on_load_calls == 1U);

    const auto load_path = method("loadPath", "(Ljava/lang/String;)V");
    const auto call_with_string = [&](const runtime::dexvm::VmMethodId target, const std::string& value) {
        const std::array arguments{runtime::dexvm::VmValue::Ref(bridge->Vm().NewStringUtf8(value))};
        return bridge->Vm().Call(target, arguments);
    };
    const auto alias_result = call_with_string(load_path, "/data/data/fixture/lib/libPath.so");
    REQUIRE_MESSAGE(!alias_result.exception.IsValid(), alias_result.exception_message);
    const auto mixed_case = call_with_string(load_path, "/DATA/DATA/FIXTURE/LIB/LIBPATH.SO");
    REQUIRE_MESSAGE(!mixed_case.exception.IsValid(), mixed_case.exception_message);
    const auto logical_result = call_with_string(method("loadLibrary", "(Ljava/lang/String;)V"), "Path");
    REQUIRE_MESSAGE(!logical_result.exception.IsValid(), logical_result.exception_message);
    const auto runtime_load = method("runtimeLoadLibrary", "(Ljava/lang/String;)V");
    const auto runtime_result = call_with_string(runtime_load, "Path");
    REQUIRE_MESSAGE(!runtime_result.exception.IsValid(), runtime_result.exception_message);
    expect_link_error(call_with_string(runtime_load, "missing"));
    for (const auto* logical : {"soundpool", "media_jni"}) {
        REQUIRE_FALSE(call_with_string(runtime_load, logical).exception.IsValid());
        REQUIRE_FALSE(call_with_string(method("loadLibrary", "(Ljava/lang/String;)V"), logical).exception.IsValid());
    }
    records = libraries.Records();
    const auto alias_found = std::ranges::find(records, "libPath.so", &runtime::NativeLibraryRecord::soname);
    REQUIRE(alias_found != records.end());
    const auto alias_record = *alias_found;
    CHECK(alias_record.canonical_path == "/data/app-lib/libPath.so");
    CHECK(libraries.LoadLibrary("Path", alias_record.class_loader).handle == alias_record.handle);
    const auto resolved_path = libraries.FindLibraryPath("Path");
    REQUIRE(resolved_path.has_value());
    const auto path_result = call_with_string(load_path, *resolved_path);
    REQUIRE_MESSAGE(!path_result.exception.IsValid(), path_result.exception_message);

    const auto vfs_result = call_with_string(load_path, "/data/data/fixture/files/./LIBVFS.so");
    REQUIRE_MESSAGE(!vfs_result.exception.IsValid(), vfs_result.exception_message);
    const auto vfs_repeated = call_with_string(load_path, "/data/data/fixture/files/libvfs.so");
    REQUIRE_MESSAGE(!vfs_repeated.exception.IsValid(), vfs_repeated.exception_message);

    const auto load_library = method("loadLibrary", "(Ljava/lang/String;)V");
    expect_link_error(call_with_string(load_library, "missing"));
    expect_link_error(call_with_string(load_path, "/data/data/fixture/lib/libmissing.so"));
    expect_link_error(call_with_string(load_path, "/data/data/fixture/lib/../lib/libPath.so"));
    try {
        static_cast<void>(libraries.LoadPath("/data/data/fixture/lib/libmissing.so", 0U));
        FAIL("missing alias library must fail");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::library_not_found);
    }
    try {
        static_cast<void>(libraries.LoadPath("/data/data/fixture/lib/../lib/libPath.so", 0U));
        FAIL("alias traversal must fail");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::invalid_request);
    }
    expect_link_error(call_with_string(load_path, "/data/local/tmp/libmissing.so"));

    records = libraries.Records();
    REQUIRE(records.size() == 4U);
    for (const auto& record : records)
        CHECK(record.jni_on_load_calls == 1U);
    CHECK(std::ranges::count(records, "libPath.so", &runtime::NativeLibraryRecord::soname) == 1);
    CHECK(records[3].canonical_path == "/data/data/fixture/files/libvfs.so");
    CHECK(records[3].soname == "libvfs.so");
    CHECK(records[3].jni_on_load_calls == 1U);

    const auto system_path = libraries.FindLibraryPath("bundled");
    REQUIRE(system_path.has_value());
    const auto system_result = call_with_string(load_path, *system_path);
    REQUIRE_MESSAGE(!system_result.exception.IsValid(), system_result.exception_message);
    CHECK(session->Process().HasLoadedModule("libbundled.so"));

    bridge.reset();
    session->Stop();
    CHECK_FALSE(session->Running());
}

TEST_CASE("System loadLibrary runs ELF and JNI initializers on the calling Java thread") {
    using namespace ogplay;
    using namespace runtime;
    using namespace runtime::dexvm;
    auto libc = LibcElf();
    auto root = AppElf({"libroot.so", "libc.so", kJniVersion1_6});
    const std::array inputs{
        loader::Elf32ModuleInput{"libroot.so", root, memory::GuestAddress{0x20000000U}},
        loader::Elf32ModuleInput{"libc.so", libc, memory::GuestAddress{0x10000000U}},
    };
    VirtualFileSystem filesystem;
    auto session =
        AndroidGuestCallSession::Start({19, "libroot.so", inputs, {}, 64, 36, UINT64_C(200000), 1, &filesystem, {}});
    const auto memory = session->Process().GuestMemoryAccess();
    std::array<std::byte, 8> observations{};
    const auto thread_ids = memory.allocate(static_cast<std::uint32_t>(observations.size()));
    memory.write(thread_ids, observations);
    loader::ApkNativeLibraryInventory inventory{{
        Library("liba.so", AppElf({.soname = "liba.so",
                                   .dependency = {},
                                   .jni_version = kJniVersion1_6,
                                   .jni_initializer_thread_ids = thread_ids})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    NativeLibraryLoader libraries(session->Process(), selected);
    auto context = std::make_shared<DexVmAndroidContext>();
    test::BindBootDexArchive(*context);
    context->session = session.get();
    context->native_libraries = &libraries;
    base::CapabilityLedger ledger;
    DexVmGuestBridge bridge(*session, ReadDexFixture("aps5.dex"), AndroidIntrinsicCatalog(context), context, ledger,
                            nullptr,
                            DexVmBridgeConfig{.interpreter = {.backend = InterpreterBackend::threaded},
                                              .configure_core_services = test::BindCoreBootFixtureFacts},
                            test::ReadBootDex());
    auto& threads = bridge.Threads();
    context->threads = &threads;
    const auto owner = bridge.Linker().ResolveDescriptor("Lfixture/Aps5;");
    const auto worker = bridge.Model().NewInstance(owner, bridge.Linker().Class(owner).instance_slots);
    threads.Start(worker, "library-loader", threads.AllocateThreadId());
    threads.Join(worker);
    const auto failure = threads.TakeFailure();
    REQUIRE_MESSAGE(!failure, failure.value_or(""));

    const auto records = libraries.Records();
    REQUIRE(records.size() == 1U);
    CHECK(records.front().state == NativeLibraryLoadState::loaded);
    CHECK(records.front().jni_on_load_calls == 1U);
    memory.read(thread_ids, observations);
    const std::span<const std::byte> observed_bytes{observations};
    const auto constructor_thread = base::ReadLittleEndian<std::uint32_t>(observed_bytes, 0U);
    const auto on_load_thread = base::ReadLittleEndian<std::uint32_t>(observed_bytes, 4U);
    CHECK_NE(constructor_thread, 0U);
    CHECK_NE(constructor_thread, AndroidGuestProcess::kRootThreadId);
    CHECK(on_load_thread == constructor_thread);
    memory.release(thread_ids, static_cast<std::uint32_t>(observations.size()));

    const auto native = session->Process().FindLibraryExport("libroot.so", "JNI_OnLoad");
    REQUIRE(native);
    CHECK(session->Invoke({*native, {}, {}}).return_value == static_cast<std::uint32_t>(kJniVersion1_6));
}

// Root JNI class initialization must progress while the second thread enters
// the System loader with a recursively held VM lock.
TEST_CASE("System loadLibrary releases VM lock for concurrent native JNI class initialization") {
    using namespace ogplay;
    using namespace runtime;
    using namespace runtime::dexvm;
    auto libc = LibcElf();
    auto root = AppElf({"libroot.so", "libc.so", kJniVersion1_6});
    const std::array native_code{0xe92d4080U, 0xe3a070e0U, 0xef000000U, 0xe8bd8080U};
    for (std::size_t i = 0; i < native_code.size(); ++i)
        Put32(root, 0x1080U + i * 4U, native_code[i]);
    const std::array inputs{
        loader::Elf32ModuleInput{"libroot.so", root, memory::GuestAddress{0x20000000U}},
        loader::Elf32ModuleInput{"libc.so", libc, memory::GuestAddress{0x10000000U}},
    };
    VirtualFileSystem filesystem;
    std::promise<void> native_entered, worker_entered, finished;
    auto native_ready = native_entered.get_future();
    auto worker_ready = worker_entered.get_future();
    auto done = finished.get_future();
    std::atomic<bool> armed{false};
    bool initialized = false;
    DexVmGuestBridge* active_bridge{};
    AndroidGuestCallSession* active_session{};
    JniObjectIdentity owner_identity{};
    AndroidGuestCallSessionRequest request{19, "libroot.so", inputs, {}, 64, 36, UINT64_C(200000), 1, &filesystem, {}};
    request.guest_call_slice_observer_thread = std::this_thread::get_id();
    request.guest_call_slice_observer = [&](std::uint64_t) {
        if (!armed.exchange(false)) return;
        native_entered.set_value();
        worker_ready.wait();
        initialized = active_session->Fields().EnsureClassInitialized(owner_identity, 1U);
        CHECK(active_session->Classes().GetFieldId(owner_identity, "exitCode", "I", true));
        CHECK_FALSE(active_bridge->Vm().ExecutionLock().HeldByCurrentThread());
    };
    auto session = AndroidGuestCallSession::Start(request);
    active_session = session.get();
    loader::ApkNativeLibraryInventory inventory{{
        Library("libb.so", AppElf({"libb.so", "", kJniVersion1_6})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    NativeLibraryLoader libraries(session->Process(), selected);
    auto context = std::make_shared<DexVmAndroidContext>();
    test::BindBootDexArchive(*context);
    context->session = session.get();
    context->native_libraries = &libraries;
    base::CapabilityLedger ledger;
    auto bridge = std::make_unique<DexVmGuestBridge>(
        *session, ReadDexFixture("aps5.dex"), AndroidIntrinsicCatalog(context), context, ledger, nullptr,
        DexVmBridgeConfig{.configure_core_services = test::BindCoreBootFixtureFacts}, test::ReadBootDex());
    active_bridge = bridge.get();
    context->threads = &bridge->Threads();
    auto& vm = bridge->Vm();
    const auto owner = bridge->Linker().ResolveDescriptor("Lfixture/Aps5;");
    owner_identity = *bridge->RegisteredClassIdentity(owner);
    const auto fail = bridge->Linker().FindDirectMethod(owner, "fail", "()V");
    REQUIRE(fail);
    const auto module = session->Process().LoadApplicationModules("libroot.so", {});
    const auto target = session->Process().FindModuleExport(module.root_module_index, "JNI_OnLoad").Add(0x80U);
    const std::array methods{JniNativeMethod{"fail", "()V", target}};
    session->Natives().RegisterNatives(owner_identity, methods);
    const auto system = session->Classes().FindClass("java/lang/System");
    REQUIRE(system);
    const auto load = session->Classes().GetMethodId(*system, "loadLibrary", "(Ljava/lang/String;)V", true);
    REQUIRE(load);
    session->PrepareDexVmThread(5U, 0U);
    const auto name = vm.NewStringUtf8("b");
    const auto name_ref = session->Environment().PublishLocalObject(5U, bridge->Model().ToIdentity(name));
    // A broken lock order must fail within a bound instead of hanging the suite.
    std::thread watchdog([&] {
        if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready) std::abort();
    });
    auto worker = std::async(std::launch::async, [&] {
        native_ready.wait();
        VmExecutionLockScope lock(vm.ExecutionLock());
        worker_entered.set_value();
        const std::array<JniValue, 1> arguments{name_ref};
        static_cast<void>(
            session->Invocations().InvokeStatic(5U, *system, *load, arguments, JniArgumentSource::value_array));
        CHECK(vm.ExecutionLock().HeldByCurrentThread());
        CHECK_FALSE(session->Environment().ExceptionCheck(5U));
    });
    armed = true;
    const auto outcome = vm.Call(*fail, {});
    worker.get();
    finished.set_value();
    watchdog.join();
    REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
    CHECK(initialized);
    REQUIRE(libraries.Records().size() == 1U);
    CHECK(libraries.Records()[0].jni_on_load_calls == 1U);
    session->ReleaseDexVmThread(5U);
}

TEST_CASE("native load failures restore recursive VM execution ownership") {
    using namespace ogplay::runtime;
    using namespace ogplay::runtime::dexvm;
    ApplicationProcess fixture;
    auto& vm = fixture.bridge->Vm();
    VmExecutionLockScope first(vm.ExecutionLock());
    VmExecutionLockScope second(vm.ExecutionLock());
    const auto loader = vm.ClassLoaders().ApplicationLoader();
    const auto path = vm.NewStringUtf8("/data/app-lib/libmissing.so");
    const std::array system_arguments{VmValue::Ref(path), VmValue::Ref(loader)};
    const std::array activity_arguments{VmValue::Ref(path), VmValue::Ref(vm.NewStringUtf8("ANativeActivity_onCreate"))};
    IntrinsicContext system_call{vm, VmObjectRef{}, system_arguments};
    IntrinsicContext activity_call{vm, VmObjectRef{}, activity_arguments};
    bool released = false;
    vm.ExecutionLock().SetBlockingObserver(&released, [](void* state, std::thread::id, bool blocked) noexcept {
        if (blocked) *static_cast<bool*>(state) = true;
    });

    struct ClearObserver final {
        VmExecutionLock& lock;

        ~ClearObserver() { lock.SetBlockingObserver(nullptr, nullptr); }
    } clear{vm.ExecutionLock()};

    CHECK_THROWS_AS(android_intrinsics::PlatformSystemLoadHandler(fixture.context)(system_call), VmJavaThrow);
    CHECK(released);
    CHECK(vm.ExecutionLock().HeldByCurrentThread());
    released = false;
    CHECK_THROWS_AS(fixture.context->native_activity->Call(activity_call, "loadNativeCode"), VmJavaThrow);
    CHECK(released);
    const auto depth = vm.ExecutionLock().ReleaseForBlocking();
    vm.ExecutionLock().ReacquireAfterBlocking(depth);
    CHECK(depth == 2U);
}

TEST_CASE("DexVM preserves failure from a resolved RegisterNatives target") {
    using namespace ogplay;
    auto libc = LibcElf();
    auto root = AppElf({"libroot.so", "libc.so", runtime::kJniVersion1_6});
    std::array module_inputs{
        loader::Elf32ModuleInput{"libroot.so", root, memory::GuestAddress{0x20000000U}},
        loader::Elf32ModuleInput{"libc.so", libc, memory::GuestAddress{0x10000000U}},
    };
    runtime::VirtualFileSystem filesystem;
    auto session = runtime::AndroidGuestCallSession::Start(
        {19, "libroot.so", module_inputs, {}, 64, 36, UINT64_C(200000), 1, &filesystem, {}});
    loader::ApkNativeLibraryInventory inventory{{
        Library("libroot.so", root),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(session->Process(), selected);
    auto context = std::make_shared<runtime::DexVmAndroidContext>();
    context->session = session.get();
    context->native_libraries = &libraries;
    base::CapabilityLedger ledger;
    auto catalog = runtime::AndroidIntrinsicCatalog(context);
    auto bridge = std::make_unique<runtime::DexVmGuestBridge>(
        *session, ReadDexFixture("aps5.dex"), catalog, context, ledger, nullptr,
        runtime::DexVmBridgeConfig{.configure_core_services = test::BindCoreBootFixtureFacts}, test::ReadBootDex());
    context->threads = &bridge->Threads();

    const auto owner = bridge->Linker().FindClass("Lfixture/Aps5;");
    REQUIRE(owner.has_value());
    const auto method = bridge->Linker().FindDirectMethod(*owner, "fail", "()V");
    REQUIRE(method.has_value());
    const auto identity = bridge->RegisteredClassIdentity(*owner);
    REQUIRE(identity.has_value());
    const std::array methods{runtime::JniNativeMethod{"fail", "()V", memory::GuestAddress{0xdeadbee0U}}};
    session->Natives().RegisterNatives(*identity, methods);
    REQUIRE(session->Natives().Resolve(*identity, "fail", "()V").has_value());

    try {
        static_cast<void>(bridge->Vm().Call(*method, {}));
        FAIL("faulting registered native unexpectedly returned");
    } catch (const runtime::AndroidGuestProcessError& error) {
        const std::string message = error.what();
        CHECK(message.find("registered JNI native invocation failed") != std::string::npos);
        CHECK(message.find("class=fixture/Aps5") != std::string::npos);
        CHECK(message.find("method=fail") != std::string::npos);
        CHECK(message.find("descriptor=()V") != std::string::npos);
        CHECK(message.find("guest_thread=1") != std::string::npos);
        CHECK(message.find("pc=0xdeadbee0") != std::string::npos);
        CHECK(message.find("reason=memory_fault(4)") != std::string::npos);
        CHECK(message.find("native method has no registered mapping or export") == std::string::npos);
    }

    bridge.reset();
    session->Stop();
}

TEST_CASE("native library explicit virtual SO loads share canonical identity and loader ownership") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{std::vector<loader::ApkNativeLibrary>{}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    CHECK(libraries.FindLibraryPath("OpenSLES") == "/system/lib/libOpenSLES.so");
    runtime::NativeLibraryLoadResult first;
    SUBCASE("explicit path is first") {
        first = libraries.LoadPath("/system/lib/libopensles.so", 7U);
    }
    SUBCASE("logical name is first") {
        first = libraries.LoadLibrary("OpenSLES", 7U);
    }
    CHECK(first.canonical_path == "/system/lib/libOpenSLES.so");
    CHECK_FALSE(first.jni_version);
    CHECK(first.initialized_modules.empty());
    CHECK(fixture.process->HasLoadedModule("libOpenSLES.so"));
    CHECK(fixture.process->ApplicationModuleCount() == 0U);
    for (const auto path : {"/system/lib/libOpenSLES.so", "/SYSTEM/LIB/LIBOPENSLES.SO"}) {
        const auto repeated = libraries.LoadPath(path, 7U);
        CHECK(repeated.already_loaded);
        CHECK(repeated.handle == first.handle);
        CHECK(repeated.module_index == first.module_index);
        CHECK(repeated.canonical_path == first.canonical_path);
    }
    CHECK(libraries.LoadLibrary("OpenSLES", 7U).handle == first.handle);
    const auto records = libraries.Records();
    REQUIRE(records.size() == 1U);
    CHECK(records[0].canonical_path == first.canonical_path);
    CHECK(records[0].soname == "libOpenSLES.so");
    CHECK(records[0].jni_on_load_calls == 0U);
    CHECK(records[0].state == runtime::NativeLibraryLoadState::loaded);
    try {
        static_cast<void>(libraries.LoadPath("/SYSTEM/LIB/LIBOPENSLES.SO", 8U));
        FAIL("another ClassLoader must be rejected");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::cross_loader_conflict);
    }
    try {
        static_cast<void>(libraries.LoadPath("/system/lib/libAbsent.so", 7U));
        FAIL("absent library must be rejected");
    } catch (const runtime::NativeLibraryLoadError& error) {
        CHECK(error.Reason() == runtime::NativeLibraryLoadErrorReason::library_not_found);
        CHECK(std::string(error.what()).find("libAbsent.so") != std::string::npos);
    }
}

TEST_CASE("native library virtual roots and ELF dependencies reuse the same namespace module") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{
        {Library("libuse.so", AppElf({"libuse.so", "libOpenSLES.so", std::nullopt}))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    runtime::NativeLibraryLoadResult virtual_load;
    SUBCASE("Java virtual root before DT_NEEDED") {
        virtual_load = libraries.LoadLibrary("OpenSLES", 7U);
        CHECK(libraries.LoadLibrary("use", 7U).initialized_modules == std::vector<std::string>{"libuse.so"});
    }
    SUBCASE("DT_NEEDED before Java virtual root") {
        CHECK(libraries.LoadLibrary("use", 7U).initialized_modules == std::vector<std::string>{"libuse.so"});
        virtual_load = libraries.LoadLibrary("OpenSLES", 7U);
        CHECK(virtual_load.initialized_modules.empty());
    }
    CHECK(fixture.process->LoadApplicationModules("libOpenSLES.so", {}).root_module_index == virtual_load.module_index);
    CHECK(fixture.process->ApplicationModuleCount() == 1U);
    const auto symbols = runtime::detail::BuildAndroidBoundarySymbols();
    const runtime::BionicHleSymbolProvider provider(symbols);
    CHECK(fixture.process->FindModuleExport(virtual_load.module_index, "slCreateEngine") ==
          *provider.Lookup("libOpenSLES.so", "slCreateEngine"));
}

TEST_CASE("native library APK ELF cannot replace a virtual SO") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{
        {Library("libOpenSLES.so", AppElf({"libOpenSLES.so", "", std::nullopt}))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    SUBCASE("virtual SO is already present") {
        static_cast<void>(libraries.LoadPath("/system/lib/libOpenSLES.so", 7U));
    }
    SUBCASE("virtual SO is absent") {}
    CHECK_THROWS_WITH_AS(static_cast<void>(libraries.LoadLibrary("OpenSLES", 7U)),
                         "HLE boundary library must not be supplied as a guest ELF: libOpenSLES.so",
                         runtime::NativeLibraryLoadError);
    CHECK(fixture.process->ApplicationModuleCount() == 0U);
}

TEST_CASE("native library GLESv3 file alias shields dependencies from APK stubs and supports system loads") {
    using namespace ogplay;
    FixtureProcess fixture;
    bool apk_stub{};
    SUBCASE("system alias without an APK copy") {}
    SUBCASE("APK copy remains rejected for explicit Java loads") {
        apk_stub = true;
    }
    std::vector inventory_libraries{Library("libuse.so", AppElf({"libuse.so", "libGLESv3.so", std::nullopt}))};
    if (apk_stub) inventory_libraries.push_back(Library("libGLESv3.so", AppElf({"libGLESv3.so", "", std::nullopt})));
    loader::ApkNativeLibraryInventory inventory{std::move(inventory_libraries)};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    const auto loaded = libraries.LoadLibrary("use", 7U);
    CHECK(loaded.initialized_modules == std::vector<std::string>{"libuse.so"});
    CHECK(fixture.process->ApplicationModuleCount() == 1U);
    const auto alias = libraries.LoadPath("/system/lib/libGLESv3.so", 7U);
    CHECK(alias.canonical_path == "/system/lib/libGLESv3.so");
    CHECK(alias.initialized_modules.empty());
    CHECK_FALSE(fixture.process->LoadApplicationModules("libGLESv3.so", {}).mapped_range);
    if (apk_stub) {
        CHECK_THROWS_WITH_AS(static_cast<void>(libraries.LoadLibrary("GLESv3", 7U)),
                             "HLE boundary library must not be supplied as a guest ELF: libGLESv3.so",
                             runtime::NativeLibraryLoadError);
        CHECK_THROWS_AS(static_cast<void>(libraries.LoadPath("/data/app-lib/libGLESv3.so", 7U)),
                        runtime::NativeLibraryLoadError);
    } else {
        CHECK(libraries.LoadLibrary("GLESv3", 7U).handle == alias.handle);
    }
    const auto target = libraries.LoadLibrary("GLESv2", 7U);
    CHECK(alias.module_index != target.module_index);
    CHECK(fixture.process->FindModuleExport(alias.module_index, "glGetString") ==
          fixture.process->FindModuleExport(target.module_index, "glGetString"));
    CHECK(fixture.process->ApplicationModuleCount() == 1U);
}

TEST_CASE("native library API19 ignores an APK SONAME that names a virtual SO") {
    using namespace ogplay;
    FixtureProcess fixture;
    std::string soname = "libGLESv2.so";
    SUBCASE("canonical virtual library") {}
    SUBCASE("system file alias") {
        soname = "libGLESv3.so";
    }
    loader::ApkNativeLibraryInventory inventory{{Library("libwrapper.so", AppElf({soname, soname, std::nullopt}))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), {});

    const auto wrapper = libraries.LoadLibrary("wrapper", 7U);
    CHECK(wrapper.initialized_modules == std::vector<std::string>{"libwrapper.so"});
    const auto gles = libraries.LoadLibrary(soname == "libGLESv2.so" ? "GLESv2" : "GLESv3", 7U);
    CHECK(gles.initialized_modules.empty());
    CHECK(gles.module_index != wrapper.module_index);
    CHECK(fixture.process->ApplicationModuleCount() == 1U);
    const auto symbols = runtime::detail::BuildAndroidBoundarySymbols();
    const runtime::BionicHleSymbolProvider provider(symbols);
    CHECK(fixture.process->FindModuleExport(gles.module_index, "glClear") ==
          *provider.Lookup("libGLESv2.so", "glClear"));
}

TEST_CASE("native library VFS filenames without SONAME preserve spelling for DT_NEEDED") {
    using namespace ogplay;
    FixtureProcess fixture;
    auto image = AppElf({"libMiXeD.so", "", std::nullopt});
    Put32(image, 0x110U, 30U);  // Replace DT_SONAME with DT_FLAGS=0.
    Put32(image, 0x114U, 0U);
    REQUIRE_FALSE(loader::ReadElf32DynamicInfo(image, loader::ParseElf32Arm(image)).soname);
    fixture.filesystem.PutFile("/data/Files/libMiXeD.so", image, false);
    fixture.filesystem.AddPathAlias("/alias", "/data/Files");
    loader::ApkNativeLibraryInventory inventory{
        {Library("libuse.so", AppElf({"libuse.so", "libMiXeD.so", std::nullopt}))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected);
    const auto first = libraries.LoadPath("/ALIAS/LIBMIXED.SO", 7U);
    CHECK(first.canonical_path == "/data/Files/libMiXeD.so");
    CHECK(first.initialized_modules == std::vector<std::string>{"libMiXeD.so"});
    CHECK(libraries.LoadPath("/data/files/libmixed.so", 7U).handle == first.handle);
    REQUIRE(libraries.Records().size() == 1U);
    CHECK(libraries.Records()[0].soname == "libMiXeD.so");
    CHECK(libraries.LoadLibrary("use", 7U).initialized_modules == std::vector<std::string>{"libuse.so"});
    CHECK(fixture.process->ApplicationModuleCount() == 2U);
}

TEST_CASE("native library system lookup precedes VFS and keeps the system filename spelling") {
    using namespace ogplay;
    FixtureProcess fixture;
    const auto image = AppElf({"libBuNdLeD.so", "", std::nullopt});
    const runtime::BionicModuleSource system[]{{"libBuNdLeD.so", image}};
    fixture.filesystem.PutFile("/system/lib/libbundled.so", std::vector<std::byte>(4U), false);
    fixture.filesystem.PutFile("/system/lib/libOpenSLES.so", std::vector<std::byte>(4U), false);
    loader::ApkNativeLibraryInventory inventory{std::vector<loader::ApkNativeLibrary>{}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), system);
    const auto loaded = libraries.LoadPath("/SYSTEM/LIB/LIBBUNDLED.SO", 7U);
    CHECK(loaded.canonical_path == "/system/lib/libBuNdLeD.so");
    CHECK(libraries.LoadLibrary("bundled", 7U).handle == loaded.handle);
    CHECK(libraries.LoadPath("/system/lib/libopensles.so", 7U).canonical_path == "/system/lib/libOpenSLES.so");
    const auto alias = libraries.LoadLibrary("GLESv3", 7U);
    CHECK(alias.canonical_path == "/system/lib/libGLESv3.so");
    CHECK(libraries.LoadPath("/SYSTEM/LIB/LIBGLESV3.SO", 7U).handle == alias.handle);
    CHECK(alias.initialized_modules.empty());
    CHECK(fixture.process->ApplicationModuleCount() == 1U);
}

TEST_CASE("ROM application ClassLoader finds published system libraries through the production environment") {
    using namespace ogplay;
    using namespace runtime::dexvm;
    using runtime::android_intrinsics::CallAndroidMethod;
    bool apk_m = false;
    SUBCASE("system library search") {}
    SUBCASE("APK native directory has priority") {
        apk_m = true;
    }

    runtime::VirtualFileSystem filesystem;
    MountTestSystemPayload(filesystem);
    base::CapabilityLedger ledger;
    base::Logger logger;
    std::vector<std::vector<std::byte>> images;
    std::vector<runtime::BionicModuleSource> system;
    for (const auto name : runtime::SelectBionicProfile(19).guest_libraries) {
        images.push_back(ReadPayloadBytes("lib/" + std::string(name)));
        system.push_back({std::string(name), images.back()});
    }
    session::AndroidAppProcessRequest request;
    request.manifest = AppManifest("fixture.LauncherActivity");
    request.dex_bytes = ReadDexFixture("application.dex");
    request.boot_dex_files = test::ReadBootDex();
    request.system_libraries = system;
    if (apk_m) {
        const auto z = std::ranges::find(system, "libm.so", &runtime::BionicModuleSource::name);
        REQUIRE(z != system.end());
        request.native_libraries.push_back(Library("libm.so", {z->image.begin(), z->image.end()}));
    }
    request.context = std::make_shared<runtime::DexVmAndroidContext>();
    test::BindBootDexArchive(*request.context);
    const std::array entries{std::pair{std::string("fixture"), std::vector<std::byte>{}}};
    request.context->apk_bytes = ogplay::test::OwnedMapping(test::resources::Zip(entries));
    request.filesystem = &filesystem;
    request.ledger = &ledger;
    request.logger = &logger;
    request.surface_width = 64U;
    request.surface_height = 36U;
    // Keep configure_core_services empty: getenv must read guest Bionic's
    // GuestProcessEnvironment::Api19, not CoreBootFixtureServices' fallback.
    MainThreadActions main_thread;
    main_thread.Install(request);
    auto app = session::AndroidAppProcess::Create(std::move(request));
    app->StartApplication();
    main_thread.Run(*app, [&] {
        auto& vm = app->DexVm().Vm();
        auto& linker = vm.Linker();
        auto& libraries = *app->NativeLibraries();
        auto& process = app->NativeProcess();
        const auto system_class = linker.ResolveDescriptor("Ljava/lang/System;");
        const auto property =
            linker.FindDirectMethod(system_class, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;");
        REQUIRE(property);
        const auto path = vm.Call(*property, std::array{VmValue::Ref(vm.NewStringUtf8("java.library.path"))});
        REQUIRE_MESSAGE(!path.exception.IsValid(), path.exception_message);
        CHECK(vm.StringUtf8(path.value.ref) == "/vendor/lib:/system/lib");
        const auto loader = vm.ClassLoaders().ApplicationLoader();
        REQUIRE(vm.ClassLoaders().IsRomApplicationLoader(loader));
        const auto find_slot = linker.FindVtableIndex(vm.Model().ObjectClass(loader), "findLibrary",
                                                      "(Ljava/lang/String;)Ljava/lang/String;");
        REQUIRE(find_slot);
        CHECK(linker.Method(linker.Class(vm.Model().ObjectClass(loader)).vtable[*find_slot]).kind ==
              MethodKind::interpreted);
        const auto find = [&](const char* name) {
            return CallAndroidMethod(vm, loader, "findLibrary", "(Ljava/lang/String;)Ljava/lang/String;",
                                     {VmValue::Ref(vm.NewStringUtf8(name))})
                .ref;
        };
        CHECK(vm.StringUtf8(find("OpenSLES")) == "/system/lib/libOpenSLES.so");
        CHECK(vm.StringUtf8(find("GLESv3")) == "/system/lib/libGLESv3.so");
        CHECK(vm.StringUtf8(find("m")) == (apk_m ? "/data/app-lib/libm.so" : "/system/lib/libm.so"));
        CHECK_FALSE(find("Absent").IsValid());
        CHECK_FALSE(find("media").IsValid());
        try {
            static_cast<void>(filesystem.Stat("/vendor/lib"));
            FAIL("publishing system libraries must not create vendor/lib");
        } catch (const runtime::VfsError& error) {
            CHECK(error.ErrorNumber() == 2);
        }
        const auto call_system = [&](const char* method, const char* argument) {
            const auto target = linker.FindDirectMethod(system_class, method, "(Ljava/lang/String;)V");
            REQUIRE(target);
            CHECK(linker.Method(*target).kind == MethodKind::interpreted);
            const auto outcome = vm.Call(*target, std::array{VmValue::Ref(vm.NewStringUtf8(argument))});
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        };
        const auto native = [&](auto&& action) {
            const auto depth = vm.ExecutionLock().ReleaseForBlocking();
            try {
                auto result = action();
                vm.ExecutionLock().ReacquireAfterBlocking(depth);
                return result;
            } catch (...) {
                vm.ExecutionLock().ReacquireAfterBlocking(depth);
                throw;
            }
        };
        const auto count = process.ApplicationModuleCount();
        call_system("loadLibrary", "OpenSLES");
        call_system("load", "/system/lib/libOpenSLES.so");
        call_system("loadLibrary", "OpenSLES");
        const auto records = libraries.Records();
        CHECK(std::ranges::count(records, "libOpenSLES.so", &runtime::NativeLibraryRecord::soname) == 1);
        const auto found = std::ranges::find(records, "libOpenSLES.so", &runtime::NativeLibraryRecord::soname);
        REQUIRE(found != records.end());
        CHECK(found->state == runtime::NativeLibraryLoadState::loaded);
        CHECK(found->class_loader == app->Context()->application_class_loader_token);
        CHECK(found->jni_on_load_calls == 0U);
        CHECK(found->canonical_path == "/system/lib/libOpenSLES.so");
        const auto repeated = native([&] { return libraries.LoadPath(found->canonical_path, found->class_loader); });
        CHECK(repeated.already_loaded);
        CHECK(repeated.handle == found->handle);
        CHECK_FALSE(native([&] { return process.LoadApplicationModules("libOpenSLES.so", {}); }).mapped_range);
        CHECK(process.ApplicationModuleCount() == count);
        if (!apk_m) {
            const auto preloaded = native([&] {
                return libraries.LoadPath("/system/lib/libm.so", found->class_loader,
                                          runtime::NativeLibraryEntry::native_activity);
            });
            const auto modules = process.ApplicationModuleCount();
            call_system("loadLibrary", "m");
            const auto z = native([&] { return libraries.LoadLibrary("m", found->class_loader); });
            CHECK(z.already_loaded);
            CHECK(z.module_index == preloaded.module_index);
            CHECK(z.initialized_modules.empty());
            CHECK(process.ApplicationModuleCount() == modules);
        }
    });
    static_cast<void>(app->Stop());
}

TEST_CASE("native library publication exposes read-only ELF identities without mapping virtual SO files") {
    using namespace ogplay;
    FixtureProcess fixture;
    const auto system_image = AppElf({"libSys.so", "", std::nullopt});
    const runtime::BionicModuleSource system[]{{"libSys.so", system_image}};
    loader::ApkNativeLibraryInventory inventory{std::vector<loader::ApkNativeLibrary>{}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    const auto read = [&](const std::string& path) {
        const auto info = fixture.filesystem.Stat(path);
        std::vector<std::byte> bytes(static_cast<std::size_t>(info.size));
        const auto fd = fixture.filesystem.Open(path, {.read = true});
        CHECK(fixture.filesystem.Read(fd, bytes) == bytes.size());
        fixture.filesystem.Close(fd);
        return bytes;
    };
    std::vector<std::byte> open_sles;
    {
        runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), system);
        libraries.PublishSystemLibraries();
        CHECK(read("/system/lib/libSys.so") == system_image);
        const auto& catalog = runtime::AndroidBoundaryCatalog(runtime::AndroidApi::api19);
        std::vector<std::string> filenames;
        for (const auto& module : catalog.Modules())
            filenames.push_back(module.soname);
        for (const auto& alias : catalog.Aliases())
            filenames.push_back(alias.alias);
        for (const auto& filename : filenames) {
            const auto path = "/system/lib/" + filename;
            const auto info = fixture.filesystem.Stat(path);
            CHECK_FALSE(info.writable);
            CHECK(fixture.filesystem.FileSpelling(path) == path);
            const auto bytes = read(path);
            const auto elf = loader::ParseElf32Arm(bytes);
            CHECK(elf.type == loader::Elf32ImageType::shared_object);
            CHECK(loader::ReadElf32DynamicInfo(bytes, elf).soname == filename);
            const auto symbols = loader::ReadElf32SymbolTable(bytes, elf);
            REQUIRE(symbols.symbols.size() == 1U);
            CHECK_FALSE(symbols.symbols[0].IsExported());
            CHECK(symbols.symbols[0].name.empty());
            CHECK(symbols.symbols[0].value.IsNull());
            try {
                static_cast<void>(fixture.filesystem.Open(path, {.write = true}));
                FAIL("system library files must reject writes");
            } catch (const runtime::VfsError& error) {
                CHECK(error.ErrorNumber() == 30);
            }
        }
        open_sles = read("/system/lib/libOpenSLES.so");
        fixture.filesystem.AddPathAlias("/system-libraries", "/system/lib");
        const auto count = fixture.process->ApplicationModuleCount();
        const auto loaded = libraries.LoadPath("/SYSTEM-LIBRARIES/./LIBOPENSLES.SO", 7U);
        CHECK(loaded.canonical_path == "/system/lib/libOpenSLES.so");
        CHECK(fixture.process->ApplicationModuleCount() == count);
        CHECK_FALSE(fixture.process->LoadApplicationModules("libOpenSLES.so", {}).mapped_range);
        CHECK(loaded.jni_version == std::nullopt);
    }
    // The VFS node still owns the bytes after both the Java registry and its
    // process-owned native callback have been destroyed.
    fixture.process.reset();
    CHECK(read("/system/lib/libSys.so") == system_image);
    CHECK(read("/system/lib/libOpenSLES.so") == open_sles);
    CHECK(fixture.filesystem.IoStatistics().full_materialized_bytes == 0U);
    FixtureProcess other;
    runtime::NativeLibraryLoader libraries(*other.process, selected, runtime::SelectBionicProfile(19), {});
    libraries.PublishSystemLibraries();
    const auto fd = other.filesystem.Open("/system/lib/libOpenSLES.so", {.read = true});
    std::vector<std::byte> repeated(open_sles.size());
    CHECK(other.filesystem.Read(fd, repeated) == repeated.size());
    other.filesystem.Close(fd);
    CHECK(repeated == open_sles);
}

TEST_CASE("native library publication rejects existing VFS files without replacing them") {
    using namespace ogplay;
    FixtureProcess fixture;
    const std::array sentinel{std::byte{0x42}};
    fixture.filesystem.PutFile("/system/lib/LIBOPENSLES.SO", sentinel, false);
    loader::ApkNativeLibraryInventory inventory{std::vector<loader::ApkNativeLibrary>{}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    CHECK_THROWS_AS(libraries.PublishSystemLibraries(), runtime::NativeLibraryLoadError);
    const auto fd = fixture.filesystem.Open("/system/lib/libOpenSLES.so", {.read = true});
    std::array<std::byte, 1> bytes{};
    CHECK(fixture.filesystem.Read(fd, bytes) == sentinel.size());
    CHECK(bytes == sentinel);
    fixture.filesystem.Close(fd);
    CHECK_THROWS_AS(static_cast<void>(fixture.filesystem.Stat("/system/lib/libandroid.so")), runtime::VfsError);
}
