#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "runtime/boundary/core/a32_call_frame.h"

namespace ogplay::runtime {
inline constexpr std::size_t kLogMessageBytes = 1023U;

struct FormattedLog {
    std::string text;
    bool truncated{};
    bool positional{};
};

FormattedLog FormatLog(memory::AddressSpace& memory, const A32CallFrame& call, std::size_t format_index,
                       std::optional<memory::GuestAddress> list = std::nullopt);
}  // namespace ogplay::runtime
