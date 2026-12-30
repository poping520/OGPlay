#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <future>
#include <stdexcept>
#include <thread>

#include "ogplay/cpu/fastarm.h"
#include "ogplay/hal/clock.h"
#include "ogplay/cpu/execution_budget.h"
#include "runtime/integration/nested_guest_cpu_pool.h"

namespace {
using namespace ogplay;
using namespace ogplay::cpu;
using memory::GuestAddress;
using memory::PageProtection;
constexpr GuestAddress code{0x10000}, data{0x20000};
constexpr auto rw = PageProtection::read | PageProtection::write;
constexpr auto rx = PageProtection::read | PageProtection::execute;

struct Machine {
    memory::AddressSpace memory;
    memory::CheckedMemoryBus bus;
    std::shared_ptr<FastArmExecutionContext> context;
    FastArmCpu cpu;
    A32State state;

    explicit Machine(std::initializer_list<std::uint32_t> program, memory::MemoryAccessObserver* observer = nullptr,
                     std::shared_ptr<ExecutionBudget> limit = {})
        : bus(memory, observer), context(std::make_shared<FastArmExecutionContext>(3, std::move(limit))),
          cpu(bus, context) {
        memory.ReplaceAnonymous({code, 4096}, rx, std::as_bytes(std::span(program)));
        memory.Map({data, 4096}, rw);
        state.SetRegister(CoreRegister::pc, code.Value());
        state.SetRegister(CoreRegister::r0, data.Value());
        state.SetThreadPointer(GuestAddress{0x12340000});
        state.SetThreadId(19);
        cpu.SetState(state);
    }
};

TEST_CASE("FastArm state roundtrip, TLS, halt, budget and ARM/Thumb traps") {
    Machine m{{0xee1d2f70, 0xef000007, 0xbe34df09, 0xe7f000f0}};
    auto& s = m.state;
    for (std::uint8_t i = 0; i < 64; ++i)
        s.SetExtendedRegister(i, 0x9876U + i);
    s.SetFpexc(0x40000000);
    s.SetFpscr(0xa3400011);
    s.SetCpsr(0xf80f0010);
    m.cpu.SetState(s);
    m.cpu.RequestHalt();
    CHECK(m.cpu.Run(900).reason == RunStopReason::halt_requested);
    CHECK(m.cpu.Run(0).ticks_consumed == 0);
    CHECK(m.cpu.GetState() == s);
    auto r = m.cpu.Run(50000);
    CHECK(r.reason == RunStopReason::supervisor_call);
    CHECK(r.ticks_consumed == 2);
    CHECK(r.pc == code.Add(4));
    CHECK(r.instruction == 0xef000007);
    s.SetRegister(CoreRegister::pc, code.Value() + 8);
    s.SetRegister(CoreRegister::r2, s.ThreadPointer().Value());
    CHECK(m.cpu.GetState() == s);
    s.SetState(ExecutionState::thumb);
    m.cpu.SetState(s);
    r = m.cpu.Run(500);
    CHECK(r.immediate == 9);
    CHECK(r.pc == code.Add(8));
    r = m.cpu.Run(1);
    CHECK(r.reason == RunStopReason::breakpoint);
    CHECK(r.immediate == 0x34);
    CHECK(r.pc == code.Add(10));
    CHECK(r.ticks_consumed == 1);
    CHECK(m.cpu.GetState().Register(CoreRegister::pc) == code.Value() + 12);
    s.SetState(ExecutionState::a32);
    s.SetRegister(CoreRegister::pc, code.Value() + 12);
    m.cpu.SetState(s);
    r = m.cpu.Run(100);
    CHECK(r.reason == RunStopReason::undefined_instruction);
    CHECK(r.instruction == 0xe7f000f0);
}

TEST_CASE("FastArm runs the ARM and Thumb integer divide forms used by Bionic") {
    // sdiv r2,r0,r1; udiv r3,r0,r1; svc 1
    Machine m{{0xe712f110, 0xe733f110, 0xef000001, 0xf2f1fb90, 0xf3f1fbb0, 0xdf01}};
    for (bool thumb : {false, true}) {
        m.state.SetState(thumb ? ExecutionState::thumb : ExecutionState::a32);
        m.state.SetRegister(CoreRegister::pc, code.Value() + (thumb ? 12 : 0));
        for (auto divisor : {0U, 3U, 0xffffffffU}) {
            m.state.SetRegister(CoreRegister::r0, 0x80000000U);
            m.state.SetRegister(CoreRegister::r1, divisor);
            m.cpu.SetState(m.state);
            REQUIRE(m.cpu.Run(50000).reason == RunStopReason::supervisor_call);
            const auto state = m.cpu.GetState();
            CHECK(state.Register(CoreRegister::r2) == (divisor == 3 ? 0xd5555556U : divisor ? 0x80000000U : 0U));
            CHECK(state.Register(CoreRegister::r3) == (divisor == 3 ? 0x2aaaaaaaU : 0U));
            CHECK(state.Cpsr() == m.state.Cpsr());
        }
    }
}

TEST_CASE("FastArm Thumb hook borrows live registers and preserves state across IT and BKPT") {
    Machine m{{0xdf022105, 0xbe12bf18}};  // movs r1,#5; svc 2; it ne; bkpt 0x12
    m.state.SetState(ExecutionState::thumb);
    m.cpu.SetHostCallHook({[](void* user, std::uint32_t immediate, A32HostCallContext& call) noexcept {
                               const auto state = static_cast<FastArmCpu*>(user)->GetState();
                               if (immediate != 2 || call.pc != code.Add(2) || state.State() != ExecutionState::thumb ||
                                   state.Register(CoreRegister::r1) != 5 ||
                                   state.Register(CoreRegister::pc) != code.Value() + 4)
                                   return HostCallResult::fault;
                               call.registers[1] = 77;
                               return HostCallResult::handled;
                           },
                           &m.cpu});
    for (auto ticks : {4U, 50000U}) {
        m.cpu.SetState(m.state);
        const auto r = m.cpu.Run(ticks);
        REQUIRE(r.reason == RunStopReason::breakpoint);
        CHECK(r.ticks_consumed == 4);
        CHECK(r.pc == code.Add(6));
        CHECK(m.cpu.GetState().Register(CoreRegister::r1) == 77);
        CHECK((m.cpu.GetState().Cpsr() & 0x0600fc00U) == 0);
    }
}

TEST_CASE("FastArm direct pages, checked faults, remap and snapshot restore") {
    Machine m{{0xe5901000, 0xe5812000, 0xef000003}};  // ldr r1,[r0]; str r2,[r1]; svc
    m.bus.Write32(data, data.Value() + 4);
    m.state.SetRegister(CoreRegister::r2, 37);
    m.cpu.SetState(m.state);
    auto snapshot = m.memory.CaptureSnapshot();
    REQUIRE(m.cpu.Run(50000).immediate == 3);
    CHECK(m.bus.Read32(data.Add(4)) == 37);
    m.memory.Protect({data, 4096}, PageProtection::read);
    m.cpu.SetState(m.state);
    auto r = m.cpu.Run(50000);
    REQUIRE(r.fault);
    CHECK(r.ticks_consumed == 1);
    CHECK(r.pc == code.Add(4));
    CHECK(r.fault->access == memory::AccessType::write);
    CHECK(r.fault->thread_id == 19);
    CHECK(r.fault->reason == memory::FaultReason::permission_denied);
    CHECK(m.cpu.GetState().Register(CoreRegister::r1) == data.Value() + 4);
    m.memory.Unmap({data, 4096});
    r = m.cpu.Run(50000);
    REQUIRE(r.fault);
    CHECK(r.fault->reason == memory::FaultReason::unmapped);
    m.memory.Map({data, 4096}, rw);
    CHECK(m.bus.Read32(data.Add(4)) == 0);
    CHECK(m.cpu.Run(50000).immediate == 3);
    m.memory.RestoreSnapshot(snapshot);
    CHECK(m.bus.Read32(data.Add(4)) == 0);
    m.cpu.SetState(m.state);
    CHECK(m.cpu.Run(50000).immediate == 3);
    CHECK(m.bus.Read32(data.Add(4)) == 37);

    m.state.SetRegister(CoreRegister::r0, data.Value() + 4094);
    m.cpu.SetState(m.state);
    r = m.cpu.Run(50000);
    REQUIRE(r.fault);
    CHECK(r.fault->address == data.Add(4096));
    CHECK(r.fault->access == memory::AccessType::read);
    CHECK(m.cpu.GetState() == m.state);
    m.memory.Protect({code, 4096}, PageProtection::read);
    r = m.cpu.Run(50000);
    REQUIRE(r.fault);
    CHECK(r.fault->access == memory::AccessType::execute);
    CHECK(r.fault->reason == memory::FaultReason::permission_denied);
    m.memory.Protect({code, 4096}, rw);
    m.bus.Write16(code.Add(4094), 0xf000);
    m.memory.Protect({code, 4096}, PageProtection::execute);
    m.state.SetRegister(CoreRegister::pc, code.Value() + 4094);
    m.state.SetState(ExecutionState::thumb);
    m.cpu.SetState(m.state);
    r = m.cpu.Run(50000);
    REQUIRE(r.fault);
    CHECK(r.fault->address == code.Add(4096));
    CHECK(r.pc == code.Add(4094));
}

TEST_CASE("FastArm wrapping transfers fault in address order without committing the access") {
    using memory::AccessType;
    using memory::FaultReason;
    constexpr memory::GuestRange top{GuestAddress{0xfffff000}, 4096};
    constexpr GuestAddress last_word{0xfffffffc};

    struct Observer final : memory::MemoryAccessObserver {
        void OnMemoryAccess(const memory::BusAccess& a) override {
            if (a.type != memory::BusAccessType::execute) throw std::overflow_error("unexpected data access");
        }
    } observer;

    struct Transfer {
        std::uint32_t op, address;
        AccessType access;
    };

    for (const auto [op, address, access] : {
             Transfer{0xe4901004, 0xfffffffd, AccessType::read},   // ldr r1,[r0],#4
             Transfer{0xe4801004, 0xfffffffd, AccessType::write},  // str r1,[r0],#4
             Transfer{0x8801, 0xffffffff, AccessType::read},       // ldrh r1,[r0]
             Transfer{0x8001, 0xffffffff, AccessType::write},      // strh r1,[r0]
             Transfer{0xed900a00, 0xfffffffe, AccessType::read},   // vldr s0,[r0]
             Transfer{0xed800a00, 0xfffffffe, AccessType::write},  // vstr s0,[r0]
         }) {
        CAPTURE(op);
        const bool thumb = op <= 0xffff;
        // Retire mov r2,r3 before the fault, including in the exact-budget tail.
        Machine m{{thumb ? (op << 16) | 0x461aU : 0xe1a02003U, thumb ? 0xdf01U : op, 0xef000001},
                  thumb ? &observer : nullptr};
        const auto pc = code.Add(thumb ? 2 : 4);
        m.state.SetState(thumb ? ExecutionState::thumb : ExecutionState::a32);
        m.state.SetRegister(CoreRegister::r0, address);
        m.state.SetRegister(CoreRegister::r3, 7);
        auto expected = m.state;
        expected.SetRegister(CoreRegister::r2, 7);
        expected.SetRegister(CoreRegister::pc, pc.Value());
        auto check = [&](GuestAddress first, FaultReason reason) {
            for (auto ticks : {2U, 50000U}) {
                m.cpu.SetState(m.state);
                const auto r = m.cpu.Run(ticks);
                REQUIRE(r.reason == RunStopReason::memory_fault);
                REQUIRE(r.fault);
                CHECK(r.fault->address == first);
                CHECK(r.fault->access == access);
                CHECK(r.fault->reason == reason);
                CHECK(r.fault->thread_id == m.state.ThreadId());
                CHECK(r.pc == pc);
                CHECK(r.instruction == op);
                CHECK(r.ticks_consumed == 1);
                CHECK(m.cpu.GetState() == expected);
            }
        };
        check(GuestAddress{address}, FaultReason::unmapped);
        m.memory.Map(top, rw);
        m.memory.Write32(last_word, 0x78563412);
        check(GuestAddress{}, FaultReason::unmapped);
        CHECK(m.memory.Read32(last_word) == 0x78563412);
        if (thumb && access == AccessType::read) {
            // A valid final halfword reaches the observer. Its own overflow
            // is a host error and must escape Run unchanged.
            auto valid = m.state;
            valid.SetRegister(CoreRegister::r0, 0xfffffffe);
            m.cpu.SetState(valid);
            CHECK_THROWS_WITH_AS(static_cast<void>(m.cpu.Run(2)), "unexpected data access", std::overflow_error);
        }
        m.memory.Protect(top, PageProtection::none);
        check(GuestAddress{address}, FaultReason::permission_denied);
    }
}

TEST_CASE("FastArm exclusive reservation covers peer commits and survives only a budget cut") {
    struct Observer final : memory::MemoryAccessObserver {
        int writes{};

        void OnMemoryAccess(const memory::BusAccess& a) override {
            if (a.type == memory::BusAccessType::write && a.address == data && a.thread_id == 19) ++writes;
        }
    } observer;

    for (bool observed : {false, true}) {
        Machine m{{0xe1901f9f, 0xe1802f91, 0xef000001}, observed ? &observer : nullptr};  // ldrex; strex same value
        FastArmCpu peer(m.bus, m.context);
        auto other = m.state;
        other.SetThreadId(20);
        peer.SetState(other);
        CHECK(m.cpu.Run(1).ticks_consumed == 1);
        REQUIRE(peer.Run(1000).immediate == 1);
        CHECK(peer.GetState().Register(CoreRegister::r2) == 0);
        CHECK(m.cpu.Run(1000).immediate == 1);
        CHECK(m.cpu.GetState().Register(CoreRegister::r2) == 1);
        for (unsigned pass = 0; pass < 3; ++pass) {
            m.cpu.SetState(m.state);
            REQUIRE(m.cpu.Run(1).reason == RunStopReason::budget_exhausted);
            if (pass == 1) m.cpu.SetState(m.cpu.GetState());
            if (pass == 2) m.memory.ReplaceAnonymous({data, 4096}, rw);
            REQUIRE(m.cpu.Run(1000).immediate == 1);
            CHECK(m.cpu.GetState().Register(CoreRegister::r2) == (pass ? 1U : 0U));
        }
        m.memory.Protect({data, 4096}, PageProtection::read);
        m.cpu.SetState(m.state);
        auto fault = m.cpu.Run(1000);
        REQUIRE(fault.fault);
        CHECK(fault.fault->access == memory::AccessType::write);
        CHECK(fault.fault->reason == memory::FaultReason::permission_denied);
        CHECK(fault.pc == code.Add(4));
    }
    CHECK(observer.writes == 1);
}

TEST_CASE("FastArm live hook can reenter, remap and invalidate a suspended trace") {
    Machine m{{0xef000002, 0xe3a00001, 0xef000003, 0xee1d2f70, 0xef000001}};

    struct Hook {
        Machine& m;
        runtime::detail::NestedGuestCpuPool pool;
    } h{m, {m.bus, m.context}};

    m.cpu.SetHostCallHook({[](void* user, std::uint32_t svc, A32HostCallContext& call) noexcept {
                               if (svc != 2) return HostCallResult::fault;
                               auto& hook = *static_cast<Hook*>(user);
                               auto s = hook.m.state;
                               s.SetRegister(CoreRegister::pc, code.Value() + 12);
                               auto& nested = hook.pool.Acquire(call.thread_id, 0, s);
                               if (nested.Run(1000).immediate != 1 || call.pc != code) return HostCallResult::fault;
                               call.registers[1] = nested.GetState().Register(CoreRegister::r2);
                               hook.pool.ReleaseThread(call.thread_id);
                               hook.m.memory.ReplaceAnonymous({data, 4096}, rw);
                               hook.m.cpu.InvalidateCodeRange({code, 4});
                               std::uint32_t patch = 0xe3a0002a;
                               hook.m.memory.WriteMapped(code.Add(4), std::as_bytes(std::span(&patch, 1)));
                               return HostCallResult::handled;
                           },
                           &h});
    const auto r = m.cpu.Run(50000);
    CHECK(r.reason == RunStopReason::host_call_fault);
    CHECK(r.ticks_consumed == 3);
    CHECK(r.pc == code.Add(8));
    CHECK(m.cpu.GetState().Register(CoreRegister::r0) == 42);
    CHECK(m.cpu.GetState().Register(CoreRegister::r1) == m.state.ThreadPointer().Value());
    CHECK(h.pool.Stats().instances == 0);
}

TEST_CASE("FastArm active peer observes backing removal or cacheflush") {
    Machine m{{0xe5901000, 0xeafffffd}};  // ldr r1,[r0]; b loop
    FastArmCpu publisher(m.bus, m.context);
    m.memory.Protect({code, 4096}, rw | PageProtection::execute);
    REQUIRE(m.cpu.Run(5000).ticks_consumed == 5000);
    auto running = std::async(std::launch::async, [&] { return m.cpu.Run(UINT64_C(10000000000)); });
    REQUIRE(running.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
    SUBCASE("mapping revoked") {
        for (unsigned i = 0; i < 64; ++i)
            m.memory.ReplaceAnonymous({data, 4096}, rw);
        m.memory.Unmap({data, 4096});
    }
    SUBCASE("patch") {
        m.bus.Write32(code.Add(4), 0xef000008);
        publisher.InvalidateCodeRange({code.Add(4), 4});
    }
    const auto ready = running.wait_for(std::chrono::seconds(3));
    if (ready != std::future_status::ready) m.cpu.RequestHalt();
    auto r = running.get();
    REQUIRE(ready == std::future_status::ready);
    if (m.memory.AccessiblePrefix(data, 1, memory::AccessType::read)) {
        CHECK(r.reason == RunStopReason::supervisor_call);
        CHECK(r.immediate == 8);
    } else {
        REQUIRE(r.fault);
        CHECK(r.fault->address == data);
        CHECK(r.fault->reason == memory::FaultReason::unmapped);
    }
}

#ifdef OGPLAY_FASTARM_JIT
TEST_CASE("FastArm JIT shares translations across CPUs and retains them across unrelated mappings") {
    Machine m{{0xe3a00001, 0xef000003}};
    FastArmCpu peer(m.bus, m.context);
    auto translations = [&] {
        const auto snapshot = m.context->TrySnapshot();
        REQUIRE(snapshot);
        REQUIRE(snapshot->size() == 1);
        const auto& cache = snapshot->front();
        REQUIRE(cache.shared_translations);
        return *cache.shared_translations;
    };
    REQUIRE(m.cpu.Run(1000).immediate == 3);
    const auto initial = translations();
    REQUIRE(initial > 0);
    m.memory.Map({data.Add(4096), 4096}, rw);
    m.memory.Protect({data, 4096}, PageProtection::read);
    peer.SetState(m.state);
    REQUIRE(peer.Run(1000).immediate == 3);
    CHECK(translations() == initial);
    m.cpu.SetState(m.state);
    REQUIRE(m.cpu.Run(1000).immediate == 3);
    CHECK(translations() == initial);

    // BNE back to the SVC path. Collect speculates past the page, only the fall-through faults.
    const std::uint32_t branch = 0x1afffbff;
    m.memory.WriteMapped(code.Add(4092), std::as_bytes(std::span(&branch, 1)));
    m.state.SetRegister(CoreRegister::pc, code.Add(4092).Value());
    m.cpu.SetState(m.state);
    REQUIRE(m.cpu.Run(1000).immediate == 3);
    m.state.SetThreadId(20);
    m.state.SetCpsr(m.state.Cpsr() | (1U << 30));
    peer.SetState(m.state);
    const auto stop = peer.Run(1000);
    REQUIRE(stop.fault);
    CHECK(stop.fault->address == code.Add(4096));
    CHECK(stop.fault->access == memory::AccessType::execute);
    CHECK(stop.fault->reason == memory::FaultReason::unmapped);
    CHECK(stop.fault->thread_id == 20);
}

TEST_CASE("FastArm JIT remaps a running peer's code from SVC and reuses the same PC") {
    Machine m{{0xeafffffe, 0xef000002}};
    FastArmCpu writer(m.bus, m.context);
    auto state = m.state;
    state.SetThreadId(20);
    state.SetRegister(CoreRegister::pc, code.Add(4).Value());
    writer.SetState(state);
    writer.SetHostCallHook({[](void* user, std::uint32_t, A32HostCallContext&) noexcept {
                                auto& space = *static_cast<memory::AddressSpace*>(user);
                                const std::array patch{0xe3a0002aU, 0xef000008U};
                                space.ReplaceAnonymous({code, 4096}, rx, std::as_bytes(std::span(patch)));
                                return HostCallResult::unhandled;
                            },
                            &m.memory});
    REQUIRE(m.cpu.Run(1000).reason == RunStopReason::budget_exhausted);
    auto running = std::async(std::launch::async, [&] { return m.cpu.Run(UINT64_C(10000000000)); });
    REQUIRE(running.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
    REQUIRE(writer.Run(1000).immediate == 2);
    if (running.wait_for(std::chrono::seconds(3)) != std::future_status::ready) m.cpu.RequestHalt();
    REQUIRE(running.get().immediate == 8);
    CHECK(m.cpu.GetState().Register(CoreRegister::r0) == 42);
    writer.SetState(m.state);
    REQUIRE(writer.Run(1000).immediate == 8);
    CHECK(writer.GetState().Register(CoreRegister::r0) == 42);
}

TEST_CASE("FastArm JIT concurrent translation and mapping barriers make progress") {
    Machine m{{0xef000001, 0xef000002}};
    FastArmCpu peer(m.bus, m.context);
    std::promise<void> finished;
    std::thread watchdog([done = finished.get_future()] {
        if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready) std::abort();
    });
    std::barrier start(3);
    auto run = [&](FastArmCpu& cpu, unsigned index) {
        auto state = m.state;
        state.SetThreadId(19 + index);
        state.SetRegister(CoreRegister::pc, code.Add(4 * index).Value());
        start.arrive_and_wait();
        for (unsigned i = 0; i < 256; ++i) {
            cpu.SetState(state);
            if (cpu.Run(1000).immediate != 1 + index) return false;
            cpu.InvalidateCodeRange({code.Add(4 * index), 4});
        }
        return true;
    };
    auto a = std::async(std::launch::async, run, std::ref(m.cpu), 0);
    auto b = std::async(std::launch::async, run, std::ref(peer), 1);
    start.arrive_and_wait();
    for (unsigned i = 0; i < 256; ++i) {
        m.memory.Protect({data, 4096}, i % 2 ? rw : PageProtection::read);
        m.cpu.InvalidateCodeRange({code, 8});
    }
    CHECK(a.get());
    CHECK(b.get());
    finished.set_value();
    watchdog.join();
}
#endif

TEST_CASE("FastArm budget releases admission before supervisor dispatch and halt cancels waits") {
    auto b = std::make_shared<ExecutionBudget>(ExecutionBudgetConfig{1, 0});
    Machine m{{0xef000001, 0xeafffffe}, nullptr, b};
    m.cpu.SetHostCallHook(
        {[](void*, std::uint32_t, A32HostCallContext&) noexcept { return HostCallResult::handled; }, nullptr});
    REQUIRE(m.cpu.Run(90000).reason == RunStopReason::supervisor_call);
    CHECK(b->Snapshot().active == 0);
    CHECK(b->Snapshot().consumed_ticks == 1);
    std::atomic_bool cancel{false};
    auto lease = b->Acquire(1, cancel);
    auto result = std::async(std::launch::async, [&] { return m.cpu.Run(100000); });
    const auto deadline = hal::Clock::SteadyTimestampNs() + UINT64_C(2000000000);
    while (!b->Snapshot().waiting && hal::Clock::SteadyTimestampNs() < deadline)
        std::this_thread::yield();
    CHECK(b->Snapshot().waiting == 1);
    m.cpu.RequestHalt();
    CHECK(result.get().reason == RunStopReason::halt_requested);
    lease.Complete(0);
    CHECK(m.cpu.Run(100000).ticks_consumed == 50000);
}
}  // namespace
