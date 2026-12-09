#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <optional>
#include <utility>

#include <chrono>
#include <cstdint>
#include <vector>

#include "ogplay/runtime/syscall/syscall.h"

TEST_CASE("Android ARM syscall baseline exposes identity and coverage") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(
        ledger, {.process_id = 42, .user_id = 10001, .group_id = 10002});
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 20;
    CHECK(dispatcher.Dispatch(frame) == 42);
    frame.number = 64;
    CHECK(dispatcher.Dispatch(frame) == ogplay::runtime::kGuestParentProcessId);
    frame.number = 199;
    CHECK(dispatcher.Dispatch(frame) == 10001);
    frame.number = 200;
    CHECK(dispatcher.Dispatch(frame) == 10002);
    frame.number = 224;
    frame.thread_id = 77;
    CHECK(dispatcher.Dispatch(frame) == 77);
    const auto coverage = dispatcher.Coverage();
    CHECK(coverage.declared >= 120);
    CHECK(coverage.implemented == 7);
    CHECK(coverage.declared_by_group.at(ogplay::runtime::SyscallGroup::file) > 20);
}

TEST_CASE("syscall progress table locks I/O and conservative defaults") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    dispatcher.Implement(3U, [](const ogplay::runtime::A32SyscallFrame&) { return 1; });
    dispatcher.Implement(4U, [](const ogplay::runtime::A32SyscallFrame&) { return 1; });
    dispatcher.Implement(180U, [](const ogplay::runtime::A32SyscallFrame&) { return 1; });
    dispatcher.Implement(181U, [](const ogplay::runtime::A32SyscallFrame&) { return 1; });
    ogplay::runtime::A32SyscallFrame frame;
    for (const auto number : {3U, 4U, 180U, 181U}) {
        frame.number = number;
        CHECK(dispatcher.DispatchOutcome(frame).progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);
    }
    frame.number = 20U;  // getpid
    CHECK(dispatcher.DispatchOutcome(frame).progress == ogplay::runtime::SupervisorCallProgress::handled_idle);
}

TEST_CASE("extended Android ARM syscall directory remains explicitly observable") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 220;
    frame.link_register = 0x2200U;
    CHECK(dispatcher.Dispatch(frame) == -ogplay::runtime::kLinuxEnosys);
    const auto hits = ledger.Unimplemented();
    REQUIRE(hits.size() == 1);
    CHECK(hits[0].id == "syscall.madvise");
    CHECK(hits[0].first_lr == 0x2200U);
    const auto coverage = dispatcher.Coverage();
    CHECK(coverage.declared >= 120);
    CHECK(coverage.declared_by_group.at(ogplay::runtime::SyscallGroup::signal) >= 8);
}

TEST_CASE("declared and unknown syscalls return ENOSYS and are observable") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 3;
    frame.link_register = 0x1234;
    CHECK(dispatcher.Dispatch(frame) == -ogplay::runtime::kLinuxEnosys);
    frame.number = 999;
    frame.link_register = 0x5678;
    CHECK(dispatcher.Dispatch(frame) == -ogplay::runtime::kLinuxEnosys);
    const auto hits = ledger.Unimplemented();
    REQUIRE(hits.size() == 2);
    CHECK(hits[0].id == "syscall.arm.999");
    CHECK(hits[0].first_lr == 0x5678);
    CHECK(hits[1].id == "syscall.read");
    CHECK(hits[1].first_lr == 0x1234);
}

TEST_CASE("syscall declarations reject duplicate numbers and empty handlers") {
    ogplay::base::CapabilityLedger ledger;
    ogplay::runtime::A32SyscallDispatcher dispatcher{ledger};
    dispatcher.Declare(1, "first", ogplay::runtime::SyscallGroup::process);
    CHECK_THROWS_AS(dispatcher.Declare(1, "second", ogplay::runtime::SyscallGroup::process),
                    ogplay::runtime::SyscallError);
    CHECK_THROWS_AS(dispatcher.Register(2, "empty", ogplay::runtime::SyscallGroup::process, {}),
                    ogplay::runtime::SyscallError);
}

TEST_CASE("syscall observer sees implemented and unimplemented results") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    std::vector<std::pair<std::uint32_t, std::int32_t>> observed;
    dispatcher.SetObserver([&observed](const ogplay::runtime::A32SyscallFrame& frame, const std::int32_t result) {
        observed.emplace_back(frame.number, result);
    });
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 20;
    CHECK(dispatcher.Dispatch(frame) == 1000);
    frame.number = 999;
    CHECK(dispatcher.Dispatch(frame) == -ogplay::runtime::kLinuxEnosys);
    CHECK(observed ==
          std::vector<std::pair<std::uint32_t, std::int32_t>>{{20, 1000}, {999, -ogplay::runtime::kLinuxEnosys}});
}

TEST_CASE("syscall diagnostic observer receives classified progress") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    dispatcher.Implement(3U, [](const ogplay::runtime::A32SyscallFrame&) { return 4; });
    std::optional<ogplay::runtime::A32SyscallOutcome> observed;
    dispatcher.SetDiagnosticObserver([&](const ogplay::runtime::A32SyscallFrame&,
                                         const ogplay::runtime::A32SyscallOutcome& outcome) { observed = outcome; });
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 3U;
    CHECK(dispatcher.Dispatch(frame) == 4);
    REQUIRE(observed.has_value());
    CHECK(observed->progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);
}

TEST_CASE("Android time syscalls use the unified clock and checked guest memory") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::hal::FixedStepClock clock{100, 1000};
    clock.AdvanceFrames(12);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestRange page{ogplay::memory::GuestAddress{0x10000}, memory.PageSize()};
    memory.Map(page, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::runtime::BindAndroidTimeSyscalls(dispatcher, clock, memory);

    const auto read32 = [&memory](const std::uint32_t address) {
        std::array<std::byte, 4> bytes{};
        memory.Read(ogplay::memory::GuestAddress{address}, bytes);
        std::uint32_t value{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[index]))
                     << static_cast<unsigned>(index * 8U);
        }
        return value;
    };

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 263;
    frame.arguments[0] = 1;
    frame.arguments[1] = 0x10000;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(read32(0x10000) == 1);
    CHECK(read32(0x10004) == 200000000);

    const auto cpu_id = [](std::uint32_t pid, std::uint32_t type, bool thread = false) {
        return (~pid << 3U) | (thread ? 4U : 0U) | type;
    };
    frame.thread_id = 42;
    frame.link_register = 0x1234;
    frame.number = 264;
    for (const auto id : {0U, 1U, 2U, 3U, 4U, 7U, 8U, 9U, cpu_id(0, 2), cpu_id(dispatcher.identity.process_id, 2),
                          cpu_id(42, 2, true)}) {
        CAPTURE(id);
        frame.arguments[0] = id;
        frame.arguments[1] = 0x10000;
        CHECK(dispatcher.Dispatch(frame) == 0);
        CHECK(read32(0x10000) == 0);
        CHECK(read32(0x10004) == 1);
        frame.arguments[1] = 0;
        CHECK(dispatcher.Dispatch(frame) == 0);
    }
    for (const auto id : {5U, 6U, cpu_id(0, 0), cpu_id(0, 1), cpu_id(42, 0, true)}) {
        CAPTURE(id);
        frame.arguments[0] = id;
        frame.arguments[1] = 0x10000;
        CHECK(dispatcher.Dispatch(frame) == 0);
        CHECK(read32(0x10000) == 0);
        CHECK(read32(0x10004) == 4'000'000);
        frame.arguments[1] = 0;
        CHECK(dispatcher.Dispatch(frame) == 0);
    }
    for (const auto number : {263U, 264U}) {
        frame.number = number;
        for (const auto id : {10U, 99U, cpu_id(0, 3), cpu_id(99999, 2), cpu_id(99999, 0, true)}) {
            CAPTURE(number);
            CAPTURE(id);
            frame.arguments[0] = id;
            for (const auto output : {0U, 0x10000U}) {
                frame.arguments[1] = output;
                CHECK(dispatcher.Dispatch(frame) == -22);
            }
        }
        frame.arguments[0] = 1;
        frame.arguments[1] = 0x20000;
        CHECK(dispatcher.Dispatch(frame) == -14);
        memory.Protect(page, ogplay::memory::PageProtection::read);
        frame.arguments[1] = 0x10000;
        CHECK(dispatcher.Dispatch(frame) == -14);
        memory.Protect(page, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    }
    frame.number = 263;
    for (const auto id : {2U, 3U, cpu_id(0, 0), cpu_id(0, 1), cpu_id(0, 2), cpu_id(42, 2, true)}) {
        frame.arguments[0] = id;
        CHECK(dispatcher.Dispatch(frame) == 0);
    }
    CHECK(ledger.Unimplemented().empty());

    frame.number = 78;
    frame.arguments[0] = 0x10010;
    frame.arguments[1] = 0x10020;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(read32(0x10010) == 1);
    CHECK(read32(0x10014) == 200000);
    CHECK(read32(0x10020) == 0);

    const auto write32 = [&memory](const std::uint32_t address, const std::uint32_t value) {
        std::array<std::byte, 4> bytes{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            bytes[index] = static_cast<std::byte>(value >> (index * 8U));
        }
        memory.Write(ogplay::memory::GuestAddress{address}, bytes);
    };
    frame.number = 162;
    frame.arguments[0] = 0x10030;
    frame.arguments[1] = 0;
    write32(0x10030, 0U);
    write32(0x10034, 0U);
    CHECK(dispatcher.DispatchOutcome(frame).progress == ogplay::runtime::SupervisorCallProgress::handled_idle);
    write32(0x10034, 1U);
    CHECK(dispatcher.DispatchOutcome(frame).progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);

    frame.number = 263;
    frame.arguments[0] = 99;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[0] = 1;
    frame.arguments[1] = 0x20000;
    CHECK(dispatcher.Dispatch(frame) == -14);
}

TEST_CASE("Android time syscalls read injected uptime and report slept time to the clock owner") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::hal::FixedStepClock clock{100, 1000};
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestRange page{ogplay::memory::GuestAddress{0x10000}, memory.PageSize()};
    memory.Map(page, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    std::uint64_t uptime = 60'000'001'234;
    std::vector<std::pair<std::uint64_t, std::chrono::nanoseconds>> slept;
    ogplay::runtime::BindAndroidTimeSyscalls(
        dispatcher, clock, memory, {}, [&] { return uptime; },
        [&](std::uint64_t thread, std::chrono::nanoseconds duration) {
            slept.emplace_back(thread, duration);
            uptime += static_cast<std::uint64_t>(duration.count());
        });
    const auto read32 = [&memory](const std::uint32_t address) {
        std::array<std::byte, 4> bytes{};
        memory.Read(ogplay::memory::GuestAddress{address}, bytes);
        std::uint32_t value{};
        for (std::size_t index = 0; index < bytes.size(); ++index)
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[index])) << (index * 8U);
        return value;
    };
    const auto write32 = [&memory](const std::uint32_t address, const std::uint32_t value) {
        std::array<std::byte, 4> bytes{};
        for (std::size_t index = 0; index < bytes.size(); ++index)
            bytes[index] = static_cast<std::byte>(value >> (index * 8U));
        memory.Write(ogplay::memory::GuestAddress{address}, bytes);
    };

    ogplay::runtime::A32SyscallFrame frame;
    frame.thread_id = 1;
    frame.number = 263;
    frame.arguments[0] = 1;
    frame.arguments[1] = 0x10000;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK(read32(0x10000) == 60);
    CHECK(read32(0x10004) == 1234);
    frame.arguments[0] = 0;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK(read32(0x10000) == ogplay::runtime::kAndroidWallEpochMillis / 1000 + 60);

    const auto read_clock = [&](std::uint32_t id) {
        frame.arguments[0] = id;
        REQUIRE(dispatcher.Dispatch(frame) == 0);
        return static_cast<std::uint64_t>(read32(0x10000)) * 1'000'000'000 + read32(0x10004);
    };
    const auto wall = read_clock(0);
    const auto monotonic = read_clock(1);
    CHECK(read_clock(4) == monotonic);
    CHECK(read_clock(7) == monotonic);
    CHECK(read_clock(8) == wall);
    CHECK(read_clock(9) == monotonic);
    for (const auto id : {5U, 6U}) {
        const auto coarse = read_clock(id);
        const auto precise = id == 5U ? wall : monotonic;
        CHECK(coarse % 4'000'000 == 0);
        CHECK(coarse <= precise);
        CHECK(precise - coarse < 4'000'000);
    }

    // A native sleep loop on the clock driver must observe time passing inside one step.
    frame.number = 162;
    frame.arguments[0] = 0x10030;
    frame.arguments[1] = 0;
    write32(0x10030, 0U);
    write32(0x10034, 2'000'000U);
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    REQUIRE(slept.size() == 1);
    CHECK(slept[0].first == 1U);
    CHECK(slept[0].second == std::chrono::milliseconds(2));
    frame.number = 263;
    frame.arguments[0] = 1;
    frame.arguments[1] = 0x10000;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK(read32(0x10000) == 60);
    CHECK(read32(0x10004) == 2'001'234);
}

TEST_CASE("Android CPU clocks share per-thread user system and retired process time") {
    using namespace ogplay;
    using namespace runtime;
    base::CapabilityLedger ledger;
    auto dispatcher = CreateAndroidArmSyscallDispatcher(ledger);
    memory::AddressSpace memory;
    memory.Map({memory::GuestAddress{0x10000}, memory.PageSize()},
               memory::PageProtection::read | memory::PageProtection::write);
    hal::FixedStepClock clock(1, 1);
    std::uint64_t now{};
    GuestThreadLifecycle threads;
    threads.Register(1);
    threads.Register(2);
    BindAndroidTimeSyscalls(dispatcher, clock, memory, {}, [&] { return now; });
    BindAndroidThreadLifecycleSyscalls(dispatcher, threads);
    dispatcher.Register(5000, "cpu_accounting_test", SyscallGroup::process, [&](const A32SyscallFrame&) {
        now += 8'000'000;
        {
            base::OffCpuScope waiting;
            now += 20'000'000;
        }
        now += 4'000'000;
        return 0;
    });
    base::CpuTimeBinding running(threads.CpuTimeAccount(1));
    now += 12'000'000;
    A32SyscallFrame frame;
    frame.thread_id = 1;
    frame.number = 5000;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK(threads.CpuTime(1).user_ns == 12'000'000);
    CHECK(threads.CpuTime(1).system_ns == 12'000'000);
    {
        base::CpuTimeBinding child(threads.CpuTimeAccount(2));
        now += 6'000'000;
        threads.RequestExit(2, 0);
        static_cast<void>(threads.CompleteExit(2));
        static_cast<void>(threads.Reap(2));
    }
    const auto sample = [&](std::uint32_t id) {
        frame.number = 263;
        frame.arguments = {id, 0x10000};
        CHECK(dispatcher.Dispatch(frame) == 0);
        return static_cast<std::uint64_t>(memory.Read32(memory::GuestAddress{0x10000})) * 1'000'000'000 +
               memory.Read32(memory::GuestAddress{0x10004});
    };
    CHECK(sample(3) == 24'000'000);
    CHECK(sample(2) == 30'000'000);
    const auto cpu_id = [](std::uint32_t pid, std::uint32_t type, bool thread) {
        return (~pid << 3U) | (thread ? 4U : 0U) | type;
    };
    CHECK(sample(cpu_id(1, 2, true)) == 24'000'000);
    CHECK(sample(cpu_id(0, 0, true)) == 24'000'000);
    CHECK(sample(cpu_id(0, 1, true)) == 12'000'000);
    CHECK(sample(cpu_id(1000, 2, false)) == 30'000'000);
    CHECK(sample(cpu_id(0, 0, false)) == 28'000'000);
    CHECK(sample(cpu_id(0, 1, false)) == 16'000'000);
    CHECK(ledger.Unimplemented().empty());
}

TEST_CASE("Android nanosleep Clock catch-up remains off CPU with and without signals") {
    using namespace ogplay;
    using namespace runtime;
    bool signals = false;
    SUBCASE("standalone sleep") {}
    SUBCASE("signal runtime sleep") {
        signals = true;
    }
    base::CapabilityLedger ledger;
    auto dispatcher = CreateAndroidArmSyscallDispatcher(ledger);
    memory::AddressSpace memory;
    const memory::GuestAddress request{0x10000};
    memory.Map({request, memory.PageSize()}, memory::PageProtection::read | memory::PageProtection::write);
    memory.Write32(request, 0);
    memory.Write32(request.Add(4), 1'000'000);
    hal::FixedStepClock clock(1, 1);
    std::uint64_t now{};
    GuestThreadLifecycle threads;
    threads.Register(1);
    BindAndroidTimeSyscalls(
        dispatcher, clock, memory, {}, [&] { return now; },
        [&](auto, std::chrono::nanoseconds slept) { now += static_cast<std::uint64_t>(slept.count()); });
    BindAndroidThreadLifecycleSyscalls(dispatcher, threads);
    if (signals) BindAndroidSignalSyscalls(dispatcher, memory, &threads);
    base::CpuTimeBinding running(threads.CpuTimeAccount(1));
    now += 12'000'000;
    A32SyscallFrame frame;
    frame.number = 162;
    frame.thread_id = 1;
    frame.arguments = {request.Value()};
    const auto result = dispatcher.DispatchOutcome(frame);
    CHECK(result.return_value == 0);
    CHECK(result.progress == SupervisorCallProgress::handled_advanced);
    CHECK(now == 13'000'000);
    now += 7'000'000;
    CHECK(threads.CpuTime(1).run_ns == 19'000'000);
    CHECK(threads.CpuTime(1).system_ns == 0);
}
