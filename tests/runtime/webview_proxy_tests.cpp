#include <doctest/doctest.h>
#include "host_network_fixture.h"
#include "ogplay/runtime/webview/proxy.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/hal/host_tls.h"
#include <chrono>
#include <future>
#include <thread>

namespace {
namespace web = ogplay::runtime::webview;
namespace net = ogplay::runtime::net;
using namespace std::chrono_literals;

std::span<const std::byte> Data(std::string_view text) {
    return std::as_bytes(std::span(text.data(), text.size()));
}

std::string Base64(std::string_view text) {
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    for (std::size_t i = 0; i < text.size(); i += 3) {
        auto n = static_cast<unsigned char>(text[i]) << 16;
        if (i + 1 < text.size()) n |= static_cast<unsigned char>(text[i + 1]) << 8;
        if (i + 2 < text.size()) n |= static_cast<unsigned char>(text[i + 2]);
        result += a[n >> 18];
        result += a[(n >> 12) & 63];
        result += i + 1 < text.size() ? a[(n >> 6) & 63] : '=';
        result += i + 2 < text.size() ? a[n & 63] : '=';
    }
    return result;
}

template <class Predicate>
bool Until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

struct Client {
    std::unique_ptr<ogplay::hal::HostNetwork> host = ogplay::hal::CreateSystemHostNetwork();
    std::unique_ptr<ogplay::hal::HostSocket> socket;

    explicit Client(const ogplay::hal::WebContentProxy& config) : Client(config.port, config.host) {}

    explicit Client(std::uint16_t port, std::string_view hostname = "127.0.0.1") {
        int error{};
        socket = host->Open(ogplay::hal::HostAddressFamily::inet, ogplay::hal::HostSocketType::stream, &error);
        REQUIRE(socket);
        ogplay::hal::HostSocketAddress address;
        const auto numeric = net::ParseNumericAddress(hostname);
        REQUIRE(numeric);
        address.address = numeric->address;
        address.port = port;
        const auto result = socket->Connect(address);
        REQUIRE((result == 0 || result == -115));
        REQUIRE(Until([&] { return socket->Wait(false, true, 0ms).writable; }));
        REQUIRE(socket->TakeError() == 0);
    }

    void Send(std::string_view text) {
        auto data = Data(text);
        REQUIRE(Until([&] {
            auto n = socket->Send(data);
            if (n > 0) data = data.subspan(static_cast<std::size_t>(n));
            return data.empty();
        }));
    }

    std::string Read() {
        std::array<std::byte, 16384> bytes{};
        std::int64_t n = -11;
        REQUIRE(Until([&] {
            n = socket->Receive(bytes, false);
            return n != -11;
        }));
        REQUIRE(n >= 0);
        return {reinterpret_cast<const char*>(bytes.data()), static_cast<std::size_t>(n)};
    }

    void Tunnel(const ogplay::hal::WebContentProxy& config, std::uint16_t port) {
        Send("CONNECT proxy.test:" + std::to_string(port) + " HTTP/1.1\r\nProxy-Authorization: Basic " +
             Base64(config.username + ":" + config.password) + "\r\n\r\n");
        CHECK(Read().find("200 Connection Established") != std::string::npos);
    }
};
}  // namespace

TEST_CASE("WebView proxy deterministic per-view request ownership") {
    const std::array<std::string, 3> urls{"https://a.test/page", "https://b.test/", "https://a.test/page"};
    bool ambiguous{};
    CHECK(web::SelectView(urls, "https://b.test/", "", "", &ambiguous) == 1);
    CHECK_FALSE(ambiguous);
    CHECK(web::SelectView(urls, "https://cdn.test/x", "https://b.test/", "", &ambiguous) == 1);
    CHECK_FALSE(ambiguous);
    CHECK(web::SelectView(urls, "https://cdn.test/x", "", "https://a.test", &ambiguous) == 0);
    CHECK(ambiguous);
    CHECK(web::SelectView(urls, "https://unknown.test/", "", "", &ambiguous) == 0);
    CHECK(ambiguous);
    CHECK(web::SelectView(urls, "https://a.test/page", "", "", &ambiguous) == 0);
    CHECK(ambiguous);
    const std::array<std::string, 2> normal{"https://A.test:443/page", "https://other.test/"};
    CHECK(web::SelectView(normal, "https://A.test/page", "", "", &ambiguous) == 0);
    CHECK_FALSE(ambiguous);
    CHECK(web::SelectView(normal, "https://cdn.test/", "", "https://a.test", &ambiguous) == 0);
    CHECK_FALSE(ambiguous);
}

TEST_CASE("WebView proxy authenticates before egress and cancels callbacks on view close") {
    using Server = ogplay::test::host_network::HostTcpServer;
    Server server([](std::intptr_t s) { Server::ReceiveSome(s); });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    auto config = proxy.Configuration();
    {
        Client client(config);
        client.Send("CONNECT proxy.test:80 HTTP/1.1\r\n\r\n");
        CHECK(client.Read().find("407") != std::string::npos);
    }
    CHECK(server.Accepted() == 0);
    CHECK(host.Resolutions() == 0);
    Client pending(config);
    pending.Tunnel(config, server.Port());
    pending.Send("GET /pending HTTP/1.1\r\nHost: proxy.test\r\n\r\n");
    std::optional<ogplay::hal::WebContentEvent> event;
    REQUIRE(Until([&] {
        event = view->Poll();
        return event.has_value();
    }));
    CHECK(event->type == "resource");
    view->Cancel();
    CHECK(pending.Read().empty());
    CHECK(server.Accepted() == 0);
    CHECK(host.Resolutions() == 0);
    proxy.Stop();
}

TEST_CASE("WebView proxy rejects its authenticated listener destination before callbacks or egress") {
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    web::Proxy other(stack);
    const auto config = proxy.Configuration();
    CHECK_FALSE(config.realm.empty());
    CHECK(config.realm != other.Configuration().realm);
    auto view = proxy.AddView();
    const auto destination = config.host + ":" + std::to_string(config.port);
    for (const auto& wire : {"CONNECT " + destination + " HTTP/1.1\r\n",
                             "GET http://" + destination + "/ HTTP/1.1\r\nHost: " + destination + "\r\n",
                             "GET http://" + destination + "/ws HTTP/1.1\r\nHost: " + destination +
                                 "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"}) {
        Client unauthenticated(config);
        unauthenticated.Send(wire + "\r\n");
        const auto challenge = unauthenticated.Read();
        CHECK(challenge.find("407 Proxy Authentication Required") != std::string::npos);
        CHECK(challenge.find("realm=\"" + config.realm + "\"") != std::string::npos);
        Client authenticated(config);
        authenticated.Send(wire + "Proxy-Authorization: Basic " + Base64(config.username + ":" + config.password) +
                           "\r\n\r\n");
        CHECK(authenticated.Read().find("403 Forbidden") != std::string::npos);
        CHECK_FALSE(view->Poll());
        CHECK(host.Resolutions() == 0);
    }
    int error{};
    CHECK_FALSE(ogplay::hal::CreateHostLoopbackListener(&error, {0, 0, 0, 0}));
    CHECK(error == -22);
}

TEST_CASE("WebView proxy streams chunked keepalive responses and upgrades WebSocket") {
    using Server = ogplay::test::host_network::HostTcpServer;
    Server server([](std::intptr_t socket) {
        auto first = Server::ReceiveSome(socket);
        Server::SendAll(
            socket,
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nSet-Cookie: same=value\r\n\r\n4\r\ndata\r\n0\r\n\r\n");
        auto next = Server::ReceiveSome(socket);
        Server::SendAll(socket,
                        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n");
        auto frame = Server::ReceiveSome(socket);
        Server::SendAll(socket, frame);
    });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    const auto config = proxy.Configuration();
    Client client(config);
    client.Tunnel(config, server.Port());
    for (const auto path : {"/chunk", "/ws"}) {
        client.Send(std::string("GET ") + path + " HTTP/1.1\r\nHost: proxy.test\r\n\r\n");
        std::optional<ogplay::hal::WebContentEvent> event;
        REQUIRE(Until([&] {
            event = view->Poll();
            return event.has_value();
        }));
        CHECK(event->type == "resource");
        view->Resource(event->id, "text/plain", "UTF-8", {});
        std::string response = client.Read();
        if (std::string_view(path) == "/chunk") {
            while (response.find("0\r\n\r\n") == response.npos)
                response += client.Read();
            CHECK(response.find("Set-Cookie: same=value") != response.npos);
            CHECK(response.find("4\r\ndata") != response.npos);
        } else {
            CHECK(response.find("101 Switching Protocols") != response.npos);
            client.Send("websocket-frame");
            CHECK(client.Read() == "websocket-frame");
        }
    }
    CHECK(server.Accepted() == 1);
    CHECK(host.Resolutions() == 1);
    proxy.Stop();
    CHECK(client.Read().empty());
}

TEST_CASE("WebView proxy offline refuses authenticated tunnels") {
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    auto config = proxy.Configuration();
    Client client(config);
    client.Send("CONNECT proxy.test:80 HTTP/1.1\r\nProxy-Authorization: Basic " +
                Base64(config.username + ":" + config.password) + "\r\n\r\n");
    CHECK(client.Read().empty());
    proxy.Stop();
}

TEST_CASE("WebView proxy absolute-form authenticates and rejects ambiguous authorities before egress") {
    ogplay::test::host_network::RedirectHostNetwork host({"a.test", "b.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    const auto config = proxy.Configuration();
    const auto auth = "Proxy-Authorization: Basic " + Base64(config.username + ":" + config.password) + "\r\n";
    {
        Client client(config);
        client.Send("GET http://a.test/path HTTP/1.1\r\nHost: a.test\r\n\r\n");
        CHECK(client.Read().find("407") != std::string::npos);
    }
    for (const auto target : {"http://user@a.test/path", "http://a.test:0/path", "http://a.test:65536/path",
                              "http://a.test:bad/path", "http://a.test:/path", "http://b.test/path",
                              "http://a.test/path#fragment", "http://[bad]/path", "https://a.test/path"}) {
        CAPTURE(target);
        Client client(config);
        client.Send(std::string("GET ") + target + " HTTP/1.1\r\nHost: a.test\r\n" + auth + "\r\n");
        CHECK(client.Read().empty());
    }
    for (const auto fields : {"Host: a.test\r\nHost: b.test\r\n", "Host: a.test\r\nConnection: Host\r\n"}) {
        Client client(config);
        client.Send(std::string("GET http://a.test/path HTTP/1.1\r\n") + fields + auth + "\r\n");
        CHECK(client.Read().empty());
    }
    CHECK_FALSE(view->Poll());
    CHECK(host.Resolutions() == 0);
    proxy.Stop();

    net::GuestNetworkStack offline(vfs, {.host = &host});
    web::Proxy denied(offline);
    auto denied_view = denied.AddView();
    const auto denied_config = denied.Configuration();
    Client client(denied_config);
    client.Send("GET http://a.test/path HTTP/1.1\r\nHost: a.test\r\nProxy-Authorization: Basic " +
                Base64(denied_config.username + ":" + denied_config.password) + "\r\n\r\n");
    CHECK(client.Read().empty());
    CHECK_FALSE(denied_view->Poll());
    CHECK(host.Resolutions() == 0);
}

TEST_CASE("WebView proxy absolute-form keepalive reroutes origins and strips proxy credentials") {
    using Server = ogplay::test::host_network::HostTcpServer;
    std::mutex mutex;
    std::vector<std::string> requests;
    Server server([&](std::intptr_t socket) {
        auto request = Server::ReceiveSome(socket);
        while (!request.empty() && request.find("\r\n\r\n") == request.npos)
            request += Server::ReceiveSome(socket);
        {
            std::lock_guard lock(mutex);
            requests.push_back(request);
        }
        Server::SendAll(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    });
    ogplay::test::host_network::RedirectHostNetwork host({"a.test", "b.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    auto a = proxy.AddView(), b = proxy.AddView();
    const auto config = proxy.Configuration();
    const auto port = std::to_string(server.Port());
    const auto auth = "Proxy-Authorization: Basic " + Base64(config.username + ":" + config.password) + "\r\n";
    const auto first = "http://a.test:" + port + "/first", second = "http://b.test:" + port + "/second?query=1";
    a->SetMainUrl(first);
    b->SetMainUrl(second);
    Client client(config);
    const auto send = [&](const std::string& url, const std::string& authority) {
        client.Send(
            "GET " + url + " HTTP/1.1\r\nHost: " + authority + "\r\n" + auth +
            "Proxy-Connection: keep-alive\r\nConnection: keep-alive, X-Proxy-Only\r\nX-Proxy-Only: secret\r\n\r\n");
    };
    const auto callback = [&](const std::shared_ptr<web::ProxyView>& view, const std::string& url, bool intercept) {
        std::optional<ogplay::hal::WebContentEvent> event;
        REQUIRE(Until([&] {
            event = view->Poll();
            return event.has_value();
        }));
        REQUIRE(event->type == "resource");
        CHECK(event->value == url);
        if (intercept) {
            const auto bytes = Data("intercepted");
            view->Resource(event->id, "text/plain", "UTF-8", std::vector<std::byte>(bytes.begin(), bytes.end()));
        } else
            view->Resource(event->id, "", "", {});
    };
    const auto response = [&] {
        std::string reply;
        REQUIRE(Until([&] {
            reply += client.Read();
            return reply.find("\r\n\r\nok") != reply.npos;
        }));
        return reply;
    };
    send(first, "a.test:" + port);
    callback(a, first, false);
    CHECK(response().find("200 OK") != std::string::npos);
    CHECK_FALSE(b->Poll());
    send(second, "b.test:" + port);
    callback(b, second, false);
    CHECK(response().find("200 OK") != std::string::npos);
    CHECK_FALSE(a->Poll());
    // The same socket's next request still needs credentials; no inherited auth.
    client.Send("GET " + first + " HTTP/1.1\r\nHost: a.test:" + port + "\r\n\r\n");
    CHECK(client.Read().find("407") != std::string::npos);
    {
        std::lock_guard lock(mutex);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0].starts_with("GET /first HTTP/1.1\r\n"));
        CHECK(requests[1].starts_with("GET /second?query=1 HTTP/1.1\r\n"));
        for (const auto& request : requests) {
            CHECK(request.find("Proxy-Authorization") == request.npos);
            CHECK(request.find("Proxy-Connection") == request.npos);
            CHECK(request.find("X-Proxy-Only") == request.npos);
        }
    }
    Client intercepted(config);
    intercepted.Send("GET " + second + " HTTP/1.1\r\nHost: b.test:" + port + "\r\n" + auth + "\r\n");
    callback(b, second, true);
    std::string reply;
    while (reply.find("intercepted") == reply.npos)
        reply += intercepted.Read();
    CHECK(server.Accepted() == 2);
    CHECK(host.Resolutions() == 2);
}

TEST_CASE("WebView proxy absolute-form Upgrade retains WebSocket streaming") {
    using Server = ogplay::test::host_network::HostTcpServer;
    std::string request;
    Server server([&](std::intptr_t socket) {
        request = Server::ReceiveSome(socket);
        Server::SendAll(socket,
                        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n");
        const auto frame = Server::ReceiveSome(socket);
        Server::SendAll(socket, frame);
    });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    const auto config = proxy.Configuration();
    const auto authority = "proxy.test:" + std::to_string(server.Port());
    view->SetMainUrl("http://" + authority + "/");
    Client client(config);
    std::string scheme = "http://";
    SUBCASE("WebKitGTK ws scheme") {
        scheme = "ws://";
    }
    SUBCASE("HTTP scheme") {}
    client.Send("GET " + scheme + authority + "/ws HTTP/1.1\r\nHost: " + authority +
                "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nProxy-Authorization: Basic " +
                Base64(config.username + ":" + config.password) + "\r\n\r\n");
    std::optional<ogplay::hal::WebContentEvent> event;
    REQUIRE(Until([&] {
        event = view->Poll();
        return event.has_value();
    }));
    CHECK(event->value == "ws://" + authority + "/ws");
    view->Resource(event->id, "", "", {});
    CHECK(client.Read().find("101 Switching Protocols") != std::string::npos);
    client.Send("websocket-frame");
    CHECK(client.Read() == "websocket-frame");
    CHECK(request.starts_with("GET /ws HTTP/1.1\r\n"));
    CHECK(request.find("Connection: Upgrade\r\n") != request.npos);
    CHECK(request.find("Proxy-Authorization") == request.npos);
}

TEST_CASE("WebView HAL TLS server identity handshakes using only memory BIOs") {
    using namespace ogplay::hal;
    std::string error;
    auto identity = CreateHostTlsIdentity("fixture.test", &error);
    REQUIRE_FALSE(identity.private_key.empty());
    CHECK(HostTlsCertificateMatchesName(identity.certificate, "fixture.test"));
    CHECK_FALSE(HostTlsCertificateMatchesName(identity.certificate, "other.test"));
    auto server = CreateHostTlsServerSession(identity, &error);
    auto client = CreateHostTlsSession("fixture.test", &error);
    REQUIRE(server);
    REQUIRE(client);
    bool a = false, b = false;
    for (int i = 0; i < 20 && (!a || !b); ++i) {
        auto x = client->Handshake();
        auto y = server->Handshake();
        REQUIRE(x >= 0);
        REQUIRE(y >= 0);
        a = x == kHostTlsOk;
        b = y == kHostTlsOk;
        server->PushWire(client->PullWire(65536));
        client->PushWire(server->PullWire(65536));
    }
    REQUIRE(a);
    REQUIRE(b);
    CHECK(client->PeerChain().front() == identity.certificate);
    REQUIRE(client->Write(Data("payload")) == 7);
    server->PushWire(client->PullWire(65536));
    std::array<std::byte, 16> data{};
    CHECK(server->Read(data) == 7);
    auto rejected = CreateHostTlsServerSession(identity, &error);
    REQUIRE(rejected);
    const std::array<std::byte, 6> unexpected_application_data{std::byte{0x17}, std::byte{0x03}, std::byte{0x03},
                                                               std::byte{0},    std::byte{1},    std::byte{0}};
    rejected->PushWire(unexpected_application_data);
    CHECK(rejected->Handshake() == kHostTlsFailed);
    auto alert = rejected->PullWire(65536);
    REQUIRE_FALSE(alert.empty());
    CHECK(alert.front() == std::byte{0x15});
}

TEST_CASE("WebView HAL cancellable resolver uses host localhost and honors cancellation") {
    auto host = ogplay::hal::CreateSystemHostNetwork();
    const auto begin = std::chrono::steady_clock::now();
    const auto local =
        host->ResolveCancellable("localhost", [&] { return std::chrono::steady_clock::now() - begin > 3s; });
    CHECK(local.found);
    CHECK_FALSE(local.addresses.empty());
    const auto cancelled = host->ResolveCancellable("localhost", [] { return true; });
    CHECK_FALSE(cancelled.found);
    CHECK(cancelled.addresses.empty());
}

TEST_CASE("WebView HAL host waiter wakes on readiness, cross-thread wake and timeout") {
    using namespace ogplay::hal;
    int error{};
    auto waiter = CreateHostWaiter(&error);
    REQUIRE(waiter);
    auto begin = std::chrono::steady_clock::now();
    CHECK_FALSE(waiter->Wait({}, 50ms));
    CHECK(std::chrono::steady_clock::now() - begin >= 40ms);
    // Wakes do not accumulate: two wakes are consumed by one wait.
    waiter->Wake();
    waiter->Wake();
    CHECK(waiter->Wait({}, 1s));
    CHECK_FALSE(waiter->Wait({}, 20ms));
    std::thread later([&] {
        std::this_thread::sleep_for(100ms);
        waiter->Wake();
    });
    begin = std::chrono::steady_clock::now();
    CHECK(waiter->Wait({}, std::nullopt));
    CHECK(std::chrono::steady_clock::now() - begin < 2s);
    later.join();
    auto listener = CreateHostLoopbackListener(&error);
    REQUIRE(listener);
    std::array<HostWaitItem, 1> items{{{nullptr, listener.get(), true, false, {}}}};
    CHECK_FALSE(waiter->Wait(items, 30ms));
    CHECK_FALSE(items[0].ready.readable);
    Client client(listener->Port());
    CHECK_FALSE(waiter->Wait(items, 2s));
    CHECK(items[0].ready.readable);
    auto accepted = listener->Accept(&error);
    REQUIRE(accepted);
    items[0] = {accepted.get(), nullptr, true, false, {}};
    CHECK_FALSE(waiter->Wait(items, 30ms));
    CHECK_FALSE(items[0].ready.readable);
    client.Send("x");
    CHECK_FALSE(waiter->Wait(items, 2s));
    CHECK(items[0].ready.readable);
}

TEST_CASE("WebView proxy upstream takes no guest descriptor and idles without periodic wakeups") {
    using Server = ogplay::test::host_network::HostTcpServer;
    std::atomic<bool> release{};
    Server server([&](std::intptr_t socket) {
        Server::ReceiveSome(socket);
        for (int i = 0; i < 500 && !release; ++i)
            std::this_thread::sleep_for(10ms);
        Server::SendAll(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
        Server::ReceiveSome(socket);
    });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    const auto probe = stack.Socket(net::kAfInet, net::kSockStream, 0);
    REQUIRE(probe >= 0);
    vfs.Close(probe);
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    const auto config = proxy.Configuration();
    Client client(config);
    client.Tunnel(config, server.Port());
    const auto next = [&] {
        std::optional<ogplay::hal::WebContentEvent> event;
        REQUIRE(Until([&] {
            event = view->Poll();
            return event.has_value();
        }));
        return *event;
    };
    client.Send("GET /slow HTTP/1.1\r\nHost: proxy.test\r\n\r\n");
    auto event = next();
    CHECK(event.type == "resource");
    view->Resource(event.id, "", "", {});
    REQUIRE(Until([&] { return server.Accepted() == 1; }));
    // The upstream connection is open but the guest table is untouched.
    const auto guest = stack.Socket(net::kAfInet, net::kSockStream, 0);
    CHECK(guest == probe);
    vfs.Close(guest);
    const auto idle = [&](auto duration) {
        std::this_thread::sleep_for(50ms);
        const auto before = proxy.WakeupCount();
        std::this_thread::sleep_for(duration);
        return proxy.WakeupCount() - before;
    };
    // Waiting for the upstream response, the old loop woke ~200 times per second.
    CHECK(idle(400ms) == 0);
    release = true;
    std::string response;
    while (response.find("\r\n\r\nok") == response.npos)
        response += client.Read();
    // Idle keep-alive connection and the accept thread.
    CHECK(idle(400ms) == 0);
    client.Send("GET /pending HTTP/1.1\r\nHost: proxy.test\r\n\r\n");
    event = next();
    CHECK(event.type == "resource");
    // A callback awaiting the guest reply.
    CHECK(idle(300ms) == 0);
    auto begin = std::chrono::steady_clock::now();
    view->Cancel();
    CHECK(client.Read().empty());
    CHECK(std::chrono::steady_clock::now() - begin < 500ms);

    auto second = proxy.AddView();
    Client other(config);
    other.Tunnel(config, server.Port());
    other.Send("GET /stop HTTP/1.1\r\nHost: proxy.test\r\n\r\n");
    REQUIRE(Until([&] { return second->Poll().has_value(); }));
    begin = std::chrono::steady_clock::now();
    proxy.Stop();
    CHECK(std::chrono::steady_clock::now() - begin < 500ms);
    CHECK(other.Read().empty());
}

TEST_CASE("WebView proxy keeps excess clients in the backlog and reclaims idle keep-alive slots") {
    using Server = ogplay::test::host_network::HostTcpServer;
    Server server([](std::intptr_t socket) {
        while (!Server::ReceiveSome(socket).empty())
            Server::SendAll(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack, 1);
    auto view = proxy.AddView();
    const auto config = proxy.Configuration();
    const auto request = [&](Client& client, std::string_view path) {
        client.Send("GET " + std::string(path) + " HTTP/1.1\r\nHost: proxy.test\r\n\r\n");
        std::optional<ogplay::hal::WebContentEvent> event;
        REQUIRE(Until([&] {
            event = view->Poll();
            return event.has_value();
        }));
        return *event;
    };
    Client first(config);
    first.Tunnel(config, server.Port());
    const auto busy = request(first, "/first");
    // The only slot is busy: the second client is queued, not reset.
    Client second(config);
    second.Send("CONNECT proxy.test:" + std::to_string(server.Port()) + " HTTP/1.1\r\nProxy-Authorization: Basic " +
                Base64(config.username + ":" + config.password) + "\r\n\r\n");
    std::this_thread::sleep_for(300ms);
    std::array<std::byte, 64> peek{};
    CHECK(second.socket->Receive(peek, true) == -11);
    view->Resource(busy.id, "", "", {});
    std::string response;
    while (response.find("\r\n\r\nok") == response.npos)
        response += first.Read();
    CHECK(response.find("200 OK") != response.npos);
    // The finished keep-alive connection yields its slot to the waiting client.
    CHECK(second.Read().find("200 Connection Established") != std::string::npos);
    CHECK(first.Read().empty());
    const auto queued = request(second, "/second");
    view->Resource(queued.id, "", "", {});
    response.clear();
    while (response.find("\r\n\r\nok") == response.npos)
        response += second.Read();
    proxy.Stop();
}

TEST_CASE("WebView proxy bootstrap stays local and merges missing WebSocket credentials") {
    ogplay::test::host_network::RedirectHostNetwork host({"ogplay-webview.invalid"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::disabled, .host = &host});
    web::Proxy service(stack);
    auto config = service.Configuration();
    auto view = service.AddView();
    const auto auth = "Proxy-Authorization: Basic " + Base64(config.username + ":" + config.password) + "\r\n";
    std::atomic<int> count{};
    std::promise<std::function<void()>> notified;
    config.install({{}, [&](auto done) {
                        if (++count == 1) notified.set_value(std::move(done));
                    }});
    auto request = [&](std::string wire) {
        Client client(config);
        client.Send(wire + "\r\n");
        return client.Read();
    };
    const std::string warm = "GET http://ogplay-webview.invalid/ HTTP/1.1\r\nHost: ogplay-webview.invalid\r\n";
    CHECK(request(warm).starts_with("HTTP/1.1 407"));
    CHECK(request(warm + auth).starts_with("HTTP/1.1 200"));
    CHECK(config.authenticatedLoads() == 1);
    CHECK(request("GET http://proxy.test/ HTTP/1.1\r\nHost: proxy.test\r\n").starts_with("HTTP/1.1 407"));
    CHECK(count == 0);
    CHECK(request("GET ws://proxy.test/ HTTP/1.1\r\nHost: proxy.test\r\nUpgrade: websocket\r\n")
              .starts_with("HTTP/1.1 407"));
    CHECK(request("CONNECT proxy.test:443 HTTP/1.1\r\n").starts_with("HTTP/1.1 407"));
    REQUIRE(count == 1);
    notified.get_future().get()();
    CHECK_FALSE(view->Poll());
    CHECK(host.Resolutions() == 0);
    service.Stop();
}

TEST_CASE("WebView proxy tunnel preparation gates CONNECT and cancels safely") {
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy service(stack, 1);
    auto config = service.Configuration();
    std::promise<std::pair<std::string, std::function<void(bool)>>> pending;
    auto ready = pending.get_future();
    config.install({[&](auto name, auto done) { pending.set_value({name, std::move(done)}); }, {}});
    Client client(config);
    client.Send("CONNECT [2001:db8::1]:443 HTTP/1.1\r\nProxy-Authorization: Basic " +
                Base64(config.username + ":" + config.password) + "\r\n\r\n");
    REQUIRE(ready.wait_for(2s) == std::future_status::ready);
    auto [name, done] = ready.get();
    CHECK(name == "2001:db8::1");
    CHECK_FALSE(client.socket->Wait(true, false, 20ms).readable);
    SUBCASE("success") {
        done(true);
        CHECK(client.Read().starts_with("HTTP/1.1 200"));
    }
    SUBCASE("failure") {
        done(false);
        CHECK(client.Read().empty());
    }
    SUBCASE("timeout") {
        CHECK(client.Read().empty());
        done(true);
    }
    SUBCASE("client disconnect releases only slot") {
        client.socket.reset();
        config.install({});
        Client next(config);
        next.Tunnel(config, 443);
        done(true);
    }
    SUBCASE("stop") {
        auto start = std::chrono::steady_clock::now();
        service.Stop();
        CHECK(std::chrono::steady_clock::now() - start < 500ms);
        CHECK(client.Read().empty());
        done(true);
    }
    CHECK(host.Resolutions() == 0);
}

TEST_CASE("WebView proxy rejects non-upgraded ws and absolute wss before routing") {
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy service(stack);
    auto config = service.Configuration();
    auto view = service.AddView();
    for (auto request :
         {"GET ws://proxy.test/ HTTP/1.1\r\n", "GET wss://proxy.test/ HTTP/1.1\r\nUpgrade: websocket\r\n"}) {
        Client client(config);
        client.Send(std::string(request) + "Host: proxy.test\r\nProxy-Authorization: Basic " +
                    Base64(config.username + ":" + config.password) + "\r\n\r\n");
        CHECK(client.Read().empty());
    }
    CHECK_FALSE(view->Poll());
    CHECK(host.Resolutions() == 0);
}
