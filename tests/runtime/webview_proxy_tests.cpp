#include <doctest/doctest.h>
#include "host_network_fixture.h"
#include "ogplay/runtime/webview/proxy.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/hal/host_tls.h"
#include <chrono>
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

    explicit Client(std::uint16_t port) {
        int error{};
        socket = host->Open(ogplay::hal::HostAddressFamily::inet, ogplay::hal::HostSocketType::stream, &error);
        REQUIRE(socket);
        ogplay::hal::HostSocketAddress address;
        address.address = {127, 0, 0, 1};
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
    if (!ogplay::hal::HostTlsAvailable()) {
        MESSAGE("Host TLS engine unavailable");
        return;
    }
    using Server = ogplay::test::host_network::HostTcpServer;
    Server server([](std::intptr_t s) { Server::ReceiveSome(s); });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    auto config = proxy.Configuration();
    {
        Client client(config.port);
        client.Send("CONNECT proxy.test:80 HTTP/1.1\r\n\r\n");
        CHECK(client.Read().find("407") != std::string::npos);
    }
    CHECK(server.Accepted() == 0);
    CHECK(host.Resolutions() == 0);
    Client pending(config.port);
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

TEST_CASE("WebView proxy streams chunked keepalive responses and upgrades WebSocket") {
    if (!ogplay::hal::HostTlsAvailable()) {
        MESSAGE("Host TLS engine unavailable");
        return;
    }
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
    Client client(config.port);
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
    if (!ogplay::hal::HostTlsAvailable()) {
        MESSAGE("Host TLS engine unavailable");
        return;
    }
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {});
    web::Proxy proxy(stack);
    auto view = proxy.AddView();
    auto config = proxy.Configuration();
    Client client(config.port);
    client.Send("CONNECT proxy.test:80 HTTP/1.1\r\nProxy-Authorization: Basic " +
                Base64(config.username + ":" + config.password) + "\r\n\r\n");
    CHECK(client.Read().empty());
    proxy.Stop();
}

TEST_CASE("WebView HAL TLS server identity handshakes using only memory BIOs") {
    using namespace ogplay::hal;
    if (!HostTlsAvailable()) {
        MESSAGE("Host TLS engine unavailable");
        return;
    }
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
