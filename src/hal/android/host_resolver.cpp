// Android has no cancellable resolver (Bionic lacks getaddrinfo_a): resolution stays synchronous.
#include "../native_socket.h"

namespace ogplay::hal::detail {

HostResolveResult ResolveCancellableNative(HostNetwork& network, const std::string_view name,
                                           const std::function<bool()>& cancelled) {
    return network.HostNetwork::ResolveCancellable(name, cancelled);
}

}  // namespace ogplay::hal::detail
