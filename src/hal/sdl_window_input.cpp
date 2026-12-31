#include "ogplay/hal/window_input.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/hal/clock.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#include <SDL3/SDL.h>

#include "android/close_dialog.h"
#include "android/launcher_task.h"
#include "host_platform.h"
#include "ios/game_window.h"
#include "macos/game_window.h"
#include "windows/game_window.h"
#include "windows/window_icon.h"

namespace ogplay::hal {
// Android reads it from the environment the Java shell publishes (hal/android): the launcher process has
// no SDLActivity, and SDL's locale query needs one.
#if !defined(__ANDROID__)
std::string HostPreferredLocale() {
    int count{};
    SDL_Locale** locales = SDL_GetPreferredLocales(&count);

    struct FreeLocales {
        SDL_Locale** value;

        ~FreeLocales() { SDL_free(value); }
    } cleanup{locales};

    std::string result;
    if (locales && count > 0 && locales[0] && locales[0]->language) {
        result = locales[0]->language;
        if (locales[0]->country && locales[0]->country[0]) result += std::string("-") + locales[0]->country;
    }
    return result;
}
#endif

DisplayRect FitDisplayRect(const std::uint32_t source_width, const std::uint32_t source_height,
                           const std::uint32_t target_width, const std::uint32_t target_height) {
    if (source_width == 0 || source_height == 0 || target_width == 0 || target_height == 0) {
        throw std::invalid_argument("display layout dimensions must be non-zero");
    }
    const auto width_limited = static_cast<std::uint64_t>(target_width) * source_height <=
                               static_cast<std::uint64_t>(target_height) * source_width;
    std::uint32_t width{};
    std::uint32_t height{};
    if (width_limited) {
        width = target_width;
        height = static_cast<std::uint32_t>(static_cast<std::uint64_t>(target_width) * source_height / source_width);
        if (height == 0) height = 1;
    } else {
        height = target_height;
        width = static_cast<std::uint32_t>(static_cast<std::uint64_t>(target_height) * source_width / source_height);
        if (width == 0) width = 1;
    }
    return {(target_width - width) / 2U, (target_height - height) / 2U, width, height};
}

WindowGeometry FitWindowToDesktop(WindowGeometry client, const WindowGeometry work, const WindowBorders borders) {
    if (client.width <= 0 || client.height <= 0 || work.width <= 0 || work.height <= 0 || borders.top < 0 ||
        borders.left < 0 || borders.bottom < 0 || borders.right < 0)
        throw std::invalid_argument("invalid desktop window geometry");
    using Wide = std::int64_t;
    const Wide available_width = std::max<Wide>(1, Wide{work.width} - borders.left - borders.right);
    const Wide available_height = std::max<Wide>(1, Wide{work.height} - borders.top - borders.bottom);
    const bool oversized = client.width > available_width || client.height > available_height;
    if (oversized) {
        const auto fitted =
            FitDisplayRect(static_cast<std::uint32_t>(client.width), static_cast<std::uint32_t>(client.height),
                           static_cast<std::uint32_t>(available_width), static_cast<std::uint32_t>(available_height));
        client.width = static_cast<std::int32_t>(fitted.width);
        client.height = static_cast<std::int32_t>(fitted.height);
    }
    const Wide min_x = Wide{work.x} + borders.left, min_y = Wide{work.y} + borders.top;
    const Wide x = oversized ? min_x + (available_width - client.width) / 2 : client.x;
    const Wide y = oversized ? min_y + (available_height - client.height) / 2 : client.y;
    client.x = static_cast<std::int32_t>(std::clamp(x, min_x, min_x + available_width - client.width));
    client.y = static_cast<std::int32_t>(std::clamp(y, min_y, min_y + available_height - client.height));
    return client;
}

WindowGeometry OrientWindowToDesktop(WindowGeometry client, const WindowOrientation orientation,
                                     const WindowGeometry work, const WindowBorders borders, const bool fullscreen,
                                     const bool maximized, const std::optional<WindowSize> requested) {
    if (fullscreen || maximized || orientation == WindowOrientation::automatic || client.width == client.height ||
        (orientation == WindowOrientation::portrait) == (client.width < client.height))
        return client;
    // Fit after exchanging the size, but keep the original center (including when fitting shrinks it).
    auto swapped = client;
    if (requested && requested->width > 0 && requested->height > 0 &&
        (requested->width < requested->height) == (client.width < client.height)) {
        swapped.width = requested->height;
        swapped.height = requested->width;
    } else {
        std::swap(swapped.width, swapped.height);
    }
    swapped = FitWindowToDesktop(swapped, work, borders);
    client.x += (client.width - swapped.width) / 2;
    client.y += (client.height - swapped.height) / 2;
    client.width = swapped.width;
    client.height = swapped.height;
    return FitWindowToDesktop(client, work, borders);
}

MappedDisplayPoint MapDisplayPoint(const float target_x, const float target_y, const std::uint32_t source_width,
                                   const std::uint32_t source_height, const std::uint32_t target_width,
                                   const std::uint32_t target_height) {
    if (!std::isfinite(target_x) || !std::isfinite(target_y)) {
        throw std::invalid_argument("display point coordinates must be finite");
    }
    const auto layout = FitDisplayRect(source_width, source_height, target_width, target_height);
    const auto left = static_cast<float>(layout.x);
    const auto top = static_cast<float>(layout.y);
    const auto right = left + static_cast<float>(layout.width);
    const auto bottom = top + static_cast<float>(layout.height);
    const auto inside = target_x >= left && target_x < right && target_y >= top && target_y < bottom;
    const auto normalized_x = std::clamp((target_x - left) / static_cast<float>(layout.width), 0.0F, 1.0F);
    const auto normalized_y = std::clamp((target_y - top) / static_cast<float>(layout.height), 0.0F, 1.0F);
    return {normalized_x * static_cast<float>(source_width), normalized_y * static_cast<float>(source_height), inside};
}

FrameRateSampler::FrameRateSampler(const std::uint64_t ticks_per_second, const std::uint64_t update_interval_ticks)
    : ticks_per_second_(ticks_per_second), update_interval_ticks_(update_interval_ticks) {
    if (ticks_per_second_ == 0U || update_interval_ticks_ == 0U) {
        throw std::invalid_argument("frame-rate sampler periods must be non-zero");
    }
}

std::optional<double> FrameRateSampler::Observe(const std::uint64_t presented_frames, const std::uint64_t ticks) {
    if (!initialized_) {
        previous_frames_ = presented_frames;
        previous_ticks_ = ticks;
        initialized_ = true;
        return std::nullopt;
    }
    if (presented_frames < previous_frames_ || ticks < previous_ticks_) {
        throw std::invalid_argument("frame-rate sample must be monotonic");
    }
    const auto elapsed = ticks - previous_ticks_;
    if (elapsed < update_interval_ticks_) return std::nullopt;
    const auto frames = presented_frames - previous_frames_;
    const auto rate = static_cast<long double>(frames) * static_cast<long double>(ticks_per_second_) /
                      static_cast<long double>(elapsed);
    previous_frames_ = presented_frames;
    previous_ticks_ = ticks;
    return static_cast<double>(rate);
}

namespace {

[[nodiscard]] std::uint32_t NormalizeKeyModifiers(const SDL_Keymod modifiers) {
    std::uint32_t result{};
    const auto add = [&](const SDL_Keymod source, const KeyModifier target) {
        if ((modifiers & source) != 0) {
            result |= static_cast<std::uint32_t>(target);
        }
    };
    add(SDL_KMOD_LSHIFT, KeyModifier::left_shift);
    add(SDL_KMOD_RSHIFT, KeyModifier::right_shift);
    add(SDL_KMOD_LCTRL, KeyModifier::left_control);
    add(SDL_KMOD_RCTRL, KeyModifier::right_control);
    add(SDL_KMOD_LALT, KeyModifier::left_alt);
    add(SDL_KMOD_RALT, KeyModifier::right_alt);
    add(SDL_KMOD_LGUI, KeyModifier::left_meta);
    add(SDL_KMOD_RGUI, KeyModifier::right_meta);
    add(SDL_KMOD_CAPS, KeyModifier::caps_lock);
    add(SDL_KMOD_NUM, KeyModifier::num_lock);
    return result;
}

constexpr SDL_InitFlags kSdlSubsystems = SDL_INIT_VIDEO | SDL_INIT_GAMEPAD;

std::string RequestedBackendName(const VideoBackend backend) {
    switch (backend) {
    case VideoBackend::automatic: return {};
    case VideoBackend::dummy: return "dummy";
    case VideoBackend::offscreen: return "offscreen";
    }
    throw std::invalid_argument("unknown video backend");
}

std::runtime_error SdlError(const std::string_view operation) {
    return std::runtime_error(std::string(operation) + " failed: " + SDL_GetError());
}

[[nodiscard]] PointerButton MapPointerButton(const Uint8 button) noexcept {
    switch (button) {
    case SDL_BUTTON_LEFT: return PointerButton::primary;
    case SDL_BUTTON_MIDDLE: return PointerButton::middle;
    case SDL_BUTTON_RIGHT: return PointerButton::secondary;
    case SDL_BUTTON_X1: return PointerButton::auxiliary_1;
    case SDL_BUTTON_X2: return PointerButton::auxiliary_2;
    default: return PointerButton::unknown;
    }
}

class SdlWindowInput final : public WindowInput {
public:
    explicit SdlWindowInput(const VideoBackend backend) {
        const auto requested = RequestedBackendName(backend);
        const auto already_initialized = (SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) != 0;
        if (already_initialized && !requested.empty()) {
            const auto* current = SDL_GetCurrentVideoDriver();
            if (current == nullptr || requested != current) {
                throw std::logic_error("SDL video subsystem already uses another backend");
            }
        }
        if (!already_initialized && !requested.empty() && !SDL_SetHint(SDL_HINT_VIDEO_DRIVER, requested.c_str())) {
            throw SdlError("SDL_SetHint(SDL_HINT_VIDEO_DRIVER)");
        }
        if constexpr (kAndroidHost) {
            // The frontend must consume background events before pausing the guest and closing
            // demand-driven sensors. SDL's default blocks inside PollEvent until resume instead.
            if (!SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0"))
                throw SdlError("SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE)");
            // ANGLE's Vulkan display stores its current context in bionic TLS_SLOT_OPENGL, where
            // Mali's native GLES driver keeps its own; SDL's GLES2 renderer on the same thread then
            // draws nothing. The Vulkan renderer shares no GL thread state with ANGLE.
            if (!SDL_SetHint(SDL_HINT_RENDER_DRIVER, "vulkan")) throw SdlError("SDL_SetHint(SDL_HINT_RENDER_DRIVER)");
        }
        // SDL would otherwise follow the last window's close request with SDL_EVENT_QUIT, which
        // the owner cannot refuse.
        if (!SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0")) {
            throw SdlError("SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE)");
        }
        if (!SDL_InitSubSystem(kSdlSubsystems)) {
            SDL_QuitSubSystem(kSdlSubsystems);
            throw SdlError("SDL_InitSubSystem");
        }
        initialized_ = true;
        if (!SDL_AddEventWatch(WatchLifecycle, this)) {
            SDL_QuitSubSystem(kSdlSubsystems);
            initialized_ = false;
            throw SdlError("SDL_AddEventWatch");
        }
    }

    ~SdlWindowInput() override {
        SDL_RemoveEventWatch(WatchLifecycle, this);
        Close();
        if (initialized_) SDL_QuitSubSystem(kSdlSubsystems);
    }

    void Open(const WindowOptions& options) override {
        if (window_ != nullptr) throw std::logic_error("window is already open");
        if (options.width == 0 || options.height == 0 ||
            options.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
            options.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
            throw std::invalid_argument("window dimensions are out of range");
        }

        // On phones and tablets the window always fills the screen, so lock the screen to the
        // shape of the guest surface; otherwise a resizable window follows the device rotation.
        // Desktop SDL ignores this hint.
        const char* orientations =
            options.width >= options.height ? "LandscapeLeft LandscapeRight" : "Portrait PortraitUpsideDown";
        if (!SDL_SetHint(SDL_HINT_ORIENTATIONS, orientations)) {
            throw SdlError("SDL_SetHint(SDL_HINT_ORIENTATIONS)");
        }

        SDL_WindowFlags flags = options.hidden ? SDL_WINDOW_HIDDEN : 0;
        if (options.resizable) flags |= SDL_WINDOW_RESIZABLE;
        if constexpr (kAndroidHost || kIosHost) {
            // A phone window always covers the display; fullscreen also hides the system bars
            // (SDL keeps them hidden with sticky immersive mode).
            flags |= SDL_WINDOW_FULLSCREEN;
            // UIKit sizes the Metal layer in points (half or a third of the pixels) unless asked.
            // Window size and touches stay in points.
            if constexpr (kIosHost) flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
        } else {
            // Size and position the decorated window before its first visible frame.
            flags |= SDL_WINDOW_HIDDEN;
        }
        if (BackendName() == "wayland") {
            // Ask SDL to own and resize the wl_egl_window even with a non-GL renderer.
            const auto props = SDL_CreateProperties();
            if (!props) throw SdlError("SDL_CreateProperties");
            const bool configured =
                SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, options.title.c_str()) &&
                SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, options.width) &&
                SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, options.height) &&
                SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER,
                                      static_cast<Sint64>(flags | SDL_WINDOW_HIGH_PIXEL_DENSITY)) &&
                SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_WAYLAND_CREATE_EGL_WINDOW_BOOLEAN, true);
            if (configured) window_ = SDL_CreateWindowWithProperties(props);
            SDL_DestroyProperties(props);
            if (!configured) throw SdlError("Wayland window properties");
        } else {
            window_ = SDL_CreateWindow(options.title.c_str(), static_cast<int>(options.width),
                                       static_cast<int>(options.height), flags);
        }
        if (window_ == nullptr) throw SdlError("SDL_CreateWindow");
        try {
            if constexpr (kWindowsHost) windows::ApplyGameWindowChrome(Win32Handle());
            if constexpr (!kAndroidHost && !kIosHost) FitWindowToDesktop(options);
            renderer_ = SDL_CreateRenderer(window_, nullptr);
            if (renderer_ == nullptr) throw SdlError("SDL_CreateRenderer");
            if constexpr (kIosHost) ios::ApplyWindowOrientation(window_);
            if constexpr (kLinuxHost) {
                // Renderer creation can recreate the native X11 window.
                if (BackendName() == "x11") ApplyX11WindowIdentity(window_);
            }
            if constexpr (!kAndroidHost && !kIosHost) {
                if (!options.hidden) ShowDesktopWindow();
            }
        } catch (...) {
            Close();
            throw;
        }
        if constexpr (kAndroidHost) RegisterAndroidNativeWindow(native_window_);
        opened_hidden_ = options.hidden;
        present_count_ = 0;
        modifiers_ = NormalizeKeyModifiers(SDL_GetModState());
    }

    void Close() noexcept override {
        if (window_ == nullptr) return;
        if constexpr (kWindowsHost) {
            native_window_->BeginInvalidation();
#ifdef _WIN32
            if (hwnd_target_ && !native_window_->Detached()) {
                // Keep SDL alive until the GL owner retires, without a UI wait.
                SDL_InitSubSystem(kSdlSubsystems);
                auto* closing = std::exchange(window_, nullptr);
                auto* renderer = std::exchange(renderer_, nullptr);
                auto* texture = std::exchange(texture_, nullptr);
                layer_textures_.clear();  // freed with their renderer
                hwnd_target_->CloseWhenDetached([closing, renderer, texture, icons = win32_icons_] {
                    SDL_DestroyTexture(texture);
                    SDL_DestroyRenderer(renderer);
                    SDL_DestroyWindow(closing);
                    icons->Release();
                    SDL_QuitSubSystem(kSdlSubsystems);
                });
                hwnd_target_.reset();
                return;
            }
#endif
            if (hwnd_target_) hwnd_target_->Release();
            hwnd_target_.reset();
        } else {
            native_window_->Invalidate();
        }
        if constexpr (kIosHost) {
            ios_close_swipe_ = {};
            gamepads_.clear();
            ios_published_ = false;
            if (ios_view_) ios::DestroyMetalView(std::exchange(ios_view_, nullptr));
        }
        if constexpr (kMacHost) {
            if (metal_target_) metal_target_->Release();
            metal_target_.reset();
        }
        DestroyFrameTexture();
        SDL_DestroyRenderer(renderer_);
        renderer_ = nullptr;
        SDL_DestroyWindow(window_);
        window_ = nullptr;
#ifdef _WIN32
        win32_icons_->Release();  // after the window: it may draw them until destroyed
#endif
    }

    void Show() override {
        if (window_ == nullptr) throw std::logic_error("show requires an open window");
        if constexpr (kAndroidHost || kIosHost) {
            if (!SDL_ShowWindow(window_)) throw SdlError("SDL_ShowWindow");
            if constexpr (kIosHost) ios::ApplyWindowOrientation(window_);
        } else {
            ShowDesktopWindow();
        }
        opened_hidden_ = false;
    }

    bool Hide() noexcept override { return window_ != nullptr && SDL_HideWindow(window_); }

    bool ToggleFullscreen() override {
        if (!window_ || !SupportsFullscreenToggle()) return false;
        const bool fullscreen = (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN) != 0;
        return SDL_SetWindowFullscreen(window_, !fullscreen);
    }

    bool SetRelativePointer(const bool enabled) override {
        if (window_ == nullptr) throw std::logic_error("relative pointer requires an open window");
        return SDL_SetWindowRelativeMouseMode(window_, enabled);
    }

    bool SetTextInput(bool enabled) override {
        if (window_ == nullptr) throw std::logic_error("text input requires an open window");
        return enabled ? SDL_StartTextInput(window_) : SDL_StopTextInput(window_);
    }

    void ResizeForOrientation(WindowOrientation orientation) override {
        if (window_ == nullptr) throw std::logic_error("orientation resize requires an open window");
        if (orientation == WindowOrientation::automatic) return;
        const char* directions = "";
        switch (orientation) {
        case WindowOrientation::automatic: break;
        case WindowOrientation::portrait: directions = "Portrait PortraitUpsideDown"; break;
        case WindowOrientation::landscape: directions = "LandscapeLeft LandscapeRight"; break;
        }
        if constexpr (kIosHost || kAndroidHost) {
            if (!SDL_SetHint(SDL_HINT_ORIENTATIONS, directions)) throw SdlError("SDL_SetHint(SDL_HINT_ORIENTATIONS)");
            if constexpr (kIosHost) {
                ios::ApplyWindowOrientation(window_);
                return;
            }
            // SDL Android reapplies the hint in SetWindowResizable, not in a hint callback.
            // Toggle and restore: SDL skips the backend call when the flag does not change.
            const bool resizable = (SDL_GetWindowFlags(window_) & SDL_WINDOW_RESIZABLE) != 0;
            if (!SDL_SetWindowResizable(window_, !resizable) || !SDL_SetWindowResizable(window_, resizable))
                throw SdlError("SDL_SetWindowResizable");
        } else {
            const auto flags = SDL_GetWindowFlags(window_);
            if ((flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)) != 0) return;
            const auto state = State();
            if (state.width == state.height ||
                (orientation == WindowOrientation::portrait) == (state.width < state.height))
                return;
            const auto [work, borders] = DesktopBounds();
            WindowGeometry client{.width = static_cast<int>(state.width), .height = static_cast<int>(state.height)};
            if (!SDL_GetWindowPosition(window_, &client.x, &client.y)) throw SdlError("SDL_GetWindowPosition");
            // Untouched since OGPlay last sized it: rotate the unfitted request, not the work-area fit.
            const bool user_sized = client.width != applied_size_.width || client.height != applied_size_.height;
            if (user_sized) requested_size_.reset();
            const auto target =
                OrientWindowToDesktop(client, orientation, work, borders, false, false, requested_size_);
            if (!SDL_SetWindowSize(window_, target.width, target.height)) throw SdlError("SDL_SetWindowSize");
            if (BackendName() != "wayland" && !SDL_SetWindowPosition(window_, target.x, target.y))
                throw SdlError("SDL_SetWindowPosition");
            // State() and the renderer must see the new size before any next input/present.
            if (!SDL_SyncWindow(window_)) throw SdlError("SDL_SyncWindow");
            if (requested_size_) std::swap(requested_size_->width, requested_size_->height);
            RecordAppliedSize();
        }
    }

    void SetTitle(const std::string_view title) override {
        if (window_ == nullptr) {
            throw std::logic_error("window title requires an open window");
        }
        if (title.find('\0') != std::string_view::npos) {
            throw std::invalid_argument("window title contains an embedded NUL");
        }
        const std::string owned{title};
        if (!SDL_SetWindowTitle(window_, owned.c_str())) {
            throw SdlError("SDL_SetWindowTitle");
        }
    }

    void SetIcon(const std::span<const IconImage> sizes) override {
        if (window_ == nullptr) throw std::logic_error("window icon requires an open window");
        if (sizes.empty()) throw std::invalid_argument("window icon needs at least one size");
        for (const auto& image : sizes)
            if (image.width == 0 || image.height == 0 || image.width > 1024 || image.height > 1024 ||
                image.rgba.size() != static_cast<std::size_t>(image.width) * image.height * 4U)
                throw std::invalid_argument("window icon dimensions do not match its pixels");
        // SDL copies the pixels into the platform icon before returning, so borrowed buffers suffice.
        const auto wrap = [](const IconImage& image) {
            return SDL_CreateSurfaceFrom(static_cast<int>(image.width), static_cast<int>(image.height),
                                         SDL_PIXELFORMAT_RGBA32, const_cast<std::uint8_t*>(image.rgba.data()),
                                         static_cast<int>(image.width * 4U));
        };
        SDL_Surface* surface = wrap(sizes.front());
        if (surface == nullptr) throw SdlError("SDL_CreateSurfaceFrom");
        bool set = true;
        for (const auto& image : sizes.subspan(1)) {
            SDL_Surface* alternate = wrap(image);
            set = alternate != nullptr && SDL_AddSurfaceAlternateImage(surface, alternate);
            SDL_DestroySurface(alternate);
            if (!set) break;
        }
        set = set && SDL_SetWindowIcon(window_, surface);
        SDL_DestroySurface(surface);
        if (!set) throw SdlError("SDL_SetWindowIcon");
#ifdef _WIN32
        // SDL hands Windows one HICON for both slots; give each slot the size that matches it instead.
        win32_icons_->Apply(Win32Handle(), sizes);
#endif
    }

    bool ConfirmClose(const CloseConfirmation& text) override {
        if (window_ == nullptr) throw std::logic_error("close confirmation requires an open window");
        if constexpr (kWindowsHost) {
            return windows::ShowCloseConfirmation(Win32Handle(), text);
        } else if constexpr (kLinuxHost) {
            if (BackendName() == "x11" || BackendName() == "wayland") {
                modifiers_ = 0;
                return ShowLinuxCloseDialog(window_, text);
            }
        } else if constexpr (kMacHost) {
            if (BackendName() == "cocoa") return ShowMacCloseDialog(text);
        } else if constexpr (kIosHost) {
            return ShowIosCloseDialog(text);
        } else if constexpr (kAndroidHost) {
            return ShowAndroidCloseDialog(text);
        }
        return ShowSdlCloseConfirmation(text);
    }

    WindowState State() const override {
        if (window_ == nullptr) return {};
        int width{};
        int height{};
        if (!SDL_GetWindowSize(window_, &width, &height)) {
            throw SdlError("SDL_GetWindowSize");
        }
        return {
            .open = true,
            .id = SDL_GetWindowID(window_),
            .width = static_cast<std::uint32_t>(width),
            .height = static_cast<std::uint32_t>(height),
            .present_count = present_count_,
            // SDL disables the screen saver for its video lifetime unless
            // SDL_HINT_VIDEO_ALLOW_SCREENSAVER asks otherwise.
            .display_sleep_inhibited = !SDL_ScreenSaverEnabled(),
        };
    }

    std::optional<DisplayRect> DisplaySize() const override {
        const SDL_DisplayID display = window_ != nullptr ? SDL_GetDisplayForWindow(window_) : SDL_GetPrimaryDisplay();
        const SDL_DisplayMode* mode = display != 0 ? SDL_GetCurrentDisplayMode(display) : nullptr;
        if (mode == nullptr || mode->w <= 0 || mode->h <= 0) return std::nullopt;
        // Modes are in screen coordinates; their pixel density makes them device pixels.
        const float density = mode->pixel_density > 0.0F ? mode->pixel_density : 1.0F;
        return DisplayRect{0, 0, static_cast<std::uint32_t>(static_cast<float>(mode->w) * density + 0.5F),
                           static_cast<std::uint32_t>(static_cast<float>(mode->h) * density + 0.5F)};
    }

    std::string_view BackendName() const noexcept override {
        const auto* name = SDL_GetCurrentVideoDriver();
        return name == nullptr ? std::string_view{} : std::string_view{name};
    }

    std::string RendererName() const override {
        const auto* name = renderer_ ? SDL_GetRendererName(renderer_) : nullptr;
        return name ? name : "none";
    }

    std::optional<GpuAdapterInfo> RendererAdapter() const override {
        if constexpr (kWindowsHost) {
            if (renderer_ && RendererName() == "direct3d11") {
                auto* device = SDL_GetPointerProperty(SDL_GetRendererProperties(renderer_),
                                                      SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr);
                return DescribeHostD3d11Device(device);
            }
        }
        return std::nullopt;
    }

    void PumpEvents() override {
        if (window_ == nullptr) throw std::logic_error("event pumping requires an open window");
        SDL_PumpEvents();
    }

    std::vector<InputEvent> PollEvents() override {
        if (window_ == nullptr) throw std::logic_error("event polling requires an open window");
        std::vector<InputEvent> result;
        ServicePresentationWindow();
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            AppendEvent(event, result);
        }
        // A lifecycle callback may arrive on another thread or while a guest
        // call pumps SDL. Keep it durable even if SDL subsequently flushes its
        // event queue. Only this owner-thread boundary delivers it upstream.
        std::scoped_lock lock(lifecycle_mutex_);
        if (lifecycle_overflow_) {
            throw std::runtime_error("SDL lifecycle notification budget exhausted");
        }
        if (lifecycle_count_ != 0) {
            modifiers_ = 0;
            // Cancel boundaries invalidate queued input, including a partial
            // down/up pair. Do not replay a stale click after resuming.
            std::erase_if(result, [](const auto& input) {
                return input.type != InputEventType::quit && input.type != InputEventType::close_requested &&
                       input.type != InputEventType::gamepad_added && input.type != InputEventType::gamepad_removed;
            });
            result.insert(result.begin(), lifecycle_events_.begin(), lifecycle_events_.begin() + lifecycle_count_);
            lifecycle_count_ = 0;
        }
        if constexpr (kIosHost) {
            for (auto& input : result) {
                // The close handler cancels active guest input before showing the dialog.
                if (ios_close_swipe_.Handle(input)) input.type = InputEventType::close_requested;
            }
        }
        return result;
    }

    void* PresentationDisplay() const override {
        const auto* property =
            BackendName() == "wayland" ? SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER : SDL_PROP_WINDOW_X11_DISPLAY_POINTER;
        return window_ ? SDL_GetPointerProperty(SDL_GetWindowProperties(window_), property, nullptr) : nullptr;
    }

    NativeWindowPlatform PresentationPlatform() const override {
        const char* driver = SDL_GetCurrentVideoDriver();
#if defined(__linux__) && !defined(__ANDROID__)
        if (window_ && !(SDL_GetWindowFlags(window_) & SDL_WINDOW_HIDDEN) && PresentationDisplay()) {
            if (BackendName() == "x11") return NativeWindowPlatform::x11;
            if (BackendName() == "wayland") return NativeWindowPlatform::wayland;
        }
#endif
        if (kWindowsHost && window_ && driver && std::string_view(driver) == "windows" &&
            !(SDL_GetWindowFlags(window_) & SDL_WINDOW_HIDDEN))
            return NativeWindowPlatform::hwnd;
        if (window_ && driver && ((kMacHost && BackendName() == "cocoa") || (kIosHost && BackendName() == "uikit")) &&
            !(SDL_GetWindowFlags(window_) & SDL_WINDOW_HIDDEN))
            return NativeWindowPlatform::layer;
        return kAndroidHost && window_ && driver && std::string_view(driver) == "android" &&
                       !(SDL_GetWindowFlags(window_) & SDL_WINDOW_HIDDEN)
                   ? NativeWindowPlatform::window
                   : NativeWindowPlatform::none;
    }

    std::shared_ptr<NativeWindow> PresentationWindow() const override { return native_window_; }

    void ServicePresentationWindow() override {
#if defined(__linux__) && !defined(__ANDROID__)
        if (window_ && (BackendName() == "x11" || BackendName() == "wayland")) {
            if (native_window_->Returning()) {
                if (!renderer_) renderer_ = SDL_CreateRenderer(window_, nullptr);
                if (!renderer_) throw SdlError("SDL_CreateRenderer after GPU presentation");
                linux_window_ = nullptr;
                native_window_->Reclaimed();
            } else if (native_window_->Requested()) {
                int width{}, height{};
                if ((SDL_GetWindowFlags(window_) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) ||
                    !SDL_GetWindowSizeInPixels(window_, &width, &height) || width <= 0 || height <= 0) {
                    native_window_->BeginInvalidation();
                    linux_window_ = nullptr;
                    return;
                }
                if (renderer_) {
                    DestroyFrameTexture();
                    SDL_DestroyRenderer(std::exchange(renderer_, nullptr));
                }
                const auto props = SDL_GetWindowProperties(window_);
                auto* handle = BackendName() == "wayland"
                                   ? SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_EGL_WINDOW_POINTER, nullptr)
                                   : reinterpret_cast<void*>(static_cast<std::uintptr_t>(
                                         SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
                auto* display = PresentationDisplay();
                if (!handle || !display) {
                    native_window_->FailPreparation(std::make_exception_ptr(SdlError("Linux presentation target")));
                    return;
                }
                if (linux_window_ != handle || linux_width_ != width || linux_height_ != height) {
                    native_window_->BeginInvalidation();
                    linux_window_ = nullptr;
                    if (!native_window_->Detached()) return;
                    linux_window_ = handle;
                    linux_width_ = width;
                    linux_height_ = height;
                    native_window_->AllowPublication(++linux_generation_);
                    native_window_->Publish(handle, linux_generation_, false, true, static_cast<std::uint32_t>(width),
                                            static_cast<std::uint32_t>(height), display);
                }
            }
        }
#endif
        if constexpr (kWindowsHost) {
            if (!window_ || BackendName() != "windows") return;
            if (native_window_->Returning()) {
                if (hwnd_target_ && !hwnd_target_->Release()) return;
                hwnd_target_.reset();
                if (!renderer_) {
                    renderer_ = SDL_CreateRenderer(window_, nullptr);
                    if (!renderer_) throw SdlError("SDL_CreateRenderer after GPU presentation");
                }
                native_window_->Reclaimed();
            } else if (native_window_->Requested()) {
                try {
                    if (!hwnd_target_) {
                        const auto picture = CaptureShownFrame();
                        hwnd_target_ = windows::CreateGameWindowTarget(Win32Handle(), native_window_, picture.get());
                        DestroyFrameTexture();
                        if (renderer_) windows::DestroyGameRenderer(std::exchange(renderer_, nullptr));
                    }
                    hwnd_target_->Service();
                } catch (...) {
                    native_window_->FailPreparation(std::current_exception());
                }
            }
        }
        if constexpr (kIosHost) {
            if (!window_ || BackendName() != "uikit") return;
            native_window_->ServiceOwnerWork();
            {
                std::scoped_lock lock(lifecycle_mutex_);
                if (background_ || terminating_) return;
            }
            if (native_window_->Returning()) {
                ios_published_ = false;
                if (ios_view_) ios::DestroyMetalView(std::exchange(ios_view_, nullptr));
                if (!renderer_) renderer_ = SDL_CreateRenderer(window_, nullptr);
                if (!renderer_) throw SdlError("SDL_CreateRenderer after Metal presentation");
                native_window_->Reclaimed();
            } else if (native_window_->Requested() && native_window_->Detached()) {
                // SDL keeps its renderer view on UIKit's view stack. Push an independent
                // layer for ANGLE and pop it only after EGL has detached.
                if (!ios_view_) {
                    DestroyFrameTexture();
                    if (renderer_) SDL_DestroyRenderer(std::exchange(renderer_, nullptr));
                    ios_view_ = ios::CreateMetalView(window_);
                    if (!ios_view_) {
                        native_window_->FailPreparation(std::make_exception_ptr(SdlError("SDL_Metal_CreateView")));
                        return;
                    }
                }
                auto* layer = SDL_Metal_GetLayer(ios_view_);
                if (!layer) {
                    native_window_->FailPreparation(std::make_exception_ptr(SdlError("SDL_Metal_GetLayer")));
                    return;
                }
                std::scoped_lock lock(lifecycle_mutex_);
                if (!background_ && !terminating_ && !ios_published_) {
                    const auto generation = native_window_->SurfaceGeneration() + 1;
                    native_window_->AllowPublication(generation);
                    native_window_->Publish(layer, generation, true, false);
                    ios_published_ = true;
                }
            }
        }
        if constexpr (kMacHost) {
            if (!window_ || BackendName() != "cocoa") return;
            if (native_window_->Returning()) {
                if (metal_target_ && !metal_target_->Release()) return;
                metal_target_.reset();
                if (!renderer_) {
                    renderer_ = SDL_CreateRenderer(window_, nullptr);
                    if (!renderer_) throw SdlError("SDL_CreateRenderer after GPU presentation");
                }
                native_window_->Reclaimed();
            } else if (native_window_->Requested()) {
                if (!metal_target_) {
                    DestroyFrameTexture();
                    if (renderer_) SDL_DestroyRenderer(std::exchange(renderer_, nullptr));
                    const auto properties = SDL_GetWindowProperties(window_);
                    auto* host = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
                    metal_target_ = macos::CreateGameWindowTarget(
                        host, native_window_,
                        SDL_GetNumberProperty(properties, SDL_PROP_WINDOW_COCOA_METAL_VIEW_TAG_NUMBER, 0));
                }
                metal_target_->Service();
            }
        }
        if constexpr (kAndroidHost) {
            if (native_window_->Returning()) {
                if (!AndroidSurfaceAvailable()) return;
                if (!renderer_) {
                    renderer_ = SDL_CreateRenderer(window_, nullptr);
                    if (!renderer_) return;  // Native surface may be between destroyed and changed callbacks.
                }
                native_window_->Reclaimed();
            } else if (native_window_->Requested() && AndroidSurfaceAvailable()) {
                DestroyFrameTexture();
                if (renderer_) SDL_DestroyRenderer(std::exchange(renderer_, nullptr));
                const auto generation = AndroidSurfaceGeneration();
                native_window_->Publish(SDL_GetPointerProperty(SDL_GetWindowProperties(window_),
                                                               SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr),
                                        generation);
            }
        }
    }

    bool CpuPresentationReady() const override {
        if constexpr (kIosHost) {
            // UIKit can pump a resign-active notification inside a guest call,
            // before the game loop gets its next PollEvents boundary.
            std::scoped_lock lock(lifecycle_mutex_);
            return renderer_ && !background_ && !terminating_;
        }
        if (kWindowsHost || BackendName() == "x11" || BackendName() == "wayland") {
            int width{}, height{};
            if (!window_ || !renderer_) return false;
            const auto flags = SDL_GetWindowFlags(window_);
            // Manual stepping deliberately keeps the CPU capture window hidden.
            return !(flags & SDL_WINDOW_MINIMIZED) && (opened_hidden_ || !(flags & SDL_WINDOW_HIDDEN)) &&
                   SDL_GetWindowSizeInPixels(window_, &width, &height) && width > 0 && height > 0;
        }
        if constexpr (kAndroidHost) {
            int width{}, height{};
            return AndroidSurfaceAvailable() && renderer_ &&
                   SDL_GetCurrentRenderOutputSize(renderer_, &width, &height) && width > 0 && height > 0;
        }
        return renderer_ != nullptr;
    }

    void PresentRgba8(const std::span<const std::uint8_t> pixels, const std::uint32_t width,
                      const std::uint32_t height) override {
        if (window_ == nullptr) throw std::logic_error("frame presentation requires an open window");
        if (width == 0 || height == 0 || width > static_cast<std::uint32_t>(std::numeric_limits<int>::max() / 4) ||
            height > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
            throw std::invalid_argument("RGBA8 frame dimensions are out of range");
        }
        const auto row_bytes = static_cast<std::size_t>(width) * 4;
        if (height > std::numeric_limits<std::size_t>::max() / row_bytes || pixels.size() != row_bytes * height) {
            throw std::invalid_argument("RGBA8 frame byte count does not match dimensions");
        }

        ServicePresentationWindow();
        if (!renderer_) return;
        EnsureFrameTexture(width, height, SDL_TEXTUREACCESS_STREAMING);
        UploadPixels(texture_, pixels, width);
        ShowFrameTexture();
    }

    void PresentLayers(const base::LayeredFrame& frame) override {
        if (window_ == nullptr) throw std::logic_error("frame presentation requires an open window");
        ServicePresentationWindow();
        if (!renderer_) return;
        if (!CanBlend(frame)) return PresentRgba8(frame.Flatten(), frame.Width(), frame.Height());
        EnsureFrameTexture(frame.Width(), frame.Height(), SDL_TEXTUREACCESS_TARGET);
        // Every upload precedes the target switch, so tiled GPUs keep one pass per target.
        for (const auto& layer : frame.Layers())
            UpdateLayerTexture(layer);
        std::erase_if(layer_textures_, [&](const auto& entry) {
            const bool shown =
                std::ranges::any_of(frame.Layers(), [&](const auto& layer) { return layer.producer == entry.first; });
            if (!shown) SDL_DestroyTexture(entry.second.texture);
            return !shown;
        });
        if (!SDL_SetRenderTarget(renderer_, texture_)) throw SdlError("SDL_SetRenderTarget");
        try {
            if (!SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255) || !SDL_RenderClear(renderer_))
                throw SdlError("clear the frame target");
            for (const auto& layer : frame.Layers())
                DrawLayer(layer, frame);
        } catch (...) {
            SDL_SetRenderTarget(renderer_, nullptr);
            throw;
        }
        if (!SDL_SetRenderTarget(renderer_, nullptr)) throw SdlError("SDL_SetRenderTarget for the window");
        ShowFrameTexture();
    }

    DisplayRect ShownFrame(const std::uint32_t width, const std::uint32_t height) const override {
        int output_width{}, output_height{};
        if (!window_ || width == 0 || height == 0 ||
            !SDL_GetWindowSizeInPixels(window_, &output_width, &output_height) || output_width <= 0 ||
            output_height <= 0)
            return {};
        double scale = 1.0;
        // SDL's window is not a high-density one here, but the GPU target's layer is.
        if constexpr (kMacHost)
            if (BackendName() == "cocoa")
                scale = macos::GameWindowScale(SDL_GetPointerProperty(SDL_GetWindowProperties(window_),
                                                                      SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr));
        return FitDisplayRect(width, height, static_cast<std::uint32_t>(std::lround(output_width * scale)),
                              static_cast<std::uint32_t>(std::lround(output_height * scale)));
    }

    void SetFrameOverlay(std::shared_ptr<const FrameOverlay> overlay) override {
        if (overlay == overlay_) return;
        overlay_ = std::move(overlay);
        DestroyOverlayTexture();
    }

private:
    struct LayerTexture {
        SDL_Texture* texture{};
        std::uint32_t width{}, height{};
        std::weak_ptr<const std::vector<std::uint8_t>> picture;  // what it holds, without a lease on it
    };

    // Colour replaces, the target's alpha stays opaque: for pictures whose alpha is meaningless.
    static SDL_BlendMode ReplaceColor() {
        return SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ZERO, SDL_BLENDOPERATION_ADD,
                                          SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
    }

    // SDL's software renderer has no custom blending, and no fixed mode fades a picture while ignoring its alpha.
    bool CanBlend(const base::LayeredFrame& frame) const {
        const auto* name = SDL_GetRendererName(renderer_);
        const bool software = name && std::string_view(name) == SDL_SOFTWARE_RENDERER;
        return std::ranges::none_of(frame.Layers(), [&](const base::FrameLayer& layer) {
            return layer.opaque && !layer.solid && (software || layer.alpha != 1);
        });
    }

    void UploadPixels(SDL_Texture* texture, std::span<const std::uint8_t> pixels, std::uint32_t width) {
        const auto started = Clock::SteadyTimestampNs();
        if (!SDL_UpdateTexture(texture, nullptr, pixels.data(), static_cast<int>(width * 4)))
            throw SdlError("SDL_UpdateTexture");
        base::PerfAdd(base::PerfCounter::present_uploads);
        base::PerfAdd(base::PerfCounter::present_upload_ns, Clock::SteadyTimestampNs() - started);
    }

    void ShowFrameTexture() {
        DrawFrameTexture();
        if (!SDL_RenderPresent(renderer_)) throw SdlError("SDL_RenderPresent");
        ++present_count_;
    }

    void UpdateLayerTexture(const base::FrameLayer& layer) {
        auto& cached = layer_textures_[layer.producer];
        if (cached.texture && (cached.width != layer.width || cached.height != layer.height)) {
            SDL_DestroyTexture(cached.texture);
            cached = {};
        }
        if (!cached.texture) {
            cached.texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                               static_cast<int>(layer.width), static_cast<int>(layer.height));
            if (!cached.texture) throw SdlError("SDL_CreateTexture for a frame layer");
            cached.width = layer.width;
            cached.height = layer.height;
            if (!SDL_SetTextureScaleMode(cached.texture, SDL_SCALEMODE_NEAREST))
                throw SdlError("SDL_SetTextureScaleMode for a frame layer");
        } else if (!cached.picture.owner_before(layer.rgba8) && !layer.rgba8.owner_before(cached.picture)) {
            return;
        }
        cached.picture.reset();  // a failed upload leaves unknown contents
        UploadPixels(cached.texture, *layer.rgba8, layer.width);
        cached.picture = layer.rgba8;
    }

    void DrawLayer(const base::FrameLayer& layer, const base::LayeredFrame& frame) {
        auto* texture = layer_textures_.at(layer.producer).texture;
        const auto mode = layer.opaque && !layer.solid           ? ReplaceColor()
                          : layer.opaque && layer.alpha == 1     ? SDL_BLENDMODE_NONE
                          : layer.premultiplied && !layer.opaque ? SDL_BLENDMODE_BLEND_PREMULTIPLIED
                                                                 : SDL_BLENDMODE_BLEND;
        const float color = mode == SDL_BLENDMODE_BLEND_PREMULTIPLIED ? layer.alpha : 1.0F;
        if (!SDL_SetTextureBlendMode(texture, mode) || !SDL_SetTextureAlphaModFloat(texture, layer.alpha) ||
            !SDL_SetTextureColorModFloat(texture, color, color, color))
            throw SdlError("frame layer blending");
        const float scale_x = static_cast<float>(layer.width) / static_cast<float>(layer.frame.Width());
        const float scale_y = static_cast<float>(layer.height) / static_cast<float>(layer.frame.Height());
        for (const auto& region : layer.Regions(frame.Width(), frame.Height())) {
            const SDL_FRect source{static_cast<float>(region.left - layer.frame.left) * scale_x,
                                   static_cast<float>(region.top - layer.frame.top) * scale_y,
                                   static_cast<float>(region.Width()) * scale_x,
                                   static_cast<float>(region.Height()) * scale_y};
            const SDL_FRect target{static_cast<float>(region.left), static_cast<float>(region.top),
                                   static_cast<float>(region.Width()), static_cast<float>(region.Height())};
            if (!SDL_RenderTexture(renderer_, texture, &source, &target))
                throw SdlError("SDL_RenderTexture for a frame layer");
        }
    }

    void DrawFrameTexture() {
        int output_width{};
        int output_height{};
        if (!SDL_GetCurrentRenderOutputSize(renderer_, &output_width, &output_height)) {
            throw SdlError("SDL_GetCurrentRenderOutputSize");
        }
        if (output_width <= 0 || output_height <= 0) {
            throw std::runtime_error("SDL render output dimensions are invalid");
        }
        const auto layout = FitDisplayRect(texture_width_, texture_height_, static_cast<std::uint32_t>(output_width),
                                           static_cast<std::uint32_t>(output_height));
        const SDL_FRect destination{static_cast<float>(layout.x), static_cast<float>(layout.y),
                                    static_cast<float>(layout.width), static_cast<float>(layout.height)};
        if (!SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255)) {
            throw SdlError("SDL_SetRenderDrawColor");
        }
        if (!SDL_RenderClear(renderer_)) throw SdlError("SDL_RenderClear");
        if (!SDL_RenderTexture(renderer_, texture_, nullptr, &destination)) {
            throw SdlError("SDL_RenderTexture");
        }
        DrawOverlay(destination);
    }

    void DrawOverlay(const SDL_FRect& frame) {
        if (!overlay_ || overlay_->rgba8.empty()) return;
        const auto& area = overlay_->area;
        const auto width = overlay_->width != 0 ? overlay_->width : area.width;
        const auto height = overlay_->height != 0 ? overlay_->height : area.height;
        if (overlay_texture_ == nullptr) {
            if (overlay_->rgba8.size() != static_cast<std::size_t>(width) * height * 4)
                throw std::invalid_argument("frame overlay byte count does not match dimensions");
            overlay_texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC,
                                                 static_cast<int>(width), static_cast<int>(height));
            if (overlay_texture_ == nullptr) throw SdlError("SDL_CreateTexture for the frame overlay");
            if (!SDL_SetTextureBlendMode(overlay_texture_, SDL_BLENDMODE_BLEND_PREMULTIPLIED) ||
                // As dense as the frame: scaled exactly like it, as the GPU presenter does.
                !SDL_SetTextureScaleMode(overlay_texture_, width == area.width && height == area.height
                                                               ? SDL_SCALEMODE_PIXELART
                                                               : SDL_SCALEMODE_LINEAR) ||
                !SDL_UpdateTexture(overlay_texture_, nullptr, overlay_->rgba8.data(), static_cast<int>(width * 4))) {
                DestroyOverlayTexture();
                throw SdlError("frame overlay texture");
            }
        }
        const float scale_x = frame.w / static_cast<float>(texture_width_);
        const float scale_y = frame.h / static_cast<float>(texture_height_);
        const SDL_FRect destination{
            frame.x + static_cast<float>(area.x) * scale_x, frame.y + static_cast<float>(area.y) * scale_y,
            static_cast<float>(area.width) * scale_x, static_cast<float>(area.height) * scale_y};
        if (!SDL_RenderTexture(renderer_, overlay_texture_, nullptr, &destination))
            throw SdlError("SDL_RenderTexture for the frame overlay");
    }

    void DestroyOverlayTexture() noexcept {
        if (overlay_texture_ != nullptr) SDL_DestroyTexture(std::exchange(overlay_texture_, nullptr));
    }

    // The picture last presented, redrawn because a flip chain's back buffer is undefined after a present.
    // Null before the first frame, or when the renderer cannot supply it: the handoff only loses its cover then.
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> CaptureShownFrame() {
        std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> picture{nullptr, SDL_DestroySurface};
        if (!renderer_ || !texture_ || render_device_reset_.load(std::memory_order_relaxed)) return picture;
        try {
            DrawFrameTexture();
        } catch (const std::runtime_error&) {
            return picture;
        }
        picture.reset(SDL_RenderReadPixels(renderer_, nullptr));
        if (picture) picture.reset(SDL_ConvertSurface(picture.get(), SDL_PIXELFORMAT_XRGB8888));
        return picture;
    }

    // The dialog needs a free, visible cursor; a game that keeps running gets its own cursor state back.
    bool ShowMacCloseDialog(const CloseConfirmation& text) {
        const bool relative = SDL_GetWindowRelativeMouseMode(window_);
        const bool cursor = SDL_CursorVisible();
        if (relative) SDL_SetWindowRelativeMouseMode(window_, false);
        if (!cursor) SDL_ShowCursor();
        ResetKeys();
        const bool confirmed = macos::ShowCloseDialog(
            SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr),
            text);
        if (!cursor) SDL_HideCursor();
        if (relative) SDL_SetWindowRelativeMouseMode(window_, true);
        return confirmed;
    }

    // The soft keyboard would cover the dialog's buttons.
    bool ShowIosCloseDialog(const CloseConfirmation& text) {
        const bool typing = SDL_TextInputActive(window_);
        if (typing) SDL_StopTextInput(window_);
        ResetKeys();
        const bool confirmed = ios::ShowCloseDialog(window_, text);
        if (typing && !confirmed) SDL_StartTextInput(window_);
        return confirmed;
    }

    // The game's task sits beside the launcher's: a third answer switches to the launcher, game still running.
    bool ShowAndroidCloseDialog(const CloseConfirmation& text) {
        ResetKeys();
        const auto answer = android::ShowCloseDialog(text);
        if (answer == android::CloseAnswer::library) android::ShowLauncherTask();
        return answer == android::CloseAnswer::confirm;
    }

    void ResetKeys() {
        SDL_ResetKeyboard();
        modifiers_ = 0;
    }

    // SDL message box for video drivers without a dialog of their own. Enter and Escape keep the game running, so
    // keys still pressed in play cannot close it.
    bool ShowSdlCloseConfirmation(const CloseConfirmation& text) {
        constexpr int kCancel = 0;
        constexpr int kConfirm = 1;
        const std::string title{text.title};
        const std::string message{text.message};
        const std::string confirm{text.confirm_label};
        const std::string cancel{text.cancel_label};
        const std::array<SDL_MessageBoxButtonData, 2> buttons{{
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCancel,
             cancel.c_str()},
            {0, kConfirm, confirm.c_str()},
        }};
        const SDL_MessageBoxData dialog{
            .flags = SDL_MESSAGEBOX_WARNING,
            .window = window_,
            .title = title.c_str(),
            .message = message.c_str(),
            .numbuttons = static_cast<int>(buttons.size()),
            .buttons = buttons.data(),
            .colorScheme = nullptr,
        };
        int clicked = kCancel;
        if (!SDL_ShowMessageBox(&dialog, &clicked)) throw SdlError("SDL_ShowMessageBox");
        return clicked == kConfirm;
    }

    // Desktop only: a phone window is fullscreen.
    std::pair<WindowGeometry, WindowBorders> DesktopBounds() const {
        SDL_Rect usable{};
        const auto display = SDL_GetDisplayForWindow(window_);
        if (display == 0) throw SdlError("SDL_GetDisplayForWindow");
        if (!SDL_GetDisplayUsableBounds(display, &usable)) throw SdlError("SDL_GetDisplayUsableBounds");
        WindowBorders borders;
        // SDL's Cocoa backend reports no decorations: ask AppKit. Others that cannot (dummy/Wayland) count zero.
        if constexpr (kMacHost) {
            if (const char* driver = SDL_GetCurrentVideoDriver();
                driver != nullptr && std::string_view{driver} == "cocoa")
                borders = macos::GameWindowBorders(SDL_GetPointerProperty(
                    SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr));
        } else if (!SDL_GetWindowBordersSize(window_, &borders.top, &borders.left, &borders.bottom, &borders.right)) {
            borders = {};
        }
        return {{usable.x, usable.y, usable.w, usable.h}, borders};
    }

    void FitWindowToDesktop(const WindowOptions& options) {
        const auto [work, borders] = DesktopBounds();
        WindowGeometry client{.width = static_cast<int>(options.width), .height = static_cast<int>(options.height)};
        if (!SDL_GetWindowPosition(window_, &client.x, &client.y)) throw SdlError("SDL_GetWindowPosition");
        const auto target = hal::FitWindowToDesktop(client, work, borders);
        if ((target.width != client.width || target.height != client.height) &&
            !SDL_SetWindowSize(window_, target.width, target.height))
            throw SdlError("SDL_SetWindowSize");
        // Wayland compositors place toplevels, including after an orientation change.
        if (BackendName() != "wayland" && (client.x != target.x || client.y != target.y) &&
            !SDL_SetWindowPosition(window_, target.x, target.y))
            throw SdlError("SDL_SetWindowPosition");
        requested_size_ = WindowSize{client.width, client.height};
        // Best effort: an unsynced size reads as user-sized and rotation keeps the fitted scale.
        static_cast<void>(SDL_SyncWindow(window_));
        RecordAppliedSize();
    }

    // The window manager may still adjust the frame when it first shows; that is not a user resize.
    void ShowDesktopWindow() {
        if (!SDL_ShowWindow(window_)) throw SdlError("SDL_ShowWindow");
        static_cast<void>(SDL_SyncWindow(window_));
        RecordAppliedSize();
    }

    // The client size OGPlay last gave the window; a different size later means the user resized it.
    void RecordAppliedSize() {
        if (!SDL_GetWindowSize(window_, &applied_size_.width, &applied_size_.height))
            throw SdlError("SDL_GetWindowSize");
    }

    // Null off Windows and on the dummy and offscreen backends, which have no native window.
    [[nodiscard]] void* Win32Handle() const noexcept {
        return SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    }

    static bool SDLCALL WatchLifecycle(void* userdata, SDL_Event* event) noexcept {
        auto& self = *static_cast<SdlWindowInput*>(userdata);
        const auto type = event->type;
        // A reset renderer (Android Vulkan recreates its device on restore) has freed every
        // texture's backing; the owner thread rebuilds the frame texture before its next upload.
        if (type == SDL_EVENT_RENDER_DEVICE_RESET || type == SDL_EVENT_RENDER_DEVICE_LOST) {
            self.render_device_reset_.store(true, std::memory_order_relaxed);
            return true;
        }
        if (type != SDL_EVENT_WILL_ENTER_BACKGROUND && type != SDL_EVENT_DID_ENTER_BACKGROUND &&
            type != SDL_EVENT_DID_ENTER_FOREGROUND && type != SDL_EVENT_TERMINATING)
            return true;
        // No SDL calls, allocation, guest calls or thread-completion waits
        // here: SDL invokes watches while holding its event-watch lock.
        std::scoped_lock lock(self.lifecycle_mutex_);
        if (self.terminating_) return true;
        if constexpr (kIosHost) {
            if (type == SDL_EVENT_TERMINATING || (type != SDL_EVENT_DID_ENTER_FOREGROUND && !self.background_)) {
                self.native_window_->BeginInvalidation();
                self.ios_published_ = false;
            }
        }
        InputEventType normalized;
        if (type == SDL_EVENT_TERMINATING) {
            self.terminating_ = true;
            normalized = InputEventType::quit;
        } else {
            const bool background = type != SDL_EVENT_DID_ENTER_FOREGROUND;
            if (background == self.background_) return true;
            self.background_ = background;
            normalized = background ? InputEventType::app_background : InputEventType::app_foreground;
        }
        if (self.lifecycle_count_ == self.lifecycle_events_.size()) {
            self.lifecycle_overflow_ = true;
        } else {
            self.lifecycle_events_[self.lifecycle_count_++] = {.type = normalized,
                                                               .timestamp_ns = event->common.timestamp};
        }
        return true;
    }

    void DestroyFrameTexture() noexcept {
        if (texture_ != nullptr) {
            SDL_DestroyTexture(texture_);
            texture_ = nullptr;
        }
        DestroyOverlayTexture();  // they share the renderer
        for (auto& [_, layer] : layer_textures_)
            SDL_DestroyTexture(layer.texture);
        layer_textures_.clear();
        texture_width_ = 0;
        texture_height_ = 0;
    }

    // Uploaded whole, or the target its layers are blended into.
    void EnsureFrameTexture(const std::uint32_t width, const std::uint32_t height, const SDL_TextureAccess access) {
        if (render_device_reset_.exchange(false, std::memory_order_relaxed)) DestroyFrameTexture();
        if (texture_ != nullptr && texture_width_ == width && texture_height_ == height && texture_access_ == access) {
            return;
        }
        DestroyFrameTexture();
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, access, static_cast<int>(width),
                                     static_cast<int>(height));
        if (texture_ == nullptr) throw SdlError("SDL_CreateTexture");
        if (!SDL_SetTextureBlendMode(texture_, SDL_BLENDMODE_NONE)) {
            DestroyFrameTexture();
            throw SdlError("SDL_SetTextureBlendMode");
        }
        // Sharp pixels with blended edges, like the GPU presenter. SDL falls back to nearest where its renderer
        // lacks the shader functions (OpenGL ES 2).
        if (!SDL_SetTextureScaleMode(texture_, SDL_SCALEMODE_PIXELART)) {
            DestroyFrameTexture();
            throw SdlError("SDL_SetTextureScaleMode");
        }
        texture_width_ = width;
        texture_height_ = height;
        texture_access_ = access;
    }

    [[nodiscard]] bool IsOwnedWindow(const SDL_WindowID id) const noexcept {
        return id == 0 || id == SDL_GetWindowID(window_);
    }

    void AppendEvent(const SDL_Event& event, std::vector<InputEvent>& result) {
        switch (event.type) {
        case SDL_EVENT_QUIT:
            result.push_back({.type = InputEventType::quit, .timestamp_ns = event.quit.timestamp});
            break;
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            if (IsOwnedWindow(event.window.windowID)) {
                result.push_back({.type = InputEventType::close_requested,
                                  .timestamp_ns = event.window.timestamp,
                                  .window_id = event.window.windowID});
            }
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            if (IsOwnedWindow(event.window.windowID)) modifiers_ = 0;
            [[fallthrough]];
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
            if (IsOwnedWindow(event.window.windowID))
                result.push_back({.type = InputEventType::input_reset,
                                  .timestamp_ns = event.window.timestamp,
                                  .window_id = event.window.windowID});
            break;
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_FOREGROUND:
        case SDL_EVENT_TERMINATING: break;  // Delivered by the durable lifecycle watch above.
        case SDL_EVENT_MOUSE_REMOVED:
        case SDL_EVENT_KEYBOARD_REMOVED:
            if (event.type == SDL_EVENT_KEYBOARD_REMOVED) modifiers_ = 0;
            result.push_back({.type = InputEventType::input_reset, .timestamp_ns = event.common.timestamp});
            break;
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            if (IsOwnedWindow(event.tfinger.windowID) && event.tfinger.touchID != SDL_MOUSE_TOUCHID) {
                const auto state = State();
                result.push_back({
                    .type = event.type == SDL_EVENT_FINGER_DOWN       ? InputEventType::touch_down
                            : event.type == SDL_EVENT_FINGER_UP       ? InputEventType::touch_up
                            : event.type == SDL_EVENT_FINGER_CANCELED ? InputEventType::touch_cancel
                                                                      : InputEventType::touch_motion,
                    .timestamp_ns = event.tfinger.timestamp,
                    .window_id = event.tfinger.windowID,
                    .x = event.tfinger.x * static_cast<float>(state.width),
                    .y = event.tfinger.y * static_cast<float>(state.height),
                    .key_modifiers = modifiers_,
                    .touch_device_id = event.tfinger.touchID,
                    .contact_id = event.tfinger.fingerID,
                    .pressure = event.tfinger.pressure,
                });
            }
            break;
        case SDL_EVENT_TEXT_INPUT:
            if (IsOwnedWindow(event.text.windowID) && event.text.text)
                result.push_back({.type = InputEventType::text_input,
                                  .timestamp_ns = event.text.timestamp,
                                  .window_id = event.text.windowID,
                                  .text = event.text.text});
            break;
        case SDL_EVENT_TEXT_EDITING:
            if (IsOwnedWindow(event.edit.windowID) && event.edit.text)
                result.push_back({.type = InputEventType::text_editing,
                                  .timestamp_ns = event.edit.timestamp,
                                  .window_id = event.edit.windowID,
                                  .text = event.edit.text});
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            if constexpr (kAndroidHost) {
                // The system back key or gesture asks to leave the game, as closing the window does on the desktop.
                if (event.key.scancode == SDL_SCANCODE_AC_BACK) {
                    if (event.key.down && !event.key.repeat && IsOwnedWindow(event.key.windowID))
                        result.push_back({.type = InputEventType::close_requested,
                                          .timestamp_ns = event.key.timestamp,
                                          .window_id = event.key.windowID});
                    break;
                }
            }
            if (IsOwnedWindow(event.key.windowID)) {
                modifiers_ = NormalizeKeyModifiers(event.key.mod);
                result.push_back({
                    .type = InputEventType::key,
                    .timestamp_ns = event.key.timestamp,
                    .window_id = event.key.windowID,
                    .device_id = event.key.which,
                    .code = static_cast<std::int32_t>(event.key.scancode),
                    .pressed = event.key.down,
                    .repeat = event.key.repeat,
                    .key_symbol =
                        static_cast<std::int32_t>(SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, true)),
                    .key_modifiers = modifiers_,
                });
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (IsOwnedWindow(event.motion.windowID) && event.motion.which != SDL_TOUCH_MOUSEID) {
                result.push_back({
                    .type = InputEventType::pointer_motion,
                    .timestamp_ns = event.motion.timestamp,
                    .window_id = event.motion.windowID,
                    .device_id = event.motion.which,
                    .x = event.motion.x,
                    .y = event.motion.y,
                    .delta_x = event.motion.xrel,
                    .delta_y = event.motion.yrel,
                    .key_modifiers = modifiers_,
                });
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (IsOwnedWindow(event.button.windowID) && event.button.which != SDL_TOUCH_MOUSEID) {
                result.push_back({
                    .type = InputEventType::pointer_button,
                    .timestamp_ns = event.button.timestamp,
                    .window_id = event.button.windowID,
                    .device_id = event.button.which,
                    .code = static_cast<std::int32_t>(MapPointerButton(event.button.button)),
                    .x = event.button.x,
                    .y = event.button.y,
                    .pressed = event.button.down,
                    .key_modifiers = modifiers_,
                });
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            if (IsOwnedWindow(event.wheel.windowID) && event.wheel.which != SDL_TOUCH_MOUSEID) {
                result.push_back({
                    .type = InputEventType::pointer_wheel,
                    .timestamp_ns = event.wheel.timestamp,
                    .window_id = event.wheel.windowID,
                    .device_id = event.wheel.which,
                    .x = event.wheel.mouse_x,
                    .y = event.wheel.mouse_y,
                    .delta_x = event.wheel.x,
                    .delta_y = event.wheel.y,
                    .key_modifiers = modifiers_,
                });
            }
            break;
        case SDL_EVENT_PINCH_BEGIN:
        case SDL_EVENT_PINCH_UPDATE:
        case SDL_EVENT_PINCH_END:
            // Cocoa reports trackpad pinches without a window or position: a gesture starts
            // here only while the cursor is over this window, and uses the cursor point.
            if (event.type == SDL_EVENT_PINCH_BEGIN) {
                if (SDL_GetMouseFocus() != window_) break;
                float x = 0;
                float y = 0;
                static_cast<void>(SDL_GetMouseState(&x, &y));
                result.push_back({.type = InputEventType::pinch_begin,
                                  .timestamp_ns = event.pinch.timestamp,
                                  .window_id = SDL_GetWindowID(window_),
                                  .x = x,
                                  .y = y,
                                  .key_modifiers = modifiers_});
            } else if (IsOwnedWindow(event.pinch.windowID)) {
                result.push_back({.type = event.type == SDL_EVENT_PINCH_UPDATE ? InputEventType::pinch_update
                                                                               : InputEventType::pinch_end,
                                  .timestamp_ns = event.pinch.timestamp,
                                  .window_id = SDL_GetWindowID(window_),
                                  .key_modifiers = modifiers_,
                                  .scale = event.type == SDL_EVENT_PINCH_UPDATE ? event.pinch.scale : 1.0F});
            }
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            result.push_back({
                .type = InputEventType::gamepad_axis,
                .timestamp_ns = event.gaxis.timestamp,
                .device_id = event.gaxis.which,
                .code = event.gaxis.axis,
                .value = event.gaxis.value,
            });
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            result.push_back({
                .type = InputEventType::gamepad_button,
                .timestamp_ns = event.gbutton.timestamp,
                .device_id = event.gbutton.which,
                .code = event.gbutton.button,
                .pressed = event.gbutton.down,
            });
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
        case SDL_EVENT_GAMEPAD_REMOVED:
            if constexpr (kIosHost) {
                const auto id = event.gdevice.which;
                if (event.type == SDL_EVENT_GAMEPAD_REMOVED) {
                    gamepads_.erase(id);
                } else if (!gamepads_.contains(id)) {
                    if (auto* pad = SDL_OpenGamepad(id))
                        gamepads_.emplace(id, Gamepad(pad, SDL_CloseGamepad));
                    else
                        return;  // The device may have disconnected before the queue drained.
                }
            }
            result.push_back({
                .type = event.type == SDL_EVENT_GAMEPAD_ADDED ? InputEventType::gamepad_added
                                                              : InputEventType::gamepad_removed,
                .timestamp_ns = event.gdevice.timestamp,
                .device_id = event.gdevice.which,
            });
            break;
        default: break;
        }
    }

    using Gamepad = std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)>;
    std::map<SDL_JoystickID, Gamepad> gamepads_;
    ios::CloseSwipe ios_close_swipe_;
    SDL_MetalView ios_view_{};
    std::atomic<bool> ios_published_{};
    SDL_Window* window_{};
    mutable std::mutex lifecycle_mutex_;
    std::array<InputEvent, 64> lifecycle_events_{};
    std::size_t lifecycle_count_{};
    bool background_{}, terminating_{}, lifecycle_overflow_{};
    bool opened_hidden_{};
    std::shared_ptr<NativeWindow> native_window_{std::make_shared<NativeWindow>()};
    std::shared_ptr<macos::GameWindowTarget> metal_target_;
    std::shared_ptr<windows::GameWindowTarget> hwnd_target_;
#if defined(__linux__) && !defined(__ANDROID__)
    void* linux_window_{};
    int linux_width_{}, linux_height_{};
    std::uint64_t linux_generation_{};
#endif
    SDL_Renderer* renderer_{};
#ifdef _WIN32
    std::shared_ptr<windows::WindowIcons> win32_icons_{std::make_shared<windows::WindowIcons>()};
#endif
    SDL_Texture* texture_{};
    SDL_TextureAccess texture_access_{};
    std::map<std::uint64_t, LayerTexture> layer_textures_;  // by producer; exist only beside texture_
    SDL_Texture* overlay_texture_{};  // the picture of overlay_, made on the next present
    std::shared_ptr<const FrameOverlay> overlay_;
    std::atomic<bool> render_device_reset_{};
    std::uint32_t texture_width_{};
    std::uint32_t texture_height_{};
    bool initialized_{};
    std::uint64_t present_count_{};
    std::uint32_t modifiers_{};
    // Desktop: the unfitted client size of the current shape while the user has not resized the window.
    std::optional<WindowSize> requested_size_;
    WindowSize applied_size_;
};

}  // namespace

void OpenUrlInBrowser(const std::string_view url) {
    if (!url.starts_with("http://") && !url.starts_with("https://"))
        throw std::invalid_argument("only http(s) URLs open in the browser");
    const std::string text(url);
    if (!SDL_OpenURL(text.c_str())) throw std::runtime_error(std::string("SDL_OpenURL failed: ") + SDL_GetError());
}

bool WindowInput::SupportsFullscreenToggle() noexcept {
    return !kAndroidHost && !kIosHost;
}

std::unique_ptr<WindowInput> CreateSdlWindowInput(const VideoBackend backend) {
    return std::make_unique<SdlWindowInput>(backend);
}

}  // namespace ogplay::hal
