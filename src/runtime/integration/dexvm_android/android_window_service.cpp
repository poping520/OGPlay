#include "rom_window.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "rom_input.h"
#include "rom_activity.h"

#include <algorithm>

#include <bit>
#include <string>
#include <vector>

namespace ogplay::runtime::android_intrinsics {
namespace {
using V = dx::VmValue;

template <class F>
dx::IntrinsicHandler WindowCall(F fn) {
    return [fn](dx::IntrinsicContext& c) -> V {
        try {
            return fn(c);
        } catch (const std::invalid_argument& e) {
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", e.what()};
        } catch (const std::length_error& e) {
            throw dx::VmJavaThrow{"Landroid/view/Surface$OutOfResourcesException;", e.what()};
        }
    };
}

RomWindowState::Client& Client(RomWindowState& state, dx::VmObjectRef binder) {
    const auto found = state.clients.find(binder.Value());
    if (found == state.clients.end()) throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "unknown IWindow"};
    return found->second;
}

void FocusChanged(dx::Interpreter& vm, const Context& context, RomWindowState& state, WindowId previous) {
    const auto current = state.system.Focus();
    if (current == previous) return;
    // Snapshot references: callback implementations may reenter this service.
    std::vector<std::pair<dx::VmObjectRef, bool>> callbacks;
    for (const auto& [_, client] : state.clients)
        if (client.window == previous || client.window == current)
            callbacks.emplace_back(client.binder, client.window == current);
    std::stable_sort(callbacks.begin(), callbacks.end(),
                     [](const auto& a, const auto& b) { return a.second < b.second; });
    const auto focused =
        std::ranges::find_if(state.clients, [&](const auto& item) { return item.second.window == current; });
    std::vector<dx::VmObjectRef> refs;
    for (const auto& [binder, _] : callbacks)
        refs.push_back(binder);
    const auto roots = vm.ProtectReferences(refs);
    SetRomInputWindowFocus(vm, context, focused == state.clients.end() ? dx::VmObjectRef{} : focused->second.binder);
    for (const auto& [binder, focused] : callbacks) {
        const auto client = state.clients.find(binder.Value());
        if (client == state.clients.end() || !state.system.Exists(client->second.window)) continue;
        static_cast<void>(CallAndroidMethod(vm, binder, "windowFocusChanged", "(ZZ)V",
                                            {V::Int(focused), V::Int(state.system.InTouchMode())}));
    }
}
}  // namespace

RomWindowState& RomWindows(const Context& context) {
    if (!context->rom_windows) {
        context->rom_windows = std::make_shared<RomWindowState>(context->surface_width, context->surface_height);
        if (context->rom_activities) {
            for (const auto& r : context->rom_activities->stack)
                context->rom_windows->system.SetApplicationVisible(r.token.Value(), r.visible);
            context->rom_windows->system.SetApplicationCovered(context->rom_activities->external_cover);
        }
    }
    return *context->rom_windows;
}

void ResizeRomDisplay(dx::Interpreter& vm, const Context& context) {
    auto& s = RomWindows(context);
    QueueRomWindowInput(vm, context, s.system.CancelTouch());
    s.system.ResizeDisplay(static_cast<int>(context->surface_width), static_cast<int>(context->surface_height));
    const auto empty = NewPlatformObject(vm, "Landroid/graphics/Rect;", "()V", {});
    const auto frame = NewPlatformObject(vm, "Landroid/graphics/Rect;", "()V", {});
    const auto roots = vm.ProtectReferences(std::array{empty, frame});
    for (auto& [_, client] : s.clients) {
        const auto rect = s.system.Frame(client.window);
        WriteWindowRect(vm, frame, rect);
        static_cast<void>(CallAndroidMethod(
            vm, client.binder, "resized",
            "(Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Rect;ZLandroid/content/res/Configuration;)V",
            {V::Ref(frame), V::Ref(empty), V::Ref(empty), V::Ref(empty), V::Int(1), V::Ref(dx::VmObjectRef{})}));
    }
}

void SetRomApplicationVisibility(dx::Interpreter& vm, const Context& context, dx::VmObjectRef token, bool visible) {
    if (!context->rom_windows) return;
    auto& s = *context->rom_windows;
    const auto focus = s.system.Focus();
    if (!visible) QueueRomWindowInput(vm, context, s.system.CancelApplicationTouch(token.Value()));
    s.system.SetApplicationVisible(token.Value(), visible);
    FocusChanged(vm, context, s, focus);
}

void SetRomApplicationOpening(const Context& context, bool opening) {
    if (context->rom_windows) context->rom_windows->system.SetApplicationOpening(opening);
}

void SetRomApplicationCovered(dx::Interpreter& vm, const Context& context, bool covered) {
    if (!context->rom_windows) return;
    auto& s = *context->rom_windows;
    const auto focus = s.system.Focus();
    QueueRomWindowInput(vm, context, s.system.SetApplicationCovered(covered));
    FocusChanged(vm, context, s, focus);
}

dx::Slot& WindowField(dx::Interpreter& vm, dx::VmObjectRef object, const char* name, const char* type) {
    if (!object.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", name};
    const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(object), name, type);
    if (!field) throw std::logic_error("ROM window field missing: " + std::string(name));
    return vm.Model().InstanceSlots(object)[vm.Linker().Field(*field).slot];
}

// Logs the visible text of a dialog, panel or other non-Activity window as the app adds it, so a
// game's error or prompt dialog is readable from the run log. Reads only; failures are ignored.
void LogWindowText(dx::Interpreter& vm, dx::VmObjectRef window, std::int32_t type) {
    constexpr std::int32_t kTypeBaseApplication = 1;
    constexpr std::size_t kMaxNodes = 256, kMaxBytes = 240;
    if (type == kTypeBaseApplication || vm.Log() == nullptr) return;
    try {
        const auto ancestor =
            dx::VmObjectRef{WindowField(vm, window, "mViewAncestor", "Ljava/lang/ref/WeakReference;").bits};
        if (!ancestor.IsValid()) return;
        const auto root_impl = CallAndroidMethod(vm, ancestor, "get", "()Ljava/lang/Object;").ref;
        if (!root_impl.IsValid()) return;
        const auto root_impl_root = vm.ProtectReferences(std::array{root_impl});
        const auto view = dx::VmObjectRef{WindowField(vm, root_impl, "mView", "Landroid/view/View;").bits};
        if (!view.IsValid()) return;
        auto& linker = vm.Linker();
        const auto text_view = linker.ResolveDescriptor("Landroid/widget/TextView;");
        const auto view_group = linker.ResolveDescriptor("Landroid/view/ViewGroup;");
        std::vector<dx::VmObjectRef> pending{view};
        std::string text;
        for (std::size_t visited = 0; !pending.empty() && visited < kMaxNodes && text.size() < kMaxBytes; ++visited) {
            const auto node = pending.back();
            pending.pop_back();
            const auto roots = vm.ProtectReferences(pending);
            const auto node_root = vm.ProtectReferences(std::array{node});
            if (CallAndroidMethod(vm, node, "getVisibility", "()I").AsInt() != 0) continue;
            const auto type_id = vm.Model().ObjectClass(node);
            if (linker.IsAssignable(text_view, type_id)) {
                const auto chars = CallAndroidMethod(vm, node, "getText", "()Ljava/lang/CharSequence;").ref;
                if (!chars.IsValid()) continue;
                const auto value = vm.StringUtf8(CallAndroidMethod(vm, chars, "toString", "()Ljava/lang/String;").ref);
                if (value.empty()) continue;
                if (!text.empty()) text += " | ";
                text += value;
            } else if (linker.IsAssignable(view_group, type_id)) {
                // Reverse order keeps the depth-first walk in reading order.
                for (auto i = CallAndroidMethod(vm, node, "getChildCount", "()I").AsInt(); i-- > 0;)
                    pending.push_back(
                        CallAndroidMethod(vm, node, "getChildAt", "(I)Landroid/view/View;", {V::Int(i)}).ref);
            }
        }
        if (text.empty()) return;
        if (text.size() > kMaxBytes) {
            auto cut = kMaxBytes;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U)
                --cut;
            text.resize(cut);
            text += "...";
        }
        vm.Log()->Write(base::LogLevel::info, "runtime.android.window", "window text", {},
                        {{"type", std::to_string(type)}, {"text", text}});
    } catch (const dx::VmJavaThrow&) {
    } catch (const std::exception&) {
    }
}

void WriteWindowRect(dx::Interpreter& vm, dx::VmObjectRef object, WindowRect rect) {
    if (!object.IsValid()) return;
    for (const auto& [name, value] : std::array{std::pair{"left", rect.left}, std::pair{"top", rect.top},
                                                std::pair{"right", rect.right}, std::pair{"bottom", rect.bottom}})
        WindowField(vm, object, name, "I") = {static_cast<std::uint32_t>(value), dx::SlotTag::cat1};
}

WindowAttributes ReadWindowAttributes(dx::Interpreter& vm, const Context& context, dx::VmObjectRef attrs) {
    const auto i = [&](const char* name) {
        return std::bit_cast<std::int32_t>(WindowField(vm, attrs, name, "I").bits);
    };
    const auto f = [&](const char* name) { return std::bit_cast<float>(WindowField(vm, attrs, name, "F").bits); };
    WindowAttributes result;
    result.type = i("type");
    result.flags = i("flags");
    result.format = i("format");
    result.width = i("width");
    result.height = i("height");
    result.x = i("x");
    result.y = i("y");
    result.gravity = i("gravity");
    result.alpha = f("alpha");
    result.horizontal_margin = f("horizontalMargin");
    result.vertical_margin = f("verticalMargin");
    result.application_token = WindowField(vm, attrs, "token", "Landroid/os/IBinder;").bits;
    if (result.type >= 1000 && result.type <= 1004) {
        const auto token = WindowField(vm, attrs, "token", "Landroid/os/IBinder;").bits;
        const auto found = RomWindows(context).clients.find(token);
        if (found == RomWindows(context).clients.end())
            throw dx::VmJavaThrow{"Landroid/view/WindowManager$BadTokenException;", "unknown subwindow token"};
        result.parent = found->second.window;
        result.application_token = found->second.attributes.application_token;
    }
    return result;
}

void AddWindowManagerMethods(dx::IntrinsicClassBuilder& builder, const Context& context) {
    builder.VirtualMethod(
        "openSession",
        "(Lcom/android/internal/view/IInputMethodClient;Lcom/android/internal/view/IInputContext;)Landroid/view/IWindowSession;",
        [context](dx::IntrinsicContext& c) {
            const auto input_method =
                GetLocalServiceInterface(c.vm, "input_method", "Lcom/android/internal/view/IInputMethodManager$Stub;",
                                         "Lcom/android/internal/view/IInputMethodManager;");
            static_cast<void>(CallAndroidMethod(
                c.vm, input_method, "addClient",
                "(Lcom/android/internal/view/IInputMethodClient;Lcom/android/internal/view/IInputContext;II)V",
                {c.arguments[0], c.arguments[1], V::Int(static_cast<int>(context->application_uid)),
                 V::Int(kGuestProcessId)}));
            auto& state = RomWindows(context);
            if (!state.session.IsValid())
                state.session = NewPlatformObject(c.vm, "Lorg/ogplay/framework/LocalWindowSession;", "()V", {});
            return V::Ref(state.session);
        });
    for (const auto* method : {"getInitialDisplaySize", "getBaseDisplaySize"})
        builder.VirtualMethod(method, "(ILandroid/graphics/Point;)V", [context](dx::IntrinsicContext& c) {
            if (c.arguments[0].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "only the default display exists"};
            auto point = dx::IntrinsicCall(c).NonNullRef(1, "size");
            WindowField(c.vm, point, "x", "I") = {context->surface_width, dx::SlotTag::cat1};
            WindowField(c.vm, point, "y", "I") = {context->surface_height, dx::SlotTag::cat1};
            return V::Void();
        });
    for (const auto* method : {"getInitialDisplayDensity", "getBaseDisplayDensity"})
        builder.VirtualMethod(method, "(I)I", [context](dx::IntrinsicContext& c) {
            if (c.arguments[0].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "only the default display exists"};
            return V::Int(DeviceDensityDpi(context));
        });
    builder.VirtualMethod("hasNavigationBar", "()Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    builder.VirtualMethod("getRotation", "()I",
                          [context](dx::IntrinsicContext&) { return V::Int(context->device_state.display.rotation); });
    builder.VirtualMethod(
        "removeRotationWatcher", "(Landroid/view/IRotationWatcher;)V", [context](dx::IntrinsicContext& call) {
            const auto watcher = dx::IntrinsicCall(call).NonNullRef(0, "rotation watcher");
            const auto binder = CallAndroidMethod(call.vm, watcher, "asBinder", "()Landroid/os/IBinder;").ref;
            std::erase_if(context->device_state.display.watchers,
                          [binder](const auto& entry) { return entry.binder == binder; });
            return V::Void();
        });
    builder.VirtualMethod("setInTouchMode", "(Z)V", [context](dx::IntrinsicContext& c) {
        RomWindows(context).system.SetInTouchMode(c.arguments[0].AsInt() != 0);
        return V::Void();
    });
    DenyServiceMethod(builder, "addAppToken", "(ILandroid/view/IApplicationToken;IIIZZII)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "addWindowToken", "(Landroid/os/IBinder;I)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "clearForcedDisplayDensity", "(I)V", "WRITE_SECURE_SETTINGS");
    DenyServiceMethod(builder, "clearForcedDisplaySize", "(I)V", "WRITE_SECURE_SETTINGS");
    builder.VirtualMethod("closeSystemDialogs", "(Ljava/lang/String;)V",
                          [](dx::IntrinsicContext&) { return V::Void(); });
    builder.VirtualMethod("disableKeyguard", "(Landroid/os/IBinder;Ljava/lang/String;)V",
                          [context](dx::IntrinsicContext&) {
                              RequireServicePermission(context, "DISABLE_KEYGUARD");
                              return V::Void();
                          });
    builder.VirtualMethod("dismissKeyguard", "()V", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "DISABLE_KEYGUARD");
        return V::Void();
    });
    DenyServiceMethod(builder, "executeAppTransition", "()V", "MANAGE_APP_TOKENS");
    builder.VirtualMethod(
        "exitKeyguardSecurely", "(Landroid/view/IOnKeyguardExitResult;)V", [context](dx::IntrinsicContext& c) {
            RequireServicePermission(context, "DISABLE_KEYGUARD");
            const auto callback = c.arguments[0].ref;
            if (callback.IsValid())
                static_cast<void>(CallAndroidMethod(c.vm, callback, "onKeyguardExitResult", "(Z)V", {V::Int(1)}));
            return V::Void();
        });
    DenyServiceMethod(builder, "freezeRotation", "(I)V", "SET_ORIENTATION");
    // Window transitions are disabled. App ValueAnimator duration keeps its default scale.
    builder.VirtualMethod("getAnimationScale", "(I)F",
                          [](dx::IntrinsicContext& c) { return V::Float(c.arguments[0].AsInt() == 2 ? 1.0F : 0.0F); });
    builder.VirtualMethod("getAnimationScales", "()[F", [](dx::IntrinsicContext& c) {
        const auto scales =
            c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[F"), JniPrimitiveKind::float_value, 3);
        c.vm.Model().SetPrimitiveElement(scales, 2, std::bit_cast<std::uint32_t>(1.0F));
        return V::Ref(scales);
    });
    builder.VirtualMethod("getAppOrientation", "(Landroid/view/IApplicationToken;)I",
                          [](dx::IntrinsicContext&) { return V::Int(-1); });
    DenyServiceMethod(builder, "getCompatibleMagnificationSpecForWindow",
                      "(Landroid/os/IBinder;)Landroid/view/MagnificationSpec;", "MAGNIFY_DISPLAY");
    DenyServiceMethod(builder, "getFocusedWindowToken", "()Landroid/os/IBinder;", "RETRIEVE_WINDOW_INFO");
    builder.VirtualMethod("getPendingAppTransition", "()I", [](dx::IntrinsicContext&) { return V::Int(-1); });
    builder.VirtualMethod("getPreferredOptionsPanelGravity", "()I", [context](dx::IntrinsicContext&) {
        return V::Int(context->surface_width < context->surface_height ? 81 : 85);
    });
    DenyServiceMethod(builder, "getWindowFrame", "(Landroid/os/IBinder;Landroid/graphics/Rect;)V",
                      "RETRIEVE_WINDOW_INFO");
    builder.VirtualMethod("inputMethodClientHasFocus", "(Lcom/android/internal/view/IInputMethodClient;)Z",
                          [](dx::IntrinsicContext&) { return V::Int(0); });
    builder.VirtualMethod("isRotationFrozen", "()Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    builder.VirtualMethod("isSafeModeEnabled", "()Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    builder.VirtualMethod("isViewServerRunning", "()Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    DenyServiceMethod(builder, "lockNow", "(Landroid/os/Bundle;)V", "DEVICE_POWER");
    builder.VirtualMethod("overridePendingAppTransition", "(Ljava/lang/String;IILandroid/os/IRemoteCallback;)V",
                          [](dx::IntrinsicContext&) { return V::Void(); });
    builder.VirtualMethod("overridePendingAppTransitionScaleUp", "(IIII)V",
                          [](dx::IntrinsicContext&) { return V::Void(); });
    builder.VirtualMethod("overridePendingAppTransitionThumb",
                          "(Landroid/graphics/Bitmap;IILandroid/os/IRemoteCallback;Z)V",
                          [](dx::IntrinsicContext&) { return V::Void(); });
    DenyServiceMethod(builder, "pauseKeyDispatching", "(Landroid/os/IBinder;)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "prepareAppTransition", "(IZ)V", "MANAGE_APP_TOKENS");
    builder.VirtualMethod("reenableKeyguard", "(Landroid/os/IBinder;)V", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "DISABLE_KEYGUARD");
        return V::Void();
    });
    DenyServiceMethod(builder, "removeAppToken", "(Landroid/os/IBinder;)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "removeWindowToken", "(Landroid/os/IBinder;)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "resumeKeyDispatching", "(Landroid/os/IBinder;)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "screenshotApplications", "(Landroid/os/IBinder;IIIZ)Landroid/graphics/Bitmap;",
                      "READ_FRAME_BUFFER");
    DenyServiceMethod(builder, "setAnimationScale", "(IF)V", "SET_ANIMATION_SCALE");
    DenyServiceMethod(builder, "setAnimationScales", "([F)V", "SET_ANIMATION_SCALE");
    DenyServiceMethod(builder, "setAppGroupId", "(Landroid/os/IBinder;I)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setAppOrientation", "(Landroid/view/IApplicationToken;I)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(
        builder, "setAppStartingWindow",
        "(Landroid/os/IBinder;Ljava/lang/String;ILandroid/content/res/CompatibilityInfo;Ljava/lang/CharSequence;IIIILandroid/os/IBinder;Z)V",
        "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setAppVisibility", "(Landroid/os/IBinder;Z)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setAppWillBeHidden", "(Landroid/os/IBinder;)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setEventDispatching", "(Z)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setFocusedApp", "(Landroid/os/IBinder;Z)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setForcedDisplayDensity", "(II)V", "WRITE_SECURE_SETTINGS");
    DenyServiceMethod(builder, "setForcedDisplaySize", "(III)V", "WRITE_SECURE_SETTINGS");
    DenyServiceMethod(builder, "setInputFilter", "(Landroid/view/IInputFilter;)V", "FILTER_EVENTS");
    DenyServiceMethod(builder, "setMagnificationCallbacks", "(Landroid/view/IMagnificationCallbacks;)V",
                      "MAGNIFY_DISPLAY");
    DenyServiceMethod(builder, "setMagnificationSpec", "(Landroid/view/MagnificationSpec;)V", "MAGNIFY_DISPLAY");
    DenyServiceMethod(builder, "setNewConfiguration", "(Landroid/content/res/Configuration;)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "setOverscan", "(IIIII)V", "WRITE_SECURE_SETTINGS");
    builder.VirtualMethod("setStrictModeVisualIndicatorPreference", "(Ljava/lang/String;)V",
                          [](dx::IntrinsicContext& c) {
                              RecordUiDegraded(c.vm, "StrictMode visual indicator");
                              return V::Void();
                          });
    builder.VirtualMethod("setTouchExplorationEnabled", "(Z)V", [](dx::IntrinsicContext&) { return V::Void(); });
    builder.VirtualMethod("showStrictModeViolation", "(Z)V", [](dx::IntrinsicContext& c) {
        RecordUiDegraded(c.vm, "StrictMode visual indicator");
        return V::Void();
    });
    DenyServiceMethod(builder, "startAppFreezingScreen", "(Landroid/os/IBinder;I)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "startFreezingScreen", "(II)V", "FREEZE_SCREEN");
    builder.VirtualMethod("startViewServer", "(I)Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    DenyServiceMethod(builder, "statusBarVisibilityChanged", "(I)V", "STATUS_BAR");
    DenyServiceMethod(builder, "stopAppFreezingScreen", "(Landroid/os/IBinder;Z)V", "MANAGE_APP_TOKENS");
    DenyServiceMethod(builder, "stopFreezingScreen", "()V", "FREEZE_SCREEN");
    builder.VirtualMethod("stopViewServer", "()Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    DenyServiceMethod(builder, "thawRotation", "()V", "SET_ORIENTATION");
    DenyServiceMethod(builder, "updateOrientationFromAppTokens",
                      "(Landroid/content/res/Configuration;Landroid/os/IBinder;)Landroid/content/res/Configuration;",
                      "MANAGE_APP_TOKENS");
    builder.VirtualMethod("updateRotation", "(ZZ)V", [](dx::IntrinsicContext&) { return V::Void(); });
    builder.VirtualMethod("waitForWindowDrawn", "(Landroid/os/IBinder;Landroid/os/IRemoteCallback;)Z",
                          [](dx::IntrinsicContext&) { return V::Int(0); });
}

namespace {
void RequireAccessibilityUser(int user) {
    if (user != 0 && user != -2 && user != -3)
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Accessibility request outside the current user"};
}
}  // namespace

Decl Declare_local_AccessibilityService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalAccessibilityService;",
                                                    "Landroid/view/accessibility/IAccessibilityManager$Stub;");
    builder.VirtualMethod("addClient", "(Landroid/view/accessibility/IAccessibilityManagerClient;I)I",
                          [context](dx::IntrinsicContext& call) {
                              RequireAccessibilityUser(call.arguments[1].AsInt());
                              context->device_state.accessibility.clients.insert(
                                  dx::IntrinsicCall(call).NonNullRef(0, "client"));
                              return V::Int(0);
                          });
    const auto empty_list = [](dx::IntrinsicContext& c) {
        RequireAccessibilityUser(c.arguments.back().AsInt());
        return V::Ref(NewPlatformObject(c.vm, "Ljava/util/ArrayList;", "()V", {}));
    };
    builder.VirtualMethod("getInstalledAccessibilityServiceList", "(I)Ljava/util/List;", empty_list);
    builder.VirtualMethod("getEnabledAccessibilityServiceList", "(II)Ljava/util/List;", empty_list);
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{
                "registerUiTestAutomationService",
                "(Landroid/os/IBinder;Landroid/accessibilityservice/IAccessibilityServiceClient;Landroid/accessibilityservice/AccessibilityServiceInfo;)V"},
        }) {
        DenyServiceMethod(builder, name, descriptor, "RETRIEVE_WINDOW_CONTENT");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"temporaryEnableAccessibilityStateUntilKeyguardRemoved", "(Landroid/content/ComponentName;Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "TEMPORARY_ENABLE_ACCESSIBILITY");
    }

    builder.VirtualMethod(
        "unregisterUiTestAutomationService", "(Landroid/accessibilityservice/IAccessibilityServiceClient;)V",
        [](dx::IntrinsicContext&) -> dx::VmValue {
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "No automation service registered"};
        });
    builder.VirtualMethod("interrupt", "(I)V", [](dx::IntrinsicContext& call) {
        RequireAccessibilityUser(call.arguments[0].AsInt());
        return V::Void();
    });
    builder.VirtualMethod("sendAccessibilityEvent", "(Landroid/view/accessibility/AccessibilityEvent;I)Z",
                          [](dx::IntrinsicContext& call) {
                              RequireAccessibilityUser(call.arguments[1].AsInt());
                              return V::Int(1);  // Disabled, so the caller can recycle the event.
                          });
    builder.VirtualMethod("addAccessibilityInteractionConnection",
                          "(Landroid/view/IWindow;Landroid/view/accessibility/IAccessibilityInteractionConnection;I)I",
                          [context](dx::IntrinsicContext& call) {
                              RequireAccessibilityUser(call.arguments[2].AsInt());
                              const auto token = dx::IntrinsicCall(call).NonNullRef(0, "window");
                              const auto connection = dx::IntrinsicCall(call).NonNullRef(1, "connection");
                              const auto id = context->device_state.accessibility.next_window_id++;
                              context->device_state.accessibility.connections.insert_or_assign(token, connection);
                              return V::Int(id);
                          });
    builder.VirtualMethod("removeAccessibilityInteractionConnection", "(Landroid/view/IWindow;)V",
                          [context](dx::IntrinsicContext& call) {
                              context->device_state.accessibility.connections.erase(call.arguments[0].ref);
                              return V::Void();
                          });
    return std::move(builder).Build();
}

Decl Declare_local_TextServices_Class() {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalTextServices;",
                                                    "Lcom/android/internal/textservice/ITextServicesManager$Stub;");
    builder.VirtualMethod("isSpellCheckerEnabled", "()Z", [](dx::IntrinsicContext&) { return V::Int(0); });
    const auto absent = [](dx::IntrinsicContext&) { return V::Ref(dx::VmObjectRef{}); };
    builder.VirtualMethod("getCurrentSpellChecker", "(Ljava/lang/String;)Landroid/view/textservice/SpellCheckerInfo;",
                          absent);
    builder.VirtualMethod("getCurrentSpellCheckerSubtype",
                          "(Ljava/lang/String;Z)Landroid/view/textservice/SpellCheckerSubtype;", absent);
    builder.VirtualMethod("getEnabledSpellCheckers", "()[Landroid/view/textservice/SpellCheckerInfo;",
                          [](dx::IntrinsicContext& call) {
                              auto& linker = call.vm.Linker();
                              return V::Ref(call.vm.Model().NewObjectArray(
                                  linker.ResolveDescriptor("[Landroid/view/textservice/SpellCheckerInfo;"),
                                  linker.ResolveDescriptor("Landroid/view/textservice/SpellCheckerInfo;"), 0));
                          });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setCurrentSpellChecker", "(Ljava/lang/String;Ljava/lang/String;)V"},
             std::pair{"setCurrentSpellCheckerSubtype", "(Ljava/lang/String;I)V"},
             std::pair{"setSpellCheckerEnabled", "(Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "WRITE_SECURE_SETTINGS");
    }
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{"finishSpellCheckerService",
                      "(Lcom/android/internal/textservice/ISpellCheckerSessionListener;)V"},
            std::pair{
                "getSpellCheckerService",
                "(Ljava/lang/String;Ljava/lang/String;Lcom/android/internal/textservice/ITextServicesSessionListener;Lcom/android/internal/textservice/ISpellCheckerSessionListener;Landroid/os/Bundle;)V"},
        }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    return std::move(builder).Build();
}

Decl Declare_local_WindowSession_Class(const Context& context) {
    auto b = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalWindowSession;",
                                              "Landroid/view/IWindowSession$Stub;");
    b.Constructor("()V", [](dx::IntrinsicContext& c) {
        const auto ctor = c.vm.Linker().FindDirectMethod(
            c.vm.Linker().ResolveDescriptor("Landroid/view/IWindowSession$Stub;"), "<init>", "()V");
        const auto result = c.vm.Call(*ctor, std::array{V::Ref(c.receiver)});
        if (result.exception.IsValid()) throw dx::VmJavaThrow{"", "", result.exception};
        return V::Void();
    });
    for (bool display : {false, true})
        for (bool channel : {false, true}) {
            const auto name = display ? (channel ? "addToDisplay" : "addToDisplayWithoutInputChannel")
                                      : (channel ? "add" : "addWithoutInputChannel");
            const auto sig = std::string("(Landroid/view/IWindow;ILandroid/view/WindowManager$LayoutParams;I") +
                             (display ? "I" : "") + "Landroid/graphics/Rect;" +
                             (channel ? "Landroid/view/InputChannel;" : "") + ")I";
            b.VirtualMethod(name, sig, WindowCall([context, display, channel](dx::IntrinsicContext& c) {
                                auto& state = RomWindows(context);
                                auto binder = dx::IntrinsicCall(c).NonNullRef(0, "window");
                                if (state.clients.contains(binder.Value())) return V::Int(-5);
                                if (display && c.arguments[4].AsInt() != 0) return V::Int(-9);
                                const auto attrs = c.arguments[2].ref;
                                const auto before = state.system.Focus();
                                const auto attributes = ReadWindowAttributes(c.vm, context, attrs);
                                // ViewRootImpl clears AttachInfo focus on its first traversal. The first
                                // relayout delivers focus after that traversal has attached the view.
                                const auto id = state.system.Add(attributes, false, channel);
                                state.clients.emplace(
                                    binder.Value(), RomWindowState::Client{id, binder, attrs, 0, 0, false, attributes});
                                if (channel)
                                    state.clients.at(binder.Value()).channel =
                                        CreateWindowInputChannel(c.vm, context, c.arguments[display ? 6 : 5].ref);
                                WriteWindowRect(c.vm, c.arguments[display ? 5 : 4].ref, {});
                                FocusChanged(c.vm, context, state, before);
                                LogWindowText(c.vm, binder, attributes.type);
                                return V::Int(2 | (state.system.InTouchMode() ? 1 : 0));
                            }));
        }
    b.VirtualMethod("remove", "(Landroid/view/IWindow;)V", WindowCall([context](dx::IntrinsicContext& c) {
                        auto& s = RomWindows(context);
                        const auto client = Client(s, c.arguments[0].ref);
                        const auto focus = s.system.Focus();
                        QueueRomWindowInput(c.vm, context, s.system.CancelWindowTouch(client.window));
                        if (context->session)
                            for (const auto& [_, child] : s.clients)
                                if (child.window == client.window || child.attributes.parent == client.window)
                                    context->session->Process().RetireSurfaceWindow(
                                        memory::GuestAddress{child.window.value});
                        s.system.Remove(client.window);
                        for (auto& [_, surface] : s.surfaces)
                            if (surface.window.value && !s.system.Exists(surface.window)) surface.valid = false;
                        for (auto it = s.clients.begin(); it != s.clients.end();) {
                            if (!s.system.Exists(it->second.window)) {
                                CloseWindowInputChannel(context, it->second.channel);
                                ReleaseRomSurfaceReference(context, it->second.surface);
                                ReleaseRomSurfaceReference(context, it->second.deferred_surface);
                                it = s.clients.erase(it);
                            } else
                                ++it;
                        }
                        FocusChanged(c.vm, context, s, focus);
                        return V::Void();
                    }));
    b.VirtualMethod(
        "relayout",
        "(Landroid/view/IWindow;ILandroid/view/WindowManager$LayoutParams;IIII"
        "Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Rect;Landroid/content/res/Configuration;Landroid/view/Surface;)I",
        WindowCall([context](dx::IntrinsicContext& c) {
            auto& s = RomWindows(context);
            auto& client = Client(s, c.arguments[0].ref);
            const auto focus = s.system.Focus();
            const auto attrs = c.arguments[2].ref.IsValid() ? c.arguments[2].ref : client.attrs;
            const auto attributes =
                c.arguments[2].ref.IsValid() ? ReadWindowAttributes(c.vm, context, attrs) : client.attributes;
            const bool visible = c.arguments[5].AsInt() == 0;
            if (!visible || (attributes.flags & 0x10))
                QueueRomWindowInput(c.vm, context, s.system.CancelWindowTouch(client.window));
            const memory::GuestAddress identity{client.window.value};
            const bool retired = !visible && client.surface != 0;
            if (retired) {
                const auto old = std::exchange(client.surface, 0);
                if ((c.arguments[6].AsInt() & 2) != 0) {
                    // SurfaceView checks the old Surface before surfaceDestroyed.
                    // Keep it valid until its performDeferredDestroy call.
                    if (client.deferred_surface) {
                        s.surfaces.at(client.deferred_surface).valid = false;
                        ReleaseRomSurfaceReference(context, client.deferred_surface);
                    }
                    client.deferred_surface = old;
                } else {
                    if (context->session) context->session->Process().RetireSurfaceWindow(identity);
                    s.surfaces.at(old).valid = false;
                    ReleaseRomSurfaceReference(context, old);
                }
            }
            const auto frame =
                s.system.Relayout(client.window, attributes, c.arguments[3].AsInt(), c.arguments[4].AsInt(), visible);
            client.attrs = attrs;
            client.attributes = attributes;
            WriteWindowRect(c.vm, c.arguments[7].ref, frame);
            for (std::size_t i = 8; i <= 10; ++i)
                WriteWindowRect(c.vm, c.arguments[i].ref, {});
            const bool first = visible && client.surface == 0;
            if (first) {
                if (client.deferred_surface) {
                    s.surfaces.at(client.deferred_surface).valid = false;
                    ReleaseRomSurfaceReference(context, std::exchange(client.deferred_surface, 0));
                    if (context->session) context->session->Process().RetireSurfaceWindow(identity);
                }
                client.surface = s.next_handle++;
                s.surfaces.emplace(client.surface, RomWindowState::Surface{client.window});
            }
            if (client.surface) {
                auto& surface = s.surfaces.at(client.surface);
                surface.format = attributes.format;
                surface.buffer_width = c.arguments[3].AsInt() > 0 ? c.arguments[3].AsInt() : frame.Width();
                surface.buffer_height = c.arguments[4].AsInt() > 0 ? c.arguments[4].AsInt() : frame.Height();
                if (context->session && surface.buffer_width > 0 && surface.buffer_height > 0)
                    context->session->Process().UpdateSurfaceWindow({identity,
                                                                     static_cast<unsigned>(surface.buffer_width),
                                                                     static_cast<unsigned>(surface.buffer_height)});
            }
            // In-process out parameters need no Parcel. The ROM Surface owns a native ref.
            auto& native = WindowField(c.vm, c.arguments[12].ref, "mNativeObject", "I");
            if (native.bits != static_cast<std::uint32_t>(client.surface)) {
                if (native.bits) ReleaseRomSurfaceReference(context, static_cast<int>(native.bits));
                if (client.surface) ++s.surfaces.at(client.surface).refs;
                native = {static_cast<std::uint32_t>(client.surface), dx::SlotTag::cat1};
                auto& generation = WindowField(c.vm, c.arguments[12].ref, "mGenerationId", "I");
                ++generation.bits;
            }
            FocusChanged(c.vm, context, s, focus);
            return V::Int((first ? 2 | 4 : retired ? 4 : 0) | (s.system.InTouchMode() ? 1 : 0));
        }));
    b.VirtualMethod("finishDrawing", "(Landroid/view/IWindow;)V", [context](dx::IntrinsicContext& c) {
        Client(RomWindows(context), c.arguments[0].ref).drawn = true;
        return V::Void();
    });
    b.VirtualMethod("getDisplayFrame", "(Landroid/view/IWindow;Landroid/graphics/Rect;)V",
                    [context](dx::IntrinsicContext& c) {
                        auto& s = RomWindows(context);
                        Client(s, c.arguments[0].ref);
                        WriteWindowRect(c.vm, c.arguments[1].ref, s.system.DisplayFrame());
                        return V::Void();
                    });
    b.VirtualMethod("setTransparentRegion", "(Landroid/view/IWindow;Landroid/graphics/Region;)V",
                    [context](dx::IntrinsicContext& c) {
                        auto& s = RomWindows(context);
                        s.system.SetTransparentRegion(Client(s, c.arguments[0].ref).window,
                                                      ReadWindowRegion(c.vm, context, c.arguments[1].ref));
                        return V::Void();
                    });
    b.VirtualMethod("setInsets",
                    "(Landroid/view/IWindow;ILandroid/graphics/Rect;Landroid/graphics/Rect;Landroid/graphics/Region;)V",
                    WindowCall([context](dx::IntrinsicContext& c) {
                        auto& s = RomWindows(context);
                        const auto rect = [&](dx::VmObjectRef ref) {
                            return WindowRect{static_cast<int>(WindowField(c.vm, ref, "left", "I").bits),
                                              static_cast<int>(WindowField(c.vm, ref, "top", "I").bits),
                                              static_cast<int>(WindowField(c.vm, ref, "right", "I").bits),
                                              static_cast<int>(WindowField(c.vm, ref, "bottom", "I").bits)};
                        };
                        s.system.SetInsets(Client(s, c.arguments[0].ref).window, c.arguments[1].AsInt(),
                                           rect(c.arguments[2].ref), rect(c.arguments[3].ref),
                                           ReadWindowRegion(c.vm, context, c.arguments[4].ref));
                        return V::Void();
                    }));
    b.VirtualMethod("setInTouchMode", "(Z)V", [context](dx::IntrinsicContext& c) {
        RomWindows(context).system.SetInTouchMode(c.arguments[0].AsInt() != 0);
        return V::Void();
    });
    b.VirtualMethod("getInTouchMode", "()Z",
                    [context](dx::IntrinsicContext&) { return V::Int(RomWindows(context).system.InTouchMode()); });
    b.VirtualMethod("performHapticFeedback", "(Landroid/view/IWindow;IZ)Z", [context](dx::IntrinsicContext& c) {
        Client(RomWindows(context), c.arguments[0].ref);
        return V::Int(0);
    });
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "dragRecipientEntered",
                                   "(Landroid/view/IWindow;)V");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "dragRecipientExited",
                                   "(Landroid/view/IWindow;)V");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "getWindowId",
                                   "(Landroid/os/IBinder;)Landroid/view/IWindowId;");
    b.VirtualMethod("onRectangleOnScreenRequested", "(Landroid/os/IBinder;Landroid/graphics/Rect;Z)V",
                    [](dx::IntrinsicContext&) { return V::Void(); });
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "outOfMemory", "(Landroid/view/IWindow;)Z");
    b.VirtualMethod("performDeferredDestroy", "(Landroid/view/IWindow;)V", [context](dx::IntrinsicContext& c) {
        auto& state = RomWindows(context);
        auto& client = Client(state, c.arguments[0].ref);
        if (client.deferred_surface) {
            state.surfaces.at(client.deferred_surface).valid = false;
            if (!client.surface && context->session)
                context->session->Process().RetireSurfaceWindow(memory::GuestAddress{client.window.value});
            ReleaseRomSurfaceReference(context, std::exchange(client.deferred_surface, 0));
        }
        return V::Void();
    });
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "performDrag",
                                   "(Landroid/view/IWindow;Landroid/os/IBinder;FFFFLandroid/content/ClipData;)Z");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "prepareDrag",
                                   "(Landroid/view/IWindow;IIILandroid/view/Surface;)Landroid/os/IBinder;");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "reportDropResult", "(Landroid/view/IWindow;Z)V");
    RejectUnsupportedServiceMethod(
        b, "android.view.IWindowSession", "sendWallpaperCommand",
        "(Landroid/os/IBinder;Ljava/lang/String;IIILandroid/os/Bundle;Z)Landroid/os/Bundle;");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "setUniverseTransform",
                                   "(Landroid/os/IBinder;FFFFFFF)V");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "setWallpaperPosition",
                                   "(Landroid/os/IBinder;FFFF)V");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "wallpaperCommandComplete",
                                   "(Landroid/os/IBinder;Landroid/os/Bundle;)V");
    RejectUnsupportedServiceMethod(b, "android.view.IWindowSession", "wallpaperOffsetsComplete",
                                   "(Landroid/os/IBinder;)V");
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
