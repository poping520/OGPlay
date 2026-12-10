// Host trust for Linux and Android: OpenSSL verification against the distribution's (or Android's) trust roots.
#include "ogplay/hal/host_tls.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/base/logger.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace ogplay::hal {

namespace {

std::vector<X509*> ParseChain(const std::vector<std::vector<std::byte>>& chain) {
    std::vector<X509*> certificates;
    for (const auto& der : chain) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(der.data());
        auto* certificate = d2i_X509(nullptr, &bytes, static_cast<long>(der.size()));
        if (certificate == nullptr) {
            for (auto* parsed : certificates)
                X509_free(parsed);
            return {};
        }
        certificates.push_back(certificate);
    }
    return certificates;
}

// Android keeps one PEM per root, named by the old subject hash, which the
// OpenSSL 3 hashed-directory lookup cannot find; load every file instead.
void LoadCertificateDirectory(X509_STORE* store, const std::filesystem::path& directory) {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        if (!entry.is_regular_file(error)) continue;
        auto* file = BIO_new_file(entry.path().string().c_str(), "r");
        if (file == nullptr) continue;
        while (auto* certificate = PEM_read_bio_X509(file, nullptr, nullptr, nullptr)) {
            X509_STORE_add_cert(store, certificate);
            X509_free(certificate);
        }
        ERR_clear_error();
        BIO_free(file);
    }
}

X509_STORE* SystemStore() {
    static X509_STORE* store = [] {
        auto* created = X509_STORE_new();
        if (!created) throw std::runtime_error("failed to create system certificate store");
        std::string sources;
        const auto record = [&](const std::string& source) {
            if (!sources.empty()) sources += ";";
            sources += source;
        };
        const auto directory = [&](const std::string& path) {
            const auto before = sk_X509_OBJECT_num(X509_STORE_get0_objects(created));
            LoadCertificateDirectory(created, path);
            if (sk_X509_OBJECT_num(X509_STORE_get0_objects(created)) > before) record(path);
        };
        const auto bundle = [&](const std::string& path) {
            const bool loaded = X509_STORE_load_file(created, path.c_str()) == 1;
            if (loaded) record(path);
            ERR_clear_error();
            return loaded;
        };
#if defined(__ANDROID__)
        for (const auto* path : {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts",
                                 "/etc/ssl/certs", "/etc/pki/tls/certs"})
            directory(path);
        for (const auto* path :
             {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"})
            bundle(path);
#else
        bool loaded_bundle{};
        if (const auto file = HostEnvironmentValue("SSL_CERT_FILE"); file && !file->empty())
            loaded_bundle = bundle(*file);
        if (const auto directories = HostEnvironmentValue("SSL_CERT_DIR")) {
            std::size_t start{};
            while (start < directories->size()) {
                const auto end = directories->find(':', start);
                const auto path = directories->substr(start, end - start);
                if (!path.empty()) directory(path);
                if (end == std::string::npos) break;
                start = end + 1;
            }
        }
        if (!loaded_bundle)
            for (const auto* path :
                 {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem",
                  "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/ca-bundle.pem"})
                if (bundle(path)) {
                    loaded_bundle = true;
                    break;
                }
        if (!loaded_bundle) {
            directory("/etc/ssl/certs");
            directory("/etc/pki/tls/certs");
        }
#endif
        static base::Logger logger;
        logger.AddSink(std::make_shared<base::ConsoleSink>());
        logger.Write(base::LogLevel::info, "hal.tls.roots", "loaded system trust roots", {},
                     {{"count", static_cast<std::uint64_t>(sk_X509_OBJECT_num(X509_STORE_get0_objects(created)))},
                      {"sources", sources}});
        ERR_clear_error();
        return created;
    }();
    return store;
}

}  // namespace

HostTrustResult VerifyServerChainWithHostRoots(const std::vector<std::vector<std::byte>>& chain,
                                               bool allow_network_fetch, const std::function<bool()>& cancelled,
                                               std::optional<std::int64_t> verification_millis) {
    static_cast<void>(allow_network_fetch);
    static_cast<void>(cancelled);
    if (chain.empty()) return {false, "peer certificate chain is empty"};
    static std::mutex mutex;
    std::scoped_lock lock(mutex);
    auto certificates = ParseChain(chain);
    if (certificates.empty()) return {false, "peer certificate is not DER X.509"};
    auto* untrusted = sk_X509_new_null();
    for (std::size_t index = 1; index < certificates.size(); ++index)
        sk_X509_push(untrusted, certificates[index]);
    auto* context = X509_STORE_CTX_new();
    HostTrustResult result{false, "host trust evaluation is unavailable"};
    if (context != nullptr && X509_STORE_CTX_init(context, SystemStore(), certificates[0], untrusted) == 1) {
        X509_STORE_CTX_set_purpose(context, X509_PURPOSE_SSL_SERVER);
        X509_STORE_CTX_set_time(context, 0,
                                static_cast<time_t>(verification_millis.value_or(Clock::HostUnixTimeMillis()) / 1000));
        if (X509_verify_cert(context) == 1) {
            result = {true, {}};
        } else {
            result = {false, X509_verify_cert_error_string(X509_STORE_CTX_get_error(context))};
        }
    }
    X509_STORE_CTX_free(context);
    sk_X509_free(untrusted);
    for (auto* certificate : certificates)
        X509_free(certificate);
    ERR_clear_error();
    return result;
}

}  // namespace ogplay::hal
