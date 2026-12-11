#include <doctest/doctest.h>

#include <chrono>
#include <future>
#include <limits>
#include <string>

#include "syscall_file_fixture.h"

namespace {
using namespace std::chrono_literals;
using ogplay::memory::GuestAddress;
using ogplay::test::MetadataSyscallFixture;
namespace runtime = ogplay::runtime;

constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint32_t kInput = 0x20100, kOutput = 0x20200;

std::uint32_t Create(MetadataSyscallFixture& f, std::uint32_t initial = 0, std::uint32_t flags = 04000) {
    const auto fd = f.Call(356, {initial, flags});
    REQUIRE(fd >= 0);
    return static_cast<std::uint32_t>(fd);
}

std::int32_t CallAs(MetadataSyscallFixture& f, std::uint32_t number, std::array<std::uint32_t, 7> args,
                    std::uint64_t tid = 2) {
    runtime::A32SyscallFrame frame;
    frame.number = number;
    frame.arguments = args;
    frame.thread_id = tid;
    return f.dispatcher.Dispatch(frame);
}

void Put(MetadataSyscallFixture& f, std::uint64_t value) {
    f.memory.Write32(GuestAddress{kInput}, static_cast<std::uint32_t>(value));
    f.memory.Write32(GuestAddress{kInput + 4}, static_cast<std::uint32_t>(value >> 32));
}

std::int32_t Write(MetadataSyscallFixture& f, std::uint32_t fd, std::uint64_t value, std::uint32_t size = 8) {
    Put(f, value);
    return f.Call(4, {fd, kInput, size});
}

std::uint64_t Read(MetadataSyscallFixture& f, std::uint32_t fd, std::uint32_t size = 8) {
    REQUIRE(f.Call(3, {fd, kOutput, size}) == 8);
    return f.ReadField(kOutput, 0, 8);
}
}  // namespace

TEST_CASE("eventfd ARM creation flags and unsigned initial value") {
    MetadataSyscallFixture f;
    const auto old = f.Call(351, {0xffffffffU, 0xffffffffU});  // Legacy eventfd ignores r1.
    REQUIRE(old >= 0);
    CHECK(Read(f, static_cast<std::uint32_t>(old)) == 0xffffffffULL);
    for (std::uint32_t bits = 0; bits < 8; ++bits) {
        const auto flags = (bits & 1U) | ((bits & 2U) ? 04000U : 0U) | ((bits & 4U) ? 02000000U : 0U);
        const auto fd = Create(f, 0, flags);
        CHECK(f.Call(55, {fd, 1}) == ((bits & 4U) ? 1 : 0));
        CHECK(f.Call(55, {fd, 3}) == (2 | ((bits & 2U) ? 04000 : 0)));
    }
    CHECK(f.Call(356, {0, 2}) == -22);
    CHECK(f.Call(356, {0, 0xffffffffU}) == -22);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("eventfd ARM counter accumulation semaphore and mutable nonblocking") {
    MetadataSyscallFixture f;
    const auto fd = Create(f);
    CHECK(Write(f, fd, 0x123456789abcdefULL) == 8);
    CHECK(Write(f, fd, 7) == 8);
    CHECK(Read(f, fd) == 0x123456789abcdf6ULL);
    CHECK(f.Call(3, {fd, kOutput, 8}) == -11);
    const auto semaphore = Create(f, 3, 1 | 04000);
    for (unsigned i = 0; i < 3; ++i)
        CHECK(Read(f, semaphore) == 1);
    CHECK(f.Call(3, {semaphore, kOutput, 8}) == -11);
    const auto blocking = Create(f, 0, 0);
    CHECK(f.Call(55, {blocking, 4, 04000}) == 0);
    CHECK(f.Call(3, {blocking, kOutput, 8}) == -11);
    CHECK(f.Call(55, {blocking, 4, 0}) == 0);
    CHECK(f.Call(55, {blocking, 3}) == 2);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("eventfd ARM record sizes overflow and zero writes") {
    MetadataSyscallFixture f;
    const auto fd = Create(f);
    for (std::uint32_t size = 0; size < 8; ++size) {
        CHECK(f.Call(3, {fd, kOutput, size}) == -22);
        CHECK(Write(f, fd, 1, size) == -22);
    }
    CHECK(Write(f, fd, kMax) == -22);
    CHECK(Write(f, fd, 0) == 8);
    CHECK(f.Call(3, {fd, kOutput, 8}) == -11);
    CHECK(Write(f, fd, kMax - 1, 16) == 8);
    CHECK(Write(f, fd, 1) == -11);
    CHECK(Write(f, fd, 0) == 8);
    f.memory.Write32(GuestAddress{kOutput + 8}, 0xdeadbeef);
    CHECK(Read(f, fd, 16) == kMax - 1);
    CHECK(f.ReadField(kOutput + 8, 0, 4) == 0xdeadbeef);
    CHECK(Write(f, fd, 1) == 8);
    CHECK(Read(f, fd) == 1);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("eventfd ARM blocking reads and writes wake on shared readiness") {
    MetadataSyscallFixture f;
    runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(1);
    lifecycle.Register(2);
    runtime::BindAndroidSignalSyscalls(f.dispatcher, f.memory, &lifecycle);
    const auto fd = Create(f, 0, 0);
    auto reader = std::async(std::launch::async, [&] { return CallAs(f, 3, {fd, kOutput, 8}); });
    CHECK(reader.wait_for(30ms) == std::future_status::timeout);
    CHECK(Write(f, fd, 123456789) == 8);
    const auto ready = reader.wait_for(2s);
    if (ready != std::future_status::ready) lifecycle.RequestExit(2, 0);
    REQUIRE(ready == std::future_status::ready);
    CHECK(reader.get() == 8);
    CHECK(f.ReadField(kOutput, 0, 8) == 123456789);

    CHECK(Write(f, fd, kMax - 1) == 8);
    Put(f, 7);
    auto writer = std::async(std::launch::async, [&] { return CallAs(f, 4, {fd, kInput, 8}); });
    CHECK(writer.wait_for(30ms) == std::future_status::timeout);
    CHECK(Read(f, fd) == kMax - 1);
    const auto writable = writer.wait_for(2s);
    if (writable != std::future_status::ready) lifecycle.RequestExit(2, 0);
    REQUIRE(writable == std::future_status::ready);
    CHECK(writer.get() == 8);
    CHECK(Read(f, fd) == 7);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("eventfd ARM blocked IO returns EINTR for an unmasked pending signal") {
    MetadataSyscallFixture f;
    runtime::GuestThreadLifecycle lifecycle;
    lifecycle.Register(1);
    lifecycle.Register(2);
    runtime::BindAndroidSignalSyscalls(f.dispatcher, f.memory, &lifecycle);
    const auto fd = Create(f, 0, 0);
    SUBCASE("empty reader") {}
    SUBCASE("full writer") {
        CHECK(Write(f, fd, kMax - 1) == 8);
    }
    const auto full = f.vfs.PipePollEvents(static_cast<std::int32_t>(fd)).value() == 1;
    Put(f, 1);
    auto blocked = std::async(std::launch::async,
                              [&] { return full ? CallAs(f, 4, {fd, kInput, 8}) : CallAs(f, 3, {fd, kOutput, 8}); });
    CHECK(blocked.wait_for(30ms) == std::future_status::timeout);
    CHECK(CallAs(f, 238, {2, 30}, 1) == 0);  // tkill: pending, unmasked SIGPWR, no CPU delivery.
    const auto ready = blocked.wait_for(2s);
    if (ready != std::future_status::ready) lifecycle.RequestExit(2, 0);
    REQUIRE(ready == std::future_status::ready);
    CHECK(blocked.get() == -4);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("eventfd ARM poll select and blocked epoll receive counter readiness") {
    MetadataSyscallFixture f;
    const auto fd = Create(f);
    constexpr std::uint32_t table = 0x20300, event = 0x20400, output = 0x20500;
    f.memory.Write32(GuestAddress{table}, fd);
    f.memory.Write32(GuestAddress{table + 4}, 5);
    CHECK(f.Call(168, {table, 1, 0}) == 1);
    CHECK(f.ReadField(table, 6, 2) == 4);
    const auto epoll = static_cast<std::uint32_t>(f.Call(357, {0}));
    f.memory.Write32(GuestAddress{event}, 1);
    f.memory.Write32(GuestAddress{event + 8}, fd);
    f.memory.Write32(GuestAddress{event + 12}, 0xabcdef01);
    REQUIRE(f.Call(251, {epoll, 1, fd, event}) == 0);
    auto waiter = std::async(std::launch::async, [&] { return CallAs(f, 252, {epoll, output, 1, 5000}); });
    CHECK(waiter.wait_for(30ms) == std::future_status::timeout);
    const auto written = std::chrono::steady_clock::now();
    CHECK(Write(f, fd, 9) == 8);
    REQUIRE(waiter.wait_for(2s) == std::future_status::ready);
    CHECK(std::chrono::steady_clock::now() - written < 500ms);
    CHECK(waiter.get() == 1);
    CHECK(f.ReadField(output, 0, 4) == 1);
    CHECK(f.ReadField(output, 8, 8) == (0xabcdef0100000000ULL | fd));
    CHECK(f.Call(168, {table, 1, 0}) == 1);
    CHECK(f.ReadField(table, 6, 2) == 5);
    f.memory.Write32(GuestAddress{event}, 1U << fd);
    f.memory.Write32(GuestAddress{event + 16}, 0);
    f.memory.Write32(GuestAddress{event + 20}, 0);
    CHECK(f.Call(142, {fd + 1, event, 0, 0, event + 16}) == 1);
    CHECK(f.ReadField(event, 0, 4) == (1U << fd));
    CHECK(Read(f, fd) == 9);
    CHECK(f.Call(252, {epoll, output, 1, 0}) == 0);
    CHECK(Write(f, fd, kMax - 1) == 8);
    CHECK(f.Call(168, {table, 1, 0}) == 1);
    CHECK(f.ReadField(table, 6, 2) == 1);  // Full counter has no POLLOUT.
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("eventfd ARM dup fork close metadata proc link and FIONREAD") {
    MetadataSyscallFixture f;
    const auto fd = Create(f, 2, 04000 | 02000000);
    CHECK(f.Call(197, {fd, kOutput}) == 0);
    CHECK(f.ReadField(kOutput, 16, 4) == 0600);
    f.WriteString(0x20000, "/proc/self/fd/" + std::to_string(fd));
    constexpr std::string_view link = "anon_inode:[eventfd]";
    REQUIRE(f.Call(85, {0x20000, kOutput, 128}) == static_cast<std::int32_t>(link.size()));
    for (std::size_t i = 0; i < link.size(); ++i)
        CHECK(f.ReadField(kOutput, i, 1) == static_cast<unsigned char>(link[i]));
    CHECK(f.Call(54, {fd, 0x541b, kOutput}) == -25);
    const auto duplicate = static_cast<std::uint32_t>(f.Call(41, {fd}));
    REQUIRE(duplicate != 0xffffffffU);
    CHECK(f.Call(55, {duplicate, 1}) == 0);
    CHECK(Write(f, duplicate, 5) == 8);
    CHECK(Read(f, fd) == 7);
    const auto child = f.vfs.ForkDescriptorTable(runtime::kVfsApplicationDescriptorTable);
    f.vfs.CloseOnExecDescriptors();
    CHECK(f.Call(55, {fd, 1}) == -9);
    *f.dispatcher.descriptor_table_binding = [child](std::uint64_t tid) {
        return tid == 2 ? child : runtime::kVfsApplicationDescriptorTable;
    };
    CHECK(CallAs(f, 55, {fd, 1}) == 1);
    Put(f, 11);
    CHECK(CallAs(f, 4, {fd, kInput, 8}) == 8);
    CHECK(CallAs(f, 6, {fd}) == 0);
    CHECK(Read(f, duplicate) == 11);
    CHECK(Write(f, duplicate, 13) == 8);
    CHECK(Read(f, duplicate) == 13);
    *f.dispatcher.descriptor_table_binding = {};
    f.vfs.ReleaseDescriptorTable(child);
    CHECK(f.ledger.Unimplemented().empty());
}
