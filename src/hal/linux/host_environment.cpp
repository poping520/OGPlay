#include "ogplay/hal/host_environment.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

#include <unistd.h>

#include <sys/random.h>
#include <cerrno>

#if !defined(__ANDROID__)
#include "../host_platform.h"
#include "game_identity.h"
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_video.h>
#include <X11/Xutil.h>
#endif

namespace ogplay::hal {
namespace {

std::recursive_mutex& EnvironmentMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

void ValidateOverrides(const std::span<const HostEnvironmentOverride> overrides) {
    std::unordered_set<std::string> names;
    for (const auto& override : overrides) {
        if (override.name.empty() || override.name.find('=') != std::string::npos ||
            override.name.find('\0') != std::string::npos ||
            (override.value.has_value() && override.value->find('\0') != std::string::npos)) {
            throw std::invalid_argument("invalid host environment override");
        }
        if (!names.insert(override.name).second) {
            throw std::invalid_argument("duplicate host environment override");
        }
    }
}

void RestoreEnvironment(const std::vector<std::pair<std::string, std::optional<std::string>>>& previous) noexcept {
    for (auto iterator = previous.rbegin(); iterator != previous.rend(); ++iterator) {
        if (iterator->second.has_value()) {
            static_cast<void>(setenv(iterator->first.c_str(), iterator->second->c_str(), 1));
        } else {
            static_cast<void>(unsetenv(iterator->first.c_str()));
        }
    }
}

}  // namespace

struct ScopedHostEnvironment::Impl final {
    std::unique_lock<std::recursive_mutex> lock{EnvironmentMutex()};
    std::vector<std::pair<std::string, std::optional<std::string>>> previous;

    ~Impl() { RestoreEnvironment(previous); }
};

ScopedHostEnvironment::ScopedHostEnvironment(const std::span<const HostEnvironmentOverride> overrides) {
    ValidateOverrides(overrides);
    auto impl = std::make_unique<Impl>();
    impl->previous.reserve(overrides.size());
    try {
        for (const auto& override : overrides) {
            const auto* prior = std::getenv(override.name.c_str());
            impl->previous.emplace_back(
                override.name, prior == nullptr ? std::nullopt : std::optional<std::string>(std::string(prior)));
            int result{};
            if (override.value.has_value()) {
                result = setenv(override.name.c_str(), override.value->c_str(), 1);
            } else {
                result = unsetenv(override.name.c_str());
            }
            if (result != 0) {
                throw std::runtime_error("failed to override host environment");
            }
        }
    } catch (...) {
        RestoreEnvironment(impl->previous);
        impl->previous.clear();
        throw;
    }
    impl_ = std::move(impl);
}

ScopedHostEnvironment::~ScopedHostEnvironment() = default;

std::optional<std::string> HostEnvironmentValue(const std::string_view name) {
    const std::lock_guard lock(EnvironmentMutex());
    const std::string owned_name(name);
    const auto* value = std::getenv(owned_name.c_str());
    return value == nullptr ? std::nullopt : std::optional<std::string>(std::string(value));
}

#if !defined(__ANDROID__)
void SetGameApplicationIdentity(std::string_view, const std::filesystem::path& icon, std::string_view style) {
    SetHostApplicationIdentity(GameDesktopId(icon, style));
}

void ApplyX11WindowIdentity(SDL_Window* window) {
    const auto* id = SDL_GetHint(SDL_HINT_APP_ID);
    if (!id || !*id) return;

    // SDL leaves the executable name in WM_CLASS.res_name. GNOME matches this
    // against the launcher's StartupWMClass before it considers res_class.
    const auto props = SDL_GetWindowProperties(window);
    auto* display = static_cast<Display*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    const auto xid = static_cast<Window>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    if (!display || !xid) return;
    std::string identity(id);
    XClassHint names{identity.data(), identity.data()};
    XSetClassHint(display, xid, &names);
}
#endif

void SetHostApplicationIdentity(const std::string_view identity) {
    if (identity.empty() || identity.size() > 128 || !std::all_of(identity.begin(), identity.end(), [](const char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                   c == '-';
        }))
        throw std::invalid_argument("host application identity must be 1..128 characters of [A-Za-z0-9._-]");
#if !defined(__ANDROID__)
    if (!SDL_SetHint(SDL_HINT_APP_ID, std::string(identity).c_str()))
        throw std::runtime_error("failed to set SDL application identity");
#endif
}

}  // namespace ogplay::hal

namespace ogplay::hal {
void FillSecureRandom(std::span<std::byte> output) {
    while (!output.empty()) {
        const auto size = getrandom(output.data(), output.size(), 0);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) throw std::runtime_error("OS secure random failed");
        output = output.subspan(static_cast<std::size_t>(size));
    }
}
}  // namespace ogplay::hal
