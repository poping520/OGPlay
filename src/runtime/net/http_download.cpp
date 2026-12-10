#include "ogplay/runtime/net/http_download.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>

#include "ogplay/base/logger.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_network.h"
#include "ogplay/hal/host_tls.h"
#include "ogplay/runtime/net/guest_network.h"

namespace ogplay::runtime::net {
namespace {
struct Failure {
    HttpDownloadError code;
    std::string text;
};

[[noreturn]] void Fail(HttpDownloadError code, std::string text) {
    throw Failure{code, std::move(text)};
}

std::string Lower(std::string text) {
    for (auto& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return text;
}

std::string Trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t");
    if (begin == text.npos) return {};
    return std::string(text.substr(begin, text.find_last_not_of(" \t") - begin + 1));
}

std::int64_t Number(std::string_view text, int base = 10) {
    std::int64_t n{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), n, base);
    if (error != std::errc{} || end != text.data() + text.size() || n < 0)
        Fail(HttpDownloadError::protocol, "invalid HTTP length");
    return n;
}

struct Url {
    bool secure{};
    std::string host, authority, path;
    std::uint16_t port{};
};

Url Parse(std::string_view url) {
    Url out;
    std::size_t prefix{};
    if (url.starts_with("http://")) {
        prefix = 7;
        out.port = 80;
    } else if (url.starts_with("https://")) {
        prefix = 8;
        out.port = 443;
        out.secure = true;
    } else
        Fail(HttpDownloadError::protocol, "only HTTP/HTTPS downloads are supported");
    const auto stop = url.find_first_of("/?#", prefix);
    out.authority = std::string(url.substr(prefix, stop == url.npos ? url.size() - prefix : stop - prefix));
    if (out.authority.empty() || out.authority.find_first_of("@\r\n\t []") != std::string::npos)
        Fail(HttpDownloadError::protocol, "invalid HTTP authority");
    const auto colon = out.authority.find(':');
    out.host = Lower(out.authority.substr(0, colon));
    if (colon != std::string::npos) {
        const auto port = Number(std::string_view(out.authority).substr(colon + 1));
        if (port < 1 || port > 65535) Fail(HttpDownloadError::protocol, "invalid HTTP port");
        out.port = static_cast<std::uint16_t>(port);
    }
    out.path = stop == url.npos ? "/" : std::string(url.substr(stop, url.find('#', stop) - stop));
    if (out.path.empty() || out.path.front() != '/') out.path.insert(0, "/");
    if (out.path.find_first_of("\r\n\t ") != std::string::npos) Fail(HttpDownloadError::protocol, "invalid HTTP path");
    return out;
}

std::string Redirect(const Url& base, std::string location) {
    if (location.starts_with("http://") || location.starts_with("https://")) return location;
    if (location.empty() || location.starts_with('#'))
        return std::string(base.secure ? "https://" : "http://") + base.authority + base.path + location;
    const std::string scheme = base.secure ? "https:" : "http:";
    if (location.starts_with("//")) return scheme + location;
    std::string path;
    if (location.starts_with('/'))
        path = std::move(location);
    else if (location.starts_with('?'))
        path = base.path.substr(0, base.path.find('?')) + location;
    else
        path = base.path.substr(0, base.path.rfind('/') + 1) + location;
    // Resolve dot segments without decoding escaped path bytes.
    const auto query = path.find_first_of("?#");
    const auto tail = query == path.npos ? "" : path.substr(query);
    path = path.substr(0, query);
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at < path.size()) {
        const auto end = path.find('/', at);
        const auto part = path.substr(at, end == path.npos ? path.size() - at : end - at);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".")
            parts.push_back(part);
        if (end == path.npos) break;
        at = end + 1;
    }
    std::string resolved;
    for (const auto& part : parts)
        resolved += "/" + part;
    if (resolved.empty()) resolved = "/";
    if (path.ends_with('/') && !resolved.ends_with('/')) resolved += '/';
    return scheme + "//" + base.authority + resolved + tail;
}

struct Wake {
    std::mutex mutex;
    std::condition_variable changed;
};

class Connection final {
public:
    GuestNetworkStack& net;
    hal::Clock& clock;
    const std::function<bool()>& cancelled;
    std::function<std::int64_t()> wall;
    std::shared_ptr<Wake> wake = std::make_shared<Wake>();
    std::unique_ptr<ServiceStream> stream;
    std::unique_ptr<hal::HostTlsSession> tls;
    std::uint64_t last_progress{};
    std::string buffered;
    std::size_t cursor{};

    Connection(GuestNetworkStack& n, hal::Clock& c, const std::function<bool()>& stop,
               std::function<std::int64_t()> millis)
        : net(n), clock(c), cancelled(stop), wall(std::move(millis)) {
        last_progress = clock.Ticks();
    }

    void Check() {
        if (cancelled && cancelled()) Fail(HttpDownloadError::cancelled, "download cancelled");
        if (net.Mode() != NetworkMode::online) Fail(HttpDownloadError::offline, "waiting for network");
        if (clock.Ticks() - last_progress > 30 * clock.TicksPerSecond())
            Fail(HttpDownloadError::transport, "HTTP IO timeout");
    }

    void Wait(bool read) {
        Check();
        if (auto* socket = stream->ReadinessSocket())
            static_cast<void>(socket->Wait(read, !read, std::chrono::milliseconds(20)));
        else {
            std::unique_lock lock(wake->mutex);
            wake->changed.wait_for(lock, std::chrono::milliseconds(10));
        }
    }

    void Open(const Url& url) {
        Check();
        const auto addresses = net.Resolve(url.host, cancelled);
        if (!addresses.found) Fail(HttpDownloadError::transport, "HTTP host resolution failed");
        for (auto address : addresses.addresses) {
            Check();
            address.port = url.port;
            int error{};
            stream = net.OpenServiceStream(address, [w = wake] { w->changed.notify_all(); }, &error);
            if (!stream) continue;
            for (;;) {
                const auto result = stream->FinishConnect();
                if (result == 0) break;
                if (result != -115 && result != -11) {
                    stream.reset();
                    break;
                }
                Wait(false);
            }
            if (stream) break;
        }
        if (!stream) Fail(HttpDownloadError::transport, "HTTP connection failed");
        last_progress = clock.Ticks();
        if (!url.secure) return;
        std::string error;
        tls = hal::CreateHostTlsSession(url.host, &error);
        if (!tls) Fail(HttpDownloadError::tls, error);
        tls->Configure({"TLSv1.2"}, {});
        for (;;) {
            Check();
            const auto result = tls->Handshake();
            Drain();
            if (result == hal::kHostTlsOk) break;
            if (result == hal::kHostTlsWantRead)
                Feed();
            else if (result != hal::kHostTlsWantWrite)
                Fail(HttpDownloadError::tls, tls->FailureReason());
        }
        const auto chain = tls->PeerChain();
        const auto trust = hal::VerifyServerChainWithHostRoots(chain, false, cancelled, wall());
        Check();
        if (!trust.trusted || chain.empty() || !hal::HostTlsCertificateMatchesName(chain.front(), url.host))
            Fail(HttpDownloadError::tls, "HTTPS certificate or hostname verification failed: " + trust.reason);
    }

    void RawWrite(std::span<const std::byte> data) {
        while (!data.empty()) {
            Check();
            const auto n = stream->Send(data);
            if (n == -11 || n == -115) {
                Wait(false);
                continue;
            }
            if (n <= 0) Fail(HttpDownloadError::transport, "HTTP socket write failed");
            data = data.subspan(static_cast<std::size_t>(n));
            last_progress = clock.Ticks();
        }
    }

    std::size_t RawRead(std::span<std::byte> data) {
        for (;;) {
            Check();
            const auto n = stream->Receive(data);
            if (n == -11) {
                Wait(true);
                continue;
            }
            if (n < 0) Fail(HttpDownloadError::transport, "HTTP socket read failed");
            if (n) last_progress = clock.Ticks();
            return static_cast<std::size_t>(n);
        }
    }

    void Drain() {
        for (;;) {
            const auto wire = tls->PullWire(65536);
            if (wire.empty()) return;
            RawWrite(wire);
        }
    }

    void Feed() {
        std::array<std::byte, 16384> wire{};
        const auto n = RawRead(wire);
        if (!n) Fail(HttpDownloadError::transport, "unexpected HTTPS EOF");
        tls->PushWire(std::span(wire).first(n));
    }

    void Write(std::string_view text) {
        auto bytes = std::as_bytes(std::span(text.data(), text.size()));
        if (!tls) return RawWrite(bytes);
        while (!bytes.empty()) {
            Check();
            const auto n = tls->Write(bytes);
            Drain();
            if (n > 0)
                bytes = bytes.subspan(static_cast<std::size_t>(n));
            else if (n == hal::kHostTlsIoWantRead)
                Feed();
            else if (n != hal::kHostTlsIoWantWrite)
                Fail(HttpDownloadError::tls, tls->FailureReason());
        }
    }

    std::size_t Read(std::span<std::byte> bytes) {
        if (!tls) return RawRead(bytes);
        for (;;) {
            Check();
            const auto n = tls->Read(bytes);
            Drain();
            if (n >= 0) return static_cast<std::size_t>(n);
            if (n == hal::kHostTlsIoWantRead)
                Feed();
            else if (n != hal::kHostTlsIoWantWrite)
                Fail(HttpDownloadError::tls, tls->FailureReason());
        }
    }

    bool Fill() {
        std::array<std::byte, 16384> data{};
        const auto n = Read(data);
        buffered.assign(reinterpret_cast<const char*>(data.data()), n);
        cursor = 0;
        return n != 0;
    }

    std::string Line() {
        std::string line;
        for (;;) {
            if (cursor == buffered.size() && !Fill()) Fail(HttpDownloadError::protocol, "truncated HTTP line");
            const auto c = buffered[cursor++];
            line += c;
            if (line.size() > 8192) Fail(HttpDownloadError::protocol, "HTTP line too long");
            if (c == '\n') {
                if (line.size() < 2 || line[line.size() - 2] != '\r')
                    Fail(HttpDownloadError::protocol, "invalid HTTP line");
                line.resize(line.size() - 2);
                return line;
            }
        }
    }

    void Body(std::int64_t length, const std::function<void(std::span<const std::byte>)>& write,
              std::int64_t& received) {
        while (length != 0) {
            Check();
            if (cursor == buffered.size() && !Fill()) {
                if (length < 0) return;
                Fail(HttpDownloadError::transport, "HTTP body shorter than Content-Length");
            }
            auto n = buffered.size() - cursor;
            if (length >= 0) n = std::min(n, static_cast<std::size_t>(length));
            write(std::as_bytes(std::span(buffered.data() + cursor, n)));
            cursor += n;
            received += static_cast<std::int64_t>(n);
            if (length >= 0) length -= static_cast<std::int64_t>(n);
        }
    }
};
}  // namespace

HttpDownloadResult DownloadHttpGet(GuestNetworkStack& network, hal::Clock& clock, const HttpDownloadRequest& request,
                                   const std::function<bool()>& cancelled, const std::function<std::int64_t()>& wall,
                                   const std::function<void(const HttpDownloadResponse&)>& headers,
                                   const std::function<void(std::span<const std::byte>)>& write) {
    HttpDownloadResult result;
    auto url = request.url;
    auto* logger = network.Config().logger;
    if (logger) logger->Write(base::LogLevel::info, "runtime.net.download", "HTTP GET started", {}, {{"url", url}});
    try {
        // API19 DownloadThread: at most MAX_REDIRECTS (5) HTTP attempts.
        for (int redirects = 0; redirects < 5; ++redirects) {
            const auto parsed = Parse(url);
            Connection connection(network, clock, cancelled, wall);
            connection.Open(parsed);
            std::string text = "GET " + parsed.path + " HTTP/1.1\r\nHost: " + parsed.authority +
                               "\r\nConnection: close\r\nAccept-Encoding: identity\r\n";
            for (const auto& [name, value] : request.headers) {
                if (name.empty() || name.find_first_of(":\r\n ") != name.npos ||
                    value.find_first_of("\r\n") != value.npos)
                    Fail(HttpDownloadError::protocol, "invalid request header");
                const auto lower = Lower(name);
                if (lower == "host" || lower == "connection" || lower == "content-length" || lower == "range" ||
                    lower == "accept-encoding")
                    continue;
                text += name + ": " + value + "\r\n";
            }
            if (request.offset > 0)
                text += "Range: bytes=" + std::to_string(request.offset) + "-\r\nIf-Match: " + request.etag + "\r\n";
            if (text.size() > 65536) Fail(HttpDownloadError::protocol, "request headers too large");
            connection.Write(text + "\r\n");
            std::map<std::string, std::string> fields;
            std::size_t header_bytes{};
            for (;;) {
                const auto status = connection.Line();
                if (status.size() < 12) Fail(HttpDownloadError::protocol, "short HTTP status line");
                if (!status.starts_with("HTTP/1.1 ") && !status.starts_with("HTTP/1.0 "))
                    Fail(HttpDownloadError::protocol, "invalid HTTP status line");
                result.response.status = static_cast<int>(Number(std::string_view(status).substr(9, 3)));
                fields.clear();
                for (;;) {
                    const auto line = connection.Line();
                    header_bytes += line.size() + 2;
                    if (header_bytes > 65536) Fail(HttpDownloadError::protocol, "HTTP headers too large");
                    if (line.empty()) break;
                    const auto colon = line.find(':');
                    if (colon == line.npos) Fail(HttpDownloadError::protocol, "malformed HTTP header");
                    const auto name = Lower(line.substr(0, colon));
                    const auto value = Trim(std::string_view(line).substr(colon + 1));
                    if (fields.contains(name) && fields[name] != value &&
                        (name == "content-length" || name == "transfer-encoding"))
                        Fail(HttpDownloadError::protocol, "conflicting HTTP framing headers");
                    fields[name] = value;
                }
                if (result.response.status >= 200 || result.response.status == 101) break;
            }
            const int status = result.response.status;
            result.response.final_url = url;
            if (status == 301 || status == 302 || status == 303 || status == 307) {
                if (!fields.contains("location")) Fail(HttpDownloadError::protocol, "redirect without Location");
                url = Redirect(parsed, fields["location"]);
                continue;
            }
            if (fields.contains("retry-after")) {
                const auto& value = fields["retry-after"];
                std::uint32_t seconds{};
                const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
                if (error == std::errc{} && end == value.data() + value.size())
                    result.response.retry_after_seconds = seconds;
            }
            if (logger)
                logger->Write(base::LogLevel::info, "runtime.net.download", "HTTP response received", {},
                              {{"url", url}, {"status", static_cast<std::int64_t>(status)}});
            if (status != 200 && status != 206) return result;
            if ((request.offset > 0) != (status == 206))
                Fail(HttpDownloadError::cannot_resume, "unexpected partial response");
            const auto chunked =
                fields.contains("transfer-encoding") && Lower(fields["transfer-encoding"]) == "chunked";
            if (fields.contains("transfer-encoding") && !chunked)
                Fail(HttpDownloadError::protocol, "unsupported transfer encoding");
            std::int64_t length = -1;
            if (!chunked && fields.contains("content-length")) length = Number(fields["content-length"]);
            if (!chunked && length < 0) Fail(HttpDownloadError::cannot_resume, "cannot determine download size");
            if (length >= 0 && request.offset > std::numeric_limits<std::int64_t>::max() - length)
                Fail(HttpDownloadError::protocol, "HTTP length overflow");
            result.response.total = length < 0 ? -1 : request.offset + length;
            if (status == 206) {
                const auto& range = fields["content-range"];
                const auto expected = "bytes " + std::to_string(request.offset) + "-";
                if (!range.starts_with(expected)) Fail(HttpDownloadError::cannot_resume, "invalid Content-Range");
                const auto slash = range.find('/');
                if (slash == range.npos) Fail(HttpDownloadError::protocol, "missing range total");
                result.response.total = Number(std::string_view(range).substr(slash + 1));
            }
            result.response.mime =
                Lower(Trim(std::string_view(fields["content-type"]).substr(0, fields["content-type"].find(';'))));
            result.response.etag = fields["etag"];
            headers(result.response);
            if (chunked) {
                for (;;) {
                    const auto line = connection.Line();
                    const auto n = Number(std::string_view(line).substr(0, line.find(';')), 16);
                    if (n == 0) {
                        std::size_t trailers{};
                        for (;;) {
                            const auto trailer = connection.Line();
                            trailers += trailer.size() + 2;
                            if (trailers > 65536) Fail(HttpDownloadError::protocol, "HTTP trailers too large");
                            if (trailer.empty()) break;
                        }
                        break;
                    }
                    connection.Body(n, write, result.received);
                    if (!connection.Line().empty()) Fail(HttpDownloadError::protocol, "invalid chunk delimiter");
                }
            } else
                connection.Body(length, write, result.received);
            if (logger)
                logger->Write(
                    base::LogLevel::info, "runtime.net.download", "HTTP GET completed", {},
                    {{"url", url}, {"status", static_cast<std::int64_t>(status)}, {"bytes", result.received}});
            return result;
        }
        Fail(HttpDownloadError::redirects, "too many redirects");
    } catch (const Failure& error) {
        result.error = error.code;
        result.detail = error.text;
    }
    if (logger)
        logger->Write(base::LogLevel::warn, "runtime.net.download", "HTTP GET stopped", {},
                      {{"url", url}, {"error", result.detail}, {"bytes", result.received}});
    return result;
}
}  // namespace ogplay::runtime::net
