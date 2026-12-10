#include <doctest/doctest.h>
#include "obb_test_image.h"
#include "runtime/storage/obb/fat_image.h"
#include "runtime/storage/obb/obb_mount_manager.h"

#include <future>

using namespace ogplay::runtime;
namespace sample = ogplay::test::obb;

namespace {
obb::FatImage Parse(const sample::Image& image, VirtualFileSystem& vfs) {
    return obb::FatImage(
        [image](std::uint64_t at, std::span<std::byte> out, std::stop_token) { return image.Read(at, out); },
        image.bytes->size(), [&vfs](std::uint64_t bytes) { return vfs.ReserveResourceMemory(bytes); });
}

std::size_t Find(const obb::FatImage& image, std::string_view name) {
    const auto& entries = image.Entries();
    const auto it = std::ranges::find(entries, name, &obb::FatImage::Entry::path);
    REQUIRE(it != entries.end());
    return static_cast<std::size_t>(it - entries.begin());
}
}  // namespace

TEST_CASE("OBB FAT12 FAT16 FAT32 preserve LFN directories and bounded fragmented reads") {
    for (const auto bits : {12U, 16U, 32U}) {
        CAPTURE(bits);
        VirtualFileSystem vfs;
        const sample::Image input(bits);
        const auto image = Parse(input, vfs);
        REQUIRE(image.Entries().size() == 5);
        const auto file = Find(image, sample::kLongName);
        CHECK(image.Entries()[file].extents.size() == 2);
        CHECK(image.Entries()[Find(image, "EMPTY")].directory);
        CHECK(image.Entries()[Find(image, "SUBDIR/CHILD.TXT")].size == 5);
        CHECK(image.Entries()[Find(image, "lower.txt")].size == 3);
        std::array<std::byte, 300> out{};
        CHECK(image.ReadAt(file, 500, out) == 200);
        CHECK(std::ranges::all_of(std::span(out).first(12), [](auto b) { return b == std::byte('A'); }));
        CHECK(std::ranges::all_of(std::span(out).subspan(12, 188), [](auto b) { return b == std::byte('B'); }));
        CHECK(out[200] == std::byte{});
        CHECK(image.ReadAt(file, 700, out) == 0);
        CHECK(image.Capacity() == std::uint64_t(input.clusters) * 512);
        CHECK(vfs.IoStatistics().resource_memory_bytes > 0);
    }
}

TEST_CASE("OBB FAT rejects corrupt BPB chains directories and duplicate names") {
    for (const auto corruption : {0, 1, 2, 3, 4, 5, 7, 8}) {
        CAPTURE(corruption);
        VirtualFileSystem vfs;
        sample::Image image;
        switch (corruption) {
        case 0: image.Fat(4, image.clusters + 2); break;
        case 1: image.Fat(4, 4); break;
        case 2: image.Fat(4, image.Eoc()); break;
        case 3: image.Entry(image.Cluster(8) + 96, "LOOP       ", 16, 8); break;
        case 4: image.Entry(image.root + 192, "LOWER   TXT", 32, 7, 3); break;
        case 5: image.Put(11, 513, 2); break;
        case 7: image.Put(19, 65535, 2); break;
        case 8: image.Fat(4, 0xff7); break;
        }
        CHECK_THROWS_WITH_AS(Parse(image, vfs), doctest::Contains("FAT image:"), std::runtime_error);
        CHECK(vfs.IoStatistics().resource_memory_bytes == 0);
    }
}

TEST_CASE("OBB FAT validates LFN checksum and retains mixed short names") {
    VirtualFileSystem vfs;
    sample::Image input;
    input.Put(input.root + 13, 0, 1);
    const auto image = Parse(input, vfs);
    CHECK(image.Entries()[Find(image, "RANDOM~1.BIN")].size == 700);
}

TEST_CASE("OBB FAT follows Linux vfat for LFN padding and chains longer than the size") {
    VirtualFileSystem vfs;
    sample::Image input;
    // Garbage after the LFN terminator (Linux stops at NUL) keeps the long name.
    input.Put(input.root + 22, 'X', 2);
    // lower.txt (3 bytes) owns a second, unused cluster; reads stop at the size.
    input.Fat(7, 11);
    input.Fat(11, input.Eoc());
    const auto image = Parse(input, vfs);
    CHECK(image.Entries()[Find(image, sample::kLongName)].size == 700);
    const auto lower = Find(image, "lower.txt");
    std::array<std::byte, 8> out{};
    CHECK(image.ReadAt(lower, 0, out) == 3);
    CHECK(out[0] == std::byte('x'));
}

TEST_CASE("OBB footer validates signatures and reports image length and package") {
    sample::Image input;
    const auto length = input.bytes->size();
    input.Footer();
    const auto footer = obb::ParseFooter(*input.bytes, input.bytes->size());
    REQUIRE(footer);
    CHECK(footer->image_length == length);
    CHECK(footer->package == "org.example.obb");
    CHECK(footer->version == 24);
    input.Put(input.bytes->size() - 4, 0);
    CHECK_FALSE(obb::ParseFooter(*input.bytes, input.bytes->size()));
}

TEST_CASE("OBB manager shares read-only VFS state statuses and force-unlinked readers") {
    VirtualFileSystem vfs;
    // Trusted payload publication under /system must retain its existing path.
    vfs.MountLazyReadOnly(VfsSource::apk, "/system/framework",
                          std::array{VfsLazyMountEntry{"payload", 0, [] { return std::vector<std::byte>{}; }, {}}});
    CHECK(vfs.Stat("/system/framework/payload").size == 0);
    obb::ObbMountManager manager(vfs, 10123);
    sample::Image image;
    image.Footer();
    image.Publish(vfs);
    CHECK(manager.Mount("raw", "/missing", {}, "org.example.obb") == 20);
    CHECK(manager.Mount("raw", "/main.obb", {}, "other") == 25);
    CHECK(manager.Mount("raw", "/main.obb", std::string_view{}, "org.example.obb") == 21);
    CHECK_FALSE(manager.IsMounted("raw"));
    CHECK_FALSE(manager.MountedPath("raw"));
    CHECK(manager.Unmount("raw", false) == 23);
    CHECK(manager.Mount("raw", "/main.obb", {}, "org.example.obb") == 1);
    CHECK(manager.Mount("raw", "/main.obb", {}, "org.example.obb") == 24);
    // Ownership is checked before already-mounted and key handling.
    CHECK(manager.Mount("raw", "/main.obb", {}, "other") == 25);
    const auto root = manager.MountedPath("raw");
    REQUIRE(root);
    CHECK(root->size() == 41);  // "/mnt/obb/" + MD5 hex
    CHECK(manager.IsMounted("raw"));
    const auto path = *root + "/" + std::string(sample::kLongName);
    const auto stat = vfs.Stat(path);
    CHECK(stat.uid == 0);
    CHECK(stat.gid == 50123);  // UserHandle.getSharedAppGid(10123)
    CHECK(stat.Mode() == 0100550);
    CHECK_FALSE(stat.writable);
    CHECK(vfs.Stat(*root + "/empty").is_directory);
    CHECK(vfs.ListDirectory(*root + "/EMPTY").empty());
    CHECK(vfs.ListDirectory(*root).size() == 4);
    CHECK(vfs.StatVfs(path).filesystem_type == 0x4d44);
    CHECK(vfs.StatVfs(path).values[9] == 1);
    CHECK(vfs.StatVfs(path).values[2] == image.clusters);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open(path, {.write = true})), VfsError);
    CHECK_THROWS_AS(vfs.CreateDirectory(*root + "/new"), VfsError);
    CHECK_THROWS_AS(vfs.Chmod(*root + "/empty", 0777), VfsError);
    const auto directory = vfs.OpenDirectory(*root + "/empty");
    CHECK(manager.Unmount("raw", false) == 22);
    vfs.Close(directory);
    const auto fd = vfs.Open(path, {.read = true});
    auto lease = vfs.CaptureReadLease(fd, 0);
    CHECK(manager.Unmount("raw", false) == 22);
    vfs.Close(fd);
    CHECK(manager.Unmount("raw", false) == 22);
    lease.reset();
    const auto mapped_fd = vfs.Open(path, {.read = true});
    auto mapping = vfs.CaptureMappingSource(mapped_fd, [] {});
    vfs.Close(mapped_fd);
    CHECK(manager.Unmount("raw", false) == 22);
    mapping.lease.reset();
    CHECK(manager.Unmount("raw", false) == 2);
    CHECK_FALSE(manager.IsMounted("raw"));
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat(path)), VfsError);
    CHECK(manager.Mount("raw", "/main.obb", {}, "org.example.obb") == 1);
    const auto old = vfs.Open(path, {.read = true});
    auto old_lease = vfs.CaptureReadLease(old, 0);
    CHECK(manager.Unmount("raw", true) == 2);
    CHECK_THROWS_AS(static_cast<void>(vfs.Open(path, {.read = true})), VfsError);
    std::array<std::byte, 8> bytes{};
    CHECK(vfs.Read(old, bytes) == 8);
    CHECK(bytes[0] == std::byte('A'));
    CHECK(old_lease->ReadAt(512, bytes) == 8);
    CHECK(bytes[0] == std::byte('B'));
    vfs.Close(old);
    old_lease.reset();
    // Corrupt FAT with a valid footer yields COULD_NOT_MOUNT.
    image.Fat(4, 4);
    image.Publish(vfs, "/bad.obb");
    CHECK(manager.Mount("bad", "/bad.obb", {}, "org.example.obb") == 21);
}

TEST_CASE("OBB manager shares one vold mount across rawPaths of the same file") {
    VirtualFileSystem vfs;
    sample::Image image;
    image.Footer();
    image.Publish(vfs);
    obb::ObbMountManager manager(vfs);
    CHECK(manager.Mount("a", "/main.obb", {}, "org.example.obb") == 1);
    // vold answers busy for the same vold path; MountService records MOUNTED.
    CHECK(manager.Mount("b", "/main.obb", std::string_view{"key"}, "org.example.obb") == 1);
    REQUIRE(manager.MountedPath("a"));
    CHECK(manager.MountedPath("a") == manager.MountedPath("b"));
    const auto root = *manager.MountedPath("a");
    CHECK(manager.Unmount("a", false) == 2);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat(root)), VfsError);
    // The sibling state survives, but vold no longer reports its path.
    CHECK(manager.IsMounted("b"));
    CHECK_FALSE(manager.MountedPath("b"));
    CHECK(manager.Mount("b", "/main.obb", {}, "org.example.obb") == 24);
    CHECK(manager.Unmount("b", false) == 2);
    CHECK_FALSE(manager.IsMounted("b"));
    CHECK(manager.Mount("b", "/main.obb", {}, "org.example.obb") == 1);
}

TEST_CASE("OBB manager serializes concurrent mounts and tears down session volumes") {
    VirtualFileSystem vfs;
    sample::Image image;
    image.Footer();
    image.Publish(vfs);
    std::string root;
    {
        obb::ObbMountManager manager(vfs);
        auto first =
            std::async(std::launch::async, [&] { return manager.Mount("raw", "/main.obb", {}, "org.example.obb"); });
        auto second =
            std::async(std::launch::async, [&] { return manager.Mount("raw", "/main.obb", {}, "org.example.obb"); });
        const auto a = first.get(), b = second.get();
        CHECK(((a == 1 && b == 24) || (a == 24 && b == 1)));
        root = *manager.MountedPath("raw");
    }
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat(root)), VfsError);
    CHECK(vfs.IoStatistics().resource_memory_bytes == 0);
}

TEST_CASE("OBB mounts pin writable source identity without full-image snapshots") {
    VirtualFileSystem vfs({.resource_memory_budget_bytes = 1024});
    sample::Image image;
    image.Footer();
    vfs.PutFile("/main.obb", *image.bytes, true);
    obb::ObbMountManager manager(vfs);
    CHECK(manager.Mount("raw", "/main.obb", {}, "org.example.obb") == 1);
    CHECK(vfs.IoStatistics().resource_memory_bytes < 1024);
    CHECK_THROWS_AS(vfs.Truncate("/main.obb", 0), VfsError);
    CHECK(manager.Unmount("raw", false) == 2);
    CHECK_NOTHROW(vfs.Truncate("/main.obb", 0));
}

TEST_CASE("OBB empty images publish read-only root and respect FAT memory budget") {
    sample::Image image;
    image.Put(image.root, 0, 1);
    image.Footer();
    VirtualFileSystem vfs;
    image.Publish(vfs);
    obb::ObbMountManager manager(vfs);
    REQUIRE(manager.Mount("raw", "/main.obb", {}, "org.example.obb") == 1);
    const auto root = *manager.MountedPath("raw");
    CHECK(vfs.Stat(root).is_directory);
    CHECK(vfs.ListDirectory(root).empty());
    CHECK(manager.Unmount("raw", false) == 2);
    CHECK_THROWS_AS(static_cast<void>(vfs.Stat(root)), VfsError);
    VirtualFileSystem limited({.resource_memory_budget_bytes = 128});
    image.Publish(limited);
    obb::ObbMountManager denied(limited);
    CHECK(denied.Mount("raw", "/main.obb", {}, "org.example.obb") == 21);
    CHECK_FALSE(denied.IsMounted("raw"));
}

TEST_CASE("OBB FAT directory recursion has a named depth bound") {
    VirtualFileSystem vfs;
    sample::Image input;
    input.Entry(input.Cluster(8) + 96, "DEEP       ", 16, 11);
    for (unsigned c = 11; c < 77; ++c) {
        input.Fat(c, input.Eoc());
        if (c < 76) input.Entry(input.Cluster(c), "DEEP       ", 16, c + 1);
    }
    CHECK_THROWS_WITH_AS(Parse(input, vfs), doctest::Contains("directory depth limit"), std::runtime_error);
}
