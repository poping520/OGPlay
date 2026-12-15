#include "../runtime/host_network_fixture.h"
#include "android_value_fixture.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/webview/proxy.h"

#include <doctest/doctest.h>
#include <chrono>
#include <span>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace {
template <class Predicate>
bool Pump(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        ogplay::hal::PumpWebContentEvents();
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

std::vector<std::byte> Bytes(const std::string& text) {
    const auto bytes = std::as_bytes(std::span{text});
    return {bytes.begin(), bytes.end()};
}
}  // namespace

TEST_CASE("WebView network offline policy blocks subresources, XHR, fetch and WebSocket") {
    auto web = ogplay::hal::CreateWebContent(false);
    if (!web) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
    using Server = ogplay::test::host_network::HostTcpServer;
    Server server([](std::intptr_t socket) {
        Server::ReceiveSome(socket);
        Server::SendAll(
            socket, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    });
    const auto target = "http://127.0.0.1:" + std::to_string(server.Port());
#if defined(_WIN32)
    auto host = ogplay::hal::CreateSystemHostNetwork();
    int udp_error{};
    auto udp = host->Open(ogplay::hal::HostAddressFamily::inet, ogplay::hal::HostSocketType::datagram, &udp_error);
    REQUIRE(udp);
    ogplay::hal::HostSocketAddress stun;
    stun.address = {127, 0, 0, 1};
    REQUIRE(udp->Bind(stun) == 0);
    REQUIRE(udp->LocalAddress(stun) == 0);
#endif
    std::string html = "<body><img src='" + target + "/img'><iframe src='" + target +
                       "/frame'></iframe><script>"
                       "window.results={};let x=new XMLHttpRequest();x.open('GET','" +
                       target +
                       "/xhr');x.onerror=()=>results.xhr=true;x.send();"
                       "fetch('" +
                       target +
                       "/fetch').catch(()=>results.fetch=true);"
                       "let w=new WebSocket('ws://127.0.0.1:" +
                       std::to_string(server.Port()) +
                       "/ws');w.onerror=()=>results.ws=true;"
                       "let e=new EventSource('" +
                       target +
                       "/events');e.onerror=()=>{results.events=true;e.close()};"
                       "navigator.sendBeacon('" +
                       target + "/beacon','body');</script>";
#if defined(_WIN32)
    html +=
        "<script>window.peer=new RTCPeerConnection({iceServers:[{urls:'stun:127.0.0.1:" + std::to_string(stun.port) +
        "'}]});"
        "peer.createDataChannel('offline');"
        "peer.createOffer().then(o=>peer.setLocalDescription(o)).then(()=>{results.ice=true;results.iceStarted=performance.now()});</script>"
        "<link rel='dns-prefetch' href='//offline-dns.fixture.invalid'>";
#endif
    web->Configure(320, 180, 1, true, true, "OGPlay test", "");
    web->LoadData("https://offline.fixture/", Bytes(html), "text/html", "UTF-8");
    bool finished = false;
    int errors = 0;
    REQUIRE(Pump([&] {
        while (auto event = web->Poll()) {
            if (event->type == "finished") finished = true;
            if (event->type == "error") ++errors;
        }
        return finished;
    }));
    std::string result;
    REQUIRE(Pump([&] {
        web->Script("[!!results.xhr,!!results.fetch,!!results.ws,!!results.events]", "result");
        while (auto event = web->Poll())
            if (event->type == "script") result = event->value;
        return result == "[true,true,true,true]";
    }));
    CHECK(server.Accepted() == 0);
    CHECK(errors == 0);  // API19 reports subresource failures only to the document.
#if defined(_WIN32)
    // The engine exposes WebRTC, but its non-proxied UDP must never reach even
    // this isolated host loopback socket. No external STUN service is involved.
    REQUIRE(Pump([&] {
        web->Script("!!results.ice&&performance.now()-results.iceStarted>=1500", "ice");
        while (auto event = web->Poll())
            if (event->type == "script") result = event->value;
        return result == "true";
    }));
    std::array<std::byte, 2048> datagram{};
    const auto received = udp->Receive(datagram, false);
    CAPTURE(received);
    CHECK(received == -11);
#endif
}

#if defined(_WIN32)
TEST_CASE("WebView Windows form POST preserves body and navigation decisions precede egress") {
    using Server = ogplay::test::host_network::HostTcpServer;
    std::atomic<unsigned> requests{};
    std::atomic<bool> body_matches{};
    Server server([&](std::intptr_t socket) {
        auto request = Server::ReceiveSome(socket);
        while (request.find("\r\n\r\n") == request.npos) {
            const auto next = Server::ReceiveSome(socket);
            if (next.empty()) return;
            request += next;
        }
        if (request.starts_with("POST /submit ")) {
            const auto body = request.find("\r\n\r\n") + 4;
            while (request.size() - body < 16) {
                const auto next = Server::ReceiveSome(socket);
                if (next.empty()) break;
                request += next;
            }
            body_matches = request.substr(body) == "answer=forty+two";
        }
        ++requests;
        // A default /favicon.ico fetch races the navigation count on Windows.
        // Supply the icon inline so every network request still counts.
        const std::string html = "<link rel=icon href='data:,'><title>posted</title>";
        Server::SendAll(socket, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                                    std::to_string(html.size()) + "\r\nConnection: close\r\n\r\n" + html);
    });
    ogplay::test::host_network::RedirectHostNetwork host({"form.fixture"});
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::runtime::net::GuestNetworkStack stack(vfs,
                                                  {.mode = ogplay::runtime::net::NetworkMode::online, .host = &host});
    ogplay::runtime::webview::Proxy service(stack);
    auto channel = service.AddView();
    auto web = ogplay::hal::CreateWebContent(true, {}, service.Configuration());
    REQUIRE(web);
    const auto target = "http://form.fixture:" + std::to_string(server.Port());
    web->Configure(320, 180, 1, true, true, "OGPlay test", "");
    web->LoadData(
        target + "/page",
        Bytes(
            "<link rel=icon href='data:,'><title>form</title><form method=post action='/submit'><input name=answer value='forty two'></form>"),
        "text/html", "UTF-8");
    bool finished{};
    unsigned decisions{};
    unsigned errors{};
    unsigned unloads{};
    bool leave{};
    bool allow{};
    std::string result;
    const auto poll = [&] {
        while (auto event = channel->Poll())
            if (event->type == "resource") channel->Resource(event->id, "", "", {});
        while (auto event = web->Poll()) {
            if (event->type == "finished") finished = true;
            if (event->type == "error") ++errors;
            if (event->type == "beforeunload") {
                ++unloads;
                web->Reply(event->id, leave ? std::optional<std::string>{"true"} : std::nullopt);
            }
            if (event->type == "script" && event->id == "location") result = event->value;
            if (event->type == "navigation") {
                ++decisions;
                web->NavigationDecision(event->id, allow);
            }
        }
    };
    REQUIRE(Pump([&] {
        poll();
        return finished;
    }));
    finished = false;
    web->Script("window.onbeforeunload=()=> 'leave form';document.forms[0].submit()", "cancel-submit");
    REQUIRE(Pump([&] {
        poll();
        return unloads == 1;
    }));
    CHECK(requests.load() == 0);
    leave = true;
    web->Script("document.forms[0].submit()", "submit");
    REQUIRE(Pump([&] {
        poll();
        return finished && requests.load() == 1;
    }));
    CHECK(body_matches.load());
    CHECK(unloads == 2);
    CHECK(decisions == 0);  // API19 does not override form POST navigations.
    web->Script("location.href='/denied'", "deny");
    REQUIRE(Pump([&] {
        poll();
        return decisions == 1;
    }));
    REQUIRE(Pump([&] {
        poll();
        web->Script("location.pathname", "location");
        return result == "\"/submit\"";
    }));
    CHECK(requests.load() == 1);
    CHECK(errors == 0);
    allow = true;
    finished = false;
    web->Script("location.href='/allowed'", "allow");
    REQUIRE(Pump([&] {
        poll();
        return finished && requests.load() == 2;
    }));
    CHECK(decisions == 2);
}
#endif

TEST_CASE("WebView network HTTP authentication and download response callbacks") {
    using Server = ogplay::test::host_network::HostTcpServer;
    Server server([](std::intptr_t socket) {
        const auto request = Server::ReceiveSome(socket);
        if (request.find("GET /download ") != std::string::npos)
            Server::SendAll(
                socket,
                "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Disposition: attachment; filename=test.bin\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndata");
        else if (request.find("Authorization: Basic dXNlcjpwYXNz") == std::string::npos)
            Server::SendAll(
                socket,
                "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"fixture\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        else
            Server::SendAll(
                socket,
                "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 21\r\nConnection: close\r\n\r\n<title>authed</title> ");
    });
    ogplay::test::host_network::RedirectHostNetwork host({"auth.fixture"});
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::runtime::net::GuestNetworkStack stack(vfs,
                                                  {.mode = ogplay::runtime::net::NetworkMode::online, .host = &host});
    std::unique_ptr<ogplay::runtime::webview::Proxy> service;
    std::shared_ptr<ogplay::runtime::webview::ProxyView> channel;
    if (ogplay::hal::WebContentProxySupported()) {
        service = std::make_unique<ogplay::runtime::webview::Proxy>(stack);
        channel = service->AddView();
    }
    auto web =
        ogplay::hal::CreateWebContent(true, {}, service ? service->Configuration() : ogplay::hal::WebContentProxy{});
    if (!web) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
    const auto target =
        std::string(service ? "http://auth.fixture:" : "http://127.0.0.1:") + std::to_string(server.Port());
    web->Configure(320, 180, 1, true, true, "OGPlay test", "");
    web->Load(target + "/auth", "", {});
    bool challenged = false, finished = false;
    REQUIRE(Pump([&] {
        if (channel)
            while (auto event = channel->Poll())
                if (event->type == "resource") channel->Resource(event->id, "", "", {});
        while (auto event = web->Poll()) {
            if (event->type == "auth") {
                challenged = true;
                CHECK(event->value.find("fixture") != std::string::npos);
                web->Reply(event->id, "[\"user\",\"pass\"]");
            }
            if (event->type == "finished") finished = true;
        }
        return finished;
    }));
    CHECK(challenged);
    web->Load(target + "/download", "", {});
    bool download = false;
    REQUIRE(Pump([&] {
        if (channel)
            while (auto event = channel->Poll())
                if (event->type == "resource") channel->Resource(event->id, "", "", {});
        while (auto event = web->Poll())
            if (event->type == "download") {
                download = true;
                CHECK(event->value.find("test.bin") != std::string::npos);
            }
        return download;
    }));
}

// Run in separate processes with an isolated directory to verify actual restart,
// rather than mistaking a surviving NetworkProcess for disk persistence.
TEST_CASE("WebView storage sandbox restart probe") {
    const char* directory = std::getenv("OGPLAY_WEBVIEW_STORE_PROBE");
    const char* phase = std::getenv("OGPLAY_WEBVIEW_STORE_PHASE");
    if (!directory || !phase) {
        MESSAGE("Explicit isolated persistence probe not requested");
        return;
    }
    const std::array overrides{ogplay::hal::HostEnvironmentOverride{
        "HOME", (std::filesystem::path(directory).parent_path() / "isolated-host-home").string()}};
    ogplay::hal::ScopedHostEnvironment isolated(overrides);
    auto storage = ogplay::hal::CreateWebContentStorage(directory);
    auto web = ogplay::hal::CreateWebContent(false, storage);
    if (!web) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
    const bool write = std::string_view(phase) == "write";
    const std::string code =
        write
            ? "localStorage.setItem('persist','local');sessionStorage.setItem('session','temporary');document.cookie='persist=cookie; Max-Age=86400; Path=/';const r=indexedDB.open('probe',1);r.onupgradeneeded=()=>r.result.createObjectStore('data');r.onsuccess=()=>{const t=r.result.transaction('data','readwrite');t.objectStore('data').put('indexed','key');t.oncomplete=()=>{r.result.close();window.done='indexed'}};"
            : "const r=indexedDB.open('probe',1);r.onsuccess=()=>{if(!r.result.objectStoreNames.contains('data')){window.done='absent';r.result.close();return}const t=r.result.transaction('data');const q=t.objectStore('data').get('key');q.onsuccess=()=>{window.done=q.result||'absent';r.result.close()}};";
    web->Configure(320, 180, 1, true, true, "OGPlay test", "");
    web->LoadData("https://persistence.fixture/", Bytes("<script>" + code + "</script>"), "text/html", "UTF-8");
    bool finished = false;
    REQUIRE(Pump([&] {
        while (auto event = web->Poll())
            if (event->type == "finished") finished = true;
        return finished;
    }));
    std::string result;
    const bool empty = std::string_view(phase) == "empty";
    REQUIRE(Pump([&] {
        web->Script(
            "[localStorage.getItem('persist'),sessionStorage.getItem('session'),document.cookie,window.done||'pending']",
            "probe");
        while (auto event = web->Poll())
            if (event->type == "script") result = event->value;
        return result.find("pending") == std::string::npos && !result.empty();
    }));
    if (empty)
        CHECK(result == "[null,null,\"\",\"absent\"]");
    else if (write)
        CHECK(result == "[\"local\",\"temporary\",\"persist=cookie\",\"indexed\"]");
    else
        CHECK(result == "[\"local\",null,\"persist=cookie\",\"indexed\"]");
}

TEST_CASE("WebView network isolated HTTPS error cancel and proceed probe") {
    const char* port = std::getenv("OGPLAY_WEBVIEW_HTTPS_PROBE_PORT");
    if (!port) {
        MESSAGE("Explicit isolated TLS service not requested");
        return;
    }
    auto web = ogplay::hal::CreateWebContent(true);
    if (!web) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
    web->Configure(320, 180, 1, true, true, "OGPlay test", "");
    const auto url = std::string("https://localhost:") + port + "/";
    for (const bool proceed : {false, true}) {
        bool challenged = false, finished = false, error = false, certificate = false;
        web->Load(url, "", {});
        REQUIRE(Pump([&] {
            while (auto event = web->Poll()) {
                if (event->type == "ssl") {
                    challenged = true;
                    CHECK_FALSE(event->value.empty());
                    web->Reply(event->id, proceed ? std::optional<std::string>{""} : std::nullopt);
                }
                if (event->type == "certificate") certificate = true;
                if (event->type == "error") error = true;
                if (event->type == "finished") finished = true;
            }
            return finished;
        }));
        CHECK(challenged);
        CHECK(error == !proceed);
        CHECK(certificate == proceed);
    }
}

// The upstream is deliberately isolated; no production trust anchor override.
// OGPLAY_WEBVIEW_PROXY_HTTP_PORT / HTTPS_PORT point to the fixture services.
TEST_CASE("WebView production proxy HTTP HTTPS interception SSL and ws wss probe") {
    const char* http_port = std::getenv("OGPLAY_WEBVIEW_PROXY_HTTP_PORT");
    const char* https_port = std::getenv("OGPLAY_WEBVIEW_PROXY_HTTPS_PORT");
    if (!http_port || !https_port || !ogplay::hal::WebContentProxySupported()) {
        MESSAGE("Explicit isolated production proxy probe not requested or unavailable");
        return;
    }
    namespace net = ogplay::runtime::net;
    namespace proxy = ogplay::runtime::webview;
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    ogplay::runtime::VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    proxy::Proxy service(stack);
    auto channel = service.AddView();
    auto web = ogplay::hal::CreateWebContent(true, {}, service.Configuration());
    REQUIRE(web);
    web->Configure(320, 180, 1, true, true, "OGPlay proxy test", "");
    int intercepted = 0, challenged = 0, errors = 0;
    bool finished = false, proceed = true;
    std::string script;
    const auto drain = [&] {
        while (auto event = channel->Poll()) {
            if (event->type == "resource") {
                if (event->value.ends_with("/replace-main")) {
                    ++intercepted;
                    const auto html = "<title>replaced-main</title><script src='/replace-sub'></script>";
                    channel->Resource(event->id, "text/html", "UTF-8", Bytes(html));
                } else if (event->value.ends_with("/replace-sub")) {
                    ++intercepted;
                    channel->Resource(event->id, "text/javascript", "UTF-8", Bytes("document.title='replaced-sub'"));
                } else
                    channel->Resource(event->id, "", "", {});
            } else if (event->type == "ssl") {
                ++challenged;
                channel->Reply(event->id, proceed);
            }
        }
        while (auto event = web->Poll()) {
            if (event->type == "finished") finished = true;
            if (event->type == "error") ++errors;
            if (event->type == "script") script = event->value;
        }
    };
    const auto evaluate = [&](std::string source) {
        script.clear();
        web->Script(std::move(source), "probe");
        REQUIRE(Pump([&] {
            drain();
            return !script.empty();
        }));
        return script;
    };
    for (const auto scheme : {"http", "https"}) {
        const auto port = std::string_view(scheme) == "https" ? https_port : http_port;
        const auto base = std::string(scheme) + "://proxy.test:" + port;
        channel->SetMainUrl(base + "/replace-main");
        finished = false;
        web->Load(base + "/replace-main", "", {});
        REQUIRE(Pump([&] {
            drain();
            return finished;
        }));
        CHECK(evaluate("document.title") == "\"replaced-sub\"");
        finished = false;
        channel->SetMainUrl(base + "/");
        web->Load(base + "/", "", {});
        REQUIRE(Pump([&] {
            drain();
            return finished;
        }));
        CHECK(evaluate("document.title") == "\"upstream\"");
        CHECK(evaluate("document.cookie.includes('upstream=cookie')") == "true");
    }
    CHECK(intercepted == 4);
    CHECK(challenged > 0);
    CHECK(errors == 0);
    CHECK(host.Resolutions() >= 2);
    for (const bool accepted : {false, true}) {
        // Clear the instance preference before testing each decision.
        channel->ClearSslPreferences();
        proceed = accepted;
        finished = false;
        const auto before = challenged, failed = errors;
        web->Load(std::string("https://proxy.test:") + https_port + "/?decision=" + (accepted ? "proceed" : "cancel"),
                  "", {});
        REQUIRE(Pump([&] {
            drain();
            return finished;
        }));
        CHECK(challenged > before);
        CHECK((errors > failed) == !accepted);
    }
    proceed = true;
    for (const auto secure : {false, true}) {
        const auto target =
            std::string(secure ? "wss" : "ws") + "://proxy.test:" + (secure ? https_port : http_port) + "/ws";
        finished = false;
        const auto html =
            "<script>window.echo='pending';const w=new WebSocket('" + target +
            "');w.onopen=()=>w.send('echo-value');w.onmessage=e=>{echo=e.data;w.close()};w.onerror=()=>echo='error';</script>";
        web->LoadData("http://proxy.test/", Bytes(html), "text/html", "UTF-8");
        REQUIRE(Pump([&] {
            drain();
            return finished;
        }));
        REQUIRE(Pump([&] {
            drain();
            return evaluate("window.echo") == "\"echo-value\"";
        }));
    }
    web.reset();
    channel.reset();
    service.Stop();
}

TEST_CASE("WebView production proxy dispatches guest HTTP resource callbacks on IO and View threads") {
    if (!ogplay::hal::WebContentProxySupported() || !ogplay::hal::CreateWebContent(false)) return;
    using namespace ogplay::test::android_value;
    using namespace ogplay::runtime;
    using namespace ogplay::runtime::dexvm;
    using Server = ogplay::test::host_network::HostTcpServer;
    std::atomic<bool> pending{}, cancelled{};
    Server server([&](std::intptr_t socket) {
        const auto request = Server::ReceiveSome(socket);
        if (request.find("GET /pending ") != std::string::npos) {
            pending = true;
            cancelled = Server::ReceiveSome(socket).empty();
            return;
        }
        const auto body =
            request.find("GET /child ") != std::string::npos ? "<title>child</title>" : "window.fromUpstream=42;";
        const std::string response =
            std::string("HTTP/1.1 200 OK\r\nContent-Type: ") +
            (request.find("GET /child ") != std::string::npos ? "text/html" : "text/javascript") +
            "\r\nConnection: close\r\nContent-Length: " + std::to_string(std::string_view(body).size()) + "\r\n\r\n" +
            body;
        Server::SendAll(socket, response);
    });
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    bool finished = false;
    std::uint64_t io_thread = 0, resource_thread = 0;
    std::vector<std::string> intercepts, resources;
    VmObjectRef replacement;
    std::string result;
    auto callback =
        IntrinsicClassBuilder::Class("Ltest/ProxyScript;", "Ljava/lang/Object;", {"Landroid/webkit/ValueCallback;"});
    callback.VirtualMethod("onReceiveValue", "(Ljava/lang/Object;)V", [&](IntrinsicContext& c) {
        result = c.vm.StringUtf8(c.arguments[0].ref);
        return VmValue::Void();
    });
    auto client = IntrinsicClassBuilder::Class("Ltest/ProxyClient;", "Landroid/webkit/WebViewClient;");
    client.VirtualMethod("onPageFinished", "(Landroid/webkit/WebView;Ljava/lang/String;)V", [&](IntrinsicContext&) {
        finished = true;
        return VmValue::Void();
    });
    client.VirtualMethod("shouldInterceptRequest",
                         "(Landroid/webkit/WebView;Ljava/lang/String;)Landroid/webkit/WebResourceResponse;",
                         [&](IntrinsicContext& c) {
                             io_thread = c.vm.CurrentContextToken();
                             auto url = c.vm.StringUtf8(c.arguments[1].ref);
                             intercepts.push_back(url);
                             return VmValue::Ref(url.ends_with("/main") ? replacement : VmObjectRef{});
                         });
    client.VirtualMethod("onLoadResource", "(Landroid/webkit/WebView;Ljava/lang/String;)V", [&](IntrinsicContext& c) {
        resource_thread = c.vm.CurrentContextToken();
        resources.push_back(c.vm.StringUtf8(c.arguments[1].ref));
        return VmValue::Void();
    });
    const std::string html =
        "<title>intercept</title><script src='/script'></script><iframe src='/child'></iframe><script>fetch('/fetch').then(()=>window.fetched=true)</script>";
    constexpr std::size_t stream_size = 256 * 1024;
    std::size_t read_offset{}, max_read{};
    int closed{};
    std::uint64_t stream_thread{};
    auto input_class = IntrinsicClassBuilder::Class("Ltest/ProxyInput;", "Ljava/io/InputStream;");
    input_class.Constructor("()V", [](IntrinsicContext&) { return VmValue::Void(); });
    input_class.VirtualMethod("read", "()I", [](IntrinsicContext&) { return VmValue::Int(-1); });
    input_class.VirtualMethod("read", "([B)I", [&](IntrinsicContext& c) {
        stream_thread = c.vm.CurrentContextToken();
        auto destination = c.vm.Model().PrimitiveArrayBytes(c.arguments[0].ref);
        max_read = std::max(max_read, destination.size());
        if (read_offset == stream_size) return VmValue::Int(-1);
        const auto count = std::min(destination.size(), stream_size - read_offset);
        for (std::size_t i = 0; i < count; ++i)
            destination[i] = read_offset + i < html.size() ? std::byte(html[read_offset + i]) : std::byte{' '};
        read_offset += count;
        return VmValue::Int(static_cast<std::int32_t>(count));
    });
    input_class.VirtualMethod("close", "()V", [&](IntrinsicContext&) {
        ++closed;
        return VmValue::Void();
    });
    AndroidValueVm f(InterpreterBackend::threaded,
                     {std::move(client).Build(), std::move(callback).Build(), std::move(input_class).Build()});
    f.context->network = &stack;
    PrepareAndroidMainLooper(f.vm, f.context);
    const auto str = [&](const std::string& text) { return VmValue::Ref(f.vm.NewStringUtf8(text)); };
    const std::string base = "http://proxy.test:" + std::to_string(server.Port());
    auto input = f.New("Ltest/ProxyInput;");
    replacement =
        f.New("Landroid/webkit/WebResourceResponse;", "(Ljava/lang/String;Ljava/lang/String;Ljava/io/InputStream;)V",
              {str("text/html"), str("UTF-8"), VmValue::Ref(input)});
    auto activity = f.New("Landroid/app/Activity;");
    auto view = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
    auto receiver = f.vm.NewIntrinsicInstance("Ltest/ProxyClient;");
    auto script = f.vm.NewIntrinsicInstance("Ltest/ProxyScript;");
    auto roots = f.vm.ProtectReferences(std::array{replacement, activity, view, receiver, script});
    auto settings = f.On(view, "getSettings", "()Landroid/webkit/WebSettings;").ref;
    f.On(settings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
    f.On(view, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(receiver)});
    f.On(view, "loadUrl", "(Ljava/lang/String;)V", {str(base + "/main")});
    REQUIRE(Pump([&] {
        f.context->uptime_nanos.fetch_add(5'000'000);
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
        return finished && resources.size() >= 4;
    }));
    f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
         {str("[document.title,window.fromUpstream,!!window.fetched]"), VmValue::Ref(script)});
    REQUIRE(Pump([&] {
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
        return !result.empty();
    }));
    CHECK(result == "[\"intercept\",42,true]");
    CHECK(io_thread != 0);
    CHECK(io_thread != 1);
    CHECK(resource_thread == 1);
    CHECK(intercepts == resources);
    CHECK(read_offset == stream_size);
    CHECK(max_read == 16384);
    CHECK(stream_thread == io_thread);
    REQUIRE(Pump([&] {
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
        return closed == 1;
    }));
    CHECK(server.Accepted() >= 3);
    CHECK(host.Resolutions() >= 3);
    f.On(view, "destroy", "()V");
    auto next = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
    const auto next_root = f.vm.ProtectReferences(std::array{next});
    f.On(next, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(receiver)});
    f.On(next, "loadUrl", "(Ljava/lang/String;)V", {str(base + "/pending")});
    REQUIRE(Pump([&] {
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
        return pending.load();
    }));
    f.threads.Shutdown();
    CHECK(f.threads.LiveCount() == 0);
    CHECK_FALSE(f.threads.TakeFailure());
    REQUIRE(Pump([&] { return cancelled.load(); }));
}

TEST_CASE("WebView production proxy upstream SSL cancel and proceed reach guest client") {
    const char* port = std::getenv("OGPLAY_WEBVIEW_PROXY_HTTPS_PORT");
    if (!port || !ogplay::hal::WebContentProxySupported() || !ogplay::hal::CreateWebContent(false)) {
        MESSAGE("Explicit isolated production TLS probe not requested or unavailable");
        return;
    }
    using namespace ogplay::test::android_value;
    using namespace ogplay::runtime;
    using namespace ogplay::runtime::dexvm;
    ogplay::test::host_network::RedirectHostNetwork host({"proxy.test"});
    VirtualFileSystem vfs;
    net::GuestNetworkStack stack(vfs, {.mode = net::NetworkMode::online, .host = &host});
    bool proceed{}, finished{};
    int challenged{}, error{};
    AndroidValueVm* fixture = nullptr;
    auto client = IntrinsicClassBuilder::Class("Ltest/ProxySslClient;", "Landroid/webkit/WebViewClient;");
    client.VirtualMethod("onPageFinished", "(Landroid/webkit/WebView;Ljava/lang/String;)V", [&](IntrinsicContext&) {
        finished = true;
        return VmValue::Void();
    });
    client.VirtualMethod("onReceivedError", "(Landroid/webkit/WebView;ILjava/lang/String;Ljava/lang/String;)V",
                         [&](IntrinsicContext& c) {
                             error = c.arguments[1].AsInt();
                             return VmValue::Void();
                         });
    client.VirtualMethod("onReceivedSslError",
                         "(Landroid/webkit/WebView;Landroid/webkit/SslErrorHandler;Landroid/net/http/SslError;)V",
                         [&](IntrinsicContext& c) {
                             ++challenged;
                             CHECK(c.vm.CurrentContextToken() == 1);
                             fixture->On(c.arguments[1].ref, proceed ? "proceed" : "cancel", "()V");
                             return VmValue::Void();
                         });
    AndroidValueVm f(InterpreterBackend::threaded, {std::move(client).Build()});
    fixture = &f;
    f.context->network = &stack;
    PrepareAndroidMainLooper(f.vm, f.context);
    const auto str = [&](const std::string& s) { return VmValue::Ref(f.vm.NewStringUtf8(s)); };
    auto activity = f.New("Landroid/app/Activity;");
    auto listener = f.vm.NewIntrinsicInstance("Ltest/ProxySslClient;");
    auto roots = f.vm.ProtectReferences(std::array{activity, listener});
    for (bool accepted : {false, true}) {
        auto view = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        auto root = f.vm.ProtectReferences(std::array{view});
        proceed = accepted;
        finished = false;
        error = 0;
        const auto before = challenged;
        f.On(view, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        f.On(view, "loadUrl", "(Ljava/lang/String;)V", {str(std::string("https://proxy.test:") + port + "/")});
        REQUIRE(Pump([&] {
            const auto failure = DispatchFixtureMessages(f.vm, *f.context);
            INFO(failure.value_or("no failure"));
            REQUIRE_FALSE(failure);
            return finished;
        }));
        CHECK(challenged == before + 1);
        CHECK(error == (accepted ? 0 : -11));
        const auto certificate = f.On(view, "getCertificate", "()Landroid/net/http/SslCertificate;").ref;
        CHECK(certificate.IsValid() == accepted);
        f.On(view, "destroy", "()V");
    }
}
