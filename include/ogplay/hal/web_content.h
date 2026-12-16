#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ogplay::hal {
// Thread-safe asynchronous document content, independent of any window shell.
struct WebContentEvent final {
    std::string type, id, value, detail;
};

struct WebContentFrame final {
    int width{}, height{};
    std::vector<std::uint32_t> argb;
};

enum class WebTouchPhase { down, move, up, cancel };

struct WebTouchPoint final {
    int id{};
    float x{}, y{}, pressure{};
};

struct WebTouchEvent final {
    WebTouchPhase phase{};
    std::size_t changed_index{};        // Down/up only. The lifted point is still in points.
    std::int64_t elapsed_ms{};          // Relative to the first down.
    std::vector<WebTouchPoint> points;  // View-local physical pixels.
};

class WebContentStorage {
public:
    virtual ~WebContentStorage() = default;
    // Commands complete on the host UI queue; callers must not wait there.
    virtual void Command(std::string operation, std::string url, std::string value,
                         std::function<void(std::string)> complete) = 0;
};

[[nodiscard]] std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string sandbox_directory);

class WebContent {
public:
    virtual ~WebContent() = default;
    virtual void Load(std::string url, std::string headers, std::optional<std::vector<std::byte>> post) = 0;
    virtual void LoadData(std::string base_url, std::vector<std::byte> data, std::string mime,
                          std::string encoding) = 0;
    virtual void Script(std::string source, std::string id) = 0;
    virtual void Configure(int width, int height, float density, bool visible, bool javascript, std::string user_agent,
                           std::string document_script) = 0;
    virtual void AdoptWindow(WebContent& opener, std::string id) = 0;
    virtual void Pause(bool paused) = 0;
    virtual void DataCommand(std::string command, std::string id) = 0;
    virtual void Background(std::uint32_t argb) = 0;
    virtual void Stop() = 0;
    virtual std::string SessionState() = 0;
    virtual void RestoreSession(std::string state) = 0;
    virtual void Navigate(int steps) = 0;
    // Notification only: the callback must enqueue work, never enter a guest VM.
    virtual void SetEventWake(std::function<void()> wake) = 0;
    virtual void Reply(std::string id, std::optional<std::string> value) = 0;

    // Fixed for this content's lifetime. Submit samples in chronological order.
    virtual bool SupportsTouch() const { return false; }

    virtual void Touch(const WebTouchEvent&) {}
    virtual void Pointer(int action, float x, float y) = 0;
    virtual void Focus(bool focused) = 0;
    virtual void NavigationDecision(std::string id, bool allow) = 0;
    virtual void Resource(std::string id, std::string mime, std::string encoding,
                          std::optional<std::vector<std::byte>> data) = 0;
    virtual std::optional<WebContentEvent> Poll() = 0;
    virtual std::optional<WebContentFrame> TakeFrame() = 0;
    virtual void RecycleFrame(WebContentFrame frame) = 0;
};

struct WebContentProxy final {
    std::uint16_t port{};
    std::string username, password;
    std::vector<std::byte> certificate;
    std::string host{"127.0.0.1"};
    std::string realm{};

    struct Hooks {
        std::function<void(std::string, std::function<void(bool)>)> prepare;
        std::function<void(std::function<void()>)> reauthenticate;
    };

    // Installation replaces both callbacks for this proxy, not for an individual view.
    std::function<void(Hooks)> install{};
    std::function<std::uint64_t()> authenticatedLoads{};
};

// Windows environment arguments are immutable; storage must receive the same
// proxy identity before its CookieManager can initialize an environment.
[[nodiscard]] std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string sandbox_directory,
                                                                         WebContentProxy proxy);

[[nodiscard]] bool WebContentProxySupported();

// Null when unavailable. No platform handles cross this API. Local schemes
// ogfile/ogcontent are resolved exclusively by Resource(), never by the OS FS.
[[nodiscard]] std::unique_ptr<WebContent>
CreateWebContent(bool network_allowed, std::shared_ptr<WebContentStorage> storage = {}, WebContentProxy proxy = {});
void PumpWebContentEvents();
}  // namespace ogplay::hal
