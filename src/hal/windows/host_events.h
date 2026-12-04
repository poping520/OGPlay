#pragma once

namespace ogplay::hal {

// Private WebContent queue seam; draining is only allowed on the UI thread outside callbacks.
[[nodiscard]] bool CanServiceWebContentEvents();
void DrainWebContentUi();
void WakeWebContentUi() noexcept;

}  // namespace ogplay::hal
