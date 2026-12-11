#pragma once

namespace ogplay::hal {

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
#if defined(__APPLE__)
inline constexpr bool kMacHost = true;
#else
inline constexpr bool kMacHost = false;
#endif

}  // namespace ogplay::hal
