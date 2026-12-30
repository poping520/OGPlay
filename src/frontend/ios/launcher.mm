#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>
#import "SDL_uikitappdelegate.h"
#include <sys/stat.h>
#include <unistd.h>

#include "launcher.h"
#include "frontend/gui/launcher_services.h"
#include "ogplay/app/host.h"
#include "ogplay/app/logging.h"

// Use the same scene selection as SDL's game window and message boxes.
extern "C" UIWindowScene* UIKit_GetActiveWindowScene(void);

UIWindow* ogplay::frontend::CreateIosWindow() {
    UIWindowScene* scene = UIKit_GetActiveWindowScene();
    if (scene) return [[UIWindow alloc] initWithWindowScene:scene];
    return [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
}

namespace fs = std::filesystem;
using Pick = std::promise<std::optional<fs::path>>;
using ogplay::frontend::GameExit;
using ogplay::frontend::GuiPick;
using ogplay::frontend::LaunchPlan;

@interface OGLauncher : UIViewController <WKURLSchemeHandler, WKScriptMessageHandlerWithReply, WKNavigationDelegate,
                                          UIDocumentPickerDelegate, UIScrollViewDelegate>
- (void)receiveFile:(NSURL*)url;
- (LaunchPlan)runAfterGame:(const std::optional<GameExit>&)previous gameError:(NSString*)gameError;
@end

static __weak OGLauncher* activeLauncher;

static NSURL* InboxDirectory() {
    auto* docs =
        [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    return [docs URLByAppendingPathComponent:@"Inbox" isDirectory:YES];
}

// Open-in-place URLs outside Inbox belong to the sender. Never recurse into directories.
static void RemoveInboxCopies(NSURL* inbox, NSArray<NSURL*>* used, NSArray<NSURL*>* pending) {
    struct stat dir{};
    if (!used.count || !inbox || lstat(inbox.fileSystemRepresentation, &dir) || !S_ISDIR(dir.st_mode)) return;
    for (NSURL* url in used) {
        if (!url.isFileURL || ![url.URLByDeletingLastPathComponent.URLByResolvingSymlinksInPath.path
                                  isEqual:inbox.URLByResolvingSymlinksInPath.path])
            continue;
        if ([[pending valueForKey:@"lastPathComponent"] containsObject:url.lastPathComponent]) continue;
        struct stat file{};
        if (lstat(url.fileSystemRepresentation, &file) || !S_ISREG(file.st_mode)) continue;
        if (unlink(url.fileSystemRepresentation) && errno != ENOENT) NSLog(@"OGPlay: Inbox cleanup failed: %d", errno);
    }
}

// Keep the original security-scoped URL. SDL's normal drop event carries just the path.
@interface OGSceneDelegate : SDLUIKitSceneDelegate
@end

@implementation OGSceneDelegate

- (UISceneConfiguration*)application:(UIApplication*)app
    configurationForConnectingSceneSession:(UISceneSession*)session
                                   options:(UISceneConnectionOptions*)options {
    auto* config = [super application:app configurationForConnectingSceneSession:session options:options];
    config.delegateClass = OGSceneDelegate.class;
    return config;
}

- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)options {
    // SDL delivers the cold-start URLs later, after entering main.
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURL* inbox = InboxDirectory();
        NSMutableArray* opening = [NSMutableArray new];
        for (UIOpenURLContext* context in options.URLContexts)
            [opening addObject:context.URL];
        auto* files = [NSFileManager.defaultManager contentsOfDirectoryAtURL:inbox
                                                  includingPropertiesForKeys:nil
                                                                     options:0
                                                                       error:nil];
        NSMutableArray* leftover = [NSMutableArray new];
        for (NSURL* file in files) {
            if ([@[ @"apk", @"rar", @"zip", @"7z", @"obb" ] containsObject:file.pathExtension.lowercaseString])
                [leftover addObject:file];
        }
        RemoveInboxCopies(inbox, leftover, opening);
    });
    [super scene:scene willConnectToSession:session options:options];
}

- (void)handleURL:(NSURL*)url {
    if (url.isFileURL) [activeLauncher receiveFile:url];
}

@end

// SDL_RunApp asks this class for the application delegate before entering UIApplicationMain.
@implementation SDLUIKitSceneDelegate (OGPlay)

+ (NSString*)getSceneDelegateClassName {
    return NSStringFromClass(OGSceneDelegate.class);
}

@end

namespace {
NSString* const page = @"ogplay://launcher/index.html";

struct Library {
    ogplay::app::Logger logger;
    ogplay::app::LibraryStore store;
    ogplay::frontend::LauncherServices services;
    std::unique_ptr<ogplay::frontend::GuiRpcService> rpc;
    std::optional<LaunchPlan> plan;

    explicit Library(const fs::path& root)
        : logger({.file = root / "logs/gui.log"}), store(root), services(store, logger) {}
};
}  // namespace

@implementation OGLauncher {
    WKWebView* _web;
    dispatch_queue_t _worker;
    std::unique_ptr<Library> _library;
    std::optional<LaunchPlan> _selection;
    std::shared_ptr<Pick> _pick;
    NSMutableArray<NSURL*>* _scoped;
    NSMutableArray<NSURL*>* _incoming;
    NSMutableArray<NSURL*>* _importFiles;
    BOOL _loaded;
    NSDictionary* _pendingExit;
    NSString* _gameError;
    NSString* _failure;
}

// The page has a landscape arrangement for tablets only.
- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    return UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad ? UIInterfaceOrientationMaskAll
                                                                                : UIInterfaceOrientationMaskPortrait;
}

- (void)loadView {
    auto* config = [WKWebViewConfiguration new];
    [config setURLSchemeHandler:self forURLScheme:@"ogplay"];
    auto* controller = config.userContentController;
    if (_pendingExit || _gameError) {
        [controller
            addUserScript:
                [[WKUserScript alloc]
                      initWithSource:
                          @"window.ogplayReturning=true;"
                          @"window.ogplayTakeExit=()=>window.webkit.messageHandlers.rpc.postMessage({takeExit:true});"
                       injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                    forMainFrameOnly:YES]];
    }
    [controller addScriptMessageHandlerWithReply:self contentWorld:WKContentWorld.pageWorld name:@"rpc"];
    [controller
        addUserScript:
            [[WKUserScript alloc]
                  initWithSource:
                      @"window.rpc=async request=>JSON.parse(await window.webkit.messageHandlers.rpc.postMessage(request));"
                      @"window.ogplayImportClosed=()=>window.webkit.messageHandlers.rpc.postMessage({importClosed:true});"
                      @"const startupError=e=>{if(!document.querySelector('#app > *')){"
                      @"const info=e.message||String(e.reason||e.target.src||e.target.href||'Resource error');"
                      @"window.webkit.messageHandlers.rpc.postMessage({startupError:info.slice(0,512)});}};"
                      @"window.addEventListener('error',startupError,true);"
                      @"window.addEventListener('unhandledrejection',startupError);"
                   injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                forMainFrameOnly:YES]];
    _web = [[WKWebView alloc] initWithFrame:CGRectZero configuration:config];
    _web.navigationDelegate = self;
    _web.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    _web.scrollView.bounces = NO;
    _web.scrollView.delegate = self;
    _web.opaque = NO;
    _web.backgroundColor = UIColor.blackColor;
    self.view = _web;
}

// The launcher is an app screen of fixed size: the page's viewport forbids scaling, and a pinch WebKit still starts
// (it may re-enable the recognizer after a layout) ends here.
- (void)scrollViewWillBeginZooming:(UIScrollView*)scroll withView:(UIView*)view {
    scroll.pinchGestureRecognizer.enabled = NO;
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (!_gameError) return;
    auto* alert = [UIAlertController alertControllerWithTitle:@"OGPlay"
                                                      message:_gameError
                                               preferredStyle:UIAlertControllerStyleAlert];
    _gameError = nil;
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)webView:(WKWebView*)view startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSURL* url = task.request.URL;
    NSDictionary* types = @{
        @"index.html" : @"text/html",
        @"gui.js" : @"application/javascript",
        @"cart3d.js" : @"application/javascript",
        @"ogplay-webui.css" : @"text/css"
    };
    NSString* name = url.lastPathComponent;
    NSString* mime = types[name];
    if (!mime || ![url.absoluteString isEqualToString:[@"ogplay://launcher/" stringByAppendingString:name]] ||
        ![task.request.HTTPMethod isEqualToString:@"GET"]) {
        [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
                                                   code:NSURLErrorNoPermissionsToReadFile
                                               userInfo:nil]];
        return;
    }
    NSURL* root = [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"data/webui/gui"];
    NSError* error = nil;
    NSData* data = [NSData dataWithContentsOfURL:[root URLByAppendingPathComponent:name]
                                         options:NSDataReadingMappedIfSafe
                                           error:&error];
    if (!data) {
        [task didFailWithError:error];
        _failure = error.localizedDescription;
        return;
    }
    [task didReceiveResponse:[[NSURLResponse alloc] initWithURL:url
                                                       MIMEType:mime
                                          expectedContentLength:data.length
                                               textEncodingName:@"utf-8"]];
    [task didReceiveData:data];
    [task didFinish];
}

- (void)webView:(WKWebView*)view stopURLSchemeTask:(id<WKURLSchemeTask>)task {
}

- (void)webView:(WKWebView*)view
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    decide(action.targetFrame.mainFrame && [action.request.URL.absoluteString isEqualToString:page]
               ? WKNavigationActionPolicyAllow
               : WKNavigationActionPolicyCancel);
}

- (void)webView:(WKWebView*)view didFailProvisionalNavigation:(WKNavigation*)nav withError:(NSError*)error {
    _failure = error.localizedDescription;
}

- (void)webView:(WKWebView*)view didFailNavigation:(WKNavigation*)nav withError:(NSError*)error {
    _failure = error.localizedDescription;
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView*)view {
    _loaded = NO;
    [view reload];
}

- (void)notifyIncoming {
    if (!_loaded || !_incoming.count) return;
    [_web evaluateJavaScript:@"window.ogplayIncoming=true;window.dispatchEvent(new Event('ogplay-incoming'));void 0"
           completionHandler:nil];
}

- (void)webView:(WKWebView*)view didFinishNavigation:(WKNavigation*)nav {
    NSLog(@"[P3] Launcher page loaded");
    _loaded = YES;
    [self notifyIncoming];
}

- (void)receiveFile:(NSURL*)url {
    if ([url startAccessingSecurityScopedResource]) [_scoped addObject:url];
    [_incoming addObject:url];
    [self notifyIncoming];
}

- (void)choose:(GuiPick)kind promise:(std::shared_ptr<Pick>)promise {
    // A file another app handed over is a game to import, never game data.
    if (kind == GuiPick::file && _incoming.count) {
        NSURL* url = _incoming.firstObject;
        [_incoming removeObjectAtIndex:0];
        [_importFiles addObject:url];
        promise->set_value(fs::path(url.fileSystemRepresentation));
        [self notifyIncoming];
        return;
    }
    const BOOL directory = kind == GuiPick::directory || kind == GuiPick::game_data_directory;
    auto* picker =
        [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ directory ? UTTypeFolder : UTTypeData ]
                                                                    asCopy:!directory];
    picker.delegate = self;
    _pick = promise;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)save:(NSURL*)file promise:(std::shared_ptr<Pick>)promise {
    auto* picker = [[UIDocumentPickerViewController alloc] initForExportingURLs:@[ file ] asCopy:YES];
    picker.delegate = self;
    _pick = promise;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController*)picker {
    if (_pick) _pick->set_value(std::nullopt);
    _pick.reset();
}

- (void)documentPicker:(UIDocumentPickerViewController*)picker didPickDocumentsAtURLs:(NSArray<NSURL*>*)urls {
    NSURL* url = urls.firstObject;
    if (!_pick || !url.isFileURL) {
        [self documentPickerWasCancelled:picker];
        return;
    }
    if ([url startAccessingSecurityScopedResource]) [_scoped addObject:url];
    _pick->set_value(fs::path(url.fileSystemRepresentation));
    _pick.reset();
}

- (void)prepare {
    using namespace ogplay;
    auto root = app::DefaultLibraryRoot();
    fs::create_directories(root / "logs");
    _library = std::make_unique<Library>(root);
    auto host = _library->services.Host({});
    auto* library = _library.get();
    host.launch = [library](const LaunchPlan& plan) { library->plan = plan; };
    host.open_directory = [](const fs::path&) { throw std::logic_error("iOS has no folder launcher"); };
    host.open_url = [](std::string_view address) {
        auto* url = [NSURL URLWithString:[NSString stringWithUTF8String:std::string(address).c_str()]];
        dispatch_async(dispatch_get_main_queue(), ^{
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
        });
    };
    __weak OGLauncher* owner = self;
    host.pick = [owner](GuiPick kind) {
        auto answer = std::make_shared<Pick>();
        dispatch_async(dispatch_get_main_queue(), ^{
            [owner choose:kind promise:answer];
        });
        return answer->get_future();
    };
    host.save = [owner](const fs::path& file) {
        auto answer = std::make_shared<Pick>();
        NSURL* url = [NSURL fileURLWithFileSystemRepresentation:file.c_str() isDirectory:NO relativeToURL:nil];
        dispatch_async(dispatch_get_main_queue(), ^{
            [owner save:url promise:answer];
        });
        return answer->get_future();
    };
    _library->rpc = std::make_unique<frontend::GuiRpcService>(_library->store, fs::path{}, std::move(host),
                                                              frontend::GuiPlatform::Ios());
}

- (void)userContentController:(WKUserContentController*)controller
      didReceiveScriptMessage:(WKScriptMessage*)message
                 replyHandler:(void (^)(id, NSString*))reply {
    if (!message.frameInfo.mainFrame || message.webView != _web ||
        ![message.frameInfo.request.URL.absoluteString isEqualToString:page]) {
        reply(nil, @"Invalid launcher frame");
        return;
    }
    if ([message.body isKindOfClass:NSDictionary.class] &&
        [message.body[@"startupError"] isKindOfClass:NSString.class]) {
        _failure = [@"WebKit: " stringByAppendingString:message.body[@"startupError"]];
        reply(@YES, nil);
        return;
    }
    if ([message.body isKindOfClass:NSDictionary.class] && [message.body[@"importClosed"] isEqual:@YES]) {
        RemoveInboxCopies(InboxDirectory(), _importFiles, _incoming);
        [_importFiles removeAllObjects];
        reply(@YES, nil);
        return;
    }
    if ([message.body isKindOfClass:NSDictionary.class] && [message.body[@"takeExit"] isEqual:@YES]) {
        // Keep the result outside the document so a WebKit reload cannot replay it.
        id detail = _pendingExit;
        _pendingExit = nil;
        reply(detail ?: [NSNull null], nil);
        return;
    }
    if (![message.body isKindOfClass:NSString.class]) {
        reply(nil, @"Invalid launcher request");
        return;
    }
    NSString* request = message.body;
    dispatch_async(_worker, ^{
        @autoreleasepool {
            try {
                if (!self->_library || self->_library->plan) throw std::runtime_error("Launcher closed");
                const auto json = self->_library->rpc->Handle(request.UTF8String);
                auto* result = [NSString stringWithUTF8String:json.c_str()];
                auto plan = self->_library->plan;
                dispatch_async(dispatch_get_main_queue(), ^{
                    reply(result, nil);
                    if (plan) self->_selection = plan;
                });
            } catch (const std::exception& error) {
                NSString* text = [NSString stringWithUTF8String:error.what()];
                dispatch_async(dispatch_get_main_queue(), ^{
                    reply(nil, text);
                });
            }
        }
    });
}

- (LaunchPlan)runAfterGame:(const std::optional<GameExit>&)previous gameError:(NSString*)gameError {
    if (previous) {
        const auto tail = previous->exit_code == 0 ? std::string{} : ogplay::frontend::ReadLogTail(previous->log_path);
        _pendingExit = @{
            @"installation_id" : [NSString stringWithUTF8String:previous->package.c_str()],
            @"exit_code" : @(previous->exit_code),
            @"log_tail" : [[NSString alloc] initWithBytes:tail.data() length:tail.size() encoding:NSUTF8StringEncoding]
                ?: @""
        };
    }
    _gameError = gameError;
    _incoming = [NSMutableArray new];
    _importFiles = [NSMutableArray new];
    _scoped = [NSMutableArray new];
    activeLauncher = self;
    _worker = dispatch_queue_create("org.ogplay.launcher", DISPATCH_QUEUE_SERIAL);
    dispatch_async(_worker, ^{
        @autoreleasepool {
            try {
                [self prepare];
            } catch (const std::exception& error) {
                NSString* text = [NSString stringWithUTF8String:error.what()];
                dispatch_async(dispatch_get_main_queue(), ^{
                    self->_failure = text;
                });
            }
        }
    });
    UIWindow* window = ogplay::frontend::CreateIosWindow();
    [self loadViewIfNeeded];
    window.rootViewController = self;
    [window makeKeyAndVisible];
    NSLog(@"[P3] Launcher scene=%d key=%d", window.windowScene != nil, window.isKeyWindow);
    [_web loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:page]]];
    while (!_selection && !_failure) {
        @autoreleasepool {
            [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:NSDate.distantFuture];
        }
    }
    activeLauncher = nil;
    [_web.configuration.userContentController removeScriptMessageHandlerForName:@"rpc"
                                                                   contentWorld:WKContentWorld.pageWorld];
    _web.navigationDelegate = nil;
    [_web stopLoading];
    window.hidden = YES;
    window.rootViewController = nil;
    // The configuration retains its URL scheme handler until the web view is released.
    self.view = nil;
    _web = nil;
    dispatch_sync(_worker, ^{
        self->_library.reset();
    });
    RemoveInboxCopies(InboxDirectory(), _importFiles, _incoming);
    for (NSURL* url in _scoped)
        [url stopAccessingSecurityScopedResource];
    if (_failure) throw std::runtime_error(_failure.UTF8String);
    return std::move(*_selection);
}

@end

ogplay::frontend::LaunchPlan ogplay::frontend::RunIosLauncher(const std::optional<GameExit>& previous,
                                                              NSString* gameError) {
    @autoreleasepool {
        return [[OGLauncher new] runAfterGame:previous gameError:gameError];
    }
}
