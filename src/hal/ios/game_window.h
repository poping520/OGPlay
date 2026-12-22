#pragma once

#include "ogplay/hal/window_input.h"
#include <cmath>

struct SDL_Window;

namespace ogplay::hal::ios {
void ApplyWindowOrientation(SDL_Window* window);
[[nodiscard]] int MotionRotation(int previous);
// Pushes a Metal view for ANGLE onto SDL's view stack and returns its SDL_MetalView, null on failure. SDL's renderer
// view keeps its last picture on top until the first drawable of the new view is on screen. UIKit owner only.
[[nodiscard]] void* CreateMetalView(SDL_Window* window);
void DestroyMetalView(void* view);
// Launcher-styled close confirmation over the dimmed game window. Blocks the UIKit owner in its run loop; true only
// when the player chose to close.
[[nodiscard]] bool ShowCloseDialog(SDL_Window* window, const CloseConfirmation& text);

class CloseSwipe {
public:
    // Work in SDL window points before the guest viewport clips the letterbox.
    bool Handle(const InputEvent& event) {
        using Type = InputEventType;
        switch (event.type) {
        case Type::touch_down:
            tracking_ = ++contacts_ == 1 && event.x <= 32;
            start_x_ = event.x;
            start_y_ = event.y;
            finger_ = event.contact_id;
            device_ = event.touch_device_id;
            break;
        case Type::touch_cancel:
        case Type::touch_up: {
            if (contacts_) --contacts_;
            const bool match = tracking_ && event.type == Type::touch_up && event.contact_id == finger_ &&
                               event.touch_device_id == device_;
            tracking_ = false;
            const float dx = event.x - start_x_;
            return match && dx >= 60 && dx > std::abs(event.y - start_y_);
        }
        case Type::input_reset:
        case Type::app_background:
        case Type::app_foreground: *this = {}; break;
        default: break;
        }
        return false;
    }

private:
    unsigned contacts_{};
    bool tracking_{};
    float start_x_{}, start_y_{};
    std::uint64_t finger_{}, device_{};
};
}  // namespace ogplay::hal::ios
