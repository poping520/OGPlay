#include "ogplay/hal/native_window.h"
#include "ogplay/base/cpu_time.h"
#include <bit>
#include "ogplay/hal/clock.h"
#include <map>
#include <set>
#include "ogplay/runtime/dexvm/interpreter.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

#include "interpreter_internal.h"

#include "ogplay/runtime/dexvm/access_flags.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"

namespace ogplay::runtime::dexvm {

namespace {

thread_local std::unordered_map<const void*, InterpreterExecutionState*> active_executions;
thread_local std::size_t yield_forbidden_depth{};
thread_local const char* yield_forbidden_lock_name{};

}  // namespace

Interpreter::RootScope::RootScope(Interpreter& interpreter, const std::uint64_t context_token,
                                  const std::size_t base) noexcept
    : interpreter_(&interpreter), context_token_(context_token), base_(base) {}

Interpreter::RootScope::RootScope(RootScope&& other) noexcept
    : interpreter_(std::exchange(other.interpreter_, nullptr)), context_token_(other.context_token_),
      base_(other.base_) {}

Interpreter::RootScope::~RootScope() noexcept {
    if (interpreter_ == nullptr) return;
    try {
        VmExecutionLockScope lock_scope(interpreter_->impl_->execution_lock);
        if (context_token_ == 0) {
            interpreter_->impl_->external_roots.erase(base_);
            return;
        }
        auto& execution = interpreter_->impl_->Execution();
        if (execution.token != context_token_ || execution.intrinsic_roots.size() < base_) {
            std::terminate();
        }
        execution.intrinsic_roots.resize(base_);
    } catch (...) {
        std::terminate();
    }
}

// ---- VmExecutionLock -------------------------------------------------------

VmYieldForbiddenScope::VmYieldForbiddenScope(const char* lock_name) noexcept
    : previous_lock_name_(yield_forbidden_lock_name) {
    ++yield_forbidden_depth;
    if (lock_name) yield_forbidden_lock_name = lock_name;
}

VmYieldForbiddenScope::~VmYieldForbiddenScope() {
    yield_forbidden_lock_name = previous_lock_name_;
    --yield_forbidden_depth;
}

class VmExecutionLock::Impl final {
public:
    std::mutex mutex;
    std::condition_variable released;
    std::thread::id owner;
    std::size_t depth{};
    std::deque<std::uint64_t> waiters;
    std::uint64_t next_ticket{};
    std::atomic<void*> blocking_observer_context{};
    std::atomic<BlockingObserver> blocking_observer{};
};

VmExecutionLock::VmExecutionLock() : impl_(std::make_unique<Impl>()) {}

VmExecutionLock::~VmExecutionLock() = default;

void VmExecutionLock::Acquire() {
    std::unique_lock lock(impl_->mutex);
    const auto self = std::this_thread::get_id();
    if (impl_->depth > 0 && impl_->owner == self) {
        ++impl_->depth;
        return;
    }
    const auto ticket = impl_->next_ticket++;
    impl_->waiters.push_back(ticket);
    base::OffCpuWait([&] {
        const auto ready = [&] { return impl_->depth == 0 && impl_->waiters.front() == ticket; };
        if (!hal::HasThreadWindowMaintenance()) {
            impl_->released.wait(lock, ready);
            return;
        }
        while (!ready()) {
            lock.unlock();
            hal::ServiceThreadWindowMaintenance();
            lock.lock();
            impl_->released.wait_for(lock, std::chrono::milliseconds(1), ready);
        }
    });
    impl_->waiters.pop_front();
    impl_->owner = self;
    impl_->depth = 1;
}

bool VmExecutionLock::TryAcquire() {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    const auto self = std::this_thread::get_id();
    if (impl_->depth > 0U) {
        if (impl_->owner != self) return false;
        ++impl_->depth;
        return true;
    }
    if (!impl_->waiters.empty()) return false;
    impl_->owner = self;
    impl_->depth = 1U;
    return true;
}

void VmExecutionLock::Release() {
    std::unique_lock lock(impl_->mutex);
    if (impl_->depth == 0 || impl_->owner != std::this_thread::get_id()) {
        throw DexVmError(DexVmErrorReason::internal_invariant, "releasing a DexVM execution lock that is not held "
                                                               "by the calling thread");
    }
    if (--impl_->depth > 0) return;
    impl_->owner = std::thread::id{};
    lock.unlock();
    impl_->released.notify_all();
}

std::size_t VmExecutionLock::ReleaseForBlocking(bool notify_observer) {
    if (yield_forbidden_depth != 0)
        throw DexVmError(DexVmErrorReason::internal_invariant,
                         std::string("VM lock release while holding ") +
                             (yield_forbidden_lock_name ? yield_forbidden_lock_name : "a host lock"));
    const auto self = std::this_thread::get_id();
    std::unique_lock lock(impl_->mutex);
    if (impl_->depth == 0 || impl_->owner != self) {
        return 0;
    }
    const auto held = impl_->depth;
    impl_->depth = 0;
    impl_->owner = std::thread::id{};
    lock.unlock();
    impl_->released.notify_all();
    const auto observer = impl_->blocking_observer.load(std::memory_order_acquire);
    if (observer != nullptr && notify_observer) {
        observer(impl_->blocking_observer_context.load(std::memory_order_relaxed), self, true);
    }
    return held;
}

void VmExecutionLock::ReacquireAfterBlocking(const std::size_t depth, bool notify_observer) {
    if (depth == 0) return;
    const auto observer = impl_->blocking_observer.load(std::memory_order_acquire);
    if (observer != nullptr && notify_observer) {
        observer(impl_->blocking_observer_context.load(std::memory_order_relaxed), std::this_thread::get_id(), false);
    }
    // The thread is no longer blocked once it starts competing for the VM
    // lock. Notify first so a conditional pacer makes the current owner park
    // instead of repeatedly bypassing while this thread waits to reacquire.
    Acquire();
    std::lock_guard lock(impl_->mutex);
    impl_->depth = depth;
}

bool VmExecutionLock::HeldByCurrentThread() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->depth > 0 && impl_->owner == std::this_thread::get_id();
}

bool VmExecutionLock::HasWaiters() const {
    std::lock_guard lock(impl_->mutex);
    return !impl_->waiters.empty();
}

void VmExecutionLock::YieldToWaiter() {
    if (yield_forbidden_depth != 0) return;
    hal::ServiceThreadWindowMaintenance();
    std::unique_lock lock(impl_->mutex);
    if (impl_->waiters.empty()) return;
    if (impl_->depth == 0 || impl_->owner != std::this_thread::get_id())
        throw DexVmError(DexVmErrorReason::internal_invariant, "bytecode handoff requires the execution lock");
    const auto held = impl_->depth;
    const auto ticket = impl_->next_ticket++;
    impl_->waiters.push_back(ticket);
    impl_->depth = 0;
    impl_->owner = {};
    impl_->released.notify_all();
    base::OffCpuWait([&] {
        const auto ready = [&] { return impl_->depth == 0 && impl_->waiters.front() == ticket; };
        if (!hal::HasThreadWindowMaintenance()) {
            impl_->released.wait(lock, ready);
            return;
        }
        while (!ready()) {
            lock.unlock();
            hal::ServiceThreadWindowMaintenance();
            lock.lock();
            impl_->released.wait_for(lock, std::chrono::milliseconds(1), ready);
        }
    });
    impl_->waiters.pop_front();
    impl_->owner = std::this_thread::get_id();
    impl_->depth = held;
}

void VmExecutionLock::SetBlockingObserver(void* context, const BlockingObserver observer) noexcept {
    impl_->blocking_observer_context.store(context, std::memory_order_relaxed);
    impl_->blocking_observer.store(observer, std::memory_order_release);
}

InterpreterExecutionScope::InterpreterExecutionScope(void* interpreter, InterpreterExecutionState& execution)
    : interpreter_(interpreter), execution_(&execution) {
    const auto found = active_executions.find(interpreter_);
    previous_ = found == active_executions.end() ? nullptr : found->second;
    if (previous_ != nullptr && previous_ != &execution) {
        throw DexVmError(DexVmErrorReason::internal_invariant,
                         "cannot switch DexVM execution context inside an active call");
    }
    auto& impl = *static_cast<Interpreter::Impl*>(interpreter_);
    if (previous_ == nullptr && impl.cpu_time_provider) cpu_time_.emplace(impl.cpu_time_provider(execution.token));
    const auto host = std::this_thread::get_id();
    if (execution.bound_host != std::thread::id{} && execution.bound_host != host) {
        throw DexVmError(DexVmErrorReason::internal_invariant,
                         "default guest execution is bound to another host thread");
    }
    if (execution.active_entries != 0 && execution.active_host != host) {
        throw DexVmError(DexVmErrorReason::internal_invariant, "DexVM execution context " +
                                                                   std::to_string(execution.token) +
                                                                   " is active on another host thread");
    }
    active_executions[interpreter_] = &execution;
    execution.active_host = host;
    ++execution.active_entries;
}

InterpreterExecutionScope::~InterpreterExecutionScope() {
    if (--execution_->active_entries == 0) execution_->active_host = {};
    if (previous_ == nullptr) {
        active_executions.erase(interpreter_);
    } else {
        active_executions[interpreter_] = previous_;
    }
}

InterpreterExecutionState& Interpreter::Impl::Execution() {
    const auto active = active_executions.find(this);
    if (active != active_executions.end()) return *active->second;
    return *default_execution;
}

const InterpreterExecutionState& Interpreter::Impl::Execution() const {
    const auto active = active_executions.find(this);
    if (active != active_executions.end()) return *active->second;
    return *default_execution;
}

InterpreterExecutionState& Interpreter::Impl::Execution(const InterpreterExecutionContext& context) {
    if (!context.BelongsTo(owner)) {
        throw DexVmError(DexVmErrorReason::invalid_operand, "execution context belongs to another interpreter");
    }
    const std::lock_guard lock(executions_mutex);
    const auto found = executions.find(context.Token());
    if (found == executions.end()) {
        throw DexVmError(DexVmErrorReason::invalid_operand, "execution context is not registered");
    }
    return *found->second;
}

const InterpreterExecutionState& Interpreter::Impl::Execution(const InterpreterExecutionContext& context) const {
    return const_cast<Impl*>(this)->Execution(context);
}

InterpreterExecutionContext Interpreter::CreateExecutionContext(const ExecutionTickBudget tick_budget) {
    InterpreterExecutionContext context;
    context.owner_ = this;
    const std::lock_guard lock(impl_->executions_mutex);
    context.token_ = impl_->next_execution_token++;
    auto execution = std::make_unique<InterpreterExecutionState>();
    execution->token = context.token_;
    execution->unbounded_ticks = tick_budget == ExecutionTickBudget::unbounded;
    impl_->executions.emplace(context.token_, std::move(execution));
    return context;
}

void Interpreter::DiscardExecutionContext(const InterpreterExecutionContext& context) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    const auto& execution = impl_->Execution(context);
    if (!execution.frames.empty() || execution.active_entries != 0 || execution.native_depth != 0) {
        throw DexVmError(DexVmErrorReason::internal_invariant, "cannot discard an active execution context");
    }
    const std::lock_guard lock(impl_->executions_mutex);
    impl_->executions.erase(context.Token());
}

InterpreterExecutionSnapshot Interpreter::ExecutionSnapshot(const InterpreterExecutionContext& context) const {
    const auto& execution = impl_->Execution(context);
    InterpreterExecutionSnapshot snapshot;
    snapshot.frame_depth = execution.frames.size();
    snapshot.has_pending_exception = execution.pending_exception.IsValid();
    snapshot.ticks = execution.ticks;
    snapshot.held_monitor_count = impl_->monitors->HeldCount(execution.token);
    snapshot.native_depth = execution.native_depth;
    snapshot.stop_requested = execution.stop_requested.load(std::memory_order_relaxed);
    return snapshot;
}

void Interpreter::RequestStop(const InterpreterExecutionContext& context) {
    impl_->Execution(context).stop_requested.store(true, std::memory_order_relaxed);
    impl_->clinit_changed.notify_all();
}

void Interpreter::BindDefaultExecutionHost() {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = *impl_->default_execution;
    const auto host = std::this_thread::get_id();
    if ((execution.bound_host != std::thread::id{} && execution.bound_host != host) ||
        (execution.active_entries != 0 && execution.active_host != host))
        throw DexVmError(DexVmErrorReason::internal_invariant, "default execution host cannot be rebound");
    execution.bound_host = host;
}

void Interpreter::RestartExecutionBudget() {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    impl_->Execution().ticks = 0;
}

void Interpreter::RunInExecutionContext(const InterpreterExecutionContext& context,
                                        const std::function<void()>& action) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution(context);
    InterpreterExecutionScope execution_scope(impl_.get(), execution);
    action();
}

std::uint64_t Interpreter::ExecutionDeadlineNs(const std::uint64_t context) const {
    if (context == 0) return impl_->Execution().deadline_ns.load(std::memory_order_relaxed);
    const std::lock_guard guard(impl_->executions_mutex);
    const auto found = impl_->executions.find(context);
    return found == impl_->executions.end() ? 0 : found->second->deadline_ns.load(std::memory_order_relaxed);
}

bool Interpreter::ExecutionDeadlineExpired(const std::uint64_t context) const {
    const auto deadline = ExecutionDeadlineNs(context);
    return deadline != 0 && hal::Clock::SteadyTimestampNs() >= deadline;
}

bool Interpreter::HasExecutionDeadline(const std::uint64_t context) const {
    return ExecutionDeadlineNs(context) != 0;
}

void Interpreter::SetDefaultExecutionDeadline(const std::uint64_t deadline_ns) noexcept {
    impl_->default_execution->deadline_ns.store(deadline_ns, std::memory_order_relaxed);
    NotifyNativeSignal();  // Re-arm any already parked steady waits.
}

void Interpreter::CheckExecutionDeadline(const std::uint64_t context) const {
    if (ExecutionDeadlineExpired(context))
        throw DexVmError(DexVmErrorReason::budget_exhausted, "lifecycle execution wall-time budget exhausted");
}

std::uint64_t Interpreter::NativeSignalThread(const std::uint64_t context) const {
    return impl_->bridge == nullptr ? 0 : impl_->bridge->SignalThread(context);
}

bool Interpreter::NativeSignalDeliverable(const std::uint64_t native_thread) const {
    return native_thread != 0 && impl_->bridge->AnySignalPending() && impl_->bridge->SignalDeliverable(native_thread);
}

void Interpreter::DeliverNativeSignals(const std::uint64_t context) {
    if (impl_->bridge != nullptr) impl_->bridge->DeliverSignals(context);
}

void Interpreter::NotifyNativeSignal() {
    Monitors().WakeParked();
    if (auto* threads = AttachedThreadRuntime(); threads != nullptr) threads->WakeParked();
    {
        const std::lock_guard guard(impl_->clinit_wait_mutex);
    }
    impl_->clinit_changed.notify_all();
}

void Interpreter::RunWithExecutionDeadline(const std::uint64_t deadline_ns, const std::function<void()>& action) {
    if (deadline_ns == 0 || !action)
        throw DexVmError(DexVmErrorReason::invalid_operand, "invalid lifecycle deadline scope");
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution();
    InterpreterExecutionScope execution_scope(impl_.get(), execution);
    const auto previous = execution.deadline_ns.load(std::memory_order_relaxed);
    execution.deadline_ns = previous == 0 ? deadline_ns : std::min(previous, deadline_ns);
    try {
        CheckExecutionDeadline();
        action();
        CheckExecutionDeadline();
    } catch (...) {
        execution.deadline_ns = previous;
        throw;
    }
    execution.deadline_ns = previous;
}

std::optional<std::int32_t> Interpreter::ExitCode() const noexcept {
    const auto code = impl_->exit_code.load(std::memory_order_acquire);
    if (code == INT64_C(0x100000000)) return std::nullopt;
    return static_cast<std::int32_t>(code);
}

void Interpreter::Exit(const std::int32_t code) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto expected = INT64_C(0x100000000);
    impl_->exit_code.compare_exchange_strong(expected, code, std::memory_order_acq_rel);
    {
        const std::lock_guard guard(impl_->executions_mutex);
        for (const auto& [_, execution] : impl_->executions)
            execution->stop_requested.store(true, std::memory_order_relaxed);
    }
    impl_->clinit_changed.notify_all();
    if (impl_->threads) impl_->threads->RequestShutdown();
    throw DexVmError(DexVmErrorReason::thread_stopped, "guest Runtime.nativeExit(" + std::to_string(code) + ")");
}

void Interpreter::UnwindStoppedExecutionContext(const InterpreterExecutionContext& context) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution(context);
    if (!execution.stop_requested.load(std::memory_order_relaxed)) {
        throw DexVmError(DexVmErrorReason::invalid_operand, "cannot unwind an execution context that was not "
                                                            "stopped");
    }
    if (execution.native_depth != 0U) {
        throw DexVmError(DexVmErrorReason::internal_invariant, "stopped execution context still has live native "
                                                               "frames after its host thread joined");
    }
    while (!execution.frames.empty()) {
        impl_->ReleaseFrameMonitor(execution.frames.back());
        execution.frames.pop_back();
    }
    execution.pending_exception = VmObjectRef{};
    execution.pending_exception_class = DexClassId{};
    execution.exit_result = VmValue::Void();
}

VmExecutionLock& Interpreter::ExecutionLock() noexcept {
    return impl_->execution_lock;
}

void Interpreter::SetGcIntegration(InterpreterGcIntegration integration) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    impl_->gc_integration = std::move(integration);
}

void Interpreter::SetCpuTimeProvider(std::function<std::shared_ptr<base::CpuTimeAccount>(std::uint64_t)> provider) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    impl_->cpu_time_provider = std::move(provider);
}

void Interpreter::SetThreadRuntime(VmThreadRuntime* threads) noexcept {
    impl_->threads = threads;
}

VmThreadRuntime& Interpreter::Threads() {
    if (impl_->threads == nullptr) {
        throw DexVmError(DexVmErrorReason::internal_invariant, "java.lang.Thread runtime is not attached");
    }
    return *impl_->threads;
}

VmThreadRuntime* Interpreter::AttachedThreadRuntime() const noexcept {
    return impl_->threads;
}

VmObjectRef Interpreter::SharedEnumConstants(const DexClassId java_class) {
    auto& linker = *impl_->linker;
    const auto& linked = linker.Class(java_class);
    if (!linked.super.has_value() || linker.Class(*linked.super).descriptor != "Ljava/lang/Enum;") {
        throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", linked.descriptor + " is not an enum type"};
    }
    const auto initialized = EnsureClassInitialized(java_class);
    if (initialized.exception.IsValid()) {
        throw VmJavaThrow{linker.Class(initialized.exception_class).descriptor, initialized.exception_message};
    }
    if (const auto found = impl_->enum_constant_arrays.find(java_class.Value());
        found != impl_->enum_constant_arrays.end()) {
        return found->second;
    }

    struct Constant final {
        std::int32_t ordinal{};
        VmObjectRef object;
    };

    std::vector<Constant> constants;
    for (const auto field_id : linked.own_static_fields) {
        const auto& field = linker.Field(field_id);
        if ((field.access_flags & kAccEnum) == 0U || !field.is_static || !field.is_ref ||
            field.descriptor != linked.descriptor) {
            continue;
        }
        const auto object = VmObjectRef(linked.static_storage[field.slot]);
        if (!object.IsValid()) {
            throw DexVmError(DexVmErrorReason::internal_invariant, "enum constant is null: " + field.name);
        }
        const auto ordinal_field = linker.FindFieldRecursive(java_class, "ordinal", "I");
        if (!ordinal_field.has_value()) {
            throw DexVmError(DexVmErrorReason::internal_invariant, "Enum ordinal field is missing");
        }
        const auto& ordinal_linked = linker.Field(*ordinal_field);
        const auto slots = impl_->model->InstanceSlots(object);
        if (ordinal_linked.slot >= slots.size()) {
            throw DexVmError(DexVmErrorReason::internal_invariant, "enum ordinal slot is invalid");
        }
        constants.push_back({static_cast<std::int32_t>(slots[ordinal_linked.slot].bits), object});
    }
    std::ranges::sort(constants, {}, &Constant::ordinal);
    for (std::size_t index = 0; index < constants.size(); ++index) {
        if (constants[index].ordinal != static_cast<std::int32_t>(index)) {
            throw DexVmError(DexVmErrorReason::internal_invariant,
                             "enum ordinals are not contiguous: " + linked.descriptor);
        }
    }
    const auto array_class = linker.ArrayClass(java_class);
    const auto array = impl_->model->NewObjectArray(array_class, java_class, static_cast<JniSize>(constants.size()));
    for (std::size_t index = 0; index < constants.size(); ++index) {
        impl_->model->SetObjectElement(array, static_cast<JniSize>(index), constants[index].object);
    }
    impl_->enum_constant_arrays.emplace(java_class.Value(), array);
    return array;
}

void Interpreter::VisitRoots(const VmRootVisitor& visitor) {
    if (!visitor) return;
    impl_->conscrypt.VisitRoots(visitor);
    for (const auto& [_, roots] : impl_->external_roots)
        for (const auto root : roots)
            visitor(root);
    {
        const std::lock_guard contexts_lock(impl_->executions_mutex);
        for (const auto& [_, execution] : impl_->executions) {
            for (const auto& frame : execution->frames) {
                for (const auto& slot : frame.regs) {
                    if (slot.tag == SlotTag::ref) visitor(VmObjectRef(slot.bits));
                }
                if (frame.last_result.kind == VmValue::Kind::ref) {
                    visitor(frame.last_result.ref);
                }
                visitor(frame.caught);
            }
            for (const auto root : execution->intrinsic_roots)
                visitor(root);
            visitor(execution->pending_exception);
            if (execution->exit_result.kind == VmValue::Kind::ref) {
                visitor(execution->exit_result.ref);
            }
        }
    }
    for (const auto class_id : impl_->linker->AllClasses()) {
        const auto& linked = impl_->linker->ClassHeader(class_id);
        for (const auto slot : linked.static_ref_slots) {
            visitor(VmObjectRef(linked.static_storage[slot]));
        }
    }
    for (const auto& [_, array] : impl_->enum_constant_arrays)
        visitor(array);
    impl_->model->VisitPermanentRoots(visitor);
    impl_->class_loaders->VisitRoots(visitor);
    impl_->reflection->VisitRoots(visitor);
    if (impl_->gc_integration.visit_jni_roots) {
        impl_->gc_integration.visit_jni_roots(
            [&](const JniObjectIdentity identity) { visitor(impl_->model->ResolveJniRoot(identity)); });
    }
    if (impl_->threads != nullptr) impl_->threads->VisitThreadRoots(visitor);
    if (impl_->gc_integration.visit_session_roots) {
        impl_->gc_integration.visit_session_roots(visitor);
    }
}

Interpreter::RootScope Interpreter::ProtectReferences(const std::span<const VmObjectRef> references) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution();
    if (execution.bound_host != std::thread::id{} && execution.bound_host != std::this_thread::get_id()) {
        const auto token = impl_->next_external_root++;
        impl_->external_roots.emplace(token, std::vector<VmObjectRef>(references.begin(), references.end()));
        return RootScope(*this, 0, token);
    }
    const auto base = execution.intrinsic_roots.size();
    for (const auto reference : references) {
        if (reference.IsValid()) execution.intrinsic_roots.push_back(reference);
    }
    return RootScope(*this, execution.token, base);
}

Interpreter::RootScope Interpreter::ProtectIntrinsicCall(const VmObjectRef receiver,
                                                         const std::span<const VmValue> arguments) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution();
    const auto base = execution.intrinsic_roots.size();
    if (receiver.IsValid()) execution.intrinsic_roots.push_back(receiver);
    for (const auto& argument : arguments) {
        if (argument.kind == VmValue::Kind::ref && argument.ref.IsValid()) {
            execution.intrinsic_roots.push_back(argument.ref);
        }
    }
    return RootScope(*this, execution.token, base);
}

std::size_t Interpreter::RegisteredIntrinsicSideTableCount() const noexcept {
    return impl_->intrinsic_state_tables.size();
}

void Interpreter::RegisterIntrinsicStateTable(IntrinsicStateTableHooks hooks) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    if (hooks.name.empty() || !hooks.sweep) {
        throw DexVmError(DexVmErrorReason::invalid_operand, "intrinsic state table needs a name and sweep hook");
    }
    // A collection keeps one bit per table.
    if (impl_->intrinsic_state_tables.size() == 64U)
        throw DexVmError(DexVmErrorReason::invalid_operand, "too many intrinsic state tables");
    const auto duplicate = std::find_if(impl_->intrinsic_state_tables.begin(), impl_->intrinsic_state_tables.end(),
                                        [&](const auto& registered) { return registered.name == hooks.name; });
    if (duplicate != impl_->intrinsic_state_tables.end()) {
        throw DexVmError(DexVmErrorReason::invalid_operand,
                         "intrinsic state table is already registered: " + hooks.name);
    }
    impl_->intrinsic_state_tables.push_back(std::move(hooks));
}

Interpreter::Impl::StateTableIndex::StateTableIndex(const std::vector<IntrinsicStateTableHooks>& tables)
    : tables_(tables) {
    for (std::size_t table = 0; table < tables.size(); ++table) {
        const auto bit = std::uint64_t{1} << table;
        if (!tables[table].owners && !tables[table].owns_type) every_object_ |= bit;
        if (!tables[table].owners) continue;
        tables[table].owners([&](const VmObjectRef owner) {
            if (!owner.IsValid()) return;
            if (owner.Value() >= owned_.size()) owned_.resize(static_cast<std::size_t>(owner.Value()) + 1U);
            owned_[owner.Value()] = true;
            by_owner_[owner.Value()] |= bit;
        });
    }
}

std::uint64_t Interpreter::Impl::StateTableIndex::Tables(const VmObjectRef object, const DexClassId type) {
    auto result = every_object_;
    if (type.IsValid()) {
        const auto index = static_cast<std::size_t>(type.Value());
        if (index >= by_type_.size()) by_type_.resize(index + 1U);
        auto& cached = by_type_[index];
        if (!cached) {
            cached = 0;
            for (std::size_t table = 0; table < tables_.size(); ++table)
                if (tables_[table].owns_type && tables_[table].owns_type(type)) *cached |= std::uint64_t{1} << table;
        }
        result |= *cached;
    }
    if (object.Value() < owned_.size() && owned_[object.Value()]) result |= by_owner_.at(object.Value());
    return result;
}

std::function<void(VmObjectRef, const VmRootVisitor&)> Interpreter::Impl::StateTableTracer() const {
    return [this, index = std::make_shared<StateTableIndex>(intrinsic_state_tables)](const VmObjectRef owner_ref,
                                                                                     const VmRootVisitor& visitor) {
        for (auto tables = index->Tables(owner_ref, model->ObjectClass(owner_ref)); tables != 0; tables &= tables - 1)
            if (const auto& table = intrinsic_state_tables[static_cast<std::size_t>(std::countr_zero(tables))];
                table.trace)
                table.trace(owner_ref, visitor);
    };
}

JavaObjectModel::WeakSlotOf Interpreter::Impl::WeakSlots(const bool clear_soft_references) const {
    const auto reference = linker->FindClass("Ljava/lang/ref/Reference;");
    if (!reference) return {};
    const auto referent = linker->FindFieldRecursive(*reference, "referent", "Ljava/lang/Object;");
    if (!referent) return {};
    const auto soft = linker->FindClass("Ljava/lang/ref/SoftReference;");
    return [this, reference = *reference, slot = static_cast<std::int32_t>(linker->Field(*referent).slot), soft,
            clear_soft_references](const DexClassId type) {
        const bool weak = linker->IsAssignable(reference, type) &&
                          (clear_soft_references || !soft || !linker->IsAssignable(*soft, type));
        return weak ? slot : -1;
    };
}

GcMarkResult Interpreter::MarkReachable(const bool clear_soft_references) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    std::vector<VmObjectRef> roots;
    VisitRoots([&](const VmObjectRef ref) {
        if (ref.IsValid()) roots.push_back(ref);
    });
    return impl_->model->MarkReachable(roots, impl_->StateTableTracer(), impl_->WeakSlots(clear_soft_references));
}

std::vector<VmObjectRef> Interpreter::Impl::ProcessReferences(const GcMarkResult& mark, const ReferencePhase phase) {
    std::vector<VmObjectRef> zombies;
    // The collector holds VmExecutionLock: publish cleared weak referents and
    // queue links without entering guest code or parking on a guest monitor.
    const auto phantom_class = linker->FindClass("Ljava/lang/ref/PhantomReference;");
    const auto finalizer_class = linker->FindClass("Ljava/lang/ref/FinalizerReference;");
    const auto reference = linker->FindClass("Ljava/lang/ref/Reference;");
    const auto queue_class = linker->FindClass("Ljava/lang/ref/ReferenceQueue;");
    if (reference && queue_class) {
        const auto referent = linker->FindFieldRecursive(*reference, "referent", "Ljava/lang/Object;");
        const auto queue = linker->FindFieldRecursive(*reference, "queue", "Ljava/lang/ref/ReferenceQueue;");
        const auto next = linker->FindFieldRecursive(*reference, "queueNext", "Ljava/lang/ref/Reference;");
        const auto head = linker->FindFieldRecursive(*queue_class, "head", "Ljava/lang/ref/Reference;");
        if (referent) {
            // Classify once per type and mark pass. Keep handle order within each
            // group and publish ordinary references before finalizers or phantoms.
            using Kind = ReferenceKind;
            std::vector<VmObjectRef> ordinary, deferred;
            for (std::size_t i = 0; i < mark.marked.size(); ++i) {
                if (!mark.marked[i]) continue;
                const auto object = VmObjectRef(static_cast<std::uint32_t>(i + 1));
                const auto type = model->ObjectClass(object);
                if (!type.IsValid()) continue;
                const auto type_index = static_cast<std::size_t>(type.Value());
                if (type_index >= reference_kinds.size()) reference_kinds.resize(type_index + 1U);
                auto& type_kind = reference_kinds[type_index];
                if (!type_kind) {
                    type_kind = Kind::other;
                    if (linker->IsAssignable(*reference, type)) {
                        if (finalizer_class && linker->IsAssignable(*finalizer_class, type))
                            type_kind = Kind::finalizer;
                        else if (phantom_class && linker->IsAssignable(*phantom_class, type))
                            type_kind = Kind::phantom;
                        else
                            type_kind = Kind::ordinary;
                    }
                }
                if (*type_kind == Kind::ordinary)
                    ordinary.push_back(object);
                else if (*type_kind == (phase == ReferencePhase::before_remark ? Kind::finalizer : Kind::phantom))
                    deferred.push_back(object);
            }
            const auto process = [&](VmObjectRef reference_object, bool is_finalizer) {
                auto slots = model->InstanceSlots(reference_object);
                auto& target = slots[linker->Field(*referent).slot];
                if (target.bits == 0 || mark.IsMarked(VmObjectRef(target.bits))) return;
                if (is_finalizer) {
                    const auto zombie = linker->FindFieldRecursive(*finalizer_class, "zombie", "Ljava/lang/Object;");
                    if (!zombie) throw DexVmError(DexVmErrorReason::unresolved_reference, "finalizer zombie field");
                    slots[linker->Field(*zombie).slot] = target;
                    zombies.push_back(VmObjectRef(target.bits));
                }
                target = {0, SlotTag::ref};
                // Clearing an unqueued WeakReference must not depend on the
                // lazy ReferenceQueue class having materialized its fields.
                if (!queue || !next || !head) return;
                const auto queue_ref = VmObjectRef(slots[linker->Field(*queue).slot].bits);
                auto& next_slot = slots[linker->Field(*next).slot];
                if (!queue_ref.IsValid() || next_slot.bits != 0) return;
                auto& queue_head = model->InstanceSlots(queue_ref)[linker->Field(*head).slot];
                next_slot = {queue_head.bits == 0 ? reference_object.Value() : queue_head.bits, SlotTag::ref};
                queue_head = {reference_object.Value(), SlotTag::ref};
                slots[linker->Field(*queue).slot] = {0, SlotTag::ref};
                monitors->NotifyForGc(queue_ref);
            };
            for (auto object : ordinary)
                process(object, false);
            for (auto object : deferred)
                process(object, phase == ReferencePhase::before_remark);
        }
    }
    return zombies;
}

GcSweepResult Interpreter::SweepGarbage(const GcMarkResult& mark, const bool defer_storage) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    impl_->QueueFieldNativeResources(&mark);
    static_cast<void>(impl_->ProcessReferences(mark, Impl::ReferencePhase::sweep));
    const auto dead = [&](const VmObjectRef ref) { return ref.IsValid() && !mark.IsMarked(ref); };
    impl_->monitors->ReleaseDeadForGc(dead);
    if (impl_->gc_integration.clear_weak_references)
        impl_->gc_integration.clear_weak_references(
            [&](const JniObjectIdentity identity) { return dead(impl_->model->FindIdentity(identity)); });
    Impl::StateTableIndex index(impl_->intrinsic_state_tables);
    return impl_->model->Sweep(
        mark,
        GcSweepHooks{[this, &index](const VmObjectRef ref, const VmObjectKind kind, const DexClassId java_class,
                                    const std::uint64_t host_state) -> bool {
            bool destructor_ran = false;
            if (kind == VmObjectKind::host_backed && java_class.IsValid()) {
                const auto& linked = impl_->linker->Class(java_class);
                if (linked.host_state_destructor) {
                    linked.host_state_destructor(host_state);
                    destructor_ran = true;
                }
            }
            for (auto tables = index.Tables(ref, java_class); tables != 0; tables &= tables - 1)
                impl_->intrinsic_state_tables[static_cast<std::size_t>(std::countr_zero(tables))].sweep(ref);
            return destructor_ran;
        }},
        defer_storage);
}

VmValue Interpreter::Impl::InvokeNativeWithResources(const LinkedMethod& method, const VmObjectRef receiver,
                                                     const std::span<const VmValue> arguments) {
    struct ClosingField {
        VmObjectRef object;
        VmFieldId field;
        std::int64_t invalid;
    };

    std::vector<ClosingField> closing;
    std::vector<VmObjectRef> roots;
    const auto token = arguments.size() == 1 && arguments[0].kind == VmValue::Kind::wide ? arguments[0].AsLong() : 0;
    if (token != 0)
        for (const auto& rule : guest_native_resource_fields) {
            if (rule.cleanup != method.id) continue;
            const auto& field = linker->Field(rule.field);
            const auto found = native_field_owners.find(method.id.Value());
            if (found == native_field_owners.end()) continue;
            for (const auto id : found->second) {
                const auto object = VmObjectRef(id);
                if (model->Kind(object) != VmObjectKind::vm_instance ||
                    !linker->IsAssignable(field.owner, model->ObjectClass(object)))
                    continue;
                auto slots = model->InstanceSlots(object);
                const auto stored = std::bit_cast<std::int64_t>(std::uint64_t(slots[field.slot].bits) |
                                                                (std::uint64_t(slots[field.slot + 1].bits) << 32U));
                if (stored != token) continue;
                closing.push_back({object, rule.field, rule.invalid_token});
                roots.push_back(object);
                const auto invalid = std::bit_cast<std::uint64_t>(rule.invalid_token);
                slots[field.slot].bits = static_cast<std::uint32_t>(invalid);
                slots[field.slot + 1].bits = static_cast<std::uint32_t>(invalid >> 32U);
            }
        }
    // Claim the peer under the VM lock, before guest JNI releases that lock.
    // A concurrent GC/finalizer must not schedule the same close again.
    const auto closing_roots = owner->ProtectReferences(roots);
    try {
        const auto result = bridge->Invoke(method, receiver, arguments);
        RetireClosedNativeResource(method.id, arguments);
        return result;
    } catch (...) {
        for (const auto& entry : closing) {
            auto slots = model->InstanceSlots(entry.object);
            const auto slot = linker->Field(entry.field).slot;
            const auto stored = std::bit_cast<std::int64_t>(std::uint64_t(slots[slot].bits) |
                                                            (std::uint64_t(slots[slot + 1].bits) << 32U));
            if (stored != entry.invalid) continue;
            const auto original = std::bit_cast<std::uint64_t>(token);
            slots[slot].bits = static_cast<std::uint32_t>(original);
            slots[slot + 1].bits = static_cast<std::uint32_t>(original >> 32U);
        }
        throw;
    }
}

void Interpreter::Impl::RetireClosedNativeResource(const VmMethodId cleanup, const std::span<const VmValue> arguments) {
    if (arguments.size() != 1 || arguments[0].kind != VmValue::Kind::wide) return;
    const auto token = arguments[0].AsLong();
    if (token == 0) return;
    if (linker->Method(cleanup).kind == MethodKind::intrinsic &&
        std::any_of(guest_native_resource_fields.begin(), guest_native_resource_fields.end(),
                    [&](const auto& rule) { return rule.cleanup == cleanup; }))
        retired_native_tokens.emplace(cleanup.Value(), token);
    std::erase_if(guest_native_resources,
                  [&](const auto& item) { return item.second.cleanup == cleanup && item.second.token == token; });
    std::erase_if(pending_guest_cleanup,
                  [&](const auto& item) { return item.cleanup == cleanup && item.token == token; });
}

void Interpreter::Impl::TrackNativeResourceOwner(VmObjectRef object) {
    if (model->Kind(object) != VmObjectKind::vm_instance) return;
    const auto type = model->ObjectClass(object);
    if (!type.IsValid()) return;
    auto [cached, added] = native_owner_classes.try_emplace(type.Value());
    if (added) {
        for (const auto& rule : guest_native_resource_fields) {
            if (linker->Method(rule.cleanup).kind == MethodKind::native &&
                linker->IsAssignable(linker->Field(rule.field).owner, type))
                cached->second.push_back(rule.cleanup.Value());
        }
        std::sort(cached->second.begin(), cached->second.end());
        cached->second.erase(std::unique(cached->second.begin(), cached->second.end()), cached->second.end());
    }
    for (const auto cleanup : cached->second)
        native_field_owners[cleanup].insert(object.Value());
}

void Interpreter::Impl::ForgetNativeResourceOwner(VmObjectRef object) {
    const auto found = native_owner_classes.find(model->ObjectClass(object).Value());
    if (found == native_owner_classes.end()) return;
    for (const auto cleanup : found->second)
        native_field_owners[cleanup].erase(object.Value());
}

void Interpreter::TrackGuestNativeResourceField(VmFieldId field_id, VmMethodId cleanup, std::int64_t invalid_token,
                                                bool reset_on_clone, std::function<void(std::int64_t)> host_cleanup) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    const auto& field = Linker().Field(field_id);
    const auto& method = Linker().Method(cleanup);
    if (field.is_static || field.descriptor != "J" || (!method.is_static && !host_cleanup) ||
        (host_cleanup && method.kind != MethodKind::intrinsic) || method.descriptor != "(J)V")
        throw DexVmError(DexVmErrorReason::invalid_operand, "invalid native resource field");
    for (const auto& rule : impl_->guest_native_resource_fields) {
        if (rule.field == field_id) {
            if (rule.cleanup != cleanup || rule.invalid_token != invalid_token || rule.reset_on_clone != reset_on_clone)
                throw DexVmError(DexVmErrorReason::invalid_operand, "conflicting native cleanup");
            return;
        }
    }
    impl_->guest_native_resource_fields.push_back(
        {field_id, cleanup, invalid_token, reset_on_clone, std::move(host_cleanup)});
    impl_->native_field_rules.clear();
    if (method.kind == MethodKind::native) {
        impl_->native_owner_classes.clear();
        // Registration is cold; seed owners which predate this field rule.
        impl_->model->VisitLiveObjects([&](VmObjectRef object) { impl_->TrackNativeResourceOwner(object); });
    }
}

template <typename Visitor>
void Interpreter::Impl::VisitNativeResourceFields(Visitor&& visit) const {
    if (guest_native_resource_fields.empty()) return;
    // Match inherited fields once per concrete type. Read the current token
    // from every owner, including unreachable aliases awaiting sweep.
    model->VisitLiveObjects([&](VmObjectRef owner) {
        if (model->Kind(owner) != VmObjectKind::vm_instance) return;
        const auto type = model->ObjectClass(owner);
        if (!type.IsValid()) return;
        const auto type_index = static_cast<std::size_t>(type.Value());
        if (type_index >= native_field_rules.size()) native_field_rules.resize(type_index + 1U);
        auto& rules = native_field_rules[type_index];
        if (!rules) {
            rules.emplace();
            for (std::size_t rule = 0; rule < guest_native_resource_fields.size(); ++rule)
                if (linker->IsAssignable(linker->Field(guest_native_resource_fields[rule].field).owner, type))
                    rules->push_back(rule);
        }
        for (const auto index : *rules) {
            const auto* rule = &guest_native_resource_fields[index];
            const auto slot = linker->Field(rule->field).slot;
            auto slots = model->InstanceSlots(owner);
            const auto token = std::bit_cast<std::int64_t>(std::uint64_t(slots[slot].bits) |
                                                           (std::uint64_t(slots[slot + 1].bits) << 32U));
            if (token != 0 && token != rule->invalid_token) visit(owner, *rule, token, slots.subspan(slot, 2));
        }
    });
}

void Interpreter::Impl::QueueFieldNativeResources(const GcMarkResult* mark) {
    std::map<std::pair<std::uint32_t, std::int64_t>, bool> tokens;
    VisitNativeResourceFields(
        [&](VmObjectRef owner, const GuestNativeResourceField& rule, std::int64_t token, auto slots) {
            const auto key = std::make_pair(rule.cleanup.Value(), token);
            if (!retired_native_tokens.contains(key)) {
                auto& retained = tokens[key];
                if (mark && mark->IsMarked(owner)) {
                    retained = true;
                    return;
                }
            }
            const auto invalid = std::bit_cast<std::uint64_t>(rule.invalid_token);
            slots[0].bits = static_cast<std::uint32_t>(invalid);
            slots[1].bits = static_cast<std::uint32_t>(invalid >> 32U);
        });
    retired_native_tokens.clear();
    for (const auto& [key, live] : tokens) {
        const auto cleanup = VmMethodId{key.first};
        const auto token = key.second;
        if (!live && std::none_of(pending_guest_cleanup.begin(), pending_guest_cleanup.end(),
                                  [&](const auto& item) { return item.cleanup == cleanup && item.token == token; }))
            pending_guest_cleanup.push_back({cleanup, token});
    }
}

std::size_t Interpreter::Impl::FieldNativeResourceCount() const {
    std::set<std::pair<std::uint32_t, std::int64_t>> tokens;
    VisitNativeResourceFields([&](VmObjectRef, const GuestNativeResourceField& rule, std::int64_t token, auto) {
        if (!retired_native_tokens.contains({rule.cleanup.Value(), token})) tokens.emplace(rule.cleanup.Value(), token);
    });
    return tokens.size();
}

void Interpreter::TrackGuestNativeResource(VmObjectRef owner, VmMethodId cleanup, std::int64_t token) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    if (!owner.IsValid() || token <= 0 ||
        !impl_->guest_native_resources.emplace(owner.Value(), Impl::GuestNativeResource{cleanup, token}).second)
        throw DexVmError(DexVmErrorReason::unresolved_reference, "invalid native resource owner");
}

std::size_t Interpreter::GuestNativeResourceCount() const {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    return impl_->guest_native_resources.size() + impl_->pending_guest_cleanup.size() +
           impl_->FieldNativeResourceCount();
}

void Interpreter::ReleaseGuestNativeResources(const bool all) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution();
    // Foreign host-side allocations may collect while a root call is yielded.
    // They can sweep under the VM lock, but cannot borrow its live Java stack
    // to invoke cleanup. Keep the queue for the next owner collection/teardown.
    if ((execution.bound_host != std::thread::id{} && execution.bound_host != std::this_thread::get_id()) ||
        (execution.active_entries != 0 && execution.active_host != std::this_thread::get_id())) {
        if (all)
            throw DexVmError(DexVmErrorReason::internal_invariant,
                             "native resource cleanup requires its execution owner");
        return;
    }
    if (all) {
        impl_->QueueFieldNativeResources(nullptr);
        for (const auto& [owner, resource] : impl_->guest_native_resources) {
            static_cast<void>(owner);
            impl_->pending_guest_cleanup.push_back(resource);
        }
        impl_->guest_native_resources.clear();
    }

    struct RestorePending final {
        InterpreterExecutionState& execution;
        VmObjectRef exception;
        DexClassId type;
        VmValue result;

        ~RestorePending() {
            execution.pending_exception = exception;
            execution.pending_exception_class = type;
            execution.exit_result = result;
        }
    } restore{execution, execution.pending_exception, execution.pending_exception_class, execution.exit_result};

    const auto roots = ProtectReferences(
        std::array{restore.exception, restore.result.kind == VmValue::Kind::ref ? restore.result.ref : VmObjectRef{}});
    execution.pending_exception = VmObjectRef{};
    execution.pending_exception_class = DexClassId{};
    const auto native_cleanup = impl_->bridge != nullptr ? impl_->bridge->EnterResourceCleanup() : nullptr;
    auto pending = std::move(impl_->pending_guest_cleanup);
    impl_->pending_guest_cleanup.clear();
    for (std::size_t index = 0; index < pending.size(); ++index) {
        const auto& resource = pending[index];
        try {
            const auto rule =
                std::find_if(impl_->guest_native_resource_fields.begin(), impl_->guest_native_resource_fields.end(),
                             [&](const auto& item) { return item.cleanup == resource.cleanup; });
            if (rule != impl_->guest_native_resource_fields.end() && rule->host_cleanup) {
                rule->host_cleanup(resource.token);
                continue;
            }
            const auto outcome = Call(resource.cleanup, std::array{VmValue::Long(resource.token)});
            if (outcome.exception.IsValid())
                throw VmJavaThrow{Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                                  outcome.exception};
        } catch (...) {
            // Preserve failed/unattempted resources for teardown; never lose the queue.
            impl_->pending_guest_cleanup.insert(impl_->pending_guest_cleanup.end(),
                                                pending.begin() + static_cast<std::ptrdiff_t>(index), pending.end());
            throw;
        }
    }
}

void Interpreter::RegisterFinalizable(const VmObjectRef object) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    impl_->TrackNativeResourceOwner(object);
    const auto type = impl_->model->ObjectClass(object);
    const auto reference = impl_->linker->FindClass("Ljava/lang/ref/FinalizerReference;");
    if (!reference || !impl_->linker->Class(*reference).is_boot_dex) return;
    const auto [cached, added] = impl_->finalizable_classes.try_emplace(type.Value(), false);
    if (added) {
        const auto method_slot = impl_->linker->FindVtableIndex(type, "finalize", "()V");
        if (method_slot) {
            const auto method = impl_->linker->Class(type).vtable[*method_slot];
            cached->second =
                impl_->linker->Class(impl_->linker->Method(method).owner).descriptor != "Ljava/lang/Object;";
        }
    }
    if (!cached->second) return;
    const auto roots = ProtectReferences(std::array{object});
    // The first explicit runFinalization can precede the first collection.
    if (impl_->linker->Class(type).descriptor == "Ljava/lang/ref/FinalizerReference$Sentinel;")
        EnsureFinalizerDaemons();
    impl_->linker->EnsureClassLinked(*reference);
    const auto add = impl_->linker->FindDirectMethod(*reference, "add", "(Ljava/lang/Object;)V");
    if (!add) throw DexVmError(DexVmErrorReason::unresolved_reference, "FinalizerReference.add");
    const auto outcome = Call(*add, std::array{VmValue::Ref(object)});
    if (outcome.exception.IsValid())
        throw VmJavaThrow{impl_->linker->Class(outcome.exception_class).descriptor, outcome.exception_message,
                          outcome.exception};
}

void Interpreter::EnsureFinalizerDaemons() {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    if (impl_->finalizer_daemons_started || impl_->starting_finalizer_daemons || impl_->threads == nullptr ||
        impl_->threads->ShuttingDown())
        return;
    const auto type = impl_->linker->FindClass("Ljava/lang/Daemons;");
    if (!type || !impl_->linker->Class(*type).is_boot_dex) return;
    impl_->starting_finalizer_daemons = true;
    try {
        impl_->linker->EnsureClassLinked(*type);
        const auto start = impl_->linker->FindDirectMethod(*type, "start", "()V");
        if (!start) throw DexVmError(DexVmErrorReason::unresolved_reference, "Daemons.start");
        const auto outcome = Call(*start, {});
        if (outcome.exception.IsValid())
            throw VmJavaThrow{impl_->linker->Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
        impl_->finalizer_daemons_started = true;
        impl_->starting_finalizer_daemons = false;
    } catch (...) {
        impl_->starting_finalizer_daemons = false;
        throw;
    }
}

void Interpreter::RunFinalization() {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    EnsureFinalizerDaemons();
    const auto type = impl_->linker->ResolveDescriptor("Ljava/lang/ref/FinalizerReference;");
    const auto method = impl_->linker->FindDirectMethod(type, "finalizeAllEnqueued", "()V");
    if (!method) throw DexVmError(DexVmErrorReason::unresolved_reference, "FinalizerReference.finalizeAllEnqueued");
    const auto result = Call(*method, {});
    if (result.exception.IsValid()) {
        if (impl_->linker->Class(result.exception_class).descriptor != "Ljava/lang/InterruptedException;")
            throw VmJavaThrow{impl_->linker->Class(result.exception_class).descriptor, result.exception_message,
                              result.exception};
        impl_->threads->Interrupt(impl_->threads->CurrentThreadObject());
        return;
    }
}

GcSweepResult Interpreter::CollectGarbage(const std::string_view trigger, const bool clear_soft_references,
                                          const bool defer_storage) {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    auto& execution = impl_->Execution();

    // Starting finalizer daemons and releasing native peers can re-enter Java.
    struct CollectionScope final {
        bool& active;
        bool previous;

        ~CollectionScope() { active = previous; }
    } scope{execution.collecting_gc, std::exchange(execution.collecting_gc, true)};
    const auto gc_started = hal::Clock::SteadyTimestampNs();
    impl_->RecordTrace(DexVmTraceKind::gc_begin, execution);
    if (const auto reference = impl_->linker->FindClass("Ljava/lang/ref/FinalizerReference;")) {
        const auto head = impl_->linker->FindFieldRecursive(*reference, "head", "Ljava/lang/ref/FinalizerReference;");
        if (head && impl_->linker->Class(*reference).static_storage[impl_->linker->Field(*head).slot] != 0)
            EnsureFinalizerDaemons();
    }
    auto mark = MarkReachable(clear_soft_references);
    // Clearing referents and linking queues reaches no new object. Only referents that
    // finalizers resurrect need marking, on top of the first pass.
    if (const auto zombies = impl_->ProcessReferences(mark, Impl::ReferencePhase::before_remark); !zombies.empty()) {
        impl_->model->ExtendMark(mark, zombies, impl_->StateTableTracer(), impl_->WeakSlots(clear_soft_references));
        impl_->model->TallyMark(mark);
    }
    const auto swept = SweepGarbage(mark, defer_storage);
    impl_->model->AdjustTargetAfterGc();
    ReleaseGuestNativeResources();
    impl_->RecordTrace(DexVmTraceKind::gc_end, execution, nullptr, 0, 0, swept.freed_bytes);
    const auto pause_ns = hal::Clock::SteadyTimestampNs() - gc_started;
    impl_->stats.gc_pause_ns += pause_ns;
    ++impl_->stats.gc_collections;
    impl_->stats.gc_freed_bytes += swept.freed_bytes;
    impl_->stats.gc_host_destructors_run += swept.host_destructors_run;
    impl_->stats.gc_peak_allocated_bytes =
        std::max(impl_->stats.gc_peak_allocated_bytes, mark.live_bytes + mark.garbage_bytes);
    const auto pause_ticks = mark.live_objects + mark.garbage_objects;
    impl_->stats.gc_pause_ticks += pause_ticks;
    if (impl_->logger != nullptr) {
        impl_->logger->Write(base::LogLevel::info, "runtime.dexvm.gc",
                             "trigger=" + std::string(trigger) + " live_bytes=" + std::to_string(mark.live_bytes) +
                                 " freed_bytes=" + std::to_string(swept.freed_bytes) +
                                 " target_bytes=" + std::to_string(impl_->model->HeapTargetBytes()) +
                                 " growth_limit_bytes=" + std::to_string(impl_->model->HeapGrowthLimitBytes()) +
                                 " live_objects=" + std::to_string(mark.live_objects) +
                                 " freed_objects=" + std::to_string(swept.freed_objects) +
                                 " host_destructors_run=" + std::to_string(swept.host_destructors_run) +
                                 " pause_us=" + std::to_string(pause_ns / 1000U));
    }
    return swept;
}

void Interpreter::Impl::PollExecutionSafepoint(const InterpreterExecutionState& execution) {
    owner->CheckExecutionDeadline();
    if (model->HasPendingGcRequest() && !execution.collecting_gc && !execution.constructing_throwable)
        static_cast<void>(owner->CollectGarbage("deferred-allocation", false, true));
    if (bridge != nullptr && bridge->AnySignalPending() && yield_forbidden_depth == 0 && !execution.collecting_gc &&
        !execution.constructing_throwable && bridge->SignalDeliverable(bridge->SignalThread(execution.token)))
        bridge->DeliverSignals(execution.token);
    execution_lock.YieldToWaiter();
}

void Interpreter::Impl::PrepareSafeAllocation(const std::uint64_t request_bytes, const std::string_view trigger) {
    // Spread the storage of swept objects over later allocations. Four per allocation
    // finishes long before the heap can fill again.
    constexpr std::uint32_t kAllocationsPerReclaim = 16;
    constexpr std::size_t kObjectsPerReclaim = 64;
    if (model->StoragePending() && ++allocations_since_reclaim % kAllocationsPerReclaim == 0)
        model->ReclaimStorage(kObjectsPerReclaim);
    if (!model->ShouldCollectFor(request_bytes)) return;
    const auto& execution = Execution();
    if (execution.collecting_gc || execution.constructing_throwable) return;
    static_cast<void>(owner->CollectGarbage(trigger, false, true));
    if (model->GrowFor(request_bytes)) return;
    static_cast<void>(owner->CollectGarbage(std::string(trigger) + "-before-oom", true));
    static_cast<void>(model->GrowFor(request_bytes));
}

std::uint32_t Interpreter::CurrentNativeDepth() const {
    return impl_->Execution().native_depth;
}

std::optional<DexClassId> Interpreter::CurrentCallerClass() const {
    const auto& frames = impl_->Execution().frames;
    if (frames.empty()) return std::nullopt;
    return frames.back().method->owner;
}

std::vector<DexClassId> Interpreter::CallingStackClasses(std::size_t skip, std::size_t limit) const {
    VmExecutionLockScope lock_scope(impl_->execution_lock);
    std::vector<DexClassId> result;
    const auto& frames = impl_->Execution().frames;
    for (auto it = frames.rbegin(); it != frames.rend() && result.size() < limit; ++it) {
        if (skip) {
            --skip;
            continue;
        }
        // AOSP dvmIsReflectionMethod filters Method only, not the whole package.
        if (impl_->linker->Class(it->method->owner).descriptor == "Ljava/lang/reflect/Method;") continue;
        result.push_back(it->method->owner);
    }
    return result;
}

void Interpreter::AttachNativeThread(const std::uint64_t guest_thread_id, const std::uint64_t execution_token) {
    if (impl_->bridge != nullptr) {
        impl_->bridge->AttachThread(guest_thread_id, execution_token);
    }
}

void Interpreter::DetachNativeThread(const std::uint64_t guest_thread_id,
                                     const std::uint64_t execution_token) noexcept {
    if (impl_->bridge != nullptr) {
        impl_->bridge->DetachThread(guest_thread_id, execution_token);
    }
}

base::CapabilityLedger* Interpreter::Ledger() const noexcept {
    return impl_->ledger;
}

void Interpreter::RecordUiDegraded(const std::string_view what) {
    auto* ledger = impl_->ledger;
    const bool first =
        ledger == nullptr || ledger->RecordWarning(std::string(base::kUiDegradedWarningPrefix) + std::string(what), 0);
    if (!first) return;
    if (auto* logger = Log())
        logger->Write(base::LogLevel::warn, "runtime.dexvm.ui_degraded",
                      "ignored unsupported UI request: " + std::string(what));
}

// ---- monitors ---------------------------------------------------------

VmMonitorTable& Interpreter::Monitors() noexcept {
    return *impl_->monitors;
}

std::uint64_t Interpreter::CurrentContextToken() const {
    return impl_->Execution().token;
}

void Interpreter::NotifyMonitor(const VmObjectRef receiver, const bool all) const {
    if (!receiver.IsValid()) {
        throw VmJavaThrow{"Ljava/lang/NullPointerException;", "notify on null"};
    }
    const auto owner = impl_->Execution().token;
    impl_->RecordTrace(DexVmTraceKind::monitor_notify, impl_->Execution(), nullptr, 0, 0, receiver.Value());
    if (all) {
        impl_->monitors->NotifyAll(receiver, owner);
    } else {
        impl_->monitors->Notify(receiver, owner);
    }
}

void Interpreter::WaitOnMonitor(const VmObjectRef receiver, const std::int64_t timeout_millis) const {
    if (!receiver.IsValid()) {
        throw VmJavaThrow{"Ljava/lang/NullPointerException;", "wait on null"};
    }
    impl_->RecordTrace(DexVmTraceKind::monitor_wait, impl_->Execution(), nullptr, 0, 0, receiver.Value());
    const auto outcome = impl_->monitors->Wait(receiver, impl_->Execution().token, timeout_millis);
    switch (outcome) {
    case VmWaitOutcome::notified:
    case VmWaitOutcome::timed_out: return;
    case VmWaitOutcome::interrupted:
        // Thrown only after the monitor was re-acquired and its
        // recursion restored (AOSP vm/Sync.cpp waitMonitor).
        throw VmJavaThrow{"Ljava/lang/InterruptedException;", "wait interrupted"};
    case VmWaitOutcome::shut_down:
        throw DexVmError(DexVmErrorReason::thread_stopped, "Object.wait woke because the VM is shutting "
                                                           "down");
    }
}

}  // namespace ogplay::runtime::dexvm
