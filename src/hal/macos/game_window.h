#pragma once

#include "ogplay/hal/window_input.h"

namespace ogplay::hal::macos {

// Title bar and frame around the client area of the game's NSWindow, in points. SDL's Cocoa backend does not
// report them, and AppKit trims a window whose frame would pass the screen's visible area when it is shown.
// `nswindow` is SDL's Cocoa window pointer, null when the backend has none (borders are then zero).
[[nodiscard]] WindowBorders GameWindowBorders(void* nswindow) noexcept;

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

void RemoveGameMetalView(void* nswindow, std::int64_t tag);
std::shared_ptr<GameWindowTarget> CreateGameWindowTarget(void* nswindow, std::shared_ptr<NativeWindow> window);
}  // namespace ogplay::hal::macos
