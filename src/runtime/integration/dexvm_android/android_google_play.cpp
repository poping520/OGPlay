#include "catalog.h"
#include "google_play_certificate.h"
#include "rom_activity.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/json.h"
#include "ogplay/hal/host_environment.h"

#include <openssl/evp.h>

#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ogplay::runtime::android_intrinsics {

namespace {

constexpr auto kPlayLicensingService = "Lorg/ogplay/framework/LocalPlayLicensingService;";
constexpr auto kPlayLicensingResponse = "Lorg/ogplay/framework/LocalPlayLicensingResponse;";
constexpr auto kGmsServiceBroker = "Lorg/ogplay/framework/LocalGmsServiceBroker;";
constexpr auto kGmsServiceBrokerDescriptor = "com.google.android.gms.common.internal.IGmsServiceBroker";
constexpr auto kGmsLocationBroker = "Lorg/ogplay/framework/LocalGmsLocationBroker;";
constexpr auto kGmsLocationService = "Lorg/ogplay/framework/LocalGmsLocationService;";
constexpr auto kGmsLocationDescriptor = "com.google.android.gms.location.internal.IGoogleLocationManagerService";
constexpr auto kGmsCallbacksDescriptor = "com.google.android.gms.common.internal.IGmsCallbacks";
constexpr GooglePlaySystemPackage kSystemPackages[]{
    {"com.google.android.gsf", 10001, 19, "4.4.4", "com.google.uid.shared", 19,
     "/system/app/GoogleServicesFramework.apk", false},
    {kPlayStorePackage, 10002, 80290013, "4.9.13", "", 19, "/system/priv-app/Phonesky.apk", true,
     kGooglePlayStoreCertificate},
    // Google Play services 23.30.13 (Aug 2023), the final 23.30 series KitKat receives, Android 4.4+ variant
    // 000300-552628474 / 233013000:
    // https://android-developers.googleblog.com/2023/07/google-play-services-discontinuing-updates-for-kitkat.html
    // https://www.apkmirror.com/apk/google-inc/google-play-services/google-play-services-23-30-13-release/
    {kGooglePlayServicesPackage, 10003, 233013000, "23.30.13 (000300-552628474)", "", 19,
     "/system/priv-app/PrebuiltGmsCore.apk", true, kGooglePlayStoreCertificate},
};
constexpr GooglePlayService kServices[]{
    {kPlayStorePackage, "com.android.vending.licensing.LicensingService",
     "com.android.vending.licensing.ILicensingService", kPlayLicensingService,
     "com.android.vending.licensing.ILicensingService"},
    {kPlayStorePackage, "com.android.vending.billing.InAppBillingService",
     "com.android.vending.billing.InAppBillingService.BIND", "Lorg/ogplay/framework/LocalPlayBillingService;",
     "com.android.vending.billing.IInAppBillingService"},
    {kPlayStorePackage, "com.android.vending.billing.MarketBillingService",
     "com.android.vending.billing.MarketBillingService.BIND", "Lorg/ogplay/framework/LocalMarketBillingService;",
     "com.android.vending.billing.IMarketBillingService"},
    {kGooglePlayServicesPackage, "com.google.android.gms.ads.identifier.service.AdvertisingIdService",
     "com.google.android.gms.ads.identifier.service.START", "Lorg/ogplay/framework/LocalAdvertisingIdService;",
     "com.google.android.gms.ads.identifier.internal.IAdvertisingIdService"},
    // Sign-in backed APIs reach GMS through IGmsServiceBroker. The user has not signed in to these
    // APIs, so each connection fails with a resolvable SIGN_IN_REQUIRED whose account picker the user
    // leaves; GoogleApiClient connects the signin client before any API whose client requires sign-in.
    // Another sign-in backed service needs only an entry here.
    {kGooglePlayServicesPackage, "com.google.android.gms.games.service.GamesAndroidService",
     "com.google.android.gms.games.service.START", kGmsServiceBroker, kGmsServiceBrokerDescriptor},
    {kGooglePlayServicesPackage, "com.google.android.gms.plus.service.PlusService",
     "com.google.android.gms.plus.service.START", kGmsServiceBroker, kGmsServiceBrokerDescriptor},
    {kGooglePlayServicesPackage, "com.google.android.gms.signin.service.SignInService",
     "com.google.android.gms.signin.service.START", kGmsServiceBroker, kGmsServiceBrokerDescriptor},
    {kGooglePlayServicesPackage, "com.google.android.gms.drive.api.ApiService",
     "com.google.android.gms.drive.ApiService.START", kGmsServiceBroker, kGmsServiceBrokerDescriptor},
    {kGooglePlayServicesPackage, "com.google.android.gms.appstate.service.AppStateAndroidService",
     "com.google.android.gms.appstate.service.START", kGmsServiceBroker, kGmsServiceBrokerDescriptor},
    // Location needs no account: the connection succeeds. Clients only expect it to fail on a device without
    // Play services, which they check before connecting.
    {kGooglePlayServicesPackage, "com.google.android.location.internal.GoogleLocationManagerService",
     "com.google.android.location.internal.GoogleLocationManagerService.START", kGmsLocationBroker,
     kGmsServiceBrokerDescriptor},
};
constexpr auto kAdvertisingIdDescriptor = "com.google.android.gms.ads.identifier.internal.IAdvertisingIdService";
constexpr auto kPlayLicensingAction = "com.android.vending.licensing.ILicensingService";
constexpr auto kPlayLicensingListener = "com.android.vending.licensing.ILicenseResultListener";
constexpr auto kPlayLicensingV2Listener = "com.android.vending.licensing.ILicenseV2ResultListener";
constexpr std::int32_t kCheckLicenseTransaction = 1;
constexpr std::int32_t kCheckLicenseV2Transaction = 2;
constexpr std::int32_t kLastCallTransaction = 0x00ffffff;  // IBinder.LAST_CALL_TRANSACTION
constexpr auto kBinderTransactSignature = "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z";
// LVL SDK LicenseValidator.java server response codes (distinct from Policy.*):
//   0x000 (0): LICENSED; 0x001 (1): NOT_LICENSED; 0x002 (2): LICENSED_OLD_KEY.
//   0x003 (3): ERROR_NOT_MARKET_MANAGED; 0x004 (4): ERROR_SERVER_FAILURE.
//   0x005 (5): ERROR_OVER_QUOTA; 0x101 (257): ERROR_CONTACTING_SERVER.
//   0x102 (258): ERROR_INVALID_PACKAGE_NAME; 0x103 (259): ERROR_NON_MATCHING_UID.
// The session chooses LICENSED, NOT_LICENSED or ERROR_CONTACTING_SERVER. The
// SDK skips signature verification for the error and passes Policy.RETRY to its
// policy. Responses 0, 1 and 2 require signed data, including NOT_LICENSED;
// without Google's private key the signature never verifies, so the SDK maps
// both signed answers to dontAllow(Policy.NOT_LICENSED) unless the session
// explicitly accepts its own LICENSED response through the host crypto seam.
constexpr std::int32_t kPlayLicensingLicensed = 0x000;
constexpr std::int32_t kPlayLicensingNotLicensed = 0x001;
constexpr std::int32_t kPlayLicensingErrorContactingServer = 0x101;
// checkLicenseV2 codes read by Google's LicensingServiceHelper: 0 LICENSED with a LICENSE_DATA JWS,
// 1 LICENSED_WITH_NONCE (unsupported there), 2 NOT_LICENSED with a PAYWALL_INTENT to launch.
constexpr std::int32_t kPlayLicensingV2NotLicensed = 2;
// SHA1withRSA under a 2048-bit Play licensing key.
constexpr std::size_t kPlayLicensingSignatureBytes = 256;
// User ids in server responses are Base64 of 25 bytes.
constexpr std::size_t kPlayLicensingUserIdBytes = 25;
constexpr std::int64_t kMillisPerDay = 86'400'000;

std::uint64_t SplitMix64(std::uint64_t& state) {
    auto z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31U);
}

std::uint64_t Fnv1a64(std::string_view text) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto c : text)
        hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3ULL;
    return hash;
}

void FillPseudoRandom(std::uint64_t seed, std::span<std::byte> bytes) {
    for (std::size_t i = 0; i < bytes.size(); i += 8) {
        const auto word = SplitMix64(seed);
        for (std::size_t j = 0; j < 8 && i + j < bytes.size(); ++j)
            bytes[i + j] = std::byte(word >> (8U * j));
    }
}

std::string PseudoRandomBase64(std::uint64_t seed, std::size_t size) {
    std::vector<std::byte> bytes(size);
    FillPseudoRandom(seed, bytes);
    return base::EncodeBase64(bytes);
}

// Signs a LICENSED answer and registers it by the digest its client verifies, so a rejected one can be
// reported. With the helper off the signature keeps its deterministic bytes and is never accepted, even if
// the helper is turned on later.
std::array<std::byte, kPlayLicensingSignatureBytes> SignLicensedAnswer(const Context& context, std::string_view text,
                                                                       const EVP_MD* digest) {
    std::array<std::byte, kPlayLicensingSignatureBytes> token{};
    const bool accepted = context->google_play && context->play_license_compat;
    if (accepted)
        hal::FillSecureRandom(token);
    else
        FillPseudoRandom(Fnv1a64(text), token);
    if (!context->google_play) return token;
    DexVmAndroidContext::LocalPlayLicense response;
    response.accepted = accepted;
    response.signature.assign(reinterpret_cast<const char*>(token.data()), token.size());
    response.digest.resize(static_cast<std::size_t>(EVP_MD_get_size(digest)));
    unsigned size{};
    if (EVP_Digest(text.data(), text.size(), reinterpret_cast<unsigned char*>(response.digest.data()), &size, digest,
                   nullptr) != 1 ||
        size != response.digest.size())
        throw std::runtime_error("local Play license digest failed");
    context->local_play_licenses.push_back(std::move(response));
    if (context->local_play_licenses.size() > 64) context->local_play_licenses.pop_front();
    return token;
}

struct PlayLicensingAnswer final {
    std::string signed_data, signature;
};

// responseCode|nonce|packageName|versionCode|userId|timestamp[:extras], as
// LVL ResponseData.parse reads it, with a well-formed but invalid signature.
PlayLicensingAnswer MakePlayLicensingAnswer(const Context& context, std::int32_t code, std::int64_t nonce,
                                            std::string_view package) {
    if (code == kPlayLicensingErrorContactingServer) return {};
    const auto timestamp = context->WallTimeMillis();
    auto signed_data = std::to_string(code) + "|" + std::to_string(nonce) + "|" + std::string(package) + "|" +
                       std::to_string(static_cast<std::int32_t>(context->package_version_code)) + "|" +
                       PseudoRandomBase64(Fnv1a64(package), kPlayLicensingUserIdBytes) + "|" +
                       std::to_string(timestamp);
    if (code != kPlayLicensingLicensed)
        return {signed_data, PseudoRandomBase64(Fnv1a64(signed_data), kPlayLicensingSignatureBytes)};
    signed_data += ":VT=" + std::to_string(timestamp + kMillisPerDay) +
                   "&GT=" + std::to_string(timestamp + 7 * kMillisPerDay) + "&GR=10";
    const auto signature = SignLicensedAnswer(context, signed_data, EVP_sha1());
    return {std::move(signed_data), base::EncodeBase64(signature)};
}

std::string Base64Url(std::string text) {
    std::ranges::replace(text, '+', '-');
    std::ranges::replace(text, '/', '_');
    text.erase(text.find_last_not_of('=') + 1);
    return text;
}

// A well-formed RS256 compact JWS. Its signature never verifies unless the session accepts its own
// answers. Google does not publish the payload schema, so it carries only the facts the V1 answer also
// states.
std::string MakePlayLicensingJws(const Context& context, std::string_view package) {
    const auto seconds = context->WallTimeMillis() / 1000;
    base::JsonWriter payload;
    const auto root = payload.Object();
    payload.AddString(root, "packageName", package);
    payload.AddInteger(root, "versionCode", static_cast<std::int32_t>(context->package_version_code));
    payload.AddInteger(root, "iat", seconds);
    payload.AddInteger(root, "exp", seconds + kMillisPerDay / 1000);
    const auto encode = [](std::string_view text) {
        return Base64Url(base::EncodeBase64(std::as_bytes(std::span(text))));
    };
    const auto content = encode(R"({"alg":"RS256","typ":"JWT"})") + "." + encode(payload.Serialize(root));
    return content + "." + Base64Url(base::EncodeBase64(SignLicensedAnswer(context, content, EVP_sha256())));
}

dx::VmValue CallBinderOnTransact(dx::IntrinsicContext& call) {
    auto& vm = call.vm;
    const auto binder = vm.Linker().ResolveDescriptor("Landroid/os/Binder;");
    const auto slot = vm.Linker().FindVtableIndex(binder, "onTransact", kBinderTransactSignature);
    if (!slot) throw std::logic_error("Binder.onTransact is unavailable");
    const auto outcome = vm.Call(vm.Linker().Class(binder).vtable[*slot],
                                 std::array{dx::VmValue::Ref(call.receiver), call.arguments[0], call.arguments[1],
                                            call.arguments[2], call.arguments[3]});
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    return outcome.value;
}

// A call the local service does not implement. Oneway callers never see the refusal and may wait for an
// answer forever, so every app-defined transaction is recorded; Binder still answers its own ones.
dx::VmValue RefuseTransaction(dx::IntrinsicContext& call, std::string_view descriptor) {
    const auto transaction = call.arguments[0].AsInt();
    if (transaction >= 1 && transaction <= kLastCallTransaction) {
        if (auto* ledger = call.vm.Ledger())
            ledger->RecordUnimplemented(std::string(base::kGooglePlayWarningPrefix) + "transaction." +
                                            std::string(descriptor) + "." + std::to_string(transaction),
                                        0);
        if (auto* logger = call.vm.Log())
            logger->Write(base::LogLevel::warn, "runtime.android.google_play", "Play service call not implemented", {},
                          {{"interface", std::string(descriptor)}, {"transaction", std::to_string(transaction)}},
                          {.mode = base::RateLimitMode::first_and_count});
    }
    return CallBinderOnTransact(call);
}

dx::VmObjectRef ObtainParcel(dx::Interpreter& vm) {
    const auto method = vm.Linker().FindDirectMethod(vm.Linker().ResolveDescriptor("Landroid/os/Parcel;"), "obtain",
                                                     "()Landroid/os/Parcel;");
    if (!method) throw std::logic_error("Parcel.obtain is unavailable");
    const auto outcome = vm.Call(*method, {});
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    return outcome.value.ref;
}

// checkLicenseV2 always answers with a Bundle, empty when the server is unreachable: clients read it
// unconditionally and have no timeout of their own.
void WritePlayLicensingV2Payload(dx::Interpreter& vm, const Context& context, dx::VmObjectRef parcel, std::int32_t code,
                                 std::string_view package) {
    const auto bundle = NewPlatformObject(vm, "Landroid/os/Bundle;", "()V", {});
    const auto bundle_root = vm.ProtectReferences(std::array{bundle});
    if (code == kPlayLicensingLicensed) {
        const auto key = vm.NewStringUtf8("LICENSE_DATA");
        const auto key_root = vm.ProtectReferences(std::array{key});
        const auto jws = vm.NewStringUtf8(MakePlayLicensingJws(context, package));
        static_cast<void>(CallAndroidMethod(vm, bundle, "putString", "(Ljava/lang/String;Ljava/lang/String;)V",
                                            {dx::VmValue::Ref(key), dx::VmValue::Ref(jws)}));
    } else if (code == kPlayLicensingV2NotLicensed) {
        const auto paywall =
            NewGooglePlayActivityIntent(vm, context, kPlayStorePackage, kPlayStoreActivity, kPlayLicensePaywall);
        const auto paywall_root = vm.ProtectReferences(std::array{paywall});
        static_cast<void>(
            CallAndroidMethod(vm, bundle, "putParcelable", "(Ljava/lang/String;Landroid/os/Parcelable;)V",
                              {dx::VmValue::Ref(vm.NewStringUtf8("PAYWALL_INTENT")), dx::VmValue::Ref(paywall)}));
    }
    static_cast<void>(CallAndroidMethod(vm, parcel, "writeInt", "(I)V", {dx::VmValue::Int(1)}));
    static_cast<void>(CallAndroidMethod(vm, bundle, "writeToParcel", "(Landroid/os/Parcel;I)V",
                                        {dx::VmValue::Ref(parcel), dx::VmValue::Int(0)}));
}

}  // namespace

std::span<const GooglePlaySystemPackage> GooglePlaySystemPackages(const Context& context) {
    if (!context->google_play) return {};
    return kSystemPackages;
}

const GooglePlaySystemPackage* FindGooglePlaySystemPackage(const Context& context, std::string_view name) {
    for (const auto& package : GooglePlaySystemPackages(context))
        if (package.name == name) return &package;
    return nullptr;
}

std::span<const GooglePlayService> GooglePlayServices() {
    return kServices;
}

const GooglePlayService* MatchGooglePlayService(dx::Interpreter& vm, dx::VmObjectRef intent) {
    const auto component = CallAndroidMethod(vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
    const auto root = vm.ProtectReferences(std::array{component});
    if (component.IsValid()) {
        const auto package = CallAndroidMethod(vm, component, "getPackageName", "()Ljava/lang/String;").ref;
        const auto name = vm.StringUtf8(CallAndroidMethod(vm, component, "getClassName", "()Ljava/lang/String;").ref);
        for (const auto& service : kServices)
            if (service.package == vm.StringUtf8(package) && service.name == name) return &service;
        return nullptr;
    }
    const auto action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;").ref;
    const auto action_name = action.IsValid() ? vm.StringUtf8(action) : "";
    const auto package = CallAndroidMethod(vm, intent, "getPackage", "()Ljava/lang/String;").ref;
    for (const auto& [name, signature] :
         {std::pair{"getData", "()Landroid/net/Uri;"}, std::pair{"getType", "()Ljava/lang/String;"},
          std::pair{"getCategories", "()Ljava/util/Set;"}, std::pair{"getSelector", "()Landroid/content/Intent;"}}) {
        if (CallAndroidMethod(vm, intent, name, signature).ref.IsValid()) return nullptr;
    }
    for (const auto& service : kServices)
        if (service.action == action_name && (!package.IsValid() || vm.StringUtf8(package) == service.package))
            return &service;
    return nullptr;
}

bool IsGooglePlayStoreIntent(dx::Interpreter& vm, dx::VmObjectRef intent, bool launch) {
    const auto data = CallAndroidMethod(vm, intent, "getData", "()Landroid/net/Uri;").ref;
    if (!data.IsValid()) return false;
    const auto root = vm.ProtectReferences(std::array{data});
    const auto scheme = CallAndroidMethod(vm, data, "getScheme", "()Ljava/lang/String;").ref;
    if (!scheme.IsValid() || vm.StringUtf8(scheme) != "market") return false;
    const auto component = CallAndroidMethod(vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
    const auto component_root = vm.ProtectReferences(std::array{component});
    if (component.IsValid()) {
        const auto package = CallAndroidMethod(vm, component, "getPackageName", "()Ljava/lang/String;").ref;
        if (vm.StringUtf8(package) != kPlayStorePackage) return false;
        if (launch) return true;
        return vm.StringUtf8(CallAndroidMethod(vm, component, "getClassName", "()Ljava/lang/String;").ref) ==
               kPlayStoreActivity;
    }
    const auto package = CallAndroidMethod(vm, intent, "getPackage", "()Ljava/lang/String;").ref;
    if (package.IsValid() && vm.StringUtf8(package) != kPlayStorePackage) return false;
    if (launch && package.IsValid()) return true;
    const auto action = CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;").ref;
    if (!action.IsValid() || vm.StringUtf8(action) != "android.intent.action.VIEW") return false;
    if (launch) return true;
    if (CallAndroidMethod(vm, intent, "getType", "()Ljava/lang/String;").ref.IsValid() ||
        CallAndroidMethod(vm, intent, "getSelector", "()Landroid/content/Intent;").ref.IsValid())
        return false;
    const auto categories = CallAndroidMethod(vm, intent, "getCategories", "()Ljava/util/Set;").ref;
    const auto categories_root = vm.ProtectReferences(std::array{categories});
    if (categories.IsValid()) {
        const auto iterator = CallAndroidMethod(vm, categories, "iterator", "()Ljava/util/Iterator;").ref;
        const auto iterator_root = vm.ProtectReferences(std::array{iterator});
        while (CallAndroidMethod(vm, iterator, "hasNext", "()Z").AsInt()) {
            const auto category = vm.StringUtf8(CallAndroidMethod(vm, iterator, "next", "()Ljava/lang/Object;").ref);
            if (category != "android.intent.category.DEFAULT" && category != "android.intent.category.BROWSABLE")
                return false;
        }
    }
    return true;
}

Decl Declare_local_PlayLicensingService_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class(kPlayLicensingService, "Landroid/os/Binder;");
    builder.VirtualMethod("onTransact", kBinderTransactSignature, [context](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        // After the interface token the generated Stub.Proxy writes nonce, packageName and listener for
        // checkLicense; packageName, listener and an extraParams Bundle for checkLicenseV2. The Bundle does
        // not change the answer.
        const auto transaction = call.arguments[0].AsInt();
        if (transaction != kCheckLicenseTransaction && transaction != kCheckLicenseV2Transaction)
            return RefuseTransaction(call, kPlayLicensingAction);
        const bool v2 = transaction == kCheckLicenseV2Transaction;
        const auto data = dx::IntrinsicCall(call).NonNullRef(1, "data");
        const auto token = vm.NewStringUtf8(kPlayLicensingAction);
        static_cast<void>(
            CallAndroidMethod(vm, data, "enforceInterface", "(Ljava/lang/String;)V", {dx::VmValue::Ref(token)}));
        const auto nonce = v2 ? dx::VmValue::Long(0) : CallAndroidMethod(vm, data, "readLong", "()J");
        const auto package = CallAndroidMethod(vm, data, "readString", "()Ljava/lang/String;").ref;
        const auto package_root = vm.ProtectReferences(std::array{package});
        const auto listener = CallAndroidMethod(vm, data, "readStrongBinder", "()Landroid/os/IBinder;").ref;
        if (!listener.IsValid()) return dx::VmValue::Int(1);
        const auto listener_root = vm.ProtectReferences(std::array{listener});
        const auto response =
            v2 ? NewPlatformObject(vm, kPlayLicensingResponse, "(Landroid/os/IBinder;Ljava/lang/String;)V",
                                   {dx::VmValue::Ref(listener), dx::VmValue::Ref(package)})
               : NewPlatformObject(vm, kPlayLicensingResponse, "(Landroid/os/IBinder;JLjava/lang/String;)V",
                                   {dx::VmValue::Ref(listener), nonce, dx::VmValue::Ref(package)});
        const auto root = vm.ProtectReferences(std::array{response});
        auto& handler = context->singletons["play_licensing_handler"];
        if (!handler.IsValid()) {
            const auto looper = EnsureMainLooper(vm, context);
            handler =
                NewPlatformObject(vm, "Landroid/os/Handler;", "(Landroid/os/Looper;)V", {dx::VmValue::Ref(looper)});
        }
        return CallAndroidMethod(vm, handler, "post", "(Ljava/lang/Runnable;)Z", {dx::VmValue::Ref(response)});
    });
    return std::move(builder).Build();
}

Decl Declare_local_PlayLicensingResponse_Class(const Context& context) {
    auto builder =
        dx::IntrinsicClassBuilder::Class(kPlayLicensingResponse, "Ljava/lang/Object;", {"Ljava/lang/Runnable;"});
    const auto listener = builder.BoundInstanceField("listener", "Landroid/os/IBinder;", dx::kAccPrivate);
    const auto nonce = builder.BoundInstanceField("nonce", "J", dx::kAccPrivate);
    const auto package = builder.BoundInstanceField("packageName", "Ljava/lang/String;", dx::kAccPrivate);
    const auto version = builder.BoundInstanceField("version", "I", dx::kAccPrivate);
    builder.Constructor("(Landroid/os/IBinder;JLjava/lang/String;)V", [=](dx::IntrinsicContext& call) {
        dx::IntrinsicCall fields(call);
        fields.SetRef(listener, call.arguments[0].ref);
        fields.SetLong(nonce, call.arguments[1].AsLong());
        fields.SetRef(package, call.arguments[2].ref);
        return dx::VmValue::Void();
    });
    builder.Constructor("(Landroid/os/IBinder;Ljava/lang/String;)V", [=](dx::IntrinsicContext& call) {
        dx::IntrinsicCall fields(call);
        fields.SetRef(listener, call.arguments[0].ref);
        fields.SetRef(package, call.arguments[1].ref);
        fields.SetInt(version, 2);
        return dx::VmValue::Void();
    });
    builder.VirtualMethod("run", "()V", [=](dx::IntrinsicContext& call) {
        auto& vm = call.vm;
        dx::IntrinsicCall fields(call);
        const auto target = fields.GetRef(listener);
        if (!target.IsValid()) return dx::VmValue::Void();
        const auto package_ref = fields.GetRef(package);
        const auto package_name = package_ref.IsValid() ? vm.StringUtf8(package_ref) : std::string{};
        const bool v2 = fields.GetInt(version) == 2;
        const auto code = v2 && context->play_license_response == kPlayLicensingNotLicensed
                              ? kPlayLicensingV2NotLicensed
                              : context->play_license_response;
        const auto parcel = ObtainParcel(vm);
        const auto roots = vm.ProtectReferences(std::array{target, parcel});
        const auto recycle = [&] { static_cast<void>(CallAndroidMethod(vm, parcel, "recycle", "()V")); };
        try {
            const auto token = vm.NewStringUtf8(v2 ? kPlayLicensingV2Listener : kPlayLicensingListener);
            static_cast<void>(CallAndroidMethod(vm, parcel, "writeInterfaceToken", "(Ljava/lang/String;)V",
                                                {dx::VmValue::Ref(token)}));
            static_cast<void>(CallAndroidMethod(vm, parcel, "writeInt", "(I)V", {dx::VmValue::Int(code)}));
            if (v2) {
                WritePlayLicensingV2Payload(vm, context, parcel, code, package_name);
            } else {
                const auto answer = MakePlayLicensingAnswer(context, code, fields.GetLong(nonce), package_name);
                for (const auto& text : {answer.signed_data, answer.signature}) {
                    const auto value = vm.NewStringUtf8(text);
                    const auto value_root = vm.ProtectReferences(std::array{value});
                    static_cast<void>(CallAndroidMethod(vm, parcel, "writeString", "(Ljava/lang/String;)V",
                                                        {dx::VmValue::Ref(value)}));
                }
            }
            const auto delivered = CallAndroidMethod(vm, target, "transact", kBinderTransactSignature,
                                                     {dx::VmValue::Int(1), dx::VmValue::Ref(parcel),
                                                      dx::VmValue::Ref(dx::VmObjectRef{}), dx::VmValue::Int(1)});
            if (auto* logger = vm.Log()) {
                logger->Write(delivered.AsInt() ? base::LogLevel::info : base::LogLevel::warn,
                              "runtime.android.play_licensing",
                              delivered.AsInt() ? "delivered LVL response" : "LVL listener declined response", {},
                              {{"response_code", std::to_string(code)}, {"version", v2 ? "2" : "1"}},
                              {.mode = base::RateLimitMode::first_and_count});
            }
        } catch (const dx::VmJavaThrow& error) {
            if (auto* logger = vm.Log())
                logger->Write(base::LogLevel::warn, "runtime.android.play_licensing", error.message);
        } catch (...) {
            recycle();
            throw;
        }
        recycle();
        return dx::VmValue::Void();
    });
    return std::move(builder).Build();
}

namespace {

dx::VmObjectRef ConstructLocalBinder(dx::Interpreter& vm, std::string_view type, std::string_view descriptor) {
    const auto binder = vm.NewIntrinsicInstance(type);
    const auto root = vm.ProtectReferences(std::array{binder});
    const auto parent = vm.Linker().ResolveDescriptor("Landroid/os/Binder;");
    const auto init = vm.Linker().FindDirectMethod(parent, "<init>", "()V");
    if (!init) throw std::logic_error("Binder constructor is unavailable");
    const auto outcome = vm.Call(*init, std::array{dx::VmValue::Ref(binder)});
    if (outcome.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(outcome.exception_class).descriptor, outcome.exception_message,
                              outcome.exception};
    // API19 Binder.queryLocalInterface assumes mDescriptor is non-null. Attach
    // no local interface so the guest's generated proxy sends the transaction
    // to onTransact below instead of casting a local object.
    static_cast<void>(
        CallAndroidMethod(vm, binder, "attachInterface", "(Landroid/os/IInterface;Ljava/lang/String;)V",
                          {dx::VmValue::Ref(dx::VmObjectRef{}), dx::VmValue::Ref(vm.NewStringUtf8(descriptor))}));
    return binder;
}

}  // namespace

dx::VmObjectRef ConstructGooglePlayBinder(dx::Interpreter& vm, const GooglePlayService& service) {
    return ConstructLocalBinder(vm, service.binder_type, service.descriptor);
}

dx::VmObjectRef NewGooglePlayComponentName(dx::Interpreter& vm, const GooglePlayService& target) {
    const auto package = vm.NewStringUtf8(target.package);
    const auto package_root = vm.ProtectReferences(std::array{package});
    const auto service = vm.NewStringUtf8(target.name);
    const auto service_root = vm.ProtectReferences(std::array{service});
    return NewPlatformObject(vm, "Landroid/content/ComponentName;", "(Ljava/lang/String;Ljava/lang/String;)V",
                             {dx::VmValue::Ref(package), dx::VmValue::Ref(service)});
}

namespace {

// Response codes shared by IAB v2 (Dungeons Consts.ResponseCode) and v3 (IabHelper BILLING_RESPONSE_RESULT_*).
constexpr std::int32_t kBillingOk = 0;
constexpr std::int32_t kBillingUserCanceled = 1;
constexpr std::int32_t kBillingUnavailable = 3;
constexpr std::int32_t kBillingDeveloperError = 5;
constexpr std::int32_t kBillingItemNotOwned = 8;
// Play Store 4.9 serves IInAppBillingService version 3 only.
constexpr std::int32_t kBillingV3ApiVersion = 3;
constexpr std::array kBillingV3Methods{"isBillingSupported", "getSkuDetails", "getBuyIntent", "getPurchases",
                                       "consumePurchase"};
constexpr std::array kMarketBillingRequests{"CHECK_BILLING_SUPPORTED", "REQUEST_PURCHASE", "GET_PURCHASE_INFORMATION",
                                            "CONFIRM_NOTIFICATIONS", "RESTORE_TRANSACTIONS"};
constexpr auto kMarketBillingResponseAction = "com.android.vending.billing.RESPONSE_CODE";

void Invoke(dx::Interpreter& vm, dx::VmObjectRef receiver, const char* name, const char* signature,
            std::vector<dx::VmValue> arguments = {}) {
    static_cast<void>(CallAndroidMethod(vm, receiver, name, signature, std::move(arguments)));
}

std::string StringOrEmpty(dx::Interpreter& vm, dx::VmObjectRef value) {
    return value.IsValid() ? vm.StringUtf8(value) : std::string{};
}

void PutBundleInt(dx::Interpreter& vm, dx::VmObjectRef bundle, const char* key, std::int32_t value) {
    Invoke(vm, bundle, "putInt", "(Ljava/lang/String;I)V",
           {dx::VmValue::Ref(vm.NewStringUtf8(key)), dx::VmValue::Int(value)});
}

void PutBundleParcelable(dx::Interpreter& vm, dx::VmObjectRef bundle, const char* key, dx::VmObjectRef value) {
    Invoke(vm, bundle, "putParcelable", "(Ljava/lang/String;Landroid/os/Parcelable;)V",
           {dx::VmValue::Ref(vm.NewStringUtf8(key)), dx::VmValue::Ref(value)});
}

void PutStringList(dx::Interpreter& vm, dx::VmObjectRef bundle, const char* key,
                   std::span<const std::string> values = {}) {
    const auto list = NewPlatformObject(vm, "Ljava/util/ArrayList;", "()V", {});
    const auto root = vm.ProtectReferences(std::array{list});
    for (const auto& value : values)
        Invoke(vm, list, "add", "(Ljava/lang/Object;)Z", {dx::VmValue::Ref(vm.NewStringUtf8(value))});
    Invoke(vm, bundle, "putStringArrayList", "(Ljava/lang/String;Ljava/util/ArrayList;)V",
           {dx::VmValue::Ref(vm.NewStringUtf8(key)), dx::VmValue::Ref(list)});
}

// AIDL writes a non-null Bundle result as 1 followed by the Bundle.
void WriteBundleReply(dx::Interpreter& vm, dx::VmObjectRef reply, dx::VmObjectRef bundle) {
    Invoke(vm, reply, "writeInt", "(I)V", {dx::VmValue::Int(1)});
    Invoke(vm, bundle, "writeToParcel", "(Landroid/os/Parcel;I)V", {dx::VmValue::Ref(reply), dx::VmValue::Int(0)});
}

void LogBilling(dx::Interpreter& vm, std::string_view component, const std::string& method, std::int32_t code) {
    RecordGooglePlay(vm, "billing." + method + "=" + std::to_string(code));
    if (auto* logger = vm.Log())
        logger->Write(
            base::LogLevel::info, "runtime.android.google_play",
            code == kBillingOk ? "Play billing answered" : "Play billing refused", {},
            {{"component", std::string(component)}, {"method", method}, {"response_code", std::to_string(code)}},
            {.mode = base::RateLimitMode::first_and_count});
}

// Play Store's asynchronous IAB v2 answer to a request id, delivered to the app's BillingReceiver.
void SendMarketBillingResponse(dx::Interpreter& vm, const Context& context, std::int64_t request_id,
                               std::int32_t code) {
    const auto thread = context->rom_activities ? context->rom_activities->application_thread : dx::VmObjectRef{};
    if (!thread.IsValid() || context->process_stopping) return;
    const auto intent = NewPlatformObject(vm, "Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                          {dx::VmValue::Ref(vm.NewStringUtf8(kMarketBillingResponseAction))});
    const auto intent_root = vm.ProtectReferences(std::array{intent});
    Invoke(vm, intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
           {dx::VmValue::Ref(vm.NewStringUtf8(context->package_name))});
    Invoke(vm, intent, "putExtra", "(Ljava/lang/String;J)Landroid/content/Intent;",
           {dx::VmValue::Ref(vm.NewStringUtf8("request_id")), dx::VmValue::Long(request_id)});
    Invoke(vm, intent, "putExtra", "(Ljava/lang/String;I)Landroid/content/Intent;",
           {dx::VmValue::Ref(vm.NewStringUtf8("response_code")), dx::VmValue::Int(code)});
    const auto am = GetLocalServiceInterface(vm, "activity", "Landroid/app/ActivityManagerNative;",
                                             "Landroid/app/IActivityManager;");
    const auto am_root = vm.ProtectReferences(std::array{am});
    const auto null = dx::VmValue::Ref(dx::VmObjectRef{});
    Invoke(vm, am, "broadcastIntent",
           "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;"
           "Landroid/content/IIntentReceiver;ILjava/lang/String;Landroid/os/Bundle;Ljava/lang/String;IZZI)I",
           {dx::VmValue::Ref(thread), dx::VmValue::Ref(intent), null, null, dx::VmValue::Int(-1), null, null, null,
            dx::VmValue::Int(-1), dx::VmValue::Int(0), dx::VmValue::Int(0), dx::VmValue::Int(0)});
}

// ITEM_ID_LIST of a getSkuDetails request, without duplicates and in request order.
std::vector<std::string> ReadRequestedSkus(dx::Interpreter& vm, dx::VmObjectRef data) {
    std::vector<std::string> skus;
    if (CallAndroidMethod(vm, data, "readInt", "()I").AsInt() == 0) return skus;
    const auto request = CallAndroidMethod(vm, data, "readBundle", "()Landroid/os/Bundle;").ref;
    if (!request.IsValid()) return skus;
    const auto request_root = vm.ProtectReferences(std::array{request});
    const auto list = CallAndroidMethod(vm, request, "getStringArrayList", "(Ljava/lang/String;)Ljava/util/ArrayList;",
                                        {dx::VmValue::Ref(vm.NewStringUtf8("ITEM_ID_LIST"))})
                          .ref;
    if (!list.IsValid()) return skus;
    const auto list_root = vm.ProtectReferences(std::array{list});
    const auto count = CallAndroidMethod(vm, list, "size", "()I").AsInt();
    for (std::int32_t index = 0; index < count; ++index) {
        auto sku = StringOrEmpty(
            vm, CallAndroidMethod(vm, list, "get", "(I)Ljava/lang/Object;", {dx::VmValue::Int(index)}).ref);
        if (!sku.empty() && std::ranges::find(skus, sku) == skus.end()) skus.push_back(std::move(sku));
    }
    return skus;
}

std::string JsonQuote(std::string_view text) {
    constexpr auto kHex = "0123456789abcdef";
    std::string out = "\"";
    for (const auto c : text) {
        if (static_cast<unsigned char>(c) < 0x20) {
            out += "\\u00";
            out += kHex[c >> 4];
            out += kHex[c & 15];
            continue;
        }
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + '"';
}

// The catalogue lists whatever the title asks for, at a placeholder price: the real one is gone, but
// getBuyIntent opens a buy screen for every SKU and titles assume that a queried product exists. Every
// field is present because client libraries differ in which ones they require. As IabHelper queries one
// SKU list as inapp and then as subs, keeping the last answer, a SKU has a single type.
std::vector<std::string> DescribeSkus(const Context& context, std::span<const std::string> skus,
                                      std::string_view type) {
    std::vector<std::string> details;
    for (const auto& sku : skus) {
        const bool subscription = type == "subs";
        if (subscription && context->play_inapp_skus.contains(sku)) continue;
        if (!subscription) context->play_inapp_skus.insert(sku);
        const auto id = JsonQuote(sku);
        auto json = "{\"productId\":" + id + ",\"type\":\"" + std::string(type) +
                    "\",\"price\":\"$0.99\",\"price_amount_micros\":990000,\"price_currency_code\":\"USD\"" +
                    ",\"title\":" + id + ",\"description\":" + id;
        if (subscription) json += ",\"subscriptionPeriod\":\"P1M\"";
        details.push_back(std::move(json) + "}");
    }
    return details;
}

// IInAppBillingService v3: a signed-in account with no owned items, a catalogue with every requested
// product and a buy screen the user always leaves. Purchases never succeed.
dx::VmValue AnswerBillingV3(dx::IntrinsicContext& call, const Context& context, const GooglePlayService& service) {
    auto& vm = call.vm;
    const auto transaction = call.arguments[0].AsInt();
    const auto data = dx::IntrinsicCall(call).NonNullRef(1, "data");
    const auto reply = dx::IntrinsicCall(call).NonNullRef(2, "reply");
    Invoke(vm, data, "enforceInterface", "(Ljava/lang/String;)V",
           {dx::VmValue::Ref(vm.NewStringUtf8(service.descriptor))});
    const auto api = CallAndroidMethod(vm, data, "readInt", "()I").AsInt();
    const auto read_string = [&] {
        return StringOrEmpty(vm, CallAndroidMethod(vm, data, "readString", "()Ljava/lang/String;").ref);
    };
    const auto package = read_string();
    std::string type;
    if (transaction == 3) static_cast<void>(read_string());  // sku precedes type
    if (transaction != 5) type = read_string();
    const auto skus = transaction == 2 ? ReadRequestedSkus(vm, data) : std::vector<std::string>{};
    auto code = kBillingOk;
    if (!context->play_billing_available)
        code = kBillingUnavailable;
    else if (package != context->package_name)
        code = kBillingDeveloperError;
    else if (api != kBillingV3ApiVersion)
        code = kBillingUnavailable;
    else if (transaction == 5)
        code = kBillingItemNotOwned;
    else if ((type != "inapp" && type != "subs") || (transaction == 2 && skus.empty()))
        code = kBillingDeveloperError;
    Invoke(vm, reply, "writeNoException", "()V");
    if (transaction == 1 || transaction == 5) {
        Invoke(vm, reply, "writeInt", "(I)V", {dx::VmValue::Int(code)});
    } else {
        const auto bundle = NewPlatformObject(vm, "Landroid/os/Bundle;", "()V", {});
        const auto root = vm.ProtectReferences(std::array{bundle});
        PutBundleInt(vm, bundle, "RESPONSE_CODE", code);
        if (code == kBillingOk && transaction == 2)
            PutStringList(vm, bundle, "DETAILS_LIST", DescribeSkus(context, skus, type));
        if (code == kBillingOk && transaction == 4)
            for (const auto* key :
                 {"INAPP_PURCHASE_ITEM_LIST", "INAPP_PURCHASE_DATA_LIST", "INAPP_DATA_SIGNATURE_LIST"})
                PutStringList(vm, bundle, key);
        if (code == kBillingOk && transaction == 3) {
            const auto buy = NewGooglePlayActivityIntent(vm, context, kPlayStorePackage, kPlayStoreBillingActivity,
                                                         kPlayBillingPurchase);
            const auto buy_root = vm.ProtectReferences(std::array{buy});
            PutBundleParcelable(vm, bundle, "BUY_INTENT", buy);
        }
        WriteBundleReply(vm, reply, bundle);
    }
    LogBilling(vm, service.name, kBillingV3Methods[static_cast<std::size_t>(transaction - 1)], code);
    return dx::VmValue::Int(1);
}

// IMarketBillingService.sendBillingRequest (IAB v2): requests other than CHECK_BILLING_SUPPORTED get a
// REQUEST_ID that Play answers with a RESPONSE_CODE broadcast; REQUEST_PURCHASE answers when the user
// leaves the purchase screen. No purchase state ever changes.
dx::VmValue AnswerMarketBilling(dx::IntrinsicContext& call, const Context& context, const GooglePlayService& service) {
    auto& vm = call.vm;
    const auto data = dx::IntrinsicCall(call).NonNullRef(1, "data");
    const auto reply = dx::IntrinsicCall(call).NonNullRef(2, "reply");
    Invoke(vm, data, "enforceInterface", "(Ljava/lang/String;)V",
           {dx::VmValue::Ref(vm.NewStringUtf8(service.descriptor))});
    const auto request = CallAndroidMethod(vm, data, "readInt", "()I").AsInt() != 0
                             ? CallAndroidMethod(vm, data, "readBundle", "()Landroid/os/Bundle;").ref
                             : dx::VmObjectRef{};
    const auto request_root = vm.ProtectReferences(std::array{request});
    const auto get_string = [&](const char* key) {
        if (!request.IsValid()) return std::string{};
        return StringOrEmpty(vm, CallAndroidMethod(vm, request, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                                                   {dx::VmValue::Ref(vm.NewStringUtf8(key))})
                                     .ref);
    };
    const auto kind = get_string("BILLING_REQUEST");
    const auto package = get_string("PACKAGE_NAME");
    const auto api = request.IsValid()
                         ? CallAndroidMethod(vm, request, "getInt", "(Ljava/lang/String;I)I",
                                             {dx::VmValue::Ref(vm.NewStringUtf8("API_VERSION")), dx::VmValue::Int(1)})
                               .AsInt()
                         : 0;
    auto code = kBillingOk;
    if (!context->play_billing_available)
        code = kBillingUnavailable;
    else if (package != context->package_name ||
             std::ranges::find(kMarketBillingRequests, kind) == kMarketBillingRequests.end())
        code = kBillingDeveloperError;
    else if (api < 1 || api > 2)
        code = kBillingUnavailable;
    const auto bundle = NewPlatformObject(vm, "Landroid/os/Bundle;", "()V", {});
    const auto root = vm.ProtectReferences(std::array{bundle});
    PutBundleInt(vm, bundle, "RESPONSE_CODE", code);
    std::int64_t request_id = 0;
    if (code == kBillingOk && kind != "CHECK_BILLING_SUPPORTED") {
        request_id = ++context->play_market_request_id;
        Invoke(vm, bundle, "putLong", "(Ljava/lang/String;J)V",
               {dx::VmValue::Ref(vm.NewStringUtf8("REQUEST_ID")), dx::VmValue::Long(request_id)});
    }
    if (request_id != 0 && kind == "REQUEST_PURCHASE") {
        const auto purchase = NewGooglePlayActivityIntent(vm, context, kPlayStorePackage, kPlayStoreBillingActivity,
                                                          kPlayMarketPurchase, request_id);
        const auto purchase_root = vm.ProtectReferences(std::array{purchase});
        PutBundleParcelable(vm, bundle, "PURCHASE_INTENT", purchase);
    }
    Invoke(vm, reply, "writeNoException", "()V");
    WriteBundleReply(vm, reply, bundle);
    // RESTORE_TRANSACTIONS finds nothing to restore; the notification requests have no notification ids.
    if (request_id != 0 && kind != "REQUEST_PURCHASE") SendMarketBillingResponse(vm, context, request_id, kBillingOk);
    LogBilling(vm, service.name, "sendBillingRequest." + (kind.empty() ? std::string("?") : kind), code);
    return dx::VmValue::Int(1);
}

Decl DeclareBillingService(const Context& context, const GooglePlayService& service, bool legacy) {
    auto builder = dx::IntrinsicClassBuilder::Class(std::string(service.binder_type), "Landroid/os/Binder;");
    builder.VirtualMethod(
        "onTransact", kBinderTransactSignature, [context, service, legacy](dx::IntrinsicContext& call) {
            const auto transaction = call.arguments[0].AsInt();
            if (transaction < 1 || transaction > (legacy ? 1 : 5)) return RefuseTransaction(call, service.descriptor);
            return legacy ? AnswerMarketBilling(call, context, service) : AnswerBillingV3(call, context, service);
        });
    return std::move(builder).Build();
}

}  // namespace

Decl Declare_local_PlayBillingService_Class(const Context& context) {
    return DeclareBillingService(context, kServices[1], false);
}

Decl Declare_local_MarketBillingService_Class(const Context& context) {
    return DeclareBillingService(context, kServices[2], true);
}

bool IsGooglePlayPackage(std::string_view package) noexcept {
    return package == kPlayStorePackage || package == kGooglePlayServicesPackage;
}

void RecordGooglePlay(dx::Interpreter& vm, std::string_view id) {
    if (auto* ledger = vm.Ledger())
        ledger->RecordWarning(std::string(base::kGooglePlayWarningPrefix) + std::string(id), 0);
}

void RecordAbsentGooglePlayService(dx::Interpreter& vm, dx::VmObjectRef intent) {
    const auto component = CallAndroidMethod(vm, intent, "getComponent", "()Landroid/content/ComponentName;").ref;
    const auto root = vm.ProtectReferences(std::array{component});
    const auto package = StringOrEmpty(
        vm, component.IsValid() ? CallAndroidMethod(vm, component, "getPackageName", "()Ljava/lang/String;").ref
                                : CallAndroidMethod(vm, intent, "getPackage", "()Ljava/lang/String;").ref);
    auto name = component.IsValid()
                    ? StringOrEmpty(vm, CallAndroidMethod(vm, component, "getClassName", "()Ljava/lang/String;").ref)
                    : StringOrEmpty(vm, CallAndroidMethod(vm, intent, "getAction", "()Ljava/lang/String;").ref);
    if (!IsGooglePlayPackage(package) && !name.starts_with("com.google.android.gms.") &&
        !name.starts_with("com.android.vending."))
        return;
    RecordGooglePlay(vm, "absent_service." + name);
    if (auto* logger = vm.Log())
        logger->Write(base::LogLevel::info, "runtime.android.google_play", "Play service not provided", {},
                      {{"service", name}}, {.mode = base::RateLimitMode::first_and_count});
}

dx::VmObjectRef CancelGooglePlayActivity(dx::Interpreter& vm, const Context& context,
                                         const DexVmAndroidContext::PendingIntentRecord& record,
                                         std::int32_t request_code) {
    const auto kind = record.play_activity.empty() ? std::string("play_activity") : record.play_activity;
    RecordGooglePlay(vm, "activity." + kind);
    if (auto* logger = vm.Log())
        logger->Write(
            base::LogLevel::info, "runtime.android.google_play", "user left Play activity", {},
            {{"kind", kind}, {"package", record.creator_package}, {"request_code", std::to_string(request_code)}},
            {.mode = base::RateLimitMode::first_and_count});
    if (kind == kPlayMarketPurchase)
        SendMarketBillingResponse(vm, context, record.play_request_id, kBillingUserCanceled);
    if (kind != kPlayBillingPurchase) return dx::VmObjectRef{};
    // Play finishes its IAB v3 purchase screen with RESULT_CANCELED and RESPONSE_CODE 1 when the user backs out.
    const auto data = NewPlatformObject(vm, "Landroid/content/Intent;", "()V", {});
    const auto root = vm.ProtectReferences(std::array{data});
    Invoke(vm, data, "putExtra", "(Ljava/lang/String;I)Landroid/content/Intent;",
           {dx::VmValue::Ref(vm.NewStringUtf8("RESPONSE_CODE")), dx::VmValue::Int(kBillingUserCanceled)});
    return data;
}

Decl Declare_local_AdvertisingIdService_Class(const Context&) {
    auto builder =
        dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalAdvertisingIdService;", "Landroid/os/Binder;");
    builder.VirtualMethod("onTransact", kBinderTransactSignature, [](dx::IntrinsicContext& call) {
        const auto transaction = call.arguments[0].AsInt();
        if (transaction != 1 && transaction != 2 && transaction != 6)
            return RefuseTransaction(call, kAdvertisingIdDescriptor);
        auto& vm = call.vm;
        const auto data = dx::IntrinsicCall(call).NonNullRef(1, "data");
        const auto reply = dx::IntrinsicCall(call).NonNullRef(2, "reply");
        static_cast<void>(CallAndroidMethod(vm, data, "enforceInterface", "(Ljava/lang/String;)V",
                                            {dx::VmValue::Ref(vm.NewStringUtf8(kAdvertisingIdDescriptor))}));
        // The client supplies a boolean to transaction 2; it does not mutate device state.
        if (transaction == 2) static_cast<void>(CallAndroidMethod(vm, data, "readInt", "()I"));
        static_cast<void>(CallAndroidMethod(vm, reply, "writeNoException", "()V"));
        if (transaction == 1)
            static_cast<void>(
                CallAndroidMethod(vm, reply, "writeString", "(Ljava/lang/String;)V",
                                  {dx::VmValue::Ref(vm.NewStringUtf8("00000000-0000-0000-0000-000000000000"))}));
        else
            static_cast<void>(
                CallAndroidMethod(vm, reply, "writeInt", "(I)V", {dx::VmValue::Int(transaction == 2 ? 1 : 0)}));
        return dx::VmValue::Int(1);
    });
    return std::move(builder).Build();
}

namespace {

using GmsConnectionAnswer = void (*)(dx::Interpreter&, const Context&, dx::VmObjectRef parcel);

// Sends one transaction to a Binder of the client library, which implements a Google Play services callback AIDL.
template <typename WriteArguments>
void CallGmsCallback(dx::Interpreter& vm, dx::VmObjectRef callback, const char* descriptor, std::int32_t transaction,
                     WriteArguments&& write_arguments) {
    const auto request = ObtainParcel(vm);
    const auto request_root = vm.ProtectReferences(std::array{request});
    const auto response = ObtainParcel(vm);
    const auto response_root = vm.ProtectReferences(std::array{response});
    Invoke(vm, request, "writeInterfaceToken", "(Ljava/lang/String;)V",
           {dx::VmValue::Ref(vm.NewStringUtf8(descriptor))});
    write_arguments(request);
    Invoke(vm, callback, "transact", kBinderTransactSignature,
           {dx::VmValue::Int(transaction), dx::VmValue::Ref(request), dx::VmValue::Ref(response), dx::VmValue::Int(0)});
    Invoke(vm, request, "recycle", "()V");
    Invoke(vm, response, "recycle", "()V");
}

void WriteInt(dx::Interpreter& vm, dx::VmObjectRef parcel, std::int32_t value) {
    Invoke(vm, parcel, "writeInt", "(I)V", {dx::VmValue::Int(value)});
}

void WriteBinder(dx::Interpreter& vm, dx::VmObjectRef parcel, dx::VmObjectRef binder) {
    Invoke(vm, parcel, "writeStrongBinder", "(Landroid/os/IBinder;)V", {dx::VmValue::Ref(binder)});
}

std::int32_t ReadInt(dx::Interpreter& vm, dx::VmObjectRef parcel) {
    return CallAndroidMethod(vm, parcel, "readInt", "()I").AsInt();
}

dx::VmObjectRef ReadBinder(dx::Interpreter& vm, dx::VmObjectRef parcel) {
    return CallAndroidMethod(vm, parcel, "readStrongBinder", "()Landroid/os/IBinder;").ref;
}

void AnswerSignInRequired(dx::Interpreter& vm, const Context& context, dx::VmObjectRef parcel) {
    constexpr std::int32_t kSignInRequired = 4;
    const auto pending = NewGooglePlayActivityIntent(vm, context, kGooglePlayServicesPackage,
                                                     kGooglePlayServicesSignInActivity, kPlayServicesSignIn);
    const auto pending_root = vm.ProtectReferences(std::array{pending});
    const auto bundle = NewPlatformObject(vm, "Landroid/os/Bundle;", "()V", {});
    const auto bundle_root = vm.ProtectReferences(std::array{bundle});
    PutBundleParcelable(vm, bundle, "pendingIntent", pending);
    WriteInt(vm, parcel, kSignInRequired);
    WriteBinder(vm, parcel, dx::VmObjectRef{});
    WriteBundleReply(vm, parcel, bundle);
    RecordGooglePlay(vm, "gms.sign_in_required");
    if (auto* logger = vm.Log())
        logger->Write(base::LogLevel::info, "runtime.android.google_play", "Play services sign-in required", {},
                      {{"status", "SIGN_IN_REQUIRED"}}, {.mode = base::RateLimitMode::first_and_count});
}

void AnswerLocationConnected(dx::Interpreter& vm, const Context&, dx::VmObjectRef parcel) {
    constexpr std::int32_t kSuccess = 0;
    const auto service = ConstructLocalBinder(vm, kGmsLocationService, kGmsLocationDescriptor);
    const auto service_root = vm.ProtectReferences(std::array{service});
    WriteInt(vm, parcel, kSuccess);
    WriteBinder(vm, parcel, service);
    WriteInt(vm, parcel, 0);  // no resolution Bundle
    RecordGooglePlay(vm, "gms.location_connected");
}

Decl DeclareGmsServiceBroker(const Context& context, const char* type, GmsConnectionAnswer answer) {
    auto builder = dx::IntrinsicClassBuilder::Class(type, "Landroid/os/Binder;");
    builder.VirtualMethod("onTransact", kBinderTransactSignature, [context, answer](dx::IntrinsicContext& call) {
        // Every broker method, from the per-API calls of 2014 clients to getService (46), starts with the
        // IGmsCallbacks binder; the remaining request arguments do not change the answer.
        const auto transaction = call.arguments[0].AsInt();
        if (transaction < 1 || transaction > kLastCallTransaction) return CallBinderOnTransact(call);
        auto& vm = call.vm;
        const auto data = dx::IntrinsicCall(call).NonNullRef(1, "data");
        const auto reply = dx::IntrinsicCall(call).NonNullRef(2, "reply");
        Invoke(vm, data, "enforceInterface", "(Ljava/lang/String;)V",
               {dx::VmValue::Ref(vm.NewStringUtf8(kGmsServiceBrokerDescriptor))});
        const auto callbacks = ReadBinder(vm, data);
        if (!callbacks.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "callbacks == null"};
        const auto callbacks_root = vm.ProtectReferences(std::array{callbacks});
        Invoke(vm, reply, "writeNoException", "()V");
        // IGmsCallbacks.onPostInitComplete(int statusCode, IBinder service, Bundle resolution).
        CallGmsCallback(vm, callbacks, kGmsCallbacksDescriptor, 1,
                        [&](dx::VmObjectRef parcel) { answer(vm, context, parcel); });
        return dx::VmValue::Int(1);
    });
    return std::move(builder).Build();
}

// SafeParcelable wire format: every object and field starts with id | size << 16, or with id | 0xffff0000
// followed by the size when it needs 32 bits. An object is a field with the id kSafeParcelObject.
constexpr std::int32_t kSafeParcelObject = 0x4f45;

struct SafeParcelField final {
    std::int32_t id, begin, end;
};

SafeParcelField ReadSafeParcelField(dx::Interpreter& vm, dx::VmObjectRef parcel) {
    const auto header = static_cast<std::uint32_t>(ReadInt(vm, parcel));
    const auto size = (header >> 16U) == 0xffffU ? ReadInt(vm, parcel) : static_cast<std::int32_t>(header >> 16U);
    const auto begin = CallAndroidMethod(vm, parcel, "dataPosition", "()I").AsInt();
    const auto available = CallAndroidMethod(vm, parcel, "dataAvail", "()I").AsInt();
    if (size < 0 || size > available)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "malformed SafeParcelable"};
    return {static_cast<std::int32_t>(header & 0xffffU), begin, begin + size};
}

void SetPosition(dx::Interpreter& vm, dx::VmObjectRef parcel, std::int32_t position) {
    Invoke(vm, parcel, "setDataPosition", "(I)V", {dx::VmValue::Int(position)});
}

// Reads a nullable SafeParcelable argument and returns its Binder field `id`, or null; id 0 only skips it.
dx::VmObjectRef ReadSafeParcelBinder(dx::Interpreter& vm, dx::VmObjectRef parcel, std::int32_t id) {
    dx::VmObjectRef binder;
    if (ReadInt(vm, parcel) == 0) return binder;
    const auto object = ReadSafeParcelField(vm, parcel);
    if (object.id != kSafeParcelObject)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "malformed SafeParcelable"};
    for (auto position = object.begin; id != 0 && position < object.end;) {
        const auto field = ReadSafeParcelField(vm, parcel);
        if (field.id == id && field.end > field.begin) binder = ReadBinder(vm, parcel);
        position = field.end;
        SetPosition(vm, parcel, position);
    }
    SetPosition(vm, parcel, object.end);
    return binder;
}

// A nullable PendingIntent argument is a flag followed by its IIntentSender Binder.
dx::VmObjectRef ReadPendingIntentBinder(dx::Interpreter& vm, dx::VmObjectRef parcel) {
    return ReadInt(vm, parcel) != 0 ? ReadBinder(vm, parcel) : dx::VmObjectRef{};
}

// IFusedLocationProviderCallback.onFusedLocationProviderResult(FusedLocationProviderResult{1: Status}).
void AnswerFusedCallback(dx::Interpreter& vm, dx::VmObjectRef callback) {
    if (!callback.IsValid()) return;
    const auto root = vm.ProtectReferences(std::array{callback});
    CallGmsCallback(vm, callback, "com.google.android.gms.location.internal.IFusedLocationProviderCallback", 1,
                    [&](dx::VmObjectRef parcel) {
                        constexpr std::int32_t kIntField = 4 << 16;
                        constexpr std::int32_t kStatusBytes = 16, kHeaderBytes = 4;
                        // Status{1: statusCode SUCCESS, 1000: versionCode 1}
                        for (const auto word :
                             {1, kSafeParcelObject | (kStatusBytes + 2 * kHeaderBytes) << 16,
                              1 | (kStatusBytes + kHeaderBytes) << 16, kSafeParcelObject | kStatusBytes << 16,
                              1 | kIntField, 0, 1000 | kIntField, 1})
                            WriteInt(vm, parcel, word);
                    });
}

// IGeofencerCallbacks: 1 onAddGeofencesResult and 2 onRemoveGeofencesByRequestIdsResult take (int, String[]),
// 3 onRemoveGeofencesByPendingIntentResult takes (int, PendingIntent).
void AnswerGeofencesUnavailable(dx::Interpreter& vm, dx::VmObjectRef callback, std::int32_t transaction,
                                dx::VmObjectRef sender) {
    if (!callback.IsValid()) return;
    constexpr std::int32_t kGeofenceNotAvailable = 1000;  // LocationStatusCodes
    const auto roots = vm.ProtectReferences(std::array{callback, sender});
    CallGmsCallback(vm, callback, "com.google.android.gms.location.internal.IGeofencerCallbacks", transaction,
                    [&](dx::VmObjectRef parcel) {
                        WriteInt(vm, parcel, kGeofenceNotAvailable);
                        // No request id was added or removed: an empty String[], or the caller's PendingIntent.
                        WriteInt(vm, parcel, sender.IsValid() ? 1 : 0);
                        if (sender.IsValid()) WriteBinder(vm, parcel, sender);
                    });
}

}  // namespace

Decl Declare_local_GmsServiceBroker_Class(const Context& context) {
    return DeclareGmsServiceBroker(context, kGmsServiceBroker, AnswerSignInRequired);
}

Decl Declare_local_GmsLocationBroker_Class(const Context& context) {
    return DeclareGmsServiceBroker(context, kGmsLocationBroker, AnswerLocationConnected);
}

// Play services with location turned off: requests are accepted, but no location, activity or geofence event
// ever follows, so nothing is retained. Transaction numbers are the same in client libraries from 2013 to 2020.
Decl Declare_local_GmsLocationService_Class(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class(kGmsLocationService, "Landroid/os/Binder;");
    builder.VirtualMethod("onTransact", kBinderTransactSignature, [](dx::IntrinsicContext& call) {
        const auto transaction = call.arguments[0].AsInt();
        if (transaction < 1 || transaction > kLastCallTransaction) return CallBinderOnTransact(call);
        auto& vm = call.vm;
        const auto data = dx::IntrinsicCall(call).NonNullRef(1, "data");
        const auto reply = dx::IntrinsicCall(call).NonNullRef(2, "reply");
        Invoke(vm, data, "enforceInterface", "(Ljava/lang/String;)V",
               {dx::VmValue::Ref(vm.NewStringUtf8(kGmsLocationDescriptor))});
        const auto accept = [&] { Invoke(vm, reply, "writeNoException", "()V"); };
        switch (transaction) {
        case 1:     // addGeofences(List<ParcelableGeofence>, PendingIntent, IGeofencerCallbacks, String)
        case 57: {  // addGeofences(GeofencingRequest, PendingIntent, IGeofencerCallbacks)
            const auto count = transaction == 1 ? ReadInt(vm, data) : 1;
            for (std::int32_t index = 0; index < count; ++index)
                static_cast<void>(ReadSafeParcelBinder(vm, data, 0));
            static_cast<void>(ReadPendingIntentBinder(vm, data));
            const auto callback = ReadBinder(vm, data);
            accept();
            AnswerGeofencesUnavailable(vm, callback, 1, dx::VmObjectRef{});
            break;
        }
        case 2: {  // removeGeofences(PendingIntent, IGeofencerCallbacks, String)
            const auto sender = ReadPendingIntentBinder(vm, data);
            const auto sender_root = vm.ProtectReferences(std::array{sender});
            const auto callback = ReadBinder(vm, data);
            accept();
            AnswerGeofencesUnavailable(vm, callback, 3, sender);
            break;
        }
        case 3: {  // removeGeofences(String[], IGeofencerCallbacks, String)
            Invoke(vm, data, "createStringArray", "()[Ljava/lang/String;");
            const auto callback = ReadBinder(vm, data);
            accept();
            AnswerGeofencesUnavailable(vm, callback, 2, dx::VmObjectRef{});
            break;
        }
        case 5:   // requestActivityUpdates
        case 6:   // removeActivityUpdates
        case 8:   // requestLocationUpdates: 8, 20 and 52 with a listener, 9 and 53 with a PendingIntent
        case 9:   //
        case 20:  //
        case 52:  //
        case 53:  //
        case 10:  // removeLocationUpdates(ILocationListener)
        case 11:  // removeLocationUpdates(PendingIntent)
            accept();
            break;
        case 7:   // getLastLocation()
        case 21:  // getLastLocation(String)
        case 34:  // getLocationAvailability(String)
        case 64:  // getLastActivity(String)
            accept();
            WriteInt(vm, reply, 0);
            break;
        case 59: {  // updateLocationRequest(LocationRequestUpdateData{6: IFusedLocationProviderCallback})
            const auto callback = ReadSafeParcelBinder(vm, data, 6);
            accept();
            AnswerFusedCallback(vm, callback);
            break;
        }
        case 67: {  // flushLocations(IFusedLocationProviderCallback)
            const auto callback = ReadBinder(vm, data);
            accept();
            AnswerFusedCallback(vm, callback);
            break;
        }
        default:
            if (auto* ledger = vm.Ledger())
                ledger->RecordUnimplemented("google_play.location." + std::to_string(transaction), 0);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                  "unsupported Play services location transaction " + std::to_string(transaction)};
        }
        RecordGooglePlay(vm, "location." + std::to_string(transaction));
        return dx::VmValue::Int(1);
    });
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics
