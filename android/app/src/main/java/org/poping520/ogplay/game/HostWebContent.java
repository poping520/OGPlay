package org.poping520.ogplay.game;

import android.app.Activity;
import android.graphics.Bitmap;
import android.net.Uri;
import android.net.http.SslError;
import android.os.*;
import android.util.Base64;
import android.util.Log;
import android.view.*;
import android.webkit.*;
import androidx.webkit.*;
import org.json.*;
import java.io.*;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.concurrent.*;
import java.util.function.Consumer;

/** Host-only engine. UI calls never wait for a guest; callbacks carry values through JNI. */
public final class HostWebContent {
    private static final Handler UI = new Handler(Looper.getMainLooper());
    private static final Map<Long, HostWebContent> HOSTS = new HashMap<>();
    private static final Set<Store> STORES = new HashSet<>();
    private static boolean lifecyclePaused;
    private static String proxyIdentity;
    private static CompletableFuture<Void> proxyReady;
    private final Activity activity;
    private final Store store;
    private volatile long token;
    private final boolean online;
    private final WebContentCapture capture;
    private final WebView web;
    private ScriptHandler document;
    private volatile boolean closed;
    private boolean paused, visible = true, busy, autoWindows, multipleWindows;
    private int width = 1, height = 1, authError;
    private final java.util.concurrent.atomic.AtomicInteger sequence = new java.util.concurrent.atomic.AtomicInteger();
    private float density = 1;
    private long downTime, lastTouchTime;
    private TouchPoints activeTouch;
    private String script = "", committed = "";
    private final ArrayDeque<Runnable> commands = new ArrayDeque<>();
    private final Map<String, Consumer<String>> replies = new HashMap<>();
    private final Map<String, Consumer<Boolean>> decisions = new HashMap<>();
    private final ConcurrentHashMap<String, CompletableFuture<String>> bridge = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, CompletableFuture<WebResourceResponse>> resources = new ConcurrentHashMap<>();
    private final Map<String, Uri> localOrigins = new ConcurrentHashMap<>();
    private final Map<String, Message> children = new HashMap<>();
    private boolean reloading;
    private static native long nativeNow();
    private static native void nativeEvent(long token, String[] fields);
    private static native void nativeFrame(long token, int width, int height, ByteBuffer bytes, int offset, int rowStride, int pixelStride);

    private static JSONObject json(byte[] data) {
        try { return new JSONObject(new String(data, StandardCharsets.UTF_8)); }
        catch (JSONException error) { throw new IllegalArgumentException(error); }
    }
    private static void emit(long token, String type, String id, String value, String detail) {
        nativeEvent(token, new String[]{type, id, value, detail});
    }
    private void event(String type, String id, String value, String detail) { if (!closed) emit(token, type, id, value, detail); }
    private void event(String type, String id, String value) { event(type, id, value, ""); }
    private String key() { return Long.toString(token) + ":" + sequence.incrementAndGet(); }
    private static void log(String reason) {
        Log.e("OGPlayWebView", "{\"event\":\"webview.host.failure\",\"reason\":" + JSONObject.quote(reason) + "}");
    }
    private static <T> T uiCall(Callable<T> callable) throws Exception {
        if (Looper.myLooper() == Looper.getMainLooper()) return callable.call();
        FutureTask<T> result = new FutureTask<>(callable); UI.post(result); return result.get();
    }
    private static void configureProxy(JSONObject config) {
        String identity = config.optString("username");
        if (proxyIdentity != null) {
            if (!proxyIdentity.equals(identity)) throw new IllegalStateException("WebView proxy generation changed before VM retirement");
            return;
        }
        if (!WebViewFeature.isFeatureSupported(WebViewFeature.PROXY_OVERRIDE) || !WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT))
            throw new UnsupportedOperationException("Required WebView proxy/document-start feature unavailable");
        String host = config.optString("host");
        if (!host.startsWith("127.") || host.startsWith("127.0.0.") || config.optInt("port") == 0 || identity.isEmpty() || config.optString("realm").isEmpty())
            throw new IllegalArgumentException("Invalid WebView loopback proxy identity");
        proxyIdentity = identity; proxyReady = new CompletableFuture<>();
        ProxyConfig proxy = new ProxyConfig.Builder().addProxyRule(host + ":" + config.optInt("port")).removeImplicitRules().build();
        ProxyController.getInstance().setProxyOverride(proxy, UI::post, () -> proxyReady.complete(null));
    }

    /** Storage creation only queues UI work: the caller may still own the guest execution lock. */
    public static Object createStore(Activity activity, long token, byte[] bytes) {
        Store store = new Store(token, json(bytes));
        UI.post(() -> store.initialize(activity));
        return store;
    }
    public static Object createContent(Activity activity, long token, Object storage, byte[] bytes) throws Exception {
        Store store = (Store)storage;
        return uiCall(() -> {
            if (store.failed || store.closed || store.entry == null) return null;
            HostWebContent host = new HostWebContent(activity, token, store, json(bytes));
            HOSTS.put(token, host); return host;
        });
    }

    public static final class Store {
        final long token;
        final JSONObject configuration;
        WebContentProfiles.Entry entry;
        boolean failed, closed;
        Store(long token, JSONObject configuration) { this.token = token; this.configuration = configuration; }
        void initialize(Activity activity) {
            try {
                if (configuration.optString("directory").isEmpty()) throw new UnsupportedOperationException("Loaded WebView profiles cannot be deleted in-process");
                entry = WebContentProfiles.acquire(activity, configuration.optString("directory"));
                configureProxy(configuration);
                STORES.add(this);
            } catch (Exception error) { failed = true; log(error.toString()); }
        }
        public void command(byte[] bytes, byte[] unused) {
            JSONObject request = json(bytes);
            UI.post(() -> {
                String op = request.optString("op"), id = request.optString("id");
                if (op.equals("close")) { closed = true; STORES.remove(this); if (entry != null) entry.profile.getCookieManager().flush(); return; }
                if (closed || failed || entry == null) { emit(token, "complete", id, "unavailable", ""); return; }
                CookieManager cookies = entry.profile.getCookieManager();
                String operation = request.optString("operation"), url = request.optString("url"), value = request.optString("value");
                Consumer<String> complete = result -> emit(token, "complete", id, result, "");
                switch (operation) {
                    case "available": complete.accept("true"); break;
                    case "set": cookies.setCookie(url, value, ok -> complete.accept("")); break;
                    case "get": complete.accept(Objects.toString(cookies.getCookie(url), "")); break;
                    case "has": complete.accept(Boolean.toString(cookies.hasCookies())); break;
                    case "accept": cookies.setAcceptCookie(value.equals("true")); complete.accept(""); break;
                    case "removeAll": cookies.removeAllCookies(ok -> complete.accept("")); break;
                    case "removeSession": cookies.removeSessionCookies(ok -> complete.accept("")); break;
                    case "removeExpired": cookies.removeExpiredCookie(); complete.accept(""); break;
                    case "flush": cookies.flush(); complete.accept(""); break;
                    case "clearStorage": entry.profile.getWebStorage().deleteAllData(); complete.accept(""); break;
                    default: complete.accept("unsupported");
                }
            });
        }
    }

    private HostWebContent(Activity activity, long token, Store store, JSONObject configuration) {
        this.activity = activity; this.token = token; this.store = store; this.online = configuration.optBoolean("online");
        capture = new WebContentCapture(activity, HostWebContent::nativeNow,
            (w, h, pixels, offset, row, pixel) -> { if (!closed) nativeFrame(this.token, w, h, pixels, offset, row, pixel); });
        web = new WebView(capture.context());
        WebViewCompat.setProfile(web, store.entry.name); store.entry.retain();
        WebSettings settings = web.getSettings();
        settings.setAllowFileAccess(false); settings.setAllowContentAccess(false);
        settings.setAllowFileAccessFromFileURLs(false); settings.setAllowUniversalAccessFromFileURLs(false);
        settings.setDomStorageEnabled(true); settings.setDatabaseEnabled(true);
        settings.setMixedContentMode(WebSettings.MIXED_CONTENT_ALWAYS_ALLOW);
        settings.setSafeBrowsingEnabled(false); settings.setMediaPlaybackRequiresUserGesture(false);
        settings.setSupportMultipleWindows(false);
        web.setHapticFeedbackEnabled(false);
        web.setOnLongClickListener(view -> true);
        web.setBackgroundColor(0xffffffff);
        web.addJavascriptInterface(new HostBridge(), "OGPlayHost");
        web.setWebViewClient(new Client()); web.setWebChromeClient(new Chrome());
        web.setDownloadListener((url, agent, disposition, mime, size) -> {
            JSONArray value = new JSONArray(); value.put(guestUrl(url)); value.put(agent); value.put(disposition); value.put(mime); value.put(size);
            event("download", "", value.toString());
        });
        capture.attach(web); install();
    }

    private void install() {
        if (document != null) document.remove();
        document = WebViewCompat.addDocumentStartJavaScript(web, WebContentScripts.install(script, density), Collections.singleton("*"));
    }
    private String hostUrl(String url) {
        Uri source = Uri.parse(url);
        if (!"ogfile".equals(source.getScheme()) && !"ogcontent".equals(source.getScheme())) return url;
        String host = "ogfile.ogplay.invalid";
        if ("ogcontent".equals(source.getScheme())) {
            String authority = Objects.toString(source.getEncodedAuthority(), "");
            StringBuilder name = new StringBuilder();
            for (byte b : authority.getBytes(StandardCharsets.UTF_8)) name.append(Character.forDigit((b >>> 4) & 15, 16)).append(Character.forDigit(b & 15, 16));
            host = "c" + name + ".ogcontent.ogplay.invalid";
        }
        localOrigins.put(host, source.buildUpon().path("").query(null).fragment(null).build());
        return source.buildUpon().scheme("https").encodedAuthority(host).build().toString();
    }
    private String guestUrl(String url) {
        if (url == null) return "";
        Uri target = Uri.parse(url);
        Uri source = target.getHost() == null ? null : localOrigins.get(target.getHost());
        return source == null ? url : target.buildUpon().scheme(source.getScheme()).encodedAuthority(source.getEncodedAuthority()).build().toString();
    }
    private static boolean remote(Uri uri) {
        String scheme = uri.getScheme();
        return "http".equalsIgnoreCase(scheme) || "https".equalsIgnoreCase(scheme) || "ws".equalsIgnoreCase(scheme) || "wss".equalsIgnoreCase(scheme);
    }
    private boolean self(Uri uri) { return store.configuration.optString("host").equals(uri.getHost()); }
    private static WebResourceResponse denied() {
        return new WebResourceResponse("text/plain", "UTF-8", 403, "Forbidden", Collections.emptyMap(), new ByteArrayInputStream(new byte[0]));
    }
    private void enqueue(Runnable operation) { commands.add(operation); drain(); }
    private void drain() {
        if (closed || busy || proxyReady == null || !proxyReady.isDone()) return;
        while (!busy && !closed && !commands.isEmpty()) commands.remove().run();
    }
    private void eval(String source, Consumer<String> complete) {
        web.evaluateJavascript(source, result -> { if (!closed && complete != null) complete.accept(result); });
    }
    private static String unpack(String value) {
        try { Object parsed = new JSONTokener(value).nextValue(); return parsed instanceof String ? (String)parsed : null; }
        catch (JSONException error) { return null; }
    }
    private void unload(String target, boolean application, Runnable proceed) {
        if (committed.isEmpty() || target.startsWith(committed.split("#", 2)[0] + "#")) { proceed.run(); return; }
        busy = true;
        eval("window.__ogplayUnload?window.__ogplayUnload():null", value -> {
            String message = unpack(value);
            if (message == null) { busy = false; proceed.run(); drain(); return; }
            String id = key();
            replies.put(id, answer -> {
                busy = false;
                if (answer != null) proceed.run();
                else { eval("window.__ogplayUnload&&window.__ogplayUnload(false)", null); event("unload-cancelled", "", ""); }
                drain();
            });
            event("beforeunload", id, message, guestUrl(application ? target : committed));
        });
    }
    /** A navigation the engine never sees still reports the whole sequence, as API 19 does for a failed main frame. */
    private void refuse(String target, String code, String reason) {
        event("started", "", guestUrl(target));
        event("error", code, guestUrl(target), reason);
        event("finished", "", guestUrl(target));
    }
    private void navigate(String url, String headers, byte[] post, boolean application) {
        String target = hostUrl(url);
        authError = 0;
        if (self(Uri.parse(target))) { refuse(target, "-1", "Proxy listener address is reserved"); return; }
        if (!online && remote(Uri.parse(target)) && !(Uri.parse(target).getHost() != null && localOrigins.containsKey(Uri.parse(target).getHost()))) {
            refuse(target, "-2", "Network disabled"); return;
        }
        unload(target, application, () -> {
            if (post != null) web.postUrl(target, post);
            else {
                Map<String,String> fields = new HashMap<>();
                for (String line : headers.split("\r?\n")) { int colon = line.indexOf(':'); if (colon > 0) fields.put(line.substring(0, colon), line.substring(colon+1).trim()); }
                web.loadUrl(target, fields);
            }
        });
    }
    private void refreshVisibility() {
        boolean active = !paused && !lifecyclePaused;
        if (!active || !visible) cancelTouch();
        capture.configure(width, height, density, visible && active);
        if (active) web.onResume(); else web.onPause();
        eval("window.__ogplayPause&&window.__ogplayPause(" + !active + ")", null);
    }

    private final class HostBridge {
        @JavascriptInterface public String call(String type, String value) {
            if (closed || (!type.equals("bridge") && !type.equals("storage-seed"))) return null;
            String id = key(); CompletableFuture<String> result = new CompletableFuture<>(); bridge.put(id, result);
            event(type, id, value);
            try { return result.get(); }
            catch (InterruptedException error) { Thread.currentThread().interrupt(); return null; }
            catch (ExecutionException error) { return null; }
            finally { bridge.remove(id); }
        }
        @JavascriptInterface public void post(String channel, String value) {
            if (!channel.equals("interaction")) return;
            event("interaction", "", value);
            UI.post(() -> {
                if (closed) return;
                try {
                    JSONObject data = new JSONObject(value);
                    if (data.optString("type").equals("layout")) {
                        WebSettings settings = web.getSettings();
                        settings.setUseWideViewPort(data.optBoolean("wide"));
                        settings.setLoadWithOverviewMode(data.optBoolean("overview"));
                        int initial = data.optInt("initial");
                        if (initial > 0) web.setInitialScale(initial);
                    }
                } catch (JSONException error) { log("Invalid WebView interaction message"); }
            });
        }
    }
    private final class Client extends WebViewClient {
        @Override public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            if (self(request.getUrl())) return true;
            if (!request.isForMainFrame() || !request.getMethod().equals("GET")) return false;
            String url = guestUrl(request.getUrl().toString()), id = key();
            decisions.put(id, allow -> { if (allow) navigate(url, "", null, false); });
            event("navigation", id, url, "main"); return true;
        }
        @Override public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
            Uri uri = request.getUrl();
            if (self(uri)) return denied();
            if ("file".equalsIgnoreCase(uri.getScheme()) || "content".equalsIgnoreCase(uri.getScheme())) return denied();
            if (uri.getHost() != null && localOrigins.containsKey(uri.getHost())) {
                String id = key(); CompletableFuture<WebResourceResponse> result = new CompletableFuture<>(); resources.put(id, result);
                event("resource", id, guestUrl(uri.toString()));
                try { return result.get(); }
                catch (InterruptedException error) { Thread.currentThread().interrupt(); return denied(); }
                catch (ExecutionException error) { return denied(); }
                finally { resources.remove(id); }
            }
            if (!online && remote(uri)) {
                if (request.isForMainFrame()) event("error", "-2", guestUrl(uri.toString()), "Network disabled");
                return denied();
            }
            return null; // Remote requests enter runtime/webview through the authenticated proxy.
        }
        @Override public void onPageStarted(WebView view, String url, Bitmap icon) { event("started", "", guestUrl(url)); }
        @Override public void onPageFinished(WebView view, String url) {
            committed = url; history(); event("finished", "", guestUrl(url)); refreshVisibility();
        }
        @Override public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
            if (request.isForMainFrame()) event("error", Integer.toString(authError == 0 ? error.getErrorCode() : authError), guestUrl(request.getUrl().toString()), error.getDescription().toString());
        }
        @Override public void onReceivedHttpAuthRequest(WebView view, HttpAuthHandler handler, String host, String realm) {
            JSONObject proxy = store.configuration;
            if (host.equals(proxy.optString("host")) && realm.equals(proxy.optString("realm"))) {
                boolean first = handler.useHttpAuthUsernamePassword();
                String audit = "{\"event\":\"webview.proxy.auth\",\"profile\":" + JSONObject.quote(store.entry.name)
                    + ",\"first_attempt\":" + first + "}";
                if (first) {
                    Log.i("OGPlayWebView", audit);
                    handler.proceed(proxy.optString("username"), proxy.optString("password"));
                } else {
                    Log.w("OGPlayWebView", audit);
                    handler.cancel();
                }
                return;
            }
            String id = key();
            replies.put(id, value -> {
                try {
                    if (value == null) handler.cancel();
                    else { JSONArray pair = new JSONArray(value); handler.proceed(pair.getString(0), pair.getString(1)); }
                } catch (JSONException error) { handler.cancel(); }
            });
            try {
                JSONObject auth = new JSONObject().put("host", host).put("realm", realm).put("retry", handler.useHttpAuthUsernamePassword() ? 0 : 1);
                event("auth", id, auth.toString());
            } catch (JSONException error) { handler.cancel(); replies.remove(id); }
        }
        @Override public void onReceivedSslError(WebView view, SslErrorHandler handler, SslError error) {
            byte[] der = null;
            try {
                java.security.cert.X509Certificate certificate = error.getCertificate() == null ? null : error.getCertificate().getX509Certificate();
                if (certificate != null) der = certificate.getEncoded();
            } catch (java.security.cert.CertificateEncodingException failure) {
                Log.w("OGPlayWebView", "{\"event\":\"webview.certificate.encoding_failed\"}");
            }
            byte[] trusted = Base64.decode(store.configuration.optString("certificate"), Base64.DEFAULT);
            if (der != null && Arrays.equals(der, trusted)) handler.proceed();
            else {
                String id = key();
                replies.put(id, answer -> { if (answer == null) handler.cancel(); else handler.proceed(); });
                event("ssl", id, der == null ? "" : Base64.encodeToString(der, Base64.NO_WRAP), guestUrl(error.getUrl()));
            }
            // Upstream certificate decisions belong to runtime/webview's SSL event,
            // never to a blanket engine trust override.
        }
        @Override public boolean onRenderProcessGone(WebView view, RenderProcessGoneDetail detail) {
            event("unavailable", "", "Host WebView renderer exited"); close(); return true;
        }
    }
    private final class Chrome extends WebChromeClient {
        @Override public void onProgressChanged(WebView view, int progress) { event("progress", Integer.toString(progress), ""); }
        @Override public void onReceivedTitle(WebView view, String title) { event("title", "", Objects.toString(title, "")); }
        @Override public boolean onConsoleMessage(ConsoleMessage message) {
            try {
                event("interaction", "", new JSONObject().put("type", "console").put("message", message.message()).put("source", message.sourceId()).put("line", message.lineNumber()).put("level", message.messageLevel().toString().toLowerCase(Locale.ROOT)).toString());
            } catch (JSONException error) { log("Invalid console event"); }
            return true;
        }
        @Override public boolean onJsAlert(WebView view, String url, String message, JsResult result) { return dialog(1, message, "", result); }
        @Override public boolean onJsConfirm(WebView view, String url, String message, JsResult result) { return dialog(2, message, "", result); }
        @Override public boolean onJsPrompt(WebView view, String url, String message, String value, JsPromptResult result) {
            if (message.equals("__ogplay_form_beforeunload__")) {
                String id = key(); replies.put(id, answer -> { if (answer == null) result.cancel(); else result.confirm(""); });
                event("beforeunload", id, Objects.toString(value, ""), guestUrl(url)); return true;
            }
            return dialog(3, message, value, result);
        }
        @Override public boolean onJsBeforeUnload(WebView view, String url, String message, JsResult result) { result.confirm(); return true; }
        @Override public boolean onCreateWindow(WebView view, boolean isDialog, boolean userGesture, Message message) {
            if (!multipleWindows) return false;
            String id = key(); children.put(id, message);
            replies.put(id, answer -> { if (answer == null) { children.remove(id); ((WebView.WebViewTransport)message.obj).setWebView(null); message.sendToTarget(); } });
            event("window", id, "", Boolean.toString(userGesture)); return true;
        }
        @Override public void onCloseWindow(WebView view) { event("close-window", "", ""); }
        @Override public void onShowCustomView(View view, CustomViewCallback callback) {
            callback.onCustomViewHidden(); event("degraded", "", "WebView.nativeFullscreen");
        }
        @Override public void onPermissionRequest(PermissionRequest request) { request.deny(); }
        @Override public void onGeolocationPermissionsShowPrompt(String origin, GeolocationPermissions.Callback callback) { callback.invoke(origin, false, false); }
    }
    private boolean dialog(int kind, String message, String initial, JsResult result) {
        String id = key(); replies.put(id, answer -> {
            if (answer == null) result.cancel();
            else if (result instanceof JsPromptResult) ((JsPromptResult)result).confirm(answer);
            else result.confirm();
        });
        String value = kind == 3 ? new JSONArray().put(message).put(initial).toString() : message;
        event("dialog", id, value, Integer.toString(kind)); return true;
    }
    private void history() {
        WebBackForwardList list = web.copyBackForwardList(); JSONArray items = new JSONArray();
        for (int i = 0; i < list.getSize(); ++i) {
            WebHistoryItem item = list.getItemAtIndex(i);
            items.put(new JSONArray().put(guestUrl(item.getUrl())).put(Objects.toString(item.getTitle(), "")));
        }
        event("history", Integer.toString(list.getCurrentIndex()), items.toString());
        Bundle state = new Bundle(); web.saveState(state); Parcel parcel = Parcel.obtain();
        try { state.writeToParcel(parcel, 0); event("session", "", "ogplay-android-v1:" + Base64.encodeToString(parcel.marshall(), Base64.NO_WRAP)); }
        finally { parcel.recycle(); }
    }

    /** Reply and resource commands bypass the ordinary script/navigation queue. */
    public void command(byte[] bytes, byte[] data) {
        JSONObject request = json(bytes);
        UI.post(() -> {
            if (closed) return;
            try {
                String op = request.optString("op"), id = request.optString("id");
                if (op.equals("reply")) {
                    String value = request.optBoolean("present") ? request.optString("value") : null;
                    CompletableFuture<String> sync = bridge.remove(id);
                    if (sync != null) sync.complete(value);
                    else { Consumer<String> reply = replies.remove(id); if (reply != null) reply.accept(value); }
                    return;
                }
                if (op.equals("resource")) {
                    CompletableFuture<WebResourceResponse> result = resources.remove(id);
                    if (result != null) result.complete(request.optBoolean("present") ? new WebResourceResponse(request.optString("mime"), request.optString("encoding"), new ByteArrayInputStream(data == null ? new byte[0] : data)) : denied());
                    return;
                }
                if (op.equals("decision")) { Consumer<Boolean> decision = decisions.remove(id); if (decision != null) decision.accept(request.optBoolean("allow")); return; }
                if (op.equals("close")) { close(); return; }
                enqueue(() -> execute(request, data));
                proxyReady.thenRunAsync(this::drain, UI::post);
            } catch (Exception error) { log(error.toString()); event("error", "-1", guestUrl(committed), "Host WebView command failed"); }
        });
    }
    private void execute(JSONObject request, byte[] data) {
        try {
            String op = request.optString("op"), id = request.optString("id");
            switch (op) {
                case "load": navigate(request.optString("url"), request.optString("headers"), request.optBoolean("post") ? data : null, true); break;
                case "data": {
                    String base = hostUrl(request.optString("url"));
                    String mime = request.optString("mime"), encoding = request.optString("encoding", "UTF-8");
                    String html = new String(data == null ? new byte[0] : data, java.nio.charset.Charset.forName(encoding.isEmpty() ? "UTF-8" : encoding));
                    unload(base, true, () -> web.loadDataWithBaseURL(base, html, mime, "UTF-8", base)); break;
                }
                case "configure":
                    width = request.optInt("width", 1); height = request.optInt("height", 1); density = (float)request.optDouble("density", 1);
                    visible = request.optBoolean("visible"); script = request.optString("script");
                    web.getSettings().setJavaScriptEnabled(request.optBoolean("javascript"));
                    web.getSettings().setUserAgentString(request.optString("agent"));
                    install(); refreshVisibility(); break;
                case "script":
                    busy = true;
                    eval("(()=>{try{return JSON.stringify((0,eval)(" + JSONObject.quote(request.optString("source")) + "))||'null'}catch(e){return 'null'}})()", value -> {
                        if (!id.isEmpty()) event("script", id, Objects.toString(unpack(value), "null")); busy = false; drain();
                    }); break;
                case "pause": paused = request.optBoolean("paused"); refreshVisibility(); break;
                case "background": web.setBackgroundColor((int)request.optLong("color")); break;
                case "stop": web.stopLoading(); break;
                case "focus": if (request.optBoolean("focused")) web.requestFocus(); else web.clearFocus(); break;
                case "touch": touch(request); break;
                case "pointer": {
                    int action = request.getInt("action");
                    TouchPoints single = new TouchPoints(1);
                    single.set(0, 0, (float)request.getDouble("x"), (float)request.getDouble("y"),
                               action == MotionEvent.ACTION_UP ? 0 : 1);
                    dispatchTouch(action, single, action == MotionEvent.ACTION_DOWN ? 0 : nativeNow() - downTime);
                    break;
                }
                case "navigate": {
                    int steps = request.optInt("steps");
                    WebBackForwardList list = web.copyBackForwardList(); int index = list.getCurrentIndex() + steps;
                    if (steps == 0) unload(committed, true, web::reload);
                    else if (index >= 0 && index < list.getSize()) unload(list.getItemAtIndex(index).getUrl(), true, () -> web.goBackOrForward(steps));
                    break;
                }
                case "restore": {
                    String state = request.optString("state");
                    if (!state.startsWith("ogplay-android-v1:") || state.length() > 16 * 1024 * 1024)
                        throw new IllegalArgumentException("Invalid Android WebView session");
                    byte[] saved = Base64.decode(state.substring(18), Base64.DEFAULT); Parcel parcel = Parcel.obtain();
                    try { parcel.unmarshall(saved, 0, saved.length); parcel.setDataPosition(0); Bundle bundle = Bundle.CREATOR.createFromParcel(parcel); web.restoreState(bundle); history(); }
                    finally { parcel.recycle(); } break;
                }
                case "adopt": {
                    HostWebContent opener = HOSTS.get(Long.parseLong(request.optString("opener")));
                    if (opener != null) {
                        Message message = opener.children.remove(id); opener.replies.remove(id);
                        if (message != null && opener.store.entry.name.equals(store.entry.name)) { ((WebView.WebViewTransport)message.obj).setWebView(web); message.sendToTarget(); }
                    }
                    break;
                }
                case "command": dataCommand(request.optString("command"), id); break;
            }
        } catch (Exception error) { log(error.toString()); event("error", "-1", guestUrl(committed), "Host WebView operation failed"); }
    }
    private static final class TouchPoints {
        final MotionEvent.PointerProperties[] properties;
        final MotionEvent.PointerCoords[] coords;
        int count;

        TouchPoints(int count) {
            this.count = count;
            properties = new MotionEvent.PointerProperties[count];
            coords = new MotionEvent.PointerCoords[count];
        }

        void set(int i, int id, float x, float y, float pressure) {
            MotionEvent.PointerProperties prop = properties[i] = new MotionEvent.PointerProperties();
            prop.id = id;
            prop.toolType = MotionEvent.TOOL_TYPE_FINGER;
            MotionEvent.PointerCoords point = coords[i] = new MotionEvent.PointerCoords();
            point.x = x;
            point.y = y;
            point.pressure = pressure;
        }

        void remove(int index) {
            --count;
            System.arraycopy(properties, index + 1, properties, index, count - index);
            System.arraycopy(coords, index + 1, coords, index, count - index);
        }
    }

    private void touch(JSONObject request) throws JSONException {
        JSONArray samples = request.getJSONArray("points");
        int count = samples.length(), index = request.getInt("index");
        if (count == 0 || index < 0 || index >= count) throw new IllegalArgumentException("Invalid touch index");
        int action;
        switch (request.getString("phase")) {
            case "down": action = count == 1 ? MotionEvent.ACTION_DOWN : MotionEvent.ACTION_POINTER_DOWN; break;
            case "up": action = count == 1 ? MotionEvent.ACTION_UP : MotionEvent.ACTION_POINTER_UP; break;
            case "move": action = MotionEvent.ACTION_MOVE; break;
            case "cancel": action = MotionEvent.ACTION_CANCEL; break;
            default: throw new IllegalArgumentException("Invalid touch phase");
        }
        if (action == MotionEvent.ACTION_POINTER_DOWN || action == MotionEvent.ACTION_POINTER_UP)
            action |= index << MotionEvent.ACTION_POINTER_INDEX_SHIFT;
        TouchPoints points = new TouchPoints(count);
        for (int i = 0; i < count; ++i) {
            JSONObject point = samples.getJSONObject(i);
            points.set(i, point.getInt("id"), (float)point.getDouble("x"),
                       (float)point.getDouble("y"), (float)point.getDouble("pressure"));
        }
        dispatchTouch(action, points, request.getLong("elapsed"));
    }

    private void cancelTouch() {
        if (activeTouch != null)
            dispatchTouch(MotionEvent.ACTION_CANCEL, activeTouch, nativeNow() - downTime);
    }

    private void dispatchTouch(int action, TouchPoints points, long elapsed) {
        int phase = action & MotionEvent.ACTION_MASK;
        if (phase == MotionEvent.ACTION_DOWN) {
            cancelTouch();
            if (paused || lifecyclePaused || !visible) return;
            downTime = nativeNow();
            lastTouchTime = downTime;
        } else if (activeTouch == null) return;

        lastTouchTime = Math.max(lastTouchTime, downTime + elapsed);
        MotionEvent event = MotionEvent.obtain(downTime, lastTouchTime, action, points.count,
            points.properties, points.coords, 0, 0, 1, 1, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
        try {
            // Keep only contacts still down, so lifecycle cancellation never revives a lifted finger.
            if (phase == MotionEvent.ACTION_POINTER_UP) points.remove(event.getActionIndex());
            activeTouch = phase == MotionEvent.ACTION_UP || phase == MotionEvent.ACTION_CANCEL ? null : points;
            web.dispatchTouchEvent(event);
        } finally { event.recycle(); }
    }

    private void dataCommand(String command, String value) {
        switch (command) {
            case "multipleWindows": multipleWindows = value.equals("true"); web.getSettings().setSupportMultipleWindows(multipleWindows); break;
            case "clearHistory": web.clearHistory(); history(); break;
            case "autoWindows": autoWindows = value.equals("true"); web.getSettings().setJavaScriptCanOpenWindowsAutomatically(autoWindows); break;
            case "clearCache": web.clearCache(true); break;
            case "clearMemoryCache": web.clearCache(false); break;
            case "clearSsl": web.clearSslPreferences(); break;
            case "freeMemory": web.freeMemory(); break;
            case "archive": event("archive", value, ""); event("degraded", "", "WebView.WebArchive"); break;
            case "proxySslCancel": authError = -11; break;
        }
    }
    private void close() {
        if (closed) return;
        cancelTouch();
        closed = true; HOSTS.remove(token); commands.clear();
        for (CompletableFuture<String> result : bridge.values()) result.complete(null); bridge.clear();
        for (CompletableFuture<WebResourceResponse> result : resources.values()) result.complete(denied()); resources.clear();
        for (Consumer<String> reply : new ArrayList<>(replies.values())) reply.accept(null); replies.clear(); decisions.clear();
        if (document != null) document.remove();
        if (web.getParent() instanceof ViewGroup) ((ViewGroup)web.getParent()).removeView(web);
        web.stopLoading(); web.removeJavascriptInterface("OGPlayHost"); web.destroy();
        store.entry.release(); capture.close();
    }
    static void lifecycle(boolean paused) {
        lifecyclePaused = paused;
        for (HostWebContent host : new ArrayList<>(HOSTS.values())) host.refreshVisibility();
    }
    static void closeAll() {
        for (HostWebContent host : new ArrayList<>(HOSTS.values())) host.close();
        for (Store store : STORES) if (store.entry != null) store.entry.profile.getCookieManager().flush();
    }
}
