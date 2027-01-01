#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <vector>
#include <utility>
#include "ogplay/memory/address.h"

namespace ogplay::runtime::dexvm {
struct GuestMemoryAccess final {
    std::function<memory::GuestAddress(std::uint32_t)> allocate;
    std::function<void(memory::GuestAddress, std::uint32_t)> release;
    std::function<bool(memory::GuestAddress, std::uint32_t)> validate;
    std::function<void(memory::GuestAddress, std::span<std::byte>)> read;
    std::function<void(memory::GuestAddress, std::span<const std::byte>)> write;
    // Synchronous native access only; caller owns reachability and mapping lifetime.
    std::function<std::byte*(memory::GuestAddress, std::uint32_t, bool)> resolve;
};

class GuestMemoryRuntime;

// Call-scoped guest storage. Only [Address, Address + borrowed size) is defined:
// the rest of a reused block keeps old bytes and stays mapped after the lease ends.
class TemporaryGuestMemory final {
public:
    TemporaryGuestMemory(TemporaryGuestMemory&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)), address_(other.address_), size_(other.size_) {}

    TemporaryGuestMemory& operator=(TemporaryGuestMemory&&) = delete;
    ~TemporaryGuestMemory();

    [[nodiscard]] memory::GuestAddress Address() const noexcept { return address_; }

private:
    friend class GuestMemoryRuntime;

    TemporaryGuestMemory(GuestMemoryRuntime* owner, memory::GuestAddress address, std::uint32_t size) noexcept
        : owner_(owner), address_(address), size_(size) {}

    GuestMemoryRuntime* owner_;
    memory::GuestAddress address_;
    std::uint32_t size_;
};

class GuestMemoryRuntime final {
public:
    using GuestMemoryOperation = std::function<std::uint32_t(memory::GuestAddress)>;

    void SetAccess(GuestMemoryAccess access);

    [[nodiscard]] std::byte* Resolve(memory::GuestAddress address, std::uint32_t size, bool write) const;
    // Copies bytes into guest storage for the lifetime of the lease; empty input is a null address.
    [[nodiscard]] TemporaryGuestMemory Borrow(std::span<const std::byte> bytes);
    [[nodiscard]] std::uint32_t WithTemporaryGuestMemory(std::span<const std::byte> bytes, bool copy_back,
                                                         const GuestMemoryOperation& operation,
                                                         std::vector<std::byte>* copied_back = nullptr);

private:
    friend class TemporaryGuestMemory;

    // Small blocks stay mapped between calls: mapping and unmapping a page costs
    // system calls and a JIT invalidation each time. Classes are powers of two.
    static constexpr std::uint32_t kSmallestBlock = 4096;
    static constexpr std::size_t kBlockClasses = 9;  // 4 KiB to 1 MiB
    static constexpr std::uint64_t kCachedBytes = 4U * 1024U * 1024U;

    [[nodiscard]] memory::GuestAddress AcquireBlock(std::uint32_t size);
    void ReleaseBlock(memory::GuestAddress address, std::uint32_t size) noexcept;
    void TrimBlocks() noexcept;

    GuestMemoryAccess access_;
    std::mutex blocks_mutex_;
    std::array<std::vector<memory::GuestAddress>, kBlockClasses> blocks_;
    std::uint64_t cached_bytes_{};
};
}  // namespace ogplay::runtime::dexvm
