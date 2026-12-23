// Directory/metadata operations and the per-title sandbox overlay
// (ADR-0020, docs/design/storage-security.md). An overlay file wins over the
// base layer; writes inside the writable namespace reach the host at the
// enumerated flush points, either in the sandbox or, below an in-place host
// directory mount, in that host directory itself.

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

#include "vfs_internal.h"

namespace ogplay::runtime {

namespace {

constexpr std::uint64_t kFilesystemBlockSize = 4096;
constexpr std::uint32_t kExt4Magic = 0xEF53;
constexpr std::uint64_t kReadOnlyFilesystem = 1;

// Linux makedev(0, minor), with a distinct nonzero minor per guest volume.
enum class Volume : std::uint32_t { rootfs = 1, data, sdcard, system, proc, dev, pipefs, obb };

[[nodiscard]] Volume PathVolume(std::string_view path) {
    const auto under = [path](std::string_view root) {
        return path == root || (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/');
    };
    if (under("/mnt/obb")) return Volume::obb;
    if (under("/data")) return Volume::data;
    if (under("/sdcard")) return Volume::sdcard;
    if (under("/system")) return Volume::system;
    if (under("/proc")) return Volume::proc;
    if (under("/dev")) return Volume::dev;
    return Volume::rootfs;
}

[[nodiscard]] constexpr std::uint64_t FilesystemId(std::string_view name) {
    std::uint64_t id = UINT64_C(14695981039346656037);
    for (const auto c : name) {
        id ^= static_cast<unsigned char>(c);
        id *= UINT64_C(1099511628211);
    }
    id &= static_cast<std::uint64_t>(INT64_MAX);
    return id == 0 ? 1 : id;
}

// Names every supported host stores unchanged (the Windows rules are the strictest).
[[nodiscard]] bool PortableHostName(const std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.size() > 255U || name.back() == '.' || name.back() == ' ')
        return false;
    for (const auto character : name) {
        const auto value = static_cast<unsigned char>(character);
        if (value < 0x20U || value == 0x7fU ||
            std::string_view(R"(<>:"|?*\)").find(character) != std::string_view::npos)
            return false;
    }
    static constexpr std::array<std::string_view, 22> kReserved{
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    std::string stem(name.substr(0, name.find('.')));
    for (auto& character : stem)
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    return std::ranges::find(kReserved, stem) == kReserved.end();
}

// tmp + rename beside the target: a crash leaves the old or the new file.
void WriteHostFileAtomic(const std::filesystem::path& target, const std::span<const std::byte> contents,
                         std::string_view guest_path) {
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) throw VfsError(kEio, "cannot create a host directory");
    auto temporary = target;
    temporary += std::string(kHostTemporarySuffix);
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (output && !contents.empty())
            output.write(reinterpret_cast<const char*>(contents.data()), static_cast<std::streamsize>(contents.size()));
        if (!output) {
            output.close();
            std::filesystem::remove(temporary, error);
            throw VfsError(kEio, "cannot write a host file");
        }
    }
    error = hal::ReplaceHostFileAtomic(temporary, target);
    if (error) {
        const auto detail = "cannot replace a host file: guest=" + std::string(guest_path) +
                            " host=" + target.string() + " error=" + std::to_string(error.value()) +
                            " category=" + error.category().name() + " message=" + error.message();
        std::filesystem::remove(temporary, error);
        throw VfsError(kEio, detail);
    }
}

[[nodiscard]] constexpr GuestFileSystemStats SyntheticVolumeStats(std::string_view name, std::uint32_t type,
                                                                  std::uint64_t flags = 0) {
    return {{kFilesystemBlockSize, kFilesystemBlockSize, 0, 0, 0, 0, 0, 0, FilesystemId(name), flags, 255}, type};
}

}  // namespace

std::uint32_t VirtualFileSystem::Impl::AllocateNodeIdLocked() const {
    if (next_node_id_ > UINT32_MAX) throw VfsError(75, "VFS guest inode space exhausted");
    return static_cast<std::uint32_t>(next_node_id_++);
}

void VirtualFileSystem::Impl::SetApplicationOwner(std::string_view data_root, std::uint32_t uid) {
    auto root = NormalizePath(data_root);
    std::vector<std::string> roots{root};
    // Only the standard private root identifies an Android package. Other
    // callers may bind a single arbitrary data directory.
    constexpr std::string_view prefix = "/data/data/";
    if (root.starts_with(prefix) && root.size() > prefix.size() && root.find('/', prefix.size()) == std::string::npos) {
        const auto package = root.substr(prefix.size());
        roots.push_back("/sdcard/android/data/" + package);
        roots.push_back("/sdcard/android/obb/" + package);
    }
    std::scoped_lock lock(mutex_);
    application_owner_roots_ = std::move(roots);
    application_uid_ = uid;
    // Storage can already be mounted and open when the session binds its UID.
    // Detached nodes retain their last owner, as they do across rename.
    ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
        if (open->directory && !open->directory->unlinked) {
            auto& info = open->directory->info;
            info.uid = OwnerLocked(open->directory->path);
            info.gid = info.metadata.group_id.value_or(info.uid);
        } else if (open->file && !open->file->unlinked && !open->file->canonical_path.empty()) {
            open->owner_id = OwnerLocked(open->file->canonical_path);
        }
    });
}

std::uint32_t VirtualFileSystem::Impl::OwnerLocked(std::string_view path) const {
    const auto under = [path](std::string_view root) {
        return path == root || (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/');
    };
    if (const auto* volume = ReadOnlyVolumeLocked(path)) return volume->uid;
    if (std::ranges::any_of(application_owner_roots_, under)) return application_uid_;
    if (under("/data")) return 1000;                         // AID_SYSTEM
    if (under("/sdcard") || under("/storage")) return 1023;  // AID_MEDIA_RW
    return 0;
}

VfsFileInfo VirtualFileSystem::Impl::FileInfoLocked(const File& file, std::uint32_t owner) const {
    auto metadata = file.metadata;
    if (const auto& volume = file.volume) {
        owner = volume->uid;
        metadata.permissions = volume->permissions;
        metadata.group_id = volume->gid;
    }
    return {file.size,
            file.writable,
            file.source,
            false,
            file.generation,
            static_cast<bool>(file.character_device),
            file.character_device ? file.character_device->device_number : 0,
            owner,
            metadata.group_id.value_or(owner),
            metadata,
            static_cast<std::uint32_t>(PathVolume(file.canonical_path)),
            file.inode};
}

VfsFileMetadata& VirtualFileSystem::Impl::PathMetadataLocked(const std::string& path, const VfsFileInfo& info) {
    if (IsReadOnlyPathLocked(path)) throw VfsError(kErofs, "read-only VFS system partition");
    if (!info.writable || (sandbox_ && !IsWritableNamespaceLocked(path)))
        throw VfsError(1, "VFS metadata is not writable by the application");
    return info.is_directory ? directory_metadata_[path] : files_.at(path)->metadata;
}

void VirtualFileSystem::Impl::UpdateDirectoryMetadataLocked(std::string_view path, const VfsFileMetadata& metadata) {
    ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
        if (open->directory && !open->directory->unlinked && open->directory->path == path) {
            open->directory->info.metadata = metadata;
            open->directory->info.gid = metadata.group_id.value_or(open->directory->info.uid);
        }
    });
}

std::uint32_t VirtualFileSystem::Impl::SetUmask(const std::uint32_t mask) {
    std::scoped_lock lock(mutex_);
    return std::exchange(umask_, mask & 0777U);
}

std::optional<std::string> VirtualFileSystem::Impl::ReadLink(std::string_view path, std::uint32_t pid,
                                                             std::string_view executable, bool& alias) const {
    std::scoped_lock lock(mutex_);
    auto normalized = ResolveDataPathLocked(path);
    const auto proc_pid = "/proc/" + std::to_string(pid);
    if (normalized == proc_pid || normalized.starts_with(proc_pid + "/"))
        normalized.replace(0, proc_pid.size(), "/proc/self");
    alias = normalized != ResolvePath(path, working_directory_, {});
    if (normalized == "/proc/self") return std::to_string(pid);
    if (normalized == "/proc/self/exe") return std::string(executable);
    if (normalized == "/proc/self/cwd")
        return working_directory_spelling_ + (working_directory_unlinked_ ? " (deleted)" : "");
    constexpr std::string_view prefix = "/proc/self/fd/";
    if (normalized.starts_with(prefix)) {
        const auto number = std::string_view(normalized).substr(prefix.size());
        std::uint32_t fd{};
        if (number.empty() || (number.size() > 1 && number[0] == '0')) throw VfsError(kEnoent, "invalid proc fd");
        for (const auto ch : number) {
            if (ch < '0' || ch > '9' || fd > (INT32_MAX - static_cast<unsigned>(ch - '0')) / 10U)
                throw VfsError(kEnoent, "invalid proc fd");
            fd = fd * 10U + static_cast<unsigned>(ch - '0');
        }
        const auto& entries = CurrentTableLocked().entries;
        const auto found = entries.find(static_cast<std::int32_t>(fd));
        if (found == entries.end()) throw VfsError(kEnoent, "proc fd is not open");
        const auto& open = *found->second;
        if (open.endpoint) return open.endpoint->name.starts_with("/dev/") ? open.endpoint->name : "/dev/null";
        // Directory descriptors carry no file node.
        if (open.directory) return open.directory->spelling + (open.directory->unlinked ? " (deleted)" : "");
        const auto inode = std::to_string(open.file->inode);
        if (open.object) {
            const auto name = open.object->ProcLinkName();
            return name.empty() ? "socket:[" + inode + "]" : "anon_inode:" + std::string(name);
        }
        if (open.pipe_state) return "pipe:[" + inode + "]";
        return (open.file->spelling.empty() ? open.file->canonical_path : open.file->spelling) +
               (open.file->unlinked ? " (deleted)" : "");
    }
    static_cast<void>(StatLocked(normalized));
    return std::nullopt;
}

void VirtualFileSystem::Impl::CheckTimesLocked(const VfsFileInfo& info, const bool system, const bool explicit_times,
                                               const std::uint32_t uid) const {
    if (system || info.device == static_cast<std::uint32_t>(Volume::rootfs))
        throw VfsError(kErofs, "read-only VFS volume");
    if (explicit_times && info.uid != uid) throw VfsError(1, "timestamps require node ownership");
    if (!explicit_times && info.uid != uid && (!info.writable || (info.Mode() & 0002U) == 0))
        throw VfsError(kEacces, "timestamps require write permission or ownership");
}

void VirtualFileSystem::Impl::SetTimes(const std::string_view path, const std::optional<std::int64_t> millis,
                                       const bool explicit_times, const std::uint32_t uid) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    const auto info = StatLocked(normalized);
    CheckTimesLocked(info, IsReadOnlyPathLocked(normalized), explicit_times, uid);
    if (info.is_directory) {
        auto& metadata = directory_metadata_[normalized];
        if (millis) metadata.modified_millis = *millis;
        UpdateDirectoryMetadataLocked(normalized, metadata);
        InotifyEventLocked(info.inode, 0x4 | 0x40000000);
        InotifyPathLocked(normalized, 0x4, true);
    } else {
        auto& file = *files_.at(normalized);
        if (millis) file.metadata.modified_millis = *millis;
        InotifyFileLocked(file, 0x4);
    }
}

void VirtualFileSystem::Impl::SetTimes(const std::int32_t fd, const std::optional<std::int64_t> millis,
                                       const bool explicit_times, const std::uint32_t uid) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto open = FindDescriptor(fd);
    if (open->endpoint || open->pipe) throw VfsError(1, "stream timestamps are unsupported");
    const auto info = open->directory ? open->directory->info : FileInfoLocked(*open->file, open->owner_id);
    CheckTimesLocked(info, open->directory ? open->directory->system_partition : open->system_partition, explicit_times,
                     uid);
    if (open->directory) {
        if (millis) open->directory->info.metadata.modified_millis = *millis;
        if (!open->directory->unlinked) {
            directory_metadata_[open->directory->path] = open->directory->info.metadata;
            UpdateDirectoryMetadataLocked(open->directory->path, open->directory->info.metadata);
            InotifyPathLocked(open->directory->path, 0x4, true);
        }
        InotifyEventLocked(info.inode, 0x4 | 0x40000000);
    } else {
        if (millis) open->file->metadata.modified_millis = *millis;
        InotifyFileLocked(*open->file, 0x4);
    }
}

void VirtualFileSystem::Impl::SetLastModified(std::string_view path, std::int64_t millis) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    const auto info = StatLocked(normalized);
    if (millis < 0 || millis / 1000 > INT32_MAX) throw VfsError(22, "timestamp is outside API19 time_t");
    auto& metadata = PathMetadataLocked(normalized, info);
    metadata.modified_millis = millis;
    if (info.is_directory) UpdateDirectoryMetadataLocked(normalized, metadata);
    if (info.is_directory) {
        InotifyEventLocked(info.inode, 0x4 | 0x40000000);
        InotifyPathLocked(normalized, 0x4, true);
    } else
        InotifyFileLocked(*files_.at(normalized), 0x4);
}

namespace {
void ApplyChown(const VfsFileInfo& info, VfsFileMetadata& metadata, const bool read_only, std::uint32_t uid,
                std::uint32_t gid, std::uint32_t caller_uid, std::uint32_t caller_gid) {
    if (read_only) throw VfsError(kErofs, "read-only VFS volume");
    if (uid != UINT32_MAX && (caller_uid != info.uid || uid != info.uid)) throw VfsError(1, "chown requires CAP_CHOWN");
    if (gid != UINT32_MAX && (caller_uid != info.uid || (gid != caller_gid && gid != info.gid)))
        throw VfsError(1, "chgrp requires ownership and group membership");
    if (gid != UINT32_MAX) metadata.group_id = gid;
    if (!info.is_directory) {
        // notify_change kills SGID only when group-executable (otherwise mandatory locking).
        auto mode = info.Mode() & 07777U;
        mode &= ~04000U;
        if (mode & 0010U) mode &= ~02000U;
        metadata.permissions = mode;
    }
}
}  // namespace

void VirtualFileSystem::Impl::Chown(std::string_view path, std::uint32_t uid, std::uint32_t gid,
                                    std::uint32_t caller_uid, std::uint32_t caller_gid) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    const auto info = StatLocked(normalized);
    // Check read-only before materializing metadata (and before ownership checks).
    const bool read_only = PathVolume(normalized) == Volume::rootfs || IsReadOnlyPathLocked(normalized);
    if (read_only) throw VfsError(kErofs, "read-only VFS volume");
    if (info.is_directory) {
        auto& metadata = directory_metadata_[normalized];
        ApplyChown(info, metadata, false, uid, gid, caller_uid, caller_gid);
        UpdateDirectoryMetadataLocked(normalized, metadata);
        InotifyEventLocked(info.inode, 0x4 | 0x40000000);
        InotifyPathLocked(normalized, 0x4, true);
    } else {
        auto& file = *files_.at(normalized);
        ApplyChown(info, file.metadata, false, uid, gid, caller_uid, caller_gid);
        InotifyFileLocked(file, 0x4);
    }
}

void VirtualFileSystem::Impl::Fchown(std::int32_t fd, std::uint32_t uid, std::uint32_t gid, std::uint32_t caller_uid,
                                     std::uint32_t caller_gid) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto open = FindDescriptor(fd);
    if (open->endpoint) throw VfsError(1, "stream ownership is unsupported");
    const auto info = open->directory ? open->directory->info : FileInfoLocked(*open->file, open->owner_id);
    const auto& path = open->directory ? open->directory->path : open->file->canonical_path;
    const bool read_only = !open->pipe && !open->object &&
                           (PathVolume(path) == Volume::rootfs ||
                            (open->directory ? open->directory->system_partition : open->system_partition));
    if (open->directory) {
        auto& metadata = open->directory->info.metadata;
        ApplyChown(info, metadata, read_only, uid, gid, caller_uid, caller_gid);
        open->directory->info.gid = metadata.group_id.value_or(info.uid);
        if (!open->directory->unlinked) {
            directory_metadata_[path] = metadata;
            UpdateDirectoryMetadataLocked(path, metadata);
            InotifyPathLocked(path, 0x4, true);
        }
        InotifyEventLocked(info.inode, 0x4 | 0x40000000);
    } else {
        ApplyChown(info, open->file->metadata, read_only, uid, gid, caller_uid, caller_gid);
        if (!open->pipe && !open->object) InotifyFileLocked(*open->file, 0x4);
    }
}

void VirtualFileSystem::Impl::Chmod(std::string_view path, std::uint32_t mode) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    const auto info = StatLocked(normalized);
    auto& metadata = PathMetadataLocked(normalized, info);
    metadata.permissions = mode & 07777U;
    if (info.is_directory) UpdateDirectoryMetadataLocked(normalized, metadata);
    if (info.is_directory) {
        InotifyEventLocked(info.inode, 0x4 | 0x40000000);
        InotifyPathLocked(normalized, 0x4, true);
    } else
        InotifyFileLocked(*files_.at(normalized), 0x4);
}

void VirtualFileSystem::Impl::Fchmod(std::int32_t fd, std::uint32_t mode) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto open = FindDescriptor(fd);
    if (open->directory ? open->directory->system_partition : open->system_partition)
        throw VfsError(kErofs, "read-only VFS system partition");
    if (open->directory && !open->directory->unlinked) {
        const auto& path = open->directory->path;
        auto& metadata = PathMetadataLocked(path, open->directory->info);
        metadata.permissions = mode & 07777U;
        UpdateDirectoryMetadataLocked(path, metadata);
    } else if (open->directory && open->directory->info.writable) {
        open->directory->info.metadata.permissions = mode & 07777U;
    } else if (open->file && open->file->writable) {
        open->file->metadata.permissions = mode & 07777U;
    } else {
        throw VfsError(1, "VFS descriptor metadata is not writable by the application");
    }
    if (open->directory) {
        InotifyEventLocked(open->directory->info.inode, 0x4 | 0x40000000);
        if (!open->directory->unlinked) InotifyPathLocked(open->directory->path, 0x4, true, open->directory->spelling);
    } else if (!open->object && !open->pipe)
        InotifyFileLocked(*open->file, 0x4);
}

VfsFileInfo VirtualFileSystem::Impl::Stat(const std::string_view path) const {
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    return StatLocked(normalized);
}

std::optional<VfsFileInfo> VirtualFileSystem::Impl::TryStat(const std::string_view path) const {
    std::scoped_lock lock(mutex_);
    return TryStatLocked(ResolveDataPathLocked(path));
}

VfsFileInfo VirtualFileSystem::Impl::StatLocked(const std::string& normalized) const {
    if (auto info = TryStatLocked(normalized)) return std::move(*info);
    throw VfsError(kEnoent, "VFS file not found");
}

std::optional<VfsFileInfo> VirtualFileSystem::Impl::TryStatLocked(const std::string& normalized) const {
    const auto found = files_.find(normalized);
    if (found != files_.end()) {
        const auto& file = *found->second;
        // Retired generated files and character devices no longer exist.
        if ((file.generated && !file.generated->active) || (file.character_device && !file.character_device->active))
            return std::nullopt;
        return FileInfoLocked(file, OwnerLocked(normalized));
    }
    if (IsDirectoryLocked(normalized)) return DirectoryInfoLocked(normalized);
    return std::nullopt;
}

GuestFileSystemStats VirtualFileSystem::Impl::StatVfs(std::string_view path) const {
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    static_cast<void>(StatLocked(normalized));
    return VolumeStatsLocked(normalized);
}

GuestFileSystemStats VirtualFileSystem::Impl::StatVfs(std::int32_t descriptor) const {
    std::scoped_lock lock(mutex_);
    const auto open = FindDescriptor(descriptor);
    if (open->pipe) return SyntheticVolumeStats("pipefs", 0x50495045);
    if (!open->directory && open->file->volume) return open->file->volume->statistics;
    return VolumeStatsLocked(open->directory ? open->directory->path : open->file->canonical_path);
}

GuestFileSystemStats VirtualFileSystem::Impl::VolumeStatsLocked(std::string_view path) const {
    if (const auto* volume = ReadOnlyVolumeLocked(path)) return volume->statistics;
    switch (PathVolume(path)) {
    case Volume::data: return SandboxStatsLocked(kExt4Magic);
    case Volume::sdcard: return SandboxStatsLocked(0x65735546);
    case Volume::proc: return SyntheticVolumeStats("proc", 0x9FA0);
    case Volume::dev: return SyntheticVolumeStats("dev", 0x01021994);
    case Volume::obb: return SyntheticVolumeStats("obb", 0x4d44, kReadOnlyFilesystem);
    case Volume::system: break;
    default: return SyntheticVolumeStats("rootfs", 0x858458F6, kReadOnlyFilesystem);
    }

    auto stats = SyntheticVolumeStats("system", kExt4Magic, kReadOnlyFilesystem);
    std::uint64_t bytes = 0;
    std::uint64_t nodes = 0;
    for (auto it = files_.lower_bound("/system"); it != files_.end() && it->first.starts_with("/system"); ++it) {
        const auto& [name, file] = *it;
        if ((name != "/system" && !name.starts_with("/system/")) || (file->generated && !file->generated->active) ||
            (file->character_device && !file->character_device->active))
            continue;
        if (file->size > UINT64_MAX - bytes) throw VfsError(75, "system volume size exceeds statistics range");
        bytes += file->size;
        ++nodes;
    }
    for (auto it = directories_.lower_bound("/system"); it != directories_.end() && it->first.starts_with("/system");
         ++it) {
        if (IsReadOnlyPathLocked(it->first)) ++nodes;
    }
    stats.values[2] = bytes / kFilesystemBlockSize + (bytes % kFilesystemBlockSize != 0);
    stats.values[5] = nodes;
    return stats;
}

GuestFileSystemStats VirtualFileSystem::Impl::SandboxStatsLocked(std::uint32_t filesystem_type) const {
    if (!sandbox_) throw VfsError(95, "filesystem statistics require the attached sandbox volume");
    const auto quota = sandbox_->QuotaBytes();
    if (quota > static_cast<std::uint64_t>(INT64_MAX) || sandbox_->UsedBytes() > quota)
        throw VfsError(75, "sandbox quota exceeds supported filesystem statistics range");
    const auto persisted = static_cast<std::int64_t>(sandbox_->UsedBytes());
    if (dirty_overlay_delta_ > 0 && persisted > INT64_MAX - dirty_overlay_delta_)
        throw VfsError(75, "sandbox dirty quota exceeds statistics range");
    const auto used = persisted + dirty_overlay_delta_;
    if (used < 0 || static_cast<std::uint64_t>(used) > quota)
        throw VfsError(5, "sandbox dirty quota accounting is inconsistent");
    // Persisted metadata and pending new overlay files share the same entry
    // budget. Immutable base entries and in-place host files do not consume it.
    std::set<std::string, std::less<>> entries;
    for (const auto& entry : sandbox_->Entries())
        entries.insert(NormalizePath(entry.path));
    for (const auto& [_, file] : files_)
        if (file->dirty && !file->overlay_path.empty() && !file->in_place) entries.insert(file->overlay_path);
    const auto entry_quota = sandbox_->EntryQuota();
    const auto free_entries = entry_quota > entries.size() ? entry_quota - entries.size() : 0;
    const auto fsid = FilesystemId(sandbox_->InstallationId() + "/" + sandbox_->Package());
    constexpr auto block = kFilesystemBlockSize;
    const auto free = (quota - static_cast<std::uint64_t>(used)) / block;
    // Explicit virtual quota volume: no reserved blocks or mount-option
    // flags. namemax is the existing encoded backing-name upper bound;
    // escaping overhead can reject a guest name sooner.
    return {{block, block, quota / block, free, free, entry_quota, free_entries, free_entries, fsid, 0,
             SandboxStore::MaximumEncodedNameBytes()},
            filesystem_type};
}

std::vector<VfsDirectoryEntry> VirtualFileSystem::Impl::ListDirectory(const std::string_view path) const {
    std::scoped_lock lock(mutex_);
    auto prefix = ResolveDataPathLocked(path);
    if (prefix.empty() || prefix.back() != '/') prefix.push_back('/');
    // Order and deduplication use the folded keys, while names exposed to the guest keep their spelling.
    std::map<std::string, VfsDirectoryEntry, std::less<>> children;
    const auto collect = [&](const std::string& key, const std::string_view spelling, const bool leaf_is_directory,
                             const bool character_device) {
        if (!key.starts_with(prefix)) return;
        const auto remainder = std::string_view(key).substr(prefix.size());
        if (remainder.empty()) return;
        const auto slash = remainder.find('/');
        const bool is_leaf = slash == std::string_view::npos;
        const bool is_directory = !is_leaf || leaf_is_directory;
        const auto name = remainder.substr(0, slash);
        auto& entry = children[std::string(name)];
        if (entry.name.empty() || (is_directory && !entry.is_directory) || (is_leaf && leaf_is_directory)) {
            entry = {std::string(spelling.substr(prefix.size(), name.size())), is_directory,
                     is_leaf && character_device};
        }
    };
    for (auto it = files_.lower_bound(prefix); it != files_.end() && it->first.starts_with(prefix); ++it) {
        if ((!it->second->generated || it->second->generated->active) &&
            (!it->second->character_device || it->second->character_device->active)) {
            collect(it->first, it->second->spelling, false, it->second->character_device != nullptr);
        }
    }
    for (auto it = directories_.lower_bound(prefix); it != directories_.end() && it->first.starts_with(prefix); ++it) {
        collect(it->first, it->second, true, false);
    }
    std::vector<VfsDirectoryEntry> entries;
    entries.reserve(children.size());
    for (auto& child : children) {
        child.second.inode = EntryInodeLocked(prefix + child.first);
        entries.push_back(std::move(child.second));
    }
    return entries;
}

bool VirtualFileSystem::Impl::IsDirectoryLocked(const std::string& path) const {
    if (path == "/") return true;
    if (directories_.contains(path)) return true;
    auto prefix = path;
    prefix.push_back('/');
    for (auto file = files_.lower_bound(prefix); file != files_.end() && file->first.starts_with(prefix); ++file) {
        if ((!file->second->generated || file->second->generated->active) &&
            (!file->second->character_device || file->second->character_device->active))
            return true;
    }
    for (const auto& [alias, target] : aliases_) {
        static_cast<void>(target);
        if (alias == path || alias.starts_with(prefix)) return true;
    }
    const auto directory = directories_.lower_bound(prefix);
    return directory != directories_.end() && directory->first.starts_with(prefix);
}

std::uint32_t VirtualFileSystem::Impl::DirectoryInodeLocked(const std::string& path) const {
    auto inode = directory_inodes_.find(path);
    if (inode == directory_inodes_.end()) inode = directory_inodes_.emplace(path, AllocateNodeIdLocked()).first;
    return inode->second;
}

std::uint32_t VirtualFileSystem::Impl::EntryInodeLocked(const std::string& path) const {
    // A child name can itself be an alias; identity follows the canonical
    // lookup used by stat. The enumerated path is the fallback for an alias
    // whose target is gone.
    const auto canonical = ResolveDataPathLocked(path);
    for (const auto& candidate : {canonical, path}) {
        const auto found = files_.find(candidate);
        if (found != files_.end() && (!found->second->generated || found->second->generated->active) &&
            (!found->second->character_device || found->second->character_device->active))
            return found->second->inode;
        if (IsDirectoryLocked(candidate)) return DirectoryInodeLocked(candidate);
    }
    return DirectoryInodeLocked(path);
}

VfsFileInfo VirtualFileSystem::Impl::DirectoryInfoLocked(const std::string& path) const {
    const bool writable = !IsReadOnlyPathLocked(path) && (sandbox_ == nullptr || IsWritableNamespaceLocked(path));
    VfsSource source = VfsSource::runtime;
    if (!writable) {
        auto prefix = path;
        if (prefix != "/") prefix.push_back('/');
        const auto child = files_.lower_bound(prefix);
        if (child != files_.end() && child->first.starts_with(prefix)) {
            source = child->second->source;
        }
    }
    const auto owner = OwnerLocked(path);
    const auto metadata = directory_metadata_.find(path);
    auto attributes = metadata != directory_metadata_.end() ? metadata->second : VfsFileMetadata{};
    if (const auto* volume = ReadOnlyVolumeLocked(path)) {
        attributes.permissions = volume->permissions;
        attributes.group_id = volume->gid;
        for (const auto& mount : mounts_)
            if (path == mount.root || path.starts_with(mount.root + "/")) source = mount.source;
    }
    return {0,
            writable,
            source,
            true,
            0,
            false,
            0,
            owner,
            attributes.group_id.value_or(owner),
            attributes,
            static_cast<std::uint32_t>(PathVolume(path)),
            DirectoryInodeLocked(path)};
}

bool VirtualFileSystem::Impl::IsWritableNamespaceLocked(const std::string& path) const {
    for (const auto& root : writable_roots_) {
        if (path == root) return true;
        if (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/') {
            return true;
        }
    }
    return false;
}

namespace {

// A dirty overlay node holds (size - persisted_size) bytes that the store
// has not seen yet; everything else contributes nothing. In-place host
// files live outside the sandbox quota.
[[nodiscard]] std::int64_t DirtyContribution(const File& file) {
    if (!file.dirty || file.overlay_path.empty() || file.in_place) return 0;
    return static_cast<std::int64_t>(file.size) - static_cast<std::int64_t>(file.persisted_size);
}

}  // namespace

const VirtualFileSystem::Impl::HostWriteRoot*
VirtualFileSystem::Impl::HostWriteRootLocked(const std::string_view path) const {
    for (const auto& root : host_write_roots_) {
        if (path == root.root ||
            (path.starts_with(root.root) && path.size() > root.root.size() && path[root.root.size()] == '/'))
            return &root;
    }
    return nullptr;
}

std::filesystem::path VirtualFileSystem::Impl::HostWritePathLocked(const HostWriteRoot& root, const std::string& path,
                                                                   const std::string_view spelling) const {
    // ASCII folding keeps the length, so a matching spelling lines up byte for byte.
    const std::string_view spelled = spelling.size() == path.size() ? spelling : std::string_view(path);
    auto host = root.directory;
    for (auto cursor = root.root.size() + 1U; cursor < path.size();) {
        const auto end = std::min(path.find('/', cursor), path.size());
        auto name = spelled.substr(cursor, end - cursor);
        // An existing directory keeps the name it already has on the host.
        if (end != path.size()) {
            if (const auto directory = directories_.find(std::string_view(path).substr(0, end));
                directory != directories_.end() && directory->second.size() == end)
                name = std::string_view(directory->second).substr(cursor, end - cursor);
        }
        host /= std::string(name);
        cursor = end + 1U;
    }
    return host;
}

void VirtualFileSystem::Impl::RequireHostNameLocked(const std::string& path, const std::string_view spelling) const {
    if (sandbox_ == nullptr || HostWriteRootLocked(path) == nullptr) return;
    const auto spelled = spelling.size() == path.size() ? spelling : std::string_view(path);
    if (!PortableHostName(spelled.substr(spelled.rfind('/') + 1U)))
        throw VfsError(kEinval, "name cannot be stored in the host data directory");
}

void VirtualFileSystem::Impl::MarkOverlayLocked(const std::string& path, File& file) {
    if (sandbox_ == nullptr || !IsWritableNamespaceLocked(path)) return;
    const bool in_place = HostWriteRootLocked(path) != nullptr;
    if (!file.overlay_path.empty() && file.in_place == in_place) {
        file.overlay_path = path;
        return;
    }
    // Joining a store, or moving between them: nothing of this node is
    // persisted there yet.
    dirty_overlay_delta_ -= DirtyContribution(file);
    if (!file.overlay_path.empty()) file.persisted_size = 0;
    file.overlay_path = path;
    file.in_place = in_place;
    dirty_overlay_delta_ += DirtyContribution(file);
}

void VirtualFileSystem::Impl::SetNodeSizeDirtyLocked(File& file, const std::uint64_t size, const bool dirty) {
    dirty_overlay_delta_ -= DirtyContribution(file);
    file.size = size;
    file.dirty = dirty;
    dirty_overlay_delta_ += DirtyContribution(file);
}

void VirtualFileSystem::Impl::FlushFileLocked(File& file) {
    if (sandbox_ == nullptr || !file.dirty || file.overlay_path.empty()) {
        return;
    }
    Materialize(file);
    if (file.in_place) {
        const auto* root = HostWriteRootLocked(file.overlay_path);
        if (root == nullptr) throw VfsError(kEio, "in-place host mount is not registered");
        WriteHostFileAtomic(HostWritePathLocked(*root, file.overlay_path, file.spelling), file.contents, file.spelling);
    } else {
        // The store keeps the guest's spelling for new host names.
        sandbox_->WriteFileAtomic(file.spelling.size() == file.overlay_path.size()
                                      ? std::string_view(file.spelling)
                                      : std::string_view(file.overlay_path),
                                  file.contents);
    }
    dirty_overlay_delta_ -= DirtyContribution(file);
    file.persisted_size = file.size;
    file.dirty = false;
}

void VirtualFileSystem::Impl::RequireSandboxQuotaLocked(const File& target,
                                                        const std::uint64_t prospective_size) const {
    if (sandbox_ == nullptr || target.overlay_path.empty() || target.in_place) return;
    // Store bytes plus every dirty node's unpersisted delta, with the
    // target's contribution replaced by the prospective size. O(1): the
    // aggregate is maintained at each size/dirty mutation.
    const auto projected = static_cast<std::int64_t>(sandbox_->UsedBytes()) + dirty_overlay_delta_ -
                           DirtyContribution(target) + static_cast<std::int64_t>(prospective_size) -
                           static_cast<std::int64_t>(target.persisted_size);
    if (projected < 0) {
        throw VfsError(kEio, "sandbox quota accounting is inconsistent");
    }
    if (static_cast<std::uint64_t>(projected) > sandbox_->QuotaBytes()) {
        throw VfsError(kEnospc, "sandbox byte quota exhausted by dirty VFS data");
    }
}

// Metadata changes land immediately: there is no later point that would
// obviously own them.
void VirtualFileSystem::Impl::PersistDirectoryLocked(const std::string& path, const std::string_view spelling) {
    if (sandbox_ == nullptr || !IsWritableNamespaceLocked(path)) return;
    if (const auto* root = HostWriteRootLocked(path)) {
        std::error_code error;
        std::filesystem::create_directories(HostWritePathLocked(*root, path, spelling), error);
        if (error) throw VfsError(kEio, "cannot create a host directory");
        return;
    }
    sandbox_->CreateDirectory(spelling.size() == path.size() ? spelling : std::string_view(path));
}

// A deletion removes the stored copy and nothing more: an overlay-mode base
// file (ephemeral sessions) is gone for this session only.
void VirtualFileSystem::Impl::PersistRemovalLocked(const std::string& path, const std::string_view spelling) {
    if (sandbox_ == nullptr || !IsWritableNamespaceLocked(path)) return;
    if (const auto* root = HostWriteRootLocked(path)) {
        std::error_code error;
        std::filesystem::remove(HostWritePathLocked(*root, path, spelling), error);
        if (error == std::errc::directory_not_empty) throw VfsError(kEnotempty, "host directory is not empty");
        if (error) throw VfsError(kEio, "cannot remove a host path");
        return;
    }
    sandbox_->Remove(path);
}

std::int32_t VirtualFileSystem::Impl::OpenDirectory(const std::string_view path, const bool large_file,
                                                    const bool no_follow, const bool non_blocking) {
    const auto notify = InotifyNotify();
    auto entries = ListDirectory(path);
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    if (files_.contains(normalized)) {
        throw VfsError(kEnotdir, "VFS path is not a directory");
    }
    if (!IsDirectoryLocked(normalized)) {
        throw VfsError(kEnoent, "VFS directory not found");
    }
    const auto descriptor = AllocateDescriptor();
    auto directory = std::make_shared<OpenDirectoryState>();
    directory->entries = std::move(entries);
    directory->info = DirectoryInfoLocked(normalized);
    directory->system_partition = IsReadOnlyPathLocked(normalized);
    directory->path = normalized;
    directory->spelling = PreserveSpelling(
        normalized, !path.empty() && path.front() == '/'
                        ? std::string(path)
                        : (working_directory_spelling_ == "/" ? std::string("/") : working_directory_spelling_ + "/") +
                              std::string(path));
    auto opened = std::make_shared<OpenFile>(nullptr, 0, true, false, std::move(directory));
    opened->non_blocking = non_blocking;
    opened->large_file = large_file;
    opened->no_follow = no_follow;
    InotifyOpenLocked(*opened);
    CurrentTableLocked().entries.emplace(descriptor, std::move(opened));
    return descriptor;
}

std::vector<VfsDirectoryEntry> VirtualFileSystem::Impl::ReadDirectory(const std::int32_t descriptor,
                                                                      const std::size_t maximum) {
    const auto notify = InotifyNotify();
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    std::scoped_lock operation(open->mutex);
    if (!open->directory) {
        throw VfsError(kEnotdir, "VFS descriptor is not a directory");
    }
    auto& state = *open->directory;
    std::vector<VfsDirectoryEntry> page;
    while (state.cursor < state.entries.size() && page.size() < maximum) {
        page.push_back(state.entries[state.cursor++]);
    }
    {
        std::scoped_lock lock(mutex_);
        InotifyEventLocked(state.info.inode, 0x1 | 0x40000000);
        if (!state.unlinked) InotifyPathLocked(state.path, 0x1, true, state.spelling);
    }
    return page;
}

VfsFileInfo VirtualFileSystem::Impl::DescriptorInfo(const std::int32_t descriptor) const {
    std::scoped_lock lock(mutex_);
    const auto& entries = CurrentTableLocked().entries;
    const auto found = entries.find(descriptor);
    // Stream endpoints keep their historical fstat behaviour: no metadata.
    if (found == entries.end() || found->second->endpoint) {
        throw VfsError(kEbadf, "VFS descriptor is not open");
    }
    const auto& open = found->second;
    if (open->directory) return open->directory->info;
    auto info = FileInfoLocked(*open->file, open->owner_id);
    if (open->pipe) info.device = static_cast<std::uint32_t>(Volume::pipefs);
    info.is_socket = static_cast<bool>(open->object);
    if (open->object) info.descriptor_mode = open->object->StatMode();
    return info;
}

void VirtualFileSystem::Impl::CreateDirectory(const std::string_view path, std::optional<std::uint32_t> mode) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    if (files_.contains(normalized)) {
        throw VfsError(kEexist, "VFS path already holds a file");
    }
    if (IsDirectoryLocked(normalized)) {
        throw VfsError(kEexist, "VFS directory already exists");
    }
    if (IsReadOnlyPathLocked(normalized)) throw VfsError(kErofs, "read-only VFS system partition");
    if (sandbox_ != nullptr && !IsWritableNamespaceLocked(normalized)) {
        throw VfsError(kEacces, "VFS path is outside the writable namespace");
    }
    const auto slash = normalized.rfind('/');
    const auto parent = slash == 0 ? std::string("/") : normalized.substr(0, slash);
    if (parent != "/" && !IsDirectoryLocked(parent)) {
        throw VfsError(kEnoent, "VFS parent directory does not exist");
    }
    auto spelling = NewPathSpellingLocked(normalized, path);
    RequireHostNameLocked(normalized, spelling);
    PersistDirectoryLocked(normalized, spelling);
    directories_.emplace(normalized, std::move(spelling));
    if (mode) directory_metadata_[normalized].permissions = (*mode & 07777U) & ~umask_;
    InotifyPathLocked(normalized, 0x100, true, directories_.at(normalized));
}

void VirtualFileSystem::Impl::RemoveFile(const std::string_view path) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    const auto found = files_.find(normalized);
    if (found == files_.end()) {
        if (IsDirectoryLocked(normalized)) {
            throw VfsError(kEisdir, "VFS path is a directory");
        }
        throw VfsError(kEnoent, "VFS file not found");
    }
    if (IsReadOnlyPathLocked(normalized)) throw VfsError(kErofs, "read-only VFS system partition");
    if (!found->second->writable || found->second->character_device) {
        throw VfsError(kEacces, "VFS file is read-only");
    }
    PersistRemovalLocked(normalized, found->second->spelling);
    // Open descriptors may keep the unlinked node alive, but close/fsync on
    // that orphan must not publish the deleted pathname again.
    SetNodeSizeDirtyLocked(*found->second, found->second->size, false);
    found->second->overlay_path.clear();
    InotifyUnlinkLocked(*found->second);
    files_.erase(found);
}

void VirtualFileSystem::Impl::RemoveDirectory(const std::string_view path) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    if (normalized == "/") throw VfsError(kEbusy, "VFS root cannot be removed");
    if (sandbox_ != nullptr &&
        std::ranges::find(sandbox_->SemanticRoots(), normalized) != sandbox_->SemanticRoots().end()) {
        throw VfsError(kEbusy, "sandbox semantic root cannot be removed");
    }
    if (sandbox_ != nullptr &&
        std::ranges::any_of(host_write_roots_, [&](const auto& root) { return root.root == normalized; })) {
        throw VfsError(kEbusy, "host data directory mount root cannot be removed");
    }
    if (files_.contains(normalized)) {
        throw VfsError(kEnotdir, "VFS path is not a directory");
    }
    if (!IsDirectoryLocked(normalized)) {
        throw VfsError(kEnoent, "VFS directory not found");
    }
    if (IsReadOnlyPathLocked(normalized)) throw VfsError(kErofs, "read-only VFS system partition");
    auto prefix = normalized;
    prefix.push_back('/');
    const auto child_file = files_.lower_bound(prefix);
    if (child_file != files_.end() && child_file->first.starts_with(prefix)) {
        throw VfsError(kEnotempty, "VFS directory is not empty");
    }
    const auto child_directory = directories_.lower_bound(prefix);
    if (child_directory != directories_.end() && child_directory->first.starts_with(prefix)) {
        throw VfsError(kEnotempty, "VFS directory is not empty");
    }
    if (!directories_.contains(normalized)) {
        // Implicit directories exist only through their children, and the
        // checks above proved there are none left.
        throw VfsError(kEnoent, "VFS directory not found");
    }
    PersistRemovalLocked(normalized, directories_.at(normalized));
    InotifyUnlinkDirectoryLocked(normalized);
    directories_.erase(normalized);
    directory_metadata_.erase(normalized);
    directory_inodes_.erase(normalized);
    if (working_directory_ == normalized) {
        working_directory_unlinked_ = true;
        working_directory_.reset();
    }
    ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
        if (open->directory && open->directory->path == normalized) open->directory->unlinked = true;
    });
}

void VirtualFileSystem::Impl::MoveFileNodeLocked(const std::string& source, const std::string& target,
                                                 const std::shared_ptr<File>& file, std::string spelling) {
    auto canonical_target = target;
    files_.erase(source);
    if (const auto replaced = files_.find(target); replaced != files_.end() && replaced->second != file) {
        // The node being replaced may live on through open descriptors,
        // but a later close/fsync on that orphan must not overwrite the
        // renamed content under the same name.
        SetNodeSizeDirtyLocked(*replaced->second, replaced->second->size, false);
        replaced->second->overlay_path.clear();
        InotifyUnlinkLocked(*replaced->second);
    }
    files_.insert_or_assign(target, file);
    file->canonical_path = std::move(canonical_target);
    file->spelling = std::move(spelling);
    ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
        if (open->file == file) open->owner_id = OwnerLocked(target);
    });
    MarkOverlayLocked(target, *file);
    SetNodeSizeDirtyLocked(*file, file->size, file->dirty || !file->overlay_path.empty());
}

void VirtualFileSystem::Impl::RenameDirectoryLocked(const std::string& source, const std::string& target,
                                                    const std::string_view to, std::unique_lock<std::mutex>& lock) {
    const auto under = [](const std::string_view path, const std::string_view root) {
        return path == root || (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/');
    };
    const auto protected_root = [&](const std::string& path) {
        return path == "/" ||
               (sandbox_ != nullptr &&
                std::ranges::find(sandbox_->SemanticRoots(), path) != sandbox_->SemanticRoots().end()) ||
               std::ranges::any_of(host_write_roots_, [&](const auto& root) { return root.root == path; });
    };
    if (protected_root(source) || protected_root(target))
        throw VfsError(kEbusy, "VFS root cannot be renamed or replaced");
    if (source == target) return;
    const auto spelling = NewPathSpellingLocked(target, to);
    const auto new_path = [&](const std::string& path) { return target + path.substr(source.size()); };
    const auto new_spelling = [&](const std::string& name) { return spelling + name.substr(source.size()); };

    struct Snapshot final {
        std::map<std::string, std::pair<std::shared_ptr<File>, std::uint64_t>, std::less<>> files;
        std::map<std::string, std::string, std::less<>> directories;
        bool operator==(const Snapshot&) const = default;
    };

    const auto snapshot = [&] {
        if (IsReadOnlyPathLocked(source) || IsReadOnlyPathLocked(target))
            throw VfsError(kErofs, "read-only VFS system partition");
        if (sandbox_ != nullptr && (!IsWritableNamespaceLocked(source) || !IsWritableNamespaceLocked(target)))
            throw VfsError(kEacces, "VFS path is outside the writable namespace");
        if (std::ranges::any_of(host_write_roots_, [&](const auto& root) {
                return under(source, root.root) || under(root.root, source) || under(target, root.root) ||
                       under(root.root, target);
            }))
            throw VfsError(kExdev, "VFS directory move intersects a host data mount");
        if (sandbox_ != nullptr &&
            std::ranges::any_of(sandbox_->SemanticRoots(), [&](const auto& root) { return under(root, source); }))
            throw VfsError(kEbusy, "VFS directory contains a semantic root");
        // Check each parent, including paths without '..', before any persistence.
        for (const auto& path : {source, target}) {
            for (auto slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1)) {
                const auto parent = path.substr(0, slash);
                if (files_.contains(parent)) throw VfsError(kEnotdir, "VFS path component is not a directory");
                if (!IsDirectoryLocked(parent)) throw VfsError(kEnoent, "VFS parent directory does not exist");
            }
        }
        if (under(target, source)) throw VfsError(kEinval, "VFS directory cannot move into itself");
        if (files_.contains(source) || !IsDirectoryLocked(source))
            throw VfsError(kEbusy, "VFS rename source changed concurrently");
        if (files_.contains(target)) throw VfsError(kEnotdir, "VFS directory rename target is a file");
        const auto target_prefix = target + "/";
        const auto target_file = files_.lower_bound(target_prefix);
        const auto target_directory = directories_.lower_bound(target_prefix);
        if ((target_file != files_.end() && target_file->first.starts_with(target_prefix)) ||
            (target_directory != directories_.end() && target_directory->first.starts_with(target_prefix)) ||
            std::ranges::any_of(aliases_, [&](const auto& alias) { return alias.first.starts_with(target_prefix); }))
            throw VfsError(kEnotempty, "VFS rename target directory is not empty");
        RequireHostNameLocked(target, spelling);
        Snapshot result;
        const auto add_directories = [&](const std::string& path, const std::string& name) {
            for (auto end = path.size(); end >= source.size();) {
                result.directories.try_emplace(path.substr(0, end), name.substr(0, end));
                if (end == source.size()) break;
                end = path.rfind('/', end - 1);
            }
        };
        for (auto it = directories_.lower_bound(source); it != directories_.end() && it->first.starts_with(source);
             ++it)
            if (under(it->first, source)) add_directories(it->first, it->second);
        const auto prefix = source + "/";
        for (auto it = files_.lower_bound(prefix); it != files_.end() && it->first.starts_with(prefix); ++it) {
            const auto& file = it->second;
            if (!file->writable || file->generated || file->character_device)
                throw VfsError(kEacces, "VFS directory contains a read-only or provider node");
            RejectPinnedMutationLocked(*file);
            result.files.emplace(it->first, std::pair{file, file->generation});
            const auto slash = it->first.rfind('/');
            add_directories(it->first.substr(0, slash), file->spelling.substr(0, slash));
        }
        result.directories.try_emplace(source, source);
        return result;
    };

    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        auto tree = snapshot();
        // Backing IO never holds the namespace lock; take only one node lock at a time.
        const bool persist = sandbox_ != nullptr;
        std::vector<std::shared_ptr<const std::function<void()>>> mapped;
        for (const auto& [path, item] : tree.files) {
            static_cast<void>(path);
            CollectMappedWritesLocked(*item.first, mapped);
        }
        lock.unlock();
        WriteBackMappings(mapped);
        if (persist) {
            for (const auto& [path, item] : tree.files) {
                static_cast<void>(path);
                std::scoped_lock node_lock(*item.first->mutex);
                Materialize(*item.first);
            }
        }
        lock.lock();
        if (snapshot() != tree) continue;
        // Try-lock rather than waiting under mutex_: an in-flight IO may need mutex_ to finish.
        std::vector<std::unique_lock<std::mutex>> node_locks;
        bool ready = true;
        for (const auto& [path, item] : tree.files) {
            static_cast<void>(path);
            node_locks.emplace_back(*item.first->mutex, std::try_to_lock);
            if (!node_locks.back().owns_lock() || (persist && item.first->read_all)) {
                ready = false;
                break;
            }
        }
        if (!ready) continue;

        // Save the stored namespace so failures remove every new copy, including implicit parents.
        std::set<std::string> stored_before;
        if (persist) {
            for (const auto& entry : sandbox_->Entries())
                stored_before.insert(NormalizePath(entry.path));
        }
        bool removed_target = false;
        const auto target_directory = directories_.find(target);
        const auto target_spelling = target_directory == directories_.end() ? target : target_directory->second;
        try {
            if (IsDirectoryLocked(target)) {
                PersistRemovalLocked(target, target_spelling);
                removed_target = true;
            }
            // Lexicographic prefix order is parent-before-child, even for implicit directories.
            for (const auto& [path, name] : tree.directories)
                PersistDirectoryLocked(new_path(path), new_spelling(name));
            for (const auto& [path, item] : tree.files) {
                if (!persist) continue;
                auto& file = *item.first;
                File copy;
                copy.overlay_path = new_path(path);
                copy.spelling = new_spelling(file.spelling);
                copy.size = file.size;
                copy.dirty = true;
                // Borrow the already materialized buffer while all nodes and the namespace are locked.
                copy.contents.swap(file.contents);
                dirty_overlay_delta_ += DirtyContribution(copy);
                try {
                    FlushFileLocked(copy);
                } catch (...) {
                    dirty_overlay_delta_ -= DirtyContribution(copy);
                    copy.contents.swap(file.contents);
                    throw;
                }
                copy.contents.swap(file.contents);
            }
        } catch (...) {
            if (persist) {
                const auto entries = sandbox_->Entries();
                for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
                    const auto path = NormalizePath(it->path);
                    if (!stored_before.contains(path) || (removed_target && path == target)) {
                        try {
                            PersistRemovalLocked(path, it->path);
                        } catch (...) { /* Preserve the original errno. */
                        }
                    }
                }
                if (removed_target && stored_before.contains(target)) {
                    try {
                        PersistDirectoryLocked(target, target_spelling);
                    } catch (...) { /* Preserve the original errno. */
                    }
                }
            }
            throw;
        }

        const auto moved_inode = DirectoryInodeLocked(source);
        const auto moved_spelling = directories_.contains(source) ? directories_.at(source) : source;
        if (IsDirectoryLocked(target)) InotifyUnlinkDirectoryLocked(target);
        // Retire the replaced empty directory just as RemoveDirectory does, including live cwd/FDs.
        directories_.erase(target);
        directory_metadata_.erase(target);
        directory_inodes_.erase(target);
        if (working_directory_ == target) {
            working_directory_unlinked_ = true;
            working_directory_.reset();
        }
        ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
            if (open->directory && open->directory->path == target) open->directory->unlinked = true;
        });
        const auto move_directory_state = [&](auto& entries) {
            std::vector<std::string> paths;
            for (auto it = entries.lower_bound(source); it != entries.end() && it->first.starts_with(source); ++it)
                if (under(it->first, source)) paths.push_back(it->first);
            for (const auto& path : paths) {
                auto node = entries.extract(path);
                node.key() = new_path(path);
                entries.erase(node.key());  // Retire any cached identity of an absent target descendant.
                entries.insert(std::move(node));
            }
        };
        move_directory_state(directory_metadata_);
        move_directory_state(directory_inodes_);
        for (const auto& [path, name] : tree.directories) {
            directories_.erase(path);
            directories_.emplace(new_path(path), new_spelling(name));
        }
        for (const auto& [path, item] : tree.files) {
            auto& file = *item.first;
            MoveFileNodeLocked(path, new_path(path), item.first, new_spelling(file.spelling));
            if (persist) {
                SetNodeSizeDirtyLocked(file, file.size, false);
                file.persisted_size = file.size;
            }
        }
        ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
            if (open->directory && !open->directory->unlinked && under(open->directory->path, source)) {
                auto& directory = *open->directory;
                directory.path = new_path(directory.path);
                directory.spelling = new_spelling(directory.spelling);
                directory.info = DirectoryInfoLocked(directory.path);
            }
        });
        if (working_directory_ && under(*working_directory_, source)) {
            *working_directory_ = new_path(*working_directory_);
            working_directory_spelling_ = new_spelling(working_directory_spelling_);
        }
        InotifyMoveLocked(source, target, moved_inode, true, moved_spelling, new_spelling(moved_spelling));
        // New copies are durable and memory now names them. Failure here can leave old copies, never lost data.
        for (const auto& [path, item] : tree.files) {
            static_cast<void>(item);
            PersistRemovalLocked(path, path);
        }
        for (auto it = tree.directories.rbegin(); it != tree.directories.rend(); ++it)
            PersistRemovalLocked(it->first, it->second);
        return;
    }
    throw VfsError(kEbusy, "VFS directory changed or remained busy during rename");
}

void VirtualFileSystem::Impl::Rename(const std::string_view from, const std::string_view to) {
    const auto notify = InotifyNotify();
    std::unique_lock lock(mutex_);
    const auto source = ResolveDataPathLocked(from);
    const auto target = ResolveDataPathLocked(to);
    if (source == "/") throw VfsError(kEbusy, "VFS root cannot be renamed");
    auto found = files_.find(source);
    if (found == files_.end() && IsDirectoryLocked(source)) {
        RenameDirectoryLocked(source, target, to, lock);
        return;
    }
    const auto target_file = files_.find(target);
    if ((found != files_.end() && (found->second->generated || found->second->character_device)) ||
        (target_file != files_.end() && (target_file->second->generated || target_file->second->character_device)))
        throw VfsError(kEacces, "VFS provider node cannot be renamed or replaced");
    if (found == files_.end()) {
        throw VfsError(kEnoent, "VFS rename source not found");
    }
    if (source == target) return;
    if (IsReadOnlyPathLocked(source) || IsReadOnlyPathLocked(target))
        throw VfsError(kErofs, "read-only VFS system partition");
    if (!found->second->writable) {
        throw VfsError(kEacces, "VFS rename source is read-only");
    }
    if (IsDirectoryLocked(target)) {
        throw VfsError(kEisdir, "VFS rename target is a directory");
    }
    const auto target_slash = target.rfind('/');
    const auto target_parent = target_slash == 0U ? std::string("/") : target.substr(0, target_slash);
    if (!IsDirectoryLocked(target_parent)) {
        throw VfsError(kEnoent, "VFS rename target parent does not exist");
    }
    if (sandbox_ != nullptr && !IsWritableNamespaceLocked(target)) {
        throw VfsError(kEacces, "VFS path is outside the writable namespace");
    }
    auto file = found->second;
    auto spelling = NewPathSpellingLocked(target, to);
    RequireHostNameLocked(target, spelling);
    RejectPinnedMutationLocked(*file);
    if (target_file != files_.end()) RejectPinnedMutationLocked(*target_file->second);
    const bool needs_materialization = sandbox_ != nullptr && file->dirty && !file->overlay_path.empty();
    lock.unlock();
    auto mutation = BeginMappingMutation(*file);
    if (needs_materialization) Materialize(*file);
    lock.lock();
    found = files_.find(source);
    if (found == files_.end() || found->second != file) {
        throw VfsError(kEnoent, "VFS rename source changed concurrently");
    }
    if (IsDirectoryLocked(target)) {
        throw VfsError(kEisdir, "VFS rename target is a directory");
    }
    if (!IsDirectoryLocked(target_parent)) {
        throw VfsError(kEnoent, "VFS rename target parent does not exist");
    }
    if (sandbox_ != nullptr && !IsWritableNamespaceLocked(target)) {
        throw VfsError(kEacces, "VFS path is outside the writable namespace");
    }
    if (const auto current_target = files_.find(target);
        current_target != files_.end() &&
        (current_target->second->generated || current_target->second->character_device))
        throw VfsError(kEacces, "VFS provider node cannot be replaced");
    RejectPinnedMutationLocked(*file);
    if (const auto replaced = files_.find(target); replaced != files_.end())
        RejectPinnedMutationLocked(*replaced->second);
    const auto source_spelling = file->spelling;
    MoveFileNodeLocked(source, target, file, std::move(spelling));
    InotifyMoveLocked(source, target, file->inode, false, source_spelling, file->spelling);
    FlushFileLocked(*file);
    PersistRemovalLocked(source, source_spelling);
}

void VirtualFileSystem::Impl::Truncate(const std::int32_t descriptor, const std::uint64_t size) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    if (open->directory) {
        throw VfsError(kEisdir, "VFS descriptor is a directory");
    }
    if (!open->writable) {
        throw VfsError(kEbadf, "VFS descriptor is not writable");
    }
    if (open->pipe || open->endpoint) throw VfsError(kEinval, "VFS stream cannot be truncated");
    if (open->file->character_device) throw VfsError(kEinval, "VFS character device cannot be truncated");
    TruncateFileNode(open->file, size);
}

void VirtualFileSystem::Impl::Truncate(const std::string_view path, const std::uint64_t size) {
    std::shared_ptr<File> file;
    {
        std::scoped_lock lock(mutex_);
        const auto normalized = ResolveDataPathLocked(path);
        const auto found = files_.find(normalized);
        if (found == files_.end()) {
            if (IsDirectoryLocked(normalized)) throw VfsError(kEisdir, "VFS path is a directory");
            throw VfsError(kEnoent, "VFS file not found");
        }
        if (found->second->character_device) throw VfsError(kEinval, "VFS character device cannot be truncated");
        if (IsReadOnlyPathLocked(normalized)) throw VfsError(kErofs, "read-only VFS system partition");
        if (!found->second->writable || found->second->generated) {
            throw VfsError(kEacces, "VFS file is read-only");
        }
        file = found->second;
    }
    TruncateFileNode(file, size);
}

void VirtualFileSystem::Impl::TruncateFileNode(const std::shared_ptr<File>& file, const std::uint64_t size) {
    const auto notify = InotifyNotify();
    if (size > std::numeric_limits<std::size_t>::max()) {
        throw VfsError(kEfbig, "VFS truncate size is not representable");
    }
    // Growing has to see the backing bytes first, or the tail would be
    // zeroes over content that was never read.
    auto mutation = BeginMappingMutation(*file);
    auto& file_lock = mutation.node_lock;
    const auto old_size = file->size;
    {
        std::scoped_lock lock(mutex_);
        RejectPinnedMutationLocked(*file);
    }
    Materialize(*file);
    std::unique_lock lock(mutex_);
    RejectPinnedMutationLocked(*file);
    RequireSandboxQuotaLocked(*file, size);
    file->contents.resize(static_cast<std::size_t>(size));
    ++file->generation;
    SetNodeSizeDirtyLocked(*file, size, file->dirty || !file->overlay_path.empty());
    InotifyFileLocked(*file, 0x2);
    lock.unlock();
    file_lock.unlock();
    mutation.Changed(file->node_id, std::min(old_size, size), old_size > size ? old_size - size : size - old_size,
                     size);
}

void VirtualFileSystem::Impl::Flush(const std::int32_t descriptor) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    FlushOpen(open);
}

void VirtualFileSystem::Impl::FlushOpen(const std::shared_ptr<OpenFile>& open) {
    std::vector<std::shared_ptr<const std::function<void()>>> mapped;
    {
        std::scoped_lock lock(mutex_);
        if (open->file) CollectMappedWritesLocked(*open->file, mapped);
    }
    WriteBackMappings(mapped);
    if (open->pipe || open->endpoint) return;
    std::scoped_lock operation(open->mutex);
    if (open->directory) return;
    if (open->file->character_device) throw VfsError(kEinval, "VFS character device cannot be flushed");
    std::scoped_lock file_lock(*open->file->mutex);
    std::scoped_lock lock(mutex_);
    FlushFileLocked(*open->file);
}

void VirtualFileSystem::Impl::FlushAll() {
    std::vector<std::shared_ptr<File>> files;
    std::vector<std::shared_ptr<const std::function<void()>>> mapped;
    {
        std::scoped_lock lock(mutex_);
        if (sandbox_ == nullptr) return;
        files.reserve(files_.size());
        for (const auto& [path, file] : files_) {
            static_cast<void>(path);
            files.push_back(file);
            CollectMappedWritesLocked(*file, mapped);
        }
    }
    WriteBackMappings(mapped);
    for (const auto& file : files) {
        std::scoped_lock file_lock(*file->mutex);
        std::scoped_lock lock(mutex_);
        FlushFileLocked(*file);
    }
    flushes_.fetch_add(1, std::memory_order_relaxed);
}

bool VirtualFileSystem::Impl::SandboxAttached() const {
    std::scoped_lock lock(mutex_);
    return sandbox_ != nullptr;
}

VfsIoStatistics VirtualFileSystem::Impl::IoStatistics() const {
    VfsIoStatistics result{
        .backing_read_bytes = backing_read_bytes_.load(std::memory_order_relaxed),
        .full_materialized_bytes = full_materialized_bytes_.load(std::memory_order_relaxed),
    };
    host_pool_->AddStatistics(result);
    std::scoped_lock lock(resource_budget_->mutex);
    result.resource_memory_bytes = resource_budget_->used;
    result.resource_memory_high_water = resource_budget_->high_water;
    result.lease_snapshot_bytes = resource_budget_->snapshot_used;
    result.lease_snapshot_high_water = resource_budget_->snapshot_high_water;
    return result;
}

std::shared_ptr<const VfsResourceReservation> VirtualFileSystem::Impl::ReserveResourceMemory(const std::uint64_t bytes,
                                                                                             const bool snapshot) {
    auto budget = resource_budget_;
    {
        std::scoped_lock lock(budget->mutex);
        if (bytes > budget->limit - budget->used) {
            throw VfsError(kEnospc, "VFS resource memory budget exhausted");
        }
        budget->used += bytes;
        budget->high_water = std::max(budget->high_water, budget->used);
        if (snapshot) {
            budget->snapshot_used += bytes;
            budget->snapshot_high_water = std::max(budget->snapshot_high_water, budget->snapshot_used);
        }
    }
    return std::shared_ptr<const VfsResourceReservation>(new VfsResourceReservation([budget, bytes, snapshot] {
        std::scoped_lock lock(budget->mutex);
        budget->used -= bytes;
        if (snapshot) budget->snapshot_used -= bytes;
    }));
}

void VirtualFileSystem::Impl::AttachSandbox(SandboxStore& store, const std::span<const std::string> writable_roots) {
    std::scoped_lock lock(mutex_);
    if (sandbox_ != nullptr) {
        throw VfsError(kEexist, "a sandbox is already attached");
    }
    if (writable_roots.empty()) {
        throw VfsError(kEinval, "a sandbox needs a writable namespace");
    }
    std::vector<std::string> roots;
    roots.reserve(writable_roots.size());
    for (const auto& root : writable_roots) {
        roots.push_back(NormalizeAbsolutePath(root, false));
    }

    // Load the overlay before publishing the store, so a malformed sandbox
    // leaves the VFS exactly as it was.
    struct Pending final {
        std::string path;
        std::string spelling;
        std::shared_ptr<File> file;
        bool is_directory{};
    };

    std::vector<Pending> pending;
    for (const auto& entry : store.Entries()) {
        const auto normalized = NormalizePath(entry.path);
        // An in-place host mount owns everything below it; a sandbox copy
        // there would only shadow the host file with stale bytes.
        if (HostWriteRootLocked(normalized) != nullptr) continue;
        Pending item;
        item.path = normalized;
        item.spelling = PreserveSpelling(normalized, entry.path);
        item.is_directory = entry.is_directory;
        if (!entry.is_directory) {
            auto file = std::make_shared<File>();
            file->node_id = file->inode = AllocateNodeIdLocked();
            file->canonical_path = normalized;
            file->spelling = item.spelling;
            if (file->spelling == normalized) {
                if (const auto base = files_.find(normalized); base != files_.end()) {
                    file->spelling = base->second->spelling;
                }
            }
            file->size = entry.size;
            file->writable = true;
            file->source = VfsSource::sandbox;
            file->overlay_path = normalized;
            file->persisted_size = entry.size;
            // Positioned reads straight from the stored file: a multi-GB data
            // pack is never loaded whole just to be opened.
            const auto reader = std::make_shared<HostFileBacking>(host_pool_, store.Directory(),
                                                                  store.HostPath(entry.path), entry.size);
            const auto size = entry.size;
            file->read_all = [reader, size] {
                if (size > std::numeric_limits<std::size_t>::max())
                    throw std::runtime_error("stored file is too large to materialize");
                std::vector<std::byte> result(static_cast<std::size_t>(size));
                if (reader->ReadAt(0, result) != result.size()) throw std::runtime_error("stored file was truncated");
                return result;
            };
            file->read_at = [reader](const std::uint64_t offset, const std::span<std::byte> destination,
                                     const std::stop_token stop) { return reader->ReadAt(offset, destination, stop); };
            file->host_backing = reader;
            file->host_mounted = true;
            item.file = std::move(file);
        }
        pending.push_back(std::move(item));
    }

    for (auto& item : pending) {
        if (item.is_directory) {
            directories_.insert_or_assign(std::move(item.path), std::move(item.spelling));
            continue;
        }
        // The overlay wins over any same-path base-layer file.
        files_.insert_or_assign(item.path, std::move(item.file));
    }
    // The writable roots are directories on the platform, so they have to
    // be directories here before anything can mkdir inside them.
    auto directory_roots = roots;
    for (const auto& root : store.SemanticRoots())
        directory_roots.push_back(root);
    for (const auto& root : directory_roots) {
        for (std::size_t cursor = 1; cursor <= root.size(); ++cursor) {
            if (cursor == root.size() || root[cursor] == '/') {
                const auto prefix = root.substr(0, cursor);
                directories_.try_emplace(prefix, prefix);
            }
        }
    }
    writable_roots_ = std::move(roots);
    sandbox_ = &store;
}

}  // namespace ogplay::runtime
