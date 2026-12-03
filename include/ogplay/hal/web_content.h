#pragma once

#include <cstddef>
#include <cstdint>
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

class WebContent {
public:
    virtual ~WebContent() = default;
    virtual void Load(std::string url, std::string headers, std::optional<std::vector<std::byte>> post) = 0;
    virtual void LoadData(std::string base_url, std::vector<std::byte> data, std::string mime,
                          std::string encoding) = 0;
    virtual void Script(std::string source, std::string id) = 0;
    virtual void Configure(int width, int height, float density, bool visible, bool javascript, std::string user_agent,
                           std::string document_script) = 0;
    virtual void Stop() = 0;
    virtual void Pointer(int action, float x, float y) = 0;
    virtual void Focus(bool focused) = 0;
    virtual void NavigationDecision(std::string id, bool allow) = 0;
    virtual void Resource(std::string id, std::string mime, std::string encoding,
                          std::optional<std::vector<std::byte>> data) = 0;
    virtual std::optional<WebContentEvent> Poll() = 0;
    virtual std::optional<WebContentFrame> TakeFrame() = 0;
};

// Null when unavailable. No platform handles cross this API. Local schemes
// ogfile/ogcontent are resolved exclusively by Resource(), never by the OS FS.
[[nodiscard]] std::unique_ptr<WebContent> CreateWebContent(bool network_allowed);
void PumpWebContentEvents();
}  // namespace ogplay::hal
