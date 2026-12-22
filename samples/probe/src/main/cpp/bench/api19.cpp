// KitKat libc compatibility. The bench targets API 19, whose Bionic lacks symbols that static
// libc++ and Lua 5.1 import: rand/srand were header inlines over lrand48/srand48 there, and the
// float/long-double/wide conversions arrived in API 21. These hidden definitions resolve the
// imports inside libogbench.so with the same behavior API 19 headers and libc give.
// The wide ones are weak because some NDKs link their own copies from libandroid_support.
// <stdlib.h> is left out: at API 19 the NDK headers define some of these names as inlines.
#include <dlfcn.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

extern "C" {
long lrand48(void);
void srand48(long seed);
double strtod(const char* text, char** end);
long long strtoll(const char* text, char** end, int base);
unsigned long long strtoull(const char* text, char** end, int base);
}

namespace {

// Narrows an ASCII number prefix of a wide string, converts it with the narrow function and maps
// the end pointer back.
template <typename T, typename F>
T Wide(const wchar_t* text, wchar_t** end, F convert) {
    char buffer[128];
    size_t n = 0;
    while (n + 1 < sizeof(buffer) && text[n] > 0 && text[n] < 128) {
        buffer[n] = static_cast<char>(text[n]);
        ++n;
    }
    buffer[n] = 0;
    char* narrow_end = buffer;
    T value = convert(buffer, &narrow_end);
    if (end) *end = const_cast<wchar_t*>(text) + (narrow_end - buffer);
    return value;
}

}  // namespace

extern "C" {

__attribute__((visibility("hidden"))) int rand(void) {
    return static_cast<int>(lrand48());
}

__attribute__((visibility("hidden"))) void srand(unsigned int seed) {
    srand48(seed);
}

__attribute__((visibility("hidden"))) float strtof(const char* text, char** end) {
    return static_cast<float>(strtod(text, end));
}

__attribute__((visibility("hidden"))) long double strtold(const char* text, char** end) {
    return strtod(text, end);
}

__attribute__((weak, visibility("hidden"))) float wcstof(const wchar_t* text, wchar_t** end) {
    return Wide<float>(text, end, [](const char* s, char** e) { return static_cast<float>(strtod(s, e)); });
}

__attribute__((weak, visibility("hidden"))) long double wcstold(const wchar_t* text, wchar_t** end) {
    return Wide<long double>(text, end, [](const char* s, char** e) { return static_cast<long double>(strtod(s, e)); });
}

__attribute__((weak, visibility("hidden"))) long long wcstoll(const wchar_t* text, wchar_t** end, int base) {
    return Wide<long long>(text, end, [base](const char* s, char** e) { return strtoll(s, e, base); });
}

__attribute__((weak, visibility("hidden"))) unsigned long long wcstoull(const wchar_t* text, wchar_t** end, int base) {
    return Wide<unsigned long long>(text, end, [base](const char* s, char** e) { return strtoull(s, e, base); });
}

// Static libc++ reports abort messages through an API 21 function; keep the message on KitKat.
__attribute__((visibility("hidden"))) void __wrap_android_set_abort_message(const char* message) {
    auto set_message = reinterpret_cast<void (*)(const char*)>(dlsym(RTLD_DEFAULT, "android_set_abort_message"));
    if (set_message != nullptr) {
        set_message(message);
    } else if (message != nullptr) {
        (void)write(STDERR_FILENO, message, strlen(message));
        (void)write(STDERR_FILENO, "\n", 1);
    }
}

}  // extern "C"
