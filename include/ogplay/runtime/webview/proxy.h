#pragma once
#include "ogplay/hal/web_content.h"
#include <memory>
#include <span>
#include <string_view>

namespace ogplay::runtime::net {
class GuestNetworkStack;
}

namespace ogplay::runtime::webview {
// A channel contains only host values. Its wake callback must enqueue work.
class ProxyView {
public:
    ~ProxyView();
    void SetWake(std::function<void()> wake);
    void SetMainUrl(std::string url, bool navigation = false);
    std::optional<hal::WebContentEvent> Poll();
    void Resource(std::string id, std::string mime, std::string encoding, std::optional<std::vector<std::byte>> data,
                  bool streamed = false);
    void Reply(std::string id, bool proceed);
    void Cancel();
    void ClearSslPreferences();
    struct State;
    std::shared_ptr<State> state;
};

class Proxy {
public:
    explicit Proxy(net::GuestNetworkStack& network);
    ~Proxy();
    hal::WebContentProxy Configuration() const;
    std::shared_ptr<ProxyView> AddView();
    void Stop();
    struct Core;

private:
    std::shared_ptr<Core> core_;
};

// Pure deterministic routing, shared by production and regression tests.
std::size_t SelectView(std::span<const std::string> main_urls, std::string_view url, std::string_view referer,
                       std::string_view origin, bool* ambiguous);
}  // namespace ogplay::runtime::webview
