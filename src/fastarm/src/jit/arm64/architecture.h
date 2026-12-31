#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace fastarm::jit {

// B and BL reach +/-128 MiB. Even a trial emission must reach the common stubs.
inline constexpr std::size_t kMinCodeBytes = 1024;
inline constexpr std::size_t kMaxCodeBytes = 128U << 20;
inline constexpr std::size_t kMaxTraceBytes = 32U << 10;
inline constexpr std::size_t kCodeAlignment = 4;

constexpr std::size_t SimpleTraceBytes(std::size_t count) {
    return count * 4 + 16;
}

// oaknut emits words directly. Expose the completed buffer as bytes without copying.
struct CodeBuffer {
    std::vector<std::uint32_t> words;

    std::span<const std::byte> Bytes() const { return std::as_bytes(std::span(words)); }
};

struct Stubs {
    std::uint32_t leave;
    std::uint32_t indirect;
    std::uint32_t vfp, neon, check_neon;
    std::uint32_t vmrs, vmsr;
    std::uint32_t ldrex, strex;
};

// One array slot per possible BL. LR points just past it, and SlowNext
// identifies the next BL in a contiguous run at the end of a trace.
constexpr std::size_t SiteSlots(std::size_t bytes) {
    return bytes / 4;
}

constexpr std::size_t SiteIndex(std::size_t offset) {
    return offset / 4;
}

constexpr std::size_t ReturnSiteIndex(std::size_t lr) {
    return SiteIndex(lr - 4);
}

constexpr std::size_t NextSlowIndex(std::size_t offset) {
    return SiteIndex(offset + 4);
}

// Replace the entire BL with B. The patch field must be aligned for a single atomic store.
constexpr std::uint32_t PatchOffset(std::uint32_t site) {
    return site;
}

std::uint32_t PatchValue(std::uint32_t site, std::uint32_t target);

inline void SynchronizeInstructions() {
    __asm__ volatile("isb" ::: "memory");
}

}  // namespace fastarm::jit
