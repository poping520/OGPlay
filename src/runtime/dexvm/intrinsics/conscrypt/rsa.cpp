#include "shared.h"
#include <utility>
#include <algorithm>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
using Rsa = Owned<RSA, RSA_free>;
constexpr int kRsaMaxBits = 16384;

std::shared_ptr<Key> KeyAt(Call& c, std::size_t index = 0) {
    return c.vm.Conscrypt().Get<Key>(c.arguments[index].AsLong(), "invalid EVP_PKEY token");
}

Rsa RsaOf(EVP_PKEY* key) {
    Rsa rsa(EVP_PKEY_get1_RSA(key), RSA_free);
    Check(rsa != nullptr, "Ljava/security/InvalidKeyException;", "Need RSA private or public key");
    return rsa;
}

void Validate(RSA* rsa) {
    const BIGNUM *n{}, *e{}, *d{};
    RSA_get0_key(rsa, &n, &e, &d);
    Check(n && BN_num_bits(n) > 0 && BN_num_bits(n) <= kRsaMaxBits, "Ljava/security/InvalidKeyException;",
          "invalid RSA modulus size");
    if (d) {
        if (!e || BN_is_zero(e))
            RSA_blinding_off(rsa);
        else
            Check(RSA_blinding_on(rsa, nullptr) == 1, "Ljava/security/InvalidKeyException;",
                  "RSA blinding setup failed");
    }
}

std::int64_t PublishRsa(Call& c, Rsa rsa) {
    Validate(rsa.get());
    auto key = Owned<EVP_PKEY, EVP_PKEY_free>(EVP_PKEY_new(), EVP_PKEY_free);
    Check(key && EVP_PKEY_set1_RSA(key.get(), rsa.get()) == 1, "Ljava/lang/RuntimeException;", "EVP_PKEY_new failed");
    return PublishKey(c, key.release());
}

// OpenSSL 3 raises the generation minimum to 512 bits. API19 accepts 16;
// use its BN prime/inverse operations for that bounded compatibility range.
bool GenerateSmall(RSA* rsa, int bits, const BIGNUM* exponent) {
    Owned<BN_CTX, BN_CTX_free> ctx(BN_CTX_secure_new(), BN_CTX_free);
    if (!ctx) return false;
    BN_CTX_start(ctx.get());
    auto* p = BN_CTX_get(ctx.get());
    auto* q = BN_CTX_get(ctx.get());
    auto* n = BN_CTX_get(ctx.get());
    auto* pm = BN_CTX_get(ctx.get());
    auto* qm = BN_CTX_get(ctx.get());
    auto* phi = BN_CTX_get(ctx.get());
    auto* gcd = BN_CTX_get(ctx.get());
    auto* dp = BN_CTX_get(ctx.get());
    auto* dq = BN_CTX_get(ctx.get());
    auto* d = BN_CTX_get(ctx.get());
    auto* inverse = BN_CTX_get(ctx.get());
    if (!inverse) return false;
    const auto prime = [&](BIGNUM* value, int size, BIGNUM* minus) {
        do {
            if (!BN_generate_prime_ex(value, size, 0, nullptr, nullptr, nullptr) || !BN_copy(minus, value) ||
                !BN_sub_word(minus, 1) || !BN_gcd(gcd, minus, exponent, ctx.get()))
                return false;
        } while (!BN_is_one(gcd));
        return true;
    };
    do {
        if (!prime(p, (bits + 1) / 2, pm) || !prime(q, bits / 2, qm) || !BN_mul(n, p, q, ctx.get())) return false;
    } while (BN_cmp(p, q) == 0 || BN_num_bits(n) != bits);
    if (BN_cmp(p, q) < 0) {
        BN_swap(p, q);
        BN_swap(pm, qm);
    }
    if (!BN_mul(phi, pm, qm, ctx.get()) || !BN_mod_inverse(d, exponent, phi, ctx.get()) ||
        !BN_nnmod(dp, d, pm, ctx.get()) || !BN_nnmod(dq, d, qm, ctx.get()) || !BN_mod_inverse(inverse, q, p, ctx.get()))
        return false;
    std::array<const BIGNUM*, 8> source{n, exponent, d, p, q, dp, dq, inverse};
    std::vector<Bn> copies;
    for (auto* value : source) {
        copies.emplace_back(BN_dup(value), BN_clear_free);
        if (!copies.back()) return false;
    }
    if (!RSA_set0_key(rsa, copies[0].get(), copies[1].get(), copies[2].get())) return false;
    for (int i = 0; i < 3; ++i)
        copies[static_cast<std::size_t>(i)].release();
    if (!RSA_set0_factors(rsa, copies[3].get(), copies[4].get())) return false;
    copies[3].release();
    copies[4].release();
    if (!RSA_set0_crt_params(rsa, copies[5].get(), copies[6].get(), copies[7].get())) return false;
    for (int i = 5; i < 8; ++i)
        copies[static_cast<std::size_t>(i)].release();
    return true;
}

VmValue Decode(Call& c, bool private_key) {
    auto bytes = Encoding(c, c.arguments[0].ref, "Ljava/security/InvalidKeyException;");
    const auto* cursor = bytes.data();
    EVP_PKEY* key{};
    if (private_key) {
        Owned<PKCS8_PRIV_KEY_INFO, ClearPkcs8> info(
            d2i_PKCS8_PRIV_KEY_INFO(nullptr, &cursor, static_cast<long>(bytes.size())), ClearPkcs8);
        if (info && cursor == bytes.data() + bytes.size()) key = EVP_PKCS82PKEY(info.get());
    } else
        key = d2i_PUBKEY(nullptr, &cursor, static_cast<long>(bytes.size()));
    const bool complete = cursor == bytes.data() + bytes.size();
    OPENSSL_cleanse(bytes.data(), bytes.size());
    Owned<EVP_PKEY, EVP_PKEY_free> owner(key, EVP_PKEY_free);
    Check(owner && complete, "Ljava/security/InvalidKeyException;",
          private_key ? "invalid PKCS#8 key" : "invalid public key");
    if (EVP_PKEY_base_id(key) == EVP_PKEY_RSA) Validate(RsaOf(key).get());
    return VmValue::Long(PublishKey(c, owner.release()));
}

VmValue Params(Call& c, bool private_key) {
    auto key = KeyAt(c);
    auto rsa = RsaOf(key->value);
    std::array<const BIGNUM*, 8> fields{};
    RSA_get0_key(rsa.get(), &fields[0], &fields[1], &fields[2]);
    RSA_get0_factors(rsa.get(), &fields[3], &fields[4]);
    RSA_get0_crt_params(rsa.get(), &fields[5], &fields[6], &fields[7]);
    if (!private_key && (!fields[1] || BN_is_zero(fields[1]))) Fail("Ljava/lang/NullPointerException;", "e");
    return BnParams(c, std::span(fields).first(private_key ? 8U : 2U));
}

using RsaOp = int(int, const unsigned char*, unsigned char*, RSA*, int);

VmValue Crypt(Call& c, RsaOp* operation, bool private_key) {
    auto key = KeyAt(c, 3);
    auto rsa = RsaOf(key->value);
    const int n = c.arguments[0].AsInt(), padding = c.arguments[4].AsInt(), capacity = RSA_size(rsa.get());
    Range(c, c.arguments[1].ref, 0, n);
    Range(c, c.arguments[2].ref, 0, capacity);
    if (n > capacity) Fail("Ljava/security/SignatureException;", "data greater than mod len");
    if (padding != RSA_NO_PADDING && padding != RSA_PKCS1_PADDING)
        Fail("Ljava/lang/IllegalArgumentException;", "unsupported RSA padding");
    const BIGNUM *e{}, *d{};
    RSA_get0_key(rsa.get(), nullptr, &e, &d);
    if ((private_key && !d) || (!private_key && (!e || BN_is_zero(e))))
        Fail("Ljava/security/InvalidKeyException;", "missing RSA exponent");
    auto input = c.vm.Model().ReadByteRegion(c.arguments[1].ref, 0, n);
    std::vector<unsigned char> output(static_cast<std::size_t>(capacity));
    const int result = operation(n, reinterpret_cast<const unsigned char*>(input.data()), output.data(), rsa.get(),
                                 operation == RSA_private_decrypt && padding == RSA_PKCS1_PADDING
                                     ? RSA_PKCS1_NO_IMPLICIT_REJECT_PADDING
                                     : padding);
    OPENSSL_cleanse(input.data(), input.size());
    if (result < 0) {
        const auto reason = ERR_GET_REASON(ERR_peek_last_error());
        OPENSSL_cleanse(output.data(), output.size());
        if (reason == RSA_R_DATA_TOO_LARGE_FOR_KEY_SIZE)
            Fail("Ljava/lang/RuntimeException;", "RSA_crypt_operation failed");
        Fail(reason == RSA_R_BLOCK_TYPE_IS_NOT_01 || reason == RSA_R_BLOCK_TYPE_IS_NOT_02 ||
                     reason == RSA_R_PADDING_CHECK_FAILED
                 ? "Ljavax/crypto/BadPaddingException;"
                 : "Ljava/security/SignatureException;",
             "RSA_crypt_operation failed");
    }
    Write(c, c.arguments[2].ref, 0, std::span(output).first(static_cast<std::size_t>(result)));
    OPENSSL_cleanse(output.data(), output.size());
    return VmValue::Int(result);
}

VmValue SignatureInit(Call& c) {
    auto name = Text(c, c.arguments[0].ref, "algorithm == null");
    const auto* md = name == "DSA-SHA1" ? EVP_sha1() : EVP_get_digestbyname(name.c_str());
    Check(md != nullptr, "Ljava/security/NoSuchAlgorithmException;", "Hash algorithm not found");
    auto p = std::make_shared<Digest>();
    Check(p->value != nullptr, "Ljava/lang/OutOfMemoryError;", "Unable to allocate EVP_MD_CTX");
    Check(EVP_DigestInit_ex(p->value, md, nullptr) == 1, "Ljava/lang/RuntimeException;",
          "EVP signature digest initialization failed");
    p->kind = Digest::Kind::signature;
    return VmValue::Long(c.vm.Conscrypt().Add(p));
}

std::shared_ptr<Digest> Signature(Call& c) {
    auto p = c.vm.Conscrypt().Get<Digest>(c.arguments[0].AsLong(), "invalid signature context token");
    Check(p->kind == Digest::Kind::signature, "Ljava/lang/IllegalStateException;", "invalid signature context token");
    return p;
}

VmValue SignatureUpdate(Call& c) {
    auto p = Signature(c);
    int off = c.arguments[2].AsInt(), n = c.arguments[3].AsInt();
    Range(c, c.arguments[1].ref, off, n);
    while (n) {
        const int chunk = std::min(n, 65536);
        auto bytes = c.vm.Model().ReadByteRegion(c.arguments[1].ref, off, chunk);
        const bool ok = EVP_DigestUpdate(p->value, bytes.data(), bytes.size()) == 1;
        OPENSSL_cleanse(bytes.data(), bytes.size());
        Check(ok, "Ljava/security/ProviderException;", "EVP digest update failed");
        off += chunk;
        n -= chunk;
    }
    return VmValue::Void();
}
}  // namespace

std::int64_t PublishKey(Call& c, EVP_PKEY* key) {
    Check(key != nullptr, "Ljava/lang/OutOfMemoryError;", "EVP key");
    return c.vm.Conscrypt().Add(std::make_shared<Key>(key));
}

std::vector<unsigned char> EncodeKey(EVP_PKEY* key, bool private_key) {
    Owned<PKCS8_PRIV_KEY_INFO, ClearPkcs8> info(private_key ? EVP_PKEY2PKCS8(key) : nullptr, ClearPkcs8);
    const auto encode = [&](unsigned char** p) {
        return private_key ? (info ? i2d_PKCS8_PRIV_KEY_INFO(info.get(), p) : -1) : i2d_PUBKEY(key, p);
    };
    const int n = encode(nullptr);
    Check(n > 0 && n <= static_cast<int>(kMaxEncoding), "Ljava/lang/RuntimeException;", "could not encode key");
    std::vector<unsigned char> bytes(static_cast<std::size_t>(n));
    auto* cursor = bytes.data();
    Check(encode(&cursor) == n, "Ljava/lang/RuntimeException;", "could not encode key");
    return bytes;
}

void AddRsa(Builder& b, const CoreIntrinsicServices& services) {
    (void)b;
    Bind(b, "EVP_PKEY_new_RSA", "([B[B[B[B[B[B[B[B)J", [](Call& c) {
        if (!c.arguments[1].ref.IsValid() && !c.arguments[2].ref.IsValid())
            Fail("Ljava/lang/IllegalArgumentException;", "e == NULL && d == NULL");
        std::array<Bn, 8> fields{Bn(nullptr, BN_clear_free), Bn(nullptr, BN_clear_free), Bn(nullptr, BN_clear_free),
                                 Bn(nullptr, BN_clear_free), Bn(nullptr, BN_clear_free), Bn(nullptr, BN_clear_free),
                                 Bn(nullptr, BN_clear_free), Bn(nullptr, BN_clear_free)};
        for (std::size_t i = 0; i < 8; ++i)
            if (!i || c.arguments[i].ref.IsValid()) fields[i] = ReadBn(c, c.arguments[i].ref);
        if (!fields[1]) fields[1].reset(BN_new());
        Rsa rsa(RSA_new(), RSA_free);
        Check(rsa != nullptr, "Ljava/lang/RuntimeException;", "RSA_new failed");
        Check(RSA_set0_key(rsa.get(), fields[0].get(), fields[1].get(), fields[2].get()) == 1,
              "Ljava/security/InvalidKeyException;", "invalid RSA key");
        for (int i = 0; i < 3; ++i)
            fields[static_cast<std::size_t>(i)].release();
        if (fields[3] && fields[4]) {
            RSA_set0_factors(rsa.get(), fields[3].release(), fields[4].release());
        }
        if (fields[5] && fields[6] && fields[7]) {
            RSA_set0_crt_params(rsa.get(), fields[5].release(), fields[6].release(), fields[7].release());
        }
        return VmValue::Long(PublishRsa(c, std::move(rsa)));
    });
    Bind(b, "EVP_PKEY_type", "(J)I", [](Call& c) {
        auto k = KeyAt(c);
        return VmValue::Int(EVP_PKEY_is_a(k->value, "HMAC") == 1 ? 855 : EVP_PKEY_base_id(k->value));
    });
    Bind(b, "EVP_PKEY_size", "(J)I", [](Call& c) { return VmValue::Int(EVP_PKEY_get_size(KeyAt(c)->value)); });
    Bind(b, "EVP_PKEY_cmp", "(JJ)I", [](Call& c) {
        auto a = KeyAt(c), bkey = KeyAt(c, 1);
        if (EVP_PKEY_base_id(a->value) != EVP_PKEY_base_id(bkey->value)) return VmValue::Int(-1);
        return VmValue::Int(EVP_PKEY_eq(a->value, bkey->value));
    });
    Bind(b, "EVP_PKEY_free", "(J)V", [](Call& c) {
        KeyAt(c);
        c.vm.Conscrypt().Free<Key>(c.arguments[0].AsLong(), "invalid EVP_PKEY token");
        return VmValue::Void();
    });
    Bind(b, "RSA_generate_key_ex", "(I[B)J", [](Call& c) {
        int bits = c.arguments[0].AsInt();
        auto e = ReadBn(c, c.arguments[1].ref);
        if (bits < 16 || bits > kRsaMaxBits || BN_cmp(e.get(), BN_value_one()) <= 0)
            Fail("Ljava/lang/IllegalArgumentException;", "invalid RSA key generation parameters");
        if (!BN_is_odd(e.get())) Fail("Ljava/lang/IllegalArgumentException;", "RSA public exponent must be odd");
        Rsa rsa(RSA_new(), RSA_free);
        Check(rsa && (bits < 512 ? GenerateSmall(rsa.get(), bits, e.get())
                                 : RSA_generate_key_ex(rsa.get(), bits, e.get(), nullptr) == 1),
              "Ljava/lang/RuntimeException;", "RSA_generate_key_ex failed");
        return VmValue::Long(PublishRsa(c, std::move(rsa)));
    });
    Bind(b, "d2i_PUBKEY", "([B)J", [](Call& c) { return Decode(c, false); });
    Bind(b, "d2i_PKCS8_PRIV_KEY_INFO", "([B)J", [](Call& c) { return Decode(c, true); });
    for (bool priv : {false, true})
        Bind(b, priv ? "i2d_PKCS8_PRIV_KEY_INFO" : "i2d_PUBKEY", "(J)[B", [priv](Call& c) {
            auto bytes = EncodeKey(KeyAt(c)->value, priv);
            auto result = ByteArray(c, bytes);
            OPENSSL_cleanse(bytes.data(), bytes.size());
            return VmValue::Ref(result);
        });
    Bind(b, "get_RSA_public_params", "(J)[[B", [](Call& c) { return Params(c, false); });
    Bind(b, "get_RSA_private_params", "(J)[[B", [](Call& c) { return Params(c, true); });
    Bind(b, "RSA_size", "(J)I", [](Call& c) { return VmValue::Int(RSA_size(RsaOf(KeyAt(c)->value).get())); });
    Bind(b, "RSA_public_encrypt", "(I[B[BJI)I", [](Call& c) { return Crypt(c, RSA_public_encrypt, false); });
    Bind(b, "RSA_private_encrypt", "(I[B[BJI)I", [](Call& c) { return Crypt(c, RSA_private_encrypt, true); });
    Bind(b, "RSA_public_decrypt", "(I[B[BJI)I", [](Call& c) { return Crypt(c, RSA_public_decrypt, false); });
    Bind(b, "RSA_private_decrypt", "(I[B[BJI)I", [](Call& c) { return Crypt(c, RSA_private_decrypt, true); });
    Bind(b, "EVP_SignInit", "(Ljava/lang/String;)J", SignatureInit);
    Bind(b, "EVP_VerifyInit", "(Ljava/lang/String;)J", SignatureInit);
    Bind(b, "EVP_SignUpdate", "(J[BII)V", SignatureUpdate);
    Bind(b, "EVP_VerifyUpdate", "(J[BII)V", SignatureUpdate);
    Bind(b, "EVP_SignFinal", "(J[BIJ)I", [](Call& c) {
        auto p = Signature(c);
        auto k = KeyAt(c, 3);
        const int type = EVP_PKEY_base_id(k->value);
        if (type == EVP_PKEY_EC || type == EVP_PKEY_DSA) {
            const int size = EVP_PKEY_get_size(k->value);
            Check(size > 0, "Ljava/security/InvalidKeyException;", "invalid signature size");
            Range(c, c.arguments[1].ref, c.arguments[2].AsInt(), size);
            std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
            unsigned n{};
            Check(EVP_SignFinal(p->value, bytes.data(), &n, k->value) == 1, "Ljava/security/SignatureException;",
                  "EVP_SignFinal failed");
            Write(c, c.arguments[1].ref, c.arguments[2].AsInt(), std::span(bytes).first(n));
            return VmValue::Int(static_cast<int>(n));
        }
        auto rsa = RsaOf(k->value);
        const BIGNUM* d{};
        RSA_get0_key(rsa.get(), nullptr, nullptr, &d);
        Check(d != nullptr, "Ljava/security/InvalidKeyException;", "missing RSA private exponent");
        Range(c, c.arguments[1].ref, c.arguments[2].AsInt(), RSA_size(rsa.get()));
        std::array<unsigned char, kRsaMaxBits / 8> bytes{};
        unsigned n{};
        Owned<EVP_MD_CTX, EVP_MD_CTX_free> copy(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        std::array<unsigned char, EVP_MAX_MD_SIZE> hash{};
        unsigned hash_size{};
        Check(copy && EVP_MD_CTX_copy_ex(copy.get(), p->value) == 1 &&
                  EVP_DigestFinal_ex(copy.get(), hash.data(), &hash_size) == 1,
              "Ljava/security/SignatureException;", "EVP_SignFinal failed");
        Check(RSA_sign(EVP_MD_get_type(EVP_MD_CTX_get0_md(p->value)), hash.data(), hash_size, bytes.data(), &n,
                       rsa.get()) == 1,
              "Ljava/security/SignatureException;", "EVP_SignFinal failed");
        OPENSSL_cleanse(hash.data(), hash.size());
        Write(c, c.arguments[1].ref, c.arguments[2].AsInt(), std::span(bytes).first(n));
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Int(static_cast<int>(n));
    });
    Bind(b, "EVP_VerifyFinal", "(J[BIIJ)I", [local_license = services.local_license](Call& c) {
        auto p = Signature(c);
        auto k = KeyAt(c, 4);
        const int off = c.arguments[2].AsInt(), n = c.arguments[3].AsInt();
        Range(c, c.arguments[1].ref, off, n);
        const int type = EVP_PKEY_base_id(k->value);
        if (type == EVP_PKEY_EC || type == EVP_PKEY_DSA) {
            auto bytes = c.vm.Model().ReadByteRegion(c.arguments[1].ref, off, n);
            const int result = EVP_VerifyFinal(p->value, reinterpret_cast<const unsigned char*>(bytes.data()),
                                               static_cast<unsigned>(n), k->value);
            Check(result >= 0, "Ljava/security/SignatureException;", "EVP_VerifyFinal failed");
            return VmValue::Int(result);
        }
        auto rsa = RsaOf(k->value);
        const int digest = EVP_MD_get_type(EVP_MD_CTX_get0_md(p->value));
        const bool local_candidate = local_license && n == 256 && (digest == NID_sha1 || digest == NID_sha256);
        if (n != RSA_size(rsa.get()) && !local_candidate) return VmValue::Int(0);
        auto bytes = c.vm.Model().ReadByteRegion(c.arguments[1].ref, off, n);
        if (local_candidate) {
            if (const auto expected = local_license(bytes)) {
                // Reuse the digest already accumulated by update(). No message
                // buffering, extra hashing or lookup is added to that hot path.
                Owned<EVP_MD_CTX, EVP_MD_CTX_free> copy(EVP_MD_CTX_new(), EVP_MD_CTX_free);
                std::array<unsigned char, EVP_MAX_MD_SIZE> hash{};
                unsigned hash_size{};
                Check(copy && EVP_MD_CTX_copy_ex(copy.get(), p->value) == 1 &&
                          EVP_DigestFinal_ex(copy.get(), hash.data(), &hash_size) == 1,
                      "Ljava/security/SignatureException;", "local license digest failed");
                if (hash_size == expected->digest.size() &&
                    CRYPTO_memcmp(hash.data(), expected->digest.data(), hash_size) == 0) {
                    if (auto* ledger = c.vm.Ledger())
                        ledger->RecordWarning(expected->accepted ? "google_play.license.local_verified"
                                                                 : "google_play.license.local_rejected",
                                              0);
                    if (expected->accepted) return VmValue::Int(1);
                }
            }
        }
        if (n != RSA_size(rsa.get())) return VmValue::Int(0);
        const int result = EVP_VerifyFinal(p->value, reinterpret_cast<const unsigned char*>(bytes.data()),
                                           static_cast<unsigned>(n), k->value);
        Check(result >= 0, "Ljava/security/SignatureException;", "EVP_VerifyFinal failed");
        return VmValue::Int(result);
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
