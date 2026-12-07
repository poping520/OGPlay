#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "ogplay/runtime/syscall/syscall.h"

namespace ogplay::test {

// Shared only by the file IO and file metadata syscall test families.
struct MetadataSyscallFixture final {
    ogplay::base::CapabilityLedger ledger;
    ogplay::runtime::A32SyscallDispatcher dispatcher;
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::memory::AddressSpace memory;

    explicit MetadataSyscallFixture(ogplay::runtime::VfsConfig config = {});
    void WriteString(std::uint32_t address, const std::string& value);
    [[nodiscard]] std::int32_t Call(std::uint32_t number, const std::array<std::uint32_t, 6>& args);
    [[nodiscard]] std::uint64_t ReadField(std::uint32_t address, std::size_t offset, std::size_t width);
};

}  // namespace ogplay::test
