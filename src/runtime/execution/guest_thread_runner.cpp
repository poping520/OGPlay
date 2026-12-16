#include "ogplay/runtime/execution/guest_thread_runner.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ogplay::runtime {
namespace {

[[nodiscard]] std::vector<std::byte> EncodeStackWords(
    const std::span<const std::uint32_t> words) {
    std::vector<std::byte> result(words.size() * sizeof(std::uint32_t));
    for (std::size_t word = 0; word < words.size(); ++word) {
        for (std::size_t byte = 0; byte < sizeof(std::uint32_t); ++byte) {
            result[word * sizeof(std::uint32_t) + byte] =
                static_cast<std::byte>(
                    (words[word] >> static_cast<unsigned>(byte * 8U)) &
                    0xffU);
        }
    }
    return result;
}

[[nodiscard]] std::string DescribeGuestCallStop(const cpu::RunResult& stopped, const cpu::A32State& state,
                                                const memory::AddressSpace& address_space,
                                                const GuestModuleLocator& locate_module,
                                                const GuestMemoryMappings& mappings) {
    return "A32 guest call stopped outside a handled boundary:\n" +
           DescribeA32GuestStop(stopped, state, address_space, locate_module, mappings.fault_detail);
}

[[nodiscard]] std::string_view ExitOriginName(
    const GuestThreadExitOrigin origin) noexcept {
    switch (origin) {
    case GuestThreadExitOrigin::none: return "none";
    case GuestThreadExitOrigin::host_request: return "host_request";
    case GuestThreadExitOrigin::syscall_exit: return "syscall_exit";
    case GuestThreadExitOrigin::syscall_exit_group: return "syscall_exit_group";
    case GuestThreadExitOrigin::signal_termination: return "signal_termination";
    }
    return "unknown";
}

[[nodiscard]] std::string DescribeGuestCallExit(const A32GuestCallFrame& frame, const std::uint64_t consumed,
                                                const cpu::RunResult& stopped, const cpu::A32State& state,
                                                const GuestThreadRuntimeState& lifecycle_state,
                                                const memory::AddressSpace& address_space,
                                                const GuestModuleLocator& locate_module,
                                                const GuestSignalBinding& signals) {
    const auto& request = lifecycle_state.exit_request;
    std::ostringstream out;
    out << "A32 guest call terminated by a guest thread exit request:\n"
        << "  call:      target=0x" << std::hex << std::setw(8)
        << std::setfill('0') << frame.target.Value()
        << " consumed=" << std::dec << consumed << " ticks\n"
        << "  exit:      origin=" << ExitOriginName(request.origin)
        << " code=" << lifecycle_state.exit_code
        << " affected_guest=" << lifecycle_state.thread_id
        << " requester_guest=" << request.requesting_thread_id << "\n";
    if (request.signal_number != 0U) {
        out << "  signal:    number=" << request.signal_number;
        if (request.signal_number == 6U) out << "(SIGABRT)";
        out << " target_guest=" << request.target_thread_id;
        switch (request.signal_source) {
        case GuestSignalSource::kill: out << " source=kill"; break;
        case GuestSignalSource::itimer: out << " source=itimer"; break;
        case GuestSignalSource::thread: out << " source=thread"; break;
        case GuestSignalSource::none: break;
        }
        out << "\n";
    }
    if (request.syscall_number != 0U) {
        out << "  request:   syscall=" << request.syscall_number;
        if (request.syscall_number == 1U) out << "(exit)";
        if (request.syscall_number == 248U) out << "(exit_group)";
        out << " pc=0x" << std::hex << std::setw(8) << std::setfill('0')
            << request.program_counter << " lr=0x" << std::setw(8)
            << request.link_register << "\n";
    }
    out << DescribeA32GuestStop(stopped, state, address_space, locate_module);
    if (signals.runtime) {
        if (const auto prior = signals.runtime->LastSynchronousSignal(request.requesting_thread_id)) {
            out << "\n  previously delivered synchronous signal (not necessarily the cause of exit): " << std::dec
                << prior->signal << (prior->signal == 11 ? "(SIGSEGV)" : "(SIGILL)")
                << " sigreturn=" << (prior->returned ? "yes" : "no") << "\n"
                << DescribeA32GuestStop(prior->stop, prior->registers, address_space, locate_module);
        }
    }
    return out.str();
}

}  // namespace

bool TryDeliverSynchronousCpuSignal(cpu::Cpu& cpu, const cpu::RunResult& stopped,
                                    const A32SyscallDispatcher& dispatcher) {
    const auto& binding = *dispatcher.signal_binding;
    if (stopped.reason == cpu::RunStopReason::memory_fault) {
        if (stopped.fault && dispatcher.memory_mappings.fault_detail &&
            !dispatcher.memory_mappings.fault_detail(stopped.fault->address).empty())
            return false;
        return binding.runtime && stopped.fault && stopped.fault->access != memory::AccessType::execute &&
               stopped.fault->reason != memory::FaultReason::misaligned &&  // SIGBUS on Linux
               binding.runtime->DeliverSynchronous(cpu, stopped);
    }
    if (stopped.reason != cpu::RunStopReason::unsupported_instruction &&
        stopped.reason != cpu::RunStopReason::undefined_instruction) {
        return false;
    }
    return binding.runtime && binding.classify_user_undefined &&
           binding.classify_user_undefined(stopped.reason, stopped.instruction, cpu.GetState().State()) &&
           binding.runtime->DeliverSynchronous(cpu, stopped);
}

SupervisorCallProgress ConsumeAndroidArmSupervisorCall(cpu::Cpu& cpu, const cpu::RunResult& stopped,
                                                       A32SyscallDispatcher& dispatcher,
                                                       const GuestSupervisorCallHandler& hle_handler,
                                                       const A32GuestFaultContext& fault_context) {
    // A fast host call deliberately exits the backend with a structured stop
    // after its noexcept callback captured the original C++ exception.  Give
    // the owning boundary first chance to restore that exception identity.
    if (stopped.reason != cpu::RunStopReason::supervisor_call &&
        stopped.reason != cpu::RunStopReason::host_call_fault) {
        return SupervisorCallProgress::not_handled;
    }
    if (stopped.reason == cpu::RunStopReason::supervisor_call) {
        if (const auto syscall = DispatchAndroidArmSupervisorCall(cpu, stopped, dispatcher)) return syscall->progress;
    }
    if (!hle_handler) return SupervisorCallProgress::not_handled;
    try {
        return hle_handler(cpu, stopped);
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const A32GuestCallError&) {
        throw;
    } catch (const std::exception& error) {
        if (!fault_context.address_space) throw;
        auto fault = stopped;
        if (const auto* memory_fault = dynamic_cast<const memory::MemoryFault*>(&error))
            fault.fault = cpu::CpuFault{memory_fault->Address(), memory_fault->Access(), memory_fault->Reason(),
                                        memory_fault->ThreadId()};
        std::throw_with_nested(A32GuestHostCallError(
            std::string(error.what()) + '\n' +
            DescribeA32GuestStop(fault, cpu.GetState(), *fault_context.address_space, fault_context.locate_module,
                                 dispatcher.memory_mappings.fault_detail)));
    }
}

A32GuestCallResult InvokeA32GuestCall(cpu::Cpu& cpu, A32SyscallDispatcher& dispatcher, GuestThreadLifecycle& lifecycle,
                                      memory::AddressSpace& address_space, const A32GuestCallFrame& frame,
                                      const memory::GuestAddress stack_top, const memory::GuestAddress return_trap,
                                      const std::uint64_t tick_budget, const GuestSupervisorCallHandler& hle_handler,
                                      const A32GuestCallSliceObserver& slice_observer,
                                      const GuestModuleLocator& locate_module) {
    if (frame.target.IsNull()) {
        throw A32GuestCallError("A32 guest call target is null");
    }
    if (return_trap.IsNull() || (return_trap.Value() & 3U) != 0U) {
        throw A32GuestCallError(
            "A32 guest call return trap must be word aligned");
    }
    if (stack_top.IsNull() || (stack_top.Value() & 7U) != 0U) {
        throw A32GuestCallError(
            "A32 guest call stack top must be 8-byte aligned");
    }
    if ((frame.stack_words.size() & 1U) != 0U) {
        throw A32GuestCallError(
            "A32 guest call stack words must preserve 8-byte alignment");
    }
    if (tick_budget == 0U) {
        throw A32GuestCallError(
            "A32 guest call requires a non-zero tick budget");
    }
    if (frame.stack_words.size() >
        std::numeric_limits<std::uint32_t>::max() /
            sizeof(std::uint32_t)) {
        throw A32GuestCallError("A32 guest call stack is too large");
    }
    const auto stack_bytes =
        static_cast<std::uint32_t>(frame.stack_words.size() *
                                   sizeof(std::uint32_t));
    const A32GuestFaultContext fault_context{&address_space, locate_module};
    if (stack_bytes > stack_top.Value()) {
        throw A32GuestCallError("A32 guest call stack address underflowed");
    }
    const memory::GuestAddress stack_pointer{
        stack_top.Value() - stack_bytes};

    auto state = cpu.GetState();
    if (state.ThreadId() == 0U) {
        throw A32GuestCallError(
            "A32 guest call requires a non-zero thread id");
    }
    base::CpuTimeBinding cpu_time(lifecycle.CpuTimeAccount(state.ThreadId()));
    const auto lifecycle_state = lifecycle.State(state.ThreadId());
    if (lifecycle_state.status != GuestThreadStatus::running) {
        throw A32GuestCallError(
            "A32 guest call requires a running lifecycle state");
    }

    const auto encoded_stack = EncodeStackWords(frame.stack_words);
    if (!encoded_stack.empty()) {
        address_space.Write(stack_pointer, encoded_stack, state.ThreadId());
    }
    state.SetState((frame.target.Value() & 1U) != 0U
                       ? cpu::ExecutionState::thumb
                       : cpu::ExecutionState::a32);
    state.SetRegister(cpu::CoreRegister::pc,
                      frame.target.Value() & ~1U);
    state.SetRegister(cpu::CoreRegister::lr, return_trap.Value());
    state.SetRegister(cpu::CoreRegister::sp, stack_pointer.Value());
    for (std::size_t index = 0; index < frame.registers.size(); ++index) {
        state.SetRegister(static_cast<cpu::CoreRegister>(index),
                          frame.registers[index]);
    }
    cpu.SetState(state);

    std::uint64_t consumed{};
    std::uint64_t watchdog_consumed{};
    while (watchdog_consumed < tick_budget) {
        if (dispatcher.signal_binding->runtime) dispatcher.signal_binding->runtime->Deliver(cpu);
        const auto current_before_run = lifecycle.State(state.ThreadId());
        if (current_before_run.status != GuestThreadStatus::running) {
            const cpu::RunResult interrupted{0, cpu::RunStopReason::halt_requested,
                memory::GuestAddress{cpu.GetState().Register(cpu::CoreRegister::pc)}, 0, 0, std::nullopt};
            const auto message = DescribeGuestCallExit(frame, consumed, interrupted, cpu.GetState(), current_before_run,
                                                       address_space, locate_module, *dispatcher.signal_binding);
            if (current_before_run.exit_request.origin == GuestThreadExitOrigin::syscall_exit ||
                current_before_run.exit_request.origin == GuestThreadExitOrigin::syscall_exit_group)
                throw A32GuestCallExit(message, current_before_run);
            throw A32GuestCallError(message);
        }
        const auto remaining = tick_budget - watchdog_consumed;
        const auto slice_ticks = std::min(remaining, dispatcher.signal_binding->runtime
            ? GuestSignalRuntime::kPollTicks : kA32GuestCallSliceTicks);
        const auto stopped = cpu.Run(slice_ticks);
        if (stopped.ticks_consumed > slice_ticks) {
            throw A32GuestCallError(
                "A32 guest call CPU exceeded its tick budget");
        }
        consumed += stopped.ticks_consumed;
        watchdog_consumed += stopped.ticks_consumed;
        if (stopped.reason == cpu::RunStopReason::supervisor_call &&
            stopped.immediate == 1U && stopped.pc == return_trap) {
            const auto returned = cpu.GetState();
            return {consumed,
                    returned.Register(cpu::CoreRegister::r0),
                    returned.Register(cpu::CoreRegister::r1)};
        }
        if (stopped.reason == cpu::RunStopReason::budget_exhausted) {
            if (watchdog_consumed >= tick_budget) break;
            if (stopped.ticks_consumed == 0U) {
                throw A32GuestCallError(
                    "A32 guest call CPU made no progress");
            }
            if (slice_observer) slice_observer(consumed);
            continue;
        }
        if (TryDeliverSynchronousCpuSignal(cpu, stopped, dispatcher)) continue;
        const auto boundary_progress =
            ConsumeAndroidArmSupervisorCall(cpu, stopped, dispatcher, hle_handler, fault_context);
        if (boundary_progress == SupervisorCallProgress::not_handled) {
            throw A32GuestCallFault(DescribeGuestCallStop(stopped, cpu.GetState(), address_space, locate_module,
                                                          dispatcher.memory_mappings));
        }
        const auto current = lifecycle.State(state.ThreadId());
        if (current.status != GuestThreadStatus::running) {
            const auto message = DescribeGuestCallExit(frame, consumed, stopped, cpu.GetState(), current, address_space,
                                                       locate_module, *dispatcher.signal_binding);
            if (current.exit_request.origin == GuestThreadExitOrigin::syscall_exit ||
                current.exit_request.origin == GuestThreadExitOrigin::syscall_exit_group)
                throw A32GuestCallExit(message, current);
            throw A32GuestCallError(message);
        }
        auto updated = cpu.GetState();
        updated.SetThreadPointer(current.thread_pointer);
        cpu.SetState(updated);
        if (slice_observer) slice_observer(consumed);
        if (frame.renewable_native_frame &&
            boundary_progress == SupervisorCallProgress::handled_advanced) {
            watchdog_consumed = 0U;
        }
    }
    const auto exhausted = cpu.GetState();
    throw A32GuestCallError(
        "A32 guest call exhausted its tick budget: consumed=" +
        std::to_string(consumed) + " pc=" +
        std::to_string(
            exhausted.Register(cpu::CoreRegister::pc)) +
        " lr=" +
        std::to_string(
            exhausted.Register(cpu::CoreRegister::lr)));
}

GuestThreadRunOutcome RunAndroidArmGuestThread(cpu::Cpu& cpu, A32SyscallDispatcher& dispatcher,
                                               GuestThreadLifecycle& lifecycle, memory::MemoryBus& memory_bus,
                                               cpu::FutexTable& futex_table, const std::uint64_t tick_budget,
                                               const GuestSupervisorCallHandler& hle_handler,
                                               const A32GuestFaultContext& fault_context,
                                               const GuestThreadExitHandler& on_exit) {
    const auto initial = cpu.GetState();
    if (initial.ThreadId() == 0) {
        throw GuestThreadLifecycleError(
            "guest thread runner requires a non-zero thread id");
    }
    base::CpuTimeBinding cpu_time(lifecycle.CpuTimeAccount(initial.ThreadId()));
    const auto runtime_state = lifecycle.State(initial.ThreadId());
    if (runtime_state.status != GuestThreadStatus::running) {
        throw GuestThreadLifecycleError(
            "guest thread runner requires a running lifecycle state");
    }
    cpu::RunResult last{0, cpu::RunStopReason::budget_exhausted,
                        memory::GuestAddress{
                            initial.Register(cpu::CoreRegister::pc)},
                        0, 0, std::nullopt};
    std::uint64_t consumed{};
    while (consumed < tick_budget) {
        if (dispatcher.signal_binding->runtime) dispatcher.signal_binding->runtime->Deliver(cpu);
        if (lifecycle.State(initial.ThreadId()).status == GuestThreadStatus::exit_requested) {
            if (on_exit) on_exit(initial.ThreadId());
            auto exit = lifecycle.CompleteExit(initial.ThreadId(), memory_bus, futex_table);
            return {consumed, GuestThreadRunStop::guest_exit, last, std::move(exit)};
        }
        last = cpu.Run(dispatcher.signal_binding->runtime ? std::min(tick_budget - consumed,
            GuestSignalRuntime::kPollTicks) : tick_budget - consumed);
        consumed += last.ticks_consumed;
        if (last.reason == cpu::RunStopReason::budget_exhausted) {
            if (last.ticks_consumed != 0 && consumed < tick_budget) continue;
            return {consumed, GuestThreadRunStop::budget_exhausted, last,
                    std::nullopt};
        }
        if (TryDeliverSynchronousCpuSignal(cpu, last, dispatcher)) continue;
        if (last.reason != cpu::RunStopReason::supervisor_call &&
            last.reason != cpu::RunStopReason::host_call_fault) {
            return {consumed, GuestThreadRunStop::cpu_stop, last,
                    std::nullopt};
        }
        if (ConsumeAndroidArmSupervisorCall(cpu, last, dispatcher, hle_handler, fault_context) ==
            SupervisorCallProgress::not_handled) {
            return {consumed, GuestThreadRunStop::unhandled_supervisor_call,
                    last, std::nullopt};
        }
        const auto state = lifecycle.State(initial.ThreadId());
        auto updated = cpu.GetState();
        updated.SetThreadPointer(state.thread_pointer);
        cpu.SetState(updated);
        if (state.status == GuestThreadStatus::exit_requested) {
            if (on_exit) on_exit(initial.ThreadId());
            auto exit = lifecycle.CompleteExit(
                initial.ThreadId(), memory_bus, futex_table);
            return {consumed, GuestThreadRunStop::guest_exit, last,
                    std::move(exit)};
        }
    }
    return {consumed, GuestThreadRunStop::budget_exhausted, last,
            std::nullopt};
}

std::string DescribeA32GuestStop(const cpu::RunResult& stopped, const cpu::A32State& state,
                                 const memory::AddressSpace& address_space, const GuestModuleLocator& locate_module,
                                 const std::function<std::string(memory::GuestAddress)>& fault_detail) {
    const auto hex32 = [](const std::uint32_t value) {
        std::ostringstream encoded;
        encoded << std::hex << std::nouppercase << std::setw(8)
                << std::setfill('0') << value;
        return "0x" + encoded.str();
    };
    const auto location = [&](const std::uint32_t address) {
        auto result = hex32(address);
        if (locate_module) {
            if (auto module = locate_module(memory::GuestAddress{address & ~1U}); !module.empty())
                result += " (" + module + ')';
        }
        return result;
    };
    const auto numeric =
        [](const std::string_view name, const std::uint8_t value) {
            return std::string{name} + "(" +
                   std::to_string(static_cast<unsigned>(value)) + ")";
        };
    auto result = "  stop:      pc=" + location(stopped.pc.Value()) +
                  " state=" + std::string{cpu::ToString(state.State())} +
                  " reason=" + numeric(cpu::ToString(stopped.reason), static_cast<std::uint8_t>(stopped.reason)) +
                  " immediate=" + std::to_string(stopped.immediate) + " instruction=" + hex32(stopped.instruction);
    if (stopped.reason == cpu::RunStopReason::unsupported_instruction) {
        const auto word = stopped.instruction;
        if ((word & 0x0f000010U) == 0x0e000010U) {
            result += "\n  coproc:    operation=" + std::string{(word & (1U << 20U)) ? "MRC" : "MCR"} +
                      " p=" + std::to_string((word >> 8U) & 15U) +
                      " opc1=" + std::to_string((word >> 21U) & 7U) +
                      " crn=" + std::to_string((word >> 16U) & 15U) +
                      " crm=" + std::to_string(word & 15U) +
                      " opc2=" + std::to_string((word >> 5U) & 7U);
        } else if ((word & 0x0fe00000U) == 0x0c400000U) {
            result += "\n  coproc:    operation=" + std::string{(word & (1U << 20U)) ? "MRRC" : "MCRR"} +
                      " p=" + std::to_string((word >> 8U) & 15U) + " rt=" + std::to_string((word >> 12U) & 15U) +
                      " rt2=" + std::to_string((word >> 16U) & 15U) + " opc1=" + std::to_string((word >> 4U) & 15U) +
                      " crm=" + std::to_string(word & 15U);
        }
    }
    if (stopped.fault.has_value()) {
        result += "\n  fault:     address=" +
                  hex32(stopped.fault->address.Value()) +
                  " access=" +
                  numeric(memory::ToString(stopped.fault->access),
                          static_cast<std::uint8_t>(stopped.fault->access)) +
                  " reason=" +
                  numeric(memory::ToString(stopped.fault->reason),
                          static_cast<std::uint8_t>(stopped.fault->reason));
        if (fault_detail) {
            const auto detail = fault_detail(stopped.fault->address);
            if (!detail.empty()) result += "\n             " + detail;
        }
    }
    result +=
        "\n  thread:    guest=" + std::to_string(state.ThreadId()) +
        "\n  registers: r0=" + hex32(state.Register(cpu::CoreRegister::r0)) +
        " r1=" + hex32(state.Register(cpu::CoreRegister::r1)) + " r2=" + hex32(state.Register(cpu::CoreRegister::r2)) +
        " r3=" + hex32(state.Register(cpu::CoreRegister::r3)) +
        "\n             r4=" + hex32(state.Register(cpu::CoreRegister::r4)) +
        " r5=" + hex32(state.Register(cpu::CoreRegister::r5)) + " r6=" + hex32(state.Register(cpu::CoreRegister::r6)) +
        " r7=" + hex32(state.Register(cpu::CoreRegister::r7)) +
        "\n             r8=" + hex32(state.Register(cpu::CoreRegister::r8)) +
        " r9=" + hex32(state.Register(cpu::CoreRegister::r9)) +
        " r10=" + hex32(state.Register(cpu::CoreRegister::r10)) +
        " r11=" + hex32(state.Register(cpu::CoreRegister::r11)) +
        "\n             r12=" + hex32(state.Register(cpu::CoreRegister::r12)) +
        " sp=" + hex32(state.Register(cpu::CoreRegister::sp)) +
        " lr=" + location(state.Register(cpu::CoreRegister::lr));
    const auto initial_fp = state.Register(cpu::CoreRegister::r11);
    result += "\n  backtrace: #0 pc=" + location(state.Register(cpu::CoreRegister::pc)) +
              " lr=" + location(state.Register(cpu::CoreRegister::lr)) + " fp=" + hex32(initial_fp);
    auto frame_pointer = initial_fp;
    constexpr std::size_t kMaximumFrames = 16;
    for (std::size_t frame = 1; frame < kMaximumFrames && frame_pointer != 0U;
         ++frame) {
        try {
            // GCC's API 19 ARM frame record points r11 at the saved LR:
            // [fp - 4] is the previous r11 and [fp] is the return address.
            if (frame_pointer < 4U || (frame_pointer & 3U) != 0U) break;
            std::array<std::byte, 8> record{};
            address_space.Read(memory::GuestAddress{frame_pointer - 4U}, record,
                               state.ThreadId());
            const auto word = [&record](const std::size_t offset) {
                std::uint32_t value{};
                for (std::size_t byte = 0; byte < 4; ++byte) {
                    value |= static_cast<std::uint32_t>(
                                 std::to_integer<std::uint8_t>(record[offset + byte]))
                             << static_cast<unsigned>(byte * 8U);
                }
                return value;
            };
            const auto previous = word(0);
            const auto saved_lr = word(4);
            if (previous == 0U && saved_lr < 4096U) {
                result += "\n             stop=end_of_frame_chain";
                break;
            }
            result += "\n             #" + std::to_string(frame) + " pc=" + location(saved_lr & ~1U) +
                      " lr=" + location(saved_lr) + " fp=" + hex32(previous);
            if (previous == 0U) break;
            if (previous <= frame_pointer || previous - frame_pointer > 1024U * 1024U) {
                result += " stop=non_monotonic";
                break;
            }
            frame_pointer = previous;
        } catch (const memory::MemoryFault&) {
            result += "\n             stop=unreadable_frame_record fp=" +
                      hex32(frame_pointer);
            break;
        }
    }
    const bool low_pc = stopped.pc.Value() < 8U;
    const auto caller = state.Register(cpu::CoreRegister::lr) & ~UINT32_C(1);
    if (low_pc) {
        result += "\n  code:      unavailable (PC is below 8)";
        if (caller < 8U) return result;
    }
    try {
        const auto code_start = low_pc ? memory::GuestAddress{caller - 8U} : stopped.pc.Subtract(8U);
        std::array<std::byte, 24> code{};
        address_space.Read(code_start, code, state.ThreadId());
        std::ostringstream encoded;
        encoded << std::hex << std::setfill('0');
        for (const auto byte : code) {
            encoded << std::setw(2)
                    << std::to_integer<std::uint32_t>(byte);
        }
        result += low_pc
            ? "\n  caller_code: address=" + hex32(code_start.Value()) + " bytes=" + encoded.str()
            : "\n  code:      pc_minus_8=" + encoded.str();
    } catch (const memory::MemoryFault&) {
    }
    return result;
}

}  // namespace ogplay::runtime
