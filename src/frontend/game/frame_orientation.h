#pragma once

#include "ogplay/hal/window_input.h"

namespace ogplay::frontend {

// The logical display is portrait-natural: rotations 1/3 are landscape, 0/2 portrait.
// Only a matching frame may commit a change; late frames cannot undo an applied resize.
class FrameOrientation final {
public:
    FrameOrientation(std::uint32_t width, std::uint32_t height)
        : applied_(width >= height ? hal::WindowOrientation::landscape : hal::WindowOrientation::portrait) {}

    [[nodiscard]] bool Prepare(hal::WindowInput& window, int logical_rotation, std::uint32_t frame_width,
                               std::uint32_t frame_height) {
        if (frame_width == frame_height) return true;
        const bool landscape = (logical_rotation & 1) != 0;
        if (landscape != (frame_width > frame_height)) return false;
        const auto target = landscape ? hal::WindowOrientation::landscape : hal::WindowOrientation::portrait;
        if (target != applied_) {
            window.ResizeForOrientation(target);
            applied_ = target;
        }
        return true;
    }

private:
    hal::WindowOrientation applied_;
};

}  // namespace ogplay::frontend
