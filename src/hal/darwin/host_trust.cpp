// Host trust for macOS: SecTrust with the system roots, its revocation and AIA fetching, and cancellable
// asynchronous evaluation.
#include "ogplay/hal/host_tls.h"

#include <chrono>
#include <future>
#include <memory>

#include <Security/Security.h>
#include <dispatch/dispatch.h>

namespace ogplay::hal {

HostTrustResult VerifyServerChainWithHostRoots(const std::vector<std::vector<std::byte>>& chain,
                                               bool allow_network_fetch, const std::function<bool()>& cancelled,
                                               std::optional<std::int64_t> verification_millis) {
    if (chain.empty()) return {false, "peer certificate chain is empty"};
    auto* certificates = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    for (const auto& der : chain) {
        auto* data =
            CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(der.data()), static_cast<CFIndex>(der.size()));
        auto* certificate = data != nullptr ? SecCertificateCreateWithData(nullptr, data) : nullptr;
        if (data != nullptr) CFRelease(data);
        if (certificate == nullptr) {
            CFRelease(certificates);
            return {false, "peer certificate is not DER X.509"};
        }
        CFArrayAppendValue(certificates, certificate);
        CFRelease(certificate);
    }
    auto* policy = SecPolicyCreateSSL(true, nullptr);
    SecTrustRef trust{};
    auto status = SecTrustCreateWithCertificates(certificates, policy, &trust);
    CFRelease(certificates);
    CFRelease(policy);
    if (status != errSecSuccess || trust == nullptr) return {false, "host trust evaluation is unavailable"};
    if (verification_millis) {
        auto* date = CFDateCreate(nullptr, static_cast<double>(*verification_millis) / 1000.0 -
                                               kCFAbsoluteTimeIntervalSince1970);
        SecTrustSetVerifyDate(trust, date);
        CFRelease(date);
    }
    SecTrustSetNetworkFetchAllowed(trust, allow_network_fetch);
    if (cancelled) {
        auto promise = std::make_shared<std::promise<HostTrustResult>>();
        auto result = promise->get_future();
        CFRetain(trust);  // The asynchronous evaluation owns this lease after cancellation.
        static dispatch_queue_t queue = dispatch_queue_create("ogplay.tls.trust", DISPATCH_QUEUE_SERIAL);
        dispatch_async(queue, ^{
          const auto queued =
              SecTrustEvaluateAsyncWithError(trust, queue, ^(SecTrustRef evaluated, bool trusted, CFErrorRef failure) {
                HostTrustResult answer{trusted, {}};
                if (!trusted) {
                    answer.reason = "certificate is not trusted by the host";
                    if (failure) {
                        auto description = CFErrorCopyDescription(failure);
                        char buffer[512]{};
                        if (description &&
                            CFStringGetCString(description, buffer, sizeof(buffer), kCFStringEncodingUTF8))
                            answer.reason = buffer;
                        if (description) CFRelease(description);
                    }
                }
                promise->set_value(std::move(answer));
                CFRelease(evaluated);
              });
          if (queued != errSecSuccess) {
              CFRelease(trust);
              promise->set_value({false, "host trust evaluation unavailable"});
          }
        });
        CFRelease(trust);
        while (result.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
            if (cancelled()) return {false, "host trust evaluation cancelled"};
        }
        return result.get();
    }
    CFErrorRef failure{};
    const bool trusted = SecTrustEvaluateWithError(trust, &failure);
    std::string reason;
    if (!trusted && failure != nullptr) {
        if (auto* description = CFErrorCopyDescription(failure)) {
            char buffer[512]{};
            if (CFStringGetCString(description, buffer, sizeof(buffer), kCFStringEncodingUTF8)) reason = buffer;
            CFRelease(description);
        }
    }
    if (failure != nullptr) CFRelease(failure);
    CFRelease(trust);
    return {trusted, trusted ? std::string() : reason.empty() ? "certificate is not trusted by the host" : reason};
}

}  // namespace ogplay::hal
