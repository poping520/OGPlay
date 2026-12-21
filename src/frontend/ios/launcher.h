#pragma once
#include "frontend/gui/launch.h"

@class UIWindow, NSString;

namespace ogplay::frontend {
[[nodiscard]] UIWindow* CreateIosWindow();
[[nodiscard]] LaunchPlan RunIosLauncher(const std::optional<GameExit>& previous, NSString* gameError);
}  // namespace ogplay::frontend
