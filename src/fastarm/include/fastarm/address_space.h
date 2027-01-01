#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace fastarm {

// Guest virtual address. Never interchangeable with integers or host pointers.
enum class GuestAddress : std::uint32_t {};

constexpr std::uint32_t Value(GuestAddress address) noexcept {
    return static_cast<std::uint32_t>(address);
}

enum class Permission : std::uint8_t { None = 0, Read = 1, Write = 2, Execute = 4 };

constexpr Permission operator|(Permission a, Permission b) noexcept {
    return static_cast<Permission>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

constexpr bool Has(Permission value, Permission bit) noexcept {
    return (static_cast<std::uint8_t>(value) & static_cast<std::uint8_t>(bit)) != 0;
}

// Optional per-CPU instruction bus. Fetch may be speculative while building a trace.
// pc bit 0 selects Thumb, with the first half of a 32-bit Thumb instruction returned in bits 31:16.
class InstructionSource {
public:
    virtual bool Fetch(std::uint32_t pc, std::uint32_t& instruction) const noexcept = 0;

protected:
    ~InstructionSource() = default;
};

// 4 GiB guest address space described by two page tables (read and write). The embedder owns the backing memory.
// An entry holds `host_page - guest_page`, so host = entry + guest address; zero means "no direct access".
// Mapping changes must not race a running Cpu.
class AddressSpace : public InstructionSource {
public:
    static constexpr std::uint32_t kPageBits = 12;
    static constexpr std::uint32_t kPageSize = 1U << kPageBits;
    static constexpr std::size_t kPageCount = std::size_t{1} << (32 - kPageBits);

    AddressSpace();

    // Optional host address of guest zero for arm64 data accesses. Set only with all CPUs quiescent.
    // Changing it clears direct permissions, not the offset tables. Republish pages to enable the fast path.
    void SetDirectBase(void* host) noexcept;

    // Guest address, host pointer and size must be page aligned; returns false otherwise or when the range wraps.
    [[nodiscard]] bool Map(GuestAddress guest, void* host, std::size_t size, Permission permission);
    [[nodiscard]] bool Unmap(GuestAddress guest, std::size_t size);

    [[nodiscard]] const std::uintptr_t* ReadTable() const noexcept { return read_.get(); }

    [[nodiscard]] const std::uintptr_t* WriteTable() const noexcept { return write_.get(); }

    // The instruction at an address whose bit 0 selects Thumb. A 16-bit instruction is returned as it is, a 32-bit Thumb
    // instruction with its first half in the upper bits. False when a part of it is not executable or it is misaligned.
    [[nodiscard]] bool Fetch(std::uint32_t pc, std::uint32_t& instruction) const noexcept override;

    // For embedders with a separate InstructionSource and their own range invalidation.
    // Called only while all CPUs are quiescent.
    // Null pointers leave the corresponding access to the slow path and the Host.
    // Each non-null page updates its offset and enables direct access only at the configured base.
    // Does not advance Generation: the embedder must invalidate code and clear reservations.
    void SetDataPage(GuestAddress guest, const void* read, void* write) noexcept;

    // Incremented by Map and Unmap; each Cpu drops its translations when it sees a new value.
    [[nodiscard]] std::uint64_t Generation() const noexcept { return generation_; }

private:
    friend class Cpu;
    friend class JitCpu;
    friend class JitCache;
    // Eight-byte reservation granules. Hash collisions can only make a store-exclusive fail spuriously.
    static constexpr unsigned kMonitorSlots = 4096;
    std::unique_ptr<std::atomic<std::uint64_t>[]> monitor_ =
        std::make_unique<std::atomic<std::uint64_t>[]>(kMonitorSlots);

    struct Free {
        void operator()(void* pointer) const noexcept;
    };

    bool Update(GuestAddress guest, std::uint8_t* host, std::size_t size, Permission permission);

    void PublishData(std::size_t page, std::uintptr_t read, std::uintptr_t write) noexcept;

    std::unique_ptr<std::uintptr_t[], Free> read_;
    std::unique_ptr<std::uintptr_t[], Free> write_;
    std::unique_ptr<std::uint8_t[], Free> executable_;
    std::unique_ptr<std::uint8_t[], Free> permissions_;
    std::uintptr_t direct_base_ = 0;
    std::uint64_t generation_ = 1;
};

}  // namespace fastarm
