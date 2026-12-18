#import <UIKit/UIKit.h>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <array>
#include <vector>
#include "probe_memory.h"

// Read-only status query exported by libSystem on iOS.
extern "C" int csops(pid_t pid, unsigned int operation, void* data, size_t size);

namespace {
constexpr size_t MiB = 1024 * 1024;
UITextView* output;
NSFileHandle* logFile;

void Log(NSString* line) {
    NSLog(@"[P0] %@", line);
    NSString* record = [line stringByAppendingString:@"\n"];
    NSError* error = nil;
    if (![logFile writeData:[record dataUsingEncoding:NSUTF8StringEncoding] error:&error] ||
        ![logFile synchronizeAndReturnError:&error]) {
        record = [NSString stringWithFormat:@"Log unavailable: %@\n%@", error, record];
    }
    output.text = [output.text stringByAppendingString:record];
    [output scrollRangeToVisible:NSMakeRange(output.text.length, 0)];
}

UIButton* jitRequest;
UIStackView* jitModes;

bool CheckJit(NSString* reason) {
    constexpr unsigned status = 0;             // CS_OPS_STATUS
    constexpr uint32_t debugged = 0x10000000;  // CS_DEBUGGED
    uint32_t flags{};
    const int error = csops(getpid(), status, &flags, sizeof(flags)) == 0 ? 0 : errno;
    const bool ready = !error && (flags & debugged);
    for (UIButton* button in jitModes.arrangedSubviews) {
        button.enabled = ready;
        button.alpha = ready ? 1 : 0.5;
    }
    [jitRequest setTitle:ready ? @"JIT 已就绪 · 重新检测" : @"向 TrollStore 请求 JIT" forState:UIControlStateNormal];
    Log([NSString stringWithFormat:@"jit_status=%@ check=%@ errno=%d",
                                   error   ? @"ERROR"
                                   : ready ? @"READY"
                                           : @"UNAVAILABLE",
                                   reason, error]);
    return ready;
}

void RequestJit() {
    if (CheckJit(@"request")) return;
    NSURLComponents* request = [NSURLComponents componentsWithString:@"apple-magnifier://enable-jit"];
    request.queryItems = @[ [NSURLQueryItem queryItemWithName:@"bundle-id"
                                                        value:NSBundle.mainBundle.bundleIdentifier] ];
    Log(@"正在请求 JIT，返回应用后将重新检测。");
    [UIApplication.sharedApplication openURL:request.URL
        options:@{}
        completionHandler:^(BOOL opened) {
            if (!opened) {
                Log(@"无法打开请求。请在 TrollStore 中选择 Open with JIT。");
            }
        }];
}

struct Program final : Dynarmic::A32::UserCallbacks {
    bool unexpected{};

    std::optional<uint32_t> MemoryReadCode(uint32_t pc) override {
        if (pc >= 0x1000 && pc < 0x1040 && pc % 4 == 0) {
            return 0xe280002a;  // ADD r0, r0, #42
        }
        unexpected = true;
        return std::nullopt;
    }

    uint8_t MemoryRead8(uint32_t) override {
        unexpected = true;
        return 0;
    }

    uint16_t MemoryRead16(uint32_t) override {
        unexpected = true;
        return 0;
    }

    uint32_t MemoryRead32(uint32_t) override {
        unexpected = true;
        return 0;
    }

    uint64_t MemoryRead64(uint32_t) override {
        unexpected = true;
        return 0;
    }

    void MemoryWrite8(uint32_t, uint8_t) override { unexpected = true; }

    void MemoryWrite16(uint32_t, uint16_t) override { unexpected = true; }

    void MemoryWrite32(uint32_t, uint32_t) override { unexpected = true; }

    void MemoryWrite64(uint32_t, uint64_t) override { unexpected = true; }

    void InterpreterFallback(uint32_t, size_t) override { unexpected = true; }

    void CallSVC(uint32_t) override { unexpected = true; }

    void ExceptionRaised(uint32_t, Dynarmic::A32::Exception) override { unexpected = true; }

    void AddTicks(uint64_t) override {}

    uint64_t GetTicksRemaining() override { return 1; }
};

void RunJit(ios_probe::Mode mode, NSString* name) {
    if (!CheckJit(@"before_run")) return;
    Log([NSString stringWithFormat:@"jit=%@ begin cache_mib=64", name]);
    ios_probe::mode = mode;
    try {
        Program program;
        Dynarmic::A32::UserConfig config{};
        config.callbacks = &program;
        config.code_cache_size = 64 * MiB;
        Dynarmic::A32::Jit jit(config);
        jit.SetCpsr(0x10);
        jit.Regs()[0] = 0;
        jit.Regs()[15] = 0x1000;
        Log([NSString stringWithFormat:@"jit=%@ prelude=ready", name]);
        for (unsigned step = 1; step <= 16; step++) {
            ios_probe::compile_ns = 0;
            const auto halt = jit.Step();
            const bool ok = halt == Dynarmic::HaltReason::Step && !program.unexpected && jit.Regs()[0] == step * 42 &&
                            jit.Regs()[15] == 0x1000 + step * 4 && ios_probe::compile_ns > 0;
            Log([NSString stringWithFormat:@"jit=%@ step=%u r0=%u pc=%x halt=%x compile_ns=%llu %@", name, step,
                                           jit.Regs()[0], jit.Regs()[15], static_cast<unsigned>(halt),
                                           ios_probe::compile_ns, ok ? @"PASS" : @"FAIL"]);
            if (!ok) return;
        }
    } catch (const std::exception& e) {
        Log([NSString stringWithFormat:@"jit=%@ FAIL %s", name, e.what()]);
    }
}

struct Graphics {
    SDL_MetalView view{};
    EGLDisplay display{};
    EGLContext context{};
    EGLSurface surface{};

    bool Open(SDL_Window* window) {
        view = SDL_Metal_CreateView(window);
        if (!view) return false;
        const EGLint platform[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
        display = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, nullptr, platform);
        if (!display || !eglInitialize(display, nullptr, nullptr)) return false;
        const EGLint attrs[] = {EGL_SURFACE_TYPE,
                                EGL_WINDOW_BIT,
                                EGL_RENDERABLE_TYPE,
                                EGL_OPENGL_ES2_BIT,
                                EGL_RED_SIZE,
                                8,
                                EGL_GREEN_SIZE,
                                8,
                                EGL_BLUE_SIZE,
                                8,
                                EGL_NONE};
        EGLConfig cfg{};
        EGLint count{};
        if (!eglChooseConfig(display, attrs, &cfg, 1, &count) || !count) return false;
        const EGLint client[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        context = eglCreateContext(display, cfg, EGL_NO_CONTEXT, client);
        surface = eglCreateWindowSurface(display, cfg, SDL_Metal_GetLayer(view), nullptr);
        return context && surface && eglMakeCurrent(display, surface, surface, context);
    }

    void Present() {
        glClearColor(0, 0.5f, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        GLubyte rgba[4]{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        const auto* renderer = glGetString(GL_RENDERER);
        const auto error = glGetError();
        const bool swapped = eglSwapBuffers(display, surface);
        const bool ok = renderer && strstr(reinterpret_cast<const char*>(renderer), "Metal") && !error && swapped &&
                        rgba[0] == 0 && abs(rgba[1] - 128) <= 1 && rgba[2] == 255;
        Log([NSString stringWithFormat:@"metal=%@ rgb=%u,%u,%u gl=%x swap=%d egl=%x renderer=%s",
                                       ok ? @"PASS" : @"FAIL", rgba[0], rgba[1], rgba[2], error, swapped, eglGetError(),
                                       renderer ? reinterpret_cast<const char*>(renderer) : "none"]);
    }

    void Close() {
        if (display) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (surface) eglDestroySurface(display, surface);
            if (context) eglDestroyContext(display, context);
            eglTerminate(display);
        }
        if (view) SDL_Metal_DestroyView(view);
    }
} graphics;

struct Memory {
    void* guest{MAP_FAILED};
    std::vector<void*> caches;
    std::vector<void*> pressure;
    static constexpr size_t chunk = 16 * MiB;
    bool active{};

    void Reserve() {
        guest = mmap(nullptr, 4096 * MiB, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (guest == MAP_FAILED) {
            Log([NSString stringWithFormat:@"reserve_gib=4 FAIL errno=%d", errno]);
            return;
        }
        for (int i = 0; i < 16; i++) {
            void* p = mmap(nullptr, 64 * MiB, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED) break;
            caches.push_back(p);
        }
        Log([NSString stringWithFormat:@"reserve_gib=4 PASS caches_64mib=%zu %@", caches.size(),
                                       caches.size() == 16 ? @"PASS" : @"FAIL"]);
    }

    void Stop() {
        active = false;
        for (auto p : pressure)
            munmap(p, chunk);
        pressure.clear();
        Log(@"pressure=stopped");
    }

    void Advance() {
        void* p = mmap(nullptr, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            Log([NSString stringWithFormat:@"pressure=mmap_failed errno=%d", errno]);
            Stop();
            return;
        }
        pressure.push_back(p);
        arc4random_buf(p, chunk);
        task_vm_info_data_t info{};
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        const auto result = task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count);
        if (result != KERN_SUCCESS) {
            Log([NSString stringWithFormat:@"task_info=FAIL kr=%d", result]);
            Stop();
            return;
        }
        Log([NSString stringWithFormat:@"dirty_mib=%zu footprint_mib=%llu", pressure.size() * chunk / MiB,
                                       info.phys_footprint / MiB]);
    }

    void Close() {
        if (active) Stop();
        for (auto p : caches)
            munmap(p, 64 * MiB);
        if (guest != MAP_FAILED) munmap(guest, 4096 * MiB);
    }
} memory;

UIButton* Button(NSString* title, void (^handler)()) {
    UIButton* button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setTitle:title forState:UIControlStateNormal];
    button.tintColor = UIColor.whiteColor;
    button.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.9];
    button.layer.cornerRadius = 8;
    [button addAction:[UIAction actionWithHandler:^(UIAction*) {
                handler();
            }]
        forControlEvents:UIControlEventTouchUpInside];
    [button.heightAnchor constraintEqualToConstant:44].active = YES;
    return button;
}

void Controls(UIWindow* window) {
    output = [UITextView new];
    output.editable = NO;
    output.textColor = UIColor.whiteColor;
    output.backgroundColor = [UIColor colorWithWhite:0.04 alpha:0.85];
    output.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
    jitRequest = Button(@"检测 JIT", ^{
        if (!memory.active) RequestJit();
    });
    jitModes = [UIStackView new];
    jitModes.distribution = UIStackViewDistributionFillEqually;
    jitModes.spacing = 6;
    NSArray* names = @[ @"mprotect", @"Dual", @"MAP_JIT" ];
    for (NSUInteger i = 0; i < names.count; i++) {
        [jitModes addArrangedSubview:Button(names[i], ^{
                      if (!memory.active) RunJit(static_cast<ios_probe::Mode>(i), names[i]);
                  })];
    }
    UIButton* stress = Button(@"内存加压 / 停止", ^{
        if (memory.active) {
            memory.Stop();
            return;
        }
        UIAlertController* alert = [UIAlertController
            alertControllerWithTitle:@"启动内存加压？"
                             message:@"每次写入 16 MiB，直到手动停止或系统终止应用。请先保存其他应用的工作。"
                      preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
        [alert addAction:[UIAlertAction actionWithTitle:@"开始"
                                                  style:UIAlertActionStyleDestructive
                                                handler:^(UIAlertAction*) {
                                                    Log(@"pressure=begin");
                                                    memory.active = true;
                                                }]];
        [window.rootViewController presentViewController:alert animated:YES completion:nil];
    });
    UIStackView* stack = [[UIStackView alloc] initWithArrangedSubviews:@[ output, jitRequest, jitModes, stress ]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 10;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [window addSubview:stack];
    UILayoutGuide* safe = window.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:44],
        [stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-12],
        [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12]
    ]];
}

bool redraw{};

SDL_AppResult Init(void**, int, char**) {
    NSURL* dir =
        [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    NSString* path = [dir URLByAppendingPathComponent:@"ios-P0.log"].path;
    if (![NSFileManager.defaultManager fileExistsAtPath:path]) {
        [NSFileManager.defaultManager createFileAtPath:path contents:nil attributes:nil];
    }
    logFile = [NSFileHandle fileHandleForWritingAtPath:path];
    [logFile seekToEndOfFile];
    struct utsname host{};
    uname(&host);
    Log([NSString stringWithFormat:@"P0 device=%s iOS=%@ ram_mib=%llu", host.machine,
                                   UIDevice.currentDevice.systemVersion,
                                   NSProcessInfo.processInfo.physicalMemory / MiB]);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        Log([NSString stringWithFormat:@"SDL init FAIL %s", SDL_GetError()]);
        return SDL_APP_FAILURE;
    }
    auto* window =
        SDL_CreateWindow("OGPlay P0", 0, 0, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_METAL | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window) {
        Log([NSString stringWithFormat:@"SDL window FAIL %s", SDL_GetError()]);
        return SDL_APP_FAILURE;
    }
    redraw = graphics.Open(window);
    Controls((__bridge UIWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                        SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr));
    Log(@"OGPlay P0 · Documents/ios-P0.log");
    if (!redraw) Log([NSString stringWithFormat:@"metal=FAIL egl=%x SDL=%s", eglGetError(), SDL_GetError()]);
    CheckJit(@"startup");
    memory.Reserve();
    return SDL_APP_CONTINUE;
}

SDL_AppResult Iterate(void*) {
    if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive) {
        if (redraw) {
            graphics.Present();
            redraw = false;
        }
        if (memory.active) memory.Advance();
    } else if (memory.active)
        memory.Stop();
    return SDL_APP_CONTINUE;
}

SDL_AppResult Event(void*, SDL_Event* event) {
    if (event->type == SDL_EVENT_QUIT) return SDL_APP_SUCCESS;
    if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND && memory.active) memory.Stop();
    if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND) CheckJit(@"foreground");
    if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND || event->type == SDL_EVENT_WINDOW_METAL_VIEW_RESIZED)
        redraw = graphics.context && graphics.surface && eglGetCurrentContext() == graphics.context;
    return SDL_APP_CONTINUE;
}

void Quit(void*, SDL_AppResult) {
    memory.Close();
    graphics.Close();
    [logFile closeFile];
}

int Main(int argc, char** argv) {
    return SDL_EnterAppMainCallbacks(argc, argv, Init, Iterate, Event, Quit);
}
}  // namespace

extern "C" int OGPlayIosMain(int argc, char** argv) {
    return SDL_RunApp(argc, argv, Main, nullptr);
}
