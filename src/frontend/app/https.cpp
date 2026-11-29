#include "ogplay/app/https.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>

#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_network.h"
#include "ogplay/hal/host_tls.h"

namespace ogplay::app {
namespace {

constexpr int kEintr = 4;
constexpr int kEagain = 11;
constexpr int kEalready = 114;
constexpr int kEinprogress = 115;
constexpr std::size_t kMaximumHeaderBytes = 64U * 1024U;
constexpr std::uint64_t kSliceNs = 100'000'000;

class Deadline final {
public:
    explicit Deadline(const HttpsRequest& request)
        : request_(request),
          end_ns_(hal::Clock::SteadyTimestampNs() +
                  static_cast<std::uint64_t>(std::max<std::int64_t>(
                      0, std::chrono::duration_cast<std::chrono::nanoseconds>(request.timeout).count()))) {}

    void Check() const {
        if (request_.cancelled && request_.cancelled()) throw std::runtime_error("HTTPS request cancelled");
        if (hal::Clock::SteadyTimestampNs() >= end_ns_) throw std::runtime_error("HTTPS request timed out");
    }

    // One wait step: short enough to notice cancellation, never past the deadline.
    [[nodiscard]] std::chrono::milliseconds Slice() const {
        const auto now = hal::Clock::SteadyTimestampNs();
        const auto left = now >= end_ns_ ? 0 : end_ns_ - now;
        return std::chrono::milliseconds(std::max<std::uint64_t>(1, std::min(left, kSliceNs) / 1'000'000));
    }

private:
    const HttpsRequest& request_;
    std::uint64_t end_ns_;
};

std::string Errno(std::string_view what, std::int64_t status) {
    return std::string(what) + " failed (errno " + std::to_string(-status) + ")";
}

std::unique_ptr<hal::HostSocket> Connect(hal::HostNetwork& network, const hal::HostResolveResult& resolved,
                                         const Deadline& deadline) {
    std::string failure = "no address";
    for (auto address : resolved.addresses) {
        deadline.Check();
        address.port = 443;
        int error{};
        auto socket = network.Open(address.family, hal::HostSocketType::stream, &error);
        if (!socket) {
            failure = Errno("socket", error);
            continue;
        }
        auto status = socket->Connect(address);
        while (status == -kEinprogress || status == -kEalready || status == -kEintr) {
            deadline.Check();
            const auto ready = socket->Wait(false, true, deadline.Slice());
            if (ready.writable || ready.error || ready.hangup) status = socket->TakeError();
        }
        if (status == 0) return socket;
        failure = Errno("connect", status);
    }
    throw std::runtime_error("cannot connect: " + failure);
}

// Sends every ciphertext byte the TLS engine has queued.
void Flush(hal::HostSocket& socket, hal::HostTlsSession& tls, const Deadline& deadline) {
    for (;;) {
        const auto bytes = tls.PullWire(64U * 1024U);
        if (bytes.empty()) return;
        std::span<const std::byte> rest(bytes);
        while (!rest.empty()) {
            const auto sent = socket.Send(rest);
            if (sent > 0) {
                rest = rest.subspan(static_cast<std::size_t>(sent));
                continue;
            }
            if (sent != -kEagain && sent != -kEintr) throw std::runtime_error(Errno("send", sent));
            deadline.Check();
            static_cast<void>(socket.Wait(false, true, deadline.Slice()));
        }
    }
}

// Hands received ciphertext to the TLS engine; false once the peer closed the connection.
bool Fill(hal::HostSocket& socket, hal::HostTlsSession& tls, const Deadline& deadline) {
    std::array<std::byte, 16U * 1024U> buffer{};
    for (;;) {
        deadline.Check();
        const auto received = socket.Receive(buffer, false);
        if (received > 0) {
            tls.PushWire(std::span<const std::byte>(buffer.data(), static_cast<std::size_t>(received)));
            return true;
        }
        if (received == 0) return false;
        if (received != -kEagain && received != -kEintr) throw std::runtime_error(Errno("receive", received));
        static_cast<void>(socket.Wait(true, false, deadline.Slice()));
    }
}

std::string Lower(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    return result;
}

std::string_view Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

std::optional<std::size_t> ParseSize(std::string_view text, int base) {
    text = Trim(text);
    std::size_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

// The response once raw holds all of it; none while more bytes are needed. eof: the peer closed.
std::optional<HttpsResponse> TryParse(std::string_view raw, bool eof, std::size_t maximum_body) {
    const auto header_end = raw.find("\r\n\r\n");
    if (header_end == std::string_view::npos) {
        if (raw.size() > kMaximumHeaderBytes) throw std::runtime_error("HTTP response headers are too large");
        if (eof) throw std::runtime_error("connection closed before the HTTP response headers");
        return std::nullopt;
    }
    HttpsResponse response;
    auto head = raw.substr(0, header_end);
    const auto line_end = head.find("\r\n");
    const auto status_line = head.substr(0, line_end);
    if (!status_line.starts_with("HTTP/1.") || status_line.size() < 12 || status_line[8] != ' ')
        throw std::runtime_error("malformed HTTP status line");
    const auto status = ParseSize(status_line.substr(9, 3), 10);
    if (!status) throw std::runtime_error("malformed HTTP status code");
    response.status = static_cast<int>(*status);
    bool chunked{};
    std::optional<std::size_t> length;
    head = line_end == std::string_view::npos ? std::string_view{} : head.substr(line_end + 2);
    while (!head.empty()) {
        const auto end = head.find("\r\n");
        const auto line = head.substr(0, end);
        head = end == std::string_view::npos ? std::string_view{} : head.substr(end + 2);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) throw std::runtime_error("malformed HTTP header");
        auto name = Lower(line.substr(0, colon));
        const auto value = std::string(Trim(line.substr(colon + 1)));
        if (name == "transfer-encoding" && Lower(value).find("chunked") != std::string::npos) chunked = true;
        if (name == "content-length") {
            length = ParseSize(value, 10);
            if (!length) throw std::runtime_error("malformed HTTP Content-Length");
        }
        response.headers.emplace_back(std::move(name), value);
    }
    auto body = raw.substr(header_end + 4);
    if (chunked) {
        for (;;) {
            const auto size_end = body.find("\r\n");
            if (size_end == std::string_view::npos) break;
            const auto size_text = body.substr(0, std::min(size_end, body.find(';')));
            const auto size = ParseSize(size_text, 16);
            if (!size) throw std::runtime_error("malformed HTTP chunk size");
            if (*size == 0) {
                // The last chunk, then optional trailers up to an empty line.
                const auto rest = body.substr(size_end + 2);
                if (rest.starts_with("\r\n") || rest.find("\r\n\r\n") != std::string_view::npos) return response;
                break;
            }
            if (*size > maximum_body || response.body.size() + *size > maximum_body)
                throw std::runtime_error("HTTP response body is too large");
            if (body.size() < size_end + 2 + *size + 2) break;
            response.body.append(body.substr(size_end + 2, *size));
            if (body.substr(size_end + 2 + *size, 2) != "\r\n") throw std::runtime_error("malformed HTTP chunk");
            body.remove_prefix(size_end + 2 + *size + 2);
        }
        if (eof) throw std::runtime_error("connection closed inside a chunked HTTP body");
        return std::nullopt;
    }
    if (length) {
        if (*length > maximum_body) throw std::runtime_error("HTTP response body is too large");
        if (body.size() < *length) {
            if (eof) throw std::runtime_error("connection closed before the HTTP body ended");
            return std::nullopt;
        }
        response.body = std::string(body.substr(0, *length));
        return response;
    }
    if (body.size() > maximum_body) throw std::runtime_error("HTTP response body is too large");
    if (!eof) return std::nullopt;
    response.body = std::string(body);
    return response;
}

bool HasLineBreak(std::string_view text) {
    return text.find_first_of("\r\n") != std::string_view::npos;
}

}  // namespace

HttpsResponse HttpsGet(const HttpsRequest& request) {
    if (request.host.empty() || HasLineBreak(request.host) || !request.target.starts_with('/') ||
        HasLineBreak(request.target))
        throw std::invalid_argument("invalid HTTPS request target");
    if (!hal::HostTlsAvailable()) throw std::runtime_error("host TLS engine is unavailable");
    const Deadline deadline(request);
    const auto network = hal::CreateSystemHostNetwork();
    const auto resolved = network->Resolve(request.host);
    if (!resolved.found || resolved.addresses.empty())
        throw std::runtime_error("cannot resolve " + request.host);
    const auto socket = Connect(*network, resolved, deadline);

    std::string error;
    const auto tls = hal::CreateHostTlsSession(request.host, &error);
    if (!tls) throw std::runtime_error("TLS setup failed: " + error);
    tls->Configure({"TLSv1.2"}, {});
    for (;;) {
        deadline.Check();
        const auto status = tls->Handshake();
        Flush(*socket, *tls, deadline);
        if (status == hal::kHostTlsOk) break;
        if (status == hal::kHostTlsWantRead) {
            if (!Fill(*socket, *tls, deadline)) throw std::runtime_error("connection closed during TLS handshake");
            continue;
        }
        if (status != hal::kHostTlsWantWrite) throw std::runtime_error("TLS handshake failed");
    }
    const auto trust = hal::VerifyServerChainWithHostRoots(tls->PeerChain());
    if (!trust.trusted) throw std::runtime_error("server certificate is not trusted: " + trust.reason);

    std::string text = "GET " + request.target + " HTTP/1.1\r\nHost: " + request.host +
                       "\r\nConnection: close\r\nAccept-Encoding: identity\r\n";
    for (const auto& [name, value] : request.headers) {
        if (name.empty() || HasLineBreak(name) || HasLineBreak(value) || name.find(':') != std::string::npos)
            throw std::invalid_argument("invalid HTTP request header");
        text += name + ": " + value + "\r\n";
    }
    text += "\r\n";
    std::span<const std::byte> rest(reinterpret_cast<const std::byte*>(text.data()), text.size());
    while (!rest.empty()) {
        deadline.Check();
        const auto written = tls->Write(rest);
        Flush(*socket, *tls, deadline);
        if (written > 0) {
            rest = rest.subspan(static_cast<std::size_t>(written));
        } else if (written == hal::kHostTlsIoWantRead) {
            if (!Fill(*socket, *tls, deadline)) throw std::runtime_error("connection closed while sending");
        } else if (written != hal::kHostTlsIoWantWrite) {
            throw std::runtime_error("TLS write failed");
        }
    }

    std::string raw;
    std::array<std::byte, 16U * 1024U> buffer{};
    for (;;) {
        deadline.Check();
        const auto read = tls->Read(buffer);
        if (read > 0) {
            raw.append(reinterpret_cast<const char*>(buffer.data()), static_cast<std::size_t>(read));
            if (raw.size() > request.maximum_body + kMaximumHeaderBytes)
                throw std::runtime_error("HTTP response is too large");
            if (auto response = TryParse(raw, false, request.maximum_body)) return std::move(*response);
            continue;
        }
        if (read == hal::kHostTlsIoWantRead) {
            Flush(*socket, *tls, deadline);
            if (Fill(*socket, *tls, deadline)) continue;
        } else if (read == hal::kHostTlsIoWantWrite) {
            Flush(*socket, *tls, deadline);
            continue;
        } else if (read != hal::kHostTlsClosed) {
            throw std::runtime_error("TLS read failed");
        }
        // The peer closed (an unexpected EOF counts as a close).
        return *TryParse(raw, true, request.maximum_body);
    }
}

}  // namespace ogplay::app
