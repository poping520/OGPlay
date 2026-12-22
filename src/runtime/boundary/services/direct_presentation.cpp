#include "ogplay/runtime/boundary/direct_presentation.h"
#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "ogplay/hal/clock.h"

#include <algorithm>

namespace ogplay::runtime {
namespace {
// A producer that stalls mid-handoff must swap steadily for longer before the next attempt.
constexpr std::uint32_t kStallBackoff = 4;
constexpr std::uint32_t kMaximumSteadySwaps = 192;
}  // namespace

DirectPresentation::DirectPresentation(std::shared_ptr<hal::NativeWindow> window, base::Logger& logger, Present present,
                                       std::function<void()> retire)
    : DirectPresentation(std::move(window), logger, std::move(present), std::move(retire), Handoff{}) {}

DirectPresentation::DirectPresentation(std::shared_ptr<hal::NativeWindow> window, base::Logger& logger, Present present,
                                       std::function<void()> retire, Handoff handoff)
    : window_(std::move(window)), logger_(logger), present_(std::move(present)), retire_(std::move(retire)),
      handoff_(std::move(handoff)), required_swaps_(handoff_.steady_swaps) {
    if (!handoff_.now) handoff_.now = [] { return hal::Clock::SteadyTimestampNs(); };
    logger_.Write(base::LogLevel::info, "runtime.present.eligibility", "CPU frames required", {},
                  {{"reason", "awaiting_eligible_egl_producer"}}, {.mode = base::RateLimitMode::none});
}

void DirectPresentation::Transition(State next, std::string reason) {
    if (state_ == next) return;
    const auto name = [](State state) {
        switch (state) {
        case State::cpu: return "cpu";
        case State::requesting: return "requesting_gpu";
        case State::gpu: return "gpu";
        case State::returning: return "waiting_cpu_frame";
        }
        return "unknown";
    };
    logger_.Write(base::LogLevel::info, "runtime.present.transition", "presentation path changed", {},
                  {{"from", name(state_)}, {"to", name(next)}, {"reason", reason}, {"generation", epoch_}},
                  {.mode = base::RateLimitMode::none});
    state_ = next;
}

bool DirectPresentation::SteadyProducer(const std::shared_ptr<gles::EglSurfaceResources>& source, std::uint64_t scene,
                                        std::uint64_t holder, std::uint64_t now) {
    const bool continues = steady_count_ && steady_source_.lock() == source && steady_scene_ == scene &&
                           steady_holder_ == holder && now - last_swap_ns_ <= handoff_.steady_gap_ns;
    steady_source_ = source;
    steady_scene_ = scene;
    steady_holder_ = holder;
    steady_count_ = continues ? std::min(steady_count_ + 1, kMaximumSteadySwaps) : 1;
    return steady_count_ >= required_swaps_;
}

void DirectPresentation::SetConsumer(std::string reason) {
    std::scoped_lock lock(mutex_);
    if (reason == consumer_) return;
    consumer_ = std::move(reason);
    failed_ = false;
    ++epoch_;
    if (!consumer_.empty() && state_ != State::cpu) {
        fallback_ = consumer_;
        Transition(State::returning, fallback_);
    }
}

void DirectPresentation::RequestReadback(bool fallback) {
    readback_requested_ = true;
    if (fallback && !capture_fallback_.exchange(true)) {
        std::scoped_lock lock(mutex_);
        ++epoch_;
        fallback_ = "capture_timeout";
        if (state_ != State::cpu) Transition(State::returning, fallback_);
        logger_.Write(base::LogLevel::warn, "runtime.present.capture", "capture requires a temporary CPU frame", {},
                      {{"reason", "on_demand_readback_timeout"}}, {.mode = base::RateLimitMode::none});
    }
}

void DirectPresentation::SetFrameHandler(std::function<void(std::uint32_t, std::uint32_t, std::uint64_t)> handler) {
    frame_handler_ = std::move(handler);
}

void DirectPresentation::FramePresented(std::uint32_t width, std::uint32_t height, std::uint64_t sequence) {
    if (frame_handler_) frame_handler_(width, height, sequence);
    if (freeze_capture_.load())
        logger_.Write(base::LogLevel::info, "runtime.present.capture_frame", "frozen GPU frame presented", {},
                      {{"sequence", sequence}, {"steady_ns", hal::Clock::SteadyTimestampNs()}},
                      {.mode = base::RateLimitMode::none});
}

void DirectPresentation::SetCaptureHandler(std::function<void(AndroidBoundaryFrame)> handler) {
    capture_handler_ = std::move(handler);
}

void DirectPresentation::FrameCaptured(AndroidBoundaryFrame frame) {
    logger_.Write(base::LogLevel::info, "runtime.present.capture_frame", "source pixels ready", {},
                  {{"sequence", frame.sequence}, {"steady_ns", hal::Clock::SteadyTimestampNs()}},
                  {.mode = base::RateLimitMode::none});
    if (capture_handler_) capture_handler_(std::move(frame));
    CaptureReady();
}

void DirectPresentation::SetOverlay(std::shared_ptr<const gles::PresentationOverlay> overlay) {
    std::scoped_lock lock(mutex_);
    overlay_ = std::move(overlay);
}

bool DirectPresentation::TryPresent(std::shared_ptr<gles::EglDisplayResources> display,
                                    const std::shared_ptr<gles::EglSurfaceResources>& source, std::uint64_t scene,
                                    std::uint64_t holder, std::uint32_t factor) {
    std::shared_ptr<const gles::PresentationOverlay> overlay;
    std::uint64_t epoch;
    {
        std::scoped_lock lock(mutex_);
        const auto now = state_ == State::gpu ? 0 : handoff_.now();
        std::string reason = consumer_;
        if (reason.empty() && capture_fallback_.load()) reason = "capture_timeout";
        if (reason.empty() && factor != 1) reason = "supersampling";
        if (reason.empty() && !present_ && display && !display->WindowCapable()) reason = "backend_not_window_capable";
        if (reason.empty() && !scene) reason = "composition_not_single_opaque_egl";
        if (failed_ &&
            (scene != failed_scene_ || holder != failed_holder_ || window_->SurfaceGeneration() != failed_hardware_))
            failed_ = false;
        if (reason.empty() && failed_) reason = "host_presenter_error";
        if (!reason.empty()) {
            steady_count_ = 0;
            if (state_ != State::gpu) last_swap_ns_ = now;
            if (cpu_reason_ != reason) {
                cpu_reason_ = reason;
                logger_.Write(base::LogLevel::info, "runtime.present.eligibility", "CPU frames required", {},
                              {{"reason", reason}, {"generation", epoch_}}, {.mode = base::RateLimitMode::none});
            }
            if (state_ != State::cpu) {
                fallback_ = reason;
                Transition(State::returning, reason);
            }
            return false;
        }
        cpu_reason_.clear();
        const bool steady = state_ != State::cpu || SteadyProducer(source, scene, holder, now);
        if (state_ != State::gpu) last_swap_ns_ = now;
        if (state_ == State::returning || window_->Returning()) return false;
        if (state_ == State::gpu &&
            (scene != certified_scene_ || holder != certified_holder_ || epoch_ != certified_epoch_)) {
            fallback_ = "certification_generation_changed";
            Transition(State::returning, fallback_);
            return false;
        }
        if (!steady) return false;
        window_->Request();
        producer_ = source;
        if (state_ == State::cpu) {
            shown_ = false;
            Transition(State::requesting, "certified_single_opaque_egl");
        }
        presenting_ = true;
        epoch = epoch_;
        overlay = overlay_;
    }
    try {
        static const gles::PresentationOverlay empty;
        bool success;
        if (present_)
            success = present_(display, source, overlay ? *overlay : empty);
        else {
            if (!presenter_)
                presenter_ = gles::WindowPresenter::Create(std::move(display), window_, [this] { ++presented_; });
            success = presenter_->Present(source, overlay ? *overlay : empty);
        }
        if (!success) {
            // A failed UI handoff follows the same latched CPU fallback as an EGL failure.
            window_->RethrowPreparationFailure();
            std::scoped_lock lock(mutex_);
            presenting_ = false;
            if (state_ == State::gpu) {
                fallback_ = "native_surface_unavailable";
                Transition(State::returning, fallback_);
            }
            return false;
        }
        if (present_) ++presented_;
        std::scoped_lock lock(mutex_);
        presenting_ = false;
        shown_ = true;
        steady_count_ = 0;
        required_swaps_ = handoff_.steady_swaps;
        if (epoch != epoch_ || !consumer_.empty()) {
            fallback_ = "consumer_generation_changed";
            Transition(State::returning, fallback_);
            return false;
        }
        const auto hardware = window_->SurfaceGeneration();
        if (hardware_generation_ != hardware) {
            logger_.Write(base::LogLevel::info, "runtime.present.surface", "native surface rebuilt", {},
                          {{"generation", hardware}, {"reason", "native_window_generation_changed"}},
                          {.mode = base::RateLimitMode::none});
            hardware_generation_ = hardware;
        }
        certified_scene_ = scene;
        certified_holder_ = holder;
        certified_epoch_ = epoch;
        Transition(State::gpu, "first_gpu_present_succeeded");
        return true;
    } catch (const std::exception& error) {
        std::scoped_lock lock(mutex_);
        presenting_ = false;
        fallback_ = error.what();
        failed_ = true;
        failed_scene_ = scene;
        failed_holder_ = holder;
        failed_hardware_ = window_->SurfaceGeneration();
        Transition(State::returning, fallback_);
        return false;
    }
}

void DirectPresentation::InvalidateCertification() {
    std::scoped_lock lock(mutex_);
    ++epoch_;
    fallback_ = "composition_generation_changed_during_present";
    if (state_ != State::cpu) Transition(State::returning, fallback_);
}

void DirectPresentation::ProducerRetired(const std::shared_ptr<gles::EglSurfaceResources>& source) {
    {
        std::scoped_lock lock(mutex_);
        if (state_ == State::cpu || !source || producer_.lock() != source) return;
        ++epoch_;
        fallback_ = "egl_producer_retired";
        Transition(State::returning, fallback_);
    }
    // Same completion as a CPU swap: the destroying thread retires the host output.
    CpuFrameReady();
}

bool DirectPresentation::NeedsCpuFrame() const {
    std::scoped_lock lock(mutex_);
    return state_ == State::returning;
}

void DirectPresentation::CpuFrameReady() {
    std::unique_lock lock(mutex_);
    if (state_ != State::returning) return;
    // The GL owner serializes swaps. Keep the window in returning while DXGI may
    // synchronously dispatch messages to a UI thread querying this state.
    retiring_ = true;
    lock.unlock();
    if (presenter_)
        presenter_->Retire();
    else if (retire_)
        retire_();
    lock.lock();
    retiring_ = false;
    window_->ReturnToCpu();
    Transition(State::cpu, fallback_);
}

bool DirectPresentation::ReclaimStalledHandoff() {
    std::scoped_lock lock(mutex_);
    if (state_ != State::requesting && state_ != State::returning) return false;
    if (shown_ || presenting_ || retiring_ || handoff_.now() - last_swap_ns_ <= handoff_.stall_ns) return false;
    // Without a successful present the only output that can exist is one prepared on this
    // owner; other platforms attach and present inside the GL thread's own call.
    if (presenter_)
        presenter_->Retire();
    else if (retire_)
        retire_();
    window_->ReturnToCpu();
    required_swaps_ = std::min(required_swaps_ * kStallBackoff, kMaximumSteadySwaps);
    steady_count_ = 0;
    Transition(State::cpu, "producer_stalled_before_first_gpu_present");
    return true;
}

bool DirectPresentation::OwnsWindow() const {
    std::scoped_lock lock(mutex_);
    return state_ != State::cpu || window_->Returning();
}
}  // namespace ogplay::runtime
