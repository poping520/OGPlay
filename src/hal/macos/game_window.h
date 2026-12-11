#pragma once

#include "ogplay/hal/window_input.h"

namespace ogplay::hal::macos {

// Title bar and frame around the client area of the game's NSWindow, in points. SDL's Cocoa backend does not
// report them, and AppKit trims a window whose frame would pass the screen's visible area when it is shown.
// `nswindow` is SDL's Cocoa window pointer, null when the backend has none (borders are then zero).
[[nodiscard]] WindowBorders GameWindowBorders(void* nswindow) noexcept;

}  // namespace ogplay::hal::macos
