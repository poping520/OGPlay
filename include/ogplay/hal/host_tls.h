#pragma once

// Host TLS engines (OpenSSL 3, memory BIOs) and host trust evaluation.
// Ciphertext never touches a host socket here: the caller moves it between
// PullWire/PushWire and its own transport. Peer verification is deferred to
// the caller (the guest's TrustManager or VerifyServerChainWithHostRoots).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ogplay::hal {

// Nonblocking memory-BIO handshake/shutdown statuses.
inline constexpr int kHostTlsOk = 1;
inline constexpr int kHostTlsWantRead = 2;
inline constexpr int kHostTlsWantWrite = 3;
inline constexpr int kHostTlsWantCertificate = 4;

struct HostTlsClientCertificateRequest final {
    std::vector<std::byte> key_types;
    std::vector<std::vector<std::byte>> issuers;
};
inline constexpr int kHostTlsClosed = 0;
inline constexpr int kHostTlsFailed = -1;
// Read/Write return a positive byte count or one of these.
inline constexpr int kHostTlsIoWantRead = -2;
inline constexpr int kHostTlsIoWantWrite = -3;

// Java (RFC) cipher suite names this engine can negotiate, TLS 1.3 first.
[[nodiscard]] std::vector<std::string> HostTlsSupportedCipherSuites();
[[nodiscard]] std::vector<std::string> HostTlsDefaultCipherSuites();

class HostTlsSession {
public:
    virtual ~HostTlsSession() = default;
    // protocols: Java names (TLSv1.3, TLSv1.2, TLSv1.1, TLSv1). When TLSv1.2 is
    // the highest enabled version TLS 1.3 is also offered. Throws on bad names.
    virtual void Configure(const std::vector<std::string>& protocols,
                           const std::vector<std::string>& cipher_suites) = 0;
    virtual void SetClientKey(std::span<const std::byte> pkcs8, const std::vector<std::vector<std::byte>>& chain) = 0;
    // Suspend on a peer client-certificate request; the caller invokes Java
    // outside OpenSSL and resumes after optionally installing a key.
    virtual void EnableClientCertificateRequests() = 0;
    [[nodiscard]] virtual HostTlsClientCertificateRequest ClientCertificateRequest() const = 0;
    virtual void CompleteClientCertificateRequest() = 0;
    virtual void SetTicketsEnabled(bool) = 0;
    [[nodiscard]] virtual int Handshake() = 0;
    [[nodiscard]] virtual std::string FailureReason() const = 0;
    [[nodiscard]] virtual int Read(std::span<std::byte> destination) = 0;
    [[nodiscard]] virtual int Write(std::span<const std::byte> source) = 0;
    // One-way close: success after producing our close_notify, without waiting
    // for the peer. PullWire must be drained after every operation, even failure.
    [[nodiscard]] virtual int Shutdown() = 0;
    [[nodiscard]] virtual std::vector<std::byte> PullWire(std::size_t maximum) = 0;
    virtual void PushWire(std::span<const std::byte> bytes) = 0;
    // Leaf first, DER.
    [[nodiscard]] virtual std::vector<std::vector<std::byte>> PeerChain() const = 0;
    [[nodiscard]] virtual std::string Protocol() const = 0;
    [[nodiscard]] virtual std::string CipherSuite() const = 0;
    // X509TrustManager authType: the key exchange (ECDHE_RSA, RSA, ...), GENERIC for TLS 1.3.
    [[nodiscard]] virtual std::string AuthType() const = 0;
    [[nodiscard]] virtual std::vector<std::byte> SessionId() const = 0;
    [[nodiscard]] virtual std::vector<std::byte> SessionState() const = 0;
    [[nodiscard]] virtual bool SetSession(std::span<const std::byte> encoded) = 0;
    [[nodiscard]] virtual bool SessionReused() const = 0;
};

// Null with *error filled when session setup fails.
[[nodiscard]] std::unique_ptr<HostTlsSession> CreateHostTlsSession(std::string_view server_name, std::string* error);

// Ephemeral DER identity; private key is PKCS#8 and never persisted by HAL.
struct HostTlsIdentity final {
    std::vector<std::byte> certificate, private_key;
};

[[nodiscard]] HostTlsIdentity CreateHostTlsIdentity(std::string_view name, std::string* error);
// Server mode uses memory BIOs and offers only ALPN http/1.1.
[[nodiscard]] std::unique_ptr<HostTlsSession> CreateHostTlsServerSession(const HostTlsIdentity&, std::string* error);
[[nodiscard]] bool HostTlsCertificateMatchesName(std::span<const std::byte> certificate, std::string_view name);

struct HostTrustResult final {
    bool trusted{};
    std::string reason;
};

// Validates a server chain (leaf first, DER) for TLS server authentication
// against the host operating system's trusted roots, at the current host
// time. No host name check: HTTPS keeps that on the guest HostnameVerifier.
[[nodiscard]] HostTrustResult
VerifyServerChainWithHostRoots(const std::vector<std::vector<std::byte>>& chain, bool allow_network_fetch = true,
                               const std::function<bool()>& cancelled = {},
                               std::optional<std::int64_t> verification_millis = std::nullopt);

}  // namespace ogplay::hal
