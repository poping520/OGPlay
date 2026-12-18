// Opt-in device checks. No guest VM, network connection or persistent web profile.
#include "ogplay/base/logger.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_tls.h"
#include "ogplay/hal/motion_sensors.h"
#include "ogplay/hal/web_content.h"

#include <SDL3/SDL.h>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace ogplay::test {
namespace {
void Require(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

void CheckTls() {
    constexpr auto name = "fixture.invalid";
    std::string error;
    const auto identity = hal::CreateHostTlsIdentity(name, &error);
    auto server = hal::CreateHostTlsServerSession(identity, &error);
    auto client = hal::CreateHostTlsSession(name, &error);
    Require(server && client, "session setup");
    const auto step = [](auto& from, auto& to) {
        const auto status = from.Handshake();
        Require(status != hal::kHostTlsFailed, "handshake");
        const auto bytes = from.PullWire(65536);
        if (!bytes.empty()) to.PushWire(bytes);
        return status == hal::kHostTlsOk;
    };
    for (int n = 0; n < 16; ++n) {
        const bool ready = step(*client, *server);
        if (!step(*server, *client) || !ready) continue;
        const auto chain = client->PeerChain();
        Require(chain.size() == 1 && chain.front() == identity.certificate &&
                    hal::HostTlsCertificateMatchesName(chain.front(), name),
                "peer identity");
        const auto result = hal::VerifyServerChainWithHostRoots(chain, false);
        Require(!result.trusted && !result.reason.empty() && result.reason.find("unavailable") == std::string::npos,
                "SecTrust must reject the ephemeral self-signed certificate");
        return;
    }
    throw std::runtime_error("incomplete handshake");
}

template <class F>
bool Until(std::uint64_t budget_ns, F ready) {
    const auto deadline = hal::Clock::SteadyTimestampNs() + budget_ns;
    do {
        SDL_PumpEvents();
        hal::PumpWebContentEvents();
        if (ready()) return true;
        hal::WaitHostEvents(4'000'000);
    } while (hal::Clock::SteadyTimestampNs() < deadline);
    return false;
}

void CheckSensors() {
    base::Logger logger;
    auto sensors = hal::CreateMotionSensors(logger);
    sensors->SetNeeded(true);
    sensors->Pump(true);
    const auto ready = [&] {
        const auto snapshot = sensors->Snapshot();
        for (auto type : {1U, 4U}) {
            const auto& sample = snapshot.samples[type];
            if (!sample.available || !sample.ready) return false;
            for (const auto value : sample.values)
                Require(std::isfinite(value), "invalid sample");
        }
        return true;
    };
    Require(Until(2'000'000'000, ready), "no accelerometer or gyro sample");
    sensors->Pump(false);
    Require(!ready(), "stale sample after pause");
    sensors->Pump(true);
    Require(Until(2'000'000'000, ready), "no sample after resume");
}

void CheckWeb() {
    auto web = hal::CreateWebContent(false);
    Require(bool(web), "create");
    web->Configure(160, 96, 1, true, true, "OGPlay fixture", "");
    constexpr std::string_view page =
        R"(<meta name="viewport" content="width=device-width,initial-scale=1"><style>html,body{margin:0;height:100%;background:#00ff00}</style><body onclick="document.title='tap'"></body>)";
    const auto bytes = std::as_bytes(std::span(page.data(), page.size()));
    web->LoadData("https://fixture.invalid/", {bytes.begin(), bytes.end()}, "text/html", "UTF-8");
    bool finished{}, green{};
    const bool loaded = Until(10'000'000'000, [&] {
        while (auto event = web->Poll()) {
            if (event->type == "navigation") web->NavigationDecision(event->id, true);
            if (event->type == "error" || event->type == "unavailable") throw std::runtime_error("offline load");
            if (event->type == "finished") finished = true;
        }
        if (auto frame = web->TakeFrame()) {
            green = frame->width == 160 && frame->height == 96 && frame->argb.size() == 160 * 96 &&
                    frame->argb[48 * 160 + 80] == 0xff00ff00U;
            web->RecycleFrame(std::move(*frame));
        }
        return finished && green;
    });
    Require(loaded, finished ? "snapshot" : "load timeout");
    const auto evaluate = [&](std::string script) {
        std::string result;
        web->Script(std::move(script), "query");
        Require(Until(3'000'000'000,
                      [&] {
                          while (auto event = web->Poll()) {
                              if (event->type == "script" && event->id == "query") {
                                  result = event->value;
                                  return true;
                              }
                          }
                          return false;
                      }),
                "script timeout");
        return result;
    };
    Require(evaluate("1+2") == "3", "script result");
    web->Pointer(0, 80, 48);
    web->Pointer(1, 80, 48);
    const auto title = evaluate("document.title");
    if (title != "\"tap\"") {
        const auto hit =
            evaluate("[innerWidth,innerHeight,visualViewport.width,visualViewport.height,"
                     "document.elementFromPoint(visualViewport.width/2,visualViewport.height/2)?.tagName]");
        throw std::runtime_error("tap " + title + " viewport " + hit);
    }
}
}  // namespace

void RunIosHostSelfTest(const std::filesystem::path& docs) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) throw std::runtime_error(SDL_GetError());
    auto* window = SDL_CreateWindow("OGPlay", 320, 480, SDL_WINDOW_FULLSCREEN);
    if (!window) throw std::runtime_error(SDL_GetError());
    std::string result;
    const auto check = [&](std::string name, auto run) {
        try {
            run();
            result += name + " PASS\n";
        } catch (const std::exception& error) {
            result += name + " FAIL " + error.what() + "\n";
        }
    };
    check("TLS", CheckTls);
    check("CoreMotion", CheckSensors);
    check("WKWebView", CheckWeb);
    std::ofstream(docs / "ios-selftest.txt") << result;
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "OGPlay P2", result.c_str(), window);
    SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
}  // namespace ogplay::test
