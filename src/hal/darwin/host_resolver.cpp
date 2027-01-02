// Cancellable name resolution on macOS: a public CFHost query pumped on the caller's run loop.
#include "../native_socket.h"

#include <string>

#include <CFNetwork/CFNetwork.h>

namespace ogplay::hal::detail {

HostResolveResult ResolveCancellableNative(const std::string_view name, const std::function<bool()>& cancelled) {
    HostResolveResult result;
    if (cancelled()) return result;
    auto* text = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(name.data()),
                                         static_cast<CFIndex>(name.size()), kCFStringEncodingUTF8, false);
    auto host = text ? CFHostCreateWithName(nullptr, text) : nullptr;
    if (text) CFRelease(text);
    if (!host) return result;

    struct Resolution {
        bool done{};
        CFStreamError error{};
    } state;

    CFHostClientContext context{0, &state, nullptr, nullptr, nullptr};
    CFHostSetClient(
        host,
        [](CFHostRef, CFHostInfoType, const CFStreamError* error, void* info) {
            auto& state = *static_cast<Resolution*>(info);
            state.done = true;
            state.error = *error;
        },
        &context);
    auto loop = CFRunLoopGetCurrent();
    CFHostScheduleWithRunLoop(host, loop, kCFRunLoopDefaultMode);
    CFStreamError error{};
    if (CFHostStartInfoResolution(host, kCFHostAddresses, &error)) {
        while (!state.done && !cancelled())
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
        if (state.done && state.error.error && state.error.domain == kCFStreamErrorDomainNetDB)
            result.failure = ResolveFailureOf(static_cast<int>(state.error.error));
        if (state.done && !cancelled() && !state.error.error) {
            Boolean resolved{};
            auto addresses = CFHostGetAddressing(host, &resolved);
            if (resolved && addresses)
                for (CFIndex i = 0; i < CFArrayGetCount(addresses); ++i) {
                    auto bytes = static_cast<CFDataRef>(CFArrayGetValueAtIndex(addresses, i));
                    if (CFDataGetLength(bytes) < static_cast<CFIndex>(sizeof(sockaddr))) continue;
                    if (auto address = FromNative(reinterpret_cast<const sockaddr*>(CFDataGetBytePtr(bytes))))
                        result.addresses.push_back(*address);
                }
            result.found = !result.addresses.empty();
            result.failure = HostResolveFailure::no_address;
            result.canonical_name = std::string(name);
        }
    }
    CFHostCancelInfoResolution(host, kCFHostAddresses);
    CFHostUnscheduleFromRunLoop(host, loop, kCFRunLoopDefaultMode);
    CFHostSetClient(host, nullptr, nullptr);
    CFRelease(host);
    return result;
}

}  // namespace ogplay::hal::detail
