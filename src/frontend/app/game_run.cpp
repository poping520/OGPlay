#include "ogplay/app/game_run.h"
#include "ogplay/app/diagnostics.h"
#include "runtime_failure.h"
#include "ogplay/app/library.h"
#include "ogplay/base/logger.h"
#include "../game/run_game.h"
#include <memory>
#include <exception>
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
namespace ogplay::app {
std::string DescribeUnhandledException(std::exception_ptr failure) {
    return detail::DescribeRuntimeFailure(failure);
}

static int RunGameImpl(GameRunOptions options, const LogConfig& config, bool in_sdl) {
    ValidateGameRunOptions(options);
    std::optional<RunningLease> running;
    if (options.library_root && options.installation_id) running.emplace(*options.library_root, *options.installation_id);
    base::Logger logger;
    if (config.stderr_enabled)
        logger.AddSink(std::make_shared<base::ConsoleSink>(stderr), static_cast<base::LogLevel>(config.console_level));
    if (config.file) logger.AddSink(std::make_shared<base::FileSink>(*config.file));
    struct Invocation {
        GameRunOptions options;
        base::Logger& logger;
        bool status_to_stderr;
        std::exception_ptr error;
    };
    Invocation invocation{std::move(options), logger, config.status_to_stderr, {}};
    // SDL's C callback must never carry a C++ exception.
    static thread_local Invocation* active{};
    if (active) throw std::logic_error("recursive game host invocation");
    active = &invocation;
    const auto callback = +[](int, char**) -> int {
        try { return frontend::RunGame(std::move(active->options), active->logger, active->status_to_stderr); }
        catch (...) { active->error = std::current_exception(); return 1; }
    };
    char name[] = "ogplay";
    char* argv[]{name, nullptr};
    const int result = in_sdl ? callback(1, argv) : SDL_RunApp(1, argv, callback, nullptr);
    active = nullptr;
    if (invocation.error) detail::RethrowRuntimeFailure(invocation.error);
    return result;
}

int RunGameInSdl(GameRunOptions options, const LogConfig& config) {
    return RunGameImpl(std::move(options), config, true);
}

int RunGame(GameRunOptions options, const LogConfig& config) {
    return RunGameImpl(std::move(options), config, false);
}
}
