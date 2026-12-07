#pragma once

#include <cstdint>
#include <optional>
#include <memory>
#include "ogplay/base/json.h"
#include <string>
#include <string_view>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/gpu_state.h"
#include "ogplay/base/logger.h"
#include "ogplay/session/session.h"

namespace ogplay::agent {
class DashboardService;

struct ControlParams {
    std::uint64_t frames{1};
    std::uint64_t target_frame{};
    std::uint64_t max_frames{};
    std::optional<std::uint64_t> address;
    std::optional<std::string> filter;
    std::uint64_t limit{100};
};

struct ControlResponse {
    bool ok{};
    std::string json;
};

class ControlService final {
public:
    ControlService(base::CapabilityLedger& ledger, base::Logger& logger, session::Session& session,
                   const base::GpuStateProvider* gpu = nullptr, std::shared_ptr<DashboardService> dashboard = {});

    [[nodiscard]] ControlResponse Request(std::string_view method,
                                          const ControlParams& params = {});
    [[nodiscard]] ControlResponse RequestDashboard(std::string_view method, base::JsonValue params);

private:
    base::CapabilityLedger& ledger_;
    base::Logger& logger_;
    session::Session& session_;
    const base::GpuStateProvider* gpu_{};
    std::shared_ptr<DashboardService> dashboard_;
};

}  // namespace ogplay::agent
