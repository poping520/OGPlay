#include "ogplay/runtime/syscall/syscall.h"

#include "ogplay/runtime/common/guest_resource_limits.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace ogplay::runtime {
namespace {

[[nodiscard]] std::string ReadOptionalName(memory::AddressSpace& address_space, const memory::GuestAddress address,
                                           const std::uint64_t thread_id) {
    if (address.Value() == 0) return {};
    std::string result;
    result.reserve(79);
    for (std::size_t index = 0; index < 80; ++index) {
        std::byte value{};
        address_space.Read(address.Add(index), std::span{&value, 1}, thread_id);
        const auto character = std::to_integer<unsigned char>(value);
        if (character == 0) return result;
        result.push_back(static_cast<char>(character));
    }
    throw std::invalid_argument("PR_SET_VMA name is not terminated");
}

}  // namespace

void BindAndroidProcessSyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                                GuestVmaAnnotationSink vma_annotation_sink) {
    constexpr std::int32_t kEsrch = 3;
    constexpr std::int32_t kEfault = 14;
    constexpr std::int32_t kEinval = 22;
    constexpr std::uint32_t kPrSetVma = 0x53564d41U;
    constexpr std::uint32_t kPrSetVmaAnonName = 0;
    if (!vma_annotation_sink) {
        throw SyscallError("VMA annotation sink is empty");
    }
    dispatcher.Implement(122, [&address_space](const A32SyscallFrame& frame) {
        constexpr std::size_t field_size = 65;
        constexpr std::array<std::string_view, 6> fields{kGuestSysname, kGuestNodename, kGuestRelease,
                                                         kGuestVersion, kGuestMachine,  ""};
        std::array<std::byte, field_size * fields.size()> bytes{};
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (!fields[i].empty()) std::memcpy(bytes.data() + i * field_size, fields[i].data(), fields[i].size());
        }
        if (frame.arguments[0] == 0) return -kEfault;
        try {
            address_space.Write(memory::GuestAddress{frame.arguments[0]}, bytes, frame.thread_id);
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const std::overflow_error&) {
            return -kEfault;
        }
    });
    const auto cpu_threads = dispatcher.thread_state_binding;
    const auto uptime = dispatcher.uptime_nanos_binding;
    dispatcher.Implement(43, [&address_space, cpu_threads, uptime](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        try {
            if (frame.arguments[0] != 0) {
                const auto ticks = *cpu_threads ? (*cpu_threads)->CpuTicks() : GuestCpuTicks{};
                const std::array<std::uint32_t, 4> values{
                    static_cast<std::uint32_t>(ticks.user * kAndroidTickNanos / 10'000'000),
                    static_cast<std::uint32_t>(ticks.system * kAndroidTickNanos / 10'000'000), 0, 0};
                std::array<std::byte, 16> bytes{};
                for (std::size_t i = 0; i < values.size(); ++i)
                    for (unsigned j = 0; j < 4; ++j)
                        bytes[i * 4 + j] = static_cast<std::byte>(values[i] >> (j * 8));
                address_space.Write(memory::GuestAddress{frame.arguments[0]}, bytes, frame.thread_id);
            }
            const auto nanos = *uptime ? (*uptime)() : 0U;
            // Linux 3.4 ARM initializes the *64-bit* jiffies value with the
            // zero-extended u32(-300*HZ); it does not subtract INITIAL_JIFFIES here.
            const auto initial = static_cast<std::uint32_t>(0U - 300U * kAndroidKernelHz);
            const auto jiffies = initial + nanos / 1'000'000'000 * kAndroidKernelHz +
                                 nanos % 1'000'000'000 * kAndroidKernelHz / 1'000'000'000;
            A32SyscallOutcome outcome{
                std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(jiffies * kAndroidTickNanos / 10'000'000))};
            outcome.force_success = true;
            return outcome;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const std::overflow_error&) {
            return -kEfault;
        }
    });
    const auto maxrss = std::make_shared<std::atomic_uint64_t>(0);
    dispatcher.Implement(77, [&address_space, cpu_threads, maxrss](const A32SyscallFrame& frame) {
        const auto who = std::bit_cast<std::int32_t>(frame.arguments[0]);
        if (who != 0 && who != -1 && who != 1) return -kEinval;
        try {
            const memory::GuestAddress output{frame.arguments[1]};
            address_space.Validate({output, 72}, memory::AccessType::write, frame.thread_id);
            GuestCpuTicks ticks;
            if (who != -1 && *cpu_threads)
                ticks = (*cpu_threads)->CpuTicks(who == 1 ? std::optional{frame.thread_id} : std::nullopt);
            std::array<std::uint32_t, 18> values{};
            const auto user = ticks.user * kAndroidTickNanos;
            const auto system = ticks.system * kAndroidTickNanos;
            values[0] = static_cast<std::uint32_t>(user / 1'000'000'000);
            values[1] = static_cast<std::uint32_t>(user % 1'000'000'000 / 1000);
            values[2] = static_cast<std::uint32_t>(system / 1'000'000'000);
            values[3] = static_cast<std::uint32_t>(system % 1'000'000'000 / 1000);
            if (who != -1) {
                // Same virtual-private committed ARM pages used by the process
                // memory provider. High water is observed at rusage queries.
                if (const auto snapshot = address_space.TrySnapshot()) {
                    std::uint64_t pages{};
                    for (const auto count : snapshot->pages_by_protection)
                        pages += count;
                    const auto kib = pages * address_space.PageSize() / 1024;
                    auto old = maxrss->load();
                    while (old < kib && !maxrss->compare_exchange_weak(old, kib)) {
                    }
                }
                values[4] = static_cast<std::uint32_t>(std::min(maxrss->load(), std::uint64_t{INT32_MAX}));
            }
            std::array<std::byte, 72> bytes{};
            for (std::size_t i = 0; i < values.size(); ++i)
                for (unsigned j = 0; j < 4; ++j)
                    bytes[i * 4 + j] = static_cast<std::byte>(values[i] >> (j * 8));
            address_space.Write(output, bytes, frame.thread_id);
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const std::overflow_error&) {
            return -kEfault;
        } catch (const GuestThreadLifecycleError&) {
            return -3;
        }
    });
    dispatcher.Implement(191, [&address_space](const A32SyscallFrame& frame) {
        if (frame.arguments[0] >= kGuestResourceLimits.size()) return -kEinval;
        if (frame.arguments[1] == 0) return -kEfault;
        const auto& limit = kGuestResourceLimits[frame.arguments[0]];
        const std::array<std::uint32_t, 2> value{limit.soft, limit.hard};
        std::array<std::byte, 8> bytes{};
        std::memcpy(bytes.data(), value.data(), bytes.size());
        try {
            address_space.Write(memory::GuestAddress{frame.arguments[1]}, bytes, frame.thread_id);
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const std::overflow_error&) {
            return -kEfault;
        }
    });
    const auto threads = dispatcher.thread_state_binding;
    const auto identity = dispatcher.identity;
    const auto guarded = [](auto action) {
        return [action](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            try {
                return action(frame);
            } catch (const GuestThreadLifecycleError&) {
                return -3;
            } catch (const memory::MemoryFault&) {
                return -14;
            } catch (const std::overflow_error&) {
                return -14;
            } catch (const VfsError& error) {
                return -error.ErrorNumber();
            }
        };
    };
    const auto require_threads = [threads]() -> GuestThreadLifecycle& {
        if (!*threads) throw GuestThreadLifecycleError("thread state is not bound");
        return **threads;
    };
    const auto target = [require_threads, identity](const A32SyscallFrame& frame, std::uint32_t pid) {
        const auto tid = pid == 0 ? frame.thread_id : (pid == identity.process_id ? kGuestMainThreadId : pid);
        const auto state = require_threads().State(tid);
        if (state.status != GuestThreadStatus::running) throw GuestThreadLifecycleError("thread is not running");
        return state;
    };
    const auto missing = [](std::string_view id) {
        A32SyscallOutcome outcome{-kLinuxEnosys};
        outcome.unimplemented_id = id;
        return outcome;
    };
    for (const auto number : {209U, 211U}) {
        dispatcher.Implement(number, guarded([&address_space, identity](const A32SyscallFrame& frame) {
                                 const auto value = frame.number == 209 ? identity.user_id : identity.group_id;
                                 // Linux put_user short-circuits; earlier stores survive a later EFAULT.
                                 for (std::size_t i = 0; i < 3; ++i)
                                     address_space.Write32(memory::GuestAddress{frame.arguments[i]}, value,
                                                           frame.thread_id);
                                 return 0;
                             }));
    }
    for (const auto number : {241U, 242U}) {
        dispatcher.Implement(
            number, guarded([&address_space, require_threads, target, missing,
                             cores = dispatcher.cpu_count_binding](const A32SyscallFrame& frame) -> A32SyscallOutcome {
                if (!*cores)
                    return missing(frame.number == 241 ? "syscall.sched_setaffinity.device_facts"
                                                       : "syscall.sched_getaffinity.device_facts");
                const auto count = **cores;
                if (count == 0 || count > 32) throw SyscallError("invalid injected CPU count");
                const auto active = UINT32_MAX >> (32U - count);
                const auto len = frame.arguments[1];
                const memory::GuestAddress ptr{frame.arguments[2]};
                if (frame.number == 242) {
                    if (len * 8U < count || (len & 3U)) return -22;
                    const auto state = target(frame, frame.arguments[0]);
                    address_space.Write32(ptr, state.attributes.cpus_allowed & active, frame.thread_id);
                    return 4;
                }
                std::array<std::byte, 4> bytes{};
                address_space.Read(ptr, std::span{bytes}.first(std::min(len, 4U)), frame.thread_id);
                std::uint32_t mask{};
                for (unsigned i = 0; i < 4; ++i)
                    mask |= std::uint32_t{std::to_integer<unsigned char>(bytes[i])} << (i * 8U);
                const auto state = target(frame, frame.arguments[0]);
                mask &= active;  // cpuset contains all possible/active device CPUs.
                if (!mask) return -22;
                require_threads().UpdateAttributes(state.thread_id, [mask](auto& a) { a.cpus_allowed = mask; });
                return 0;
            }));
    }
    dispatcher.Implement(
        116, guarded([&address_space, threads, missing, facts = dispatcher.memory_facts_binding,
                      uptime = dispatcher.uptime_nanos_binding](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            if (!*facts || !*uptime || !*threads) return missing("syscall.sysinfo.device_facts");
            // linux/sysinfo.h on ARM: ten longs, u16 procs/pad, three u32s, eight padding bytes.
            std::array<std::byte, 64> bytes{};
            const auto put = [&](std::size_t offset, std::uint32_t value) {
                for (unsigned i = 0; i < 4; ++i)
                    bytes[offset + i] = std::byte((value >> (8U * i)) & 0xffU);
            };
            const auto elapsed = (*uptime)();
            put(0, static_cast<std::uint32_t>(elapsed / 1'000'000'000 + (elapsed % 1'000'000'000 != 0)));
            const auto& snapshot = **facts;
            // si_meminfo starts in PAGE_SIZE units; do_sysinfo converts all fields to bytes only
            // if the entire total fits in ARM unsigned long. Otherwise it keeps page units.
            const std::uint32_t unit =
                snapshot.TotalBytes() > UINT32_MAX ? static_cast<std::uint32_t>(address_space.PageSize()) : 1U;
            put(16, static_cast<std::uint32_t>(snapshot.TotalBytes() / unit));
            put(20, static_cast<std::uint32_t>(snapshot.free_kb * 1024U / unit));
            put(28, static_cast<std::uint32_t>(snapshot.buffers_kb * 1024U / unit));
            const auto states = (*threads)->States();
            const auto procs = static_cast<std::uint16_t>(std::ranges::count_if(
                states, [](const auto& state) { return state.status == GuestThreadStatus::running; }));
            bytes[40] = std::byte(procs & 0xffU);
            bytes[41] = std::byte(procs >> 8U);
            put(52, unit);
            address_space.Write(memory::GuestAddress{frame.arguments[0]}, bytes, frame.thread_id);
            return 0;
        }));
    const auto schedule = guarded([&address_space, require_threads, target](const A32SyscallFrame& frame) {
        const bool set_policy = frame.number == 156;
        const auto pid = std::bit_cast<std::int32_t>(frame.arguments[0]);
        const auto param = frame.arguments[set_policy ? 2 : 1];
        if (pid < 0 || param == 0) return -22;
        auto policy = set_policy ? std::bit_cast<std::int32_t>(frame.arguments[1]) : -1;
        if (set_policy && policy < 0) return -22;
        const auto priority =
            std::bit_cast<std::int32_t>(address_space.Read32(memory::GuestAddress{param}, frame.thread_id));
        const auto state = target(frame, static_cast<std::uint32_t>(pid));
        std::int32_t result = 0;
        require_threads().UpdateAttributes(state.thread_id, [&](auto& a) {
            const bool reset = policy < 0 ? a.reset_on_fork : (policy & 0x40000000) != 0;
            policy = policy < 0 ? a.policy : policy & ~0x40000000;
            const bool rt = policy == 1 || policy == 2;
            if ((policy != 0 && policy != 1 && policy != 2 && policy != 3 && policy != 5) || priority < 0 ||
                priority > 99 || (rt != (priority != 0))) {
                result = -22;
                return;
            }
            if (rt &&
                ((policy != a.policy && kGuestResourceLimits[14].soft == 0) ||
                 (priority > a.rt_priority && static_cast<std::uint32_t>(priority) > kGuestResourceLimits[14].soft))) {
                result = -1;
                return;
            }
            if ((a.policy == 5 && policy != 5 &&
                 static_cast<std::uint32_t>(20 - a.nice) > kGuestResourceLimits[13].soft) ||
                (a.reset_on_fork && !reset)) {
                result = -1;
                return;
            }
            a.policy = policy;
            a.rt_priority = priority;
            a.reset_on_fork = reset;
        });
        return result;
    });
    dispatcher.Implement(154, schedule);
    dispatcher.Implement(156, schedule);
    dispatcher.Implement(157, guarded([target](const A32SyscallFrame& frame) {
                             if (std::bit_cast<std::int32_t>(frame.arguments[0]) < 0) return -22;
                             const auto a = target(frame, frame.arguments[0]).attributes;
                             return a.policy | (a.reset_on_fork ? 0x40000000 : 0);
                         }));
    dispatcher.Implement(155, guarded([target, &address_space](const A32SyscallFrame& frame) {
                             if (std::bit_cast<std::int32_t>(frame.arguments[0]) < 0 || frame.arguments[1] == 0)
                                 return -22;
                             const auto a = target(frame, frame.arguments[0]).attributes;
                             address_space.Write32(memory::GuestAddress{frame.arguments[1]},
                                                   static_cast<std::uint32_t>(a.rt_priority), frame.thread_id);
                             return 0;
                         }));
    for (const auto number : {159U, 160U})
        dispatcher.Implement(number, [](const A32SyscallFrame& frame) {
            switch (frame.arguments[0]) {
            case 1:
            case 2: return frame.number == 159 ? 99 : 1;
            case 0:
            case 3:
            case 5: return 0;
            default: return -22;
            }
        });
    const auto priority = guarded([require_threads, target, identity](const A32SyscallFrame& frame) {
        const auto which = frame.arguments[0], who = frame.arguments[1];
        if (which > 2) return -22;
        std::vector<GuestThreadRuntimeState> matches;
        if (which == 0)
            matches.push_back(target(frame, who));
        else if (who == 0 || who == (which == 1 ? identity.process_id : identity.user_id)) {
            for (const auto& state : require_threads().States())
                if (state.status == GuestThreadStatus::running) matches.push_back(state);
        }
        if (matches.empty()) return -3;
        const auto nice = std::clamp(std::bit_cast<std::int32_t>(frame.arguments[2]), -20, 19);
        std::int32_t result = frame.number == 96 ? -3 : 0;
        for (const auto& state : matches) {
            if (frame.number == 96)
                result = std::max(result, 20 - state.attributes.nice);
            else
                require_threads().UpdateAttributes(state.thread_id, [&](auto& a) {
                    if ((nice < a.nice) && (static_cast<std::uint32_t>(20 - nice) > kGuestResourceLimits[13].soft))
                        throw VfsError(13, "nice exceeds RLIMIT_NICE");
                    a.nice = nice;
                });
        }
        return result;
    });
    dispatcher.Implement(96, priority);
    dispatcher.Implement(97, priority);
    const auto dumpable = std::make_shared<std::atomic<std::uint32_t>>(0);
    dispatcher.Implement(
        172, guarded([&address_space, sink = std::move(vma_annotation_sink), require_threads,
                      dumpable](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            if (frame.thread_id == 0) return -kEsrch;
            const auto option = frame.arguments[0], arg = frame.arguments[1];
            switch (option) {
            case 1:
                if (arg > 64) return -kEinval;
                require_threads().UpdateAttributes(frame.thread_id, [arg](auto& a) { a.parent_death_signal = arg; });
                return 0;
            case 2: {
                const auto state = require_threads().State(frame.thread_id);
                address_space.Write32(memory::GuestAddress{arg}, state.attributes.parent_death_signal, frame.thread_id);
                return 0;
            }
            case 3: return static_cast<std::int32_t>(dumpable->load());
            case 4:
                if (arg > 1) return -kEinval;
                dumpable->store(arg);
                return 0;
            case 13: return 0;
            case 14: return arg == 0 ? 0 : -kEinval;
            case 15: {
                std::array<char, 16> comm{};
                for (std::size_t i = 0; i < 15; ++i) {
                    comm[i] = static_cast<char>(address_space.Read8(memory::GuestAddress{arg}.Add(i), frame.thread_id));
                    if (!comm[i]) break;
                }
                require_threads().UpdateAttributes(frame.thread_id, [comm](auto& a) { a.comm = comm; });
                return 0;
            }
            case 16: {
                const auto a = require_threads().State(frame.thread_id).attributes;
                address_space.Write(memory::GuestAddress{arg}, std::as_bytes(std::span{a.comm}), frame.thread_id);
                return 0;
            }
            case 7:
            case 8:
            case 21:
            case 22:
            case 23:
            case 24:
            case 27:
            case 28:
            case 29:
            case 30:
            case 31:
            case 32:
            case 33:
            case 34:
            case 35:
            case 36:
            case 37: {
                // These are recognized by Linux 3.4 (including commoncap's security hook).
                // Preserve the argument checks performed directly in the prctl switch.
                if (option == 33 && (frame.arguments[3] || frame.arguments[4] || arg > 1 ||
                                     (arg == 0 && frame.arguments[2] != 0) || (arg == 1 && frame.arguments[2] > 2)))
                    return -kEinval;
                if (option == 34 && (arg || frame.arguments[2] || frame.arguments[3] || frame.arguments[4]))
                    return -kEinval;
                static constexpr std::array<std::string_view, 38> ids{"",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "syscall.prctl.7",
                                                                      "syscall.prctl.8",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "",
                                                                      "syscall.prctl.21",
                                                                      "syscall.prctl.22",
                                                                      "syscall.prctl.23",
                                                                      "syscall.prctl.24",
                                                                      "",
                                                                      "",
                                                                      "syscall.prctl.27",
                                                                      "syscall.prctl.28",
                                                                      "syscall.prctl.29",
                                                                      "syscall.prctl.30",
                                                                      "syscall.prctl.31",
                                                                      "syscall.prctl.32",
                                                                      "syscall.prctl.33",
                                                                      "syscall.prctl.34",
                                                                      "syscall.prctl.35",
                                                                      "syscall.prctl.36",
                                                                      "syscall.prctl.37"};
                A32SyscallOutcome outcome{-38};
                outcome.unimplemented_id = ids[option];
                return outcome;
            }
            default: break;
            }
            // ARM's UNALIGN/FPEMU/FPEXC/ENDIAN/TSC macros and unknown options return EINVAL.
            if (option != kPrSetVma || arg != kPrSetVmaAnonName || frame.arguments[3] == 0) return -kEinval;
            try {
                const memory::GuestRange range{memory::GuestAddress{frame.arguments[2]}, frame.arguments[3]};
                address_space.ValidateMapped(range, frame.thread_id);
                sink({range,
                      ReadOptionalName(address_space, memory::GuestAddress{frame.arguments[4]}, frame.thread_id)});
                return 0;
            } catch (const memory::MemoryFault&) {
                return -kEfault;
            } catch (const std::exception&) {
                return -kEinval;
            }
        }));
}

}  // namespace ogplay::runtime
