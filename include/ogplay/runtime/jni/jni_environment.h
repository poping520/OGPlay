#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <tuple>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "ogplay/base/logger.h"
#include "ogplay/runtime/jni/jni.h"
#include "ogplay/runtime/jni/jni_exception.h"

namespace ogplay::runtime {

enum class JniMonitorErrorReason : std::uint8_t {
    invalid_thread,
    invalid_object,
    recursion_overflow,
    not_owner,
    interrupted,
    shut_down,
};

class JniMonitorError final : public std::runtime_error {
public:
    JniMonitorError(JniMonitorErrorReason reason, std::string message);
    [[nodiscard]] JniMonitorErrorReason Reason() const noexcept;

private:
    JniMonitorErrorReason reason_;
};

struct JniMonitorSnapshot final {
    std::uint64_t owner_thread{};
    std::size_t recursion{};
    std::size_t waiting_threads{};
    std::uint64_t interrupt_generation{};
    bool shut_down{};
};

// Optional monitor backend used when JNI objects are owned by a higher-level
// object model. Hooks are copied before invocation so callbacks may block.
struct JniMonitorHooks final {
    std::function<void(JniObjectIdentity, std::uint64_t)> enter;
    std::function<void(JniObjectIdentity, std::uint64_t)> exit;
    std::function<std::size_t(std::uint64_t)> release_thread;
    std::function<std::size_t()> interrupt_waiters;
    std::function<std::size_t()> shutdown;
    std::function<JniMonitorSnapshot(JniObjectIdentity)> snapshot;
};

class JniMonitorTable final {
public:
    JniMonitorTable();
    ~JniMonitorTable();
    JniMonitorTable(const JniMonitorTable&) = delete;
    JniMonitorTable& operator=(const JniMonitorTable&) = delete;
    JniMonitorTable(JniMonitorTable&&) noexcept;
    JniMonitorTable& operator=(JniMonitorTable&&) noexcept;

    void Enter(JniObjectIdentity object, std::uint64_t thread_id);
    void Exit(JniObjectIdentity object, std::uint64_t thread_id);
    [[nodiscard]] std::size_t ReleaseThread(std::uint64_t thread_id);
    [[nodiscard]] std::size_t InterruptWaiters();
    [[nodiscard]] std::size_t Shutdown();
    [[nodiscard]] JniMonitorSnapshot Snapshot(
        JniObjectIdentity object) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

struct JniThrowableMetadata final {
    JniObjectIdentity throwable;
    JniObjectIdentity exception_class;
    std::string modified_utf8_message;

    bool operator==(const JniThrowableMetadata&) const = default;
};

// Installed by the VM owner; callbacks publish reflected results as local refs.
struct JniReflectionHooks final {
    std::function<JniMethodId(std::uint64_t, JniReference)> from_method;
    std::function<JniFieldId(std::uint64_t, JniReference)> from_field;
    std::function<JniReference(std::uint64_t, JniReference, JniMethodId, bool)> to_method;
    std::function<JniReference(std::uint64_t, JniReference, JniFieldId, bool)> to_field;
};

struct JniPendingCallWarning final {
    JniSlot slot;
    std::uint64_t thread{};
    std::string exception_class;
    std::uint32_t guest_lr{};
};

class JniEnvironment final {
public:
    explicit JniEnvironment(JniReferenceLimits limits = {});

    void AttachThread(std::uint64_t thread_id, std::size_t initial_local_capacity = 16, bool daemon = false,
                      std::optional<std::string> name = std::nullopt);
    void DetachThread(std::uint64_t thread_id);
    [[nodiscard]] std::optional<std::string> AttachedThreadName(std::uint64_t thread) const;
    void SetThreadDetachGuard(std::function<void(std::uint64_t)> guard);
    void RequireThreadDetachAllowed(std::uint64_t thread) const;
    [[nodiscard]] JniInt GetObjectRefType(std::uint64_t thread, JniReference reference) const;
    [[nodiscard]] bool IsThreadAttached(std::uint64_t thread_id) const;
    [[nodiscard]] bool IsDaemonThread(std::uint64_t thread_id) const;
    void ConfigureLegacyLocalReferenceCompatibility(
        bool enabled, JniReferenceTable::LegacyReferenceWarning warning = {});
    [[nodiscard]] bool LegacyLocalReferenceCompatibility() const;

    [[nodiscard]] JniInt GetVersion(std::uint64_t thread_id) const;
    void EnsureLocalCapacity(std::uint64_t thread_id,
                             std::size_t additional_capacity);
    void PushLocalFrame(std::uint64_t thread_id, std::size_t capacity);
    [[nodiscard]] JniReference PopLocalFrame(
        std::uint64_t thread_id, JniReference result = JniReference{});

    [[nodiscard]] JniReference NewLocalRef(std::uint64_t thread_id,
                                           JniReference source);
    [[nodiscard]] JniReference PublishLocalObject(
        std::uint64_t thread_id, JniObjectIdentity object);
    [[nodiscard]] JniReference PublishGlobalObjectForHle(
        std::uint64_t thread_id, JniObjectIdentity object);
    bool DeleteLocalRef(std::uint64_t thread_id, JniReference reference);
    [[nodiscard]] JniReference NewGlobalRef(std::uint64_t thread_id,
                                            JniReference source);
    void DeleteGlobalRef(std::uint64_t thread_id, JniReference reference);
    [[nodiscard]] JniReference NewWeakGlobalRef(std::uint64_t thread_id,
                                                JniReference source);
    void DeleteWeakGlobalRef(std::uint64_t thread_id,
                             JniReference reference);
    [[nodiscard]] bool IsSameObject(std::uint64_t thread_id,
                                    JniReference left,
                                    JniReference right) const;
    [[nodiscard]] std::optional<JniObjectIdentity> ResolveObjectForHle(
        std::uint64_t thread_id, JniReference reference) const;
    [[nodiscard]] std::optional<JniReferenceSnapshot> TrySnapshot() const { return references_.TrySnapshot(); }
    [[nodiscard]] std::size_t GlobalReferenceCount() const;
    void VisitReferenceRoots(const JniReferenceTable::RootVisitor& visitor) const;
    void ClearWeakReferences(const std::function<bool(JniObjectIdentity)>& dead);

    void Throw(std::uint64_t thread_id, JniReference throwable);
    // VM owner materializes/publishes a real local Throwable; standalone JNI
    // retains its metadata-only representation. Called outside internal locks.
    using ThrowableFactory = std::function<JniReference(std::uint64_t, JniObjectIdentity, const std::string&)>;
    void SetThrowableFactory(ThrowableFactory factory);
    void ThrowNew(std::uint64_t thread_id,
                  JniObjectIdentity exception_class,
                  std::string modified_utf8_message);
    [[nodiscard]] JniReference ExceptionOccurred(std::uint64_t thread_id);
    [[nodiscard]] bool ExceptionCheck(std::uint64_t thread_id) const;
    [[nodiscard]] std::optional<JniThrowableMetadata> PendingExceptionMetadata(std::uint64_t thread_id) const;
    using ExceptionDescriber = std::function<void(std::uint64_t, JniObjectIdentity)>;
    void SetExceptionDescriber(ExceptionDescriber describer);
    void ExceptionDescribe(std::uint64_t thread_id);
    void ExceptionClear(std::uint64_t thread_id);
    [[nodiscard]] std::vector<base::LogRecord> ExceptionDiagnostics() const;
    void MonitorEnter(std::uint64_t thread_id, JniReference object);
    void MonitorExit(std::uint64_t thread_id, JniReference object);
    [[nodiscard]] std::size_t InterruptMonitorWaiters();
    [[nodiscard]] std::size_t ShutdownMonitors();
    [[nodiscard]] JniMonitorSnapshot MonitorSnapshot(
        JniObjectIdentity object) const;
    void SetMonitorHooks(JniMonitorHooks hooks);
    void SetReflectionHooks(JniReflectionHooks hooks);
    // VM-owned allocation publishes a local reference in the calling thread.
    using ObjectAllocationHook = std::function<JniReference(std::uint64_t, JniReference)>;
    void SetObjectAllocationHook(ObjectAllocationHook hook);
    [[nodiscard]] bool HasObjectAllocationHook() const;
    [[nodiscard]] JniReference AllocObject(std::uint64_t thread, JniReference java_class);
    [[nodiscard]] JniMethodId FromReflectedMethod(std::uint64_t thread, JniReference object);
    [[nodiscard]] JniFieldId FromReflectedField(std::uint64_t thread, JniReference object);
    [[nodiscard]] JniReference ToReflectedMethod(std::uint64_t thread, JniReference owner,
                                                JniMethodId id, bool is_static);
    [[nodiscard]] JniReference ToReflectedField(std::uint64_t thread, JniReference owner,
                                               JniFieldId id, bool is_static);

    // ABI owners check before resolution can materialize metadata or run code.
    using PendingClassResolver = std::function<std::string(const JniThrowableMetadata&)>;
    using PendingWarningObserver = std::function<void(const JniPendingCallWarning&)>;
    void SetPendingCallDiagnostics(PendingClassResolver resolver, PendingWarningObserver observer = {});
    void EnterGuestCall(std::uint64_t thread, JniSlot slot, std::uint32_t lr);
    void LeaveGuestCall(std::uint64_t thread);
    [[nodiscard]] std::vector<base::LogRecord> PendingCallDiagnostics() const;
    void RequireAllowed(std::uint64_t thread_id, const char* slot_name) const;

private:
    mutable std::mutex attachment_mutex_;
    std::map<std::uint64_t, std::string> attachment_names_;
    std::function<void(std::uint64_t)> thread_detach_guard_;
    mutable std::mutex reflection_hooks_mutex_;
    JniReflectionHooks reflection_hooks_;
    mutable std::mutex object_allocation_mutex_;
    ObjectAllocationHook object_allocation_hook_;
    JniReferenceTable references_;
    JniExceptionState exceptions_;
    JniMonitorTable monitors_;
    mutable std::mutex monitor_hooks_mutex_;
    JniMonitorHooks monitor_hooks_;
    ThrowableFactory throwable_factory_;
    ExceptionDescriber exception_describer_;
    std::vector<JniObjectIdentity> describing_roots_;
    mutable std::mutex throwable_mutex_;
    std::map<std::uint64_t, JniThrowableMetadata> throwables_;
    base::Logger exception_logger_;
    mutable base::Logger pending_logger_;
    mutable std::mutex pending_diagnostics_mutex_;
    PendingClassResolver pending_class_resolver_;
    PendingWarningObserver pending_warning_observer_;
    std::map<std::uint64_t, std::size_t> guest_call_depth_;
    mutable std::set<std::tuple<std::uint16_t, std::uint64_t, std::string>> pending_warned_;
    void ReportPendingCall(std::uint64_t thread, JniSlot slot, std::uint32_t lr) const;
};

}  // namespace ogplay::runtime
