#include "ogplay/hal/native_window.h"
#include <future>
#include "ogplay/runtime/jni/host_copy_payload_provider.h"
#include "boot_dex.h"
// Monitor wait set across real host threads (DVM-29, design 04 §4).
// The sequence under test is AOSP vm/Sync.cpp waitMonitor: validate the
// owner, save the recursion depth, release the monitor completely, join the
// wait set, and only return (or throw InterruptedException) after the
// monitor has been re-acquired at the saved depth.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/hal/clock.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/object_model.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/dexvm/vm_threads.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "interpreter_backends.h"

namespace {

using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

std::vector<std::uint8_t> ReadFixture(const std::string& name) {
    const std::string path = std::string(OGPLAY_DEXVM_FIXTURE_DIR) + "/" + name;
    std::ifstream stream(path, std::ios::binary);
    REQUIRE_MESSAGE(stream.good(), "missing fixture: ", path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

// Publishes one pending native signal for an execution context.
struct SignalBridge final : NativeMethodBridge {
    static constexpr std::uint64_t kThreadOffset = 100;
    VmExecutionLock* lock{};
    std::atomic<std::uint64_t> pending_thread{};
    mutable std::atomic<int> pending_checks{};
    std::atomic<std::thread::id> handler_host{};
    std::atomic<int> delivered{};
    std::atomic<bool> held_lock{};
    std::atomic<bool> stop{};

    VmValue Invoke(const LinkedMethod&, VmObjectRef, std::span<const VmValue>) override { return VmValue::Void(); }

    bool AnySignalPending() const noexcept override {
        ++pending_checks;
        return pending_thread.load() != 0;
    }

    std::uint64_t SignalThread(const std::uint64_t token) const override { return token + kThreadOffset; }

    bool SignalDeliverable(const std::uint64_t thread) const override { return pending_thread.load() == thread; }

    void DeliverSignals(const std::uint64_t token) override {
        auto expected = token + kThreadOffset;
        if (!pending_thread.compare_exchange_strong(expected, 0)) return;
        held_lock = lock->HeldByCurrentThread();
        handler_host = std::this_thread::get_id();
        ++delivered;
        if (stop) throw DexVmError(DexVmErrorReason::thread_stopped, "handler cancelled");
    }

    void Send(Interpreter& vm, const std::uint64_t token) {
        pending_thread = token + kThreadOffset;
        vm.NotifyNativeSignal();
    }
};

struct MonitorVm final {
    ogplay::runtime::HostCopyJavaPayloadProvider arrays_payload;
    JniPrimitiveArrayStore arrays{arrays_payload};
    JavaObjectModel model;
    DexClassLinker linker;
    ogplay::base::CapabilityLedger ledger;
    Interpreter interpreter;
    VmThreadRuntime threads;
    // Stands in for the lifecycle driver's published uptime: the tests move
    // it explicitly, so timed waits stay reproducible.
    std::atomic<std::int64_t> clock_millis{0};
    std::atomic<std::int64_t> fake_real{};

    explicit MonitorVm(const bool platform_bindings = false,
                       const InterpreterBackend backend = InterpreterBackend::threaded,
                       NativeMethodBridge* bridge = nullptr)
        : model(arrays, {}), linker(),
          interpreter(
              [this, platform_bindings]() -> DexClassLinker& {
                  linker.RegisterIntrinsics(CoreIntrinsicCatalog(ogplay::test::CoreBootFixtureServices()));
                  if (platform_bindings)
                      linker.RegisterIntrinsics(AndroidIntrinsicCatalog(std::make_shared<DexVmAndroidContext>()));
                  ogplay::test::RegisterBootDex(linker);
                  linker.RegisterDex(ReadFixture("interp.dex"));
                  linker.Link();
                  return linker;
              }(),
              model, bridge, ledger, InterpreterConfig{.backend = backend}),
          threads(interpreter) {}

    void UseTestClock() {
        interpreter.Monitors().SetTimeSource([this] { return clock_millis.load(); });
    }

    [[nodiscard]] VmMethodId Static(const std::string& class_descriptor, const std::string& name,
                                    const std::string& descriptor) {
        const auto java_class = linker.FindClass(class_descriptor);
        REQUIRE_MESSAGE(java_class.has_value(), class_descriptor);
        const auto method = linker.FindDirectMethod(*java_class, name, descriptor);
        REQUIRE_MESSAGE(method.has_value(), name);
        return *method;
    }

    [[nodiscard]] VmCallOutcome CallStatic(const std::string& class_descriptor, const std::string& name,
                                           const std::string& descriptor) {
        return interpreter.Call(Static(class_descriptor, name, descriptor), {});
    }

    [[nodiscard]] VmObjectRef Make(const std::string& class_descriptor) {
        const auto outcome = CallStatic(class_descriptor, "make", "()Ljava/lang/Runnable;");
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return outcome.value.ref;
    }

    [[nodiscard]] VmObjectRef Lock() {
        const auto outcome = CallStatic("LWaitProbe;", "lock", "()Ljava/lang/Object;");
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return outcome.value.ref;
    }

    [[nodiscard]] std::int32_t Observed() {
        const auto outcome = CallStatic("LWaitProbe;", "observed", "()I");
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        return outcome.value.AsInt();
    }

    [[nodiscard]] VmObjectRef NewThreadObject() { return interpreter.NewIntrinsicInstance("Ljava/lang/Object;"); }
};

// Observes another host thread reaching a state. Every use below has a real
// terminating condition driven by this thread.
template <typename Predicate>
bool WaitFor(Predicate predicate) {
    for (int attempt = 0; attempt < 5000; ++attempt) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

}  // namespace

TEST_CASE("dexvm notifyAll releases a waiter parked on another host thread") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    const auto target = vm.Make("LWaitProbe;");
    const auto thread_object = target;

    vm.threads.Start(thread_object, "waiter", vm.threads.AllocateThreadId());
    // The waiter has to be in the wait set before anything signals it,
    // otherwise the test would pass without a wait set at all.
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));
    const auto monitor_snapshot = vm.interpreter.Monitors().TrySnapshotAll();
    REQUIRE(monitor_snapshot.has_value());
    const auto monitor = std::ranges::find(*monitor_snapshot, lock.Value(), &VmMonitorDiagnosticSnapshot::object);
    REQUIRE(monitor != monitor_snapshot->end());
    CHECK(monitor->entry_waiters.empty());
    CHECK(monitor->notify_wait_set.size() == 1U);
    CHECK(std::ranges::any_of(vm.threads.Snapshot(), [thread_object](const auto& thread) {
        return thread.object == thread_object.Value() && thread.wait_state == VmThreadWaitState::monitor;
    }));
    CHECK(vm.Observed() == 0);

    // signal() takes the same monitor, so it only completes because wait()
    // released it entirely.
    const auto signalled = vm.CallStatic("LWaitProbe;", "signal", "()V");
    REQUIRE(!signalled.exception.IsValid());
    vm.threads.Join(thread_object);

    CHECK(vm.Observed() == 1);
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 0U);
    CHECK(!vm.threads.TakeFailure().has_value());
}

TEST_CASE("conditional swap pacing releases two swaps while driver waits") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        MonitorVm vm(false, backend);
        vm.interpreter.BindDefaultExecutionHost();
        const auto worker_context = vm.interpreter.CreateExecutionContext();
        vm.UseTestClock();
        DexVmAndroidContext context;
        AttachEglSwapPacer(context, vm.interpreter.ExecutionLock());

        std::vector<std::int32_t> sequence;
        std::atomic<bool> record_failed{};
        std::atomic<bool> finished{};
        std::atomic<bool> watchdog_fired{};
        const auto record_swap = vm.Static("LSwapHandshake;", "recordSwap", "()V");
        std::exception_ptr worker_failure;
        std::atomic<bool> root_rejected{};
        std::thread worker([&] {
            try {
                // A blocked lifecycle thread retains ownership of its context.
                try {
                    (void)vm.interpreter.Call(record_swap, {});
                } catch (const DexVmError& error) {
                    root_rejected =
                        error.Reason() == DexVmErrorReason::internal_invariant &&
                        (std::string(error.what()).find("bound to another host thread") != std::string::npos ||
                         std::string(error.what()).find("active on another host thread") != std::string::npos);
                }
                vm.interpreter.RunInExecutionContext(worker_context, [&] {
                    for (std::int32_t swap = 1; swap <= 2; ++swap) {
                        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
                        PaceEglSwap(context, vm.interpreter.ExecutionLock());
                        const auto recorded = vm.interpreter.Call(record_swap, {});
                        if (recorded.exception.IsValid()) record_failed = true;
                        sequence.push_back(swap);
                    }
                });
            } catch (...) {
                worker_failure = std::current_exception();
            }
        });
        std::thread watchdog([&] {
            for (int attempt = 0; attempt < 5000 && !finished.load(); ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!finished.load()) {
                watchdog_fired = true;
                ShutdownEglSwapPacer(context);
            }
        });

        const auto awaited = vm.CallStatic("LSwapHandshake;", "awaitTwo", "()V");
        const bool await_failed = awaited.exception.IsValid();
        worker.join();
        finished = true;
        watchdog.join();
        if (worker_failure) std::rethrow_exception(worker_failure);
        CHECK(root_rejected.load());
        CHECK_FALSE(watchdog_fired.load());
        CHECK_FALSE(await_failed);
        CHECK_FALSE(record_failed.load());
        const auto observed = vm.CallStatic("LSwapHandshake;", "observed", "()I");
        REQUIRE_FALSE(observed.exception.IsValid());
        CHECK(observed.value.AsInt() == 2);
        CHECK(sequence == std::vector<std::int32_t>{1, 2});

        DetachEglSwapPacer(context, vm.interpreter.ExecutionLock());
        vm.interpreter.DiscardExecutionContext(worker_context);
    }
}

TEST_CASE("conditional swap pacing waits for frame when driver is runnable") {
    MonitorVm vm;
    DexVmAndroidContext context;
    AttachEglSwapPacer(context, vm.interpreter.ExecutionLock());
    std::atomic<bool> entered{};
    std::atomic<bool> completed{};

    std::thread worker([&] {
        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
        entered = true;
        PaceEglSwap(context, vm.interpreter.ExecutionLock());
        completed = true;
    });
    const bool did_enter = WaitFor([&] { return entered.load(); });
    CHECK(did_enter);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(completed.load());

    if (did_enter) {
        AdvanceAndroidClock(context, 16'000'000);
        AdvanceEglSwapPacer(context);
    } else {
        ShutdownEglSwapPacer(context);
    }
    worker.join();
    CHECK(completed.load());
    DetachEglSwapPacer(context, vm.interpreter.ExecutionLock());
}

TEST_CASE("native swap of a Java window producer completes its display frame") {
    MonitorVm vm;
    DexVmAndroidContext context;
    auto& lock = vm.interpreter.ExecutionLock();
    AttachEglSwapPacer(context, lock);
    constexpr std::uint32_t kSurface = 3;
    std::atomic<bool> rendering{}, may_swap{}, swapped{}, may_swap_again{};
    std::atomic<bool> stranger_paced{true}, other_paced{true}, paced{}, blocked_paced{true};

    std::thread worker([&] {
        // Native-only EGL threads keep their own frame cap.
        stranger_paced = PaceNativeEglSwap(context, lock, kSurface);
        {
            std::scoped_lock guard(context.egl.pace_mutex);
            context.egl.producers[std::this_thread::get_id()] = {false, false, 7, 9, kSurface};
        }
        other_paced = PaceNativeEglSwap(context, lock, kSurface + 1);
        rendering = true;
        while (!may_swap)
            std::this_thread::yield();
        paced = PaceNativeEglSwap(context, lock, kSurface);
        swapped = true;
        while (!may_swap_again)
            std::this_thread::yield();
        blocked_paced = PaceNativeEglSwap(context, lock, kSurface);
    });
    CHECK(WaitFor([&] { return rendering.load(); }));
    CHECK_FALSE(stranger_paced.load());
    CHECK_FALSE(other_paced.load());
    // Still producing: the display frame has to wait for the swap.
    CHECK_FALSE(EglProducersSettled(context, false));
    may_swap = true;
    CHECK(WaitFor([&] { return EglProducersSettled(context, false); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(swapped.load());
    AdvanceAndroidClock(context, 16'000'000);
    AdvanceEglSwapPacer(context);
    CHECK(WaitFor([&] { return swapped.load(); }));
    CHECK(paced.load());
    CHECK_FALSE(EglProducersSettled(context, false));
    {
        // A blocked driver cannot advance the frame, so the swap must not depend on it.
        std::scoped_lock guard(context.egl.pace_mutex);
        context.egl.pace_driver_blocked = true;
    }
    may_swap_again = true;
    const bool exited = WaitFor([&] { return !blocked_paced.load(); });
    CHECK(exited);
    if (!exited) ShutdownEglSwapPacer(context);
    worker.join();
    DetachEglSwapPacer(context, lock);
}

TEST_CASE("EGL swap pacing skips a generation without millisecond progress after a blocked producer") {
    constexpr std::uint64_t native_thread = 7;
    MonitorVm vm;
    DexVmAndroidContext context;
    context.uptime_nanos = 0;
    context.frame_period_ns = 16'666'667;
    auto& execution = vm.interpreter.ExecutionLock();
    AttachEglSwapPacer(context, execution);
    std::atomic<int> completed{};
    std::atomic<bool> resume{}, finish{};
    std::array<std::int64_t, 3> released{};
    std::thread worker([&] {
        for (int index = 0; index < 3; ++index) {
            VmExecutionLockScope guard(execution);
            CHECK(PaceEglSwap(context, execution, native_thread));
            released[static_cast<std::size_t>(index)] = context.uptime_nanos.load();
            if (index == 0) {
                {
                    std::scoped_lock lock(context.egl.pace_mutex);
                    context.egl.producers.at(std::this_thread::get_id()).blocked = true;
                }
                completed = 1;
                const auto depth = execution.ReleaseForBlocking(false);
                while (!resume)
                    std::this_thread::yield();
                execution.ReacquireAfterBlocking(depth, false);
            } else {
                completed = index + 1;
            }
        }
        while (!finish)
            std::this_thread::yield();
    });
    const auto waiting = [&] {
        std::scoped_lock lock(context.egl.pace_mutex);
        return context.egl.producers.contains(worker.get_id()) && context.egl.producers.at(worker.get_id()).waiting;
    };
    CHECK(WaitFor(waiting));
    AdvanceAndroidClock(context, 16'000'000);
    AdvanceEglSwapPacer(context);
    CHECK(WaitFor([&] { return completed == 1; }));
    CHECK(EglProducersSettled(context, false));
    // The driver steps while the producer is blocked before its next time read.
    AdvanceAndroidClock(context, 16'000'000);
    AdvanceEglSwapPacer(context);
    resume = true;
    CHECK(WaitFor(waiting));
    AdvanceEglSwapPacer(context);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(completed == 1);
    CHECK(waiting());
    // A Clock notification alone cannot release a missed generation.
    AdvanceAndroidClock(context, 1'000'000);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(completed == 1);
    AdvanceEglSwapPacer(context);
    CHECK(WaitFor([&] { return completed == 2; }));
    CHECK(WaitFor(waiting));
    // A normal 16 ms manual step releases immediately, despite a 16.67 ms period.
    AdvanceAndroidClock(context, 16'000'000);
    AdvanceEglSwapPacer(context);
    CHECK(WaitFor([&] { return completed == 3; }));
    ShutdownEglSwapPacer(context);
    finish = true;
    worker.join();
    CHECK(released[0] == 16'000'000);
    CHECK(released[1] == 33'000'000);
    CHECK(released[2] == 49'000'000);
    CHECK(released[1] - released[0] >= 1'000'000);
    CHECK(released[2] - released[1] >= 1'000'000);
    DetachEglSwapPacer(context, execution);
}

TEST_CASE("EGL swap pacing uses the realtime stall budget and resumes generation pacing") {
    for (const bool blocked_on_entry : {true, false}) {
        MonitorVm vm;
        DexVmAndroidContext context;
        context.uptime_nanos = 0;
        context.frame_period_ns = 16'666'667;
        std::atomic<std::int64_t> realtime{};
        context.stall_clock = std::make_shared<ogplay::hal::RealtimeClock>(
            1000, [&] { return ogplay::hal::RealtimeClock::TimePoint{} + std::chrono::milliseconds(realtime.load()); });
        auto& execution = vm.interpreter.ExecutionLock();
        auto& monitors = vm.interpreter.Monitors();
        monitors.SetNanoTimeSource([&] { return context.uptime_nanos.load(); });
        monitors.SetRealtimeSource([&] { return static_cast<std::int64_t>(context.stall_clock->Ticks()); });
        monitors.SetClockAdvance([&](std::int64_t delta) { AdvanceAndroidClock(context, delta * 1'000'000); });
        context.clock_monitors = &monitors;
        AttachEglSwapPacer(context, execution);
        const auto block_driver = [&](bool blocked) {
            monitors.ObserveClockDriverBlocking(blocked);
            {
                std::scoped_lock lock(context.egl.pace_mutex);
                context.egl.pace_driver_blocked = blocked;
            }
            context.egl.pace_changed.notify_all();
        };
        if (blocked_on_entry) block_driver(true);
        std::atomic<int> completed{};
        std::atomic<bool> finish{};
        std::array<std::int64_t, 3> released{};
        std::thread worker([&] {
            for (int index = 0; index < 3; ++index) {
                VmExecutionLockScope guard(execution);
                CHECK(PaceEglSwap(context, execution));
                released[static_cast<std::size_t>(index)] = context.uptime_nanos.load();
                completed = index + 1;
            }
            while (!finish)
                std::this_thread::yield();
        });
        const auto entered_at = [&](std::int64_t uptime) {
            std::scoped_lock lock(context.egl.pace_mutex);
            const auto it = context.egl.swap_timing.find(worker.get_id());
            return it != context.egl.swap_timing.end() && it->second.entered_uptime_nanos == uptime;
        };
        CHECK(WaitFor([&] { return entered_at(0); }));
        if (!blocked_on_entry) block_driver(true);
        // Even with generations advancing, frozen realtime grants no uptime.
        AdvanceEglSwapPacer(context);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(completed == 0);
        CHECK(context.uptime_nanos == 0);
        CHECK_FALSE(execution.HeldByCurrentThread());
        {
            const VmExecutionLockScope guard(execution);
        }
        realtime = 1;
        context.egl.pace_changed.notify_all();
        CHECK(WaitFor([&] { return completed == 1; }));
        CHECK(WaitFor([&] { return entered_at(1'000'000); }));
        realtime = 17;
        context.egl.pace_changed.notify_all();
        CHECK(WaitFor([&] { return context.uptime_nanos == 17'000'000; }));
        CHECK(completed == 1);  // R1 + 16.67 ms has not elapsed.
        realtime = 18;
        context.egl.pace_changed.notify_all();
        CHECK(WaitFor([&] { return completed == 2; }));
        CHECK(WaitFor([&] { return entered_at(18'000'000); }));
        block_driver(false);
        // Restoring the driver restores the normal rule, with no period penalty.
        AdvanceAndroidClock(context, 1'000'000);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(completed == 2);
        AdvanceEglSwapPacer(context);
        CHECK(WaitFor([&] { return completed == 3; }));
        ShutdownEglSwapPacer(context);
        finish = true;
        worker.join();
        CHECK(released == std::array<std::int64_t, 3>{1'000'000, 18'000'000, 19'000'000});
        DetachEglSwapPacer(context, execution);
    }
}

TEST_CASE("native-owned EGL swaps keep millisecond pacing outside the producer handshake") {
    MonitorVm vm;
    DexVmAndroidContext context;
    context.uptime_nanos = 0;
    auto& execution = vm.interpreter.ExecutionLock();
    AttachEglSwapPacer(context, execution);
    std::atomic<bool> released{};
    std::thread worker([&] {
        VmExecutionLockScope guard(execution);
        CHECK(PaceEglSwap(context, execution));
        released = true;
    });
    CHECK(WaitFor([&] {
        std::scoped_lock lock(context.egl.pace_mutex);
        return context.egl.swap_timing.contains(worker.get_id());
    }));
    {
        std::scoped_lock lock(context.egl.pace_mutex);
        CHECK(context.egl.producers.empty());
    }
    CHECK(EglProducersSettled(context, false));
    AdvanceEglSwapPacer(context);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(released.load());
    AdvanceAndroidClock(context, 16'000'000);
    AdvanceEglSwapPacer(context);
    CHECK(WaitFor([&] { return released.load(); }));
    worker.join();
    {
        std::scoped_lock lock(context.egl.pace_mutex);
        CHECK(context.egl.producers.empty());
    }
    DetachEglSwapPacer(context, execution);
}

TEST_CASE("host-following EGL swap pacing measures the minimum interval from the previous release") {
    MonitorVm vm;
    std::atomic<std::uint64_t> host{};
    DexVmAndroidContext context;
    context.uptime_nanos = 0;
    context.uptime_nanos.SetSourceForTesting([&] { return host.load(); });
    SetAndroidClockMode(context, AndroidUptime::Mode::following);
    auto& execution = vm.interpreter.ExecutionLock();
    AttachEglSwapPacer(context, execution);
    std::array<std::int64_t, 3> released{};
    std::atomic<std::size_t> count{};
    std::thread worker([&] {
        VmExecutionLockScope guard(execution);
        for (std::size_t i = 0; i < released.size(); ++i) {
            if (i == 1) host = 2'000'000;
            if (i == 2) host = 2'750'000;
            CHECK(PaceEglSwap(context, execution, 7, 3, 9));
            released[i] = context.uptime_nanos.load();
            ++count;
        }
    });
    const auto waiting = [&] {
        std::scoped_lock lock(context.egl.pace_mutex);
        const auto it = context.egl.producers.find(worker.get_id());
        return it != context.egl.producers.end() && it->second.waiting;
    };
    for (std::size_t i = 0; i < released.size(); ++i) {
        CHECK(WaitFor(waiting));
        AdvanceEglSwapPacer(context);
        if (i == 2) {
            CHECK_FALSE(EglProducersSettled(context, false));
            host = 2'999'999;
            CHECK(count.load() == 2);
            host = 3'000'000;
        }
        if (!WaitFor([&] { return count.load() == i + 1; })) {
            ShutdownEglSwapPacer(context);
            break;
        }
    }
    worker.join();
    CHECK(released == std::array<std::int64_t, 3>{0, 2'000'000, 3'000'000});
    DetachEglSwapPacer(context, execution);
}

TEST_CASE("dexvm Object.wait expires on the following Clock without publication or a 10 ms floor") {
    DexVmAndroidContext context;
    MonitorVm vm;
    auto& monitors = vm.interpreter.Monitors();
    context.clock_monitors = &monitors;
    monitors.SetNanoTimeSource([&] { return context.uptime_nanos.load(); });
    const auto object = vm.Lock();
    monitors.Enter(object, kRootLifecycleToken);
    SetAndroidClockMode(context, AndroidUptime::Mode::following);
    const auto start = context.uptime_nanos.load();
    CHECK(monitors.Wait(object, kRootLifecycleToken, 2) == VmWaitOutcome::timed_out);
    const auto end = context.uptime_nanos.load();
    CHECK(end / 1'000'000 >= start / 1'000'000 + 2);
    CHECK(end - start < 10'000'000);
    monitors.Exit(object, kRootLifecycleToken);
}

TEST_CASE("dexvm wait restores the full recursion depth before returning") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    const auto target = vm.Make("LWaitRecursion;");
    const auto thread_object = target;

    vm.threads.Start(thread_object, "recursive-waiter", vm.threads.AllocateThreadId());
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));
    // Depth three was released completely: this signal needs the monitor.
    REQUIRE(!vm.CallStatic("LWaitProbe;", "signal", "()V").exception.IsValid());
    vm.threads.Join(thread_object);

    // The body exits the monitor three times after waking. Without the
    // restored depth the second exit throws IllegalMonitorStateException,
    // which would land in TakeFailure instead of observed == 33.
    CHECK(!vm.threads.TakeFailure().has_value());
    CHECK(vm.Observed() == 33);
    CHECK(vm.interpreter.Monitors().HeldCount(1U) == 0U);
}

TEST_CASE("dexvm wait and notify require monitor ownership") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto notified = vm.CallStatic("LWaitProbe;", "notifyWithoutLock", "()V");
    REQUIRE(notified.exception.IsValid());
    CHECK(vm.linker.Class(notified.exception_class).descriptor == "Ljava/lang/IllegalMonitorStateException;");

    const auto waited = vm.CallStatic("LWaitProbe;", "waitWithoutLock", "()V");
    REQUIRE(waited.exception.IsValid());
    CHECK(vm.linker.Class(waited.exception_class).descriptor == "Ljava/lang/IllegalMonitorStateException;");
}

TEST_CASE("dexvm timed wait ends on the unified Clock deadline") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    // Run the timed wait on its own host thread so the test thread can move
    // the clock. Nothing ever notifies it: only the deadline gets it out.
    const auto waiter = vm.Make("LWaitTimedRunner;");
    const auto thread_object = waiter;
    vm.threads.Start(thread_object, "timed-waiter", vm.threads.AllocateThreadId());
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));

    for (int ms = 1; ms < 50; ++ms) {
        vm.clock_millis = ms;
        CHECK(vm.interpreter.Monitors().NotifyClockAdvanced(ms) == 0);
    }
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 1U);
    vm.clock_millis = 57;
    vm.threads.NotifyClockAdvanced();
    vm.threads.Join(thread_object);
    CHECK(!vm.threads.TakeFailure().has_value());
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 0U);
}

// AOSP vm/Sync.cpp waitMonitor rejects the (msec, nsec) pair as a unit
// before parking; the probes run without monitor ownership to pin that the
// argument check fires before the owner check, like wait(J)'s negative
// timeout in the monitor table.
TEST_CASE("dexvm Object.wait validates the millis/nanos pair") {
    MonitorVm vm;
    vm.UseTestClock();
    for (const auto* probe : {"waitNanoBadMillis", "waitNanoBadNanosLow", "waitNanoBadNanosHigh"}) {
        const auto outcome = vm.CallStatic("LWaitProbe;", probe, "()V");
        REQUIRE_MESSAGE(outcome.exception.IsValid(), probe);
        CHECK(vm.linker.Class(outcome.exception_class).descriptor == "Ljava/lang/IllegalArgumentException;");
        CHECK(outcome.exception_message == "timeout arguments out of range");
        CHECK(vm.interpreter.Monitors().WaitingCount(vm.Lock()) == 0U);
    }
}

// A nonzero nanos remainder below one millisecond rounds the deadline up:
// wait(0, 999999) parks on a 1 ms deadline (it must not become the untimed
// wait(0, 0)), and only the deadline gets the waiter out.
TEST_CASE("dexvm Object.wait rounds a nonzero nanos onto the deadline") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    const auto waiter = vm.Make("LWaitNanoRunner;");
    const auto thread_object = waiter;
    vm.threads.Start(thread_object, "nano-waiter", vm.threads.AllocateThreadId());
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));

    // Clock still at 0: the rounded-up deadline has not arrived yet.
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 1U);

    vm.clock_millis.store(1);
    vm.threads.NotifyClockAdvanced();
    vm.threads.Join(thread_object);
    CHECK(!vm.threads.TakeFailure().has_value());
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 0U);
}

TEST_CASE("dexvm timed wait without a Clock fails instead of guessing") {
    MonitorVm vm;  // no time source published
    CHECK_THROWS_AS(static_cast<void>(vm.CallStatic("LWaitProbe;", "waitTimedOnce", "()V")), DexVmError);
    bool recorded = false;
    for (const auto& hit : vm.ledger.Unimplemented()) {
        if (hit.id == "dexvm.monitors.wait_without_clock") recorded = true;
    }
    CHECK(recorded);
}

TEST_CASE("dexvm interrupt wakes a waiter and re-acquires before throwing") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        MonitorVm vm(false, backend);
        vm.UseTestClock();
        const auto lock = vm.Lock();
        const auto target = vm.Make("LWaitInterrupt;");
        const auto thread_object = target;

        vm.threads.Start(thread_object, "interruptible", vm.threads.AllocateThreadId());
        REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));

        vm.threads.Interrupt(thread_object);
        vm.threads.Join(thread_object);

        // The body caught InterruptedException and then exited the monitor. That
        // exit only balances if wait() re-acquired it before throwing.
        CHECK(!vm.threads.TakeFailure().has_value());
        CHECK(vm.Observed() == 7);
        // "The interrupted status of the current thread is cleared when this
        // exception is thrown" (JLS, AOSP waitMonitor done:).
        CHECK(!vm.threads.IsInterrupted(thread_object));
        CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 0U);
    }
}

TEST_CASE("dexvm interrupt before wait is honoured without parking") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    // Root context token is 1; interrupt it before it ever waits.
    vm.interpreter.Monitors().Interrupt(1U);
    vm.interpreter.Monitors().Enter(lock, 1U);
    const auto outcome = vm.interpreter.Monitors().Wait(lock, 1U, 0);
    CHECK(outcome == VmWaitOutcome::interrupted);
    // Ownership survives an interrupted wait.
    CHECK(vm.interpreter.Monitors().IsOwner(lock, 1U));
    CHECK(!vm.interpreter.Monitors().Interrupted(1U));
    vm.interpreter.Monitors().Exit(lock, 1U);
}

TEST_CASE("dexvm teardown wakes every waiter and stops the thread") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    const auto target = vm.Make("LWaitProbe;");
    const auto thread_object = target;

    vm.threads.Start(thread_object, "waiter", vm.threads.AllocateThreadId());
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));

    vm.threads.Shutdown();
    CHECK(vm.threads.LiveCount() == 0U);
    CHECK(vm.interpreter.Monitors().ShuttingDown());
    // Waking at teardown is not a guest failure, and nothing was observed.
    CHECK(!vm.threads.TakeFailure().has_value());
}

TEST_CASE("native signals run on threads waiting or executing in Java and the wait continues") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        SignalBridge bridge;
        MonitorVm vm(false, backend, &bridge);
        bridge.lock = &vm.interpreter.ExecutionLock();
        vm.UseTestClock();
        auto& monitors = vm.interpreter.Monitors();
        const auto lock = vm.Lock();
        const auto token_of = [&](const VmObjectRef thread) {
            for (const auto& entry : vm.threads.Snapshot())
                if (entry.object == thread.Value()) return entry.context_token;
            return std::uint64_t{};
        };
        const auto waiting = [&](const VmObjectRef thread) {
            return WaitFor([&] {
                return std::ranges::any_of(vm.threads.Snapshot(), [&](const auto& entry) {
                    return entry.object == thread.Value() && entry.wait_state == VmThreadWaitState::monitor;
                });
            });
        };
        const auto deliver = [&](const std::uint64_t token) {
            const auto before = bridge.delivered.load();
            bridge.Send(vm.interpreter, token);
            CHECK(WaitFor([&] { return bridge.delivered.load() == before + 1; }));
            CHECK(bridge.held_lock.load());
            CHECK(bridge.handler_host.load() != std::this_thread::get_id());
        };

        // Contended monitor entry, then an unbounded Object.wait.
        {
            const VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
            monitors.Enter(lock, 1U);
        }
        const auto waiter = vm.Make("LWaitProbe;");
        vm.threads.Start(waiter, "waiter", vm.threads.AllocateThreadId());
        REQUIRE(waiting(waiter));
        CHECK(monitors.WaitingCount(lock) == 0U);
        deliver(token_of(waiter));
        CHECK(waiting(waiter));
        CHECK(vm.threads.IsAlive(waiter));
        {
            const VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
            monitors.Exit(lock, 1U);
        }
        REQUIRE(WaitFor([&] { return monitors.WaitingCount(lock) == 1U; }));
        deliver(token_of(waiter));
        deliver(token_of(waiter));
        CHECK(monitors.WaitingCount(lock) == 1U);
        CHECK(vm.Observed() == 0);
        // A signal for another thread leaves this wait alone.
        const auto before = bridge.delivered.load();
        bridge.Send(vm.interpreter, token_of(waiter) + 50U);
        CHECK(monitors.WaitingCount(lock) == 1U);
        CHECK(bridge.delivered.load() == before);
        bridge.pending_thread = 0;
        REQUIRE(!vm.CallStatic("LWaitProbe;", "signal", "()V").exception.IsValid());
        vm.threads.Join(waiter);
        CHECK(vm.Observed() == 1);

        // Bytecode loop: no wait to interrupt, only the safepoint.
        const auto spinner = vm.Make("LThreadSpin;");
        vm.threads.Start(spinner, "spin", vm.threads.AllocateThreadId());
        REQUIRE(WaitFor([&] { return token_of(spinner) != 0; }));
        deliver(token_of(spinner));
        CHECK(vm.threads.IsAlive(spinner));

        // Thread.join and Thread.sleep park the root context on this host.
        vm.threads.SetRootThreadObject(vm.NewThreadObject());
        const auto on_root = [&](const std::function<void()>& park, const std::function<void()>& finish) {
            const auto delivered = bridge.delivered.load();
            const auto root_host = std::this_thread::get_id();
            std::thread sender([&] {
                CHECK(WaitFor([&] {
                    return std::ranges::any_of(vm.threads.Snapshot(), [](const auto& entry) {
                        return entry.context_token == 1U && entry.wait_state != VmThreadWaitState::none;
                    });
                }));
                bridge.Send(vm.interpreter, 1U);
                static_cast<void>(WaitFor([&] { return bridge.delivered.load() == delivered + 1; }));
                finish();
            });
            {
                const VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
                park();
            }
            sender.join();
            CHECK(bridge.delivered.load() == delivered + 1);
            CHECK(bridge.handler_host.load() == root_host);
            CHECK(bridge.held_lock.load());
        };
        on_root([&] { vm.threads.Sleep(1000); },
                [&] {
                    vm.clock_millis += 1000;
                    vm.threads.NotifyClockAdvanced();
                });
        on_root([&] { vm.threads.Join(spinner, 1000); },
                [&] {
                    vm.clock_millis += 1000;
                    vm.threads.NotifyClockAdvanced();
                });
        on_root([&] { vm.threads.Join(spinner); },
                [&] { vm.interpreter.RequestStop(vm.interpreter.ExecutionContext(token_of(spinner))); });
        CHECK(!vm.threads.IsAlive(spinner));
        vm.threads.Shutdown();
        CHECK(!vm.threads.TakeFailure().has_value());
    }
}

TEST_CASE("a native signal handler that ends the thread leaves no monitor wait behind") {
    SignalBridge bridge;
    MonitorVm vm(false, InterpreterBackend::threaded, &bridge);
    bridge.lock = &vm.interpreter.ExecutionLock();
    vm.UseTestClock();
    const auto lock = vm.Lock();
    const auto waiter = vm.Make("LWaitProbe;");
    vm.threads.Start(waiter, "waiter", vm.threads.AllocateThreadId());
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));
    bridge.stop = true;
    for (const auto& entry : vm.threads.Snapshot())
        if (entry.object == waiter.Value()) bridge.Send(vm.interpreter, entry.context_token);
    CHECK(WaitFor([&] { return !vm.threads.IsAlive(waiter); }));
    CHECK(bridge.delivered.load() == 1);
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 0U);
    CHECK(vm.Observed() == 0);
    vm.threads.Shutdown();
}

TEST_CASE("dexvm monitor-exit without ownership is a guest exception") {
    MonitorVm vm;
    const auto lock = vm.Lock();
    CHECK_THROWS_AS(vm.interpreter.Monitors().Exit(lock, 1U), VmJavaThrow);
}

TEST_CASE("dexvm monitor diagnostics distinguish entry and notify waiters") {
    MonitorVm vm;
    const auto lock = vm.Lock();
    {
        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
        vm.interpreter.Monitors().Enter(lock, 1U);
    }
    std::atomic<bool> acquired{};
    std::thread entrant([&] {
        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
        vm.interpreter.Monitors().Enter(lock, 2U);
        acquired.store(true, std::memory_order_release);
        vm.interpreter.Monitors().Exit(lock, 2U);
    });
    std::optional<std::vector<VmMonitorDiagnosticSnapshot>> snapshot;
    REQUIRE(WaitFor([&] {
        snapshot = vm.interpreter.Monitors().TrySnapshotAll();
        return snapshot && std::ranges::any_of(*snapshot, [&](const auto& item) {
                   return item.object == lock.Value() && item.owner == 1U &&
                          item.entry_waiters == std::vector<std::uint64_t>{2U};
               });
    }));
    const auto item = std::ranges::find(*snapshot, lock.Value(), &VmMonitorDiagnosticSnapshot::object);
    REQUIRE(item != snapshot->end());
    CHECK(item->notify_wait_set.empty());
    CHECK_FALSE(acquired.load(std::memory_order_acquire));
    {
        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
        vm.interpreter.Monitors().Exit(lock, 1U);
    }
    entrant.join();
    CHECK(acquired.load(std::memory_order_acquire));
}

TEST_CASE("dexvm monitor hands off to a queued entrant before the releaser can reenter") {
    MonitorVm vm;
    const auto object = vm.Lock();
    auto& monitors = vm.interpreter.Monitors();
    auto& execution_lock = vm.interpreter.ExecutionLock();
    {
        const VmExecutionLockScope execution(execution_lock);
        monitors.Enter(object, 1U);
    }

    bool acquired = false;
    std::thread entrant([&] {
        const VmExecutionLockScope execution(execution_lock);
        monitors.Enter(object, 2U);
        acquired = true;
        monitors.Exit(object, 2U);
    });
    const bool queued = WaitFor([&] {
        const auto snapshot = monitors.TrySnapshotAll();
        return snapshot && std::ranges::any_of(*snapshot, [&](const auto& item) {
                   return item.object == object.Value() && item.entry_waiters == std::vector<std::uint64_t>{2U};
               });
    });

    int reentries = 0;
    {
        // The entrant cannot resume until this thread releases the execution lock.
        const VmExecutionLockScope execution(execution_lock);
        monitors.Exit(object, 1U);
        while (queued && !acquired && reentries < 3) {
            monitors.Enter(object, 1U);
            ++reentries;
            monitors.Exit(object, 1U);
        }
    }
    entrant.join();

    REQUIRE(queued);
    CHECK(reentries == 1);
}

TEST_CASE("dexvm uncontended monitor traffic leaves unrelated waiters parked") {
    SignalBridge bridge;
    MonitorVm vm(false, InterpreterBackend::threaded, &bridge);
    bridge.lock = &vm.interpreter.ExecutionLock();
    const auto waited = vm.Lock();
    const auto unrelated = vm.NewThreadObject();
    auto& monitors = vm.interpreter.Monitors();
    auto& execution_lock = vm.interpreter.ExecutionLock();

    auto outcome = VmWaitOutcome::shut_down;
    std::thread waiter([&] {
        const VmExecutionLockScope execution(execution_lock);
        monitors.Enter(waited, 2U);
        outcome = monitors.Wait(waited, 2U, 0);
        monitors.Exit(waited, 2U);
    });
    const bool parked = WaitFor([&] { return monitors.WaitingCount(waited) == 1U; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // A parked waiter polls the bridge once per wakeup.
    const auto before = bridge.pending_checks.load();
    for (int pass = 0; pass < 200; ++pass) {
        const VmExecutionLockScope execution(execution_lock);
        monitors.Enter(unrelated, 1U);
        monitors.NotifyAll(unrelated, 1U);
        monitors.Exit(unrelated, 1U);
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    const auto wakeups = bridge.pending_checks.load() - before;
    {
        const VmExecutionLockScope execution(execution_lock);
        monitors.Enter(waited, 1U);
        monitors.Notify(waited, 1U);
        monitors.Exit(waited, 1U);
    }
    waiter.join();

    REQUIRE(parked);
    // The host may wake a condition variable spuriously, but not once per pass.
    CHECK(wakeups < 20);
    CHECK(outcome == VmWaitOutcome::notified);
}

// The root lifecycle context parks on the very host thread that pumps a
// deterministic unified Clock (the frame loop), so a timed park on that
// Clock would wait forever. A pump-driven test clock plus the published
// advance models that session; without the fast-forward this wait parks
// forever, which is how a title licence poll in onCreate froze sessions.
TEST_CASE("dexvm root timed wait catches up using injected real time") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    std::vector<std::int64_t> advances;
    vm.interpreter.Monitors().SetRealtimeSource([&] { return vm.fake_real.fetch_add(2); });
    vm.interpreter.Monitors().ObserveClockDriverBlocking(true);
    vm.interpreter.Monitors().SetClockAdvance([&](const std::int64_t delta_millis) {
        vm.clock_millis += delta_millis;
        advances.push_back(delta_millis);
    });
    vm.interpreter.Monitors().Enter(lock, kRootLifecycleToken);
    CHECK(vm.interpreter.Monitors().Wait(lock, kRootLifecycleToken, 50) == VmWaitOutcome::timed_out);
    CHECK_FALSE(advances.empty());
    CHECK(advances.front() <= 2);
    CHECK(vm.clock_millis.load() == 50);
    // The park restored the released monitor at the same depth.
    CHECK(vm.interpreter.Monitors().IsOwner(lock, kRootLifecycleToken));
    vm.interpreter.Monitors().Exit(lock, kRootLifecycleToken);
    CHECK(vm.interpreter.Monitors().HeldCount(kRootLifecycleToken) == 0U);
}

TEST_CASE("DVM-353 synchronous worker wait retains elapsed time across VM lock polls") {
    MonitorVm vm;
    vm.UseTestClock();
    auto& monitors = vm.interpreter.Monitors();
    std::int64_t realtime = 100;
    monitors.SetRealtimeSource([&] { return realtime; });
    monitors.SetClockAdvance([&](const std::int64_t delta) { vm.clock_millis += delta; });

    {
        const VmClockDriverWaitScope wait(&monitors);
        for (int poll = 0; poll < 16; ++poll) {
            monitors.ObserveClockDriverBlocking(true);
            realtime += 2;
            monitors.ObserveClockDriverBlocking(false);
        }
        {
            const VmClockDriverWaitScope nested(&monitors);
            CHECK_FALSE(monitors.TryAdvanceClockForTimedPark(2U, 33));
            CHECK(vm.clock_millis.load() == 32);
        }
        ++realtime;
        CHECK(monitors.TryAdvanceClockForTimedPark(2U, 33));
        CHECK(vm.clock_millis.load() == 33);
    }
    realtime += 50;
    CHECK_FALSE(monitors.TryAdvanceClockForTimedPark(2U, 34));
    CHECK(vm.clock_millis.load() == 33);
}

TEST_CASE("dexvm startup sees only the blocking monitor owner's timed wait") {
    for (const auto timeout : {0, 50}) {
        MonitorVm vm;
        vm.UseTestClock();
        auto& monitors = vm.interpreter.Monitors();
        const auto gate = vm.Lock();
        const auto condition = vm.NewThreadObject();
        std::thread worker([&] {
            VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
            monitors.Enter(gate, 2);
            monitors.Enter(condition, 2);
            static_cast<void>(monitors.Wait(condition, 2, timeout));
            monitors.Exit(condition, 2);
            monitors.Exit(gate, 2);
        });
        CHECK(WaitFor([&] { return monitors.WaitingCount(condition) == 1; }));
        CHECK_FALSE(monitors.BlockingOwnerDeadlineMillis(kRootLifecycleToken));
        std::thread entrant([&] {
            VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
            monitors.Enter(gate, kRootLifecycleToken);
            monitors.Exit(gate, kRootLifecycleToken);
        });
        CHECK(WaitFor([&] {
            const auto snapshot = monitors.TrySnapshotAll();
            return snapshot && std::ranges::any_of(*snapshot, [&](const auto& m) {
                       return m.object == gate.Value() && !m.entry_waiters.empty();
                   });
        }));
        const auto deadline = monitors.BlockingOwnerDeadlineMillis(kRootLifecycleToken);
        CHECK(deadline == (timeout ? std::optional<std::int64_t>(timeout) : std::nullopt));
        monitors.Interrupt(2);
        worker.join();
        entrant.join();
        CHECK_FALSE(monitors.BlockingOwnerDeadlineMillis(kRootLifecycleToken));
    }
}

TEST_CASE("dexvm worker timed wait advances only with a blocked clock driver") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    std::atomic<int> advances{};
    vm.interpreter.Monitors().SetRealtimeSource([&] { return vm.fake_real.fetch_add(2); });
    vm.interpreter.Monitors().ObserveClockDriverBlocking(true);
    vm.interpreter.Monitors().SetClockAdvance([&](const std::int64_t delta_millis) {
        vm.clock_millis += delta_millis;
        ++advances;
    });
    vm.interpreter.Monitors().ObserveClockDriverBlocking(false);

    auto outcome = VmWaitOutcome::notified;
    std::thread waiter([&] {
        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
        vm.interpreter.Monitors().Enter(lock, 2U);
        outcome = vm.interpreter.Monitors().Wait(lock, 2U, 50);
        vm.interpreter.Monitors().Exit(lock, 2U);
    });
    const bool waiting = WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; });
    CHECK(waiting);
    if (!waiting) {
        vm.interpreter.Monitors().ObserveClockDriverBlocking(true);
        waiter.join();
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(advances.load() == 0);
    vm.interpreter.Monitors().ObserveClockDriverBlocking(true);
    waiter.join();

    CHECK(outcome == VmWaitOutcome::timed_out);
    CHECK(advances.load() > 1);
    CHECK(vm.clock_millis.load() == 50);
}

TEST_CASE("DVM-103 GC notification wakes a guest waiter without owning its monitor") {
    MonitorVm vm;
    vm.UseTestClock();
    const auto lock = vm.Lock();
    const auto waiter = vm.Make("LWaitTimedRunner;");
    vm.threads.Start(waiter, "gc-waiter", vm.threads.AllocateThreadId());
    REQUIRE(WaitFor([&] { return vm.interpreter.Monitors().WaitingCount(lock) == 1U; }));
    {
        VmExecutionLockScope execution(vm.interpreter.ExecutionLock());
        vm.interpreter.Monitors().NotifyForGc(lock);
    }
    const bool woke = WaitFor([&] { return !vm.threads.IsAlive(waiter); });
    if (!woke) vm.clock_millis.store(50);
    vm.threads.Join(waiter);
    CHECK(woke);
    CHECK_FALSE(vm.threads.TakeFailure().has_value());
    CHECK(vm.interpreter.Monitors().WaitingCount(lock) == 0U);
}

TEST_CASE("DVM-234 lifecycle deadline ends indefinite monitor wait without a fake notification") {
    MonitorVm fixture(true);
    auto& vm = fixture.interpreter;
    const auto object = fixture.Lock();
    const VmExecutionLockScope execution(vm.ExecutionLock());
    vm.Monitors().Enter(object, 1);
    vm.Monitors().Enter(object, 1);
    const auto deadline = ogplay::hal::Clock::SteadyTimestampNs() + 20'000'000;
    CHECK_THROWS_WITH_AS(
        vm.RunWithExecutionDeadline(deadline, [&] { static_cast<void>(vm.Monitors().Wait(object, 1, 0)); }),
        doctest::Contains("lifecycle execution wall-time budget exhausted"), DexVmError);
    CHECK(vm.Monitors().WaitingCount(object) == 0);
    CHECK_FALSE(vm.Monitors().IsOwner(object, 1));
    CHECK_FALSE(vm.HasExecutionDeadline());
    vm.Monitors().Enter(object, 1);
    vm.Monitors().Exit(object, 1);
}

TEST_CASE("DVM-234 lifecycle deadline bounds sleep without advancing the guest clock") {
    MonitorVm fixture(true);
    fixture.UseTestClock();
    const VmExecutionLockScope execution(fixture.interpreter.ExecutionLock());
    CHECK_THROWS_WITH_AS(
        fixture.interpreter.RunWithExecutionDeadline(ogplay::hal::Clock::SteadyTimestampNs() + 20'000'000,
                                                     [&] { fixture.threads.Sleep(10000); }),
        doctest::Contains("lifecycle execution wall-time budget exhausted"), DexVmError);
    CHECK(fixture.clock_millis.load() == 0);
    CHECK_FALSE(fixture.interpreter.HasExecutionDeadline());
}

TEST_CASE("DVM-234 pacer shutdown preserves actual driver blocking facts") {
    MonitorVm fixture(true);
    DexVmAndroidContext context;
    auto& lock = fixture.interpreter.ExecutionLock();
    AttachEglSwapPacer(context, lock);
    ShutdownEglSwapPacer(context);
    {
        const VmExecutionLockScope execution(lock);
        const auto depth = lock.ReleaseForBlocking();
        const auto parked = TryEglSwapPacerSnapshot(context);
        CHECK(parked->shutdown);
        CHECK(parked->driver_blocked);
        CHECK_FALSE(parked->surface_retired);
        lock.ReacquireAfterBlocking(depth);
        CHECK_FALSE(TryEglSwapPacerSnapshot(context)->driver_blocked);
    }
    DetachEglSwapPacer(context, lock);
}

TEST_CASE("host lock scope defers VM handoff until the next unguarded yield") {
    VmExecutionLock lock;
    std::latch starting{1};
    std::latch acquired{1};
    std::jthread waiter;
    {
        const VmExecutionLockScope execution(lock);
        waiter = std::jthread([&] {
            starting.count_down();
            const VmExecutionLockScope waiting_execution(lock);
            acquired.count_down();
        });
        starting.wait();
        const auto deadline = ogplay::hal::Clock::SteadyTimestampNs() + 5'000'000'000;
        while (!lock.HasWaiters() && ogplay::hal::Clock::SteadyTimestampNs() < deadline)
            std::this_thread::yield();
        CHECK(lock.HasWaiters());
        {
            const VmYieldForbiddenScope outer("outer host lock");
            {
                const VmYieldForbiddenScope inner;
                lock.YieldToWaiter();
                CHECK_FALSE(acquired.try_wait());
            }
            lock.YieldToWaiter();
            CHECK_FALSE(acquired.try_wait());
        }
        CHECK_FALSE(acquired.try_wait());
        lock.YieldToWaiter();
        CHECK(acquired.try_wait());
        CHECK(lock.HeldByCurrentThread());
    }
}

TEST_CASE("host lock scope rejects VM release for blocking and reports the held lock") {
    VmExecutionLock lock;
    const VmExecutionLockScope execution(lock);
    const auto check_release = [&](const char* lock_name) {
        try {
            const auto depth = lock.ReleaseForBlocking();
            lock.ReacquireAfterBlocking(depth);
            FAIL_CHECK("ReleaseForBlocking succeeded while holding a host lock");
        } catch (const DexVmError& error) {
            CHECK(error.Reason() == DexVmErrorReason::internal_invariant);
            CHECK(std::string_view(error.what()).find(lock_name) != std::string_view::npos);
        }
        CHECK(lock.HeldByCurrentThread());
    };
    {
        const VmYieldForbiddenScope outer("AssetManager resource lock");
        {
            const VmYieldForbiddenScope inner("nested host lock");
            check_release("nested host lock");
        }
        check_release("AssetManager resource lock");
    }
    const auto depth = lock.ReleaseForBlocking();
    lock.ReacquireAfterBlocking(depth);
    CHECK(depth == 1U);
}

TEST_CASE("DVM-353 concurrent timed parks converge on elapsed real time and stop catching up on resume") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        MonitorVm f(false, backend);
        f.UseTestClock();
        std::atomic<std::int64_t> real{};
        ogplay::hal::RealtimeClock clock(
            1000, [&] { return ogplay::hal::RealtimeClock::TimePoint{} + std::chrono::milliseconds(real.load()); });
        auto& monitors = f.interpreter.Monitors();
        monitors.SetRealtimeSource([&] { return static_cast<std::int64_t>(clock.Ticks()); });
        monitors.SetClockAdvance([&](std::int64_t delta) { f.clock_millis += delta; });
        monitors.ObserveClockDriverBlocking(true);
        real = 3000;
        std::thread worker([&] { CHECK_FALSE(monitors.TryAdvanceClockForTimedPark(2, 10000)); });
        CHECK_FALSE(monitors.TryAdvanceClockForTimedPark(1, 10000));
        worker.join();
        CHECK(f.clock_millis == 3000);
        real = 10000;
        CHECK(monitors.TryAdvanceClockForTimedPark(2, 10000));
        CHECK(f.clock_millis == 10000);
        monitors.ObserveClockDriverBlocking(false);
        real = 20000;
        CHECK_FALSE(monitors.TryAdvanceClockForTimedPark(1, 30000));
        CHECK(f.clock_millis == 10000);
    }
}

TEST_CASE("Java Thread sleep excludes timed-park Clock advancement from CPU time") {
    MonitorVm vm;
    vm.UseTestClock();
    vm.threads.SetRootThreadObject(vm.NewThreadObject());
    auto account = std::make_shared<ogplay::base::CpuTimeAccount>();
    account->SetClock([&] { return static_cast<std::uint64_t>(vm.clock_millis.load()) * 1'000'000; });
    vm.interpreter.SetCpuTimeProvider([account](auto) { return account; });
    // The unified Clock's existing timed-park source advances while parked.
    vm.interpreter.Monitors().SetClockAdvance([&](std::int64_t delta) { vm.clock_millis += delta; });
    vm.interpreter.Monitors().SetRealtimeSource([&] { return vm.fake_real.load(); });
    std::uint64_t result{};
    std::thread worker([&] {
        vm.interpreter.RunInExecutionContext(vm.interpreter.ExecutionContext(1), [&] {
            vm.clock_millis += 5;
            vm.threads.Sleep(100);
            vm.clock_millis += 7;
            result = account->Sample().run_ns;
        });
    });
    const bool sleeping = WaitFor([&] {
        return std::ranges::any_of(vm.threads.Snapshot(),
                                   [](const auto& state) { return state.wait_state == VmThreadWaitState::sleeping; });
    });
    CHECK(sleeping);
    if (!sleeping) vm.threads.RequestShutdown();
    // Sleep's host wait is bounded; timed-park catch-up is performed on the
    // guest thread, with the same Clock source used for the CPU account.
    vm.interpreter.Monitors().ObserveClockDriverBlocking(true);
    vm.fake_real = 100;
    worker.join();
    CHECK(result == 12'000'000);
}

TEST_CASE("GPU present surface retirement completes while the GL thread waits for the VM lock") {
    using namespace ogplay;
    runtime::dexvm::VmExecutionLock vm;
    auto window = std::make_shared<hal::NativeWindow>();
    window->Request();
    window->Publish(reinterpret_cast<void*>(std::uintptr_t{1}), 1);
    vm.Acquire();
    std::promise<void> attached;
    auto gl = std::async(std::launch::async, [&] {
        const auto target = window->Attach();
        bool live = true;
        hal::SetThreadWindowMaintenance([&](bool park) {
            if (live && (park || !window->Current(target))) {
                live = false;
                window->Detach();
            }
        });
        attached.set_value();
        vm.Acquire();
        hal::SetThreadWindowMaintenance({});
        vm.Release();
    });
    attached.get_future().wait();
    auto java = std::async(std::launch::async, [&] { window->Invalidate(); });
    const bool retired_before_unlock = java.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    vm.Release();
    gl.get();
    java.get();
    CHECK(retired_before_unlock);
}
