// Standalone benchmark app: runs once at launch, shows the report, mirrors it to stdout and Documents/report.txt.
#import <UIKit/UIKit.h>

#include "bench.h"

#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdio>
#include <thread>

namespace {

int argument_count;
char** argument_values;

bool DebuggerAttached() {
    int name[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    kinfo_proc info{};
    size_t size = sizeof(info);
    return sysctl(name, 4, &info, &size, nullptr, 0) == 0 && (info.kp_proc.p_flag & P_TRACED) != 0;
}

}  // namespace

@interface BenchAppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic, strong) UITextView* text;
@property(nonatomic, strong) NSMutableString* report;
@end

@implementation BenchAppDelegate

- (void)append:(NSString*)line {
    std::fputs([line stringByAppendingString:@"\n"].UTF8String, stdout);
    std::fflush(stdout);
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.report appendFormat:@"%@\n", line];
        self.text.text = self.report;
        NSURL* documents =
            [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
        [self.report writeToURL:[documents URLByAppendingPathComponent:@"report.txt"]
                     atomically:YES
                       encoding:NSUTF8StringEncoding
                          error:nil];
    });
}

- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    application.idleTimerDisabled = YES;
    self.report = [NSMutableString string];
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController* controller = [UIViewController new];
    self.text = [[UITextView alloc] initWithFrame:self.window.bounds];
    self.text.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.text.editable = NO;
    self.text.font = [UIFont monospacedSystemFontOfSize:7 weight:UIFontWeightRegular];
    controller.view = self.text;
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];

    std::thread([self] {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        char machine[64] = {};
        size_t size = sizeof(machine);
        sysctlbyname("hw.machine", machine, &size, nullptr, 0);
        const auto state = static_cast<long>(NSProcessInfo.processInfo.thermalState);
        [self append:[NSString stringWithFormat:@"%s iOS %@, debugger %s, low power %s, thermal state %ld", machine,
                                                UIDevice.currentDevice.systemVersion, DebuggerAttached() ? "yes" : "no",
                                                NSProcessInfo.processInfo.lowPowerModeEnabled ? "on" : "off", state]];
        const bool ok = fastarm::bench::Run(fastarm::bench::ParseOptions(argument_count, argument_values),
                                            [self](const std::string& line) { [self append:@(line.c_str())]; });
        [self append:[NSString stringWithFormat:@"done: %s, thermal state %ld", ok ? "ok" : "failed",
                                                static_cast<long>(NSProcessInfo.processInfo.thermalState)]];
    }).detach();
    return YES;
}

@end

int main(int argc, char** argv) {
    argument_count = argc;
    argument_values = argv;
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([BenchAppDelegate class]));
    }
}
