// Host trust for Windows: the CryptoAPI chain engine with the system roots and the SSL server policy.
#include "ogplay/hal/host_tls.h"

#include <algorithm>
#include <cstdint>
#include <string>

#include <windows.h>
#include <wincrypt.h>
#include <wininet.h>

namespace ogplay::hal {

HostTrustResult VerifyServerChainWithHostRoots(const std::vector<std::vector<std::byte>>& chain,
                                               bool allow_network_fetch, const std::function<bool()>& cancelled,
                                               std::optional<std::int64_t> verification_millis) {
    static_cast<void>(allow_network_fetch);
    static_cast<void>(cancelled);
    if (chain.empty()) return {false, "peer certificate chain is empty"};
    auto* store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    if (store == nullptr) return {false, "host trust evaluation is unavailable"};
    const auto* leaf = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                    reinterpret_cast<const BYTE*>(chain[0].data()),
                                                    static_cast<DWORD>(chain[0].size()));
    if (leaf == nullptr) {
        CertCloseStore(store, 0);
        return {false, "peer certificate is not DER X.509"};
    }
    for (std::size_t index = 1; index < chain.size(); ++index)
        CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, reinterpret_cast<const BYTE*>(chain[index].data()),
                                         static_cast<DWORD>(chain[index].size()), CERT_STORE_ADD_ALWAYS, nullptr);
    char server_auth[] = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usages[] = {server_auth};
    CERT_CHAIN_PARA parameters{};
    parameters.cbSize = sizeof(parameters);
    parameters.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    parameters.RequestedUsage.Usage.cUsageIdentifier = 1;
    parameters.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
    PCCERT_CHAIN_CONTEXT built{};
    FILETIME verify_time{};
    if (verification_millis) {
        const auto ticks =
            (static_cast<std::uint64_t>(std::max<std::int64_t>(0, *verification_millis)) + UINT64_C(11644473600000)) *
            10000;
        verify_time.dwLowDateTime = static_cast<DWORD>(ticks);
        verify_time.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    }
    const bool have_chain = CertGetCertificateChain(nullptr, leaf, verification_millis ? &verify_time : nullptr, store,
                                                    &parameters, 0, nullptr, &built) != FALSE;
    HostTrustResult result{false, "certificate chain could not be built"};
    if (have_chain) {
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl{};
        ssl.cbSize = sizeof(ssl);
        ssl.dwAuthType = AUTHTYPE_SERVER;
        ssl.fdwChecks = SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
        CERT_CHAIN_POLICY_PARA policy{};
        policy.cbSize = sizeof(policy);
        policy.pvExtraPolicyPara = &ssl;
        CERT_CHAIN_POLICY_STATUS status{};
        status.cbSize = sizeof(status);
        if (CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, built, &policy, &status) && status.dwError == 0)
            result = {true, {}};
        else
            result = {false, "certificate is not trusted by the host (0x" + std::to_string(status.dwError) + ")"};
        CertFreeCertificateChain(built);
    }
    CertFreeCertificateContext(leaf);
    CertCloseStore(store, 0);
    return result;
}

}  // namespace ogplay::hal
