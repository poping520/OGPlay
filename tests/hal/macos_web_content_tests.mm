#import <AppKit/AppKit.h>
#include <doctest/doctest.h>

#include <SDL3/SDL.h>
#include <string>
#include <vector>

#include "ogplay/hal/web_content.h"
#include "ogplay/hal/window_input.h"

TEST_CASE("WebView macOS page below the SDL view leaves host clicks to SDL") {
    using namespace ogplay::hal;
    @autoreleasepool {
        SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
        auto window = CreateSdlWindowInput();
        if (window->BackendName() != "cocoa") {
            MESSAGE("Cocoa video backend unavailable");
            return;
        }
        window->Open({.title = "web input", .width = 640, .height = 360, .hidden = true});
        auto web = CreateWebContent(false);
        if (!web) {
            MESSAGE("System WebView or WindowServer unavailable");
            return;
        }
        // Covers the bottom-left 300x200 points only, like a guest page smaller than its enlarged window.
        web->Configure(600, 400, 2, true, true, "OGPlay test", "");
        NSWindow* host =
            (__bridge NSWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(SDL_GetWindowFromID(window->State().id)),
                                                       SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
        REQUIRE(host.contentView.subviews.count >= 2);
        static_cast<void>(window->PollEvents());
        for (const NSPoint point : {NSMakePoint(40, 40), NSMakePoint(290, 190), NSMakePoint(600, 40)}) {
            CAPTURE(point.x);
            NSView* hit = [host.contentView hitTest:point];
            REQUIRE(static_cast<bool>(hit));
            const auto event = [&](NSEventType type) {
                return [NSEvent mouseEventWithType:type
                                          location:point
                                     modifierFlags:0
                                         timestamp:NSProcessInfo.processInfo.systemUptime
                                      windowNumber:host.windowNumber
                                           context:nil
                                       eventNumber:1
                                        clickCount:1
                                          pressure:1];
            };
            [hit mouseDown:event(NSEventTypeLeftMouseDown)];
            [hit mouseUp:event(NSEventTypeLeftMouseUp)];
            std::vector<bool> buttons;
            for (const auto& input : window->PollEvents())
                if (input.type == InputEventType::pointer_button) buttons.push_back(input.pressed);
            CHECK(buttons == std::vector<bool>{true, false});
        }
        web.reset();
        window->Close();
    }
}
