#import <UIKit/UIKit.h>

#include "game_window.h"
#include <SDL3/SDL.h>
#include <stdexcept>

static UIWindow* GameWindow(SDL_Window* window) {
    auto* native = (__bridge UIWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                              SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
    if (!native) throw std::runtime_error("SDL game window has no UIWindow");
    return native;
}

int ogplay::hal::ios::MotionRotation(int previous) {
    // SDL's display orientation follows status bar notifications, which can stay
    // at portrait when the game scene rotates away from the launcher.
    auto* window = SDL_GetKeyboardFocus();
    if (!window) return previous;
    UIWindowScene* scene = GameWindow(window).windowScene;
    UIInterfaceOrientation orientation;
    if (@available(iOS 16.0, *)) {
        orientation = scene.effectiveGeometry.interfaceOrientation;
    } else {
        orientation = scene.interfaceOrientation;
    }
    // CoreMotion axes stay portrait. Interface rotation is opposite to device rotation.
    switch (orientation) {
    case UIInterfaceOrientationPortrait: return 0;
    case UIInterfaceOrientationLandscapeRight: return 1;
    case UIInterfaceOrientationPortraitUpsideDown: return 2;
    case UIInterfaceOrientationLandscapeLeft: return 3;
    default: return previous;
    }
}

void ogplay::hal::ios::ApplyWindowOrientation(SDL_Window* window) {
    UIWindow* native = GameWindow(window);
    if (native.hidden) return;  // Show applies the most recent SDL hint.
    if (@available(iOS 16.0, *)) {
        // SDL reads SDL_HINT_ORIENTATIONS when UIKit queries the controller, but changing
        // the hint alone does not trigger a query when the device stays flat.
        UIViewController* controller = native.rootViewController;
        [controller setNeedsUpdateOfSupportedInterfaceOrientations];
        const UIInterfaceOrientationMask mask = controller.supportedInterfaceOrientations;
        auto* preferences = [[UIWindowSceneGeometryPreferencesIOS alloc] initWithInterfaceOrientations:mask];
        [native.windowScene requestGeometryUpdateWithPreferences:preferences
                                                    errorHandler:^(NSError* error) {
                                                        NSLog(@"OGPlay: window orientation mask=%lu failed: %@",
                                                              (unsigned long)mask, error);
                                                    }];
    } else {
        [UIViewController attemptRotationToDeviceOrientation];
    }
}
