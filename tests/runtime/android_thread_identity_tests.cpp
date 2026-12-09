#include "native_library_fixture.h"

#include <array>
#include <cstdint>
#include <string>

#include <doctest/doctest.h>

#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "runtime/integration/dexvm_android/shared.h"

namespace {

namespace dx = ogplay::runtime::dexvm;

struct PriorityCalls final {
    dx::Interpreter& vm;
    dx::DexClassId process;

    explicit PriorityCalls(dx::Interpreter& interpreter)
        : vm(interpreter), process(interpreter.Linker().ResolveDescriptor("Landroid/os/Process;")) {}

    dx::VmCallOutcome Call(const char* name, const char* descriptor, const std::vector<dx::VmValue>& arguments) {
        const auto method = vm.Linker().FindDirectMethod(process, name, descriptor);
        REQUIRE(method.has_value());
        return vm.Call(*method, arguments);
    }

    std::int32_t MyTid() { return Call("myTid", "()I", {}).value.AsInt(); }

    dx::VmCallOutcome Get(const std::int32_t tid) { return Call("getThreadPriority", "(I)I", {dx::VmValue::Int(tid)}); }

    dx::VmCallOutcome Set(const std::int32_t tid, const std::int32_t nice) {
        return Call("setThreadPriority", "(II)V", {dx::VmValue::Int(tid), dx::VmValue::Int(nice)});
    }

    dx::VmCallOutcome SetCurrent(const std::int32_t nice) {
        return Call("setThreadPriority", "(I)V", {dx::VmValue::Int(nice)});
    }

    std::string Thrown(const dx::VmCallOutcome& outcome) {
        if (!outcome.exception.IsValid()) return {};
        return vm.Linker().Class(outcome.exception_class).descriptor + ": " + outcome.exception_message;
    }
};

}  // namespace

TEST_CASE("Process thread priority reads back what the same thread set") {
    ogplay::test::native_library::OrchestratedApp fixture{"fixture.LauncherActivity", true, false};
    fixture.app->StartApplication();
    fixture.RunOnMainThread([&] {
        PriorityCalls calls(fixture.app->DexVm().Vm());
        const auto tid = calls.MyTid();
        REQUIRE(tid > 0);
        const auto initial = calls.Get(tid);
        REQUIRE(calls.Thrown(initial).empty());
        CHECK(initial.value.AsInt() == 0);  // ANDROID_PRIORITY_NORMAL

        REQUIRE(calls.Thrown(calls.Set(tid, 10)).empty());
        CHECK(calls.Get(tid).value.AsInt() == 10);
        CHECK(calls.Get(0).value.AsInt() == 10);  // TID 0 is the caller

        // Real Bionic wrappers exercise the process-owned ARM syscall dispatcher.
        auto& process = fixture.app->NativeProcess();
        const auto getpriority = process.FindLibraryExport("libc.so", "getpriority");
        const auto setpriority = process.FindLibraryExport("libc.so", "setpriority");
        REQUIRE(getpriority.has_value());
        REQUIRE(setpriority.has_value());
        ogplay::runtime::A32GuestCallFrame get{*getpriority};
        get.thread_id = static_cast<std::uint64_t>(tid);
        get.registers[0] = 0;
        get.registers[1] = static_cast<std::uint32_t>(tid);
        CHECK(static_cast<std::int32_t>(process.Invoke(get).return_value) == 10);
        ogplay::runtime::A32GuestCallFrame set{*setpriority};
        set.thread_id = static_cast<std::uint64_t>(tid);
        set.registers[0] = 0;
        set.registers[1] = static_cast<std::uint32_t>(tid);
        set.registers[2] = 6;
        CHECK(process.Invoke(set).return_value == 0);
        CHECK(calls.Get(tid).value.AsInt() == 6);

        // setpriority clamps out-of-range nice values instead of failing.
        REQUIRE(calls.Thrown(calls.SetCurrent(-50)).empty());
        CHECK(calls.Get(tid).value.AsInt() == -20);
        REQUIRE(calls.Thrown(calls.SetCurrent(99)).empty());
        CHECK(calls.Get(tid).value.AsInt() == 19);
        REQUIRE(calls.Thrown(calls.SetCurrent(0)).empty());

        constexpr auto kAbsent = "Ljava/lang/IllegalArgumentException;: Given thread does not exist";
        CHECK(calls.Thrown(calls.Get(0x7fff0000)) == kAbsent);
        CHECK(calls.Thrown(calls.Set(0x7fff0000, 5)) == kAbsent);
        CHECK(calls.Thrown(calls.Get(-1)) == kAbsent);
    });
}

TEST_CASE("Process thread priority follows another live thread and retires with it") {
    using ogplay::runtime::android_intrinsics::CallAndroidMethod;
    using ogplay::runtime::android_intrinsics::NewPlatformObject;
    ogplay::test::native_library::OrchestratedApp fixture{"fixture.LauncherActivity", true, false};
    fixture.app->StartApplication();
    fixture.RunOnMainThread([&] {
        auto& vm = fixture.app->DexVm().Vm();
        PriorityCalls calls(vm);
        // ROM HandlerThread.run() sets its own priority, then publishes myTid().
        const auto name = vm.NewStringUtf8("priority-worker");
        const auto name_root = vm.ProtectReferences(std::array{name});
        const auto worker = NewPlatformObject(vm, "Landroid/os/HandlerThread;", "(Ljava/lang/String;I)V",
                                              {dx::VmValue::Ref(name), dx::VmValue::Int(10)});
        const auto worker_root = vm.ProtectReferences(std::array{worker});
        static_cast<void>(CallAndroidMethod(vm, worker, "start", "()V"));
        static_cast<void>(CallAndroidMethod(vm, worker, "getLooper", "()Landroid/os/Looper;"));
        const auto tid = CallAndroidMethod(vm, worker, "getThreadId", "()I").AsInt();
        REQUIRE(tid > 0);
        CHECK(tid != calls.MyTid());
        CHECK(calls.Get(tid).value.AsInt() == 10);
        CHECK(calls.Get(0).value.AsInt() == 0);  // the caller keeps its own value

        REQUIRE(calls.Thrown(calls.Set(tid, 4)).empty());
        CHECK(calls.Get(tid).value.AsInt() == 4);

        static_cast<void>(CallAndroidMethod(vm, worker, "quit", "()Z"));
        static_cast<void>(CallAndroidMethod(vm, worker, "join", "()V"));
        CHECK(calls.Thrown(calls.Get(tid)) == "Ljava/lang/IllegalArgumentException;: Given thread does not exist");
    });
}

TEST_CASE("Java thread identity needs no native context and survives into one") {
    ogplay::test::native_library::OrchestratedApp fixture{"fixture.LauncherActivity", true, false};
    fixture.app->StartApplication();
    auto& process = fixture.app->NativeProcess();
    auto& bridge = fixture.app->DexVm();
    auto& context = *fixture.context;
    REQUIRE(context.thread_id_for_context);
    REQUIRE(context.native_thread_for_context);
    fixture.RunOnMainThread([&] {
        auto& vm = bridge.Vm();
        const auto worker = vm.CreateExecutionContext();
        bridge.AttachThread(2U, worker.Token());
        const auto attached = process.AttachedJniThreadCount();

        // gettid/myTid only names the thread: no CPU, TLS, stack or JNI attachment.
        const auto tid = context.thread_id_for_context(worker.Token());
        CHECK(tid >= ogplay::runtime::kDexVmThreadIdBegin);
        CHECK(tid < ogplay::runtime::kDexVmThreadIdEnd);
        CHECK(context.thread_id_for_context(worker.Token()) == tid);
        CHECK(process.AttachedJniThreadCount() == attached);
        CHECK(context.thread_nice(vm.CurrentContextToken(), static_cast<std::int32_t>(tid)) == 0);
        CHECK(context.set_thread_nice(vm.CurrentContextToken(), static_cast<std::int32_t>(tid), 7));
        CHECK(context.thread_nice(vm.CurrentContextToken(), static_cast<std::int32_t>(tid)) == 7);

        // The first native operation keeps the TID the thread already reported.
        CHECK(context.native_thread_for_context(worker.Token()) == tid);
        CHECK(process.AttachedJniThreadCount() == attached + 1U);
        CHECK(process.IsGuestThreadLive(tid));
        CHECK(context.thread_nice(vm.CurrentContextToken(), static_cast<std::int32_t>(tid)) == 7);

        bridge.DetachThread(2U, worker.Token());
        CHECK(process.AttachedJniThreadCount() == attached);
        CHECK_FALSE(process.IsGuestThreadLive(tid));
        CHECK_FALSE(context.thread_nice(vm.CurrentContextToken(), static_cast<std::int32_t>(tid)).has_value());
        CHECK_THROWS(static_cast<void>(context.thread_id_for_context(worker.Token())));
        vm.DiscardExecutionContext(worker);
    });
}
