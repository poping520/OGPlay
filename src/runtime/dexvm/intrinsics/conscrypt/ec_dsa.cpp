#include "shared.h"
#include <algorithm>
#include <openssl/core_names.h>
#include <openssl/dsa.h>
#include <openssl/ec.h>
#include <openssl/param_build.h>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
constexpr auto kInvalidKey = "Ljava/security/InvalidKeyException;";
constexpr auto kRuntime = "Ljava/lang/RuntimeException;";
constexpr auto kOutOfMemory = "Ljava/lang/OutOfMemoryError;";
using Ec = Owned<EC_KEY, EC_KEY_free>;
using Pkey = Owned<EVP_PKEY, EVP_PKEY_free>;

struct Group final : ConscryptRuntime::Resource {
    Owned<EC_GROUP, EC_GROUP_clear_free> value;

    explicit Group(EC_GROUP* group) : value(group, EC_GROUP_clear_free) {}
};

struct Point final : ConscryptRuntime::Resource {
    Owned<EC_POINT, EC_POINT_clear_free> value;

    explicit Point(EC_POINT* point) : value(point, EC_POINT_clear_free) {}
};

VmValue NewGroup(Call& c, EC_GROUP* group) {
    Check(group != nullptr, kRuntime, "EC group creation failed");
    return VmValue::Long(c.vm.Conscrypt().Add(std::make_shared<Group>(group)));
}

VmValue NewPoint(Call& c, EC_POINT* point) {
    Check(point != nullptr, kRuntime, "EC point creation failed");
    return VmValue::Long(c.vm.Conscrypt().Add(std::make_shared<Point>(point)));
}

EVP_PKEY* KeyAt(Call& c, std::size_t index = 0) {
    return c.vm.Conscrypt().Get<Key>(c.arguments[index].AsLong(), "invalid EVP_PKEY token")->value;
}

const EC_KEY* EcKey(EVP_PKEY* key) {
    const auto* ec = EVP_PKEY_get0_EC_KEY(key);
    Check(ec && EC_KEY_get0_group(ec), kInvalidKey, "not an EC key");
    return ec;
}

// EC_KEY_get0_group borrows the group through the key token. Only an owned
// group can be mutated or freed. All accesses stay under the VM execution lock.
const EC_GROUP* GroupAt(Call& c, std::size_t index = 0) {
    const auto token = c.arguments[index].AsLong();
    auto resource = c.vm.Conscrypt().Get<ConscryptRuntime::Resource>(token, "invalid EC group token");
    if (auto* group = dynamic_cast<Group*>(resource.get())) return group->value.get();
    if (auto* key = dynamic_cast<Key*>(resource.get())) return EC_KEY_get0_group(EcKey(key->value));
    Fail("Ljava/lang/IllegalStateException;", "invalid EC group token");
}

EC_GROUP* MutableGroup(Call& c) {
    return c.vm.Conscrypt().Get<Group>(c.arguments[0].AsLong(), "invalid owned EC group token")->value.get();
}

EC_POINT* PointAt(Call& c, std::size_t index = 1) {
    return c.vm.Conscrypt().Get<Point>(c.arguments[index].AsLong(), "invalid EC point token")->value.get();
}

Bn Number() {
    Bn value(BN_new(), BN_clear_free);
    Check(value != nullptr, kOutOfMemory, "BN_new failed");
    return value;
}

VmValue Compare(int result) {
    Check(result >= 0, kRuntime, "EC comparison failed");
    return VmValue::Int(result == 0);
}

VmValue CreateEcKey(Call& c, bool generate) {
    const auto* group = GroupAt(c);
    Ec ec(EC_KEY_new(), EC_KEY_free);
    Check(ec && EC_KEY_set_group(ec.get(), group) == 1, kInvalidKey, "EC_KEY_set_group failed");
    if (generate) {
        Check(EC_KEY_generate_key(ec.get()) == 1, kRuntime, "EC_KEY_generate_key failed");
    } else {
        const bool has_public = c.arguments[1].AsLong() != 0;
        if (has_public) Check(EC_KEY_set_public_key(ec.get(), PointAt(c)) == 1, kInvalidKey, "invalid EC public key");
        if (c.arguments[2].ref.IsValid()) {
            auto secret = ReadBn(c, c.arguments[2].ref);
            Check(EC_KEY_set_private_key(ec.get(), secret.get()) == 1, kInvalidKey, "invalid EC private key");
            if (!has_public) {
                Owned<EC_POINT, EC_POINT_clear_free> point(EC_POINT_new(group), EC_POINT_clear_free);
                Check(point && EC_POINT_mul(group, point.get(), secret.get(), nullptr, nullptr, nullptr) == 1 &&
                          EC_KEY_set_public_key(ec.get(), point.get()) == 1,
                      kInvalidKey, "EC public key derivation failed");
            }
        }
        Check(EC_KEY_check_key(ec.get()) == 1, kInvalidKey, "invalid EC key");
    }
    Pkey key(EVP_PKEY_new(), EVP_PKEY_free);
    Check(key && EVP_PKEY_set1_EC_KEY(key.get(), ec.get()) == 1, kRuntime, "EVP_PKEY_set1_EC_KEY failed");
    return VmValue::Long(PublishKey(c, key.release()));
}

VmValue Agree(Call& c) {
    const auto out = c.arguments[0].ref;
    const int offset = c.arguments[1].AsInt();
    Range(c, out, offset, 1);
    const auto* peer = EcKey(KeyAt(c, 2));
    const auto* local = EcKey(KeyAt(c, 3));
    const auto* group = EC_KEY_get0_group(local);
    const auto* point = EC_KEY_get0_public_key(peer);
    Check(point && EC_KEY_get0_private_key(local) && EC_GROUP_cmp(group, EC_KEY_get0_group(peer), nullptr) == 0,
          kInvalidKey, "incompatible ECDH keys");
    const int length = std::min(c.vm.Model().ArrayLength(out) - offset, (EC_GROUP_get_degree(group) + 7) / 8);
    std::vector<unsigned char> secret(static_cast<std::size_t>(length));
    const int written = ECDH_compute_key(secret.data(), secret.size(), point, local, nullptr);
    if (written > 0) Write(c, out, offset, std::span(secret).first(static_cast<std::size_t>(written)));
    OPENSSL_cleanse(secret.data(), secret.size());
    Check(written > 0, kInvalidKey, "ECDH_compute_key failed");
    return VmValue::Int(written);
}

VmValue GenerateDsa(Call& c) {
    Owned<DSA, DSA_free> dsa(DSA_new(), DSA_free);
    Check(dsa != nullptr, kOutOfMemory, "DSA_new failed");
    if (c.arguments[2].ref.IsValid() && c.arguments[3].ref.IsValid() && c.arguments[4].ref.IsValid()) {
        auto g = ReadBn(c, c.arguments[2].ref);
        auto p = ReadBn(c, c.arguments[3].ref);
        auto q = ReadBn(c, c.arguments[4].ref);
        Check(DSA_set0_pqg(dsa.get(), p.get(), q.get(), g.get()) == 1, kInvalidKey, "invalid DSA parameters");
        p.release();
        q.release();
        g.release();
    } else {
        const int bits = c.arguments[0].AsInt();
        Check(bits > 0 && bits <= OPENSSL_DSA_MAX_MODULUS_BITS, "Ljava/lang/IllegalArgumentException;",
              "invalid DSA key size");
        const auto seed = c.arguments[1].ref.IsValid() ? Bytes(c, c.arguments[1].ref) : std::vector<unsigned char>{};
        Check(DSA_generate_parameters_ex(dsa.get(), bits, seed.empty() ? nullptr : seed.data(),
                                         static_cast<int>(seed.size()), nullptr, nullptr, nullptr) == 1,
              kRuntime, "DSA_generate_parameters_ex failed");
    }
    Check(DSA_generate_key(dsa.get()) == 1, kRuntime, "DSA_generate_key failed");
    Pkey key(EVP_PKEY_new(), EVP_PKEY_free);
    Check(key && EVP_PKEY_set1_DSA(key.get(), dsa.get()) == 1, kRuntime, "EVP_PKEY_set1_DSA failed");
    return VmValue::Long(PublishKey(c, key.release()));
}

VmValue ImportDsa(Call& c) {
    // DSA_set0_key requires a public component even for a private-only KeySpec.
    // fromdata accepts the components supplied by the ROM independently.
    constexpr std::array names{OSSL_PKEY_PARAM_FFC_P, OSSL_PKEY_PARAM_FFC_Q, OSSL_PKEY_PARAM_FFC_G,
                               OSSL_PKEY_PARAM_PUB_KEY, OSSL_PKEY_PARAM_PRIV_KEY};
    Check(c.arguments[3].ref.IsValid() || c.arguments[4].ref.IsValid(), kInvalidKey, "missing DSA key");
    Owned<OSSL_PARAM_BLD, OSSL_PARAM_BLD_free> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    Check(builder != nullptr, kOutOfMemory, "DSA parameters");
    std::vector<Bn> values;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i >= 3 && !c.arguments[i].ref.IsValid()) continue;
        values.push_back(ReadBn(c, c.arguments[i].ref));
        Check(OSSL_PARAM_BLD_push_BN(builder.get(), names[i], values.back().get()) == 1, kRuntime,
              "DSA parameter conversion failed");
    }
    Owned<OSSL_PARAM, OSSL_PARAM_free> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    Owned<EVP_PKEY_CTX, EVP_PKEY_CTX_free> ctx(EVP_PKEY_CTX_new_from_name(nullptr, "DSA", nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* key{};
    Check(ctx && params && EVP_PKEY_fromdata_init(ctx.get()) == 1 &&
              EVP_PKEY_fromdata(ctx.get(), &key, EVP_PKEY_KEYPAIR, params.get()) == 1,
          kInvalidKey, "invalid DSA key");
    return VmValue::Long(PublishKey(c, key));
}

VmValue DsaParams(Call& c) {
    auto* key = KeyAt(c);
    Check(EVP_PKEY_base_id(key) == EVP_PKEY_DSA, kInvalidKey, "not a DSA key");
    if (!EVP_PKEY_get0_provider(key)) {
        const auto* dsa = EVP_PKEY_get0_DSA(key);
        Check(dsa != nullptr, kInvalidKey, "invalid DSA key");
        return BnParams(c, std::array{DSA_get0_g(dsa), DSA_get0_p(dsa), DSA_get0_q(dsa), DSA_get0_pub_key(dsa),
                                      DSA_get0_priv_key(dsa)});
    }
    constexpr std::array names{OSSL_PKEY_PARAM_FFC_G, OSSL_PKEY_PARAM_FFC_P, OSSL_PKEY_PARAM_FFC_Q,
                               OSSL_PKEY_PARAM_PUB_KEY, OSSL_PKEY_PARAM_PRIV_KEY};
    std::array<const BIGNUM*, 5> fields{};
    std::vector<Bn> values;
    for (std::size_t i = 0; i < names.size(); ++i) {
        BIGNUM* number{};
        if (EVP_PKEY_get_bn_param(key, names[i], &number) == 1) {
            values.emplace_back(number, BN_clear_free);
            fields[i] = number;
        }
    }
    return BnParams(c, fields);
}

VmValue PrintKey(Call& c, bool priv) {
    auto* key = KeyAt(c);
    Owned<BIO, BIO_free> bio(BIO_new(BIO_s_mem()), BIO_free);
    Check(bio != nullptr, kOutOfMemory, "BIO_new failed");
    auto print = priv ? EVP_PKEY_print_private : EVP_PKEY_print_public;
    Check(print(bio.get(), key, 0, nullptr) == 1, kRuntime, "EVP_PKEY_print failed");
    char* data{};
    const auto length = BIO_get_mem_data(bio.get(), &data);
    Check(length > 0, kRuntime, "empty EVP_PKEY description");
    return VmValue::Ref(c.vm.NewStringUtf8(std::string_view(data, static_cast<std::size_t>(length))));
}
}  // namespace

void AddEcDsa(Builder& b) {
    Bind(b, "EC_GROUP_new_by_curve_name", "(Ljava/lang/String;)J", [](Call& c) {
        const auto name = Text(c, c.arguments[0].ref, "curve name == null");
        const int nid = OBJ_sn2nid(name.c_str());
        auto* group = nid == NID_undef ? nullptr : EC_GROUP_new_by_curve_name(nid);
        return group ? NewGroup(c, group) : VmValue::Long(0);
    });
    Bind(b, "EC_GROUP_new_curve", "(I[B[B[B)J", [](Call& c) {
        auto p = ReadBn(c, c.arguments[1].ref);
        auto a = ReadBn(c, c.arguments[2].ref);
        auto coefficient = ReadBn(c, c.arguments[3].ref);
        switch (c.arguments[0].AsInt()) {
        case 1: return NewGroup(c, EC_GROUP_new_curve_GFp(p.get(), a.get(), coefficient.get(), nullptr));
        case 2: return NewGroup(c, EC_GROUP_new_curve_GF2m(p.get(), a.get(), coefficient.get(), nullptr));
        default: Fail(kRuntime, "invalid EC group type");
        }
    });
    Bind(b, "EC_GROUP_dup", "(J)J", [](Call& c) { return NewGroup(c, EC_GROUP_dup(GroupAt(c))); });
    Bind(b, "EC_GROUP_clear_free", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Group>(c.arguments[0].AsLong(), "invalid owned EC group token");
        return VmValue::Void();
    });
    Bind(b, "EC_GROUP_cmp", "(JJ)Z", [](Call& c) { return Compare(EC_GROUP_cmp(GroupAt(c), GroupAt(c, 1), nullptr)); });
    Bind(b, "EC_GROUP_get_curve", "(J)[[B", [](Call& c) {
        auto p = Number(), a = Number(), coefficient = Number();
        Check(EC_GROUP_get_curve(GroupAt(c), p.get(), a.get(), coefficient.get(), nullptr) == 1, kRuntime,
              "EC_GROUP_get_curve failed");
        return BnParams(c, std::array{p.get(), a.get(), coefficient.get()});
    });
    Bind(b, "EC_GROUP_get_curve_name", "(J)Ljava/lang/String;", [](Call& c) {
        const int nid = EC_GROUP_get_curve_name(GroupAt(c));
        const auto* name = nid == NID_undef ? nullptr : OBJ_nid2sn(nid);
        return VmValue::Ref(name ? c.vm.NewStringUtf8(name) : VmObjectRef{});
    });
    Bind(b, "EC_GROUP_get_degree", "(J)I", [](Call& c) { return VmValue::Int(EC_GROUP_get_degree(GroupAt(c))); });
    Bind(b, "EC_GROUP_get_generator", "(J)J", [](Call& c) {
        const auto* group = GroupAt(c);
        const auto* point = EC_GROUP_get0_generator(group);
        Check(point != nullptr, kRuntime, "missing EC generator");
        return NewPoint(c, EC_POINT_dup(point, group));
    });
    Bind(b, "EC_GROUP_get_order", "(J)[B",
         [](Call& c) { return VmValue::Ref(BnBytes(c, EC_GROUP_get0_order(GroupAt(c)))); });
    Bind(b, "EC_GROUP_get_cofactor", "(J)[B",
         [](Call& c) { return VmValue::Ref(BnBytes(c, EC_GROUP_get0_cofactor(GroupAt(c)))); });
    Bind(b, "EC_GROUP_set_asn1_flag", "(JI)V", [](Call& c) {
        EC_GROUP_set_asn1_flag(MutableGroup(c), c.arguments[1].AsInt());
        return VmValue::Void();
    });
    Bind(b, "EC_GROUP_set_generator", "(JJ[B[B)V", [](Call& c) {
        auto order = ReadBn(c, c.arguments[2].ref), cofactor = ReadBn(c, c.arguments[3].ref);
        Check(EC_GROUP_set_generator(MutableGroup(c), PointAt(c), order.get(), cofactor.get()) == 1, kRuntime,
              "EC_GROUP_set_generator failed");
        return VmValue::Void();
    });
    Bind(b, "EC_GROUP_set_point_conversion_form", "(JI)V", [](Call& c) {
        const auto form = c.arguments[1].AsInt();
        Check(form == POINT_CONVERSION_COMPRESSED || form == POINT_CONVERSION_UNCOMPRESSED ||
                  form == POINT_CONVERSION_HYBRID,
              kRuntime, "invalid EC point conversion form");
        EC_GROUP_set_point_conversion_form(MutableGroup(c), static_cast<point_conversion_form_t>(form));
        return VmValue::Void();
    });
    Bind(b, "get_EC_GROUP_type", "(J)I", [](Call& c) {
        switch (EC_GROUP_get_field_type(GroupAt(c))) {
        case NID_X9_62_prime_field: return VmValue::Int(1);
        case NID_X9_62_characteristic_two_field: return VmValue::Int(2);
        default: Fail(kRuntime, "unknown EC field type");
        }
    });
    Bind(b, "EC_POINT_new", "(J)J", [](Call& c) { return NewPoint(c, EC_POINT_new(GroupAt(c))); });
    Bind(b, "EC_POINT_clear_free", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Point>(c.arguments[0].AsLong(), "invalid EC point token");
        return VmValue::Void();
    });
    Bind(b, "EC_POINT_cmp", "(JJJ)Z",
         [](Call& c) { return Compare(EC_POINT_cmp(GroupAt(c), PointAt(c), PointAt(c, 2), nullptr)); });
    Bind(b, "EC_POINT_get_affine_coordinates", "(JJ)[[B", [](Call& c) {
        auto x = Number(), y = Number();
        Check(EC_POINT_get_affine_coordinates(GroupAt(c), PointAt(c), x.get(), y.get(), nullptr) == 1, kRuntime,
              "invalid EC point");
        return BnParams(c, std::array{x.get(), y.get()});
    });
    Bind(b, "EC_POINT_set_affine_coordinates", "(JJ[B[B)V", [](Call& c) {
        auto x = ReadBn(c, c.arguments[2].ref), y = ReadBn(c, c.arguments[3].ref);
        Check(EC_POINT_set_affine_coordinates(GroupAt(c), PointAt(c), x.get(), y.get(), nullptr) == 1, kRuntime,
              "invalid EC point");
        return VmValue::Void();
    });
    Bind(b, "EC_KEY_generate_key", "(J)J", [](Call& c) { return CreateEcKey(c, true); });
    Bind(b, "EVP_PKEY_new_EC_KEY", "(JJ[B)J", [](Call& c) { return CreateEcKey(c, false); });
    Bind(b, "EC_KEY_get0_group", "(J)J", [](Call& c) {
        EcKey(KeyAt(c));
        return c.arguments[0];
    });
    Bind(b, "EC_KEY_get_private_key", "(J)[B", [](Call& c) {
        const auto* secret = EC_KEY_get0_private_key(EcKey(KeyAt(c)));
        Check(secret != nullptr, kInvalidKey, "missing EC private key");
        return VmValue::Ref(BnBytes(c, secret));
    });
    Bind(b, "EC_KEY_get_public_key", "(J)J", [](Call& c) {
        const auto* key = EcKey(KeyAt(c));
        const auto* point = EC_KEY_get0_public_key(key);
        Check(point != nullptr, kInvalidKey, "missing EC public key");
        return NewPoint(c, EC_POINT_dup(point, EC_KEY_get0_group(key)));
    });
    Bind(b, "ECDH_compute_key", "([BIJJ)I", Agree);
    Bind(b, "DSA_generate_key", "(I[B[B[B[B)J", GenerateDsa);
    Bind(b, "EVP_PKEY_new_DSA", "([B[B[B[B[B)J", ImportDsa);
    Bind(b, "get_DSA_params", "(J)[[B", DsaParams);
    Bind(b, "EVP_PKEY_print_public", "(J)Ljava/lang/String;", [](Call& c) { return PrintKey(c, false); });
    Bind(b, "EVP_PKEY_print_private", "(J)Ljava/lang/String;", [](Call& c) { return PrintKey(c, true); });
    Bind(b, "OBJ_txt2nid_longName", "(Ljava/lang/String;)Ljava/lang/String;", [](Call& c) {
        const int nid = OBJ_txt2nid(Text(c, c.arguments[0].ref, "name == null").c_str());
        const auto* name = nid == NID_undef ? nullptr : OBJ_nid2ln(nid);
        return VmValue::Ref(name ? c.vm.NewStringUtf8(name) : VmObjectRef{});
    });
    Bind(b, "OBJ_txt2nid_oid", "(Ljava/lang/String;)Ljava/lang/String;", [](Call& c) {
        const int nid = OBJ_txt2nid(Text(c, c.arguments[0].ref, "name == null").c_str());
        if (nid == NID_undef) return VmValue::Ref(VmObjectRef{});
        char oid[128]{};
        const int n = OBJ_obj2txt(oid, sizeof(oid), OBJ_nid2obj(nid), 1);
        Check(n >= 0 && n < static_cast<int>(sizeof(oid)), kRuntime, "invalid OID");
        return VmValue::Ref(c.vm.NewStringUtf8(oid));
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
