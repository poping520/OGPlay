#include "ogplay/hal/web_content.h"
#include "ogplay/hal/host_environment.h"
#include "host_events.h"

#include <TargetConditionals.h>
#if TARGET_OS_IOS
#include "../ios/web_view.h"
#else
#import <Cocoa/Cocoa.h>
using HostWindow = NSWindow;
using HostImage = NSImage;
using HostColor = NSColor;
#endif
#import <WebKit/WebKit.h>
#import <Network/Network.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace {
std::atomic_uint active_web_contents{};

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
    ogplay::hal::WebContentFrame spare;
    bool closed{};
    std::function<void()> wake;
    std::string session;

    void Event(std::string type, std::string id = {}, std::string value = {}, std::string detail = {}) {
        std::lock_guard lock(mutex);
        if (closed) return;
        const bool notify = events.empty();
        events.push_back({std::move(type), std::move(id), std::move(value), std::move(detail)});
        if (notify && wake) wake();
    }
};
}  // namespace

// The page is drawn off screen below SDL's content view. AppKit forwards a mouse event the SDL view leaves to its
// superview on to any lower view that accepts the hit, so host clicks over this frame would never reach SDL.
// Guest input calls mouseDown:/mouseUp: directly.
@interface OGPlayWebView : WKWebView
@end
@implementation OGPlayWebView

#if !TARGET_OS_IOS
- (NSView*)hitTest:(NSPoint)point {
    return nil;
}
#endif

@end

@interface OGPlayWebContent : NSObject <WKNavigationDelegate, WKUIDelegate, WKURLSchemeHandler, WKScriptMessageHandler>
@property(nonatomic) WKWebView* web;
@property(nonatomic) OGPlayWebContent* forward;
@property(nonatomic) NSMutableDictionary<NSString*, OGPlayWebContent*>* children;
@property(nonatomic) BOOL multipleWindows;
@property(nonatomic) WKContentRuleList* rules;
@property(nonatomic, weak) HostWindow* window;
@property(nonatomic) NSMutableDictionary<NSString*, void (^)(NSString*)>* replies;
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
@property(nonatomic) int authError;
@property(nonatomic) NSMutableSet<NSString*>* sslAllowed;
@property(nonatomic) NSData* proxyCertificate;
@property(nonatomic) NSUInteger sequence;
@property(nonatomic) float density;
@property(nonatomic) int pixelWidth;
@property(nonatomic) int pixelHeight;
@property(nonatomic) NSString* appNavigation;
@property(nonatomic) BOOL inlineNavigation;
@property(nonatomic) CGPoint pointerPosition;
@property(nonatomic) BOOL dragging;
- (void)drain;
- (void)installScripts:(NSURL*)url entering:(BOOL)entering;
- (void)beforeUnload:(WKNavigationAction*)action application:(BOOL)application then:(void (^)(BOOL))next;
- (void)capture;
- (void)attach;
- (void)close;
@end

// Scheme handlers in a popup configuration cannot be replaced. Route by the
// originating view through weak identities, also after its opener is destroyed.
static NSMapTable<WKWebView*, OGPlayWebContent*>* WebHosts() {
    static NSMapTable* hosts = [NSMapTable weakToWeakObjectsMapTable];
    return hosts;
}

// WKUIDelegate has no public beforeunload panel, and element fullscreen would
// move the WKWebView into its own native window. Page-world shims keep both in
// the document: beforeunload handlers are captured and run once by the
// navigation decision (beforeUnload:then:), and video fullscreen is a page
// overlay reported to the upper layer. Only video elements of the main frame
// enter fullscreen, as in Chromium 30's media-player fullscreen.
static NSString* const kPageShims =
    @"(()=>{const W=window;if(W.__ogplayUnload)return;"
#if TARGET_OS_IOS
     // Legacy fixed-size pages fit the body with CSS zoom. Mobile WebKit with text-size-adjust:none
     // can keep glyphs at their unzoomed size. Let the page recompute its fit once the viewport settles.
     "let fitted='';const fitBody=()=>requestAnimationFrame(()=>{"
     "const b=document.body;if(!b||!b.style.zoom)return;"
     "const css=getComputedStyle(b),z=parseFloat(css.zoom);"
     "if(!(z>0&&z<1))return;"
     "if(css.webkitTextSizeAdjust==='none')b.style.webkitTextSizeAdjust='auto';"
     "else if(!fitted)return;"
     "const size=innerWidth+'x'+innerHeight;if(fitted===size)return;fitted=size;"
     "W.dispatchEvent(new Event('resize'))});"
     "W.addEventListener('load',fitBody,{once:true});"
     "W.visualViewport?.addEventListener('resize',fitBody);"
#endif
     "const ET=EventTarget.prototype,add=ET.addEventListener,remove=ET.removeEventListener,list=[];"
     "let own,attr=null,skip=false;for(let o=W;o&&!own;o=Object.getPrototypeOf(o))own=Object.getOwnPropertyDescriptor(o,'onbeforeunload');"
     "const cap=o=>typeof o==='object'&&o!==null?!!o.capture:!!o,fail=x=>setTimeout(()=>{throw x});"
     "ET.addEventListener=function(t,l,o){if(this!==W||t!=='beforeunload')return add.call(this,t,l,o);"
     "if(l&&!list.some(e=>e.l===l&&e.c===cap(o)))list.push({l,c:cap(o),once:!!(o&&typeof o==='object'&&o.once)})};"
     "ET.removeEventListener=function(t,l,o){if(this!==W||t!=='beforeunload')return remove.call(this,t,l,o);"
     "const i=list.findIndex(e=>e.l===l&&e.c===cap(o));if(i>=0)list.splice(i,1)};"
     "try{Object.defineProperty(W,'onbeforeunload',{configurable:true,enumerable:true,get:()=>attr,set:v=>{attr=typeof v==='function'?v:null}})}catch(x){}"
     "const run=()=>{let value=null;const e=new Event('beforeunload',{cancelable:true});"
     "Object.defineProperty(e,'returnValue',{get:()=>value===null?'':value,set:v=>{value=v==null?null:String(v)}});"
     "for(const h of list.slice()){if(h.once)list.splice(list.indexOf(h),1);try{typeof h.l==='function'?h.l.call(W,e):h.l.handleEvent(e)}catch(x){fail(x)}}"
     "let f=attr;if(!f&&own&&own.get)try{f=own.get.call(W)}catch(x){}"
     "if(f)try{const r=f.call(W,e);if(r!=null)value=String(r)}catch(x){fail(x)}return value};"
     "W.__ogplayUnload=probe=>{if(probe===false){skip=false;return null}skip=true;return run()};"
     "add.call(W,'beforeunload',e=>{e.stopImmediatePropagation();if(skip)skip=false;else run()},true);"
     "const V=HTMLVideoElement.prototype,E=Element.prototype,post=m=>{try{W.webkit.messageHandlers.interaction.postMessage(JSON.stringify(m))}catch(x){}};"
     "let full=null,saved=null;"
     "const leave=notify=>{const v=full;if(!v)return;full=null;if(saved===null)v.removeAttribute('style');else v.setAttribute('style',saved);"
     "if(notify!==false)post({type:'fullscreen',value:false})};"
     "const enter=v=>{if(W!==W.top){post({type:'fullscreen-unsupported',value:'subframe'});return}if(full===v)return;if(full)leave(false);"
     "full=v;saved=v.getAttribute('style');for(const [k,x] of [['position','fixed'],['left','0'],['top','0'],['width','100vw'],['height','100vh'],"
     "['max-width','none'],['max-height','none'],['margin','0'],['z-index','2147483647'],['background','#000'],['object-fit','contain'],['transform','none']])"
     "v.style.setProperty(k,x,'important');post({type:'fullscreen',value:true})};"
     "for(const n of ['webkitEnterFullscreen','webkitEnterFullScreen'])V[n]=function(){enter(this)};"
     "for(const n of ['webkitExitFullscreen','webkitExitFullScreen'])V[n]=function(){if(full===this)leave()};"
     "Object.defineProperty(V,'webkitDisplayingFullscreen',{configurable:true,get(){return full===this}});"
     "Object.defineProperty(V,'webkitSupportsFullscreen',{configurable:true,get(){return W===W.top}});"
     "for(const n of ['webkitRequestFullscreen','webkitRequestFullScreen'])E[n]=function(){if(this instanceof HTMLVideoElement)enter(this);"
     "else post({type:'fullscreen-unsupported',value:'element'})};"
     "W.__ogplayFullscreenExit=()=>leave()})();";

@implementation OGPlayWebContent

- (void)attach {
    if (self.web.window) return;
    int count = 0;
    SDL_Window** windows = SDL_GetWindows(&count);
    for (int i = 0; i < count; ++i) {
#if TARGET_OS_IOS
        UIWindow* window = (__bridge UIWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(windows[i]),
                                                                      SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
        if (!window) continue;
        self.web.userInteractionEnabled = NO;
        // The guest owns the entire offscreen viewport, including its origin.
        self.web.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
        [window insertSubview:self.web atIndex:0];
#else
        NSWindow* window = (__bridge NSWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(windows[i]),
                                                                      SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
        if (!window) continue;
        NSView* content = window.contentView;
        NSView* container;
        if ([content.identifier isEqualToString:@"OGPlayWebContentContainer"])
            container = content;
        else {
            container = [[NSView alloc] initWithFrame:content.bounds];
            container.identifier = @"OGPlayWebContentContainer";
            window.contentView = container;
            content.frame = container.bounds;
            content.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            [container addSubview:content];
        }
        [container addSubview:self.web positioned:NSWindowBelow relativeTo:container.subviews.firstObject];
#endif
        self.window = window;
        break;
    }
    SDL_free(windows);
}

- (void)webView:(WKWebView*)web
    runJavaScriptAlertPanelWithMessage:(NSString*)message
                      initiatedByFrame:(WKFrameInfo*)frame
                     completionHandler:(void (^)(void))completion {
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.replies[key] = ^(NSString*) {
        completion();
    };
    self.state->Event("dialog", Utf8(key), Utf8(message), "1");
}

- (void)webView:(WKWebView*)web
    runJavaScriptConfirmPanelWithMessage:(NSString*)message
                        initiatedByFrame:(WKFrameInfo*)frame
                       completionHandler:(void (^)(BOOL))completion {
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.replies[key] = ^(NSString* value) {
        completion(value != nil);
    };
    self.state->Event("dialog", Utf8(key), Utf8(message), "2");
}

- (void)webView:(WKWebView*)web
    runJavaScriptTextInputPanelWithPrompt:(NSString*)prompt
                              defaultText:(NSString*)defaultText
                         initiatedByFrame:(WKFrameInfo*)frame
                        completionHandler:(void (^)(NSString*))completion {
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.replies[key] = completion;
    if ([prompt isEqualToString:@"__ogplay_storage_seed__"]) {
        WKSecurityOrigin* origin = frame.securityOrigin;
        NSString* port = origin.port && !([origin.protocol isEqualToString:@"https"] && origin.port == 443) &&
                                 !([origin.protocol isEqualToString:@"http"] && origin.port == 80)
                             ? [NSString stringWithFormat:@":%ld", (long)origin.port]
                             : @"";
        self.state->Event("storage-seed", Utf8(key),
                          Utf8([NSString stringWithFormat:@"%@://%@%@", origin.protocol, origin.host, port]));
    } else if ([prompt isEqualToString:@"__ogplay_java_bridge__"])
        self.state->Event("bridge", Utf8(key), Utf8(defaultText));
    else {
        NSData* data =
            [NSJSONSerialization dataWithJSONObject:@[ prompt ? prompt : @"", defaultText ? defaultText : @"" ]
                                            options:0
                                              error:nil];
        self.state->Event("dialog", Utf8(key), Utf8([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]),
                          "3");
    }
}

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
    if (web != self.web) {
        OGPlayWebContent* target = [WebHosts() objectForKey:web];
        if (target && !target.closed) [target webView:web startURLSchemeTask:task];
        return;
    }
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.resources[key] = task;
    self.state->Event("resource", Utf8(key), Utf8(task.request.URL.absoluteString));
}

- (void)webView:(WKWebView*)web stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    if (web != self.web) {
        [[WebHosts() objectForKey:web] webView:web stopURLSchemeTask:task];
        return;
    }
    for (NSString* key in self.resources.allKeys)
        if (self.resources[key] == task) [self.resources removeObjectForKey:key];
}

- (void)userContentController:(WKUserContentController*)controller didReceiveScriptMessage:(WKScriptMessage*)message {
    if (self.closed) return;
    if ([message.name isEqualToString:@"dirty"]) {
        self.dirty = YES;
        [self capture];
    } else if ([message.name isEqualToString:@"interaction"] && [message.body isKindOfClass:NSString.class]) {
        NSDictionary* data =
            [NSJSONSerialization JSONObjectWithData:[message.body dataUsingEncoding:NSUTF8StringEncoding]
                                            options:0
                                              error:nil];
        NSString* type = data[@"type"];
        double scale = self.web.pageZoom;
        if ([type isEqualToString:@"layout"]) {
            double viewport = self.pixelWidth / self.density;
            if ([data[@"wide"] boolValue]) {
                NSString* meta = data[@"meta"];
                NSRegularExpression* width =
                    [NSRegularExpression regularExpressionWithPattern:@"(?:^|[,; ])width\\s*=\\s*([0-9]+|device-width)"
                                                              options:NSRegularExpressionCaseInsensitive
                                                                error:nil];
                NSTextCheckingResult* match = [width firstMatchInString:meta
                                                                options:0
                                                                  range:NSMakeRange(0, meta.length)];
                NSString* value = match ? [meta substringWithRange:[match rangeAtIndex:1]] : nil;
                viewport = [value isEqualToString:@"device-width"] ? self.pixelWidth / self.density
                           : value                                 ? value.doubleValue
                                                                   : 980;
                if ([data[@"overview"] boolValue] || match)
                    scale = (self.pixelWidth / self.density) / std::max(1.0, viewport);
                NSRegularExpression* initial =
                    [NSRegularExpression regularExpressionWithPattern:@"initial-scale\\s*=\\s*([0-9.]+)"
                                                              options:0
                                                                error:nil];
                match = [initial firstMatchInString:meta options:0 range:NSMakeRange(0, meta.length)];
                if (match) scale = [[meta substringWithRange:[match rangeAtIndex:1]] doubleValue];
            }
            if ([data[@"initial"] intValue] > 0) scale = [data[@"initial"] doubleValue] / 100;
        } else if ([type isEqualToString:@"zoom"])
            scale = [data[@"scale"] doubleValue];
        else if ([type isEqualToString:@"pinch"])
            scale *= [data[@"ratio"] doubleValue];
        if (scale > 0 && scale != self.web.pageZoom) {
            self.web.pageZoom = std::clamp(scale, .05, 5.0);
            self.state->Event("interaction", {},
                              "{\"type\":\"scale\",\"value\":" + std::to_string(self.web.pageZoom) + "}");
            self.dirty = YES;
            [self capture];
        }
        self.state->Event("interaction", {}, Utf8(message.body));
    } else if ([message.name isEqualToString:@"storage"] && [message.body isKindOfClass:NSString.class])
        self.state->Event("storage", {}, Utf8(message.body));
}

// Chromium 30 runs beforeunload for every main-frame navigation that replaces
// the document (application loads, reload, history, links, forms), after the
// shouldOverrideUrlLoading decision, and prompts whenever returnValue is set.
// The reported URL is WebContents::GetURL(): the pending entry for application
// loads, the committed page for navigations the page started.
- (void)beforeUnload:(WKNavigationAction*)action application:(BOOL)application then:(void (^)(BOOL))next {
    NSURL* from = self.web.URL;
    NSURL* to = action.request.URL;
    BOOL sameDocument = NO;
    if (from && to.fragment && action.navigationType != WKNavigationTypeReload &&
        ![action.request.HTTPMethod isEqualToString:@"POST"]) {
        NSURLComponents* a = [NSURLComponents componentsWithURL:from resolvingAgainstBaseURL:NO];
        NSURLComponents* b = [NSURLComponents componentsWithURL:to resolvingAgainstBaseURL:NO];
        a.fragment = nil;
        b.fragment = nil;
        sameDocument = a.URL && [a.URL isEqual:b.URL];
    }
    if (self.closed || !from || !action.targetFrame.mainFrame || sameDocument) {
        next(!self.closed);
        return;
    }
    __weak OGPlayWebContent* weakSelf = self;
    [self.web evaluateJavaScript:@"window.__ogplayUnload?window.__ogplayUnload():null"
               completionHandler:^(id value, NSError*) {
                   OGPlayWebContent* live = weakSelf;
                   if (!live || live.closed) {
                       next(NO);
                       return;
                   }
                   if (![value isKindOfClass:NSString.class]) {
                       next(YES);
                       return;
                   }
                   NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++live.sequence];
                   NSString* target = to.absoluteString;
                   NSString* reported = application ? target : from.absoluteString;
                   live.replies[key] = ^(NSString* reply) {
                       OGPlayWebContent* current = weakSelf;
                       if (!reply && current && !current.closed) {
                           [current.web evaluateJavaScript:@"window.__ogplayUnload&&window.__ogplayUnload(false)"
                                         completionHandler:nil];
                           current.state->Event("unload-cancelled", {}, Utf8(target));
                       }
                       next(reply != nil);
                   };
                   live.state->Event("beforeunload", Utf8(key), Utf8(value), Utf8(reported));
               }];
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
    __weak OGPlayWebContent* weakSelf = self;
    if (application || [action.request.HTTPMethod isEqualToString:@"POST"] || [scheme isEqualToString:@"about"] ||
        [scheme isEqualToString:@"data"]) {
        [self beforeUnload:action
               application:application
                      then:^(BOOL proceed) {
                          OGPlayWebContent* live = weakSelf;
                          if (!proceed || !live || live.closed) {
                              handler(WKNavigationActionPolicyCancel);
                              return;
                          }
                          live.inlineNavigation = NO;
                          [live installScripts:action.request.URL entering:YES];
                          handler(WKNavigationActionPolicyAllow);
                      }];
        return;
    }
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.decisions[key] = ^(WKNavigationActionPolicy policy) {
        OGPlayWebContent* live = weakSelf;
        if (policy != WKNavigationActionPolicyAllow || !live || live.closed) {
            handler(WKNavigationActionPolicyCancel);
            return;
        }
        [live beforeUnload:action
               application:NO
                      then:^(BOOL proceed) {
                          OGPlayWebContent* current = weakSelf;
                          if (!proceed || !current || current.closed) {
                              handler(WKNavigationActionPolicyCancel);
                              return;
                          }
                          [current installScripts:action.request.URL entering:YES];
                          handler(WKNavigationActionPolicyAllow);
                      }];
    };
    self.state->Event("navigation", Utf8(key), Utf8(url), action.targetFrame.mainFrame ? "main" : "subframe");
}

- (void)webView:(WKWebView*)web
    didReceiveAuthenticationChallenge:(NSURLAuthenticationChallenge*)challenge
                    completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential*))completion {
    NSString* method = challenge.protectionSpace.authenticationMethod;
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    if ([method isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        NSURLCredential* trusted = [NSURLCredential credentialForTrust:trust];
        SecCertificateRef certificate = SecTrustGetCertificateAtIndex(trust, 0);
        NSData* der = certificate ? CFBridgingRelease(SecCertificateCopyData(certificate)) : nil;
        if (self.proxyCertificate) {
            const BOOL exact = [der isEqualToData:self.proxyCertificate];
            completion(exact ? NSURLSessionAuthChallengeUseCredential
                             : NSURLSessionAuthChallengeCancelAuthenticationChallenge,
                       exact ? trusted : nil);
            return;
        }
        NSString* fingerprint = [der base64EncodedStringWithOptions:0];
        NSString* preference = [NSString stringWithFormat:@"%@:%ld:%@", challenge.protectionSpace.host,
                                                          (long)challenge.protectionSpace.port, fingerprint];
        if (SecTrustEvaluateWithError(trust, nullptr) || [self.sslAllowed containsObject:preference]) {
            self.state->Event("certificate", {}, Utf8(fingerprint));
            completion(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
            return;
        }
        __weak OGPlayWebContent* weakSelf = self;
        auto state = self.state;
        NSMutableSet* allowed = self.sslAllowed;
        self.replies[key] = ^(NSString* value) {
            if (value) {
                [allowed addObject:preference];
                state->Event("certificate", {}, Utf8(fingerprint));
            }
            if (!value) weakSelf.authError = -11;
            completion(value ? NSURLSessionAuthChallengeUseCredential
                             : NSURLSessionAuthChallengeCancelAuthenticationChallenge,
                       value ? trusted : nil);
        };
        self.state->Event("ssl", Utf8(key), Utf8(fingerprint),
                          Utf8(web.URL.absoluteString
                                   ? web.URL.absoluteString
                                   : [NSString stringWithFormat:@"https://%@:%ld/", challenge.protectionSpace.host,
                                                                (long)challenge.protectionSpace.port]));
    } else if ([method isEqualToString:NSURLAuthenticationMethodHTTPBasic] ||
               [method isEqualToString:NSURLAuthenticationMethodHTTPDigest]) {
        self.replies[key] = ^(NSString* value) {
            NSArray* pair = value
                                ? [NSJSONSerialization JSONObjectWithData:[value dataUsingEncoding:NSUTF8StringEncoding]
                                                                  options:0
                                                                    error:nil]
                                : nil;
            NSURLCredential* credential = pair.count == 2
                                              ? [NSURLCredential credentialWithUser:pair[0]
                                                                           password:pair[1]
                                                                        persistence:NSURLCredentialPersistenceNone]
                                              : nil;
            completion(credential ? NSURLSessionAuthChallengeUseCredential
                                  : NSURLSessionAuthChallengeCancelAuthenticationChallenge,
                       credential);
        };
        NSData* data = [NSJSONSerialization dataWithJSONObject:@{
            @"host" : challenge.protectionSpace.host,
            @"realm" : challenge.protectionSpace.realm ? challenge.protectionSpace.realm : @"",
            @"retry" : @(challenge.previousFailureCount)
        }
                                                       options:0
                                                         error:nil];
        self.state->Event("auth", Utf8(key), Utf8([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]));
    } else
        completion(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}

- (void)webView:(WKWebView*)web
    decidePolicyForNavigationResponse:(WKNavigationResponse*)response
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))handler {
    NSHTTPURLResponse* http =
        [response.response isKindOfClass:NSHTTPURLResponse.class] ? (NSHTTPURLResponse*)response.response : nil;
    NSString* disposition = [http valueForHTTPHeaderField:@"Content-Disposition"];
    if (!response.canShowMIMEType || [disposition.lowercaseString hasPrefix:@"attachment"]) {
        NSData* data = [NSJSONSerialization dataWithJSONObject:@{
            @"url" : response.response.URL.absoluteString ? response.response.URL.absoluteString : @"",
            @"mime" : response.response.MIMEType ? response.response.MIMEType : @"",
            @"disposition" : disposition ? disposition : @"",
            @"length" : @(response.response.expectedContentLength)
        }
                                                       options:0
                                                         error:nil];
        self.state->Event("download", {}, Utf8([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]));
        handler(WKNavigationResponsePolicyCancel);
        return;
    }
    handler(WKNavigationResponsePolicyAllow);
}

- (WKWebView*)webView:(WKWebView*)web
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)action
                    windowFeatures:(WKWindowFeatures*)features {
    if (!self.multipleWindows) {
        self.appNavigation = action.request.URL.absoluteString;
        [web loadRequest:action.request];
        return nil;
    }
    OGPlayWebContent* child = [OGPlayWebContent new];
    child.state = std::make_shared<Shared>();
    child.network = self.network;
    child.proxyCertificate = self.proxyCertificate;
    child.resources = [NSMutableDictionary new];
    child.decisions = [NSMutableDictionary new];
    child.replies = [NSMutableDictionary new];
    child.children = [NSMutableDictionary new];
    child.pending = [NSMutableArray new];
    child.initializedOrigins = [NSMutableSet new];
    child.sslAllowed = [NSMutableSet new];
    child.density = self.density;
    child.pixelWidth = self.pixelWidth;
    child.pixelHeight = self.pixelHeight;
    child.visible = YES;
    child.ready = NO;
    child.rules = self.rules;
    WKUserContentController* controller = [WKUserContentController new];
    for (WKUserScript* script in web.configuration.userContentController.userScripts)
        [controller addUserScript:script];
    for (NSString* name in @[ @"dirty", @"storage", @"interaction" ])
        [controller addScriptMessageHandler:child name:name];
    if (child.rules) [controller addContentRuleList:child.rules];
    configuration.userContentController = controller;
    child.web = [[OGPlayWebView alloc] initWithFrame:web.frame configuration:configuration];
    [WebHosts() setObject:child forKey:child.web];
    child.web.navigationDelegate = child;
    child.web.UIDelegate = child;
    [child.web addObserver:child forKeyPath:@"title" options:0 context:nullptr];
    [child.web addObserver:child forKeyPath:@"estimatedProgress" options:0 context:nullptr];
    child.observing = YES;
    NSString* key = [NSString stringWithFormat:@"%lu", (unsigned long)++self.sequence];
    self.children[key] = child;
    __weak OGPlayWebContent* weakSelf = self;
    self.replies[key] = ^(NSString* value) {
        if (!value) {
            [child close];
            [weakSelf.children removeObjectForKey:key];
        }
    };
    self.state->Event("window", Utf8(key), Utf8(action.request.URL.absoluteString),
                      action.navigationType == WKNavigationTypeLinkActivated ? "true" : "false");
    return child.web;
}

- (void)webViewDidClose:(WKWebView*)web {
    self.state->Event("close-window");
}

- (void)webView:(WKWebView*)web didStartProvisionalNavigation:(WKNavigation*)navigation {
    self.authError = 0;
    self.state->Event("started", {}, Utf8(web.URL.absoluteString));
    self.state->Event("progress", "0");
}

- (void)webView:(WKWebView*)web didFinishNavigation:(WKNavigation*)navigation {
    NSMutableArray* items = [NSMutableArray new];
    WKBackForwardList* list = web.backForwardList;
    NSMutableArray* entries = [list.backList mutableCopy];
    if (list.currentItem) [entries addObject:list.currentItem];
    [entries addObjectsFromArray:list.forwardList];
    for (WKBackForwardListItem* item in entries)
        [items addObject:@[ item.URL.absoluteString ? item.URL.absoluteString : @"", item.title ? item.title : @"" ]];
    NSData* history = [NSJSONSerialization dataWithJSONObject:items options:0 error:nil];
    self.state->Event("history", std::to_string(list.backList.count),
                      Utf8([[NSString alloc] initWithData:history encoding:NSUTF8StringEncoding]));
    self.state->Event("title", {}, Utf8(web.title));
    self.state->Event("progress", "100");
    if (@available(iOS 15.0, *)) {
        if (web.interactionState) {
            NSData* session = [NSKeyedArchiver archivedDataWithRootObject:web.interactionState
                                                    requiringSecureCoding:YES
                                                                    error:nil];
            std::lock_guard lock(self.state->mutex);
            self.state->session = Utf8([session base64EncodedStringWithOptions:0]);
        }
    }
    self.state->Event("finished", {}, Utf8(web.URL.absoluteString));
    self.dirty = YES;
    [self capture];
}

- (void)webView:(WKWebView*)web didFailProvisionalNavigation:(WKNavigation*)navigation withError:(NSError*)error {
    if (error.code == NSURLErrorCancelled && !self.authError) return;
    NSString* url = error.userInfo[NSURLErrorFailingURLStringErrorKey];
    if (!url) url = web.URL.absoluteString;
    const char* code = "-1";
    switch (error.code) {
    case NSURLErrorFileDoesNotExist: code = "-14"; break;
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed: code = "-2"; break;
    case NSURLErrorUserAuthenticationRequired:
    case NSURLErrorUserCancelledAuthentication: code = "-4"; break;
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNetworkConnectionLost: code = "-6"; break;
    case NSURLErrorTimedOut: code = "-8"; break;
    case NSURLErrorHTTPTooManyRedirects: code = "-9"; break;
    case NSURLErrorUnsupportedURL: code = "-10"; break;
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateHasUnknownRoot:
    case NSURLErrorServerCertificateNotYetValid: code = "-11"; break;
    }
    std::string authCode;
    if (self.authError) {
        authCode = std::to_string(self.authError);
        code = authCode.c_str();
        self.authError = 0;
    }
    self.state->Event("error", code, Utf8(url), Utf8(error.localizedDescription));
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
    const int pixelWidth = self.pixelWidth, pixelHeight = self.pixelHeight;
    config.snapshotWidth = @(pixelWidth);
    // Match guest pixels independently of the monitor backing scale.
    [self.web
        takeSnapshotWithConfiguration:config
                    completionHandler:^(HostImage* image, NSError* error) {
                        self.snapshotPending = NO;
                        if (self.closed) return;
                        if (image && !error) {
                            ogplay::hal::WebContentFrame frame;
                            {
                                std::lock_guard lock(self.state->mutex);
                                frame = std::move(self.state->spare);
                            }
                            frame.width = pixelWidth;
                            frame.height = pixelHeight;
                            frame.argb.resize(static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height));
                            CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
                            CGContextRef context = CGBitmapContextCreate(
                                frame.argb.data(), static_cast<size_t>(frame.width), static_cast<size_t>(frame.height),
                                8, static_cast<size_t>(frame.width) * 4, space,
                                static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) |
                                    kCGBitmapByteOrder32Little);
                            CGColorSpaceRelease(space);
                            if (context) {
#if TARGET_OS_IOS
                                CGImageRef cg = image.CGImage;
#else
                    CGImageRef cg = [image CGImageForProposedRect:nullptr context:nil hints:nil];
#endif
                                CGContextClearRect(context, CGRectMake(0, 0, frame.width, frame.height));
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
                                    if (self.state->frame) self.state->spare = std::move(*self.state->frame);
                                    self.state->frame = std::move(frame);
                                }
                                self.state->Event("frame");
                            }
                        }
                        if (self.dirty) [self capture];
                    }];
}

- (void)close {
    if (self.forward) {
        [self.forward close];
        self.forward = nil;
    }
    if (self.closed) return;
    self.closed = YES;
    for (OGPlayWebContent* child in self.children.allValues)
        [child close];
    [self.children removeAllObjects];
    if (self.observing) {
        [self.web removeObserver:self forKeyPath:@"title"];
        [self.web removeObserver:self forKeyPath:@"estimatedProgress"];
        self.observing = NO;
    }
    [self.web stopLoading];
    self.web.navigationDelegate = nil;
    self.web.UIDelegate = nil;
    for (void (^reply)(NSString*) in self.replies.allValues)
        reply(nil);
    [self.replies removeAllObjects];
    [self.web.configuration.userContentController removeAllScriptMessageHandlers];
    for (id value in self.decisions.allValues) {
        void (^block)(WKNavigationActionPolicy) = value;
        block(WKNavigationActionPolicyCancel);
    }
    [self.decisions removeAllObjects];
    [self.resources removeAllObjects];
    [self.pending removeAllObjects];
    [WebHosts() removeObjectForKey:self.web];
    [self.web removeFromSuperview];
    self.web = nil;
    self.window = nil;
}

@end

namespace ogplay::hal {
namespace {
class MacWebContentStorage final : public WebContentStorage {
public:
    explicit MacWebContentStorage(std::string directory) {
        state_ = [NSMutableDictionary new];
        auto state = state_;
        Main([state, directory = std::move(directory)] {
            WKWebsiteDataStore* store;
            if (@available(macOS 14.0, iOS 17.0, *)) {
                if (!directory.empty()) {
                    NSString* root = Text(directory).stringByStandardizingPath;
                    if (!root.isAbsolutePath)
                        root = [[NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:root]
                            stringByStandardizingPath];
                    NSString* marker = [root stringByAppendingPathComponent:@".ogplay-webview-profile.plist"];
                    NSDictionary* profile = [NSDictionary dictionaryWithContentsOfFile:marker];
                    NSUUID* identifier = [profile[@"root"] isEqualToString:root]
                                             ? [[NSUUID alloc] initWithUUIDString:profile[@"id"]]
                                             : nil;
                    if (!identifier) {
                        identifier = NSUUID.UUID;
                        [@{@"root" : root, @"id" : identifier.UUIDString} writeToFile:marker atomically:YES];
                    }
                    // Creating the store initializes WebKit's main RunLoop for background removal callbacks.
                    store = [WKWebsiteDataStore dataStoreForIdentifier:identifier];
                    const auto userData = HostUserDataDirectory();
                    if (userData && !userData->empty()) {
                        NSString* registryPath = Text((*userData / "webview-profiles.plist").string());
                        [[NSFileManager defaultManager]
                                  createDirectoryAtPath:registryPath.stringByDeletingLastPathComponent
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
                        NSMutableDictionary* registry =
                            [[NSDictionary dictionaryWithContentsOfFile:registryPath] mutableCopy];
                        if (!registry) registry = [NSMutableDictionary new];
                        for (NSString* key in registry.allKeys) {
                            NSString* registeredRoot = registry[key];
                            NSDictionary* registered = [NSDictionary
                                dictionaryWithContentsOfFile:
                                    [registeredRoot stringByAppendingPathComponent:@".ogplay-webview-profile.plist"]];
                            if (![registered[@"id"] isEqualToString:key] ||
                                ![registered[@"root"] isEqualToString:registeredRoot]) {
                                NSUUID* obsolete = [[NSUUID alloc] initWithUUIDString:key];
                                if (obsolete) {
                                    // Retain failed deletions for retry at the next initialization.
                                    [WKWebsiteDataStore
                                        removeDataStoreForIdentifier:obsolete
                                                   completionHandler:^(NSError* error) {
                                                       if (!error) {
                                                           NSMutableDictionary* latest = [[NSDictionary
                                                               dictionaryWithContentsOfFile:registryPath] mutableCopy];
                                                           [latest removeObjectForKey:key];
                                                           [latest writeToFile:registryPath atomically:YES];
                                                       }
                                                   }];
                                }
                            }
                        }
                        registry[identifier.UUIDString] = root;
                        [registry writeToFile:registryPath atomically:YES];
                    }
                } else
                    store = [WKWebsiteDataStore nonPersistentDataStore];
            } else
                store = [WKWebsiteDataStore nonPersistentDataStore];
            state[@"store"] = store;
        });
    }

    ~MacWebContentStorage() override {
        auto state = state_;
        Main([state] { [state removeAllObjects]; });
    }

    WKWebsiteDataStore* Store() { return state_[@"store"]; }  // Main queue only.

    bool ProxyMatches(std::uint16_t port, const std::string& user) {
        return [state_[@"proxyPort"] unsignedIntValue] == port && [state_[@"proxyUser"] isEqualToString:Text(user)];
    }

    void SetProxyPort(std::uint16_t port, const std::string& user) {
        state_[@"proxyPort"] = @(port);
        state_[@"proxyUser"] = Text(user);
    }

    void Command(std::string operation, std::string url, std::string value,
                 std::function<void(std::string)> complete) override {
        auto state = state_;
        Main([state, operation = std::move(operation), url = std::move(url), value = std::move(value), complete] {
            WKWebsiteDataStore* store = state[@"store"];
            if (!store) {
                complete("unavailable");
                return;
            }
            WKHTTPCookieStore* cookies = store.httpCookieStore;
            if (operation == "available") {
                complete("true");
                return;
            }
            if (operation == "set") {
                NSURL* target = [NSURL URLWithString:Text(url)];
                NSArray* values = target ? [NSHTTPCookie cookiesWithResponseHeaderFields:@{@"Set-Cookie" : Text(value)}
                                                                                  forURL:target]
                                         : @[];
                if (!values.count) {
                    complete("");
                    return;
                }
                __block NSUInteger pending = values.count;
                for (NSHTTPCookie* cookie in values)
                    [cookies setCookie:cookie
                        completionHandler:^{
                            if (!--pending) complete("");
                        }];
            } else if (operation == "accept") {
                if (@available(macOS 14.0, iOS 17.0, *))
                    [cookies setCookiePolicy:value == "true" ? WKCookiePolicyAllow : WKCookiePolicyDisallow
                           completionHandler:^{
                               complete("");
                           }];
                else
                    complete("unsupported");
            } else if (operation == "origins") {
                [store fetchDataRecordsOfTypes:[WKWebsiteDataStore allWebsiteDataTypes]
                             completionHandler:^(NSArray<WKWebsiteDataRecord*>* records) {
                                 NSMutableArray* names = [NSMutableArray new];
                                 for (WKWebsiteDataRecord* record in records)
                                     [names addObject:record.displayName];
                                 NSData* json = [NSJSONSerialization dataWithJSONObject:names options:0 error:nil];
                                 complete(Utf8([[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding]));
                             }];
            } else if (operation == "clearStorage") {
                NSSet* types =
                    [NSSet setWithObjects:WKWebsiteDataTypeLocalStorage, WKWebsiteDataTypeSessionStorage,
                                          WKWebsiteDataTypeIndexedDBDatabases, WKWebsiteDataTypeWebSQLDatabases, nil];
                [store removeDataOfTypes:types
                           modifiedSince:NSDate.distantPast
                       completionHandler:^{
                           complete("");
                       }];
            } else {
                [cookies getAllCookies:^(NSArray<NSHTTPCookie*>* all) {
                    if (operation == "get" || operation == "has") {
                        NSURL* target = [NSURL URLWithString:Text(url)];
                        NSMutableArray<NSHTTPCookie*>* matches = [NSMutableArray new];
                        for (NSHTTPCookie* cookie in all) {
                            if (cookie.expiresDate && cookie.expiresDate.timeIntervalSinceNow <= 0) continue;
                            NSString* host = target.host.lowercaseString;
                            NSString* domain = cookie.domain.lowercaseString;
                            BOOL domainCookie = [domain hasPrefix:@"."];
                            if (domainCookie) domain = [domain substringFromIndex:1];
                            BOOL match = [host isEqualToString:domain] ||
                                         (domainCookie && [host hasSuffix:[@"." stringByAppendingString:domain]]);
                            NSString* path = target.path.length ? target.path : @"/";
                            BOOL pathMatch =
                                [path isEqualToString:cookie.path] ||
                                ([path hasPrefix:cookie.path] &&
                                 ([cookie.path hasSuffix:@"/"] || (path.length > cookie.path.length &&
                                                                   [path characterAtIndex:cookie.path.length] == '/')));
                            if (operation == "has" ||
                                (match && pathMatch && (!cookie.secure || [target.scheme isEqualToString:@"https"])))
                                [matches addObject:cookie];
                        }
                        [matches sortUsingComparator:^NSComparisonResult(NSHTTPCookie* a, NSHTTPCookie* b) {
                            return a.path.length > b.path.length   ? NSOrderedAscending
                                   : a.path.length < b.path.length ? NSOrderedDescending
                                                                   : NSOrderedSame;
                        }];
                        NSMutableArray* fields = [NSMutableArray new];
                        for (NSHTTPCookie* cookie in matches)
                            [fields addObject:[NSString stringWithFormat:@"%@=%@", cookie.name, cookie.value]];
                        complete(operation == "has" ? (matches.count ? "true" : "false")
                                                    : Utf8([fields componentsJoinedByString:@"; "]));
                    } else {
                        NSMutableArray* remove = [NSMutableArray new];
                        for (NSHTTPCookie* cookie in all)
                            if (operation == "removeAll" || (operation == "removeSession" && cookie.sessionOnly) ||
                                (operation == "removeExpired" && cookie.expiresDate &&
                                 cookie.expiresDate.timeIntervalSinceNow <= 0))
                                [remove addObject:cookie];
                        if (!remove.count) {
                            complete("");
                            return;
                        }
                        __block NSUInteger pending = remove.count;
                        for (NSHTTPCookie* cookie in remove)
                            [cookies deleteCookie:cookie
                                completionHandler:^{
                                    if (!--pending) complete("");
                                }];
                    }
                }];
            }
        });
    }

private:
    NSMutableDictionary* state_;
};

class MacWebContent final : public WebContent {
public:
    explicit MacWebContent(bool network, std::shared_ptr<MacWebContentStorage> storage, WebContentProxy proxy)
        : state_(std::make_shared<Shared>()), host_([OGPlayWebContent new]), storage_(std::move(storage)) {
        auto host = host_;
        auto state = state_;
        auto data = storage_;
        Main([host, state, network, data, proxy = std::move(proxy)] {
#if !TARGET_OS_IOS
            [NSApplication sharedApplication];
#endif
            host.state = state;
            host.network = network;
            host.density = 1;
            host.resources = [NSMutableDictionary new];
            host.decisions = [NSMutableDictionary new];
            host.replies = [NSMutableDictionary new];
            host.children = [NSMutableDictionary new];
            host.sslAllowed = [NSMutableSet new];
            host.pending = [NSMutableArray new];
            host.initializedOrigins = [NSMutableSet new];
            WKWebViewConfiguration* config = [WKWebViewConfiguration new];
            config.websiteDataStore = data->Store();
            if (@available(macOS 14.0, iOS 17.0, *)) {
                if (proxy.port) {
                    // The configuration is shared by every view using this store.
                    if (!data->ProxyMatches(proxy.port, proxy.username)) {
                        auto endpoint = nw_endpoint_create_host("127.0.0.1", std::to_string(proxy.port).c_str());
                        auto connection = nw_proxy_config_create_http_connect(endpoint, nullptr);
                        nw_proxy_config_set_username_and_password(connection, proxy.username.c_str(),
                                                                  proxy.password.c_str());
                        nw_proxy_config_set_failover_allowed(connection, false);
                        config.websiteDataStore.proxyConfigurations = @[ connection ];
                        data->SetProxyPort(proxy.port, proxy.username);
                    }
                    host.proxyCertificate = [NSData dataWithBytes:proxy.certificate.data()
                                                           length:proxy.certificate.size()];
                }
            }
            [config setURLSchemeHandler:host forURLScheme:@"ogfile"];
            [config setURLSchemeHandler:host forURLScheme:@"ogcontent"];
            [config.userContentController addScriptMessageHandler:host name:@"dirty"];
            [config.userContentController addScriptMessageHandler:host name:@"storage"];
            [config.userContentController addScriptMessageHandler:host name:@"interaction"];
            host.web = [[OGPlayWebView alloc] initWithFrame:CGRectMake(0, 0, 1, 1) configuration:config];
            [WebHosts() setObject:host forKey:host.web];
            host.web.navigationDelegate = host;
            host.web.UIDelegate = host;
            [host.web addObserver:host forKeyPath:@"title" options:0 context:nullptr];
            [host.web addObserver:host forKeyPath:@"estimatedProgress" options:0 context:nullptr];
            host.observing = YES;
            if (@available(iOS 15.0, *)) host.web.underPageBackgroundColor = [HostColor clearColor];
            [host attach];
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
                                      host.rules = list;
                                      [host.web.configuration.userContentController addContentRuleList:list];
                                      host.ready = YES;
                                      [host drain];
                                  }];
        });
        active_web_contents.fetch_add(1, std::memory_order_relaxed);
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
        active_web_contents.fetch_sub(1, std::memory_order_relaxed);
    }

    void Run(std::function<void(OGPlayWebContent*)> fn) {
        auto host = host_;
        Main([host, fn] {
            OGPlayWebContent* target = host.forward ? host.forward : host;
            if (target.closed) return;
            __weak OGPlayWebContent* weak = target;
            [target.pending addObject:^{
                OGPlayWebContent* live = weak;
                if (live && !live.closed) fn(live);
            }];
            [target drain];
        });
    }

    void Respond(std::function<void(OGPlayWebContent*)> fn) {
        auto host = host_;
        Main([host, fn] {
            OGPlayWebContent* target = host.forward ? host.forward : host;
            if (!target.closed) fn(target);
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
            NSURL* target = [NSURL URLWithString:Text(base_url)];
            NSURLResponse* response = [[NSURLResponse alloc] initWithURL:target
                                                                MIMEType:Text(mime)
                                                   expectedContentLength:static_cast<NSInteger>(data.size())
                                                        textEncodingName:Text(encoding)];
            if (@available(iOS 15.0, *)) {
                [h.web loadSimulatedRequest:[NSURLRequest requestWithURL:target]
                                   response:response
                               responseData:[NSData dataWithBytes:data.data() length:data.size()]];
            } else {
                [h.web loadData:[NSData dataWithBytes:data.data() length:data.size()]
                                 MIMEType:Text(mime)
                    characterEncodingName:Text(encoding)
                                  baseURL:target];
            }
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
            [h attach];
            h.pixelWidth = width;
            h.pixelHeight = height;
            h.density = density;
            h.visible = visible;
            CGRect bounds = CGRectMake(0, 0, width / density, height / density);

            h.web.frame = bounds;
            h.web.configuration.preferences.javaScriptEnabled = javascript;
            h.web.customUserAgent = Text(user_agent);

            NSString* script = [NSString
                stringWithFormat:
                    @"%@Object.defineProperty(window,'devicePixelRatio',{get:()=>%g});%@;const dirty=()=>window.webkit.messageHandlers.dirty.postMessage(0);addEventListener('load',dirty,true);addEventListener('scroll',dirty);addEventListener('resize',dirty);new MutationObserver(dirty).observe(document,{subtree:true,childList:true,attributes:true,characterData:true});const raf=requestAnimationFrame.bind(window);window.requestAnimationFrame=f=>raf(t=>{f(t);dirty()});for(const name of ['fillRect','clearRect','strokeRect','drawImage','fill','stroke','fillText','strokeText','putImageData']){const f=CanvasRenderingContext2D.prototype[name];CanvasRenderingContext2D.prototype[name]=function(...a){const r=f.apply(this,a);dirty();return r}}let animating=false;const animations=()=>{dirty();if(document.getAnimations().some(a=>a.playState==='running'))raf(animations);else animating=false};for(const e of ['animationstart','transitionrun'])addEventListener(e,()=>{if(!animating){animating=true;raf(animations)}},true);",
                    kPageShims, static_cast<double>(density), Text(document_script)];
            h.documentScript = script;
            [h installScripts:h.web.URL entering:NO];
            h.dirty = YES;
            [h capture];
        });
    }

    void SetEventWake(std::function<void()> wake) override {
        std::lock_guard lock(state_->mutex);
        state_->wake = std::move(wake);
        if (!state_->events.empty() && state_->wake) state_->wake();
    }

    void Reply(std::string id, std::optional<std::string> value) override {
        auto host = host_;
        Main([host, id = std::move(id), value = std::move(value)] {
            OGPlayWebContent* h = host.forward ? host.forward : host;
            void (^reply)(NSString*) = h.replies[Text(id)];
            if (reply) {
                [h.replies removeObjectForKey:Text(id)];
                reply(value ? Text(*value) : nil);
            }
        });
    }

    std::string SessionState() override {
        std::lock_guard lock(state_->mutex);
        return state_->session;
    }

    void RestoreSession(std::string state) override {
        Run([state = std::move(state)](OGPlayWebContent* h) {
            NSData* data = [[NSData alloc] initWithBase64EncodedString:Text(state) options:0];
            if (@available(iOS 15.0, *)) {
                Class sessionClass = [h.web.interactionState class];
                id session = data && sessionClass
                                 ? [NSKeyedUnarchiver unarchivedObjectOfClass:sessionClass fromData:data error:nil]
                                 : nil;
                if (session) {
                    h.web.interactionState = session;
                    WKBackForwardListItem* item = h.web.backForwardList.currentItem;
                    // setInteractionState starts restoration itself; issuing a second
                    // goTo(currentItem) cancels that provisional restoration.
                    if (item) h.appNavigation = item.URL.absoluteString;
                } else
                    h.state->Event("error", "-1", {}, "Invalid WebView session state");
            } else
                h.state->Event("error", "-1", {}, "WebView session restoration requires iOS 15");
        });
    }

    void Navigate(int steps) override {
        Run([=](OGPlayWebContent* h) {
            if (steps == 0) {
                h.appNavigation = h.web.URL.absoluteString;
                [h.web reload];
                return;
            }
            WKBackForwardListItem* item = [h.web.backForwardList itemAtIndex:steps];
            if (item) {
                h.appNavigation = item.URL.absoluteString;
                [h.web goToBackForwardListItem:item];
            }
        });
    }

    void AdoptWindow(WebContent& opener, std::string id) override {
        auto source = static_cast<MacWebContent&>(opener).host_;
        auto host = host_;
        auto state = state_;
        Main([source, host, state, id = std::move(id)] {
            OGPlayWebContent* parent = source.forward ? source.forward : source;
            OGPlayWebContent* child = parent.children[Text(id)];
            if (!child) return;
            [parent.children removeObjectForKey:Text(id)];
            [parent.replies removeObjectForKey:Text(id)];
            [host close];
            host.forward = child;
            auto previous = child.state;
            {
                std::scoped_lock lock(state->mutex, previous->mutex);
                for (auto& event : previous->events)
                    state->events.push_back(std::move(event));
                previous->events.clear();
                child.state = state;
                if (!state->events.empty() && state->wake) state->wake();
            }
            child.ready = YES;
            [child attach];
            [child drain];
        });
    }

    void Pause(bool paused) override {
        Respond([=](OGPlayWebContent* h) {
            if (@available(iOS 15.0, *)) [h.web setAllMediaPlaybackSuspended:paused completionHandler:nil];
            [h.web evaluateJavaScript:paused ? @"window.__ogplayPause&&window.__ogplayPause(true)"
                                             : @"window.__ogplayPause&&window.__ogplayPause(false)"
                    completionHandler:nil];
        });
    }

    void DataCommand(std::string command, std::string id) override {
        Respond([command = std::move(command), id = std::move(id)](OGPlayWebContent* h) {
            if (command == "proxySslCancel")
                h.authError = -11;
            else if (command == "multipleWindows")
                h.multipleWindows = id == "true";
            else if (command == "autoWindows")
                h.web.configuration.preferences.javaScriptCanOpenWindowsAutomatically = id == "true";
            else if (command == "archive") {
                [h.web createWebArchiveDataWithCompletionHandler:^(NSData* data, NSError* error) {
                    h.state->Event("archive", id, error ? "" : Utf8([data base64EncodedStringWithOptions:0]));
                }];
            } else if (command == "freeMemory") {
                std::lock_guard lock(h.state->mutex);
                h.state->frame.reset();
                h.state->spare = {};
            } else if (command == "clearSsl")
                [h.sslAllowed removeAllObjects];
            else if (command == "clearCache" || command == "clearMemoryCache") {
                NSSet* types = command == "clearCache" ? [NSSet setWithObjects:WKWebsiteDataTypeDiskCache,
                                                                               WKWebsiteDataTypeMemoryCache, nil]
                                                       : [NSSet setWithObject:WKWebsiteDataTypeMemoryCache];
                [h.web.configuration.websiteDataStore removeDataOfTypes:types
                                                          modifiedSince:NSDate.distantPast
                                                      completionHandler:^{
                                                      }];
            }
        });
    }

    void Background(std::uint32_t argb) override {
        if ((argb >> 24U) < 255U) state_->Event("degraded", {}, "WebView.transparentSnapshot");
        Run([=](OGPlayWebContent* h) {
#if TARGET_OS_IOS
            h.web.backgroundColor = [UIColor colorWithRed:((argb >> 16) & 255) / 255.0
                                                    green:((argb >> 8) & 255) / 255.0
                                                     blue:(argb & 255) / 255.0
                                                    alpha:(argb >> 24) / 255.0];
            if (@available(iOS 15.0, *)) h.web.underPageBackgroundColor = h.web.backgroundColor;
#else
            h.web.underPageBackgroundColor = [NSColor colorWithSRGBRed:((argb >> 16) & 255) / 255.0
                                                                 green:((argb >> 8) & 255) / 255.0
                                                                  blue:(argb & 255) / 255.0
                                                                 alpha:(argb >> 24) / 255.0];
#endif
            h.dirty = YES;
            [h capture];
        });
    }

    void Stop() override {
        Run([](OGPlayWebContent* h) { [h.web stopLoading]; });
    }

    void Pointer(int action, float x, float y) override {
        Run([=](OGPlayWebContent* h) {
#if TARGET_OS_IOS
            if (action == 0) {
                h.pointerPosition = CGPointMake(x, y);
                h.dragging = NO;
            } else if (action == 1 && !h.dragging) {
                // elementFromPoint consumes viewport CSS coordinates, including the page's initial scale.
                NSString* script = [NSString
                    stringWithFormat:
                        @"(()=>{const v=window.visualViewport;document.elementFromPoint(%g*v.width,%g*v.height)?.click()})()",
                        double(x) / h.pixelWidth, double(y) / h.pixelHeight];
                h.busy = YES;
                [h.web evaluateJavaScript:script
                        completionHandler:^(::id, NSError*) {
                            h.dirty = YES;
                            [h capture];
                            h.busy = NO;
                            [h drain];
                        }];
                return;
            } else if (action == 2) {
#else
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
                h.pointerPosition = CGPointMake(x, y);
                h.dragging = NO;
                [h.web mouseDown:event];
            } else if (action == 1)
                [h.web mouseUp:event];
            else if (action == 2) {
#endif
                float dx = static_cast<float>(h.pointerPosition.x) - x,
                      dy = static_cast<float>(h.pointerPosition.y) - y;
                if (h.dragging || std::abs(dx) + std::abs(dy) > 8) {
                    h.dragging = YES;
                    NSString* scroll =
                        [NSString stringWithFormat:@"window.scrollBy(%g,%g)", static_cast<double>(dx / h.density),
                                                   static_cast<double>(dy / h.density)];
                    [h.web evaluateJavaScript:scroll completionHandler:nil];
                    h.pointerPosition = CGPointMake(x, y);
                }
#if !TARGET_OS_IOS
                [h.web mouseDragged:event];
#endif
            }
            h.dirty = YES;
            [h capture];
        });
    }

    void Focus(bool focused) override {
#if TARGET_OS_IOS
        Run([=](OGPlayWebContent* h) {
            if (focused)
                [h.web becomeFirstResponder];
            else
                [h.web resignFirstResponder];
        });
#else
        Run([=](OGPlayWebContent* h) { [h.window makeFirstResponder:focused ? h.web : nil]; });
#endif
    }

    void NavigationDecision(std::string id, bool allow) override {
        Respond([=](OGPlayWebContent* h) {
            void (^block)(WKNavigationActionPolicy) = h.decisions[Text(id)];
            if (block) {
                [h.decisions removeObjectForKey:Text(id)];
                block(allow ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
            }
        });
    }

    void Resource(std::string id, std::string mime, std::string encoding,
                  std::optional<std::vector<std::byte>> data) override {
        Respond([id = std::move(id), mime = std::move(mime), encoding = std::move(encoding),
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

    void RecycleFrame(WebContentFrame frame) override {
        std::lock_guard lock(state_->mutex);
        if (frame.argb.capacity() > state_->spare.argb.capacity()) state_->spare = std::move(frame);
    }

private:
    std::shared_ptr<Shared> state_;
    OGPlayWebContent* host_;
    std::shared_ptr<MacWebContentStorage> storage_;
};
}  // namespace

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory) {
    return std::make_shared<MacWebContentStorage>(std::move(directory));
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory, WebContentProxy) {
    return CreateWebContentStorage(std::move(directory));
}

std::unique_ptr<WebContent> CreateWebContent(bool network_allowed, std::shared_ptr<WebContentStorage> storage,
                                             WebContentProxy proxy) {
    if (!NSClassFromString(@"WKWebView")) return {};
#if !TARGET_OS_IOS
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session) return {};
    CFRelease(session);
#endif
    if (!storage) storage = CreateWebContentStorage({});
    return std::make_unique<MacWebContent>(network_allowed, std::static_pointer_cast<MacWebContentStorage>(storage),
                                           std::move(proxy));
}

bool WebContentProxySupported() {
    if (@available(macOS 14.0, iOS 17.0, *)) return true;
    return false;
}

bool HasActiveWebContent() noexcept {
    return active_web_contents.load(std::memory_order_relaxed) != 0;
}

void PumpWebContentEvents() {
    if ([NSThread isMainThread]) {
        @autoreleasepool {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate date]];
        }
    }
}
}  // namespace ogplay::hal
