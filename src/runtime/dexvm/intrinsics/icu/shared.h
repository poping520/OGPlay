#pragma once

#include <unicode/utypes.h>

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics::icu {
void CheckIcu(const char* operation, UErrorCode status);
void AddBreakIterator(IntrinsicClassBuilder& builder, const CoreIntrinsicServices& services);
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
