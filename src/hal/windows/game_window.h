#pragma once

#include "ogplay/hal/window_input.h"

struct SDL_Surface;

namespace ogplay::hal::windows {

// `hwnd` is the game window's HWND, null when the SDL backend has none (appearance is then skipped).
void ApplyGameWindowChrome(void* hwnd) noexcept;

// Modal dialog over the game window, on the calling thread that owns it. True only when the user chose to close;
// throws std::runtime_error when the dialog cannot be shown.
[[nodiscard]] bool ShowCloseConfirmation(void* hwnd, const CloseConfirmation& text);

class GameWindowTarget {
public:
    virtual ~GameWindowTarget() = default;
    virtual void Service() = 0;
    virtual bool Release() = 0;
    virtual void CloseWhenDetached(std::function<void()> cleanup) = 0;
};

// `picture` is what the window shows now, as XRGB8888 client pixels, or null. The target covers the window with it
// at once, so create the target before destroying the SDL renderer; only Service publishes. Borrowed for the call.
std::shared_ptr<GameWindowTarget> CreateGameWindowTarget(void* hwnd, std::shared_ptr<NativeWindow> window,
                                                         const SDL_Surface* picture);
void DestroyGameRenderer(void* renderer);

}  // namespace ogplay::hal::windows
