#pragma once
#include "ogplay/base/wait_event.h"

#include "ogplay/base/cpu_time.h"

#include <cstdint>
#include <array>
#include <functional>
#include <string_view>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

#include "ogplay/memory/address.h"
#include "ogplay/cpu/futex.h"

namespace ogplay::runtime {

enum class GuestThreadStatus : std::uint8_t {
    running,
    exit_requested,
    exited,
};

enum class GuestThreadExitOrigin : std::uint8_t {
    none,
    host_request,
    syscall_exit,
    syscall_exit_group,
    signal_termination,
};

enum class GuestSignalSource : std::uint8_t { none, thread, kill, itimer };

struct GuestThreadExitRequest final {
    GuestThreadExitOrigin origin{GuestThreadExitOrigin::host_request};
    std::uint64_t requesting_thread_id{};
    std::uint32_t syscall_number{};
    std::uint32_t program_counter{};
    std::uint32_t link_register{};
    std::uint32_t signal_number{};
    std::uint64_t target_thread_id{};
    GuestSignalSource signal_source{GuestSignalSource::none};

    bool operator==(const GuestThreadExitRequest&) const = default;
};

struct GuestThreadAttributes final {
    std::int32_t policy{};
    std::int32_t rt_priority{};
    bool reset_on_fork{};
    std::int32_t nice{};
    std::uint32_t cpus_allowed{UINT32_MAX};  // Projected onto the injected device active mask.
    std::array<char, 16> comm{};
    std::uint32_t parent_death_signal{};
    bool operator==(const GuestThreadAttributes&) const = default;
};

struct GuestThreadRuntimeState final {
    std::uint64_t thread_id{};
    memory::GuestAddress thread_pointer{0};
    memory::GuestAddress clear_child_tid{0};
    std::int32_t exit_code{};
    GuestThreadStatus status{GuestThreadStatus::running};
    GuestThreadExitRequest exit_request{};
    GuestThreadAttributes attributes{};
    std::shared_ptr<base::CpuTimeAccount> cpu_time{};

    bool operator==(const GuestThreadRuntimeState&) const = default;
};

enum class GuestThreadCleanupStatus : std::uint8_t {
    not_requested,
    cleared,
    invalid_address,
    memory_fault,
};

struct GuestThreadExitCompletion final {
    GuestThreadRuntimeState state;
    GuestThreadCleanupStatus cleanup{GuestThreadCleanupStatus::not_requested};
    std::size_t futex_wake_count{};
};

class GuestThreadLifecycleError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Shared with COARSE/PROF/VIRT clock resolution; the simulated API19 kernel is HZ=250.
inline constexpr std::uint64_t kAndroidKernelHz = 250;
inline constexpr std::uint64_t kAndroidTickNanos = 1'000'000'000 / kAndroidKernelHz;
inline constexpr std::uint64_t kAndroidUserHz = 100;

struct GuestCpuTicks final {
    std::uint64_t user{}, system{};
};

class GuestThreadLifecycle final {
public:
    GuestThreadLifecycle();
    ~GuestThreadLifecycle();
    GuestThreadLifecycle(GuestThreadLifecycle&&) noexcept;
    GuestThreadLifecycle& operator=(GuestThreadLifecycle&&) noexcept;
    GuestThreadLifecycle(const GuestThreadLifecycle&) = delete;
    GuestThreadLifecycle& operator=(const GuestThreadLifecycle&) = delete;

    void SetExitEvent(std::weak_ptr<base::WaitEvent> event);
    void SetCpuTimeClock(std::function<std::uint64_t()> now);
    [[nodiscard]] std::shared_ptr<base::CpuTimeAccount> CpuTimeAccount(std::uint64_t thread_id) const;
    [[nodiscard]] base::CpuTimeSnapshot CpuTime(std::optional<std::uint64_t> thread_id = {}) const;
    [[nodiscard]] GuestCpuTicks CpuTicks(std::optional<std::uint64_t> thread_id = {}) const;

    void Register(std::uint64_t thread_id,
                  memory::GuestAddress thread_pointer =
                      memory::GuestAddress{0});
    void RegisterChild(std::uint64_t parent_thread_id,
                       std::uint64_t child_thread_id,
                       memory::GuestAddress thread_pointer,
                       memory::GuestAddress clear_child_tid);
    // Updates are serialized with lifecycle transitions and reject non-running TIDs.
    void UpdateAttributes(std::uint64_t thread_id, const std::function<void(GuestThreadAttributes&)>& update);
    void SetInitialComm(std::string_view application_name);
    void SetProcessComm(std::uint64_t thread_id, std::string_view application_name);
    void SetThreadPointer(std::uint64_t thread_id,
                          memory::GuestAddress thread_pointer);
    void SetClearChildTid(std::uint64_t thread_id,
                          memory::GuestAddress address);
    void RequestExit(std::uint64_t thread_id, std::int32_t exit_code);
    void RequestExit(std::uint64_t thread_id, std::int32_t exit_code,
                     GuestThreadExitRequest request);
    void RequestExitGroup(std::uint64_t requesting_thread_id,
                          std::int32_t exit_code);
    void RequestExitGroup(std::uint64_t requesting_thread_id,
                          std::int32_t exit_code,
                          GuestThreadExitRequest request);
    [[nodiscard]] GuestThreadRuntimeState CompleteExit(
        std::uint64_t thread_id);
    [[nodiscard]] GuestThreadExitCompletion CompleteExit(
        std::uint64_t thread_id, memory::MemoryBus& memory_bus,
        cpu::FutexTable& futex_table);
    [[nodiscard]] GuestThreadRuntimeState Reap(std::uint64_t thread_id);
    [[nodiscard]] GuestThreadRuntimeState State(std::uint64_t thread_id) const;
    [[nodiscard]] std::vector<GuestThreadRuntimeState> States() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime
