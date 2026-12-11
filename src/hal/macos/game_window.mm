#include "game_window.h"

#import <AppKit/AppKit.h>

#include <algorithm>
#include <cmath>

namespace ogplay::hal::macos {

WindowBorders GameWindowBorders(void* nswindow) noexcept {
    if (nswindow == nullptr) return {};
    @autoreleasepool {
        NSWindow* window = (__bridge NSWindow*)nswindow;
        constexpr CGFloat kSide = 100;
        const NSRect content = NSMakeRect(0, 0, kSide, kSide);
        const NSRect frame = [window frameRectForContentRect:content];
        // AppKit's origin is bottom-left: the frame extends below and left of the content by -origin.
        const auto edge = [](CGFloat value) {
            return static_cast<std::int32_t>(std::lround(std::max<CGFloat>(0, value)));
        };
        WindowBorders borders;
        borders.left = edge(-frame.origin.x);
        borders.bottom = edge(-frame.origin.y);
        borders.right = edge(frame.size.width - kSide + frame.origin.x);
        borders.top = edge(frame.size.height - kSide + frame.origin.y);
        return borders;
    }
}

}  // namespace ogplay::hal::macos
