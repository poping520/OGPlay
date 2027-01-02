// Cancellable name resolution on glibc Linux: getaddrinfo_a, whose completion notification owns the request.
#include "../native_socket.h"

#include <algorithm>
#include <memory>
#include <string>

#include <signal.h>

namespace ogplay::hal::detail {

HostResolveResult ResolveCancellableNative(const std::string_view name, const std::function<bool()>& cancelled) {
    HostResolveResult result;
    if (cancelled()) return result;

    struct Resolution {
        std::string name;
        addrinfo hints{};
        gaicb request{};

        ~Resolution() {
            if (request.ar_result) ::freeaddrinfo(request.ar_result);
        }
    };

    auto state = std::make_shared<Resolution>();
    state->name = name;
    state->hints.ai_family = AF_UNSPEC;
    state->hints.ai_socktype = SOCK_STREAM;
    state->hints.ai_flags = AI_CANONNAME;
    state->request.ar_name = state->name.c_str();
    state->request.ar_request = &state->hints;
    // glibc cannot cancel an NSS query already in progress. Its completion
    // notification owns the request until then, without keeping the caller
    // or an OGPlay worker thread alive after cancellation.
    auto* completion = new std::shared_ptr<Resolution>(state);
    sigevent notification{};
    notification.sigev_notify = SIGEV_THREAD;
    notification.sigev_value.sival_ptr = completion;
    notification.sigev_notify_function = [](sigval value) {
        delete static_cast<std::shared_ptr<Resolution>*>(value.sival_ptr);
    };
    gaicb* requests[]{&state->request};
    if (::getaddrinfo_a(GAI_NOWAIT, requests, 1, &notification) != 0) {
        delete completion;
        return result;
    }
    const gaicb* pending[]{&state->request};
    while (::gai_error(&state->request) == EAI_INPROGRESS) {
        if (cancelled()) {
            // A request removed before it started is never notified, so
            // its completion reference is released here instead.
            if (::gai_cancel(&state->request) == EAI_CANCELED) delete completion;
            return result;
        }
        const timespec interval{0, 10'000'000};
        ::gai_suspend(pending, 1, &interval);
    }
    // Finished: the completion notification releases its own reference.
    if (cancelled()) return result;
    if (const auto error = ::gai_error(&state->request); error != 0) {
        result.failure = ResolveFailureOf(error);
        return result;
    }
    for (auto* entry = state->request.ar_result; entry; entry = entry->ai_next) {
        if (entry->ai_canonname && result.canonical_name.empty()) result.canonical_name = entry->ai_canonname;
        if (!entry->ai_addr) continue;
        if (auto address = FromNative(entry->ai_addr)) {
            address->port = 0;
            if (std::find(result.addresses.begin(), result.addresses.end(), *address) == result.addresses.end())
                result.addresses.push_back(*address);
        }
    }
    result.found = !result.addresses.empty();
    result.failure = HostResolveFailure::no_address;
    return result;
}

}  // namespace ogplay::hal::detail
