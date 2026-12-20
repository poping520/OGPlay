#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "ogplay/memory/address.h"

namespace ogplay::memory {

enum class PageProtection : std::uint8_t {
    none = 0,
    read = 1U << 0U,
    write = 1U << 1U,
    execute = 1U << 2U,
};

enum class MapPlacement : std::uint8_t { lowest, highest };

[[nodiscard]] constexpr PageProtection operator|(const PageProtection left, const PageProtection right) noexcept {
    return static_cast<PageProtection>(static_cast<std::uint8_t>(left) | static_cast<std::uint8_t>(right));
}

enum class AccessType : std::uint8_t { read, write, execute };
enum class FaultReason : std::uint8_t { unmapped, permission_denied, misaligned };

// Diagnostic names for guest-fault reports; callers append the numeric value
// so historical numeric workflows keep matching.
[[nodiscard]] constexpr std::string_view ToString(const AccessType access) noexcept {
    switch (access) {
    case AccessType::read: return "read";
    case AccessType::write: return "write";
    case AccessType::execute: return "execute";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::string_view ToString(const FaultReason reason) noexcept {
    switch (reason) {
    case FaultReason::unmapped: return "unmapped";
    case FaultReason::permission_denied: return "permission_denied";
    case FaultReason::misaligned: return "misaligned";
    }
    return "unknown";
}

inline constexpr std::uint32_t kMemorySnapshotVersion = 1;
inline constexpr std::size_t kGuestPageBits = 12;
inline constexpr std::size_t kGuestPageCount = std::size_t{1} << (32U - kGuestPageBits);
using DirectMemoryPageTable = std::array<std::uint8_t*, kGuestPageCount>;

struct MemoryMappingInfo final {
    GuestRange range;
    PageProtection protection;
};

struct MemorySnapshotMapping final {
    GuestRange range;
    PageProtection protection;
    std::vector<std::byte> data;
};

struct MemorySnapshot final {
    std::uint32_t version{kMemorySnapshotVersion};
    std::uint64_t page_size{};
    std::vector<MemorySnapshotMapping> mappings;
};

class MemoryFault final : public std::runtime_error {
public:
    MemoryFault(GuestAddress address, AccessType access, FaultReason reason, std::uint64_t thread_id);

    [[nodiscard]] GuestAddress Address() const noexcept { return address_; }

    [[nodiscard]] AccessType Access() const noexcept { return access_; }

    [[nodiscard]] FaultReason Reason() const noexcept { return reason_; }

    [[nodiscard]] std::uint64_t ThreadId() const noexcept { return thread_id_; }

private:
    GuestAddress address_;
    AccessType access_;
    FaultReason reason_;
    std::uint64_t thread_id_;
};

class ValidatedGuestWrite final {
public:
    ValidatedGuestWrite() = default;

private:
    ValidatedGuestWrite(GuestAddress address, std::uint64_t size, std::uint64_t generation,
                        std::uint64_t thread_id) noexcept
        : address_(address), size_(size), generation_(generation), thread_id_(thread_id) {}

    GuestAddress address_{};
    std::uint64_t size_{};
    std::uint64_t generation_{};
    std::uint64_t thread_id_{};
    friend class AddressSpace;
};

struct MemoryStatistics final {
    std::array<std::uint64_t, 8> pages_by_protection{};
    std::uint64_t generation{};
};

// Destroy the handle to unsubscribe; waits for an in-flight callback.
// Callbacks run outside the mapping ledger lock and must not resubscribe.
using MappingChangeSubscription = std::shared_ptr<void>;
using MappingChangeHandler = std::function<void(GuestRange)>;

// Optional direct-memory consumers. Pause must drain active accesses before the
// ledger lock is acquired. Refresh runs after publication, before Resume, and
// once for the entire space on registration. Never reenter mapping operations.
class MappingBarrier {
public:
    virtual ~MappingBarrier() = default;
    virtual void Pause() noexcept = 0;
    virtual void Refresh(GuestRange range) noexcept = 0;
    virtual void Resume() noexcept = 0;
};

class ProtectedMappingError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Explicit owner capability. AddressSpace must outlive this handle and its maps.
class ProtectedMappingOwner final {
public:
    ProtectedMappingOwner() = default;

private:
    std::shared_ptr<void> lifetime_;
    const void* space_{};
    std::uint64_t id_{};
    friend class AddressSpace;
};

class AddressSpace final {
public:
    AddressSpace();
    ~AddressSpace();
    AddressSpace(AddressSpace&&) noexcept;
    AddressSpace& operator=(AddressSpace&&) noexcept;
    AddressSpace(const AddressSpace&) = delete;
    AddressSpace& operator=(const AddressSpace&) = delete;

    [[nodiscard]] std::uint64_t ReservedSize() const noexcept;
    [[nodiscard]] std::uint64_t PageSize() const noexcept;
    [[nodiscard]] std::uint64_t BackingPageSize() const noexcept;
    [[nodiscard]] MappingChangeSubscription RegisterMappingBarrier(MappingBarrier& barrier);
    [[nodiscard]] MappingChangeSubscription ObserveMappingChanges(MappingChangeHandler handler);
    // Placement policy only: no backing, mapping, generation or snapshot entry.
    // Broad first-fit searches skip windows; bounds contained by one window
    // may allocate within it. Explicit Map retains its normal overlap checks.
    void ReserveWindow(const GuestRange& range);
    [[nodiscard]] std::vector<GuestRange> ReservedWindows() const;
    [[nodiscard]] bool OverlapsReservedWindow(const GuestRange& range) const;
    void Map(const GuestRange& range, PageProtection protection);
    // Atomically replace guest pages (including holes) with zeroed anonymous
    // memory. Optional initial bytes are copied before final protection publishes;
    // the remaining bytes are zero. Outside pages and Map overlap checks survive.
    void ReplaceAnonymous(const GuestRange& range, PageProtection protection, std::span<const std::byte> initial = {});
    // Atomically first-fit and map inside bounds, searching from the given end;
    // PROT_NONE is occupied. Throws bad_alloc when no contiguous free range exists.
    [[nodiscard]] GuestAddress MapAnywhere(const GuestRange& bounds, std::uint64_t size, PageProtection protection,
                                           std::span<const std::byte> initial = {},
                                           MapPlacement placement = MapPlacement::lowest);
    // Atomically copy mapped source pages to a disjoint destination and unmap
    // source. With placement, choose a free range inside destination bounds;
    // otherwise replace destination (whose size must equal new_size).
    // Preserve source page protections; zero growth with growth_protection.
    // Validation/backing failure leaves bytes, permissions and generation intact.
    [[nodiscard]] GuestAddress RelocateAnonymous(const GuestRange& source, const GuestRange& destination,
                                                 std::uint64_t new_size, PageProtection growth_protection,
                                                 std::optional<MapPlacement> placement = std::nullopt);
    // Diagnostics run under the mapping lock and must not reenter AddressSpace.
    [[nodiscard]] ProtectedMappingOwner RegisterProtectedOwner(std::function<void(std::string_view)> diagnostic);
    [[nodiscard]] GuestAddress MapProtectedAnywhere(const ProtectedMappingOwner& owner, const GuestRange& bounds,
                                                    std::uint64_t size);
    void UnmapProtected(const ProtectedMappingOwner& owner, const GuestRange& range);
    // Trusted provider bootstrap only: validate ownership/RW once. Never publish
    // this address as a public span; owner keeps mapping/base stable until release.
    [[nodiscard]] std::byte* ResolveProtected(const ProtectedMappingOwner& owner, const GuestRange& range);
    void RejectProtectedMutation(const GuestRange& range, std::string_view operation) const;
    void Protect(const GuestRange& range, PageProtection protection);
    void Unmap(const GuestRange& range);
    // Zero mapped anonymous pages regardless of guest protection. Preserve backing
    // and mapping metadata; reject protected owner ranges before changing bytes.
    void DiscardAnonymous(const GuestRange& range, std::uint64_t thread_id = 0);
    void ValidateMapped(const GuestRange& range, std::uint64_t thread_id = 0) const;
    // Reads mapped pages whatever their guest protection, for file write-back.
    void ReadMapped(GuestAddress address, std::span<std::byte> destination) const;
    void WriteMapped(GuestAddress address, std::span<const std::byte> source);
    [[nodiscard]] std::uint64_t AccessiblePrefix(GuestAddress address, std::uint64_t maximum, AccessType access) const;
    void Validate(const GuestRange& range, AccessType access, std::uint64_t thread_id = 0) const;
    // Synchronous native access. Caller excludes unmap/protect/restore and keeps the
    // owning process (and any Java payload owner) alive until the native returns.
    [[nodiscard]] std::byte* ResolveNativeRange(const GuestRange& range, AccessType access);
    void Read(GuestAddress address, std::span<std::byte> destination, std::uint64_t thread_id = 0) const;
    void Fetch(GuestAddress address, std::span<std::byte> destination, std::uint64_t thread_id = 0) const;
    void Write(GuestAddress address, std::span<const std::byte> source, std::uint64_t thread_id = 0);
    [[nodiscard]] ValidatedGuestWrite PreflightWrite(const GuestRange& range, std::uint64_t thread_id = 0) const;
    void WritePrevalidated(const ValidatedGuestWrite& validation, std::span<const std::byte> source);
    [[nodiscard]] std::size_t BoundedCStringLength(GuestAddress address, std::size_t maximum_bytes,
                                                   std::uint64_t thread_id = 0) const;
    [[nodiscard]] std::size_t CStringLength(GuestAddress address, std::size_t maximum_bytes,
                                            std::uint64_t thread_id = 0) const;
    [[nodiscard]] std::uint8_t Read8(GuestAddress address, std::uint64_t thread_id = 0) const;
    [[nodiscard]] std::uint16_t Read16(GuestAddress address, std::uint64_t thread_id = 0) const;
    [[nodiscard]] std::uint32_t Read32(GuestAddress address, std::uint64_t thread_id = 0) const;
    [[nodiscard]] std::uint64_t Read64(GuestAddress address, std::uint64_t thread_id = 0) const;
    void Write8(GuestAddress address, std::uint8_t value, std::uint64_t thread_id = 0);
    void Write16(GuestAddress address, std::uint16_t value, std::uint64_t thread_id = 0);
    void Write32(GuestAddress address, std::uint32_t value, std::uint64_t thread_id = 0);
    void Write64(GuestAddress address, std::uint64_t value, std::uint64_t thread_id = 0);
    // Naturally aligned, little-endian, atomic against JIT direct stores.
    // A value comparison, not an ARM reservation or an ABA detector.
    [[nodiscard]] bool CompareExchange8(GuestAddress address, std::uint8_t expected, std::uint8_t value,
                                        std::uint64_t thread_id = 0);
    [[nodiscard]] bool CompareExchange16(GuestAddress address, std::uint16_t expected, std::uint16_t value,
                                         std::uint64_t thread_id = 0);
    [[nodiscard]] bool CompareExchange32(GuestAddress address, std::uint32_t expected, std::uint32_t value,
                                         std::uint64_t thread_id = 0);
    [[nodiscard]] bool CompareExchange64(GuestAddress address, std::uint64_t expected, std::uint64_t value,
                                         std::uint64_t thread_id = 0);
    [[nodiscard]] DirectMemoryPageTable* DirectPageTable() noexcept;
    // Read permission only. Never use these entries for stores or fetches.
    [[nodiscard]] DirectMemoryPageTable* DirectReadPageTable() noexcept;
    [[nodiscard]] std::optional<MemoryStatistics> TrySnapshot() const;
    // Metadata only, bounded by maximum_ranges; never copies guest contents.
    [[nodiscard]] std::vector<MemoryMappingInfo> DescribeMappings(std::size_t maximum_ranges = 65536) const;
    [[nodiscard]] std::vector<MemoryMappingInfo> DescribeMappings(const GuestRange& range,
                                                                  std::size_t maximum_ranges = 65536) const;
    [[nodiscard]] MemorySnapshot CaptureSnapshot() const;
    void RestoreSnapshot(const MemorySnapshot& snapshot);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::memory
