#pragma once

#include "ogplay/gles/compressed_texture_capabilities.h"

#include "ogplay/hal/gpu_adapter.h"
#include <algorithm>
#include <stdexcept>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ogplay::frontend {

// Keep DXGI preference order for automatic selection and for fallback.
template <typename Available, typename Warn>
hal::GpuAdapterInfo SelectWindowsGpu(std::span<const hal::GpuAdapterInfo> adapters,
                                     const std::optional<std::string>& requested, Available available, Warn warn) {
    auto preferred = adapters.end();
    if (requested) {
        preferred = std::ranges::find(adapters, *requested, &hal::GpuAdapterInfo::instance_id);
        if (preferred != adapters.end() && available(*preferred)) return *preferred;
        warn(preferred == adapters.end() ? "adapter_not_found" : "no_matching_vulkan_luid");
    }
    for (auto it = adapters.begin(); it != adapters.end(); ++it)
        if (it != preferred && available(*it)) return *it;
    throw std::runtime_error("no hardware Vulkan adapter with a matching DXGI LUID");
}

struct WindowsBackendSelection {
    std::string renderer;
    std::string reason;
    std::string failure;
};

// Only automatic ASTC launches need a Vulkan trial before committing the session.
template <typename Probe>
WindowsBackendSelection SelectWindowsBackend(const std::optional<std::string>& requested,
                                             std::span<const std::string> textures, Probe probe) {
    if (requested) return {*requested, "manual", {}};
    if (textures.empty() || !std::all_of(textures.begin(), textures.end(), [](const auto& name) {
            return name == gles::kAstcLdrExtension || name == gles::kAstcHdrExtension;
        }))
        return {"d3d11", "default", {}};
    try {
        if (!probe()) return {"d3d11", "vulkan_astc_unavailable", "ANGLE Vulkan lacks complete ASTC LDR support"};
        return {"vulkan", "astc_only", {}};
    } catch (const std::exception& error) {
        return {"d3d11", "vulkan_init_failed", error.what()};
    }
}

}  // namespace ogplay::frontend
