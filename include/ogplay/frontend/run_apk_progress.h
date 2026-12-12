#pragma once

#include <cstdint>
#include <algorithm>
#include <exception>
#include <string>
#include <vector>

#include "ogplay/base/logger.h"
#include <optional>
#include <thread>

namespace ogplay::base {
class Logger;
}

namespace ogplay::frontend {

struct RunFaultDescription final {
    std::string message;
    std::vector<base::LogField> fields;
};

// Preserve ordinary messages; expose MemoryFault facts without changing the exception.
[[nodiscard]] RunFaultDescription DescribeRunFault(const std::exception& error);

inline constexpr int kRunApkStartupFailureExitCode = 1;

struct RunApkExitState final {
    bool guest_exit{};
    bool host_requested{};
    std::uint64_t frame{};
    std::uint64_t presented{};
    std::optional<std::int32_t> java_exit_code;
    std::optional<std::int32_t> native_exit_code;
    std::optional<std::uint32_t> termination_signal;
};

[[nodiscard]] int ReportRunApkExit(base::Logger& logger, const RunApkExitState& state);

inline constexpr std::uint64_t kLongGuestCallLogTicks = UINT64_C(1000000000);

/// Binds host UI work to the thread that created the gate. Guest-call slice
/// observers can also run on DexVM Java host threads, but SDL event pumping is
/// main-thread-only on every supported platform.
class HostEventThreadGate final {
public:
    HostEventThreadGate() noexcept;

    [[nodiscard]] bool IsOwnerThread() const noexcept;

private:
    std::thread::id owner_;
};

/// 帧循环只在没有成功呈现 guest 帧的迭代里休眠让出 CPU;成功呈现的迭代立即
/// 进入下一帧,不额外征收每帧 1ms 的固定延迟。
[[nodiscard]] constexpr bool ShouldIdleSleepAfterFrameStep(
    const bool frame_presented) noexcept {
    return !frame_presented;
}

// Poll only during an advancing capped step's remaining host time. The caller keeps
// the original absolute deadline and supplies WaitHostEvents, never a guest clock wait.
template <class Now, class Present, class Running, class Wait>
void PresentCappedFramesUntil(std::uint64_t frame_period_ns, std::uint64_t deadline_ns, Now&& now, Present&& present,
                              Running&& running, Wait&& wait) {
    if (frame_period_ns == 0U) return;
    constexpr std::uint64_t kPollSliceNs = 1'000'000;
    while (running() && now() < deadline_ns) {
        present();  // TakeLatestFrame also propagates collector failures through the normal path.
        if (!running()) return;
        const auto after_present = now();
        if (after_present >= deadline_ns) return;
        wait(std::min(kPollSliceNs, deadline_ns - after_present));
    }
}

/// 以宿主 Clock ticks 节流长 guest call 期间的窗口事件泵。slice observer 在
/// 每次 supervisor call 之后都会触发，无条件泵事件会让宿主事件循环吞掉大部分
/// CPU 时间；gate 首次放行，其后每个 interval 至多放行一次。
class HostEventPumpGate final {
public:
    explicit HostEventPumpGate(std::uint64_t interval_ticks) noexcept;

    [[nodiscard]] bool ShouldPump(std::uint64_t host_ticks) noexcept;

private:
    std::uint64_t interval_ticks_{};
    std::uint64_t next_pump_ticks_{};
};

class RunApkGuestCallProgress final {
public:
    explicit RunApkGuestCallProgress(base::Logger& logger) noexcept;

    void Begin(std::uint64_t frame, std::uint32_t target) noexcept;
    void Observe(std::uint64_t consumed_ticks);
    void Complete(std::uint64_t consumed_ticks);

private:
    base::Logger* logger_{};
    std::uint64_t frame_{};
    std::uint32_t target_{};
    std::uint64_t last_observed_ticks_{};
    std::uint64_t next_log_ticks_{kLongGuestCallLogTicks};
    bool reported_{};
};

void LogProfileFrameProgress(base::Logger& logger, std::uint64_t frame, std::uint64_t clock_ticks,
                             std::uint64_t presented, std::uint64_t draws, std::uint64_t clears);

}  // namespace ogplay::frontend
