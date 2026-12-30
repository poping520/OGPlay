#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <future>
#include <thread>
#include <vector>
#include "ogplay/base/logger.h"
#include "ogplay/cpu/interpreter.h"
#include "ogplay/cpu/guest_backend.h"
#include "ogplay/runtime/execution/guest_thread_runner.h"
#include <cstddef>
#include <cstdint>

#include "ogplay/runtime/syscall/syscall.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "runtime/integration/guest_cpu_environment.h"

namespace {

void Write32(ogplay::memory::AddressSpace& memory,
             const ogplay::memory::GuestAddress address,
             const std::uint32_t value) {
    std::array<std::byte, 4> bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        bytes[index] = static_cast<std::byte>(
            (value >> static_cast<unsigned>(index * 8U)) & 0xffU);
    }
    memory.Write(address, bytes);
}

[[nodiscard]] std::uint32_t Read32(
    ogplay::memory::AddressSpace& memory,
    const ogplay::memory::GuestAddress address) {
    std::array<std::byte, 4> bytes{};
    memory.Read(address, bytes);
    std::uint32_t result{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        result |= static_cast<std::uint32_t>(
                      std::to_integer<std::uint8_t>(bytes[index]))
                  << static_cast<unsigned>(index * 8U);
    }
    return result;
}

}  // namespace

TEST_CASE("ARM signal masks are checked and isolated per guest thread") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher =
        ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress page{0x10000U};
    memory.Map({page, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::runtime::BindAndroidSignalSyscalls(dispatcher, memory);
    Write32(memory, page, 0xffffffffU);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 126;
    frame.thread_id = 41;
    frame.arguments[0] = 2;
    frame.arguments[1] = page.Value();
    frame.arguments[2] = page.Add(8).Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(Read32(memory, page.Add(8)) == 0);
    frame.arguments[1] = 0;
    frame.arguments[2] = page.Add(12).Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK((Read32(memory, page.Add(12)) & (1U << 8U)) == 0);
    CHECK((Read32(memory, page.Add(12)) & (1U << 18U)) == 0);

    frame.thread_id = 42;
    frame.arguments[2] = page.Add(16).Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(Read32(memory, page.Add(16)) == 0);
    frame.thread_id = 0;
    CHECK(dispatcher.Dispatch(frame) == -3);
    frame.thread_id = 41;
    frame.arguments[1] = 0x20000U;
    CHECK(dispatcher.Dispatch(frame) == -14);

    frame.number = 175;
    frame.arguments[1] = 0;
    frame.arguments[2] = page.Add(24).Value();
    frame.arguments[3] = 4;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[3] = 8;
    CHECK(dispatcher.Dispatch(frame) == 0);
}

TEST_CASE("ARM sigaltstack stores enabled and disabled thread state") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher =
        ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress page{0x10000U};
    memory.Map({page, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::runtime::BindAndroidSignalSyscalls(dispatcher, memory);
    Write32(memory, page, 0x60000000U);
    Write32(memory, page.Add(4), 1);  // SS_ONSTACK is accepted as input, status follows the current SP.
    Write32(memory, page.Add(8), 8192);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 186;
    frame.thread_id = 51;
    frame.arguments[0] = page.Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[0] = 0;
    frame.arguments[1] = page.Add(16).Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(Read32(memory, page.Add(16)) == 0x60000000U);
    CHECK(Read32(memory, page.Add(20)) == 0);
    CHECK(Read32(memory, page.Add(24)) == 8192);

    frame.cpu_state.emplace();
    frame.cpu_state->SetRegister(ogplay::cpu::CoreRegister::sp, 0x60002000U);
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK(Read32(memory, page.Add(20)) == 1);
    frame.cpu_state->SetRegister(ogplay::cpu::CoreRegister::sp, 0x60000000U);
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK(Read32(memory, page.Add(20)) == 0);

    Write32(memory, page.Add(4), 2);
    frame.arguments[0] = page.Value();
    frame.arguments[1] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[0] = 0;
    frame.arguments[1] = page.Add(32).Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(Read32(memory, page.Add(32)) == 0);
    CHECK(Read32(memory, page.Add(36)) == 2);
    CHECK(Read32(memory, page.Add(40)) == 0);
    frame.arguments[0] = 0x20000U;
    CHECK(dispatcher.Dispatch(frame) == -14);
}

TEST_CASE("ARM tgkill SIGABRT records signal termination and exits process") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher =
        ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(71U);
    lifecycle.RegisterChild(71U, 72U, ogplay::memory::GuestAddress{0},
                            ogplay::memory::GuestAddress{0});
    ogplay::runtime::BindAndroidSignalSyscalls(dispatcher, memory, &lifecycle);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 268U;
    frame.thread_id = 71U;
    frame.arguments = {1000U, 71U, 6U};
    SUBCASE("tkill preserves original syscall attribution") {
        frame.number = 238;
        frame.arguments = {71, 6, 999}; // Third argument is irrelevant to tkill.
    }
    SUBCASE("tgkill") {}
    frame.program_counter = 0x12345678U;
    frame.link_register = 0x87654321U;
    CHECK(dispatcher.Dispatch(frame) == 0);
    for (const auto thread : {71U, 72U}) {
        const auto state = lifecycle.State(thread);
        CHECK(state.status == ogplay::runtime::GuestThreadStatus::exit_requested);
        CHECK(state.exit_code == 134);
        CHECK(state.exit_request.origin ==
              ogplay::runtime::GuestThreadExitOrigin::signal_termination);
        CHECK(state.exit_request.signal_number == 6U);
        CHECK(state.exit_request.target_thread_id == 71U);
        CHECK(state.exit_request.program_counter == 0x12345678U);
        CHECK(state.exit_request.syscall_number == frame.number);
        CHECK(state.exit_request.link_register == 0x87654321U);
    }
}

namespace {
using namespace ogplay;
using memory::GuestAddress;
using cpu::CoreRegister;

template <typename Cpu> struct SignalFixture {
    memory::AddressSpace memory;
    memory::CheckedMemoryBus bus{memory};
    Cpu cpu{bus};
    base::CapabilityLedger ledger;
    runtime::GuestThreadLifecycle lifecycle;
    cpu::FutexTable futex;
    hal::FixedStepClock clock{1, 1000};
    runtime::A32SyscallDispatcher dispatcher{runtime::CreateAndroidArmSyscallDispatcher(ledger)};
    explicit SignalFixture(std::function<void(std::uint64_t, std::chrono::nanoseconds)> admit_sleep = {}) {
        memory.Map({GuestAddress{0x10000}, 0x1000}, memory::PageProtection::read | memory::PageProtection::write | memory::PageProtection::execute);
        memory.Map({GuestAddress{0x20000}, 0x4000}, memory::PageProtection::read | memory::PageProtection::write);
        lifecycle.Register(1); lifecycle.Register(2);
        runtime::BindAndroidThreadSyscalls(dispatcher, futex, bus);
        runtime::BindAndroidTimeSyscalls(dispatcher, clock, memory, std::move(admit_sleep));
        runtime::BindAndroidSignalSyscalls(dispatcher, memory, &lifecycle,
                                           runtime::GuestCpuEnvironment::ClassifyUserUndefined);
        cpu::A32State state;
        state.SetThreadId(2);
        state.SetRegister(CoreRegister::sp, 0x24000);
        state.SetRegister(CoreRegister::pc, 0x10000);
        cpu.SetState(state);
    }
    std::int32_t Call(std::uint32_t number, std::array<std::uint32_t, 7> args, std::uint64_t id = 2) {
        runtime::A32SyscallFrame frame;
        frame.number = number; frame.arguments = args; frame.thread_id = id;
        return dispatcher.Dispatch(frame);
    }
    void Action(std::uint32_t signal, std::uint32_t address, std::uint32_t flags = 0, std::uint32_t mask = 0) {
        memory.Write32(GuestAddress{0x20000}, address);
        memory.Write32(GuestAddress{0x20004}, mask);
        memory.Write32(GuestAddress{0x20008}, flags);
        memory.Write32(GuestAddress{0x2000c}, 0);
        REQUIRE(Call(67, {signal, 0x20000}) == 0);
    }
    std::uint32_t send_number{268};
    std::int32_t Send(std::uint32_t signal) {
        return send_number == 238 ? Call(238, {2, signal}, 1)
                                  : Call(268, {1000, 2, signal}, 1);
    }
    void Code(std::uint32_t at, std::initializer_list<std::uint32_t> words) {
        for (const auto word : words) { memory.Write32(GuestAddress{at}, word); at += 4; }
    }
};

template <typename Predicate> bool Await(Predicate predicate) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= limit) return false;
        std::this_thread::yield();
    }
    return true;
}
}

TEST_CASE("ARM signal action ABI validates inputs and preserves old disposition") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Action(30, 0x10100, 0x10000000, 0x80000000);
    REQUIRE(f.Call(174, {30, 0, 0x20040, 8}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20040}) == 0x10100);
    CHECK(f.memory.Read32(GuestAddress{0x20044}) == 0x10000000);
    CHECK(f.memory.Read64(GuestAddress{0x2004c}) == 0x80000000);
    CHECK(f.Call(174, {30, 0, 0x20040, 4}) == -22);
    for (auto signal : {9U, 19U}) {
        for (auto number : {67U, 174U}) {
            CHECK(f.Call(number, {signal, 0x20000, 0, 8}) == -22);
            REQUIRE(f.Call(number, {signal, 0, 0x20040, 8}) == 0);
            CHECK(f.memory.Read32(GuestAddress{0x20040}) == 0);
        }
    }
    CHECK(f.Call(67, {30, 0x30000}) == -14);
    CHECK(f.Call(67, {30, 0x20000, 0x30000}) == -14);
    CHECK(f.Call(268, {999, 2, 30}) == -3);
    CHECK(f.Call(268, {1000, 999, 30}) == -3);
    CHECK(f.Send(32) == -38);
    f.lifecycle.RequestExit(2, 0);
    CHECK(f.Send(0) == -3);
}

TEST_CASE("ARM signal action preserves raw flags across legacy and RT replacement and restore") {
    SignalFixture<cpu::InterpreterCpu> f;
    // Linux 3.4 do_sigaction keeps all flag bits but drops SIGKILL and SIGSTOP from the mask.
    constexpr std::uint32_t flags = 0x500000d8U;  // Observed during xHook SIGSEGV registration.
    f.Code(0x20000, {0x10100, 0x40101, flags, 0x4f47504c});
    REQUIRE(f.Call(67, {11, 0x20000}) == 0);

    // Replace through the RT ABI and use its oldact as the restore input.
    f.Code(0x20020, {0x10200, 0x20000005, 0, 0, 0});
    REQUIRE(f.Call(174, {11, 0x20020, 0x20040, 8}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20040}) == 0x10100);
    CHECK(f.memory.Read32(GuestAddress{0x20044}) == flags);
    CHECK(f.memory.Read32(GuestAddress{0x20048}) == 0x4f47504c);
    CHECK(f.memory.Read64(GuestAddress{0x2004c}) == 1);
    REQUIRE(f.Call(174, {11, 0x20040, 0x20060, 8}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20064}) == 0x20000005);
    REQUIRE(f.Call(67, {11, 0, 0x20080}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20080}) == 0x10100);
    CHECK(f.memory.Read32(GuestAddress{0x20084}) == 1);
    CHECK(f.memory.Read32(GuestAddress{0x20088}) == flags);
    CHECK(f.memory.Read32(GuestAddress{0x2008c}) == 0x4f47504c);
}

TEST_CASE("ARM signal one-shot SIGSEGV preserves the action and defers custom restorer faults") {
    SignalFixture<cpu::InterpreterCpu> f;
    constexpr std::uint32_t flags = 0x84000004U;  // SA_RESETHAND | SA_RESTORER | SA_SIGINFO
    constexpr std::uint32_t restorer = 0x4f47504c;
    f.Code(0x20000, {0x10100, 8, flags, restorer});
    REQUIRE(f.Call(67, {11, 0x20000}) == 0);
    f.Code(0x10000, {0xe5901000});  // ldr r1, [r0] with r0 == 0
    f.Code(0x10100, {0xe12fff1e});  // bx lr
    const auto stop = f.cpu.Run(8);
    REQUIRE(runtime::TryDeliverSynchronousCpuSignal(f.cpu, stop, f.dispatcher));
    CHECK(f.cpu.GetState().Register(CoreRegister::pc) == 0x10100);
    CHECK(f.cpu.GetState().Register(CoreRegister::lr) == restorer);
    REQUIRE(f.Call(174, {11, 0, 0x20040, 8}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20040}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20044}) == flags);
    CHECK(f.memory.Read32(GuestAddress{0x20048}) == restorer);
    CHECK(f.memory.Read64(GuestAddress{0x2004c}) == 8);
    const auto returned = f.cpu.Run(8);
    REQUIRE(returned.fault.has_value());
    CHECK(returned.fault->access == memory::AccessType::execute);
    CHECK(returned.fault->address.Value() == restorer);
}

TEST_CASE_TEMPLATE("ARM SIGSEGV retains NOCLDSTOP and unknown flags without changing SIGINFO delivery", Cpu,
                   cpu::InterpreterCpu, cpu::GuestCpu) {
    SignalFixture<Cpu> f;
    bool realtime = false;
    SUBCASE("legacy action") {}
    SUBCASE("RT action") { realtime = true; }
    f.Code(0x10100, {0xe12fff1e}); // bx lr
    constexpr std::uint32_t flags = 0x20000005U;  // Unknown bit | SA_SIGINFO | SA_NOCLDSTOP.
    if (realtime) {
        f.memory.Write32(GuestAddress{0x20000}, 0x10100);
        f.memory.Write32(GuestAddress{0x20004}, flags);
        f.memory.Write32(GuestAddress{0x20008}, 0);
        f.memory.Write64(GuestAddress{0x2000c}, 0);
        REQUIRE(f.Call(174, {11, 0x20000, 0, 8}) == 0);
    } else {
        f.Action(11, 0x10100, flags);
    }
    REQUIRE(f.Call(67, {11, 0, 0x20040}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20040}) == 0x10100);
    CHECK(f.memory.Read32(GuestAddress{0x20048}) == flags);
    REQUIRE(f.Call(174, {11, 0, 0x20060, 8}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20064}) == flags);
    // A failed replacement must leave the accepted disposition intact.
    CHECK(f.Call(realtime ? 174U : 67U, {11, 0x30000, 0, 8}) == -14);
    REQUIRE(f.Call(67, {11, 0, 0x20040}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20048}) == flags);
    const auto initial = f.cpu.GetState();
    REQUIRE(f.Send(11) == 0);
    f.dispatcher.signal_binding->runtime->Deliver(f.cpu);
    CHECK(f.cpu.GetState().Register(CoreRegister::pc) == 0x10100);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 11);
    const GuestAddress info{f.cpu.GetState().Register(CoreRegister::r1)};
    CHECK(f.memory.Read32(info) == 11);
    const auto stopped = f.cpu.Run(30);
    REQUIRE(stopped.reason == cpu::RunStopReason::supervisor_call);
    CHECK(f.cpu.GetState().Register(CoreRegister::r7) == 173);
    REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, stopped, f.dispatcher) != runtime::SupervisorCallProgress::not_handled);
    CHECK(f.cpu.GetState() == initial);
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
}

TEST_CASE_TEMPLATE("ARM signal handlers restore core Thumb VFP and mask state", Cpu, cpu::InterpreterCpu,
                   cpu::GuestCpu) {
    std::uint32_t send_number = 268;
    SUBCASE("tkill") { send_number = 238; }
    SUBCASE("tgkill") {}
    for (const auto flags : {0U, 4U}) {
        SignalFixture<Cpu> f;
        f.send_number = send_number;
        f.Code(0x10100, {0xe3a00063, 0xe12fff1e}); // mov r0,#99; bx lr
        f.Action(30, 0x10100, flags);
        auto initial = f.cpu.GetState();
        initial.SetState(cpu::ExecutionState::thumb);
        initial.SetRegister(CoreRegister::r0, 42);
        initial.SetRegister(CoreRegister::lr, 0x10801);
        initial.SetCpsr(initial.Cpsr() | 0xa0000000);
        initial.SetFpscr(0x00c00000);
        initial.SetFpexc(0x40000000);
        for (std::uint8_t i = 0; i < 64; ++i) initial.SetExtendedRegister(i, 0x12340000U + i);
        f.cpu.SetState(initial);
        REQUIRE(f.Send(30) == 0);
        f.dispatcher.signal_binding->runtime->Deliver(f.cpu);
        CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 30);
        if (flags) {
            const GuestAddress info{f.cpu.GetState().Register(CoreRegister::r1)};
            CHECK(f.memory.Read32(info) == 30);
            CHECK(f.memory.Read32(info.Add(8)) == 0xfffffffaU);
            const GuestAddress context{f.cpu.GetState().Register(CoreRegister::r2)};
            CHECK(f.memory.Read32(context.Add(32)) == 42);
        }
        const auto stop = f.cpu.Run(30);
        REQUIRE(stop.reason == cpu::RunStopReason::supervisor_call);
        CHECK(f.cpu.GetState().Register(CoreRegister::r7) == (flags ? 173 : 119));
        REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, stop, f.dispatcher) != runtime::SupervisorCallProgress::not_handled);
        CHECK(f.cpu.GetState() == initial);
        CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
    }
}

TEST_CASE_TEMPLATE("BND-57 synchronous SIGILL signal handler resumes an A32 or Thumb guest call", Cpu,
                   cpu::InterpreterCpu, cpu::GuestCpu) {
    SignalFixture<Cpu> f;
    constexpr GuestAddress stack_top{0x24000}, return_trap{0x100f0}, report{0x20080};
    f.Code(return_trap.Value(), {0xef000001});
    f.Code(0x10040, {0xe3a070ae, 0xef000000, 0xe12fff1e});  // mov r7,#174; svc #0; bx lr
    f.Code(0x20000, {0x10100, 4, 0, 0, 0});                 // rt_sigaction with SA_SIGINFO
    f.Code(0x10100, {
                        0xe3a03802,
                        0xe2833080,  // r3 = report
                        0xe5830000,  // handler signo
                        0xe5910000,
                        0xe5830004,  // si_signo
                        0xe5910004,
                        0xe5830008,  // si_errno
                        0xe5910008,
                        0xe583000c,  // si_code
                        0xe591000c,
                        0xe5830010,  // si_addr
                        0xe5920060,
                        0xe5830014,  // ucontext CPSR
                        0xe592005c,
                        0xe5830018,  // ucontext PC
                        0xe2800004,
                        0xe582005c,  // advance saved PC by one instruction
                        0xe12fff1e,  // bx lr
                    });
    const auto install = runtime::InvokeA32GuestCall(
        f.cpu, f.dispatcher, f.lifecycle, f.memory,
        {.target = GuestAddress{0x10040}, .registers = {4, 0x20000, 0, 8}, .stack_words = {}, .thread_id = 2},
        stack_top, return_trap, 128);
    REQUIRE(install.return_value == 0);

    bool thumb = false;
    SUBCASE("A32") {
        f.Code(0x10000, {0xec510f1e, 0xe3a02007, 0xe5832000, 0xe12fff1e});
    }
    SUBCASE("Thumb-2") {
        thumb = true;
        f.Code(0x10000, {0x0f1eec51, 0x601a2207, 0xbf004770});  // MRRC; movs r2,#7; str r2,[r3]; bx lr
    }
    const auto result = runtime::InvokeA32GuestCall(f.cpu, f.dispatcher, f.lifecycle, f.memory,
                                                    {.target = GuestAddress{0x10000U | static_cast<unsigned>(thumb)},
                                                     .registers = {0x13579bdf, 0xfedcba98, 0, 0x200a0},
                                                     .stack_words = {},
                                                     .thread_id = 2},
                                                    stack_top, return_trap, 128);
    CHECK(f.memory.Read32(report) == 4);
    CHECK(f.memory.Read32(report.Add(4)) == 4);
    CHECK(f.memory.Read32(report.Add(8)) == 0);
    CHECK(f.memory.Read32(report.Add(12)) == 1);
    CHECK(f.memory.Read32(report.Add(16)) == 0x10000);
    CHECK((f.memory.Read32(report.Add(20)) & 0x20) == (thumb ? 0x20 : 0));
    CHECK(f.memory.Read32(report.Add(24)) == 0x10000);
    CHECK(f.memory.Read32(GuestAddress{0x200a0}) == 7);
    CHECK(result.return_value == 0x13579bdf);
    CHECK(result.return_value_high == 0xfedcba98);
}

TEST_CASE_TEMPLATE("synchronous SIGSEGV reports a precise data fault and resumes guest code", Cpu, cpu::InterpreterCpu,
                   cpu::GuestCpu) {
    SignalFixture<Cpu> f;
    constexpr GuestAddress stack_top{0x24000}, return_trap{0x100f0}, report{0x20080};
    f.Code(return_trap.Value(), {0xef000001});
    f.Code(0x10040, {0xe3a070ae, 0xef000000, 0xe12fff1e});  // mov r7,#174; svc #0; bx lr
    f.Code(0x20000, {0x10100, 4, 0, 0, 0});                 // rt_sigaction with SA_SIGINFO
    f.Code(0x10100, {
                        0xe3a03802,
                        0xe2833080,  // r3 = report
                        0xe5830000,  // handler signo
                        0xe5910008,
                        0xe5830004,  // si_code
                        0xe591000c,
                        0xe5830008,  // si_addr
                        0xe5920018,
                        0xe583000c,  // ucontext error_code
                        0xe5920064,
                        0xe5830010,  // ucontext fault_address
                        0xe5920030,
                        0xe5830014,  // ucontext r4, written before the fault
                        0xe592005c,
                        0xe5830018,  // ucontext PC
                        0xe2800004,
                        0xe582005c,  // advance saved PC by one instruction
                        0xe12fff1e,  // bx lr
                    });
    const auto install = runtime::InvokeA32GuestCall(
        f.cpu, f.dispatcher, f.lifecycle, f.memory,
        {.target = GuestAddress{0x10040}, .registers = {11, 0x20000, 0, 8}, .stack_words = {}, .thread_id = 2},
        stack_top, return_trap, 128);
    REQUIRE(install.return_value == 0);

    std::uint32_t target = 0x1c, code = 1, error = 0x7;
    SUBCASE("null read") {
        // A dead result still faults: r5 is overwritten before any use.
        f.Code(0x10000, {0xe3a04005, 0xe595501c, 0xe3a05009, 0xe5835000, 0xe12fff1e});
    }
    SUBCASE("optimized read-only code") {
        f.Code(0x10000, {0xe3a04005, 0xe595501c, 0xe3a04009, 0xe5834000, 0xe12fff1e});
        f.memory.Protect({GuestAddress{0x10000}, 0x1000},
                         memory::PageProtection::read | memory::PageProtection::execute);
    }
    SUBCASE("null write") {
        error = 0x807;
        f.Code(0x10000, {0xe3a04005, 0xe585401c, 0xe3a05009, 0xe5835000, 0xe12fff1e});
    }
    SUBCASE("write to a read-only page") {
        f.memory.Map({GuestAddress{0x30000}, 0x1000}, memory::PageProtection::read);
        target = 0x3001c;
        code = 2;
        error = 0x80f;
        f.Code(0x10000, {0xe3a04005, 0xe585401c, 0xe3a05009, 0xe5835000, 0xe12fff1e});
    }
    auto state = f.cpu.GetState();
    state.SetRegister(CoreRegister::r4, 1);
    state.SetRegister(CoreRegister::r5, target - 0x1cU);
    f.cpu.SetState(state);
    const auto result = runtime::InvokeA32GuestCall(f.cpu, f.dispatcher, f.lifecycle, f.memory,
                                                    {.target = GuestAddress{0x10000},
                                                     .registers = {0x13579bdf, 0xfedcba98, 0, 0x200c0},
                                                     .stack_words = {},
                                                     .thread_id = 2},
                                                    stack_top, return_trap, 128);
    CHECK(f.memory.Read32(report) == 11);
    CHECK(f.memory.Read32(report.Add(4)) == code);
    CHECK(f.memory.Read32(report.Add(8)) == target);
    CHECK(f.memory.Read32(report.Add(12)) == error);
    CHECK(f.memory.Read32(report.Add(16)) == target);
    CHECK(f.memory.Read32(report.Add(20)) == 5);
    CHECK(f.memory.Read32(report.Add(24)) == 0x10004);
    CHECK(f.memory.Read32(GuestAddress{0x200c0}) == 9);
    CHECK(result.return_value == 0x13579bdf);
}

TEST_CASE("SIGSEGV siglongjmp can abandon 40 frames and still nest and sigreturn") {
    base::Logger logger;
    SignalFixture<cpu::InterpreterCpu> f;
    f.dispatcher.signal_binding->logger = &logger;
    auto& signals = *f.dispatcher.signal_binding->runtime;
    bool alternate = false;
    SUBCASE("ordinary stack") {}
    SUBCASE("alternate stack") {
        alternate = true;
        f.Code(0x20020, {0x21000, 0, 0x1000});
        REQUIRE(f.Call(186, {0x20020}) == 0);
    }
    f.Action(11, 0x10100, 0x08000004U);
    f.Action(10, 0x10200);
    f.Code(0x10000, {0xe5901000});  // ldr r1,[r0]
    f.Code(0x10100, {0xe12fff1e});
    f.Code(0x10200, {0xe12fff1e});
    const auto initial = f.cpu.GetState();
    for (int i = 0; i < 41; ++i) {
        const auto stop = f.cpu.Run(8);
        REQUIRE(runtime::TryDeliverSynchronousCpuSignal(f.cpu, stop, f.dispatcher));
        CHECK(f.cpu.GetState().Register(CoreRegister::sp) == (alternate ? 0x22000U : 0x24000U) - 880U);
        if (i == 40) break;
        // siglongjmp restores the saved mask, SP and continuation without sigreturn.
        signals.SetMask(2, 0);
        f.cpu.SetState(initial);
    }
    CHECK(logger.Snapshot({}, "runtime.signal").size() == 10);  // 1..8, 16, 32
    const auto outer = f.cpu.GetState();
    REQUIRE(f.Send(10) == 0);
    signals.Deliver(f.cpu);
    CHECK(f.cpu.GetState().Register(CoreRegister::sp) == outer.Register(CoreRegister::sp) - 752U);
    for (const auto& expected : {outer, initial}) {
        const auto stop = f.cpu.Run(16);
        REQUIRE(stop.reason == cpu::RunStopReason::supervisor_call);
        REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, stop, f.dispatcher) !=
                runtime::SupervisorCallProgress::not_handled);
        CHECK(f.cpu.GetState() == expected);
    }
    CHECK(signals.Mask(2) == 0);
    signals.Retire(2);
    const auto last = signals.LastSynchronousSignal(2);
    REQUIRE(last.has_value());
    CHECK(last->returned);
}

TEST_CASE("signal stack overflow and invalid sigreturn frames fail explicitly") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Action(10, 0x10100, 4);
    REQUIRE(f.Send(10) == 0);
    auto& signals = *f.dispatcher.signal_binding->runtime;
    SUBCASE("unwritable stack") {
        f.memory.Protect({GuestAddress{0x23000}, 0x1000}, memory::PageProtection::read);
        CHECK_THROWS_WITH_AS(signals.Deliver(f.cpu),
                             "guest signal stack overflow signal=10 thread=2 stack=0x00023c90 sp=0x00024000",
                             runtime::SyscallError);
        return;
    }
    signals.Deliver(f.cpu);
    runtime::A32SyscallFrame frame;
    frame.number = 173;
    frame.thread_id = 2;
    frame.cpu_state = f.cpu.GetState();
    const auto sp = frame.cpu_state->Register(CoreRegister::sp);
    SUBCASE("misaligned SP") {
        frame.cpu_state->SetRegister(CoreRegister::sp, sp + 4);
        CHECK_THROWS_WITH_AS(static_cast<void>(f.dispatcher.Dispatch(frame)), "sigreturn unaligned stack",
                             runtime::SyscallError);
    }
    SUBCASE("invalid VFP magic") {
        f.memory.Write32(GuestAddress{sp + 128 + 232}, 0);
        CHECK_THROWS_WITH_AS(static_cast<void>(f.dispatcher.Dispatch(frame)), "sigreturn invalid VFP context",
                             runtime::SyscallError);
    }
    SUBCASE("relocated guest frame and current TLS") {
        std::array<std::byte, 880> bytes{};
        f.memory.Read(GuestAddress{sp}, bytes);
        f.memory.Write(GuestAddress{0x22000}, bytes);
        frame.cpu_state->SetRegister(CoreRegister::sp, 0x22000);
        frame.cpu_state->SetThreadPointer(GuestAddress{0x21000});
        const auto result = f.dispatcher.DispatchOutcome(frame);
        REQUIRE(result.restored_state.has_value());
        CHECK(result.restored_state->ThreadPointer() == GuestAddress{0x21000});
        CHECK(result.restored_state->Register(CoreRegister::sp) == 0x24000);
    }
}

TEST_CASE("data faults without a deliverable SIGSEGV keep the original CPU stop") {
    SignalFixture<cpu::GuestCpu> f;
    f.Code(0x10100, {0xe12fff1e});
    SUBCASE("default disposition") {}
    SUBCASE("blocked SIGSEGV") {
        f.Action(11, 0x10100);
        f.memory.Write64(GuestAddress{0x20020}, 1U << (11 - 1));
        REQUIRE(f.Call(175, {0, 0x20020, 0, 8}) == 0);
    }
    SUBCASE("instruction fetch") {
        f.Action(11, 0x10100);
        f.Code(0x10000, {0xe3a04005, 0xe12fff15});  // bx r5 to address zero
    }
    if (f.memory.Read32(GuestAddress{0x10000}) == 0) f.Code(0x10000, {0xe3a04005, 0xe595501c});
    const auto pc = f.cpu.GetState().Register(CoreRegister::pc);
    const auto result = runtime::RunAndroidArmGuestThread(f.cpu, f.dispatcher, f.lifecycle, f.bus, f.futex, 32);
    CHECK(result.reason == runtime::GuestThreadRunStop::cpu_stop);
    CHECK(result.cpu_stop.reason == cpu::RunStopReason::memory_fault);
    REQUIRE(result.cpu_stop.fault.has_value());
    if (result.cpu_stop.fault->access != memory::AccessType::execute) CHECK(result.cpu_stop.pc.Value() == pc + 4U);
}

TEST_CASE_TEMPLATE("BND-57 ineligible synchronous signals preserve the original CPU stop", Cpu, cpu::InterpreterCpu,
                   cpu::GuestCpu) {
    SignalFixture<Cpu> f;
    std::uint32_t instruction = 0xec510f1e;
    SUBCASE("default disposition") {}
    SUBCASE("ignored disposition") {
        f.Action(4, 1);
    }
    SUBCASE("blocked SIGILL") {
        f.Action(4, 0x10100);
        f.memory.Write64(GuestAddress{0x20020}, 1U << (4 - 1));
        REQUIRE(f.Call(175, {0, 0x20020, 0, 8}) == 0);
    }
    SUBCASE("TPIDRURW write") {
        f.Action(4, 0x10100);
        instruction = 0xee0d0f50;
    }
    SUBCASE("CP14 access") {
        f.Action(4, 0x10100);
        instruction = 0xee100e10;
    }
    f.Code(0x10000, {instruction});
    f.Code(0x10100, {0xe3a00063, 0xe12fff1e});  // mov r0,#99; bx lr
    const auto result = runtime::RunAndroidArmGuestThread(f.cpu, f.dispatcher, f.lifecycle, f.bus, f.futex, 32);
    CHECK(result.reason == runtime::GuestThreadRunStop::cpu_stop);
    CHECK(result.cpu_stop.reason == cpu::RunStopReason::unsupported_instruction);
    CHECK(result.cpu_stop.pc == GuestAddress{0x10000});
    CHECK(result.cpu_stop.instruction == instruction);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 0);
    CHECK(f.lifecycle.State(2).status == runtime::GuestThreadStatus::running);
}

TEST_CASE("BND-57 interpreter does not deliver SIGILL for an unsupported non-coprocessor instruction") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Code(0x10000, {0xe16f0f10});  // clz r0,r0
    f.Code(0x10100, {0xe12fff1e});
    f.Action(4, 0x10100);
    const auto result = runtime::RunAndroidArmGuestThread(f.cpu, f.dispatcher, f.lifecycle, f.bus, f.futex, 32);
    CHECK(result.reason == runtime::GuestThreadRunStop::cpu_stop);
    CHECK(result.cpu_stop.reason == cpu::RunStopReason::unsupported_instruction);
    CHECK(result.cpu_stop.pc == GuestAddress{0x10000});
    CHECK(result.cpu_stop.instruction == 0xe16f0f10);
}

TEST_CASE("BND-57 sigreturn retries an undefined Thumb instruction with its original IT state") {
    SignalFixture<cpu::GuestCpu> f;
    f.Code(0x10000, {0xde00bf08});              // it eq; udf #0
    f.Code(0x10100, {0xe5832000, 0xe12fff1e});  // str r2,[r3]; bx lr
    f.Action(4, 0x10100, 0x80000004);           // SA_RESETHAND | SA_SIGINFO
    auto state = f.cpu.GetState();
    state.SetState(cpu::ExecutionState::thumb);
    state.SetCpsr(state.Cpsr() | (1U << 30U));  // Z
    state.SetRegister(CoreRegister::r3, 0x20080);
    f.cpu.SetState(state);

    const auto result = runtime::RunAndroidArmGuestThread(f.cpu, f.dispatcher, f.lifecycle, f.bus, f.futex, 128);
    CHECK(result.reason == runtime::GuestThreadRunStop::cpu_stop);
    CHECK(result.cpu_stop.reason == cpu::RunStopReason::undefined_instruction);
    CHECK(result.cpu_stop.pc == GuestAddress{0x10002});
    const GuestAddress context{f.memory.Read32(GuestAddress{0x20080})};
    REQUIRE_FALSE(context.IsNull());
    CHECK(f.memory.Read32(context.Add(92)) == 0x10002);
    CHECK((f.memory.Read32(context.Add(96)) & 0x0600fc20U) == 0x820);
    CHECK(f.cpu.GetState().Cpsr() == f.memory.Read32(context.Add(96)));
}

TEST_CASE("ARM signal pending coalesces inherits mask and retires thread state") {
    SignalFixture<cpu::InterpreterCpu> f;
    SUBCASE("tkill") { f.send_number = 238; }
    SUBCASE("tgkill") {}
    f.Action(30, 0x10100);
    f.memory.Write32(GuestAddress{0x20080}, 1U << 29);
    REQUIRE(f.Call(126, {2, 0x20080}) == 0);
    auto& runtime = *f.dispatcher.signal_binding->runtime;
    int sent = 0;
    // The observer may query signal state: it runs outside the state lock.
    runtime.SetSendObserver([&] { sent += runtime.AnyPending() ? 1 : 0; });
    CHECK_FALSE(runtime.AnyPending());
    REQUIRE(f.Send(30) == 0);
    REQUIRE(f.Send(30) == 0);
    CHECK(sent == 2);
    CHECK(runtime.AnyPending());
    CHECK_FALSE(runtime.Deliverable(2));  // blocked
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
    REQUIRE(f.Call(73, {0x20084}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20084}) == (1U << 29));
    f.dispatcher.signal_binding->runtime->Inherit(2, 3);
    REQUIRE(f.Call(126, {0, 0, 0x20084}, 3) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20084}) == (1U << 29));
    REQUIRE(f.Call(73, {0x20084}, 3) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20084}) == 0);
    REQUIRE(f.Call(126, {1, 0x20080}) == 0);
    CHECK(f.dispatcher.signal_binding->runtime->Pending(2));
    CHECK(runtime.Deliverable(2));
    CHECK_FALSE(runtime.Deliverable(3));
    runtime.Deliver(f.cpu);
    CHECK_FALSE(runtime.AnyPending());
    CHECK_FALSE(runtime.Deliverable(2));
    runtime.SetSendObserver({});
    REQUIRE(f.Send(30) == 0);
    CHECK(sent == 2);
    CHECK(runtime.AnyPending());
    f.dispatcher.signal_binding->runtime->Retire(2);
    CHECK_FALSE(runtime.AnyPending());
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
}

TEST_CASE_TEMPLATE("ARM signals suspend and resume a real blocked guest thread", Cpu, cpu::InterpreterCpu,
                   cpu::GuestCpu) {
    SignalFixture<Cpu> f;
    SUBCASE("tkill") { f.send_number = 238; }
    SUBCASE("tgkill") {}
    f.Code(0x10000, {0xef000000, 0xef000001}); // futex wait, call return
    f.Code(0x10100, {
        0xe59f301c, // ldr r3,[pc,#28] -> marker
        0xe3a00001, 0xe5830000, // marker=1
        0xe3a07048, // r7=sigsuspend
        0xe59f2010, // ldr r2,[pc,#16] -> temporary mask
        0xef000000,
        0xe3a00002, 0xe5830000, 0xe12fff1e,
        0x20090, 0xff7fffff // permit SIGXCPU (24)
    });
    f.Code(0x10200, {0xe12fff1e});
    f.Action(30, 0x10100, 0x10000000, 0xffffffff);
    f.Action(24, 0x10200);
    f.memory.Write32(GuestAddress{0x20080}, 44);
    auto state = f.cpu.GetState(); state.SetRegister(CoreRegister::r7, 240); f.cpu.SetState(state);
    auto worker = std::async(std::launch::async, [&] {
        runtime::A32GuestCallFrame call;
        call.target = GuestAddress{0x10000}; call.registers = {0x20080, 128, 44, 0};
        return runtime::InvokeA32GuestCall(f.cpu, f.dispatcher, f.lifecycle, f.memory,
            call, GuestAddress{0x24000}, GuestAddress{0x10004}, 1000000);
    });
    const auto waiting = Await([&] { return f.futex.WaiterCount(GuestAddress{0x20080}) == 1; });
    CHECK(waiting);
    CHECK(f.Send(30) == 0);
    const auto suspended = Await([&] { return f.memory.Read32(GuestAddress{0x20090}) == 1; });
    CHECK(suspended);
    CHECK(f.Send(24) == 0);
    const auto resumed = Await([&] { return f.memory.Read32(GuestAddress{0x20090}) == 2 && f.futex.WaiterCount(GuestAddress{0x20080}) == 1; });
    CHECK(resumed);
    if (resumed) CHECK(f.futex.Wake(GuestAddress{0x20080}, 1) == 1);
    if (!waiting || !suspended || !resumed) {
        f.lifecycle.RequestExitGroup(1, 1);
        static_cast<void>(f.futex.InterruptAll());
    }
    REQUIRE(worker.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(worker.get().return_value == 0);
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
}

TEST_CASE("ARM signal alternate stack nesting and guest context edits are honored") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Code(0x10100, {0xe12fff1e});
    f.Action(30, 0x10100, 0x48000004); // INFO | ONSTACK | NODEFER
    f.memory.Write32(GuestAddress{0x20080}, 0x21000);
    f.memory.Write32(GuestAddress{0x20084}, 0);
    f.memory.Write32(GuestAddress{0x20088}, 4096);
    REQUIRE(f.Call(186, {0x20080}) == 0);
    REQUIRE(f.Send(30) == 0);
    f.dispatcher.signal_binding->runtime->Deliver(f.cpu);
    const auto first = f.cpu.GetState();
    CHECK(first.Register(CoreRegister::sp) >= 0x21000);
    CHECK(first.Register(CoreRegister::sp) < 0x22000);
    runtime::A32SyscallFrame alt;
    alt.number = 186; alt.thread_id = 2; alt.arguments = {0, 0x200a0}; alt.cpu_state = first;
    CHECK(f.dispatcher.Dispatch(alt) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x200a4}) == 1);
    alt.arguments[0] = 0x20080;
    CHECK(f.dispatcher.Dispatch(alt) == -1);
    REQUIRE(f.Send(30) == 0);
    f.dispatcher.signal_binding->runtime->Deliver(f.cpu);
    CHECK(f.cpu.GetState().Register(CoreRegister::sp) < first.Register(CoreRegister::sp));
    // The restored outer SP is still on the alternate stack. Disabling it must be ignored.
    const GuestAddress nested{f.cpu.GetState().Register(CoreRegister::r2)};
    CHECK(f.memory.Read32(nested.Add(12)) == 1);
    f.memory.Write32(nested.Add(12), 2);
    auto stopped = f.cpu.Run(20);
    REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, stopped, f.dispatcher) != runtime::SupervisorCallProgress::not_handled);
    CHECK(f.cpu.GetState() == first);
    // SA_SIGINFO consumers may intentionally edit the saved machine context.
    const GuestAddress context{first.Register(CoreRegister::r2)};
    f.memory.Write32(context.Add(12), 3);  // EINVAL from uc_stack must not prevent rt_sigreturn.
    f.memory.Write32(context.Add(32), 88);
    f.memory.Write32(context.Add(240), 0x76543210);
    stopped = f.cpu.Run(20);
    REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, stopped, f.dispatcher) != runtime::SupervisorCallProgress::not_handled);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 88);
    CHECK(f.cpu.GetState().ExtendedRegisters()[0] == 0x76543210);
    CHECK(f.cpu.GetState().Register(CoreRegister::sp) == 0x24000);
    REQUIRE(f.Call(186, {0, 0x200a0}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x200a0}) == 0x21000);
    CHECK(f.memory.Read32(GuestAddress{0x200a4}) == 0);
}

TEST_CASE("ARM signal nonrestart wait returns EINTR and default abort cancels waiters") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Code(0x10000, {0xef000000, 0xef000001});
    f.Code(0x10100, {0xe12fff1e});
    f.Action(30, 0x10100);
    f.memory.Write32(GuestAddress{0x20080}, 44);
    auto state = f.cpu.GetState(); state.SetRegister(CoreRegister::r7, 240); f.cpu.SetState(state);
    auto worker = std::async(std::launch::async, [&] {
        runtime::A32GuestCallFrame call;
        call.target = GuestAddress{0x10000}; call.registers = {0x20080, 128, 44, 0};
        return runtime::InvokeA32GuestCall(f.cpu, f.dispatcher, f.lifecycle, f.memory,
            call, GuestAddress{0x24000}, GuestAddress{0x10004}, 100000);
    });
    CHECK(Await([&] { return f.futex.WaiterCount(GuestAddress{0x20080}) == 1; }));
    CHECK(f.Send(30) == 0);
    const bool finished = worker.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!finished) { f.lifecycle.RequestExitGroup(1, 1); static_cast<void>(f.futex.InterruptAll()); }
    REQUIRE(finished);
    CHECK(worker.get().return_value == 0xfffffffcU);
    auto blocked = std::async(std::launch::async, [&] { return f.Call(240, {0x20080, 128, 44, 0}); });
    CHECK(Await([&] { return f.futex.WaiterCount(GuestAddress{0x20080}) == 1; }));
    CHECK(f.Send(6) == 0);
    const bool cancelled = blocked.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!cancelled) static_cast<void>(f.futex.InterruptAll());
    CHECK(cancelled);
    CHECK(blocked.get() == -4);
    CHECK(f.lifecycle.State(2).exit_code == 134);
}

TEST_CASE("ARM signal rt suspend restores old mask and cancels on shutdown") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Code(0x10100, {0xe12fff1e});
    f.Action(24, 0x10100);
    f.memory.Write64(GuestAddress{0x20080}, 1U << 23);
    REQUIRE(f.Call(175, {2, 0x20080, 0, 8}) == 0);
    REQUIRE(f.Send(24) == 0);
    f.memory.Write64(GuestAddress{0x20088}, 0);
    CHECK(f.Call(179, {0x20088, 4}) == -22);
    CHECK(f.Call(179, {0x20088, 8}) == -4);
    f.dispatcher.signal_binding->runtime->Deliver(f.cpu);
    auto stopped = f.cpu.Run(20);
    REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, stopped, f.dispatcher) != runtime::SupervisorCallProgress::not_handled);
    REQUIRE(f.Call(175, {0, 0, 0x20088, 8}) == 0);
    CHECK(f.memory.Read64(GuestAddress{0x20088}) == (1U << 23));
    auto waiting = std::async(std::launch::async, [&] { return f.Call(72, {0, 0, 0xffffffff}); });
    f.lifecycle.RequestExit(2, 0);
    REQUIRE(waiting.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(waiting.get() == -4);
}

TEST_CASE("ARM tkill validates target and signal without treating arguments as tgkill") {
    SignalFixture<cpu::GuestCpu> f;
    CHECK(f.Call(238, {2, 0, 999}, 1) == 0);
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
    CHECK(f.Call(238, {0, 0}, 1) == -3);
    CHECK(f.Call(238, {999, 0}, 1) == -3);
    CHECK(f.Call(238, {0xffffffffU, 0}, 1) == -3);
    CHECK(f.Call(238, {2, 65}, 1) == -22);
    CHECK(f.Call(238, {2, 0xffffffffU}, 1) == -22);
    CHECK(f.Call(238, {2, 32}, 1) == -38);
    CHECK(f.Call(268, {999, 2, 0}, 1) == -3);
    f.Action(30, 1); // Explicit SIG_IGN, no pending handler.
    CHECK(f.Call(238, {2, 30}, 1) == 0);
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
    f.lifecycle.RequestExit(2, 0);
    CHECK(f.Call(238, {2, 0}, 1) == -3);
    CHECK(f.Call(238, {2, 30}, 1) == -3);
}

TEST_CASE("ARM nanosleep pending signals return checked remainder without consuming delivery") {
    SignalFixture<cpu::InterpreterCpu> f;
    f.Action(30, 0x10100, 0x10000000); // SA_RESTART does not restart nanosleep.
    REQUIRE(f.Send(30) == 0);
    f.memory.Write32(GuestAddress{0x20080}, 2);
    f.memory.Write32(GuestAddress{0x20084}, 123);
    f.memory.Write64(GuestAddress{0x20088}, UINT64_MAX);
    runtime::A32SyscallFrame call;
    call.number = 162; call.thread_id = 2; call.arguments = {0x20080, 0x20088};
    auto result = f.dispatcher.DispatchOutcome(call);
    CHECK(result.return_value == -4);
    CHECK(result.progress == runtime::SupervisorCallProgress::handled_idle);
    CHECK(f.memory.Read32(GuestAddress{0x20088}) == 2);
    CHECK(f.memory.Read32(GuestAddress{0x2008c}) == 123);
    CHECK(f.dispatcher.signal_binding->runtime->Pending(2));
    call.arguments[1] = 0;
    CHECK(f.dispatcher.Dispatch(call) == -4);
    call.arguments[1] = 0x30000;
    CHECK(f.dispatcher.Dispatch(call) == -14);
    call.arguments[1] = 0x20080; // Request/remainder may alias.
    CHECK(f.dispatcher.Dispatch(call) == -4);
    CHECK(f.memory.Read32(GuestAddress{0x20080}) == 2);
    CHECK(f.memory.Read32(GuestAddress{0x20084}) == 123);
    f.memory.Write32(GuestAddress{0x20084}, 1'000'000'000);
    CHECK(f.dispatcher.Dispatch(call) == -22);
    call.arguments[0] = 0x30000;
    CHECK(f.dispatcher.Dispatch(call) == -14);
    call.arguments[0] = 0x20080;
    f.memory.Write64(GuestAddress{0x20080}, 0);
    f.memory.Write64(GuestAddress{0x20088}, UINT64_MAX);
    call.arguments[1] = 0x20088;
    result = f.dispatcher.DispatchOutcome(call);
    CHECK(result.return_value == 0);
    CHECK(result.progress == runtime::SupervisorCallProgress::handled_idle);
    CHECK(f.memory.Read64(GuestAddress{0x20088}) == UINT64_MAX);
    CHECK(f.dispatcher.signal_binding->runtime->Pending(2));
}

TEST_CASE_TEMPLATE("ARM nanosleep delivers suspend and resume handlers without SA_RESTART", Cpu, cpu::InterpreterCpu,
                   cpu::GuestCpu) {
    std::promise<void> admitted;
    auto entered = admitted.get_future();
    SignalFixture<Cpu> f{[&](std::uint64_t, std::chrono::nanoseconds) { admitted.set_value(); }};
    SUBCASE("tkill") { f.send_number = 238; }
    SUBCASE("tgkill") {}
    f.Code(0x10000, {0xef000000, 0xef000001});
    f.Code(0x10100, {
        0xe59f301c, 0xe3a00001, 0xe5830000, // marker=1
        0xe3a07048, 0xe59f2010, 0xef000000, // sigsuspend permitting signal 24
        0xe3a00002, 0xe5830000, 0xe12fff1e,
        0x20090, 0xff7fffff
    });
    f.Code(0x10200, {0xe12fff1e});
    f.Action(30, 0x10100, 0x10000000, 0xffffffff);
    f.Action(24, 0x10200);
    f.memory.Write32(GuestAddress{0x20080}, 2); // Bounded failure even with the old sleep_for.
    f.memory.Write32(GuestAddress{0x20084}, 0);
    auto state = f.cpu.GetState(); state.SetRegister(CoreRegister::r7, 162); f.cpu.SetState(state);
    auto worker = std::async(std::launch::async, [&] {
        runtime::A32GuestCallFrame call;
        call.target = GuestAddress{0x10000}; call.registers = {0x20080, 0x20088, 0, 0};
        return runtime::InvokeA32GuestCall(f.cpu, f.dispatcher, f.lifecycle, f.memory,
            call, GuestAddress{0x24000}, GuestAddress{0x10004}, 1000000);
    });
    CHECK(entered.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    CHECK(worker.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    CHECK(f.Send(30) == 0);
    const auto suspended = Await([&] { return f.memory.Read32(GuestAddress{0x20090}) == 1; });
    CHECK(suspended);
    const auto left = static_cast<std::uint64_t>(f.memory.Read32(GuestAddress{0x20088})) * 1'000'000'000 +
                      f.memory.Read32(GuestAddress{0x2008c});
    CHECK(left > 0);
    CHECK(left < 2'000'000'000);
    CHECK(f.memory.Read32(GuestAddress{0x2008c}) < 1'000'000'000);
    CHECK(f.Send(24) == 0);
    const bool finished = worker.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready;
    if (!suspended || !finished) f.lifecycle.RequestExitGroup(1, 1);
    REQUIRE(finished);
    CHECK(worker.get().return_value == 0xfffffffcU);
    CHECK(f.memory.Read32(GuestAddress{0x20090}) == 2);
    CHECK_FALSE(f.dispatcher.signal_binding->runtime->Pending(2));
}

TEST_CASE("ARM nanosleep preserves successful waits for masked and ignored signals") {
    SignalFixture<cpu::InterpreterCpu> f;
    SUBCASE("masked") {
        f.Action(30, 0x10100);
        f.memory.Write32(GuestAddress{0x20090}, 1U << 29);
        REQUIRE(f.Call(126, {2, 0x20090}) == 0);
        REQUIRE(f.Send(30) == 0);
    }
    SUBCASE("SIG_IGN") { f.Action(30, 1); REQUIRE(f.Send(30) == 0); }
    SUBCASE("default ignored") { REQUIRE(f.Send(28) == 0); }
    f.memory.Write32(GuestAddress{0x20080}, 0);
    f.memory.Write32(GuestAddress{0x20084}, 20'000'000);
    f.memory.Write64(GuestAddress{0x20088}, UINT64_MAX);
    runtime::A32SyscallFrame call;
    call.number = 162; call.thread_id = 2; call.arguments = {0x20080, 0x20088};
    const auto start = hal::Clock::SteadyTimestampNs();
    const auto result = f.dispatcher.DispatchOutcome(call);
    CHECK(hal::Clock::SteadyTimestampNs() - start >= 20'000'000);
    CHECK(result.return_value == 0);
    CHECK(result.progress == runtime::SupervisorCallProgress::handled_advanced);
    CHECK(f.memory.Read64(GuestAddress{0x20088}) == UINT64_MAX);
    call.arguments[1] = 0x30000; // Remainder is unused on success.
    CHECK(f.dispatcher.Dispatch(call) == 0);
}

TEST_CASE("ARM nanosleep is cancelled promptly by lifecycle exit") {
    std::promise<void> admitted;
    auto entered = admitted.get_future();
    SignalFixture<cpu::InterpreterCpu> f{[&](std::uint64_t, std::chrono::nanoseconds) { admitted.set_value(); }};
    f.memory.Write32(GuestAddress{0x20080}, 2);
    f.memory.Write32(GuestAddress{0x20084}, 0);
    auto worker = std::async(std::launch::async, [&] {
        runtime::A32SyscallFrame call;
        call.number = 162; call.thread_id = 2; call.arguments = {0x20080, 0x20088};
        return f.dispatcher.DispatchOutcome(call);
    });
    CHECK(entered.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    CHECK(worker.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    f.lifecycle.RequestExit(2, 0);
    REQUIRE(worker.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready);
    const auto result = worker.get();
    CHECK(result.return_value == -4);
    CHECK(result.progress == runtime::SupervisorCallProgress::handled_advanced);
    CHECK(f.memory.Read32(GuestAddress{0x20088}) < 2);
}

namespace {
struct GroupSignalFixture final : SignalFixture<cpu::InterpreterCpu> {
    runtime::VirtualFileSystem vfs;
    runtime::VirtualProcessKernel kernel{{.vfs = &vfs, .ledger = &ledger}};

    GroupSignalFixture() {
        runtime::BindAndroidThreadLifecycleSyscalls(dispatcher, lifecycle);
        runtime::BindAndroidProcessSpawnSyscalls(dispatcher, memory, kernel);
        Code(0x10100, {0xe12fff1eU});
    }

    ~GroupSignalFixture() { dispatcher.signal_binding->runtime->ShutdownTimers(); }

    auto& Signals() { return *dispatcher.signal_binding->runtime; }

    std::int32_t Kill(std::uint32_t signal, std::uint64_t sender = 2) {
        runtime::A32SyscallFrame frame;
        frame.number = 37;
        frame.thread_id = sender;
        frame.arguments = {1000, signal};
        frame.program_counter = 0x10200;
        frame.link_register = 0x10300;
        return dispatcher.Dispatch(frame);
    }

    void DeliverTo(std::uint64_t id) {
        cpu::A32State state;
        state.SetThreadId(id);
        state.SetRegister(CoreRegister::pc, 0x10000);
        state.SetRegister(CoreRegister::sp, 0x24000);
        cpu.SetState(state);
        Signals().Deliver(cpu);
    }

    void ReturnHandler() {
        runtime::A32SyscallFrame frame;
        frame.number = 119;
        frame.thread_id = cpu.GetState().ThreadId();
        frame.cpu_state = cpu.GetState();
        const auto returned = dispatcher.DispatchOutcome(frame);
        REQUIRE(returned.restored_state);
        cpu.SetState(*returned.restored_state);
    }

    void CheckChildSignal(std::int32_t pid, std::uint32_t code, std::uint32_t status) {
        REQUIRE(Signals().Deliverable(1));
        DeliverTo(1);
        REQUIRE(cpu.GetState().Register(CoreRegister::r0) == 17);
        const GuestAddress info{cpu.GetState().Register(CoreRegister::r1)};
        CHECK(memory.Read32(info.Add(8)) == code);
        CHECK(memory.Read32(info.Add(12)) == static_cast<std::uint32_t>(pid));
        CHECK(memory.Read32(info.Add(16)) == 10000);
        CHECK(memory.Read32(info.Add(20)) == status);
        const auto stop = cpu.Run(16);
        REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(cpu, stop, dispatcher) !=
                runtime::SupervisorCallProgress::not_handled);
        CHECK_FALSE(Signals().AnyPending());
    }

    // Queue the signal at SVC entry so the blocking path is deterministic without a helper thread.
    void EnterSyscallWithSignal(std::uint32_t number, std::array<std::uint32_t, 4> args, std::uint32_t flags) {
        Action(30, 0x10100, flags);
        Code(0x10000, {0xef000000});  // svc #0
        auto state = cpu.GetState();
        state.SetRegister(CoreRegister::pc, 0x10000);
        state.SetRegister(CoreRegister::r7, number);
        for (unsigned i = 0; i < args.size(); ++i)
            state.SetRegister(static_cast<CoreRegister>(i), args[i]);
        cpu.SetState(state);
        const auto stop = cpu.Run(8);
        REQUIRE(Send(30) == 0);
        REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(cpu, stop, dispatcher) !=
                runtime::SupervisorCallProgress::not_handled);
    }

    void InterruptSyscall(std::uint32_t number, std::array<std::uint32_t, 4> args, bool restart,
                          std::uint32_t flags = 0x10000000U, std::uint32_t result = 0xfffffffcU) {
        EnterSyscallWithSignal(number, args, flags);
        CHECK(cpu.GetState().Register(CoreRegister::r0) == result);
        Signals().Deliver(cpu);
        REQUIRE(cpu.GetState().Register(CoreRegister::pc) == 0x10100);
        ReturnHandler();
        CHECK(cpu.GetState().Register(CoreRegister::pc) == (restart ? 0x10000U : 0x10004U));
        CHECK(cpu.GetState().Register(CoreRegister::r0) == (restart ? args[0] : result));
    }
};

}  // namespace

TEST_CASE("ARM SA_RESTART retries wait4 independently of rusage and leaves timed futex interrupted") {
    GroupSignalFixture f;
    const auto child = f.kernel.Fork(1000, f.vfs.CurrentDescriptorTable());
    const auto pid = static_cast<std::uint32_t>(child);
    f.InterruptSyscall(114, {pid, 0x20100, 0, 0x20200}, false, 0);
    f.InterruptSyscall(114, {pid, 0x20100, 0, 0}, true);
    f.EnterSyscallWithSignal(114, {pid}, 0);
    f.Action(30, 1);  // Discard before delivery: no handler can veto the restart.
    f.Signals().Deliver(f.cpu);
    CHECK(f.cpu.GetState().Register(CoreRegister::pc) == 0x10000);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == pid);
    f.memory.Write32(GuestAddress{0x20200}, 123);
    CHECK(f.Call(114, {pid, 0x20100, 1, 0x20200}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20200}) == 123);
    f.InterruptSyscall(114, {pid, 0x20100, 0, 0x20200}, true);
    CHECK(f.memory.Read32(GuestAddress{0x20200}) == 123);
    f.kernel.Exit(child, 7);
    const auto retry = f.cpu.Run(8);
    REQUIRE(runtime::ConsumeAndroidArmSupervisorCall(f.cpu, retry, f.dispatcher) !=
            runtime::SupervisorCallProgress::not_handled);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == pid);
    CHECK(f.memory.Read32(GuestAddress{0x20100}) == (7U << 8));
    CHECK(f.memory.Read32(GuestAddress{0x20200}) == 0);

    f.Code(0x20200, {1, 0});
    f.InterruptSyscall(240, {0x20100, 128, 7U << 8, 0x20200}, false);
}

TEST_CASE("ARM SA_RESTART distinguishes blocked IO from short transfers and plain EINTR") {
    GroupSignalFixture f;
    runtime::BindAndroidFileSyscalls(f.dispatcher, f.vfs, f.memory);
    const auto pipe = f.vfs.CreatePipe();
    const auto writer = static_cast<std::uint32_t>(pipe.write_descriptor);
    f.InterruptSyscall(3, {static_cast<std::uint32_t>(pipe.read_descriptor), 0x20100, 8, 123}, true);
    const std::vector<std::byte> fill(runtime::kVfsPipeCapacity - 1);
    REQUIRE(f.vfs.Write(pipe.write_descriptor, fill) == fill.size());
    f.InterruptSyscall(4, {writer, 0x20100, 4097}, false, 0x10000000U, 1);
    f.Code(0x20200, {0x20100, 1});
    f.InterruptSyscall(146, {writer, 0x20200, 1}, true);
    const auto event = f.Call(351, {0});
    const auto watch = f.Call(316, {});
    REQUIRE(event >= 0);
    REQUIRE(watch >= 0);
    f.InterruptSyscall(3, {static_cast<std::uint32_t>(event), 0x20100, 8}, true);
    f.InterruptSyscall(3, {static_cast<std::uint32_t>(watch), 0x20100, 16}, false);
}

TEST_CASE("ARM SIGCHLD coalesces blocked child exits while both wait statuses remain available") {
    GroupSignalFixture f;
    constexpr auto mask = UINT64_C(1) << 16;
    f.Signals().SetMask(1, mask);
    f.Signals().SetMask(2, mask);
    const auto first = f.kernel.Fork(1000, f.vfs.CurrentDescriptorTable());
    f.kernel.Exit(first, 0x107);  // SIG_DFL while blocked: retain for a handler installed before unblocking.
    f.Action(17, 0x10100, 4);
    const auto second = f.kernel.Fork(1000, f.vfs.CurrentDescriptorTable());
    f.kernel.Exit(second, 8);
    REQUIRE(f.Call(176, {0x20100, 8}) == 0);
    CHECK(f.memory.Read64(GuestAddress{0x20100}) == mask);
    CHECK(f.Call(114, {static_cast<std::uint32_t>(first), 0x20110, 1}) == first);
    CHECK(f.memory.Read32(GuestAddress{0x20110}) == (7U << 8));
    CHECK(f.Call(114, {static_cast<std::uint32_t>(second), 0, 1}) == second);
    f.Signals().SetMask(1, 0);
    f.CheckChildSignal(first, 1, 7);  // CLD_EXITED carries the decoded status, even after wait4.
}

TEST_CASE("ARM SIGCHLD distinguishes SIG_DFL, SIG_IGN and SA_NOCLDWAIT at exit") {
    GroupSignalFixture f;
    const auto fork_child = [&] { return f.kernel.Fork(1000, f.vfs.CurrentDescriptorTable()); };
    const auto ordinary = fork_child();
    f.kernel.Exit(ordinary, 1);
    CHECK_FALSE(f.Signals().AnyPending());
    f.Signals().SetMask(1, UINT64_C(1) << 16);
    const auto masked = fork_child();
    f.kernel.Exit(masked, 1);
    CHECK_FALSE(f.Signals().Pending(2));  // SIG_DFL must not interrupt another thread's wait.
    f.Signals().SetMask(1, 0);
    CHECK(f.Call(114, {static_cast<std::uint32_t>(masked), 0, 1}) == masked);
    const auto ignored = fork_child();
    f.Action(17, 1);
    f.kernel.Exit(ignored, 2);
    CHECK_FALSE(f.kernel.Exists(ignored));
    CHECK_FALSE(f.Signals().AnyPending());
    CHECK(f.Call(114, {static_cast<std::uint32_t>(ignored), 0, 1}) == -10);
    CHECK(f.Call(114, {0xffffffffU, 0, 1}) == ordinary);  // No retroactive reaping.

    f.Action(17, 0x10100, 4 | 2 | 1);  // SA_SIGINFO | SA_NOCLDWAIT | SA_NOCLDSTOP
    const auto child = fork_child();
    auto waiter = std::async(std::launch::async, [&] { return f.Call(114, {static_cast<std::uint32_t>(child)}); });
    CHECK(waiter.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
    f.kernel.Exit(child, 9);
    CHECK(waiter.get() == -10);
    CHECK_FALSE(f.kernel.Exists(child));
    f.CheckChildSignal(child, 1, 9);
}

TEST_CASE("ARM SIGCHLD SA_NOCLDSTOP filters cooperative stops and continues but not termination") {
    GroupSignalFixture f;
    f.Action(17, 0x10100, 4 | 2);  // SA_NOCLDWAIT applies only on exit.
    const auto pipe = f.vfs.CreatePipe();
    const auto child = f.kernel.SpawnCommand(
        1000, f.vfs.CurrentDescriptorTable(),
        [pipe](runtime::VirtualCommandContext& ctx) {
            std::array<std::byte, 1> byte{};
            static_cast<void>(ctx.Read(pipe.read_descriptor, byte));
            return 0;
        },
        {"reader"}, {}, "/");
    const auto pid = static_cast<std::uint32_t>(child);
    const auto stopped = [&] {
        for (const auto& process : f.kernel.Processes())
            if (process.pid == child) return process.phase == runtime::VirtualProcessPhase::stopped;
        return false;
    };
    REQUIRE(f.Call(37, {pid, 19}) == 0);
    REQUIRE(Await(stopped));
    f.CheckChildSignal(child, 5, 19);  // CLD_STOPPED
    CHECK(f.Call(114, {pid, 0, 1}) == 0);
    REQUIRE(f.Call(37, {pid, 18}) == 0);
    f.CheckChildSignal(child, 6, 18);  // CLD_CONTINUED
    REQUIRE(f.Call(37, {pid, 18}) == 0);
    CHECK_FALSE(f.Signals().AnyPending());

    f.Action(17, 0x10100, 4 | 2 | 1);
    REQUIRE(f.Call(37, {pid, 19}) == 0);
    REQUIRE(Await(stopped));
    CHECK_FALSE(f.Signals().AnyPending());
    REQUIRE(f.Call(37, {pid, 18}) == 0);
    CHECK_FALSE(stopped());
    CHECK_FALSE(f.Signals().AnyPending());
    REQUIRE(f.Call(37, {pid, 19}) == 0);
    REQUIRE(Await(stopped));
    REQUIRE(f.Call(37, {pid, 9}) == 0);
    REQUIRE(Await([&] { return !f.kernel.Exists(child); }));
    f.CheckChildSignal(child, 2, 9);  // CLD_KILLED
}

TEST_CASE("ARM kill self prefers the main thread and keeps kill provenance") {
    GroupSignalFixture f;
    f.Action(10, 0x10100);
    CHECK(f.Kill(0) == 0);
    CHECK(f.Kill(10) == 0);
    CHECK(f.Signals().Pending(1));
    CHECK_FALSE(f.Signals().Pending(2));
    f.DeliverTo(1);
    CHECK(f.cpu.GetState().Register(CoreRegister::pc) == 0x10100);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 10);
    f.ReturnHandler();
    CHECK_FALSE(f.Signals().AnyPending());
    CHECK(f.Kill(6) == 0);
    for (const auto tid : {1U, 2U}) {
        const auto state = f.lifecycle.State(tid);
        CHECK(state.status == runtime::GuestThreadStatus::exit_requested);
        CHECK(state.exit_request.target_thread_id == 1);
        CHECK(state.exit_request.syscall_number == 37);
        CHECK(state.exit_request.program_counter == 0x10200);
        CHECK(state.exit_request.link_register == 0x10300);
        CHECK(state.exit_request.requesting_thread_id == 2);
        CHECK(state.exit_request.signal_source == runtime::GuestSignalSource::kill);
    }
}

TEST_CASE("ARM shared pending rotates eligible workers and survives all-thread masks") {
    GroupSignalFixture f;
    f.lifecycle.Register(3);
    f.Action(10, 0x10100);
    const auto mask = UINT64_C(1) << 9;
    f.Signals().SetMask(1, mask);
    for (const auto target : {2U, 3U, 2U}) {
        CHECK(f.Kill(10) == 0);
        CHECK(f.Signals().Deliverable(target));
        CHECK_FALSE(f.Signals().Deliverable(target == 2 ? 3 : 2));
        f.DeliverTo(target);
        CHECK(f.cpu.GetState().Register(CoreRegister::pc) == 0x10100);
        f.ReturnHandler();
    }
    f.Signals().SetMask(2, mask);
    f.Signals().SetMask(3, mask);
    CHECK(f.Kill(10) == 0);
    CHECK(f.Kill(10) == 0);  // A single shared standard-signal bit.
    CHECK(f.Signals().AnyPending());
    for (const auto tid : {1U, 2U, 3U}) {
        CHECK_FALSE(f.Signals().Pending(tid));
        CHECK(f.Call(176, {0x20100, 8}, tid) == 0);
        CHECK(f.memory.Read64(GuestAddress{0x20100}) == mask);
        CHECK(f.Call(73, {0x20100}, tid) == 0);
        CHECK(f.memory.Read32(GuestAddress{0x20100}) == mask);
    }
    f.Signals().SetMask(3, 0);
    CHECK(f.Signals().Pending(3));
    f.DeliverTo(3);
    f.ReturnHandler();
    CHECK_FALSE(f.Signals().AnyPending());
}

TEST_CASE("ARM signal dequeue takes private pending before shared pending") {
    GroupSignalFixture f;
    f.Action(10, 0x10100);
    f.Action(12, 0x10100);
    CHECK(f.Kill(10) == 0);
    CHECK(f.Call(268, {1000, 1, 12}, 2) == 0);
    f.DeliverTo(1);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 12);
    f.ReturnHandler();
    CHECK(f.Signals().Pending(1));
    f.DeliverTo(1);
    CHECK(f.cpu.GetState().Register(CoreRegister::r0) == 10);
    f.ReturnHandler();
    CHECK_FALSE(f.Signals().AnyPending());
}

TEST_CASE("ARM process signal wakes a selected futex waiter without a WAKE token") {
    GroupSignalFixture f;
    f.Action(10, 0x10100);
    f.Signals().SetMask(1, UINT64_C(1) << 9);
    f.memory.Write32(GuestAddress{0x20100}, 7);
    auto waiting = std::async(std::launch::async, [&] { return f.Call(240, {0x20100, 0, 7}, 2); });
    const auto parked = Await([&] { return f.futex.WaiterCount(GuestAddress{0x20100}) == 1; });
    CHECK(f.Kill(10, 1) == 0);
    if (!parked) static_cast<void>(f.futex.InterruptAll());
    REQUIRE(waiting.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(parked);
    CHECK(waiting.get() == -4);
    CHECK(f.futex.WaiterCount(GuestAddress{0x20100}) == 0);
    CHECK(f.Signals().Deliverable(2));
    f.DeliverTo(2);
    f.ReturnHandler();
    CHECK_FALSE(f.Signals().AnyPending());
}

TEST_CASE("ARM kill siginfo uses SI_USER while tgkill stays SI_TKILL") {
    GroupSignalFixture f;
    // RT action: handler, flags, restorer, u64 mask.
    f.memory.Write32(GuestAddress{0x20200}, 0x10100);
    f.memory.Write32(GuestAddress{0x20204}, 4);
    REQUIRE(f.Call(174, {10, 0x20200, 0, 8}) == 0);
    CHECK(f.Kill(10) == 0);
    f.DeliverTo(1);
    auto info = GuestAddress{f.cpu.GetState().Register(CoreRegister::r1)};
    CHECK(f.memory.Read32(info.Add(8)) == 0);  // SI_USER
    CHECK(f.memory.Read32(info.Add(12)) == 1000);
    CHECK(f.memory.Read32(info.Add(16)) == 10000);
    runtime::A32SyscallFrame returned;
    returned.number = 173;
    returned.thread_id = 1;
    returned.cpu_state = f.cpu.GetState();
    auto outcome = f.dispatcher.DispatchOutcome(returned);
    REQUIRE(outcome.restored_state);
    f.cpu.SetState(*outcome.restored_state);
    CHECK(f.Call(268, {1000, 1, 10}, 2) == 0);
    f.DeliverTo(1);
    info = GuestAddress{f.cpu.GetState().Register(CoreRegister::r1)};
    CHECK(f.memory.Read32(info.Add(8)) == static_cast<std::uint32_t>(-6));
    CHECK(f.ledger.Unimplemented().empty());
}
