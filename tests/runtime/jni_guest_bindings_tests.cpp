#include "jni_string_fixture.h"
#include "ogplay/runtime/integration/java_payload_provider.h"
#include "ogplay/runtime/jni/host_copy_payload_provider.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "ogplay/cpu/interpreter.h"
#include "ogplay/cpu/dynarmic.h"
#include "ogplay/memory/address_space.h"
#include "ogplay/memory/bus.h"
#include "ogplay/runtime/jni_guest/jni_guest_abi.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/runtime/jni_guest/jni_guest_static_calls.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include "../dexvm/boot_dex.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/jni/jni_array.h"
#include "ogplay/runtime/jni/jni_class_registry.h"
#include "ogplay/runtime/jni/jni_environment.h"
#include "ogplay/runtime/jni/jni_field_store.h"
#include "ogplay/runtime/jni/jni_invocation.h"
#include "ogplay/runtime/jni/jni_java_vm.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "ogplay/runtime/jni/jni_object.h"
#include "native_library_fixture.h"

namespace {

struct GuestBindingsFixture final {
    explicit GuestBindingsFixture(const bool direct_buffers = false,
                                  const ogplay::runtime::JniGuestStringLimits limits = {},
                                  ogplay::runtime::JniGuestStringObserver observer = {},
                                  ogplay::runtime::JniGuestHeapHooks* guest_heap = nullptr)
        : bus(memory), cpu(bus), abi(memory), dispatcher(ledger), invocations(classes), fields(classes),
          objects(classes), java_vm(environment) {
        memory.Map({output, memory.PageSize()},
                   ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
        if (direct_buffers) {
            static_cast<void>(classes.RegisterClass({"java/nio/DirectByteBuffer", std::nullopt, {}, {}}));
            linker = std::make_unique<ogplay::runtime::dexvm::DexClassLinker>();
            linker->RegisterIntrinsics(ogplay::runtime::dexvm::CoreIntrinsicCatalog());
            ogplay::test::RegisterBootDex(*linker);
            linker->Link();
            model = std::make_unique<ogplay::runtime::dexvm::JavaObjectModel>(arrays);
            vm = std::make_unique<ogplay::runtime::dexvm::Interpreter>(*linker, *model, nullptr, ledger);
            vm->SetGuestMemoryAccess({{},
                                      {},
                                      {},
                                      [this](auto address, auto out) { memory.Read(address, out); },
                                      [this](auto address, auto in) { memory.Write(address, in); },
                                      [this](auto address, auto size, bool write) {
                                          return memory.ResolveNativeRange({address, size},
                                                                           write ? ogplay::memory::AccessType::write
                                                                                 : ogplay::memory::AccessType::read);
                                      }});
            direct_hooks = {
                [this](std::uint64_t thread, auto address, auto capacity) {
                    return environment.PublishLocalObject(
                        thread, model->ToIdentity(vm->Buffers().NewDirect(address, capacity)));
                },
                [this](std::uint64_t, auto identity) {
                    return vm->Buffers().DirectAddress(model->FromIdentity(identity));
                },
                [this](std::uint64_t, auto identity) { return vm->Buffers().Capacity(model->FromIdentity(identity)); }};
        }
        ogplay::runtime::JniGuestBindingContext context{environment,
                                                        classes,
                                                        invocations,
                                                        fields,
                                                        strings,
                                                        arrays,
                                                        java_vm,
                                                        objects,
                                                        memory,
                                                        &natives,
                                                        direct_buffers ? &direct_hooks : nullptr};
        context.guest_heap = guest_heap;
        context.string_limits = limits;
        context.string_observer = std::move(observer);
        ogplay::runtime::BindJniGuestSlots(dispatcher, context);
    }

    [[nodiscard]] std::uint32_t CallEnvironment(const std::string_view name, const std::uint64_t thread_id,
                                                const std::uint32_t r1 = 0U, const std::uint32_t r2 = 0U,
                                                const std::uint32_t r3 = 0U, const std::uint32_t stack_word = 0U) {
        return Call(false, ogplay::runtime::FindJniSlot(name)->Value(), thread_id, r1, r2, r3, stack_word);
    }

    [[nodiscard]] std::uint32_t CallJavaVm(const std::string_view name, const std::uint64_t thread_id,
                                           const std::uint32_t r1 = 0U, const std::uint32_t r2 = 0U,
                                           const std::uint32_t r3 = 0U) {
        return Call(true, ogplay::runtime::FindJniInvokeSlot(name)->Value(), thread_id, r1, r2, r3);
    }

    [[nodiscard]] std::uint32_t ReadOutput() { return bus.Read32(output); }

    [[nodiscard]] std::uint32_t ReturnHighWord() const {
        return cpu.GetState().Register(ogplay::cpu::CoreRegister::r1);
    }

    void WriteString(const std::uint32_t offset, const std::string_view value) {
        std::vector<std::byte> bytes;
        bytes.reserve(value.size() + 1);
        for (const auto character : value) {
            bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
        }
        bytes.push_back(std::byte{});
        memory.Write(output.Add(offset), bytes);
    }

    void Seal() { dispatcher.Seal(); }

    ogplay::memory::AddressSpace memory;
    ogplay::memory::CheckedMemoryBus bus;
    ogplay::cpu::InterpreterCpu cpu;
    ogplay::runtime::GuestJniAbi abi;
    ogplay::base::CapabilityLedger ledger;
    ogplay::runtime::JniGuestCallDispatcher dispatcher;
    ogplay::runtime::JniEnvironment environment;
    ogplay::runtime::JniClassRegistry classes;
    ogplay::runtime::JniInvocationEngine invocations;
    ogplay::runtime::JniFieldStore fields;
    ogplay::runtime::JniGuestObjectRegistry objects;
    ogplay::runtime::GuestJavaPayloadProvider strings_payload{memory, ledger};
    ogplay::runtime::TestJniStrings strings{strings_payload};
    ogplay::runtime::GuestJavaPayloadProvider arrays_payload{memory, ledger};
    ogplay::runtime::JniPrimitiveArrayStore arrays{arrays_payload};
    ogplay::runtime::JniNativeRegistry natives;
    std::unique_ptr<ogplay::runtime::dexvm::DexClassLinker> linker;
    std::unique_ptr<ogplay::runtime::dexvm::JavaObjectModel> model;
    std::unique_ptr<ogplay::runtime::dexvm::Interpreter> vm;
    ogplay::runtime::JniDirectBufferHooks direct_hooks;
    ogplay::runtime::JniJavaVm java_vm;
    const ogplay::memory::GuestAddress output{0x72000000U};

private:
    [[nodiscard]] std::uint32_t Call(const bool java_vm_call, const std::uint16_t slot, const std::uint64_t thread_id,
                                     const std::uint32_t r1, const std::uint32_t r2, const std::uint32_t r3,
                                     const std::uint32_t stack_word = 0U) {
        const auto table =
            java_vm_call ? ogplay::runtime::kJniGuestInvokeTable : ogplay::runtime::kJniGuestEnvironmentTable;
        const auto target = bus.Read32(table.Add(slot * sizeof(std::uint32_t)));
        ogplay::cpu::A32State state;
        state.SetState(ogplay::cpu::ExecutionState::thumb);
        state.SetThreadId(thread_id);
        state.SetRegister(ogplay::cpu::CoreRegister::pc, target & ~1U);
        state.SetRegister(ogplay::cpu::CoreRegister::r0,
                          java_vm_call ? abi.JavaVm().Value() : abi.Environment().Value());
        state.SetRegister(ogplay::cpu::CoreRegister::r1, r1);
        state.SetRegister(ogplay::cpu::CoreRegister::r2, r2);
        state.SetRegister(ogplay::cpu::CoreRegister::r3, r3);
        const auto stack_pointer = output.Add(0x800U);
        bus.Write32(stack_pointer, stack_word, thread_id);
        state.SetRegister(ogplay::cpu::CoreRegister::sp, stack_pointer.Value());
        state.SetRegister(ogplay::cpu::CoreRegister::lr, 0x12345679U);
        cpu.SetState(state);
        const auto stopped = cpu.Run(1);
        if (!dispatcher.Handle(cpu, stopped)) {
            throw std::runtime_error("test JNI guest trap was not handled");
        }
        return cpu.GetState().Register(ogplay::cpu::CoreRegister::r0);
    }
};

[[nodiscard]] std::uint32_t StatusWord(const ogplay::runtime::JniStatus status) {
    return std::bit_cast<std::uint32_t>(static_cast<ogplay::runtime::JniInt>(status));
}

constexpr std::string_view kCallTypes[]{"Object", "Boolean", "Byte",  "Char",   "Short",
                                        "Int",    "Long",    "Float", "Double", "Void"};
constexpr std::string_view kCallVariants[]{"", "V", "A"};
constexpr std::string_view kFieldTypes[]{"Object", "Boolean", "Byte",  "Char",  "Short",
                                         "Int",    "Long",    "Float", "Double"};
constexpr std::string_view kArrayTypes[]{"Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double"};

[[nodiscard]] std::set<std::string> ExpectedEnvironmentSlots() {
    std::set<std::string> names{"DefineClass",
                                "GetSuperclass",
                                "IsAssignableFrom",
                                "GetObjectRefType",
                                "GetStringCritical",
                                "ReleaseStringCritical",
                                "FromReflectedMethod",
                                "FromReflectedField",
                                "ToReflectedMethod",
                                "ToReflectedField",
                                "GetVersion",
                                "Throw",
                                "ThrowNew",
                                "ExceptionOccurred",
                                "ExceptionDescribe",
                                "ExceptionClear",
                                "ExceptionCheck",
                                "FatalError",
                                "PushLocalFrame",
                                "PopLocalFrame",
                                "NewGlobalRef",
                                "DeleteGlobalRef",
                                "DeleteLocalRef",
                                "IsSameObject",
                                "NewLocalRef",
                                "EnsureLocalCapacity",
                                "GetJavaVM",
                                "NewWeakGlobalRef",
                                "DeleteWeakGlobalRef",
                                "MonitorEnter",
                                "MonitorExit",
                                "FindClass",
                                "GetMethodID",
                                "GetStaticMethodID",
                                "GetObjectClass",
                                "IsInstanceOf",
                                "AllocObject",
                                "NewObject",
                                "NewObjectV",
                                "NewObjectA",
                                "RegisterNatives",
                                "UnregisterNatives",
                                "GetFieldID",
                                "GetStaticFieldID",
                                "NewStringUTF",
                                "GetStringUTFLength",
                                "GetStringUTFChars",
                                "ReleaseStringUTFChars",
                                "GetStringUTFRegion",
                                "NewString",
                                "GetStringLength",
                                "GetStringChars",
                                "ReleaseStringChars",
                                "GetStringRegion",
                                "GetArrayLength",
                                "NewObjectArray",
                                "GetObjectArrayElement",
                                "SetObjectArrayElement",
                                "GetPrimitiveArrayCritical",
                                "ReleasePrimitiveArrayCritical"};
    for (const auto type : kCallTypes) {
        for (const auto variant : kCallVariants) {
            const auto suffix = std::string(type) + "Method" + std::string(variant);
            names.insert("CallStatic" + suffix);
            names.insert("Call" + suffix);
            names.insert("CallNonvirtual" + suffix);
        }
    }
    for (const auto type : kFieldTypes) {
        const auto stem = std::string(type);
        names.insert("GetStatic" + stem + "Field");
        names.insert("SetStatic" + stem + "Field");
        names.insert("Get" + stem + "Field");
        names.insert("Set" + stem + "Field");
    }
    for (const auto type : kArrayTypes) {
        const auto stem = std::string(type);
        names.insert("New" + stem + "Array");
        names.insert("Get" + stem + "ArrayRegion");
        names.insert("Set" + stem + "ArrayRegion");
        names.insert("Get" + stem + "ArrayElements");
        names.insert("Release" + stem + "ArrayElements");
    }
    return names;
}

[[nodiscard]] std::set<std::string> BoundEnvironmentSlots(const ogplay::runtime::JniGuestCallDispatcher& dispatcher) {
    std::set<std::string> names;
    for (std::size_t index = ogplay::runtime::kJniReservedSlotCount;
         index < ogplay::runtime::kJniNativeInterfaceSlotCount; ++index) {
        const ogplay::runtime::JniSlot slot{static_cast<std::uint16_t>(index)};
        if (dispatcher.IsEnvironmentBound(slot)) {
            names.emplace(ogplay::runtime::JniSlotName(slot));
        }
    }
    return names;
}

[[nodiscard]] std::set<std::string> BoundJavaVmSlots(const ogplay::runtime::JniGuestCallDispatcher& dispatcher) {
    std::set<std::string> names;
    for (std::size_t index = 3U; index < ogplay::runtime::kJniInvokeInterfaceSlotCount; ++index) {
        const ogplay::runtime::JniInvokeSlot slot{static_cast<std::uint8_t>(index)};
        if (dispatcher.IsJavaVmBound(slot)) {
            names.emplace(ogplay::runtime::JniInvokeSlotName(slot));
        }
    }
    return names;
}

[[nodiscard]] std::string Missing(const std::set<std::string>& expected, const std::set<std::string>& actual) {
    std::vector<std::string> only;
    std::set_difference(expected.begin(), expected.end(), actual.begin(), actual.end(), std::back_inserter(only));
    std::string joined;
    for (const auto& name : only) {
        if (!joined.empty()) joined += ' ';
        joined += name;
    }
    return joined;
}

}  // namespace

TEST_CASE("guest JNI static field slots read Environment MEDIA_MOUNTED") {
    using namespace ogplay::runtime;
    using namespace ogplay::test::native_library;
    ApplicationProcess fixture;
    auto& process = fixture.session->Process();
    const auto memory = process.GuestMemoryAccess();
    const auto scratch = memory.allocate(128U);
    const auto write = [&](const std::uint32_t offset, const std::string_view text) {
        std::vector<std::byte> bytes(text.size() + 1U);
        for (std::size_t i = 0; i < text.size(); ++i)
            bytes[i] = static_cast<std::byte>(text[i]);
        memory.write(scratch.Add(offset), bytes);
    };
    const auto call = [&](const std::string_view slot, const std::uint32_t r1, const std::uint32_t r2 = 0U,
                          const std::uint32_t r3 = 0U) {
        A32GuestCallFrame frame{
            ogplay::memory::GuestAddress{EnvironmentThunk(slot)}, {kJniGuestEnvironment.Value(), r1, r2, r3}, {}};
        return process.Invoke(frame).return_value;
    };
    write(0U, "android/os/Environment");
    write(48U, "MEDIA_MOUNTED");
    write(80U, "Ljava/lang/String;");
    const auto owner = call("FindClass", scratch.Value());
    REQUIRE(owner != 0U);
    const auto field = call("GetStaticFieldID", owner, scratch.Add(48U).Value(), scratch.Add(80U).Value());
    REQUIRE(field != 0U);
    const auto result = call("GetStaticObjectField", owner, field);
    REQUIRE(result != 0U);
    CHECK(fixture.bridge->Vm().StringUtf8(fixture.bridge->FromReference(JniReference{result})) == "mounted");
    CHECK_FALSE(fixture.session->Environment().ExceptionCheck(1U));
    memory.release(scratch, 128U);
}

TEST_CASE("guest JNI ThrowNew accepts null and uses the Modified UTF-8 message budget") {
    using namespace ogplay::runtime;
    JniGuestStringLimits limits;
    limits.maximum_modified_utf8_bytes = 2000U;
    GuestBindingsFixture fixture(false, limits);
    const auto type = fixture.classes.RegisterClass({"fixture/Exception", std::nullopt, {}, {}});
    REQUIRE(fixture.java_vm.AttachCurrentThread(201U, kJniVersion1_6).status == JniStatus::ok);
    const auto reference = fixture.environment.PublishLocalObject(201U, type);
    fixture.Seal();
    const auto raise = [&](std::uint32_t address) {
        return fixture.CallEnvironment("ThrowNew", 201U, reference.Value(), address);
    };
    const std::string message(2000U, 'x');
    fixture.WriteString(0U, message);
    CHECK(raise(fixture.output.Value()) == 0U);
    auto pending = fixture.environment.PendingExceptionMetadata(201U);
    REQUIRE(pending.has_value());
    CHECK(pending->modified_utf8_message == message);
    fixture.environment.ExceptionClear(201U);
    CHECK(raise(0U) == 0U);
    pending = fixture.environment.PendingExceptionMetadata(201U);
    REQUIRE(pending.has_value());
    CHECK(pending->modified_utf8_message.empty());
    fixture.environment.ExceptionClear(201U);
    fixture.WriteString(0U, message + "!");
    CHECK_THROWS_AS(raise(fixture.output.Value()), JniGuestBindingError);
    CHECK_THROWS_AS(raise(0x73000000U), ogplay::memory::MemoryFault);
}

TEST_CASE("guest JNI missing static field diagnostic identifies its class") {
    using namespace ogplay::runtime;
    GuestBindingsFixture fixture;
    const auto owner = fixture.classes.RegisterClass({"fixture/StaticFields", std::nullopt, {}, {}});
    REQUIRE(fixture.java_vm.AttachCurrentThread(201U, kJniVersion1_6).status == JniStatus::ok);
    const auto reference = fixture.environment.PublishLocalObject(201U, owner);
    fixture.WriteString(0U, "missing");
    fixture.WriteString(48U, "Ljava/lang/String;");
    fixture.Seal();
    CHECK(fixture.CallEnvironment("GetStaticFieldID", 201U, reference.Value(), fixture.output.Value(),
                                  fixture.output.Add(48U).Value()) == 0U);
    CHECK(fixture.environment.ExceptionCheck(201U));
}

TEST_CASE("guest JNI aggregate binds the exact behavior-backed slot sets") {
    GuestBindingsFixture fixture;
    const auto expected_environment = ExpectedEnvironmentSlots();
    const auto bound_environment = BoundEnvironmentSlots(fixture.dispatcher);
    CHECK(Missing(expected_environment, bound_environment).empty());
    CHECK(Missing(bound_environment, expected_environment).empty());
    CHECK(bound_environment == expected_environment);
    CHECK(bound_environment.size() == 226U);

    const std::set<std::string> expected_java_vm{"AttachCurrentThread", "AttachCurrentThreadAsDaemon",
                                                 "DetachCurrentThread", "GetEnv"};
    const auto bound_java_vm = BoundJavaVmSlots(fixture.dispatcher);
    CHECK(Missing(expected_java_vm, bound_java_vm).empty());
    CHECK(Missing(bound_java_vm, expected_java_vm).empty());
    CHECK(bound_java_vm == expected_java_vm);
    CHECK(bound_java_vm.size() == 4U);

    for (const auto name : {"NewDirectByteBuffer", "GetDirectBufferAddress", "GetDirectBufferCapacity"}) {
        CAPTURE(name);
        CHECK_FALSE(expected_environment.contains(name));
        CHECK_FALSE(fixture.dispatcher.IsEnvironmentBound(*ogplay::runtime::FindJniSlot(name)));
    }
    CHECK_FALSE(fixture.dispatcher.IsJavaVmBound(*ogplay::runtime::FindJniInvokeSlot("DestroyJavaVM")));

    for (std::size_t index = 0; index < ogplay::runtime::kJniReservedSlotCount; ++index) {
        CAPTURE(index);
        CHECK_THROWS_AS(static_cast<void>(fixture.dispatcher.IsEnvironmentBound(
                            ogplay::runtime::JniSlot{static_cast<std::uint16_t>(index)})),
                        std::invalid_argument);
        CHECK(fixture.bus.Read32(ogplay::runtime::kJniGuestEnvironmentTable.Add(index * sizeof(std::uint32_t))) == 0U);
        if (index < 3U) {
            CHECK(fixture.bus.Read32(ogplay::runtime::kJniGuestInvokeTable.Add(index * sizeof(std::uint32_t))) == 0U);
        }
    }

    const auto handler = [](const ogplay::runtime::JniGuestCallFrame&) {
        return ogplay::runtime::JniGuestCallResult{};
    };
    CHECK_THROWS_WITH_AS(fixture.dispatcher.BindEnvironment(*ogplay::runtime::FindJniSlot("GetFieldID"), handler),
                         "JNI guest environment slot is already bound", std::logic_error);
    CHECK_THROWS_WITH_AS(fixture.dispatcher.BindJavaVm(*ogplay::runtime::FindJniInvokeSlot("GetEnv"), handler),
                         "JNI guest JavaVM slot is already bound", std::logic_error);
    fixture.Seal();
    CHECK(fixture.dispatcher.IsSealed());
    CHECK_THROWS_WITH_AS(
        fixture.dispatcher.BindEnvironment(*ogplay::runtime::FindJniSlot("GetStringCritical"), handler),
        "JNI guest dispatcher is sealed", std::logic_error);
}

TEST_CASE("DVM-82 guest JNI direct buffer slots read ROM fields") {
    GuestBindingsFixture fixture(true);
    const auto attached = fixture.java_vm.AttachCurrentThread(82U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    fixture.Seal();
    const auto address = fixture.output.Add(0x100U);
    const auto buffer = fixture.CallEnvironment("NewDirectByteBuffer", 82U, address.Value(), 32U, 0U);
    REQUIRE(buffer != 0U);
    CHECK(fixture.CallEnvironment("GetDirectBufferAddress", 82U, buffer) == address.Value());
    CHECK(fixture.CallEnvironment("GetDirectBufferCapacity", 82U, buffer) == 32U);
    CHECK(fixture.ReturnHighWord() == 0U);
    const auto external = fixture.CallEnvironment("NewDirectByteBuffer", 82U, 0x12345000U, 32U, 0U);
    REQUIRE(external != 0);
    CHECK(fixture.CallEnvironment("GetDirectBufferAddress", 82U, external) == 0x12345000U);
}

TEST_CASE("guest JNI NewStringUTF publishes a decoded local string") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(402U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const std::string encoded{"A\xC0\x80"
                              "B",
                              4};
    fixture.WriteString(0x100U, encoded);
    fixture.Seal();

    const auto reference = ogplay::runtime::JniReference{
        fixture.CallEnvironment("NewStringUTF", 402U, fixture.output.Add(0x100U).Value())};
    REQUIRE_FALSE(reference.IsNull());
    const auto identity = fixture.environment.ResolveObjectForHle(402U, reference);
    REQUIRE(identity.has_value());
    CHECK(fixture.strings.Region(*identity, 0, 3) == std::vector<ogplay::runtime::JniChar>{'A', 0, 'B'});

    CHECK(fixture.CallEnvironment("NewStringUTF", 402U, 0U) == 0U);
}

TEST_CASE("guest JNI NewStringUTF distinguishes resource limit from unterminated memory") {
    auto limits = ogplay::runtime::JniGuestStringLimits{};
    limits.maximum_modified_utf8_bytes = 1024U;
    GuestBindingsFixture fixture(false, limits);
    REQUIRE(fixture.java_vm.AttachCurrentThread(402U, ogplay::runtime::kJniVersion1_6).status ==
            ogplay::runtime::JniStatus::ok);
    const ogplay::memory::GuestAddress source{0x73000000U};
    fixture.memory.Map({source, 4096U}, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::vector<std::byte> over_budget(1025U, std::byte{'A'});
    fixture.memory.Write(source, over_budget);
    fixture.Seal();
    try {
        static_cast<void>(fixture.CallEnvironment("NewStringUTF", 402U, source.Value()));
        FAIL("over-budget NewStringUTF input did not fail");
    } catch (const ogplay::runtime::JniGuestBindingError& error) {
        const std::string_view message{error.what()};
        CHECK(message.starts_with("JNI guest call failed:\n"
                                  "  slot=NewStringUTF\n"
                                  "  guest_thread=402\n"
                                  "  call_site:\n"
                                  "    lr=0x12345679\n"
                                  "    sp=0x72000800\n"
                                  "  registers:\n"));
        CHECK(message.find("    r0=0x71200420\n") != std::string_view::npos);
        CHECK(message.find("    r1=0x73000000\n") != std::string_view::npos);
        CHECK(message.ends_with(
            "  cause:\n"
            "    modified UTF-8 scan limit reached: pointer=0x73000000 scanned_bytes=1025 payload_budget=1024"));
    }
    fixture.memory.Write8(source.Add(1024U), 0U);
    CHECK(fixture.CallEnvironment("NewStringUTF", 402U, source.Value()) != 0U);
}

TEST_CASE("guest JNI NewStringUTF accepts old scan boundaries and cross-page modified UTF") {
    std::vector<std::size_t> observed;
    GuestBindingsFixture fixture(
        false, {},
        [&observed](const ogplay::runtime::JniGuestCallFrame& frame, const std::size_t bytes, const std::size_t units) {
            CHECK(frame.thread_id == 402U);
            CHECK(units <= bytes);
            observed.push_back(bytes);
            throw std::runtime_error("diagnostic sink unavailable");
        });
    REQUIRE(fixture.java_vm.AttachCurrentThread(402U, ogplay::runtime::kJniVersion1_6).status ==
            ogplay::runtime::JniStatus::ok);
    const ogplay::memory::GuestAddress base{0x73000000U};
    fixture.memory.Map({base, 8192U}, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    fixture.Seal();
    for (const std::size_t size : {1023U, 1024U, 1025U, 4096U}) {
        CAPTURE(size);
        // Starts before a page boundary; the 1024-byte terminator is on the next page.
        const auto source = base.Add(3072U);
        auto bytes = std::vector<std::byte>(size + 1U, std::byte{'A'});
        bytes.back() = std::byte{};
        fixture.memory.Write(source, bytes);
        const auto reference =
            ogplay::runtime::JniReference{fixture.CallEnvironment("NewStringUTF", 402U, source.Value())};
        const auto identity = fixture.environment.ResolveObjectForHle(402U, reference);
        REQUIRE(identity.has_value());
        CHECK(fixture.strings.Region(*identity, 0, static_cast<ogplay::runtime::JniSize>(size)) ==
              std::vector<ogplay::runtime::JniChar>(size, 'A'));
    }
    const std::array<std::byte, 9> encoded{std::byte{0xc0}, std::byte{0x80}, std::byte{0xed},
                                           std::byte{0xa0}, std::byte{0xbd}, std::byte{0xed},
                                           std::byte{0xb8}, std::byte{0x80}, std::byte{0}};
    fixture.memory.Write(base.Add(4093U), encoded);
    const auto reference =
        ogplay::runtime::JniReference{fixture.CallEnvironment("NewStringUTF", 402U, base.Add(4093U).Value())};
    const auto identity = fixture.environment.ResolveObjectForHle(402U, reference);
    REQUIRE(identity.has_value());
    CHECK(fixture.strings.Region(*identity, 0, 3) == std::vector<ogplay::runtime::JniChar>{0, 0xd83d, 0xde00});
    CHECK(observed == std::vector<std::size_t>{1023U, 1024U, 1025U, 4096U, 8U});
}

TEST_CASE("guest JNI NewStringUTF distinguishes input faults encoding and decoded budgets") {
    auto limits = ogplay::runtime::JniGuestStringLimits{};
    limits.maximum_modified_utf8_bytes = 16U;
    limits.maximum_utf16_code_units = 4U;
    GuestBindingsFixture fixture(false, limits);
    REQUIRE(fixture.java_vm.AttachCurrentThread(402U, ogplay::runtime::kJniVersion1_6).status ==
            ogplay::runtime::JniStatus::ok);
    fixture.Seal();
    const auto failure = [&](const std::uint32_t pointer) {
        try {
            static_cast<void>(fixture.CallEnvironment("NewStringUTF", 402U, pointer));
            FAIL("invalid string input was accepted");
        } catch (const ogplay::runtime::JniGuestBindingError& error) {
            return std::string(error.what());
        }
        return std::string{};
    };
    CHECK(failure(0x73000000U).find("input memory fault: unmapped") != std::string::npos);
    fixture.WriteString(0x100U, std::string{"\xc2X", 2});
    CHECK(failure(fixture.output.Add(0x100U).Value()).find("invalid Modified UTF-8 at byte=") != std::string::npos);
    fixture.WriteString(0x100U, std::string{"\xf0\x9f\x98\x80", 4});
    CHECK(failure(fixture.output.Add(0x100U).Value()).find("invalid Modified UTF-8") != std::string::npos);
    fixture.WriteString(0x100U, "ABCDE");
    CHECK(failure(fixture.output.Add(0x100U).Value()).find("UTF-16 resource budget exceeded") != std::string::npos);
    // Encoded NULs count as UTF-16 units, not raw bytes.
    fixture.WriteString(0x100U, std::string{"\xc0\x80\xc0\x80\xc0\x80\xc0\x80", 8});
    CHECK(fixture.CallEnvironment("NewStringUTF", 402U, fixture.output.Add(0x100U).Value()) != 0U);
    const ogplay::memory::GuestAddress protected_page{0x73000000U};
    fixture.memory.Map({protected_page, 4096U}, ogplay::memory::PageProtection::none);
    CHECK(failure(protected_page.Value()).find("input memory fault: permission_denied") != std::string::npos);
    fixture.memory.Unmap({protected_page, 4096U});
    fixture.memory.Map({protected_page, 4096U},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    fixture.memory.Write8(protected_page.Add(4095U), 'A');
    CHECK(failure(protected_page.Add(4095U).Value()).find("input memory fault: unmapped") != std::string::npos);
    const ogplay::memory::GuestAddress last_page{0xfffff000U};
    fixture.memory.Map({last_page, 4096U},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    fixture.memory.Write8(last_page.Add(4095U), 0);
    CHECK(fixture.CallEnvironment("NewStringUTF", 402U, 0xffffffffU) != 0U);
    fixture.memory.Write8(last_page.Add(4095U), 'A');
    CHECK(failure(0xffffffffU).find("guest address overflow") != std::string::npos);
}

TEST_CASE("guest JNI long strings round trip beyond both former copy arenas") {
    GuestBindingsFixture fixture;
    REQUIRE(fixture.java_vm.AttachCurrentThread(402U, ogplay::runtime::kJniVersion1_6).status ==
            ogplay::runtime::JniStatus::ok);
    const ogplay::memory::GuestAddress source{0x73000000U};
    constexpr std::size_t size = 70000U;
    fixture.memory.Map({source, 73728U}, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    auto bytes = std::vector<std::byte>(size + 1U, std::byte{'A'});
    bytes.back() = std::byte{};
    fixture.memory.Write(source, bytes);
    fixture.Seal();
    const auto reference = fixture.CallEnvironment("NewStringUTF", 402U, source.Value());
    REQUIRE(reference != 0U);
    const auto utf8 = ogplay::memory::GuestAddress{fixture.CallEnvironment("GetStringUTFChars", 402U, reference)};
    const auto utf16 = ogplay::memory::GuestAddress{fixture.CallEnvironment("GetStringChars", 402U, reference)};
    CHECK(utf8 != utf16);
    std::vector<std::byte> copied(size + 1U);
    fixture.memory.Read(utf8, copied);
    CHECK(copied == bytes);
    std::vector<std::byte> wide(size * 2U);
    fixture.memory.Read(utf16, wide);
    std::vector<std::byte> expected(wide.size());
    for (std::size_t index = 0; index < size; ++index)
        expected[index * 2U] = std::byte{'A'};
    CHECK(wide == expected);
    const auto copied_reference = fixture.CallEnvironment("NewString", 402U, utf16.Value(), size);
    CHECK(fixture.CallEnvironment("GetStringUTFLength", 402U, copied_reference) == size);
    static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", 402U, reference, utf8.Value()));
    static_cast<void>(fixture.CallEnvironment("ReleaseStringChars", 402U, reference, utf16.Value()));
    CHECK_THROWS_AS(static_cast<void>(fixture.memory.Read8(utf8)), ogplay::memory::MemoryFault);
    CHECK(fixture.memory.Read16(utf16) == 'A');
}

TEST_CASE("guest JNI string copy budget is shared released and failed outputs do not leak") {
    using namespace ogplay::runtime;
    auto limits = JniGuestStringLimits{};
    limits.maximum_copy_bytes = 4096U;
    GuestBindingsFixture fixture(false, limits);
    REQUIRE(fixture.java_vm.AttachCurrentThread(402U, kJniVersion1_6).status == JniStatus::ok);
    // A large copy maps one page; short copies require a 64 KiB slab.
    const std::vector<JniChar> chars(3000, 'A');
    const auto identity = fixture.strings.Create(chars);
    const auto reference = fixture.environment.PublishLocalObject(402U, identity).Value();
    const ogplay::memory::GuestAddress bad_output{0x73000000U};
    fixture.memory.Map({bad_output, 4096U}, ogplay::memory::PageProtection::read);
    fixture.Seal();
    for (const auto slot : {"GetStringUTFChars", "GetStringChars"}) {
        CHECK_THROWS_AS(static_cast<void>(fixture.CallEnvironment(slot, 402U, reference, bad_output.Value())),
                        ogplay::memory::MemoryFault);
    }
    const auto first = fixture.CallEnvironment("GetStringUTFChars", 402U, reference);
    REQUIRE(first != 0U);
    const auto direct = fixture.CallEnvironment("GetStringChars", 402U, reference);
    CHECK(direct != 0);
    const auto copy_flag = fixture.output.Add(0x200U);
    fixture.memory.Write8(copy_flag, 0);
    CHECK(fixture.CallEnvironment("GetStringUTFChars", 402U, reference, copy_flag.Value()) == 0U);
    CHECK(fixture.memory.Read8(copy_flag) == 1);
    const auto pending = fixture.environment.PendingExceptionMetadata(402U);
    REQUIRE(pending);
    CHECK(fixture.classes.ClassName(pending->exception_class) == "java/lang/OutOfMemoryError");
    CHECK(pending->modified_utf8_message == "native heap string alloc failed");
    fixture.environment.ExceptionClear(402U);
    static_cast<void>(fixture.CallEnvironment("ReleaseStringCritical", 402U, reference, 0xdeadbeefU));
    static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", 402U, reference, first));
    const auto second = fixture.CallEnvironment("GetStringUTFChars", 402U, reference);
    REQUIRE(second != 0U);  // Failed allocation retained neither a lease nor budget.
    static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", 402U, 0U, second));
    CHECK_NOTHROW(fixture.strings.Delete(identity));
}

TEST_CASE("guest JNI short string copies share slabs reuse slots and validate releases") {
    using namespace ogplay::runtime;
    using ogplay::memory::GuestAddress;
    auto limits = JniGuestStringLimits{};
    limits.maximum_copy_bytes = 64U * 1024U;
    GuestBindingsFixture fixture(false, limits);
    constexpr std::uint64_t thread = 402;
    REQUIRE(fixture.java_vm.AttachCurrentThread(thread, kJniVersion1_6).status == JniStatus::ok);
    const std::array<std::uint8_t, 4> encoded{'A', 0xc0, 0x80, 'B'};
    const auto string = fixture.strings.CreateModifiedUtf8(encoded);
    const auto reference = fixture.environment.PublishLocalObject(thread, string).Value();
    fixture.Seal();
    std::set<std::uint32_t> pointers;
    for (int i = 0; i < 2000; ++i) {
        const auto pointer = fixture.CallEnvironment("GetStringUTFChars", thread, reference);
        REQUIRE(pointer != 0);
        CHECK(pointers.insert(pointer).second);
        CHECK(pointer % 8 == 0);
        std::array<std::byte, 5> bytes{};
        fixture.memory.Read(GuestAddress{pointer}, bytes);
        CHECK(bytes ==
              std::array<std::byte, 5>{std::byte{'A'}, std::byte{0xc0}, std::byte{0x80}, std::byte{'B'}, std::byte{}});
    }
    CHECK(*pointers.rbegin() - *pointers.begin() == (pointers.size() - 1) * 16);
    std::set<std::uint32_t> freed;
    auto it = pointers.begin();
    for (int i = 0; i < 1000; ++i, ++it) {
        freed.insert(*it);
        static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, *it));
    }
    for (const auto invalid : {*freed.begin(), *pointers.rbegin() + 1U, 0xdeadbeefU}) {
        CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, invalid)),
                             "ReleaseStringUTFChars pointer does not match an active lease", JniGuestBindingError);
    }
    for (int i = 0; i < 1000; ++i) {
        const auto pointer = fixture.CallEnvironment("GetStringUTFChars", thread, reference);
        CHECK(freed.erase(pointer) == 1);
    }
    CHECK(freed.empty());
    for (const auto pointer : pointers)
        static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, pointer));
    // A full empty slab is cached and remains usable after the String dies.
    fixture.strings.Delete(string);
    CHECK(fixture.memory.Read8(GuestAddress{*pointers.begin()}) == 'A');

    const std::vector<JniChar> large_chars(2048, 'Z');  // NUL makes this exceed 2048 bytes.
    const auto large_string = fixture.strings.Create(large_chars);
    const auto large_ref = fixture.environment.PublishLocalObject(thread, large_string).Value();
    // The cached slab still consumes the entire mapping budget.
    CHECK(fixture.CallEnvironment("GetStringUTFChars", thread, large_ref) == 0U);
    REQUIRE(fixture.environment.ExceptionCheck(thread));
    fixture.environment.ExceptionClear(thread);

    GuestBindingsFixture large_fixture;
    REQUIRE(large_fixture.java_vm.AttachCurrentThread(thread, kJniVersion1_6).status == JniStatus::ok);
    const auto large_id = large_fixture.strings.Create(large_chars);
    const auto large_reference = large_fixture.environment.PublishLocalObject(thread, large_id).Value();
    large_fixture.Seal();
    const auto large_pointer = large_fixture.CallEnvironment("GetStringUTFChars", thread, large_reference);
    REQUIRE(large_pointer != 0);
    CHECK(large_fixture.memory.Read8(GuestAddress{large_pointer}.Add(2048)) == 0);
    static_cast<void>(large_fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, large_pointer));
    CHECK_THROWS_AS(static_cast<void>(large_fixture.memory.Read8(GuestAddress{large_pointer})),
                    ogplay::memory::MemoryFault);
    CHECK_THROWS_AS(
        static_cast<void>(large_fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, large_pointer)),
        JniGuestBindingError);
    // Exercise the partially filled bitmap word of the 2048-byte size class.
    const auto medium_id = large_fixture.strings.Create(std::vector<JniChar>(2047, 'M'));
    const auto medium_ref = large_fixture.environment.PublishLocalObject(thread, medium_id).Value();
    std::vector<std::uint32_t> medium;
    for (int i = 0; i < 33; ++i) {
        const auto address = large_fixture.CallEnvironment("GetStringUTFChars", thread, medium_ref);
        REQUIRE(address != 0);
        medium.push_back(address);
    }
    for (const auto address : medium)
        static_cast<void>(large_fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, address));
    CHECK(large_fixture.memory.Read8(GuestAddress{medium.front()}) == 'M');
    CHECK_THROWS_AS(static_cast<void>(large_fixture.memory.Read8(GuestAddress{medium.back()})),
                    ogplay::memory::MemoryFault);
    // Other classes keep independent empty caches and preserve their bitmap bounds.
    for (const auto size : {16U, 32U, 64U, 128U, 256U, 512U, 1024U}) {
        const auto id = large_fixture.strings.Create(std::vector<JniChar>(size - 1, 'S'));
        const auto ref = large_fixture.environment.PublishLocalObject(thread, id).Value();
        const auto address = large_fixture.CallEnvironment("GetStringUTFChars", thread, ref);
        REQUIRE(address != 0);
        CHECK(large_fixture.memory.Read8(GuestAddress{address}.Add(size - 1)) == 0);
        static_cast<void>(large_fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, address));
        large_fixture.strings.Delete(id);
    }
}

TEST_CASE("guest JNI string foreign releases use guest heap hooks and preserve arena validation") {
    using namespace ogplay::runtime;
    using ogplay::memory::GuestAddress;
    constexpr std::uint64_t thread = 403U;
    JniGuestHeapHooks hooks;
    GuestBindingsFixture fixture(false, {}, {}, &hooks);
    REQUIRE(fixture.java_vm.AttachCurrentThread(thread, kJniVersion1_6).status == JniStatus::ok);
    const auto identity = fixture.strings.Create(std::vector<JniChar>{'A'});
    const auto reference = fixture.environment.PublishLocalObject(thread, identity).Value();
    std::vector<GuestAddress> released;
    hooks.free = [&](std::uint64_t called_thread, GuestAddress pointer) {
        CHECK(called_thread == thread);
        released.push_back(pointer);
        // Exercise the arena from nested JNI execution: free must run outside its mutex.
        const auto nested = fixture.CallEnvironment("GetStringUTFChars", thread, reference);
        REQUIRE(nested != 0U);
        static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, nested));
    };
    fixture.Seal();
    CHECK_NOTHROW(static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, 0U)));
    CHECK(released.empty());
    for (const auto foreign : {fixture.output, GuestAddress{0xdeadbeefU}}) {
        CHECK_NOTHROW(static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, foreign.Value())));
        REQUIRE_FALSE(released.empty());
        CHECK(released.back() == foreign);
    }
    REQUIRE(released.size() == 2U);
    const auto warnings = fixture.ledger.Warnings();
    REQUIRE(warnings.size() == 1U);
    CHECK(warnings[0].id == "runtime.jni.string.release_foreign_pointer");
    CHECK(warnings[0].count == 2U);
    CHECK(warnings[0].first_lr == 0x12345679U);

    const auto pointer = fixture.CallEnvironment("GetStringUTFChars", thread, reference);
    REQUIRE(pointer != 0U);
    for (const auto invalid : {pointer + 1U, pointer + 16U}) {
        CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, invalid)),
                             "ReleaseStringUTFChars pointer does not match an active lease", JniGuestBindingError);
    }
    static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, pointer));
    CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, pointer)),
                         "ReleaseStringUTFChars pointer does not match an active lease", JniGuestBindingError);

    const auto large_id = fixture.strings.Create(std::vector<JniChar>(6000U, 'L'));
    const auto large_ref = fixture.environment.PublishLocalObject(thread, large_id).Value();
    const auto large = fixture.CallEnvironment("GetStringUTFChars", thread, large_ref);
    REQUIRE(large != 0U);
    // Interior addresses on all mapped pages, including page padding, belong to the arena.
    for (const auto offset : {1U, 4096U, 8191U}) {
        CHECK_THROWS_WITH_AS(
            static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, large + offset)),
            "ReleaseStringUTFChars pointer does not match an active lease", JniGuestBindingError);
    }
    static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread, 0U, large));
    CHECK(released.size() == 2U);

    GuestBindingsFixture without_hook;
    REQUIRE(without_hook.java_vm.AttachCurrentThread(thread, kJniVersion1_6).status == JniStatus::ok);
    without_hook.Seal();
    CHECK_THROWS_WITH_AS(
        static_cast<void>(without_hook.CallEnvironment("ReleaseStringUTFChars", thread, 0U, 0xdeadbeefU)),
        "ReleaseStringUTFChars pointer does not match an active lease", JniGuestBindingError);
    CHECK(without_hook.ledger.Warnings().empty());
}

TEST_CASE("guest JNI modified UTF string family owns checked guest leases") {
    GuestBindingsFixture fixture;
    constexpr std::uint64_t thread_id = 403U;
    const auto attached = fixture.java_vm.AttachCurrentThread(thread_id, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const std::array<std::uint8_t, 4> encoded{'A', 0xc0U, 0x80U, 'B'};
    const auto identity = fixture.strings.CreateModifiedUtf8(encoded);
    const auto string = fixture.environment.PublishLocalObject(thread_id, identity);
    fixture.Seal();

    CHECK(fixture.CallEnvironment("GetStringUTFLength", thread_id, string.Value()) == 4U);
    const auto copy_flag = fixture.output.Add(0x200U);
    fixture.memory.Write(copy_flag, std::array<std::byte, 1>{std::byte{0x5a}}, thread_id);
    CHECK(fixture.CallEnvironment("GetStringUTFLength", thread_id, 0U) == 0U);
    CHECK(fixture.CallEnvironment("GetStringUTFChars", thread_id, 0U, copy_flag.Value()) == 0U);
    std::byte null_copied{};
    fixture.memory.Read(copy_flag, std::span{&null_copied, 1}, thread_id);
    CHECK(null_copied == std::byte{0x5a});
    CHECK_NOTHROW(static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread_id, 0U, 0U)));

    const auto null_owner_pointer = fixture.CallEnvironment("GetStringUTFChars", thread_id, string.Value());
    REQUIRE(null_owner_pointer != 0U);
    CHECK_NOTHROW(
        static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread_id, 0U, null_owner_pointer)));

    const auto pointer = ogplay::memory::GuestAddress{
        fixture.CallEnvironment("GetStringUTFChars", thread_id, string.Value(), copy_flag.Value())};
    REQUIRE_FALSE(pointer.IsNull());
    std::array<std::byte, 5> leased{};
    fixture.memory.Read(pointer, leased, thread_id);
    CHECK(leased ==
          std::array<std::byte, 5>{std::byte{'A'}, std::byte{0xc0}, std::byte{0x80}, std::byte{'B'}, std::byte{0}});
    std::byte copied{};
    fixture.memory.Read(copy_flag, std::span{&copied, 1}, thread_id);
    CHECK(copied == std::byte{1});

    const auto region = fixture.output.Add(0x300U);
    static_cast<void>(fixture.CallEnvironment("GetStringUTFRegion", thread_id, string.Value(), 0U, 3U, region.Value()));
    std::array<std::byte, 4> region_bytes{};
    fixture.memory.Read(region, region_bytes, thread_id);
    CHECK(region_bytes == std::array<std::byte, 4>{std::byte{'A'}, std::byte{0xc0}, std::byte{0x80}, std::byte{'B'}});

    static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread_id, string.Value(), pointer.Value()));
    CHECK_THROWS_WITH_AS(
        static_cast<void>(fixture.CallEnvironment("ReleaseStringUTFChars", thread_id, string.Value(), pointer.Value())),
        "ReleaseStringUTFChars pointer does not match an active lease", ogplay::runtime::JniGuestBindingError);
    CHECK(fixture.CallEnvironment("GetStringUTFChars", thread_id, string.Value()) != 0U);
}

TEST_CASE("guest JNI array length resolves the unified primitive array") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(404U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const auto array_identity = fixture.arrays.New(ogplay::runtime::JniPrimitiveKind::byte, 7);
    const auto array = fixture.environment.PublishLocalObject(404U, array_identity);
    fixture.Seal();

    CHECK(fixture.CallEnvironment("GetArrayLength", 404U, array.Value()) == 7U);
    CHECK_THROWS_AS(static_cast<void>(fixture.CallEnvironment("GetArrayLength", 404U, 0U)),
                    ogplay::runtime::JniGuestBindingError);
}

TEST_CASE("guest JNI byte array region copies checked bytes to guest memory") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(405U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);

    const auto array_identity = fixture.arrays.New(ogplay::runtime::JniPrimitiveKind::byte, 4);
    fixture.arrays.SetRegion(
        array_identity, 0,
        ogplay::runtime::JniPrimitiveArrayData{std::vector<ogplay::runtime::JniByte>{0x11, -2, 0x7f, -128}});
    const auto array = fixture.environment.PublishLocalObject(405U, array_identity);

    const auto integer_identity = fixture.arrays.New(ogplay::runtime::JniPrimitiveKind::integer, 1);
    const auto integer_array = fixture.environment.PublishLocalObject(405U, integer_identity);
    const auto destination = fixture.output.Add(0x300U);
    fixture.Seal();

    static_cast<void>(fixture.CallEnvironment("GetByteArrayRegion", 405U, array.Value(), 1U, 2U, destination.Value()));
    CHECK(fixture.bus.Read8(destination) == 0xfeU);
    CHECK(fixture.bus.Read8(destination.Add(1U)) == 0x7fU);

    CHECK_THROWS_WITH_AS(
        static_cast<void>(fixture.CallEnvironment("GetByteArrayRegion", 405U, 0U, 0U, 1U, destination.Value())),
        "GetByteArrayRegion requires a valid reference", ogplay::runtime::JniGuestBindingError);
    CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("GetByteArrayRegion", 405U, integer_array.Value(),
                                                                   0U, 1U, destination.Value())),
                         "GetByteArrayRegion received the wrong array type", ogplay::runtime::JniGuestBindingError);
    static_cast<void>(fixture.CallEnvironment("GetByteArrayRegion", 405U, array.Value(),
                                              std::bit_cast<std::uint32_t>(ogplay::runtime::JniInt{-1}), 1U,
                                              destination.Value()));
    REQUIRE(fixture.environment.ExceptionCheck(405U));
    CHECK(fixture.environment.PendingExceptionMetadata(405U)->modified_utf8_message ==
          "[B offset=-1 length=1 src.length=4");
    fixture.environment.ExceptionClear(405U);
    CHECK_THROWS_WITH_AS(
        static_cast<void>(fixture.CallEnvironment("GetByteArrayRegion", 405U, array.Value(), 0U, 1U, 0U)),
        "GetByteArrayRegion requires a non-null output buffer", ogplay::runtime::JniGuestBindingError);
    CHECK_THROWS_AS(static_cast<void>(fixture.CallEnvironment("GetByteArrayRegion", 405U, array.Value(), 0U, 1U,
                                                              ogplay::runtime::kJniGuestEnvironmentTable.Value())),
                    ogplay::memory::MemoryFault);
}

TEST_CASE("guest JNI static object call decodes descriptor-backed variadics") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(403U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const auto identity = fixture.classes.RegisterClass(
        {"fixture/Resources", {}, {{"load", "(Ljava/lang/String;)[B", "resource.load", true}}, {}});
    const auto method = fixture.classes.GetMethodId(identity, "load", "(Ljava/lang/String;)[B", true);
    REQUIRE(method.has_value());
    const auto java_class = fixture.environment.PublishLocalObject(403U, identity);
    const auto argument =
        fixture.environment.PublishLocalObject(403U, ogplay::runtime::AllocateJniHostObjectIdentity());
    const auto expected =
        fixture.environment.PublishLocalObject(403U, ogplay::runtime::AllocateJniHostObjectIdentity());
    fixture.invocations.RegisterHandler(
        "resource.load", [argument, expected](const ogplay::runtime::JniInvocation& invocation) {
            CHECK(invocation.kind == ogplay::runtime::JniInvocationKind::static_method);
            CHECK(invocation.argument_source == ogplay::runtime::JniArgumentSource::variadic);
            REQUIRE(invocation.arguments.size() == 1);
            CHECK(std::get<ogplay::runtime::JniReference>(invocation.arguments[0]) == argument);
            return ogplay::runtime::JniValue{expected};
        });
    fixture.Seal();

    CHECK(fixture.CallEnvironment("CallStaticObjectMethod", 403U, java_class.Value(), method->Value(),
                                  argument.Value()) == expected.Value());
}

TEST_CASE("guest JNI static int call preserves signed variadic result") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(407U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const auto identity = fixture.classes.RegisterClass(
        {"fixture/Resources",
         {},
         {{"length", "(Ljava/lang/String;)I", "resource.length", true}, {"load", "()[B", "resource.load", true}},
         {}});
    const auto method = fixture.classes.GetMethodId(identity, "length", "(Ljava/lang/String;)I", true);
    const auto object_method = fixture.classes.GetMethodId(identity, "load", "()[B", true);
    REQUIRE(method.has_value());
    REQUIRE(object_method.has_value());
    const auto java_class = fixture.environment.PublishLocalObject(407U, identity);
    const auto argument =
        fixture.environment.PublishLocalObject(407U, ogplay::runtime::AllocateJniHostObjectIdentity());
    fixture.invocations.RegisterHandler(
        "resource.length", [argument](const ogplay::runtime::JniInvocation& invocation) {
            CHECK(invocation.kind == ogplay::runtime::JniInvocationKind::static_method);
            CHECK(invocation.argument_source == ogplay::runtime::JniArgumentSource::variadic);
            REQUIRE(invocation.arguments.size() == 1);
            CHECK(std::get<ogplay::runtime::JniReference>(invocation.arguments[0]) == argument);
            return ogplay::runtime::JniValue{ogplay::runtime::JniInt{-17}};
        });
    fixture.Seal();

    CHECK(fixture.CallEnvironment("CallStaticIntMethod", 407U, java_class.Value(), method->Value(), argument.Value()) ==
          std::bit_cast<std::uint32_t>(ogplay::runtime::JniInt{-17}));
    CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("CallStaticIntMethod", 407U, java_class.Value(),
                                                                   object_method->Value())),
                         "CallStaticIntMethod return type does not match method descriptor: load()[B",
                         ogplay::runtime::JniGuestBindingError);
}

TEST_CASE("guest JNI static call family encodes every return ABI") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(408U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const auto identity = fixture.classes.RegisterClass({"fixture/StaticReturns",
                                                         {},
                                                         {{"object", "()Ljava/lang/Object;", "return.object", true},
                                                          {"boolean", "()Z", "return.boolean", true},
                                                          {"byte", "()B", "return.byte", true},
                                                          {"character", "()C", "return.character", true},
                                                          {"short", "()S", "return.short", true},
                                                          {"integer", "()I", "return.integer", true},
                                                          {"long", "()J", "return.long", true},
                                                          {"float", "()F", "return.float", true},
                                                          {"double", "()D", "return.double", true},
                                                          {"void", "()V", "return.void", true}},
                                                         {}});
    const auto java_class = fixture.environment.PublishLocalObject(408U, identity);
    const auto object = fixture.environment.PublishLocalObject(408U, ogplay::runtime::AllocateJniHostObjectIdentity());
    fixture.invocations.RegisterHandler("return.object",
                                        [object](const auto&) { return ogplay::runtime::JniValue{object}; });
    fixture.invocations.RegisterHandler(
        "return.boolean", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniBoolean{1}}; });
    fixture.invocations.RegisterHandler(
        "return.byte", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniByte{-2}}; });
    fixture.invocations.RegisterHandler(
        "return.character", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniChar{0xff01}}; });
    fixture.invocations.RegisterHandler(
        "return.short", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniShort{-300}}; });
    fixture.invocations.RegisterHandler(
        "return.integer", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniInt{-17}}; });
    fixture.invocations.RegisterHandler("return.long", [](const auto&) {
        return ogplay::runtime::JniValue{ogplay::runtime::JniLong{0x1122334455667788LL}};
    });
    fixture.invocations.RegisterHandler(
        "return.float", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniFloat{1.5F}}; });
    fixture.invocations.RegisterHandler(
        "return.double", [](const auto&) { return ogplay::runtime::JniValue{ogplay::runtime::JniDouble{-2.25}}; });
    fixture.invocations.RegisterHandler("return.void",
                                        [](const auto&) { return ogplay::runtime::JniValue{std::monostate{}}; });
    fixture.Seal();

    struct Expected final {
        std::string_view suffix;
        std::string_view method;
        std::string_view descriptor;
        std::uint32_t low;
        std::uint32_t high;
    };

    constexpr std::array expected{
        Expected{"Object", "object", "()Ljava/lang/Object;", 0U, 0U},
        Expected{"Boolean", "boolean", "()Z", 1U, 0U},
        Expected{"Byte", "byte", "()B", 0xfffffffeU, 0U},
        Expected{"Char", "character", "()C", 0xff01U, 0U},
        Expected{"Short", "short", "()S", 0xfffffed4U, 0U},
        Expected{"Int", "integer", "()I", 0xffffffefU, 0U},
        Expected{"Long", "long", "()J", 0x55667788U, 0x11223344U},
        Expected{"Float", "float", "()F", 0x3fc00000U, 0U},
        Expected{"Double", "double", "()D", 0U, 0xc0020000U},
        Expected{"Void", "void", "()V", ogplay::runtime::kJniGuestEnvironment.Value(), 0U},
    };
    for (const auto& item : expected) {
        const auto method =
            fixture.classes.GetMethodId(identity, std::string{item.method}, std::string{item.descriptor}, true);
        REQUIRE(method.has_value());
        for (const auto variant : {std::string_view{""}, std::string_view{"V"}, std::string_view{"A"}}) {
            const auto name = std::string{"CallStatic"} + std::string{item.suffix} + "Method" + std::string{variant};
            CAPTURE(name);
            const auto low = fixture.CallEnvironment(name, 408U, java_class.Value(), method->Value());
            CHECK(low == (item.suffix == "Object" ? object.Value() : item.low));
            if (item.suffix == "Long" || item.suffix == "Double") {
                CHECK(fixture.ReturnHighWord() == item.high);
            }
        }
    }
}

TEST_CASE("guest JNI static V and A calls decode their distinct A32 layouts") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(409U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const auto identity = fixture.classes.RegisterClass(
        {"fixture/StaticArguments", {}, {{"mix", "(IJFDLjava/lang/Object;)D", "arguments.mix", true}}, {}});
    const auto method = fixture.classes.GetMethodId(identity, "mix", "(IJFDLjava/lang/Object;)D", true);
    REQUIRE(method.has_value());
    const auto java_class = fixture.environment.PublishLocalObject(409U, identity);
    const auto object = fixture.environment.PublishLocalObject(409U, ogplay::runtime::AllocateJniHostObjectIdentity());
    fixture.invocations.RegisterHandler("arguments.mix", [object](const ogplay::runtime::JniInvocation& call) {
        REQUIRE(call.arguments.size() == 5U);
        CHECK(std::get<ogplay::runtime::JniInt>(call.arguments[0]) == -7);
        CHECK(std::get<ogplay::runtime::JniLong>(call.arguments[1]) == 0x1122334455667788LL);
        CHECK(std::get<ogplay::runtime::JniFloat>(call.arguments[2]) == doctest::Approx(1.25F));
        CHECK(std::get<ogplay::runtime::JniDouble>(call.arguments[3]) == doctest::Approx(-9.5));
        CHECK(std::get<ogplay::runtime::JniReference>(call.arguments[4]) == object);
        return ogplay::runtime::JniValue{call.argument_source == ogplay::runtime::JniArgumentSource::va_list
                                             ? ogplay::runtime::JniDouble{12.5}
                                             : ogplay::runtime::JniDouble{-3.5}};
    });
    const auto write64 = [&fixture](const ogplay::memory::GuestAddress address, const std::uint64_t value) {
        fixture.bus.Write32(address, static_cast<std::uint32_t>(value));
        fixture.bus.Write32(address.Add(4U), static_cast<std::uint32_t>(value >> 32U));
    };
    const auto va_list = fixture.output.Add(0x400U);
    fixture.bus.Write32(va_list, std::bit_cast<std::uint32_t>(ogplay::runtime::JniInt{-7}));
    write64(va_list.Add(8U), 0x1122334455667788ULL);
    write64(va_list.Add(16U), std::bit_cast<std::uint64_t>(ogplay::runtime::JniDouble{1.25}));
    write64(va_list.Add(24U), std::bit_cast<std::uint64_t>(ogplay::runtime::JniDouble{-9.5}));
    fixture.bus.Write32(va_list.Add(32U), object.Value());

    const auto values = fixture.output.Add(0x500U);
    fixture.bus.Write32(values, std::bit_cast<std::uint32_t>(ogplay::runtime::JniInt{-7}));
    write64(values.Add(8U), 0x1122334455667788ULL);
    fixture.bus.Write32(values.Add(16U), std::bit_cast<std::uint32_t>(ogplay::runtime::JniFloat{1.25F}));
    write64(values.Add(24U), std::bit_cast<std::uint64_t>(ogplay::runtime::JniDouble{-9.5}));
    fixture.bus.Write32(values.Add(32U), object.Value());
    fixture.Seal();

    CHECK(fixture.CallEnvironment("CallStaticDoubleMethodV", 409U, java_class.Value(), method->Value(),
                                  va_list.Value()) == 0U);
    CHECK(fixture.ReturnHighWord() == 0x40290000U);
    CHECK(fixture.CallEnvironment("CallStaticDoubleMethodA", 409U, java_class.Value(), method->Value(),
                                  values.Value()) == 0U);
    CHECK(fixture.ReturnHighWord() == 0xc00c0000U);
    CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("CallStaticDoubleMethodV", 409U, java_class.Value(),
                                                                   method->Value(), 0U)),
                         "JNI guest va_list pointer is null", ogplay::runtime::JniGuestBindingError);
    CHECK_THROWS_WITH_AS(static_cast<void>(fixture.CallEnvironment("CallStaticDoubleMethodA", 409U, java_class.Value(),
                                                                   method->Value(), 0U)),
                         "JNI guest jvalue array pointer is null", ogplay::runtime::JniGuestBindingError);
}

TEST_CASE("guest JNI static method lookup uses declared class identity") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(401U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    const auto identity = fixture.classes.RegisterClass(
        {"fixture/Resource",
         {},
         {{"load", "(I)[B", "resource.load", true}, {"reset", "()V", "resource.reset", false}},
         {}});
    const auto java_class = fixture.environment.PublishLocalObject(401U, identity);
    fixture.WriteString(0x100U, "load");
    fixture.WriteString(0x120U, "(I)[B");
    fixture.WriteString(0x140U, "reset");
    fixture.WriteString(0x160U, "()V");
    fixture.Seal();

    const auto method = fixture.CallEnvironment("GetStaticMethodID", 401U, java_class.Value(),
                                                fixture.output.Add(0x100U).Value(), fixture.output.Add(0x120U).Value());
    CHECK(method == fixture.classes.GetMethodId(identity, "load", "(I)[B", true)->Value());
    CHECK(fixture.CallEnvironment("GetStaticMethodID", 401U, java_class.Value(), fixture.output.Add(0x140U).Value(),
                                  fixture.output.Add(0x160U).Value()) == 0U);
    CHECK(fixture.environment.ExceptionCheck(401U));
}

TEST_CASE("guest JNI core bindings execute references exceptions and VM export") {
    GuestBindingsFixture fixture;
    const auto attached = fixture.java_vm.AttachCurrentThread(201U, ogplay::runtime::kJniVersion1_6);
    REQUIRE(attached.status == ogplay::runtime::JniStatus::ok);
    fixture.Seal();

    CHECK(fixture.CallEnvironment("GetVersion", 201U) == static_cast<std::uint32_t>(ogplay::runtime::kJniVersion1_6));
    CHECK(fixture.CallEnvironment("GetJavaVM", 201U, fixture.output.Value()) ==
          StatusWord(ogplay::runtime::JniStatus::ok));
    CHECK(fixture.ReadOutput() == ogplay::runtime::kJniGuestJavaVm.Value());

    const auto local = fixture.environment.PublishLocalObject(201U, {ogplay::runtime::JniObjectDomain::host, 0x9001U});
    const auto global = fixture.CallEnvironment("NewGlobalRef", 201U, local.Value());
    CHECK(global != 0U);
    CHECK(fixture.CallEnvironment("IsSameObject", 201U, local.Value(), global) == 1U);
    static_cast<void>(fixture.CallEnvironment("DeleteGlobalRef", 201U, global));

    const auto throwable =
        fixture.environment.PublishLocalObject(201U, {ogplay::runtime::JniObjectDomain::host, 0x9002U});
    CHECK(fixture.CallEnvironment("Throw", 201U, throwable.Value()) == StatusWord(ogplay::runtime::JniStatus::ok));
    CHECK(fixture.CallEnvironment("ExceptionCheck", 201U) == 1U);
    CHECK(fixture.CallEnvironment("ExceptionOccurred", 201U) != 0U);
    static_cast<void>(fixture.CallEnvironment("ExceptionClear", 201U));
    CHECK(fixture.CallEnvironment("ExceptionCheck", 201U) == 0U);
}

TEST_CASE("guest JNI FatalError preserves message and pending state on fast and slow calls") {
    using namespace ogplay;
    for (const auto fast : {false, true}) {
        CAPTURE(fast);
        GuestBindingsFixture fixture;
        fixture.environment.AttachThread(201U);
        fixture.Seal();
        fixture.WriteString(64U, "Unable to load library: /data/app-lib/libmono.so [missing]");
        const auto throwable = fixture.environment.PublishLocalObject(201U, {runtime::JniObjectDomain::host, 0x9002U});
        fixture.environment.Throw(201U, throwable);
        const auto before = fixture.environment.PendingExceptionMetadata(201U);
        REQUIRE(before.has_value());

        const auto invoke = [&] {
            if (!fast) {
                static_cast<void>(fixture.CallEnvironment("FatalError", 201U, fixture.output.Add(64U).Value()));
                return;
            }
            cpu::DynarmicCpu native_cpu(fixture.bus);
            native_cpu.SetHostCallHook(
                {+[](void* userdata, const std::uint32_t svc, cpu::A32HostCallContext& call) noexcept {
                     if (svc != 3U) return cpu::HostCallResult::unhandled;
                     return static_cast<runtime::JniGuestCallDispatcher*>(userdata)->TryFastCall(call);
                 },
                 &fixture.dispatcher});
            const auto target = fixture.bus.Read32(runtime::kJniGuestEnvironmentTable.Add(
                runtime::FindJniSlot("FatalError")->Value() * sizeof(std::uint32_t)));
            cpu::A32State state;
            state.SetState(cpu::ExecutionState::thumb);
            state.SetThreadId(201U);
            state.SetRegister(cpu::CoreRegister::pc, target & ~1U);
            state.SetRegister(cpu::CoreRegister::r0, fixture.abi.Environment().Value());
            state.SetRegister(cpu::CoreRegister::r1, fixture.output.Add(64U).Value());
            state.SetRegister(cpu::CoreRegister::sp, fixture.output.Add(0x800U).Value());
            state.SetRegister(cpu::CoreRegister::lr, 0x12345679U);
            native_cpu.SetState(state);
            const auto stopped = native_cpu.Run(4U);
            REQUIRE(stopped.reason == cpu::RunStopReason::host_call_fault);
            static_cast<void>(fixture.dispatcher.Handle(native_cpu, stopped));
        };
        try {
            invoke();
            FAIL("FatalError returned to its caller");
        } catch (const runtime::JniGuestBindingError& error) {
            const std::string text = error.what();
            CHECK(text.find("slot=FatalError") != std::string::npos);
            CHECK(text.find("guest_thread=201") != std::string::npos);
            CHECK(text.find("lr=0x12345679") != std::string::npos);
            CHECK(text.find("sp=0x72000800") != std::string::npos);
            CHECK(text.find("JNI FatalError:") != std::string::npos);
            CHECK(text.find("message=\"Unable to load library: /data/app-lib/libmono.so [missing]\"") !=
                  std::string::npos);
            CHECK(text.find("message_status=complete") != std::string::npos);
        }
        const auto after = fixture.environment.PendingExceptionMetadata(201U);
        REQUIRE(after.has_value());
        CHECK(after->throwable == before->throwable);
        CHECK(fixture.ledger.Unimplemented().empty());
    }
}

TEST_CASE("guest JNI FatalError bounds and escapes diagnostic memory reads") {
    using namespace ogplay;
    GuestBindingsFixture fixture;
    fixture.environment.AttachThread(201U);
    fixture.Seal();
    const memory::GuestAddress data{0x73000000U};
    const auto page = fixture.memory.PageSize();
    fixture.memory.Map({data, page}, memory::PageProtection::read | memory::PageProtection::write);
    auto pointer = data;
    std::string expected_message;
    std::string status = "complete";
    std::size_t scanned = 1U;
    const auto write = [&](const memory::GuestAddress target, const std::string_view bytes) {
        fixture.memory.Write(target, std::as_bytes(std::span(bytes)));
    };
    SUBCASE("null pointer") {
        pointer = memory::GuestAddress{};
        status = "null_pointer";
        scanned = 0U;
    }
    SUBCASE("empty message") {}
    SUBCASE("escaped arbitrary bytes") {
        write(data, std::string_view{"\"\\\n\x1b\xff\0", 6U});
        expected_message = "\\\"\\\\\\x0a\\x1b\\xff";
        scanned = 6U;
    }
    SUBCASE("cross page terminator") {
        fixture.memory.Map({data.Add(page), page}, memory::PageProtection::read | memory::PageProtection::write);
        pointer = data.Add(page - 2U);
        write(pointer, std::string_view{"abc\0", 4U});
        expected_message = "abc";
        scanned = 4U;
    }
    SUBCASE("unmapped pointer") {
        pointer = data.Add(page);
        status = "memory_fault";
        scanned = 0U;
    }
    SUBCASE("unreadable pointer") {
        fixture.memory.Protect({data, page}, memory::PageProtection::none);
        status = "memory_fault";
        scanned = 0U;
    }
    SUBCASE("readable prefix before fault") {
        pointer = data.Add(page - 2U);
        write(pointer, "ab");
        expected_message = "ab";
        status = "memory_fault";
        scanned = 2U;
    }
    SUBCASE("terminator at scan limit") {
        write(data, std::string(4095U, 'a'));
        expected_message = std::string(4095U, 'a');
        scanned = 4096U;
    }
    SUBCASE("scan limit preserves prefix") {
        write(data, std::string(4096U, 'a'));
        expected_message = std::string(4096U, 'a');
        status = "scan_limit_reached";
        scanned = 4096U;
    }
    SUBCASE("address overflow preserves prefix") {
        fixture.memory.Map({memory::GuestAddress{0xfffff000U}, page},
                           memory::PageProtection::read | memory::PageProtection::write);
        pointer = memory::GuestAddress{0xfffffffeU};
        write(pointer, "ab");
        expected_message = "ab";
        status = "address_overflow";
        scanned = 2U;
    }
    try {
        static_cast<void>(fixture.CallEnvironment("FatalError", 201U, pointer.Value()));
        FAIL("FatalError returned to its caller");
    } catch (const runtime::JniGuestBindingError& error) {
        const std::string text = error.what();
        CHECK(text.find("JNI FatalError:") != std::string::npos);
        CHECK(text.find("message=\"" + expected_message + "\"") != std::string::npos);
        CHECK(text.find("message_status=" + status) != std::string::npos);
        CHECK(text.find("scanned_bytes=" + std::to_string(scanned)) != std::string::npos);
        if (status == "memory_fault") CHECK(text.find("read_error=") != std::string::npos);
        CHECK_FALSE(fixture.environment.ExceptionCheck(201U));
    }
}

TEST_CASE("guest JavaVM bindings attach query detach and reject unknown args") {
    GuestBindingsFixture fixture;
    fixture.Seal();

    CHECK(fixture.CallJavaVm("GetEnv", 301U, fixture.output.Value(),
                             static_cast<std::uint32_t>(ogplay::runtime::kJniVersion1_6)) ==
          StatusWord(ogplay::runtime::JniStatus::detached));
    CHECK(fixture.ReadOutput() == 0U);

    CHECK(fixture.CallJavaVm("AttachCurrentThread", 301U, fixture.output.Value()) ==
          StatusWord(ogplay::runtime::JniStatus::ok));
    CHECK(fixture.ReadOutput() == ogplay::runtime::kJniGuestEnvironment.Value());
    CHECK(fixture.environment.IsThreadAttached(301U));
    CHECK(fixture.CallJavaVm("GetEnv", 301U, fixture.output.Value(),
                             static_cast<std::uint32_t>(ogplay::runtime::kJniVersion1_6)) ==
          StatusWord(ogplay::runtime::JniStatus::ok));
    CHECK(fixture.CallJavaVm("DetachCurrentThread", 301U) == StatusWord(ogplay::runtime::JniStatus::ok));
    CHECK_FALSE(fixture.environment.IsThreadAttached(301U));

    CHECK(fixture.CallJavaVm("AttachCurrentThreadAsDaemon", 302U, fixture.output.Value()) ==
          StatusWord(ogplay::runtime::JniStatus::ok));
    CHECK(fixture.java_vm.IsDaemon(302U));
    CHECK(fixture.CallJavaVm("AttachCurrentThread", 303U, fixture.output.Value(), 0x72000100U) ==
          StatusWord(ogplay::runtime::JniStatus::version));
    CHECK(fixture.ReadOutput() == 0U);
    CHECK_FALSE(fixture.environment.IsThreadAttached(303U));
    CHECK_THROWS_AS(static_cast<void>(fixture.CallJavaVm("AttachCurrentThread", 304U, 0x73000000U)),
                    ogplay::memory::MemoryFault);
    CHECK_FALSE(fixture.environment.IsThreadAttached(304U));
}

TEST_CASE("guest JNI class hierarchy references and DefineClass warning") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    f.Seal();
    f.environment.AttachThread(401);
    const auto object = f.classes.RegisterClass({"java/lang/Object", std::nullopt, {}, {}});
    const auto parent = f.classes.RegisterClass({"test/Parent", "java/lang/Object", {}, {}});
    const auto child = f.classes.RegisterClass({"test/Child", "test/Parent", {}, {}});
    const auto iface = f.classes.RegisterClass({"test/Interface", "java/lang/Object", {}, {}, {}, true});
    static_cast<void>(f.classes.RegisterClass({"test/Impl", "java/lang/Object", {}, {}, {"test/Interface"}}));
    const auto iface_ref = f.environment.PublishLocalObject(401, iface);
    const auto impl_ref = f.environment.PublishLocalObject(401, *f.classes.FindClass("test/Impl"));
    // Dalvik Jni.cpp:1264-1279 uses the stored parent and interface closure.
    const auto iface_parent = JniReference{f.CallEnvironment("GetSuperclass", 401, iface_ref.Value())};
    CHECK(f.environment.ResolveObjectForHle(401, iface_parent) == object);
    CHECK(f.CallEnvironment("IsAssignableFrom", 401, impl_ref.Value(), iface_ref.Value()) == 1U);
    const auto local = f.environment.PublishLocalObject(401, child);
    const auto root = f.environment.PublishLocalObject(401, object);
    const auto superclass = JniReference{f.CallEnvironment("GetSuperclass", 401, local.Value())};
    CHECK(f.environment.ResolveObjectForHle(401, superclass) == parent);
    CHECK(f.CallEnvironment("GetSuperclass", 401, root.Value()) == 0U);
    CHECK(f.CallEnvironment("IsAssignableFrom", 401, local.Value(), root.Value()) == 1U);
    CHECK(f.CallEnvironment("IsAssignableFrom", 401, root.Value(), local.Value()) == 0U);
    CHECK(f.CallEnvironment("DefineClass", 401) == 0U);
    CHECK_FALSE(f.environment.ExceptionCheck(401));
    REQUIRE(f.ledger.Warnings().size() == 1U);
    CHECK(f.ledger.Warnings()[0].id == "runtime.jni.DefineClass.dalvik_unsupported");
    CHECK(f.ledger.Warnings()[0].count == 1U);
    CHECK(f.ledger.Unimplemented().empty());
    CHECK(f.CallEnvironment("GetObjectRefType", 401, local.Value()) == 1U);
    CHECK(f.CallEnvironment("GetObjectRefType", 401, 0) == 0U);
    CHECK(f.CallEnvironment("GetObjectRefType", 401, 0xfffffffcU) == 0U);
    const auto global = JniReference{f.CallEnvironment("NewGlobalRef", 401, local.Value())};
    const auto weak = JniReference{f.CallEnvironment("NewWeakGlobalRef", 401, local.Value())};
    CHECK(f.CallEnvironment("GetObjectRefType", 401, global.Value()) == 2U);
    CHECK(f.CallEnvironment("GetObjectRefType", 401, weak.Value()) == 3U);
    static_cast<void>(f.CallEnvironment("DeleteGlobalRef", 401, global.Value()));
    CHECK(f.CallEnvironment("GetObjectRefType", 401, global.Value()) == 0U);
    static_cast<void>(f.CallEnvironment("DeleteLocalRef", 401, local.Value()));
    CHECK_THROWS_WITH(static_cast<void>(f.CallEnvironment("GetObjectRefType", 401, local.Value())),
                      "JNI ReportJniError: use of deleted local reference");
    f.environment.ClearWeakReferences([&](const auto identity) { return identity == child; });
    CHECK(f.CallEnvironment("GetObjectRefType", 401, weak.Value()) == 3U);
    static_cast<void>(f.CallEnvironment("DeleteWeakGlobalRef", 401, weak.Value()));
    CHECK(f.CallEnvironment("GetObjectRefType", 401, weak.Value()) == 0U);
}

TEST_CASE("guest JNI Critical String pins share identity and unmatched releases only warn") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    f.Seal();
    f.environment.AttachThread(402);
    f.WriteString(64, "critical");
    const auto string = f.CallEnvironment("NewStringUTF", 402, f.output.Add(64).Value());
    const auto critical = f.CallEnvironment("GetStringCritical", 402, string, f.output.Value());
    CHECK(f.memory.Read8(f.output) == 0);
    const auto chars = f.CallEnvironment("GetStringChars", 402, string);
    CHECK(chars == critical);
    const auto identity = *f.environment.ResolveObjectForHle(402, JniReference{string});
    CHECK(f.strings.PinCount(identity) == 2);
    CHECK_NOTHROW(static_cast<void>(f.CallEnvironment("ReleaseStringChars", 402, string, 0xdeadbeef)));
    CHECK_NOTHROW(static_cast<void>(f.CallEnvironment("ReleaseStringCritical", 402, string, 0)));
    CHECK(f.strings.PinCount(identity) == 0);
    CHECK_NOTHROW(static_cast<void>(f.CallEnvironment("ReleaseStringCritical", 402, string, critical)));
    const auto warnings = f.ledger.Warnings();
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].id.find("runtime.jni.string.unmatched_unpin.ReleaseStringCritical.") == 0);
    CHECK(warnings[0].count == 1);
}

TEST_CASE("guest JavaVM attach decodes named arguments and preserves state on refused detach") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    f.Seal();
    const auto args = f.output.Add(128);
    f.WriteString(160, "worker-\xc3\xa9\xc0\x80\xed\xa0\xbd\xed\xb8\x80");
    f.bus.Write32(args, kJniVersion1_6);
    f.bus.Write32(args.Add(4), f.output.Add(160).Value());
    f.bus.Write32(args.Add(8), 0);
    CHECK(f.CallJavaVm("AttachCurrentThread", 410, f.output.Value(), args.Value()) == StatusWord(JniStatus::ok));
    CHECK(f.environment.AttachedThreadName(410) == "worker-\xc3\xa9\xc0\x80\xed\xa0\xbd\xed\xb8\x80");
    CHECK(f.CallJavaVm("AttachCurrentThreadAsDaemon", 410, f.output.Value(), 0xffffffffU) == StatusWord(JniStatus::ok));
    CHECK_FALSE(f.java_vm.IsDaemon(410));
    CHECK(f.environment.AttachedThreadName(410) == "worker-\xc3\xa9\xc0\x80\xed\xa0\xbd\xed\xb8\x80");
    f.environment.SetThreadDetachGuard(
        [](std::uint64_t) { throw std::runtime_error("detaching thread with interp frames"); });
    CHECK_THROWS_WITH(static_cast<void>(f.CallJavaVm("DetachCurrentThread", 410)),
                      "detaching thread with interp frames");
    CHECK(f.environment.IsThreadAttached(410));
    CHECK(f.java_vm.GetEnv(410, kJniVersion1_6).status == JniStatus::ok);
    f.environment.SetThreadDetachGuard({});
    CHECK(f.CallJavaVm("DetachCurrentThread", 410) == StatusWord(JniStatus::ok));
    f.bus.Write32(args, kJniVersion1_1);
    CHECK(f.CallJavaVm("AttachCurrentThread", 411, f.output.Value(), args.Value()) == StatusWord(JniStatus::version));
    CHECK(f.ReadOutput() == 0U);
    f.bus.Write32(args, kJniVersion1_6);
    f.bus.Write32(args.Add(8), 1);
    CHECK_THROWS_WITH(static_cast<void>(f.CallJavaVm("AttachCurrentThread", 411, f.output.Value(), args.Value())),
                      "non-null JavaVM attach ThreadGroup is not implemented");
    CHECK_FALSE(f.environment.IsThreadAttached(411));
    REQUIRE(f.ledger.Unimplemented().size() == 1U);
    CHECK(f.ledger.Unimplemented()[0].id == "runtime.jni.attach_thread_group");
    f.bus.Write32(args.Add(8), 0);
    CHECK(f.CallJavaVm("AttachCurrentThreadAsDaemon", 411, f.output.Value(), args.Value()) ==
          StatusWord(JniStatus::ok));
    CHECK(f.java_vm.IsDaemon(411));
    CHECK(f.environment.AttachedThreadName(411) == "worker-\xc3\xa9\xc0\x80\xed\xa0\xbd\xed\xb8\x80");
    CHECK(f.CallJavaVm("DetachCurrentThread", 411) == StatusWord(JniStatus::ok));
}

TEST_CASE("guest JNI region failures publish Dalvik exceptions before touching buffers") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    f.Seal();
    f.environment.AttachThread(501);
    const auto array = f.CallEnvironment("NewIntArray", 501, 3);
    f.bus.Write32(f.output, 0x12345678U);
    const auto negative = std::bit_cast<std::uint32_t>(JniInt{-1});
    for (const auto name : {"GetIntArrayRegion", "SetIntArrayRegion"}) {
        static_cast<void>(f.CallEnvironment(name, 501, array, 2, 2, f.output.Value()));
        const auto metadata = f.environment.PendingExceptionMetadata(501);
        REQUIRE(metadata.has_value());
        CHECK(f.classes.ClassName(metadata->exception_class) == "java/lang/ArrayIndexOutOfBoundsException");
        CHECK(metadata->modified_utf8_message ==
              std::string("[I offset=2 length=2 ") + (name[0] == 'G' ? "src" : "dst") + ".length=3");
        f.environment.ExceptionClear(501);
        CHECK(f.ReadOutput() == 0x12345678U);
    }
    // Invalid range takes precedence over an unmapped input buffer as in Jni.cpp:2414-2432.
    static_cast<void>(f.CallEnvironment("SetIntArrayRegion", 501, array, negative, 1, 0xffffffffU));
    CHECK(f.environment.ExceptionCheck(501));
    f.environment.ExceptionClear(501);
    static_cast<void>(f.CallEnvironment("GetIntArrayRegion", 501, array, 0, 1, f.output.Value()));
    CHECK(f.ReadOutput() == 0U);
    f.WriteString(64, "abc");
    const auto string = f.CallEnvironment("NewStringUTF", 501, f.output.Add(64).Value());
    for (const auto name : {"GetStringRegion", "GetStringUTFRegion"}) {
        f.bus.Write32(f.output, 0x12345678U);
        static_cast<void>(f.CallEnvironment(name, 501, string, negative, 2, f.output.Value()));
        const auto metadata = f.environment.PendingExceptionMetadata(501);
        REQUIRE(metadata.has_value());
        CHECK(f.classes.ClassName(metadata->exception_class) == "java/lang/StringIndexOutOfBoundsException");
        CHECK(metadata->modified_utf8_message == "length=3; regionStart=-1; regionLength=2");
        f.environment.ExceptionClear(501);
        CHECK(f.ReadOutput() == 0x12345678U);
    }
}

TEST_CASE("guest JNI capacity and non-owner monitor failures replace pending only when required") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    f.Seal();
    f.environment.AttachThread(502);
    f.environment.AttachThread(503);
    const JniObjectIdentity object{JniObjectDomain::host, 5001};
    const auto ref = f.environment.PublishLocalObject(502, object);
    const auto other = f.environment.PublishLocalObject(503, object);
    f.environment.MonitorEnter(502, ref);
    f.environment.MonitorEnter(502, ref);
    for (const auto name : {"EnsureLocalCapacity", "PushLocalFrame"}) {
        if (name[0] == 'P') f.environment.Throw(502, ref);
        CHECK(f.CallEnvironment(name, 502, 513) == StatusWord(JniStatus::error));
        const auto metadata = f.environment.PendingExceptionMetadata(502);
        REQUIRE(metadata.has_value());
        CHECK(f.classes.ClassName(metadata->exception_class) == "java/lang/OutOfMemoryError");
        CHECK(metadata->throwable != object);
        f.environment.ExceptionClear(502);
    }
    CHECK_THROWS_AS(static_cast<void>(f.environment.PopLocalFrame(502)), JniReferenceError);
    f.environment.Throw(503, other);
    CHECK(f.CallEnvironment("MonitorExit", 503, other.Value()) == StatusWord(JniStatus::error));
    const auto metadata = f.environment.PendingExceptionMetadata(503);
    REQUIRE(metadata.has_value());
    CHECK(f.classes.ClassName(metadata->exception_class) == "java/lang/IllegalMonitorStateException");
    CHECK(metadata->throwable != object);
    f.environment.ExceptionClear(503);
    CHECK(f.environment.MonitorSnapshot(object).owner_thread == 502);
    CHECK(f.environment.MonitorSnapshot(object).recursion == 2);
    f.environment.MonitorExit(502, ref);
    f.environment.MonitorExit(502, ref);
}

TEST_CASE("ADR-0153 PopLocalFrame underflow replaces pending and republishes result") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    f.Seal();
    f.environment.AttachThread(507);
    const JniObjectIdentity object{JniObjectDomain::host, 5071};
    const auto ref = f.environment.PublishLocalObject(507, object);
    f.environment.Throw(507, ref);
    const auto result = JniReference{f.CallEnvironment("PopLocalFrame", 507, ref.Value())};
    CHECK(f.environment.ResolveObjectForHle(507, result) == object);
    const auto pending = f.environment.PendingExceptionMetadata(507);
    REQUIRE(pending);
    CHECK(pending->throwable != object);
    CHECK(f.classes.ClassName(pending->exception_class) == "java/lang/RuntimeException");
    CHECK_FALSE(f.environment.PendingCallDiagnostics().empty());
}

TEST_CASE("DVM-260 guest JNI provider failure publishes OOME and rolls back") {
    using namespace ogplay::runtime;
    GuestBindingsFixture f;
    JavaPayloadLimits limits;
    limits.committed_limit_bytes = 0;
    GuestJavaPayloadProvider provider(f.memory, f.ledger, limits);
    f.arrays = JniPrimitiveArrayStore{provider};
    f.Seal();
    f.environment.AttachThread(504);
    CHECK(f.CallEnvironment("NewIntArray", 504, 16) == 0);
    const auto pending = f.environment.PendingExceptionMetadata(504);
    REQUIRE(pending.has_value());
    CHECK(f.classes.ClassName(pending->exception_class) == "java/lang/OutOfMemoryError");
    CHECK(provider.Statistics().allocation_count == 0);
    CHECK(provider.Statistics().committed_bytes == 0);
    f.arrays = JniPrimitiveArrayStore{f.arrays_payload};
}

TEST_CASE("DVM-260 guest JNI direct address aliases the managed array payload") {
    using namespace ogplay::runtime;
    GuestBindingsFixture fixture(true);
    auto& model = *fixture.model;
    const auto array = model.NewPrimitiveArray(fixture.linker->ResolveDescriptor("[B"), JniPrimitiveKind::byte, 16);
    const auto roots = fixture.vm->ProtectReferences(std::array{array});
    REQUIRE(fixture.java_vm.AttachCurrentThread(260U, kJniVersion1_6).status == JniStatus::ok);
    fixture.Seal();
    const auto payload = model.PrimitiveArrayAddress(array);
    const auto reference = fixture.CallEnvironment("NewDirectByteBuffer", 260U, payload.Value(), 16U, 0U);
    REQUIRE(reference != 0);
    const auto owner = fixture.environment.ResolveObjectForHle(260U, JniReference{reference});
    REQUIRE(owner);
    const auto buffer = model.FromIdentity(*owner);
    CHECK_FALSE(fixture.vm->Buffers().Read(buffer).array.IsValid());
    const auto address =
        ogplay::memory::GuestAddress(fixture.CallEnvironment("GetDirectBufferAddress", 260U, reference));
    CHECK(address == payload);
    CHECK(fixture.CallEnvironment("GetDirectBufferCapacity", 260U, reference) == 16);
    model.SetPrimitiveElement(array, 0, 0xab);
    CHECK(fixture.memory.Read8(address) == 0xab);
    auto view = fixture.vm->Buffers().Read(buffer);
    auto bytes = fixture.vm->Buffers().Bytes(view, 0, 16, true);
    CHECK(bytes[0] == std::byte{0xab});
    bytes[1] = std::byte{0xcd};
    CHECK(model.GetPrimitiveElement(array, 1) == 0xcd);
    fixture.memory.Write8(address.Add(2), 0xef);
    CHECK(bytes[2] == std::byte{0xef});
    CHECK(model.GetPrimitiveElement(array, 2) == 0xef);
}
