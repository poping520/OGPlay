#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "ogplay/runtime/dexvm/dexvm_types.h"
#include "ogplay/runtime/jni/jni.h"
#include "ogplay/runtime/jni/jni_array.h"
#include "ogplay/runtime/jni/jni_object.h"
#include "ogplay/runtime/jni/jni_object_array.h"

namespace ogplay::runtime::dexvm {

class VmExecutionLock;
class DexClassLinker;

// Session-level unified Java object model (02 §6). Four identity forms share
// one register-width handle space (VmObjectRef; 0 = null):
//   - VM instances: interpreter-owned field slot boards
//   - host-backed instances: intrinsic classes with an opaque host state
//   - primitive arrays: stable payloads shared by JNI and the interpreter
//   - object arrays and class objects: interpreter-owned
// Objects never move while live. GC may reuse an internal handle after the
// object dies, so guest-visible identity is carried separately from handles.

enum class SlotTag : std::uint8_t {
    uninit,
    cat1,
    wide_lo,
    wide_hi,
    ref,
};

struct Slot final {
    std::uint32_t bits{};
    SlotTag tag{SlotTag::uninit};
};

enum class VmObjectKind : std::uint8_t {
    vm_instance,
    host_backed,
    primitive_array,
    object_array,
    class_object,
    external,
};

struct EmergencyAllocationBudget final {
    std::uint32_t depth{};
    std::uint64_t remaining{};
    std::uint64_t context_token{};
};

struct JavaObjectModelConfig final {
    // AOSP API19 phone-xhdpi-1024-dalvik-heap.mk, matching our 1 GiB device facts.
    std::uint64_t initial_heap_target_bytes{8ULL * 1024ULL * 1024ULL};
    std::uint64_t heap_growth_limit_bytes{96ULL * 1024ULL * 1024ULL};
    std::uint64_t maximum_heap_bytes{256ULL * 1024ULL * 1024ULL};
    std::uint32_t target_utilization_percent{75};
    // The profile's own minimum is 512 KiB. Collections stop the VM here, so they keep
    // the largest gap that profile allows and run less often.
    std::uint64_t min_free_bytes{8ULL * 1024ULL * 1024ULL};
    std::uint64_t max_free_bytes{8ULL * 1024ULL * 1024ULL};
};

// Session-owned JNI object services used to keep interpreted and native
// code on one identity/storage path. Class callbacks are supplied by the
// integration layer because dexvm must not depend on the JNI class registry.
struct JavaObjectInterop final {
    JniObjectArrayStore* object_arrays{};
    std::function<JniObjectIdentity(DexClassId)> publish_class;
    std::function<DexClassId(JniObjectIdentity)> resolve_class;
    std::function<DexClassId(JniObjectIdentity)> resolve_object_class;
    std::function<std::pair<DexClassId, DexClassId>(JniObjectIdentity)> resolve_object_array_class;
    std::function<std::optional<std::uint16_t>(DexClassId)> resolve_instance_slots;
    std::function<DexClassId(JniPrimitiveKind)> resolve_primitive_array_class;
    // The VM class a published JNI class reference stands for, if any.
    std::function<std::optional<DexClassId>(JniObjectIdentity)> resolve_class_mirror;
};

struct GcMarkResult final {
    std::vector<bool> marked;
    std::uint64_t live_bytes{};
    std::uint64_t garbage_bytes{};
    std::uint64_t live_objects{};
    std::uint64_t garbage_objects{};

    [[nodiscard]] bool IsMarked(VmObjectRef ref) const noexcept {
        return ref.IsValid() && ref.Value() <= marked.size() && marked[ref.Value() - 1U];
    }
};

struct GcSweepHooks final {
    std::function<bool(VmObjectRef, VmObjectKind, DexClassId, std::uint64_t)> before_release;
};

struct GcSweepResult final {
    std::uint64_t freed_bytes{};
    std::uint64_t freed_objects{};
    std::uint64_t host_destructors_run{};
};

class JavaObjectModel final : public JniStringBackend {
public:
    using RootVisitor = std::function<void(VmObjectRef)>;
    JavaObjectModel(JniPrimitiveArrayStore& arrays, JavaObjectModelConfig config = {}, JavaObjectInterop interop = {});
    ~JavaObjectModel() override;
    void SetPrimitiveAllocationMutex(VmExecutionLock& mutex);
    void CopyPrimitiveElements(VmObjectRef source, JniSize from, VmObjectRef target, JniSize to, JniSize length);
    void FillPrimitiveData(VmObjectRef array, std::span<const std::byte> bytes);
    JavaObjectModel(const JavaObjectModel&) = delete;
    JavaObjectModel& operator=(const JavaObjectModel&) = delete;

    // Core class ids used for objects created without explicit class
    // context (strings flowing in from JNI, class objects).
    void SetCoreClasses(DexClassLinker& linker, DexClassId string_class, DexClassId class_class);
    // Class handles and linker ids depend on catalog assembly order. Supplying
    // the descriptor resolver lets class-object identity remain stable when
    // platform shapes are inserted or reordered.
    void SetClassDescriptorResolver(std::function<std::string(DexClassId)> resolver);

    [[nodiscard]] VmObjectRef FromIdentity(JniObjectIdentity identity);
    [[nodiscard]] JniObjectIdentity ToIdentity(VmObjectRef ref) const;
    [[nodiscard]] VmObjectKind Kind(VmObjectRef ref) const;
    [[nodiscard]] DexClassId ObjectClass(VmObjectRef ref) const;
    // Java identity hash: 0 for null, stable for the lifetime of a live
    // object, and intentionally independent from VmObjectRef/storage reuse.
    [[nodiscard]] std::int32_t IdentityHashCode(VmObjectRef ref) const;
    [[nodiscard]] bool IsValidRef(VmObjectRef ref) const noexcept;
    [[nodiscard]] VmObjectRef ResolveJniRoot(JniObjectIdentity identity);
    [[nodiscard]] VmObjectRef FindIdentity(JniObjectIdentity identity) const noexcept;
    void VisitPermanentRoots(const RootVisitor& visitor) const;
    // Inspection under the VM execution lock; visitor must not allocate objects.
    void VisitLiveObjects(const RootVisitor& visitor) const;
    // The reference slot a class does not keep alive, or a negative value. Asked once per class.
    using WeakSlotOf = std::function<std::int32_t(DexClassId)>;
    [[nodiscard]] GcMarkResult
    MarkReachable(const std::vector<VmObjectRef>& roots,
                  const std::function<void(VmObjectRef, const RootVisitor&)>& trace_host_edges,
                  const WeakSlotOf& weak_slot = {});
    // Marks everything reachable from seeds on top of an earlier mark of the same
    // collection. Totals are stale until TallyMark.
    void ExtendMark(GcMarkResult& mark, const std::vector<VmObjectRef>& seeds,
                    const std::function<void(VmObjectRef, const RootVisitor&)>& trace_host_edges,
                    const WeakSlotOf& weak_slot = {});
    void TallyMark(GcMarkResult& mark) const;
    // Dead handles and identities stop resolving and the heap charge is returned at
    // once. With defer_storage their host storage waits for ReclaimStorage, which
    // also recycles the handles; the next mark finishes whatever is left.
    [[nodiscard]] GcSweepResult Sweep(const GcMarkResult& mark, const GcSweepHooks& hooks, bool defer_storage = false);
    [[nodiscard]] bool StoragePending() const noexcept;
    void ReclaimStorage(std::size_t maximum_objects = SIZE_MAX);

    void SetInstanceAllocationObserver(std::function<void(VmObjectRef)> observer);
    [[nodiscard]] VmObjectRef NewInstance(DexClassId java_class, std::uint16_t slot_count);
    // Threaded success paths. Misses leave storage untouched for checked execution.
    [[nodiscard]] std::span<Slot> TryInstanceSlots(VmObjectRef ref);
    [[nodiscard]] bool TryArrayAccess(VmObjectRef ref, std::uint32_t index, std::uint8_t opcode, std::uint64_t& bits);
    [[nodiscard]] std::span<Slot> InstanceSlots(VmObjectRef ref);

    [[nodiscard]] VmObjectRef NewHostBacked(DexClassId java_class, std::uint64_t host_state);
    [[nodiscard]] std::uint64_t HostState(VmObjectRef ref) const;
    void SetHostState(VmObjectRef ref, std::uint64_t host_state);

    [[nodiscard]] VmObjectRef NewString(std::u16string_view value);
    [[nodiscard]] VmObjectRef InternString(std::u16string_view value);
    [[nodiscard]] VmObjectRef InternString(VmObjectRef value);
    [[nodiscard]] JniSize StringLength(VmObjectRef ref) const;
    [[nodiscard]] std::u16string StringRegion(VmObjectRef ref, JniSize start, JniSize length) const;
    [[nodiscard]] std::u16string StringValue(VmObjectRef ref) const;
    [[nodiscard]] bool IsString(VmObjectRef ref) const noexcept;
    // The String must remain reachable while the view is in use.
    [[nodiscard]] std::u16string_view StringChars(VmObjectRef ref) const;
    [[nodiscard]] std::int32_t StringHashCode(VmObjectRef ref);
    [[nodiscard]] bool StringEquals(VmObjectRef left, VmObjectRef right) const;

    [[nodiscard]] std::shared_ptr<void> Lock() const override;
    [[nodiscard]] JniObjectIdentity Create(std::span<const JniChar> utf16) override;
    [[nodiscard]] bool Contains(JniObjectIdentity string) const override;
    [[nodiscard]] JniSize Length(JniObjectIdentity string) const override;
    [[nodiscard]] JniSize ModifiedUtf8Length(JniObjectIdentity string) const override;
    void ReadRegion(JniObjectIdentity string, JniSize start, JniSize length, const RegionReader& read) const override;
    [[nodiscard]] std::vector<std::uint8_t> ModifiedUtf8Region(JniObjectIdentity string, JniSize start,
                                                               JniSize length) const override;
    [[nodiscard]] JniStringAccess Acquire(JniObjectIdentity string, JniStringAccessKind kind) override;
    bool Release(JniObjectIdentity string, JniStringAccessKind kind) override;

    [[nodiscard]] std::u16string_view CharArrayChars(VmObjectRef ref) const;
    void WriteCharArray(VmObjectRef ref, std::span<const JniChar> chars);

    [[nodiscard]] VmObjectRef NewPrimitiveArray(DexClassId array_class, JniPrimitiveKind kind, JniSize length);
    [[nodiscard]] JniPrimitiveKind PrimitiveArrayKind(VmObjectRef ref) const;
    [[nodiscard]] memory::GuestAddress PrimitiveArrayAddress(VmObjectRef ref) const;
    // Rooted synchronous consumers under the VM execution lock only.
    [[nodiscard]] std::span<std::byte> PrimitiveArrayBytes(VmObjectRef ref) const;
    // Under the VM lock. The byte[] is a GC root while any copy of the
    // returned lease exists. Release every lease before VM teardown.
    [[nodiscard]] std::shared_ptr<JavaPayloadHostBytes> BorrowByteArray(VmObjectRef ref);
    [[nodiscard]] std::uint64_t GetPrimitiveElement(VmObjectRef ref, JniSize index) const;
    void SetPrimitiveElement(VmObjectRef ref, JniSize index, std::uint64_t bits);

    [[nodiscard]] VmObjectRef NewObjectArray(DexClassId array_class, DexClassId element_class, JniSize length);
    [[nodiscard]] DexClassId ObjectArrayElementClass(VmObjectRef ref) const;
    [[nodiscard]] VmObjectRef GetObjectElement(VmObjectRef ref, JniSize index);
    void SetObjectElement(VmObjectRef ref, JniSize index, VmObjectRef value);
    void CopyObjectElementsWithin(VmObjectRef ref, JniSize source, JniSize target, JniSize length);

    [[nodiscard]] JniSize ArrayLength(VmObjectRef ref) const;

    // Object.clone payload copy (AOSP dvmCloneObject): new identity and
    // header, shallow-copied instance slots or array elements. Supports
    // vm_instance, primitive_array, and object_array; other kinds fail.
    [[nodiscard]] VmObjectRef CloneObject(VmObjectRef source);

    // Bulk byte-array transfer (intrinsic IO paths).
    void WriteByteRegion(VmObjectRef ref, JniSize start, std::span<const std::byte> bytes);
    [[nodiscard]] std::vector<std::byte> ReadByteRegion(VmObjectRef ref, JniSize start, JniSize length) const;

    [[nodiscard]] VmObjectRef ClassObject(DexClassId java_class);
    [[nodiscard]] DexClassId ClassOfClassObject(VmObjectRef ref) const;

    // Queried under the execution lock. The owner returns its active context's
    // budget only during emergency allocation, otherwise nullptr. Budgets must
    // remain alive until synchronous allocation and rollback have completed.
    void SetEmergencyBudgetSource(std::function<EmergencyAllocationBudget*()> source);

    [[nodiscard]] std::uint64_t AllocatedBytes() const noexcept;
    [[nodiscard]] std::uint64_t ObjectCount() const noexcept;
    [[nodiscard]] std::uint64_t HeapTargetBytes() const noexcept;
    [[nodiscard]] std::uint64_t HeapGrowthLimitBytes() const noexcept;
    // The ordinary device memory class stays fixed after clearGrowthLimit.
    [[nodiscard]] std::uint64_t NormalHeapGrowthLimitBytes() const noexcept;
    [[nodiscard]] std::uint64_t MaximumHeapBytes() const noexcept;
    [[nodiscard]] bool HasPendingGcRequest() const noexcept;
    [[nodiscard]] bool ShouldCollectFor(std::uint64_t request_bytes) const noexcept;
    void AdjustTargetAfterGc() noexcept;
    [[nodiscard]] float TargetHeapUtilization() const noexcept;
    void SetTargetHeapUtilization(float value) noexcept;
    void ClearGrowthLimit() noexcept;
    [[nodiscard]] std::uint64_t NativeAllocatedBytes() const noexcept;
    [[nodiscard]] bool RegisterNativeAllocation(std::uint64_t bytes);
    void RegisterNativeFree(std::uint64_t bytes) noexcept;
    void UpdateNativeWatermark() noexcept;
    [[nodiscard]] bool GrowFor(std::uint64_t request_bytes) noexcept;

    [[nodiscard]] static std::uint64_t EstimateInstanceBytes(std::uint16_t slot_count) noexcept;
    [[nodiscard]] static std::uint64_t EstimateStringBytes(std::size_t code_units) noexcept;
    [[nodiscard]] static std::uint64_t EstimatePrimitiveArrayBytes(JniPrimitiveKind kind, JniSize length);
    [[nodiscard]] static std::uint64_t EstimateObjectArrayBytes(JniSize length);

private:
    friend struct ConscryptResourceTestAccess;
    void ImportDeadArrayElements(GcMarkResult& mark);
    mutable std::size_t live_object_visits_{};
    [[nodiscard]] VmObjectRef RequireJniString(JniObjectIdentity identity) const;
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime::dexvm
