#include <doctest/doctest.h>
#include <array>
#include <memory>
#include <span>
#include <string>
#include "android_value_fixture.h"
#include "ogplay/base/encoding.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "runtime/integration/dexvm_android/shared.h"
#include "../interpreter_backends.h"

using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;
using ogplay::test::android_value::AndroidValueVm;

TEST_CASE("Local Play license verification accepts only this session's licensed responses") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        int listener_code = -1;
        std::string signed_data, signature;
        auto listener_decl = IntrinsicClassBuilder::Class("Ltest/LocalPlayLicenseListener;", "Landroid/os/Binder;");
        listener_decl.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
        listener_decl.VirtualMethod(
            "onTransact", "(ILandroid/os/Parcel;Landroid/os/Parcel;I)Z", [&](IntrinsicContext& call) {
                if (call.arguments[0].AsInt() != 1) return VmValue::Int(1);
                const auto data = call.arguments[1].ref;
                static_cast<void>(ogplay::runtime::android_intrinsics::CallAndroidMethod(
                    call.vm, data, "enforceInterface", "(Ljava/lang/String;)V",
                    {VmValue::Ref(call.vm.NewStringUtf8("com.android.vending.licensing.ILicenseResultListener"))}));
                listener_code =
                    ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readInt", "()I").AsInt();
                const auto first = ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readString",
                                                                                          "()Ljava/lang/String;")
                                       .ref;
                const auto second = ogplay::runtime::android_intrinsics::CallAndroidMethod(call.vm, data, "readString",
                                                                                           "()Ljava/lang/String;")
                                        .ref;
                signed_data = call.vm.StringUtf8(first);
                signature = call.vm.StringUtf8(second);
                return VmValue::Int(1);
            });
        AndroidValueVm f(backend, {std::move(listener_decl).Build()});
        f.context->package_name = "org.example.game";
        f.context->package_version_code = 42;
        const auto listener = f.New("Ltest/LocalPlayLicenseListener;");
        const auto listener_root = f.vm.ProtectReferences(std::array{listener});
        const auto check_license = [&](std::int64_t nonce) {
            listener_code = -1;
            const auto response = f.New(
                "Lorg/ogplay/framework/LocalPlayLicensingResponse;", "(Landroid/os/IBinder;JLjava/lang/String;)V",
                {VmValue::Ref(listener), VmValue::Long(nonce), VmValue::Ref(f.vm.NewStringUtf8("org.example.game"))});
            const auto response_root = f.vm.ProtectReferences(std::array{response});
            f.On(response, "run", "()V");
            CHECK(listener_code == f.context->play_license_response);
        };
        check_license(-7);
        CHECK(listener_code == 1);
        CHECK(f.context->local_play_licenses.empty());
        f.context->play_license_response = 0;
        check_license(1579380448);
        // System JCA follows the ROM provider into the host crypto seam.
        const auto generator =
            f.Static("Ljava/security/KeyPairGenerator;", "getInstance",
                     "(Ljava/lang/String;)Ljava/security/KeyPairGenerator;", {VmValue::Ref(f.vm.NewStringUtf8("RSA"))})
                .ref;
        const auto generator_root = f.vm.ProtectReferences(std::array{generator});
        f.On(generator, "initialize", "(I)V", {VmValue::Int(2048)});
        const auto pair = f.On(generator, "generateKeyPair", "()Ljava/security/KeyPair;").ref;
        const auto pair_root = f.vm.ProtectReferences(std::array{pair});
        const auto public_key = f.On(pair, "getPublic", "()Ljava/security/PublicKey;").ref;
        const auto key_root = f.vm.ProtectReferences(std::array{public_key});
        const auto verify = [&](const std::string& data, const std::string& encoded,
                                const char* algorithm = "SHA1withRSA", VmObjectRef key = VmObjectRef{}) {
            const auto verifier =
                f.Static("Ljava/security/Signature;", "getInstance", "(Ljava/lang/String;)Ljava/security/Signature;",
                         {VmValue::Ref(f.vm.NewStringUtf8(algorithm))})
                    .ref;
            const auto verifier_root = f.vm.ProtectReferences(std::array{verifier});
            f.On(verifier, "initVerify", "(Ljava/security/PublicKey;)V",
                 {VmValue::Ref(key.IsValid() ? key : public_key)});
            const auto input = f.Bytes("prefix" + data + "suffix");
            const auto decoded = ogplay::base::DecodeBase64(encoded);
            REQUIRE(decoded.has_value());
            const auto signature_bytes =
                f.Bytes(std::string(reinterpret_cast<const char*>(decoded->data()), decoded->size()));
            const auto inputs_root = f.vm.ProtectReferences(std::array{input, signature_bytes});
            const int half = static_cast<int>(data.size() / 2);
            f.On(verifier, "update", "([BII)V", {VmValue::Ref(input), VmValue::Int(6), VmValue::Int(half)});
            f.On(verifier, "update", "([BII)V",
                 {VmValue::Ref(input), VmValue::Int(6 + half), VmValue::Int(static_cast<int>(data.size()) - half)});
            return f.On(verifier, "verify", "([B)Z", {VmValue::Ref(signature_bytes)}).AsInt();
        };
        CHECK(f.context->local_play_licenses.empty());
        CHECK(verify(signed_data, signature) == 0);
        const auto unsigned_signature = signature;
        f.context->play_license_compat = true;
        CHECK(verify(signed_data, unsigned_signature) == 0);  // Enabling never registers old tokens.
        check_license(1579380448);
        REQUIRE(f.context->local_play_licenses.size() == 1);
        const auto local_data = signed_data, local_signature = signature;
        CHECK(verify(local_data, local_signature) == 1);
        CHECK(verify(local_data, local_signature) == 1);  // A response is reusable.
        CHECK(verify(local_data + "x", local_signature) == 0);
        CHECK(verify(local_data, local_signature, "SHA256withRSA") == 0);
        // Ordinary 2048-bit RSA/SHA-1 still reaches real verification while the
        // helper is enabled and the response registry is nonempty.
        const auto private_key = f.On(pair, "getPrivate", "()Ljava/security/PrivateKey;").ref;
        const auto private_root = f.vm.ProtectReferences(std::array{private_key});
        const auto signer =
            f.Static("Ljava/security/Signature;", "getInstance", "(Ljava/lang/String;)Ljava/security/Signature;",
                     {VmValue::Ref(f.vm.NewStringUtf8("SHA1withRSA"))})
                .ref;
        const auto signer_root = f.vm.ProtectReferences(std::array{signer});
        f.On(signer, "initSign", "(Ljava/security/PrivateKey;)V", {VmValue::Ref(private_key)});
        f.On(signer, "update", "([B)V", {VmValue::Ref(f.Bytes(local_data))});
        const auto genuine = f.On(signer, "sign", "()[B").ref;
        const auto genuine_root = f.vm.ProtectReferences(std::array{genuine});
        const auto genuine_bytes = f.BytesOf(genuine);
        const auto genuine_signature = ogplay::base::EncodeBase64(std::as_bytes(std::span(genuine_bytes)));
        CHECK(verify(local_data, genuine_signature) == 1);
        CHECK(verify(local_data + "x", genuine_signature) == 0);
        f.On(generator, "initialize", "(I)V", {VmValue::Int(1024)});
        const auto small_pair = f.On(generator, "generateKeyPair", "()Ljava/security/KeyPair;").ref;
        const auto small_pair_root = f.vm.ProtectReferences(std::array{small_pair});
        const auto small_key = f.On(small_pair, "getPublic", "()Ljava/security/PublicKey;").ref;
        const auto small_key_root = f.vm.ProtectReferences(std::array{small_key});
        CHECK(verify(local_data, local_signature, "SHA1withRSA", small_key) == 1);
        auto bad_signature = local_signature;
        bad_signature[0] = bad_signature[0] == 'A' ? 'B' : 'A';
        CHECK(verify(local_data, bad_signature) == 0);
        check_license(12345);
        CHECK(verify(signed_data, signature) == 1);
        CHECK(verify(local_data, local_signature) == 1);  // Multiple outstanding requests stay independent.
        CHECK(verify(local_data, signature) == 0);
        f.context->play_license_compat = false;
        CHECK(verify(local_data, local_signature) == 0);
        f.context->play_license_compat = true;
        f.context->google_play = false;
        CHECK(verify(local_data, local_signature) == 0);
        f.context->google_play = true;
        f.context->play_license_response = 1;
        check_license(7);
        CHECK(verify(signed_data, signature) == 0);
        CHECK(verify(local_data, local_signature) == 0);
        CHECK(f.context->local_play_licenses.size() == 2);

        f.context->play_license_response = 0x101;
        check_license(7);
        CHECK(signed_data.empty());
        CHECK(signature.empty());
        CHECK(verify(local_data, local_signature) == 0);
        f.context->play_license_response = 0;
        for (int i = 0; i < 64; ++i)
            check_license(i);
        CHECK(f.context->local_play_licenses.size() == 64);
        CHECK(verify(local_data, local_signature) == 0);
        CHECK(verify(signed_data, signature) == 1);
        const auto other = std::make_shared<DexVmAndroidContext>();
        other->play_license_compat = true;
        other->play_license_response = 0;
        const auto decoded = ogplay::base::DecodeBase64(signature);
        REQUIRE(decoded.has_value());
        CHECK_FALSE(AndroidCoreIntrinsicServices(other).local_license_sha1(*decoded).has_value());
        ShutdownLocalServices(*f.context);
        CHECK(f.context->local_play_licenses.empty());
        CHECK(verify(signed_data, signature) == 0);
    }
}
