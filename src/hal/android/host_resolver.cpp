// Bionic has no cancellable resolver (no getaddrinfo_a): a cancelled lookup finishes on its own thread.
#include "../native_socket.h"

namespace ogplay::hal::detail {

HostResolveResult ResolveCancellableNative(const std::string_view name, const std::function<bool()>& cancelled) {
    return ResolveDetached(name, cancelled);
}

}  // namespace ogplay::hal::detail
