#include "ogplay/hal/native_window.h"
#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/syscall/syscall.h"

#include "guest_path_reader.h"
#include "file_transfer.h"
#include "ogplay/runtime/common/guest_resource_limits.h"
#include "poll_syscalls.h"
#include "inotify_syscalls.h"
#include "eventfd_syscalls.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ogplay::runtime {
namespace {

struct Declaration final {
    std::uint32_t number{};
    const char* name{};
    SyscallGroup group{};
};

constexpr std::array kAndroidArmBaseline{
    Declaration{1, "exit", SyscallGroup::process},
    Declaration{2, "fork", SyscallGroup::process},
    Declaration{3, "read", SyscallGroup::file},
    Declaration{4, "write", SyscallGroup::file},
    Declaration{5, "open", SyscallGroup::file},
    Declaration{6, "close", SyscallGroup::file},
    Declaration{10, "unlink", SyscallGroup::file},
    Declaration{11, "execve", SyscallGroup::process},
    Declaration{12, "chdir", SyscallGroup::file},
    Declaration{19, "lseek", SyscallGroup::file},
    Declaration{15, "chmod", SyscallGroup::file},
    Declaration{20, "getpid", SyscallGroup::process},
    Declaration{33, "access", SyscallGroup::file},
    Declaration{37, "kill", SyscallGroup::process},
    Declaration{38, "rename", SyscallGroup::file},
    Declaration{39, "mkdir", SyscallGroup::file},
    Declaration{40, "rmdir", SyscallGroup::file},
    Declaration{41, "dup", SyscallGroup::file},
    Declaration{43, "times", SyscallGroup::process},
    Declaration{42, "pipe", SyscallGroup::poll},
    Declaration{45, "brk", SyscallGroup::memory},
    Declaration{54, "ioctl", SyscallGroup::file},
    Declaration{55, "fcntl", SyscallGroup::file},
    Declaration{60, "umask", SyscallGroup::file},
    Declaration{67, "sigaction", SyscallGroup::signal},
    Declaration{72, "sigsuspend", SyscallGroup::signal},
    Declaration{73, "sigpending", SyscallGroup::signal},
    Declaration{119, "sigreturn", SyscallGroup::signal},
    Declaration{173, "rt_sigreturn", SyscallGroup::signal},
    Declaration{78, "gettimeofday", SyscallGroup::time},
    Declaration{77, "getrusage", SyscallGroup::process},
    Declaration{142, "_newselect", SyscallGroup::poll},
    Declaration{83, "symlink", SyscallGroup::file},
    Declaration{85, "readlink", SyscallGroup::file},
    Declaration{86, "uselib", SyscallGroup::process},
    Declaration{91, "munmap", SyscallGroup::memory},
    Declaration{92, "truncate", SyscallGroup::file},
    Declaration{93, "ftruncate", SyscallGroup::file},
    Declaration{63, "dup2", SyscallGroup::file},
    Declaration{64, "getppid", SyscallGroup::process},
    Declaration{94, "fchmod", SyscallGroup::file},
    Declaration{207, "fchown32", SyscallGroup::file},
    Declaration{96, "getpriority", SyscallGroup::process},
    Declaration{97, "setpriority", SyscallGroup::process},
    Declaration{99, "statfs", SyscallGroup::file},
    Declaration{100, "fstatfs", SyscallGroup::file},
    Declaration{104, "setitimer", SyscallGroup::time},
    Declaration{105, "getitimer", SyscallGroup::time},
    Declaration{108, "fstat", SyscallGroup::file},
    Declaration{114, "wait4", SyscallGroup::process},
    Declaration{116, "sysinfo", SyscallGroup::process},
    Declaration{120, "clone", SyscallGroup::thread},
    Declaration{121, "setdomainname", SyscallGroup::process},
    Declaration{122, "uname", SyscallGroup::process},
    Declaration{125, "mprotect", SyscallGroup::memory},
    Declaration{126, "sigprocmask", SyscallGroup::signal},
    Declaration{132, "getpgid", SyscallGroup::process},
    Declaration{118, "fsync", SyscallGroup::file},
    Declaration{133, "fchdir", SyscallGroup::file},
    Declaration{140, "llseek", SyscallGroup::file},
    Declaration{141, "getdents", SyscallGroup::file},
    Declaration{143, "flock", SyscallGroup::file},
    Declaration{144, "msync", SyscallGroup::memory},
    Declaration{145, "readv", SyscallGroup::file},
    Declaration{146, "writev", SyscallGroup::file},
    Declaration{148, "fdatasync", SyscallGroup::file},
    Declaration{150, "mlock", SyscallGroup::memory},
    Declaration{151, "munlock", SyscallGroup::memory},
    Declaration{152, "mlockall", SyscallGroup::memory},
    Declaration{153, "munlockall", SyscallGroup::memory},
    Declaration{154, "sched_setparam", SyscallGroup::thread},
    Declaration{155, "sched_getparam", SyscallGroup::thread},
    Declaration{156, "sched_setscheduler", SyscallGroup::thread},
    Declaration{157, "sched_getscheduler", SyscallGroup::thread},
    Declaration{159, "sched_get_priority_max", SyscallGroup::thread},
    Declaration{160, "sched_get_priority_min", SyscallGroup::thread},
    Declaration{269, "utimes", SyscallGroup::file},
    Declaration{348, "utimensat", SyscallGroup::file},
    Declaration{158, "sched_yield", SyscallGroup::thread},
    Declaration{162, "nanosleep", SyscallGroup::time},
    Declaration{163, "mremap", SyscallGroup::memory},
    Declaration{168, "poll", SyscallGroup::poll},
    Declaration{172, "prctl", SyscallGroup::process},
    Declaration{174, "rt_sigaction", SyscallGroup::signal},
    Declaration{175, "rt_sigprocmask", SyscallGroup::signal},
    Declaration{176, "rt_sigpending", SyscallGroup::signal},
    Declaration{177, "rt_sigtimedwait", SyscallGroup::signal},
    Declaration{178, "rt_sigqueueinfo", SyscallGroup::signal},
    Declaration{179, "rt_sigsuspend", SyscallGroup::signal},
    Declaration{180, "pread64", SyscallGroup::file},
    Declaration{181, "pwrite64", SyscallGroup::file},
    Declaration{212, "chown32", SyscallGroup::file},
    Declaration{198, "lchown32", SyscallGroup::file},
    Declaration{325, "fchownat", SyscallGroup::file},
    Declaration{183, "getcwd", SyscallGroup::file},
    Declaration{184, "capget", SyscallGroup::process},
    Declaration{185, "capset", SyscallGroup::process},
    Declaration{186, "sigaltstack", SyscallGroup::signal},
    Declaration{187, "sendfile", SyscallGroup::file},
    Declaration{190, "vfork", SyscallGroup::process},
    Declaration{191, "ugetrlimit", SyscallGroup::process},
    Declaration{192, "mmap2", SyscallGroup::memory},
    Declaration{194, "ftruncate64", SyscallGroup::file},
    Declaration{195, "stat64", SyscallGroup::file},
    Declaration{196, "lstat64", SyscallGroup::file},
    Declaration{197, "fstat64", SyscallGroup::file},
    Declaration{199, "getuid32", SyscallGroup::process},
    Declaration{200, "getgid32", SyscallGroup::process},
    Declaration{201, "geteuid32", SyscallGroup::process},
    Declaration{202, "getegid32", SyscallGroup::process},
    Declaration{203, "setreuid32", SyscallGroup::process},
    Declaration{204, "setregid32", SyscallGroup::process},
    Declaration{205, "getgroups32", SyscallGroup::process},
    Declaration{209, "getresuid32", SyscallGroup::process},
    Declaration{211, "getresgid32", SyscallGroup::process},
    Declaration{217, "getdents64", SyscallGroup::file},
    Declaration{220, "madvise", SyscallGroup::memory},
    Declaration{221, "fcntl64", SyscallGroup::file},
    Declaration{224, "gettid", SyscallGroup::thread},
    Declaration{238, "tkill", SyscallGroup::signal},
    Declaration{239, "sendfile64", SyscallGroup::file},
    Declaration{240, "futex", SyscallGroup::thread},
    Declaration{241, "sched_setaffinity", SyscallGroup::thread},
    Declaration{242, "sched_getaffinity", SyscallGroup::thread},
    Declaration{248, "exit_group", SyscallGroup::process},
    Declaration{250, "epoll_create", SyscallGroup::poll},
    Declaration{251, "epoll_ctl", SyscallGroup::poll},
    Declaration{252, "epoll_wait", SyscallGroup::poll},
    Declaration{256, "set_tid_address", SyscallGroup::thread},
    Declaration{263, "clock_gettime", SyscallGroup::time},
    Declaration{264, "clock_getres", SyscallGroup::time},
    Declaration{266, "statfs64", SyscallGroup::file},
    Declaration{267, "fstatfs64", SyscallGroup::file},
    Declaration{268, "tgkill", SyscallGroup::signal},
    Declaration{281, "socket", SyscallGroup::network},
    Declaration{283, "connect", SyscallGroup::network},
    Declaration{289, "send", SyscallGroup::network},
    Declaration{291, "recv", SyscallGroup::network},
    Declaration{316, "inotify_init", SyscallGroup::file},
    Declaration{317, "inotify_add_watch", SyscallGroup::file},
    Declaration{318, "inotify_rm_watch", SyscallGroup::file},
    Declaration{322, "openat", SyscallGroup::file},
    Declaration{323, "mkdirat", SyscallGroup::file},
    Declaration{327, "fstatat64", SyscallGroup::file},
    Declaration{329, "renameat", SyscallGroup::file},
    Declaration{328, "unlinkat", SyscallGroup::file},
    Declaration{332, "readlinkat", SyscallGroup::file},
    Declaration{334, "faccessat", SyscallGroup::file},
    Declaration{336, "ppoll", SyscallGroup::poll},
    Declaration{346, "epoll_pwait", SyscallGroup::poll},
    Declaration{351, "eventfd", SyscallGroup::poll},
    Declaration{356, "eventfd2", SyscallGroup::poll},
    Declaration{357, "epoll_create1", SyscallGroup::poll},
    Declaration{358, "dup3", SyscallGroup::file},
    Declaration{359, "pipe2", SyscallGroup::poll},
    Declaration{360, "inotify_init1", SyscallGroup::file},
    Declaration{384, "getrandom", SyscallGroup::process},
    Declaration{0x0f0002, "cacheflush", SyscallGroup::arm_private},
    Declaration{0x0f0005, "set_tls", SyscallGroup::arm_private},
};

}  // namespace

A32SyscallDispatcher::A32SyscallDispatcher(base::CapabilityLedger& ledger) : ledger_(ledger) {}

void A32SyscallDispatcher::Declare(const std::uint32_t number, std::string name, const SyscallGroup group) {
    if (name.empty()) throw SyscallError("syscall name is empty");
    const auto [iterator, inserted] = entries_.emplace(number, Entry{std::move(name), group, {}});
    static_cast<void>(iterator);
    if (!inserted) throw SyscallError("syscall number is already declared");
}

void A32SyscallDispatcher::Register(const std::uint32_t number, std::string name, const SyscallGroup group,
                                    Handler handler) {
    if (!handler) throw SyscallError("syscall handler is empty");
    Declare(number, std::move(name), group);
    entries_.at(number).handler = std::move(handler);
}

void A32SyscallDispatcher::Implement(const std::uint32_t number, Handler handler) {
    if (!handler) throw SyscallError("syscall handler is empty");
    const auto found = entries_.find(number);
    if (found == entries_.end()) {
        throw SyscallError("cannot implement an undeclared syscall");
    }
    if (found->second.handler) {
        throw SyscallError("syscall already has an implementation");
    }
    found->second.handler = std::move(handler);
}

std::function<void()> A32SyscallDispatcher::ReservedWindowRecorder() const {
    return [ledger = &ledger_] { ledger->RecordUnimplemented("memory.map_fixed_reserved_window", 0); };
}

void A32SyscallDispatcher::Decorate(const std::uint32_t number, Decorator decorator) {
    if (!decorator) throw SyscallError("syscall decorator is empty");
    const auto found = entries_.find(number);
    if (found == entries_.end() || !found->second.handler) {
        throw SyscallError("cannot decorate a syscall without an implementation");
    }
    found->second.handler = [previous = std::move(found->second.handler), decorator = std::move(decorator)](
                                const A32SyscallFrame& frame) { return decorator(frame, previous); };
}

void A32SyscallDispatcher::SetObserver(Observer observer) {
    observer_ = std::move(observer);
}

void A32SyscallDispatcher::SetDiagnosticObserver(DiagnosticObserver observer) {
    diagnostic_observer_ = std::move(observer);
}

A32SyscallOutcome A32SyscallDispatcher::DispatchOutcome(const A32SyscallFrame& frame) {
    const auto* lifecycle = *thread_state_binding;
    base::CpuTimeBinding cpu_time(lifecycle ? lifecycle->CpuTimeAccount(frame.thread_id) : nullptr);
    base::SystemCpuScope system_time;
    // Auditable progress table. Everything absent from this list is idle.
    // read/pread advance only when new bytes were delivered; write/pwrite
    // advance only when bytes were accepted. Futex wait residency is marked
    // by its handler because the Linux return value alone is ambiguous.
    const auto classify = [](const std::uint32_t number, const std::int32_t value) {
        switch (number) {
        case 3:    // read
        case 180:  // pread64
        case 4:    // write
        case 181:  // pwrite64
        case 187:  // sendfile
        case 239:  // sendfile64
            return value > 0 ? SupervisorCallProgress::handled_advanced : SupervisorCallProgress::handled_idle;
        default: return SupervisorCallProgress::handled_idle;
        }
    };

    const auto found = entries_.find(frame.number);
    A32SyscallOutcome outcome;
    if (found == entries_.end()) {
        ledger_.RecordUnimplemented("syscall.arm." + std::to_string(frame.number), frame.link_register);
        outcome.return_value = -kLinuxEnosys;
    } else if (!found->second.handler) {
        ledger_.RecordUnimplemented("syscall." + found->second.name, frame.link_register);
        outcome.return_value = -kLinuxEnosys;
    } else {
        std::optional<VfsThreadBinding> descriptor_scope;
        const auto descriptor_group = found->second.group == SyscallGroup::file ||
                                      found->second.group == SyscallGroup::poll ||
                                      found->second.group == SyscallGroup::network;
        // A descriptor call can park in VFS, a pipe, poll or the host network.
        // Give the native window back before entering any of those waits.
        if (descriptor_group) hal::ServiceThreadWindowMaintenance(true);
        if (auto* vfs = *filesystem_binding; vfs != nullptr && descriptor_group) {
            const auto table = *descriptor_table_binding ? (*descriptor_table_binding)(frame.thread_id)
                                                         : kVfsApplicationDescriptorTable;
            descriptor_scope.emplace(*vfs, table, [binding = signal_binding, thread = frame.thread_id] {
                return binding->runtime && thread != 0 && binding->runtime->Pending(thread);
            });
        }
        outcome = found->second.handler(frame);
        if (outcome.restart == SyscallRestart::if_sa_restart && signal_binding->runtime)
            signal_binding->runtime->RecordRestartableWait(frame);
        if (!outcome.force_success && (outcome.return_value == -kLinuxEnosys || !outcome.unimplemented_id.empty())) {
            ledger_.RecordUnimplemented(outcome.unimplemented_id.empty() ? "syscall." + found->second.name
                                                                         : std::string(outcome.unimplemented_id),
                                        frame.link_register);
        }
    }
    if (outcome.progress != SupervisorCallProgress::handled_advanced) {
        outcome.progress = classify(frame.number, outcome.return_value);
    }
    if (observer_) {
        std::scoped_lock lock(*observer_mutex_);
        observer_(frame, outcome.return_value);
    }
    if (diagnostic_observer_) diagnostic_observer_(frame, outcome);
    return outcome;
}

std::int32_t A32SyscallDispatcher::Dispatch(const A32SyscallFrame& frame) {
    return DispatchOutcome(frame).return_value;
}

SyscallCoverage A32SyscallDispatcher::Coverage() const {
    SyscallCoverage result;
    result.declared = entries_.size();
    for (const auto& [number, entry] : entries_) {
        static_cast<void>(number);
        ++result.declared_by_group[entry.group];
        if (entry.handler) {
            ++result.implemented;
            ++result.implemented_by_group[entry.group];
        }
    }
    return result;
}

A32SyscallDispatcher CreateAndroidArmSyscallDispatcher(base::CapabilityLedger& ledger,
                                                       const AndroidProcessIdentity identity) {
    A32SyscallDispatcher result{ledger};
    result.identity = identity;
    for (const auto& declaration : kAndroidArmBaseline) {
        const auto constant = [value = identity.process_id](const A32SyscallFrame&) {
            return static_cast<std::int32_t>(value);
        };
        if (declaration.number == 20) {
            result.Register(declaration.number, declaration.name, declaration.group, constant);
        } else if (declaration.number == 64) {
            result.Register(declaration.number, declaration.name, declaration.group,
                            [](const A32SyscallFrame&) { return kGuestParentProcessId; });
        } else if (declaration.number == 199 || declaration.number == 201) {
            result.Register(
                declaration.number, declaration.name, declaration.group,
                [value = identity.user_id](const A32SyscallFrame&) { return static_cast<std::int32_t>(value); });
        } else if (declaration.number == 200 || declaration.number == 202) {
            result.Register(
                declaration.number, declaration.name, declaration.group,
                [value = identity.group_id](const A32SyscallFrame&) { return static_cast<std::int32_t>(value); });
        } else if (declaration.number == 224) {
            result.Register(declaration.number, declaration.name, declaration.group,
                            [](const A32SyscallFrame& frame) { return static_cast<std::int32_t>(frame.thread_id); });
        } else {
            result.Declare(declaration.number, declaration.name, declaration.group);
        }
    }
    return result;
}

void BindAndroidTimeSyscalls(A32SyscallDispatcher& dispatcher, hal::Clock& clock, memory::AddressSpace& address_space,
                             std::function<void(std::uint64_t, std::chrono::nanoseconds)> admit_sleep,
                             std::function<std::uint64_t()> monotonic_nanos,
                             std::function<void(std::uint64_t, std::chrono::nanoseconds)> account_sleep,
                             const std::int64_t wall_epoch_millis) {
    constexpr std::int32_t kEfault = 14;
    constexpr std::int32_t kEinval = 22;
    constexpr std::int32_t kEoverflow = 75;
    const auto frequency = clock.TicksPerSecond();
    if (frequency == 0 || frequency > UINT64_C(1000000000)) {
        throw SyscallError("clock frequency cannot be represented as nanoseconds");
    }
    const auto write32 = [&address_space](const memory::GuestAddress address, const std::uint32_t value) {
        std::array<std::byte, 4> bytes{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            bytes[index] = static_cast<std::byte>((value >> static_cast<unsigned>(index * 8U)) & 0xffU);
        }
        address_space.Write(address, bytes);
    };
    const auto read32 = [&address_space](const memory::GuestAddress address, const std::uint64_t thread_id) {
        std::array<std::byte, 4> bytes{};
        address_space.Read(address, bytes, thread_id);
        std::uint32_t value{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[index]))
                     << static_cast<unsigned>(index * 8U);
        }
        return value;
    };
    const auto epoch_nanos = static_cast<std::uint64_t>(std::max<std::int64_t>(wall_epoch_millis, 0)) * 1'000'000U;
    const auto current = [&clock, frequency, epoch_nanos, nanos = std::move(monotonic_nanos)](bool wall_time) {
        if (nanos) {
            const auto elapsed = nanos() + (wall_time ? epoch_nanos : 0U);
            return std::pair<std::uint64_t, std::uint64_t>{elapsed / 1'000'000'000, elapsed % 1'000'000'000};
        }
        const auto ticks = clock.Ticks();
        const auto seconds = ticks / frequency;
        const auto remainder = ticks % frequency;
        const auto nanoseconds = remainder * UINT64_C(1000000000) / frequency;
        return std::pair{seconds, nanoseconds};
    };
    *dispatcher.uptime_nanos_binding = [current] {
        const auto [seconds, nanos] = current(false);
        return seconds * 1'000'000'000 + nanos;
    };
    *dispatcher.wall_millis_binding = [current] {
        const auto [seconds, nanos] = current(true);
        return static_cast<std::int64_t>(seconds * 1000 + nanos / 1'000'000);
    };
    const auto timer_error = [](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        if (frame.arguments[0] > 2) return -kEinval;
        A32SyscallOutcome outcome{-kLinuxEnosys};
        if (frame.number == 104)
            outcome.unimplemented_id = frame.arguments[0] == 1 ? "syscall.setitimer.virtual" : "syscall.setitimer.prof";
        else
            outcome.unimplemented_id = frame.arguments[0] == 1 ? "syscall.getitimer.virtual" : "syscall.getitimer.prof";
        return outcome;
    };
    const auto write_itimer = [&address_space, write32](const memory::GuestAddress output, GuestItimerValue value,
                                                        const std::uint64_t thread) {
        address_space.Validate({output, 16}, memory::AccessType::write, thread);
        write32(output, static_cast<std::uint32_t>(value.interval_ns / 1'000'000'000));
        write32(output.Add(4), static_cast<std::uint32_t>(value.interval_ns % 1'000'000'000 / 1000));
        write32(output.Add(8), static_cast<std::uint32_t>(value.value_ns / 1'000'000'000));
        write32(output.Add(12), static_cast<std::uint32_t>(value.value_ns % 1'000'000'000 / 1000));
    };
    dispatcher.Implement(104,
                         [&address_space, signals = dispatcher.signal_binding, timer_error,
                          write_itimer](const A32SyscallFrame& frame) -> A32SyscallOutcome {
                             try {
                                 GuestItimerValue value;
                                 if (frame.arguments[1] != 0) {
                                     const memory::GuestAddress input{frame.arguments[1]};
                                     address_space.Validate({input, 16}, memory::AccessType::read, frame.thread_id);
                                     std::array<std::int32_t, 4> words{};
                                     for (std::size_t i = 0; i < words.size(); ++i)
                                         words[i] = std::bit_cast<std::int32_t>(
                                             address_space.Read32(input.Add(i * 4), frame.thread_id));
                                     if (words[0] < 0 || words[2] < 0 || words[1] < 0 || words[1] >= 1'000'000 ||
                                         words[3] < 0 || words[3] >= 1'000'000)
                                         return -kEinval;
                                     value.interval_ns = static_cast<std::uint64_t>(words[0]) * 1'000'000'000 +
                                                         static_cast<std::uint64_t>(words[1]) * 1000;
                                     value.value_ns = static_cast<std::uint64_t>(words[2]) * 1'000'000'000 +
                                                      static_cast<std::uint64_t>(words[3]) * 1000;
                                 }
                                 if (frame.arguments[0] != 0) return timer_error(frame);
                                 if (!signals->runtime) return -kLinuxEnosys;
                                 const auto old = signals->runtime->SetRealTimer(value, frame);
                                 if (frame.arguments[2] != 0)
                                     write_itimer(memory::GuestAddress{frame.arguments[2]}, old, frame.thread_id);
                                 return 0;
                             } catch (const memory::MemoryFault&) {
                                 return -kEfault;
                             } catch (const std::overflow_error&) {
                                 return -kEfault;
                             }
                         });
    dispatcher.Implement(105,
                         [signals = dispatcher.signal_binding, timer_error,
                          write_itimer](const A32SyscallFrame& frame) -> A32SyscallOutcome {
                             if (frame.arguments[1] == 0) return -kEfault;  // Linux getitimer checks NULL before which.
                             if (frame.arguments[0] != 0) return timer_error(frame);
                             if (!signals->runtime) return -kLinuxEnosys;
                             try {
                                 write_itimer(memory::GuestAddress{frame.arguments[1]},
                                              signals->runtime->GetRealTimer(), frame.thread_id);
                                 return 0;
                             } catch (const memory::MemoryFault&) {
                                 return -kEfault;
                             } catch (const std::overflow_error&) {
                                 return -kEfault;
                             }
                         });
    // Simulated device kernel tick rate, shared by COARSE readings and CPU PROF/VIRT resolution.
    constexpr auto kTickNanos = kAndroidTickNanos;

    struct ClockKind {
        bool valid{};
        bool wall{};
        bool coarse{};
        bool cpu{};
        std::uint64_t resolution{1};
    };

    const auto classify_clock = [pid = dispatcher.identity.process_id](const A32SyscallFrame& frame) -> ClockKind {
        const auto id = static_cast<std::int32_t>(frame.arguments[0]);
        if (id < 0) {
            const auto encoded = frame.arguments[0];
            const auto type = encoded & 3U;
            const auto target = (~encoded) >> 3U;
            if (type == 3U || (target != 0 && target != pid && target != frame.thread_id)) return {};
            return {true, false, false, true, type == 2U ? 1U : kTickNanos};
        }
        switch (id) {
        case 0:
        case 8: return {true, true};
        case 1:
        case 4:
        case 7:
        case 9: return {true};
        case 5: return {true, true, true, false, kTickNanos};
        case 6: return {true, false, true, false, kTickNanos};
        case 2:
        case 3: return {true, false, false, true};
        default: return {};
        }
    };
    dispatcher.Implement(263,
                         [&address_space, write32, current, classify_clock, threads = dispatcher.thread_state_binding,
                          pid = dispatcher.identity.process_id](const A32SyscallFrame& frame) -> A32SyscallOutcome {
                             const auto kind = classify_clock(frame);
                             if (!kind.valid) return -kEinval;
                             auto [seconds, nanoseconds] = current(kind.wall);
                             if (kind.cpu) {
                                 const auto encoded = frame.arguments[0];
                                 const bool negative = std::bit_cast<std::int32_t>(encoded) < 0;
                                 const bool per_thread = negative ? (encoded & 4U) != 0 : encoded == 3;
                                 auto target = negative ? static_cast<std::uint64_t>((~encoded) >> 3U) : 0U;
                                 if (target == 0)
                                     target = frame.thread_id;
                                 else if (target == pid)
                                     target = kGuestMainThreadId;
                                 const std::optional<std::uint64_t> thread =
                                     per_thread ? std::optional{target} : std::nullopt;
                                 std::uint64_t elapsed{};
                                 if (*threads) {
                                     try {
                                         if (!negative || (encoded & 3U) == 2U)
                                             elapsed = (*threads)->CpuTime(thread).run_ns;
                                         else {
                                             const auto ticks = (*threads)->CpuTicks(thread);
                                             elapsed =
                                                 (ticks.user + ((encoded & 3U) == 0 ? ticks.system : 0)) * kTickNanos;
                                         }
                                     } catch (const GuestThreadLifecycleError&) {
                                         return -kEinval;
                                     }
                                 }
                                 seconds = elapsed / 1'000'000'000;
                                 nanoseconds = elapsed % 1'000'000'000;
                             }
                             if (seconds > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
                                 return -kEoverflow;
                             }
                             if (kind.coarse) {
                                 const auto elapsed = seconds * 1'000'000'000 + nanoseconds;
                                 const auto rounded = elapsed - elapsed % kTickNanos;
                                 seconds = rounded / 1'000'000'000;
                                 nanoseconds = rounded % 1'000'000'000;
                             }
                             try {
                                 const memory::GuestAddress output{frame.arguments[1]};
                                 address_space.Validate({output, 8}, memory::AccessType::write, frame.thread_id);
                                 write32(output, static_cast<std::uint32_t>(seconds));
                                 write32(output.Add(4), static_cast<std::uint32_t>(nanoseconds));
                                 return 0;
                             } catch (const memory::MemoryFault&) {
                                 return -kEfault;
                             }
                         });
    dispatcher.Implement(264, [&address_space, write32, classify_clock](const A32SyscallFrame& frame) {
        const auto kind = classify_clock(frame);
        if (!kind.valid) return -kEinval;
        if (frame.arguments[1] == 0) return 0;
        try {
            const memory::GuestAddress output{frame.arguments[1]};
            address_space.Validate({output, 8}, memory::AccessType::write, frame.thread_id);
            write32(output, 0);
            write32(output.Add(4), static_cast<std::uint32_t>(kind.resolution));
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        }
    });
    dispatcher.Implement(78, [&address_space, write32, current](const A32SyscallFrame& frame) {
        const auto [seconds, nanoseconds] = current(frame.number == 78 || frame.arguments[0] == 0);
        if (seconds > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            return -kEoverflow;
        }
        try {
            const memory::GuestAddress output{frame.arguments[0]};
            address_space.Validate({output, 8}, memory::AccessType::write, frame.thread_id);
            write32(output, static_cast<std::uint32_t>(seconds));
            write32(output.Add(4), static_cast<std::uint32_t>(nanoseconds / 1000U));
            if (frame.arguments[1] != 0) {
                const memory::GuestAddress timezone{frame.arguments[1]};
                address_space.Validate({timezone, 8}, memory::AccessType::write, frame.thread_id);
                write32(timezone, 0);
                write32(timezone.Add(4), 0);
            }
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        }
    });
    dispatcher.Implement(
        162,
        [&address_space, read32, signals = dispatcher.signal_binding, admit_sleep = std::move(admit_sleep),
         account_sleep = std::move(account_sleep)](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            auto progress = SupervisorCallProgress::handled_idle;
            try {
                const memory::GuestAddress request{frame.arguments[0]};
                address_space.Validate({request, 8U}, memory::AccessType::read, frame.thread_id);
                const auto seconds = std::bit_cast<std::int32_t>(read32(request, frame.thread_id));
                const auto nanoseconds = std::bit_cast<std::int32_t>(read32(request.Add(4U), frame.thread_id));
                if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1'000'000'000) {
                    return -kEinval;
                }
                const auto duration = std::chrono::seconds(seconds) + std::chrono::nanoseconds(nanoseconds);
                if (duration.count() == 0) return 0;
                hal::ServiceThreadWindowMaintenance(true);
                if (admit_sleep) admit_sleep(frame.thread_id, duration);
                if (signals->runtime) {
                    const auto result = signals->runtime->Sleep(frame.thread_id, duration);
                    if (result.waited) progress = SupervisorCallProgress::handled_advanced;
                    if (account_sleep) {
                        base::OffCpuScope off_cpu;
                        account_sleep(frame.thread_id, result.interrupted ? duration - result.remaining : duration);
                    }
                    if (result.interrupted) {
                        if (frame.arguments[1] != 0) {
                            const auto left = result.remaining.count();
                            const std::array words{static_cast<std::uint32_t>(left / 1'000'000'000),
                                                   static_cast<std::uint32_t>(left % 1'000'000'000)};
                            std::array<std::byte, 8> bytes{};
                            for (std::size_t index = 0; index < bytes.size(); ++index) {
                                bytes[index] = static_cast<std::byte>((words[index / 4] >> ((index % 4) * 8)) & 0xffU);
                            }
                            address_space.Write(memory::GuestAddress{frame.arguments[1]}, bytes, frame.thread_id);
                        }
                        // nanosleep is never restarted by SA_RESTART.
                        return {-4, progress};
                    }
                    return {0, progress};
                }
                base::OffCpuScope off_cpu;
                std::this_thread::sleep_for(duration);
                if (account_sleep) account_sleep(frame.thread_id, duration);
                return {0, SupervisorCallProgress::handled_advanced};
            } catch (const memory::MemoryFault&) {
                return {-kEfault, progress};
            }
        });
}

void BindAndroidMemorySyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                               const GuestMmapLayout mmap_layout) {
    constexpr std::int32_t kEperm = 1;
    constexpr std::int32_t kEnomem = 12;
    constexpr std::int32_t kEinval = 22;
    constexpr std::int32_t kEoverflow = 75;
    constexpr std::uint32_t kMapPrivate = 0x02;
    constexpr std::uint32_t kMapFixed = 0x10;
    constexpr std::uint32_t kMapAnonymous = 0x20;
    // Placement/commit hints with no observable effect here: pages are always
    // committed and resident (DENYWRITE 0x800, EXECUTABLE 0x1000, LOCKED 0x2000,
    // NORESERVE 0x4000, POPULATE 0x8000, NONBLOCK 0x10000, STACK 0x20000).
    // bionic pthread stacks pass MAP_NORESERVE. GROWSDOWN/HUGETLB stay unsupported.
    constexpr std::uint32_t kMapHints = 0x800U | 0x1000U | 0x2000U | 0x4000U | 0x8000U | 0x10000U | 0x20000U;

    struct State final {
        // One shared file mapping; split intervals keep sharing it.
        struct SharedSource final {
            std::shared_ptr<const VfsReadLease> lease;
            std::shared_ptr<VfsMappingWriter> writer;  // null for read-only fd sources
            std::uint64_t node_id{};
            std::uint64_t file_offset{};
            std::uint64_t address{};

            [[nodiscard]] std::uint64_t FileOffset(const std::uint64_t mapped) const {
                return file_offset + (mapped - address);
            }
        };

        struct Mapping final {
            std::uint64_t begin, end;
            std::shared_ptr<const SharedSource> shared;  // null for private mappings
            GuestFileMapping file;
            memory::PageProtection requested{memory::PageProtection::none};
            // First guest page wholly beyond EOF; may lie outside a split interval.
            std::uint64_t eof{};
            std::uint64_t file_size{};

            // MAP_SHARED|MAP_ANONYMOUS: a shmem object only this process maps.
            [[nodiscard]] bool Shmem() const { return !shared && file.shared; }
        };

        // Mutation guards may reenter through read barriers/notifications and
        // multiple views of the same node. No VFS lock is held at entry. Order:
        // mapping_mutex -> node -> VFS metadata. WriteMapped never calls observers.
        std::recursive_mutex mapping_mutex;
        std::vector<Mapping> mappings;
        std::uint64_t next_shmem_inode{1};
        // At most RLIMIT_MEMLOCK/PAGE_SIZE entries. Reserve before any memory mutation.
        std::vector<std::uint64_t> locked_pages;

        State() { locked_pages.reserve(kGuestResourceLimits[8].soft / 4096U); }

        [[nodiscard]] std::size_t LockedVm() const { return locked_pages.size(); }

        [[nodiscard]] bool Locked(std::uint64_t page) const {
            return std::ranges::find(locked_pages, page) != locked_pages.end();
        }

        void Unlock(std::uint64_t begin, std::uint64_t end) {
            std::erase_if(locked_pages, [&](auto page) { return begin <= page && page < end; });
        }

        void Lock(std::uint64_t begin, std::uint64_t end, std::uint64_t page_size) {
            for (auto page = begin; page < end; page += page_size)
                if (!Locked(page)) locked_pages.push_back(page);
        }

        // Prepare splits before mutating memory so allocation failure is atomic.
        std::vector<Mapping> Without(std::uint64_t begin, std::uint64_t end) const {
            return Without(mappings, begin, end);
        }

        static std::vector<Mapping> Without(const std::vector<Mapping>& input, std::uint64_t begin, std::uint64_t end) {
            std::vector<Mapping> result;
            result.reserve(input.size() + 1U);
            for (const auto& m : input) {
                if (m.end <= begin || m.begin >= end)
                    result.push_back(m);
                else {
                    if (m.begin < begin) {
                        auto left = m;
                        left.end = begin;
                        result.push_back(std::move(left));
                    }
                    if (m.end > end) {
                        auto right = m;
                        right.file.offset += end - m.begin;
                        right.begin = end;
                        result.push_back(std::move(right));
                    }
                }
            }
            return result;
        }

        // Publishes changed bytes of writable shared pages to the file node. The
        // mapping mutex is held; bytes past EOF never reach the file.
        void WriteBack(const memory::AddressSpace& address_space, std::uint64_t begin, std::uint64_t end,
                       std::optional<std::uint64_t> node = std::nullopt) const {
            constexpr std::size_t kChunk = 64U * 1024U;
            std::vector<std::byte> pages, stored;
            for (const auto& m : mappings) {
                if (!m.shared || !m.shared->writer || m.end <= begin || m.begin >= end) continue;
                if (node && m.shared->node_id != *node) continue;
                auto cursor = std::max(m.begin, begin);
                const auto last = std::min(m.end, end);
                while (cursor < last) {
                    const auto offset = m.shared->FileOffset(cursor);
                    if (offset >= m.shared->lease->Size()) break;
                    const auto count = static_cast<std::size_t>(
                        std::min({std::uint64_t{kChunk}, last - cursor, m.shared->lease->Size() - offset}));
                    pages.resize(count);
                    stored.resize(count);
                    address_space.ReadMapped(memory::GuestAddress{static_cast<std::uint32_t>(cursor)}, pages);
                    if (m.shared->lease->ReadAt(offset, stored) != count)
                        throw VfsError(5, "short shared mapping read");
                    for (std::size_t i = 0; i < count;) {
                        if (pages[i] == stored[i]) {
                            ++i;
                            continue;
                        }
                        const auto first = i++;
                        while (i < count && pages[i] != stored[i])
                            ++i;
                        m.shared->writer->WriteAt(offset + first, std::span{pages}.subspan(first, i - first));
                    }
                    cursor += count;
                }
            }
        }

        static std::uint64_t Eof(const Mapping& m, std::uint64_t size) {
            if (size <= m.file.offset) return m.begin;
            const auto bytes = std::min(size - m.file.offset, m.end - m.begin);
            return std::min(m.end, m.begin + ((bytes + 4095U) & ~UINT64_C(4095)));
        }

        // Caller holds mapping_mutex, never a VFS lock. Refresh only the
        // changed bytes, plus pages entering/leaving the file on a size change.
        void Refresh(memory::AddressSpace& memory, std::uint64_t node, std::uint64_t offset, std::uint64_t length,
                     std::uint64_t size) {
            std::array<std::byte, 64U * 1024U> bytes{};
            for (auto& m : mappings) {
                if (!m.shared || m.shared->node_id != node) continue;
                const auto copy = [&](std::uint64_t first, std::uint64_t last) {
                    first = std::max(first, m.file.offset);
                    last = std::min({last, size, m.file.offset + m.end - m.begin});
                    while (first < last) {
                        const auto count =
                            static_cast<std::size_t>(std::min<std::uint64_t>(bytes.size(), last - first));
                        auto output = std::span{bytes}.first(count);
                        if (m.shared->lease->ReadAt(first, output) != count) throw VfsError(5, "short mapping refresh");
                        memory.WriteMapped(
                            memory::GuestAddress{static_cast<std::uint32_t>(m.begin + first - m.file.offset)}, output);
                        first += count;
                    }
                };
                copy(offset, offset + length);
                if (size > m.file_size) copy(m.file_size, size);
                const auto eof = Eof(m, size);
                if (size < m.file_size) {
                    const auto first =
                        size <= m.file.offset ? m.begin : std::min(m.end, m.begin + size - m.file.offset);
                    const auto last = std::clamp(m.eof, m.begin, m.end);
                    bytes.fill(std::byte{});
                    for (auto cursor = first; cursor < last;) {
                        const auto count =
                            static_cast<std::size_t>(std::min<std::uint64_t>(bytes.size(), last - cursor));
                        memory.WriteMapped(memory::GuestAddress{static_cast<std::uint32_t>(cursor)},
                                           std::span{bytes}.first(count));
                        cursor += count;
                    }
                }
                if (eof != m.eof) {
                    const auto first = std::clamp(std::min(eof, m.eof), m.begin, m.end);
                    const auto last = std::clamp(std::max(eof, m.eof), m.begin, m.end);
                    if (first < last)
                        memory.Protect({memory::GuestAddress{static_cast<std::uint32_t>(first)}, last - first},
                                       eof > m.eof ? m.requested : memory::PageProtection::none);
                }
                m.eof = eof;
                m.file_size = size;
            }
        }

        std::mutex break_mutex;
        std::uint32_t current_break{guest_layout::kBrkWindow.Start().Value()};
    };

    const auto state = std::make_shared<State>();
    const auto page_size = address_space.PageSize();
    const auto aligned_size = [page_size](const std::uint32_t size) {
        if (size == 0) throw std::invalid_argument("zero mapping size");
        const auto result = (static_cast<std::uint64_t>(size) + page_size - 1U) & ~(page_size - 1U);
        if (result > std::numeric_limits<std::uint32_t>::max()) {
            throw std::overflow_error("mapping size overflows");
        }
        return static_cast<std::uint32_t>(result);
    };
    const auto protection = [](const std::uint32_t linux_protection) {
        if ((linux_protection & ~7U) != 0) {
            throw std::invalid_argument("unsupported Linux page protection");
        }
        auto result = memory::PageProtection::none;
        if ((linux_protection & 1U) != 0) {
            result = result | memory::PageProtection::read;
        }
        if ((linux_protection & 2U) != 0) {
            result = result | memory::PageProtection::read | memory::PageProtection::write;
        }
        if ((linux_protection & 4U) != 0) {
            result = result | memory::PageProtection::execute;
        }
        return result;
    };

    // Keep mmap2 and mremap on the same ARM placement policy. Each operation
    // selects and commits under the AddressSpace ledger lock.
    const auto place_mmap = [mmap_layout](const auto& allocate) { return PlaceGuestMmap(mmap_layout, allocate); };
    // Caller owns mapping_mutex. Like Linux munmap, holes are harmless.
    const auto unmap_locked = [&address_space, state](const memory::GuestRange& range) {
        address_space.RejectProtectedMutation(range, "munmap");
        auto next = state->Without(range.Start().Value(), range.EndExclusive());
        const auto mapped = address_space.DescribeMappings(range);
        state->WriteBack(address_space, range.Start().Value(), range.EndExclusive());
        for (const auto& m : mapped)
            address_space.Unmap(m.range);
        state->mappings.swap(next);
        state->Unlock(range.Start().Value(), range.EndExclusive());
    };

    auto& mappings = dispatcher.memory_mappings;
    mappings.fault_detail = [state](memory::GuestAddress address) -> std::string {
        std::scoped_lock lock(state->mapping_mutex);
        for (const auto& m : state->mappings)
            if (!m.Shmem() && m.begin <= address.Value() && address.Value() < m.end && address.Value() >= m.eof)
                return "file mapping access beyond EOF (Linux SIGBUS): path=" + m.file.path +
                       " offset=" + std::to_string(m.file.offset + address.Value() - m.begin);
        return {};
    };
    mappings.describe = [state] {
        std::scoped_lock lock(state->mapping_mutex);
        std::vector<GuestFileMapping> result;
        result.reserve(state->mappings.size());
        for (const auto& mapping : state->mappings) {
            auto file = mapping.file;
            file.range = {memory::GuestAddress{static_cast<std::uint32_t>(mapping.begin)},
                          static_cast<std::uint32_t>(mapping.end - mapping.begin)};
            result.push_back(std::move(file));
        }
        return result;
    };
    mappings.map = [&address_space, state, binding = dispatcher.filesystem_binding,
                    window_rejected = dispatcher.ReservedWindowRecorder(), page_size, aligned_size, protection,
                    place_mmap](const GuestMmapRequest& request) -> std::int64_t {
        std::scoped_lock lock(state->mapping_mutex);
        try {
            const auto size = aligned_size(request.size);
            if (std::uint64_t{request.page_offset} + size / kApi19MmapPageSize > UINT32_MAX) return -kEoverflow;
            const auto flags = request.flags;
            const auto prot = request.protection;
            const auto permissions = protection(prot);
            const auto kind = flags & 3U;
            if (kind != 1U && kind != kMapPrivate) return -kEinval;
            if ((flags & ~(3U | kMapFixed | kMapAnonymous | kMapHints)) != 0) return -kLinuxEnosys;
            const bool fixed = (flags & kMapFixed) != 0;
            std::uint32_t address = request.address.Value();
            if (fixed) {
                if (address % page_size != 0) return -kEinval;
                if (address < memory::kGuestLowGuardSize) return -kEperm;
                if (std::uint64_t{address} + size > UINT64_C(0x100000000)) return -kEnomem;
                if (address_space.OverlapsReservedWindow({memory::GuestAddress{address}, size})) {
                    window_rejected();
                    return -kEnomem;
                }
            }
            std::shared_ptr<State::SharedSource> shared;
            GuestFileMapping file{{request.address, size}, {}, 0, 0, 0, false};
            std::shared_ptr<const VfsResourceReservation> reservation;
            std::vector<std::byte> snapshot;
            bool anonymous = (flags & kMapAnonymous) != 0;
            std::uint64_t file_size{};
            std::uint64_t eof{};
            if (!anonymous) {
                auto* vfs = *binding;
                if (!vfs) return -9;
                if (const auto readable = vfs->ZeroDeviceMappingReadable(request.fd); readable.has_value()) {
                    if (!*readable || (kind == 1U && (prot & 2U) && !vfs->DescriptorStatus(request.fd).write))
                        return -13;
                    anonymous = true;
                }
            }
            const bool shmem = anonymous && kind == 1U;
            if (shmem) {
                // Every view of this shmem object lives in one address space (threads and
                // in-process fork share it), so its pages are plain anonymous memory; the
                // record gives /proc/self/maps the Linux 3.4 name and keeps madvise from zeroing it.
                file.path = "/dev/zero (deleted)";
                file.device = 4;  // 00:04, the kernel's internal shmem mount
                file.inode = state->next_shmem_inode++;
                file.shared = true;
            } else if (anonymous) {
                if (kind != kMapPrivate) return -kLinuxEnosys;
            } else {
                auto* vfs = *binding;
                if (!vfs) return -9;
                VfsMappingObserver observer;
                if (kind == 1U) {
                    observer.before_mutation =
                        [&address_space, weak = std::weak_ptr(state)](std::uint64_t node) -> std::shared_ptr<void> {
                        const auto owner = weak.lock();
                        if (!owner) return {};
                        struct Guard final {
                            std::shared_ptr<State> state;
                            std::unique_lock<std::recursive_mutex> lock;
                            explicit Guard(std::shared_ptr<State> s)
                                : state(std::move(s)), lock(state->mapping_mutex) {}
                        };
                        auto guard = std::make_shared<Guard>(owner);
                        owner->WriteBack(address_space, 0, UINT64_C(0x100000000), node);
                        return guard;
                    };
                    observer.changed = [&address_space,
                                        weak = std::weak_ptr(state)](std::uint64_t node, std::uint64_t offset,
                                                                     std::uint64_t length, std::uint64_t size) {
                        if (const auto owner = weak.lock()) {
                            std::scoped_lock refresh_lock(owner->mapping_mutex);
                            owner->Refresh(address_space, node, offset, length, size);
                        }
                    };
                }
                const auto source = vfs->CaptureMappingSource(request.fd, std::move(observer));
                const bool shared_write = kind == 1U && (prot & 2U) != 0;
                if (!source.readable || (shared_write && !source.writable)) return -13;
                if ((prot & 4U) != 0) return -kLinuxEnosys;
                const auto offset = std::uint64_t{request.page_offset} * kApi19MmapPageSize;
                file.path = source.path;
                file.offset = offset;
                file.device = source.device;
                file.inode = source.inode;
                file.shared = kind == 1U;
                if (kind == 1U) {
                    // Pages are never aliased: overlapping views of one file need that.
                    for (const auto& m : state->mappings)
                        if (m.shared && m.shared->node_id == source.node_id &&
                            (shared_write || ((static_cast<unsigned>(m.requested) & 2U) != 0)) &&
                            m.shared->FileOffset(m.begin) < offset + size && offset < m.shared->FileOffset(m.end))
                            return -kLinuxEnosys;
                    shared = std::make_shared<State::SharedSource>();
                    shared->lease = source.lease;
                    shared->writer = source.writer;
                    shared->node_id = source.node_id;
                    shared->file_offset = offset;
                }
                state->WriteBack(address_space, 0, UINT64_C(0x100000000), source.node_id);
                auto captured = source.snapshot(offset, size);
                file_size = captured.file_size;
                snapshot = std::move(captured.bytes);
                reservation = std::move(captured.reservation);
            }
            if (fixed) state->WriteBack(address_space, address, std::uint64_t{address} + size);
            auto next = fixed ? state->Without(address, std::uint64_t{address} + size) : state->mappings;
            next.reserve(next.size() + 1U);
            // Publish file pages inaccessible first. Only the prefix inside EOF
            // is then opened; a concurrent guest never sees an accessible EOF gate.
            const auto committed_permissions = anonymous ? permissions : memory::PageProtection::none;
            if (fixed) {
                address_space.ReplaceAnonymous({memory::GuestAddress{address}, size}, committed_permissions, snapshot);
                state->Unlock(address, std::uint64_t{address} + size);
            } else {
                address = place_mmap([&](const memory::GuestRange& bounds, memory::MapPlacement placement) {
                    return address_space.MapAnywhere(bounds, size, committed_permissions, snapshot, placement).Value();
                });
            }
            if (shared) shared->address = address;
            if (!anonymous || shmem) {
                State::Mapping mapping{address,  std::uint64_t{address} + size, shared, std::move(file), permissions, 0,
                                       file_size};
                eof = shmem ? mapping.end : State::Eof(mapping, file_size);
                mapping.eof = eof;
                next.push_back(std::move(mapping));
            }
            if (!anonymous && address < eof && permissions != memory::PageProtection::none)
                address_space.Protect({memory::GuestAddress{address}, eof - address}, permissions);
            std::ranges::sort(next, {}, &State::Mapping::begin);
            state->mappings.swap(next);
            if (shared && shared->writer)
                shared->writer->SetReadBarrier([&address_space, weak = std::weak_ptr(state), node = shared->node_id] {
                    const auto owner = weak.lock();
                    if (!owner) return;
                    std::scoped_lock barrier_lock(owner->mapping_mutex);
                    owner->WriteBack(address_space, 0, UINT64_C(0x100000000), node);
                });
            return address;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        } catch (const memory::ProtectedMappingError&) {
            return -kEperm;
        } catch (const std::invalid_argument&) {
            return -kEinval;
        } catch (const std::overflow_error&) {
            return -kEnomem;
        } catch (const std::exception&) {
            return -kEnomem;
        }
    };
    mappings.unmap = [state, page_size, aligned_size, unmap_locked](memory::GuestAddress address, std::uint32_t count) {
        std::scoped_lock lock(state->mapping_mutex);
        try {
            if (!address.IsAligned(page_size)) return -kEinval;
            const memory::GuestRange range{address, aligned_size(count)};
            unmap_locked(range);
            return 0;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        } catch (const memory::ProtectedMappingError&) {
            return -kEperm;
        } catch (const std::exception&) {
            return -kEinval;
        }
    };
    mappings.sync = [&address_space, state, page_size, aligned_size](memory::GuestAddress address, std::uint32_t count,
                                                                     std::uint32_t flags, std::uint64_t thread_id) {
        constexpr std::uint32_t kMsAsync = 1U, kMsInvalidate = 2U, kMsSync = 4U;
        if (!address.IsAligned(page_size) || (flags & ~(kMsAsync | kMsInvalidate | kMsSync)) != 0 ||
            (flags & (kMsAsync | kMsSync)) == (kMsAsync | kMsSync))
            return -kEinval;
        if (count == 0) return 0;
        std::scoped_lock lock(state->mapping_mutex);
        try {
            const memory::GuestRange range{address, aligned_size(count)};
            (void)thread_id;
            std::uint64_t cursor = address.Value();
            bool hole{};
            for (const auto& mapping : address_space.DescribeMappings(range)) {
                const std::uint64_t begin = mapping.range.Start().Value();
                const auto end = mapping.range.EndExclusive();
                if (begin > cursor) hole = true;
                for (auto page = begin; page < end; page += page_size)
                    if ((flags & kMsInvalidate) && state->Locked(page)) return -16;
                state->WriteBack(address_space, begin, end);
                cursor = end;
            }
            return hole || cursor < range.EndExclusive() ? -kEnomem : 0;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        } catch (const memory::MemoryFault&) {
            return -kEnomem;
        } catch (const std::overflow_error&) {
            return -kEnomem;
        }
    };
    dispatcher.Implement(192, [map = mappings.map](const A32SyscallFrame& frame) {
        const auto& a = frame.arguments;
        const auto result =
            map({memory::GuestAddress{a[0]}, a[1], a[2], a[3], std::bit_cast<std::int32_t>(a[4]), a[5]});
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(result));
    });
    dispatcher.Implement(91, [unmap = mappings.unmap](const A32SyscallFrame& frame) {
        return unmap(memory::GuestAddress{frame.arguments[0]}, frame.arguments[1]);
    });
    dispatcher.Implement(144, [sync = mappings.sync](const A32SyscallFrame& frame) {
        return sync(memory::GuestAddress{frame.arguments[0]}, frame.arguments[1], frame.arguments[2], frame.thread_id);
    });
    dispatcher.Implement(
        125, [&address_space, state, page_size, aligned_size, protection](const A32SyscallFrame& frame) {
            std::scoped_lock lock(state->mapping_mutex);
            try {
                if (frame.arguments[0] % page_size != 0) return -kEinval;
                const auto begin = std::uint64_t{frame.arguments[0]};
                const memory::GuestRange range{memory::GuestAddress{frame.arguments[0]},
                                               aligned_size(frame.arguments[1])};
                const auto end = range.EndExclusive();
                const auto permissions = protection(frame.arguments[2]);
                address_space.RejectProtectedMutation(range, "mprotect");
                address_space.ValidateMapped(range);
                for (const auto& m : state->mappings) {
                    if (m.begin >= end || begin >= m.end || m.Shmem()) continue;
                    if ((frame.arguments[2] & 4U) != 0) return -kLinuxEnosys;
                    if (m.shared && !m.shared->writer && (frame.arguments[2] & 2U)) return -13;
                    if (m.shared && (frame.arguments[2] & 2U)) {
                        const auto first = m.shared->FileOffset(std::max(begin, m.begin));
                        const auto last = m.shared->FileOffset(std::min(end, m.end));
                        for (const auto& other : state->mappings)
                            if (&other != &m && other.shared && other.shared->node_id == m.shared->node_id &&
                                other.shared->FileOffset(other.begin) < last &&
                                first < other.shared->FileOffset(other.end))
                                return -kLinuxEnosys;
                    }
                }
                auto next = state->Without(begin, end);
                next.reserve(next.size() + state->mappings.size());
                for (const auto& m : state->mappings) {
                    if (m.begin >= end || begin >= m.end) continue;
                    auto middle = m;
                    middle.begin = std::max(begin, m.begin);
                    middle.end = std::min(end, m.end);
                    middle.file.offset += middle.begin - m.begin;
                    middle.requested = permissions;
                    next.push_back(std::move(middle));
                }
                std::ranges::sort(next, {}, &State::Mapping::begin);
                // Apply the requested permissions only to pages inside EOF.
                // Holes were rejected above; anonymous and shmem have no gate.
                auto cursor = begin;
                for (const auto& m : next) {
                    if (m.end <= begin || m.begin >= end || m.Shmem()) continue;
                    const auto first = std::max(begin, m.begin);
                    const auto last = std::min(end, m.end);
                    if (cursor < first)
                        address_space.Protect(
                            {memory::GuestAddress{static_cast<std::uint32_t>(cursor)}, first - cursor}, permissions);
                    const auto gate = std::clamp(m.eof, first, last);
                    if (first < gate)
                        address_space.Protect({memory::GuestAddress{static_cast<std::uint32_t>(first)}, gate - first},
                                              permissions);
                    if (gate < last)
                        address_space.Protect({memory::GuestAddress{static_cast<std::uint32_t>(gate)}, last - gate},
                                              memory::PageProtection::none);
                    cursor = last;
                }
                if (cursor < end)
                    address_space.Protect({memory::GuestAddress{static_cast<std::uint32_t>(cursor)}, end - cursor},
                                          permissions);
                state->mappings.swap(next);
                return 0;
            } catch (const memory::ProtectedMappingError&) {
                return -kEperm;
            } catch (const std::exception&) {
                return -kEinval;
            }
        });
    for (const auto number : {150U, 151U}) {
        dispatcher.Implement(number, [&address_space, state, page_size](const A32SyscallFrame& frame) {
            std::scoped_lock lock(state->mapping_mutex);
            const auto start = std::uint64_t{frame.arguments[0]} & ~(page_size - 1U);
            // ARM unsigned long arithmetic wraps before PAGE_ALIGN, as in mm/mlock.c.
            const auto length =
                static_cast<std::uint32_t>((std::uint64_t{static_cast<std::uint32_t>(
                                                frame.arguments[1] + (frame.arguments[0] & (page_size - 1U)))} +
                                            page_size - 1U) &
                                           ~(page_size - 1U));
            const bool on = frame.number == 150;
            if (on && length / page_size + state->LockedVm() > kGuestResourceLimits[8].soft / page_size) return -12;
            const auto end = start + length;
            if (end >= memory::kGuestAddressSpaceSize && length != 0) return -22;
            for (auto page = start; page < end; page += page_size) {
                try {
                    address_space.ValidateMapped({memory::GuestAddress{static_cast<std::uint32_t>(page)}, page_size},
                                                 frame.thread_id);
                } catch (const memory::MemoryFault&) {
                    return -12;  // Earlier VMA changes survive a hole, as in do_mlock.
                }
                if (on)
                    state->Lock(page, page + page_size, page_size);
                else
                    state->Unlock(page, page + page_size);
            }
            return 0;
        });
    }
    dispatcher.Implement(152, [&address_space, state, page_size](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        const auto flags = frame.arguments[0];
        if (!flags || (flags & ~3U)) return -22;
        std::scoped_lock lock(state->mapping_mutex);
        const auto mapped = address_space.DescribeMappings();
        std::uint64_t total_vm{};
        for (const auto& m : mapped)
            total_vm += m.range.Size() / page_size;
        if ((flags & 1U) && total_vm > kGuestResourceLimits[8].soft / page_size) return -12;
        if (flags & 2U) {
            A32SyscallOutcome outcome{-kLinuxEnosys};
            outcome.unimplemented_id = "syscall.mlockall.future";
            return outcome;
        }
        for (const auto& m : mapped)
            state->Lock(m.range.Start().Value(), m.range.EndExclusive(), page_size);
        return 0;
    });
    dispatcher.Implement(153, [state](const A32SyscallFrame&) {
        std::scoped_lock lock(state->mapping_mutex);
        state->locked_pages.clear();
        return 0;
    });
    dispatcher.Implement(
        163,
        [&address_space, state, page_size, place_mmap, unmap_locked,
         window_rejected = dispatcher.ReservedWindowRecorder()](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            std::scoped_lock lock(state->mapping_mutex);
            const auto& a = frame.arguments;
            const memory::GuestAddress address{a[0]};
            const bool fixed = (a[3] & 2U) != 0;
            // Linux 3.4 PAGE_ALIGN operates on ARM unsigned long (32 bits).
            const auto align = [page_size](std::uint32_t length) {
                return static_cast<std::uint32_t>((std::uint64_t{length} + page_size - 1U) & ~(page_size - 1U));
            };
            const auto old_size = align(a[1]);
            const auto new_size = align(a[2]);
            const auto unsupported = [](std::string_view id) {
                A32SyscallOutcome outcome{-kLinuxEnosys};
                outcome.unimplemented_id = id;
                return outcome;
            };
            try {
                if ((a[3] & ~3U) != 0 || !address.IsAligned(page_size) || new_size == 0 || (fixed && (a[3] & 1U) == 0))
                    return -kEinval;
                // Preserve provider policy even for the shrink/equal fast path.
                if (old_size != 0)
                    address_space.RejectProtectedMutation(
                        {address, std::min<std::uint64_t>(old_size, memory::kGuestAddressSpaceSize - a[0])}, "mremap");
                std::optional<memory::GuestRange> target;
                if (fixed) {
                    if (a[4] % page_size != 0 || std::uint64_t{a[4]} + new_size > memory::kGuestAddressSpaceSize)
                        return -kEinval;
                    target.emplace(memory::GuestAddress{a[4]}, new_size);
                    address_space.RejectProtectedMutation(*target, "mremap");
                    if ((std::uint64_t{a[4]} <= a[0] && target->EndExclusive() > a[0]) ||
                        (a[0] <= a[4] && std::uint64_t{a[0]} + old_size > a[4]))
                        return -kEinval;
                    if (target->Overlaps(memory::LowAddressGuard())) return -kEperm;
                    if (address_space.OverlapsReservedWindow(*target)) {
                        window_rejected();
                        return -kEnomem;
                    }
                }
                if (old_size == 0) return unsupported("syscall.mremap.duplicate");
                if (!fixed && old_size >= new_size) {
                    if (old_size != new_size) unmap_locked({address.Add(new_size), old_size - new_size});
                    return std::bit_cast<std::int32_t>(a[0]);
                }

                // Approximate a VMA by equal page protection and mapping identity.
                // Include one more page so clipping cannot make a VMA prefix look eligible for in-place growth.
                const auto probe_end =
                    std::min(std::uint64_t{a[0]} + old_size + page_size, memory::kGuestAddressSpaceSize);
                const auto mapped = address_space.DescribeMappings({address, probe_end - a[0]});
                const auto vma = mapped.begin();
                if (vma == mapped.end() || !vma->range.Contains(address)) return -14;
                auto vma_end = vma->range.EndExclusive();
                const bool locked = state->Locked(a[0]);
                // mlock splits VMAs at every change of VM_LOCKED.
                if (locked) {
                    auto end = std::uint64_t{a[0]} + page_size;
                    while (end < vma_end && state->Locked(end))
                        end += page_size;
                    vma_end = std::min(vma_end, end);
                } else {
                    for (const auto page : state->locked_pages)
                        if (page > a[0]) vma_end = std::min(vma_end, page);
                }
                const State::Mapping* source_record = nullptr;
                for (const auto& m : state->mappings) {
                    if (m.begin <= a[0] && a[0] < m.end) {
                        source_record = &m;
                        vma_end = std::min(vma_end, m.end);
                        break;
                    }
                    if (m.begin > a[0]) vma_end = std::min(vma_end, m.begin);
                }
                const auto copied_size = fixed ? std::min(old_size, new_size) : old_size;
                if (copied_size > vma_end - a[0]) return -14;
                if (source_record && new_size > old_size) {
                    const auto pgoff = (source_record->file.offset + a[0] - source_record->begin) / page_size;
                    if (pgoff + new_size / page_size > UINT32_MAX) return -kEinval;
                }
                if (locked && new_size > old_size) {
                    auto locked_vm = state->LockedVm();
                    // Linux mremap_to drops target VMAs before vma_to_resize. Account
                    // for that release while preserving our atomic validation policy.
                    if (target)
                        for (const auto page : state->locked_pages)
                            if (target->Start().Value() <= page && page < target->EndExclusive()) --locked_vm;
                    if (locked_vm + (new_size - old_size) / page_size > kGuestResourceLimits[8].soft / page_size)
                        return -11;
                }
                if (source_record)
                    return unsupported(source_record->Shmem() ? "syscall.mremap.shmem" : "syscall.mremap.file");
                if (!fixed && std::uint64_t{a[0]} + old_size == vma_end &&
                    std::uint64_t{a[0]} + new_size <= memory::kGuestAddressSpaceSize) {
                    const memory::GuestRange growth{address.Add(old_size), new_size - old_size};
                    if (!address_space.OverlapsReservedWindow(growth)) {
                        try {
                            address_space.Map(growth, vma->protection);
                            if (locked) state->Lock(growth.Start().Value(), growth.EndExclusive(), page_size);
                            return std::bit_cast<std::int32_t>(a[0]);
                        } catch (const std::logic_error&) {
                            // Occupied growth pages: try MAYMOVE below.
                        }
                    }
                }
                if (!fixed && (a[3] & 1U) == 0) return -kEnomem;
                const memory::GuestRange source{address, copied_size};
                memory::GuestAddress relocated;
                if (fixed) {
                    // Prepare target/tail metadata and write-back before the atomic
                    // relocation. Linux destroys the target before source validation;
                    // OGPlay intentionally keeps it intact on validation failure.
                    auto next = state->Without(target->Start().Value(), target->EndExclusive());
                    const auto tail_begin = std::uint64_t{a[0]} + copied_size;
                    const auto old_end = std::uint64_t{a[0]} + old_size;
                    if (old_end > memory::kGuestAddressSpaceSize) return -kEinval;
                    std::vector<memory::GuestRange> tail;
                    if (tail_begin < old_end) {
                        next = State::Without(next, tail_begin, old_end);
                        for (const auto& m : mapped) {
                            const auto begin = std::max<std::uint64_t>(tail_begin, m.range.Start().Value());
                            const auto end = std::min(old_end, m.range.EndExclusive());
                            if (begin < end)
                                tail.emplace_back(memory::GuestAddress{static_cast<std::uint32_t>(begin)}, end - begin);
                        }
                        state->WriteBack(address_space, tail_begin, old_end);
                    }
                    state->WriteBack(address_space, target->Start().Value(), target->EndExclusive());
                    relocated = address_space.RelocateAnonymous(source, *target, new_size, vma->protection);
                    for (const auto& range : tail)
                        address_space.Unmap(range);
                    state->mappings.swap(next);
                    state->Unlock(target->Start().Value(), target->EndExclusive());
                    state->Unlock(tail_begin, old_end);
                } else {
                    relocated = place_mmap([&](const memory::GuestRange& bounds, memory::MapPlacement placement) {
                        return address_space.RelocateAnonymous(source, bounds, new_size, vma->protection, placement);
                    });
                }
                state->Unlock(a[0], std::uint64_t{a[0]} + copied_size);
                if (locked) state->Lock(relocated.Value(), std::uint64_t{relocated.Value()} + new_size, page_size);
                return std::bit_cast<std::int32_t>(relocated.Value());
            } catch (const memory::ProtectedMappingError&) {
                return -kEperm;
            } catch (const memory::MemoryFault&) {
                return -14;
            } catch (const VfsError& error) {
                return -error.ErrorNumber();
            } catch (const std::invalid_argument&) {
                return -kEinval;
            } catch (const std::overflow_error&) {
                return -kEinval;
            } catch (const std::exception&) {
                return -kEnomem;
            }
        });
    dispatcher.Implement(220, [&address_space, state, page_size, aligned_size](const A32SyscallFrame& frame) {
        constexpr std::uint32_t kMadvDontneed = 4;
        const auto supported_advice = [](const std::uint32_t advice) {
            return advice <= kMadvDontneed || (advice >= 12U && advice <= 15U);
        };
        if (frame.arguments[0] % page_size != 0 || !supported_advice(frame.arguments[2])) {
            return -kEinval;
        }
        std::scoped_lock lock(state->mapping_mutex);
        try {
            const auto size = aligned_size(frame.arguments[1]);
            const memory::GuestRange range{memory::GuestAddress{frame.arguments[0]}, size};
            // Linux refills discarded file pages from the file, never zero;
            // snapshot mappings keep no source to refill from.
            const auto end = std::uint64_t{frame.arguments[0]} + size;
            if (frame.arguments[2] == kMadvDontneed)
                for (const auto page : state->locked_pages)
                    if (frame.arguments[0] <= page && page < end) return -kEinval;
            if (frame.arguments[2] == kMadvDontneed)
                for (const auto& m : state->mappings)
                    if (m.begin < end && frame.arguments[0] < m.end && !m.Shmem()) return -kLinuxEnosys;
            if (frame.arguments[2] != kMadvDontneed) {
                address_space.ValidateMapped(range, frame.thread_id);
                return 0;
            }
            // Shmem pages refault from their object with the old bytes; only
            // private anonymous pages read back as zero.
            address_space.RejectProtectedMutation(range, "madvise");
            address_space.ValidateMapped(range, frame.thread_id);
            std::uint64_t cursor = frame.arguments[0];
            const auto discard = [&](const std::uint64_t until) {
                if (until > cursor)
                    address_space.DiscardAnonymous({memory::GuestAddress{static_cast<std::uint32_t>(cursor)},
                                                    static_cast<std::uint32_t>(until - cursor)},
                                                   frame.thread_id);
            };
            for (const auto& m : state->mappings) {
                if (m.end <= cursor || m.begin >= end) continue;
                discard(m.begin);
                cursor = m.end;
            }
            discard(end);
            return 0;
        } catch (const memory::ProtectedMappingError&) {
            return -kEperm;
        } catch (const memory::MemoryFault&) {
            return -kEnomem;
        } catch (const std::exception&) {
            return -kEinval;
        }
    });
    dispatcher.Implement(45, [&address_space, state, page_size](const A32SyscallFrame& frame) {
        std::scoped_lock lock(state->break_mutex, state->mapping_mutex);
        const auto requested = frame.arguments[0];
        if (requested == 0) {
            return std::bit_cast<std::int32_t>(state->current_break);
        }
        if (requested < guest_layout::kBrkWindow.Start().Value() ||
            requested >= guest_layout::kBrkWindow.EndExclusive()) {
            return std::bit_cast<std::int32_t>(state->current_break);
        }
        const auto old_page = (static_cast<std::uint64_t>(state->current_break) + page_size - 1U) & ~(page_size - 1U);
        const auto new_page = (static_cast<std::uint64_t>(requested) + page_size - 1U) & ~(page_size - 1U);
        try {
            if (new_page > old_page) {
                address_space.Map({memory::GuestAddress{static_cast<std::uint32_t>(old_page)}, new_page - old_page},
                                  memory::PageProtection::read | memory::PageProtection::write);
            } else if (new_page < old_page) {
                address_space.Unmap({memory::GuestAddress{static_cast<std::uint32_t>(new_page)}, old_page - new_page});
                state->Unlock(new_page, old_page);
            }
            state->current_break = requested;
        } catch (const std::exception&) {
        }
        return std::bit_cast<std::int32_t>(state->current_break);
    });
}

void BindAndroidThreadSyscalls(A32SyscallDispatcher& dispatcher, cpu::FutexTable& futex_table,
                               memory::MemoryBus& memory_bus,
                               std::function<std::optional<std::chrono::nanoseconds>(std::uint64_t)> wait_limit,
                               std::function<void(std::uint64_t, std::chrono::nanoseconds)> account_timeout) {
    dispatcher.signal_binding->waiters = &futex_table;
    constexpr std::int32_t kEagain = 11;
    constexpr std::int32_t kEfault = 14;
    constexpr std::int32_t kEinval = 22;
    constexpr std::int32_t kEnotsup = 95;
    constexpr std::int32_t kEtimedout = 110;
    constexpr std::uint32_t kFutexWait = 0;
    constexpr std::uint32_t kFutexWake = 1;
    constexpr std::uint32_t kFutexPrivateFlag = 128;
    constexpr std::uint32_t kFutexClockRealtime = 256;
    dispatcher.Implement(
        240,
        [binding = dispatcher.signal_binding, &futex_table, &memory_bus, wait_limit = std::move(wait_limit),
         account_timeout = std::move(account_timeout)](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            const memory::GuestAddress address{frame.arguments[0]};
            if (!address.IsAligned(4)) return -kEinval;
            const auto operation = frame.arguments[1];
            if ((operation & kFutexClockRealtime) != 0) return -kEnotsup;
            const auto command = operation & ~kFutexPrivateFlag;
            try {
                if (command == kFutexWait) {
                    std::optional<std::chrono::nanoseconds> timeout;
                    const memory::GuestAddress timeout_address{frame.arguments[3]};
                    if (!timeout_address.IsNull()) {
                        const auto seconds =
                            std::bit_cast<std::int32_t>(memory_bus.Read32(timeout_address, frame.thread_id));
                        const auto nanoseconds =
                            std::bit_cast<std::int32_t>(memory_bus.Read32(timeout_address.Add(4), frame.thread_id));
                        if (seconds < 0 || nanoseconds < 0 || nanoseconds >= 1'000'000'000) {
                            return -kEinval;
                        }
                        timeout = std::chrono::seconds(seconds) + std::chrono::nanoseconds(nanoseconds);
                    }
                    if (wait_limit) {
                        const auto limit = wait_limit(frame.thread_id);
                        if (limit && (!timeout || *limit < *timeout)) timeout = limit;
                    }
                    if (memory_bus.Read32(address, frame.thread_id) == frame.arguments[2])
                        hal::ServiceThreadWindowMaintenance(true);
                    // Remember a signal across the waiter's final predicate check.
                    // Host InterruptAll cleanup alone must never replay the SVC.
                    bool signal_interrupted{};
                    const auto result =
                        futex_table.Wait(memory_bus, address, frame.arguments[2], frame.thread_id, timeout, [&] {
                            if (binding->runtime && binding->runtime->Pending(frame.thread_id))
                                signal_interrupted = true;
                            return signal_interrupted;
                        });
                    const auto parked =
                        result == cpu::FutexWaitResult::awoken ||
                        result == cpu::FutexWaitResult::interrupted_after_wait ||
                        (result == cpu::FutexWaitResult::timed_out && timeout.has_value() && timeout->count() > 0);
                    const auto progress =
                        parked ? SupervisorCallProgress::handled_advanced : SupervisorCallProgress::handled_idle;
                    std::int32_t value{-kEagain};
                    if (result == cpu::FutexWaitResult::awoken) {
                        value = 0;
                    } else if (result == cpu::FutexWaitResult::timed_out) {
                        value = -kEtimedout;
                        // Only an elapsed timeout is reported; woken waits depend on host scheduling.
                        if (account_timeout && timeout && timeout->count() > 0) {
                            base::OffCpuScope off_cpu;
                            account_timeout(frame.thread_id, *timeout);
                        }
                    } else if (result == cpu::FutexWaitResult::interrupted ||
                               result == cpu::FutexWaitResult::interrupted_after_wait) {
                        // A guest timeout uses ERESTART_RESTARTBLOCK. A handler must see EINTR,
                        // never a fresh relative timeout. An owner wait limit is not a guest timeout.
                        return A32SyscallOutcome::Interrupted(signal_interrupted && timeout_address.IsNull()
                                                                  ? SyscallRestart::if_sa_restart
                                                                  : SyscallRestart::never,
                                                              progress);
                    }
                    return {value, progress};
                }
                if (command == kFutexWake) {
                    const auto count = futex_table.Wake(address, frame.arguments[2]);
                    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
                        return std::numeric_limits<std::int32_t>::max();
                    }
                    return static_cast<std::int32_t>(count);
                }
                return -kLinuxEnosys;
            } catch (const memory::MemoryFault&) {
                return -kEfault;
            } catch (const std::invalid_argument&) {
                return -kEinval;
            }
        });
    dispatcher.Implement(158, [](const A32SyscallFrame&) {
        std::this_thread::yield();
        return 0;
    });
}

void BindAndroidFileSyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs,
                             memory::AddressSpace& address_space, GuestIoSink io_sink, GuestPollWaitHooks poll_wait) {
    *dispatcher.filesystem_binding = &vfs;
    constexpr std::int32_t kEfault = 14;
    constexpr std::int32_t kEinval = 22;
    constexpr std::int32_t kEoverflow = 75;
    for (const auto number : {187U, 239U}) {
        dispatcher.Implement(number, [&vfs, &address_space](const A32SyscallFrame& frame) -> A32SyscallOutcome {
            try {
                const auto out_fd = std::bit_cast<std::int32_t>(frame.arguments[0]);
                const auto in_fd = std::bit_cast<std::int32_t>(frame.arguments[1]);
                const memory::GuestAddress offset{frame.arguments[2]};
                const bool explicit_offset = offset.Value() != 0;
                const bool wide = frame.number == 239;
                std::int64_t pos{};
                if (explicit_offset) {
                    if (wide)
                        pos = std::bit_cast<std::int64_t>(address_space.Read64(offset, frame.thread_id));
                    else
                        pos = std::bit_cast<std::int32_t>(address_space.Read32(offset, frame.thread_id));
                }
                const auto result =
                    syscall_detail::SendFile(vfs, out_fd, in_fd, pos, explicit_offset, frame.arguments[3],
                                             explicit_offset && !wide ? INT32_MAX : INT64_MAX);
                // Both wrappers write back even when do_sendfile returned an error.
                if (explicit_offset) {
                    if (wide)
                        address_space.Write64(offset, std::bit_cast<std::uint64_t>(pos), frame.thread_id);
                    else
                        address_space.Write32(offset, static_cast<std::uint32_t>(pos), frame.thread_id);
                }
                return result;
            } catch (const memory::MemoryFault&) {
                return -14;
            } catch (const std::overflow_error&) {
                return -14;
            }
        });
    }

    // fd 0/1/2 and /dev/log/* are VFS stream endpoints, so they follow the
    // descriptor table (dup, close, inheritance by virtual processes). The
    // syscall layer recognises its own endpoints by kind and keeps emitting
    // them to the io sink with the writing guest thread.
    constexpr std::uint32_t kEndpointKindBase = 0x4f470000U;
    constexpr std::uint32_t kStdinKind = kEndpointKindBase;
    const auto stream_kind = [](const GuestIoStream stream) {
        return kEndpointKindBase + 1U + static_cast<std::uint32_t>(stream);
    };
    const auto make_endpoint = [io_sink, stream_kind](std::string name, const std::optional<GuestIoStream> stream,
                                                      const bool readable, const bool writable) {
        auto endpoint = std::make_shared<VfsStreamEndpoint>();
        endpoint->name = name;
        endpoint->kind = stream ? stream_kind(*stream) : kStdinKind;
        endpoint->readable = readable;
        endpoint->writable = writable;
        if (stream && writable && io_sink) {
            endpoint->write = [io_sink, stream = *stream, name = std::move(name)](std::span<const std::byte> bytes) {
                io_sink({stream, name, std::vector<std::byte>(bytes.begin(), bytes.end()), 0});
            };
        }
        return endpoint;
    };
    vfs.InstallStreamEndpoint(0, make_endpoint("stdin", std::nullopt, true, false));
    vfs.InstallStreamEndpoint(1, make_endpoint("stdout", GuestIoStream::stdout_stream, false, true));
    vfs.InstallStreamEndpoint(2, make_endpoint("stderr", GuestIoStream::stderr_stream, false, true));
    struct DiagnosticEndpoint final {
        std::string path;
        std::optional<GuestIoStream> stream;
        bool read{};
        bool write{};
    };

    // Endpoint installed by this layer behind `descriptor` in the calling
    // thread's table, if any.
    const auto diagnostic = [&vfs, stream_kind](const std::int32_t descriptor) -> std::optional<DiagnosticEndpoint> {
        const auto endpoint = vfs.StreamEndpoint(descriptor);
        if (!endpoint || (endpoint->kind & 0xffff0000U) != kEndpointKindBase) return std::nullopt;
        std::optional<GuestIoStream> stream;
        for (const auto candidate :
             {GuestIoStream::stdout_stream, GuestIoStream::stderr_stream, GuestIoStream::android_log})
            if (endpoint->kind == stream_kind(candidate)) stream = candidate;
        VfsOpenStatus status;
        try {
            status = vfs.DescriptorStatus(descriptor);
        } catch (const VfsError&) {
            return std::nullopt;
        }
        return DiagnosticEndpoint{endpoint->name, stream, status.read, status.write};
    };
    const auto open = [&vfs, &address_space, io_sink,
                       make_endpoint](const std::uint32_t path, const std::uint32_t flags, const std::uint32_t mode,
                                      const std::uint32_t dirfd = 0xffffff9cU) -> A32SyscallOutcome {
        try {
            const auto guest_path = syscall_detail::ReadGuestPathAt(address_space, dirfd, path);
            const auto decoded = DecodeArmLinuxOpenFlags(flags);
            if (!decoded.unimplemented_id.empty()) {
                A32SyscallOutcome outcome{-kEinval};
                outcome.unimplemented_id = decoded.unimplemented_id;
                return outcome;
            }
            auto open_options = decoded.options;
            open_options.creation_mode = mode;
            if (io_sink && guest_path.starts_with("/dev/log/") && open_options.write) {
                return vfs.OpenStreamEndpoint(
                    make_endpoint(guest_path, GuestIoStream::android_log, open_options.read, true),
                    {.read = open_options.read,
                     .write = true,
                     .append = open_options.append,
                     .non_blocking = open_options.non_blocking,
                     .large_file = open_options.large_file,
                     .no_follow = open_options.no_follow,
                     .sync = open_options.sync,
                     .direct = open_options.direct,
                     .no_atime = open_options.no_atime});
            }
            const auto descriptor = vfs.Open(guest_path, open_options);
            if (decoded.close_on_exec) vfs.SetCloseOnExec(descriptor, true);
            return descriptor;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const std::overflow_error&) {
            return -kEfault;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    };
    dispatcher.Implement(5, [open](const A32SyscallFrame& frame) {
        return open(frame.arguments[0], frame.arguments[1], frame.arguments[2]);
    });
    dispatcher.Implement(322, [open](const A32SyscallFrame& frame) {
        return open(frame.arguments[1], frame.arguments[2], frame.arguments[3], frame.arguments[0]);
    });
    dispatcher.Implement(3, [&vfs, &address_space, diagnostic](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        if (const auto found = diagnostic(std::bit_cast<std::int32_t>(frame.arguments[0]))) {
            // stdin has no host input. Reads of Android log devices are
            // still unsupported even if opened with read permission.
            if (!found->read) return -9;
            return !found->stream ? 0 : -kLinuxEnosys;
        }
        return syscall_detail::TransferFile(vfs, address_space, frame, false);
    });
    dispatcher.Implement(41, [&vfs](const A32SyscallFrame& frame) {
        try {
            return vfs.Duplicate(std::bit_cast<std::int32_t>(frame.arguments[0]));
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    });
    // dup2 and dup3. dup3 rejects equal numbers and flags other than O_CLOEXEC.
    const auto duplicate_to = [&vfs](const std::int32_t source, const std::int32_t target, const bool cloexec) {
        try {
            vfs.DuplicateTo(source, target, cloexec);
            return target;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    };
    dispatcher.Implement(63, [duplicate_to](const A32SyscallFrame& frame) {
        return duplicate_to(std::bit_cast<std::int32_t>(frame.arguments[0]),
                            std::bit_cast<std::int32_t>(frame.arguments[1]), false);
    });
    dispatcher.Implement(358, [duplicate_to](const A32SyscallFrame& frame) {
        constexpr std::uint32_t kCloseOnExec = 0x80000;
        if ((frame.arguments[2] & ~kCloseOnExec) != 0 || frame.arguments[0] == frame.arguments[1]) return -kEinval;
        return duplicate_to(std::bit_cast<std::int32_t>(frame.arguments[0]),
                            std::bit_cast<std::int32_t>(frame.arguments[1]), frame.arguments[2] != 0);
    });
    // Linux 3.4 fs/locks.c: POSIX locks belong to the process, so this single
    // guest process cannot conflict with itself. Validate the ABI/range/access
    // without retaining locks or introducing a wait path.
    const auto record_lock = [&vfs, &address_space](const A32SyscallFrame& frame) -> std::int32_t {
        const auto fd = std::bit_cast<std::int32_t>(frame.arguments[0]);
        const auto command = frame.arguments[1];
        const auto status = vfs.DescriptorStatus(fd);  // EBADF precedes command/pointer checks.
        const bool wide = command >= 12;
        if (wide && frame.number != 221) return -22;
        const bool query = command == 5 || command == 12;
        const auto address = memory::GuestAddress{frame.arguments[2]};
        std::array<std::byte, 32> storage{};
        auto bytes = std::span(storage).first(wide ? 32 : 16);
        address_space.Read(address, bytes, frame.thread_id);
        const auto word = [&bytes](std::size_t offset, std::size_t width) {
            std::uint64_t value{};
            for (std::size_t i = 0; i < width; ++i)
                value |= std::to_integer<std::uint64_t>(bytes[offset + i]) << (8U * i);
            return value;
        };
        const auto type = static_cast<std::uint16_t>(word(0, 2));
        const auto whence = static_cast<std::uint16_t>(word(2, 2));
        const auto start = wide ? std::bit_cast<std::int64_t>(word(8, 8))
                                : std::int64_t{std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(word(4, 4)))};
        const auto length = wide ? std::bit_cast<std::int64_t>(word(16, 8))
                                 : std::int64_t{std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(word(8, 4)))};
        if (query && type != 0 && type != 1) return -22;
        std::uint64_t base{};
        if (whence == 1) {
            try {
                base = vfs.Seek(fd, 0, VfsSeekWhence::current);
            } catch (const VfsError& error) {
                // Nonseekable inodes still have f_pos=0 for POSIX record locks.
                if (error.ErrorNumber() != 29) throw;
            }
        } else if (whence == 2) {
            if (!vfs.StreamEndpoint(fd)) base = vfs.DescriptorInfo(fd).size;
        } else if (whence != 0) {
            return -22;
        }
        const auto maximum =
            wide ? std::numeric_limits<std::int64_t>::max() : std::int64_t{std::numeric_limits<std::int32_t>::max()};
        std::uint64_t position{};
        if (start < 0) {
            const auto magnitude = static_cast<std::uint64_t>(-(start + 1)) + 1U;
            if (magnitude > base) return -22;
            position = base - magnitude;
        } else {
            if (base > static_cast<std::uint64_t>(maximum - start)) return -75;
            position = base + static_cast<std::uint64_t>(start);
        }
        if (position > static_cast<std::uint64_t>(maximum)) return -75;
        const auto absolute = static_cast<std::int64_t>(position);
        if (length < 0) {
            if (length < -absolute) return -22;
        } else if (length > 0 && length - 1 > maximum - absolute) {
            return -75;
        }
        if (type > 2) return -22;
        if (!query) {
            if ((type == 0 && !status.read) || (type == 1 && !status.write)) return -9;
            return 0;
        }
        // Copy the entire original structure back, including ARM EABI padding.
        storage[0] = std::byte{2};
        storage[1] = std::byte{0};
        address_space.Write(address, bytes, frame.thread_id);
        return 0;
    };
    const auto get_status = [&vfs, record_lock](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        constexpr std::uint32_t kGetDescriptorFlags = 1;
        constexpr std::uint32_t kSetDescriptorFlags = 2;
        constexpr std::uint32_t kGetStatusFlags = 3;
        constexpr std::uint32_t kSetStatusFlags = 4;
        constexpr std::int32_t kDescriptorCloseOnExec = 1;
        const auto descriptor = std::bit_cast<std::int32_t>(frame.arguments[0]);
        try {
            switch (frame.arguments[1]) {
            case 5:   // F_GETLK
            case 6:   // F_SETLK
            case 7:   // F_SETLKW
            case 12:  // F_GETLK64 (fcntl64 only)
            case 13:  // F_SETLK64
            case 14:  // F_SETLKW64
                return record_lock(frame);
            case kGetDescriptorFlags: return vfs.CloseOnExec(descriptor) ? kDescriptorCloseOnExec : 0;
            case kSetDescriptorFlags:
                vfs.SetCloseOnExec(descriptor, (frame.arguments[2] & kDescriptorCloseOnExec) != 0);
                return 0;
            case kGetStatusFlags: return ArmLinuxOpenStatusFlags(vfs.DescriptorStatus(descriptor));
            case kSetStatusFlags: {
                // Linux SETFL_MASK leaves access/creation/sync flags unchanged.
                static_cast<void>(vfs.DescriptorStatus(descriptor));  // EBADF first.
                const auto requested = frame.arguments[2];
                if ((requested & 0x2000U) != 0) {
                    A32SyscallOutcome outcome{-kLinuxEnosys};
                    outcome.unimplemented_id = "syscall.fcntl.fasync";
                    return outcome;
                }
                vfs.SetAppend(descriptor, (requested & 0x400U) != 0);
                vfs.SetNonBlocking(descriptor, (requested & 0x800U) != 0);
                vfs.SetDirect(descriptor, (requested & 0x10000U) != 0);
                vfs.SetNoAtime(descriptor, (requested & 0x40000U) != 0);
                return 0;
            }
            default: return -kLinuxEnosys;
            }
        } catch (const memory::MemoryFault&) {
            return -14;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    };
    dispatcher.Implement(55, get_status);
    dispatcher.Implement(221, get_status);
    const auto emit = [&address_space, io_sink, diagnostic](const A32SyscallFrame& frame, const std::int32_t descriptor,
                                                            const memory::GuestAddress address,
                                                            const std::size_t size) -> std::optional<std::int32_t> {
        GuestIoStream stream{};
        std::string endpoint;
        {
            const auto found = diagnostic(descriptor);
            if (!found) return std::nullopt;
            if (!found->write || !found->stream) return -9;
            stream = *found->stream;
            endpoint = found->path;
        }
        if (!io_sink) return -9;
        constexpr std::size_t kMaximumDiagnosticWrite = 1024U * 1024U;
        if (size > kMaximumDiagnosticWrite) return -kEinval;
        try {
            std::vector<std::byte> payload(size);
            if (!payload.empty()) {
                address_space.Read(address, payload, frame.thread_id);
            }
            io_sink({stream, std::move(endpoint), std::move(payload), frame.thread_id});
            return static_cast<std::int32_t>(size);
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        }
    };
    dispatcher.Implement(4, [&vfs, &address_space, emit](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        const auto fd = std::bit_cast<std::int32_t>(frame.arguments[0]);
        if (const auto captured = emit(frame, fd, memory::GuestAddress{frame.arguments[1]}, frame.arguments[2])) {
            return *captured;
        }
        return syscall_detail::TransferFile(vfs, address_space, frame, true);
    });
    const auto writev = [&vfs, &address_space, io_sink, diagnostic](const A32SyscallFrame& frame) -> A32SyscallOutcome {
        constexpr std::size_t kMaximumVectors = 64U;
        const auto count = static_cast<std::size_t>(frame.arguments[2]);
        if (count > kMaximumVectors) return -kEinval;
        const auto fd = std::bit_cast<std::int32_t>(frame.arguments[0]);
        std::int32_t total{};
        std::optional<GuestIoStream> diagnostic_stream;
        std::string diagnostic_endpoint;
        if (const auto found = diagnostic(fd)) {
            if (!found->write || !found->stream) return -9;
            diagnostic_stream = found->stream;
            diagnostic_endpoint = found->path;
        }
        struct Vector final {
            memory::GuestAddress address{};
            std::uint32_t length{};
        };
        std::array<Vector, kMaximumVectors> vectors{};
        try {
            // Preflight the complete vector before any file mutation. One
            // writev is one node-locked write, including on append descriptors.
            for (std::size_t index = 0; index < count; ++index) {
                std::array<std::byte, 8> encoded{};
                address_space.Read(memory::GuestAddress{frame.arguments[1]}.Add(index * 8U), encoded, frame.thread_id);
                const auto word = [&encoded](const std::size_t offset) {
                    std::uint32_t value{};
                    for (std::size_t byte = 0; byte < 4; ++byte)
                        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(encoded[offset + byte]))
                                 << static_cast<unsigned>(byte * 8U);
                    return value;
                };
                const auto length = word(4);
                if (length > 1024U * 1024U ||
                    length > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max() - total))
                    return -kEoverflow;
                vectors[index] = {memory::GuestAddress{word(0)}, length};
                if (length != 0)
                    address_space.Validate({vectors[index].address, length}, memory::AccessType::read, frame.thread_id);
                total += static_cast<std::int32_t>(length);
            }
            std::shared_ptr<const VfsResourceReservation> reservation;
            if (!diagnostic_stream && total != 0)
                reservation = vfs.ReserveResourceMemory(static_cast<std::uint64_t>(total));
            std::vector<std::byte> payload(static_cast<std::size_t>(total));
            std::size_t offset{};
            for (std::size_t index = 0; index < count; ++index) {
                const auto length = vectors[index].length;
                if (length != 0)
                    address_space.Read(vectors[index].address, std::span{payload}.subspan(offset, length),
                                       frame.thread_id);
                offset += length;
            }
            if (diagnostic_stream) {
                if (!io_sink) return -9;
                if (!payload.empty())
                    io_sink({*diagnostic_stream, std::move(diagnostic_endpoint), std::move(payload), frame.thread_id});
                return total;
            }
            return static_cast<std::int32_t>(vfs.Write(fd, payload));
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const std::overflow_error&) {
            return -kEfault;
        } catch (const VfsError& error) {
            return syscall_detail::TransferError(error);
        } catch (const std::bad_alloc&) {
            return -12;
        }
    };
    dispatcher.Implement(146, writev);
    // pipe(42) and pipe2(359); pipe2 accepts O_CLOEXEC and O_NONBLOCK.
    const auto create_pipe = [&vfs, &address_space](const A32SyscallFrame& frame) {
        constexpr std::uint32_t kCloseOnExec = 0x80000;
        constexpr std::uint32_t kNonBlocking = 0x800;
        const auto flags = frame.number == 359 ? frame.arguments[1] : 0U;
        if ((flags & ~(kCloseOnExec | kNonBlocking)) != 0) return -kEinval;
        const memory::GuestAddress output{frame.arguments[0]};
        try {
            address_space.Validate({output, 8}, memory::AccessType::write, frame.thread_id);
            const auto descriptors = vfs.CreatePipe((flags & kNonBlocking) != 0);
            if ((flags & kCloseOnExec) != 0) {
                vfs.SetCloseOnExec(descriptors.read_descriptor, true);
                vfs.SetCloseOnExec(descriptors.write_descriptor, true);
            }
            std::array<std::byte, 8> bytes{};
            const std::array values{static_cast<std::uint32_t>(descriptors.read_descriptor),
                                    static_cast<std::uint32_t>(descriptors.write_descriptor)};
            for (std::size_t word = 0; word < values.size(); ++word) {
                for (std::size_t byte = 0; byte < 4; ++byte) {
                    bytes[word * 4U + byte] =
                        static_cast<std::byte>((values[word] >> static_cast<unsigned>(byte * 8U)) & 0xffU);
                }
            }
            try {
                address_space.Write(output, bytes, frame.thread_id);
            } catch (...) {
                vfs.Close(descriptors.read_descriptor);
                vfs.Close(descriptors.write_descriptor);
                throw;
            }
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    };
    dispatcher.Implement(42, create_pipe);
    dispatcher.Implement(359, create_pipe);
    dispatcher.Implement(6, [&vfs](const A32SyscallFrame& frame) {
        const auto descriptor = std::bit_cast<std::int32_t>(frame.arguments[0]);
        try {
            vfs.Close(descriptor);
            return 0;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    });
    dispatcher.Implement(19, [&vfs](const A32SyscallFrame& frame) {
        try {
            if (frame.arguments[2] > 2) return -kEinval;
            const auto result = vfs.Seek(std::bit_cast<std::int32_t>(frame.arguments[0]),
                                         std::bit_cast<std::int32_t>(frame.arguments[1]),
                                         static_cast<VfsSeekWhence>(frame.arguments[2]));
            if (result > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
                return -kEoverflow;
            }
            return static_cast<std::int32_t>(result);
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    });
    // ARM _llseek(fd, offset_high, offset_low, loff_t* result, whence), the
    // syscall behind bionic lseek64. Like Linux sys_llseek, the position moves
    // before the result is copied out, so a bad pointer still seeks.
    dispatcher.Implement(140, [&vfs, &address_space](const A32SyscallFrame& frame) {
        try {
            if (frame.arguments[4] > 2) return -kEinval;
            const auto offset = std::bit_cast<std::int64_t>((std::uint64_t{frame.arguments[1]} << 32U) |
                                                            std::uint64_t{frame.arguments[2]});
            const auto result = vfs.Seek(std::bit_cast<std::int32_t>(frame.arguments[0]), offset,
                                         static_cast<VfsSeekWhence>(frame.arguments[4]));
            if (result > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return -kEinval;
            std::array<std::byte, 8> bytes{};
            for (std::size_t index = 0; index < bytes.size(); ++index)
                bytes[index] = static_cast<std::byte>((result >> static_cast<unsigned>(index * 8U)) & 0xffU);
            address_space.Write(memory::GuestAddress{frame.arguments[3]}, bytes, frame.thread_id);
            return 0;
        } catch (const memory::MemoryFault&) {
            return -kEfault;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    });
    dispatcher.Implement(143,
                         [&vfs, signals = dispatcher.signal_binding,
                          wait_limit = poll_wait.wait_limit](const A32SyscallFrame& frame) -> A32SyscallOutcome {
                             try {
                                 const auto fd = std::bit_cast<std::int32_t>(frame.arguments[0]);
                                 const auto status = vfs.DescriptorStatus(fd);  // fget precedes command validation.
                                 const auto command = frame.arguments[1] & ~4U;
                                 const bool non_blocking = (frame.arguments[1] & 4U) != 0;
                                 if (command != 8 && (command & 32U) == 0 && !status.read && !status.write) return -9;
                                 if ((command & 32U) != 0) {
                                     A32SyscallOutcome outcome{-kLinuxEnosys};
                                     outcome.unimplemented_id = "syscall.flock.mand";
                                     return outcome;
                                 }
                                 VfsFlockOperation operation;
                                 switch (command) {
                                 case 1: operation = VfsFlockOperation::shared; break;
                                 case 2: operation = VfsFlockOperation::exclusive; break;
                                 case 8: operation = VfsFlockOperation::unlock; break;
                                 default: return -kEinval;
                                 }
                                 std::optional<std::uint64_t> deadline;
                                 if (!non_blocking && wait_limit) {
                                     if (const auto limit = wait_limit(frame.thread_id))
                                         deadline = hal::Clock::SteadyTimestampNs() +
                                                    static_cast<std::uint64_t>(
                                                        std::max(limit->count(), decltype(limit->count()){0}));
                                 }
                                 VfsFlockWait wait;
                                 wait.interrupted = [signals, thread = frame.thread_id] {
                                     return signals->runtime && thread != 0 && signals->runtime->Pending(thread);
                                 };
                                 if (deadline) {
                                     wait.wait_slice = [deadline] {
                                         const auto now = hal::Clock::SteadyTimestampNs();
                                         return std::chrono::nanoseconds(*deadline > now ? *deadline - now : 0U);
                                     };
                                 }
                                 const auto result = vfs.Flock(fd, operation, non_blocking, wait);
                                 return {-result.error, result.waited ? SupervisorCallProgress::handled_advanced
                                                                      : SupervisorCallProgress::handled_idle};
                             } catch (const VfsError& error) {
                                 return -error.ErrorNumber();
                             }
                         });
    BindAndroidInotifySyscalls(dispatcher, vfs, address_space);
    BindAndroidEventFdSyscalls(dispatcher, vfs);
    BindAndroidDescriptorIoctlSyscalls(dispatcher, vfs, address_space);
    BindAndroidPollSyscalls(
        dispatcher, vfs, address_space,
        [diagnostic](const std::int32_t descriptor) -> std::optional<GuestPollEndpointAccess> {
            const auto found = diagnostic(descriptor);
            if (!found) return std::nullopt;
            return GuestPollEndpointAccess{found->read, found->write};
        },
        std::move(poll_wait));
}

}  // namespace ogplay::runtime
