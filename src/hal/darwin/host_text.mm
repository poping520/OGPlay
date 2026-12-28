#include "ogplay/hal/host_text.h"
#include "rounded_font.h"

#import <CoreText/CoreText.h>

#include <cmath>
#include <memory>
#include <stdexcept>

namespace ogplay::hal {
namespace {

struct Release {
    void operator()(const void* object) const { CFRelease(object); }
};

NSString* Text(const std::string_view value) {
    return [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
}

}  // namespace

TextMask RasterizeHostText(const std::string_view text, const float size, const TextWeight weight,
                           const std::string_view language) {
    @autoreleasepool {
        NSString* string = Text(text);
        if (string == nil) throw std::invalid_argument("host text is not UTF-8");
#if TARGET_OS_IPHONE
        const UIFontWeight face = weight == TextWeight::heavy ? UIFontWeightHeavy : UIFontWeightSemibold;
#else
        const NSFontWeight face = weight == TextWeight::heavy ? NSFontWeightHeavy : NSFontWeightSemibold;
#endif
        // UIFont and NSFont are toll-free bridged to CTFont. A bitmap context's first fill colour is opaque black,
        // which an alpha-only bitmap keeps as coverage.
        NSAttributedString* styled = [[NSAttributedString alloc]
            initWithString:string
                attributes:@{
                    (__bridge NSString*)kCTFontAttributeName : darwin::RoundedFont(size, face, Text(language)),
                }];
        const std::unique_ptr<const __CTLine, Release> line(
            CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)styled));
        if (!line) throw std::runtime_error("CTLineCreateWithAttributedString failed");
        CGFloat ascent{}, descent{};
        const double advance = CTLineGetTypographicBounds(line.get(), &ascent, &descent, nullptr);
        const auto padding = static_cast<std::int32_t>(std::ceil(size * .15F)) + 1;
        TextMask mask;
        mask.origin = padding;
        mask.baseline = static_cast<std::int32_t>(std::ceil(ascent)) + padding;
        mask.advance = static_cast<float>(advance);
        mask.width = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::ceil(advance)) + 2 * padding);
        mask.height =
            static_cast<std::uint32_t>(mask.baseline + static_cast<std::int32_t>(std::ceil(descent)) + padding);
        mask.coverage.resize(static_cast<std::size_t>(mask.width) * mask.height);
        const std::unique_ptr<CGContext, Release> context(
            CGBitmapContextCreate(mask.coverage.data(), mask.width, mask.height, 8, mask.width, nullptr,
                                  static_cast<CGBitmapInfo>(kCGImageAlphaOnly)));
        if (!context) throw std::runtime_error("CGBitmapContextCreate failed for host text");
        CGContextSetTextPosition(context.get(), mask.origin,
                                 static_cast<CGFloat>(mask.height) - static_cast<CGFloat>(mask.baseline));
        CTLineDraw(line.get(), context.get());
        return mask;
    }
}

}  // namespace ogplay::hal
