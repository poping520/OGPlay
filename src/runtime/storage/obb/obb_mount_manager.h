#pragma once

#include "ogplay/runtime/common/obb_metadata.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <map>
#include <mutex>
#include <optional>

namespace ogplay::base {
class Logger;
}

namespace ogplay::runtime::obb {
inline constexpr std::size_t kMaximumFooterSize = 32768;
// tail contains the last min(file_length, kMaximumFooterSize + 8) bytes.
[[nodiscard]] std::optional<ObbMetadata> ParseFooter(std::span<const std::byte> tail, std::uint64_t file_length);
[[nodiscard]] std::optional<ObbMetadata> Scan(VirtualFileSystem& vfs, std::string_view path);

class ObbMountManager final {
public:
    // API19 MountService.ObbState.ownerGid: UserHandle.getSharedAppGid(callingUid).
    [[nodiscard]] static std::uint32_t SharedAppGid(std::uint32_t application_uid) {
        return 50000U + application_uid % 100000U - 10000U;
    }

    explicit ObbMountManager(VirtualFileSystem& vfs, std::uint32_t application_uid = 10000,
                             base::Logger* logger = nullptr)
        : vfs_(vfs), gid_(SharedAppGid(application_uid)), logger_(logger) {}

    ~ObbMountManager();
    // key presence is significant, including an empty string.
    int Mount(std::string_view raw_path, std::string_view canonical_path, std::optional<std::string_view> key,
              std::string_view package);
    int Unmount(std::string_view raw_path, bool force);
    [[nodiscard]] bool IsMounted(std::string_view raw_path) const;
    [[nodiscard]] std::optional<std::string> MountedPath(std::string_view raw_path) const;

private:
    VirtualFileSystem& vfs_;
    std::uint32_t gid_;
    base::Logger* logger_;
    mutable std::mutex mutex_;
    // ObbState per rawPath -> mount root (vold path hash). Several rawPaths of
    // one canonical file share a root, as vold answers "busy" and MountService
    // still records MOUNTED.
    std::map<std::string, std::string, std::less<>> mounts_;
    // Active VFS volumes (vold mounts) by root, holding the pinned OBB source.
    std::map<std::string, std::shared_ptr<const VfsReadLease>, std::less<>> volumes_;
};
}  // namespace ogplay::runtime::obb
