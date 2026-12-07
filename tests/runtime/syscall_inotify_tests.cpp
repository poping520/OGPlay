#include <doctest/doctest.h>

#include <array>
#include <string>

#include "syscall_file_fixture.h"

namespace {
using ogplay::memory::GuestAddress;
using ogplay::test::MetadataSyscallFixture;

std::uint32_t Init(MetadataSyscallFixture& f, std::uint32_t flags = 04000) {
    const auto fd = f.Call(360, {flags});
    REQUIRE(fd >= 0);
    return static_cast<std::uint32_t>(fd);
}

std::uint32_t Watch(MetadataSyscallFixture& f, std::uint32_t fd, const std::string& path, std::uint32_t mask = 0xfff) {
    f.WriteString(0x20000, path);
    const auto wd = f.Call(317, {fd, 0x20000, mask});
    REQUIRE(wd > 0);
    return static_cast<std::uint32_t>(wd);
}
}  // namespace

TEST_CASE("inotify ARM record byte layout padding partial and small buffers") {
    MetadataSyscallFixture f;
    f.vfs.CreateDirectory("/data");
    const auto fd = Init(f);
    const auto wd = Watch(f, fd, "/data", 0x100);
    f.vfs.PutFile("/data/a", {}, true);
    f.vfs.PutFile("/data/abcdefghijklmnop", {}, true);
    CHECK(f.Call(3, {fd, 0x20100, 31}) == -22);
    CHECK(f.Call(3, {fd, 0x20100, 64}) == 32);
    CHECK(f.ReadField(0x20100, 0, 4) == wd);
    CHECK(f.ReadField(0x20100, 4, 4) == 0x100);
    CHECK(f.ReadField(0x20100, 8, 4) == 0);
    CHECK(f.ReadField(0x20100, 12, 4) == 16);
    CHECK(f.ReadField(0x20100, 16, 1) == 'a');
    for (unsigned i = 17; i < 32; ++i)
        CHECK(f.ReadField(0x20100, i, 1) == 0);
    CHECK(f.Call(3, {fd, 0x20100, 47}) == -22);
    CHECK(f.Call(3, {fd, 0x20100, 80}) == 48);
    CHECK(f.ReadField(0x20100, 12, 4) == 32);
    for (unsigned i = 0; i < 16; ++i)
        CHECK(f.ReadField(0x20100, 16 + i, 1) == 'a' + i);
    for (unsigned i = 32; i < 48; ++i)
        CHECK(f.ReadField(0x20100, i, 1) == 0);
    CHECK(f.Call(3, {fd, 0x20100, 80}) == -11);
    CHECK(f.Call(318, {fd, wd}) == 0);
    CHECK(f.Call(3, {fd, 0x20100, 80}) == 16);
    CHECK(f.ReadField(0x20100, 4, 4) == 0x8000);
    CHECK(f.ReadField(0x20100, 12, 4) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("inotify ARM init init1 flags dup fork cloexec and anonymous inode mode") {
    MetadataSyscallFixture f;
    const auto blocking = f.Call(316, {});
    REQUIRE(blocking >= 0);
    CHECK_FALSE(f.vfs.DescriptorStatus(blocking).non_blocking);
    const auto fd = Init(f, 04000 | 02000000);
    CHECK(f.Call(55, {fd, 1}) == 1);
    CHECK((f.Call(55, {fd, 3}) & 04000) != 0);
    CHECK(f.Call(360, {1}) == -22);
    CHECK(f.Call(360, {0xffffffff}) == -22);
    CHECK(f.Call(197, {fd, 0x20100}) == 0);
    CHECK(f.ReadField(0x20100, 16, 4) == 0600);
    CHECK(f.Call(4, {fd, 0x20100, 1}) == -22);
    const auto duplicate = f.Call(41, {fd});
    REQUIRE(duplicate >= 0);
    CHECK_FALSE(f.vfs.CloseOnExec(duplicate));
    const auto child = f.vfs.ForkDescriptorTable(ogplay::runtime::kVfsApplicationDescriptorTable);
    f.vfs.CloseOnExecDescriptors();
    CHECK(f.Call(55, {fd, 1}) == -9);
    {
        ogplay::runtime::VfsThreadBinding binding(f.vfs, child);
        CHECK(f.vfs.CloseOnExec(static_cast<std::int32_t>(fd)));
        f.vfs.CloseOnExecDescriptors();
    }
    f.vfs.ReleaseDescriptorTable(child);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("inotify ARM errno bad descriptors watches paths and pointers") {
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/file", {}, true);
    const auto fd = Init(f);
    const auto regular = static_cast<std::uint32_t>(f.vfs.Open("/data/file", {.read = true}));
    f.WriteString(0x20000, "/data/file");
    CHECK(f.Call(317, {999, 0x20000, 1}) == -9);
    CHECK(f.Call(317, {regular, 0x20000, 1}) == -22);
    CHECK(f.Call(317, {fd, 0x20000, 0}) == -22);
    CHECK(f.Call(317, {fd, 0x20000, 0x01000001}) == -20);
    CHECK(f.Call(317, {fd, 0, 1}) == -14);
    CHECK(f.Call(317, {fd, 0xdeadbeef, 1}) == -14);
    f.WriteString(0x20000, "/missing");
    CHECK(f.Call(317, {fd, 0x20000, 1}) == -2);
    CHECK(f.Call(318, {fd, 1}) == -22);
    CHECK(f.Call(318, {regular, 1}) == -22);
    CHECK(f.Call(318, {999, 1}) == -9);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("inotify ARM poll select epoll FIONREAD use shared object readiness") {
    MetadataSyscallFixture f;
    f.vfs.CreateDirectory("/data");
    const auto fd = Init(f);
    Watch(f, fd, "/data", 0x100);
    const auto epoll = static_cast<std::uint32_t>(f.Call(357, {0}));
    f.memory.Write32(GuestAddress{0x20200}, 1);
    f.memory.Write32(GuestAddress{0x20208}, 77);
    f.memory.Write32(GuestAddress{0x2020c}, 0);
    REQUIRE(f.Call(251, {epoll, 1, fd, 0x20200}) == 0);
    CHECK(f.Call(252, {epoll, 0x20300, 1, 0}) == 0);
    CHECK(f.Call(54, {fd, 0x541b, 0x20400}) == 0);
    CHECK(f.ReadField(0x20400, 0, 4) == 0);
    f.vfs.PutFile("/data/ready", {}, true);
    CHECK(f.Call(54, {fd, 0x541b, 0x20400}) == 0);
    CHECK(f.ReadField(0x20400, 0, 4) == 32);
    CHECK(f.Call(252, {epoll, 0x20300, 1, 0}) == 1);
    CHECK(f.ReadField(0x20300, 0, 4) == 1);
    CHECK(f.ReadField(0x20300, 8, 8) == 77);
    f.memory.Write32(GuestAddress{0x20500}, 1U << fd);
    f.memory.Write32(GuestAddress{0x20520}, 0);
    f.memory.Write32(GuestAddress{0x20524}, 0);
    CHECK(f.Call(142, {fd + 1, 0x20500, 0, 0, 0x20520}) == 1);
    f.memory.Write32(GuestAddress{0x20600}, fd);
    f.memory.Write16(GuestAddress{0x20604}, 1);
    CHECK(f.Call(168, {0x20600, 1, 0}) == 1);
    CHECK(f.Call(3, {fd, 0x20100, 32}) == 32);
    CHECK(f.Call(252, {epoll, 0x20300, 1, 0}) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("inotify ARM exact staging buffer read returns without waiting again") {
    MetadataSyscallFixture f;
    f.vfs.CreateDirectory("/data");
    const auto fd = Init(f, 0);
    Watch(f, fd, "/data", 0x100);
    f.memory.Map({GuestAddress{0x30000}, 65536},
                 ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    for (unsigned i = 0; i < 2048; ++i)
        f.vfs.PutFile("/data/a" + std::to_string(i), {}, true);
    REQUIRE(f.Call(3, {fd, 0x30000, 65536}) == 65536);
    CHECK(f.vfs.DescriptorObject(static_cast<std::int32_t>(fd))->Available().value() == 0);
    CHECK(f.ledger.Unimplemented().empty());
}
