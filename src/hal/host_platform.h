#pragma once

struct SDL_Window;

namespace ogplay::hal {

struct HostSystemInfo;
// Fills os, device and cpu; host_system.cpp adds what is the same on every host.
void DescribeHostPlatform(HostSystemInfo& info);
void ApplyX11WindowIdentity(SDL_Window* window);
struct CloseConfirmation;
[[nodiscard]] bool ShowLinuxCloseDialog(SDL_Window* owner, const CloseConfirmation& text);

#if defined(__linux__) && !defined(__ANDROID__)
inline constexpr bool kLinuxHost = true;
#else
inline constexpr bool kLinuxHost = false;
#endif

// Private to the HAL; frontends ask HAL interfaces about host capabilities instead. The host this build targets, as
// constants: branches under `if constexpr` still compile on every host, and a hook declared everywhere but defined
// in one host's hal directory needs no definition in a discarded branch.
#ifdef __ANDROID__
inline constexpr bool kAndroidHost = true;
#else
inline constexpr bool kAndroidHost = false;
#endif
#ifdef _WIN32
inline constexpr bool kWindowsHost = true;
#else
inline constexpr bool kWindowsHost = false;
#endif
#if defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
inline constexpr bool kIosHost = true;
#else
inline constexpr bool kIosHost = false;
#endif
#if defined(__APPLE__) && !defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
inline constexpr bool kMacHost = true;
#else
inline constexpr bool kMacHost = false;
#endif

}  // namespace ogplay::hal
