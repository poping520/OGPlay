#pragma once

#include <algorithm>
#include <string_view>

namespace ogplay::runtime {
// Empty disables account discovery independently of the Play Store and GMS.
inline constexpr char kDefaultGoogleAccount[] = "OGPlayer@example.com";

inline bool ValidGoogleAccountName(std::string_view name) {
    return name.size() <= 254 && !name.starts_with('-') &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; });
}
}  // namespace ogplay::runtime
