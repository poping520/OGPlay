#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <future>
#include <span>
#include <string>
#include <thread>
#include <vector>
#include "ogplay/runtime/syscall/syscall.h"
#include "ogplay/runtime/execution/guest_thread_runner.h"

TEST_CASE("SBX-16 file mmap snapshots offsets EOF and package windows") {
    for (const auto flags : {1U, 2U}) {
        ogplay::base::CapabilityLedger ledger;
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
    ogplay::base::CapabilityLedger ledger;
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
    ogplay::base::CapabilityLedger ledger;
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

TEST_CASE("SBX-16 shared mappings follow node mutations and retain identity across splits") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    AddressSpace memory;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<std::byte> contents(12288, std::byte{0x42});
    vfs.PutFile("/file", contents, true);
    vfs.PutFile("/other", contents, true);
    vfs.AddPathAlias("/alias", "/file");
    const auto fd = vfs.Open("/file", {.read = true});
    const auto writer = vfs.Open("/alias", {.write = true});
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    const auto& api = dispatcher.memory_mappings;
    const auto base = static_cast<std::uint32_t>(api.map({GuestAddress{0}, 12288, 1, 1, fd, 0}));
    REQUIRE(base == 0xb6ffd000U);
    vfs.Close(fd);
    CHECK(vfs.Write(writer, std::array{std::byte{0x51}}) == 1);
    CHECK(memory.Read8(GuestAddress{base}) == 0x51);
    CHECK(vfs.WriteAt(writer, 8192, std::array{std::byte{0x52}}) == 1);
    CHECK(memory.Read8(GuestAddress{base + 8192}) == 0x52);
    // Replacing the name does not rebind an existing mapping or descriptor.
    vfs.Rename("/other", "/file");
    vfs.Rename("/file", "/new");
    CHECK(vfs.WriteAt(writer, 1, std::array{std::byte{0x53}}) == 1);
    CHECK(memory.Read8(GuestAddress{base + 1}) == 0x53);
    CHECK(api.map({GuestAddress{base + 4096}, 4096, 3, 0x32, -1, 0}) == base + 4096);
    CHECK(api.unmap(GuestAddress{base}, 4096) == 0);
    CHECK(vfs.WriteAt(writer, 8193, std::array{std::byte{0x54}}) == 1);
    CHECK(memory.Read8(GuestAddress{base + 8193}) == 0x54);
    CHECK_NOTHROW(vfs.Truncate(writer, 8193));
    CHECK(memory.Read8(GuestAddress{base + 8193}) == 0);
    CHECK(api.unmap(GuestAddress{base + 8192}, 4096) == 0);
    CHECK(ledger.Unimplemented().empty());
}

TEST_CASE("SBX-16 file mapping errors are explicit accounted and preserve addresses") {
    ogplay::base::CapabilityLedger ledger;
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
    ogplay::base::CapabilityLedger ledger;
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

    // Descriptor writes refresh only their byte range; overlapping writable views still need aliases.
    const auto writer = vfs.Open("/pool", {.read = true, .write = true});
    const std::array one{std::byte{1}};
    CHECK(vfs.WriteAt(writer, 0, one) == 1);
    CHECK(memory.Read8(ogplay::memory::GuestAddress{base}) == 1);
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

TEST_CASE("VFS-05 file mapping descriptions preserve identity offsets and splits") {
    for (const auto flags : {1U, 2U}) {
        ogplay::base::CapabilityLedger ledger;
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

namespace {
using namespace ogplay::memory;
using namespace ogplay::runtime;

struct FileMappingFixture {
    ogplay::base::CapabilityLedger ledger;
    AddressSpace memory;
    VirtualFileSystem vfs;
    A32SyscallDispatcher dispatcher{CreateAndroidArmSyscallDispatcher(ledger)};

    explicit FileMappingFixture(VfsConfig config = {}) : vfs(config) {
        BindAndroidMemorySyscalls(dispatcher, memory);
        BindAndroidFileSyscalls(dispatcher, vfs, memory);
    }

    std::int32_t Call(std::uint32_t number, std::array<std::uint32_t, 6> arguments) {
        A32SyscallFrame frame{};
        frame.number = number;
        std::ranges::copy(arguments, frame.arguments.begin());
        return dispatcher.Dispatch(frame);
    }

    GuestAddress Map(std::int32_t fd, std::uint32_t size, std::uint32_t prot = 1, std::uint32_t offset = 0,
                     std::uint32_t flags = 1) {
        const auto result = dispatcher.memory_mappings.map({GuestAddress{0}, size, prot, flags, fd, offset});
        REQUIRE(result >= 0);
        return GuestAddress{static_cast<std::uint32_t>(result)};
    }

    std::int32_t File(std::size_t size) {
        vfs.PutFile("/file", std::vector<std::byte>(size, std::byte{0x42}), true);
        return vfs.Open("/file", {.read = true, .write = true});
    }
};
}  // namespace

TEST_CASE("shared file mapping reads pwrite growth beyond original EOF and reports Linux SIGBUS") {
    FileMappingFixture f;
    const auto fd = f.File(4099);
    const auto base = f.Map(fd, 1024 * 1024);
    CHECK(f.memory.Read8(base.Add(4098)) == 0x42);
    CHECK(f.memory.Read8(base.Add(4099)) == 0);
    CHECK_THROWS_AS((void)f.memory.Read8(base.Add(8192)), MemoryFault);
    CHECK(f.vfs.WriteAt(fd, 13, std::array{std::byte{0x51}}) == 1);
    CHECK(f.memory.Read8(base.Add(13)) == 0x51);
    CHECK(f.vfs.WriteAt(fd, 12289, std::array{std::byte{0x62}}) == 1);
    CHECK(f.memory.Read8(base.Add(8192)) == 0);
    CHECK(f.memory.Read8(base.Add(12289)) == 0x62);
    CHECK(f.memory.Read8(base.Add(12290)) == 0);
    CHECK_THROWS_AS((void)f.memory.Read8(base.Add(16384)), MemoryFault);
    const auto detail = f.dispatcher.memory_mappings.fault_detail(base.Add(16384));
    CHECK(detail.find("file mapping access beyond EOF (Linux SIGBUS)") != std::string::npos);
    CHECK(detail.find("path=/file offset=16384") != std::string::npos);
    CHECK(f.dispatcher.memory_mappings.fault_detail(base).empty());
    // The shared native formatter includes the EOF explanation as well as the CPU fault.
    ogplay::cpu::RunResult stopped{.pc = GuestAddress{0}};
    stopped.reason = ogplay::cpu::RunStopReason::memory_fault;
    stopped.fault = ogplay::cpu::CpuFault{base.Add(16384), AccessType::read, FaultReason::permission_denied, 1};
    const auto report =
        DescribeA32GuestStop(stopped, ogplay::cpu::A32State{}, f.memory, {}, f.dispatcher.memory_mappings.fault_detail);
    CHECK(report.find(detail) != std::string::npos);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("empty shared file mapping accepts LMDB meta writes and offsets wholly beyond EOF") {
    FileMappingFixture f;
    const auto fd = f.File(0);
    const auto base = f.Map(fd, 1024 * 1024);
    CHECK_THROWS_AS((void)f.memory.Read8(base), MemoryFault);
    std::vector<std::byte> meta(4096, std::byte{0x12});
    CHECK(f.vfs.WriteAt(fd, 0, meta) == meta.size());
    meta[0] = std::byte{0x34};
    CHECK(f.vfs.WriteAt(fd, 4096, meta) == meta.size());
    CHECK(f.memory.Read8(base) == 0x12);
    CHECK(f.memory.Read8(base.Add(4096)) == 0x34);
    CHECK_THROWS_AS((void)f.memory.Read8(base.Add(8192)), MemoryFault);
    const auto distant = f.Map(fd, 4096, 1, 512);
    CHECK_THROWS_AS((void)f.memory.Read8(distant), MemoryFault);
    f.vfs.Truncate(fd, 513 * 4096);
    CHECK(f.memory.Read8(distant) == 0);
    CHECK(f.vfs.WriteAt(fd, 512 * 4096, std::array{std::byte{0x55}}) == 1);
    CHECK(f.memory.Read8(distant) == 0x55);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("shared file mapping truncation gates pages clears partial tails and restores latest protections") {
    FileMappingFixture f;
    const auto fd = f.File(3 * 4096);
    const auto base = f.Map(fd, 5 * 4096, 3);
    f.memory.Write8(base.Add(8192), 0x67);
    f.vfs.Truncate(fd, 4099);
    CHECK(f.memory.Read8(base.Add(4098)) == 0x42);
    CHECK(f.memory.Read8(base.Add(4099)) == 0);
    CHECK_THROWS_AS((void)f.memory.Read8(base.Add(8192)), MemoryFault);
    CHECK(f.Call(125, {base.Add(8192).Value(), 3 * 4096, 1}) == 0);
    CHECK_THROWS_AS((void)f.memory.Read8(base.Add(8192)), MemoryFault);
    f.vfs.Truncate(fd, 4 * 4096 + 3);
    CHECK(f.memory.Read8(base.Add(8192)) == 0);
    CHECK(f.memory.Read8(base.Add(4099)) == 0);
    CHECK_THROWS_AS(f.memory.Write8(base.Add(8192), 1), MemoryFault);
    CHECK(f.vfs.WriteAt(fd, 8192, std::array{std::byte{0x7a}}) == 1);
    CHECK(f.memory.Read8(base.Add(8192)) == 0x7a);
    const auto truncated = f.vfs.Open("/file", {.write = true, .truncate = true});
    CHECK(f.vfs.DescriptorInfo(truncated).size == 0);
    CHECK_THROWS_AS((void)f.memory.Read8(base), MemoryFault);
    f.vfs.Truncate(truncated, 4096);
    CHECK(f.memory.Read8(base) == 0);
    CHECK(f.Call(144, {base.Value(), 5 * 4096, 4}) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("shared file mapping fd writes preserve neighbouring mapped stores without rollback") {
    FileMappingFixture f;
    const auto fd = f.File(8192);
    const auto base = f.Map(fd, 12288, 3);
    f.memory.Write8(base, 0x11);
    f.memory.Write8(base.Add(200), 0x22);
    CHECK(f.vfs.WriteAt(fd, 100, std::array{std::byte{0x33}}) == 1);
    CHECK(f.memory.Read8(base) == 0x11);
    CHECK(f.memory.Read8(base.Add(100)) == 0x33);
    CHECK(f.memory.Read8(base.Add(200)) == 0x22);
    f.memory.Write8(base.Add(101), 0x44);
    CHECK(f.vfs.Write(fd, std::array{std::byte{0x55}}) == 1);
    CHECK(f.memory.Read8(base) == 0x55);
    CHECK(f.Call(144, {base.Value(), 12288, 4}) == 0);
    std::array<std::byte, 201> stored{};
    REQUIRE(f.vfs.ReadAt(fd, 0, stored) == stored.size());
    CHECK(stored[0] == std::byte{0x55});
    CHECK(stored[100] == std::byte{0x33});
    CHECK(stored[101] == std::byte{0x44});
    CHECK(stored[200] == std::byte{0x22});
    f.vfs.Rename("/file", "/renamed");
    CHECK(f.vfs.WriteAt(fd, 100, std::array{std::byte{0x66}}) == 1);
    CHECK(f.memory.Read8(base.Add(100)) == 0x66);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("file mapping PROT_NONE write-only and mprotect follow fd modes without opening EOF gates") {
    FileMappingFixture f;
    const auto fd = f.File(4096);
    const auto ro = f.vfs.Open("/file", {.read = true});
    const auto base = f.Map(fd, 8192, 0);
    CHECK_THROWS_AS((void)f.memory.Read8(base), MemoryFault);
    CHECK(f.Call(125, {base.Value(), 8192, 2}) == 0);
    f.memory.Write8(base, 0x56);
    CHECK(f.memory.Read8(base) == 0x56);  // ARM write implies read.
    CHECK_THROWS_AS((void)f.memory.Read8(base.Add(4096)), MemoryFault);
    CHECK(f.Call(144, {base.Value(), 8192, 4}) == 0);
    std::array<std::byte, 1> stored{};
    CHECK(f.vfs.ReadAt(ro, 0, stored) == 1);
    CHECK(stored[0] == std::byte{0x56});
    CHECK(f.Call(125, {base.Value(), 4096, 4}) == -38);
    CHECK(f.dispatcher.memory_mappings.unmap(base, 8192) == 0);
    const auto readonly = f.Map(ro, 8192, 0);
    CHECK(f.Call(125, {readonly.Value(), 8192, 2}) == -13);
    CHECK_THROWS_AS((void)f.memory.Read8(readonly), MemoryFault);
    CHECK(f.dispatcher.memory_mappings.unmap(readonly, 8192) == 0);
    const auto writeonly = f.Map(fd, 4096, 2);
    f.memory.Write8(writeonly, 0x61);
    CHECK(f.memory.Read8(writeonly) == 0x61);
    CHECK(f.dispatcher.memory_mappings.unmap(writeonly, 4096) == 0);
    // Overlapping RO views are permitted, but cannot turn into writable aliases.
    const auto a = f.Map(fd, 4096);
    const auto b = f.Map(ro, 4096);
    CHECK(f.Call(125, {a.Value(), 4096, 3}) == -38);
    CHECK(f.vfs.WriteAt(fd, 0, std::array{std::byte{0x71}}) == 1);
    CHECK(f.memory.Read8(a) == 0x71);
    CHECK(f.memory.Read8(b) == 0x71);
}

TEST_CASE("msync accepts anonymous shmem and private mappings invalidates unlocked pages and writes past holes") {
    FileMappingFixture f;
    const auto fd = f.File(4096);
    const auto anonymous = f.Map(-1, 4096, 3, 0, 0x22);
    const auto shmem = f.Map(-1, 4096, 3, 0, 0x21);
    const auto priv = f.Map(fd, 4096, 3, 0, 2);
    for (const auto base : {anonymous, shmem, priv}) {
        CHECK(f.Call(144, {base.Value(), 4096, 4}) == 0);
        CHECK(f.Call(144, {base.Value(), 4096, 6}) == 0);
        CHECK(f.Call(150, {base.Value(), 4096}) == 0);
        CHECK(f.Call(144, {base.Value(), 4096, 6}) == -16);
        CHECK(f.Call(151, {base.Value(), 4096}) == 0);
    }
    constexpr std::uint32_t address = 0x61000000;
    REQUIRE(f.dispatcher.memory_mappings.map({GuestAddress{address}, 4096, 3, 0x11, fd, 0}) == address);
    f.memory.Write8(GuestAddress{address}, 0x78);
    CHECK(f.Call(144, {address - 4096, 3 * 4096, 4}) == -12);
    // Read the lease directly so a VFS read barrier cannot disguise a missing msync writeback.
    const auto node = f.vfs.CaptureMappingSource(fd);
    std::array<std::byte, 1> byte{};
    REQUIRE(node.lease->ReadAt(0, byte) == 1);
    CHECK(byte[0] == std::byte{0x78});
    CHECK(f.Call(144, {address, 4096, 5}) == -22);
    CHECK(f.Call(144, {address + 1, 4096, 4}) == -22);
    CHECK(f.Call(144, {address, 0, 2}) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("fd dev zero shared mappings use shmem descriptions and enforce descriptor access modes") {
    FileMappingFixture f;
    const auto device =
        f.vfs.RegisterCharacterDevice("/dev/zero", 0x105,
                                      [](std::span<std::byte> bytes) {
                                          std::ranges::fill(bytes, std::byte{});
                                          return bytes.size();
                                      },
                                      {.discard_writes = true, .zero_page_mapping = true, .seek_returns_zero = true});
    const auto rw = f.vfs.Open("/dev/zero", {.read = true, .write = true});
    const auto ro = f.vfs.Open("/dev/zero", {.read = true});
    const auto wo = f.vfs.Open("/dev/zero", {.write = true});
    const auto base = f.Map(rw, 8192, 3, 12);
    f.memory.Write32(base, 0x12345678);
    std::uint32_t seen{};
    std::thread reader([&] { seen = f.memory.Read32(base); });
    reader.join();
    CHECK(seen == 0x12345678);
    const auto maps = f.dispatcher.memory_mappings.describe();
    REQUIRE(maps.size() == 1);
    CHECK(maps[0].path == "/dev/zero (deleted)");
    CHECK(maps[0].device == 4);
    CHECK(maps[0].offset == 0);
    CHECK(maps[0].shared);
    CHECK(f.dispatcher.memory_mappings.map({GuestAddress{0}, 4096, 2, 1, ro, 0}) == -13);
    CHECK(f.dispatcher.memory_mappings.map({GuestAddress{0}, 4096, 1, 1, wo, 0}) == -13);
    CHECK(f.Call(144, {base.Value(), 8192, 6}) == 0);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("shared file mapping fd refresh and msync serialize across guest threads") {
    FileMappingFixture f;
    const auto fd = f.File(4096);
    const auto base = f.Map(fd, 4096, 3);
    std::atomic<bool> finished{};
    auto writer = std::async(std::launch::async, [&] {
        try {
            bool ok = true;
            for (std::uint32_t i = 1; i <= 200; ++i) {
                const std::array byte{static_cast<std::byte>(i)};
                ok &= f.vfs.WriteAt(fd, 17, byte) == 1;
            }
            finished = true;
            return ok;
        } catch (...) {
            finished = true;
            throw;
        }
    });
    do {
        REQUIRE(f.dispatcher.memory_mappings.sync(base, 4096, 4, 0) == 0);
    } while (!finished);
    REQUIRE(writer.get());
    CHECK(f.memory.Read8(base.Add(17)) == 200);
    const auto source = f.vfs.CaptureMappingSource(fd);
    std::array<std::byte, 1> byte{};
    REQUIRE(source.lease->ReadAt(17, byte) == 1);
    CHECK(byte[0] == std::byte{200});
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("file mapping snapshot budget counts copied bytes and private copies serialize with fd writes") {
    FileMappingFixture f({.resource_memory_budget_bytes = 8192});
    const auto fd = f.File(8192);
    const auto base = f.Map(fd, 1024 * 1024);
    CHECK(f.vfs.IoStatistics().resource_memory_high_water == 8192);
    CHECK(f.dispatcher.memory_mappings.unmap(base, 1024 * 1024) == 0);
    bool write_ok = true;
    std::exception_ptr failure;
    std::jthread writer([&](std::stop_token stop) {
        try {
            std::vector<std::byte> bytes(8192);
            for (unsigned i = 0; !stop.stop_requested(); ++i) {
                std::ranges::fill(bytes, static_cast<std::byte>(i & 255U));
                write_ok &= f.vfs.WriteAt(fd, 0, bytes) == bytes.size();
            }
        } catch (...) {
            failure = std::current_exception();
        }
    });
    bool consistent = true;
    for (unsigned i = 0; i < 10; ++i) {
        const auto copy = f.Map(fd, 8192, 1, 0, 2);
        std::array<std::byte, 8192> bytes{};
        f.memory.Read(copy, bytes);
        consistent &= std::ranges::all_of(bytes, [&](auto value) { return value == bytes[0]; });
        consistent &= f.dispatcher.memory_mappings.unmap(copy, 8192) == 0;
    }
    writer.request_stop();
    writer.join();
    if (failure) std::rethrow_exception(failure);
    CHECK(write_ok);
    CHECK(consistent);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("file mapping publication never exposes readable pages beyond EOF") {
    for (const bool fixed : {false, true}) {
        FileMappingFixture f;
        const auto fd = f.File(4096);
        constexpr std::uint32_t length = 1024 * 1024;
        bool exposed = false;
        bool observed = false;
        auto subscription = f.memory.ObserveMappingChanges([&](const GuestRange& range) {
            if (range.Size() != length) return;
            observed = true;
            try {
                (void)f.memory.Read8(GuestAddress{static_cast<std::uint32_t>(range.EndExclusive() - 1)});
                exposed = true;
            } catch (const MemoryFault&) {
            }
        });
        const auto address = f.dispatcher.memory_mappings.map(
            {GuestAddress{fixed ? 0x61000000U : 0U}, length, 1, fixed ? 0x11U : 1U, fd, 0});
        REQUIRE(address >= 0);
        CHECK(observed);
        CHECK_FALSE(exposed);
        CHECK(f.memory.Read8(GuestAddress{static_cast<std::uint32_t>(address)}) == 0x42);
    }
}
