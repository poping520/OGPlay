#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/dexvm/interpreter.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <new>
#include <stdexcept>

namespace ogplay::runtime::dexvm {
namespace {
constexpr int kSmallestBlockShift = 12;

[[nodiscard]] std::size_t BlockClass(const std::uint32_t size) noexcept {
    const auto width = std::bit_width(std::max(size, 1U << kSmallestBlockShift) - 1U);
    return static_cast<std::size_t>(width - kSmallestBlockShift);
}

[[nodiscard]] std::uint32_t BlockBytes(const std::size_t block_class) noexcept {
    return 1U << (kSmallestBlockShift + block_class);
}
}  // namespace

TemporaryGuestMemory::~TemporaryGuestMemory() {
    if (owner_) owner_->ReleaseBlock(address_, size_);
}

void GuestMemoryRuntime::SetAccess(GuestMemoryAccess access) {
    TrimBlocks();
    access_ = std::move(access);
}

std::byte* GuestMemoryRuntime::Resolve(memory::GuestAddress address, std::uint32_t size, bool write) const {
    if (!access_.resolve) throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "guest memory is unavailable"};
    return access_.resolve(address, size, write);
}

memory::GuestAddress GuestMemoryRuntime::AcquireBlock(const std::uint32_t size) {
    const auto block_class = BlockClass(size);
    const bool cacheable = block_class < kBlockClasses;
    const auto bytes = cacheable ? BlockBytes(block_class) : size;
    if (cacheable) {
        std::scoped_lock lock(blocks_mutex_);
        if (auto& free = blocks_[block_class]; !free.empty()) {
            const auto address = free.back();
            free.pop_back();
            cached_bytes_ -= bytes;
            return address;
        }
    }
    try {
        return access_.allocate(bytes);
    } catch (const std::bad_alloc&) {
        // Idle blocks share the arena with large requests.
        TrimBlocks();
        return access_.allocate(bytes);
    }
}

void GuestMemoryRuntime::ReleaseBlock(const memory::GuestAddress address, const std::uint32_t size) noexcept {
    const auto block_class = BlockClass(size);
    const bool cacheable = block_class < kBlockClasses;
    const auto bytes = cacheable ? BlockBytes(block_class) : size;
    try {
        if (cacheable) {
            std::scoped_lock lock(blocks_mutex_);
            if (cached_bytes_ + bytes <= kCachedBytes) {
                blocks_[block_class].push_back(address);
                cached_bytes_ += bytes;
                return;
            }
        }
        access_.release(address, bytes);
    } catch (const std::exception&) {
    }
}

void GuestMemoryRuntime::TrimBlocks() noexcept {
    std::scoped_lock lock(blocks_mutex_);
    for (std::size_t block_class = 0; block_class < kBlockClasses; ++block_class) {
        for (const auto address : blocks_[block_class]) {
            try {
                access_.release(address, BlockBytes(block_class));
            } catch (const std::exception&) {
            }
        }
        blocks_[block_class].clear();
    }
    cached_bytes_ = 0;
}

TemporaryGuestMemory GuestMemoryRuntime::Borrow(const std::span<const std::byte> bytes) {
    if (bytes.empty()) return {nullptr, memory::GuestAddress{}, 0U};
    if (!access_.allocate || !access_.release || !access_.write)
        throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "temporary guest memory is unavailable"};
    if (bytes.size() > std::numeric_limits<std::uint32_t>::max()) throw std::bad_alloc{};
    const auto size = static_cast<std::uint32_t>(bytes.size());
    TemporaryGuestMemory lease{this, AcquireBlock(size), size};
    access_.write(lease.Address(), bytes);
    return lease;
}

std::uint32_t GuestMemoryRuntime::WithTemporaryGuestMemory(const std::span<const std::byte> bytes, const bool copy_back,
                                                           const GuestMemoryOperation& operation,
                                                           std::vector<std::byte>* const copied_back) {
    if (!operation) {
        throw std::invalid_argument("NIO guest memory operation is absent");
    }
    if (bytes.empty()) {
        if (copied_back != nullptr) copied_back->clear();
        return operation(memory::GuestAddress{});
    }
    if (copy_back && !access_.read)
        throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "temporary guest memory is unavailable"};
    const auto lease = Borrow(bytes);
    const auto result = operation(lease.Address());
    if (copy_back) {
        std::vector<std::byte> output(bytes.size());
        access_.read(lease.Address(), output);
        if (copied_back != nullptr) *copied_back = std::move(output);
    }
    return result;
}

}  // namespace ogplay::runtime::dexvm
