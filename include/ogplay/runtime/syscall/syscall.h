#pragma once

#include "ogplay/runtime/common/api19_identity.h"
#include "ogplay/runtime/common/guest_memory_facts.h"
#include "ogplay/runtime/common/guest_memory_mappings.h"
#include "ogplay/runtime/common/guest_mmap_layout.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/cpu/cpu.h"
#include "ogplay/cpu/futex.h"
#include "ogplay/hal/clock.h"
#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/syscall/guest_thread_lifecycle.h"
#include "ogplay/runtime/syscall/guest_signal_runtime.h"
#include "ogplay/runtime/common/supervisor_call_progress.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::base {
class Logger;
}

namespace ogplay::runtime::net {
class GuestNetworkStack;
}

namespace ogplay::runtime {

class VirtualProcessKernel;

inline constexpr std::int32_t kLinuxEnosys = 38;
inline constexpr std::uint32_t kLinuxCloneVm = 0x00000100U;
inline constexpr std::uint32_t kLinuxCloneFs = 0x00000200U;
inline constexpr std::uint32_t kLinuxCloneFiles = 0x00000400U;
inline constexpr std::uint32_t kLinuxCloneSighand = 0x00000800U;
inline constexpr std::uint32_t kLinuxCloneThread = 0x00010000U;
inline constexpr std::uint32_t kLinuxCloneSysvsem = 0x00040000U;
inline constexpr std::uint32_t kLinuxCloneSettls = 0x00080000U;
inline constexpr std::uint32_t kLinuxCloneParentSettid = 0x00100000U;
inline constexpr std::uint32_t kLinuxCloneChildCleartid = 0x00200000U;
inline constexpr std::uint32_t kLinuxCloneChildSettid = 0x01000000U;

enum class SyscallGroup : std::uint8_t {
    memory,
    file,
    thread,
    time,
    signal,
    process,
    poll,
    network,
    arm_private,
};

struct A32SyscallFrame final {
    std::uint32_t number{};
    std::array<std::uint32_t, 7> arguments{};
    std::uint32_t program_counter{};
    std::uint32_t link_register{};
    std::uint64_t thread_id{};
    std::optional<cpu::A32State> cpu_state;
};

struct SyscallCoverage final {
    std::size_t declared{};
    std::size_t implemented{};
    std::map<SyscallGroup, std::size_t> declared_by_group;
    std::map<SyscallGroup, std::size_t> implemented_by_group;
};

struct AndroidProcessIdentity final {
    std::uint32_t process_id{kGuestProcessId};
    std::uint32_t user_id{10000};
    std::uint32_t group_id{10000};
};

using GuestThreadPointerSetter = std::function<bool(std::uint64_t, memory::GuestAddress)>;

struct GuestThreadCloneRequest final {
    std::uint64_t parent_thread_id{};
    std::uint32_t flags{};
    memory::GuestAddress child_stack;
    std::optional<memory::GuestAddress> parent_tid;
    std::optional<memory::GuestAddress> thread_pointer;
    std::optional<memory::GuestAddress> child_tid;
    cpu::A32State parent_cpu_state;
};

using GuestThreadCloneSpawner = std::function<std::int32_t(const GuestThreadCloneRequest&)>;

struct GuestVmaAnnotation final {
    memory::GuestRange range;
    std::string name;
};

using GuestVmaAnnotationSink = std::function<void(const GuestVmaAnnotation&)>;

enum class GuestIoStream : std::uint8_t { stdout_stream, stderr_stream, android_log };

struct GuestIoRecord final {
    GuestIoStream stream{GuestIoStream::stdout_stream};
    std::string endpoint;
    std::vector<std::byte> payload;
    std::uint64_t thread_id{};
};

using GuestIoSink = std::function<void(const GuestIoRecord&)>;

class GuestThreadCloneCommitter final {
public:
    GuestThreadCloneCommitter(GuestThreadLifecycle& lifecycle, memory::AddressSpace& address_space);
    [[nodiscard]] std::int32_t Commit(const GuestThreadCloneRequest& request, std::uint64_t child_thread_id);

private:
    GuestThreadLifecycle& lifecycle_;
    memory::AddressSpace& address_space_;
    std::mutex mutex_;
};

class SyscallError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class SyscallRestart : std::uint8_t { never, if_sa_restart };

struct A32SyscallOutcome final {
    std::optional<cpu::A32State> restored_state;
    std::int32_t return_value{};
    // times(2): a successful ARM clock_t may have errno-shaped bits.
    bool force_success{};
    // Optional ledger id, also used for observable partial semantics with another errno.
    // Must reference static storage; an empty id lets ENOSYS use the syscall name.
    std::string_view unimplemented_id;
    SupervisorCallProgress progress{SupervisorCallProgress::handled_idle};

    SyscallRestart restart{SyscallRestart::never};

    // Keep Linux's internal ERESTARTSYS distinction out of guest r0 and diagnostics.
    [[nodiscard]] static A32SyscallOutcome
    Interrupted(SyscallRestart policy, SupervisorCallProgress progress = SupervisorCallProgress::handled_idle) {
        A32SyscallOutcome outcome{-4, progress};  // EINTR until the selected handler requests a restart.
        outcome.restart = policy;
        return outcome;
    }

    A32SyscallOutcome() = default;

    A32SyscallOutcome(std::int32_t value) : return_value(value) {}

    A32SyscallOutcome(std::int32_t value, SupervisorCallProgress made_progress)
        : return_value(value), progress(made_progress) {}
};

using UserUndefinedClassifier = bool (*)(cpu::RunStopReason, std::uint32_t, cpu::ExecutionState) noexcept;

struct GuestSignalBinding final {
    std::shared_ptr<GuestSignalRuntime> runtime;
    cpu::FutexTable* waiters{};
    UserUndefinedClassifier classify_user_undefined{};
    base::Logger* logger{};
};

class A32SyscallDispatcher final {
public:
    using Handler = std::function<A32SyscallOutcome(const A32SyscallFrame&)>;
    using Observer = std::function<void(const A32SyscallFrame&, std::int32_t)>;
    using DiagnosticObserver = std::function<void(const A32SyscallFrame&, const A32SyscallOutcome&)>;

    explicit A32SyscallDispatcher(base::CapabilityLedger& ledger);
    void Declare(std::uint32_t number, std::string name, SyscallGroup group);
    void Register(std::uint32_t number, std::string name, SyscallGroup group, Handler handler);
    void Implement(std::uint32_t number, Handler handler);
    // Wraps an implemented syscall; the decorator decides whether to call
    // the previous handler.
    using Decorator = std::function<A32SyscallOutcome(const A32SyscallFrame&, const Handler& previous)>;
    void Decorate(std::uint32_t number, Decorator decorator);
    void SetObserver(Observer observer);
    void SetDiagnosticObserver(DiagnosticObserver observer);
    [[nodiscard]] A32SyscallOutcome DispatchOutcome(const A32SyscallFrame& frame);
    // Compatibility query for callers which only consume the Linux result.
    [[nodiscard]] std::int32_t Dispatch(const A32SyscallFrame& frame);
    [[nodiscard]] SyscallCoverage Coverage() const;
    // Shared indirection keeps bound handlers valid if the dispatcher is moved.
    std::shared_ptr<GuestSignalBinding> signal_binding{std::make_shared<GuestSignalBinding>()};
    AndroidProcessIdentity identity;
    std::shared_ptr<GuestThreadLifecycle*> thread_state_binding{std::make_shared<GuestThreadLifecycle*>(nullptr)};
    std::shared_ptr<std::function<std::int64_t()>> wall_millis_binding{
        std::make_shared<std::function<std::int64_t()>>()};
    std::shared_ptr<VirtualFileSystem*> filesystem_binding{std::make_shared<VirtualFileSystem*>(nullptr)};
    // Descriptor table of the (virtual) process a guest thread currently
    // runs as. Every dispatch binds it for the handler, together with an
    // interruption predicate for blocking pipe IO. Unset: the application.
    using DescriptorTableResolver = std::function<VfsDescriptorTableId(std::uint64_t thread_id)>;
    std::shared_ptr<DescriptorTableResolver> descriptor_table_binding{std::make_shared<DescriptorTableResolver>()};
    // Immutable device facts supplied by the process owner; absent in standalone runners.
    std::shared_ptr<std::optional<std::uint32_t>> cpu_count_binding{std::make_shared<std::optional<std::uint32_t>>()};
    std::shared_ptr<std::optional<GuestMemorySnapshot>> memory_facts_binding{
        std::make_shared<std::optional<GuestMemorySnapshot>>()};
    std::shared_ptr<std::function<std::uint64_t()>> uptime_nanos_binding{
        std::make_shared<std::function<std::uint64_t()>>()};
    GuestMemoryMappings memory_mappings;
    // A guest MAP_FIXED request that intersects an owner's reserved window.
    [[nodiscard]] std::function<void()> ReservedWindowRecorder() const;

private:
    struct Entry final {
        std::string name;
        SyscallGroup group{};
        Handler handler;
    };

    base::CapabilityLedger& ledger_;
    std::map<std::uint32_t, Entry> entries_;
    Observer observer_;
    DiagnosticObserver diagnostic_observer_;
    std::shared_ptr<std::mutex> observer_mutex_{std::make_shared<std::mutex>()};
};

[[nodiscard]] A32SyscallDispatcher CreateAndroidArmSyscallDispatcher(base::CapabilityLedger& ledger,
                                                                     AndroidProcessIdentity identity = {});
// Deterministic wall-clock origin (2014-05-13) for tests and diagnostics; a
// production session places its origin at the host's UTC time instead.
inline constexpr std::int64_t kAndroidWallEpochMillis = 1'400'000'000'000LL;

// CLOCK_REALTIME and gettimeofday report wall_epoch_millis plus the session uptime.
void BindAndroidTimeSyscalls(A32SyscallDispatcher& dispatcher, hal::Clock& clock, memory::AddressSpace& address_space,
                             std::function<void(std::uint64_t, std::chrono::nanoseconds)> admit_sleep = {},
                             std::function<std::uint64_t()> monotonic_nanos = {},
                             std::function<void(std::uint64_t, std::chrono::nanoseconds)> account_sleep = {},
                             std::int64_t wall_epoch_millis = kAndroidWallEpochMillis);
void BindAndroidMemorySyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                               GuestMmapLayout mmap_layout = GuestMmapLayout::top_down);
void BindAndroidThreadSyscalls(A32SyscallDispatcher& dispatcher, cpu::FutexTable& futex_table,
                               memory::MemoryBus& memory_bus,
                               std::function<std::optional<std::chrono::nanoseconds>(std::uint64_t)> wait_limit = {},
                               std::function<void(std::uint64_t, std::chrono::nanoseconds)> account_timeout = {});
void BindAndroidSignalSyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                               GuestThreadLifecycle* lifecycle = nullptr, UserUndefinedClassifier classifier = nullptr);
void BindAndroidProcessSyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                                GuestVmaAnnotationSink vma_annotation_sink);
void BindAndroidArmPrivateSyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                                   GuestThreadPointerSetter thread_pointer_setter);
void BindAndroidThreadLifecycleSyscalls(A32SyscallDispatcher& dispatcher, GuestThreadLifecycle& thread_lifecycle);
// fork(2)/vfork(190)/execve(11)/wait4(114)/kill(37) over in-process virtual
// processes. A vfork child runs on its parent's guest thread and memory until
// execve or _exit, which then resume the parent with the child pid. Decorates
// getpid/getppid/exit/exit_group, so bind after the thread lifecycle, signal
// and file syscalls.
void BindAndroidProcessSpawnSyscalls(A32SyscallDispatcher& dispatcher, memory::AddressSpace& address_space,
                                     VirtualProcessKernel& kernel);
void BindAndroidCloneSyscall(A32SyscallDispatcher& dispatcher, GuestThreadCloneSpawner spawner);
// File metadata and directory syscalls on top of the same VFS (ADR-0020):
// mkdir/rmdir/unlink/rename, stat64 family, getdents64, access, ftruncate,
// fsync and the positional read/write pair.
void BindAndroidFileMetadataSyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs,
                                     memory::AddressSpace& address_space);

// Process policy for poll/ppoll waits, mirroring futex WAIT: wait_limit may shorten a
// wait (teardown budget); account_timeout receives a non-zero requested timeout that expired.
struct GuestPollWaitHooks final {
    std::function<std::optional<std::chrono::nanoseconds>(std::uint64_t)> wait_limit;
    std::function<void(std::uint64_t, std::chrono::nanoseconds)> account_timeout;
};

// ARM socket syscalls (281-297, accept4) over the guest socket stack, whose
// sockets are descriptors of the same VFS. File binding supplies descriptor ioctl.
void BindAndroidSocketSyscalls(A32SyscallDispatcher& dispatcher, net::GuestNetworkStack& network,
                               memory::AddressSpace& address_space);

// Also binds inotify, descriptor ioctl, poll(168)/ppoll(336), _newselect(142)
// and epoll over the same VFS and stdio/log endpoints.
void BindAndroidFileSyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs,
                             memory::AddressSpace& address_space, GuestIoSink io_sink = {},
                             GuestPollWaitHooks poll_wait = {});

}  // namespace ogplay::runtime
