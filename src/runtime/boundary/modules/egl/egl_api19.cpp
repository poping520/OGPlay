#include "runtime/boundary/modules/egl/egl_module.h"

#include <bit>
#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"

namespace ogplay::runtime {

BoundaryResult EglModule::SurfaceExtension(const A32CallFrame& call, const bool presentation) {
    std::scoped_lock lock(mutex_);
    auto& error = threads_[call.ThreadId()].error;
    error = 0x3000U;
    if (call.Argument(0) != 1U) {
        error = 0x3008U;
        return 0U;
    }
    if (!InitializedLocked()) {
        error = 0x3001U;
        return 0U;
    }
    const auto surface = LiveSurfaceLocked(call.Argument(1));
    if (surface == surfaces_.end() || surface->second.display != call.Argument(0)) {
        error = 0x300DU;
        return 0U;
    }
    if (presentation) {
        // 4.4 eglApi.cpp validates display/surface, sets the window timestamp
        // and returns TRUE (including when the native window rejects it).
        // This is metadata for the producer, not a host sleep/deadline.
        const auto bits =
            static_cast<std::uint64_t>(call.Argument(2)) | (static_cast<std::uint64_t>(call.Argument(3)) << 32U);
        surface->second.presentation_time_ns = std::bit_cast<std::int64_t>(bits);
        return 1U;
    }
    // ANGLE has no guest lock-surface backing. As in 4.4, an absent driver
    // entry returns FALSE/BAD_DISPLAY; the attribute pointer is not read.
    if (context_.ledger) context_.ledger->RecordUnimplemented("runtime.egl_api19_exports", call.LinkRegister());
    if (calls_.logger)
        calls_.logger->Write(base::LogLevel::error, "guest.egl", "EGL lock surface driver entry is unavailable",
                             {.guest_thread = call.ThreadId()});
    error = 0x3008U;
    return 0U;
}

BoundaryResult EglModule::LockSurface(const A32CallFrame& call) {
    return SurfaceExtension(call, false);
}

BoundaryResult EglModule::UnlockSurface(const A32CallFrame& call) {
    return SurfaceExtension(call, false);
}

BoundaryResult EglModule::PresentationTime(const A32CallFrame& call) {
    return SurfaceExtension(call, true);
}

BoundaryResult EglModule::SystemClock(const A32CallFrame& call, const bool frequency) {
    if (context_.nv_system_time_ns) {
        SetError(call.ThreadId(), 0x3000U);
        return BoundaryResult::Wide(frequency ? UINT64_C(1000000000) : context_.nv_system_time_ns());
    }
    // As in 4.4, a driver without the extension quietly returns 0/BAD_DISPLAY;
    // engines probe this on every device and fall back to the system clock.
    SetError(call.ThreadId(), 0x3008U);
    return BoundaryResult::Wide(0U);
}

BoundaryResult EglModule::GetSystemTimeFrequency(const A32CallFrame& call) {
    return SystemClock(call, true);
}

BoundaryResult EglModule::GetSystemTime(const A32CallFrame& call) {
    return SystemClock(call, false);
}

}  // namespace ogplay::runtime
