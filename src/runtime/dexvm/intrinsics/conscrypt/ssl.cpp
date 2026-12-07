#include "shared.h"
#include <chrono>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>
#include "ogplay/base/logger.h"
#include "ogplay/hal/host_tls.h"
#include "ogplay/hal/clock.h"
#include "ogplay/runtime/dexvm/network_runtime.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include <algorithm>
#include <atomic>
#include <mutex>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
namespace {
constexpr auto kSslException = "Ljavax/net/ssl/SSLException;";

struct Context final : ConscryptRuntime::Resource {};

struct Ssl final : ConscryptRuntime::Resource {
    std::shared_ptr<Context> context;
    std::mutex mutex;
    std::unique_ptr<hal::HostTlsSession> engine;
    std::atomic<bool> interrupted{};
    std::uint64_t options{0x00004000}, mode{};
    bool session_creation{true};
    std::int64_t resume_time{};
    std::string hostname;
    std::vector<std::string> ciphers;
    std::vector<std::byte> resume, private_key, pending;
    std::size_t sent{};
    std::vector<std::vector<std::byte>> certificates;

    explicit Ssl(std::shared_ptr<Context> ctx) : context(std::move(ctx)) {}

    ~Ssl() override { OPENSSL_cleanse(private_key.data(), private_key.size()); }
};

struct Session final : ConscryptRuntime::Resource {
    SSL_SESSION* value;

    explicit Session(SSL_SESSION* p) : value(p) {}

    ~Session() override { SSL_SESSION_free(value); }
};

[[noreturn]] void UnsupportedSsl(Call& c, const std::string& name) {
    if (c.vm.Ledger()) c.vm.Ledger()->RecordUnimplemented("dexvm.conscrypt." + name, 0);
    Fail(kSslException, "Conscrypt does not support " + name);
}

std::shared_ptr<Ssl> SslAt(Call& c) {
    return c.vm.Conscrypt().Get<Ssl>(c.arguments[0].AsLong(), "invalid SSL token");
}

std::shared_ptr<Session> SessionAt(Call& c, std::size_t index = 0) {
    return c.vm.Conscrypt().Get<Session>(c.arguments[index].AsLong(), "invalid SSL_SESSION token");
}

std::vector<std::byte> EncodeSession(SSL_SESSION* s) {
    int n = i2d_SSL_SESSION(s, nullptr);
    Check(n > 0 && n <= static_cast<int>(kMaxEncoding), kSslException, "session encoding failed");
    std::vector<std::byte> bytes(static_cast<std::size_t>(n));
    auto* p = reinterpret_cast<unsigned char*>(bytes.data());
    i2d_SSL_SESSION(s, &p);
    return bytes;
}

std::int64_t DecodeSession(Call& c, std::span<const std::byte> bytes) {
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    auto* begin = p;
    Owned<SSL_SESSION, SSL_SESSION_free> s(d2i_SSL_SESSION(nullptr, &p, static_cast<long>(bytes.size())),
                                           SSL_SESSION_free);
    Check(s && p == begin + bytes.size(), kSslException, "invalid session data");
    return c.vm.Conscrypt().Add(std::make_shared<Session>(s.release()));
}

net::GuestNetworkStack& Stack(Call& c) {
    auto* p = c.vm.Network().Stack();
    if (!p) Unsupported(c, "network stack unavailable");
    return *p;
}

int Fd(Call& c) {
    auto a = c.arguments[1].ref;
    Check(a.IsValid(), "Ljava/lang/NullPointerException;", "fd == null");
    auto f = c.vm.Linker().FindFieldRecursive(c.vm.Model().ObjectClass(a), "descriptor", "I");
    if (!f) throw DexVmError(DexVmErrorReason::unresolved_reference, "FileDescriptor.descriptor");
    return static_cast<int>(c.vm.Model().InstanceSlots(a)[c.vm.Linker().Field(*f).slot].bits);
}

[[noreturn]] void Closed() {
    Fail("Ljava/net/SocketException;", "Socket closed");
}

std::vector<std::string> Strings(Call& c, VmObjectRef a) {
    Check(a.IsValid(), "Ljava/lang/NullPointerException;", "cipherSuites == null");
    std::vector<std::string> result;
    for (int i = 0; i < c.vm.Model().ArrayLength(a); ++i)
        result.push_back(Text(c, c.vm.Model().GetObjectElement(a, i), "cipherSuite == null"));
    return result;
}

void Start(Call& c, Ssl& ssl) {
    std::vector<std::string> protocols;
    if (!(ssl.options & 0x04000000)) protocols.emplace_back("TLSv1");
    if (!(ssl.options & 0x10000000)) protocols.emplace_back("TLSv1.1");
    if (!(ssl.options & 0x08000000)) protocols.emplace_back("TLSv1.2");
    if ((ssl.options & 0x1e000000U) == 0x18000000U) {
        // Only the exact ROM default set {SSLv3,TLSv1} is modernized. Java
        // keeps that set; SSLv3 is unavailable, and TLSv1 remains the lower bound.
        protocols = {"TLSv1", "TLSv1.1", "TLSv1.2", "TLSv1.3"};
        if (c.vm.Conscrypt().RecordDefaultProtocolUpgrade()) {
            if (c.vm.Ledger()) c.vm.Ledger()->RecordWarning("conscrypt.default_protocol_upgrade", 0);
            if (auto* log = c.vm.Log())
                log->Write(base::LogLevel::warn, "runtime.conscrypt",
                           "ROM default SSLv3/TLSv1 set upgraded to host TLSv1..TLSv1.3");
        }
    }
    Check(!protocols.empty(), "Ljavax/net/ssl/SSLHandshakeException;", "no supported protocols enabled");
    std::string error;
    ssl.engine = hal::CreateHostTlsSession(ssl.hostname, &error);
    Check(ssl.engine != nullptr, kSslException, error.c_str());
    ssl.engine->Configure(protocols, ssl.ciphers);
    ssl.engine->SetTicketsEnabled(!(ssl.options & 0x4000));
    ssl.engine->EnableClientCertificateRequests();
    if (!ssl.resume.empty()) Check(ssl.engine->SetSession(ssl.resume), kSslException, "could not set session");
    if (!ssl.private_key.empty() && !ssl.certificates.empty())
        ssl.engine->SetClientKey(ssl.private_key, ssl.certificates);
}
enum class Operation { handshake, read, write, shutdown };

// OpenSSL/BIO and the shared pending output queue are protected by the SSL
// mutex. Waiting holds neither that mutex nor the VM execution lock. One reader
// and one writer can therefore progress and close/Stop can wake either.
int Transfer(Call& c, const std::shared_ptr<Ssl>& ssl, Operation op, std::span<std::byte> bytes, int timeout) {
    auto& stack = Stack(c);
    auto& fs = stack.FileSystem();
    const int fd = Fd(c);
    std::shared_ptr<VfsDescriptorObject> identity;
    try {
        identity = fs.DescriptorObject(fd);
    } catch (const VfsError&) {
        Closed();
    }
    if (!identity) Closed();
    return Unlocked(c, [&] {
        const auto start = hal::Clock::SteadyTimestampNs();
        int completed = -100;
        for (;;) {
            const ErrorScope errors;
            auto generation = fs.PipeReadinessGeneration();
            if (op != Operation::shutdown && ssl->interrupted.load()) Closed();
            if (!stack.IsSocket(fd)) Closed();
            try {
                if (fs.DescriptorObject(fd) != identity) Closed();
            } catch (const VfsError&) {
                Closed();
            }
            bool wait = false;
            {
                std::scoped_lock lock(ssl->mutex);
                if (!ssl->engine) Closed();
                // Send a previously short-written TLS record before producing more.
                const auto flush = [&]() {
                    while (true) {
                        if (ssl->sent == ssl->pending.size()) {
                            ssl->pending = ssl->engine->PullWire(65536);
                            ssl->sent = 0;
                            if (ssl->pending.empty()) return true;
                        }
                        auto n = stack.Send(fd, std::span(ssl->pending).subspan(ssl->sent),
                                            net::kMsgDontWait | net::kMsgNoSignal, nullptr);
                        if (n == -11) return false;
                        if (n <= 0) Closed();
                        ssl->sent += static_cast<std::size_t>(n);
                    }
                };
                if (!flush())
                    wait = true;
                else if (completed != -100)
                    return completed;
                else {
                    int status{};
                    switch (op) {
                    case Operation::handshake: status = ssl->engine->Handshake(); break;
                    case Operation::read: status = ssl->engine->Read(bytes); break;
                    case Operation::write: status = ssl->engine->Write(bytes); break;
                    case Operation::shutdown: status = ssl->engine->Shutdown(); break;
                    }
                    const bool io = op == Operation::read || op == Operation::write;
                    if (status == hal::kHostTlsWantCertificate && !io) return status;
                    if ((!io && status == hal::kHostTlsOk) || (io && status > 0))
                        completed = status;
                    else if (status == hal::kHostTlsClosed) {
                        if (op == Operation::read) return -1;
                        if (op == Operation::shutdown) return 0;
                        Fail(kSslException, "connection closed during TLS operation");
                    } else if (status == hal::kHostTlsFailed) {
                        flush();
                        Fail(op == Operation::handshake ? "Ljavax/net/ssl/SSLHandshakeException;" : kSslException,
                             ssl->engine->FailureReason());
                    }
                    if (!flush())
                        wait = true;
                    else if (completed != -100)
                        return completed;
                    else if (status == (io ? hal::kHostTlsIoWantRead : hal::kHostTlsWantRead)) {
                        std::array<std::byte, 65536> incoming{};
                        auto n = stack.Receive(fd, incoming, net::kMsgDontWait, nullptr);
                        if (n > 0)
                            ssl->engine->PushWire(std::span(incoming).first(static_cast<std::size_t>(n)));
                        else if (n == -11)
                            wait = true;
                        else if (n == 0) {
                            if (op == Operation::read) return -1;
                            Fail(kSslException, "connection closed during TLS operation");
                        } else
                            Closed();
                    } else
                        wait = true;
                }
            }
            if (timeout > 0 &&
                (hal::Clock::SteadyTimestampNs() - start) / 1000000 >= static_cast<std::uint64_t>(timeout))
                Fail("Ljava/net/SocketTimeoutException;", op == Operation::write       ? "Write timed out"
                                                          : op == Operation::handshake ? "SSL handshake timed out"
                                                                                       : "Read timed out");
            if (wait) fs.WaitPipeReadiness(generation, std::chrono::milliseconds(10));
        }
    });
}

VmValue Handshake(Call& c) {
    auto ssl = SslAt(c);
    if (!c.arguments[4].AsInt()) UnsupportedSsl(c, "server TLS");
    auto callbacks = c.arguments[2].ref;
    Check(callbacks.IsValid(), "Ljava/lang/NullPointerException;", "sslHandshakeCallbacks == null");
    {
        std::scoped_lock lock(ssl->mutex);
        try {
            if (!ssl->engine) Start(c, *ssl);
        } catch (const std::exception& error) {
            Fail(kSslException, error.what());
        }
    }
    if (auto* log = c.vm.Log())
        log->Write(base::LogLevel::info, "runtime.conscrypt", "ROM Conscrypt handshake using host OpenSSL", {},
                   {{"server_name", ssl->hostname}});
    while (Transfer(c, ssl, Operation::handshake, {}, c.arguments[3].AsInt()) == hal::kHostTlsWantCertificate) {
        auto request = ssl->engine->ClientCertificateRequest();
        auto types =
            ByteArray(c, {reinterpret_cast<const unsigned char*>(request.key_types.data()), request.key_types.size()});
        const auto roots = c.vm.ProtectReferences(std::array{types});
        auto issuers = ByteArrays(c, request.issuers);
        const auto keep = c.vm.ProtectReferences(std::array{issuers});
        InvokeGuest(c.vm, callbacks, "clientCertificateRequested", "([B[[B)V",
                    {VmValue::Ref(types), VmValue::Ref(issuers)});
        std::scoped_lock lock(ssl->mutex);
        try {
            if (!ssl->private_key.empty() && !ssl->certificates.empty())
                ssl->engine->SetClientKey(ssl->private_key, ssl->certificates);
        } catch (const std::invalid_argument& error) {
            Fail("Ljavax/net/ssl/SSLHandshakeException;", error.what());
        }
        ssl->engine->CompleteClientCertificateRequest();
    }
    if (!ssl->engine->SessionReused()) {
        if (!ssl->session_creation) Fail("Ljavax/net/ssl/SSLHandshakeException;", "session creation is disabled");
        auto chain = ByteArrays(c, ssl->engine->PeerChain());
        const auto roots = c.vm.ProtectReferences(std::array{chain});
        auto auth = c.vm.NewStringUtf8(ssl->engine->AuthType());
        const auto keep = c.vm.ProtectReferences(std::array{auth});
        InvokeGuest(c.vm, callbacks, "verifyCertificateChain", "([[BLjava/lang/String;)V",
                    {VmValue::Ref(chain), VmValue::Ref(auth)});
    }
    auto state = ssl->engine->SessionState();
    auto token = DecodeSession(c, state);
    auto session = c.vm.Conscrypt().Get<Session>(token, "invalid SSL_SESSION token");
    SSL_SESSION_set_time_ex(session->value,
                            static_cast<time_t>(ssl->engine->SessionReused() ? ssl->resume_time : Millis(c) / 1000));
    InvokeGuest(c.vm, callbacks, "handshakeCompleted", "()V");
    if (auto* log = c.vm.Log())
        log->Write(base::LogLevel::info, "runtime.conscrypt", "host TLS handshake completed", {},
                   {{"server_name", ssl->hostname}, {"protocol", ssl->engine->Protocol()}});
    return VmValue::Int(static_cast<std::int32_t>(token));
}
}  // namespace

void AddSsl(Builder& b) {
    (void)b;
    Bind(b, "SSL_CTX_new", "()J",
         [](Call& c) { return VmValue::Long(c.vm.Conscrypt().Add(std::make_shared<Context>())); });
    Bind(b, "SSL_CTX_free", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Context>(c.arguments[0].AsLong(), "ssl_ctx == null");
        return VmValue::Void();
    });
    Bind(b, "SSL_new", "(J)J", [](Call& c) {
        auto p = c.vm.Conscrypt().Get<Context>(c.arguments[0].AsLong(), "ssl_ctx == null");
        return VmValue::Long(c.vm.Conscrypt().Add(std::make_shared<Ssl>(p)));
    });
    Bind(b, "SSL_free", "(J)V", [](Call& c) {
        auto p = SslAt(c);
        p->interrupted = true;
        if (auto* stack = c.vm.Network().Stack()) stack->FileSystem().NotifyReadiness();
        c.vm.Conscrypt().Free<Ssl>(c.arguments[0].AsLong(), "invalid SSL token");
        return VmValue::Void();
    });
    Bind(b, "SSL_interrupt", "(J)V", [](Call& c) {
        if (c.arguments[0].AsLong() == 0) return VmValue::Void();
        SslAt(c)->interrupted = true;
        if (auto* stack = c.vm.Network().Stack()) stack->FileSystem().NotifyReadiness();
        return VmValue::Void();
    });
    for (bool mode : {false, true}) {
        for (int op = 0; op < 3; ++op) {
            const char* name = mode ? (op == 0   ? "SSL_get_mode"
                                       : op == 1 ? "SSL_set_mode"
                                                 : "SSL_clear_mode")
                                    : (op == 0   ? "SSL_get_options"
                                       : op == 1 ? "SSL_set_options"
                                                 : "SSL_clear_options");
            Bind(b, name, op == 0 ? "(J)J" : "(JJ)J", [mode, op](Call& c) {
                auto p = SslAt(c);
                std::scoped_lock lock(p->mutex);
                auto& value = mode ? p->mode : p->options;
                if (op == 1) value |= static_cast<std::uint64_t>(c.arguments[1].AsLong());
                if (op == 2) value &= ~static_cast<std::uint64_t>(c.arguments[1].AsLong());
                return VmValue::Long(static_cast<std::int64_t>(value));
            });
        }
    }
    Bind(b, "SSL_set_cipher_lists", "(J[Ljava/lang/String;)V", [](Call& c) {
        auto p = SslAt(c);
        auto names = Strings(c, c.arguments[1].ref);
        std::vector<std::string> supported;
        auto* context = SSL_CTX_new(TLS_client_method());
        Check(context != nullptr, "Ljava/lang/OutOfMemoryError;", "cipher list");
        Owned<SSL_CTX, SSL_CTX_free> owner(context, SSL_CTX_free);
        for (auto& name : names) {
            if (name == "TLS_EMPTY_RENEGOTIATION_INFO_SCSV") continue;
            if (SSL_CTX_set_cipher_list(context, name.c_str()) == 1) {
                auto* list = SSL_CTX_get_ciphers(context);
                for (int i = 0; i < sk_SSL_CIPHER_num(list); ++i) {
                    auto* cipher = sk_SSL_CIPHER_value(list, i);
                    if (name == SSL_CIPHER_get_name(cipher)) {
                        auto* standard = SSL_CIPHER_standard_name(cipher);
                        if (standard) supported.emplace_back(standard);
                    }
                }
            }
        }
        Check(!supported.empty(), "Ljava/lang/IllegalArgumentException;", "SSL_set_cipher_lists failed");
        std::scoped_lock lock(p->mutex);
        p->ciphers = std::move(supported);
        return VmValue::Void();
    });
    Bind(b, "SSL_set_tlsext_host_name", "(JLjava/lang/String;)V", [](Call& c) {
        auto p = SslAt(c);
        auto host = Text(c, c.arguments[1].ref, "hostname == null");
        std::scoped_lock lock(p->mutex);
        p->hostname = std::move(host);
        return VmValue::Void();
    });
    Bind(b, "SSL_get_servername", "(J)Ljava/lang/String;", [](Call& c) {
        auto p = SslAt(c);
        std::scoped_lock lock(p->mutex);
        return VmValue::Ref(p->hostname.empty() ? VmObjectRef{} : c.vm.NewStringUtf8(p->hostname));
    });
    Bind(b, "SSL_set_verify", "(JI)V", [](Call& c) {
        SslAt(c);
        return VmValue::Void();
    });
    Bind(b, "SSL_set_session_creation_enabled", "(JZ)V", [](Call& c) {
        auto p = SslAt(c);
        std::scoped_lock lock(p->mutex);
        p->session_creation = c.arguments[1].AsInt() != 0;
        return VmValue::Void();
    });
    Bind(b, "SSL_set_session", "(JJ)V", [](Call& c) {
        auto p = SslAt(c);
        auto session = SessionAt(c, 1);
        auto bytes = EncodeSession(session->value);
        std::scoped_lock lock(p->mutex);
        p->resume = std::move(bytes);
        p->resume_time = SSL_SESSION_get_time_ex(session->value);
        return VmValue::Void();
    });
    Bind(b, "SSL_do_handshake",
         "(JLjava/io/FileDescriptor;Lcom/android/org/conscrypt/NativeCrypto$SSLHandshakeCallbacks;IZ[B[B)I", Handshake);
    Bind(b, "SSL_read",
         "(JLjava/io/FileDescriptor;Lcom/android/org/conscrypt/NativeCrypto$SSLHandshakeCallbacks;[BIII)I",
         [](Call& c) {
             auto p = SslAt(c);
             auto a = c.arguments[3].ref;
             int off = c.arguments[4].AsInt(), n = c.arguments[5].AsInt();
             Range(c, a, off, n);
             if (!n) return VmValue::Int(0);
             std::vector<std::byte> bytes(static_cast<std::size_t>(std::min(n, 65536)));
             int count = Transfer(c, p, Operation::read, bytes, c.arguments[6].AsInt());
             if (count > 0)
                 c.vm.Model().WriteByteRegion(a, off, std::span(bytes).first(static_cast<std::size_t>(count)));
             return VmValue::Int(count);
         });
    Bind(b, "SSL_write",
         "(JLjava/io/FileDescriptor;Lcom/android/org/conscrypt/NativeCrypto$SSLHandshakeCallbacks;[BIII)V",
         [](Call& c) {
             auto p = SslAt(c);
             auto a = c.arguments[3].ref;
             int off = c.arguments[4].AsInt(), n = c.arguments[5].AsInt();
             Range(c, a, off, n);
             while (n) {
                 auto bytes = c.vm.Model().ReadByteRegion(a, off, std::min(n, 65536));
                 int count = Transfer(c, p, Operation::write, bytes, c.arguments[6].AsInt());
                 off += count;
                 n -= count;
             }
             return VmValue::Void();
         });
    Bind(b, "SSL_shutdown",
         "(JLjava/io/FileDescriptor;Lcom/android/org/conscrypt/NativeCrypto$SSLHandshakeCallbacks;)V", [](Call& c) {
             if (c.arguments[0].AsLong() == 0) return VmValue::Void();
             auto p = SslAt(c);
             try {
                 if (p->engine) Transfer(c, p, Operation::shutdown, {}, 1000);
             } catch (const VmJavaThrow& error) {
                 // API 19 shutdown sends close_notify once and ignores IO errors.
                 if (error.descriptor != "Ljava/net/SocketException;" &&
                     error.descriptor != "Ljava/net/SocketTimeoutException;" &&
                     error.descriptor != "Ljavax/net/ssl/SSLException;")
                     throw;
             }
             return VmValue::Void();
         });
    Bind(b, "SSL_get_certificate", "(J)[[B", [](Call& c) {
        auto p = SslAt(c);
        std::scoped_lock lock(p->mutex);
        return VmValue::Ref(p->certificates.empty() ? VmObjectRef{} : ByteArrays(c, p->certificates));
    });
    Bind(b, "SSL_get_peer_cert_chain", "(J)[[B", [](Call& c) {
        auto p = SslAt(c);
        std::scoped_lock lock(p->mutex);
        return VmValue::Ref(p->engine ? ByteArrays(c, p->engine->PeerChain()) : VmObjectRef{});
    });
    Bind(b, "SSL_use_certificate", "(J[[B)V", [](Call& c) {
        auto p = SslAt(c);
        std::vector<std::vector<std::byte>> chain;
        auto a = c.arguments[1].ref;
        Check(a.IsValid(), "Ljava/lang/NullPointerException;", "certificates == null");
        for (int i = 0; i < c.vm.Model().ArrayLength(a); ++i) {
            auto bytes = Encoding(c, c.vm.Model().GetObjectElement(a, i), "Ljava/security/cert/CertificateException;");
            auto span = std::as_bytes(std::span(bytes));
            chain.emplace_back(span.begin(), span.end());
        }
        std::scoped_lock lock(p->mutex);
        p->certificates = std::move(chain);
        return VmValue::Void();
    });
    Bind(b, "SSL_use_PrivateKey", "(JJ)V", [](Call& c) {
        auto p = SslAt(c);
        auto key = c.vm.Conscrypt().Get<Key>(c.arguments[1].AsLong(), "invalid EVP_PKEY token");
        Check(!key->private_store, "Ljava/lang/IllegalStateException;", "invalid EVP_PKEY token");
        auto bytes = EncodeKey(key->value, true);
        std::scoped_lock lock(p->mutex);
        OPENSSL_cleanse(p->private_key.data(), p->private_key.size());
        auto data = std::as_bytes(std::span(bytes));
        p->private_key.assign(data.begin(), data.end());
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Void();
    });
    Bind(b, "SSL_check_private_key", "(J)V", [](Call& c) {
        auto p = SslAt(c);
        std::scoped_lock lock(p->mutex);
        Check(!p->private_key.empty() && !p->certificates.empty(), kSslException, "private key is missing");
        auto* key_bytes = reinterpret_cast<const unsigned char*>(p->private_key.data());
        Owned<EVP_PKEY, EVP_PKEY_free> key(
            d2i_AutoPrivateKey(nullptr, &key_bytes, static_cast<long>(p->private_key.size())), EVP_PKEY_free);
        auto* cert_bytes = reinterpret_cast<const unsigned char*>(p->certificates[0].data());
        Owned<X509, X509_free> cert(d2i_X509(nullptr, &cert_bytes, static_cast<long>(p->certificates[0].size())),
                                    X509_free);
        Check(key && cert && X509_check_private_key(cert.get(), key.get()) == 1, kSslException,
              "private key does not match certificate");
        return VmValue::Void();
    });
    for (auto name : {"SSL_CTX_enable_npn", "SSL_CTX_disable_npn"})
        Bind(b, name, "(J)V", [](Call& c) {
            c.vm.Conscrypt().Get<Context>(c.arguments[0].AsLong(), "ssl_ctx == null");
            return VmValue::Void();
        });
    Bind(b, "SSL_CTX_set_alpn_protos", "(J[B)I", [](Call& c) {
        c.vm.Conscrypt().Get<Context>(c.arguments[0].AsLong(), "ssl_ctx == null");
        return VmValue::Int(0);
    });
    Bind(b, "SSL_CTX_set_session_id_context", "(J[B)V", [](Call& c) {
        c.vm.Conscrypt().Get<Context>(c.arguments[0].AsLong(), "ssl_ctx == null");
        return VmValue::Void();
    });
    for (auto name : {"SSL_get_npn_negotiated_protocol", "SSL_get0_alpn_selected"})
        Bind(b, name, "(J)[B", [](Call& c) {
            SslAt(c);
            return VmValue::Ref(VmObjectRef{});
        });
    for (auto name : {"SSL_enable_tls_channel_id", "SSL_renegotiate"})
        Bind(b, name, "(J)V", [name](Call& c) -> VmValue {
            SslAt(c);
            UnsupportedSsl(c, name);
        });
    Bind(b, "SSL_get_tls_channel_id", "(J)[B", [](Call& c) -> VmValue {
        SslAt(c);
        UnsupportedSsl(c, "channel id");
    });
    Bind(b, "SSL_set1_tls_channel_id", "(JJ)V", [](Call& c) -> VmValue {
        SslAt(c);
        UnsupportedSsl(c, "channel id");
    });
    Bind(b, "SSL_set_client_CA_list", "(J[[B)V", [](Call& c) -> VmValue {
        SslAt(c);
        auto principals = c.arguments[1].ref;
        Check(principals.IsValid(), "Ljava/lang/NullPointerException;", "principals == null");
        Check(c.vm.Model().ArrayLength(principals) > 0, "Ljava/lang/IllegalArgumentException;",
              "principals.length == 0");
        UnsupportedSsl(c, "server client CA list");
    });
    Bind(b, "SSL_SESSION_free", "(J)V", [](Call& c) {
        c.vm.Conscrypt().Free<Session>(c.arguments[0].AsLong(), "invalid SSL_SESSION token");
        return VmValue::Void();
    });
    Bind(b, "SSL_SESSION_session_id", "(J)[B", [](Call& c) {
        auto p = SessionAt(c);
        unsigned n{};
        auto* id = SSL_SESSION_get_id(p->value, &n);
        return VmValue::Ref(ByteArray(c, {id, n}));
    });
    Bind(b, "SSL_SESSION_get_time", "(J)J", [](Call& c) {
        return VmValue::Long(static_cast<std::int64_t>(SSL_SESSION_get_time_ex(SessionAt(c)->value)) * 1000);
    });
    Bind(b, "SSL_SESSION_get_version", "(J)Ljava/lang/String;", [](Call& c) {
        int version = SSL_SESSION_get_protocol_version(SessionAt(c)->value);
        return VmValue::Ref(c.vm.NewStringUtf8(version == TLS1_3_VERSION   ? "TLSv1.3"
                                               : version == TLS1_2_VERSION ? "TLSv1.2"
                                               : version == TLS1_1_VERSION ? "TLSv1.1"
                                                                           : "TLSv1"));
    });
    Bind(b, "SSL_SESSION_cipher", "(J)Ljava/lang/String;", [](Call& c) {
        auto* cipher = SSL_SESSION_get0_cipher(SessionAt(c)->value);
        return VmValue::Ref(c.vm.NewStringUtf8(cipher ? SSL_CIPHER_get_name(cipher) : "SSL_NULL_WITH_NULL_NULL"));
    });
    Bind(b, "i2d_SSL_SESSION", "(J)[B", [](Call& c) {
        auto bytes = EncodeSession(SessionAt(c)->value);
        return VmValue::Ref(ByteArray(c, {reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()}));
    });
    Bind(b, "d2i_SSL_SESSION", "([B)J", [](Call& c) {
        auto bytes = Encoding(c, c.arguments[0].ref, kSslException);
        return VmValue::Long(DecodeSession(c, std::as_bytes(std::span(bytes))));
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
