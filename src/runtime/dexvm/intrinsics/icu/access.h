#pragma once
#include "runtime.h"
#include "shared.h"
#include <array>
#include <cstring>
#include <string>
#include <unicode/ustring.h>

namespace ogplay::runtime::dexvm::intrinsics::icu {
template <class Peer, auto Close, class T>
std::shared_ptr<Peer> MakePeer(T* raw) {
    std::unique_ptr<T, decltype(Close)> value(raw, Close);
    return std::make_shared<Peer>(std::move(value));
}

inline std::u16string_view Text(IntrinsicContext& c, std::size_t i) {
    return c.vm.Model().StringChars(IntrinsicCall(c).NonNullRef(i, "text"));
}

inline const UChar* Units(std::u16string_view s) {
    return reinterpret_cast<const UChar*>(s.data());
}

inline VmValue String(Interpreter& vm, const UChar* p, std::int32_t n) {
    return VmValue::Ref(vm.Model().NewString({reinterpret_cast<const char16_t*>(p), static_cast<std::size_t>(n)}));
}

template <class Read>
std::u16string Buffer(const char* operation, Read read) {
    UErrorCode status = U_ZERO_ERROR;
    auto n = read(nullptr, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR) CheckIcu(operation, status);
    status = U_ZERO_ERROR;
    std::u16string result(static_cast<std::size_t>(n) + 1, u'\0');
    n = read(reinterpret_cast<UChar*>(result.data()), static_cast<std::int32_t>(result.size()), &status);
    CheckIcu(operation, status);
    result.resize(static_cast<std::size_t>(n));
    return result;
}

inline VmValue Call(Interpreter& vm, VmObjectRef receiver, const char* owner, const char* name, const char* sig,
                    std::vector<VmValue> args = {}) {
    auto type = owner ? vm.Linker().ResolveDescriptor(owner) : vm.Model().ObjectClass(receiver);
    std::optional<VmMethodId> method;
    if (owner)
        method = vm.Linker().FindDirectMethod(type, name, sig);
    else if (auto slot = vm.Linker().FindVtableIndex(type, name, sig))
        method = vm.Linker().Class(type).vtable[*slot];
    if (!method) method = vm.Linker().FindDirectMethod(type, name, sig);
    if (!method) throw DexVmError{DexVmErrorReason::unresolved_reference, name};
    if (receiver.IsValid()) args.insert(args.begin(), VmValue::Ref(receiver));
    auto outcome = vm.Call(*method, args);
    if (outcome.exception.IsValid())
        throw VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                          outcome.exception};
    return outcome.value;
}

inline VmObjectRef New(Interpreter& vm, const char* owner, const char* sig, std::vector<VmValue> args) {
    std::vector<VmObjectRef> refs;
    for (auto v : args)
        if (v.kind == VmValue::Kind::ref) refs.push_back(v.ref);
    auto roots = vm.ProtectReferences(refs);
    auto object = vm.NewIntrinsicInstance(owner);
    auto root = vm.ProtectReferences(std::array{object});
    Call(vm, object, owner, "<init>", sig, std::move(args));
    return object;
}

inline void Field(Interpreter& vm, VmObjectRef object, const char* name, const char* sig, VmValue value) {
    auto id = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(object), name, sig);
    if (!id) throw DexVmError{DexVmErrorReason::unresolved_reference, name};
    auto& slot = vm.Model().InstanceSlots(object)[vm.Linker().Field(*id).slot];
    slot = value.kind == VmValue::Kind::ref ? Slot{value.ref.Value(), SlotTag::ref}
                                            : Slot{static_cast<std::uint32_t>(value.AsInt()), SlotTag::cat1};
}

inline VmObjectRef Strings(Interpreter& vm, const std::vector<std::u16string>& strings) {
    auto array = vm.Model().NewObjectArray(vm.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                           vm.Linker().ResolveDescriptor("Ljava/lang/String;"),
                                           static_cast<JniSize>(strings.size()));
    auto root = vm.ProtectReferences(std::array{array});
    for (std::size_t i = 0; i < strings.size(); ++i)
        vm.Model().SetObjectElement(array, static_cast<JniSize>(i), vm.Model().NewString(strings[i]));
    return array;
}

inline VmObjectRef Array(Interpreter& vm, const char* type, JniPrimitiveKind kind, std::size_t size) {
    return vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor(type), kind, static_cast<JniSize>(size));
}

template <class T>
std::span<T> Elements(Interpreter& vm, VmObjectRef ref) {
    if (!ref.IsValid()) throw VmJavaThrow{"Ljava/lang/NullPointerException;", "array == null"};
    auto b = vm.Model().PrimitiveArrayBytes(ref);
    return {reinterpret_cast<T*>(b.data()), b.size() / sizeof(T)};
}

inline void Bind(IntrinsicClassBuilder& b, const CoreIntrinsicServices& services, const char* name, const char* sig,
                 IntrinsicHandler handler, std::uint32_t flags = kAccPrivate | kAccStatic | kAccNative) {
    b.StaticMethod(
        name, sig,
        [provider = services.icu_common_data, handler = std::move(handler)](IntrinsicContext& c) {
            c.vm.ICU().Initialize(provider);
            return handler(c);
        },
        flags);
}

void AddNormalizer(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddCharacter(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddLocale(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddTimeZoneNames(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddDecimal(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddPattern(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddMatcher(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
void AddConverter(IntrinsicClassBuilder&, const CoreIntrinsicServices&);
}  // namespace ogplay::runtime::dexvm::intrinsics::icu
