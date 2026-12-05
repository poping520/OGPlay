#include "catalog.h"
#include "icu/access.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics {
IntrinsicClassDecl Declare_java_util_regex_Pattern_Natives(const CoreIntrinsicServices& services) {
    auto builder = IntrinsicClassBuilder::Class("Ljava/util/regex/Pattern;");
    builder.MergesBootClass();
    icu::AddPattern(builder, services);
    return std::move(builder).Build();
}

IntrinsicClassDecl Declare_java_util_regex_Matcher_Natives(const CoreIntrinsicServices& services) {
    auto builder = IntrinsicClassBuilder::Class("Ljava/util/regex/Matcher;");
    builder.MergesBootClass();
    icu::AddMatcher(builder, services);
    return std::move(builder).Build();
}
}  // namespace ogplay::runtime::dexvm::intrinsics
