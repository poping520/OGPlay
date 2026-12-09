#include "ogplay/base/cpu_time.h"
#include <algorithm>
#include <utility>

namespace ogplay::base {
namespace {
thread_local std::shared_ptr<CpuTimeAccount> current;
}

void CpuTimeAccount::Checkpoint() {
    const auto now = now_ ? std::max(last_, now_()) : last_;
    if (!finished_ && active_ != 0 && off_cpu_ == 0) {
        const auto delta = now - last_;
        total_.run_ns += delta;
        (system_ != 0 ? total_.system_ns : total_.user_ns) += delta;
    }
    last_ = now;
}

void CpuTimeAccount::SetClock(std::function<std::uint64_t()> now) {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    now_ = std::move(now);
    last_ = now_ ? now_() : 0;
}

CpuTimeSnapshot CpuTimeAccount::Sample() {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    return total_;
}

void CpuTimeAccount::Finish() {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    finished_ = true;
}

void CpuTimeAccount::Enter() {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    ++active_;
}

void CpuTimeAccount::Leave() {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    --active_;
}

void CpuTimeAccount::ChangeOffCpu(bool entering) {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    if (entering)
        ++off_cpu_;
    else
        --off_cpu_;
}

void CpuTimeAccount::ChangeSystem(bool entering) {
    std::scoped_lock lock(mutex_);
    Checkpoint();
    if (entering)
        ++system_;
    else
        --system_;
}

std::shared_ptr<CpuTimeAccount> CurrentCpuTimeAccount() {
    return current;
}

CpuTimeBinding::CpuTimeBinding(std::shared_ptr<CpuTimeAccount> account) : account_(std::move(account)) {
    if (!account_) return;
    previous_ = current;
    if (previous_ && previous_ != account_) previous_->ChangeOffCpu(true);
    account_->Enter();
    current = account_;
}

CpuTimeBinding::~CpuTimeBinding() {
    if (!account_) return;
    account_->Leave();
    current = previous_;
    if (previous_ && previous_ != account_) previous_->ChangeOffCpu(false);
}

OffCpuScope::OffCpuScope() : account_(current) {
    if (account_) account_->ChangeOffCpu(true);
}

OffCpuScope::~OffCpuScope() {
    if (account_) account_->ChangeOffCpu(false);
}

SystemCpuScope::SystemCpuScope() : account_(current) {
    if (account_) account_->ChangeSystem(true);
}

SystemCpuScope::~SystemCpuScope() {
    if (account_) account_->ChangeSystem(false);
}
}  // namespace ogplay::base
