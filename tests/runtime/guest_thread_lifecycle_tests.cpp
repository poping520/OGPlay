#include <doctest/doctest.h>

#include <cstdint>
#include <atomic>
#include <thread>

#include "ogplay/memory/address_space.h"
#include "ogplay/memory/bus.h"
#include "ogplay/runtime/syscall/guest_thread_lifecycle.h"

TEST_CASE("guest thread lifecycle advances explicit per-thread states") {
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(11, ogplay::memory::GuestAddress{0x72000000U});
    lifecycle.Register(12);
    lifecycle.SetThreadPointer(12,
                               ogplay::memory::GuestAddress{0x72001000U});
    lifecycle.SetClearChildTid(12,
                               ogplay::memory::GuestAddress{0x10020U});
    lifecycle.RequestExit(12, 3);
    auto state = lifecycle.State(12);
    CHECK(state.status ==
          ogplay::runtime::GuestThreadStatus::exit_requested);
    CHECK(state.thread_pointer ==
          ogplay::memory::GuestAddress{0x72001000U});
    CHECK(state.clear_child_tid ==
          ogplay::memory::GuestAddress{0x10020U});
    CHECK(state.exit_code == 3);
    CHECK(state.exit_request.origin ==
          ogplay::runtime::GuestThreadExitOrigin::host_request);
    CHECK(state.exit_request.requesting_thread_id == 12);
    CHECK(lifecycle.CompleteExit(12).status ==
          ogplay::runtime::GuestThreadStatus::exited);
    CHECK(lifecycle.Reap(12).thread_id == 12);
    CHECK_THROWS_AS(static_cast<void>(lifecycle.State(12)),
                    ogplay::runtime::GuestThreadLifecycleError);
}

TEST_CASE("exit group marks every live guest thread with one result") {
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(21);
    lifecycle.Register(22);
    lifecycle.Register(23);
    lifecycle.RequestExit(23, 1);
    lifecycle.RequestExitGroup(21, 9);
    const auto states = lifecycle.States();
    REQUIRE(states.size() == 3);
    for (const auto& state : states) {
        CHECK(state.status ==
              ogplay::runtime::GuestThreadStatus::exit_requested);
        CHECK(state.exit_code == 9);
    }
}

TEST_CASE("guest lifecycle retains the complete syscall exit origin") {
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(24);
    lifecycle.Register(25);
    lifecycle.RequestExitGroup(
        24, 17,
        {.origin = ogplay::runtime::GuestThreadExitOrigin::syscall_exit_group,
         .requesting_thread_id = 24,
         .syscall_number = 248,
         .program_counter = 0x60123450U,
         .link_register = 0x60123001U});
    for (const auto& state : lifecycle.States()) {
        CHECK(state.exit_request.origin ==
              ogplay::runtime::GuestThreadExitOrigin::syscall_exit_group);
        CHECK(state.exit_request.requesting_thread_id == 24);
        CHECK(state.exit_request.syscall_number == 248);
        CHECK(state.exit_request.program_counter == 0x60123450U);
        CHECK(state.exit_request.link_register == 0x60123001U);
    }
}

TEST_CASE("guest thread lifecycle rejects invalid transitions") {
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    CHECK_THROWS_AS(lifecycle.Register(0),
                    ogplay::runtime::GuestThreadLifecycleError);
    lifecycle.Register(31);
    CHECK_THROWS_AS(lifecycle.Register(31),
                    ogplay::runtime::GuestThreadLifecycleError);
    CHECK_THROWS_AS(static_cast<void>(lifecycle.CompleteExit(31)),
                    ogplay::runtime::GuestThreadLifecycleError);
    CHECK_THROWS_AS(static_cast<void>(lifecycle.Reap(31)),
                    ogplay::runtime::GuestThreadLifecycleError);
    CHECK_THROWS_AS(lifecycle.RequestExit(99, 0),
                    ogplay::runtime::GuestThreadLifecycleError);
}

TEST_CASE("guest child registration validates parent and commits one state") {
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(41);
    lifecycle.RegisterChild(41, 42,
                            ogplay::memory::GuestAddress{0x72000000U},
                            ogplay::memory::GuestAddress{0x10020U});
    const auto child = lifecycle.State(42);
    CHECK(child.status == ogplay::runtime::GuestThreadStatus::running);
    CHECK(child.thread_pointer ==
          ogplay::memory::GuestAddress{0x72000000U});
    CHECK(child.clear_child_tid ==
          ogplay::memory::GuestAddress{0x10020U});

    CHECK_THROWS_AS(
        lifecycle.RegisterChild(99, 43,
                                ogplay::memory::GuestAddress{0},
                                ogplay::memory::GuestAddress{0}),
        ogplay::runtime::GuestThreadLifecycleError);
    lifecycle.RequestExit(41, 0);
    CHECK_THROWS_AS(
        lifecycle.RegisterChild(41, 44,
                                ogplay::memory::GuestAddress{0},
                                ogplay::memory::GuestAddress{0}),
        ogplay::runtime::GuestThreadLifecycleError);
    CHECK_THROWS_AS(
        lifecycle.RegisterChild(42, 42,
                                ogplay::memory::GuestAddress{0},
                                ogplay::memory::GuestAddress{0}),
        ogplay::runtime::GuestThreadLifecycleError);
    CHECK(lifecycle.States().size() == 2);
}

TEST_CASE("guest exit clears child tid and wakes one futex waiter") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress address{0x10000U};
    memory.Map({address, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 52);
    ogplay::cpu::FutexTable futex;
    std::atomic_bool awoken{false};
    std::thread waiter([&] {
        awoken = futex.Wait(bus, address, 52, 99) ==
                 ogplay::cpu::FutexWaitResult::awoken;
    });
    while (futex.WaiterCount(address) == 0) std::this_thread::yield();

    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(52);
    lifecycle.SetClearChildTid(52, address);
    lifecycle.RequestExit(52, 7);
    const auto completed = lifecycle.CompleteExit(52, bus, futex);
    waiter.join();
    CHECK(completed.cleanup ==
          ogplay::runtime::GuestThreadCleanupStatus::cleared);
    CHECK(completed.futex_wake_count == 1);
    CHECK(bus.Read32(address) == 0);
    CHECK(awoken.load());
    CHECK(completed.state.status ==
          ogplay::runtime::GuestThreadStatus::exited);
}

TEST_CASE("guest exit reports cleanup faults without reverting exit state") {
    ogplay::memory::AddressSpace memory;
    ogplay::memory::CheckedMemoryBus bus(memory);
    ogplay::cpu::FutexTable futex;
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(61);
    lifecycle.SetClearChildTid(61,
                               ogplay::memory::GuestAddress{0x20000U});
    lifecycle.RequestExit(61, 0);
    CHECK(lifecycle.CompleteExit(61, bus, futex).cleanup ==
          ogplay::runtime::GuestThreadCleanupStatus::memory_fault);
    CHECK(lifecycle.State(61).status ==
          ogplay::runtime::GuestThreadStatus::exited);

    lifecycle.Register(62);
    lifecycle.SetClearChildTid(62,
                               ogplay::memory::GuestAddress{0x20001U});
    lifecycle.RequestExit(62, 0);
    CHECK(lifecycle.CompleteExit(62, bus, futex).cleanup ==
          ogplay::runtime::GuestThreadCleanupStatus::invalid_address);
}

TEST_CASE("host failure after child exit can still stop the live process group") {
    using namespace ogplay::runtime;
    GuestThreadLifecycle lifecycle;
    lifecycle.Register(1); lifecycle.Register(2);
    lifecycle.RequestExit(2, 0);
    static_cast<void>(lifecycle.CompleteExit(2));
    CHECK_THROWS_AS(lifecycle.RequestExitGroup(2, -1,
        {.origin = GuestThreadExitOrigin::syscall_exit_group, .requesting_thread_id = 2}),
        GuestThreadLifecycleError);
    lifecycle.RequestExitGroup(2, -1);
    CHECK(lifecycle.State(1).status == GuestThreadStatus::exit_requested);
    CHECK(lifecycle.State(1).exit_request.requesting_thread_id == 2);
    CHECK(lifecycle.State(2).status == GuestThreadStatus::exited);
    CHECK(lifecycle.State(2).exit_code == 0);
}

TEST_CASE("guest CPU time accounts nested execution syscall and off-CPU scopes") {
    using namespace ogplay;
    runtime::GuestThreadLifecycle threads;
    std::uint64_t now{};
    threads.SetCpuTimeClock([&] { return now; });
    threads.Register(1);
    threads.RegisterChild(1, 2, memory::GuestAddress{}, memory::GuestAddress{});
    CHECK(threads.CpuTime(2).run_ns == 0);
    {
        base::CpuTimeBinding running(threads.CpuTimeAccount(1));
        now += 12'000'000;
        {
            base::CpuTimeBinding nested(threads.CpuTimeAccount(1));
            base::SystemCpuScope syscall;
            now += 8'000'000;
            {
                base::OffCpuScope off;
                now += 20'000'000;
                {
                    base::OffCpuScope nested_off;
                    now += 4'000'000;
                }
            }
        }
        now += 3'000'000;
        const auto time = threads.CpuTime(1);
        CHECK(time.run_ns == 23'000'000);
        CHECK(time.user_ns == 15'000'000);
        CHECK(time.system_ns == 8'000'000);
        CHECK(threads.CpuTime().run_ns == time.run_ns);
    }
    now += 100'000'000;  // A host thread outside guest execution is not on CPU.
    CHECK(threads.CpuTime(1).run_ns == 23'000'000);
    {
        base::CpuTimeBinding child(threads.CpuTimeAccount(2));
        now += 9'000'000;
        threads.RequestExit(2, 0);
        static_cast<void>(threads.CompleteExit(2));
        now += 10'000'000;  // Finished accounts cannot acquire more time while unwinding.
    }
    CHECK(threads.CpuTime().run_ns == 32'000'000);
    static_cast<void>(threads.Reap(2));
    CHECK(threads.CpuTime().run_ns == 32'000'000);
    CHECK_FALSE(threads.CpuTimeAccount(2));
    const auto ticks = threads.CpuTicks(1);
    CHECK(ticks.user == 3);
    CHECK(ticks.system == 2);
}

TEST_CASE("guest CPU tick scaling stays monotonic across ratios and long sessions") {
    using namespace ogplay;
    runtime::GuestThreadLifecycle threads;
    std::uint64_t now{};
    threads.SetCpuTimeClock([&] { return now; });
    threads.Register(1);
    base::CpuTimeBinding running(threads.CpuTimeAccount(1));
    now = 12'000'000;
    CHECK(threads.CpuTicks(1).user == 3);
    {
        base::SystemCpuScope system;
        now += 8'000'000;
        CHECK(threads.CpuTicks(1).system == 2);
    }
    auto previous = threads.CpuTicks(1);
    for (int i = 0; i < 8; ++i) {
        base::SystemCpuScope system;
        now += 1'000'000;
        const auto ticks = threads.CpuTicks(1);
        CHECK(ticks.user >= previous.user);
        CHECK(ticks.system >= previous.system);
        previous = ticks;
    }
    // This forces the scale product past 64 bits; the result remains exact.
    now += 4'000'000'000'000'000;
    const auto ticks = threads.CpuTicks(1);
    CHECK(ticks.user == 1'000'000'003);
    CHECK(ticks.system == 4);
    const auto before = threads.CpuTime(1).run_ns;
    --now;  // Clock rollback cannot subtract already accumulated time.
    CHECK(threads.CpuTime(1).run_ns == before);
}
