#pragma once

#include "ogplay/gles/window_presenter.h"
#include "ogplay/base/logger.h"
#include <atomic>
#include <mutex>
#include <string>

namespace ogplay::runtime {
struct AndroidBoundaryFrame;
// Shared by the frontend and the EGL boundary. Certification is supplied by
// the compositor; owned/shared CPU frame storage is deliberately irrelevant.
class DirectPresentation final {
public:
    using Present =
        std::function<bool(const std::shared_ptr<gles::EglDisplayResources>&,
                           const std::shared_ptr<gles::EglSurfaceResources>&, const gles::PresentationOverlay&)>;
    explicit DirectPresentation(std::shared_ptr<hal::NativeWindow> window, base::Logger& logger, Present present = {},
                                std::function<void()> retire = {});
    void SetConsumer(std::string reason);
    void SetOverlay(std::shared_ptr<const gles::PresentationOverlay> overlay);
    bool TryPresent(std::shared_ptr<gles::EglDisplayResources> display,
                    const std::shared_ptr<gles::EglSurfaceResources>& source, std::uint64_t scene, std::uint64_t holder,
                    std::uint32_t factor);
    bool NeedsCpuFrame() const;
    void RequestReadback(bool fallback = false);

    bool TakeReadbackRequest() noexcept { return readback_requested_.exchange(false) || freeze_capture_.load(); }

    void SetFreezeCapture(bool frozen) noexcept { freeze_capture_ = frozen; }

    bool ReadbackRequested() const noexcept { return readback_requested_.load(); }

    void CaptureReady() noexcept { capture_fallback_ = false; }

    void SetFrameHandler(std::function<void(std::uint32_t, std::uint32_t, std::uint64_t)> handler);
    void FramePresented(std::uint32_t width, std::uint32_t height, std::uint64_t sequence);
    void SetCaptureHandler(std::function<void(AndroidBoundaryFrame)> handler);
    void FrameCaptured(AndroidBoundaryFrame frame);
    void InvalidateCertification();
    // The guest destroyed this EGL window surface. No later swap will hand the
    // window back, so the GPU path returns it here when that surface is the producer.
    void ProducerRetired(const std::shared_ptr<gles::EglSurfaceResources>& source);
    void CpuFrameReady();
    bool OwnsWindow() const;

    std::uint64_t Presented() const noexcept { return presented_.load(); }

private:
    enum class State { cpu, requesting, gpu, returning };
    void Transition(State next, std::string reason);
    std::shared_ptr<hal::NativeWindow> window_;
    base::Logger& logger_;
    mutable std::mutex mutex_;
    State state_{State::cpu};
    std::string consumer_, fallback_, cpu_reason_;
    std::uint64_t epoch_{1}, certified_scene_{}, certified_holder_{}, certified_epoch_{};
    std::shared_ptr<const gles::PresentationOverlay> overlay_;
    std::shared_ptr<gles::WindowPresenter> presenter_;
    std::weak_ptr<gles::EglSurfaceResources> producer_;
    std::atomic<std::uint64_t> presented_{};
    std::atomic<bool> readback_requested_{}, capture_fallback_{}, freeze_capture_{};
    std::function<void(std::uint32_t, std::uint32_t, std::uint64_t)> frame_handler_;
    std::function<void(AndroidBoundaryFrame)> capture_handler_;
    Present present_;
    std::function<void()> retire_;
    std::uint64_t hardware_generation_{}, failed_scene_{}, failed_holder_{}, failed_hardware_{};
    bool failed_{};
};
}  // namespace ogplay::runtime
