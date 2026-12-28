#include <array>
#include <bit>
#include <cstdint>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>

#include "ogplay/base/logger.h"
#include "ogplay/cpu/interpreter.h"
#include "ogplay/memory/address_space.h"
#include "ogplay/memory/bus.h"
#include "ogplay/runtime/jni_guest/jni_guest_abi.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/runtime/jni_guest/jni_guest_dispatch.h"
#include "ogplay/runtime/jni/jni_class_registry.h"
#include "ogplay/runtime/jni/jni_environment.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "ogplay/runtime/jni/jni_object.h"
#include "ogplay/runtime/jni/jni_utf.h"

namespace {

class GuestNativeFixture final {
public:
    explicit GuestNativeFixture(ogplay::base::Logger* logger = nullptr)
        : bus(memory), cpu(bus), abi(memory), dispatcher(ledger) {
        memory.Map({data, memory.PageSize()},
                   ogplay::memory::PageProtection::read |
                       ogplay::memory::PageProtection::write);
        memory.Map({code, memory.PageSize()},
                   ogplay::memory::PageProtection::read |
                       ogplay::memory::PageProtection::write);
        bus.Write16(code, 0x202aU);         // movs r0, #42
        bus.Write16(code.Add(2U), 0x4770U); // bx lr
        bus.Write16(code.Add(4U), 0x203fU);  // movs r0, #63
        bus.Write16(code.Add(6U), 0x4770U);  // bx lr
        memory.Protect({code, memory.PageSize()},
                       ogplay::memory::PageProtection::read |
                           ogplay::memory::PageProtection::execute);
        ogplay::runtime::BindJniGuestNativeRegistrationSlots(dispatcher, environment, classes, natives, memory, logger);
        dispatcher.Seal();
        environment.AttachThread(thread_id, 32U);
    }

    void WriteString(const std::uint32_t offset,
                     const std::string_view value) {
        std::vector<std::byte> bytes;
        bytes.reserve(value.size() + 1U);
        for (const auto character : value) {
            bytes.push_back(static_cast<std::byte>(
                static_cast<unsigned char>(character)));
        }
        bytes.push_back(std::byte{});
        memory.Write(data.Add(offset), bytes, thread_id);
    }

    void WriteMethod(const std::uint32_t offset,
                     const std::uint32_t name_offset,
                     const std::uint32_t descriptor_offset,
                     const std::uint32_t target) {
        bus.Write32(data.Add(offset), data.Add(name_offset).Value(), thread_id);
        bus.Write32(data.Add(offset + 4U),
                    data.Add(descriptor_offset).Value(), thread_id);
        bus.Write32(data.Add(offset + 8U), target, thread_id);
    }

    [[nodiscard]] std::uint32_t Call(
        const std::string_view name, const std::uint32_t r1,
        const std::uint32_t r2 = 0U, const std::uint32_t r3 = 0U) {
        const auto slot = ogplay::runtime::FindJniSlot(name);
        REQUIRE(slot.has_value());
        const auto target = bus.Read32(
            ogplay::runtime::kJniGuestEnvironmentTable.Add(
                slot->Value() * sizeof(std::uint32_t)));
        ogplay::cpu::A32State state;
        state.SetState(ogplay::cpu::ExecutionState::thumb);
        state.SetThreadId(thread_id);
        state.SetRegister(ogplay::cpu::CoreRegister::pc, target & ~1U);
        state.SetRegister(ogplay::cpu::CoreRegister::r0,
                          abi.Environment().Value());
        state.SetRegister(ogplay::cpu::CoreRegister::r1, r1);
        state.SetRegister(ogplay::cpu::CoreRegister::r2, r2);
        state.SetRegister(ogplay::cpu::CoreRegister::r3, r3);
        state.SetRegister(ogplay::cpu::CoreRegister::sp,
                          data.Add(0x800U).Value());
        state.SetRegister(ogplay::cpu::CoreRegister::lr, 0x12345679U);
        cpu.SetState(state);
        const auto stopped = cpu.Run(1U);
        if (!dispatcher.Handle(cpu, stopped)) {
            throw std::runtime_error("guest native binding trap was rejected");
        }
        return cpu.GetState().Register(ogplay::cpu::CoreRegister::r0);
    }

    [[nodiscard]] std::uint32_t Execute(
        const ogplay::runtime::A32GuestCallFrame& frame) {
        ogplay::cpu::A32State state;
        state.SetState((frame.target.Value() & 1U) != 0U
                           ? ogplay::cpu::ExecutionState::thumb
                           : ogplay::cpu::ExecutionState::a32);
        state.SetThreadId(thread_id);
        state.SetRegister(ogplay::cpu::CoreRegister::pc,
                          frame.target.Value() & ~1U);
        for (std::size_t index = 0; index < frame.registers.size(); ++index) {
            state.SetRegister(static_cast<ogplay::cpu::CoreRegister>(index),
                              frame.registers[index]);
        }
        state.SetRegister(ogplay::cpu::CoreRegister::lr, 0x12345679U);
        cpu.SetState(state);
        static_cast<void>(cpu.Run(2U));
        return cpu.GetState().Register(ogplay::cpu::CoreRegister::r0);
    }

    ogplay::memory::AddressSpace memory;
    ogplay::memory::CheckedMemoryBus bus;
    ogplay::cpu::InterpreterCpu cpu;
    ogplay::runtime::GuestJniAbi abi;
    ogplay::base::CapabilityLedger ledger;
    ogplay::runtime::JniGuestCallDispatcher dispatcher;
    ogplay::runtime::JniEnvironment environment;
    ogplay::runtime::JniClassRegistry classes;
    ogplay::runtime::JniNativeRegistry natives;
    const ogplay::memory::GuestAddress data{0x72000000U};
    const ogplay::memory::GuestAddress code{0x73000000U};
    const std::uint64_t thread_id{501U};
};

}  // namespace

TEST_CASE("RegisterNatives resolves overloads by class name and descriptor") {
    ogplay::runtime::JniNativeRegistry registry;
    const auto java_class = ogplay::runtime::AllocateJniHostObjectIdentity();
    const std::array methods{
        ogplay::runtime::JniNativeMethod{
            "step", "(I)I", ogplay::memory::GuestAddress{0x71001000}},
        ogplay::runtime::JniNativeMethod{
            "step", "(J)J", ogplay::memory::GuestAddress{0x71002000}},
    };
    registry.RegisterNatives(java_class, methods);
    CHECK(registry.Resolve(java_class, "step", "(I)I") ==
          ogplay::memory::GuestAddress{0x71001000});
    CHECK(registry.Resolve(java_class, "step", "(J)J") ==
          ogplay::memory::GuestAddress{0x71002000});
    CHECK_FALSE(registry.Resolve(java_class, "step", "()V").has_value());
    const auto declarations = registry.Declarations(java_class);
    REQUIRE(declarations.size() == 2);
    CHECK(declarations[0].descriptor == "(I)I");
    CHECK(declarations[1].descriptor == "(J)J");

    // Identical registration is deterministic and idempotent.
    registry.RegisterNatives(java_class, methods);
    CHECK(registry.Declarations(java_class).size() == 2);
}

TEST_CASE("RegisterNatives validates a whole batch before mutation") {
    ogplay::runtime::JniNativeRegistry registry;
    const auto java_class = ogplay::runtime::AllocateJniHostObjectIdentity();
    const std::array malformed{
        ogplay::runtime::JniNativeMethod{
            "valid", "()V", ogplay::memory::GuestAddress{0x71001000}},
        ogplay::runtime::JniNativeMethod{
            "broken", "(V)V", ogplay::memory::GuestAddress{0x71002000}},
    };
    CHECK_THROWS_AS(registry.RegisterNatives(java_class, malformed),
                    ogplay::runtime::JniNativeRegistryError);
    CHECK(registry.Declarations(java_class).empty());

    const std::array duplicate{
        ogplay::runtime::JniNativeMethod{"same", "()V", ogplay::memory::GuestAddress{0x71001000}},
        ogplay::runtime::JniNativeMethod{"same", "()V", ogplay::memory::GuestAddress{0x71002000}},
    };
    registry.RegisterNatives(java_class, duplicate);
    CHECK(registry.Resolve(java_class, "same", "()V") == duplicate[1].target);
    CHECK(registry.Declarations(java_class).size() == 1);
}

TEST_CASE("RegisterNatives replaces targets and unregisters one class") {
    ogplay::runtime::JniNativeRegistry registry;
    const auto first_class = ogplay::runtime::AllocateJniHostObjectIdentity();
    const ogplay::runtime::JniObjectIdentity second_class{
        ogplay::runtime::JniObjectDomain::dex_vm, 1};
    const std::array first{ogplay::runtime::JniNativeMethod{
        "run", "()V", ogplay::memory::GuestAddress{0x71001000}}};
    const std::array conflict{ogplay::runtime::JniNativeMethod{
        "run", "()V", ogplay::memory::GuestAddress{0x71002000}}};
    CHECK_FALSE(registry.RegisterNative(first_class, first[0]).has_value());
    registry.RegisterNatives(second_class, conflict);
    CHECK(registry.RegisterNative(first_class, conflict[0]) == first[0].target);
    CHECK(registry.Resolve(first_class, "run", "()V") == conflict[0].target);
    registry.RegisterNatives(first_class, first);
    CHECK(registry.Resolve(first_class, "run", "()V") == first[0].target);
    CHECK(registry.UnregisterNatives(first_class) == 1);
    CHECK_FALSE(registry.Resolve(first_class, "run", "()V").has_value());
    CHECK(registry.Resolve(second_class, "run", "()V") ==
          conflict[0].target);
    CHECK(registry.UnregisterNatives(first_class) == 0);
}

TEST_CASE("guest RegisterNatives drives a real Thumb native and unregisters by class") {
    using namespace ogplay;
    GuestNativeFixture fixture;
    const auto first_class = fixture.classes.RegisterClass(
        {"example/First", std::nullopt,
         {{"nativeStep", "(I)I", "native.first.step", false}}, {}});
    const auto second_class = fixture.classes.RegisterClass(
        {"example/Second", std::nullopt,
         {{"nativeStep", "(I)I", "native.second.step", true},
          {"nativeOther", "()V", "native.second.other", true}},
         {}});
    const auto first_ref = fixture.environment.PublishLocalObject(
        fixture.thread_id, first_class);
    const auto second_ref = fixture.environment.PublishLocalObject(
        fixture.thread_id, second_class);

    fixture.WriteString(0x100U, "nativeStep");
    fixture.WriteString(0x120U, "(I)I");
    fixture.WriteMethod(0x200U, 0x100U, 0x120U,
                        fixture.code.Value() | 1U);
    CHECK(fixture.Call("RegisterNatives", first_ref.Value(),
                       fixture.data.Add(0x200U).Value(), 1U) == 0U);
    CHECK(fixture.natives.Resolve(first_class, "nativeStep", "(I)I") ==
          memory::GuestAddress{fixture.code.Value() | 1U});

    runtime::A32GuestCallFrame call;
    call.registers = {fixture.abi.Environment().Value(), first_ref.Value(),
                      40U, 0U};
    const auto resolved = runtime::ResolveJniRegisteredNativeCall(
        fixture.natives, first_class, "nativeStep", "(I)I", call);
    CHECK(resolved.target ==
          memory::GuestAddress{fixture.code.Value() | 1U});
    CHECK(fixture.Execute(resolved) == 42U);

    fixture.WriteMethod(0x200U, 0x100U, 0x120U, fixture.code.Add(4U).Value() | 1U);
    CHECK(fixture.Call("RegisterNatives", first_ref.Value(), fixture.data.Add(0x200U).Value(), 1U) == 0U);
    const auto rebound =
        runtime::ResolveJniRegisteredNativeCall(fixture.natives, first_class, "nativeStep", "(I)I", call);
    CHECK(rebound.target == memory::GuestAddress{fixture.code.Add(4U).Value() | 1U});
    CHECK(fixture.Execute(rebound) == 63U);
    CHECK_FALSE(fixture.environment.ExceptionCheck(fixture.thread_id));

    fixture.WriteString(0x140U, "nativeOther");
    fixture.WriteString(0x160U, "()V");
    fixture.WriteMethod(0x20cU, 0x140U, 0x160U,
                        fixture.code.Value() | 1U);
    CHECK(fixture.Call("RegisterNatives", second_ref.Value(),
                       fixture.data.Add(0x20cU).Value(), 1U) == 0U);

    CHECK(fixture.Call("UnregisterNatives", first_ref.Value()) == 0U);
    CHECK_FALSE(
        fixture.natives.Resolve(first_class, "nativeStep", "(I)I")
            .has_value());
    CHECK(fixture.natives.Resolve(second_class, "nativeOther", "()V") ==
          memory::GuestAddress{fixture.code.Value() | 1U});
    CHECK_THROWS_WITH_AS(
        static_cast<void>(runtime::ResolveJniRegisteredNativeCall(
            fixture.natives, first_class, "nativeStep", "(I)I", call)),
        "registered JNI native method is unresolved: nativeStep(I)I",
        runtime::JniGuestBindingError);
}

TEST_CASE("guest RegisterNatives commits entries before a registration failure") {
    using namespace ogplay;
    base::Logger logger;
    GuestNativeFixture fixture(&logger);
    // Enforce the same decoding as DexVM's ThrowableFactory.
    fixture.environment.SetThrowableFactory(
        [&](std::uint64_t thread, runtime::JniObjectIdentity, const std::string& message) {
            const std::vector<std::uint8_t> encoded(message.begin(), message.end());
            static_cast<void>(runtime::DecodeJniModifiedUtf8(encoded));
            return fixture.environment.PublishLocalObject(thread, runtime::AllocateJniHostObjectIdentity());
        });
    const auto java_class = fixture.classes.RegisterClass({"example/Batch",
                                                           std::nullopt,
                                                           {{"first", "()V", "native.batch.first", true},
                                                            {"second", "()V", "native.batch.second", true},
                                                            {"third", "()V", "native.batch.third", true}},
                                                           {}});
    const auto class_ref = fixture.environment.PublishLocalObject(
        fixture.thread_id, java_class);
    fixture.WriteString(0x100U, "first");
    fixture.WriteString(0x120U, "()V");
    fixture.WriteString(0x140U, "missing");
    fixture.WriteString(0x160U, "()V");
    fixture.WriteString(0x180U, "third");
    fixture.WriteMethod(0x200U, 0x100U, 0x120U, fixture.code.Value() | 1U);
    fixture.WriteMethod(0x20cU, 0x140U, 0x160U, fixture.code.Value() | 1U);
    fixture.WriteMethod(0x218U, 0x180U, 0x120U, fixture.code.Value() | 1U);

    bool expects_exception = true;
    std::string expected_member = "missing()V";
    SUBCASE("missing method") {}
    SUBCASE("malformed descriptor") {
        fixture.WriteString(0x140U, "second");
        fixture.WriteString(0x160U, "(V)V");
        expected_member = "second(V)V";
    }
    SUBCASE("empty name") {
        fixture.WriteString(0x140U, "");
        expected_member = "()V";
    }
    SUBCASE("bad MUTF-8 in descriptor preserves the valid method name") {
        fixture.WriteString(0x140U, "保存");
        fixture.WriteString(0x160U, "\xd8+\x1a");
        expected_member = "保存\\xd8+\\x1a";
    }
    SUBCASE("bad MUTF-8 in name is escaped and bounded") {
        fixture.WriteString(0x300U, "\xff" + std::string(120, 'x'));
        fixture.WriteMethod(0x20cU, 0x300U, 0x160U, fixture.code.Value() | 1U);
        expected_member = "\\xff" + std::string(95, 'x') + "...()V";
    }
    SUBCASE("valid MUTF-8 surrogate pair is preserved") {
        fixture.WriteString(0x140U, "\xed\xa0\xbd\xed\xb8\x80");
        expected_member = "\xed\xa0\xbd\xed\xb8\x80()V";
    }
    SUBCASE("null target") {
        fixture.WriteMethod(0x20cU, 0x140U, 0x160U, 0U);
        expects_exception = false;
    }
    const auto generation = fixture.natives.Generation();
    CHECK(fixture.Call("RegisterNatives", class_ref.Value(), fixture.data.Add(0x200U).Value(), 3U) == 0xffffffffU);
    CHECK(fixture.natives.Generation() != generation);
    CHECK(fixture.environment.ExceptionCheck(fixture.thread_id) == expects_exception);
    const auto diagnostics = logger.Snapshot(base::LogLevel::warn, "runtime.jni.registration");
    REQUIRE(diagnostics.size() == 1);
    const auto text = logger.RenderText(diagnostics.front());
    CHECK(text.find("index=1") != std::string::npos);
    CHECK(text.find("class=Lexample/Batch;") != std::string::npos);
    CHECK(text.find('\xff') == std::string::npos);
    CHECK(text.find(std::string(96, 'x')) == std::string::npos);
    if (expects_exception) {
        const auto pending = fixture.environment.PendingExceptionMetadata(fixture.thread_id);
        REQUIRE(pending);
        CHECK(fixture.classes.ClassName(pending->exception_class) == "java/lang/NoSuchMethodError");
        CHECK(pending->modified_utf8_message ==
              "no static or non-static method \"Lexample/Batch;." + expected_member + "\"");
        fixture.environment.ExceptionClear(fixture.thread_id);
        CHECK_FALSE(fixture.environment.ExceptionCheck(fixture.thread_id));
    }
    CHECK(fixture.natives.Resolve(java_class, "first", "()V") == memory::GuestAddress{fixture.code.Value() | 1U});
    CHECK_FALSE(fixture.natives.Resolve(java_class, "second", "()V"));
    CHECK_FALSE(fixture.natives.Resolve(java_class, "third", "()V"));
    CHECK(fixture.natives.Declarations(java_class).size() == 1U);
}

TEST_CASE("guest RegisterNatives validates ARM32 memory and rejects fast JNI explicitly") {
    using namespace ogplay;
    GuestNativeFixture fixture;
    const auto java_class = fixture.classes.RegisterClass(
        {"example/Batch", std::nullopt, {{"first", "()V", "native.batch.first", true}}, {}});
    const auto class_ref = fixture.environment.PublishLocalObject(fixture.thread_id, java_class);
    SUBCASE("negative and zero counts do not read the array") {
        CHECK(fixture.Call("RegisterNatives", class_ref.Value(), 0xfffffff8U, 0xffffffffU) == 0U);
        CHECK(fixture.Call("RegisterNatives", class_ref.Value(), 0xfffffff8U, 0U) == 0U);
        CHECK_FALSE(fixture.environment.ExceptionCheck(fixture.thread_id));
    }
    SUBCASE("bad array range") {
        CHECK_THROWS_AS(static_cast<void>(fixture.Call("RegisterNatives", class_ref.Value(), 0xfffffff8U, 1U)),
                        std::exception);
    }
    SUBCASE("whole array is read before committing the first entry") {
        fixture.WriteString(0x100U, "first");
        fixture.WriteString(0x120U, "()V");
        const auto last_entry = static_cast<std::uint32_t>(fixture.memory.PageSize()) - 12U;
        fixture.WriteMethod(last_entry, 0x100U, 0x120U, fixture.code.Value() | 1U);
        CHECK_THROWS_AS(static_cast<void>(fixture.Call("RegisterNatives", class_ref.Value(),
                                                       fixture.data.Add(last_entry).Value(), 2U)),
                        std::exception);
    }
    SUBCASE("fast JNI has a distinct fatal diagnostic") {
        fixture.WriteString(0x100U, "first");
        fixture.WriteString(0x120U, "!()V");
        fixture.WriteMethod(0x200U, 0x100U, 0x120U, fixture.code.Value() | 1U);
        CHECK_THROWS_WITH_AS(
            static_cast<void>(fixture.Call("RegisterNatives", class_ref.Value(), fixture.data.Add(0x200U).Value(), 1U)),
            "fast JNI '!' registration is unsupported: Lexample/Batch;.first!()V", runtime::JniGuestBindingError);
        CHECK_FALSE(fixture.environment.ExceptionCheck(fixture.thread_id));
    }
    CHECK(fixture.natives.Declarations(java_class).empty());
}
