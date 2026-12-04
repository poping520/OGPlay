#include "ogplay/hal/web_content.h"
#if !defined(__APPLE__) && !defined(_WIN32) && !defined(__ANDROID__)
namespace ogplay::hal {
std::unique_ptr<WebContent> CreateWebContent(bool, std::shared_ptr<WebContentStorage>, WebContentProxy) {
    return {};
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string) {
    return {};
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string, WebContentProxy) {
    return {};
}

bool WebContentProxySupported() {
    return false;
}

void PumpWebContentEvents() {}
}  // namespace ogplay::hal
#endif
