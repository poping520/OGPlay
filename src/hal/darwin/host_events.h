#pragma once

namespace ogplay::hal {

// Only live offscreen WebKit instances need main-queue service between SDL event pumps.
[[nodiscard]] bool HasActiveWebContent() noexcept;

}  // namespace ogplay::hal
