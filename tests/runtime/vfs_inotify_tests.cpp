#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <future>
#include <string>
#include <vector>

#include "ogplay/runtime/common/guest_inotify_limits.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace {
using namespace ogplay::runtime;
constexpr std::uint32_t kAll = 0xfff, kDir = 0x40000000;

struct Event {
    std::int32_t wd;
    std::uint32_t mask, cookie;
    std::string name;
};

std::uint32_t Word(const std::byte* p) {
    std::uint32_t result{};
    for (unsigned i = 0; i < 4; ++i)
        result |= std::to_integer<std::uint32_t>(p[i]) << (8 * i);
    return result;
}

std::vector<Event> Drain(VirtualFileSystem& vfs, std::int32_t fd) {
    std::vector<Event> result;
    while (vfs.DescriptorObject(fd)->Available().value() != 0) {
        std::array<std::byte, 4096> buffer{};
        const auto size = vfs.Read(fd, buffer);
        for (std::size_t i = 0; i < size;) {
            const auto length = Word(buffer.data() + i + 12);
            REQUIRE(i + 16 + length <= size);
            const auto* name = reinterpret_cast<const char*>(buffer.data() + i + 16);
            result.push_back({static_cast<std::int32_t>(Word(buffer.data() + i)), Word(buffer.data() + i + 4),
                              Word(buffer.data() + i + 8), length ? std::string(name) : std::string{}});
            i += 16 + length;
        }
    }
    return result;
}

void Expect(const Event& event, std::int32_t wd, std::uint32_t mask, const std::string& name = {}) {
    CHECK(event.wd == wd);
    CHECK(event.mask == mask);
    CHECK(event.name == name);
}

int Error(const auto& operation) {
    try {
        operation();
    } catch (const VfsError& error) {
        return error.ErrorNumber();
    }
    return 0;
}

struct Fixture {
    VirtualFileSystem vfs;
    std::int32_t fd, parent;

    Fixture() {
        vfs.CreateDirectory("/data");
        fd = vfs.OpenInotify(true, false);
        parent = vfs.AddInotifyWatch(fd, "/data", kAll);
    }

    std::int32_t File(const std::string& name = "File") {
        return vfs.Open("/data/" + name, {.read = true, .write = true, .create = true});
    }
};
}  // namespace

TEST_CASE("inotify VFS create open read write metadata and final shared close") {
    Fixture f;
    const auto file = f.File();
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 2);
    Expect(events[0], f.parent, 0x100, "File");
    Expect(events[1], f.parent, 0x20, "File");
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/File", kAll);
    const std::array payload{std::byte{42}};
    CHECK(f.vfs.Write(file, payload) == 1);
    CHECK(f.vfs.WriteAt(file, 0, payload) == 1);
    std::array<std::byte, 1> output;
    CHECK(f.vfs.ReadAt(file, 0, output) == 1);
    CHECK(f.vfs.Seek(file, 0, VfsSeekWhence::begin) == 0);
    CHECK(f.vfs.Read(file, output) == 1);
    f.vfs.Truncate(file, 2);
    f.vfs.Truncate("/data/File", 1);
    f.vfs.Chmod("/data/File", 0600);
    f.vfs.Fchmod(file, 0644);
    f.vfs.SetLastModified("/data/File", 1000);
    events = Drain(f.vfs, f.fd);
    // Object + parent alternate, so consecutive identical operations do not coalesce.
    REQUIRE(events.size() == 18);
    const std::array<std::uint32_t, 9> masks{2, 2, 1, 1, 2, 2, 4, 4, 4};
    for (std::size_t i = 0; i < masks.size(); ++i) {
        Expect(events[i * 2], own, masks[i]);
        Expect(events[i * 2 + 1], f.parent, masks[i], "File");
    }
    const auto dup = f.vfs.Duplicate(file);
    const auto child = f.vfs.ForkDescriptorTable(kVfsApplicationDescriptorTable);
    f.vfs.Close(file);
    f.vfs.Close(dup);
    CHECK(Drain(f.vfs, f.fd).empty());
    f.vfs.ReleaseDescriptorTable(child);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 2);
    Expect(events[0], own, 8);
    Expect(events[1], f.parent, 8, "File");
    const auto read_only = f.vfs.Open("/data/File", {.read = true});
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.Close(read_only);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 2);
    Expect(events[0], own, 0x10);
    Expect(events[1], f.parent, 0x10, "File");
}

TEST_CASE("inotify VFS directories getdents chmod remove and host publication") {
    Fixture f;
    f.vfs.CreateDirectory("/data/Child");
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 1);
    Expect(events[0], f.parent, 0x100 | kDir, "Child");
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/Child", kAll);
    const auto directory = f.vfs.OpenDirectory("/data/Child");
    static_cast<void>(f.vfs.ReadDirectory(directory, 10));
    f.vfs.Fchmod(directory, 0700);
    f.vfs.SetLastModified("/data/Child", 1000);
    f.vfs.Close(directory);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 10);
    const std::array<std::uint32_t, 5> masks{0x20, 1, 4, 4, 0x10};
    for (std::size_t i = 0; i < masks.size(); ++i) {
        Expect(events[i * 2], own, masks[i] | kDir);
        Expect(events[i * 2 + 1], f.parent, masks[i] | kDir, "Child");
    }
    f.vfs.RemoveDirectory("/data/Child");
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 4);
    Expect(events[0], own, 4);
    Expect(events[1], f.parent, 0x200 | kDir, "Child");
    Expect(events[2], own, 0x400);
    Expect(events[3], own, 0x8000);
    f.vfs.PutFile("/data/Host", {}, true);
    f.vfs.PutReadOnlyFile("/data/Injected", 0, [](std::uint64_t, std::span<std::byte>) -> std::size_t { return 0; });
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 2);
    Expect(events[0], f.parent, 0x100, "Host");
    Expect(events[1], f.parent, 0x100, "Injected");
}

TEST_CASE("inotify VFS rename pairs cookies and watches follow node identity") {
    Fixture f;
    const auto file = f.File();
    f.vfs.Close(file);
    f.vfs.CreateDirectory("/data/Target");
    const auto target = f.vfs.AddInotifyWatch(f.fd, "/data/Target", kAll);
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/File", kAll);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.Rename("/data/File", "/data/Target/Moved");
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 3);
    Expect(events[0], f.parent, 0x40, "File");
    Expect(events[1], target, 0x80, "Moved");
    CHECK(events[0].cookie != 0);
    CHECK(events[0].cookie == events[1].cookie);
    Expect(events[2], own, 0x800);
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data/Target/Moved", kAll) == own);
    f.vfs.Rename("/data/Target", "/data/New");
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 3);
    Expect(events[0], f.parent, 0x40 | kDir, "Target");
    Expect(events[1], f.parent, 0x80 | kDir, "New");
    CHECK(events[0].cookie == events[1].cookie);
    Expect(events[2], target, 0x800);
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data/New", kAll) == target);
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data/New/Moved", kAll) == own);
}

TEST_CASE("inotify VFS unlink holds delete self until last open description closes") {
    Fixture f;
    const auto file = f.File();
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/File", kAll);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.RemoveFile("/data/File");
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 2);
    Expect(events[0], own, 4);
    Expect(events[1], f.parent, 0x200, "File");
    const auto replacement = f.File();
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data/File", kAll) != own);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.Close(file);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 4);
    Expect(events[0], own, 8);
    Expect(events[1], f.parent, 8, "File");
    Expect(events[2], own, 0x400);
    Expect(events[3], own, 0x8000);
    f.vfs.Close(replacement);
}

TEST_CASE("inotify VFS rename replacement deletes old identity and empty directory") {
    Fixture f;
    const auto old = f.File("Old");
    f.vfs.Close(f.File("New"));
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/Old", kAll);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.Rename("/data/New", "/data/Old");
    auto events = Drain(f.vfs, f.fd);
    CHECK(events.size() == 4);
    f.vfs.Close(old);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 4);
    Expect(events[2], own, 0x400);
    Expect(events[3], own, 0x8000);
    f.vfs.CreateDirectory("/data/A");
    f.vfs.CreateDirectory("/data/B");
    const auto directory = f.vfs.OpenDirectory("/data/B");
    const auto b = f.vfs.AddInotifyWatch(f.fd, "/data/B", kAll);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.Rename("/data/A", "/data/B");
    events = Drain(f.vfs, f.fd);
    CHECK(events.size() == 4);
    f.vfs.Close(directory);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 3);
    Expect(events[0], b, 0x10 | kDir);
    Expect(events[1], b, 0x400);
    Expect(events[2], b, 0x8000);
}

TEST_CASE("inotify VFS mask replacement mask add oneshot and ignored") {
    Fixture f;
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data", 1) == f.parent);
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data", 0x20000000 | 0x100) == f.parent);
    const auto file = f.File();
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 1);
    Expect(events[0], f.parent, 0x100, "File");
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data", 0x80000000 | 0x100) == f.parent);
    f.vfs.PutFile("/data/Once", {}, true);
    f.vfs.PutFile("/data/Twice", {}, true);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 2);
    Expect(events[0], f.parent, 0x100, "Once");
    Expect(events[1], f.parent, 0x8000);
    CHECK(Error([&] { f.vfs.RemoveInotifyWatch(f.fd, f.parent); }) == 22);
    const auto wd = f.vfs.AddInotifyWatch(f.fd, "/data", 1);
    CHECK(wd > f.parent);
    f.vfs.RemoveInotifyWatch(f.fd, wd);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 1);
    Expect(events[0], wd, 0x8000);
    f.vfs.Close(file);
}

TEST_CASE("inotify VFS excl unlink suppresses orphan child IO") {
    Fixture f;
    const auto file = f.File();
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data", kAll | 0x04000000) == f.parent);
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/File", kAll);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.RemoveFile("/data/File");
    static_cast<void>(Drain(f.vfs, f.fd));
    CHECK(f.vfs.Write(file, std::array{std::byte{1}}) == 1);
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 1);
    Expect(events[0], own, 2);
    f.vfs.Close(file);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 3);
    Expect(events[0], own, 8);
    Expect(events[1], own, 0x400);
    Expect(events[2], own, 0x8000);
}

TEST_CASE("inotify VFS admission errors and onlydir") {
    Fixture f;
    const auto file = f.File();
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(999, "/data", kAll)); }) == 9);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(file, "/data", kAll)); }) == 22);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(f.fd, "/data/File", 0x01000000 | kAll)); }) == 20);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(f.fd, "/data/File", 0x01000000)); }) == 22);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(f.fd, "/absent", kAll)); }) == 2);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(f.fd, "", kAll)); }) == 2);
    f.vfs.Chmod("/data/File", 0000);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(f.fd, "/data/File", kAll)); }) == 13);
    f.vfs.Close(file);
}

TEST_CASE("inotify VFS coalescing overflow recovery and resource limits") {
    Fixture f;
    const auto file = f.File();
    f.vfs.RemoveInotifyWatch(f.fd, f.parent);
    const auto own = f.vfs.AddInotifyWatch(f.fd, "/data/File", 2);
    static_cast<void>(Drain(f.vfs, f.fd));
    for (int i = 0; i < 10; ++i)
        CHECK(f.vfs.WriteAt(file, 0, std::array{std::byte{1}}) == 1);
    auto events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == 1);
    Expect(events[0], own, 2);
    CHECK(f.vfs.AddInotifyWatch(f.fd, "/data", 0x100) > 0);
    for (unsigned i = 0; i < kGuestInotifyLimits[2].value + 10; ++i)
        f.vfs.PutFile("/data/item" + std::to_string(i), {}, true);
    events = Drain(f.vfs, f.fd);
    REQUIRE(events.size() == kGuestInotifyLimits[2].value + 1);
    Expect(events.back(), -1, 0x4000);
    f.vfs.PutFile("/data/after-overflow", {}, true);
    CHECK(Drain(f.vfs, f.fd).size() == 1);
    f.vfs.Close(file);
    std::vector<std::int32_t> descriptors{f.fd};
    while (descriptors.size() < kGuestInotifyLimits[0].value)
        descriptors.push_back(f.vfs.OpenInotify(true, false));
    CHECK(Error([&] { static_cast<void>(f.vfs.OpenInotify(true, false)); }) == 24);
    const auto duplicate = f.vfs.Duplicate(descriptors.back());
    f.vfs.Close(descriptors.back());
    CHECK(Error([&] { static_cast<void>(f.vfs.OpenInotify(true, false)); }) == 24);
    f.vfs.Close(duplicate);
    CHECK(f.vfs.OpenInotify(true, false) >= 0);
}

TEST_CASE("inotify VFS watch limit reclaimed at last description close") {
    Fixture f;
    f.vfs.RemoveInotifyWatch(f.fd, f.parent);
    static_cast<void>(Drain(f.vfs, f.fd));
    for (unsigned i = 0; i < kGuestInotifyLimits[1].value; ++i) {
        const auto path = "/data/w" + std::to_string(i);
        f.vfs.PutFile(path, {}, true);
        REQUIRE(f.vfs.AddInotifyWatch(f.fd, path, 1) > 0);
    }
    f.vfs.PutFile("/data/extra", {}, true);
    CHECK(Error([&] { static_cast<void>(f.vfs.AddInotifyWatch(f.fd, "/data/extra", 1)); }) == 28);
    const auto next = f.vfs.OpenInotify(true, false);
    f.vfs.Close(f.fd);
    CHECK(f.vfs.AddInotifyWatch(next, "/data/extra", 1) == 1);
}

TEST_CASE("inotify VFS blocking read wakes on publication and is interruptible") {
    Fixture f;
    f.vfs.SetNonBlocking(f.fd, false);
    auto future = std::async(std::launch::async, [&] {
        std::array<std::byte, 32> event;
        return f.vfs.Read(f.fd, event);
    });
    f.vfs.PutFile("/data/Wake", {}, true);
    REQUIRE(future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(future.get() == 32);
    std::atomic_bool interrupted{false};
    auto waiting = std::async(std::launch::async, [&] {
        VfsThreadBinding binding(f.vfs, kVfsApplicationDescriptorTable, [&] { return interrupted.load(); });
        std::array<std::byte, 32> event;
        return Error([&] { static_cast<void>(f.vfs.Read(f.fd, event)); });
    });
    interrupted = true;
    f.vfs.NotifyReadiness();
    REQUIRE(waiting.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(waiting.get() == 4);
}

TEST_CASE("inotify VFS excludes generated proc character device and mapped writes") {
    Fixture f;
    auto generated = f.vfs.RegisterGeneratedReadOnly("/data/Generated", 16, [] { return std::vector{std::byte{1}}; });
    auto device = f.vfs.RegisterReadOnlyCharacterDevice("/data/Device", 1, [](std::span<std::byte> bytes) {
        if (!bytes.empty()) bytes[0] = std::byte{1};
        return std::min<std::size_t>(1, bytes.size());
    });
    f.vfs.PutFile("/proc/test", std::array{std::byte{1}}, false);
    const auto proc = f.vfs.AddInotifyWatch(f.fd, "/proc", kAll);
    static_cast<void>(proc);
    for (const auto path : {"/data/Generated", "/data/Device", "/proc/test"}) {
        CHECK(f.vfs.AddInotifyWatch(f.fd, path, kAll) > 0);
        const auto fd = f.vfs.Open(path, {.read = true});
        std::array<std::byte, 1> bytes;
        CHECK(f.vfs.Read(fd, bytes) == 1);
        f.vfs.Close(fd);
    }
    CHECK(Drain(f.vfs, f.fd).empty());
    const auto file = f.File();
    CHECK(f.vfs.Write(file, std::array{std::byte{1}}) == 1);
    const auto mapping = f.vfs.CaptureMappingSource(file, [] {});
    static_cast<void>(Drain(f.vfs, f.fd));
    REQUIRE(mapping.writer);
    mapping.writer->WriteAt(0, std::array{std::byte{2}});
    CHECK(Drain(f.vfs, f.fd).empty());
    f.vfs.RemoveInotifyWatch(f.fd, f.parent);
    static_cast<void>(Drain(f.vfs, f.fd));
    f.vfs.PutFile("/data/Unwatched", {}, true);
    CHECK(Drain(f.vfs, f.fd).empty());
    f.vfs.Close(file);
}

TEST_CASE("inotify VFS truncate open ordering and unwatched changes stay quiet") {
    VirtualFileSystem vfs;
    vfs.PutFile("/data/File", std::array{std::byte{1}}, true);
    const auto instance = vfs.OpenInotify(true, false);
    const auto file = vfs.Open("/data/File", {.read = true, .write = true});
    CHECK(vfs.Write(file, std::array{std::byte{2}}) == 1);
    vfs.Rename("/data/File", "/data/Moved");
    vfs.Chmod("/data/Moved", 0600);
    CHECK(Drain(vfs, instance).empty());
    const auto own = vfs.AddInotifyWatch(instance, "/data/Moved", kAll);
    const auto truncating = vfs.Open("/data/Moved", {.read = true, .write = true, .truncate = true});
    auto events = Drain(vfs, instance);
    REQUIRE(events.size() == 2);
    Expect(events[0], own, 2);
    Expect(events[1], own, 0x20);
    vfs.Close(truncating);
    vfs.Close(file);
    static_cast<void>(Drain(vfs, instance));
    vfs.RemoveFile("/data/Moved");
    events = Drain(vfs, instance);
    REQUIRE(events.size() == 3);
    Expect(events[0], own, 4);
    Expect(events[1], own, 0x400);
    Expect(events[2], own, 0x8000);
}
