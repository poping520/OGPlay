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
