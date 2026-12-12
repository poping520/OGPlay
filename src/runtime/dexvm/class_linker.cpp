#include "class_linker_internal.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/base/json.h"
#include "ogplay/loader/apk.h"
#include <set>
#include <limits>
#include <cmath>
#include <bit>
#include "ogplay/base/text.h"

namespace ogplay::runtime::dexvm {
LinkedAnnotationValue::LinkedAnnotationValue() = default;

[[noreturn]] void Fail(const DexVmErrorReason reason, std::string message) {
    throw DexVmError(reason, std::move(message));
}

[[nodiscard]] std::string Ascii(const loader::DexString& value) {
    std::string result;
    result.reserve(value.value.size());
    for (const auto unit : value.value) {
        if (unit > 0x7f) {
            // Member and type names in the supported titles are ASCII;
            // anything else is preserved via UTF-16 escape formatting.
            result += "\\u";
            constexpr char digits[] = "0123456789abcdef";
            result += digits[(unit >> 12) & 0xf];
            result += digits[(unit >> 8) & 0xf];
            result += digits[(unit >> 4) & 0xf];
            result += digits[unit & 0xf];
            continue;
        }
        result.push_back(static_cast<char>(unit));
    }
    return result;
}

LinkedAnnotationValue ConvertAnnotationValue(const loader::DexImage& image, const loader::DexAnnotationValue& source);

LinkedAnnotationValue ConvertAnnotationValue(const loader::DexImage& image, const loader::DexAnnotationValue& source) {
    LinkedAnnotationValue value;
    switch (source.kind) {
    case loader::DexAnnotationValueKind::byte_value:
        value.kind = LinkedAnnotationValue::Kind::byte_value;
        value.integral = source.integral;
        break;
    case loader::DexAnnotationValueKind::short_value:
        value.kind = LinkedAnnotationValue::Kind::short_value;
        value.integral = source.integral;
        break;
    case loader::DexAnnotationValueKind::char_value:
        value.kind = LinkedAnnotationValue::Kind::char_value;
        value.integral = source.integral;
        break;
    case loader::DexAnnotationValueKind::int_value:
        value.kind = LinkedAnnotationValue::Kind::int_value;
        value.integral = source.integral;
        break;
    case loader::DexAnnotationValueKind::long_value:
        value.kind = LinkedAnnotationValue::Kind::long_value;
        value.integral = source.integral;
        break;
    case loader::DexAnnotationValueKind::float_value:
        value.kind = LinkedAnnotationValue::Kind::float_value;
        value.floating = source.floating;
        break;
    case loader::DexAnnotationValueKind::double_value:
        value.kind = LinkedAnnotationValue::Kind::double_value;
        value.floating = source.floating;
        break;
    case loader::DexAnnotationValueKind::boolean_value:
        value.kind = LinkedAnnotationValue::Kind::boolean_value;
        value.integral = source.integral;
        break;
    case loader::DexAnnotationValueKind::string_index:
        value.kind = LinkedAnnotationValue::Kind::string_value;
        value.text = image.strings[source.index].value;
        break;
    case loader::DexAnnotationValueKind::type_index:
        value.kind = LinkedAnnotationValue::Kind::type_descriptor;
        value.descriptor = image.types[source.index].descriptor;
        break;
    case loader::DexAnnotationValueKind::enum_field_index: {
        const auto& field = image.fields[source.index];
        value.kind = LinkedAnnotationValue::Kind::enum_constant;
        value.descriptor = image.types[field.class_type_index].descriptor;
        value.name = Ascii(image.strings[field.name_string_index]);
        break;
    }
    case loader::DexAnnotationValueKind::array:
        value.kind = LinkedAnnotationValue::Kind::array;
        value.values.reserve(source.values.size());
        for (const auto& item : source.values) {
            value.values.push_back(ConvertAnnotationValue(image, item));
        }
        break;
    case loader::DexAnnotationValueKind::annotation:
        value.kind = LinkedAnnotationValue::Kind::annotation;
        value.nested_type = image.types[source.nested_type_index].descriptor;
        value.nested_elements.reserve(source.nested_elements.size());
        for (const auto& element : source.nested_elements) {
            value.nested_elements.emplace_back(Ascii(image.strings[element.name_string_index]),
                                               ConvertAnnotationValue(image, element.value));
        }
        break;
    case loader::DexAnnotationValueKind::null_reference:
        value.kind = LinkedAnnotationValue::Kind::null_reference;
        break;
    default: value.kind = LinkedAnnotationValue::Kind::unsupported; break;
    }
    return value;
}

[[nodiscard]] LinkedAnnotation ConvertAnnotation(const loader::DexImage& image, const DexUnitId unit,
                                                 const loader::DexRuntimeAnnotation& source) {
    LinkedAnnotation annotation;
    annotation.type_descriptor = image.types[source.type_index].descriptor;
    annotation.dex_unit = unit;
    annotation.elements.reserve(source.elements.size());
    for (const auto& element : source.elements) {
        annotation.elements.emplace_back(Ascii(image.strings[element.name_string_index]),
                                         ConvertAnnotationValue(image, element.value));
    }
    return annotation;
}

[[nodiscard]] bool IsPlatformDescriptor(const std::string_view descriptor) {
    // 临时方案：OGPlay 尚未加载完整的 API 19 boot class path，而是以
    // intrinsic catalog 代替 bootstrap 类，因此目前只能按 descriptor 前缀近似判断
    // 平台归属。旧版 Android Support Library 虽位于 android.* 命名空间，实际是 APK
    // 自带的应用字节码，必须由 application loader 定义。
    //
    // 正确做法（后续实现）：从固定的 API 19 BOOTCLASSPATH 产物生成精确类描述符索引，
    // 按 boot class path 和 defining ClassLoader 判断归属；intrinsic catalog 只表示
    // 平台类的实现状态。届时应移除此前缀规则及 android/support 特例。
    return (descriptor.starts_with("Landroid/") && !descriptor.starts_with("Landroid/support/")) ||
           descriptor.starts_with("Ljava/") || descriptor.starts_with("Ljavax/") ||
           descriptor.starts_with("Ldalvik/") || descriptor.starts_with("Lorg/apache/http/") ||
           // AOSP 随系统提供的库包（SAX、JSON）也暂按平台类处理。
           descriptor.starts_with("Lorg/xml/") || descriptor.starts_with("Lorg/json/");
}

[[nodiscard]] bool IsWideDescriptor(const std::string_view descriptor) {
    return descriptor == "J" || descriptor == "D";
}

[[nodiscard]] bool IsRefDescriptor(const std::string_view descriptor) {
    return descriptor.starts_with("L") || descriptor.starts_with("[");
}

[[nodiscard]] char ShortyOf(const std::string_view descriptor) {
    if (IsRefDescriptor(descriptor)) return 'L';
    return descriptor.empty() ? 'V' : descriptor.front();
}

[[nodiscard]] DescriptorParts SplitDescriptor(const std::string& descriptor) {
    try {
        return ClassNameCodec::ParseMethod(descriptor);
    } catch (const ClassNameCodecError&) {
        Fail(DexVmErrorReason::invalid_member, "method descriptor is malformed: " + descriptor);
    }
}

[[nodiscard]] std::uint16_t ArgumentWords(const DescriptorParts& parts, const bool is_static) {
    std::uint32_t words = is_static ? 0U : 1U;
    for (const auto& parameter : parts.parameters) {
        words += IsWideDescriptor(parameter) ? 2U : 1U;
    }
    if (words > 0xffffU) {
        Fail(DexVmErrorReason::invalid_member, "method argument words overflow");
    }
    return static_cast<std::uint16_t>(words);
}

[[nodiscard]] MethodShape ShapeOf(const DescriptorParts& parts, const bool is_static) {
    const auto kind_of = [](const std::string_view descriptor) {
        if (descriptor == "V") return ValueKind::void_value;
        if (IsWideDescriptor(descriptor)) return ValueKind::wide;
        if (IsRefDescriptor(descriptor)) return ValueKind::ref;
        return ValueKind::cat1;
    };
    MethodShape shape;
    shape.return_kind = kind_of(parts.return_type);
    std::uint32_t words = is_static ? 0U : 1U;
    shape.parameter_kinds.reserve(parts.parameters.size());
    shape.parameter_word_offsets.reserve(parts.parameters.size());
    for (const auto& parameter : parts.parameters) {
        if (words > 0xffffU) {
            Fail(DexVmErrorReason::invalid_member, "method argument word offset overflow");
        }
        shape.parameter_word_offsets.push_back(static_cast<std::uint16_t>(words));
        const auto kind = kind_of(parameter);
        shape.parameter_kinds.push_back(kind);
        words += kind == ValueKind::wide ? 2U : 1U;
    }
    if (words > 0xffffU) {
        Fail(DexVmErrorReason::invalid_member, "method argument words overflow");
    }
    shape.incoming_words = static_cast<std::uint16_t>(words);
    return shape;
}

[[nodiscard]] std::string MemberKey(const std::string& name, const std::string& descriptor) {
    return name + ":" + descriptor;
}

void DexClassLinker::SetLogger(base::Logger* logger) {
    impl_->logger = logger;
    if (logger == nullptr) return;
    for (auto& warning : impl_->pending_override_warnings) {
        impl_->WarnInaccessibleOverride(std::move(warning));
    }
    impl_->pending_override_warnings.clear();
}

DexClassLinker::DexClassLinker() : impl_(std::make_unique<Impl>()) {}

DexClassLinker::~DexClassLinker() = default;

void DexClassLinker::RegisterIntrinsics(const std::span<const IntrinsicClassDecl> catalog) {
    if (impl_->link_complete) {
        Fail(DexVmErrorReason::internal_invariant, "intrinsics registered after linking");
    }

    struct Pending final {
        const IntrinsicClassDecl* declaration;
        DexClassId id;
    };

    std::vector<Pending> pending;
    for (const auto& declaration : catalog) {
        if (const auto existing = FindClass(declaration.descriptor);
            existing.has_value() && impl_->ClassAt(*existing).is_boot_dex) {
            Fail(DexVmErrorReason::internal_invariant,
                 "intrinsic overlays must be registered before boot dex: " + declaration.descriptor);
        }
        LinkedClass linked;
        linked.descriptor = declaration.descriptor;
        linked.is_intrinsic = true;
        linked.is_interface = declaration.is_interface;
        linked.admit_boot_native_methods = declaration.admit_boot_native_methods;
        linked.merges_boot_class = declaration.merges_boot_class || declaration.admit_boot_native_methods;
        linked.defining_loader = kBootstrapLoader;
        linked.access_flags = declaration.access_flags;
        const auto id = impl_->AddClass(std::move(linked));
        pending.push_back({&declaration, id});
    }
    for (const auto& [declaration, id] : pending) {
        auto& linked = impl_->ClassAt(id);
        auto& extra = impl_->ExtrasAt(id);
        if (declaration->superclass.has_value()) {
            const auto super = FindClass(*declaration->superclass);
            if (super.has_value())
                linked.super = *super;
            else
                extra.missing_super = *declaration->superclass;
        }
        // Resolve the whole list together so BootDex dependencies do not move
        // behind already registered interfaces in reflection metadata.
        extra.missing_interfaces = declaration->interfaces;
        for (const auto& method : declaration->methods) {
            if (method.guest_native && (method.implementation || !method.is_static ||
                                        !(method.access_flags & kAccNative) || (method.access_flags & kAccAbstract))) {
                Fail(DexVmErrorReason::invalid_member, "invalid guest JNI admission: " + method.name);
            }
            LinkedMethod linked_method;
            linked_method.owner = id;
            linked_method.name = method.name;
            linked_method.descriptor = method.descriptor;
            linked_method.is_static = method.is_static;
            linked_method.access_flags = method.access_flags;
            linked_method.kind = method.guest_native ? MethodKind::native : MethodKind::intrinsic;
            linked_method.overridable = method.overridable;
            linked_method.declared_invoke_kind =
                declaration->is_interface && method.invoke_kind == DeclaredInvokeKind::virtual_call
                    ? DeclaredInvokeKind::interface_call
                    : method.invoke_kind;
            linked_method.must_override = method.must_override;
            linked_method.implementation = method.implementation;
            linked_method.adapter_review = method.adapter_review;
            const auto parts = SplitDescriptor(method.descriptor);
            linked_method.shape = ShapeOf(parts, method.is_static);
            linked_method.return_shorty = ShortyOf(parts.return_type);
            linked_method.ins_words = linked_method.shape.incoming_words;
            const bool is_direct = linked_method.declared_invoke_kind == DeclaredInvokeKind::direct ||
                                   linked_method.declared_invoke_kind == DeclaredInvokeKind::static_call;
            // vtable_index -2 marks "virtual, pending vtable placement".
            linked_method.vtable_index = is_direct ? -1 : -2;
            const auto method_id = impl_->AddMethod(std::move(linked_method));
            if (is_direct) {
                linked.own_direct_methods.push_back(method_id);
                extra.direct_lookup.emplace(MemberKey(method.name, method.descriptor), method_id);
            } else {
                linked.own_virtual_methods.push_back(method_id);
            }
        }
        for (const auto& declared_field : declaration->fields) {
            LinkedField field;
            field.owner = id;
            field.name = declared_field.name;
            field.descriptor = declared_field.descriptor;
            field.is_static = declared_field.is_static;
            field.access_flags = declared_field.access_flags;
            field.is_wide = IsWideDescriptor(declared_field.descriptor);
            field.is_ref = IsRefDescriptor(declared_field.descriptor);
            const auto field_id = impl_->AddField(std::move(field));
            if (declared_field.binding_token != 0U &&
                !impl_->intrinsic_field_bindings.emplace(declared_field.binding_token, field_id).second) {
                Fail(DexVmErrorReason::internal_invariant, "duplicate intrinsic field binding token");
            }
            (declared_field.is_static ? linked.own_static_fields : linked.own_instance_fields).push_back(field_id);
            if (declared_field.has_constant) {
                linked.intrinsic_constants.push_back(declared_field);
            }
        }
        linked.clinit_implementation = declaration->clinit_implementation;
        linked.host_state_destructor = declaration->host_state_destructor;
    }
}

VmFieldId DexClassLinker::ResolveIntrinsicFieldBinding(const std::uint64_t token) const {
    const auto found = impl_->intrinsic_field_bindings.find(token);
    if (token == 0U || found == impl_->intrinsic_field_bindings.end()) {
        Fail(DexVmErrorReason::internal_invariant, "intrinsic field handle is not bound to this linker");
    }
    return found->second;
}

DexUnitId DexClassLinker::RegisterBootDex(DexFileBytes dex_bytes) {
    return RegisterDexUnit(std::move(dex_bytes), true);
}

DexUnitId DexClassLinker::RegisterDex(std::vector<std::uint8_t> dex_bytes,
                                      std::vector<std::vector<std::uint8_t>> secondary_dex_bytes) {
    if (impl_->application_unit) {
        Fail(DexVmErrorReason::internal_invariant, "application DEX group already registered");
    }
    const auto primary = RegisterDexUnit(std::move(dex_bytes), false);
    for (std::size_t i = 0; i < secondary_dex_bytes.size(); ++i) {
        const auto name = "classes" + std::to_string(i + 2U) + ".dex";
        try {
            static_cast<void>(RegisterDexUnit(std::move(secondary_dex_bytes[i]), false));
        } catch (const loader::DexError& error) {
            throw loader::DexError(error.Reason(), error.Offset(), name + ": " + error.what());
        } catch (const DexVmError& error) {
            throw DexVmError(error.Reason(), name + ": " + error.what());
        }
    }
    return primary;
}

namespace {

std::string DexMethodDescriptor(const loader::DexImage& image, const std::uint32_t prototype_index) {
    const auto& prototype = image.prototypes[prototype_index];
    std::string descriptor = "(";
    for (const auto parameter : prototype.parameter_type_indices)
        descriptor += image.types[parameter].descriptor;
    descriptor += ")";
    descriptor += image.types[prototype.return_type_index].descriptor;
    return descriptor;
}

// ReadDexClassData checks code-item ranges but not the encoded catch handlers.
// Keep the remaining structural checks at registration without retaining code buffers.
void ValidateDeferredDexMethods(const std::span<const std::uint8_t> bytes, const loader::DexImage& image,
                                const loader::DexClassData& data, const std::string& owner,
                                const std::span<std::optional<std::uint16_t>> prototype_words) {
    for (const auto* list : {&data.direct_methods, &data.virtual_methods}) {
        for (const auto& method : *list) {
            if (method.code && method.code->tries_size)
                static_cast<void>(loader::ReadDexMethodCode(bytes, image, *method.code));
            const auto& entry = image.methods[method.method_index];
            auto& words = prototype_words[entry.prototype_index];
            if (!words) words = ArgumentWords(SplitDescriptor(DexMethodDescriptor(image, entry.prototype_index)), true);
            const auto receiver = (method.access_flags & kAccStatic) ? 0U : 1U;
            if (method.code && method.code->incoming_words != *words + receiver)
                Fail(DexVmErrorReason::invalid_code, "method ins does not match descriptor: " + owner + "." +
                                                         Ascii(image.strings[entry.name_string_index]));
        }
    }
}

}  // namespace

DexUnitId DexClassLinker::RegisterDexUnit(DexFileBytes dex_bytes, const bool boot) {
    if (impl_->link_complete) {
        Fail(DexVmErrorReason::internal_invariant, "dex registered after linking");
    }
    const auto unit_id = impl_->AddUnit(std::move(dex_bytes), boot, false);
    if (!boot) {
        if (!impl_->application_unit) impl_->application_unit = unit_id;
        impl_->application_units.push_back(unit_id);
    }
    auto& unit = impl_->UnitAt(unit_id);
    const auto& image_ref = unit.image;
    std::vector<std::optional<std::uint16_t>> boot_prototype_words(boot ? image_ref.prototypes.size() : 0U);

    for (std::uint32_t class_index = 0; class_index < image_ref.classes.size(); ++class_index) {
        const auto& definition = image_ref.classes[class_index];
        const auto descriptor = image_ref.types[definition.class_type_index].descriptor;
        const auto existing = FindClass(descriptor);
        if (!boot && existing.has_value()) {
            // Parent-first, then application DEX order: the first identity
            // wins. Never merge a later copy's hierarchy, members, annotations or clinit.
            // Constant-pool references resolve lazily to that same identity.
            // ParseDex has already rejected duplicates within this DEX unit.
            continue;
        }
        if (boot && existing.has_value() &&
            (impl_->ClassAt(*existing).is_boot_dex || !impl_->ClassAt(*existing).merges_boot_class)) {
            // Boot classpath order: the first definition wins. An intrinsic
            // that does not merge is the whole class, so the DEX copy is unused.
            continue;
        }
        const bool merge_intrinsic = boot && existing.has_value() && impl_->ClassAt(*existing).is_intrinsic;
        DexClassId id;
        if (merge_intrinsic) {
            id = *existing;
            auto& linked = impl_->ClassAt(id);
            linked.is_intrinsic = false;
            linked.is_boot_dex = true;
            linked.is_interface = (definition.access_flags & kAccInterface) != 0;
            linked.defining_loader = kBootstrapLoader;
            linked.access_flags = definition.access_flags;
            linked.super.reset();
            linked.direct_interfaces.clear();
            impl_->ExtrasAt(id).missing_super.reset();
            impl_->ExtrasAt(id).missing_interfaces.clear();
            linked.intrinsic_constants.clear();
            linked.dex_class_def_index = class_index;
            linked.dex_unit = unit_id;
        } else {
            LinkedClass linked;
            linked.descriptor = descriptor;
            linked.defining_loader = boot ? kBootstrapLoader : kApplicationLoader;
            linked.access_flags = definition.access_flags;
            linked.is_interface = (definition.access_flags & kAccInterface) != 0;
            linked.is_boot_dex = boot;
            linked.dex_class_def_index = class_index;
            linked.dex_unit = unit_id;
            id = impl_->AddClass(std::move(linked));
        }

        if (boot && !merge_intrinsic) {
            impl_->ExtrasAt(id).dex_members_pending = true;
            ValidateDeferredDexMethods(unit.bytes, image_ref, unit.class_data[class_index], descriptor,
                                       boot_prototype_words);
        } else {
            impl_->LoadDexMembers(id, merge_intrinsic);
        }
    }
    return unit_id;
}

DexUnitId DexClassLinker::Impl::AddUnit(DexFileBytes storage, const bool boot, const bool dynamic,
                                        const std::function<void(std::span<const std::uint8_t>)>& write_output) {
    if (dex_units.size() >= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
        Fail(DexVmErrorReason::invalid_image, "too many DEX units");
    const auto id = DexUnitId{static_cast<std::uint32_t>(dex_units.size() + 1U)};
    const auto bytes = storage.Bytes();
    auto image = [&] {
        try {
            return loader::ParseDex(bytes);
        } catch (const loader::DexError& error) {
            const auto source = boot ? "boot" : dynamic ? "external" : "application";
            throw loader::DexError(error.Reason(), error.Offset(),
                                   std::string(source) + " DEX parse failed (bytes=" + std::to_string(bytes.size()) +
                                       "): " + error.what());
        }
    }();
    auto class_data = loader::ReadDexClassData(bytes, image);
    std::unordered_map<std::string, std::uint32_t> class_defs;
    if (!boot) {
        std::vector<std::optional<std::uint16_t>> prototype_words(image.prototypes.size());
        for (std::uint32_t index = 0; index < image.classes.size(); ++index) {
            const auto& descriptor = image.types[image.classes[index].class_type_index].descriptor;
            class_defs.emplace(descriptor, index);
            ValidateDeferredDexMethods(bytes, image, class_data[index], descriptor, prototype_words);
        }
    }
    auto cache = ResolutionCache(image);
    dex_units.push_back({id,
                         boot,
                         std::move(storage),
                         bytes,
                         std::move(image),
                         std::move(class_data),
                         std::move(cache),
                         {},
                         std::move(class_defs)});
    try {
        if (write_output) write_output(dex_units.back().bytes);
    } catch (...) {
        dex_units.pop_back();
        throw;
    }
    return id;
}

DexUnitId DexClassLinker::OpenDex(std::vector<std::uint8_t> bytes,
                                  const std::function<void(std::span<const std::uint8_t>)>& write_output) {
    if (!impl_->link_complete) Fail(DexVmErrorReason::internal_invariant, "external DEX requires Link()");
    const auto id = impl_->AddUnit(std::move(bytes), false, true, write_output);
    impl_->dynamic_dex_opened = true;
    return id;
}

std::optional<DexUnitId> DexClassLinker::ApplicationUnit() const {
    return impl_->application_unit;
}

std::span<const DexUnitId> DexClassLinker::ApplicationUnits() const {
    return impl_->application_units;
}

bool DexClassLinker::IsApplicationDex(const DexUnitId unit) const {
    return std::ranges::find(impl_->application_units, unit) != impl_->application_units.end();
}

bool DexClassLinker::IsUserDex(DexUnitId unit) const {
    if (!unit.IsValid() || unit.value > impl_->dex_units.size()) return false;
    const auto& dex = impl_->UnitAt(unit);
    return !dex.boot && !dex.closed && (!IsApplicationDex(unit) || unit == impl_->application_unit);
}

void DexClassLinker::CloseDex(DexUnitId unit) {
    auto& dex = impl_->UnitAt(unit);
    if (!IsApplicationDex(unit) && !dex.used) dex.closed = true;
}

std::optional<DexClassId> DexClassLinker::DefineDexClass(const DexUnitId unit_id, const VmClassLoaderId loader,
                                                         const std::string_view descriptor) {
    auto existing = FindInitiatedClass(loader, descriptor);
    if (!existing) existing = FindClass(loader, descriptor);
    if (existing) {
        if (loader == kApplicationLoader && unit_id == impl_->application_unit &&
            (!impl_->ClassAt(*existing).dex_unit || !IsApplicationDex(*impl_->ClassAt(*existing).dex_unit)))
            return std::nullopt;
        EnsureClassLinked(*existing);
        return existing;
    }
    if (loader == kApplicationLoader && unit_id == impl_->application_unit) return std::nullopt;
    auto defining_unit = unit_id;
    if (unit_id == impl_->application_unit) {
        const auto found = std::ranges::find_if(impl_->application_units, [&](const DexUnitId candidate) {
            return impl_->UnitAt(candidate).class_defs.contains(std::string(descriptor));
        });
        if (found == impl_->application_units.end()) return std::nullopt;
        defining_unit = *found;
    }
    auto& unit = impl_->UnitAt(defining_unit);
    const auto found = unit.class_defs.find(std::string(descriptor));
    if (found == unit.class_defs.end()) return std::nullopt;
    const auto& definition = unit.image.classes[found->second];
    LinkedClass linked;
    linked.descriptor = descriptor;
    linked.defining_loader = loader;
    linked.access_flags = definition.access_flags;
    linked.is_interface = (definition.access_flags & kAccInterface) != 0U;
    linked.dex_class_def_index = found->second;
    linked.dex_unit = defining_unit;
    Impl::ClassExtras extra;
    extra.dex_members_pending = true;
    if (definition.superclass_type_index)
        extra.missing_super = unit.image.types[*definition.superclass_type_index].descriptor;
    for (const auto index : definition.interface_type_indices)
        extra.missing_interfaces.push_back(unit.image.types[index].descriptor);
    const auto id = impl_->AddClass(std::move(linked), std::move(extra));
    unit.used = true;
    try {
        EnsureClassLinked(id);
    } catch (...) {
        // Dalvik dvmDefineClass unhashes a class whose linking failed, so a
        // retry defines it again and reports the original error.
        impl_->defined_classes[loader].erase(std::string(descriptor));
        throw;
    }
    return id;
}

void DexClassLinker::SetLoaderResolver(VmExecutionLock* lock,
                                       std::function<DexClassId(VmClassLoaderId, std::string_view)> resolver) {
    impl_->execution_lock = lock;
    impl_->load_class = std::move(resolver);
}

void DexClassLinker::Impl::LoadDexMembers(const DexClassId id, const bool merge_intrinsic) {
    auto& stored = ClassAt(id);
    const auto unit_id = *stored.dex_unit;
    const auto class_index = *stored.dex_class_def_index;
    auto& unit = UnitAt(unit_id);
    const auto& image_ref = unit.image;
    const bool boot = stored.is_boot_dex;
    auto& data = unit.class_data[class_index];
    auto& extra = ExtrasAt(id);
    for (const auto* field_list : {&data.static_fields, &data.instance_fields}) {
        const bool is_static = field_list == &data.static_fields;
        std::vector<VmFieldId> dex_order;
        for (const auto& encoded : *field_list) {
            const auto& field_id_entry = image_ref.fields[encoded.field_index];
            LinkedField field;
            field.dex_field_index = encoded.field_index;
            field.owner = id;
            field.name = Ascii(image_ref.strings[field_id_entry.name_string_index]);
            field.descriptor = image_ref.types[field_id_entry.type_index].descriptor;
            field.access_flags = encoded.access_flags;
            field.is_static = is_static;
            field.is_wide = IsWideDescriptor(field.descriptor);
            field.is_ref = IsRefDescriptor(field.descriptor);
            if (encoded.field_index < image_ref.field_runtime_metadata.size()) {
                field.generic_signature = image_ref.field_runtime_metadata[encoded.field_index].signature;
                for (const auto& annotation : image_ref.field_runtime_metadata[encoded.field_index].annotations) {
                    field.runtime_annotations.push_back(ConvertAnnotation(image_ref, unit_id, annotation));
                }
            }
            auto& own_fields = is_static ? stored.own_static_fields : stored.own_instance_fields;
            const auto existing_field =
                std::find_if(own_fields.begin(), own_fields.end(), [&](const VmFieldId candidate) {
                    const auto& current = FieldAt(candidate);
                    return current.name == field.name && current.descriptor == field.descriptor;
                });
            if (existing_field != own_fields.end()) {
                auto& current = FieldAt(*existing_field);
                current.access_flags = field.access_flags;
                current.is_wide = field.is_wide;
                current.is_ref = field.is_ref;
                current.runtime_annotations = std::move(field.runtime_annotations);
                current.generic_signature = std::move(field.generic_signature);
                dex_order.push_back(*existing_field);
            } else {
                const auto field_id = AddField(std::move(field));
                own_fields.push_back(field_id);
                dex_order.push_back(field_id);
            }
        }
        if (is_static && merge_intrinsic) {
            // encoded_array values are indexed by DEX declaration order,
            // not by the order in which intrinsic fields were registered.
            auto& own_fields = stored.own_static_fields;
            for (const auto field : own_fields) {
                if (std::find(dex_order.begin(), dex_order.end(), field) == dex_order.end()) dex_order.push_back(field);
            }
            own_fields = std::move(dex_order);
        }
    }
    for (const auto* method_list : {&data.direct_methods, &data.virtual_methods}) {
        const bool direct = method_list == &data.direct_methods;
        for (const auto& encoded : *method_list) {
            const auto& method_id_entry = image_ref.methods[encoded.method_index];
            LinkedMethod method;
            method.owner = id;
            method.name = Ascii(image_ref.strings[method_id_entry.name_string_index]);
            method.descriptor = DexMethodDescriptor(image_ref, method_id_entry.prototype_index);
            method.access_flags = encoded.access_flags;
            method.dex_method_index = encoded.method_index;
            method.dex_unit = unit_id;
            if (encoded.method_index < image_ref.method_annotation_metadata.size()) {
                const auto& metadata = image_ref.method_annotation_metadata[encoded.method_index];
                method.generic_signature = metadata.signature;
                method.has_parameter_annotations = metadata.has_parameter_annotations;
                for (const auto& annotation : metadata.annotations)
                    method.runtime_annotations.push_back(ConvertAnnotation(image_ref, unit_id, annotation));
                for (const auto& parameter : metadata.parameters) {
                    auto& annotations = method.parameter_annotations.emplace_back();
                    for (const auto& annotation : parameter)
                        annotations.push_back(ConvertAnnotation(image_ref, unit_id, annotation));
                }
            }
            if (boot && stored.descriptor == "Ljava/lang/String;" && (stored.access_flags & kAccFinal))
                method.fast_op = ResolveStringFastOp(method.name, method.descriptor);
            if (boot) method.nio_fast_op = ResolveNioFastOp(stored.descriptor, method.name, method.descriptor);
            method.is_static = (encoded.access_flags & kAccStatic) != 0;
            method.overridable = (encoded.access_flags & (kAccStatic | kAccPrivate | kAccFinal)) == 0;
            method.declared_invoke_kind =
                direct ? (method.is_static ? DeclaredInvokeKind::static_call : DeclaredInvokeKind::direct)
                       : (stored.is_interface ? DeclaredInvokeKind::interface_call : DeclaredInvokeKind::virtual_call);
            if ((encoded.access_flags & kAccNative) != 0) {
                method.kind = MethodKind::native;
            } else if ((encoded.access_flags & kAccAbstract) != 0) {
                method.kind = MethodKind::abstract;
            } else {
                method.kind = MethodKind::interpreted;
                if (!encoded.code.has_value()) {
                    Fail(DexVmErrorReason::invalid_member, "concrete method has no code: " + method.name);
                }
                method.code = loader::ReadDexMethodCode(unit.bytes, image_ref, *encoded.code);
            }
            const auto parts = SplitDescriptor(method.descriptor);
            method.shape = ShapeOf(parts, method.is_static);
            method.return_shorty = ShortyOf(parts.return_type);
            method.ins_words = method.shape.incoming_words;
            if (method.code.has_value() && method.code->info.incoming_words != method.ins_words) {
                Fail(DexVmErrorReason::invalid_code,
                     "method ins does not match descriptor: " + stored.descriptor + "." + method.name);
            }
            method.vtable_index = direct ? -1 : -2;
            auto& own_methods = direct ? stored.own_direct_methods : stored.own_virtual_methods;
            const auto existing_method =
                std::find_if(own_methods.begin(), own_methods.end(), [&](const VmMethodId candidate) {
                    const auto& current = MethodAt(candidate);
                    return current.name == method.name && current.descriptor == method.descriptor;
                });
            if (existing_method != own_methods.end()) {
                auto& current = MethodAt(*existing_method);
                if (current.is_static != method.is_static ||
                    current.declared_invoke_kind != method.declared_invoke_kind) {
                    Fail(DexVmErrorReason::invalid_member, "intrinsic overlay invoke kind differs from "
                                                           "boot dex: " +
                                                               stored.descriptor + "." + method.name +
                                                               method.descriptor);
                }
                if (current.kind == MethodKind::native && method.kind != MethodKind::native) {
                    Fail(DexVmErrorReason::invalid_member, "guest JNI admission requires a boot native declaration");
                }
                if (current.kind == MethodKind::intrinsic && !current.implementation &&
                    method.kind == MethodKind::interpreted) {
                    // A declaration without a handler leaves the DEX body in charge.
                    current.kind = MethodKind::interpreted;
                    current.adapter_review.clear();
                }
                current.access_flags = method.access_flags;
                current.fast_op = method.fast_op;
                current.nio_fast_op = method.nio_fast_op;
                // The DEX flags decide overriding, as for any boot class.
                current.overridable = (method.access_flags & (kAccStatic | kAccPrivate | kAccFinal)) == 0;
                current.must_override = false;
                current.dex_method_index = method.dex_method_index;
                current.dex_unit = method.dex_unit;
                current.generic_signature = std::move(method.generic_signature);
                current.runtime_annotations = std::move(method.runtime_annotations);
                current.parameter_annotations = std::move(method.parameter_annotations);
                current.has_parameter_annotations = method.has_parameter_annotations;
                current.code = std::move(method.code);
                current.shape = std::move(method.shape);
                current.return_shorty = method.return_shorty;
                current.ins_words = method.ins_words;
                if (current.name == "<clinit>") {
                    stored.clinit = current.id;
                }
            } else {
                if (method.kind == MethodKind::native && boot && !stored.admit_boot_native_methods) {
                    // Unbound framework native: calling it records the gap and
                    // throws UnsatisfiedLinkError, as a missing JNI symbol would.
                    method.kind = MethodKind::intrinsic;
                }
                const auto vm_method_id = AddMethod(std::move(method));
                own_methods.push_back(vm_method_id);
                if (direct) {
                    const auto& added = MethodAt(vm_method_id);
                    extra.direct_lookup.emplace(MemberKey(added.name, added.descriptor), vm_method_id);
                    if (added.name == "<clinit>") {
                        stored.clinit = vm_method_id;
                    }
                }
            }
        }
    }
    if (class_index < image_ref.class_annotation_metadata.size()) {
        const auto& meta = image_ref.class_annotation_metadata[class_index];
        stored.generic_signature = meta.signature;
        stored.runtime_annotations.clear();
        stored.runtime_annotations.reserve(meta.runtime_annotations.size());
        for (const auto& annotation : meta.runtime_annotations) {
            stored.runtime_annotations.push_back(ConvertAnnotation(image_ref, unit_id, annotation));
        }
        stored.annotation_defaults.clear();
        if (meta.annotation_default.has_value()) {
            stored.annotation_defaults = ConvertAnnotation(image_ref, unit_id, *meta.annotation_default).elements;
        }
    }
    data = {};
}

void DexClassLinker::Impl::EnsureDexMembers(const DexClassId id) {
    auto& extra = ExtrasAt(id);
    if (extra.dex_member_error) std::rethrow_exception(extra.dex_member_error);
    if (!extra.dex_members_pending) return;
    extra.dex_members_pending = false;
    try {
        LoadDexMembers(id, false);
    } catch (...) {
        extra.dex_member_error = std::current_exception();
        throw;
    }
}

void DexClassLinker::Link() {
    if (impl_->link_complete) return;
    if (!FindClass("Ljava/lang/Object;").has_value()) {
        Fail(DexVmErrorReason::unknown_class, "core intrinsic catalog is not registered");
    }
    // Native-backed classes may implement interfaces supplied by the BootDex
    // registered after their declarations. Resolve those names before linking.
    for (auto& linked : impl_->classes) {
        if (!linked.is_intrinsic) continue;
        auto& extra = impl_->ExtrasAt(linked.id);
        const auto require = [&](const std::string& name) {
            const auto found = FindClass(name);
            if (!found) Fail(DexVmErrorReason::unknown_class, "intrinsic hierarchy is not registered: " + name);
            return *found;
        };
        if (extra.missing_super) linked.super = require(*extra.missing_super);
        for (const auto& name : extra.missing_interfaces)
            linked.direct_interfaces.push_back(require(name));
        extra.missing_super.reset();
        extra.missing_interfaces.clear();
    }
    // Resolve hierarchy names that are already available. A DEX commonly
    // contains optional SDK/support classes that the selected execution path
    // never loads. Keep classes with absent hierarchy nodes registered but
    // defer their layout/vtable work until first use, so those dormant classes
    // do not become process-start requirements.
    for (auto& linked : impl_->classes) {
        if (linked.is_intrinsic || !linked.dex_class_def_index.has_value() || !linked.dex_unit.has_value()) {
            continue;
        }
        const auto find_parent = [&](std::string_view name) {
            return linked.defining_loader == kBootstrapLoader ? FindClass(kBootstrapLoader, name) : FindClass(name);
        };
        const auto& image = impl_->UnitAt(*linked.dex_unit).image;
        const auto& definition = image.classes[*linked.dex_class_def_index];
        if (definition.superclass_type_index.has_value()) {
            const auto name = image.types[*definition.superclass_type_index].descriptor;
            const auto super = find_parent(name);
            if (!super.has_value()) {
                impl_->ExtrasAt(linked.id).missing_super = name;
            } else {
                linked.super = *super;
            }
        } else if (linked.descriptor != "Ljava/lang/Object;") {
            // Defer this guest class failure until first use.
            continue;
        }
        for (const auto interface_index : definition.interface_type_indices) {
            const auto name = image.types[interface_index].descriptor;
            const auto interface_id = find_parent(name);
            if (!interface_id.has_value()) {
                impl_->ExtrasAt(linked.id).missing_interfaces.push_back(name);
                continue;
            }
            linked.direct_interfaces.push_back(*interface_id);
        }
    }
    std::set<std::uint32_t> visiting;
    for (auto& linked : impl_->classes) {
        // Platform catalogs are the VM's startup substrate. APK classes are
        // deliberately left registered-but-unlinked until their first real
        // use, at which point EnsureClassLinked runs every hierarchy/layout/
        // override check for that reachable chain.
        if (linked.is_intrinsic) impl_->LinkClass(linked.id, visiting);
    }
    if (!impl_->implicit_intrinsic_overrides.empty()) {
        std::string message = "intrinsic virtual declarations must use OverrideMethod:\n";
        for (const auto& violation : impl_->implicit_intrinsic_overrides) {
            message += "  " + violation + "\n";
        }
        Fail(DexVmErrorReason::invalid_override, std::move(message));
    }
    impl_->link_complete = true;
}

std::string DexClassLinker::DumpSurfaceJson() {
    base::JsonWriter out;
    const auto root = out.Object();
    out.AddInteger(root, "schema", 1);
    std::string startup_error;
    try {
        Link();
    } catch (const DexVmError& error) {
        startup_error = error.what();
    }
    out.AddString(root, "startup_link_error", startup_error);
    const auto real_constant = [&](base::JsonWriter::Value item, const double value) {
        if (std::isfinite(value))
            out.AddReal(item, "constant", value);
        else {
            out.AddString(item, "constant", std::isnan(value) ? "NaN" : value > 0 ? "+Infinity" : "-Infinity");
            out.AddString(item, "constant_encoding", "ieee754-nonfinite");
        }
    };
    const auto classes = out.Array();
    auto ids = AllClasses();
    std::sort(ids.begin(), ids.end(),
              [&](auto a, auto b) { return ClassHeader(a).descriptor < ClassHeader(b).descriptor; });
    for (const auto id : ids) {
        std::string link_error;
        try {
            EnsureClassLinked(id);
        } catch (const JavaLinkageError& error) {
            link_error = error.what();
        } catch (const DexVmError& error) {
            link_error = error.what();
        }
        const auto& cls = Class(id);
        const auto& extra = impl_->ExtrasAt(id);
        const auto entry = out.Object();
        out.AddString(entry, "descriptor", cls.descriptor);
        out.AddString(entry, "source", cls.is_boot_dex ? "bootdex" : "intrinsic");
        out.AddString(entry, "link_error", link_error);
        out.AddUnsignedInteger(entry, "access_flags", cls.access_flags);
        if (cls.super)
            out.AddString(entry, "superclass", Class(*cls.super).descriptor);
        else if (extra.missing_super)
            out.AddString(entry, "superclass", *extra.missing_super);
        else
            out.AddNull(entry, "superclass");
        const auto interfaces = out.Array();
        for (const auto iface : cls.direct_interfaces)
            out.Append(interfaces, out.String(Class(iface).descriptor));
        for (const auto& name : extra.missing_interfaces)
            out.Append(interfaces, out.String(name));
        out.Add(entry, "interfaces", interfaces);
        const auto methods = out.Array();
        for (const auto method_id : MethodsOf(id)) {
            const auto& method = Method(method_id);
            const auto item = out.Object();
            out.AddString(item, "name", method.name);
            out.AddString(item, "descriptor", method.descriptor);
            out.AddBool(item, "static", method.is_static);
            out.AddBool(item, "overridable", method.overridable);
            out.AddString(item, "origin",
                          cls.is_boot_dex && method.kind == MethodKind::intrinsic && !method.implementation ? "failure"
                          : method.kind == MethodKind::intrinsic ? "handwritten"
                                                                 : "bytecode");
            out.AddUnsignedInteger(item, "access_flags", method.access_flags);
            const bool dynamic = method.kind == MethodKind::native && !method.implementation;
            const bool implemented = static_cast<bool>(method.implementation) ||
                                     method.kind == MethodKind::interpreted || method.kind == MethodKind::abstract;
            out.AddString(item, "status", implemented ? "implemented" : "unimplemented-ledger");
            if (!method.adapter_review.empty()) {
                out.AddString(item, "implementation_source", "adapter");
                out.AddString(item, "adapter_review", method.adapter_review);
            }
            out.AddString(item, "binding",
                          dynamic                                  ? "guest-jni-unverified"
                          : method.kind == MethodKind::abstract    ? "abstract-contract"
                          : method.kind == MethodKind::interpreted ? "bytecode"
                                                                   : "intrinsic");
            // Admission permits resolution; it does not prove an exported JNI target exists.
            out.AddBool(item, "guest_native_admitted", dynamic && cls.admit_boot_native_methods);
            out.Append(methods, item);
        }
        out.Add(entry, "methods", methods);
        const auto fields = out.Array();
        const auto values = cls.is_boot_dex ? StaticValues(cls) : std::vector<loader::DexEncodedValue>{};
        for (const auto* list : {&cls.own_static_fields, &cls.own_instance_fields}) {
            std::size_t index = 0;
            for (const auto field_id : *list) {
                const auto& field = Field(field_id);
                const auto item = out.Object();
                out.AddString(item, "name", field.name);
                out.AddString(item, "descriptor", field.descriptor);
                out.AddBool(item, "static", field.is_static);
                out.AddString(item, "status", field.is_unimplemented ? "unimplemented-ledger" : "implemented");
                out.AddUnsignedInteger(item, "access_flags", field.access_flags);
                bool has_constant = false;
                for (const auto& constant : cls.intrinsic_constants) {
                    if (constant.name != field.name || constant.descriptor != field.descriptor) continue;
                    has_constant = true;
                    if (field.descriptor == "Ljava/lang/String;")
                        out.AddString(item, "constant", constant.string_value);
                    else if (field.descriptor == "D")
                        real_constant(item, std::bit_cast<double>(static_cast<std::uint64_t>(constant.integral)));
                    else if (field.descriptor == "F")
                        real_constant(item, std::bit_cast<float>(static_cast<std::uint32_t>(constant.integral)));
                    else
                        out.AddInteger(item, "constant", constant.integral);
                }
                if (!field.is_unimplemented && field.is_static && (field.access_flags & kAccFinal) &&
                    index < values.size()) {
                    const auto& value = values[index];
                    if (value.kind == loader::DexEncodedValueKind::string_index) {
                        const auto& text = Image(*cls.dex_unit).strings[value.index].value;
                        out.AddString(item, "constant",
                                      base::Utf16ToUtf8(text, base::InvalidUtf16Policy::replace).value());
                        has_constant = true;
                    } else if (value.kind == loader::DexEncodedValueKind::float_value ||
                               value.kind == loader::DexEncodedValueKind::double_value) {
                        real_constant(item, value.floating);
                        has_constant = true;
                    } else if (value.kind != loader::DexEncodedValueKind::null_reference &&
                               value.kind != loader::DexEncodedValueKind::type_index) {
                        out.AddInteger(item, "constant", value.integral);
                        has_constant = true;
                    }
                }
                out.AddBool(item, "has_constant", has_constant);
                out.Append(fields, item);
                ++index;
            }
        }
        out.Add(entry, "fields", fields);
        out.Append(classes, entry);
    }
    out.Add(root, "classes", classes);
    return out.Serialize(root);
}

bool DexClassLinker::IsLinked() const noexcept {
    return impl_->link_complete;
}

std::optional<DexClassId> DexClassLinker::FindClass(const std::string_view descriptor) const {
    const auto boot = FindClass(kBootstrapLoader, descriptor);
    return boot ? boot : FindClass(kApplicationLoader, descriptor);
}

std::optional<DexClassId> DexClassLinker::FindClass(const VmClassLoaderId loader,
                                                    const std::string_view descriptor) const {
    return Impl::Lookup(impl_->defined_classes, loader, descriptor);
}

std::optional<DexClassId> DexClassLinker::FindInitiatedClass(const VmClassLoaderId loader,
                                                             const std::string_view descriptor) const {
    if (loader == kBootstrapLoader) return FindClass(loader, descriptor);
    return Impl::Lookup(impl_->initiated_classes, loader, descriptor);
}

void DexClassLinker::MarkVerificationFailed(DexClassId id) {
    impl_->ExtrasAt(id).link_failed = true;
}

void DexClassLinker::EnsureClassLinked(const DexClassId id) {
    if (!impl_->link_complete) {
        Fail(DexVmErrorReason::internal_invariant, "class used before initial linking completed");
    }
    auto& linked = impl_->ClassAt(id);
    auto& extra = impl_->ExtrasAt(id);
    if (extra.link_failed) throw JavaLinkageError(JavaLinkageKind::no_class, linked.descriptor);
    if (extra.linked) return;
    const auto self = std::this_thread::get_id();
    while (extra.linking_thread != std::thread::id{}) {
        auto blocker = extra.linking_thread;
        while (blocker != self) {
            const auto next = impl_->link_waiters.find(blocker);
            if (next == impl_->link_waiters.end()) break;
            blocker = next->second;
        }
        if (blocker == self)
            throw JavaLinkageError(JavaLinkageKind::circularity,
                                   "class hierarchy contains a cycle at " + linked.descriptor);
        auto* lock = impl_->execution_lock;
        if (!lock || !lock->HeldByCurrentThread())
            Fail(DexVmErrorReason::internal_invariant, "concurrent linking requires the VM execution lock");
        std::unique_lock wait(impl_->link_wait_mutex);
        impl_->link_waiters.emplace(self, extra.linking_thread);

        struct WaitingLink {
            Impl& impl;
            std::thread::id waiter;

            ~WaitingLink() { impl.link_waiters.erase(waiter); }
        } waiting{*impl_, self};

        const auto depth = lock->ReleaseForBlocking();
        impl_->link_finished.wait(wait);
        wait.unlock();
        lock->ReacquireAfterBlocking(depth);
    }
    if (extra.link_failed) throw JavaLinkageError(JavaLinkageKind::no_class, linked.descriptor);
    if (extra.linked) return;

    extra.linking_thread = self;

    struct FinishLink {
        Impl& impl;
        Impl::ClassExtras& extra;

        ~FinishLink() {
            const std::lock_guard guard(impl.link_wait_mutex);
            extra.linking_thread = {};
            impl.link_finished.notify_all();
        }
    } finish{*impl_, extra};

    try {
        if (extra.missing_super) {
            linked.super = ResolveDescriptor(*extra.missing_super, linked.defining_loader);
        } else if (linked.super) {
            EnsureClassLinked(*linked.super);
        }
        for (const auto interface_id : linked.direct_interfaces)
            EnsureClassLinked(interface_id);
        if (!extra.missing_interfaces.empty()) {
            auto resolved = linked.direct_interfaces;
            for (const auto& name : extra.missing_interfaces) {
                const auto interface_id = ResolveDescriptor(name, linked.defining_loader);
                if (impl_->gap_survey) impl_->ClassAt(interface_id).is_interface = true;
                resolved.push_back(interface_id);
            }
            linked.direct_interfaces = std::move(resolved);
            extra.missing_interfaces.clear();
        }
        extra.missing_super.reset();
        std::set<std::uint32_t> visiting;
        impl_->LinkClass(id, visiting);
        MarkInitiatedBy(id, linked.defining_loader);
    } catch (const JavaLinkageError&) {
        extra.link_failed = true;
        throw;
    } catch (const VmJavaThrow&) {
        extra.link_failed = true;
        throw;
    }
}

DexClassId DexClassLinker::ResolveDescriptor(const std::string_view descriptor) {
    return ResolveDescriptorImpl(descriptor, std::nullopt);
}

DexClassId DexClassLinker::ResolveDescriptor(const std::string_view descriptor, const VmClassLoaderId loader) {
    return ResolveDescriptorImpl(descriptor, loader);
}

DexClassId DexClassLinker::ResolveDescriptor(const std::string_view descriptor, const DexClassId caller) {
    return ResolveDescriptor(descriptor, impl_->ClassAt(caller).defining_loader);
}

DexClassId DexClassLinker::ResolveDescriptorImpl(const std::string_view descriptor,
                                                 const std::optional<VmClassLoaderId> loader) {
    auto existing = loader ? FindInitiatedClass(*loader, descriptor) : FindClass(descriptor);
    if (!existing && loader == kApplicationLoader) {
        existing = FindClass(kBootstrapLoader, descriptor);
        if (!existing) {
            const auto app = FindClass(kApplicationLoader, descriptor);
            if (app && impl_->ClassAt(*app).dex_unit && IsApplicationDex(*impl_->ClassAt(*app).dex_unit))
                existing = app;
        }
    }
    if (existing) {
        if (impl_->link_complete) EnsureClassLinked(*existing);
        return *existing;
    }
    if (descriptor.starts_with("[")) {
        const auto element = descriptor.substr(1);
        if (!IsRefDescriptor(element) &&
            (element.size() != 1 || std::string_view("ZBSCIJFD").find(element) == std::string_view::npos))
            Fail(DexVmErrorReason::unknown_class, "array element descriptor is invalid: " + std::string(descriptor));
        const auto id = ArrayClass(ResolveDescriptorImpl(element, loader));
        if (loader) MarkInitiatedBy(id, *loader);
        return id;
    }
    if (descriptor.size() == 1 && std::string_view("ZBSCIJFDV").find(descriptor) != std::string_view::npos) {
        // Primitive class identity (Float.TYPE, Array.newInstance): a
        // synthesized class record that only backs a class object. It is
        // never an instance class and never participates in dispatch.
        auto id = FindClass(kBootstrapLoader, descriptor);
        if (!id) {
            LinkedClass linked;
            linked.descriptor = std::string(descriptor);
            linked.access_flags = kAccPublic;
            linked.is_intrinsic = true;
            linked.defining_loader = kBootstrapLoader;
            linked.super = FindClass("Ljava/lang/Object;");
            id = impl_->AddClass(std::move(linked));
            if (impl_->link_complete && impl_->ClassAt(*id).super.has_value()) {
                auto& stored = impl_->ClassAt(*id);
                auto& object_class = impl_->ClassAt(*stored.super);
                stored.vtable = object_class.vtable;
                impl_->ExtrasAt(*id).virtual_lookup = impl_->ExtrasAt(object_class.id).virtual_lookup;
                impl_->ExtrasAt(*id).linked = true;
                ++impl_->linked_class_count;
            }
        }
        if (loader) MarkInitiatedBy(*id, *loader);
        return *id;
    }
    if (impl_->gap_survey && IsPlatformDescriptor(descriptor)) {
        // Survey mode: stand the platform class up as a neutral intrinsic so
        // the run continues and the gap is reported instead of aborting.
        LinkedClass linked;
        linked.descriptor = std::string(descriptor);
        linked.access_flags = kAccPublic;
        linked.is_intrinsic = true;
        linked.defining_loader = kBootstrapLoader;
        linked.super = FindClass("Ljava/lang/Object;");
        const auto id = impl_->AddClass(std::move(linked));
        if (impl_->link_complete && impl_->ClassAt(id).super.has_value()) {
            auto& stored = impl_->ClassAt(id);
            const auto object_id = *stored.super;
            stored.vtable = impl_->ClassAt(object_id).vtable;
            impl_->ExtrasAt(id).virtual_lookup = impl_->ExtrasAt(object_id).virtual_lookup;
            impl_->ExtrasAt(id).linked = true;
            ++impl_->linked_class_count;
        }
        GapSurveyContext context;
        context.kind = GapSurveyKind::class_stub;
        context.source = GapSurveySource::missing;
        RecordGapSurveyHit(std::string(descriptor), {}, context);
        return id;
    }
    if (loader && *loader != kBootstrapLoader && impl_->load_class) {
        const auto id = impl_->load_class(*loader, descriptor);
        EnsureClassLinked(id);
        MarkInitiatedBy(id, *loader);
        return id;
    }
    throw JavaLinkageError(JavaLinkageKind::no_class, "class is not available: " + std::string(descriptor));
}

DexClassId DexClassLinker::ArrayClass(const DexClassId component) {
    const auto& element = impl_->ClassAt(component);
    const auto descriptor = "[" + element.descriptor;
    if (const auto existing = FindClass(element.defining_loader, descriptor)) return *existing;
    LinkedClass linked;
    linked.descriptor = descriptor;
    linked.defining_loader = element.defining_loader;
    linked.is_array = true;
    linked.array_element_descriptor = element.descriptor;
    linked.array_element_class = component;
    linked.super = FindClass(kBootstrapLoader, "Ljava/lang/Object;");
    const auto id = impl_->AddClass(std::move(linked));
    if (impl_->link_complete) {
        auto& stored = impl_->ClassAt(id);
        const auto& object = impl_->ClassAt(*stored.super);
        stored.vtable = object.vtable;
        impl_->ExtrasAt(id).virtual_lookup = impl_->ExtrasAt(object.id).virtual_lookup;
        impl_->ExtrasAt(id).linked = true;
        ++impl_->linked_class_count;
    }
    MarkInitiatedBy(id, element.defining_loader);
    return id;
}

void DexClassLinker::EnableGapSurvey(std::function<std::uint64_t()> uptime_ms) {
    impl_->gap_survey = true;
    impl_->survey_uptime_ms = std::move(uptime_ms);
}

bool DexClassLinker::GapSurveyEnabled() const noexcept {
    return impl_->gap_survey;
}

bool DexClassLinker::IsInitiatedBy(const DexClassId java_class, const VmClassLoaderId loader) const {
    return FindInitiatedClass(loader, impl_->ClassAt(java_class).descriptor) == java_class;
}

void DexClassLinker::MarkInitiatedBy(const DexClassId java_class, const VmClassLoaderId loader) {
    if (loader == kBootstrapLoader) return;
    const auto& descriptor = impl_->ClassAt(java_class).descriptor;
    const auto [entry, inserted] = impl_->initiated_classes[loader].try_emplace(descriptor, java_class);
    if (!inserted && entry->second != java_class)
        throw JavaLinkageError(JavaLinkageKind::linkage, "loader already initiated a different " + descriptor);
}

void DexClassLinker::RecordGapSurveyHit(const std::string& owner_descriptor, const std::string& member,
                                        const GapSurveyContext& context) {
    const auto key = member.empty() ? owner_descriptor : owner_descriptor + "->" + member;
    const std::lock_guard lock(impl_->survey_mutex);
    const auto index = ++impl_->survey_total_hits;
    auto [entry, inserted] = impl_->survey_hits.try_emplace(key);
    auto& hit = entry->second;
    ++hit.hits;
    ++hit.channel_hits[static_cast<std::size_t>(context.channel)];
    if (!inserted) return;
    hit.owner_descriptor = owner_descriptor;
    hit.member = member;
    hit.kind = context.kind;
    hit.source = context.source;
    hit.first_channel = context.channel;
    hit.first_hit_index = index;
    if (impl_->survey_uptime_ms) hit.first_uptime_ms = impl_->survey_uptime_ms();
    if (context.capture_stack) {
        hit.first_stack = context.capture_stack(hit.first_caller_bootdex);
        if (hit.first_stack.size() > kGapSurveyStackFrames) {
            hit.first_stack.resize(kGapSurveyStackFrames);
        }
    }
}

VmMethodId DexClassLinker::SynthesizeSurveyMethod(const DexClassId owner, const std::string& name,
                                                  const std::string& descriptor, const InvokeKind kind) {
    if (!impl_->gap_survey) {
        Fail(DexVmErrorReason::internal_invariant, "survey stubs require survey mode");
    }
    LinkedMethod method;
    method.owner = owner;
    method.name = name;
    method.descriptor = descriptor;
    const bool is_static = kind == InvokeKind::static_call;
    method.is_static = is_static;
    // Public: a package-private stub would raise IllegalAccessError and end the survey.
    method.access_flags = kAccPublic | (is_static ? kAccStatic : 0U);
    method.declared_invoke_kind = is_static ? DeclaredInvokeKind::static_call
                                  : (kind == InvokeKind::constructor || kind == InvokeKind::private_direct)
                                      ? DeclaredInvokeKind::direct
                                  : impl_->ClassAt(owner).is_interface ? DeclaredInvokeKind::interface_call
                                                                       : DeclaredInvokeKind::virtual_call;
    method.kind = MethodKind::intrinsic;
    method.survey_synthesized = true;
    // Deliberately unregistered: the interpreter answers neutrally and
    // records the hit, so the stub can never be mistaken for an
    // implementation.
    const auto parts = SplitDescriptor(descriptor);
    method.shape = ShapeOf(parts, is_static);
    method.return_shorty = ShortyOf(parts.return_type);
    method.ins_words = method.shape.incoming_words;
    const bool is_direct = is_static || kind == InvokeKind::constructor || kind == InvokeKind::private_direct;
    auto& linked = impl_->ClassAt(owner);
    auto& extra = impl_->ExtrasAt(owner);
    const auto slot = static_cast<std::uint16_t>(linked.vtable.size());
    method.vtable_index = is_direct ? -1 : static_cast<std::int32_t>(slot);
    const auto id = impl_->AddMethod(std::move(method));
    if (is_direct) {
        linked.own_direct_methods.push_back(id);
        extra.direct_lookup.insert_or_assign(MemberKey(name, descriptor), id);
    } else {
        linked.own_virtual_methods.push_back(id);
        extra.virtual_lookup.insert_or_assign(MemberKey(name, descriptor), slot);
        linked.vtable.push_back(id);
    }
    return id;
}

std::vector<GapSurveyHit> DexClassLinker::GapSurveyHits() const {
    const std::lock_guard lock(impl_->survey_mutex);
    std::vector<GapSurveyHit> hits;
    hits.reserve(impl_->survey_hits.size());
    for (const auto& [key, hit] : impl_->survey_hits) {
        (void)key;
        hits.push_back(hit);
    }
    return hits;
}

const LinkedClass& DexClassLinker::Class(const DexClassId id) const {
    const auto& linked = ClassHeader(id);
    impl_->EnsureDexMembers(id);
    return linked;
}

const LinkedClass& DexClassLinker::ClassHeader(const DexClassId id) const {
    return impl_->ClassAt(id);
}

LinkedClass& DexClassLinker::MutableClass(const DexClassId id) {
    auto& linked = impl_->ClassAt(id);
    impl_->EnsureDexMembers(id);
    return linked;
}

const LinkedMethod& DexClassLinker::Method(const VmMethodId id) const {
    return impl_->MethodAt(id);
}

LinkedMethod& DexClassLinker::MutableMethod(const VmMethodId id) {
    return impl_->MethodAt(id);
}

const LinkedField& DexClassLinker::Field(const VmFieldId id) const {
    return impl_->FieldAt(id);
}

const loader::DexImage& DexClassLinker::Image() const {
    if (!impl_->application_unit.has_value()) {
        Fail(DexVmErrorReason::invalid_image, "no dex image is registered");
    }
    return Image(*impl_->application_unit);
}

const loader::DexImage& DexClassLinker::Image(const DexUnitId unit) const {
    return impl_->UnitAt(unit).image;
}

std::span<const std::uint8_t> DexClassLinker::DexBytes() const {
    if (!impl_->application_unit.has_value()) {
        Fail(DexVmErrorReason::invalid_image, "no dex image is registered");
    }
    return DexBytes(*impl_->application_unit);
}

std::span<const std::uint8_t> DexClassLinker::DexBytes(const DexUnitId unit) const {
    return impl_->UnitAt(unit).bytes;
}

std::vector<loader::DexEncodedValue> DexClassLinker::StaticValues(const LinkedClass& linked) const {
    if (!linked.dex_class_def_index.has_value() || !linked.dex_unit.has_value()) {
        return {};
    }
    const auto& unit = impl_->UnitAt(*linked.dex_unit);
    const auto& definition = unit.image.classes[*linked.dex_class_def_index];
    return loader::ReadDexStaticValues(unit.bytes, unit.image, definition.static_values_offset);
}

std::size_t DexClassLinker::ClassCount() const noexcept {
    return impl_->classes.size();
}

std::vector<VmMethodId> DexClassLinker::MethodsOf(const DexClassId owner) const {
    const auto& linked = Class(owner);
    std::vector<VmMethodId> result = linked.own_direct_methods;
    result.insert(result.end(), linked.own_virtual_methods.begin(), linked.own_virtual_methods.end());
    return result;
}

DexClassId DexClassLinker::DefineRestrictedAnnotationClass(const DexClassId annotation_type,
                                                           const std::span<const IntrinsicMethodDecl> methods) {
    if (!impl_->link_complete) {
        Fail(DexVmErrorReason::internal_invariant, "annotation implementation requires Link()");
    }
    EnsureClassLinked(annotation_type);
    const auto& annotation = impl_->ClassAt(annotation_type);
    if (!annotation.is_interface || (annotation.access_flags & kAccAnnotation) == 0U) {
        Fail(DexVmErrorReason::invalid_hierarchy, "restricted annotation class requires an annotation interface");
    }
    const auto loader = annotation.defining_loader;
    LinkedClass linked;
    linked.descriptor = "Ljava/lang/annotation/$Impl$" + std::to_string(++impl_->next_annotation_impl) + ";";
    linked.super = FindClass("Ljava/lang/Object;");
    linked.direct_interfaces = {annotation_type};
    linked.defining_loader = loader;
    linked.access_flags = kAccPublic | kAccFinal | kAccSynthetic;
    linked.is_intrinsic = true;
    linked.is_annotation_implementation = true;
    linked.annotation_interface = annotation_type;
    const auto id = impl_->AddClass(std::move(linked));
    auto& stored = impl_->ClassAt(id);
    for (const auto& declaration : methods) {
        LinkedMethod method;
        method.owner = id;
        method.name = declaration.name;
        method.descriptor = declaration.descriptor;
        method.access_flags = declaration.access_flags;
        method.kind = MethodKind::intrinsic;
        method.is_static = declaration.is_static;
        method.overridable = declaration.overridable;
        method.must_override = declaration.must_override;
        method.declared_invoke_kind = declaration.invoke_kind;
        method.implementation = declaration.implementation;
        const auto parts = SplitDescriptor(method.descriptor);
        method.shape = ShapeOf(parts, method.is_static);
        method.return_shorty = ShortyOf(parts.return_type);
        method.ins_words = method.shape.incoming_words;
        const auto method_id = impl_->AddMethod(std::move(method));
        stored.own_virtual_methods.push_back(method_id);
    }
    std::set<std::uint32_t> visiting;
    impl_->LinkClass(id, visiting);
    MarkInitiatedBy(id, loader);
    return id;
}

DexClassId DexClassLinker::DefineProxyClass(std::string descriptor, const DexClassId super,
                                            std::vector<DexClassId> interfaces, const VmClassLoaderId loader,
                                            const std::span<const IntrinsicMethodDecl> methods) {
    if (!impl_->link_complete) {
        Fail(DexVmErrorReason::internal_invariant, "proxy class requires Link()");
    }
    if (FindClass(loader, descriptor) || FindInitiatedClass(loader, descriptor)) {
        throw JavaLinkageError(JavaLinkageKind::linkage, "proxy class already defined: " + descriptor);
    }
    LinkedClass linked;
    linked.descriptor = std::move(descriptor);
    linked.super = super;
    linked.direct_interfaces = std::move(interfaces);
    linked.defining_loader = loader;
    linked.access_flags = kAccPublic | kAccFinal;
    linked.is_intrinsic = true;
    linked.is_proxy = true;
    const auto id = impl_->AddClass(std::move(linked));
    auto& stored = impl_->ClassAt(id);
    auto& extra = impl_->ExtrasAt(id);
    // API19 declares this on every proxy class; only its shape is observable, through reflection.
    LinkedField throws;
    throws.owner = id;
    throws.name = "throws";
    throws.descriptor = "[[Ljava/lang/Throwable;";
    throws.is_static = true;
    throws.access_flags = kAccPrivate | kAccStatic;
    throws.is_ref = true;
    stored.own_static_fields.push_back(impl_->AddField(std::move(throws)));
    for (const auto& declaration : methods) {
        LinkedMethod method;
        method.owner = id;
        method.name = declaration.name;
        method.descriptor = declaration.descriptor;
        method.access_flags = declaration.access_flags;
        method.kind = MethodKind::intrinsic;
        method.is_static = declaration.is_static;
        method.overridable = declaration.overridable;
        method.must_override = declaration.must_override;
        method.declared_invoke_kind = declaration.invoke_kind;
        method.implementation = declaration.implementation;
        const auto parts = SplitDescriptor(method.descriptor);
        method.shape = ShapeOf(parts, method.is_static);
        method.return_shorty = ShortyOf(parts.return_type);
        method.ins_words = method.shape.incoming_words;
        const auto method_id = impl_->AddMethod(std::move(method));
        if (declaration.invoke_kind == DeclaredInvokeKind::direct) {
            stored.own_direct_methods.push_back(method_id);
            extra.direct_lookup.insert_or_assign(MemberKey(declaration.name, declaration.descriptor), method_id);
        } else {
            stored.own_virtual_methods.push_back(method_id);
        }
    }
    std::set<std::uint32_t> visiting;
    impl_->LinkClass(id, visiting);
    MarkInitiatedBy(id, loader);
    return id;
}

std::vector<DexClassId> DexClassLinker::AllClasses() const {
    std::vector<DexClassId> result;
    result.reserve(impl_->classes.size());
    for (const auto& linked : impl_->classes)
        result.push_back(linked.id);
    return result;
}

ReflectionClassSystemMetadata DexClassLinker::ReflectionSystemMetadata(const DexClassId java_class) {
    ReflectionClassSystemMetadata result;
    const auto& linked = impl_->ClassAt(java_class);
    if (!linked.dex_class_def_index.has_value() || !linked.dex_unit.has_value()) {
        return result;
    }
    const auto unit_id = *linked.dex_unit;
    const auto& image = impl_->UnitAt(unit_id).image;
    const auto class_index = *linked.dex_class_def_index;
    if (class_index >= image.class_system_metadata.size()) return result;
    const auto& source = image.class_system_metadata[class_index];
    result.has_inner_class = source.has_inner_class;
    result.inner_name = source.inner_name;
    result.inner_access_flags = source.inner_access_flags;
    const auto resolve_type = [&](const std::uint32_t type_index) {
        return ResolveDescriptor(image.types[type_index].descriptor, java_class);
    };
    if (source.enclosing_class_type_index.has_value()) {
        result.enclosing_class = resolve_type(*source.enclosing_class_type_index);
    }
    if (source.enclosing_method_index.has_value()) {
        const auto dex_method = *source.enclosing_method_index;
        const auto& method_id = image.methods[dex_method];
        result.enclosing_class = resolve_type(method_id.class_type_index);
        const auto found = std::find_if(
            impl_->methods.begin(), impl_->methods.end(),
            [dex_method, unit_id, owner = *result.enclosing_class](const LinkedMethod& method) {
                return method.owner == owner && method.dex_method_index == dex_method && method.dex_unit == unit_id;
            });
        if (found != impl_->methods.end()) result.enclosing_method = found->id;
    }
    result.member_classes.reserve(source.member_class_type_indices.size());
    for (const auto type_index : source.member_class_type_indices) {
        result.member_classes.push_back(resolve_type(type_index));
    }
    return result;
}

std::vector<DexClassId> DexClassLinker::ReflectionExceptionTypes(const VmMethodId method) {
    const auto& linked = impl_->MethodAt(method);
    if (!linked.dex_method_index.has_value() || !linked.dex_unit.has_value()) {
        return {};
    }
    const auto& image = impl_->UnitAt(*linked.dex_unit).image;
    const auto dex_method = *linked.dex_method_index;
    if (dex_method >= image.method_system_metadata.size()) return {};
    std::vector<DexClassId> result;
    for (const auto type_index : image.method_system_metadata[dex_method].exception_type_indices) {
        result.push_back(ResolveDescriptor(image.types[type_index].descriptor, linked.owner));
    }
    return result;
}
}  // namespace ogplay::runtime::dexvm

namespace ogplay::runtime::dexvm {
std::size_t DexClassLinker::LinkedClassCount() const noexcept {
    return impl_->linked_class_count;
}
}  // namespace ogplay::runtime::dexvm
