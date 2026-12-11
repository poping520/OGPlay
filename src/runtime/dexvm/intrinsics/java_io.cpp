// DVM-80: API-family translation unit. Physical consolidation only.

// ---- migrated from java_io_EOFException.cpp ----
#include "catalog.h"
#include "shared.h"

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics {
using namespace detail;

}  // namespace ogplay::runtime::dexvm::intrinsics

// ---- migrated from java_io_files.cpp ----
#include "catalog.h"
#include "shared.h"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/dexvm/reflection.h"

namespace ogplay::runtime::dexvm::intrinsics {

void AppendJavaIoFiles(std::vector<IntrinsicClassDecl>& catalog) {
    auto block_guard = IntrinsicClassBuilder::Class("Ldalvik/system/BlockGuard;");
    block_guard.MergesBootClass();
    block_guard.StaticMethod(
        "getThreadPolicy", "()Ldalvik/system/BlockGuard$Policy;",
        [](IntrinsicContext& call) {
            const auto type = call.vm.Linker().ResolveDescriptor("Ldalvik/system/BlockGuard;");
            const auto field =
                call.vm.Linker().FindFieldRecursive(type, "LAX_POLICY", "Ldalvik/system/BlockGuard$Policy;");
            if (!field) throw DexVmError{DexVmErrorReason::internal_invariant, "BlockGuard.LAX_POLICY is unavailable"};
            const auto& linked = call.vm.Linker().Field(*field);
            return VmValue::Ref(VmObjectRef(call.vm.Linker().Class(linked.owner).static_storage[linked.slot]));
        },
        kAccPublic | kAccStatic);
    catalog.push_back(std::move(block_guard).Build());
    auto file = IntrinsicClassBuilder::Class("Ljava/io/File;");
    file.MergesBootClass();
    file.StaticMethod(
        "listImpl", "(Ljava/lang/String;)[Ljava/lang/String;",
        [](IntrinsicContext& call) {
            const auto entries = call.vm.IO().List(call.vm.StringUtf8(call.arguments[0].ref));
            if (!entries) return VmValue::Ref(VmObjectRef{});
            const auto array = call.vm.Model().NewObjectArray(call.vm.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                              call.vm.Linker().ResolveDescriptor("Ljava/lang/String;"),
                                                              static_cast<JniSize>(entries->size()));
            const auto root = call.vm.ProtectReferences(std::array{array});
            for (std::size_t i = 0; i < entries->size(); ++i)
                call.vm.Model().SetObjectElement(array, static_cast<JniSize>(i), call.vm.NewStringUtf8((*entries)[i]));
            return VmValue::Ref(array);
        },
        kAccPrivate | kAccStatic | kAccNative);
    for (const auto* name : {"readlink", "realpath"}) {
        file.StaticMethod(
            name, "(Ljava/lang/String;)Ljava/lang/String;",
            [](IntrinsicContext& call) { return VmValue::Ref(call.arguments[0].ref); },
            kAccPrivate | kAccStatic | kAccNative);
    }
    file.StaticMethod(
        "setLastModifiedImpl", "(Ljava/lang/String;J)Z",
        [](IntrinsicContext& call) {
            try {
                call.vm.IO().SetLastModified(call.vm.StringUtf8(call.arguments[0].ref), call.arguments[1].AsLong());
                return VmValue::Int(1);
            } catch (const IoRuntimeError&) {
                return VmValue::Int(0);
            }
        },
        kAccPrivate | kAccStatic | kAccNative);
    catalog.push_back(std::move(file).Build());
}
}  // namespace ogplay::runtime::dexvm::intrinsics

// ---- migrated from java_io_IOException.cpp ----
#include "catalog.h"
#include "shared.h"

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics {
using namespace detail;

}  // namespace ogplay::runtime::dexvm::intrinsics

// ---- migrated from java_io_Serializable.cpp ----
#include "catalog.h"
#include "shared.h"

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics {
using namespace detail;

}  // namespace ogplay::runtime::dexvm::intrinsics

// ---- migrated from java_io_streams.cpp ----
#include "catalog.h"
#include "shared.h"

#include <utility>
#include <vector>

#include "ogplay/runtime/dexvm/access_flags.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/reflection.h"

namespace ogplay::runtime::dexvm::intrinsics {
IntrinsicClassDecl Declare_java_io_ObjectStreamClass_Natives() {
    auto b = IntrinsicClassBuilder::Class("Ljava/io/ObjectStreamClass;");
    b.MergesBootClass();
    b.StaticMethod(
        "getConstructorId", "(Ljava/lang/Class;)J",
        [](IntrinsicContext& c) {
            const auto type = c.vm.Model().ClassOfClassObject(IntrinsicCall(c).NonNullRef(0, "class"));
            return VmValue::Long(c.vm.Reflection().SerializationConstructor(type));
        },
        kAccPrivate | kAccNative);
    b.StaticMethod(
        "newInstance", "(Ljava/lang/Class;J)Ljava/lang/Object;",
        [](IntrinsicContext& c) {
            const auto type = c.vm.Model().ClassOfClassObject(IntrinsicCall(c).NonNullRef(0, "class"));
            return VmValue::Ref(c.vm.Reflection().NewSerializationInstance(type, c.arguments[1].AsLong()));
        },
        kAccPrivate | kAccNative);
    for (const auto& [name, signature] :
         std::array{std::pair{"getConstructorSignature", "(Ljava/lang/reflect/Constructor;)Ljava/lang/String;"},
                    std::pair{"getMethodSignature", "(Ljava/lang/reflect/Method;)Ljava/lang/String;"},
                    std::pair{"getFieldSignature", "(Ljava/lang/reflect/Field;)Ljava/lang/String;"}}) {
        b.StaticMethod(
            name, signature,
            [](IntrinsicContext& c) {
                const auto descriptor = c.vm.Reflection().MemberDescriptor(IntrinsicCall(c).NonNullRef(0, "member"));
                return VmValue::Ref(c.vm.NewStringUtf8(descriptor));
            },
            kAccNative);
    }
    b.StaticMethod(
        "hasClinit", "(Ljava/lang/Class;)Z",
        [](IntrinsicContext& c) {
            const auto type = c.vm.Model().ClassOfClassObject(IntrinsicCall(c).NonNullRef(0, "class"));
            c.vm.Linker().EnsureClassLinked(type);
            const auto initialized = c.vm.EnsureClassInitialized(type);  // JNI GetStaticMethodID initializes the class.
            if (initialized.exception.IsValid()) {
                return VmValue::Int(0);  // AOSP clears lookup/init exceptions.
            }
            return VmValue::Int(c.vm.Linker().FindDirectMethod(type, "<clinit>", "()V").has_value());
        },
        kAccPrivate | kAccNative);
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_java_io_ObjectOutputStream_Natives() {
    auto b = IntrinsicClassBuilder::Class("Ljava/io/ObjectOutputStream;");
    b.MergesBootClass();
    b.UnimplementedStatic("getFieldL",
                          "(Ljava/lang/Object;Ljava/lang/Class;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;",
                          kAccPrivate | kAccNative);
    return std::move(b).Build();
}

void AppendJavaIoStreams(std::vector<IntrinsicClassDecl>& catalog) {
    catalog.push_back(Declare_java_io_ObjectOutputStream_Natives());
    catalog.push_back(Declare_java_io_ObjectStreamClass_Natives());
}
}  // namespace ogplay::runtime::dexvm::intrinsics

// ---- migrated from java_io_UnsupportedEncodingException.cpp ----
#include "catalog.h"
#include "shared.h"

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

namespace ogplay::runtime::dexvm::intrinsics {
using namespace detail;

}  // namespace ogplay::runtime::dexvm::intrinsics
