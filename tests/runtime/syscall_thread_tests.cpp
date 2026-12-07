#include "ogplay/runtime/common/guest_address_layout.h"
#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>

#include "ogplay/cpu/cpu.h"
#include "ogplay/runtime/syscall/syscall.h"

TEST_CASE("Android futex syscall waits wakes and reports Linux errors") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestRange page{ogplay::memory::GuestAddress{0x10000}, memory.PageSize()};
    memory.Map(page, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus{memory};
    bus.Write32(ogplay::memory::GuestAddress{0x10000}, 7);
    ogplay::cpu::FutexTable futex;
    ogplay::runtime::BindAndroidThreadSyscalls(dispatcher, futex, bus,
                                               [](std::uint64_t thread) -> std::optional<std::chrono::nanoseconds> {
                                                   if (thread == 41) return std::chrono::nanoseconds{0};
                                                   return std::nullopt;
                                               });

    ogplay::runtime::A32SyscallFrame mismatch;
    mismatch.number = 240;
    mismatch.arguments[0] = 0x10000;
    mismatch.arguments[1] = 0;
    mismatch.arguments[2] = 8;
    const auto mismatch_outcome = dispatcher.DispatchOutcome(mismatch);
    CHECK(mismatch_outcome.return_value == -11);
    CHECK(mismatch_outcome.progress == ogplay::runtime::SupervisorCallProgress::handled_idle);

    bus.Write32(ogplay::memory::GuestAddress{0x10020}, 0U);
    bus.Write32(ogplay::memory::GuestAddress{0x10024}, 0U);
    auto timed = mismatch;
    timed.arguments[2] = 7;
    timed.arguments[3] = 0x10020;
    CHECK(dispatcher.DispatchOutcome(timed).progress == ogplay::runtime::SupervisorCallProgress::handled_idle);
    bus.Write32(ogplay::memory::GuestAddress{0x10024}, 1U);
    CHECK(dispatcher.DispatchOutcome(timed).progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);

    auto bounded = mismatch;
    bounded.arguments[2] = 7;
    bounded.thread_id = 41;
    CHECK(dispatcher.Dispatch(bounded) == -110);  // No guest timeout, but the cleanup budget expired.

    std::atomic<std::int32_t> wait_result{-999};
    std::thread waiter{[&] {
        auto wait = mismatch;
        wait.arguments[2] = 7;
        wait.thread_id = 42;
        wait_result = dispatcher.Dispatch(wait);
    }};
    for (std::size_t attempt = 0; attempt < 100000 && futex.WaiterCount(ogplay::memory::GuestAddress{0x10000}) == 0;
         ++attempt) {
        std::this_thread::yield();
    }
    REQUIRE(futex.WaiterCount(ogplay::memory::GuestAddress{0x10000}) == 1);
    auto wake = mismatch;
    wake.arguments[1] = 1 | 128;
    wake.arguments[2] = 1;
    const auto wake_outcome = dispatcher.DispatchOutcome(wake);
    CHECK(wake_outcome.return_value == 1);
    CHECK(wake_outcome.progress == ogplay::runtime::SupervisorCallProgress::handled_idle);
    waiter.join();
    CHECK(wait_result == 0);

    std::atomic<ogplay::runtime::SupervisorCallProgress> interrupted_progress{
        ogplay::runtime::SupervisorCallProgress::handled_idle};
    std::thread interrupted_waiter{[&] {
        auto wait = mismatch;
        wait.arguments[2] = 7;
        wait.thread_id = 43;
        const auto outcome = dispatcher.DispatchOutcome(wait);
        wait_result = outcome.return_value;
        interrupted_progress = outcome.progress;
    }};
    for (std::size_t attempt = 0; attempt < 100000 && futex.WaiterCount(ogplay::memory::GuestAddress{0x10000}) == 0;
         ++attempt) {
        std::this_thread::yield();
    }
    REQUIRE(futex.WaiterCount(ogplay::memory::GuestAddress{0x10000}) == 1);
    CHECK(futex.InterruptAll() == 1);
    interrupted_waiter.join();
    CHECK(wait_result == -4);
    CHECK(interrupted_progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);
    CHECK(dispatcher.Dispatch(mismatch) == -11);
    mismatch.arguments[2] = 7;
    const auto preinterrupted = dispatcher.DispatchOutcome(mismatch);
    CHECK(preinterrupted.return_value == -4);
    CHECK(preinterrupted.progress == ogplay::runtime::SupervisorCallProgress::handled_idle);

    mismatch.arguments[0] = 0x10001;
    CHECK(dispatcher.Dispatch(mismatch) == -22);
    mismatch.arguments[0] = 0x20000;
    CHECK(dispatcher.Dispatch(mismatch) == -14);
    mismatch.arguments[0] = 0x10000;
    mismatch.arguments[3] = 0x20000;
    CHECK(dispatcher.Dispatch(mismatch) == -14);
}

TEST_CASE("Android futex reports only elapsed timeouts to the clock owner") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestRange page{ogplay::memory::GuestAddress{0x10000}, memory.PageSize()};
    memory.Map(page, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus{memory};
    bus.Write32(ogplay::memory::GuestAddress{0x10000}, 7);
    ogplay::cpu::FutexTable futex;
    std::mutex reports_mutex;
    std::vector<std::pair<std::uint64_t, std::chrono::nanoseconds>> reports;
    ogplay::runtime::BindAndroidThreadSyscalls(dispatcher, futex, bus, {},
                                               [&](std::uint64_t thread, std::chrono::nanoseconds waited) {
                                                   const std::scoped_lock lock(reports_mutex);
                                                   reports.emplace_back(thread, waited);
                                               });

    ogplay::runtime::A32SyscallFrame wait;
    wait.number = 240;
    wait.thread_id = 1;
    wait.arguments[0] = 0x10000;
    wait.arguments[2] = 7;
    wait.arguments[3] = 0x10020;
    // A timed wait loop on the clock driver must see its timeout pass.
    bus.Write32(ogplay::memory::GuestAddress{0x10020}, 0U);
    bus.Write32(ogplay::memory::GuestAddress{0x10024}, 3'000'000U);
    CHECK(dispatcher.Dispatch(wait) == -110);
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].first == 1U);
    CHECK(reports[0].second == std::chrono::milliseconds(3));

    // Zero timeouts, value mismatches and woken waits do not advance the clock.
    bus.Write32(ogplay::memory::GuestAddress{0x10024}, 0U);
    CHECK(dispatcher.Dispatch(wait) == -110);
    auto mismatch = wait;
    mismatch.arguments[2] = 8;
    CHECK(dispatcher.Dispatch(mismatch) == -11);
    bus.Write32(ogplay::memory::GuestAddress{0x10020}, 10U);
    std::atomic<std::int32_t> woken{-999};
    std::thread waiter{[&] { woken = dispatcher.Dispatch(wait); }};
    for (std::size_t attempt = 0; attempt < 100000 && futex.WaiterCount(ogplay::memory::GuestAddress{0x10000}) == 0;
         ++attempt)
        std::this_thread::yield();
    REQUIRE(futex.WaiterCount(ogplay::memory::GuestAddress{0x10000}) == 1);
    auto wake = wait;
    wake.arguments[1] = 1;
    wake.arguments[2] = 1;
    CHECK(dispatcher.Dispatch(wake) == 1);
    waiter.join();
    CHECK(woken == 0);
    CHECK(reports.size() == 1);
}

TEST_CASE("ARM set_tls updates only the current guest thread pointer") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::cpu::A32State state;
    state.SetThreadId(42);
    ogplay::memory::AddressSpace memory;
    memory.Map({ogplay::memory::GuestAddress{0x12000U}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write |
                   ogplay::memory::PageProtection::execute);
    ogplay::runtime::BindAndroidArmPrivateSyscalls(
        dispatcher, memory, [&state](const std::uint64_t thread_id, const ogplay::memory::GuestAddress value) {
            if (thread_id != state.ThreadId()) return false;
            if (value.Value() == UINT32_MAX) {
                throw std::invalid_argument("reserved test pointer");
            }
            state.SetThreadPointer(value);
            return true;
        });

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 0x0f0005U;
    frame.thread_id = 42;
    frame.arguments[0] = 0x72000000U;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(state.ThreadPointer() == ogplay::memory::GuestAddress{0x72000000U});
    frame.number = 0x0f0002U;
    frame.arguments = {0x12010U, 0x12020U, 0U};
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[0] = 0x22000U;
    frame.arguments[1] = 0x22010U;
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.arguments[0] = 0x12020U;
    frame.arguments[1] = 0x12010U;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.number = 0x0f0005U;
    frame.thread_id = 43;
    CHECK(dispatcher.Dispatch(frame) == -3);
    frame.thread_id = 0;
    CHECK(dispatcher.Dispatch(frame) == -3);
    frame.thread_id = 42;
    frame.arguments[0] = UINT32_MAX;
    CHECK(dispatcher.Dispatch(frame) == -22);
    CHECK_THROWS_AS(ogplay::runtime::BindAndroidArmPrivateSyscalls(dispatcher, memory, {}),
                    ogplay::runtime::SyscallError);
}

TEST_CASE("thread lifecycle syscalls request exit and retain clear child tid") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(41);
    lifecycle.Register(42);
    ogplay::runtime::BindAndroidThreadLifecycleSyscalls(dispatcher, lifecycle);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 256;
    frame.thread_id = 42;
    frame.arguments[0] = 0x10020U;
    CHECK(dispatcher.Dispatch(frame) == 42);
    CHECK(lifecycle.State(42).clear_child_tid == ogplay::memory::GuestAddress{0x10020U});
    frame.number = 1;
    frame.arguments[0] = 3;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(lifecycle.State(42).status == ogplay::runtime::GuestThreadStatus::exit_requested);
    CHECK(lifecycle.State(42).exit_code == 3);

    frame.number = 248;
    frame.thread_id = 41;
    frame.arguments[0] = 9;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(lifecycle.State(41).exit_code == 9);
    CHECK(lifecycle.State(42).exit_code == 9);
    frame.thread_id = 99;
    CHECK(dispatcher.Dispatch(frame) == -3);
}

TEST_CASE("ARM clone decodes pthread arguments at an explicit spawn boundary") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    std::optional<ogplay::runtime::GuestThreadCloneRequest> captured;
    ogplay::runtime::BindAndroidCloneSyscall(dispatcher,
                                             [&captured](const ogplay::runtime::GuestThreadCloneRequest& request) {
                                                 captured = request;
                                                 return 52;
                                             });

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 120;
    frame.thread_id = 41;
    ogplay::cpu::A32State parent_state;
    parent_state.SetThreadId(41);
    parent_state.SetRegister(ogplay::cpu::CoreRegister::pc, 0x20004U);
    parent_state.SetCpsr(0x20U);
    frame.cpu_state = parent_state;
    frame.arguments[0] = ogplay::runtime::kLinuxCloneVm | ogplay::runtime::kLinuxCloneFs |
                         ogplay::runtime::kLinuxCloneFiles | ogplay::runtime::kLinuxCloneSighand |
                         ogplay::runtime::kLinuxCloneThread | ogplay::runtime::kLinuxCloneSysvsem |
                         ogplay::runtime::kLinuxCloneSettls | ogplay::runtime::kLinuxCloneParentSettid |
                         ogplay::runtime::kLinuxCloneChildCleartid;
    frame.arguments[1] = 0x71001000U;
    frame.arguments[2] = 0x10020U;
    frame.arguments[3] = 0x72000000U;
    frame.arguments[4] = 0x10024U;
    CHECK(dispatcher.Dispatch(frame) == 52);
    REQUIRE(captured.has_value());
    CHECK(captured->parent_thread_id == 41);
    CHECK(captured->child_stack == ogplay::memory::GuestAddress{0x71001000U});
    CHECK(captured->parent_tid == ogplay::memory::GuestAddress{0x10020U});
    CHECK(captured->thread_pointer == ogplay::memory::GuestAddress{0x72000000U});
    CHECK(captured->child_tid == ogplay::memory::GuestAddress{0x10024U});
    CHECK(captured->parent_cpu_state.Register(ogplay::cpu::CoreRegister::pc) == 0x20004U);
    CHECK(captured->parent_cpu_state.State() == ogplay::cpu::ExecutionState::thumb);
}

TEST_CASE("ARM clone rejects unsupported shapes before spawning") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    std::size_t calls{};
    ogplay::runtime::BindAndroidCloneSyscall(dispatcher, [&calls](const ogplay::runtime::GuestThreadCloneRequest&) {
        ++calls;
        return 0;
    });
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 120;
    frame.thread_id = 41;
    ogplay::cpu::A32State parent_state;
    parent_state.SetThreadId(41);
    frame.cpu_state = parent_state;
    frame.arguments[0] = ogplay::runtime::kLinuxCloneVm | ogplay::runtime::kLinuxCloneFs |
                         ogplay::runtime::kLinuxCloneFiles | ogplay::runtime::kLinuxCloneSighand;
    frame.arguments[1] = 0x71001000U;
    CHECK(dispatcher.Dispatch(frame) == -95);
    frame.arguments[0] |= ogplay::runtime::kLinuxCloneThread;
    frame.arguments[1] = 0x71001004U;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[1] = 0x71001000U;
    frame.arguments[0] |= ogplay::runtime::kLinuxCloneParentSettid;
    frame.arguments[2] = 0x10001U;
    CHECK(dispatcher.Dispatch(frame) == -22);
    CHECK(calls == 0);
    frame.arguments[0] &= ~ogplay::runtime::kLinuxCloneParentSettid;
    frame.arguments[1] = 0x71001000U;
    frame.cpu_state.reset();
    CHECK(dispatcher.Dispatch(frame) == -22);
    CHECK_THROWS_AS(ogplay::runtime::BindAndroidCloneSyscall(dispatcher, {}), ogplay::runtime::SyscallError);
}

TEST_CASE("clone commit publishes Bionic TID TLS and lifecycle state") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress tid{0x10020U};
    memory.Map({ogplay::memory::GuestAddress{0x10000U}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(41);
    ogplay::runtime::GuestThreadCloneCommitter committer{lifecycle, memory};
    ogplay::runtime::GuestThreadCloneRequest request;
    request.parent_thread_id = 41;
    request.flags = ogplay::runtime::kLinuxCloneParentSettid | ogplay::runtime::kLinuxCloneSettls |
                    ogplay::runtime::kLinuxCloneChildCleartid;
    request.child_stack = ogplay::memory::GuestAddress{0x71001000U};
    request.parent_tid = tid;
    request.thread_pointer = ogplay::memory::GuestAddress{0x72000000U};
    request.child_tid = tid;
    CHECK(committer.Commit(request, 52) == 52);
    std::array<std::byte, 4> stored{};
    memory.Read(tid, stored);
    const std::array expected{std::byte{52}, std::byte{0}, std::byte{0}, std::byte{0}};
    CHECK(stored == expected);
    const auto child = lifecycle.State(52);
    CHECK(child.thread_pointer == ogplay::memory::GuestAddress{0x72000000U});
    CHECK(child.clear_child_tid == tid);
}

TEST_CASE("clone commit leaves the DexVM thread identity range to Java threads") {
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(41);
    ogplay::runtime::GuestThreadCloneCommitter committer{lifecycle, memory};
    ogplay::runtime::GuestThreadCloneRequest request;
    request.parent_thread_id = 41;
    for (const auto reserved : {ogplay::runtime::kDexVmThreadIdBegin, ogplay::runtime::kDexVmThreadIdEnd - 1U,
                                ogplay::runtime::kOpenSlesCallbackThreadId}) {
        CHECK(committer.Commit(request, reserved) == -11);  // EAGAIN: the allocator moves on
        CHECK_THROWS_AS(static_cast<void>(lifecycle.State(reserved)), ogplay::runtime::GuestThreadLifecycleError);
    }
    CHECK(committer.Commit(request, ogplay::runtime::kDexVmThreadIdEnd) ==
          static_cast<std::int32_t>(ogplay::runtime::kDexVmThreadIdEnd));
}

TEST_CASE("clone commit preflights all TID writes and rejects partial state") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress parent_tid{0x10020U};
    memory.Map({ogplay::memory::GuestAddress{0x10000U}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::array original{std::byte{0x63}, std::byte{0}, std::byte{0}, std::byte{0}};
    memory.Write(parent_tid, original);
    ogplay::runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(61);
    ogplay::runtime::GuestThreadCloneCommitter committer{lifecycle, memory};
    ogplay::runtime::GuestThreadCloneRequest request;
    request.parent_thread_id = 61;
    request.flags = ogplay::runtime::kLinuxCloneParentSettid | ogplay::runtime::kLinuxCloneChildSettid;
    request.parent_tid = parent_tid;
    request.child_tid = ogplay::memory::GuestAddress{0x20000U};
    CHECK(committer.Commit(request, 62) == -14);
    std::array<std::byte, 4> stored{};
    memory.Read(parent_tid, stored);
    CHECK(stored == original);
    CHECK_THROWS_AS(static_cast<void>(lifecycle.State(62)), ogplay::runtime::GuestThreadLifecycleError);

    request.flags = ogplay::runtime::kLinuxCloneSettls;
    request.parent_tid.reset();
    request.child_tid.reset();
    CHECK(committer.Commit(request, 62) == -22);
    lifecycle.RequestExit(61, 0);
    request.thread_pointer = ogplay::memory::GuestAddress{0x72000000U};
    CHECK(committer.Commit(request, 62) == -3);
}
