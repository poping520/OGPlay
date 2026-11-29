#pragma once

#include "ogplay/app/export.h"
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ogplay::app {

struct HttpsResponse final {
    int status{};
    // Names lowercased, in response order.
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

struct HttpsRequest final {
    std::string host;
    // Origin-form request target, starting with '/'.
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    // Bounds the whole exchange after name resolution (which the host resolver bounds itself).
    std::chrono::milliseconds timeout{std::chrono::seconds(15)};
    std::size_t maximum_body{1U << 20U};
    // Polled between network waits; true abandons the request.
    std::function<bool()> cancelled;
};

// Blocking HTTPS GET on port 443 through the host sockets, resolver and TLS engine, for launcher
// metadata only (never guest traffic). The server chain must pass the host's trusted roots; the
// host name is sent as SNI but not matched against the certificate. Throws std::runtime_error on
// resolver, connection, TLS, timeout, cancellation, size or HTTP framing failures; any HTTP status
// is returned as is.
[[nodiscard]] OGPLAYCORE_API HttpsResponse HttpsGet(const HttpsRequest& request);

}  // namespace ogplay::app
