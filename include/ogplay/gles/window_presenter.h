#pragma once

#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/hal/native_window.h"
#include "ogplay/hal/window_input.h"
#include <memory>
#include <vector>

namespace ogplay::gles {
struct PresentationOverlay {
    hal::DisplayRect area;
    std::vector<std::uint8_t> rgba8;  // top-left, premultiplied, transparent background
    std::uint64_t generation{};
};

// An unshared host context on the guest GL thread. No presenter object belongs
// to a guest context or share group, including shader/program names.
class WindowPresenter final : public std::enable_shared_from_this<WindowPresenter> {
public:
    static std::shared_ptr<WindowPresenter> Create(std::shared_ptr<EglDisplayResources> display,
                                                   std::shared_ptr<hal::NativeWindow> window,
                                                   std::function<void()> did_present = {});
    ~WindowPresenter();
    bool Present(const std::shared_ptr<EglSurfaceResources>& source, const PresentationOverlay& overlay);
    void Retire() noexcept;

private:
    struct Impl;
    explicit WindowPresenter(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
}  // namespace ogplay::gles
