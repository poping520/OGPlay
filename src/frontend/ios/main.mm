#import <UIKit/UIKit.h>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <unistd.h>

#include "ogplay/app/diagnostic_report.h"
#include "ogplay/app/game_run.h"
#include "launcher.h"

#ifdef OGPLAY_IOS_JIT
extern "C" int csops(pid_t, unsigned int, void*, size_t);
#endif

#ifdef OGPLAY_IOS_HOST_SELFTEST
namespace ogplay::test {
void RunIosHostSelfTest(const std::filesystem::path& docs);
}
#endif

namespace {
#ifdef OGPLAY_IOS_JIT
bool JitReady() {
    constexpr uint32_t debugged = 0x10000000;
    uint32_t flags{};
    return csops(getpid(), 0, &flags, sizeof(flags)) == 0 && (flags & debugged);
}

#endif

UIWindow* Status(NSString* message) {
    static UIWindow* window;
    window = ogplay::frontend::CreateIosWindow();
    auto* controller = [UIViewController new];
    auto* label = [[UILabel alloc] initWithFrame:CGRectInset(window.bounds, 32, 32)];
    label.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    label.numberOfLines = 0;
    label.textAlignment = NSTextAlignmentCenter;
    label.text = message;
    controller.view.backgroundColor = UIColor.systemBackgroundColor;
    [controller.view addSubview:label];
    window.rootViewController = controller;
    [window makeKeyAndVisible];
    return window;
}

int RunSelectedGame(const ogplay::frontend::LaunchPlan& plan) {
#ifdef OGPLAY_IOS_JIT
    if (!JitReady()) {
        UIWindow* status = Status(@"请在 TrollStore 中选择 OGPlay → Open with JIT");
        while (!JitReady() || UIApplication.sharedApplication.applicationState != UIApplicationStateActive) {
            @autoreleasepool {
                [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:NSDate.distantFuture];
            }
        }
        status.hidden = YES;
    }
    NSLog(@"OGPlay starting game with " OGPLAY_IOS_JIT);
#else
    NSLog(@"OGPlay starting game with the FastArm interpreter");
#endif
    const std::vector<std::string_view> args(plan.argv.begin(), plan.argv.end());
    auto options = ogplay::app::ParseGameRunArgs(args);
    std::filesystem::create_directories(plan.log_path.parent_path());
    if (!ogplay::app::RotateRunLogs(plan.log_path.parent_path(), plan.kept_runs))
        NSLog(@"OGPlay could not keep the earlier run logs");
    ogplay::app::LogConfig logging;
    logging.file = plan.log_path;
    // CoreAudio owns AVAudioSession activation and interruption recovery.
    if (!SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback")) {
        throw std::runtime_error("Cannot set SDL playback audio category");
    }
    const int result = ogplay::app::RunGameInSdl(std::move(options), logging);
    NSLog(@"[P3] game exit=%d", result);
    return result;
}

int Main(int, char**) {
    @autoreleasepool {
        try {
#ifdef OGPLAY_IOS_HOST_SELFTEST
            namespace fs = std::filesystem;
            NSURL* url = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask]
                             .firstObject;
            if (!url) throw std::runtime_error("Documents directory unavailable");
            const fs::path docs(url.fileSystemRepresentation);
            ogplay::test::RunIosHostSelfTest(docs);
#endif
            std::optional<ogplay::frontend::GameExit> previous;
            NSString* gameError = nil;
            for (;;) {
                // Drain UIKit and WebKit temporaries before the next game allocates its address space.
                @autoreleasepool {
                    const auto plan = ogplay::frontend::RunIosLauncher(previous, gameError);
                    previous.reset();
                    gameError = nil;
                    try {
                        const int code = RunSelectedGame(plan);
                        previous = ogplay::frontend::GameExit{plan.package, code, plan.log_path};
                    } catch (const std::exception& error) {
                        gameError = [NSString stringWithUTF8String:error.what()] ?: @"OGPlay 启动失败";
                        NSLog(@"[P3] game error: %@", gameError);
                    }
                    SDL_ResetHint(SDL_HINT_ORIENTATIONS);
                }
            }
        } catch (const std::exception& error) {
            NSLog(@"[P3] %s", error.what());
            Status([NSString stringWithUTF8String:error.what()]);
        } catch (...) {
            Status(@"OGPlay 启动失败");
        }
        return 1;
    }
}
}  // namespace

extern "C" int OGPlayIosMain(int argc, char** argv) {
    return SDL_RunApp(argc, argv, Main, nullptr);
}
