#include <doctest/doctest.h>
#include "ogplay/base/cpu_time.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "ogplay/cpu/futex.h"
#include "ogplay/hal/thread.h"
#include "ogplay/memory/address_space.h"
#include "ogplay/memory/bus.h"

TEST_CASE("futex wait wake provides exact multi-thread synchronization") {
    constexpr std::size_t kThreadCount = 16;
    const ogplay::memory::GuestAddress address{0x20000};
    ogplay::memory::AddressSpace memory;
    memory.Map({address, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 7);
    ogplay::cpu::FutexTable futex;
    std::atomic_size_t awoken{};
    std::array<std::unique_ptr<ogplay::hal::HostThread>, kThreadCount> threads;

    for (std::size_t index = 0; index < threads.size(); ++index) {
        threads[index] = ogplay::hal::StartHostThread([&, index] {
            if (futex.Wait(bus, address, 7, index + 1) ==
                ogplay::cpu::FutexWaitResult::awoken) {
                awoken.fetch_add(1);
            }
        });
    }
    for (std::size_t attempt = 0;
         attempt < 100'000 && futex.WaiterCount(address) != kThreadCount;
         ++attempt) {
        std::this_thread::yield();
    }
    const auto all_waiting = futex.WaiterCount(address) == kThreadCount;
    if (!all_waiting) {
        static_cast<void>(futex.Wake(address,
                                     std::numeric_limits<std::size_t>::max()));
    }
    REQUIRE(all_waiting);

    bus.Write32(address, 8);
    CHECK(futex.Wake(address, 5) == 5);
    for (std::size_t attempt = 0; attempt < 100'000 && awoken.load() != 5;
         ++attempt) {
        std::this_thread::yield();
    }
    CHECK(awoken.load() == 5);
    CHECK(futex.Wake(address, std::numeric_limits<std::size_t>::max()) == 11);
    for (auto& thread : threads) thread->Join();
    CHECK(awoken.load() == kThreadCount);
    CHECK(futex.WaiterCount(address) == 0);
}

TEST_CASE("futex mismatch and invalid addresses fail without sleeping") {
    const ogplay::memory::GuestAddress address{0x20000};
    ogplay::memory::AddressSpace memory;
    memory.Map({address, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 9);
    ogplay::cpu::FutexTable futex;

    CHECK(futex.Wait(bus, address, 8, 77) ==
          ogplay::cpu::FutexWaitResult::value_mismatch);
    CHECK(futex.WaiterCount(address) == 0);
    CHECK(futex.Wake(address, 1) == 0);
    const auto wait = [&](const ogplay::memory::GuestAddress wait_address) {
        static_cast<void>(futex.Wait(bus, wait_address, 9, 77));
    };
    const auto wake = [&](const ogplay::memory::GuestAddress wake_address) {
        static_cast<void>(futex.Wake(wake_address, 1));
    };
    CHECK_THROWS_AS(wait(address.Add(1)), std::invalid_argument);
    CHECK_THROWS_AS(wake(address.Add(2)), std::invalid_argument);
    CHECK_THROWS_AS(wait(ogplay::memory::GuestAddress{0x30000}),
                    ogplay::memory::MemoryFault);
}

TEST_CASE("futex wake all releases current waiters without arming future waits") {
    const ogplay::memory::GuestAddress address{0x20000};
    ogplay::memory::AddressSpace memory;
    memory.Map({address, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 11);
    ogplay::cpu::FutexTable futex;
    std::atomic_bool first_finished{};
    auto first = ogplay::hal::StartHostThread([&] {
        first_finished = futex.Wait(bus, address, 11, 1) ==
                         ogplay::cpu::FutexWaitResult::awoken;
    });
    for (std::size_t attempt = 0;
         attempt < 100'000 && futex.WaiterCount(address) != 1; ++attempt) {
        std::this_thread::yield();
    }
    const auto first_waiting = futex.WaiterCount(address) == 1;
    if (!first_waiting) static_cast<void>(futex.WakeAll());
    REQUIRE(first_waiting);
    CHECK(futex.WakeAll() == 1);
    CHECK(futex.WaiterCount(address) == 0);
    CHECK(futex.WakeAll() == 0);

    std::atomic_bool future_finished{};
    auto future = ogplay::hal::StartHostThread([&] {
        future_finished = futex.Wait(bus, address, 11, 2) ==
                          ogplay::cpu::FutexWaitResult::awoken;
    });
    for (std::size_t attempt = 0;
         attempt < 100'000 && futex.WaiterCount(address) != 1; ++attempt) {
        std::this_thread::yield();
    }
    const auto future_waiting = futex.WaiterCount(address) == 1;
    if (!future_waiting) static_cast<void>(futex.WakeAll());
    REQUIRE(future_waiting);
    first->Join();
    CHECK(first_finished.load());
    CHECK(futex.WaiterCount(address) == 1);
    CHECK_FALSE(future_finished.load());
    CHECK(futex.WakeAll() == 1);
    future->Join();
    CHECK(future_finished.load());
}

TEST_CASE("futex interrupt releases current waiters and rejects future waits") {
    const ogplay::memory::GuestAddress address{0x20000};
    ogplay::memory::AddressSpace memory;
    memory.Map({address, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 13);
    ogplay::cpu::FutexTable futex;
    std::atomic<ogplay::cpu::FutexWaitResult> result{
        ogplay::cpu::FutexWaitResult::awoken};
    auto waiter = ogplay::hal::StartHostThread([&] {
        result = futex.Wait(bus, address, 13, 1);
    });
    for (std::size_t attempt = 0;
         attempt < 100'000 && futex.WaiterCount(address) != 1; ++attempt) {
        std::this_thread::yield();
    }
    const auto waiting = futex.WaiterCount(address) == 1;
    if (!waiting) static_cast<void>(futex.WakeAll());
    REQUIRE(waiting);

    CHECK(futex.InterruptAll() == 1);
    waiter->Join();
    CHECK(result.load() ==
          ogplay::cpu::FutexWaitResult::interrupted_after_wait);
    CHECK(futex.WaiterCount(address) == 0);
    CHECK(futex.Wake(address, 1) == 0);
    CHECK(futex.WakeAll() == 0);
    CHECK(futex.Wait(bus, address, 13, 2) ==
          ogplay::cpu::FutexWaitResult::interrupted);
    CHECK(futex.Wait(bus, address, 12, 2) ==
          ogplay::cpu::FutexWaitResult::value_mismatch);
}

TEST_CASE("futex diagnostic snapshot exposes a wait set and wake history") {
    const ogplay::memory::GuestAddress address{0x24000};
    ogplay::memory::AddressSpace memory;
    memory.Map({address, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    ogplay::memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 21);
    ogplay::cpu::FutexTable futex;
    auto waiter = ogplay::hal::StartHostThread([&] {
        static_cast<void>(futex.Wait(bus, address, 21, 77));
    });
    for (std::size_t attempt = 0;
         attempt < 100'000 && futex.WaiterCount(address) != 1; ++attempt) {
        std::this_thread::yield();
    }
    REQUIRE(futex.WaiterCount(address) == 1);
    const auto waiting = futex.TrySnapshot();
    REQUIRE(waiting.complete);
    REQUIRE(waiting.addresses.size() == 1U);
    REQUIRE(waiting.addresses.front().waiters.size() == 1U);
    CHECK(waiting.addresses.front().waiters.front().thread_id == 77U);
    CHECK(waiting.addresses.front().waiters.front().expected == 21U);
    CHECK_FALSE(waiting.addresses.front().waiters.front().timed);
    CHECK(futex.Wake(address, 1U) == 1U);
    waiter->Join();
    const auto woken = futex.TrySnapshot();
    REQUIRE(woken.addresses.size() == 1U);
    CHECK(woken.addresses.front().wake_count == 1U);
    CHECK(woken.addresses.front().waiters.empty());
}

namespace {

using FutexResult = ogplay::cpu::FutexWaitResult;
using namespace std::chrono_literals;

struct FutexFixture {
    const ogplay::memory::GuestAddress address{0x20000};
    ogplay::memory::AddressSpace memory;
    ogplay::memory::CheckedMemoryBus bus{memory};
    ogplay::cpu::FutexTable futex;

    FutexFixture() {
        memory.Map({address, memory.PageSize()},
                   ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
        bus.Write32(address, 7);
    }
};

template <typename Predicate>
bool AwaitFutex(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

}  // namespace

TEST_CASE("futex late waiters cannot steal an earlier wake") {
    FutexFixture f;
    for (int iteration = 0; iteration < 200; ++iteration) {
        std::atomic<FutexResult> first_result{FutexResult::timed_out};
        std::atomic_bool second_finished{};
        FutexResult second_result{FutexResult::timed_out};
        auto first = ogplay::hal::StartHostThread([&] { first_result = f.futex.Wait(f.bus, f.address, 7, 1, 2s); });
        CHECK(AwaitFutex([&] { return f.futex.WaiterCount(f.address) == 1; }));
        CHECK(f.futex.Wake(f.address, 1) == 1);
        CHECK(f.futex.WaiterCount(f.address) == 0);
        auto second = ogplay::hal::StartHostThread([&] {
            second_result = f.futex.Wait(f.bus, f.address, 7, 2, 2s);
            second_finished = true;
        });
        CHECK(AwaitFutex([&] { return f.futex.WaiterCount(f.address) == 1; }));
        first->Join();
        CHECK(first_result.load() == FutexResult::awoken);
        CHECK(f.futex.WaiterCount(f.address) == 1);
        CHECK_FALSE(second_finished.load());
        CHECK(f.futex.Wake(f.address, 1) == 1);
        second->Join();
        CHECK(second_result == FutexResult::awoken);
    }
}

TEST_CASE("futex wake selects queued waiters in FIFO order") {
    FutexFixture f;
    std::array<std::atomic_bool, 3> finished{};
    std::array<FutexResult, 3> results{};
    std::array<std::unique_ptr<ogplay::hal::HostThread>, 3> threads;
    for (std::size_t index = 0; index < threads.size(); ++index) {
        threads[index] = ogplay::hal::StartHostThread([&, index] {
            // Repeated IDs deliberately verify that removal uses node identity.
            results[index] = f.futex.Wait(f.bus, f.address, 7, 1, 2s);
            finished[index] = true;
        });
        CHECK(AwaitFutex([&] { return f.futex.WaiterCount(f.address) == index + 1; }));
    }
    CHECK(f.futex.Wake(f.address, 0) == 0);
    CHECK(f.futex.Wake(f.address, 2) == 2);
    CHECK(f.futex.WaiterCount(f.address) == 1);
    CHECK(AwaitFutex([&] { return finished[0].load() && finished[1].load(); }));
    CHECK_FALSE(finished[2].load());
    CHECK(f.futex.Wake(f.address, 2) == 1);
    for (auto& thread : threads)
        thread->Join();
    for (const auto result : results)
        CHECK(result == FutexResult::awoken);
    CHECK(f.futex.Wake(f.address, 1) == 0);
    const auto snapshot = f.futex.TrySnapshot();
    REQUIRE(snapshot.addresses.size() == 1);
    CHECK(snapshot.addresses.front().wake_count == 3);
    CHECK(snapshot.addresses.front().wake_tokens == 0);
}

TEST_CASE("futex wake and timeout races agree with the counted wake") {
    FutexFixture f;
    std::size_t total_wakes{};
    for (int iteration = 0; iteration < 120; ++iteration) {
        FutexResult result{FutexResult::awoken};
        std::atomic_bool entered{};
        auto waiter = ogplay::hal::StartHostThread([&] {
            result = f.futex.Wait(f.bus, f.address, 7, 1, 1ms, [&] {
                entered = true;
                return false;
            });
        });
        CHECK(AwaitFutex([&] { return entered.load(); }));
        if (iteration % 3 != 0) std::this_thread::sleep_for(iteration % 3 == 1 ? 900us : 1100us);
        const auto count = f.futex.Wake(f.address, 1);
        total_wakes += count;
        waiter->Join();
        CHECK(result == (count == 1 ? FutexResult::awoken : FutexResult::timed_out));
        CHECK(f.futex.WaiterCount(f.address) == 0);
        const auto snapshot = f.futex.TrySnapshot();
        if (!snapshot.addresses.empty()) {
            CHECK(snapshot.addresses.front().wake_count == total_wakes);
            CHECK(snapshot.addresses.front().wake_tokens == 0);
        }
    }
}

TEST_CASE("futex counted wake wins over a pending predicate interrupt") {
    FutexFixture f;
    std::size_t total_wakes{};
    for (int iteration = 0; iteration < 120; ++iteration) {
        std::atomic_bool interrupted{};
        FutexResult result{FutexResult::timed_out};
        auto waiter = ogplay::hal::StartHostThread(
            [&] { result = f.futex.Wait(f.bus, f.address, 7, 1, 2s, [&] { return interrupted.load(); }); });
        CHECK(AwaitFutex([&] { return f.futex.WaiterCount(f.address) == 1; }));
        interrupted = true;
        // Without NotifyWaiters the waiter only observes the predicate after WAKE.
        // Alternate with a true race where notification may remove the waiter first.
        std::unique_ptr<ogplay::hal::HostThread> notifier;
        if (iteration % 2 != 0) notifier = ogplay::hal::StartHostThread([&] { f.futex.NotifyWaiters(); });
        const auto count = f.futex.Wake(f.address, 1);
        total_wakes += count;
        if (notifier) notifier->Join();
        waiter->Join();
        CHECK(result == (count == 1 ? FutexResult::awoken : FutexResult::interrupted_after_wait));
        CHECK(f.futex.WaiterCount(f.address) == 0);
        const auto snapshot = f.futex.TrySnapshot();
        REQUIRE(snapshot.addresses.size() == 1);
        CHECK(snapshot.addresses.front().wake_count == total_wakes);
        CHECK(snapshot.addresses.front().wake_tokens == 0);
    }
}

TEST_CASE("futex sticky interrupt takes priority over an already counted wake") {
    FutexFixture f;
    std::atomic_bool pause_on_resume{};
    std::atomic_bool paused{};
    std::atomic_bool resume{};
    FutexResult result{FutexResult::awoken};
    auto waiter = ogplay::hal::StartHostThread([&] {
        result = f.futex.Wait(f.bus, f.address, 7, 1, 2s, [&] {
            if (pause_on_resume.load()) {
                paused = true;
                static_cast<void>(AwaitFutex([&] { return resume.load(); }));
            }
            return false;
        });
    });
    CHECK(AwaitFutex([&] { return f.futex.WaiterCount(f.address) == 1; }));
    pause_on_resume = true;
    CHECK(f.futex.Wake(f.address, 1) == 1);
    CHECK(AwaitFutex([&] { return paused.load(); }));
    std::size_t interrupt_count{};
    auto interrupter = ogplay::hal::StartHostThread([&] { interrupt_count = f.futex.InterruptAll(); });
    // A different address can observe sticky publication while the resumed
    // waiter holds its queue mutex, before InterruptAll can notify that queue.
    CHECK(AwaitFutex([&] { return f.futex.Wait(f.bus, f.address.Add(4), 0, 2, 0ns) == FutexResult::interrupted; }));
    resume = true;
    waiter->Join();
    interrupter->Join();
    CHECK(interrupt_count <= 1);
    CHECK(result == FutexResult::interrupted_after_wait);
    CHECK(f.futex.Wake(f.address, 1) == 0);
    const auto snapshot = f.futex.TrySnapshot();
    REQUIRE(snapshot.addresses.size() == 1);
    CHECK(snapshot.addresses.front().wake_count == 1);
    CHECK(snapshot.addresses.front().wake_tokens == 0);
    CHECK(snapshot.addresses.front().waiters.empty());
}

TEST_CASE("futex predicate notification does not count as a wake") {
    FutexFixture f;
    std::atomic_bool interrupted{};
    std::atomic_bool finished{};
    std::atomic_size_t predicate_checks{};
    FutexResult result{FutexResult::awoken};
    auto waiter = ogplay::hal::StartHostThread([&] {
        result = f.futex.Wait(f.bus, f.address, 7, 1, 2s, [&] {
            ++predicate_checks;
            return interrupted.load();
        });
        finished = true;
    });
    CHECK(AwaitFutex([&] { return f.futex.WaiterCount(f.address) == 1; }));
    const auto checks = predicate_checks.load();
    f.futex.NotifyWaiters();
    CHECK(AwaitFutex([&] { return predicate_checks.load() > checks; }));
    CHECK_FALSE(finished.load());
    CHECK(f.futex.WaiterCount(f.address) == 1);
    interrupted = true;
    f.futex.NotifyWaiters();
    waiter->Join();
    CHECK(result == FutexResult::interrupted_after_wait);
    const auto snapshot = f.futex.TrySnapshot();
    for (const auto& entry : snapshot.addresses) {
        CHECK(entry.wake_count == 0);
        CHECK(entry.wake_tokens == 0);
    }
}

TEST_CASE("futex bionic condition broadcasts sustain contended readers and writers") {
    FutexFixture f;
    const auto cond = f.address.Add(4);
    const auto locks = f.address.Add(8);
    const auto writer = f.address.Add(12);
    const auto pending_readers = f.address.Add(16);
    const auto pending_writers = f.address.Add(20);
    std::mutex state_mutex;
    constexpr std::size_t kThreads = 6;
    constexpr std::size_t kRounds = 400;
    std::atomic_size_t completed{};
    std::atomic_size_t timeouts{};
    std::atomic_size_t invalid_results{};
    std::atomic_size_t condition_waits{};
    std::atomic_size_t active_readers{};
    std::atomic_size_t active_writers{};
    std::atomic_size_t exclusion_failures{};
    std::atomic_size_t ready{};
    std::atomic_bool start{};
    std::array<std::unique_ptr<ogplay::hal::HostThread>, kThreads> threads;
    for (std::size_t index = 0; index < kThreads; ++index) {
        threads[index] = ogplay::hal::StartHostThread([&, index] {
            const bool writing = index < 2;
            const auto tid = static_cast<std::uint32_t>(index + 1);
            const auto pending = writing ? pending_writers : pending_readers;
            ++ready;
            while (!start.load())
                std::this_thread::yield();
            for (std::size_t round = 0; round < kRounds; ++round) {
                std::unique_lock lock(state_mutex);
                const auto can_acquire = [&] {
                    return writing ? f.bus.Read32(locks) == 0
                                   : f.bus.Read32(writer) == 0 && f.bus.Read32(pending_writers) == 0;
                };
                if (!can_acquire()) {
                    f.bus.Write32(pending, f.bus.Read32(pending) + 1);
                    do {
                        // API19 cond_wait samples the sequence before unlocking.
                        const auto expected = f.bus.Read32(cond);
                        lock.unlock();
                        ++condition_waits;
                        const auto result = f.futex.Wait(f.bus, cond, expected, tid, 200ms);
                        if (result == FutexResult::timed_out)
                            ++timeouts;
                        else if (result != FutexResult::awoken && result != FutexResult::value_mismatch)
                            ++invalid_results;
                        lock.lock();
                    } while (!can_acquire());
                    f.bus.Write32(pending, f.bus.Read32(pending) - 1);
                }
                f.bus.Write32(locks, f.bus.Read32(locks) + 1);
                if (writing) f.bus.Write32(writer, tid);
                lock.unlock();
                if (writing) {
                    if (active_writers.fetch_add(1) != 0 || active_readers.load() != 0) ++exclusion_failures;
                } else {
                    ++active_readers;
                    if (active_writers.load() != 0) ++exclusion_failures;
                }
                std::this_thread::yield();
                if (writing)
                    --active_writers;
                else
                    --active_readers;
                lock.lock();
                f.bus.Write32(locks, f.bus.Read32(locks) - 1);
                if (f.bus.Read32(locks) == 0) {
                    f.bus.Write32(writer, 0);
                    if (f.bus.Read32(pending_readers) != 0 || f.bus.Read32(pending_writers) != 0) {
                        // API19 __pthread_cond_pulse decrements by two using CAS,
                        // then broadcasts; the sequence also closes the pre-enqueue gap.
                        auto value = f.bus.Read32(cond);
                        while (!f.bus.CompareExchange32(cond, value, value - 2))
                            value = f.bus.Read32(cond);
                        static_cast<void>(f.futex.Wake(cond, std::numeric_limits<std::size_t>::max()));
                    }
                }
                ++completed;
            }
        });
    }
    CHECK(AwaitFutex([&] { return ready.load() == kThreads; }));
    start = true;
    for (auto& thread : threads)
        thread->Join();
    CHECK(completed.load() == kThreads * kRounds);
    CHECK(condition_waits.load() > 0);
    CHECK(timeouts.load() == 0);
    CHECK(invalid_results.load() == 0);
    CHECK(exclusion_failures.load() == 0);
    CHECK(f.futex.WaiterCount(cond) == 0);
    CHECK(f.bus.Read32(locks) == 0);
    CHECK(f.bus.Read32(writer) == 0);
    CHECK(f.bus.Read32(pending_readers) == 0);
    CHECK(f.bus.Read32(pending_writers) == 0);
}

TEST_CASE("futex WAIT excludes blocked unified Clock time from guest CPU accounting") {
    using namespace ogplay;
    const memory::GuestAddress address{0x20000};
    memory::AddressSpace memory;
    memory.Map({address, memory.PageSize()}, memory::PageProtection::read | memory::PageProtection::write);
    memory::CheckedMemoryBus bus(memory);
    bus.Write32(address, 7);
    cpu::FutexTable futex;
    std::atomic_uint64_t now{};
    auto account = std::make_shared<base::CpuTimeAccount>();
    account->SetClock([&] { return now.load(); });
    cpu::FutexWaitResult result{};
    std::thread worker([&] {
        base::CpuTimeBinding running(account);
        now += 5'000'000;
        result = futex.Wait(bus, address, 7, 1);
        now += 7'000'000;
    });
    for (std::size_t attempt = 0; attempt < 100'000 && futex.WaiterCount(address) != 1; ++attempt)
        std::this_thread::yield();
    const bool waiting = futex.WaiterCount(address) == 1;
    if (waiting) now += 100'000'000;
    CHECK(futex.Wake(address, 1) == 1);
    worker.join();
    REQUIRE(waiting);
    CHECK(result == cpu::FutexWaitResult::awoken);
    CHECK(account->Sample().run_ns == 12'000'000);
}
