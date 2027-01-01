#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/hal/clock.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "ogplay/session/android_input_mapping.h"
#include "ogplay/session/lifecycle.h"

namespace ogplay::runtime {
struct RomWindowState;
}

namespace ogplay::session {

enum class DexProcessStopReason : std::uint8_t {
    host_shutdown,
    guest_exit,
    runtime_failure,
};

void AttachDexApplicationThread(runtime::dexvm::Interpreter& vm, runtime::DexVmAndroidContext& context);
void PublishDexApplication(runtime::dexvm::Interpreter& vm, runtime::DexVmAndroidContext& context,
                           const std::string& application_descriptor);

struct DexActivityLifecycleBindings final {
    runtime::DexVmGuestBridge* bridge{};
    std::shared_ptr<runtime::DexVmAndroidContext> context;
    std::string launcher_descriptor;
    std::string launcher_component_name;
    std::function<void()> open_surface;
    std::function<void()> close_surface;
    std::function<void()> finalize_guest;
    std::function<void()> check_main_thread;
    std::function<void()> flush_persistent_state;
    std::shared_ptr<runtime::debug::DiagnosticState> diagnostics;
    base::Logger* logger{};
};

class DexActivityLifecycleError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class DexActivityLifecycle final {
public:
    DexActivityLifecycle(DexActivityLifecycleBindings bindings, std::uint64_t ticks_per_frame = 1'000,
                         std::uint64_t ticks_per_second = 60'000);
    ~DexActivityLifecycle();
    DexActivityLifecycle(const DexActivityLifecycle&) = delete;
    DexActivityLifecycle& operator=(const DexActivityLifecycle&) = delete;

    [[nodiscard]] LifecycleFrameState Start();
    [[nodiscard]] LifecycleFrameState Suspend();
    [[nodiscard]] LifecycleFrameState Resume();
    [[nodiscard]] LifecycleFrameState StepFrame();
    // Optionally wait one bounded producer slice. A timeout still follows realtime uptime.
    [[nodiscard]] bool ReadyForFrame(bool wait_for_producers = false);
    // Host-only collection of changed window pixels; no Clock, callbacks or swap release.
    void CollectPendingFrame();
    // The next collection recomposes unchanged windows, e.g. after the GPU path returns the window.
    // During surface recreation, optionally defer only the synthetic empty-layer background.
    void RecomposeFrame(std::uint64_t defer_blank_until_ns = 0) noexcept;
    void SetRealtimeVideoClock(bool enabled) noexcept;
    void SetEglProducerWaitBudgetForTesting(std::uint64_t budget_ns) noexcept;
    // Budget for the ROM pause/stop callbacks of a suspend or host shutdown.
    void SetStopBudgetForTesting(std::uint64_t budget_ns) noexcept;
    // Replaces the host steady time read by realtime steps.
    void SetRealtimeTimeSourceForTesting(std::function<std::uint64_t()> now_ns);
    void QueueInput(const runtime::AndroidBoundaryInput& input);
    void CancelInput();
    [[nodiscard]] LifecycleFrameState Stop(DexProcessStopReason reason = DexProcessStopReason::host_shutdown);
    [[nodiscard]] LifecycleFrameState State() const;
    [[nodiscard]] std::uint64_t TicksPerSecond() const noexcept;

private:
    [[nodiscard]] bool IdleBy(std::uint64_t deadline_ns);
    void AwaitIdle(std::uint64_t budget_ns, bool startup = false);
    // False once a realtime session goes on without waiting for a slow suspend or resume.
    [[nodiscard]] bool SettleSwitch(std::uint64_t deadline_ns, std::string_view transition);
    void CheckGuest();
    void AwaitProducers();
    bool ProducersReady(bool wait);
    std::uint64_t FollowHostTime();

    DexActivityLifecycleBindings bindings_;
    std::shared_ptr<runtime::RomWindowState> frame_windows_;
    std::vector<runtime::AndroidBoundaryInput> pending_input_;
    AndroidInputTimeline input_timeline_;
    hal::FixedStepClock clock_;
    hal::FramePacer display_pacer_;
    LifecycleRunState state_{LifecycleRunState::ready};
    std::uint64_t frame_{}, window_revision_{}, producer_wait_started_ns_{};
    // Android never holds the UI for its GL thread. Realtime steps release a producer that renders
    // without swapping (paused render loops, long loading frames) after a quarter second, so the
    // host keeps running; manual steps keep a long budget for deterministic captures.
    std::uint64_t producer_budget_ns_{250'000'000}, manual_producer_budget_ns_{30'000'000'000};
    std::uint64_t stop_budget_ns_{10'000'000'000};  // API 19 ActivityStack.STOP_TIMEOUT
    bool surface_open_{}, suspended_{}, realtime_{true}, stop_completed_{};
    std::uint64_t defer_blank_until_ns_{};
    bool posted_frame_{}, blank_frame_{}, reported_borrow_{};
    bool picture_shown_{};  // the host window still shows the last posted picture
};

}  // namespace ogplay::session
