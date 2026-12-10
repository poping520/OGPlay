#pragma once

#include <atomic>
#include <cstdint>
#include <deque>

#include "ogplay/base/logger.h"
#include "ogplay/runtime/boundary/opensles_callback.h"

namespace ogplay::runtime {

// Queue operations are serialized by the session's callback mutex; the drop count is
// independently readable without waiting for guest execution or the callback worker.
class OpenSlesCallbackQueue final {
public:
    bool Push(const OpenSlesGuestCallback& callback, base::Logger* logger) {
        if (queue_.size() == 256U) {
            const auto count = dropped_.fetch_add(1U, std::memory_order_relaxed) + 1U;
            if (logger && (count & (count - 1U)) == 0U) {
                try {
                    logger->Write(base::LogLevel::warn, "runtime.opensles.callback_overflow",
                                  "OpenSL callback queue full; callback dropped", {},
                                  {{"dropped", count}, {"capacity", std::uint64_t{256}}}, {base::RateLimitMode::none});
                } catch (...) {
                    // Diagnostics must not turn a dropped event into a mixer failure.
                }
            }
            return false;
        }
        queue_.push_back(callback);
        return true;
    }

    [[nodiscard]] std::uint64_t Dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

    [[nodiscard]] bool empty() const noexcept { return queue_.empty(); }

    [[nodiscard]] const OpenSlesGuestCallback& front() const { return queue_.front(); }

    void pop_front() { queue_.pop_front(); }

    void clear() { queue_.clear(); }

private:
    std::deque<OpenSlesGuestCallback> queue_;
    std::atomic<std::uint64_t> dropped_{};
};

}  // namespace ogplay::runtime
