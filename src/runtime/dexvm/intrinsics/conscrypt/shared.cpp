#include "shared.h"

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
std::vector<unsigned char> Bytes(Call& c, VmObjectRef a) {
    if (!a.IsValid()) Fail("Ljava/lang/NullPointerException;", "array == null");
    auto data = c.vm.Model().ReadByteRegion(a, 0, c.vm.Model().ArrayLength(a));
    auto* p = reinterpret_cast<const unsigned char*>(data.data());
    return {p, p + data.size()};
}

std::vector<unsigned char> Encoding(Call& c, VmObjectRef a, const char* type, bool empty) {
    if (!a.IsValid()) Fail("Ljava/lang/NullPointerException;", "array == null");
    auto size = c.vm.Model().ArrayLength(a);
    if ((!empty && !size) || size > static_cast<int>(kMaxEncoding))
        Fail(type, empty ? "encoded value exceeds 1 MiB limit" : "invalid encoded key length (limit 1 MiB)");
    return Bytes(c, a);
}

VmObjectRef ByteArray(Call& c, std::span<const unsigned char> bytes) {
    auto a = c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte,
                                            static_cast<JniSize>(bytes.size()));
    if (!bytes.empty()) c.vm.Model().WriteByteRegion(a, 0, std::as_bytes(bytes));
    return a;
}

VmObjectRef ByteArrays(Call& c, const std::vector<std::vector<std::byte>>& arrays) {
    auto a = c.vm.Model().NewObjectArray(c.vm.Linker().ResolveDescriptor("[[B"), c.vm.Linker().ResolveDescriptor("[B"),
                                         static_cast<JniSize>(arrays.size()));
    const auto roots = c.vm.ProtectReferences(std::array{a});
    for (std::size_t i = 0; i < arrays.size(); ++i) {
        auto& data = arrays[i];
        c.vm.Model().SetObjectElement(a, static_cast<JniSize>(i),
                                      ByteArray(c, {reinterpret_cast<const unsigned char*>(data.data()), data.size()}));
    }
    return a;
}

void Range(Call& c, VmObjectRef a, int offset, int count) {
    if (!a.IsValid()) Fail("Ljava/lang/NullPointerException;", "array == null");
    const int size = c.vm.Model().ArrayLength(a);
    if (offset < 0 || count < 0 || offset > size || count > size - offset)
        Fail("Ljava/lang/ArrayIndexOutOfBoundsException;", "invalid array range");
}

void Write(Call& c, VmObjectRef a, int offset, std::span<const unsigned char> bytes) {
    Range(c, a, offset, static_cast<int>(bytes.size()));
    if (!bytes.empty()) c.vm.Model().WriteByteRegion(a, offset, std::as_bytes(bytes));
}

std::string Text(Call& c, VmObjectRef a, const char* message) {
    if (!a.IsValid()) Fail("Ljava/lang/NullPointerException;", message);
    return c.vm.StringUtf8(a);
}

VmValue Direct(Call& c, const char* owner, const char* name, const char* signature, std::vector<VmValue> args) {
    auto type = c.vm.Linker().ResolveDescriptor(owner);
    auto method = c.vm.Linker().FindDirectMethod(type, name, signature);
    if (!method) throw DexVmError(DexVmErrorReason::unresolved_reference, name);
    auto result = c.vm.Call(*method, args);
    if (result.exception.IsValid())
        throw VmJavaThrow{c.vm.Linker().Class(result.exception_class).descriptor, result.exception_message,
                          result.exception};
    return result.value;
}

std::int64_t Millis(Call& c) {
    return Direct(c, "Ljava/lang/System;", "currentTimeMillis", "()J", {}).AsLong();
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
