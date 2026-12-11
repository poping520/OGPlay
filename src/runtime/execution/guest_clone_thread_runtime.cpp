#include "ogplay/runtime/execution/guest_clone_thread_runtime.h"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

#include "ogplay/runtime/debug/stall_diagnostics.h"

namespace ogplay::runtime {

GuestCloneThreadRuntime::GuestCloneThreadRuntime(cpu::GuestThreadGroup& threads, A32SyscallDispatcher& dispatcher,
                                                 GuestThreadLifecycle& lifecycle, memory::AddressSpace& address_space,
                                                 memory::MemoryBus& memory_bus, cpu::FutexTable& futex_table,
                                                 const std::uint64_t first_child_thread_id,
                                                 const std::uint64_t tick_slice, GuestSupervisorCallHandler hle_handler,
                                                 std::shared_ptr<debug::DiagnosticState> diagnostics,
                                                 std::function<void()> failure_notifier,
                                                 std::function<bool()> spawn_allowed, GuestModuleLocator locate_module)
    : threads_(threads), dispatcher_(dispatcher), lifecycle_(lifecycle), address_space_(address_space),
      memory_bus_(memory_bus), futex_table_(futex_table), committer_(lifecycle, address_space),
      next_thread_id_(first_child_thread_id), tick_slice_(tick_slice), hle_handler_(std::move(hle_handler)),
      diagnostics_(std::move(diagnostics)), failure_notifier_(std::move(failure_notifier)),
      spawn_allowed_(std::move(spawn_allowed)), fault_context_{&address_space, std::move(locate_module)} {
    if (first_child_thread_id == 0 || tick_slice == 0) {
        throw std::invalid_argument(
            "clone runtime requires non-zero thread id and tick slice");
    }
    BindAndroidCloneSyscall(
        dispatcher_, [this](const GuestThreadCloneRequest& request) {
            return Spawn(request);
        });
}

std::int32_t GuestCloneThreadRuntime::Spawn(
    const GuestThreadCloneRequest& request) {
    constexpr std::int32_t kEagain = 11;
    if (spawn_allowed_ && !spawn_allowed_()) return -kEagain;
    for (;;) {
        const auto child_thread_id = next_thread_id_.fetch_add(1);
        if (child_thread_id == 0 ||
            child_thread_id > static_cast<std::uint64_t>(
                                  std::numeric_limits<std::int32_t>::max())) {
            return -kEagain;
        }
        // The process PID names the main thread, whose internal execution identity is separate.
        if (child_thread_id == dispatcher_.identity.process_id) continue;
        const auto committed = committer_.Commit(request, child_thread_id);
        if (committed == -kEagain) continue;
        if (committed < 0) return committed;
        if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->Inherit(request.parent_thread_id, child_thread_id);

        auto child_state = request.parent_cpu_state;
        child_state.SetThreadId(child_thread_id);
        child_state.SetThreadPointer(
            request.thread_pointer.value_or(
                request.parent_cpu_state.ThreadPointer()));
        child_state.SetRegister(cpu::CoreRegister::sp,
                                request.child_stack.Value());
        child_state.SetRegister(cpu::CoreRegister::r0, 0);
        try {
            threads_.Spawn(
                {child_thread_id, child_state.ThreadPointer(), child_state},
                [this, child_thread_id](cpu::Cpu& cpu) {
                    RunChildBody(child_thread_id, cpu);
                }, [this, child_thread_id](std::exception_ptr failure) {
                    PublishFailure(child_thread_id, failure);
                });
        } catch (const std::exception&) {
            if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->Retire(child_thread_id);
            lifecycle_.RequestExit(child_thread_id, -1);
            static_cast<void>(lifecycle_.CompleteExit(
                child_thread_id, memory_bus_, futex_table_));
            return -kEagain;
        }
        {
            std::scoped_lock lock(outcomes_mutex_);
            spawned_threads_.insert(child_thread_id);
        }
        return committed;
    }
}

bool GuestCloneThreadRuntime::OwnsThread(const std::uint64_t thread_id) const {
    std::scoped_lock lock(outcomes_mutex_);
    return spawned_threads_.contains(thread_id);
}

void GuestCloneThreadRuntime::RethrowFailure() const {
    std::exception_ptr failure;
    { const std::scoped_lock lock(failure_mutex_); failure = failure_; }
    if (failure) std::rethrow_exception(failure);
}

void GuestCloneThreadRuntime::PublishFailure(const std::uint64_t thread_id,
                                           const std::exception_ptr failure) {
    { const std::scoped_lock lock(failure_mutex_); if (!failure_) failure_ = failure; }
    // Include CPU construction, initial SetState and final GetState failures.
    try { lifecycle_.RequestExitGroup(thread_id, -1); } catch (...) {}
    try { static_cast<void>(futex_table_.InterruptAll()); } catch (...) {}
    try { static_cast<void>(lifecycle_.CompleteExit(thread_id, memory_bus_, futex_table_)); } catch (...) {}
    try {
        if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->Retire(thread_id);
    } catch (...) {}
    if (failure_notifier_) {
        try { failure_notifier_(); } catch (...) { /* Preserve first failure. */ }
    }
}

void GuestCloneThreadRuntime::RunChildBody(const std::uint64_t thread_id,
                                       cpu::Cpu& cpu) {
    const auto execution = diagnostics_
        ? diagnostics_->EnterExecution(
              thread_id, thread_id, "clone_thread", "RunAndroidArmGuestThread",
              cpu.GetState().Register(cpu::CoreRegister::pc))
        : 0U;
    struct DiagnosticScope final {
        std::shared_ptr<debug::DiagnosticState> state;
        std::uint64_t id{};
        ~DiagnosticScope() { if (state && id != 0U) state->LeaveExecution(id); }
    } diagnostic_scope{diagnostics_, execution};
    GuestThreadRunOutcome outcome;
    if (lifecycle_.State(thread_id).status ==
        GuestThreadStatus::exit_requested) {
        outcome.reason = GuestThreadRunStop::guest_exit;
        outcome.exit = lifecycle_.CompleteExit(
            thread_id, memory_bus_, futex_table_);
        std::scoped_lock lock(outcomes_mutex_);
        outcomes_.emplace(thread_id, std::move(outcome));
        return;
    }
    for (;;) {
        try {
            outcome = RunAndroidArmGuestThread(cpu, dispatcher_, lifecycle_, memory_bus_, futex_table_, tick_slice_,
                                               hle_handler_, fault_context_);
        } catch (const A32GuestCallCancelled& cancelled) {
            if (cancelled.ThreadId() != thread_id) throw;
            // Intentional cancellation from nested JNI must not poison the
            // whole process with an asynchronous worker failure.
            if (lifecycle_.State(thread_id).status == GuestThreadStatus::running)
                lifecycle_.RequestExit(thread_id, 0);
            outcome.reason = GuestThreadRunStop::guest_exit;
            outcome.exit = lifecycle_.CompleteExit(thread_id, memory_bus_, futex_table_);
            break;
        }
        if (diagnostics_ && execution != 0U) {
            diagnostics_->UpdateExecution(
                execution, cpu.GetState().Register(cpu::CoreRegister::pc));
        }
        if (outcome.reason != GuestThreadRunStop::budget_exhausted) break;
        const auto state = lifecycle_.State(thread_id);
        if (state.status == GuestThreadStatus::exit_requested) {
            outcome.reason = GuestThreadRunStop::guest_exit;
            outcome.exit = lifecycle_.CompleteExit(
                thread_id, memory_bus_, futex_table_);
            break;
        }
    }
    if (outcome.reason != GuestThreadRunStop::guest_exit) {
        if (lifecycle_.State(thread_id).status != GuestThreadStatus::exit_requested) {
            throw A32GuestCallError("Android guest clone thread stopped unexpectedly:\n" +
                                    DescribeA32GuestStop(outcome.cpu_stop, cpu.GetState(), address_space_,
                                                         fault_context_.locate_module,
                                                         dispatcher_.memory_mappings.fault_detail));
        }
        // A concurrent process cancellation remains an orderly exit.
        outcome.reason = GuestThreadRunStop::guest_exit;
        outcome.exit = lifecycle_.CompleteExit(
            thread_id, memory_bus_, futex_table_);
    }
    std::scoped_lock lock(outcomes_mutex_);
    outcomes_.emplace(thread_id, std::move(outcome));
}

GuestCloneThreadJoin GuestCloneThreadRuntime::Join(
    const std::uint64_t thread_id) {
    auto thread = threads_.Join(thread_id);
    std::scoped_lock lock(outcomes_mutex_);
    const auto found = outcomes_.find(thread_id);
    if (found == outcomes_.end()) {
        throw std::logic_error("guest clone thread has no run outcome");
    }
    auto outcome = std::move(found->second);
    if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->Retire(thread_id);
    outcomes_.erase(found);
    return {std::move(thread), std::move(outcome)};
}

}  // namespace ogplay::runtime
