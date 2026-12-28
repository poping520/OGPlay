#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace ogplay::base {

// A leaf lock for predicates spanning independent owners. Observe before
// checking any source, then wait with all source locks released. Producers
// can notify under their own lock without calling back into the consumer.
class WaitEvent final {
public:
    std::uint64_t Observe() {
        std::lock_guard lock(mutex_);
        return generation_;
    }

    void Notify() {
        std::lock_guard lock(mutex_);
        ++generation_;
        changed_.notify_all();
    }

    void Wait(std::uint64_t observed, std::chrono::nanoseconds delay) {
        std::unique_lock lock(mutex_);
        const auto changed = [&] { return generation_ != observed; };
        if (delay == std::chrono::nanoseconds::max())
            changed_.wait(lock, changed);
        else
            changed_.wait_for(lock, delay, changed);
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t generation_{};
};

}  // namespace ogplay::base
