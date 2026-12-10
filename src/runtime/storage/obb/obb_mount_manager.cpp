#include "obb_mount_manager.h"
#include "fat_image.h"
#include "ogplay/base/logger.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <openssl/evp.h>

namespace ogplay::runtime::obb {
namespace {
std::uint32_t U32(std::span<const std::byte> b, std::size_t p) {
    std::uint32_t n = 0;
    for (unsigned i = 0; i < 4; ++i)
        n |= std::to_integer<std::uint32_t>(b[p + i]) << (8 * i);
    return n;
}

std::shared_ptr<const VfsReadLease> Source(VirtualFileSystem& vfs, std::string_view path) {
    const auto fd = vfs.Open(path, {.read = true, .require_positioned_read = true});
    std::shared_ptr<const VfsReadLease> source;
    try {  // A protected positioned source also works for writable sandbox nodes:
        // it pins identity and rejects mutation without copying multi-GiB OBBs.
        source = vfs.CaptureMappingSource(fd, [] {}).lease;
    } catch (...) {
        vfs.Close(fd);
        throw;
    }
    vfs.Close(fd);
    return source;
}

std::optional<ObbMetadata> Footer(const VfsReadLease& source) {
    std::array<std::byte, kMaximumFooterSize + 8> buffer{};
    const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), source.Size()));
    const auto tail = std::span(buffer).first(length);
    if (source.ReadAt(source.Size() - length, tail) != length) return {};
    return ParseFooter(tail, source.Size());
}

std::string MountRoot(std::string_view vold_path) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned length{};
    // vold VolumeManager::asecHash: MD5 hex of the vold path under Volume::LOOPDIR.
    if (EVP_Digest(vold_path.data(), vold_path.size(), digest.data(), &length, EVP_md5(), nullptr) != 1 || length != 16)
        throw std::runtime_error("OBB mount path MD5 failed");
    std::string root = "/mnt/obb/";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < length; ++i) {
        root += hex[digest[i] >> 4];
        root += hex[digest[i] & 15];
    }
    return root;
}
}  // namespace

std::optional<ObbMetadata> ParseFooter(std::span<const std::byte> tail, std::uint64_t file_length) {
    constexpr std::size_t header = 24;
    if (tail.size() < header + 9 || tail.size() > file_length) return {};
    const auto tag = tail.size() - 8;
    const auto size = U32(tail, tag);
    if (U32(tail, tag + 4) != 0x01059983 || size <= header || size > kMaximumFooterSize || size > tag) return {};
    const auto footer = tail.subspan(tag - size, size);
    if (U32(footer, 0) != 1) return {};
    const auto name_size = U32(footer, 20);
    if (name_size == 0 || name_size > size - header) return {};
    ObbMetadata result;
    result.version = U32(footer, 4);
    result.flags = U32(footer, 8);
    std::copy_n(footer.begin() + 12, 8, result.salt.begin());
    const auto name = footer.subspan(header, name_size);
    result.package.assign(reinterpret_cast<const char*>(name.data()), name.size());
    result.image_length = file_length - size - 8;
    return result;
}

std::optional<ObbMetadata> Scan(VirtualFileSystem& vfs, std::string_view path) {
    try {
        return Footer(*Source(vfs, path));
    } catch (const VfsError&) {
        return {};
    }
}

ObbMountManager::~ObbMountManager() {
    for (const auto& [root, source] : volumes_) {
        static_cast<void>(source);
        try {
            vfs_.UnmountReadOnly(root, true);
        } catch (const VfsError&) {
        }
    }
}

int ObbMountManager::Mount(std::string_view raw_path, std::string_view canonical_path,
                           std::optional<std::string_view> key, std::string_view package) {
    std::scoped_lock lock(mutex_);
    std::shared_ptr<const VfsReadLease> source;
    std::optional<ObbMetadata> info;
    try {
        source = Source(vfs_, canonical_path);
        info = Footer(*source);
    } catch (const std::exception&) {
        return 20;
    }
    if (!info) return 20;
    if (info->package != package) return 25;
    if (mounts_.contains(raw_path)) return 24;
    try {
        const auto root = MountRoot(canonical_path);
        if (volumes_.contains(root)) {
            // vold reports OpFailedStorageBusy for an already mounted vold path;
            // MountObbAction treats that as success, before the key is used.
            mounts_.emplace(std::string(raw_path), root);
            return 1;
        }
        if (key) return 21;
        const auto image = std::make_shared<FatImage>(
            [source](std::uint64_t offset, std::span<std::byte> output, std::stop_token stop) {
                return source->ReadAt(offset, output, stop);
            },
            info->image_length, [this](std::uint64_t bytes) { return vfs_.ReserveResourceMemory(bytes); });
        auto reported_read = std::make_shared<std::atomic_bool>();
        std::vector<VfsLazyMountEntry> entries;
        entries.reserve(image->Entries().size());
        for (std::size_t i = 0; i < image->Entries().size(); ++i) {
            const auto& entry = image->Entries()[i];
            if (entry.directory)
                entries.push_back({entry.path, 0, {}, {}, true});
            else
                entries.push_back({entry.path,
                                   entry.size,
                                   {},
                                   [image, i, root, reported_read, logger = logger_](
                                       std::uint64_t offset, std::span<std::byte> output, std::stop_token stop) {
                                       const auto got = image->ReadAt(i, offset, output, stop);
                                       if (got && logger && !reported_read->exchange(true))
                                           logger->Write(base::LogLevel::info, "runtime.storage.obb",
                                                         "Read mounted OBB file", {},
                                                         {{"mount_path", root},
                                                          {"entry", image->Entries()[i].path},
                                                          {"offset", offset},
                                                          {"bytes", static_cast<std::uint64_t>(got)}});
                                       return got;
                                   }});
        }
        GuestFileSystemStats stats{{image->ClusterBytes(), image->ClusterBytes(),
                                    image->Capacity() / image->ClusterBytes(), 0, 0, entries.size() + 1, 0, 0, 0, 1,
                                    255},
                                   0x4d44};
        // Stable per-image fsid, independent of the host filesystem.
        for (const auto c : root)
            stats.values[8] = (stats.values[8] * 31 + static_cast<unsigned char>(c)) & INT64_MAX;
        vfs_.MountLazyReadOnly(VfsSource::obb, root, entries, VfsReadOnlyVolume{stats, 0, gid_, 0550});
        volumes_.emplace(root, source);
        mounts_.emplace(std::string(raw_path), root);
        if (logger_)
            logger_->Write(base::LogLevel::info, "runtime.storage.obb", "Mounted read-only OBB", {},
                           {{"raw_path", std::string(raw_path)}, {"mount_path", root}, {"status", "1"}});
        return 1;
    } catch (const std::exception& error) {
        if (logger_) logger_->Write(base::LogLevel::warn, "runtime.storage.obb", error.what());
        return 21;
    }
}

int ObbMountManager::Unmount(std::string_view raw_path, bool force) {
    std::scoped_lock lock(mutex_);
    const auto found = mounts_.find(raw_path);
    if (found == mounts_.end()) return 23;
    // UnmountObbAction unmounts the shared vold path and drops only this
    // rawPath; a sibling rawPath stays recorded, but vold no longer has its
    // path (OpFailedStorageNotFound also counts as a successful unmount).
    if (const auto volume = volumes_.find(found->second); volume != volumes_.end()) {
        try {
            vfs_.UnmountReadOnly(volume->first, force);
        } catch (const VfsError&) {
            return 22;
        }
        volumes_.erase(volume);
    }
    mounts_.erase(found);
    return 2;
}

bool ObbMountManager::IsMounted(std::string_view raw_path) const {
    std::scoped_lock lock(mutex_);
    return mounts_.contains(raw_path);
}

std::optional<std::string> ObbMountManager::MountedPath(std::string_view raw_path) const {
    std::scoped_lock lock(mutex_);
    const auto found = mounts_.find(raw_path);
    // getMountedObbPath asks vold; a path unmounted through a sibling rawPath is gone.
    if (found == mounts_.end() || !volumes_.contains(found->second)) return std::nullopt;
    return found->second;
}
}  // namespace ogplay::runtime::obb
