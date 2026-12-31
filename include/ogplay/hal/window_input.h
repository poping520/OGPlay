#pragma once
#include "ogplay/base/layered_frame.h"
#include "ogplay/hal/gpu_adapter.h"
#include "ogplay/hal/native_window.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ogplay::hal {

enum class VideoBackend : std::uint8_t { automatic, dummy, offscreen };

enum class InputEventType : std::uint8_t {
    // The host asks the process to end (termination signal, application quit): not refusable.
    quit,
    // The user asked to close the window; the owner decides whether to stop.
    close_requested,
    key,
    pointer_motion,
    pointer_button,
    gamepad_axis,
    gamepad_button,
    gamepad_added,
    gamepad_removed,
    touch_down,
    touch_motion,
    touch_up,
    touch_cancel,
    input_reset,
    app_background,
    app_foreground,
    // Mouse wheel or trackpad scroll at window point (x, y). delta_x/delta_y are in notches as
    // the host reports them (natural-scrolling inversion already applied); +delta_y scrolls up.
    pointer_wheel,
    // Trackpad pinch gesture. begin carries the cursor's window point (x, y) and is reported only
    // while the cursor is over the window; update carries the span ratio since the previous
    // update in scale (> 1 spreads, zoom in); end closes the gesture.
    pinch_begin,
    pinch_update,
    pinch_end,
    text_input,
    text_editing,
};

enum class WindowOrientation { automatic, portrait, landscape };

// Desktop screen coordinates describe the client area; decorations are outside it.
struct WindowGeometry {
    std::int32_t x{}, y{}, width{}, height{};
    bool operator==(const WindowGeometry&) const = default;
};

struct WindowBorders {
    std::int32_t top{}, left{}, bottom{}, right{};
};

[[nodiscard]] WindowGeometry FitWindowToDesktop(WindowGeometry client, WindowGeometry work_area, WindowBorders borders);

struct WindowSize {
    std::int32_t width{}, height{};
    bool operator==(const WindowSize&) const = default;
};

// requested: the unfitted client size the window was asked for in its current shape, given while the user has not
// resized it since. Rotation then exchanges that size instead of one the work area shrank, so a portrait window
// shrunk to fit the desktop turns into the same landscape window a landscape launch would open.
[[nodiscard]] WindowGeometry OrientWindowToDesktop(WindowGeometry client, WindowOrientation orientation,
                                                   WindowGeometry work_area, WindowBorders borders,
                                                   bool fullscreen = false, bool maximized = false,
                                                   std::optional<WindowSize> requested = std::nullopt);

enum class PointerButton : std::int32_t {
    unknown = -1,
    primary = 0,
    middle = 1,
    secondary = 2,
    auxiliary_1 = 3,
    auxiliary_2 = 4,
};

enum class KeyModifier : std::uint32_t {
    none = 0,
    left_shift = 1U << 0U,
    right_shift = 1U << 1U,
    left_control = 1U << 2U,
    right_control = 1U << 3U,
    left_alt = 1U << 4U,
    right_alt = 1U << 5U,
    left_meta = 1U << 6U,
    right_meta = 1U << 7U,
    caps_lock = 1U << 8U,
    num_lock = 1U << 9U,
};

struct WindowOptions {
    std::string title{"OGPlay"};
    // Requested host client size. Desktop windows may shrink proportionally to fit the usable display,
    // including decorations; the producer's frame resolution is independent of this size.
    std::uint32_t width{1280};
    std::uint32_t height{720};
    bool hidden{};
    bool resizable{true};
};

struct WindowState {
    bool open{};
    std::uint32_t id{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t present_count{};
    // The host keeps the display awake while this window is open.
    bool display_sleep_inhibited{};
};

struct DisplayRect final {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};

    bool operator==(const DisplayRect&) const = default;
};

[[nodiscard]] DisplayRect FitDisplayRect(std::uint32_t source_width, std::uint32_t source_height,
                                         std::uint32_t target_width, std::uint32_t target_height);

// A picture over the presented frame. `area` is in frame pixels; the picture itself may be denser, up to one pixel per
// output pixel.
struct FrameOverlay final {
    DisplayRect area;
    std::vector<std::uint8_t> rgba8;  // top-left, premultiplied, transparent background
    std::uint64_t generation{};
    std::uint32_t width{}, height{};  // of the picture; zero: as large as `area`
};

struct MappedDisplayPoint final {
    float x{};
    float y{};
    bool inside{};
};

[[nodiscard]] MappedDisplayPoint MapDisplayPoint(float target_x, float target_y, std::uint32_t source_width,
                                                 std::uint32_t source_height, std::uint32_t target_width,
                                                 std::uint32_t target_height);

class FrameRateSampler final {
public:
    FrameRateSampler(std::uint64_t ticks_per_second, std::uint64_t update_interval_ticks);
    [[nodiscard]] std::optional<double> Observe(std::uint64_t presented_frames, std::uint64_t ticks);

private:
    std::uint64_t ticks_per_second_{};
    std::uint64_t update_interval_ticks_{};
    std::uint64_t previous_frames_{};
    std::uint64_t previous_ticks_{};
    bool initialized_{};
};

struct InputEvent {
    InputEventType type{InputEventType::quit};
    std::uint64_t timestamp_ns{};
    std::uint32_t window_id{};
    std::uint32_t device_id{};
    std::int32_t code{};
    std::int32_t value{};
    float x{};
    float y{};
    float delta_x{};
    float delta_y{};
    bool pressed{};
    bool repeat{};
    std::int32_t key_symbol{};
    std::uint32_t key_modifiers{};
    std::uint64_t touch_device_id{}, contact_id{};
    float pressure{};
    std::string text{};
    float scale{1.0F};  // pinch_update only
};

// One size of a window icon: straight RGBA8, row-major, width*height*4 bytes.
struct IconImage {
    std::span<const std::uint8_t> rgba;
    std::uint32_t width{};
    std::uint32_t height{};
};

// Text of the close confirmation; the caller owns the wording.
struct CloseConfirmation {
    std::string_view title;
    std::string_view message;
    std::string_view confirm_label;
    std::string_view cancel_label;
    // Where the game runs in its own task beside the launcher (Android), a third choice that brings the launcher
    // forward and leaves the game running; ConfirmClose then returns false. Other hosts leave it out.
    std::string_view library_label;
    std::string_view library_message;  // replaces message where library_label is offered, explaining both choices
    std::string_view language;         // BCP 47 tag of the wording, for hosts that pick glyphs by locale
    std::string_view game_name;        // may be empty
    IconImage icon{};                  // the running icon, about 256 pixels; empty: the host's own icon or none
};

class WindowInput {
public:
    virtual ~WindowInput() = default;
    virtual void Open(const WindowOptions& options) = 0;
    virtual void Close() noexcept = 0;
    // Reveal an open, hidden window after its initial appearance has been configured.
    virtual void Show() = 0;
    // Take an open window off screen while the guest finishes shutting down; Close still releases it.
    // False when the window is not open or the host cannot hide it.
    [[nodiscard]] virtual bool Hide() noexcept = 0;
    // Desktop only. A successful request may finish asynchronously through window events.
    [[nodiscard]] static bool SupportsFullscreenToggle() noexcept;
    [[nodiscard]] virtual bool ToggleFullscreen() = 0;
    virtual void SetTitle(std::string_view title) = 0;
    // Window icon from one picture at one or more sizes, the largest first. macOS shows it as the process's
    // Dock icon (every size an image representation); Windows sets the title-bar and taskbar icons from the
    // sizes nearest the small/large icon metrics at the window's DPI.
    virtual void SetIcon(std::span<const IconImage> sizes) = 0;
    [[nodiscard]] virtual WindowState State() const = 0;
    // Pixel size of the display a new window opens on (its current mode); nullopt when the backend has none.
    [[nodiscard]] virtual std::optional<DisplayRect> DisplaySize() const = 0;
    [[nodiscard]] virtual std::string_view BackendName() const noexcept = 0;

    virtual std::string RendererName() const { return {}; }

    virtual std::optional<GpuAdapterInfo> RendererAdapter() const { return std::nullopt; }
    // Block the owner thread on a dialog attached to the window. True only when the user chose to close;
    // a host that cannot show the dialog throws.
    [[nodiscard]] virtual bool ConfirmClose(const CloseConfirmation& text) = 0;
    // Relative pointer mode: hides and confines the cursor so pointer_motion reports only deltas.
    // The host releases it while the window is unfocused. False when the host cannot provide it.
    [[nodiscard]] virtual bool SetRelativePointer(bool enabled) = 0;
    [[nodiscard]] virtual bool SetTextInput(bool enabled) = 0;
    // Desktop: swap the current client dimensions if needed, fit decorations to the work area,
    // and preserve the old center where possible. Fullscreen/maximized windows keep their size.
    // Android: reapply the orientation lock through SDL; the surface changes asynchronously.
    // automatic leaves the window unchanged. Requires an open window; failures throw.
    virtual void ResizeForOrientation(WindowOrientation orientation) = 0;
    virtual void PumpEvents() = 0;
    [[nodiscard]] virtual std::vector<InputEvent> PollEvents() = 0;

    virtual void* PresentationDisplay() const { return nullptr; }
    virtual NativeWindowPlatform PresentationPlatform() const { return NativeWindowPlatform::none; }

    virtual std::shared_ptr<NativeWindow> PresentationWindow() const { return {}; }

    virtual void ServicePresentationWindow() {}

    virtual bool CpuPresentationReady() const { return true; }
    virtual void PresentRgba8(std::span<const std::uint8_t> pixels, std::uint32_t width, std::uint32_t height) = 0;
    // The same frame from its layers, blended by the window's renderer. A layer whose picture is the one its
    // producer last presented is not uploaded again.
    virtual void PresentLayers(const base::LayeredFrame& frame) = 0;
    // The size a frame of these dimensions is shown at, in output pixels; empty while there is no window to show it.
    [[nodiscard]] virtual DisplayRect ShownFrame(std::uint32_t width, std::uint32_t height) const = 0;
    // Shown over every frame presented from now on; null removes it.
    virtual void SetFrameOverlay(std::shared_ptr<const FrameOverlay> overlay) = 0;
};

[[nodiscard]] std::unique_ptr<WindowInput> CreateSdlWindowInput(VideoBackend backend = VideoBackend::automatic);

// Opens an http(s) URL in the user's default browser; failure throws.
void OpenUrlInBrowser(std::string_view url);

}  // namespace ogplay::hal
