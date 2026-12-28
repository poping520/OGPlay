#include "game_window.h"
#include "ogplay/hal/clock.h"

#import <AppKit/AppKit.h>

#include <algorithm>
#include <atomic>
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

double GameWindowScale(void* nswindow) noexcept {
    return nswindow == nullptr ? 1.0 : ((__bridge NSWindow*)nswindow).backingScaleFactor;
}

}  // namespace ogplay::hal::macos

#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include <stdexcept>

// ANGLE retries nextDrawable with timeout disabled after a timeout. Keep that
// retry bounded too; the UI owner must never wait for the presenting thread.
@interface OGPlayMetalHostView : NSView
@end
@implementation OGPlayMetalHostView

- (BOOL)wantsUpdateLayer {
    return YES;
}

- (void)updateLayer {
}

- (NSView*)hitTest:(NSPoint)point {
    return nil;
}

@end

@interface OGPlayMetalLayer : CAMetalLayer {
@public
    std::weak_ptr<ogplay::hal::NativeWindow> timingWindow;
    // Set until a picture of this layer is on screen.
    std::shared_ptr<std::atomic<bool>> firstShown;
    unsigned acquired;
}
@end
@implementation OGPlayMetalLayer

- (id<CAMetalDrawable>)nextDrawable {
    const auto begin = ogplay::hal::Clock::SteadyTimestampNs();
    id<CAMetalDrawable> drawable = [super nextDrawable];
    if (auto window = timingWindow.lock()) window->RecordDrawableWait(ogplay::hal::Clock::SteadyTimestampNs() - begin);
    if (firstShown && drawable) {
        // With two drawables the third acquisition also proves the first was displayed,
        // should the system drop its presented callback.
        if (++acquired >= 3) {
            firstShown->store(true);
            firstShown.reset();
        } else if (acquired == 1) {
            [drawable addPresentedHandler:[shown = firstShown](id<MTLDrawable>) { shown->store(true); }];
        }
    }
    return drawable;
}

- (void)setAllowsNextDrawableTimeout:(BOOL)value {
    if ([NSThread isMainThread]) [super setAllowsNextDrawableTimeout:value];
}

@end

namespace ogplay::hal::macos {
namespace {
// The web content host moves SDL's content view into a container, so the views may be nested, and SDL then adds
// the next renderer's view beside the one it no longer finds.
void CollectSdlMetalViews(NSView* parent, NSInteger tag, NSMutableArray<NSView*>* found) {
    for (NSView* child in parent.subviews) {
        if (child.tag == tag) [found addObject:child];
        CollectSdlMetalViews(child, tag, found);
    }
}

void RemoveSdlMetalViews(NSArray<NSView*>* views) {
    @autoreleasepool {
        for (NSView* view in views) {
            // DestroyRenderer intentionally keeps this view reusable. Release
            // its drawable pool before discarding it; only ANGLE owns output now.
            if ([view.layer isKindOfClass:CAMetalLayer.class]) {
                CAMetalLayer* layer = (CAMetalLayer*)view.layer;
                layer.device = nil;
                layer.drawableSize = CGSizeMake(1, 1);
            }
            [view removeFromSuperview];
        }
    }
}

class MetalWindowTarget final : public GameWindowTarget, public std::enable_shared_from_this<MetalWindowTarget> {
public:
    MetalWindowTarget(NSWindow* host, std::shared_ptr<NativeWindow> window, NSInteger sdl_view_tag)
        : host_(host), window_(std::move(window)) {
        view_ = [[OGPlayMetalHostView alloc] initWithFrame:host.contentView.bounds];
        // The view hosts the Metal layer itself, without a bitmap-backed
        // container layer. Keep its geometry fixed while a generation is attached.
        view_.autoresizingMask = NSViewNotSizable;
        @autoreleasepool {
            auto* found = [NSMutableArray<NSView*> new];
            if (sdl_view_tag) CollectSdlMetalViews(host.contentView, sdl_view_tag, found);
            // Join the SDL view's own parent: SDL's content view paints an opaque background over anything below it.
            if (NSView* sdl_view = found.firstObject) {
                sdl_views_ = found;
                [sdl_view.superview addSubview:view_ positioned:NSWindowBelow relativeTo:sdl_view];
            } else {
                [host.contentView addSubview:view_ positioned:NSWindowAbove relativeTo:nil];
            }
        }
    }

    void Start() {
        auto weak = weak_from_this();
        timer_ = [NSTimer timerWithTimeInterval:1.0 / 60.0
                                        repeats:YES
                                          block:^(NSTimer*) {
                                              if (auto self = weak.lock()) self->Service();
                                          }];
        [[NSRunLoop mainRunLoop] addTimer:timer_ forMode:NSRunLoopCommonModes];
    }

    ~MetalWindowTarget() override {
        [timer_ invalidate];
        // Close/return has already retired the EGL surface before removing its layer.
        [layer_ removeFromSuperlayer];
        [view_ removeFromSuperview];
        [CATransaction flush];
    }

    bool Release() override {
        window_->BeginInvalidation();
        window_->ServiceOwnerWork();
        if (!window_->Detached()) return false;
        view_.wantsLayer = NO;
        view_.layer = nil;
        layer_ = nil;
        [CATransaction flush];
        return true;
    }

    void Service() override {
        @autoreleasepool {
            if (sdl_views_ && shown_->load()) {
                RemoveSdlMetalViews(sdl_views_);
                sdl_views_ = nil;
            }
            if (window_->Returning() || !window_->Requested()) {
                Release();
                return;
            }
            const NSSize size = host_.contentView.bounds.size;
            const CGFloat scale = host_.backingScaleFactor;
            const bool visible = host_.visible && !host_.miniaturized && size.width > 0 && size.height > 0;
            if (!visible || !CGSizeEqualToSize(size, size_) || scale != scale_) {
                window_->BeginInvalidation();
                window_->ServiceOwnerWork();
                if (!window_->Detached()) return;
                view_.wantsLayer = NO;
                view_.layer = nil;
                layer_ = nil;
                size_ = size;
                scale_ = scale;
                if (!visible) return;
            }
            if (!layer_) {
                layer_ = [OGPlayMetalLayer layer];
                layer_->timingWindow = window_;
                if (sdl_views_) layer_->firstShown = shown_;
                layer_.frame = NSMakeRect(0, 0, size.width, size.height);
                layer_.contentsScale = scale;
                layer_.drawableSize = CGSizeMake(size.width * scale, size.height * scale);
                layer_.opaque = YES;
                layer_.displaySyncEnabled = NO;
                layer_.maximumDrawableCount = 2;
                layer_.allowsNextDrawableTimeout = YES;
                view_.frame = host_.contentView.bounds;
                view_.layer = layer_;
                view_.wantsLayer = YES;
                generation_ = window_->SurfaceGeneration() + 1;
                window_->AllowPublication(generation_);
                window_->Publish((__bridge void*)layer_, generation_, true, false);
            }
            window_->ServiceOwnerWork();
            // ANGLE sets this during surface initialization. Geometry of a
            // published generation stays immutable until its surface retires.
            layer_.autoresizingMask = 0;
            [CATransaction flush];
        }
    }

private:
    NSWindow* host_;
    NSView* view_;
    OGPlayMetalLayer* layer_;
    NSTimer* timer_;
    NSSize size_{};
    CGFloat scale_{};
    NSArray<NSView*>* sdl_views_;  // cover the new layer until its first frame is on screen
    std::shared_ptr<std::atomic<bool>> shown_{std::make_shared<std::atomic<bool>>(false)};
    std::uint64_t generation_{};
    std::shared_ptr<NativeWindow> window_;
};
}  // namespace

std::shared_ptr<GameWindowTarget> CreateGameWindowTarget(void* nswindow, std::shared_ptr<NativeWindow> window,
                                                         std::int64_t sdl_view_tag) {
    if (![NSThread isMainThread] || !nswindow) throw std::logic_error("Metal window requires the AppKit owner");
    auto target = std::make_shared<MetalWindowTarget>((__bridge NSWindow*)nswindow, std::move(window), sdl_view_tag);
    target->Start();
    return target;
}
}  // namespace ogplay::hal::macos
