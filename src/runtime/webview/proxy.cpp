#include "ogplay/runtime/webview/proxy.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/hal/host_network.h"
#include "ogplay/hal/host_tls.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/thread.h"
#include "ogplay/core/logger.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <set>

namespace ogplay::runtime::webview {
namespace {
using Bytes = std::vector<std::byte>;

std::span<const std::byte> Data(std::string_view text) {
    return std::as_bytes(std::span(text.data(), text.size()));
}

std::string Lower(std::string value) {
    for (auto& c : value)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return value;
}

std::string Base64(std::span<const std::byte> data) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < data.size(); i += 3) {
        auto n = std::to_integer<unsigned>(data[i]) << 16;
        if (i + 1 < data.size()) n |= std::to_integer<unsigned>(data[i + 1]) << 8;
        if (i + 2 < data.size()) n |= std::to_integer<unsigned>(data[i + 2]);
        out += alphabet[n >> 18];
        out += alphabet[(n >> 12) & 63];
        out += i + 1 < data.size() ? alphabet[(n >> 6) & 63] : '=';
        out += i + 2 < data.size() ? alphabet[n & 63] : '=';
    }
    return out;
}

std::string Random() {
    std::array<std::byte, 24> bytes{};
    hal::FillSecureRandom(bytes);
    return Base64(bytes);
}

std::string Origin(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == url.npos) return {};
    auto result = Lower(std::string(url.substr(0, url.find_first_of("/?#", scheme + 3))));
    const bool secure = result.starts_with("https://") || result.starts_with("wss://");
    const std::string_view port = secure ? ":443" : ":80";
    if (result.ends_with(port)) result.resize(result.size() - port.size());
    return result;
}

std::string Canonical(std::string_view url) {
    auto separator = url.find("://");
    if (separator == url.npos) return std::string(url);
    auto end = url.find_first_of("/?#", separator + 3);
    auto authority = Lower(std::string(url.substr(0, end)));
    const bool secure = authority.starts_with("https://") || authority.starts_with("wss://");
    const auto port = secure ? ":443" : ":80";
    if (authority.ends_with(port)) authority.resize(authority.size() - std::char_traits<char>::length(port));
    std::string path = end == url.npos ? "/" : std::string(url.substr(end));
    if (auto fragment = path.find('#'); fragment != path.npos) path.resize(fragment);
    if (path.empty() || path[0] == '?') path.insert(0, "/");
    return authority + path;
}

struct Failure {
    const char* reason{"connection cancelled or malformed"};
};

void Pause() {
    hal::SleepPreciseNs(5'000'000);
}
}  // namespace

std::size_t SelectView(std::span<const std::string> urls, std::string_view url, std::string_view referer,
                       std::string_view origin, bool* ambiguous) {
    std::size_t selected = 0, count = 0;
    for (int pass = 0; pass != 4; ++pass) {
        count = 0;
        for (std::size_t i = 0; i < urls.size(); ++i) {
            const bool matches =
                pass == 0   ? Canonical(urls[i]) == Canonical(url)
                : pass == 1 ? (!referer.empty() && Canonical(urls[i]) == Canonical(referer))
                : pass == 2 ? (!Origin(urls[i]).empty() &&
                               Origin(urls[i]) == (origin.empty() ? Origin(referer) : Lower(std::string(origin))))
                            : true;
            if (matches) {
                if (!count) selected = i;
                ++count;
            }
        }
        if (count) break;
    }
    if (ambiguous) *ambiguous = count > 1;
    return selected;
}

struct ProxyView::State {
    struct Response {
        std::string mime, encoding;
        std::optional<Bytes> data;
        bool proceed{}, streamed{};
        std::string id;
    };

    std::mutex mutex;
    std::atomic<bool> closed{};
    std::string main_url;
    std::deque<hal::WebContentEvent> events;
    std::map<std::string, std::optional<Response>> waiting;
    std::set<std::string> ssl_allowed;
    bool ssl_cancelled{};
    std::function<void()> wake;

    void Event(hal::WebContentEvent event) {
        std::lock_guard lock(mutex);
        if (closed) return;
        const bool notify = events.empty();
        events.push_back(std::move(event));
        if (notify && wake) wake();
    }
};

ProxyView::~ProxyView() {
    Cancel();
}

void ProxyView::Cancel() {
    state->closed = true;
    std::lock_guard lock(state->mutex);
    state->waiting.clear();
    state->events.clear();
    state->wake = {};
}

void ProxyView::ClearSslPreferences() {
    std::lock_guard lock(state->mutex);
    state->ssl_allowed.clear();
    state->ssl_cancelled = false;
}

void ProxyView::SetWake(std::function<void()> wake) {
    std::lock_guard lock(state->mutex);
    state->wake = std::move(wake);
    if (!state->events.empty() && state->wake) state->wake();
}

void ProxyView::SetMainUrl(std::string url, bool navigation) {
    std::lock_guard lock(state->mutex);
    if (navigation || Canonical(state->main_url) != Canonical(url)) state->ssl_cancelled = false;
    if (Canonical(state->main_url) != Canonical(url)) state->main_url = std::move(url);
}

std::optional<hal::WebContentEvent> ProxyView::Poll() {
    std::lock_guard lock(state->mutex);
    if (state->events.empty()) return {};
    auto event = std::move(state->events.front());
    state->events.pop_front();
    return event;
}

void ProxyView::Resource(std::string id, std::string mime, std::string encoding, std::optional<Bytes> data,
                         bool streamed) {
    std::lock_guard lock(state->mutex);
    auto it = state->waiting.find(id);
    if (it != state->waiting.end())
        it->second = State::Response{std::move(mime), std::move(encoding), std::move(data), false, streamed, {}};
}

void ProxyView::Reply(std::string id, bool proceed) {
    std::lock_guard lock(state->mutex);
    auto it = state->waiting.find(id);
    if (it != state->waiting.end()) {
        if (!proceed) state->ssl_cancelled = true;
        it->second = State::Response{{}, {}, {}, proceed, false, {}};
    }
}

struct Proxy::Core {
    net::GuestNetworkStack& network;
    std::unique_ptr<hal::HostLoopbackListener> listener;
    hal::HostTlsIdentity identity;
    hal::WebContentProxy config;
    std::atomic<bool> stopped{};
    std::atomic<std::uint64_t> sequence{};
    std::mutex mutex;
    std::vector<std::weak_ptr<ProxyView::State>> views;
    std::unique_ptr<hal::HostThread> accept_thread;

    struct Worker {
        std::shared_ptr<std::atomic<bool>> done;
        std::unique_ptr<hal::HostThread> thread;
    };

    std::vector<Worker> workers;  // Accept thread only, joined after accept stops.

    explicit Core(net::GuestNetworkStack& net) : network(net) {}

    void Log(std::string_view message, std::vector<core::LogField> fields = {}) {
        if (auto logger = network.Config().logger)
            logger->Write(core::LogLevel::info, "runtime.webview.proxy", message, {}, std::move(fields));
    }

    std::shared_ptr<ProxyView::State> Route(std::string_view url, std::string_view referer, std::string_view origin) {
        std::lock_guard lock(mutex);
        std::vector<std::shared_ptr<ProxyView::State>> live;
        std::vector<std::string> urls;
        for (auto it = views.begin(); it != views.end();) {
            auto view = it->lock();
            if (!view || view->closed) {
                it = views.erase(it);
                continue;
            }
            ++it;
            live.push_back(view);
            std::lock_guard guard(view->mutex);
            urls.push_back(view->main_url);
        }
        if (live.empty()) throw Failure{};
        bool ambiguous{};
        auto result = live[SelectView(urls, url, referer, origin, &ambiguous)];
        if (ambiguous)
            result->Event({"degraded", {}, "WebView.proxyRequestOwner: ambiguous; using earliest live view", {}});
        return result;
    }
};

namespace {
// Nonblocking transport. Each direction has one bounded TLS record buffer;
// slow peers stop reads upstream instead of growing a response in memory.
class Stream {
public:
    Proxy::Core& core;
    hal::HostSocket& client;
    int descriptor{-1};
    std::shared_ptr<ProxyView::State> owner;
    std::unique_ptr<hal::HostTlsSession> tls;
    bool upstream{};

    Stream(Proxy::Core& core, hal::HostSocket& socket, bool up = false) : core(core), client(socket), upstream(up) {}

    ~Stream() { Close(); }

    void Close() {
        tls.reset();
        if (descriptor >= 0) {
            try {
                core.network.FileSystem().Close(descriptor);
            } catch (...) {
            }
            descriptor = -1;
        }
    }

    bool Cancelled() {
        if (core.stopped || (owner && owner->closed)) return true;
        std::array<std::byte, 1> peek{};
        const auto count = client.Receive(peek, true);
        return count == 0 || (count < 0 && count != -11 && count != -4);
    }

    void Check() {
        if (Cancelled()) throw Failure{};
    }

    std::int64_t RawRead(std::span<std::byte> data) {
        return upstream ? core.network.Receive(descriptor, data, net::kMsgDontWait, nullptr)
                        : client.Receive(data, false);
    }

    std::int64_t RawWrite(std::span<const std::byte> data) {
        return upstream ? core.network.Send(descriptor, data, net::kMsgDontWait | net::kMsgNoSignal, nullptr)
                        : client.Send(data);
    }

    void WireWrite(std::span<const std::byte> data) {
        while (!data.empty()) {
            Check();
            const auto n = RawWrite(data);
            if (n > 0)
                data = data.subspan(static_cast<std::size_t>(n));
            else if (n == -11 || n == -4)
                Pause();
            else
                throw Failure{};
        }
    }

    void Flush() {
        if (tls)
            for (;;) {
                auto wire = tls->PullWire(16384);
                if (wire.empty()) break;
                WireWrite(wire);
            }
    }

    int Read(std::span<std::byte> data, bool wait = true) {
        for (;;) {
            Check();
            if (!tls) {
                const auto n = RawRead(data);
                if (n == -11 || n == -4) {
                    if (!wait) return -11;
                    Pause();
                    continue;
                }
                if (n < 0) throw Failure{};
                return static_cast<int>(n);
            }
            auto n = tls->Read(data);
            Flush();
            if (n >= 0) return n;
            if (n != hal::kHostTlsIoWantRead && n != hal::kHostTlsIoWantWrite) throw Failure{};
            std::array<std::byte, 16384> wire{};
            const auto r = RawRead(wire);
            if (r > 0)
                tls->PushWire(std::span(wire).first(static_cast<std::size_t>(r)));
            else if (r == -11 || r == -4) {
                if (!wait) return -11;
                Pause();
            } else if (!r)
                return 0;
            else
                throw Failure{};
        }
    }

    void Write(std::span<const std::byte> data) {
        if (!tls) return WireWrite(data);
        while (!data.empty()) {
            Check();
            const auto n = tls->Write(data);
            Flush();
            if (n > 0)
                data = data.subspan(static_cast<std::size_t>(n));
            else
                throw Failure{};  // TLS 1.2+ has no renegotiation in this proxy.
        }
    }

    void Write(std::string_view text) { Write(Data(text)); }

    void Handshake() {
        while (true) {
            Check();
            const auto n = tls->Handshake();
            Flush();
            if (n == hal::kHostTlsOk) return;
            if (n != hal::kHostTlsWantRead && n != hal::kHostTlsWantWrite) throw Failure{};
            std::array<std::byte, 16384> bytes{};
            const auto r = RawRead(bytes);
            if (r > 0)
                tls->PushWire(std::span(bytes).first(static_cast<std::size_t>(r)));
            else if (r == -11 || r == -4)
                Pause();
            else
                throw Failure{};
        }
    }
};

struct Reader {
    Stream& stream;
    std::string buffer;

    bool Fill(bool wait = true) {
        std::array<std::byte, 16384> bytes{};
        const auto n = stream.Read(bytes, wait);
        if (n <= 0) return false;
        buffer.append(reinterpret_cast<const char*>(bytes.data()), static_cast<std::size_t>(n));
        return true;
    }

    std::string Until(std::string_view delimiter, std::size_t limit = 65536) {
        while (true) {
            auto end = buffer.find(delimiter);
            if (end != buffer.npos) {
                end += delimiter.size();
                auto text = buffer.substr(0, end);
                buffer.erase(0, end);
                return text;
            }
            if (buffer.size() >= limit || !Fill()) throw Failure{"HTTP header/trailer incomplete or too large"};
        }
    }

    void Copy(Stream& to, std::uint64_t size) {
        while (size) {
            if (buffer.empty() && !Fill()) throw Failure{};
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(size, buffer.size()));
            to.Write(std::string_view(buffer).substr(0, n));
            buffer.erase(0, n);
            size -= n;
        }
    }
};

struct Header {
    std::string wire, first;
    std::map<std::string, std::string> fields;

    explicit Header(std::string text) : wire(std::move(text)) {
        auto end = wire.find("\r\n");
        if (end == wire.npos) throw Failure{};
        first = wire.substr(0, end);
        for (auto pos = end + 2; pos + 2 < wire.size(); pos = end + 2) {
            end = wire.find("\r\n", pos);
            if (end == wire.npos) throw Failure{};
            auto colon = wire.find(':', pos);
            if (colon >= end) throw Failure{};
            auto key = Lower(wire.substr(pos, colon - pos));
            auto start = wire.find_first_not_of(" \t", colon + 1);
            auto value = start < end ? wire.substr(start, end - start) : "";
            if (fields.contains(key) && (key == "content-length" || key == "transfer-encoding")) throw Failure{};
            fields[key] = value;
        }
        if (fields.contains("content-length") && fields.contains("transfer-encoding"))
            throw Failure{"ambiguous HTTP framing"};
    }

    std::string Get(const std::string& key) const {
        auto it = fields.find(key);
        return it == fields.end() ? "" : it->second;
    }
};

std::uint64_t Length(std::string_view text, int base = 10) {
    std::uint64_t n{};
    const auto r = std::from_chars(text.data(), text.data() + text.size(), n, base);
    if (r.ec != std::errc{} || r.ptr != text.data() + text.size()) throw Failure{};
    return n;
}

void Body(Reader& from, Stream& to, const Header& header, bool response) {
    const auto transfer = Lower(header.Get("transfer-encoding"));
    if (!transfer.empty()) {
        if (transfer != "chunked") throw Failure{};
        while (true) {
            auto line = from.Until("\r\n");
            auto end = line.find(';');
            const auto n = Length(std::string_view(line).substr(0, end == line.npos ? line.size() - 2 : end), 16);
            to.Write(line);
            if (n) {
                from.Copy(to, n);
                if (from.Until("\r\n", 2) != "\r\n") throw Failure{};
                to.Write("\r\n");
            } else {
                while (true) {
                    auto trailer = from.Until("\r\n");
                    to.Write(trailer);
                    if (trailer == "\r\n") return;
                }
            }
        }
    }
    const auto length = header.Get("content-length");
    if (!length.empty())
        from.Copy(to, Length(length));
    else if (response) {
        do {
            to.Write(from.buffer);
            from.buffer.clear();
        } while (from.Fill());
    }
}

ProxyView::State::Response Callback(Stream& stream, const std::string& type, const std::string& url,
                                    const std::string& detail = {}) {
    auto view = stream.owner;
    auto key = "proxy:" + std::to_string(++stream.core.sequence);
    {
        std::lock_guard lock(view->mutex);
        if (view->closed || (type == "ssl" && view->ssl_cancelled)) throw Failure{};
        view->waiting.emplace(key, std::nullopt);
    }

    struct Cleanup {
        std::shared_ptr<ProxyView::State> state;
        std::string key;

        ~Cleanup() {
            std::lock_guard lock(state->mutex);
            state->waiting.erase(key);
        }
    } cleanup{view, key};

    view->Event({type, key, url, detail});
    for (;;) {
        stream.Check();
        {
            std::lock_guard lock(view->mutex);
            if (type == "ssl" && view->ssl_cancelled) throw Failure{};
            auto it = view->waiting.find(key);
            if (it == view->waiting.end()) throw Failure{};
            if (it->second) {
                auto result = std::move(*it->second);
                result.id = key;
                view->waiting.erase(it);
                return result;
            }
        }
        Pause();
    }
}

void Connect(Stream& stream, const std::string& host, std::uint16_t port) {
    if (stream.core.network.Mode() != net::NetworkMode::online) throw Failure{};
    auto addresses = stream.core.network.Resolve(host, [&] { return stream.Cancelled(); });
    stream.Check();
    for (auto address : addresses.addresses) {
        address.port = port;
        stream.descriptor = stream.core.network.Socket(address.family, net::kSockStream | net::kSockNonBlock, 0);
        if (stream.descriptor < 0) continue;
        auto result = stream.core.network.Connect(stream.descriptor, address);
        while (result == -115 || result == -114) {
            stream.Check();
            Pause();
            result = stream.core.network.Connect(stream.descriptor, address);
        }
        if (!result || result == -106) {
            if (auto logger = stream.core.network.Config().logger)
                logger->Write(core::LogLevel::info, "runtime.net", "WebView proxy egress connect", {},
                              {{"host", host},
                               {"address", net::FormatNumericAddress(address)},
                               {"port", static_cast<std::uint64_t>(port)},
                               {"result", std::int64_t{0}}},
                              {.mode = core::RateLimitMode::none});
            return;
        }
        stream.Close();
    }
    throw Failure{"upstream connection failed"};
}

void Upgrade(Reader& down, Reader& up) {
    up.stream.Write(down.buffer);
    down.stream.Write(up.buffer);
    down.buffer.clear();
    up.buffer.clear();
    while (true) {
        std::array<std::byte, 16384> data{};
        bool progress = false;
        for (auto pair : {std::pair{&down.stream, &up.stream}, std::pair{&up.stream, &down.stream}}) {
            auto n = pair.first->Read(data, false);
            if (n == 0) return;
            if (n > 0) {
                pair.second->Write(std::span(data).first(static_cast<std::size_t>(n)));
                progress = true;
            }
        }
        if (!progress) Pause();
    }
}

void Serve(Proxy::Core& core, hal::HostSocket& socket) {
    Stream down(core, socket);
    Reader request{down, {}};
    Header connect(request.Until("\r\n\r\n"));
    const auto expected = "Basic " + Base64(Data(core.config.username + ":" + core.config.password));
    if (connect.Get("proxy-authorization") != expected) {
        down.Write(
            "HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"OGPlay WebView\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    if (!connect.first.starts_with("CONNECT ") || !connect.first.ends_with(" HTTP/1.1")) throw Failure{};
    auto authority = connect.first.substr(8, connect.first.size() - 17);
    const auto colon = authority.rfind(':');
    if (colon == authority.npos) throw Failure{};
    auto host = authority.substr(0, colon);
    auto number = Length(std::string_view(authority).substr(colon + 1));
    if (!number || number > 65535 || host.empty()) throw Failure{};
    core.Log("authenticated tunnel", {{"host", host}, {"port", number}});
    if (core.network.Mode() != net::NetworkMode::online) throw Failure{};
    down.Write("HTTP/1.1 200 Connection Established\r\n\r\n");
    while (request.buffer.empty())
        request.Fill();
    const bool secure = static_cast<unsigned char>(request.buffer[0]) == 22;
    if (secure) {
        std::string error;
        down.tls = hal::CreateHostTlsServerSession(core.identity, &error);
        if (!down.tls) throw Failure{};
        down.tls->PushWire(Data(request.buffer));
        request.buffer.clear();
        down.Handshake();
    }
    Stream up(core, socket, true);
    Reader response{up, {}};
    std::vector<Bytes> chain;
    bool trust_error{};
    while (!core.stopped) {
        Header header(request.Until("\r\n\r\n"));
        auto space = header.first.find(' '), last = header.first.rfind(' ');
        if (space == header.first.npos || space == last) throw Failure{};
        auto method = header.first.substr(0, space), path = header.first.substr(space + 1, last - space - 1);
        if (!path.starts_with('/')) throw Failure{};
        const bool websocket = Lower(header.Get("upgrade")) == "websocket";
        auto url = std::string(websocket ? (secure ? "wss://" : "ws://") : (secure ? "https://" : "http://")) +
                   header.Get("host") + path;
        down.owner = core.Route(url, header.Get("referer"), header.Get("origin"));
        up.owner = down.owner;
        {
            std::lock_guard lock(down.owner->mutex);
            if (Canonical(down.owner->main_url) == Canonical(url)) url = down.owner->main_url;
        }
        core.Log("resource request routed", {{"host", host}, {"secure", secure}});
        auto replacement = Callback(down, "resource", url);
        if (replacement.data) {
            core.Log("intercept response", {{"host", host}});

            struct CloseResource {
                std::shared_ptr<ProxyView::State> view;
                std::string id;

                ~CloseResource() {
                    if (!id.empty()) view->Event({"resource-close", {}, id, {}});
                }
            } close_resource{down.owner, replacement.streamed ? replacement.id : std::string{}};

            if (replacement.mime.find_first_of("\r\n") != replacement.mime.npos ||
                replacement.encoding.find_first_of("\r\n") != replacement.encoding.npos)
                throw Failure{};
            if (replacement.streamed) {
                down.Write("HTTP/1.1 200 OK\r\nContent-Type: " + replacement.mime +
                           (replacement.encoding.empty() ? "" : "; charset=" + replacement.encoding) +
                           "\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
                if (method != "HEAD") {
                    for (;;) {
                        auto chunk = Callback(down, "resource-read", replacement.id);
                        if (!chunk.data) break;
                        if (chunk.data->size() > 16384) throw Failure{"intercept chunk exceeds bounded stream size"};
                        if (chunk.data->empty()) continue;
                        std::array<char, 32> size{};
                        const auto encoded =
                            std::to_chars(size.data(), size.data() + size.size(), chunk.data->size(), 16);
                        down.Write(std::string_view(size.data(), static_cast<std::size_t>(encoded.ptr - size.data())));
                        down.Write("\r\n");
                        down.Write(*chunk.data);
                        down.Write("\r\n");
                    }
                    down.Write("0\r\n\r\n");
                }
                return;
            }
            down.Write("HTTP/1.1 200 OK\r\nContent-Type: " + replacement.mime +
                       (replacement.encoding.empty() ? "" : "; charset=" + replacement.encoding) +
                       "\r\nContent-Length: " + std::to_string(replacement.data->size()) +
                       "\r\nConnection: close\r\n\r\n");
            if (method != "HEAD") down.Write(*replacement.data);
            return;
        }
        if (up.descriptor < 0) {
            core.Log("opening upstream", {{"host", host}, {"port", number}});
            Connect(up, host, static_cast<std::uint16_t>(number));
            if (secure) {
                std::string error;
                up.tls = hal::CreateHostTlsSession(host, &error);
                if (!up.tls) throw Failure{};
                up.tls->Configure({"TLSv1.2"}, {});
                up.Handshake();
                chain = up.tls->PeerChain();
                if (chain.empty()) throw Failure{};
                auto trust = hal::VerifyServerChainWithHostRoots(chain, false, [&] { return down.Cancelled(); });
                down.Check();
                trust_error = !trust.trusted || !hal::HostTlsCertificateMatchesName(chain.front(), host);
            }
        }
        if (secure) {
            // A pooled tunnel may carry requests belonging to different views.
            // Certificate exceptions must never leak between their channels.
            if (trust_error) {
                const auto preference = authority + ":" + Base64(chain.front());
                bool allowed{};
                {
                    std::lock_guard lock(down.owner->mutex);
                    allowed = down.owner->ssl_allowed.contains(preference);
                }
                if (!allowed) {
                    if (!Callback(down, "ssl", Base64(chain.front()), url).proceed) throw Failure{};
                    std::lock_guard lock(down.owner->mutex);
                    down.owner->ssl_allowed.insert(preference);
                }
            }
            bool main_frame{};
            {
                std::lock_guard lock(down.owner->mutex);
                main_frame = Canonical(down.owner->main_url) == Canonical(url);
            }
            if (main_frame) down.owner->Event({"certificate", {}, Base64(chain.front()), {}});
        }
        up.Write(header.wire);
        // Expect/100-continue is acknowledged locally before streaming the body.
        if (Lower(header.Get("expect")) == "100-continue") down.Write("HTTP/1.1 100 Continue\r\n\r\n");
        Body(request, up, header, false);
        for (;;) {
            Header reply(response.Until("\r\n\r\n"));
            auto status = reply.first.size() >= 12 ? reply.first.substr(9, 3) : "";
            if (status == "100") continue;
            down.Write(reply.wire);
            if (status == "101") {
                Upgrade(request, response);
                return;
            }
            if (status.starts_with('1')) continue;
            if (method != "HEAD" && status != "204" && status != "304") Body(response, down, reply, true);
            if (Lower(reply.Get("connection")) == "close" || Lower(header.Get("connection")) == "close" ||
                (reply.Get("content-length").empty() && reply.Get("transfer-encoding").empty() && method != "HEAD" &&
                 status != "204" && status != "304"))
                return;
            break;
        }
    }
}
}  // namespace

Proxy::Proxy(net::GuestNetworkStack& network) : core_(std::make_shared<Core>(network)) {
    auto& core = *core_;
    int error{};
    core.listener = hal::CreateHostLoopbackListener(&error);
    std::string tls_error;
    core.identity = hal::CreateHostTlsIdentity("ogplay-webview.invalid", &tls_error);
    if (!core.listener || core.identity.certificate.empty()) throw std::runtime_error("WebView proxy setup failed");
    core.config = {core.listener->Port(), Random(), Random(), core.identity.certificate};
    core.accept_thread = hal::StartHostThread([owner = core_] {
        auto& core = *owner;
        while (!core.stopped) {
            for (auto it = core.workers.begin(); it != core.workers.end();) {
                if (*it->done) {
                    it->thread->Join();
                    it = core.workers.erase(it);
                } else
                    ++it;
            }
            int error{};
            auto socket = core.listener->Accept(&error);
            if (!socket) {
                Pause();
                continue;
            }
            if (core.workers.size() >= 32) continue;
            auto done = std::make_shared<std::atomic<bool>>(false);
            auto connection = std::shared_ptr<hal::HostSocket>(std::move(socket));
            core.workers.push_back(
                {done, hal::StartHostThread([owner, connection, done] {
                     try {
                         Serve(*owner, *connection);
                     } catch (const Failure& failure) {
                         if (!owner->stopped) owner->Log("connection ended", {{"reason", std::string(failure.reason)}});
                     } catch (const std::exception& error) {
                         if (!owner->stopped) owner->Log("connection failed", {{"reason", std::string(error.what())}});
                     } catch (...) {
                         if (!owner->stopped) owner->Log("connection ended before completion");
                     }
                     *done = true;
                 })});
        }
    });
}

Proxy::~Proxy() {
    Stop();
}

hal::WebContentProxy Proxy::Configuration() const {
    return core_->config;
}

std::shared_ptr<ProxyView> Proxy::AddView() {
    auto view = std::make_shared<ProxyView>();
    view->state = std::make_shared<ProxyView::State>();
    std::lock_guard lock(core_->mutex);
    core_->views.push_back(view->state);
    return view;
}

void Proxy::Stop() {
    auto& core = *core_;
    if (core.stopped.exchange(true)) return;
    core.accept_thread->Join();
    for (auto& worker : core.workers)
        worker.thread->Join();
    core.workers.clear();
    core.listener.reset();
    std::lock_guard lock(core.mutex);
    for (auto& weak : core.views)
        if (auto view = weak.lock()) view->closed = true;
}
}  // namespace ogplay::runtime::webview
