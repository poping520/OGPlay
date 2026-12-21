#import <AppKit/AppKit.h>
#include <doctest/doctest.h>

#include <SDL3/SDL.h>
#include <initializer_list>

#include "ogplay/hal/window_input.h"

TEST_CASE("macOS close confirmation defaults to cancel and leaves the game window as it was") {
    using namespace ogplay::hal;
    @autoreleasepool {
        SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
        auto window = CreateSdlWindowInput();
        if (window->BackendName() != "cocoa") {
            MESSAGE("Cocoa video backend unavailable");
            return;
        }
        window->Open({.title = "OGPlay close confirmation", .width = 540, .height = 320});
        NSWindow* host =
            (__bridge NSWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(SDL_GetWindowFromID(window->State().id)),
                                                       SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
        const bool opened = host != nil;
        REQUIRE(opened);
        const auto views = host.contentView.subviews.count;
        const CloseConfirmation text{.title = "关闭游戏",
                                     .message = "确定要关闭游戏吗？未保存的进度可能会丢失。",
                                     .confirm_label = "关闭",
                                     .cancel_label = "取消",
                                     .language = "zh-CN",
                                     .game_name = "Asphalt 7"};

        // Answers once the dialog is up; a trailing Escape ends the wait if the events under test did not.
        const auto answer = [&](void (^input)(NSWindow* dialog)) {
            __block bool shown = false;
            NSTimer* timer =
                [NSTimer timerWithTimeInterval:0.02
                                       repeats:NO
                                         block:^(NSTimer*) {
                                             NSWindow* dialog = host.childWindows.firstObject;
                                             shown = dialog != nil && host.contentView.subviews.count == views + 1;
                                             input(dialog);
                                             [NSApp postEvent:[NSEvent keyEventWithType:NSEventTypeKeyDown
                                                                                     location:NSZeroPoint
                                                                                modifierFlags:0
                                                                                    timestamp:0
                                                                                 windowNumber:dialog.windowNumber
                                                                                      context:nil
                                                                                   characters:@"\033"
                                                                  charactersIgnoringModifiers:@"\033"
                                                                                    isARepeat:NO
                                                                                      keyCode:53]
                                                      atStart:NO];
                                         }];
            [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];
            const bool confirmed = window->ConfirmClose(text);
            CHECK(shown);
            CHECK(host.childWindows.count == 0);
            CHECK(host.contentView.subviews.count == views);
            [NSApp discardEventsMatchingMask:NSEventMaskKeyDown beforeEvent:nil];
            return confirmed;
        };
        const auto keys = [](NSWindow* dialog, std::initializer_list<unsigned short> codes, bool held) {
            for (const auto code : codes)
                [NSApp postEvent:[NSEvent keyEventWithType:NSEventTypeKeyDown
                                                        location:NSZeroPoint
                                                   modifierFlags:0
                                                       timestamp:0
                                                    windowNumber:dialog.windowNumber
                                                         context:nil
                                                      characters:@" "
                                     charactersIgnoringModifiers:@" "
                                                       isARepeat:held
                                                         keyCode:code]
                         atStart:NO];
        };
        constexpr unsigned short kReturn = 36, kSpace = 49, kTab = 48, kRight = 124;
        CHECK_FALSE(answer(^(NSWindow* dialog) {
            keys(dialog, {kReturn}, false);
        }));
        CHECK_FALSE(answer(^(NSWindow* dialog) {
            keys(dialog, {kRight, kReturn}, true);
        }));
        CHECK_FALSE(answer(^(NSWindow* dialog) {
            keys(dialog, {kTab}, false);
        }));
        CHECK(answer(^(NSWindow* dialog) {
            keys(dialog, {kRight, kSpace}, false);
        }));

        // A click on the right-hand pill of the card.
        CHECK(answer(^(NSWindow* dialog) {
            NSView* card = dialog.contentView.subviews.firstObject;
            const NSPoint point = [card convertPoint:NSMakePoint(NSWidth(card.bounds) * .75, 46) toView:nil];
            for (const auto type : {NSEventTypeLeftMouseDown, NSEventTypeLeftMouseUp})
                [NSApp postEvent:[NSEvent mouseEventWithType:type
                                                    location:point
                                               modifierFlags:0
                                                   timestamp:0
                                                windowNumber:dialog.windowNumber
                                                     context:nil
                                                 eventNumber:0
                                                  clickCount:1
                                                    pressure:1]
                         atStart:NO];
        }));
        window->Close();
    }
}
