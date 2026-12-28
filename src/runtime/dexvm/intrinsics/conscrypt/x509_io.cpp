#include "shared.h"
#include <openssl/asn1t.h>
#include <openssl/pem.h>
#include <algorithm>
#include <cstring>
#include <exception>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
constexpr auto kParse = "Ljava/security/cert/CertificateParsingException;";
constexpr auto kMemory = "Ljava/lang/OutOfMemoryError;";

struct InputBio final : StreamBio {
    using StreamBio::StreamBio;
};

struct Crl final : ConscryptRuntime::Resource {
    Owned<X509_CRL, X509_CRL_free> value;

    explicit Crl(X509_CRL* crl) : value(crl, X509_CRL_free) {}
};

// One adapter per synchronous decoder invocation. Guest exceptions may not unwind
// through OpenSSL, whose C stack owns partially allocated decoder state.
struct Reader {
    Call& call;
    std::shared_ptr<InputBio> input;
    std::exception_ptr error;
    bool eof{};

    static int Transfer(BIO* bio, char* out, int size, bool line) noexcept {
        auto& self = *static_cast<Reader*>(BIO_get_data(bio));
        if (self.error) return -1;
        try {
            const int capacity = std::min(size - int(line), 65536);
            if (capacity <= 0) return 0;
            auto& vm = self.call.vm;
            auto bytes =
                vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte, capacity);
            auto keep = vm.ProtectReferences(std::array{bytes, self.input->stream});
            int n = InvokeGuest(vm, self.input->stream, line ? "gets" : "read", "([B)I", {VmValue::Ref(bytes)}).AsInt();
            Check(n >= -1 && n <= capacity, "Ljava/io/IOException;", "invalid input stream read count");
            self.eof = n <= 0;
            n = std::max(0, n);
            if (n) std::memcpy(out, vm.Model().PrimitiveArrayBytes(bytes).data(), static_cast<std::size_t>(n));
            if (line) out[n] = 0;
            return n;
        } catch (...) {
            self.error = std::current_exception();
            return -1;
        }
    }
};

const BIO_METHOD* InputMethod() {
    static const auto method = [] {
        Owned<BIO_METHOD, BIO_meth_free> m(
            BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "guest InputStream"), BIO_meth_free);
        Check(m &&
                  BIO_meth_set_read(m.get(), [](BIO* b, char* p, int n) { return Reader::Transfer(b, p, n, false); }) &&
                  BIO_meth_set_gets(m.get(), [](BIO* b, char* p, int n) { return Reader::Transfer(b, p, n, true); }) &&
                  BIO_meth_set_ctrl(m.get(),
                                    [](BIO* b, int cmd, long, void*) -> long {
                                        return cmd == BIO_CTRL_EOF && static_cast<Reader*>(BIO_get_data(b))->eof;
                                    }),
              kMemory, "could not initialize stream BIO");
        return m;
    }();
    return method.get();
}

template <class F>
auto Read(Call& c, F decode) {
    Reader reader{c, c.vm.Conscrypt().Get<InputBio>(c.arguments[0].AsLong(), "invalid input BIO"), {}, false};
    Owned<BIO, BIO_free> bio(BIO_new(InputMethod()), BIO_free);
    Check(bool(bio), kMemory, "BIO allocation failed");
    BIO_set_data(bio.get(), &reader);
    BIO_set_init(bio.get(), 1);
    auto result = decode(bio.get());
    if (reader.error) std::rethrow_exception(reader.error);
    return result;
}

template <class Resource, class OwnedValue>
auto Publish(Call& c, OwnedValue value) {
    Check(bool(value), kParse, "certificate decoding failed");
    auto resource = std::make_shared<Resource>(value.get());
    value.release();
    return c.vm.Conscrypt().Add(std::move(resource));
}

using PkiPath = STACK_OF(X509);

ASN1_ITEM_TEMPLATE(PkiPath) = ASN1_EX_TEMPLATE_TYPE(ASN1_TFLG_SEQUENCE_OF, 0, PkiPath, X509)
    ASN1_ITEM_TEMPLATE_END(PkiPath);

template <class Resource, class Get>
VmValue PublishArray(Call& c, int count, Get get) {
    auto result =
        c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[J"), JniPrimitiveKind::long_integer, count);
    std::vector<std::int64_t> tokens;
    tokens.reserve(static_cast<std::size_t>(count));
    try {
        for (int i = 0; i < count; ++i) {
            tokens.push_back(Publish<Resource>(c, get(i)));
            c.vm.Model().SetPrimitiveElement(result, i, static_cast<std::uint64_t>(tokens.back()));
        }
    } catch (...) {
        for (auto token : tokens)
            c.vm.Conscrypt().Free<Resource>(token, "invalid token");
        throw;
    }
    return VmValue::Ref(result);
}

VmValue Certificates(Call& c, STACK_OF(X509) * certs) {
    return PublishArray<Certificate>(c, std::max(0, sk_X509_num(certs)), [&](int i) {
        auto* cert = sk_X509_value(certs, i);
        Check(X509_up_ref(cert) == 1, kMemory, "could not retain certificate");
        return Owned<X509, X509_free>(cert, X509_free);
    });
}

VmValue ReadBag(Call& c, bool pem) {
    auto bag = Read(c, [&](BIO* b) {
        return Owned<PKCS7, PKCS7_free>(
            pem ? PEM_read_bio_PKCS7(b, nullptr, nullptr, nullptr) : d2i_PKCS7_bio(b, nullptr), PKCS7_free);
    });
    Check(bool(bag), kParse, "invalid PKCS7");
    STACK_OF(X509)* certs = nullptr;
    STACK_OF(X509_CRL)* crls = nullptr;
    if (PKCS7_type_is_signed(bag.get())) {
        certs = bag->d.sign->cert;
        crls = bag->d.sign->crl;
    } else if (PKCS7_type_is_signedAndEnveloped(bag.get())) {
        certs = bag->d.signed_and_enveloped->cert;
        crls = bag->d.signed_and_enveloped->crl;
    }
    if (c.arguments[1].AsInt() == 1) return Certificates(c, certs);
    Check(c.arguments[1].AsInt() == 2, "Ljava/lang/IllegalArgumentException;", "invalid PKCS7 selector");
    return PublishArray<Crl>(c, std::max(0, sk_X509_CRL_num(crls)), [&](int i) {
        auto* crl = sk_X509_CRL_value(crls, i);
        Check(X509_CRL_up_ref(crl) == 1, kMemory, "could not retain CRL");
        return Owned<X509_CRL, X509_CRL_free>(crl, X509_CRL_free);
    });
}

VmValue Encode(Call& c, const ASN1_ITEM* item, const void* object) {
    unsigned char* encoded = nullptr;
    int size = ASN1_item_i2d(static_cast<const ASN1_VALUE*>(object), &encoded, item);
    auto release = [](unsigned char* p) { OPENSSL_free(p); };
    std::unique_ptr<unsigned char, decltype(release)> keep(encoded, release);
    Check(size > 0, "Ljava/security/cert/CertificateEncodingException;", "certificate encoding failed");
    return VmValue::Ref(ByteArray(c, {encoded, static_cast<std::size_t>(size)}));
}

template <class F>
void EachCert(Call& c, F append) {
    auto refs = IntrinsicCall(c).NonNullRef(0, "certificates");
    for (int i = 0; i < c.vm.Model().ArrayLength(refs); ++i) {
        const auto token = static_cast<std::int64_t>(c.vm.Model().GetPrimitiveElement(refs, i));
        auto cert = c.vm.Conscrypt().Get<Certificate>(token, "invalid certificate");
        Check(append(cert->value) > 0, kMemory, "could not append certificate");
    }
}
}  // namespace

void AddX509Io(Builder& b) {
    Bind(b, "create_BIO_InputStream", "(Lcom/android/org/conscrypt/OpenSSLBIOInputStream;)J", [](Call& c) {
        return VmValue::Long(
            c.vm.Conscrypt().Add(std::make_shared<InputBio>(IntrinsicCall(c).NonNullRef(0, "stream"))));
    });
    Bind(b, "BIO_read", "(J[B)I", [](Call& c) {
        auto buffer = IntrinsicCall(c).NonNullRef(1, "buffer");
        auto input = c.vm.Conscrypt().Get<InputBio>(c.arguments[0].AsLong(), "invalid input BIO");
        int count = InvokeGuest(c.vm, input->stream, "read", "([B)I", {VmValue::Ref(buffer)}).AsInt();
        Check(count > 0 && count <= c.vm.Model().ArrayLength(buffer), "Ljava/io/IOException;", "BIO_read");
        return VmValue::Int(count);
    });
    for (bool pem : {false, true}) {
        Bind(b, pem ? "PEM_read_bio_X509" : "d2i_X509_bio", "(J)J", [pem](Call& c) {
            return VmValue::Long(Publish<Certificate>(c, Read(c, [pem](BIO* bio) {
                                                          return Owned<X509, X509_free>(
                                                              pem ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)
                                                                  : d2i_X509_bio(bio, nullptr),
                                                              X509_free);
                                                      })));
        });
        Bind(b, pem ? "PEM_read_bio_PKCS7" : "d2i_PKCS7_bio", "(JI)[J", [pem](Call& c) { return ReadBag(c, pem); });
        Bind(b, pem ? "PEM_read_bio_X509_CRL" : "d2i_X509_CRL_bio", "(J)J", [pem](Call& c) {
            return VmValue::Long(Publish<Crl>(c, Read(c, [pem](BIO* bio) {
                                                  return Owned<X509_CRL, X509_CRL_free>(
                                                      pem ? PEM_read_bio_X509_CRL(bio, nullptr, nullptr, nullptr)
                                                          : d2i_X509_CRL_bio(bio, nullptr),
                                                      X509_CRL_free);
                                              })));
        });
    }
    Bind(b, "i2d_X509_CRL", "(J)[B", [](Call& c) {
        return Encode(c, ASN1_ITEM_rptr(X509_CRL),
                      c.vm.Conscrypt().Get<Crl>(c.arguments[0].AsLong(), "invalid CRL")->value.get());
    });
    Bind(b, "X509_CRL_free", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Crl>(c.arguments[0].AsLong(), "invalid CRL");
        return VmValue::Void();
    });
    Bind(b, "ASN1_seq_unpack_X509_bio", "(J)[J", [](Call& c) {
        auto path = Read(c, [](BIO* bio) {
            auto release = [](PkiPath* p) { sk_X509_pop_free(p, X509_free); };
            return std::unique_ptr<PkiPath, decltype(release)>(
                static_cast<PkiPath*>(ASN1_item_d2i_bio(ASN1_ITEM_rptr(PkiPath), bio, nullptr)), release);
        });
        Check(bool(path), kParse, "invalid PkiPath");
        return Certificates(c, path.get());
    });
    Bind(b, "ASN1_seq_pack_X509", "([J)[B", [](Call& c) {
        auto release = [](PkiPath* p) { sk_X509_free(p); };
        std::unique_ptr<PkiPath, decltype(release)> path(sk_X509_new_null(), release);
        Check(bool(path), kMemory, "PkiPath allocation failed");
        EachCert(c, [&](X509* cert) { return sk_X509_push(path.get(), cert); });
        return Encode(c, ASN1_ITEM_rptr(PkiPath), path.get());
    });
    Bind(b, "i2d_PKCS7", "([J)[B", [](Call& c) {
        Owned<PKCS7, PKCS7_free> bag(PKCS7_new(), PKCS7_free);
        Check(bag && PKCS7_set_type(bag.get(), NID_pkcs7_signed) && PKCS7_content_new(bag.get(), NID_pkcs7_data),
              kMemory, "PKCS7 allocation failed");
        EachCert(c, [&](X509* cert) { return PKCS7_add_certificate(bag.get(), cert); });
        return Encode(c, ASN1_ITEM_rptr(PKCS7), bag.get());
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
