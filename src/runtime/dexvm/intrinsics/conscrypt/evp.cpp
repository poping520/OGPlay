#include "shared.h"
#include <cctype>
#include <algorithm>
#include <cstring>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
struct Cipher final : ConscryptRuntime::Resource {
    EVP_CIPHER_CTX* value{EVP_CIPHER_CTX_new()};
    int algorithm{}, buffered{};
    bool padding{true};
    std::array<unsigned char, 16> original_iv{};

    ~Cipher() override {
        EVP_CIPHER_CTX_free(value);
        OPENSSL_cleanse(original_iv.data(), original_iv.size());
    }
};

struct CipherAlgorithm final : ConscryptRuntime::Resource {
    int id;

    explicit CipherAlgorithm(int n) : id(n) {}
};

struct DigestAlgorithm final : ConscryptRuntime::Resource {
    int id;

    explicit DigestAlgorithm(int n) : id(n) {}
};

const EVP_CIPHER* AlgorithmById(std::int64_t token) {
    switch (token) {
#define C(id, bits, mode)                                                                                              \
    case id: return EVP_aes_##bits##_##mode();
        C(1, 128, ecb)
        C(2, 192, ecb)
        C(3, 256, ecb)
        C(4, 128, cbc)
        C(5, 192, cbc)
        C(6, 256, cbc)
        C(7, 128, ctr)
        C(8, 192, ctr)
        C(9, 256, ctr)
#undef C
    default: return nullptr;
    }
}

const EVP_CIPHER* Algorithm(Call& c, std::int64_t token) {
    return AlgorithmById(c.vm.Conscrypt().Get<CipherAlgorithm>(token, "invalid cipher algorithm token")->id);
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
        Fail("Ljava/lang/IllegalStateException;", "HmacSHA1 is not initialized");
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
    (void)b;
    Bind(b, "EVP_get_cipherbyname", "(Ljava/lang/String;)J", [](Call& c) {
        const auto name = Text(c, c.arguments[0].ref, "cipher name == null");
        constexpr std::array names{"aes-128-ecb", "aes-192-ecb", "aes-256-ecb", "aes-128-cbc", "aes-192-cbc",
                                   "aes-256-cbc", "aes-128-ctr", "aes-192-ctr", "aes-256-ctr"};
        for (std::size_t i = 0; i < names.size(); ++i)
            if (name == names[i])
                return VmValue::Long(c.vm.Conscrypt().Intern(
                    "cipher:" + name, std::make_shared<CipherAlgorithm>(static_cast<int>(i + 1))));
        return VmValue::Long(0);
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
        if (algorithm && !cipher)
            Fail("Ljava/security/InvalidAlgorithmParameterException;", "unsupported cipher token");
        const auto selected =
            algorithm ? c.vm.Conscrypt().Get<CipherAlgorithm>(algorithm, "invalid cipher algorithm token")->id
                      : p->algorithm;
        if (!selected) Fail("Ljava/lang/IllegalStateException;", "cipher context is not initialized");
        const auto key = c.arguments[2].ref, iv = c.arguments[3].ref;
        if (algorithm && (!key.IsValid() || (selected > 3 && !iv.IsValid())))
            Fail("Ljava/security/InvalidAlgorithmParameterException;", "initial AES key and IV are required");
        auto k = key.IsValid() ? Bytes(c, key) : std::vector<unsigned char>{};
        auto v = iv.IsValid() ? Bytes(c, iv) : std::vector<unsigned char>{};
        struct Wipe {
            std::vector<unsigned char>& v;
            ~Wipe() { OPENSSL_cleanse(v.data(), v.size()); }
        } wipe{k};
        if (key.IsValid() && k.size() != static_cast<std::size_t>(16 + ((selected - 1) % 3) * 8))
            Fail("Ljava/security/InvalidKeyException;", "AES key length");
        if (iv.IsValid() && v.size() != 16) Fail("Ljava/security/InvalidAlgorithmParameterException;", "AES IV length");
        if (iv.IsValid()) std::copy(v.begin(), v.end(), p->original_iv.begin());
        // 1.0.1 resets CBC to its initial IV but leaves CTR's advanced counter.
        std::array<unsigned char, 16> advanced{};
        const unsigned char* init_iv = iv.IsValid() ? v.data() : nullptr;
        if (!iv.IsValid() && !algorithm && selected >= 7) {
            Check(EVP_CIPHER_CTX_get_updated_iv(p->value, advanced.data(), advanced.size()) == 1,
                  "Ljava/security/InvalidKeyException;", "AES IV state");
            init_iv = advanced.data();
        } else if (!iv.IsValid() && !algorithm && selected > 3)
            init_iv = p->original_iv.data();
        Check(EVP_CipherInit_ex(p->value, cipher, nullptr, key.IsValid() ? k.data() : nullptr, init_iv,
                                c.arguments[4].AsInt() != 0) == 1,
              "Ljava/security/InvalidKeyException;", "EVP cipher initialization failed");
        p->algorithm = selected;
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
        p->padding = c.arguments[1].AsInt() != 0;
        EVP_CIPHER_CTX_set_padding(p->value, p->padding);
        return VmValue::Void();
    });
    Bind(b, "EVP_CIPHER_CTX_set_key_length", "(JI)V", [](Call& c) {
        auto p = CipherContext(c, true);
        int n = c.arguments[1].AsInt();
        Check(n == 16 + ((p->algorithm - 1) % 3) * 8 && EVP_CIPHER_CTX_set_key_length(p->value, n) == 1,
              "Ljava/security/InvalidKeyException;", "AES key length");
        return VmValue::Void();
    });
    Bind(b, "EVP_CipherUpdate", "(J[BI[BII)I", [](Call& c) {
        auto p = CipherContext(c, true);
        auto out = c.arguments[1].ref, in = c.arguments[3].ref;
        const int off = c.arguments[2].AsInt(), inoff = c.arguments[4].AsInt(), n = c.arguments[5].AsInt();
        Range(c, in, inoff, n);
        Range(c, out, off, 0);
        if (n > 0x3fffffff) Fail("Ljava/lang/OutOfMemoryError;", "cipher input too large");
        auto input = c.vm.Model().ReadByteRegion(in, inoff, n);
        std::vector<unsigned char> output(static_cast<std::size_t>(n) + 32);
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
        p->buffered = (p->buffered + n % 16) % 16;
        return VmValue::Int(written);
    });
    Bind(b, "EVP_CipherFinal_ex", "(J[BI)I", [](Call& c) {
        auto p = CipherContext(c, true);
        auto out = c.arguments[1].ref;
        int off = c.arguments[2].AsInt();
        Range(c, out, off, 0);
        std::array<unsigned char, 32> bytes{};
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
        Check(p->kind != Digest::Kind::signature, "Ljava/lang/IllegalStateException;", "invalid HmacSHA1 token");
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
        Check(p->value != nullptr, "Ljava/lang/OutOfMemoryError;", "HmacSHA1 context");
        p->kind = Digest::Kind::mac;
        return VmValue::Long(c.vm.Conscrypt().Add(p));
    });
    Bind(b, "EVP_MD_CTX_init", "(J)V", [](Call& c) {
        auto p = DigestContext(c);
        Check(p->kind == Digest::Kind::mac, "Ljava/lang/IllegalStateException;", "invalid HmacSHA1 token");
        if (p->initialized) {
            auto* key = EVP_PKEY_CTX_get0_pkey(EVP_MD_CTX_get_pkey_ctx(p->value));
            EVP_PKEY_up_ref(key);
            auto ok = EVP_DigestSignInit(p->value, nullptr, EVP_sha1(), nullptr, key);
            EVP_PKEY_free(key);
            Check(ok == 1, "Ljava/security/ProviderException;", "HmacSHA1 reset failed");
        }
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
        if (EVP_MD_get_type(Md(c, c.arguments[1].AsLong())) != NID_sha1)
            Fail("Ljava/security/InvalidAlgorithmParameterException;", "only HmacSHA1 is supported");
        auto p = DigestContext(c);
        Check(p->kind == Digest::Kind::mac, "Ljava/lang/IllegalStateException;", "invalid HmacSHA1 token");
        auto k = c.vm.Conscrypt().Get<Key>(c.arguments[2].AsLong(), "invalid EVP_PKEY token");
        Check(EVP_PKEY_is_a(k->value, "HMAC") == 1, "Ljava/security/InvalidKeyException;", "invalid MAC key token");
        Check(EVP_DigestSignInit(p->value, nullptr, EVP_sha1(), nullptr, k->value) == 1,
              "Ljava/security/ProviderException;", "HmacSHA1 initialization failed");
        p->kind = Digest::Kind::mac;
        p->initialized = true;
        return VmValue::Void();
    });
    Bind(b, "EVP_DigestSignFinal", "(J)[B", [](Call& c) {
        auto p = DigestContext(c);
        Check(p->initialized, "Ljava/lang/IllegalStateException;", "HmacSHA1 is not initialized");
        std::array<unsigned char, 20> bytes{};
        std::size_t n = bytes.size();
        Check(EVP_DigestSignFinal(p->value, bytes.data(), &n) == 1, "Ljava/security/ProviderException;",
              "HmacSHA1 final failed");
        auto key = EVP_PKEY_CTX_get0_pkey(EVP_MD_CTX_get_pkey_ctx(p->value));
        EVP_PKEY_up_ref(key);
        const auto ok = EVP_DigestSignInit(p->value, nullptr, EVP_sha1(), nullptr, key);
        EVP_PKEY_free(key);
        Check(ok == 1, "Ljava/security/ProviderException;", "HmacSHA1 reset failed");
        auto result = ByteArray(c, bytes);
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Ref(result);
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
