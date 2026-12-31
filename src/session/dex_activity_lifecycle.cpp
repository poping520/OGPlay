#include "ogplay/session/dex_activity_lifecycle.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"

#include "../runtime/integration/dexvm_android/rom_input.h"
#include "../runtime/integration/dexvm_android/rom_window.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/debug/stall_diagnostics.h"
#include "ogplay/runtime/integration/apk_assets.h"

#include <algorithm>
#include <array>
#include <exception>
#include <limits>

namespace ogplay::session {
namespace {
namespace dx = runtime::dexvm;
using ActivityRequest = runtime::DexVmAndroidContext::HostActivityRequest;

constexpr std::int64_t kNanosPerFrame = 16'000'000;
constexpr std::uint64_t kMaxCatchUpMillis = 100;
constexpr std::uint64_t kCallbackBudgetNs = 2'000'000'000;
constexpr std::uint64_t kStartupBudgetNs = 10'000'000'000;

[[noreturn]] void Fail(const std::string& message) {
    throw DexActivityLifecycleError(message);
}

[[nodiscard]] std::string RenderJavaException(dx::Interpreter& vm, const dx::VmCallOutcome& outcome) {
    const auto& linker = vm.Linker();
    std::string rendered = "  exception: ";
    rendered += outcome.exception_class.IsValid() ? linker.Class(outcome.exception_class).descriptor
                                                  : "<unknown Java exception>";
    if (!outcome.exception_message.empty()) {
        rendered += "\n  message: " + outcome.exception_message;
    }
    if (!outcome.exception_stack.empty()) {
        rendered += "\n  stack trace:";
        for (const auto& entry : outcome.exception_stack) {
            rendered += "\n    at " + entry.class_descriptor + "." + entry.method_name + " (pc " +
                        std::to_string(entry.pc) + ")";
        }
    }
    return rendered + vm.DescribeThrowableCauses(outcome.exception);
}

void RequireOutcome(dx::Interpreter& vm, const dx::VmCallOutcome& outcome, const std::string& what) {
    if (!outcome.exception.IsValid()) return;
    Fail(what + " failed: uncaught Java exception\n" + RenderJavaException(vm, outcome));
}

dx::VmValue CallDirect(dx::Interpreter& vm, const char* descriptor, const char* name, const char* signature,
                       std::span<const dx::VmValue> args = {}) {
    const auto owner = vm.Linker().ResolveDescriptor(descriptor);
    const auto method = vm.Linker().FindDirectMethod(owner, name, signature);
    const auto label = std::string(descriptor) + " " + name;
    if (!method) Fail(label + " is not linked");
    const auto result = vm.Call(*method, args);
    RequireOutcome(vm, result, label);
    return result.value;
}

dx::VmValue CallOn(dx::Interpreter& vm, dx::VmObjectRef object, const char* name, const char* signature,
                   std::vector<dx::VmValue> args = {}) {
    const auto type = vm.Model().ObjectClass(object);
    const auto slot = vm.Linker().FindVtableIndex(type, name, signature);
    if (!slot) Fail(std::string(name) + " is not linked");
    args.insert(args.begin(), dx::VmValue::Ref(object));
    const auto result = vm.Call(vm.Linker().Class(type).vtable[*slot], args);
    RequireOutcome(vm, result, name);
    return result.value;
}

}  // namespace

void AttachDexApplicationThread(dx::Interpreter& vm, runtime::DexVmAndroidContext& context) {
    static_cast<void>(context);
    static_cast<void>(
        CallDirect(vm, "Ldalvik/system/CloseGuard;", "setEnabled", "(Z)V", std::array{dx::VmValue::Int(0)}));
    constexpr auto owner = "Landroid/app/ActivityThread;";
    const auto type = vm.Linker().ResolveDescriptor(owner);
    RequireOutcome(vm, vm.EnsureClassInitialized(type), "ActivityThread initialization");
    const auto thread = vm.NewIntrinsicInstance(owner);
    const auto root = vm.ProtectReferences(std::array{thread});
    static_cast<void>(CallDirect(vm, owner, "<init>", "()V", std::array{dx::VmValue::Ref(thread)}));
    static_cast<void>(
        CallDirect(vm, owner, "attach", "(Z)V", std::array{dx::VmValue::Ref(thread), dx::VmValue::Int(0)}));
    const auto handler = CallOn(vm, thread, "getHandler", "()Landroid/os/Handler;").ref;
    vm.SetIntrinsicStaticRef(owner, "sMainThreadHandler", "Landroid/os/Handler;", handler);
    static_cast<void>(CallDirect(vm, "Landroid/os/AsyncTask;", "init", "()V"));
}

void PublishDexApplication(dx::Interpreter& vm, runtime::DexVmAndroidContext& context,
                           const std::string& application_descriptor) {
    const auto app =
        CallDirect(vm, "Landroid/app/ActivityThread;", "currentApplication", "()Landroid/app/Application;").ref;
    if (!app.IsValid() || vm.Linker().Class(vm.Model().ObjectClass(app)).descriptor != application_descriptor)
        Fail("ActivityThread did not bind the manifest Application");
    const auto base = CallOn(vm, app, "getBaseContext", "()Landroid/content/Context;").ref;
    if (!base.IsValid() || vm.Model().ObjectClass(base) != vm.Linker().ResolveDescriptor("Landroid/app/ContextImpl;"))
        Fail("bound Application does not have a ContextImpl");
    const auto loader = CallOn(vm, base, "getClassLoader", "()Ljava/lang/ClassLoader;").ref;
    if (loader != vm.ClassLoaders().ApplicationLoader() && vm.Log()) {
        vm.Log()->Write(base::LogLevel::warn, "session.application", "guest replaced the application ClassLoader", {},
                        {{"application", application_descriptor},
                         {"loader_class",
                          loader.IsValid() ? vm.Linker().Class(vm.Model().ObjectClass(loader)).descriptor : "null"}},
                        {.mode = base::RateLimitMode::none});
    }
    context.application = app;
    context.application_base_context = base;
    context.application_descriptor = application_descriptor;
    const auto resources = CallOn(vm, base, "getResources", "()Landroid/content/res/Resources;").ref;
    const auto roots = vm.ProtectReferences(std::array{resources});
    const auto assets = CallOn(vm, resources, "getAssets", "()Landroid/content/res/AssetManager;").ref;
    context.singletons["resources"] = resources;
    context.application_resource_manager = runtime::ResolveResourceAssetManager(vm, context, assets);
}

DexActivityLifecycle::DexActivityLifecycle(DexActivityLifecycleBindings bindings, std::uint64_t ticks_per_frame,
                                           std::uint64_t ticks_per_second)
    : bindings_(std::move(bindings)), clock_(ticks_per_frame, ticks_per_second) {}

DexActivityLifecycle::~DexActivityLifecycle() = default;

void DexActivityLifecycle::CheckGuest() {
    bindings_.bridge->Session().RethrowAsyncFailure();
    if (const auto failure = bindings_.bridge->Threads().TakeFailure()) Fail(*failure);
    if (bindings_.check_main_thread) bindings_.check_main_thread();
}

void DexActivityLifecycle::AwaitIdle(std::uint64_t budget_ns, bool startup) {
    auto deadline = hal::Clock::SteadyTimestampNs() + budget_ns;
    const auto hard_deadline = deadline + (startup ? 2 * kStartupBudgetNs : 0);
    std::int64_t last_owner_deadline{};
    while (!runtime::AndroidMainQueueIdle(*bindings_.context)) {
        // Synchronous guest CookieManager queries can need WebKit's main queue
        // before Activity.onCreate returns. Keep that queue live during startup.
        hal::PumpWebContentEvents();
        CheckGuest();
        const auto now = hal::Clock::SteadyTimestampNs();
        if (now >= deadline) {
            // A worker may hold a lock needed by onCreate while doing a timed park
            // for a callback queued on this same Looper. Let the guest timeout run
            // and allow one callback budget to unwind, without re-entering Java.
            if (now >= hard_deadline) Fail("ROM main MessageQueue did not become idle");
            const auto until = bindings_.bridge->Vm().Monitors().BlockingOwnerDeadlineMillis(dx::kRootLifecycleToken);
            const auto uptime = bindings_.context->UptimeMillis();
            if (!until || *until <= last_owner_deadline || *until < uptime ||
                *until - uptime > static_cast<std::int64_t>((hard_deadline - now) / 1'000'000))
                Fail("ROM main MessageQueue did not become idle");
            last_owner_deadline = *until;
            const auto remaining = static_cast<std::uint64_t>(*until - uptime);
            deadline = std::min(hard_deadline, now + remaining * 1'000'000 + kCallbackBudgetNs);
            if (bindings_.logger)
                bindings_.logger->Write(base::LogLevel::warn, "session.lifecycle.startup_wait",
                                        "main Looper blocked by a timed monitor owner", {},
                                        {{"remaining_ms", std::to_string(remaining)}},
                                        {.mode = base::RateLimitMode::none});
        }
        hal::SleepPreciseNs(150'000);
    }
    CheckGuest();
}

LifecycleFrameState DexActivityLifecycle::Start() {
    if (state_ != LifecycleRunState::ready) Fail("Activity lifecycle already started");
    try {
        if (bindings_.open_surface) bindings_.open_surface();
        surface_open_ = true;
        bindings_.context->egl.pace_follows_host = realtime_;
        runtime::AttachEglSwapPacer(*bindings_.context, bindings_.bridge->Vm().ExecutionLock());
        runtime::QueueAndroidActivityRequest(
            *bindings_.context,
            {ActivityRequest::Kind::launch, bindings_.launcher_descriptor, bindings_.launcher_component_name});
        AwaitIdle(kStartupBudgetNs, true);
        previous_step_ns_ = realtime_now_ns_ ? realtime_now_ns_() : hal::Clock::SteadyTimestampNs();
        state_ = LifecycleRunState::running;
        if (bindings_.diagnostics) bindings_.diagnostics->SetLifecyclePhase("running", false);
    } catch (...) {
        if (bindings_.bridge->Vm().ExitCode()) return Stop(DexProcessStopReason::guest_exit);
        state_ = LifecycleRunState::failed;
        throw;
    }
    return State();
}

LifecycleFrameState DexActivityLifecycle::Suspend() {
    if (state_ != LifecycleRunState::running || suspended_) Fail("Activity lifecycle cannot suspend");
    CancelInput();
    const auto deadline = hal::Clock::SteadyTimestampNs() + kCallbackBudgetNs;
    runtime::QueueAndroidActivityRequest(*bindings_.context, {ActivityRequest::Kind::suspend, {}, {}});
    const auto await_idle = [&] {
        const auto now = hal::Clock::SteadyTimestampNs();
        if (now >= deadline) Fail("ROM Activity suspend exceeded its Clock deadline");
        AwaitIdle(deadline - now);
    };
    do {
        await_idle();
        // A polling queue can still have stop messages behind a traversal barrier.
        // Advance the unified clock and deliver vsync until ROM acknowledges every stop.
        runtime::AdvanceAndroidFrameClock(*bindings_.context, kNanosPerFrame);
        runtime::QueueAndroidDisplayFrame(bindings_.bridge->Vm().ExecutionLock(), *bindings_.context);
        runtime::AdvanceEglSwapPacer(*bindings_.context);
        await_idle();
    } while (!runtime::AndroidActivitiesStopped(bindings_.bridge->Vm(), *bindings_.context));
    suspended_ = true;
    if (bindings_.flush_persistent_state) bindings_.flush_persistent_state();
    return State();
}

LifecycleFrameState DexActivityLifecycle::Resume() {
    if (state_ != LifecycleRunState::running || !suspended_) Fail("Activity lifecycle cannot resume");
    runtime::QueueAndroidActivityRequest(*bindings_.context, {ActivityRequest::Kind::resume, {}, {}});
    AwaitIdle(kCallbackBudgetNs);
    runtime::QueueAndroidDisplayFrame(bindings_.bridge->Vm().ExecutionLock(), *bindings_.context);
    runtime::AdvanceEglSwapPacer(*bindings_.context);
    AwaitIdle(kCallbackBudgetNs);
    suspended_ = false;
    previous_step_ns_ = realtime_now_ns_ ? realtime_now_ns_() : hal::Clock::SteadyTimestampNs();
    producer_wait_started_ns_ = 0;
    return State();
}

void DexActivityLifecycle::SetRealtimeVideoClock(bool enabled) noexcept {
    realtime_ = enabled;
    if (bindings_.context) bindings_.context->egl.pace_follows_host = enabled;
}

void DexActivityLifecycle::QueueInput(const runtime::AndroidBoundaryInput& input) {
    if (state_ != LifecycleRunState::running || suspended_) return;
    auto event = input;
    event.device_id = event.type == runtime::AndroidBoundaryInputType::key ? runtime::kAndroidKeyboardDeviceId
                                                                           : runtime::kAndroidTouchDeviceId;
    const auto now = bindings_.context->uptime_nanos.load();
    if (auto stamped = input_timeline_.Stamp(std::move(event), now)) pending_input_.push_back(std::move(*stamped));
}

void DexActivityLifecycle::CancelInput() {
    if (state_ != LifecycleRunState::running) return;
    pending_input_.clear();
    auto& context = *bindings_.context;
    static_cast<void>(input_timeline_.Cancel(context.uptime_nanos.load()));
    auto& vm = bindings_.bridge->Vm();
    const dx::VmExecutionLockScope execution(vm.ExecutionLock());
    if (context.rom_windows)
        runtime::android_intrinsics::QueueRomWindowInput(vm, bindings_.context,
                                                         context.rom_windows->system.CancelTouch());
}

void DexActivityLifecycle::SetRealtimeTimeSourceForTesting(std::function<std::uint64_t()> now_ns) {
    realtime_now_ns_ = std::move(now_ns);
    if (state_ == LifecycleRunState::running)
        previous_step_ns_ = realtime_now_ns_ ? realtime_now_ns_() : hal::Clock::SteadyTimestampNs();
}

void DexActivityLifecycle::SetEglProducerWaitBudgetForTesting(std::uint64_t budget_ns) noexcept {
    producer_budget_ns_ = budget_ns;
    manual_producer_budget_ns_ = budget_ns;
}

void DexActivityLifecycle::SetShutdownBudgetForTesting(std::uint64_t budget_ns) noexcept {
    shutdown_budget_ns_ = budget_ns;
}

bool DexActivityLifecycle::ProducersReady(bool wait) {
    if (!producer_wait_started_ns_) producer_wait_started_ns_ = hal::Clock::SteadyTimestampNs();
    if (!runtime::EglProducersSettled(*bindings_.context, wait)) {
        // A running producer may poll native time until it moves; realtime uptime keeps
        // following host time while the step waits for it.
        static_cast<void>(FollowHostTime());
        const auto waited = hal::Clock::SteadyTimestampNs() - producer_wait_started_ns_;
        if (waited < (realtime_ ? producer_budget_ns_ : manual_producer_budget_ns_)) return false;
        runtime::ReleaseOverdueEglProducers(*bindings_.context, waited, bindings_.logger);
    }
    producer_wait_started_ns_ = 0;
    return true;
}

std::uint64_t DexActivityLifecycle::FollowHostTime() {
    // Realtime uptime follows host time, independent of the step rate; the frame-rate cap only
    // paces steps. A stalled interval catches up at most kMaxCatchUpMillis. Native sleeps of the
    // driver since the last advance already moved uptime and are netted out.
    const auto now = realtime_now_ns_ ? realtime_now_ns_() : hal::Clock::SteadyTimestampNs();
    if (!realtime_) return now;
    const auto elapsed_ns = now > previous_step_ns_ ? now - previous_step_ns_ : 0U;
    previous_step_ns_ = std::max(previous_step_ns_, now);
    runtime::AdvanceAndroidFrameClock(*bindings_.context,
                                      static_cast<std::int64_t>(std::min(elapsed_ns, kMaxCatchUpMillis * 1'000'000U)));
    return now;
}

void DexActivityLifecycle::AwaitProducers() {
    while (!ProducersReady(true))
        CheckGuest();
    CheckGuest();
}

bool DexActivityLifecycle::ReadyForFrame(bool wait_for_producers) {
    if (state_ != LifecycleRunState::running || suspended_) return true;
    try {
        CheckGuest();
        return ProducersReady(wait_for_producers);
    } catch (...) {
        if (bindings_.bridge->Vm().ExitCode()) return true;
        state_ = LifecycleRunState::failed;
        throw;
    }
}

void DexActivityLifecycle::CollectPendingFrame() {
    if (state_ != LifecycleRunState::running || suspended_) return;
    auto& context = *bindings_.context;
    // StepFrame snapshots this owner under the VM lock. WindowSystem itself is
    // thread-safe, so collecting late GPU pixels never reacquires the VM lock.
    if (frame_windows_ && context.session) {
        if (const auto frame = frame_windows_->system.ComposeIfChanged(window_revision_)) {
            if (!frame->blank) {
                defer_blank_until_ns_ = 0;
                if (frame->layers)
                    context.session->PublishLayeredFrame(frame->layers);
                else
                    context.session->PublishSharedFrame(frame->pixels);
                picture_shown_ = true;
                if (!reported_borrow_ && frame->borrowed_egl && bindings_.logger) {
                    reported_borrow_ = true;
                    bindings_.logger->Write(base::LogLevel::info, "runtime.window.compose",
                                            "borrowed full-screen EGL window pixels");
                }
                posted_frame_ = true;
                blank_frame_ = false;
            } else if (frame->opening && picture_shown_) {
                // Like API 19 WMS, the outgoing Activity's picture stays until the next one has drawn.
                // Any window or visibility change is a new revision, so this is judged again then.
            } else if (posted_frame_ && !blank_frame_) {
                if (defer_blank_until_ns_ && hal::Clock::SteadyTimestampNs() < defer_blank_until_ns_) {
                    // Retry even if no layer changes before expiry. Never delay real pixels, including black.
                    window_revision_ = std::numeric_limits<std::uint64_t>::max();
                    return;
                }
                defer_blank_until_ns_ = 0;
                context.session->PublishBlankFrame(255U);
                blank_frame_ = true;
            }
        }
    }
}

void DexActivityLifecycle::RecomposeFrame(std::uint64_t defer_blank_until_ns) noexcept {
    defer_blank_until_ns_ = defer_blank_until_ns;
    // WindowSystem revisions only grow, so this never equals a live revision.
    window_revision_ = std::numeric_limits<std::uint64_t>::max();
    blank_frame_ = false;
    // The GPU path or a surface rebuild replaced what the window showed.
    picture_shown_ = false;
}

LifecycleFrameState DexActivityLifecycle::StepFrame() {
    if (state_ != LifecycleRunState::running) Fail("Activity lifecycle is not running");
    if (suspended_) return State();
    auto& vm = bindings_.bridge->Vm();
    auto& context = *bindings_.context;
    try {
        CheckGuest();
        AwaitProducers();
        // Manual stepping keeps one fixed frame period per step.
        const auto now = FollowHostTime();
        if (!realtime_) runtime::AdvanceAndroidFrameClock(context, kNanosPerFrame);
        bool media_tick{};
        {
            const dx::VmExecutionLockScope execution(vm.ExecutionLock());
            frame_windows_ = context.rom_windows;
            for (const auto& input : pending_input_)
                runtime::android_intrinsics::DispatchRomWindowInput(vm, bindings_.context, input);
            pending_input_.clear();
            media_tick = !context.audio_tracks.empty() || !context.media_players.empty() ||
                         !context.sound_pools.empty() || !context.surface_textures.empty();
        }
        if (media_tick) runtime::QueueAndroidMediaTick(context);
        if (display_pacer_.PeriodNs() != context.frame_period_ns)
            display_pacer_ = hal::FramePacer{context.frame_period_ns};
        const bool display_frame = !realtime_ || display_pacer_.TryClaim(now);
        if (display_frame && !realtime_) runtime::AdvanceEglSwapPacer(context);
        if (!realtime_) AwaitIdle(kCallbackBudgetNs);
        if (display_frame) {
            runtime::QueueAndroidDisplayFrame(vm.ExecutionLock(), context);
        }
        if (!realtime_) AwaitIdle(kCallbackBudgetNs);
        if (!realtime_) AwaitProducers();
        clock_.AdvanceFrames(1);
        ++frame_;
        CollectPendingFrame();
        // Lease the completed frame before allowing the producer to replace it.
        // SDL present can then overlap production of the next display frame.
        if (display_frame && realtime_) runtime::AdvanceEglSwapPacer(context);
    } catch (...) {
        if (vm.ExitCode()) return Stop(DexProcessStopReason::guest_exit);
        state_ = LifecycleRunState::failed;
        throw;
    }
    return State();
}

LifecycleFrameState DexActivityLifecycle::Stop(DexProcessStopReason reason) {
    if (stop_completed_) return State();
    auto& context = *bindings_.context;
    auto& vm = bindings_.bridge->Vm();
    auto& session = bindings_.bridge->Session();
    std::exception_ptr failure;
    const auto attempt = [&](const auto& action) {
        try {
            action();
        } catch (...) {
            if (!failure) failure = std::current_exception();
        }
    };
    const bool live = !runtime::SessionExitRequested(context) && !vm.ExitCode() && !session.NativeExitCode();
    if (bindings_.diagnostics) bindings_.diagnostics->SetLifecyclePhase("teardown.guest_callbacks", true);
    if (live && reason == DexProcessStopReason::host_shutdown && state_ == LifecycleRunState::running) {
        attempt([&] {
            const auto deadline = hal::Clock::SteadyTimestampNs() + shutdown_budget_ns_;
            vm.SetDefaultExecutionDeadline(deadline);
            runtime::ShutdownEglSwapPacer(context);
            if (!suspended_) CancelInput();
            runtime::QueueAndroidActivityRequest(context, {ActivityRequest::Kind::shutdown, {}, {}});
            auto last_ns = hal::Clock::SteadyTimestampNs();
            const auto check_deadline = [&](std::uint64_t now) {
                if (now < deadline) return;
                if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented("session.lifecycle.cleanup_timeout", 0);
                Fail("ROM Activity shutdown exceeded its Clock deadline");
            };
            for (;;) {
                if (vm.ExitCode() || session.NativeExitCode()) break;
                const auto now = hal::Clock::SteadyTimestampNs();
                check_deadline(now);
                try {
                    CheckGuest();
                } catch (const dx::DexVmError& error) {
                    if (vm.ExitCode() || session.NativeExitCode()) break;
                    if (error.Reason() == dx::DexVmErrorReason::budget_exhausted)
                        check_deadline(hal::Clock::SteadyTimestampNs());
                    throw;
                } catch (...) {
                    if (vm.ExitCode() || session.NativeExitCode()) break;
                    throw;
                }
                check_deadline(hal::Clock::SteadyTimestampNs());
                if (runtime::TryBeginAndroidProcessStop(context)) break;
                runtime::AdvanceAndroidFrameClock(context, static_cast<std::int64_t>(now - last_ns));
                last_ns = now;
                runtime::QueueAndroidDisplayFrame(vm.ExecutionLock(), context);
                hal::SleepPreciseNs(1'000'000);
            }
        });
    }
    context.process_stopping = true;
    if (bindings_.diagnostics) bindings_.diagnostics->SetLifecyclePhase("teardown.thread_join", true);
    if (bindings_.finalize_guest) attempt(bindings_.finalize_guest);
    attempt([] { hal::PumpWebContentEvents(); });
    if (bindings_.flush_persistent_state) attempt(bindings_.flush_persistent_state);
    if (surface_open_ && bindings_.close_surface) attempt(bindings_.close_surface);
    if (surface_open_) runtime::DetachEglSwapPacer(context, vm.ExecutionLock());
    surface_open_ = false;
    stop_completed_ = true;
    if (bindings_.diagnostics) bindings_.diagnostics->SetLifecyclePhase("teardown.complete", false);
    if (failure || state_ == LifecycleRunState::failed || reason == DexProcessStopReason::runtime_failure)
        state_ = LifecycleRunState::failed;
    else
        state_ = LifecycleRunState::stopped;
    if (failure) std::rethrow_exception(failure);
    return State();
}

LifecycleFrameState DexActivityLifecycle::State() const {
    return {state_, frame_, clock_.Ticks()};
}

std::uint64_t DexActivityLifecycle::TicksPerSecond() const noexcept {
    return clock_.TicksPerSecond();
}
}  // namespace ogplay::session
