#include "shared.h"
#include <string_view>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
VmValue Verify(Call& c) {
    const ErrorScope errors;
    const auto name = Text(c, c.arguments[3].ref, "algorithm == null");
    const EVP_MD* md{};
    int type = EVP_PKEY_EC;
    if (name == "SHA224withRSA") {
        type = EVP_PKEY_RSA;
        md = EVP_sha224();
    } else if (name == "SHA1withECDSA")
        md = EVP_sha1();
    else if (name == "SHA224withECDSA")
        md = EVP_sha224();
    else if (name == "SHA256withECDSA")
        md = EVP_sha256();
    else if (name == "SHA384withECDSA")
        md = EVP_sha384();
    else if (name == "SHA512withECDSA")
        md = EVP_sha512();
    Check(md != nullptr, "Ljava/security/NoSuchAlgorithmException;", "unsupported verification algorithm");
    auto bytes = Encoding(c, c.arguments[0].ref, "Ljava/security/InvalidKeyException;", true);
    const auto* cursor = bytes.data();
    Owned<EVP_PKEY, EVP_PKEY_free> key(d2i_PUBKEY(nullptr, &cursor, static_cast<long>(bytes.size())), EVP_PKEY_free);
    Check(key && cursor == bytes.data() + bytes.size() && EVP_PKEY_base_id(key.get()) == type,
          "Ljava/security/InvalidKeyException;", "invalid or incompatible public key SubjectPublicKeyInfo");
    if (!c.arguments[1].ref.IsValid() && !c.arguments[2].ref.IsValid()) return VmValue::Int(1);
    auto message = Encoding(c, c.arguments[1].ref, "Ljava/security/SignatureException;", true),
         signature = Encoding(c, c.arguments[2].ref, "Ljava/security/SignatureException;", true);
    Owned<EVP_MD_CTX, EVP_MD_CTX_free> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    Check(ctx && EVP_DigestInit_ex(ctx.get(), md, nullptr) == 1 &&
              EVP_DigestUpdate(ctx.get(), message.data(), message.size()) == 1,
          "Ljava/security/SignatureException;", "signature digest failed");
    int result = EVP_VerifyFinal(ctx.get(), signature.data(), static_cast<unsigned>(signature.size()), key.get());
    Check(result >= 0, "Ljava/security/SignatureException;", "signature verification failed");
    return VmValue::Int(result);
}

VmValue KeyStore(Call& c, std::string_view op) {
    const ErrorScope errors;
    if (op == "desEdeCbc") {
        auto key = Bytes(c, c.arguments[1].ref), iv = Bytes(c, c.arguments[2].ref);

        struct Wipe {
            std::vector<unsigned char>& a;

            ~Wipe() { OPENSSL_cleanse(a.data(), a.size()); }
        } wipe_key{key};

        Check(key.size() == 24 && iv.size() == 8, "Ljava/security/InvalidKeyException;",
              "3DES requires 24-byte key and 8-byte IV");
        const auto input = c.arguments[3].ref;
        Range(c, input, 0, 0);
        Check(c.vm.Model().ArrayLength(input) <= static_cast<int>(kMaxEncoding), "Ljava/lang/IllegalArgumentException;",
              "3DES input exceeds 1 MiB");
        auto source = Bytes(c, input);
        Wipe wipe_source{source};
        std::vector<unsigned char> output(source.size() + 8);
        Wipe wipe_output{output};
        Owned<EVP_CIPHER_CTX, EVP_CIPHER_CTX_free> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
        int first{}, last{};
        bool encrypt = c.arguments[0].AsInt() != 0;
        Check(ctx && EVP_CipherInit_ex(ctx.get(), EVP_des_ede3_cbc(), nullptr, key.data(), iv.data(), encrypt) == 1 &&
                  EVP_CipherUpdate(ctx.get(), output.data(), &first, source.data(), static_cast<int>(source.size())) ==
                      1 &&
                  EVP_CipherFinal_ex(ctx.get(), output.data() + first, &last) == 1,
              encrypt ? "Ljava/security/ProviderException;" : "Ljavax/crypto/BadPaddingException;",
              encrypt ? "3DES encryption failed" : "incorrect key password");
        return VmValue::Ref(ByteArray(c, std::span(output).first(static_cast<std::size_t>(first + last))));
    }
    if (op == "decodePrivateKey") {
        auto bytes = Encoding(c, c.arguments[0].ref, "Ljava/security/InvalidKeyException;", true);
        const auto* cursor = bytes.data();
        Owned<PKCS8_PRIV_KEY_INFO, ClearPkcs8> info(
            d2i_PKCS8_PRIV_KEY_INFO(nullptr, &cursor, static_cast<long>(bytes.size())), ClearPkcs8);
        auto* key = info && cursor == bytes.data() + bytes.size() ? EVP_PKCS82PKEY(info.get()) : nullptr;
        OPENSSL_cleanse(bytes.data(), bytes.size());
        Owned<EVP_PKEY, EVP_PKEY_free> owner(key, EVP_PKEY_free);
        Check(key && (EVP_PKEY_base_id(key) == EVP_PKEY_RSA || EVP_PKEY_base_id(key) == EVP_PKEY_EC),
              "Ljava/security/InvalidKeyException;", "invalid RSA/EC PKCS#8 private key");
        return VmValue::Long(PublishKey(c, owner.release(), true));
    }
    auto p = c.vm.Conscrypt().Get<Key>(c.arguments[0].AsLong(), "invalid private key token");
    Check(p->private_store, "Ljava/lang/IllegalStateException;", "invalid private key token");
    if (op == "privateKeyType") return VmValue::Int(EVP_PKEY_base_id(p->value));
    if (op == "encodePrivateKey") {
        auto bytes = EncodeKey(p->value, true);
        auto result = ByteArray(c, bytes);
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Ref(result);
    }
    c.vm.Conscrypt().Free<Key>(c.arguments[0].AsLong(), "invalid private key token");
    return VmValue::Void();
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
