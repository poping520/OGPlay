// API 19 JCA configuration and explicit guest OpenSSL/OS entropy boundaries.
#include "catalog.h"
#include "shared.h"
#include "conscrypt/shared.h"

namespace ogplay::runtime::dexvm::intrinsics {
namespace {
using namespace detail;
constexpr auto kNative = "Lcom/android/org/conscrypt/NativeCrypto;";
constexpr auto kTrustNative = "Lorg/ogplay/security/NativeTrust;";
constexpr auto kProvider = "Lcom/android/org/conscrypt/OpenSSLProvider;";

VmValue Direct(Interpreter& vm, const char* owner, const char* name, const char* signature, std::vector<VmValue> args) {
    const auto type = vm.Linker().FindClass(owner);
    if (!type) throw DexVmError(DexVmErrorReason::unresolved_reference, owner);
    const auto method = vm.Linker().FindDirectMethod(*type, name, signature);
    if (!method) throw DexVmError(DexVmErrorReason::unresolved_reference, name);
    const auto result = vm.Call(*method, args);
    if (result.exception.IsValid())
        throw VmJavaThrow{vm.Linker().Class(result.exception_class).descriptor, result.exception_message,
                          result.exception};
    return result.value;
}

VmObjectRef Construct(Interpreter& vm, const char* owner) {
    auto object = vm.NewIntrinsicInstance(owner);
    const auto roots = vm.ProtectReferences(std::array{object});
    Direct(vm, owner, "<init>", "()V", {VmValue::Ref(object)});
    return object;
}

void Put(Interpreter& vm, VmObjectRef object, const std::string& key, const std::string& value) {
    const auto k = vm.NewStringUtf8(key);
    const auto roots = vm.ProtectReferences(std::array{object, k});
    InvokeGuest(vm, object, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                {VmValue::Ref(k), VmValue::Ref(vm.NewStringUtf8(value))});
}

IntrinsicClassDecl Declare_java_security_Security_Overrides() {
    auto b = IntrinsicClassBuilder::Class("Ljava/security/Security;");
    b.MergesBootClass();
    b.ClassInitializer([](IntrinsicContext& c) {
        auto& vm = c.vm;
        const auto props = Construct(vm, "Ljava/util/Properties;");
        vm.SetIntrinsicStaticRef("Ljava/security/Security;", "secprops", "Ljava/util/Properties;", props);
        Put(vm, props, "security.provider.1", "com.android.org.conscrypt.OpenSSLProvider");
        Put(vm, props, "security.provider.2", "org.apache.harmony.security.provider.cert.DRLCertFactory");
        Put(vm, props, "security.provider.3", "com.android.org.bouncycastle.jce.provider.BouncyCastleProvider");
        Put(vm, props, "security.provider.4", "org.apache.harmony.security.provider.crypto.CryptoProvider");
        Put(vm, props, "security.provider.5", "org.ogplay.security.OgPlayJsseProvider");
        Put(vm, props, "keystore.type", "BKS");
        Put(vm, props, "ssl.TrustManagerFactory.algorithm", "PKIX");
        Put(vm, props, "ssl.KeyManagerFactory.algorithm", "PKIX");
        const auto door = Construct(vm, "Ljava/security/Security$SecurityDoor;");
        vm.SetIntrinsicStaticRef("Lorg/apache/harmony/security/fortress/Engine;", "door",
                                 "Lorg/apache/harmony/security/fortress/SecurityAccess;", door);
        return VmValue::Void();
    });
    return std::move(b).Build();
}

// API19's legacy provider is a configuration boundary. Its PRNG algorithm and
// all instance state remain in the original BootDex SPI; do not advertise the
// original provider's unsupported DSA services or change the default provider.
IntrinsicClassDecl Declare_org_apache_harmony_security_provider_crypto_CryptoProvider_Class() {
    auto b = IntrinsicClassBuilder::Class("Lorg/apache/harmony/security/provider/crypto/CryptoProvider;",
                                          "Ljava/security/Provider;", {}, kAccPublic | kAccFinal);
    b.Constructor("()V", [](IntrinsicContext& c) {
        auto& vm = c.vm;
        const auto name = vm.NewStringUtf8("Crypto");
        const auto roots = vm.ProtectReferences(std::array{name});
        Direct(vm, "Ljava/security/Provider;", "<init>", "(Ljava/lang/String;DLjava/lang/String;)V",
               {VmValue::Ref(c.receiver), VmValue::Ref(name), VmValue::Double(1.0),
                VmValue::Ref(vm.NewStringUtf8("OGPlay API19 Harmony SHA1PRNG subset"))});
        Put(vm, c.receiver, "SecureRandom.SHA1PRNG",
            "org.apache.harmony.security.provider.crypto.SHA1PRNG_SecureRandomImpl");
        Put(vm, c.receiver, "SecureRandom.SHA1PRNG ImplementedIn", "Software");
        return VmValue::Void();
    });
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_com_android_org_conscrypt_OpenSSLProvider_Overrides() {
    auto b = IntrinsicClassBuilder::Class(kProvider, "Ljava/security/Provider;");
    b.MergesBootClass();
    b.Constructor("()V", [](IntrinsicContext& c) {
        auto& vm = c.vm;
        const auto name = vm.NewStringUtf8("AndroidOpenSSL");
        const auto roots = vm.ProtectReferences(std::array{name});
        Direct(vm, "Ljava/security/Provider;", "<init>", "(Ljava/lang/String;DLjava/lang/String;)V",
               {VmValue::Ref(c.receiver), VmValue::Ref(name), VmValue::Double(1.0),
                VmValue::Ref(vm.NewStringUtf8("OGPlay API 19 host OpenSSL crypto and TLS"))});
        for (const auto* protocol : {"SSL", "SSLv3", "TLS", "TLSv1", "TLSv1.1", "TLSv1.2"})
            Put(vm, c.receiver, std::string("SSLContext.") + protocol, "com.android.org.conscrypt.OpenSSLContextImpl");
        Put(vm, c.receiver, "CertificateFactory.X509", "com.android.org.conscrypt.OpenSSLX509CertificateFactory");
        Put(vm, c.receiver, "Alg.Alias.CertificateFactory.X.509", "X509");
        Put(vm, c.receiver, "SSLContext.Default", "com.android.org.conscrypt.DefaultSSLContextImpl");
        for (const auto mode : {"ECB", "CBC", "CTR"}) {
            for (const auto padding : {"NoPadding", "PKCS5Padding"}) {
                if (std::string_view(mode) == "CTR" && std::string_view(padding) != "NoPadding") continue;
                Put(vm, c.receiver, std::string("Cipher.AES/") + mode + "/" + padding,
                    std::string("com.android.org.conscrypt.OpenSSLCipher$AES$") + mode + "$" + padding);
            }
        }
        Put(vm, c.receiver, "SecureRandom.SHA1PRNG", "com.android.org.conscrypt.OpenSSLRandom");
        Put(vm, c.receiver, "SecureRandom.SHA1PRNG ImplementedIn", "Software");
        Put(vm, c.receiver, "Mac.HmacSHA1", "com.android.org.conscrypt.OpenSSLMac$HmacSHA1");
        Put(vm, c.receiver, "Alg.Alias.Mac.1.2.840.113549.2.7", "HmacSHA1");
        Put(vm, c.receiver, "Alg.Alias.Mac.HMAC-SHA1", "HmacSHA1");
        Put(vm, c.receiver, "Alg.Alias.Mac.HMAC/SHA1", "HmacSHA1");
        // Match API 19 OpenSSLProvider names, aliases and OIDs.
        for (const auto& entry :
             std::array{std::array{"MD5", "MD5", "1.2.840.113549.2.5"}, std::array{"SHA-1", "SHA1", "1.3.14.3.2.26"},
                        std::array{"SHA-256", "SHA256", "2.16.840.1.101.3.4.2.1"},
                        std::array{"SHA-384", "SHA384", "2.16.840.1.101.3.4.2.2"},
                        std::array{"SHA-512", "SHA512", "2.16.840.1.101.3.4.2.3"}}) {
            Put(vm, c.receiver, std::string("MessageDigest.") + entry[0],
                std::string("com.android.org.conscrypt.OpenSSLMessageDigestJDK$") + entry[1]);
            if (std::string_view(entry[0]) != entry[1])
                Put(vm, c.receiver, std::string("Alg.Alias.MessageDigest.") + entry[1], entry[0]);
            Put(vm, c.receiver, std::string("Alg.Alias.MessageDigest.") + entry[2], entry[0]);
        }
        Put(vm, c.receiver, "Alg.Alias.MessageDigest.SHA", "SHA-1");
        constexpr std::pair<const char*, const char*> rsa_services[] = {
            {"KeyPairGenerator.RSA", "com.android.org.conscrypt.OpenSSLRSAKeyPairGenerator"},
            {"Alg.Alias.KeyPairGenerator.1.2.840.113549.1.1.1", "RSA"},
            {"KeyFactory.RSA", "com.android.org.conscrypt.OpenSSLRSAKeyFactory"},
            {"Alg.Alias.KeyFactory.1.2.840.113549.1.1.1", "RSA"},
            {"Signature.MD5WithRSA", "com.android.org.conscrypt.OpenSSLSignature$MD5RSA"},
            {"Alg.Alias.Signature.MD5WithRSAEncryption", "MD5WithRSA"},
            {"Alg.Alias.Signature.MD5/RSA", "MD5WithRSA"},
            {"Alg.Alias.Signature.1.2.840.113549.1.1.4", "MD5WithRSA"},
            {"Alg.Alias.Signature.1.2.840.113549.2.5with1.2.840.113549.1.1.1", "MD5WithRSA"},
            {"Signature.SHA1WithRSA", "com.android.org.conscrypt.OpenSSLSignature$SHA1RSA"},
            {"Alg.Alias.Signature.SHA1WithRSAEncryption", "SHA1WithRSA"},
            {"Alg.Alias.Signature.SHA1/RSA", "SHA1WithRSA"},
            {"Alg.Alias.Signature.SHA-1/RSA", "SHA1WithRSA"},
            {"Alg.Alias.Signature.1.2.840.113549.1.1.5", "SHA1WithRSA"},
            {"Alg.Alias.Signature.1.3.14.3.2.26with1.2.840.113549.1.1.1", "SHA1WithRSA"},
            {"Alg.Alias.Signature.1.3.14.3.2.26with1.2.840.113549.1.1.5", "SHA1WithRSA"},
            {"Alg.Alias.Signature.1.3.14.3.2.29", "SHA1WithRSA"},
            {"Signature.SHA256WithRSA", "com.android.org.conscrypt.OpenSSLSignature$SHA256RSA"},
            {"Alg.Alias.Signature.SHA256WithRSAEncryption", "SHA256WithRSA"},
            {"Alg.Alias.Signature.1.2.840.113549.1.1.11", "SHA256WithRSA"},
            {"Alg.Alias.Signature.2.16.840.1.101.3.4.2.1with1.2.840.113549.1.1.1", "SHA256WithRSA"},
            {"Alg.Alias.Signature.2.16.840.1.101.3.4.2.1with1.2.840.113549.1.1.11", "SHA256WithRSA"},
            {"Signature.SHA384WithRSA", "com.android.org.conscrypt.OpenSSLSignature$SHA384RSA"},
            {"Alg.Alias.Signature.SHA384WithRSAEncryption", "SHA384WithRSA"},
            {"Alg.Alias.Signature.1.2.840.113549.1.1.12", "SHA384WithRSA"},
            {"Alg.Alias.Signature.2.16.840.1.101.3.4.2.2with1.2.840.113549.1.1.1", "SHA384WithRSA"},
            {"Signature.SHA512WithRSA", "com.android.org.conscrypt.OpenSSLSignature$SHA512RSA"},
            {"Alg.Alias.Signature.SHA512WithRSAEncryption", "SHA512WithRSA"},
            {"Alg.Alias.Signature.1.2.840.113549.1.1.13", "SHA512WithRSA"},
            {"Alg.Alias.Signature.2.16.840.1.101.3.4.2.3with1.2.840.113549.1.1.1", "SHA512WithRSA"},
            {"Signature.NONEwithRSA", "com.android.org.conscrypt.OpenSSLSignatureRawRSA"},
            {"Cipher.RSA/ECB/NoPadding", "com.android.org.conscrypt.OpenSSLCipherRSA$Raw"},
            {"Alg.Alias.Cipher.RSA/None/NoPadding", "RSA/ECB/NoPadding"},
            {"Cipher.RSA/ECB/PKCS1Padding", "com.android.org.conscrypt.OpenSSLCipherRSA$PKCS1"},
            {"Alg.Alias.Cipher.RSA/None/PKCS1Padding", "RSA/ECB/PKCS1Padding"},
            {"Alg.Alias.Signature.OID.1.2.840.113549.1.1.5", "SHA1WithRSA"},
            {"Alg.Alias.Signature.OID.1.2.840.113549.1.1.11", "SHA256WithRSA"},
            {"Alg.Alias.Signature.OID.1.2.840.113549.1.1.12", "SHA384WithRSA"},
            {"Alg.Alias.Signature.OID.1.2.840.113549.1.1.13", "SHA512WithRSA"},
        };
        for (const auto& [key, value] : rsa_services)
            Put(vm, c.receiver, key, value);
        return VmValue::Void();
    });
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_com_android_org_conscrypt_OpenSSLCipherContext_Overrides() {
    auto b = IntrinsicClassBuilder::Class("Lcom/android/org/conscrypt/OpenSSLCipherContext;");
    b.MergesBootClass();
    const auto field = b.BoundInstanceField("context", "J", kAccPrivate | kAccFinal);
    b.Constructor(
        "(J)V",
        [field](IntrinsicContext& c) {
            IntrinsicCall call(c);
            const auto token = call.Long(0);
            if (token == 0) throw VmJavaThrow{"Ljava/lang/NullPointerException;", "ctx == 0"};
            call.SetLong(field, token);
            const auto native = c.vm.Linker().FindClass(kNative);
            const auto cleanup = c.vm.Linker().FindDirectMethod(*native, "EVP_CIPHER_CTX_cleanup", "(J)V");
            c.vm.TrackGuestNativeResource(c.receiver, *cleanup, token);
            return VmValue::Void();
        },
        0);
    return std::move(b).Build();
}

[[nodiscard]] VmObjectRef InstanceRefField(Interpreter& vm, VmObjectRef object, const char* name,
                                           const char* descriptor) {
    if (!object.IsValid() || vm.Model().Kind(object) != VmObjectKind::vm_instance) {
        return VmObjectRef{};
    }
    const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(object), name, descriptor);
    if (!field) return VmObjectRef{};
    const auto& linked = vm.Linker().Field(*field);
    const auto slots = vm.Model().InstanceSlots(object);
    if (!linked.is_ref || linked.slot >= slots.size()) return VmObjectRef{};
    return VmObjectRef(slots[linked.slot].bits);
}

bool SetInstanceRefField(Interpreter& vm, VmObjectRef object, const char* name, const char* descriptor,
                         VmObjectRef value) {
    if (!object.IsValid() || vm.Model().Kind(object) != VmObjectKind::vm_instance) return false;
    const auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(object), name, descriptor);
    if (!field) return false;
    const auto& linked = vm.Linker().Field(*field);
    auto slots = vm.Model().InstanceSlots(object);
    if (!linked.is_ref || linked.slot >= slots.size()) return false;
    slots[linked.slot] = {value.Value(), SlotTag::ref};
    return true;
}

[[nodiscard]] VmObjectRef CopyByteArray(Interpreter& vm, VmObjectRef source) {
    if (!source.IsValid()) return VmObjectRef{};
    const auto length = vm.Model().ArrayLength(source);
    auto copy = vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte, length);
    if (length > 0) {
        vm.Model().WriteByteRegion(copy, 0, vm.Model().ReadByteRegion(source, 0, length));
    }
    return copy;
}

// Harmony X509CertImpl.getEncoded clones a cached DER. Nested invokevirtual of that
// clone returns a different array than a top-level Call; copy the ASN.1 encoding
// field through the object model instead.
[[nodiscard]] VmObjectRef CopyCertEncoding(Interpreter& vm, VmObjectRef cert) {
    const auto pinned = vm.ProtectReferences(std::array{cert});
    if (vm.Linker().Class(vm.Model().ObjectClass(cert)).descriptor !=
        "Lorg/apache/harmony/security/provider/cert/X509CertImpl;") {
        auto encoding = InvokeGuest(vm, cert, "getEncoded", "()[B").ref;
        auto keep = vm.ProtectReferences(std::array{encoding});
        if (!encoding.IsValid())
            throw VmJavaThrow{"Ljava/security/cert/CertificateException;", "certificate encoding is missing"};
        return CopyByteArray(vm, encoding);
    }
    auto encoding = InstanceRefField(vm, cert, "encoding", "[B");
    if (!encoding.IsValid()) {
        const auto inner = InstanceRefField(vm, cert, "certificate", "Lorg/apache/harmony/security/x509/Certificate;");
        encoding = InstanceRefField(vm, inner, "encoding", "[B");
        if (!encoding.IsValid() && inner.IsValid()) {
            encoding = InvokeGuest(vm, inner, "getEncoded", "()[B").ref;
        }
    }
    if (!encoding.IsValid()) encoding = InvokeGuest(vm, cert, "getEncoded", "()[B").ref;
    const auto copy = CopyByteArray(vm, encoding);
    const auto keep = vm.ProtectReferences(std::array{cert, encoding, copy});
    if (!copy.IsValid()) {
        throw VmJavaThrow{"Ljava/security/cert/CertificateException;", "certificate encoding is missing"};
    }
    // Harmony's ASN.1 decoder/cache may retain a shared input encoding.  Pin a
    // certificate-owned snapshot on first boundary crossing so later decodes
    // cannot change the DER observed by TrustManager.
    static_cast<void>(SetInstanceRefField(vm, cert, "encoding", "[B", copy));
    return CopyByteArray(vm, copy);
}

IntrinsicClassDecl Declare_org_ogplay_security_NativeTrust_Overrides() {
    auto b = IntrinsicClassBuilder::Class(kTrustNative);
    b.MergesBootClass();
    b.StaticMethod(
        "subjectHashOld", "([B)I", [](IntrinsicContext& c) { return conscrypt::Trust(c, "subjectHashOld"); },
        kAccStatic | kAccNative);
    b.StaticMethod(
        "verifyPath", "([B[B[BLjava/lang/String;)Z",
        [](IntrinsicContext& c) { return conscrypt::Trust(c, "verifyPath"); }, kAccStatic | kAccNative);
    b.StaticMethod("encodedCopy", "(Ljava/security/cert/X509Certificate;)[B", [](IntrinsicContext& c) {
        return VmValue::Ref(CopyCertEncoding(c.vm, IntrinsicCall(c).NonNullRef(0, "certificate")));
    });
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_com_android_org_conscrypt_NativeCrypto_Natives(const CoreIntrinsicServices& services) {
    auto b = IntrinsicClassBuilder::Class(kNative);
    b.MergesBootClass();
    conscrypt::AddRand(b);
    conscrypt::AddEvp(b);
    conscrypt::AddRsa(b, services);
    conscrypt::AddX509(b);
    conscrypt::AddSsl(b);
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_org_ogplay_security_HostX509TrustManager_Natives() {
    auto b = IntrinsicClassBuilder::Class("Lorg/ogplay/security/HostX509TrustManager;");
    b.MergesBootClass();
    b.StaticMethod(
        "verifyServer", "([B)V", [](IntrinsicContext& c) { return conscrypt::Trust(c, "verifyServer"); },
        kAccStatic | kAccNative);
    return std::move(b).Build();
}
}  // namespace

void AppendJavaCrypto(std::vector<IntrinsicClassDecl>& catalog, const CoreIntrinsicServices& services) {
    catalog.push_back(Declare_java_security_Security_Overrides());
    catalog.push_back(Declare_com_android_org_conscrypt_OpenSSLProvider_Overrides());
    catalog.push_back(Declare_org_apache_harmony_security_provider_crypto_CryptoProvider_Class());
    catalog.push_back(Declare_com_android_org_conscrypt_NativeCrypto_Natives(services));
    catalog.push_back(Declare_org_ogplay_security_NativeTrust_Overrides());
    catalog.push_back(Declare_org_ogplay_security_HostX509TrustManager_Natives());
    catalog.push_back(Declare_com_android_org_conscrypt_OpenSSLCipherContext_Overrides());
}
}  // namespace ogplay::runtime::dexvm::intrinsics
