#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <exception>
#include <mutex>
#include <thread>

#include "ogplay/runtime/syscall/syscall.h"

namespace ogplay::runtime {

// One process-owned ITIMER_REAL. Its helper only calls the injected signal
// interface; it never binds guest identity, executes guest code or reports progress.
class GuestRealTimer final {
public:
    GuestRealTimer(std::function<std::uint64_t()> now, std::function<std::int32_t(const A32SyscallFrame&)> send);
    ~GuestRealTimer();
    [[nodiscard]] GuestItimerValue Set(GuestItimerValue value, const A32SyscallFrame& caller);
    [[nodiscard]] GuestItimerValue Get();
    void AlarmDequeued();
    void NotifyClockChanged();
    void Stop() noexcept;
    [[nodiscard]] bool WorkerRunning() const;

private:
    GuestItimerValue GetLocked() const;
    void Run();
    std::function<std::uint64_t()> now_;
    std::function<std::int32_t(const A32SyscallFrame&)> send_;
    mutable std::mutex mutex_;
    std::mutex stop_mutex_;
    std::condition_variable changed_;
    std::thread worker_;
    std::uint64_t expiry_{}, interval_{};
    A32SyscallFrame caller_;
    std::exception_ptr failure_;
    bool queued_{}, expired_{}, firing_{}, stopped_{}, running_{};
};

}  // namespace ogplay::runtime
