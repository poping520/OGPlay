#pragma once

#include <span>

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics::zip {
// Rooted synchronous byte[] access under the VM lock, with Java range exceptions.
std::span<std::byte> Bytes(IntrinsicContext& context, std::size_t array_index, std::int32_t offset, std::int32_t count);
IntrinsicClassDecl Declare_java_util_zip_Deflater_Natives();
IntrinsicClassDecl Declare_java_util_zip_Inflater_Natives();
}  // namespace ogplay::runtime::dexvm::intrinsics::zip
