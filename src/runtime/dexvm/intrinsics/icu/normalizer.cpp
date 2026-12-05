// API19 libcore_icu_NativeNormalizer.cpp, using the same ICU51 normalization modes.
#include "access.h"
#include <unicode/unorm.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
void AddNormalizer(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services) {
    Bind(b, services, "normalizeImpl", "(Ljava/lang/String;I)Ljava/lang/String;", [](IntrinsicContext& c) {
        auto text = Text(c, 0);
        auto mode = static_cast<UNormalizationMode>(c.arguments[1].AsInt());
        auto result = Buffer("unorm_normalize", [&](UChar* p, int32_t n, UErrorCode* status) {
            return unorm_normalize(Units(text), static_cast<int32_t>(text.size()), mode, 0, p, n, status);
        });
        return VmValue::Ref(c.vm.Model().NewString(result));
    });
    Bind(b, services, "isNormalizedImpl", "(Ljava/lang/String;I)Z", [](IntrinsicContext& c) {
        auto text = Text(c, 0);
        UErrorCode status = U_ZERO_ERROR;
        auto result = unorm_isNormalized(Units(text), static_cast<int32_t>(text.size()),
                                         static_cast<UNormalizationMode>(c.arguments[1].AsInt()), &status);
        CheckIcu("unorm_isNormalized", status);
        return VmValue::Int(result);
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
