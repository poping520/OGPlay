#include "ogplay/frontend/run_apk_progress.h"

#include "ogplay/base/logger.h"
#include "ogplay/memory/address_space.h"

#include <iomanip>
#include <sstream>

namespace ogplay::frontend {
namespace {

constexpr base::RateLimitPolicy kUnrestrictedLog{.mode = base::RateLimitMode::none};

}  // namespace

RunFaultDescription DescribeRunFault(const std::exception& error) {
    const auto* fault = dynamic_cast<const memory::MemoryFault*>(&error);
    if (fault == nullptr) return {error.what(), {}};
    std::ostringstream address;
    address << "0x" << std::hex << std::setw(8) << std::setfill('0') << fault->Address().Value();
    const auto origin = fault->ThreadId() == 0 ? "host" : "guest";
    auto message =
        std::string(fault->what()) + ": " + std::string(memory::ToString(fault->Access())) + " " + address.str();
    message += fault->ThreadId() == 0 ? " (host access)" : " (guest thread " + std::to_string(fault->ThreadId()) + ")";
    return {std::move(message),
            {{"address", address.str()},
             {"access", std::string(memory::ToString(fault->Access()))},
             {"reason", std::string(memory::ToString(fault->Reason()))},
             {"thread_id", fault->ThreadId()},
             {"access_origin", std::string(origin)}}};
}

int ReportRunApkExit(base::Logger& logger, const RunApkExitState& state) {
    if (state.host_requested || !state.guest_exit) return 0;
    const auto source = state.termination_signal ? "signal" :
        state.native_exit_code ? "native_exit" : state.java_exit_code ? "java_exit" : "activity_finish";
    const int guest_code = state.termination_signal ? 128 + static_cast<int>(*state.termination_signal) :
        state.native_exit_code.value_or(state.java_exit_code.value_or(0));
    if (state.presented != 0) return guest_code;
    const auto code = guest_code != 0 ? guest_code : kRunApkStartupFailureExitCode;
    logger.Write(base::LogLevel::error, "frontend.run_apk", "guest exited before the first presented frame",
                 {.frame = state.frame},
                 {{"reason", std::string("guest_exit_before_first_present")},
                  {"presented", state.presented},
                  {"exit_source", std::string(source)},
                  {"guest_exit_code", static_cast<std::int64_t>(guest_code)},
                  {"exit_code", static_cast<std::int64_t>(code)}},
                 kUnrestrictedLog);
    return code;
}

HostEventThreadGate::HostEventThreadGate() noexcept
    : owner_(std::this_thread::get_id()) {}

bool HostEventThreadGate::IsOwnerThread() const noexcept {
    return std::this_thread::get_id() == owner_;
}

HostEventPumpGate::HostEventPumpGate(
    const std::uint64_t interval_ticks) noexcept
    : interval_ticks_(interval_ticks) {}

bool HostEventPumpGate::ShouldPump(const std::uint64_t host_ticks) noexcept {
    if (host_ticks < next_pump_ticks_) return false;
    next_pump_ticks_ = host_ticks + interval_ticks_;
    return true;
}

RunApkGuestCallProgress::RunApkGuestCallProgress(base::Logger& logger) noexcept : logger_(&logger) {}

void RunApkGuestCallProgress::Begin(const std::uint64_t frame,
                                    const std::uint32_t target) noexcept {
    frame_ = frame;
    target_ = target;
    last_observed_ticks_ = 0U;
    next_log_ticks_ = kLongGuestCallLogTicks;
    reported_ = false;
}

void RunApkGuestCallProgress::Observe(const std::uint64_t consumed_ticks) {
    if (consumed_ticks < last_observed_ticks_) {
        Begin(frame_, target_);
    }
    last_observed_ticks_ = consumed_ticks;
    if (consumed_ticks < next_log_ticks_) return;
    logger_->Write(base::LogLevel::info, "runtime.guest_call", "long guest call is still running",
                   {.frame = frame_, .guest_ticks = consumed_ticks},
                   {{"target", base::GuestAddress{target_}}, {"ticks_consumed", consumed_ticks}}, kUnrestrictedLog);
    reported_ = true;
    next_log_ticks_ =
        (consumed_ticks / kLongGuestCallLogTicks + 1U) *
        kLongGuestCallLogTicks;
}

void RunApkGuestCallProgress::Complete(const std::uint64_t consumed_ticks) {
    if (!reported_) return;
    logger_->Write(base::LogLevel::info, "runtime.guest_call", "long guest call completed",
                   {.frame = frame_, .guest_ticks = consumed_ticks},
                   {{"target", base::GuestAddress{target_}}, {"ticks_consumed", consumed_ticks}}, kUnrestrictedLog);
}

void LogProfileFrameProgress(base::Logger& logger, const std::uint64_t frame, const std::uint64_t clock_ticks,
                             const std::uint64_t presented, const std::uint64_t draws, const std::uint64_t clears) {
    if (frame != 1U && frame % 600U != 0U) return;
    logger.Write(base::LogLevel::debug, "frontend.run_apk", "Profile frame completed",
                 {.frame = frame, .guest_ticks = clock_ticks},
                 {{"presented", presented}, {"draws", draws}, {"clears", clears}}, kUnrestrictedLog);
}

}  // namespace ogplay::frontend
