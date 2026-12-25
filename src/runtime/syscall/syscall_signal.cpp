#include "ogplay/base/cpu_time.h"
#include "ogplay/base/logger.h"
#include <sstream>
#include <iomanip>
#include "itimer.h"
#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/syscall/syscall.h"
#include "ogplay/runtime/process/virtual_process.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <utility>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <unordered_map>

namespace ogplay::runtime {
namespace {

constexpr std::int32_t kEsrch = 3;
constexpr std::int32_t kEfault = 14;
constexpr std::int32_t kEinval = 22;
constexpr std::int32_t kEnomem = 12;
constexpr std::uint32_t kSigBlock = 0;
constexpr std::uint32_t kSigUnblock = 1;
constexpr std::uint32_t kSigSetmask = 2;
constexpr std::uint32_t kSigill = 4;
constexpr std::uint32_t kIllIllopc = 1;
constexpr std::uint32_t kSigsegv = 11;
constexpr std::uint32_t kSigchld = 17;
constexpr std::uint32_t kSaNoCldStop = 1;
constexpr std::uint32_t kSaNoCldWait = 2;
constexpr std::uint32_t kSegvMaperr = 1;
constexpr std::uint32_t kSegvAccerr = 2;
// ARM data abort reported by Linux: trap number, page-level DFSR status, write flag.
constexpr std::uint32_t kArmDataAbortTrap = 14;
constexpr std::uint32_t kArmPageTranslationFault = 0x7;
constexpr std::uint32_t kArmPagePermissionFault = 0xf;
constexpr std::uint32_t kArmWriteFault = 1U << 11U;
constexpr std::uint64_t kUnblockableSignals =
    (UINT64_C(1) << (9U - 1U)) | (UINT64_C(1) << (19U - 1U));

constexpr std::uint32_t kSsOnStack = 1;
constexpr std::uint32_t kSsDisable = 2;

struct AlternateStack final {
    memory::GuestAddress pointer{0};
    std::uint32_t size{};

    [[nodiscard]] std::uint32_t Flags(std::uint32_t sp) const {
        if (!size) return kSsDisable;
        // ARM stacks grow downwards, so the initial top is on-stack and the base is not.
        return sp > pointer.Value() && sp - pointer.Value() <= size ? kSsOnStack : 0U;
    }
};

struct SignalAction final {
    memory::GuestAddress handler{0};
    std::uint32_t flags{};
    memory::GuestAddress restorer{0};
    std::uint64_t mask{};
};

// Faulting address, si_code and the sigcontext fault registers of a synchronous signal.
struct SynchronousFault final {
    std::uint32_t address{};
    std::uint32_t code{};
    std::uint32_t trap_number{};
    std::uint32_t error_code{};
    std::uint32_t context_address{};
};

struct SignalDiagnostic final {
    GuestSynchronousSignal delivery;
    // For diagnostic attribution only. A stack slot may be reused after siglongjmp.
    std::optional<memory::GuestAddress> context;
};

struct ProcessSignalInfo final {
    A32SyscallFrame sender;
    bool privileged{};
    std::optional<VirtualChildEvent> child;
};
struct SignalData {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::uint64_t> masks;
    std::unordered_map<std::uint64_t, AlternateStack> alternate_stacks;
    std::array<SignalAction, 65> actions{};
    std::unordered_map<std::uint64_t, std::uint64_t> pending;
    std::uint64_t shared_pending{};
    std::array<ProcessSignalInfo, 32> shared_senders{};
    std::array<std::uint64_t, 32> shared_targets{};
    std::uint64_t curr_target{};
    std::weak_ptr<GuestSignalBinding> binding;
    std::unordered_map<std::uint64_t, std::array<A32SyscallFrame, 32>> senders;
    std::array<std::optional<SignalDiagnostic>, 8> recent;
    std::uint64_t deliveries{};
    std::unordered_map<std::uint64_t, std::uint64_t> suspend_masks;
    std::unordered_map<std::uint64_t, cpu::A32State> restart;
    std::condition_variable changed;
    std::atomic_bool any_pending{};
    std::atomic_bool catches_data_faults{};
    std::mutex observer_mutex;
    std::function<void()> send_observer;
};

[[nodiscard]] std::uint32_t DecodeWord(
    const std::span<const std::byte, 4> bytes) {
    std::uint32_t result{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        result |= static_cast<std::uint32_t>(
                      std::to_integer<std::uint8_t>(bytes[index]))
                  << static_cast<unsigned>(index * 8U);
    }
    return result;
}

// Linux 3.4 do_sigaltstack. Memory faults propagate separately from configuration errors.
[[nodiscard]] std::int32_t SetAlternateStack(AlternateStack& stack, memory::AddressSpace& memory,
                                             memory::GuestAddress input, std::uint64_t id, std::uint32_t sp) {
    std::array<std::byte, 12> bytes{};
    memory.Read(input, bytes, id);
    if (stack.Flags(sp) == kSsOnStack) return -1;  // EPERM
    const auto flags = DecodeWord(std::span{bytes}.subspan<4, 4>());
    if (flags == kSsDisable) {
        stack = {};
        return 0;
    }
    if (flags != 0 && flags != kSsOnStack) return -kEinval;
    const auto size = DecodeWord(std::span{bytes}.last<4>());
    if (size < 2048U) return -kEnomem;
    stack = {memory::GuestAddress{DecodeWord(std::span{bytes}.first<4>())}, size};
    return 0;
}

[[nodiscard]] std::array<std::byte, 4> EncodeWord(
    const std::uint32_t value) {
    std::array<std::byte, 4> result{};
    for (std::size_t index = 0; index < result.size(); ++index) {
        result[index] = static_cast<std::byte>(
            (value >> static_cast<unsigned>(index * 8U)) & 0xffU);
    }
    return result;
}

[[nodiscard]] std::uint64_t ReadMask(memory::AddressSpace& address_space,
                                     const memory::GuestAddress address,
                                     const std::size_t size,
                                     const std::uint64_t thread_id) {
    std::array<std::byte, 8> bytes{};
    address_space.Read(address, std::span{bytes}.first(size), thread_id);
    const auto low = DecodeWord(std::span<const std::byte, 4>{bytes.data(), 4});
    if (size == 4) return low;
    const auto high = DecodeWord(
        std::span<const std::byte, 4>{bytes.data() + 4, 4});
    return static_cast<std::uint64_t>(low) |
           (static_cast<std::uint64_t>(high) << 32U);
}

void WriteMask(memory::AddressSpace& address_space,
               const memory::GuestAddress address, const std::uint64_t mask,
               const std::size_t size, const std::uint64_t thread_id) {
    const auto low = EncodeWord(static_cast<std::uint32_t>(mask));
    address_space.Write(address, low, thread_id);
    if (size == 8) {
        const auto high = EncodeWord(static_cast<std::uint32_t>(mask >> 32U));
        address_space.Write(address.Add(4), high, thread_id);
    }
}

[[nodiscard]] std::uint64_t UpdatedMask(const std::uint64_t previous,
                                        const std::uint64_t requested,
                                        const std::uint32_t how) {
    std::uint64_t result{};
    if (how == kSigBlock) {
        result = previous | requested;
    } else if (how == kSigUnblock) {
        result = previous & ~requested;
    } else if (how == kSigSetmask) {
        result = requested;
    } else {
        throw std::invalid_argument("invalid signal mask operation");
    }
    return result & ~kUnblockableSignals;
}

}  // namespace

class GuestSignalRuntime::Impl final : public SignalData {
public:
    Impl(memory::AddressSpace& space, GuestThreadLifecycle* threads, std::uint32_t pid, std::uint32_t uid)
        : memory(space), lifecycle(threads), process_id(pid), user_id(uid) {}
    memory::AddressSpace& memory;
    GuestThreadLifecycle* lifecycle;
    std::uint32_t process_id;
    std::uint32_t user_id;
    memory::GuestAddress trampoline{0};
    A32SyscallOutcome Action(const A32SyscallFrame&);
    A32SyscallOutcome Send(const A32SyscallFrame&);
    A32SyscallOutcome Suspend(const A32SyscallFrame&);
    A32SyscallOutcome Return(const A32SyscallFrame&);
    memory::GuestAddress DeliverHandler(cpu::Cpu&, const cpu::A32State&, std::uint32_t signal, const SignalAction&,
                                        std::uint64_t old_mask, std::optional<SynchronousFault> fault_address,
                                        const ProcessSignalInfo* process = nullptr);

    bool Wants(const std::uint64_t id, const std::uint32_t signal) {
        if (!lifecycle || (masks[id] & (UINT64_C(1) << (signal - 1))) != 0) return false;
        try {
            return lifecycle->State(id).status == GuestThreadStatus::running;
        } catch (const GuestThreadLifecycleError&) {
            return false;
        }
    }

    std::uint64_t SelectTarget(const std::uint32_t signal) {
        if (!lifecycle) return 0;
        const auto states = lifecycle->States();
        // Production's main execution TID is 1; standalone fixtures may use
        // another first registered TID for their leader.
        const auto leader =
            std::ranges::find_if(states, [](const auto& state) { return state.thread_id == kGuestMainThreadId; });
        const auto main = leader != states.end() ? leader->thread_id : (states.empty() ? 0 : states.front().thread_id);
        if (main != 0 && Wants(main, signal)) return main;
        const auto start =
            std::ranges::find_if(states, [&](const auto& state) { return state.thread_id > curr_target; });
        const auto offset = static_cast<std::size_t>(start - states.begin());
        for (std::size_t i = 0; i < states.size(); ++i) {
            const auto id = states[(offset + i) % states.size()].thread_id;
            if (Wants(id, signal)) {
                curr_target = id;
                return id;
            }
        }
        return 0;
    }

    std::uint64_t SharedReady(const std::uint64_t id) {
        auto bits = shared_pending & ~masks[id];
        std::uint64_t ready{};
        while (bits != 0) {
            const auto index = static_cast<std::uint32_t>(std::countr_zero(bits));
            const auto bit = UINT64_C(1) << index;
            auto& target = shared_targets[index + 1];
            if (target == 0 || !Wants(target, index + 1)) target = SelectTarget(index + 1);
            if (target == id) {
                // A blocked SIGCHLD may still have its default disposition when
                // a thread can finally take it. It must not interrupt a wait.
                if (index + 1 == kSigchld && actions[kSigchld].handler.IsNull())
                    ClearSharedPending(kSigchld);
                else
                    ready |= bit;
            }
            bits &= ~bit;
        }
        return ready;
    }

    bool Ready(std::uint64_t id) { return ((pending[id] & ~masks[id]) | SharedReady(id)) != 0; }

    std::int32_t SendProcess(const A32SyscallFrame&, std::uint32_t signal, bool privileged);

    // Standard signals coalesce, retaining the first sender and its siginfo.
    std::uint64_t QueueShared(std::uint32_t signal, const ProcessSignalInfo& info) {
        const auto bit = UINT64_C(1) << (signal - 1);
        auto& target = shared_targets[signal];
        if (!(shared_pending & bit)) {
            shared_senders[signal] = info;
            shared_senders[signal].sender.cpu_state.reset();
            target = SelectTarget(signal);
            shared_pending |= bit;
        } else if (!target || !Wants(target, signal)) {
            target = SelectTarget(signal);
        }
        RefreshAnyPending();
        return target;
    }

    void ExitForSignal(std::uint64_t target, std::uint32_t signal, const A32SyscallFrame& sender,
                       GuestSignalSource source) {
        lifecycle->RequestExitGroup(target, 128 + static_cast<std::int32_t>(signal),
                                    {.origin = GuestThreadExitOrigin::signal_termination,
                                     .requesting_thread_id = sender.thread_id,
                                     .syscall_number = sender.number,
                                     .program_counter = sender.program_counter,
                                     .link_register = sender.link_register,
                                     .signal_number = signal,
                                     .target_thread_id = target,
                                     .signal_source = source});
        changed.notify_all();
    }

    // The state lock is held.
    void RefreshAnyPending() {
        any_pending.store(shared_pending != 0 ||
                              std::ranges::any_of(pending, [](const auto& item) { return item.second != 0; }),
                          std::memory_order_release);
    }

    void ClearPending(const std::uint64_t id, const std::uint64_t bit) {
        pending[id] &= ~bit;
        RefreshAnyPending();
    }

    void ClearSharedPending(const std::uint32_t signal) {
        shared_pending &= ~(UINT64_C(1) << (signal - 1));
        shared_targets[signal] = 0;
        RefreshAnyPending();
    }

    void NotifyMaskChange() {
        bool shared{};
        {
            std::scoped_lock lock(mutex);
            shared = shared_pending != 0;
        }
        if (shared)
            NotifySent();
        else
            changed.notify_all();
    }

    void NotifySent() {
        changed.notify_all();
        if (const auto live = binding.lock(); live && live->waiters) live->waiters->NotifyWaiters();
        std::scoped_lock lock(observer_mutex);
        if (send_observer) send_observer();
    }
};

GuestSignalRuntime::GuestSignalRuntime(memory::AddressSpace& memory, GuestThreadLifecycle* lifecycle,
                                       std::uint32_t process_id, std::uint32_t user_id)
    : impl_(std::make_shared<Impl>(memory, lifecycle, process_id, user_id)) {}

GuestSignalRuntime::~GuestSignalRuntime() {
    ShutdownTimers();
}

std::int32_t GuestSignalRuntime::SendProcess(const A32SyscallFrame& frame, const std::uint32_t signal,
                                             const bool privileged) {
    const auto result = impl_->SendProcess(frame, signal, privileged);
    if (result == 0) impl_->NotifySent();
    return result;
}

GuestItimerValue GuestSignalRuntime::SetRealTimer(const GuestItimerValue value, const A32SyscallFrame& frame) {
    return timer_->Set(value, frame);
}

GuestItimerValue GuestSignalRuntime::GetRealTimer() const {
    return timer_->Get();
}

void GuestSignalRuntime::NotifyClockChanged() {
    if (timer_) timer_->NotifyClockChanged();
}

void GuestSignalRuntime::ShutdownTimers() noexcept {
    if (timer_) timer_->Stop();
}

bool GuestSignalRuntime::TimerWorkerRunning() const {
    return timer_ && timer_->WorkerRunning();
}

void BindAndroidSignalSyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                               GuestThreadLifecycle* lifecycle, UserUndefinedClassifier classifier) {
    dispatcher.signal_binding->runtime = std::make_shared<GuestSignalRuntime>(
        address_space, lifecycle, dispatcher.identity.process_id, dispatcher.identity.user_id);
    dispatcher.signal_binding->runtime->Bind(dispatcher);
    dispatcher.signal_binding->classify_user_undefined = classifier;
}

void GuestSignalRuntime::Bind(A32SyscallDispatcher& dispatcher) {
    auto& address_space = impl_->memory;
    const auto state = impl_;
    state->binding = dispatcher.signal_binding;
    timer_ = std::make_shared<GuestRealTimer>(
        [clock = dispatcher.uptime_nanos_binding] {
            if (!*clock) throw SyscallError("ITIMER_REAL needs the unified Clock");
            return (*clock)();
        },
        [this](const A32SyscallFrame& caller) {
            const auto result = SendProcess(caller, 14, true);
            std::scoped_lock lock(impl_->mutex);
            // An ignored or already consumed SIGALRM has no pending expiry.
            return result == 0 && (impl_->shared_pending & (UINT64_C(1) << 13)) == 0 ? 1 : result;
        });
    const auto bind_mask = [&dispatcher, &address_space, state](
                               const std::uint32_t number,
                               const std::size_t set_size,
                               const bool has_size_argument) {
        dispatcher.Implement(
            number, [&address_space, state, set_size, has_size_argument](
                        const A32SyscallFrame& frame) {
                if (frame.thread_id == 0) return -kEsrch;
                if (has_size_argument && frame.arguments[3] != set_size) {
                    return -kEinval;
                }
                try {
                    const auto set = memory::GuestAddress{frame.arguments[1]};
                    const auto old = memory::GuestAddress{frame.arguments[2]};
                    if (set.Value() != 0 && frame.arguments[0] > kSigSetmask) {
                        return -kEinval;
                    }
                    if (set.Value() != 0) {
                        address_space.Validate({set, set_size},
                                               memory::AccessType::read,
                                               frame.thread_id);
                    }
                    if (old.Value() != 0) {
                        address_space.Validate({old, set_size},
                                               memory::AccessType::write,
                                               frame.thread_id);
                    }
                    const auto requested = set.Value() == 0
                                               ? UINT64_C(0)
                                               : ReadMask(address_space, set,
                                                          set_size,
                                                          frame.thread_id);
                    std::unique_lock lock(state->mutex);
                    const auto previous = state->masks[frame.thread_id];
                    if (old.Value() != 0) {
                        WriteMask(address_space, old, previous, set_size,
                                  frame.thread_id);
                    }
                    if (set.Value() != 0) {
                        state->masks[frame.thread_id] = UpdatedMask(
                            previous, requested, frame.arguments[0]);
                    }
                    lock.unlock();
                    if (set.Value() != 0) state->NotifyMaskChange();
                    return 0;
                } catch (const memory::MemoryFault&) {
                    return -kEfault;
                } catch (const std::exception&) {
                    return -kEinval;
                }
            });
    };
    bind_mask(126, 4, false);
    bind_mask(175, 8, true);

    dispatcher.Implement(
        186, [&address_space, state](const A32SyscallFrame& frame) {
            if (frame.thread_id == 0) return -kEsrch;
            try {
                const auto input = memory::GuestAddress{frame.arguments[0]};
                const auto output = memory::GuestAddress{frame.arguments[1]};
                const auto sp = frame.cpu_state ? frame.cpu_state->Register(cpu::CoreRegister::sp) : 0U;
                std::scoped_lock lock(state->mutex);
                auto& stack = state->alternate_stacks[frame.thread_id];
                const auto previous = stack;
                if (!input.IsNull()) {
                    const auto result = SetAlternateStack(stack, address_space, input, frame.thread_id, sp);
                    if (result != 0) return result;
                }
                if (!output.IsNull()) {
                    address_space.Validate({output, 12}, memory::AccessType::write, frame.thread_id);
                    address_space.Write32(output, previous.pointer.Value(), frame.thread_id);
                    address_space.Write32(output.Add(4), previous.Flags(sp), frame.thread_id);
                    address_space.Write32(output.Add(8), previous.size, frame.thread_id);
                }
                return 0;
            } catch (const memory::MemoryFault&) {
                return -kEfault;
            } catch (const std::exception&) {
                return -kEinval;
            }
        });

    for (const auto number : {67U, 174U}) {
        dispatcher.Implement(number, [state](const A32SyscallFrame& frame) {
            return state->Action(frame);
        });
    }
    for (const auto number : {72U, 179U}) {
        dispatcher.Implement(number, [state](const A32SyscallFrame& frame) {
            return state->Suspend(frame);
        });
    }
    for (const auto number : {119U, 173U}) {
        dispatcher.Implement(number, [state](const A32SyscallFrame& frame) {
            return state->Return(frame);
        });
    }
    for (const auto number : {73U, 176U}) {
        dispatcher.Implement(number, [state](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            if (frame.thread_id == 0) return -kEsrch;
            const std::size_t size = frame.number == 73 ? 4 : 8;
            if (size == 8 && frame.arguments[1] != 8) return -kEinval;
            try {
                std::scoped_lock lock(state->mutex);
                const memory::GuestAddress output{frame.arguments[0]};
                state->memory.Validate({output, size}, memory::AccessType::write, frame.thread_id);
                WriteMask(state->memory, output,
                          (state->pending[frame.thread_id] | state->shared_pending) & state->masks[frame.thread_id],
                          size, frame.thread_id);
                return 0;
            } catch (const memory::MemoryFault&) { return -kEfault; }
        });
    }
    for (const auto number : {238U, 268U}) {
        dispatcher.Implement(number, [state](const A32SyscallFrame& frame) {
            auto result = state->Send(frame);
            // Notify after releasing signal state; futex predicates take its lock.
            if (result.return_value == 0) state->NotifySent();
            return result;
        });
    }
}

A32SyscallOutcome GuestSignalRuntime::Impl::Action(const A32SyscallFrame& frame) {
    const auto signal = frame.arguments[0];
    if (signal == 0 || signal > 64) return -kEinval;
    const bool rt = frame.number == 174;
    if (rt && frame.arguments[3] != 8) return -kEinval;
    const auto size = rt ? 20U : 16U;
    try {
        const memory::GuestAddress input{frame.arguments[1]}, output{frame.arguments[2]};
        SignalAction requested;
        if (!input.IsNull()) {
            memory.Validate({input, size}, memory::AccessType::read, frame.thread_id);
            if (signal == 9 || signal == 19) return -kEinval;
            requested.handler = memory::GuestAddress{memory.Read32(input, frame.thread_id)};
            // Linux 3.4 do_sigaction stores sa_flags verbatim. Delivery tests individual bits.
            requested.flags = memory.Read32(input.Add(rt ? 4 : 8), frame.thread_id);
            requested.restorer = memory::GuestAddress{memory.Read32(input.Add(rt ? 8 : 12), frame.thread_id)};
            requested.mask = ReadMask(memory, input.Add(rt ? 12 : 4), rt ? 8 : 4, frame.thread_id) & ~kUnblockableSignals;
        }
        if (!output.IsNull()) memory.Validate({output, size}, memory::AccessType::write, frame.thread_id);
        std::scoped_lock lock(mutex);
        const auto old = actions[signal];
        if (!output.IsNull()) {
            memory.Write32(output, old.handler.Value(), frame.thread_id);
            memory.Write32(output.Add(rt ? 4 : 8), old.flags, frame.thread_id);
            memory.Write32(output.Add(rt ? 8 : 12), old.restorer.Value(), frame.thread_id);
            WriteMask(memory, output.Add(rt ? 12 : 4), old.mask, rt ? 8 : 4, frame.thread_id);
        }
        if (!input.IsNull()) {
            actions[signal] = requested;
            if (signal == kSigsegv && requested.handler.Value() > 1)
                catches_data_faults.store(true, std::memory_order_release);
            if (requested.handler.Value() == 1 || (signal == kSigchld && requested.handler.IsNull())) {
                const auto bit = UINT64_C(1) << (signal - 1);
                for (auto& item : pending) item.second &= ~bit;
                ClearSharedPending(signal);
            }
        }
        return 0;
    } catch (const memory::MemoryFault&) { return -kEfault; }
}

A32SyscallOutcome GuestSignalRuntime::Impl::Send(const A32SyscallFrame& frame) {
    // Decode each ABI without rewriting the original frame used by diagnostics,
    // pending sender information and process termination attribution.
    const bool grouped = frame.number == 268;
    const auto target = static_cast<std::uint64_t>(frame.arguments[grouped ? 1 : 0]);
    const auto signal = frame.arguments[grouped ? 2 : 1];
    if (signal > 64) return -kEinval;
    if (!lifecycle || !frame.thread_id || !target ||
        (grouped && frame.arguments[0] != process_id)) return -kEsrch;
    try {
        if (lifecycle->State(target).status != GuestThreadStatus::running) return -kEsrch;
        if (signal == 0) return 0;
        std::scoped_lock lock(mutex);
        // Standard signals coalesce; realtime queues and job control are not implemented.
        if (signal >= 32 || signal == 19 || signal == 18 || (signal >= 20 && signal <= 22)) return -kLinuxEnosys;
        const auto action = actions[signal];
        if (action.handler.Value() == 1) return 0;
        if (action.handler.IsNull()) {
            if (signal == 17 || signal == 23 || signal == 28) return 0;
            if (signal == 9 || !(masks[target] & (UINT64_C(1) << (signal - 1)))) {
                lifecycle->RequestExitGroup(frame.thread_id, 128 + static_cast<std::int32_t>(signal),
                                            {.origin = GuestThreadExitOrigin::signal_termination,
                                             .requesting_thread_id = frame.thread_id,
                                             .syscall_number = frame.number,
                                             .program_counter = frame.program_counter,
                                             .link_register = frame.link_register,
                                             .signal_number = signal,
                                             .target_thread_id = target,
                                             .signal_source = GuestSignalSource::thread});
                changed.notify_all();
                return 0;
            }
        }
        const auto bit = UINT64_C(1) << (signal - 1);
        if (!(pending[target] & bit)) senders[target][signal] = frame;
        pending[target] |= bit;
        any_pending.store(true, std::memory_order_release);
        changed.notify_all();
        return 0;
    } catch (const GuestThreadLifecycleError&) { return -kEsrch; }
}

std::int32_t GuestSignalRuntime::Impl::SendProcess(const A32SyscallFrame& frame, const std::uint32_t signal,
                                                   const bool privileged) {
    if (signal > 64) return -kEinval;
    if (!lifecycle) return -kEsrch;
    std::scoped_lock lock(mutex);
    const auto states = lifecycle->States();
    if (std::ranges::none_of(states, [](const auto& state) { return state.status == GuestThreadStatus::running; }))
        return -kEsrch;
    if (signal == 0) return 0;
    if (signal >= 32 || signal == 19 || signal == 18 || (signal >= 20 && signal <= 22)) return -kLinuxEnosys;
    const auto action = actions[signal];
    if (action.handler.Value() == 1 || (action.handler.IsNull() && (signal == 17 || signal == 23 || signal == 28)))
        return 0;
    const auto target = QueueShared(signal, {frame, privileged, std::nullopt});
    if (action.handler.IsNull() && target != 0) {
        const auto& info = shared_senders[signal];
        ExitForSignal(target, signal, info.sender,
                      info.privileged ? GuestSignalSource::itimer : GuestSignalSource::kill);
    }
    return 0;
}

VirtualChildDisposition GuestSignalRuntime::QueueChildEvent(const VirtualChildEvent& event) {
    std::scoped_lock lock(impl_->mutex);
    const auto& action = impl_->actions[kSigchld];
    const bool exiting = event.code == VirtualChildCode::exited || event.code == VirtualChildCode::killed;
    const bool ignored = action.handler.Value() == 1;
    VirtualChildDisposition result;
    // Linux 3.4 do_notify_parent still sends SIGCHLD with SA_NOCLDWAIT. Only
    // do_notify_parent_cldstop consults SA_NOCLDSTOP, for both stop and continue.
    result.auto_reap = exiting && (ignored || (action.flags & kSaNoCldWait));
    if (ignored || (!exiting && (action.flags & kSaNoCldStop))) return result;
    // A blocked default signal may acquire a handler before it is unblocked.
    if (action.handler.IsNull() && !(impl_->masks[kGuestMainThreadId] & (UINT64_C(1) << (kSigchld - 1)))) return result;
    impl_->QueueShared(kSigchld, {{}, false, event});
    result.wake = [state = impl_] { state->NotifySent(); };
    return result;
}

bool GuestSignalRuntime::Pending(const std::uint64_t id) const {
    std::scoped_lock lock(impl_->mutex);
    if (impl_->lifecycle) {
        try {
            if (impl_->lifecycle->State(id).status != GuestThreadStatus::running) return true;
        } catch (const GuestThreadLifecycleError&) { return true; }
    }
    return impl_->Ready(id);
}

bool GuestSignalRuntime::AnyPending() const noexcept {
    return impl_->any_pending.load(std::memory_order_acquire);
}

bool GuestSignalRuntime::CatchesDataFaults() const noexcept {
    return impl_->catches_data_faults.load(std::memory_order_acquire);
}

bool GuestSignalRuntime::Deliverable(const std::uint64_t id) const {
    if (!AnyPending()) return false;
    std::scoped_lock lock(impl_->mutex);
    if (!impl_->Ready(id)) return false;
    if (!impl_->lifecycle) return true;
    try {
        return impl_->lifecycle->State(id).status == GuestThreadStatus::running;
    } catch (const GuestThreadLifecycleError&) {
        return false;
    }
}

void GuestSignalRuntime::SetSendObserver(std::function<void()> observer) {
    std::scoped_lock lock(impl_->observer_mutex);
    impl_->send_observer = std::move(observer);
}

GuestSignalRuntime::SleepResult GuestSignalRuntime::Sleep(
    const std::uint64_t id, const std::chrono::nanoseconds duration) {
    std::unique_lock lock(impl_->mutex);
    const auto start = hal::Clock::SteadyTimestampNs();
    auto remaining = duration;
    bool waited = false;
    for (;;) {
        if (waited) {
            const auto elapsed = std::min(
                hal::Clock::SteadyTimestampNs() - start,
                static_cast<std::uint64_t>(duration.count()));
            remaining = duration - std::chrono::nanoseconds(elapsed);
        }
        bool interrupted = impl_->Ready(id);
        if (impl_->lifecycle) {
            try {
                interrupted |= impl_->lifecycle->State(id).status != GuestThreadStatus::running;
            } catch (const GuestThreadLifecycleError&) { interrupted = true; }
        }
        if (interrupted) return {remaining, true, waited};
        if (remaining.count() == 0) return {remaining, false, waited};
        // Signal send and wait share this mutex, so notification cannot be lost.
        // Lifecycle cancellation has no signal notification: poll it boundedly.
        waited = true;
        base::OffCpuWait([&] {
            return impl_->changed.wait_for(
                lock, std::min(remaining,
                               std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::milliseconds(10))));
        });
    }
}

void GuestSignalRuntime::Inherit(const std::uint64_t parent, const std::uint64_t child) {
    std::scoped_lock lock(impl_->mutex);
    impl_->masks[child] = impl_->masks[parent];
}

std::uint64_t GuestSignalRuntime::Mask(const std::uint64_t id) const {
    std::scoped_lock lock(impl_->mutex);
    const auto found = impl_->masks.find(id);
    return found == impl_->masks.end() ? 0U : found->second;
}

void GuestSignalRuntime::SetMask(const std::uint64_t id, const std::uint64_t mask) {
    {
        std::scoped_lock lock(impl_->mutex);
        // SIGKILL and SIGSTOP can never be blocked.
        impl_->masks[id] = mask & ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));
    }
    impl_->NotifyMaskChange();
}
void GuestSignalRuntime::Retire(const std::uint64_t id) {
    std::unique_lock lock(impl_->mutex);
    impl_->masks.erase(id); impl_->alternate_stacks.erase(id);
    impl_->pending.erase(id);
    impl_->senders.erase(id);
    impl_->suspend_masks.erase(id); impl_->restart.erase(id);
    impl_->RefreshAnyPending();
    lock.unlock();
    impl_->NotifyMaskChange();
}

void GuestSignalRuntime::RecordRestartableWait(const A32SyscallFrame& frame) {
    if (!frame.cpu_state) return;
    std::scoped_lock lock(impl_->mutex);
    auto& retry = impl_->restart[frame.thread_id];
    retry = *frame.cpu_state;
    retry.SetRegister(cpu::CoreRegister::pc, frame.program_counter);
}

A32SyscallOutcome GuestSignalRuntime::Impl::Suspend(const A32SyscallFrame& frame) {
    if (!frame.thread_id || !lifecycle) return -kEsrch;
    try {
        const auto requested = frame.number == 72 ? frame.arguments[2] :
            (frame.arguments[1] == 8 ? ReadMask(memory, memory::GuestAddress{frame.arguments[0]}, 8, frame.thread_id) : UINT64_MAX);
        if (frame.number == 179 && frame.arguments[1] != 8) return -kEinval;
        std::unique_lock lock(mutex);
        const auto old = masks[frame.thread_id];
        masks[frame.thread_id] = requested & ~kUnblockableSignals;
        while (!Ready(frame.thread_id)) {
            if (lifecycle->State(frame.thread_id).status != GuestThreadStatus::running) {
                masks[frame.thread_id] = old;
                return -4;
            }
            // Bounded cancellation polling; no guest timeout or new time source.
            base::OffCpuWait([&] { return changed.wait_for(lock, std::chrono::milliseconds(10)); });
        }
        suspend_masks[frame.thread_id] = old;
        return {-4, SupervisorCallProgress::handled_advanced};
    } catch (const memory::MemoryFault&) { return -kEfault; }
      catch (const GuestThreadLifecycleError&) { return -kEsrch; }
}

void GuestSignalRuntime::Deliver(cpu::Cpu& cpu) {
    auto saved = cpu.GetState();
    const auto id = saved.ThreadId();
    auto& s = *impl_;

    struct AlarmDequeue final {
        std::shared_ptr<GuestRealTimer> timer;
        bool consumed{};

        ~AlarmDequeue() {
            if (consumed && timer) timer->AlarmDequeued();
        }
    } alarm{timer_};
    std::scoped_lock lock(s.mutex);
    // ARM do_signal leaves ERESTARTSYS rewound if no handler takes the signal.
    const auto restart = s.restart.extract(id);
    const auto retry_without_handler = [&] {
        if (restart && (!s.lifecycle || s.lifecycle->State(id).status == GuestThreadStatus::running))
            cpu.SetState(restart.mapped());
    };
    if (!s.Ready(id)) {
        retry_without_handler();
        if (const auto found = s.suspend_masks.find(id); found != s.suspend_masks.end()) {
            s.masks[id] = found->second;
            s.suspend_masks.erase(found);
        }
        return;
    }
    if (s.lifecycle && s.lifecycle->State(id).status != GuestThreadStatus::running) return;
    const auto private_bits = s.pending[id] & ~s.masks[id];
    const bool shared = private_bits == 0;
    const auto bits = shared ? s.SharedReady(id) : private_bits;
    const auto signal = static_cast<std::uint32_t>(std::countr_zero(bits)) + 1U;
    const auto bit = UINT64_C(1) << (signal - 1);
    const auto action = s.actions[signal];
    const auto process_info = shared ? std::optional{s.shared_senders[signal]} : std::nullopt;
    const auto sender = shared ? process_info->sender : s.senders[id][signal];
    const auto clear = [&] {
        if (shared) {
            s.ClearSharedPending(signal);
            alarm.consumed = signal == 14;
        } else
            s.ClearPending(id, bit);
    };
    if (action.handler.Value() == 1 ||
        (action.handler.IsNull() && (signal == kSigchld || signal == 23 || signal == 28))) {
        clear();
        retry_without_handler();
        return;
    }
    if (action.handler.IsNull()) {
        clear();
        if (!s.lifecycle) throw SyscallError("signal default termination requires lifecycle");
        s.lifecycle->RequestExitGroup(
            id, 128 + static_cast<std::int32_t>(signal),
            {.origin = GuestThreadExitOrigin::signal_termination,
             .requesting_thread_id = sender.thread_id,
             .syscall_number = sender.number,
             .program_counter = sender.program_counter,
             .link_register = sender.link_register,
             .signal_number = signal,
             .target_thread_id = id,
             .signal_source = shared ? (process_info->privileged ? GuestSignalSource::itimer : GuestSignalSource::kill)
                                     : GuestSignalSource::thread});
        return;
    }
    if (restart && (action.flags & 0x10000000U) != 0) saved = restart.mapped();
    const auto old_mask = s.suspend_masks.contains(id) ? s.suspend_masks.at(id) : s.masks[id];
    s.DeliverHandler(cpu, saved, signal, action, old_mask, std::nullopt, process_info ? &*process_info : nullptr);
    s.suspend_masks.erase(id);
    clear();
}

std::optional<GuestSynchronousSignal> GuestSignalRuntime::LastSynchronousSignal(const std::uint64_t id) const {
    const auto& s = *impl_;
    std::scoped_lock lock(impl_->mutex);
    for (std::size_t i = 0; i < s.recent.size() && i < s.deliveries; ++i) {
        const auto& entry = s.recent[(s.deliveries - 1 - i) % s.recent.size()];
        if (entry && entry->delivery.registers.ThreadId() == id) return entry->delivery;
    }
    return std::nullopt;
}

bool GuestSignalRuntime::DeliverSynchronous(cpu::Cpu& cpu, const cpu::RunResult& stop) {
    auto saved = cpu.GetState();
    const auto id = saved.ThreadId();
    auto& s = *impl_;
    std::unique_lock lock(s.mutex);
    const auto signal = stop.reason == cpu::RunStopReason::memory_fault ? kSigsegv : kSigill;
    const auto action = s.actions[signal];
    const auto mask = s.masks[id];
    if (action.handler.Value() <= 1 || (mask & (UINT64_C(1) << (signal - 1))) != 0) return false;
    if (s.lifecycle && s.lifecycle->State(id).status != GuestThreadStatus::running) return false;
    saved.SetRegister(cpu::CoreRegister::pc, stop.pc.Value());
    SynchronousFault info{stop.pc.Value(), kIllIllopc};
    if (signal == kSigsegv) {
        const auto& fault = stop.fault.value();
        const bool unmapped = fault.reason == memory::FaultReason::unmapped;
        info = {fault.address.Value(), unmapped ? kSegvMaperr : kSegvAccerr, kArmDataAbortTrap,
                (unmapped ? kArmPageTranslationFault : kArmPagePermissionFault) |
                    (fault.access == memory::AccessType::write ? kArmWriteFault : 0U),
                fault.address.Value()};
    }
    const auto context = s.DeliverHandler(cpu, saved, signal, action, mask, info);
    s.recent[s.deliveries % s.recent.size()] = SignalDiagnostic{{signal, stop, saved}, context};
    const auto count = ++s.deliveries;
    if (count > 8 && !std::has_single_bit(count)) return true;
    lock.unlock();
    if (const auto binding = s.binding.lock(); binding && binding->logger) {
        try {
            binding->logger->Write(
                base::LogLevel::info, "runtime.signal", "delivered synchronous guest signal", {.guest_thread = id},
                {{"count", count},
                 {"signal", std::string{signal == kSigsegv ? "SIGSEGV" : "SIGILL"}},
                 {"pc", base::GuestAddress{stop.pc.Value()}},
                 {"address", base::GuestAddress{info.address}},
                 {"access", std::string{stop.fault ? memory::ToString(stop.fault->access) : "execute"}},
                 {"reason",
                  std::string{stop.fault ? memory::ToString(stop.fault->reason) : cpu::ToString(stop.reason)}}},
                {.mode = base::RateLimitMode::none});
        } catch (...) {
            // A failing diagnostic sink cannot undo delivery.
        }
    }
    return true;
}

memory::GuestAddress GuestSignalRuntime::Impl::DeliverHandler(cpu::Cpu& cpu, const cpu::A32State& saved,
                                                              const std::uint32_t signal, const SignalAction& action,
                                                              const std::uint64_t old_mask,
                                                              const std::optional<SynchronousFault> fault,
                                                              const ProcessSignalInfo* process) {
    const auto id = saved.ThreadId();
    const auto bit = UINT64_C(1) << (signal - 1);
    const auto alt = alternate_stacks.contains(id) ? alternate_stacks.at(id) : AlternateStack{};
    const auto sp = saved.Register(cpu::CoreRegister::sp);
    const auto alt_flags = alt.Flags(sp);
    const bool switch_stack = (action.flags & 0x08000000U) && alt_flags == 0;
    const auto top = switch_stack ? static_cast<std::uint64_t>(alt.pointer.Value()) + alt.size : sp;
    const bool rt = (action.flags & 4) != 0;
    constexpr std::uint32_t context_size = 744;
    const auto prefix = rt ? 128U : 0U;
    const auto size = prefix + context_size + 8U;
    const auto overflow = [&](std::uint64_t address) {
        std::ostringstream out;
        out << "guest signal stack overflow signal=" << signal << " thread=" << id << " stack=0x" << std::hex
            << std::setw(8) << std::setfill('0') << address << " sp=0x" << std::setw(8) << sp;
        return SyscallError(out.str());
    };
    if (top < size || top > UINT32_MAX) throw overflow(top);
    const memory::GuestAddress stack{static_cast<std::uint32_t>((top - size) & ~UINT64_C(7))};
    if ((switch_stack || alt_flags == kSsOnStack) && stack < alt.pointer) throw overflow(stack.Value());
    const auto context = stack.Add(prefix);
    std::vector<std::byte> bytes(size);
    auto word = [&](std::uint32_t offset, std::uint32_t value) {
        const auto encoded = EncodeWord(value);
        std::copy(encoded.begin(), encoded.end(), bytes.begin() + offset);
    };
    if (rt) {
        word(0, signal);
        if (fault) {
            word(8, fault->code);
            word(12, fault->address);
        } else if (process && process->child) {
            const auto& child = *process->child;
            word(8, static_cast<std::uint32_t>(child.code));
            word(12, static_cast<std::uint32_t>(child.pid));
            word(16, child.uid);
            word(20, child.status);
        } else {
            word(8, process ? (process->privileged ? 128U : 0U) : static_cast<std::uint32_t>(-6));
            word(12, process && process->privileged ? 0U : process_id);
            word(16, process && process->privileged ? 0U : user_id);
        }
    }
    word(prefix + 8, alt.pointer.Value());
    word(prefix + 12, alt_flags);
    word(prefix + 16, alt.size);
    if (fault) {
        word(prefix + 20, fault->trap_number);
        word(prefix + 24, fault->error_code);
        word(prefix + 100, fault->context_address);
    }
    word(prefix + 28, static_cast<std::uint32_t>(old_mask));
    for (std::uint32_t i = 0; i < 16; ++i) word(prefix + 32 + i * 4, saved.Register(static_cast<cpu::CoreRegister>(i)));
    word(prefix + 96, saved.Cpsr());
    word(prefix + 104, static_cast<std::uint32_t>(old_mask)); word(prefix + 108, static_cast<std::uint32_t>(old_mask >> 32));
    // ARM ucontext.uc_regspace: Linux VFP context followed by the end marker.
    word(prefix + 232, 0x56465001); word(prefix + 236, 288);
    for (std::uint32_t i = 0; i < 64; ++i) word(prefix + 240 + i * 4, saved.ExtendedRegisters()[i]);
    word(prefix + 496, saved.Fpscr()); word(prefix + 504, saved.Fpexc());
    if (trampoline.IsNull()) {
        trampoline = memory.MapAnywhere(guest_layout::kSignalTrampolines, memory.PageSize(),
                                        memory::PageProtection::read | memory::PageProtection::write);
        memory.Write32(trampoline, 0xe3a07077);  // mov r7, #119
        memory.Write32(trampoline.Add(4), 0xef000000);
        memory.Write32(trampoline.Add(8), 0xe3a070ad);  // mov r7, #173
        memory.Write32(trampoline.Add(12), 0xef000000);
        memory.Protect({trampoline, memory.PageSize()}, memory::PageProtection::read | memory::PageProtection::execute);
    }
    const bool custom_restorer = (action.flags & 0x04000000U) != 0;
    const auto restorer = custom_restorer ? action.restorer : trampoline.Add(rt ? 8 : 0);
    memory.Validate({memory::GuestAddress{action.handler.Value() & ~1U}, 2}, memory::AccessType::execute, id);
    // A custom restorer is just LR until the handler returns. siglongjmp may never use it.
    if (!custom_restorer) memory.Validate({restorer, 2}, memory::AccessType::execute, id);
    try {
        memory.Write(stack, bytes, id);
    } catch (const memory::MemoryFault&) {
        throw overflow(stack.Value());
    }
    for (auto& entry : recent) {
        if (entry && entry->context == context && entry->delivery.registers.ThreadId() == id) entry->context.reset();
    }
    masks[id] = (masks[id] | action.mask | ((action.flags & 0x40000000U) ? 0 : bit)) & ~kUnblockableSignals;
    if (action.flags & 0x80000000U) actions[signal].handler = memory::GuestAddress{0};
    auto next = saved;
    next.SetRegister(cpu::CoreRegister::r0, signal);
    if (rt) { next.SetRegister(cpu::CoreRegister::r1, stack.Value()); next.SetRegister(cpu::CoreRegister::r2, context.Value()); }
    next.SetRegister(cpu::CoreRegister::sp, stack.Value()); next.SetRegister(cpu::CoreRegister::lr, restorer.Value());
    next.SetCpsr(saved.Cpsr() & ~0x0600fc00U); // clear Thumb IT state
    next.SetState((action.handler.Value() & 1) ? cpu::ExecutionState::thumb : cpu::ExecutionState::a32);
    next.SetRegister(cpu::CoreRegister::pc, action.handler.Value() & ~1U);
    cpu.SetState(next);
    return context;
}

A32SyscallOutcome GuestSignalRuntime::Impl::Return(const A32SyscallFrame& frame) {
    std::scoped_lock lock(mutex);
    if (!frame.cpu_state) throw SyscallError("sigreturn missing CPU state");
    auto restored = *frame.cpu_state;
    const memory::GuestAddress stack{restored.Register(cpu::CoreRegister::sp)};
    if (stack.Value() & 7U) throw SyscallError("sigreturn unaligned stack");
    const bool realtime = frame.number == 173;
    const auto context = stack.Add(realtime ? 128U : 0U);
    for (std::uint32_t i = 0; i < 16; ++i)
        restored.SetRegister(static_cast<cpu::CoreRegister>(i),
                             memory.Read32(context.Add(32 + i * 4), frame.thread_id));
    const auto cpsr = memory.Read32(context.Add(96), frame.thread_id);
    if ((cpsr & 0x1f) != 0x10 || (cpsr & 0xc0)) throw SyscallError("sigreturn invalid user CPSR");
    restored.SetCpsr(cpsr);
    const auto alignment = restored.State() == cpu::ExecutionState::thumb ? 1U : 3U;
    if ((restored.Register(cpu::CoreRegister::pc) & alignment) != 0)
        throw SyscallError("sigreturn unaligned program counter");
    if (memory.Read32(context.Add(232), frame.thread_id) != 0x56465001 ||
        memory.Read32(context.Add(236), frame.thread_id) != 288)
        throw SyscallError("sigreturn invalid VFP context");
    for (std::uint8_t i = 0; i < 64; ++i)
        restored.SetExtendedRegister(
            i, memory.Read32(context.Add(240 + static_cast<std::uint32_t>(i) * 4), frame.thread_id));
    restored.SetFpscr(memory.Read32(context.Add(496), frame.thread_id));
    restored.SetFpexc(memory.Read32(context.Add(504), frame.thread_id));
    const auto mask = ReadMask(memory, context.Add(104), 8, frame.thread_id);
    if (realtime) {
        // ARM sys_rt_sigreturn uses the restored SP and only treats EFAULT as a bad uc_stack.
        static_cast<void>(SetAlternateStack(alternate_stacks[frame.thread_id], memory, context.Add(8), frame.thread_id,
                                            restored.Register(cpu::CoreRegister::sp)));
    }
    masks[frame.thread_id] = mask & ~kUnblockableSignals;
    for (auto& entry : recent) {
        if (entry && entry->context == context && entry->delivery.registers.ThreadId() == frame.thread_id) {
            entry->delivery.returned = true;
            entry->context.reset();
        }
    }
    A32SyscallOutcome outcome{std::bit_cast<std::int32_t>(restored.Register(cpu::CoreRegister::r0))};
    outcome.restored_state = restored;
    return outcome;
}

} // namespace ogplay::runtime
