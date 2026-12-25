#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include "../catalog.h"
#include "../shared.h"
#include "runtime.h"
#include "ogplay/base/capability_ledger.h"
#include <array>
#include <span>
#include <vector>
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/rand.h>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
using namespace detail;
using Call = IntrinsicContext;
using Builder = IntrinsicClassBuilder;
constexpr auto kNative = "Lcom/android/org/conscrypt/NativeCrypto;";
constexpr std::size_t kMaxEncoding = 1048576;

[[noreturn]] inline void Fail(const char* type, const std::string& message) {
    throw VmJavaThrow{type, message};
}

[[noreturn]] inline void Unsupported(Call& c, const std::string& name) {
    if (c.vm.Ledger()) c.vm.Ledger()->RecordUnimplemented("dexvm.conscrypt." + name, 0);
    Fail("Ljava/lang/UnsupportedOperationException;", "Conscrypt does not support " + name);
}

// NativeBN, HAL TLS and Conscrypt share a host thread's ERR queue. Clear before
// work and on all exits; no caller may inspect another operation's error.
struct ErrorScope {
    ErrorScope() { ERR_clear_error(); }

    ~ErrorScope() { ERR_clear_error(); }
};
template <class T, auto Destroy>
using Owned = std::unique_ptr<T, decltype(Destroy)>;

struct Key final : ConscryptRuntime::Resource {
    EVP_PKEY* value{};
    bool private_store{};

    explicit Key(EVP_PKEY* p, bool store = false) : value(p), private_store(store) {}

    ~Key() override { EVP_PKEY_free(value); }
};

struct Digest final : ConscryptRuntime::Resource {
    EVP_MD_CTX* value{EVP_MD_CTX_new()};
    enum class Kind { digest, signature, mac } kind{Kind::digest};
    std::vector<unsigned char> mac_key;
    bool initialized{};

    ~Digest() override {
        EVP_MD_CTX_free(value);
        OPENSSL_cleanse(mac_key.data(), mac_key.size());
    }
};

struct Certificate final : ConscryptRuntime::Resource {
    X509* value;
    std::int64_t before{}, after{};

    explicit Certificate(X509* p) : value(p) {}

    ~Certificate() override { X509_free(value); }
};

inline void Check(bool ok, const char* type, const char* message) {
    if (!ok) Fail(type, message);
}

inline void ClearPkcs8(PKCS8_PRIV_KEY_INFO* info) {
    if (!info) return;
    const unsigned char* bytes{};
    int count{};
    if (PKCS8_pkey_get0(nullptr, &bytes, &count, nullptr, info) == 1 && count > 0)
        OPENSSL_cleanse(const_cast<unsigned char*>(bytes), static_cast<std::size_t>(count));
    PKCS8_PRIV_KEY_INFO_free(info);
}

std::vector<unsigned char> EncodeKey(EVP_PKEY*, bool private_key);
std::int64_t PublishKey(Call&, EVP_PKEY*, bool private_store = false);
std::vector<unsigned char> Bytes(Call&, VmObjectRef);
std::vector<unsigned char> Encoding(Call&, VmObjectRef, const char*, bool empty = false);
VmObjectRef ByteArray(Call&, std::span<const unsigned char>);
VmObjectRef ByteArrays(Call&, const std::vector<std::vector<std::byte>>&);
void Range(Call&, VmObjectRef, int, int);
void Write(Call&, VmObjectRef, int, std::span<const unsigned char>);
std::string Text(Call&, VmObjectRef, const char*);
VmValue Direct(Call&, const char*, const char*, const char*, std::vector<VmValue>);
std::int64_t Millis(Call&);

template <class F>
auto Unlocked(Call& c, F&& operation) {
    const auto depth = c.vm.ExecutionLock().ReleaseForBlocking();
    try {
        auto value = operation();
        c.vm.ExecutionLock().ReacquireAfterBlocking(depth);
        return value;
    } catch (...) {
        c.vm.ExecutionLock().ReacquireAfterBlocking(depth);
        throw;
    }
}

template <class F>
void Bind(Builder& b, const char* name, const char* signature, F handler) {
    b.StaticMethod(
        name, signature,
        [handler](Call& c) {
            const ErrorScope errors;
            return handler(c);
        },
        kAccStatic | kAccNative);
}

void AddEvp(Builder&);
void AddRsa(Builder&, const CoreIntrinsicServices&);
void AddRand(Builder&);

struct StreamBio : ConscryptRuntime::Resource {
    VmObjectRef stream;

    explicit StreamBio(VmObjectRef value) : stream(value) {}

    void VisitRoots(const VmRootVisitor& visitor) const override { visitor(stream); }
};

void AddX509Io(Builder&);
void AddX509(Builder&);
void AddSsl(Builder&);
VmValue Verify(Call&);
VmValue KeyStore(Call&, std::string_view);
VmValue Trust(Call&, std::string_view);
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
