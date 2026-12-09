#include "itimer.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace ogplay::runtime {
namespace {
constexpr std::uint64_t kMaximumTime = static_cast<std::uint64_t>(INT64_MAX);

std::uint64_t AddTime(std::uint64_t now, std::uint64_t delta) {
    return now > kMaximumTime - delta ? kMaximumTime : now + delta;
}
}  // namespace

GuestRealTimer::GuestRealTimer(std::function<std::uint64_t()> now,
                               std::function<std::int32_t(const A32SyscallFrame&)> send)
    : now_(std::move(now)), send_(std::move(send)) {}

GuestRealTimer::~GuestRealTimer() {
    Stop();
}

GuestItimerValue GuestRealTimer::GetLocked() const {
    // Linux 3.4 itimer_get_remtime: after it_real_fn returns HRTIMER_NORESTART the
    // hrtimer is inactive until dequeue_signal rearms it, so a pending SIGALRM reads 0.
    if (expired_ || !queued_) return {interval_, 0};
    const auto now = now_();
    return {interval_, expiry_ > now ? expiry_ - now : 1000};
}

GuestItimerValue GuestRealTimer::Get() {
    std::scoped_lock lock(mutex_);
    if (failure_) std::rethrow_exception(failure_);
    return GetLocked();
}

GuestItimerValue GuestRealTimer::Set(const GuestItimerValue value, const A32SyscallFrame& caller) {
    std::unique_lock lock(mutex_);
    // Like hrtimer_try_to_cancel: wait for an already executing expiry callback
    // before replacing state. A disarm does not withdraw an already queued signal.
    base::OffCpuWait([&] { changed_.wait(lock, [&] { return !firing_; }); });
    if (failure_) std::rethrow_exception(failure_);
    if (stopped_) throw SyscallError("ITIMER_REAL process retired");
    const auto previous = GetLocked();
    const auto now = now_();
    expiry_ = AddTime(now, value.value_ns);
    queued_ = value.value_ns != 0;
    interval_ = queued_ ? value.interval_ns : 0;
    expired_ = false;
    caller_ = caller;
    // Do not retain a complete guest CPU snapshot on this host service thread.
    caller_.cpu_state.reset();
    if (queued_ && !worker_.joinable()) worker_ = std::thread([this] { Run(); });
    changed_.notify_all();
    return previous;
}

void GuestRealTimer::AlarmDequeued() {
    std::scoped_lock lock(mutex_);
    if (stopped_ || !expired_) return;
    expired_ = false;
    if (interval_ == 0) return;
    const auto now = now_();
    // Linux 3.4 dequeue_signal forwards from the prior expiry, skipping all
    // missed periods. There is only one pending standard SIGALRM.
    if (expiry_ <= now) {
        const auto periods = (now - expiry_) / interval_ + 1;
        expiry_ = periods > (kMaximumTime - expiry_) / interval_ ? kMaximumTime : expiry_ + periods * interval_;
    }
    queued_ = true;
    changed_.notify_all();
}

void GuestRealTimer::NotifyClockChanged() {
    changed_.notify_all();
}

void GuestRealTimer::Stop() noexcept {
    std::scoped_lock stopping(stop_mutex_);
    {
        std::scoped_lock lock(mutex_);
        stopped_ = true;
        queued_ = expired_ = false;
        interval_ = 0;
        changed_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
}

bool GuestRealTimer::WorkerRunning() const {
    std::scoped_lock lock(mutex_);
    return running_;
}

void GuestRealTimer::Run() {
    std::unique_lock lock(mutex_);
    running_ = true;
    try {
        while (!stopped_) {
            if (!queued_) {
                changed_.wait(lock);
                continue;
            }
            const auto now = now_();
            if (now < expiry_) {
                // The unified Clock decides expiry, including paused/stepped time.
                // Host CV timing only bounds how soon a Clock change is observed.
                changed_.wait_for(lock, std::chrono::nanoseconds(std::min(expiry_ - now, UINT64_C(10'000'000))));
                continue;
            }
            queued_ = false;
            expired_ = firing_ = true;
            const auto caller = caller_;
            lock.unlock();
            std::int32_t result{};
            try {
                result = send_(caller);
            } catch (...) {
                lock.lock();
                throw;
            }
            lock.lock();
            firing_ = false;
            if (result == 1 && !queued_) expired_ = false;
            if (result == -3) stopped_ = true;  // No live guest thread remains.
            changed_.notify_all();
        }
    } catch (...) {
        failure_ = std::current_exception();
        stopped_ = true;
        firing_ = false;
        changed_.notify_all();
    }
    running_ = false;
}
}  // namespace ogplay::runtime
