#pragma once

#include <cstddef>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <system_error>
#include <vector>

namespace ogplay::hal {

// Identity comes from the opened object, never from its pathname. It is not
// a content snapshot: in-place host modifications remain externally owned.
struct HostReadFileInfo final {
    std::array<std::uint64_t, 3> identity{};
    std::uint64_t size{};
    bool operator==(const HostReadFileInfo&) const = default;
};

struct HostReadMapping final {
    std::shared_ptr<const void> owner;
    std::span<const std::byte> bytes;
};

class HostReadFile {
public:
    virtual ~HostReadFile() = default;
    [[nodiscard]] virtual HostReadFileInfo Info() const noexcept = 0;
    [[nodiscard]] virtual HostReadMapping Map() const = 0;
    [[nodiscard]] virtual std::size_t ReadAt(
        std::uint64_t offset, std::span<std::byte> destination,
        std::stop_token stop = {}) const = 0;
};

// Rejects final-component symlinks/reparse points and non-regular files. On Linux/Android a
// /proc/self/fd/<n> path is a descriptor the process holds (an Android SAF pick) and is duplicated.
// Native errors are reported as std::system_error; no CRT streams are used.
[[nodiscard]] std::shared_ptr<const HostReadFile> OpenHostReadFile(
    const std::filesystem::path& path);

// Creates destination as a copy-on-write clone of a regular source file. Returns
// false, leaving no destination, when the host or volume cannot clone; other
// failures throw std::system_error. Destination must not exist yet.
[[nodiscard]] bool TryCloneFile(const std::filesystem::path& source,
                                const std::filesystem::path& destination);

// Commits an already closed, same-directory temporary file by atomic name
// replacement. Existing readers keep their original object. Windows retries
// transient sharing conflicts a bounded number of times; permanent failure
// returns the native error and never falls back to removing the destination.
[[nodiscard]] std::error_code ReplaceHostFileAtomic(const std::filesystem::path& temporary,
                                                    const std::filesystem::path& destination);

enum class HostFileType : std::uint8_t { regular, directory, other };

struct HostFileInfo final {
    HostFileType type{HostFileType::other};
    std::uint64_t size{};

    bool operator==(const HostFileInfo&) const = default;
};

class HostFileSystem {
public:
    virtual ~HostFileSystem() = default;
    [[nodiscard]] virtual std::optional<HostFileInfo> Status(
        const std::filesystem::path& path) const = 0;
    [[nodiscard]] virtual std::vector<std::byte> ReadFile(
        const std::filesystem::path& path) const = 0;
    virtual void WriteFile(const std::filesystem::path& path,
                           std::span<const std::byte> contents) = 0;
    virtual void CreateDirectories(const std::filesystem::path& path) = 0;
};

[[nodiscard]] std::unique_ptr<HostFileSystem> CreateStandardHostFileSystem();

}  // namespace ogplay::hal
