// Sandbox overlay on the VFS (SBX-3, ADR-0020). The load-bearing case is
// the last one: two sessions over one host directory, where session 2 must
// see exactly what session 1 left behind. That is the user problem — saves
// disappearing on restart — expressed as an assertion.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace {

using namespace ogplay::runtime;

struct TemporaryRoot final {
    std::filesystem::path path;

    explicit TemporaryRoot(const std::string& name)
        : path(std::filesystem::temp_directory_path() / ("ogplay-vfs-sandbox-" + name)) {
        std::error_code error;
        std::filesystem::remove_all(path, error);
        std::filesystem::create_directories(path, error);
        REQUIRE_FALSE(error);
    }

    ~TemporaryRoot() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    TemporaryRoot(const TemporaryRoot&) = delete;
    TemporaryRoot& operator=(const TemporaryRoot&) = delete;
};

constexpr const char* kPackage = "com.example.game";
const std::vector<std::string> kWritableRoots{"/data/data/com.example.game", "/sdcard"};

[[nodiscard]] std::vector<std::byte> Bytes(const std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const auto character : text) {
        out.push_back(static_cast<std::byte>(character));
    }
    return out;
}

void WriteThrough(VirtualFileSystem& vfs, const std::string_view path, const std::string_view text) {
    const auto descriptor = vfs.Open(path, {.read = true, .write = true, .create = true, .truncate = true});
    const auto bytes = Bytes(text);
    CHECK(vfs.Write(descriptor, bytes) == bytes.size());
    vfs.Close(descriptor);  // close is a flush point
}

void WriteHostFile(const std::filesystem::path& path, const std::string_view text) {
    std::ofstream output(path, std::ios::binary);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(output);
}

[[nodiscard]] std::string HostText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::string ReadAll(VirtualFileSystem& vfs, const std::string_view path) {
    const auto descriptor = vfs.Open(path, {.read = true});
    std::array<std::byte, 256> buffer{};
    const auto count = vfs.Read(descriptor, buffer);
    vfs.Close(descriptor);
    std::string text;
    for (std::size_t index = 0; index < count; ++index) {
        text.push_back(static_cast<char>(buffer[index]));
    }
    return text;
}

[[nodiscard]] std::string Text(const std::vector<std::byte>& bytes) {
    std::string out;
    out.reserve(bytes.size());
    for (const auto value : bytes) {
        out.push_back(static_cast<char>(value));
    }
    return out;
}

[[nodiscard]] std::int32_t ErrnoOf(const std::function<void()>& action) {
    try {
        action();
    } catch (const VfsError& error) {
        return error.ErrorNumber();
    }
    return 0;
}

}  // namespace

TEST_CASE("VFS sandbox host service storage excludes ephemeral overlays") {
    const TemporaryRoot root("host-services");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem persistent;
    CHECK(persistent.SandboxDirectory().empty());
    persistent.AttachSandbox(*store, kWritableRoots);
    CHECK(persistent.SandboxDirectory() == store->Directory());
    VirtualFileSystem ephemeral;
    ephemeral.AttachSandbox(*store, kWritableRoots, false);
    CHECK(ephemeral.SandboxAttached());
    CHECK(ephemeral.SandboxDirectory().empty());
}

TEST_CASE("VFS sandbox preinstalls semantic roots for obb mkdirs and preserves them on rmdir") {
    const TemporaryRoot root("semantic-roots");
    constexpr auto obb = "/sdcard/Android/obb/com.example.game";
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
        for (const auto& path : store->SemanticRoots()) {
            CHECK(vfs.Stat(path).is_directory);
            CHECK(ErrnoOf([&] { vfs.CreateDirectory(path); }) == 17);
            CHECK(ErrnoOf([&] { vfs.RemoveDirectory(path); }) == 16);
            CHECK(vfs.Stat(path).is_directory);
        }
        CHECK(ErrnoOf([&] { vfs.RemoveDirectory("/storage/emulated/0/Android/obb/com.example.game/."); }) == 16);
        // mkdirs/EnsureDirectory returns at the isDirectory check, without
        // issuing a create for an already-existing platform directory.
        if (!vfs.Stat(obb).is_directory) vfs.CreateDirectory(obb);
        CHECK(vfs.Stat(obb).is_directory);
        CHECK(store->Entries().empty());
        WriteThrough(vfs, "/data/data/com.example.game/save", "keep");
        WriteThrough(vfs, "/storage/emulated/0/Android/obb/com.example.game/new.obb", "obb");
        WriteThrough(vfs, "/storage/emulated/0/root.sav", "root");
    }
    CHECK(std::filesystem::is_directory(root.path / kPackage / "sdcard/android/obb/com.example.game"));
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    CHECK(reopened->RecreatedSemanticRoots().empty());
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*reopened, kWritableRoots);
    CHECK(vfs.Stat(obb).is_directory);
    CHECK(ReadAll(vfs, "/data/data/com.example.game/save") == "keep");
    CHECK(ReadAll(vfs, std::string(obb) + "/new.obb") == "obb");
    CHECK(ReadAll(vfs, "/sdcard/root.sav") == "root");
}

TEST_CASE("VFS sandbox derives external storage owners across binding rename and reload") {
    const TemporaryRoot root("external-owner");
    constexpr auto data = "/sdcard/Android/data/com.example.game";
    constexpr auto obb = "/sdcard/Android/obb/com.example.game";
    const auto path = std::string(data) + "/save";
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        WriteThrough(vfs, path, "save");
        const auto fd = vfs.Open(path, {.read = true});
        const auto dir = vfs.OpenDirectory(obb);
        CHECK(vfs.DescriptorInfo(fd).uid == 1023);
        vfs.SetApplicationOwner("/data/data/com.example.game", 10042);
        CHECK(vfs.Stat(data).uid == 10042);
        CHECK(vfs.Stat(obb).uid == 10042);
        CHECK(vfs.Stat("/sdcard/Android/data").uid == 1023);
        CHECK(vfs.DescriptorInfo(dir).uid == 10042);
        CHECK(vfs.DescriptorInfo(dir).gid == 10042);
        CHECK(vfs.DescriptorInfo(fd).uid == 10042);
        vfs.Rename(path, "/sdcard/shared");
        CHECK(vfs.DescriptorInfo(fd).uid == 1023);
        vfs.Rename("/sdcard/shared", path);
        CHECK(vfs.DescriptorInfo(fd).uid == 10042);
        vfs.Close(fd);
        vfs.Close(dir);
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.SetApplicationOwner("/data/data/com.example.game", 10077);
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(vfs, path) == "save");
    CHECK(vfs.Stat(path).uid == 10077);
    const auto fd = vfs.Open(path, {.read = true});
    vfs.RemoveFile(path);
    vfs.SetApplicationOwner("/data/app", 10001);
    CHECK(vfs.Stat(data).uid == 1023);
    CHECK(vfs.DescriptorInfo(fd).uid == 10077);
    vfs.Close(fd);
}

TEST_CASE("VFS application ownership preserves mounted volume credentials") {
    VirtualFileSystem vfs;
    constexpr auto mount = "/sdcard/Android/obb/com.example.game/volume";
    const std::array entries{VfsLazyMountEntry{.path = "nested", .directory = true}};
    vfs.MountLazyReadOnly(VfsSource::obb, mount, entries, VfsReadOnlyVolume{.uid = 1000, .gid = 1015});
    vfs.SetApplicationOwner("/data/data/com.example.game", 10042);
    const auto info = vfs.Stat(std::string(mount) + "/nested");
    CHECK(info.uid == 1000);
    CHECK(info.gid == 1015);
    CHECK_FALSE(info.writable);
}

TEST_CASE("DVM-243 sandbox statvfs shares alias identity and dirty quota facts") {
    const TemporaryRoot root("statvfs");
    constexpr std::uint64_t quota = 8 * 4096;
    auto store =
        SandboxStore::Open(root.path / kPackage, kPackage, kPackage, {.byte_quota = quota, .maximum_files = 8});
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
    const auto original = vfs.StatVfs("/sdcard");
    CHECK(original.values[0] == 4096);
    CHECK(original.values[2] == 8);
    CHECK(original.values[3] == 8);
    CHECK(original.values[4] == 8);
    CHECK(original.values[5] == 8);
    CHECK(original.values[6] == 8);
    CHECK(original.values[10] == SandboxStore::MaximumEncodedNameBytes());
    CHECK(vfs.StatVfs("/storage/emulated/0").values == original.values);
    CHECK(vfs.StatVfs("/data/data/com.example.game").values[8] == original.values[8]);
    CHECK(vfs.StatVfs("/data").values == original.values);
    CHECK(vfs.StatVfs("/data/data").values == original.values);
    const auto fd = vfs.Open("/sdcard/state", {.read = true, .write = true, .create = true});
    const std::vector<std::byte> contents(4097);
    CHECK(vfs.Write(fd, contents) == contents.size());
    CHECK(store->UsedBytes() == 0);  // Still unflushed, but fully charged.
    CHECK(vfs.StatVfs("/sdcard/state").values[3] == 6);
    CHECK(vfs.StatVfs("/sdcard").values[6] == 7);
    vfs.Flush(fd);
    CHECK(store->UsedBytes() == 4097);
    CHECK(vfs.StatVfs("/sdcard").values[3] == 6);
    vfs.Truncate(fd, 4096);
    CHECK(vfs.StatVfs("/sdcard").values[3] == 7);
    vfs.RemoveFile("/sdcard/state");
    CHECK(vfs.StatVfs("/sdcard").values == original.values);
    vfs.Close(fd);  // Orphan close must not resurrect the quota charge.
    CHECK(vfs.StatVfs("/sdcard").values == original.values);
    vfs.CreateDirectory("/sdcard/folder");
    CHECK(vfs.StatVfs("/sdcard").values[6] == 7);
    CHECK(vfs.StatVfs("/storage/emulated/0/folder/..").values == vfs.StatVfs("/sdcard").values);
    vfs.RemoveDirectory("/sdcard/folder");
    CHECK(vfs.StatVfs("/sdcard").values[6] == 8);
    vfs.PutFile("/system/readonly", {}, false);
    const auto system = vfs.StatVfs("/system/readonly");
    CHECK(system.filesystem_type == 0xEF53);
    CHECK(system.values[9] == 1);
    CHECK(system.values[3] == 0);
    CHECK(system.values[4] == 0);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs("/sdcard/missing")); }) == 2);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs("/sdcard/../escape")); }) == 2);
    VirtualFileSystem missing;
    missing.CreateDirectory("/sdcard");
    CHECK(ErrnoOf([&] { static_cast<void>(missing.StatVfs("/sdcard")); }) == 95);
}

TEST_CASE("DVM-243 statvfs classifies paths and live descriptors by volume") {
    VirtualFileSystem vfs;
    vfs.PutFile("/etc/config", Bytes("config"), false);
    vfs.PutFile("/system/lib/a", std::vector<std::byte>(4095), false);
    vfs.PutFile("/system/b", std::vector<std::byte>(2), false);
    vfs.PutFile("/system-backup/file", std::vector<std::byte>(4096), false);
    const auto generated = vfs.RegisterGeneratedReadOnly("/proc/self/maps", 16, [] { return Bytes("maps"); });
    const auto device = vfs.RegisterReadOnlyCharacterDevice("/dev/urandom", 0x109, [](auto) { return 0U; });
    const auto rootfs = vfs.StatVfs("/");
    const auto system = vfs.StatVfs("/SYSTEM/lib/../b");
    const auto proc = vfs.StatVfs("/proc/self/maps");
    const auto dev = vfs.StatVfs("/dev/urandom");
    CHECK(rootfs.filesystem_type == 0x858458F6);
    CHECK(vfs.StatVfs("/etc").values == rootfs.values);
    CHECK(vfs.StatVfs("/system-backup").filesystem_type == rootfs.filesystem_type);
    CHECK(system.filesystem_type == 0xEF53);
    CHECK(system.values[2] == 2);
    CHECK(system.values[3] == 0);
    CHECK(system.values[4] == 0);
    CHECK(system.values[5] == 2);
    CHECK(system.values[6] == 0);
    CHECK(system.values[7] == 0);
    CHECK(system.values[9] == 1);
    CHECK(proc.filesystem_type == 0x9FA0);
    CHECK(dev.filesystem_type == 0x01021994);
    CHECK(rootfs.values[9] == 1);
    CHECK(proc.values[9] == 0);
    CHECK(dev.values[9] == 0);
    for (const auto& zero_counts : {rootfs, proc, dev}) {
        for (std::size_t i = 2; i <= 7; ++i)
            CHECK(zero_counts.values[i] == 0);
    }
    std::set<std::uint64_t> fsids;
    for (const auto& stats : {rootfs, system, proc, dev}) {
        CHECK(stats.values[0] == 4096);
        CHECK(stats.values[1] == 4096);
        CHECK(stats.values[8] != 0);
        CHECK(fsids.insert(stats.values[8]).second);
        CHECK(stats.values[10] == 255);
    }
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs("/system/absent")); }) == 2);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs("/system/b/..")); }) == 20);

    const auto fd = vfs.Open("/dev/urandom", {.read = true});
    CHECK(vfs.StatVfs(fd).values == dev.values);
    CHECK(vfs.StatVfs(fd).filesystem_type == dev.filesystem_type);
    vfs.Close(fd);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs(fd)); }) == 9);
    const auto directory = vfs.OpenDirectory("/system");
    CHECK(vfs.StatVfs(directory).values == system.values);
    vfs.Close(directory);
    const auto pipe = vfs.CreatePipe();
    for (const auto pipe_fd : {pipe.read_descriptor, pipe.write_descriptor}) {
        const auto stats = vfs.StatVfs(pipe_fd);
        CHECK(stats.filesystem_type == 0x50495045);
        for (std::size_t i = 2; i <= 7; ++i)
            CHECK(stats.values[i] == 0);
        vfs.Close(pipe_fd);
    }

    // Rename can change a node's volume. An unlink retains its last one.
    vfs.PutFile("/movable", {}, true);
    const auto moved = vfs.Open("/movable", {.read = true});
    CHECK(vfs.StatVfs(moved).filesystem_type == rootfs.filesystem_type);
    vfs.Rename("/movable", "/proc/movable");
    CHECK(vfs.StatVfs(moved).values == vfs.StatVfs("/proc/movable").values);
    CHECK(vfs.StatVfs(moved).filesystem_type == proc.filesystem_type);
    vfs.RemoveFile("/proc/movable");
    CHECK(vfs.StatVfs(moved).values == proc.values);
    CHECK(vfs.StatVfs(moved).filesystem_type == proc.filesystem_type);
    vfs.Close(moved);

    const TemporaryRoot root("statvfs-volumes");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem sandbox;
    sandbox.AttachSandbox(*store, kWritableRoots);
    sandbox.AddPathAlias("/storage/emulated/0", "/sdcard");
    sandbox.AddPathAlias("/mnt/sdcard", "/sdcard");
    sandbox.PutFile("/data/app/x-1.apk", Bytes("apk"), false);
    sandbox.PutFile("/data/app-lib/x-1/lib.so", Bytes("lib"), false);
    sandbox.Mount(VfsSource::obb, "/sdcard/Android/obb", std::array{VfsMountEntry{"main.obb", Bytes("obb")}});
    const auto data = sandbox.StatVfs("/data/app/x-1.apk");
    const auto sdcard = sandbox.StatVfs("/sdcard");
    CHECK(data.filesystem_type == 0xEF53);
    CHECK(sdcard.filesystem_type == 0x65735546);
    CHECK(data.values == sdcard.values);
    CHECK(data.values[8] != 0);
    CHECK(fsids.insert(data.values[8]).second);
    CHECK(sandbox.StatVfs("/data/app-lib/x-1/lib.so").values == data.values);
    for (const auto* path : {"/storage/emulated/0", "/mnt/sdcard/Android/obb/main.obb"}) {
        CHECK(sandbox.StatVfs(path).values == sdcard.values);
        CHECK(sandbox.StatVfs(path).filesystem_type == sdcard.filesystem_type);
    }
}

TEST_CASE("VFS sandbox preserves mixed-case package roots across reload and deletion") {
    const TemporaryRoot root("mixed-package");
    constexpr auto package = "com.example.MixedGame";
    const std::vector<std::string> roots{"/data/data/com.example.MixedGame", "/sdcard"};
    const std::array paths{"/data/data/com.example.MixedGame/files/state.dat",
                           "/sdcard/Android/data/com.example.MixedGame/files/state.dat",
                           "/sdcard/Android/obb/com.example.MixedGame/main.obb"};
    {
        auto store = SandboxStore::Open(root.path / package, package, package);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, roots);
        for (const auto* path : paths) {
            const auto parent = std::string(path).substr(0, std::string(path).rfind('/'));
            const auto directory = parent.ends_with("/files") ? parent.substr(0, parent.rfind('/')) : parent;
            if (ErrnoOf([&] { static_cast<void>(vfs.Stat(directory)); }) != 0) {
                // Attached sdcard roots include implicit ancestors; create the
                // missing package directory below Android/data or Android/obb.
                std::string current;
                std::size_t cursor = 1;
                while (cursor <= directory.size()) {
                    auto end = directory.find('/', cursor);
                    if (end == std::string::npos) end = directory.size();
                    current = directory.substr(0, end);
                    if (ErrnoOf([&] { static_cast<void>(vfs.Stat(current)); }) != 0) vfs.CreateDirectory(current);
                    cursor = end + 1;
                }
            }
            if (parent != directory) vfs.CreateDirectory(parent);
            WriteThrough(vfs, path, "saved");
        }
        CHECK(store->UsedBytes() == 15);
        WriteThrough(vfs, paths[0], "new");
        CHECK(store->UsedBytes() == 13);
        vfs.FlushAll();
        CHECK(std::filesystem::exists(root.path / package / "data/files/state.dat"));
        CHECK(
            std::filesystem::exists(root.path / package / "sdcard/Android/data/com.example.MixedGame/files/state.dat"));
        CHECK(std::filesystem::exists(root.path / package / "sdcard/Android/obb/com.example.MixedGame/main.obb"));
    }
    {
        auto store = SandboxStore::Open(root.path / package, package, package);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, roots);
        CHECK(ReadAll(vfs, paths[0]) == "new");
        CHECK(ReadAll(vfs, paths[1]) == "saved");
        CHECK(ReadAll(vfs, paths[2]) == "saved");
        vfs.RemoveFile(paths[0]);
        CHECK(store->UsedBytes() == 10);
        CHECK(ErrnoOf([&] { store->CreateDirectory("/data/data/com.example.Other/app_sdk"); }) == 22);
        auto other =
            SandboxStore::Open(root.path / (std::string(package) + "-2"), std::string(package) + "-2", package);
        VirtualFileSystem isolated;
        isolated.AttachSandbox(*other, roots);
        CHECK(ErrnoOf([&] { static_cast<void>(isolated.Stat(paths[1])); }) == 2);
    }
    {
        auto store = SandboxStore::Open(root.path / package, package, package);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, roots);
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat(paths[0])); }) == 2);
        CHECK(store->UsedBytes() == 10);
    }
}

TEST_CASE("VFS sandbox keeps guest writes across two sessions") {
    const TemporaryRoot root("crosssession");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        CHECK(vfs.SandboxAttached());

        vfs.CreateDirectory("/sdcard/game");
        vfs.CreateDirectory("/sdcard/game/saves");
        vfs.CreateDirectory("/data/data/com.example.game/files");
        WriteThrough(vfs, "/sdcard/game/saves/slot0.sav", "progress-42");
        WriteThrough(vfs, "/data/data/com.example.game/files/prefs.bin", "ok");
        vfs.FlushAll();  // clean shutdown
    }

    // Session two: a fresh store and a fresh VFS over the same directory.
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(vfs, "/sdcard/game/saves/slot0.sav") == "progress-42");
    CHECK(ReadAll(vfs, "/data/data/com.example.game/files/prefs.bin") == "ok");
    CHECK(vfs.Stat("/sdcard/game/saves/slot0.sav").size == 11);
    CHECK(vfs.Stat("/sdcard/game/saves").is_directory);
    CHECK(vfs.Stat("/sdcard/game/saves/slot0.sav").source == VfsSource::sandbox);
    CHECK(vfs.ListDirectory("/sdcard/game") == std::vector<VfsDirectoryEntry>{{"saves", true}});
}

TEST_CASE("VFS sandbox overlays a base layer and keeps its deletions to the session") {
    const TemporaryRoot root("overlay");
    const std::array base{std::byte{'b'}, std::byte{'a'}, std::byte{'s'}, std::byte{'e'}};
    const std::vector<VfsMountEntry> entries{{"keep.dat", {base.begin(), base.end()}},
                                             {"shadowed.dat", {base.begin(), base.end()}},
                                             {"deleted.dat", {base.begin(), base.end()}}};

    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.Mount(VfsSource::external, "/sdcard/data", entries);
        vfs.AttachSandbox(*store, kWritableRoots);

        CHECK(ReadAll(vfs, "/sdcard/data/shadowed.dat") == "base");
        WriteThrough(vfs, "/sdcard/data/shadowed.dat", "overlay");
        vfs.RemoveFile("/sdcard/data/deleted.dat");
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/data/deleted.dat")); }) == 2);
        CHECK(vfs.ListDirectory("/sdcard/data") ==
              std::vector<VfsDirectoryEntry>{{"keep.dat", false}, {"shadowed.dat", false}});
        vfs.FlushAll();
        // Nothing records a deletion: only the rewritten file reaches the sandbox.
        std::vector<std::string> files;
        for (const auto& entry : store->Entries())
            if (!entry.is_directory) files.push_back(entry.path);
        CHECK(files == std::vector<std::string>{"/sdcard/data/shadowed.dat"});
    }

    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.Mount(VfsSource::external, "/sdcard/data", entries);
    vfs.AttachSandbox(*store, kWritableRoots);

    CHECK(ReadAll(vfs, "/sdcard/data/keep.dat") == "base");
    CHECK(ReadAll(vfs, "/sdcard/data/shadowed.dat") == "overlay");
    // An overlay base file the guest deleted comes back with its base layer.
    CHECK(ReadAll(vfs, "/sdcard/data/deleted.dat") == "base");
}

TEST_CASE("VFS sandbox reopens after rmdir of a directory whose files were deleted") {
    const TemporaryRoot root("rmdir-after-unlink");
    const std::string files = "/data/data/com.example.game/files";
    const std::string unpack = files + "/unpack";
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        vfs.CreateDirectory(files);
        const auto create = [&] { return vfs.Open(unpack + "/a.dat", {.write = true, .create = true}); };
        const auto before = vfs.StatVfs(files).values;
        CHECK(ErrnoOf([&] { static_cast<void>(create()); }) == 2);
        CHECK(vfs.StatVfs(files).values == before);
        CHECK(vfs.ListDirectory(files).empty());
        vfs.FlushAll();
        CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "data/files/unpack"));
        vfs.CreateDirectory(unpack);
        const auto orphan = create();
        CHECK(vfs.Write(orphan, Bytes("a")) == 1);
        vfs.Flush(orphan);
        WriteThrough(vfs, unpack + "/b.dat", "b");
        WriteThrough(vfs, files + "/keep.dat", "keep");
        vfs.RemoveFile(unpack + "/a.dat");
        vfs.RemoveFile(unpack + "/b.dat");
        vfs.RemoveDirectory(unpack);
        CHECK(ErrnoOf([&] { static_cast<void>(create()); }) == 2);
        CHECK(vfs.Write(orphan, Bytes("orphan")) == 6);
        vfs.Flush(orphan);
        vfs.Close(orphan);
        CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "data/files/unpack/a.dat"));
    }
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat(unpack)); }) == 2);
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat(unpack + "/a.dat")); }) == 2);
        const auto listed = vfs.ListDirectory(files);
        REQUIRE(listed.size() == 1);
        CHECK(listed.front().name == "keep.dat");
        CHECK(ReadAll(vfs, files + "/keep.dat") == "keep");
        // The same flow runs again on the next launch.
        vfs.CreateDirectory(unpack);
        WriteThrough(vfs, unpack + "/a.dat", "again");
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(vfs, unpack + "/a.dat") == "again");
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat(unpack + "/b.dat")); }) == 2);
}

TEST_CASE("VFS sandbox recreate after delete persists a read-only create") {
    const TemporaryRoot root("delete-recreate");
    const auto base = Bytes("base");
    const std::vector<VfsMountEntry> entries{{"save.dat", base}};

    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.Mount(VfsSource::external, "/sdcard/data", entries);
        vfs.AttachSandbox(*store, kWritableRoots);
        vfs.RemoveFile("/sdcard/data/save.dat");

        const auto descriptor = vfs.Open("/sdcard/data/save.dat", {.read = true, .create = true});
        CHECK(vfs.Stat("/sdcard/data/save.dat").size == 0);
        CHECK(vfs.ListDirectory("/sdcard/data") == std::vector<VfsDirectoryEntry>{{"save.dat", false}});
        // A second delete must see the recreated node.
        vfs.RemoveFile("/sdcard/data/save.dat");
        vfs.Close(descriptor);

        const auto recreated = vfs.Open("/sdcard/data/save.dat", {.read = true, .create = true});
        vfs.Close(recreated);
    }

    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.Mount(VfsSource::external, "/sdcard/data", entries);
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(vfs.Stat("/sdcard/data/save.dat").size == 0);
    CHECK(ReadAll(vfs, "/sdcard/data/save.dat").empty());
}

TEST_CASE("VFS sandbox changes a host data directory in place across sessions") {
    const TemporaryRoot root("in-place");
    const auto data = root.path / "data";
    std::filesystem::create_directories(data / "Saves");
    std::filesystem::create_directories(data / "gone" / "sub");
    WriteHostFile(data / "save.dat", "old-save");
    WriteHostFile(data / "level.bin", "level");
    WriteHostFile(data / "gone" / "sub" / "b.dat", "b");
    WriteHostFile(data / "Saves" / "slot.sav", "slot");
    const auto session = [&](const auto& body) {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.MountHostDirectory("/sdcard/game", data);
        vfs.AttachSandbox(*store, kWritableRoots);
        body(vfs);
        vfs.FlushAll();
        // The data directory is not sandbox state.
        CHECK(store->Entries().empty());
        CHECK(store->UsedBytes() == 0);
    };
    session([&](VirtualFileSystem& vfs) {
        WriteThrough(vfs, "/sdcard/game/save.dat", "new-save");
        CHECK(HostText(data / "save.dat") == "new-save");
        vfs.RemoveFile("/sdcard/game/level.bin");
        CHECK_FALSE(std::filesystem::exists(data / "level.bin"));
        vfs.RemoveFile("/sdcard/game/gone/sub/b.dat");
        vfs.RemoveDirectory("/sdcard/game/gone/sub");
        vfs.RemoveDirectory("/sdcard/game/gone");
        CHECK_FALSE(std::filesystem::exists(data / "gone"));
        vfs.CreateDirectory("/sdcard/game/made");
        CHECK(std::filesystem::is_directory(data / "made"));
        // A new file below an existing directory keeps the host directory name.
        WriteThrough(vfs, "/sdcard/game/saves/next.sav", "next");
        CHECK(HostText(data / "Saves" / "next.sav") == "next");
        WriteThrough(vfs, "/sdcard/game/made/tmp.sav", "moved");
        vfs.Rename("/sdcard/game/made/tmp.sav", "/sdcard/game/made/final.sav");
        CHECK_FALSE(std::filesystem::exists(data / "made" / "tmp.sav"));
        CHECK(HostText(data / "made" / "final.sav") == "moved");
        // Moving between the data directory and the sandbox moves the file.
        WriteThrough(vfs, "/data/data/com.example.game/out.sav", "out");
        vfs.Rename("/data/data/com.example.game/out.sav", "/sdcard/game/in.sav");
        CHECK(HostText(data / "in.sav") == "out");
        vfs.Rename("/sdcard/game/Saves/slot.sav", "/data/data/com.example.game/slot.sav");
        CHECK_FALSE(std::filesystem::exists(data / "Saves" / "slot.sav"));
        vfs.RemoveFile("/data/data/com.example.game/slot.sav");
        // Names a host cannot store as is are refused up front.
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Open("/sdcard/game/a:b", {.write = true, .create = true})); }) == 22);
        CHECK(ErrnoOf([&] { vfs.CreateDirectory("/sdcard/game/con"); }) == 22);
        CHECK(ErrnoOf([&] { vfs.RemoveDirectory("/sdcard/game"); }) == 16);
    });
    session([&](VirtualFileSystem& vfs) {
        CHECK(ReadAll(vfs, "/sdcard/game/save.dat") == "new-save");
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/game/level.bin")); }) == 2);
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/game/gone")); }) == 2);
        CHECK(vfs.Stat("/sdcard/game/made").is_directory);
        CHECK(ReadAll(vfs, "/sdcard/game/made/final.sav") == "moved");
        CHECK(ReadAll(vfs, "/sdcard/game/Saves/next.sav") == "next");
        CHECK(ReadAll(vfs, "/sdcard/game/in.sav") == "out");
        // Emptying the data directory leaves a directory that still mounts.
        for (const auto* file : {"save.dat", "in.sav", "made/final.sav", "Saves/next.sav"})
            vfs.RemoveFile(std::string("/sdcard/game/") + file);
        vfs.RemoveDirectory("/sdcard/game/made");
        vfs.RemoveDirectory("/sdcard/game/Saves");
    });
    CHECK(std::filesystem::is_empty(data));
    session([&](VirtualFileSystem& vfs) { CHECK(vfs.ListDirectory("/sdcard/game").empty()); });
}

TEST_CASE("VFS sandbox in-place host mount wins over sandbox copies and clears write residue") {
    const TemporaryRoot root("in-place-owner");
    const auto data = root.path / "data";
    std::filesystem::create_directories(data);
    WriteHostFile(data / "save.dat", "host");
    WriteHostFile(data / "save.dat.__ogplay_tmp__", "half");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        store->WriteFileAtomic("/sdcard/game/save.dat", Bytes("stale"));
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.MountHostDirectory("/sdcard/game", data);
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(vfs, "/sdcard/game/save.dat") == "host");
    CHECK(vfs.ListDirectory("/sdcard/game") == std::vector<VfsDirectoryEntry>{{"save.dat", false}});
    CHECK_FALSE(std::filesystem::exists(data / "save.dat.__ogplay_tmp__"));
}

TEST_CASE("VFS sandbox atomic replacement flushes reloaded files with live host readers") {
    const TemporaryRoot root("atomic-live-readers");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    const auto data = root.path / "host-data";
    std::filesystem::create_directories(data);
    WriteHostFile(data / "save.dat", "host old");
    store->WriteFileAtomic("/data/data/com.example.game/save.dat", Bytes("stored old"));
    VirtualFileSystem vfs;
    vfs.MountHostDirectory("/sdcard/game", data);
    vfs.AttachSandbox(*store, kWritableRoots);
    for (const auto path : {"/data/data/com.example.game/save.dat", "/sdcard/game/save.dat"}) {
        CAPTURE(path);
        const auto reader = vfs.Open(path, {.read = true});
        const auto writer = vfs.Open(path, {.read = true, .write = true});
        CHECK(vfs.WriteAt(writer, 0, Bytes("new")) == 3);
        vfs.Flush(writer);
        CHECK(ReadAll(vfs, path).starts_with("new"));
        std::array<std::byte, 3> bytes{};
        REQUIRE(vfs.ReadAt(reader, 0, bytes) == 3);
        CHECK(Text({bytes.begin(), bytes.end()}) == "new");
        vfs.Close(writer);
        vfs.Close(reader);
    }
    vfs.FlushAll();
    CHECK(Text(store->ReadFile("/data/data/com.example.game/save.dat")) == "newred old");
    CHECK(HostText(data / "save.dat") == "newt old");
}

TEST_CASE("VFS sandbox overlay host mount leaves the host directory untouched") {
    const TemporaryRoot root("overlay-host");
    const auto data = root.path / "data";
    std::filesystem::create_directories(data);
    WriteHostFile(data / "save.dat", "host");
    WriteHostFile(data / "level.bin", "level");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.MountHostDirectory("/sdcard/game", data, VfsHostWrites::overlay);
    vfs.AttachSandbox(*store, kWritableRoots);
    WriteThrough(vfs, "/sdcard/game/save.dat", "changed");
    WriteThrough(vfs, "/sdcard/game/new.dat", "new");
    vfs.RemoveFile("/sdcard/game/level.bin");
    vfs.FlushAll();
    CHECK(ReadAll(vfs, "/sdcard/game/save.dat") == "changed");
    CHECK(HostText(data / "save.dat") == "host");
    CHECK(HostText(data / "level.bin") == "level");
    CHECK_FALSE(std::filesystem::exists(data / "new.dat"));
    CHECK(Text(store->ReadFile("/sdcard/game/new.dat")) == "new");
}

TEST_CASE("VFS sandbox refuses writes outside the writable namespace") {
    const TemporaryRoot root("namespace");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    const std::array base{std::byte{'x'}};
    const std::vector<VfsMountEntry> entries{{"asset.bin", {base.begin(), base.end()}}};
    vfs.Mount(VfsSource::apk, "/apk", entries);
    vfs.AttachSandbox(*store, kWritableRoots);

    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Open("/etc/passwd", {.write = true, .create = true})); }) == 13);
    CHECK(ErrnoOf([&] { vfs.CreateDirectory("/etc/evil"); }) == 13);
    // The read-only base layer stays exactly as read-only as before.
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Open("/apk/asset.bin", {.write = true})); }) == 13);
    CHECK(ReadAll(vfs, "/apk/asset.bin") == "x");
}

TEST_CASE("VFS sandbox flushes at close and fsync but not before") {
    const TemporaryRoot root("flushpoints");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);

    const auto descriptor = vfs.Open("/sdcard/save.dat", {.read = true, .write = true, .create = true});
    const auto first = Bytes("one");
    CHECK(vfs.Write(descriptor, first) == first.size());
    // Nothing reached the host yet: the write is still an in-memory node.
    CHECK(store->UsedBytes() == 0);

    vfs.Flush(descriptor);  // fsync
    CHECK(store->UsedBytes() == 3);

    const auto second = Bytes("+two");
    CHECK(vfs.Write(descriptor, second) == second.size());
    CHECK(store->UsedBytes() == 3);
    vfs.Close(descriptor);  // close
    CHECK(store->UsedBytes() == 7);

    // Flushing a clean file is idempotent, not a rewrite.
    vfs.FlushAll();
    CHECK(store->UsedBytes() == 7);
}

TEST_CASE("VFS sandbox quota includes dirty bytes before close") {
    const TemporaryRoot root("dirty-quota");
    SandboxConfig config;
    config.byte_quota = 5;
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage, config);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);

    const auto first = vfs.Open("/sdcard/first", {.write = true, .create = true});
    CHECK(vfs.Write(first, Bytes("1234")) == 4);
    CHECK(store->UsedBytes() == 0);  // still dirty, but already quota-visible

    const auto second = vfs.Open("/sdcard/second", {.write = true, .create = true});
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Write(second, Bytes("xx"))); }) == 28);
    vfs.Close(second);  // the empty creation itself is still valid
    vfs.Close(first);
    CHECK(store->UsedBytes() == 4);
}

TEST_CASE("VFS sandbox does not rewrite a clean write-opened base file") {
    const TemporaryRoot root("clean-open");
    const auto base = Bytes("base");
    const std::vector<VfsMountEntry> entries{{"save.dat", base}};
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.Mount(VfsSource::external, "/sdcard", entries);
    vfs.AttachSandbox(*store, kWritableRoots);

    const auto descriptor = vfs.Open("/sdcard/save.dat", {.read = true, .write = true});
    vfs.Close(descriptor);
    CHECK(store->Entries().empty());
    CHECK(vfs.Stat("/sdcard/save.dat").source == VfsSource::external);
}

TEST_CASE("VFS sandbox directory rename preserves nested nodes live handles and persisted spelling") {
    const TemporaryRoot root("directory-rename");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        vfs.SetApplicationOwner("/data/data/com.example.game", 10042);
        vfs.CreateDirectory("/sdcard/Temp");
        vfs.CreateDirectory("/sdcard/Temp/Bundle");
        vfs.CreateDirectory("/sdcard/Temp/Bundle/Empty");
        // PutFile supplies an implicit directory, while this open file is not yet persisted.
        vfs.PutFile("/sdcard/Temp/Bundle/Nested/Index", Bytes("index"), true);
        const auto fd = vfs.Open("/sdcard/Temp/Bundle/Nested/__Data", {.read = true, .write = true, .create = true});
        REQUIRE(vfs.Write(fd, Bytes("bundle")) == 6);
        WriteThrough(vfs, "/sdcard/Temp/Bundle/Ready", "ready");
        const auto file_info = vfs.Stat("/sdcard/Temp/Bundle/Nested/__Data");
        const auto directory_info = vfs.Stat("/sdcard/Temp/Bundle");
        const auto nested_info = vfs.Stat("/sdcard/Temp/Bundle/Nested");
        const auto dir = vfs.OpenDirectory("/sdcard/Temp/Bundle/Nested");
        vfs.SetWorkingDirectory("/sdcard/Temp/Bundle/Nested");
        const auto target = "/data/data/com.example.game/Published";
        // The regression: the old implementation returns EINVAL here.
        REQUIRE(ErrnoOf([&] { vfs.Rename("/sdcard/Temp/Bundle", target); }) == 0);
        CHECK(vfs.WorkingDirectory() == std::string(target) + "/Nested");
        CHECK(vfs.Stat(target).inode == directory_info.inode);
        CHECK(vfs.Stat(std::string(target) + "/Nested").inode == nested_info.inode);
        CHECK(vfs.Stat("__Data").inode == file_info.inode);
        CHECK(vfs.DescriptorInfo(fd).inode == file_info.inode);
        CHECK(vfs.DescriptorInfo(fd).uid == 10042);
        CHECK(vfs.DescriptorInfo(dir).inode == nested_info.inode);
        CHECK(vfs.DescriptorInfo(dir).device == vfs.Stat(target).device);
        CHECK(vfs.FileSpelling("__data") == std::string(target) + "/Nested/__Data");
        CHECK(vfs.ListDirectory(target) ==
              std::vector<VfsDirectoryEntry>{{"Empty", true}, {"Nested", true}, {"Ready", false}});
        CHECK(vfs.ReadDirectory(dir, 10) == std::vector<VfsDirectoryEntry>{{"__Data", false}, {"Index", false}});
        CHECK(ReadAll(vfs, "__Data") == "bundle");
        CHECK(ReadAll(vfs, "Index") == "index");
        CHECK(ReadAll(vfs, "../Ready") == "ready");
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/Temp/Bundle")); }) == 2);
        CHECK(vfs.Seek(fd, 0, VfsSeekWhence::begin) == 0);
        std::array<std::byte, 6> buffer{};
        CHECK(vfs.Read(fd, buffer) == 6);
        CHECK(std::vector<std::byte>(buffer.begin(), buffer.end()) == Bytes("bundle"));
        CHECK(vfs.Write(fd, Bytes("!")) == 1);
        vfs.Close(fd);
        vfs.SetWorkingDirectory(dir);
        CHECK(vfs.WorkingDirectory() == std::string(target) + "/Nested");
        vfs.Close(dir);
        CHECK(ReadAll(vfs, "__Data") == "bundle!");
        CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "sdcard/Temp/Bundle"));
        CHECK(HostText(root.path / kPackage / "data/Published/Nested/__Data") == "bundle!");
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem reloaded;
    reloaded.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(reloaded, "/data/data/com.example.game/Published/Nested/__Data") == "bundle!");
    CHECK(ReadAll(reloaded, "/data/data/com.example.game/Published/Nested/Index") == "index");
    CHECK(reloaded.Stat("/data/data/com.example.game/Published/Empty").is_directory);
    CHECK(ErrnoOf([&] { static_cast<void>(reloaded.Stat("/sdcard/Temp/Bundle")); }) == 2);
    CHECK(std::ranges::none_of(store->Entries(),
                               [](const auto& entry) { return entry.path.starts_with("/sdcard/Temp/Bundle"); }));
}

TEST_CASE("VFS sandbox directory rename validates conflicts and protects roots") {
    const TemporaryRoot root("directory-rename-errors");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    vfs.CreateDirectory("/sdcard/Source");
    WriteThrough(vfs, "/sdcard/Source/File", "body");
    vfs.CreateDirectory("/sdcard/Source/Sub");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/SDCARD/source"); }) == 0);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Source/Sub/Moved"); }) == 22);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Missing/Moved"); }) == 2);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Source/File/Moved"); }) == 20);
    WriteThrough(vfs, "/sdcard/TargetFile", "target");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/TargetFile"); }) == 20);
    vfs.CreateDirectory("/sdcard/Full");
    vfs.CreateDirectory("/sdcard/Full/Child");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Full"); }) == 39);
    vfs.PutFile("/sdcard/ImplicitFull/Nested/File", Bytes("full"), true);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/ImplicitFull"); }) == 39);
    for (const auto& protected_path :
         {std::string("/"), std::string("/sdcard"), std::string("/data/data/com.example.game"),
          std::string("/sdcard/Android/data/com.example.game"), std::string("/sdcard/Android/obb/com.example.game")}) {
        CHECK(ErrnoOf([&] { vfs.Rename(protected_path, "/sdcard/Moved"); }) == 16);
        CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", protected_path); }) == 16);
    }
    vfs.PutFile("/system/Source/File", Bytes("rom"), false);
    CHECK(ErrnoOf([&] { vfs.Rename("/system/Source", "/sdcard/Moved"); }) == 30);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/system/Moved"); }) == 30);
    vfs.PutFile("/outside/File", {}, false);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/outside/Moved"); }) == 13);
    CHECK(ReadAll(vfs, "/sdcard/Source/File") == "body");

    // Replacing an empty directory retires its identity and old cwd/FD, retaining the source inode.
    vfs.CreateDirectory("/sdcard/Empty");
    const auto old = vfs.OpenDirectory("/sdcard/Empty");
    const auto old_inode = vfs.Stat("/sdcard/Empty").inode;
    const auto source_inode = vfs.Stat("/sdcard/Source").inode;
    vfs.SetWorkingDirectory("/sdcard/Empty");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/EMPTY"); }) == 0);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.WorkingDirectory()); }) == 2);
    vfs.SetWorkingDirectory(old);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.WorkingDirectory()); }) == 2);
    CHECK(vfs.DescriptorInfo(old).inode == old_inode);
    CHECK(vfs.Stat("/sdcard/Empty").inode == source_inode);
    CHECK(vfs.Stat("/sdcard/Empty").inode != old_inode);
    CHECK(ReadAll(vfs, "/sdcard/Empty/File") == "body");
    CHECK(std::filesystem::exists(root.path / kPackage / "sdcard/EMPTY/File"));
    vfs.Close(old);
}

TEST_CASE("VFS sandbox directory rename rejects protected descendants before writing") {
    const TemporaryRoot root("directory-rename-protection");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    vfs.CreateDirectory("/sdcard/Source");
    WriteThrough(vfs, "/sdcard/Source/A", "body");
    SUBCASE("read-only descendant") {
        vfs.PutFile("/sdcard/Source/Readonly", Bytes("base"), false);
        CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Moved"); }) == 13);
    }
    SUBCASE("generated descendant") {
        auto registration = vfs.RegisterGeneratedReadOnly("/sdcard/Source/Generated", 16, [] { return Bytes("proc"); });
        CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Moved"); }) == 13);
    }
    SUBCASE("character device descendant") {
        auto registration =
            vfs.RegisterReadOnlyCharacterDevice("/sdcard/Source/Device", 7, [](std::span<std::byte>) { return 0; });
        CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Moved"); }) == 13);
    }
    SUBCASE("mapped descendant") {
        const auto fd = vfs.Open("/sdcard/Source/A", {.read = true});
        const auto mapping = vfs.CaptureMappingSource(fd);
        CHECK_NOTHROW(vfs.Rename("/sdcard/Source", "/sdcard/Moved"));
        std::array<std::byte, 4> bytes{};
        CHECK(mapping.lease->ReadAt(0, bytes) == 4);
        CHECK(bytes == std::array{std::byte{'b'}, std::byte{'o'}, std::byte{'d'}, std::byte{'y'}});
        CHECK(ReadAll(vfs, "/sdcard/Moved/A") == "body");
        vfs.Close(fd);
        return;
    }
    CHECK(ReadAll(vfs, "/sdcard/Source/A") == "body");
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/Moved")); }) == 2);
    CHECK(std::ranges::none_of(store->Entries(),
                               [](const auto& entry) { return entry.path.starts_with("/sdcard/Moved"); }));
}

TEST_CASE("VFS sandbox directory rename rejects host mount intersections with EXDEV") {
    const TemporaryRoot root("directory-rename-host");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    vfs.CreateDirectory("/sdcard/Source");
    WriteThrough(vfs, "/sdcard/Source/File", "body");
    const auto host = root.path / "host";
    std::filesystem::create_directories(host / "Nested");
    WriteHostFile(host / "Nested/File", "host");
    vfs.MountHostDirectory("/sdcard/Mount", host);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Mount", "/sdcard/Moved"); }) == 16);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Mount"); }) == 16);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Mount/Nested", "/sdcard/Moved"); }) == 18);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Mount/Moved"); }) == 18);
    vfs.MountHostDirectory("/sdcard/Source/Mount", host);
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/Moved"); }) == 18);
    CHECK(ReadAll(vfs, "/sdcard/Source/File") == "body");
    CHECK(HostText(host / "Nested/File") == "host");
}

TEST_CASE("VFS sandbox directory rename rolls back new copies when byte quota is exhausted") {
    const TemporaryRoot root("directory-rename-quota");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage, {.byte_quota = 9});
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    vfs.CreateDirectory("/sdcard/Source");
    vfs.CreateDirectory("/sdcard/Source/Nested");
    WriteThrough(vfs, "/sdcard/Source/Nested/A", "aaa");
    WriteThrough(vfs, "/sdcard/Source/Nested/B", "bbb");
    bool replace_empty = false;
    SUBCASE("new destination") {}
    SUBCASE("existing empty destination") {
        replace_empty = true;
        vfs.CreateDirectory("/sdcard/Target");
    }
    const auto before = store->Entries();
    const auto inode = vfs.Stat("/sdcard/Source").inode;
    // The first copy fits (6 + 3), the second exceeds the quota (9 + 3).
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Source", "/sdcard/TARGET"); }) == 28);
    CHECK(vfs.Stat("/sdcard/Source").inode == inode);
    CHECK(ReadAll(vfs, "/sdcard/Source/Nested/A") == "aaa");
    CHECK(ReadAll(vfs, "/sdcard/Source/Nested/B") == "bbb");
    CHECK(store->UsedBytes() == 6);
    const auto after = store->Entries();
    REQUIRE(after.size() == before.size());
    for (std::size_t i = 0; i < before.size(); ++i) {
        CHECK(after[i].path == before[i].path);
        CHECK(after[i].size == before[i].size);
        CHECK(after[i].is_directory == before[i].is_directory);
    }
    if (replace_empty) {
        CHECK(vfs.ListDirectory("/sdcard/Target").empty());
        CHECK(std::filesystem::exists(root.path / kPackage / "sdcard/Target"));
    } else {
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/Target")); }) == 2);
        CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "sdcard/TARGET"));
    }
}

TEST_CASE("VFS sandbox directory rename materializes clean reloaded files and implicit ancestors") {
    const TemporaryRoot root("directory-rename-reloaded");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        store->WriteFileAtomic("/sdcard/Original/Nested/Stored", Bytes("stored"));
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    // This directory is wholly implicit; the lexically earlier sibling must not stop its snapshot.
    vfs.CreateDirectory("/sdcard/Implicit-Sibling");
    vfs.PutFile("/sdcard/Implicit/Nested/InMemory", Bytes("memory"), true);
    const auto inode = vfs.Stat("/sdcard/Implicit/Nested").inode;
    vfs.PutFile("/sdcard/MovedImplicit/Nested/Retired", {}, true);
    CHECK(vfs.Stat("/sdcard/MovedImplicit/Nested").inode != inode);
    vfs.RemoveFile("/sdcard/MovedImplicit/Nested/Retired");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Implicit", "/sdcard/MovedImplicit"); }) == 0);
    CHECK(vfs.Stat("/sdcard/MovedImplicit/Nested").inode == inode);
    CHECK(ReadAll(vfs, "/sdcard/MovedImplicit/Nested/InMemory") == "memory");
    CHECK(ErrnoOf([&] { vfs.Rename("/sdcard/Original", "/sdcard/MovedStored"); }) == 0);
    CHECK(ReadAll(vfs, "/sdcard/MovedStored/Nested/Stored") == "stored");
    CHECK_FALSE(std::filesystem::exists(root.path / kPackage / "sdcard/Original"));
    CHECK(store->UsedBytes() == 12);
}

TEST_CASE("VFS sandbox persists rename and rmdir metadata immediately") {
    const TemporaryRoot root("metadata");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        vfs.CreateDirectory("/sdcard/tmpdir");
        WriteThrough(vfs, "/sdcard/old.sav", "body");
        vfs.Rename("/sdcard/old.sav", "/sdcard/new.sav");
        vfs.RemoveDirectory("/sdcard/tmpdir");
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(vfs, "/sdcard/new.sav") == "body");
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/old.sav")); }) == 2);
    CHECK(ErrnoOf([&] { static_cast<void>(vfs.Stat("/sdcard/tmpdir")); }) == 2);
}

TEST_CASE("VFS sandbox persists a truncate by path without an open descriptor") {
    const TemporaryRoot root("truncate-path");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        WriteThrough(vfs, "/sdcard/cache.bin", "0123456789");
        vfs.Truncate(std::string_view{"/sdcard/cache.bin"}, 4);
        vfs.FlushAll();
    }
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        CHECK(ReadAll(vfs, "/sdcard/cache.bin") == "0123");
        vfs.Truncate(std::string_view{"/sdcard/cache.bin"}, 6);
        vfs.FlushAll();
    }
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    CHECK(ReadAll(vfs, "/sdcard/cache.bin") == std::string("0123\0\0", 6));
}

TEST_CASE("VFS rename over an open target orphans the replaced node") {
    const TemporaryRoot root("rename-orphan");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);

    WriteThrough(vfs, "/sdcard/victim.sav", "stale");
    WriteThrough(vfs, "/sdcard/source.sav", "fresh");

    // The victim stays open across the rename, exactly the descriptor a
    // game still holds while rotating save slots.
    const auto held = vfs.Open("/sdcard/victim.sav", {.read = true, .write = true});
    vfs.Rename("/sdcard/source.sav", "/sdcard/victim.sav");
    CHECK(ReadAll(vfs, "/sdcard/victim.sav") == "fresh");

    // Closing the orphan is a flush point, but it must not publish the
    // replaced node's stale bytes under the renamed name.
    vfs.Close(held);
    CHECK(ReadAll(vfs, "/sdcard/victim.sav") == "fresh");
    CHECK(Text(store->ReadFile("/sdcard/victim.sav")) == "fresh");
}

TEST_CASE("VFS without a sandbox keeps its in-memory behaviour") {
    VirtualFileSystem vfs;
    CHECK_FALSE(vfs.SandboxAttached());
    vfs.CreateDirectory("/anywhere");
    vfs.CreateDirectory("/anywhere/at");
    WriteThrough(vfs, "/anywhere/at/all.dat", "fine");
    CHECK(ReadAll(vfs, "/anywhere/at/all.dat") == "fine");
    vfs.FlushAll();
}

TEST_CASE("VFS refuses a second sandbox attachment") {
    const TemporaryRoot root("double");
    auto first = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    auto second = SandboxStore::Open(root.path / "com.example.other", "com.example.other", "com.example.other");
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*first, kWritableRoots);
    CHECK(ErrnoOf([&] { vfs.AttachSandbox(*second, kWritableRoots); }) == 17);
    CHECK(ErrnoOf([&] { vfs.AttachSandbox(*second, {}); }) == 17);
}

TEST_CASE("VFS-08 append respects dirty quota and persists across reopen") {
    const TemporaryRoot root("append-quota");
    SandboxConfig config;
    config.byte_quota = 6;
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage, config);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        WriteThrough(vfs, "/sdcard/log", "abc");
        const auto writer = vfs.Open("/sdcard/log", {.write = true, .append = true});
        const auto duplicate = vfs.Duplicate(writer);
        REQUIRE(vfs.Write(duplicate, Bytes("def")) == 3);
        CHECK(vfs.Seek(writer, 0, VfsSeekWhence::begin) == 0);
        const auto generation = vfs.Stat("/sdcard/log").generation;
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.Write(writer, Bytes("x"))); }) == 28);
        CHECK(vfs.Seek(duplicate, 0, VfsSeekWhence::current) == 0);
        CHECK(vfs.Stat("/sdcard/log").generation == generation);
        CHECK(ReadAll(vfs, "/sdcard/log") == "abcdef");
        vfs.Flush(writer);
        vfs.Close(writer);
        vfs.Close(duplicate);
        CHECK(store->UsedBytes() == 6);
    }
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage, config);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        CHECK(ReadAll(vfs, "/sdcard/log") == "abcdef");
        const auto writer = vfs.Open("/sdcard/log", {.write = true, .truncate = true, .append = true});
        CHECK(vfs.Write(writer, Bytes("reset")) == 5);
        vfs.Close(writer);
        CHECK(ReadAll(vfs, "/sdcard/log") == "reset");
    }
}

TEST_CASE("VFS guest volume devices cover sandbox base nodes and unlinked descriptors") {
    const TemporaryRoot root("file-identities");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    store->WriteFileAtomic("/data/data/com.example.game/save", Bytes("disk"));
    VirtualFileSystem vfs;
    vfs.PutFile("/data/data/com.example.game/save", {}, true);
    const auto base_fd = vfs.Open("/data/data/com.example.game/save", {.read = true});
    const auto base = vfs.DescriptorInfo(base_fd);
    bool attached = false;
    SUBCASE("attached sandbox shadows a live base node") {
        vfs.AttachSandbox(*store, kWritableRoots);
        attached = true;
        CHECK(vfs.Stat("/data/data/com.example.game/save").inode != base.inode);
        CHECK(vfs.DescriptorInfo(base_fd).inode == base.inode);
        CHECK(vfs.Stat("/data/data/com.example.game/save").source == VfsSource::sandbox);
    }
    SUBCASE("stat works without a sandbox") {}
    vfs.PutFile("/data/app/base.apk", {}, false);
    vfs.PutFile("/sdcard/base", {}, false);
    vfs.PutFile("/system/base", {}, false);
    vfs.PutFile("/proc/base", {}, false);
    vfs.PutFile("/dev/base", {}, false);
    vfs.PutFile("/data-not-a-volume/base", {}, false);
    std::set<std::uint32_t> devices;
    for (const auto path : {"/data", "/sdcard", "/system", "/proc", "/dev", "/data-not-a-volume"}) {
        const auto info = vfs.Stat(path);
        CHECK(info.device != 0);
        CHECK(devices.insert(info.device).second);
        CHECK(vfs.Stat(std::string(path) + (std::string_view(path) == "/data" ? "/app/base.apk" : "/base")).device ==
              info.device);
    }
    const auto pipe = vfs.CreatePipe();
    CHECK(devices.insert(vfs.DescriptorInfo(pipe.read_descriptor).device).second);
    CHECK(devices.size() == 7);
    CHECK(vfs.Stat("/data/app/base.apk").device == base.device);
    vfs.AddPathAlias("/storage/emulated/0", "/sdcard");
    CHECK(vfs.Stat("/storage/emulated/0/base").device == vfs.Stat("/sdcard/base").device);
    const auto fd = vfs.Open("/data/data/com.example.game/save", {.read = true, .write = true});
    const auto info = vfs.DescriptorInfo(fd);
    const auto bytes = Bytes("changed");
    REQUIRE(vfs.Write(fd, bytes) == bytes.size());
    vfs.Flush(fd);
    vfs.FlushAll();
    CHECK(vfs.Stat("/data/data/com.example.game/save").inode == info.inode);
    CHECK(vfs.DescriptorInfo(fd).device == info.device);
    // Cross-volume rename retains inode; both path and live FD use the last canonical volume.
    vfs.Rename("/data/data/com.example.game/save", "/sdcard/moved");
    const auto moved = vfs.Stat("/sdcard/moved");
    CHECK(moved.inode == info.inode);
    CHECK(moved.device != info.device);
    CHECK(vfs.DescriptorInfo(fd).device == moved.device);
    vfs.RemoveFile("/sdcard/moved");
    CHECK(vfs.DescriptorInfo(fd).inode == moved.inode);
    CHECK(vfs.DescriptorInfo(fd).device == moved.device);
    if (!attached) {
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs("/data")); }) == 95);
        CHECK(ErrnoOf([&] { static_cast<void>(vfs.StatVfs("/sdcard")); }) == 95);
    }
    vfs.Close(fd);
    vfs.Close(base_fd);
    vfs.Close(pipe.read_descriptor);
    vfs.Close(pipe.write_descriptor);
}

TEST_CASE("VFS directory listing survives children whose own stat fails") {
    const TemporaryRoot root("listing-identities");
    auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*store, kWritableRoots);
    std::string parent = "/sdcard";
    const auto find_entry = [](const std::vector<VfsDirectoryEntry>& entries) {
        const auto found = std::ranges::find(entries, "cache", &VfsDirectoryEntry::name);
        REQUIRE(found != entries.end());
        return *found;
    };
    SUBCASE("alias without its target") {
        vfs.CreateDirectory("/sdcard/cache");
        vfs.AddPathAlias("/sdcard/cache", "/data/missing");
    }
    SUBCASE("retired provider path gains children") {
        parent = "/proc/self";
        auto registration =
            vfs.RegisterGeneratedReadOnly("/proc/self/cache", 16, [] { return std::vector<std::byte>(1); });
        registration.reset();
        vfs.PutFile("/proc/self/cache/file", {}, false);
    }
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat(parent + "/cache")), VfsError);
    const auto entries = vfs.ListDirectory(parent);
    const auto entry = find_entry(entries);
    CHECK(entry.is_directory);
    CHECK(entry.inode != 0);
    CHECK(find_entry(vfs.ListDirectory(parent)).inode == entry.inode);
    const auto fd = vfs.OpenDirectory(parent);
    CHECK(vfs.ReadDirectory(fd, entries.size() + 1) == entries);
    vfs.Close(fd);
}

TEST_CASE("sandbox flush persists pages of a live writable mapping") {
    TemporaryRoot root("mapping-flush");
    {
        auto store = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
        VirtualFileSystem vfs;
        vfs.AttachSandbox(*store, kWritableRoots);
        WriteThrough(vfs, "/sdcard/pool", "abcd");
        const auto fd = vfs.Open("/sdcard/pool", {.read = true, .write = true});
        const auto source = vfs.CaptureMappingSource(fd);
        REQUIRE(source.writer != nullptr);
        vfs.Close(fd);
        const auto page = Bytes("X");
        source.writer->SetReadBarrier([&] { source.writer->WriteAt(1, page); });
        CHECK_THROWS_AS(source.writer->WriteAt(4, page), VfsError);
        vfs.FlushAll();
        const auto reader = vfs.Open("/sdcard/pool", {.read = true});
        CHECK(vfs.CaptureMappingSource(reader).writer == nullptr);
    }
    auto reopened = SandboxStore::Open(root.path / kPackage, kPackage, kPackage);
    VirtualFileSystem vfs;
    vfs.AttachSandbox(*reopened, kWritableRoots);
    CHECK(ReadAll(vfs, "/sdcard/pool") == "aXcd");
}
