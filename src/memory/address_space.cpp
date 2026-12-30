#include "ogplay/memory/address_space.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <map>
#include <type_traits>
#include <utility>
#include <vector>

#include "ogplay/hal/virtual_memory.h"

namespace ogplay::memory {
namespace {

inline constexpr std::uint64_t kGuestPageSize = std::uint64_t{1} << kGuestPageBits;
// Replacing small spans would fragment the host VM map (notably on macOS).
inline constexpr std::uint64_t kMinimumZeroResetSize = 64U * 1024U;

[[nodiscard]] bool HasProtection(const PageProtection value, const PageProtection flag) noexcept {
    return (static_cast<std::uint8_t>(value) & static_cast<std::uint8_t>(flag)) != 0;
}

void ValidateProtection(const PageProtection protection) {
    if ((static_cast<std::uint8_t>(protection) & ~7U) != 0) {
        throw std::invalid_argument("invalid guest page protection");
    }
    if (HasProtection(protection, PageProtection::write) && !HasProtection(protection, PageProtection::read)) {
        throw std::invalid_argument("writable guest pages must also be readable");
    }
}

[[nodiscard]] bool Allows(const PageProtection protection, const AccessType access) {
    switch (access) {
    case AccessType::read: return HasProtection(protection, PageProtection::read);
    case AccessType::write: return HasProtection(protection, PageProtection::write);
    case AccessType::execute: return HasProtection(protection, PageProtection::execute);
    }
    return false;
}

}  // namespace

MemoryFault::MemoryFault(const GuestAddress address, const AccessType access, const FaultReason reason,
                         const std::uint64_t thread_id)
    : std::runtime_error(reason == FaultReason::unmapped ? "guest memory is unmapped"
                                                         : "guest memory permission denied"),
      address_(address), access_(access), reason_(reason), thread_id_(thread_id) {}

class AddressSpace::Impl final {
public:
    struct Barriers final {
        std::mutex mutex;
        std::vector<MappingBarrier*> consumers;
    };

    std::shared_ptr<Barriers> barriers = std::make_shared<Barriers>();

    MappingChangeSubscription RegisterMappingBarrier(MappingBarrier& barrier) {
        auto token = std::shared_ptr<void>(&barrier, [registry = barriers](void* value) {
            std::scoped_lock lock(registry->mutex);
            std::erase(registry->consumers, value);
        });
        std::scoped_lock lock(barriers->mutex);
        barriers->consumers.push_back(&barrier);
        barrier.Refresh({GuestAddress{}, kGuestAddressSpaceSize});
        return token;
    }

    // Writers serialize with registration and retirement. A CPU in a checked
    // access can still leave: no ledger lock is held while waiting for readers.
    class Mutation final {
    public:
        explicit Mutation(Impl& owner) : registry_(*owner.barriers), lock_(registry_.mutex) {
            for (auto* consumer : registry_.consumers)
                consumer->Pause();
        }

        ~Mutation() {
            for (auto* consumer : registry_.consumers)
                consumer->Resume();
        }

    private:
        Barriers& registry_;
        std::unique_lock<std::mutex> lock_;
    };

    void RefreshMappings(GuestRange range) noexcept {
        for (auto* consumer : barriers->consumers)
            consumer->Refresh(range);
    }

    struct MappingObservers final {
        std::mutex mutex;
        std::map<std::uint64_t, MappingChangeHandler> handlers;
        std::uint64_t next_id{};
    };

    MappingChangeSubscription ObserveMappingChanges(MappingChangeHandler handler) {
        if (!handler) throw std::invalid_argument("mapping change handler is empty");
        const auto observers = mapping_observers_;
        std::uint64_t id;
        {
            std::scoped_lock lock(observers->mutex);
            id = ++observers->next_id;
        }
        auto token = std::shared_ptr<void>(new std::uint64_t{id},
                                           [weak = std::weak_ptr<MappingObservers>(observers), id](void* value) {
                                               delete static_cast<std::uint64_t*>(value);
                                               if (const auto registry = weak.lock()) {
                                                   std::scoped_lock registry_lock(registry->mutex);
                                                   registry->handlers.erase(id);
                                               }
                                           });
        {
            std::scoped_lock lock(observers->mutex);
            observers->handlers.emplace(id, std::move(handler));
        }
        return token;
    }

    void PublishMappingChange(GuestRange range) {
        RefreshMappings(range);
        // Serialize retirement with callbacks, without holding the ledger lock.
        std::scoped_lock lock(mapping_observers_->mutex);
        for (const auto& [id, handler] : mapping_observers_->handlers) {
            static_cast<void>(id);
            handler(range);
        }
    }

    Impl() : reservation_(hal::ReserveVirtualMemory(kGuestAddressSpaceSize)) {
        host_page_size_ = reservation_->PageSize();
        if (host_page_size_ < kGuestPageSize || host_page_size_ % kGuestPageSize != 0) {
            throw std::runtime_error("host page size cannot back 4096-byte guest pages");
        }
        page_size_ = kGuestPageSize;
        pages_.resize(static_cast<std::size_t>(kGuestAddressSpaceSize / page_size_), PageProtection::none);
        mapped_.resize(pages_.size(), false);
        mapped_blocks_.resize(pages_.size() / kMappedBlockPages, 0);
        host_committed_.resize(static_cast<std::size_t>(kGuestAddressSpaceSize / host_page_size_), false);
        // Large calloc allocations retain demand-zero backing until entries
        // are used. All supported hosts represent null pointers as zero bits.
        direct_page_table_.reset(static_cast<DirectMemoryPageTable*>(std::calloc(1, sizeof(DirectMemoryPageTable))));
        direct_read_page_table_.reset(
            static_cast<DirectMemoryPageTable*>(std::calloc(1, sizeof(DirectMemoryPageTable))));
        if (!direct_page_table_ || !direct_read_page_table_) throw std::bad_alloc{};
    }

    [[nodiscard]] std::uint64_t ReservedSize() const noexcept { return reservation_->Size(); }

    [[nodiscard]] std::uint64_t PageSize() const noexcept { return page_size_; }

    [[nodiscard]] std::uint64_t BackingPageSize() const noexcept { return host_page_size_; }

    std::optional<MemoryStatistics> TrySnapshot() const {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return std::nullopt;
        MemoryStatistics result;
        result.generation = mapping_generation_;
        for (std::size_t i = 0; i < pages_.size(); ++i)
            if (mapped_[i]) ++result.pages_by_protection[static_cast<std::size_t>(pages_[i])];
        return result;
    }

    void ReserveWindow(const GuestRange& range) {
        ValidatePageRange(range);
        std::scoped_lock lock(mutex_);
        for (const auto& window : reserved_windows_)
            if (window.Overlaps(range)) throw std::invalid_argument("guest reserved windows overlap");
        reserved_windows_.push_back(range);
        std::ranges::sort(reserved_windows_, {}, [](const GuestRange& window) { return window.Start().Value(); });
    }

    std::vector<GuestRange> ReservedWindows() const {
        std::scoped_lock lock(mutex_);
        return reserved_windows_;
    }

    bool OverlapsReservedWindow(const GuestRange& range) const {
        std::scoped_lock lock(mutex_);
        return std::ranges::any_of(reserved_windows_, [&](const GuestRange& window) { return window.Overlaps(range); });
    }

    void Map(const GuestRange& range, const PageProtection protection) {
        ValidateProtection(protection);
        ValidatePageRange(range);
        if (range.Overlaps(LowAddressGuard())) {
            throw std::invalid_argument("low guest address guard cannot be mapped");
        }
        std::scoped_lock lock(mutex_);
        MapLocked(range, protection);
    }

    void ReplaceAnonymous(const GuestRange& range, const PageProtection protection,
                          const std::span<const std::byte> initial) {
        if (initial.size() > range.Size()) throw std::invalid_argument("mapping initializer exceeds range");
        ValidateProtection(protection);
        ValidatePageRange(range);
        if (range.Overlaps(LowAddressGuard())) {
            throw std::invalid_argument("low guest address guard cannot be mapped");
        }
        std::scoped_lock lock(mutex_);
        RejectProtectedLocked(range, "replace");
        ReplaceAnonymousLocked(range, protection, initial);
    }

    GuestAddress MapAnywhere(const GuestRange& bounds, const std::uint64_t size, const PageProtection protection,
                             const std::span<const std::byte> initial, const MapPlacement placement) {
        if (initial.size() > size) throw std::invalid_argument("mapping initializer exceeds range");
        ValidateProtection(protection);
        ValidatePageRange(bounds);
        if (size == 0 || size % page_size_ != 0) {
            throw std::invalid_argument("unaligned or zero mapping size");
        }
        if (size > bounds.Size()) throw std::bad_alloc();
        std::scoped_lock lock(mutex_);
        const auto address =
            placement == MapPlacement::highest ? FindHighestFreeLocked(bounds, size) : FindFreeLocked(bounds, size);
        ReplaceAnonymousLocked({address, size}, protection, initial);
        return address;
    }

    GuestAddress RelocateAnonymous(const GuestRange& source, const GuestRange& destination,
                                   const std::uint64_t new_size, const PageProtection growth_protection,
                                   const std::optional<MapPlacement> placement) {
        ValidatePageRange(source);
        ValidatePageRange(destination);
        ValidateProtection(growth_protection);
        if (new_size == 0 || new_size % page_size_ != 0 || (!placement && new_size != destination.Size()))
            throw std::invalid_argument("invalid relocation size");
        std::scoped_lock lock(mutex_);
        RejectProtectedLocked(source, "mremap");
        const auto [source_first, source_last] = PageIndexes(source);
        RequireMapped(source, source_first, source_last, AccessType::read, 0);
        if (new_size > destination.Size()) throw std::bad_alloc();
        const auto address = !placement                            ? destination.Start()
                             : *placement == MapPlacement::highest ? FindHighestFreeLocked(destination, new_size)
                                                                   : FindFreeLocked(destination, new_size);
        const GuestRange target{address, new_size};
        if (target.Overlaps(source) || target.Overlaps(LowAddressGuard()))
            throw std::invalid_argument("invalid relocation destination");
        RejectProtectedLocked(target, "mremap");
        const auto [first, last] = PageIndexes(target);
        // No fallible operation follows backing preparation. Source and target
        // may share a host page, so touch only their exact guest byte ranges.
        EnsureHostBacking(target);
        const auto copied = std::min(source.Size(), new_size);
        std::memcpy(reservation_->Base() + address.Value(), reservation_->Base() + source.Start().Value(),
                    static_cast<std::size_t>(copied));
        std::memset(reservation_->Base() + address.Value() + copied, 0, static_cast<std::size_t>(new_size - copied));
        const auto copied_pages = static_cast<PageIterator>(copied / page_size_);
        std::copy_n(pages_.begin() + source_first, copied_pages, pages_.begin() + first);
        std::fill(pages_.begin() + first + copied_pages, pages_.begin() + last, growth_protection);
        SetMappedLocked(first, last, true);
        std::memset(reservation_->Base() + source.Start().Value(), 0, static_cast<std::size_t>(source.Size()));
        std::fill(pages_.begin() + source_first, pages_.begin() + source_last, PageProtection::none);
        SetMappedLocked(source_first, source_last, false);
        UpdateDirectPages(first, last);
        UpdateDirectPages(source_first, source_last);
        ++mapping_generation_;
        // Host backing reclamation is optional after the guest transaction has
        // committed. A host decommit failure must not report a failed relocation.
        try {
            ReleaseUnusedHostBacking(source);
        } catch (const std::exception&) {
        }
        return address;
    }

    GuestAddress FindHighestFreeLocked(const GuestRange& bounds, const std::uint64_t size) const {
        const auto [first, last] = PageIndexes(bounds);
        const auto needed = size / page_size_;
        std::uint64_t run{};
        auto window = reserved_windows_.rbegin();
        for (auto page = last; page > first;) {
            --page;
            if (page % kMappedBlockPages == kMappedBlockPages - 1 && BlockMappedLocked(page)) {
                page = std::max(page - (kMappedBlockPages - 1), first);
                run = 0;
                continue;
            }
            while (window != reserved_windows_.rend() &&
                   (page < PageIndexes(*window).first || window->Contains(bounds)))
                ++window;
            if (window != reserved_windows_.rend() && page < PageIndexes(*window).second) {
                page = std::max(PageIndexes(*window).first, first);
                run = 0;
            } else if (mapped_[static_cast<std::size_t>(page)] ||
                       static_cast<std::uint64_t>(page) * page_size_ < kGuestLowGuardSize) {
                run = 0;
            } else if (++run == needed) {
                return GuestAddress{static_cast<std::uint32_t>(static_cast<std::uint64_t>(page) * page_size_)};
            }
        }
        throw std::bad_alloc();
    }

    GuestAddress FindFreeLocked(const GuestRange& bounds, const std::uint64_t size,
                                const std::uint64_t alignment = kGuestPageSize) const {
        if (size == 0 || size % page_size_ != 0 || size > bounds.Size()) throw std::bad_alloc();
        const auto [first, last] = PageIndexes(bounds);
        const auto needed = size / page_size_;
        std::uint64_t run{};
        // Windows are sorted and disjoint, so one cursor keeps the per-page scan
        // down to a single comparison against the next excluded start.
        auto window = reserved_windows_.begin();
        auto excluded_begin = last;
        auto excluded_end = last;
        const auto next_window = [&] {
            excluded_begin = last;
            for (; window != reserved_windows_.end(); ++window) {
                const auto [begin, end] = PageIndexes(*window);
                if (end <= first || window->Contains(bounds)) continue;
                excluded_begin = begin;
                excluded_end = end;
                ++window;
                return;
            }
        };
        next_window();
        for (auto page = first; page < last; ++page) {
            if (page >= excluded_begin) {
                page = excluded_end - 1;
                run = 0;
                next_window();
                continue;
            }
            // Landing past an excluded start is fine: the check above then
            // resumes at that window's end.
            if (page % kMappedBlockPages == 0 && BlockMappedLocked(page)) {
                page += kMappedBlockPages - 1;
                run = 0;
                continue;
            }
            if (mapped_[static_cast<std::size_t>(page)] ||
                static_cast<std::uint64_t>(page) * page_size_ < kGuestLowGuardSize)
                run = 0;
            else {
                if (run == 0 && static_cast<std::uint64_t>(page) * page_size_ % alignment != 0) continue;
                if (++run == needed)
                    return GuestAddress{
                        static_cast<std::uint32_t>((static_cast<std::uint64_t>(page) + 1U - needed) * page_size_)};
            }
        }
        throw std::bad_alloc();
    }

    std::uint64_t RegisterOwner(std::function<void(std::string_view)> diagnostic) {
        if (!diagnostic) throw std::invalid_argument("protected owner needs diagnostics");
        std::scoped_lock lock(mutex_);
        const auto id = ++next_owner_;
        owners_.emplace(id, std::move(diagnostic));
        return id;
    }

    void UnregisterOwner(std::uint64_t id) {
        std::scoped_lock lock(mutex_);
        owners_.erase(id);
    }

    void RejectProtectedLocked(const GuestRange& range, std::string_view operation) const {
        for (const auto& [address, entry] : protected_) {
            static_cast<void>(address);
            if (range.Overlaps(entry.range)) {
                owners_.at(entry.owner)(operation);
                throw ProtectedMappingError("protected guest mapping cannot be modified");
            }
        }
    }

    void RejectRestoreLocked() const {
        if (owners_.empty()) return;
        for (const auto& [id, diagnostic] : owners_) {
            static_cast<void>(id);
            diagnostic("restore");
        }
        throw ProtectedMappingError("memory restore forbidden while protected provider is active");
    }

    void RejectProtectedMutation(const GuestRange& range, std::string_view operation) const {
        std::scoped_lock lock(mutex_);
        RejectProtectedLocked(range, operation);
    }

    GuestAddress MapProtectedAnywhere(std::uint64_t owner, const GuestRange& bounds, std::uint64_t size) {
        ValidatePageRange(bounds);
        std::scoped_lock lock(mutex_);
        if (!owners_.contains(owner)) throw std::invalid_argument("inactive protected owner");
        const auto address = FindFreeLocked(bounds, size, host_page_size_);
        protected_.emplace(address.Value(), ProtectedEntry{owner, {address, size}});
        try {
            MapLocked({address, size}, PageProtection::read | PageProtection::write);
        } catch (...) {
            protected_.erase(address.Value());
            throw;
        }
        return address;
    }

    void UnmapProtected(std::uint64_t owner, const GuestRange& range) {
        std::scoped_lock lock(mutex_);
        auto it = protected_.find(range.Start().Value());
        if (it == protected_.end() || it->second.owner != owner || it->second.range.Size() != range.Size())
            throw std::invalid_argument("protected unmap ownership mismatch");
        UnmapLocked(range);
        protected_.erase(it);
    }

    std::byte* ResolveProtected(std::uint64_t owner, const GuestRange& range) {
        std::scoped_lock lock(mutex_);
        auto it = protected_.upper_bound(range.Start().Value());
        if (it == protected_.begin()) throw std::invalid_argument("unowned payload range");
        --it;
        if (it->second.owner != owner || range.EndExclusive() > it->second.range.EndExclusive())
            throw std::invalid_argument("payload crosses protected block");
        ValidateLocked(range, AccessType::write, 0);
        return reservation_->Base() + range.Start().Value();
    }

    void MapLocked(const GuestRange& range, const PageProtection protection) {
        const auto [first, last] = PageIndexes(range);
        if (std::any_of(mapped_.begin() + first, mapped_.begin() + last, [](const bool mapped) { return mapped; })) {
            throw std::logic_error("guest memory range overlaps an existing mapping");
        }
        ReplaceAnonymousLocked(range, protection);
    }

    void ReplaceAnonymousLocked(const GuestRange& range, const PageProtection protection,
                                const std::span<const std::byte> initial = {}) {
        const auto [first, last] = PageIndexes(range);
        // Record previously committed host spans before preparing backing. A
        // new host page is already zero; a reused one may contain unmapped bytes
        // or share backing with a neighboring guest mapping on 16 KiB hosts.
        std::vector<GuestRange> reused;
        const auto [first_host, last_host] = HostPageIndexes(range);
        auto host = first_host;
        while (host < last_host) {
            if (!host_committed_[host]) {
                ++host;
                continue;
            }
            auto end_host = host + 1;
            while (end_host < last_host && host_committed_[end_host])
                ++end_host;
            const auto begin = std::max<std::uint64_t>(range.Start().Value(), host * host_page_size_);
            const auto end = std::min(range.EndExclusive(), end_host * host_page_size_);
            reused.emplace_back(GuestAddress{static_cast<std::uint32_t>(begin)}, end - begin);
            host = end_host;
        }
        // Prepare every missing host page before touching existing guest bytes
        // or metadata, preserving replacement atomicity to checked readers.
        EnsureHostBacking(range);
        for (const auto& clear : reused) {
            std::memset(reservation_->Base() + clear.Start().Value(), 0, static_cast<std::size_t>(clear.Size()));
        }
        if (!initial.empty()) std::memcpy(reservation_->Base() + range.Start().Value(), initial.data(), initial.size());
        std::fill(pages_.begin() + first, pages_.begin() + last, protection);
        SetMappedLocked(first, last, true);
        UpdateDirectPages(first, last);
        ++mapping_generation_;
    }

    void Protect(const GuestRange& range, const PageProtection protection) {
        ValidateProtection(protection);
        ValidatePageRange(range);
        std::scoped_lock lock(mutex_);
        RejectProtectedLocked(range, "mprotect");
        const auto [first, last] = PageIndexes(range);
        RequireMapped(range, first, last, AccessType::read, 0);
        std::fill(pages_.begin() + first, pages_.begin() + last, protection);
        UpdateDirectPages(first, last);
        ++mapping_generation_;
    }

    void Unmap(const GuestRange& range) {
        ValidatePageRange(range);
        std::scoped_lock lock(mutex_);
        RejectProtectedLocked(range, "munmap");
        UnmapLocked(range);
    }

    void UnmapLocked(const GuestRange& range) {
        const auto [first, last] = PageIndexes(range);
        RequireMapped(range, first, last, AccessType::read, 0);
        // Unmapped bytes are inaccessible to checked/native resolution and are
        // cleared on reuse if neighboring guest pages keep the host page alive.
        std::fill(pages_.begin() + first, pages_.begin() + last, PageProtection::none);
        SetMappedLocked(first, last, false);
        UpdateDirectPages(first, last);
        ReleaseUnusedHostBacking(range);
        ++mapping_generation_;
    }

    std::uint64_t AccessiblePrefix(GuestAddress address, std::uint64_t maximum, AccessType access) const {
        const std::scoped_lock lock(mutex_);
        const std::uint64_t start = address.Value();
        const auto end = start + std::min(maximum, kGuestAddressSpaceSize - start);
        auto cursor = start;
        while (cursor < end) {
            const auto page = static_cast<std::size_t>(cursor / page_size_);
            if (!mapped_[page] || !Allows(pages_[page], access)) break;
            cursor = std::min(end, (page + 1) * page_size_);
        }
        return cursor - start;
    }

    void Validate(const GuestRange& range, const AccessType access, const std::uint64_t thread_id) const {
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, access, thread_id);
    }

    void DiscardAnonymous(const GuestRange& range, const std::uint64_t thread_id) {
        ValidatePageRange(range);
        std::scoped_lock lock(mutex_);
        RejectProtectedLocked(range, "madvise");
        ValidateMappedLocked(range, thread_id);
        const auto begin = std::uint64_t{range.Start().Value()};
        const auto end = range.EndExclusive();
        const auto full_begin = (begin + host_page_size_ - 1U) / host_page_size_ * host_page_size_;
        const auto full_end = end / host_page_size_ * host_page_size_;
        if (full_end > full_begin && full_end - full_begin >= kMinimumZeroResetSize) {
            // No PROT_NONE interval: JIT threads may still access the stable
            // direct-page-table addresses while the OS replaces these pages.
            reservation_->ResetToZero(full_begin, full_end - full_begin);
            std::memset(reservation_->Base() + begin, 0, static_cast<std::size_t>(full_begin - begin));
            std::memset(reservation_->Base() + full_end, 0, static_cast<std::size_t>(end - full_end));
            return;
        }
        std::memset(reservation_->Base() + range.Start().Value(), 0, static_cast<std::size_t>(range.Size()));
    }

    void ValidateMapped(const GuestRange& range, const std::uint64_t thread_id) const {
        std::scoped_lock lock(mutex_);
        ValidateMappedLocked(range, thread_id);
    }

    void ValidateMappedLocked(const GuestRange& range, const std::uint64_t thread_id) const {
        const auto first = range.Start().Value() / page_size_;
        const auto last = (range.EndExclusive() - 1U) / page_size_;
        for (auto page = first; page <= last; ++page) {
            if (mapped_[static_cast<std::size_t>(page)]) continue;
            const auto fault_address =
                std::max<std::uint64_t>(range.Start().Value(), static_cast<std::uint64_t>(page) * page_size_);
            throw MemoryFault(GuestAddress{static_cast<std::uint32_t>(fault_address)}, AccessType::read,
                              FaultReason::unmapped, thread_id);
        }
    }

    void ReadMapped(const GuestAddress address, const std::span<std::byte> destination) const {
        if (destination.empty()) return;
        const GuestRange range(address, destination.size());
        std::scoped_lock lock(mutex_);
        ValidateMappedLocked(range, 0);
        std::memcpy(destination.data(), reservation_->Base() + address.Value(), destination.size());
    }

    void WriteMapped(const GuestAddress address, const std::span<const std::byte> source) {
        if (source.empty()) return;
        const GuestRange range(address, source.size());
        {
            std::scoped_lock lock(mutex_);
            ValidateMappedLocked(range, 0);
            std::memcpy(reservation_->Base() + address.Value(), source.data(), source.size());
            ++mapping_generation_;
        }
        PublishMappingChange(range);
    }

    std::byte* ResolveNativeRange(const GuestRange& range, AccessType access) {
        std::scoped_lock lock(mutex_);
        if (range.Size() != 0) ValidateLocked(range, access, 0);
        return reservation_->Base() + range.Start().Value();
    }

    void Read(const GuestAddress address, const std::span<std::byte> destination, const std::uint64_t thread_id) const {
        if (destination.empty()) return;
        const GuestRange range(address, destination.size());
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::read, thread_id);
        std::memcpy(destination.data(), reservation_->Base() + address.Value(), destination.size());
    }

    void Fetch(const GuestAddress address, const std::span<std::byte> destination,
               const std::uint64_t thread_id) const {
        if (destination.empty()) return;
        const GuestRange range(address, destination.size());
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::execute, thread_id);
        std::memcpy(destination.data(), reservation_->Base() + address.Value(), destination.size());
    }

    void Write(const GuestAddress address, const std::span<const std::byte> source, const std::uint64_t thread_id) {
        if (source.empty()) return;
        const GuestRange range(address, source.size());
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::write, thread_id);
        std::memcpy(reservation_->Base() + address.Value(), source.data(), source.size());
    }

    [[nodiscard]] std::uint64_t PreflightWrite(const GuestRange& range, const std::uint64_t thread_id) const {
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::write, thread_id);
        return mapping_generation_;
    }

    void WritePrevalidated(const GuestAddress address, const std::span<const std::byte> source,
                           const std::uint64_t expected_generation, const std::uint64_t thread_id) {
        if (source.empty()) return;
        const GuestRange range(address, source.size());
        std::scoped_lock lock(mutex_);
        if (mapping_generation_ != expected_generation) {
            ValidateLocked(range, AccessType::write, thread_id);
        }
        std::memcpy(reservation_->Base() + address.Value(), source.data(), source.size());
    }

    [[nodiscard]] std::size_t BoundedCStringLength(const GuestAddress address, const std::size_t maximum_bytes,
                                                   const std::uint64_t thread_id) const {
        std::scoped_lock lock(mutex_);
        std::size_t scanned{};
        while (scanned < maximum_bytes) {
            const auto current = address.Add(scanned);
            const auto page_offset = current.Value() % page_size_;
            const auto page_remaining = static_cast<std::size_t>(page_size_ - page_offset);
            const auto chunk = std::min(maximum_bytes - scanned, page_remaining);
            ValidateLocked(GuestRange(current, chunk), AccessType::read, thread_id);
            const auto* begin = reservation_->Base() + current.Value();
            const auto* terminator = static_cast<const std::byte*>(std::memchr(begin, 0, chunk));
            if (terminator != nullptr) {
                return scanned + static_cast<std::size_t>(terminator - begin);
            }
            scanned += chunk;
        }
        return scanned;
    }

    template <typename UInt>
    [[nodiscard]] UInt ReadScalar(const GuestAddress address, const std::uint64_t thread_id) const {
        static_assert(std::is_unsigned_v<UInt>);
        const GuestRange range(address, sizeof(UInt));
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::read, thread_id);
        UInt value{};
        std::memcpy(&value, reservation_->Base() + address.Value(), sizeof(value));
        if constexpr (std::endian::native == std::endian::big) {
            UInt reversed{};
            for (std::size_t index = 0; index < sizeof(UInt); ++index) {
                reversed |= ((value >> (index * 8U)) & static_cast<UInt>(0xffU)) << ((sizeof(UInt) - index - 1U) * 8U);
            }
            return reversed;
        }
        return value;
    }

    template <typename UInt>
    void WriteScalar(const GuestAddress address, UInt value, const std::uint64_t thread_id) {
        static_assert(std::is_unsigned_v<UInt>);
        const GuestRange range(address, sizeof(UInt));
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::write, thread_id);
        if constexpr (std::endian::native == std::endian::big) {
            UInt reversed{};
            for (std::size_t index = 0; index < sizeof(UInt); ++index) {
                reversed |= ((value >> (index * 8U)) & static_cast<UInt>(0xffU)) << ((sizeof(UInt) - index - 1U) * 8U);
            }
            value = reversed;
        }
        auto* target = reservation_->Base() + address.Value();
        // A CPU may concurrently fetch a patched instruction through its cached execute page.
        if constexpr (sizeof(UInt) == 2 || sizeof(UInt) == 4) {
            if (address.Value() % sizeof(UInt) == 0 &&
                Allows(pages_[address.Value() / page_size_], AccessType::execute)) {
                std::atomic_ref(*reinterpret_cast<UInt*>(target)).store(value, std::memory_order_relaxed);
                return;
            }
        }
        std::memcpy(target, &value, sizeof(value));
    }

    template <typename UInt>
    [[nodiscard]] bool CompareExchange(const GuestAddress address, UInt expected, UInt value,
                                       const std::uint64_t thread_id) {
        // A locking atomic implementation would not synchronize with generated
        // machine-code stores. Require a real host atomic instruction.
        static_assert(std::atomic_ref<UInt>::is_always_lock_free);
        static_assert(std::atomic_ref<UInt>::required_alignment <= sizeof(UInt));
        const GuestRange range(address, sizeof(UInt));
        std::scoped_lock lock(mutex_);
        ValidateLocked(range, AccessType::read, thread_id);
        ValidateLocked(range, AccessType::write, thread_id);
        if (address.Value() % sizeof(UInt) != 0) {
            throw MemoryFault(address, AccessType::write, FaultReason::misaligned, thread_id);
        }
        if constexpr (std::endian::native == std::endian::big) {
            const auto reverse = [](UInt input) {
                UInt output{};
                for (std::size_t i = 0; i < sizeof(UInt); ++i) {
                    output = static_cast<UInt>((output << 8U) | (input & 0xffU));
                    input = static_cast<UInt>(input >> 8U);
                }
                return output;
            };
            expected = reverse(expected);
            value = reverse(value);
        }
        // The ledger lock pins the backing and serializes checked accesses;
        // CAS supplies atomicity against stores emitted by the JIT, which do
        // not acquire that lock. Do not split this into ReadScalar/WriteScalar.
        auto& storage = *reinterpret_cast<UInt*>(reservation_->Base() + address.Value());
        return std::atomic_ref<UInt>(storage).compare_exchange_strong(expected, value, std::memory_order_seq_cst);
    }

    [[nodiscard]] DirectMemoryPageTable* DirectPageTable() noexcept { return direct_page_table_.get(); }

    [[nodiscard]] DirectMemoryPageTable* DirectReadPageTable() noexcept { return direct_read_page_table_.get(); }

    [[nodiscard]] std::vector<MemoryMappingInfo> DescribeMappings(const GuestRange& range,
                                                                  const std::size_t maximum_ranges) const {
        ValidatePageRange(range);
        std::scoped_lock lock(mutex_);
        std::vector<MemoryMappingInfo> result;
        auto first = range.Start().Value() / page_size_;
        const auto limit = range.EndExclusive() / page_size_;
        while (first < limit) {
            if (!mapped_[first]) {
                ++first;
                continue;
            }
            auto last = first + 1;
            while (last < limit && mapped_[last] && pages_[last] == pages_[first])
                ++last;
            if (result.size() >= maximum_ranges) throw std::length_error("guest mapping metadata limit exceeded");
            result.push_back(
                {GuestRange(GuestAddress(static_cast<std::uint32_t>(first * page_size_)), (last - first) * page_size_),
                 pages_[first]});
            first = last;
        }
        return result;
    }

    [[nodiscard]] MemorySnapshot CaptureSnapshot() const {
        std::scoped_lock lock(mutex_);
        MemorySnapshot snapshot;
        snapshot.page_size = page_size_;

        std::size_t first = 0;
        while (first < pages_.size()) {
            if (!mapped_[first]) {
                ++first;
                continue;
            }
            const auto protection = pages_[first];
            auto last = first + 1;
            while (last < pages_.size() && mapped_[last] && pages_[last] == protection) {
                ++last;
            }

            const auto offset = static_cast<std::uint64_t>(first) * page_size_;
            const auto size = static_cast<std::uint64_t>(last - first) * page_size_;
            MemorySnapshotMapping mapping{
                GuestRange(GuestAddress(static_cast<std::uint32_t>(offset)), size),
                protection,
                std::vector<std::byte>(static_cast<std::size_t>(size)),
            };
            std::memcpy(mapping.data.data(), reservation_->Base() + offset, mapping.data.size());
            snapshot.mappings.push_back(std::move(mapping));
            first = last;
        }
        return snapshot;
    }

    void RestoreSnapshot(const MemorySnapshot& snapshot) {
        {
            std::scoped_lock lock(mutex_);
            RejectRestoreLocked();
        }
        ValidateSnapshot(snapshot);
        auto replacement = hal::ReserveVirtualMemory(kGuestAddressSpaceSize);
        if (replacement->PageSize() != host_page_size_) {
            throw std::runtime_error("replacement virtual memory page size changed");
        }
        std::vector<PageProtection> replacement_pages(pages_.size(), PageProtection::none);
        std::vector<bool> replacement_mapped(pages_.size(), false);
        std::vector<std::uint16_t> replacement_blocks(mapped_blocks_.size(), 0);
        std::vector<bool> replacement_host_committed(host_committed_.size(), false);

        for (const auto& mapping : snapshot.mappings) {
            const auto offset = mapping.range.Start().Value();
            const auto first_host = static_cast<std::size_t>(offset / host_page_size_);
            const auto last_host =
                static_cast<std::size_t>((mapping.range.EndExclusive() + host_page_size_ - 1U) / host_page_size_);
            for (auto host = first_host; host < last_host; ++host) {
                if (replacement_host_committed[host]) continue;
                replacement->Commit(host * host_page_size_, host_page_size_,
                                    hal::MemoryProtection::read | hal::MemoryProtection::write);
                replacement_host_committed[host] = true;
            }
            std::memcpy(replacement->Base() + offset, mapping.data.data(), mapping.data.size());
            const auto first = static_cast<std::size_t>(offset / page_size_);
            const auto last = static_cast<std::size_t>(mapping.range.EndExclusive() / page_size_);
            using PageDifference = std::vector<PageProtection>::difference_type;
            std::fill(replacement_pages.begin() + static_cast<PageDifference>(first),
                      replacement_pages.begin() + static_cast<PageDifference>(last), mapping.protection);
            std::fill(replacement_mapped.begin() + static_cast<std::vector<bool>::difference_type>(first),
                      replacement_mapped.begin() + static_cast<std::vector<bool>::difference_type>(last), true);
        }
        for (std::size_t block = 0; block < replacement_blocks.size(); ++block) {
            const auto begin = replacement_mapped.begin() + static_cast<PageIterator>(block) * kMappedBlockPages;
            replacement_blocks[block] = static_cast<std::uint16_t>(std::count(begin, begin + kMappedBlockPages, true));
        }

        std::scoped_lock lock(mutex_);
        RejectRestoreLocked();
        reservation_.swap(replacement);
        pages_.swap(replacement_pages);
        mapped_.swap(replacement_mapped);
        mapped_blocks_.swap(replacement_blocks);
        host_committed_.swap(replacement_host_committed);
        UpdateDirectPages(0, static_cast<PageIterator>(pages_.size()));
        ++mapping_generation_;
    }

private:
    using PageIterator = std::vector<PageProtection>::difference_type;

    static constexpr PageIterator kMappedBlockPages = 256;

    // Free-range searches skip whole mapped blocks instead of visiting each page.
    void SetMappedLocked(const PageIterator first, const PageIterator last, const bool value) {
        for (auto begin = first; begin < last;) {
            const auto block = begin / kMappedBlockPages;
            const auto end = std::min(last, (block + 1) * kMappedBlockPages);
            const auto changed = std::count(mapped_.begin() + begin, mapped_.begin() + end, !value);
            auto& count = mapped_blocks_[static_cast<std::size_t>(block)];
            count = static_cast<std::uint16_t>(value ? count + changed : count - changed);
            begin = end;
        }
        std::fill(mapped_.begin() + first, mapped_.begin() + last, value);
    }

    [[nodiscard]] bool BlockMappedLocked(const PageIterator page) const {
        return mapped_blocks_[static_cast<std::size_t>(page / kMappedBlockPages)] == kMappedBlockPages;
    }

    void ValidatePageRange(const GuestRange& range) const {
        if (!range.IsAligned(page_size_)) {
            throw std::invalid_argument("guest mapping range must be page aligned");
        }
    }

    void ValidateSnapshot(const MemorySnapshot& snapshot) const {
        if (snapshot.version != kMemorySnapshotVersion) {
            throw std::invalid_argument("unsupported memory snapshot version");
        }
        if (snapshot.page_size != page_size_) {
            throw std::invalid_argument("memory snapshot page size does not match guest");
        }
        std::uint64_t previous_end = LowAddressGuard().EndExclusive();
        for (const auto& mapping : snapshot.mappings) {
            ValidateProtection(mapping.protection);
            ValidatePageRange(mapping.range);
            if (mapping.range.Start().Value() < previous_end) {
                throw std::invalid_argument("memory snapshot mappings overlap, are unordered, or enter low guard");
            }
            if (mapping.range.Size() != mapping.data.size()) {
                throw std::invalid_argument("memory snapshot mapping size is inconsistent");
            }
            previous_end = mapping.range.EndExclusive();
        }
    }

    [[nodiscard]] std::pair<PageIterator, PageIterator> PageIndexes(const GuestRange& range) const {
        const auto first = static_cast<PageIterator>(range.Start().Value() / page_size_);
        const auto last = static_cast<PageIterator>(range.EndExclusive() / page_size_);
        return {first, last};
    }

    [[nodiscard]] std::pair<std::size_t, std::size_t> HostPageIndexes(const GuestRange& range) const {
        const auto first = static_cast<std::size_t>(range.Start().Value() / host_page_size_);
        const auto last = static_cast<std::size_t>((range.EndExclusive() + host_page_size_ - 1U) / host_page_size_);
        return {first, last};
    }

    void EnsureHostBacking(const GuestRange& range) {
        const auto [first, last] = HostPageIndexes(range);
        std::vector<std::size_t> added;
        // Recording a successful commit must not allocate and throw before the
        // page enters the rollback list.
        added.reserve(last - first);
        try {
            for (auto host = first; host < last; ++host) {
                if (host_committed_[host]) continue;
                reservation_->Commit(host * host_page_size_, host_page_size_,
                                     hal::MemoryProtection::read | hal::MemoryProtection::write);
                host_committed_[host] = true;
                added.push_back(host);
            }
        } catch (...) {
            for (const auto host : added) {
                reservation_->Decommit(host * host_page_size_, host_page_size_);
                host_committed_[host] = false;
            }
            throw;
        }
    }

    void ReleaseUnusedHostBacking(const GuestRange& range) {
        const auto [first, last] = HostPageIndexes(range);
        const auto guest_pages_per_host = host_page_size_ / page_size_;
        for (auto host = first; host < last; ++host) {
            const auto first_guest = static_cast<std::size_t>(host * guest_pages_per_host);
            const auto last_guest = first_guest + static_cast<std::size_t>(guest_pages_per_host);
            const auto begin = mapped_.begin() + static_cast<std::vector<bool>::difference_type>(first_guest);
            const auto end = mapped_.begin() + static_cast<std::vector<bool>::difference_type>(last_guest);
            if (std::any_of(begin, end, [](const bool mapped) { return mapped; })) {
                continue;
            }
            if (!host_committed_[host]) continue;
            reservation_->Decommit(host * host_page_size_, host_page_size_);
            host_committed_[host] = false;
        }
    }

    void RequireMapped(const GuestRange& range, const PageIterator first, const PageIterator last,
                       const AccessType access, const std::uint64_t thread_id) const {
        const auto missing = std::find(mapped_.begin() + first, mapped_.begin() + last, false);
        if (missing == mapped_.begin() + last) return;
        const auto page_index = static_cast<std::uint64_t>(missing - mapped_.begin());
        const auto fault = std::max<std::uint64_t>(range.Start().Value(), page_index * page_size_);
        throw MemoryFault(GuestAddress(static_cast<std::uint32_t>(fault)), access, FaultReason::unmapped, thread_id);
    }

    void ValidateLocked(const GuestRange& range, const AccessType access, const std::uint64_t thread_id) const {
        const auto first = range.Start().Value() / page_size_;
        const auto last = (range.EndExclusive() - 1U) / page_size_;
        for (auto page = first; page <= last; ++page) {
            const auto protection = pages_[static_cast<std::size_t>(page)];
            const auto fault_address =
                std::max<std::uint64_t>(range.Start().Value(), static_cast<std::uint64_t>(page) * page_size_);
            if (!mapped_[static_cast<std::size_t>(page)]) {
                throw MemoryFault(GuestAddress(static_cast<std::uint32_t>(fault_address)), access,
                                  FaultReason::unmapped, thread_id);
            }
            if (!Allows(protection, access)) {
                throw MemoryFault(GuestAddress(static_cast<std::uint32_t>(fault_address)), access,
                                  FaultReason::permission_denied, thread_id);
            }
        }
    }

    void UpdateDirectPages(const PageIterator first, const PageIterator last) {
        const auto base = reservation_->Base();
        for (auto page = first; page < last; ++page) {
            const auto index = static_cast<std::size_t>(page);
            const auto protection = pages_[index];
            const auto direct = mapped_[index] && Allows(protection, AccessType::read) &&
                                Allows(protection, AccessType::write) && !Allows(protection, AccessType::execute);
            (*direct_page_table_)[index] =
                direct ? reinterpret_cast<std::uint8_t*>(base + index * kGuestPageSize) : nullptr;
            (*direct_read_page_table_)[index] = mapped_[index] && Allows(protection, AccessType::read)
                                                    ? reinterpret_cast<std::uint8_t*>(base + index * kGuestPageSize)
                                                    : nullptr;
        }
    }

    struct ProtectedEntry {
        std::uint64_t owner;
        GuestRange range;
    };

    std::map<std::uint32_t, ProtectedEntry> protected_;
    std::map<std::uint64_t, std::function<void(std::string_view)>> owners_;
    std::uint64_t next_owner_{};
    std::unique_ptr<hal::VirtualMemoryReservation> reservation_;
    std::uint64_t page_size_{};
    std::uint64_t host_page_size_{};
    std::vector<PageProtection> pages_;
    std::vector<bool> mapped_;
    std::vector<std::uint16_t> mapped_blocks_;  // mapped pages per kMappedBlockPages
    std::vector<bool> host_committed_;
    std::vector<GuestRange> reserved_windows_;
    std::unique_ptr<DirectMemoryPageTable, decltype(&std::free)> direct_page_table_{nullptr, &std::free};
    std::unique_ptr<DirectMemoryPageTable, decltype(&std::free)> direct_read_page_table_{nullptr, &std::free};
    mutable std::mutex mutex_;
    std::uint64_t mapping_generation_{};
    std::shared_ptr<MappingObservers> mapping_observers_{std::make_shared<MappingObservers>()};
};

AddressSpace::AddressSpace() : impl_(std::make_unique<Impl>()) {}

AddressSpace::~AddressSpace() = default;
AddressSpace::AddressSpace(AddressSpace&&) noexcept = default;
AddressSpace& AddressSpace::operator=(AddressSpace&&) noexcept = default;

void AddressSpace::ReserveWindow(const GuestRange& range) {
    impl_->ReserveWindow(range);
}

std::vector<GuestRange> AddressSpace::ReservedWindows() const {
    return impl_->ReservedWindows();
}

bool AddressSpace::OverlapsReservedWindow(const GuestRange& range) const {
    return impl_->OverlapsReservedWindow(range);
}

std::uint64_t AddressSpace::ReservedSize() const noexcept {
    return impl_->ReservedSize();
}

std::uint64_t AddressSpace::PageSize() const noexcept {
    return impl_->PageSize();
}

std::uint64_t AddressSpace::BackingPageSize() const noexcept {
    return impl_->BackingPageSize();
}

MappingChangeSubscription AddressSpace::RegisterMappingBarrier(MappingBarrier& barrier) {
    return impl_->RegisterMappingBarrier(barrier);
}

MappingChangeSubscription AddressSpace::ObserveMappingChanges(MappingChangeHandler handler) {
    return impl_->ObserveMappingChanges(std::move(handler));
}

void AddressSpace::Map(const GuestRange& range, const PageProtection protection) {
    const Impl::Mutation mutation(*impl_);
    impl_->Map(range, protection);
    impl_->PublishMappingChange(range);
}

void AddressSpace::ReplaceAnonymous(const GuestRange& range, const PageProtection protection,
                                    const std::span<const std::byte> initial) {
    const Impl::Mutation mutation(*impl_);
    impl_->ReplaceAnonymous(range, protection, initial);
    impl_->PublishMappingChange(range);
}

GuestAddress AddressSpace::MapAnywhere(const GuestRange& bounds, const std::uint64_t size,
                                       const PageProtection protection, const std::span<const std::byte> initial,
                                       const MapPlacement placement) {
    const Impl::Mutation mutation(*impl_);
    const auto start = impl_->MapAnywhere(bounds, size, protection, initial, placement);
    impl_->PublishMappingChange({start, size});
    return start;
}

GuestAddress AddressSpace::RelocateAnonymous(const GuestRange& source, const GuestRange& destination,
                                             const std::uint64_t new_size, const PageProtection growth_protection,
                                             const std::optional<MapPlacement> placement) {
    const Impl::Mutation mutation(*impl_);
    const auto address = impl_->RelocateAnonymous(source, destination, new_size, growth_protection, placement);
    impl_->PublishMappingChange(source);
    impl_->PublishMappingChange({address, new_size});
    return address;
}

ProtectedMappingOwner AddressSpace::RegisterProtectedOwner(std::function<void(std::string_view)> diagnostic) {
    ProtectedMappingOwner result;
    const auto id = impl_->RegisterOwner(std::move(diagnostic));
    try {
        result.lifetime_ = std::shared_ptr<void>(new std::uint64_t{id}, [impl = impl_.get(), id](void* p) {
            delete static_cast<std::uint64_t*>(p);
            impl->UnregisterOwner(id);
        });
    } catch (...) {
        impl_->UnregisterOwner(id);
        throw;
    }
    result.space_ = impl_.get();
    result.id_ = id;
    return result;
}

GuestAddress AddressSpace::MapProtectedAnywhere(const ProtectedMappingOwner& owner, const GuestRange& bounds,
                                                std::uint64_t size) {
    const Impl::Mutation mutation(*impl_);
    if (owner.space_ != impl_.get() || !owner.lifetime_) throw std::invalid_argument("foreign protected owner");
    const auto address = impl_->MapProtectedAnywhere(owner.id_, bounds, size);
    impl_->PublishMappingChange({address, size});
    return address;
}

void AddressSpace::UnmapProtected(const ProtectedMappingOwner& owner, const GuestRange& range) {
    const Impl::Mutation mutation(*impl_);
    if (owner.space_ != impl_.get() || !owner.lifetime_) throw std::invalid_argument("foreign protected owner");
    impl_->UnmapProtected(owner.id_, range);
    impl_->PublishMappingChange(range);
}

std::byte* AddressSpace::ResolveNativeRange(const GuestRange& range, AccessType access) {
    return impl_->ResolveNativeRange(range, access);
}

std::byte* AddressSpace::ResolveProtected(const ProtectedMappingOwner& owner, const GuestRange& range) {
    if (owner.space_ != impl_.get() || !owner.lifetime_) throw std::invalid_argument("foreign protected owner");
    return impl_->ResolveProtected(owner.id_, range);
}

void AddressSpace::RejectProtectedMutation(const GuestRange& range, std::string_view operation) const {
    impl_->RejectProtectedMutation(range, operation);
}

void AddressSpace::Protect(const GuestRange& range, const PageProtection protection) {
    const Impl::Mutation mutation(*impl_);
    impl_->Protect(range, protection);
    impl_->PublishMappingChange(range);
}

void AddressSpace::Unmap(const GuestRange& range) {
    const Impl::Mutation mutation(*impl_);
    impl_->Unmap(range);
    impl_->PublishMappingChange(range);
}

void AddressSpace::DiscardAnonymous(const GuestRange& range, const std::uint64_t thread_id) {
    const Impl::Mutation mutation(*impl_);
    impl_->DiscardAnonymous(range, thread_id);
    impl_->RefreshMappings(range);
}

void AddressSpace::ValidateMapped(const GuestRange& range, const std::uint64_t thread_id) const {
    impl_->ValidateMapped(range, thread_id);
}

void AddressSpace::WriteMapped(const GuestAddress address, const std::span<const std::byte> source) {
    const Impl::Mutation mutation(*impl_);
    impl_->WriteMapped(address, source);
}

void AddressSpace::ReadMapped(const GuestAddress address, const std::span<std::byte> destination) const {
    impl_->ReadMapped(address, destination);
}

std::uint64_t AddressSpace::AccessiblePrefix(GuestAddress address, std::uint64_t maximum, AccessType access) const {
    return impl_->AccessiblePrefix(address, maximum, access);
}

void AddressSpace::Validate(const GuestRange& range, const AccessType access, const std::uint64_t thread_id) const {
    impl_->Validate(range, access, thread_id);
}

void AddressSpace::Read(const GuestAddress address, const std::span<std::byte> destination,
                        const std::uint64_t thread_id) const {
    impl_->Read(address, destination, thread_id);
}

void AddressSpace::Fetch(const GuestAddress address, const std::span<std::byte> destination,
                         const std::uint64_t thread_id) const {
    impl_->Fetch(address, destination, thread_id);
}

void AddressSpace::Write(const GuestAddress address, const std::span<const std::byte> source,
                         const std::uint64_t thread_id) {
    impl_->Write(address, source, thread_id);
}

ValidatedGuestWrite AddressSpace::PreflightWrite(const GuestRange& range, const std::uint64_t thread_id) const {
    return ValidatedGuestWrite(range.Start(), range.Size(), impl_->PreflightWrite(range, thread_id), thread_id);
}

void AddressSpace::WritePrevalidated(const ValidatedGuestWrite& validation, const std::span<const std::byte> source) {
    if (validation.size_ != source.size()) {
        throw std::invalid_argument("prevalidated guest write size does not match its source");
    }
    impl_->WritePrevalidated(validation.address_, source, validation.generation_, validation.thread_id_);
}

std::size_t AddressSpace::CStringLength(const GuestAddress address, const std::size_t maximum_bytes,
                                        const std::uint64_t thread_id) const {
    const auto length = BoundedCStringLength(address, maximum_bytes, thread_id);
    if (length == maximum_bytes) throw std::length_error("guest C string is not terminated within the byte limit");
    return length;
}

std::size_t AddressSpace::BoundedCStringLength(const GuestAddress address, const std::size_t maximum_bytes,
                                               const std::uint64_t thread_id) const {
    return impl_->BoundedCStringLength(address, maximum_bytes, thread_id);
}

std::uint8_t AddressSpace::Read8(const GuestAddress address, const std::uint64_t thread_id) const {
    return impl_->ReadScalar<std::uint8_t>(address, thread_id);
}

std::uint16_t AddressSpace::Read16(const GuestAddress address, const std::uint64_t thread_id) const {
    return impl_->ReadScalar<std::uint16_t>(address, thread_id);
}

std::uint32_t AddressSpace::Read32(const GuestAddress address, const std::uint64_t thread_id) const {
    return impl_->ReadScalar<std::uint32_t>(address, thread_id);
}

std::uint64_t AddressSpace::Read64(const GuestAddress address, const std::uint64_t thread_id) const {
    return impl_->ReadScalar<std::uint64_t>(address, thread_id);
}

void AddressSpace::Write8(const GuestAddress address, const std::uint8_t value, const std::uint64_t thread_id) {
    impl_->WriteScalar(address, value, thread_id);
}

void AddressSpace::Write16(const GuestAddress address, const std::uint16_t value, const std::uint64_t thread_id) {
    impl_->WriteScalar(address, value, thread_id);
}

void AddressSpace::Write32(const GuestAddress address, const std::uint32_t value, const std::uint64_t thread_id) {
    impl_->WriteScalar(address, value, thread_id);
}

void AddressSpace::Write64(const GuestAddress address, const std::uint64_t value, const std::uint64_t thread_id) {
    impl_->WriteScalar(address, value, thread_id);
}

bool AddressSpace::CompareExchange8(const GuestAddress address, const std::uint8_t expected, const std::uint8_t value,
                                    const std::uint64_t thread_id) {
    return impl_->CompareExchange(address, expected, value, thread_id);
}

bool AddressSpace::CompareExchange16(const GuestAddress address, const std::uint16_t expected,
                                     const std::uint16_t value, const std::uint64_t thread_id) {
    return impl_->CompareExchange(address, expected, value, thread_id);
}

bool AddressSpace::CompareExchange32(const GuestAddress address, const std::uint32_t expected,
                                     const std::uint32_t value, const std::uint64_t thread_id) {
    return impl_->CompareExchange(address, expected, value, thread_id);
}

bool AddressSpace::CompareExchange64(const GuestAddress address, const std::uint64_t expected,
                                     const std::uint64_t value, const std::uint64_t thread_id) {
    return impl_->CompareExchange(address, expected, value, thread_id);
}

DirectMemoryPageTable* AddressSpace::DirectPageTable() noexcept {
    return impl_->DirectPageTable();
}

DirectMemoryPageTable* AddressSpace::DirectReadPageTable() noexcept {
    return impl_->DirectReadPageTable();
}

std::optional<MemoryStatistics> AddressSpace::TrySnapshot() const {
    return impl_->TrySnapshot();
}

std::vector<MemoryMappingInfo> AddressSpace::DescribeMappings(const std::size_t maximum_ranges) const {
    return DescribeMappings({GuestAddress{}, kGuestAddressSpaceSize}, maximum_ranges);
}

std::vector<MemoryMappingInfo> AddressSpace::DescribeMappings(const GuestRange& range,
                                                              const std::size_t maximum_ranges) const {
    return impl_->DescribeMappings(range, maximum_ranges);
}

MemorySnapshot AddressSpace::CaptureSnapshot() const {
    return impl_->CaptureSnapshot();
}

void AddressSpace::RestoreSnapshot(const MemorySnapshot& snapshot) {
    const Impl::Mutation mutation(*impl_);
    impl_->RestoreSnapshot(snapshot);
    impl_->PublishMappingChange({GuestAddress{0}, kGuestAddressSpaceSize});
}

}  // namespace ogplay::memory
