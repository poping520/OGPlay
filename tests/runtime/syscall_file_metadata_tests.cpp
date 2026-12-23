#include <doctest/doctest.h>

#include <utility>
#include <chrono>
#include <future>

#include <array>
#include <bit>
#include <limits>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ogplay/runtime/syscall/syscall.h"
#include "ogplay/runtime/net/guest_network.h"
#include "syscall_file_fixture.h"

using ogplay::memory::GuestAddress;
using ogplay::test::MetadataSyscallFixture;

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
    CHECK(f.Call(syscall, {fd, 4, 0x400}) == 0);
    CHECK(f.Call(syscall, {fd, 3}) == 0x400);
    CHECK(f.ledger.Unimplemented().empty());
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
    ogplay::base::CapabilityLedger ledger;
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
    ogplay::base::CapabilityLedger ledger;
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

TEST_CASE("Android path syscalls report missing files and invalid path pointers") {
    MetadataSyscallFixture fixture;
    constexpr std::uint32_t kAtFdcwd = 0xffffff9cU;
    const auto check = [&](const std::uint32_t path, const std::int32_t result) {
        CAPTURE(path);
        CHECK(fixture.Call(195, {path, 0x20200, 0, 0, 0, 0}) == result);
        CHECK(fixture.Call(196, {path, 0x20200, 0, 0, 0, 0}) == result);
        CHECK(fixture.Call(327, {kAtFdcwd, path, 0x20200, 0, 0, 0}) == result);
        CHECK(fixture.Call(33, {path, 0, 0, 0, 0, 0}) == result);
        CHECK(fixture.Call(334, {kAtFdcwd, path, 0, 0, 0, 0}) == result);
    };
    using ogplay::memory::PageProtection;
    constexpr std::uint32_t kArea = 0x50000;
    fixture.memory.Map({GuestAddress{kArea}, 0x3000}, PageProtection::read | PageProtection::write);
    const std::vector<std::byte> filler(0x3000, std::byte{'a'});
    fixture.memory.Write(GuestAddress{kArea}, filler);
    fixture.WriteString(kArea + 0xffa, "/absent.bin");  // spans two pages
    check(kArea + 0xffa, -2);
    fixture.vfs.PutFile("/absent.bin", std::array{std::byte{1}}, true);
    check(kArea + 0xffa, 0);
    check(kArea + 0x1100, -36);  // 4096 bytes without a terminator
    check(kArea + 0x2ff0, -14);  // runs into the unmapped page
    check(kArea + 0x3000, -14);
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
    fixture.vfs.CreateDirectory("/sdcard/Temp");
    fixture.WriteString(0x20000, "/sdcard/Temp");
    fixture.WriteString(0x20100, "/sdcard/Shared");
    CHECK(fixture.Call(38, {0x20000, 0x20100}) == 0);

    // truncate(path, off_t): one signed 32-bit length word (API 19 bionic).
    fixture.WriteString(0x20200, "/sdcard/new.sav");
    CHECK(fixture.Call(92, {0x20200, 2, 0, 0, 0, 0}) == 0);
    CHECK(fixture.vfs.Stat("/sdcard/new.sav").size == 2);
    CHECK(fixture.Call(92, {0x20200, 0x1000, 0, 0, 0, 0}) == 0);
    CHECK(fixture.vfs.Stat("/sdcard/new.sav").size == 0x1000);
    CHECK(fixture.Call(92, {0x20200, 0xffffffffU, 0, 0, 0, 0}) == -22);
    CHECK(fixture.vfs.Stat("/sdcard/new.sav").size == 0x1000);
    fixture.WriteString(0x20200, "/sdcard/absent.sav");
    CHECK(fixture.Call(92, {0x20200, 0, 0, 0, 0, 0}) == -2);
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
    CHECK(fixture.Call(5, {0x20000, 1}) == -21);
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

namespace {
// ARM EABI layouts are intentionally encoded as bytes, independently of host structs.
std::vector<std::byte> LockBytes(bool wide, std::uint16_t type, std::uint16_t whence, std::int64_t start,
                                 std::int64_t length) {
    std::vector<std::byte> bytes(wide ? 32 : 16, std::byte{0xa5});
    const auto put = [&](std::size_t offset, std::uint64_t value, std::size_t width) {
        for (std::size_t i = 0; i < width; ++i)
            bytes[offset + i] = std::byte((value >> (8 * i)) & 255U);
    };
    put(0, type, 2);
    put(2, whence, 2);
    put(wide ? 8 : 4, static_cast<std::uint64_t>(start), wide ? 8 : 4);
    put(wide ? 16 : 8, static_cast<std::uint64_t>(length), wide ? 8 : 4);
    put(wide ? 24 : 12, 0x12345678, 4);
    return bytes;
}

std::int32_t LockCall(MetadataSyscallFixture& f, std::uint32_t syscall, std::uint32_t fd, std::uint32_t command,
                      std::uint16_t type = 1, std::uint16_t whence = 0, std::int64_t start = 0,
                      std::int64_t length = 0) {
    const auto bytes = LockBytes(command >= 12, type, whence, start, length);
    f.memory.Write(GuestAddress{0x20100}, bytes);
    return f.Call(syscall, {fd, command, 0x20100});
}
}  // namespace

TEST_CASE("ARM fcntl record locks support both ABIs and preserve GETLK fields") {
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/locks", std::vector<std::byte>(64), true);
    const auto fd = static_cast<std::uint32_t>(f.vfs.Open("/data/locks", {.read = true, .write = true}));
    for (const auto syscall : {55U, 221U}) {
        for (const auto command : {5U, 6U, 7U, 12U, 13U, 14U}) {
            if (syscall == 55 && command >= 12) continue;
            const bool wide = command >= 12;
            const bool query = command == 5 || command == 12;
            auto original = LockBytes(wide, 1, 0, wide ? 0x123456789LL : 123, wide ? 0x123456789LL : 45);
            f.memory.Write(GuestAddress{0x20100}, original);
            CHECK(f.Call(syscall, {fd, command, 0x20100}) == 0);
            std::vector<std::byte> actual(original.size());
            f.memory.Read(GuestAddress{0x20100}, actual);
            if (query) {
                original[0] = std::byte{2};
                original[1] = std::byte{0};
            }
            CHECK(actual == original);
            CHECK(f.ReadField(0x20100, 2, 2) == 0);
            CHECK(f.ReadField(0x20100, wide ? 8 : 4, wide ? 8 : 4) == (wide ? 0x123456789ULL : 123ULL));
            CHECK(f.ReadField(0x20100, wide ? 16 : 8, wide ? 8 : 4) == (wide ? 0x123456789ULL : 45ULL));
            CHECK(f.ReadField(0x20100, wide ? 24 : 12, 4) == 0x12345678);
        }
        // Locks are process owned: independent descriptions and dup never conflict.
        const auto second = static_cast<std::uint32_t>(f.vfs.Open("/data/locks", {.read = true, .write = true}));
        CHECK(LockCall(f, syscall, second, 6) == 0);
        const auto duplicate = static_cast<std::uint32_t>(f.vfs.Duplicate(static_cast<std::int32_t>(fd)));
        CHECK(LockCall(f, syscall, duplicate, 7) == 0);
        CHECK(LockCall(f, syscall, fd, 5, 0) == 0);
    }
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM fcntl record locks validate fd pointers types and access in kernel order") {
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/locks", {}, true);
    const auto read = static_cast<std::uint32_t>(f.vfs.Open("/data/locks", {.read = true}));
    const auto write = static_cast<std::uint32_t>(f.vfs.Open("/data/locks", {.write = true}));
    for (const auto syscall : {55U, 221U}) {
        for (const auto command : {5U, 6U, 7U, 12U, 13U, 14U}) {
            CHECK(f.Call(syscall, {999, command, 0}) == -9);
            if (syscall == 55 && command >= 12) {
                CHECK(f.Call(syscall, {read, command, 0}) == -22);
                continue;
            }
            CHECK(f.Call(syscall, {read, command, 0}) == -14);
            CHECK(f.Call(syscall, {read, command, 0xdeadbeef}) == -14);
            CHECK(f.Call(syscall, {read, command, 0x20ff8}) == -14);
            CHECK(LockCall(f, syscall, read, command, 3) == -22);
            CHECK(LockCall(f, syscall, read, command, 0, 3) == -22);
            CHECK(LockCall(f, syscall, read, command, 0, 0, -1) == -22);
            CHECK(LockCall(f, syscall, read, command, 0, 0, 0, -1) == -22);
            if (command == 5 || command == 12) {
                CHECK(LockCall(f, syscall, read, command, 2) == -22);
                // GETLK never requires the access mode requested by l_type.
                CHECK(LockCall(f, syscall, read, command, 1) == 0);
                CHECK(LockCall(f, syscall, write, command, 0) == 0);
            } else {
                CHECK(LockCall(f, syscall, read, command, 1) == -9);
                CHECK(LockCall(f, syscall, write, command, 0) == -9);
                CHECK(LockCall(f, syscall, read, command, 0) == 0);
                CHECK(LockCall(f, syscall, write, command, 1) == 0);
                CHECK(LockCall(f, syscall, read, command, 2) == 0);
                CHECK(LockCall(f, syscall, write, command, 2) == 0);
            }
        }
    }
    // SETLK only reads its argument; GETLK must copy the full structure back.
    f.memory.Map({GuestAddress{0x30000}, 4096},
                 ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    for (const auto command : {5U, 12U}) {
        const auto bytes = LockBytes(command == 12, 0, 0, 0, 0);
        f.memory.Protect({GuestAddress{0x30000}, 4096},
                         ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
        f.memory.Write(GuestAddress{0x30000}, bytes);
        f.memory.Protect({GuestAddress{0x30000}, 4096}, ogplay::memory::PageProtection::read);
        CHECK(f.Call(221, {read, command, 0x30000}) == -14);
        CHECK(f.Call(221, {read, command + 1, 0x30000}) == 0);
    }
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM fcntl record locks check relative negative and overflowing ranges") {
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/locks", std::vector<std::byte>(64), true);
    const auto fd = static_cast<std::uint32_t>(f.vfs.Open("/data/locks", {.read = true, .write = true}));
    REQUIRE(f.vfs.Seek(static_cast<std::int32_t>(fd), 10, ogplay::runtime::VfsSeekWhence::begin) == 10);
    for (const auto syscall : {55U, 221U}) {
        for (const auto command : {5U, 6U, 7U, 12U, 13U, 14U}) {
            if (syscall == 55 && command >= 12) continue;
            CHECK(LockCall(f, syscall, fd, command, 1, 1, -10, 1) == 0);
            CHECK(LockCall(f, syscall, fd, command, 1, 1, -11, 1) == -22);
            CHECK(LockCall(f, syscall, fd, command, 1, 2, -64, 1) == 0);
            CHECK(LockCall(f, syscall, fd, command, 1, 2, -65, 1) == -22);
            CHECK(LockCall(f, syscall, fd, command, 1, 1, 5, -15) == 0);
            CHECK(LockCall(f, syscall, fd, command, 1, 1, 5, -16) == -22);
            const auto maximum = command >= 12 ? INT64_MAX : std::int64_t{INT32_MAX};
            CHECK(LockCall(f, syscall, fd, command, 1, 0, maximum, 0) == 0);
            CHECK(LockCall(f, syscall, fd, command, 1, 0, maximum, 1) == 0);
            CHECK(LockCall(f, syscall, fd, command, 1, 0, maximum, 2) == -75);
            CHECK(LockCall(f, syscall, fd, command, 1, 1, maximum, 0) == -75);
            CHECK(LockCall(f, syscall, fd, command, 1, 2, maximum, 0) == -75);
            CHECK(f.vfs.Seek(static_cast<std::int32_t>(fd), 0, ogplay::runtime::VfsSeekWhence::current) == 10);
        }
    }
    REQUIRE(f.vfs.Seek(static_cast<std::int32_t>(fd), std::int64_t{INT32_MAX} + 10,
                       ogplay::runtime::VfsSeekWhence::begin) == std::uint64_t{INT32_MAX} + 10);
    CHECK(LockCall(f, 55, fd, 6, 1, 1, -10, 1) == 0);
    CHECK(LockCall(f, 55, fd, 6, 1, 1, 0, 1) == -75);
    CHECK(LockCall(f, 221, fd, 13, 1, 0, 0, INT64_MIN) == -22);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM fcntl record locks apply to nonseekable descriptors and endpoints") {
    MetadataSyscallFixture f;
    const auto pipe = f.vfs.CreatePipe();
    ogplay::runtime::net::GuestNetworkStack network(f.vfs, {});
    const auto socket = network.Socket(ogplay::runtime::net::kAfUnix, ogplay::runtime::net::kSockStream, 0);
    REQUIRE(socket >= 0);
    const auto inotify = f.vfs.OpenInotify(true, false);
    const auto epoll = f.Call(357, {0});
    REQUIRE(epoll >= 0);
    for (const auto fd : {pipe.read_descriptor, pipe.write_descriptor, socket, inotify, epoll, 0, 1, 2}) {
        const auto status = f.vfs.DescriptorStatus(fd);
        for (const auto command : {6U, 7U, 13U, 14U}) {
            CHECK(LockCall(f, 221, static_cast<std::uint32_t>(fd), command, 0) == (status.read ? 0 : -9));
            CHECK(LockCall(f, 221, static_cast<std::uint32_t>(fd), command, 1) == (status.write ? 0 : -9));
            CHECK(LockCall(f, 221, static_cast<std::uint32_t>(fd), command, 2, 1) == 0);
            CHECK(LockCall(f, 221, static_cast<std::uint32_t>(fd), command, 2, 2) == 0);
        }
        CHECK(LockCall(f, 221, static_cast<std::uint32_t>(fd), 5, 1, 1) == 0);
        CHECK(LockCall(f, 221, static_cast<std::uint32_t>(fd), 12, 1, 2) == 0);
    }
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM umask applies only to explicit creation modes") {
    MetadataSyscallFixture f;
    CHECK(f.Call(60, {0777}) == 0077);
    CHECK(f.Call(60, {010077}) == 0777);
    f.vfs.PutFile("/data/parent", {}, true);
    f.WriteString(0x20000, "/data/new");
    const auto fd = f.Call(5, {0x20000, 0102, 0666});
    REQUIRE(fd >= 3);
    CHECK((f.vfs.DescriptorInfo(fd).Mode() & 0777) == 0600);
    CHECK(f.Call(94, {static_cast<std::uint32_t>(fd), 0666}) == 0);
    CHECK((f.vfs.DescriptorInfo(fd).Mode() & 0777) == 0666);
    f.WriteString(0x20000, "/data/dir");
    CHECK(f.Call(39, {0x20000, 0777}) == 0);
    CHECK((f.vfs.Stat("/data/dir").Mode() & 0777) == 0700);
    f.WriteString(0x20000, "/data/at-dir");
    CHECK(f.Call(323, {0xffffff9c, 0x20000, 0777}) == 0);
    CHECK((f.vfs.Stat("/data/at-dir").Mode() & 0777) == 0700);
    f.WriteString(0x20000, "/data/at-file");
    CHECK(f.Call(322, {0xffffff9c, 0x20000, 0102, 0666}) >= 3);
    CHECK((f.vfs.Stat("/data/at-file").Mode() & 0777) == 0600);
    f.WriteString(0x20000, "/data/dir");
    CHECK(f.Call(15, {0x20000, 0755}) == 0);
    CHECK((f.vfs.Stat("/data/dir").Mode() & 0777) == 0755);
    CHECK(f.vfs.Stat("/data/parent").metadata.permissions == std::nullopt);  // synthesized node unchanged
}

TEST_CASE("ARM readlink exposes proc magic links while keeping aliases transparent") {
    MetadataSyscallFixture f;
    f.vfs.CreateDirectory("/data");
    const auto link = [&](const std::string& path, const std::string& expected) {
        f.WriteString(0x20000, path);
        f.memory.Write8(GuestAddress{0x20200 + static_cast<std::uint32_t>(expected.size())}, 0x7f);
        CHECK(f.Call(85, {0x20000, 0x20200, 256}) == static_cast<std::int32_t>(expected.size()));
        std::vector<std::byte> bytes(expected.size());
        f.memory.Read(GuestAddress{0x20200}, bytes);
        CHECK(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()) == expected);
        CHECK(f.memory.Read8(GuestAddress{0x20200 + static_cast<std::uint32_t>(expected.size())}) == 0x7f);
    };
    link("/proc/self", std::to_string(f.dispatcher.identity.process_id));
    link("/proc/self/exe", "/system/bin/app_process");
    link("/proc/" + std::to_string(f.dispatcher.identity.process_id) + "/exe", "/system/bin/app_process");
    link("/proc/self/cwd", "/");
    f.vfs.PutFile("/data/file", {}, true);
    f.vfs.SetWorkingDirectory("/data");
    link("/proc/self/cwd", "/data");
    const auto fd = f.vfs.Open("/data/file", {.read = true});
    link("/proc/self/fd/" + std::to_string(fd), "/data/file");
    f.vfs.RemoveFile("/data/file");
    link("/proc/self/fd/" + std::to_string(fd), "/data/file (deleted)");
    const auto pipe = f.vfs.CreatePipe();
    link("/proc/self/fd/" + std::to_string(pipe.read_descriptor),
         "pipe:[" + std::to_string(f.vfs.DescriptorInfo(pipe.read_descriptor).inode) + "]");
    ogplay::runtime::net::GuestNetworkStack net(f.vfs, {});
    const auto socket = net.Socket(1, 1, 0);
    REQUIRE(socket >= 3);
    link("/proc/self/fd/" + std::to_string(socket),
         "socket:[" + std::to_string(f.vfs.DescriptorInfo(socket).inode) + "]");
    const auto inotify = f.Call(316, {});
    REQUIRE(inotify >= 3);
    link("/proc/self/fd/" + std::to_string(inotify), "anon_inode:inotify");
    const auto epoll = f.Call(250, {1});
    REQUIRE(epoll >= 3);
    link("/proc/self/fd/" + std::to_string(epoll), "anon_inode:[eventpoll]");
    // Directory descriptors have no file node.
    const auto directory = f.vfs.OpenDirectory("/data");
    link("/proc/self/fd/" + std::to_string(directory), "/data");
    f.vfs.CreateDirectory("/data/empty");
    f.vfs.SetWorkingDirectory("/data/empty");
    f.vfs.RemoveDirectory("/data/empty");
    link("/proc/self/cwd", "/data/empty (deleted)");
    f.vfs.SetWorkingDirectory("/");
    f.vfs.AddPathAlias("/alias", "/data");
    f.WriteString(0x20000, "/alias");
    CHECK(f.Call(85, {0x20000, 0x20200, 256}) == -22);
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.readlink.alias");
    f.WriteString(0x20000, "/data");
    CHECK(f.Call(85, {0x20000, 0x20200, 256}) == -22);
    f.WriteString(0x20000, "/proc/self/fd/9999");
    CHECK(f.Call(85, {0x20000, 0x20200, 256}) == -2);
    f.WriteString(0x20000, "/absent");
    CHECK(f.Call(85, {0x20000, 0x20200, 256}) == -2);
    f.WriteString(0x20000, "/proc/self/exe");
    CHECK(f.Call(85, {0x20000, 0x20200, 0}) == -22);
    CHECK(f.Call(85, {0x30000, 0x20200, 3}) == -14);
    CHECK(f.Call(85, {0x20000, 0x30000, 3}) == -14);
    f.memory.Write32(GuestAddress{0x20200}, 0x7f7f7f7f);
    CHECK(f.Call(85, {0x20000, 0x20200, 3}) == 3);
    CHECK(f.memory.Read32(GuestAddress{0x20200}) == 0x7f79732f);  // /sy, no NUL
    CHECK(f.Call(332, {9, 0x20000, 0x20200, 3}) == 3);            // absolute ignores dirfd
    f.WriteString(0x20000, "relative");
    CHECK(f.Call(332, {9, 0x20000, 0x20200, 3}) == -95);
}

TEST_CASE("ARM utimes and utimensat update VFS mtime through paths and unlinked fds") {
    MetadataSyscallFixture f;
    f.vfs.SetApplicationOwner("/data", f.dispatcher.identity.user_id);
    f.vfs.PutFile("/data/file", {}, true);
    f.vfs.PutFile("/system/read-only", {}, false);
    f.WriteString(0x20000, "/data/file");
    // Inject the same wall-clock binding used by the time syscall family.
    ogplay::hal::FixedStepClock clock{1, 1000};
    ogplay::runtime::BindAndroidTimeSyscalls(f.dispatcher, clock, f.memory, {}, [] { return 1'234'000'000ULL; });
    const auto times = [&](std::int32_t asec, std::int32_t afrac, std::int32_t msec, std::int32_t mfrac) {
        const std::array<std::int32_t, 4> v{asec, afrac, msec, mfrac};
        f.memory.Write(GuestAddress{0x20100}, std::as_bytes(std::span{v}));
    };
    times(1, 12, 123, 456789);
    CHECK(f.Call(269, {0x20000, 0x20100}) == 0);
    CHECK(f.vfs.Stat("/data/file").metadata.modified_millis == 123456);
    CHECK(f.Call(195, {0x20000, 0x20200}) == 0);
    CHECK(f.ReadField(0x20200, 80, 4) == 123);
    CHECK(f.ReadField(0x20200, 84, 4) == 456000000);
    times(-1, 0, -1, 999000000);
    CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 0}) == 0);
    CHECK(f.Call(195, {0x20000, 0x20200}) == 0);
    CHECK(f.ReadField(0x20200, 80, 4) == 0xffffffffU);
    CHECK(f.ReadField(0x20200, 84, 4) == 999000000);

    CHECK(f.Call(269, {0x20000, 0}) == 0);
    CHECK(f.vfs.Stat("/data/file").metadata.modified_millis == ogplay::runtime::kAndroidWallEpochMillis + 1234);
    times(0, 1000000, 0, 0);
    CHECK(f.Call(269, {0x20000, 0x20100}) == -22);
    times(0, 0, 0, -1);
    CHECK(f.Call(269, {0x20000, 0x20100}) == -22);
    times(0, 1000000000, 0, 0);
    CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 0}) == -22);
    constexpr auto omit = (1 << 30) - 2, now = (1 << 30) - 1;
    times(0, omit, 0, omit);
    CHECK(f.Call(348, {9999, 0x30000, 0x20100, 0xffffffff}) == 0);
    times(1, 0, 0, omit);
    CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 0}) == 0);
    CHECK(f.vfs.Stat("/data/file").metadata.modified_millis == ogplay::runtime::kAndroidWallEpochMillis + 1234);
    times(0, now, 0, now);
    CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 0x100}) == 0);
    CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 2}) == -22);
    CHECK(f.Call(348, {0xffffff9c, 0, 0, 0}) == -14);
    CHECK(f.Call(348, {9999, 0, 0, 0x100}) == -22);
    CHECK(f.Call(348, {9999, 0, 0, 0}) == -9);
    CHECK(f.Call(269, {0x30000, 0}) == -14);
    CHECK(f.Call(269, {0x20000, 0x30000}) == -14);
    const auto fd = f.vfs.Open("/data/file", {.read = true});
    f.vfs.RemoveFile("/data/file");
    times(0, omit, 234, 567890123);
    CHECK(f.Call(348, {static_cast<std::uint32_t>(fd), 0, 0x20100, 0}) == 0);
    CHECK(f.vfs.DescriptorInfo(fd).metadata.modified_millis == 234567);
    CHECK(f.Call(197, {static_cast<std::uint32_t>(fd), 0x20200}) == 0);
    CHECK(f.ReadField(0x20200, 80, 4) == 234);
    f.WriteString(0x20000, "/system/read-only");
    CHECK(f.Call(269, {0x20000, 0}) == -30);
    CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 0}) == -30);
    f.WriteString(0x20000, "/absent");
    CHECK(f.Call(269, {0x20000, 0}) == -2);
}

TEST_CASE("ARM utimes and utimensat recognize package external storage through aliases") {
    MetadataSyscallFixture f;
    const auto uid = f.dispatcher.identity.user_id;
    f.vfs.SetApplicationOwner("/data/data/Com.Example.Game", uid);
    f.vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
    f.vfs.AddPathAlias("/mnt/sdcard", "/sdcard");
    ogplay::hal::FixedStepClock clock{1, 1000};
    ogplay::runtime::BindAndroidTimeSyscalls(f.dispatcher, clock, f.memory, {}, [] { return 1'234'000'000ULL; });
    const std::array<std::int32_t, 4> times{0, 0, 42, 500000000};
    f.memory.Write(GuestAddress{0x20100}, std::as_bytes(std::span{times}));
    for (const std::string area : {"data", "obb"}) {
        const auto base = "/Android/" + area + "/com.example.game/files/";
        f.vfs.PutFile("/sdcard" + base + "seed", {}, true);
        f.WriteString(0x20000, "/storage/emulated/0" + base + "db.json");
        // O_LARGEFILE | O_APPEND | O_CREAT | O_WRONLY followed by utimes(path, NULL).
        const auto fd = f.Call(5, {0x20000, 0x20441, 0666});
        REQUIRE(fd >= 3);
        const auto descriptor = static_cast<std::uint32_t>(fd);
        REQUIRE(f.Call(197, {descriptor, 0x20200}) == 0);
        CHECK(f.ReadField(0x20200, 16, 4) == 0100600U);
        CHECK(f.ReadField(0x20200, 24, 4) == uid);
        CHECK(f.ReadField(0x20200, 28, 4) == uid);
        f.WriteString(0x20000, "/mnt/sdcard" + base + "DB.JSON");
        CHECK(f.Call(269, {0x20000, 0}) == 0);
        CHECK(f.vfs.DescriptorInfo(fd).metadata.modified_millis == ogplay::runtime::kAndroidWallEpochMillis + 1234);
        CHECK(f.Call(348, {descriptor, 0, 0x20100, 0}) == 0);
        CHECK(f.vfs.Stat("/sdcard" + base + "db.json").metadata.modified_millis == 42500);
        CHECK(f.Call(6, {descriptor}) == 0);
    }
    for (const auto path : {"/sdcard/Android/data/com.example.game2/db", "/sdcard/Android/obb/other/db",
                            "/sdcard/Android/media/com.example.game/db", "/sdcard/shared/db"}) {
        f.vfs.PutFile(path, {}, true);
        f.WriteString(0x20000, path);
        CHECK(f.vfs.Stat(path).uid == 1023);
        CHECK(f.Call(269, {0x20000, 0}) == -13);
        CHECK(f.Call(348, {0xffffff9c, 0x20000, 0x20100, 0}) == -1);
    }
}

TEST_CASE("ARM chown32 family uses Bionic numbers and ordinary application credentials") {
    MetadataSyscallFixture f;
    const auto uid = f.dispatcher.identity.user_id;
    const auto gid = f.dispatcher.identity.group_id;
    f.vfs.SetApplicationOwner("/data/app", uid);
    f.vfs.PutFile("/data/app/file", {}, true);
    f.WriteString(0x20000, "/data/app/file");
    f.vfs.AddPathAlias("/data/alias", "/data/app");
    f.WriteString(0x20100, "/data/alias/file");
    CHECK(f.Call(198, {0x20100, uid, gid}) == 0);
    CHECK(f.Call(212, {0x20000, UINT32_MAX, UINT32_MAX}) == 0);
    CHECK(f.Call(198, {0x20000, uid, gid}) == 0);
    CHECK(f.Call(212, {0x20000, uid + 1, UINT32_MAX}) == -1);
    CHECK(f.Call(212, {0x20000, UINT32_MAX, gid + 1}) == -1);
    f.vfs.Chmod("/data/app/file", 06755);
    CHECK(f.Call(212, {0x20000, UINT32_MAX, UINT32_MAX}) == 0);
    CHECK((f.vfs.Stat("/data/app/file").Mode() & 06000U) == 0);
    f.vfs.Chmod("/data/app/file", 02600);
    CHECK(f.Call(212, {0x20000, uid, gid}) == 0);
    CHECK((f.vfs.Stat("/data/app/file").Mode() & 02000U) != 0);  // Non-executable SGID is preserved by 3.4.
    CHECK(f.Call(325, {static_cast<std::uint32_t>(-100), 0x20000, uid, gid, 0x100}) == 0);
    CHECK(f.Call(325, {static_cast<std::uint32_t>(-100), 0x20000, uid, gid, 0x200}) == -22);
    const auto fd = f.vfs.Open("/data/app/file", {.read = true});
    f.vfs.RemoveFile("/data/app/file");
    CHECK(f.Call(207, {static_cast<std::uint32_t>(fd), uid, gid}) == 0);
    CHECK(f.Call(212, {0x20000, uid, gid}) == -2);
    CHECK(f.Call(207, {999, uid, gid}) == -9);
    CHECK(f.Call(212, {0x30000, uid, gid}) == -14);
    f.vfs.PutFile("/system/owned", {}, false);
    f.WriteString(0x20000, "/system/owned");
    CHECK(f.Call(212, {0x20000, uid + 1, gid + 1}) == -30);
    const auto ro = f.vfs.Open("/system/owned", {.read = true});
    CHECK(f.Call(207, {static_cast<std::uint32_t>(ro), UINT32_MAX, UINT32_MAX}) == -30);
    CHECK(f.ledger.Unimplemented().empty());  // All four new numbers reached implemented handlers.
    CHECK(f.Call(182, {}) == -38);
    CHECK(f.Call(95, {}) == -38);
    REQUIRE(f.ledger.Unimplemented().size() == 2);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.arm.182");
    CHECK(f.ledger.Unimplemented()[1].id == "syscall.arm.95");
}

TEST_CASE("ARM chown shares VFS group metadata across path fd aliases and directory descriptors") {
    MetadataSyscallFixture f;
    const auto uid = f.dispatcher.identity.user_id;
    f.vfs.SetApplicationOwner("/data/app", uid);
    f.vfs.PutFile("/data/app/file", {}, true);
    f.vfs.CreateDirectory("/data/app/dir");
    const auto dir = f.vfs.OpenDirectory("/data/app/dir");
    // Seed a previous group using ordinary credentials whose egid differs from fsuid.
    f.vfs.Chown("/data/app/file", UINT32_MAX, uid + 1, uid, uid + 1);
    CHECK(f.vfs.Stat("/data/app/file").gid == uid + 1);
    f.WriteString(0x20000, "/data/app/file");
    CHECK(f.Call(212, {0x20000, UINT32_MAX, uid + 1}) == 0);  // Current gid is always allowed for owner.
    CHECK(f.Call(198, {0x20000, UINT32_MAX, uid}) == 0);
    CHECK(f.vfs.Stat("/data/app/file").gid == uid);
    f.vfs.Chown("/data/app/dir", UINT32_MAX, uid + 1, uid, uid + 1);
    CHECK(f.vfs.DescriptorInfo(dir).gid == uid + 1);
    CHECK(f.Call(207, {static_cast<std::uint32_t>(dir), UINT32_MAX, uid}) == 0);
    CHECK(f.vfs.Stat("/data/app/dir").gid == uid);
}

TEST_CASE("ARM flock validates commands access and mandatory-lock accounting in kernel order") {
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/locks", {}, true);
    const auto fd = static_cast<std::uint32_t>(f.vfs.Open("/data/locks", {.read = true}));
    for (const auto command : {0U, 3U, 4U, 7U, 9U, 16U, 64U, 0x80000000U}) {
        CHECK(f.Call(143, {fd, command}) == -22);
        CHECK(f.Call(143, {999, command}) == -9);
    }
    CHECK(f.Call(143, {fd, 2}) == 0);  // EX does not require write access.
    CHECK(f.Call(143, {fd, 6}) == 0);
    CHECK(f.Call(143, {fd, 12}) == 0);
    CHECK(f.Call(143, {fd, 8}) == 0);
    CHECK(f.Call(143, {999, 32}) == -9);
    CHECK(f.ledger.Unimplemented().empty());
    for (const auto command : {32U, 36U, 48U, 96U, 0xffffffffU})
        CHECK(f.Call(143, {fd, command}) == -38);
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.flock.mand");
    auto endpoint = std::make_shared<ogplay::runtime::VfsStreamEndpoint>();
    const auto neither = static_cast<std::uint32_t>(f.vfs.OpenStreamEndpoint(endpoint, {}));
    CHECK(f.Call(143, {neither, 1}) == -9);
    CHECK(f.Call(143, {neither, 3}) == -9);  // Access check precedes EINVAL.
    CHECK(f.Call(143, {neither, 8}) == 0);
    CHECK(f.Call(143, {neither, 32}) == -38);  // MAND bypasses the access check.
    CHECK(f.Call(6, {fd}) == 0);
    CHECK(f.Call(143, {fd, 8}) == -9);
}

TEST_CASE("ARM flock shares the VFS table and reports immediate calls as idle") {
    using namespace ogplay::runtime;
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/locks", {}, true);
    const auto a = f.vfs.Open("/data/locks", {.read = true});
    const auto b = f.vfs.Open("/data/locks", {.read = true});
    REQUIRE(f.vfs.Flock(a, VfsFlockOperation::shared, true).error == 0);
    A32SyscallFrame frame;
    frame.number = 143;
    frame.thread_id = 1;
    frame.arguments = {static_cast<std::uint32_t>(b), 5};
    auto result = f.dispatcher.DispatchOutcome(frame);
    CHECK(result.return_value == 0);
    CHECK(result.progress == SupervisorCallProgress::handled_idle);
    frame.arguments[1] = 6;
    result = f.dispatcher.DispatchOutcome(frame);
    CHECK(result.return_value == -11);
    CHECK(result.progress == SupervisorCallProgress::handled_idle);
    CHECK(f.Call(143, {static_cast<std::uint32_t>(a), 8}) == 0);
    CHECK(f.vfs.Flock(b, VfsFlockOperation::exclusive, true).error == 0);
    const auto copy = static_cast<std::uint32_t>(f.vfs.Duplicate(b));
    CHECK(f.Call(143, {copy, 6}) == 0);
    CHECK(f.Call(143, {copy, 8}) == 0);
    CHECK(f.Call(143, {static_cast<std::uint32_t>(a), 6}) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM flock blocking acquisition reports advanced only after residing in the wait") {
    using namespace ogplay::runtime;
    MetadataSyscallFixture f;
    f.vfs.PutFile("/data/locks", {}, true);
    const auto a = f.vfs.Open("/data/locks", {.read = true});
    const auto b = f.vfs.Open("/data/locks", {.read = true});
    REQUIRE(f.vfs.Flock(a, VfsFlockOperation::exclusive, true).error == 0);
    A32SyscallFrame frame;
    frame.number = 143;
    frame.thread_id = 1;
    frame.arguments = {static_cast<std::uint32_t>(b), 2};
    auto blocked = std::async(std::launch::async, [&] { return f.dispatcher.DispatchOutcome(frame); });
    CHECK(blocked.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    f.vfs.Close(a);
    REQUIRE(blocked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto result = blocked.get();
    CHECK(result.return_value == 0);
    CHECK(result.progress == SupervisorCallProgress::handled_advanced);
}

TEST_CASE("ARM flock wait observes masked pending signals and lifecycle exit without restart") {
    using namespace ogplay::runtime;
    MetadataSyscallFixture f;
    GuestThreadLifecycle lifecycle;
    lifecycle.Register(1);
    // Bind after file handlers to verify they observe the shared signal binding.
    BindAndroidSignalSyscalls(f.dispatcher, f.memory, &lifecycle);
    bool signal = true;
    SUBCASE("unmasked pending signal with SA_RESTART") {}
    SUBCASE("thread exit request") {
        signal = false;
    }
    if (signal) {
        f.memory.Write32(GuestAddress{0x20200}, 0x1234);      // Guest handler, never delivered in this test.
        f.memory.Write32(GuestAddress{0x20204}, 0x10000000);  // SA_RESTART does not restart flock.
        REQUIRE(f.Call(174, {10, 0x20200, 0, 8}) == 0);
        f.dispatcher.signal_binding->runtime->SetMask(1, 1U << 9);
        REQUIRE(f.Call(268, {1000, 1, 10}) == 0);
    }
    f.vfs.PutFile("/data/locks", {}, true);
    const auto a = f.vfs.Open("/data/locks", {.read = true});
    const auto b = f.vfs.Open("/data/locks", {.read = true});
    REQUIRE(f.vfs.Flock(a, VfsFlockOperation::exclusive, true).error == 0);
    A32SyscallFrame frame;
    frame.number = 143;
    frame.thread_id = 1;
    frame.arguments = {static_cast<std::uint32_t>(b), 2};
    auto blocked = std::async(std::launch::async, [&] { return f.dispatcher.DispatchOutcome(frame); });
    CHECK(blocked.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    if (signal)
        f.dispatcher.signal_binding->runtime->SetMask(1, 0);
    else
        lifecycle.RequestExit(1, 0);
    REQUIRE(blocked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto result = blocked.get();
    CHECK(result.return_value == -4);
    CHECK(result.progress == SupervisorCallProgress::handled_advanced);
    const auto immediate = f.dispatcher.DispatchOutcome(frame);
    CHECK(immediate.return_value == -4);
    CHECK(immediate.progress == SupervisorCallProgress::handled_idle);
    CHECK(f.vfs.Flock(a, VfsFlockOperation::unlock, true).error == 0);
    CHECK(f.dispatcher.DispatchOutcome(frame).return_value == 0);  // No conflict wins over pending interruption.
}

TEST_CASE("ARM flock owner deadline ends contention without acquiring or accounting a lock") {
    using namespace ogplay::runtime;
    MetadataSyscallFixture f;
    auto dispatcher = CreateAndroidArmSyscallDispatcher(f.ledger);
    auto limit = std::chrono::milliseconds(20);
    std::size_t accounted{};
    BindAndroidFileSyscalls(dispatcher, f.vfs, f.memory, {},
                            {.wait_limit = [&](std::uint64_t) { return std::optional{limit}; },
                             .account_timeout = [&](auto, auto) { ++accounted; }});
    f.vfs.PutFile("/data/locks", {}, true);
    const auto a = f.vfs.Open("/data/locks", {.read = true});
    const auto b = f.vfs.Open("/data/locks", {.read = true});
    REQUIRE(f.vfs.Flock(a, VfsFlockOperation::exclusive, true).error == 0);
    A32SyscallFrame frame;
    frame.number = 143;
    frame.thread_id = 1;
    frame.arguments = {static_cast<std::uint32_t>(b), 2};
    auto result = dispatcher.DispatchOutcome(frame);
    CHECK(result.return_value == -110);
    CHECK(result.progress == SupervisorCallProgress::handled_advanced);
    limit = std::chrono::milliseconds(0);
    result = dispatcher.DispatchOutcome(frame);
    CHECK(result.return_value == -110);
    CHECK(result.progress == SupervisorCallProgress::handled_idle);
    CHECK(accounted == 0);
    CHECK(f.vfs.Flock(a, VfsFlockOperation::unlock, true).error == 0);
    CHECK(f.vfs.Flock(a, VfsFlockOperation::exclusive, true).error == 0);
}
