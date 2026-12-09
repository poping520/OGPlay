#include <doctest/doctest.h>

#include <array>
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
