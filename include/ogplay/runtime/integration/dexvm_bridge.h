#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"

namespace ogplay::runtime {

struct DexVmAndroidContext;

// Assembles the dexvm interpreter on top of a running Android guest call
// session and bridges both JNI directions (docs/design/dexvm.md
// §1):
//   outbound  interpreter -> native: descriptor-driven A32 marshaling into
//             the existing guest call executor (RegisterNatives mappings
//             first, then Java_ export names);
//   inbound   native -> interpreter: interpreted dex classes plus missing
//             code-defined intrinsic platform classes are registered into
//             the session's JniClassRegistry with "dexvm.m<id>" handlers,
//             so FindClass/GetMethodID/Call* resolve the same linked VM facts
//             through the unchanged 233-slot ABI (the third route).

struct DexVmBridgeConfig final {
    dexvm::InterpreterConfig interpreter{};
    dexvm::JavaObjectModelConfig heap{};
    // Embedders without Bionic/ICU may supply the process facts explicitly.
    std::function<void(dexvm::CoreIntrinsicServices&)> configure_core_services{};
};

class DexVmBridgeError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class DexVmGuestBridge final : public dexvm::NativeMethodBridge {
public:
    DexVmGuestBridge(AndroidGuestCallSession& session, std::vector<std::uint8_t> dex_bytes,
                     std::span<const dexvm::IntrinsicClassDecl> platform_catalog,
                     const std::shared_ptr<DexVmAndroidContext>& android_context, base::CapabilityLedger& ledger,
                     base::Logger* logger, DexVmBridgeConfig config = {},
                     std::vector<std::vector<std::uint8_t>> boot_dex_files = {},
                     std::vector<std::vector<std::uint8_t>> secondary_dex_bytes = {});
    ~DexVmGuestBridge() override;
    DexVmGuestBridge(const DexVmGuestBridge&) = delete;
    DexVmGuestBridge& operator=(const DexVmGuestBridge&) = delete;

    [[nodiscard]] dexvm::Interpreter& Vm() noexcept;
    // Guest Java threads of this session. Destroyed (interrupt then join)
    // before the interpreter, so no host thread outlives the object world.
    [[nodiscard]] dexvm::VmThreadRuntime& Threads() noexcept;
    [[nodiscard]] dexvm::DexClassLinker& Linker() noexcept;
    [[nodiscard]] dexvm::JavaObjectModel& Model() noexcept;
    [[nodiscard]] AndroidGuestCallSession& Session() noexcept;

    // Reference conversions on the session root thread.
    [[nodiscard]] JniReference PublishLocal(dexvm::VmObjectRef ref);
    [[nodiscard]] dexvm::VmObjectRef FromReference(JniReference reference);
    [[nodiscard]] std::optional<JniObjectIdentity> RegisteredClassIdentity(dexvm::DexClassId java_class) const;

    // Outbound native invocation (dexvm::NativeMethodBridge).
    [[nodiscard]] dexvm::VmValue Invoke(const dexvm::LinkedMethod& method, dexvm::VmObjectRef receiver,
                                        std::span<const dexvm::VmValue> arguments) override;
    [[nodiscard]] std::unique_ptr<dexvm::NativeCleanupScope> EnterResourceCleanup() override;
    void AttachThread(std::uint64_t guest_thread_id, std::uint64_t execution_token) override;
    void DetachThread(std::uint64_t guest_thread_id, std::uint64_t execution_token) noexcept override;
    [[nodiscard]] bool AnySignalPending() const noexcept override;
    [[nodiscard]] std::uint64_t SignalThread(std::uint64_t execution_token) const override;
    [[nodiscard]] bool SignalDeliverable(std::uint64_t native_thread) const override;
    void DeliverSignals(std::uint64_t execution_token) override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime
