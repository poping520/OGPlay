#include "ogplay/base/cpu_time.h"
#include "ogplay/cpu/futex.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace ogplay::cpu {
namespace {

void ValidateAddress(const memory::GuestAddress address) {
    if (!address.IsAligned(sizeof(std::uint32_t))) {
        throw std::invalid_argument("futex address must be 32-bit aligned");
    }
}

struct Waiter final {
    FutexWaiterSnapshot detail;
    std::condition_variable wake;
    bool woken{};
};

struct WaitQueue final {
    std::mutex mutex;
    std::list<Waiter*> pending;
    // Keep selected stack nodes visible to diagnostics until Wait returns.
    std::list<Waiter*> woken;
    std::uint64_t wake_count{};

    std::size_t WakeQueued(const std::size_t maximum_count) {
        const auto count = std::min(maximum_count, pending.size());
        for (std::size_t index = 0; index < count; ++index) {
            auto* waiter = pending.front();
            woken.splice(woken.end(), pending, pending.begin());
            waiter->woken = true;
            waiter->wake.notify_one();
        }
        wake_count += count;
        return count;
    }

    void NotifyWaiters() {
        for (auto* waiter : pending)
            waiter->wake.notify_one();
        for (auto* waiter : woken)
            waiter->wake.notify_one();
    }
};

[[nodiscard]] std::uint64_t SteadyNowNs() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace

class FutexTable::Impl final {
public:
    FutexWaitResult Wait(memory::MemoryBus& memory_bus,
                         const memory::GuestAddress address,
                         const std::uint32_t expected,
                         const std::uint64_t thread_id,
                         const std::optional<std::chrono::nanoseconds> timeout,
                         const std::function<bool()>& interrupted) {
        ValidateAddress(address);
        const auto queue = GetOrCreate(address);
        std::unique_lock lock(queue->mutex);
        if (memory_bus.Read32(address, thread_id) != expected) {
            return FutexWaitResult::value_mismatch;
        }
        const auto is_interrupted = [&] { return interrupted_.load() || (interrupted && interrupted()); };
        if (is_interrupted()) return FutexWaitResult::interrupted;
        Waiter waiter;
        waiter.detail = {thread_id, expected, timeout.has_value(), SteadyNowNs()};
        const auto position = queue->pending.insert(queue->pending.end(), &waiter);
        const auto remove_waiter = [&] {
            auto& nodes = waiter.woken ? queue->woken : queue->pending;
            nodes.erase(position);
        };
        const auto ready = [&] { return is_interrupted() || waiter.woken; };
        FutexWaitResult result;
        try {
            if (timeout.has_value()) {
                static_cast<void>(base::OffCpuWait([&] { return waiter.wake.wait_for(lock, *timeout, ready); }));
            } else {
                base::OffCpuWait([&] { return waiter.wake.wait(lock, ready); });
            }
            // Failure cleanup wins first. A counted wake then wins over predicate
            // interruption and timeout, so a successful WAKE cannot be lost.
            if (interrupted_.load()) {
                result = FutexWaitResult::interrupted_after_wait;
            } else if (waiter.woken) {
                result = FutexWaitResult::awoken;
            } else if (interrupted && interrupted()) {
                result = FutexWaitResult::interrupted_after_wait;
            } else {
                result = FutexWaitResult::timed_out;
            }
        } catch (...) {
            remove_waiter();
            throw;
        }
        remove_waiter();
        return result;
    }

    std::size_t Wake(const memory::GuestAddress address,
                     const std::size_t maximum_count) {
        ValidateAddress(address);
        const auto queue = Find(address);
        if (!queue || maximum_count == 0) return 0;
        std::scoped_lock lock(queue->mutex);
        if (interrupted_.load()) return 0;
        return queue->WakeQueued(maximum_count);
    }

    std::size_t WakeAll() {
        if (interrupted_.load()) return 0;
        std::vector<std::shared_ptr<WaitQueue>> queues;
        {
            std::scoped_lock lock(queues_mutex_);
            queues.reserve(queues_.size());
            for (const auto& entry : queues_) queues.push_back(entry.second);
        }
        std::size_t total{};
        for (const auto& queue : queues) {
            std::scoped_lock lock(queue->mutex);
            if (interrupted_.load()) continue;
            total += queue->WakeQueued(queue->pending.size());
        }
        return total;
    }

    void NotifyWaiters() {
        std::vector<std::shared_ptr<WaitQueue>> queues;
        {
            std::scoped_lock lock(queues_mutex_);
            for (const auto& entry : queues_) queues.push_back(entry.second);
        }
        for (const auto& queue : queues) {
            std::scoped_lock lock(queue->mutex);
            queue->NotifyWaiters();
        }
    }

    std::size_t InterruptAll() {
        interrupted_.store(true);
        std::vector<std::shared_ptr<WaitQueue>> queues;
        {
            std::scoped_lock lock(queues_mutex_);
            queues.reserve(queues_.size());
            for (const auto& entry : queues_) queues.push_back(entry.second);
        }
        std::size_t total{};
        for (const auto& queue : queues) {
            std::scoped_lock lock(queue->mutex);
            total += queue->pending.size() + queue->woken.size();
            queue->NotifyWaiters();
        }
        return total;
    }

    std::size_t WaiterCount(const memory::GuestAddress address) const {
        ValidateAddress(address);
        const auto queue = Find(address);
        if (!queue) return 0;
        std::scoped_lock lock(queue->mutex);
        return queue->pending.size();
    }

    FutexTableSnapshot TrySnapshot() const {
        FutexTableSnapshot result;
        std::vector<std::pair<std::uint32_t, std::shared_ptr<WaitQueue>>> queues;
        {
            std::unique_lock lock(queues_mutex_, std::try_to_lock);
            if (!lock.owns_lock()) {
                result.complete = false;
                return result;
            }
            queues.reserve(queues_.size());
            for (const auto& entry : queues_) queues.push_back(entry);
        }
        std::ranges::sort(queues, [](const auto& left, const auto& right) {
            return left.first < right.first;
        });
        for (const auto& [address, queue] : queues) {
            std::unique_lock lock(queue->mutex, std::try_to_lock);
            if (!lock.owns_lock()) {
                result.complete = false;
                continue;
            }
            if (queue->pending.empty() && queue->wake_count == 0U && queue->woken.empty()) continue;
            FutexAddressSnapshot snapshot{memory::GuestAddress{address}, queue->woken.size(), queue->wake_count, {}};
            snapshot.waiters.reserve(queue->pending.size() + queue->woken.size());
            for (const auto* waiter : queue->pending)
                snapshot.waiters.push_back(waiter->detail);
            for (const auto* waiter : queue->woken)
                snapshot.waiters.push_back(waiter->detail);
            result.addresses.push_back(std::move(snapshot));
        }
        return result;
    }

private:
    std::shared_ptr<WaitQueue> GetOrCreate(const memory::GuestAddress address) {
        std::scoped_lock lock(queues_mutex_);
        auto& queue = queues_[address.Value()];
        if (!queue) queue = std::make_shared<WaitQueue>();
        return queue;
    }

    std::shared_ptr<WaitQueue> Find(const memory::GuestAddress address) const {
        std::scoped_lock lock(queues_mutex_);
        const auto iterator = queues_.find(address.Value());
        return iterator == queues_.end() ? nullptr : iterator->second;
    }

    mutable std::mutex queues_mutex_;
    std::unordered_map<std::uint32_t, std::shared_ptr<WaitQueue>> queues_;
    std::atomic_bool interrupted_{};
};

FutexTable::FutexTable() : impl_(std::make_unique<Impl>()) {}
FutexTable::~FutexTable() = default;

FutexWaitResult FutexTable::Wait(memory::MemoryBus& memory_bus,
                                 const memory::GuestAddress address,
                                 const std::uint32_t expected,
                                 const std::uint64_t thread_id,
                                 const std::optional<std::chrono::nanoseconds>
                                     timeout, std::function<bool()> interrupted) {
    return impl_->Wait(memory_bus, address, expected, thread_id, timeout, interrupted);
}

std::size_t FutexTable::Wake(const memory::GuestAddress address,
                             const std::size_t maximum_count) {
    return impl_->Wake(address, maximum_count);
}

void FutexTable::NotifyWaiters() { impl_->NotifyWaiters(); }

std::size_t FutexTable::WakeAll() { return impl_->WakeAll(); }

std::size_t FutexTable::InterruptAll() { return impl_->InterruptAll(); }

std::size_t FutexTable::WaiterCount(const memory::GuestAddress address) const {
    return impl_->WaiterCount(address);
}

FutexTableSnapshot FutexTable::TrySnapshot() const {
    return impl_->TrySnapshot();
}

}  // namespace ogplay::cpu
