#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>

#include "game_window.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <stdexcept>

// SDL's renderer view, held above the view that replaced it on SDL's view stack.
@interface OGPlayHandoffCover : NSObject {
@public
    __weak UIView* host;
    UIView* cover;
    NSUInteger acquired;  // presenting thread only
}
- (void)remove;
@end
@implementation OGPlayHandoffCover

- (void)remove {
    // SDL may have made the view current again; it is only ours while it sits in the host.
    if (cover && host && cover.superview == host) [cover removeFromSuperview];
    cover.userInteractionEnabled = YES;
    cover = nil;
}

@end

static const void* const kHandoffCover = &kHandoffCover;

static void RemoveCover(CALayer* layer) {
    OGPlayHandoffCover* handoff = objc_getAssociatedObject(layer, kHandoffCover);
    [handoff remove];
    if (handoff) objc_setAssociatedObject(layer, kHandoffCover, nil, OBJC_ASSOCIATION_RETAIN);
}

// SDL's view creates its own CAMetalLayer, so the layer is reclassed after creation: no instance variables here.
@interface OGPlayHandoffLayer : CAMetalLayer
@end
@implementation OGPlayHandoffLayer

- (id<CAMetalDrawable>)nextDrawable {
    id<CAMetalDrawable> drawable = [super nextDrawable];
    OGPlayHandoffCover* handoff = objc_getAssociatedObject(self, kHandoffCover);
    if (!handoff || !drawable) return drawable;
    __weak CALayer* layer = self;
    const auto uncover = ^{
        dispatch_async(dispatch_get_main_queue(), ^{
            if (CALayer* current = layer) RemoveCover(current);
        });
    };
    // Acquiring more drawables than the pool holds also proves that the first was
    // displayed, should the system drop it or its presented callback.
    ++handoff->acquired;
    if (handoff->acquired == 1) {
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            if (shown.presentedTime > 0) uncover();
        }];
    } else if (handoff->acquired == self.maximumDrawableCount + 1) {
        uncover();
    }
    return drawable;
}

@end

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

void* ogplay::hal::ios::CreateMetalView(SDL_Window* window) {
    UIView* previous = GameWindow(window).rootViewController.view;
    const auto tag =
        SDL_GetNumberProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_UIKIT_METAL_VIEW_TAG_NUMBER, 0);
    SDL_MetalView created = SDL_Metal_CreateView(window);
    if (!created || !tag || previous.tag != tag) return created;
    UIView* host = (__bridge UIView*)created;
    if (object_getClass(host.layer) != CAMetalLayer.class) return created;
    // SDL has just taken the view out of the window. Putting it back before the
    // transaction commits leaves its picture on screen; touches go to the new view.
    auto* handoff = [OGPlayHandoffCover new];
    handoff->host = host;
    handoff->cover = previous;
    previous.userInteractionEnabled = NO;
    previous.frame = host.bounds;
    [host addSubview:previous];
    objc_setAssociatedObject(host.layer, kHandoffCover, handoff, OBJC_ASSOCIATION_RETAIN);
    object_setClass(host.layer, OGPlayHandoffLayer.class);
    return created;
}

void ogplay::hal::ios::DestroyMetalView(void* view) {
    // SDL restores its renderer view as the controller's view, so detach it first.
    RemoveCover(((__bridge UIView*)view).layer);
    SDL_Metal_DestroyView(view);
}
