#pragma once

#include "ogplay/hal/window_input.h"

namespace ogplay::hal::android {

enum class CloseAnswer { cancel, confirm, library };

// GameActivity.confirmClose: the launcher-styled dialog over the game. Blocks the SDL thread until the player answers;
// throws when the dialog cannot be shown. Defined only in Android builds.
[[nodiscard]] CloseAnswer ShowCloseDialog(const CloseConfirmation& text);

}  // namespace ogplay::hal::android
