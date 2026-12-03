#include "ogplay/core/json.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "ogplay/runtime/dexvm/big_int_runtime.h"
#include <set>
#include "ogplay/runtime/integration/native_activity_runtime.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "runtime/integration/dexvm_android/shared.h"
#include "../fixtures/bitmap_decode_data.h"
#include <chrono>
#include <atomic>
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "../dexvm/boot_dex.h"
#include "../dexvm/container_traversal_fixture.h"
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
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include "ogplay/runtime/dexvm/reflection.h"

#include "ogplay/core/capability_ledger.h"
#include "ogplay/core/encoding.h"
#include "ogplay/core/logger.h"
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
#include "interpreter_backends.h"

using namespace ogplay::test::native_library;

TEST_CASE("DVM-219 pinned tzdata serves real Bionic UTC and Shanghai queries") {
    using namespace ogplay;
    runtime::VirtualFileSystem filesystem;
    core::CapabilityLedger ledger;
    core::Logger logger;
    std::vector<std::vector<std::byte>> contents;
    std::vector<runtime::BionicModuleSource> libraries;
    for (const auto name : runtime::SelectBionicProfile(19).guest_libraries) {
        contents.push_back(ReadPayloadBytes(std::string("lib/") + std::string(name)));
        libraries.push_back({std::string(name), contents.back()});
    }
    session::AndroidAppProcessRequest request;
    request.manifest = AppManifest("fixture.DelayedContentActivity");
    request.system_libraries = libraries;
    request.dex_bytes = ReadDexFixture("application.dex");
    request.boot_dex_files = test::ReadBootDex();
    request.context = std::make_shared<runtime::DexVmAndroidContext>();
    request.filesystem = &filesystem;
    request.ledger = &ledger;
    request.logger = &logger;
    request.platform.android_id = "0123456789abcdef";
    MountTestSystemPayload(filesystem);
    auto app = session::AndroidAppProcess::Create(std::move(request));
    auto& process = app->NativeProcess();
    CHECK(process.ProcessEnvironmentValue("TZ") == std::optional<std::string>{"UTC"});
    const auto file = filesystem.Open("/system/usr/share/zoneinfo/tzdata", {.read = true});
    filesystem.Close(file);
    CHECK_THROWS_AS(static_cast<void>(filesystem.Open("/system/usr/share/zoneinfo/tzdata", {.write = true})),
                    runtime::VfsError);
    const auto memory = process.GuestMemoryAccess();
    const auto storage = memory.allocate(96);
    std::array<std::byte, 96> bytes{};
    const std::string name = "TZ";
    const std::string zone = "Asia/Shanghai";
    std::memcpy(bytes.data() + 48, name.c_str(), name.size() + 1);
    std::memcpy(bytes.data() + 52, zone.c_str(), zone.size() + 1);
    memory.write(storage, bytes);
    const auto invoke = [&](const char* name, std::array<std::uint32_t, 4> arguments) {
        const auto target = process.FindModuleExport(0, name);
        REQUIRE(target.Value() != 0U);
        return process.Invoke({target, arguments, {}}).return_value;
    };
    const auto word = [&](std::size_t offset) {
        std::array<std::byte, 4> value{};
        memory.read(storage.Add(offset), value);
        std::uint32_t result{};
        for (std::size_t i = 0; i < value.size(); ++i)
            result |= std::to_integer<std::uint32_t>(value[i]) << (8U * i);
        return result;
    };
    CHECK(invoke("localtime_r", {storage.Value(), storage.Add(4).Value(), 0, 0}) == storage.Add(4).Value());
    CHECK(word(12) == 0U);   // tm_hour
    CHECK(word(16) == 1U);   // tm_mday
    CHECK(word(24) == 70U);  // tm_year
    CHECK(invoke("setenv", {storage.Add(48).Value(), storage.Add(52).Value(), 1, 0}) == 0U);
    static_cast<void>(invoke("tzset", {}));
    CHECK(invoke("localtime_r", {storage.Value(), storage.Add(4).Value(), 0, 0}) == storage.Add(4).Value());
    CHECK(word(12) == 8U);
    CHECK(word(40) == 28800U);  // tm_gmtoff
    CHECK(logger.Snapshot(core::LogLevel::error, "guest.stderr").empty());
    memory.release(storage, 96);
    static_cast<void>(app->Stop());
}

TEST_CASE("DVM-126 String.format delegates Locale formatting to API19 Formatter") {
    using namespace ogplay;
    using namespace runtime::dexvm;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CAPTURE(backend == InterpreterBackend::threaded ? "threaded" : "switch");
        runtime::VirtualFileSystem filesystem;
        core::CapabilityLedger ledger;
        core::Logger logger;
        auto context = std::make_shared<runtime::DexVmAndroidContext>();
        test::BindBootDexArchive(*context);
        context->surface_width = 64;
        context->surface_height = 36;
        test::container_traversal::AndroidTestRuntime guest(
            context, ledger, logger, runtime::AndroidIntrinsicCatalog(context), ReadDexFixture("cipher.dex"),
            InterpreterConfig{.backend = backend}, &filesystem);
        auto& vm = guest.bridge->Vm();
        auto& linker = vm.Linker();
        const auto direct = [&](const char* owner, const char* name, const char* descriptor,
                                std::vector<VmValue> arguments) {
            const auto type = linker.ResolveDescriptor(owner);
            const auto method = linker.FindDirectMethod(type, name, descriptor);
            REQUIRE_MESSAGE(method.has_value(), name);
            return vm.Call(*method, arguments);
        };
        const auto require_string = [&](const VmCallOutcome& outcome) {
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
            return vm.StringUtf8(outcome.value.ref);
        };
        const auto expect_exception = [&](const VmCallOutcome& outcome, const char* descriptor) {
            INFO(outcome.exception_message);
            REQUIRE(outcome.exception.IsValid());
            CHECK(linker.Class(outcome.exception_class).descriptor == descriptor);
        };

        const auto formatter = linker.ResolveDescriptor("Ljava/util/Formatter;");
        CHECK(linker.Class(formatter).is_boot_dex);
        const auto formatter_format =
            linker.FindVtableIndex(formatter, "format", "(Ljava/lang/String;[Ljava/lang/Object;)Ljava/util/Formatter;");
        REQUIRE(formatter_format.has_value());
        CHECK(linker.Method(linker.Class(formatter).vtable[*formatter_format]).kind == MethodKind::interpreted);
        const auto string_class = linker.ResolveDescriptor("Ljava/lang/String;");
        const auto locale_overload = linker.FindDirectMethod(
            string_class, "format", "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;");
        REQUIRE(locale_overload.has_value());
        CHECK(linker.Method(*locale_overload).kind == MethodKind::interpreted);

        const auto locale_class = linker.ResolveDescriptor("Ljava/util/Locale;");
        const auto initialized = vm.EnsureClassInitialized(locale_class);
        REQUIRE_MESSAGE(!initialized.exception.IsValid(), initialized.exception_message);
        const auto us_field = linker.FindFieldRecursive(locale_class, "US", "Ljava/util/Locale;");
        REQUIRE(us_field.has_value());
        const auto& linked_us = linker.Field(*us_field);
        const auto us = VmObjectRef(linker.Class(linked_us.owner).static_storage[linked_us.slot]);
        REQUIRE(us.IsValid());
        const auto calendar = direct("Ljava/util/Calendar;", "getInstance", "()Ljava/util/Calendar;", {}).value.ref;
        REQUIRE(calendar.IsValid());
        const auto object_class = linker.ResolveDescriptor("Ljava/lang/Object;");
        const auto object_array = linker.ResolveDescriptor("[Ljava/lang/Object;");
        const auto zone_arguments = vm.Model().NewObjectArray(object_array, object_class, 1);
        vm.Model().SetObjectElement(zone_arguments, 0, calendar);
        const auto zone_roots = vm.ProtectReferences(std::array{us, calendar, zone_arguments});
        const auto zone_result =
            direct("Ljava/lang/String;", "format",
                   "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                   {VmValue::Ref(us), VmValue::Ref(vm.NewStringUtf8("%tZ")), VmValue::Ref(zone_arguments)});
        CHECK(require_string(zone_result) == "GMT");
        const auto result_roots = vm.ProtectReferences(std::array{zone_result.value.ref});
        static_cast<void>(vm.CollectGarbage("formatter-result"));
        CHECK(vm.StringUtf8(zone_result.value.ref) == "GMT");

        const auto integer = vm.NewIntrinsicInstance("Ljava/lang/Integer;");
        vm.Model().InstanceSlots(integer)[0] = {7U, SlotTag::cat1};
        const auto basic_arguments = vm.Model().NewObjectArray(object_array, object_class, 2);
        vm.Model().SetObjectElement(basic_arguments, 0, integer);
        vm.Model().SetObjectElement(basic_arguments, 1, vm.NewStringUtf8("ok"));
        const auto basic_roots = vm.ProtectReferences(std::array{integer, basic_arguments});
        CHECK(require_string(direct("Ljava/lang/String;", "format",
                                    "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                                    {VmValue::Ref(VmObjectRef{}), VmValue::Ref(vm.NewStringUtf8("%02d-%s-%%")),
                                     VmValue::Ref(basic_arguments)})) == "07-ok-%");
        CHECK(require_string(direct("Ljava/lang/String;", "format",
                                    "(Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                                    {VmValue::Ref(vm.NewStringUtf8("%02d")), VmValue::Ref(basic_arguments)})) == "07");

        expect_exception(direct("Ljava/lang/String;", "format",
                                "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                                {VmValue::Ref(us), VmValue::Ref(VmObjectRef{}), VmValue::Ref(VmObjectRef{})}),
                         "Ljava/lang/NullPointerException;");
        expect_exception(direct("Ljava/lang/String;", "format",
                                "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                                {VmValue::Ref(us), VmValue::Ref(vm.NewStringUtf8("%q")), VmValue::Ref(VmObjectRef{})}),
                         "Ljava/util/UnknownFormatConversionException;");
        const auto empty_arguments = vm.Model().NewObjectArray(object_array, object_class, 0);
        expect_exception(
            direct("Ljava/lang/String;", "format",
                   "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                   {VmValue::Ref(us), VmValue::Ref(vm.NewStringUtf8("%d")), VmValue::Ref(empty_arguments)}),
            "Ljava/util/MissingFormatArgumentException;");
    }
}

namespace {
void CheckPlatformPropertySources(bool load_icu) {
    using namespace ogplay;
    using namespace runtime::dexvm;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        runtime::VirtualFileSystem filesystem;
        core::CapabilityLedger ledger;
        core::Logger logger;
        std::vector<std::vector<std::byte>> contents;
        std::vector<runtime::BionicModuleSource> libraries;
        const std::vector<const char*> names =
            load_icu ? std::vector<const char*>{"libc.so",       "libm.so",      "libdl.so",      "libstdc++.so",
                                                "libz.so",       "libcrypto.so", "libssl.so",     "libgabi++.so",
                                                "libicui18n.so", "libicuuc.so",  "libstlport.so", "libogplay_jni.so"}
                     : std::vector<const char*>{"libc.so", "libm.so", "libdl.so", "libstdc++.so"};
        for (const auto* name : names) {
            contents.push_back(ReadPayloadBytes(std::string("lib/") + std::string(name)));
            libraries.push_back({name, contents.back()});
        }
        session::AndroidAppProcessRequest request;
        request.manifest = AppManifest("fixture.MainActivity");
        request.system_libraries = libraries;
        request.dex_bytes = ReadDexFixture("platform_tables.dex");
        if (load_icu) MountTestSystemPayload(filesystem);
        request.boot_dex_files = test::ReadBootDex();
        request.context = std::make_shared<runtime::DexVmAndroidContext>();
        request.dexvm.interpreter.backend = backend;
        request.filesystem = &filesystem;
        request.ledger = &ledger;
        request.logger = &logger;
        if (!load_icu) {
            try {
                static_cast<void>(session::AndroidAppProcess::Create(std::move(request)));
                FAIL("System initialized without bundled ICU");
            } catch (const VmJavaThrow& error) {
                CHECK(error.descriptor == "Ljava/lang/ExceptionInInitializerError;");
                CHECK(error.message.find("guest ICU version export is unavailable") != std::string::npos);
            }
            continue;
        }
        const auto context = request.context;
        request.configure_dex_vm = [context](Interpreter& vm) {
            const auto type = vm.Linker().ResolveDescriptor("Lfixture/PlatformTables;");
            const auto method =
                vm.Linker().FindDirectMethod(type, "property", "(Ljava/lang/String;)Ljava/lang/String;");
            REQUIRE(method.has_value());
            auto& process = context->session->Process();
            CHECK(process.FindLibraryExport("libicuuc.so", "u_getVersion_51").has_value());
            CHECK(process.FindLibraryExport("libicuuc.so", "u_getUnicodeVersion_51").has_value());
            CHECK(process.FindLibraryExport("libicui18n.so", "ulocdata_getCLDRVersion_51").has_value());
            const auto raw_manifest = ReadPayloadBytes("manifest.json");
            const std::string manifest(reinterpret_cast<const char*>(raw_manifest.data()), raw_manifest.size());
            core::JsonParseError error;
            const auto document = core::JsonDocument::ParseStrict(manifest, error);
            REQUIRE(document.has_value());
            const auto icu = document->Root().Member("icu");
            REQUIRE(icu.has_value());
            for (const auto& [key, expected] : std::array<std::pair<std::string_view, std::string_view>, 5>{
                     {{"user.name", "u0_a0"},
                      {"user.home", "/data"},
                      {"android.icu.library.version", *icu->Member("version")->String()},
                      {"android.icu.unicode.version", *icu->Member("unicode_version")->String()},
                      {"android.icu.cldr.version", *icu->Member("cldr_version")->String()}}}) {
                INFO(key);
                const auto outcome = vm.Call(*method, std::array{VmValue::Ref(vm.NewStringUtf8(std::string(key)))});
                REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
                REQUIRE(outcome.value.ref.IsValid());
                CHECK(vm.StringUtf8(outcome.value.ref) == expected);
            }
        };
        auto app = session::AndroidAppProcess::Create(std::move(request));
        // No Application or Activity is started by this process-shell test.
        CHECK_FALSE(app->Context()->application.IsValid());
    }
}

}  // namespace

TEST_CASE("DVM-264 native properties use Bionic passwd and loaded guest ICU") {
    CheckPlatformPropertySources(true);
}

TEST_CASE("DVM-264 native process without ICU rejects System property initialization") {
    CheckPlatformPropertySources(false);
}
