#include <doctest/doctest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <array>
#include <cstddef>
#include <atomic>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "ogplay/cpu/cpu.h"
#include "ogplay/runtime/syscall/syscall.h"
#include "ogplay/runtime/common/guest_address_layout.h"

TEST_CASE("Android ARM syscall baseline exposes identity and coverage") {
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
    ogplay::runtime::A32SyscallDispatcher dispatcher{ledger};
    dispatcher.Declare(1, "first", ogplay::runtime::SyscallGroup::process);
    CHECK_THROWS_AS(dispatcher.Declare(1, "second", ogplay::runtime::SyscallGroup::process),
                    ogplay::runtime::SyscallError);
    CHECK_THROWS_AS(dispatcher.Register(2, "empty", ogplay::runtime::SyscallGroup::process, {}),
                    ogplay::runtime::SyscallError);
}

TEST_CASE("syscall observer sees implemented and unimplemented results") {
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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

TEST_CASE("Android memory syscalls map protect unmap and grow brk safely") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 192;
    frame.arguments[1] = 5000;
    frame.arguments[2] = 3;
    frame.arguments[3] = 0x22;
    frame.arguments[4] = UINT32_MAX;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffe000U);
    const std::array marker{std::byte{0x5a}};
    CHECK_NOTHROW(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, marker));

    frame.number = 125;
    frame.arguments[0] = 0xb6ffe000;
    frame.arguments[1] = 5000;
    frame.arguments[2] = 5;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, marker), ogplay::memory::MemoryFault);
    frame.arguments[2] = 6;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_NOTHROW(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, marker));
    std::array<std::byte, 1> fetched{};
    CHECK_NOTHROW(memory.Fetch(ogplay::memory::GuestAddress{0xb6ffe000}, fetched));

    frame.number = 91;
    frame.arguments[0] = 0xb6ffe000;
    frame.arguments[1] = 5000;
    CHECK(dispatcher.Dispatch(frame) == 0);
    std::array<std::byte, 1> output{};
    CHECK_THROWS_AS(memory.Read(ogplay::memory::GuestAddress{0xb6ffe000}, output), ogplay::memory::MemoryFault);

    frame.number = 45;
    frame.arguments[0] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0x50000000);
    frame.arguments[0] = 0x50001010;
    CHECK(dispatcher.Dispatch(frame) == 0x50001010);
    CHECK_NOTHROW(memory.Write(ogplay::memory::GuestAddress{0x50000000}, marker));
}

TEST_CASE("Android mmap avoids occupied regions and reuses released space") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    memory.Map({ogplay::memory::GuestAddress{0xb6ffe000}, 4096}, ogplay::memory::PageProtection::none);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {0, 8192, 3, 0x22, 0xffffffff, 0};
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffc000U);
    frame.arguments[2] = 8;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[2] = 3;
    frame.arguments[1] = 4096;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6fff000U);
    frame.number = 91;
    frame.arguments[0] = 0xb6ffc000;
    frame.arguments[1] = 8192;
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.number = 192;
    frame.arguments[0] = 0;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffc000U);
    frame.arguments[1] = 0xa0001000;
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[1] = 4096;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffb000U);
}

TEST_CASE("Android anonymous private mmap2 ignores page offset after overflow checking") {
    using namespace ogplay::memory;
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {0, 0xee58, 7, 0x22, UINT32_MAX, 0x28};
    const auto mapped = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    REQUIRE(mapped >= 0x60000000U);
    REQUIRE(mapped < 0xb7000000U);
    CHECK(mapped % 4096 == 0);
    std::vector<std::byte> contents(0xf000);
    memory.Read(GuestAddress{mapped}, contents);
    CHECK(std::ranges::all_of(contents, [](auto byte) { return byte == std::byte{}; }));
    memory.Write32(GuestAddress{mapped}, 0x12345678);
    CHECK(memory.Read32(GuestAddress{mapped}) == 0x12345678);
    frame.arguments[3] = 0x21;
    CHECK(dispatcher.Dispatch(frame) == -38);
    frame.arguments[3] = 0x22;
    frame.arguments[5] = UINT32_MAX - 14U;
    CHECK(dispatcher.Dispatch(frame) == -75);
}

TEST_CASE("SBX-15 mmap fixed anonymously replaces reserved BSS pages") {
    using namespace ogplay::memory;
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const GuestAddress base{0x61000000};
    const auto target = base.Add(3 * 4096);
    constexpr std::uint32_t rounded = 0x1f000;
    memory.Map({base, 40 * 4096}, PageProtection::read | PageProtection::write | PageProtection::execute);
    std::vector<std::byte> marker(rounded, std::byte{0x5a});
    memory.Write(target, marker);
    memory.Write32(target.Subtract(4096), 0x12345678);
    memory.Write32(target.Add(rounded), 0x87654321);
    // A hole inside the reserved segment must also become a fresh mapping.
    memory.Unmap({target.Add(4 * 4096), 4096});
    const auto generation = memory.TrySnapshot()->generation;
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {target.Value(), 0x1ef54, 3, 0x32, UINT32_MAX, 0};
    CHECK(dispatcher.Dispatch(frame) == static_cast<std::int32_t>(target.Value()));
    memory.Read(target, marker);
    CHECK(std::all_of(marker.begin(), marker.end(), [](const auto byte) { return byte == std::byte{}; }));
    CHECK(memory.Read32(target.Subtract(4096)) == 0x12345678);
    CHECK(memory.Read32(target.Add(rounded)) == 0x87654321);
    CHECK(memory.TrySnapshot()->generation == generation + 1);
    CHECK_THROWS_AS(memory.Fetch(target, std::span{marker}.first(1)), MemoryFault);
    CHECK((*memory.DirectPageTable())[target.Value() >> kGuestPageBits] != nullptr);
    memory.Write32(target, 123);
    frame.arguments[2] = 1;
    CHECK(dispatcher.Dispatch(frame) == static_cast<std::int32_t>(target.Value()));
    CHECK(memory.Read32(target) == 0);
    CHECK_THROWS_AS(memory.Write32(target, 123), MemoryFault);
}

TEST_CASE("SBX-15 mmap fixed errors preserve mappings and the last page is valid") {
    using namespace ogplay::memory;
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    memory.Map({GuestAddress{0x61000000}, 8192}, PageProtection::read | PageProtection::write);
    memory.Write32(GuestAddress{0x61000000}, 0x12345678);
    const auto before = memory.TrySnapshot();
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    const decltype(frame.arguments) valid{0x61000000, 4096, 3, 0x32, UINT32_MAX, 0};
    frame.arguments = valid;
    frame.arguments[0] += 1;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments = valid;
    frame.arguments[1] = 0;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments = valid;
    frame.arguments[2] = 8;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments = valid;
    frame.arguments[3] = 0x12;
    CHECK(dispatcher.Dispatch(frame) == -9);
    CHECK(ledger.Unimplemented().empty());
    frame.arguments = valid;
    frame.arguments[5] = 1;
    frame.arguments[3] = 0x31;  // Shared anonymous mappings remain unsupported.
    CHECK(dispatcher.Dispatch(frame) == -38);
    REQUIRE(ledger.Unimplemented().size() == 1);
    CHECK(ledger.Unimplemented()[0].id == "syscall.mmap2");
    frame.arguments = valid;
    frame.arguments[0] = 0xf000;
    CHECK(dispatcher.Dispatch(frame) == -1);
    frame.arguments = valid;
    frame.arguments[0] = 0xfffff000;
    frame.arguments[1] = 8192;
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments = valid;
    frame.arguments[1] = UINT32_MAX;
    CHECK(dispatcher.Dispatch(frame) == -12);
    CHECK(memory.Read32(GuestAddress{0x61000000}) == 0x12345678);
    CHECK(memory.TrySnapshot()->generation == before->generation);
    CHECK(memory.TrySnapshot()->pages_by_protection == before->pages_by_protection);
    frame.arguments = valid;
    frame.arguments[0] = 0xfffff000;
    frame.arguments[5] = 1;  // Private anonymous mappings ignore nonzero offsets.
    CHECK(dispatcher.Dispatch(frame) == std::bit_cast<std::int32_t>(0xfffff000U));
    CHECK(memory.Read8(GuestAddress{0xffffffff}) == 0);
}

TEST_CASE("SBX-16 file mmap snapshots offsets EOF and package windows") {
    for (const auto flags : {1U, 2U}) {
        ogplay::core::CapabilityLedger ledger;
        auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
        ogplay::memory::AddressSpace memory;
        ogplay::runtime::VirtualFileSystem vfs;
        std::vector<std::byte> contents(9003);
        for (std::size_t i = 0; i < contents.size(); ++i)
            contents[i] = static_cast<std::byte>((i * 37U + 11U) & 255U);
        vfs.PutFile("/package", contents, true);
        const auto fd = vfs.Open("/package", {.read = true});
        CHECK(vfs.Seek(fd, 23, ogplay::runtime::VfsSeekWhence::begin) == 23);
        ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
        ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = 192;
        frame.arguments = {0, 5000, 1, flags, static_cast<std::uint32_t>(fd), 1};
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffe000U);
        CHECK(vfs.Seek(fd, 0, ogplay::runtime::VfsSeekWhence::current) == 23);
        vfs.Close(fd);
        std::vector<std::byte> actual(8192);
        memory.Read(ogplay::memory::GuestAddress{0xb6ffe000}, actual);
        auto expected = std::vector(contents.begin() + 4096, contents.end());
        expected.resize(8192);
        CHECK(actual == expected);
        // OBB-style unaligned window: offset=4321, aligned mapping at 4096.
        CHECK(std::equal(actual.begin() + 225, actual.begin() + 1225, contents.begin() + 4321));
        CHECK_THROWS_AS(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, std::span{contents}.first(1)),
                        ogplay::memory::MemoryFault);
        CHECK(ledger.Unimplemented().empty());
    }
}

TEST_CASE("SBX-16 anonymous hint flags map and madvise never zeroes file snapshots") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<std::byte> contents(4096, std::byte{0x47});
    vfs.PutFile("/package", contents, true);
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 192;
    // bionic pthread_create: MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE.
    for (const auto flags : {0x4022U, 0x20022U, 0x2022U, 0x8022U}) {
        frame.arguments = {0, 8192, 3, flags, UINT32_MAX, 0};
        CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) < 0xfffff001U);
    }
    CHECK(ledger.Unimplemented().empty());
    frame.arguments = {0, 8192, 3, 0x122U, UINT32_MAX, 0};  // MAP_GROWSDOWN
    CHECK(dispatcher.Dispatch(frame) == -38);
    REQUIRE(ledger.Unimplemented().size() == 1);

    const auto fd = vfs.Open("/package", {.read = true});
    frame.arguments = {0, 4096, 1, 0x4002U, static_cast<std::uint32_t>(fd), 0};
    const auto file_map = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    REQUIRE(file_map >= 0x60000000U);
    frame.number = 220;
    frame.arguments = {file_map, 4096, 3, 0, 0, 0};  // MADV_WILLNEED is advice only.
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[2] = 4;  // DONTNEED would refill from the file on Linux.
    CHECK(dispatcher.Dispatch(frame) == -38);
    CHECK(ledger.Unimplemented().size() == 2);
    CHECK(memory.Read8(ogplay::memory::GuestAddress{file_map}) == 0x47);
    frame.number = 91;
    frame.arguments = {file_map, 4096, 0, 0, 0, 0};
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    frame.number = 192;
    frame.arguments = {file_map, 4096, 3, 0x32U, UINT32_MAX, 0};
    REQUIRE(dispatcher.Dispatch(frame) == std::bit_cast<std::int32_t>(file_map));
    frame.number = 220;
    frame.arguments = {file_map, 4096, 4, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0);  // anonymous replacement discards normally
}

TEST_CASE("SBX-16 private writable fixed mapping preserves file and reuses holes") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<std::byte> contents(4096, std::byte{0x31});
    vfs.PutFile("/file", contents, true);
    const auto fd = vfs.Open("/file", {.read = true, .write = true});
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    memory.Map({ogplay::memory::GuestAddress{0x60000000}, 8192},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::array marker{std::byte{0x7a}};
    memory.Write(ogplay::memory::GuestAddress{0x60001000}, marker);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 192;
    frame.arguments = {0x60000000, 4096, 3, 0x12, static_cast<std::uint32_t>(fd), 0};
    REQUIRE(dispatcher.Dispatch(frame) == 0x60000000);
    std::vector<std::byte> actual(4096);
    memory.Read(ogplay::memory::GuestAddress{0x60000000}, actual);
    CHECK(actual == contents);
    memory.Write(ogplay::memory::GuestAddress{0x60000000}, marker);
    CHECK(vfs.ReadAt(fd, 0, actual) == actual.size());
    CHECK(actual == contents);
    std::array<std::byte, 1> adjacent{};
    memory.Read(ogplay::memory::GuestAddress{0x60001000}, adjacent);
    CHECK(adjacent == marker);
    frame.number = 91;
    frame.arguments = {0x60000000, 4096, 0, 0, 0, 0};
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    frame.number = 192;
    frame.arguments = {0, 4096, 1, 2, static_cast<std::uint32_t>(fd), 0};
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6fff000U);
    CHECK(ledger.Unimplemented().empty());
}

TEST_CASE("SBX-16 shared snapshots block node mutations until the last interval retires") {
    ogplay::core::CapabilityLedger ledger;
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<std::byte> contents(12288, std::byte{0x42});
    vfs.PutFile("/file", contents, true);
    vfs.PutFile("/other", contents, true);
    vfs.AddPathAlias("/alias", "/file");
    const auto fd = vfs.Open("/file", {.read = true});
    const auto writer = vfs.Open("/alias", {.write = true});
    const auto rejected = [&](auto operation) {
        try {
            operation();
            FAIL("mutation unexpectedly succeeded");
        } catch (const ogplay::runtime::VfsError& error) {
            CHECK(error.ErrorNumber() == 16);
        }
    };
    {
        auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
        ogplay::memory::AddressSpace memory;
        ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
        ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = 192;
        frame.arguments = {0, 12288, 1, 1, static_cast<std::uint32_t>(fd), 0};
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffd000U);
        CHECK(ledger.Unimplemented().empty());
        vfs.Close(fd);
        rejected([&] { (void)vfs.Write(writer, std::span{contents}.first(1)); });
        rejected([&] { (void)vfs.WriteAt(writer, 0, std::span{contents}.first(1)); });
        rejected([&] { vfs.Truncate(writer, 1); });
        rejected([&] { (void)vfs.Open("/file", {.write = true, .truncate = true}); });
        rejected([&] { vfs.Rename("/other", "/file"); });
        rejected([&] { vfs.Rename("/file", "/new"); });
        REQUIRE(ledger.Unimplemented().size() == 1);
        CHECK(ledger.Unimplemented()[0].id == "vfs.shared_mapping_mutation");
        CHECK(ledger.Unimplemented()[0].count == 6);
        frame.number = 125;
        frame.arguments = {0xb6ffd000, 4096, 3, 0, 0, 0};
        CHECK(dispatcher.Dispatch(frame) == -38);
        // A partial fixed overwrite splits the interval and retains its node pin.
        frame.number = 192;
        frame.arguments = {0xb6ffe000, 4096, 3, 0x32, UINT32_MAX, 0};
        REQUIRE(dispatcher.Dispatch(frame) == std::bit_cast<std::int32_t>(0xb6ffe000U));
        frame.number = 91;
        frame.arguments = {0xb6ffd000, 4096, 0, 0, 0, 0};
        REQUIRE(dispatcher.Dispatch(frame) == 0);
        rejected([&] { vfs.Truncate(writer, 1); });
        frame.arguments[0] = 0xb6fff000;
        REQUIRE(dispatcher.Dispatch(frame) == 0);
        CHECK(vfs.WriteAt(writer, 0, std::span{contents}.first(1)) == 1);
        // A second pin retires with the process dispatcher.
        const auto again = vfs.Open("/file", {.read = true});
        frame.number = 192;
        frame.arguments = {0, 4096, 1, 1, static_cast<std::uint32_t>(again), 0};
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6fff000U);
        vfs.Close(again);
    }
    CHECK_NOTHROW(vfs.Truncate(writer, 1));
    CHECK(vfs.Write(writer, std::span{contents}.first(1)) == 1);
}

TEST_CASE("SBX-16 file mapping errors are explicit accounted and preserve addresses") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<std::byte> contents(4097, std::byte{0x63});
    vfs.PutFile("/file", contents, true);
    const auto ro = vfs.Open("/file", {.read = true});
    const auto rw = vfs.Open("/file", {.read = true, .write = true});
    const auto wo = vfs.Open("/file", {.write = true});
    const auto pipe = vfs.CreatePipe();
    vfs.CreateDirectory("/dir");
    const auto dir = vfs.OpenDirectory("/dir");
    const auto device =
        vfs.RegisterReadOnlyCharacterDevice("/device", 1, [](std::span<std::byte>) { return std::size_t{}; });
    const auto dev = vfs.Open("/device", {.read = true});
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);

    struct Error {
        std::uint32_t fd, prot, flags, offset, length;
        std::int32_t result;
    };

    const std::array errors{
        Error{static_cast<std::uint32_t>(ro), 3, 1, 0, 4096, -13},
        Error{static_cast<std::uint32_t>(rw), 7, 1, 0, 4096, -38},
        Error{static_cast<std::uint32_t>(wo), 3, 1, 0, 4096, -13},
        Error{static_cast<std::uint32_t>(ro), 5, 2, 0, 4096, -38},
        Error{static_cast<std::uint32_t>(ro), 1, 2, 0, 12288, -38},
        Error{static_cast<std::uint32_t>(ro), 1, 2, 2, 4096, -38},
        Error{static_cast<std::uint32_t>(ro), 1, 2, UINT32_MAX, 4096, -75},
        Error{static_cast<std::uint32_t>(pipe.read_descriptor), 1, 2, 0, 4096, -19},
        Error{static_cast<std::uint32_t>(dir), 1, 2, 0, 4096, -19},
        Error{static_cast<std::uint32_t>(dev), 1, 2, 0, 4096, -19},
        Error{9999, 1, 2, 0, 4096, -9},
        Error{static_cast<std::uint32_t>(ro), 1, 2, 0, 0, -22},
        Error{static_cast<std::uint32_t>(ro), 1, 2, 0, UINT32_MAX, -12},
    };
    std::uint64_t enosys{};
    for (const auto& error : errors) {
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = 192;
        frame.arguments = {0, error.length, error.prot, error.flags, error.fd, error.offset};
        CHECK(dispatcher.Dispatch(frame) == error.result);
        if (error.result == -38) ++enosys;
        const auto hits = ledger.Unimplemented();
        CHECK((hits.empty() ? 0 : hits[0].count) == enosys);
        frame.arguments = {0, 4096, 3, 0x22, UINT32_MAX, 0};
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6fff000U);
        frame.number = 91;
        frame.arguments[0] = 0xb6fff000;
        REQUIRE(dispatcher.Dispatch(frame) == 0);
    }
    CHECK(ledger.Unimplemented()[0].id == "syscall.mmap2");
    // Read failure must not destroy an existing MAP_FIXED destination.
    const std::array lazy{ogplay::runtime::VfsLazyMountEntry{
        "broken", 4096, []() -> std::vector<std::byte> { throw ogplay::runtime::VfsError(5, "read failure"); }, {}}};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::obb, "/data", lazy);
    const auto broken = vfs.Open("/data/broken", {.read = true});
    memory.Map({ogplay::memory::GuestAddress{0x60000000}, 4096},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    memory.Write(ogplay::memory::GuestAddress{0x60000000}, std::span{contents}.first(4096));
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 192;
    frame.arguments = {0x60000000, 4096, 1, 0x12, static_cast<std::uint32_t>(broken), 0};
    CHECK(dispatcher.Dispatch(frame) == -5);
    std::vector<std::byte> actual(4096);
    memory.Read(ogplay::memory::GuestAddress{0x60000000}, actual);
    CHECK(std::equal(actual.begin(), actual.end(), contents.begin()));
    CHECK(vfs.WriteAt(rw, 0, std::span{contents}.first(1)) == 1);
}

TEST_CASE("writable shared file mapping writes back and stays coherent with its file") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::VirtualFileSystem vfs;
    // Three and a bit pages: the tail page is zero filled and never grows the file.
    std::vector<std::byte> contents(12290, std::byte{0x11});
    vfs.PutFile("/pool", contents, true);
    vfs.PutFile("/other", contents, true);
    const auto fd = vfs.Open("/pool", {.read = true, .write = true});
    const auto reader = vfs.Open("/pool", {.read = true});
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    ogplay::runtime::A32SyscallFrame frame;
    const auto call = [&](const std::uint32_t number, const std::array<std::uint32_t, 6> arguments) {
        frame.number = number;
        std::ranges::copy(arguments, frame.arguments.begin());
        return dispatcher.Dispatch(frame);
    };
    const auto store = [&](const std::uint32_t address, const std::uint8_t value) {
        memory.Write8(ogplay::memory::GuestAddress{address}, value);
    };
    const auto file = [&](const std::uint64_t offset) {
        std::array<std::byte, 1> byte{};
        REQUIRE(vfs.ReadAt(reader, offset, byte) == 1);
        return std::to_integer<int>(byte[0]);
    };
    const auto base = std::bit_cast<std::uint32_t>(call(192, {0, 12290, 3, 1, static_cast<std::uint32_t>(fd), 0}));
    REQUIRE(base == 0xb6ffc000U);
    vfs.Close(fd);  // the mapping keeps its own node access
    CHECK(memory.Read8(ogplay::memory::GuestAddress{base + 12289}) == 0x11);
    CHECK(memory.Read8(ogplay::memory::GuestAddress{base + 12290}) == 0);

    // A later read of the file sees the stores, like one Linux page cache.
    store(base, 0x22);
    store(base + 8191, 0x33);
    store(base + 12290, 0x44);  // past EOF
    CHECK(file(0) == 0x22);
    CHECK(file(8191) == 0x33);
    CHECK(vfs.DescriptorInfo(reader).size == 12290);
    store(base + 1, 0x55);
    CHECK(call(144, {base, 4096, 4, 0, 0, 0}) == 0);
    CHECK(file(1) == 0x55);
    // Protection does not stop write-back; write permission may return.
    store(base + 2, 0x66);
    CHECK(call(125, {base, 4096, 0, 0, 0, 0}) == 0);
    CHECK(file(2) == 0x66);
    CHECK(call(125, {base, 4096, 3, 0, 0, 0}) == 0);
    CHECK(call(125, {base, 4096, 5, 0, 0, 0}) == -38);

    // A private copy starts from the mapped state and stays private.
    store(base + 3, 0x77);
    const auto copy = std::bit_cast<std::uint32_t>(call(192, {0, 4096, 3, 2, static_cast<std::uint32_t>(reader), 0}));
    REQUIRE(copy < 0xfffff001U);
    CHECK(memory.Read8(ogplay::memory::GuestAddress{copy + 3}) == 0x77);
    store(copy + 3, 0x12);
    CHECK(file(3) == 0x77);

    // Descriptor writes and overlapping shared views would need page aliasing.
    const auto writer = vfs.Open("/pool", {.read = true, .write = true});
    const std::array one{std::byte{1}};
    CHECK_THROWS_AS((void)vfs.WriteAt(writer, 0, one), ogplay::runtime::VfsError);
    CHECK(call(192, {0, 4096, 3, 1, static_cast<std::uint32_t>(writer), 1}) == -38);
    CHECK(call(192, {0, 4096, 1, 1, static_cast<std::uint32_t>(reader), 0}) == -38);

    // Partial unmap and a fixed replacement publish only what they retire.
    store(base + 4096, 0x21);
    CHECK(call(91, {base + 4096, 4096, 0, 0, 0, 0}) == 0);
    CHECK(file(4096) == 0x21);
    store(base + 4, 0x23);
    CHECK(call(192, {base, 4096, 3, 0x32, UINT32_MAX, 0}) == std::bit_cast<std::int32_t>(base));
    store(base + 4, 0x24);  // anonymous now
    CHECK(file(4) == 0x23);
    // The freed range may be mapped again while the rest stays shared.
    const auto again = std::bit_cast<std::uint32_t>(call(192, {0, 4096, 3, 1, static_cast<std::uint32_t>(writer), 1}));
    REQUIRE(again < 0xfffff001U);
    CHECK(memory.Read8(ogplay::memory::GuestAddress{again}) == 0x21);
    CHECK(call(91, {again, 4096, 0, 0, 0, 0}) == 0);

    // Unlinking keeps the node; a new file of that name is unrelated.
    vfs.RemoveFile("/pool");
    vfs.PutFile("/pool", contents, true);
    store(base + 8192, 0x31);
    CHECK(file(8192) == 0x31);
    CHECK(call(91, {base + 8192, 8192, 0, 0, 0, 0}) == 0);
    CHECK(file(8192) == 0x31);
    const auto fresh = vfs.Open("/pool", {.read = true});
    std::array<std::byte, 1> byte{};
    CHECK(vfs.ReadAt(fresh, 8192, byte) == 1);
    CHECK(byte[0] == std::byte{0x11});
    CHECK(vfs.WriteAt(writer, 0, one) == 1);  // the last interval released the node
}

TEST_CASE("Android madvise validates hints and discards writable pages") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress page{0x12000U};
    memory.Map({page, memory.PageSize()}, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::array marker{std::byte{0x5a}, std::byte{0x6b}};
    memory.Write(page.Add(32), marker);
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 220;
    frame.thread_id = 71;
    frame.arguments[0] = page.Value();
    frame.arguments[1] = static_cast<std::uint32_t>(memory.PageSize());
    frame.arguments[2] = 12;
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[2] = 4;
    CHECK(dispatcher.Dispatch(frame) == 0);
    std::array<std::byte, 2> discarded{};
    memory.Read(page.Add(32), discarded);
    CHECK(discarded == std::array<std::byte, 2>{});

    frame.arguments[0] = page.Value() + 1U;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[0] = 0x22000U;
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[0] = page.Value();
    frame.arguments[1] = 0;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[1] = 1;
    frame.arguments[2] = 16;
    CHECK(dispatcher.Dispatch(frame) == -22);

    frame.number = 125;
    frame.arguments[0] = page.Value();
    frame.arguments[1] = static_cast<std::uint32_t>(memory.PageSize());
    frame.arguments[2] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(memory.Read(page, discarded), ogplay::memory::MemoryFault);
}

TEST_CASE("Android futex syscall waits wakes and reports Linux errors") {
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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

TEST_CASE("Android file syscalls transfer checked guest bytes through VFS") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array initial{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    vfs.PutFile("/data/sample.txt", initial, true);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestRange page{ogplay::memory::GuestAddress{0x10000}, memory.PageSize()};
    memory.Map(page, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const auto write_string = [&memory](const std::uint32_t address, const char* value) {
        std::vector<std::byte> bytes;
        do {
            bytes.push_back(static_cast<std::byte>(*value));
        } while (*value++ != '\0');
        memory.Write(ogplay::memory::GuestAddress{address}, bytes);
    };
    write_string(0x10000, "/DATA/SAMPLE.TXT");
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 5;
    frame.arguments[0] = 0x10000;
    frame.arguments[1] = 2;
    const auto descriptor = dispatcher.Dispatch(frame);
    REQUIRE(descriptor >= 3);
    frame.number = 3;
    frame.arguments[0] = static_cast<std::uint32_t>(descriptor);
    frame.arguments[1] = 0x10100;
    frame.arguments[2] = 3;
    const auto read_outcome = dispatcher.DispatchOutcome(frame);
    CHECK(read_outcome.return_value == 3);
    CHECK(read_outcome.progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);
    CHECK(dispatcher.DispatchOutcome(frame).progress == ogplay::runtime::SupervisorCallProgress::handled_idle);  // EOF
    std::array<std::byte, 3> output{};
    memory.Read(ogplay::memory::GuestAddress{0x10100}, output);
    CHECK(output == initial);

    frame.number = 19;
    frame.arguments[1] = 0;
    frame.arguments[2] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0);
    const std::array replacement{std::byte{'x'}, std::byte{'y'}};
    memory.Write(ogplay::memory::GuestAddress{0x10110}, replacement);
    frame.number = 4;
    frame.arguments[1] = 0x10110;
    frame.arguments[2] = 2;
    const auto write_outcome = dispatcher.DispatchOutcome(frame);
    CHECK(write_outcome.return_value == 2);
    CHECK(write_outcome.progress == ogplay::runtime::SupervisorCallProgress::handled_advanced);
    frame.arguments[2] = 0;
    CHECK(dispatcher.DispatchOutcome(frame).progress == ogplay::runtime::SupervisorCallProgress::handled_idle);
    frame.number = 6;
    CHECK(dispatcher.Dispatch(frame) == 0);

    const auto verify = vfs.Open("/data/sample.txt", {.read = true});
    std::array<std::byte, 3> actual{};
    CHECK(vfs.Read(verify, actual) == 3);
    CHECK(actual[0] == std::byte{'x'});
    CHECK(actual[1] == std::byte{'y'});
    vfs.Close(verify);

    frame.number = 5;
    frame.arguments[0] = 0;
    CHECK(dispatcher.Dispatch(frame) == -14);
}

TEST_CASE("guest stderr and dev log writev are captured with endpoint facts") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::memory::AddressSpace memory;
    memory.Map({ogplay::memory::GuestAddress{0x10000}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    std::vector<ogplay::runtime::GuestIoRecord> records;
    ogplay::runtime::BindAndroidFileSyscalls(
        dispatcher, vfs, memory,
        [&records](const ogplay::runtime::GuestIoRecord& record) { records.push_back(record); });

    const std::array stderr_bytes{std::byte{'f'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}, std::byte{'l'}};
    memory.Write(ogplay::memory::GuestAddress{0x10100}, stderr_bytes, 9U);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 4U;
    frame.thread_id = 9U;
    frame.arguments = {2U, 0x10100U, 5U};
    CHECK(dispatcher.Dispatch(frame) == 5);
    REQUIRE(records.size() == 1U);
    CHECK(records.back().stream == ogplay::runtime::GuestIoStream::stderr_stream);
    CHECK(records.back().endpoint == "stderr");
    CHECK(records.back().payload == std::vector<std::byte>(stderr_bytes.begin(), stderr_bytes.end()));

    const std::array path{std::byte{'/'}, std::byte{'d'}, std::byte{'e'}, std::byte{'v'}, std::byte{'/'},
                          std::byte{'l'}, std::byte{'o'}, std::byte{'g'}, std::byte{'/'}, std::byte{'m'},
                          std::byte{'a'}, std::byte{'i'}, std::byte{'n'}, std::byte{0}};
    memory.Write(ogplay::memory::GuestAddress{0x10200}, path, 9U);
    frame.number = 5U;
    frame.arguments = {0x10200U, 1U};
    const auto log_fd = dispatcher.Dispatch(frame);
    REQUIRE(log_fd > 2);

    const std::array priority{std::byte{6}};
    const std::array tag{std::byte{'l'}, std::byte{'i'}, std::byte{'b'}, std::byte{'c'}, std::byte{0}};
    const std::array message{std::byte{'s'}, std::byte{'t'}, std::byte{'a'},
                             std::byte{'c'}, std::byte{'k'}, std::byte{0}};
    memory.Write(ogplay::memory::GuestAddress{0x10300}, priority, 9U);
    memory.Write(ogplay::memory::GuestAddress{0x10310}, tag, 9U);
    memory.Write(ogplay::memory::GuestAddress{0x10320}, message, 9U);
    const auto put_word = [&memory](const std::uint32_t address, const std::uint32_t value) {
        std::array<std::byte, 4> bytes{};
        for (std::size_t index = 0; index < 4; ++index) {
            bytes[index] = static_cast<std::byte>(value >> (index * 8U));
        }
        memory.Write(ogplay::memory::GuestAddress{address}, bytes, 9U);
    };
    put_word(0x10400, 0x10300);
    put_word(0x10404, 1);
    put_word(0x10408, 0x10310);
    put_word(0x1040c, 5);
    put_word(0x10410, 0x10320);
    put_word(0x10414, 6);
    frame.number = 146U;
    frame.arguments = {static_cast<std::uint32_t>(log_fd), 0x10400U, 3U};
    CHECK(dispatcher.Dispatch(frame) == 12);
    REQUIRE(records.size() == 2U);
    CHECK(records.back().stream == ogplay::runtime::GuestIoStream::android_log);
    CHECK(records.back().endpoint == "/dev/log/main");
    CHECK(records.back().payload.size() == 12U);
    CHECK(records.back().payload.front() == std::byte{6});
}

TEST_CASE("Android pipe syscall publishes a working descriptor pair") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::memory::AddressSpace memory;
    memory.Map({ogplay::memory::GuestAddress{0x10000}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 42;
    frame.thread_id = 7;
    frame.arguments[0] = 0x10000;
    CHECK(dispatcher.Dispatch(frame) == 0);
    std::array<std::byte, 8> descriptor_bytes{};
    memory.Read(ogplay::memory::GuestAddress{0x10000}, descriptor_bytes);
    const auto read_descriptor = std::to_integer<std::uint8_t>(descriptor_bytes[0]);
    const auto write_descriptor = std::to_integer<std::uint8_t>(descriptor_bytes[4]);
    REQUIRE(read_descriptor >= 3);
    REQUIRE(write_descriptor > read_descriptor);

    const std::array payload{std::byte{0x55}};
    memory.Write(ogplay::memory::GuestAddress{0x10100}, payload);
    frame.number = 4;
    frame.arguments[0] = write_descriptor;
    frame.arguments[1] = 0x10100;
    frame.arguments[2] = 1;
    CHECK(dispatcher.Dispatch(frame) == 1);
    frame.number = 3;
    frame.arguments[0] = read_descriptor;
    frame.arguments[1] = 0x10200;
    CHECK(dispatcher.Dispatch(frame) == 1);
    std::array<std::byte, 1> output{};
    memory.Read(ogplay::memory::GuestAddress{0x10200}, output);
    CHECK(output == payload);

    frame.number = 42;
    frame.arguments[0] = 0x20000;
    CHECK(dispatcher.Dispatch(frame) == -14);
}

TEST_CASE("ARM set_tls updates only the current guest thread pointer") {
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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
    ogplay::core::CapabilityLedger ledger;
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

// ---- file metadata and directory syscalls (SBX-4, ADR-0020) --------------

namespace {

using ogplay::memory::GuestAddress;

// One guest page of scratch, one dispatcher with both file syscall batches.
struct MetadataSyscallFixture final {
    ogplay::core::CapabilityLedger ledger;
    ogplay::runtime::A32SyscallDispatcher dispatcher;
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::memory::AddressSpace memory;

    explicit MetadataSyscallFixture(ogplay::runtime::VfsConfig config = {})
        : dispatcher(ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger)), vfs(config) {
        memory.Map({GuestAddress{0x20000}, memory.PageSize()},
                   ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
        ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
        ogplay::runtime::BindAndroidFileMetadataSyscalls(dispatcher, vfs, memory);
    }

    void WriteString(const std::uint32_t address, const std::string& value) {
        std::vector<std::byte> bytes;
        for (const auto character : value) {
            bytes.push_back(static_cast<std::byte>(character));
        }
        bytes.push_back(std::byte{0});
        memory.Write(GuestAddress{address}, bytes);
    }

    [[nodiscard]] std::int32_t Call(const std::uint32_t number, const std::array<std::uint32_t, 6>& args) {
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = number;
        frame.thread_id = 1;
        for (std::size_t index = 0; index < args.size(); ++index) {
            frame.arguments[index] = args[index];
        }
        return dispatcher.Dispatch(frame);
    }

    [[nodiscard]] std::uint64_t ReadField(const std::uint32_t address, const std::size_t offset,
                                          const std::size_t width) {
        std::vector<std::byte> bytes(width);
        memory.Read(GuestAddress{address + static_cast<std::uint32_t>(offset)}, bytes);
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < width; ++index) {
            value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[index]))
                     << static_cast<unsigned>(index * 8U);
        }
        return value;
    }
};

}  // namespace

TEST_CASE("ARM F_GETFL reports the shared VFS open description") {
    MetadataSyscallFixture f;
    std::uint32_t syscall = 55;
    SUBCASE("fcntl") {}
    SUBCASE("fcntl64") {
        syscall = 221;
    }
    f.vfs.PutFile("/data/status", {}, true);
    f.WriteString(0x20000, "/data/status");
    for (const std::uint32_t access : {0U, 1U, 2U}) {
        // CREAT/CLOEXEC are not status flags. ARM NOFOLLOW/LARGEFILE
        // and APPEND are retained, independent of the file's writability.
        const auto raw = access | 0xa8440U;
        const auto opened = f.Call(5, {0x20000, raw, 0, 0, 0, 0});
        REQUIRE(opened >= 3);
        const auto fd = static_cast<std::uint32_t>(opened);
        CHECK(f.Call(syscall, {fd, 3}) == static_cast<std::int32_t>(access | 0x28400U));
        const auto dup = f.Call(41, {fd});
        REQUIRE(dup >= 3);
        CHECK(f.Call(6, {fd}) == 0);
        CHECK(f.Call(syscall, {fd, 3}) == -9);
        CHECK(f.Call(syscall, {static_cast<std::uint32_t>(dup), 3}) == static_cast<std::int32_t>(access | 0x28400U));
        CHECK(f.Call(6, {static_cast<std::uint32_t>(dup)}) == 0);
    }
    const auto read_only = f.vfs.Open("/data/status", {.read = true});
    const auto fd = static_cast<std::uint32_t>(read_only);
    CHECK(f.Call(syscall, {fd, 3}) == 0);
    CHECK(f.Call(syscall, {fd, 4, 0x400}) == -38);  // F_SETFL remains unimplemented.
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == (syscall == 55 ? "syscall.fcntl" : "syscall.fcntl64"));
    CHECK(f.Call(syscall, {0xffffffffU, 3}) == -9);
    CHECK(f.Call(syscall, {123456, 3}) == -9);
    f.vfs.Close(read_only);
    const auto pipe = f.vfs.CreatePipe();
    CHECK(f.Call(syscall, {static_cast<std::uint32_t>(pipe.read_descriptor), 3}) == 0);
    CHECK(f.Call(syscall, {static_cast<std::uint32_t>(pipe.write_descriptor), 3}) == 1);
    f.vfs.CreateDirectory("/data/dir");
    f.WriteString(0x20000, "/data/dir");
    const auto directory = f.Call(5, {0x20000, 0x2c000});
    REQUIRE(directory >= 3);
    CHECK(f.Call(syscall, {static_cast<std::uint32_t>(directory), 3}) == 0x2c000);
    auto device = f.vfs.RegisterReadOnlyCharacterDevice("/dev/status", 0, [](auto) -> std::size_t { return 0; });
    f.WriteString(0x20000, "/dev/status");
    const auto nonblocking = f.Call(5, {0x20000, 0x800});
    REQUIRE(nonblocking >= 3);
    CHECK(f.Call(syscall, {static_cast<std::uint32_t>(nonblocking), 3}) == 0x800);
}

TEST_CASE("ARM F_GETFL standard endpoints share write dup and close state") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::memory::AddressSpace memory;
    memory.Map({GuestAddress{0x10000}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    std::vector<ogplay::runtime::GuestIoRecord> records;
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory,
                                             [&](const auto& record) { records.push_back(record); });
    const auto call = [&](std::uint32_t number, std::array<std::uint32_t, 7> args) {
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = number;
        frame.arguments = args;
        frame.thread_id = 7;
        return dispatcher.Dispatch(frame);
    };
    std::uint32_t query = 55;
    SUBCASE("fcntl") {}
    SUBCASE("fcntl64") {
        query = 221;
    }
    memory.Write8(GuestAddress{0x10100}, 'x');
    memory.Write32(GuestAddress{0x10200}, 0x10100);
    memory.Write32(GuestAddress{0x10204}, 1);
    CHECK(call(query, {0, 3}) == 0);
    CHECK(call(3, {0, 0x10100, 1}) == 0);  // EOF, preserving caller bytes.
    CHECK(memory.Read8(GuestAddress{0x10100}) == 'x');
    CHECK(call(4, {0, 0x10100, 1}) == -9);
    CHECK(call(146, {0, 0x10200, 1}) == -9);
    CHECK(call(6, {0}) == 0);
    CHECK(call(query, {0, 3}) == -9);
    CHECK(call(3, {0, 0x10100, 1}) == -9);
    for (const auto fd : {1U, 2U}) {
        CHECK(call(query, {fd, 3}) == 1);
        CHECK(call(3, {fd, 0x10100, 1}) == -9);
        CHECK(call(4, {fd, 0x10100, 1}) == 1);
        CHECK(call(146, {fd, 0x10200, 1}) == 1);
        REQUIRE(records.size() >= 2);
        CHECK(records.back().stream == (fd == 1 ? ogplay::runtime::GuestIoStream::stdout_stream
                                                : ogplay::runtime::GuestIoStream::stderr_stream));
        const auto duplicate = call(41, {fd});
        REQUIRE(duplicate > 2);
        const auto dup = static_cast<std::uint32_t>(duplicate);
        CHECK(call(6, {fd}) == 0);
        const auto count = records.size();
        CHECK(call(query, {fd, 3}) == -9);
        CHECK(call(4, {fd, 0x10100, 1}) == -9);
        CHECK(call(146, {fd, 0x10200, 1}) == -9);
        CHECK(records.size() == count);
        CHECK(call(query, {dup, 3}) == 1);
        CHECK(call(146, {dup, 0x10200, 1}) == 1);
        CHECK(call(6, {dup}) == 0);
        CHECK(call(query, {dup, 3}) == -9);
        CHECK(call(6, {fd}) == -9);
    }
}

TEST_CASE("ARM dup2 dup3 and FD_CLOEXEC redirect standard endpoints") {
    ogplay::core::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::memory::AddressSpace memory;
    memory.Map({GuestAddress{0x10000}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    std::vector<ogplay::runtime::GuestIoRecord> records;
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory,
                                             [&](const auto& record) { records.push_back(record); });
    const auto call = [&](std::uint32_t number, std::array<std::uint32_t, 7> args) {
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = number;
        frame.arguments = args;
        frame.thread_id = 7;
        return dispatcher.Dispatch(frame);
    };
    CHECK(call(42, {0x10000}) == 0);
    const auto read_end = memory.Read32(GuestAddress{0x10000});
    const auto write_end = memory.Read32(GuestAddress{0x10004});
    memory.Write8(GuestAddress{0x10100}, 'p');
    // popen's child: stdout becomes the pipe's write end.
    CHECK(call(63, {write_end, 1}) == 1);
    CHECK(call(4, {1, 0x10100, 1}) == 1);
    CHECK(records.empty());
    CHECK(call(3, {read_end, 0x10180, 4}) == 1);
    CHECK(memory.Read8(GuestAddress{0x10180}) == 'p');
    CHECK(call(63, {99, 1}) == -9);
    CHECK(call(358, {write_end, write_end, 0}) == -22);
    CHECK(call(358, {write_end, 20, 0x80000}) == 20);
    CHECK(call(55, {20, 1}) == 1);
    CHECK(call(55, {20, 2, 0}) == 0);
    CHECK(call(221, {20, 1}) == 0);
    CHECK(call(55, {write_end, 2, 1}) == 0);
    CHECK(vfs.CloseOnExec(static_cast<std::int32_t>(write_end)));
    CHECK(call(55, {99, 1}) == -9);
}

TEST_CASE("Android mkdir, stat64 and unlink syscalls reach the VFS") {
    MetadataSyscallFixture fixture;
    // mkdir does not imply -p: the parent has to exist first.
    fixture.WriteString(0x20000, "/sdcard/saves");
    CHECK(fixture.Call(39, {0x20000, 0755, 0, 0, 0, 0}) == -2);
    fixture.vfs.CreateDirectory("/sdcard");
    CHECK(fixture.Call(39, {0x20000, 0755, 0, 0, 0, 0}) == 0);
    CHECK(fixture.vfs.Stat("/sdcard/saves").is_directory);
    // Creating it twice is -EEXIST, exactly as on the platform.
    CHECK(fixture.Call(39, {0x20000, 0755, 0, 0, 0, 0}) == -17);

    // struct stat64 layout is the Android ARM one; these offsets are the
    // contract, not an implementation detail. ARM does not pack the struct,
    // so the 64-bit members sit on eight-byte boundaries: the guest libc
    // __swhatbuf reads st_mode at 16 and st_blksize at 56 out of a 104-byte
    // frame. The packed x86 offsets would put our st_blksize in the high
    // word of the guest's st_size.
    CHECK(fixture.Call(195, {0x20000, 0x20200, 0, 0, 0, 0}) == 0);
    CHECK((fixture.ReadField(0x20200, 16, 4) & 0170000U) == 0040000U);
    CHECK(fixture.ReadField(0x20200, 20, 4) == 1);     // st_nlink
    CHECK(fixture.ReadField(0x20200, 48, 8) == 0);     // st_size
    CHECK(fixture.ReadField(0x20200, 56, 4) == 4096);  // st_blksize
    CHECK(fixture.ReadField(0x20200, 96, 8) != 0);     // st_ino
    // The padding before st_size stays clear, so a guest reading the 64-bit
    // st_size cannot pick up a neighbouring field as its high word.
    CHECK(fixture.ReadField(0x20200, 44, 4) == 0);

    fixture.WriteString(0x20100, "/sdcard/saves/slot0.sav");
    const auto descriptor = fixture.Call(5, {0x20100, 0x40 | 1, 0, 0, 0, 0});  // O_CREAT|O_WRONLY
    REQUIRE(descriptor >= 3);
    const std::array payload{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    fixture.memory.Write(GuestAddress{0x20300}, payload);
    CHECK(fixture.Call(4, {static_cast<std::uint32_t>(descriptor), 0x20300, 3, 0, 0, 0}) == 3);
    CHECK(fixture.Call(118, {static_cast<std::uint32_t>(descriptor), 0, 0, 0, 0, 0}) == 0);  // fsync
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(descriptor), 0, 0, 0, 0, 0}) == 0);

    CHECK(fixture.Call(195, {0x20100, 0x20200, 0, 0, 0, 0}) == 0);
    CHECK((fixture.ReadField(0x20200, 16, 4) & 0170000U) == 0100000U);
    CHECK(fixture.ReadField(0x20200, 48, 8) == 3);

    // Non-empty directory refuses, the file goes, then the directory goes.
    CHECK(fixture.Call(40, {0x20000, 0, 0, 0, 0, 0}) == -39);
    CHECK(fixture.Call(10, {0x20100, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(40, {0x20000, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(195, {0x20000, 0x20200, 0, 0, 0, 0}) == -2);
}

TEST_CASE("Android chmod and stat64 share guest ownership and file metadata") {
    MetadataSyscallFixture fixture;
    fixture.vfs.SetApplicationOwner("/data/data/app", 10042);
    fixture.vfs.PutFile("/data/data/app/file", {}, true);
    fixture.vfs.PutFile("/system/file", {}, false);
    fixture.vfs.PutFile("/data/app/base.apk", {}, false);
    fixture.WriteString(0x20000, "/data/data/app/file");
    fixture.WriteString(0x20040, "/data/data/app/missing");
    fixture.WriteString(0x20080, "/system/file");
    fixture.WriteString(0x200c0, "/data/app/base.apk");
    CHECK(fixture.Call(15, {0x20040, 0755}) == -2);
    CHECK(fixture.Call(15, {0x20080, 0755}) == -30);
    CHECK(fixture.Call(15, {0x200c0, 0755}) == -1);
    CHECK(fixture.Call(94, {9999, 0755}) == -9);
    const auto system_fd = fixture.Call(5, {0x20080});
    REQUIRE(system_fd >= 3);
    CHECK(fixture.Call(94, {static_cast<std::uint32_t>(system_fd), 0755}) == -30);
    const auto fd = fixture.Call(5, {0x20000});
    REQUIRE(fd >= 3);
    CHECK(fixture.Call(15, {0x20000, 0755}) == 0);
    CHECK(fixture.Call(197, {static_cast<std::uint32_t>(fd), 0x20200}) == 0);
    CHECK(fixture.ReadField(0x20200, 16, 4) == 0100755U);
    CHECK(fixture.ReadField(0x20200, 24, 4) == 10042);
    CHECK(fixture.ReadField(0x20200, 28, 4) == 10042);
    CHECK(fixture.Call(94, {static_cast<std::uint32_t>(fd), 0600}) == 0);
    fixture.vfs.SetLastModified("/data/data/app/file", 1400000000123);
    CHECK(fixture.Call(196, {0x20000, 0x20200}) == 0);
    CHECK(fixture.ReadField(0x20200, 16, 4) == 0100600U);
    CHECK(fixture.ReadField(0x20200, 80, 4) == 1400000000);
    CHECK(fixture.ReadField(0x20200, 84, 4) == 123000000);
}

TEST_CASE("VFS-08 ARM append openat writev and pwrite64 use one shared file state") {
    MetadataSyscallFixture fixture;
    const std::array seed{std::byte{'b'}, std::byte{'a'}, std::byte{'s'}, std::byte{'e'}};
    fixture.vfs.PutFile("/sdcard/log", seed, true);
    fixture.WriteString(0x20000, "/sdcard/log");
    const auto opened = fixture.Call(322, {static_cast<std::uint32_t>(-100), 0x20000, 0x20441, 0, 0, 0});
    REQUIRE(opened >= 3);
    const auto fd = static_cast<std::uint32_t>(opened);
    const std::array payload{std::byte{'1'}, std::byte{'2'}, std::byte{'3'}, std::byte{'A'}, std::byte{'B'}};
    fixture.memory.Write(GuestAddress{0x20300}, payload);
    CHECK(fixture.Call(4, {fd, 0x20300, 1, 0, 0, 0}) == 1);
    CHECK(fixture.Call(19, {fd, 0, 0, 0, 0, 0}) == 0);
    const auto duplicate = fixture.Call(41, {fd, 0, 0, 0, 0, 0});
    REQUIRE(duplicate >= 3);
    CHECK(fixture.Call(4, {static_cast<std::uint32_t>(duplicate), 0x20301, 1, 0, 0, 0}) == 1);
    CHECK(fixture.Call(181, {fd, 0x20302, 1, 0, 0, 0}) == 1);
    CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == 6);
    const auto encode32 = [&](std::uint32_t address, std::uint32_t word) {
        std::array<std::byte, 4> bytes{};
        for (std::size_t i = 0; i < 4; ++i)
            bytes[i] = static_cast<std::byte>((word >> (8 * i)) & 255);
        fixture.memory.Write(GuestAddress{address}, bytes);
    };
    encode32(0x20400, 0x20303);
    encode32(0x20404, 1);
    encode32(0x20408, 0x20304);
    encode32(0x2040c, 1);
    CHECK(fixture.Call(146, {fd, 0x20400, 2, 0, 0, 0}) == 2);
    CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == 9);
    CHECK(fixture.vfs.IoStatistics().resource_memory_bytes == 0);
    const auto generation = fixture.vfs.Stat("/sdcard/log").generation;
    encode32(0x20408, 0x40000000);
    CHECK(fixture.Call(146, {fd, 0x20400, 2, 0, 0, 0}) == -14);
    CHECK(fixture.vfs.Stat("/sdcard/log").size == 9);
    CHECK(fixture.vfs.Stat("/sdcard/log").generation == generation);
    CHECK(fixture.Call(146, {fd, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(146, {0xffffffffU, 0, 0, 0, 0, 0}) == -9);
    CHECK(fixture.Call(5, {0x20000, 0x1000000U | 0x401U, 0, 0, 0, 0}) == -22);
    CHECK(fixture.Call(55, {fd, 3, 0, 0, 0, 0}) == 0x20401);  // WRONLY | APPEND | LARGEFILE
    const auto reader = fixture.vfs.Open("/sdcard/log", {.read = true});
    std::array<std::byte, 9> bytes{};
    REQUIRE(fixture.vfs.Read(reader, bytes) == bytes.size());
    CHECK(bytes == std::array{std::byte{'b'}, std::byte{'a'}, std::byte{'s'}, std::byte{'e'}, std::byte{'1'},
                              std::byte{'2'}, std::byte{'3'}, std::byte{'A'}, std::byte{'B'}});
    fixture.vfs.Close(reader);
    fixture.vfs.Close(opened);
    fixture.vfs.Close(duplicate);
}

TEST_CASE("VFS-08 large append writes stay one record across the transfer scratch boundary") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/sdcard");
    constexpr std::uint32_t base = 0x300000;
    constexpr std::uint32_t length = 64U * 1024U + 3U;
    fixture.memory.Map({GuestAddress{base}, 128U * 1024U},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    std::vector<std::byte> payload(length);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::byte>('a' + i % 26);
    fixture.memory.Write(GuestAddress{base}, payload);
    fixture.WriteString(0x20000, "/sdcard/log");
    const auto opened = fixture.Call(5, {0x20000, 0x441, 0, 0, 0, 0});
    REQUIRE(opened >= 3);
    const auto fd = static_cast<std::uint32_t>(opened);
    REQUIRE(fixture.Call(4, {fd, base, length, 0, 0, 0}) == static_cast<std::int32_t>(length));
    CHECK(fixture.vfs.Stat("/sdcard/log").generation == 2);  // one committed write, not two chunks
    CHECK(fixture.Call(19, {fd, 0, 0, 0, 0, 0}) == 0);
    REQUIRE(fixture.Call(181, {fd, base, length, 0, 0, 0}) == static_cast<std::int32_t>(length));
    CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == 0);
    CHECK(fixture.vfs.Stat("/sdcard/log").generation == 3);
    const auto reader = fixture.vfs.Open("/sdcard/log", {.read = true});
    std::vector<std::byte> actual(length * 2U);
    REQUIRE(fixture.vfs.Read(reader, actual) == actual.size());
    CHECK(std::equal(payload.begin(), payload.end(), actual.begin()));
    CHECK(std::equal(payload.begin(), payload.end(), actual.begin() + length));
    CHECK(fixture.vfs.IoStatistics().resource_memory_bytes == 0);
    fixture.vfs.Close(opened);
    fixture.vfs.Close(reader);
}

TEST_CASE("VFS-08 writev staging uses the shared resource budget before mutation") {
    MetadataSyscallFixture fixture({.resource_memory_budget_bytes = 1});
    fixture.vfs.CreateDirectory("/sdcard");
    fixture.WriteString(0x20000, "/sdcard/log");
    const auto opened = fixture.Call(5, {0x20000, 0x441, 0, 0, 0, 0});
    REQUIRE(opened >= 3);
    fixture.WriteString(0x20300, "abc");
    const std::array vector{std::byte{0}, std::byte{3}, std::byte{2}, std::byte{0},
                            std::byte{3}, std::byte{0}, std::byte{0}, std::byte{0}};
    fixture.memory.Write(GuestAddress{0x20400}, vector);
    CHECK(fixture.Call(146, {static_cast<std::uint32_t>(opened), 0x20400, 1, 0, 0, 0}) == -28);
    CHECK(fixture.vfs.Stat("/sdcard/log").size == 0);
    CHECK(fixture.vfs.Seek(opened, 0, ogplay::runtime::VfsSeekWhence::current) == 0);
    fixture.vfs.Close(opened);
}

TEST_CASE("Android getdents64 emits aligned records and pages") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/sdcard");
    fixture.WriteString(0x20000, "/sdcard/dir");
    REQUIRE(fixture.Call(39, {0x20000, 0755, 0, 0, 0, 0}) == 0);
    for (const auto* name : {"/sdcard/dir/a.saV", "/sdcard/dir/B.sav"}) {
        fixture.WriteString(0x20100, name);
        const auto descriptor = fixture.Call(5, {0x20100, 0x40 | 1, 0, 0, 0, 0});
        REQUIRE(descriptor >= 3);
        REQUIRE(fixture.Call(6, {static_cast<std::uint32_t>(descriptor), 0, 0, 0, 0, 0}) == 0);
    }

    // The guest obtains its directory descriptor through open(O_DIRECTORY),
    // not a test-only direct VFS call. The flag combination is exactly what
    // ARM bionic opendir() issues: O_RDONLY | O_DIRECTORY | O_CLOEXEC with
    // the ARM EABI value O_DIRECTORY = 040000 (arch/arm asm/fcntl.h).
    fixture.WriteString(0x20000, "/sdcard/dir");
    constexpr std::uint32_t kODirectory = 0x4000;
    constexpr std::uint32_t kOCloexec = 0x80000;
    const auto directory = fixture.Call(5, {0x20000, kODirectory | kOCloexec, 0, 0, 0, 0});
    REQUIRE(directory >= 3);

    // One 32-byte record fits. The second entry must remain pending for the
    // next call instead of being consumed and turned into -EINVAL.
    const auto written = fixture.Call(217, {static_cast<std::uint32_t>(directory), 0x20400, 32, 0, 0, 0});
    REQUIRE(written == 32);

    // linux_dirent64: u64 ino, s64 off, u16 reclen, u8 type, char name[].
    const auto reclen = fixture.ReadField(0x20400, 16, 2);
    CHECK(fixture.ReadField(0x20400, 0, 8) == fixture.vfs.Stat("/sdcard/dir/a.saV").inode);
    CHECK(reclen % 8 == 0);
    CHECK(fixture.ReadField(0x20400, 18, 1) == 8);  // DT_REG
    std::vector<std::byte> name(6);                 // "a.saV" plus its NUL
    fixture.memory.Read(GuestAddress{0x20400 + 19}, name);
    CHECK(static_cast<char>(name[0]) == 'a');
    CHECK(static_cast<char>(name[4]) == 'V');
    CHECK(static_cast<char>(name[5]) == '\0');
    CHECK(static_cast<std::uint64_t>(written) == reclen);

    const auto second = fixture.Call(217, {static_cast<std::uint32_t>(directory), 0x20400, 32, 0, 0, 0});
    CHECK(second == 32);
    CHECK(fixture.ReadField(0x20400, 0, 8) == fixture.vfs.Stat("/sdcard/dir/B.sav").inode);
    std::vector<std::byte> second_name(6);
    fixture.memory.Read(GuestAddress{0x20400 + 19}, second_name);
    CHECK(static_cast<char>(second_name[0]) == 'B');
    CHECK(fixture.Call(217, {static_cast<std::uint32_t>(directory), 0x20400, 32, 0, 0, 0}) == 0);

    // fstat64 sees a directory and fsync(dirfd) is a safe metadata barrier.
    CHECK(fixture.Call(197, {static_cast<std::uint32_t>(directory), 0x20200, 0, 0, 0, 0}) == 0);
    CHECK((fixture.ReadField(0x20200, 16, 4) & 0170000U) == 0040000U);
    CHECK(fixture.Call(118, {static_cast<std::uint32_t>(directory), 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(directory), 0, 0, 0, 0, 0}) == 0);
}

TEST_CASE("Android fstat64 preserves the live file descriptor offset") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/sdcard");
    fixture.WriteString(0x20000, "/sdcard/save.dat");
    const auto descriptor = fixture.Call(5, {0x20000, 0x40 | 2, 0, 0, 0, 0});
    REQUIRE(descriptor >= 3);
    const std::array payload{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    fixture.memory.Write(GuestAddress{0x20300}, payload);
    REQUIRE(fixture.Call(4, {static_cast<std::uint32_t>(descriptor), 0x20300, 3, 0, 0, 0}) == 3);
    REQUIRE(fixture.Call(19, {static_cast<std::uint32_t>(descriptor), 1, 0, 0, 0, 0}) == 1);

    CHECK(fixture.Call(197, {static_cast<std::uint32_t>(descriptor), 0x20200, 0, 0, 0, 0}) == 0);
    CHECK(fixture.ReadField(0x20200, 48, 8) == 3);
    CHECK(fixture.Call(3, {static_cast<std::uint32_t>(descriptor), 0x20320, 1, 0, 0, 0}) == 1);
    std::array<std::byte, 1> next{};
    fixture.memory.Read(GuestAddress{0x20320}, next);
    CHECK(next[0] == std::byte{'b'});
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(descriptor), 0, 0, 0, 0, 0}) == 0);
}

TEST_CASE("Android access, rename and positional IO keep their contracts") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/sdcard");
    fixture.WriteString(0x20000, "/sdcard/old.sav");
    const auto descriptor = fixture.Call(5, {0x20000, 0x40 | 1, 0, 0, 0, 0});
    REQUIRE(descriptor >= 3);
    const std::array payload{std::byte{'0'}, std::byte{'1'}, std::byte{'2'}, std::byte{'3'}};
    fixture.memory.Write(GuestAddress{0x20300}, payload);
    REQUIRE(fixture.Call(4, {static_cast<std::uint32_t>(descriptor), 0x20300, 4, 0, 0, 0}) == 4);

    // pwrite64 must not disturb the descriptor offset.
    const std::array patch{std::byte{'X'}};
    fixture.memory.Write(GuestAddress{0x20310}, patch);
    CHECK(fixture.Call(181, {static_cast<std::uint32_t>(descriptor), 0x20310, 1, 0, 1, 0}) == 1);
    const std::array tail{std::byte{'4'}};
    fixture.memory.Write(GuestAddress{0x20320}, tail);
    CHECK(fixture.Call(4, {static_cast<std::uint32_t>(descriptor), 0x20320, 1, 0, 0, 0}) == 1);
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(descriptor), 0, 0, 0, 0, 0}) == 0);

    const auto reader = fixture.Call(5, {0x20000, 0, 0, 0, 0, 0});
    REQUIRE(reader >= 3);
    CHECK(fixture.Call(180, {static_cast<std::uint32_t>(reader), 0x20330, 5, 0, 0, 0}) == 5);
    std::vector<std::byte> read_back(5);
    fixture.memory.Read(GuestAddress{0x20330}, read_back);
    CHECK(static_cast<char>(read_back[1]) == 'X');
    CHECK(static_cast<char>(read_back[4]) == '4');
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(reader), 0, 0, 0, 0, 0}) == 0);

    // access: F_OK on a present file, ENOENT on an absent one.
    CHECK(fixture.Call(33, {0x20000, 0, 0, 0, 0, 0}) == 0);
    fixture.WriteString(0x20100, "/sdcard/new.sav");
    CHECK(fixture.Call(33, {0x20100, 0, 0, 0, 0, 0}) == -2);

    CHECK(fixture.Call(38, {0x20000, 0x20100, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(33, {0x20100, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(33, {0x20000, 0, 0, 0, 0, 0}) == -2);
}

TEST_CASE("Android large file IO exceeds sixteen MiB with bounded transfers") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/sdcard");
    constexpr std::uint32_t size = 17U * 1024U * 1024U + 123U;
    constexpr std::uint32_t base = 0x100000U;
    fixture.memory.Map({GuestAddress{base}, 18U * 1024U * 1024U},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    std::vector<std::byte> expected(size);
    for (std::size_t i = 0; i < expected.size(); ++i)
        expected[i] = static_cast<std::byte>((i * 37U + i / 65536U) & 255U);
    fixture.memory.Write(GuestAddress{base}, expected);
    fixture.WriteString(0x20000, "/sdcard/large.bin");
    const auto opened = fixture.Call(5, {0x20000, 0x42, 0, 0, 0, 0});
    REQUIRE(opened >= 3);
    const auto fd = static_cast<std::uint32_t>(opened);
    for (const auto number : {4U, 181U}) {
        REQUIRE(fixture.Call(number, {fd, base, size, 0, 0, 0}) == size);
        CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == size);
    }
    for (const auto number : {180U, 3U}) {
        std::vector<std::byte> zeros(size);
        fixture.memory.Write(GuestAddress{base}, zeros);
        if (number == 3U) REQUIRE(fixture.Call(19, {fd, 0, 0, 0, 0, 0}) == 0);
        // EOF in the last transfer must return actual bytes, not the request.
        REQUIRE(fixture.Call(number, {fd, base, size + 100U, 0, 0, 0}) == size);
        fixture.memory.Read(GuestAddress{base}, zeros);
        CHECK(zeros == expected);
        CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == size);
    }
    CHECK(fixture.Call(180, {fd, 0, 1, 0, 0, 0}) == -14);
    CHECK(fixture.Call(181, {fd, 0, 1, 0, 0, 0}) == -14);
    CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == size);
    // A fault after one completed chunk preserves that progress.
    constexpr std::uint32_t tail = base + 18U * 1024U * 1024U - 65536U;
    REQUIRE(fixture.Call(19, {fd, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(3, {fd, tail, 131072, 0, 0, 0}) == 65536);
    CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == 65536);
    for (const auto number : {180U, 181U}) {
        CHECK(fixture.Call(number, {fd, tail, 131072, 0, 0, 0}) == 65536);
        CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == 65536);
        CHECK(fixture.Call(number, {fd, base, 1, 0, 0, 0x80000000U}) == -22);
        CHECK(fixture.Call(number, {9999, base, size, 0, 0, 0}) == -9);
    }
    CHECK(fixture.Call(4, {fd, tail, 131072, 0, 0, 0}) == 65536);
    CHECK(fixture.Call(19, {fd, 0, 1, 0, 0, 0}) == 131072);
}

TEST_CASE("VFS-09 Android cwd syscalls share directory state and validate errors") {
    MetadataSyscallFixture fixture;
    CHECK(fixture.Call(183, {0x20200, 2}) == 2);
    CHECK(fixture.memory.Read8(GuestAddress{0x20200}) == '/');
    CHECK(fixture.memory.Read8(GuestAddress{0x20201}) == 0);
    CHECK(fixture.Call(183, {0x20200, 1}) == -34);
    CHECK(fixture.Call(183, {0x20200, 0}) == -34);
    CHECK(fixture.Call(183, {0, 128}) == -14);
    const std::array contents{std::byte{0x42}};
    fixture.vfs.PutFile("/sdcard/Games/Example/data/file.bin", contents, false);
    fixture.WriteString(0x20000, "/SDCARD/games/EXAMPLE");
    CHECK(fixture.Call(12, {0x20000}) == 0);
    fixture.WriteString(0x20000, "data/file.bin");
    const auto fd = fixture.Call(5, {0x20000, 0});
    REQUIRE(fd >= 3);
    CHECK(fixture.Call(3, {static_cast<std::uint32_t>(fd), 0x20200, 1}) == 1);
    CHECK(fixture.memory.Read8(GuestAddress{0x20200}) == 0x42);
    CHECK(fixture.Call(133, {static_cast<std::uint32_t>(fd)}) == -20);
    CHECK(fixture.Call(133, {999}) == -9);
    CHECK(fixture.Call(12, {0}) == -14);
    for (const auto& [path, error] : std::vector<std::pair<std::string, int>>{
             {"", -2}, {"missing", -2}, {"missing/..", -2}, {"data/file.bin", -20}, {"data/file.bin/..", -20}}) {
        fixture.WriteString(0x20000, path);
        CHECK(fixture.Call(12, {0x20000}) == error);
        CHECK(fixture.vfs.WorkingDirectory() == "/SDCARD/games/EXAMPLE");
    }
    fixture.WriteString(0x20000, "data/..");
    CHECK(fixture.Call(12, {0x20000}) == 0);
    const auto dir = fixture.vfs.OpenDirectory("data");
    fixture.WriteString(0x20000, "/");
    CHECK(fixture.Call(12, {0x20000}) == 0);
    CHECK(fixture.Call(133, {static_cast<std::uint32_t>(dir)}) == 0);
    // getcwd keeps the guest spelling; lookups stay case-insensitive.
    const std::string cwd = "/SDCARD/games/EXAMPLE/data";
    CHECK(fixture.Call(183, {0x20200, static_cast<std::uint32_t>(cwd.size())}) == -34);
    CHECK(fixture.Call(183, {0x20200, static_cast<std::uint32_t>(cwd.size() + 1)}) == cwd.size() + 1);
    for (std::size_t i = 0; i <= cwd.size(); ++i)
        CHECK(fixture.memory.Read8(GuestAddress{0x20200}.Add(i)) == (i == cwd.size() ? 0 : cwd[i]));
    fixture.WriteString(0x20000, "/../../");
    CHECK(fixture.Call(12, {0x20000}) == 0);
    CHECK(fixture.vfs.WorkingDirectory() == "/");
    fixture.vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
    fixture.WriteString(0x20000, "/storage/emulated/0/GAMES/example");
    CHECK(fixture.Call(12, {0x20000}) == 0);
    // An alias renames the node, so its prefix takes the canonical spelling.
    CHECK(fixture.vfs.WorkingDirectory() == "/sdcard/GAMES/example");
    fixture.vfs.Close(dir);
    CHECK(fixture.Call(133, {static_cast<std::uint32_t>(dir)}) == -9);
}

TEST_CASE("VFS-09 removed cwd does not rebind when the pathname is recreated") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/empty");
    const auto dir = fixture.vfs.OpenDirectory("/empty");
    fixture.vfs.SetWorkingDirectory("/empty");
    fixture.vfs.RemoveDirectory("/empty");
    fixture.vfs.CreateDirectory("/empty");
    CHECK(fixture.Call(183, {0x20200, 128}) == -2);
    fixture.WriteString(0x20000, "relative");
    CHECK(fixture.Call(5, {0x20000, 0}) == -2);
    fixture.vfs.SetWorkingDirectory("/");
    CHECK(fixture.Call(133, {static_cast<std::uint32_t>(dir)}) == 0);
    CHECK(fixture.Call(183, {0x20200, 128}) == -2);
}

TEST_CASE("VFS-09 root directory reports Linux errors for file operations") {
    MetadataSyscallFixture fixture;
    fixture.WriteString(0x20000, "/");
    CHECK(fixture.Call(5, {0x20000, 0}) == -21);
    CHECK(fixture.Call(40, {0x20000}) == -16);
    fixture.WriteString(0x20100, "/moved");
    CHECK(fixture.Call(38, {0x20000, 0x20100}) == -16);
    CHECK(fixture.vfs.Stat("/").is_directory);
}

TEST_CASE("VFS-09 Android AT_FDCWD uses the shared cwd") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/parent");
    fixture.vfs.SetWorkingDirectory("/parent");
    fixture.WriteString(0x20000, "child");
    CHECK(fixture.Call(323, {0xffffff9c, 0x20000, 0755}) == 0);
    CHECK(fixture.vfs.Stat("/parent/child").is_directory);
    CHECK(fixture.Call(327, {0xffffff9c, 0x20000, 0x20200}) == 0);
    CHECK(fixture.Call(328, {0xffffff9c, 0x20000, 0x200}) == 0);
    CHECK(fixture.Call(323, {7, 0x20000, 0755}) == -95);
}

TEST_CASE("VFS-11 file syscalls resolve parent segments without changing cwd") {
    MetadataSyscallFixture fixture;
    const std::array bytes{std::byte{0x42}};
    fixture.vfs.PutFile("/scene/models/mesh.bin", bytes, false);
    fixture.vfs.PutFile("/scene/textures/sprite.bin", bytes, false);
    fixture.vfs.SetWorkingDirectory("/scene/models");
    fixture.WriteString(0x20000, "../textures/sprite.bin");
    for (const bool at : {false, true}) {
        fixture.WriteString(0x20000, at ? "/scene/models/../textures/sprite.bin" : "../textures/sprite.bin");
        const auto fd = at ? fixture.Call(322, {0xffffff9c, 0x20000, 0}) : fixture.Call(5, {0x20000, 0});
        REQUIRE(fd >= 3);
        CHECK(fixture.Call(3, {static_cast<std::uint32_t>(fd), 0x20300, 1}) == 1);
        CHECK(fixture.memory.Read8(GuestAddress{0x20300}) == 0x42);
        CHECK(fixture.Call(6, {static_cast<std::uint32_t>(fd)}) == 0);
    }
    CHECK(fixture.Call(195, {0x20000, 0x20200}) == 0);
    CHECK(fixture.Call(33, {0x20000, 0}) == 0);
    fixture.WriteString(0x20000, "missing/../mesh.bin");
    CHECK(fixture.Call(5, {0x20000, 0}) == -2);
    fixture.WriteString(0x20000, "/scene/models/mesh.bin/../mesh.bin");
    CHECK(fixture.Call(322, {0xffffff9c, 0x20000, 0}) == -20);
    CHECK(fixture.vfs.WorkingDirectory() == "/scene/models");
}

TEST_CASE("VFS-05 file mapping descriptions preserve identity offsets and splits") {
    for (const auto flags : {1U, 2U}) {
        ogplay::core::CapabilityLedger ledger;
        auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
        ogplay::memory::AddressSpace memory;
        ogplay::runtime::VirtualFileSystem vfs;
        vfs.PutFile("/Package.apk", std::vector<std::byte>(5 * 4096), false);
        vfs.AddPathAlias("/alias", "/Package.apk");
        const auto fd = vfs.Open("/alias", {.read = true});
        const auto info = vfs.DescriptorInfo(fd);
        ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
        ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
        const auto& api = dispatcher.memory_mappings;
        const auto result = api.map({ogplay::memory::GuestAddress{}, 3 * 4096, 1, flags, fd, 1});
        REQUIRE(result > 0);
        const ogplay::memory::GuestAddress address{static_cast<std::uint32_t>(result)};
        vfs.Close(fd);
        auto files = api.describe();
        REQUIRE(files.size() == 1);
        CHECK(files[0].path == "/Package.apk");
        CHECK(files[0].offset == 4096);
        CHECK(files[0].device == info.device);
        CHECK(files[0].inode == info.inode);
        CHECK(files[0].shared == (flags == 1));
        REQUIRE(api.unmap(address.Add(4096), 4096) == 0);
        files = api.describe();
        REQUIRE(files.size() == 2);
        CHECK(files[0].range == ogplay::memory::GuestRange{address, 4096});
        CHECK(files[0].offset == 4096);
        CHECK(files[1].range == ogplay::memory::GuestRange{address.Add(8192), 4096});
        CHECK(files[1].offset == 12288);
        CHECK(files[1].path == "/Package.apk");
        // A fixed anonymous replacement removes the remaining right interval.
        REQUIRE(api.map({address.Add(8192), 4096, 1, 0x32, -1, 0}) == result + 8192);
        REQUIRE(api.describe().size() == 1);
        REQUIRE(api.unmap(address, 4096) == 0);
        CHECK(api.describe().empty());
    }
}

TEST_CASE("VFS-05 generated proc files share ARM access open and read semantics") {
    MetadataSyscallFixture fixture;
    auto registration = fixture.vfs.RegisterGeneratedReadOnly("/proc/self/maps", 64, [] {
        const std::string text = "00010000-00011000 rw-p 00000000 00:00 0\n";
        const auto bytes = std::as_bytes(std::span{text.data(), text.size()});
        return std::vector<std::byte>(bytes.begin(), bytes.end());
    });
    fixture.WriteString(0x20000, "/proc/self/maps");
    CHECK(fixture.Call(33, {0x20000, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(33, {0x20000, 2, 0, 0, 0, 0}) == -13);
    const auto fd = fixture.Call(5, {0x20000, 0, 0, 0, 0, 0});
    REQUIRE(fd >= 3);
    CHECK(fixture.Call(3, {static_cast<std::uint32_t>(fd), 0x20300, 8, 0, 0, 0}) == 8);
    CHECK(fixture.memory.Read8(GuestAddress{0x20300}) == '0');
    registration.reset();
    CHECK(fixture.Call(33, {0x20000, 0, 0, 0, 0, 0}) == -2);
    CHECK(fixture.Call(5, {0x20000, 0, 0, 0, 0, 0}) == -2);
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(fd), 0, 0, 0, 0, 0}) == 0);
}

TEST_CASE("VFS-06 ARM random device flags metadata and errors") {
    MetadataSyscallFixture fixture;
    unsigned reads{};
    auto device = fixture.vfs.RegisterReadOnlyCharacterDevice("/dev/urandom", 0x109, [&](auto bytes) -> std::size_t {
        ++reads;
        if (reads == 3) throw std::runtime_error("OS entropy unavailable");
        std::ranges::fill(bytes, static_cast<std::byte>(reads));
        return bytes.size();
    });
    fixture.WriteString(0x20000, "/dev/urandom");
    // Observed Mono flags: O_RDONLY | O_NOCTTY | O_NONBLOCK | O_LARGEFILE.
    const auto fd = fixture.Call(5, {0x20000, 0x20900, 0, 0, 0, 0});
    REQUIRE(fd >= 3);
    const auto raw = static_cast<std::uint32_t>(fd);
    CHECK(fixture.Call(197, {raw, 0x20200, 0, 0, 0, 0}) == 0);
    CHECK(fixture.ReadField(0x20200, 16, 4) == 0020444);
    CHECK(fixture.ReadField(0x20200, 32, 8) == 0x109);
    CHECK(fixture.ReadField(0x20200, 48, 8) == 0);
    CHECK(fixture.ReadField(0x20200, 64, 8) == 0);
    CHECK(fixture.Call(195, {0x20000, 0x20200, 0, 0, 0, 0}) == 0);
    CHECK(fixture.ReadField(0x20200, 16, 4) == 0020444);
    CHECK(fixture.Call(3, {raw, 0x20300, 128, 0, 0, 0}) == 128);
    CHECK(fixture.memory.Read8(GuestAddress{0x20300}) == 1);
    const auto duplicate = fixture.Call(41, {raw, 0, 0, 0, 0, 0});
    REQUIRE(duplicate > fd);
    CHECK(fixture.Call(6, {raw, 0, 0, 0, 0, 0}) == 0);
    const auto dup = static_cast<std::uint32_t>(duplicate);
    CHECK(fixture.Call(3, {dup, 0x20300, 128, 0, 0, 0}) == 128);
    CHECK(fixture.memory.Read8(GuestAddress{0x20300}) == 2);
    CHECK(fixture.Call(3, {dup, 0x20300, 128, 0, 0, 0}) == -5);
    CHECK(fixture.memory.Read8(GuestAddress{0x20300}) == 2);
    CHECK(fixture.Call(3, {dup, 0xdead0000, 128, 0, 0, 0}) == -14);
    CHECK(reads == 3);
    CHECK(fixture.Call(19, {dup, 0, 0, 0, 0, 0}) == -29);
    CHECK(fixture.Call(180, {dup, 0x20300, 128, 0, 0, 0}) == -29);
    CHECK(fixture.Call(118, {dup, 0, 0, 0, 0, 0}) == -22);
    CHECK(fixture.Call(5, {0x20000, 0x20901, 0, 0, 0, 0}) == -13);
    CHECK(fixture.Call(5, {0x20000, 0x20940, 0, 0, 0, 0}) == -13);
    CHECK(fixture.Call(5, {0x20000, 0x200000, 0, 0, 0, 0}) == -22);
    fixture.WriteString(0x20000, "/dev");
    const auto dir = fixture.Call(5, {0x20000, 0x4000, 0, 0, 0, 0});
    REQUIRE(dir >= 3);
    CHECK(fixture.Call(217, {static_cast<std::uint32_t>(dir), 0x20400, 128, 0, 0, 0}) > 0);
    CHECK(fixture.memory.Read8(GuestAddress{0x20400 + 18}) == 2);  // DT_CHR
    device.reset();
    CHECK(fixture.Call(3, {dup, 0x20300, 128, 0, 0, 0}) == -5);
    CHECK(fixture.Call(6, {dup, 0, 0, 0, 0, 0}) == 0);
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(dir), 0, 0, 0, 0, 0}) == 0);
}

TEST_CASE("VFS-06 ARM zero device IO metadata and anonymous private mappings") {
    MetadataSyscallFixture f;
    ogplay::runtime::BindAndroidMemorySyscalls(f.dispatcher, f.memory);
    auto device =
        f.vfs.RegisterCharacterDevice("/dev/zero", 0x105,
                                      [](auto bytes) {
                                          std::ranges::fill(bytes, std::byte{0});
                                          return bytes.size();
                                      },
                                      {.discard_writes = true, .zero_page_mapping = true, .seek_returns_zero = true});
    f.WriteString(0x20000, "/dev/zero");
    const auto opened = f.Call(5, {0x20000, 2, 0, 0, 0, 0});  // O_RDWR
    REQUIRE(opened >= 3);
    const auto fd = static_cast<std::uint32_t>(opened);
    CHECK(f.Call(33, {0x20000, 2, 0, 0, 0, 0}) == 0);  // W_OK
    CHECK(f.Call(197, {fd, 0x20200, 0, 0, 0, 0}) == 0);
    CHECK(f.ReadField(0x20200, 16, 4) == 0020666);
    CHECK(f.ReadField(0x20200, 32, 8) == 0x105);
    f.memory.Write32(GuestAddress{0x20300}, 0xffffffff);
    CHECK(f.Call(4, {fd, 0x20300, 128, 0, 0, 0}) == 128);
    CHECK(f.Call(3, {fd, 0x20300, 128, 0, 0, 0}) == 128);
    std::array<std::byte, 128> bytes;
    f.memory.Read(GuestAddress{0x20300}, bytes);
    CHECK(std::ranges::all_of(bytes, [](auto byte) { return byte == std::byte{0}; }));
    CHECK(f.Call(19, {fd, 123, 2, 0, 0, 0}) == 0);
    CHECK(f.Call(180, {fd, 0x20300, 128, 0, 0, 0}) == -29);
    CHECK(f.Call(192, {0, 4096, 3, 1, fd, 0}) == -38);  // MAP_SHARED
    const auto write_only = f.Call(5, {0x20000, 1, 0, 0, 0, 0});
    REQUIRE(write_only >= 3);
    CHECK(f.Call(192, {0, 4096, 3, 2, static_cast<std::uint32_t>(write_only), 0}) == -13);
    CHECK(f.Call(6, {static_cast<std::uint32_t>(write_only), 0, 0, 0, 0, 0}) == 0);
    CHECK(f.Call(192, {0, 4096, 3, 2, fd, UINT32_MAX}) == -75);
    // Every valid protection, including EXEC/NONE, and a nonzero offset without overflow.
    for (std::uint32_t prot = 0; prot < 8; ++prot) {
        const auto mapped = std::bit_cast<std::uint32_t>(f.Call(192, {0, 4096, prot, 2, fd, 0xfffffffe}));
        REQUIRE(mapped == 0xb6fff000U);
        CHECK(f.Call(125, {mapped, 4096, 7, 0, 0, 0}) == 0);
        std::array<std::byte, 4096> page;
        f.memory.Read(GuestAddress{mapped}, page);
        CHECK(std::ranges::all_of(page, [](auto byte) { return byte == std::byte{0}; }));
        f.memory.Write32(GuestAddress{mapped}, 0x12345678);
        CHECK(f.memory.Read32(GuestAddress{mapped}) == 0x12345678);
        // DONTNEED clears anonymous pages; file snapshots would reject it.
        CHECK(f.Call(220, {mapped, 4096, 4, 0, 0, 0}) == 0);
        CHECK(f.memory.Read32(GuestAddress{mapped}) == 0);
        CHECK(f.Call(91, {mapped, 4096, 0, 0, 0, 0}) == 0);
    }
    const auto read_only = f.Call(5, {0x20000, 0x240, 0, 0, 0, 0});  // O_CREAT|O_TRUNC|O_RDONLY
    REQUIRE(read_only >= 3);
    const auto mapped =
        std::bit_cast<std::uint32_t>(f.Call(192, {0, 4096, 3, 2, static_cast<std::uint32_t>(read_only), 0}));
    REQUIRE(mapped == 0xb6fff000U);
    CHECK(f.Call(6, {static_cast<std::uint32_t>(read_only), 0, 0, 0, 0, 0}) == 0);
    CHECK(f.Call(6, {fd, 0, 0, 0, 0, 0}) == 0);
    device.reset();
    f.memory.Write32(GuestAddress{mapped}, 42);
    CHECK(f.memory.Read32(GuestAddress{mapped}) == 42);
    CHECK(f.Call(91, {mapped, 4096, 0, 0, 0, 0}) == 0);
}

TEST_CASE("VFS-06 ARM null device discards writes returns EOF and rejects mmap") {
    MetadataSyscallFixture f;
    ogplay::runtime::BindAndroidMemorySyscalls(f.dispatcher, f.memory);
    auto device = f.vfs.RegisterCharacterDevice("/dev/null", 0x103, [](auto) -> std::size_t { return 0; },
                                                {.discard_writes = true, .seek_returns_zero = true});
    f.WriteString(0x20000, "/dev/null");
    const auto opened = f.Call(5, {0x20000, 2, 0, 0, 0, 0});
    REQUIRE(opened >= 3);
    const auto fd = static_cast<std::uint32_t>(opened);
    CHECK(f.Call(197, {fd, 0x20200, 0, 0, 0, 0}) == 0);
    CHECK(f.ReadField(0x20200, 16, 4) == 0020666);
    CHECK(f.ReadField(0x20200, 32, 8) == 0x103);
    f.memory.Write32(GuestAddress{0x20300}, 0x12345678);
    CHECK(f.Call(3, {fd, 0x20300, 128, 0, 0, 0}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20300}) == 0x12345678);
    CHECK(f.Call(4, {fd, 0x20300, 128, 0, 0, 0}) == 128);
    CHECK(f.Call(19, {fd, 123, 1, 0, 0, 0}) == 0);
    CHECK(f.Call(180, {fd, 0x20300, 128, 0, 0, 0}) == -29);
    CHECK(f.Call(192, {0, 4096, 3, 2, fd, 0}) == -19);
    CHECK(f.Call(6, {fd, 0, 0, 0, 0, 0}) == 0);
}

TEST_CASE("VFS-06 ARM device transfers preserve completed bytes on later failure") {
    MetadataSyscallFixture fixture;
    fixture.memory.Map({GuestAddress{0x30000}, 128U * 1024U},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    unsigned calls{};
    auto device = fixture.vfs.RegisterReadOnlyCharacterDevice("/dev/test", 0, [&](auto bytes) -> std::size_t {
        if (++calls == 2) throw std::runtime_error("random failed");
        std::ranges::fill(bytes, std::byte{0xa5});
        return bytes.size();
    });
    fixture.WriteString(0x20000, "/dev/test");
    const auto fd = fixture.Call(322, {0xffffff9c, 0x20000, 0x20900, 0, 0, 0});
    REQUIRE(fd >= 3);
    CHECK(fixture.Call(3, {static_cast<std::uint32_t>(fd), 0x30000, 128U * 1024U, 0, 0, 0}) == 65536);
    CHECK(fixture.memory.Read8(GuestAddress{0x3ffff}) == 0xa5);
    CHECK(fixture.memory.Read8(GuestAddress{0x40000}) == 0);
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(fd), 0, 0, 0, 0, 0}) == 0);
}

TEST_CASE("ARM stat64 identities distinguish Mono exclusive opens and agree across exits") {
    MetadataSyscallFixture fixture;
    fixture.vfs.CreateDirectory("/sdcard");
    fixture.vfs.CreateDirectory("/sdcard/events");
    std::array<std::pair<std::uint64_t, std::uint64_t>, 2> identities;
    std::array<std::int32_t, 2> descriptors;
    // Mono registers FileShare.None after each open/fstat; keep both empty files live.
    for (std::size_t i = 0; i < descriptors.size(); ++i) {
        const auto path = i == 0 ? "/sdcard/events/A" : "/sdcard/events/B";
        fixture.WriteString(0x20000, path);
        descriptors[i] = fixture.Call(5, {0x20000, 0x42});
        REQUIRE(descriptors[i] >= 3);
        const auto expected = fixture.vfs.Stat(path);
        for (const auto syscall : {197U, 195U, 196U, 327U}) {
            const auto result =
                syscall == 197   ? fixture.Call(syscall, {static_cast<std::uint32_t>(descriptors[i]), 0x20200})
                : syscall == 327 ? fixture.Call(syscall, {static_cast<std::uint32_t>(-100), 0x20000, 0x20200, 0})
                                 : fixture.Call(syscall, {0x20000, 0x20200});
            REQUIRE(result == 0);
            CHECK(fixture.ReadField(0x20200, 0, 8) == expected.device);
            CHECK(fixture.ReadField(0x20200, 12, 4) == expected.inode);
            CHECK(fixture.ReadField(0x20200, 96, 8) == expected.inode);
            CHECK(fixture.ReadField(0x20200, 44, 4) == 0);
        }
        identities[i] = {fixture.ReadField(0x20200, 0, 8), fixture.ReadField(0x20200, 96, 8)};
        CHECK(identities[i].first != 0);
        CHECK(identities[i].second != 0);
    }
    CHECK(identities[0] != identities[1]);
    for (const auto fd : descriptors)
        fixture.vfs.Close(fd);
}

TEST_CASE("Android mmap placement skips host windows and fixed rejection preserves every page") {
    using namespace ogplay;
    core::CapabilityLedger ledger;
    auto dispatcher = runtime::CreateAndroidArmSyscallDispatcher(ledger);
    memory::AddressSpace space;
    for (const auto& window : runtime::guest_layout::kReservedWindows)
        space.ReserveWindow(window);
    runtime::BindAndroidMemorySyscalls(dispatcher, space);
    runtime::A32SyscallFrame frame;
    frame.number = 192;
    frame.arguments = {0, 0x01000000U, 0, 0x22, 0xffffffffU, 0};
    // Top-down placement fills [0x7f000000, 0xb7000000), skips the host window, then falls back above mmap_base.
    for (std::uint32_t top = 0xb7000000U; top != 0x7f000000U; top -= 0x01000000U)
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == top - 0x01000000U);
    for (std::uint32_t top = 0x6a000000U; top != 0x60000000U; top -= 0x01000000U)
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == top - 0x01000000U);
    frame.arguments[1] = 4096;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb7000000U);
    const auto rw = memory::PageProtection::read | memory::PageProtection::write;
    const memory::GuestAddress edge{0x6a000000U};
    space.Map({edge, 4096}, rw);
    space.Write32(edge, 0x12345678);
    space.Protect({edge.Subtract(4096), 4096}, rw);
    space.Write32(edge.Subtract(4096), 0x87654321);
    const auto before = space.TrySnapshot()->generation;
    frame.arguments = {edge.Value() - 4096U, 8192, 3, 0x32, 0xffffffffU, 0};
    CHECK(dispatcher.Dispatch(frame) == -12);  // even a partial intersection rejects the whole request
    CHECK(space.TrySnapshot()->generation == before);
    CHECK(space.Read32(edge) == 0x12345678);
    CHECK(space.Read32(edge.Subtract(4096)) == 0x87654321);
    frame.arguments = {0x6a10d000U, 4096, 3, 0x32, 0xffffffffU, 0};
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[3] = 0x12;  // file-backed MAP_FIXED also rejects before resolving its fd
    CHECK(dispatcher.Dispatch(frame) == -12);
    CHECK_THROWS_AS(space.ValidateMapped({memory::GuestAddress{0x6a10d000U}, 4096}), memory::MemoryFault);
    CHECK(std::ranges::any_of(ledger.Unimplemented(),
                              [](const auto& hit) { return hit.id == "memory.map_fixed_reserved_window"; }));
    frame.number = 45;  // brk owns its explicit Map inside the separate reserved window
    frame.arguments = {0x50001000U};
    CHECK(dispatcher.Dispatch(frame) == 0x50001000U);
    space.Write32(memory::GuestAddress{0x50000000}, 42);
    CHECK(space.Read32(memory::GuestAddress{0x50000000}) == 42);
}
