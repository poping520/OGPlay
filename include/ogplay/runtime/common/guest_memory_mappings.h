#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ogplay/memory/address.h"

namespace ogplay::runtime {

inline constexpr std::uint32_t kApi19MmapPageSize = 4096;

struct GuestMmapRequest final {
    memory::GuestAddress address;
    std::uint32_t size, protection, flags;
    std::int32_t fd;
    std::uint32_t page_offset;
};

struct GuestFileMapping final {
    memory::GuestRange range;
    std::string path;
    std::uint64_t offset{}, device{}, inode{};
    bool shared{};
};

// Linux results: a zero-extended guest address or a negative errno for map,
// zero or a negative errno for unmap and sync.
struct GuestMemoryMappings final {
    // Sorted, owned snapshots of current file intervals; offsets refer to range start.
    std::function<std::vector<GuestFileMapping>()> describe;
    // Nonempty only for a file page gated by EOF (Linux SIGBUS).
    std::function<std::string(memory::GuestAddress)> fault_detail;
    std::function<std::int64_t(const GuestMmapRequest&)> map;
    std::function<std::int32_t(memory::GuestAddress, std::uint32_t)> unmap;
    std::function<std::int32_t(memory::GuestAddress, std::uint32_t, std::uint32_t, std::uint64_t)> sync;
};

}  // namespace ogplay::runtime
