// Constant-pool resolution (type/method/field indices), member lookup and
// assignability for the linked class table. Registration, layout and
// vtable construction live in class_linker.cpp.

#include "class_linker_internal.h"
#include "ogplay/runtime/dexvm/interpreter.h"

namespace ogplay::runtime::dexvm {

DexClassId DexClassLinker::ResolveTypeIndex(const std::uint32_t type_index) {
    if (!impl_->application_unit.has_value()) {
        Fail(DexVmErrorReason::unresolved_reference,
             "no application dex is registered");
    }
    return ResolveTypeIndex(*impl_->application_unit, type_index);
}

DexClassId DexClassLinker::ResolveTypeIndex(
    const DexUnitId unit_id, const std::uint32_t type_index, std::optional<DexClassId> caller) {
    auto& unit = impl_->UnitAt(unit_id);
    const auto loader =
        caller ? impl_->ClassAt(*caller).defining_loader : (unit.boot ? kBootstrapLoader : kApplicationLoader);
    if (type_index >= unit.image.types.size()) {
        Fail(DexVmErrorReason::unresolved_reference,
             "type index is out of range");
    }
    auto& cached = unit.Cache(loader).types[type_index];
    if (!cached.has_value()) {
        cached = ResolveDescriptor(unit.image.types[type_index].descriptor, loader);
    }
    EnsureClassLinked(*cached);
    impl_->CheckClassAccess(*cached, caller);
    return *cached;
}

ResolvedCallSite DexClassLinker::ResolveMethodIndex(
    const std::uint32_t method_index, const InvokeKind requested_kind) {
    if (!impl_->application_unit.has_value()) {
        Fail(DexVmErrorReason::unresolved_reference,
             "no application dex is registered");
    }
    return ResolveMethodIndex(*impl_->application_unit, method_index,
                              requested_kind);
}

ResolvedCallSite DexClassLinker::ResolveMethodIndex(
    const DexUnitId unit_id, const std::uint32_t method_index,
    const InvokeKind requested_kind, std::optional<DexClassId> caller) {
    auto& unit = impl_->UnitAt(unit_id);
    const auto loader =
        caller ? impl_->ClassAt(*caller).defining_loader : (unit.boot ? kBootstrapLoader : kApplicationLoader);
    if (method_index >= unit.image.methods.size()) {
        Fail(DexVmErrorReason::unresolved_reference,
             "method index is out of range");
    }
    const auto& image = unit.image;
    const auto& entry = image.methods[method_index];
    const auto owner_descriptor =
        image.types[entry.class_type_index].descriptor;
    const auto name = Ascii(image.strings[entry.name_string_index]);
    const auto kind =
        requested_kind == InvokeKind::private_direct && name == "<init>" ? InvokeKind::constructor : requested_kind;
    auto& cached = unit.Cache(loader).methods[method_index][static_cast<std::size_t>(kind)];
    const auto check_access = [&](const ResolvedCallSite& call) {
        impl_->CheckClassAccess(call.declared_owner, caller);
        const auto& method = impl_->MethodAt(call.method);
        impl_->CheckMemberAccess(method.owner, method.access_flags, caller);
    };
    if (cached) {
        EnsureClassLinked(cached->declared_owner);
        check_access(*cached);
        return *cached;
    }
    const auto owner = ResolveDescriptor(owner_descriptor, loader);
    const auto& prototype = image.prototypes[entry.prototype_index];
    std::string descriptor = "(";
    for (const auto parameter : prototype.parameter_type_indices) {
        descriptor += image.types[parameter].descriptor;
    }
    descriptor += ")";
    descriptor += image.types[prototype.return_type_index].descriptor;

    if ((kind == InvokeKind::interface_call) != impl_->ClassAt(owner).is_interface) {
        throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
                              "method owner has wrong interface kind: " + owner_descriptor);
    }

    std::optional<VmMethodId> resolved;
    std::optional<std::uint16_t> vtable_slot;
    const auto declared_direct = [&](const DexClassId declaring) {
        const auto& extra = impl_->ExtrasAt(declaring);
        const auto found = extra.direct_lookup.find(MemberKey(name, descriptor));
        return found == extra.direct_lookup.end()
                   ? std::optional<VmMethodId>{}
                   : std::optional<VmMethodId>{found->second};
    };
    if (kind == InvokeKind::static_call) {
        auto current = std::optional<DexClassId>(owner);
        while (current.has_value() && !resolved.has_value()) {
            const auto candidate = declared_direct(*current);
            if (candidate.has_value()) {
                resolved = candidate;
            }
            current = impl_->ClassAt(*current).super;
        }
    } else if (kind == InvokeKind::private_direct ||
               kind == InvokeKind::constructor) {
        resolved = declared_direct(owner);
        if (resolved.has_value()) {
            const auto& method = impl_->MethodAt(*resolved);
            const bool valid_constructor =
                kind == InvokeKind::constructor && name == "<init>" &&
                !method.is_static;
            const bool valid_private =
                kind == InvokeKind::private_direct && name != "<init>" &&
                !method.is_static;
            if (!valid_constructor && !valid_private) resolved.reset();
        }
    } else {
        vtable_slot = FindVtableIndex(owner, name, descriptor);
        if (vtable_slot.has_value()) {
            resolved = impl_->ClassAt(owner).vtable[*vtable_slot];
        }
    }
    // A same-signature method of the wrong static kind is an ICCE, not a
    // missing implementation or a host failure (dalvik/tests/077).
    if (!resolved.has_value() && kind == InvokeKind::static_call &&
        FindVtableIndex(owner, name, descriptor).has_value()) {
        throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
             "invoke-static resolves to virtual method: " + owner_descriptor + "->" + name + descriptor);
    }
    if (!resolved.has_value() &&
        (kind == InvokeKind::virtual_call || kind == InvokeKind::super_call)) {
        auto current = std::optional<DexClassId>(owner);
        while (current.has_value()) {
            const auto candidate = declared_direct(*current);
            if (candidate.has_value() && impl_->MethodAt(*candidate).is_static) {
                throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
                     "virtual invoke resolves to static method: " + owner_descriptor + "->" + name + descriptor);
            }
            current = impl_->ClassAt(*current).super;
        }
    }
    if (!resolved && (kind == InvokeKind::virtual_call || kind == InvokeKind::super_call)) {
        const auto direct = declared_direct(owner);
        if (direct) {
            const auto& method = impl_->MethodAt(*direct);
            impl_->CheckClassAccess(owner, caller);
            impl_->CheckMemberAccess(method.owner, method.access_flags, caller);
        }
    }
    if (!resolved.has_value() && GapSurveyEnabled() &&
        IsPlatformDescriptor(owner_descriptor)) {
        resolved = SynthesizeSurveyMethod(owner, name, descriptor, kind);
    }
    if (!resolved.has_value()) {
        throw JavaLinkageError(JavaLinkageKind::no_method,
             "method cannot be resolved: " + owner_descriptor + "->" + name +
                 descriptor);
    }
    const auto& method = impl_->MethodAt(*resolved);
    if ((kind == InvokeKind::static_call) != method.is_static) {
        throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
             "method static kind mismatch: " + owner_descriptor + "->" +
                 name + descriptor);
    }
    check_access(ResolvedCallSite{*resolved, owner, kind, vtable_slot});
    cached = ResolvedCallSite{*resolved, owner, kind, vtable_slot};
    return *cached;
}

ResolvedFieldRef DexClassLinker::ResolveFieldIndex(
    const std::uint32_t field_index, const bool is_static) {
    if (!impl_->application_unit.has_value()) {
        Fail(DexVmErrorReason::unresolved_reference,
             "no application dex is registered");
    }
    return ResolveFieldIndex(*impl_->application_unit, field_index, is_static);
}

ResolvedFieldRef DexClassLinker::ResolveFieldIndex(
    const DexUnitId unit_id, const std::uint32_t field_index,
    const bool is_static, std::optional<DexClassId> caller) {
    auto& unit = impl_->UnitAt(unit_id);
    const auto loader =
        caller ? impl_->ClassAt(*caller).defining_loader : (unit.boot ? kBootstrapLoader : kApplicationLoader);
    if (field_index >= unit.image.fields.size()) {
        Fail(DexVmErrorReason::unresolved_reference,
             "field index is out of range");
    }
    auto& cached = unit.Cache(loader).fields[field_index];
    if (cached.has_value()) {
        EnsureClassLinked(cached->declared_owner);
        const auto& field = impl_->FieldAt(cached->field);
        if (field.is_static != is_static) {
            throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
                 "field static kind mismatch: " + field.name);
        }
        impl_->CheckClassAccess(cached->declared_owner, caller);
        impl_->CheckMemberAccess(field.owner, field.access_flags, caller);
        return *cached;
    }
    const auto& image = unit.image;
    const auto& entry = image.fields[field_index];
    const auto owner_descriptor =
        image.types[entry.class_type_index].descriptor;
    const auto owner = ResolveDescriptor(owner_descriptor, loader);
    const auto name = Ascii(image.strings[entry.name_string_index]);
    const auto descriptor = image.types[entry.type_index].descriptor;
    const auto resolved = FindFieldRecursive(owner, name, descriptor);
    if (!resolved.has_value()) {
        throw JavaLinkageError(JavaLinkageKind::no_field,
             "field cannot be resolved: " + owner_descriptor + "->" + name +
                 ":" + descriptor);
    }
    const auto& field = impl_->FieldAt(*resolved);
    if (field.is_static != is_static) {
        throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
             "field static kind mismatch: " + owner_descriptor + "->" + name);
    }
    impl_->CheckClassAccess(owner, caller);
    impl_->CheckMemberAccess(field.owner, field.access_flags, caller);
    cached = ResolvedFieldRef{*resolved, owner};
    return *cached;
}

std::optional<std::uint16_t> DexClassLinker::FindVtableIndex(
    const DexClassId owner, const std::string& name,
    const std::string& descriptor) const {
    const auto& extra = impl_->ExtrasAt(owner);
    const auto found = extra.virtual_lookup.find(MemberKey(name, descriptor));
    if (found == extra.virtual_lookup.end()) return std::nullopt;
    return found->second;
}

std::optional<VmMethodId> DexClassLinker::FindDirectMethod(
    const DexClassId owner, const std::string& name,
    const std::string& descriptor) const {
    auto current = std::optional<DexClassId>(owner);
    while (current.has_value()) {
        impl_->EnsureDexMembers(*current);
        const auto& extra = impl_->ExtrasAt(*current);
        const auto found =
            extra.direct_lookup.find(MemberKey(name, descriptor));
        if (found != extra.direct_lookup.end()) return found->second;
        current = impl_->ClassAt(*current).super;
    }
    return std::nullopt;
}

std::optional<VmFieldId> DexClassLinker::FindFieldRecursive(
    const DexClassId owner, const std::string& name,
    const std::string& descriptor) const {
    auto current = std::optional<DexClassId>(owner);
    while (current.has_value()) {
        const auto& extra = impl_->ExtrasAt(*current);
        const auto found =
            extra.field_lookup.find(MemberKey(name, descriptor));
        if (found != extra.field_lookup.end()) return found->second;
        // Interface constants participate in resolution.
        for (const auto interface_id : impl_->ClassAt(*current).interfaces) {
            const auto& interface_extra = impl_->ExtrasAt(interface_id);
            const auto interface_found =
                interface_extra.field_lookup.find(
                    MemberKey(name, descriptor));
            if (interface_found != interface_extra.field_lookup.end()) {
                return interface_found->second;
            }
        }
        current = impl_->ClassAt(*current).super;
    }
    return std::nullopt;
}

void DexClassLinker::ValidateLoaderConstraints(DexClassId id) {
    const auto& linked = impl_->ClassAt(id);
    if (!impl_->dynamic_dex_opened || linked.is_interface) return;

    const auto resolve = [&](std::string_view descriptor, VmClassLoaderId loader) -> std::optional<DexClassId> {
        try {
            return ResolveDescriptor(descriptor, loader);
        } catch (const JavaLinkageError& error) {
            if (error.Kind() != JavaLinkageKind::no_class) throw;
        } catch (const VmJavaThrow& error) {
            if (error.descriptor != "Ljava/lang/NoClassDefFoundError;") throw;
        }
        return std::nullopt;
    };
    const auto check = [&](const LinkedMethod& implementation, DexClassId declaration) {
        const auto from = impl_->ClassAt(declaration).defining_loader;
        const auto to = impl_->ClassAt(implementation.owner).defining_loader;
        if (from == to) return;
        const auto prototype = SplitDescriptor(implementation.descriptor);
        const auto same_type = [&](std::string_view descriptor) {
            if (!IsRefDescriptor(descriptor)) return true;
            const auto parent = resolve(descriptor, from);
            return parent == resolve(descriptor, to);
        };
        if (!same_type(prototype.return_type) || !std::ranges::all_of(prototype.parameters, same_type)) {
            throw JavaLinkageError(JavaLinkageKind::linkage, linked.descriptor + "->" + implementation.name +
                                                                 implementation.descriptor +
                                                                 " resolves to different types across class loaders");
        }
    };

    if (linked.super) {
        const auto& parent = impl_->ClassAt(*linked.super);
        if (parent.defining_loader != linked.defining_loader) {
            for (std::size_t index = 0; index < parent.vtable.size(); ++index) {
                if (parent.vtable[index] != linked.vtable[index])
                    check(impl_->MethodAt(linked.vtable[index]), parent.id);
            }
        }
    }
    for (const auto interface_id : linked.interfaces) {
        const auto& interface = impl_->ClassAt(interface_id);
        if (interface.defining_loader == linked.defining_loader) continue;
        for (const auto method_id : interface.own_virtual_methods) {
            const auto& method = impl_->MethodAt(method_id);
            const auto slot = FindVtableIndex(id, method.name, method.descriptor);
            if (slot) check(impl_->MethodAt(linked.vtable[*slot]), interface_id);
        }
    }
}

bool DexClassLinker::IsAssignable(const DexClassId target,
                                  const DexClassId source) {
    if (target == source) return true;
    const auto& target_class = impl_->ClassAt(target);
    const auto& source_class = impl_->ClassAt(source);
    if (!IsRefDescriptor(target_class.descriptor) ||
        !IsRefDescriptor(source_class.descriptor)) return false;
    // Interfaces are reference types too: Runnable[] is assignable to Object[].
    // Intrinsic interfaces need not encode an Object superclass.
    if (target_class.defining_loader == kBootstrapLoader && target_class.descriptor == "Ljava/lang/Object;")
        return true;
    if (source_class.is_array) {
        // JLS 10.7 / AOSP TypeCheck: every array type is a subtype of
        // Object, Cloneable, and Serializable. Object.clone() uses
        // `this instanceof Cloneable`, so this must match the Java check.
        if (target_class.defining_loader == kBootstrapLoader && (target_class.descriptor == "Ljava/lang/Cloneable;" ||
                                                                 target_class.descriptor == "Ljava/io/Serializable;")) {
            return true;
        }
        if (!target_class.is_array) return false;
        if (IsRefDescriptor(source_class.array_element_descriptor) &&
            IsRefDescriptor(target_class.array_element_descriptor)) {
            return IsAssignable(*target_class.array_element_class, *source_class.array_element_class);
        }
        return false;
    }
    auto current = std::optional<DexClassId>(source);
    while (current.has_value()) {
        if (*current == target) return true;
        const auto& linked = impl_->ClassAt(*current);
        for (const auto interface_id : linked.interfaces) {
            if (interface_id == target ||
                IsAssignable(target, interface_id)) {
                return true;
            }
        }
        current = linked.super;
    }
    return false;
}

VmMethodId DexClassLinker::SelectJniInstanceTarget(const DexClassId dispatch_class, const VmMethodId declared_method) {
    const auto& declared = Method(declared_method);
    if (declared.is_static)
        Fail(DexVmErrorReason::invalid_member, "JNI instance dispatch requires a non-static method");
    // Dalvik returns direct methods unchanged, including private methods and constructors.
    if (declared.declared_invoke_kind == DeclaredInvokeKind::direct) return declared_method;
    const auto& owner = Class(declared.owner);
    const auto& dispatch = Class(dispatch_class);
    auto slot = declared.vtable_index;
    if (owner.is_interface) {
        // The flattened interface list and virtual lookup encode the same
        // interface-to-vtable mapping as Dalvik's iftable.methodIndexArray.
        if (std::ranges::find(dispatch.interfaces, owner.id) == dispatch.interfaces.end()) {
            throw JavaLinkageError(JavaLinkageKind::incompatible_class_change,
                                   "invoking method from interface not implemented by class: " + owner.descriptor +
                                       " on " + dispatch.descriptor);
        }
        const auto mapped = FindVtableIndex(dispatch_class, declared.name, declared.descriptor);
        if (!mapped) Fail(DexVmErrorReason::invalid_member, "JNI interface method has no vtable mapping");
        slot = *mapped;
    }
    if (slot < 0 || static_cast<std::size_t>(slot) >= dispatch.vtable.size()) {
        Fail(DexVmErrorReason::invalid_member,
             "JNI vtable slot out of range: declared=" + owner.descriptor + " dispatch=" + dispatch.descriptor +
                 " slot=" + std::to_string(slot) + " size=" + std::to_string(dispatch.vtable.size()));
    }
    const auto selected = dispatch.vtable[static_cast<std::size_t>(slot)];
    if (Method(selected).kind == MethodKind::abstract) {
        throw JavaLinkageError(JavaLinkageKind::abstract_method,
                               "JNI dispatch selected abstract method: " + Class(Method(selected).owner).descriptor +
                                   "->" + Method(selected).name + Method(selected).descriptor);
    }
    return selected;
}

}  // namespace ogplay::runtime::dexvm
