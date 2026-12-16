#include "ogplay/runtime/webview/proxy.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/hal/host_network.h"
#include "ogplay/hal/host_tls.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/thread.h"
#include "ogplay/base/logger.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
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

// An idle keep-alive connection is closed after this, or earlier when the
// connection limit is reached and a new client is waiting in the backlog.
constexpr auto kIdleKeepAlive = std::chrono::seconds(60);

std::unique_ptr<hal::HostWaiter> NewWaiter() {
    int error{};
    auto waiter = hal::CreateHostWaiter(&error);
    if (!waiter) throw std::runtime_error("WebView proxy waiter setup failed");
    return waiter;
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
    // Waiters of connections that served this view; replies and Cancel wake them.
    std::vector<std::weak_ptr<hal::HostWaiter>> waiters;

    void Attach(const std::shared_ptr<hal::HostWaiter>& waiter) {
        std::lock_guard lock(mutex);
        for (auto it = waiters.begin(); it != waiters.end();) {
            const auto live = it->lock();
            if (live == waiter) return;
            it = live ? it + 1 : waiters.erase(it);
        }
        waiters.push_back(waiter);
    }

    void WakeLocked() {
        for (const auto& weak : waiters)
            if (const auto waiter = weak.lock()) waiter->Wake();
    }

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
    state->WakeLocked();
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
    if (it != state->waiting.end()) {
        it->second = State::Response{std::move(mime), std::move(encoding), std::move(data), false, streamed, {}};
        state->WakeLocked();
    }
}

void ProxyView::Reply(std::string id, bool proceed) {
    std::lock_guard lock(state->mutex);
    auto it = state->waiting.find(id);
    if (it != state->waiting.end()) {
        if (!proceed) state->ssl_cancelled = true;
        it->second = State::Response{{}, {}, {}, proceed, false, {}};
        state->WakeLocked();
    }
}

struct Proxy::Core : std::enable_shared_from_this<Proxy::Core> {
    hal::WebContentProxy::Hooks hooks;
    std::atomic<std::uint64_t> authenticated_loads{};
    bool refreshing{};
    std::uint64_t next_refresh_ns{};

    void MissingCredentials(const std::string& first, const std::string& upgrade) {
        if (!authenticated_loads || (!first.starts_with("CONNECT ") && Lower(upgrade) != "websocket")) return;
        decltype(hooks.reauthenticate) notify;
        {
            std::lock_guard lock(mutex);
            auto now = hal::Clock::SteadyTimestampNs();
            if (!hooks.reauthenticate || refreshing || now < next_refresh_ns) return;
            refreshing = true;
            next_refresh_ns = now + 250'000'000;
            notify = hooks.reauthenticate;
        }
        notify([weak = weak_from_this()] {
            if (auto core = weak.lock()) {
                std::lock_guard lock(core->mutex);
                core->refreshing = false;
            }
        });
    }

    net::GuestNetworkStack& network;
    std::size_t max_connections;
    std::unique_ptr<hal::HostLoopbackListener> listener;
    hal::HostTlsIdentity identity;
    hal::WebContentProxy config;
    std::atomic<bool> stopped{};
    std::atomic<std::uint64_t> sequence{};
    std::atomic<std::uint64_t> wakeups{};
    std::mutex mutex;
    std::vector<std::weak_ptr<ProxyView::State>> views;
    std::shared_ptr<hal::HostWaiter> accept_waiter;
    std::unique_ptr<hal::HostThread> accept_thread;

    // One accepted client connection served by its own thread.
    struct Connection {
        std::shared_ptr<hal::HostWaiter> waiter{NewWaiter()};
        // Set by the worker while it waits for the next keep-alive request.
        std::atomic<bool> idle{};
        // Set by the accept thread: close at (or while in) the idle point.
        std::atomic<bool> reclaim{};
        std::atomic<bool> done{};
        std::atomic<std::int64_t> idle_since{};
        // Worker thread only: unread client bytes were seen by a peek, or the
        // client hung up while such bytes were still unread.
        bool client_pending{};
        bool client_hangup{};
        std::unique_ptr<hal::HostThread> thread;
    };

    std::mutex connections_mutex;
    std::vector<std::shared_ptr<Connection>> connections;

    Core(net::GuestNetworkStack& net, std::size_t limit) : network(net), max_connections(limit) {}

    bool Wait(hal::HostWaiter& waiter, std::span<hal::HostWaitItem> items,
              std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
        const auto woken = waiter.Wait(items, timeout);
        ++wakeups;
        return woken;
    }

    void Log(std::string_view message, std::vector<base::LogField> fields = {}) {
        if (auto logger = network.Config().logger)
            logger->Write(base::LogLevel::info, "runtime.webview.proxy", message, {}, std::move(fields));
    }

    bool RejectDestination(std::string_view host, std::uint64_t port) {
        // Android reserves the whole listener address: the framework auth
        // callback discards the port and whether a challenge was proxy/origin.
        // Other platforms keep their existing address, reserving its port only.
        if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
        const auto address = net::ParseNumericAddress(host);
        const auto listener_address = net::ParseNumericAddress(config.host);
        bool same = host == config.host;
        if (address && listener_address) {
            same = address->family == listener_address->family && address->address == listener_address->address;
            if (address->family == net::kAfInet6 && listener_address->family == net::kAfInet) {
                const std::array<std::uint8_t, 12> mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
                same = std::equal(mapped.begin(), mapped.end(), address->address.begin()) &&
                       std::equal(listener_address->address.begin(), listener_address->address.begin() + 4,
                                  address->address.begin() + 12);
            }
        }
#if !defined(__ANDROID__)
        same = same && port == config.port;
#else
        (void)port;
#endif
        if (same) Log("self destination rejected");
        return same;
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
using Connection = Proxy::Core::Connection;

// Nonblocking transport. Each direction has one bounded TLS record buffer;
// slow peers stop reads upstream instead of growing a response in memory.
// Every wait is a readiness wait on the client and upstream sockets plus the
// connection's waiter, which replies, View close and Stop wake.
class Stream {
public:
    Proxy::Core& core;
    Connection& connection;
    hal::HostSocket& client;
    std::unique_ptr<net::ServiceStream> service;
    std::shared_ptr<ProxyView::State> owner;
    std::unique_ptr<hal::HostTlsSession> tls;
    bool upstream{};

    Stream(Proxy::Core& core, Connection& connection, hal::HostSocket& socket, bool up = false)
        : core(core), connection(connection), client(socket), upstream(up) {}

    ~Stream() { Close(); }

    void Close() {
        tls.reset();
        service.reset();
    }

    bool Cancelled() {
        if (core.stopped || (owner && owner->closed) || connection.client_hangup) return true;
        if (connection.client_pending) return false;
        std::array<std::byte, 1> peek{};
        const auto count = client.Receive(peek, true);
        if (count > 0) connection.client_pending = true;
        return count == 0 || (count < 0 && count != -11 && count != -4);
    }

    void Check() {
        if (Cancelled()) throw Failure{};
    }

    // Waits for this stream's direction, a client close or a wake. Pending
    // client bytes are not watched (they stay readable) until they are read.
    void Await(bool read, bool write) {
        std::array<hal::HostWaitItem, 2> items{};
        std::size_t count{};
        if (upstream) {
            if (auto* socket = service ? service->ReadinessSocket() : nullptr)
                items[count++] = {socket, nullptr, read, write, {}};
            if (!connection.client_pending) items[count++] = {&client, nullptr, true, false, {}};
        } else {
            items[count++] = {&client, nullptr, read || !connection.client_pending, write, {}};
        }
        core.Wait(*connection.waiter, std::span(items).first(count));
        for (const auto& item : std::span(items).first(count))
            if (item.socket == &client && (item.ready.hangup || item.ready.error) && connection.client_pending)
                connection.client_hangup = true;
    }

    std::int64_t RawRead(std::span<std::byte> data) {
        if (upstream) return service ? service->Receive(data) : -9;
        const auto n = client.Receive(data, false);
        if (n > 0) connection.client_pending = false;
        return n;
    }

    std::int64_t RawWrite(std::span<const std::byte> data) {
        return upstream ? (service ? service->Send(data) : -9) : client.Send(data);
    }

    void WireWrite(std::span<const std::byte> data) {
        while (!data.empty()) {
            Check();
            const auto n = RawWrite(data);
            if (n > 0)
                data = data.subspan(static_cast<std::size_t>(n));
            else if (n == -11 || n == -4)
                Await(false, true);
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
                    Await(true, false);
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
                Await(true, false);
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
                Await(true, false);
            else
                throw Failure{};
        }
    }

    // Keep-alive idle point: no request bytes are buffered. Ends on the next
    // request byte; throws on timeout, reclaim, close or Stop.
    void AwaitNextRequest() {
        connection.idle_since = std::chrono::steady_clock::now().time_since_epoch().count();
        connection.idle = true;
        core.accept_waiter->Wake();
        const auto deadline = std::chrono::steady_clock::now() + kIdleKeepAlive;
        for (;;) {
            // A reclaimed connection stays marked idle until it is done, so the
            // accept thread does not reclaim a second one for the same client.
            if (connection.reclaim) throw Failure{"idle keep-alive connection reclaimed"};
            Check();
            if (connection.client_pending) break;
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) throw Failure{"idle keep-alive connection timed out"};
            std::array<hal::HostWaitItem, 1> items{{{&client, nullptr, true, false, {}}}};
            core.Wait(*connection.waiter, items, left);
        }
        connection.idle = false;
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
    std::map<std::string, unsigned> counts;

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
            ++counts[key];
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

struct HttpAuthority {
    std::string host;
    std::uint16_t port{80};
    bool operator==(const HttpAuthority&) const = default;
};

HttpAuthority ForwardAuthority(std::string_view text) {
    if (text.empty() || text.find_first_of("@%/\\?# \t\r\n") != text.npos)
        throw Failure{"invalid absolute-form authority"};
    HttpAuthority result;
    std::size_t split = text.find(':');
    if (text.front() == '[') {
        const auto end = text.find(']');
        if (end == text.npos) throw Failure{};
        const auto address = net::ParseNumericAddress(text.substr(1, end - 1));
        if (!address || address->family != net::kAfInet6) throw Failure{};
        result.host = net::FormatNumericAddress(*address);
        split = end + 1;
        if (split == text.size()) return result;
        if (text[split] != ':') throw Failure{};
    } else {
        result.host = Lower(std::string(text.substr(0, split)));
        if (result.host.empty() ||
            result.host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != result.host.npos)
            throw Failure{"invalid absolute-form host"};
        if (split == text.npos) return result;
    }
    const auto port = Length(text.substr(split + 1));
    if (!port || port > 65535) throw Failure{"invalid absolute-form port"};
    result.port = static_cast<std::uint16_t>(port);
    return result;
}

// Only the forward-proxy entry uses this normalization. CONNECT's request and
// TLS handling below stay unchanged. Preserve ordinary repeated header fields.
HttpAuthority ForwardRequest(Header& header) {
    const auto space = header.first.find(' '), last = header.first.rfind(' ');
    if (space == header.first.npos || space == last || !header.first.ends_with(" HTTP/1.1")) throw Failure{};
    auto target = std::string_view(header.first).substr(space + 1, last - space - 1);
    const bool ws =
        target.starts_with("ws://") && header.counts["upgrade"] == 1 && Lower(header.Get("upgrade")) == "websocket";
    const std::size_t prefix = ws ? 5 : 7;
    if ((!ws && !target.starts_with("http://")) || target.find_first_of("# \t\r\n") != target.npos) throw Failure{};
    const auto end = target.find_first_of("/?", prefix);
    const auto authority = ForwardAuthority(target.substr(prefix, end == target.npos ? end : end - prefix));
    if (header.counts["host"] != 1 || header.counts["proxy-authorization"] != 1 ||
        ForwardAuthority(header.Get("host")) != authority)
        throw Failure{"absolute-form Host conflict"};
    std::string path = end == target.npos ? "/" : std::string(target.substr(end));
    if (path.front() == '?') path.insert(0, "/");
    header.first = header.first.substr(0, space + 1) + path + " HTTP/1.1";
    std::string clean = header.first + "\r\n";
    std::set<std::string> hop{"connection", "keep-alive", "te"};
    auto connection = Lower(header.Get("connection"));
    for (std::size_t start = 0; start < connection.size();) {
        const auto end = connection.find(',', start);
        auto token = connection.substr(start, end == connection.npos ? end : end - start);
        const auto first = token.find_first_not_of(" \t"), last = token.find_last_not_of(" \t");
        token = first == token.npos ? "" : token.substr(first, last - first + 1);
        if (token == "host" || token == "content-length" || token == "transfer-encoding") throw Failure{};
        if (token != "upgrade") hop.insert(token);
        if (end == connection.npos) break;
        start = end + 1;
    }
    for (auto pos = header.wire.find("\r\n") + 2; pos + 2 < header.wire.size();) {
        const auto next = header.wire.find("\r\n", pos);
        const auto colon = header.wire.find(':', pos);
        const auto key = Lower(header.wire.substr(pos, colon - pos));
        if (!key.starts_with("proxy-") && !hop.contains(key)) clean.append(header.wire, pos, next + 2 - pos);
        pos = next + 2;
    }
    if (!header.Get("upgrade").empty()) clean += "Connection: Upgrade\r\n";
    header.wire = clean + "\r\n";
    return authority;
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
        // The reply wakes the waiter attached at routing.
        stream.Await(false, false);
    }
}

void Connect(Stream& stream, const std::string& host, std::uint16_t port) {
    if (stream.core.network.Mode() != net::NetworkMode::online) throw Failure{};
    auto addresses = stream.core.network.Resolve(host, [&] { return stream.Cancelled(); });
    stream.Check();
    const std::weak_ptr<hal::HostWaiter> waiter = stream.connection.waiter;
    for (auto address : addresses.addresses) {
        address.port = port;
        int error{};
        stream.service = stream.core.network.OpenServiceStream(
            address,
            [waiter] {
                if (const auto live = waiter.lock()) live->Wake();
            },
            &error);
        if (!stream.service) continue;
        auto result = stream.service->FinishConnect();
        while (result == -115) {
            stream.Check();
            stream.Await(false, true);
            result = stream.service->FinishConnect();
        }
        if (!result) {
            if (auto logger = stream.core.network.Config().logger)
                logger->Write(base::LogLevel::info, "runtime.net", "WebView proxy egress connect", {},
                              {{"host", host},
                               {"address", net::FormatNumericAddress(address)},
                               {"port", static_cast<std::uint64_t>(port)},
                               {"result", std::int64_t{0}}},
                              {.mode = base::RateLimitMode::none});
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
        if (progress) continue;
        std::array<hal::HostWaitItem, 2> items{};
        std::size_t count{};
        items[count++] = {&down.stream.client, nullptr, true, false, {}};
        if (auto* socket = up.stream.service ? up.stream.service->ReadinessSocket() : nullptr)
            items[count++] = {socket, nullptr, true, false, {}};
        down.stream.core.Wait(*down.stream.connection.waiter, std::span(items).first(count));
    }
}

void Serve(Proxy::Core& core, Connection& connection, hal::HostSocket& socket) {
    Stream down(core, connection, socket);
    Reader request{down, {}};
    Header connect(request.Until("\r\n\r\n"));
    const auto expected = "Basic " + Base64(Data(core.config.username + ":" + core.config.password));
    if (connect.Get("proxy-authorization") != expected) {
        core.MissingCredentials(connect.first, connect.Get("upgrade"));
        down.Write("HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"" +
                   core.config.realm + "\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    const bool forward = !connect.first.starts_with("CONNECT ");
    if (forward) request.buffer.insert(0, connect.wire);
    if (!forward && !connect.first.ends_with(" HTTP/1.1")) throw Failure{};
    std::string authority, host;
    std::uint64_t number{};
    bool secure{};
    if (!forward) {
        authority = connect.first.substr(8, connect.first.size() - 17);
        const auto colon = authority.rfind(':');
        if (colon == authority.npos) throw Failure{};
        host = authority.substr(0, colon);
        number = Length(std::string_view(authority).substr(colon + 1));
        if (!number || number > 65535 || host.empty()) throw Failure{};
        if (core.RejectDestination(host, number)) {
            down.Write("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        core.Log("authenticated tunnel", {{"host", host}, {"port", number}});
        if (core.network.Mode() != net::NetworkMode::online) throw Failure{};
        decltype(core.hooks.prepare) prepare;
        {
            std::lock_guard lock(core.mutex);
            prepare = core.hooks.prepare;
        }
        if (prepare) {
            if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
            auto result = std::make_shared<std::atomic<int>>(0);
            prepare(host, [result, weak = std::weak_ptr(connection.waiter)](bool ok) {
                *result = ok ? 1 : -1;
                if (auto waiter = weak.lock()) waiter->Wake();
            });
            const auto deadline = hal::Clock::SteadyTimestampNs() + 3'000'000'000ULL;
            while (!*result) {
                down.Check();
                if (connection.client_pending) throw Failure{};
                const auto now = hal::Clock::SteadyTimestampNs();
                if (now >= deadline) throw Failure{"tunnel preparation timeout"};
                const auto left =
                    std::chrono::ceil<std::chrono::milliseconds>(std::chrono::nanoseconds(deadline - now));
                std::array<hal::HostWaitItem, 1> items{{{&socket, nullptr, true, false, {}}}};
                core.Wait(*connection.waiter, items, left);
            }
            down.Check();
            if (*result != 1) throw Failure{"tunnel preparation failed"};
        }
        down.Write("HTTP/1.1 200 Connection Established\r\n\r\n");
        while (request.buffer.empty())
            request.Fill();
        secure = static_cast<unsigned char>(request.buffer[0]) == 22;
        if (secure) {
            std::string error;
            down.tls = hal::CreateHostTlsServerSession(core.identity, &error);
            if (!down.tls) throw Failure{};
            down.tls->PushWire(Data(request.buffer));
            request.buffer.clear();
            down.Handshake();
        }
    }
    Stream up(core, connection, socket, true);
    Reader response{up, {}};
    std::vector<Bytes> chain;
    bool trust_error{}, first = true;
    while (!core.stopped) {
        if (!first && request.buffer.empty()) down.AwaitNextRequest();
        first = false;
        Header header(request.Until("\r\n\r\n"));
        if (forward) {
            // Credentials, policy, authority and View ownership are per request,
            // including requests on an already authenticated keep-alive socket.
            if (header.Get("proxy-authorization") != expected) {
                core.MissingCredentials(header.first, header.Get("upgrade"));
                down.Write("HTTP/1.1 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic realm=\"" +
                           core.config.realm + "\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            const bool warm = header.first == "GET http://ogplay-webview.invalid/ HTTP/1.1";
            const auto target = ForwardRequest(header);
            if (warm) {
                ++core.authenticated_loads;
                down.Write(
                    "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nContent-Type: text/html\r\nContent-Length: 13\r\nConnection: close\r\n\r\n<html></html>");
                return;
            }
            host = target.host;
            number = target.port;
            if (core.RejectDestination(host, number)) {
                down.Write("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            if (core.network.Mode() != net::NetworkMode::online) throw Failure{};
            // Each forward request may name a different origin. Do not reuse
            // the preceding origin's stream, buffered response or TLS state.
            up.Close();
            response.buffer.clear();
        }
        auto space = header.first.find(' '), last = header.first.rfind(' ');
        if (space == header.first.npos || space == last) throw Failure{};
        auto method = header.first.substr(0, space), path = header.first.substr(space + 1, last - space - 1);
        if (!path.starts_with('/')) throw Failure{};
        const bool websocket = Lower(header.Get("upgrade")) == "websocket";
        auto url = std::string(websocket ? (secure ? "wss://" : "ws://") : (secure ? "https://" : "http://")) +
                   header.Get("host") + path;
        down.owner = core.Route(url, header.Get("referer"), header.Get("origin"));
        down.owner->Attach(connection.waiter);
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
        if (!up.service) {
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

namespace {
void Accept(const std::shared_ptr<Proxy::Core>& owner) {
    auto& core = *owner;
    const auto reap = [&] {
        std::lock_guard lock(core.connections_mutex);
        for (auto it = core.connections.begin(); it != core.connections.end();) {
            if ((*it)->done) {
                (*it)->thread->Join();
                it = core.connections.erase(it);
            } else
                ++it;
        }
        return core.connections.size();
    };
    while (!core.stopped) {
        if (reap() >= core.max_connections) {
            // Backpressure: new clients stay in the listen backlog. When one is
            // waiting, the longest idle keep-alive connection gives up its slot.
            std::shared_ptr<Connection> candidate;
            bool outstanding{};
            {
                std::lock_guard lock(core.connections_mutex);
                for (const auto& connection : core.connections) {
                    if (connection->done || !connection->idle) continue;
                    if (connection->reclaim)
                        outstanding = true;
                    else if (!candidate || connection->idle_since < candidate->idle_since)
                        candidate = connection;
                }
            }
            if (outstanding || !candidate) {
                core.Wait(*core.accept_waiter, {});
                continue;
            }
            std::array<hal::HostWaitItem, 1> items{{{nullptr, core.listener.get(), true, false, {}}}};
            core.Wait(*core.accept_waiter, items);
            if (items[0].ready.readable && candidate->idle && !candidate->done) {
                candidate->reclaim = true;
                candidate->waiter->Wake();
            }
            continue;
        }
        std::array<hal::HostWaitItem, 1> items{{{nullptr, core.listener.get(), true, false, {}}}};
        core.Wait(*core.accept_waiter, items);
        if (core.stopped || !items[0].ready.readable) continue;
        int error{};
        auto socket = core.listener->Accept(&error);
        if (!socket) {
            if (error != -11 && error != -4 && error != -13) {
                // Resource exhaustion keeps the backlog readable; back off once.
                core.Log("accept failed", {{"errno", static_cast<std::int64_t>(-error)}});
                core.Wait(*core.accept_waiter, {}, std::chrono::milliseconds(100));
            }
            continue;
        }
        auto connection = std::make_shared<Connection>();
        auto client = std::shared_ptr<hal::HostSocket>(std::move(socket));
        std::lock_guard lock(core.connections_mutex);
        connection->thread = hal::StartHostThread([owner, connection, client] {
            try {
                Serve(*owner, *connection, *client);
            } catch (const Failure& failure) {
                if (!owner->stopped) owner->Log("connection ended", {{"reason", std::string(failure.reason)}});
            } catch (const std::exception& error) {
                if (!owner->stopped) owner->Log("connection failed", {{"reason", std::string(error.what())}});
            } catch (...) {
                if (!owner->stopped) owner->Log("connection ended before completion");
            }
            connection->done = true;
            owner->accept_waiter->Wake();
        });
        core.connections.push_back(std::move(connection));
    }
}
}  // namespace

Proxy::Proxy(net::GuestNetworkStack& network, std::size_t max_connections)
    : core_(std::make_shared<Core>(network, std::max<std::size_t>(max_connections, 1))) {
    auto& core = *core_;
    int error{};
    std::array<std::uint8_t, 4> address{127, 0, 0, 1};
#if defined(__ANDROID__)
    hal::FillSecureRandom(std::as_writable_bytes(std::span(address).subspan(1)));
    // Avoid 127.0.0.0/24, including Android's conventional localhost address.
    address[1] = static_cast<std::uint8_t>(1 + address[1] % 254);
    address[3] = static_cast<std::uint8_t>(1 + address[3] % 254);
#endif
    core.listener = hal::CreateHostLoopbackListener(&error, address);
    std::string tls_error;
    core.identity = hal::CreateHostTlsIdentity("ogplay-webview.invalid", &tls_error);
    if (!core.listener || core.identity.certificate.empty()) throw std::runtime_error("WebView proxy setup failed");
    core.accept_waiter = NewWaiter();
    core.config.port = core.listener->Port();
    core.config.username = Random();
    core.config.password = Random();
    core.config.certificate = core.identity.certificate;
    core.config.host = std::to_string(address[0]) + "." + std::to_string(address[1]) + "." +
                       std::to_string(address[2]) + "." + std::to_string(address[3]);
    core.config.realm = Random();
    core.accept_thread = hal::StartHostThread([owner = core_] { Accept(owner); });
}

Proxy::~Proxy() {
    Stop();
}

std::uint64_t Proxy::WakeupCount() const {
    return core_->wakeups;
}

hal::WebContentProxy Proxy::Configuration() const {
    auto config = core_->config;
    config.install = [weak = std::weak_ptr(core_)](hal::WebContentProxy::Hooks hooks) {
        if (auto core = weak.lock()) {
            std::lock_guard lock(core->mutex);
            core->hooks = std::move(hooks);
        }
    };
    config.authenticatedLoads = [weak = std::weak_ptr(core_)]() -> std::uint64_t {
        if (auto core = weak.lock()) return core->authenticated_loads.load();
        return 0;
    };
    return config;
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
    core.accept_waiter->Wake();
    core.accept_thread->Join();
    std::vector<std::shared_ptr<Connection>> connections;
    {
        std::lock_guard lock(core.connections_mutex);
        connections.swap(core.connections);
    }
    for (const auto& connection : connections)
        connection->waiter->Wake();
    for (const auto& connection : connections)
        connection->thread->Join();
    core.listener.reset();
    std::lock_guard lock(core.mutex);
    for (auto& weak : core.views)
        if (auto view = weak.lock()) {
            view->closed = true;
            std::lock_guard guard(view->mutex);
            view->WakeLocked();
        }
}
}  // namespace ogplay::runtime::webview
