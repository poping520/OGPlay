#include "shared.h"
#include <ctime>
#include <memory>
#include <string>
#include <utility>
#include "ogplay/runtime/net/guest_network.h"
#include <algorithm>
#include <cstring>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
constexpr auto kCertError = "Ljava/security/cert/CertificateException;";

std::shared_ptr<Certificate> Cert(Call& c, std::size_t index = 0) {
    return c.vm.Conscrypt().Get<Certificate>(c.arguments[index].AsLong(), "invalid X509 token");
}

template <class F>
VmObjectRef Der(Call& c, F encode) {
    int n = encode(nullptr);
    Check(n > 0 && n <= static_cast<int>(kMaxEncoding), "Ljava/security/cert/CertificateEncodingException;",
          "could not encode certificate");
    std::vector<unsigned char> bytes(static_cast<std::size_t>(n));
    auto* p = bytes.data();
    Check(encode(&p) == n, "Ljava/security/cert/CertificateEncodingException;", "could not encode certificate");
    return ByteArray(c, bytes);
}

std::string Oid(const ASN1_OBJECT* oid) {
    if (!oid) return {};
    std::string s(static_cast<std::size_t>(OBJ_obj2txt(nullptr, 0, oid, 1)) + 1, '\0');
    int n = OBJ_obj2txt(s.data(), static_cast<int>(s.size()), oid, 1);
    s.resize(static_cast<std::size_t>(std::max(0, n)));
    return s;
}

VmObjectRef Bits(Call& c, const ASN1_BIT_STRING* bits) {
    if (!bits) return VmObjectRef{};
    int size = ASN1_STRING_length(bits) * 8;
    if (bits->flags & ASN1_STRING_FLAG_BITS_LEFT) size -= static_cast<int>(bits->flags & 7);
    auto a = c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[Z"), JniPrimitiveKind::boolean, size);
    auto bytes = c.vm.Model().PrimitiveArrayBytes(a);
    for (int i = 0; i < size; ++i)
        bytes[static_cast<std::size_t>(i)] = static_cast<std::byte>(ASN1_BIT_STRING_get_bit(bits, i));
    return a;
}

struct Time final : ConscryptRuntime::Resource {
    std::weak_ptr<Certificate> cert;
    bool after;

    Time(std::shared_ptr<Certificate> p, bool a) : cert(std::move(p)), after(a) {}
};

struct OutputBio final : ConscryptRuntime::Resource {
    VmObjectRef stream;

    explicit OutputBio(VmObjectRef value) : stream(value) {}

    void VisitRoots(const VmRootVisitor& visitor) const override { visitor(stream); }
};

VmValue AltNames(Call& c) {
    auto cert = Cert(c);
    int which = c.arguments[1].AsInt();
    if (which != 1 && which != 2) Fail("Ljava/lang/IllegalArgumentException;", "unknown GENERAL_NAME stack");
    Owned<GENERAL_NAMES, GENERAL_NAMES_free> names(
        static_cast<GENERAL_NAMES*>(
            X509_get_ext_d2i(cert->value, which == 1 ? NID_subject_alt_name : NID_issuer_alt_name, nullptr, nullptr)),
        GENERAL_NAMES_free);
    if (!names || !sk_GENERAL_NAME_num(names.get())) return VmValue::Ref(VmObjectRef{});
    auto result = c.vm.Model().NewObjectArray(c.vm.Linker().ResolveDescriptor("[[Ljava/lang/Object;"),
                                              c.vm.Linker().ResolveDescriptor("[Ljava/lang/Object;"),
                                              sk_GENERAL_NAME_num(names.get()));
    const auto roots = c.vm.ProtectReferences(std::array{result});
    for (int i = 0; i < sk_GENERAL_NAME_num(names.get()); ++i) {
        auto* name = sk_GENERAL_NAME_value(names.get(), i);
        auto pair = c.vm.Model().NewObjectArray(c.vm.Linker().ResolveDescriptor("[Ljava/lang/Object;"),
                                                c.vm.Linker().ResolveDescriptor("Ljava/lang/Object;"), 2);
        c.vm.Model().SetObjectElement(result, i, pair);
        auto boxed =
            Direct(c, "Ljava/lang/Integer;", "valueOf", "(I)Ljava/lang/Integer;", {VmValue::Int(name->type)}).ref;
        c.vm.Model().SetObjectElement(pair, 0, boxed);
        VmObjectRef value;
        switch (name->type) {
        case GEN_EMAIL:
        case GEN_DNS:
        case GEN_URI: {
            auto* str = name->d.ia5;
            const auto* p = ASN1_STRING_get0_data(str);
            const int size = ASN1_STRING_length(str);
            if (std::find(p, p + size, 0) != p + size)
                Fail("Ljava/security/cert/CertificateParsingException;", "invalid GENERAL_NAME string");
            value = c.vm.NewStringUtf8({reinterpret_cast<const char*>(p), static_cast<std::size_t>(size)});
            break;
        }
        case GEN_DIRNAME: {
            Owned<BIO, BIO_free> bio(BIO_new(BIO_s_mem()), BIO_free);
            X509_NAME_print_ex(bio.get(), name->d.directoryName, 0, XN_FLAG_RFC2253);
            char* p{};
            auto n = BIO_get_mem_data(bio.get(), &p);
            value = c.vm.NewStringUtf8({p, static_cast<std::size_t>(n)});
            break;
        }
        case GEN_RID: value = c.vm.NewStringUtf8(Oid(name->d.registeredID)); break;
        case GEN_IPADD: {
            auto* ip = name->d.iPAddress;
            int n = ASN1_STRING_length(ip);
            if (n != 4 && n != 16) Fail("Ljava/security/cert/CertificateParsingException;", "invalid IP address");
            net::GuestSocketAddress addr;
            addr.family = n == 4 ? net::kAfInet : net::kAfInet6;
            std::memcpy(addr.address.data(), ASN1_STRING_get0_data(ip), static_cast<std::size_t>(n));
            value = c.vm.NewStringUtf8(net::FormatNumericAddress(addr));
            break;
        }
        default: value = Der(c, [&](unsigned char** p) { return i2d_GENERAL_NAME(name, p); }); break;
        }
        c.vm.Model().SetObjectElement(pair, 1, value);
    }
    return VmValue::Ref(result);
}
}  // namespace

void AddX509(Builder& b) {
    (void)b;
    Bind(b, "d2i_X509", "([B)J", [](Call& c) {
        auto bytes = Encoding(c, c.arguments[0].ref, kCertError);
        const auto* p = bytes.data();
        Owned<X509, X509_free> cert(d2i_X509(nullptr, &p, static_cast<long>(bytes.size())), X509_free);
        Check(cert && p == bytes.data() + bytes.size(), kCertError, "certificate DER is invalid");
        return VmValue::Long(c.vm.Conscrypt().Add(std::make_shared<Certificate>(cert.release())));
    });
    Bind(b, "X509_free", "(J)V", [](Call& c) {
        auto p = Cert(c);
        for (auto token : {p->before, p->after})
            if (token) c.vm.Conscrypt().Free<Time>(token, "invalid ASN1_TIME token");
        c.vm.Conscrypt().Free<Certificate>(c.arguments[0].AsLong(), "invalid X509 token");
        return VmValue::Void();
    });
    Bind(b, "i2d_X509", "(J)[B", [](Call& c) {
        auto p = Cert(c);
        return VmValue::Ref(Der(c, [&](unsigned char** out) { return i2d_X509(p->value, out); }));
    });
    Bind(b, "X509_get_subject_name", "(J)[B", [](Call& c) {
        auto p = Cert(c);
        return VmValue::Ref(
            Der(c, [&](unsigned char** out) { return i2d_X509_NAME(X509_get_subject_name(p->value), out); }));
    });
    Bind(b, "X509_get_issuer_name", "(J)[B", [](Call& c) {
        auto p = Cert(c);
        return VmValue::Ref(
            Der(c, [&](unsigned char** out) { return i2d_X509_NAME(X509_get_issuer_name(p->value), out); }));
    });
    Bind(b, "X509_get_serialNumber", "(J)[B", [](Call& c) {
        auto p = Cert(c);
        auto* serial = X509_get_serialNumber(p->value);
        int n = i2d_ASN1_INTEGER(serial, nullptr);
        std::vector<unsigned char> bytes(static_cast<std::size_t>(n));
        auto* out = bytes.data();
        i2d_ASN1_INTEGER(serial, &out);
        std::size_t start = 2;
        if (bytes[1] & 128) start += bytes[1] & 127;
        return VmValue::Ref(ByteArray(c, std::span(bytes).subspan(start)));
    });
    Bind(b, "X509_get_version", "(J)J", [](Call& c) { return VmValue::Long(X509_get_version(Cert(c)->value)); });
    for (bool after : {false, true})
        Bind(b, after ? "X509_get_notAfter" : "X509_get_notBefore", "(J)J", [after](Call& c) {
            auto p = Cert(c);
            auto& token = after ? p->after : p->before;
            if (!token) token = c.vm.Conscrypt().Add(std::make_shared<Time>(p, after));
            return VmValue::Long(token);
        });
    Bind(b, "ASN1_TIME_to_Calendar", "(JLjava/util/Calendar;)V", [](Call& c) {
        auto p = c.vm.Conscrypt().Get<Time>(c.arguments[0].AsLong(), "invalid ASN1_TIME token");
        auto cal = c.arguments[1].ref;
        Check(cal.IsValid(), "Ljava/lang/NullPointerException;", "calendar == null");
        auto cert = p->cert.lock();
        Check(cert != nullptr, "Ljava/lang/IllegalStateException;", "invalid ASN1_TIME token");
        std::tm time{};
        Check(ASN1_TIME_to_tm(p->after ? X509_get0_notAfter(cert->value) : X509_get0_notBefore(cert->value), &time) ==
                  1,
              kCertError, "invalid certificate time");
        InvokeGuest(c.vm, cal, "set", "(IIIIII)V",
                    {VmValue::Int(time.tm_year + 1900), VmValue::Int(time.tm_mon), VmValue::Int(time.tm_mday),
                     VmValue::Int(time.tm_hour), VmValue::Int(time.tm_min), VmValue::Int(time.tm_sec)});
        return VmValue::Void();
    });
    Bind(b, "get_X509_cert_info_enc", "(J)[B", [](Call& c) {
        auto p = Cert(c);
        return VmValue::Ref(Der(c, [&](unsigned char** out) { return i2d_re_X509_tbs(p->value, out); }));
    });
    Bind(b, "get_X509_signature", "(J)[B", [](Call& c) {
        const ASN1_BIT_STRING* bits{};
        X509_get0_signature(&bits, nullptr, Cert(c)->value);
        return VmValue::Ref(
            ByteArray(c, {ASN1_STRING_get0_data(bits), static_cast<std::size_t>(ASN1_STRING_length(bits))}));
    });
    Bind(b, "get_X509_sig_alg_oid", "(J)Ljava/lang/String;", [](Call& c) {
        const X509_ALGOR* alg{};
        X509_get0_signature(nullptr, &alg, Cert(c)->value);
        return VmValue::Ref(c.vm.NewStringUtf8(Oid(alg->algorithm)));
    });
    Bind(b, "get_X509_sig_alg_parameter", "(J)[B", [](Call& c) {
        const X509_ALGOR* alg{};
        X509_get0_signature(nullptr, &alg, Cert(c)->value);
        if (!alg->parameter) return VmValue::Ref(VmObjectRef{});
        return VmValue::Ref(Der(c, [&](unsigned char** p) { return i2d_ASN1_TYPE(alg->parameter, p); }));
    });
    Bind(b, "get_X509_pubkey_oid", "(J)Ljava/lang/String;", [](Call& c) {
        ASN1_OBJECT* oid{};
        X509_PUBKEY_get0_param(&oid, nullptr, nullptr, nullptr, X509_get_X509_PUBKEY(Cert(c)->value));
        return VmValue::Ref(c.vm.NewStringUtf8(Oid(oid)));
    });
    Bind(b, "i2d_X509_PUBKEY", "(J)[B", [](Call& c) {
        auto p = Cert(c);
        return VmValue::Ref(
            Der(c, [&](unsigned char** out) { return i2d_X509_PUBKEY(X509_get_X509_PUBKEY(p->value), out); }));
    });
    Bind(b, "X509_get_pubkey", "(J)J", [](Call& c) {
        Owned<EVP_PKEY, EVP_PKEY_free> key(X509_get_pubkey(Cert(c)->value), EVP_PKEY_free);
        if (!key || EVP_PKEY_base_id(key.get()) != EVP_PKEY_RSA) {
            if (c.vm.Ledger()) c.vm.Ledger()->RecordUnimplemented("dexvm.conscrypt.x509.non_rsa_pubkey", 0);
            Fail("Ljava/security/NoSuchAlgorithmException;", "unsupported X509 public key type");
        }
        return VmValue::Long(PublishKey(c, key.release()));
    });
    Bind(b, "X509_cmp", "(JJ)I", [](Call& c) { return VmValue::Int(X509_cmp(Cert(c)->value, Cert(c, 1)->value)); });
    Bind(b, "X509_check_issued", "(JJ)I",
         [](Call& c) { return VmValue::Int(X509_check_issued(Cert(c)->value, Cert(c, 1)->value)); });
    Bind(b, "X509_verify", "(JJ)V", [](Call& c) {
        auto key = c.vm.Conscrypt().Get<Key>(c.arguments[1].AsLong(), "invalid EVP_PKEY token");
        Check(X509_verify(Cert(c)->value, key->value) == 1, "Ljava/security/SignatureException;",
              "signature did not verify");
        return VmValue::Void();
    });
    Bind(b, "get_X509_hashCode", "(J)I", [](Call& c) {
        return VmValue::Int(static_cast<std::int32_t>([&] {
            std::array<unsigned char, 20> digest{};
            unsigned size{};
            Check(X509_digest(Cert(c)->value, EVP_sha1(), digest.data(), &size) == 1, kCertError,
                  "certificate hash failed");
            std::uint32_t hash{};
            for (auto value : digest)
                hash = 31U * hash + value;
            return hash;
        }()));
    });
    Bind(b, "get_X509_ex_flags", "(J)I",
         [](Call& c) { return VmValue::Int(static_cast<std::int32_t>(X509_get_extension_flags(Cert(c)->value))); });
    Bind(b, "get_X509_ex_pathlen", "(J)I",
         [](Call& c) { return VmValue::Int(static_cast<std::int32_t>(X509_get_pathlen(Cert(c)->value))); });
    Bind(b, "get_X509_ex_kusage", "(J)[Z", [](Call& c) {
        Owned<ASN1_BIT_STRING, ASN1_BIT_STRING_free> bits(
            static_cast<ASN1_BIT_STRING*>(X509_get_ext_d2i(Cert(c)->value, NID_key_usage, nullptr, nullptr)),
            ASN1_BIT_STRING_free);
        return VmValue::Ref(Bits(c, bits.get()));
    });
    for (bool issuer : {false, true})
        Bind(b, issuer ? "get_X509_issuerUID" : "get_X509_subjectUID", "(J)[Z", [issuer](Call& c) {
            const ASN1_BIT_STRING *a{}, *d{};
            X509_get0_uids(Cert(c)->value, &a, &d);
            return VmValue::Ref(Bits(c, issuer ? a : d));
        });
    Bind(b, "get_X509_ex_xkusage", "(J)[Ljava/lang/String;", [](Call& c) {
        Owned<EXTENDED_KEY_USAGE, EXTENDED_KEY_USAGE_free> usage(
            static_cast<EXTENDED_KEY_USAGE*>(X509_get_ext_d2i(Cert(c)->value, NID_ext_key_usage, nullptr, nullptr)),
            EXTENDED_KEY_USAGE_free);
        if (!usage) return VmValue::Ref(VmObjectRef{});
        std::vector<std::string> names;
        for (int i = 0; i < sk_ASN1_OBJECT_num(usage.get()); ++i)
            names.push_back(Oid(sk_ASN1_OBJECT_value(usage.get(), i)));
        return VmValue::Ref(NewStringArray(c.vm, names));
    });
    Bind(b, "get_X509_ext_oids", "(JI)[Ljava/lang/String;", [](Call& c) {
        auto cert = Cert(c);
        std::vector<std::string> names;
        int critical = c.arguments[1].AsInt();
        for (int i = 0; i < X509_get_ext_count(cert->value); ++i) {
            auto* ext = X509_get_ext(cert->value, i);
            if (X509_EXTENSION_get_critical(ext) == critical) names.push_back(Oid(X509_EXTENSION_get_object(ext)));
        }
        return VmValue::Ref(NewStringArray(c.vm, names));
    });
    Bind(b, "X509_get_ext_oid", "(JLjava/lang/String;)[B", [](Call& c) {
        auto cert = Cert(c);
        auto oid = Text(c, c.arguments[1].ref, "oid == null");
        Owned<ASN1_OBJECT, ASN1_OBJECT_free> obj(OBJ_txt2obj(oid.c_str(), 1), ASN1_OBJECT_free);
        if (!obj) return VmValue::Ref(VmObjectRef{});
        int index = X509_get_ext_by_OBJ(cert->value, obj.get(), -1);
        if (index < 0) return VmValue::Ref(VmObjectRef{});
        auto* value = X509_EXTENSION_get_data(X509_get_ext(cert->value, index));
        return VmValue::Ref(Der(c, [&](unsigned char** p) { return i2d_ASN1_OCTET_STRING(value, p); }));
    });
    Bind(b, "get_X509_GENERAL_NAME_stack", "(JI)[[Ljava/lang/Object;", AltNames);
    Bind(b, "create_BIO_OutputStream", "(Ljava/io/OutputStream;)J", [](Call& c) {
        auto stream = c.arguments[0].ref;
        Check(stream.IsValid(), "Ljava/lang/NullPointerException;", "stream == null");
        return VmValue::Long(c.vm.Conscrypt().Add(std::make_shared<OutputBio>(stream)));
    });
    Bind(b, "BIO_free", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<OutputBio>(c.arguments[0].AsLong(), "bio == null");
        return VmValue::Void();
    });
    Bind(b, "X509_print_ex", "(JJJJ)V", [](Call& c) {
        auto sink = c.vm.Conscrypt().Get<OutputBio>(c.arguments[0].AsLong(), "bio == null");
        auto cert = Cert(c, 1);
        Owned<BIO, BIO_free> memory(BIO_new(BIO_s_mem()), BIO_free);
        Check(memory != nullptr, "Ljava/lang/OutOfMemoryError;", "BIO allocation failed");
        Check(X509_print_ex(memory.get(), cert->value, static_cast<unsigned long>(c.arguments[2].AsLong()),
                            static_cast<unsigned long>(c.arguments[3].AsLong())) == 1,
              kCertError, "X509_print_ex failed");
        char* data{};
        const auto count = BIO_get_mem_data(memory.get(), &data);
        auto bytes = ByteArray(c, {reinterpret_cast<const unsigned char*>(data), static_cast<std::size_t>(count)});
        InvokeGuest(c.vm, sink->stream, "write", "([B)V", {VmValue::Ref(bytes)});
        return VmValue::Void();
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
