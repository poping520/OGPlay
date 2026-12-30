#pragma once

#include "shared.h"
#include <vector>
#include <span>

namespace ogplay::runtime::android_intrinsics {

[[nodiscard]] bool IsPackageApplicationEnabled(const Context&, std::int32_t flags = 0);
[[nodiscard]] bool IsPackageComponentEnabled(const Context&, std::string_view name, bool manifest_enabled,
                                             std::int32_t flags = 0);
[[noreturn]] void StopLocalApplication(dx::Interpreter&, const Context&);

// PMS projections shared with the in-process AMS.
[[nodiscard]] const dx::LinkedField& PackageInfoField(dx::IntrinsicContext& call, const dx::VmObjectRef object,
                                                      const std::string_view name, const std::string_view descriptor);
void SetPackageInfoInt(dx::IntrinsicContext& call, const dx::VmObjectRef object, const std::string_view name,
                       const std::int32_t value);
void SetPackageInfoBoolean(dx::IntrinsicContext& call, const dx::VmObjectRef object, const std::string_view name,
                           const bool value);
void SetPackageInfoRef(dx::IntrinsicContext& call, const dx::VmObjectRef object, const std::string_view name,
                       const std::string_view descriptor, const dx::VmObjectRef value);
[[nodiscard]] dx::VmObjectRef PackageInfoString(dx::IntrinsicContext& call, const std::string& value);
[[nodiscard]] std::string PackageRequiredString(dx::IntrinsicContext& call, const std::size_t argument,
                                                const std::string_view name);
[[nodiscard]] dx::VmObjectRef MakeReceiverInfo(dx::IntrinsicContext& call, const Context& context,
                                               const loader::AndroidManifestReceiverComponent& receiver,
                                               const bool include_meta_data, const dx::VmObjectRef application_info);
[[nodiscard]] dx::VmObjectRef NewPackageQueryObject(dx::IntrinsicContext& call, const char* descriptor);
[[nodiscard]] dx::VmObjectRef MakeServiceInfo(dx::IntrinsicContext& call, const Context& context,
                                              const loader::AndroidManifestServiceComponent& service,
                                              const bool include_meta_data, const dx::VmObjectRef application_info);
dx::VmObjectRef MaterializeIntentFilter(dx::Interpreter& vm, const loader::AndroidManifestIntentFilter& filter);
dx::VmObjectRef MakeProviderInfo(dx::IntrinsicContext& call, const Context& context,
                                 const loader::AndroidManifestProviderComponent& provider,
                                 dx::VmObjectRef application_info, std::int32_t flags);
[[noreturn]] void UnsupportedLocalService(dx::Interpreter& vm, const char* reason);

// Host-owned matches reference immutable Manifest facts; matching invokes ROM IntentFilter.match.
struct IntentComponentMatch final {
    std::size_t component_index;
    const loader::AndroidManifestIntentFilter* filter;
    int score;
    bool is_default;
};

[[nodiscard]] std::vector<IntentComponentMatch> MatchInstalledActivities(dx::Interpreter& vm, const Context& context,
                                                                         dx::VmObjectRef intent,
                                                                         dx::VmObjectRef resolved_type);
[[nodiscard]] std::vector<IntentComponentMatch> MatchInstalledServices(dx::IntrinsicContext&, const Context&,
                                                                       dx::VmObjectRef intent,
                                                                       dx::VmObjectRef resolved_type,
                                                                       std::int32_t flags, std::string_view method);
[[noreturn]] void UnsupportedPending(dx::IntrinsicContext& call, const char* message);
void RemoveAlarm(DexVmAndroidContext& context, dx::VmObjectRef token);
int SendPendingIntent(dx::Interpreter& vm, const Context& context, dx::VmObjectRef token, int code,
                      dx::VmObjectRef fill, dx::VmObjectRef resolved_type, dx::VmObjectRef finished,
                      dx::VmObjectRef permission);
[[nodiscard]] dx::VmValue GetPendingIntent(dx::IntrinsicContext& call, const Context& context);

Decl Declare_org_ogplay_webview_HostWebEngine_Natives(const Context&);
Decl Declare_android_animation_PropertyValuesHolder_Natives(const Context&);
Decl Declare_android_view_DisplayEventReceiver_Natives(const Context&);
Decl Declare_android_view_HardwareRenderer_Natives();
Decl Declare_local_DisplayService_Class(const Context&);
Decl Declare_dalvik_system_DexFile_Natives(const Context&);
void AddLocalActivityBindingMethods(dx::IntrinsicClassBuilder&, const Context&);
void PumpDueAlarms(dx::Interpreter&, const Context&);
void PumpSerialBroadcastTimeout(dx::Interpreter&, const Context&);
void AddLocalIntentSenderMethods(dx::IntrinsicClassBuilder&, const Context&);
void AddLocalProviderMethods(dx::IntrinsicClassBuilder&, const Context&);
dx::VmObjectRef ApplicationProviders(dx::IntrinsicContext&, const Context&, dx::VmObjectRef application_info);
Decl Declare_com_google_android_gles_jni_EGLImpl_Natives(const Context&);
void PumpAndroidHostRequests(dx::Interpreter&, const Context&);
void PumpRomToastQueue(dx::Interpreter&, const Context&);
Decl Declare_local_AccessibilityService_Class(const Context&);
Decl Declare_local_TextServices_Class();
Decl Declare_android_emoji_EmojiFactory_Natives();
Decl Declare_android_os_Trace_Natives(const Context& context);
Decl Declare_android_content_res_XmlBlock_Natives(const Context& context);
Decl Declare_android_content_res_StringBlock_Natives(const Context& context);
using DebugMemoryInfoFields = std::vector<dx::IntrinsicFieldHandle>;
[[nodiscard]] Decl Declare_android_os_Debug_MemoryInfo_Fields(const Context&, DebugMemoryInfoFields&);
[[nodiscard]] Decl Declare_android_os_Debug_Natives(const Context&, const DebugMemoryInfoFields&);

[[nodiscard]] Decl Declare_android_app_NativeActivity_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_view_Surface_Natives(const Context& context);
Decl Declare_android_view_InputQueue_Natives(const Context& context);
Decl Declare_local_WindowSession_Class(const Context& context);
Decl Declare_android_view_SurfaceControl_Natives(const Context& context);
Decl Declare_android_view_SurfaceSession_Natives(const Context& context);
void AddRomActivityMethods(dx::IntrinsicClassBuilder& builder, const Context& context);
void SetRomApplicationThread(const Context& context, dx::VmObjectRef thread);
Decl Declare_android_view_InputChannel_Natives(const Context& context);
Decl Declare_android_view_InputEventReceiver_Natives(const Context& context);
Decl Declare_android_view_InputEventSender_Natives(const Context& context);
Decl Declare_local_InputMethodService_Class(const Context& context);
Decl Declare_local_InputMethodSession_Class(const Context& context);
Decl Declare_local_InputService_Class(const Context& context);
Decl Declare_android_view_VelocityTracker_Natives(const Context& context);
dx::VmValue MakeInputDevice(dx::IntrinsicContext& call, const Context& context);
std::optional<DexVmAndroidContext::ActivityCommand>
ResolveAndroidActivity(dx::IntrinsicContext& call, const Context& context, std::int32_t request_code,
                       dx::VmObjectRef resolved_type = dx::VmObjectRef{});
Decl Declare_local_AccountService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_ExternalActivityTimer_Class(const Context& context);
[[nodiscard]] Decl Declare_local_ActivityService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_PackageService_Class(const Context& context);
[[nodiscard]] Decl Declare_org_apache_harmony_dalvik_ddmc_DdmServer_Natives();
[[nodiscard]] Decl Declare_local_BackupService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_AppOpsService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_NotificationService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_WindowService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_IntentSender_Class(const Context& context);
[[nodiscard]] Decl Declare_local_AlarmService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_UserManagerService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_DropBoxService_Class(const Context& context);
Decl Declare_local_ContentService_Class(const Context&);
Decl Declare_local_ClipboardService_Class(const Context&);
Decl Declare_local_UiModeService_Class(const Context&);
Decl Declare_local_ContentChange_Class(const Context&);
Decl Declare_local_PlayLicensingService_Class(const Context&);
Decl Declare_local_PlayLicensingResponse_Class(const Context&);
Decl Declare_local_PlayBillingService_Class(const Context&);
Decl Declare_local_MarketBillingService_Class(const Context&);
Decl Declare_local_AdvertisingIdService_Class(const Context&);
Decl Declare_local_GmsServiceBroker_Class(const Context&);
Decl Declare_local_GmsLocationBroker_Class(const Context&);
Decl Declare_local_GmsLocationService_Class(const Context&);

struct GooglePlaySystemPackage final {
    std::string_view name;
    std::int32_t uid, version_code;
    std::string_view version_name, shared_user_id;
    std::int32_t target_sdk_version;
    std::string_view source_dir;
    bool enabled;
    std::span<const std::uint8_t> signing_certificate{};  // Public DER; empty leaves signatures null.
};

struct GooglePlayService final {
    std::string_view package, name, action, binder_type, descriptor;
};

[[nodiscard]] std::span<const GooglePlaySystemPackage> GooglePlaySystemPackages(const Context&);
[[nodiscard]] const GooglePlaySystemPackage* FindGooglePlaySystemPackage(const Context&, std::string_view);
[[nodiscard]] std::span<const GooglePlayService> GooglePlayServices();
[[nodiscard]] const GooglePlayService* MatchGooglePlayService(dx::Interpreter&, dx::VmObjectRef);
[[nodiscard]] dx::VmObjectRef ConstructGooglePlayBinder(dx::Interpreter&, const GooglePlayService&);
[[nodiscard]] dx::VmObjectRef NewGooglePlayComponentName(dx::Interpreter&, const GooglePlayService&);
inline constexpr auto kGooglePlayServicesPackage = "com.google.android.gms";
inline constexpr auto kPlayStorePackage = "com.android.vending";
inline constexpr auto kPlayStoreActivity = "com.google.android.finsky.activities.LaunchUrlHandlerActivity";
inline constexpr auto kGooglePlayServicesSignInActivity = "com.google.android.gms.common.account.AccountPickerActivity";
inline constexpr auto kPlayStoreBillingActivity = "com.google.android.finsky.billing.iab.InAppBillingActivity";
// Play activity kinds: what the user backs out of at once when the app launches it.
inline constexpr auto kPlayServicesSignIn = "play_services_sign_in";
inline constexpr auto kPlayBillingPurchase = "play_billing_purchase";
inline constexpr auto kPlayMarketPurchase = "play_market_purchase";
inline constexpr auto kPlayLicensePaywall = "play_license_paywall";
[[nodiscard]] bool IsGooglePlayPackage(std::string_view package) noexcept;
// Activity PendingIntent created by the Play Store or GMS `package`. `request_id` is the IAB v2 request
// its cancellation answers.
[[nodiscard]] dx::VmObjectRef NewGooglePlayActivityIntent(dx::Interpreter&, const Context&, std::string_view package,
                                                          std::string_view activity, std::string_view kind,
                                                          std::int64_t request_id = 0);
// The user backs out of a Play activity at once: logs and counts it, broadcasts RESULT_USER_CANCELED for an IAB
// v2 purchase and returns the result data the activity finishes with (an IAB v3 purchase carries
// RESPONSE_CODE 1; others have none).
[[nodiscard]] dx::VmObjectRef CancelGooglePlayActivity(dx::Interpreter&, const Context&,
                                                       const DexVmAndroidContext::PendingIntentRecord&,
                                                       std::int32_t request_code);
// Counts one Play interaction for the end-of-run summary (`google_play.<id>` ledger warning).
void RecordGooglePlay(dx::Interpreter&, std::string_view id);
// A bind or query for a Play Store / GMS service this device does not provide.
void RecordAbsentGooglePlayService(dx::Interpreter&, dx::VmObjectRef intent);
[[nodiscard]] bool IsGooglePlayStoreIntent(dx::Interpreter&, dx::VmObjectRef, bool launch = false);
void NotifyLocalContentChange(dx::Interpreter&, const Context&, dx::VmObjectRef uri, dx::VmObjectRef sender,
                              bool wants_self);
[[nodiscard]] Decl Declare_android_database_CursorWindow_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_database_sqlite_SQLiteConnection_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_database_sqlite_SQLiteConnection_Operation_Overrides(const Context& context);
[[nodiscard]] Decl Declare_android_database_sqlite_SQLiteDebug_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_database_sqlite_SQLiteGlobal_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_content_res_AssetManager_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Bitmap_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_BitmapFactory_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_NinePatch_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_BitmapFactory_Options_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Canvas_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_DrawFilter_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_PaintFlagsDrawFilter_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Matrix_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Paint_Natives(const Context& context);
[[nodiscard]] std::vector<Decl> Declare_android_graphics_StateObjects_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Path_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Color_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_view_GLES20Canvas_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_PathMeasure_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Region_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_RegionIterator_Natives(const Context& context);
void RegisterSkiaStateTables(dx::Interpreter& vm, const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Typeface_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_drawable_Drawable_Shell(const Context& context);
[[nodiscard]] std::vector<Decl> Declare_android_graphics_Effects_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_graphics_Camera_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_LocationService_Class(const Context& context);
[[nodiscard]] Decl Declare_android_media_AudioSystem_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_AudioService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_MediaRouterService_Class(const Context& context);
[[nodiscard]] Decl Declare_android_media_AudioTrack_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_ToneGenerator_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_hardware_Camera_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_AudioRecord_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_CamcorderProfile_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_MediaRecorder_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_MediaPlayer_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_MediaExtractor_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_MediaCodec_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_MediaCodecList_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_media_SoundPool_SoundPoolImpl_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_WifiService_Class(const Context& context);
[[nodiscard]] Decl Declare_android_net_TrafficStats_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_WifiP2pHandler_Class(const Context& context);
[[nodiscard]] Decl Declare_local_WifiP2pService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_ConnectivityService_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLES10_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLES10Ext_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLES11_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLES11Ext_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLES20_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLES30_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLUtils_Class(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_GLU_Class(const Context& context);
[[nodiscard]] Decl Declare_android_os_SystemProperties_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_os_Binder_Natives(const Context& context);
[[nodiscard]] Decl Declare_com_android_internal_os_BinderInternal_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_ServiceManager_Class(const Context& context);
[[nodiscard]] Decl Declare_local_MountService_Class(const Context& context);
[[nodiscard]] Decl Declare_android_os_FileObserver_ObserverThread_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_os_MessageQueue_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_os_SystemClock_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_os_Parcel_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_PowerService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_VibratorService_Class(const Context& context);
[[nodiscard]] Decl Declare_android_os_Process_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_SettingsProvider_Class(const Context& context);
[[nodiscard]] Decl Declare_DownloadsBatchProvider_Class();
[[nodiscard]] Decl Declare_local_DownloadsProvider_Class(const Context& context);
void PumpLocalDownloads(dx::Interpreter& vm, const Context& context);
void StopLocalDownloads(DexVmAndroidContext& context);
[[nodiscard]] Decl Declare_local_SmsService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_PhoneSubscriberService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_TelephonyService_Class(const Context& context);
[[nodiscard]] Decl Declare_local_TelephonyRegistry_Class(const Context& context);
[[nodiscard]] Decl Declare_android_text_AndroidBidi_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_text_format_Time_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_util_Log_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_util_EventLog_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_util_AttributeSet_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_util_FloatMath_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_view_ContextThemeWrapper_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_view_KeyEvent_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_view_KeyCharacterMap_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_view_MotionEvent_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_view_ViewTreeObserver_OnGlobalLayoutListener_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_view_ViewTreeObserver_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_Button_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_FrameLayout_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_ImageButton_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_ImageView_ScaleType_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_LinearLayout_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_ProgressBar_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_widget_RelativeLayout_Shell(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_Matrix_Natives();
[[nodiscard]] Decl Declare_android_opengl_ETC1_Natives();
[[nodiscard]] Decl Declare_android_opengl_Visibility_Natives();
[[nodiscard]] Decl Declare_android_opengl_EGL14_Natives(const Context& context);
[[nodiscard]] Decl Declare_android_opengl_EGLExt_Natives(const Context& context);
[[nodiscard]] Decl Declare_com_google_android_gles_jni_GLImpl_Natives(const Context& context);
void PumpJavaSensorEvents(dx::Interpreter&, const Context&);
Decl Declare_android_hardware_BaseEventQueue_Natives(const Context&);
[[nodiscard]] Decl Declare_android_hardware_SystemSensorManager_Natives(const Context& context);
[[nodiscard]] Decl Declare_local_UsbService_Class(const Context& context);
}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {
Decl Declare_android_graphics_SurfaceTexture_Natives(const Context&);
}

namespace ogplay::runtime::android_intrinsics {}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {
[[nodiscard]] Decl Declare_android_graphics_drawable_StateListDrawable_Shell(const Context&);
}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime::android_intrinsics {}
