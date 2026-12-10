#include "ogplay/hal/window_input.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/hal/clock.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#if OGPLAY_HAS_SDL3
#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include <jni.h>
#endif

#ifdef _WIN32
#include "windows/game_window.h"
#include "windows/window_icon.h"
#endif
#endif

namespace ogplay::hal {
// Android reads it from the environment the Java shell publishes (hal/android): the launcher process has
// no SDLActivity, and SDL's locale query needs one.
#if !defined(__ANDROID__)
std::string HostPreferredLocale() {
#if OGPLAY_HAS_SDL3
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
#else
    return {};
#endif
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

#if OGPLAY_HAS_SDL3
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
#ifdef __ANDROID__
        // The frontend must consume background events before pausing the guest and closing
        // demand-driven sensors. SDL's default blocks inside PollEvent until resume instead.
        if (!SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0"))
            throw SdlError("SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE)");
        // ANGLE's Vulkan display stores its current context in bionic TLS_SLOT_OPENGL, where
        // Mali's native GLES driver keeps its own; SDL's GLES2 renderer on the same thread then
        // draws nothing. The Vulkan renderer shares no GL thread state with ANGLE.
        if (!SDL_SetHint(SDL_HINT_RENDER_DRIVER, "vulkan")) throw SdlError("SDL_SetHint(SDL_HINT_RENDER_DRIVER)");
#endif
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

        // Size and position the decorated window before its first visible frame.
        SDL_WindowFlags flags = options.hidden ? SDL_WINDOW_HIDDEN : 0;
#ifndef __ANDROID__
        flags |= SDL_WINDOW_HIDDEN;
#endif
        if (options.resizable) flags |= SDL_WINDOW_RESIZABLE;
#ifdef __ANDROID__
        // A phone window always covers the display; fullscreen also hides the system bars
        // (SDL keeps them hidden with sticky immersive mode).
        flags |= SDL_WINDOW_FULLSCREEN;
#endif
        window_ = SDL_CreateWindow(options.title.c_str(), static_cast<int>(options.width),
                                   static_cast<int>(options.height), flags);
        if (window_ == nullptr) throw SdlError("SDL_CreateWindow");
        try {
#ifdef _WIN32
            windows::ApplyGameWindowChrome(Win32Handle());
#endif
            FitWindowToDesktop(options);
            renderer_ = SDL_CreateRenderer(window_, nullptr);
            if (renderer_ == nullptr) throw SdlError("SDL_CreateRenderer");
#ifndef __ANDROID__
            if (!options.hidden && !SDL_ShowWindow(window_)) throw SdlError("SDL_ShowWindow");
#endif
        } catch (...) {
            Close();
            throw;
        }
        present_count_ = 0;
        modifiers_ = NormalizeKeyModifiers(SDL_GetModState());
    }

    void Close() noexcept override {
        if (window_ == nullptr) return;
        DestroyFrameTexture();
        SDL_DestroyRenderer(renderer_);
        renderer_ = nullptr;
        SDL_DestroyWindow(window_);
        window_ = nullptr;
#ifdef _WIN32
        win32_icons_.Release();  // after the window: it may draw them until destroyed
#endif
    }

    void Show() override {
        if (window_ == nullptr) throw std::logic_error("show requires an open window");
        if (!SDL_ShowWindow(window_)) throw SdlError("SDL_ShowWindow");
    }

    bool Hide() noexcept override { return window_ != nullptr && SDL_HideWindow(window_); }

    bool SetRelativePointer(const bool enabled) override {
        if (window_ == nullptr) throw std::logic_error("relative pointer requires an open window");
        return SDL_SetWindowRelativeMouseMode(window_, enabled);
    }

    bool SetTextInput(bool enabled) override {
        if (window_ == nullptr) throw std::logic_error("text input requires an open window");
        return enabled ? SDL_StartTextInput(window_) : SDL_StopTextInput(window_);
    }

    bool SetOrientation(WindowOrientation orientation) override {
        const char* directions = "";
        switch (orientation) {
        case WindowOrientation::automatic: break;
        case WindowOrientation::portrait: directions = "Portrait PortraitUpsideDown"; break;
        case WindowOrientation::landscape: directions = "LandscapeLeft LandscapeRight"; break;
        }
        return SDL_SetHint(SDL_HINT_ORIENTATIONS, directions);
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
        win32_icons_.Apply(Win32Handle(), sizes);
#endif
    }

    bool ConfirmClose(const CloseConfirmation& text) override {
        if (window_ == nullptr) throw std::logic_error("close confirmation requires an open window");
#ifdef _WIN32
        return windows::ShowCloseConfirmation(Win32Handle(), text);
#else
        const std::string title{text.title};
#ifdef __ANDROID__
        const std::string message{text.library_message.empty() ? text.message : text.library_message};
#else
        const std::string message{text.message};
#endif
        const std::string confirm{text.confirm_label};
        const std::string cancel{text.cancel_label};
        constexpr int kCancel = 0;
        constexpr int kConfirm = 1;
        // Enter keeps the game running, so keys still being pressed in play cannot close it.
#ifdef __ANDROID__
        constexpr int kLibrary = 2;
        const std::string library{text.library_label};
        // The game's task sits beside the launcher's: the third choice switches to the launcher, game still running.
        const std::array<SDL_MessageBoxButtonData, 3> buttons{
            { {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCancel,
               cancel.c_str()},
              {0, kConfirm, confirm.c_str()},
              {0, kLibrary, library.c_str()},
            }};
#else
        const std::array<SDL_MessageBoxButtonData, 2> buttons{{
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCancel,
             cancel.c_str()},
            {0, kConfirm, confirm.c_str()},
        }};
#endif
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
#ifdef __ANDROID__
        if (clicked == kLibrary) ShowLauncher();
#endif
        return clicked == kConfirm;
#endif
    }

#ifdef __ANDROID__
    // GameActivity.showLibrary: the launcher's task comes forward as from its home screen icon. Best effort: the
    // choice already kept the game running, so a failure leaves the player in the game rather than closing it.
    static void ShowLauncher() noexcept {
        auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (env == nullptr || activity == nullptr) return;
        const jclass type = env->GetObjectClass(activity);
        if (const jmethodID show = env->GetMethodID(type, "showLibrary", "()V")) env->CallVoidMethod(activity, show);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(type);
        env->DeleteLocalRef(activity);
    }
#endif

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

    void PumpEvents() override {
        if (window_ == nullptr) throw std::logic_error("event pumping requires an open window");
        SDL_PumpEvents();
    }

    std::vector<InputEvent> PollEvents() override {
        if (window_ == nullptr) throw std::logic_error("event polling requires an open window");
        std::vector<InputEvent> result;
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
        return result;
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

        EnsureFrameTexture(width, height);
        const auto upload_start = Clock::SteadyTimestampNs();
        if (!SDL_UpdateTexture(texture_, nullptr, pixels.data(), static_cast<int>(row_bytes))) {
            throw SdlError("SDL_UpdateTexture");
        }
        base::PerfAdd(base::PerfCounter::present_uploads);
        base::PerfAdd(base::PerfCounter::present_upload_ns, Clock::SteadyTimestampNs() - upload_start);
        int output_width{};
        int output_height{};
        if (!SDL_GetCurrentRenderOutputSize(renderer_, &output_width, &output_height)) {
            throw SdlError("SDL_GetCurrentRenderOutputSize");
        }
        if (output_width <= 0 || output_height <= 0) {
            throw std::runtime_error("SDL render output dimensions are invalid");
        }
        const auto layout = FitDisplayRect(width, height, static_cast<std::uint32_t>(output_width),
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
        if (!SDL_RenderPresent(renderer_)) throw SdlError("SDL_RenderPresent");
        ++present_count_;
    }

private:
    void FitWindowToDesktop(const WindowOptions& options) {
#ifndef __ANDROID__
        SDL_Rect usable{};
        const auto display = SDL_GetDisplayForWindow(window_);
        if (display == 0 || !SDL_GetDisplayUsableBounds(display, &usable) || usable.w <= 0 || usable.h <= 0) return;
        int top{}, left{}, bottom{}, right{};
        if (!SDL_GetWindowBordersSize(window_, &top, &left, &bottom, &right)) top = left = bottom = right = 0;
        const int available_width = std::max(1, usable.w - left - right);
        const int available_height = std::max(1, usable.h - top - bottom);
        int width = static_cast<int>(options.width), height = static_cast<int>(options.height);
        const bool oversized = width > available_width || height > available_height;
        if (oversized) {
            const auto fitted =
                FitDisplayRect(options.width, options.height, static_cast<std::uint32_t>(available_width),
                               static_cast<std::uint32_t>(available_height));
            width = static_cast<int>(fitted.width);
            height = static_cast<int>(fitted.height);
            if (!SDL_SetWindowSize(window_, width, height)) throw SdlError("SDL_SetWindowSize");
        }
        int x{}, y{};
        if (!SDL_GetWindowPosition(window_, &x, &y)) throw SdlError("SDL_GetWindowPosition");
        const int minimum_x = usable.x + left, minimum_y = usable.y + top;
        const int target_x = oversized ? minimum_x + (available_width - width) / 2
                                       : std::clamp(x, minimum_x, minimum_x + available_width - width);
        const int target_y = oversized ? minimum_y + (available_height - height) / 2
                                       : std::clamp(y, minimum_y, minimum_y + available_height - height);
        if ((x != target_x || y != target_y) && !SDL_SetWindowPosition(window_, target_x, target_y))
            throw SdlError("SDL_SetWindowPosition");
#else
        static_cast<void>(options);
#endif
    }

#ifdef _WIN32
    // Null on the dummy and offscreen backends, which have no native window.
    [[nodiscard]] void* Win32Handle() const noexcept {
        return SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    }
#endif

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
        texture_width_ = 0;
        texture_height_ = 0;
    }

    void EnsureFrameTexture(const std::uint32_t width, const std::uint32_t height) {
        if (render_device_reset_.exchange(false, std::memory_order_relaxed)) DestroyFrameTexture();
        if (texture_ != nullptr && texture_width_ == width && texture_height_ == height) {
            return;
        }
        DestroyFrameTexture();
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                     static_cast<int>(width), static_cast<int>(height));
        if (texture_ == nullptr) throw SdlError("SDL_CreateTexture");
        if (!SDL_SetTextureBlendMode(texture_, SDL_BLENDMODE_NONE)) {
            DestroyFrameTexture();
            throw SdlError("SDL_SetTextureBlendMode");
        }
        if (!SDL_SetTextureScaleMode(texture_, SDL_SCALEMODE_NEAREST)) {
            DestroyFrameTexture();
            throw SdlError("SDL_SetTextureScaleMode");
        }
        texture_width_ = width;
        texture_height_ = height;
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
#ifdef __ANDROID__
            // The system back key or gesture asks to leave the game, as closing the window does on the desktop.
            if (event.key.scancode == SDL_SCANCODE_AC_BACK) {
                if (event.key.down && !event.key.repeat && IsOwnedWindow(event.key.windowID))
                    result.push_back({.type = InputEventType::close_requested,
                                      .timestamp_ns = event.key.timestamp,
                                      .window_id = event.key.windowID});
                break;
            }
#endif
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

    SDL_Window* window_{};
    std::mutex lifecycle_mutex_;
    std::array<InputEvent, 64> lifecycle_events_{};
    std::size_t lifecycle_count_{};
    bool background_{}, terminating_{}, lifecycle_overflow_{};
    SDL_Renderer* renderer_{};
#ifdef _WIN32
    windows::WindowIcons win32_icons_;
#endif
    SDL_Texture* texture_{};
    std::atomic<bool> render_device_reset_{};
    std::uint32_t texture_width_{};
    std::uint32_t texture_height_{};
    bool initialized_{};
    std::uint64_t present_count_{};
    std::uint32_t modifiers_{};
};

}  // namespace
#endif

void OpenUrlInBrowser(const std::string_view url) {
    if (!url.starts_with("http://") && !url.starts_with("https://"))
        throw std::invalid_argument("only http(s) URLs open in the browser");
    const std::string text(url);
    if (!SDL_OpenURL(text.c_str())) throw std::runtime_error(std::string("SDL_OpenURL failed: ") + SDL_GetError());
}

std::unique_ptr<WindowInput> CreateSdlWindowInput(const VideoBackend backend) {
#if OGPLAY_HAS_SDL3
    return std::make_unique<SdlWindowInput>(backend);
#else
    static_cast<void>(backend);
    throw std::runtime_error("SDL3 support is disabled in this build");
#endif
}

}  // namespace ogplay::hal
