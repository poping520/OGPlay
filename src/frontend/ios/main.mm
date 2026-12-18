#import <UIKit/UIKit.h>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <unistd.h>

#include "ogplay/app/game_run.h"

extern "C" int csops(pid_t, unsigned int, void*, size_t);

#ifdef OGPLAY_IOS_HOST_SELFTEST
namespace ogplay::test {
void RunIosHostSelfTest(const std::filesystem::path& docs);
}
#endif

namespace {
bool JitReady() {
    constexpr uint32_t debugged = 0x10000000;
    uint32_t flags{};
    return csops(getpid(), 0, &flags, sizeof(flags)) == 0 && (flags & debugged);
}

UIWindow* Status(NSString* message) {
    static UIWindow* window;
    window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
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

int Main(int, char**) {
    @autoreleasepool {
        if (!JitReady()) {
            UIWindow* status = Status(@"请在 TrollStore 中选择 OGPlay → Open with JIT");
            while (!JitReady() || UIApplication.sharedApplication.applicationState != UIApplicationStateActive) {
                @autoreleasepool {
                    [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:NSDate.distantFuture];
                }
            }
            status.hidden = YES;
        }
        try {
            namespace fs = std::filesystem;
            NSURL* url = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask]
                             .firstObject;
            if (!url) throw std::runtime_error("Documents directory unavailable");
            const fs::path docs(url.fileSystemRepresentation);
            ogplay::app::GameRunOptions options;
#ifdef OGPLAY_IOS_HOST_SELFTEST
            ogplay::test::RunIosHostSelfTest(docs);
#endif
            options.apk_path = docs / "ogplay-test.apk";
            if (!fs::is_regular_file(options.apk_path)) {
                options.apk_path = docs / "ogplay-sweetshop.apk";
                const fs::path bundle(NSBundle.mainBundle.bundlePath.fileSystemRepresentation);
                fs::copy_file(bundle / "data/demos/ogplay-sweetshop.apk", options.apk_path,
                              fs::copy_options::skip_existing);
            }
            options.sandbox_directory = docs / "sandbox";
            options.run_report = docs / "last-run.json";
            ogplay::app::LogConfig logging;
            logging.file = docs / "last-run.log";
            // CoreAudio owns AVAudioSession activation and interruption recovery.
            if (!SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback")) {
                throw std::runtime_error("Cannot set SDL playback audio category");
            }
            NSLog(@"[P2] jit=READY starting game");
            const int result = ogplay::app::RunGameInSdl(std::move(options), logging);
            NSLog(@"[P2] game exit=%d", result);
            if (result == 0) std::exit(0);
            Status(@"游戏启动失败，请查看 Documents/last-run.log");
            return result;
        } catch (const std::exception& error) {
            NSLog(@"[P2] %s", error.what());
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
