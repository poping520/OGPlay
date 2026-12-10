#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ogplay::hal {
class Clock;
}

namespace ogplay::runtime::net {
class GuestNetworkStack;

enum class HttpDownloadError { none, cancelled, offline, transport, tls, protocol, redirects, cannot_resume };

struct HttpDownloadResponse final {
    int status{};
    std::int64_t total{-1};
    std::string mime, etag, final_url;
    std::uint32_t retry_after_seconds{};
};

struct HttpDownloadRequest final {
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::int64_t offset{};
    std::string etag;
};

struct HttpDownloadResult final {
    HttpDownloadResponse response;
    HttpDownloadError error{HttpDownloadError::none};
    std::string detail;
    std::int64_t received{};
};

// Synchronous host-service GET, independent of guest threads/FDs. Callbacks run
// on the caller's host worker. Sink exceptions (e.g. VFS ENOSPC) propagate.
// Body storage is bounded; cancellation is checked across all IO waits.
[[nodiscard]] HttpDownloadResult DownloadHttpGet(GuestNetworkStack&, hal::Clock& deadline_clock,
                                                 const HttpDownloadRequest&, const std::function<bool()>& cancelled,
                                                 const std::function<std::int64_t()>& wall_millis,
                                                 const std::function<void(const HttpDownloadResponse&)>& headers,
                                                 const std::function<void(std::span<const std::byte>)>& write);
}  // namespace ogplay::runtime::net
