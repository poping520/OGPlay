#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace fastarm::jit {

inline constexpr std::size_t kMinCodeBytes = 1024;
inline constexpr std::size_t kMaxCodeBytes = 128U << 20;
inline constexpr std::size_t kMaxTraceBytes = 48U << 10;  // 64 full VFP lists, including write-through stores
inline constexpr std::size_t kCodeAlignment = 4;

constexpr std::size_t SimpleTraceBytes(std::size_t count) {
    return count * 4 + 48;
}

struct CodeBuffer {
    CodeBuffer();
    ~CodeBuffer();

    struct Storage;
    std::unique_ptr<Storage> storage;
    std::span<const std::byte> bytes;

    std::span<const std::byte> Bytes() const { return bytes; }
};

struct Stubs {
    std::uint32_t leave;
    std::uint32_t indirect;
    std::uint32_t ldrex;
    std::uint32_t strex;
    std::uint32_t vfp;
    std::uint32_t neon;
    std::uint32_t vmrs;
    std::uint32_t vmsr;
    std::uint32_t constants;
};

// Each logical site is backed by at least MOV CL, imm8 + JMP rel8. Shared tails consume no slots.
inline constexpr unsigned kSiteBytes = 4;

constexpr std::size_t SiteIndex(std::size_t offset) {
    return offset / kSiteBytes;
}

constexpr std::size_t SiteSlots(std::size_t bytes) {
    return SiteIndex(bytes);
}

constexpr std::size_t ReturnSiteIndex(std::size_t offset) {
    return SiteIndex(offset);
}

constexpr std::size_t NextSlowIndex(std::size_t offset) {
    return SiteIndex(offset + kSiteBytes);
}

constexpr std::uint32_t PatchValue(std::uint32_t field, std::uint32_t target) {
    return target - (field + 4);
}

void SynchronizeInstructions();

}  // namespace fastarm::jit
