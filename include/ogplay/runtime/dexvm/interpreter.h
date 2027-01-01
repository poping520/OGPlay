#pragma once

#include "ogplay/base/cpu_time.h"

#include <bit>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/diagnostics.h"
#include "ogplay/runtime/dexvm/object_model.h"

namespace ogplay::runtime::dexvm {

class ConscryptRuntime;
class IcuRuntime;
class ZipNativeRuntime;
class BigIntRuntime;
class IoRuntime;
class NioBufferAccess;
class GuestMemoryRuntime;
struct GuestMemoryAccess;
class NetworkRuntime;
class ZipRuntime;
class UnsafeRuntime;
class AnnotationRuntime;

// Interpreter kernel (02 §7..§9): tagged frames, table dispatch, three-way
// invoke routing (interpreted / intrinsic / native bridge), real exception
// unwinding and the <clinit> state machine. Per-opcode semantics follow the
// AOSP mterp C implementations at the pinned baseline; conformance fixtures
// record the exact source file per family (05 §2).

struct VmValue final {
    enum class Kind : std::uint8_t { void_value, cat1, wide, ref };
    Kind kind{Kind::void_value};
    std::uint32_t cat1{};
    std::uint64_t wide{};
    VmObjectRef ref{};

    [[nodiscard]] static VmValue Void() { return {}; }

    [[nodiscard]] static VmValue Int(const std::int32_t value) {
        VmValue out;
        out.kind = Kind::cat1;
        out.cat1 = static_cast<std::uint32_t>(value);
        return out;
    }

    [[nodiscard]] static VmValue Float(const float value) {
        VmValue out;
        out.kind = Kind::cat1;
        out.cat1 = std::bit_cast<std::uint32_t>(value);
        return out;
    }

    [[nodiscard]] static VmValue Long(const std::int64_t value) {
        VmValue out;
        out.kind = Kind::wide;
        out.wide = static_cast<std::uint64_t>(value);
        return out;
    }

    [[nodiscard]] static VmValue Double(const double value) {
        VmValue out;
        out.kind = Kind::wide;
        out.wide = std::bit_cast<std::uint64_t>(value);
        return out;
    }

    [[nodiscard]] static VmValue Ref(const VmObjectRef reference) {
        VmValue out;
        out.kind = Kind::ref;
        out.ref = reference;
        return out;
    }

    [[nodiscard]] std::int32_t AsInt() const { return static_cast<std::int32_t>(cat1); }

    [[nodiscard]] float AsFloat() const { return std::bit_cast<float>(cat1); }

    [[nodiscard]] std::int64_t AsLong() const { return static_cast<std::int64_t>(wide); }

    [[nodiscard]] double AsDouble() const { return std::bit_cast<double>(wide); }
};

// Thrown by intrinsic handlers and internal helpers to raise a Java
// exception; the interpreter converts it into a pending VM throwable.
struct VmJavaThrow final {
    std::string descriptor;
    std::string message;
    VmObjectRef existing{0};
};

struct VmStackEntry final {
    std::string class_descriptor;
    std::string method_name;
    std::uint32_t pc{};
};

struct VmCallOutcome final {
    VmValue value;
    VmObjectRef exception;  // invalid = normal completion
    DexClassId exception_class;
    std::string exception_message;
    std::vector<VmStackEntry> exception_stack;
};

class Interpreter;
class ClassLoaderFacade;
class ReflectionRuntime;
class VmMonitorTable;
class VmThreadRuntime;

// Strong handle selecting one independent interpreter execution state. The
// linker, object model and intrinsic catalog remain owned by Interpreter;
// frames, pending exception, ticks and monitor recursion are selected by
// this context.
class InterpreterExecutionContext final {
public:
    [[nodiscard]] std::uint64_t Token() const noexcept { return token_; }

    [[nodiscard]] bool BelongsTo(const Interpreter* interpreter) const noexcept { return owner_ == interpreter; }

private:
    const Interpreter* owner_{};
    std::uint64_t token_{};
    friend class Interpreter;
};

// Instruction budget policy of one execution context. Top-level lifecycle
// entries get InterpreterConfig::tick_budget per entry; a guest Java worker
// thread's run() is unbounded like Android and leaves only through teardown
// stop or a Clock deadline.
enum class ExecutionTickBudget : std::uint8_t {
    per_entry,
    unbounded,
};

struct InterpreterExecutionSnapshot final {
    std::size_t frame_depth{};
    bool has_pending_exception{};
    std::uint64_t ticks{};
    std::size_t held_monitor_count{};
    std::uint32_t native_depth{};
    bool stop_requested{};
};

// Serializes bytecode execution across the real host threads of 04 §3. One
// guest Java thread is one host thread and blocks for real, but only one of
// them interprets at a time: linker resolution caches, the object model
// arena and the intrinsic side tables keep a single writer. The lock is
// held recursively by its owning host thread; blocking primitives release
// every level and restore the same depth after they are resumed.
class VmExecutionLock final {
public:
    using BlockingObserver = void (*)(void* context, std::thread::id thread, bool blocked) noexcept;

    VmExecutionLock();
    ~VmExecutionLock();
    VmExecutionLock(const VmExecutionLock&) = delete;
    VmExecutionLock& operator=(const VmExecutionLock&) = delete;

    void Acquire();
    [[nodiscard]] bool TryAcquire();
    void Release();
    // Drops every level held by the calling thread and reports the depth so
    // a blocking primitive can restore it; 0 when the caller held nothing.
    [[nodiscard]] std::size_t ReleaseForBlocking(bool notify_observer = true);
    void ReacquireAfterBlocking(std::size_t depth, bool notify_observer = true);
    // Stable bytecode safe point: hand off to queued hosts without publishing
    // a guest blocking transition or releasing guest monitors.
    void YieldToWaiter();
    [[nodiscard]] bool HasWaiters() const;
    [[nodiscard]] bool HeldByCurrentThread() const;
    // Observes real host threads entering/leaving guest blocking scopes.
    // The callback runs outside the execution-lock mutex and must not throw.
    // Passing nullptr for both arguments detaches the observer.
    void SetBlockingObserver(void* context, BlockingObserver observer) noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// Prevents VM handoff while this host thread holds a host lock.
// The diagnostic name, if provided, must outlive the scope.
class VmYieldForbiddenScope final {
public:
    explicit VmYieldForbiddenScope(const char* lock_name = nullptr) noexcept;
    ~VmYieldForbiddenScope();
    VmYieldForbiddenScope(const VmYieldForbiddenScope&) = delete;
    VmYieldForbiddenScope& operator=(const VmYieldForbiddenScope&) = delete;

private:
    const char* previous_lock_name_;
};

class VmExecutionLockScope final {
public:
    explicit VmExecutionLockScope(VmExecutionLock& lock) : lock_(&lock) { lock_->Acquire(); }

    ~VmExecutionLockScope() { lock_->Release(); }

    VmExecutionLockScope(const VmExecutionLockScope&) = delete;
    VmExecutionLockScope& operator=(const VmExecutionLockScope&) = delete;

private:
    VmExecutionLock* lock_;
};

struct IntrinsicContext final {
    Interpreter& vm;
    VmObjectRef receiver;
    std::span<const VmValue> arguments;
};

// Stage-2 boundary: native methods resolve through this bridge into the A32
// guest call executor. Without a bridge, native invokes are accounted and
// fail explicitly (never silently succeed).
class NativeCleanupScope {
public:
    virtual ~NativeCleanupScope() = default;
};

class NativeMethodBridge {
public:
    virtual ~NativeMethodBridge() = default;

    virtual void AttachThread(std::uint64_t guest_thread_id, std::uint64_t execution_token) {
        static_cast<void>(guest_thread_id);
        static_cast<void>(execution_token);
    }

    virtual void DetachThread(std::uint64_t guest_thread_id, std::uint64_t execution_token) noexcept {
        static_cast<void>(guest_thread_id);
        static_cast<void>(execution_token);
    }

    // Only resource cleanup may isolate native-side pending exceptions. The
    // scope restores the original state and roots it throughout cleanup.
    [[nodiscard]] virtual std::unique_ptr<NativeCleanupScope> EnterResourceCleanup() { return {}; }

    [[nodiscard]] virtual VmValue Invoke(const LinkedMethod& method, VmObjectRef receiver,
                                         std::span<const VmValue> arguments) = 0;

    // Native signals aimed at a thread that is executing or waiting in Java.
    // The native thread id of a context is stable while the context is parked;
    // zero means the context has no native thread.
    [[nodiscard]] virtual bool AnySignalPending() const noexcept { return false; }

    [[nodiscard]] virtual std::uint64_t SignalThread(std::uint64_t execution_token) const {
        static_cast<void>(execution_token);
        return 0;
    }

    // Called under VM wait locks: must not take the execution lock or any
    // lock that is held while entering the VM.
    [[nodiscard]] virtual bool SignalDeliverable(std::uint64_t native_thread) const {
        static_cast<void>(native_thread);
        return false;
    }

    // Runs the pending handlers on the calling owner thread, releasing the
    // execution lock around guest code.
    virtual void DeliverSignals(std::uint64_t execution_token) { static_cast<void>(execution_token); }
};

enum class InterpreterBackend : std::uint8_t {
    switch_dispatch,
    threaded,
};

struct InterpreterConfig final {
    std::uint32_t max_frames{512};
    std::uint64_t tick_budget{200'000'000ULL};
    // threaded is the production kernel; switch stays the reference kernel.
    InterpreterBackend backend{InterpreterBackend::threaded};
    // Test-only: dispatch every FastCode entry through the switch kernel
    // Step() so the bridge path stays a regression anchor after families
    // migrate to direct handlers.
    bool force_all_bridge{false};
    bool disable_nio_fast_ops{false};
    // dalvikvm -ea: Class.desiredAssertionStatus answers true for every class.
    // API 19 apps run without it; only standalone conformance runs enable it.
    bool enable_assertions{false};
    DexVmDiagnosticsConfig diagnostics;
};

struct InterpreterStats final {
    InterpreterBackend backend{InterpreterBackend::threaded};
    std::uint64_t executed_instructions{};
    std::uint64_t fast_code_builds{};
    std::uint64_t fast_code_bytes{};
    std::uint64_t method_calls{};
    std::uint64_t intrinsic_calls{};
    std::uint64_t native_calls{};
    std::uint64_t classes_initialized{};
    std::uint64_t gc_collections{};
    std::uint64_t gc_pause_ns{};
    std::uint64_t gc_freed_bytes{};
    std::uint64_t gc_peak_allocated_bytes{};
    std::uint64_t gc_pause_ticks{};
    std::uint64_t gc_host_destructors_run{};
};

struct InterpreterSnapshot final {
    InterpreterStats stats;
    std::uint64_t heap_used{}, heap_target{}, heap_growth_limit{}, heap_maximum{}, objects{}, classes{},
        linked_classes{};
};

using VmRootVisitor = std::function<void(VmObjectRef)>;

struct IntrinsicStateTableHooks final {
    std::string name;
    std::function<void(VmObjectRef, const VmRootVisitor&)> trace;
    std::function<void(VmObjectRef)> sweep;
    std::function<void(VmObjectRef, VmObjectRef)> clone;
    // Which objects can have state, so a collection does not ask every table about
    // every object: owners lists them by handle, owns_type selects classes whose own
    // fields locate the state. A table with neither is asked about every object.
    std::function<void(const VmRootVisitor&)> owners{};
    std::function<bool(DexClassId)> owns_type{};
};

struct InterpreterGcIntegration final {
    std::function<void(const std::function<void(JniObjectIdentity)>&)> visit_jni_roots;
    // Called once per collection, before any object is released. Drop every
    // identity-keyed host record whose object dead() reports.
    std::function<void(const std::function<bool(JniObjectIdentity)>& dead)> clear_weak_references;
    std::function<void(const VmRootVisitor&)> visit_session_roots;
};

// Tags the next top-level Interpreter::Call on this host thread with the
// channel that entered it (JNI CallXMethod, reflection invoke). Consumed by
// that call only, so nested guest calls are attributed to Java again. Used by
// gap survey records; has no effect outside survey mode.
class GapSurveyChannelScope final {
public:
    explicit GapSurveyChannelScope(GapSurveyChannel channel) noexcept;
    ~GapSurveyChannelScope();
    GapSurveyChannelScope(const GapSurveyChannelScope&) = delete;
    GapSurveyChannelScope& operator=(const GapSurveyChannelScope&) = delete;

private:
    GapSurveyChannel previous_;
};

class Interpreter final {
public:
    // Keeps intrinsic-owned guest references alive across nested guest calls.
    // Host locals are not part of the normal frame/JNI root set, so handlers
    // must use this scope for newly produced references that survive a call.
    class RootScope final {
    public:
        ~RootScope() noexcept;
        RootScope(const RootScope&) = delete;
        RootScope& operator=(const RootScope&) = delete;
        RootScope(RootScope&& other) noexcept;
        RootScope& operator=(RootScope&&) = delete;

    private:
        RootScope(Interpreter& interpreter, std::uint64_t context_token, std::size_t base) noexcept;

        Interpreter* interpreter_{};
        std::uint64_t context_token_{};
        std::size_t base_{};
        friend class Interpreter;
    };

    Interpreter(DexClassLinker& linker, JavaObjectModel& model, NativeMethodBridge* bridge,
                base::CapabilityLedger& ledger, InterpreterConfig config = {});
    ~Interpreter();
    Interpreter(const Interpreter&) = delete;
    Interpreter& operator=(const Interpreter&) = delete;

    // Executes a method to completion on the current host thread. Arguments
    // must match the descriptor ('this' first for instance methods).
    [[nodiscard]] VmCallOutcome Call(VmMethodId method, std::span<const VmValue> arguments);
    [[nodiscard]] VmCallOutcome Call(const InterpreterExecutionContext& context, VmMethodId method,
                                     std::span<const VmValue> arguments);
    // Resolves an existing context for integration routes identified by token.
    [[nodiscard]] InterpreterExecutionContext ExecutionContext(std::uint64_t token);

    // Creates a new execution context. VmThreadRuntime gives each guest Java
    // thread one of these plus a real host thread; callers may also create
    // one directly to interleave independent calls on a single thread.
    [[nodiscard]] InterpreterExecutionContext
    CreateExecutionContext(ExecutionTickBudget tick_budget = ExecutionTickBudget::per_entry);
    void DiscardExecutionContext(const InterpreterExecutionContext& context);
    [[nodiscard]] InterpreterExecutionSnapshot ExecutionSnapshot(const InterpreterExecutionContext& context) const;

    // Teardown handshake: the context unwinds out of its interpreted frames
    // with DexVmErrorReason::thread_stopped instead of being killed. Checked
    // once per instruction, so a guest loop cannot ignore it.
    void RequestStop(const InterpreterExecutionContext& context);
    // Production lifecycle binds its default guest thread to one actual host.
    void BindDefaultExecutionHost();
    // A long-lived event loop grants one bounded budget to each dispatch.
    void RestartExecutionBudget();
    // Includes host-side Java callbacks surrounding a Call(), such as a
    // thread's uncaught-exception dispatcher, in that thread's own context.
    void RunInExecutionContext(const InterpreterExecutionContext& context, const std::function<void()>& action);
    // Owner-thread scope; nested calls keep the earlier Clock wall deadline.
    void RunWithExecutionDeadline(std::uint64_t deadline_ns, const std::function<void()>& action);
    // Bound work delivered asynchronously to the default execution context.
    void SetDefaultExecutionDeadline(std::uint64_t deadline_ns) noexcept;
    [[nodiscard]] std::uint64_t ExecutionDeadlineNs(std::uint64_t context = 0) const;
    [[nodiscard]] bool ExecutionDeadlineExpired(std::uint64_t context = 0) const;
    [[nodiscard]] bool HasExecutionDeadline(std::uint64_t context = 0) const;
    void CheckExecutionDeadline(std::uint64_t context = 0) const;

    // Blocking VM waits resolve the native thread before parking, include
    // NativeSignalDeliverable in their wake predicate, deliver with the
    // execution lock reacquired and then keep waiting.
    [[nodiscard]] std::uint64_t NativeSignalThread(std::uint64_t context) const;
    [[nodiscard]] bool NativeSignalDeliverable(std::uint64_t native_thread) const;
    void DeliverNativeSignals(std::uint64_t context);
    // Wakes every parked VM wait to re-evaluate its signal predicate.
    void NotifyNativeSignal();

    // Runtime.nativeExit: stop this VM without joining the calling thread.
    // The process owner performs teardown after the guest stack unwinds.
    [[noreturn]] void Exit(std::int32_t code);
    [[nodiscard]] std::optional<std::int32_t> ExitCode() const noexcept;

    // Completes teardown after the context's host thread has been joined.
    // Native/A32 re-entry can observe thread_stopped below an outer Java
    // frame, so joining is the ownership proof that makes dropping those
    // unreachable frames safe. A context without a stop request is refused.
    void UnwindStoppedExecutionContext(const InterpreterExecutionContext& context);

    [[nodiscard]] VmExecutionLock& ExecutionLock() noexcept;
    // Session-wide object monitors: owner, recursion and wait set, keyed by
    // execution context token (04 §4).
    [[nodiscard]] VmMonitorTable& Monitors() noexcept;
    [[nodiscard]] std::uint64_t CurrentContextToken() const;
    // Live native-frame depth is retained for teardown integrity checks;
    // each Java thread now owns an independent A32 stack/TLS context.
    [[nodiscard]] std::uint32_t CurrentNativeDepth() const;
    // The interpreted class immediately outside the active intrinsic/native
    // boundary. Reflection uses this instead of treating Method as caller.
    [[nodiscard]] std::optional<DexClassId> CurrentCallerClass() const;
    [[nodiscard]] std::vector<DexClassId> CallingStackClasses(std::size_t skip, std::size_t limit) const;
    void AttachNativeThread(std::uint64_t guest_thread_id, std::uint64_t execution_token);
    void DetachNativeThread(std::uint64_t guest_thread_id, std::uint64_t execution_token) noexcept;
    [[nodiscard]] base::CapabilityLedger* Ledger() const noexcept;
    // Ignored display request: warn once per item; the game keeps running.
    void RecordUiDegraded(std::string_view what);
    // Shared field boundary for interpreter, reflection and JNI owner hooks.
    // In gap survey mode a hit is recorded (channel names the entry route)
    // and the access proceeds on the zero-initialised slot instead of failing.
    void RequireImplementedField(VmFieldId field, GapSurveyChannel channel = GapSurveyChannel::java);

    // Ensures a class is initialized (triggers <clinit>); returns a Java
    // exception outcome if initialization fails.
    [[nodiscard]] VmCallOutcome EnsureClassInitialized(DexClassId java_class);
    [[nodiscard]] VmCallOutcome EnsureClassInitialized(const InterpreterExecutionContext& context,
                                                       DexClassId java_class);
    // API-19 Enum substrate: initialize the enum and return its constants in
    // ordinal order. The cached array is a VM root, matching libcore's shared
    // constants contract.
    [[nodiscard]] VmObjectRef SharedEnumConstants(DexClassId java_class);

    [[nodiscard]] DexClassLinker& Linker() noexcept;
    [[nodiscard]] JavaObjectModel& Model() noexcept;
    [[nodiscard]] ClassLoaderFacade& ClassLoaders() noexcept;
    [[nodiscard]] std::optional<VmClassLoaderId> JniClassLoader() const;

    class JniClassLoaderScope final {
    public:
        JniClassLoaderScope(Interpreter& vm, VmClassLoaderId loader);
        ~JniClassLoaderScope();
        JniClassLoaderScope(const JniClassLoaderScope&) = delete;
        JniClassLoaderScope& operator=(const JniClassLoaderScope&) = delete;

    private:
        std::optional<VmClassLoaderId>& slot_;
        std::optional<VmClassLoaderId> previous_;
    };
    [[nodiscard]] ReflectionRuntime& Reflection() noexcept;
    [[nodiscard]] UnsafeRuntime& Unsafe() noexcept;
    [[nodiscard]] AnnotationRuntime& Annotations() noexcept;
    [[nodiscard]] const InterpreterStats& Stats() const noexcept;
    [[nodiscard]] const InterpreterConfig& Config() const noexcept;
    [[nodiscard]] std::optional<InterpreterSnapshot> TrySnapshot() const;

    // DVM-52 diagnostics. Filtering and descriptor formatting happen only
    // at query time; StackSnapshot uses the execution lock as a safe point.
    [[nodiscard]] bool DiagnosticsEnabled() const noexcept;
    [[nodiscard]] std::vector<DexVmTraceEntry> Trace(std::string_view filter = {}, std::size_t limit = 100) const;
    [[nodiscard]] std::vector<DexVmThreadStack> StackSnapshot() const;
    [[nodiscard]] std::optional<std::vector<DexVmTraceEntry>> TryTrace(std::size_t limit = 100) const;
    [[nodiscard]] std::optional<std::vector<DexVmThreadStack>> TryStackSnapshot() const;

    // GC root surface. The execution lock is the stop-the-world boundary;
    // callers may inspect this deterministically while it is held.
    void SetGcIntegration(InterpreterGcIntegration integration);
    void SetThreadRuntime(VmThreadRuntime* threads) noexcept;
    // Same process-owned account used by native execution and syscalls.
    void SetCpuTimeProvider(std::function<std::shared_ptr<base::CpuTimeAccount>(std::uint64_t)> provider);
    // Checked bridge used by java.lang.Thread intrinsics. The runtime is
    // session-owned; callers never reach into Interpreter::Impl.
    [[nodiscard]] VmThreadRuntime& Threads();
    [[nodiscard]] VmThreadRuntime* AttachedThreadRuntime() const noexcept;
    void VisitRoots(const VmRootVisitor& visitor);
    void RegisterIntrinsicStateTable(IntrinsicStateTableHooks hooks);
    // Cleanup is queued during sweep and executed through JNI after GC finishes.
    void TrackGuestNativeResource(VmObjectRef owner, VmMethodId cleanup, std::int64_t token);
    // A peer duplicated by the Java clone method starts unowned in a shallow clone.
    // Instance native cleanup uses a host callback after its owner has been swept.
    void TrackGuestNativeResourceField(VmFieldId field, VmMethodId cleanup, std::int64_t invalid_token = 0,
                                       bool reset_on_clone = false,
                                       std::function<void(std::int64_t)> host_cleanup = {});
    void ReleaseGuestNativeResources(bool all = false);
    [[nodiscard]] std::size_t GuestNativeResourceCount() const;

    [[nodiscard]] std::size_t RegisteredIntrinsicSideTableCount() const noexcept;
    [[nodiscard]] GcMarkResult MarkReachable(bool clear_soft_references = false);
    [[nodiscard]] GcSweepResult SweepGarbage(const GcMarkResult& mark, bool defer_storage = false);
    void RegisterFinalizable(VmObjectRef object);
    void EnsureFinalizerDaemons();
    void RunFinalization();
    [[nodiscard]] GcSweepResult CollectGarbage(std::string_view trigger = "explicit_test",
                                               bool clear_soft_references = false, bool defer_storage = false);
    [[nodiscard]] RootScope ProtectReferences(std::span<const VmObjectRef> references);

    // Helpers shared with intrinsic handlers.
    [[nodiscard]] VmObjectRef NewStringUtf8(std::string_view utf8);
    [[nodiscard]] std::string StringUtf8(VmObjectRef string_ref) const;
    [[nodiscard]] VmObjectRef MakeThrowable(std::string_view descriptor, std::string_view message);
    [[nodiscard]] VmObjectRef MakeThrowable(DexClassId java_class, std::string_view message);
    // Intrinsic-only propagation path for an already materialized guest
    // throwable. Preserves its object identity and side-table state.
    void SetPendingException(VmObjectRef throwable);
    // Owner transfers a JNI pending throwable at the post-clinit check only.
    // Callback consumes its external pending; VM roots/wraps/returns it normally.
    void SetClassInitializationPendingSource(std::function<VmObjectRef()> source);
    void InitThrowableCause(VmObjectRef throwable, VmObjectRef cause);
    void InitializeThrowable(VmObjectRef throwable, VmObjectRef message = VmObjectRef{});
    [[nodiscard]] VmObjectRef CaptureThrowableStack();
    [[nodiscard]] VmObjectRef MaterializeThrowableStack(VmObjectRef snapshot);
    [[nodiscard]] VmObjectRef ThrowableCause(VmObjectRef throwable) const;
    // Read-only ROM override fields, then Throwable.cause; never invokes guest getCause.
    [[nodiscard]] VmObjectRef DiagnosticThrowableCause(VmObjectRef throwable) const;
    // Diagnostic-only ROM cause/target fields and captured first frames; no guest calls.
    // Renders the throwable's own captured frames (stackState, else stackTrace), capped; one per line.
    [[nodiscard]] std::string DescribeThrowableStack(VmObjectRef throwable, std::string_view indent) const;
    [[nodiscard]] std::string DescribeThrowableCauses(VmObjectRef throwable) const;
    void SetThrowableMessage(VmObjectRef throwable, VmObjectRef message);
    [[nodiscard]] VmObjectRef ThrowableMessage(VmObjectRef throwable) const;

    // Optional structured logger for guest-visible output (System.out,
    // android.util.Log) and uncaught-exception diagnostics.
    void SetLogger(base::Logger* logger);
    [[nodiscard]] base::Logger* Log() const noexcept;
    // Optional raw console for System.out/err (dexvm run-dex). When set,
    // committed text goes here byte-for-byte instead of the structured log.
    using ConsoleSink = std::function<void(std::string_view)>;
    void SetConsoleSink(ConsoleSink sink, ConsoleSink error_sink = {});
    [[nodiscard]] const ConsoleSink& Console(bool error = false) const noexcept;

    // Object.clone: model-level shallow copy plus intrinsic side tables
    // (resource) keyed by the source handle.
    [[nodiscard]] VmObjectRef CloneObject(VmObjectRef source);

    [[nodiscard]] BigIntRuntime& BigInts();
    [[nodiscard]] ConscryptRuntime& Conscrypt();
    [[nodiscard]] IcuRuntime& ICU();
    [[nodiscard]] ZipNativeRuntime& ZipNatives();
    [[nodiscard]] NioBufferAccess& Buffers();
    [[nodiscard]] GuestMemoryRuntime& GuestMemory();
    void SetGuestMemoryAccess(GuestMemoryAccess access);
    [[nodiscard]] IoRuntime& IO();
    [[nodiscard]] const IoRuntime& IO() const;
    [[nodiscard]] NetworkRuntime& Network();
    [[nodiscard]] const NetworkRuntime& Network() const;
    [[nodiscard]] ZipRuntime& ZIP();
    [[nodiscard]] const ZipRuntime& ZIP() const;

    // Intrinsic instance side state.

    // Writes a reference into a static field slot. Links the owner on demand
    // so BootDex classes can receive clinit-time stores; does not run <clinit>.
    void SetIntrinsicStaticRef(std::string_view class_descriptor, std::string_view field_name,
                               std::string_view field_descriptor, VmObjectRef value);
    // Applies a conclusion-level Profile preset after the guest class has
    // completed initialization. bits contains the exact Dalvik slot bits
    // (wide values use all 64 bits; references use the low 32 bits).
    void SetStaticFieldBits(std::string_view class_descriptor, std::string_view field_name,
                            std::string_view field_descriptor, std::uint64_t bits);
    // API19 JNI raw allocation: class initialization, zero fields, no <init>.
    // Java failures are returned in the outcome; select the caller context first.
    [[nodiscard]] VmCallOutcome AllocateJniObject(DexClassId java_class);
    // Allocates an intrinsic-class instance (vm_instance form).
    [[nodiscard]] VmObjectRef NewIntrinsicInstance(std::string_view class_descriptor);
    // Java equality used by collections: string content equality when both
    // sides are strings, reference identity otherwise.
    [[nodiscard]] bool JavaEquals(VmObjectRef left, VmObjectRef right) const;

    [[nodiscard]] std::optional<std::string> GetSystemProperty(std::string_view key);

    // Object.notify/notifyAll: validates that the calling context owns the
    // receiver monitor, then moves waiters out of its wait set.
    void NotifyMonitor(VmObjectRef receiver, bool all) const;
    // Object.wait: parks on the receiver monitor and throws
    // InterruptedException when the wait ended in an interrupt.
    void WaitOnMonitor(VmObjectRef receiver, std::int64_t timeout_millis) const;

private:
    [[nodiscard]] RootScope ProtectIntrinsicCall(VmObjectRef receiver, std::span<const VmValue> arguments);
    class Impl;
    std::unique_ptr<Impl> impl_;
    friend class InterpreterAccess;
    friend class InterpreterExecutionScope;
};

}  // namespace ogplay::runtime::dexvm
