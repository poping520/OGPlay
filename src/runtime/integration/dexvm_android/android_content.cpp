#include "catalog.h"

#include <algorithm>
#include <ranges>

namespace ogplay::runtime::android_intrinsics {

// android.content.SharedPreferences, $Editor and
// $OnSharedPreferenceChangeListener keep their original AOSP interface shape
// from BootDex; no intrinsic interface declarations remain here.

namespace {
std::vector<std::string> ContentUriPath(dx::Interpreter& vm, dx::VmObjectRef uri) {
    if (!uri.IsValid()) return {};
    const auto authority = CallAndroidMethod(vm, uri, "getAuthority", "()Ljava/lang/String;").ref;
    if (!authority.IsValid())
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Invalid Uri used for observer"};
    std::vector<std::string> result{vm.StringUtf8(authority)};
    const auto parts = CallAndroidMethod(vm, uri, "getPathSegments", "()Ljava/util/List;").ref;
    const auto root = vm.ProtectReferences(std::array{parts});
    const auto count = CallAndroidMethod(vm, parts, "size", "()I").AsInt();
    for (int i = 0; i < count; ++i)
        result.push_back(
            vm.StringUtf8(CallAndroidMethod(vm, parts, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(i)}).ref));
    return result;
}

constexpr auto kObserverCallback = "Lorg/ogplay/framework/LocalContentChange;";
constexpr auto kObserver = "Landroid/database/IContentObserver;";
}  // namespace

Decl Declare_local_ContentChange_Class(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class(kObserverCallback, "Ljava/lang/Object;", {"Ljava/lang/Runnable;"});
    const auto transport = builder.BoundInstanceField("transport", kObserver, dx::kAccPrivate);
    const auto uri = builder.BoundInstanceField("uri", "Landroid/net/Uri;", dx::kAccPrivate);
    const auto self = builder.BoundInstanceField("self", "Z", dx::kAccPrivate);
    builder.Constructor("(Landroid/database/IContentObserver;Landroid/net/Uri;Z)V", [=](dx::IntrinsicContext& call) {
        dx::IntrinsicCall fields(call);
        fields.SetRef(transport, call.arguments[0].ref);
        fields.SetRef(uri, call.arguments[1].ref);
        fields.SetInt(self, call.arguments[2].AsInt());
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("run", "()V", [=](dx::IntrinsicContext& call) {
        dx::IntrinsicCall fields(call);
        return CallAndroidMethod(call.vm, fields.GetRef(transport), "onChange", "(ZLandroid/net/Uri;)V",
                                 {dx::VmValue::Int(fields.GetInt(self)), dx::VmValue::Ref(fields.GetRef(uri))});
    });
    return std::move(builder).Build();
}

void NotifyLocalContentChange(dx::Interpreter& vm, const Context& context, dx::VmObjectRef uri, dx::VmObjectRef sender,
                              bool wants_self) {
    const auto path = ContentUriPath(vm, uri);
    std::vector<dx::VmObjectRef> targets;
    for (const auto& item : context->local_content_observers) {
        if (item.transport == sender && !wants_self) continue;
        const auto common = std::min(path.size(), item.path.size());
        if (!std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(common), item.path.begin())) continue;
        if (path.size() <= item.path.size() || item.descendants) targets.push_back(item.transport);
    }
    const auto roots = vm.ProtectReferences(targets);
    for (const auto target : targets) {
        const auto type = vm.Model().ObjectClass(target);
        const auto backing =
            vm.Linker().FindFieldRecursive(type, "mContentObserver", "Landroid/database/ContentObserver;");
        if (backing) {
            const auto observer =
                dx::VmObjectRef{vm.Model().InstanceSlots(target)[vm.Linker().Field(*backing).slot].bits};
            if (!observer.IsValid()) continue;
            const auto handler =
                vm.Linker().FindFieldRecursive(vm.Linker().ResolveDescriptor("Landroid/database/ContentObserver;"),
                                               "mHandler", "Landroid/os/Handler;");
            if (!handler) throw std::logic_error("ContentObserver handler is unavailable");
            if (vm.Model().InstanceSlots(observer)[vm.Linker().Field(*handler).slot].bits != 0) {
                static_cast<void>(CallAndroidMethod(vm, target, "onChange", "(ZLandroid/net/Uri;)V",
                                                    {dx::VmValue::Int(target == sender), dx::VmValue::Ref(uri)}));
                continue;
            }
        }
        const auto callback =
            NewPlatformObject(vm, kObserverCallback, "(Landroid/database/IContentObserver;Landroid/net/Uri;Z)V",
                              {dx::VmValue::Ref(target), dx::VmValue::Ref(uri), dx::VmValue::Int(target == sender)});
        const auto callback_root = vm.ProtectReferences(std::array{callback});
        const auto looper = EnsureMainLooper(vm, context);
        auto& handler = context->singletons["content_observer_handler"];
        if (!handler.IsValid())
            handler =
                NewPlatformObject(vm, "Landroid/os/Handler;", "(Landroid/os/Looper;)V", {dx::VmValue::Ref(looper)});
        static_cast<void>(
            CallAndroidMethod(vm, handler, "post", "(Ljava/lang/Runnable;)Z", {dx::VmValue::Ref(callback)}));
    }
}

Decl Declare_local_ClipboardService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalClipboardService;",
                                                    "Landroid/content/IClipboard$Stub;");
    const auto require_owner = [context](dx::IntrinsicContext& call, std::size_t index) {
        const auto package = dx::IntrinsicCall(call).NonNullRef(index, "package");
        if (call.vm.StringUtf8(package) != context->package_name)
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Clipboard package UID mismatch"};
    };
    builder.VirtualMethod(
        "setPrimaryClip", "(Landroid/content/ClipData;Ljava/lang/String;)V",
        [context, require_owner](dx::IntrinsicContext& call) {
            require_owner(call, 1);
            const auto clip = dx::IntrinsicCall(call).NonNullRef(0, "clip");
            if (CallAndroidMethod(call.vm, clip, "getItemCount", "()I").AsInt() == 0)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "No items"};
            auto& state = context->device_state;
            state.primary_clip = clip;
            const std::vector listeners(state.clipboard_listeners.begin(), state.clipboard_listeners.end());
            const auto roots = call.vm.ProtectReferences(listeners);
            for (const auto listener : listeners)
                if (state.clipboard_listeners.contains(listener))
                    static_cast<void>(CallAndroidMethod(call.vm, listener, "dispatchPrimaryClipChanged", "()V"));
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("getPrimaryClip", "(Ljava/lang/String;)Landroid/content/ClipData;",
                          [context, require_owner](dx::IntrinsicContext& call) {
                              require_owner(call, 0);
                              return dx::VmValue::Ref(context->device_state.primary_clip);
                          });
    builder.VirtualMethod("getPrimaryClipDescription", "(Ljava/lang/String;)Landroid/content/ClipDescription;",
                          [context, require_owner](dx::IntrinsicContext& call) {
                              require_owner(call, 0);
                              const auto clip = context->device_state.primary_clip;
                              if (!clip.IsValid()) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return CallAndroidMethod(call.vm, clip, "getDescription",
                                                       "()Landroid/content/ClipDescription;");
                          });
    builder.VirtualMethod("hasPrimaryClip", "(Ljava/lang/String;)Z",
                          [context, require_owner](dx::IntrinsicContext& call) {
                              require_owner(call, 0);
                              return dx::VmValue::Int(context->device_state.primary_clip.IsValid());
                          });
    builder.VirtualMethod(
        "hasClipboardText", "(Ljava/lang/String;)Z", [context, require_owner](dx::IntrinsicContext& call) {
            require_owner(call, 0);
            const auto clip = context->device_state.primary_clip;
            if (!clip.IsValid()) return dx::VmValue::Int(0);
            const auto item = CallAndroidMethod(call.vm, clip, "getItemAt", "(I)Landroid/content/ClipData$Item;",
                                                {dx::VmValue::Int(0)})
                                  .ref;
            const auto text = CallAndroidMethod(call.vm, item, "getText", "()Ljava/lang/CharSequence;").ref;
            return dx::VmValue::Int(text.IsValid() && CallAndroidMethod(call.vm, text, "length", "()I").AsInt() != 0);
        });
    builder.VirtualMethod(
        "addPrimaryClipChangedListener", "(Landroid/content/IOnPrimaryClipChangedListener;Ljava/lang/String;)V",
        [context, require_owner](dx::IntrinsicContext& call) {
            require_owner(call, 1);
            context->device_state.clipboard_listeners.insert(dx::IntrinsicCall(call).NonNullRef(0, "listener"));
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("removePrimaryClipChangedListener", "(Landroid/content/IOnPrimaryClipChangedListener;)V",
                          [context](dx::IntrinsicContext& call) {
                              context->device_state.clipboard_listeners.erase(call.arguments[0].ref);
                              return dx::VmValue::Void();
                          });
    return std::move(builder).Build();
}

Decl Declare_local_ContentService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalContentService;",
                                                    "Landroid/content/IContentService$Stub;");
    builder.VirtualMethod(
        "registerContentObserver", "(Landroid/net/Uri;ZLandroid/database/IContentObserver;I)V",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[3].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "content observer outside the current user"};
            if (!call.arguments[0].ref.IsValid())
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "uri == null"};
            const auto observer = dx::IntrinsicCall(call).NonNullRef(2, "observer");
            context->local_content_observers.push_back(
                {observer, ContentUriPath(call.vm, call.arguments[0].ref), call.arguments[1].AsInt() != 0});
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("unregisterContentObserver", "(Landroid/database/IContentObserver;)V",
                          [context](dx::IntrinsicContext& call) {
                              std::erase_if(context->local_content_observers,
                                            [&](const auto& item) { return item.transport == call.arguments[0].ref; });
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("notifyChange", "(Landroid/net/Uri;Landroid/database/IContentObserver;ZZI)V",
                          [context](dx::IntrinsicContext& call) {
                              if (call.arguments[4].AsInt() != 0)
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                                        "content notification outside the current user"};
                              NotifyLocalContentChange(call.vm, context, call.arguments[0].ref, call.arguments[1].ref,
                                                       call.arguments[2].AsInt() != 0);
                              return dx::VmValue::Void();
                          });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getCurrentSyncs", "()Ljava/util/List;"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "READ_SYNC_STATS");
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {}));
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getPeriodicSyncs", "(Landroid/accounts/Account;Ljava/lang/String;)Ljava/util/List;"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext& call) {
            RequireServicePermission(context, "READ_SYNC_SETTINGS");
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {}));
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isSyncActive", "(Landroid/accounts/Account;Ljava/lang/String;)Z"},
             std::pair{"isSyncPending", "(Landroid/accounts/Account;Ljava/lang/String;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "READ_SYNC_STATS");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getSyncStatus",
                       "(Landroid/accounts/Account;Ljava/lang/String;)Landroid/content/SyncStatusInfo;"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "READ_SYNC_STATS");
            return dx::VmValue::Ref(dx::VmObjectRef{});
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getIsSyncable", "(Landroid/accounts/Account;Ljava/lang/String;)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "READ_SYNC_SETTINGS");
            return dx::VmValue::Int(-1);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getSyncAutomatically", "(Landroid/accounts/Account;Ljava/lang/String;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "READ_SYNC_SETTINGS");
            return dx::VmValue::Int(0);
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getSyncAdapterTypes", "()[Landroid/content/SyncAdapterType;"},
         }) {
        const auto element = std::string_view(descriptor).substr(std::string_view(descriptor).find(')') + 1);
        builder.VirtualMethod(name, descriptor, [element](dx::IntrinsicContext& call) {
            return dx::VmValue::Ref(NewServiceArray(call.vm, element.data()));
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"addPeriodicSync", "(Landroid/accounts/Account;Ljava/lang/String;Landroid/os/Bundle;J)V"},
             std::pair{"removePeriodicSync", "(Landroid/accounts/Account;Ljava/lang/String;Landroid/os/Bundle;)V"},
             std::pair{"setIsSyncable", "(Landroid/accounts/Account;Ljava/lang/String;I)V"},
             std::pair{"setSyncAutomatically", "(Landroid/accounts/Account;Ljava/lang/String;Z)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [context](dx::IntrinsicContext&) {
            RequireServicePermission(context, "WRITE_SYNC_SETTINGS");
            return dx::VmValue::Void();
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"cancelSync", "(Landroid/accounts/Account;Ljava/lang/String;)V"},
             std::pair{"requestSync", "(Landroid/accounts/Account;Ljava/lang/String;Landroid/os/Bundle;)V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }

    builder.VirtualMethod("sync", "(Landroid/content/SyncRequest;)V", [context](dx::IntrinsicContext& call) {
        const auto request = dx::IntrinsicCall(call).NonNullRef(0, "request");
        if (CallAndroidMethod(call.vm, request, "isPeriodic", "()Z").AsInt())
            RequireServicePermission(context, "WRITE_SYNC_SETTINGS");
        return dx::VmValue::Void();  // No accounts or sync adapters.
    });
    builder.VirtualMethod("getMasterSyncAutomatically", "()Z", [context](dx::IntrinsicContext&) {
        RequireServicePermission(context, "READ_SYNC_SETTINGS");
        return dx::VmValue::Int(context->device_state.master_sync_automatically);
    });
    builder.VirtualMethod("setMasterSyncAutomatically", "(Z)V", [context](dx::IntrinsicContext& call) {
        RequireServicePermission(context, "WRITE_SYNC_SETTINGS");
        context->device_state.master_sync_automatically = call.arguments[0].AsInt() != 0;
        return dx::VmValue::Void();
    });
    builder.VirtualMethod(
        "addStatusChangeListener", "(ILandroid/content/ISyncStatusObserver;)V", [context](dx::IntrinsicContext& call) {
            const auto observer = dx::IntrinsicCall(call).NonNullRef(1, "observer");
            context->device_state.sync_observers.insert_or_assign(observer, call.arguments[0].AsInt());
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("removeStatusChangeListener", "(Landroid/content/ISyncStatusObserver;)V",
                          [context](dx::IntrinsicContext& call) {
                              context->device_state.sync_observers.erase(call.arguments[0].ref);
                              return dx::VmValue::Void();
                          });
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics
