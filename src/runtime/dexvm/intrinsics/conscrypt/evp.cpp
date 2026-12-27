#include "shared.h"
#include <cctype>
#include <algorithm>
#include <openssl/provider.h>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
struct Cipher final : ConscryptRuntime::Resource {
    EVP_CIPHER_CTX* value{EVP_CIPHER_CTX_new()};
    const EVP_CIPHER* algorithm{};
    int buffered{};
    bool keyed{};
    std::array<unsigned char, EVP_MAX_IV_LENGTH> original_iv{};

    ~Cipher() override {
        EVP_CIPHER_CTX_free(value);
        OPENSSL_cleanse(original_iv.data(), original_iv.size());
    }
};

struct CipherAlgorithm final : ConscryptRuntime::Resource {
    const EVP_CIPHER* value;

    explicit CipherAlgorithm(const EVP_CIPHER* cipher) : value(cipher) {}
};

// Keep legacy algorithms out of the default library context used by TLS.
const EVP_CIPHER* Rc4() {
    struct LegacyRc4 {
        Owned<OSSL_LIB_CTX, OSSL_LIB_CTX_free> context{OSSL_LIB_CTX_new(), OSSL_LIB_CTX_free};
        Owned<OSSL_PROVIDER, OSSL_PROVIDER_unload> provider{
            context ? OSSL_PROVIDER_load(context.get(), "legacy") : nullptr, OSSL_PROVIDER_unload};
        Owned<EVP_CIPHER, EVP_CIPHER_free> cipher{
            provider ? EVP_CIPHER_fetch(context.get(), "RC4", "provider=legacy") : nullptr, EVP_CIPHER_free};
    };

    static const LegacyRc4 rc4;
    Check(rc4.cipher != nullptr, "Ljava/security/ProviderException;", "RC4 initialization failed");
    return rc4.cipher.get();
}

struct DigestAlgorithm final : ConscryptRuntime::Resource {
    int id;

    explicit DigestAlgorithm(int n) : id(n) {}
};

const EVP_CIPHER* Algorithm(Call& c, std::int64_t token) {
    return c.vm.Conscrypt().Get<CipherAlgorithm>(token, "invalid cipher algorithm token")->value;
}

const EVP_MD* Md(Call& c, std::int64_t token) {
    token = c.vm.Conscrypt().Get<DigestAlgorithm>(token, "unsupported digest algorithm token")->id;
    switch (token) {
    case 1: return EVP_md5();
    case 2: return EVP_sha1();
    case 3: return EVP_sha256();
    case 4: return EVP_sha384();
    case 5: return EVP_sha512();
    case 6: return EVP_sha224();
    default: Fail("Ljava/lang/IllegalArgumentException;", "unsupported digest algorithm token");
    }
}

std::shared_ptr<Cipher> CipherContext(Call& c, bool ready = false) {
    auto p = c.vm.Conscrypt().Get<Cipher>(c.arguments[0].AsLong(), "invalid cipher context token");
    if (ready && !p->algorithm) Fail("Ljava/lang/IllegalStateException;", "cipher context is not initialized");
    return p;
}

std::shared_ptr<Digest> DigestContext(Call& c) {
    return c.vm.Conscrypt().Get<Digest>(c.arguments[0].AsLong(), "invalid digest context token");
}

void DigestUpdate(Call& c, Digest& p, VmObjectRef input, int offset, int count) {
    Range(c, input, offset, count);
    if (p.kind == Digest::Kind::mac && !p.initialized)
        Fail("Ljava/lang/IllegalStateException;", "HMAC is not initialized");
    while (count) {
        const int n = std::min(count, 65536);
        auto bytes = c.vm.Model().ReadByteRegion(input, offset, n);
        const bool ok = p.kind == Digest::Kind::mac ? EVP_DigestSignUpdate(p.value, bytes.data(), bytes.size()) == 1
                                                    : EVP_DigestUpdate(p.value, bytes.data(), bytes.size()) == 1;
        OPENSSL_cleanse(bytes.data(), bytes.size());
        Check(ok, "Ljava/security/ProviderException;", "EVP digest update failed");
        count -= n;
        offset += n;
    }
}
}  // namespace

void AddEvp(Builder& b) {
    Bind(b, "EVP_get_cipherbyname", "(Ljava/lang/String;)J", [](Call& c) {
        const auto name = Text(c, c.arguments[0].ref, "cipher name == null");
        constexpr std::array names{"aes-128-ecb",  "aes-192-ecb",  "aes-256-ecb",  "aes-128-cbc", "aes-192-cbc",
                                   "aes-256-cbc",  "aes-128-ctr",  "aes-192-ctr",  "aes-256-ctr", "aes-128-cfb",
                                   "aes-192-cfb",  "aes-256-cfb",  "aes-128-ofb",  "aes-192-ofb", "aes-256-ofb",
                                   "des-ede",      "des-ede-cbc",  "des-ede-cfb",  "des-ede-ofb", "des-ede3",
                                   "des-ede3-cbc", "des-ede3-cfb", "des-ede3-ofb", "rc4"};
        if (std::find(names.begin(), names.end(), name) == names.end()) return VmValue::Long(0);
        const auto* cipher = name == "rc4" ? Rc4() : EVP_get_cipherbyname(name.c_str());
        Check(cipher != nullptr, "Ljava/security/ProviderException;", "EVP cipher lookup failed");
        return VmValue::Long(c.vm.Conscrypt().Intern("cipher:" + name, std::make_shared<CipherAlgorithm>(cipher)));
    });
    Bind(b, "EVP_CIPHER_CTX_new", "()J", [](Call& c) {
        auto p = std::make_shared<Cipher>();
        Check(p->value != nullptr, "Ljava/lang/OutOfMemoryError;", "EVP cipher context");
        return VmValue::Long(c.vm.Conscrypt().Add(p));
    });
    Bind(b, "EVP_CIPHER_CTX_cleanup", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Cipher>(c.arguments[0].AsLong(), "invalid cipher context token");
        return VmValue::Void();
    });
    Bind(b, "EVP_CipherInit_ex", "(JJ[B[BZ)V", [](Call& c) {
        auto p = CipherContext(c);
        const auto algorithm = c.arguments[1].AsLong();
        const auto* cipher = algorithm ? Algorithm(c, algorithm) : nullptr;
        const auto* selected = cipher ? cipher : p->algorithm;
        if (!selected) Fail("Ljava/lang/IllegalStateException;", "cipher context is not initialized");
        const auto key = c.arguments[2].ref, iv = c.arguments[3].ref;
        const int iv_length = EVP_CIPHER_get_iv_length(selected);
        const bool rc4 = EVP_CIPHER_get_nid(selected) == NID_rc4;
        if (cipher && ((!key.IsValid() && !rc4) || (iv_length && !iv.IsValid())))
            Fail("Ljava/security/InvalidAlgorithmParameterException;", "initial cipher key or IV is missing");
        if (!cipher && !key.IsValid() && !iv.IsValid() && rc4 && p->keyed)
            return VmValue::Void();  // API 19 continues the RC4 keystream across doFinal.
        auto k = key.IsValid() ? Bytes(c, key) : std::vector<unsigned char>{};
        auto v = iv.IsValid() ? Bytes(c, iv) : std::vector<unsigned char>{};
        struct Wipe {
            std::vector<unsigned char>& v;
            ~Wipe() { OPENSSL_cleanse(v.data(), v.size()); }
        } wipe{k};
        const int key_length = cipher ? EVP_CIPHER_get_key_length(cipher) : EVP_CIPHER_CTX_get_key_length(p->value);
        if (key.IsValid() && (key_length <= 0 || k.size() != static_cast<std::size_t>(key_length)))
            Fail("Ljava/security/InvalidKeyException;", "invalid cipher key length");
        if (iv_length < 0 || iv_length > EVP_MAX_IV_LENGTH ||
            (iv.IsValid() && v.size() != static_cast<std::size_t>(iv_length)))
            Fail("Ljava/security/InvalidAlgorithmParameterException;", "invalid cipher IV length");
        std::array<unsigned char, EVP_MAX_IV_LENGTH> advanced{};
        const unsigned char* init_iv = iv.IsValid() ? v.data() : nullptr;
        if (!iv.IsValid() && !cipher && iv_length) {
            // CBC, CFB and OFB restart with their original IV. CTR advances.
            if (EVP_CIPHER_get_mode(selected) == EVP_CIPH_CTR_MODE) {
                Check(EVP_CIPHER_CTX_get_updated_iv(p->value, advanced.data(), static_cast<std::size_t>(iv_length)) ==
                          1,
                      "Ljava/security/InvalidKeyException;", "CTR IV state");
                init_iv = advanced.data();
            } else {
                init_iv = p->original_iv.data();
            }
        }
        const bool keyed = key.IsValid() || (!cipher && p->keyed);
        p->keyed = false;
        Check(EVP_CipherInit_ex(p->value, cipher, nullptr, key.IsValid() ? k.data() : nullptr, init_iv,
                                c.arguments[4].AsInt() != 0) == 1,
              "Ljava/security/InvalidKeyException;", "EVP cipher initialization failed");
        if (iv.IsValid()) std::copy(v.begin(), v.end(), p->original_iv.begin());
        p->algorithm = selected;
        p->keyed = keyed;
        p->buffered = 0;
        return VmValue::Void();
    });
    Bind(b, "EVP_CIPHER_iv_length", "(J)I", [](Call& c) {
        auto* p = Algorithm(c, c.arguments[0].AsLong());
        Check(p != nullptr, "Ljava/lang/IllegalStateException;", "invalid cipher algorithm token");
        return VmValue::Int(EVP_CIPHER_get_iv_length(p));
    });
    Bind(b, "EVP_CIPHER_CTX_block_size", "(J)I",
         [](Call& c) { return VmValue::Int(EVP_CIPHER_CTX_get_block_size(CipherContext(c, true)->value)); });
    Bind(b, "get_EVP_CIPHER_CTX_buf_len", "(J)I",
         [](Call& c) { return VmValue::Int(CipherContext(c, true)->buffered); });
    Bind(b, "EVP_CIPHER_CTX_set_padding", "(JZ)V", [](Call& c) {
        auto p = CipherContext(c);
        Check(EVP_CIPHER_CTX_set_padding(p->value, c.arguments[1].AsInt() != 0) == 1,
              "Ljava/security/ProviderException;", "EVP cipher padding failed");
        return VmValue::Void();
    });
    Bind(b, "EVP_CIPHER_CTX_set_key_length", "(JI)V", [](Call& c) {
        auto p = CipherContext(c, true);
        int n = c.arguments[1].AsInt();
        Check(n > 0 && EVP_CIPHER_CTX_set_key_length(p->value, n) == 1, "Ljava/security/InvalidKeyException;",
              "invalid cipher key length");
        return VmValue::Void();
    });
    Bind(b, "EVP_CipherUpdate", "(J[BI[BII)I", [](Call& c) {
        auto p = CipherContext(c, true);
        Check(p->keyed, "Ljava/lang/IllegalStateException;", "cipher key is missing");
        auto out = c.arguments[1].ref, in = c.arguments[3].ref;
        const int off = c.arguments[2].AsInt(), inoff = c.arguments[4].AsInt(), n = c.arguments[5].AsInt();
        Range(c, in, inoff, n);
        Range(c, out, off, 0);
        if (n > 0x3fffffff) Fail("Ljava/lang/OutOfMemoryError;", "cipher input too large");
        auto input = c.vm.Model().ReadByteRegion(in, inoff, n);
        std::vector<unsigned char> output(static_cast<std::size_t>(n) + EVP_MAX_BLOCK_LENGTH);
        int written{};
        const bool ok = EVP_CipherUpdate(p->value, output.data(), &written,
                                         reinterpret_cast<const unsigned char*>(input.data()), n) == 1;
        OPENSSL_cleanse(input.data(), input.size());
        if (!ok) {
            OPENSSL_cleanse(output.data(), output.size());
            Fail("Ljava/lang/IllegalStateException;", "EVP cipher update failed");
        }
        if (written > c.vm.Model().ArrayLength(out) - off) {
            OPENSSL_cleanse(output.data(), output.size());
            Fail("Ljavax/crypto/ShortBufferException;", "cipher output too short");
        }
        Write(c, out, off, std::span(output).first(static_cast<std::size_t>(written)));
        OPENSSL_cleanse(output.data(), output.size());
        const auto block_size = EVP_CIPHER_CTX_get_block_size(p->value);
        p->buffered = (p->buffered + n % block_size) % block_size;
        return VmValue::Int(written);
    });
    Bind(b, "EVP_CipherFinal_ex", "(J[BI)I", [](Call& c) {
        auto p = CipherContext(c, true);
        Check(p->keyed, "Ljava/lang/IllegalStateException;", "cipher key is missing");
        auto out = c.arguments[1].ref;
        int off = c.arguments[2].AsInt();
        Range(c, out, off, 0);
        std::array<unsigned char, EVP_MAX_BLOCK_LENGTH> bytes{};
        int n{};
        const int ok = EVP_CipherFinal_ex(p->value, bytes.data(), &n);
        if (!ok) {
            const auto reason = ERR_GET_REASON(ERR_peek_last_error());
            Fail(reason == EVP_R_BAD_DECRYPT ? "Ljavax/crypto/BadPaddingException;"
                                             : "Ljavax/crypto/IllegalBlockSizeException;",
                 "EVP cipher final failed");
        }
        if (n > c.vm.Model().ArrayLength(out) - off)
            Fail("Ljavax/crypto/ShortBufferException;", "cipher output too short");
        Write(c, out, off, std::span(bytes).first(static_cast<std::size_t>(n)));
        OPENSSL_cleanse(bytes.data(), bytes.size());
        p->buffered = 0;
        return VmValue::Int(n);
    });
    Bind(b, "EVP_get_digestbyname", "(Ljava/lang/String;)J", [](Call& c) {
        auto name = Text(c, c.arguments[0].ref, "digest name == null");
        constexpr std::array names{"md5", "sha1", "sha256", "sha384", "sha512", "sha224"};
        for (std::size_t i = 0; i < names.size(); ++i) {
            std::string upper = names[i];
            std::transform(upper.begin(), upper.end(), upper.begin(),
                           [](unsigned char a) { return static_cast<char>(std::toupper(a)); });
            if (name == names[i] || name == upper)
                return VmValue::Long(c.vm.Conscrypt().Intern(
                    "digest:" + std::string(names[i]), std::make_shared<DigestAlgorithm>(static_cast<int>(i + 1))));
        }
        return VmValue::Long(0);
    });
    Bind(b, "EVP_MD_size", "(J)I",
         [](Call& c) { return VmValue::Int(EVP_MD_get_size(Md(c, c.arguments[0].AsLong()))); });
    Bind(b, "EVP_MD_block_size", "(J)I",
         [](Call& c) { return VmValue::Int(EVP_MD_get_block_size(Md(c, c.arguments[0].AsLong()))); });
    Bind(b, "EVP_DigestInit", "(J)J", [](Call& c) {
        auto p = std::make_shared<Digest>();
        Check(p->value != nullptr, "Ljava/lang/OutOfMemoryError;", "EVP digest context");
        Check(EVP_DigestInit_ex(p->value, Md(c, c.arguments[0].AsLong()), nullptr) == 1,
              "Ljava/security/ProviderException;", "EVP digest initialization failed");
        return VmValue::Long(c.vm.Conscrypt().Add(p));
    });
    Bind(b, "EVP_DigestUpdate", "(J[BII)V", [](Call& c) {
        auto p = DigestContext(c);
        Check(p->kind != Digest::Kind::signature, "Ljava/lang/IllegalStateException;", "invalid HMAC token");
        DigestUpdate(c, *p, c.arguments[1].ref, c.arguments[2].AsInt(), c.arguments[3].AsInt());
        return VmValue::Void();
    });
    Bind(b, "EVP_DigestFinal", "(J[BI)I", [](Call& c) {
        auto p = DigestContext(c);
        Check(p->kind == Digest::Kind::digest, "Ljava/lang/IllegalStateException;", "invalid digest context token");
        const int size = EVP_MD_CTX_get_size(p->value);
        Range(c, c.arguments[1].ref, c.arguments[2].AsInt(), size);
        std::array<unsigned char, 64> bytes{};
        unsigned n{};
        Check(EVP_DigestFinal_ex(p->value, bytes.data(), &n) == 1, "Ljava/security/ProviderException;",
              "EVP digest final failed");
        Write(c, c.arguments[1].ref, c.arguments[2].AsInt(), std::span(bytes).first(n));
        c.vm.Conscrypt().Free<Digest>(c.arguments[0].AsLong(), "invalid digest context token");
        return VmValue::Int(static_cast<int>(n));
    });
    Bind(b, "EVP_MD_CTX_copy", "(J)J", [](Call& c) {
        auto p = DigestContext(c), q = std::make_shared<Digest>();
        Check(p->kind == Digest::Kind::digest, "Ljava/lang/IllegalStateException;", "invalid digest context token");
        Check(q->value && EVP_MD_CTX_copy_ex(q->value, p->value) == 1, "Ljava/security/ProviderException;",
              "EVP digest copy failed");
        q->kind = p->kind;
        return VmValue::Long(c.vm.Conscrypt().Add(q));
    });
    Bind(b, "EVP_MD_CTX_destroy", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Digest>(c.arguments[0].AsLong(), "invalid digest context token");
        return VmValue::Void();
    });
    Bind(b, "EVP_MD_CTX_create", "()J", [](Call& c) {
        auto p = std::make_shared<Digest>();
        Check(p->value != nullptr, "Ljava/lang/OutOfMemoryError;", "HMAC context");
        p->kind = Digest::Kind::mac;
        return VmValue::Long(c.vm.Conscrypt().Add(p));
    });
    Bind(b, "EVP_MD_CTX_init", "(J)V", [](Call& c) {
        auto p = DigestContext(c);
        Check(p->kind == Digest::Kind::mac, "Ljava/lang/IllegalStateException;", "invalid HMAC token");
        p->initialized = false;
        Check(EVP_MD_CTX_reset(p->value) == 1, "Ljava/security/ProviderException;", "HMAC reset failed");
        return VmValue::Void();
    });
    Bind(b, "EVP_PKEY_new_mac_key", "(I[B)J", [](Call& c) {
        if (c.arguments[0].AsInt() != 855) Fail("Ljava/security/InvalidKeyException;", "unsupported MAC key type");
        auto bytes = Bytes(c, c.arguments[1].ref);
        auto* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_HMAC, nullptr, bytes.data(), bytes.size());
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Long(PublishKey(c, key));
    });
    Bind(b, "EVP_DigestSignInit", "(JJJ)V", [](Call& c) {
        const auto* md = Md(c, c.arguments[1].AsLong());
        if (md == EVP_sha224()) Fail("Ljava/security/InvalidAlgorithmParameterException;", "unsupported HMAC digest");
        auto p = DigestContext(c);
        Check(p->kind == Digest::Kind::mac, "Ljava/lang/IllegalStateException;", "invalid HMAC token");
        auto k = c.vm.Conscrypt().Get<Key>(c.arguments[2].AsLong(), "invalid EVP_PKEY token");
        Check(EVP_PKEY_is_a(k->value, "HMAC") == 1, "Ljava/security/InvalidKeyException;", "invalid MAC key token");
        // OpenSSL 3 can retain the old MAC key when reinitializing a live context.
        p->initialized = false;
        Check(EVP_MD_CTX_reset(p->value) == 1 && EVP_DigestSignInit(p->value, nullptr, md, nullptr, k->value) == 1,
              "Ljava/security/ProviderException;", "HMAC initialization failed");
        p->initialized = true;
        return VmValue::Void();
    });
    Bind(b, "EVP_DigestSignFinal", "(J)[B", [](Call& c) {
        auto p = DigestContext(c);
        Check(p->kind == Digest::Kind::mac && p->initialized, "Ljava/lang/IllegalStateException;",
              "HMAC is not initialized");
        std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
        std::size_t n = bytes.size();
        Check(EVP_DigestSignFinal(p->value, bytes.data(), &n) == 1, "Ljava/security/ProviderException;",
              "HMAC final failed");
        // OpenSSLMac.engineDoFinal calls reset() with the current key and digest.
        auto result = ByteArray(c, std::span(bytes).first(n));
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Ref(result);
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
