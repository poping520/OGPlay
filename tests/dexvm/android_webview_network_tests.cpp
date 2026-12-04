#include "../runtime/host_network_fixture.h"
#include "ogplay/hal/web_content.h"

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
}

TEST_CASE("WebView network HTTP authentication and download response callbacks") {
    auto web = ogplay::hal::CreateWebContent(true);
    if (!web) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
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
    const auto target = "http://127.0.0.1:" + std::to_string(server.Port());
    web->Configure(320, 180, 1, true, true, "OGPlay test", "");
    web->Load(target + "/auth", "", {});
    bool challenged = false, finished = false;
    REQUIRE(Pump([&] {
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
