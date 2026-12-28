#include "ogplay/base/cpu_time.h"
#include "vfs_internal.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace ogplay::runtime {

VfsDecodedOpenFlags DecodeArmLinuxOpenFlags(const std::uint32_t flags) {
    VfsDecodedOpenFlags decoded;
    if ((flags & 0x200000U) != 0) {
        decoded.unimplemented_id = "syscall.open.path";
        return decoded;
    }
    const auto access = flags & 3U;
    if (access == 3U) {
        decoded.unimplemented_id = "syscall.open.accmode3";
        return decoded;
    }
    auto& options = decoded.options;
    options.read = access == 0 || access == 2;
    options.write = access == 1 || access == 2;
    options.create = (flags & 0x40U) != 0;
    options.exclusive = (flags & 0x80U) != 0;
    options.truncate = (flags & 0x200U) != 0;
    options.append = (flags & 0x400U) != 0;
    options.non_blocking = (flags & 0x800U) != 0;
    // __O_SYNC implies O_DSYNC, including when userspace supplies only __O_SYNC.
    options.sync = (flags & 0x100000U) != 0 ? VfsSyncMode::full
                   : (flags & 0x1000U) != 0 ? VfsSyncMode::data
                                            : VfsSyncMode::none;
    // arch/arm overrides these bits from asm-generic/fcntl.h.
    options.directory = (flags & 0x4000U) != 0;
    options.no_follow = (flags & 0x8000U) != 0;
    options.direct = (flags & 0x10000U) != 0;
    options.large_file = (flags & 0x20000U) != 0;
    options.no_atime = (flags & 0x40000U) != 0;
    decoded.close_on_exec = (flags & 0x80000U) != 0;
    return decoded;
}

std::int32_t ArmLinuxOpenStatusFlags(const VfsOpenStatus& status) {
    return (status.write ? (status.read ? 2 : 1) : 0) | (status.append ? 0x400 : 0) |
           (status.non_blocking ? 0x800 : 0) |
           (status.sync == VfsSyncMode::full   ? 0x101000
            : status.sync == VfsSyncMode::data ? 0x1000
                                               : 0) |
           (status.directory ? 0x4000 : 0) | (status.no_follow ? 0x8000 : 0) | (status.direct ? 0x10000 : 0) |
           (status.large_file ? 0x20000 : 0) | (status.no_atime ? 0x40000 : 0);
}

class BackingLease final : public VfsReadLease {
public:
    BackingLease(std::shared_ptr<File> file, const std::uint64_t begin, const std::uint64_t length,
                 std::shared_ptr<const hal::HostReadFile> host_pin, std::shared_ptr<const void> mapping_guard = {})
        : file_(std::move(file)), begin_(begin), length_(length), host_pin_(std::move(host_pin)),
          mapping_guard_(std::move(mapping_guard)) {}

    std::uint64_t Size() const noexcept override {
        if (!mapping_guard_) return length_;
        std::scoped_lock lock(*file_->mutex);
        return file_->size;
    }

    std::size_t ReadAt(const std::uint64_t offset, const std::span<std::byte> destination,
                       const std::stop_token stop = {}) const override {
        if (stop.stop_requested()) throw VfsError(kEcanceled, "VFS read cancelled");
        std::scoped_lock lock(*file_->mutex);
        const auto length = mapping_guard_ ? file_->size : length_;
        if (offset >= length) return 0;
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(destination.size(), length - offset));
        return ReadLocked(offset, destination.first(count), stop);
    }

    VfsMappingSnapshot
    Snapshot(std::uint64_t offset, std::uint64_t length,
             const std::function<std::shared_ptr<const VfsResourceReservation>(std::uint64_t)>& reserve) const {
        std::scoped_lock lock(*file_->mutex);
        VfsMappingSnapshot result;
        result.file_size = file_->size;
        const auto count = offset >= file_->size ? 0 : std::min(length, file_->size - offset);
        result.reservation = reserve(count);
        result.bytes.resize(static_cast<std::size_t>(count));
        if (count) ReadLocked(offset, result.bytes, {});
        return result;
    }

private:
    std::size_t ReadLocked(std::uint64_t offset, std::span<std::byte> output, std::stop_token stop) const {
        const auto count = output.size();
        if (file_->read_at) {
            const auto got = file_->read_at(begin_ + offset, output, stop);
            if (stop.stop_requested()) {
                throw VfsError(kEcanceled, "VFS read cancelled");
            }
            if (got != count) throw VfsError(kEio, "VFS lease backing was truncated");
            return got;
        }
        if (file_->read_all) {
            auto contents = file_->read_all();
            if (contents.size() != file_->size) throw VfsError(kEio, "VFS lease backing size mismatch");
            file_->contents = std::move(contents);
            file_->read_all = {};
            file_->read_at = {};
        }
        using Difference = std::vector<std::byte>::difference_type;
        std::copy_n(file_->contents.begin() + static_cast<Difference>(begin_ + offset), count, output.begin());
        return count;
    }

private:
    std::shared_ptr<File> file_;
    std::uint64_t begin_{};
    std::uint64_t length_{};
    std::shared_ptr<const hal::HostReadFile> host_pin_;
    std::shared_ptr<const void> mapping_guard_;
};

class SnapshotLease final : public VfsReadLease {
public:
    SnapshotLease(std::vector<std::byte> bytes, std::shared_ptr<const VfsResourceReservation> reservation)
        : bytes_(std::move(bytes)), reservation_(std::move(reservation)) {}

    std::uint64_t Size() const noexcept override { return bytes_.size(); }

    std::size_t ReadAt(const std::uint64_t offset, const std::span<std::byte> destination,
                       const std::stop_token stop = {}) const override {
        if (stop.stop_requested()) throw VfsError(kEcanceled, "VFS read cancelled");
        if (offset >= bytes_.size()) return 0;
        const auto count = std::min<std::size_t>(destination.size(), bytes_.size() - static_cast<std::size_t>(offset));
        std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), count, destination.begin());
        return count;
    }

private:
    std::vector<std::byte> bytes_;
    std::shared_ptr<const VfsResourceReservation> reservation_;
};

[[nodiscard]] char FoldAscii(const char value) {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

std::string NormalizeAbsolutePath(const std::string_view path, const bool allow_root) {
    if (path.empty() || path.front() != '/') {
        throw VfsError(kEnotdir, "VFS path must be absolute");
    }
    std::string result;
    std::size_t cursor = 1;
    while (cursor <= path.size()) {
        const auto end = path.find('/', cursor);
        const auto count = (end == std::string_view::npos ? path.size() : end) - cursor;
        const auto component = path.substr(cursor, count);
        if (component == "..") {
            throw VfsError(kEacces, "VFS path traversal is forbidden");
        }
        if (!component.empty() && component != ".") {
            result.push_back('/');
            for (const auto character : component) {
                if (character == '\0' || character == '\\') {
                    throw VfsError(kEinval, "VFS path contains an invalid character");
                }
                result.push_back(FoldAscii(character));
            }
        }
        if (end == std::string_view::npos) break;
        cursor = end + 1;
    }
    if (result.empty()) {
        if (allow_root) return "/";
        throw VfsError(kEisdir, "VFS root is not a file");
    }
    return result;
}

std::string NormalizePath(const std::string_view path) {
    return NormalizeAbsolutePath(path, false);
}

std::string PreserveSpelling(const std::string_view canonical, const std::string_view spelled) {
    std::string result;
    std::size_t cursor = 1;
    while (cursor <= spelled.size()) {
        const auto end = spelled.find('/', cursor);
        const auto component = spelled.substr(cursor, (end == std::string_view::npos ? spelled.size() : end) - cursor);
        if (!component.empty() && component != ".") {
            result.push_back('/');
            result.append(component);
        }
        if (end == std::string_view::npos) break;
        cursor = end + 1;
    }
    if (result.empty()) result = "/";
    // Aliases or anything else that changed the node name fall back to the
    // canonical spelling; only ASCII case differences are kept.
    if (result.size() != canonical.size()) return std::string(canonical);
    for (std::size_t index = 0; index < result.size(); ++index) {
        if (FoldAscii(result[index]) != canonical[index]) return std::string(canonical);
    }
    return result;
}

std::string ResolvePath(const std::string_view path, const std::optional<std::string>& working_directory,
                        const std::map<std::string, std::string, std::less<>>& aliases) {
    std::string normalized;
    if (!path.empty() && path.front() == '/') {
        normalized = NormalizeAbsolutePath(path, true);
    } else {
        if (!working_directory.has_value()) {
            throw VfsError(kEnoent, "VFS working directory was removed");
        }
        auto absolute = *working_directory;
        if (absolute != "/") absolute.push_back('/');
        absolute.append(path);
        if (path.empty()) throw VfsError(kEnoent, "VFS path is empty");
        normalized = NormalizeAbsolutePath(absolute, true);
    }
    for (const auto& [alias, target] : aliases) {
        if (normalized == alias) return target;
        if (normalized.size() > alias.size() && normalized.starts_with(alias) && normalized[alias.size()] == '/') {
            return target + normalized.substr(alias.size());
        }
    }
    return normalized;
}

VfsError::VfsError(const std::int32_t error_number, std::string message)
    : std::runtime_error(std::move(message)), error_number_(error_number) {}

VfsError VfsError::RestartableInterrupt(std::string message) {
    VfsError error(kEintr, std::move(message));
    error.restartable_ = true;
    return error;
}

VfsGeneratedFileRegistration::~VfsGeneratedFileRegistration() {
    std::scoped_lock lock(state_->mutex);
    state_->active = false;
    state_->provider = {};
}

void VirtualFileSystem::Impl::RegisterGeneratedReadOnly(const std::string_view path,
                                                        std::shared_ptr<VfsGeneratedFileState> state) {
    const auto normalized = NormalizePath(path);
    std::scoped_lock lock(mutex_);
    const auto found = files_.find(normalized);
    if (found != files_.end() && (!found->second->generated || found->second->generated->active))
        throw VfsError(kEexist, "VFS generated file path already exists");
    if (IsDirectoryLocked(normalized)) throw VfsError(kEisdir, "VFS generated file is a directory");
    auto file = std::make_shared<File>();
    file->node_id = file->inode = AllocateNodeIdLocked();
    file->canonical_path = normalized;
    file->spelling = PreserveSpelling(normalized, path);
    file->generated = std::move(state);
    files_[normalized] = std::move(file);
}

void VirtualFileSystem::Impl::PutFile(const std::string_view path, const std::span<const std::byte> contents,
                                      const bool writable) {
    const auto notify = InotifyNotify();
    const auto normalized = NormalizePath(path);
    std::scoped_lock lock(mutex_);
    if (files_.contains(normalized)) {
        throw VfsError(kEexist, "VFS path already exists");
    }
    auto file = std::make_shared<File>(File{std::vector(contents.begin(), contents.end()),
                                            contents.size(),
                                            {},
                                            {},
                                            writable,
                                            VfsSource::runtime,
                                            false,
                                            {}});
    file->node_id = file->inode = AllocateNodeIdLocked();
    file->canonical_path = normalized;
    file->spelling = PreserveSpelling(normalized, path);
    files_.emplace(normalized, std::move(file));
    InotifyPathLocked(normalized, 0x100, false, path);
}

void VirtualFileSystem::Impl::PutReadOnlyFile(const std::string_view path, const std::uint64_t size,
                                              VfsReadAtLoader read_at) {
    const auto notify = InotifyNotify();
    if (!read_at || size > std::numeric_limits<std::size_t>::max()) {
        throw VfsError(kEinval, "VFS read-only backing is invalid");
    }
    const auto normalized = NormalizePath(path);
    // Fallback for paths that require owned contents; positioned reads never use it.
    VfsReadOnlyLoader read_all = [read_at, size] {
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        if (read_at(0, bytes) != bytes.size()) throw std::runtime_error("VFS read-only backing was truncated");
        return bytes;
    };
    std::scoped_lock lock(mutex_);
    if (files_.contains(normalized)) {
        throw VfsError(kEexist, "VFS path already exists");
    }
    auto file = std::make_shared<File>(
        File{{}, size, std::move(read_all), std::move(read_at), false, VfsSource::runtime, false, {}});
    file->node_id = file->inode = AllocateNodeIdLocked();
    file->canonical_path = normalized;
    file->spelling = PreserveSpelling(normalized, path);
    files_.emplace(normalized, std::move(file));
    InotifyPathLocked(normalized, 0x100, false, path);
}

VfsCharacterDeviceRegistration::~VfsCharacterDeviceRegistration() {
    std::scoped_lock lock(state_->mutex);
    state_->active = false;
    state_->reader = {};
}

void VirtualFileSystem::Impl::RegisterCharacterDevice(const std::string_view path,
                                                      std::shared_ptr<VfsCharacterDeviceState> state) {
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolvePath(path, std::nullopt, aliases_);
    const auto found = files_.find(normalized);
    if (found != files_.end() && (!found->second->character_device || found->second->character_device->active))
        throw VfsError(kEexist, "VFS character device path already exists");
    if (IsDirectoryLocked(normalized)) throw VfsError(kEisdir, "VFS device path is a directory");
    auto file = std::make_shared<File>();
    file->node_id = file->inode = AllocateNodeIdLocked();
    file->canonical_path = normalized;
    file->spelling = NewPathSpellingLocked(normalized, path);
    file->writable = state->options.discard_writes;
    if (file->writable) file->metadata.permissions = 0666U;
    file->character_device = std::move(state);
    files_[normalized] = std::move(file);
}

void VirtualFileSystem::Impl::Mount(const VfsSource source, const std::string_view root,
                                    const std::span<const VfsMountEntry> entries) {
    if (source == VfsSource::runtime || entries.empty()) {
        throw VfsError(kEinval, "VFS mount requires a source and entries");
    }
    if (root.empty() || root.front() != '/') {
        throw VfsError(kEnotdir, "VFS mount root must be absolute");
    }
    std::vector<std::pair<std::string, std::shared_ptr<File>>> pending;
    pending.reserve(entries.size());
    for (const auto& entry : entries) {
        if (entry.path.empty() || entry.path.front() == '/' || entry.path.front() == '\\') {
            throw VfsError(kEinval, "VFS mount entry must be relative");
        }
        auto combined = std::string(root);
        combined.push_back('/');
        combined.append(entry.path);
        const auto normalized = NormalizePath(combined);
        const auto duplicate = std::find_if(pending.begin(), pending.end(), [&normalized](const auto& candidate) {
            return candidate.first == normalized;
        });
        if (duplicate != pending.end()) {
            throw VfsError(kEexist, "VFS mount contains a duplicate path");
        }
        pending.emplace_back(
            normalized,
            std::make_shared<File>(
                File{entry.contents, entry.contents.size(), {}, {}, source == VfsSource::external, source, false, {}}));
        pending.back().second->spelling = PreserveSpelling(normalized, combined);
    }
    std::scoped_lock lock(mutex_);
    for (const auto& [path, file] : pending) {
        static_cast<void>(file);
        if (files_.contains(path)) {
            throw VfsError(kEexist, "VFS mount path already exists");
        }
    }
    mounts_.push_back({NormalizePath(root), source});
    for (auto& [path, file] : pending) {
        file->node_id = file->inode = AllocateNodeIdLocked();
        file->canonical_path = path;
        if (file->writable) RegisterMountDirectoriesLocked(path, file->spelling);
        files_.emplace(std::move(path), std::move(file));
    }
}

void VirtualFileSystem::Impl::RegisterMountDirectoriesLocked(const std::string_view canonical,
                                                             const std::string_view spelling) {
    for (auto slash = canonical.find('/', 1); slash != std::string_view::npos; slash = canonical.find('/', slash + 1))
        directories_.try_emplace(std::string(canonical.substr(0, slash)), spelling.substr(0, slash));
}

void VirtualFileSystem::Impl::MountLazy(const VfsSource source, const std::string_view root,
                                        const std::span<const VfsLazyMountEntry> entries, const bool writable,
                                        const std::span<const std::shared_ptr<HostFileBacking>> host_backings,
                                        const std::span<const std::string> empty_directories,
                                        std::optional<VfsReadOnlyVolume> volume) {
    const auto valid_source = source == VfsSource::apk || source == VfsSource::obb || source == VfsSource::external;
    if (!valid_source || (entries.empty() && empty_directories.empty()) ||
        (!host_backings.empty() && host_backings.size() != entries.size()) ||
        (writable && source != VfsSource::external)) {
        throw VfsError(kEinval, "lazy VFS mount requires a compatible source and entries");
    }
    if (root.empty() || root.front() != '/') {
        throw VfsError(kEnotdir, "VFS mount root must be absolute");
    }
    std::vector<std::string> directory_entries(empty_directories.begin(), empty_directories.end());
    std::vector<std::pair<std::string, std::shared_ptr<File>>> pending;
    pending.reserve(entries.size());
    for (const auto& entry : entries) {
        if (entry.path.empty() || entry.path.front() == '/' || entry.path.front() == '\\' ||
            (!entry.directory && !entry.read_all && !entry.read_at) ||
            entry.size > std::numeric_limits<std::size_t>::max()) {
            throw VfsError(kEinval, "lazy VFS mount entry is invalid");
        }
        auto combined = std::string(root);
        combined.push_back('/');
        combined.append(entry.path);
        const auto normalized = NormalizePath(combined);
        if (entry.directory) {
            directory_entries.push_back(entry.path);
            continue;
        }
        const auto duplicate = std::find_if(pending.begin(), pending.end(), [&normalized](const auto& candidate) {
            return candidate.first == normalized;
        });
        if (duplicate != pending.end()) {
            throw VfsError(kEexist, "VFS mount contains a duplicate path");
        }
        pending.emplace_back(
            normalized,
            std::make_shared<File>(File{{}, entry.size, entry.read_all, entry.read_at, writable, source, false, {}}));
        pending.back().second->spelling = PreserveSpelling(normalized, combined);
        if (!host_backings.empty()) {
            pending.back().second->host_backing = host_backings[pending.size() - 1U];
            pending.back().second->host_mounted = true;
        }
    }
    std::vector<std::pair<std::string, std::string>> directories;
    directories.reserve(directory_entries.size());
    for (const auto& directory : directory_entries) {
        const auto combined = std::string(root) + "/" + directory;
        const auto normalized = NormalizePath(combined);
        if (std::ranges::any_of(pending, [&](const auto& candidate) { return candidate.first == normalized; }))
            throw VfsError(kEexist, "VFS mount contains a duplicate path");
        directories.emplace_back(normalized, PreserveSpelling(normalized, combined));
    }
    std::scoped_lock lock(mutex_);
    const auto mount_root = NormalizePath(root);
    if (volume) {
        if (writable || IsDirectoryLocked(mount_root) || files_.contains(mount_root))
            throw VfsError(kEbusy, "read-only volume mount root already exists");
        for (const auto& mount : mounts_)
            if (mount.root == mount_root || mount.root.starts_with(mount_root + "/"))
                throw VfsError(kEbusy, "read-only volume overlaps another mount");
    }
    if (ReadOnlyVolumeLocked(mount_root)) throw VfsError(kErofs, "mount inside read-only volume");
    for (const auto& [path, file] : pending) {
        static_cast<void>(file);
        if (files_.contains(path)) {
            throw VfsError(kEexist, "VFS mount path already exists");
        }
    }
    for (const auto& [path, spelling] : directories) {
        static_cast<void>(spelling);
        if (files_.contains(path)) throw VfsError(kEexist, "VFS mount path already exists");
    }
    if (volume) {
        read_only_volumes_.emplace(mount_root, *volume);
        directories_.emplace(mount_root, std::string(root));
    }
    mounts_.push_back({mount_root, source});
    for (auto& [path, file] : pending) {
        file->node_id = file->inode = AllocateNodeIdLocked();
        file->canonical_path = path;
        file->volume = volume;
        if (writable) RegisterMountDirectoriesLocked(path, file->spelling);
        files_.emplace(std::move(path), std::move(file));
    }
    for (const auto& [path, spelling] : directories) {
        RegisterMountDirectoriesLocked(path, spelling);
        directories_.try_emplace(path, spelling);
    }
}

const VfsReadOnlyVolume* VirtualFileSystem::Impl::ReadOnlyVolumeLocked(std::string_view path) const {
    const VfsReadOnlyVolume* found = nullptr;
    std::size_t longest = 0;
    for (const auto& [root, volume] : read_only_volumes_)
        if ((path == root || (path.starts_with(root) && path.size() > root.size() && path[root.size()] == '/')) &&
            root.size() > longest) {
            longest = root.size();
            found = &volume;
        }
    return found;
}

bool VirtualFileSystem::Impl::IsReadOnlyPathLocked(std::string_view path) const {
    return IsSystemPartitionPath(path) || ReadOnlyVolumeLocked(path);
}

void VirtualFileSystem::Impl::UnmountReadOnly(std::string_view root, bool force) {
    std::scoped_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(root);
    const auto mount = read_only_volumes_.find(normalized);
    if (mount == read_only_volumes_.end()) throw VfsError(kEnoent, "read-only mount does not exist");
    const auto under = [&](std::string_view path) { return path == normalized || path.starts_with(normalized + "/"); };
    if (!force) {
        for (const auto& [path, file] : files_)
            if (under(path) && file.use_count() > 1) throw VfsError(kEbusy, "read-only mount has active readers");
        ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
            if (open->directory && !open->directory->unlinked && under(open->directory->path))
                throw VfsError(kEbusy, "read-only mount has an open directory");
        });
    }
    ForEachOpenLocked([&](std::int32_t, const std::shared_ptr<OpenFile>& open) {
        if (open->directory && under(open->directory->path)) open->directory->unlinked = true;
    });
    for (auto it = files_.begin(); it != files_.end();) {
        if (!under(it->first)) {
            ++it;
            continue;
        }
        it->second->unlinked = true;
        it = files_.erase(it);
    }
    std::erase_if(directories_, [&](const auto& item) { return under(item.first); });
    std::erase_if(directory_metadata_, [&](const auto& item) { return under(item.first); });
    std::erase_if(directory_inodes_, [&](const auto& item) { return under(item.first); });
    std::erase_if(mounts_, [&](const auto& item) { return item.root == normalized; });
    read_only_volumes_.erase(mount);
}

void VirtualFileSystem::UnmountReadOnly(std::string_view root, bool force) {
    impl_->UnmountReadOnly(root, force);
}

void VirtualFileSystem::Impl::MountHostDirectory(const std::string_view root, const std::filesystem::path& directory,
                                                 const VfsHostWrites writes) {
    std::error_code error;
    const auto root_status = std::filesystem::symlink_status(directory, error);
    if (error || !std::filesystem::is_directory(root_status) || std::filesystem::is_symlink(root_status)) {
        throw VfsError(kEnotdir, "external VFS backing must be a real directory");
    }

    std::vector<VfsLazyMountEntry> entries;
    std::vector<std::shared_ptr<HostFileBacking>> host_backings;
    std::vector<std::string> empty_directories;
    std::filesystem::recursive_directory_iterator iterator(directory, error);
    const std::filesystem::recursive_directory_iterator end;
    if (error) {
        throw VfsError(kEio, "cannot enumerate external VFS backing directory");
    }
    while (iterator != end) {
        const auto path = iterator->path();
        const auto status = iterator->symlink_status(error);
        if (error) {
            throw VfsError(kEio, "cannot inspect external VFS backing entry");
        }
        if (std::filesystem::is_symlink(status)) {
            throw VfsError(kEacces, "external VFS backing contains a symbolic link");
        }
        if (std::filesystem::is_regular_file(status) && path.filename().string().ends_with(kHostTemporarySuffix)) {
            // Residue of an in-place write that never committed; the
            // committed file beside it is intact.
            if (writes == VfsHostWrites::in_place) {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
        } else if (std::filesystem::is_regular_file(status)) {
            const auto size = iterator->file_size(error);
            if (error) {
                throw VfsError(kEio, "cannot size external VFS backing file");
            }
            const auto relative = path.lexically_relative(directory);
            if (relative.empty() || relative.is_absolute()) {
                throw VfsError(kEacces, "external VFS backing entry escaped its root");
            }
            const auto reader = std::make_shared<HostFileBacking>(host_pool_, directory, path, size);
            host_backings.push_back(reader);
            entries.push_back({
                relative.generic_string(),
                size,
                [reader, size] {
                    if (size > std::numeric_limits<std::size_t>::max()) {
                        throw std::runtime_error("host backing file is too large to materialize");
                    }
                    std::vector<std::byte> result(static_cast<std::size_t>(size));
                    if (reader->ReadAt(0, result) != result.size()) {
                        throw std::runtime_error("host backing file was truncated");
                    }
                    return result;
                },
                [reader](const std::uint64_t offset, const std::span<std::byte> destination,
                         const std::stop_token stop) { return reader->ReadAt(offset, destination, stop); },
            });
        } else if (!std::filesystem::is_directory(status)) {
            throw VfsError(kEinval, "external VFS backing contains a special file");
        } else if (std::filesystem::is_empty(path, error)) {
            empty_directories.push_back(path.lexically_relative(directory).generic_string());
        }
        if (error) {
            throw VfsError(kEio, "cannot inspect external VFS backing entry");
        }
        iterator.increment(error);
        if (error) {
            throw VfsError(kEio, "cannot continue external VFS backing enumeration");
        }
    }
    // In-place writes may have deleted every file; the root still mounts as a directory.
    if (entries.empty()) empty_directories.emplace_back();
    MountLazy(VfsSource::external, root, entries, true, host_backings, empty_directories);
    if (writes == VfsHostWrites::in_place) {
        std::scoped_lock lock(mutex_);
        host_write_roots_.push_back({NormalizePath(root), std::filesystem::absolute(directory).lexically_normal()});
    }
}

void VirtualFileSystem::Impl::MountHostFile(const VfsSource source, const std::string_view root,
                                            const std::filesystem::path& path) {
    if (source != VfsSource::obb) {
        throw VfsError(kEinval, "host file mount requires OBB source");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status)) {
        throw VfsError(kEinval, "OBB backing must be a regular file");
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error) throw VfsError(kEio, "cannot size OBB backing file");
    const auto reader =
        std::make_shared<HostFileBacking>(host_pool_, std::filesystem::absolute(path).parent_path(), path, size);
    const std::array entries{
        VfsLazyMountEntry{path.filename().string(), size,
                          [reader, size] {
                              if (size > std::numeric_limits<std::size_t>::max()) {
                                  throw std::runtime_error("OBB backing is too large to materialize");
                              }
                              std::vector<std::byte> bytes(static_cast<std::size_t>(size));
                              if (reader->ReadAt(0, bytes) != bytes.size()) {
                                  throw std::runtime_error("OBB backing file was truncated");
                              }
                              return bytes;
                          },
                          [reader](const std::uint64_t offset, const std::span<std::byte> destination,
                                   const std::stop_token stop) { return reader->ReadAt(offset, destination, stop); }}};
    const std::array host_backings{reader};
    MountLazy(source, root, entries, false, host_backings);
}

std::string VirtualFileSystem::Impl::ResolveDataPathLocked(const std::string_view path) const {
    const bool parent =
        path == ".." || path.starts_with("../") || path.ends_with("/..") || path.find("/../") != std::string_view::npos;
    if (!parent) return ResolvePath(path, working_directory_, aliases_);
    const bool absolute = path.front() == '/';
    if (!absolute && (!working_directory_.has_value() || working_directory_unlinked_)) {
        throw VfsError(kEnoent, "VFS working directory was removed");
    }
    auto resolved = absolute ? std::string("/") : *working_directory_;
    // Resolve guest components before consulting a backing. Mount registration
    // still uses strict NormalizePath; no guest '..' reaches a host path.
    std::size_t cursor = absolute ? 1U : 0U;
    while (cursor <= path.size()) {
        const auto end = path.find('/', cursor);
        const auto part = path.substr(cursor, (end == std::string_view::npos ? path.size() : end) - cursor);
        if (part == "..") {
            const auto slash = resolved.rfind('/');
            resolved = slash == 0 ? "/" : resolved.substr(0, slash);
        } else if (!part.empty() && part != ".") {
            resolved =
                ResolvePath((resolved == "/" ? resolved : resolved + "/") + std::string(part), std::nullopt, aliases_);
        }
        if (end != std::string_view::npos || part.empty() || part == "." || part == "..") {
            if (!StatLocked(resolved).is_directory) {
                throw VfsError(kEnotdir, "VFS path component is not a directory");
            }
        }
        if (end == std::string_view::npos) break;
        cursor = end + 1U;
    }
    return resolved;
}

std::string VirtualFileSystem::Impl::NewPathSpellingLocked(const std::string_view canonical,
                                                           const std::string_view path) const {
    const auto absolute =
        path.starts_with('/') ? std::string(path) : working_directory_spelling_ + "/" + std::string(path);
    auto spelling = PreserveSpelling(canonical, absolute);
    if (spelling != canonical) return spelling;

    // Resolving an alias or '..' can change the parent path while leaving the new leaf intact.
    auto tail = path;
    for (auto end = tail.find_last_not_of('/'); end != std::string_view::npos; end = tail.find_last_not_of('/')) {
        tail = tail.substr(0, end + 1U);
        const auto basename_offset = tail.rfind('/') + 1U;
        const auto basename = tail.substr(basename_offset);
        if (basename != ".") {
            return PreserveSpelling(canonical, std::string(canonical.substr(0, canonical.rfind('/') + 1U)) +
                                                   std::string(basename));
        }
        tail = tail.substr(0, basename_offset);
    }
    return spelling;
}

void VirtualFileSystem::Impl::SetWorkingDirectory(const std::string_view path) {
    std::scoped_lock lock(mutex_);
    if (path.empty()) throw VfsError(kEnoent, "VFS working directory path is empty");
    if (path.front() != '/' && working_directory_unlinked_)
        throw VfsError(kEnoent, "VFS working directory was removed");
    auto resolved = path.front() == '/' ? std::string("/") : *working_directory_;
    // Same length as resolved, differing only in ASCII case: getcwd reports
    // the spelling the guest used, lookups keep the folded identity.
    auto spelled = path.front() == '/' ? std::string("/") : working_directory_spelling_;
    // Walk directories before consuming '..': missing/../ or file/../ must
    // fail, rather than being reduced lexically to a successful path.
    std::size_t cursor = path.front() == '/' ? 1 : 0;
    while (cursor <= path.size()) {
        const auto end = path.find('/', cursor);
        const auto part = path.substr(cursor, (end == std::string_view::npos ? path.size() : end) - cursor);
        if (part == "..") {
            const auto slash = resolved.rfind('/');
            resolved = slash == 0 ? "/" : resolved.substr(0, slash);
            spelled = slash == 0 ? "/" : spelled.substr(0, slash);
        } else if (!part.empty() && part != ".") {
            resolved =
                ResolvePath((resolved == "/" ? resolved : resolved + "/") + std::string(part), std::nullopt, aliases_);
            spelled = PreserveSpelling(resolved, (spelled == "/" ? spelled : spelled + "/") + std::string(part));
        }
        const auto info = StatLocked(resolved);
        if (!info.is_directory) throw VfsError(kEnotdir, "VFS working directory is not a directory");
        if (end == std::string_view::npos) break;
        cursor = end + 1;
    }
    working_directory_ = std::move(resolved);
    working_directory_spelling_ = std::move(spelled);
    working_directory_unlinked_ = false;
}

void VirtualFileSystem::Impl::SetWorkingDirectory(const std::int32_t descriptor) {
    std::scoped_lock lock(mutex_);
    const auto open = FindDescriptor(descriptor);
    if (!open->directory) throw VfsError(kEnotdir, "VFS descriptor is not a directory");
    working_directory_ = open->directory->unlinked ? std::nullopt : std::optional(open->directory->path);
    working_directory_spelling_ = open->directory->spelling;
    working_directory_unlinked_ = open->directory->unlinked;
}

void VirtualFileSystem::Impl::AddPathAlias(const std::string_view alias, const std::string_view target) {
    const auto normalized_alias = NormalizeAbsolutePath(alias, true);
    const auto normalized_target = NormalizeAbsolutePath(target, true);
    if (normalized_alias == "/" || normalized_alias == normalized_target) {
        throw VfsError(kEinval, "VFS path alias is invalid");
    }
    std::scoped_lock lock(mutex_);
    if (aliases_.contains(normalized_alias)) {
        throw VfsError(kEexist, "VFS path alias already exists");
    }
    aliases_.emplace(normalized_alias, normalized_target);
}

std::optional<std::string> VirtualFileSystem::Impl::WorkingDirectory() const {
    std::scoped_lock lock(mutex_);
    if (working_directory_unlinked_) throw VfsError(kEnoent, "VFS working directory was removed");
    if (!working_directory_) return std::nullopt;
    return working_directory_spelling_;
}

std::string VirtualFileSystem::Impl::CanonicalPath(const std::string_view path) const {
    std::scoped_lock lock(mutex_);
    return ResolveDataPathLocked(path);
}

std::string VirtualFileSystem::Impl::FileSpelling(const std::string_view path) const {
    std::scoped_lock lock(mutex_);
    const auto canonical = ResolveDataPathLocked(path);
    if (StatLocked(canonical).is_directory) throw VfsError(kEisdir, "VFS path is not a file");
    return files_.at(canonical)->spelling;
}

std::int32_t VirtualFileSystem::Impl::Open(const std::string_view path, const VfsOpenOptions options) {
    const auto notify = InotifyNotify();
    if (!options.read && !options.write) {
        throw VfsError(kEinval, "VFS open has no access mode");
    }
    const auto open_directory = [&] {
        const auto descriptor = OpenDirectory(path, options.large_file, options.no_follow, options.non_blocking);
        std::scoped_lock lock(mutex_);
        const auto opened = FindDescriptor(descriptor);
        opened->sync = options.sync;
        opened->direct = options.direct;
        opened->no_atime = options.no_atime;
        return descriptor;
    };
    if (options.directory) {
        if (options.write || options.create || options.truncate || options.append) {
            throw VfsError(kEinval, "VFS directory open has file-only options");
        }
        return open_directory();
    }
    std::unique_lock lock(mutex_);
    const auto normalized = ResolveDataPathLocked(path);
    if (!options.write && !options.create && !options.truncate && !options.append && IsDirectoryLocked(normalized)) {
        lock.unlock();
        return open_directory();
    }
    if (normalized == "/") throw VfsError(kEisdir, "VFS root is not a file");
    auto found = files_.find(normalized);
    if (options.create && options.exclusive && (found != files_.end() || IsDirectoryLocked(normalized))) {
        throw VfsError(kEexist, "VFS exclusive create path already exists");
    }
    const bool system_partition = IsReadOnlyPathLocked(normalized);
    if (system_partition && (options.write || (options.create && found == files_.end())))
        throw VfsError(kErofs, "read-only VFS system partition");
    if (found == files_.end()) {
        if (!options.create) throw VfsError(kEnoent, "VFS file not found");
        if (IsDirectoryLocked(normalized)) {
            throw VfsError(kEisdir, "VFS path is a directory");
        }
        if (sandbox_ != nullptr && !IsWritableNamespaceLocked(normalized)) {
            throw VfsError(kEacces, "VFS path is outside the writable namespace");
        }
        const auto parent = normalized.substr(0, std::max<std::size_t>(1, normalized.rfind('/')));
        if (files_.contains(parent)) throw VfsError(kEnotdir, "VFS parent path is not a directory");
        if (!IsDirectoryLocked(parent)) throw VfsError(kEnoent, "VFS parent directory does not exist");
        auto spelling = NewPathSpellingLocked(normalized, path);
        RequireHostNameLocked(normalized, spelling);
        const auto node_id = AllocateNodeIdLocked();
        found =
            files_.emplace(normalized, std::make_shared<File>(File{{}, 0, {}, {}, true, VfsSource::runtime, false, {}}))
                .first;
        found->second->node_id = found->second->inode = node_id;
        found->second->canonical_path = normalized;
        if (options.creation_mode) found->second->metadata.permissions = (*options.creation_mode & 07777U) & ~umask_;
        found->second->spelling = std::move(spelling);
        InotifyPathLocked(normalized, 0x100, false, found->second->spelling);
        MarkOverlayLocked(normalized, *found->second);
        SetNodeSizeDirtyLocked(*found->second, 0, !found->second->overlay_path.empty());
    }
    if (found->second->character_device) {
        if (!found->second->character_device->active) throw VfsError(kEnoent, "VFS character device retired");
        if (!found->second->character_device->options.discard_writes &&
            (options.write || options.create || options.truncate))
            throw VfsError(kEacces, "VFS character device is read-only");
    }
    if (options.write && !found->second->writable) {
        throw VfsError(kEacces, "VFS file is read-only");
    }
    if (options.write && !found->second->character_device) {
        if (sandbox_ != nullptr && !IsWritableNamespaceLocked(normalized)) {
            throw VfsError(kEacces, "VFS path is outside the writable namespace");
        }
        MarkOverlayLocked(normalized, *found->second);
    }
    auto selected_file = found->second;
    if (options.require_positioned_read) {
        if (selected_file->generated || selected_file->character_device)
            throw VfsError(kEinval, "VFS file does not support bounded positioned reads");
        lock.unlock();
        {
            std::scoped_lock file_lock(*selected_file->mutex);
            if (selected_file->read_all && !selected_file->read_at)
                throw VfsError(kEinval, "VFS file requires whole-file materialization");
        }
        lock.lock();
    }
    if (selected_file->generated) {
        if (options.create || options.truncate || options.write)
            throw VfsError(kEacces, "VFS generated file is read-only");
        const auto state = selected_file->generated;
        lock.unlock();
        std::scoped_lock provider_lock(state->mutex);
        if (!state->active) throw VfsError(kEnoent, "VFS generated file provider retired");
        const auto reservation = ReserveResourceMemory(state->maximum_bytes, false);
        auto contents = state->provider();
        if (contents.size() > state->maximum_bytes) throw VfsError(kEfbig, "VFS generated file exceeded its bound");
        auto snapshot = std::make_shared<File>();
        snapshot->contents = std::move(contents);
        snapshot->size = snapshot->contents.size();
        snapshot->materialized_reservations.push_back(reservation);
        snapshot->materialized_reserved_bytes = state->maximum_bytes;
        lock.lock();
        snapshot->node_id = AllocateNodeIdLocked();
        snapshot->inode = selected_file->inode;
        snapshot->notify_disabled = true;
        snapshot->canonical_path = normalized;
        selected_file = std::move(snapshot);
    }
    if (options.truncate && !selected_file->character_device) {
        if (!options.write) {
            throw VfsError(kEinval, "VFS truncate requires write access");
        }
        auto file = selected_file;
        lock.unlock();
        auto mutation = BeginMappingMutation(*file);
        auto& file_lock = mutation.node_lock;
        lock.lock();
        RejectPinnedMutationLocked(*file);
        file->contents.clear();
        file->read_all = {};
        file->read_at = {};
        file->host_backing.reset();
        ++file->generation;
        SetNodeSizeDirtyLocked(*file, 0, file->dirty || !file->overlay_path.empty());
        InotifyFileLocked(*file, 0x2);
        lock.unlock();
        file_lock.unlock();
        mutation.Changed(file->node_id, 0, 0, 0);
        lock.lock();
    }
    // Native open/identity checks may block, so never hold the path/FD
    // metadata lock across them. The selected node remains owned.
    std::shared_ptr<const hal::HostReadFile> host_pin;
    if (selected_file->host_mounted) {
        lock.unlock();
        std::scoped_lock file_lock(*selected_file->mutex);
        if (selected_file->host_backing) host_pin = selected_file->host_backing->Pin();
        lock.lock();
    }
    const auto descriptor = AllocateDescriptor();
    auto opened = std::make_shared<OpenFile>(std::move(selected_file), 0, options.read, options.write, nullptr);
    opened->owner_id = OwnerLocked(normalized);
    opened->system_partition = system_partition;
    opened->append = options.append;
    opened->non_blocking = options.non_blocking;
    opened->large_file = options.large_file;
    opened->no_follow = options.no_follow;
    opened->sync = options.sync;
    opened->direct = options.direct;
    opened->no_atime = options.no_atime;
    opened->host_pin = std::move(host_pin);
    InotifyOpenLocked(*opened);
    CurrentTableLocked().entries.emplace(descriptor, std::move(opened));
    return descriptor;
}

std::optional<std::uint32_t> VirtualFileSystem::Impl::PipePollEvents(std::int32_t descriptor) const {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        auto& table = CurrentTableLocked();
        const auto found = table.entries.find(descriptor);
        if (found == table.entries.end()) return 16U;
        open = found->second;
    }
    if (open->object) return open->object->PollEvents() & 15U;
    if (!open->pipe_state) return std::nullopt;
    std::scoped_lock contents(open->pipe_state->mutex);
    const auto& state = *open->pipe_state;
    std::uint32_t events{};
    if (open->readable) {
        if (!state.buffer.empty() || state.writers == 0) events |= 1U;
        if (state.writers == 0) events |= 8U;
    }
    if (open->writable) {
        if (state.readers == 0) {
            events |= 4U;
        } else if (kVfsPipeCapacity - state.buffer.size() >= kVfsPipeAtomicWrite) {
            events |= 2U;
        }
    }
    return events;
}

std::uint64_t VirtualFileSystem::Impl::PipeReadinessGeneration() const {
    std::scoped_lock lock(pipe_readiness_->mutex);
    return pipe_readiness_->generation;
}

void VirtualFileSystem::Impl::WaitPipeReadiness(const std::uint64_t observed,
                                                const std::chrono::nanoseconds timeout) const {
    std::unique_lock lock(pipe_readiness_->mutex);
    base::OffCpuWait([&] {
        return pipe_readiness_->changed.wait_for(lock, timeout,
                                                 [this, observed] { return pipe_readiness_->generation != observed; });
    });
}

void VirtualFileSystem::Impl::NotifyPipeReadiness() const {
    pipe_readiness_->Notify();
}

VfsPipeDescriptors VirtualFileSystem::Impl::CreatePipe(const bool non_blocking) {
    std::scoped_lock lock(mutex_);
    auto pipe = std::make_shared<File>(File{{}, 0, {}, {}, true, VfsSource::runtime, false, {}});
    pipe->node_id = pipe->inode = AllocateNodeIdLocked();
    auto state = std::make_shared<PipeState>();
    auto& table = CurrentTableLocked();
    const auto make_end = [&](const bool reader) {
        auto open = std::make_shared<OpenFile>(pipe, 0, reader, !reader, nullptr, true);
        open->pipe_state = state;
        open->non_blocking = non_blocking;
        open->pipe_end = std::make_unique<PipeEnd>(state, pipe_readiness_, reader);
        return open;
    };
    const auto read_descriptor = AllocateDescriptor();
    table.entries.emplace(read_descriptor, make_end(true));
    try {
        const auto write_descriptor = AllocateDescriptor();
        table.entries.emplace(write_descriptor, make_end(false));
        return {read_descriptor, write_descriptor};
    } catch (...) {
        table.entries.erase(read_descriptor);
        throw;
    }
}

std::size_t VirtualFileSystem::Impl::Read(const std::int32_t descriptor, const std::span<std::byte> destination) {
    const auto notify = InotifyNotify();
    std::shared_ptr<OpenFile> open;
    std::vector<std::shared_ptr<const std::function<void()>>> mapped;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
        if (open->file) CollectMappedWritesLocked(*open->file, mapped);
    }
    WriteBackMappings(mapped);
    // Pipe and object IO may block, so it never holds the open-state operation lock.
    if (open->object) {
        if (!open->readable) throw VfsError(kEbadf, "VFS descriptor is not readable");
        return open->object->Read(destination, {open->non_blocking, ThreadInterrupt()});
    }
    if (open->pipe_state) return ReadPipe(*open, destination);
    if (open->endpoint) {
        if (!open->readable) throw VfsError(kEbadf, "VFS stream endpoint is not readable");
        return 0;
    }
    std::scoped_lock operation(open->mutex);
    if (open->directory) throw VfsError(kEisdir, "VFS descriptor is a directory");
    if (!open->readable) throw VfsError(kEbadf, "VFS descriptor is not readable");
    auto file = open->file;
    if (file->character_device) {
        const auto state = file->character_device;
        std::scoped_lock device_lock(state->mutex);
        if (!state->active) throw VfsError(kEio, "VFS character device retired");
        if (destination.empty()) return 0;
        try {
            const auto count = state->reader(destination);
            if (count > destination.size()) throw VfsError(kEio, "VFS device reader exceeded buffer");
            return count;
        } catch (const VfsError&) {
            throw;
        } catch (const std::exception& error) {
            throw VfsError(kEio, std::string("VFS device read failed: ") + error.what());
        }
    }
    std::scoped_lock file_lock(*file->mutex);
    const auto available = open->offset >= file->size ? 0 : file->size - open->offset;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(destination.size(), available));
    if (count != 0) {
        auto bounded = destination.first(count);
        if (file->read_at) {
            try {
                const auto got = file->read_at(open->offset, bounded);
                backing_read_bytes_.fetch_add(got, std::memory_order_relaxed);
                if (got != count) throw VfsError(kEio, "VFS backing was truncated");
            } catch (const VfsError&) {
                throw;
            } catch (const std::exception& error) {
                throw VfsError(kEio, std::string("VFS backing read failed: ") + error.what());
            }
        } else {
            Materialize(*file);
            using Difference = std::vector<std::byte>::difference_type;
            std::copy_n(file->contents.begin() + static_cast<Difference>(open->offset), count, destination.begin());
        }
    }
    open->offset += count;
    if (count != 0) InotifyAccess(*file);
    return count;
}

std::size_t VirtualFileSystem::Impl::ReadAt(const std::int32_t descriptor, const std::uint64_t offset,
                                            const std::span<std::byte> destination) {
    const auto notify = InotifyNotify();
    std::shared_ptr<OpenFile> open;
    std::vector<std::shared_ptr<const std::function<void()>>> mapped;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
        if (open->file) CollectMappedWritesLocked(*open->file, mapped);
    }
    WriteBackMappings(mapped);
    std::scoped_lock operation(open->mutex);
    if (open->directory) throw VfsError(kEisdir, "VFS descriptor is a directory");
    if (open->pipe || open->endpoint) throw VfsError(kEspipe, "VFS pipe does not support positioned IO");
    if (open->file->character_device) throw VfsError(kEspipe, "VFS character device does not support positioned IO");
    if (!open->readable) throw VfsError(kEbadf, "VFS descriptor is not readable");
    auto file = open->file;
    std::scoped_lock file_lock(*file->mutex);
    const auto available = offset >= file->size ? 0 : file->size - offset;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(destination.size(), available));
    if (count == 0) return 0;
    auto bounded = destination.first(count);
    if (file->read_at) {
        try {
            const auto got = file->read_at(offset, bounded);
            backing_read_bytes_.fetch_add(got, std::memory_order_relaxed);
            if (got != count) {
                throw VfsError(kEio, "VFS backing was truncated");
            }
            InotifyAccess(*file);
            return got;
        } catch (const VfsError&) {
            throw;
        } catch (const std::exception& error) {
            throw VfsError(kEio, std::string("VFS backing read failed: ") + error.what());
        }
    }
    Materialize(*file);
    using Difference = std::vector<std::byte>::difference_type;
    std::copy_n(file->contents.begin() + static_cast<Difference>(offset), count, destination.begin());
    InotifyAccess(*file);
    return count;
}

std::size_t VirtualFileSystem::Impl::Write(const std::int32_t descriptor, const std::span<const std::byte> source) {
    const auto notify = InotifyNotify();
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    if (open->object) {
        if (!open->writable) throw VfsError(kEbadf, "VFS descriptor is not writable");
        return open->object->Write(source, {open->non_blocking, ThreadInterrupt()});
    }
    if (open->pipe_state) return WritePipe(*open, source);
    if (open->endpoint) {
        if (!open->writable || !open->endpoint->write) throw VfsError(kEbadf, "VFS stream endpoint is not writable");
        if (!source.empty()) open->endpoint->write(source);
        return source.size();
    }
    if (open->directory) throw VfsError(kEisdir, "VFS descriptor is a directory");
    if (!open->writable) throw VfsError(kEbadf, "VFS descriptor is not writable");
    std::unique_lock operation(open->mutex, std::defer_lock);
    auto mutation =
        open->file && !open->file->character_device ? BeginMappingMutation(*open->file, &operation) : MappingMutation{};
    if (!operation.owns_lock()) operation.lock();
    auto file = open->file;
    if (file->character_device) {
        const auto state = file->character_device;
        std::scoped_lock device_lock(state->mutex);
        if (!state->active) throw VfsError(kEio, "VFS character device retired");
        if (!state->options.discard_writes) throw VfsError(kEbadf, "VFS character device is read-only");
        return source.size();
    }
    auto& file_lock = mutation.node_lock;
    {
        std::scoped_lock lock(mutex_);
        RejectPinnedMutationLocked(*file);
    }
    Materialize(*file);
    if (source.empty()) return 0;
    // EOF selection and the write share the node lock across independent
    // opens and aliases; a prior seek cannot disable append mode.
    const auto offset = open->append ? file->size : open->offset;
    if (source.size() > std::numeric_limits<std::uint64_t>::max() - offset)
        throw VfsError(kEfbig, "VFS write overflows");
    const auto end = offset + source.size();
    if (end > std::numeric_limits<std::size_t>::max()) {
        throw VfsError(kEfbig, "VFS file size is not representable");
    }
    {
        std::scoped_lock lock(mutex_);
        RejectPinnedMutationLocked(*file);
        RequireSandboxQuotaLocked(*file, std::max<std::uint64_t>(file->size, end));
        std::shared_ptr<const VfsResourceReservation> growth;
        if (!file->materialized_reservations.empty() && end > file->materialized_reserved_bytes) {
            growth = ReserveResourceMemory(end - file->materialized_reserved_bytes, false);
        }
        if (growth) {
            file->materialized_reservations.push_back(std::move(growth));
            file->materialized_reserved_bytes = end;
        }
        if (end > file->contents.size()) {
            file->contents.resize(static_cast<std::size_t>(end));
        }
        using Difference = std::vector<std::byte>::difference_type;
        std::copy(source.begin(), source.end(), file->contents.begin() + static_cast<Difference>(offset));
        ++file->generation;
        open->offset = end;
        SetNodeSizeDirtyLocked(*file, file->contents.size(), file->dirty || !file->overlay_path.empty());
        InotifyFileLocked(*file, 0x2);
    }
    const auto size = file->size;
    file_lock.unlock();
    operation.unlock();
    mutation.Changed(file->node_id, offset, source.size(), size);
    if (open->sync != VfsSyncMode::none) FlushOpen(open);
    return source.size();
}

std::size_t VirtualFileSystem::Impl::WriteAt(const std::int32_t descriptor, const std::uint64_t requested_offset,
                                             const std::span<const std::byte> source) {
    const auto notify = InotifyNotify();
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    if (open->directory) throw VfsError(kEisdir, "VFS descriptor is a directory");
    if (open->pipe || open->endpoint) throw VfsError(kEspipe, "VFS pipe does not support positioned IO");
    if (!open->writable) throw VfsError(kEbadf, "VFS descriptor is not writable");
    std::unique_lock operation(open->mutex, std::defer_lock);
    auto mutation =
        open->file && !open->file->character_device ? BeginMappingMutation(*open->file, &operation) : MappingMutation{};
    if (!operation.owns_lock()) operation.lock();
    auto file = open->file;
    if (file->character_device) throw VfsError(kEspipe, "VFS character device does not support positioned IO");
    auto& file_lock = mutation.node_lock;
    {
        std::scoped_lock lock(mutex_);
        RejectPinnedMutationLocked(*file);
    }
    Materialize(*file);
    if (source.empty()) return 0;
    // Linux pwrite on O_APPEND ignores its requested offset, but never
    // changes the open description's sequential offset.
    const auto offset = open->append ? file->size : requested_offset;
    if (source.size() > std::numeric_limits<std::uint64_t>::max() - offset) {
        throw VfsError(kEfbig, "VFS positioned write overflows");
    }
    const auto end = offset + source.size();
    if (end > std::numeric_limits<std::size_t>::max()) {
        throw VfsError(kEfbig, "VFS file size is not representable");
    }
    {
        std::scoped_lock lock(mutex_);
        RejectPinnedMutationLocked(*file);
        RequireSandboxQuotaLocked(*file, std::max<std::uint64_t>(file->size, end));
        std::shared_ptr<const VfsResourceReservation> growth;
        if (!file->materialized_reservations.empty() && end > file->materialized_reserved_bytes) {
            growth = ReserveResourceMemory(end - file->materialized_reserved_bytes, false);
        }
        if (growth) {
            file->materialized_reservations.push_back(std::move(growth));
            file->materialized_reserved_bytes = end;
        }
        if (end > file->contents.size()) {
            file->contents.resize(static_cast<std::size_t>(end));
        }
        using Difference = std::vector<std::byte>::difference_type;
        std::copy(source.begin(), source.end(), file->contents.begin() + static_cast<Difference>(offset));
        ++file->generation;
        SetNodeSizeDirtyLocked(*file, file->contents.size(), file->dirty || !file->overlay_path.empty());
        InotifyFileLocked(*file, 0x2);
    }
    const auto size = file->size;
    file_lock.unlock();
    operation.unlock();
    mutation.Changed(file->node_id, offset, source.size(), size);
    if (open->sync != VfsSyncMode::none) FlushOpen(open);
    return source.size();
}

void VirtualFileSystem::Impl::RejectPinnedMutationLocked(File& file) const {
    std::erase_if(file.pinned_readers, [](const auto& reader) { return reader.expired(); });
    if (!file.pinned_readers.empty()) throw VfsError(kEbusy, "VFS node has an immutable positioned reader");
}

VirtualFileSystem::Impl::MappingMutation
VirtualFileSystem::Impl::BeginMappingMutation(File& file, std::unique_lock<std::mutex>* operation) {
    for (;;) {
        MappingMutation result;
        std::uint64_t generation{};
        std::vector<std::shared_ptr<const std::function<void()>>> barriers;
        {
            std::scoped_lock lock(mutex_);
            RejectPinnedMutationLocked(file);
            generation = file.mapping_observer_generation;
            std::erase_if(file.mapping_observers, [](const auto& observer) { return observer.expired(); });
            for (const auto& observer : file.mapping_observers)
                if (auto live = observer.lock()) result.observers.push_back(std::move(live));
            CollectMappedWritesLocked(file, barriers);
        }
        // Never take an external mapping lock while holding a VFS lock. Guards
        // serialize write-back, fd mutation and refresh as one mapping transaction.
        for (const auto& observer : result.observers)
            if (observer->before_mutation) result.guards.push_back(observer->before_mutation(file.node_id));
        WriteBackMappings(barriers);
        if (operation) operation->lock();
        result.node_lock = std::unique_lock(*file.mutex);
        {
            std::scoped_lock lock(mutex_);
            // A mapping may have been registered since the callback snapshot.
            // Registration holds the node lock too. Retry outside every VFS
            // lock so even the first mapping races safely with an in-flight fd write.
            if (generation == file.mapping_observer_generation) return result;
        }
        result.node_lock.unlock();
        if (operation) operation->unlock();
    }
}

void VirtualFileSystem::Impl::MappingMutation::Changed(const std::uint64_t node, const std::uint64_t offset,
                                                       const std::uint64_t length, const std::uint64_t size) const {
    for (const auto& observer : observers)
        if (observer->changed) observer->changed(node, offset, length, size);
}

void VirtualFileSystem::Impl::CollectMappedWritesLocked(
    File& file, std::vector<std::shared_ptr<const std::function<void()>>>& barriers) {
    if (file.mapping_writers.empty()) return;
    std::erase_if(file.mapping_writers, [](const auto& writer) { return writer.expired(); });
    for (const auto& writer : file.mapping_writers)
        if (auto barrier = writer.lock()) barriers.push_back(std::move(barrier));
}

void VirtualFileSystem::Impl::WriteBackMappings(
    const std::vector<std::shared_ptr<const std::function<void()>>>& barriers) {
    for (const auto& barrier : barriers)
        (*barrier)();
}

void VirtualFileSystem::Impl::WriteMapped(File& file, const std::uint64_t offset,
                                          const std::span<const std::byte> source) {
    std::scoped_lock file_lock(*file.mutex);
    Materialize(file);
    std::scoped_lock lock(mutex_);
    if (offset > file.contents.size() || source.size() > file.contents.size() - offset)
        throw VfsError(kEio, "VFS mapping write-back is past EOF");
    using Difference = std::vector<std::byte>::difference_type;
    std::copy(source.begin(), source.end(), file.contents.begin() + static_cast<Difference>(offset));
    ++file.generation;
    SetNodeSizeDirtyLocked(file, file.contents.size(), file.dirty || !file.overlay_path.empty());
}

class VirtualFileSystem::Impl::MappingWriter final : public VfsMappingWriter {
public:
    MappingWriter(Impl& owner, std::shared_ptr<File> file) : owner_(owner), file_(std::move(file)) {}

    void WriteAt(const std::uint64_t offset, const std::span<const std::byte> source) override {
        owner_.WriteMapped(*file_, offset, source);
    }

    void SetReadBarrier(std::function<void()> write_back) override {
        barrier_ = std::make_shared<const std::function<void()>>(std::move(write_back));
        std::scoped_lock lock(owner_.mutex_);
        file_->mapping_writers.push_back(barrier_);
    }

private:
    Impl& owner_;
    std::shared_ptr<File> file_;
    std::shared_ptr<const std::function<void()>> barrier_;
};

std::optional<bool> VirtualFileSystem::ZeroDeviceMappingReadable(const std::int32_t descriptor) const {
    std::scoped_lock lock(impl_->mutex_);
    const auto open = impl_->FindDescriptor(descriptor);
    if (!open->file || !open->file->character_device || !open->file->character_device->options.zero_page_mapping)
        return std::nullopt;
    if (!open->file->character_device->active) throw VfsError(kEio, "VFS character device retired");
    return open->readable;
}

VfsMappingSource VirtualFileSystem::CaptureMappingSource(const std::int32_t descriptor, VfsMappingObserver observer) {
    auto token = std::make_shared<const VfsMappingObserver>(std::move(observer));
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(impl_->mutex_);
        open = impl_->FindDescriptor(descriptor);
    }
    std::scoped_lock operation(open->mutex);
    if (open->directory || open->pipe || open->endpoint || open->file->character_device)
        throw VfsError(19, "VFS descriptor is not a regular mapping source");
    auto file = open->file;
    std::scoped_lock file_lock(*file->mutex);
    if (!file->read_at && file->read_all) impl_->Materialize(*file);
    auto lease = std::make_shared<BackingLease>(file, 0, file->size, open->host_pin, token);
    std::scoped_lock lock(impl_->mutex_);
    file->mapping_observers.push_back(token);
    ++file->mapping_observer_generation;
    std::shared_ptr<VfsMappingWriter> writer;
    if (open->writable) writer = std::make_shared<Impl::MappingWriter>(*impl_, file);
    const auto info = impl_->FileInfoLocked(*file, open->owner_id);
    return {lease,
            open->readable,
            open->writable,
            std::move(writer),
            file->node_id,
            file->spelling,
            info.device,
            info.inode,
            [weak = std::weak_ptr(lease), owner = impl_.get()](std::uint64_t offset, std::uint64_t length) {
                const auto pinned = weak.lock();
                if (!pinned) throw VfsError(kEio, "mapping source retired");
                return pinned->Snapshot(offset, length, [owner](std::uint64_t count) {
                    return owner->ReserveResourceMemory(count, false);
                });
            }};
}

std::shared_ptr<const VfsReadLease> VirtualFileSystem::CapturePinnedReadLease(const std::int32_t descriptor) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(impl_->mutex_);
        open = impl_->FindDescriptor(descriptor);
    }
    std::scoped_lock operation(open->mutex);
    if (open->directory || open->pipe || open->endpoint || open->file->character_device)
        throw VfsError(19, "VFS descriptor is not a regular positioned source");
    if (!open->readable) throw VfsError(kEbadf, "VFS descriptor is not readable");
    std::scoped_lock node_lock(*open->file->mutex);
    if (!open->file->read_at && open->file->read_all) impl_->Materialize(*open->file);
    auto token = std::make_shared<const int>(0);
    std::scoped_lock lock(impl_->mutex_);
    open->file->pinned_readers.push_back(token);
    return std::make_shared<BackingLease>(open->file, 0, open->file->size, open->host_pin, token);
}

std::shared_ptr<const VfsReadLease> VirtualFileSystem::Impl::CaptureReadLease(const std::int32_t descriptor,
                                                                              const std::uint64_t offset,
                                                                              const std::uint64_t requested_length) {
    std::shared_ptr<OpenFile> open;
    std::vector<std::shared_ptr<const std::function<void()>>> mapped;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
        if (open->file) CollectMappedWritesLocked(*open->file, mapped);
    }
    WriteBackMappings(mapped);
    std::scoped_lock operation(open->mutex);
    if (open->directory) throw VfsError(kEisdir, "cannot lease a directory");
    if (open->pipe || open->endpoint) throw VfsError(kEspipe, "cannot lease a VFS pipe");
    if (!open->readable) throw VfsError(kEbadf, "VFS descriptor is not readable");
    auto file = open->file;
    std::scoped_lock file_lock(*file->mutex);
    if (file->character_device) throw VfsError(95, "VFS character device has no read lease");
    if (offset > file->size) throw VfsError(kEinval, "VFS lease offset is past EOF");
    const auto available = file->size - offset;
    const auto length = requested_length == std::numeric_limits<std::uint64_t>::max() ? available : requested_length;
    if (length > available) throw VfsError(kEinval, "VFS lease exceeds EOF");
    if (!file->writable) {
        // A read_at backing is a stable owned source and can be shared. A
        // legacy read_all-only backing has no positioned lifetime contract,
        // so freeze it once at capture and account the materialization.
        if (!file->read_at && file->read_all) Materialize(*file);
        return std::make_shared<BackingLease>(file, offset, length, open->host_pin);
    }
    if (length > std::numeric_limits<std::size_t>::max()) throw VfsError(kEfbig, "VFS writable lease is too large");
    auto reservation = ReserveResourceMemory(length, true);
    std::vector<std::byte> snapshot(static_cast<std::size_t>(length));
    if (file->read_at) {
        try {
            const auto got = file->read_at(offset, snapshot);
            backing_read_bytes_.fetch_add(got, std::memory_order_relaxed);
            if (got != length) {
                throw VfsError(kEio, "VFS backing was truncated");
            }
        } catch (const VfsError&) {
            throw;
        } catch (const std::exception& error) {
            throw VfsError(kEio, std::string("VFS backing read failed: ") + error.what());
        }
    } else {
        Materialize(*file);
        using Difference = std::vector<std::byte>::difference_type;
        std::copy_n(file->contents.begin() + static_cast<Difference>(offset), snapshot.size(), snapshot.begin());
    }
    return std::make_shared<SnapshotLease>(std::move(snapshot), std::move(reservation));
}

std::uint64_t VirtualFileSystem::Impl::Seek(const std::int32_t descriptor, const std::int64_t offset,
                                            const VfsSeekWhence whence) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    std::scoped_lock operation(open->mutex);
    if (open->directory) {
        std::uint64_t base{};
        if (whence == VfsSeekWhence::current) {
            base = open->directory->cursor;
        } else if (whence == VfsSeekWhence::end) {
            base = open->directory->entries.size();
        }
        std::uint64_t result{};
        if (offset < 0) {
            const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1U;
            if (magnitude > base) {
                throw VfsError(kEinval, "negative VFS directory seek");
            }
            result = base - magnitude;
        } else {
            result = base + static_cast<std::uint64_t>(offset);
            if (result > open->directory->entries.size()) {
                throw VfsError(kEinval, "VFS directory seek is past end");
            }
        }
        open->directory->cursor = static_cast<std::size_t>(result);
        return result;
    }
    if (open->pipe || open->endpoint) throw VfsError(kEspipe, "VFS pipe is not seekable");
    if (open->file->character_device) {
        if (!open->file->character_device->options.seek_returns_zero)
            throw VfsError(kEspipe, "VFS character device is not seekable");
        open->offset = 0;
        return 0;
    }
    std::uint64_t base{};
    if (whence == VfsSeekWhence::current) base = open->offset;
    if (whence == VfsSeekWhence::end) {
        std::scoped_lock file_lock(*open->file->mutex);
        base = open->file->size;
    }
    std::uint64_t result{};
    if (offset < 0) {
        const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1U;
        if (magnitude > base) throw VfsError(kEinval, "negative VFS seek");
        result = base - magnitude;
    } else {
        const auto positive = static_cast<std::uint64_t>(offset);
        if (positive > std::numeric_limits<std::uint64_t>::max() - base) {
            throw VfsError(kEfbig, "VFS seek overflows");
        }
        result = base + positive;
    }
    open->offset = result;
    return result;
}

void VirtualFileSystem::Impl::Close(const std::int32_t descriptor) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = DetachDescriptorLocked(CurrentTableLocked(), descriptor);
    }
    RetireOpenFile(open);
}

std::shared_ptr<OpenFile> VirtualFileSystem::Impl::DetachDescriptorLocked(DescriptorTable& table,
                                                                          const std::int32_t descriptor) {
    const auto found = table.entries.find(descriptor);
    if (found == table.entries.end()) {
        throw VfsError(kEbadf, "VFS descriptor is not open");
    }
    auto open = std::move(found->second);
    table.entries.erase(found);
    table.close_on_exec.erase(descriptor);
    return open;
}

void VirtualFileSystem::Impl::RetireOpenFile(const std::shared_ptr<OpenFile>& open) {
    // Pipe ends signal their peers when the open description retires
    // (PipeEnd); a still-shared description keeps the end open.
    if (open->pipe_state || open->object) {
        // Closing/replacing a dup invalidates this fd even if its peer survives.
        std::scoped_lock lock(pipe_readiness_->mutex);
        pipe_readiness_->NotifyObservers();
        return;
    }
    if (open->endpoint) return;
    std::scoped_lock operation(open->mutex);
    if (!open->file) return;
    {
        std::scoped_lock lock(mutex_);
        if (!open->writable && !open->file->dirty) return;
    }
    std::scoped_lock file_lock(*open->file->mutex);
    std::scoped_lock lock(mutex_);
    FlushFileLocked(*open->file);
}

std::int32_t VirtualFileSystem::Impl::Duplicate(const std::int32_t descriptor) {
    std::scoped_lock lock(mutex_);
    auto open = FindDescriptor(descriptor);
    const auto duplicate = AllocateDescriptor();
    CurrentTableLocked().entries.emplace(duplicate, std::move(open));
    return duplicate;
}

void VirtualFileSystem::Impl::DuplicateTo(const std::int32_t source, const std::int32_t target,
                                          const bool close_on_exec) {
    if (target < 0) throw VfsError(kEbadf, "VFS descriptor number is negative");
    std::shared_ptr<OpenFile> replaced;
    {
        std::scoped_lock lock(mutex_);
        auto& table = CurrentTableLocked();
        auto open = FindDescriptor(source);
        if (source == target) return;
        if (const auto found = table.entries.find(target); found != table.entries.end()) {
            replaced = std::move(found->second);
            found->second = std::move(open);
        } else {
            table.entries.emplace(target, std::move(open));
        }
        if (close_on_exec) {
            table.close_on_exec.insert(target);
        } else {
            table.close_on_exec.erase(target);
        }
    }
    if (replaced) RetireOpenFile(replaced);
}

void VirtualFileSystem::Impl::SetCloseOnExec(const std::int32_t descriptor, const bool close_on_exec) {
    std::scoped_lock lock(mutex_);
    static_cast<void>(FindDescriptor(descriptor));
    auto& table = CurrentTableLocked();
    if (close_on_exec) {
        table.close_on_exec.insert(descriptor);
    } else {
        table.close_on_exec.erase(descriptor);
    }
}

bool VirtualFileSystem::Impl::CloseOnExec(const std::int32_t descriptor) const {
    std::scoped_lock lock(mutex_);
    static_cast<void>(FindDescriptor(descriptor));
    return CurrentTableLocked().close_on_exec.contains(descriptor);
}

void VirtualFileSystem::Impl::CloseOnExecDescriptors() {
    std::vector<std::shared_ptr<OpenFile>> closed;
    {
        std::scoped_lock lock(mutex_);
        auto& table = CurrentTableLocked();
        const auto marked = table.close_on_exec;
        for (const auto descriptor : marked)
            closed.push_back(DetachDescriptorLocked(table, descriptor));
    }
    for (const auto& open : closed)
        RetireOpenFile(open);
}

namespace {

[[nodiscard]] std::shared_ptr<OpenFile> MakeEndpointOpen(std::shared_ptr<const VfsStreamEndpoint> endpoint,
                                                         const VfsOpenStatus& status) {
    if (!endpoint) throw VfsError(kEinval, "VFS stream endpoint is empty");
    auto open = std::make_shared<OpenFile>(std::make_shared<File>(), 0, status.read, status.write, nullptr);
    open->append = status.append;
    open->non_blocking = status.non_blocking;
    open->large_file = status.large_file;
    open->no_follow = status.no_follow;
    open->sync = status.sync;
    open->direct = status.direct;
    open->no_atime = status.no_atime;
    open->endpoint = std::move(endpoint);
    return open;
}

}  // namespace

void VirtualFileSystem::Impl::InstallStreamEndpoint(const std::int32_t descriptor,
                                                    std::shared_ptr<const VfsStreamEndpoint> endpoint) {
    if (descriptor < 0) throw VfsError(kEbadf, "VFS descriptor number is negative");
    const VfsOpenStatus status{.read = endpoint && endpoint->readable, .write = endpoint && endpoint->writable};
    auto open = MakeEndpointOpen(std::move(endpoint), status);
    std::shared_ptr<OpenFile> replaced;
    {
        std::scoped_lock lock(mutex_);
        auto& table = CurrentTableLocked();
        auto& slot = table.entries[descriptor];
        replaced = std::exchange(slot, std::move(open));
        table.close_on_exec.erase(descriptor);
    }
    if (replaced) RetireOpenFile(replaced);
}

std::int32_t VirtualFileSystem::Impl::OpenStreamEndpoint(std::shared_ptr<const VfsStreamEndpoint> endpoint,
                                                         const VfsOpenStatus status) {
    auto open = MakeEndpointOpen(std::move(endpoint), status);
    std::scoped_lock lock(mutex_);
    const auto descriptor = AllocateDescriptor();
    CurrentTableLocked().entries.emplace(descriptor, std::move(open));
    return descriptor;
}

std::shared_ptr<const VfsStreamEndpoint> VirtualFileSystem::Impl::StreamEndpoint(const std::int32_t descriptor) const {
    std::scoped_lock lock(mutex_);
    const auto& table = CurrentTableLocked();
    const auto found = table.entries.find(descriptor);
    return found == table.entries.end() ? nullptr : found->second->endpoint;
}

VfsDescriptorTableId VirtualFileSystem::Impl::ForkDescriptorTable(const VfsDescriptorTableId source) {
    std::scoped_lock lock(mutex_);
    const auto found = descriptor_tables_.find(source);
    if (found == descriptor_tables_.end()) throw VfsError(kEbadf, "VFS descriptor table does not exist");
    if (next_descriptor_table_ == std::numeric_limits<VfsDescriptorTableId>::max())
        throw VfsError(kEmfile, "VFS descriptor tables are exhausted");
    const auto id = next_descriptor_table_++;
    descriptor_tables_.emplace(id, found->second);
    return id;
}

void VirtualFileSystem::Impl::ReleaseDescriptorTable(const VfsDescriptorTableId table) {
    if (table == kVfsApplicationDescriptorTable) throw VfsError(kEinval, "VFS application table cannot be released");
    DescriptorTable released;
    {
        std::scoped_lock lock(mutex_);
        const auto found = descriptor_tables_.find(table);
        if (found == descriptor_tables_.end()) throw VfsError(kEbadf, "VFS descriptor table does not exist");
        released = std::move(found->second);
        descriptor_tables_.erase(found);
    }
    for (const auto& [descriptor, open] : released.entries) {
        static_cast<void>(descriptor);
        RetireOpenFile(open);
    }
}

std::size_t VirtualFileSystem::Impl::ReadPipe(OpenFile& open, const std::span<std::byte> destination) {
    if (!open.readable) throw VfsError(kEbadf, "VFS descriptor is not readable");
    if (destination.empty()) return 0;
    auto& state = *open.pipe_state;
    for (;;) {
        const auto observed = PipeReadinessGeneration();
        {
            std::unique_lock lock(state.mutex);
            if (!state.buffer.empty()) {
                const auto count = std::min(destination.size(), state.buffer.size());
                using Difference = std::deque<std::byte>::difference_type;
                const auto last = state.buffer.begin() + static_cast<Difference>(count);
                std::copy(state.buffer.begin(), last, destination.begin());
                state.buffer.erase(state.buffer.begin(), last);
                lock.unlock();
                NotifyPipeReadiness();
                return count;
            }
            if (state.writers == 0) return 0;
        }
        if (open.non_blocking) throw VfsError(kEagain, "VFS pipe is empty");
        WaitPipeInterruptible(observed);
    }
}

std::size_t VirtualFileSystem::Impl::WritePipe(OpenFile& open, const std::span<const std::byte> source) {
    if (!open.writable) throw VfsError(kEbadf, "VFS descriptor is not writable");
    auto& state = *open.pipe_state;
    std::size_t written{};
    while (written < source.size()) {
        const auto observed = PipeReadinessGeneration();
        {
            std::unique_lock lock(state.mutex);
            if (state.readers == 0) {
                if (written != 0) return written;
                throw VfsError(kEpipe, "VFS pipe has no reader");
            }
            const auto remaining = source.size() - written;
            const auto room = kVfsPipeCapacity - state.buffer.size();
            // Writes up to PIPE_BUF are atomic; larger ones may interleave.
            const auto needed = remaining <= kVfsPipeAtomicWrite ? remaining : std::size_t{1};
            if (room >= needed) {
                const auto count = std::min(room, remaining);
                const auto first = source.subspan(written, count);
                state.buffer.insert(state.buffer.end(), first.begin(), first.end());
                written += count;
                lock.unlock();
                NotifyPipeReadiness();
                continue;
            }
        }
        if (open.non_blocking) {
            if (written != 0) return written;
            throw VfsError(kEagain, "VFS pipe is full");
        }
        try {
            WaitPipeInterruptible(observed);
        } catch (const VfsError&) {
            if (written != 0) return written;
            throw;
        }
    }
    return written;
}

void VirtualFileSystem::Impl::Materialize(File& file) {
    if (!file.read_all) return;
    std::shared_ptr<const VfsResourceReservation> reservation;
    if (file.writable) {
        reservation = ReserveResourceMemory(file.size, false);
    }
    std::vector<std::byte> contents;
    try {
        contents = file.read_all();
    } catch (const std::exception& error) {
        throw VfsError(kEio, std::string("VFS backing read failed: ") + error.what());
    } catch (...) {
        throw VfsError(kEio, "VFS backing read failed");
    }
    if (contents.size() != file.size) {
        throw VfsError(kEio, "VFS backing size differs from mounted metadata");
    }
    file.contents = std::move(contents);
    if (reservation) {
        file.materialized_reservations.push_back(std::move(reservation));
        file.materialized_reserved_bytes = file.contents.size();
    }
    full_materialized_bytes_.fetch_add(file.contents.size(), std::memory_order_relaxed);
    file.read_all = {};
    file.read_at = {};
    file.host_backing.reset();
}

std::int32_t VirtualFileSystem::Impl::AllocateDescriptor() const {
    const auto& entries = CurrentTableLocked().entries;
    for (std::int32_t descriptor = 3; descriptor < std::numeric_limits<std::int32_t>::max(); ++descriptor) {
        if (!entries.contains(descriptor)) return descriptor;
    }
    throw VfsError(kEmfile, "VFS descriptor table is full");
}

std::shared_ptr<OpenFile> VirtualFileSystem::Impl::FindDescriptor(const std::int32_t descriptor) const {
    const auto& entries = CurrentTableLocked().entries;
    const auto found = entries.find(descriptor);
    if (found == entries.end()) {
        throw VfsError(kEbadf, "VFS descriptor is not open");
    }
    return found->second;
}

namespace {

struct ThreadBindingFrame final {
    const void* owner{};
    VfsDescriptorTableId table{};
    const std::function<bool()>* interrupted{};
};

thread_local std::vector<ThreadBindingFrame> thread_bindings;

[[nodiscard]] const ThreadBindingFrame* FindThreadBinding(const void* owner) noexcept {
    for (auto it = thread_bindings.rbegin(); it != thread_bindings.rend(); ++it)
        if (it->owner == owner) return &*it;
    return nullptr;
}

}  // namespace

VfsDescriptorTableId VirtualFileSystem::Impl::CurrentTableId() const {
    const auto* binding = FindThreadBinding(this);
    return binding == nullptr ? kVfsApplicationDescriptorTable : binding->table;
}

DescriptorTable& VirtualFileSystem::Impl::CurrentTableLocked() const {
    const auto found = descriptor_tables_.find(CurrentTableId());
    if (found == descriptor_tables_.end()) throw VfsError(kEbadf, "VFS descriptor table was released");
    return found->second;
}

void VirtualFileSystem::Impl::WaitPipeInterruptible(const std::uint64_t observed) const {
    const auto* binding = FindThreadBinding(this);
    const auto* interrupted = binding == nullptr ? nullptr : binding->interrupted;
    if (interrupted != nullptr && *interrupted && (*interrupted)())
        throw VfsError::RestartableInterrupt("VFS pipe wait interrupted");
    WaitPipeReadiness(observed, std::chrono::milliseconds(10));
    if (interrupted != nullptr && *interrupted && (*interrupted)())
        throw VfsError::RestartableInterrupt("VFS pipe wait interrupted");
}

std::function<bool()> VirtualFileSystem::Impl::ThreadInterrupt() const {
    const auto* binding = FindThreadBinding(this);
    if (binding == nullptr || binding->interrupted == nullptr || !*binding->interrupted) return {};
    return *binding->interrupted;
}

std::int32_t VirtualFileSystem::Impl::OpenObject(std::shared_ptr<VfsDescriptorObject> object,
                                                 const VfsOpenStatus status, const bool close_on_exec) {
    if (!object) throw VfsError(kEinval, "VFS descriptor object is empty");
    std::scoped_lock lock(mutex_);
    auto node = std::make_shared<File>(File{{}, 0, {}, {}, true, VfsSource::runtime, false, {}});
    node->node_id = node->inode = AllocateNodeIdLocked();
    auto open = std::make_shared<OpenFile>(std::move(node), 0, status.read, status.write, nullptr, true);
    open->non_blocking = status.non_blocking;
    open->append = status.append;
    open->sync = status.sync;
    open->direct = status.direct;
    open->no_atime = status.no_atime;
    open->object = object;
    open->object_pin = std::make_unique<ObjectPin>(std::move(object));
    const auto descriptor = AllocateDescriptor();
    CurrentTableLocked().entries.emplace(descriptor, std::move(open));
    if (close_on_exec) CurrentTableLocked().close_on_exec.insert(descriptor);
    return descriptor;
}

std::shared_ptr<VfsDescriptorObject> VirtualFileSystem::Impl::DescriptorObject(const std::int32_t descriptor) const {
    std::scoped_lock lock(mutex_);
    return FindDescriptor(descriptor)->object;
}

void VirtualFileSystem::Impl::SetNonBlocking(const std::int32_t descriptor, const bool non_blocking) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    // Shared by dup and fork, as the Linux open-description flag is.
    open->non_blocking = non_blocking;
    NotifyPipeReadiness();
}

void VirtualFileSystem::Impl::SetAppend(const std::int32_t descriptor, const bool append) {
    std::scoped_lock lock(mutex_);
    FindDescriptor(descriptor)->append = append;
}

void VirtualFileSystem::Impl::SetDirect(const std::int32_t descriptor, const bool direct) {
    std::scoped_lock lock(mutex_);
    FindDescriptor(descriptor)->direct = direct;
}

void VirtualFileSystem::Impl::SetNoAtime(const std::int32_t descriptor, const bool no_atime) {
    std::scoped_lock lock(mutex_);
    FindDescriptor(descriptor)->no_atime = no_atime;
}

VfsIoContext VirtualFileSystem::Impl::IoContext(const std::int32_t descriptor) const {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
    }
    return {open->non_blocking, ThreadInterrupt()};
}

VfsThreadBinding::VfsThreadBinding(const VirtualFileSystem& vfs, const VfsDescriptorTableId table,
                                   std::function<bool()> interrupted)
    : owner_(vfs.impl_.get()), table_(table), interrupted_(std::move(interrupted)) {
    thread_bindings.push_back({owner_, table_, &interrupted_});
}

VfsThreadBinding::~VfsThreadBinding() {
    for (auto it = thread_bindings.end(); it != thread_bindings.begin();) {
        --it;
        if (it->owner == owner_ && it->interrupted == &interrupted_) {
            thread_bindings.erase(it);
            return;
        }
    }
}

VirtualFileSystem::VirtualFileSystem(const VfsConfig config) : impl_(std::make_unique<Impl>(config)) {}

VirtualFileSystem::~VirtualFileSystem() = default;

VfsResourceReservation::VfsResourceReservation(std::function<void()> release) : release_(std::move(release)) {}

VfsResourceReservation::~VfsResourceReservation() {
    if (release_) release_();
}

std::unique_ptr<VfsGeneratedFileRegistration>
VirtualFileSystem::RegisterGeneratedReadOnly(const std::string_view path, const std::uint64_t maximum_bytes,
                                             VfsReadOnlyLoader provider) {
    if (!provider || maximum_bytes == 0) throw VfsError(kEinval, "invalid generated file provider");
    auto state = std::make_shared<VfsGeneratedFileState>();
    state->maximum_bytes = maximum_bytes;
    state->provider = std::move(provider);
    auto registration = std::unique_ptr<VfsGeneratedFileRegistration>(new VfsGeneratedFileRegistration(state));
    impl_->RegisterGeneratedReadOnly(path, std::move(state));
    return registration;
}

void VirtualFileSystem::PutFile(const std::string_view path, const std::span<const std::byte> contents,
                                const bool writable) {
    impl_->PutFile(path, contents, writable);
}

void VirtualFileSystem::PutReadOnlyFile(const std::string_view path, const std::uint64_t size,
                                        VfsReadAtLoader read_at) {
    impl_->PutReadOnlyFile(path, size, std::move(read_at));
}

void VirtualFileSystem::Mount(const VfsSource source, const std::string_view root,
                              const std::span<const VfsMountEntry> entries) {
    impl_->Mount(source, root, entries);
}

void VirtualFileSystem::MountLazyReadOnly(const VfsSource source, const std::string_view root,
                                          const std::span<const VfsLazyMountEntry> entries,
                                          std::optional<VfsReadOnlyVolume> volume) {
    if (source != VfsSource::apk && source != VfsSource::obb) {
        throw VfsError(kEinval, "lazy read-only VFS mount requires APK or OBB source");
    }
    // A volume may be entirely empty, but must still publish its root.
    const std::array<std::string, 1> empty_root{""};
    impl_->MountLazy(
        source, root, entries, false, {},
        volume && entries.empty() ? std::span<const std::string>(empty_root) : std::span<const std::string>{}, volume);
}

void VirtualFileSystem::MountHostDirectory(const std::string_view root, const std::filesystem::path& directory,
                                           const VfsHostWrites writes) {
    impl_->MountHostDirectory(root, directory, writes);
}

void VirtualFileSystem::MountHostFile(const VfsSource source, const std::string_view root,
                                      const std::filesystem::path& file) {
    impl_->MountHostFile(source, root, file);
}

std::shared_ptr<const VfsResourceReservation> VirtualFileSystem::ReserveResourceMemory(const std::uint64_t bytes) {
    return impl_->ReserveResourceMemory(bytes, false);
}

void VirtualFileSystem::AddPathAlias(const std::string_view alias, const std::string_view target) {
    impl_->AddPathAlias(alias, target);
}

void VirtualFileSystem::SetWorkingDirectory(const std::string_view path) {
    impl_->SetWorkingDirectory(path);
}

void VirtualFileSystem::SetWorkingDirectory(const std::int32_t descriptor) {
    impl_->SetWorkingDirectory(descriptor);
}

std::optional<std::string> VirtualFileSystem::WorkingDirectory() const {
    return impl_->WorkingDirectory();
}

std::string VirtualFileSystem::CanonicalPath(const std::string_view path) const {
    return impl_->CanonicalPath(path);
}

void VirtualFileSystem::SetLookupObserver(VfsLookupObserver observer) {
    std::scoped_lock lock(impl_->lookup_observer_mutex_);
    impl_->lookup_observer_ = observer ? std::make_shared<const VfsLookupObserver>(std::move(observer)) : nullptr;
    impl_->lookup_observed_.store(impl_->lookup_observer_ != nullptr, std::memory_order_release);
}

void VirtualFileSystem::Impl::NotifyLookup(const std::string_view path, const bool found) const noexcept {
    if (!lookup_observed_.load(std::memory_order_acquire)) return;
    std::shared_ptr<const VfsLookupObserver> observer;
    {
        std::scoped_lock lock(lookup_observer_mutex_);
        observer = lookup_observer_;
    }
    if (!observer) return;
    // Diagnostics must never replace the result the guest is about to see.
    try {
        (*observer)(CanonicalPath(path), found);
    } catch (...) {
    }
}

namespace {
// Impl is deduced: the private nested type cannot be named here.
template <class Impl, class Call>
auto ObserveLookup(const Impl& impl, const std::string_view path, Call&& call, const bool report_found = true) {
    try {
        auto result = call();
        if (report_found) impl.NotifyLookup(path, true);
        return result;
    } catch (const VfsError& error) {
        if (error.ErrorNumber() == kEnoent) impl.NotifyLookup(path, false);
        throw;
    }
}
}  // namespace

std::string VirtualFileSystem::FileSpelling(const std::string_view path) const {
    return impl_->FileSpelling(path);
}

void VirtualFileSystem::SetApplicationOwner(std::string_view data_root, std::uint32_t uid) {
    impl_->SetApplicationOwner(data_root, uid);
}

void VirtualFileSystem::SetLastModified(std::string_view path, std::int64_t millis) {
    impl_->SetLastModified(path, millis);
}

std::uint32_t VirtualFileSystem::SetUmask(std::uint32_t mask) {
    return impl_->SetUmask(mask);
}

std::optional<std::string> VirtualFileSystem::ReadLink(std::string_view path, std::uint32_t pid,
                                                       std::string_view executable, bool& alias) const {
    return impl_->ReadLink(path, pid, executable, alias);
}

void VirtualFileSystem::SetTimes(std::string_view path, std::optional<std::int64_t> millis, bool explicit_times,
                                 std::uint32_t uid) {
    impl_->SetTimes(path, millis, explicit_times, uid);
}

void VirtualFileSystem::SetTimes(std::int32_t fd, std::optional<std::int64_t> millis, bool explicit_times,
                                 std::uint32_t uid) {
    impl_->SetTimes(fd, millis, explicit_times, uid);
}

void VirtualFileSystem::Chown(std::string_view path, std::uint32_t uid, std::uint32_t gid, std::uint32_t caller_uid,
                              std::uint32_t caller_gid) {
    impl_->Chown(path, uid, gid, caller_uid, caller_gid);
}

void VirtualFileSystem::Fchown(std::int32_t fd, std::uint32_t uid, std::uint32_t gid, std::uint32_t caller_uid,
                               std::uint32_t caller_gid) {
    impl_->Fchown(fd, uid, gid, caller_uid, caller_gid);
}

void VirtualFileSystem::Chmod(std::string_view path, std::uint32_t mode) {
    impl_->Chmod(path, mode);
}

void VirtualFileSystem::Fchmod(std::int32_t fd, std::uint32_t mode) {
    impl_->Fchmod(fd, mode);
}

VfsFileInfo VirtualFileSystem::Stat(const std::string_view path) const {
    return ObserveLookup(*impl_, path, [&] { return impl_->Stat(path); });
}

std::optional<VfsFileInfo> VirtualFileSystem::TryStat(const std::string_view path) const {
    std::optional<VfsFileInfo> info;
    try {
        info = impl_->TryStat(path);
    } catch (const VfsError& error) {
        // Resolving '..' through an absent directory still throws.
        if (error.ErrorNumber() != kEnoent) throw;
    }
    impl_->NotifyLookup(path, info.has_value());
    return info;
}

GuestFileSystemStats VirtualFileSystem::StatVfs(std::string_view path) const {
    return impl_->StatVfs(path);
}

GuestFileSystemStats VirtualFileSystem::StatVfs(std::int32_t descriptor) const {
    return impl_->StatVfs(descriptor);
}

std::unique_ptr<VfsCharacterDeviceRegistration>
VirtualFileSystem::RegisterReadOnlyCharacterDevice(const std::string_view path, const std::uint64_t device_number,
                                                   VfsCharacterReader reader) {
    return RegisterCharacterDevice(path, device_number, std::move(reader));
}

std::unique_ptr<VfsCharacterDeviceRegistration>
VirtualFileSystem::RegisterCharacterDevice(const std::string_view path, const std::uint64_t device_number,
                                           VfsCharacterReader reader, const VfsCharacterDeviceOptions options) {
    if (!reader) throw VfsError(kEinval, "VFS character device requires a reader");
    auto state = std::make_shared<VfsCharacterDeviceState>();
    state->reader = std::move(reader);
    state->device_number = device_number;
    state->options = options;
    auto registration = std::unique_ptr<VfsCharacterDeviceRegistration>(new VfsCharacterDeviceRegistration(state));
    impl_->RegisterCharacterDevice(path, std::move(state));
    return registration;
}

std::int32_t VirtualFileSystem::Duplicate(const std::int32_t descriptor) {
    return impl_->Duplicate(descriptor);
}

void VirtualFileSystem::DuplicateTo(const std::int32_t source, const std::int32_t target, const bool close_on_exec) {
    impl_->DuplicateTo(source, target, close_on_exec);
}

void VirtualFileSystem::SetCloseOnExec(const std::int32_t descriptor, const bool close_on_exec) {
    impl_->SetCloseOnExec(descriptor, close_on_exec);
}

bool VirtualFileSystem::CloseOnExec(const std::int32_t descriptor) const {
    return impl_->CloseOnExec(descriptor);
}

void VirtualFileSystem::CloseOnExecDescriptors() {
    impl_->CloseOnExecDescriptors();
}

void VirtualFileSystem::InstallStreamEndpoint(const std::int32_t descriptor,
                                              std::shared_ptr<const VfsStreamEndpoint> endpoint) {
    impl_->InstallStreamEndpoint(descriptor, std::move(endpoint));
}

std::int32_t VirtualFileSystem::OpenStreamEndpoint(std::shared_ptr<const VfsStreamEndpoint> endpoint,
                                                   const VfsOpenStatus status) {
    return impl_->OpenStreamEndpoint(std::move(endpoint), status);
}

std::shared_ptr<const VfsStreamEndpoint> VirtualFileSystem::StreamEndpoint(const std::int32_t descriptor) const {
    return impl_->StreamEndpoint(descriptor);
}

VfsDescriptorTableId VirtualFileSystem::ForkDescriptorTable(const VfsDescriptorTableId source) {
    return impl_->ForkDescriptorTable(source);
}

void VirtualFileSystem::ReleaseDescriptorTable(const VfsDescriptorTableId table) {
    impl_->ReleaseDescriptorTable(table);
}

VfsDescriptorTableId VirtualFileSystem::CurrentDescriptorTable() const {
    return impl_->CurrentTableId();
}

std::vector<VfsDirectoryEntry> VirtualFileSystem::ListDirectory(const std::string_view path) const {
    // A missing directory lists as empty, so success here is no evidence it exists.
    return ObserveLookup(*impl_, path, [&] { return impl_->ListDirectory(path); }, false);
}

void VirtualFileSystem::CreateDirectory(const std::string_view path, const std::optional<std::uint32_t> mode) {
    impl_->CreateDirectory(path, mode);
}

void VirtualFileSystem::RemoveFile(const std::string_view path) {
    impl_->RemoveFile(path);
}

void VirtualFileSystem::RemoveDirectory(const std::string_view path) {
    impl_->RemoveDirectory(path);
}

void VirtualFileSystem::Rename(const std::string_view from, const std::string_view to) {
    impl_->Rename(from, to);
}

std::int32_t VirtualFileSystem::Open(const std::string_view path, const VfsOpenOptions options) {
    if (options.create) return impl_->Open(path, options);
    return ObserveLookup(*impl_, path, [&] { return impl_->Open(path, options); });
}

std::int32_t VirtualFileSystem::OpenDirectory(const std::string_view path) {
    return ObserveLookup(*impl_, path, [&] { return impl_->OpenDirectory(path); });
}

bool VirtualFileSystem::IsAppend(const std::int32_t descriptor) const {
    std::scoped_lock lock(impl_->mutex_);
    return impl_->FindDescriptor(descriptor)->append;
}

VfsOpenStatus VirtualFileSystem::Impl::DescriptorStatus(const std::int32_t descriptor) const {
    std::scoped_lock lock(mutex_);
    const auto open = FindDescriptor(descriptor);
    return {open->readable,   open->writable,  open->append, open->non_blocking, static_cast<bool>(open->directory),
            open->large_file, open->no_follow, open->sync,   open->direct,       open->no_atime};
}

VfsFlockResult VirtualFileSystem::Impl::Flock(const std::int32_t descriptor, const VfsFlockOperation operation,
                                              const bool non_blocking, const VfsFlockWait& wait) {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(mutex_);
        open = FindDescriptor(descriptor);
        if (operation != VfsFlockOperation::unlock && !open->readable && !open->writable)
            throw VfsError(kEbadf, "VFS flock requires readable or writable description");
        if (!open->flock_owner) {
            std::pair<std::uint64_t, std::uint64_t> node;
            if (open->endpoint) {
                auto& inode = endpoint_inodes_[open->endpoint];
                if (inode == 0) inode = AllocateNodeIdLocked();
                node = {0, inode};
            } else if (open->directory) {
                node = {open->directory->info.device, open->directory->info.inode};
            } else {
                const auto info = FileInfoLocked(*open->file, open->owner_id);
                // DescriptorInfo uses pipefs (makedev(0,7)) for these objects.
                node = {open->pipe ? 7U : info.device, info.inode};
            }
            open->flock_owner = std::make_unique<FlockOwner>();
            open->flock_owner->table = flocks_;
            open->flock_owner->node = node;
        }
    }
    const auto& owner = *open->flock_owner;
    auto& table = *owner.table;
    const auto interrupted = wait.interrupted ? wait.interrupted : ThreadInterrupt();
    bool waited = false;
    std::unique_lock lock(table.mutex);
    for (;;) {
        if (const auto found = table.locks.find(&owner); found != table.locks.end()) {
            if (found->second.operation == operation) return {0, waited};
            table.locks.erase(found);
            table.changed.notify_all();
            if (operation != VfsFlockOperation::unlock) {
                // Linux flock_lock_file drops the table lock and reschedules
                // between releasing the old lock and competing for the new one.
                lock.unlock();
                std::this_thread::yield();
                lock.lock();
            }
        }
        if (operation == VfsFlockOperation::unlock) return {0, waited};
        const bool conflict = std::any_of(table.locks.begin(), table.locks.end(), [&](const auto& entry) {
            return entry.first != &owner && entry.second.node == owner.node &&
                   (operation == VfsFlockOperation::exclusive ||
                    entry.second.operation == VfsFlockOperation::exclusive);
        });
        if (!conflict) {
            table.locks.insert_or_assign(&owner, FlockTable::Lock{owner.node, operation});
            return {0, waited};
        }
        if (non_blocking) return {kEagain, waited};
        if (interrupted && interrupted()) return {kEintr, waited};
        auto slice = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::milliseconds(10));
        if (wait.wait_slice) slice = std::min(slice, wait.wait_slice());
        if (slice.count() <= 0) return {kEtimedout, waited};  // Owner deadline, as for futex WAIT.
        base::OffCpuWait([&] { return table.changed.wait_for(lock, slice); });
        waited = true;
        if (interrupted && interrupted()) return {kEintr, waited};
    }
}

VfsFlockResult VirtualFileSystem::Flock(const std::int32_t descriptor, const VfsFlockOperation operation,
                                        const bool non_blocking, const VfsFlockWait& wait) {
    return impl_->Flock(descriptor, operation, non_blocking, wait);
}

VfsOpenStatus VirtualFileSystem::DescriptorStatus(const std::int32_t descriptor) const {
    return impl_->DescriptorStatus(descriptor);
}

std::vector<VfsDirectoryEntry> VirtualFileSystem::ReadDirectory(const std::int32_t descriptor,
                                                                const std::size_t maximum) {
    return impl_->ReadDirectory(descriptor, maximum);
}

VfsFileInfo VirtualFileSystem::DescriptorInfo(const std::int32_t descriptor) const {
    return impl_->DescriptorInfo(descriptor);
}

std::optional<std::uint32_t> VirtualFileSystem::PipePollEvents(std::int32_t descriptor) const {
    return impl_->PipePollEvents(descriptor);
}

std::optional<std::size_t> VirtualFileSystem::PipeBuffered(const std::int32_t descriptor) const {
    std::shared_ptr<OpenFile> open;
    {
        std::scoped_lock lock(impl_->mutex_);
        open = impl_->FindDescriptor(descriptor);
    }
    if (open->object) return open->object->Available();
    if (!open->pipe_state) return std::nullopt;
    std::scoped_lock contents(open->pipe_state->mutex);
    return open->pipe_state->buffer.size();
}

void VirtualFileSystem::NotifyReadiness() const {
    // Object OnLastClose callbacks may run as impl_ retires its FD tables.
    // No waiters remain once the owning VFS implementation is being deleted.
    if (impl_) impl_->NotifyPipeReadiness();
}

std::int32_t VirtualFileSystem::OpenObject(std::shared_ptr<VfsDescriptorObject> object, const VfsOpenStatus status) {
    return impl_->OpenObject(std::move(object), status);
}

std::shared_ptr<VfsDescriptorObject> VirtualFileSystem::DescriptorObject(const std::int32_t descriptor) const {
    return impl_->DescriptorObject(descriptor);
}

void VirtualFileSystem::SetAppend(const std::int32_t descriptor, const bool append) {
    impl_->SetAppend(descriptor, append);
}

void VirtualFileSystem::SetDirect(const std::int32_t descriptor, const bool direct) {
    impl_->SetDirect(descriptor, direct);
}

void VirtualFileSystem::SetNoAtime(const std::int32_t descriptor, const bool no_atime) {
    impl_->SetNoAtime(descriptor, no_atime);
}

void VirtualFileSystem::SetNonBlocking(const std::int32_t descriptor, const bool non_blocking) {
    impl_->SetNonBlocking(descriptor, non_blocking);
}

VfsIoContext VirtualFileSystem::IoContext(const std::int32_t descriptor) const {
    return impl_->IoContext(descriptor);
}

void VirtualFileSystem::ObservePipeReadiness(const std::shared_ptr<base::WaitEvent>& event) {
    auto& readiness = *impl_->pipe_readiness_;
    std::scoped_lock lock(readiness.mutex);
    std::erase_if(readiness.observers, [](const auto& weak) { return weak.expired(); });
    readiness.observers.emplace_back(event);
}

std::uint64_t VirtualFileSystem::PipeReadinessGeneration() const {
    return impl_->PipeReadinessGeneration();
}

void VirtualFileSystem::WaitPipeReadiness(const std::uint64_t observed, const std::chrono::nanoseconds timeout) const {
    impl_->WaitPipeReadiness(observed, timeout);
}

VfsPipeDescriptors VirtualFileSystem::CreatePipe(const bool non_blocking) {
    return impl_->CreatePipe(non_blocking);
}

std::size_t VirtualFileSystem::Read(const std::int32_t descriptor, const std::span<std::byte> destination) {
    return impl_->Read(descriptor, destination);
}

std::size_t VirtualFileSystem::ReadAt(const std::int32_t descriptor, const std::uint64_t offset,
                                      const std::span<std::byte> destination) {
    return impl_->ReadAt(descriptor, offset, destination);
}

std::size_t VirtualFileSystem::Write(const std::int32_t descriptor, const std::span<const std::byte> source) {
    return impl_->Write(descriptor, source);
}

std::size_t VirtualFileSystem::WriteAt(const std::int32_t descriptor, const std::uint64_t offset,
                                       const std::span<const std::byte> source) {
    return impl_->WriteAt(descriptor, offset, source);
}

std::shared_ptr<const VfsReadLease> VirtualFileSystem::CaptureReadLease(const std::int32_t descriptor,
                                                                        const std::uint64_t offset,
                                                                        const std::uint64_t length) {
    return impl_->CaptureReadLease(descriptor, offset, length);
}

VfsIoStatistics VirtualFileSystem::IoStatistics() const {
    return impl_->IoStatistics();
}

std::uint64_t VirtualFileSystem::Seek(const std::int32_t descriptor, const std::int64_t offset,
                                      const VfsSeekWhence whence) {
    return impl_->Seek(descriptor, offset, whence);
}

void VirtualFileSystem::Truncate(const std::string_view path, const std::uint64_t size) {
    impl_->Truncate(path, size);
}

void VirtualFileSystem::Truncate(const std::int32_t descriptor, const std::uint64_t size) {
    impl_->Truncate(descriptor, size);
}

void VirtualFileSystem::Flush(const std::int32_t descriptor) {
    impl_->Flush(descriptor);
}

void VirtualFileSystem::FlushAll() {
    impl_->FlushAll();
}

void VirtualFileSystem::AttachSandbox(SandboxStore& store, const std::span<const std::string> writable_roots,
                                      bool persistent_host_services) {
    impl_->AttachSandbox(store, writable_roots);
    impl_->persistent_host_services_ = persistent_host_services;
}

std::filesystem::path VirtualFileSystem::SandboxDirectory() const {
    std::scoped_lock lock(impl_->mutex_);
    return impl_->sandbox_ && impl_->persistent_host_services_ ? impl_->sandbox_->Directory() : std::filesystem::path{};
}

bool VirtualFileSystem::SandboxAttached() const {
    return impl_->SandboxAttached();
}

void VirtualFileSystem::Close(const std::int32_t descriptor) {
    impl_->Close(descriptor);
}

}  // namespace ogplay::runtime

namespace ogplay::runtime {
std::optional<VfsSnapshot> VirtualFileSystem::TrySnapshot() const {
    return impl_->TrySnapshot();
}

std::optional<VfsSnapshot> VirtualFileSystem::Impl::TrySnapshot() const {
    VfsSnapshot result;
    result.flushes = flushes_.load(std::memory_order_relaxed);
    std::vector<std::pair<std::int32_t, std::shared_ptr<OpenFile>>> opens;
    {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return std::nullopt;
        result.sandbox_attached = sandbox_ != nullptr;
        result.total_mounts = mounts_.size();
        for (const auto& [id, table] : descriptor_tables_) {
            static_cast<void>(id);
            result.total_descriptors += table.entries.size();
        }
        for (const auto& mount : mounts_) {
            if (result.mounts.size() == 128) break;
            result.mounts.push_back(mount);
        }
        ForEachOpenLocked([&opens](const std::int32_t fd, const std::shared_ptr<OpenFile>& open) {
            if (opens.size() < 128) opens.emplace_back(fd, open);
        });
    }
    result.partial = result.total_mounts > 128 || result.total_descriptors > 128;
    for (const auto& [fd, open] : opens) {
        VfsDescriptorSnapshot row;
        row.fd = fd;
        std::unique_lock lock(open->mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            row.busy = true;
            result.partial = true;
        } else {
            row.offset = open->offset;
            row.readable = open->readable;
            row.writable = open->writable;
            if (open->file) row.node_id = open->file->node_id;
        }
        result.descriptors.push_back(row);
    }
    std::unique_lock budget_lock(resource_budget_->mutex, std::try_to_lock);
    if (!budget_lock.owns_lock()) return std::nullopt;
    result.io = {backing_read_bytes_.load(std::memory_order_relaxed),
                 full_materialized_bytes_.load(std::memory_order_relaxed),
                 resource_budget_->used,
                 resource_budget_->high_water,
                 resource_budget_->snapshot_used,
                 resource_budget_->snapshot_high_water};
    host_pool_->AddStatistics(result.io);
    return result;
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
std::optional<std::uint64_t> VirtualFileSystem::TryDescriptorNode(std::int32_t fd) const {
    std::unique_lock lock(impl_->mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    const auto& entries = impl_->CurrentTableLocked().entries;
    const auto found = entries.find(fd);
    if (found == entries.end() || !found->second->file) return std::nullopt;
    return found->second->file->node_id;
}
}  // namespace ogplay::runtime
