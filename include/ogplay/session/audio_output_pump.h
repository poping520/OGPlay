#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <exception>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "ogplay/hal/audio.h"

namespace ogplay::session {

class AudioOutputPump final {
public:
    static constexpr std::size_t kChunkFrames = 1024U;
    static constexpr std::uint32_t kTargetQueuedFrames = 4096U;
    using Mix = std::function<std::size_t(std::span<std::int16_t>, std::uint32_t)>;
    using FailureInterrupt = std::function<void()>;

    AudioOutputPump(Mix mix, hal::AudioOutput* output, std::uint32_t sample_rate, std::uint8_t channels,
                    FailureInterrupt failure_interrupt = {});
    ~AudioOutputPump();
    AudioOutputPump(const AudioOutputPump&) = delete;
    AudioOutputPump& operator=(const AudioOutputPump&) = delete;

    void StartRealtime();
    // Consume only to release PCM backpressure during an active manual step.
    void StartManual(std::function<bool()> needs_progress);
    void SetManualStepActive(bool active);
    void Stop() noexcept;
    void SetSuspended(bool suspended) noexcept;
    [[nodiscard]] bool DeviceFailed() const noexcept;
    void RethrowWorkerFailure();
    [[nodiscard]] std::size_t MixOffline(std::span<std::int16_t> output);
    [[nodiscard]] std::uint64_t FramesForTicks(std::uint64_t tick_delta, std::uint64_t ticks_per_second);

private:
    void PumpRealtimeOnce();
    bool RealtimeDeviceReady();
    void RecordWorkerFailure(std::exception_ptr failure) noexcept;

    Mix mix_;
    FailureInterrupt failure_interrupt_;
    hal::AudioOutput* output_{};
    std::uint32_t sample_rate_{};
    std::uint8_t channels_{};
    std::vector<std::int16_t> chunk_;
    std::mutex mutex_;
    std::mutex failure_mutex_;
    std::exception_ptr worker_failure_;
    std::jthread worker_;
    bool stopped_for_suspend_{};  // realtime worker only, survives worker restarts
    std::atomic<bool> suspended_{};
    bool manual_step_active_{};               // guarded by mutex_
    std::uint64_t manual_frames_advanced_{};  // deducted from later Clock allowance
    std::atomic<bool> device_failed_{};
    std::uint64_t frame_remainder_{};
};

}  // namespace ogplay::session
