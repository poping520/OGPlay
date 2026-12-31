#include "rom_activity.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "rom_window.h"
#include "rom_input.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <ranges>

#include "catalog.h"

namespace ogplay::runtime::android_intrinsics {
namespace {
using V = dx::VmValue;
using Ref = dx::VmObjectRef;
using Record = RomActivityState::Record;
const auto null = V::Ref(Ref{});

RomActivityState& Activities(const Context& context) {
    if (!context->rom_activities) context->rom_activities = std::make_shared<RomActivityState>();
    return *context->rom_activities;
}

// A private monitor keeps AMS independent of guest locks on the local Binder.
// The VM execution lock protects lazy publication and is dropped by Enter while parked.
class ActivityLock final {
public:
    ActivityLock(dx::Interpreter& vm, RomActivityState& state)
        : monitors_(vm.Monitors()), owner_(vm.CurrentContextToken()) {
        if (!state.monitor.IsValid()) {
            const auto object = vm.NewIntrinsicInstance("Ljava/lang/Object;");
            if (!state.monitor.IsValid()) state.monitor = object;
        }
        monitor_ = state.monitor;
        monitors_.Enter(monitor_, owner_);
    }

    ~ActivityLock() { monitors_.Exit(monitor_, owner_); }

    ActivityLock(const ActivityLock&) = delete;
    ActivityLock& operator=(const ActivityLock&) = delete;

private:
    dx::VmMonitorTable& monitors_;
    std::uint64_t owner_;
    Ref monitor_{};
};

std::vector<Ref> Tokens(const RomActivityState& s) {
    std::vector<Ref> tokens;
    for (const auto& r : s.stack)
        tokens.push_back(r.token);
    return tokens;
}

Record* Find(RomActivityState& s, Ref token) {
    const auto i = std::ranges::find_if(s.stack, [token](const auto& r) { return r.token == token; });
    return i == s.stack.end() ? nullptr : &*i;
}

// ActivityStack.topRunningActivityLocked: finishing Activities are never on top.
Record* TopRunning(RomActivityState& s) {
    const auto i = std::ranges::find_if(s.stack.rbegin(), s.stack.rend(), [](const auto& r) { return !r.finishing; });
    return i == s.stack.rend() ? nullptr : &*i;
}

void Send(dx::Interpreter& vm, RomActivityState& s, const char* name, const char* sig, std::vector<V> args) {
    if (!s.application_thread.IsValid())
        throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "application thread is not attached"};
    static_cast<void>(CallAndroidMethod(vm, s.application_thread, name, sig, std::move(args)));
}

void Pause(dx::Interpreter& vm, RomActivityState& s, Ref token) {
    auto* current = Find(s, token);
    if (!current || current->pausing || current->destroying) return;
    current->resumed = false;
    current->pausing = true;
    Send(vm, s, "schedulePauseActivity", "(Landroid/os/IBinder;ZZI)V",
         {V::Ref(token), V::Int(current->finishing), V::Int(0), V::Int(0)});
}

// API19 ActivityRecord derives occlusion and conversion eligibility from the ROM theme.
struct ActivityWindowStyle {
    bool fullscreen{true}, convertible{};
};

ActivityWindowStyle ReadActivityWindowStyle(dx::Interpreter& vm, const Context& context, Ref component,
                                            Ref info = Ref{}) {
    try {
        if (!info.IsValid()) {
            const auto service = GetLocalServiceInterface(vm, "package", "Landroid/content/pm/IPackageManager$Stub;",
                                                          "Landroid/content/pm/IPackageManager;");
            info = CallAndroidMethod(vm, service, "getActivityInfo",
                                     "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
                                     {V::Ref(component), V::Int(0), V::Int(0)})
                       .ref;
        }
        const auto info_root = vm.ProtectReferences(std::array{info});
        auto theme_id = CallAndroidMethod(vm, info, "getThemeResource", "()I").AsInt();
        if (!theme_id) theme_id = static_cast<std::int32_t>(context->application_theme);
        dx::IntrinsicContext call{vm, Ref{}, {}};
        const auto resources = ResourceObject(call, context, false);
        const auto resource_root = vm.ProtectReferences(std::array{resources});
        const auto theme = CallAndroidMethod(vm, resources, "newTheme", "()Landroid/content/res/Resources$Theme;").ref;
        const auto theme_root = vm.ProtectReferences(std::array{theme});
        static_cast<void>(CallAndroidMethod(vm, theme, "applyStyle", "(IZ)V", {V::Int(theme_id), V::Int(1)}));
        const auto styleable = vm.Linker().ResolveDescriptor("Lcom/android/internal/R$styleable;");
        const auto initialized = vm.EnsureClassInitialized(styleable);
        if (initialized.exception.IsValid()) throw dx::VmJavaThrow{"", "", initialized.exception};
        const auto field = [&](const char* name, const char* type) {
            const auto id = vm.Linker().FindFieldRecursive(styleable, name, type).value();
            return vm.Linker().Class(styleable).static_storage[vm.Linker().Field(id).slot];
        };
        const auto window = Ref{field("Window", "[I")};
        const auto window_root = vm.ProtectReferences(std::array{window});
        const auto attributes = CallAndroidMethod(vm, theme, "obtainStyledAttributes",
                                                  "([I)Landroid/content/res/TypedArray;", {V::Ref(window)})
                                    .ref;
        const auto attributes_root = vm.ProtectReferences(std::array{attributes});
        bool floating{}, translucent{};
        try {
            floating = CallAndroidMethod(vm, attributes, "getBoolean", "(IZ)Z",
                                         {V::Int(static_cast<int>(field("Window_windowIsFloating", "I"))), V::Int(0)})
                           .AsInt();
            translucent =
                CallAndroidMethod(vm, attributes, "getBoolean", "(IZ)Z",
                                  {V::Int(static_cast<int>(field("Window_windowIsTranslucent", "I"))), V::Int(0)})
                    .AsInt();
        } catch (...) {
            static_cast<void>(CallAndroidMethod(vm, attributes, "recycle", "()V"));
            throw;
        }
        static_cast<void>(CallAndroidMethod(vm, attributes, "recycle", "()V"));
        return {!floating && !translucent, translucent && !floating};
    } catch (const dx::VmJavaThrow&) {
    } catch (const std::exception&) {
    }
    if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented("dexvm.activity_result", 0);
    return {};  // Unresolved themes must not accidentally expose another Activity.
}

void EnsureVisibility(dx::Interpreter& vm, const Context& context, RomActivityState& s) {
    const auto tokens = Tokens(s);
    const auto roots = vm.ProtectReferences(tokens);
    const auto active = [&](const Record& item) {
        return !item.finishing && !item.destroying && !s.background_tasks.contains(item.task);
    };
    // The top Activity is hidden before the one below appears, or while its successor is still queued.
    const auto opening = [&](bool changing) {
        return !s.suspended && !s.host_closing &&
               (!s.pending.empty() || (changing && std::ranges::any_of(s.stack, active)));
    };
    SetRomApplicationOpening(context, opening(true));
    for (const auto token : tokens | std::views::reverse) {
        auto* r = Find(s, token);
        if (!r) continue;
        // A nested launch or removal can change occlusion above the next token.
        bool visible = !s.suspended && !s.host_closing && active(*r) && !r->suspend_stop_required;
        for (auto it = s.stack.rbegin(); visible && it->token != token; ++it)
            if (active(*it) && it->fullscreen) visible = false;
        if (r->visible == visible) continue;
        r->visible = visible;
        SetRomApplicationVisibility(vm, context, token, visible);
        r = Find(s, token);
        // Covered keepShown stops need a separate visibility notification.
        if (r && r != TopRunning(s) && r->visible == visible && !r->destroying && (r->stopping || r->stopped))
            Send(vm, s, "scheduleWindowVisibility", "(Landroid/os/IBinder;Z)V", {V::Ref(token), V::Int(visible)});
    }
    SetRomApplicationOpening(context, opening(false));
}

void Stop(dx::Interpreter& vm, const Context& context, RomActivityState& s, Ref token) {
    auto* r = Find(s, token);
    if (!r || r->stopping || r->stopped || r->destroying || r->pausing) return;
    const auto root = vm.ProtectReferences(std::array{token});
    r->stopping = true;
    if (!r->visible) SetRomApplicationVisibility(vm, context, token, false);
    r = Find(s, token);
    if (!r || !r->stopping || r->stopped || r->destroying || r->pausing || r->resumed) return;
    Send(vm, s, "scheduleStopActivity", "(Landroid/os/IBinder;ZI)V", {V::Ref(token), V::Int(r->visible), V::Int(0)});
}

void StopPaused(dx::Interpreter& vm, const Context& context, RomActivityState& s, Ref except) {
    const auto tokens = Tokens(s);
    const auto roots = vm.ProtectReferences(tokens);
    for (const auto token : tokens) {
        const auto* r = Find(s, token);
        if (r && token != except && r->paused && !r->resumed) Stop(vm, context, s, token);
    }
}

Ref List(dx::Interpreter& vm) {
    return NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
}

void Append(dx::Interpreter& vm, Ref list, Ref item) {
    static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {V::Ref(item)}));
}

void Result(dx::Interpreter& vm, RomActivityState& s, Record r, bool external = false) {
    const auto valid = [&] {
        const auto* caller = Find(s, r.caller);
        return caller && !caller->finishing && !caller->destroying && (!r.token.IsValid() || Find(s, r.token)) &&
               (!external || (s.external_cover && !s.host_closing));
    };
    if (r.request < 0 || !valid()) return;
    const auto refs = vm.ProtectReferences(std::array{r.token, r.caller, r.result_data});
    const auto who = r.result_who ? vm.NewStringUtf8(*r.result_who) : Ref{};
    const auto who_root = vm.ProtectReferences(std::array{who});
    const auto result =
        NewPlatformObject(vm, "Landroid/app/ResultInfo;", "(Ljava/lang/String;IILandroid/content/Intent;)V",
                          {V::Ref(who), V::Int(r.request), V::Int(r.result), V::Ref(r.result_data)});
    const auto roots = vm.ProtectReferences(std::array{result});
    const auto list = List(vm);
    const auto list_root = vm.ProtectReferences(std::array{list});
    Append(vm, list, result);
    if (!valid()) return;
    Send(vm, s, "scheduleSendResult", "(Landroid/os/IBinder;Ljava/util/List;)V", {V::Ref(r.caller), V::Ref(list)});
}

constexpr auto kExternalActivityTimer = "Lorg/ogplay/framework/LocalExternalActivityTimer;";
constexpr int kNewTask = 0x10000000;
// Let the caller's GL thread initialize before the external UI takes focus.
constexpr std::int64_t kExternalOpenDelayMillis = 1000;
constexpr std::int64_t kExternalCloseDelayMillis = 500;

void PostExternalActivityTimer(dx::Interpreter& vm, const Context& context, std::int64_t deadline) {
    const auto task = NewPlatformObject(vm, kExternalActivityTimer, "()V", {});
    const auto root = vm.ProtectReferences(std::array{task});
    const auto handler = NewPlatformObject(vm, "Landroid/os/Handler;", "(Landroid/os/Looper;)V",
                                           {V::Ref(EnsureMainLooper(vm, context))});
    static_cast<void>(
        CallAndroidMethod(vm, handler, "postAtTime", "(Ljava/lang/Runnable;J)Z", {V::Ref(task), V::Long(deadline)}));
}

void PostExternalActivityResult(dx::IntrinsicContext& call, const Context& context, Ref data, int flags) {
    const auto request = call.arguments[6].AsInt();
    auto& s = Activities(context);
    const auto caller = call.arguments[4].ref;
    const auto* owner = Find(s, caller);
    if (request < 0 || s.host_closing || context->process_stopping || !owner || owner->finishing || owner->destroying)
        return;
    Record result;
    result.caller = caller;
    result.request = request;
    result.result_data = data;
    if (const auto who = call.arguments[5].ref; who.IsValid()) result.result_who = call.vm.StringUtf8(who);
    // API19 cancels a new-task result before the external UI covers the caller.
    const bool cancel_before_cover = (flags & kNewTask) || owner->mode == 3;
    if (cancel_before_cover) result.result_data = Ref{};
    const auto deadline = context->UptimeMillis() + kExternalOpenDelayMillis;
    s.external_results.push_back({deadline, cancel_before_cover, std::move(result)});
    PostExternalActivityTimer(call.vm, context, deadline);
}

void ClearExternalActivity(RomActivityState& s) {
    s.external_cover = false;
    s.external_cover_deadline.reset();
    s.external_results.clear();
}

bool ExternalCoverCanClose(const RomActivityState& s) {
    return s.stack.empty() || (!s.stack.back().launching && !s.stack.back().pausing && !s.stack.back().resumed);
}

void AdvanceExternalCover(dx::Interpreter& vm, const Context& context, RomActivityState& s) {
    if (!s.external_cover || s.host_closing || context->process_stopping) return;
    if (!s.stack.empty() && s.stack.back().resumed) {
        s.external_cover_deadline.reset();
        Pause(vm, s, s.stack.back().token);
        return;
    }
    if (s.external_cover_deadline || !ExternalCoverCanClose(s)) return;
    const auto deadline = context->UptimeMillis() + kExternalCloseDelayMillis;
    s.external_cover_deadline = deadline;
    PostExternalActivityTimer(vm, context, deadline);
}

void Destroy(dx::Interpreter& vm, const Context& context, RomActivityState& s, Ref token) {
    auto* r = Find(s, token);
    if (!r || !r->finishing || r->destroying || r->pausing || r->resumed) return;
    const auto root = vm.ProtectReferences(std::array{token});
    r->destroying = true;
    Result(vm, s, *r);
    if (!Find(s, token)) return;
    EnsureVisibility(vm, context, s);
    r = Find(s, token);
    if (!r || !r->destroying || r->pausing || r->resumed) return;
    Send(vm, s, "scheduleDestroyActivity", "(Landroid/os/IBinder;ZI)V", {V::Ref(token), V::Int(1), V::Int(0)});
}

void Finish(dx::Interpreter& vm, const Context& context, RomActivityState& s, Ref token) {
    const auto* r = Find(s, token);
    if (!r || !r->finishing || r->destroying || r->pausing) return;
    if (r->resumed || r->launching) {
        Pause(vm, s, token);
    } else {
        const auto root = vm.ProtectReferences(std::array{token});
        Stop(vm, context, s, token);
        Destroy(vm, context, s, token);
    }
}

void UpdateForeground(dx::Interpreter& vm, const Context& context, const RomActivityState& s) {
    if (s.stack.empty() || !s.application_thread.IsValid()) {
        context->foreground_activity = Ref{};
        return;
    }
    const auto type = vm.Linker().ResolveDescriptor("Landroid/app/ActivityThread;");
    const auto current = vm.Linker().FindDirectMethod(type, "currentActivityThread", "()Landroid/app/ActivityThread;");
    const auto result = vm.Call(*current, {});
    if (result.exception.IsValid()) throw dx::VmJavaThrow{"", "", result.exception};
    const auto thread = result.value.ref;
    if (!thread.IsValid()) {
        context->foreground_activity = Ref{};
        return;
    }
    if (s.stack.empty()) return;
    const auto token = s.stack.back().token;
    const auto root = vm.ProtectReferences(std::array{token});
    const auto activities = Ref{WindowField(vm, thread, "mActivities", "Landroid/util/ArrayMap;").bits};
    const auto record =
        CallAndroidMethod(vm, activities, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", {V::Ref(token)}).ref;
    if (s.stack.empty() || s.stack.back().token != token) return;
    context->foreground_activity =
        record.IsValid() ? Ref{WindowField(vm, record, "activity", "Landroid/app/Activity;").bits} : Ref{};
}

void ApplyOrientation(dx::Interpreter& vm, const Context& context);

void EnsureConfiguration(dx::Interpreter& vm, RomActivityState& s, Ref token) {
    auto* r = Find(s, token);
    const auto config = s.configuration;
    if (!r || !config.IsValid() || r->configuration == config || !r->visible || r->finishing || r->destroying) return;
    const auto previous = r->configuration;
    const auto roots = vm.ProtectReferences(std::array{token, previous, config, r->info});
    const auto current = [&] {
        r = Find(s, token);
        return r && r->visible && !r->finishing && !r->destroying && r->configuration == previous &&
               s.configuration == config;
    };
    const auto changes =
        previous.IsValid()
            ? CallAndroidMethod(vm, previous, "diff", "(Landroid/content/res/Configuration;)I", {V::Ref(config)})
                  .AsInt()
            : 0;
    if (!current()) return;
    const auto handled = changes ? CallAndroidMethod(vm, r->info, "getRealConfigChanged", "()I").AsInt() : 0;
    if (!current()) return;
    r->configuration = config;
    if (!changes) return;
    if (changes & ~handled) {
        Send(vm, s, "scheduleRelaunchActivity",
             "(Landroid/os/IBinder;Ljava/util/List;Ljava/util/List;IZLandroid/content/res/Configuration;)V",
             {V::Ref(token), null, null, V::Int(changes), V::Int(!r->resumed), V::Ref(config)});
    } else {
        Send(vm, s, "scheduleActivityConfigurationChanged", "(Landroid/os/IBinder;)V", {V::Ref(token)});
    }
}

void Resume(dx::Interpreter& vm, const Context& context, RomActivityState& s) {
    EnsureVisibility(vm, context, s);
    if (s.stack.empty() || s.external_cover) return;
    const auto token = s.stack.back().token;
    const auto root = vm.ProtectReferences(std::array{token});
    const auto ready = [&] {
        const auto* r = Find(s, token);
        return r && r == &s.stack.back() && !s.suspended && !s.host_closing && !s.external_cover &&
               !s.background_tasks.contains(r->task) && r->visible && !r->finishing && !r->destroying && !r->resumed &&
               !r->launching && !r->pausing;
    };
    if (!ready()) return;
    context->requested_activity_orientation.store(s.stack.back().orientation);
    ApplyOrientation(vm, context);
    if (!ready()) return;
    EnsureConfiguration(vm, s, token);
    if (!ready()) return;
    s.stack.back().launching = true;
    Send(vm, s, "scheduleResumeActivity", "(Landroid/os/IBinder;IZ)V", {V::Ref(token), V::Int(2), V::Int(1)});
}

void Launch(dx::Interpreter& vm, const Context& context, const DexVmAndroidContext::ActivityCommand& cmd) {
    auto& s = Activities(context);
    const auto command_roots = vm.ProtectReferences(std::array{cmd.intent, cmd.owner});
    s.exit_requested = false;
    if (s.stack.size() >= 32)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "Activity stack budget exhausted"};
    int task = s.stack.empty() ? 1 : s.stack.back().task;
    auto reuse = s.stack.end();
    if (cmd.launch_mode == 3) {
        reuse = std::ranges::find_if(s.stack,
                                     [&](const auto& r) { return !r.finishing && r.descriptor == cmd.descriptor; });
        task = reuse == s.stack.end() ? s.next_task++ : reuse->task;
    } else if (cmd.launch_mode == 2 || (cmd.isolated_source && cmd.launch_mode != 3)) {
        const auto normal = std::find_if(s.stack.rbegin(), s.stack.rend(), [](const auto& r) { return r.mode != 3; });
        task = normal == s.stack.rend() ? s.next_task++ : normal->task;
        if (cmd.launch_mode == 2)
            reuse = std::ranges::find_if(s.stack, [&](const auto& r) {
                return !r.finishing && r.task == task && r.descriptor == cmd.descriptor;
            });
    } else if (cmd.launch_mode == 1 && cmd.request_code < 0) {
        if (const auto* top = TopRunning(s); top && top->descriptor == cmd.descriptor) {
            reuse = std::ranges::find_if(s.stack, [&](const auto& r) { return r.token == top->token; });
            task = reuse->task;
        }
    }
    if (reuse != s.stack.end()) {
        s.background_tasks.erase(task);
        const auto token = reuse->token;
        const auto token_root = vm.ProtectReferences(std::array{token});
        const auto reusable = [&] {
            const auto* r = Find(s, token);
            return r && !r->finishing && !r->destroying && !s.host_closing && !s.background_tasks.contains(task);
        };
        if (cmd.launch_mode == 2) {
            std::vector<Ref> above;
            for (auto i = std::next(reuse); i != s.stack.end(); ++i) {
                if (i->task != task || i->finishing) continue;
                i->finishing = true;
                above.push_back(i->token);
            }
            const auto roots = vm.ProtectReferences(above);
            EnsureVisibility(vm, context, s);
            for (const auto child : above)
                Finish(vm, context, s, child);
        }
        if (!reusable()) return;
        const auto list = List(vm);
        const auto root = vm.ProtectReferences(std::array{list});
        Append(vm, list, cmd.intent);
        if (!reusable()) return;
        Send(vm, s, "scheduleNewIntent", "(Ljava/util/List;Landroid/os/IBinder;)V", {V::Ref(list), V::Ref(token)});
        if (!reusable()) return;
        // Keep task groups contiguous while bringing the destination task to front.
        std::stable_partition(s.stack.begin(), s.stack.end(), [&](const auto& r) { return r.task != task; });
        const auto current = std::ranges::find_if(s.stack, [&](const auto& r) { return r.token == token; });
        std::rotate(current, std::next(current), s.stack.end());
        Resume(vm, context, s);
        return;
    }
    const auto package = vm.NewStringUtf8(context->package_name);
    const auto package_root = vm.ProtectReferences(std::array{package});
    s.background_tasks.erase(task);
    const auto name = vm.NewStringUtf8(cmd.component);
    const auto name_root = vm.ProtectReferences(std::array{name});
    const auto component = NewAndroidComponentName(vm, package, name);
    const auto component_root = vm.ProtectReferences(std::array{component});
    const auto service = GetLocalServiceInterface(vm, "package", "Landroid/content/pm/IPackageManager$Stub;",
                                                  "Landroid/content/pm/IPackageManager;");
    const auto info = CallAndroidMethod(vm, service, "getActivityInfo",
                                        "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
                                        {V::Ref(component), V::Int(0), V::Int(0)})
                          .ref;
    const auto info_root = vm.ProtectReferences(std::array{info});
    const auto token = NewPlatformObject(vm, "Landroid/os/Binder;", "()V", {});
    const auto token_root = vm.ProtectReferences(std::array{token});
    Record r;
    r.token = token;
    r.intent = cmd.intent;
    r.info = info;
    r.component = component;
    r.descriptor = cmd.descriptor;
    r.component_name = cmd.component;
    r.task = task;
    r.request = cmd.request_code;
    r.caller = cmd.owner;
    r.result_who = cmd.result_who;
    r.mode = cmd.launch_mode;
    r.fullscreen = ReadActivityWindowStyle(vm, context, component, info).fullscreen;
    if (const auto* declared =
            loader::FindAndroidManifestActivityComponent(context->activity_components, cmd.component))
        r.orientation = declared->screen_orientation;
    if (s.host_closing) return;
    if (s.stack.size() >= 32)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "Activity stack budget exhausted"};
    if (r.request >= 0) {
        const auto* caller = Find(s, r.caller);
        if (!caller || caller->finishing || caller->destroying) {
            r.request = -1;
            r.result_who.reset();
        }
    }
    context->requested_activity_orientation.store(r.orientation);
    s.stack.push_back(std::move(r));
    SetRomApplicationVisibility(vm, context, token, true);
    EnsureVisibility(vm, context, s);
    if (!Find(s, token)) return;
    const auto resources = [&] {
        dx::IntrinsicContext call{vm, token, {}};
        return ResourceObject(call, context, false);
    }();
    if (!s.configuration.IsValid()) {
        const auto initial =
            CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
        const auto initial_root = vm.ProtectReferences(std::array{initial});
        const auto snapshot = NewPlatformObject(vm, "Landroid/content/res/Configuration;",
                                                "(Landroid/content/res/Configuration;)V", {V::Ref(initial)});
        if (!s.configuration.IsValid()) s.configuration = snapshot;
    }
    const auto compat_type = vm.Linker().ResolveDescriptor("Landroid/content/res/CompatibilityInfo;");
    const auto initialized = vm.EnsureClassInitialized(compat_type);
    if (initialized.exception.IsValid()) throw dx::VmJavaThrow{"", "", initialized.exception};
    const auto field = vm.Linker().FindFieldRecursive(compat_type, "DEFAULT_COMPATIBILITY_INFO",
                                                      "Landroid/content/res/CompatibilityInfo;");
    const auto compat = Ref{vm.Linker().Class(compat_type).static_storage[vm.Linker().Field(*field).slot]};
    auto* launched = Find(s, token);
    if (!launched || launched->finishing || launched->destroying || !launched->launching || s.host_closing) return;
    const auto config = s.configuration;
    launched->configuration = config;
    const bool paused = s.suspended || launched != &s.stack.back() || s.background_tasks.contains(task);
    Send(
        vm, s, "scheduleLaunchActivity",
        "(Landroid/content/Intent;Landroid/os/IBinder;ILandroid/content/pm/ActivityInfo;Landroid/content/res/Configuration;Landroid/content/res/CompatibilityInfo;ILandroid/os/Bundle;Ljava/util/List;Ljava/util/List;ZZLjava/lang/String;Landroid/os/ParcelFileDescriptor;Z)V",
        {V::Ref(cmd.intent), V::Ref(token), V::Int(task), V::Ref(info), V::Ref(config), V::Ref(compat), V::Int(2), null,
         null, null, V::Int(paused), V::Int(1), null, null, V::Int(0)});
}

// Only Activity orientation requests change the running logical display. Density and
// user-selected pixel dimensions have no live frontend editing entry point.
void ApplyOrientation(dx::Interpreter& vm, const Context& context) {
    auto& s = Activities(context);
    if (s.stack.empty() || s.host_closing || s.stack.back().launching || s.stack.back().pausing) return;
    const auto token = s.stack.back().token;
    const auto orientation = s.stack.back().orientation;
    const auto previous = s.configuration;
    const auto refs = vm.ProtectReferences(std::array{token, previous});
    const bool portrait = orientation == 1 || orientation == 7 || orientation == 9 || orientation == 12;
    const bool landscape = orientation == 0 || orientation == 6 || orientation == 8 || orientation == 11;
    const bool resize = (portrait || landscape) && context->surface_width != context->surface_height &&
                        portrait != (context->surface_width < context->surface_height);
    auto& display = context->device_state.display;
    const auto rotation = GuestDisplayRotation(context->surface_width, context->surface_height, orientation);
    const bool rotated = display.rotation != rotation;
    if (!resize && !rotated) return;
    Ref config;
    if (resize) {
        config = NewPlatformObject(vm, "Landroid/content/res/Configuration;", "(Landroid/content/res/Configuration;)V",
                                   {V::Ref(s.configuration)});
        if (s.stack.empty() || s.stack.back().token != token || s.stack.back().orientation != orientation ||
            s.host_closing || s.configuration != previous || s.stack.back().pausing || s.stack.back().launching)
            return;
        std::swap(context->surface_width, context->surface_height);
        std::swap(WindowField(vm, config, "screenWidthDp", "I"), WindowField(vm, config, "screenHeightDp", "I"));
        WindowField(vm, config, "orientation", "I") = {portrait ? 1U : 2U, dx::SlotTag::cat1};
        WindowField(vm, config, "seq", "I") = {static_cast<unsigned>(++s.configuration_sequence), dx::SlotTag::cat1};
        s.configuration = config;
    }
    const auto root = vm.ProtectReferences(std::array{config});
    if (resize) {
        ResizeRomDisplay(vm, context);
        if (s.configuration != config) return;
    }
    display.rotation = rotation;
    context->display_rotation_for_input.store(rotation);
    // Invalidate DisplayManagerGlobal before ResourcesManager fetches new metrics.
    if (const auto callback = context->singletons.find("display_callback"); callback != context->singletons.end())
        static_cast<void>(CallAndroidMethod(vm, callback->second, "onDisplayEvent", "(II)V", {V::Int(0), V::Int(2)}));
    // API19 WMS updates DisplayInfo before watchers, then sends the new Configuration.
    if (rotated) {
        std::vector<Ref> callbacks;
        for (const auto& watcher : display.watchers)
            callbacks.push_back(watcher.callback);
        const auto roots = vm.ProtectReferences(callbacks);
        for (auto it = callbacks.rbegin(); it != callbacks.rend(); ++it) {
            if (display.rotation != rotation) break;
            static_cast<void>(CallAndroidMethod(vm, *it, "onRotationChanged", "(I)V", {V::Int(rotation)}));
        }
    }
    if (s.configuration != config || !resize) return;  // A 180-degree flip has no Configuration fields to change.
    Send(vm, s, "scheduleConfigurationChanged", "(Landroid/content/res/Configuration;)V", {V::Ref(config)});
    const auto tokens = Tokens(s);
    const auto roots = vm.ProtectReferences(tokens);
    for (const auto item : tokens)
        EnsureConfiguration(vm, s, item);
}

void Drain(dx::Interpreter& vm, const Context& context) {
    auto& s = Activities(context);
    if (s.pending.empty() || s.host_closing || s.suspended || s.external_cover) return;
    if (!s.stack.empty() && (s.stack.back().launching || s.stack.back().pausing)) return;
    if (!s.stack.empty() && s.stack.back().resumed) {
        Pause(vm, s, s.stack.back().token);
        return;
    }
    const auto cmd = s.pending.front();
    s.pending.pop_front();
    Launch(vm, context, cmd);
}

void DeliverExternalResults(dx::Interpreter& vm, RomActivityState& s, std::int64_t now, bool before_cover) {
    while (s.external_cover && !s.external_results.empty()) {
        const auto& next = s.external_results.front();
        if (next.ready_at > now || (before_cover && !next.cancel_before_cover)) return;
        auto result = std::move(s.external_results.front().result);
        s.external_results.pop_front();
        Result(vm, s, std::move(result), true);
    }
}

void RunExternalActivityTimer(dx::Interpreter& vm, const Context& context, RomActivityState& s) {
    if (s.host_closing || context->process_stopping) return;
    const auto now = context->UptimeMillis();
    if (!s.external_cover) {
        if (s.external_results.empty() || s.external_results.front().ready_at > now) return;
        s.external_cover = true;
        DeliverExternalResults(vm, s, now, true);
        AdvanceExternalCover(vm, context, s);
        if (s.external_cover) SetRomApplicationCovered(vm, context, true);
        return;
    }
    if (!s.external_cover_deadline || *s.external_cover_deadline > now) return;
    if (!ExternalCoverCanClose(s)) {
        s.external_cover_deadline.reset();
        AdvanceExternalCover(vm, context, s);
        return;
    }
    DeliverExternalResults(vm, s, now, false);
    if (!s.external_cover) return;
    s.external_cover_deadline.reset();
    s.external_cover = false;
    if (!s.suspended) {
        if (s.pending.empty())
            Resume(vm, context, s);
        else
            Drain(vm, context);
    }
    SetRomApplicationCovered(vm, context, false);
}
}  // namespace

[[noreturn]] void StopLocalApplication(dx::Interpreter& vm, const Context& context) {
    auto& s = Activities(context);
    const ActivityLock lock(vm, s);
    ClearExternalActivity(s);
    context->exit_requested = true;
    vm.Exit(0);
}

void SetRomApplicationThread(const Context& context, Ref thread) {
    Activities(context).application_thread = thread;
}

void VisitRomActivityRoots(const DexVmAndroidContext& context, const dx::VmRootVisitor& visit) {
    if (!context.rom_activities) return;
    const auto root = [&](Ref ref) {
        if (ref.IsValid()) visit(ref);
    };
    const auto& s = *context.rom_activities;
    root(s.monitor);
    root(s.application_thread);
    root(s.configuration);
    for (const auto& r : s.stack)
        for (const auto ref : {r.token, r.intent, r.info, r.component, r.caller, r.result_data, r.configuration})
            root(ref);
    for (const auto& cmd : s.pending) {
        root(cmd.owner);
        root(cmd.intent);
    }
    for (const auto& item : s.external_results) {
        root(item.result.caller);
        root(item.result.result_data);
    }
}

void StartRomLauncher(dx::Interpreter& vm, const Context& context, const std::string& descriptor,
                      const std::string& component) {
    const dx::VmExecutionLockScope execution(vm.ExecutionLock());
    const ActivityLock lock(vm, Activities(context));
    const auto action = vm.NewStringUtf8("android.intent.action.MAIN");
    const auto action_root = vm.ProtectReferences(std::array{action});
    const auto intent = NewPlatformObject(vm, "Landroid/content/Intent;", "(Ljava/lang/String;)V", {V::Ref(action)});
    const auto intent_root = vm.ProtectReferences(std::array{intent});
    const auto category = vm.NewStringUtf8("android.intent.category.LAUNCHER");
    static_cast<void>(CallAndroidMethod(vm, intent, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;",
                                        {V::Ref(category)}));
    const auto package = vm.NewStringUtf8(context->package_name);
    const auto package_root = vm.ProtectReferences(std::array{package});
    const auto name = vm.NewStringUtf8(component);
    const auto component_name = NewAndroidComponentName(vm, package, name);
    const auto component_root = vm.ProtectReferences(std::array{component_name});
    static_cast<void>(CallAndroidMethod(vm, intent, "setComponent",
                                        "(Landroid/content/ComponentName;)Landroid/content/Intent;",
                                        {V::Ref(component_name)}));
    static_cast<void>(CallAndroidMethod(vm, intent, "addFlags", "(I)Landroid/content/Intent;", {V::Int(0x10000000)}));
    DexVmAndroidContext::ActivityCommand launch;
    launch.intent = intent;
    launch.descriptor = descriptor;
    launch.component = component;
    if (const auto* declared = loader::FindAndroidManifestActivityComponent(context->activity_components, component))
        launch.launch_mode = declared->launch_mode;
    Launch(vm, context, launch);
}

void RequestRomActivitySuspend(dx::Interpreter& vm, const Context& context, bool suspend) {
    const dx::VmExecutionLockScope execution(vm.ExecutionLock());
    auto& s = Activities(context);
    const ActivityLock lock(vm, s);
    if (s.suspended == suspend || (!suspend && s.host_closing)) return;
    s.suspended = suspend;
    if (suspend) {
        const auto tokens = Tokens(s);
        const auto roots = vm.ProtectReferences(tokens);
        for (const auto token : tokens) {
            if (!s.suspended) return;
            auto* r = Find(s, token);
            if (!r || r->destroying) continue;
            if (r->resumed || r->launching || r->pausing) {
                r->suspend_stop_required = true;
                Pause(vm, s, token);
            }
        }
        if (!s.suspended) return;
        EnsureVisibility(vm, context, s);
        for (const auto token : tokens) {
            if (!s.suspended) return;
            const auto* r = Find(s, token);
            if (r && !r->resumed && !r->launching && !r->pausing) Stop(vm, context, s, token);
        }
    } else if (s.external_cover || s.pending.empty()) {
        Resume(vm, context, s);
    } else {
        Drain(vm, context);
    }
}

void AddRomActivityMethods(dx::IntrinsicClassBuilder& b, const Context& context) {
    b.VirtualMethod(
        "startActivity",
        "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;)I",
        [context](dx::IntrinsicContext& c) {
            const ActivityLock lock(c.vm, Activities(context));
            auto& s = Activities(context);
            if (s.host_closing || context->process_stopping)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "process is stopping"};
            for (const auto& [unsupported, message] :
                 std::array{std::pair{c.arguments[7].AsInt() != 0, "Activity startFlags are not supported"},
                            std::pair{c.arguments[8].ref.IsValid(), "Activity profileFile is not supported"},
                            std::pair{c.arguments[9].ref.IsValid(), "Activity profileFd is not supported"}}) {
                if (!unsupported) continue;
                if (auto* ledger = c.vm.Ledger()) ledger->RecordUnimplemented("dexvm.activity_result", 0);
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", message};
            }
            if (c.arguments[10].ref.IsValid()) RecordUiDegraded(c.vm, "Activity start transition animation");
            const std::array args{c.arguments[2]};
            dx::IntrinsicContext resolve{c.vm, c.arguments[4].ref, args};
            auto cmd = ResolveAndroidActivity(resolve, context, c.arguments[6].AsInt(), c.arguments[3].ref);
            if (cmd) {
                const auto intent_root = c.vm.ProtectReferences(std::array{cmd->intent});
                if (const auto who = c.arguments[5].ref; who.IsValid()) cmd->result_who = c.vm.StringUtf8(who);
                const auto flags =
                    cmd->request_code >= 0 ? CallAndroidMethod(c.vm, cmd->intent, "getFlags", "()I").AsInt() : 0;
                const auto* source = Find(s, cmd->owner);
                cmd->isolated_source = source ? source->mode == 3 : !s.stack.empty() && s.stack.back().mode == 3;
                if (!cmd->package_affinity &&
                    (cmd->launch_mode == 2 || (cmd->isolated_source && cmd->launch_mode != 3))) {
                    if (auto* ledger = c.vm.Ledger()) ledger->RecordUnimplemented("dexvm.activity_result", 0);
                    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "Activity custom affinity"};
                }
                if (cmd->request_code >= 0) {
                    const bool receiver = source && !source->finishing;
                    if (!receiver || cmd->launch_mode > 1 || cmd->isolated_source || (flags & kNewTask)) {
                        if (receiver) {
                            Record cancel;
                            cancel.caller = cmd->owner;
                            cancel.request = cmd->request_code;
                            cancel.result_who = cmd->result_who;
                            Result(c.vm, s, cancel);
                            if (auto* logger = c.vm.Log())
                                logger->Write(base::LogLevel::warn, "runtime.android.activity_result",
                                              "New task launch cancels Activity result", {},
                                              {{"component", cmd->component},
                                               {"requestCode", std::to_string(cmd->request_code)}});
                        }
                        cmd->request_code = -1;
                        cmd->result_who.reset();
                    }
                }
                if (s.host_closing || context->process_stopping) return V::Int(0);
                if (s.pending.size() >= 32)
                    throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "Activity command budget exhausted"};
                s.pending.push_back(*cmd);
                Drain(c.vm, context);
            } else if (c.arguments[6].AsInt() >= 0) {
                const auto flags = CallAndroidMethod(c.vm, c.arguments[2].ref, "getFlags", "()I").AsInt();
                PostExternalActivityResult(c, context, Ref{}, flags);
            }
            return V::Int(0);
        });
    b.VirtualMethod(
        "startActivityIntentSender",
        "(Landroid/app/IApplicationThread;Landroid/content/IntentSender;Landroid/content/Intent;Ljava/lang/String;"
        "Landroid/os/IBinder;Ljava/lang/String;IIILandroid/os/Bundle;)I",
        [context](dx::IntrinsicContext& c) {
            const ActivityLock lock(c.vm, Activities(context));
            auto& s = Activities(context);
            if (s.host_closing || context->process_stopping)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "process is stopping"};
            const auto sender = dx::IntrinsicCall(c).NonNullRef(1, "intent");
            const auto target = CallAndroidMethod(c.vm, sender, "getTarget", "()Landroid/content/IIntentSender;").ref;
            const auto found = context->pending_intents.find(target.Value());
            if (found == context->pending_intents.end())
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Bad PendingIntent object"};
            if (found->second.canceled) return V::Int(-6);  // ActivityManager.START_CANCELED
            // Only Play Store / GMS screens (purchase, account picker) are launched this way.
            if (!IsGooglePlayPackage(found->second.creator_package)) {
                if (auto* ledger = c.vm.Ledger()) ledger->RecordUnimplemented("dexvm.pending_intent", 0);
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                      "startIntentSender supports only Play Store and Play services screens"};
            }
            if (c.arguments[9].ref.IsValid()) RecordUiDegraded(c.vm, "Activity start transition animation");
            const auto record = found->second;
            const auto intent_root = c.vm.ProtectReferences(std::array{record.intent});
            const auto flags =
                c.arguments[6].AsInt() >= 0 ? CallAndroidMethod(c.vm, record.intent, "getFlags", "()I").AsInt() : 0;
            const auto data = CancelGooglePlayActivity(c.vm, context, record, c.arguments[6].AsInt());
            const auto mask = c.arguments[7].AsInt();
            PostExternalActivityResult(c, context, data, (flags & ~mask) | (c.arguments[8].AsInt() & mask));
            return V::Int(0);
        });
    b.VirtualMethod("finishActivity", "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
                    [context](dx::IntrinsicContext& c) {
                        const ActivityLock lock(c.vm, Activities(context));
                        auto& s = Activities(context);
                        auto* r = Find(s, c.arguments[0].ref);
                        if (!r || r->finishing) return V::Int(0);
                        r->finishing = true;
                        r->result = c.arguments[1].AsInt();
                        r->result_data = c.arguments[2].ref;
                        EnsureVisibility(c.vm, context, s);
                        Finish(c.vm, context, s, c.arguments[0].ref);
                        return V::Int(1);
                    });
    b.VirtualMethod("activityResumed", "(Landroid/os/IBinder;)V", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        if (auto* r = Find(s, c.arguments[0].ref); r && !r->destroying && !r->pausing) {
            r->resumed = true;
            r->paused = false;
            r->stopped = false;
            r->stopping = false;
            r->launching = false;
        } else
            return V::Void();
        EnsureVisibility(c.vm, context, s);
        if (!s.external_cover) StopPaused(c.vm, context, s, c.arguments[0].ref);
        if (auto* r = Find(s, c.arguments[0].ref);
            r && r->resumed &&
            (r->finishing || s.suspended || (!s.external_cover && !s.pending.empty()) ||
             s.background_tasks.contains(r->task)))
            Pause(c.vm, s, c.arguments[0].ref);
        AdvanceExternalCover(c.vm, context, s);
        UpdateForeground(c.vm, context, s);
        return V::Void();
    });
    b.VirtualMethod("activityPaused", "(Landroid/os/IBinder;)V", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        if (auto* r = Find(s, c.arguments[0].ref); r && !r->destroying) {
            r->paused = true;
            r->resumed = false;
            r->pausing = false;
            r->launching = false;
            if (r->finishing || s.suspended || r->suspend_stop_required || s.background_tasks.contains(r->task)) {
                const auto token = c.arguments[0].ref;
                Stop(c.vm, context, s, token);
                r = Find(s, token);
                if (r && !r->pausing && !r->resumed) {
                    r->suspend_stop_required = false;
                    if (r->finishing) Destroy(c.vm, context, s, token);
                }
            }
        }
        AdvanceExternalCover(c.vm, context, s);
        Drain(c.vm, context);
        if (s.pending.empty()) Resume(c.vm, context, s);
        return V::Void();
    });
    b.VirtualMethod("activityStopped",
                    "(Landroid/os/IBinder;Landroid/os/Bundle;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V",
                    [context](dx::IntrinsicContext& c) {
                        const ActivityLock lock(c.vm, Activities(context));
                        if (auto* r = Find(Activities(context), c.arguments[0].ref)) {
                            if (!r->resumed) r->stopped = true;
                            r->stopping = false;
                        }
                        return V::Void();
                    });
    b.VirtualMethod("activityIdle", "(Landroid/os/IBinder;Landroid/content/res/Configuration;Z)V",
                    [context](dx::IntrinsicContext& c) {
                        const ActivityLock lock(c.vm, Activities(context));
                        auto& s = Activities(context);
                        if (auto* r = Find(s, c.arguments[0].ref); r && !r->destroying) {
                            const bool completed_launch = r->launching && !r->pausing && !r->paused && !r->stopped &&
                                                          !r->finishing && r->token == s.stack.back().token;
                            r->idle = true;
                            r->launching = false;
                            if (completed_launch && !s.suspended && !s.background_tasks.contains(r->task)) {
                                r->resumed = true;
                            }
                            EnsureVisibility(c.vm, context, s);
                            r = Find(s, c.arguments[0].ref);
                            if (r && !r->destroying && !r->pausing &&
                                (s.suspended || s.background_tasks.contains(r->task))) {
                                if (r->resumed)
                                    Pause(c.vm, s, c.arguments[0].ref);
                                else
                                    Stop(c.vm, context, s, c.arguments[0].ref);
                            }
                        }
                        if (!s.external_cover) StopPaused(c.vm, context, s, c.arguments[0].ref);
                        AdvanceExternalCover(c.vm, context, s);
                        Drain(c.vm, context);
                        UpdateForeground(c.vm, context, s);
                        return V::Void();
                    });
    b.VirtualMethod("activityDestroyed", "(Landroid/os/IBinder;)V", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        if (!std::erase_if(s.stack, [&](const auto& r) { return r.token == c.arguments[0].ref; })) return V::Void();
        EnsureVisibility(c.vm, context, s);
        if (s.stack.empty() && s.pending.empty()) {
            ClearExternalActivity(s);
            SetRomApplicationCovered(c.vm, context, false);
            s.exit_requested = true;
            context->exit_requested.store(true);
        } else if (!s.stack.empty()) {
            context->requested_activity_orientation.store(s.stack.back().orientation);
            Resume(c.vm, context, s);
        }
        AdvanceExternalCover(c.vm, context, s);
        Drain(c.vm, context);
        UpdateForeground(c.vm, context, s);
        return V::Void();
    });
    b.VirtualMethod("getTaskForActivity", "(Landroid/os/IBinder;Z)I", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        const auto* r = Find(s, c.arguments[0].ref);
        if (!r) return V::Int(-1);
        const auto first =
            std::ranges::find_if(s.stack, [&](const auto& item) { return item.task == r->task && !item.destroying; });
        return V::Int(c.arguments[1].AsInt() && (first == s.stack.end() || first->token != r->token) ? -1 : r->task);
    });
    b.VirtualMethod("isTopOfTask", "(Landroid/os/IBinder;)Z", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        const auto* r = Find(s, c.arguments[0].ref);
        if (!r) return V::Int(0);
        const auto top = std::find_if(s.stack.rbegin(), s.stack.rend(),
                                      [&](const auto& item) { return item.task == r->task && !item.destroying; });
        return V::Int(top != s.stack.rend() && top->token == r->token);
    });
    b.VirtualMethod("getRequestedOrientation", "(Landroid/os/IBinder;)I", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        const auto* r = Find(Activities(context), c.arguments[0].ref);
        return V::Int(r ? r->orientation : -1);
    });
    b.VirtualMethod("willActivityBeVisible", "(Landroid/os/IBinder;)Z", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        const auto* r = Find(s, c.arguments[0].ref);
        if (!r || r->finishing || r->destroying || s.suspended || s.host_closing ||
            s.background_tasks.contains(r->task))
            return V::Int(0);
        // API19: only fullscreen Activities above the caller occlude it, including queued starts.
        std::vector<Ref> intents;
        for (const auto& cmd : s.pending)
            if (cmd.launch_mode == 0 || cmd.descriptor != r->descriptor) intents.push_back(cmd.intent);
        const auto roots = c.vm.ProtectReferences(intents);
        for (const auto intent : intents) {
            const auto component =
                CallAndroidMethod(c.vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
            const auto root = c.vm.ProtectReferences(std::array{component});
            if (ReadActivityWindowStyle(c.vm, context, component).fullscreen) return V::Int(0);
        }
        r = Find(s, c.arguments[0].ref);
        if (!r || r->finishing || r->destroying || s.suspended || s.host_closing ||
            s.background_tasks.contains(r->task))
            return V::Int(0);
        for (auto it = s.stack.rbegin(); it != s.stack.rend() && it->token != r->token; ++it)
            if (!it->finishing && it->fullscreen && !s.background_tasks.contains(it->task)) return V::Int(0);
        return V::Int(1);
    });
    b.VirtualMethod("setRequestedOrientation", "(Landroid/os/IBinder;I)V", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        if (auto* r = Find(s, c.arguments[0].ref)) {
            r->orientation = c.arguments[1].AsInt();
            if (r == &s.stack.back()) context->requested_activity_orientation.store(r->orientation);
        }
        return V::Void();
    });
    b.VirtualMethod("overridePendingTransition", "(Landroid/os/IBinder;Ljava/lang/String;II)V",
                    [](dx::IntrinsicContext&) { return V::Void(); });
    b.VirtualMethod("moveActivityTaskToBack", "(Landroid/os/IBinder;Z)Z", [context](dx::IntrinsicContext& c) {
        const ActivityLock lock(c.vm, Activities(context));
        auto& s = Activities(context);
        auto* r = Find(s, c.arguments[0].ref);
        if (!r) return V::Int(0);
        const int task = r->task;
        const auto first = std::ranges::find_if(s.stack, [&](const auto& item) { return item.task == task; });
        if (!c.arguments[1].AsInt() && first->token != r->token) return V::Int(0);
        s.background_tasks.insert(task);
        EnsureVisibility(c.vm, context, s);
        if (!s.background_tasks.contains(task) || !Find(s, c.arguments[0].ref)) return V::Int(1);
        if (!s.stack.empty() && s.stack.back().task == task) {
            if (s.stack.back().resumed)
                Pause(c.vm, s, s.stack.back().token);
            else
                Stop(c.vm, context, s, s.stack.back().token);
        }
        if (!s.background_tasks.contains(task) || !Find(s, c.arguments[0].ref)) return V::Int(1);
        std::stable_partition(s.stack.begin(), s.stack.end(), [task](const auto& item) { return item.task == task; });
        if (!s.stack.empty() && s.stack.back().task != task) Resume(c.vm, context, s);
        return V::Int(1);
    });
    b.VirtualMethod(
        "getTasks", "(IILandroid/app/IThumbnailReceiver;)Ljava/util/List;", [context](dx::IntrinsicContext& c) {
            const ActivityLock lock(c.vm, Activities(context));
            auto& s = Activities(context);
            auto& vm = c.vm;
            if (c.arguments[1].AsInt() || c.arguments[2].ref.IsValid())
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "task flags and thumbnails"};
            const auto list = List(vm);
            const auto list_root = vm.ProtectReferences(std::array{list});
            std::set<int> seen;
            const auto tokens = Tokens(s);
            const auto token_roots = vm.ProtectReferences(tokens);
            for (const auto token : tokens | std::views::reverse) {
                if (static_cast<int>(seen.size()) >= c.arguments[0].AsInt()) break;
                const auto info = NewPlatformObject(vm, "Landroid/app/ActivityManager$RunningTaskInfo;", "()V", {});
                const auto info_root = vm.ProtectReferences(std::array{info});
                const auto* i = Find(s, token);
                if (!i || i->destroying || !seen.insert(i->task).second) continue;
                const auto first =
                    std::ranges::find_if(s.stack, [&](const auto& r) { return r.task == i->task && !r.destroying; });

                const auto count = static_cast<unsigned>(
                    std::ranges::count_if(s.stack, [&](const auto& r) { return r.task == i->task && !r.destroying; }));
                WindowField(vm, info, "id", "I") = {static_cast<unsigned>(i->task), dx::SlotTag::cat1};
                WindowField(vm, info, "baseActivity", "Landroid/content/ComponentName;") = {first->component.Value(),
                                                                                            dx::SlotTag::ref};
                WindowField(vm, info, "topActivity", "Landroid/content/ComponentName;") = {i->component.Value(),
                                                                                           dx::SlotTag::ref};
                WindowField(vm, info, "numActivities", "I") = {count, dx::SlotTag::cat1};
                WindowField(vm, info, "numRunning", "I") = {count, dx::SlotTag::cat1};
                Append(vm, list, info);
            }
            return V::Ref(list);
        });
    b.VirtualMethod("getRecentTasks", "(III)Ljava/util/List;", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        RequireServicePermission(context, "GET_TASKS");
        if (call.arguments[2].AsInt() != 0)
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Recent tasks outside current user"};
        auto& vm = call.vm;
        auto& state = Activities(context);
        const auto list = List(vm);
        const auto root = vm.ProtectReferences(std::array{list});
        std::set<int> seen;
        const auto tokens = Tokens(state);
        const auto token_roots = vm.ProtectReferences(tokens);
        for (const auto token : tokens | std::views::reverse) {
            if (static_cast<int>(seen.size()) >= call.arguments[0].AsInt()) break;
            const auto info = NewPlatformObject(vm, "Landroid/app/ActivityManager$RecentTaskInfo;", "()V", {});
            const auto info_root = vm.ProtectReferences(std::array{info});
            const auto* it = Find(state, token);
            if (!it || it->destroying || !seen.insert(it->task).second) continue;
            const auto base = std::ranges::find_if(
                state.stack, [&](const auto& record) { return record.task == it->task && !record.destroying; });

            const auto id = static_cast<unsigned>(it->task);
            WindowField(vm, info, "id", "I") = {id, dx::SlotTag::cat1};
            WindowField(vm, info, "persistentId", "I") = {id, dx::SlotTag::cat1};
            const auto base_intent = base->intent;
            const auto intent_root = vm.ProtectReferences(std::array{base_intent});
            const auto intent =
                NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V", {V::Ref(base_intent)});
            WindowField(vm, info, "baseIntent", "Landroid/content/Intent;") = {intent.Value(), dx::SlotTag::ref};
            Append(vm, list, info);
        }
        return V::Ref(list);
    });
    b.VirtualMethod("getActivityClassForToken", "(Landroid/os/IBinder;)Landroid/content/ComponentName;",
                    [context](dx::IntrinsicContext& call) {
                        const ActivityLock lock(call.vm, Activities(context));
                        const auto* record = Find(Activities(context), call.arguments[0].ref);
                        return V::Ref(record ? record->component : dx::VmObjectRef{});
                    });
    b.VirtualMethod("getCallingActivity", "(Landroid/os/IBinder;)Landroid/content/ComponentName;",
                    [context](dx::IntrinsicContext& call) {
                        const ActivityLock lock(call.vm, Activities(context));
                        auto& state = Activities(context);
                        const auto* record = Find(state, call.arguments[0].ref);
                        const auto* caller = record && record->request >= 0 ? Find(state, record->caller) : nullptr;
                        return V::Ref(caller ? caller->component : dx::VmObjectRef{});
                    });
    b.VirtualMethod("getCallingPackage", "(Landroid/os/IBinder;)Ljava/lang/String;",
                    [context](dx::IntrinsicContext& call) {
                        const ActivityLock lock(call.vm, Activities(context));
                        auto& state = Activities(context);
                        const auto* record = Find(state, call.arguments[0].ref);
                        return record && record->request >= 0 && Find(state, record->caller)
                                   ? MakeString(call, context->package_name)
                                   : V::Ref(dx::VmObjectRef{});
                    });
    for (const auto* name : {"getPackageForToken", "getLaunchedFromPackage"})
        b.VirtualMethod(name, "(Landroid/os/IBinder;)Ljava/lang/String;", [context](dx::IntrinsicContext& call) {
            const ActivityLock lock(call.vm, Activities(context));
            return Find(Activities(context), call.arguments[0].ref) ? MakeString(call, context->package_name)
                                                                    : V::Ref(dx::VmObjectRef{});
        });
    b.VirtualMethod("getLaunchedFromUid", "(Landroid/os/IBinder;)I", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        return V::Int(Find(Activities(context), call.arguments[0].ref) ? static_cast<int>(context->application_uid)
                                                                       : -1);
    });
    b.VirtualMethod("setImmersive", "(Landroid/os/IBinder;Z)V", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        auto* record = Find(Activities(context), call.arguments[0].ref);
        if (!record) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown activity token"};
        record->immersive = call.arguments[1].AsInt() != 0;
        return V::Void();
    });
    b.VirtualMethod("isImmersive", "(Landroid/os/IBinder;)Z", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        const auto* record = Find(Activities(context), call.arguments[0].ref);
        if (!record) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown activity token"};
        return V::Int(record->immersive);
    });
    b.VirtualMethod("isTopActivityImmersive", "()Z", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        const auto& stack = Activities(context).stack;
        return V::Int(!stack.empty() && stack.back().immersive);
    });
    b.VirtualMethod("targetTaskAffinityMatchesActivity", "(Landroid/os/IBinder;Ljava/lang/String;)Z",
                    [context](dx::IntrinsicContext& call) {
                        const ActivityLock lock(call.vm, Activities(context));
                        const auto* record = Find(Activities(context), call.arguments[0].ref);
                        if (!record || !call.arguments[1].ref.IsValid()) return V::Int(0);
                        const auto affinity = WindowField(call.vm, record->info, "taskAffinity", "Ljava/lang/String;");
                        const auto value = dx::VmObjectRef{affinity.bits};
                        return V::Int(value.IsValid() &&
                                      call.vm.StringUtf8(value) == call.vm.StringUtf8(call.arguments[1].ref));
                    });
    b.VirtualMethod("finishActivityAffinity", "(Landroid/os/IBinder;)Z", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        auto& state = Activities(context);
        const auto* target = Find(state, call.arguments[0].ref);
        if (!target || target->finishing) return V::Int(0);
        const auto affinity_of = [&](const auto& activity) {
            const auto value =
                dx::VmObjectRef{WindowField(call.vm, activity.info, "taskAffinity", "Ljava/lang/String;").bits};
            return value.IsValid() ? std::optional{call.vm.StringUtf8(value)} : std::nullopt;
        };
        const auto affinity = affinity_of(*target);
        std::vector<dx::VmObjectRef> tokens;
        auto index = static_cast<std::size_t>(target - state.stack.data());
        while (true) {
            const auto& record = state.stack[index];
            if (record.task != target->task || affinity_of(record) != affinity) break;
            tokens.push_back(record.token);
            if (index-- == 0) break;
        }
        const auto root = call.vm.ProtectReferences(tokens);
        for (const auto token : tokens)
            static_cast<void>(CallAndroidMethod(call.vm, call.receiver, "finishActivity",
                                                "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
                                                {V::Ref(token), V::Int(0), V::Ref(dx::VmObjectRef{})}));
        return V::Int(1);
    });
    b.VirtualMethod("finishSubActivity", "(Landroid/os/IBinder;Ljava/lang/String;I)V",
                    [context](dx::IntrinsicContext& call) {
                        const ActivityLock lock(call.vm, Activities(context));
                        const auto who = call.arguments[1].ref.IsValid()
                                             ? std::optional{call.vm.StringUtf8(call.arguments[1].ref)}
                                             : std::nullopt;
                        std::vector<dx::VmObjectRef> tokens;
                        for (const auto& record : Activities(context).stack)
                            if (record.caller == call.arguments[0].ref && record.request == call.arguments[2].AsInt() &&
                                record.result_who == who)
                                tokens.push_back(record.token);
                        const auto root = call.vm.ProtectReferences(tokens);
                        for (const auto token : tokens)
                            static_cast<void>(CallAndroidMethod(call.vm, call.receiver, "finishActivity",
                                                                "(Landroid/os/IBinder;ILandroid/content/Intent;)Z",
                                                                {V::Ref(token), V::Int(0), V::Ref(dx::VmObjectRef{})}));
                        return V::Void();
                    });
    for (const auto* name : {"moveTaskBackwards", "moveTaskToBack"}) {
        b.VirtualMethod(name, "(I)V", [context](dx::IntrinsicContext& call) {
            const ActivityLock lock(call.vm, Activities(context));
            RequireServicePermission(context, "REORDER_TASKS");
            auto& state = Activities(context);
            const auto task = call.arguments[0].AsInt();
            const auto record =
                std::ranges::find_if(state.stack, [task](const auto& entry) { return entry.task == task; });
            if (record != state.stack.end())
                static_cast<void>(CallAndroidMethod(call.vm, call.receiver, "moveActivityTaskToBack",
                                                    "(Landroid/os/IBinder;Z)Z", {V::Ref(record->token), V::Int(1)}));
            return V::Void();
        });
    }
    b.VirtualMethod("moveTaskToFront", "(IILandroid/os/Bundle;)V", [context](dx::IntrinsicContext& call) {
        const ActivityLock lock(call.vm, Activities(context));
        RequireServicePermission(context, "REORDER_TASKS");
        auto& state = Activities(context);
        const auto task = call.arguments[0].AsInt();
        if (std::ranges::none_of(state.stack, [task](const auto& record) { return record.task == task; }))
            return V::Void();
        if (state.stack.back().task != task && state.stack.back().resumed)
            Pause(call.vm, state, state.stack.back().token);
        if (state.host_closing ||
            std::ranges::none_of(state.stack, [task](const auto& r) { return r.task == task && !r.finishing; }))
            return V::Void();
        state.background_tasks.erase(task);
        std::stable_partition(state.stack.begin(), state.stack.end(),
                              [task](const auto& record) { return record.task != task; });
        Resume(call.vm, context, state);
        return V::Void();
    });
}

void PumpAndroidHostRequests(dx::Interpreter& vm, const Context& context) {
    PumpLocalDownloads(vm, context);
    std::deque<DexVmAndroidContext::HostActivityRequest> activities;
    std::deque<DexVmAndroidContext::HostTextEvent> text;
    bool media{};
    {
        std::scoped_lock lock(context->scheduler_mutex);
        activities.swap(context->host_activity_requests);
        text.swap(context->host_text_events);
        media = std::exchange(context->media_tick_pending, false);
    }
    using Kind = DexVmAndroidContext::HostActivityRequest::Kind;
    for (const auto& request : activities) {
        switch (request.kind) {
        case Kind::launch: StartRomLauncher(vm, context, request.descriptor, request.component); break;
        case Kind::suspend: RequestRomActivitySuspend(vm, context, true); break;
        case Kind::resume: RequestRomActivitySuspend(vm, context, false); break;
        case Kind::shutdown: {
            const ActivityLock lock(vm, Activities(context));
            auto& state = Activities(context);
            state.host_closing = true;
            state.pending.clear();
            RequestRomActivitySuspend(vm, context, true);
            ClearExternalActivity(state);
            SetRomApplicationCovered(vm, context, false);
            break;
        }
        }
    }
    {
        const ActivityLock lock(vm, Activities(context));
        ApplyOrientation(vm, context);
        const auto& state = Activities(context);
        if (state.host_closing) {
            context->activities_stopped_for_shutdown.store(std::ranges::all_of(state.stack, [](const Record& r) {
                return r.stopped && !r.stopping && !r.resumed && !r.pausing && !r.launching;
            }));
        }
    }
    for (const auto& event : text) {
        using TextKind = DexVmAndroidContext::HostTextEvent::Kind;
        if (event.kind == TextKind::enter)
            PerformRomInputEnter(vm, context);
        else
            CommitRomInputText(vm, context, vm.NewStringUtf8(event.text), event.kind == TextKind::composing);
    }
    if (media) {
        DispatchAndroidSurfaceStreamEvents(vm, *context);
        if (const auto error = PumpAndroidAudioTracks(vm, *context)) throw std::runtime_error(*error);
        if (const auto error = PumpVideoViews(vm, *context)) throw std::runtime_error(*error);
    }
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {
namespace {
void WakeMainQueueLocked(DexVmAndroidContext& context) {
    for (const auto& [_, queue] : context.message_queues)
        if (queue->context_token == 1U) queue->wake = true;
}
}  // namespace

void QueueAndroidActivityRequest(DexVmAndroidContext& context, DexVmAndroidContext::HostActivityRequest request) {
    {
        std::scoped_lock lock(context.scheduler_mutex);
        context.host_activity_requests.push_back(std::move(request));
        WakeMainQueueLocked(context);
    }
    NotifyAndroidScheduler(context);
}

namespace {
void QueueHostTextEvent(DexVmAndroidContext& context, DexVmAndroidContext::HostTextEvent event) {
    {
        std::scoped_lock lock(context.scheduler_mutex);
        if (context.host_text_events.size() >= 128U) throw std::length_error("host text input queue exhausted");
        context.host_text_events.push_back(std::move(event));
        WakeMainQueueLocked(context);
    }
    NotifyAndroidScheduler(context);
}
}  // namespace

void QueueAndroidTextEvent(DexVmAndroidContext& context, std::string text, bool composing) {
    using Kind = DexVmAndroidContext::HostTextEvent::Kind;
    QueueHostTextEvent(context, {composing ? Kind::composing : Kind::commit, std::move(text)});
}

void QueueAndroidTextEnter(DexVmAndroidContext& context) {
    QueueHostTextEvent(context, {DexVmAndroidContext::HostTextEvent::Kind::enter, {}});
}

void QueueAndroidMediaTick(DexVmAndroidContext& context) {
    {
        std::scoped_lock lock(context.scheduler_mutex);
        context.media_tick_pending = true;
        WakeMainQueueLocked(context);
    }
    NotifyAndroidScheduler(context);
}

namespace {
bool MainQueueIdleLocked(const DexVmAndroidContext& context) {
    const auto now = context.UptimeMillis();
    const auto queue = std::ranges::find_if(context.message_queues,
                                            [](const auto& entry) { return entry.second->context_token == 1U; });
    if (queue == context.message_queues.end() || !queue->second->idling || queue->second->wake ||
        now >= queue->second->poll_deadline_millis || now >= context.toast_deadline_millis.load())
        return false;
    return std::ranges::none_of(context.scheduled_work, [&](const auto& work) {
        return work.looper == context.main_looper && work.deadline_millis <= now;
    });
}
}  // namespace

bool AndroidMainQueueIdle(DexVmAndroidContext& context) {
    std::scoped_lock lock(context.scheduler_mutex);
    return MainQueueIdleLocked(context);
}

bool AndroidActivitiesStopped(dexvm::Interpreter& vm, const DexVmAndroidContext& context) {
    const dexvm::VmExecutionLockScope execution(vm.ExecutionLock());
    if (!context.rom_activities) return false;
    const android_intrinsics::ActivityLock lock(vm, *context.rom_activities);
    return context.rom_activities->suspended &&
           std::ranges::all_of(context.rom_activities->stack, [](const RomActivityState::Record& r) {
               return r.stopped && !r.stopping && !r.resumed && !r.pausing && !r.launching;
           });
}

bool TryBeginAndroidProcessStop(DexVmAndroidContext& context) {
    std::scoped_lock lock(context.scheduler_mutex);
    if (!context.activities_stopped_for_shutdown.load() || !MainQueueIdleLocked(context) || context.AlarmDue() ||
        context.UptimeMillis() >= context.serial_broadcast_deadline_millis.load())
        return false;
    context.process_stopping = true;
    return true;
}
}  // namespace ogplay::runtime

namespace ogplay::runtime::android_intrinsics {

namespace {
std::uint16_t ActivityFactSlot(dx::Interpreter& vm, dx::VmObjectRef object, const char* name, const char* type) {
    const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(object), name, type);
    if (!field) throw std::logic_error("ROM activity fact field is unavailable: " + std::string(name));
    return vm.Linker().Field(*field).slot;
}

dx::VmValue ActivityMemoryInfo(dx::IntrinsicContext& call, const Context& context) {
    const auto info = dx::IntrinsicCall(call).NonNullRef(0, "outInfo");
    if (!context->memory_snapshot) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.activity_memory_query", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "guest memory facts are not installed"};
    }
    const auto& memory = *context->memory_snapshot;
    const auto& policy = memory.pressure;
    constexpr std::uint64_t kBytesPerKiB = 1024;
    const auto available = memory.AvailableBytes();
    const auto threshold = policy.home_kb * kBytesPerKiB;
    const auto cached = policy.cached_kb * kBytesPerKiB;
    const auto slots = call.vm.Model().InstanceSlots(info);
    for (const auto& [name, value] : std::array{
             std::pair{"availMem", available},
             std::pair{"totalMem", memory.TotalBytes()},
             std::pair{"threshold", threshold},
             std::pair{"hiddenAppThreshold", cached},
             std::pair{"secondaryServerThreshold", policy.service_kb * kBytesPerKiB},
             std::pair{"visibleAppThreshold", policy.visible_kb * kBytesPerKiB},
             std::pair{"foregroundAppThreshold", policy.foreground_kb * kBytesPerKiB},
         }) {
        const auto slot = ActivityFactSlot(call.vm, info, name, "J");
        slots[slot] = {static_cast<std::uint32_t>(value), dx::SlotTag::wide_lo};
        slots[slot + 1U] = {static_cast<std::uint32_t>(value >> 32U), dx::SlotTag::wide_hi};
    }
    slots[ActivityFactSlot(call.vm, info, "lowMemory", "Z")] = {
        available < threshold + (cached - threshold) / 2U ? 1U : 0U, dx::SlotTag::cat1};
    return dx::VmValue::Void();
}

dx::VmValue RunningAppProcesses(dx::IntrinsicContext& call, const Context& context) {
    auto& vm = call.vm;
    const auto package = vm.NewStringUtf8(context->package_name);
    const auto package_root = vm.ProtectReferences(std::array{package});
    const auto packages = vm.Model().NewObjectArray(vm.Linker().ResolveDescriptor("[Ljava/lang/String;"),
                                                    vm.Linker().ResolveDescriptor("Ljava/lang/String;"), 1);
    const auto packages_root = vm.ProtectReferences(std::array{packages});
    vm.Model().SetObjectElement(packages, 0, package);
    const auto name =
        context->application_process_name.empty() ? package : vm.NewStringUtf8(context->application_process_name);
    const auto info = NewPlatformObject(
        vm, "Landroid/app/ActivityManager$RunningAppProcessInfo;", "(Ljava/lang/String;I[Ljava/lang/String;)V",
        {dx::VmValue::Ref(name), dx::VmValue::Int(kGuestProcessId), dx::VmValue::Ref(packages)});
    const auto info_root = vm.ProtectReferences(std::array{info});
    const ActivityLock lock(vm, Activities(context));
    const auto& stack = Activities(context).stack;
    const bool top = !stack.empty() && !stack.back().stopped;
    const bool visible = std::ranges::any_of(stack, [](const auto& activity) { return activity.visible; });
    const auto importance = top ? 100U : visible ? 200U : 400U;
    const auto slots = vm.Model().InstanceSlots(info);
    for (const auto& [field, value] : std::array{
             std::pair{"uid", context->application_uid},
             std::pair{"flags", stack.empty() ? 0U : 4U},
             std::pair{"importance", importance},
             std::pair{"lru", importance == 400U ? 1U : 0U},
         })
        slots[ActivityFactSlot(vm, info, field, "I")] = {value, dx::SlotTag::cat1};
    const auto list = NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
    static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
    return dx::VmValue::Ref(list);
}
}  // namespace

namespace {
struct ServiceTarget {
    const loader::AndroidManifestServiceComponent* declaration = nullptr;
    bool hostable = true;
};

ServiceTarget ResolveServiceTarget(dx::IntrinsicContext& call, const Context& context, dx::VmObjectRef intent,
                                   dx::VmObjectRef resolved_type, std::string_view method) {
    if (!context->service_inventory_known || !intent.IsValid()) return {};
    auto& vm = call.vm;
    auto selected = intent;
    auto component = CallAndroidMethod(vm, selected, "getComponent", "()Landroid/content/ComponentName;").ref;
    if (!component.IsValid()) {
        const auto selector = CallAndroidMethod(vm, selected, "getSelector", "()Landroid/content/Intent;").ref;
        if (selector.IsValid()) {
            selected = selector;
            component = CallAndroidMethod(vm, selected, "getComponent", "()Landroid/content/ComponentName;").ref;
        }
    }
    const loader::AndroidManifestServiceComponent* declaration = nullptr;
    if (component.IsValid()) {
        const auto package =
            vm.StringUtf8(CallAndroidMethod(vm, component, "getPackageName", "()Ljava/lang/String;").ref);
        if (package != context->package_name) return {};
        const auto name = vm.StringUtf8(CallAndroidMethod(vm, component, "getClassName", "()Ljava/lang/String;").ref);
        const auto found = std::find_if(context->service_components.rbegin(), context->service_components.rend(),
                                        [&](const auto& service) { return service.name == name; });
        if (found == context->service_components.rend()) return {};
        declaration = &*found;
    } else {
        // ActiveServices.retrieveServiceLocked uses STOCK_PM_FLAGS = GET_SHARED_LIBRARY_FILES.
        const auto matches = MatchInstalledServices(call, context, intent, resolved_type, 0x0400, method);
        if (matches.empty()) return {};
        declaration = &context->service_components[matches.front().component_index];
    }
    const auto& process =
        context->application_process_name.empty() ? context->package_name : context->application_process_name;
    return {declaration, (declaration->flags & 0x0002U) == 0 &&
                             (declaration->process_name.empty() || declaration->process_name == process)};
}

dx::VmObjectRef ServiceComponentName(dx::Interpreter& vm, const Context& context,
                                     const loader::AndroidManifestServiceComponent& declaration) {
    const auto package = vm.NewStringUtf8(context->package_name);
    const auto root = vm.ProtectReferences(std::array{package});
    return NewPlatformObject(vm, "Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                             {dx::VmValue::Ref(package), dx::VmValue::Ref(vm.NewStringUtf8(declaration.name))});
}

void RecordSecondaryProcessService(dx::Interpreter& vm, const std::string_view api,
                                   const loader::AndroidManifestServiceComponent& service) {
    if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented("dexvm.service_resolution", 0);
    if (auto* logger = vm.Log()) {
        logger->Write(base::LogLevel::warn, "runtime.service.secondary_process",
                      "service cannot be hosted in the application process", {},
                      {{"api", std::string(api)}, {"component", service.name}, {"process", service.process_name}},
                      {.mode = base::RateLimitMode::first_and_count});
    }
}

}  // namespace

std::optional<DexVmAndroidContext::ActivityCommand> ResolveAndroidActivity(dx::IntrinsicContext& call,
                                                                           const Context& context,
                                                                           const std::int32_t request_code,
                                                                           dx::VmObjectRef resolved_type) {
    if (context->process_stopping) throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "process is stopping"};
    const auto intent = call.arguments[0].ref;
    if (!intent.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "intent is null"};
    if (IsGooglePlayStoreIntent(call.vm, intent, true)) {
        if (!context->google_play)
            throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;", "Play Store is not installed"};
        const auto data = CallAndroidMethod(call.vm, intent, "getData", "()Landroid/net/Uri;").ref;
        const auto data_root = call.vm.ProtectReferences(std::array{data});
        const auto host_ref = CallAndroidMethod(call.vm, data, "getHost", "()Ljava/lang/String;").ref;
        const auto host = host_ref.IsValid() ? call.vm.StringUtf8(host_ref) : "";
        RecordGooglePlay(call.vm, "activity.play_store");
        if (auto* logger = call.vm.Log())
            logger->Write(base::LogLevel::info, "runtime.android.google_play", "ignored Play Store launch", {},
                          {{"kind", "play_store"}, {"scheme", "market"}, {"host", host}},
                          {.mode = base::RateLimitMode::first_and_count});
        return std::nullopt;
    }
    const auto unsupported = [&](const std::string& reason) -> void {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.activity_resolution", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", reason};
    };
    const auto component = CallAndroidMethod(call.vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
    const auto roots = call.vm.ProtectReferences(std::array{component});
    std::string component_name;
    std::string activity_class;
    if (component.IsValid()) {
        const auto package = CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref;
        if (call.vm.StringUtf8(package) != context->package_name) {
            const auto action = CallAndroidMethod(call.vm, intent, "getAction", "()Ljava/lang/String;").ref;
            const auto data = CallAndroidMethod(call.vm, intent, "getData", "()Landroid/net/Uri;").ref;
            const auto external_roots = call.vm.ProtectReferences(std::array{action, data});
            if (action.IsValid() && data.IsValid() && call.vm.StringUtf8(action) == "android.intent.action.VIEW") {
                const auto uri_text =
                    call.vm.StringUtf8(CallAndroidMethod(call.vm, data, "toString", "()Ljava/lang/String;").ref);
                const auto target = ParseDisabledWebTarget(uri_text);
                if (target.http_or_https) {
                    if (context->strict_webview_errors)
                        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                              "startActivity outside this package is not supported"};
                    LogDisabledWeb(call.vm, "external_browser", target);
                    return std::nullopt;
                }
            }
            if (!FindGooglePlaySystemPackage(context, call.vm.StringUtf8(package)))
                throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;",
                                      "No Activity found in package " + call.vm.StringUtf8(package)};
            unsupported("unsupported Play Activity component");
        }
        component_name =
            call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref);
        activity_class = component_name;
        if (context->activity_inventory_known) {
            const auto* declared =
                loader::FindAndroidManifestActivityComponent(context->activity_components, component_name);
            if (declared == nullptr || !IsPackageComponentEnabled(context, declared->name, declared->enabled)) {
                throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;",
                                      "No enabled Activity found for component " + component_name};
            }
            if (declared->target_activity) {
                const auto* target = loader::FindAndroidManifestActivityComponent(context->activity_components,
                                                                                  *declared->target_activity);
                if (target == nullptr || !IsPackageComponentEnabled(context, target->name, target->enabled))
                    throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;",
                                          "Activity alias target is not enabled: " + *declared->target_activity};
            }
            activity_class = declared->target_activity.value_or(declared->name);
        }
    } else {
        const auto data = CallAndroidMethod(call.vm, intent, "getData", "()Landroid/net/Uri;").ref;
        const auto type = CallAndroidMethod(call.vm, intent, "getType", "()Ljava/lang/String;").ref;
        const auto action = CallAndroidMethod(call.vm, intent, "getAction", "()Ljava/lang/String;").ref;
        const auto package_ref = CallAndroidMethod(call.vm, intent, "getPackage", "()Ljava/lang/String;").ref;
        const auto intent_roots = call.vm.ProtectReferences(std::array{data, type, action, package_ref});
        const auto target_package = package_ref.IsValid() ? call.vm.StringUtf8(package_ref) : "";
        if (!target_package.empty() && target_package != context->package_name) {
            if (target_package == kGooglePlayServicesPackage && action.IsValid() &&
                call.vm.StringUtf8(action) == "com.google.android.gms.auth.GOOGLE_SIGN_IN") {
                if (!context->google_play)
                    throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;",
                                          "Play services is not installed"};
                RecordGooglePlay(call.vm, "activity.play_services_sign_in");
                if (auto* logger = call.vm.Log())
                    logger->Write(base::LogLevel::info, "runtime.android.google_play", "user left Play activity", {},
                                  {{"kind", kPlayServicesSignIn}, {"request_code", std::to_string(request_code)}},
                                  {.mode = base::RateLimitMode::first_and_count});
                return std::nullopt;
            }
            if (FindGooglePlaySystemPackage(context, target_package)) unsupported("unsupported Play Activity action");
            throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;",
                                  "No Activity found in package " + target_package};
        }
        if (action.IsValid() && data.IsValid() && call.vm.StringUtf8(action) == "android.intent.action.VIEW") {
            const auto uri_text =
                call.vm.StringUtf8(CallAndroidMethod(call.vm, data, "toString", "()Ljava/lang/String;").ref);
            const auto target = ParseDisabledWebTarget(uri_text);
            if (target.http_or_https) {
                if (context->strict_webview_errors) unsupported("external browser launch is disabled");
                LogDisabledWeb(call.vm, "external_browser", target);
                return std::nullopt;
            }
        }
        if (!context->activity_inventory_known) unsupported("activity inventory is unavailable");
        const auto matches =
            MatchInstalledActivities(call.vm, context, intent, resolved_type.IsValid() ? resolved_type : type);
        const loader::AndroidManifestActivityComponent* selected = nullptr;
        for (const auto& match : matches) {
            const auto& candidate = context->activity_components[match.component_index];
            const auto* registered =
                loader::FindAndroidManifestActivityComponent(context->activity_components, candidate.name);
            if (!IsPackageComponentEnabled(context, registered->name, registered->enabled)) continue;
            if (registered->target_activity) {
                const auto* target = loader::FindAndroidManifestActivityComponent(context->activity_components,
                                                                                  *registered->target_activity);
                if (!target || !IsPackageComponentEnabled(context, target->name, target->enabled)) continue;
            }
            if (selected) unsupported("multiple matching activities require chooser resolution");
            selected = registered;
        }
        if (!selected) {
            const auto action_name = action.IsValid() ? call.vm.StringUtf8(action) : "";
            if (target_package.empty() && action_name == "android.intent.action.CHOOSER") {
                RecordUiDegraded(call.vm, "Activity chooser");
                if (auto* logger = call.vm.Log())
                    logger->Write(base::LogLevel::info, "runtime.android.activity", "ignored system chooser", {},
                                  {{"action", action_name}, {"request_code", std::to_string(request_code)}},
                                  {.mode = base::RateLimitMode::first_and_count});
                return std::nullopt;
            }
            throw dx::VmJavaThrow{"Landroid/content/ActivityNotFoundException;",
                                  "No Activity found for action " + action_name};
        }
        const auto& resolved = *selected;
        component_name = resolved.name;
        activity_class = resolved.target_activity.value_or(resolved.name);
        const auto package = call.vm.NewStringUtf8(context->package_name);
        const auto name = call.vm.NewStringUtf8(component_name);
        const auto resolved_component = NewAndroidComponentName(call.vm, package, name);
        const auto resolved_roots = call.vm.ProtectReferences(std::array{package, name, resolved_component});
        static_cast<void>(CallAndroidMethod(call.vm, intent, "setComponent",
                                            "(Landroid/content/ComponentName;)Landroid/content/Intent;",
                                            {dx::VmValue::Ref(resolved_component)}));
    }
    std::uint32_t launch_mode{};
    bool package_affinity = true;
    if (context->activity_inventory_known) {
        const auto* target = loader::FindAndroidManifestActivityComponent(context->activity_components, component_name);
        if (target != nullptr) {
            launch_mode = target->launch_mode;
            package_affinity = !target->task_affinity || *target->task_affinity == context->package_name;
        }
    }
    std::replace(activity_class.begin(), activity_class.end(), '.', '/');
    const auto type = call.vm.Linker().ResolveDescriptor("Landroid/content/Intent;");
    const auto copy = call.vm.NewIntrinsicInstance("Landroid/content/Intent;");
    const auto copy_roots = call.vm.ProtectReferences(std::array{copy});
    const auto constructor = call.vm.Linker().FindDirectMethod(type, "<init>", "(Landroid/content/Intent;)V");
    if (!constructor)
        throw dx::DexVmError(dx::DexVmErrorReason::unresolved_reference, "Intent copy constructor is missing");
    const auto copied = call.vm.Call(*constructor, std::array{dx::VmValue::Ref(copy), dx::VmValue::Ref(intent)});
    if (copied.exception.IsValid())
        throw dx::VmJavaThrow{call.vm.Linker().Class(copied.exception_class).descriptor, copied.exception_message,
                              copied.exception};
    return DexVmAndroidContext::ActivityCommand{
        call.receiver,   copy, "L" + activity_class + ";", component_name, std::nullopt, request_code, launch_mode,
        package_affinity};
}

Decl Declare_local_ExternalActivityTimer_Class(const Context& context) {
    auto builder =
        dx::IntrinsicClassBuilder::Class(kExternalActivityTimer, "Ljava/lang/Object;", {"Ljava/lang/Runnable;"});
    builder.Constructor("()V", [](dx::IntrinsicContext&) { return V::Void(); });
    builder.VirtualMethod("run", "()V", [context](dx::IntrinsicContext& call) {
        auto& s = Activities(context);
        const ActivityLock lock(call.vm, s);
        RunExternalActivityTimer(call.vm, context, s);
        return V::Void();
    });
    return std::move(builder).Build();
}

Decl Declare_local_ActivityService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalActivityService;",
                                                    "Landroid/app/ActivityManagerNative;");
    builder.VirtualMethod(
        "attachApplication", "(Landroid/app/IApplicationThread;)V", [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto thread = dx::IntrinsicCall(call).NonNullRef(0, "applicationThread");
            {
                const ActivityLock lock(vm, Activities(context));
                SetRomApplicationThread(context, thread);
            }
            const auto info = MakeApplicationInfo(call, context, true);
            const auto info_root = vm.ProtectReferences(std::array{info});
            const auto providers = ApplicationProviders(call, context, info);
            const auto providers_root = vm.ProtectReferences(std::array{providers});
            const auto resources = ResourceObject(call, context, false);
            const auto resources_root = vm.ProtectReferences(std::array{resources});
            const auto config =
                CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
            const auto config_root = vm.ProtectReferences(std::array{config});
            const auto compat_type = vm.Linker().ResolveDescriptor("Landroid/content/res/CompatibilityInfo;");
            const auto initialized = vm.EnsureClassInitialized(compat_type);
            if (initialized.exception.IsValid())
                throw dx::VmJavaThrow{vm.Linker().Class(initialized.exception_class).descriptor,
                                      initialized.exception_message, initialized.exception};
            const auto field = vm.Linker().FindFieldRecursive(compat_type, "DEFAULT_COMPATIBILITY_INFO",
                                                              "Landroid/content/res/CompatibilityInfo;");
            if (!field) throw std::logic_error("CompatibilityInfo default is unavailable");
            const auto compat =
                dx::VmObjectRef{vm.Linker().Class(compat_type).static_storage[vm.Linker().Field(*field).slot]};
            const auto process = vm.NewStringUtf8(
                context->application_process_name.empty() ? context->package_name : context->application_process_name);
            const auto null = dx::VmValue::Ref(dx::VmObjectRef{});
            const auto zero = dx::VmValue::Int(0);
            return CallAndroidMethod(
                vm, thread, "bindApplication",
                "(Ljava/lang/String;Landroid/content/pm/ApplicationInfo;Ljava/util/List;"
                "Landroid/content/ComponentName;Ljava/lang/String;Landroid/os/ParcelFileDescriptor;ZLandroid/os/Bundle;"
                "Landroid/app/IInstrumentationWatcher;Landroid/app/IUiAutomationConnection;IZZZ"
                "Landroid/content/res/Configuration;Landroid/content/res/CompatibilityInfo;Ljava/util/Map;Landroid/os/Bundle;)V",
                {dx::VmValue::Ref(process), dx::VmValue::Ref(info), dx::VmValue::Ref(providers), null, null, null, zero,
                 null, null, null, zero, zero, zero, zero, dx::VmValue::Ref(config), dx::VmValue::Ref(compat), null,
                 null});
        });
    builder.VirtualMethod(
        "getConfiguration", "()Landroid/content/res/Configuration;", [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto resources = ResourceObject(call, context, false);
            const auto configuration =
                CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
            return dx::VmValue::Ref(NewPlatformObject(vm, "Landroid/content/res/Configuration;",
                                                      "(Landroid/content/res/Configuration;)V",
                                                      {dx::VmValue::Ref(configuration)}));
        });
    builder.VirtualMethod("getMemoryInfo", "(Landroid/app/ActivityManager$MemoryInfo;)V",
                          [context](dx::IntrinsicContext& call) { return ActivityMemoryInfo(call, context); });
    builder.VirtualMethod("getRunningAppProcesses", "()Ljava/util/List;",
                          [context](dx::IntrinsicContext& call) { return RunningAppProcesses(call, context); });
    builder.VirtualMethod(
        "getDeviceConfigurationInfo", "()Landroid/content/pm/ConfigurationInfo;",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto resources = ResourceObject(call, context, false);
            const auto config =
                CallAndroidMethod(vm, resources, "getConfiguration", "()Landroid/content/res/Configuration;").ref;
            const auto config_root = vm.ProtectReferences(std::array{config});
            const auto info = NewPlatformObject(vm, "Landroid/content/pm/ConfigurationInfo;", "()V", {});
            const auto root = vm.ProtectReferences(std::array{info});
            const auto input = [&](const char* name) {
                return vm.Model().InstanceSlots(config)[ActivityFactSlot(vm, config, name, "I")].bits;
            };
            const auto set = [&](const char* name, std::uint32_t value) {
                vm.Model().InstanceSlots(info)[ActivityFactSlot(vm, info, name, "I")] = {value, dx::SlotTag::cat1};
            };
            const auto keyboard = input("keyboard"), navigation = input("navigation");
            set("reqTouchScreen", input("touchscreen"));
            set("reqKeyboardType", keyboard);
            set("reqNavigation", navigation);
            set("reqInputFeatures", (navigation == 2 || navigation == 3 ? 2U : 0U) | (keyboard > 1 ? 1U : 0U));
            set("reqGlEsVersion", kManagedGlesVersion);
            return dx::VmValue::Ref(info);
        });
    builder.VirtualMethod("checkPermission", "(Ljava/lang/String;II)I", [context](dx::IntrinsicContext& call) {
        const auto permission = call.arguments[0].ref;
        const auto same_process = call.arguments[1].AsInt() == kGuestProcessId &&
                                  static_cast<std::uint32_t>(call.arguments[2].AsInt()) == context->application_uid;
        return dx::VmValue::Int(
            permission.IsValid() && same_process && HoldsPermission(context, call.vm.StringUtf8(permission)) ? 0 : -1);
    });
    AddLocalActivityBindingMethods(builder, context);
    AddRomActivityMethods(builder, context);
    AddLocalProviderMethods(builder, context);
    AddLocalIntentSenderMethods(builder, context);
    for (const auto& [name, descriptor] : std::array{
             std::pair{"bindBackupAgent", "(Landroid/content/pm/ApplicationInfo;I)Z"},
             std::pair{"clearPendingBackup", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "BACKUP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"crashApplication", "(IILjava/lang/String;Ljava/lang/String;)V"},
             std::pair{"finishHeavyWeightApp", "()V"},
             std::pair{"forceStopPackage", "(Ljava/lang/String;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "FORCE_STOP_PACKAGES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"createStack", "(IIIF)I"},
             std::pair{"getStackBoxInfo", "(I)Landroid/app/ActivityManager$StackBoxInfo;"},
             std::pair{"getStackBoxes", "()Ljava/util/List;"},
             std::pair{"moveTaskToStack", "(IIZ)V"},
             std::pair{"resizeStackBox", "(IF)V"},
             std::pair{"setFocusedStack", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MANAGE_ACTIVITY_STACKS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"dumpHeap", "(Ljava/lang/String;IZLjava/lang/String;Landroid/os/ParcelFileDescriptor;)Z"},
             std::pair{"hang", "(Landroid/os/IBinder;Z)V"},
             std::pair{"performIdleMaintenance", "()V"},
             std::pair{"profileControl", "(Ljava/lang/String;IZLjava/lang/String;Landroid/os/ParcelFileDescriptor;I)Z"},
             std::pair{"registerProcessObserver", "(Landroid/app/IProcessObserver;)V"},
             std::pair{"restart", "()V"},
             std::pair{"setActivityController", "(Landroid/app/IActivityController;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_ACTIVITY_WATCHER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getAssistContextExtras", "(I)Landroid/os/Bundle;"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "GET_TOP_ACTIVITY_INFO");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getContentProviderExternal",
                       "(Ljava/lang/String;ILandroid/os/IBinder;)Landroid/app/IActivityManager$ContentProviderHolder;"},
             std::pair{"removeContentProviderExternal", "(Ljava/lang/String;Landroid/os/IBinder;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ACCESS_CONTENT_PROVIDERS_EXTERNALLY");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getCurrentUser", "()Landroid/content/pm/UserInfo;"},
             std::pair{"getRunningUserIds", "()[I"},
             std::pair{"isUserRunning", "(IZ)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "INTERACT_ACROSS_USERS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getTaskThumbnails", "(I)Landroid/app/ActivityManager$TaskThumbnails;"},
             std::pair{"getTaskTopThumbnail", "(I)Landroid/graphics/Bitmap;"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "READ_FRAME_BUFFER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"goingToSleep", "()V"},
             std::pair{"setLockScreenShown", "(Z)V"},
             std::pair{"wakingUp", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "DEVICE_POWER");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"inputDispatchingTimedOut", "(IZLjava/lang/String;)J"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "FILTER_EVENTS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"killPids", "([ILjava/lang/String;Z)Z"},
             std::pair{"killProcessesBelowForeground", "(Ljava/lang/String;)Z"},
             std::pair{"killUid", "(ILjava/lang/String;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "KILL_UID");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"noteWakeupAlarm", "(Landroid/content/IIntentSender;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "UPDATE_DEVICE_STATS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"registerUserSwitchObserver", "(Landroid/app/IUserSwitchObserver;)V"},
             std::pair{"stopUser", "(ILandroid/app/IStopUserCallback;)I"},
             std::pair{"switchUser", "(I)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "INTERACT_ACROSS_USERS_FULL");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"removeSubTask", "(II)Z"},
             std::pair{"removeTask", "(II)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "REMOVE_TASKS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"requestBugReport", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "DUMP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"resumeAppSwitches", "()V"},
             std::pair{"stopAppSwitches", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "STOP_APP_SWITCHES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setAlwaysFinish", "(Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_ALWAYS_FINISH");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setDebugApp", "(Ljava/lang/String;ZZ)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_DEBUG_APP");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setFrontActivityScreenCompatMode", "(I)V"},
             std::pair{"setPackageAskScreenCompat", "(Ljava/lang/String;Z)V"},
             std::pair{"setPackageScreenCompatMode", "(Ljava/lang/String;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_SCREEN_COMPATIBILITY");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setProcessForeground", "(Landroid/os/IBinder;IZ)V"},
             std::pair{"setProcessLimit", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_PROCESS_LIMIT");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"shutdown", "(I)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SHUTDOWN");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"signalPersistentProcesses", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SIGNAL_PERSISTENT_PROCESSES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"unhandledBack", "()V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "FORCE_BACK");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"updateConfiguration", "(Landroid/content/res/Configuration;)V"},
             std::pair{"updatePersistentConfiguration", "(Landroid/content/res/Configuration;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CHANGE_CONFIGURATION");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"activitySlept", "(Landroid/os/IBinder;)V"},
             std::pair{"backupAgentCreated", "(Ljava/lang/String;Landroid/os/IBinder;)V"},
             std::pair{"enterSafeMode", "()V"},
             std::pair{"finishInstrumentation", "(Landroid/app/IApplicationThread;ILandroid/os/Bundle;)V"},
             std::pair{"killApplicationProcess", "(Ljava/lang/String;I)V"},
             std::pair{"killApplicationWithAppId", "(Ljava/lang/String;ILjava/lang/String;)V"},
             std::pair{"notifyActivityDrawn", "(Landroid/os/IBinder;)V"},
             std::pair{"reportActivityFullyDrawn", "(Landroid/os/IBinder;)V"},
             std::pair{"reportAssistContextExtras", "(Landroid/os/IBinder;Landroid/os/Bundle;)V"},
             std::pair{"reportThumbnail", "(Landroid/os/IBinder;Landroid/graphics/Bitmap;Ljava/lang/CharSequence;)V"},
             std::pair{"showBootMessage", "(Ljava/lang/CharSequence;Z)V"},
             std::pair{"showWaitingForDebugger", "(Landroid/app/IApplicationThread;Z)V"},
             std::pair{"startRunning", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V"},
             std::pair{"unbindBackupAgent", "(Landroid/content/pm/ApplicationInfo;)V"},
             std::pair{"unregisterProcessObserver", "(Landroid/app/IProcessObserver;)V"},
             std::pair{"unregisterUserSwitchObserver", "(Landroid/app/IUserSwitchObserver;)V"},
             std::pair{"unstableProviderDied", "(Landroid/os/IBinder;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    builder.VirtualMethod("killAllBackgroundProcesses", "()V", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "KILL_BACKGROUND_PROCESSES");
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("killBackgroundProcesses", "(Ljava/lang/String;I)V", [context](dx::IntrinsicContext&) {
        if (!HoldsPermission(context, "android.permission.RESTART_PACKAGES"))
            RequireServicePermission(context, "KILL_BACKGROUND_PROCESSES");
        return dx::VmValue::Void();
    });
    for (
        const auto& [name, descriptor] : std::array{

            std::pair{"handleApplicationWtf",
                      "(Landroid/os/IBinder;Ljava/lang/String;Landroid/app/ApplicationErrorReport$CrashInfo;)Z"},
            std::pair{
                "startInstrumentation",
                "(Landroid/content/ComponentName;Ljava/lang/String;ILandroid/os/Bundle;Landroid/app/IInstrumentationWatcher;Landroid/app/IUiAutomationConnection;I)Z"},
            std::pair{"startNextMatchingActivity",
                      "(Landroid/os/IBinder;Landroid/content/Intent;Landroid/os/Bundle;)Z"},
        }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"testIsSystemReady", "()Z"},
             std::pair{"getPackageAskScreenCompat", "(Ljava/lang/String;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(1); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getProcessLimit", "()I"},
             std::pair{"getFrontActivityScreenCompatMode", "()I"},
             std::pair{"getPackageScreenCompatMode", "(Ljava/lang/String;)I"},
             std::pair{"checkGrantUriPermission", "(ILjava/lang/String;Landroid/net/Uri;I)I"},
             std::pair{"checkUriPermission", "(Landroid/net/Uri;III)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(-1); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getProcessesInErrorState", "()Ljava/util/List;"},
             std::pair{"getRunningServiceControlPanel", "(Landroid/content/ComponentName;)Landroid/app/PendingIntent;"},
         }) {
        builder.VirtualMethod(name, descriptor,
                              [](dx::IntrinsicContext&) { return dx::VmValue::Ref(dx::VmObjectRef{}); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getRunningExternalApplications", "()Ljava/util/List;"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext& call) {
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {}));
        });
    }
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{"appNotRespondingViaProvider", "(Landroid/os/IBinder;)V"},
            std::pair{"clearApplicationUserData", "(Ljava/lang/String;Landroid/content/pm/IPackageDataObserver;I)Z"},
            std::pair{"grantUriPermission", "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/net/Uri;I)V"},
            std::pair{"openContentUri", "(Landroid/net/Uri;)Landroid/os/ParcelFileDescriptor;"},
            std::pair{"revokeUriPermission", "(Landroid/app/IApplicationThread;Landroid/net/Uri;I)V"},
            std::pair{
                "startActivities",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;[Landroid/content/Intent;[Ljava/lang/String;Landroid/os/IBinder;Landroid/os/Bundle;I)I"},
            std::pair{
                "startActivityAndWait",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;I)Landroid/app/IActivityManager$WaitResult;"},
            std::pair{
                "startActivityWithConfig",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;Landroid/os/IBinder;Ljava/lang/String;IILandroid/content/res/Configuration;Landroid/os/Bundle;I)I"},
        }) {
        RejectUnsupportedServiceMethod(builder, "android.app.IActivityManager", name, descriptor);
    }

    const auto pending = [context](dx::IntrinsicContext& call) -> const DexVmAndroidContext::PendingIntentRecord* {
        const auto it = context->pending_intents.find(call.arguments[0].ref.Value());
        return it == context->pending_intents.end() ? nullptr : &it->second;
    };
    builder.VirtualMethod("getPackageForIntentSender", "(Landroid/content/IIntentSender;)Ljava/lang/String;",
                          [pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              return record ? MakeString(call, record->creator_package)
                                            : dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    builder.VirtualMethod("getUidForIntentSender", "(Landroid/content/IIntentSender;)I",
                          [context, pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              if (!record) return dx::VmValue::Int(-1);
                              const auto* play = FindGooglePlaySystemPackage(context, record->creator_package);
                              return dx::VmValue::Int(play ? play->uid : static_cast<int>(context->application_uid));
                          });
    builder.VirtualMethod("isIntentSenderAnActivity", "(Landroid/content/IIntentSender;)Z",
                          [pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              return dx::VmValue::Int(record && record->kind == 2);
                          });
    builder.VirtualMethod(
        "isIntentSenderTargetedToPackage", "(Landroid/content/IIntentSender;)Z", [pending](dx::IntrinsicContext& call) {
            const auto* record = pending(call);
            if (!record) return dx::VmValue::Int(0);
            const auto pkg = CallAndroidMethod(call.vm, record->intent, "getPackage", "()Ljava/lang/String;");
            const auto component =
                CallAndroidMethod(call.vm, record->intent, "getComponent", "()Landroid/content/ComponentName;");
            return dx::VmValue::Int(!pkg.ref.IsValid() || !component.ref.IsValid());
        });
    builder.VirtualMethod("getIntentForIntentSender", "(Landroid/content/IIntentSender;)Landroid/content/Intent;",
                          [pending](dx::IntrinsicContext& call) {
                              const auto* record = pending(call);
                              if (!record) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return dx::VmValue::Ref(NewPlatformObject(call.vm, "Landroid/content/Intent;",
                                                                        "(Landroid/content/Intent;)V",
                                                                        {dx::VmValue::Ref(record->intent)}));
                          });
    builder.VirtualMethod("handleIncomingUser", "(IIIZZLjava/lang/String;Ljava/lang/String;)I",
                          [](dx::IntrinsicContext& call) {
                              const auto user = call.arguments[2].AsInt();
                              if (user == 0 || user == -2 || user == -3) return dx::VmValue::Int(0);
                              throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cross-user activity access"};
                          });
    builder.VirtualMethod(
        "getMyMemoryState", "(Landroid/app/ActivityManager$RunningAppProcessInfo;)V",
        [context](dx::IntrinsicContext& call) {
            const auto info = dx::IntrinsicCall(call).NonNullRef(0, "outInfo");
            auto& vm = call.vm;
            const auto list = RunningAppProcesses(call, context).ref;
            const auto root = vm.ProtectReferences(std::array{list});
            const auto process = CallAndroidMethod(vm, list, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(0)}).ref;
            for (const auto* field : {"pid", "uid", "importance", "lru", "importanceReasonCode"}) {
                const auto value = vm.Model().InstanceSlots(process)[ActivityFactSlot(vm, process, field, "I")];
                vm.Model().InstanceSlots(info)[ActivityFactSlot(vm, info, field, "I")] = value;
            }
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("getProcessMemoryInfo", "([I)[Landroid/os/Debug$MemoryInfo;", [](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto pids = dx::IntrinsicCall(call).NonNullRef(0, "pids");
        const auto count = vm.Model().ArrayLength(pids);
        const auto result = NewServiceArray(vm, "[Landroid/os/Debug$MemoryInfo;", count);
        const auto root = vm.ProtectReferences(std::array{result});
        const auto debug = vm.Linker().ResolveDescriptor("Landroid/os/Debug;");
        const auto get = vm.Linker().FindDirectMethod(debug, "getMemoryInfo", "(Landroid/os/Debug$MemoryInfo;)V");
        for (JniSize i = 0; i < count; ++i) {
            const auto info = NewPlatformObject(vm, "Landroid/os/Debug$MemoryInfo;", "()V", {});
            vm.Model().SetObjectElement(result, i, info);
            if (vm.Model().GetPrimitiveElement(pids, i) == kGuestProcessId) {
                const auto outcome = vm.Call(*get, std::array{dx::VmValue::Ref(info)});
                if (outcome.exception.IsValid()) throw dx::VmJavaThrow{"", "", outcome.exception};
            }
        }
        return dx::VmValue::Ref(result);
    });
    builder.VirtualMethod("getProcessPss", "([I)[J", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto pids = dx::IntrinsicCall(call).NonNullRef(0, "pids");
        const auto count = vm.Model().ArrayLength(pids);
        const auto result =
            vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[J"), JniPrimitiveKind::long_integer, count);
        auto memory = context->process_memory_snapshot;
        if (!memory && context->read_process_memory) memory = context->read_process_memory();
        if (memory) {
            std::uint64_t pss = 0;
            for (const auto& heap : memory->heaps)
                pss += static_cast<std::uint32_t>(heap[0]);
            for (JniSize i = 0; i < count; ++i)
                if (vm.Model().GetPrimitiveElement(pids, i) == kGuestProcessId)
                    vm.Model().SetPrimitiveElement(result, i, pss);
        }
        return dx::VmValue::Ref(result);
    });
    builder.VirtualMethod("getPersistedUriPermissions", "(Ljava/lang/String;Z)Landroid/content/pm/ParceledListSlice;",
                          [context](dx::IntrinsicContext& call) {
                              const auto pkg = dx::IntrinsicCall(call).NonNullRef(0, "package");
                              if (call.vm.StringUtf8(pkg) != context->package_name)
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Package UID mismatch"};
                              const auto list = NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {});
                              return dx::VmValue::Ref(
                                  NewPlatformObject(call.vm, "Landroid/content/pm/ParceledListSlice;",
                                                    "(Ljava/util/List;)V", {dx::VmValue::Ref(list)}));
                          });
    for (const auto* name : {"takePersistableUriPermission", "releasePersistableUriPermission"}) {
        builder.VirtualMethod(name, "(Landroid/net/Uri;I)V", [](dx::IntrinsicContext&) -> dx::VmValue {
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "No matching persistable URI permission"};
        });
    }
    builder.VirtualMethod(
        "startActivityAsUser",
        "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;"
        "Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;I)I",
        [](dx::IntrinsicContext& call) {
            if (call.arguments.back().AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cross-user activity start"};
            return CallAndroidMethod(
                call.vm, call.receiver, "startActivity",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;"
                "Landroid/os/IBinder;Ljava/lang/String;IILjava/lang/String;Landroid/os/ParcelFileDescriptor;Landroid/os/Bundle;)I",
                {call.arguments.begin(), std::prev(call.arguments.end())});
        });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"closeSystemDialogs", "(Ljava/lang/String;)V"},
             std::pair{"dismissKeyguardOnNextActivity", "()V"},
             std::pair{"handleApplicationStrictModeViolation",
                       "(Landroid/os/IBinder;ILandroid/os/StrictMode$ViolationInfo;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"navigateUpTo", "(Landroid/os/IBinder;Landroid/content/Intent;ILandroid/content/Intent;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, opaque] :
         std::array{std::pair{"convertFromTranslucent", true}, std::pair{"convertToTranslucent", false}}) {
        builder.VirtualMethod(name, "(Landroid/os/IBinder;)Z", [context, opaque](dx::IntrinsicContext& call) {
            auto& s = Activities(context);
            const ActivityLock lock(call.vm, s);
            const auto token = call.arguments[0].ref;
            auto* r = Find(s, token);
            if (!r || r->fullscreen == opaque || r->finishing || r->destroying) return V::Int(0);
            const auto refs = call.vm.ProtectReferences(std::array{r->component, r->info});
            if (!ReadActivityWindowStyle(call.vm, context, r->component, r->info).convertible) return V::Int(0);
            r = Find(s, token);
            if (!r || r->fullscreen == opaque || r->finishing || r->destroying) return V::Int(0);
            r->fullscreen = opaque;
            EnsureVisibility(call.vm, context, s);
            const auto tokens = Tokens(s);
            const auto roots = call.vm.ProtectReferences(tokens);
            for (const auto item : tokens)
                if (const auto* record = Find(s, item);
                    record && record->paused && !record->visible && !record->resumed)
                    Stop(call.vm, context, s, item);
            return V::Int(1);
        });
    }
    builder.VirtualMethod(
        "handleApplicationCrash", "(Landroid/os/IBinder;Landroid/app/ApplicationErrorReport$CrashInfo;)V",
        [](dx::IntrinsicContext& call) {
            const auto info = dx::IntrinsicCall(call).NonNullRef(1, "crashInfo");
            auto& vm = call.vm;
            const auto text = [&](const char* name) {
                const auto ref = dx::VmObjectRef{
                    vm.Model().InstanceSlots(info)[PackageInfoField(call, info, name, "Ljava/lang/String;").slot].bits};
                return ref.IsValid() ? vm.StringUtf8(ref) : std::string{};
            };
            const auto line = static_cast<std::int32_t>(
                vm.Model().InstanceSlots(info)[PackageInfoField(call, info, "throwLineNumber", "I").slot].bits);
            if (auto* log = vm.Log())
                log->Write(base::LogLevel::error, "runtime.android.application_crash", "application reported a crash",
                           {},
                           {{"exception_class", text("exceptionClassName")},
                            {"message", text("exceptionMessage")},
                            {"file", text("throwFileName")},
                            {"class", text("throwClassName")},
                            {"method", text("throwMethodName")},
                            {"line", std::to_string(line)}});
            if (auto* ledger = vm.Ledger())
                ledger->RecordWarning("android.app.IActivityManager.handleApplicationCrash", 0);
            return dx::VmValue::Void();
        });

    builder.VirtualMethod("newUriPermissionOwner", "(Ljava/lang/String;)Landroid/os/IBinder;",
                          [context](dx::IntrinsicContext& call) {
                              const auto token = NewPlatformObject(call.vm, "Landroid/os/Binder;", "()V", {});
                              context->device_state.uri_permission_owners.insert(token);
                              return dx::VmValue::Ref(token);
                          });
    const auto require_uri_owner = [context](dx::IntrinsicContext& call) {
        if (!context->device_state.uri_permission_owners.contains(call.arguments[0].ref))
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown URI permission owner"};
    };
    builder.VirtualMethod("revokeUriPermissionFromOwner", "(Landroid/os/IBinder;Landroid/net/Uri;I)V",
                          [require_uri_owner](dx::IntrinsicContext& call) {
                              require_uri_owner(call);
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "grantUriPermissionFromOwner", "(Landroid/os/IBinder;ILjava/lang/String;Landroid/net/Uri;I)V",
        [context, require_uri_owner](dx::IntrinsicContext& call) -> dx::VmValue {
            require_uri_owner(call);
            if (static_cast<std::uint32_t>(call.arguments[1].AsInt()) != context->application_uid)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cannot grant permissions from another UID"};
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.uri_permission_grant", 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "Cross-process URI grants"};
        });
    builder.VirtualMethod("isUserAMonkey", "()Z", [context](dx::IntrinsicContext&) {
        return dx::VmValue::Int(context->device_state.user_is_monkey);
    });
    builder.VirtualMethod("setUserIsMonkey", "(Z)V", [context](dx::IntrinsicContext& call) {
        context->device_state.user_is_monkey = call.arguments[0].AsInt() != 0;
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("refContentProvider", "(Landroid/os/IBinder;II)Z",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Int(1); });
    builder.VirtualMethod("removeContentProvider", "(Landroid/os/IBinder;Z)V",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    builder.VirtualMethod("peekService", "(Landroid/content/Intent;Ljava/lang/String;)Landroid/os/IBinder;",
                          [context](dx::IntrinsicContext& call) {
                              const auto intent = dx::IntrinsicCall(call).NonNullRef(0, "intent");
                              for (const auto& [_, service] : context->rom_services) {
                                  if (!service.bind_intent.IsValid() || !service.published) continue;
                                  if (CallAndroidMethod(call.vm, service.bind_intent, "filterEquals",
                                                        "(Landroid/content/Intent;)Z", {dx::VmValue::Ref(intent)})
                                          .AsInt())
                                      return dx::VmValue::Ref(service.binder);
                              }
                              return dx::VmValue::Ref(dx::VmObjectRef{});
                          });
    builder.VirtualMethod("getServices", "(II)Ljava/util/List;", [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        const auto list = NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
        const auto list_root = vm.ProtectReferences(std::array{list});
        int count = 0;
        for (const auto& [_, service] : context->rom_services) {
            if (count >= call.arguments[0].AsInt()) break;
            const auto info = NewPlatformObject(vm, "Landroid/app/ActivityManager$RunningServiceInfo;", "()V", {});
            const auto root = vm.ProtectReferences(std::array{info});
            const auto slots = vm.Model().InstanceSlots(info);
            const auto set = [&](const char* name, const char* type, std::uint32_t value, dx::SlotTag tag) {
                slots[ActivityFactSlot(vm, info, name, type)] = {value, tag};
            };
            set("service", "Landroid/content/ComponentName;", service.component.Value(), dx::SlotTag::ref);
            set("pid", "I", service.token.IsValid() ? kGuestProcessId : 0, dx::SlotTag::cat1);
            set("uid", "I", context->application_uid, dx::SlotTag::cat1);
            set("started", "Z", service.started ? 1U : 0U, dx::SlotTag::cat1);
            set("clientCount", "I", static_cast<std::uint32_t>(service.connections.size()), dx::SlotTag::cat1);
            const auto process = vm.NewStringUtf8(
                context->application_process_name.empty() ? context->package_name : context->application_process_name);
            set("process", "Ljava/lang/String;", process.Value(), dx::SlotTag::ref);
            static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
            ++count;
        }
        return dx::VmValue::Ref(list);
    });
    return std::move(builder).Build();
}

void AddLocalIntentSenderMethods(dx::IntrinsicClassBuilder& builder, const Context& context) {
    builder.VirtualMethod("getIntentSender",
                          "(ILjava/lang/String;Landroid/os/IBinder;Ljava/lang/String;I[Landroid/content/Intent;"
                          "[Ljava/lang/String;ILandroid/os/Bundle;I)Landroid/content/IIntentSender;",
                          [context](dx::IntrinsicContext& call) { return GetPendingIntent(call, context); });
    builder.VirtualMethod("cancelIntentSender", "(Landroid/content/IIntentSender;)V",
                          [context](dx::IntrinsicContext& call) {
                              const auto token = call.arguments[0].ref;
                              const auto found = context->pending_intents.find(token.Value());
                              if (found == context->pending_intents.end())
                                  UnsupportedPending(call, "PendingIntent has no process token");
                              found->second.canceled = true;
                              RemoveAlarm(*context, token);
                              return dx::VmValue::Void();
                          });
}

Decl Declare_local_IntentSender_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalIntentSender;",
                                                    "Landroid/content/IIntentSender$Stub;");
    builder.Constructor("()V", [](dx::IntrinsicContext& call) {
        const auto parent = call.vm.Linker().ResolveDescriptor("Landroid/content/IIntentSender$Stub;");
        const auto init = call.vm.Linker().FindDirectMethod(parent, "<init>", "()V");
        if (!init) throw std::logic_error("IIntentSender Stub constructor is unavailable");
        const auto result = call.vm.Call(*init, std::array{dx::VmValue::Ref(call.receiver)});
        if (result.exception.IsValid()) call.vm.SetPendingException(result.exception);
        return dx::VmValue::Void();
    });
    builder.VirtualMethod(
        "send", "(ILandroid/content/Intent;Ljava/lang/String;Landroid/content/IIntentReceiver;Ljava/lang/String;)I",
        [context](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(SendPendingIntent(call.vm, context, call.receiver, call.arguments[0].AsInt(),
                                                      call.arguments[1].ref, call.arguments[2].ref,
                                                      call.arguments[3].ref, call.arguments[4].ref));
        });
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {
namespace {
using RomService = DexVmAndroidContext::RomServiceRecord;
constexpr int kBindAutoCreate = 0x0001;
constexpr int kBindDebugUnbind = 0x0002;
// ContextImpl adds this flag to legacy non-activity bindings.
constexpr int kBindWaivePriority = 0x0020;
// GmsClientSupervisor binds with 4225: AUTO_CREATE, ADJUST_WITH_ACTIVITY and the API 29
// BIND_INCLUDE_CAPABILITIES bit, which API19 ActiveServices ignores. Both only tune process priority.
constexpr int kGmsBindPriorityFlags = 0x0080 | 0x1000;

auto FindRomServiceByToken(DexVmAndroidContext& context, dx::VmObjectRef token) {
    if (!token.IsValid()) return context.rom_services.end();
    return std::ranges::find(context.rom_services, token, [](const auto& entry) { return entry.second.token; });
}

dx::VmObjectRef ServiceIntentCopy(dx::Interpreter& vm, dx::VmObjectRef intent) {
    return NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V", {dx::VmValue::Ref(intent)});
}

RomService& EnsureRomService(dx::IntrinsicContext& call, const Context& context, dx::VmObjectRef thread,
                             const loader::AndroidManifestServiceComponent& declaration) {
    if (const auto found = context->rom_services.find(declaration.name);
        found != context->rom_services.end() && found->second.token.IsValid())
        return found->second;
    auto& vm = call.vm;
    const auto token = NewPlatformObject(vm, "Landroid/os/Binder;", "()V", {});
    const auto token_root = vm.ProtectReferences(std::array{token});
    const auto app = MakeApplicationInfo(call, context, true);
    const auto app_root = vm.ProtectReferences(std::array{app});
    const auto info = MakeServiceInfo(call, context, declaration, true, app);
    const auto info_root = vm.ProtectReferences(std::array{info});
    constexpr auto compat_type = "Landroid/content/res/CompatibilityInfo;";
    const auto type = vm.Linker().ResolveDescriptor(compat_type);
    const auto field = vm.Linker().FindFieldRecursive(type, "DEFAULT_COMPATIBILITY_INFO", compat_type);
    if (!field) throw std::logic_error("CompatibilityInfo default is unavailable");
    const auto compat = dx::VmObjectRef{vm.Linker().Class(type).static_storage[vm.Linker().Field(*field).slot]};
    const auto component = ServiceComponentName(vm, context, declaration);
    const auto component_root = vm.ProtectReferences(std::array{component});
    const auto [entry, inserted] = context->rom_services.try_emplace(declaration.name);
    try {
        static_cast<void>(CallAndroidMethod(
            vm, thread, "scheduleCreateService",
            "(Landroid/os/IBinder;Landroid/content/pm/ServiceInfo;Landroid/content/res/CompatibilityInfo;I)V",
            {dx::VmValue::Ref(token), dx::VmValue::Ref(info), dx::VmValue::Ref(compat), dx::VmValue::Int(2)}));
    } catch (...) {
        if (inserted) context->rom_services.erase(entry);
        throw;
    }
    auto& service = entry->second;
    service.thread = thread;
    service.token = token;
    service.component = component;
    return service;
}

void BindRomService(dx::Interpreter& vm, RomService& service, dx::VmObjectRef intent) {
    if (service.bound) return;
    static_cast<void>(CallAndroidMethod(vm, service.thread, "scheduleBindService",
                                        "(Landroid/os/IBinder;Landroid/content/Intent;ZI)V",
                                        {dx::VmValue::Ref(service.token), dx::VmValue::Ref(intent),
                                         dx::VmValue::Int(service.rebind), dx::VmValue::Int(2)}));
    service.bound = true;
    service.bind_intent = intent;
    if (!service.rebind) service.published = false;
    service.rebind = false;
}

void UnbindRomService(dx::Interpreter& vm, RomService& service) {
    if (!service.bound) return;
    static_cast<void>(CallAndroidMethod(vm, service.thread, "scheduleUnbindService",
                                        "(Landroid/os/IBinder;Landroid/content/Intent;)V",
                                        {dx::VmValue::Ref(service.token), dx::VmValue::Ref(service.bind_intent)}));
    service.bound = false;
}

void NotifyRomServiceConnection(dx::Interpreter& vm, dx::VmObjectRef connection, dx::VmObjectRef component,
                                dx::VmObjectRef binder) {
    try {
        static_cast<void>(CallAndroidMethod(vm, connection, "connected",
                                            "(Landroid/content/ComponentName;Landroid/os/IBinder;)V",
                                            {dx::VmValue::Ref(component), dx::VmValue::Ref(binder)}));
    } catch (const dx::VmJavaThrow& error) {
        if (auto* logger = vm.Log()) logger->Write(base::LogLevel::warn, "runtime.android.service", error.message);
    }
}

void NotifyRomServiceConnections(dx::Interpreter& vm, const RomService& service, dx::VmObjectRef binder) {
    const auto component = service.component;
    const auto service_roots = vm.ProtectReferences(std::array{component, binder});
    std::vector<dx::VmObjectRef> connections;
    connections.reserve(service.connections.size());
    for (const auto& connection : service.connections)
        connections.push_back(connection.dispatcher);
    const auto roots = vm.ProtectReferences(connections);
    for (const auto connection : connections)
        NotifyRomServiceConnection(vm, connection, component, binder);
}

void RetireRomService(dx::Interpreter& vm, DexVmAndroidContext& context,
                      std::map<std::string, RomService, std::less<>>::iterator service) {
    const auto& record = service->second;
    if (!record.token.IsValid()) {
        if (record.connections.empty()) context.rom_services.erase(service);
        return;
    }
    if (record.started || std::ranges::any_of(record.connections, &RomService::Connection::auto_create)) return;

    const auto roots = vm.ProtectReferences(
        std::array{record.thread, record.token, record.component, record.bind_intent, record.binder});
    auto retired = context.rom_services.extract(service);
    auto& stopping = retired.mapped();
    try {
        NotifyRomServiceConnections(vm, stopping, dx::VmObjectRef{});
        stopping.connections.clear();
        UnbindRomService(vm, stopping);
        static_cast<void>(CallAndroidMethod(vm, stopping.thread, "scheduleStopService", "(Landroid/os/IBinder;)V",
                                            {dx::VmValue::Ref(stopping.token)}));
    } catch (...) {
        context.rom_services.insert(std::move(retired));
        throw;
    }
}

void RequireRomServiceRequest(dx::IntrinsicContext& call, std::int32_t user) {
    if (user != 0) UnsupportedLocalService(call.vm, "service request requires current user");
}
}  // namespace

dx::VmObjectRef ApplicationProviders(dx::IntrinsicContext& call, const Context& context,
                                     dx::VmObjectRef application_info) {
    if (!IsPackageApplicationEnabled(context)) return dx::VmObjectRef{};
    const auto& process =
        context->application_process_name.empty() ? context->package_name : context->application_process_name;
    std::vector<const loader::AndroidManifestProviderComponent*> declarations;
    for (const auto& provider : context->provider_components) {
        if (!IsPackageComponentEnabled(context, provider.name, provider.enabled)) continue;
        if (!provider.process_name.empty() && provider.process_name != process) {
            if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.provider.secondary_process", 0);
            continue;
        }
        declarations.push_back(&provider);
    }
    if (declarations.empty()) return dx::VmObjectRef{};
    std::stable_sort(declarations.begin(), declarations.end(),
                     [](const auto* a, const auto* b) { return a->init_order > b->init_order; });
    auto& vm = call.vm;
    const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
    const auto roots = vm.ProtectReferences(std::array{list, application_info});
    for (const auto* provider : declarations) {
        const auto info = MakeProviderInfo(call, context, *provider, application_info, 0x0080);
        static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
    }
    return list;
}

void AddLocalProviderMethods(dx::IntrinsicClassBuilder& builder, const Context& context) {
    builder.VirtualMethod(
        "getContentProvider",
        "(Landroid/app/IApplicationThread;Ljava/lang/String;IZ)Landroid/app/IActivityManager$ContentProviderHolder;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[2].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "provider query outside the current user"};
            // API 19 provider lookup has no match when Uri.getAuthority() is null.
            if (!call.arguments[1].ref.IsValid()) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto authority = PackageRequiredString(call, 1U, "authority");
            const auto found = context->local_provider_holders.find(authority);
            if (found != context->local_provider_holders.end()) return dx::VmValue::Ref(found->second);
            if (authority == "settings" || authority == "downloads") {
                auto& vm = call.vm;
                const auto info = NewPackageQueryObject(call, "Landroid/content/pm/ProviderInfo;");
                const auto info_root = vm.ProtectReferences(std::array{info});
                const auto app = NewPackageQueryObject(call, "Landroid/content/pm/ApplicationInfo;");
                SetPackageInfoInt(call, app, "uid", static_cast<std::int32_t>(context->application_uid));
                SetPackageInfoRef(call, info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;", app);
                SetPackageInfoRef(call, info, "authority", "Ljava/lang/String;", call.arguments[1].ref);
                SetPackageInfoRef(call, info, "name", "Ljava/lang/String;",
                                  PackageInfoString(call, authority == "downloads"
                                                              ? "org.ogplay.framework.LocalDownloadsProvider"
                                                              : "org.ogplay.framework.LocalSettingsProvider"));
                const auto holder = NewPlatformObject(vm, "Landroid/app/IActivityManager$ContentProviderHolder;",
                                                      "(Landroid/content/pm/ProviderInfo;)V", {dx::VmValue::Ref(info)});
                const auto holder_root = vm.ProtectReferences(std::array{holder});
                const auto provider =
                    NewPlatformObject(vm,
                                      authority == "downloads" ? "Lorg/ogplay/framework/LocalDownloadsProvider;"
                                                               : "Lorg/ogplay/framework/LocalSettingsProvider;",
                                      "()V", {});
                SetPackageInfoRef(call, holder, "provider", "Landroid/content/IContentProvider;", provider);
                SetPackageInfoBoolean(call, holder, "noReleaseNeeded", true);
                return dx::VmValue::Ref(context->local_provider_holders.emplace(authority, holder).first->second);
            }
            return dx::VmValue::Ref(dx::VmObjectRef{});
        });
    builder.VirtualMethod(
        "publishContentProviders", "(Landroid/app/IApplicationThread;Ljava/util/List;)V",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto list = dx::IntrinsicCall(call).NonNullRef(1, "providers");
            const auto count = CallAndroidMethod(vm, list, "size", "()I").AsInt();
            for (int i = 0; i < count; ++i) {
                const auto holder =
                    CallAndroidMethod(vm, list, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(i)}).ref;
                const auto info = dx::VmObjectRef{
                    vm.Model()
                        .InstanceSlots(
                            holder)[PackageInfoField(call, holder, "info", "Landroid/content/pm/ProviderInfo;").slot]
                        .bits};
                const auto authority = dx::VmObjectRef{
                    vm.Model()
                        .InstanceSlots(info)[PackageInfoField(call, info, "authority", "Ljava/lang/String;").slot]
                        .bits};
                const auto names = vm.StringUtf8(authority);
                std::size_t start = 0;
                for (;;) {
                    const auto end = names.find(';', start);
                    const auto name = names.substr(start, end == std::string::npos ? end : end - start);
                    if (!name.empty()) context->local_provider_holders.try_emplace(name, holder);
                    if (end == std::string::npos) break;
                    start = end + 1;
                }
            }
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("getProviderMimeType", "(Landroid/net/Uri;I)Ljava/lang/String;", [](dx::IntrinsicContext& call) {
        const auto uri = dx::IntrinsicCall(call).NonNullRef(0, "uri");
        auto& vm = call.vm;
        const auto authority = CallAndroidMethod(vm, uri, "getAuthority", "()Ljava/lang/String;");
        const auto holder =
            CallAndroidMethod(
                vm, call.receiver, "getContentProvider",
                "(Landroid/app/IApplicationThread;Ljava/lang/String;IZ)Landroid/app/IActivityManager$ContentProviderHolder;",
                {dx::VmValue::Ref(dx::VmObjectRef{}), authority, call.arguments[1], dx::VmValue::Int(1)})
                .ref;
        if (!holder.IsValid()) return dx::VmValue::Ref(dx::VmObjectRef{});
        const auto field = PackageInfoField(call, holder, "provider", "Landroid/content/IContentProvider;");
        const auto provider = dx::VmObjectRef{vm.Model().InstanceSlots(holder)[field.slot].bits};
        return CallAndroidMethod(vm, provider, "getType", "(Landroid/net/Uri;)Ljava/lang/String;",
                                 {dx::VmValue::Ref(uri)});
    });
}

namespace {
constexpr auto kBatteryChanged = "android.intent.action.BATTERY_CHANGED";

bool MatchesLocalBroadcast(dx::Interpreter& vm, dx::VmObjectRef filter, dx::VmObjectRef intent, dx::VmValue type) {
    const auto action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;");
    const auto scheme = CallAndroidMethod(vm, intent, "getScheme", "()Ljava/lang/String;");
    const auto data = CallAndroidMethod(vm, intent, "getData", "()Landroid/net/Uri;");
    const auto categories = CallAndroidMethod(vm, intent, "getCategories", "()Ljava/util/Set;");
    const auto tag = vm.NewStringUtf8("ActivityManager");
    const auto roots = vm.ProtectReferences(std::array{action.ref, scheme.ref, data.ref, categories.ref, tag});
    return CallAndroidMethod(
               vm, filter, "match",
               "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/net/Uri;Ljava/util/Set;Ljava/lang/String;)I",
               {action, type, scheme, data, categories, dx::VmValue::Ref(tag)})
               .AsInt() >= 0;
}

void DispatchLocalBroadcast(dx::Interpreter& vm, dx::VmObjectRef receiver, dx::VmObjectRef intent, dx::VmValue code,
                            dx::VmValue data, dx::VmValue extras, bool initial_sticky, bool ordered = false) {
    const auto copy =
        NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V", {dx::VmValue::Ref(intent)});
    static_cast<void>(CallAndroidMethod(vm, receiver, "performReceive",
                                        "(Landroid/content/Intent;ILjava/lang/String;Landroid/os/Bundle;ZZI)V",
                                        {dx::VmValue::Ref(copy), code, data, extras, dx::VmValue::Int(ordered),
                                         dx::VmValue::Int(initial_sticky), dx::VmValue::Int(0)}));
}

using Broadcast = DexVmAndroidContext::LocalBroadcast;
constexpr int kForegroundBroadcast = 0x10000000;
constexpr auto kNoBroadcastDeadline = std::numeric_limits<std::int64_t>::max();

dx::VmObjectRef BroadcastField(dx::IntrinsicContext& call, dx::VmObjectRef object, const char* name,
                               const char* descriptor) {
    return dx::VmObjectRef{
        call.vm.Model().InstanceSlots(object)[PackageInfoField(call, object, name, descriptor).slot].bits};
}

void SetBroadcastDeadline(DexVmAndroidContext& context, std::int64_t deadline) {
    bool due;
    {
        std::scoped_lock lock(context.scheduler_mutex);
        context.serial_broadcast_deadline_millis.store(deadline);
        due = deadline <= context.UptimeMillis();
    }
    if (due) NotifyAndroidScheduler(context);
}

void ClearBroadcastWait(DexVmAndroidContext& context) {
    context.local_serial_broadcasts.front().waiting = dx::VmObjectRef{};
    SetBroadcastDeadline(context, kNoBroadcastDeadline);
}

bool ScheduleRegisteredReceiver(dx::IntrinsicContext& call, const Context& context, dx::VmObjectRef transport,
                                dx::VmObjectRef token, dx::VmObjectRef original, int code, dx::VmObjectRef data,
                                dx::VmObjectRef extras) {
    auto& vm = call.vm;
    using V = dx::VmValue;
    constexpr auto inner = "Landroid/app/LoadedApk$ReceiverDispatcher$InnerReceiver;";
    if (vm.Linker().Class(vm.Model().ObjectClass(transport)).descriptor != inner)
        UnsupportedLocalService(vm, "ordered broadcast requires a ROM ReceiverDispatcher");
    const auto weak = BroadcastField(call, transport, "mDispatcher", "Ljava/lang/ref/WeakReference;");
    const auto dispatcher = CallAndroidMethod(vm, weak, "get", "()Ljava/lang/Object;").ref;
    if (!dispatcher.IsValid()) return false;
    const auto dispatcher_root = vm.ProtectReferences(std::array{dispatcher});
    const auto receiver = BroadcastField(call, dispatcher, "mReceiver", "Landroid/content/BroadcastReceiver;");
    auto& queue = context->local_serial_broadcasts;
    if (queue.empty() || queue.front().waiting != token) return false;
    queue.front().waiting_receiver = vm.Linker().Class(vm.Model().ObjectClass(receiver)).descriptor;
    const auto intent =
        NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V", {V::Ref(original)});
    // The ROM Args runs with the original dispatcher, including its unregister state.
    // Give its PendingResult a unique acknowledgement token before posting it.
    const auto args = NewPlatformObject(
        vm, "Landroid/app/LoadedApk$ReceiverDispatcher$Args;",
        "(Landroid/app/LoadedApk$ReceiverDispatcher;Landroid/content/Intent;ILjava/lang/String;Landroid/os/Bundle;ZZI)V",
        {V::Ref(dispatcher), V::Ref(intent), V::Int(code), V::Ref(data), V::Ref(extras), V::Int(1), V::Int(0),
         V::Int(0)});
    SetPackageInfoRef(call, args, "mToken", "Landroid/os/IBinder;", token);
    const auto handler = BroadcastField(call, dispatcher, "mActivityThread", "Landroid/os/Handler;");
    return CallAndroidMethod(vm, handler, "post", "(Ljava/lang/Runnable;)Z", {V::Ref(args)}).AsInt() != 0;
}

void ScheduleManifestReceiver(dx::IntrinsicContext& call, const Context& context, dx::VmObjectRef thread,
                              const loader::AndroidManifestReceiverComponent& receiver, dx::VmObjectRef token,
                              dx::VmObjectRef original, int code, dx::VmObjectRef data, dx::VmObjectRef extras,
                              bool ordered) {
    auto& vm = call.vm;
    using V = dx::VmValue;
    const auto intent =
        NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V", {V::Ref(original)});
    const auto intent_root = vm.ProtectReferences(std::array{intent});
    const auto package = vm.NewStringUtf8(context->package_name);
    const auto package_root = vm.ProtectReferences(std::array{package});
    const auto component =
        NewPlatformObject(vm, "Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                          {V::Ref(package), V::Ref(vm.NewStringUtf8(receiver.name))});
    static_cast<void>(CallAndroidMethod(
        vm, intent, "setComponent", "(Landroid/content/ComponentName;)Landroid/content/Intent;", {V::Ref(component)}));
    const auto app = MakeApplicationInfo(call, context, true);
    const auto app_root = vm.ProtectReferences(std::array{app});
    const auto info = MakeReceiverInfo(call, context, receiver, true, app);
    const auto info_root = vm.ProtectReferences(std::array{info});
    constexpr auto compat_type = "Landroid/content/res/CompatibilityInfo;";
    const auto type = vm.Linker().ResolveDescriptor(compat_type);
    const auto initialized = vm.EnsureClassInitialized(type);
    if (initialized.exception.IsValid()) throw dx::VmJavaThrow{"", "", initialized.exception};
    const auto field = vm.Linker().FindFieldRecursive(type, "DEFAULT_COMPATIBILITY_INFO", compat_type);
    const auto compat = dx::VmObjectRef{vm.Linker().Class(type).static_storage[vm.Linker().Field(*field).slot]};
    static_cast<void>(CallAndroidMethod(vm, thread, "updateProcessState", "(IZ)V", {V::Int(2), V::Int(0)}));
    // scheduleReceiver normally embeds the process-wide application-thread Binder.
    // Construct the same ROM message with a Binder specific to this delivery.
    const auto message =
        NewPlatformObject(vm, "Landroid/app/ActivityThread$ReceiverData;",
                          "(Landroid/content/Intent;ILjava/lang/String;Landroid/os/Bundle;ZZLandroid/os/IBinder;I)V",
                          {V::Ref(intent), V::Int(code), V::Ref(data), V::Ref(extras), V::Int(ordered), V::Int(0),
                           V::Ref(token), V::Int(0)});
    const auto message_root = vm.ProtectReferences(std::array{message});
    SetPackageInfoRef(call, message, "info", "Landroid/content/pm/ActivityInfo;", info);
    SetPackageInfoRef(call, message, "compatInfo", compat_type, compat);
    const auto activity_thread = BroadcastField(call, thread, "this$0", "Landroid/app/ActivityThread;");
    const auto send =
        vm.Linker().FindDirectMethod(vm.Model().ObjectClass(activity_thread), "sendMessage", "(ILjava/lang/Object;)V");
    if (!send) throw std::logic_error("ActivityThread.sendMessage is unavailable");
    constexpr int kReceiverMessage = 113;  // ActivityThread.H.RECEIVER
    const auto outcome = vm.Call(*send, std::array{V::Ref(activity_thread), V::Int(kReceiverMessage), V::Ref(message)});
    if (outcome.exception.IsValid()) throw dx::VmJavaThrow{"", "", outcome.exception};
}

void DispatchNextLocalBroadcast(dx::IntrinsicContext& call, const Context& context) {
    using V = dx::VmValue;
    auto& vm = call.vm;
    auto& queue = context->local_serial_broadcasts;
    while (!queue.empty() && !queue.front().waiting.IsValid()) {
        if (queue.front().targets.empty()) {
            const auto completed = std::move(queue.front());
            queue.pop_front();
            const auto roots = vm.ProtectReferences(
                std::array{completed.intent, completed.result_to, completed.data, completed.extras});
            if (completed.result_to.IsValid())
                DispatchLocalBroadcast(vm, completed.result_to, completed.intent, V::Int(completed.result_code),
                                       V::Ref(completed.data), V::Ref(completed.extras), false);
            continue;
        }
        const auto token = NewPlatformObject(vm, "Landroid/os/Binder;", "()V", {});
        if (queue.empty() || queue.front().waiting.IsValid() || queue.front().targets.empty()) continue;
        auto& item = queue.front();
        const auto target = item.targets.front();
        item.targets.pop_front();
        const auto intent = item.intent;
        const auto code = item.result_code;
        const auto data = item.data;
        const auto extras = item.extras;
        const auto ordered = item.ordered;
        const auto roots = vm.ProtectReferences(std::array{token, target.receiver, intent, data, extras});
        item.waiting = token;
        item.waiting_receiver = target.manifest ? target.manifest->name : std::to_string(target.receiver.Value());
        const auto timeout = item.flags & kForegroundBroadcast ? 10'000 : 60'000;
        SetBroadcastDeadline(*context, context->UptimeMillis() + timeout);
        try {
            const auto result_extras = extras.IsValid() ? NewAndroidBundle(vm, extras) : dx::VmObjectRef{};
            const auto extras_root = vm.ProtectReferences(std::array{result_extras});
            if (queue.empty() || queue.front().waiting != token) continue;
            if (target.manifest) {
                ScheduleManifestReceiver(call, context, target.receiver, *target.manifest, token, intent, code, data,
                                         result_extras, ordered);
                continue;
            }
            if (ScheduleRegisteredReceiver(call, context, target.receiver, token, intent, code, data, result_extras))
                continue;
        } catch (const dx::VmJavaThrow& error) {
            if (auto* logger = vm.Log())
                logger->Write(base::LogLevel::warn, "runtime.android.broadcast", error.message);
        }
        if (!queue.empty() && queue.front().waiting == token) ClearBroadcastWait(*context);
    }
}

std::string LocalStickyAction(dx::Interpreter& vm, const Context& context, dx::VmObjectRef intent) {
    if (!HoldsPermission(context, "android.permission.BROADCAST_STICKY"))
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "BROADCAST_STICKY permission is required"};
    const auto action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;").ref;
    if (!action.IsValid() || CallAndroidMethod(vm, intent, "getData", "()Landroid/net/Uri;").ref.IsValid() ||
        CallAndroidMethod(vm, intent, "getType", "()Ljava/lang/String;").ref.IsValid() ||
        CallAndroidMethod(vm, intent, "getCategories", "()Ljava/util/Set;").ref.IsValid() ||
        CallAndroidMethod(vm, intent, "getPackage", "()Ljava/lang/String;").ref.IsValid() ||
        CallAndroidMethod(vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref.IsValid())
        UnsupportedLocalService(vm, "sticky broadcasts require an untargeted action");
    const auto name = vm.StringUtf8(action);
    if (name == kBatteryChanged || name == "android.net.conn.CONNECTIVITY_CHANGE")
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "broadcast is platform-owned"};
    return name;
}

void EnsureLocalBatteryBroadcast(dx::Interpreter& vm, const Context& context) {
    if (context->local_sticky_broadcasts.contains(kBatteryChanged)) return;
    const auto action = vm.NewStringUtf8(kBatteryChanged);
    const auto battery =
        NewPlatformObject(vm, "Landroid/content/Intent;", "(Ljava/lang/String;)V", {dx::VmValue::Ref(action)});
    const auto root = vm.ProtectReferences(std::array{battery});
    static_cast<void>(CallAndroidMethod(vm, battery, "putExtra", "(Ljava/lang/String;Z)Landroid/content/Intent;",
                                        {dx::VmValue::Ref(vm.NewStringUtf8("present")), dx::VmValue::Int(0)}));
    context->local_sticky_broadcasts.try_emplace(kBatteryChanged, battery);
}
}  // namespace

void PumpSerialBroadcastTimeout(dx::Interpreter& vm, const Context& context) {
    if (context->UptimeMillis() < context->serial_broadcast_deadline_millis.load()) return;
    auto& queue = context->local_serial_broadcasts;
    if (queue.empty() || !queue.front().waiting.IsValid()) return;
    const auto& item = queue.front();
    if (auto* logger = vm.Log())
        logger->Write(base::LogLevel::warn, "runtime.android.broadcast", "Receiver delivery timed out", {},
                      {{"receiver", item.waiting_receiver}, {"action", item.action}});
    ClearBroadcastWait(*context);
    dx::IntrinsicContext call{vm, dx::VmObjectRef{}, {}};
    DispatchNextLocalBroadcast(call, context);
}

void AddLocalActivityBindingMethods(dx::IntrinsicClassBuilder& builder, const Context& context) {
    builder.VirtualMethod(
        "setServiceForeground", "(Landroid/content/ComponentName;Landroid/os/IBinder;ILandroid/app/Notification;Z)V",
        [context](dx::IntrinsicContext& call) {
            const auto found = FindRomServiceByToken(*context, call.arguments[1].ref);
            if (found == context->rom_services.end()) return dx::VmValue::Void();
            const auto component = found->second.component;
            if (CallAndroidMethod(call.vm, component, "equals", "(Ljava/lang/Object;)Z", {call.arguments[0]}).AsInt() ==
                0)
                return dx::VmValue::Void();
            if (call.arguments[2].AsInt() != 0 && !call.arguments[3].ref.IsValid())
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "null notification"};
            RecordUiDegraded(call.vm, "Service foreground notification display");
            return dx::VmValue::Void();
        });
    builder.VirtualMethod(
        "registerReceiver",
        "(Landroid/app/IApplicationThread;Ljava/lang/String;Landroid/content/IIntentReceiver;"
        "Landroid/content/IntentFilter;Ljava/lang/String;I)Landroid/content/Intent;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[5].AsInt() != 0 || call.arguments[4].ref.IsValid())
                UnsupportedLocalService(call.vm, "receiver registration requires current user and no permission");
            const auto receiver = call.arguments[2].ref;
            const auto filter = dx::IntrinsicCall(call).NonNullRef(3, "filter");
            if (receiver.IsValid()) {
                const auto copy = NewPlatformObject(call.vm, "Landroid/content/IntentFilter;",
                                                    "(Landroid/content/IntentFilter;)V", {dx::VmValue::Ref(filter)});
                context->local_broadcast_filters.emplace_back(receiver, copy);
            }
            auto& vm = call.vm;
            EnsureLocalBatteryBroadcast(vm, context);
            EnsureLocalConnectivityBroadcast(call, context);
            std::vector<dx::VmObjectRef> sticky;
            for (const auto& [_, intent] : context->local_sticky_broadcasts)
                sticky.push_back(intent);
            const auto roots = vm.ProtectReferences(sticky);
            const auto null = dx::VmValue::Ref(dx::VmObjectRef{});
            dx::VmObjectRef first;
            for (const auto intent : sticky) {
                if (!MatchesLocalBroadcast(vm, filter, intent, null)) continue;
                if (!first.IsValid()) first = intent;
                if (receiver.IsValid())
                    DispatchLocalBroadcast(vm, receiver, intent, dx::VmValue::Int(0), null, null, true);
            }
            if (!first.IsValid()) return null;
            return dx::VmValue::Ref(NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V",
                                                      {dx::VmValue::Ref(first)}));
        });
    builder.VirtualMethod("unregisterReceiver", "(Landroid/content/IIntentReceiver;)V",
                          [context](dx::IntrinsicContext& call) {
                              std::erase_if(context->local_broadcast_filters,
                                            [&](const auto& item) { return item.first == call.arguments[0].ref; });
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("finishReceiver", "(Landroid/os/IBinder;ILjava/lang/String;Landroid/os/Bundle;Z)V",
                          [context](dx::IntrinsicContext& call) {
                              auto& queue = context->local_serial_broadcasts;
                              const auto token = call.arguments[0].ref;
                              if (!queue.empty() && token.IsValid() && queue.front().waiting == token &&
                                  context->UptimeMillis() < context->serial_broadcast_deadline_millis.load()) {
                                  auto& item = queue.front();
                                  ClearBroadcastWait(*context);
                                  if (item.ordered) {
                                      item.result_code = call.arguments[1].AsInt();
                                      item.data = call.arguments[2].ref;
                                      item.extras = call.arguments[3].ref;
                                      constexpr int kReceiverNoAbort = 0x08000000;
                                      if (call.arguments[4].AsInt() && !(item.flags & kReceiverNoAbort))
                                          item.targets.clear();
                                  }
                                  DispatchNextLocalBroadcast(call, context);
                              }
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "broadcastIntent",
        "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;Landroid/content/IIntentReceiver;"
        "ILjava/lang/String;Landroid/os/Bundle;Ljava/lang/String;IZZI)I",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[11].AsInt() != 0 || call.arguments[8].AsInt() != -1)
                UnsupportedLocalService(call.vm, "broadcast requires current user and no AppOp");
            using V = dx::VmValue;
            auto& vm = call.vm;
            const auto intent = dx::IntrinsicCall(call).NonNullRef(1, "intent");
            const auto type = call.arguments[2];
            const auto ordered = call.arguments[9].AsInt() != 0;
            if (call.arguments[10].AsInt()) {
                const auto key = LocalStickyAction(vm, context, intent);
                const auto copy =
                    NewPlatformObject(vm, "Landroid/content/Intent;", "(Landroid/content/Intent;)V", {V::Ref(intent)});
                context->local_sticky_broadcasts.insert_or_assign(key, copy);
            }
            const auto component =
                CallAndroidMethod(vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
            const auto component_root = vm.ProtectReferences(std::array{component});
            const auto package = component.IsValid()
                                     ? CallAndroidMethod(vm, component, "getPackageName", "()Ljava/lang/String;").ref
                                     : CallAndroidMethod(vm, intent, "getPackage", "()Ljava/lang/String;").ref;
            const auto required = call.arguments[7].ref;
            std::vector<Broadcast::Target> targets;
            std::vector<dx::VmObjectRef> refs;
            const auto registrations = context->local_broadcast_filters;
            for (const auto& [receiver, filter] : registrations) {
                refs.push_back(receiver);
                refs.push_back(filter);
            }
            const auto roots = vm.ProtectReferences(refs);
            if ((!package.IsValid() || vm.StringUtf8(package) == context->package_name) &&
                (!required.IsValid() || HoldsPermission(context, vm.StringUtf8(required)))) {
                if (!component.IsValid()) {
                    for (const auto& [receiver, filter] : registrations) {
                        if (std::ranges::any_of(targets,
                                                [&](const auto& target) { return target.receiver == receiver; }))
                            continue;
                        if (!MatchesLocalBroadcast(vm, filter, intent, type)) continue;
                        if (!ordered) {
                            DispatchLocalBroadcast(vm, receiver, intent, call.arguments[4], call.arguments[5],
                                                   call.arguments[6], false);
                            targets.push_back({receiver});  // Deduplicate additional filters.
                        } else {
                            const auto priority = CallAndroidMethod(vm, filter, "getPriority", "()I").AsInt();
                            targets.push_back({receiver, nullptr, priority});
                        }
                    }
                }
                if (!ordered) targets.clear();
                const auto flags = CallAndroidMethod(vm, intent, "getFlags", "()I").AsInt();
                if (!(flags & 0x40000000) && context->rom_activities && IsPackageApplicationEnabled(context)) {
                    const auto thread = [&] {
                        const ActivityLock lock(vm, Activities(context));
                        return Activities(context).application_thread;
                    }();
                    const auto name =
                        component.IsValid()
                            ? vm.StringUtf8(
                                  CallAndroidMethod(vm, component, "getClassName", "()Ljava/lang/String;").ref)
                            : std::string{};
                    const auto& process = context->application_process_name.empty() ? context->package_name
                                                                                    : context->application_process_name;
                    for (const auto& receiver : context->receiver_components) {
                        if (!thread.IsValid() || !IsPackageComponentEnabled(context, receiver.name, receiver.enabled) ||
                            (!receiver.process_name.empty() && receiver.process_name != process) ||
                            std::ranges::any_of(targets, [&](const auto& target) {
                                return target.manifest && target.manifest->name == receiver.name;
                            }))
                            continue;
                        if (component.IsValid()) {
                            if (name == receiver.name) targets.push_back({thread, &receiver});
                            continue;
                        }
                        for (const auto& declaration : receiver.intent_filters) {
                            const auto filter = MaterializeIntentFilter(vm, declaration);
                            const auto filter_root = vm.ProtectReferences(std::array{filter});
                            if (MatchesLocalBroadcast(vm, filter, intent, type)) {
                                targets.push_back({thread, &receiver, declaration.priority});
                                break;
                            }
                        }
                    }
                }
            }
            if (!targets.empty() || call.arguments[3].ref.IsValid()) {
                std::stable_sort(targets.begin(), targets.end(),
                                 [](const auto& a, const auto& b) { return a.priority > b.priority; });
                const auto flags = CallAndroidMethod(vm, intent, "getFlags", "()I").AsInt();
                const auto action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;").ref;
                Broadcast item{.intent = intent,
                               .result_to = call.arguments[3].ref,
                               .data = call.arguments[5].ref,
                               .extras = call.arguments[6].ref,
                               .waiting = dx::VmObjectRef{},
                               .targets = {targets.begin(), targets.end()},
                               .result_code = call.arguments[4].AsInt(),
                               .flags = flags,
                               .ordered = ordered,
                               .action = action.IsValid() ? vm.StringUtf8(action) : std::string{},
                               .waiting_receiver = {}};
                context->local_serial_broadcasts.push_back(std::move(item));
                DispatchNextLocalBroadcast(call, context);
            }
            return V::Int(0);
        });
    builder.VirtualMethod("unbroadcastIntent", "(Landroid/app/IApplicationThread;Landroid/content/Intent;I)V",
                          [context](dx::IntrinsicContext& call) {
                              if (call.arguments[2].AsInt() != 0)
                                  UnsupportedLocalService(call.vm, "sticky broadcast outside current user");
                              const auto intent = dx::IntrinsicCall(call).NonNullRef(1, "intent");
                              context->local_sticky_broadcasts.erase(LocalStickyAction(call.vm, context, intent));
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "startService",
        "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;I)Landroid/content/ComponentName;",
        [context](dx::IntrinsicContext& call) {
            RequireRomServiceRequest(call, call.arguments[3].AsInt());
            const auto intent = dx::IntrinsicCall(call).NonNullRef(1, "service");
            const auto target = ResolveServiceTarget(call, context, intent, call.arguments[2].ref, "startService");
            if (context->process_stopping || !IsPackageApplicationEnabled(context) || !target.declaration ||
                !IsPackageComponentEnabled(context, target.declaration->name, target.declaration->enabled))
                return dx::VmValue::Ref(dx::VmObjectRef{});
            if (!target.hostable) {
                RecordSecondaryProcessService(call.vm, "startService", *target.declaration);
                return dx::VmValue::Ref(dx::VmObjectRef{});
            }
            const auto thread = dx::IntrinsicCall(call).NonNullRef(0, "application thread");
            const auto copy = ServiceIntentCopy(call.vm, intent);
            const auto roots = call.vm.ProtectReferences(std::array{copy});
            auto& service = EnsureRomService(call, context, thread, *target.declaration);
            if (service.start_id == std::numeric_limits<std::int32_t>::max())
                UnsupportedLocalService(call.vm, "service start ID exhausted");
            if (!service.connections.empty()) BindRomService(call.vm, service, service.bind_intent);
            const auto next_id = service.start_id + 1;
            static_cast<void>(CallAndroidMethod(
                call.vm, thread, "scheduleServiceArgs", "(Landroid/os/IBinder;ZIILandroid/content/Intent;)V",
                {dx::VmValue::Ref(service.token), dx::VmValue::Int(0), dx::VmValue::Int(next_id), dx::VmValue::Int(0),
                 dx::VmValue::Ref(copy)}));
            service.start_id = next_id;
            service.started = true;
            return dx::VmValue::Ref(service.component);
        });
    builder.VirtualMethod(
        "stopService", "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;I)I",
        [context](dx::IntrinsicContext& call) {
            RequireRomServiceRequest(call, call.arguments[3].AsInt());
            const auto target = ResolveServiceTarget(call, context, dx::IntrinsicCall(call).NonNullRef(1, "service"),
                                                     call.arguments[2].ref, "stopService");
            if (!target.declaration) return dx::VmValue::Int(0);
            const auto found = context->rom_services.find(target.declaration->name);
            if (found == context->rom_services.end() || !found->second.started) return dx::VmValue::Int(0);
            found->second.started = false;
            RetireRomService(call.vm, *context, found);
            return dx::VmValue::Int(1);
        });
    builder.VirtualMethod("stopServiceToken", "(Landroid/content/ComponentName;Landroid/os/IBinder;I)Z",
                          [context](dx::IntrinsicContext& call) {
                              const auto found = FindRomServiceByToken(*context, call.arguments[1].ref);
                              const auto id = call.arguments[2].AsInt();
                              if (found == context->rom_services.end() || !found->second.started ||
                                  (id != -1 && id != found->second.start_id))
                                  return dx::VmValue::Int(0);
                              found->second.started = false;
                              RetireRomService(call.vm, *context, found);
                              return dx::VmValue::Int(1);
                          });
    builder.VirtualMethod(
        "bindService",
        "(Landroid/app/IApplicationThread;Landroid/os/IBinder;Landroid/content/Intent;Ljava/lang/String;"
        "Landroid/app/IServiceConnection;II)I",
        [context](dx::IntrinsicContext& call) {
            RequireRomServiceRequest(call, call.arguments[6].AsInt());
            auto& vm = call.vm;
            const auto intent = dx::IntrinsicCall(call).NonNullRef(2, "service");
            if (const auto* target = MatchGooglePlayService(vm, intent); target && context->google_play) {
                const auto flags = call.arguments[5].AsInt();
                if ((flags & ~(kBindAutoCreate | kBindDebugUnbind | kBindWaivePriority | kGmsBindPriorityFlags)) != 0)
                    UnsupportedLocalService(vm, "unsupported local bind flags");
                if (context->process_stopping || !IsPackageApplicationEnabled(context) || !(flags & kBindAutoCreate))
                    return dx::VmValue::Int(0);
                const auto connection = dx::IntrinsicCall(call).NonNullRef(4, "connection");
                for (const auto& [name, binding] : context->google_play_bindings)
                    if (name != target->name &&
                        std::ranges::find(binding.connections, connection) != binding.connections.end())
                        UnsupportedLocalService(vm, "one connection cannot bind multiple components");
                if (std::ranges::any_of(context->rom_services, [&](const auto& entry) {
                        const auto& local = entry.second.connections;
                        return std::ranges::find(local, connection, &RomService::Connection::dispatcher) != local.end();
                    }))
                    UnsupportedLocalService(vm, "one connection cannot bind multiple components");
                auto& bindings = context->google_play_bindings;
                const auto bound = [&] {
                    const auto found = bindings.find(target->name);
                    return found != bindings.end() &&
                           std::ranges::find(found->second.connections, connection) != found->second.connections.end();
                };
                if (bound()) return dx::VmValue::Int(1);
                // Constructing Java objects can hand the VM lock to a thread that binds or
                // unbinds this service, so no binding reference is held across it.
                const auto name = NewGooglePlayComponentName(vm, *target);
                const auto name_root = vm.ProtectReferences(std::array{name});
                const auto current = bindings.find(target->name);
                auto binder = current == bindings.end() ? dx::VmObjectRef{} : current->second.binder;
                if (!binder.IsValid()) binder = ConstructGooglePlayBinder(vm, *target);
                if (bound()) return dx::VmValue::Int(1);
                auto& binding = bindings[std::string(target->name)];
                if (binding.binder.IsValid())
                    binder = binding.binder;
                else
                    binding.binder = binder;
                binding.connections.push_back(connection);
                const auto binder_root = vm.ProtectReferences(std::array{binder});
                NotifyRomServiceConnection(vm, connection, name, binder);
                if (auto* logger = vm.Log())
                    logger->Write(base::LogLevel::info, "runtime.android.google_play", "bound local Play service", {},
                                  {{"component", std::string(target->name)}},
                                  {.mode = base::RateLimitMode::first_and_count});
                return dx::VmValue::Int(1);
            }
            if (context->google_play) RecordAbsentGooglePlayService(vm, intent);
            const auto target = ResolveServiceTarget(call, context, intent, call.arguments[3].ref, "bindService");
            if (context->process_stopping || !IsPackageApplicationEnabled(context) || !target.declaration ||
                !IsPackageComponentEnabled(context, target.declaration->name, target.declaration->enabled))
                return dx::VmValue::Int(0);
            if (!target.hostable) {
                RecordSecondaryProcessService(vm, "bindService", *target.declaration);
                return dx::VmValue::Int(0);
            }
            if (vm.CurrentContextToken() != 1) UnsupportedLocalService(vm, "local bind requires the main thread");
            const auto flags = call.arguments[5].AsInt();
            if ((flags & ~(kBindAutoCreate | kBindDebugUnbind | kBindWaivePriority)) != 0)
                UnsupportedLocalService(vm, "unsupported local bind flags");
            const bool auto_create = (flags & kBindAutoCreate) != 0;
            const auto thread = dx::IntrinsicCall(call).NonNullRef(0, "application thread");
            const auto connection = dx::IntrinsicCall(call).NonNullRef(4, "connection");
            for (const auto& [name, binding] : context->google_play_bindings)
                if (std::ranges::find(binding.connections, connection) != binding.connections.end())
                    UnsupportedLocalService(vm, "one connection cannot bind multiple components");
            RomService::Connection* existing = nullptr;
            for (auto& [name, service] : context->rom_services) {
                const auto found =
                    std::ranges::find(service.connections, connection, &RomService::Connection::dispatcher);
                if (found == service.connections.end()) continue;
                if (name != target.declaration->name)
                    UnsupportedLocalService(vm, "one connection cannot bind multiple components");
                if (!auto_create || found->auto_create) return dx::VmValue::Int(1);
                existing = &*found;
                break;
            }
            const auto copy = ServiceIntentCopy(vm, intent);
            const auto root = vm.ProtectReferences(std::array{copy});
            auto& service = auto_create ? EnsureRomService(call, context, thread, *target.declaration)
                                        : context->rom_services[target.declaration->name];
            if (service.token.IsValid()) {
                BindRomService(vm, service, service.connections.empty() ? copy : service.bind_intent);
            } else if (service.connections.empty()) {
                service.component = ServiceComponentName(vm, context, *target.declaration);
                service.bind_intent = copy;
            }
            if (existing) {
                existing->auto_create = true;
            } else {
                service.connections.push_back({connection, auto_create});
                if (service.published) NotifyRomServiceConnection(vm, connection, service.component, service.binder);
            }
            return dx::VmValue::Int(1);
        });
    builder.VirtualMethod("publishService", "(Landroid/os/IBinder;Landroid/content/Intent;Landroid/os/IBinder;)V",
                          [context](dx::IntrinsicContext& call) {
                              const auto found = FindRomServiceByToken(*context, call.arguments[0].ref);
                              if (found == context->rom_services.end() || !found->second.bound)
                                  return dx::VmValue::Void();
                              auto& service = found->second;
                              service.binder = call.arguments[2].ref;
                              service.published = true;
                              NotifyRomServiceConnections(call.vm, service, service.binder);
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "unbindService", "(Landroid/app/IServiceConnection;)Z", [context](dx::IntrinsicContext& call) {
            const auto connection = dx::IntrinsicCall(call).NonNullRef(0, "connection");
            for (auto it = context->google_play_bindings.begin(); it != context->google_play_bindings.end(); ++it) {
                if (std::erase(it->second.connections, connection) == 0) continue;
                if (it->second.connections.empty()) context->google_play_bindings.erase(it);
                return dx::VmValue::Int(1);
            }
            const auto found = std::ranges::find_if(context->rom_services, [&](const auto& entry) {
                const auto& connections = entry.second.connections;
                return std::ranges::find(connections, connection, &RomService::Connection::dispatcher) !=
                       connections.end();
            });
            if (found == context->rom_services.end()) return dx::VmValue::Int(0);
            if (call.vm.CurrentContextToken() != 1)
                UnsupportedLocalService(call.vm, "local unbind requires the main thread");
            auto& service = found->second;
            std::erase_if(service.connections, [&](const auto& record) { return record.dispatcher == connection; });
            if (service.connections.empty()) UnbindRomService(call.vm, service);
            RetireRomService(call.vm, *context, found);
            return dx::VmValue::Int(1);
        });
    builder.VirtualMethod("unbindFinished", "(Landroid/os/IBinder;Landroid/content/Intent;Z)V",
                          [context](dx::IntrinsicContext& call) {
                              const auto found = FindRomServiceByToken(*context, call.arguments[0].ref);
                              if (found != context->rom_services.end() && !found->second.bound)
                                  found->second.rebind = call.arguments[2].AsInt() != 0;
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("serviceDoneExecuting", "(Landroid/os/IBinder;III)V",
                          [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
}

}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {
void ShutdownLocalServices(DexVmAndroidContext& context) {
    context.rom_services.clear();
    context.google_play_bindings.clear();
    context.local_play_licenses.clear();
    context.local_broadcast_filters.clear();
    context.local_serial_broadcasts.clear();
    android_intrinsics::SetBroadcastDeadline(context, android_intrinsics::kNoBroadcastDeadline);
    context.device_state.audio.media_button_receivers.clear();
    context.local_sticky_broadcasts.clear();
}
}  // namespace ogplay::runtime
