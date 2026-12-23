#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <memory>
#include <thread>
#include <span>
#include <vector>

#include "ogplay/hal/clock.h"
#include "ogplay/runtime/boundary/boundary_symbol.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/core/boundary_binding.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/modules/egl/egl_exports.h"
#include "runtime/boundary/modules/gles1/gles1_dispatch.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/services/graphics_boundary_context.h"

namespace ogplay::base {
class CapabilityLedger;
}

namespace ogplay::gles {
class AsyncAngleReadback;
}

namespace ogplay::runtime {

struct EglBoundaryContext final {
    GraphicsBoundaryContext& graphics;
    GlApiRouting& api_routing;
    std::span<const BionicHleSymbol> symbols;
    std::span<const detail::HleThunkDescriptor> descriptors;
    detail::AndroidBoundaryGles1State& gles1_state;
    detail::AndroidBoundaryGles1DrawState& gles1_draw;
    detail::AndroidBoundaryGles1LegacyState& gles1_legacy;
    void* native_window_owner{};
    base::CapabilityLedger* ledger{};
    std::optional<AndroidSurfaceWindow> (*native_window_geometry)(void*, memory::GuestAddress){};
    void (*surface_buffer_queued)(void*, memory::GuestAddress, const AndroidSurfaceWindow&){};
    bool (*publish_surface_pixels)(void*, memory::GuestAddress, const AndroidSurfaceWindow&,
                                   std::shared_ptr<video::VideoFrame>){};
    bool (*connect_window)(void*, memory::GuestAddress, const AndroidSurfaceWindow&){};
    void (*disconnect_window)(void*, memory::GuestAddress, const AndroidSurfaceWindow&){};
    bool (*pace_window_swap)(void*, std::uint32_t surface){};
    std::uint64_t frame_period_ns{};
    // Realtime sessions may publish window swaps from fenced PBO readback; manual stepping keeps
    // the synchronous readback so each step composes the frame it produced.
    bool async_present_readback{};
    gles::EglDisplayMode display_mode{gles::EglDisplayMode::headless};
    std::shared_ptr<DirectPresentation> direct_presentation;
    std::uint64_t (*certify_presentation)(void*, memory::GuestAddress, std::uint32_t, std::uint32_t){};
    // Set only when the simulated driver has EGL_NV_system_time.
    std::function<std::uint64_t()> nv_system_time_ns{};
};

class EglModule final {
public:
    EglModule(BoundaryCallServices& calls, EglBoundaryContext& context) noexcept;
    ~EglModule();
    [[nodiscard]] BoundaryCallServices& CallServices() noexcept;
    void RetireGuestGraphics() noexcept;
    [[nodiscard]] gles::AngleFrame* CurrentFrameForHostThread(std::thread::id host_thread,
                                                              std::string_view operation = {});
    // A context bound to a pbuffer beside another guest context never reaches a swap that submits its work.
    [[nodiscard]] gles::AngleFrame* UnswappedFrameForHostThread(std::thread::id host_thread);
    void ActivateStateForHostThread(std::thread::id host_thread);
    [[nodiscard]] std::string QueryStringValue(std::uint32_t name);
    void ReleaseThreadState(std::uint64_t tid);
    void LatchError(std::uint64_t thread_id, std::uint32_t error);

#define OGPLAY_DECLARE_EGL(name, id, count, method) std::uint32_t method(const A32CallFrame& call);
    OGPLAY_EGL_BOUNDARY_EXPORTS(OGPLAY_DECLARE_EGL)
    OGPLAY_GLES_IMAGE_EXPORTS(OGPLAY_DECLARE_EGL)
#undef OGPLAY_DECLARE_EGL

#define OGPLAY_DECLARE_EGL_API19(name, id, count, method) BoundaryResult method(const A32CallFrame& call);
    OGPLAY_EGL_API19_EXPORTS(OGPLAY_DECLARE_EGL_API19)
#undef OGPLAY_DECLARE_EGL_API19

private:
    BoundaryResult SurfaceExtension(const A32CallFrame& call, bool presentation);
    void PaceWindowSwap(const A32CallFrame& call);
    [[nodiscard]] std::optional<AndroidSurfaceWindow> WindowGeometry(memory::GuestAddress window) const;

    class SurfaceReadbackPool;
    std::shared_ptr<SurfaceReadbackPool> surface_readbacks_;

    // Window and logical size one asynchronous readback pipeline publishes to.
    struct PresentationTarget final {
        memory::GuestAddress window;
        AndroidSurfaceWindow geometry;
        std::uint32_t width{}, height{}, factor{1U};

        [[nodiscard]] bool Same(const PresentationTarget& other) const noexcept {
            return window == other.window && geometry.identity == other.geometry.identity &&
                   geometry.generation == other.geometry.generation && geometry.width == other.geometry.width &&
                   geometry.height == other.geometry.height && width == other.width && height == other.height &&
                   factor == other.factor;
        }
    };

    struct SurfacePresentation final {
        PresentationTarget target;
        std::shared_ptr<gles::AsyncAngleReadback> readback;
    };

    void PublishPresentation(const PresentationTarget& target, std::vector<std::uint8_t> rgba8) noexcept;
    static void RetirePresentation(std::shared_ptr<SurfacePresentation> presentation);
    BoundaryResult SystemClock(const A32CallFrame& call, bool frequency);

    struct ThreadState final {
        std::uint32_t error{0x3000U};
        std::uint32_t bound_api{0x30A0U};
        std::uint32_t display{};
        std::uint32_t draw_surface{};
        std::uint32_t read_surface{};
        std::uint32_t context{};
    };

    struct ContextState final {
        std::uint32_t display{};
        std::uint32_t config{};
        std::uint32_t client_version{2U};
        std::uint32_t share_context{};
        std::optional<std::uint64_t> current_thread;
        std::optional<std::thread::id> current_host_thread;
        std::uint32_t current_draw_surface{};
        std::uint32_t current_bound_surface{};
        std::unique_ptr<gles::AngleFrame> frame;
        std::uint32_t share_group{};
        bool viewport_initialized{};
        bool capabilities_reported{};
        GuestGlContext guest_state;
        std::unique_ptr<detail::AndroidBoundaryGles1State> gles1_state;
        detail::AndroidBoundaryGles1DrawState gles1_draw;
        detail::AndroidBoundaryGles1LegacyState gles1_legacy;
        bool destroy_pending{};
    };

    enum class SurfaceKind : std::uint8_t { window, pbuffer };

    struct SurfaceState final {
        std::uint32_t display{};
        std::uint32_t config{};
        SurfaceKind kind{SurfaceKind::window};
        std::uint32_t width{};
        std::uint32_t height{};
        std::uint32_t swap_interval{1U};
        std::uint32_t current_count{};
        bool destroy_pending{};
        std::shared_ptr<gles::EglSurfaceResources> backing{};
        std::uint32_t texture_format{0x305CU};
        bool mipmap{};
        std::uint32_t mipmap_level{};
        memory::GuestAddress native_window{};
        std::optional<AndroidSurfaceWindow> window_connection{};
        std::optional<std::int64_t> presentation_time_ns{};
        hal::FramePacer pacer{};
        std::shared_ptr<SurfacePresentation> presentation{};
    };

    template <std::uint16_t FunctionId>
    std::uint32_t ExecuteExport(const A32CallFrame& call);

    void ClearError(std::uint64_t tid);
    void SetError(std::uint64_t thread_id, std::uint32_t error);
    [[nodiscard]] std::uint32_t TakeError(std::uint64_t thread_id);
    [[nodiscard]] std::uint32_t PublishQueryString(std::uint32_t name, std::uint64_t thread_id);
    [[nodiscard]] std::uint32_t ResolveProcAddress(GuestCString name, std::uint64_t thread_id) const;
    void CollectRetiredObjectsLocked();
    void UpdateUnswappedLocked();
    void SaveActiveStateLocked();
    void RestoreStateLocked(std::uint32_t handle);
    [[nodiscard]] bool IsConfig(std::uint32_t handle);
    [[nodiscard]] bool IsConfigLocked(std::uint32_t handle);
    [[nodiscard]] std::uint32_t ConfigAttributeLocked(std::uint32_t handle, std::uint32_t attribute);
    void EnsureNativeDisplayLocked();

    BoundaryCallServices& calls_;
    EglBoundaryContext& context_;
    std::mutex mutex_;
    std::shared_ptr<gles::EglDisplayResources> native_display_;
    std::map<std::uint32_t, gles::EglHandle> syncs_, images_;
    std::uint32_t next_sync_{1U}, next_image_{1U};
    void RetireExtensionsLocked() noexcept;
    std::vector<std::int32_t> ReadAttributes(GuestPtr<std::int32_t> address, std::uint64_t tid);
    std::string GuestExtensionsLocked();
    std::map<std::uint64_t, ThreadState> threads_;
    std::map<std::uint32_t, ContextState> contexts_;
    std::map<std::uint32_t, SurfaceState> surfaces_;
    std::uint64_t display_refs_{};

    bool InitializedLocked() const { return display_refs_ != 0; }

    auto LiveSurfaceLocked(std::uint32_t handle) {
        auto it = surfaces_.find(handle);
        return it != surfaces_.end() && it->second.destroy_pending ? surfaces_.end() : it;
    }

    auto LiveContextLocked(std::uint32_t handle) {
        auto it = contexts_.find(handle);
        return it != contexts_.end() && it->second.destroy_pending ? contexts_.end() : it;
    }
    bool strings_mapped_{};
    std::uint32_t next_surface_{3U};
    std::uint32_t next_context_{4U};
    std::uint32_t active_shadow_context_{};
    std::atomic<bool> guest_graphics_retired_{false};
    std::atomic<bool> has_unswapped_context_{false};
};

}  // namespace ogplay::runtime
