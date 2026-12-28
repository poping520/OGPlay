#include "ogplay/runtime/syscall/guest_thread_lifecycle.h"

#include <map>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <utility>

#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/common/api19_identity.h"

namespace ogplay::runtime {

class GuestThreadLifecycle::Impl final {
public:
    GuestThreadRuntimeState& Require(const std::uint64_t thread_id) {
        const auto found = states.find(thread_id);
        if (found == states.end()) {
            throw GuestThreadLifecycleError("unknown guest thread");
        }
        return found->second;
    }

    const GuestThreadRuntimeState& Require(
        const std::uint64_t thread_id) const {
        const auto found = states.find(thread_id);
        if (found == states.end()) {
            throw GuestThreadLifecycleError("unknown guest thread");
        }
        return found->second;
    }

    std::function<std::uint64_t()> now;
    base::CpuTimeSnapshot retired;
    mutable std::map<std::uint64_t, GuestCpuTicks> previous_thread_ticks;
    mutable GuestCpuTicks previous_process_ticks;
    GuestThreadAttributes initial_attributes;
    mutable std::mutex mutex;
    std::weak_ptr<base::WaitEvent> exit_event;
    std::map<std::uint64_t, GuestThreadRuntimeState> states;
};

GuestThreadLifecycle::GuestThreadLifecycle() : impl_(std::make_unique<Impl>()) {
    SetInitialComm(kGuestApplicationName);
}
GuestThreadLifecycle::~GuestThreadLifecycle() = default;
GuestThreadLifecycle::GuestThreadLifecycle(GuestThreadLifecycle&&) noexcept =
    default;
GuestThreadLifecycle& GuestThreadLifecycle::operator=(
    GuestThreadLifecycle&&) noexcept = default;

void GuestThreadLifecycle::SetCpuTimeClock(std::function<std::uint64_t()> now) {
    std::scoped_lock lock(impl_->mutex);
    impl_->now = std::move(now);
    for (auto& [id, state] : impl_->states) {
        static_cast<void>(id);
        state.cpu_time->SetClock(impl_->now);
    }
}

std::shared_ptr<base::CpuTimeAccount> GuestThreadLifecycle::CpuTimeAccount(std::uint64_t id) const {
    std::scoped_lock lock(impl_->mutex);
    const auto found = impl_->states.find(id);
    return found == impl_->states.end() ? nullptr : found->second.cpu_time;
}

base::CpuTimeSnapshot GuestThreadLifecycle::CpuTime(std::optional<std::uint64_t> id) const {
    std::scoped_lock lock(impl_->mutex);
    if (id) return impl_->Require(*id).cpu_time->Sample();
    auto total = impl_->retired;
    for (auto& [tid, state] : impl_->states) {
        static_cast<void>(tid);
        if (state.status != GuestThreadStatus::exited) total += state.cpu_time->Sample();
    }
    return total;
}

GuestCpuTicks GuestThreadLifecycle::CpuTicks(std::optional<std::uint64_t> id) const {
    // task_times/thread_group_times: scale sum_exec_runtime by the sampled
    // user/system ratio, then retain previous maxima independently.
    std::scoped_lock lock(impl_->mutex);
    auto total = id ? impl_->Require(*id).cpu_time->Sample() : impl_->retired;
    if (!id) {
        for (auto& [tid, state] : impl_->states) {
            static_cast<void>(tid);
            if (state.status != GuestThreadStatus::exited) total += state.cpu_time->Sample();
        }
    }
    const auto runtime = total.run_ns / kAndroidTickNanos;
    auto user = runtime;
    const auto sum = total.user_ns + total.system_ns;
    if (sum != 0) {
        // Binary long division: exact floor(runtime*user_ns/sum), including
        // long sessions, without a non-portable 128-bit host integer.
        std::uint64_t remainder{};
        user = 0;
        for (int bit = 63; bit >= 0; --bit) {
            user *= 2;
            if (remainder >= sum - remainder) {
                remainder -= sum - remainder;
                ++user;
            } else
                remainder *= 2;
            if (((runtime >> bit) & 1U) != 0) {
                if (remainder >= sum - total.user_ns) {
                    remainder -= sum - total.user_ns;
                    ++user;
                } else
                    remainder += total.user_ns;
            }
        }
    }
    auto& previous = id ? impl_->previous_thread_ticks[*id] : impl_->previous_process_ticks;
    previous.user = std::max(previous.user, user);
    previous.system = std::max(previous.system, runtime > previous.user ? runtime - previous.user : 0);
    return previous;
}

void GuestThreadLifecycle::Register(
    const std::uint64_t thread_id,
    const memory::GuestAddress thread_pointer) {
    if (thread_id == 0) {
        throw GuestThreadLifecycleError("guest thread id must be non-zero");
    }
    std::scoped_lock lock(impl_->mutex);
    const auto [position, inserted] = impl_->states.emplace(
        thread_id, GuestThreadRuntimeState{thread_id, thread_pointer});
    if (inserted) {
        position->second.attributes = impl_->initial_attributes;
        position->second.cpu_time = std::make_shared<base::CpuTimeAccount>();
        position->second.cpu_time->SetClock(impl_->now);
    }
    if (!inserted) {
        throw GuestThreadLifecycleError("guest thread is already registered");
    }
}

void GuestThreadLifecycle::RegisterChild(
    const std::uint64_t parent_thread_id,
    const std::uint64_t child_thread_id,
    const memory::GuestAddress thread_pointer,
    const memory::GuestAddress clear_child_tid) {
    if (child_thread_id == 0) {
        throw GuestThreadLifecycleError("guest child thread id must be non-zero");
    }
    std::scoped_lock lock(impl_->mutex);
    const auto& parent = impl_->Require(parent_thread_id);
    if (parent.status != GuestThreadStatus::running) {
        throw GuestThreadLifecycleError(
            "guest child requires a running parent thread");
    }
    const auto [position, inserted] = impl_->states.emplace(
        child_thread_id,
        GuestThreadRuntimeState{child_thread_id, thread_pointer,
                                clear_child_tid});
    if (inserted) {
        auto attributes = parent.attributes;
        if (attributes.reset_on_fork) {
            if (attributes.policy == 1 || attributes.policy == 2) {
                attributes.policy = 0;
                attributes.rt_priority = 0;
                attributes.nice = 0;
            } else if (attributes.nice < 0)
                attributes.nice = 0;
            attributes.reset_on_fork = false;
        }
        attributes.parent_death_signal = 0;
        position->second.attributes = attributes;
        position->second.cpu_time = std::make_shared<base::CpuTimeAccount>();
        position->second.cpu_time->SetClock(impl_->now);
    }
    if (!inserted) {
        throw GuestThreadLifecycleError(
            "guest child thread is already registered");
    }
}

void GuestThreadLifecycle::UpdateAttributes(const std::uint64_t thread_id,
                                            const std::function<void(GuestThreadAttributes&)>& update) {
    std::scoped_lock lock(impl_->mutex);
    auto& state = impl_->Require(thread_id);
    if (state.status != GuestThreadStatus::running) throw GuestThreadLifecycleError("guest thread is not running");
    update(state.attributes);
}

void GuestThreadLifecycle::SetInitialComm(const std::string_view application_name) {
    std::scoped_lock lock(impl_->mutex);
    auto name = application_name;
    if (name.size() >= 16) name.remove_prefix(name.size() - 15);
    impl_->initial_attributes.comm = {};
    std::copy(name.begin(), name.end(), impl_->initial_attributes.comm.begin());
}

void GuestThreadLifecycle::SetProcessComm(const std::uint64_t thread_id, std::string_view name) {
    if (name.size() >= 16) name.remove_prefix(name.size() - 15);
    UpdateAttributes(thread_id, [name](auto& attributes) {
        attributes.comm = {};
        std::copy(name.begin(), name.end(), attributes.comm.begin());
    });
}

void GuestThreadLifecycle::SetThreadPointer(
    const std::uint64_t thread_id,
    const memory::GuestAddress thread_pointer) {
    std::scoped_lock lock(impl_->mutex);
    auto& state = impl_->Require(thread_id);
    if (state.status != GuestThreadStatus::running) {
        throw GuestThreadLifecycleError(
            "cannot update a non-running guest thread");
    }
    state.thread_pointer = thread_pointer;
}

void GuestThreadLifecycle::SetClearChildTid(
    const std::uint64_t thread_id, const memory::GuestAddress address) {
    std::scoped_lock lock(impl_->mutex);
    auto& state = impl_->Require(thread_id);
    if (state.status != GuestThreadStatus::running) {
        throw GuestThreadLifecycleError(
            "cannot update a non-running guest thread");
    }
    state.clear_child_tid = address;
}

void GuestThreadLifecycle::SetExitEvent(std::weak_ptr<base::WaitEvent> event) {
    std::scoped_lock lock(impl_->mutex);
    impl_->exit_event = std::move(event);
}

void GuestThreadLifecycle::RequestExit(const std::uint64_t thread_id,
                                       const std::int32_t exit_code) {
    RequestExit(thread_id, exit_code,
                {.origin = GuestThreadExitOrigin::host_request,
                 .requesting_thread_id = thread_id});
}

void GuestThreadLifecycle::RequestExit(const std::uint64_t thread_id,
                                       const std::int32_t exit_code,
                                       GuestThreadExitRequest request) {
    std::scoped_lock lock(impl_->mutex);
    auto& state = impl_->Require(thread_id);
    if (state.status == GuestThreadStatus::exited) {
        throw GuestThreadLifecycleError("guest thread has already exited");
    }
    state.exit_code = exit_code;
    state.status = GuestThreadStatus::exit_requested;
    state.exit_request = request;
    if (auto event = impl_->exit_event.lock()) event->Notify();
}

void GuestThreadLifecycle::RequestExitGroup(
    const std::uint64_t requesting_thread_id,
    const std::int32_t exit_code) {
    RequestExitGroup(requesting_thread_id, exit_code,
                     {.origin = GuestThreadExitOrigin::host_request,
                      .requesting_thread_id = requesting_thread_id});
}

void GuestThreadLifecycle::RequestExitGroup(
    const std::uint64_t requesting_thread_id,
    const std::int32_t exit_code, GuestThreadExitRequest request) {
    std::scoped_lock lock(impl_->mutex);
    const auto& requester = impl_->Require(requesting_thread_id);
    // Host failure publication can arrive after guest exit (e.g. final CPU
    // state capture). Keep syscall-origin requests restricted to live callers.
    if (requester.status == GuestThreadStatus::exited &&
        request.origin != GuestThreadExitOrigin::host_request) {
        throw GuestThreadLifecycleError("requesting guest thread has exited");
    }
    for (auto& [thread_id, state] : impl_->states) {
        static_cast<void>(thread_id);
        if (state.status == GuestThreadStatus::exited) continue;
        state.exit_code = exit_code;
        state.status = GuestThreadStatus::exit_requested;
        state.exit_request = request;
    }
    if (auto event = impl_->exit_event.lock()) event->Notify();
}

GuestThreadRuntimeState GuestThreadLifecycle::CompleteExit(
    const std::uint64_t thread_id) {
    std::scoped_lock lock(impl_->mutex);
    auto& state = impl_->Require(thread_id);
    if (state.status != GuestThreadStatus::exit_requested) {
        throw GuestThreadLifecycleError(
            "guest thread exit was not requested");
    }
    state.cpu_time->Finish();
    impl_->retired += state.cpu_time->Sample();
    state.status = GuestThreadStatus::exited;
    state.attributes = {};
    return state;
}

GuestThreadExitCompletion GuestThreadLifecycle::CompleteExit(
    const std::uint64_t thread_id, memory::MemoryBus& memory_bus,
    cpu::FutexTable& futex_table) {
    const auto state = CompleteExit(thread_id);
    if (state.clear_child_tid.Value() == 0) {
        return {state, GuestThreadCleanupStatus::not_requested, 0};
    }
    if (!state.clear_child_tid.IsAligned(4)) {
        return {state, GuestThreadCleanupStatus::invalid_address, 0};
    }
    try {
        memory_bus.Write32(state.clear_child_tid, 0, state.thread_id);
        const auto woken = futex_table.Wake(state.clear_child_tid, 1);
        return {state, GuestThreadCleanupStatus::cleared, woken};
    } catch (const memory::MemoryFault&) {
        return {state, GuestThreadCleanupStatus::memory_fault, 0};
    }
}

GuestThreadRuntimeState GuestThreadLifecycle::Reap(
    const std::uint64_t thread_id) {
    std::scoped_lock lock(impl_->mutex);
    const auto state = impl_->Require(thread_id);
    if (state.status != GuestThreadStatus::exited) {
        throw GuestThreadLifecycleError("guest thread is not exited");
    }
    impl_->states.erase(thread_id);
    impl_->previous_thread_ticks.erase(thread_id);
    return state;
}

GuestThreadRuntimeState GuestThreadLifecycle::State(
    const std::uint64_t thread_id) const {
    std::scoped_lock lock(impl_->mutex);
    return impl_->Require(thread_id);
}

std::vector<GuestThreadRuntimeState> GuestThreadLifecycle::States() const {
    std::scoped_lock lock(impl_->mutex);
    std::vector<GuestThreadRuntimeState> result;
    result.reserve(impl_->states.size());
    for (const auto& [thread_id, state] : impl_->states) {
        static_cast<void>(thread_id);
        result.push_back(state);
    }
    return result;
}

}  // namespace ogplay::runtime
