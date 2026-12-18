#include "ogplay/hal/to_chars.h"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace ogplay::hal {
namespace {
std::to_chars_result Copy(char* first, char* last, const std::string& text) {
    if (text.size() > static_cast<size_t>(last - first)) return {last, std::errc::value_too_large};
    return {std::copy(text.begin(), text.end(), first), {}};
}
}  // namespace

std::to_chars_result ToChars(char* first, char* last, float value, std::chars_format format) {
    if (!std::isfinite(value) || value == 0) return Copy(first, last, fmt::format("{}", value));
    // fmt's shortest representation may switch notation at different exponents.
    auto digits = fmt::format("{}", std::abs(value));
    const auto e = digits.find('e');
    int exponent = e == std::string::npos ? 0 : std::stoi(digits.substr(e + 1));
    digits.erase(std::min(e, digits.size()));
    const auto point = digits.find('.');
    exponent += static_cast<int>(std::min(point, digits.size())) - 1;
    if (point != std::string::npos) digits.erase(point, 1);
    const auto zeros = digits.find_first_not_of('0');
    exponent -= static_cast<int>(zeros);
    digits.erase(0, zeros);
    digits.erase(digits.find_last_not_of('0') + 1);
    if (format == std::chars_format::scientific ||
        (format == std::chars_format::general && (exponent < -4 || exponent >= 6))) {
        if (digits.size() > 1) digits.insert(1, ".");
        digits += fmt::format("e{:+03}", exponent);
    } else if (exponent < 0) {
        digits = "0." + std::string(-1 - exponent, '0') + digits;
    } else if (const auto pos = static_cast<size_t>(exponent + 1); pos < digits.size()) {
        digits.insert(pos, ".");
    } else {
        digits.resize(pos, '0');
    }
    return Copy(first, last, value < 0 ? "-" + digits : digits);
}

std::to_chars_result ToChars(char* first, char* last, double value, std::chars_format format, int precision) {
    if (format != std::chars_format::general) return {first, std::errc::invalid_argument};
    return Copy(first, last, fmt::format("{:.{}g}", value, precision));
}
}  // namespace ogplay::hal
