#pragma once

#include <filesystem>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ogplay::hal {

// The host OS as CMAKE_SYSTEM_NAME spells it: Windows, Darwin, Linux or Android.
[[nodiscard]] std::string_view HostPlatformName() noexcept;

// First SDL preferred locale (language-country), empty when unavailable. No guest locale effects.
[[nodiscard]] std::string HostPreferredLocale();

// OS CSPRNG; failure throws, never falls back to a PRNG.
void FillSecureRandom(std::span<std::byte> output);

struct HostEnvironmentOverride final {
    std::string name;
    std::optional<std::string> value;
};

class ScopedHostEnvironment final {
public:
    explicit ScopedHostEnvironment(std::span<const HostEnvironmentOverride> overrides);
    ~ScopedHostEnvironment();

    ScopedHostEnvironment(const ScopedHostEnvironment&) = delete;
    ScopedHostEnvironment& operator=(const ScopedHostEnvironment&) = delete;
    ScopedHostEnvironment(ScopedHostEnvironment&&) = delete;
    ScopedHostEnvironment& operator=(ScopedHostEnvironment&&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::filesystem::path HostExecutablePath();
[[nodiscard]] std::filesystem::path HostExecutableDirectory();
// Whether the frontend may opt in to portable user data beside the executable.
// Only Windows supports this. The platform default below is independent of portable mode.
[[nodiscard]] bool HostSupportsPortableMode() noexcept;
// Per-platform root for this user's application data (roadmap 08). Empty
// when the host environment does not say where it belongs, which callers
// must report rather than guess.
//   Windows  %APPDATA%\\OGPlay
//   iOS      ~/Documents/OGPlay
//   macOS    ~/Library/Application Support/OGPlay
//   Linux    $XDG_DATA_HOME/OGPlay, else ~/.local/share/OGPlay
[[nodiscard]] std::optional<std::filesystem::path> HostUserDataDirectory();
[[nodiscard]] std::optional<std::string> HostEnvironmentValue(std::string_view name);
// Set before the first window. The raw OS identity must be 1..128 characters of [A-Za-z0-9._-].
void SetHostApplicationIdentity(std::string_view identity);
// The host selects the identity matching its taskbar or desktop registration scheme.
void SetGameApplicationIdentity(std::string_view installation, const std::filesystem::path& icon,
                                std::string_view style);

}  // namespace ogplay::hal
