#include "../close_dialog_style.h"
#include "game_window.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

// The launcher's look (webui/packages/ui-kit/theme.css, console skin) over a dimmed game: a night-blue card lit by the
// colour of the running icon, with the launcher's pill buttons and key badges. Lengths are points.
namespace {
using namespace ogplay::hal::close_dialog;
using namespace ogplay::hal::close_dialog::desktop;

NSColor* Rgb(const std::uint32_t hex, const CGFloat alpha = 1) {
    return [NSColor colorWithSRGBRed:((hex >> 16) & 255) / 255.0
                               green:((hex >> 8) & 255) / 255.0
                                blue:(hex & 255) / 255.0
                               alpha:alpha];
}

NSString* Text(const std::string_view value) {
    NSString* text = [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
    return text ? text : @"";
}

// The rounded face has no CJK: name the face of the dialog's language, so kanji and Traditional Chinese are not
// drawn with Simplified Chinese glyph forms.
NSFont* RoundedFont(const CGFloat size, const NSFontWeight weight, NSString* language) {
    NSString* cjk = @"PingFang SC";
    if ([language hasPrefix:@"zh-TW"]) cjk = @"PingFang TC";
    if ([language hasPrefix:@"ja"]) cjk = @"Hiragino Sans";
    if ([language hasPrefix:@"ko"]) cjk = @"Apple SD Gothic Neo";
    NSFont* base = [NSFont systemFontOfSize:size weight:weight];
    NSFontDescriptor* rounded = [base.fontDescriptor fontDescriptorWithDesign:NSFontDescriptorSystemDesignRounded];
    if (!rounded) rounded = base.fontDescriptor;
    NSFontDescriptor* fallback = [NSFontDescriptor fontDescriptorWithFontAttributes:@{
        NSFontFamilyAttribute : cjk,
        NSFontTraitsAttribute : @{NSFontWeightTrait : @(weight)},
    }];
    rounded = [rounded fontDescriptorByAddingAttributes:@{NSFontCascadeListAttribute : @[ fallback ]}];
    NSFont* font = [NSFont fontWithDescriptor:rounded size:size];
    return font ? font : base;
}

NSAttributedString* Styled(NSString* text, NSFont* font, NSColor* color, const CGFloat line_height = 0,
                           const bool one_line = false) {
    NSMutableParagraphStyle* paragraph = [[NSMutableParagraphStyle alloc] init];
    if (line_height > 0) paragraph.minimumLineHeight = paragraph.maximumLineHeight = line_height;
    if (one_line) paragraph.lineBreakMode = NSLineBreakByTruncatingTail;
    return [[NSAttributedString alloc] initWithString:text
                                           attributes:@{
                                               NSFontAttributeName : font,
                                               NSForegroundColorAttributeName : color,
                                               NSParagraphStyleAttributeName : paragraph,
                                           }];
}

CGFloat WrappedHeight(NSAttributedString* text, const CGFloat width) {
    return std::ceil([text boundingRectWithSize:NSMakeSize(width, CGFLOAT_MAX)
                                        options:NSStringDrawingUsesLineFragmentOrigin]
                         .size.height);
}

NSColor* IconGlow(NSImage* icon) {
    constexpr NSInteger kSide = 24;
    NSBitmapImageRep* pixels = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                                       pixelsWide:kSide
                                                                       pixelsHigh:kSide
                                                                    bitsPerSample:8
                                                                  samplesPerPixel:4
                                                                         hasAlpha:YES
                                                                         isPlanar:NO
                                                                   colorSpaceName:NSDeviceRGBColorSpace
                                                                      bytesPerRow:kSide * 4
                                                                     bitsPerPixel:32];
    if (!icon || !pixels) return Rgb(kNeutralGlow);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:pixels];
    [icon drawInRect:NSMakeRect(0, 0, kSide, kSide)];
    [NSGraphicsContext restoreGraphicsState];
    return Rgb(GlowColor({pixels.bitmapData, kSide * kSide * 4}));
}
}  // namespace

// A launcher pill: key badge at the left, label halfway between the pill's centre and that of the room
// beside the badge.
@interface OGPlayDialogPill : NSView
@property(nonatomic, copy) NSString* label;
@property(nonatomic, copy) NSString* language;
@property(nonatomic, copy) void (^action)(void);
@property(nonatomic) BOOL destructive;
@property(nonatomic) BOOL showsKey;  // off where the label needs the room
@property(nonatomic) BOOL ringed;
@end

@implementation OGPlayDialogPill {
    BOOL hovered_;
    BOOL pressed_;
}

- (void)setRinged:(BOOL)ringed {
    _ringed = ringed;
    self.needsDisplay = YES;
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    return YES;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea* area in [self.trackingAreas copy])
        [self removeTrackingArea:area];
    [self addTrackingArea:[[NSTrackingArea alloc]
                              initWithRect:[self pillRect]
                                   options:NSTrackingMouseEnteredAndExited | NSTrackingActiveInActiveApp |
                                           NSTrackingEnabledDuringMouseDrag
                                     owner:self
                                  userInfo:nil]];
}

- (void)resetCursorRects {
    [self addCursorRect:[self pillRect] cursor:NSCursor.pointingHandCursor];
}

- (void)mouseEntered:(NSEvent*)event {
    hovered_ = YES;
    self.needsDisplay = YES;
}

- (void)mouseExited:(NSEvent*)event {
    hovered_ = NO;
    self.needsDisplay = YES;
}

- (void)mouseDown:(NSEvent*)event {
    pressed_ = NSPointInRect([self convertPoint:event.locationInWindow fromView:nil], [self pillRect]);
    self.needsDisplay = YES;
}

- (void)mouseUp:(NSEvent*)event {
    const BOOL clicked =
        pressed_ && NSPointInRect([self convertPoint:event.locationInWindow fromView:nil], [self pillRect]);
    pressed_ = NO;
    self.needsDisplay = YES;
    if (clicked) self.action();
}

- (BOOL)isAccessibilityElement {
    return YES;
}

- (NSAccessibilityRole)accessibilityRole {
    return NSAccessibilityButtonRole;
}

- (NSString*)accessibilityLabel {
    return self.label;
}

- (BOOL)accessibilityPerformPress {
    self.action();
    return YES;
}

- (NSAttributedString*)labelInColor:(NSColor*)color {
    return Styled(self.label, RoundedFont(kLabelSize, NSFontWeightHeavy, self.language), color, 0, true);
}

- (CGFloat)keyWidth {
    return self.destructive ? kKeyHeight : kEscKeyWidth;
}

- (BOOL)keyFits {
    return kKeyInset + [self keyWidth] + kKeyGap + [self labelInColor:NSColor.whiteColor].size.width + kLabelInset <=
           NSWidth([self pillRect]);
}

// The view is larger than the pill by the focus ring.
- (NSRect)pillRect {
    return NSInsetRect(self.bounds, kFocusGap + 2, kFocusGap + 2);
}

- (void)drawRect:(NSRect)dirty {
    const NSRect pill = [self pillRect];
    const bool lit = hovered_ || pressed_;
    NSColor* fill =
        self.destructive ? (lit ? Rgb(kDanger) : Rgb(0xffffff, kGlassAlpha)) : Rgb(lit ? kYellowLit : kYellow);
    NSColor* ink = self.destructive ? Rgb(lit ? kDangerInk : kInk) : Rgb(kYellowInk);
    NSColor* key = self.destructive ? Rgb(lit ? kDangerInk : kKey) : Rgb(kYellowInk);
    NSColor* key_ink = self.destructive ? Rgb(lit ? kDanger : kKeyInk) : Rgb(kYellow);

    [fill setFill];
    [[NSBezierPath bezierPathWithRoundedRect:pill xRadius:NSHeight(pill) / 2 yRadius:NSHeight(pill) / 2] fill];
    if (pressed_) {
        [Rgb(0x000000, .14) setFill];
        [[NSBezierPath bezierPathWithRoundedRect:pill xRadius:NSHeight(pill) / 2 yRadius:NSHeight(pill) / 2] fill];
    }
    if (self.ringed) {
        const NSRect ring = NSInsetRect(pill, -kFocusGap - 1, -kFocusGap - 1);
        NSBezierPath* outline = [NSBezierPath bezierPathWithRoundedRect:ring
                                                                xRadius:NSHeight(ring) / 2
                                                                yRadius:NSHeight(ring) / 2];
        outline.lineWidth = 2;
        [Rgb(kYellow) setStroke];
        [outline stroke];
    }

    CGFloat edge = NSMinX(pill), start = edge + kLabelInset;
    if (self.showsKey) {
        const NSRect badge =
            NSMakeRect(NSMinX(pill) + kKeyInset, NSMidY(pill) - kKeyHeight / 2, [self keyWidth], kKeyHeight);
        [key setFill];
        [[NSBezierPath bezierPathWithRoundedRect:badge xRadius:kKeyHeight / 2 yRadius:kKeyHeight / 2] fill];
        if (self.destructive) {
            // power sign, with the stroke of the launcher's key glyphs
            const NSPoint center = NSMakePoint(NSMidX(badge), NSMidY(badge) - .5);
            NSBezierPath* power = [NSBezierPath bezierPath];
            [power appendBezierPathWithArcWithCenter:center radius:6 startAngle:125 endAngle:55 clockwise:NO];
            [power moveToPoint:NSMakePoint(center.x, center.y + 1)];
            [power lineToPoint:NSMakePoint(center.x, center.y + 7.5)];
            power.lineWidth = 2.2;
            power.lineCapStyle = NSLineCapStyleRound;
            [key_ink setStroke];
            [power stroke];
        } else {
            NSAttributedString* esc = Styled(@"esc", RoundedFont(kEscSize, NSFontWeightHeavy, @""), key_ink);
            const NSSize size = esc.size;
            [esc drawAtPoint:NSMakePoint(NSMidX(badge) - size.width / 2, NSMidY(badge) - size.height / 2 + .5)];
        }
        edge = NSMaxX(badge);
        start = edge + kKeyGap;
    }

    NSAttributedString* text = [self labelInColor:ink];
    const CGFloat width = std::min(std::ceil(text.size.width), NSMaxX(pill) - kLabelInset - start);
    const CGFloat center = (NSMidX(pill) + (edge + NSMaxX(pill)) / 2) / 2;
    const CGFloat left = std::max(start, center - width / 2);
    [text drawInRect:NSMakeRect(left, NSMidY(pill) - text.size.height / 2, width, text.size.height)];
}

@end

@interface OGPlayDialogCard : NSView
@property(nonatomic) NSImage* icon;
@property(nonatomic) NSColor* glow;
@property(nonatomic) NSAttributedString* title;
@property(nonatomic) NSAttributedString* game;
@property(nonatomic) NSAttributedString* message;
@end

@implementation OGPlayDialogCard

- (void)drawRect:(NSRect)dirty {
    const NSRect card = self.bounds;
    NSBezierPath* shape = [NSBezierPath bezierPathWithRoundedRect:card xRadius:kCardRadius yRadius:kCardRadius];
    [NSGraphicsContext saveGraphicsState];
    [shape addClip];
    [[[NSGradient alloc] initWithStartingColor:Rgb(kCardBottom) endingColor:Rgb(kCardTop)] drawInRect:card angle:90];
    const CGFloat top = NSMaxY(card) - kPadding;
    const NSPoint light = NSMakePoint(kPadding + kIconSize / 2 - kIconInset, top - kIconSize / 2 + kIconInset);
    [[[NSGradient alloc] initWithColors:@[
        [self.glow colorWithAlphaComponent:kGlowAlpha], [self.glow colorWithAlphaComponent:kGlowMidAlpha],
        [self.glow colorWithAlphaComponent:0]
    ]] drawFromCenter:light radius:0 toCenter:light radius:NSWidth(card) * kGlowRadius options:0];
    [NSGraphicsContext restoreGraphicsState];
    NSBezierPath* edge = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(card, .5, .5)
                                                         xRadius:kCardRadius - .5
                                                         yRadius:kCardRadius - .5];
    [Rgb(0xffffff, kEdgeAlpha) setStroke];
    [edge stroke];

    [self.icon drawInRect:NSMakeRect(kPadding - kIconInset, top - kIconSize + kIconInset, kIconSize, kIconSize)
                 fromRect:NSZeroRect
                operation:NSCompositingOperationSourceOver
                 fraction:1
           respectFlipped:YES
                    hints:@{NSImageHintInterpolation : @(NSImageInterpolationHigh)}];

    const CGFloat text_left = kPadding + kHeader + kTextGap;
    const CGFloat text_width = NSWidth(card) - kPadding - text_left;
    const CGFloat title_height = std::ceil(self.title.size.height);
    const CGFloat game_height = self.game.length ? std::ceil(self.game.size.height) + kNameGap : 0;
    const CGFloat text_top = light.y + (title_height + game_height) / 2;
    [self.title drawInRect:NSMakeRect(text_left, text_top - title_height, text_width, title_height)];
    if (game_height > 0)
        [self.game drawInRect:NSMakeRect(text_left, text_top - title_height - game_height, text_width,
                                         game_height - kNameGap)];

    const CGFloat width = NSWidth(card) - kPadding * 2;
    const CGFloat height = WrappedHeight(self.message, width);
    [self.message drawWithRect:NSMakeRect(kPadding, kPadding + kPillHeight + kPillsTop, width, height)
                       options:NSStringDrawingUsesLineFragmentOrigin];
}

@end

// Enter activates the focused pill, which is Cancel at first, and a key held since play is ignored: keys still
// pressed in the game cannot close it.
@interface OGPlayDialogPanel : NSPanel
@property(nonatomic) OGPlayDialogPill* cancel;
@property(nonatomic) OGPlayDialogPill* confirm;
@end

@implementation OGPlayDialogPanel {
    BOOL confirmFocused_;
}

- (BOOL)canBecomeKeyWindow {
    return YES;
}

- (void)focusConfirm:(BOOL)confirm {
    confirmFocused_ = confirm;
    self.confirm.ringed = confirm;
    self.cancel.ringed = !confirm;
}

- (void)keyDown:(NSEvent*)event {
    if (event.isARepeat) return;
    switch (event.keyCode) {
    case 53:  // escape
        self.cancel.action();
        break;
    case 36:  // return, keypad enter, space
    case 76:
    case 49: (confirmFocused_ ? self.confirm : self.cancel).action(); break;
    case 48:  // tab
        [self focusConfirm:!confirmFocused_];
        break;
    case 123:  // left, right
        [self focusConfirm:NO];
        break;
    case 124: [self focusConfirm:YES]; break;
    default: break;
    }
}

- (void)cancelOperation:(id)sender {
    self.cancel.action();
}

@end

namespace ogplay::hal::macos {

bool ShowCloseDialog(void* nswindow, const CloseConfirmation& text) {
    if (![NSThread isMainThread] || nswindow == nullptr)
        throw std::logic_error("close dialog requires the AppKit owner and a window");
    @autoreleasepool {
        NSWindow* host = (__bridge NSWindow*)nswindow;
        NSView* content = host.contentView;
        NSString* language = Text(text.language);
        NSString* title = Text(text.title);

        OGPlayDialogCard* card = [[OGPlayDialogCard alloc] init];
        card.icon = NSApp.applicationIconImage;
        card.glow = IconGlow(card.icon);
        card.title = Styled(title, RoundedFont(kTitleSize, NSFontWeightHeavy, language), Rgb(kInk), 0, true);
        card.game =
            Styled(Text(text.game_name), RoundedFont(kNameSize, NSFontWeightBold, language), Rgb(kMuted), 0, true);
        card.message = Styled(Text(text.message), RoundedFont(kMessageSize, NSFontWeightSemibold, language), Rgb(kSoft),
                              kMessageLine);

        const auto room_width = static_cast<float>(content.bounds.size.width);
        const auto room_height = static_cast<float>(content.bounds.size.height);
        const float width = CardWidth(room_width);
        const float height = CardHeight(static_cast<float>(WrappedHeight(card.message, width - kPadding * 2)));
        const CGFloat scale = CardScale(room_width, room_height, width, height);
        card.frame = NSMakeRect(kShadowMargin, kShadowMargin, width, height);

        __block bool confirmed = false;
        __block bool answered = false;
        const CGFloat ring = kFocusGap + 2;
        const CGFloat pill_width = (width - kPadding * 2 - kPillGap) / 2;
        const auto pill = [&](std::string_view label, CGFloat left, bool destructive, void (^action)(void)) {
            OGPlayDialogPill* view = [[OGPlayDialogPill alloc]
                initWithFrame:NSInsetRect(NSMakeRect(left, kPadding, pill_width, kPillHeight), -ring, -ring)];
            view.label = Text(label);
            view.language = language;
            view.destructive = destructive;
            view.action = action;
            [card addSubview:view];
            return view;
        };

        const NSSize outer = NSMakeSize(width + kShadowMargin * 2, height + kShadowMargin * 2);
        const NSRect area = [host convertRectToScreen:[content convertRect:content.bounds toView:nil]];
        const NSRect frame =
            NSMakeRect(std::round(NSMidX(area) - outer.width * scale / 2),
                       std::round(NSMidY(area) - outer.height * scale / 2), outer.width * scale, outer.height * scale);
        OGPlayDialogPanel* panel = [[OGPlayDialogPanel alloc] initWithContentRect:frame
                                                                        styleMask:NSWindowStyleMaskBorderless
                                                                          backing:NSBackingStoreBuffered
                                                                            defer:NO];
        panel.releasedWhenClosed = NO;
        panel.title = title;
        panel.opaque = NO;
        panel.backgroundColor = NSColor.clearColor;
        panel.hasShadow = NO;
        panel.hidesOnDeactivate = NO;
        panel.animationBehavior = NSWindowAnimationBehaviorNone;
        panel.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        panel.cancel = pill(text.cancel_label, kPadding, false, ^{
            answered = true;
        });
        panel.confirm = pill(text.confirm_label, kPadding + pill_width + kPillGap, true, ^{
            confirmed = answered = true;
        });
        panel.cancel.showsKey = panel.confirm.showsKey = [panel.cancel keyFits] && [panel.confirm keyFits];

        NSView* stage = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        stage.wantsLayer = YES;
        panel.contentView = stage;
        [stage setBoundsSize:outer];
        NSShadow* shadow = [[NSShadow alloc] init];
        shadow.shadowColor = Rgb(0x000000, .6);
        shadow.shadowBlurRadius = kShadowSpread * scale;
        shadow.shadowOffset = NSMakeSize(0, -kShadowOffset * scale);
        card.wantsLayer = YES;
        card.shadow = shadow;
        [stage addSubview:card];

        // The scrim lives in the game window, which clips it to its own rounded corners.
        NSView* scrim = [[NSView alloc] initWithFrame:content.bounds];
        scrim.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        scrim.wantsLayer = YES;
        scrim.layer.backgroundColor = Rgb(kScrim, kScrimAlpha).CGColor;
        [content addSubview:scrim];

        const bool still = NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
        CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
        fade.fromValue = @0;
        fade.duration = kFadeSeconds;
        [scrim.layer addAnimation:fade forKey:@"fade"];
        [stage.layer addAnimation:fade forKey:@"fade"];
        if (!still) {
            CABasicAnimation* rise = [CABasicAnimation animationWithKeyPath:@"sublayerTransform"];
            CATransform3D from = CATransform3DMakeTranslation(0, -kRise, 0);
            rise.fromValue = [NSValue valueWithCATransform3D:from];
            rise.duration = kRiseSeconds;
            rise.timingFunction = [CAMediaTimingFunction functionWithControlPoints:.2F:.8F:.2F:1];
            [stage.layer addAnimation:rise forKey:@"rise"];
        }

        [host addChildWindow:panel ordered:NSWindowAbove];
        [panel makeKeyAndOrderFront:nil];

        // Modal by hand: runModalForWindow raises the panel's level, which would leave it above other applications.
        // The run loop mode is a common one, so the presentation timer keeps serving the GL owner.
        while (!answered) {
            @autoreleasepool {
                NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                    untilDate:NSDate.distantFuture
                                                       inMode:NSModalPanelRunLoopMode
                                                      dequeue:YES];
                switch (event.type) {
                case NSEventTypeLeftMouseDown:
                case NSEventTypeRightMouseDown:
                case NSEventTypeOtherMouseDown:
                    if (event.window != panel) {
                        [panel makeKeyWindow];
                        continue;
                    }
                    break;
                case NSEventTypeKeyDown:
                case NSEventTypeKeyUp:
                    if (event.type == NSEventTypeKeyDown && event.window != nil) [panel sendEvent:event];
                    continue;
                default: break;
                }
                [NSApp sendEvent:event];
            }
        }

        [host removeChildWindow:panel];
        [panel orderOut:nil];
        [scrim removeFromSuperview];
        if (NSApp.active) [host makeKeyWindow];
        return confirmed;
    }
}

}  // namespace ogplay::hal::macos
