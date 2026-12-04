#include <android/log.h>

#include <exception>
#include <string_view>
#include <vector>

#include "ogplay/app/game_run.h"
#ifdef OGPLAY_ANDROID_WEBVIEW_SELFTEST
#include "ogplay/app/export.h"

namespace ogplay::app {
OGPLAYCORE_API int RunAndroidWebViewSelfTest(std::string_view mode);
}
#endif

namespace {

constexpr const char* kLogTag = "OGPlay";

}  // namespace

// SDLActivity resolves this symbol by name and enters it on the SDL thread.
extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char* argv[]) {
    try {
        const std::vector<std::string_view> args(argv + 1, argv + argc);
#ifdef OGPLAY_ANDROID_WEBVIEW_SELFTEST
        if (args.size() == 1 && args.front().starts_with("--webview-selftest="))
            return ogplay::app::RunAndroidWebViewSelfTest(args.front().substr(19));
#endif
        auto options = ogplay::app::ParseGameRunArgs(args);
        ogplay::app::LogConfig logging;
        if (options.diagnostics_enabled && options.run_report) {
            std::filesystem::create_directories(options.run_report->parent_path());
            logging.file = options.run_report->parent_path() / "last-run.log";
        }
        return ogplay::app::RunGame(std::move(options), logging);
    } catch (const std::exception& error) {
        __android_log_write(ANDROID_LOG_ERROR, kLogTag, error.what());
    } catch (...) {
        __android_log_write(ANDROID_LOG_ERROR, kLogTag, "unknown application failure");
    }
    return 1;
}
