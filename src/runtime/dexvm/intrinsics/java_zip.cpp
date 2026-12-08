#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay_zlib.h"

#include "catalog.h"
#include "zip/natives.h"

namespace ogplay::runtime::dexvm::intrinsics {
namespace {
using Checksum = uLong (*)(uLong, const Bytef*, uInt);

IntrinsicClassDecl DeclareChecksumNatives(const char* owner, Checksum update, const char* byte_signature) {
    auto b = IntrinsicClassBuilder::Class(owner);
    b.MergesBootClass();
    constexpr auto native = kAccPrivate | kAccNative;
    b.DirectMethod(
        "updateImpl", "([BIIJ)J",
        [update](IntrinsicContext& c) {
            IntrinsicCall call(c);
            auto bytes = zip::Bytes(c, 0, call.Int(1), call.Int(2));
            auto value = static_cast<std::uint32_t>(call.Long(3));
            // Empty input must retain the previous value: a null zlib buffer resets it.
            while (!bytes.empty()) {
                const auto count = std::min<std::size_t>(bytes.size(), 4096);
                value = static_cast<std::uint32_t>(
                    update(value, reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(count)));
                bytes = bytes.subspan(count);
            }
            return VmValue::Long(value);
        },
        native);
    b.DirectMethod(
        "updateByteImpl", byte_signature,
        [update](IntrinsicContext& c) {
            IntrinsicCall call(c);
            const auto byte = static_cast<Bytef>(call.Int(0));
            return VmValue::Long(
                static_cast<std::uint32_t>(update(static_cast<std::uint32_t>(call.Long(1)), &byte, 1)));
        },
        native);
    return std::move(b).Build();
}
}  // namespace

void AppendJavaUtilZip(std::vector<IntrinsicClassDecl>& catalog) {
    catalog.push_back(DeclareChecksumNatives("Ljava/util/zip/CRC32;", crc32, "(BJ)J"));
    catalog.push_back(DeclareChecksumNatives("Ljava/util/zip/Adler32;", adler32, "(IJ)J"));
    catalog.push_back(zip::Declare_java_util_zip_Deflater_Natives());
    catalog.push_back(zip::Declare_java_util_zip_Inflater_Natives());
}
}  // namespace ogplay::runtime::dexvm::intrinsics
