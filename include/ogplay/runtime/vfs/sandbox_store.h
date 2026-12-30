#pragma once

// Per-installation persistent storage (ADR-0020, docs/design/storage-security.md).
// The only code that touches a storage directory: everything above it sees
// the VirtualFileSystem. Depends on the standard library alone.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ogplay::runtime {

struct SandboxConfig final {
    // Reported as the device's internal/external volume size, so it matches an
    // ordinary 16 GB phone. Exceeding it is -ENOSPC, like a full sdcard.
    std::uint64_t byte_quota{16ULL * 1024ULL * 1024ULL * 1024ULL};
    std::uint64_t maximum_files{65536};
};

// One stored entry as it exists on the host.
struct SandboxEntry final {
    std::string path;  // guest absolute path, spelled as stored
    std::uint64_t size{};
    bool is_directory{};
};

class SandboxStore final {
public:
    // Opens (creating if needed) the storage directory itself: identity.toml,
    // data/ (/data/data/<package>) and sdcard/ (/sdcard). Leftover crash
    // temporaries are removed; the count is reported through
    // TemporaryFilesRemoved so the caller can log it. installation_id names
    // the instance for statistics and must belong to package.
    [[nodiscard]] static std::unique_ptr<SandboxStore> Open(const std::filesystem::path& directory,
                                                            std::string_view installation_id, std::string_view package,
                                                            SandboxConfig config = {});
    // Creates a storage directory that must not exist yet (EEXIST otherwise).
    [[nodiscard]] static std::unique_ptr<SandboxStore> Create(const std::filesystem::path& directory,
                                                              std::string_view installation_id,
                                                              std::string_view package, SandboxConfig config = {});
    ~SandboxStore();
    SandboxStore(const SandboxStore&) = delete;
    SandboxStore& operator=(const SandboxStore&) = delete;

    // Index snapshot in guest-path order, so directory enumeration built on
    // top of it is deterministic.
    [[nodiscard]] std::vector<SandboxEntry> Entries() const;
    // Folded guest directories every device has and the guest cannot remove:
    // /data/data/<package>, /sdcard and the package's Android/data and Android/obb.
    [[nodiscard]] std::span<const std::string> SemanticRoots() const;
    [[nodiscard]] std::vector<std::byte> ReadFile(std::string_view guest_path) const;
    // The host file of a stored guest file, for positioned reads.
    [[nodiscard]] std::filesystem::path HostPath(std::string_view guest_path) const;

    // tmp + rename in the same directory: a crash leaves either the old or
    // the new contents, never a half-written file. New host names take the
    // guest's spelling; existing directories keep theirs.
    void WriteFileAtomic(std::string_view guest_path, std::span<const std::byte> contents);
    void CreateDirectory(std::string_view guest_path);
    // Removes a file or empty directory; an absent path is already removed.
    // Semantic roots are rejected with EBUSY. A guest rename is composed by
    // the VFS (write the new name, remove the old one); the store has no
    // rename of its own.
    void Remove(std::string_view guest_path);
    // Android's "clear data": empties /data/data/<package> and
    // /sdcard/Android/data/<package> except the guest subtrees in keep; the
    // rest of /sdcard and identity.toml (ANDROID_ID) stay. A failure part way
    // leaves a valid, partly cleared store that clearing again finishes.
    void Clear(std::span<const std::string> keep = {});

    [[nodiscard]] std::uint64_t UsedBytes() const;
    [[nodiscard]] std::uint64_t FileCount() const;
    [[nodiscard]] std::uint64_t QuotaBytes() const;
    [[nodiscard]] std::uint64_t EntryQuota() const;
    [[nodiscard]] static std::uint64_t MaximumEncodedNameBytes();
    [[nodiscard]] const std::string& Package() const;
    [[nodiscard]] const std::string& InstallationId() const;
    [[nodiscard]] const std::filesystem::path& Directory() const;
    [[nodiscard]] std::uint64_t TemporaryFilesRemoved() const;
    // Host root names recreated while opening; the frontend logs the recovery.
    [[nodiscard]] std::span<const std::string> RecreatedSemanticRoots() const;
    // Returns the storage-stable API 19 ANDROID_ID. The caller supplies
    // exactly 64 bits of OS entropy; it is consumed only when the storage has
    // no identity yet. Persistence remains owned by this store.
    [[nodiscard]] std::string EnsureAndroidId(std::span<const std::byte> entropy);
    // Empty until the first EnsureAndroidId.
    [[nodiscard]] std::optional<std::string> AndroidId() const;
    // Sandbox-stable ro.serialno (Build.SERIAL): 16 lowercase hex digits drawn
    // from its own 64 bits of OS entropy, independent of ANDROID_ID, and
    // created on the first launch that lacks one.
    [[nodiscard]] std::string EnsureSerialNumber(std::span<const std::byte> entropy);
    [[nodiscard]] std::optional<std::string> SerialNumber() const;

    // Gives the storage the device identity its data was made with (both 16 lowercase hex digits); an absent value
    // keeps the stored one.
    void SetIdentity(const std::optional<std::string>& android_id, const std::optional<std::string>& serialno);

    // Host filename translation, exposed for its own tests: guest path
    // segments become host-safe names losslessly in both directions.
    [[nodiscard]] static std::string EscapeSegment(std::string_view segment);
    [[nodiscard]] static std::string UnescapeSegment(std::string_view segment);

private:
    [[nodiscard]] static std::unique_ptr<SandboxStore> OpenInternal(const std::filesystem::path& root,
                                                                    std::string_view installation_id,
                                                                    std::string_view package, SandboxConfig config,
                                                                    bool require_new);
    class Impl;
    explicit SandboxStore(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime
