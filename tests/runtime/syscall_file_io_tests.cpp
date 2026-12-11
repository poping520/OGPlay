#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>

#include <algorithm>
#include <bit>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ogplay/runtime/syscall/syscall.h"
#include "syscall_file_fixture.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/net/guest_network.h"

using ogplay::memory::GuestAddress;
using ogplay::test::MetadataSyscallFixture;

TEST_CASE("Android file syscalls transfer checked guest bytes through VFS") {
    ogplay::base::CapabilityLedger ledger;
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

    // ARM _llseek (bionic lseek64): 64-bit offset in high/low words, loff_t
    // result written back; Linux moves the position before copying it out.
    const auto llseek = [&dispatcher, descriptor](const std::int64_t offset, const std::uint32_t whence,
                                                  const std::uint32_t result_address = 0x10200,
                                                  const std::int32_t fd = -1) {
        ogplay::runtime::A32SyscallFrame seek;
        seek.number = 140;
        seek.arguments[0] = static_cast<std::uint32_t>(fd < 0 ? descriptor : fd);
        seek.arguments[1] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(offset) >> 32U);
        seek.arguments[2] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(offset));
        seek.arguments[3] = result_address;
        seek.arguments[4] = whence;
        return dispatcher.Dispatch(seek);
    };
    const auto seek_result = [&memory] {
        std::array<std::byte, 8> bytes{};
        memory.Read(ogplay::memory::GuestAddress{0x10200}, bytes);
        std::uint64_t value{};
        for (std::size_t index = 0; index < bytes.size(); ++index)
            value |= std::uint64_t{std::to_integer<std::uint8_t>(bytes[index])} << (index * 8U);
        return value;
    };
    CHECK(llseek(-1, 2) == 0);
    CHECK(seek_result() == 2);
    CHECK(llseek(-1, 1) == 0);
    CHECK(seek_result() == 1);
    CHECK(llseek(INT64_C(0x100000005), 0) == 0);
    CHECK(seek_result() == UINT64_C(0x100000005));
    CHECK(llseek(-1, 0) == -22);
    CHECK(llseek(0, 3) == -22);
    CHECK(llseek(0, 0, 0x10200, 99) == -9);
    CHECK(llseek(2, 0, 0x900000) == -14);
    CHECK(llseek(0, 1) == 0);
    CHECK(seek_result() == 2);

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

TEST_CASE("ARM nonblocking open and openat retain F_GETFL and write regular files") {
    MetadataSyscallFixture f;
    f.vfs.CreateDirectory("/data");
    f.vfs.CreateDirectory("/data/nonblock");
    f.WriteString(0x20100, "payload");
    const std::array payload{std::byte{'p'}, std::byte{'a'}, std::byte{'y'}, std::byte{'l'},
                             std::byte{'o'}, std::byte{'a'}, std::byte{'d'}};
    for (const std::uint32_t syscall : {5U, 322U}) {
        const auto path = "/data/nonblock/file-" + std::to_string(syscall);
        f.WriteString(0x20000, path);
        const auto open = [&](const std::uint32_t flags) {
            return syscall == 5 ? f.Call(5, {0x20000, flags, 0666}) : f.Call(322, {0xffffff9c, 0x20000, flags, 0666});
        };
        const auto opened = open(0x1 | 0x40 | 0x800 | 0x200);
        REQUIRE(opened >= 3);
        const auto fd = static_cast<std::uint32_t>(opened);
        CHECK(f.Call(4, {fd, 0x20100, static_cast<std::uint32_t>(payload.size())}) ==
              static_cast<std::int32_t>(payload.size()));
        for (const std::uint32_t fcntl : {55U, 221U})
            CHECK(f.Call(fcntl, {fd, 3}) == (0x1 | 0x800));
        CHECK(f.Call(6, {fd}) == 0);
        const auto reader = open(0x800);
        REQUIRE(reader >= 3);
        const auto read_fd = static_cast<std::uint32_t>(reader);
        CHECK(f.Call(3, {read_fd, 0x20200, 64}) == static_cast<std::int32_t>(payload.size()));
        std::array<std::byte, payload.size()> actual{};
        f.memory.Read(GuestAddress{0x20200}, actual);
        CHECK(actual == payload);
        CHECK(f.Call(55, {read_fd, 3}) == 0x800);
        CHECK(f.Call(6, {read_fd}) == 0);

        f.WriteString(0x20000, "/data/nonblock");
        for (const std::uint32_t flags : {0x800U, 0x4800U}) {
            const auto directory = open(flags);
            REQUIRE(directory >= 3);
            const auto dir_fd = static_cast<std::uint32_t>(directory);
            CHECK((f.Call(55, {dir_fd, 3}) & 0x800) != 0);
            CHECK(f.Call(217, {dir_fd, 0x20200, 512}) > 0);
            CHECK(f.Call(6, {dir_fd}) == 0);
        }
    }
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("guest stderr and dev log writev are captured with endpoint facts") {
    ogplay::base::CapabilityLedger ledger;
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
    ogplay::base::CapabilityLedger ledger;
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
    const auto ignored = fixture.Call(5, {0x20000, 0x1000000U | 0x401U, 0, 0, 0, 0});
    REQUIRE(ignored >= 3);  // Linux strips FMODE_NONOTIFY from userspace flags.
    CHECK(fixture.Call(55, {static_cast<std::uint32_t>(ignored), 3}) == 0x401);
    CHECK(fixture.Call(6, {static_cast<std::uint32_t>(ignored)}) == 0);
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

TEST_CASE("ARM sendfile and sendfile64 preserve positional ABI and input file position") {
    MetadataSyscallFixture f;
    const std::array data{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}, std::byte{'d'}};
    f.vfs.PutFile("/data/input", data, true);
    f.vfs.PutFile("/data/output", {}, true);
    const auto in = static_cast<std::uint32_t>(f.vfs.Open("/data/input", {.read = true}));
    const auto out = static_cast<std::uint32_t>(f.vfs.Open("/data/output", {.read = true, .write = true}));
    CHECK(f.Call(187, {out, in, 0, 2}) == 2);
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) == 2);
    CHECK(f.Call(239, {out, in, 0, 100}) == 2);
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) == 4);
    std::array<std::byte, 4> received{};
    CHECK(f.vfs.ReadAt(static_cast<int>(out), 0, received) == 4);
    CHECK(received == data);
    f.memory.Write64(GuestAddress{0x20000}, UINT64_C(0xdeadbeef00000001));
    CHECK(f.Call(187, {out, in, 0x20000, 2}) == 2);
    CHECK(f.memory.Read64(GuestAddress{0x20000}) == UINT64_C(0xdeadbeef00000003));
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) == 4);
    f.memory.Write64(GuestAddress{0x20000}, 0);
    CHECK(f.Call(239, {out, in, 0x20000, 2}) == 2);
    CHECK(f.memory.Read64(GuestAddress{0x20000}) == 2);
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) == 4);
    CHECK(f.Call(187, {out, in, 0x30000, 1}) == -14);
    f.memory.Write32(GuestAddress{0x20000}, UINT32_MAX);
    CHECK(f.Call(187, {out, in, 0x20000, 1}) == -22);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM sendfile validates access append nonseekable inputs and offset ceilings") {
    MetadataSyscallFixture f;
    const std::array initial{std::byte{0x31}};
    f.vfs.PutFile("/data/file", initial, true);
    const auto read = static_cast<std::uint32_t>(f.vfs.Open("/data/file", {.read = true}));
    const auto write = static_cast<std::uint32_t>(f.vfs.Open("/data/file", {.read = false, .write = true}));
    const auto append =
        static_cast<std::uint32_t>(f.vfs.Open("/data/file", {.read = false, .write = true, .append = true}));
    CHECK(f.Call(187, {write, write, 0, 1}) == -9);
    CHECK(f.Call(187, {read, read, 0, 1}) == -9);
    CHECK(f.Call(187, {write, 9999, 0, 1}) == -9);
    CHECK(f.Call(187, {9999, read, 0, 1}) == -9);
    CHECK(f.Call(187, {append, read, 0, 1}) == -22);
    CHECK(f.Call(187, {append, read, 0, 0}) == 0);
    const auto pipe = f.vfs.CreatePipe(true);
    CHECK(f.Call(187, {write, static_cast<std::uint32_t>(pipe.read_descriptor), 0, 1}) == -22);
    f.memory.Write32(GuestAddress{0x20000}, 0);
    CHECK(f.Call(187, {write, static_cast<std::uint32_t>(pipe.read_descriptor), 0x20000, 1}) == -29);
    const std::uint64_t size = UINT64_C(0x100000010);
    f.vfs.PutReadOnlyFile("/data/large", size, [size](std::uint64_t offset, std::span<std::byte> bytes) {
        const auto count =
            static_cast<std::size_t>(std::min<std::uint64_t>(size - std::min(size, offset), bytes.size()));
        std::fill_n(bytes.begin(), count, std::byte{0x5a});
        return count;
    });
    const auto large =
        static_cast<std::uint32_t>(f.vfs.Open("/data/large", {.read = true, .require_positioned_read = true}));
    f.memory.Write32(GuestAddress{0x20000}, INT32_MAX);
    CHECK(f.Call(187, {write, large, 0x20000, 1}) == -75);
    f.memory.Write32(GuestAddress{0x20000}, INT32_MAX - 1);
    CHECK(f.Call(187, {write, large, 0x20000, 4}) == 1);
    CHECK(f.memory.Read32(GuestAddress{0x20000}) == INT32_MAX);
    f.memory.Write64(GuestAddress{0x20000}, UINT64_C(0x100000002));
    CHECK(f.Call(239, {write, large, 0x20000, 4}) == 4);
    CHECK(f.memory.Read64(GuestAddress{0x20000}) == UINT64_C(0x100000006));
    f.memory.Write64(GuestAddress{0x20000}, INT64_MAX);
    CHECK(f.Call(239, {write, large, 0x20000, 1}) == -22);  // rw_verify_area signed overflow.
    // offset writeback faults after transferring, just like the Linux wrappers.
    f.memory.Write64(GuestAddress{0x20000}, 0);
    f.memory.Protect({GuestAddress{0x20000}, 4096}, ogplay::memory::PageProtection::read);
    CHECK(f.Call(239, {write, large, 0x20000, 1}) == -14);
    CHECK(f.vfs.DescriptorInfo(static_cast<int>(write)).size == 6);
}

TEST_CASE("ARM sendfile uses bounded pipe transfers and keeps only accepted bytes consumed") {
    MetadataSyscallFixture f;
    const std::vector<std::byte> data(128U * 1024U, std::byte{0x5a});
    f.vfs.PutFile("/data/input", data, true);
    const auto in = static_cast<std::uint32_t>(f.vfs.Open("/data/input", {.read = true}));
    const auto pipe = f.vfs.CreatePipe(true);
    const auto out = static_cast<std::uint32_t>(pipe.write_descriptor);
    CHECK(f.Call(187, {out, in, 0, static_cast<std::uint32_t>(data.size())}) == 65536);
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) == 65536);
    CHECK(f.Call(187, {out, in, 0, 1}) == -11);
    std::vector<std::byte> received(65536);
    REQUIRE(f.vfs.Read(pipe.read_descriptor, received) == received.size());
    CHECK(received == std::vector<std::byte>(65536, std::byte{0x5a}));
    CHECK(f.Call(187, {out, in, 0, UINT32_MAX}) == 65536);  // count capped, then short read at EOF.
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) == data.size());
}

TEST_CASE("ARM sendfile writes through runtime net and handles nonblocking socket backpressure") {
    MetadataSyscallFixture f;
    namespace net = ogplay::runtime::net;
    net::GuestNetworkStack network{f.vfs, {}};
    std::array<int, 2> pair{};
    REQUIRE(network.SocketPair(net::kAfUnix, net::kSockStream, 0, pair) == 0);
    f.vfs.SetNonBlocking(pair[0], true);
    const std::vector<std::byte> data(1024U * 1024U, std::byte{0x69});
    f.vfs.PutFile("/data/input", data, true);
    const auto in = static_cast<std::uint32_t>(f.vfs.Open("/data/input", {.read = true}));
    const auto out = static_cast<std::uint32_t>(pair[0]);
    const auto sent = f.Call(239, {out, in, 0, static_cast<std::uint32_t>(data.size())});
    REQUIRE(sent > 0);
    CHECK(static_cast<std::size_t>(sent) < data.size());
    CHECK(f.vfs.Seek(static_cast<int>(in), 0, ogplay::runtime::VfsSeekWhence::current) ==
          static_cast<std::uint64_t>(sent));
    CHECK(f.Call(239, {out, in, 0, 1}) == -11);
    std::vector<std::byte> received(static_cast<std::size_t>(sent));
    REQUIRE(f.vfs.Read(pair[1], received) == received.size());
    CHECK(received == std::vector<std::byte>(received.size(), std::byte{0x69}));
    CHECK(f.Call(239, {out, in, 0, 1}) == 1);
    f.memory.Write64(GuestAddress{0x20000}, 0);
    CHECK(f.Call(239, {out, static_cast<std::uint32_t>(pair[1]), 0x20000, 1}) == -29);
    CHECK(f.Call(239, {out, static_cast<std::uint32_t>(pair[1]), 0, 1}) == -22);
}

TEST_CASE("ARM Linux open flags normalize sync ignore unknown bits and account unsupported modes") {
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/flags", {}, true);
    f.WriteString(0x20000, "/data/flags");
    for (const auto syscall : {5U, 322U}) {
        const auto open = [&](std::uint32_t flags) {
            return syscall == 5 ? f.Call(5, {0x20000, flags, 0666}) : f.Call(322, {0xffffff9c, 0x20000, flags, 0666});
        };
        for (const auto flags : {0x21002U, 0x101002U, 0x100002U, 0x2002U, 0x10002U, 0x40002U, 0x800002U, 0x1f9f42U}) {
            CAPTURE(syscall);
            CAPTURE(flags);
            const auto fd = open(flags);
            REQUIRE(fd >= 3);
            auto expected = flags & (3U | 0x400U | 0x800U | 0x101000U | 0x8000U | 0x10000U | 0x20000U | 0x40000U);
            if ((flags & 0x100000U) != 0) expected |= 0x1000U;
            for (const auto fcntl : {55U, 221U})
                CHECK(f.Call(fcntl, {static_cast<std::uint32_t>(fd), 3}) == static_cast<std::int32_t>(expected));
            const auto dup = f.Call(41, {static_cast<std::uint32_t>(fd)});
            REQUIRE(dup >= 3);
            CHECK(f.Call(6, {static_cast<std::uint32_t>(fd)}) == 0);
            CHECK(f.Call(55, {static_cast<std::uint32_t>(dup), 3}) == static_cast<std::int32_t>(expected));
            CHECK(f.Call(6, {static_cast<std::uint32_t>(dup)}) == 0);
        }
        CHECK(f.ledger.Unimplemented().empty());
    }
    for (const auto syscall : {5U, 322U}) {
        for (const auto flags : {0x200003U, 3U}) {
            const auto result = syscall == 5 ? f.Call(5, {0x20000, flags}) : f.Call(322, {0xffffff9c, 0x20000, flags});
            CHECK(result == -22);
        }
    }
    const auto hits = f.ledger.Unimplemented();
    REQUIRE(hits.size() == 2);
    CHECK(std::ranges::any_of(hits, [](const auto& hit) { return hit.id == "syscall.open.path"; }));
    CHECK(std::ranges::any_of(hits, [](const auto& hit) { return hit.id == "syscall.open.accmode3"; }));
}

TEST_CASE("ARM Linux open exclusive create and AT_FDCWD share the process cwd") {
    MetadataSyscallFixture f;
    f.vfs.CreateDirectory("/data");
    f.vfs.CreateDirectory("/data/cwd");
    f.WriteString(0x20000, "/data/cwd");
    CHECK(f.Call(12, {0x20000}) == 0);
    f.WriteString(0x20000, "relative");
    for (const auto syscall : {5U, 322U}) {
        const auto open = [&](std::uint32_t flags) {
            return syscall == 5 ? f.Call(5, {0x20000, flags, 0666}) : f.Call(322, {0xffffff9c, 0x20000, flags, 0666});
        };
        if (syscall == 322) f.vfs.RemoveFile("/data/cwd/relative");
        const auto fd = open(0xc2);
        REQUIRE(fd >= 3);
        CHECK(f.vfs.DescriptorInfo(fd).inode == f.vfs.Stat("/data/cwd/relative").inode);
        CHECK(open(0xc2) == -17);
        const auto noncreating = open(0x82);
        REQUIRE(noncreating >= 3);
        CHECK(f.Call(6, {static_cast<std::uint32_t>(noncreating)}) == 0);
        CHECK(f.Call(6, {static_cast<std::uint32_t>(fd)}) == 0);
    }
    const auto dir = f.vfs.OpenDirectory("/data/cwd");
    CHECK(f.Call(322, {static_cast<std::uint32_t>(dir), 0x20000, 2}) == -95);
    f.WriteString(0x20000, "/data/cwd/relative");
    const auto absolute = f.Call(322, {0xffffffff, 0x20000, 2});
    REQUIRE(absolute >= 3);
    CHECK(f.Call(6, {static_cast<std::uint32_t>(absolute)}) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM Linux F_SETFL changes shared append direct and noatime while preserving sync") {
    MetadataSyscallFixture f;
    const std::array initial{std::byte{'a'}, std::byte{'b'}};
    f.vfs.PutFile("/data/setfl", initial, true);
    f.WriteString(0x20000, "/data/setfl");
    f.WriteString(0x20100, "x");
    for (const auto fcntl : {55U, 221U}) {
        const auto opened = f.Call(5, {0x20000, 0x21002});
        REQUIRE(opened >= 3);
        const auto fd = static_cast<std::uint32_t>(opened);
        const auto duplicated = f.Call(41, {fd});
        REQUIRE(duplicated >= 3);
        const auto dup = static_cast<std::uint32_t>(duplicated);
        // Access/creation/sync/unknown bits are ignored by SETFL_MASK.
        CHECK(f.Call(fcntl, {fd, 4, 0x100000 | 0x800000 | 0x1c0 | 0x400 | 0x800 | 0x50000}) == 0);
        CHECK(f.Call(fcntl, {dup, 3}) == 0x71c02);
        CHECK(f.Call(19, {dup, 0, 0}) == 0);
        const auto old_size = f.vfs.DescriptorInfo(opened).size;
        CHECK(f.Call(4, {dup, 0x20100, 1}) == 1);
        CHECK(f.vfs.DescriptorInfo(opened).size == old_size + 1);
        CHECK(f.Call(fcntl, {dup, 4, 0}) == 0);
        CHECK(f.Call(fcntl, {fd, 3}) == 0x21002);
        CHECK(f.Call(19, {fd, 0, 0}) == 0);
        CHECK(f.Call(4, {fd, 0x20100, 1}) == 1);
        CHECK(f.vfs.DescriptorInfo(opened).size == old_size + 1);
        CHECK(f.Call(fcntl, {fd, 4, 0x2400}) == -38);
        CHECK(f.Call(fcntl, {fd, 3}) == 0x21002);  // FASYNC failure commits no other changes.
        CHECK(f.Call(6, {fd}) == 0);
        CHECK(f.Call(6, {dup}) == 0);
        CHECK(f.Call(fcntl, {fd, 4, 0x2000}) == -9);
    }
    const auto ordinary = static_cast<std::uint32_t>(f.vfs.Open("/data/setfl", {.read = true, .write = true}));
    CHECK(f.Call(55, {ordinary, 4, 0x101000}) == 0);
    CHECK(f.Call(55, {ordinary, 3}) == 2);  // F_SETFL cannot enable sync.
    const auto hits = f.ledger.Unimplemented();
    REQUIRE(hits.size() == 1);
    CHECK(hits[0].id == "syscall.fcntl.fasync");
}

TEST_CASE("ARM Linux synchronous writes flush after mapping notification without flushing ordinary files") {
    using namespace ogplay::runtime;

    struct TemporaryDirectory {
        std::filesystem::path path = std::filesystem::temp_directory_path() / "ogplay-open-sync";

        TemporaryDirectory() {
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }

        ~TemporaryDirectory() { std::filesystem::remove_all(path); }
    } root;

    constexpr auto package = "com.example.openflags";
    auto store = SandboxStore::Open(root.path / package, package, package);
    MetadataSyscallFixture f;
    const std::array<std::string, 1> writable{"/sdcard"};
    f.vfs.AttachSandbox(*store, writable);
    const auto host_text = [&](const std::string& name) {
        std::ifstream stream(root.path / package / "sdcard" / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    };
    f.WriteString(0x20000, "/sdcard/ordinary");
    f.WriteString(0x20100, "abc");
    const auto ordinary = static_cast<std::uint32_t>(f.Call(5, {0x20000, 0x42, 0666}));
    REQUIRE(ordinary >= 3);
    CHECK(f.Call(4, {ordinary, 0x20100, 3}) == 3);
    CHECK(store->UsedBytes() == 0);
    CHECK_FALSE(std::filesystem::exists(root.path / package / "sdcard/ordinary"));
    for (const auto flags : {0x1042U, 0x101042U, 0x100042U}) {
        CAPTURE(flags);
        const auto name = std::to_string(flags);
        f.WriteString(0x20000, "/sdcard/" + name);
        const auto opened = f.Call(5, {0x20000, flags, 0666});
        REQUIRE(opened >= 3);
        const auto fd = static_cast<std::uint32_t>(opened);
        std::size_t notifications{};
        auto mapping = f.vfs.CaptureMappingSource(opened, {.changed = [&](auto, auto, auto, auto) {
                                                      CHECK(host_text(name) == (notifications == 0 ? "" : "abc"));
                                                      ++notifications;
                                                  }});
        CHECK(f.Call(4, {fd, 0x20100, 3}) == 3);
        CHECK(notifications == 1);
        CHECK(host_text(name) == "abc");
        f.WriteString(0x20100, "XYZ");
        CHECK(f.Call(181, {fd, 0x20100, 3, 0, 1, 0}) == 3);  // pwrite64 -> WriteAt.
        CHECK(notifications == 2);
        CHECK(host_text(name) == "aXYZ");
        CHECK(f.vfs.Seek(opened, 0, VfsSeekWhence::current) == 3);
        mapping = {};
        CHECK(f.Call(6, {fd}) == 0);
        f.WriteString(0x20100, "abc");
    }
    CHECK_FALSE(std::filesystem::exists(root.path / package / "sdcard/ordinary"));
    CHECK(f.Call(118, {ordinary}) == 0);
    CHECK(host_text("ordinary") == "abc");
    CHECK(f.Call(6, {ordinary}) == 0);
}
