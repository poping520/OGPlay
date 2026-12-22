#pragma once

#include <cstdint>
#include <new>

#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/common/guest_address_layout.h"

namespace ogplay::runtime {

// Linux ARM arch_pick_mmap_layout: one process-wide policy for every non-fixed mapping.
// legacy is the only layout ARM kernels had before 3.3, so mappings start below 2 GiB.
enum class GuestMmapLayout : std::uint8_t { top_down, legacy };

// Real devices choose by kernel, not by application. Applications of that era may treat an
// mmap address as a signed int, so they keep the layout their devices had. Zero is unknown.
[[nodiscard]] constexpr GuestMmapLayout SelectGuestMmapLayout(const std::uint32_t target_sdk_version) noexcept {
    return target_sdk_version > 0U && target_sdk_version <= 13U ? GuestMmapLayout::legacy : GuestMmapLayout::top_down;
}

// The area a layout searches first; diagnostics report it when a placement fails.
[[nodiscard]] constexpr memory::GuestRange GuestMmapArea(const GuestMmapLayout layout) noexcept {
    return layout == GuestMmapLayout::legacy ? guest_layout::kLegacyMmapArea : guest_layout::kMmapArea;
}

// allocate(bounds, placement) selects and commits atomically, throwing std::bad_alloc when full.
template <typename Allocate>
auto PlaceGuestMmap(const GuestMmapLayout layout, const Allocate& allocate) {
    if (layout == GuestMmapLayout::legacy) return allocate(GuestMmapArea(layout), memory::MapPlacement::lowest);
    try {
        return allocate(GuestMmapArea(layout), memory::MapPlacement::highest);
    } catch (const std::bad_alloc&) {
        return allocate(guest_layout::kMmapFallback, memory::MapPlacement::lowest);
    }
}

}  // namespace ogplay::runtime
