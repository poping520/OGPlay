#include "ogplay/runtime/dexvm/object_model.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <string>
#include "ogplay/runtime/dexvm/interpreter.h"
#include <unordered_map>
#include <unordered_set>
#include "ogplay/runtime/jni/jni_utf.h"
#include <variant>
#include <vector>

namespace ogplay::runtime::dexvm {
namespace {
// Carries the budget detail across the payload store's std::bad_alloc boundary.
thread_local std::string last_payload_budget_failure;
}  // namespace

namespace {

[[noreturn]] void Fail(const DexVmErrorReason reason, const char* message) {
    throw DexVmError(reason, message);
}

struct IdentityHash final {
    [[nodiscard]] std::size_t operator()(const JniObjectIdentity& identity) const noexcept {
        return std::hash<std::uint64_t>{}(identity.value) ^ (static_cast<std::size_t>(identity.domain) << 1U);
    }
};

[[nodiscard]] std::uint32_t PrimitiveWidth(const JniPrimitiveKind kind) {
    switch (kind) {
    case JniPrimitiveKind::boolean:
    case JniPrimitiveKind::byte: return 1;
    case JniPrimitiveKind::character:
    case JniPrimitiveKind::short_integer: return 2;
    case JniPrimitiveKind::integer:
    case JniPrimitiveKind::float_value: return 4;
    case JniPrimitiveKind::long_integer:
    case JniPrimitiveKind::double_value: return 8;
    }
    Fail(DexVmErrorReason::object_model_failure, "primitive array kind is invalid");
}

}  // namespace

class JavaObjectModel::Impl final {
public:
    struct StringLayout final {
        DexClassId type;
        DexClassId array_type;
        std::uint16_t slots{};
        std::uint16_t value{}, offset{}, count{}, hash_code{};
    };

    struct InternHash final {
        using is_transparent = void;
        const JavaObjectModel* model;

        std::size_t operator()(std::u16string_view text) const { return std::hash<std::u16string_view>{}(text); }

        std::size_t operator()(VmObjectRef ref) const { return (*this)(model->StringChars(ref)); }
    };

    struct InternEqual final {
        using is_transparent = void;
        const JavaObjectModel* model;

        bool operator()(VmObjectRef left, VmObjectRef right) const {
            return left == right || (*this)(model->StringChars(left), right);
        }

        bool operator()(std::u16string_view left, VmObjectRef right) const { return left == model->StringChars(right); }

        bool operator()(VmObjectRef left, std::u16string_view right) const { return (*this)(right, left); }
    };

    explicit Impl(const JavaObjectModel* model)
        : intern_table(0, InternHash{model}, InternEqual{model}),
          weak_intern_table(0, InternHash{model}, InternEqual{model}) {}

    struct Record final {
        bool occupied{true};
        VmObjectKind kind{VmObjectKind::external};
        JniObjectIdentity identity;
        DexClassId java_class;
        std::uint32_t storage{};  // index into kind-specific storage
        std::uint64_t host_state{};
        std::uint64_t reserved_bytes{};
        JniPrimitiveKind primitive_kind{JniPrimitiveKind::integer};
        std::uint32_t identity_hash{};
        std::optional<JniPrimitiveArrayView> primitive_view;
    };

    struct ObjectArray final {
        DexClassId element_class;
        std::vector<VmObjectRef> elements;
    };

    JniPrimitiveArrayStore* arrays{};
    VmExecutionLock* allocation_mutex{};
    JavaObjectInterop interop;
    JavaObjectModelConfig config;
    std::uint64_t normal_growth_limit_bytes{};
    std::function<void(VmObjectRef)> instance_observer;
    std::uint32_t utilization_units{768};
    std::uint64_t native_bytes{};
    std::uint64_t native_watermark{};
    std::uint64_t heap_target_bytes{};

    std::vector<Record> records;
    std::vector<std::uint32_t> free_records;
    std::vector<std::uint32_t> dead_records;  // swept in record order, storage not reclaimed yet
    std::size_t reclaimed_records{};          // prefix of dead_records already done
    std::unordered_map<JniObjectIdentity, std::uint32_t, IdentityHash> by_identity;
    std::vector<std::vector<Slot>> instance_storage;
    std::vector<std::uint32_t> free_instance_storage;
    // Isolated unit fixtures may omit JNI interop. Production sessions use
    // the injected JniObjectArrayStore and never populate this fallback.
    std::vector<ObjectArray> fallback_object_arrays;
    std::vector<std::uint32_t> free_fallback_object_arrays;
    std::unordered_set<VmObjectRef, InternHash, InternEqual> intern_table;
    std::unordered_set<VmObjectRef, InternHash, InternEqual> weak_intern_table;
    std::unordered_map<std::uint32_t, std::weak_ptr<JavaPayloadHostBytes>> borrowed_byte_arrays;
    std::unordered_map<std::uint32_t, VmObjectRef> class_objects;
    std::function<std::string(DexClassId)> class_descriptor_resolver;

    StringLayout string_layout;
    DexClassId class_class;
    std::uint16_t class_slots{};
    std::uint64_t allocated_bytes{};
    std::uint64_t object_count{};
    std::uint64_t next_vm_identity{1};
    std::uint64_t next_identity_hash{1};

    [[nodiscard]] std::uint32_t NextIdentityHash() {
        if (next_identity_hash > std::numeric_limits<std::uint32_t>::max()) {
            Fail(DexVmErrorReason::object_model_failure, "Java identity hash space is exhausted");
        }
        return static_cast<std::uint32_t>(next_identity_hash++);
    }

    [[nodiscard]] static std::uint32_t ClassIdentityHash(const std::string_view descriptor) noexcept {
        // Fixed FNV-1a over the stable descriptor. Identity hash collisions
        // are legal; zero is reserved here for null/unassigned records.
        std::uint32_t hash = 2166136261U;
        for (const auto byte : descriptor) {
            hash ^= static_cast<std::uint8_t>(static_cast<unsigned char>(byte));
            hash *= 16777619U;
        }
        return hash == 0U ? 1U : hash;
    }

    [[nodiscard]] VmObjectRef Register(Record record) {
        if (by_identity.contains(record.identity)) {
            Fail(DexVmErrorReason::object_model_failure, "object identity is already registered");
        }
        if (record.identity_hash == 0U) {
            record.identity_hash = NextIdentityHash();
        }
        if (free_records.empty() && records.size() == records.capacity())
            records.reserve(std::max<std::size_t>(16, records.size() * 2));
        const auto identity = record.identity;
        auto [mapping, inserted] = by_identity.emplace(identity, 0);
        static_cast<void>(inserted);
        std::uint32_t index{};
        if (free_records.empty()) {
            index = static_cast<std::uint32_t>(records.size());
            records.push_back(std::move(record));
        } else {
            index = free_records.back();
            free_records.pop_back();
            records[index] = std::move(record);
        }
        const auto handle = VmObjectRef(index + 1U);
        mapping->second = index;
        ++object_count;
        return handle;
    }

    [[nodiscard]] Record& At(const VmObjectRef ref) {
        if (!ref.IsValid() || ref.Value() > records.size()) {
            Fail(DexVmErrorReason::object_model_failure, "object reference is invalid");
        }
        auto& record = records[ref.Value() - 1];
        if (!record.occupied) {
            throw DexVmError(DexVmErrorReason::object_model_failure,
                             "object reference " + std::to_string(ref.Value()) + " names a reclaimed record");
        }
        return record;
    }

    [[nodiscard]] const Record& At(const VmObjectRef ref) const {
        if (!ref.IsValid() || ref.Value() > records.size()) {
            Fail(DexVmErrorReason::object_model_failure, "object reference is invalid");
        }
        const auto& record = records[ref.Value() - 1];
        if (!record.occupied) {
            throw DexVmError(DexVmErrorReason::object_model_failure,
                             "object reference " + std::to_string(ref.Value()) + " names a reclaimed record");
        }
        return record;
    }

    std::function<EmergencyAllocationBudget*()> emergency_budget_source;

    [[nodiscard]] EmergencyAllocationBudget* EmergencyBudget() const {
        return emergency_budget_source ? emergency_budget_source() : nullptr;
    }
    bool gc_requested{};

    void Reserve(const std::uint64_t bytes) {
        if (auto* budget = EmergencyBudget()) {
            if (bytes > budget->remaining)
                throw DexVmError(DexVmErrorReason::heap_budget_exhausted,
                                 "dexvm exception emergency reserve exhausted: requested=" + std::to_string(bytes) +
                                     " remaining=" + std::to_string(budget->remaining) +
                                     " context=" + std::to_string(budget->context_token));
            budget->remaining -= bytes;
            allocated_bytes += bytes;
            return;
        }
        if (bytes > heap_target_bytes || allocated_bytes > heap_target_bytes - bytes) {
            if (bytes <= config.heap_growth_limit_bytes && allocated_bytes <= config.heap_growth_limit_bytes - bytes) {
                const auto required = allocated_bytes + bytes;
                const auto with_slop =
                    required > UINT64_MAX - config.max_free_bytes ? UINT64_MAX : required + config.max_free_bytes;
                heap_target_bytes = std::min(config.heap_growth_limit_bytes, std::max(required, with_slop));
                gc_requested = true;
            }
        }
        if (bytes > heap_target_bytes || allocated_bytes > heap_target_bytes - bytes) {
            throw DexVmError(DexVmErrorReason::heap_budget_exhausted,
                             "dexvm heap budget exhausted: allocated " + std::to_string(allocated_bytes) +
                                 " bytes, requested " + std::to_string(bytes) + ", target " +
                                 std::to_string(heap_target_bytes) + ", growth limit " +
                                 std::to_string(config.heap_growth_limit_bytes));
        }
        allocated_bytes += bytes;
    }

    [[nodiscard]] JniObjectIdentity NextVmIdentity() {
        while (next_vm_identity != 0U) {
            const JniObjectIdentity candidate{JniObjectDomain::dex_vm, next_vm_identity++};
            if (!by_identity.contains(candidate)) return candidate;
        }
        Fail(DexVmErrorReason::object_model_failure, "DexVM object identity space is exhausted");
    }
};

JavaObjectModel::JavaObjectModel(JniPrimitiveArrayStore& arrays, JavaObjectModelConfig config,
                                 JavaObjectInterop interop)
    : impl_(std::make_unique<Impl>(this)) {
    impl_->arrays = &arrays;
    impl_->config = config;
    impl_->normal_growth_limit_bytes = config.heap_growth_limit_bytes;
    impl_->heap_target_bytes = config.initial_heap_target_bytes;
    impl_->native_watermark = config.initial_heap_target_bytes;
    impl_->utilization_units = config.target_utilization_percent * 1024U / 100U;
    impl_->interop = std::move(interop);
    if (config.initial_heap_target_bytes == 0U || config.initial_heap_target_bytes > config.heap_growth_limit_bytes ||
        config.heap_growth_limit_bytes > config.maximum_heap_bytes)
        throw std::invalid_argument("DexVM heap limits must satisfy initial <= growth <= maximum");
    if (config.target_utilization_percent == 0U || config.target_utilization_percent > 100U)
        throw std::invalid_argument("DexVM target utilization must be in 1..100");
    if (config.min_free_bytes > config.max_free_bytes) throw std::invalid_argument("DexVM heap free range is inverted");
    arrays.ConfigurePayloadHeap(config.maximum_heap_bytes, config.heap_growth_limit_bytes);
    JavaPayloadAllocationContext allocation_context{
        [state = impl_.get()]() -> std::shared_ptr<void> {
            return state->allocation_mutex ? std::make_shared<VmExecutionLockScope>(*state->allocation_mutex) : nullptr;
        },
        [state = impl_.get()](std::uint64_t bytes) -> std::function<void()> {
            const auto target = state->heap_target_bytes;
            auto* budget = state->EmergencyBudget();
            const auto remaining = budget ? budget->remaining : 0;
            // Prepare rollback before Reserve so its own allocation cannot leak a charge.
            std::function<void()> undo = [state, bytes, target, budget, remaining] {
                state->allocated_bytes -= bytes;
                state->heap_target_bytes = target;
                if (budget) budget->remaining = remaining;
            };
            try {
                state->Reserve(bytes);
            } catch (const DexVmError& e) {
                if (e.Reason() == DexVmErrorReason::heap_budget_exhausted) {
                    last_payload_budget_failure = e.what();
                    throw std::bad_alloc();
                }
                throw;
            }
            return undo;
        },
        [state = impl_.get()](std::uint64_t bytes) { state->allocated_bytes -= bytes; },
        [state = impl_.get()] { return state->EmergencyBudget() != nullptr; },
        [this] {
            const bool pending = StoragePending();
            ReclaimStorage();
            return pending;
        }};
    arrays.SetAllocationContext(std::move(allocation_context));
}

JavaObjectModel::~JavaObjectModel() {
    impl_->arrays->SetAllocationContext({});
}

void JavaObjectModel::SetPrimitiveAllocationMutex(VmExecutionLock& mutex) {
    impl_->allocation_mutex = &mutex;
}

void JavaObjectModel::SetCoreClasses(DexClassLinker& linker, DexClassId string_class, DexClassId class_class) {
    linker.EnsureClassLinked(string_class);
    linker.EnsureClassLinked(class_class);
    const auto array_class = linker.ResolveDescriptor("[C");
    linker.EnsureClassLinked(array_class);
    const auto& string = linker.Class(string_class);
    if (!string.is_boot_dex || string.own_instance_fields.size() != 4 || string.instance_slots != 4) {
        Fail(DexVmErrorReason::invalid_member, "unexpected API19 String instance layout");
    }
    const auto slot = [&](std::string_view name, std::string_view descriptor) {
        for (const auto field_id : string.own_instance_fields) {
            const auto& field = linker.Field(field_id);
            if (field.name == name && field.descriptor == descriptor) return field.slot;
        }
        Fail(DexVmErrorReason::invalid_member, "missing API19 String instance field");
    };
    impl_->string_layout = {string_class,        array_class,        string.instance_slots, slot("value", "[C"),
                            slot("offset", "I"), slot("count", "I"), slot("hashCode", "I")};
    impl_->class_class = class_class;
    impl_->class_slots = linker.Class(class_class).instance_slots;
}

void JavaObjectModel::SetClassDescriptorResolver(std::function<std::string(DexClassId)> resolver) {
    if (!resolver) {
        throw std::invalid_argument("DexVM class descriptor resolver must not be empty");
    }
    impl_->class_descriptor_resolver = std::move(resolver);
}

VmObjectRef JavaObjectModel::FromIdentity(const JniObjectIdentity identity) {
    if (identity == JniObjectIdentity{}) return VmObjectRef{};
    const auto found = impl_->by_identity.find(identity);
    if (found != impl_->by_identity.end()) {
        if (impl_->records[found->second].occupied) return VmObjectRef(found->second + 1);
        ReclaimStorage();  // The swept object's identity is free for a new import.
    }
    // A published jclass is the class mirror wherever it surfaces, including
    // elements of object arrays that native code filled.
    if (impl_->interop.resolve_class_mirror) {
        if (const auto represented = impl_->interop.resolve_class_mirror(identity); represented.has_value()) {
            return ClassObject(*represented);
        }
    }
    Impl::Record record;
    record.identity = identity;
    try {
        record.primitive_kind = impl_->arrays->Kind(identity);
        record.kind = VmObjectKind::primitive_array;
        try {
            impl_->arrays->EnsureCharged(identity);
        } catch (const std::bad_alloc&) {
            Fail(DexVmErrorReason::heap_budget_exhausted, "JNI array import exceeded heap budget");
        }
        record.reserved_bytes = EstimatePrimitiveArrayBytes(record.primitive_kind, impl_->arrays->Length(identity));
        record.primitive_view = impl_->arrays->View(identity);
        if (impl_->interop.resolve_primitive_array_class) {
            record.java_class = impl_->interop.resolve_primitive_array_class(record.primitive_kind);
        }
    } catch (const JniArrayError&) {
        if (impl_->interop.object_arrays != nullptr && impl_->interop.object_arrays->Contains(identity)) {
            if (!impl_->interop.resolve_object_array_class) {
                Fail(DexVmErrorReason::object_model_failure, "JNI object array class resolver is not installed");
            }
            const auto [array_class, element_class] =
                impl_->interop.resolve_object_array_class(impl_->interop.object_arrays->ElementClass(identity));
            static_cast<void>(element_class);
            record.kind = VmObjectKind::object_array;
            record.java_class = array_class;
            record.reserved_bytes = EstimateObjectArrayBytes(impl_->interop.object_arrays->Length(identity));
            impl_->Reserve(record.reserved_bytes);
        } else {
            record.kind = VmObjectKind::external;
            if (impl_->interop.resolve_object_class) {
                record.java_class = impl_->interop.resolve_object_class(identity);
            }
            if (record.java_class.IsValid() && impl_->interop.resolve_instance_slots) {
                const auto slots = impl_->interop.resolve_instance_slots(record.java_class);
                if (slots.has_value()) {
                    record.kind = VmObjectKind::vm_instance;
                    record.reserved_bytes = 32ULL + static_cast<std::uint64_t>(*slots) * 8ULL;
                    impl_->Reserve(record.reserved_bytes);
                    if (impl_->free_instance_storage.empty()) {
                        record.storage = static_cast<std::uint32_t>(impl_->instance_storage.size());
                        impl_->instance_storage.emplace_back(*slots, Slot{});
                    } else {
                        record.storage = impl_->free_instance_storage.back();
                        impl_->free_instance_storage.pop_back();
                        impl_->instance_storage[record.storage].assign(*slots, Slot{});
                    }
                }
            }
        }
    }
    return impl_->Register(std::move(record));
}

JniObjectIdentity JavaObjectModel::ToIdentity(const VmObjectRef ref) const {
    if (!ref.IsValid()) return {};
    return impl_->At(ref).identity;
}

VmObjectKind JavaObjectModel::Kind(const VmObjectRef ref) const {
    return impl_->At(ref).kind;
}

DexClassId JavaObjectModel::ObjectClass(const VmObjectRef ref) const {
    const auto& record = impl_->At(ref);
    return record.java_class;
}

std::int32_t JavaObjectModel::IdentityHashCode(const VmObjectRef ref) const {
    if (!ref.IsValid()) return 0;
    return static_cast<std::int32_t>(impl_->At(ref).identity_hash);
}

bool JavaObjectModel::IsValidRef(const VmObjectRef ref) const noexcept {
    return ref.IsValid() && ref.Value() <= impl_->records.size() && impl_->records[ref.Value() - 1U].occupied;
}

VmObjectRef JavaObjectModel::ResolveJniRoot(JniObjectIdentity identity) {
    const auto ref = FindIdentity(identity);
    if (!ref.IsValid() && impl_->interop.object_arrays && impl_->interop.object_arrays->Contains(identity))
        return FromIdentity(identity);
    return ref;
}

VmObjectRef JavaObjectModel::FindIdentity(const JniObjectIdentity identity) const noexcept {
    const auto found = impl_->by_identity.find(identity);
    return found == impl_->by_identity.end() || !impl_->records[found->second].occupied
               ? VmObjectRef{}
               : VmObjectRef(found->second + 1U);
}

void JavaObjectModel::VisitLiveObjects(const RootVisitor& visitor) const {
    ++live_object_visits_;
    for (std::size_t i = 0; i < impl_->records.size(); ++i) {
        if (impl_->records[i].occupied) visitor(VmObjectRef(static_cast<std::uint32_t>(i + 1)));
    }
}

void JavaObjectModel::VisitPermanentRoots(const RootVisitor& visitor) const {
    if (!visitor) return;
    for (const auto ref : impl_->intern_table)
        visitor(ref);
    for (const auto& [_, ref] : impl_->class_objects)
        visitor(ref);
    std::erase_if(impl_->borrowed_byte_arrays, [&](const auto& entry) {
        if (entry.second.expired()) return true;
        visitor(VmObjectRef{entry.first});
        return false;
    });
}

GcMarkResult
JavaObjectModel::MarkReachable(const std::vector<VmObjectRef>& roots,
                               const std::function<void(VmObjectRef, const RootVisitor&)>& trace_host_edges,
                               const WeakSlotOf& weak_slot) {
    ReclaimStorage();
    GcMarkResult result;
    result.marked.assign(impl_->records.size(), false);
    auto seeds = roots;
    impl_->arrays->VisitAccessRoots([&](JniObjectIdentity id) { seeds.push_back(FindIdentity(id)); });
    ExtendMark(result, seeds, trace_host_edges, weak_slot);
    ImportDeadArrayElements(result);
    TallyMark(result);
    return result;
}

void JavaObjectModel::ExtendMark(GcMarkResult& result, const std::vector<VmObjectRef>& seeds,
                                 const std::function<void(VmObjectRef, const RootVisitor&)>& trace_host_edges,
                                 const WeakSlotOf& weak_slot) {
    constexpr std::int32_t kUnknown = -2;
    std::vector<std::int32_t> weak_slots;  // by class id
    std::vector<JniObjectIdentity> elements;
    std::vector<VmObjectRef> gray;
    const RootVisitor mark = [&](const VmObjectRef ref) {
        if (!ref.IsValid() || ref.Value() > result.marked.size()) return;
        const auto index = static_cast<std::size_t>(ref.Value() - 1U);
        if (result.marked[index]) return;
        result.marked[index] = true;
        gray.push_back(ref);
    };
    for (const auto seed : seeds)
        mark(seed);
    while (!gray.empty()) {
        const auto ref = gray.back();
        gray.pop_back();
        const auto& record = impl_->At(ref);
        if (record.java_class.IsValid()) {
            const auto class_object = impl_->class_objects.find(record.java_class.Value());
            if (class_object != impl_->class_objects.end()) {
                mark(class_object->second);
            }
        }
        switch (record.kind) {
        case VmObjectKind::vm_instance:
        case VmObjectKind::class_object: {
            std::int32_t weak = -1;
            if (weak_slot && record.java_class.IsValid()) {
                const auto type = static_cast<std::size_t>(record.java_class.Value());
                if (type >= weak_slots.size()) weak_slots.resize(type + 1U, kUnknown);
                if (weak_slots[type] == kUnknown) weak_slots[type] = weak_slot(record.java_class);
                weak = weak_slots[type];
            }
            const auto& slots = impl_->instance_storage[record.storage];
            for (std::size_t index = 0; index < slots.size(); ++index)
                if (slots[index].tag == SlotTag::ref && static_cast<std::int32_t>(index) != weak)
                    mark(VmObjectRef(slots[index].bits));
            break;
        }
        case VmObjectKind::object_array:
            if (impl_->interop.object_arrays != nullptr) {
                // JNI may have stored elements the VM has not seen. Importing one can
                // reallocate records, so nothing below uses the record again.
                elements.clear();
                impl_->interop.object_arrays->AppendElements(record.identity, elements);
                for (const auto identity : elements) {
                    auto child = FindIdentity(identity);
                    if (!child.IsValid()) {
                        child = FromIdentity(identity);
                        result.marked.resize(impl_->records.size(), false);
                    }
                    mark(child);
                }
            } else {
                for (const auto element : impl_->fallback_object_arrays[record.storage].elements) {
                    mark(element);
                }
            }
            break;
        case VmObjectKind::host_backed:
        case VmObjectKind::primitive_array:
        case VmObjectKind::external: break;
        }
        // Registered side tables are logical instance fields. The current
        // four owners are ordinary intrinsic/throwable instances, while the
        // hook remains valid for future host-backed declarations as well.
        if (trace_host_edges) trace_host_edges(ref, mark);
    }
}

void JavaObjectModel::ImportDeadArrayElements(GcMarkResult& mark) {
    // An array the VM has never seen can be held only by an unreachable array.
    // Give it a record so this collection frees its storage too.
    if (impl_->interop.object_arrays == nullptr) return;
    std::vector<JniObjectIdentity> pending, elements;
    for (std::size_t index = 0; index < impl_->records.size(); ++index) {
        const auto& record = impl_->records[index];
        if (record.occupied && record.kind == VmObjectKind::object_array && !mark.marked[index])
            pending.push_back(record.identity);
    }
    while (!pending.empty()) {
        const auto identity = pending.back();
        pending.pop_back();
        elements.clear();
        impl_->interop.object_arrays->AppendElements(identity, elements);
        for (const auto element : elements) {
            if (FindIdentity(element).IsValid()) continue;
            const auto child = FromIdentity(element);
            if (child.IsValid() && Kind(child) == VmObjectKind::object_array) pending.push_back(element);
        }
    }
    mark.marked.resize(impl_->records.size(), false);
}

void JavaObjectModel::TallyMark(GcMarkResult& mark) const {
    mark.live_bytes = mark.garbage_bytes = mark.live_objects = mark.garbage_objects = 0;
    for (std::size_t index = 0; index < impl_->records.size(); ++index) {
        if (!impl_->records[index].occupied) continue;
        const auto bytes = impl_->records[index].reserved_bytes;
        if (mark.marked[index]) {
            ++mark.live_objects;
            mark.live_bytes += bytes;
        } else {
            ++mark.garbage_objects;
            mark.garbage_bytes += bytes;
        }
    }
}

GcSweepResult JavaObjectModel::Sweep(const GcMarkResult& mark, const GcSweepHooks& hooks, const bool defer_storage) {
    if (mark.marked.size() != impl_->records.size()) {
        Fail(DexVmErrorReason::internal_invariant, "GC mark bitmap does not match the object record table");
    }
    std::erase_if(impl_->weak_intern_table, [&](VmObjectRef ref) { return !mark.IsMarked(ref); });
    GcSweepResult result;
    for (std::size_t index = 0; index < impl_->records.size(); ++index) {
        auto& record = impl_->records[index];
        if (!record.occupied || mark.marked[index]) continue;
        const auto ref = VmObjectRef(static_cast<std::uint32_t>(index + 1U));
        if (hooks.before_release && hooks.before_release(ref, record.kind, record.java_class, record.host_state)) {
            ++result.host_destructors_run;
        }
        impl_->dead_records.push_back(static_cast<std::uint32_t>(index));
        record.occupied = false;
        impl_->allocated_bytes -= record.reserved_bytes;
        --impl_->object_count;
        result.freed_bytes += record.reserved_bytes;
        ++result.freed_objects;
    }
    if (!defer_storage) ReclaimStorage();
    return result;
}

bool JavaObjectModel::StoragePending() const noexcept {
    return !impl_->dead_records.empty();
}

void JavaObjectModel::ReclaimStorage(const std::size_t maximum_objects) {
    auto& dead = impl_->dead_records;
    if (dead.empty()) return;
    const auto begin = impl_->reclaimed_records;
    const auto end = begin + std::min(maximum_objects, dead.size() - begin);
    std::vector<JniObjectIdentity> payloads;
    for (auto position = begin; position < end; ++position) {
        auto& record = impl_->records[dead[position]];
        if (record.kind != VmObjectKind::primitive_array) continue;
        // The store releases a payload only after the record's view of it is gone.
        record.primitive_view.reset();
        payloads.push_back(record.identity);
    }
    std::size_t deleted{};
    std::exception_ptr failure;
    try {
        impl_->arrays->DeleteAll(payloads, deleted, false);
    } catch (...) {
        failure = std::current_exception();
    }
    std::size_t payload{};
    for (auto position = begin; position < end; ++position) {
        const auto index = dead[position];
        auto& record = impl_->records[index];
        switch (record.kind) {
        case VmObjectKind::primitive_array:
            if (payload++ >= deleted) {
                // Someone still uses the payload. Keep the object whole for the report.
                record.primitive_view = impl_->arrays->View(record.identity);
                record.occupied = true;
                impl_->allocated_bytes += record.reserved_bytes;
                ++impl_->object_count;
                continue;
            }
            break;
        case VmObjectKind::vm_instance:
        case VmObjectKind::class_object:
            impl_->instance_storage[record.storage].clear();
            impl_->free_instance_storage.push_back(record.storage);
            break;
        case VmObjectKind::object_array:
            if (impl_->interop.object_arrays != nullptr) {
                impl_->interop.object_arrays->Delete(record.identity);
            } else {
                auto& array = impl_->fallback_object_arrays[record.storage];
                array.elements.clear();
                array.element_class = DexClassId{};
                impl_->free_fallback_object_arrays.push_back(record.storage);
            }
            break;
        case VmObjectKind::host_backed:
        case VmObjectKind::external: break;
        }
        impl_->by_identity.erase(record.identity);
        impl_->free_records.push_back(index);
    }
    impl_->reclaimed_records = end;
    if (end == dead.size()) {
        dead.clear();
        impl_->reclaimed_records = 0;
    }
    if (failure) std::rethrow_exception(failure);
}

void JavaObjectModel::SetInstanceAllocationObserver(std::function<void(VmObjectRef)> observer) {
    impl_->instance_observer = std::move(observer);
}

VmObjectRef JavaObjectModel::NewInstance(const DexClassId java_class, const std::uint16_t slot_count) {
    const auto bytes = 32ULL + static_cast<std::uint64_t>(slot_count) * 8ULL;
    impl_->Reserve(bytes);
    Impl::Record record;
    record.kind = VmObjectKind::vm_instance;
    record.identity = impl_->NextVmIdentity();
    record.java_class = java_class;
    record.reserved_bytes = bytes;
    if (impl_->free_instance_storage.empty()) {
        record.storage = static_cast<std::uint32_t>(impl_->instance_storage.size());
        impl_->instance_storage.emplace_back(slot_count, Slot{});
    } else {
        record.storage = impl_->free_instance_storage.back();
        impl_->free_instance_storage.pop_back();
        impl_->instance_storage[record.storage].assign(slot_count, Slot{});
    }
    const auto ref = impl_->Register(std::move(record));
    if (impl_->instance_observer) impl_->instance_observer(ref);
    return ref;
}

std::span<Slot> JavaObjectModel::TryInstanceSlots(VmObjectRef ref) {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::vm_instance && record.kind != VmObjectKind::class_object) return {};
    return impl_->instance_storage[record.storage];
}

bool JavaObjectModel::TryArrayAccess(VmObjectRef ref, std::uint32_t index, std::uint8_t opcode, std::uint64_t& bits) {
    const auto& record = impl_->At(ref);
    const bool put = opcode >= 0x4b;
    const auto get = put ? opcode - 7 : opcode;
    if (get == 0x46) {
        if (record.kind != VmObjectKind::object_array || (put && bits != 0)) return false;
        if (auto* arrays = impl_->interop.object_arrays) {
            if (index >= static_cast<std::uint32_t>(arrays->Length(record.identity))) return false;
            const auto i = static_cast<JniSize>(index);
            if (put)
                arrays->Set(record.identity, i, std::nullopt);
            else {
                const auto value = arrays->Get(record.identity, i);
                bits = value ? FromIdentity(value->object).Value() : 0;
            }
        } else {
            auto& elements = impl_->fallback_object_arrays[record.storage].elements;
            if (index >= elements.size()) return false;
            if (put)
                elements[index] = VmObjectRef{};
            else
                bits = elements[index].Value();
        }
        return true;
    }
    if (record.kind != VmObjectKind::primitive_array || !record.primitive_view) return false;
    using K = JniPrimitiveKind;
    const auto kind = record.primitive_kind;
    switch (get) {
    case 0x44:
        if (kind != K::integer && kind != K::float_value) return false;
        break;
    case 0x45:
        if (kind != K::long_integer && kind != K::double_value) return false;
        break;
    case 0x47:
        if (kind != K::boolean) return false;
        break;
    case 0x48:
        if (kind != K::byte) return false;
        break;
    case 0x49:
        if (kind != K::character) return false;
        break;
    case 0x4a:
        if (kind != K::short_integer) return false;
        break;
    default: return false;
    }
    return std::visit(
        [&](const auto& view) {
            if (index >= view.Size()) return false;
            using T = decltype(view.Read(index));
            if (put) {
                if constexpr (std::is_same_v<T, float>)
                    view.Write(index, std::bit_cast<float>(static_cast<std::uint32_t>(bits)));
                else if constexpr (std::is_same_v<T, double>)
                    view.Write(index, std::bit_cast<double>(bits));
                else
                    view.Write(index, static_cast<T>(bits));
            } else {
                const auto value = view.Read(index);
                if constexpr (std::is_same_v<T, float>)
                    bits = std::bit_cast<std::uint32_t>(value);
                else if constexpr (std::is_same_v<T, double>)
                    bits = std::bit_cast<std::uint64_t>(value);
                else
                    bits = static_cast<std::uint64_t>(value);
            }
            return true;
        },
        *record.primitive_view);
}

std::span<Slot> JavaObjectModel::InstanceSlots(const VmObjectRef ref) {
    auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::vm_instance && record.kind != VmObjectKind::class_object) {
        const auto descriptor = impl_->class_descriptor_resolver && record.java_class.IsValid()
                                    ? impl_->class_descriptor_resolver(record.java_class)
                                    : std::string{};
        throw DexVmError(DexVmErrorReason::object_model_failure,
                         "object has no field slot board: class=" + descriptor +
                             " kind=" + std::to_string(static_cast<unsigned>(record.kind)) +
                             " class_id=" + std::to_string(record.java_class.Value()));
    }
    return impl_->instance_storage[record.storage];
}

VmObjectRef JavaObjectModel::NewHostBacked(const DexClassId java_class, const std::uint64_t host_state) {
    impl_->Reserve(48ULL);
    Impl::Record record;
    record.kind = VmObjectKind::host_backed;
    record.identity = impl_->NextVmIdentity();
    record.java_class = java_class;
    record.host_state = host_state;
    record.reserved_bytes = 48ULL;
    return impl_->Register(std::move(record));
}

std::uint64_t JavaObjectModel::HostState(const VmObjectRef ref) const {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::host_backed) {
        Fail(DexVmErrorReason::object_model_failure, "object has no host state");
    }
    return record.host_state;
}

void JavaObjectModel::SetHostState(const VmObjectRef ref, const std::uint64_t host_state) {
    auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::host_backed) {
        Fail(DexVmErrorReason::object_model_failure, "object has no host state");
    }
    record.host_state = host_state;
}

VmObjectRef JavaObjectModel::NewString(std::u16string_view value) {
    const auto& layout = impl_->string_layout;
    if (!layout.type.IsValid()) Fail(DexVmErrorReason::object_model_failure, "String class has not linked");
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<JniSize>::max()))
        throw std::length_error("Java String exceeds jsize range");
    const auto count = static_cast<JniSize>(value.size());
    const auto target = impl_->heap_target_bytes;
    auto* budget = impl_->EmergencyBudget();
    const auto remaining = budget ? budget->remaining : 0;
    const auto array = NewPrimitiveArray(layout.array_type, JniPrimitiveKind::character, count);
    WriteCharArray(array, {value.data(), value.size()});
    VmObjectRef ref;
    try {
        ref = NewInstance(layout.type, layout.slots);
    } catch (...) {
        auto& record = impl_->At(array);
        record.primitive_view.reset();
        impl_->arrays->Delete(record.identity);
        impl_->by_identity.erase(record.identity);
        record.occupied = false;
        --impl_->object_count;
        impl_->free_records.push_back(array.Value() - 1);
        impl_->heap_target_bytes = target;
        if (budget) budget->remaining = remaining;
        throw;
    }
    auto fields = InstanceSlots(ref);
    fields[layout.value] = {array.Value(), SlotTag::ref};
    fields[layout.offset] = {0, SlotTag::cat1};
    fields[layout.count] = {static_cast<std::uint32_t>(count), SlotTag::cat1};
    fields[layout.hash_code] = {0, SlotTag::cat1};
    return ref;
}

VmObjectRef JavaObjectModel::InternString(std::u16string_view value) {
    const auto found = impl_->intern_table.find(value);
    if (found != impl_->intern_table.end()) return *found;
    const auto weak = impl_->weak_intern_table.find(value);
    const auto ref = weak == impl_->weak_intern_table.end() ? NewString(value) : *weak;
    impl_->intern_table.insert(ref);
    if (weak != impl_->weak_intern_table.end()) impl_->weak_intern_table.erase(weak);
    return ref;
}

VmObjectRef JavaObjectModel::InternString(VmObjectRef value) {
    const auto strong = impl_->intern_table.find(value);
    if (strong != impl_->intern_table.end()) return *strong;
    return *impl_->weak_intern_table.insert(value).first;
}

bool JavaObjectModel::IsString(VmObjectRef ref) const noexcept {
    return IsValidRef(ref) && impl_->string_layout.type.IsValid() &&
           impl_->records[ref.Value() - 1].java_class == impl_->string_layout.type;
}

JniSize JavaObjectModel::StringLength(VmObjectRef ref) const {
    if (!IsString(ref)) {
        if (!ref.IsValid()) static_cast<void>(impl_->At(ref));
        Fail(DexVmErrorReason::object_model_failure, "object is not a String");
    }
    const auto& record = impl_->At(ref);
    return static_cast<JniSize>(impl_->instance_storage[record.storage][impl_->string_layout.count].bits);
}

std::u16string_view JavaObjectModel::CharArrayChars(VmObjectRef ref) const {
    const auto& array = impl_->At(ref);
    if (!array.primitive_view || array.primitive_kind != JniPrimitiveKind::character)
        Fail(DexVmErrorReason::object_model_failure, "object is not a char array");
    const auto span = std::get<JavaPayloadAccessor<JniChar>>(*array.primitive_view).ReadOnlySpan();
    return {span.data(), span.size()};
}

void JavaObjectModel::WriteCharArray(VmObjectRef ref, std::span<const JniChar> chars) {
    auto& array = impl_->At(ref);
    if (!array.primitive_view || array.primitive_kind != JniPrimitiveKind::character)
        Fail(DexVmErrorReason::object_model_failure, "object is not a char array");
    std::get<JavaPayloadAccessor<JniChar>>(*array.primitive_view).WriteRegion(0, chars.data(), chars.size());
}

std::u16string_view JavaObjectModel::StringChars(VmObjectRef ref) const {
    if (!IsString(ref)) {
        if (!ref.IsValid()) static_cast<void>(impl_->At(ref));
        Fail(DexVmErrorReason::object_model_failure, "object is not a String");
    }
    const auto& layout = impl_->string_layout;
    const auto& fields = impl_->instance_storage[impl_->At(ref).storage];
    const auto value = CharArrayChars(VmObjectRef{fields[layout.value].bits});
    const auto offset = fields[layout.offset].bits;
    const auto count = fields[layout.count].bits;
    if (offset > value.size() || count > value.size() - offset)
        Fail(DexVmErrorReason::object_model_failure, "String fields exceed value array");
    return value.substr(offset, count);
}

std::u16string JavaObjectModel::StringValue(VmObjectRef ref) const {
    return std::u16string(StringChars(ref));
}

std::u16string JavaObjectModel::StringRegion(VmObjectRef ref, JniSize start, JniSize length) const {
    const auto chars = StringChars(ref);
    if (start < 0 || length < 0 || static_cast<std::size_t>(start) > chars.size() ||
        static_cast<std::size_t>(length) > chars.size() - static_cast<std::size_t>(start))
        throw JniStringError(JniStringErrorReason::invalid_region, "JNI string region is outside the object");
    return std::u16string(chars.substr(static_cast<std::size_t>(start), static_cast<std::size_t>(length)));
}

std::int32_t JavaObjectModel::StringHashCode(VmObjectRef ref) {
    if (!IsString(ref)) Fail(DexVmErrorReason::object_model_failure, "object is not a String");
    auto& field = impl_->instance_storage[impl_->At(ref).storage][impl_->string_layout.hash_code];
    if (field.bits != 0) return static_cast<std::int32_t>(field.bits);
    const auto chars = StringChars(ref);
    if (chars.empty()) return 0;
    std::uint32_t hash = 0;
    for (const auto unit : chars)
        hash = hash * 31U + unit;
    field = {hash, SlotTag::cat1};
    return static_cast<std::int32_t>(hash);
}

bool JavaObjectModel::StringEquals(VmObjectRef left, VmObjectRef right) const {
    if (left == right) return true;
    if (!IsString(left) || !IsString(right) || StringLength(left) != StringLength(right)) return false;
    const auto slot = impl_->string_layout.hash_code;
    const auto lhs = impl_->instance_storage[impl_->At(left).storage][slot].bits;
    const auto rhs = impl_->instance_storage[impl_->At(right).storage][slot].bits;
    return (lhs == 0 || rhs == 0 || lhs == rhs) && StringChars(left) == StringChars(right);
}

std::shared_ptr<void> JavaObjectModel::Lock() const {
    return impl_->allocation_mutex ? std::make_shared<VmExecutionLockScope>(*impl_->allocation_mutex) : nullptr;
}

JniObjectIdentity JavaObjectModel::Create(std::span<const JniChar> chars) {
    const auto lock = Lock();
    try {
        return ToIdentity(NewString({chars.data(), chars.size()}));
    } catch (const DexVmError& error) {
        if (error.Reason() == DexVmErrorReason::heap_budget_exhausted) throw std::bad_alloc();
        throw;
    }
}

bool JavaObjectModel::Contains(JniObjectIdentity string) const {
    const auto lock = Lock();
    return IsString(FindIdentity(string));
}

VmObjectRef JavaObjectModel::RequireJniString(JniObjectIdentity string) const {
    const auto ref = FindIdentity(string);
    if (!IsString(ref)) throw JniStringError(JniStringErrorReason::unknown_object, "JNI object is not a String");
    return ref;
}

JniSize JavaObjectModel::Length(JniObjectIdentity string) const {
    const auto lock = Lock();
    return StringLength(RequireJniString(string));
}

JniSize JavaObjectModel::ModifiedUtf8Length(JniObjectIdentity string) const {
    const auto lock = Lock();
    const auto chars = StringChars(RequireJniString(string));
    const auto length = JniModifiedUtf8Length({chars.data(), chars.size()});
    if (length > static_cast<std::size_t>(std::numeric_limits<JniSize>::max()))
        throw std::length_error("JNI string exceeds jsize range");
    return static_cast<JniSize>(length);
}

void JavaObjectModel::ReadRegion(JniObjectIdentity string, JniSize start, JniSize length,
                                 const RegionReader& read) const {
    const auto lock = Lock();
    const auto chars = StringChars(RequireJniString(string));
    if (start < 0 || length < 0 || static_cast<std::size_t>(start) > chars.size() ||
        static_cast<std::size_t>(length) > chars.size() - static_cast<std::size_t>(start))
        throw JniStringError(JniStringErrorReason::invalid_region, "JNI string region is outside the object");
    const auto region = chars.substr(static_cast<std::size_t>(start), static_cast<std::size_t>(length));
    read({region.data(), region.size()});
}

std::vector<std::uint8_t> JavaObjectModel::ModifiedUtf8Region(JniObjectIdentity string, JniSize start,
                                                              JniSize length) const {
    const auto lock = Lock();
    const auto chars = StringChars(RequireJniString(string));
    if (start < 0 || length < 0 || static_cast<std::size_t>(start) > chars.size() ||
        static_cast<std::size_t>(length) > chars.size() - static_cast<std::size_t>(start))
        throw JniStringError(JniStringErrorReason::invalid_region, "JNI string region is outside the object");
    return EncodeJniModifiedUtf8({chars.data() + start, static_cast<std::size_t>(length)});
}

JniStringAccess JavaObjectModel::Acquire(JniObjectIdentity string, JniStringAccessKind kind) {
    const auto lock = Lock();
    const auto ref = RequireJniString(string);
    JniStringAccess result;
    result.kind = kind;
    const auto& layout = impl_->string_layout;
    const auto fields = InstanceSlots(ref);
    const auto array = ToIdentity(VmObjectRef{fields[layout.value].bits});
    const auto offset = static_cast<std::uint64_t>(fields[layout.offset].bits) * sizeof(JniChar);
    static_cast<void>(StringChars(ref));  // Validate the slice before pinning.
    const auto pin = impl_->arrays->Acquire(array, JniArrayAccessKind::critical);
    result.address = pin.address.Add(offset);
    result.is_copy = false;
    result.pin_count = pin.pin_count;
    result.warn_threshold = pin.warn_threshold;
    return result;
}

bool JavaObjectModel::Release(JniObjectIdentity string, JniStringAccessKind /*kind*/) {
    const auto lock = Lock();
    const auto fields = InstanceSlots(RequireJniString(string));
    const auto array = ToIdentity(VmObjectRef{fields[impl_->string_layout.value].bits});
    return impl_->arrays->Release(array, JniArrayReleaseMode::abort);
}

VmObjectRef JavaObjectModel::NewPrimitiveArray(const DexClassId array_class, const JniPrimitiveKind kind,
                                               const JniSize length) {
    if (length < 0) {
        Fail(DexVmErrorReason::object_model_failure, "primitive array length is negative");
    }
    const auto bytes = 32ULL + static_cast<std::uint64_t>(length) * PrimitiveWidth(kind);
    JniObjectIdentity identity;
    last_payload_budget_failure.clear();
    try {
        identity = impl_->arrays->New(kind, length);
    } catch (const std::bad_alloc&) {
        // Keep the VM budget figures; an empty detail means the payload provider itself refused.
        throw DexVmError(DexVmErrorReason::heap_budget_exhausted,
                         "primitive payload allocation failed: length " + std::to_string(length) + ", element width " +
                             std::to_string(PrimitiveWidth(kind)) + "; " +
                             (last_payload_budget_failure.empty()
                                  ? std::string("payload provider refused the allocation")
                                  : last_payload_budget_failure));
    }
    try {
        Impl::Record record;
        record.kind = VmObjectKind::primitive_array;
        record.identity = identity;
        record.java_class = array_class;
        record.primitive_kind = kind;
        record.reserved_bytes = bytes;
        record.primitive_view = impl_->arrays->View(identity);
        return impl_->Register(std::move(record));
    } catch (...) {
        impl_->arrays->Delete(identity);
        throw;
    }
}

std::span<std::byte> JavaObjectModel::PrimitiveArrayBytes(VmObjectRef ref) const {
    static_cast<void>(PrimitiveArrayKind(ref));
    return std::visit(
        [](const auto& view) {
            const auto bytes = std::as_bytes(view.ReadOnlySpan());
            return std::span<std::byte>{const_cast<std::byte*>(bytes.data()), bytes.size()};
        },
        *impl_->At(ref).primitive_view);
}

memory::GuestAddress JavaObjectModel::PrimitiveArrayAddress(const VmObjectRef ref) const {
    static_cast<void>(PrimitiveArrayKind(ref));
    return impl_->arrays->Address(impl_->At(ref).identity);
}

std::shared_ptr<JavaPayloadHostBytes> JavaObjectModel::BorrowByteArray(VmObjectRef ref) {
    static_cast<void>(PrimitiveArrayKind(ref));
    auto& entry = impl_->borrowed_byte_arrays[ref.Value()];
    if (auto active = entry.lock()) return active;
    auto lease = impl_->arrays->BorrowHostByteArray(impl_->At(ref).identity);
    entry = lease;
    return lease;
}

JniPrimitiveKind JavaObjectModel::PrimitiveArrayKind(const VmObjectRef ref) const {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::primitive_array) {
        Fail(DexVmErrorReason::object_model_failure, "object is not a primitive array");
    }
    return record.primitive_kind;
}

std::uint64_t JavaObjectModel::GetPrimitiveElement(const VmObjectRef ref, const JniSize index) const {
    const auto& record = impl_->At(ref);
    if (!record.primitive_view || index < 0 || index >= ArrayLength(ref))
        throw JniArrayError(JniArrayErrorReason::invalid_region, "primitive array index out of range");
    return std::visit(
        [index](const auto& view) -> std::uint64_t {
            using T = decltype(view.Read(0));
            const auto value = view.Read(static_cast<std::size_t>(index));
            if constexpr (std::is_same_v<T, float>)
                return std::bit_cast<std::uint32_t>(value);
            else if constexpr (std::is_same_v<T, double>)
                return std::bit_cast<std::uint64_t>(value);
            else
                return static_cast<std::make_unsigned_t<T>>(value);
        },
        *record.primitive_view);
}

void JavaObjectModel::SetPrimitiveElement(VmObjectRef ref, JniSize index, std::uint64_t bits) {
    const auto& record = impl_->At(ref);
    if (!record.primitive_view || index < 0 || index >= ArrayLength(ref))
        throw JniArrayError(JniArrayErrorReason::invalid_region, "primitive array index out of range");
    std::visit(
        [index, bits](const auto& view) {
            using T = decltype(view.Read(0));
            T value;
            if constexpr (std::is_same_v<T, float>)
                value = std::bit_cast<float>(static_cast<std::uint32_t>(bits));
            else if constexpr (std::is_same_v<T, double>)
                value = std::bit_cast<double>(bits);
            else
                value = static_cast<T>(bits);
            view.Write(static_cast<std::size_t>(index), value);
        },
        *record.primitive_view);
}

void JavaObjectModel::CopyPrimitiveElements(VmObjectRef source, JniSize from, VmObjectRef target, JniSize to,
                                            JniSize length) {
    impl_->arrays->Copy(impl_->At(source).identity, from, impl_->At(target).identity, to, length);
}

void JavaObjectModel::FillPrimitiveData(VmObjectRef ref, std::span<const std::byte> bytes) {
    const auto& record = impl_->At(ref);
    if (!record.primitive_view) Fail(DexVmErrorReason::object_model_failure, "fill requires primitive array");
    std::visit(
        [&](const auto& view) {
            using T = decltype(view.Read(0));
            if (bytes.size() % sizeof(T) || bytes.size() / sizeof(T) > view.Size())
                throw JniArrayError(JniArrayErrorReason::invalid_region, "primitive fill exceeds array");
            // Bulk copy accepts unaligned DEX payload bytes; accessor uses memcpy.
            view.WriteRegion(0, reinterpret_cast<const T*>(bytes.data()), bytes.size() / sizeof(T));
        },
        *record.primitive_view);
}

VmObjectRef JavaObjectModel::NewObjectArray(const DexClassId array_class, const DexClassId element_class,
                                            const JniSize length) {
    if (length < 0) {
        Fail(DexVmErrorReason::object_model_failure, "object array length is negative");
    }
    const auto bytes = EstimateObjectArrayBytes(length);
    impl_->Reserve(bytes);
    Impl::Record record;
    record.kind = VmObjectKind::object_array;
    if (impl_->interop.object_arrays != nullptr) {
        if (!impl_->interop.publish_class) {
            Fail(DexVmErrorReason::object_model_failure, "JNI object array class publisher is not installed");
        }
        record.identity = impl_->interop.object_arrays->New(impl_->interop.publish_class(element_class), length);
    } else {
        record.identity = impl_->NextVmIdentity();
        if (impl_->free_fallback_object_arrays.empty()) {
            record.storage = static_cast<std::uint32_t>(impl_->fallback_object_arrays.size());
            impl_->fallback_object_arrays.push_back(
                Impl::ObjectArray{element_class, std::vector<VmObjectRef>(static_cast<std::size_t>(length))});
        } else {
            record.storage = impl_->free_fallback_object_arrays.back();
            impl_->free_fallback_object_arrays.pop_back();
            auto& reused = impl_->fallback_object_arrays[record.storage];
            reused.element_class = element_class;
            reused.elements.assign(static_cast<std::size_t>(length), VmObjectRef{});
        }
    }
    record.java_class = array_class;
    record.reserved_bytes = bytes;
    return impl_->Register(std::move(record));
}

DexClassId JavaObjectModel::ObjectArrayElementClass(const VmObjectRef ref) const {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::object_array) {
        Fail(DexVmErrorReason::object_model_failure, "object is not an object array");
    }
    if (impl_->interop.object_arrays == nullptr) {
        return impl_->fallback_object_arrays[record.storage].element_class;
    }
    if (!impl_->interop.resolve_class) {
        Fail(DexVmErrorReason::object_model_failure, "JNI object array class resolver is not installed");
    }
    return impl_->interop.resolve_class(impl_->interop.object_arrays->ElementClass(record.identity));
}

VmObjectRef JavaObjectModel::GetObjectElement(const VmObjectRef ref, const JniSize index) {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::object_array) {
        Fail(DexVmErrorReason::object_model_failure, "object is not an object array");
    }
    if (impl_->interop.object_arrays == nullptr) {
        const auto& array = impl_->fallback_object_arrays[record.storage];
        if (index < 0 || static_cast<std::size_t>(index) >= array.elements.size()) {
            Fail(DexVmErrorReason::object_model_failure, "object array index is out of range");
        }
        return array.elements[static_cast<std::size_t>(index)];
    }
    const auto value = impl_->interop.object_arrays->Get(record.identity, index);
    return value.has_value() ? FromIdentity(value->object) : VmObjectRef{};
}

void JavaObjectModel::SetObjectElement(const VmObjectRef ref, const JniSize index, const VmObjectRef value) {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::object_array) {
        Fail(DexVmErrorReason::object_model_failure, "object is not an object array");
    }
    if (impl_->interop.object_arrays == nullptr) {
        auto& array = impl_->fallback_object_arrays[record.storage];
        if (index < 0 || static_cast<std::size_t>(index) >= array.elements.size()) {
            Fail(DexVmErrorReason::object_model_failure, "object array index is out of range");
        }
        array.elements[static_cast<std::size_t>(index)] = value;
        return;
    }
    std::optional<JniObjectValue> stored;
    if (value.IsValid()) {
        stored = JniObjectValue{ToIdentity(value), impl_->interop.publish_class(ObjectClass(value))};
    }
    impl_->interop.object_arrays->Set(record.identity, index, stored);
}

void JavaObjectModel::CopyObjectElementsWithin(const VmObjectRef ref, const JniSize source, const JniSize target,
                                               const JniSize length) {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::object_array)
        Fail(DexVmErrorReason::object_model_failure, "object is not an object array");
    const auto size = ArrayLength(ref);
    if (length < 0 || source < 0 || target < 0 || source > size - length || target > size - length)
        Fail(DexVmErrorReason::object_model_failure, "object array copy range is out of bounds");
    if (impl_->interop.object_arrays != nullptr) {
        impl_->interop.object_arrays->CopyWithin(record.identity, source, target, length);
        return;
    }
    auto& elements = impl_->fallback_object_arrays[record.storage].elements;
    if (source < target)
        std::copy_backward(elements.begin() + source, elements.begin() + source + length,
                           elements.begin() + target + length);
    else if (source > target)
        std::copy(elements.begin() + source, elements.begin() + source + length, elements.begin() + target);
}

JniSize JavaObjectModel::ArrayLength(const VmObjectRef ref) const {
    const auto& record = impl_->At(ref);
    if (record.kind == VmObjectKind::primitive_array) {
        return static_cast<JniSize>(std::visit([](const auto& v) { return v.Size(); }, *record.primitive_view));
    }
    if (record.kind == VmObjectKind::external) return impl_->arrays->Length(record.identity);
    if (record.kind == VmObjectKind::object_array) {
        return impl_->interop.object_arrays != nullptr
                   ? impl_->interop.object_arrays->Length(record.identity)
                   : static_cast<JniSize>(impl_->fallback_object_arrays[record.storage].elements.size());
    }
    Fail(DexVmErrorReason::object_model_failure, "object is not an array");
}

VmObjectRef JavaObjectModel::CloneObject(const VmObjectRef source) {
    // Capture identity fields before New* reallocates records/storage.
    // New header (handle, identity, lock) is allocated; only payload is
    // copied, matching AOSP dvmCloneObject's memcpy past sizeof(Object).
    switch (Kind(source)) {
    case VmObjectKind::vm_instance: {
        const auto java_class = ObjectClass(source);
        const auto source_span = InstanceSlots(source);
        const std::vector<Slot> source_slots(source_span.begin(), source_span.end());
        const auto clone = NewInstance(java_class, static_cast<std::uint16_t>(source_slots.size()));
        auto target_slots = InstanceSlots(clone);
        std::copy(source_slots.begin(), source_slots.end(), target_slots.begin());
        return clone;
    }
    case VmObjectKind::primitive_array: {
        const auto java_class = ObjectClass(source);
        const auto kind = PrimitiveArrayKind(source);
        const auto source_identity = impl_->At(source).identity;
        const auto length = impl_->arrays->Length(source_identity);
        const auto clone = NewPrimitiveArray(java_class, kind, length);
        if (length > 0) {
            impl_->arrays->Copy(source_identity, 0, impl_->At(clone).identity, 0, length);
        }
        return clone;
    }
    case VmObjectKind::object_array: {
        const auto java_class = ObjectClass(source);
        const auto element_class = ObjectArrayElementClass(source);
        const auto length = ArrayLength(source);
        const auto clone = NewObjectArray(java_class, element_class, length);
        for (JniSize index = 0; index < length; ++index) {
            SetObjectElement(clone, index, GetObjectElement(source, index));
        }
        return clone;
    }
    case VmObjectKind::host_backed:
    case VmObjectKind::class_object:
    case VmObjectKind::external: break;
    }
    Fail(DexVmErrorReason::object_model_failure, "clone is not supported for this object kind");
}

void JavaObjectModel::WriteByteRegion(const VmObjectRef ref, const JniSize start,
                                      const std::span<const std::byte> bytes) {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::primitive_array || record.primitive_kind != JniPrimitiveKind::byte) {
        Fail(DexVmErrorReason::object_model_failure, "bulk byte write requires a byte array");
    }
    std::vector<JniByte> staged(bytes.size());
    std::memcpy(staged.data(), bytes.data(), bytes.size());
    impl_->arrays->SetRegion(record.identity, start, JniPrimitiveArrayData{std::move(staged)});
}

std::vector<std::byte> JavaObjectModel::ReadByteRegion(const VmObjectRef ref, const JniSize start,
                                                       const JniSize length) const {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::primitive_array || record.primitive_kind != JniPrimitiveKind::byte) {
        Fail(DexVmErrorReason::object_model_failure, "bulk byte read requires a byte array");
    }
    const auto data = impl_->arrays->Region(record.identity, start, length);
    const auto& typed = std::get<std::vector<JniByte>>(data);
    std::vector<std::byte> out(typed.size());
    std::memcpy(out.data(), typed.data(), typed.size());
    return out;
}

VmObjectRef JavaObjectModel::ClassObject(const DexClassId java_class) {
    const auto found = impl_->class_objects.find(java_class.Value());
    if (found != impl_->class_objects.end()) return found->second;
    const auto bytes = 48ULL + static_cast<std::uint64_t>(impl_->class_slots) * sizeof(Slot);
    impl_->Reserve(bytes);
    Impl::Record record;
    record.kind = VmObjectKind::class_object;
    record.identity = impl_->NextVmIdentity();
    record.java_class = impl_->class_class;
    record.host_state = java_class.Value();
    record.reserved_bytes = bytes;
    if (impl_->free_instance_storage.empty()) {
        record.storage = static_cast<std::uint32_t>(impl_->instance_storage.size());
        impl_->instance_storage.emplace_back(impl_->class_slots, Slot{});
    } else {
        record.storage = impl_->free_instance_storage.back();
        impl_->free_instance_storage.pop_back();
        impl_->instance_storage[record.storage].assign(impl_->class_slots, Slot{});
    }
    if (!impl_->class_descriptor_resolver) {
        Fail(DexVmErrorReason::object_model_failure, "class descriptor resolver is not installed");
    }
    record.identity_hash = Impl::ClassIdentityHash(impl_->class_descriptor_resolver(java_class));
    const auto handle = impl_->Register(std::move(record));
    impl_->class_objects.emplace(java_class.Value(), handle);
    return handle;
}

DexClassId JavaObjectModel::ClassOfClassObject(const VmObjectRef ref) const {
    const auto& record = impl_->At(ref);
    if (record.kind != VmObjectKind::class_object) {
        const auto message = "object is not a class object: " +
                             (impl_->class_descriptor_resolver ? impl_->class_descriptor_resolver(record.java_class)
                                                               : std::string("<unknown class>"));
        Fail(DexVmErrorReason::object_model_failure, message.c_str());
    }
    return DexClassId(static_cast<std::uint32_t>(record.host_state));
}

void JavaObjectModel::SetEmergencyBudgetSource(std::function<EmergencyAllocationBudget*()> source) {
    impl_->emergency_budget_source = std::move(source);
}

std::uint64_t JavaObjectModel::AllocatedBytes() const noexcept {
    return impl_->allocated_bytes;
}

std::uint64_t JavaObjectModel::ObjectCount() const noexcept {
    return impl_->object_count;
}

std::uint64_t JavaObjectModel::HeapTargetBytes() const noexcept {
    return impl_->heap_target_bytes;
}

std::uint64_t JavaObjectModel::HeapGrowthLimitBytes() const noexcept {
    return impl_->config.heap_growth_limit_bytes;
}

std::uint64_t JavaObjectModel::NormalHeapGrowthLimitBytes() const noexcept {
    return impl_->normal_growth_limit_bytes;
}

bool JavaObjectModel::HasPendingGcRequest() const noexcept {
    return impl_->gc_requested;
}

bool JavaObjectModel::ShouldCollectFor(const std::uint64_t request_bytes) const noexcept {
    return HasPendingGcRequest() || request_bytes > impl_->heap_target_bytes ||
           impl_->allocated_bytes > impl_->heap_target_bytes - request_bytes;
}

void JavaObjectModel::AdjustTargetAfterGc() noexcept {
    const auto live = impl_->allocated_bytes;
    const auto utilization = impl_->utilization_units;
    auto target = live > UINT64_MAX / 1024U ? UINT64_MAX : (live * 1024U + utilization - 1U) / utilization;
    const auto add = [](const std::uint64_t left, const std::uint64_t right) {
        return left > UINT64_MAX - right ? UINT64_MAX : left + right;
    };
    target = std::clamp(target, add(live, impl_->config.min_free_bytes), add(live, impl_->config.max_free_bytes));
    impl_->heap_target_bytes = std::min(target, impl_->config.heap_growth_limit_bytes);
    impl_->gc_requested = false;
}

bool JavaObjectModel::GrowFor(const std::uint64_t request_bytes) noexcept {
    if (request_bytes > impl_->config.heap_growth_limit_bytes ||
        impl_->allocated_bytes > impl_->config.heap_growth_limit_bytes - request_bytes)
        return false;
    const auto projected = impl_->allocated_bytes + request_bytes;
    const auto utilization = impl_->utilization_units;
    auto target = projected > UINT64_MAX / 1024U ? UINT64_MAX : (projected * 1024U + utilization - 1U) / utilization;
    const auto add = [](const std::uint64_t left, const std::uint64_t right) {
        return left > UINT64_MAX - right ? UINT64_MAX : left + right;
    };
    target =
        std::clamp(target, add(projected, impl_->config.min_free_bytes), add(projected, impl_->config.max_free_bytes));
    impl_->heap_target_bytes =
        std::max(impl_->heap_target_bytes, std::min(target, impl_->config.heap_growth_limit_bytes));
    return true;
}

std::uint64_t JavaObjectModel::EstimateInstanceBytes(const std::uint16_t slot_count) noexcept {
    return 32ULL + static_cast<std::uint64_t>(slot_count) * 8ULL;
}

std::uint64_t JavaObjectModel::EstimateStringBytes(const std::size_t code_units) noexcept {
    return EstimateInstanceBytes(4) + 32ULL + static_cast<std::uint64_t>(code_units) * sizeof(JniChar);
}

std::uint64_t JavaObjectModel::EstimatePrimitiveArrayBytes(const JniPrimitiveKind kind, const JniSize length) {
    return 32ULL + static_cast<std::uint64_t>(length) * PrimitiveWidth(kind);
}

std::uint64_t JavaObjectModel::EstimateObjectArrayBytes(const JniSize length) {
    return 32ULL + static_cast<std::uint64_t>(length) * 4ULL;
}

}  // namespace ogplay::runtime::dexvm

namespace ogplay::runtime::dexvm {
std::uint64_t JavaObjectModel::MaximumHeapBytes() const noexcept {
    return impl_->config.maximum_heap_bytes;
}
}  // namespace ogplay::runtime::dexvm

namespace ogplay::runtime::dexvm {
float JavaObjectModel::TargetHeapUtilization() const noexcept {
    return static_cast<float>(impl_->utilization_units) / 1024.0F;
}

void JavaObjectModel::SetTargetHeapUtilization(float value) noexcept {
    impl_->utilization_units = static_cast<std::uint32_t>(std::clamp(value, 0.2F, 0.8F) * 1024.0F);
}

void JavaObjectModel::ClearGrowthLimit() noexcept {
    impl_->config.heap_growth_limit_bytes = impl_->config.maximum_heap_bytes;
}

std::uint64_t JavaObjectModel::NativeAllocatedBytes() const noexcept {
    return impl_->native_bytes;
}

bool JavaObjectModel::RegisterNativeAllocation(std::uint64_t bytes) {
    if (bytes > UINT64_MAX - impl_->native_bytes) throw std::overflow_error("native allocation accounting overflow");
    impl_->native_bytes += bytes;
    return impl_->native_bytes > impl_->native_watermark;
}

void JavaObjectModel::RegisterNativeFree(std::uint64_t bytes) noexcept {
    if (bytes <= impl_->native_bytes) impl_->native_bytes -= bytes;
}

void JavaObjectModel::UpdateNativeWatermark() noexcept {
    const auto bytes = impl_->native_bytes;
    const auto free = std::clamp(bytes / impl_->utilization_units * (1024U - impl_->utilization_units),
                                 impl_->config.min_free_bytes, impl_->config.max_free_bytes);
    impl_->native_watermark = bytes > UINT64_MAX - free ? UINT64_MAX : bytes + free;
}
}  // namespace ogplay::runtime::dexvm
