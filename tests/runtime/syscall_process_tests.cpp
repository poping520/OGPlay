#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <fstream>
#include <algorithm>
#include <iterator>
#include "ogplay/cpu/interpreter.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "ogplay/runtime/syscall/syscall.h"

TEST_CASE("ARM PR_SET_VMA validates and publishes anonymous map names") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher =
        ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress mapping{0x10000U};
    memory.Map({mapping, memory.PageSize()},
               ogplay::memory::PageProtection::none);
    const ogplay::memory::GuestAddress name{0x20000U};
    memory.Map({name, memory.PageSize()},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    const std::string text = "thread signal stack";
    std::vector<std::byte> encoded;
    for (const auto character : text) {
        encoded.push_back(
            static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    encoded.push_back(std::byte{});
    memory.Write(name, encoded);
    std::vector<ogplay::runtime::GuestVmaAnnotation> annotations;
    ogplay::runtime::BindAndroidProcessSyscalls(
        dispatcher, memory,
        [&annotations](const ogplay::runtime::GuestVmaAnnotation& annotation) {
            annotations.push_back(annotation);
        });

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 172;
    frame.thread_id = 61;
    frame.arguments[0] = 0x53564d41U;
    frame.arguments[1] = 0;
    frame.arguments[2] = mapping.Value();
    frame.arguments[3] = 1024;
    frame.arguments[4] = name.Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    REQUIRE(annotations.size() == 1);
    CHECK((annotations[0].range ==
           ogplay::memory::GuestRange{mapping, 1024}));
    CHECK(annotations[0].name == text);

    frame.arguments[2] = 0x30000U;
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.arguments[2] = mapping.Value();
    frame.arguments[0] = 15;
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.thread_id = 0;
    CHECK(dispatcher.Dispatch(frame) == -3);
    CHECK_THROWS_AS(
        ogplay::runtime::BindAndroidProcessSyscalls(dispatcher, memory, {}),
        ogplay::runtime::SyscallError);
}

TEST_CASE("ARM ugetrlimit answers the simulated API 19 limits") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress output{0x20000U};
    memory.Map({output, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::runtime::BindAndroidProcessSyscalls(dispatcher, memory, [](const ogplay::runtime::GuestVmaAnnotation&) {});
    const auto read_limit = [&memory, output] {
        std::array<std::byte, 8> bytes{};
        memory.Read(output, bytes);
        std::array<std::uint32_t, 2> limit{};
        std::memcpy(limit.data(), bytes.data(), bytes.size());
        return limit;
    };

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 191;
    frame.thread_id = 1;
    frame.arguments[1] = output.Value();
    frame.arguments[0] = 7;  // RLIMIT_NOFILE
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(read_limit() == std::array<std::uint32_t, 2>{1024, 4096});
    frame.arguments[0] = 3;  // RLIMIT_STACK
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(read_limit() == std::array<std::uint32_t, 2>{8U << 20U, 0xffffffffU});

    frame.arguments[0] = 16;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[0] = 7;
    frame.arguments[1] = 0;
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.arguments[1] = 0x30000U;
    CHECK(dispatcher.Dispatch(frame) == -14);
    CHECK(ledger.Unimplemented().empty());
}

namespace {
struct ThreadSyscalls {
    ogplay::base::CapabilityLedger ledger;
    ogplay::runtime::A32SyscallDispatcher dispatcher{ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger)};
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::GuestThreadLifecycle threads;

    ThreadSyscalls() {
        memory.Map({ogplay::memory::GuestAddress{0x20000}, memory.PageSize()},
                   ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
        threads.SetInitialComm("com.example.long.application");
        threads.Register(1);
        threads.Register(2);
        ogplay::runtime::BindAndroidProcessSyscalls(dispatcher, memory, [](const auto&) {});
        ogplay::runtime::BindAndroidThreadLifecycleSyscalls(dispatcher, threads);
    }

    std::int32_t Call(std::uint32_t number, std::array<std::uint32_t, 7> args = {}, std::uint64_t tid = 1) {
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = number;
        frame.arguments = args;
        frame.thread_id = tid;
        return dispatcher.Dispatch(frame);
    }
};
}  // namespace

TEST_CASE("ARM scheduling validates policies permissions and live thread identity") {
    ThreadSyscalls f;
    using ogplay::memory::GuestAddress;
    f.memory.Write32(GuestAddress{0x20000}, 0);
    CHECK(f.Call(156, {0, 0, 0x20000}) == 0);
    CHECK(f.Call(154, {2, 0x20000}) == 0);
    CHECK(f.Call(155, {2, 0x20004}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20004}) == 0);
    f.memory.Write32(GuestAddress{0x20000}, 1);
    CHECK(f.Call(156, {0, 1, 0x20000}) == -1);
    CHECK(f.Call(156, {0, 0, 0x20000}) == -22);
    f.memory.Write32(GuestAddress{0x20000}, 100);
    CHECK(f.Call(156, {0, 1, 0x20000}) == -22);
    f.memory.Write32(GuestAddress{0x20000}, 0);
    CHECK(f.Call(156, {0, 4, 0x20000}) == -22);
    CHECK(f.Call(156, {0, 0xffffffffU, 0x20000}) == -22);
    CHECK(f.Call(156, {0xffffffffU, 0, 0x20000}) == -22);
    CHECK(f.Call(156, {0, 0, 0}) == -22);
    CHECK(f.Call(155, {0, 0x30000}) == -14);
    CHECK(f.Call(156, {0, 0, 0x30000}) == -14);
    CHECK(f.Call(157, {12345}) == -3);
    CHECK(f.Call(156, {0, 5, 0x20000}) == 0);
    CHECK(f.Call(156, {0, 3, 0x20000}) == 0);  // RLIMIT_NICE permits leaving IDLE.
    CHECK(f.Call(156, {0, 0x40000000, 0x20000}) == 0);
    CHECK(f.Call(157, {}) == 0x40000000);
    CHECK(f.Call(154, {0, 0x20000}) == 0);  // setparam preserves reset_on_fork.
    CHECK(f.Call(156, {0, 0, 0x20000}) == -1);
    CHECK(f.Call(157, {f.dispatcher.identity.process_id}) == 0x40000000);
    for (auto policy : {0U, 1U, 2U, 3U, 5U}) {
        CHECK(f.Call(159, {policy}) == (policy == 1 || policy == 2 ? 99 : 0));
        CHECK(f.Call(160, {policy}) == (policy == 1 || policy == 2 ? 1 : 0));
    }
    CHECK(f.Call(159, {0x40000000}) == -22);
    CHECK(f.Call(160, {4}) == -22);
    f.threads.RequestExit(2, 0);
    CHECK(f.Call(157, {2}) == -3);
}

TEST_CASE("ARM priorities share per-thread state and select process groups and users") {
    ThreadSyscalls f;
    CHECK(f.Call(96, {}) == 20);
    CHECK(f.Call(97, {0, 0, 0xffffffec}) == 0);
    CHECK(f.Call(96, {}) == 40);
    CHECK(f.Call(97, {0, 0, 100}) == 0);
    CHECK(f.Call(96, {}) == 1);
    CHECK(f.Call(97, {0, 0, 0xffffff9c}) == 0);
    CHECK(f.Call(96, {}) == 40);
    CHECK(f.Call(97, {1, 0, 7}) == 0);
    CHECK(f.Call(96, {0, 1}) == 13);
    CHECK(f.Call(96, {0, 2}) == 13);
    CHECK(f.Call(97, {2, f.dispatcher.identity.user_id, 4}) == 0);
    CHECK(f.Call(96, {1, f.dispatcher.identity.process_id}) == 16);
    CHECK(f.Call(96, {2, 0}) == 16);
    CHECK(f.Call(97, {0, 2, 0xfffffff6}) == 0);
    CHECK(f.Call(96, {2, 0}) == 30);  // largest raw kernel value in the set
    CHECK(f.Call(96, {3}) == -22);
    CHECK(f.Call(97, {0xffffffffU}) == -22);
    CHECK(f.Call(96, {0, 9999}) == -3);
    CHECK(f.Call(97, {1, 9999}) == -3);
    CHECK(f.Call(96, {2, 9999}) == -3);
}

TEST_CASE("ARM prctl stores thread names dumpability parent signals and accounts recognized gaps") {
    ThreadSyscalls f;
    using ogplay::memory::GuestAddress;
    CHECK(f.Call(172, {16, 0x20000}) == 0);
    std::array<std::byte, 16> bytes{};
    f.memory.Read(GuestAddress{0x20000}, bytes);
    CHECK(std::string(reinterpret_cast<const char*>(bytes.data())) == "ong.application");
    const std::string name = "0123456789abcdefXYZ";
    f.memory.Write(GuestAddress{0x20100}, std::as_bytes(std::span{name.data(), name.size()}));
    CHECK(f.Call(172, {15, 0x20100}) == 0);
    CHECK(f.Call(172, {16, 0x20000}) == 0);
    f.memory.Read(GuestAddress{0x20000}, bytes);
    CHECK(std::string(reinterpret_cast<const char*>(bytes.data())) == "0123456789abcde");
    CHECK(bytes[15] == std::byte{0});
    CHECK(f.Call(172, {15, 0x30000}) == -14);
    CHECK(f.Call(172, {16, 0x30000}) == -14);
    CHECK(f.Call(172, {3}) == 0);
    CHECK(f.Call(172, {4, 2}) == -22);
    CHECK(f.Call(172, {4, 1}) == 0);
    CHECK(f.Call(172, {3}, 2) == 1);
    CHECK(f.Call(172, {1, 64}) == 0);
    CHECK(f.Call(172, {2, 0x20000}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20000}) == 64);
    CHECK(f.Call(172, {1, 65}) == -22);
    CHECK(f.Call(172, {2, 0}) == -14);
    CHECK(f.Call(172, {13}) == 0);
    CHECK(f.Call(172, {14, 0}) == 0);
    CHECK(f.Call(172, {14, 1}) == -22);
    CHECK(f.Call(172, {5}) == -22);  // ARM macro is EINVAL
    CHECK(f.Call(172, {0xdeadbeef}) == -22);
    CHECK(f.Call(172, {7}) == -38);
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.prctl.7");
}

TEST_CASE("ARM clone state inherits comm nice and scheduling with reset-on-fork") {
    ThreadSyscalls f;
    using ogplay::memory::GuestAddress;
    f.threads.UpdateAttributes(1, [](auto& a) {
        a.nice = -10;
        a.policy = 3;
        a.parent_death_signal = 9;
    });
    f.threads.RegisterChild(1, 3, GuestAddress{0}, GuestAddress{0});
    const auto inherited = f.threads.State(3).attributes;
    CHECK(inherited.nice == -10);
    CHECK(inherited.policy == 3);
    CHECK(inherited.comm == f.threads.State(1).attributes.comm);
    CHECK(inherited.parent_death_signal == 0);
    f.threads.UpdateAttributes(1, [](auto& a) { a.reset_on_fork = true; });
    f.threads.RegisterChild(1, 4, GuestAddress{0}, GuestAddress{0});
    CHECK(f.threads.State(4).attributes.nice == 0);
    CHECK_FALSE(f.threads.State(4).attributes.reset_on_fork);
    // Internal seed exercises sched_fork's RT branch, unreachable through unprivileged setscheduler.
    f.threads.UpdateAttributes(1, [](auto& a) {
        a.policy = 1;
        a.rt_priority = 20;
    });
    f.threads.RegisterChild(1, 5, GuestAddress{0}, GuestAddress{0});
    CHECK(f.threads.State(5).attributes.policy == 0);
    CHECK(f.threads.State(5).attributes.rt_priority == 0);
    CHECK(f.threads.State(5).attributes.nice == 0);
    f.threads.RequestExit(3, 0);
    static_cast<void>(f.threads.CompleteExit(3));
    CHECK(f.threads.State(3).attributes.comm == std::array<char, 16>{});
}

TEST_CASE("ARM getres credentials store in order and preserve earlier writes on EFAULT") {
    ThreadSyscalls f;
    using ogplay::memory::GuestAddress;
    for (const auto number : {209U, 211U}) {
        const auto expected = number == 209 ? f.dispatcher.identity.user_id : f.dispatcher.identity.group_id;
        CHECK(f.Call(number, {0x20000, 0x20004, 0x20008}) == 0);
        for (const auto ptr : {0x20000U, 0x20004U, 0x20008U})
            CHECK(f.memory.Read32(GuestAddress{ptr}) == expected);
        f.memory.Write32(GuestAddress{0x20000}, 0);
        f.memory.Write32(GuestAddress{0x20008}, 42);
        CHECK(f.Call(number, {0x20000, 0x30000, 0x20008}) == -14);
        CHECK(f.memory.Read32(GuestAddress{0x20000}) == expected);
        CHECK(f.memory.Read32(GuestAddress{0x20008}) == 42);
        CHECK(f.Call(number, {0, 0x20004, 0x20008}) == -14);
        CHECK(f.Call(number, {0x20000, 0x20004, 0x30000}) == -14);
    }
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM affinity projects device CPUs validates masks and inherits through clone") {
    ThreadSyscalls f;
    using ogplay::memory::GuestAddress;
    CHECK(f.Call(242, {0, 4, 0x20000}) == -38);
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.sched_getaffinity.device_facts");
    for (const auto cores : {1U, 4U, 32U}) {
        *f.dispatcher.cpu_count_binding = cores;
        CHECK(f.Call(242, {0, 8, 0x20000}) == 4);
        CHECK(f.memory.Read32(GuestAddress{0x20000}) == (UINT32_MAX >> (32U - cores)));
    }
    *f.dispatcher.cpu_count_binding = 4;
    f.memory.Write32(GuestAddress{0x20004}, 0xdeadbeef);
    CHECK(f.Call(242, {0, 8, 0x20000}) == 4);
    CHECK(f.memory.Read32(GuestAddress{0x20004}) == 0xdeadbeef);  // Bionic clears this, not the kernel.
    CHECK(f.Call(242, {0, 0, 0x20000}) == -22);
    CHECK(f.Call(242, {0, 3, 0x20000}) == -22);
    CHECK(f.Call(242, {0, 4, 0x30000}) == -14);
    CHECK(f.Call(242, {9999, 4, 0x20000}) == -3);
    f.memory.Write32(GuestAddress{0x20000}, 0x82);
    CHECK(f.Call(241, {0, 1, 0x20000}) == 0);  // Short masks zero-extend, unavailable CPUs are removed.
    CHECK(f.Call(242, {0, 4, 0x20000}) == 4);
    CHECK(f.memory.Read32(GuestAddress{0x20000}) == 2);
    f.threads.RegisterChild(1, 3, GuestAddress{0}, GuestAddress{0});
    CHECK(f.Call(242, {3, 4, 0x20000}) == 4);
    CHECK(f.memory.Read32(GuestAddress{0x20000}) == 2);
    f.memory.Write32(GuestAddress{0x20ffc}, 5);
    CHECK(f.Call(241, {0, 4096, 0x20ffc}) == 0);  // Reads only cpumask_size().
    CHECK(f.Call(242, {0, 4, 0x20000}) == 4);
    CHECK(f.memory.Read32(GuestAddress{0x20000}) == 5);
    f.memory.Write32(GuestAddress{0x20000}, 0x80);
    CHECK(f.Call(241, {0, 4, 0x20000}) == -22);
    CHECK(f.Call(241, {0, 0, 0x30000}) == -22);
    CHECK(f.Call(241, {0, 4, 0x30000}) == -14);
    CHECK(f.Call(241, {9999, 4, 0x20000}) == -3);
    f.threads.RequestExit(3, 0);
    CHECK(f.Call(242, {3, 4, 0x20000}) == -3);
    CHECK(f.Call(241, {3, 4, 0x20000}) == -3);
}

TEST_CASE("ARM sysinfo encodes the 64 byte ARM ABI with injected memory and unified uptime") {
    ThreadSyscalls f;
    using ogplay::memory::GuestAddress;
    ogplay::hal::FixedStepClock clock{1, 1000};
    ogplay::runtime::BindAndroidTimeSyscalls(f.dispatcher, clock, f.memory);
    CHECK(f.Call(116, {0x20000}) == -38);
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.sysinfo.device_facts");
    ogplay::runtime::GuestProcFacts facts;
    facts.memory_buffers_kb = 4096;
    const auto snapshot = ogplay::runtime::MakeGuestMemorySnapshot(facts);
    *f.dispatcher.memory_facts_binding = snapshot;
    f.memory.Write32(GuestAddress{0x20040}, 0xdeadbeef);
    for (const auto ticks : {0U, 1U, 999U}) {
        clock.AdvanceFrames(ticks);
        CHECK(f.Call(116, {0x20000}) == 0);
        CHECK(f.memory.Read32(GuestAddress{0x20000}) == (clock.Ticks() / 1000 + (clock.Ticks() % 1000 != 0)));
    }
    CHECK(f.Call(263, {7, 0x20100}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20100}) == 1);
    CHECK(f.memory.Read32(GuestAddress{0x20104}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20010}) == snapshot.TotalBytes());
    CHECK(f.memory.Read32(GuestAddress{0x20014}) == snapshot.free_kb * 1024);
    CHECK(f.memory.Read32(GuestAddress{0x2001c}) == snapshot.buffers_kb * 1024);
    CHECK(f.memory.Read32(GuestAddress{0x20028}) == 2);  // u16 procs and zero u16 pad.
    CHECK(f.memory.Read32(GuestAddress{0x20034}) == 1);
    for (const auto offset : {4U, 8U, 12U, 24U, 32U, 36U, 44U, 48U, 56U, 60U})
        CHECK(f.memory.Read32(GuestAddress{0x20000 + offset}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20040}) == 0xdeadbeef);
    CHECK(f.Call(116, {0x30000}) == -14);
    CHECK(f.Call(116, {0}) == -14);
    auto large = snapshot;
    large.total_kb = 8U * 1024U * 1024U;
    *f.dispatcher.memory_facts_binding = large;
    CHECK(f.Call(116, {0x20000}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20034}) == 4096);
    CHECK(std::uint64_t{f.memory.Read32(GuestAddress{0x20010})} * 4096 == large.TotalBytes());
    f.threads.RequestExit(2, 0);
    CHECK(f.Call(116, {0x20000}) == 0);
    CHECK(f.memory.Read32(GuestAddress{0x20028}) == 1);
}

TEST_CASE("ARM times and getrusage report CPU ticks layouts children and memory high water") {
    using namespace ogplay;
    using namespace runtime;
    base::CapabilityLedger ledger;
    auto dispatcher = CreateAndroidArmSyscallDispatcher(ledger);
    memory::AddressSpace memory;
    const memory::GuestAddress output{0x10000};
    memory.Map({output, memory.PageSize()}, memory::PageProtection::read | memory::PageProtection::write);
    hal::FixedStepClock clock(1, 1);
    std::uint64_t now{};
    GuestThreadLifecycle threads;
    threads.Register(1);
    BindAndroidTimeSyscalls(dispatcher, clock, memory, {}, [&] { return now; });
    BindAndroidThreadLifecycleSyscalls(dispatcher, threads);
    BindAndroidProcessSyscalls(dispatcher, memory, [](const auto&) {});
    base::CpuTimeBinding running(threads.CpuTimeAccount(1));
    now += 12'000'000;
    {
        base::SystemCpuScope system;
        now += 8'000'000;
    }
    A32SyscallFrame frame;
    frame.thread_id = 1;
    frame.number = 77;
    for (const auto who : {0U, 1U, UINT32_MAX}) {
        frame.arguments = {who, output.Value()};
        memory.Write32(output.Add(72), 0xdeadbeef);
        CHECK(dispatcher.Dispatch(frame) == 0);
        CHECK(memory.Read32(output) == 0);
        CHECK(memory.Read32(output.Add(4)) == (who == UINT32_MAX ? 0 : 12000));
        CHECK(memory.Read32(output.Add(8)) == 0);
        CHECK(memory.Read32(output.Add(12)) == (who == UINT32_MAX ? 0 : 8000));
        CHECK(memory.Read32(output.Add(16)) == (who == UINT32_MAX ? 0 : 4));
        for (unsigned offset = 20; offset < 72; offset += 4)
            CHECK(memory.Read32(output.Add(offset)) == 0);
        CHECK(memory.Read32(output.Add(72)) == 0xdeadbeef);
    }
    frame.arguments = {2, 0};
    CHECK(dispatcher.Dispatch(frame) == -22);  // who is checked before the output.
    frame.arguments = {0, 0};
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.arguments[1] = 0x10fc0;  // 64 writable bytes: fails the full 72-byte precheck.
    CHECK(dispatcher.Dispatch(frame) == -14);
    memory.Map({memory::GuestAddress{0x20000}, memory.PageSize()}, memory::PageProtection::read);
    frame.arguments[1] = output.Value();
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(memory.Read32(output.Add(16)) == 8);
    memory.Unmap({memory::GuestAddress{0x20000}, memory.PageSize()});
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(memory.Read32(output.Add(16)) == 8);  // Monotonic observed mapped-memory peak.
    frame.number = 43;
    frame.arguments = {output.Value()};
    const auto expected = static_cast<std::uint32_t>((UINT64_C(4294967296) - 75000 + 5) * 4 / 10);
    CHECK(static_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == expected);
    CHECK(memory.Read32(output) == 1);  // USER_HZ=100, from scaled HZ=250 values.
    CHECK(memory.Read32(output.Add(4)) == 0);
    CHECK(memory.Read32(output.Add(8)) == 0);
    CHECK(memory.Read32(output.Add(12)) == 0);
    frame.arguments[0] = 0;
    CHECK(static_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == expected);
    frame.arguments[0] = 0x20000;
    CHECK(dispatcher.Dispatch(frame) == -14);
    threads.RegisterChild(1, 2, memory::GuestAddress{}, memory::GuestAddress{});
    {
        base::CpuTimeBinding child(threads.CpuTimeAccount(2));
        now += 8'000'000;
        threads.RequestExit(2, 0);
        static_cast<void>(threads.CompleteExit(2));
        static_cast<void>(threads.Reap(2));
    }
    frame.number = 77;
    frame.arguments = {0, output.Value()};
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(memory.Read32(output.Add(4)) == 20000);  // SELF includes the retired thread.
    frame.arguments[0] = 1;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(memory.Read32(output.Add(4)) == 12000);  // THREAD keeps only the caller.
    frame.arguments[0] = UINT32_MAX;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(memory.Read32(output.Add(4)) == 0);  // CHILDREN excludes guest threads.
    frame.number = 43;
    frame.arguments = {output.Value()};
    static_cast<void>(dispatcher.Dispatch(frame));
    CHECK(memory.Read32(output) == 2);
    CHECK(memory.Read32(output.Add(4)) == 0);
    // Choose uptime whose USER_HZ clock wraps into -ENOSYS. This remains a
    // successful times result and must not produce an unimplemented ledger hit.
    frame.arguments[0] = 0;
    now = (UINT64_C(4294967258) * 10 / 4 - (UINT64_C(4294967296) - 75000)) * 4'000'000;
    const auto wrapped = dispatcher.DispatchOutcome(frame);
    CHECK(wrapped.return_value == -38);
    CHECK(wrapped.force_success);
    CHECK(ledger.Unimplemented().empty());
}

namespace {
using namespace ogplay;

struct ItimerFixture final {
    base::CapabilityLedger ledger;
    memory::AddressSpace memory;
    memory::CheckedMemoryBus bus{memory};
    cpu::InterpreterCpu cpu{bus};
    runtime::GuestThreadLifecycle threads;
    hal::FixedStepClock clock{1, 1};
    std::atomic_uint64_t now{};
    runtime::A32SyscallDispatcher dispatcher{runtime::CreateAndroidArmSyscallDispatcher(ledger)};

    ItimerFixture() {
        memory.Map({memory::GuestAddress{0x10000}, 0x1000},
                   memory::PageProtection::read | memory::PageProtection::write | memory::PageProtection::execute);
        memory.Map({memory::GuestAddress{0x20000}, 0x4000},
                   memory::PageProtection::read | memory::PageProtection::write);
        threads.Register(1);
        threads.Register(2);
        runtime::BindAndroidTimeSyscalls(dispatcher, clock, memory, {}, [&] { return now.load(); });
        runtime::BindAndroidSignalSyscalls(dispatcher, memory, &threads);
        runtime::BindAndroidThreadLifecycleSyscalls(dispatcher, threads);
        memory.Write32(memory::GuestAddress{0x10100}, 0xe12fff1e);
    }

    auto& Signals() { return *dispatcher.signal_binding->runtime; }

    std::int32_t Call(std::uint32_t number, std::array<std::uint32_t, 7> args) {
        runtime::A32SyscallFrame frame;
        frame.number = number;
        frame.thread_id = 1;
        frame.arguments = args;
        frame.program_counter = 0x10020;
        frame.link_register = 0x10030;
        return dispatcher.Dispatch(frame);
    }

    void Value(std::int32_t seconds, std::int32_t micros, std::int32_t interval_sec = 0, std::int32_t interval_us = 0) {
        const std::array words{interval_sec, interval_us, seconds, micros};
        for (std::size_t i = 0; i < words.size(); ++i)
            memory.Write32(memory::GuestAddress{0x20100}.Add(i * 4), std::bit_cast<std::uint32_t>(words[i]));
    }

    std::uint64_t Remaining(bool interval = false) {
        REQUIRE(Call(105, {0, 0x20200}) == 0);
        const memory::GuestAddress output{interval ? 0x20200U : 0x20208U};
        return static_cast<std::uint64_t>(memory.Read32(output)) * 1'000'000 + memory.Read32(output.Add(4));
    }

    void Handler(std::uint32_t address = 0x10100) {
        memory.Write32(memory::GuestAddress{0x20300}, address);
        memory.Write32(memory::GuestAddress{0x20304}, 4);  // SA_SIGINFO
        REQUIRE(Call(174, {14, 0x20300, 0, 8}) == 0);
    }

    void DeliverAlarm() {
        cpu::A32State state;
        state.SetThreadId(1);
        state.SetRegister(cpu::CoreRegister::sp, 0x24000);
        state.SetRegister(cpu::CoreRegister::pc, 0x10000);
        cpu.SetState(state);
        Signals().Deliver(cpu);
    }

    void ReturnHandler() {
        runtime::A32SyscallFrame frame;
        frame.number = 173;
        frame.thread_id = 1;
        frame.cpu_state = cpu.GetState();
        auto result = dispatcher.DispatchOutcome(frame);
        REQUIRE(result.restored_state);
        cpu.SetState(*result.restored_state);
    }
};

template <typename Predicate>
bool AwaitItimer(Predicate predicate) {
    const auto limit = hal::Clock::SteadyTimestampNs() + 2'000'000'000;
    while (!predicate()) {
        if (hal::Clock::SteadyTimestampNs() >= limit) return false;
        std::this_thread::yield();
    }
    return true;
}
}  // namespace

TEST_CASE("ARM ITIMER_REAL returns old values counts down and accepts NULL disarm") {
    ItimerFixture f;
    CHECK(f.Remaining() == 0);
    CHECK_FALSE(f.Signals().TimerWorkerRunning());
    f.Value(3, 500000, 1, 250000);
    CHECK(f.Call(104, {0, 0x20100, 0x20200}) == 0);
    CHECK(f.memory.Read64(memory::GuestAddress{0x20200}) == 0);
    CHECK(f.memory.Read64(memory::GuestAddress{0x20208}) == 0);
    REQUIRE(AwaitItimer([&] { return f.Signals().TimerWorkerRunning(); }));
    f.now = 1'250'000'000;
    CHECK(f.Remaining() == 2'250'000);
    CHECK(f.Remaining(true) == 1'250'000);
    f.Value(2, 0);
    CHECK(f.Call(104, {0, 0x20100, 0x20200}) == 0);
    CHECK(f.memory.Read32(memory::GuestAddress{0x20200}) == 1);
    CHECK(f.memory.Read32(memory::GuestAddress{0x20204}) == 250000);
    CHECK(f.memory.Read32(memory::GuestAddress{0x20208}) == 2);
    CHECK(f.memory.Read32(memory::GuestAddress{0x2020c}) == 250000);
    f.Value(0, 0, 5, 0);
    CHECK(f.Call(104, {0, 0x20100}) == 0);
    CHECK(f.Remaining() == 0);
    CHECK(f.Remaining(true) == 0);  // value=0 also clears incr.
    f.Value(9, 0);
    CHECK(f.Call(104, {0, 0x20100}) == 0);
    CHECK(f.Call(104, {0, 0, 0x20200}) == 0);
    CHECK(f.memory.Read32(memory::GuestAddress{0x20208}) == 9);
    CHECK(f.Remaining() == 0);
    f.Signals().ShutdownTimers();
    CHECK_FALSE(f.Signals().TimerWorkerRunning());
}

TEST_CASE("ARM itimer validates timeval pointers which and unsupported CPU-timer subkeys") {
    ItimerFixture f;
    for (const auto values : {std::array{-1, 0, 0, 0}, std::array{0, -1, 0, 0}, std::array{0, 1000000, 0, 0},
                              std::array{1, 0, -1, 0}, std::array{1, 0, 0, -1}, std::array{1, 0, 0, 1000000}}) {
        f.Value(values[0], values[1], values[2], values[3]);
        CHECK(f.Call(104, {0, 0x20100}) == -22);
    }
    CHECK(f.Call(104, {0, 0xdeadbeef}) == -14);
    CHECK(f.Call(104, {3, 0xdeadbeef}) == -14);  // Copy input precedes which.
    f.Value(1, 0);
    CHECK(f.Call(104, {3, 0x20100}) == -22);
    CHECK(f.Call(105, {3, 0x20200}) == -22);
    CHECK(f.Call(105, {3, 0}) == -14);
    CHECK(f.Call(105, {0, 0}) == -14);
    CHECK(f.Call(105, {0, 0xdeadbeef}) == -14);
    CHECK(f.Call(104, {0, 0x20100, 0xdeadbeef}) == -14);
    CHECK(f.Remaining() == 1'000'000);  // Linux changes timer before copying ovalue.
    CHECK(f.Call(104, {0, 0}) == 0);
    for (const auto which : {1U, 2U}) {
        CHECK(f.Call(104, {which, 0x20100}) == -38);
        CHECK(f.Call(105, {which, 0x20200}) == -38);
    }
    const auto hits = f.ledger.Unimplemented();
    REQUIRE(hits.size() == 4);
    CHECK(hits[0].id == "syscall.getitimer.prof");
    CHECK(hits[1].id == "syscall.getitimer.virtual");
    CHECK(hits[2].id == "syscall.setitimer.prof");
    CHECK(hits[3].id == "syscall.setitimer.virtual");
}

TEST_CASE("ARM ITIMER_REAL expiry queues privileged SIGALRM and periodic dequeue forwards missed periods") {
    ItimerFixture f;
    f.Handler();
    f.Value(0, 10000, 0, 5000);
    REQUIRE(f.Call(104, {0, 0x20100}) == 0);
    f.now = 10'000'000;
    f.Signals().NotifyClockChanged();
    REQUIRE(AwaitItimer([&] { return f.Signals().Deliverable(1); }));
    CHECK(f.Remaining() == 0);  // hrtimer inactive until SIGALRM dequeue.
    CHECK(f.Remaining(true) == 5000);
    CHECK_FALSE(f.Signals().Deliverable(2));
    f.now = 100'000'000;  // Miss many intervals while this standard signal is pending.
    CHECK(f.Remaining() == 0);
    f.DeliverAlarm();
    CHECK(f.cpu.GetState().Register(cpu::CoreRegister::pc) == 0x10100);
    CHECK(f.cpu.GetState().Register(cpu::CoreRegister::r0) == 14);
    const memory::GuestAddress info{f.cpu.GetState().Register(cpu::CoreRegister::r1)};
    CHECK(f.memory.Read32(info) == 14);
    CHECK(f.memory.Read32(info.Add(4)) == 0);
    CHECK(f.memory.Read32(info.Add(8)) == 128);  // SEND_SIG_PRIV => SI_KERNEL
    CHECK(f.memory.Read32(info.Add(12)) == 0);
    CHECK(f.memory.Read32(info.Add(16)) == 0);
    f.ReturnHandler();
    CHECK_FALSE(f.Signals().AnyPending());
    CHECK(f.Remaining() == 5000);  // Next expiry=105ms, not 15ms or now+initial value.
    f.now = 105'000'000;
    f.Signals().NotifyClockChanged();
    REQUIRE(AwaitItimer([&] { return f.Signals().Deliverable(1); }));
    f.DeliverAlarm();
    f.ReturnHandler();
    CHECK(f.Remaining() == 5000);
    CHECK(f.Call(104, {0, 0}) == 0);
    CHECK(f.Remaining() == 0);
    CHECK_FALSE(f.Signals().AnyPending());
}

TEST_CASE("ARM ITIMER_REAL one shot returns zero after dequeue and disarm preserves pending signals") {
    ItimerFixture f;
    f.Handler();
    f.Value(0, 1);
    CHECK(f.Call(104, {0, 0x20100}) == 0);
    f.now = 1000;
    f.Signals().NotifyClockChanged();
    REQUIRE(AwaitItimer([&] { return f.Signals().Deliverable(1); }));
    CHECK(f.Remaining() == 0);  // hrtimer inactive until SIGALRM dequeue.
    CHECK(f.Call(104, {0, 0}) == 0);
    CHECK(f.Remaining() == 0);
    CHECK(f.Signals().Deliverable(1));
    f.DeliverAlarm();
    f.ReturnHandler();
    CHECK(f.Remaining() == 0);
    f.Value(0, 1);
    CHECK(f.Call(104, {0, 0x20100}) == 0);
    f.now += 1000;
    f.Signals().NotifyClockChanged();
    REQUIRE(AwaitItimer([&] { return f.Signals().Deliverable(1); }));
    f.DeliverAlarm();
    f.ReturnHandler();
    CHECK(f.Remaining() == 0);
}

TEST_CASE("ARM ITIMER_REAL default SIGALRM terminates the group with timer provenance") {
    ItimerFixture f;
    f.Value(0, 1);
    REQUIRE(f.Call(104, {0, 0x20100}) == 0);
    f.now = 1000;
    f.Signals().NotifyClockChanged();
    REQUIRE(AwaitItimer([&] { return f.threads.State(1).status == runtime::GuestThreadStatus::exit_requested; }));
    for (const auto id : {1U, 2U}) {
        const auto state = f.threads.State(id);
        CHECK(state.status == runtime::GuestThreadStatus::exit_requested);
        CHECK(state.exit_code == 142);
        CHECK(state.exit_request.origin == runtime::GuestThreadExitOrigin::signal_termination);
        CHECK(state.exit_request.signal_source == runtime::GuestSignalSource::itimer);
        CHECK(state.exit_request.signal_number == 14);
        CHECK(state.exit_request.syscall_number == 104);
        CHECK(state.exit_request.program_counter == 0x10020);
        CHECK(state.exit_request.link_register == 0x10030);
    }
    f.Signals().ShutdownTimers();
    CHECK_FALSE(f.Signals().TimerWorkerRunning());
}

TEST_CASE("ARM ITIMER_REAL worker shutdown is joined and ignored SIGALRM is discarded") {
    ItimerFixture f;
    f.Handler(1);  // SIG_IGN
    f.Value(0, 1);
    CHECK(f.Call(104, {0, 0x20100}) == 0);
    REQUIRE(AwaitItimer([&] { return f.Signals().TimerWorkerRunning(); }));
    f.now = 1000;
    f.Signals().NotifyClockChanged();
    REQUIRE(AwaitItimer([&] { return f.Signals().GetRealTimer().value_ns == 0; }));
    CHECK_FALSE(f.Signals().AnyPending());
    f.Value(100, 0);
    CHECK(f.Call(104, {0, 0x20100}) == 0);
    {
        runtime::GuestSignalTimerScope retire(f.dispatcher.signal_binding->runtime);
    }
    CHECK_FALSE(f.Signals().TimerWorkerRunning());
    f.Signals().ShutdownTimers();  // Idempotent, including destructor retirement.
    CHECK_FALSE(f.Signals().TimerWorkerRunning());
}

TEST_CASE("API19 Bionic alarm rounds remaining fractional seconds upward through setitimer") {
    std::vector<std::vector<std::byte>> images;
    std::vector<loader::Elf32ModuleInput> modules;
    for (const auto* name : {"libc.so", "libdl.so"}) {
        std::ifstream input(std::string(OGPLAY_SOURCE_DIR) + "/data/android/19/lib/" + name, std::ios::binary);
        REQUIRE(input.good());
        const std::vector<char> bytes{std::istreambuf_iterator<char>(input), {}};
        auto& image = images.emplace_back(bytes.size());
        std::ranges::transform(bytes, image.begin(), [](char value) { return static_cast<std::byte>(value); });
    }
    for (std::size_t i = 0; i < images.size(); ++i)
        modules.push_back({i == 0 ? "libc.so" : "libdl.so", images[i],
                           memory::GuestAddress{0x10000000U + static_cast<std::uint32_t>(i) * 0x10000000U}});
    runtime::VirtualFileSystem fs;
    fs.PutFile("/data/local/tmp/.keep", {}, true);
    std::atomic_uint64_t now{};
    runtime::AndroidGuestProcessRequest request{19, modules, {}, 64, 36, 1000000, 1, &fs, {}};
    request.monotonic_nanos = [&] { return now.load(); };
    auto process = runtime::AndroidGuestProcess::Start(request);
    const auto alarm = process->FindModuleExport(0, "alarm");
    const auto call = [&](std::uint32_t seconds) { return process->Invoke({alarm, {seconds}}).return_value; };
    CHECK(call(3) == 0);
    now = 200'000'000;
    CHECK(call(5) == 3);  // 2.8 seconds round upward.
    now = 4'400'000'000;
    CHECK(call(0) == 1);  // 0.8 seconds round upward, and disarm.
    CHECK(call(0) == 0);
    CHECK(call(100) == 0);
    process->Stop();  // Retire with an armed timer; helper must join before Clock/lifecycle destruction.
}
