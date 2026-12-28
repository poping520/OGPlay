#pragma once

#include "ogplay/hal/window_input.h"

namespace ogplay::hal::macos {

// Title bar and frame around the client area of the game's NSWindow, in points. SDL's Cocoa backend does not
// report them, and AppKit trims a window whose frame would pass the screen's visible area when it is shown.
// `nswindow` is SDL's Cocoa window pointer, null when the backend has none (borders are then zero).
[[nodiscard]] WindowBorders GameWindowBorders(void* nswindow) noexcept;

// Pixels per point of the screen the window is on, the scale of the GPU target's layer; 1 without a window.
[[nodiscard]] double GameWindowScale(void* nswindow) noexcept;

// Launcher-styled close confirmation over the dimmed game window. Blocks the AppKit owner; true only when the
// user chose to close. Throws without a window.
[[nodiscard]] bool ShowCloseDialog(void* nswindow, const CloseConfirmation& text);

}  // namespace ogplay::hal::macos

namespace ogplay::hal::macos {
// All methods run on the SDL/AppKit owner. Service also runs in common run-loop
// modes so live resize and native dialogs cannot stall an asynchronous handoff.
class GameWindowTarget {
public:
    virtual ~GameWindowTarget() = default;
    virtual void Service() = 0;
    virtual bool Release() = 0;
};

// `sdl_view_tag` names the Metal view a destroyed SDL renderer left behind, 0 for none. It keeps the last CPU
// picture above the new layer until that layer shows its first frame. A target released earlier leaves it for
// the next SDL renderer to reuse.
std::shared_ptr<GameWindowTarget> CreateGameWindowTarget(void* nswindow, std::shared_ptr<NativeWindow> window,
                                                         std::int64_t sdl_view_tag);
}  // namespace ogplay::hal::macos
