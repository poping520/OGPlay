#include "shared.h"
#include <string>
#include <string_view>
#include <utility>
#include "ogplay/hal/host_tls.h"
#include <algorithm>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
constexpr auto kCertException = "Ljava/security/cert/CertificateException;";
using Cert = Owned<X509, X509_free>;

Cert Parse(std::span<const unsigned char> bytes) {
    Check(!bytes.empty() && bytes.size() <= 65536, kCertException, "certificate encoding exceeds limit");
    const auto* cursor = bytes.data();
    Cert cert(d2i_X509(nullptr, &cursor, static_cast<long>(bytes.size())), X509_free);
    Check(cert && cursor == bytes.data() + bytes.size(), kCertException, "certificate DER is invalid");
    return cert;
}

std::vector<Cert> Packed(Call& c, VmObjectRef a) {
    auto bytes = Bytes(c, a);
    Check(bytes.size() >= 4 && bytes.size() <= 256 * 1024, kCertException, "packed certificate list exceeds limit");
    std::size_t offset{};
    const auto take = [&]() {
        Check(bytes.size() - offset >= 4, kCertException, "packed certificate lengths do not match");
        std::uint32_t n{};
        for (unsigned i = 0; i < 4; ++i)
            n |= static_cast<std::uint32_t>(bytes[offset++]) << (i * 8);
        return n;
    };
    const auto n = take();
    Check(n <= 16, kCertException, "certificate chain exceeds limit");
    std::vector<Cert> certs;
    for (std::uint32_t i = 0; i < n; ++i) {
        auto size = take();
        Check(size <= bytes.size() - offset, kCertException, "certificate encoding exceeds limit");
        certs.push_back(Parse(std::span(bytes).subspan(offset, size)));
        offset += size;
    }
    Check(offset == bytes.size(), kCertException, "packed certificate lengths do not match");
    return certs;
}
}  // namespace

VmValue Trust(Call& c, std::string_view op) {
    const ErrorScope errors;
    if (op == "verifyServer") {
        auto certs = Packed(c, c.arguments[0].ref);
        std::vector<std::vector<std::byte>> chain;
        for (auto& cert : certs) {
            int n = i2d_X509(cert.get(), nullptr);
            std::vector<std::byte> der(static_cast<std::size_t>(n));
            auto* p = reinterpret_cast<unsigned char*>(der.data());
            i2d_X509(cert.get(), &p);
            chain.push_back(std::move(der));
        }
        auto now = Millis(c);
        auto result = Unlocked(c, [&] { return hal::VerifyServerChainWithHostRoots(chain, true, {}, now); });
        if (!result.trusted) Fail(kCertException, result.reason);
        return VmValue::Void();
    }
    auto leaf = Parse(Bytes(c, c.arguments[0].ref));
    if (op == "subjectHashOld")
        return VmValue::Int(static_cast<std::int32_t>(X509_NAME_hash_old(X509_get_subject_name(leaf.get()))));
    auto extras = Packed(c, c.arguments[1].ref), anchors = Packed(c, c.arguments[2].ref);
    const bool client = c.arguments[3].ref.IsValid() && c.vm.StringUtf8(c.arguments[3].ref) == "CLIENT";
    const int purpose = client ? X509_PURPOSE_SSL_CLIENT : X509_PURPOSE_SSL_SERVER;
    Owned<X509_STORE, X509_STORE_free> store(X509_STORE_new(), X509_STORE_free);
    Owned<X509_STORE_CTX, X509_STORE_CTX_free> ctx(X509_STORE_CTX_new(), X509_STORE_CTX_free);
    const auto free_stack = [](STACK_OF(X509)* s) { sk_X509_free(s); };
    std::unique_ptr<STACK_OF(X509), decltype(free_stack)> untrusted(sk_X509_new_null(), free_stack),
        trusted(sk_X509_new_null(), free_stack);
    Check(store && ctx && untrusted && trusted, kCertException, "path validator allocation failed");
    for (auto& cert : extras)
        sk_X509_push(untrusted.get(), cert.get());
    for (auto& cert : anchors) {
        Check(X509_STORE_add_cert(store.get(), cert.get()) == 1, kCertException, "unable to add trust anchor");
        sk_X509_push(trusted.get(), cert.get());
    }
    Check(X509_STORE_CTX_init(ctx.get(), store.get(), leaf.get(), untrusted.get()) == 1, kCertException,
          "path validator initialization failed");
    X509_STORE_CTX_set0_trusted_stack(ctx.get(), trusted.get());
    X509_STORE_CTX_set_time(ctx.get(), 0, static_cast<time_t>(std::max<std::int64_t>(Millis(c), 0) / 1000));
    X509_STORE_CTX_set_depth(ctx.get(), 8);
    X509_STORE_CTX_set_purpose(ctx.get(), purpose);
    X509_VERIFY_PARAM_set_auth_level(X509_STORE_CTX_get0_param(ctx.get()), 0);
    for (auto& cert : anchors)
        if (X509_cmp(cert.get(), leaf.get()) == 0) {
            Check(X509_check_purpose(leaf.get(), purpose, 0) == 1, kCertException,
                  "trusted leaf certificate purpose is invalid");
            return VmValue::Int(1);
        }
    if (X509_verify_cert(ctx.get()) != 1) {
        const auto error = X509_STORE_CTX_get_error(ctx.get());
        const auto message =
            "path validation failed: depth=" + std::to_string(X509_STORE_CTX_get_error_depth(ctx.get())) + " " +
            X509_verify_cert_error_string(error);
        Fail(error == X509_V_ERR_CERT_HAS_EXPIRED     ? "Ljava/security/cert/CertificateExpiredException;"
             : error == X509_V_ERR_CERT_NOT_YET_VALID ? "Ljava/security/cert/CertificateNotYetValidException;"
                                                      : kCertException,
             message);
    }
    return VmValue::Int(1);
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
