#import <UIKit/UIKit.h>

#include "../close_dialog_style.h"
#include "game_window.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <stdexcept>

// Touch layout of the desktop close dialog (hal/macos/close_dialog.mm). Lengths are points.
namespace {
using namespace ogplay::hal::close_dialog;

constexpr CGFloat kCardWidth = 404;
constexpr CGFloat kMinCardWidth = 300;
constexpr CGFloat kWindowMargin = 16;  // least gap between the card and the safe area's edge
constexpr CGFloat kPadding = 24;
constexpr CGFloat kCardRadius = 24;
constexpr CGFloat kIconSize = 80;  // the running icon carries its own transparent margin
constexpr CGFloat kIconInset = 8;  // that margin, taken back so the plate lines up with the text
constexpr CGFloat kHeaderGap = 18;
constexpr CGFloat kPillTop = 24;
constexpr CGFloat kPillHeight = 50;
constexpr CGFloat kPillGap = 12;
constexpr CGFloat kKeySize = 32;
constexpr CGFloat kKeyInset = 9;
constexpr CGFloat kKeyGap = 8;
constexpr CGFloat kLabelInset = 14;

UIColor* Rgb(const std::uint32_t hex, const CGFloat alpha = 1) {
    return [UIColor colorWithRed:((hex >> 16) & 255) / 255.0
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
UIFont* RoundedFont(const CGFloat size, const UIFontWeight weight, NSString* language) {
    NSString* cjk = @"PingFang SC";
    if ([language hasPrefix:@"zh-TW"]) cjk = @"PingFang TC";
    if ([language hasPrefix:@"ja"]) cjk = @"Hiragino Sans";
    if ([language hasPrefix:@"ko"]) cjk = @"Apple SD Gothic Neo";
    UIFont* base = [UIFont systemFontOfSize:size weight:weight];
    UIFontDescriptor* rounded = [base.fontDescriptor fontDescriptorWithDesign:UIFontDescriptorSystemDesignRounded];
    if (!rounded) rounded = base.fontDescriptor;
    UIFontDescriptor* fallback = [UIFontDescriptor fontDescriptorWithFontAttributes:@{
        UIFontDescriptorFamilyAttribute : cjk,
        UIFontDescriptorTraitsAttribute : @{UIFontWeightTrait : @(weight)},
    }];
    rounded = [rounded fontDescriptorByAddingAttributes:@{UIFontDescriptorCascadeListAttribute : @[ fallback ]}];
    return [UIFont fontWithDescriptor:rounded size:size];
}

NSAttributedString* Styled(NSString* text, UIFont* font, UIColor* color, const CGFloat line_height = 0) {
    NSMutableParagraphStyle* paragraph = [[NSMutableParagraphStyle alloc] init];
    if (line_height > 0) {
        paragraph.minimumLineHeight = paragraph.maximumLineHeight = line_height;
    } else {
        paragraph.lineBreakMode = NSLineBreakByTruncatingTail;
    }
    return [[NSAttributedString alloc] initWithString:text
                                           attributes:@{
                                               NSFontAttributeName : font,
                                               NSForegroundColorAttributeName : color,
                                               NSParagraphStyleAttributeName : paragraph,
                                           }];
}

CGFloat WrappedHeight(NSAttributedString* text, const CGFloat width) {
    return std::ceil([text boundingRectWithSize:CGSizeMake(width, CGFLOAT_MAX)
                                        options:NSStringDrawingUsesLineFragmentOrigin
                                        context:nil]
                         .size.height);
}

// Circular corners: bezierPathWithRoundedRect:cornerRadius: draws continuous ones, which flatten a pill's ends.
UIBezierPath* Rounded(const CGRect rect, const CGFloat radius) {
    CGPathRef path = CGPathCreateWithRoundedRect(rect, radius, radius, nullptr);
    UIBezierPath* shape = [UIBezierPath bezierPathWithCGPath:path];
    CGPathRelease(path);
    return shape;
}

UIImage* IconPicture(const ogplay::hal::IconImage& icon) {
    if (icon.rgba.empty()) return nil;
    NSData* bytes = [NSData dataWithBytes:icon.rgba.data() length:icon.rgba.size()];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)bytes);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef image = CGImageCreate(icon.width, icon.height, 8, 32, std::size_t{icon.width} * 4, space,
                                     static_cast<CGBitmapInfo>(kCGImageAlphaLast) | kCGBitmapByteOrder32Big, provider,
                                     nullptr, true, kCGRenderingIntentDefault);
    UIImage* picture = image ? [UIImage imageWithCGImage:image] : nil;
    CGImageRelease(image);
    CGColorSpaceRelease(space);
    CGDataProviderRelease(provider);
    return picture;
}
}  // namespace

// A launcher pill: key badge at the left, label halfway between the pill's centre and that of the room
// beside the badge.
@interface OGPlayDialogPill : UIControl
@property(nonatomic, copy) NSString* label;
@property(nonatomic) UIFont* font;
@property(nonatomic) BOOL destructive;
@property(nonatomic) BOOL showsKey;  // off where the label needs the room
@end

@implementation OGPlayDialogPill

- (void)setHighlighted:(BOOL)highlighted {
    [super setHighlighted:highlighted];
    [self setNeedsDisplay];
}

- (CGFloat)keyedWidth {
    return kKeyInset + kKeySize + kKeyGap + Styled(self.label, self.font, UIColor.whiteColor).size.width + kLabelInset;
}

- (BOOL)isAccessibilityElement {
    return YES;
}

- (UIAccessibilityTraits)accessibilityTraits {
    return UIAccessibilityTraitButton;
}

- (NSString*)accessibilityLabel {
    return self.label;
}

- (BOOL)accessibilityActivate {
    [self sendActionsForControlEvents:UIControlEventTouchUpInside];
    return YES;
}

- (void)drawRect:(CGRect)dirty {
    const CGRect pill = self.bounds;
    const bool lit = self.highlighted;
    UIColor* fill =
        self.destructive ? (lit ? Rgb(kDanger) : Rgb(0xffffff, kGlassAlpha)) : Rgb(lit ? kYellowLit : kYellow);
    UIColor* ink = self.destructive ? Rgb(lit ? kDangerInk : kInk) : Rgb(kYellowInk);
    UIColor* key = self.destructive ? Rgb(lit ? kDangerInk : kKey) : Rgb(kYellowInk);
    UIColor* key_ink = self.destructive ? Rgb(lit ? kDanger : kKeyInk) : Rgb(kYellow);

    [fill setFill];
    [Rounded(pill, CGRectGetHeight(pill) / 2) fill];

    CGFloat edge = 0, start = kLabelInset;
    if (self.showsKey) {
        const CGRect badge = CGRectMake(kKeyInset, CGRectGetMidY(pill) - kKeySize / 2, kKeySize, kKeySize);
        [key setFill];
        [[UIBezierPath bezierPathWithOvalInRect:badge] fill];
        const CGPoint center = CGPointMake(CGRectGetMidX(badge), CGRectGetMidY(badge));
        UIBezierPath* glyph = [UIBezierPath bezierPath];
        glyph.lineCapStyle = kCGLineCapRound;
        glyph.lineJoinStyle = kCGLineJoinRound;
        glyph.lineWidth = 2.4;
        [key_ink set];
        if (self.destructive) {  // power sign
            [glyph addArcWithCenter:CGPointMake(center.x, center.y + .5)
                             radius:6.4
                         startAngle:-55 * M_PI / 180
                           endAngle:235 * M_PI / 180
                          clockwise:YES];
            [glyph moveToPoint:CGPointMake(center.x, center.y - 7.5)];
            [glyph addLineToPoint:CGPointMake(center.x, center.y - .5)];
        } else {  // play: the game goes on
            [glyph moveToPoint:CGPointMake(center.x - 3.6, center.y - 5.4)];
            [glyph addLineToPoint:CGPointMake(center.x + 5.6, center.y)];
            [glyph addLineToPoint:CGPointMake(center.x - 3.6, center.y + 5.4)];
            [glyph closePath];
            [glyph fill];
        }
        [glyph stroke];
        edge = CGRectGetMaxX(badge);
        start = edge + kKeyGap;
    }

    NSAttributedString* text = Styled(self.label, self.font, ink);
    const CGSize size = text.size;
    const CGFloat width = std::min(std::ceil(size.width), CGRectGetMaxX(pill) - kLabelInset - start);
    const CGFloat center = (CGRectGetMidX(pill) + (edge + CGRectGetMaxX(pill)) / 2) / 2;
    const CGFloat left = std::max(start, center - width / 2);
    [text drawInRect:CGRectMake(left, CGRectGetMidY(pill) - size.height / 2, width, std::ceil(size.height))];
}

@end

@interface OGPlayDialogCard : UIView
@property(nonatomic) UIImage* icon;
@property(nonatomic) UIColor* glow;
@property(nonatomic) NSAttributedString* title;
@property(nonatomic) NSAttributedString* game;
@property(nonatomic) NSAttributedString* message;
@property(nonatomic) OGPlayDialogPill* cancel;
@property(nonatomic) OGPlayDialogPill* confirm;
@end

@implementation OGPlayDialogCard

- (CGFloat)headerHeight {
    return kIconSize - kIconInset * 2;
}

- (CGFloat)heightForWidth:(CGFloat)width {
    return kPadding * 2 + [self headerHeight] + kHeaderGap + WrappedHeight(self.message, width - kPadding * 2) +
           kPillTop + kPillHeight;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    const CGSize size = self.bounds.size;
    const CGFloat width = (size.width - kPadding * 2 - kPillGap) / 2;
    const CGFloat top = size.height - kPadding - kPillHeight;
    self.cancel.frame = CGRectMake(kPadding, top, width, kPillHeight);
    self.confirm.frame = CGRectMake(kPadding + width + kPillGap, top, width, kPillHeight);
    const BOOL keyed = std::max([self.cancel keyedWidth], [self.confirm keyedWidth]) <= width;
    self.cancel.showsKey = self.confirm.showsKey = keyed;
    self.layer.shadowPath = Rounded(self.bounds, kCardRadius).CGPath;
}

- (void)drawRect:(CGRect)dirty {
    CGContextRef context = UIGraphicsGetCurrentContext();
    const CGRect card = self.bounds;
    const CGPoint light = CGPointMake(kPadding + [self headerHeight] / 2, kPadding + [self headerHeight] / 2);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextSaveGState(context);
    [Rounded(card, kCardRadius) addClip];
    NSArray* night = @[ (__bridge id)Rgb(kCardTop).CGColor, (__bridge id)Rgb(kCardBottom).CGColor ];
    CGGradientRef gradient = CGGradientCreateWithColors(space, (__bridge CFArrayRef)night, nullptr);
    CGContextDrawLinearGradient(context, gradient, CGPointZero, CGPointMake(0, CGRectGetMaxY(card)), 0);
    CGGradientRelease(gradient);
    NSArray* rays = @[
        (__bridge id)[self.glow colorWithAlphaComponent:kGlowAlpha].CGColor,
        (__bridge id)[self.glow colorWithAlphaComponent:kGlowMidAlpha].CGColor,
        (__bridge id)[self.glow colorWithAlphaComponent:0].CGColor
    ];
    gradient = CGGradientCreateWithColors(space, (__bridge CFArrayRef)rays, nullptr);
    CGContextDrawRadialGradient(context, gradient, light, 0, light, CGRectGetWidth(card) * kGlowRadius, 0);
    CGGradientRelease(gradient);
    CGColorSpaceRelease(space);
    CGContextRestoreGState(context);
    [Rgb(0xffffff, kEdgeAlpha) setStroke];
    [Rounded(CGRectInset(card, .5, .5), kCardRadius - .5) stroke];

    CGFloat text_left = kPadding;
    if (self.icon) {
        [self.icon drawInRect:CGRectMake(kPadding - kIconInset, kPadding - kIconInset, kIconSize, kIconSize)];
        text_left += [self headerHeight] + 16;
    }
    const CGFloat text_width = CGRectGetWidth(card) - kPadding - text_left;
    const CGFloat title_height = std::ceil(self.title.size.height);
    const CGFloat game_height = self.game.length ? std::ceil(self.game.size.height) : 0;
    const CGFloat top = light.y - (title_height + (game_height > 0 ? game_height + 3 : 0)) / 2;
    [self.title drawInRect:CGRectMake(text_left, top, text_width, title_height)];
    if (game_height > 0) [self.game drawInRect:CGRectMake(text_left, top + title_height + 3, text_width, game_height)];

    const CGFloat width = CGRectGetWidth(card) - kPadding * 2;
    [self.message drawWithRect:CGRectMake(kPadding, kPadding + [self headerHeight] + kHeaderGap, width,
                                          WrappedHeight(self.message, width))
                       options:NSStringDrawingUsesLineFragmentOrigin
                       context:nil];
}

@end

// Covers the game window and keeps every touch from SDL's view below.
@interface OGPlayDialogOverlay : UIView
@property(nonatomic) OGPlayDialogCard* card;
@property(nonatomic, copy) void (^answer)(BOOL confirmed);
@end

@implementation OGPlayDialogOverlay

- (void)choose:(UIControl*)sender {
    self.answer(sender == self.card.confirm);
}

- (BOOL)accessibilityPerformEscape {
    self.answer(NO);
    return YES;
}

- (void)safeAreaInsetsDidChange {
    [super safeAreaInsetsDidChange];
    [self setNeedsLayout];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    const CGRect room =
        CGRectInset(UIEdgeInsetsInsetRect(self.bounds, self.safeAreaInsets), kWindowMargin, kWindowMargin);
    const CGFloat width = std::clamp(std::floor(CGRectGetWidth(room)), kMinCardWidth, kCardWidth);
    const CGFloat height = [self.card heightForWidth:width];
    const CGFloat scale =
        std::clamp(std::min(CGRectGetWidth(room) / width, CGRectGetHeight(room) / height), CGFloat(.4), CGFloat(1));
    self.card.transform = CGAffineTransformIdentity;
    self.card.frame = CGRectMake(std::round(CGRectGetMidX(room) - width / 2),
                                 std::round(CGRectGetMidY(room) - height / 2), width, height);
    self.card.transform = CGAffineTransformMakeScale(scale, scale);
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
}

@end

namespace ogplay::hal::ios {

bool ShowCloseDialog(UIWindow* window, const CloseConfirmation& text) {
    if (![NSThread isMainThread] || !window)
        throw std::logic_error("close dialog requires the UIKit owner and a window");
    @autoreleasepool {
        NSString* language = Text(text.language);
        OGPlayDialogCard* card = [[OGPlayDialogCard alloc] init];
        card.opaque = NO;
        card.contentMode = UIViewContentModeRedraw;
        card.icon = IconPicture(text.icon);
        card.glow = Rgb(GlowColor(text.icon.rgba));
        card.title = Styled(Text(text.title), RoundedFont(21, UIFontWeightHeavy, language), Rgb(kInk));
        card.game = Styled(Text(text.game_name), RoundedFont(14, UIFontWeightBold, language), Rgb(kMuted));
        card.message = Styled(Text(text.message), RoundedFont(15, UIFontWeightSemibold, language), Rgb(kSoft), 23);
        card.layer.shadowColor = UIColor.blackColor.CGColor;
        card.layer.shadowOpacity = .6F;
        card.layer.shadowRadius = 22;
        card.layer.shadowOffset = CGSizeMake(0, 14);

        OGPlayDialogOverlay* overlay = [[OGPlayDialogOverlay alloc] initWithFrame:window.bounds];
        overlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        overlay.backgroundColor = Rgb(kScrim, kScrimAlpha);
        overlay.accessibilityViewIsModal = YES;
        overlay.card = card;
        [overlay addSubview:card];
        // The drawn text, for VoiceOver.
        UIAccessibilityElement* spoken = [[UIAccessibilityElement alloc] initWithAccessibilityContainer:card];
        spoken.accessibilityLabel =
            [@[ card.title.string, card.game.string, card.message.string ] componentsJoinedByString:@"\n"];
        spoken.accessibilityFrameInContainerSpace = CGRectMake(0, 0, kMinCardWidth, kPadding + [card headerHeight]);

        __block bool confirmed = false;
        __block bool answered = false;
        overlay.answer = ^(BOOL value) {
            if (answered) return;
            confirmed = value;
            answered = true;
        };
        const auto pill = [&](std::string_view label, bool destructive) {
            OGPlayDialogPill* view = [[OGPlayDialogPill alloc] init];
            view.opaque = NO;
            view.contentMode = UIViewContentModeRedraw;
            view.label = Text(label);
            view.font = RoundedFont(16, UIFontWeightHeavy, language);
            view.destructive = destructive;
            [view addTarget:overlay action:@selector(choose:) forControlEvents:UIControlEventTouchUpInside];
            [card addSubview:view];
            return view;
        };
        card.cancel = pill(text.cancel_label, false);
        card.confirm = pill(text.confirm_label, true);
        card.accessibilityElements = @[ spoken, card.cancel, card.confirm ];

        // Above every view the window presents, among them the direct presentation layer.
        [window addSubview:overlay];
        [overlay layoutIfNeeded];
        overlay.alpha = 0;
        [UIView animateWithDuration:.18
                              delay:0
                            options:UIViewAnimationOptionAllowUserInteraction
                         animations:^{
                             overlay.alpha = 1;
                         }
                         completion:nil];
        if (!UIAccessibilityIsReduceMotionEnabled()) {
            CABasicAnimation* rise = [CABasicAnimation animationWithKeyPath:@"transform.translation.y"];
            rise.fromValue = @14;
            rise.toValue = @0;
            rise.additive = YES;
            rise.duration = .26;
            rise.timingFunction = [CAMediaTimingFunction functionWithControlPoints:.2F:.8F:.2F:1];
            [card.layer addAnimation:rise forKey:@"rise"];
        }
        UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, spoken);

        while (!answered) {
            @autoreleasepool {
                [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode beforeDate:NSDate.distantFuture];
            }
        }
        [overlay removeFromSuperview];
        UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, nil);
        return confirmed;
    }
}

bool ShowCloseDialog(SDL_Window* window, const CloseConfirmation& text) {
    return ShowCloseDialog((__bridge UIWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                                      SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr),
                           text);
}

}  // namespace ogplay::hal::ios
