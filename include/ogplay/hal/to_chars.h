#pragma once

#include <charconv>

namespace ogplay::hal {
#if defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
// Floating-point std::to_chars first ships with iOS 16.3.
std::to_chars_result ToChars(char* first, char* last, float value, std::chars_format format);
std::to_chars_result ToChars(char* first, char* last, double value, std::chars_format format, int precision);
#else
template <typename Float, typename... Args>
std::to_chars_result ToChars(char* first, char* last, Float value, Args... args) {
    return std::to_chars(first, last, value, args...);
}
#endif
}  // namespace ogplay::hal
