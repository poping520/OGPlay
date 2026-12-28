#pragma once

#include <string_view>

namespace ogplay::base {

// "0.7.0" for a release, "0.7.0-dev.57+b5b82aa5f" for a test build; see cmake/BuildVersion.cmake.
[[nodiscard]] std::string_view Version() noexcept;

}  // namespace ogplay::base
