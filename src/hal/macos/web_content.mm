#include "ogplay/hal/web_content.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace {
NSString* Text(const std::string& s) {
    return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
}

std::string Utf8(NSString* s) {
    return s.UTF8String ? s.UTF8String : "";
}

void Main(std::function<void()> fn) {
    if ([NSThread isMainThread])
        fn();
    else
        dispatch_async(dispatch_get_main_queue(), ^{
            fn();
        });
}

struct Shared {
    std::mutex mutex;
    std::deque<ogplay::hal::WebContentEvent> events;
    std::optional<ogplay::hal::WebContentFrame> frame;
    bool closed{};

    void Event(std::string type, std::string id = {}, std::string value = {}, std::string detail = {}) {
        std::lock_guard lock(mutex);
        if (!closed) events.push_back({std::move(type), std::move(id), std::move(value), std::move(detail)});
    }
};
}  // namespace

@interface OGPlayWebContent : NSObject <WKNavigationDelegate, WKURLSchemeHandler, WKScriptMessageHandler>
@property(nonatomic) WKWebView* web;
@property(nonatomic) NSWindow* window;
@property(nonatomic) NSMutableDictionary<NSString*, id<WKURLSchemeTask>>* resources;
@property(nonatomic) NSMutableDictionary<NSString*, id>* decisions;
@property(nonatomic) NSMutableArray<void (^)(void)>* pending;
@property(nonatomic) std::shared_ptr<Shared> state;
@property(nonatomic) BOOL observing;
@property(nonatomic) BOOL ready;
@property(nonatomic) BOOL busy;
@property(nonatomic) NSString* documentScript;
@property(nonatomic) NSMutableSet<NSString*>* initializedOrigins;
@property(nonatomic) BOOL closed;
@property(nonatomic) BOOL visible;
@property(nonatomic) BOOL snapshotPending;
@property(nonatomic) BOOL dirty;
@property(nonatomic) BOOL network;
@property(nonatomic) NSUInteger sequence;
@property(nonatomic) float density;
@property(nonatomic) int pixelWidth;
@property(nonatomic) int pixelHeight;
@property(nonatomic) NSString* appNavigation;
@property(nonatomic) BOOL inlineNavigation;
@property(nonatomic) NSPoint pointerPosition;
@property(nonatomic) BOOL dragging;
- (void)drain;
- (void)installScripts:(NSURL*)url entering:(BOOL)entering;
- (void)capture;
- (void)close;
@end
@implementation OGPlayWebContent

- (void)drain {
    while (!self.closed && self.ready && !self.busy && self.pending.count) {
        void (^block)(void) = self.pending.firstObject;
        [self.pending removeObjectAtIndex:0];
        block();
    }
}

- (void)installScripts:(NSURL*)url entering:(BOOL)entering {
    if (!self.documentScript) return;
    NSString* origin = [NSString stringWithFormat:@"%@://%@", url.scheme, url.host ? url.host : @""];
    BOOL first = ![self.initializedOrigins containsObject:origin];
    if (entering) [self.initializedOrigins addObject:origin];
    NSString* source = [NSString
        stringWithFormat:@"window.__ogplayFirstOrigin=%@;%@", first ? @"true" : @"false", self.documentScript];
    [self.web.configuration.userContentController removeAllUserScripts];
    [self.web.configuration.userContentController
        addUserScript:[[WKUserScript alloc] initWithSource:source
                                             injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                          forMainFrameOnly:NO]];
}

- (void)observeValueForKeyPath:(NSString*)path ofObject:(id)object change:(NSDictionary*)change context:(void*)context {
    if (self.closed) return;
    if ([path isEqualToString:@"title"])
        self.state->Event("title", {}, Utf8(self.web.title));
    else if ([path isEqualToString:@"estimatedProgress"])
        self.state->Event("progress", std::to_string(static_cast<int>(self.web.estimatedProgress * 100)));
}

- (void)webView:(WKWebView*)web startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.resources[key] = task;
    self.state->Event("resource", Utf8(key), Utf8(task.request.URL.absoluteString));
}

- (void)webView:(WKWebView*)web stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    for (NSString* key in self.resources.allKeys)
        if (self.resources[key] == task) [self.resources removeObjectForKey:key];
}

- (void)userContentController:(WKUserContentController*)controller didReceiveScriptMessage:(WKScriptMessage*)message {
    if (self.closed) return;
    if ([message.name isEqualToString:@"dirty"]) {
        self.dirty = YES;
        [self capture];
    } else if ([message.name isEqualToString:@"storage"] && [message.body isKindOfClass:NSString.class])
        self.state->Event("storage", {}, Utf8(message.body));
}

- (void)webView:(WKWebView*)web
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))handler {
    NSString* url = action.request.URL.absoluteString;
    NSString* scheme = action.request.URL.scheme.lowercaseString;
    if ([scheme isEqualToString:@"file"]) {
        handler(WKNavigationActionPolicyCancel);
        return;
    }
    if (!self.network && !self.inlineNavigation &&
        ([@[ @"http", @"https", @"ftp", @"ws", @"wss" ] containsObject:scheme])) {
        handler(WKNavigationActionPolicyCancel);
        if (action.targetFrame.mainFrame) {
            self.state->Event("started", {}, Utf8(url));
            self.state->Event("error", "-2", Utf8(url), "net::ERR_NAME_NOT_RESOLVED");
            self.state->Event("finished", {}, Utf8(url));
        }
        return;
    }
    BOOL application = self.appNavigation && [self.appNavigation isEqualToString:url];
    if (application) self.appNavigation = nil;
    if (application || [action.request.HTTPMethod isEqualToString:@"POST"] || [scheme isEqualToString:@"about"] ||
        [scheme isEqualToString:@"data"]) {
        self.inlineNavigation = NO;
        [self installScripts:action.request.URL entering:YES];
        handler(WKNavigationActionPolicyAllow);
        return;
    }
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    __weak OGPlayWebContent* weakSelf = self;
    self.decisions[key] = ^(WKNavigationActionPolicy policy) {
        OGPlayWebContent* live = weakSelf;
        if (policy == WKNavigationActionPolicyAllow && live && !live.closed)
            [live installScripts:action.request.URL entering:YES];
        handler(live && !live.closed ? policy : WKNavigationActionPolicyCancel);
    };
    self.state->Event("navigation", Utf8(key), Utf8(url));
}

- (void)webView:(WKWebView*)web didStartProvisionalNavigation:(WKNavigation*)navigation {
    self.state->Event("started", {}, Utf8(web.URL.absoluteString));
    self.state->Event("progress", "0");
}

- (void)webView:(WKWebView*)web didFinishNavigation:(WKNavigation*)navigation {
    self.state->Event("title", {}, Utf8(web.title));
    self.state->Event("progress", "100");
    self.state->Event("finished", {}, Utf8(web.URL.absoluteString));
    self.dirty = YES;
    [self capture];
}

- (void)webView:(WKWebView*)web didFailProvisionalNavigation:(WKNavigation*)navigation withError:(NSError*)error {
    if (error.code == NSURLErrorCancelled) return;
    NSString* url = error.userInfo[NSURLErrorFailingURLStringErrorKey];
    if (!url) url = web.URL.absoluteString;
    self.state->Event("error", error.code == NSURLErrorFileDoesNotExist ? "-14" : "-1", Utf8(url),
                      Utf8(error.localizedDescription));
    self.state->Event("finished", {}, Utf8(url));
}

- (void)webView:(WKWebView*)web didFailNavigation:(WKNavigation*)navigation withError:(NSError*)error {
    [self webView:web didFailProvisionalNavigation:navigation withError:error];
}

- (void)capture {
    if (self.closed || !self.visible || !self.dirty || self.snapshotPending || self.pixelWidth <= 0 ||
        self.pixelHeight <= 0)
        return;
    self.dirty = NO;
    self.snapshotPending = YES;
    WKSnapshotConfiguration* config = [WKSnapshotConfiguration new];
    config.snapshotWidth = @(self.pixelWidth);
    // Match guest pixels independently of the monitor backing scale.
    [self.web
        takeSnapshotWithConfiguration:config
                    completionHandler:^(NSImage* image, NSError* error) {
                        self.snapshotPending = NO;
                        if (self.closed) return;
                        if (image && !error) {
                            ogplay::hal::WebContentFrame frame;
                            frame.width = self.pixelWidth;
                            frame.height = self.pixelHeight;
                            frame.argb.resize(static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height));
                            CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
                            CGContextRef context = CGBitmapContextCreate(
                                frame.argb.data(), static_cast<size_t>(frame.width), static_cast<size_t>(frame.height),
                                8, static_cast<size_t>(frame.width) * 4, space,
                                static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) |
                                    kCGBitmapByteOrder32Little);
                            CGColorSpaceRelease(space);
                            if (context) {
                                CGImageRef cg = [image CGImageForProposedRect:nullptr context:nil hints:nil];
                                CGContextDrawImage(context, CGRectMake(0, 0, frame.width, frame.height), cg);
                                CGContextRelease(context);
                                for (auto& pixel : frame.argb) {
                                    const auto alpha = pixel >> 24U;
                                    if (alpha && alpha < 255U) {
                                        const auto r = std::min(255U, ((pixel >> 16U) & 255U) * 255U / alpha);
                                        const auto g = std::min(255U, ((pixel >> 8U) & 255U) * 255U / alpha);
                                        const auto b = std::min(255U, (pixel & 255U) * 255U / alpha);
                                        pixel = (alpha << 24U) | (r << 16U) | (g << 8U) | b;
                                    }
                                }
                                {
                                    std::lock_guard lock(self.state->mutex);
                                    self.state->frame = std::move(frame);
                                }
                                self.state->Event("frame");
                            }
                        }
                        if (self.dirty) [self capture];
                    }];
}

- (void)close {
    if (self.closed) return;
    self.closed = YES;
    if (self.observing) {
        [self.web removeObserver:self forKeyPath:@"title"];
        [self.web removeObserver:self forKeyPath:@"estimatedProgress"];
        self.observing = NO;
    }
    [self.web stopLoading];
    self.web.navigationDelegate = nil;
    [self.web.configuration.userContentController removeAllScriptMessageHandlers];
    for (id value in self.decisions.allValues) {
        void (^block)(WKNavigationActionPolicy) = value;
        block(WKNavigationActionPolicyCancel);
    }
    [self.decisions removeAllObjects];
    [self.resources removeAllObjects];
    [self.pending removeAllObjects];
    [self.window orderOut:nil];
    self.window.contentView = nil;
    self.web = nil;
    self.window = nil;
}

@end

namespace ogplay::hal {
namespace {
class MacWebContent final : public WebContent {
public:
    explicit MacWebContent(bool network) : state_(std::make_shared<Shared>()), host_([OGPlayWebContent new]) {
        auto host = host_;
        auto state = state_;
        Main([host, state, network] {
            [NSApplication sharedApplication];
            host.state = state;
            host.network = network;
            host.density = 1;
            host.resources = [NSMutableDictionary new];
            host.decisions = [NSMutableDictionary new];
            host.pending = [NSMutableArray new];
            host.initializedOrigins = [NSMutableSet new];
            WKWebViewConfiguration* config = [WKWebViewConfiguration new];
            config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
            [config setURLSchemeHandler:host forURLScheme:@"ogfile"];
            [config setURLSchemeHandler:host forURLScheme:@"ogcontent"];
            [config.userContentController addScriptMessageHandler:host name:@"dirty"];
            [config.userContentController addScriptMessageHandler:host name:@"storage"];
            host.web = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 1, 1) configuration:config];
            host.web.navigationDelegate = host;
            [host.web addObserver:host forKeyPath:@"title" options:0 context:nullptr];
            [host.web addObserver:host forKeyPath:@"estimatedProgress" options:0 context:nullptr];
            host.observing = YES;
            host.web.underPageBackgroundColor = NSColor.clearColor;
            host.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1, 1)
                                                      styleMask:NSWindowStyleMaskBorderless
                                                        backing:NSBackingStoreBuffered
                                                          defer:NO];
            host.window.releasedWhenClosed = NO;
            host.window.contentView = host.web;
            host.window.alphaValue = 0.01;
            host.window.ignoresMouseEvents = YES;
            host.window.level = NSNormalWindowLevel - 1;
            // Visible transparent backing keeps WebKit animation scheduling alive.
            [host.window orderBack:nil];
            NSMutableArray* rulesArray = [NSMutableArray new];
            NSArray* blocked = network ? @[ @"file" ] : @[ @"http", @"https", @"ws", @"wss", @"ftp", @"file" ];
            for (NSString* scheme in blocked)
                [rulesArray addObject:@{
                    @"trigger" : @{@"url-filter" : [NSString stringWithFormat:@"^%@:", scheme]},
                    @"action" : @{@"type" : @"block"}
                }];
            NSData* encoded = [NSJSONSerialization dataWithJSONObject:rulesArray options:0 error:nil];
            NSString* rules = [[NSString alloc] initWithData:encoded encoding:NSUTF8StringEncoding];
            [[WKContentRuleListStore defaultStore]
                compileContentRuleListForIdentifier:network ? @"ogplay-local-only-files" : @"ogplay-offline"
                             encodedContentRuleList:rules
                                  completionHandler:^(WKContentRuleList* list, NSError* error) {
                                      if (host.closed) return;
                                      if (!list || error) {
                                          host.state->Event("unavailable");
                                          [host close];
                                          return;
                                      }
                                      [host.web.configuration.userContentController addContentRuleList:list];
                                      host.ready = YES;
                                      [host drain];
                                  }];
        });
    }

    ~MacWebContent() override {
        {
            std::lock_guard lock(state_->mutex);
            state_->closed = true;
            state_->events.clear();
            state_->frame.reset();
        }
        auto host = host_;
        Main([host] { [host close]; });
    }

    void Run(std::function<void(OGPlayWebContent*)> fn) {
        auto host = host_;
        Main([host, fn] {
            if (host.closed) return;
            __weak OGPlayWebContent* weak = host;
            [host.pending addObject:^{
                OGPlayWebContent* live = weak;
                if (live && !live.closed) fn(live);
            }];
            [host drain];
        });
    }

    void Load(std::string url, std::string headers, std::optional<std::vector<std::byte>> post) override {
        Run([url = std::move(url), headers = std::move(headers), post = std::move(post)](OGPlayWebContent* h) {
            NSURL* target = [NSURL URLWithString:Text(url)];
            if (!target) {
                h.state->Event("error", "-10", url, "invalid URL");
                return;
            }
            NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:target];
            for (NSString* line in [Text(headers) componentsSeparatedByString:@"\n"]) {
                NSRange split = [line rangeOfString:@":"];
                if (split.location != NSNotFound)
                    [request setValue:[line substringFromIndex:split.location + 1]
                        forHTTPHeaderField:[line substringToIndex:split.location]];
            }
            if (post) {
                request.HTTPMethod = @"POST";
                request.HTTPBody = [NSData dataWithBytes:post->data() length:post->size()];
                [request setValue:@"application/x-www-form-urlencoded" forHTTPHeaderField:@"Content-Type"];
            }
            h.inlineNavigation = NO;
            h.appNavigation = target.absoluteString;
            [h.web loadRequest:request];
        });
    }

    void LoadData(std::string base_url, std::vector<std::byte> data, std::string mime, std::string encoding) override {
        Run([base_url = std::move(base_url), data = std::move(data), mime = std::move(mime),
             encoding = std::move(encoding)](OGPlayWebContent* h) {
            h.inlineNavigation = YES;
            h.appNavigation = Text(base_url);
            [h.web loadData:[NSData dataWithBytes:data.data() length:data.size()]
                             MIMEType:Text(mime)
                characterEncodingName:Text(encoding)
                              baseURL:[NSURL URLWithString:Text(base_url)]];
        });
    }

    void Script(std::string source, std::string id) override {
        Run([source = std::move(source), id = std::move(id)](OGPlayWebContent* h) {
            // Serialize inside JS: undefined, non-finite values and exceptions map to Android's null result.
            NSData* data = [NSJSONSerialization dataWithJSONObject:@[ Text(source) ] options:0 error:nil];
            NSString* array = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
            NSString* wrapped = [NSString
                stringWithFormat:
                    @"(()=>{try{let r=(0,eval)(%@ [0]);return JSON.stringify(r) || 'null'}catch(e){return 'null'}})()",
                    array];
            h.busy = YES;
            [h.web evaluateJavaScript:wrapped
                    completionHandler:^(::id result, NSError* error) {
                        if (!id.empty())
                            h.state->Event("script", id,
                                           error ? "null"
                                                 : Utf8([result isKindOfClass:NSString.class] ? result : @"null"));
                        h.dirty = YES;
                        [h capture];
                        h.busy = NO;
                        [h drain];
                    }];
        });
    }

    void Configure(int width, int height, float density, bool visible, bool javascript, std::string user_agent,
                   std::string document_script) override {
        if (width < 1 || height < 1 || width > 4096 || height > 4096 || density <= 0) return;
        Run([=](OGPlayWebContent* h) {
            h.pixelWidth = width;
            h.pixelHeight = height;
            h.density = density;
            h.visible = visible;
            NSRect bounds = NSMakeRect(0, 0, width / density, height / density);
            [h.window setContentSize:bounds.size];
            h.web.frame = bounds;
            h.web.configuration.preferences.javaScriptEnabled = javascript;
            h.web.customUserAgent = Text(user_agent);

            NSString* script = [NSString
                stringWithFormat:
                    @"Object.defineProperty(window,'devicePixelRatio',{get:()=>%g});%@;const dirty=()=>window.webkit.messageHandlers.dirty.postMessage(0);addEventListener('load',dirty,true);addEventListener('scroll',dirty);addEventListener('resize',dirty);new MutationObserver(dirty).observe(document,{subtree:true,childList:true,attributes:true,characterData:true});const raf=requestAnimationFrame.bind(window);window.requestAnimationFrame=f=>raf(t=>{f(t);dirty()});for(const name of ['fillRect','clearRect','strokeRect','drawImage','fill','stroke','fillText','strokeText','putImageData']){const f=CanvasRenderingContext2D.prototype[name];CanvasRenderingContext2D.prototype[name]=function(...a){const r=f.apply(this,a);dirty();return r}}let animating=false;const animations=()=>{dirty();if(document.getAnimations().some(a=>a.playState==='running'))raf(animations);else animating=false};for(const e of ['animationstart','transitionrun'])addEventListener(e,()=>{if(!animating){animating=true;raf(animations)}},true);",
                    static_cast<double>(density), Text(document_script)];
            h.documentScript = script;
            [h installScripts:h.web.URL entering:NO];
            h.dirty = YES;
            [h capture];
        });
    }

    void Stop() override {
        Run([](OGPlayWebContent* h) { [h.web stopLoading]; });
    }

    void Pointer(int action, float x, float y) override {
        Run([=](OGPlayWebContent* h) {
            const NSEventType type = action == 0   ? NSEventTypeLeftMouseDown
                                     : action == 1 ? NSEventTypeLeftMouseUp
                                                   : NSEventTypeLeftMouseDragged;
            NSPoint point = NSMakePoint(x / h.density, h.web.bounds.size.height - y / h.density);
            NSEvent* event = [NSEvent mouseEventWithType:type
                                                location:point
                                           modifierFlags:0
                                               timestamp:0
                                            windowNumber:h.window.windowNumber
                                                 context:nil
                                             eventNumber:0
                                              clickCount:1
                                                pressure:action == 1 ? 0 : 1];
            if (action == 0) {
                h.pointerPosition = NSMakePoint(x, y);
                h.dragging = NO;
                [h.web mouseDown:event];
            } else if (action == 1)
                [h.web mouseUp:event];
            else if (action == 2) {
                float dx = static_cast<float>(h.pointerPosition.x) - x,
                      dy = static_cast<float>(h.pointerPosition.y) - y;
                if (h.dragging || std::abs(dx) + std::abs(dy) > 8) {
                    h.dragging = YES;
                    NSString* scroll =
                        [NSString stringWithFormat:@"window.scrollBy(%g,%g)", static_cast<double>(dx / h.density),
                                                   static_cast<double>(dy / h.density)];
                    [h.web evaluateJavaScript:scroll completionHandler:nil];
                    h.pointerPosition = NSMakePoint(x, y);
                }
                [h.web mouseDragged:event];
            }
            h.dirty = YES;
            [h capture];
        });
    }

    void Focus(bool focused) override {
        Run([=](OGPlayWebContent* h) { [h.window makeFirstResponder:focused ? h.web : nil]; });
    }

    void NavigationDecision(std::string id, bool allow) override {
        Run([=](OGPlayWebContent* h) {
            void (^block)(WKNavigationActionPolicy) = h.decisions[Text(id)];
            if (block) {
                [h.decisions removeObjectForKey:Text(id)];
                block(allow ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
            }
        });
    }

    void Resource(std::string id, std::string mime, std::string encoding,
                  std::optional<std::vector<std::byte>> data) override {
        Run([id = std::move(id), mime = std::move(mime), encoding = std::move(encoding),
             data = std::move(data)](OGPlayWebContent* h) {
            auto task = h.resources[Text(id)];
            if (!task) return;
            [h.resources removeObjectForKey:Text(id)];
            if (!data) {
                [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
                                                           code:NSURLErrorFileDoesNotExist
                                                       userInfo:nil]];
                return;
            }
            NSURLResponse* response = [[NSURLResponse alloc] initWithURL:task.request.URL
                                                                MIMEType:Text(mime)
                                                   expectedContentLength:static_cast<NSInteger>(data->size())
                                                        textEncodingName:encoding.empty() ? nil : Text(encoding)];
            [task didReceiveResponse:response];
            [task didReceiveData:[NSData dataWithBytes:data->data() length:data->size()]];
            [task didFinish];
        });
    }

    std::optional<WebContentEvent> Poll() override {
        std::lock_guard lock(state_->mutex);
        if (state_->events.empty()) return {};
        auto event = std::move(state_->events.front());
        state_->events.pop_front();
        return event;
    }

    std::optional<WebContentFrame> TakeFrame() override {
        std::lock_guard lock(state_->mutex);
        auto frame = std::move(state_->frame);
        state_->frame.reset();
        return frame;
    }

private:
    std::shared_ptr<Shared> state_;
    OGPlayWebContent* host_;
};
}  // namespace

std::unique_ptr<WebContent> CreateWebContent(bool network_allowed) {
    if (!NSClassFromString(@"WKWebView")) return {};
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session) return {};
    CFRelease(session);
    return std::make_unique<MacWebContent>(network_allowed);
}

void PumpWebContentEvents() {
    if ([NSThread isMainThread]) {
        @autoreleasepool {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate date]];
        }
    }
}
}  // namespace ogplay::hal
