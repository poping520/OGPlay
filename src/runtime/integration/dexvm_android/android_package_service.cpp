#include "catalog.h"

#include <algorithm>
#include <cctype>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include "ogplay/loader/apk_signatures.h"

namespace ogplay::runtime::android_intrinsics {
[[noreturn]] void UnsupportedLocalService(dx::Interpreter& vm, const char* reason) {
    if (auto* ledger = vm.Ledger()) ledger->RecordUnimplemented("dexvm.service_resolution", 0);
    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", reason};
}

}  // namespace ogplay::runtime::android_intrinsics

namespace {

constexpr std::int32_t kMatchAdjustmentNormal = 0x00008000;
constexpr std::int32_t kMatchCategoryEmpty = 0x00100000;

[[nodiscard]] bool FilterContains(const std::vector<std::string>& values, const std::string_view value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

}  // namespace

namespace ogplay::runtime::android_intrinsics {

namespace {

constexpr std::int32_t kGetActivities = 0x0001;
constexpr std::int32_t kGetReceivers = 0x0002;
constexpr std::int32_t kGetServices = 0x0004;
constexpr std::int32_t kGetProviders = 0x0008;
constexpr std::int32_t kGetInstrumentation = 0x0010;
constexpr std::int32_t kGetSignatures = 0x0040;
constexpr std::int32_t kGetResolvedFilter = 0x0040;  // Query methods interpret this bit as a filter request.
constexpr std::int32_t kGetMetaData = 0x0080;
constexpr std::int32_t kGetGids = 0x0100;
constexpr std::int32_t kGetDisabledComponents = 0x0200;
constexpr std::int32_t kGetSharedLibraryFiles = 0x0400;
constexpr std::int32_t kGetUriPermissionPatterns = 0x0800;
constexpr std::int32_t kGetPermissions = 0x1000;
constexpr std::int32_t kGetUninstalledPackages = 0x2000;
constexpr std::int32_t kGetConfigurations = 0x4000;
constexpr std::int32_t kGetDisabledUntilUsed = 0x8000;
constexpr std::int32_t kMatchDefaultOnly = 0x10000;

// API19 PackageParser.generate*Info, Settings.isEnabledLPr, and the PMS intent resolvers.
constexpr auto kApplicationFlags =
    kGetMetaData | kGetSharedLibraryFiles | kGetUninstalledPackages | kGetDisabledUntilUsed;
constexpr auto kComponentFlags = kApplicationFlags | kGetDisabledComponents;
constexpr auto kProviderFlags = kComponentFlags | kGetUriPermissionPatterns;
constexpr auto kIntentFlags = kComponentFlags | kMatchDefaultOnly | kGetResolvedFilter;
constexpr auto kProviderIntentFlags = kIntentFlags | kGetUriPermissionPatterns;
constexpr auto kPackageFlags = kProviderFlags | kGetActivities | kGetReceivers | kGetServices | kGetProviders |
                               kGetInstrumentation | kGetSignatures | kGetGids | kGetPermissions | kGetConfigurations;

constexpr std::int32_t kPermissionGranted = 0;
constexpr std::int32_t kPermissionDenied = -1;

constexpr auto kPackageManager = "Landroid/content/pm/PackageManager;";
constexpr auto kApplicationInfo = "Landroid/content/pm/ApplicationInfo;";

}  // namespace

[[nodiscard]] const dx::LinkedField& PackageInfoField(dx::IntrinsicContext& call, const dx::VmObjectRef object,
                                                      const std::string_view name, const std::string_view descriptor) {
    const auto field = call.vm.Linker().FindFieldRecursive(call.vm.Model().ObjectClass(object), std::string(name),
                                                           std::string(descriptor));
    if (!field.has_value()) {
        throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant,
                             "PackageManager field is not linked: " + std::string(name));
    }
    return call.vm.Linker().Field(*field);
}

void SetPackageInfoInt(dx::IntrinsicContext& call, const dx::VmObjectRef object, const std::string_view name,
                       const std::int32_t value) {
    const auto& field = PackageInfoField(call, object, name, "I");
    call.vm.Model().InstanceSlots(object)[field.slot] = {static_cast<std::uint32_t>(value), dx::SlotTag::cat1};
}

void SetPackageInfoBoolean(dx::IntrinsicContext& call, const dx::VmObjectRef object, const std::string_view name,
                           const bool value) {
    const auto& field = PackageInfoField(call, object, name, "Z");
    call.vm.Model().InstanceSlots(object)[field.slot] = {value ? 1U : 0U, dx::SlotTag::cat1};
}

void SetPackageInfoRef(dx::IntrinsicContext& call, const dx::VmObjectRef object, const std::string_view name,
                       const std::string_view descriptor, const dx::VmObjectRef value) {
    const auto& field = PackageInfoField(call, object, name, descriptor);
    call.vm.Model().InstanceSlots(object)[field.slot] = {value.Value(), dx::SlotTag::ref};
}

[[nodiscard]] dx::VmObjectRef PackageInfoString(dx::IntrinsicContext& call, const std::string& value) {
    return call.vm.NewStringUtf8(value);
}

[[nodiscard]] std::string PackageRequiredString(dx::IntrinsicContext& call, const std::size_t argument,
                                                const std::string_view name) {
    dx::IntrinsicCall typed(call);
    return call.vm.StringUtf8(typed.NonNullRef(argument, name));
}

namespace {

[[noreturn]] void UnsupportedPackageQuery(dx::IntrinsicContext& call, std::string_view capability, std::string reason) {
    if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented(capability, 0);
    throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", std::move(reason)};
}

std::int32_t PackageIntConstant(dx::IntrinsicContext& call, const char* owner, const char* name) {
    auto& linker = call.vm.Linker();
    const auto type = linker.ResolveDescriptor(owner);
    const auto outcome = call.vm.EnsureClassInitialized(type);
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{linker.Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    const auto field = linker.FindFieldRecursive(type, name, "I");
    if (!field)
        throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant,
                             "PackageManager constant is not linked: " + std::string(name));
    const auto& linked = linker.Field(*field);
    return static_cast<std::int32_t>(linker.Class(linked.owner).static_storage[linked.slot]);
}

std::int32_t GooglePlaySystemPackageEnabledSetting(dx::IntrinsicContext& call) {
    return PackageIntConstant(call, kPackageManager, "COMPONENT_ENABLED_STATE_DISABLED_USER");
}

void RequireGooglePlaySystemPackageUser(dx::IntrinsicContext& call) {
    if (call.arguments[1].AsInt() != 0)
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
}

std::string_view PackageSharedLibraryPath(std::string_view name) {
    // Fixed API19 aosp_arm product: platform.xml and the library XML files
    // installed by core_minimal.mk. These are guest package metadata paths.
    constexpr std::pair<std::string_view, std::string_view> libraries[]{
        {"android.test.runner", "/system/framework/android.test.runner.jar"},
        {"javax.obex", "/system/framework/javax.obex.jar"},
        {"com.android.location.provider", "/system/framework/com.android.location.provider.jar"},
        {"com.android.media.remotedisplay", "/system/framework/com.android.media.remotedisplay.jar"},
    };
    for (const auto& [library, path] : libraries)
        if (name == library) return path;
    return {};
}

dx::VmObjectRef MakeStringArray(dx::IntrinsicContext& call, const std::vector<std::string>& values);

[[nodiscard]] std::int32_t PackageQueryFlags(dx::IntrinsicContext& call, const Context& context, std::int32_t flags,
                                             std::int32_t read, std::string_view method, std::string_view capability) {
    const auto effective = flags & read;
    if (effective & kGetSharedLibraryFiles) {
        for (const auto& name : context->required_shared_libraries)
            if (PackageSharedLibraryPath(name).empty())
                UnsupportedPackageQuery(call, capability,
                                        std::string(method) +
                                            ": GET_SHARED_LIBRARY_FILES: unavailable required library " + name);
    }
    return effective;
}

}  // namespace

bool IsPackageApplicationEnabled(const Context& context, std::int32_t flags) {
    switch (context->device_state.application_enabled_setting) {
    case 1: return true;   // COMPONENT_ENABLED_STATE_ENABLED
    case 2:                // COMPONENT_ENABLED_STATE_DISABLED
    case 3: return false;  // COMPONENT_ENABLED_STATE_DISABLED_USER
    case 4: return (flags & kGetDisabledUntilUsed) != 0;
    default: return context->application_enabled;
    }
}

bool IsPackageComponentEnabled(const Context& context, std::string_view name, bool enabled, std::int32_t flags) {
    if (flags & kGetDisabledComponents) return true;
    if (context->device_state.application_enabled_setting == 4 && (flags & kGetDisabledUntilUsed)) return true;
    if (!IsPackageApplicationEnabled(context, flags)) return false;
    if (context->device_state.enabled_components.contains(std::string(name))) return true;
    if (context->device_state.disabled_components.contains(std::string(name))) return false;
    return enabled;
}

namespace {

dx::VmObjectRef MakePackageApplicationInfo(dx::IntrinsicContext& call, const Context& context, std::int32_t flags) {
    const auto info = MakeApplicationInfo(call, context, (flags & kGetMetaData) != 0);
    SetPackageInfoBoolean(call, info, "enabled", IsPackageApplicationEnabled(context, flags));
    SetPackageInfoInt(call, info, "enabledSetting", context->device_state.application_enabled_setting);
    if (flags & kGetSharedLibraryFiles) {
        const auto root = call.vm.ProtectReferences(std::array{info});
        std::vector<std::string> paths;
        // PMS appends registered required libraries first, then optional
        // libraries. A missing optional library contributes no path.
        for (const auto* libraries : {&context->required_shared_libraries, &context->optional_shared_libraries}) {
            for (const auto& name : *libraries) {
                const auto path = PackageSharedLibraryPath(name);
                if (!path.empty()) paths.emplace_back(path);
            }
        }
        if (!paths.empty())
            SetPackageInfoRef(call, info, "sharedLibraryFiles", "[Ljava/lang/String;", MakeStringArray(call, paths));
    }
    return info;
}

[[nodiscard]] std::optional<std::string>
ReadCurrentPackageComponentName(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef component) {
    const auto package = CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref;
    const auto name = CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref;
    if (!package.IsValid() || !name.IsValid())
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "ComponentName has no package or class"};
    if (call.vm.StringUtf8(package) != context->package_name) return std::nullopt;
    return call.vm.StringUtf8(name);
}

[[nodiscard]] dx::VmObjectRef MakeStringArray(dx::IntrinsicContext& call, const std::vector<std::string>& values) {
    const auto array_class = call.vm.Linker().ResolveDescriptor("[Ljava/lang/String;");
    const auto string_class = call.vm.Linker().ResolveDescriptor("Ljava/lang/String;");
    const auto array = call.vm.Model().NewObjectArray(array_class, string_class, static_cast<JniSize>(values.size()));
    const auto root = call.vm.ProtectReferences(std::array{array});
    JniSize index{};
    for (const auto& value : values) {
        call.vm.Model().SetObjectElement(array, index++, PackageInfoString(call, value));
    }
    return array;
}

[[nodiscard]] std::string NormalizedComponentName(const std::string& package, const std::string& name) {
    try {
        return loader::NormalizeAndroidManifestClassName(package, name);
    } catch (const loader::AndroidManifestStartupError& error) {
        throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant, error.what());
    }
}

void PopulateComponentInfo(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef info,
                           const std::string& name, const bool enabled, const bool exported,
                           const std::string& process_name, const dx::VmObjectRef application_info) {
    const auto roots = call.vm.ProtectReferences(std::array{info, application_info});
    SetPackageInfoRef(call, info, "name", "Ljava/lang/String;", PackageInfoString(call, name));
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;", PackageInfoString(call, context->package_name));
    SetPackageInfoRef(call, info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;", application_info);
    SetPackageInfoBoolean(call, info, "enabled", enabled);
    SetPackageInfoBoolean(call, info, "exported", exported);
    SetPackageInfoRef(call, info, "processName", "Ljava/lang/String;",
                      PackageInfoString(call, process_name.empty() ? context->package_name : process_name));
}

void SetComponentMetaData(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef info,
                          const std::vector<loader::AndroidManifestMetaData>& meta_data, const bool include_meta_data) {
    if (!include_meta_data || meta_data.empty()) return;
    const auto root = call.vm.ProtectReferences(std::array{info});
    const auto bundle = NewAndroidBundle(call.vm);
    const auto bundle_root = call.vm.ProtectReferences(std::array{bundle});
    for (const auto& item : meta_data)
        PutAndroidMetaData(call, context, bundle, item.name, item.value);
    SetPackageInfoRef(call, info, "metaData", "Landroid/os/Bundle;", bundle);
}

[[nodiscard]] dx::VmObjectRef MakeComponentActivityInfo(dx::IntrinsicContext& call, const Context& context,
                                                        const std::string& name, const bool enabled,
                                                        const bool exported, const std::string& process_name,
                                                        const std::optional<std::string>& permission,
                                                        const dx::VmObjectRef application_info) {
    const auto info = call.vm.NewIntrinsicInstance("Landroid/content/pm/ActivityInfo;");
    const auto roots = call.vm.ProtectReferences(std::array{info, application_info});
    PopulateComponentInfo(call, context, info, name, enabled, exported, process_name, application_info);
    if (permission) {
        SetPackageInfoRef(call, info, "permission", "Ljava/lang/String;", PackageInfoString(call, *permission));
    }
    return info;
}

[[nodiscard]] dx::VmObjectRef MakeActivityInfo(dx::IntrinsicContext& call, const Context& context,
                                               const loader::AndroidManifestActivityComponent& component,
                                               const dx::VmObjectRef application_info, bool include_meta_data) {
    const auto info =
        MakeComponentActivityInfo(call, context, NormalizedComponentName(context->package_name, component.name),
                                  component.enabled, loader::AndroidManifestActivityExported(component),
                                  context->application_process_name, std::nullopt, application_info);
    const auto roots = call.vm.ProtectReferences(std::array{info});
    SetPackageInfoInt(call, info, "theme", static_cast<std::int32_t>(component.theme.value_or(0U)));
    SetPackageInfoInt(call, info, "labelRes", static_cast<std::int32_t>(component.label_res));
    if (component.non_localized_label)
        SetPackageInfoRef(call, info, "nonLocalizedLabel", "Ljava/lang/CharSequence;",
                          PackageInfoString(call, *component.non_localized_label));
    SetPackageInfoInt(call, info, "launchMode", static_cast<std::int32_t>(component.launch_mode));
    SetPackageInfoInt(call, info, "screenOrientation", component.screen_orientation);
    SetPackageInfoInt(call, info, "configChanges", static_cast<int>(component.config_changes));
    if (component.hardware_accelerated)
        SetPackageInfoInt(call, info, "flags",
                          PackageIntConstant(call, "Landroid/content/pm/ActivityInfo;", "FLAG_HARDWARE_ACCELERATED"));
    const auto affinity = component.task_affinity.value_or(context->package_name);
    SetPackageInfoRef(call, info, "taskAffinity", "Ljava/lang/String;",
                      affinity.empty() ? dx::VmObjectRef{} : PackageInfoString(call, affinity));
    if (component.kind == loader::AndroidManifestComponentKind::activity_alias &&
        component.target_activity.has_value()) {
        SetPackageInfoRef(
            call, info, "targetActivity", "Ljava/lang/String;",
            PackageInfoString(call, NormalizedComponentName(context->package_name, *component.target_activity)));
    }
    SetComponentMetaData(call, context, info, component.meta_data, include_meta_data);
    return info;
}

}  // namespace

[[nodiscard]] dx::VmObjectRef MakeReceiverInfo(dx::IntrinsicContext& call, const Context& context,
                                               const loader::AndroidManifestReceiverComponent& receiver,
                                               const bool include_meta_data, const dx::VmObjectRef application_info) {
    const auto info = MakeComponentActivityInfo(call, context, receiver.name, receiver.enabled,
                                                loader::AndroidManifestReceiverExported(receiver),
                                                receiver.process_name, receiver.permission, application_info);
    SetComponentMetaData(call, context, info, receiver.meta_data, include_meta_data);
    return info;
}

namespace {

// These are ordinary BootDex objects: constructors establish Java defaults
// (notably ArrayList storage and ResolveInfo.specificIndex/targetUserId).
}  // namespace

[[nodiscard]] dx::VmObjectRef NewPackageQueryObject(dx::IntrinsicContext& call, const char* descriptor) {
    const auto klass = call.vm.Linker().ResolveDescriptor(descriptor);
    const auto propagate = [&](const dx::VmCallOutcome& outcome) {
        if (outcome.exception.IsValid())
            throw dx::VmJavaThrow{call.vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                                  outcome.exception};
    };
    propagate(call.vm.EnsureClassInitialized(klass));
    const auto object = call.vm.NewIntrinsicInstance(descriptor);
    const auto root = call.vm.ProtectReferences(std::array{object});
    const auto constructor = call.vm.Linker().FindDirectMethod(klass, "<init>", "()V");
    if (!constructor)
        throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant,
                             "package query BootDex constructor is unavailable");
    propagate(call.vm.Call(*constructor, std::array{dx::VmValue::Ref(object)}));
    return object;
}

namespace {

[[nodiscard]] dx::VmObjectRef QueryBroadcastReceivers(dx::IntrinsicContext& call, const Context& context,
                                                      const dx::VmObjectRef intent, const std::int32_t flags) {
    const auto unsupported = [&call](const std::string& reason) -> void {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.receiver_query", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "queryBroadcastReceivers: " + reason};
    };
    if (!context->receiver_inventory_known) unsupported("receiver inventory is unavailable");
    for (const auto& [name, signature] :
         {std::pair{"getSelector", "()Landroid/content/Intent;"}, std::pair{"getData", "()Landroid/net/Uri;"},
          std::pair{"getType", "()Ljava/lang/String;"}}) {
        if (CallAndroidMethod(call.vm, intent, name, signature).ref.IsValid())
            unsupported("only implicit Intents without selector/data/type are supported");
    }
    const auto action = CallAndroidMethod(call.vm, intent, "getAction", "()Ljava/lang/String;").ref;
    if (!action.IsValid() || call.vm.StringUtf8(action).empty()) unsupported("a nonempty action is required");
    const auto action_name = call.vm.StringUtf8(action);
    std::vector<std::string> categories;
    const auto category_set = CallAndroidMethod(call.vm, intent, "getCategories", "()Ljava/util/Set;").ref;
    if (category_set.IsValid()) {
        const auto category_root = call.vm.ProtectReferences(std::array{category_set});
        const auto iterator = CallAndroidMethod(call.vm, category_set, "iterator", "()Ljava/util/Iterator;").ref;
        const auto iterator_root = call.vm.ProtectReferences(std::array{iterator});
        while (CallAndroidMethod(call.vm, iterator, "hasNext", "()Z").AsInt()) {
            categories.push_back(
                call.vm.StringUtf8(CallAndroidMethod(call.vm, iterator, "next", "()Ljava/lang/Object;").ref));
        }
    }

    struct Match {
        const loader::AndroidManifestReceiverComponent* receiver;
        const loader::AndroidManifestIntentFilter* filter;
        bool is_default;
    };

    std::vector<Match> matches;
    for (const auto& receiver : context->receiver_components) {
        if (!IsPackageComponentEnabled(context, receiver.name, receiver.enabled, flags)) continue;
        if (std::any_of(matches.begin(), matches.end(),
                        [&](const auto& match) { return match.receiver->name == receiver.name; }))
            continue;
        for (const auto& filter : receiver.intent_filters) {
            if (!FilterContains(filter.actions, action_name) ||
                !std::ranges::all_of(categories,
                                     [&](const auto& category) { return FilterContains(filter.categories, category); }))
                continue;
            const auto is_default = FilterContains(filter.categories, "android.intent.category.DEFAULT");
            if ((flags & kMatchDefaultOnly) != 0 && !is_default) continue;
            if (filter.has_data) unsupported("candidate requires data-filter resolution");
            matches.push_back({&receiver, &filter, is_default});
            // API 19 IntentResolver accepts the first matching filter for a
            // component, then sorts results; it does not pick its highest priority.
            break;
        }
    }
    std::stable_sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        if (a.filter->priority != b.filter->priority) return a.filter->priority > b.filter->priority;
        // preferredOrder=0, match=EMPTY+NORMAL and system=false are equal for
        // this installed APK and the supported data-free query shape.
        return a.is_default && !b.is_default;
    });
    const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
    const auto list_root = call.vm.ProtectReferences(std::array{list});
    if (matches.empty()) return list;
    const auto application = MakePackageApplicationInfo(call, context, flags);
    const auto application_root = call.vm.ProtectReferences(std::array{application});
    for (const auto& match : matches) {
        const auto result = NewPackageQueryObject(call, "Landroid/content/pm/ResolveInfo;");
        const auto result_root = call.vm.ProtectReferences(std::array{result});
        SetPackageInfoRef(call, result, "activityInfo", "Landroid/content/pm/ActivityInfo;",
                          MakeReceiverInfo(call, context, *match.receiver, (flags & kGetMetaData) != 0, application));
        SetPackageInfoInt(call, result, "priority", match.filter->priority);
        SetPackageInfoInt(call, result, "preferredOrder", 0);
        SetPackageInfoInt(call, result, "match", kMatchCategoryEmpty + kMatchAdjustmentNormal);
        SetPackageInfoBoolean(call, result, "isDefault", match.is_default);
        SetPackageInfoBoolean(call, result, "system", false);
        SetPackageInfoInt(call, result, "icon", static_cast<std::int32_t>(match.filter->icon));
        if (match.filter->label) {
            if (const auto* resource = std::get_if<std::uint32_t>(&*match.filter->label))
                SetPackageInfoInt(call, result, "labelRes", static_cast<std::int32_t>(*resource));
            else
                SetPackageInfoRef(call, result, "nonLocalizedLabel", "Ljava/lang/CharSequence;",
                                  PackageInfoString(call, std::get<std::string>(*match.filter->label)));
        }
        if (flags & kGetResolvedFilter)
            SetPackageInfoRef(call, result, "filter", "Landroid/content/IntentFilter;",
                              MaterializeIntentFilter(call.vm, *match.filter));
        static_cast<void>(CallAndroidMethod(call.vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(result)}));
    }
    return list;
}

}  // namespace

[[nodiscard]] dx::VmObjectRef MakeServiceInfo(dx::IntrinsicContext& call, const Context& context,
                                              const loader::AndroidManifestServiceComponent& service,
                                              const bool include_meta_data, const dx::VmObjectRef application_info) {
    const auto info = call.vm.NewIntrinsicInstance("Landroid/content/pm/ServiceInfo;");
    const auto roots = call.vm.ProtectReferences(std::array{info, application_info});
    PopulateComponentInfo(call, context, info, service.name, service.enabled,
                          loader::AndroidManifestServiceExported(service), service.process_name, application_info);
    if (service.permission)
        SetPackageInfoRef(call, info, "permission", "Ljava/lang/String;", PackageInfoString(call, *service.permission));
    SetPackageInfoInt(call, info, "flags", static_cast<std::int32_t>(service.flags));
    SetComponentMetaData(call, context, info, service.meta_data, include_meta_data);
    return info;
}

namespace {

[[nodiscard]] dx::VmObjectRef MakePermissionInfo(dx::IntrinsicContext& call, const Context& context,
                                                 const loader::AndroidManifestPermissionDefinition& definition,
                                                 const bool include_meta_data) {
    const auto info = call.vm.NewIntrinsicInstance("Landroid/content/pm/PermissionInfo;");
    const auto root = call.vm.ProtectReferences(std::array{info});
    SetPackageInfoRef(call, info, "name", "Ljava/lang/String;", PackageInfoString(call, definition.name));
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;",
                      PackageInfoString(call, definition.package_name));
    SetPackageInfoInt(call, info, "protectionLevel", static_cast<std::int32_t>(definition.protection_level));
    SetPackageInfoInt(call, info, "flags", static_cast<std::int32_t>(definition.flags));
    SetPackageInfoInt(call, info, "descriptionRes", static_cast<std::int32_t>(definition.description_res));
    if (definition.group)
        SetPackageInfoRef(call, info, "group", "Ljava/lang/String;", PackageInfoString(call, *definition.group));
    if (definition.nonlocalized_description)
        SetPackageInfoRef(call, info, "nonLocalizedDescription", "Ljava/lang/CharSequence;",
                          PackageInfoString(call, *definition.nonlocalized_description));
    SetComponentMetaData(call, context, info, definition.meta_data, include_meta_data);
    return info;
}

template <typename Values, typename MakeInfo>
dx::VmObjectRef MakeInfoArray(dx::IntrinsicContext& call, const char* descriptor, const Values& values,
                              MakeInfo make_info) {
    if (values.empty()) return dx::VmObjectRef{};
    const auto array = NewServiceArray(call.vm, descriptor, static_cast<JniSize>(values.size()));
    const auto root = call.vm.ProtectReferences(std::array{array});
    JniSize index = 0;
    for (const auto& value : values)
        call.vm.Model().SetObjectElement(array, index++, make_info(value));
    return array;
}

template <typename Components, typename MakeInfo>
dx::VmObjectRef MakePackageComponentArray(dx::IntrinsicContext& call, const char* descriptor,
                                          const Components& components, std::int32_t flags, MakeInfo make_info) {
    if (components.empty()) return dx::VmObjectRef{};
    // PackageParser uses each declaration's enabled bit, independently of Settings.isEnabledLPr.
    const auto enabled = [flags](const auto& component) {
        return component.enabled || (flags & kGetDisabledComponents);
    };
    const auto count = std::ranges::count_if(components, enabled);
    const auto array = NewServiceArray(call.vm, descriptor, static_cast<JniSize>(count));
    const auto root = call.vm.ProtectReferences(std::array{array});
    JniSize index = 0;
    for (const auto& component : components)
        if (enabled(component)) call.vm.Model().SetObjectElement(array, index++, make_info(component));
    return array;
}

dx::VmObjectRef MakeInstrumentationInfo(dx::IntrinsicContext& call, const Context& context,
                                        const loader::AndroidManifestInstrumentation& declaration, bool include_meta) {
    const auto info = NewPackageQueryObject(call, "Landroid/content/pm/InstrumentationInfo;");
    const auto root = call.vm.ProtectReferences(std::array{info});
    SetPackageInfoRef(call, info, "name", "Ljava/lang/String;", PackageInfoString(call, declaration.name));
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;", PackageInfoString(call, context->package_name));
    SetPackageInfoRef(call, info, "targetPackage", "Ljava/lang/String;",
                      PackageInfoString(call, declaration.target_package));
    SetPackageInfoRef(call, info, "sourceDir", "Ljava/lang/String;",
                      PackageInfoString(call, context->package_resource_path));
    SetPackageInfoRef(call, info, "publicSourceDir", "Ljava/lang/String;",
                      PackageInfoString(call, context->package_resource_path));
    SetPackageInfoRef(call, info, "dataDir", "Ljava/lang/String;",
                      PackageInfoString(call, "/data/data/" + context->package_name));
    SetPackageInfoRef(call, info, "nativeLibraryDir", "Ljava/lang/String;", PackageInfoString(call, "/data/app-lib"));
    SetPackageInfoBoolean(call, info, "handleProfiling", declaration.handle_profiling);
    SetPackageInfoBoolean(call, info, "functionalTest", declaration.functional_test);
    SetPackageInfoInt(call, info, "icon", static_cast<std::int32_t>(declaration.icon));
    SetPackageInfoInt(call, info, "logo", static_cast<std::int32_t>(declaration.logo));
    if (declaration.label) {
        if (const auto* resource = std::get_if<std::uint32_t>(&*declaration.label))
            SetPackageInfoInt(call, info, "labelRes", static_cast<std::int32_t>(*resource));
        else
            SetPackageInfoRef(call, info, "nonLocalizedLabel", "Ljava/lang/CharSequence;",
                              PackageInfoString(call, std::get<std::string>(*declaration.label)));
    }
    SetComponentMetaData(call, context, info, declaration.meta_data, include_meta);
    return info;
}

dx::VmObjectRef MakePackageGids(dx::IntrinsicContext& call, const Context& context) {
    // API19 android-4.4.4_r2.0.1 frameworks/base/data/etc/platform.xml and
    // system/core/include/private/android_filesystem_config.h. The AOSP
    // platform mapping has no top-level global groups.
    struct PermissionGids {
        std::string_view permission;
        std::array<std::uint32_t, 3> gids;
    };

    constexpr PermissionGids platform[] = {
        {"android.permission.BLUETOOTH_ADMIN", {3001}},
        {"android.permission.BLUETOOTH", {3002}},
        {"android.permission.BLUETOOTH_STACK", {3008}},
        {"android.permission.NET_TUNNELING", {1016}},
        {"android.permission.INTERNET", {3003}},
        {"android.permission.READ_LOGS", {1007}},
        {"android.permission.READ_EXTERNAL_STORAGE", {1028}},
        {"android.permission.WRITE_EXTERNAL_STORAGE", {1028, 1015}},
        {"android.permission.ACCESS_ALL_EXTERNAL_STORAGE", {1028, 1015, 1035}},
        {"android.permission.WRITE_MEDIA_STORAGE", {1023}},
        {"android.permission.ACCESS_MTP", {1024}},
        {"android.permission.NET_ADMIN", {3005}},
        {"android.permission.ACCESS_CACHE_FILESYSTEM", {2001}},
        {"android.permission.DIAGNOSTIC", {1004, 2002}},
        {"android.permission.READ_NETWORK_USAGE_HISTORY", {3006}},
        {"android.permission.MODIFY_NETWORK_ACCOUNTING", {3007}},
        {"android.permission.LOOP_RADIO", {1030}},
    };
    std::vector<std::uint32_t> gids;
    for (const auto& permission : context->requested_permissions) {
        if (!HoldsPermission(context, permission)) continue;
        const auto mapping = std::ranges::find(platform, permission, &PermissionGids::permission);
        if (mapping == std::end(platform)) continue;
        for (const auto gid : mapping->gids)
            if (gid && std::ranges::find(gids, gid) == gids.end()) gids.push_back(gid);
    }
    if (gids.empty()) return dx::VmObjectRef{};
    const auto result = call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[I"),
                                                          JniPrimitiveKind::integer, static_cast<JniSize>(gids.size()));
    JniSize index = 0;
    for (const auto gid : gids)
        call.vm.Model().SetPrimitiveElement(result, index++, gid);
    return result;
}

template <typename Certificates>
dx::VmObjectRef MakeSignatureArray(dx::IntrinsicContext& call, const Certificates& certificates) {
    return MakeInfoArray(call, "[Landroid/content/pm/Signature;", certificates, [&](const auto& der) {
        const auto bytes = call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[B"),
                                                             JniPrimitiveKind::byte, static_cast<JniSize>(der.size()));
        const auto root = call.vm.ProtectReferences(std::array{bytes});
        call.vm.Model().WriteByteRegion(bytes, 0, der);
        return NewPlatformObject(call.vm, "Landroid/content/pm/Signature;", "([B)V", {dx::VmValue::Ref(bytes)});
    });
}

dx::VmObjectRef MakePackageSignatures(dx::IntrinsicContext& call, const Context& context, std::string_view method) {
    std::call_once(context->package_signatures_once, [&] {
        try {
            // The session mounts these same immutable bytes at package_resource_path.
            context->package_signatures = loader::ReadApkSignatureCertificates(context->ApkBytes(), context->archive);
        } catch (const std::exception& error) {
            context->package_signature_error = error.what();
        }
    });
    if (!context->package_signature_error.empty())
        UnsupportedPackageQuery(call, "dexvm.package_signatures",
                                std::string(method) + ": GET_SIGNATURES: " + context->package_signature_error);

    return MakeSignatureArray(call, context->package_signatures);
}

dx::VmObjectRef MakeGooglePlaySystemApplicationInfo(dx::IntrinsicContext& call,
                                                    const GooglePlaySystemPackage& package) {
    const auto info = NewPackageQueryObject(call, kApplicationInfo);
    const auto root = call.vm.ProtectReferences(std::array{info});
    const auto name = call.vm.NewStringUtf8(package.name);
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;", name);
    SetPackageInfoRef(call, info, "processName", "Ljava/lang/String;", name);
    SetPackageInfoInt(call, info, "uid", package.uid);
    SetPackageInfoInt(call, info, "flags",
                      PackageIntConstant(call, kApplicationInfo, "FLAG_SYSTEM") |
                          PackageIntConstant(call, kApplicationInfo, "FLAG_INSTALLED"));
    SetPackageInfoBoolean(call, info, "enabled", package.enabled);
    SetPackageInfoInt(call, info, "enabledSetting", package.enabled ? 0 : GooglePlaySystemPackageEnabledSetting(call));
    SetPackageInfoInt(call, info, "targetSdkVersion", package.target_sdk_version);
    const auto source_dir = call.vm.NewStringUtf8(package.source_dir);
    SetPackageInfoRef(call, info, "sourceDir", "Ljava/lang/String;", source_dir);
    SetPackageInfoRef(call, info, "publicSourceDir", "Ljava/lang/String;", source_dir);
    SetPackageInfoRef(call, info, "dataDir", "Ljava/lang/String;",
                      call.vm.NewStringUtf8("/data/data/" + std::string(package.name)));
    return info;
}

dx::VmObjectRef MakeGooglePlayComponentInfo(dx::IntrinsicContext& call, const Context& context, std::string_view name,
                                            bool activity, std::string_view package_name = kPlayStorePackage) {
    const auto* package = FindGooglePlaySystemPackage(context, package_name);
    if (!package) return dx::VmObjectRef{};
    const auto application = MakeGooglePlaySystemApplicationInfo(call, *package);
    const auto app_root = call.vm.ProtectReferences(std::array{application});
    const auto info = NewPackageQueryObject(call, activity ? "Landroid/content/pm/ActivityInfo;"
                                                           : "Landroid/content/pm/ServiceInfo;");
    const auto root = call.vm.ProtectReferences(std::array{info});
    SetPackageInfoRef(call, info, "applicationInfo", kApplicationInfo, application);
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;", call.vm.NewStringUtf8(package_name));
    SetPackageInfoRef(call, info, "processName", "Ljava/lang/String;", call.vm.NewStringUtf8(package_name));
    SetPackageInfoRef(call, info, "name", "Ljava/lang/String;", call.vm.NewStringUtf8(name));
    SetPackageInfoBoolean(call, info, "enabled", true);
    SetPackageInfoBoolean(call, info, "exported", true);
    return info;
}

dx::VmObjectRef MakeGooglePlaySystemPackageInfo(dx::IntrinsicContext& call, const Context& context,
                                                const GooglePlaySystemPackage& package, std::int32_t flags) {
    // The install and update times default to zero, as in the current APK projection.
    const auto info = NewPackageQueryObject(call, "Landroid/content/pm/PackageInfo;");
    const auto root = call.vm.ProtectReferences(std::array{info});
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;", call.vm.NewStringUtf8(package.name));
    SetPackageInfoInt(call, info, "versionCode", package.version_code);
    SetPackageInfoRef(call, info, "versionName", "Ljava/lang/String;", call.vm.NewStringUtf8(package.version_name));
    if (!package.shared_user_id.empty())
        SetPackageInfoRef(call, info, "sharedUserId", "Ljava/lang/String;",
                          call.vm.NewStringUtf8(package.shared_user_id));
    SetPackageInfoRef(call, info, "applicationInfo", kApplicationInfo,
                      MakeGooglePlaySystemApplicationInfo(call, package));
    if ((flags & kGetActivities) && package.name == kPlayStorePackage) {
        constexpr auto type = "[Landroid/content/pm/ActivityInfo;";
        SetPackageInfoRef(call, info, "activities", type,
                          MakeInfoArray(call, type, std::array{kPlayStoreActivity}, [&](auto name) {
                              return MakeGooglePlayComponentInfo(call, context, name, true);
                          }));
    }
    if (flags & kGetServices) {
        constexpr auto type = "[Landroid/content/pm/ServiceInfo;";
        std::vector<std::string_view> names;
        for (const auto& service : GooglePlayServices())
            if (service.package == package.name) names.push_back(service.name);
        SetPackageInfoRef(call, info, "services", type, MakeInfoArray(call, type, names, [&](auto name) {
                              return MakeGooglePlayComponentInfo(call, context, name, false, package.name);
                          }));
    }
    constexpr auto unmodeled =
        kGetReceivers | kGetProviders | kGetInstrumentation | kGetPermissions | kGetConfigurations | kGetGids;
    if ((flags & unmodeled) || ((flags & kGetSignatures) && package.signing_certificate.empty())) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.disabled_system_packages", 0);
    }
    if ((flags & kGetSignatures) && !package.signing_certificate.empty())
        SetPackageInfoRef(call, info, "signatures", "[Landroid/content/pm/Signature;",
                          MakeSignatureArray(call, std::array{std::as_bytes(package.signing_certificate)}));
    return info;
}

dx::VmObjectRef MakeGooglePlayResolveInfo(dx::IntrinsicContext& call, const Context& context, std::string_view name,
                                          bool activity, std::string_view package_name = kPlayStorePackage) {
    const auto info = MakeGooglePlayComponentInfo(call, context, name, activity, package_name);
    if (!info.IsValid()) return dx::VmObjectRef{};
    const auto root = call.vm.ProtectReferences(std::array{info});
    const auto result = NewPackageQueryObject(call, "Landroid/content/pm/ResolveInfo;");
    SetPackageInfoRef(call, result, activity ? "activityInfo" : "serviceInfo",
                      activity ? "Landroid/content/pm/ActivityInfo;" : "Landroid/content/pm/ServiceInfo;", info);
    if (activity) SetPackageInfoBoolean(call, result, "isDefault", true);
    return result;
}

[[nodiscard]] dx::VmObjectRef MakePackageInfo(dx::IntrinsicContext& call, const Context& context, std::int32_t flags,
                                              std::string_view method) {
    const auto info = call.vm.NewIntrinsicInstance("Landroid/content/pm/PackageInfo;");
    const auto info_root = call.vm.ProtectReferences(std::array{info});
    SetPackageInfoRef(call, info, "packageName", "Ljava/lang/String;", PackageInfoString(call, context->package_name));
    SetPackageInfoInt(call, info, "versionCode", static_cast<std::int32_t>(context->package_version_code));
    SetPackageInfoRef(call, info, "versionName", "Ljava/lang/String;",
                      PackageInfoString(call, context->package_version_name));
    const auto application = MakePackageApplicationInfo(call, context, flags);
    const auto app_root = call.vm.ProtectReferences(std::array{application});
    SetPackageInfoRef(call, info, "applicationInfo", "Landroid/content/pm/ApplicationInfo;", application);
    const bool meta = (flags & kGetMetaData) != 0;

    if (flags & kGetActivities) {
        constexpr auto type = "[Landroid/content/pm/ActivityInfo;";
        SetPackageInfoRef(
            call, info, "activities", type,
            MakePackageComponentArray(call, type, context->activity_components, flags, [&](const auto& component) {
                return MakeActivityInfo(call, context, component, application, meta);
            }));
    }
    if (flags & kGetReceivers) {
        constexpr auto type = "[Landroid/content/pm/ActivityInfo;";
        SetPackageInfoRef(
            call, info, "receivers", type,
            MakePackageComponentArray(call, type, context->receiver_components, flags, [&](const auto& component) {
                return MakeReceiverInfo(call, context, component, meta, application);
            }));
    }
    if (flags & kGetServices) {
        constexpr auto type = "[Landroid/content/pm/ServiceInfo;";
        SetPackageInfoRef(
            call, info, "services", type,
            MakePackageComponentArray(call, type, context->service_components, flags, [&](const auto& component) {
                return MakeServiceInfo(call, context, component, meta, application);
            }));
    }
    if (flags & kGetProviders) {
        constexpr auto type = "[Landroid/content/pm/ProviderInfo;";
        SetPackageInfoRef(
            call, info, "providers", type,
            MakePackageComponentArray(call, type, context->provider_components, flags, [&](const auto& component) {
                return MakeProviderInfo(call, context, component, application, flags);
            }));
    }
    if (flags & kGetInstrumentation) {
        constexpr auto type = "[Landroid/content/pm/InstrumentationInfo;";
        SetPackageInfoRef(call, info, "instrumentation", type,
                          MakeInfoArray(call, type, context->instrumentation, [&](const auto& declaration) {
                              return MakeInstrumentationInfo(call, context, declaration, meta);
                          }));
    }
    if (flags & kGetPermissions) {
        constexpr auto type = "[Landroid/content/pm/PermissionInfo;";
        SetPackageInfoRef(call, info, "permissions", type,
                          MakeInfoArray(call, type, context->defined_permissions, [&](const auto& declaration) {
                              return MakePermissionInfo(call, context, declaration, meta);
                          }));
        if (!context->requested_permissions.empty()) {
            SetPackageInfoRef(call, info, "requestedPermissions", "[Ljava/lang/String;",
                              MakeStringArray(call, context->requested_permissions));
            const auto bits =
                call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[I"), JniPrimitiveKind::integer,
                                                  static_cast<JniSize>(context->requested_permissions.size()));
            JniSize index = 0;
            for (const auto& permission : context->requested_permissions) {
                // API19 treats all uses-permission declarations as required.
                call.vm.Model().SetPrimitiveElement(bits, index++,
                                                    1U | (HoldsPermission(context, permission) ? 2U : 0U));
            }
            SetPackageInfoRef(call, info, "requestedPermissionsFlags", "[I", bits);
        }
    }
    if (flags & kGetConfigurations) {
        constexpr auto config_type = "[Landroid/content/pm/ConfigurationInfo;";
        SetPackageInfoRef(
            call, info, "configPreferences", config_type,
            MakeInfoArray(call, config_type, context->package_configurations, [&](const auto& declaration) {
                const auto config = NewPackageQueryObject(call, "Landroid/content/pm/ConfigurationInfo;");
                SetPackageInfoInt(call, config, "reqTouchScreen", declaration.touchscreen);
                SetPackageInfoInt(call, config, "reqKeyboardType", declaration.keyboard);
                SetPackageInfoInt(call, config, "reqNavigation", declaration.navigation);
                SetPackageInfoInt(call, config, "reqInputFeatures", declaration.input_features);
                SetPackageInfoInt(call, config, "reqGlEsVersion", declaration.gl_es_version);
                return config;
            }));
        constexpr auto feature_type = "[Landroid/content/pm/FeatureInfo;";
        SetPackageInfoRef(
            call, info, "reqFeatures", feature_type,
            MakeInfoArray(call, feature_type, context->package_required_features, [&](const auto& declaration) {
                const auto feature = NewPackageQueryObject(call, "Landroid/content/pm/FeatureInfo;");
                const auto root = call.vm.ProtectReferences(std::array{feature});
                if (declaration.name)
                    SetPackageInfoRef(call, feature, "name", "Ljava/lang/String;",
                                      PackageInfoString(call, *declaration.name));
                SetPackageInfoInt(call, feature, "reqGlEsVersion", declaration.gl_es_version);
                SetPackageInfoInt(call, feature, "flags", declaration.required ? 1 : 0);
                return feature;
            }));
    }
    if (flags & kGetGids) SetPackageInfoRef(call, info, "gids", "[I", MakePackageGids(call, context));
    if (flags & kGetSignatures)
        SetPackageInfoRef(call, info, "signatures", "[Landroid/content/pm/Signature;",
                          MakePackageSignatures(call, context, method));
    return info;
}

dx::VmValue InstalledApplications(dx::IntrinsicContext& call, const Context& context) {
    if (!context->package_inventory_known || context->package_name.empty() || context->package_resource_path.empty() ||
        context->package_resource_path.front() != '/') {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.installed_applications", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "getInstalledApplications requires the sealed single-APK "
                              "installed inventory"};
    }
    const auto flags = PackageQueryFlags(call, context, call.arguments[0].AsInt(), kApplicationFlags,
                                         "getInstalledApplications", "dexvm.installed_applications");
    const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
    const auto list_root = call.vm.ProtectReferences(std::array{list});
    // AOSP lists installed applications even when enabled=false.
    // Each query gets a fresh value; Context's stable object is separate.
    const auto application = MakePackageApplicationInfo(call, context, flags);
    const auto application_root = call.vm.ProtectReferences(std::array{application});
    static_cast<void>(
        CallAndroidMethod(call.vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(application)}));
    for (const auto& package : GooglePlaySystemPackages(context)) {
        const auto info = MakeGooglePlaySystemApplicationInfo(call, package);
        const auto root = call.vm.ProtectReferences(std::array{info});
        static_cast<void>(CallAndroidMethod(call.vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
    }
    return dx::VmValue::Ref(list);
}

dx::VmValue PackageActivityInfo(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef component,
                                const std::int32_t raw_flags) {
    const auto component_package = CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref;
    if (call.vm.StringUtf8(component_package) == kPlayStorePackage) {
        const auto name =
            call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref);
        return dx::VmValue::Ref(name == kPlayStoreActivity ? MakeGooglePlayComponentInfo(call, context, name, true)
                                                           : dx::VmObjectRef{});
    }
    const auto name = ReadCurrentPackageComponentName(call, context, component);
    if (!name) return dx::VmValue::Ref(dx::VmObjectRef{});
    if (!context->activity_inventory_known)
        UnsupportedPackageQuery(call, "dexvm.activity_info",
                                "getActivityInfo requires current-package component facts");
    const auto flags =
        PackageQueryFlags(call, context, raw_flags, kComponentFlags, "getActivityInfo", "dexvm.activity_info");
    const auto* found = loader::FindAndroidManifestActivityComponent(context->activity_components, *name);
    if (found == nullptr || !IsPackageComponentEnabled(context, found->name, found->enabled, flags))
        return dx::VmValue::Ref(dx::VmObjectRef{});
    const auto application = MakePackageApplicationInfo(call, context, flags);
    const auto root = call.vm.ProtectReferences(std::array{application});
    return dx::VmValue::Ref(MakeActivityInfo(call, context, *found, application, (flags & kGetMetaData) != 0));
}

dx::VmValue InstallerPackageName(dx::IntrinsicContext& call, const Context& context) {
    const auto ref = call.arguments[0].ref;
    const auto package = ref.IsValid() ? call.vm.StringUtf8(ref) : "null";
    if (!ref.IsValid() || package.empty() ||
        (package != context->package_name && !FindGooglePlaySystemPackage(context, package)))
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown package: " + package};
    const auto found = context->device_state.installer_package_name.find(package);
    return found == context->device_state.installer_package_name.end() ? dx::VmValue::Ref(dx::VmObjectRef{})
                                                                       : MakeString(call, found->second);
}

dx::VmValue PackageCheckPermission(dx::IntrinsicContext& call, const Context& context) {
    const auto permission = PackageRequiredString(call, 0U, "permissionName");
    const auto package = PackageRequiredString(call, 1U, "packageName");
    return dx::VmValue::Int(package == context->package_name && HoldsPermission(context, permission)
                                ? kPermissionGranted
                                : kPermissionDenied);
}

std::set<std::string> AvailableSystemFeatures(const Context& context) {
    std::set<std::string> names(context->system_features.begin(), context->system_features.end());
    if (context->device_state.telephony.phone_type == 1) {
        names.emplace("android.hardware.telephony");
        names.emplace("android.hardware.telephony.gsm");
    }
    for (const auto& sensor : context->sensor_directory->Sensors()) {
        if (sensor.type == 1) names.emplace("android.hardware.sensor.accelerometer");
        if (sensor.type == 2) names.emplace("android.hardware.sensor.compass");
        if (sensor.type == 4) names.emplace("android.hardware.sensor.gyroscope");
    }
    return names;
}

dx::VmValue PackageHasSystemFeature(dx::IntrinsicContext& call, const Context& context) {
    return dx::VmValue::Int(AvailableSystemFeatures(context).contains(PackageRequiredString(call, 0U, "name")));
}

dx::VmValue QueryReceiverInfo(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef component,
                              const std::int32_t raw_flags) {
    const auto class_name = ReadCurrentPackageComponentName(call, context, component);
    if (!class_name) return dx::VmValue::Ref(dx::VmObjectRef{});
    if (!context->receiver_inventory_known)
        UnsupportedPackageQuery(call, "dexvm.receiver_info",
                                "getReceiverInfo requires current-package component facts");
    const auto flags =
        PackageQueryFlags(call, context, raw_flags, kComponentFlags, "getReceiverInfo", "dexvm.receiver_info");
    const auto found = std::find_if(context->receiver_components.rbegin(), context->receiver_components.rend(),
                                    [&](const auto& receiver) { return receiver.name == *class_name; });
    if (found == context->receiver_components.rend() ||
        !IsPackageComponentEnabled(context, found->name, found->enabled, flags))
        return dx::VmValue::Ref(dx::VmObjectRef{});
    const auto application = MakePackageApplicationInfo(call, context, flags);
    const auto root = call.vm.ProtectReferences(std::array{application});
    return dx::VmValue::Ref(MakeReceiverInfo(call, context, *found, (flags & kGetMetaData) != 0, application));
}

dx::VmValue QueryServiceInfo(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef component,
                             const std::int32_t raw_flags) {
    const auto package = CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref;
    if (call.vm.StringUtf8(package) == kPlayStorePackage || call.vm.StringUtf8(package) == kGooglePlayServicesPackage) {
        const auto intent = NewPlatformObject(call.vm, "Landroid/content/Intent;", "()V", {});
        const auto root = call.vm.ProtectReferences(std::array{intent});
        static_cast<void>(CallAndroidMethod(call.vm, intent, "setComponent",
                                            "(Landroid/content/ComponentName;)Landroid/content/Intent;",
                                            {dx::VmValue::Ref(component)}));
        if (const auto* service = MatchGooglePlayService(call.vm, intent))
            return dx::VmValue::Ref(MakeGooglePlayComponentInfo(call, context, service->name, false, service->package));
        return dx::VmValue::Ref(dx::VmObjectRef{});
    }
    const auto class_name = ReadCurrentPackageComponentName(call, context, component);
    if (!class_name) return dx::VmValue::Ref(dx::VmObjectRef{});
    if (!context->service_inventory_known)
        UnsupportedPackageQuery(call, "dexvm.service_info", "getServiceInfo requires current-package component facts");
    const auto flags =
        PackageQueryFlags(call, context, raw_flags, kComponentFlags, "getServiceInfo", "dexvm.service_info");
    const auto found = std::find_if(context->service_components.rbegin(), context->service_components.rend(),
                                    [&](const auto& service) { return service.name == *class_name; });
    if (found == context->service_components.rend() ||
        !IsPackageComponentEnabled(context, found->name, found->enabled, flags))
        return dx::VmValue::Ref(dx::VmObjectRef{});
    const auto application = MakePackageApplicationInfo(call, context, flags);
    const auto root = call.vm.ProtectReferences(std::array{application});
    return dx::VmValue::Ref(MakeServiceInfo(call, context, *found, (flags & kGetMetaData) != 0, application));
}

dx::VmValue QueryProviderInfo(dx::IntrinsicContext& call, const Context& context, dx::VmObjectRef component,
                              std::int32_t raw_flags);

using ComponentInfoQuery = dx::VmValue (*)(dx::IntrinsicContext&, const Context&, dx::VmObjectRef, std::int32_t);

struct IntentTarget {
    dx::VmObjectRef intent;
    dx::VmObjectRef component;
};

IntentTarget ReadIntentTarget(dx::Interpreter& vm, dx::VmObjectRef intent) {
    constexpr auto component_type = "()Landroid/content/ComponentName;";
    auto component = CallAndroidMethod(vm, intent, "getComponent", component_type).ref;
    if (!component.IsValid()) {
        const auto selector = CallAndroidMethod(vm, intent, "getSelector", "()Landroid/content/Intent;").ref;
        if (selector.IsValid()) {
            intent = selector;
            component = CallAndroidMethod(vm, intent, "getComponent", component_type).ref;
        }
    }
    return {intent, component};
}

[[nodiscard]] dx::VmObjectRef QueryExplicitComponent(dx::IntrinsicContext& call, const Context& context,
                                                     const dx::VmObjectRef component, const std::int32_t flags,
                                                     const ComponentInfoQuery query_info) {
    const auto component_root = call.vm.ProtectReferences(std::array{component});
    // getXxxInfo masks both query-only bits, including the overloaded 0x40 bit.
    const auto info = query_info(call, context, component, flags).ref;
    if (!info.IsValid()) return dx::VmObjectRef{};
    const auto info_root = call.vm.ProtectReferences(std::array{info});
    const auto result = NewPackageQueryObject(call, "Landroid/content/pm/ResolveInfo;");
    if (query_info == QueryServiceInfo)
        SetPackageInfoRef(call, result, "serviceInfo", "Landroid/content/pm/ServiceInfo;", info);
    else if (query_info == QueryProviderInfo)
        SetPackageInfoRef(call, result, "providerInfo", "Landroid/content/pm/ProviderInfo;", info);
    else
        SetPackageInfoRef(call, result, "activityInfo", "Landroid/content/pm/ActivityInfo;", info);
    return result;
}

[[nodiscard]] dx::VmValue MakeComponentQueryList(dx::IntrinsicContext& call, const dx::VmObjectRef result) {
    const auto result_root = call.vm.ProtectReferences(std::array{result});
    const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
    const auto list_root = call.vm.ProtectReferences(std::array{list});
    if (result.IsValid())
        static_cast<void>(CallAndroidMethod(call.vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(result)}));
    return dx::VmValue::Ref(list);
}

}  // namespace

dx::VmObjectRef MaterializeIntentFilter(dx::Interpreter& vm, const loader::AndroidManifestIntentFilter& filter) {
    const auto object = NewPlatformObject(vm, "Landroid/content/IntentFilter;", "()V", {});
    const auto root = vm.ProtectReferences(std::array{object});
    const auto add = [&](const char* method, const std::string& value) {
        static_cast<void>(CallAndroidMethod(vm, object, method, "(Ljava/lang/String;)V",
                                            {dx::VmValue::Ref(vm.NewStringUtf8(value))}));
    };
    for (const auto& action : filter.actions)
        add("addAction", action);
    for (const auto& category : filter.categories)
        add("addCategory", category);
    for (const auto& data : filter.data) {
        if (data.scheme) add("addDataScheme", *data.scheme);
        if (data.mime_type) add("addDataType", *data.mime_type);
        if (data.host) {
            const auto host = vm.NewStringUtf8(*data.host);
            const auto host_root = vm.ProtectReferences(std::array{host});
            const auto port = data.port ? vm.NewStringUtf8(*data.port) : dx::VmObjectRef{};
            static_cast<void>(CallAndroidMethod(vm, object, "addDataAuthority",
                                                "(Ljava/lang/String;Ljava/lang/String;)V",
                                                {dx::VmValue::Ref(host), dx::VmValue::Ref(port)}));
        }
        const auto patterns = [&](const char* method, const auto& values) {
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (*values[i])
                    static_cast<void>(CallAndroidMethod(
                        vm, object, method, "(Ljava/lang/String;I)V",
                        {dx::VmValue::Ref(vm.NewStringUtf8(**values[i])), dx::VmValue::Int(static_cast<int>(i))}));
            }
        };
        patterns("addDataPath", std::array{&data.path, &data.path_prefix, &data.path_pattern});
        patterns("addDataSchemeSpecificPart", std::array{&data.ssp, &data.ssp_prefix, &data.ssp_pattern});
    }
    static_cast<void>(CallAndroidMethod(vm, object, "setPriority", "(I)V", {dx::VmValue::Int(filter.priority)}));
    return object;
}

namespace {

template <typename Components>
std::vector<IntentComponentMatch> MatchInstalledIntentComponents(dx::Interpreter& vm, const Context& context,
                                                                 const Components& components, dx::VmObjectRef intent,
                                                                 dx::VmObjectRef resolved_type, std::int32_t flags,
                                                                 bool allow_empty_package = false) {
    if (const auto selector = CallAndroidMethod(vm, intent, "getSelector", "()Landroid/content/Intent;").ref;
        selector.IsValid())
        intent = selector;
    const auto package = CallAndroidMethod(vm, intent, "getPackage", "()Ljava/lang/String;").ref;
    bool package_scoped = false;
    if (package.IsValid()) {
        const auto name = vm.StringUtf8(package);
        if (name != context->package_name && !(allow_empty_package && name.empty())) return {};
        package_scoped = !name.empty();
    }
    const auto action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;");
    const auto scheme = CallAndroidMethod(vm, intent, "getScheme", "()Ljava/lang/String;");
    const auto data = CallAndroidMethod(vm, intent, "getData", "()Landroid/net/Uri;");
    const auto categories = CallAndroidMethod(vm, intent, "getCategories", "()Ljava/util/Set;");
    if (!package_scoped && !action.ref.IsValid() && !scheme.ref.IsValid() && !resolved_type.IsValid()) return {};
    const auto log_tag = vm.NewStringUtf8("PackageManager");
    const auto tag_root = vm.ProtectReferences(std::array{log_tag});

    std::vector<IntentComponentMatch> matches;
    for (std::size_t index = 0; index < components.size(); ++index) {
        const auto& component = components[index];
        if (!IsPackageComponentEnabled(context, component.name, component.enabled, flags)) continue;
        if (std::ranges::any_of(
                matches, [&](const auto& match) { return components[match.component_index].name == component.name; }))
            continue;
        for (const auto& filter : component.intent_filters) {
            const bool is_default = FilterContains(filter.categories, "android.intent.category.DEFAULT");
            if ((flags & kMatchDefaultOnly) && !is_default) continue;
            if (action.ref.IsValid() && !FilterContains(filter.actions, vm.StringUtf8(action.ref))) continue;
            const auto object = MaterializeIntentFilter(vm, filter);
            const auto root = vm.ProtectReferences(std::array{object});
            const auto score =
                CallAndroidMethod(
                    vm, object, "match",
                    "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/net/Uri;Ljava/util/Set;Ljava/lang/String;)I",
                    {action, dx::VmValue::Ref(resolved_type), scheme, data, categories, dx::VmValue::Ref(log_tag)})
                    .AsInt();
            if (score < 0) continue;
            matches.push_back({index, &filter, score, is_default});
            break;
        }
    }
    std::stable_sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        return std::tie(a.filter->priority, a.is_default, a.score) >
               std::tie(b.filter->priority, b.is_default, b.score);
    });
    return matches;
}

template <typename Components, typename MakeInfo>
dx::VmValue MaterializeIntentMatches(dx::IntrinsicContext& call, const Context& context, const Components& components,
                                     const std::vector<IntentComponentMatch>& matches, std::int32_t flags,
                                     const char* info_field, const char* info_type, MakeInfo make_info) {
    auto& vm = call.vm;
    const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
    const auto list_root = vm.ProtectReferences(std::array{list});
    if (matches.empty()) return dx::VmValue::Ref(list);
    const auto app = MakePackageApplicationInfo(call, context, flags);
    const auto app_root = vm.ProtectReferences(std::array{app});
    for (const auto& match : matches) {
        const auto result = NewPackageQueryObject(call, "Landroid/content/pm/ResolveInfo;");
        const auto root = vm.ProtectReferences(std::array{result});
        SetPackageInfoRef(call, result, info_field, info_type,
                          make_info(components[match.component_index], app, flags));
        SetPackageInfoInt(call, result, "priority", match.filter->priority);
        SetPackageInfoInt(call, result, "match", match.score);
        SetPackageInfoBoolean(call, result, "isDefault", match.is_default);
        SetPackageInfoInt(call, result, "icon", static_cast<int>(match.filter->icon));
        if (match.filter->label) {
            if (const auto* resource = std::get_if<std::uint32_t>(&*match.filter->label))
                SetPackageInfoInt(call, result, "labelRes", static_cast<int>(*resource));
            else
                SetPackageInfoRef(call, result, "nonLocalizedLabel", "Ljava/lang/CharSequence;",
                                  PackageInfoString(call, std::get<std::string>(*match.filter->label)));
        }
        if (flags & kGetResolvedFilter)
            SetPackageInfoRef(call, result, "filter", "Landroid/content/IntentFilter;",
                              MaterializeIntentFilter(vm, *match.filter));
        static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(result)}));
    }
    return dx::VmValue::Ref(list);
}

template <typename Components, typename MakeInfo>
dx::VmValue QueryInstalledIntentComponents(dx::IntrinsicContext& call, const Context& context,
                                           const Components& components, const bool inventory_known,
                                           const ComponentInfoQuery query_info, const char* info_field,
                                           const char* info_type, const std::int32_t read_flags,
                                           std::string_view method, std::string_view capability, MakeInfo make_info) {
    if (call.arguments[3].AsInt() != 0)
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "component query outside the current user"};
    auto intent = dx::IntrinsicCall(call).NonNullRef(0, "intent");
    const auto raw_flags = call.arguments[2].AsInt();
    const auto target = ReadIntentTarget(call.vm, intent);
    if (target.component.IsValid())
        return MakeComponentQueryList(call,
                                      QueryExplicitComponent(call, context, target.component, raw_flags, query_info));

    if (!inventory_known)
        UnsupportedPackageQuery(call, capability, std::string(method) + ": component inventory is unavailable");
    const auto flags = PackageQueryFlags(call, context, raw_flags, read_flags, method, capability);
    const auto matches =
        MatchInstalledIntentComponents(call.vm, context, components, intent, call.arguments[1].ref, flags);
    return MaterializeIntentMatches(call, context, components, matches, flags, info_field, info_type, make_info);
}

dx::VmValue QueryInstalledActivities(dx::IntrinsicContext& call, const Context& context, std::string_view method) {
    const auto intent = dx::IntrinsicCall(call).NonNullRef(0, "intent");
    if (IsGooglePlayStoreIntent(call.vm, intent)) {
        if (call.arguments[3].AsInt() != 0)
            throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "activity query outside the current user"};
        return MakeComponentQueryList(call, MakeGooglePlayResolveInfo(call, context, kPlayStoreActivity, true));
    }
    return QueryInstalledIntentComponents(
        call, context, context->activity_components, context->activity_inventory_known, PackageActivityInfo,
        "activityInfo", "Landroid/content/pm/ActivityInfo;", kIntentFlags, method, "dexvm.activity_query",
        [&](const auto& component, dx::VmObjectRef app, std::int32_t flags) {
            return MakeActivityInfo(call, context, component, app, (flags & kGetMetaData) != 0);
        });
}

dx::VmValue QueryPermissionInfo(dx::IntrinsicContext& call, const Context& context) {
    const auto name = PackageRequiredString(call, 0U, "permissionName");
    if (!context->permission_inventory_known) {
        if (auto* ledger = call.vm.Ledger()) ledger->RecordUnimplemented("dexvm.permission_info", 0);
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                              "getPermissionInfo requires current-package definitions"};
    }
    const auto found =
        std::find_if(context->defined_permissions.begin(), context->defined_permissions.end(),
                     [&](const auto& definition) { return definition.registered && definition.name == name; });
    if (found == context->defined_permissions.end()) return dx::VmValue::Ref(dx::VmObjectRef{});
    const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kGetMetaData, "getPermissionInfo",
                                         "dexvm.permission_info");
    return dx::VmValue::Ref(MakePermissionInfo(call, context, *found, (flags & kGetMetaData) != 0));
}

}  // namespace

dx::VmObjectRef MakeProviderInfo(dx::IntrinsicContext& call, const Context& context,
                                 const loader::AndroidManifestProviderComponent& provider,
                                 dx::VmObjectRef application_info, std::int32_t flags) {
    const auto info = NewPackageQueryObject(call, "Landroid/content/pm/ProviderInfo;");
    const auto info_root = call.vm.ProtectReferences(std::array{info});
    PopulateComponentInfo(call, context, info, provider.name, provider.enabled,
                          provider.exported.value_or(context->target_sdk_version < 17), provider.process_name,
                          application_info);
    SetPackageInfoRef(call, info, "authority", "Ljava/lang/String;", PackageInfoString(call, provider.authority));
    if (provider.read_permission)
        SetPackageInfoRef(call, info, "readPermission", "Ljava/lang/String;",
                          PackageInfoString(call, *provider.read_permission));
    if (provider.write_permission)
        SetPackageInfoRef(call, info, "writePermission", "Ljava/lang/String;",
                          PackageInfoString(call, *provider.write_permission));
    SetPackageInfoInt(call, info, "initOrder", provider.init_order);
    SetPackageInfoBoolean(call, info, "grantUriPermissions", provider.grant_uri_permissions);
    if (flags & kGetUriPermissionPatterns) {
        constexpr auto type = "[Landroid/os/PatternMatcher;";
        SetPackageInfoRef(call, info, "uriPermissionPatterns", type,
                          MakeInfoArray(call, type, provider.uri_permission_patterns, [&](const auto& pattern) {
                              return NewPlatformObject(call.vm, "Landroid/os/PatternMatcher;", "(Ljava/lang/String;I)V",
                                                       {dx::VmValue::Ref(PackageInfoString(call, pattern.path)),
                                                        dx::VmValue::Int(pattern.type)});
                          }));
    }
    SetComponentMetaData(call, context, info, provider.meta_data, (flags & kGetMetaData) != 0);
    return info;
}

namespace {

dx::VmValue QueryProviderInfo(dx::IntrinsicContext& call, const Context& context, dx::VmObjectRef component,
                              std::int32_t raw_flags) {
    const auto pkg = CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref;
    if (call.vm.StringUtf8(pkg) != context->package_name) return dx::VmValue::Ref(dx::VmObjectRef{});
    const auto class_name = CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref;
    const auto name = call.vm.StringUtf8(class_name);
    const auto flags =
        PackageQueryFlags(call, context, raw_flags, kProviderFlags, "getProviderInfo", "dexvm.provider_info");
    for (const auto& provider : context->provider_components) {
        if (provider.name != name || !IsPackageComponentEnabled(context, provider.name, provider.enabled, flags))
            continue;
        const auto app = MakePackageApplicationInfo(call, context, flags);
        const auto root = call.vm.ProtectReferences(std::array{app});
        return dx::VmValue::Ref(MakeProviderInfo(call, context, provider, app, flags));
    }
    return dx::VmValue::Ref(dx::VmObjectRef{});
}

bool HasProviderAuthority(std::string_view names, std::string_view authority) {
    for (const auto name : names | std::views::split(';'))
        if (std::ranges::equal(name, authority)) return true;
    return false;
}

bool HasManifestComponent(const Context& context, std::string_view name) {
    const auto has = [name](const auto& declarations) {
        return std::ranges::any_of(declarations, [name](const auto& component) { return component.name == name; });
    };
    return has(context->activity_components) || has(context->receiver_components) || has(context->service_components) ||
           has(context->provider_components) || has(context->instrumentation);
}

void WarnEnabledSetting(dx::Interpreter& vm, std::string_view package, std::string_view name, int state,
                        const char* reason) {
    if (auto* log = vm.Log())
        log->Write(
            base::LogLevel::warn, "runtime.package.enabled_setting", reason, {},
            {{"package", std::string(package)}, {"component", std::string(name)}, {"state", std::to_string(state)}});
}

void SetEnabledSetting(dx::IntrinsicContext& call, const Context& context, const std::string& package,
                       const std::optional<std::string>& component, int state, int flags, int user) {
    if (user != 0) return;
    if (state < 0 || state > 4)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Invalid new component state"};
    const bool own = !package.empty() && package == context->package_name;
    const auto* system = FindGooglePlaySystemPackage(context, package);
    if (!own && !system)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                              component ? "Unknown component: " + package + "/" + *component
                                        : "Unknown package: " + package};
    if (!own && !HoldsPermission(context, "android.permission.CHANGE_COMPONENT_ENABLED_STATE"))
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "CHANGE_COMPONENT_ENABLED_STATE is required"};
    if (!own) UnsupportedPackageQuery(call, "dexvm.disabled_system_packages", "system package enabled-state mutation");
    auto& device = context->device_state;
    bool changed = false;
    if (!component) {
        if (device.application_enabled_setting == state) return;
        device.application_enabled_setting = state;
        changed = true;
    } else {
        if (!HasManifestComponent(context, *component)) {
            if (context->target_sdk_version >= 16)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                      "Component class " + *component + " does not exist in " + package};
            WarnEnabledSetting(call.vm, package, *component, state, "component class is absent from Manifest");
        }
        if (state == 3 || state == 4) {
            WarnEnabledSetting(call.vm, package, *component, state, "ignored unsupported component state");
            return;
        }
        const int previous = device.enabled_components.contains(*component)    ? 1
                             : device.disabled_components.contains(*component) ? 2
                                                                               : 0;
        if (previous == state) return;
        device.enabled_components.erase(*component);
        device.disabled_components.erase(*component);
        if (state == 1) device.enabled_components.insert(*component);
        if (state == 2) device.disabled_components.insert(*component);
        changed = true;
    }
    if (changed && !(flags & 1)) StopLocalApplication(call.vm, context);
}

bool CheckPreferredPermission(const Context& context) {
    if (HoldsPermission(context, "android.permission.SET_PREFERRED_APPLICATIONS")) return true;
    if (context->target_sdk_version < 8) return false;
    RequireServicePermission(context, "SET_PREFERRED_APPLICATIONS");
    return false;
}

void SetInstallerPackageName(dx::IntrinsicContext& call, const Context& context) {
    const auto target_ref = call.arguments[0].ref;
    const auto installer_ref = call.arguments[1].ref;
    const auto target = target_ref.IsValid() ? call.vm.StringUtf8(target_ref) : "null";
    const auto known = [&](std::string_view name) {
        return (!name.empty() && name == context->package_name) || FindGooglePlaySystemPackage(context, name);
    };
    if (!target_ref.IsValid() || !known(target))
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown target package"};
    const auto installer = installer_ref.IsValid() ? call.vm.StringUtf8(installer_ref) : std::string{};
    if (installer_ref.IsValid() && !known(installer))
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown installer package"};
    if (installer_ref.IsValid() && installer != context->package_name)
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                              "Caller does not have same cert as new installer package"};
    auto& installers = context->device_state.installer_package_name;
    const auto previous = installers.find(target);
    if (previous != installers.end() && previous->second != context->package_name && known(previous->second))
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                              "Caller does not have same cert as old installer package"};
    if (installer_ref.IsValid())
        installers.insert_or_assign(target, installer);
    else
        installers.erase(target);
}

dx::VmValue QueryIntentActivityOptions(dx::IntrinsicContext& call) {
    auto& vm = call.vm;
    if (call.arguments[6].AsInt() != 0) return dx::VmValue::Ref(NewPackageQueryObject(call, "Ljava/util/ArrayList;"));
    const auto caller = call.arguments[0].ref, specifics = call.arguments[1].ref, types = call.arguments[2].ref;
    const auto intent = dx::IntrinsicCall(call).NonNullRef(3, "intent");
    const auto flags = call.arguments[5].AsInt();
    const auto results_action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;").ref;
    const auto action_root = vm.ProtectReferences(std::array{results_action});
    const auto results = CallAndroidMethod(vm, call.receiver, "queryIntentActivities",
                                           "(Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
                                           {dx::VmValue::Ref(intent), call.arguments[4],
                                            dx::VmValue::Int(flags | kGetResolvedFilter), dx::VmValue::Int(0)})
                             .ref;
    const auto results_root = vm.ProtectReferences(std::array{results});
    const auto size = [&] { return CallAndroidMethod(vm, results, "size", "()I").AsInt(); };
    const auto at = [&](int index) {
        return CallAndroidMethod(vm, results, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(index)}).ref;
    };
    const auto remove = [&](int index) {
        static_cast<void>(CallAndroidMethod(vm, results, "remove", "(I)Ljava/lang/Object;", {dx::VmValue::Int(index)}));
    };
    const auto field = [&](dx::VmObjectRef object, const char* name, const char* type) {
        return dx::VmObjectRef{vm.Model().InstanceSlots(object)[PackageInfoField(call, object, name, type).slot].bits};
    };
    const auto filter = [&](dx::VmObjectRef info) { return field(info, "filter", "Landroid/content/IntentFilter;"); };
    const auto matches_action = [&](dx::VmObjectRef info, dx::VmObjectRef action) {
        const auto value = filter(info);
        return value.IsValid() &&
               CallAndroidMethod(vm, value, "hasAction", "(Ljava/lang/String;)Z", {dx::VmValue::Ref(action)}).AsInt();
    };
    const auto same_action = [&](dx::VmObjectRef action) {
        return results_action.IsValid() && action.IsValid() && vm.StringUtf8(results_action) == vm.StringUtf8(action);
    };
    const auto same_component = [&](dx::VmObjectRef info, dx::VmObjectRef component) {
        const auto activity = field(info, "activityInfo", "Landroid/content/pm/ActivityInfo;");
        const auto name = field(activity, "name", "Ljava/lang/String;");
        const auto app = field(activity, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
        const auto package = field(app, "packageName", "Ljava/lang/String;");
        return vm.StringUtf8(name) ==
                   vm.StringUtf8(CallAndroidMethod(vm, component, "getClassName", "()Ljava/lang/String;").ref) &&
               vm.StringUtf8(package) ==
                   vm.StringUtf8(CallAndroidMethod(vm, component, "getPackageName", "()Ljava/lang/String;").ref);
    };
    int specifics_pos = 0;
    if (specifics.IsValid()) {
        for (JniSize i = 0; i < vm.Model().ArrayLength(specifics); ++i) {
            const auto specific = vm.Model().GetObjectElement(specifics, i);
            if (!specific.IsValid()) continue;
            const auto action = CallAndroidMethod(vm, specific, "getAction", "()Ljava/lang/String;").ref;
            auto component = CallAndroidMethod(vm, specific, "getComponent", "()Landroid/content/ComponentName;").ref;
            const auto roots = vm.ProtectReferences(std::array{action, component});
            dx::VmObjectRef ri, ai;
            if (!component.IsValid()) {
                const auto type = types.IsValid() ? vm.Model().GetObjectElement(types, i) : dx::VmObjectRef{};
                ri = CallAndroidMethod(vm, call.receiver, "resolveIntent",
                                       "(Landroid/content/Intent;Ljava/lang/String;II)Landroid/content/pm/ResolveInfo;",
                                       {dx::VmValue::Ref(specific), dx::VmValue::Ref(type), dx::VmValue::Int(flags),
                                        dx::VmValue::Int(0)})
                         .ref;
                if (!ri.IsValid()) continue;
                ai = field(ri, "activityInfo", "Landroid/content/pm/ActivityInfo;");
                const auto app = field(ai, "applicationInfo", "Landroid/content/pm/ApplicationInfo;");
                const auto resolved_root = vm.ProtectReferences(std::array{ri, ai});
                component = NewAndroidComponentName(vm, field(app, "packageName", "Ljava/lang/String;"),
                                                    field(ai, "name", "Ljava/lang/String;"));
            } else {
                ai = CallAndroidMethod(vm, call.receiver, "getActivityInfo",
                                       "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
                                       {dx::VmValue::Ref(component), dx::VmValue::Int(flags), dx::VmValue::Int(0)})
                         .ref;
                if (!ai.IsValid()) continue;
            }
            const auto specific_roots = vm.ProtectReferences(std::array{ri, ai, component});
            std::optional<dx::Interpreter::RootScope> reused_root;
            for (int j = specifics_pos; j < size(); ++j) {
                const auto candidate = at(j);
                if (!same_component(candidate, component) &&
                    (!action.IsValid() || same_action(action) || !matches_action(candidate, action)))
                    continue;
                if (!ri.IsValid()) {
                    ri = candidate;
                    reused_root.emplace(vm.ProtectReferences(std::array{ri}));
                }
                remove(j--);
            }
            const auto ri_root = vm.ProtectReferences(std::array{ri});
            if (!ri.IsValid()) {
                ri = NewPackageQueryObject(call, "Landroid/content/pm/ResolveInfo;");
                SetPackageInfoRef(call, ri, "activityInfo", "Landroid/content/pm/ActivityInfo;", ai);
            }
            const auto insertion_root = vm.ProtectReferences(std::array{ri});
            SetPackageInfoInt(call, ri, "specificIndex", i);
            static_cast<void>(CallAndroidMethod(vm, results, "add", "(ILjava/lang/Object;)V",
                                                {dx::VmValue::Int(specifics_pos++), dx::VmValue::Ref(ri)}));
        }
    }
    for (int i = specifics_pos; i < size() - 1; ++i) {
        const auto value = filter(at(i));
        if (!value.IsValid()) continue;
        const auto count = CallAndroidMethod(vm, value, "countActions", "()I").AsInt();
        for (int a = 0; a < count; ++a) {
            const auto action =
                CallAndroidMethod(vm, value, "getAction", "(I)Ljava/lang/String;", {dx::VmValue::Int(a)}).ref;
            if (same_action(action)) continue;
            for (int j = i + 1; j < size(); ++j)
                if (matches_action(at(j), action)) remove(j--);
        }
    }
    if (caller.IsValid()) {
        for (int i = 0; i < size(); ++i) {
            if (!same_component(at(i), caller)) continue;
            remove(i);
            break;
        }
    }
    if (!(flags & kGetResolvedFilter))
        for (int i = 0; i < size(); ++i)
            SetPackageInfoRef(call, at(i), "filter", "Landroid/content/IntentFilter;", dx::VmObjectRef{});
    return dx::VmValue::Ref(results);
}
}  // namespace

std::vector<IntentComponentMatch> MatchInstalledActivities(dx::Interpreter& vm, const Context& context,
                                                           dx::VmObjectRef intent, dx::VmObjectRef resolved_type) {
    return MatchInstalledIntentComponents(vm, context, context->activity_components, intent, resolved_type,
                                          kMatchDefaultOnly, /*allow_empty_package=*/true);
}

std::vector<IntentComponentMatch> MatchInstalledServices(dx::IntrinsicContext& call, const Context& context,
                                                         dx::VmObjectRef intent, dx::VmObjectRef resolved_type,
                                                         std::int32_t raw_flags, std::string_view method) {
    if (!context->service_inventory_known) UnsupportedLocalService(call.vm, "service inventory is unavailable");
    const auto flags = PackageQueryFlags(call, context, raw_flags, kIntentFlags, method, "dexvm.service_resolution");
    return MatchInstalledIntentComponents(call.vm, context, context->service_components, intent, resolved_type, flags);
}

Decl Declare_local_PackageService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalPackageService;",
                                                    "Landroid/content/pm/IPackageManager$Stub;");
    builder.VirtualMethod(
        "getPackageInfo", "(Ljava/lang/String;II)Landroid/content/pm/PackageInfo;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[2].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
            const auto package = PackageRequiredString(call, 0U, "packageName");
            if (package != context->package_name) {
                if (const auto* system_package = FindGooglePlaySystemPackage(context, package)) {
                    return dx::VmValue::Ref(MakeGooglePlaySystemPackageInfo(call, context, *system_package,
                                                                            call.arguments[1].AsInt() & kPackageFlags));
                }
                return dx::VmValue::Ref(dx::VmObjectRef{});
            }
            const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kPackageFlags,
                                                 "getPackageInfo", "dexvm.package_info_activities");
            return dx::VmValue::Ref(MakePackageInfo(call, context, flags, "getPackageInfo"));
        });
    builder.VirtualMethod("getPackagesForUid", "(I)[Ljava/lang/String;", [context](dx::IntrinsicContext& call) {
        if (static_cast<std::uint32_t>(call.arguments[0].AsInt()) != context->application_uid)
            return dx::VmValue::Ref(dx::VmObjectRef{});
        return dx::VmValue::Ref(MakeStringArray(call, {context->package_name}));
    });
    builder.VirtualMethod(
        "getApplicationInfo", "(Ljava/lang/String;II)Landroid/content/pm/ApplicationInfo;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[2].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
            const auto package = PackageRequiredString(call, 0U, "packageName");
            if (package != context->package_name) {
                if (const auto* system_package = FindGooglePlaySystemPackage(context, package)) {
                    return dx::VmValue::Ref(MakeGooglePlaySystemApplicationInfo(call, *system_package));
                }
                return dx::VmValue::Ref(dx::VmObjectRef{});
            }
            const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kApplicationFlags,
                                                 "getApplicationInfo", "dexvm.installed_applications");
            return dx::VmValue::Ref(MakePackageApplicationInfo(call, context, flags));
        });
    builder.VirtualMethod("getInstallerPackageName", "(Ljava/lang/String;)Ljava/lang/String;",
                          [context](dx::IntrinsicContext& call) { return InstallerPackageName(call, context); });
    builder.VirtualMethod("checkPermission", "(Ljava/lang/String;Ljava/lang/String;)I",
                          [context](dx::IntrinsicContext& call) { return PackageCheckPermission(call, context); });
    builder.VirtualMethod("hasSystemFeature", "(Ljava/lang/String;)Z",
                          [context](dx::IntrinsicContext& call) { return PackageHasSystemFeature(call, context); });
    builder.VirtualMethod(
        "getInstalledApplications", "(II)Landroid/content/pm/ParceledListSlice;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[1].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
            const auto applications = InstalledApplications(call, context);
            const auto root = call.vm.ProtectReferences(std::array{applications.ref});
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Landroid/content/pm/ParceledListSlice;",
                                                      "(Ljava/util/List;)V", {applications}));
        });
    builder.VirtualMethod(
        "getActivityInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[2].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
            return PackageActivityInfo(call, context, dx::IntrinsicCall(call).NonNullRef(0, "component"),
                                       call.arguments[1].AsInt());
        });
    builder.VirtualMethod(
        "getReceiverInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ActivityInfo;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[2].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
            return QueryReceiverInfo(call, context, dx::IntrinsicCall(call).NonNullRef(0, "component"),
                                     call.arguments[1].AsInt());
        });
    builder.VirtualMethod("getServiceInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ServiceInfo;",
                          [context](dx::IntrinsicContext& call) {
                              if (call.arguments[2].AsInt() != 0)
                                  throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                                        "package query outside the current user"};
                              return QueryServiceInfo(call, context, dx::IntrinsicCall(call).NonNullRef(0, "component"),
                                                      call.arguments[1].AsInt());
                          });
    builder.VirtualMethod("getPermissionInfo", "(Ljava/lang/String;I)Landroid/content/pm/PermissionInfo;",
                          [context](dx::IntrinsicContext& call) { return QueryPermissionInfo(call, context); });
    builder.VirtualMethod("queryIntentActivities", "(Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
                          [context](dx::IntrinsicContext& call) {
                              return QueryInstalledActivities(call, context, "queryIntentActivities");
                          });
    builder.VirtualMethod(
        "resolveIntent", "(Landroid/content/Intent;Ljava/lang/String;II)Landroid/content/pm/ResolveInfo;",
        [context](dx::IntrinsicContext& call) {
            const auto list = QueryInstalledActivities(call, context, "resolveIntent").ref;
            const auto root = call.vm.ProtectReferences(std::array{list});
            if (!CallAndroidMethod(call.vm, list, "size", "()I").AsInt()) return dx::VmValue::Ref(dx::VmObjectRef{});
            return CallAndroidMethod(call.vm, list, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(0)});
        });
    builder.VirtualMethod(
        "getInstalledPackages", "(II)Landroid/content/pm/ParceledListSlice;", [context](dx::IntrinsicContext& call) {
            if (call.arguments[1].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "package query outside the current user"};
            const auto flags = PackageQueryFlags(call, context, call.arguments[0].AsInt(), kPackageFlags,
                                                 "getInstalledPackages", "dexvm.package_info_activities");
            const auto info = MakePackageInfo(call, context, flags, "getInstalledPackages");
            const auto list = MakeComponentQueryList(call, info);
            const auto list_root = call.vm.ProtectReferences(std::array{list.ref});
            for (const auto& package : GooglePlaySystemPackages(context)) {
                const auto system_info = MakeGooglePlaySystemPackageInfo(call, context, package, flags);
                const auto root = call.vm.ProtectReferences(std::array{system_info});
                static_cast<void>(CallAndroidMethod(call.vm, list.ref, "add", "(Ljava/lang/Object;)Z",
                                                    {dx::VmValue::Ref(system_info)}));
            }
            return dx::VmValue::Ref(
                NewPlatformObject(call.vm, "Landroid/content/pm/ParceledListSlice;", "(Ljava/util/List;)V", {list}));
        });
    builder.VirtualMethod(
        "queryIntentReceivers", "(Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[3].AsInt() != 0)
                UnsupportedLocalService(call.vm, "receiver query requires current user");
            const auto intent = dx::IntrinsicCall(call).NonNullRef(0, "intent");
            const auto target = ReadIntentTarget(call.vm, intent);
            const auto package =
                target.component.IsValid()
                    ? CallAndroidMethod(call.vm, target.component, "getPackageName", "()Ljava/lang/String;").ref
                    : CallAndroidMethod(call.vm, target.intent, "getPackage", "()Ljava/lang/String;").ref;
            if (package.IsValid()) {
                const auto name = call.vm.StringUtf8(package);
                if (name != context->package_name && !FindGooglePlaySystemPackage(context, name))
                    return MakeComponentQueryList(call, dx::VmObjectRef{});
            }
            if (call.arguments[1].ref.IsValid())
                UnsupportedLocalService(call.vm, "receiver query requires no resolved type");
            const auto raw_flags = call.arguments[2].AsInt();
            if (target.component.IsValid())
                return MakeComponentQueryList(
                    call, QueryExplicitComponent(call, context, target.component, raw_flags, QueryReceiverInfo));
            // No modeled system package declares receivers.
            if (package.IsValid() && call.vm.StringUtf8(package) != context->package_name)
                return MakeComponentQueryList(call, dx::VmObjectRef{});
            const auto flags = PackageQueryFlags(call, context, raw_flags, kIntentFlags, "queryIntentReceivers",
                                                 "dexvm.receiver_query");
            return dx::VmValue::Ref(QueryBroadcastReceivers(call, context, intent, flags));
        });
    builder.VirtualMethod(
        "resolveContentProvider", "(Ljava/lang/String;II)Landroid/content/pm/ProviderInfo;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[2].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "provider query outside the current user"};
            const auto authority = PackageRequiredString(call, 0U, "authority");
            const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kProviderFlags,
                                                 "resolveContentProvider", "dexvm.provider_info");
            for (const auto& provider : context->provider_components) {
                if (!HasProviderAuthority(provider.authority, authority)) continue;
                if (!IsPackageComponentEnabled(context, provider.name, provider.enabled, flags)) continue;
                const auto application = MakePackageApplicationInfo(call, context, flags);
                const auto root = call.vm.ProtectReferences(std::array{application});
                return dx::VmValue::Ref(MakeProviderInfo(call, context, provider, application, flags));
            }
            return dx::VmValue::Ref(dx::VmObjectRef{});
        });
    const auto query_service = [context](dx::IntrinsicContext& call, std::string_view method) -> dx::VmValue {
        const auto intent = dx::IntrinsicCall(call).NonNullRef(0, "intent");
        const auto raw_flags = call.arguments[2].AsInt();
        if (call.arguments[3].AsInt() != 0)
            UnsupportedLocalService(call.vm, "local service query requires current user");
        if (const auto* service = MatchGooglePlayService(call.vm, intent); service && context->google_play) {
            const auto component =
                CallAndroidMethod(call.vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
            // These service filters do not declare CATEGORY_DEFAULT.
            if (!component.IsValid() && (raw_flags & kMatchDefaultOnly))
                return MakeComponentQueryList(call, dx::VmObjectRef{});
            return MakeComponentQueryList(
                call, MakeGooglePlayResolveInfo(call, context, service->name, false, service->package));
        }
        return QueryInstalledIntentComponents(
            call, context, context->service_components, context->service_inventory_known, QueryServiceInfo,
            "serviceInfo", "Landroid/content/pm/ServiceInfo;", kIntentFlags, method, "dexvm.service_resolution",
            [&](const auto& service, dx::VmObjectRef app, std::int32_t flags) {
                return MakeServiceInfo(call, context, service, (flags & kGetMetaData) != 0, app);
            });
    };
    builder.VirtualMethod(
        "queryIntentServices", "(Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
        [query_service](dx::IntrinsicContext& call) { return query_service(call, "queryIntentServices"); });
    builder.VirtualMethod(
        "resolveService", "(Landroid/content/Intent;Ljava/lang/String;II)Landroid/content/pm/ResolveInfo;",
        [query_service](dx::IntrinsicContext& call) {
            const auto list = query_service(call, "resolveService").ref;
            const auto root = call.vm.ProtectReferences(std::array{list});
            if (!CallAndroidMethod(call.vm, list, "size", "()I").AsInt()) return dx::VmValue::Ref(dx::VmObjectRef{});
            return CallAndroidMethod(call.vm, list, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(0)});
        });
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{"installPackage",
                      "(Landroid/net/Uri;Landroid/content/pm/IPackageInstallObserver;ILjava/lang/String;)V"},
            std::pair{
                "installPackageWithVerification",
                "(Landroid/net/Uri;Landroid/content/pm/IPackageInstallObserver;ILjava/lang/String;Landroid/net/Uri;Landroid/content/pm/ManifestDigest;Landroid/content/pm/ContainerEncryptionParams;)V"},
            std::pair{
                "installPackageWithVerificationAndEncryption",
                "(Landroid/net/Uri;Landroid/content/pm/IPackageInstallObserver;ILjava/lang/String;Landroid/content/pm/VerificationParams;Landroid/content/pm/ContainerEncryptionParams;)V"},
            std::pair{"installExistingPackageAsUser", "(Ljava/lang/String;I)I"},
            std::pair{"finishPackageInstall", "(I)V"},
        }) {
        DenyServiceMethod(builder, name, descriptor, "INSTALL_PACKAGES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"deletePackageAsUser", "(Ljava/lang/String;Landroid/content/pm/IPackageDeleteObserver;II)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "DELETE_PACKAGES");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"movePackage", "(Ljava/lang/String;Landroid/content/pm/IPackageMoveObserver;I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MOVE_PACKAGE");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setApplicationBlockedSettingAsUser", "(Ljava/lang/String;ZI)Z"},
             std::pair{"getApplicationBlockedSettingAsUser", "(Ljava/lang/String;I)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "MANAGE_USERS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"setInstallLocation", "(I)Z"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "WRITE_SECURE_SETTINGS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"extendVerificationTimeout", "(IIJ)V"},
             std::pair{"verifyPendingInstall", "(II)V"},
             std::pair{"getVerifierDeviceIdentity", "()Landroid/content/pm/VerifierDeviceIdentity;"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "PACKAGE_VERIFICATION_AGENT");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"deleteApplicationCacheFiles", "(Ljava/lang/String;Landroid/content/pm/IPackageDataObserver;)V"},
             std::pair{"freeStorage", "(JLandroid/content/IntentSender;)V"},
             std::pair{"freeStorageAndNotify", "(JLandroid/content/pm/IPackageDataObserver;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "CLEAR_APP_CACHE");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"grantPermission", "(Ljava/lang/String;Ljava/lang/String;)V"},
             std::pair{"revokePermission", "(Ljava/lang/String;Ljava/lang/String;)V"},
             std::pair{"setPermissionEnforced", "(Ljava/lang/String;Z)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "GRANT_REVOKE_PERMISSIONS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"resetPreferredActivities", "(I)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "SET_PREFERRED_APPLICATIONS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"enterSafeMode", "()V"},
             std::pair{"performDexOpt", "(Ljava/lang/String;)Z"},
             std::pair{"updateExternalMediaStatus", "(ZZ)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "WRITE_SECURE_SETTINGS");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"addPermission", "(Landroid/content/pm/PermissionInfo;)Z"},
             std::pair{"addPermissionAsync", "(Landroid/content/pm/PermissionInfo;)Z"},
             std::pair{"removePermission", "(Ljava/lang/String;)V"},
         }) {
        DenyServiceMethod(builder, name, descriptor, "ADD_DYNAMIC_PERMISSION");
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"addPackageToPreferred", "(Ljava/lang/String;)V"},
             std::pair{"removePackageFromPreferred", "(Ljava/lang/String;)V"},
             std::pair{"querySyncProviders", "(Ljava/util/List;Ljava/util/List;)V"},
             std::pair{"systemReady", "()V"},
             std::pair{"performBootDexOpt", "()V"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"hasSystemUidErrors", "()Z"},
             std::pair{"isFirstBoot", "()Z"},
             std::pair{"isOnlyCoreApps", "()Z"},
             std::pair{"isSafeMode", "()Z"},
             std::pair{"isStorageLow", "()Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"isPermissionEnforced", "(Ljava/lang/String;)Z"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(1); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getInstallLocation", "()I"},
             std::pair{"getPreferredActivities", "(Ljava/util/List;Ljava/util/List;Ljava/lang/String;)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getUidForSharedUser", "(Ljava/lang/String;)I"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext&) { return dx::VmValue::Int(-1); });
    }
    builder.VirtualMethod(
        "getInstrumentationInfo", "(Landroid/content/ComponentName;I)Landroid/content/pm/InstrumentationInfo;",
        [context](dx::IntrinsicContext& call) {
            const auto component = dx::IntrinsicCall(call).NonNullRef(0, "component");
            const auto package = CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref;
            if (call.vm.StringUtf8(package) != context->package_name) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto name =
                call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref);
            const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kGetMetaData,
                                                 "getInstrumentationInfo", "dexvm.package_info_activities");
            for (const auto& info : context->instrumentation | std::views::reverse)
                if (info.name == name)
                    return dx::VmValue::Ref(MakeInstrumentationInfo(call, context, info, (flags & kGetMetaData) != 0));
            return dx::VmValue::Ref(dx::VmObjectRef{});
        });
    builder.VirtualMethod(
        "queryInstrumentation", "(Ljava/lang/String;I)Ljava/util/List;", [context](dx::IntrinsicContext& call) {
            const auto target = call.arguments[0].ref;
            const auto package = target.IsValid() ? std::optional{call.vm.StringUtf8(target)} : std::nullopt;
            const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kGetMetaData,
                                                 "queryInstrumentation", "dexvm.package_info_activities");
            const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
            const auto root = call.vm.ProtectReferences(std::array{list});
            std::set<std::string_view> names;
            for (const auto& info : context->instrumentation | std::views::reverse) {
                if (!names.insert(info.name).second || (package && info.target_package != *package)) continue;
                const auto value = MakeInstrumentationInfo(call, context, info, (flags & kGetMetaData) != 0);
                static_cast<void>(
                    CallAndroidMethod(call.vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(value)}));
            }
            return dx::VmValue::Ref(list);
        });
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getHomeActivities", "(Ljava/util/List;)Landroid/content/ComponentName;"},
             std::pair{"getLastChosenActivity",
                       "(Landroid/content/Intent;Ljava/lang/String;I)Landroid/content/pm/ResolveInfo;"},
             std::pair{"getPermissionGroupInfo", "(Ljava/lang/String;I)Landroid/content/pm/PermissionGroupInfo;"},
             std::pair{"nextPackageToClean",
                       "(Landroid/content/pm/PackageCleanItem;)Landroid/content/pm/PackageCleanItem;"},
         }) {
        builder.VirtualMethod(name, descriptor,
                              [](dx::IntrinsicContext&) { return dx::VmValue::Ref(dx::VmObjectRef{}); });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getAllPermissionGroups", "(I)Ljava/util/List;"},
             std::pair{"getPersistentApplications", "(I)Ljava/util/List;"},
             std::pair{"getPreferredPackages", "(I)Ljava/util/List;"},
         }) {
        builder.VirtualMethod(name, descriptor, [](dx::IntrinsicContext& call) {
            return dx::VmValue::Ref(NewPlatformObject(call.vm, "Ljava/util/ArrayList;", "()V", {}));
        });
    }
    for (const auto& [name, descriptor] : std::array{
             std::pair{"getSystemSharedLibraryNames", "()[Ljava/lang/String;"},
         }) {
        const auto element = std::string_view(descriptor).substr(std::string_view(descriptor).find(')') + 1);
        builder.VirtualMethod(name, descriptor, [element](dx::IntrinsicContext& call) {
            return dx::VmValue::Ref(NewServiceArray(call.vm, element.data()));
        });
    }

    const auto is_own_uid = [context](int uid) { return static_cast<std::uint32_t>(uid) == context->application_uid; };
    const auto is_own_package = [context](dx::IntrinsicContext& call, std::size_t index) {
        const auto name = call.arguments[index].ref;
        return name.IsValid() && call.vm.StringUtf8(name) == context->package_name;
    };
    const auto disabled_system_package = [context](dx::IntrinsicContext& call) -> const GooglePlaySystemPackage* {
        const auto name = call.arguments[0].ref;
        if (!name.IsValid()) return nullptr;
        const auto package = call.vm.StringUtf8(name);
        return package == context->package_name ? nullptr : FindGooglePlaySystemPackage(context, package);
    };
    for (const auto* name : {"canonicalToCurrentPackageNames", "currentToCanonicalPackageNames"}) {
        builder.VirtualMethod(name, "([Ljava/lang/String;)[Ljava/lang/String;", [](dx::IntrinsicContext& call) {
            const auto input = dx::IntrinsicCall(call).NonNullRef(0, "names");
            const auto size = call.vm.Model().ArrayLength(input);
            const auto result = NewServiceArray(call.vm, "[Ljava/lang/String;", size);
            for (JniSize i = 0; i < size; ++i)
                call.vm.Model().SetObjectElement(result, i, call.vm.Model().GetObjectElement(input, i));
            return dx::VmValue::Ref(result);
        });
    }
    builder.VirtualMethod("checkSignatures", "(Ljava/lang/String;Ljava/lang/String;)I",
                          [is_own_package](dx::IntrinsicContext& call) {
                              return dx::VmValue::Int(is_own_package(call, 0) && is_own_package(call, 1) ? 0 : -4);
                          });
    builder.VirtualMethod("checkUidSignatures", "(II)I", [is_own_uid](dx::IntrinsicContext& call) {
        return dx::VmValue::Int(is_own_uid(call.arguments[0].AsInt()) && is_own_uid(call.arguments[1].AsInt()) ? 0
                                                                                                               : -4);
    });
    builder.VirtualMethod(
        "checkUidPermission", "(Ljava/lang/String;I)I", [context, is_own_uid](dx::IntrinsicContext& call) {
            return dx::VmValue::Int(is_own_uid(call.arguments[1].AsInt()) && call.arguments[0].ref.IsValid() &&
                                            HoldsPermission(context, call.vm.StringUtf8(call.arguments[0].ref))
                                        ? 0
                                        : -1);
        });
    builder.VirtualMethod("getNameForUid", "(I)Ljava/lang/String;", [context, is_own_uid](dx::IntrinsicContext& call) {
        return is_own_uid(call.arguments[0].AsInt()) ? MakeString(call, context->package_name)
                                                     : dx::VmValue::Ref(dx::VmObjectRef{});
    });
    builder.VirtualMethod("getPackageUid", "(Ljava/lang/String;I)I",
                          [context, is_own_package, disabled_system_package](dx::IntrinsicContext& call) {
                              if (const auto* package = disabled_system_package(call)) {
                                  RequireGooglePlaySystemPackageUser(call);
                                  return dx::VmValue::Int(package->uid);
                              }
                              return dx::VmValue::Int(call.arguments[1].AsInt() == 0 && is_own_package(call, 0)
                                                          ? static_cast<int>(context->application_uid)
                                                          : -1);
                          });
    builder.VirtualMethod("getFlagsForUid", "(I)I", [context, is_own_uid](dx::IntrinsicContext& call) {
        if (!is_own_uid(call.arguments[0].AsInt())) return dx::VmValue::Int(0);
        const auto info = MakeApplicationInfo(call, context, false);
        const auto field = call.vm.Linker().FindFieldRecursive(call.vm.Model().ObjectClass(info), "flags", "I");
        return dx::VmValue::Int(
            static_cast<int>(call.vm.Model().InstanceSlots(info)[call.vm.Linker().Field(*field).slot].bits));
    });
    builder.VirtualMethod("getPackageGids", "(Ljava/lang/String;)[I",
                          [context, is_own_package](dx::IntrinsicContext& call) {
                              if (!is_own_package(call, 0)) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return dx::VmValue::Ref(MakePackageGids(call, context));
                          });
    builder.VirtualMethod("isPackageAvailable", "(Ljava/lang/String;I)Z",
                          [is_own_package, disabled_system_package](dx::IntrinsicContext& call) {
                              if (disabled_system_package(call)) {
                                  RequireGooglePlaySystemPackageUser(call);
                                  return dx::VmValue::Int(1);
                              }
                              return dx::VmValue::Int(call.arguments[1].AsInt() == 0 && is_own_package(call, 0));
                          });
    builder.VirtualMethod("isProtectedBroadcast", "(Ljava/lang/String;)Z", [](dx::IntrinsicContext& call) {
        if (!call.arguments[0].ref.IsValid()) return dx::VmValue::Int(0);
        const auto action = call.vm.StringUtf8(call.arguments[0].ref);
        return dx::VmValue::Int(action == "android.intent.action.BATTERY_CHANGED" ||
                                action == "android.net.conn.CONNECTIVITY_CHANGE");
    });
    builder.VirtualMethod(
        "getSystemAvailableFeatures", "()[Landroid/content/pm/FeatureInfo;", [context](dx::IntrinsicContext& call) {
            constexpr auto type = "Landroid/content/pm/FeatureInfo;";
            auto& vm = call.vm;
            const auto names = AvailableSystemFeatures(context);
            const auto array =
                NewServiceArray(vm, "[Landroid/content/pm/FeatureInfo;", static_cast<JniSize>(names.size() + 1));
            const auto root = vm.ProtectReferences(std::array{array});
            JniSize index = 0;
            for (const auto& name : names) {
                const auto info = NewPackageQueryObject(call, type);
                const auto retained = vm.ProtectReferences(std::array{info});
                SetPackageInfoRef(call, info, "name", "Ljava/lang/String;", vm.NewStringUtf8(name));
                vm.Model().SetObjectElement(array, index++, info);
            }
            const auto gl = NewPackageQueryObject(call, type);
            SetPackageInfoInt(call, gl, "reqGlEsVersion", kManagedGlesVersion);
            vm.Model().SetObjectElement(array, index, gl);
            return dx::VmValue::Ref(array);
        });
    builder.VirtualMethod("getProviderInfo", "(Landroid/content/ComponentName;II)Landroid/content/pm/ProviderInfo;",
                          [context](dx::IntrinsicContext& call) {
                              if (call.arguments[2].AsInt() != 0) return dx::VmValue::Ref(dx::VmObjectRef{});
                              return QueryProviderInfo(call, context,
                                                       dx::IntrinsicCall(call).NonNullRef(0, "component"),
                                                       call.arguments[1].AsInt());
                          });
    builder.VirtualMethod(
        "queryIntentContentProviders", "(Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[3].AsInt() != 0) return MakeComponentQueryList(call, dx::VmObjectRef{});
            return QueryInstalledIntentComponents(
                call, context, context->provider_components, true, QueryProviderInfo, "providerInfo",
                "Landroid/content/pm/ProviderInfo;", kProviderIntentFlags, "queryIntentContentProviders",
                "dexvm.provider_info", [&](const auto& provider, dx::VmObjectRef app, std::int32_t flags) {
                    return MakeProviderInfo(call, context, provider, app, flags);
                });
        });
    builder.VirtualMethod("queryContentProviders", "(Ljava/lang/String;II)Ljava/util/List;",
                          [context, is_own_uid](dx::IntrinsicContext& call) {
                              auto& vm = call.vm;
                              const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
                              const auto root = vm.ProtectReferences(std::array{list});
                              const auto process = call.arguments[0].ref;
                              if (process.IsValid() && !is_own_uid(call.arguments[1].AsInt()))
                                  return dx::VmValue::Ref(list);
                              const auto process_name = process.IsValid() ? vm.StringUtf8(process) : std::string{};
                              const auto flags =
                                  PackageQueryFlags(call, context, call.arguments[2].AsInt(), kProviderFlags,
                                                    "queryContentProviders", "dexvm.provider_info");
                              for (const auto& provider : context->provider_components) {
                                  if (process.IsValid() && provider.process_name != process_name) continue;
                                  if (!IsPackageComponentEnabled(context, provider.name, provider.enabled, flags))
                                      continue;
                                  const auto app = MakePackageApplicationInfo(call, context, flags);
                                  const auto app_root = vm.ProtectReferences(std::array{app});
                                  const auto info = MakeProviderInfo(call, context, provider, app, flags);
                                  static_cast<void>(CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z",
                                                                      {dx::VmValue::Ref(info)}));
                              }
                              return dx::VmValue::Ref(list);
                          });
    builder.VirtualMethod(
        "queryPermissionsByGroup", "(Ljava/lang/String;I)Ljava/util/List;", [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            const auto group = call.arguments[0].ref;
            const auto name = group.IsValid() ? std::optional{vm.StringUtf8(group)} : std::nullopt;
            const auto list = NewPackageQueryObject(call, "Ljava/util/ArrayList;");
            const auto root = vm.ProtectReferences(std::array{list});
            const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kGetMetaData,
                                                 "queryPermissionsByGroup", "dexvm.permission_info");
            bool found = !name;
            for (const auto& permission : context->defined_permissions) {
                if (!permission.registered || permission.group != name) continue;
                found = true;
                const auto info = MakePermissionInfo(call, context, permission, (flags & kGetMetaData) != 0);
                static_cast<void>(
                    CallAndroidMethod(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(info)}));
            }
            return dx::VmValue::Ref(found ? list : dx::VmObjectRef{});
        });
    builder.VirtualMethod(
        "getPackagesHoldingPermissions", "([Ljava/lang/String;II)Landroid/content/pm/ParceledListSlice;",
        [context](dx::IntrinsicContext& call) {
            auto& vm = call.vm;
            if (call.arguments[2].AsInt() != 0) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto permissions = dx::IntrinsicCall(call).NonNullRef(0, "permissions");
            std::vector<std::string> matching_permissions;
            for (JniSize i = 0; i < vm.Model().ArrayLength(permissions); ++i) {
                const auto permission = vm.Model().GetObjectElement(permissions, i);
                if (!permission.IsValid()) continue;
                auto name = vm.StringUtf8(permission);
                if (HoldsPermission(context, name)) matching_permissions.push_back(std::move(name));
            }
            dx::VmObjectRef info;
            if (!matching_permissions.empty()) {
                const auto flags = PackageQueryFlags(call, context, call.arguments[1].AsInt(), kPackageFlags,
                                                     "getPackagesHoldingPermissions", "dexvm.package_info_activities");
                info = MakePackageInfo(call, context, flags, "getPackagesHoldingPermissions");
                const auto root = vm.ProtectReferences(std::array{info});
                if (!(flags & kGetPermissions))
                    SetPackageInfoRef(call, info, "requestedPermissions", "[Ljava/lang/String;",
                                      MakeStringArray(call, matching_permissions));
            }
            return dx::VmValue::Ref(NewPlatformObject(vm, "Landroid/content/pm/ParceledListSlice;",
                                                      "(Ljava/util/List;)V", {MakeComponentQueryList(call, info)}));
        });
    builder.VirtualMethod("getApplicationEnabledSetting", "(Ljava/lang/String;I)I",
                          [context, is_own_package, disabled_system_package](dx::IntrinsicContext& call) {
                              if (const auto* package = disabled_system_package(call)) {
                                  RequireGooglePlaySystemPackageUser(call);
                                  return dx::VmValue::Int(
                                      package->enabled ? 0 : GooglePlaySystemPackageEnabledSetting(call));
                              }
                              if (call.arguments[1].AsInt() != 0) return dx::VmValue::Int(2);
                              if (!is_own_package(call, 0))
                                  throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown package"};
                              return dx::VmValue::Int(context->device_state.application_enabled_setting);
                          });
    builder.VirtualMethod("setApplicationEnabledSetting", "(Ljava/lang/String;IIILjava/lang/String;)V",
                          [context](dx::IntrinsicContext& call) {
                              if (call.arguments[3].AsInt() != 0) return dx::VmValue::Void();
                              const auto ref = call.arguments[0].ref;
                              const auto package = ref.IsValid() ? call.vm.StringUtf8(ref) : "null";
                              SetEnabledSetting(call, context, package, std::nullopt, call.arguments[1].AsInt(),
                                                call.arguments[2].AsInt(), 0);
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "setComponentEnabledSetting", "(Landroid/content/ComponentName;III)V", [context](dx::IntrinsicContext& call) {
            if (call.arguments[3].AsInt() != 0) return dx::VmValue::Void();
            const auto component = dx::IntrinsicCall(call).NonNullRef(0, "component");
            const auto package =
                call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref);
            const auto name =
                call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref);
            SetEnabledSetting(call, context, package, name, call.arguments[1].AsInt(), call.arguments[2].AsInt(), 0);
            return dx::VmValue::Void();
        });
    builder.VirtualMethod(
        "getComponentEnabledSetting", "(Landroid/content/ComponentName;I)I", [context](dx::IntrinsicContext& call) {
            if (call.arguments[1].AsInt() != 0) return dx::VmValue::Int(2);
            const auto component = dx::IntrinsicCall(call).NonNullRef(0, "component");
            const auto package =
                call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getPackageName", "()Ljava/lang/String;").ref);
            const auto name =
                call.vm.StringUtf8(CallAndroidMethod(call.vm, component, "getClassName", "()Ljava/lang/String;").ref);
            if (!package.empty() && package == context->package_name) {
                const auto& state = context->device_state;
                return dx::VmValue::Int(state.enabled_components.contains(name)    ? 1
                                        : state.disabled_components.contains(name) ? 2
                                                                                   : 0);
            }
            if (FindGooglePlaySystemPackage(context, package)) return dx::VmValue::Int(0);
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "Unknown component"};
        });
    builder.VirtualMethod(
        "addPreferredActivity",
        "(Landroid/content/IntentFilter;I[Landroid/content/ComponentName;Landroid/content/ComponentName;I)V",
        [context](dx::IntrinsicContext& call) {
            if (call.arguments[4].AsInt() != 0)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "Cross-user preferred activity"};
            const auto filter = dx::IntrinsicCall(call).NonNullRef(0, "filter");
            if (CallAndroidMethod(call.vm, filter, "countActions", "()I").AsInt() == 0 ||
                !CheckPreferredPermission(context))
                return dx::VmValue::Void();
            UnsupportedPackageQuery(call, "android.content.pm.IPackageManager.addPreferredActivity",
                                    "preferred activity storage is unavailable");
            return dx::VmValue::Void();
        });
    builder.VirtualMethod(
        "replacePreferredActivity",
        "(Landroid/content/IntentFilter;I[Landroid/content/ComponentName;Landroid/content/ComponentName;)V",
        [context](dx::IntrinsicContext& call) {
            const auto filter = dx::IntrinsicCall(call).NonNullRef(0, "filter");
            const auto count = [&](const char* method) {
                return CallAndroidMethod(call.vm, filter, method, "()I").AsInt();
            };
            if (count("countActions") != 1)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                      "replacePreferredActivity expects filter to have only 1 action."};
            if (count("countDataAuthorities") != 0 || count("countDataPaths") != 0 || count("countDataTypes") != 0 ||
                count("countDataSchemes") > 1)
                throw dx::VmJavaThrow{
                    "Ljava/lang/IllegalArgumentException;",
                    "replacePreferredActivity expects filter to have no data authorities, paths, or types; and at most one scheme."};
            if (!CheckPreferredPermission(context)) return dx::VmValue::Void();
            UnsupportedPackageQuery(call, "android.content.pm.IPackageManager.replacePreferredActivity",
                                    "preferred activity storage is unavailable");
            return dx::VmValue::Void();
        });
    builder.VirtualMethod("clearPackagePreferredActivities", "(Ljava/lang/String;)V",
                          [context](dx::IntrinsicContext& call) {
                              const auto package = call.arguments[0].ref;
                              if (!package.IsValid() || call.vm.StringUtf8(package) != context->package_name)
                                  static_cast<void>(CheckPreferredPermission(context));
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod("setInstallerPackageName", "(Ljava/lang/String;Ljava/lang/String;)V",
                          [context](dx::IntrinsicContext& call) {
                              SetInstallerPackageName(call, context);
                              return dx::VmValue::Void();
                          });
    DenyServiceMethod(builder, "clearApplicationUserData",
                      "(Ljava/lang/String;Landroid/content/pm/IPackageDataObserver;I)V", "CLEAR_APP_USER_DATA");
    builder.VirtualMethod("getPackageSizeInfo", "(Ljava/lang/String;ILandroid/content/pm/IPackageStatsObserver;)V",
                          [context](dx::IntrinsicContext& call) -> dx::VmValue {
                              RequireServicePermission(context, "GET_PACKAGE_SIZE");
                              UnsupportedPackageQuery(call, "android.content.pm.IPackageManager.getPackageSizeInfo",
                                                      "package size statistics are unavailable");
                              return dx::VmValue::Void();
                          });
    builder.VirtualMethod(
        "queryIntentActivityOptions",
        "(Landroid/content/ComponentName;[Landroid/content/Intent;[Ljava/lang/String;Landroid/content/Intent;Ljava/lang/String;II)Ljava/util/List;",
        [](dx::IntrinsicContext& call) { return QueryIntentActivityOptions(call); });
    for (
        const auto& [name, descriptor] : std::array{
            std::pair{
                "setLastChosenActivity",
                "(Landroid/content/Intent;Ljava/lang/String;ILandroid/content/IntentFilter;ILandroid/content/ComponentName;)V"},
            std::pair{"setPackageStoppedState", "(Ljava/lang/String;ZI)V"},
        }) {
        RejectUnsupportedServiceMethod(builder, "android.content.pm.IPackageManager", name, descriptor);
    }
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics
