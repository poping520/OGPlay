#pragma once

// Shared guest C-string path reader for the file syscall binders. Reads up to
// 4096 bytes from the guest address space and fails with ENAMETOOLONG when no
// NUL terminator is found, so every binder reports the identical errno.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::runtime::syscall_detail {

[[nodiscard]] inline std::string ReadGuestPath(
    memory::AddressSpace& address_space, const std::uint32_t raw_address) {
    constexpr std::int32_t kEnametoolong = 36;
    constexpr std::size_t kMaximumBytes = 4096;
    const memory::GuestAddress address{raw_address};
    const auto length = address_space.BoundedCStringLength(address, kMaximumBytes);
    if (length < kMaximumBytes) {
        std::string path(length, '\0');
        address_space.Read(address, std::as_writable_bytes(std::span{path}));
        // Another guest thread may have shortened the string since the scan.
        if (const auto end = path.find('\0'); end != std::string::npos) path.resize(end);
        return path;
    }
    throw VfsError(kEnametoolong, "guest path is not null-terminated");
}

// Absolute paths ignore dirfd; VFS resolves AT_FDCWD relative paths using guest cwd.
[[nodiscard]] inline std::string ReadGuestPathAt(memory::AddressSpace& address_space, const std::uint32_t directory_fd,
                                                 const std::uint32_t raw_path) {
    auto path = ReadGuestPath(address_space, raw_path);
    if ((path.empty() || path.front() != '/') && directory_fd != 0xffffff9cU)
        throw VfsError(95, "directory-relative *at() paths are not implemented");
    return path;
}

}  // namespace ogplay::runtime::syscall_detail
