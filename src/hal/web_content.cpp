#include "ogplay/hal/web_content.h"
#if !defined(__APPLE__)
namespace ogplay::hal {
std::unique_ptr<WebContent> CreateWebContent(bool, std::shared_ptr<WebContentStorage>) {
    return {};
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string) {
    return {};
}

void PumpWebContentEvents() {}
}  // namespace ogplay::hal
#endif
