#pragma once

#include "ogplay/hal/web_content.h"
#include <windows.h>
#include <WebView2.h>

namespace ogplay::hal::windows {
// UI-thread lifetime/control; delivery carries owned pixels only and may run
// on the capture thread. No VM, SDL or WebView calls in delivery.
class WebContentCapture {
public:
    virtual ~WebContentCapture() = default;
    virtual void Resize(int width, int height) = 0;
    virtual void SetVisible(bool visible) = 0;
    virtual void Recycle(WebContentFrame frame) = 0;
};

std::unique_ptr<WebContentCapture> CreateWebContentCapture(HWND carrier, ICoreWebView2CompositionController* controller,
                                                           std::function<void(WebContentFrame)> deliver);
}  // namespace ogplay::hal::windows
