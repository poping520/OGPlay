#pragma once
#include "ogplay/app/game_run.h"

namespace ogplay::base {
class Logger;
}
namespace ogplay::frontend {
using GameRunOptions = app::GameRunOptions;
int RunGame(GameRunOptions options, base::Logger& logger, bool status_to_stderr = false);
}
