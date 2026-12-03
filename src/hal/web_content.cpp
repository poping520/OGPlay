#include "ogplay/hal/web_content.h"
#if !defined(__APPLE__)
namespace ogplay::hal {
std::unique_ptr<WebContent> CreateWebContent(bool) {
    return {};
}

void PumpWebContentEvents() {}
}  // namespace ogplay::hal
#endif
