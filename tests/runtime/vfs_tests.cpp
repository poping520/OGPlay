#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <condition_variable>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/hal/fs.h"

namespace {

struct HostMountFixture final {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("ogplay-host-pool-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    HostMountFixture() { std::filesystem::create_directories(root); }
    ~HostMountFixture() { std::error_code error; std::filesystem::remove_all(root, error); }
    void Put(const std::string& name, const std::string& bytes = "AB") const {
        std::ofstream output(root / name, std::ios::binary | std::ios::trunc);
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(output.good());
    }
};

void ExpectHostErrno(const std::function<void()>& action, const int expected) {
    try { action(); FAIL("host operation unexpectedly succeeded"); }
    catch (const ogplay::runtime::VfsError& error) { CHECK(error.ErrorNumber() == expected); }
}

std::vector<std::byte> ReadLease(
    const std::shared_ptr<const ogplay::runtime::VfsReadLease>& lease) {
    std::vector<std::byte> bytes(static_cast<std::size_t>(lease->Size()));
    REQUIRE(lease->ReadAt(0, bytes) == bytes.size());
    return bytes;
}

}  // namespace

TEST_CASE("VFS-06 character devices read fresh bytes and share descriptor lifetime") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    unsigned calls{};
    auto device = vfs.RegisterReadOnlyCharacterDevice("/dev/urandom", 0x109, [&](auto bytes) {
        ++calls;
        std::ranges::fill(bytes, static_cast<std::byte>(calls));
        return bytes.size();
    });
    CHECK(vfs.Stat("/dev/urandom").is_character_device);
    CHECK(vfs.Stat("/dev/urandom").device_number == 0x109);
    CHECK(vfs.Stat("/dev/urandom").size == 0);
    const auto fd = vfs.Open("/dev/urandom", {.read = true});
    const auto dup = vfs.Duplicate(fd);
    const auto identity = vfs.Stat("/dev/urandom");
    CHECK(identity.inode != 0);
    CHECK(vfs.DescriptorInfo(fd).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(dup).device == identity.device);
    std::array<std::byte, 8192> bytes{};
    for (unsigned i = 1; i <= 4; ++i) {
        CHECK(vfs.Read(i % 2 ? fd : dup, bytes) == bytes.size());
        CHECK(bytes.front() == static_cast<std::byte>(i));
        CHECK(bytes.back() == static_cast<std::byte>(i));
    }
    CHECK(vfs.Read(fd, {}) == 0);
    CHECK(calls == 4);
    const auto fails = [&](auto operation, int expected) {
        try { operation(); FAIL("operation succeeded"); }
        catch (const VfsError& error) { CHECK(error.ErrorNumber() == expected); }
    };
    fails([&] { static_cast<void>(vfs.Seek(fd, 0, VfsSeekWhence::begin)); }, 29);
    fails([&] { static_cast<void>(vfs.ReadAt(fd, 0, bytes)); }, 29);
    fails([&] { static_cast<void>(vfs.CaptureReadLease(fd, 0)); }, 95);
    fails([&] { vfs.Flush(fd); }, 22);
    fails([&] { vfs.Truncate(fd, 0); }, 9);
    fails([&] { static_cast<void>(vfs.Write(fd, bytes)); }, 9);
    fails([&] { static_cast<void>(vfs.Open("/dev/urandom", {.write = true})); }, 13);
    fails([&] { static_cast<void>(vfs.Open("/dev/urandom", {.read = true, .truncate = true})); }, 13);
    fails([&] { vfs.RemoveFile("/dev/urandom"); }, 13);
    vfs.PutFile("/dev/other", bytes, true);
    fails([&] { vfs.Rename("/dev/other", "/dev/urandom"); }, 13);
    vfs.Close(fd);
    const auto reused = vfs.Open("/dev/other", {.read = true});
    CHECK(reused == fd);
    CHECK(vfs.Read(dup, bytes) == bytes.size());
    CHECK(bytes.front() == std::byte{5});
    device.reset();
    fails([&] { static_cast<void>(vfs.Stat("/dev/urandom")); }, 2);
    fails([&] { static_cast<void>(vfs.Read(dup, bytes)); }, 5);
    auto replacement = vfs.RegisterReadOnlyCharacterDevice("/dev/urandom", 0x109,
        [](auto output) { std::ranges::fill(output, std::byte{42}); return output.size(); });
    const auto new_fd = vfs.Open("/dev/urandom", {.read = true});
    CHECK(vfs.DescriptorInfo(new_fd).inode != identity.inode);
    CHECK(vfs.DescriptorInfo(dup).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(new_fd).device_number == identity.device_number);
    CHECK(vfs.Read(new_fd, bytes) == bytes.size());
    CHECK(bytes.front() == std::byte{42});
    fails([&] { static_cast<void>(vfs.Read(dup, bytes)); }, 5);
    vfs.Close(dup);
    vfs.Close(reused);
    vfs.Close(new_fd);
    CHECK(vfs.IoStatistics().resource_memory_bytes == 0);
}

TEST_CASE("VFS-06 writable character devices bypass sandbox storage and retain device restrictions") {
    using namespace ogplay::runtime;
    HostMountFixture root;
    auto sandbox = SandboxStore::Open(root.root / "com.test.devices", "com.test.devices", "com.test.devices");
    VirtualFileSystem vfs;
    const std::array<std::string, 1> writable_roots{"/sdcard"};
    vfs.AttachSandbox(*sandbox, writable_roots);
    auto device =
        vfs.RegisterCharacterDevice("/dev/zero", 0x105,
                                    [](auto bytes) {
                                        std::ranges::fill(bytes, std::byte{0});
                                        return bytes.size();
                                    },
                                    {.discard_writes = true, .zero_page_mapping = true, .seek_returns_zero = true});
    const auto fd = vfs.Open("/dev/zero", {.read = true, .write = true, .create = true, .truncate = true});
    const auto identity = vfs.Stat("/dev/zero");
    std::array<std::byte, 16> bytes{};
    CHECK(vfs.Write(fd, bytes) == bytes.size());
    ExpectHostErrno([&] { static_cast<void>(vfs.ReadAt(fd, 0, bytes)); }, 29);
    ExpectHostErrno([&] { static_cast<void>(vfs.WriteAt(fd, 0, bytes)); }, 29);
    ExpectHostErrno([&] { static_cast<void>(vfs.CaptureReadLease(fd, 0)); }, 95);
    ExpectHostErrno([&] { static_cast<void>(vfs.CaptureMappingSource(fd)); }, 19);
    ExpectHostErrno([&] { vfs.Truncate(fd, 8); }, 22);
    ExpectHostErrno([&] { vfs.RemoveFile("/dev/zero"); }, 13);
    ExpectHostErrno([&] { vfs.Rename("/dev/zero", "/sdcard/moved"); }, 13);
    vfs.PutFile("/sdcard/other", bytes, true);
    ExpectHostErrno([&] { vfs.Rename("/sdcard/other", "/dev/zero"); }, 13);
    ExpectHostErrno([&] { vfs.PutFile("/dev/zero", bytes, true); }, 17);
    CHECK(vfs.DescriptorInfo(fd).size == 0);
    CHECK(vfs.DescriptorInfo(fd).generation == identity.generation);
    CHECK(vfs.ZeroDeviceMappingReadable(fd) == std::optional<bool>{true});
    device.reset();
    ExpectHostErrno([&] { static_cast<void>(vfs.Write(fd, bytes)); }, 5);
    ExpectHostErrno([&] { static_cast<void>(vfs.ZeroDeviceMappingReadable(fd)); }, 5);
    vfs.Close(fd);
    vfs.FlushAll();
    CHECK(sandbox->UsedBytes() == 0);
    CHECK(vfs.IoStatistics().resource_memory_bytes == 0);
}

TEST_CASE("VFS-06 character device errors and short reads propagate") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    unsigned attempt{};
    auto device = vfs.RegisterReadOnlyCharacterDevice("/dev/test", 0, [&](auto bytes) -> std::size_t {
        if (++attempt == 1) throw std::runtime_error("OS random failure");
        if (attempt == 2) throw VfsError(11, "temporarily unavailable");
        if (attempt == 3) return bytes.size() + 1;
        if (attempt == 4) return 2;
        return bytes.size();
    });
    const auto fd = vfs.Open("/dev/test", {.read = true});
    std::array<std::byte, 8> bytes{};
    for (const auto expected : {5, 11, 5}) {
        try { static_cast<void>(vfs.Read(fd, bytes)); FAIL("read succeeded"); }
        catch (const VfsError& error) { CHECK(error.ErrorNumber() == expected); }
    }
    CHECK(vfs.Read(fd, bytes) == 2);
    CHECK(vfs.Read(fd, bytes) == bytes.size());
    vfs.Close(fd);
}

TEST_CASE("VFS-06 device read releases global lock and retirement waits") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    std::promise<void> entered, release;
    auto ready = release.get_future().share();
    auto device = vfs.RegisterReadOnlyCharacterDevice("/dev/test", 0, [&](auto bytes) {
        entered.set_value(); ready.wait(); return bytes.size();
    });
    const auto fd = vfs.Open("/dev/test", {.read = true});
    auto read = std::async(std::launch::async, [&] { std::array<std::byte, 1> b{}; return vfs.Read(fd, b); });
    entered.get_future().wait();
    auto metadata = std::async(std::launch::async, [&] { return vfs.Stat("/dev/test"); });
    const auto metadata_status = metadata.wait_for(std::chrono::seconds(1));
    auto retire = std::async(std::launch::async, [&] { device.reset(); });
    const auto retirement_status = retire.wait_for(std::chrono::milliseconds(20));
    release.set_value();
    CHECK(metadata_status == std::future_status::ready);
    CHECK(retirement_status == std::future_status::timeout);
    CHECK(read.get() == 1);
    retire.get();
    vfs.Close(fd);
}

TEST_CASE("VFS indexes Android paths case insensitively and isolates offsets") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array contents{std::byte{1}, std::byte{2}, std::byte{3}};
    vfs.PutFile("/Assets/Data/Save.BIN", contents, true);
    CHECK(vfs.Stat("/assets/data/save.bin").size == 3);
    const auto first = vfs.Open("/ASSETS/data/SAVE.bin", {.read = true});
    const auto second = vfs.Open("/assets/data/save.bin", {.read = true});
    std::array<std::byte, 2> output{};
    CHECK(vfs.Read(first, output) == 2);
    CHECK(output[0] == std::byte{1});
    CHECK(vfs.Read(second, output) == 2);
    CHECK(output[0] == std::byte{1});
    CHECK(vfs.Seek(first, -1, ogplay::runtime::VfsSeekWhence::current) == 1);
    CHECK(vfs.Read(first, output) == 2);
    CHECK(output[0] == std::byte{2});
    vfs.Close(first);
    vfs.Close(second);
}

TEST_CASE("VFS creates writes truncates and rejects unsafe paths") {
    ogplay::runtime::VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    vfs.CreateDirectory("/data/data");
    vfs.CreateDirectory("/data/data/sample");
    const auto descriptor = vfs.Open(
        "/data/data/sample/save.dat",
        {.read = true, .write = true, .create = true});
    const std::array contents{std::byte{0x41}, std::byte{0x42}};
    CHECK(vfs.Write(descriptor, contents) == 2);
    CHECK(vfs.Seek(descriptor, 0, ogplay::runtime::VfsSeekWhence::begin) == 0);
    std::array<std::byte, 2> output{};
    CHECK(vfs.Read(descriptor, output) == 2);
    CHECK(output == contents);
    vfs.Close(descriptor);
    CHECK(vfs.Stat("/DATA/DATA/SAMPLE/SAVE.DAT").size == 2);

    CHECK_THROWS_AS(static_cast<void>(
                        vfs.Open("/data/../escape", {.read = true})),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("relative", {.read = true})),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_AS(vfs.PutFile("/data/data/sample/SAVE.dat", contents, true),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_AS(vfs.Close(99), ogplay::runtime::VfsError);
}

TEST_CASE("VFS nonblocking regular opens create truncate append and read normally") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    const std::array first{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    const std::array next{std::byte{'x'}, std::byte{'y'}};
    const VfsOpenOptions truncate{.write = true, .create = true, .truncate = true, .non_blocking = true};
    const auto created = vfs.Open("/data/nonblock", truncate);
    CHECK(vfs.DescriptorStatus(created).non_blocking);
    CHECK(vfs.Write(created, first) == first.size());
    vfs.Close(created);
    CHECK(vfs.Stat("/data/nonblock").size == first.size());
    const auto truncated = vfs.Open("/data/nonblock", truncate);
    CHECK(vfs.Stat("/data/nonblock").size == 0);
    CHECK(vfs.Write(truncated, next) == next.size());
    vfs.Close(truncated);
    const auto appended =
        vfs.Open("/data/nonblock", {.write = true, .create = true, .non_blocking = true, .append = true});
    CHECK(vfs.DescriptorStatus(appended).append);
    CHECK(vfs.Write(appended, first) == first.size());
    vfs.Close(appended);
    const auto append_created =
        vfs.Open("/data/append-new", {.write = true, .create = true, .non_blocking = true, .append = true});
    CHECK(vfs.Write(append_created, first) == first.size());
    vfs.Close(append_created);
    CHECK(vfs.Stat("/data/append-new").size == first.size());

    const auto reader = vfs.Open("/data/nonblock", {.read = true, .non_blocking = true});
    const auto duplicate = vfs.Duplicate(reader);
    const auto child = vfs.ForkDescriptorTable(kVfsApplicationDescriptorTable);
    CHECK(vfs.DescriptorStatus(reader).non_blocking);
    CHECK(vfs.DescriptorStatus(duplicate).non_blocking);
    {
        VfsThreadBinding binding(vfs, child);
        CHECK(vfs.DescriptorStatus(reader).non_blocking);
        vfs.SetNonBlocking(duplicate, false);
    }
    CHECK_FALSE(vfs.DescriptorStatus(reader).non_blocking);
    vfs.SetNonBlocking(reader, true);
    const std::array expected{std::byte{'x'}, std::byte{'y'}, std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    std::array<std::byte, expected.size()> bytes{};
    CHECK(vfs.Read(duplicate, bytes) == bytes.size());
    CHECK(bytes == expected);
    CHECK(vfs.Read(reader, bytes) == 0);
    vfs.ReleaseDescriptorTable(child);
    vfs.Close(reader);
    vfs.Close(duplicate);
}

TEST_CASE("VFS nonblocking directories preserve status and enumerate without O_DIRECTORY") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/dir/item", {}, true);
    for (const auto path : {"/", "/data/dir"}) {
        for (const bool directory_flag : {false, true}) {
            for (const bool nonblocking : {false, true}) {
                const auto fd =
                    vfs.Open(path, {.read = true, .directory = directory_flag, .non_blocking = nonblocking});
                const auto status = vfs.DescriptorStatus(fd);
                CHECK(status.read);
                CHECK_FALSE(status.write);
                CHECK(status.directory);
                CHECK(status.non_blocking == nonblocking);
                const auto duplicate = vfs.Duplicate(fd);
                CHECK(vfs.DescriptorStatus(duplicate).non_blocking == nonblocking);
                CHECK(vfs.ReadDirectory(fd, 10) == vfs.ListDirectory(path));
                CHECK(vfs.ReadDirectory(duplicate, 10).empty());
                vfs.Close(fd);
                vfs.Close(duplicate);
            }
        }
    }
}

TEST_CASE("VFS nonblocking opens preserve creation access and directory errors") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/file", {}, true);
    vfs.PutFile("/data/readonly", {}, false);
    vfs.PutFile("/system/file", {}, false);
    vfs.CreateDirectory("/data/dir");
    for (const bool nonblocking : {false, true}) {
        const auto fails = [&](const char* path, VfsOpenOptions options, const int error) {
            options.non_blocking = nonblocking;
            ExpectHostErrno([&] { static_cast<void>(vfs.Open(path, options)); }, error);
        };
        fails("/data/file", {.write = true, .create = true, .truncate = true, .exclusive = true}, 17);
        fails("/system/file", {.write = true}, 30);
        fails("/system/new", {.write = true, .create = true}, 30);
        fails("/data/readonly", {.write = true}, 13);
        fails("/data/missing", {.read = true}, 2);
        fails("/data/absent/new", {.write = true, .create = true}, 2);
        fails("/data/file/new", {.write = true, .create = true}, 20);
        fails("/data/dir", {.write = true, .create = true}, 21);
        fails("/", {.write = true}, 21);
        fails("/data/file", {.read = true, .directory = true}, 20);
        fails("/data/dir", {.read = true, .write = true, .directory = true}, 22);
        fails("/data/dir", {.read = true, .create = true, .directory = true}, 22);
        fails("/data/dir", {.read = true, .truncate = true, .directory = true}, 22);
        fails("/data/dir", {.read = true, .directory = true, .append = true}, 22);
    }
}

TEST_CASE("VFS file creation requires a directory at the resolved parent path") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.AddPathAlias("/mnt/sdcard", "/sdcard");
    const std::array entries{VfsMountEntry{"data/assets/base.dat", {std::byte{1}}}};
    vfs.Mount(VfsSource::obb, "/sdcard", entries);
    const auto create = [&](const char* path) { return vfs.Open(path, {.write = true, .create = true}); };

    ExpectHostErrno([&] { (void)create("/mnt/sdcard/data/missing/new.dat"); }, 2);
    ExpectHostErrno([&] { (void)create("/mnt/sdcard/data/assets/base.dat/new.dat"); }, 20);
    ExpectHostErrno([&] { (void)vfs.Stat("/sdcard/data/missing"); }, 2);
    CHECK(vfs.ListDirectory("/sdcard/data/assets") == std::vector<VfsDirectoryEntry>{{"base.dat", false}});
    vfs.Close(create("/mnt/sdcard/data/assets/new.dat"));
    CHECK(vfs.Stat("/sdcard/data/assets/new.dat").size == 0);
}

TEST_CASE("VFS exclusive creation chooses one winner without truncating existing bytes") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    std::atomic<unsigned> created{}, exists{}, unexpected{};
    std::vector<std::jthread> workers;
    for (unsigned i = 0; i < 8; ++i) workers.emplace_back([&] {
        try {
            const auto fd = vfs.Open("/once", {.write = true, .create = true, .exclusive = true});
            vfs.Close(fd);
            ++created;
        } catch (const VfsError& error) {
            if (error.ErrorNumber() == 17) ++exists;
            else ++unexpected;
        }
    });
    workers.clear();
    CHECK(created == 1);
    CHECK(exists == 7);
    CHECK(unexpected == 0);
    const auto fd = vfs.Open("/once", {.write = true});
    const std::array bytes{std::byte{42}};
    CHECK(vfs.Write(fd, bytes) == 1);
    vfs.Close(fd);
    ExpectHostErrno([&] { (void)vfs.Open("/once", {.write = true, .create = true, .truncate = true, .exclusive = true}); }, 17);
    CHECK(vfs.Stat("/once").size == 1);
}

TEST_CASE("VFS resolves relative paths from an explicit working directory") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array contents{std::byte{0x31}, std::byte{0x32}};
    vfs.PutFile("/sdcard/game/data/config.bin", contents, false);
    CHECK(vfs.WorkingDirectory() == "/");
    CHECK_THROWS_AS(
        static_cast<void>(vfs.Open("./data/config.bin", {.read = true})),
        ogplay::runtime::VfsError);

    vfs.SetWorkingDirectory("/SDCARD/game/./");
    CHECK(vfs.WorkingDirectory() == "/SDCARD/game");
    CHECK(vfs.CanonicalPath(".") == "/sdcard/game");
    const auto descriptor = vfs.Open("./data/CONFIG.bin", {.read = true});
    std::array<std::byte, 2> output{};
    CHECK(vfs.Read(descriptor, output) == output.size());
    CHECK(output == contents);
    vfs.Close(descriptor);
    CHECK_THROWS_AS(vfs.SetWorkingDirectory("relative"),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_AS(
        static_cast<void>(vfs.Open("../escape.bin", {.read = true})),
        ogplay::runtime::VfsError);
}

TEST_CASE("VFS-11 data paths resolve parent segments inside the guest namespace") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    const std::array bytes{std::byte{0x42}, std::byte{0x24}};
    vfs.PutFile("/sdcard/game/data/models/creatures/mesh.bin", bytes, false);
    vfs.PutFile("/sdcard/game/data/interface/sprite.bin", bytes, false);
    vfs.SetWorkingDirectory("/sdcard/game");
    vfs.AddPathAlias("/assets", "/sdcard/game/data/models");
    for (const auto path :
         {"data/models/creatures/../../interface/SPRITE.bin", "/../../sdcard/game/data/models/../interface/sprite.bin",
          "/assets/../interface/sprite.bin"}) {
        const auto fd = vfs.Open(path, {.read = true});
        std::array<std::byte, 2> actual{};
        CHECK(vfs.Read(fd, actual) == actual.size());
        CHECK(actual == bytes);
        CHECK(vfs.Stat(path).size == bytes.size());
        CHECK(vfs.CanonicalPath(path) == "/sdcard/game/data/interface/sprite.bin");
        vfs.Close(fd);
    }
    ExpectHostErrno([&] { (void)vfs.Open("data/missing/../interface/sprite.bin", {.read = true}); }, 2);
    ExpectHostErrno([&] { (void)vfs.Open("data/interface/sprite.bin/../sprite.bin", {.read = true}); }, 20);
    ExpectHostErrno([&] { (void)vfs.Open("data/bad\\name/../interface/sprite.bin", {.read = true}); }, 22);
    ExpectHostErrno([&] { (void)vfs.Open("data/models/../interface/sprite.bin", {.write = true}); }, 13);
    CHECK(vfs.WorkingDirectory() == "/sdcard/game");
}

TEST_CASE("VFS-11 parent segments cannot escape a host backing mount") {
    using namespace ogplay::runtime;
    HostMountFixture host;
    std::filesystem::create_directory(host.root / "mounted");
    host.Put("mounted/inside.bin", "IN");
    host.Put("outside.bin", "OUT");
    VirtualFileSystem vfs;
    vfs.MountHostDirectory("/sdcard/data", host.root / "mounted");
    const auto fd = vfs.Open("/sdcard/data/../data/inside.bin", {.read = true});
    std::array<std::byte, 2> actual{};
    CHECK(vfs.Read(fd, actual) == actual.size());
    CHECK(actual == std::array{std::byte{'I'}, std::byte{'N'}});
    vfs.Close(fd);
    ExpectHostErrno([&] { (void)vfs.Open("/sdcard/data/../outside.bin", {.read = true}); }, 2);
    ExpectHostErrno([&] { (void)vfs.Open("/sdcard/data/../../outside.bin", {.read = true}); }, 2);
}

TEST_CASE("VFS enforces read only files and descriptor access modes") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array contents{std::byte{7}};
    vfs.PutFile("/assets/read-only.bin", contents, false);
    CHECK_THROWS_AS(static_cast<void>(
                        vfs.Open("/assets/read-only.bin", {.write = true})),
                    ogplay::runtime::VfsError);
    const auto descriptor =
        vfs.Open("/assets/read-only.bin", {.read = true});
    CHECK_THROWS_AS(static_cast<void>(vfs.Write(descriptor, contents)),
                    ogplay::runtime::VfsError);
    vfs.Close(descriptor);
}

TEST_CASE("VFS read-only runtime files read through caller-owned bytes") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<std::byte> owner{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    std::size_t reads{};
    vfs.PutReadOnlyFile("/data/app/sample-1.apk", owner.size(),
                        [&](const std::uint64_t offset, const std::span<std::byte> destination) {
                            ++reads;
                            const auto count = std::min<std::size_t>(destination.size(), owner.size() - offset);
                            std::copy_n(owner.begin() + static_cast<std::ptrdiff_t>(offset), count,
                                        destination.begin());
                            return count;
                        });
    const auto info = vfs.Stat("/data/app/sample-1.apk");
    CHECK(info.size == owner.size());
    CHECK_FALSE(info.writable);
    CHECK(info.source == ogplay::runtime::VfsSource::runtime);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/data/app/sample-1.apk", {.write = true})), ogplay::runtime::VfsError);
    CHECK_THROWS_AS(vfs.PutReadOnlyFile("/data/app/sample-1.apk", 1,
                                        [](std::uint64_t, std::span<std::byte>) { return std::size_t{}; }),
                    ogplay::runtime::VfsError);

    const auto descriptor = vfs.Open("/data/app/sample-1.apk", {.read = true});
    std::array<std::byte, 2> head{};
    CHECK(vfs.Read(descriptor, head) == head.size());
    CHECK(head == std::array{std::byte{1}, std::byte{2}});
    std::array<std::byte, 1> tail{};
    CHECK(vfs.ReadAt(descriptor, 3, tail) == tail.size());
    CHECK(tail[0] == std::byte{4});
    CHECK(ReadLease(vfs.CaptureReadLease(descriptor, 1, 2)) == std::vector{std::byte{2}, std::byte{3}});
    vfs.Close(descriptor);
    CHECK(reads == 3);
    CHECK(vfs.IoStatistics().full_materialized_bytes == 0);
}

TEST_CASE("VFS mounts APK OBB and external files through one index") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<ogplay::runtime::VfsMountEntry> apk{
        {"Textures/Hero.bin", {std::byte{1}}}};
    const std::vector<ogplay::runtime::VfsMountEntry> obb{
        {"Levels/One.bin", {std::byte{2}}}};
    const std::vector<ogplay::runtime::VfsMountEntry> external{
        {"Save/Profile.dat", {std::byte{3}}}};
    vfs.Mount(ogplay::runtime::VfsSource::apk, "/apk", apk);
    vfs.Mount(ogplay::runtime::VfsSource::obb, "/obb/main", obb);
    vfs.Mount(ogplay::runtime::VfsSource::external, "/sdcard/game",
              external);
    CHECK(vfs.Stat("/APK/textures/HERO.BIN").source ==
          ogplay::runtime::VfsSource::apk);
    CHECK(vfs.Stat("/obb/main/levels/one.bin").source ==
          ogplay::runtime::VfsSource::obb);
    CHECK_FALSE(vfs.Stat("/apk/textures/hero.bin").writable);
    CHECK(vfs.Stat("/SDCARD/GAME/save/profile.dat").writable);
    const auto writable = vfs.Open(
        "/sdcard/game/save/profile.dat", {.write = true});
    const std::array replacement{std::byte{9}};
    CHECK(vfs.Write(writable, replacement) == 1);
    vfs.Close(writable);
}

TEST_CASE("VFS path aliases share mounted nodes") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array contents{std::byte{0x41}};
    vfs.PutFile("/sdcard/game/data.bin", contents, true);
    vfs.AddPathAlias("/storage/emulated/0", "/sdcard");

    CHECK(vfs.Stat("/storage/emulated/0/game/data.bin").size == 1);
    const auto writer = vfs.Open(
        "/storage/emulated/0/game/data.bin", {.write = true});
    const std::array replacement{std::byte{0x52}};
    CHECK(vfs.Write(writer, replacement) == 1);
    vfs.Close(writer);
    const auto descriptor = vfs.Open("/sdcard/game/data.bin", {.read = true});
    std::array<std::byte, 1> read{};
    CHECK(vfs.Read(descriptor, read) == 1);
    CHECK(read == replacement);
    vfs.Close(descriptor);
}

TEST_CASE("VFS mount validation is transactional") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::vector<ogplay::runtime::VfsMountEntry> invalid{
        {"valid.bin", {std::byte{1}}},
        {"../escape.bin", {std::byte{2}}}};
    CHECK_THROWS_AS(
        vfs.Mount(ogplay::runtime::VfsSource::apk, "/apk", invalid),
        ogplay::runtime::VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/apk/valid.bin")),
                    ogplay::runtime::VfsError);
}

TEST_CASE("VFS lazy read-only mounts materialize once on first read") {
    ogplay::runtime::VirtualFileSystem vfs;
    std::size_t loads{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> apk{{
        "assets/data.bin",
        3,
        [&loads] {
            ++loads;
            return std::vector<std::byte>{
                std::byte{1}, std::byte{2}, std::byte{3}};
        },
    }};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", apk);
    std::size_t obb_loads{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> obb{{
        "levels/one.bin",
        1,
        [&obb_loads] {
            ++obb_loads;
            return std::vector<std::byte>{std::byte{4}};
        },
    }};
    vfs.MountLazyReadOnly(
        ogplay::runtime::VfsSource::obb, "/obb/main", obb);
    CHECK(vfs.Stat("/apk/assets/data.bin").size == 3);
    CHECK(vfs.Stat("/obb/main/levels/one.bin").source ==
          ogplay::runtime::VfsSource::obb);
    CHECK(obb_loads == 0);
    CHECK_THROWS_AS(
        vfs.MountLazyReadOnly(
            ogplay::runtime::VfsSource::external, "/sdcard/game", obb),
        ogplay::runtime::VfsError);
    const auto first = vfs.Open("/apk/assets/data.bin", {.read = true});
    CHECK(vfs.Seek(first, 0, ogplay::runtime::VfsSeekWhence::end) == 3);
    CHECK(loads == 0);
    CHECK(vfs.Seek(first, 0, ogplay::runtime::VfsSeekWhence::begin) == 0);
    std::array<std::byte, 3> output{};
    CHECK(vfs.Read(first, output) == output.size());
    CHECK(loads == 1);
    CHECK(output == std::array{std::byte{1}, std::byte{2}, std::byte{3}});
    vfs.Close(first);

    const auto second = vfs.Open("/apk/assets/data.bin", {.read = true});
    CHECK(vfs.Read(second, output) == output.size());
    CHECK(loads == 1);
    vfs.Close(second);
}

TEST_CASE("VFS lazy mount retries explicit backing failures") {
    ogplay::runtime::VirtualFileSystem vfs;
    std::size_t loads{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> apk{{
        "assets/wrong.bin",
        2,
        [&loads] {
            ++loads;
            return std::vector<std::byte>{std::byte{1}};
        },
    }};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", apk);
    const auto descriptor = vfs.Open(
        "/apk/assets/wrong.bin", {.read = true});
    std::array<std::byte, 2> output{};
    CHECK_THROWS_AS(static_cast<void>(vfs.Read(descriptor, output)),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.Read(descriptor, output)),
                    ogplay::runtime::VfsError);
    CHECK(loads == 2);
    vfs.Close(descriptor);
}

TEST_CASE("VFS positioned IO preserves descriptor offsets and bounds reads") {
    ogplay::runtime::VirtualFileSystem vfs;
    std::size_t bytes_read{};
    std::size_t full_loads{};
    const std::array data{std::byte{1}, std::byte{2}, std::byte{3},
                          std::byte{4}, std::byte{5}};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> entries{{
        "large.bin", data.size(),
        [&] {
            ++full_loads;
            return std::vector<std::byte>(data.begin(), data.end());
        },
        [&](const std::uint64_t offset, std::span<std::byte> destination) {
            const auto count = std::min<std::size_t>(
                destination.size(), data.size() - static_cast<std::size_t>(offset));
            std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(offset), count,
                        destination.begin());
            bytes_read += count;
            return count;
        },
    }};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", entries);
    const auto descriptor = vfs.Open("/apk/large.bin", {.read = true});
    std::array<std::byte, 2> positioned{};
    CHECK(vfs.ReadAt(descriptor, 2, positioned) == 2);
    CHECK(positioned == std::array{std::byte{3}, std::byte{4}});
    std::array<std::byte, 2> sequential{};
    CHECK(vfs.Read(descriptor, sequential) == 2);
    CHECK(sequential == std::array{std::byte{1}, std::byte{2}});
    CHECK(full_loads == 0);
    CHECK(bytes_read == 4);
    vfs.Close(descriptor);

    const auto writable = vfs.Open("/file", {.read = true, .write = true, .create = true});
    CHECK(vfs.Write(writable, data) == data.size());
    CHECK(vfs.Seek(writable, 1, ogplay::runtime::VfsSeekWhence::begin) == 1);
    const std::array replacement{std::byte{9}};
    CHECK(vfs.WriteAt(writable, 3, replacement) == 1);
    CHECK(vfs.Seek(writable, 0, ogplay::runtime::VfsSeekWhence::current) == 1);
    std::array<std::byte, 5> updated{};
    CHECK(vfs.ReadAt(writable, 0, updated) == updated.size());
    CHECK(updated[3] == std::byte{9});
    vfs.Close(writable);
}

TEST_CASE("VFS blocked backing read does not hold the global index lock") {
    ogplay::runtime::VirtualFileSystem vfs;
    std::mutex barrier_mutex;
    std::condition_variable barrier;
    bool entered{};
    bool release{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> entries{{
        "blocked.bin", 1,
        [] { return std::vector<std::byte>{std::byte{1}}; },
        [&](std::uint64_t, std::span<std::byte> destination) {
            std::unique_lock lock(barrier_mutex);
            entered = true;
            barrier.notify_all();
            barrier.wait(lock, [&] { return release; });
            destination[0] = std::byte{1};
            return std::size_t{1};
        },
    }};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", entries);
    const auto descriptor = vfs.Open("/apk/blocked.bin", {.read = true});
    auto blocked = std::async(std::launch::async, [&] {
        std::array<std::byte, 1> byte{};
        return vfs.Read(descriptor, byte);
    });
    {
        std::unique_lock lock(barrier_mutex);
        REQUIRE(barrier.wait_for(lock, std::chrono::seconds(2),
                                 [&] { return entered; }));
    }
    auto independent = std::async(std::launch::async, [&] {
        CHECK(vfs.Stat("/apk/blocked.bin").size == 1);
        const auto other = vfs.Open("/apk/blocked.bin", {.read = true});
        vfs.Close(other);
    });
    CHECK(independent.wait_for(std::chrono::seconds(2)) ==
          std::future_status::ready);
    {
        std::scoped_lock lock(barrier_mutex);
        release = true;
    }
    barrier.notify_all();
    CHECK(blocked.get() == 1);
    independent.get();
    vfs.Close(descriptor);
}

TEST_CASE("VFS close detaches a blocked open state before descriptor reuse") {
    ogplay::runtime::VirtualFileSystem vfs;
    std::mutex barrier_mutex;
    std::condition_variable barrier;
    bool entered{};
    bool release{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> entries{{
        "old.bin", 1,
        [] { return std::vector<std::byte>{std::byte{1}}; },
        [&](std::uint64_t, std::span<std::byte> destination) {
            std::unique_lock lock(barrier_mutex);
            entered = true;
            barrier.notify_all();
            barrier.wait(lock, [&] { return release; });
            destination[0] = std::byte{1};
            return std::size_t{1};
        },
    }};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", entries);
    const auto old_descriptor = vfs.Open("/apk/old.bin", {.read = true});
    std::array<std::byte, 1> old_byte{};
    auto reading = std::async(std::launch::async, [&] {
        return vfs.Read(old_descriptor, old_byte);
    });
    {
        std::unique_lock lock(barrier_mutex);
        REQUIRE(barrier.wait_for(lock, std::chrono::seconds(2),
                                 [&] { return entered; }));
    }
    std::promise<void> close_started;
    auto close_started_future = close_started.get_future();
    auto closing = std::async(std::launch::async, [&] {
        close_started.set_value();
        vfs.Close(old_descriptor);
    });
    close_started_future.wait();

    std::int32_t reused{-1};
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(2);
    do {
        const auto candidate = vfs.Open("/apk/old.bin", {.read = true});
        if (candidate == old_descriptor) {
            reused = candidate;
            break;
        }
        vfs.Close(candidate);
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    REQUIRE(reused == old_descriptor);
    CHECK(closing.wait_for(std::chrono::seconds(0)) ==
          std::future_status::timeout);

    {
        std::scoped_lock lock(barrier_mutex);
        release = true;
    }
    barrier.notify_all();
    CHECK(reading.get() == 1U);
    closing.get();
    CHECK(old_byte[0] == std::byte{1});
    std::array<std::byte, 1> new_byte{};
    CHECK(vfs.Read(reused, new_byte) == 1U);
    CHECK(new_byte[0] == std::byte{1});
    vfs.Close(reused);
}

TEST_CASE("VFS serializes same descriptor seek and keeps failed read offset") {
    ogplay::runtime::VirtualFileSystem vfs;
    std::mutex barrier_mutex;
    std::condition_variable barrier;
    bool entered{};
    bool release{};
    bool fail_first{true};
    const std::array data{std::byte{1}, std::byte{2}, std::byte{3}};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> entries{{
        "file.bin", data.size(),
        [&] { return std::vector<std::byte>(data.begin(), data.end()); },
        [&](const std::uint64_t offset, const std::span<std::byte> destination) {
            if (fail_first) {
                fail_first = false;
                throw std::runtime_error("injected read failure");
            }
            {
                std::unique_lock lock(barrier_mutex);
                entered = true;
                barrier.notify_all();
                barrier.wait(lock, [&] { return release; });
            }
            std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(offset),
                        destination.size(), destination.begin());
            return destination.size();
        },
    }};
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", entries);
    const auto descriptor = vfs.Open("/apk/file.bin", {.read = true});
    std::array<std::byte, 1> byte{};
    CHECK_THROWS(static_cast<void>(vfs.Read(descriptor, byte)));
    auto reading = std::async(std::launch::async, [&] {
        return vfs.Read(descriptor, byte);
    });
    {
        std::unique_lock lock(barrier_mutex);
        REQUIRE(barrier.wait_for(lock, std::chrono::seconds(2),
                                 [&] { return entered; }));
    }
    std::promise<void> seek_started;
    auto seek_started_future = seek_started.get_future();
    auto seeking = std::async(std::launch::async, [&] {
        seek_started.set_value();
        return vfs.Seek(descriptor, 0,
                        ogplay::runtime::VfsSeekWhence::current);
    });
    seek_started_future.wait();
    CHECK(seeking.wait_for(std::chrono::seconds(0)) ==
          std::future_status::timeout);
    {
        std::scoped_lock lock(barrier_mutex);
        release = true;
    }
    barrier.notify_all();
    CHECK(reading.get() == 1U);
    CHECK(byte[0] == std::byte{1});
    CHECK(seeking.get() == 1U);
    vfs.Close(descriptor);
}

TEST_CASE("VFS leases retain source identity across close unlink and replacement") {
    ogplay::runtime::VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    const std::array original{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    vfs.PutFile("/data/file", original, true);
    const auto descriptor = vfs.Open("/data/file", {.read = true, .write = true});
    const auto lease = vfs.CaptureReadLease(descriptor, 1, 2);
    vfs.Close(descriptor);
    vfs.RemoveFile("/data/file");
    const auto replacement = vfs.Open(
        "/data/file", {.read = true, .write = true, .create = true});
    const std::array newer{std::byte{'x'}, std::byte{'y'}, std::byte{'z'}};
    CHECK(vfs.Write(replacement, newer) == newer.size());
    vfs.Close(replacement);
    CHECK(ReadLease(lease) ==
          std::vector<std::byte>{std::byte{'b'}, std::byte{'c'}});

    vfs.PutFile("/data/rename-source", newer, true);
    vfs.PutFile("/data/rename-target", original, true);
    const auto target = vfs.Open(
        "/data/rename-target", {.read = true, .write = true});
    const auto replaced_lease = vfs.CaptureReadLease(target, 0);
    vfs.Rename("/data/rename-source", "/data/rename-target");
    vfs.Close(target);
    CHECK(ReadLease(replaced_lease) ==
          std::vector<std::byte>(original.begin(), original.end()));
}

TEST_CASE("VFS writable lease snapshots are immutable") {
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array original{std::byte{1}, std::byte{2}};
    vfs.PutFile("/data/snapshot", original, true);
    const auto descriptor = vfs.Open(
        "/data/snapshot", {.read = true, .write = true});
    const auto lease = vfs.CaptureReadLease(descriptor, 0);
    CHECK_THROWS_WITH(
        static_cast<void>(vfs.CaptureReadLease(descriptor, 3, 0)),
        "VFS lease offset is past EOF");
    CHECK_THROWS_WITH(
        static_cast<void>(vfs.CaptureReadLease(descriptor, 1, 2)),
        "VFS lease exceeds EOF");
    std::array<std::byte, 1> end{};
    CHECK(lease->ReadAt(lease->Size(), end) == 0U);
    CHECK(lease->ReadAt(0, {}) == 0U);
    const std::array changed{std::byte{9}, std::byte{9}};
    CHECK(vfs.WriteAt(descriptor, 0, changed) == changed.size());
    CHECK(ReadLease(lease) ==
          std::vector<std::byte>{std::byte{1}, std::byte{2}});
    vfs.Close(descriptor);
}

TEST_CASE("VFS writable lease budget is aggregate and released on destruction") {
    ogplay::runtime::VirtualFileSystem vfs({.resource_memory_budget_bytes = 3U});
    const std::array original{std::byte{1}, std::byte{2}, std::byte{3}};
    vfs.PutFile("/data/budget", original, true);
    const auto descriptor = vfs.Open(
        "/data/budget", {.read = true, .write = true});
    auto first = vfs.CaptureReadLease(descriptor, 0, 2);
    CHECK(vfs.IoStatistics().lease_snapshot_bytes == 2U);
    CHECK_THROWS_WITH(static_cast<void>(vfs.CaptureReadLease(descriptor, 1, 2)),
                      "VFS resource memory budget exhausted");
    first.reset();
    CHECK(vfs.IoStatistics().lease_snapshot_bytes == 0U);
    const auto second = vfs.CaptureReadLease(descriptor, 0, 3);
    CHECK(second->Size() == 3U);
    CHECK(vfs.IoStatistics().lease_snapshot_high_water == 3U);
    vfs.Close(descriptor);
}

TEST_CASE("VFS writable host lease snapshots only the requested window within budget") {
    using namespace ogplay::runtime;
    HostMountFixture fixture;
    std::string contents(4096, '\0');
    for (std::size_t i = 0; i < contents.size(); ++i) {
        contents[i] = static_cast<char>(i % 127);
    }
    fixture.Put("large.bin", contents);
    VirtualFileSystem vfs({.resource_memory_budget_bytes = 64U});
    vfs.MountHostDirectory("/host", fixture.root);
    REQUIRE(vfs.Stat("/host/large.bin").writable);
    const auto descriptor = vfs.Open("/host/large.bin", {.read = true});
    auto lease = vfs.CaptureReadLease(descriptor, 1000, 32);
    std::vector<std::byte> expected;
    for (std::size_t i = 1000; i < 1032; ++i) {
        expected.push_back(static_cast<std::byte>(contents[i]));
    }
    CHECK(ReadLease(lease) == expected);
    CHECK(vfs.IoStatistics().full_materialized_bytes == 0U);
    CHECK(vfs.IoStatistics().backing_read_bytes == 32U);
    CHECK(vfs.IoStatistics().lease_snapshot_bytes == 32U);
    vfs.Close(descriptor);
    fixture.Put("large.bin", "changed");
    CHECK(ReadLease(lease) == expected);
    lease.reset();
    CHECK(vfs.IoStatistics().lease_snapshot_bytes == 0U);
}

TEST_CASE("VFS host directory mount lazily reads and preserves external writes") {
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() /
                      ("ogplay-vfs-" + unique);
    const auto nested = root / "Data";
    std::filesystem::create_directories(nested);
    const auto backing = nested / "Game.bin";
    {
        std::ofstream output(backing, std::ios::binary);
        output.write("abc", 3);
    }

    ogplay::runtime::VirtualFileSystem vfs;
    vfs.MountHostDirectory("/sdcard/game", root);
    CHECK(vfs.Stat("/SDCARD/GAME/data/game.bin").size == 3);
    CHECK(vfs.Stat("/sdcard/game/data/game.bin").writable);

    {
        std::ofstream output(backing, std::ios::binary | std::ios::trunc);
        output.write("xyz", 3);
    }
    const auto descriptor = vfs.Open(
        "/sdcard/game/data/game.bin", {.read = true, .write = true});
    const std::array replacement{std::byte{'Q'}};
    CHECK(vfs.Write(descriptor, replacement) == 1);
    CHECK(vfs.Seek(descriptor, 0,
                   ogplay::runtime::VfsSeekWhence::begin) == 0);
    std::array<std::byte, 3> contents{};
    CHECK(vfs.Read(descriptor, contents) == contents.size());
    CHECK(contents == std::array{std::byte{'Q'}, std::byte{'y'},
                                 std::byte{'z'}});
    vfs.Close(descriptor);

    std::filesystem::remove_all(root);
}

TEST_CASE("VFS writable mounts keep directories that hold no files") {
    using namespace ogplay::runtime;
    HostMountFixture host;
    std::filesystem::create_directories(host.root / "Save");
    std::filesystem::create_directories(host.root / "Empty/Inner");
    host.Put("Save/only.dat");
    const auto create = [](VirtualFileSystem& vfs, const char* path) {
        vfs.Close(vfs.Open(path, {.write = true, .create = true, .truncate = true}));
    };
    {
        VirtualFileSystem vfs;
        vfs.MountHostDirectory("/sdcard/Game", host.root);
        CHECK(vfs.ListDirectory("/sdcard/game") == std::vector<VfsDirectoryEntry>{{"Empty", true}, {"Save", true}});
        CHECK(vfs.ListDirectory("/sdcard/game/empty") == std::vector<VfsDirectoryEntry>{{"Inner", true}});
        create(vfs, "/sdcard/game/empty/inner/new.dat");

        vfs.RemoveFile("/sdcard/game/save/only.dat");
        CHECK(vfs.Stat("/sdcard/game/save").is_directory);
        CHECK(vfs.ListDirectory("/sdcard/game/save").empty());
        create(vfs, "/sdcard/game/save/only.dat");
        vfs.Rename("/sdcard/game/save/only.dat", "/sdcard/game/moved.dat");
        CHECK(vfs.Stat("/sdcard/game/save").is_directory);
        vfs.RemoveDirectory("/sdcard/game/save");
        ExpectHostErrno([&] { create(vfs, "/sdcard/game/save/only.dat"); }, 2);
    }
    VirtualFileSystem collision;
    collision.PutFile("/sdcard/game/empty/inner", {}, false);
    ExpectHostErrno([&] { collision.MountHostDirectory("/sdcard/game", host.root); }, 17);
    ExpectHostErrno([&] { static_cast<void>(collision.Stat("/sdcard/game/save")); }, 2);
}

TEST_CASE("VFS large host file small reads stay positioned and unmaterialized") {
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() /
                      ("ogplay-vfs-large-" + unique);
    std::filesystem::create_directories(root);
    const auto backing = root / "large.bin";
    constexpr std::size_t size = 8U * 1024U * 1024U;
    {
        std::ofstream output(backing, std::ios::binary);
        std::array<char, 4096> block{};
        for (std::size_t offset = 0; offset < size; offset += block.size()) {
            block.fill(static_cast<char>((offset / block.size()) & 0x7fU));
            output.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
    }
    {
        ogplay::runtime::VirtualFileSystem vfs;
        vfs.MountHostDirectory("/host", root);
        const auto descriptor = vfs.Open("/host/large.bin", {.read = true});
        std::array<std::byte, 4> bytes{};
        CHECK(vfs.ReadAt(descriptor, 0, bytes) == bytes.size());
        CHECK(vfs.ReadAt(descriptor, size / 2U, bytes) == bytes.size());
        CHECK(vfs.ReadAt(descriptor, size - bytes.size(), bytes) == bytes.size());
        CHECK(vfs.ReadAt(descriptor, size, bytes) == 0U);
        CHECK(vfs.ReadAt(descriptor, 0, {}) == 0U);
        const auto stats = vfs.IoStatistics();
        CHECK(stats.backing_read_bytes == 12U);
        CHECK(stats.full_materialized_bytes == 0U);
        vfs.Close(descriptor);
    }
    std::error_code error;
    std::filesystem::remove_all(root, error);
    CHECK_FALSE(error);
}

TEST_CASE("VFS host mounts index 5000 files and bound idle handles") {
    using namespace ogplay::runtime;
    ExpectHostErrno([] { static_cast<void>(VirtualFileSystem({.host_file_handle_budget = 0})); }, 22);
    HostMountFixture fixture;
    for (int i = 0; i < 5000; ++i) fixture.Put(std::to_string(i), std::string{static_cast<char>(i % 127), 'Z'});
    VirtualFileSystem vfs({.host_file_handle_budget = 4});
    vfs.MountHostDirectory("/host", fixture.root);
    CHECK(vfs.IoStatistics().host_file_handles == 0);
    CHECK(vfs.ListDirectory("/host").size() == 5000);
    for (int i = 0; i < 5000; ++i) {
        const auto fd = vfs.Open("/host/" + std::to_string(i), {.read = true});
        std::array<std::byte, 2> bytes{};
        CHECK(vfs.ReadAt(fd, 0, bytes) == 2);
        CHECK(bytes[0] == static_cast<std::byte>(i % 127));
        CHECK(bytes[1] == std::byte{'Z'});
        CHECK(vfs.Seek(fd, 0, VfsSeekWhence::current) == 0);
        vfs.Close(fd);
    }
    const auto stats = vfs.IoStatistics();
    CHECK(stats.host_file_handles == 4);
    CHECK(stats.host_file_handle_high_water == 4);
    CHECK(stats.host_file_handle_evictions == 4996);
    CHECK(stats.full_materialized_bytes == 0);
    CHECK(stats.backing_read_bytes == 10000);
    REQUIRE(vfs.TrySnapshot().has_value());
    CHECK(vfs.TrySnapshot()->io.host_file_handle_high_water == 4);
}

TEST_CASE("VFS host active descriptors and dup enforce the shared budget") {
    using namespace ogplay::runtime;
    HostMountFixture fixture;
    fixture.Put("a"); fixture.Put("b");
    VirtualFileSystem vfs({.host_file_handle_budget = 1});
    vfs.MountHostDirectory("/host", fixture.root);
    const auto first = vfs.Open("/host/a", {.read = true});
    const auto second = vfs.Open("/host/a", {.read = true});
    const auto duplicate = vfs.Duplicate(first);
    vfs.Close(first); vfs.Close(second);
    ExpectHostErrno([&] { static_cast<void>(vfs.Open("/host/b", {.read = true})); }, 24);
    std::array<std::byte, 2> bytes{};
    CHECK(vfs.Read(duplicate, bytes) == 2);
    vfs.Close(duplicate);
    const auto next = vfs.Open("/host/b", {.read = true});
    CHECK(vfs.Read(next, bytes) == 2);
    vfs.Close(next);
    CHECK(vfs.IoStatistics().host_file_handle_high_water == 1);
    CHECK(vfs.IoStatistics().host_file_handle_evictions == 1);
    vfs.MountHostFile(VfsSource::obb, "/obb", fixture.root / "a");
    const auto lease_fd = vfs.Open("/obb/a", {.read = true});
    auto lease = vfs.CaptureReadLease(lease_fd, 0);
    vfs.Close(lease_fd);
    ExpectHostErrno([&] { static_cast<void>(vfs.Open("/host/b", {.read = true})); }, 24);
    lease.reset();
    const auto recovered = vfs.Open("/host/b", {.read = true});
    CHECK(vfs.Read(recovered, bytes) == 2);
    vfs.Close(recovered);
}

TEST_CASE("VFS host leases pin identity across close rename replacement and teardown") {
    using namespace ogplay::runtime;
    HostMountFixture fixture;
    fixture.Put("a", "old"); fixture.Put("b", "bbb");
    std::shared_ptr<const VfsReadLease> lease;
    {
        VirtualFileSystem vfs({.host_file_handle_budget = 1});
        vfs.MountHostFile(VfsSource::obb, "/obb", fixture.root / "a");
        vfs.MountHostFile(VfsSource::obb, "/obb", fixture.root / "b");
        const auto fd = vfs.Open("/obb/a", {.read = true});
        lease = vfs.CaptureReadLease(fd, 0);
        vfs.Close(fd);
        ExpectHostErrno([&] { static_cast<void>(vfs.Open("/obb/b", {.read = true})); }, 24);
        std::filesystem::rename(fixture.root / "a", fixture.root / "retired");
        fixture.Put("a", "new");
        CHECK(ReadLease(lease) == std::vector<std::byte>{std::byte{'o'}, std::byte{'l'}, std::byte{'d'}});
        std::stop_source cancellation; cancellation.request_stop();
        std::array<std::byte, 3> output{};
        ExpectHostErrno([&] { static_cast<void>(lease->ReadAt(0, output, cancellation.get_token())); }, 125);
        CHECK(output == std::array<std::byte, 3>{});
    }
    CHECK(ReadLease(lease) == std::vector<std::byte>{std::byte{'o'}, std::byte{'l'}, std::byte{'d'}});
    lease.reset();
    // All native ownership is now gone, including the retired file.
    CHECK(std::filesystem::remove(fixture.root / "retired"));
}

TEST_CASE("VFS host LRU evicts only idle handles and rejects changed identities") {
    using namespace ogplay::runtime;
    HostMountFixture fixture;
    fixture.Put("a", "aa"); fixture.Put("b", "bb"); fixture.Put("c", "cc");
    VirtualFileSystem vfs({.host_file_handle_budget = 2});
    vfs.MountHostDirectory("/host", fixture.root);
    const auto touch = [&](const char* path) { const auto fd = vfs.Open(path, {.read = true}); vfs.Close(fd); };
    touch("/host/a"); touch("/host/b"); touch("/host/a");
    std::filesystem::rename(fixture.root / "a", fixture.root / "old-a");
    std::filesystem::rename(fixture.root / "b", fixture.root / "old-b");
    fixture.Put("a", "AA"); fixture.Put("b", "BB");
    touch("/host/c"); // b is least recently used; a still has its old identity.
    const auto fd = vfs.Open("/host/a", {.read = true});
    std::array<std::byte, 2> bytes{};
    CHECK(vfs.Read(fd, bytes) == 2);
    CHECK(bytes[0] == std::byte{'a'});
    vfs.Close(fd);
    ExpectHostErrno([&] { static_cast<void>(vfs.Open("/host/b", {.read = true})); }, 5);
    CHECK(vfs.IoStatistics().host_file_handle_high_water == 2);
    touch("/host/c"); // Failed reopen did not leak a handle or corrupt the pool.
}

TEST_CASE("VFS host truncation and memory conversion preserve error and budget semantics") {
    using namespace ogplay::runtime;
    HostMountFixture fixture;
    fixture.Put("a", "abcdef"); fixture.Put("b", "BB");
    VirtualFileSystem vfs({.host_file_handle_budget = 1});
    vfs.MountHostDirectory("/host", fixture.root);
    const auto fd = vfs.Open("/host/a", {.read = true});
    fixture.Put("a", "a");
    std::array<std::byte, 6> bytes{};
    ExpectHostErrno([&] { static_cast<void>(vfs.Read(fd, bytes)); }, 5);
    CHECK(vfs.Seek(fd, 0, VfsSeekWhence::current) == 0);
    vfs.Close(fd);
    const auto write = vfs.Open("/host/a", {.write = true, .truncate = true});
    CHECK(vfs.Write(write, std::array{std::byte{'x'}}) == 1);
    vfs.Close(write);
    const auto next = vfs.Open("/host/b", {.read = true});
    CHECK(vfs.Read(next, bytes) == 2);
    vfs.Close(next);
    fixture.Put("b", "longer");
    // Force b out of the cache, then detect the size change on reopening it.
    fixture.Put("c", "cc");
    vfs.MountHostFile(VfsSource::obb, "/obb", fixture.root / "c");
    const auto other = vfs.Open("/obb/c", {.read = true}); vfs.Close(other);
    ExpectHostErrno([&] { static_cast<void>(vfs.Open("/host/b", {.read = true})); }, 5);
}

TEST_CASE("VFS host native positioned reads are concurrent and cancellable") {
    HostMountFixture fixture;
    fixture.Put("a", "0123456789");
    const auto native = ogplay::hal::OpenHostReadFile(fixture.root / "a");
    std::atomic_int failures{};
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 8; ++i) threads.emplace_back([&, i] {
            try {
                for (int n = 0; n < 100; ++n) {
                    std::array<std::byte, 1> byte{};
                    if (native->ReadAt(static_cast<std::uint64_t>(i), byte) != 1 ||
                        byte[0] != static_cast<std::byte>('0' + i)) ++failures;
                }
            } catch (...) { ++failures; }
        });
    }
    CHECK(failures == 0);
    std::stop_source cancellation; cancellation.request_stop();
    std::array<std::byte, 1> output{};
    CHECK_THROWS_AS(static_cast<void>(native->ReadAt(0, output, cancellation.get_token())), std::system_error);
}

TEST_CASE("VFS host reopening rejects new symbolic links") {
    using namespace ogplay::runtime;
    HostMountFixture fixture;
    fixture.Put("a"); fixture.Put("b");
    VirtualFileSystem vfs({.host_file_handle_budget = 1});
    vfs.MountHostDirectory("/host", fixture.root);
    const auto fd = vfs.Open("/host/a", {.read = true}); vfs.Close(fd);
    const auto next = vfs.Open("/host/b", {.read = true}); vfs.Close(next);
    std::filesystem::rename(fixture.root / "a", fixture.root / "retired");
    std::error_code error;
    std::filesystem::create_symlink(fixture.root / "b", fixture.root / "a", error);
    if (error) { WARN_MESSAGE(false, "host does not permit symlink creation; symlink assertion skipped"); return; }
    ExpectHostErrno([&] { static_cast<void>(vfs.Open("/host/a", {.read = true})); }, 13);
}

TEST_CASE("VFS large virtual source reads only requested windows") {
    constexpr std::uint64_t size = 64ULL * 1024ULL * 1024ULL;
    std::uint64_t source_bytes{};
    unsigned read_all_calls{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> entries{{
        "large.bin", size,
        [&] {
            ++read_all_calls;
            return std::vector<std::byte>(static_cast<std::size_t>(size));
        },
        [&](const std::uint64_t offset,
            const std::span<std::byte> destination) {
            source_bytes += destination.size();
            std::fill(destination.begin(), destination.end(),
                      static_cast<std::byte>(offset & 0xffU));
            return destination.size();
        },
    }};
    ogplay::runtime::VirtualFileSystem vfs;
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", entries);
    const auto descriptor = vfs.Open("/apk/large.bin", {.read = true});
    std::array<std::byte, 3> bytes{};
    CHECK(vfs.ReadAt(descriptor, 0, bytes) == bytes.size());
    CHECK(vfs.ReadAt(descriptor, size / 2U, bytes) == bytes.size());
    CHECK(vfs.ReadAt(descriptor, size - bytes.size(), bytes) == bytes.size());
    CHECK(vfs.ReadAt(descriptor, size, bytes) == 0U);
    CHECK(vfs.ReadAt(descriptor, 0, {}) == 0U);
    CHECK(source_bytes == 9U);
    CHECK(read_all_calls == 0U);
    const auto statistics = vfs.IoStatistics();
    CHECK(statistics.backing_read_bytes == 9U);
    CHECK(statistics.full_materialized_bytes == 0U);
    CHECK(statistics.resource_memory_high_water == 0U);
    vfs.Close(descriptor);
}

TEST_CASE("VFS lease forwards cancellation into a backing read") {
    std::promise<void> entered;
    std::atomic_int error_number{};
    const std::vector<ogplay::runtime::VfsLazyMountEntry> entries{{
        "slow.bin", 1U,
        [] { return std::vector<std::byte>(1U); },
        [&](const std::uint64_t, const std::span<std::byte>,
            const std::stop_token stop) {
            entered.set_value();
            while (!stop.stop_requested()) std::this_thread::yield();
            return std::size_t{};
        },
    }};
    ogplay::runtime::VirtualFileSystem vfs;
    vfs.MountLazyReadOnly(ogplay::runtime::VfsSource::apk, "/apk", entries);
    const auto descriptor = vfs.Open("/apk/slow.bin", {.read = true});
    const auto lease = vfs.CaptureReadLease(descriptor, 0);
    std::stop_source cancellation;
    std::thread reader([&] {
        std::array<std::byte, 1> output{};
        try {
            static_cast<void>(lease->ReadAt(0, output,
                                            cancellation.get_token()));
        } catch (const ogplay::runtime::VfsError& error) {
            error_number.store(error.ErrorNumber());
        }
    });
    entered.get_future().wait();
    cancellation.request_stop();
    reader.join();
    CHECK(error_number.load() == 125);
    vfs.Close(descriptor);
}

TEST_CASE("VFS writable host materialization reserves memory before loading") {
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() /
                      ("ogplay-vfs-materialize-budget-" + unique);
    std::filesystem::create_directories(root);
    {
        std::ofstream output(root / "save.bin", std::ios::binary);
        output.write("save", 4);
    }
    {
        ogplay::runtime::VirtualFileSystem vfs(
            {.resource_memory_budget_bytes = 3U});
        vfs.MountHostDirectory("/sdcard", root);
        const auto descriptor = vfs.Open(
            "/sdcard/save.bin", {.read = true, .write = true});
        const std::array replacement{std::byte{'x'}};
        CHECK_THROWS_WITH(
            static_cast<void>(vfs.WriteAt(descriptor, 0, replacement)),
            "VFS resource memory budget exhausted");
        CHECK(vfs.IoStatistics().resource_memory_bytes == 0U);
        vfs.Close(descriptor);
    }
    std::error_code error;
    std::filesystem::remove_all(root, error);
    CHECK_FALSE(error);
}

TEST_CASE("VFS writable materialization reserves later growth") {
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() /
                      ("ogplay-vfs-growth-budget-" + unique);
    std::filesystem::create_directories(root);
    { std::ofstream(root / "save.bin", std::ios::binary) << "save"; }
    ogplay::runtime::VirtualFileSystem vfs(
        {.resource_memory_budget_bytes = 5U});
    vfs.MountHostDirectory("/sdcard", root);
    const auto descriptor = vfs.Open(
        "/sdcard/save.bin", {.read = true, .write = true});
    const std::array replacement{std::byte{'x'}};
    CHECK(vfs.WriteAt(descriptor, 0, replacement) == 1U);
    vfs.Truncate(descriptor, 1U);
    CHECK(vfs.WriteAt(descriptor, 3U, replacement) == 1U);
    const std::array growth{std::byte{'a'}, std::byte{'b'}};
    CHECK_THROWS_WITH(static_cast<void>(vfs.WriteAt(descriptor, 4, growth)),
                      "VFS resource memory budget exhausted");
    CHECK(vfs.Stat("/sdcard/save.bin").size == 4U);
    CHECK(vfs.IoStatistics().resource_memory_bytes == 4U);
    vfs.Close(descriptor);
    std::error_code error;
    std::filesystem::remove_all(root, error);
    CHECK_FALSE(error);
}

TEST_CASE("VFS host directory mount rejects unsafe and ambiguous trees transactionally") {
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() /
                      ("ogplay-vfs-invalid-" + unique);
    std::filesystem::create_directories(root);
    {
        std::ofstream first(root / "good.bin", std::ios::binary);
        first.put('1');
        std::ofstream second(root / "other.bin", std::ios::binary);
        second.put('2');
    }
    ogplay::runtime::VirtualFileSystem vfs;
    const std::array existing{std::byte{'x'}};
    vfs.PutFile("/sdcard/game/GOOD.BIN", existing, false);
    CHECK_THROWS_AS(vfs.MountHostDirectory("/sdcard/game", root),
                    ogplay::runtime::VfsError);
    CHECK(vfs.Stat("/sdcard/game/good.bin").size == 1U);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/sdcard/game/other.bin")),
                    ogplay::runtime::VfsError);
    std::filesystem::remove_all(root);

    std::filesystem::create_directories(root);
    std::error_code error;
    std::filesystem::create_symlink(root / "missing", root / "link", error);
    if (!error) {
        ogplay::runtime::VirtualFileSystem symlink_vfs;
        CHECK_THROWS_AS(symlink_vfs.MountHostDirectory("/sdcard/game", root),
                        ogplay::runtime::VfsError);
    }
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    // A data directory the game emptied in place still mounts as a directory.
    ogplay::runtime::VirtualFileSystem empty_vfs;
    empty_vfs.MountHostDirectory("/sdcard/game", root);
    CHECK(empty_vfs.Stat("/sdcard/game").is_directory);
    CHECK(empty_vfs.ListDirectory("/sdcard/game").empty());
    std::filesystem::remove_all(root);
}

TEST_CASE("VFS pipe connects isolated read and write descriptors") {
    ogplay::runtime::VirtualFileSystem vfs;
    const auto pipe = vfs.CreatePipe();
    const auto identity = vfs.DescriptorInfo(pipe.read_descriptor);
    CHECK(identity.device != 0);
    CHECK(identity.inode != 0);
    CHECK(vfs.DescriptorInfo(pipe.write_descriptor).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(pipe.write_descriptor).device == identity.device);
    const auto other_pipe = vfs.CreatePipe();
    CHECK(vfs.DescriptorInfo(other_pipe.read_descriptor).inode != identity.inode);
    CHECK(vfs.DescriptorInfo(other_pipe.read_descriptor).device == identity.device);
    vfs.Close(other_pipe.read_descriptor);
    vfs.Close(other_pipe.write_descriptor);
    CHECK(pipe.read_descriptor >= 3);
    CHECK(pipe.write_descriptor > pipe.read_descriptor);
    const std::array message{std::byte{0x41}, std::byte{0x42}};
    CHECK(vfs.Write(pipe.write_descriptor, message) == message.size());
    std::array<std::byte, 2> received{};
    CHECK(vfs.Read(pipe.read_descriptor, received) == received.size());
    CHECK(received == message);
    CHECK_THROWS_AS(static_cast<void>(
                        vfs.Read(pipe.write_descriptor, received)),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_AS(static_cast<void>(
                        vfs.Write(pipe.read_descriptor, message)),
                    ogplay::runtime::VfsError);
    CHECK_THROWS_WITH(
        static_cast<void>(vfs.ReadAt(pipe.read_descriptor, 0, received)),
        "VFS pipe does not support positioned IO");
    CHECK_THROWS_WITH(
        static_cast<void>(vfs.WriteAt(pipe.write_descriptor, 0, message)),
        "VFS pipe does not support positioned IO");
    CHECK_THROWS_WITH(
        static_cast<void>(vfs.Seek(
            pipe.read_descriptor, 0,
            ogplay::runtime::VfsSeekWhence::begin)),
        "VFS pipe is not seekable");
    vfs.Close(pipe.read_descriptor);
    vfs.Close(pipe.write_descriptor);
}

// ---- directory and metadata operations (SBX-2, ADR-0020) -----------------

namespace {

using ogplay::runtime::VfsDirectoryEntry;
using ogplay::runtime::VfsError;
using ogplay::runtime::VirtualFileSystem;

[[nodiscard]] std::int32_t ErrnoOf(const std::function<void()>& action) {
    try {
        action();
    } catch (const VfsError& error) {
        return error.ErrorNumber();
    }
    return 0;
}

void PutText(VirtualFileSystem& vfs, const std::string_view path,
             const std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const auto character : text) {
        bytes.push_back(static_cast<std::byte>(character));
    }
    vfs.PutFile(path, bytes, true);
}

}  // namespace

TEST_CASE("VFS mkdir requires a parent and refuses to collide") {
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/data");
    vfs.CreateDirectory("/data/files");
    CHECK(vfs.Stat("/data/files").is_directory);
    CHECK(vfs.Stat("/data/files").size == 0);

    // A missing parent is -ENOENT, not an implicit mkdir -p.
    CHECK(ErrnoOf([&] { vfs.CreateDirectory("/data/files/a/b"); }) == 2);
    CHECK(ErrnoOf([&] { vfs.CreateDirectory("/data/files"); }) == 17);
    PutText(vfs, "/data/files/save.dat", "body");
    CHECK(ErrnoOf([&] { vfs.CreateDirectory("/data/files/save.dat"); }) == 17);
    // Directories implied by a mounted file are directories too.
    CHECK(vfs.Stat("/data").is_directory);
    CHECK_FALSE(vfs.Stat("/data/files/save.dat").is_directory);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/data/missing")); }) == 2);
}

TEST_CASE("VFS enumerates explicit and implicit directories in one order") {
    VirtualFileSystem vfs;
    PutText(vfs, "/sdcard/game/b.DAT", "b");
    const std::array mounted{ogplay::runtime::VfsMountEntry{"Sub/C.dat", {std::byte{1}}}};
    vfs.Mount(ogplay::runtime::VfsSource::apk, "/sdcard/game", mounted);
    vfs.CreateDirectory("/sdcard/game/A-Empty");

    const auto entries = vfs.ListDirectory("/sdcard/game");
    const std::vector<VfsDirectoryEntry> expected{{"A-Empty", true}, {"b.DAT", false}, {"Sub", true}};
    CHECK(entries == expected);
    // An empty directory really is empty, not absent.
    CHECK(vfs.ListDirectory("/sdcard/game/a-empty").empty());
    CHECK(vfs.ListDirectory("/sdcard/game/sub") == std::vector<VfsDirectoryEntry>{{"C.dat", false}});

    vfs.SetWorkingDirectory("/sdcard/game/A-Empty");
    vfs.Rename("../B.dat", "../Renamed.dat");
    CHECK(vfs.ListDirectory("/sdcard/game") ==
          std::vector<VfsDirectoryEntry>{{"A-Empty", true}, {"Renamed.dat", false}, {"Sub", true}});
}

TEST_CASE("VFS unlink and rmdir carry the platform errno contract") {
    VirtualFileSystem vfs;
    PutText(vfs, "/sdcard/keep.dat", "keep");
    vfs.CreateDirectory("/sdcard/dir");
    PutText(vfs, "/sdcard/dir/inner.dat", "inner");

    CHECK(ErrnoOf([&] { vfs.RemoveFile("/sdcard/missing"); }) == 2);
    CHECK(ErrnoOf([&] { vfs.RemoveFile("/sdcard/dir"); }) == 21);   // EISDIR
    CHECK(ErrnoOf([&] { vfs.RemoveDirectory("/sdcard/keep.dat"); }) == 20);
    CHECK(ErrnoOf([&] { vfs.RemoveDirectory("/sdcard/dir"); }) == 39);

    vfs.RemoveFile("/sdcard/dir/inner.dat");
    vfs.RemoveDirectory("/sdcard/dir");
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/dir")); }) == 2);
    CHECK(ErrnoOf([&] { vfs.RemoveDirectory("/sdcard/dir"); }) == 2);
    CHECK(vfs.ListDirectory("/sdcard") ==
          std::vector<VfsDirectoryEntry>{{"keep.dat", false}});
}

TEST_CASE("VFS unlink refuses a read-only mounted file") {
    VirtualFileSystem vfs;
    const std::array contents{std::byte{7}};
    const std::array entries{
        ogplay::runtime::VfsMountEntry{"data.bin",
                                       {contents.begin(), contents.end()}}};
    vfs.Mount(ogplay::runtime::VfsSource::apk, "/apk", entries);
    CHECK(ErrnoOf([&] { vfs.RemoveFile("/apk/data.bin"); }) == 13);
}

TEST_CASE("VFS rename moves a file and leaves nothing behind") {
    VirtualFileSystem vfs;
    PutText(vfs, "/sdcard/old.sav", "body");
    vfs.CreateDirectory("/sdcard/dir");

    vfs.Rename("/sdcard/old.sav", "/sdcard/new.sav");
    CHECK(vfs.Stat("/sdcard/new.sav").size == 4);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/old.sav")); }) == 2);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/gone", "/sdcard/x"); }) == 2);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/gone", "/sdcard/gone"); }) == 2);
    CHECK(ErrnoOf([&] {
        vfs.Rename("/sdcard/new.sav", "/missing/new.sav");
    }) == 2);
    CHECK(vfs.Stat("/sdcard/new.sav").size == 4);
    vfs.Rename("/sdcard/new.sav", "/sdcard/new.sav");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/dir", "/sdcard/dir2"); }) == 0);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/new.sav", "/sdcard/dir2"); }) == 21);
    // Renaming onto an existing file replaces it, as on the platform.
    PutText(vfs, "/sdcard/victim.sav", "old-and-longer");
    vfs.Rename("/sdcard/new.sav", "/sdcard/victim.sav");
    CHECK(vfs.Stat("/sdcard/victim.sav").size == 4);
}

TEST_CASE("VFS truncate shrinks and grows through the descriptor") {
    VirtualFileSystem vfs;
    PutText(vfs, "/sdcard/save.dat", "0123456789");
    const auto writer = vfs.Open("/sdcard/save.dat", {.read = true,
                                                      .write = true});
    vfs.Truncate(writer, 4);
    CHECK(vfs.Stat("/sdcard/save.dat").size == 4);
    vfs.Truncate(writer, 6);
    CHECK(vfs.Stat("/sdcard/save.dat").size == 6);
    std::array<std::byte, 6> output{};
    CHECK(vfs.Read(writer, output) == 6);
    CHECK(output[3] == std::byte{'3'});
    CHECK(output[4] == std::byte{0});  // grown tail reads as zeroes
    vfs.Close(writer);

    const auto reader = vfs.Open("/sdcard/save.dat", {.read = true});
    CHECK(ErrnoOf([&] { vfs.Truncate(reader, 0); }) == 9);  // EBADF
    vfs.Close(reader);
}

TEST_CASE("VFS truncate by path resizes the node seen by open descriptors") {
    VirtualFileSystem vfs;
    PutText(vfs, "/sdcard/archive.bin", "0123456789");
    const auto reader = vfs.Open("/sdcard/archive.bin", {.read = true});
    vfs.Truncate(std::string_view{"/sdcard/archive.bin"}, 3);
    CHECK(vfs.Stat("/sdcard/archive.bin").size == 3);
    vfs.Truncate(std::string_view{"/SDCARD/archive.bin"}, 5);  // same folded path
    CHECK(vfs.Stat("/sdcard/archive.bin").size == 5);
    std::array<std::byte, 8> output{};
    CHECK(vfs.Read(reader, output) == 5);
    CHECK(output[2] == std::byte{'2'});
    CHECK(output[3] == std::byte{0});  // grown tail reads as zeroes
    vfs.Close(reader);

    vfs.CreateDirectory("/sdcard/dir");
    vfs.PutFile("/sdcard/locked.bin", std::span<const std::byte>{}, false);
    CHECK(ErrnoOf([&] { vfs.Truncate(std::string_view{"/sdcard/missing.bin"}, 0); }) == 2);  // ENOENT
    CHECK(ErrnoOf([&] { vfs.Truncate(std::string_view{"/sdcard/dir"}, 0); }) == 21);         // EISDIR
    CHECK(ErrnoOf([&] { vfs.Truncate(std::string_view{"/sdcard/locked.bin"}, 0); }) == 13);  // EACCES
}

TEST_CASE("VFS concurrent read and truncate are ordered by node identity") {
    VirtualFileSystem vfs;
    const std::vector<std::byte> contents(256U * 1024U, std::byte{7});
    vfs.PutFile("/sdcard/ordered.dat", contents, true);
    const auto reader = vfs.Open("/sdcard/ordered.dat", {.read = true});
    const auto writer = vfs.Open("/sdcard/ordered.dat", {.write = true});
    std::mutex start_mutex;
    std::condition_variable start_barrier;
    unsigned ready{};
    bool start{};
    auto arrive = [&] {
        std::unique_lock lock(start_mutex);
        ++ready;
        start_barrier.notify_all();
        start_barrier.wait(lock, [&] { return start; });
    };
    std::vector<std::byte> output(contents.size());
    auto reading = std::async(std::launch::async, [&] {
        arrive();
        return vfs.Read(reader, output);
    });
    auto truncating = std::async(std::launch::async, [&] {
        arrive();
        vfs.Truncate(writer, 0);
    });
    {
        std::unique_lock lock(start_mutex);
        REQUIRE(start_barrier.wait_for(lock, std::chrono::seconds(2),
                                       [&] { return ready == 2U; }));
        start = true;
    }
    start_barrier.notify_all();
    const auto count = reading.get();
    truncating.get();
    CHECK((count == 0U || count == contents.size()));
    if (count == contents.size()) CHECK(output == contents);
    CHECK(vfs.Stat("/sdcard/ordered.dat").size == 0U);
    vfs.Close(reader);
    vfs.Close(writer);
}

TEST_CASE("VFS flush validates its descriptor without a sandbox attached") {
    VirtualFileSystem vfs;
    PutText(vfs, "/sdcard/save.dat", "body");
    const auto writer = vfs.Open("/sdcard/save.dat", {.write = true});
    vfs.Flush(writer);   // no store yet: honest no-op, not a missing call
    vfs.FlushAll();
    vfs.Close(writer);
    CHECK(ErrnoOf([&] { vfs.Flush(writer); }) == 9);
}

TEST_CASE("VFS-05 generated files freeze each open and revoke safely") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs({.resource_memory_budget_bytes = 32});
    int generation = 1;
    auto registration = vfs.RegisterGeneratedReadOnly("/proc/self/maps", 16, [&] {
        CHECK(vfs.Stat("/proc/self/maps").size == 0);
        return std::vector<std::byte>(4, static_cast<std::byte>(generation));
    });
    CHECK_FALSE(vfs.Stat("/proc/self/maps").writable);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/proc/self/maps", {.write = true})), VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/proc/self/maps", {.read = true, .create = true})), VfsError);
    CHECK_THROWS_AS(vfs.RemoveFile("/proc/self/maps"), VfsError);
    CHECK_THROWS_AS(vfs.Rename("/proc/self/maps", "/proc/self/other"), VfsError);
    const auto first = vfs.Open("/proc/self/maps", {.read = true});
    generation = 2;
    const auto second = vfs.Open("/proc/self/maps", {.read = true});
    const auto identity = vfs.Stat("/proc/self/maps");
    CHECK(identity.inode != 0);
    CHECK(vfs.DescriptorInfo(first).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(second).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(second).device == identity.device);
    CHECK(vfs.TryDescriptorNode(first) != vfs.TryDescriptorNode(second));
    const auto entries = vfs.ListDirectory("/proc/self");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().inode == identity.inode);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/proc/self/maps", {.read = true})), VfsError);
    std::array<std::byte, 2> bytes{};
    CHECK(vfs.Read(first, bytes) == 2);
    CHECK(bytes[0] == std::byte{1});
    CHECK(vfs.Read(first, bytes) == 2);
    CHECK(bytes[0] == std::byte{1});
    CHECK(vfs.Read(first, bytes) == 0);
    CHECK(vfs.Seek(first, 0, VfsSeekWhence::begin) == 0);
    CHECK(vfs.ReadAt(second, 0, bytes) == 2);
    CHECK(bytes[0] == std::byte{2});
    CHECK(vfs.DescriptorInfo(first).size == 4);
    registration.reset();
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/proc/self/maps")), VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/proc/self/maps", {.read = true})), VfsError);
    CHECK(vfs.Read(first, bytes) == 2);
    CHECK(bytes[0] == std::byte{1});
    vfs.Close(first); vfs.Close(second);
    CHECK(vfs.IoStatistics().resource_memory_bytes == 0);
    auto bad = vfs.RegisterGeneratedReadOnly("/proc/self/maps", 2, [] { return std::vector<std::byte>(3); });
    CHECK(vfs.Stat("/proc/self/maps").inode != identity.inode);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/proc/self/maps", {.read = true})), VfsError);
    CHECK(vfs.IoStatistics().resource_memory_bytes == 0);
}

TEST_CASE("VFS-05 provider revocation waits for in-flight generation") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    std::promise<void> entered, release;
    auto ready = release.get_future();
    auto registration = vfs.RegisterGeneratedReadOnly("/proc/maps", 8, [&] {
        entered.set_value(); ready.wait();
        return std::vector<std::byte>{std::byte{7}};
    });
    auto opening = std::async(std::launch::async, [&] { return vfs.Open("/proc/maps", {.read = true}); });
    entered.get_future().wait();
    auto retiring = std::async(std::launch::async, [&] { registration.reset(); });
    CHECK(retiring.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
    release.set_value();
    const auto fd = opening.get();
    retiring.get();
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/proc/maps", {.read = true})), VfsError);
    std::array<std::byte, 1> bytes{};
    CHECK(vfs.Read(fd, bytes) == 1);
    CHECK(bytes[0] == std::byte{7});
    vfs.Close(fd);
}


TEST_CASE("VFS-08 append state survives seek dup aliases and positioned writes") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    const std::array seed{std::byte{'A'}, std::byte{'B'}, std::byte{'C'}};
    vfs.PutFile("/sdcard/log", seed, true);
    vfs.AddPathAlias("/legacy", "/sdcard");
    const auto first = vfs.Open("/sdcard/log", {.read = true, .write = true, .append = true});
    const auto peer = vfs.Open("/legacy/log", {.write = true, .append = true});
    const auto duplicate = vfs.Duplicate(first);
    CHECK(vfs.Seek(first, 0, VfsSeekWhence::current) == 0);
    CHECK(vfs.Write(peer, std::array{std::byte{'D'}}) == 1);
    CHECK(vfs.Seek(first, 0, VfsSeekWhence::begin) == 0);
    CHECK(vfs.Write(duplicate, std::array{std::byte{'E'}}) == 1);
    CHECK(vfs.Seek(first, 0, VfsSeekWhence::current) == 5);
    CHECK(vfs.Seek(peer, 0, VfsSeekWhence::current) == 4);
    CHECK(vfs.Seek(first, 1, VfsSeekWhence::begin) == 1);
    CHECK(vfs.WriteAt(first, 0, std::array{std::byte{'F'}}) == 1);
    CHECK(vfs.Seek(first, 0, VfsSeekWhence::current) == 1);
    const auto generation = vfs.Stat("/sdcard/log").generation;
    CHECK(vfs.Write(first, {}) == 0);
    CHECK(vfs.WriteAt(first, 99, {}) == 0);
    CHECK(vfs.Stat("/sdcard/log").generation == generation);
    CHECK(vfs.Seek(first, 0, VfsSeekWhence::current) == 1);
    std::array<std::byte, 6> bytes{};
    CHECK(vfs.ReadAt(first, 0, bytes) == bytes.size());
    CHECK(bytes == std::array{std::byte{'A'}, std::byte{'B'}, std::byte{'C'},
        std::byte{'D'}, std::byte{'E'}, std::byte{'F'}});
    const auto readonly = vfs.Open("/sdcard/log", {.read = true, .append = true});
    ExpectHostErrno([&] { static_cast<void>(vfs.Write(readonly, seed)); }, 9);
    vfs.Close(first);
    CHECK(vfs.Write(duplicate, std::array{std::byte{'G'}}) == 1);
    CHECK(vfs.Stat("/legacy/log").size == 7);
    vfs.Close(duplicate); vfs.Close(peer); vfs.Close(readonly);
}

TEST_CASE("VFS-08 independent append writers keep complete records") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/sdcard");
    vfs.AddPathAlias("/legacy", "/sdcard");
    constexpr std::size_t writers = 4, records = 40;
    std::array<std::int32_t, writers> descriptors{};
    for (std::size_t i = 0; i < writers; ++i)
        descriptors[i] = vfs.Open(i % 2 ? "/legacy/log" : "/sdcard/log",
            {.write = true, .create = true, .append = true});
    std::atomic<bool> failed{};
    std::vector<std::jthread> threads;
    for (std::size_t i = 0; i < writers; ++i) {
        threads.emplace_back([&, i] {
            try {
                for (std::size_t j = 0; j < records; ++j) {
                    const std::array record{static_cast<std::byte>('A' + i),
                        static_cast<std::byte>('0' + j / 10),
                        static_cast<std::byte>('0' + j % 10), std::byte{'\n'}};
                    static_cast<void>(vfs.Seek(descriptors[i], 0, VfsSeekWhence::begin));
                    if (vfs.Write(descriptors[i], record) != record.size()) failed = true;
                }
            } catch (...) { failed = true; }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK_FALSE(failed.load());
    const auto reader = vfs.Open("/sdcard/log", {.read = true});
    REQUIRE(vfs.Stat("/sdcard/log").size == writers * records * 4);
    std::vector<std::byte> bytes(writers * records * 4);
    REQUIRE(vfs.Read(reader, bytes) == bytes.size());
    std::set<std::string> observed;
    for (std::size_t i = 0; i < bytes.size(); i += 4) {
        CHECK(bytes[i + 3] == std::byte{'\n'});
        std::string record;
        for (std::size_t j = 0; j < 3; ++j) record.push_back(static_cast<char>(bytes[i + j]));
        observed.insert(record);
    }
    CHECK(observed.size() == writers * records);
    for (std::size_t i = 0; i < writers; ++i)
        for (std::size_t j = 0; j < records; ++j)
            CHECK(observed.contains(std::string{static_cast<char>('A' + i),
                static_cast<char>('0' + j / 10), static_cast<char>('0' + j % 10)}));
    for (const auto descriptor : descriptors) vfs.Close(descriptor);
    vfs.Close(reader);
}

TEST_CASE("ADR-0146 VFS reports read lookups that find or miss, never creates") {
    ogplay::runtime::VirtualFileSystem vfs;
    vfs.AddPathAlias("/mnt/sdcard", "/sdcard");
    const std::array present{std::byte{1}};
    vfs.PutFile("/sdcard/present.bin", present, true);
    std::vector<std::string> seen;
    vfs.SetLookupObserver(
        [&](std::string_view path, bool found) { seen.push_back((found ? "+" : "-") + std::string(path)); });
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/mnt/sdcard/a.bin")), ogplay::runtime::VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open("/sdcard/b.bin", {.read = true})), ogplay::runtime::VfsError);
    CHECK_THROWS_AS(static_cast<void>(vfs.OpenDirectory("/sdcard/dir")), ogplay::runtime::VfsError);
    static_cast<void>(vfs.Stat("/mnt/sdcard/present.bin"));
    CHECK_FALSE(vfs.TryStat("/mnt/sdcard/e.bin").has_value());
    CHECK(vfs.TryStat("/mnt/sdcard/present.bin").value().size == 1);
    vfs.Close(vfs.Open("/sdcard/present.bin", {.read = true}));
    vfs.Close(vfs.Open("/sdcard/created.bin", {.write = true, .create = true}));
    // An absent directory lists as empty, so a listing proves nothing either way.
    static_cast<void>(vfs.ListDirectory("/sdcard"));
    static_cast<void>(vfs.ListDirectory("/sdcard/absent"));
    // A throwing observer cannot change what the guest sees.
    vfs.SetLookupObserver([](std::string_view, bool) { throw std::runtime_error("observer"); });
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/sdcard/c.bin")), ogplay::runtime::VfsError);
    CHECK(vfs.Stat("/sdcard/present.bin").size == 1);
    vfs.SetLookupObserver({});
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat("/sdcard/d.bin")), ogplay::runtime::VfsError);
    CHECK_FALSE(vfs.TryStat("/sdcard/absent/../f.bin").has_value());
    CHECK_THROWS_AS(static_cast<void>(vfs.TryStat("/sdcard/present.bin/../f.bin")), ogplay::runtime::VfsError);
    CHECK(seen == std::vector<std::string>{"-/sdcard/a.bin", "-/sdcard/b.bin", "-/sdcard/dir", "+/sdcard/present.bin",
                                           "-/sdcard/e.bin", "+/sdcard/present.bin", "+/sdcard/present.bin"});
}

TEST_CASE("VFS file spelling resolves aliases case and parent components without changing identity") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    const std::array contents{std::byte{0x41}};
    vfs.PutFile("/data/Files/libMiXeD.so", contents, false);
    vfs.PutFile("/data/Files/Sub/marker", contents, false);
    vfs.AddPathAlias("/alias", "/data/Files");
    for (const auto path :
         {"/data/Files/libMiXeD.so", "/DATA/FILES/LIBMIXED.SO", "/ALIAS/libmixed.so", "/alias/Sub/../libmixed.so"}) {
        CHECK(vfs.FileSpelling(path) == "/data/Files/libMiXeD.so");
        CHECK(vfs.CanonicalPath(path) == "/data/files/libmixed.so");
    }
    vfs.SetWorkingDirectory("/alias/Sub");
    CHECK(vfs.FileSpelling("../libmixed.so") == "/data/Files/libMiXeD.so");
    for (const auto path : {"/alias/libAbsent.so", "/alias/Missing/../libmixed.so"}) {
        try {
            static_cast<void>(vfs.FileSpelling(path));
            FAIL("missing file or parent must fail");
        } catch (const VfsError& error) {
            CHECK(error.ErrorNumber() == 2);
        }
    }
    CHECK_THROWS_AS(static_cast<void>(vfs.FileSpelling("/alias")), VfsError);
}

TEST_CASE("VFS file identity survives aliases mutations rename and unlink") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.CreateDirectory("/sdcard");
    vfs.CreateDirectory("/sdcard/events");
    vfs.PutFile("/sdcard/events/A", {}, true);
    vfs.PutFile("/sdcard/events/B", {}, true);
    vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
    const auto a = vfs.Open("/sdcard/events/A", {.read = true, .write = true});
    const auto b = vfs.Open("/sdcard/events/B", {.read = true});
    const auto duplicate = vfs.Duplicate(a);
    const auto alias = vfs.Open("/STORAGE/EMULATED/0/EVENTS/a", {.read = true});
    const auto identity = vfs.Stat("/sdcard/events/A");
    REQUIRE(identity.inode != 0);
    REQUIRE(identity.device != 0);
    CHECK(vfs.DescriptorInfo(b).inode != identity.inode);  // two live empty files
    CHECK(vfs.DescriptorInfo(b).device == identity.device);
    for (const auto fd : {a, duplicate, alias}) {
        CHECK(vfs.DescriptorInfo(fd).inode == identity.inode);
        CHECK(vfs.DescriptorInfo(fd).device == identity.device);
    }
    CHECK(vfs.Stat("/storage/emulated/0/events/a").inode == identity.inode);
    const std::array bytes{std::byte{42}};
    CHECK(vfs.Write(a, bytes) == 1);
    vfs.Truncate(a, 0);
    vfs.Chmod("/sdcard/events/A", 0600);
    vfs.Fchmod(duplicate, 0640);
    vfs.SetLastModified("/sdcard/events/A", 1400000000123);
    vfs.Flush(a);
    const auto truncated = vfs.Open("/sdcard/events/A", {.write = true, .truncate = true});
    CHECK(vfs.DescriptorInfo(truncated).inode == identity.inode);
    vfs.Close(truncated);
    CHECK(vfs.Stat("/sdcard/events/A").inode == identity.inode);
    const auto replaced = vfs.DescriptorInfo(b);
    vfs.Rename("/sdcard/events/A", "/sdcard/events/renamed");
    CHECK(vfs.Stat("/sdcard/events/renamed").inode == identity.inode);
    vfs.Rename("/sdcard/events/renamed", "/sdcard/events/B");
    CHECK(vfs.Stat("/sdcard/events/B").inode == identity.inode);
    CHECK(vfs.DescriptorInfo(a).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(b).inode == replaced.inode);
    vfs.RemoveFile("/sdcard/events/B");
    CHECK(vfs.DescriptorInfo(a).inode == identity.inode);
    CHECK(vfs.DescriptorInfo(a).device == identity.device);
    const auto recreated = vfs.Open("/sdcard/events/B", {.write = true, .create = true});
    CHECK(vfs.DescriptorInfo(recreated).inode != identity.inode);
    CHECK(vfs.DescriptorInfo(recreated).inode != replaced.inode);
    for (const auto fd : {a, b, duplicate, alias, recreated})
        vfs.Close(fd);
}

TEST_CASE("VFS directories allocate stable identity without establishing existence") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.PutFile("/sdcard/implicit/file", {}, true);
    vfs.CreateDirectory("/sdcard/explicit");
    vfs.CreateDirectory("/sdcard/target");
    vfs.CreateDirectory("/sdcard/child-alias");
    vfs.AddPathAlias("/sdcard/child-alias", "/sdcard/target");
    vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
    const VirtualFileSystem& readonly = vfs;  // const stat still allocates under the index lock
    std::set<std::uint32_t> inodes;
    for (const auto path : {"/", "/sdcard", "/sdcard/implicit", "/sdcard/explicit", "/sdcard/target"}) {
        const auto info = readonly.Stat(path);
        CHECK(info.inode != 0);
        CHECK(inodes.insert(info.inode).second);
        CHECK(readonly.Stat(path).inode == info.inode);
        const auto fd = vfs.OpenDirectory(path);
        CHECK(vfs.DescriptorInfo(fd).inode == info.inode);
        vfs.Close(fd);
    }
    CHECK(readonly.Stat("/STORAGE/EMULATED/0/EXPLICIT").inode == readonly.Stat("/sdcard/explicit").inode);
    const auto directory = vfs.OpenDirectory("/sdcard");
    const auto entries = readonly.ListDirectory("/sdcard");
    for (const auto& entry : entries)
        CHECK(entry.inode == readonly.Stat("/sdcard/" + entry.name).inode);
    const auto frozen = vfs.ReadDirectory(directory, entries.size());
    REQUIRE(frozen.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i)
        CHECK(frozen[i].inode == entries[i].inode);
    const auto old_directory = vfs.OpenDirectory("/sdcard/explicit");
    const auto old = vfs.DescriptorInfo(old_directory);
    vfs.RemoveDirectory("/sdcard/explicit");
    CHECK_THROWS_AS(static_cast<void>(readonly.Stat("/sdcard/explicit")), VfsError);
    vfs.CreateDirectory("/sdcard/explicit");
    CHECK(readonly.Stat("/sdcard/explicit").inode != old.inode);
    CHECK(vfs.DescriptorInfo(old_directory).inode == old.inode);
    CHECK(vfs.DescriptorInfo(old_directory).device == old.device);
    // Cached identity must not turn a vanished implicit directory into a real one.
    vfs.RemoveFile("/sdcard/implicit/file");
    CHECK_THROWS_AS(static_cast<void>(readonly.Stat("/sdcard/implicit")), VfsError);
    vfs.PutFile("/sdcard/implicit/reappeared", {}, true);
    CHECK(readonly.Stat("/sdcard/implicit").inode != 0);
    vfs.Close(old_directory);
    vfs.Close(directory);
}
