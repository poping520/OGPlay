#include "android_value_fixture.h"
#include "ogplay/runtime/jni/host_copy_payload_provider.h"
#include "boot_dex.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
// java.* P1 intrinsic conformance (DVM-13). Pure-library expectations
// follow the class-library documentation; System.arraycopy checks follow
// AOSP vm/native/java_lang_System.cpp at the pinned baseline.

#include <doctest/doctest.h>

#include <array>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ogplay/core/capability_ledger.h"
#include "ogplay/core/logger.h"
#include "ogplay/loader/apk.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/access_flags.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/integration/dexvm_io_vfs.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "interpreter_backends.h"

namespace {

using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

std::vector<std::uint8_t> ReadFixture(const std::string& name) {
    const std::string path = std::string(OGPLAY_DEXVM_FIXTURE_DIR) + "/" + name;
    std::ifstream stream(path, std::ios::binary);
    REQUIRE_MESSAGE(stream.good(), "missing fixture: ", path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

struct Vm final {
    ogplay::runtime::HostCopyJavaPayloadProvider arrays_payload;
    JniPrimitiveArrayStore arrays{arrays_payload};
    JavaObjectModel model;
    DexClassLinker linker;
    ogplay::core::CapabilityLedger ledger;
    ogplay::core::Logger logger;
    Interpreter interpreter;
    VmThreadRuntime threads;

    explicit Vm(const InterpreterConfig config = {}, const bool load_boot_dex = true,
                const CoreIntrinsicServices& services = {}, const bool full_platform = false)
        : model(arrays), linker(),
          interpreter(
              [this, load_boot_dex, &services, full_platform]() -> DexClassLinker& {
                  linker.RegisterIntrinsics(CoreIntrinsicCatalog(ogplay::test::CoreBootFixtureServices(services)));
                  if (full_platform)
                      linker.RegisterIntrinsics(AndroidIntrinsicCatalog(std::make_shared<DexVmAndroidContext>()));
                  if (load_boot_dex) {
                      ogplay::test::BindBootDexPlatformNatives(linker);
                      ogplay::test::RegisterBootDex(linker);
                  }
                  linker.RegisterDex(ReadFixture("p1.dex"));
                  linker.Link();
                  return linker;
              }(),
              model, nullptr, ledger, config),
          threads(interpreter) {
        interpreter.SetLogger(&logger);
    }

    [[nodiscard]] VmCallOutcome CallStatic(const std::string& name, const std::string& descriptor,
                                           std::vector<VmValue> arguments = {}, const std::string& owner = "LP1;") {
        const auto java_class = linker.FindClass(owner);
        REQUIRE(java_class.has_value());
        const auto method = linker.FindDirectMethod(*java_class, name, descriptor);
        const std::string qualified = owner + "." + name;
        REQUIRE_MESSAGE(method.has_value(), qualified);
        return interpreter.Call(*method, arguments);
    }

    [[nodiscard]] std::string AsString(const VmCallOutcome& outcome) {
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        REQUIRE(outcome.value.kind == VmValue::Kind::ref);
        return interpreter.StringUtf8(outcome.value.ref);
    }
};

void ExpectInt(const VmCallOutcome& outcome, const std::int32_t expected) {
    REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
    REQUIRE(outcome.value.kind == VmValue::Kind::cat1);
    CHECK(outcome.value.AsInt() == expected);
}

void ExpectThrow(const Vm& vm, const VmCallOutcome& outcome, const std::string& descriptor,
                 const std::string& message) {
    const std::string context = "expected " + descriptor + " but it returned";
    REQUIRE_MESSAGE(outcome.exception.IsValid(), context);
    CHECK(vm.linker.Class(outcome.exception_class).descriptor == descriptor);
    CHECK(outcome.exception_message == message);
}

}  // namespace

TEST_CASE("dexvm P1 StringBuilder chain renders like the class library") {
    Vm vm;
    CHECK(vm.AsString(vm.CallStatic("buildString", "(I)Ljava/lang/String;", {VmValue::Int(42)})) == "value:42true");
}

TEST_CASE("BND-42 Java Runtime and Posix share the configured CPU count") {
    for (const auto cores : {1U, 4U}) {
        CoreIntrinsicServices services;
        services.cpu_cores = cores;
        Vm vm({}, true, services, true);
        const auto invoke = [&](const VmObjectRef receiver, const std::string& name, const std::string& descriptor,
                                std::vector<VmValue> args = {}) {
            const auto type = vm.model.ObjectClass(receiver);
            const auto slot = vm.linker.FindVtableIndex(type, name, descriptor);
            REQUIRE(slot.has_value());
            args.insert(args.begin(), VmValue::Ref(receiver));
            return vm.interpreter.Call(vm.linker.Class(type).vtable[*slot], args);
        };
        const auto runtime = vm.CallStatic("getRuntime", "()Ljava/lang/Runtime;", {}, "Ljava/lang/Runtime;");
        REQUIRE_FALSE(runtime.exception.IsValid());
        ExpectInt(invoke(runtime.value.ref, "availableProcessors", "()I"), static_cast<std::int32_t>(cores));
        const auto posix = vm.interpreter.NewIntrinsicInstance("Llibcore/io/Posix;");
        for (const auto selector : {96, 97}) {
            const auto result = invoke(posix, "sysconf", "(I)J", {VmValue::Int(selector)});
            REQUIRE_FALSE(result.exception.IsValid());
            CHECK(result.value.AsLong() == cores);
        }
        const auto unsupported = invoke(posix, "sysconf", "(I)J", {VmValue::Int(39)});
        REQUIRE(unsupported.exception.IsValid());
        CHECK(vm.linker.Class(unsupported.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
        const auto hits = vm.ledger.Unimplemented();
        CHECK(std::ranges::any_of(hits, [](const auto& hit) { return hit.id == "dexvm.posix.sysconf.39"; }));
    }
}

TEST_CASE("dexvm ROM Runtime.exec throws a catchable IOException and parks its reaper") {
    using namespace std::chrono_literals;
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        INFO("backend=", backend == InterpreterBackend::threaded ? "threaded" : "switch");
        Vm vm({.backend = backend});
        const auto expect_exec_failure = [&] {
            const auto caught = vm.CallStatic("catchRuntimeExecFailure", "()Ljava/io/IOException;");
            REQUIRE_MESSAGE(!caught.exception.IsValid(), caught.exception_message);
            REQUIRE(caught.value.ref.IsValid());
            const auto caught_root = vm.interpreter.ProtectReferences(std::array{caught.value.ref});
            const auto io_exception = vm.linker.ResolveDescriptor("Ljava/io/IOException;");
            const auto invoke = [&](VmValue receiver, const char* name, const char* descriptor) {
                const auto& type = vm.linker.Class(vm.model.ObjectClass(receiver.ref));
                const auto slot = vm.linker.FindVtableIndex(type.id, name, descriptor);
                REQUIRE(slot.has_value());
                return vm.interpreter.Call(type.vtable[*slot], std::array{receiver});
            };
            CHECK(vm.model.ObjectClass(caught.value.ref) == io_exception);
            const auto message = vm.AsString(invoke(caught.value, "getMessage", "()Ljava/lang/String;"));
            CHECK(message.starts_with("Error running exec(). Command: [getprop, ro.product.cpu.abi]"));

            const auto cause = invoke(caught.value, "getCause", "()Ljava/lang/Throwable;");
            REQUIRE_FALSE(cause.exception.IsValid());
            REQUIRE(cause.value.ref.IsValid());
            CHECK(vm.model.ObjectClass(cause.value.ref) == io_exception);
            CHECK(vm.AsString(invoke(cause.value, "getMessage", "()Ljava/lang/String;")) ==
                  "No such file or directory");
        };
        expect_exec_failure();
        CHECK(std::ranges::any_of(vm.ledger.Unimplemented(),
                                  [](const auto& hit) { return hit.id == "dexvm.process.exec"; }));
        const auto warnings = vm.logger.Snapshot(ogplay::core::LogLevel::warn, "dexvm.process.exec");
        REQUIRE(warnings.size() == 1);
        REQUIRE(warnings.front().fields.size() == 1);
        CHECK(warnings.front().fields.front().key == "command");
        CHECK(std::get<std::string>(warnings.front().fields.front().value) == "getprop");

        const auto reaper_waiting = [&] {
            const auto stacks = vm.interpreter.TryStackSnapshot();
            return stacks && std::ranges::any_of(*stacks, [](const auto& thread) {
                       return thread.thread_name == "java.lang.ProcessManager" &&
                              std::ranges::any_of(thread.frames, [](const auto& frame) {
                                  return frame.class_descriptor == "Ljava/lang/ProcessManager;" &&
                                         frame.method_name == "waitForMoreChildren";
                              });
                   });
        };
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!reaper_waiting() && std::chrono::steady_clock::now() < deadline) {
            const auto failure = vm.threads.TakeFailure();
            REQUIRE_MESSAGE(!failure, failure.value_or(""));
            static_cast<void>(vm.threads.WaitForHostProgress(10ms));
        }
        REQUIRE(reaper_waiting());
        expect_exec_failure();
        CHECK_FALSE(vm.threads.TakeFailure().has_value());
    }
}

TEST_CASE("dexvm ROM Runtime.exec runs a virtual process and reads its output through a pipe") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        INFO("backend=", backend == InterpreterBackend::threaded ? "threaded" : "switch");
        ogplay::runtime::VirtualFileSystem vfs;
        ogplay::runtime::DexVmIoVfsAdapter adapter(vfs);
        ogplay::runtime::VirtualProcessKernel kernel({.vfs = &vfs, .application_name = "com.example.game"});
        ogplay::runtime::RegisterBuiltinCommands(kernel);
        CoreIntrinsicServices services;
        services.spawn_process = [&](const std::vector<std::string>& command,
                                     const std::optional<std::vector<std::string>>&, const std::optional<std::string>&,
                                     bool, CoreIntrinsicServices::SpawnedProcess& spawned) -> std::int32_t {
            const auto path = kernel.ResolveExecutable(command.front(), ogplay::runtime::kVirtualDefaultPath);
            if (!path) return -2;
            const auto output = vfs.CreatePipe();
            const auto input = vfs.CreatePipe();
            const auto errors = vfs.CreatePipe();
            const auto pid = kernel.Spawn(
                kernel.ApplicationPid(), ogplay::runtime::kVfsApplicationDescriptorTable, *path, command, {}, "/", [&] {
                    vfs.DuplicateTo(input.read_descriptor, 0);
                    vfs.DuplicateTo(output.write_descriptor, 1);
                    vfs.DuplicateTo(errors.write_descriptor, 2);
                    for (const auto fd : {input.read_descriptor, input.write_descriptor, output.read_descriptor,
                                          output.write_descriptor, errors.read_descriptor, errors.write_descriptor})
                        vfs.Close(fd);
                });
            for (const auto fd : {input.read_descriptor, output.write_descriptor, errors.write_descriptor})
                vfs.Close(fd);
            spawned = {pid, output.read_descriptor, input.write_descriptor, errors.read_descriptor};
            return pid;
        };
        services.wait_process = [&](const std::int32_t pid, const bool no_hang, std::int32_t& status) {
            try {
                const auto result = kernel.Wait(kernel.ApplicationPid(), pid > 0 ? pid : -1, no_hang);
                status = result.status;
                return result.pid;
            } catch (const ogplay::runtime::VirtualProcessError& error) {
                return -error.ErrorNumber();
            }
        };
        Vm vm({.backend = backend}, true, services);
        vm.interpreter.IO().SetFileSystem(&adapter);
        const auto output = vm.AsString(vm.CallStatic("runtimeExecOutput", "()Ljava/lang/String;"));
        CHECK(output.starts_with("0:USER     PID   PPID  VSIZE  RSS     WCHAN    PC         NAME\n"));
        CHECK(output.find(" S com.example.game\n") != std::string::npos);
        CHECK(output.find(" R ps\n") != std::string::npos);
        vm.interpreter.IO().SetFileSystem(nullptr);
    }
}

TEST_CASE("dexvm P1 String surface: trim/lower/startsWith/indexOf") {
    Vm vm;
    ExpectInt(vm.CallStatic("stringOps", "()I"), 12);
    CHECK(vm.AsString(vm.CallStatic("substrings", "()Ljava/lang/String;")) == "Rocks");
    ExpectInt(vm.CallStatic("compareIgnore", "()I"), 0);
}

TEST_CASE("dexvm System.getenv reads the injected guest process environment") {
    CoreIntrinsicServices services;
    services.process_environment = [] { return std::vector<std::string>{"PATH=/system/bin", "ANDROID_ROOT=/system"}; };

    for (const auto backend : ogplay::test::InterpreterBackends()) {
        INFO("backend=", backend == InterpreterBackend::threaded ? "threaded" : "switch");
        Vm vm({.backend = backend}, true, services);
        const auto string = [&vm](const std::string& value) {
            return VmValue::Ref(vm.interpreter.NewStringUtf8(value));
        };
        const auto path =
            vm.CallStatic("getenv", "(Ljava/lang/String;)Ljava/lang/String;", {string("PATH")}, "Ljava/lang/System;");
        REQUIRE_FALSE(path.exception.IsValid());
        REQUIRE(path.value.ref.IsValid());
        CHECK(vm.interpreter.StringUtf8(path.value.ref) == "/system/bin");

        const auto missing =
            vm.CallStatic("getenv", "(Ljava/lang/String;)Ljava/lang/String;", {string("HOME")}, "Ljava/lang/System;");
        REQUIRE_FALSE(missing.exception.IsValid());
        CHECK_FALSE(missing.value.ref.IsValid());

        const auto null_name = vm.CallStatic("getenv", "(Ljava/lang/String;)Ljava/lang/String;",
                                             {VmValue::Ref(VmObjectRef{})}, "Ljava/lang/System;");
        ExpectThrow(vm, null_name, "Ljava/lang/NullPointerException;", "name == null");

        const auto all = vm.CallStatic("getenv", "()Ljava/util/Map;", {}, "Ljava/lang/System;");
        REQUIRE_FALSE(all.exception.IsValid());
        REQUIRE(all.value.ref.IsValid());
        const auto all_root = vm.interpreter.ProtectReferences(std::array{all.value.ref});
        static_cast<void>(vm.interpreter.CollectGarbage());
        CHECK(vm.linker.Class(vm.model.ObjectClass(all.value.ref)).descriptor ==
              "Ljava/lang/System$SystemEnvironment;");
        const auto type = vm.model.ObjectClass(all.value.ref);
        const auto get = vm.linker.FindVtableIndex(type, "get", "(Ljava/lang/Object;)Ljava/lang/Object;");
        REQUIRE(get.has_value());
        const std::vector<VmValue> get_arguments{VmValue::Ref(all.value.ref), string("ANDROID_ROOT")};
        const auto read = vm.interpreter.Call(vm.linker.Class(type).vtable[*get], get_arguments);
        REQUIRE_FALSE(read.exception.IsValid());
        REQUIRE(read.value.ref.IsValid());
        CHECK(vm.interpreter.StringUtf8(read.value.ref) == "/system");

        const auto integer_class = vm.linker.ResolveDescriptor("Ljava/lang/Integer;");
        const auto value_of = vm.linker.FindDirectMethod(integer_class, "valueOf", "(I)Ljava/lang/Integer;");
        REQUIRE(value_of.has_value());
        const std::vector<VmValue> value_of_arguments{VmValue::Int(7)};
        const auto integer = vm.interpreter.Call(*value_of, value_of_arguments);
        REQUIRE_FALSE(integer.exception.IsValid());
        const std::vector<VmValue> wrong_key_arguments{VmValue::Ref(all.value.ref), VmValue::Ref(integer.value.ref)};
        const auto wrong_key = vm.interpreter.Call(vm.linker.Class(type).vtable[*get], wrong_key_arguments);
        REQUIRE(wrong_key.exception.IsValid());
        CHECK(vm.linker.Class(wrong_key.exception_class).descriptor == "Ljava/lang/ClassCastException;");

        const auto put =
            vm.linker.FindVtableIndex(type, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
        REQUIRE(put.has_value());
        const std::vector<VmValue> put_arguments{VmValue::Ref(all.value.ref), string("PATH"), string("changed")};
        const auto mutation = vm.interpreter.Call(vm.linker.Class(type).vtable[*put], put_arguments);
        REQUIRE(mutation.exception.IsValid());
        CHECK(vm.linker.Class(mutation.exception_class).descriptor == "Ljava/lang/UnsupportedOperationException;");
    }
}

TEST_CASE("dexvm String.toLowerCase fast path preserves API19 value and identity") {
    Vm vm;
    const auto locale_class = vm.linker.ResolveDescriptor("Ljava/util/Locale;");
    const auto initialized = vm.interpreter.EnsureClassInitialized(locale_class);
    REQUIRE_MESSAGE(!initialized.exception.IsValid(), initialized.exception_message);
    const auto english_field = vm.linker.FindFieldRecursive(locale_class, "ENGLISH", "Ljava/util/Locale;");
    REQUIRE(english_field.has_value());
    const auto& linked_english = vm.linker.Field(*english_field);
    const auto english = VmObjectRef(vm.linker.Class(linked_english.owner).static_storage[linked_english.slot]);
    REQUIRE(english.IsValid());

    const auto call = [&](const VmObjectRef receiver, const VmObjectRef locale) {
        const auto string_class = vm.model.ObjectClass(receiver);
        const auto method =
            vm.linker.FindVtableIndex(string_class, "toLowerCase", "(Ljava/util/Locale;)Ljava/lang/String;");
        REQUIRE(method.has_value());
        const std::array arguments{VmValue::Ref(receiver), VmValue::Ref(locale)};
        return vm.interpreter.Call(vm.linker.Class(string_class).vtable[*method], arguments);
    };

    const auto mixed = vm.interpreter.NewStringUtf8("SeRvEr-CONFIG_19");
    const auto lowered = call(mixed, english);
    CHECK(vm.AsString(lowered) == "server-config_19");
    CHECK(lowered.value.ref != mixed);

    const auto stable = vm.interpreter.NewStringUtf8("already-lower_19");
    const auto unchanged = call(stable, english);
    REQUIRE_FALSE(unchanged.exception.IsValid());
    CHECK(unchanged.value.ref == stable);

    const auto null_locale = call(mixed, VmObjectRef{});
    REQUIRE(null_locale.exception.IsValid());
    CHECK(vm.linker.Class(null_locale.exception_class).descriptor == "Ljava/lang/NullPointerException;");
    // API19 CaseMapper.toLowerCase dereferences the locale via Locale.getLanguage().
    CHECK(null_locale.exception_message.find("Ljava/util/Locale;.getLanguage()") != std::string::npos);
    // Unicode conversion is exercised with the real guest ICU backend in DVM-342.
}

TEST_CASE("dexvm P1 boxed values") {
    Vm vm;
    ExpectInt(vm.CallStatic("boxing", "()I"), 58);
    const auto boxed = vm.CallStatic("longBox", "()J");
    REQUIRE(boxed.value.kind == VmValue::Kind::wide);
    CHECK(boxed.value.AsLong() == 0x1234567800000000LL);
    ExpectInt(vm.CallStatic("primitiveWrappers", "()I"), 107);
}

TEST_CASE("dexvm P1 collections use Java string equality for keys") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        INFO("backend=", backend == InterpreterBackend::threaded ? "threaded" : "switch");
        InterpreterConfig config;
        config.backend = backend;
        Vm vm(config);
        ExpectInt(vm.CallStatic("mapRoundTrip", "()I"), 99);
        ExpectInt(vm.CallStatic("vectorOps", "()I"), 4);
        ExpectInt(vm.CallStatic("stackOps", "()I"), 6);
        ExpectInt(vm.CallStatic("collectionListOps", "()I"), 5);
        ExpectInt(vm.CallStatic("collectionMapViews", "()I"), 10);
        ExpectInt(vm.CallStatic("collectionFailFast", "()I"), 1);
        ExpectInt(vm.CallStatic("collectionDequeOps", "()I"), 3);
        ExpectInt(vm.CallStatic("collectionExceptions", "()I"), 7);
        ExpectInt(vm.CallStatic("collectionAbstractSubclass", "()I"), 0);
    }
}

TEST_CASE("dexvm core java.io streams and missing filesystem use production class sources") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        InterpreterConfig config;
        config.backend = backend;
        CoreIntrinsicServices services;
        services.current_time_millis = [] { return INT64_C(1400000000000); };
        Vm vm(config, true, services);
        CHECK_THROWS_AS(static_cast<void>(vm.interpreter.IO().CreateFile("/direct.dat")), IoRuntimeError);
        ExpectInt(vm.CallStatic("coreIoReadInt", "()I"), 42);
        ExpectThrow(vm, vm.CallStatic("coreIoCreateWithoutFileSystem", "()Z"), "Ljava/io/IOException;",
                    "open failed: EIO (I/O error)");
    }
}

TEST_CASE("dexvm P1 System.arraycopy and Math") {
    Vm vm;
    ExpectInt(vm.CallStatic("copyArrays", "()I"), 40);
    ExpectInt(vm.CallStatic("mathMix", "()I"), 10);
}

TEST_CASE("dexvm reference arraycopy checks each element and retains the copied prefix") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Vm vm({.backend = backend});
        const auto object = vm.linker.ResolveDescriptor("Ljava/lang/Object;");
        const auto string = vm.linker.ResolveDescriptor("Ljava/lang/String;");
        const auto source = vm.model.NewObjectArray(vm.linker.ResolveDescriptor("[Ljava/lang/Object;"), object, 4);
        const auto target = vm.model.NewObjectArray(vm.linker.ResolveDescriptor("[Ljava/lang/String;"), string, 4);
        const auto text = vm.model.NewString(u"copied");
        const auto sentinel = vm.model.NewString(u"untouched");
        const auto bad = vm.interpreter.NewIntrinsicInstance("Ljava/lang/Object;");
        vm.model.SetObjectElement(source, 0, text);
        vm.model.SetObjectElement(source, 2, bad);
        vm.model.SetObjectElement(source, 3, text);
        for (int i = 0; i < 4; ++i)
            vm.model.SetObjectElement(target, i, sentinel);
        const auto copy = [&](VmObjectRef src, int from, VmObjectRef dst, int to, int length) {
            return vm.CallStatic(
                "arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V",
                {VmValue::Ref(src), VmValue::Int(from), VmValue::Ref(dst), VmValue::Int(to), VmValue::Int(length)},
                "Ljava/lang/System;");
        };
        const auto outcome = copy(source, 0, target, 0, 4);
        REQUIRE(outcome.exception.IsValid());
        CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/ArrayStoreException;");
        CHECK(vm.model.GetObjectElement(target, 0) == text);
        CHECK_FALSE(vm.model.GetObjectElement(target, 1).IsValid());
        CHECK(vm.model.GetObjectElement(target, 2) == sentinel);
        CHECK(vm.model.GetObjectElement(target, 3) == sentinel);
        CHECK_FALSE(copy(target, 0, target, 1, 3).exception.IsValid());
        CHECK(vm.model.GetObjectElement(target, 1) == text);
        CHECK_FALSE(vm.model.GetObjectElement(target, 2).IsValid());
        CHECK(vm.model.GetObjectElement(target, 3) == sentinel);
        const auto not_array = copy(bad, 0, target, 0, 0);
        REQUIRE(not_array.exception.IsValid());
        CHECK(vm.linker.Class(not_array.exception_class).descriptor == "Ljava/lang/ArrayStoreException;");
    }
}

TEST_CASE("dexvm String regionMatches overloads preserve libcore bounds and case rules") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Vm vm({.backend = backend});
        const auto receiver = vm.model.NewString(u"AbCd");
        const auto other = vm.model.NewString(u"abcd");
        const auto type = vm.linker.ResolveDescriptor("Ljava/lang/String;");
        const auto call = [&](bool overloaded, bool ignore, int start, VmObjectRef rhs, int offset, int length) {
            const auto slot = vm.linker.FindVtableIndex(
                type, "regionMatches", overloaded ? "(ZILjava/lang/String;II)Z" : "(ILjava/lang/String;II)Z");
            REQUIRE(slot.has_value());
            std::vector<VmValue> args{VmValue::Ref(receiver)};
            if (overloaded) args.push_back(VmValue::Int(ignore));
            args.insert(args.end(),
                        {VmValue::Int(start), VmValue::Ref(rhs), VmValue::Int(offset), VmValue::Int(length)});
            return vm.interpreter.Call(vm.linker.Class(type).vtable[*slot], args);
        };
        for (bool overloaded : {false, true}) {
            ExpectInt(call(overloaded, false, 0, other, 0, 4), 0);
            ExpectInt(call(overloaded, false, 1, other, 1, 1), 1);
            ExpectInt(call(overloaded, true, -1, other, 0, 0), 0);
            ExpectInt(call(overloaded, true, 4, other, 4, 0), 1);
            ExpectInt(call(overloaded, true, 5, other, 5, -1), 1);
            ExpectInt(call(overloaded, true, 0, other, 0, INT32_MAX), 0);
            const auto null = call(overloaded, true, -1, VmObjectRef{}, -1, -1);
            REQUIRE(null.exception.IsValid());
            CHECK(vm.linker.Class(null.exception_class).descriptor == "Ljava/lang/NullPointerException;");
        }
        ExpectInt(call(true, true, 0, other, 0, 4), 1);
    }
}

TEST_CASE("dexvm String valueOf Object invokes the enum object's toString") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Vm vm({.backend = backend});
        const auto enum_class = vm.linker.ResolveDescriptor("LP1Enum;");
        const auto constant =
            vm.CallStatic("valueOf", "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/Enum;",
                          {VmValue::Ref(vm.model.ClassObject(enum_class)), VmValue::Ref(vm.model.NewString(u"SMALL"))},
                          "Ljava/lang/Enum;");
        REQUIRE_FALSE(constant.exception.IsValid());
        CHECK(vm.AsString(vm.CallStatic("valueOf", "(Ljava/lang/Object;)Ljava/lang/String;", {constant.value},
                                        "Ljava/lang/String;")) == "SMALL");
        const auto tag = vm.linker.ResolveDescriptor("LP1EnumTagged;");
        REQUIRE_FALSE(vm.interpreter.EnsureClassInitialized(tag).exception.IsValid());
        const auto field = vm.linker.FindFieldRecursive(tag, "TAG", "LP1EnumTagged;");
        REQUIRE(field.has_value());
        const auto tagged = VmObjectRef(vm.linker.Class(tag).static_storage[vm.linker.Field(*field).slot]);
        CHECK(vm.AsString(vm.CallStatic("valueOf", "(Ljava/lang/Object;)Ljava/lang/String;", {VmValue::Ref(tagged)},
                                        "Ljava/lang/String;")) == "TAG!");
        CHECK(vm.AsString(vm.CallStatic("valueOf", "(Ljava/lang/Object;)Ljava/lang/String;",
                                        {VmValue::Ref(VmObjectRef{})}, "Ljava/lang/String;")) == "null");
    }
}

TEST_CASE("DVM-118 Math uses API19 Java rounding and libm native primitives") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        CoreIntrinsicServices services;
        services.current_time_millis = [] { return INT64_C(1400000000000); };
        Vm vm({.backend = backend}, true, services);
        const auto call = [&](const char* name, const char* signature, std::vector<VmValue> arguments) {
            const auto outcome = vm.CallStatic(name, signature, std::move(arguments), "Ljava/lang/Math;");
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
            return outcome.value;
        };
        const auto owner = vm.linker.ResolveDescriptor("Ljava/lang/Math;");
        REQUIRE(vm.linker.Class(owner).is_boot_dex);
        int natives{};
        for (const auto method : vm.linker.Class(owner).own_direct_methods) {
            const auto& linked = vm.linker.Method(method);
            if (linked.access_flags & kAccNative) {
                ++natives;
                CHECK(linked.kind == MethodKind::intrinsic);
                CHECK(static_cast<bool>(linked.implementation));
            } else
                CHECK(linked.kind == MethodKind::interpreted);
        }
        CHECK(natives == 24);
        const auto nan = std::numeric_limits<float>::quiet_NaN();
        const auto inf = std::numeric_limits<float>::infinity();
        for (const auto [value, expected] :
             std::array{std::pair{1.5F, 2}, std::pair{-1.5F, -1}, std::pair{-0.5F, 0}, std::pair{nan, 0},
                        std::pair{inf, INT32_MAX}, std::pair{-inf, INT32_MIN}})
            CHECK(call("round", "(F)I", {VmValue::Float(value)}).AsInt() == expected);
        CHECK(call("round", "(D)J", {VmValue::Double(-1.5)}).AsLong() == -1);
        CHECK(call("round", "(D)J", {VmValue::Double(inf)}).AsLong() == INT64_MAX);
        CHECK(call("round", "(D)J", {VmValue::Double(-inf)}).AsLong() == INT64_MIN);
        CHECK(call("round", "(D)J", {VmValue::Double(nan)}).AsLong() == 0);
        CHECK(call("abs", "(I)I", {VmValue::Int(INT32_MIN)}).AsInt() == INT32_MIN);
        CHECK(call("abs", "(J)J", {VmValue::Long(INT64_MIN)}).AsLong() == INT64_MIN);
        CHECK(std::isnan(call("max", "(FF)F", {VmValue::Float(nan), VmValue::Float(1)}).AsFloat()));
        CHECK(std::isnan(call("min", "(DD)D", {VmValue::Double(1), VmValue::Double(nan)}).AsDouble()));
        CHECK(std::signbit(call("min", "(DD)D", {VmValue::Double(0), VmValue::Double(-0.0)}).AsDouble()));
        CHECK_FALSE(std::signbit(call("max", "(FF)F", {VmValue::Float(-0.0F), VmValue::Float(0)}).AsFloat()));

        struct Unary {
            const char* name;
            double input;
            double expected;
        };

        for (const auto& test :
             std::array{Unary{"acos", 1, 0}, Unary{"asin", 0, 0}, Unary{"atan", 0, 0}, Unary{"cbrt", -8, -2},
                        Unary{"ceil", -0.2, 0}, Unary{"cos", 0, 1}, Unary{"cosh", 0, 1}, Unary{"exp", 0, 1},
                        Unary{"expm1", 0, 0}, Unary{"floor", -0.2, -1}, Unary{"log", 1, 0}, Unary{"log10", 100, 2},
                        Unary{"log1p", 0, 0}, Unary{"rint", 2.5, 2}, Unary{"sin", 0, 0}, Unary{"sinh", 0, 0},
                        Unary{"sqrt", 4, 2}, Unary{"tan", 0, 0}, Unary{"tanh", 0, 0}}) {
            CAPTURE(test.name);
            CHECK(call(test.name, "(D)D", {VmValue::Double(test.input)}).AsDouble() == doctest::Approx(test.expected));
        }
        CHECK(call("hypot", "(DD)D", {VmValue::Double(3), VmValue::Double(4)}).AsDouble() == 5);
        CHECK(call("pow", "(DD)D", {VmValue::Double(2), VmValue::Double(10)}).AsDouble() == 1024);
        CHECK(call("IEEEremainder", "(DD)D", {VmValue::Double(7), VmValue::Double(2)}).AsDouble() == -1);
        CHECK(call("atan2", "(DD)D", {VmValue::Double(-0.0), VmValue::Double(-1)}).AsDouble() ==
              doctest::Approx(-3.141592653589793));
        CHECK(std::signbit(call("sin", "(D)D", {VmValue::Double(-0.0)}).AsDouble()));
        CHECK(std::isnan(call("sqrt", "(D)D", {VmValue::Double(-1)}).AsDouble()));
        CHECK(call("ulp", "(D)D", {VmValue::Double(1)}).AsDouble() == std::numeric_limits<double>::epsilon());
        CHECK(call("nextUp", "(D)D", {VmValue::Double(1)}).AsDouble() ==
              std::bit_cast<double>(UINT64_C(0x3ff0000000000001)));
        for (int i = 0; i < 3; ++i) {
            const auto random = call("random", "()D", {}).AsDouble();
            CHECK(random >= 0.0);
            CHECK(random < 1.0);
        }
    }
}

TEST_CASE("DVM-118 StrictMath binds all API19 native primitives to host libm") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        Vm vm({.backend = backend});
        const auto call = [&](const char* name, const char* signature, std::vector<VmValue> arguments) {
            const auto outcome = vm.CallStatic(name, signature, std::move(arguments), "Ljava/lang/StrictMath;");
            REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
            REQUIRE(outcome.value.kind == VmValue::Kind::wide);
            return outcome.value.AsDouble();
        };
        const auto owner = vm.linker.ResolveDescriptor("Ljava/lang/StrictMath;");
        REQUIRE(vm.linker.Class(owner).is_boot_dex);
        int natives{};
        for (const auto method : vm.linker.Class(owner).own_direct_methods) {
            const auto& linked = vm.linker.Method(method);
            if (linked.access_flags & kAccNative) {
                ++natives;
                CHECK(linked.kind == MethodKind::intrinsic);
                CHECK(static_cast<bool>(linked.implementation));
                const auto access = linked.name == "nextafter" ? kAccPrivate : kAccPublic;
                CHECK(linked.access_flags == (access | kAccStatic | kAccNative));
            } else
                CHECK(linked.kind == MethodKind::interpreted);
        }
        CHECK(natives == 24);

        struct Unary {
            const char* name;
            double input;
            double expected;
        };

        for (const auto& test :
             std::array{Unary{"acos", 1, 0}, Unary{"asin", 0, 0}, Unary{"atan", 0, 0}, Unary{"cbrt", -8, -2},
                        Unary{"ceil", -0.2, 0}, Unary{"cos", 0, 1}, Unary{"cosh", 0, 1}, Unary{"exp", 0, 1},
                        Unary{"expm1", 0, 0}, Unary{"floor", -0.2, -1}, Unary{"log", 1, 0}, Unary{"log10", 100, 2},
                        Unary{"log1p", 0, 0}, Unary{"rint", 2.5, 2}, Unary{"sin", 0, 0}, Unary{"sinh", 0, 0},
                        Unary{"sqrt", 4, 2}, Unary{"tan", 0, 0}, Unary{"tanh", 0, 0}}) {
            CAPTURE(test.name);
            CHECK(call(test.name, "(D)D", {VmValue::Double(test.input)}) == doctest::Approx(test.expected));
        }
        CHECK(call("pow", "(DD)D", {VmValue::Double(2), VmValue::Double(10)}) == 1024);
        CHECK(call("atan2", "(DD)D", {VmValue::Double(0), VmValue::Double(-1)}) == doctest::Approx(3.141592653589793));
        CHECK(call("hypot", "(DD)D", {VmValue::Double(3), VmValue::Double(4)}) == 5);
        CHECK(call("IEEEremainder", "(DD)D", {VmValue::Double(7), VmValue::Double(2)}) == -1);
        CHECK(call("nextafter", "(DD)D", {VmValue::Double(1), VmValue::Double(2)}) == std::nextafter(1.0, 2.0));
        CHECK(call("floor", "(D)D", {VmValue::Double(1.2)}) == 1);
        CHECK(call("ceil", "(D)D", {VmValue::Double(1.2)}) == 2);
        CHECK(call("rint", "(D)D", {VmValue::Double(3.5)}) == 4);
        CHECK(call("rint", "(D)D", {VmValue::Double(-2.5)}) == -2);
        const auto nan = std::numeric_limits<double>::quiet_NaN();
        const auto inf = std::numeric_limits<double>::infinity();
        CHECK(std::isnan(call("sqrt", "(D)D", {VmValue::Double(nan)})));
        CHECK(std::isnan(call("pow", "(DD)D", {VmValue::Double(nan), VmValue::Double(2)})));
        CHECK(call("sqrt", "(D)D", {VmValue::Double(inf)}) == inf);
        CHECK(call("pow", "(DD)D", {VmValue::Double(inf), VmValue::Double(2)}) == inf);
        CHECK(call("floor", "(D)D", {VmValue::Double(-inf)}) == -inf);
    }
}

TEST_CASE("dexvm P1 System.out println reaches the structured logger") {
    Vm vm;
    const auto outcome = vm.CallStatic("printHello", "()V");
    REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
    const auto records = vm.logger.Snapshot(std::nullopt, "guest.stdout");
    REQUIRE(!records.empty());
    std::string output;
    for (const auto& record : records)
        output += record.message;
    CHECK(output == "hello from dexvm\n");
}

TEST_CASE("dexvm Object notify validates monitor ownership") {
    Vm vm;
    const auto owned = vm.CallStatic("notifyOwnedMonitor", "()V");
    CHECK_FALSE(owned.exception.IsValid());

    const auto unowned = vm.CallStatic("notifyUnownedMonitor", "()V");
    REQUIRE(unowned.exception.IsValid());
    CHECK(vm.linker.Class(unowned.exception_class).descriptor == "Ljava/lang/IllegalMonitorStateException;");
}

TEST_CASE("dexvm P1 Enum constants answer name/ordinal/hash/identity") {
    Vm vm;
    CHECK(vm.AsString(vm.CallStatic("nameOf", "()Ljava/lang/String;", {}, "LP1Enum;")) == "SMALL");
    ExpectInt(vm.CallStatic("ordinals", "()I", {}, "LP1Enum;"), 1);
    CHECK(vm.AsString(vm.CallStatic("stringOf", "()Ljava/lang/String;", {}, "LP1Enum;")) == "SMALL");
    ExpectInt(vm.CallStatic("equalsSelf", "()I", {}, "LP1Enum;"), 1);
    ExpectInt(vm.CallStatic("equalsOther", "()I", {}, "LP1Enum;"), 0);

    // AOSP Enum.hashCode: ordinal + name.hashCode (Java formula, UTF-16 units).
    std::int32_t name_hash = 0;
    for (const auto unit : std::u16string{u"SMALL"}) {
        name_hash = 31 * name_hash + static_cast<std::int32_t>(unit);
    }
    ExpectInt(vm.CallStatic("hashOfSmall", "()I", {}, "LP1Enum;"), 0 + name_hash);

    // toString is not final: the subclass override wins virtual dispatch.
    CHECK(vm.AsString(vm.CallStatic("tagged", "()Ljava/lang/String;", {}, "LP1EnumTagged;")) == "TAG!");
}

TEST_CASE("dexvm P1 Enum compareTo follows ordinals") {
    Vm vm;
    ExpectInt(vm.CallStatic("compare", "()I", {}, "LP1Enum;"), -1);
    ExpectInt(vm.CallStatic("compareBridge", "()I", {}, "LP1Enum;"), -1);
    ExpectThrow(vm, vm.CallStatic("compareBridgeMismatch", "()I", {}, "LP1Enum;"), "Ljava/lang/ClassCastException;",
                "java.lang.String cannot be cast to java.lang.Enum");
    ExpectThrow(vm, vm.CallStatic("compareNull", "()I", {}, "LP1Enum;"), "Ljava/lang/NullPointerException;",
                "field access on null: ordinal");
}

TEST_CASE("dexvm P1 Enum getDeclaringClass and valueOf") {
    Vm vm;
    ExpectInt(vm.CallStatic("declaringIsOwn", "()I", {}, "LP1Enum;"), 1);

    // valueOf answers the live singleton, not a copy.
    const auto resolved = vm.CallStatic("valueOfSmall", "()Ljava/lang/Enum;", {}, "LP1Enum;");
    REQUIRE_MESSAGE(!resolved.exception.IsValid(), resolved.exception_message);
    const auto constant = vm.CallStatic("smallConstant", "()Ljava/lang/Enum;", {}, "LP1Enum;");
    REQUIRE_MESSAGE(!constant.exception.IsValid(), constant.exception_message);
    CHECK(resolved.value.ref == constant.value.ref);

    ExpectThrow(vm, vm.CallStatic("valueOfMissing", "()Ljava/lang/Enum;", {}, "LP1Enum;"),
                "Ljava/lang/IllegalArgumentException;", "NOPE is not a constant in P1Enum");
    ExpectThrow(vm, vm.CallStatic("valueOfNullName", "()Ljava/lang/Enum;", {}, "LP1Enum;"),
                "Ljava/lang/NullPointerException;", "name == null");
    ExpectThrow(vm, vm.CallStatic("valueOfNotEnum", "()Ljava/lang/Enum;", {}, "LP1Enum;"),
                "Ljava/lang/IllegalArgumentException;", "class java.lang.String is not an enum type");
}

TEST_CASE("dexvm P1 Enum clone is rejected like the platform") {
    Vm vm;
    ExpectThrow(vm, vm.CallStatic("cloneOfSmall", "()Ljava/lang/Object;", {}, "LP1Enum;"),
                "Ljava/lang/CloneNotSupportedException;", "Enums may not be cloned");
}

TEST_CASE("dexvm P1 enum values array clone is a shallow copy") {
    Vm vm;
    ExpectInt(vm.CallStatic("cloneValues", "()I", {}, "LP1Enum;"), 1);
}

TEST_CASE("API 19 boot dex loads every class and executes EnumSet") {
    const std::array boot_classes{
        "Ljava/lang/RuntimePermission;",
        "Ljava/lang/SecurityManager;",
        "Ljava/security/BasicPermission;",
        "Ljava/security/Guard;",
        "Ljava/security/Permission;",
        "Ljava/util/AbstractCollection;",
        "Ljava/util/AbstractSet;",
        "Ljava/util/EnumSet$1;",
        "Ljava/util/EnumSet$SerializationProxy;",
        "Ljava/util/EnumSet;",
        "Ljava/util/HugeEnumSet$1;",
        "Ljava/util/HugeEnumSet$HugeEnumSetIterator;",
        "Ljava/util/HugeEnumSet;",
        "Ljava/util/MiniEnumSet$1;",
        "Ljava/util/MiniEnumSet$MiniEnumSetIterator;",
        "Ljava/util/MiniEnumSet;",
        "Ljava/util/concurrent/AbstractExecutorService;",
        "Ljava/util/concurrent/BlockingQueue;",
        "Ljava/util/concurrent/ExecutorService;",
        "Ljava/util/concurrent/Executors$DefaultThreadFactory;",
        "Ljava/util/concurrent/Executors;",
        "Ljava/util/concurrent/LinkedBlockingQueue$Node;",
        "Ljava/util/concurrent/LinkedBlockingQueue;",
        "Ljava/util/concurrent/RejectedExecutionHandler;",
        "Ljava/util/concurrent/ThreadFactory;",
        "Ljava/util/concurrent/ThreadPoolExecutor$AbortPolicy;",
        "Ljava/util/concurrent/ThreadPoolExecutor$Worker;",
        "Ljava/util/concurrent/ThreadPoolExecutor;",
        "Ljava/util/concurrent/TimeUnit$1;",
        "Ljava/util/concurrent/TimeUnit$2;",
        "Ljava/util/concurrent/TimeUnit$3;",
        "Ljava/util/concurrent/TimeUnit$4;",
        "Ljava/util/concurrent/TimeUnit$5;",
        "Ljava/util/concurrent/TimeUnit$6;",
        "Ljava/util/concurrent/TimeUnit$7;",
        "Ljava/util/concurrent/TimeUnit;",
        "Ljava/util/concurrent/atomic/AtomicInteger;",
        "Ljava/util/concurrent/locks/AbstractOwnableSynchronizer;",
        "Ljava/util/concurrent/locks/AbstractQueuedSynchronizer$ConditionObject;",
        "Ljava/util/concurrent/locks/AbstractQueuedSynchronizer$Node;",
        "Ljava/util/concurrent/locks/AbstractQueuedSynchronizer;",
        "Ljava/util/concurrent/locks/Condition;",
        "Ljava/util/concurrent/locks/Lock;",
        "Ljava/util/concurrent/locks/LockSupport;",
        "Ljava/util/concurrent/locks/ReentrantLock$NonfairSync;",
        "Ljava/util/concurrent/locks/ReentrantLock$Sync;",
        "Ljava/util/concurrent/locks/ReentrantLock;",
    };
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        INFO("backend=", backend == InterpreterBackend::threaded ? "threaded" : "switch");
        InterpreterConfig config;
        config.backend = backend;
        Vm vm(config, true);
        for (const auto* descriptor : boot_classes) {
            const auto java_class = vm.linker.FindClass(descriptor);
            REQUIRE_MESSAGE(java_class.has_value(), descriptor);
            CHECK(vm.linker.Class(*java_class).is_boot_dex);
        }
        const auto abstract_collection = vm.linker.FindClass("Ljava/util/AbstractCollection;");
        REQUIRE(abstract_collection.has_value());
        CHECK_FALSE(vm.linker.Class(*abstract_collection).is_intrinsic);
        const auto collection_constructor = vm.linker.FindDirectMethod(*abstract_collection, "<init>", "()V");
        REQUIRE(collection_constructor.has_value());
        CHECK(vm.linker.Method(*collection_constructor).kind == MethodKind::interpreted);
        CHECK(vm.linker.Method(*collection_constructor).dex_unit.has_value());

        const auto security_manager = vm.linker.ResolveDescriptor("Ljava/lang/SecurityManager;");
        CHECK(vm.linker.Class(security_manager).is_boot_dex);
        const auto get_security_manager = vm.linker.FindDirectMethod(
            vm.linker.ResolveDescriptor("Ljava/lang/System;"), "getSecurityManager", "()Ljava/lang/SecurityManager;");
        REQUIRE(get_security_manager.has_value());
        const auto security_manager_result = vm.interpreter.Call(*get_security_manager, {});
        REQUIRE_MESSAGE(!security_manager_result.exception.IsValid(), security_manager_result.exception_message);
        CHECK_FALSE(security_manager_result.value.ref.IsValid());

        const auto enum_class = vm.linker.ResolveDescriptor("LP1Enum;");
        const auto shared = vm.interpreter.SharedEnumConstants(enum_class);
        REQUIRE(shared.IsValid());
        CHECK(vm.model.ArrayLength(shared) == 2);
        CHECK(vm.interpreter.SharedEnumConstants(enum_class) == shared);

        const auto enum_set = vm.linker.ResolveDescriptor("Ljava/util/EnumSet;");
        const auto all_of = vm.linker.FindDirectMethod(enum_set, "allOf", "(Ljava/lang/Class;)Ljava/util/EnumSet;");
        REQUIRE(all_of.has_value());
        CHECK(vm.linker.Method(*all_of).kind == MethodKind::interpreted);
        CHECK(vm.linker.Method(*all_of).dex_unit.has_value());
        const std::array arguments{VmValue::Ref(vm.model.ClassObject(enum_class))};
        const auto set = vm.interpreter.Call(*all_of, arguments);
        REQUIRE_MESSAGE(!set.exception.IsValid(), set.exception_message);
        REQUIRE(set.value.kind == VmValue::Kind::ref);
        CHECK(vm.linker.Class(vm.model.ObjectClass(set.value.ref)).descriptor == "Ljava/util/MiniEnumSet;");
        const auto size_slot = vm.linker.FindVtableIndex(vm.model.ObjectClass(set.value.ref), "size", "()I");
        REQUIRE(size_slot.has_value());
        const std::array receiver{VmValue::Ref(set.value.ref)};
        ExpectInt(
            vm.interpreter.Call(vm.linker.Class(vm.model.ObjectClass(set.value.ref)).vtable[*size_slot], receiver), 2);
    }
}

TEST_CASE("DVM-265 DEX InputSource getters and setters") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        ogplay::test::android_value::AndroidValueVm f(backend, {}, false, "rom_java_replacement.dex");
        const auto text = f.vm.NewStringUtf8("file:///rom.xml");
        const auto roots = f.vm.ProtectReferences(std::array{text});
        CHECK(f.Static("Ltest/RomJavaReplacement;", "input", "(Ljava/lang/String;)Ljava/lang/String;",
                       {VmValue::Ref(text)})
                  .ref == text);
        CHECK(f.linker.Class(f.linker.ResolveDescriptor("Lorg/xml/sax/InputSource;")).is_boot_dex);
    }
}
