#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ogplay/loader/apk.h"

namespace ogplay::loader {

using AndroidManifestLabel = std::variant<std::uint32_t, std::string>;

struct AndroidManifestMetaDataValueReference final {
    std::uint32_t resource_id{};
};

struct AndroidManifestMetaDataResourceReference final {
    std::uint32_t resource_id{};
};

struct AndroidManifestMetaDataNullString final {};

using AndroidManifestMetaDataValue =
    std::variant<std::int32_t, bool, float, std::string, AndroidManifestMetaDataValueReference,
                 AndroidManifestMetaDataResourceReference, AndroidManifestMetaDataNullString>;

struct AndroidManifestMetaData final {
    std::string name;
    AndroidManifestMetaDataValue value;
};

struct AndroidManifestPermissionDefinition final {
    std::string name;
    std::string package_name;
    std::uint32_t protection_level{};
    std::optional<std::string> group;
    std::uint32_t flags{};
    std::uint32_t description_res{};
    std::optional<std::string> nonlocalized_description;
    std::vector<AndroidManifestMetaData> meta_data;
    // Current-package API19 registration: first definition with a known group.
    bool registered{true};
};

enum class AndroidManifestComponentKind : std::uint8_t {
    activity,
    activity_alias,
};

struct AndroidManifestIntentFilter final {
    std::vector<std::string> actions;
    std::vector<std::string> categories;
    bool has_data{};
    std::int32_t priority{};
    std::optional<AndroidManifestLabel> label{};
    std::uint32_t icon{};

    struct Data final {
        std::optional<std::string> mime_type, scheme, host, port;
        std::optional<std::string> path, path_prefix, path_pattern;
        std::optional<std::string> ssp, ssp_prefix, ssp_pattern;
    };

    std::vector<Data> data{};
};

struct AndroidManifestServiceComponent final {
    std::string name;
    bool enabled{true};
    std::vector<AndroidManifestIntentFilter> intent_filters;
    std::optional<bool> exported;
    std::string process_name;
    std::optional<std::string> permission;
    std::vector<AndroidManifestMetaData> meta_data;
    std::uint32_t flags{};
};

[[nodiscard]] inline bool AndroidManifestServiceExported(const AndroidManifestServiceComponent& component) {
    return component.exported.value_or(!component.intent_filters.empty());
}

struct AndroidManifestReceiverComponent final {
    std::string name;
    bool enabled{true};
    std::optional<bool> exported;
    std::vector<AndroidManifestIntentFilter> intent_filters;
    std::string process_name;
    std::optional<std::string> permission;
    std::vector<AndroidManifestMetaData> meta_data;
};

[[nodiscard]] inline bool AndroidManifestReceiverExported(const AndroidManifestReceiverComponent& component) {
    return component.exported.value_or(!component.intent_filters.empty());
}

struct AndroidManifestUriPermissionPattern final {
    std::string path;
    std::int32_t type{};  // PatternMatcher literal, prefix, or simple glob.
};

struct AndroidManifestProviderComponent final {
    std::string name;
    std::string authority;
    bool enabled{true};
    std::optional<bool> exported;
    std::string process_name;
    std::optional<std::string> read_permission;
    std::optional<std::string> write_permission;
    std::vector<AndroidManifestMetaData> meta_data;
    std::int32_t init_order{};
    bool grant_uri_permissions{};
    std::vector<AndroidManifestUriPermissionPattern> uri_permission_patterns;
    std::vector<AndroidManifestIntentFilter> intent_filters;
};

struct AndroidManifestInstrumentation final {
    std::string name;
    std::string target_package;
    bool handle_profiling{};
    bool functional_test{};
    std::optional<AndroidManifestLabel> label;
    std::uint32_t icon{};
    std::uint32_t logo{};
    std::vector<AndroidManifestMetaData> meta_data;
};

struct AndroidManifestConfiguration final {
    std::int32_t touchscreen{}, keyboard{}, navigation{}, input_features{}, gl_es_version{};
};

struct AndroidManifestFeature final {
    std::optional<std::string> name;
    std::int32_t gl_es_version{};
    bool required{true};
};

struct AndroidManifestActivityComponent final {
    AndroidManifestComponentKind kind{AndroidManifestComponentKind::activity};
    std::string name;
    std::optional<std::string> target_activity;
    bool enabled{true};
    std::vector<AndroidManifestIntentFilter> intent_filters;
    // Aliases snapshot the first preceding target's supported configuration.
    std::optional<std::uint32_t> theme;
    // Absent means API 19 default: exported iff the component has intent-filters.
    std::optional<bool> exported;
    std::vector<AndroidManifestMetaData> meta_data{};
    std::uint32_t launch_mode{};
    // Absent in synthetic inventories means the package default; binary
    // Manifest parsing snapshots application inheritance (including empty).
    std::optional<std::string> task_affinity;
    // API19 ActivityInfo orientation; aliases inherit their preceding target.
    std::int32_t screen_orientation{-1};
    std::uint32_t config_changes{};
    // Binary parsing resolves the application default and Activity override;
    // aliases inherit the preceding target. Synthetic inventories default false.
    bool hardware_accelerated{false};
    std::uint32_t label_res{};
    std::optional<std::string> non_localized_label{};
};

[[nodiscard]] inline bool AndroidManifestActivityExported(const AndroidManifestActivityComponent& component) {
    return component.exported.value_or(!component.intent_filters.empty());
}

struct AndroidManifestLauncherComponent final {
    std::string component_name;
    std::string activity_class;
    bool via_alias{};
};

enum class AndroidManifestStartupErrorReason : std::uint8_t {
    invalid_class_name,
    missing_component_name,
    invalid_enabled,
    missing_alias_target,
    alias_target_not_found,
    duplicate_component,
    no_launcher,
};

class AndroidManifestStartupError final : public std::runtime_error {
public:
    AndroidManifestStartupError(AndroidManifestStartupErrorReason reason, std::string message);
    [[nodiscard]] AndroidManifestStartupErrorReason Reason() const noexcept;

private:
    AndroidManifestStartupErrorReason reason_;
};

// Resolved typed resource value; references may be returned for bounded chaining.
struct AndroidManifestResourceValue final {
    std::uint8_t type{};
    std::uint32_t data{};
    std::optional<std::string> string;
};

using AndroidManifestResourceResolver = std::function<std::optional<AndroidManifestResourceValue>(std::uint32_t)>;

struct AndroidManifestFacts final {
    std::string package;
    std::uint32_t version_code{};
    std::optional<std::string> version_name;
    std::optional<std::uint32_t> min_sdk;
    std::optional<std::uint32_t> target_sdk;
    std::optional<std::uint32_t> application_icon;
    std::optional<std::uint32_t> application_theme;
    std::optional<AndroidManifestLabel> application_label;
    // Compatibility projection of the resolved launch target class. New
    // startup code should use ResolveLauncherComponent to retain alias identity.
    std::optional<std::string> launcher_activity;
    // Normalized process Application class. The framework default is published
    // explicitly so startup callers do not need to reconstruct Manifest rules.
    std::string application_class{"android.app.Application"};
    std::string application_process_name;
    std::optional<std::string> application_permission;
    // Activity and activity-alias declarations in Manifest document order.
    std::vector<AndroidManifestActivityComponent> activity_components;
    std::vector<AndroidManifestMetaData> application_meta_data;
    std::vector<std::string> requested_permissions;
    std::vector<AndroidManifestPermissionDefinition> defined_permissions;
    bool application_enabled{true};
    bool application_large_heap{false};
    std::vector<AndroidManifestServiceComponent> service_components;
    std::vector<AndroidManifestReceiverComponent> receiver_components;
    std::vector<AndroidManifestProviderComponent> provider_components;
    std::vector<AndroidManifestInstrumentation> instrumentation;
    std::vector<AndroidManifestConfiguration> configurations;
    std::vector<AndroidManifestFeature> required_features;
    std::vector<std::string> required_libraries, optional_libraries;
    // Top-level supports-gl-texture android:name, in first-declaration order.
    std::vector<std::string> supported_gl_textures;
    std::vector<std::string> diagnostics;
};

[[nodiscard]] std::string NormalizeAndroidManifestClassName(std::string_view package, std::string_view class_name);
// API 19's component-name registry keeps the last declaration; the declaration
// list and its independent intent-filters remain in document order.
[[nodiscard]] const AndroidManifestActivityComponent*
FindAndroidManifestActivityComponent(std::span<const AndroidManifestActivityComponent> components,
                                     std::string_view name);
[[nodiscard]] AndroidManifestLauncherComponent ResolveLauncherComponent(const AndroidManifestFacts& facts);

[[nodiscard]] AndroidManifestFacts ParseAndroidBinaryManifest(std::span<const std::byte> bytes,
                                                              const AndroidManifestResourceResolver& resources = {});
[[nodiscard]] AndroidManifestFacts ReadAndroidManifest(std::span<const std::byte> apk_bytes, const ApkArchive& archive,
                                                       const AndroidManifestResourceResolver& external_resources = {});

}  // namespace ogplay::loader
