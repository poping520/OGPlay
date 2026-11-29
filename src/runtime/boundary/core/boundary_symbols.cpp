#include "boundary_symbols.h"

#include <cstdint>

namespace ogplay::runtime::detail {
namespace {

constexpr std::uint32_t kThunkStride = 4U;

}  // namespace

bool RenewsAndroidBoundaryWatchdog(const std::string_view library, const std::string_view name) noexcept {
    // Auditable HLE progress table. Everything absent is conservatively idle.
    return (library == "libEGL.so" && name == "eglSwapBuffers") ||
           (library == "libOpenSLES.so" && name == "$BufferQueue.Enqueue");
}

SupervisorCallProgress ClassifyAndroidBoundaryProgress(
    const std::string_view library, const std::string_view name,
    const std::uint32_t result) noexcept {
    if (!RenewsAndroidBoundaryWatchdog(library, name)) return SupervisorCallProgress::handled_idle;
    const bool succeeded = library == "libEGL.so" ? result != 0U : result == 0U;
    return succeeded ? SupervisorCallProgress::handled_advanced : SupervisorCallProgress::handled_idle;
}

const HleThunkDescriptor* DecodeAndroidBoundaryThunk(
    const std::uint64_t pc,
    const std::span<const HleThunkDescriptor> descriptors) noexcept {
    const auto code = pc & ~UINT64_C(1);
    if (code < kBionicHleThunkBegin || code >= kBionicHleThunkEnd) {
        return nullptr;
    }
    const auto offset = code - kBionicHleThunkBegin;
    if (offset % kThunkStride != 0U) return nullptr;
    const auto index = offset / kThunkStride;
    if (index >= descriptors.size()) return nullptr;
    return &descriptors[static_cast<std::size_t>(index)];
}

}  // namespace ogplay::runtime::detail
