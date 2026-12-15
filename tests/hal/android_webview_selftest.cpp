// Debug-only executable path in :game; no VM, guest APK or instrumentation runner.
#include "ogplay/app/export.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/host_network.h"
#include "ogplay/hal/host_tls.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/json.h"
#include "ogplay/base/logger.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/runtime/webview/proxy.h"
#include "../runtime/host_network_fixture.h"
#include <SDL3/SDL.h>
#include <openssl/evp.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

namespace ogplay::app {
namespace {
using namespace std::chrono_literals;
using Server = test::host_network::HostTcpServer;
using Bytes = std::vector<std::byte>;

std::span<const std::byte> Data(std::string_view s) {
    return std::as_bytes(std::span(s.data(), s.size()));
}

Bytes Copy(std::string_view s) {
    auto bytes = Data(s);
    return {bytes.begin(), bytes.end()};
}

void Require(bool ok, std::string_view message) {
    if (!ok) throw std::runtime_error(std::string(message));
}

struct Report {
    base::JsonWriter writer;
    base::JsonWriter::Value root{writer.Object()}, checks{writer.Object()}, events{writer.Array()};
    std::filesystem::path path;
    base::Logger logger;

    explicit Report(std::string_view mode) {
        logger.AddSink(std::make_shared<base::ConsoleSink>());
        path = hal::HostUserDataDirectory().value() / ("webview-selftest-" + std::string(mode) + ".json");
        writer.Add(root, "checks", checks);
        writer.Add(root, "events", events);
    }

    void Check(std::string_view name, bool ok) {
        writer.AddBool(checks, name, ok);
        logger.Write(ok ? base::LogLevel::info : base::LogLevel::error, "hal.webview.selftest", name, {},
                     {{"passed", ok}});
        Save();
        Require(ok, name);
    }

    void Save() {
        std::ofstream file(path, std::ios::binary);
        file << writer.Serialize(root, true);
    }
};

void CheckViewportResize(Report& report, const std::shared_ptr<hal::WebContentStorage>& storage,
                         const hal::WebContentProxy& config) {
    std::array<std::unique_ptr<hal::WebContent>, 3> views;
    for (std::size_t i = 0; i < views.size(); ++i) {
        auto& view = views[i];
        view = hal::CreateWebContent(true, storage, config);
        Require(view != nullptr, "resize fixture WebView");
        view->Configure(1, 1, 2, true, true, "OGPlay fixture", "");
        view->LoadData("https://resize.invalid/",
                       Copy("<meta name=viewport content='width=device-width,initial-scale=1'>"
                            "<div style='position:fixed;inset:50% 0 0 50%;background:#00ff00'></div>"),
                       "text/html", "UTF-8");
        std::this_thread::sleep_for(100ms);
        const auto start = std::chrono::steady_clock::now();
        constexpr int width = 1544, height = 510;
        view->Configure(width, height, 2, true, true, "OGPlay fixture", "");
        bool painted = false;
        while (std::chrono::steady_clock::now() - start < 1s) {
            // ImageReader may already have the new dimensions while the window is still 1x1.
            if (auto frame = view->TakeFrame(); frame && frame->width == width && frame->height == height &&
                                                frame->argb[(height * 3 / 4) * width + width * 3 / 4] == 0xff00ff00U) {
                painted = true;
                break;
            }
            std::this_thread::sleep_for(5ms);
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        const auto name = "viewport_" + std::to_string(i + 1);
        report.writer.AddInteger(report.root, name + "_ms",
                                 std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        report.Check(name, painted && elapsed < 1s);
    }
}

void CheckTouch(Report& report, hal::WebContent& web, const std::function<std::string(std::string)>& evaluate) {
    using Phase = hal::WebTouchPhase;
    using Point = hal::WebTouchPoint;
    report.Check("native_touch", web.SupportsTouch());
    evaluate(R"JS(
        window.eventsSeen=[];window.blockStart=false;
        for (const type of ['touchstart','touchend','touchcancel','click']) {
            document.addEventListener(type,e=>{
                if(type==='touchstart' && blockStart)e.preventDefault();
                const ids=list=>Array.from(list||[],t=>t.identifier);
                eventsSeen.push([type,e.isTrusted,ids(e.touches),ids(e.changedTouches)]);
            },{passive:false});
        }
        window.resetEvents=()=>{eventsSeen.length=0;clicks=0};
        window.oneTap=()=>clicks===1 && eventsSeen.every(e=>e[1]) &&
            eventsSeen.map(e=>e[0]).join(',')==='touchstart,touchend,click';
        true
    )JS");
    const auto send = [&](Phase phase, int elapsed, float x, float y) {
        web.Touch({phase, 0, elapsed, {{7, x, y, phase == Phase::up ? 0.f : 1.f}}});
    };
    const auto tap = [&](float dx) {
        send(Phase::down, 0, 50, 60);
        std::this_thread::sleep_for(30ms);
        if (dx != 0) send(Phase::move, 30, 50 + dx, 60);
        std::this_thread::sleep_for(30ms);
        send(Phase::up, 60, 50 + dx, 60);
        std::this_thread::sleep_for(350ms);
        evaluate("eventsSeen");
    };
    tap(0);
    report.Check("native_click", evaluate("oneTap()") == "true");
    evaluate("resetEvents()");
    tap(3);
    report.Check("touch_jitter_click", evaluate("oneTap()") == "true");
    evaluate("resetEvents()");
    tap(90);  // Both endpoints are on the button.
    report.Check("touch_drag_no_click",
                 evaluate("eventsSeen[0][0]==='touchstart' && !eventsSeen.some(e=>e[0]==='click')") == "true");

    evaluate("resetEvents()");
    const Point first{7, 60, 60, 1}, second{11, 280, 60, 1};
    web.Touch({Phase::down, 0, 0, {first}});
    web.Touch({Phase::down, 1, 20, {first, second}});
    web.Touch({Phase::up, 0, 40, {first, second}});
    web.Touch({Phase::up, 0, 60, {second}});
    std::this_thread::sleep_for(200ms);
    evaluate("eventsSeen");
    // Chromium may assign its own DOM identifiers. Verify which contact leaves first.
    report.Check("touch_identifiers", evaluate(R"JS((()=>{
        const [a,b,c,d]=eventsSeen, x=a[3][0], y=b[3][0];
        return Number.isInteger(x) && Number.isInteger(y) && x!==y && JSON.stringify(eventsSeen)===JSON.stringify([
          ['touchstart',true,[x],[x]],['touchstart',true,[x,y],[y]],
          ['touchend',true,[y],[x]],['touchend',true,[],[y]]]);
    })())JS") == "true");

    for (bool pause : {false, true}) {
        evaluate("resetEvents()");
        send(Phase::down, 0, 50, 60);
        std::this_thread::sleep_for(50ms);
        if (pause) {
            web.Pause(true);
            web.Pause(false);
        } else
            send(Phase::cancel, 50, 50, 60);
        send(Phase::move, 70, 60, 60);
        send(Phase::up, 80, 60, 60);
        std::this_thread::sleep_for(200ms);
        evaluate("eventsSeen");
        report.Check(pause ? "touch_pause_cancel" : "touch_cancel",
                     evaluate("eventsSeen.map(e=>e[0]).join(',')==='touchstart,touchcancel' && eventsSeen[1][1]") ==
                         "true");
        evaluate("resetEvents()");
        tap(0);
        report.Check(pause ? "touch_after_pause" : "touch_after_cancel", evaluate("oneTap()") == "true");
    }

    const auto swipe = [&](float x) {
        send(Phase::down, 0, x, 210);
        for (int i = 1; i <= 6; ++i) {
            std::this_thread::sleep_for(16ms);
            send(Phase::move, i * 16, x, 210.f - i * 30.f);
        }
        std::this_thread::sleep_for(8ms);
        send(Phase::up, 104, x, 30);
    };
    evaluate("resetEvents();blockStart=true");
    tap(0);
    report.Check("prevent_click",
                 evaluate("!clicks && eventsSeen.map(e=>e[0]).join(',')==='touchstart,touchend'") == "true");
    evaluate("resetEvents()");
    swipe(300);
    std::this_thread::sleep_for(300ms);
    report.Check("prevent_scroll",
                 evaluate("eventsSeen[0][0]==='touchstart' && scrollY===0 && !eventsSeen.some(e=>e[0]==='click')") ==
                     "true");
    evaluate(
        "blockStart=false;document.body.insertAdjacentHTML('beforeend',\"<div id=box style='position:fixed;inset:0 55% 0 0;overflow:auto'><div style='height:3000px'></div></div>\")");
    std::this_thread::sleep_for(100ms);
    swipe(60);
    std::this_thread::sleep_for(180ms);
    report.Check("nested_scroll", evaluate("box.scrollTop>0 && scrollY===0") == "true");
    evaluate("box.remove()");
    swipe(300);
    std::this_thread::sleep_for(70ms);
    report.Check("drag_scroll", evaluate("window.afterUp=scrollY;afterUp>0") == "true");
    std::this_thread::sleep_for(200ms);
    report.Check("touch_fling", evaluate("scrollY>afterUp") == "true");
}

// Exact production parser/HostWaiter, using a separate socket as an engine would.
std::string Wire(const hal::WebContentProxy& config, std::string request) {
    auto host = hal::CreateSystemHostNetwork();
    int error{};
    auto socket = host->Open(hal::HostAddressFamily::inet, hal::HostSocketType::stream, &error);
    auto numeric = runtime::net::ParseNumericAddress(config.host);
    Require(numeric.has_value(), "proxy numeric address");
    hal::HostSocketAddress address;
    address.address = numeric->address;
    address.port = config.port;
    const auto connected = socket->Connect(address);
    Require(connected == 0 || connected == -115, "proxy connect");
    auto waiter = hal::CreateHostWaiter(&error);
    hal::HostWaitItem item{socket.get(), nullptr, false, true, {}};
    waiter->Wait(std::span(&item, 1), 2s);
    Require(socket->TakeError() == 0, "proxy connect completion");
    auto pending = Data(request);
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!pending.empty()) {
        auto n = socket->Send(pending);
        if (n > 0)
            pending = pending.subspan(static_cast<std::size_t>(n));
        else {
            Require(n == -11 && std::chrono::steady_clock::now() < deadline, "proxy send");
            waiter->Wait(std::span(&item, 1), 100ms);
        }
    }
    std::string result;
    std::array<std::byte, 4096> bytes{};
    item.read = true;
    item.write = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto n = socket->Receive(bytes, false);
        if (!n) return result;
        if (n > 0)
            result.append(reinterpret_cast<const char*>(bytes.data()), static_cast<std::size_t>(n));
        else {
            Require(n == -11, "proxy receive");
            waiter->Wait(std::span(&item, 1), 100ms);
        }
    }
    throw std::runtime_error("proxy response timeout");
}

void TlsServe(std::intptr_t socket, const hal::HostTlsIdentity& identity) {
    std::string error;
    auto tls = hal::CreateHostTlsServerSession(identity, &error);
    const auto flush = [&] {
        auto bytes = tls->PullWire(65536);
        if (!bytes.empty()) Server::SendAll(socket, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    };
    for (int i = 0; i < 20; ++i) {
        auto result = tls->Handshake();
        flush();
        if (result == hal::kHostTlsOk) break;
        if (result < 0) return;
        auto bytes = Server::ReceiveSome(socket);
        if (bytes.empty()) return;
        tls->PushWire(Data(bytes));
    }
    std::array<std::byte, 16384> plain{};
    std::string header;
    for (int i = 0; i < 20 && header.find("\r\n\r\n") == header.npos; ++i) {
        auto n = tls->Read(plain);
        flush();
        if (n > 0)
            header.append(reinterpret_cast<const char*>(plain.data()), static_cast<std::size_t>(n));
        else if (n == hal::kHostTlsIoWantRead) {
            auto bytes = Server::ReceiveSome(socket);
            if (bytes.empty()) return;
            tls->PushWire(Data(bytes));
        } else
            return;
    }
    auto response = Data(
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 18\r\nConnection: close\r\n\r\n<title>tls</title>");
    while (!response.empty()) {
        auto n = tls->Write(response);
        flush();
        if (n <= 0) return;
        response = response.subspan(static_cast<std::size_t>(n));
    }
    (void)tls->Shutdown();
    flush();
}
}  // namespace

OGPLAYCORE_API int RunAndroidWebViewSelfTest(std::string_view mode) {
    Report report(mode);
    try {
        report.Check("sdl_video", SDL_Init(SDL_INIT_VIDEO));
        const bool offline = mode == "offline";
        const std::string page =
            R"HTML(<meta name='viewport' content='width=device-width,initial-scale=1'><title>fixture</title><style>html,body{margin:0;background:transparent}button{position:absolute;left:10px;top:10px;width:80px;height:45px;background:#ff0000;border:0}input{position:absolute;left:10px;top:75px}</style><button id=b onclick='window.clicks=(window.clicks||0)+1'>tap</button><input id=i><div style='height:3000px'></div><script>window.clicks=0;window.bridge=JSON.parse(prompt('__ogplay_java_bridge__','fixture'));window.loaded=true</script>)HTML";
        Server server([&](std::intptr_t socket) {
            const auto request = Server::ReceiveSome(socket);
            if (request.find("Upgrade: websocket") != request.npos ||
                request.find("Upgrade: WebSocket") != request.npos) {
                auto start = request.find("Sec-WebSocket-Key:");
                if (start == request.npos) start = request.find("sec-websocket-key:");
                if (start != request.npos) {
                    start += 18;
                    while (request[start] == ' ')
                        ++start;
                    auto key = request.substr(start, request.find("\r\n", start) - start);
                    key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
                    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
                    unsigned length{};
                    EVP_Digest(key.data(), key.size(), digest.data(), &length, EVP_sha1(), nullptr);
                    const auto accept = base::EncodeBase64(std::as_bytes(std::span(digest).first(length)));
                    Server::SendAll(
                        socket,
                        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                            accept + "\r\n\r\n");
                    (void)Server::ReceiveSome(socket);
                }
                return;
            }
            Server::SendAll(socket, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                                        std::to_string(page.size()) + "\r\nConnection: close\r\n\r\n" + page);
        });
        test::host_network::RedirectHostNetwork host({"fixture.test"});
        runtime::VirtualFileSystem vfs;
        runtime::net::GuestNetworkStack network(
            vfs,
            {.mode = offline ? runtime::net::NetworkMode::disabled : runtime::net::NetworkMode::online, .host = &host});
        runtime::webview::Proxy proxy(network);
        const auto config = proxy.Configuration();
        report.Check("random_loopback", config.host.starts_with("127.") && !config.host.starts_with("127.0.0."));
        const auto auth =
            "Proxy-Authorization: Basic " + base::EncodeBase64(Data(config.username + ":" + config.password)) + "\r\n";
        auto channel = proxy.AddView();
        for (const auto port : {config.port, static_cast<std::uint16_t>(config.port == 65535 ? 80 : config.port + 1)}) {
            const auto target = config.host + ":" + std::to_string(port);
            const auto challenge = Wire(config, "CONNECT " + target + " HTTP/1.1\r\n\r\n");
            report.Check("challenge_realm_" + std::to_string(port),
                         challenge.find("realm=\"" + config.realm + "\"") != challenge.npos);
            for (const auto& request : {"CONNECT " + target + " HTTP/1.1\r\n",
                                        "GET http://" + target + "/ HTTP/1.1\r\nHost: " + target + "\r\n",
                                        "GET http://" + target + "/ws HTTP/1.1\r\nHost: " + target +
                                            "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"})
                report.Check("self_block_" + std::to_string(port) + "_" + std::to_string(request.size()),
                             Wire(config, request + auth + "\r\n").find("403 Forbidden") != std::string::npos);
        }
        report.Check("self_no_callback_or_egress", !channel->Poll() && !host.Resolutions());
        const auto directory = hal::HostUserDataDirectory().value() / "webview-selftest-profile";
        std::filesystem::create_directories(directory);
        auto storage = hal::CreateWebContentStorage(directory.string(), config);
        auto web = hal::CreateWebContent(!offline, storage, config);
        report.Check("host_engine", web != nullptr);
        web->Background(0);
        web->Configure(400, 240, 2, true, true, "OGPlay fixture", "window.seed=prompt('__ogplay_storage_seed__','');");
        std::string result, title;
        bool finished{}, failed{}, ssl_proceed = true;
        int frames{}, ssl_events{}, bridge_calls{}, intercepted{};
        std::optional<hal::WebContentFrame> frame;
        const auto drain = [&] {
            while (auto event = channel->Poll()) {
                if (event->type == "resource") {
                    ++intercepted;
                    channel->Resource(event->id, "", "", {});
                } else if (event->type == "ssl") {
                    ++ssl_events;
                    channel->Reply(event->id, ssl_proceed);
                }
            }
            while (auto event = web->Poll()) {
                if (event->type != "frame") {
                    report.writer.Append(report.events, report.writer.String(event->type + ":" + event->id + ":" +
                                                                             event->value + ":" + event->detail));
                }
                if (event->type == "bridge") {
                    ++bridge_calls;
                    web->Reply(event->id, "{\"value\":42}");
                } else if (event->type == "storage-seed")
                    web->Reply(event->id, "{}");
                else if (event->type == "resource")
                    web->Resource(event->id, "text/html", "UTF-8", Copy(page));
                else if (event->type == "script")
                    result = event->value;
                else if (event->type == "finished")
                    finished = true;
                else if (event->type == "title")
                    title = event->value;
                else if (event->type == "error")
                    failed = true;
                else if (event->type == "frame") {
                    ++frames;
                    auto next = web->TakeFrame();
                    if (next) frame = std::move(next);
                } else if (event->type == "dialog" || event->type == "beforeunload")
                    web->Reply(event->id, "");
            }
        };
        const auto until = [&](const auto& predicate, std::chrono::milliseconds timeout = 15s) {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            do {
                drain();
                if (predicate()) return true;
                std::this_thread::sleep_for(5ms);
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        };
        const auto evaluate = [&](std::string script) {
            result.clear();
            web->Script(std::move(script), "query");
            Require(until([&] { return !result.empty(); }), "script completion timeout");
            return result;
        };
        const auto url = "http://fixture.test:" + std::to_string(server.Port());
        channel->SetMainUrl(url + "/", true);
        if (offline) {
            const auto html = "<script>window.denied=0;fetch('" + url +
                              "/fetch').then(()=>{},()=>denied++);let w=new WebSocket('ws://fixture.test:" +
                              std::to_string(server.Port()) +
                              "/ws');w.onclose=()=>denied++;let i=new Image();i.onerror=()=>denied++;i.src='" + url +
                              "/image';</script>";
            web->LoadData("https://offline.invalid/", Copy(html), "text/html", "UTF-8");
            Require(until([&] { return finished; }), "offline local page timeout");
            bool denied = false;
            for (int i = 0; i < 40 && !denied; ++i) {
                denied = evaluate("window.denied") == "3";
                if (!denied) std::this_thread::sleep_for(100ms);
            }
            report.Check("offline_fetch_image_ws", denied && !server.Accepted() && !host.Resolutions());
        } else {
            web->Load(url + "/", "", {});
            report.Check("http_title_bridge",
                         until([&] { return finished && title == "fixture" && bridge_calls > 0; }));
            report.Check("synchronous_bridge", evaluate("window.bridge.value") == "42");
            report.Check("storage_seed_shim", evaluate("window.seed") == "\"{}\"");
            report.Check("density", evaluate("window.devicePixelRatio") == "2");
            report.Check("frame_size", until([&] { return frame && frame->width == 400 && frame->height == 240; }));
            report.Check("transparent_pixel", until([&] { return frame && (frame->argb.back() >> 24U) == 0; }));
            report.Check("pixel_density_mapping", frame && frame->argb[40 * 400 + 40] == 0xffff0000U);
            report.Check("dialogs",
                         evaluate("alert('alert');JSON.stringify([confirm('confirm'),prompt('prompt','default')])") ==
                             "\"[true,\\\"\\\"]\"");
            const auto cookie = [&](std::string operation, std::string value) {
                std::atomic<bool> done{};
                std::string answer;
                storage->Command(std::move(operation), url + "/", std::move(value), [&](std::string text) {
                    answer = std::move(text);
                    done = true;
                });
                Require(until([&] { return done.load(); }), "Cookie API timeout");
                return answer;
            };
            cookie("set", "api_cookie=host; Path=/; Max-Age=3600");
            report.Check("cookie_api_to_page", evaluate("document.cookie.includes('api_cookie=host')") == "true");
            evaluate("document.cookie='page_cookie=guest; Path=/; Max-Age=3600'");
            report.Check("cookie_page_to_api", cookie("get", "").find("page_cookie=guest") != std::string::npos);
            report.Check("edit", evaluate("i.focus();document.execCommand('insertText',false,'editable');i.value") ==
                                     "\"editable\"");
            evaluate("i.blur()");
            CheckTouch(report, *web, evaluate);
            CheckViewportResize(report, storage, config);
            finished = false;
            web->Load("ogfile:///android_asset/fixture.html", "", {});
            report.Check("local_guest_resource",
                         until([&] { return finished; }) && evaluate("document.title") == "\"fixture\"");
            report.Check("proxy_callback", intercepted > 0);
            evaluate("window.wsOpened=false;window.ws=new WebSocket('ws://fixture.test:" +
                     std::to_string(server.Port()) + "/ws');ws.onopen=()=>{window.wsOpened=true;ws.close()};true");
            bool ws_opened = false;
            for (int attempt = 0; attempt < 40 && !ws_opened; ++attempt) {
                ws_opened = evaluate("window.wsOpened") == "true";
                if (!ws_opened) std::this_thread::sleep_for(100ms);
            }
            report.Check("authenticated_ws", ws_opened);
            std::string tls_error;
            const auto identity = hal::CreateHostTlsIdentity("fixture.test", &tls_error);
            Server secure([&](std::intptr_t socket) { TlsServe(socket, identity); });
            const auto tls_url = "https://fixture.test:" + std::to_string(secure.Port()) + "/";
            finished = false;
            failed = false;
            channel->SetMainUrl(tls_url, true);
            web->Load(tls_url, "", {});
            report.Check("upstream_ssl_proceed", until([&] { return finished && title == "tls"; }) && ssl_events > 0);
            // A second persistent profile has its own Chromium auth cache, in the same :game process.
            web.reset();
            storage.reset();
            const auto second = directory.parent_path() / "webview-selftest-profile-second";
            std::filesystem::create_directories(second);
            storage = hal::CreateWebContentStorage(second.string(), config);
            web = hal::CreateWebContent(true, storage, config);
            report.Check("second_profile_engine", web != nullptr);
            web->Configure(400, 240, 2, true, true, "OGPlay fixture", "");
            finished = false;
            title.clear();
            channel->SetMainUrl(url + "/second", true);
            web->Load(url + "/second", "", {});
            report.Check("second_profile_http", until([&] { return finished && title == "fixture"; }));
            finished = false;
            title.clear();
            channel->SetMainUrl(tls_url, true);
            web->Load(tls_url, "", {});
            report.Check("second_profile_https", until([&] { return finished && title == "tls"; }));
            ssl_proceed = false;
            channel->ClearSslPreferences();
            finished = false;
            failed = false;
            channel->SetMainUrl(tls_url + "cancel", true);
            web->Load(tls_url + "cancel", "", {});
            report.Check("upstream_ssl_cancel", until([&] { return failed; }) && ssl_events > 1);
            web.reset();
            storage.reset();
            // Fresh auth cache + wrong password: production proxy returns 407 again.
            auto rejected = config;
            rejected.password += "-wrong";
            const auto third = directory.parent_path() / "webview-selftest-profile-rejected";
            std::filesystem::create_directories(third);
            storage = hal::CreateWebContentStorage(third.string(), rejected);
            web = hal::CreateWebContent(true, storage, rejected);
            report.Check("rejected_profile_engine", web != nullptr);
            web->Configure(400, 240, 2, true, true, "OGPlay fixture", "");
            failed = false;
            finished = false;
            title.clear();
            channel->SetMainUrl(url + "/rejected", true);
            web->Load(url + "/rejected", "", {});
            const bool error_page = until([&] { return finished && title == "Webpage not available"; });
            const auto error_text = evaluate("document.body.innerText");
            report.Check("rejected_credentials_error", error_page && (error_text.find("ERR_") != std::string::npos ||
                                                                      error_text.find("407") != std::string::npos));
        }
        report.Check("temporary_fallback", !hal::CreateWebContentStorage({}, config));
        web.reset();
        storage.reset();
        channel->Cancel();
        proxy.Stop();
        network.Stop();
        report.writer.AddBool(report.root, "finished", true);
        report.Save();
        return 0;
    } catch (const std::exception& error) {
        report.writer.AddString(report.root, "error", error.what());
        report.writer.AddBool(report.root, "finished", false);
        report.Save();
        report.logger.Write(base::LogLevel::error, "hal.webview.selftest", error.what());
        return 1;
    }
}
}  // namespace ogplay::app
