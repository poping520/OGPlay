#include "ogplay/runtime/jni_guest/jni_guest_string_bindings.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <new>
#include <unordered_map>

#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/runtime/jni_guest/jni_guest_dispatch.h"
#include "ogplay/runtime/jni/jni.h"
#include "ogplay/runtime/jni/jni_environment.h"
#include "jni_guest_memory.h"
#include "jni_guest_lookup.h"
#include "ogplay/runtime/jni/jni_object.h"

namespace ogplay::runtime {
namespace {

// Shares the native mmap address-space ledger and skips all occupied pages.
const memory::GuestRange kStringCopyBounds{memory::GuestAddress{0x60000000U}, 0xa0000000ULL};

[[nodiscard]] JniSlot Slot(const std::string_view name) {
    const auto slot = FindJniSlot(name);
    if (!slot.has_value()) {
        throw std::logic_error("required JNI string slot is absent");
    }
    return *slot;
}

[[nodiscard]] JniGuestCallResult Word(const std::uint32_t value) {
    return {JniGuestReturnWidth::word, {value, 0U}};
}

[[nodiscard]] JniGuestCallResult Int(const JniInt value) {
    return Word(std::bit_cast<std::uint32_t>(value));
}

[[nodiscard]] JniObjectIdentity ResolveString(JniEnvironment& environment, const JniGuestCallFrame& frame,
                                              const std::string_view operation) {
    const auto identity = environment.ResolveObjectForHle(frame.thread_id, JniReference{frame.registers[1]});
    if (!identity.has_value()) {
        throw JniGuestBindingError(std::string(operation) + " requires a non-null valid JNI string reference");
    }
    return *identity;
}

class GuestStringLeaseArena final {
public:
    class Budget final {
    public:
        explicit Budget(const std::size_t limit) : limit_(limit) {}

        void Reserve(const std::size_t bytes) {
            std::scoped_lock lock(mutex_);
            if (bytes > limit_ - used_) throw std::bad_alloc();
            used_ += bytes;
        }

        void Release(const std::size_t bytes) noexcept {
            std::scoped_lock lock(mutex_);
            used_ -= bytes;
        }

        [[nodiscard]] std::size_t Used() const {
            std::scoped_lock lock(mutex_);
            return used_;
        }

    private:
        mutable std::mutex mutex_;
        std::size_t limit_{}, used_{};
    };

    GuestStringLeaseArena(memory::AddressSpace& space, std::shared_ptr<Budget> budget)
        : space_(&space), budget_(std::move(budget)) {}

    ~GuestStringLeaseArena() {
        for (const auto& [_, slab] : slabs_)
            DiscardMapping(slab.base, kSlabBytes);
        for (const auto& [pointer, bytes] : large_)
            DiscardMapping(memory::GuestAddress{pointer}, bytes);
    }

    [[nodiscard]] memory::GuestAddress Allocate(const std::size_t requested) {
        if (requested > kLargestSlot) {
            const auto bytes = MappedSize(requested);
            const auto pointer = Map(bytes);
            try {
                large_.emplace(pointer.Value(), bytes);
                // Null entries index every page of a large mapping, including its padding.
                for (std::size_t offset = 0; offset < bytes; offset += space_->PageSize())
                    slab_pages_.emplace(pointer.Add(offset).Value() / space_->PageSize(), nullptr);
            } catch (...) {
                for (std::size_t offset = 0; offset < bytes; offset += space_->PageSize())
                    slab_pages_.erase(pointer.Add(offset).Value() / space_->PageSize());
                large_.erase(pointer.Value());
                DiscardMapping(pointer, bytes);
                throw;
            }
            ++active_;
            return pointer;
        }
        const auto slot_bytes = std::bit_ceil(std::max(requested, std::size_t{16}));
        const auto size_class = static_cast<std::size_t>(std::countr_zero(slot_bytes) - 4);
        auto& group = classes_[size_class];
        auto* slab = group.available;
        if (!slab) slab = &NewSlab(size_class, slot_bytes);
        if (group.empty == slab) group.empty = nullptr;
        auto& word = slab->occupied[slab->first_word];
        const auto bit = static_cast<std::size_t>(std::countr_zero(~word));
        const auto slot = slab->first_word * 64 + bit;
        word |= std::uint64_t{1} << bit;
        ++slab->used;
        ++active_;
        if (slab->used == kSlabBytes / slot_bytes) {
            RemoveAvailable(*slab);
        } else {
            while (slab->occupied[slab->first_word] == ~std::uint64_t{})
                ++slab->first_word;
        }
        return slab->base.Add(slot * slot_bytes);
    }

    [[nodiscard]] bool Owns(const memory::GuestAddress pointer) const {
        return slab_pages_.contains(pointer.Value() / space_->PageSize());
    }

    void Release(const memory::GuestAddress pointer, const bool cache_empty = true) {
        const auto page = pointer.Value() / space_->PageSize();
        if (const auto found = slab_pages_.find(page); found != slab_pages_.end() && found->second != nullptr) {
            auto& slab = *found->second;
            const auto offset = pointer.Value() - slab.base.Value();
            const auto slot = offset / slab.slot_bytes;
            if (offset >= kSlabBytes || offset % slab.slot_bytes != 0 ||
                !(slab.occupied[slot / 64] & (std::uint64_t{1} << (slot % 64))))
                InvalidPointer();
            auto& group = classes_[slab.size_class];
            if (slab.used == 1 && (!cache_empty || group.empty)) {
                RemoveSlab(slab);
            } else {
                if (slab.used == kSlabBytes / slab.slot_bytes) AddAvailable(slab);
                slab.occupied[slot / 64] &= ~(std::uint64_t{1} << (slot % 64));
                slab.first_word = std::min(slab.first_word, slot / 64);
                if (--slab.used == 0) group.empty = &slab;
            }
        } else {
            const auto large_found = large_.find(pointer.Value());
            if (large_found == large_.end()) InvalidPointer();
            space_->Unmap({pointer, large_found->second});
            for (std::size_t offset = 0; offset < large_found->second; offset += space_->PageSize())
                slab_pages_.erase(pointer.Add(offset).Value() / space_->PageSize());
            budget_->Release(large_found->second);
            large_.erase(large_found);
        }
        --active_;
    }

    [[nodiscard]] std::size_t UsedBytes() const { return budget_->Used(); }

    [[nodiscard]] std::size_t ActiveCopies() const { return active_; }

private:
    static constexpr std::size_t kSlabBytes = 64U * 1024U;
    static constexpr std::size_t kLargestSlot = 2048;

    struct Slab final {
        memory::GuestAddress base;
        std::size_t size_class{}, slot_bytes{}, used{}, first_word{};
        std::vector<std::uint64_t> occupied;
        Slab* previous{};
        Slab* next{};
    };

    struct SizeClass final {
        Slab* available{};
        Slab* empty{};
    };

    [[noreturn]] static void InvalidPointer() {
        throw JniGuestBindingError("ReleaseStringUTFChars pointer does not match an active lease");
    }

    [[nodiscard]] std::size_t MappedSize(const std::size_t size) const noexcept {
        const auto page = static_cast<std::size_t>(space_->PageSize());
        return ((size + page - 1U) / page) * page;
    }

    [[nodiscard]] memory::GuestAddress Map(const std::size_t bytes) {
        budget_->Reserve(bytes);
        try {
            return space_->MapAnywhere(kStringCopyBounds, bytes,
                                       memory::PageProtection::read | memory::PageProtection::write);
        } catch (...) {
            budget_->Release(bytes);
            throw;
        }
    }

    void DiscardMapping(const memory::GuestAddress pointer, const std::size_t bytes) noexcept {
        try {
            space_->Unmap({pointer, bytes});
        } catch (...) {
        }
        budget_->Release(bytes);
    }

    Slab& NewSlab(const std::size_t size_class, const std::size_t slot_bytes) {
        Slab value;
        value.size_class = size_class;
        value.slot_bytes = slot_bytes;
        const auto slots = kSlabBytes / slot_bytes;
        value.occupied.resize((slots + 63) / 64);
        if (slots % 64) value.occupied.back() = ~((std::uint64_t{1} << (slots % 64)) - 1);
        value.base = Map(kSlabBytes);
        const auto base = value.base;
        try {
            auto& slab = slabs_.emplace(base.Value(), std::move(value)).first->second;
            for (std::size_t offset = 0; offset < kSlabBytes; offset += space_->PageSize())
                slab_pages_.emplace(base.Add(offset).Value() / space_->PageSize(), &slab);
            AddAvailable(slab);
            return slab;
        } catch (...) {
            for (std::size_t offset = 0; offset < kSlabBytes; offset += space_->PageSize())
                slab_pages_.erase(base.Add(offset).Value() / space_->PageSize());
            slabs_.erase(base.Value());
            DiscardMapping(base, kSlabBytes);
            throw;
        }
    }

    void AddAvailable(Slab& slab) noexcept {
        auto& head = classes_[slab.size_class].available;
        slab.next = head;
        slab.previous = nullptr;
        if (head) head->previous = &slab;
        head = &slab;
    }

    void RemoveAvailable(Slab& slab) noexcept {
        if (slab.previous)
            slab.previous->next = slab.next;
        else
            classes_[slab.size_class].available = slab.next;
        if (slab.next) slab.next->previous = slab.previous;
        slab.previous = slab.next = nullptr;
    }

    void RemoveSlab(Slab& slab) {
        const auto base = slab.base;
        space_->Unmap({base, kSlabBytes});
        RemoveAvailable(slab);  // A slab with one live slot cannot be full.
        if (classes_[slab.size_class].empty == &slab) classes_[slab.size_class].empty = nullptr;
        for (std::size_t offset = 0; offset < kSlabBytes; offset += space_->PageSize())
            slab_pages_.erase(base.Add(offset).Value() / space_->PageSize());
        slabs_.erase(base.Value());
        budget_->Release(kSlabBytes);
    }

    memory::AddressSpace* space_;
    std::shared_ptr<Budget> budget_;
    std::array<SizeClass, 8> classes_{};
    std::unordered_map<std::uint32_t, Slab> slabs_;
    std::unordered_map<std::uint64_t, Slab*> slab_pages_;
    std::unordered_map<std::uint32_t, std::size_t> large_;
    std::size_t active_{};
};

bool ValidateStringRegion(JniEnvironment& env, JniClassRegistry& classes, const JniGuestCallFrame& frame, JniSize total,
                          JniSize start, JniSize length) {
    if (start >= 0 && length >= 0 && start <= total && length <= total - start) return true;
    // Dalvik Jni.cpp:2564-2587 -> Exception.cpp:1419-1424.
    jni_guest_detail::ThrowJavaError(env, classes, frame.thread_id, "java/lang/StringIndexOutOfBoundsException",
                                     "length=" + std::to_string(total) + "; regionStart=" + std::to_string(start) +
                                         "; regionLength=" + std::to_string(length));
    return false;
}

class ModifiedUtf8Leases final {
public:
    ModifiedUtf8Leases(JniEnvironment& environment, JniClassRegistry& classes, JniStringBackend& strings,
                       memory::AddressSpace& address_space, const JniGuestStringLimits limits,
                       std::shared_ptr<GuestStringLeaseArena::Budget> budget, JniGuestCallDispatcher& dispatcher,
                       core::Logger* logger, JniGuestHeapHooks* guest_heap)
        : environment_(&environment), classes_(&classes), strings_(&strings), address_space_(&address_space),
          limits_(limits), arena_(address_space, std::move(budget)), dispatcher_(&dispatcher), logger_(logger),
          guest_heap_(guest_heap) {}

    [[nodiscard]] std::uint32_t Acquire(const JniGuestCallFrame& frame) {
        const auto string = ResolveString(*environment_, frame, "GetStringUTFChars");
        const auto is_copy = memory::GuestAddress{frame.registers[2]};
        if (!is_copy.IsNull()) address_space_->Write8(is_copy, 1U, frame.thread_id);
        const auto backend_lock = strings_->Lock();
        const auto length = static_cast<std::size_t>(strings_->ModifiedUtf8Length(string));
        if (length > limits_.maximum_modified_utf8_bytes)
            throw JniGuestBindingError("JNI string modified UTF-8 resource budget exceeded");
        std::scoped_lock lock(mutex_);
        std::vector<std::uint8_t> snapshot;
        memory::GuestAddress pointer;
        try {
            snapshot = strings_->ModifiedUtf8Region(string, 0, strings_->Length(string));
            snapshot.push_back(0U);
            pointer = arena_.Allocate(snapshot.size());
        } catch (const std::bad_alloc&) {
            jni_guest_detail::ThrowJavaError(*environment_, *classes_, frame.thread_id, "java/lang/OutOfMemoryError",
                                             "native heap string alloc failed");
            return 0U;
        }
        try {
            address_space_->Write(pointer, std::as_bytes(std::span{snapshot}), frame.thread_id);
        } catch (...) {
            arena_.Release(pointer, false);
            throw;
        }
        Warn(frame);
        return pointer.Value();
    }

    void Release(const JniGuestCallFrame& frame) {
        const auto pointer = memory::GuestAddress{frame.registers[2]};
        if (pointer.IsNull()) return;
        {
            std::scoped_lock lock(mutex_);
            if (arena_.Owns(pointer) || guest_heap_ == nullptr) {
                arena_.Release(pointer);
                return;
            }
        }
        // Guest free may execute nested JNI calls; never hold the arena lock here.
        constexpr std::string_view warning = "runtime.jni.string.release_foreign_pointer";
        dispatcher_->RecordWarning(warning, frame.link_register);
        if (logger_)
            logger_->Write(core::LogLevel::warn, warning, "releasing non-arena string pointer through guest free",
                           {.guest_thread = frame.thread_id},
                           {{"pointer", core::GuestAddress{pointer.Value()}},
                            {"guest_lr", core::GuestAddress{frame.link_register}}},
                           {.mode = core::RateLimitMode::first_and_count});
        guest_heap_->free(frame.thread_id, pointer);
    }

private:
    void Warn(const JniGuestCallFrame& frame) {
        const auto used = arena_.UsedBytes();
        for (const auto percent : {50U, 90U}) {
            const auto bit = percent == 50U ? 1U : 2U;
            if ((warned_ & bit) || static_cast<std::uint64_t>(used) * 100U <
                                       static_cast<std::uint64_t>(limits_.maximum_copy_bytes) * percent)
                continue;
            warned_ |= bit;
            dispatcher_->RecordWarning("runtime.jni.string.copy_budget." + std::to_string(percent),
                                       frame.link_register);
            if (logger_)
                logger_->Write(core::LogLevel::warn, "runtime.jni.string.copy_budget",
                               "JNI string copy budget threshold", {.guest_thread = frame.thread_id},
                               {{"threshold_percent", static_cast<std::uint64_t>(percent)},
                                {"used_bytes", static_cast<std::uint64_t>(used)},
                                {"budget_bytes", static_cast<std::uint64_t>(limits_.maximum_copy_bytes)},
                                {"active_copies", static_cast<std::uint64_t>(arena_.ActiveCopies())},
                                {"guest_lr", core::GuestAddress{frame.link_register}}},
                               {.mode = core::RateLimitMode::none});
        }
    }

    JniEnvironment* environment_{};
    JniClassRegistry* classes_{};
    JniStringBackend* strings_{};
    memory::AddressSpace* address_space_{};
    std::mutex mutex_;
    JniGuestStringLimits limits_;
    GuestStringLeaseArena arena_;
    JniGuestCallDispatcher* dispatcher_{};
    core::Logger* logger_{};
    JniGuestHeapHooks* guest_heap_{};
    unsigned warned_{};
};

class Utf16Leases final {
public:
    Utf16Leases(JniEnvironment& environment, JniStringBackend& strings, memory::AddressSpace& space,
                JniGuestCallDispatcher& dispatcher, core::Logger* logger,
                JniStringAccessKind kind = JniStringAccessKind::chars)
        : environment_(&environment), strings_(&strings), space_(&space), dispatcher_(&dispatcher), logger_(logger),
          kind_(kind) {}

    std::uint32_t Acquire(const JniGuestCallFrame& frame) {
        const auto string = ResolveString(*environment_, frame,
                                          kind_ == JniStringAccessKind::chars ? "GetStringChars" : "GetStringCritical");
        const memory::GuestAddress is_copy{frame.registers[2]};
        if (!is_copy.IsNull()) space_->Validate({is_copy, 1}, memory::AccessType::write, frame.thread_id);
        auto access = strings_->Acquire(string, kind_);
        try {
            if (!is_copy.IsNull()) space_->Write8(is_copy, 0, frame.thread_id);
        } catch (...) {
            strings_->Release(string, kind_);
            throw;
        }
        if (access.warn_threshold) Warn(frame, string, "pin_threshold", access.pin_count);
        return access.address.Value();
    }

    void Release(const JniGuestCallFrame& frame) {
        const auto string = ResolveString(
            *environment_, frame, kind_ == JniStringAccessKind::chars ? "ReleaseStringChars" : "ReleaseStringCritical");
        if (!strings_->Release(string, kind_)) Warn(frame, string, "unmatched_unpin", 0);
    }

private:
    void Warn(const JniGuestCallFrame& frame, JniObjectIdentity string, std::string_view reason, std::size_t count) {
        const auto slot = JniSlotName(JniSlot{frame.thunk.slot});
        dispatcher_->RecordWarning("runtime.jni.string." + std::string(reason) + "." + std::string(slot) + "." +
                                       std::to_string(string.value),
                                   frame.link_register);
        if (logger_)
            logger_->Write(core::LogLevel::warn, "runtime.jni.string", reason, {.guest_thread = frame.thread_id},
                           {{"string", string.value},
                            {"slot", std::string(slot)},
                            {"guest_lr", core::GuestAddress{frame.link_register}},
                            {"pin_count", static_cast<std::uint64_t>(count)}},
                           {.mode = core::RateLimitMode::none});
    }

    JniEnvironment* environment_;
    JniStringBackend* strings_;
    memory::AddressSpace* space_;
    JniGuestCallDispatcher* dispatcher_;
    core::Logger* logger_;
    JniStringAccessKind kind_;
};

}  // namespace

void BindJniGuestStringSlots(JniGuestCallDispatcher& dispatcher, JniEnvironment& environment, JniClassRegistry& classes,
                             JniStringBackend& strings, memory::AddressSpace& address_space,
                             const JniGuestStringLimits limits, core::Logger* logger, JniGuestHeapHooks* guest_heap) {
    ValidateJniGuestStringLimits(limits);
    const auto budget = std::make_shared<GuestStringLeaseArena::Budget>(limits.maximum_copy_bytes);
    const auto leases = std::make_shared<ModifiedUtf8Leases>(environment, classes, strings, address_space, limits,
                                                             budget, dispatcher, logger, guest_heap);
    dispatcher.BindEnvironment(Slot("GetStringUTFLength"), [&environment, &strings](const JniGuestCallFrame& frame) {
        if (frame.registers[1] == 0U) return Int(0);
        return Int(strings.ModifiedUtf8Length(ResolveString(environment, frame, "GetStringUTFLength")));
    });
    dispatcher.BindEnvironment(Slot("GetStringUTFChars"), [leases](const JniGuestCallFrame& frame) {
        if (frame.registers[1] == 0U) return Word(0U);
        return Word(leases->Acquire(frame));
    });
    dispatcher.BindEnvironment(Slot("ReleaseStringUTFChars"), [leases](const JniGuestCallFrame& frame) {
        leases->Release(frame);
        return JniGuestCallResult{};
    });
    dispatcher.BindEnvironment(Slot("GetStringUTFRegion"), [&environment, &classes, &strings,
                                                            &address_space](const JniGuestCallFrame& frame) {
        const auto string = ResolveString(environment, frame, "GetStringUTFRegion");
        const auto start = std::bit_cast<JniSize>(frame.registers[2]);
        const auto length = std::bit_cast<JniSize>(frame.registers[3]);
        if (!ValidateStringRegion(environment, classes, frame, strings.Length(string), start, length))
            return JniGuestCallResult{};
        const auto bytes = strings.ModifiedUtf8Region(string, start, length);
        const auto destination = memory::GuestAddress{ReadGuest32(address_space, frame.stack_pointer, frame.thread_id)};
        if (destination.IsNull() && !bytes.empty()) {
            throw JniGuestBindingError("GetStringUTFRegion requires a non-null output buffer");
        }
        address_space.Write(destination, std::as_bytes(std::span{bytes}), frame.thread_id);
        return JniGuestCallResult{};
    });
    const auto utf16_leases = std::make_shared<Utf16Leases>(environment, strings, address_space, dispatcher, logger);
    // Dalvik UTF-16 entries share the String pin counter.
    const auto critical_leases = std::make_shared<Utf16Leases>(environment, strings, address_space, dispatcher, logger,
                                                               JniStringAccessKind::critical);
    dispatcher.BindEnvironment(Slot("GetStringCritical"), [critical_leases](const JniGuestCallFrame& frame) {
        return Word(critical_leases->Acquire(frame));
    });
    dispatcher.BindEnvironment(Slot("ReleaseStringCritical"), [critical_leases](const JniGuestCallFrame& frame) {
        critical_leases->Release(frame);
        return JniGuestCallResult{};
    });
    dispatcher.BindEnvironment(
        Slot("NewString"), [&environment, &classes, &strings, &address_space, limits](const JniGuestCallFrame& frame) {
            const auto length = std::bit_cast<JniSize>(frame.registers[2]);
            if (length < 0) throw JniGuestBindingError("NewString length is invalid");
            if (static_cast<std::size_t>(length) > limits.maximum_utf16_code_units)
                throw JniGuestBindingError("JNI string UTF-16 resource budget exceeded");
            const auto count = static_cast<std::size_t>(length);
            const auto byte_size = count * sizeof(JniChar);
            const auto source = memory::GuestAddress{frame.registers[1]};
            std::vector<JniChar> chars(count);
            if (byte_size != 0) {
                if (source.IsNull()) throw JniGuestBindingError("NewString requires non-null UTF-16 input");
                address_space.Validate({source, byte_size}, memory::AccessType::read, frame.thread_id);
                address_space.Read(source, std::as_writable_bytes(std::span{chars}), frame.thread_id);
            }
            const auto lock = strings.Lock();
            JniObjectIdentity identity;
            try {
                identity = strings.Create(chars);
            } catch (const std::bad_alloc&) {
                jni_guest_detail::ThrowJavaError(environment, classes, frame.thread_id, "java/lang/OutOfMemoryError",
                                                 "string payload allocation failed");
                return Word(0);
            }
            return Word(environment.PublishLocalObject(frame.thread_id, identity).Value());
        });
    dispatcher.BindEnvironment(Slot("GetStringLength"), [&environment, &strings](const JniGuestCallFrame& frame) {
        return Int(strings.Length(ResolveString(environment, frame, "GetStringLength")));
    });
    dispatcher.BindEnvironment(Slot("GetStringChars"), [utf16_leases](const JniGuestCallFrame& frame) {
        return Word(utf16_leases->Acquire(frame));
    });
    dispatcher.BindEnvironment(Slot("ReleaseStringChars"), [utf16_leases](const JniGuestCallFrame& frame) {
        utf16_leases->Release(frame);
        return JniGuestCallResult{};
    });
    dispatcher.BindEnvironment(Slot("GetStringRegion"), [&environment, &classes, &strings,
                                                         &address_space](const JniGuestCallFrame& frame) {
        const auto start = std::bit_cast<JniSize>(frame.registers[2]);
        const auto length = std::bit_cast<JniSize>(frame.registers[3]);
        const auto string = ResolveString(environment, frame, "GetStringRegion");
        if (!ValidateStringRegion(environment, classes, frame, strings.Length(string), start, length))
            return JniGuestCallResult{};
        const auto byte_size = static_cast<std::size_t>(length) * sizeof(JniChar);
        const auto destination = memory::GuestAddress{ReadGuest32(address_space, frame.stack_pointer, frame.thread_id)};
        if (byte_size != 0U) {
            if (destination.IsNull()) {
                throw JniGuestBindingError("GetStringRegion requires a non-null output buffer");
            }
            address_space.Validate({destination, byte_size}, memory::AccessType::write, frame.thread_id);
        }
        strings.ReadRegion(string, start, length, [&](std::span<const JniChar> chars) {
            if (!chars.empty()) address_space.Write(destination, std::as_bytes(chars), frame.thread_id);
        });
        return JniGuestCallResult{};
    });
}

}  // namespace ogplay::runtime
