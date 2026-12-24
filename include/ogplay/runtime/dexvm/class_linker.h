#pragma once

#include "ogplay/runtime/common/guest_network_interface.h"
#include "ogplay/runtime/common/guest_memory_mappings.h"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ogplay/loader/dex.h"
#include "ogplay/loader/dex_class_data.h"
#include "ogplay/loader/dex_code.h"
#include "ogplay/runtime/dexvm/dexvm_types.h"
#include "ogplay/runtime/dexvm/fast_code.h"

namespace ogplay::base {
class Logger;
}

namespace ogplay::runtime::dexvm {

// Immutable DEX storage: application vectors or a retained external read-only slice.
struct DexFileBytes final {
    std::vector<std::uint8_t> owned;
    std::shared_ptr<const void> owner;
    std::span<const std::uint8_t> borrowed;

    DexFileBytes() = default;

    DexFileBytes(std::vector<std::uint8_t> bytes) : owned(std::move(bytes)) {}

    DexFileBytes(std::shared_ptr<const void> lifetime, std::span<const std::uint8_t> bytes)
        : owner(std::move(lifetime)), borrowed(bytes) {}

    [[nodiscard]] std::span<const std::uint8_t> Bytes() const { return owner ? borrowed : owned; }
};

struct IcuCommonData final {
    std::shared_ptr<const void> owner;
    std::span<const std::byte> bytes;
};

struct IntrinsicContext;
struct VmValue;
class Interpreter;
class VmExecutionLock;
using IntrinsicHandler = std::function<VmValue(IntrinsicContext&)>;
using HostStateDestructor = std::function<void(std::uint64_t)>;

// Narrow host facts needed by Java/JRE intrinsic families that used to live
// in dexvm_android. Callbacks keep core independent from DexVmAndroidContext.
struct CoreIntrinsicServices final {
    std::function<std::string()> application_classpath;
    std::function<std::vector<std::string>()> vm_property_assignments;

    struct Passwd final {
        std::string name;
        std::int32_t uid;
        std::int32_t gid;
        std::string directory;
        std::string shell;
    };

    std::function<std::optional<Passwd>(Interpreter&, std::int32_t)> guest_passwd;
    // Pinned ROM common data, mapped by integration from the payload.
    std::function<IcuCommonData()> icu_common_data;
    // Session-local simulated license responses only. Called under the VM lock,
    // at RSA/SHA-1 or RSA/SHA-256 verify final; an unknown signature keeps normal verification.
    struct LocalLicense final {
        std::vector<std::byte> digest;  // Its size tells SHA-1 (20) from SHA-256 (32).
        bool accepted{};
    };

    std::function<std::optional<LocalLicense>(std::span<const std::byte>)> local_license;
    std::function<void(Interpreter&, bool, std::span<const std::byte>)> write_standard_stream;
    IntrinsicHandler runtime_load;
    IntrinsicHandler runtime_load_library;
    // Uses the embedding process's existing guest allocator and direct-buffer
    // path; the mapping remains read-only and live until process/VM teardown.
    std::function<VmObjectRef(Interpreter&, std::span<const std::uint8_t>)> create_dex_buffer;
    std::uint32_t cpu_cores{1};
    // Process identity comes from the embedding runtime, never the host OS.
    std::function<std::int32_t()> process_id;
    std::function<std::int32_t()> process_uid;
    std::function<std::int32_t(Interpreter&)> current_thread_id;

    // In-process virtual processes behind ProcessManager and Posix
    // waitpid/kill. Each returns a pid (or 0) or a negative errno; unset
    // callbacks keep exec failing with ENOENT and waitpid with ECHILD.
    struct SpawnedProcess final {
        std::int32_t pid{};
        // Parent ends: the child's stdout (read), stdin (write), stderr (read).
        std::int32_t stdout_read{-1};
        std::int32_t stdin_write{-1};
        std::int32_t stderr_read{-1};
    };

    std::function<std::int32_t(
        const std::vector<std::string>& command, const std::optional<std::vector<std::string>>& environment,
        const std::optional<std::string>& working_directory, bool redirect_error_stream, SpawnedProcess& spawned)>
        spawn_process;
    // Blocks unless no_hang; the caller has released the VM execution lock.
    std::function<std::int32_t(std::int32_t pid, bool no_hang, std::int32_t& status)> wait_process;
    std::function<std::int32_t(std::int32_t pid, std::int32_t signal)> kill_process;
    std::function<const GuestMemoryMappings*()> memory_mappings;
    std::function<const std::vector<GuestNetworkInterface>&(Interpreter&)> network_interfaces;

    // Location names a sealed guest archive, never a host filesystem path.
    struct ClasspathResource final {
        std::string archive_path;
        std::string entry_name;
    };

    std::function<std::int32_t()> boot_classpath_size;
    std::function<std::optional<ClasspathResource>(std::string_view, std::int32_t)> find_boot_classpath_resource;
    // Unknown origins fail explicitly; nullopt means a missing entry only.
    std::function<std::optional<std::vector<std::byte>>(const ClasspathResource&)> read_classpath_resource;
    std::string default_timezone{"GMT"};
    std::function<VmObjectRef(Interpreter&, std::string_view, std::string_view)> singleton;
    std::function<std::int64_t()> current_time_millis;
    std::function<std::vector<std::string>()> process_environment;
};

// Class linking: registration, hierarchy resolution, field layout, vtable
// construction and lazy method precheck (docs/design/dexvm.md). Algorithm shape follows AOSP vm/oo/Class.cpp (vtable build) and
// vm/analysis/CodeVerify.cpp (structural precheck subset) at the pinned
// baseline; full dataflow verification is intentionally out of scope.

enum class MethodKind : std::uint8_t {
    interpreted,
    native,
    intrinsic,
    abstract,
};

struct VmClassLoaderId final {
    std::uint32_t value{};

    auto operator<=>(const VmClassLoaderId&) const = default;
};

struct DexUnitId final {
    std::uint32_t value{};

    [[nodiscard]] bool IsValid() const noexcept { return value != 0U; }

    auto operator<=>(const DexUnitId&) const = default;
};

inline constexpr VmClassLoaderId kBootstrapLoader{0};
inline constexpr VmClassLoaderId kApplicationLoader{1};

enum class DeclaredInvokeKind : std::uint8_t {
    direct,
    static_call,
    virtual_call,
    interface_call,
};

// The bytecode call category is part of method resolution.  In particular,
// invoke-direct, invoke-static and invoke-super must never share a cached
// answer merely because they name the same constant-pool entry.
enum class InvokeKind : std::uint8_t {
    virtual_call,
    interface_call,
    super_call,
    static_call,
    private_direct,
    constructor,
};

enum class ValueKind : std::uint8_t {
    cat1,
    wide,
    ref,
    void_value,
};

struct MethodShape final {
    ValueKind return_kind{ValueKind::void_value};
    std::vector<ValueKind> parameter_kinds;
    std::vector<std::uint16_t> parameter_word_offsets;
    std::uint16_t incoming_words{};
};

struct IntrinsicMethodDecl final {
    std::string name;
    std::string descriptor;
    bool is_static{};
    bool overridable{};
    std::uint32_t access_flags{};
    DeclaredInvokeKind invoke_kind{DeclaredInvokeKind::direct};
    bool must_override{};
    IntrinsicHandler implementation;
    bool guest_native{};
    // Diagnostic provenance only; never grants ROM or admission credit.
    std::string adapter_review;
};

struct IntrinsicFieldDecl final {
    std::string name;
    std::string descriptor;
    bool is_static{};
    std::uint32_t access_flags{};
    // Constant statics (Build.VERSION.SDK_INT) materialize at class
    // initialization; I / J / Z / Ljava/lang/String; are supported.
    bool has_constant{};
    std::int64_t integral{};
    std::string string_value;
    // Non-zero only for fields declared through the bound-field builder API.
    // The linker publishes the final VmFieldId into its per-VM binding table;
    // handlers retain only this stable declaration token.
    std::uint64_t binding_token{};
    std::optional<std::u16string> constant_utf16;
};

struct IntrinsicClassDecl final {
    std::string descriptor;
    std::optional<std::string> superclass;
    std::vector<std::string> interfaces;
    bool is_interface{};
    // The BootDex class is the sole definition; every native declaration in
    // that class is admitted to guest JNI without duplicating its member list.
    bool admit_boot_native_methods{};
    // Supplies members for the boot classpath class of the same name: the
    // first boot DEX definition merges into this declaration. Without it the
    // declaration is the whole class and every boot DEX copy is ignored.
    bool merges_boot_class{};
    std::uint32_t access_flags{};
    std::vector<IntrinsicMethodDecl> methods;
    std::vector<IntrinsicFieldDecl> fields;
    IntrinsicHandler clinit_implementation;
    HostStateDestructor host_state_destructor;
};

struct LinkedAnnotationValue final {
    // Define after the recursive pair element is complete (required by libstdc++).
    LinkedAnnotationValue();

    enum class Kind : std::uint8_t {
        byte_value,
        short_value,
        char_value,
        int_value,
        long_value,
        float_value,
        double_value,
        boolean_value,
        string_value,
        type_descriptor,
        enum_constant,
        array,
        annotation,
        null_reference,
        unsupported,
    };
    Kind kind{Kind::null_reference};
    std::int64_t integral{};
    double floating{};
    std::u16string text;
    std::string descriptor;
    std::string name;
    std::vector<LinkedAnnotationValue> values;
    std::string nested_type;
    std::vector<std::pair<std::string, LinkedAnnotationValue>> nested_elements;
};

struct LinkedAnnotation final {
    std::string type_descriptor;
    DexUnitId dex_unit;
    std::vector<std::pair<std::string, LinkedAnnotationValue>> elements;
};

struct LinkedField final {
    std::optional<std::uint32_t> dex_field_index;
    VmFieldId id;
    DexClassId owner;
    std::string name;
    std::string descriptor;
    std::uint32_t access_flags{};
    bool is_static{};
    bool is_unimplemented{};
    bool is_wide{};
    bool is_ref{};
    std::uint16_t slot{};
    std::optional<std::u16string> generic_signature;
    std::vector<LinkedAnnotation> runtime_annotations;
};

struct LinkedMethod final {
    std::optional<std::u16string> generic_signature;
    std::vector<LinkedAnnotation> runtime_annotations;
    std::vector<std::vector<LinkedAnnotation>> parameter_annotations;
    bool has_parameter_annotations{};
    VmMethodId id;
    DexClassId owner;
    std::string name;
    std::string descriptor;
    std::uint32_t access_flags{};
    MethodKind kind{MethodKind::interpreted};
    // Survey-only neutral stub for a member API 19 does not declare.
    bool survey_synthesized{};
    bool is_static{};
    bool overridable{};
    DeclaredInvokeKind declared_invoke_kind{DeclaredInvokeKind::direct};
    MethodShape shape;
    bool must_override{};
    char return_shorty{'V'};
    std::uint16_t ins_words{};
    std::int32_t vtable_index{-1};
    std::optional<loader::DexMethodCode> code;
    IntrinsicHandler implementation;
    std::string adapter_review;
    // Reviewed instance input seam; the ROM constructor body remains authoritative.
    IntrinsicHandler constructor_inputs;
    bool prechecked{};
    StringFastOp fast_op{};
    std::uint32_t nio_fast_op{};
    std::shared_ptr<FastCode> fast_code;
    std::optional<std::uint32_t> dex_method_index;
    std::optional<DexUnitId> dex_unit;
};

struct ReflectionClassSystemMetadata final {
    bool has_inner_class{};
    std::optional<std::string> inner_name;
    std::uint32_t inner_access_flags{};
    std::optional<DexClassId> enclosing_class;
    std::optional<VmMethodId> enclosing_method;
    std::vector<DexClassId> member_classes;
};

enum class ClinitState : std::uint8_t {
    uninitialized,
    initializing,
    initialized,
    failed,
};

struct LinkedClass final {
    DexClassId id;
    std::string descriptor;
    std::optional<DexClassId> super;
    VmClassLoaderId defining_loader{kBootstrapLoader};
    std::vector<DexClassId> direct_interfaces;
    std::vector<DexClassId> interfaces;  // direct + inherited, flattened
    std::uint32_t access_flags{};
    bool is_intrinsic{};
    bool is_boot_dex{};
    bool is_interface{};
    bool is_array{};
    bool admit_boot_native_methods{};
    bool merges_boot_class{};
    std::string array_element_descriptor;
    std::optional<DexClassId> array_element_class;
    std::uint16_t instance_slots{};
    std::vector<VmFieldId> own_instance_fields;
    std::vector<VmFieldId> own_static_fields;
    std::vector<VmMethodId> own_direct_methods;
    std::vector<VmMethodId> own_virtual_methods;
    std::vector<VmMethodId> vtable;
    std::optional<VmMethodId> clinit;
    ClinitState clinit_state{ClinitState::uninitialized};
    std::uint64_t clinit_thread{};
    std::vector<std::uint32_t> static_storage;  // raw slots (wide = 2)
    // Precomputed exact reference slots. Static storage itself is untagged,
    // so GC must derive this once from the declared field descriptors.
    std::vector<std::uint16_t> static_ref_slots;
    std::optional<std::uint32_t> dex_class_def_index;
    std::optional<DexUnitId> dex_unit;
    bool is_annotation_implementation{};
    bool is_proxy{};
    std::optional<DexClassId> annotation_interface;
    std::optional<std::u16string> generic_signature;
    std::vector<LinkedAnnotation> runtime_annotations;
    std::vector<std::pair<std::string, LinkedAnnotationValue>> annotation_defaults;
    IntrinsicHandler clinit_implementation;
    HostStateDestructor host_state_destructor;
    std::vector<IntrinsicFieldDecl> intrinsic_constants;
};

struct ResolvedCallSite final {
    VmMethodId method;
    DexClassId declared_owner;  // class named in the constant pool
    InvokeKind kind{InvokeKind::virtual_call};
    std::optional<std::uint16_t> vtable_slot;
};

struct ResolvedFieldRef final {
    VmFieldId field;
    DexClassId declared_owner;
};

// Gap survey record vocabulary. The source names who declares the reached
// surface; the channel names how the title reached it. Diagnostic only.
enum class GapSurveySource : std::uint8_t {
    intrinsic,  // handwritten intrinsic declaration with no handler
    bootdex,    // member owned by a BootDex class with no behavior
    missing,    // not declared by API19 at all (survey-synthesized stub)
};
enum class GapSurveyChannel : std::uint8_t { java, jni, reflection };
enum class GapSurveyKind : std::uint8_t { class_stub, method, field };
inline constexpr std::size_t kGapSurveyChannelCount = 3U;
inline constexpr std::size_t kGapSurveyStackFrames = 5U;

// One platform surface the running title reached but the catalogs do not
// implement, with how often it was hit (survey mode only). The first three
// members keep their historical order.
struct GapSurveyHit final {
    std::string owner_descriptor;
    std::string member;  // empty when the whole class was missing
    std::uint32_t hits{};
    GapSurveyKind kind{GapSurveyKind::method};
    GapSurveySource source{GapSurveySource::missing};
    GapSurveyChannel first_channel{GapSurveyChannel::java};
    std::array<std::uint32_t, kGapSurveyChannelCount> channel_hits{};
    std::uint64_t first_hit_index{};  // 1-based position in the whole hit stream
    std::uint64_t first_uptime_ms{};
    bool first_caller_bootdex{};           // top guest frame was BootDex original code
    std::vector<std::string> first_stack;  // innermost first, <= 5 frames
};

// Context passed to RecordGapSurveyHit; stack is only built on a first hit.
struct GapSurveyContext final {
    GapSurveyKind kind{GapSurveyKind::method};
    GapSurveySource source{GapSurveySource::missing};
    GapSurveyChannel channel{GapSurveyChannel::java};
    // Called only when the entry is new; returns innermost-first frames and
    // whether the immediate caller is BootDex code.
    std::function<std::vector<std::string>(bool& caller_bootdex)> capture_stack;
};

class DexClassLinker final {
public:
    DexClassLinker();
    ~DexClassLinker();
    DexClassLinker(const DexClassLinker&) = delete;
    DexClassLinker& operator=(const DexClassLinker&) = delete;

    void RegisterIntrinsics(std::span<const IntrinsicClassDecl> catalog);
    // Call once per boot classpath DEX, in classpath order. The first
    // definition of a descriptor wins; later boot copies are ignored.
    DexUnitId RegisterBootDex(DexFileBytes dex_bytes);
    // Register the ordered application group once, before Link(). The main unit is its cookie.
    DexUnitId RegisterDex(std::vector<std::uint8_t> dex_bytes,
                          std::vector<std::vector<std::uint8_t>> secondary_dex_bytes = {});
    void Link();
    // Runtime mutations and resolution are serialized by the VM execution lock.
    [[nodiscard]] DexUnitId OpenDex(std::vector<std::uint8_t> bytes,
                                    const std::function<void(std::span<const std::uint8_t>)>& write_output);
    [[nodiscard]] std::optional<DexUnitId> ApplicationUnit() const;
    [[nodiscard]] std::span<const DexUnitId> ApplicationUnits() const;
    [[nodiscard]] bool IsApplicationDex(DexUnitId unit) const;
    [[nodiscard]] bool IsUserDex(DexUnitId unit) const;
    void CloseDex(DexUnitId unit);
    [[nodiscard]] std::optional<DexClassId> DefineDexClass(DexUnitId unit, VmClassLoaderId loader,
                                                           std::string_view descriptor);
    void SetLoaderResolver(VmExecutionLock* lock,
                           std::function<DexClassId(VmClassLoaderId, std::string_view)> resolver);
    // Replay early link warnings when the session logger becomes available.
    void SetLogger(base::Logger* logger);
    // Diagnostic snapshot; links without initialization and preserves per-class failures.
    [[nodiscard]] std::string DumpSurfaceJson();

    [[nodiscard]] bool IsLinked() const noexcept;
    [[nodiscard]] std::optional<DexClassId> FindClass(std::string_view descriptor) const;
    [[nodiscard]] std::optional<DexClassId> FindClass(VmClassLoaderId defining_loader,
                                                      std::string_view descriptor) const;
    [[nodiscard]] std::optional<DexClassId> FindInitiatedClass(VmClassLoaderId loader,
                                                               std::string_view descriptor) const;
    // Completes deferred hierarchy linking when a registered class is first
    // used. Unavailable hierarchy nodes fail here (or become recorded survey
    // stubs in gap-survey mode), never during the whole-DEX startup scan.
    void EnsureClassLinked(DexClassId id);
    void ValidateLoaderConstraints(DexClassId id);
    // Resolves (and synthesizes on first use) an array class.
    [[nodiscard]] DexClassId ResolveDescriptor(std::string_view descriptor);
    [[nodiscard]] DexClassId ResolveDescriptor(std::string_view descriptor, VmClassLoaderId loader);
    [[nodiscard]] DexClassId ResolveDescriptor(std::string_view descriptor, DexClassId caller);
    [[nodiscard]] DexClassId ArrayClass(DexClassId component);

    // After Link(): synthesize a concrete class that implements an already
    // loaded annotation interface. Storage is appended to the stable deque;
    // existing class/method identities are not rewritten.
    [[nodiscard]] DexClassId DefineRestrictedAnnotationClass(DexClassId annotation_type,
                                                             std::span<const IntrinsicMethodDecl> methods);

    // After Link(): synthesize a java.lang.reflect.Proxy subclass from caller-built
    // members, on the same append-only storage as annotation implementations.
    [[nodiscard]] DexClassId DefineProxyClass(std::string descriptor, DexClassId super,
                                              std::vector<DexClassId> interfaces, VmClassLoaderId loader,
                                              std::span<const IntrinsicMethodDecl> methods);

    // Materializes declared members without linking the hierarchy. Runtime callers hold the VM execution lock.
    [[nodiscard]] const LinkedClass& Class(DexClassId id) const;
    // Does not materialize a dormant class. Its member lists may still be empty.
    [[nodiscard]] const LinkedClass& ClassHeader(DexClassId id) const;
    [[nodiscard]] LinkedClass& MutableClass(DexClassId id);
    [[nodiscard]] const LinkedMethod& Method(VmMethodId id) const;
    [[nodiscard]] LinkedMethod& MutableMethod(VmMethodId id);
    [[nodiscard]] const LinkedField& Field(VmFieldId id) const;
    [[nodiscard]] VmFieldId ResolveIntrinsicFieldBinding(std::uint64_t token) const;

    // Constant-pool resolution against the registered dex (cached).
    [[nodiscard]] DexClassId ResolveTypeIndex(std::uint32_t type_index);
    [[nodiscard]] DexClassId ResolveTypeIndex(DexUnitId unit, std::uint32_t type_index,
                                              std::optional<DexClassId> caller = std::nullopt);
    [[nodiscard]] ResolvedCallSite ResolveMethodIndex(std::uint32_t method_index, InvokeKind kind);
    [[nodiscard]] ResolvedCallSite ResolveMethodIndex(DexUnitId unit, std::uint32_t method_index, InvokeKind kind,
                                                      std::optional<DexClassId> caller = std::nullopt);
    [[nodiscard]] ResolvedFieldRef ResolveFieldIndex(std::uint32_t field_index, bool is_static);
    [[nodiscard]] ResolvedFieldRef ResolveFieldIndex(DexUnitId unit, std::uint32_t field_index, bool is_static,
                                                     std::optional<DexClassId> caller = std::nullopt);

    // API19 dvmGetVirtualizedMethod for JNI (not bytecode invoke checks).
    // Throws JavaLinkageError for ICCE/AME; invalid/static IDs and bad slots
    // remain host contract failures. Caller holds the VM execution lock.
    [[nodiscard]] VmMethodId SelectJniInstanceTarget(DexClassId dispatch_class, VmMethodId declared_method);

    // Runtime dispatch helpers.
    [[nodiscard]] std::optional<std::uint16_t> FindVtableIndex(DexClassId owner, const std::string& name,
                                                               const std::string& descriptor) const;
    [[nodiscard]] std::optional<VmMethodId> FindDirectMethod(DexClassId owner, const std::string& name,
                                                             const std::string& descriptor) const;
    [[nodiscard]] std::optional<VmFieldId> FindFieldRecursive(DexClassId owner, const std::string& name,
                                                              const std::string& descriptor) const;
    [[nodiscard]] bool IsAssignable(DexClassId target, DexClassId source);
    [[nodiscard]] bool IsInitiatedBy(DexClassId java_class, VmClassLoaderId loader) const;
    void MarkInitiatedBy(DexClassId java_class, VmClassLoaderId loader);

    [[nodiscard]] const loader::DexImage& Image() const;
    [[nodiscard]] const loader::DexImage& Image(DexUnitId unit) const;
    [[nodiscard]] std::span<const std::uint8_t> DexBytes() const;
    [[nodiscard]] std::span<const std::uint8_t> DexBytes(DexUnitId unit) const;
    [[nodiscard]] std::vector<loader::DexEncodedValue> StaticValues(const LinkedClass& linked) const;
    [[nodiscard]] std::size_t ClassCount() const noexcept;
    [[nodiscard]] std::size_t LinkedClassCount() const noexcept;
    // Own methods declared by the class (not inherited).
    [[nodiscard]] std::vector<VmMethodId> MethodsOf(DexClassId owner) const;
    [[nodiscard]] std::vector<DexClassId> AllClasses() const;
    [[nodiscard]] ReflectionClassSystemMetadata ReflectionSystemMetadata(DexClassId java_class);
    [[nodiscard]] std::vector<DexClassId> ReflectionExceptionTypes(VmMethodId method);

    // Structural precheck (lazy, cached per method). Throws DexVmError with
    // class/method diagnostics on malformed code.
    void PrecheckMethod(VmMethodId id);
    // Builds once after structural precheck. The cache is derived host
    // metadata and never mutates the original dex instruction stream.
    [[nodiscard]] const FastCode& FastCodeFor(VmMethodId id);

    // Gap survey (diagnostic only, off by default — see
    // docs/playbook/NEW-TITLE.md). When enabled, an unresolved
    // *platform* class or method is synthesized as a recorded neutral stub
    // instead of failing the run, so one execution harvests the whole gap
    // list a title actually reaches. A survey run is never a compatibility
    // result: every stub is logged and reported, and the frontend must label
    // the run as a survey.
    //
    // Hierarchy, constants and declarations equal a normal run. Neutral answers
    // are limited to *called* unimplemented
    // methods and *accessed* non-constant unimplemented fields (every hit is
    // recorded), plus synthesized stubs for members API19 does not declare.
    // uptime_ms stamps first hits with the guest uptime clock (optional).
    void EnableGapSurvey(std::function<std::uint64_t()> uptime_ms = {});
    [[nodiscard]] bool GapSurveyEnabled() const noexcept;
    // member is "name(descriptor)ret" for methods, "name:descriptor" for
    // fields, or empty for a whole missing class.
    void RecordGapSurveyHit(const std::string& owner_descriptor, const std::string& member,
                            const GapSurveyContext& context = {});
    // Synthesizes a neutral platform method on owner and records the hit.
    [[nodiscard]] VmMethodId SynthesizeSurveyMethod(DexClassId owner, const std::string& name,
                                                    const std::string& descriptor, InvokeKind kind);
    [[nodiscard]] std::vector<GapSurveyHit> GapSurveyHits() const;

private:
    void MarkVerificationFailed(DexClassId id);
    [[nodiscard]] DexClassId ResolveDescriptorImpl(std::string_view descriptor, std::optional<VmClassLoaderId> loader);
    [[nodiscard]] DexUnitId RegisterDexUnit(DexFileBytes dex_bytes, bool boot);
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// Built-in java.* core intrinsic declarations that the interpreter itself
// depends on (Object, String, Throwable and the implicit exception
// hierarchy). Platform providers merge additional classes at assembly.
[[nodiscard]] std::vector<IntrinsicClassDecl> CoreIntrinsicCatalog(CoreIntrinsicServices services = {});

}  // namespace ogplay::runtime::dexvm
