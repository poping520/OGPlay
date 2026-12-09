#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace ogplay::base {

// Nanoseconds from an explicitly injected session Clock; never samples host CPU time.
struct CpuTimeSnapshot final {
    std::uint64_t run_ns{}, user_ns{}, system_ns{};

    CpuTimeSnapshot& operator+=(const CpuTimeSnapshot& other) {
        run_ns += other.run_ns;
        user_ns += other.user_ns;
        system_ns += other.system_ns;
        return *this;
    }
};

class CpuTimeAccount final {
public:
    void SetClock(std::function<std::uint64_t()> now);
    [[nodiscard]] CpuTimeSnapshot Sample();
    void Finish();
    void Enter();
    void Leave();
    void ChangeOffCpu(bool entering);
    void ChangeSystem(bool entering);

private:
    void Checkpoint();  // mutex_ held; the clock callback must not reenter the account.
    std::mutex mutex_;
    std::function<std::uint64_t()> now_;
    CpuTimeSnapshot total_;
    std::uint64_t last_{};
    std::uint32_t active_{}, off_cpu_{}, system_{};
    bool finished_{};
};

[[nodiscard]] std::shared_ptr<CpuTimeAccount> CurrentCpuTimeAccount();

// Nesting Java/native/syscall entries of the same guest thread does not double count.
class CpuTimeBinding final {
public:
    explicit CpuTimeBinding(std::shared_ptr<CpuTimeAccount> account);
    ~CpuTimeBinding();
    CpuTimeBinding(const CpuTimeBinding&) = delete;
    CpuTimeBinding& operator=(const CpuTimeBinding&) = delete;

private:
    std::shared_ptr<CpuTimeAccount> account_, previous_;
};

class OffCpuScope final {
public:
    OffCpuScope();
    ~OffCpuScope();
    OffCpuScope(const OffCpuScope&) = delete;
    OffCpuScope& operator=(const OffCpuScope&) = delete;

private:
    std::shared_ptr<CpuTimeAccount> account_;
};

template <typename Wait>
decltype(auto) OffCpuWait(Wait&& wait) {
    OffCpuScope off_cpu;
    return std::forward<Wait>(wait)();
}

class SystemCpuScope final {
public:
    SystemCpuScope();
    ~SystemCpuScope();
    SystemCpuScope(const SystemCpuScope&) = delete;
    SystemCpuScope& operator=(const SystemCpuScope&) = delete;

private:
    std::shared_ptr<CpuTimeAccount> account_;
};
}  // namespace ogplay::base
