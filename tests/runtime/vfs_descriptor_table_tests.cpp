#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "ogplay/runtime/vfs/vfs.h"

namespace {

using ogplay::runtime::VfsError;
using ogplay::runtime::VfsThreadBinding;
using ogplay::runtime::VirtualFileSystem;

[[nodiscard]] std::span<const std::byte> Bytes(const std::string& text) {
    return std::as_bytes(std::span{text.data(), text.size()});
}

[[nodiscard]] std::string ReadText(VirtualFileSystem& vfs, const std::int32_t descriptor, const std::size_t size) {
    std::string result(size, '\0');
    const auto count = vfs.Read(descriptor, std::as_writable_bytes(std::span{result.data(), result.size()}));
    result.resize(count);
    return result;
}

[[nodiscard]] std::int32_t ErrorOf(const auto& operation) {
    try {
        operation();
    } catch (const VfsError& error) {
        return error.ErrorNumber();
    }
    return 0;
}

}  // namespace

TEST_CASE("VFS forked descriptor tables share open states but not numbers") {
    VirtualFileSystem vfs;
    vfs.PutFile("/data/a.txt", Bytes("abcdef"), true);
    const auto shared = vfs.Open("/data/a.txt", {.read = true});
    const auto marked = vfs.Open("/data/a.txt", {.read = true});
    vfs.SetCloseOnExec(marked, true);
    const auto child = vfs.ForkDescriptorTable(ogplay::runtime::kVfsApplicationDescriptorTable);
    {
        VfsThreadBinding binding(vfs, child);
        CHECK(vfs.CurrentDescriptorTable() == child);
        CHECK(vfs.CloseOnExec(marked));
        // Same open description: the offset moves for both tables.
        CHECK(ReadText(vfs, shared, 2) == "ab");
        vfs.Close(shared);
        CHECK(ErrorOf([&] { static_cast<void>(ReadText(vfs, shared, 1)); }) == 9);
        const auto reopened = vfs.Open("/data/a.txt", {.read = true});
        CHECK(reopened == shared);
        vfs.CloseOnExecDescriptors();
        CHECK(ErrorOf([&] { static_cast<void>(vfs.CloseOnExec(marked)); }) == 9);
    }
    CHECK(vfs.CurrentDescriptorTable() == ogplay::runtime::kVfsApplicationDescriptorTable);
    CHECK(ReadText(vfs, shared, 2) == "cd");
    CHECK(vfs.CloseOnExec(marked));
    vfs.ReleaseDescriptorTable(child);
    CHECK(ErrorOf([&] { vfs.ReleaseDescriptorTable(child); }) == 9);
    CHECK(ErrorOf([&] { vfs.ReleaseDescriptorTable(ogplay::runtime::kVfsApplicationDescriptorTable); }) == 22);
    {
        VfsThreadBinding stale(vfs, child);
        CHECK(ErrorOf([&] { static_cast<void>(ReadText(vfs, shared, 1)); }) == 9);
    }
}

TEST_CASE("VFS dup2 replaces the target and keeps close-on-exec per number") {
    VirtualFileSystem vfs;
    vfs.PutFile("/data/a.txt", Bytes("first"), true);
    vfs.PutFile("/data/b.txt", Bytes("second"), true);
    const auto a = vfs.Open("/data/a.txt", {.read = true});
    const auto b = vfs.Open("/data/b.txt", {.read = true});
    vfs.SetCloseOnExec(b, true);
    vfs.DuplicateTo(a, b);
    CHECK_FALSE(vfs.CloseOnExec(b));
    CHECK(ReadText(vfs, b, 5) == "first");
    vfs.DuplicateTo(a, 40, true);
    CHECK(vfs.CloseOnExec(40));
    vfs.DuplicateTo(a, a);
    CHECK(ErrorOf([&] { vfs.DuplicateTo(99, 41); }) == 9);
    CHECK(ErrorOf([&] { vfs.DuplicateTo(a, -1); }) == 9);
}

TEST_CASE("VFS stream endpoints follow dup close and fork without file metadata") {
    VirtualFileSystem vfs;
    std::string written;
    auto endpoint = std::make_shared<ogplay::runtime::VfsStreamEndpoint>();
    endpoint->name = "stdout";
    endpoint->kind = 7;
    endpoint->writable = true;
    endpoint->write = [&written](const std::span<const std::byte> bytes) {
        written.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    vfs.InstallStreamEndpoint(1, endpoint);
    CHECK(vfs.Write(1, Bytes("hi")) == 2);
    const auto copy = vfs.Duplicate(1);
    CHECK(vfs.StreamEndpoint(copy)->kind == 7);
    CHECK(vfs.DescriptorStatus(copy).write);
    CHECK(ErrorOf([&] { static_cast<void>(vfs.DescriptorInfo(1)); }) == 9);
    CHECK(ErrorOf([&] { static_cast<void>(vfs.Seek(1, 0, ogplay::runtime::VfsSeekWhence::begin)); }) == 29);
    CHECK(ErrorOf([&] { static_cast<void>(ReadText(vfs, 1, 1)); }) == 9);
    const auto child = vfs.ForkDescriptorTable(ogplay::runtime::kVfsApplicationDescriptorTable);
    {
        VfsThreadBinding binding(vfs, child);
        CHECK(vfs.Write(1, Bytes("!")) == 1);
    }
    vfs.ReleaseDescriptorTable(child);
    vfs.Close(1);
    CHECK(vfs.StreamEndpoint(1) == nullptr);
    CHECK(vfs.Write(copy, Bytes("?")) == 1);
    CHECK(written == "hi!?");
}

TEST_CASE("VFS pipe read blocks until data or the last writer retires") {
    VirtualFileSystem vfs;
    const auto pipe = vfs.CreatePipe();
    const auto child = vfs.ForkDescriptorTable(ogplay::runtime::kVfsApplicationDescriptorTable);
    std::promise<void> started;
    auto reader = std::async(std::launch::async, [&] {
        started.set_value();
        return ReadText(vfs, pipe.read_descriptor, 16);
    });
    started.get_future().wait();
    CHECK(reader.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    CHECK(vfs.Write(pipe.write_descriptor, Bytes("ps")) == 2);
    CHECK(reader.get() == "ps");

    // The application closes its write end; the forked table still holds one.
    vfs.Close(pipe.write_descriptor);
    auto eof = std::async(std::launch::async, [&] { return ReadText(vfs, pipe.read_descriptor, 16); });
    CHECK(eof.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    {
        VfsThreadBinding binding(vfs, child);
        CHECK(vfs.Write(pipe.write_descriptor, Bytes("x")) == 1);
    }
    CHECK(eof.get() == "x");
    vfs.ReleaseDescriptorTable(child);
    CHECK(ReadText(vfs, pipe.read_descriptor, 16).empty());
    CHECK(vfs.PipePollEvents(pipe.read_descriptor) == 9U);
}

TEST_CASE("VFS pipe writes fail with EPIPE without readers and block when full") {
    VirtualFileSystem vfs;
    const auto pipe = vfs.CreatePipe();
    CHECK(vfs.PipePollEvents(pipe.write_descriptor) == 2U);
    std::vector<std::byte> full(ogplay::runtime::kVfsPipeCapacity, std::byte{0x5a});
    CHECK(vfs.Write(pipe.write_descriptor, full) == full.size());
    CHECK(vfs.PipePollEvents(pipe.write_descriptor) == 0U);
    auto blocked = std::async(std::launch::async, [&] { return vfs.Write(pipe.write_descriptor, Bytes("tail")); });
    CHECK(blocked.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    std::vector<std::byte> drained(4096);
    CHECK(vfs.Read(pipe.read_descriptor, drained) == drained.size());
    CHECK(blocked.get() == 4U);
    vfs.Close(pipe.read_descriptor);
    CHECK(vfs.PipePollEvents(pipe.write_descriptor) == 4U);
    CHECK(ErrorOf([&] { static_cast<void>(vfs.Write(pipe.write_descriptor, Bytes("x"))); }) == 32);
}

TEST_CASE("VFS blocked pipe IO observes the thread binding interruption") {
    VirtualFileSystem vfs;
    const auto pipe = vfs.CreatePipe();
    std::atomic_bool interrupt{false};
    auto reader = std::async(std::launch::async, [&] {
        VfsThreadBinding binding(vfs, ogplay::runtime::kVfsApplicationDescriptorTable,
                                 [&interrupt] { return interrupt.load(); });
        return ErrorOf([&] { static_cast<void>(ReadText(vfs, pipe.read_descriptor, 1)); });
    });
    CHECK(reader.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    interrupt = true;
    CHECK(reader.get() == 4);
}

TEST_CASE("VFS umask follows shared cwd state while fd times retain unlinked nodes") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.SetApplicationOwner("/data", 10000);
    vfs.PutFile("/data/parent", {}, true);
    CHECK(vfs.SetUmask(0022) == 0077);
    const auto table = vfs.ForkDescriptorTable(kVfsApplicationDescriptorTable);
    {
        VfsThreadBinding binding(vfs, table);
        CHECK(vfs.SetUmask(0077) == 0022);  // virtual fork follows the existing shared cwd model
    }
    const auto fd = vfs.Open("/data/file", {.read = true, .write = true, .create = true, .creation_mode = 0666});
    CHECK((vfs.DescriptorInfo(fd).Mode() & 0777) == 0600);
    vfs.SetTimes(fd, 123456, true, 10000);
    CHECK(vfs.Stat("/data/file").metadata.modified_millis == 123456);
    vfs.RemoveFile("/data/file");
    vfs.SetTimes(fd, 234567, true, 10000);
    CHECK(vfs.DescriptorInfo(fd).metadata.modified_millis == 234567);
    bool alias = false;
    CHECK(vfs.ReadLink("/proc/self/fd/" + std::to_string(fd), 1000, "/system/bin/app_process", alias) ==
          "/data/file (deleted)");
    vfs.Close(fd);
    CHECK_THROWS_AS(vfs.SetTimes(fd, 0, false, 10000), VfsError);
    vfs.ReleaseDescriptorTable(table);
}

TEST_CASE("VFS timestamp permissions distinguish ownership writable mode and read-only volumes") {
    using namespace ogplay::runtime;
    VirtualFileSystem vfs;
    vfs.SetApplicationOwner("/data/app", 10000);
    vfs.PutFile("/data/app/file", {}, true);
    vfs.PutFile("/system/file", {}, false);
    const auto error = [&](auto action) {
        try {
            action();
            return 0;
        } catch (const VfsError& e) {
            return e.ErrorNumber();
        }
    };
    vfs.Chmod("/data/app/file", 0000);
    CHECK(error([&] { vfs.SetTimes("/data/app/file", 1, false, 10000); }) == 0);  // owner needs no writable bit
    CHECK(error([&] { vfs.SetTimes("/data/app/file", 2, false, 20000); }) == 13);
    vfs.Chmod("/data/app/file", 0600);
    CHECK(error([&] { vfs.SetTimes("/data/app/file", 2, false, 20000); }) == 13);
    vfs.Chmod("/data/app/file", 0666);
    CHECK(error([&] { vfs.SetTimes("/data/app/file", 3, false, 20000); }) == 0);
    CHECK(error([&] { vfs.SetTimes("/data/app/file", 4, true, 20000); }) == 1);
    CHECK(vfs.Stat("/data/app/file").metadata.modified_millis == 3);
    CHECK(error([&] { vfs.SetTimes("/system/file", 5, false, 0); }) == 30);
    CHECK(error([&] { vfs.SetTimes("/absent", 6, false, 0); }) == 2);
}

TEST_CASE("VFS flock conflicts belong to open descriptions and conversions release the old lock") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/locks", {}, true);
    const auto a = vfs.Open("/data/locks", {.read = true});
    const auto b = vfs.Open("/data/locks", {.read = true});
    CHECK(vfs.Flock(a, shared, true).error == 0);
    CHECK(vfs.Flock(a, shared, true).error == 0);
    CHECK(vfs.Flock(b, shared, true).error == 0);
    CHECK(vfs.Flock(a, exclusive, true).error == 11);  // Drops a's SH before failing.
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    CHECK(vfs.Flock(a, shared, true).error == 11);
    CHECK(vfs.Flock(a, exclusive, true).error == 11);
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    CHECK(vfs.Flock(b, shared, true).error == 0);
    CHECK(vfs.Flock(a, shared, true).error == 0);
    CHECK(vfs.Flock(a, unlock, true).error == 0);
    CHECK(vfs.Flock(a, unlock, true).error == 0);
    CHECK_FALSE(vfs.Flock(b, unlock, false).waited);
}

TEST_CASE("VFS flock dup shares ownership and releases only at the last close") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/locks", {}, true);
    const auto a = vfs.Open("/data/locks", {.read = true});
    const auto b = vfs.Open("/data/locks", {.read = true});
    const auto copy = vfs.Duplicate(a);
    CHECK(vfs.Flock(a, exclusive, true).error == 0);
    CHECK(vfs.Flock(copy, exclusive, true).error == 0);
    CHECK(vfs.Flock(copy, unlock, true).error == 0);
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    CHECK(vfs.Flock(a, exclusive, true).error == 11);
    CHECK(vfs.Flock(b, unlock, true).error == 0);
    CHECK(vfs.Flock(copy, exclusive, true).error == 0);
    vfs.Close(a);
    CHECK(vfs.Flock(b, exclusive, true).error == 11);
    vfs.Close(copy);
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    vfs.Close(b);
    CHECK(ErrorOf([&] { static_cast<void>(vfs.Flock(b, unlock, true)); }) == 9);
}

TEST_CASE("VFS flock fork exit cloexec and descriptor replacement share final-close release") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/locks", {}, true);
    const auto a = vfs.Open("/data/locks", {.read = true});
    const auto b = vfs.Open("/data/locks", {.read = true});
    CHECK(vfs.Flock(a, exclusive, true).error == 0);
    const auto child = vfs.ForkDescriptorTable(ogplay::runtime::kVfsApplicationDescriptorTable);
    {
        VfsThreadBinding binding(vfs, child);
        CHECK(vfs.Flock(a, exclusive, true).error == 0);
        CHECK(vfs.Flock(a, unlock, true).error == 0);
    }
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    CHECK(vfs.Flock(b, unlock, true).error == 0);
    CHECK(vfs.Flock(a, exclusive, true).error == 0);
    vfs.Close(a);
    CHECK(vfs.Flock(b, exclusive, true).error == 11);
    vfs.ReleaseDescriptorTable(child);  // Virtual child exit closes its inherited last reference.
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    const auto c = vfs.Open("/data/locks", {.read = true});
    vfs.SetCloseOnExec(b, true);
    vfs.CloseOnExecDescriptors();
    CHECK(vfs.Flock(c, exclusive, true).error == 0);
    const auto d = vfs.Open("/data/locks", {.read = true});
    vfs.DuplicateTo(d, c);  // Replaced c was the last reference to the locked description.
    CHECK(vfs.Flock(d, exclusive, true).error == 0);
    CHECK(vfs.Flock(c, unlock, true).error == 0);
}

TEST_CASE("VFS flock waits on release and final close without losing notifications") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/locks", {}, true);
    const auto a = vfs.Open("/data/locks", {.read = true});
    const auto b = vfs.Open("/data/locks", {.read = true});
    for (const bool close : {false, true}) {
        REQUIRE(vfs.Flock(a, exclusive, true).error == 0);
        std::promise<void> waiting;
        std::atomic_bool announced{};
        auto blocked = std::async(std::launch::async, [&] {
            return vfs.Flock(b, exclusive, false, {.interrupted = [&] {
                                 if (!announced.exchange(true)) waiting.set_value();
                                 return false;
                             }});
        });
        waiting.get_future().wait();
        CHECK(blocked.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
        if (close)
            vfs.Close(a);
        else
            CHECK(vfs.Flock(a, unlock, true).error == 0);
        REQUIRE(blocked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        const auto result = blocked.get();
        CHECK(result.error == 0);
        CHECK(result.waited);
        CHECK(vfs.Flock(b, unlock, true).error == 0);
    }
}

TEST_CASE("VFS flock interruption is injected and preserves idle versus waited results") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/locks", {}, true);
    const auto a = vfs.Open("/data/locks", {.read = true});
    const auto b = vfs.Open("/data/locks", {.read = true});
    REQUIRE(vfs.Flock(a, exclusive, true).error == 0);
    std::atomic_bool interrupt{};
    auto blocked = std::async(std::launch::async, [&] {
        VfsThreadBinding binding(vfs, ogplay::runtime::kVfsApplicationDescriptorTable,
                                 [&] { return interrupt.load(); });
        return vfs.Flock(b, exclusive, false);
    });
    CHECK(blocked.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
    interrupt = true;
    REQUIRE(blocked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto result = blocked.get();
    CHECK(result.error == 4);
    CHECK(result.waited);
    const auto idle = vfs.Flock(b, exclusive, false, {.interrupted = [] { return true; }});
    CHECK(idle.error == 4);
    CHECK_FALSE(idle.waited);
    CHECK(vfs.Flock(a, unlock, true).error == 0);
    CHECK(vfs.Flock(b, exclusive, true).error == 0);  // Interrupted request left no lock behind.
}

TEST_CASE("VFS flock keys use node identities across aliases unlink and generated snapshots") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/locks", {}, true);
    vfs.AddPathAlias("/sdcard/alias", "/data/locks");
    const auto a = vfs.Open("/data/locks", {.read = true});
    const auto b = vfs.Open("/sdcard/alias", {.read = true});
    CHECK(vfs.Flock(a, exclusive, true).error == 0);
    CHECK(vfs.Flock(b, exclusive, true).error == 11);
    vfs.Rename("/data/locks", "/data/renamed");
    const auto renamed = vfs.Open("/data/renamed", {.read = true});
    CHECK(vfs.Flock(renamed, exclusive, true).error == 11);
    vfs.RemoveFile("/data/renamed");
    vfs.PutFile("/data/renamed", {}, true);
    const auto fresh = vfs.Open("/data/renamed", {.read = true});
    CHECK(vfs.Flock(fresh, exclusive, true).error == 0);
    CHECK(vfs.Flock(b, exclusive, true).error == 11);
    vfs.Close(a);
    CHECK(vfs.Flock(b, exclusive, true).error == 0);
    auto provider = vfs.RegisterGeneratedReadOnly("/proc/locks", 1, [] { return std::vector<std::byte>{}; });
    const auto x = vfs.Open("/proc/locks", {.read = true});
    const auto y = vfs.Open("/proc/locks", {.read = true});
    CHECK(vfs.Flock(x, exclusive, true).error == 0);
    CHECK(vfs.Flock(y, shared, true).error == 11);
}

TEST_CASE("VFS flock supports directory pipe object and stream descriptions") {
    using enum ogplay::runtime::VfsFlockOperation;
    VirtualFileSystem vfs;
    vfs.PutFile("/data/seed", {}, true);
    vfs.CreateDirectory("/data/dir");
    const auto a = vfs.OpenDirectory("/data/dir");
    const auto b = vfs.OpenDirectory("/data/dir");
    CHECK(vfs.Flock(a, exclusive, true).error == 0);
    CHECK(vfs.Flock(b, shared, true).error == 11);
    const auto pipe = vfs.CreatePipe();
    CHECK(vfs.Flock(pipe.read_descriptor, exclusive, true).error == 0);
    CHECK(vfs.Flock(pipe.write_descriptor, shared, true).error == 11);
    const auto other_pipe = vfs.CreatePipe();
    CHECK(vfs.Flock(other_pipe.read_descriptor, exclusive, true).error == 0);
    const auto object = vfs.OpenInotify(false, false);
    CHECK(vfs.Flock(object, exclusive, true).error == 0);
    CHECK(vfs.Flock(vfs.Duplicate(object), exclusive, true).error == 0);
    auto endpoint = std::make_shared<ogplay::runtime::VfsStreamEndpoint>();
    endpoint->readable = true;
    const auto x = vfs.OpenStreamEndpoint(endpoint, {.read = true});
    const auto y = vfs.OpenStreamEndpoint(endpoint, {.read = true});
    CHECK(vfs.Flock(x, exclusive, true).error == 0);
    CHECK(vfs.Flock(y, exclusive, true).error == 11);
    vfs.Close(x);
    CHECK(vfs.Flock(y, exclusive, true).error == 0);
}
