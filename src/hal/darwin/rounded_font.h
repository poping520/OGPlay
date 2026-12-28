#pragma once

#import <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#endif

// The system's rounded face for OGPlay's own pictures: the close dialogs and the key hints.
namespace ogplay::hal::darwin {

#if TARGET_OS_IPHONE
using SystemFont = UIFont;
using SystemFontWeight = UIFontWeight;
#else
using SystemFont = NSFont;
using SystemFontWeight = NSFontWeight;
#endif

// The rounded face has no CJK: name the face of the text's language, so kanji and Traditional Chinese are not drawn
// with Simplified Chinese glyph forms.
inline SystemFont* RoundedFont(const CGFloat size, const SystemFontWeight weight, NSString* language) {
    NSString* cjk = @"PingFang SC";
    if ([language hasPrefix:@"zh-TW"]) cjk = @"PingFang TC";
    if ([language hasPrefix:@"ja"]) cjk = @"Hiragino Sans";
    if ([language hasPrefix:@"ko"]) cjk = @"Apple SD Gothic Neo";
    SystemFont* base = [SystemFont systemFontOfSize:size weight:weight];
#if TARGET_OS_IPHONE
    UIFontDescriptor* rounded = [base.fontDescriptor fontDescriptorWithDesign:UIFontDescriptorSystemDesignRounded];
    if (!rounded) rounded = base.fontDescriptor;
    UIFontDescriptor* fallback = [UIFontDescriptor fontDescriptorWithFontAttributes:@{
        UIFontDescriptorFamilyAttribute : cjk,
        UIFontDescriptorTraitsAttribute : @{UIFontWeightTrait : @(weight)},
    }];
    rounded = [rounded fontDescriptorByAddingAttributes:@{UIFontDescriptorCascadeListAttribute : @[ fallback ]}];
#else
    NSFontDescriptor* rounded = [base.fontDescriptor fontDescriptorWithDesign:NSFontDescriptorSystemDesignRounded];
    if (!rounded) rounded = base.fontDescriptor;
    NSFontDescriptor* fallback = [NSFontDescriptor fontDescriptorWithFontAttributes:@{
        NSFontFamilyAttribute : cjk,
        NSFontTraitsAttribute : @{NSFontWeightTrait : @(weight)},
    }];
    rounded = [rounded fontDescriptorByAddingAttributes:@{NSFontCascadeListAttribute : @[ fallback ]}];
#endif
    SystemFont* font = [SystemFont fontWithDescriptor:rounded size:size];
    return font ? font : base;
}

}  // namespace ogplay::hal::darwin
