#pragma once

namespace ogplay::hal::android {

// GameActivity.showLibrary: the launcher's task comes forward as from its home screen icon while the game keeps
// running. Best effort: a failure leaves the player in the game. Defined only in Android builds.
void ShowLauncherTask() noexcept;

}  // namespace ogplay::hal::android
