#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <doctest/doctest.h>

#include <SDL3/SDL.h>

#include "../../src/hal/macos/game_window.h"
#include "ogplay/hal/window_input.h"

// A guest WebView wraps SDL's content view in a container, which nests the renderer's Metal view.
TEST_CASE("macOS GPU handoff uncovers its first frame with and without a web content container") {
    using namespace ogplay::hal;
    constexpr NSInteger kSdlTag = 4242;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
        auto window = CreateSdlWindowInput();
        if (!device || window->BackendName() != "cocoa") {
            MESSAGE("Metal or Cocoa video backend unavailable");
            return;
        }
        for (const bool nested : {false, true}) {
            CAPTURE(nested);
            NSWindow* host = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 64, 64)
                                                         styleMask:NSWindowStyleMaskBorderless
                                                           backing:NSBackingStoreBuffered
                                                             defer:NO];
            host.releasedWhenClosed = NO;
            NSView* content = host.contentView;
            NSTextField* sdl_view = [[NSTextField alloc] initWithFrame:content.bounds];
            sdl_view.tag = kSdlTag;
            [content addSubview:sdl_view];
            if (nested) {
                NSView* container = [[NSView alloc] initWithFrame:content.bounds];
                host.contentView = container;
                [container addSubview:content];
            }
            [host orderFront:nil];
            auto native = std::make_shared<NativeWindow>();
            native->Request();
            auto target = macos::CreateGameWindowTarget((__bridge void*)host, native, kSdlTag);
            target->Service();
            REQUIRE(content.subviews.count == 2);
            NSView* gpu_view = content.subviews[0];
            CHECK(static_cast<bool>(content.subviews[1] == sdl_view));
            auto* layer = (CAMetalLayer*)gpu_view.layer;
            REQUIRE(static_cast<bool>([layer isKindOfClass:CAMetalLayer.class]));
            layer.device = device;
            // The third acquisition proves the first picture was displayed.
            for (int i = 0; i < 3; ++i) {
                @autoreleasepool {
                    REQUIRE(static_cast<bool>([layer nextDrawable] != nil));
                }
            }
            target->Service();
            CHECK(static_cast<bool>(sdl_view.superview == nil));
            CHECK(static_cast<bool>(content.subviews.lastObject == gpu_view));
            CHECK(target->Release());
            target.reset();
            [host close];
        }
    }
}
