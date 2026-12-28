#include <doctest/doctest.h>
#include <algorithm>
#include <future>
#include <thread>
#include "ogplay/runtime/dexvm/vm_monitors.h"

#include "android_value_fixture.h"
#include "runtime/integration/dexvm_android/rom_activity.h"
#include "runtime/integration/dexvm_android/rom_window.h"

using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;
using namespace ogplay::runtime::android_intrinsics;
using namespace ogplay::test::android_value;
using V = VmValue;

namespace {
const auto null = V::Ref(VmObjectRef{});
constexpr auto start_signature =
    "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;)I";

struct Trace {
    std::function<void(std::string_view)> on_schedule;
    std::vector<std::string> calls;
    // RESPONSE_CODE extra of each delivered result's data; -1 when it carries no data.
    std::vector<VmObjectRef> result_tokens;
    std::vector<int> result_response_codes;
    std::vector<std::optional<std::string>> result_whos;
    std::vector<int> result_codes, result_requests;
    std::vector<bool> result_has_data;
    std::vector<std::pair<VmObjectRef, bool>> stops, window_visibility;
};

IntrinsicClassDecl ThreadProbe(const std::shared_ptr<Trace>& trace) {
    auto b = IntrinsicClassBuilder::Class("Lprobe/AppThread;", "Landroid/app/ApplicationThreadNative;");
    b.Constructor("()V", [](IntrinsicContext&) { return V::Void(); });
    for (
        const auto& [name, sig] : std::array{
            std::pair{
                "scheduleLaunchActivity",
                "(Landroid/content/Intent;Landroid/os/IBinder;ILandroid/content/pm/ActivityInfo;Landroid/content/res/Configuration;Landroid/content/res/CompatibilityInfo;ILandroid/os/Bundle;Ljava/util/List;Ljava/util/List;ZZLjava/lang/String;Landroid/os/ParcelFileDescriptor;Z)V"},
            std::pair{"schedulePauseActivity", "(Landroid/os/IBinder;ZZI)V"},
            std::pair{"scheduleStopActivity", "(Landroid/os/IBinder;ZI)V"},
            std::pair{"scheduleWindowVisibility", "(Landroid/os/IBinder;Z)V"},
            std::pair{"scheduleResumeActivity", "(Landroid/os/IBinder;IZ)V"},
            std::pair{"scheduleDestroyActivity", "(Landroid/os/IBinder;ZI)V"},
            std::pair{"scheduleNewIntent", "(Ljava/util/List;Landroid/os/IBinder;)V"},
            std::pair{"scheduleSendResult", "(Landroid/os/IBinder;Ljava/util/List;)V"}})
        b.VirtualMethod(name, sig, [trace, name](IntrinsicContext& c) {
            if (std::string_view(name) == "scheduleStopActivity")
                trace->stops.emplace_back(c.arguments[0].ref, c.arguments[1].AsInt() != 0);
            if (std::string_view(name) == "scheduleWindowVisibility")
                trace->window_visibility.emplace_back(c.arguments[0].ref, c.arguments[1].AsInt() != 0);
            if (std::string_view(name) == "scheduleLaunchActivity") CHECK(c.arguments[5].ref.IsValid());
            if (std::string_view(name) == "scheduleSendResult") {
                trace->result_tokens.push_back(c.arguments[0].ref);
                using ogplay::runtime::android_intrinsics::CallAndroidMethod;
                const auto info =
                    CallAndroidMethod(c.vm, c.arguments[1].ref, "get", "(I)Ljava/lang/Object;", {V::Int(0)}).ref;
                const auto who = VmObjectRef{WindowField(c.vm, info, "mResultWho", "Ljava/lang/String;").bits};
                trace->result_whos.push_back(who.IsValid() ? std::optional{c.vm.StringUtf8(who)} : std::nullopt);
                trace->result_codes.push_back(static_cast<int>(WindowField(c.vm, info, "mResultCode", "I").bits));
                trace->result_requests.push_back(static_cast<int>(WindowField(c.vm, info, "mRequestCode", "I").bits));
                const auto field = c.vm.Linker().FindFieldRecursive(c.vm.Model().ObjectClass(info), "mData",
                                                                    "Landroid/content/Intent;");
                REQUIRE(field);
                const auto data = VmObjectRef{c.vm.Model().InstanceSlots(info)[c.vm.Linker().Field(*field).slot].bits};
                trace->result_has_data.push_back(data.IsValid());
                trace->result_response_codes.push_back(
                    data.IsValid() ? CallAndroidMethod(c.vm, data, "getIntExtra", "(Ljava/lang/String;I)I",
                                                       {V::Ref(c.vm.NewStringUtf8("RESPONSE_CODE")), V::Int(-1)})
                                         .AsInt()
                                   : -1);
            }
            trace->calls.emplace_back(name);
            if (trace->on_schedule) trace->on_schedule(name);
            return V::Void();
        });
    return std::move(b).Build();
}

IntrinsicClassDecl FocusProbe(const std::shared_ptr<Trace>& trace) {
    auto b = IntrinsicClassBuilder::Class("Lprobe/FocusWindow;", "Landroid/view/IWindow$Stub;");
    b.Constructor("()V", [](IntrinsicContext&) { return V::Void(); });
    b.VirtualMethod("windowFocusChanged", "(ZZ)V", [trace](IntrinsicContext& c) {
        trace->calls.emplace_back(c.arguments[0].AsInt() ? "focusGained" : "focusLost");
        return V::Void();
    });
    return std::move(b).Build();
}

struct Fixture {
    std::shared_ptr<Trace> trace = std::make_shared<Trace>();
    AndroidValueVm f{InterpreterBackend::threaded, {ThreadProbe(trace), FocusProbe(trace)}, false, nullptr};
    VmObjectRef am{}, thread{};

    Fixture() {
        f.context->activity_inventory_known = true;
        for (int mode = 0; mode < 4; ++mode) {
            ogplay::loader::AndroidManifestActivityComponent c;
            c.name = "probe.Activity" + std::to_string(mode);
            c.launch_mode = static_cast<unsigned>(mode);
            // Match the fixture display; orientation dispatch has APK coverage.
            c.screen_orientation = 0;
            f.context->activity_components.push_back(std::move(c));
        }
        // Original API19 framework themes, resolved through ROM Resources/Theme.
        f.context->activity_components.push_back({.name = "probe.Activity4", .theme = 0x01030010U});
        f.context->activity_components.push_back({.name = "probe.Activity5", .theme = 0x0103000bU});
        am = f.Static("Landroid/os/ServiceManager;", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;",
                      {V::Ref(f.vm.NewStringUtf8("activity"))})
                 .ref;
        thread = f.New("Lprobe/AppThread;");
        SetRomApplicationThread(f.context, thread);
    }

    void Start(int mode = 0, int request = -1, std::optional<std::string> who = std::nullopt,
               VmObjectRef options = VmObjectRef{}, int flags = 0) {
        auto intent = f.New("Landroid/content/Intent;");
        const auto root = f.vm.ProtectReferences(std::array{intent});
        auto component = f.New("Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                               {V::Ref(f.vm.NewStringUtf8(f.context->package_name)),
                                V::Ref(f.vm.NewStringUtf8("probe.Activity" + std::to_string(mode)))});
        f.On(intent, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;", {V::Ref(component)});
        if (flags) f.On(intent, "addFlags", "(I)Landroid/content/Intent;", {V::Int(flags)});
        const auto caller =
            f.context->rom_activities->stack.empty() ? VmObjectRef{} : f.context->rom_activities->stack.back().token;
        f.On(am, "startActivity", start_signature,
             {V::Ref(thread), V::Ref(f.vm.NewStringUtf8(f.context->package_name)), V::Ref(intent), null, V::Ref(caller),
              who ? V::Ref(f.vm.NewStringUtf8(*who)) : null, V::Int(request), V::Int(0), null, null, V::Ref(options)});
    }

    VmObjectRef Top() { return f.context->rom_activities->stack.back().token; }

    void AdvanceAndDispatch(int millis) {
        AdvanceAndroidClock(*f.context, millis * 1'000'000LL);
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context).has_value());
    }

    void AwaitExternalResult() {
        const auto count = trace->result_requests.size();
        AdvanceAndDispatch(999);
        CHECK(trace->result_requests.size() == count);
        AdvanceAndDispatch(1);
        REQUIRE(f.context->rom_activities->external_cover);
        Paused(Top());
        AdvanceAndDispatch(499);
        CHECK(trace->result_requests.size() == count);
        AdvanceAndDispatch(1);
        REQUIRE(trace->result_requests.size() == count + 1);
        CHECK_FALSE(f.context->rom_activities->external_cover);
        Resumed();
    }

    WindowId AddFocusedWindow(VmObjectRef token) {
        const auto binder = f.New("Lprobe/FocusWindow;");
        const auto root = f.vm.ProtectReferences(std::array{binder});
        auto& windows = RomWindows(f.context);
        const auto id = windows.system.Add({.application_token = token.Value()}, true);
        windows.clients.emplace(binder.Value(), RomWindowState::Client{.window = id, .binder = binder});
        return id;
    }

    void Stopped(VmObjectRef token) {
        f.On(am, "activityStopped",
             "(Landroid/os/IBinder;Landroid/os/Bundle;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V",
             {V::Ref(token), null, null, null});
    }

    void Resumed() { f.On(am, "activityResumed", "(Landroid/os/IBinder;)V", {V::Ref(Top())}); }

    void Paused(VmObjectRef token) { f.On(am, "activityPaused", "(Landroid/os/IBinder;)V", {V::Ref(token)}); }
};
}  // namespace

TEST_CASE("P3 AMS finish rechecks its token after reentrant stop scheduling") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    x.Start();
    x.Paused(caller);
    const auto child = x.Top();
    auto& stack = x.f.context->rom_activities->stack;
    const auto capacity = stack.capacity();
    x.trace->calls.clear();
    bool remove = false;
    SUBCASE("launch grows the stack") {}
    SUBCASE("destroy removes the finishing Activity") {
        remove = true;
    }
    x.trace->on_schedule = [&](std::string_view name) {
        if (name != "scheduleStopActivity") return;
        if (remove) {
            x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(caller)});
        } else {
            x.Resumed();
            x.Start();
            x.Paused(child);
        }
    };
    CHECK(x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
                 {V::Ref(caller), V::Int(0), null})
              .AsInt() == 1);
    CHECK(x.trace->stops == std::vector<std::pair<VmObjectRef, bool>>{{caller, false}});
    if (remove) {
        REQUIRE(stack.size() == 1);
        CHECK(x.Top() == child);
        CHECK(x.trace->calls == std::vector<std::string>{"scheduleStopActivity"});
    } else {
        REQUIRE(stack.size() == 3);
        CHECK(stack.capacity() > capacity);
        CHECK(stack[0].token == caller);
        CHECK(stack[0].finishing);
        CHECK(stack[0].destroying);
        CHECK(stack[1].token == child);
        CHECK(stack[1].paused);
        CHECK_FALSE(stack[1].visible);
        CHECK(x.trace->calls == std::vector<std::string>{"scheduleStopActivity", "schedulePauseActivity",
                                                         "scheduleLaunchActivity", "scheduleDestroyActivity"});
    }
    CHECK(stack.back().launching);
    CHECK(stack.back().visible);
    CHECK_FALSE(stack.back().finishing);
}

TEST_CASE("P3 AMS concurrent service entry parks until finish releases the monitor") {
    using namespace std::chrono_literals;
    Fixture x;
    x.Start();
    x.Resumed();
    auto& vm = x.f.vm;
    const auto worker = vm.CreateExecutionContext();
    const auto cls = x.f.model.ObjectClass(x.am);
    const auto index = x.f.linker.FindVtableIndex(cls, "willActivityBeVisible", "(Landroid/os/IBinder;)Z");
    REQUIRE(index);
    const auto method = x.f.linker.Class(cls).vtable[*index];
    const std::array args{V::Ref(x.am), V::Ref(x.Top())};
    std::future<VmCallOutcome> result;
    x.trace->on_schedule = [&](std::string_view name) {
        if (name != "schedulePauseActivity") return;
        const auto monitor = x.f.context->rom_activities->monitor;
        const auto owner = vm.CurrentContextToken();
        result = std::async(std::launch::async, [&] { return vm.Call(worker, method, args); });
        const auto depth = vm.ExecutionLock().ReleaseForBlocking();
        bool parked = false;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!parked && std::chrono::steady_clock::now() < deadline &&
               result.wait_for(0s) != std::future_status::ready) {
            if (const auto snapshot = vm.Monitors().TrySnapshotAll())
                parked = std::ranges::any_of(*snapshot, [&](const auto& m) {
                    return m.object == monitor.Value() && m.owner == owner &&
                           m.entry_waiters == std::vector{worker.Token()};
                });
            std::this_thread::yield();
        }
        vm.ExecutionLock().ReacquireAfterBlocking(depth);
        CHECK(parked);
    };
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(x.Top()), V::Int(0), null});
    REQUIRE(result.valid());
    REQUIRE(result.wait_for(5s) == std::future_status::ready);
    const auto outcome = result.get();
    CHECK_FALSE(outcome.exception.IsValid());
    CHECK(outcome.value.AsInt() == 0);
    vm.DiscardExecutionContext(worker);
}

TEST_CASE("P3 AMS launch for-result finish and return use IApplicationThread scheduling") {
    Fixture x;
    x.Start();
    REQUIRE(x.trace->calls == std::vector<std::string>{"scheduleLaunchActivity"});
    x.Resumed();
    const auto caller = x.Top();
    std::optional<std::string> who;
    SUBCASE("Activity result has no identity") {}
    SUBCASE("Fragment result preserves its identity") {
        who = "android:fragment:0";
    }
    SUBCASE("Empty identity remains distinct from null") {
        who = "";
    }
    x.Start(0, 7, who);
    CHECK(x.trace->calls.back() == "schedulePauseActivity");
    x.Paused(caller);
    CHECK(x.trace->calls.back() == "scheduleLaunchActivity");
    const auto child = x.Top();
    CHECK(child != caller);
    x.Resumed();
    CHECK_FALSE(x.f.context->rom_activities->stack.front().visible);
    REQUIRE_FALSE(x.trace->stops.empty());
    CHECK(x.trace->stops.front() == std::pair{caller, false});
    CHECK(x.f.On(x.am, "getTaskForActivity", "(Landroid/os/IBinder;Z)I", {V::Ref(caller), V::Int(1)}).AsInt() == 1);
    const auto tasks =
        x.f.On(x.am, "getTasks", "(IILandroid/app/IThumbnailReceiver;)Ljava/util/List;", {V::Int(10), V::Int(0), null})
            .ref;
    REQUIRE(x.f.On(tasks, "size", "()I").AsInt() == 1);
    const auto task = x.f.On(tasks, "get", "(I)Ljava/lang/Object;", {V::Int(0)}).ref;
    CHECK(WindowField(x.f.vm, task, "numActivities", "I").bits == 2);
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(child), V::Int(-1), null});
    x.Paused(child);
    REQUIRE(x.trace->calls.size() >= 3);
    CHECK(x.trace->calls[x.trace->calls.size() - 2] == "scheduleSendResult");
    CHECK(x.trace->calls.back() == "scheduleDestroyActivity");
    REQUIRE(x.trace->result_whos.size() == 1);
    CHECK(x.trace->result_whos.back() == who);
    CHECK(x.trace->result_requests.back() == 7);
    CHECK(x.trace->result_codes.back() == -1);
    x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(child)});
    CHECK(x.Top() == caller);
    CHECK(x.trace->calls.back() == "scheduleResumeActivity");
}

TEST_CASE("P3 AMS new task launches cancel results before pausing the caller") {
    Fixture x;
    int source = 0, target = 0, flags = 0;
    SUBCASE("singleTask target") {
        target = 2;
    }
    SUBCASE("singleInstance target") {
        target = 3;
    }
    SUBCASE("singleInstance caller") {
        source = 3;
    }
    SUBCASE("standard target with NEW_TASK") {
        flags = 0x10000000;
    }
    x.Start(source);
    x.Resumed();
    const auto caller = x.Top();
    auto& trace = *x.trace;
    trace.calls.clear();
    x.Start(target, 7, "android:fragment:0", VmObjectRef{}, flags);
    REQUIRE(trace.calls == std::vector<std::string>{"scheduleSendResult", "schedulePauseActivity"});
    CHECK(trace.result_tokens == std::vector<VmObjectRef>{caller});
    CHECK(trace.result_requests == std::vector<int>{7});
    CHECK(trace.result_whos == std::vector<std::optional<std::string>>{"android:fragment:0"});
    CHECK(trace.result_codes == std::vector<int>{0});
    CHECK(trace.result_has_data == std::vector<bool>{false});
    x.Paused(caller);
    REQUIRE(std::ranges::count(trace.calls, "scheduleLaunchActivity") == 1);
    const auto child = x.Top();
    REQUIRE(child != caller);
    x.Resumed();
    if (target == 2) {
        x.Start(2, 8);
        x.Paused(child);
        CHECK(x.Top() == child);
        CHECK(trace.result_tokens == std::vector<VmObjectRef>{caller, child});
        CHECK(trace.result_requests == std::vector<int>{7, 8});
        CHECK(trace.result_codes == std::vector<int>{0, 0});
        CHECK(std::ranges::count(trace.calls, "scheduleNewIntent") == 1);
        x.Resumed();
    }
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(child), V::Int(-1), null});
    x.Paused(child);
    x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(child)});
    CHECK(x.Top() == caller);
    CHECK(trace.result_tokens.size() == (target == 2 ? 2U : 1U));
    CHECK(std::ranges::none_of(x.f.ledger.Unimplemented(),
                               [](const auto& hit) { return hit.id == "dexvm.activity_result"; }));
}

TEST_CASE("P3 AMS singleTop for result creates a new instance above the matching top") {
    Fixture x;
    x.Start(1);
    x.Resumed();
    const auto caller = x.Top();
    x.Start(1, 7, "android:fragment:0");
    x.Paused(caller);
    const auto child = x.Top();
    REQUIRE(child != caller);
    CHECK(std::ranges::count(x.trace->calls, "scheduleNewIntent") == 0);
    x.Resumed();
    CHECK(x.trace->result_tokens.empty());
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(child), V::Int(-1), null});
    x.Paused(child);
    CHECK(x.trace->result_tokens == std::vector<VmObjectRef>{caller});
    CHECK(x.trace->result_requests == std::vector<int>{7});
    CHECK(x.trace->result_whos == std::vector<std::optional<std::string>>{"android:fragment:0"});
    CHECK(x.trace->result_codes == std::vector<int>{-1});
}

TEST_CASE("P3 AMS willActivityBeVisible is false below a queued or live start") {
    Fixture x;
    x.Start();
    const auto caller = x.Top();
    const auto visible = [&] {
        return x.f.On(x.am, "willActivityBeVisible", "(Landroid/os/IBinder;)Z", {V::Ref(caller)}).AsInt();
    };
    CHECK(visible() == 1);
    // onResume starts a child for a result before activityResumed reaches the AMS.
    x.Start(0, 7);
    CHECK(visible() == 0);
    x.Resumed();
    x.Paused(caller);
    const auto child = x.Top();
    REQUIRE(child != caller);
    CHECK(visible() == 0);
    x.Resumed();
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(child), V::Int(-1), null});
    CHECK(visible() == 1);
}

TEST_CASE("P3 AMS suspend and resume preserve the Activity until it finishes") {
    Fixture x;
    x.Start();
    x.Resumed();
    auto token = x.Top();
    x.trace->calls.clear();
    RequestRomActivitySuspend(x.f.vm, x.f.context, true);
    REQUIRE(x.trace->calls == std::vector<std::string>{"schedulePauseActivity"});
    x.Paused(token);
    CHECK(x.trace->calls == std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity"});
    RequestRomActivitySuspend(x.f.vm, x.f.context, false);
    CHECK(x.trace->calls.back() == "scheduleResumeActivity");
    x.Resumed();
    x.trace->calls.clear();
    CHECK(x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
                 {V::Ref(token), V::Int(0), null})
              .AsInt() == 1);
    x.Paused(token);
    CHECK(x.trace->calls ==
          std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity", "scheduleDestroyActivity"});
    CHECK(x.f.On(x.am, "getTaskForActivity", "(Landroid/os/IBinder;Z)I", {V::Ref(token), V::Int(1)}).AsInt() == -1);
    x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(token)});
    CHECK(x.f.context->rom_activities->exit_requested);
}

TEST_CASE("P3 AMS launch modes retain tokens and isolated tasks") {
    Fixture x;
    x.Start(1);
    x.Resumed();
    auto one = x.Top();
    x.Start(1);
    x.Paused(one);
    CHECK(x.Top() == one);
    CHECK(std::ranges::find(x.trace->calls, "scheduleNewIntent") != x.trace->calls.end());
    x.Resumed();
    x.Start(2);
    x.Paused(one);
    auto task = x.Top();
    x.Resumed();
    x.Start(0);
    x.Paused(task);
    auto ordinary = x.Top();
    CHECK(ordinary != task);
    x.Resumed();
    x.Start(2);
    x.Paused(ordinary);
    CHECK(x.Top() == task);
    x.Resumed();
    x.Start(3);
    x.Paused(task);
    auto isolated = x.Top();
    x.Resumed();
    CHECK(x.f.On(x.am, "getTaskForActivity", "(Landroid/os/IBinder;Z)I", {V::Ref(isolated), V::Int(0)}).AsInt() != 1);
    CHECK(x.f.On(x.am, "getRequestedOrientation", "(Landroid/os/IBinder;)I", {V::Ref(isolated)}).AsInt() == 0);
}

TEST_CASE("P3 AMS singleTop reuses the Activity below a finishing caller") {
    Fixture x;
    x.Start(1);
    x.Resumed();
    const auto game = x.Top();
    x.Start(0);
    x.Paused(game);
    const auto video = x.Top();
    REQUIRE(video != game);
    x.Resumed();
    x.trace->calls.clear();
    // finish() then startActivity() before the pause completes.
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(video), V::Int(0), null});
    x.Start(1);
    x.Paused(video);
    const auto& stack = x.f.context->rom_activities->stack;
    CHECK(std::ranges::find(x.trace->calls, "scheduleLaunchActivity") == x.trace->calls.end());
    const auto intent = std::ranges::find(x.trace->calls, "scheduleNewIntent");
    REQUIRE(intent != x.trace->calls.end());
    CHECK(std::find(intent, x.trace->calls.end(), "scheduleResumeActivity") != x.trace->calls.end());
    CHECK(x.Top() == game);
    CHECK(stack.size() == 2);
    x.Resumed();
    x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(video)});
    CHECK(stack.size() == 1);
    CHECK(x.Top() == game);
    CHECK_FALSE(x.f.context->exit_requested.load());
}

TEST_CASE("P3 AMS suspend and shutdown schedule pause before focus loss and wait for pause confirmation") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto token = x.Top();
    x.AddFocusedWindow(token);
    x.trace->calls.clear();
    SUBCASE("Suspend") {
        RequestRomActivitySuspend(x.f.vm, x.f.context, true);
    }
    SUBCASE("Host shutdown") {
        QueueAndroidActivityRequest(*x.f.context, {DexVmAndroidContext::HostActivityRequest::Kind::shutdown, {}, {}});
        PumpAndroidHostRequests(x.f.vm, x.f.context);
    }
    CHECK(x.trace->calls == std::vector<std::string>{"schedulePauseActivity", "focusLost"});
    x.Paused(token);
    CHECK(x.trace->calls == std::vector<std::string>{"schedulePauseActivity", "focusLost", "scheduleStopActivity"});
}

TEST_CASE("P3 AMS host shutdown waits for stop confirmation and keeps the Activity") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto token = x.Top();
    x.trace->calls.clear();
    QueueAndroidActivityRequest(*x.f.context, {DexVmAndroidContext::HostActivityRequest::Kind::shutdown, {}, {}});
    PumpAndroidHostRequests(x.f.vm, x.f.context);
    CHECK_FALSE(x.f.context->activities_stopped_for_shutdown);
    x.Paused(token);
    PumpAndroidHostRequests(x.f.vm, x.f.context);
    CHECK_FALSE(x.f.context->activities_stopped_for_shutdown);
    x.f.On(x.am, "activityStopped",
           "(Landroid/os/IBinder;Landroid/os/Bundle;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V",
           {V::Ref(token), null, null, null});
    PumpAndroidHostRequests(x.f.vm, x.f.context);
    CHECK(x.f.context->activities_stopped_for_shutdown);
    CHECK(x.Top() == token);
    CHECK(x.trace->calls == std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity"});
}

TEST_CASE("P3 AMS moveTaskToBack stops the root and keeps the task queryable") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto token = x.Top();
    x.trace->calls.clear();
    CHECK(x.f.On(x.am, "moveActivityTaskToBack", "(Landroid/os/IBinder;Z)Z", {V::Ref(token), V::Int(0)}).AsInt() == 1);
    x.Paused(token);
    CHECK(x.trace->calls == std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity"});
    CHECK_FALSE(x.f.context->rom_activities->exit_requested);
}

TEST_CASE("P3 AMS a fast host resume keeps the queued pause stop resume order") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto token = x.Top();
    x.trace->calls.clear();
    RequestRomActivitySuspend(x.f.vm, x.f.context, true);
    RequestRomActivitySuspend(x.f.vm, x.f.context, false);
    x.Paused(token);
    CHECK(x.trace->calls ==
          std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity", "scheduleResumeActivity"});
    REQUIRE(x.trace->stops.size() == 1);
    CHECK(x.trace->stops.back() == std::pair{token, false});
}

TEST_CASE("Google Play market links resolve and launch without changing the Activity stack") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    const auto calls = x.trace->calls;
    const auto base = x.f.New("Landroid/content/Context;");
    const auto base_root = x.f.vm.ProtectReferences(std::array{base});
    const auto pm = x.f.On(base, "getPackageManager", "()Landroid/content/pm/PackageManager;").ref;
    const auto pm_root = x.f.vm.ProtectReferences(std::array{pm});
    const auto intent = x.f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                {V::Ref(x.f.vm.NewStringUtf8("android.intent.action.VIEW"))});
    const auto intent_root = x.f.vm.ProtectReferences(std::array{intent});
    const auto uri = x.f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;",
                                {V::Ref(x.f.vm.NewStringUtf8("market://details?id=x"))})
                         .ref;
    x.f.On(intent, "setData", "(Landroid/net/Uri;)Landroid/content/Intent;", {V::Ref(uri)});
    const auto resolve = [&] {
        return x.f
            .On(pm, "resolveActivity", "(Landroid/content/Intent;I)Landroid/content/pm/ResolveInfo;",
                {V::Ref(intent), V::Int(0)})
            .ref;
    };
    const auto start = [&](int request, std::optional<std::string> who = std::nullopt) {
        return x.f.OnOutcome(x.am, "startActivity", start_signature,
                             {V::Ref(x.thread), V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)), V::Ref(intent),
                              null, V::Ref(caller), who ? V::Ref(x.f.vm.NewStringUtf8(*who)) : null, V::Int(request),
                              V::Int(0), null, null, null});
    };
    for (int mode = 0; mode < 3; ++mode) {
        if (mode == 1)
            x.f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
                   {V::Ref(x.f.vm.NewStringUtf8("com.android.vending"))});
        if (mode == 2) {
            const auto package = x.f.vm.NewStringUtf8("com.android.vending");
            const auto package_root = x.f.vm.ProtectReferences(std::array{package});
            const auto name = x.f.vm.NewStringUtf8("com.google.android.finsky.activities.LaunchUrlHandlerActivity");
            x.f.On(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
                   {V::Ref(package), V::Ref(name)});
        }
        for (bool enabled : {true, false}) {
            x.f.context->google_play = enabled;
            const auto result = resolve();
            const auto result_root = x.f.vm.ProtectReferences(std::array{result});
            CHECK(result.IsValid() == enabled);
            if (enabled) {
                const auto info =
                    VmObjectRef{WindowField(x.f.vm, result, "activityInfo", "Landroid/content/pm/ActivityInfo;").bits};
                CHECK(x.f.vm.StringUtf8(
                          VmObjectRef{WindowField(x.f.vm, info, "packageName", "Ljava/lang/String;").bits}) ==
                      "com.android.vending");
                CHECK(x.f.vm.StringUtf8(VmObjectRef{WindowField(x.f.vm, info, "name", "Ljava/lang/String;").bits}) ==
                      "com.google.android.finsky.activities.LaunchUrlHandlerActivity");
            }
            const auto list = x.f.On(pm, "queryIntentActivities", "(Landroid/content/Intent;I)Ljava/util/List;",
                                     {V::Ref(intent), V::Int(0)})
                                  .ref;
            CHECK(x.f.On(list, "size", "()I").AsInt() == (enabled ? 1 : 0));
            const auto launched = start(-1);
            if (enabled)
                CHECK_FALSE(launched.exception.IsValid());
            else
                CHECK(launched.exception_class ==
                      x.f.linker.ResolveDescriptor("Landroid/content/ActivityNotFoundException;"));
            CHECK(x.Top() == caller);
            CHECK(x.trace->calls == calls);
        }
    }
    x.f.context->google_play = true;
    // The user leaves the store without a result.
    const auto for_result = start(7, "android:fragment:store");
    CHECK_FALSE(for_result.exception.IsValid());
    CHECK(x.Top() == caller);
    CHECK(x.trace->calls == calls);
    x.AwaitExternalResult();
    CHECK(x.trace->result_whos.back() == std::optional<std::string>{"android:fragment:store"});
    CHECK(x.trace->result_codes.back() == 0);
    CHECK_FALSE(x.trace->result_has_data.back());
}

TEST_CASE("Play Store and Play services IntentSenders return a cancelled result without an Activity") {
    constexpr auto intent_sender_signature =
        "(Landroid/app/IApplicationThread;Landroid/content/IntentSender;Landroid/content/Intent;Ljava/lang/String;"
        "Landroid/os/IBinder;Ljava/lang/String;IIILandroid/os/Bundle;)I";
    Fixture x;
    x.Start();
    x.Resumed();
    x.f.context->google_play = true;
    const auto caller = x.Top();
    const auto calls = x.trace->calls;
    const auto start = [&](VmObjectRef pending, int request, std::optional<std::string> who = std::nullopt,
                           VmObjectRef options = VmObjectRef{}) {
        const auto sender = x.f.On(pending, "getIntentSender", "()Landroid/content/IntentSender;").ref;
        const auto sender_root = x.f.vm.ProtectReferences(std::array{sender});
        return x.f.OnOutcome(x.am, "startActivityIntentSender", intent_sender_signature,
                             {V::Ref(x.thread), V::Ref(sender), null, null, V::Ref(caller),
                              who ? V::Ref(x.f.vm.NewStringUtf8(*who)) : null, V::Int(request), V::Int(0), V::Int(0),
                              V::Ref(options)});
    };
    namespace ai = ogplay::runtime::android_intrinsics;
    const auto pending =
        ai::NewGooglePlayActivityIntent(x.f.vm, x.f.context, ai::kGooglePlayServicesPackage,
                                        ai::kGooglePlayServicesSignInActivity, ai::kPlayServicesSignIn);
    const auto pending_root = x.f.vm.ProtectReferences(std::array{pending});
    CHECK(x.f.vm.StringUtf8(x.f.On(pending, "getTargetPackage", "()Ljava/lang/String;").ref) ==
          "com.google.android.gms");
    CHECK(x.f.On(pending, "isActivity", "()Z").AsInt() == 1);
    const auto plain = start(pending, -1);
    CHECK_FALSE(plain.exception.IsValid());
    CHECK(plain.value.AsInt() == 0);
    CHECK(x.Top() == caller);
    CHECK(x.trace->calls == calls);
    // GameHelper resolves SIGN_IN_REQUIRED for a result; the user backs out of the account picker.
    const auto options = x.f.New("Landroid/os/Bundle;");
    const auto options_root = x.f.vm.ProtectReferences(std::array{options});
    const auto for_result = start(pending, 9001, "android:fragment:signin", options);
    CHECK_FALSE(for_result.exception.IsValid());
    CHECK(for_result.value.AsInt() == 0);
    const auto warning = std::string(ogplay::base::kUiDegradedWarningPrefix) + "Activity start transition animation";
    CHECK(std::ranges::any_of(x.f.ledger.Warnings(), [&](const auto& hit) { return hit.id == warning; }));
    x.AdvanceAndDispatch(200);
    // IabHelper starts BUY_INTENT for a result; Play finishes it with RESULT_CANCELED and RESPONSE_CODE 1.
    const auto purchase = ai::NewGooglePlayActivityIntent(x.f.vm, x.f.context, ai::kPlayStorePackage,
                                                          ai::kPlayStoreBillingActivity, ai::kPlayBillingPurchase);
    const auto purchase_root = x.f.vm.ProtectReferences(std::array{purchase});
    CHECK(x.f.vm.StringUtf8(x.f.On(purchase, "getTargetPackage", "()Ljava/lang/String;").ref) == "com.android.vending");
    const auto bought = start(purchase, 10001);
    CHECK_FALSE(bought.exception.IsValid());
    CHECK(bought.value.AsInt() == 0);
    x.AdvanceAndDispatch(800);
    x.Paused(caller);
    x.AdvanceAndDispatch(200);
    CHECK(x.trace->result_requests.empty());
    x.AdvanceAndDispatch(300);
    CHECK(x.trace->result_requests == std::vector<int>{9001, 10001});
    CHECK(x.trace->result_tokens == std::vector<VmObjectRef>{caller, caller});
    CHECK(x.Top() == caller);
    auto expected = calls;
    expected.insert(expected.end(),
                    {"schedulePauseActivity", "scheduleSendResult", "scheduleSendResult", "scheduleResumeActivity"});
    CHECK(x.trace->calls == expected);
    CHECK(x.trace->result_response_codes == std::vector<int>{-1, 1});
    CHECK(x.trace->result_whos == std::vector<std::optional<std::string>>{"android:fragment:signin", std::nullopt});
    CHECK(x.trace->result_codes == std::vector<int>{0, 0});
    CHECK(x.trace->result_has_data == std::vector<bool>{false, true});
}

TEST_CASE("P3 AMS finishSubActivity matches caller request and resultWho by value") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    const auto start = [&](VmObjectRef owner, int request, std::optional<std::string> who) {
        const auto previous = x.Top();
        x.f.On(x.am, "startActivity", start_signature,
               {V::Ref(x.thread), V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)),
                V::Ref(x.f.context->rom_activities->stack.front().intent), null, V::Ref(owner),
                who ? V::Ref(x.f.vm.NewStringUtf8(*who)) : null, V::Int(request), V::Int(0), null, null, null});
        x.Paused(previous);
        x.Resumed();
        return x.Top();
    };
    const auto a = start(caller, 7, "android:fragment:0");
    const auto b = start(caller, 7, "android:fragment:1");
    const auto plain = start(caller, 7, std::nullopt);
    const auto other_request = start(caller, 8, "android:fragment:0");
    const auto other_caller = start(a, 7, "android:fragment:0");
    const auto finishing = [&](VmObjectRef token) {
        const auto& stack = x.f.context->rom_activities->stack;
        const auto record = std::ranges::find_if(stack, [token](const auto& r) { return r.token == token; });
        REQUIRE(record != stack.end());
        return record->finishing;
    };
    const auto finish = [&](std::optional<std::string> who) {
        x.f.On(x.am, "finishSubActivity", "(Landroid/os/IBinder;Ljava/lang/String;I)V",
               {V::Ref(caller), who ? V::Ref(x.f.vm.NewStringUtf8(*who)) : null, V::Int(7)});
    };
    // A fresh guest String with equal contents must match, rather than requiring object identity.
    finish("android:fragment:0");
    CHECK(finishing(a));
    CHECK_FALSE(finishing(b));
    CHECK_FALSE(finishing(plain));
    CHECK_FALSE(finishing(other_request));
    CHECK_FALSE(finishing(other_caller));
    finish("");
    CHECK_FALSE(finishing(plain));
    finish(std::nullopt);
    CHECK(finishing(plain));
    CHECK_FALSE(finishing(b));
    CHECK_FALSE(finishing(other_request));
    CHECK_FALSE(finishing(other_caller));
}

TEST_CASE("Google Play direct sign-in cancels for resultWho without changing the Activity stack") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    const auto window = x.AddFocusedWindow(caller);
    const auto& windows = RomWindows(x.f.context).system;
    const auto calls = x.trace->calls;
    const auto intent = x.f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                {V::Ref(x.f.vm.NewStringUtf8("com.google.android.gms.auth.GOOGLE_SIGN_IN"))});
    const auto root = x.f.vm.ProtectReferences(std::array{intent});
    x.f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
           {V::Ref(x.f.vm.NewStringUtf8("com.google.android.gms"))});
    bool as_user = false;
    SUBCASE("startActivity") {}
    SUBCASE("startActivityAsUser preserves resultWho") {
        as_user = true;
    }
    const auto start = [&](int request) {
        std::vector<V> args{V::Ref(x.thread),
                            V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)),
                            V::Ref(intent),
                            null,
                            V::Ref(caller),
                            V::Ref(x.f.vm.NewStringUtf8("android:fragment:0")),
                            V::Int(request),
                            V::Int(0),
                            null,
                            null,
                            null};
        if (as_user) {
            args.push_back(V::Int(0));
            return x.f.OnOutcome(
                x.am, "startActivityAsUser",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;"
                "Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;I)I",
                std::move(args));
        }
        return x.f.OnOutcome(x.am, "startActivity", start_signature, std::move(args));
    };
    x.f.context->google_play = false;
    CHECK(start(40962).exception_class == x.f.linker.ResolveDescriptor("Landroid/content/ActivityNotFoundException;"));
    CHECK(x.trace->calls == calls);
    x.f.context->google_play = true;
    CHECK_FALSE(start(-1).exception.IsValid());
    CHECK(x.trace->calls == calls);
    const auto result = start(40962);
    REQUIRE_FALSE(result.exception.IsValid());
    CHECK(result.value.AsInt() == 0);
    CHECK(x.trace->calls == calls);
    x.AdvanceAndDispatch(999);
    CHECK(x.trace->calls == calls);
    CHECK(windows.Focus() == window);
    x.AdvanceAndDispatch(1);
    REQUIRE(x.trace->calls.size() == calls.size() + 2);
    CHECK_FALSE(windows.Focus().value);
    x.AdvanceAndDispatch(500);
    CHECK(x.trace->result_requests.empty());
    x.Paused(caller);
    x.AdvanceAndDispatch(499);
    CHECK(x.trace->result_requests.empty());
    x.AdvanceAndDispatch(1);
    REQUIRE(x.trace->result_requests.size() == 1);
    CHECK(windows.Focus() == window);
    auto expected = calls;
    expected.insert(expected.end(), {"schedulePauseActivity", "focusLost", "scheduleSendResult",
                                     "scheduleResumeActivity", "focusGained"});
    CHECK(x.trace->calls == expected);
    CHECK(x.trace->stops.empty());
    x.Resumed();
    CHECK(x.trace->result_tokens.back() == caller);
    CHECK(x.f.context->rom_activities->stack.size() == 1);
    CHECK(x.Top() == caller);
    REQUIRE(x.trace->result_whos.size() == 1);
    CHECK(x.trace->result_whos.back() == std::optional<std::string>{"android:fragment:0"});
    CHECK(x.trace->result_codes.back() == 0);
    CHECK(x.trace->result_requests.back() == 40962);
    CHECK_FALSE(x.trace->result_has_data.back());
    const auto warning = std::string(ogplay::base::kGooglePlayWarningPrefix) + "activity.play_services_sign_in";
    CHECK(std::ranges::any_of(x.f.ledger.Warnings(),
                              [&](const auto& hit) { return hit.id == warning && hit.count == 2; }));

    REQUIRE_FALSE(start(40963).exception.IsValid());
    x.AdvanceAndDispatch(1000);
    x.Paused(caller);
    CHECK(x.f.context->rom_activities->external_cover);
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(caller), V::Int(0), null});
    x.AdvanceAndDispatch(500);
    CHECK_FALSE(x.f.context->rom_activities->external_cover);
    CHECK(x.trace->result_requests == std::vector<int>{40962});
    x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(caller)});
    REQUIRE(x.f.context->rom_activities->stack.empty());
}

TEST_CASE("P3 AMS external new task launches cancel before covering the caller") {
    Fixture x;
    int mode = 0, flags = 0;
    SUBCASE("singleInstance caller") {
        mode = 3;
    }
    SUBCASE("NEW_TASK intent") {
        flags = 0x10000000;
    }
    x.Start(mode);
    x.Resumed();
    const auto caller = x.Top();
    const auto window = x.AddFocusedWindow(caller);
    const auto intent = x.f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                {V::Ref(x.f.vm.NewStringUtf8("com.google.android.gms.auth.GOOGLE_SIGN_IN"))});
    const auto root = x.f.vm.ProtectReferences(std::array{intent});
    x.f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
           {V::Ref(x.f.vm.NewStringUtf8("com.google.android.gms"))});
    x.f.On(intent, "addFlags", "(I)Landroid/content/Intent;", {V::Int(flags)});
    x.f.context->google_play = true;
    x.trace->calls.clear();
    x.f.On(x.am, "startActivity", start_signature,
           {V::Ref(x.thread), V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)), V::Ref(intent), null,
            V::Ref(caller), null, V::Int(12), V::Int(0), null, null, null});
    x.AdvanceAndDispatch(999);
    CHECK(x.trace->calls.empty());
    x.AdvanceAndDispatch(1);
    CHECK(x.trace->calls == std::vector<std::string>{"scheduleSendResult", "schedulePauseActivity", "focusLost"});
    x.Paused(caller);
    x.AdvanceAndDispatch(500);
    CHECK(x.trace->calls == std::vector<std::string>{"scheduleSendResult", "schedulePauseActivity", "focusLost",
                                                     "scheduleResumeActivity", "focusGained"});
    CHECK(RomWindows(x.f.context).system.Focus() == window);
    CHECK(x.trace->result_requests == std::vector<int>{12});
    CHECK(x.trace->result_codes == std::vector<int>{0});
    CHECK_FALSE(x.trace->result_has_data.back());
    CHECK(x.trace->stops.empty());
}

TEST_CASE("P3 AMS host suspend and shutdown during an external Activity cover") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    const auto intent = x.f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                {V::Ref(x.f.vm.NewStringUtf8("com.google.android.gms.auth.GOOGLE_SIGN_IN"))});
    const auto root = x.f.vm.ProtectReferences(std::array{intent});
    x.f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
           {V::Ref(x.f.vm.NewStringUtf8("com.google.android.gms"))});
    x.f.context->google_play = true;
    x.f.On(x.am, "startActivity", start_signature,
           {V::Ref(x.thread), V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)), V::Ref(intent), null,
            V::Ref(caller), null, V::Int(12), V::Int(0), null, null, null});
    x.trace->calls.clear();
    x.AdvanceAndDispatch(1000);
    REQUIRE(x.f.context->rom_activities->external_cover);
    x.Paused(caller);

    SUBCASE("suspend delivers once and waits for host resume") {
        RequestRomActivitySuspend(x.f.vm, x.f.context, true);
        x.Stopped(caller);
        x.AdvanceAndDispatch(500);
        CHECK_FALSE(x.f.context->rom_activities->external_cover);
        CHECK(x.trace->result_requests == std::vector<int>{12});
        CHECK(x.trace->calls ==
              std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity", "scheduleSendResult"});
        RequestRomActivitySuspend(x.f.vm, x.f.context, false);
        CHECK(x.trace->calls.back() == "scheduleResumeActivity");
        x.Resumed();
        x.AdvanceAndDispatch(1000);
        CHECK(x.trace->result_requests == std::vector<int>{12});
        CHECK(x.f.context->rom_activities->stack.back().resumed);
    }
    SUBCASE("shutdown clears the queue and awaits stop confirmation") {
        using Kind = DexVmAndroidContext::HostActivityRequest::Kind;
        QueueAndroidActivityRequest(*x.f.context, {Kind::shutdown, {}, {}});
        PumpAndroidHostRequests(x.f.vm, x.f.context);
        CHECK_FALSE(x.f.context->rom_activities->external_cover);
        CHECK(x.f.context->rom_activities->external_results.empty());
        CHECK_FALSE(x.f.context->activities_stopped_for_shutdown);
        x.Stopped(caller);
        PumpAndroidHostRequests(x.f.vm, x.f.context);
        CHECK(x.f.context->activities_stopped_for_shutdown);
        x.AdvanceAndDispatch(500);
        CHECK(x.trace->result_requests.empty());
        CHECK(x.trace->calls == std::vector<std::string>{"schedulePauseActivity", "scheduleStopActivity"});
    }
}

TEST_CASE("P3 AMS implicit Activity resolution respects the requested package") {
    Fixture x;
    // A matching local filter must never satisfy a request for another package.
    ogplay::loader::AndroidManifestIntentFilter filter;
    filter.actions.push_back("probe.LOCAL");
    filter.categories.push_back("android.intent.category.DEFAULT");
    x.f.context->activity_components.front().intent_filters.push_back(filter);
    const auto intent =
        x.f.New("Landroid/content/Intent;", "(Ljava/lang/String;)V", {V::Ref(x.f.vm.NewStringUtf8("probe.LOCAL"))});
    const auto root = x.f.vm.ProtectReferences(std::array{intent});
    for (const auto* package : {"another.package", "com.google.android.gms", "com.android.vending"}) {
        x.f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
               {V::Ref(x.f.vm.NewStringUtf8(package))});
        const auto outcome = x.f.OnOutcome(x.am, "startActivity", start_signature,
                                           {V::Ref(x.thread), V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)),
                                            V::Ref(intent), null, null, null, V::Int(-1), V::Int(0), null, null, null});
        CHECK(outcome.exception_class ==
              x.f.linker.ResolveDescriptor(std::string_view(package) == "another.package"
                                               ? "Landroid/content/ActivityNotFoundException;"
                                               : "Ljava/lang/UnsupportedOperationException;"));
        CHECK(x.f.context->rom_activities->stack.empty());
    }
    const auto hits = x.f.ledger.Unimplemented();
    REQUIRE(hits.size() == 1);
    CHECK(hits.front().id == "dexvm.activity_resolution");
    CHECK(hits.front().count == 2);
    for (const auto* package : {"", x.f.context->package_name.c_str()}) {
        x.f.On(intent, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;", {null});
        x.f.On(intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
               {V::Ref(x.f.vm.NewStringUtf8(package))});
        const std::array args{V::Ref(intent)};
        IntrinsicContext call{x.f.vm, VmObjectRef{}, args};
        CHECK(ResolveAndroidActivity(call, x.f.context, -1).has_value());
    }
}

TEST_CASE("P3 AMS ActivityOptions transition animations are degraded while launch succeeds") {
    Fixture x;
    const auto options = x.f.New("Landroid/os/Bundle;");
    const auto root = x.f.vm.ProtectReferences(std::array{options});
    x.Start(0, -1, std::nullopt, options);
    REQUIRE(x.f.context->rom_activities->stack.size() == 1);
    CHECK(x.trace->calls == std::vector<std::string>{"scheduleLaunchActivity"});
    const auto warning = std::string(ogplay::base::kUiDegradedWarningPrefix) + "Activity start transition animation";
    CHECK(std::ranges::any_of(x.f.ledger.Warnings(), [&](const auto& hit) { return hit.id == warning; }));
    CHECK(x.f.ledger.Unimplemented().empty());
}

TEST_CASE("P3 AMS resolves local MIME filters and distinguishes missing targets from dismissed UI") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    const auto intent = x.f.New("Landroid/content/Intent;");
    const auto root = x.f.vm.ProtectReferences(std::array{intent});
    const auto text = [&](const char* value) { return V::Ref(x.f.vm.NewStringUtf8(value)); };
    const auto start = [&](const char* action, V type = null) {
        x.f.On(intent, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;", {text(action)});
        return x.f.OnOutcome(x.am, "startActivity", start_signature,
                             {V::Ref(x.thread), V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)), V::Ref(intent),
                              type, V::Ref(caller), null, V::Int(7), V::Int(0), null, null, null});
    };
    const auto external = [&] {
        x.f.On(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;",
               {text("external"), text("external.Activity")});
    };
    const auto data = [&](const char* value) {
        const auto uri =
            x.f.Static("Landroid/net/Uri;", "parse", "(Ljava/lang/String;)Landroid/net/Uri;", {text(value)});
        x.f.On(intent, "setData", "(Landroid/net/Uri;)Landroid/content/Intent;", {uri});
    };
    SUBCASE("missing explicit component") {
        external();
        CHECK(start("probe.OPEN").exception_class ==
              x.f.linker.ResolveDescriptor("Landroid/content/ActivityNotFoundException;"));
    }
    SUBCASE("unmatched scheme") {
        data("tel:123");
        CHECK(start("android.intent.action.VIEW").exception_class ==
              x.f.linker.ResolveDescriptor("Landroid/content/ActivityNotFoundException;"));
    }
    SUBCASE("resolved MIME type selects a local Activity") {
        x.f.context->activity_components[1].intent_filters = {{.actions = {"probe.OPEN"},
                                                               .categories = {"android.intent.category.DEFAULT"},
                                                               .has_data = true,
                                                               .data = {{.mime_type = "image/*"}}}};
        const auto outcome = start("probe.OPEN", text("image/png"));
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        REQUIRE(x.trace->calls.back() == "schedulePauseActivity");
        x.Paused(caller);
        CHECK(x.Top() != caller);
    }
    SUBCASE("dismissed UI cancels the request") {
        const char* action = "android.intent.action.VIEW";
        SUBCASE("chooser") {
            action = "android.intent.action.CHOOSER";
        }
        SUBCASE("browser") {
            data("https://example.org/");
        }
        SUBCASE("explicit browser") {
            external();
            data("http://example.org/");
        }
        const auto outcome = start(action);
        REQUIRE_MESSAGE(!outcome.exception.IsValid(), outcome.exception_message);
        x.AwaitExternalResult();
        CHECK(x.trace->result_tokens == std::vector<VmObjectRef>{caller});
        CHECK(x.trace->result_requests == std::vector<int>{7});
        CHECK(x.trace->result_codes == std::vector<int>{0});
        CHECK(x.Top() == caller);
    }
    CHECK(x.f.ledger.Unimplemented().empty());
}

TEST_CASE("P3 AMS unsupported Activity start parameters retain distinct errors and ledger hits") {
    Fixture x;
    const auto intent = x.f.New("Landroid/content/Intent;");
    const auto root = x.f.vm.ProtectReferences(std::array{intent});
    const auto file = x.f.New("Ljava/io/FileDescriptor;");
    const auto file_root = x.f.vm.ProtectReferences(std::array{file});
    const auto profile = x.f.New("Landroid/os/ParcelFileDescriptor;", "(Ljava/io/FileDescriptor;)V", {V::Ref(file)});
    const auto profile_root = x.f.vm.ProtectReferences(std::array{profile});
    for (const auto& [index, message] : std::array{std::pair{7, "Activity startFlags are not supported"},
                                                   std::pair{8, "Activity profileFile is not supported"},
                                                   std::pair{9, "Activity profileFd is not supported"}}) {
        std::vector<V> args{V::Ref(x.thread),
                            V::Ref(x.f.vm.NewStringUtf8(x.f.context->package_name)),
                            V::Ref(intent),
                            null,
                            null,
                            null,
                            V::Int(-1),
                            V::Int(0),
                            null,
                            null,
                            null};
        args[static_cast<std::size_t>(index)] =
            index == 7 ? V::Int(1) : V::Ref(index == 9 ? profile : x.f.vm.NewStringUtf8("unsupported"));
        const auto outcome = x.f.OnOutcome(x.am, "startActivity", start_signature, std::move(args));
        CHECK(outcome.exception_class == x.f.linker.ResolveDescriptor("Ljava/lang/UnsupportedOperationException;"));
        CHECK(outcome.exception_message == message);
    }
    const auto hits = x.f.ledger.Unimplemented();
    REQUIRE(hits.size() == 1);
    CHECK(hits.front().id == "dexvm.activity_result");
    CHECK(hits.front().count == 3);
}

TEST_CASE("P3 AMS translucent and floating children keep the paused caller visible and resume it directly") {
    Fixture x;
    int child_mode = 4;
    SUBCASE("Transparent theme") {}
    SUBCASE("Floating theme") {
        child_mode = 5;
    }
    SUBCASE("Application theme fallback") {
        child_mode = 0;
        x.f.context->application_theme = 0x01030010U;
    }
    x.Start();
    const auto caller = x.Top();
    const auto visible = [&] {
        return x.f.On(x.am, "willActivityBeVisible", "(Landroid/os/IBinder;)Z", {V::Ref(caller)}).AsInt();
    };
    // Keep the start queued until activityResumed, so both queued and live queries are covered.
    x.Start(child_mode, 7);
    CHECK(visible() == 1);
    x.Resumed();
    x.Paused(caller);
    const auto child = x.Top();
    REQUIRE(child != caller);
    CHECK_FALSE(x.f.context->rom_activities->stack.back().fullscreen);
    CHECK(x.f.context->rom_activities->stack.front().visible);
    CHECK(visible() == 1);
    x.Resumed();
    x.f.On(x.am, "activityIdle", "(Landroid/os/IBinder;Landroid/content/res/Configuration;Z)V",
           {V::Ref(child), null, V::Int(0)});
    REQUIRE(x.trace->stops.size() == 1);
    CHECK(x.trace->stops.front() == std::pair{caller, true});
    x.f.On(x.am, "activityStopped",
           "(Landroid/os/IBinder;Landroid/os/Bundle;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V",
           {V::Ref(caller), null, null, null});
    x.f.On(x.am, "finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
           {V::Ref(child), V::Int(0), null});
    x.Paused(child);
    x.trace->calls.clear();
    x.f.On(x.am, "activityDestroyed", "(Landroid/os/IBinder;)V", {V::Ref(child)});
    CHECK(x.Top() == caller);
    CHECK(x.trace->calls == std::vector<std::string>{"scheduleResumeActivity"});
    CHECK(x.f.context->rom_activities->stack.front().visible);
    CHECK(std::ranges::none_of(x.trace->stops,
                               [caller](const auto& stop) { return stop.first == caller && !stop.second; }));
}

TEST_CASE("P3 AMS translucency conversion uses the original theme and updates covered window visibility") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    x.Start(4);
    x.Paused(caller);
    x.Resumed();
    const auto child = x.Top();
    const auto convert = [&](const char* method, VmObjectRef token) {
        return x.f.On(x.am, method, "(Landroid/os/IBinder;)Z", {V::Ref(token)}).AsInt();
    };
    const auto visible = [&] {
        return x.f.On(x.am, "willActivityBeVisible", "(Landroid/os/IBinder;)Z", {V::Ref(caller)}).AsInt();
    };
    x.f.On(x.am, "activityStopped",
           "(Landroid/os/IBinder;Landroid/os/Bundle;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V",
           {V::Ref(caller), null, null, null});
    CHECK(convert("convertToTranslucent", child) == 0);
    CHECK(convert("convertFromTranslucent", child) == 1);
    CHECK(x.f.context->rom_activities->stack.back().fullscreen);
    CHECK_FALSE(x.f.context->rom_activities->stack.front().visible);
    CHECK(visible() == 0);
    REQUIRE_FALSE(x.trace->window_visibility.empty());
    // API19 scheduleWindowVisibility(false) stops an Activity previously kept shown.
    CHECK(x.trace->window_visibility.back() == std::pair{caller, false});
    CHECK(convert("convertFromTranslucent", child) == 0);
    CHECK(convert("convertToTranslucent", child) == 1);
    CHECK_FALSE(x.f.context->rom_activities->stack.back().fullscreen);
    CHECK(x.f.context->rom_activities->stack.front().visible);
    CHECK(visible() == 1);
    CHECK(x.trace->window_visibility.back() == std::pair{caller, true});
    CHECK(convert("convertToTranslucent", child) == 0);
    // Ordinary opaque and floating themes are ineligible for API19 conversion.
    CHECK(convert("convertToTranslucent", caller) == 0);
    x.Start(5);
    x.Paused(child);
    x.Resumed();
    CHECK(convert("convertFromTranslucent", x.Top()) == 0);
    CHECK(convert("convertFromTranslucent", VmObjectRef{}) == 0);
}

TEST_CASE("P3 AMS suspend and host shutdown hide every Activity beneath a translucent child") {
    Fixture x;
    x.Start();
    x.Resumed();
    const auto caller = x.Top();
    x.Start(4);
    x.Paused(caller);
    x.Resumed();
    const auto child = x.Top();
    CHECK(x.f.context->rom_activities->stack.front().visible);
    bool shutdown = false;
    SUBCASE("Suspend then resume") {}
    SUBCASE("Host shutdown") {
        shutdown = true;
    }
    if (shutdown) {
        QueueAndroidActivityRequest(*x.f.context, {DexVmAndroidContext::HostActivityRequest::Kind::shutdown, {}, {}});
        PumpAndroidHostRequests(x.f.vm, x.f.context);
    } else {
        RequestRomActivitySuspend(x.f.vm, x.f.context, true);
    }
    for (const auto& r : x.f.context->rom_activities->stack)
        CHECK_FALSE(r.visible);
    CHECK(x.trace->window_visibility.back() == std::pair{caller, false});
    CHECK(x.f.On(x.am, "willActivityBeVisible", "(Landroid/os/IBinder;)Z", {V::Ref(caller)}).AsInt() == 0);
    x.Paused(child);
    CHECK(x.trace->stops.back() == std::pair{child, false});
    if (!shutdown) {
        RequestRomActivitySuspend(x.f.vm, x.f.context, false);
        for (const auto& r : x.f.context->rom_activities->stack)
            CHECK(r.visible);
        CHECK(x.trace->calls.back() == "scheduleResumeActivity");
        CHECK(x.trace->window_visibility.back() == std::pair{caller, true});
    }
}
