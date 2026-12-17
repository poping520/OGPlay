#pragma once
#include "catalog.h"
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include "ogplay/video/media_codec.h"
#include <cstring>

namespace ogplay::runtime::android_intrinsics::media {
using Call = dx::IntrinsicContext;
using Value = dx::VmValue;
using Ref = dx::VmObjectRef;
constexpr auto pub = dx::kAccPublic | dx::kAccNative;
constexpr auto priv = dx::kAccPrivate | dx::kAccNative;
constexpr auto pubFinal = pub | dx::kAccFinal;
constexpr auto privFinal = priv | dx::kAccFinal;
constexpr auto stateError = "Ljava/lang/IllegalStateException;";
constexpr auto argumentError = "Ljava/lang/IllegalArgumentException;";
constexpr auto ioError = "Ljava/io/IOException;";

inline void Require(bool condition, const char* error = stateError) {
    if (!condition) throw dx::VmJavaThrow{error, "invalid media state or argument"};
}

inline void Missing(Call& c, const std::string& what) {
    if (auto ledger = c.vm.Ledger()) ledger->RecordUnimplemented("dexvm.media." + what, 0);
}

inline void Init(dx::IntrinsicClassBuilder& builder) {
    builder.MergesBootClass();
    builder.StaticMethod("native_init", "()V", [](Call&) { return Value::Void(); }, privFinal | dx::kAccStatic);
}

inline void SetOwner(Call& c, const Context& context, std::shared_ptr<DexVmAndroidContext::MediaNative> owner) {
    auto id = c.receiver.Value();
    if (auto node = context->media_natives.extract(id); node) node.mapped()->Retire();
    auto field = c.vm.Linker().FindFieldRecursive(c.vm.Model().ObjectClass(c.receiver), "mNativeContext", "I").value();
    c.vm.Model().InstanceSlots(c.receiver)[c.vm.Linker().Field(field).slot] = {owner ? id : 0U, dx::SlotTag::cat1};
    if (owner) context->media_natives.emplace(id, std::move(owner));
}

template <class T>
std::shared_ptr<T> Get(Call& c, const Context& context) {
    auto it = context->media_natives.find(c.receiver.Value());
    Require(it != context->media_natives.end());
    return std::static_pointer_cast<T>(it->second);
}

template <class F>
void Blocking(Call& c, F work) {
    auto& lock = c.vm.ExecutionLock();
    auto depth = lock.ReleaseForBlocking();
    try {
        work();
    } catch (...) {
        lock.ReacquireAfterBlocking(depth);
        throw;
    }
    lock.ReacquireAfterBlocking(depth);
}

Value FormatMap(dx::Interpreter&, const video::MediaFormat&);
video::MediaFormat ReadFormat(Call&);
Ref DirectBuffer(dx::Interpreter&, int);
}  // namespace ogplay::runtime::android_intrinsics::media
