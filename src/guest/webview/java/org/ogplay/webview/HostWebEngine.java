package org.ogplay.webview;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import org.json.JSONArray;
import android.util.Log;
import android.view.MotionEvent;
import android.view.View;
import android.webkit.MimeTypeMap;
import android.webkit.WebResourceResponse;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;
import java.lang.ref.WeakReference;

/** All native events are drained by the View's Looper; native code never calls Java. */
final class HostWebEngine implements WebEngine, Runnable {
    private static final ArrayList<WeakReference<HostWebEngine>> engines =
        new ArrayList<WeakReference<HostWebEngine>>();
    private static boolean timersPaused;
    private boolean paused;
    private static final String TAG = "OGPlayWebView";
    private final WebView view;
    private final Context context;
    private final Handler handler;
    private final Settings settings;
    private final Events events;
    private final Poll poll;
    private HandlerThread ioThread, bridgeThread;
    private Handler ioHandler, bridgeHandler;
    private final JavaBridge bridge;
    private Map<String, Object> interfaces = new HashMap<String, Object>();
    private String bridgeScript = "";

    private static final class Poll implements Runnable {
        // Also held by engines: a reference reachable only through its engine would survive the
        // collection that condemns it, and host events would reach an engine being finalized.
        final WeakReference<HostWebEngine> owner;

        Poll(HostWebEngine engine) { owner = new WeakReference<HostWebEngine>(engine); }

        @Override
        public void run() {
            HostWebEngine engine = owner.get();
            if (engine != null) engine.run();
        }
    }

    private final Map<String, InputStream> proxyStreams = new HashMap<String, InputStream>();

    private final Map<String, ScriptResult> scripts = new HashMap<String, ScriptResult>();
    private final Map<String, String> inlineMime = java.util.Collections.synchronizedMap(new HashMap<String, String>());
    private final Map<String, String> displayUrls = new HashMap<String, String>();
    private final Map<String, byte[]> inline = java.util.Collections.synchronizedMap(new HashMap<String, byte[]>());
    private final ArrayList<String> loadUrls = new ArrayList<String>();
    private final ArrayList<WebHistory.Item> history = new ArrayList<WebHistory.Item>();
    private int index = -1;
    private int target = -1;
    private int sequence;
    private int width = 1, height = 1;
    private volatile boolean destroyed;
    private Bitmap bitmap;
    private int[] pixels;
    private String current;
    private String committed;
    private boolean fullscreen;
    private String currentLoadUrl;
    private boolean stopped;
    private boolean loading;
    private boolean hostHistory;
    private final Map<String, String> historyAliases = new HashMap<String, String>();
    private String historyUrl;
    private String pendingTitle;
    private int contentWidth, contentHeight, initialScale, backgroundColor = -1;
    private boolean editable;
    private String editableType = "text";
    private boolean networkAvailable;
    private boolean nativeTouchEnabled;
    private float pageScale = 1;
    private JSONObject storage = new JSONObject();
    private File storageFile;

    static WebEngine create(WebView view, Handler handler, Settings settings, Events events, boolean privateBrowsing) {
        HostWebEngine engine = new HostWebEngine(view, handler, settings, events, privateBrowsing);
        if (!engine.nativeCreate(engine.poll, privateBrowsing)) {
            Log.i(TAG, "engine=NoWebEngine");
            return new NoWebEngine(view.getContext(), handler, settings, events);
        }
        Log.i(TAG, "engine=HostWebEngine");
        engine.nativeTouchEnabled = engine.nativeSupportsTouch();
        engine.networkAvailable = nativeNetworkAvailable();
        engine.ioThread = new HandlerThread("WebView-IO");
        engine.ioThread.start();
        engine.ioHandler = new Handler(engine.ioThread.getLooper());
        engine.bridgeThread = new HandlerThread("JavaBridge");
        engine.bridgeThread.start();
        engine.bridgeHandler = new Handler(engine.bridgeThread.getLooper());
        synchronized (engines) {
            engines.add(engine.poll.owner);
        }
        engine.configure();
        return engine;
    }

    private HostWebEngine(WebView view, Handler handler, Settings settings, Events events, boolean privateBrowsing) {
        this.view = view;
        this.context = view.getContext();
        this.handler = handler;
        this.settings = settings;
        this.events = events;
        this.poll = new Poll(this);
        this.bridge = new JavaBridge(context.getApplicationInfo().targetSdkVersion);
        if (privateBrowsing) return;
        try {
            storageFile = new File(context.getDir("webview", Context.MODE_PRIVATE), "localstorage.json");
            if (storageFile.isFile())
                storage = new JSONObject(new String(read(new FileInputStream(storageFile)), "UTF-8"));
        } catch (Exception e) {
            Log.w(TAG, "localStorage read failed: " + e);
        }
    }

    private static String hostUrl(String url) {
        if (url.startsWith("file:")) return "ogfile:" + url.substring(5);
        if (url.startsWith("content:")) return "ogcontent:" + url.substring(8);
        return url;
    }

    private static String guestUrl(String url) {
        if (url.startsWith("ogfile:")) return "file:" + url.substring(7);
        if (url.startsWith("ogcontent:")) return "content:" + url.substring(10);
        return url;
    }

    private void configure() {
        if (destroyed) return;
        float density = context.getResources().getDisplayMetrics().density;
        android.util.DisplayMetrics display = context.getResources().getDisplayMetrics();
        String script =
            "Object.defineProperty(navigator,'onLine',{configurable:true,get:()=>" + networkAvailable + "});"
            + "Object.defineProperties(screen,{width:{get:()=>" + (display.widthPixels / density) +
            "},height:{get:()=>" + (display.heightPixels / density) + "}});"
            +
            "(()=>{try{const store=localStorage;if(!store.length){const seed=JSON.parse(prompt('__ogplay_storage_seed__','')||'{}');for(const k of Object.keys(seed))store.setItem(k,seed[k])}" +
            (settings.getDomStorageEnabled()
                 ? ""
                 : "Object.defineProperty(window,'localStorage',{get:()=>{throw new DOMException('DOM storage disabled','SecurityError')}});") +
            "}catch(e){}})();";
        script +=
            "(()=>{const open=window.open.bind(window);window.open=(url,...args)=>open(typeof url==='string'?url.replace(/^file:/,'ogfile:').replace(/^content:/,'ogcontent:'):url,...args)})();";
        script += PageScripts.GEOLOCATION + PageScripts.LIFECYCLE + PageScripts.input(nativeTouchEnabled) + PageScripts.FIND + bridgeScript;
        script +=
            "addEventListener('DOMContentLoaded',()=>{const d=document.documentElement;const meta=document.querySelector('meta[name=viewport]');const content=meta?meta.content:'';"
            + "window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'layout',wide:" +
            settings.getUseWideViewPort() + ",overview:" + settings.getLoadWithOverviewMode() +
            ",initial:" + initialScale + ",meta:content,width:d.scrollWidth,height:d.scrollHeight}));});"
            +
            "addEventListener('DOMContentLoaded',()=>new ResizeObserver(()=>window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'size',width:document.documentElement.scrollWidth,height:document.documentElement.scrollHeight}))).observe(document.documentElement));";
        script +=
            "for(const level of ['log','debug','info','warn','error']){const original=console[level];console[level]=function(...args){window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'console',level,message:args.map(String).join(' '),source:location.href,line:0}));return original.apply(this,args)}};";
        nativeDataCommand("autoWindows", Boolean.toString(settings.getJavaScriptCanOpenWindowsAutomatically()));
        nativeDataCommand("multipleWindows", Boolean.toString(settings.supportMultipleWindows()));
        // A fullscreen custom View keeps showing engine frames while the app hides the WebView.
        nativeConfigure(width, height, density, view.getVisibility() == View.VISIBLE || fullscreen,
                        settings.getJavaScriptEnabled(),
                        settings.getUserAgentString(), script);
    }

    @Override
    public void settingsChanged() {
        configure();
    }

    @Override
    public void sizeChanged(int w, int h) {
        width = Math.max(1, w);
        height = Math.max(1, h);
        configure();
    }

    @Override
    public void visibilityChanged() {
        configure();
    }

    @Override
    public void draw(Canvas canvas) {
        if (bitmap != null && !destroyed)
            canvas.drawBitmap(bitmap, null,
                              new android.graphics.Rect(view.getScrollX(), view.getScrollY(),
                                                        view.getScrollX() + view.getWidth(),
                                                        view.getScrollY() + view.getHeight()),
                              null);
    }

    // Letterbox transform from the WebView frame to a width x height custom View.
    private android.graphics.Matrix fullscreenMatrix(int w, int h) {
        android.graphics.Matrix matrix = new android.graphics.Matrix();
        int vw = Math.max(1, view.getWidth()), vh = Math.max(1, view.getHeight());
        float scale = Math.min((float)w / vw, (float)h / vh);
        matrix.setScale(scale, scale);
        matrix.postTranslate((w - vw * scale) / 2, (h - vh * scale) / 2);
        return matrix;
    }

    @Override
    public void drawFullscreen(Canvas canvas, int w, int h) {
        canvas.drawColor(0xff000000);
        if (bitmap == null || destroyed) return;
        canvas.save();
        canvas.concat(fullscreenMatrix(w, h));
        canvas.drawBitmap(bitmap, null, new android.graphics.Rect(0, 0, view.getWidth(), view.getHeight()), null);
        canvas.restore();
    }

    @Override
    public boolean touchFullscreen(MotionEvent event, int w, int h) {
        android.graphics.Matrix inverse = new android.graphics.Matrix();
        if (!fullscreenMatrix(w, h).invert(inverse)) return false;
        MotionEvent mapped = MotionEvent.obtain(event);
        mapped.transform(inverse);
        try {
            return touch(mapped);
        } finally {
            mapped.recycle();
        }
    }

    @Override
    public void exitFullscreen() {
        executeJavaScript("window.__ogplayFullscreenExit&&window.__ogplayFullscreenExit()", null);
    }

    @Override
    public boolean touch(MotionEvent event) {
        if (destroyed) return false;
        final int action = event.getActionMasked();
        if (nativeTouchEnabled) {
            if (action == MotionEvent.ACTION_POINTER_DOWN && event.getPointerCount() == 2)
                nativeDataCommand("pinchZoom", Boolean.toString(settings.supportZoom() && settings.getBuiltInZoomControls()));
            nativeTouch(event);
        }
        if (action == MotionEvent.ACTION_DOWN)
            executeJavaScript(
                "(()=>{" + (nativeTouchEnabled ? "window.__ogplayInput.stopFling();" : "") +
                    "const h=window.__ogplayInput.hit(" +
                    event.getX() / (context.getResources().getDisplayMetrics().density * pageScale) + "," +
                    event.getY() / (context.getResources().getDisplayMetrics().density * pageScale) +
                    ");window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'hit',kind:h.type,extra:h.extra}))})()",
                null);
        if (nativeTouchEnabled) return true;
        final float x = event.getX(), y = event.getY();
        final float scale = context.getResources().getDisplayMetrics().density * pageScale;
        JSONArray points = new JSONArray();
        try {
            for (int i = 0; i < event.getPointerCount(); ++i) {
                JSONObject point = new JSONObject();
                point.put("id", event.getPointerId(i));
                point.put("x", event.getX(i) / scale);
                point.put("y", event.getY(i) / scale);
                points.put(point);
            }
        } catch (org.json.JSONException error) {
            return false;
        }
        // A tap survives movement within the API 19 touch slop, measured from the down point.
        final float slop = android.view.ViewConfiguration.get(context).getScaledTouchSlop() / scale;
        executeJavaScript("window.__ogplayInput.touch(" + action + "," + event.getPointerId(event.getActionIndex()) +
                              "," + points + "," + (settings.supportZoom() && settings.getBuiltInZoomControls()) + "," +
                              slop + ")",
                          new ScriptResult() {
                              @Override
                              public void complete(String value) {
                                  if (action == 1 && "true".equals(value)) {
                                      nativePointer(0, x, y);
                                      nativePointer(1, x, y);
                                  }
                              }
                          });
        return true;
    }

    @Override
    public void focus(boolean focused) {
        if (!destroyed) nativeFocus(focused);
    }

    @Override
    public void load(String url, Map<String, String> headers, byte[] postData) {
        if (destroyed || url == null) return;
        if (url.regionMatches(true, 0, "javascript:", 0, 11)) {
            executeJavaScript(url.substring(11), null);
            return;
        }
        bridgeScript = bridge.prepare(interfaces);
        configure();
        stopped = false;
        target = -1;
        pendingTitle = null;
        current = url;
        currentLoadUrl = url;
        historyUrl = url;
        StringBuilder fields = new StringBuilder();
        if (headers != null)
            for (Map.Entry<String, String> field : headers.entrySet())
                fields.append(field.getKey()).append(':').append(field.getValue()).append('\n');
        if (inline.containsKey(url) && (url.startsWith("http:") || url.startsWith("https:")))
            nativeLoadData(url, inline.get(url), inlineMime.get(url));
        else
            nativeLoad(hostUrl(url), fields.toString(), postData);
    }

    @Override
    public void loadData(String base, String data, String mime, String encoding, String entry) {
        if (destroyed) return;
        try {
            if (base == null || base.startsWith("data:")) {
                load("data:" + (mime == null ? "text/html" : mime) +
                         ("base64".equalsIgnoreCase(encoding) ? ";base64" : "") + "," + (data == null ? "" : data),
                     null, null);
                return;
            }
            String url = base.equals("about:blank") ? "file:///__ogplay_inline__/" + (++sequence) + ".html" : base;
            inline.put(url, (data == null ? "" : data).getBytes("UTF-8"));
            inlineMime.put(url, mime == null ? "text/html" : mime);
            displayUrls.put(url, base);
            load(url, null, null);
            historyUrl = entry == null ? "about:blank" : entry;
            historyAliases.put(url, historyUrl);
        } catch (Exception e) {
            throw new IllegalArgumentException(e);
        }
    }

    @Override
    public void executeJavaScript(String script, ScriptResult result) {
        if (destroyed) return;
        String key = result == null ? "" : Integer.toString(++sequence);
        if (result != null) scripts.put(key, result);
        nativeScript(script, key);
    }

    @Override
    public void setNetworkAvailable(boolean available) {
        networkAvailable = available;
        configure();
        executeJavaScript("Object.defineProperty(navigator,'onLine',{configurable:true,get:()=>" + available +
                              "});dispatchEvent(new Event('" + (available ? "online" : "offline") + "'))",
                          null);
    }

    @Override
    public void stop() {
        stopped = true;
        if (!destroyed) nativeStop();
    }

    @Override
    public void reload() {
        if (index >= 0) {
            target = index;
            nativeNavigate(0);
        }
    }

    @Override
    public boolean canNavigate(int steps) {
        long n = (long)index + steps;
        return n >= 0 && n < history.size();
    }

    @Override
    public void navigate(int steps) {
        if (!canNavigate(steps)) return;
        int n = index + steps;
        stopped = false;
        target = n;
        nativeNavigate(steps);
    }

    @Override
    public void clearHistory() {
        WebHistory.Item item = index < 0 ? null : history.get(index);
        String load = index < 0 ? null : loadUrls.get(index);
        history.clear();
        loadUrls.clear();
        index = -1;
        if (item != null) {
            history.add(item);
            loadUrls.add(load);
            index = 0;
        }
    }

    @Override
    public WebHistory snapshot() {
        return new WebHistory(history, index);
    }

    @Override
    public boolean saveState(Bundle bundle) {
        if (bundle == null || index < 0) return false;
        String[] urls = new String[history.size()], titles = new String[history.size()];
        for (int i = 0; i < urls.length; ++i) {
            urls[i] = history.get(i).getUrl();
            titles[i] = history.get(i).getTitle();
        }
        bundle.putString("ogplay.host.session", nativeSession());
        bundle.putStringArray("ogplay.host.loadUrls", loadUrls.toArray(new String[loadUrls.size()]));
        String[] keys = inline.keySet().toArray(new String[inline.size()]);
        bundle.putStringArray("ogplay.host.inline", keys);
        for (int i = 0; i < keys.length; ++i) {
            bundle.putByteArray("ogplay.host.data." + i, inline.get(keys[i]));
            bundle.putString("ogplay.host.mime." + i, inlineMime.get(keys[i]));
            bundle.putString("ogplay.host.display." + i, displayUrls.get(keys[i]));
        }
        bundle.putStringArray("ogplay.host.urls", urls);
        bundle.putStringArray("ogplay.host.titles", titles);
        bundle.putInt("ogplay.host.index", index);
        return true;
    }

    @Override
    public boolean restoreState(Bundle bundle) {
        if (bundle == null) return false;
        String[] urls = bundle.getStringArray("ogplay.host.urls"), titles = bundle.getStringArray("ogplay.host.titles");
        int n = bundle.getInt("ogplay.host.index", -1);
        if (urls == null || titles == null || urls.length != titles.length || n < 0 || n >= urls.length) return false;
        for (String url : urls)
            if (url == null) return false;
        String[] loads = bundle.getStringArray("ogplay.host.loadUrls");
        if (loads == null || loads.length != urls.length) return false;
        for (String url : loads)
            if (url == null) return false;
        String[] keys = bundle.getStringArray("ogplay.host.inline");
        if (keys != null)
            for (int i = 0; i < keys.length; ++i) {
                byte[] data = bundle.getByteArray("ogplay.host.data." + i);
                if (data == null) return false;
                inline.put(keys[i], data);
                inlineMime.put(keys[i], bundle.getString("ogplay.host.mime." + i));
                displayUrls.put(keys[i], bundle.getString("ogplay.host.display." + i));
            }
        history.clear();
        loadUrls.clear();
        for (int i = 0; i < urls.length; ++i) {
            history.add(new WebHistory.Item(urls[i], titles[i]));
            loadUrls.add(loads[i]);
        }
        index = n;
        String session = bundle.getString("ogplay.host.session");
        if (session == null || session.length() == 0) return false;
        nativeRestoreSession(session);
        historyUrl = urls[n];
        target = n;
        return true;
    }

    @Override
    public void destroy() {
        dispose(true);
    }

    private void dispose(boolean recycleBitmap) {
        if (destroyed) return;
        destroyed = true;
        handler.removeCallbacks(poll);
        bridge.clear();
        if (ioHandler != null)
            ioHandler.post(new Runnable() {
                @Override
                public void run() {
                    synchronized (proxyStreams) {
                        for (InputStream stream : proxyStreams.values())
                            closeResource(stream);
                        proxyStreams.clear();
                    }
                    ioThread.quit();
                }
            });
        if (bridgeThread != null) bridgeThread.quit();
        scripts.clear();
        inline.clear();
        inlineMime.clear();
        displayUrls.clear();
        history.clear();
        loadUrls.clear();
        index = -1;
        if (bitmap != null) {
            // Unreachable graphics owners may already have been retired by GC.
            // Only explicit destruction can call back into a live Bitmap native.
            if (recycleBitmap) bitmap.recycle();
            bitmap = null;
        }
        pixels = null;
        nativeDestroy();
    }

    @Override
    protected void finalize() throws Throwable {
        try {
            dispose(false);
        } finally {
            super.finalize();
        }
    }

    @Override
    public void run() {
        if (destroyed) return;
        {
            for (int i = 0; i < 64 && !destroyed; ++i) {
                String[] event = nativePoll();
                if (event == null) return;
                dispatch(event);
            }
            if (!destroyed) handler.post(poll);
        }
    }

    private void dispatch(String[] e) {
        String type = e[0], key = e[1], url = guestUrl(e[2]);
        if (type.equals("resource-read") || type.equals("resource-close")) {
            final String readKey = key, streamKey = e[2];
            final boolean close = type.equals("resource-close");
            ioHandler.post(new Runnable() {
                @Override
                public void run() {
                    InputStream stream;
                    synchronized (proxyStreams) {
                        stream = proxyStreams.get(streamKey);
                    }
                    if (close || destroyed) {
                        synchronized (proxyStreams) {
                            proxyStreams.remove(streamKey);
                        }
                        closeResource(stream);
                    } else {
                        byte[] bytes = null;
                        try {
                            if (stream != null) {
                                byte[] buffer = new byte[16384];
                                int count = stream.read(buffer);
                                if (count >= 0) bytes = java.util.Arrays.copyOf(buffer, count);
                            }
                        } catch (java.io.IOException error) {
                            Log.w(TAG, "intercept stream read failed: " + error);
                        }
                        if (!destroyed) nativeResource(readKey, "", "", bytes);
                    }
                }
            });
            return;
        }
        if (type.equals("resource")) {
            final String resourceKey = key, resourceUrl = url;
            ioHandler.post(new Runnable() {
                @Override
                public void run() {
                    if (!destroyed) resource(resourceKey, resourceUrl);
                }
            });
            return;
        }
        if (type.equals("unload-cancelled")) {
            // beforeunload kept the page: drop the pending application navigation.
            current = committed;
            currentLoadUrl = null;
            target = -1;
            return;
        }
        if (type.equals("degraded")) {
            Log.w(TAG, e[2]);
            return;
        }
        if (type.equals("window")) {
            final String windowKey = key;
            events.newWindow("true".equals(e[3]), new WindowResult() {
                @Override
                public void complete(WebView child) {
                    HostWebEngine destination = null;
                    synchronized (engines) {
                        for (WeakReference<HostWebEngine> ref : engines) {
                            HostWebEngine candidate = ref.get();
                            if (candidate != null && candidate.view == child && !candidate.destroyed) {
                                destination = candidate;
                                break;
                            }
                        }
                    }
                    if (destination == null)
                        nativeReply(windowKey, null);
                    else {
                        destination.nativeAdoptWindow(HostWebEngine.this, windowKey);
                        destination.configure();
                    }
                }
            });
            return;
        }
        if (type.equals("close-window")) {
            events.closeWindow();
            return;
        }
        if (type.equals("storage-seed")) {
            JSONObject seed = storage.optJSONObject(e[2]);
            nativeReply(key, seed == null ? "{}" : seed.toString());
            return;
        }
        if (type.equals("auth") || type.equals("ssl") || type.equals("certificate") || type.equals("download")) {
            final String replyKey = key;
            events.hostEvent(type, e[2], e[3], new ScriptResult() {
                @Override
                public void complete(String value) {
                    if (!destroyed) nativeReply(replyKey, value);
                }
            });
            return;
        }
        if (type.equals("interaction")) {
            try {
                JSONObject value = new JSONObject(e[2]);
                String kind = value.getString("type");
                if (kind.equals("size") || kind.equals("layout")) {
                    contentWidth = value.optInt("width");
                    contentHeight = value.optInt("height");
                }
                if (kind.equals("scale")) pageScale = (float)value.getDouble("value");
                if (kind.equals("fullscreen") && fullscreen != value.optBoolean("value")) {
                    fullscreen = value.optBoolean("value");
                    configure();
                }
                if (kind.equals("editable")) {
                    editable = true;
                    editableType = value.optString("value", "text");
                    view.requestFocus();
                    android.view.inputmethod.InputMethodManager imm =
                        (android.view.inputmethod.InputMethodManager)context.getSystemService(
                            Context.INPUT_METHOD_SERVICE);
                    if (imm != null) {
                        imm.restartInput(view);
                        imm.showSoftInput(view, 0);
                    }
                }
                events.interaction(e[2]);
            } catch (Exception error) {
                Log.w(TAG, "WebView event failed: " + error);
            }
            return;
        }
        if (type.equals("bridge")) {
            final String replyKey = key, request = e[2];
            bridgeHandler.post(new Runnable() {
                @Override
                public void run() {
                    String reply = bridge.invoke(request);
                    if (!destroyed) nativeReply(replyKey, reply);
                }
            });
            return;
        }
        if (type.equals("beforeunload")) {
            final String replyKey = key;
            String page = guestUrl(e[3]);
            if (displayUrls.containsKey(page)) page = displayUrls.get(page);
            events.beforeUnload(e[2], page, new ScriptResult() {
                @Override
                public void complete(String value) {
                    if (!destroyed) nativeReply(replyKey, value);
                }
            });
            return;
        }
        if (type.equals("dialog")) {
            final String replyKey = key;
            events.dialog(Integer.parseInt(e[3]), e[2], new ScriptResult() {
                @Override
                public void complete(String value) {
                    if (!destroyed) nativeReply(replyKey, value);
                }
            });
            return;
        }
        if (displayUrls.containsKey(url)) url = displayUrls.get(url);
        if (type.equals("navigation")) {
            boolean overridden = events.overrideNavigation(url);
            if (!overridden && target < 0) {
                historyUrl = url;
                currentLoadUrl = url;
                target = -1;
            }
            if (!destroyed) nativeDecision(key, !overridden);
            return;
        }
        if (stopped && (type.equals("started") || type.equals("finished") || type.equals("error") ||
                        type.equals("progress") || type.equals("title")))
            return;
        if (type.equals("started")) {
            loading = true;
            current = url;
            committed = url;
            if (fullscreen) {
                // The new document has no fullscreen element.
                fullscreen = false;
                configure();
                events.interaction("{\"type\":\"fullscreen\",\"value\":false}");
            }
            events.pageStarted(url);
            return;
        }
        if (type.equals("progress")) {
            events.progressChanged(Integer.parseInt(key));
            return;
        }
        if (type.equals("title")) {
            pendingTitle = e[2];
            if (!loading && index >= 0)
                history.set(index, new WebHistory.Item(history.get(index).getUrl(), pendingTitle));
            events.titleChanged(e[2]);
            return;
        }
        if (type.equals("error")) {
            events.receivedError(Integer.parseInt(key), e[3], url);
            return;
        }
        if (type.equals("history")) {
            try {
                JSONArray list = new JSONArray(e[2]);
                history.clear();
                loadUrls.clear();
                for (int i = 0; i < list.length(); ++i) {
                    JSONArray item = list.getJSONArray(i);
                    String load = guestUrl(item.getString(0));
                    loadUrls.add(load);
                    String display = historyAliases.containsKey(load) ? historyAliases.get(load)
                                     : displayUrls.containsKey(load)  ? displayUrls.get(load)
                                                                      : load;
                    history.add(new WebHistory.Item(display, item.getString(1)));
                }
                index = history.isEmpty() ? -1 : Integer.parseInt(key);
                hostHistory = true;
            } catch (org.json.JSONException error) {
                Log.w(TAG, "Invalid engine history: " + error);
            }
            return;
        }
        if (type.equals("finished")) {
            loading = false;
            if (hostHistory) {
                target = -1;
                hostHistory = false;
            } else if (target >= 0) {
                index = target;
                target = -1;
            } else {
                while (history.size() > index + 1) {
                    history.remove(history.size() - 1);
                    loadUrls.remove(loadUrls.size() - 1);
                }
                history.add(new WebHistory.Item(historyUrl == null ? url : historyUrl, pendingTitle));
                loadUrls.add(currentLoadUrl == null ? url : currentLoadUrl);
                index++;
            }
            if (index >= 0 && pendingTitle != null)
                history.set(index, new WebHistory.Item(history.get(index).getUrl(), pendingTitle));
            events.pageFinished(url);
            return;
        }
        if (type.equals("script") || type.equals("archive")) {
            ScriptResult callback = scripts.remove(key);
            if (callback != null) callback.complete(e[2]);
            return;
        }
        if (type.equals("frame")) {
            int[] next = nativePixels(pixels);
            if (next == null) return;
            pixels = next;
            if (bitmap == null || bitmap.getWidth() != pixels[0] || bitmap.getHeight() != pixels[1]) {
                if (bitmap != null) bitmap.recycle();
                bitmap = Bitmap.createBitmap(pixels[0], pixels[1], Bitmap.Config.ARGB_8888);
            }
            bitmap.setPixels(pixels, 2, pixels[0], 0, 0, pixels[0], pixels[1]);
            view.invalidate();
            events.frameAvailable();
            return;
        }
        if (type.equals("unavailable")) {
            events.receivedError(WebViewClient.ERROR_UNKNOWN, "Host WebView unavailable", current);
        }
    }

    private void resource(String key, String url) {
        String mime = "text/html", encoding = "UTF-8";
        byte[] bytes = null;
        try {
            WebResourceResponse intercepted = events.interceptRequest(url);
            if (intercepted != null) {
                mime = intercepted.getMimeType();
                encoding = intercepted.getEncoding();
                if (key.startsWith("proxy:")) {
                    InputStream stream = intercepted.getData();
                    synchronized (proxyStreams) {
                        if (!destroyed && stream != null) proxyStreams.put(key, stream);
                    }
                    if (!destroyed)
                        nativeResourceStream(key, mime, encoding);
                    else
                        closeResource(stream);
                    return;
                }
                if (intercepted.getData() != null)
                    bytes = read(intercepted.getData());
                else
                    bytes = new byte[0];
            } else if (inline.containsKey(url)) {
                bytes = inline.get(url);
                mime = inlineMime.get(url);
            } else {
                Uri uri = Uri.parse(url);
                String path = uri.getPath();
                InputStream stream = null;
                if ("file".equals(uri.getScheme()) && path != null) {
                    if (path.startsWith("/android_asset/"))
                        stream = context.getAssets().open(path.substring(15));
                    else if (path.startsWith("/android_res/")) {
                        String name = path.substring(13);
                        int dot = name.lastIndexOf('.');
                        if (dot >= 0) name = name.substring(0, dot);
                        int id = context.getResources().getIdentifier(name, null, context.getPackageName());
                        if (id != 0) stream = context.getResources().openRawResource(id);
                    } else if (settings.getAllowFileAccess())
                        stream = new FileInputStream(path);
                } else if ("content".equals(uri.getScheme()) && settings.getAllowContentAccess())
                    stream = context.getContentResolver().openInputStream(uri);
                if (stream != null) bytes = read(stream);
                String extension = MimeTypeMap.getFileExtensionFromUrl(url);
                String guessed = MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension);
                if (guessed != null) mime = guessed;
            }
        } catch (Exception error) {
            Log.w(TAG, "resource failed: " + url + ": " + error);
        }
        if (!destroyed) nativeResource(key, mime, encoding, bytes);
    }

    private static void closeResource(InputStream stream) {
        if (stream == null) return;
        try {
            stream.close();
        } catch (java.io.IOException error) {
            Log.w(TAG, "intercept stream close failed: " + error);
        }
    }

    private static byte[] read(InputStream stream) throws java.io.IOException {
        try {
            ByteArrayOutputStream output = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int count;
            while ((count = stream.read(buffer)) != -1) {
                if (output.size() + count > 32 * 1024 * 1024)
                    throw new java.io.IOException("WebView resource too large");
                output.write(buffer, 0, count);
            }
            return output.toByteArray();
        } finally {
            stream.close();
        }
    }

    @Override
    public void pause(boolean value, boolean global) {
        synchronized (engines) {
            if (global)
                timersPaused = value;
            else
                paused = value;
            for (int i = engines.size() - 1; i >= 0; --i) {
                HostWebEngine e = engines.get(i).get();
                if (e == null || e.destroyed)
                    engines.remove(i);
                else if (global || e == this)
                    e.nativePause(e.paused || timersPaused);
            }
        }
    }

    @Override
    public void dataCommand(String command) {
        if (!destroyed) nativeDataCommand(command, "");
    }

    @Override
    public void archive(final String filename, final boolean autoname, final ScriptResult result) {
        if (destroyed) return;
        final String key = Integer.toString(++sequence);
        scripts.put(key, new ScriptResult() {
            @Override
            public void complete(final String value) {
                ioHandler.post(new Runnable() {
                    @Override
                    public void run() {
                        String destination = filename;
                        try {
                            if (value == null || value.length() == 0) throw new java.io.IOException("Empty WebArchive");
                            if (autoname) destination += "webview-" + key + ".webarchive";
                            FileOutputStream output = new FileOutputStream(destination);
                            try {
                                output.write(android.util.Base64.decode(value, android.util.Base64.DEFAULT));
                            } finally {
                                output.close();
                            }
                        } catch (Exception error) {
                            Log.w(TAG, "WebArchive save failed: " + error);
                            destination = null;
                        }
                        final String path = destination;
                        if (result != null)
                            handler.post(new Runnable() {
                                @Override
                                public void run() {
                                    if (!destroyed) result.complete(path);
                                }
                            });
                    }
                });
            }
        });
        nativeDataCommand("archive", key);
    }

    @Override
    public int contentWidth() {
        return contentWidth;
    }

    @Override
    public int contentHeight() {
        return contentHeight;
    }

    @Override
    public void background(int color) {
        backgroundColor = color;
        nativeBackground(color);
    }

    @Override
    public void initialScale(int percent) {
        initialScale = percent;
        configure();
    }

    @Override
    public void scrollTo(int x, int y) {
        float scale = context.getResources().getDisplayMetrics().density * pageScale;
        executeJavaScript("window.scrollTo(" + x / scale + "," + y / scale + ")", null);
    }

    @Override
    public void fling(int vx, int vy) {
        float scale = context.getResources().getDisplayMetrics().density * pageScale;
        executeJavaScript("window.__ogplayInput.fling(" + vx / scale + "," + vy / scale + ")", null);
    }

    @Override
    public boolean key(android.view.KeyEvent event) {
        if (destroyed) return false;
        int code = event.getKeyCode();
        String key = code == 67    ? "Backspace"
                     : code == 112 ? "Delete"
                     : code == 66  ? "Enter"
                     : code == 19  ? "ArrowUp"
                     : code == 20  ? "ArrowDown"
                     : code == 21  ? "ArrowLeft"
                     : code == 22  ? "ArrowRight"
                                   : "";
        int unicode = event.getUnicodeChar();
        if (key.length() == 0 && unicode == 0) return false;
        String text = unicode == 0 ? "" : new String(Character.toChars(unicode));
        if (key.length() == 0) key = text;
        executeJavaScript("window.__ogplayInput.key(" + event.getAction() + "," + JSONObject.quote(key) + "," +
                              JSONObject.quote(text) + ")",
                          null);
        return true;
    }

    @Override
    public android.view.inputmethod.InputConnection inputConnection(android.view.inputmethod.EditorInfo attrs) {
        if (!editable || destroyed) return null;
        attrs.inputType = "number".equals(editableType) ? android.text.InputType.TYPE_CLASS_NUMBER
                                                        : android.text.InputType.TYPE_CLASS_TEXT;
        if ("password".equals(editableType))
            attrs.inputType |= android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD;
        else if ("email".equals(editableType))
            attrs.inputType |= android.text.InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
        else if ("url".equals(editableType))
            attrs.inputType |= android.text.InputType.TYPE_TEXT_VARIATION_URI;
        attrs.imeOptions = android.view.inputmethod.EditorInfo.IME_ACTION_DONE;
        return new android.view.inputmethod.BaseInputConnection(view, false) {
            private boolean edit(String kind, CharSequence value, int before, int after) {
                executeJavaScript("window.__ogplayInput.edit(" + JSONObject.quote(kind) + "," +
                                      JSONObject.quote(value == null ? "" : value.toString()) + "," + before + "," +
                                      after + ")",
                                  null);
                return true;
            }
            @Override
            public boolean commitText(CharSequence text, int position) {
                return edit("commit", text, position, 0);
            }
            @Override
            public boolean setComposingText(CharSequence text, int position) {
                return edit("compose", text, position, 0);
            }
            @Override
            public boolean setSelection(int start, int end) {
                return start >= 0 && end >= 0 && edit("selection", "", start, end);
            }
            @Override
            public boolean finishComposingText() {
                return edit("finish", "", 0, 0);
            }
            @Override
            public boolean deleteSurroundingText(int before, int after) {
                return edit("delete", "", before, after);
            }
            @Override
            public boolean sendKeyEvent(android.view.KeyEvent event) {
                return key(event);
            }
        };
    }

    @Override
    public void interfacesChanged(Map<String, Object> value) {
        interfaces = new HashMap<String, Object>(value);
        bridgeScript = bridge.prepare(interfaces);
        configure();
    }

    private native void nativeAdoptWindow(HostWebEngine opener, String id);
    private native void nativePause(boolean paused);
    private native void nativeDataCommand(String command, String id);
    private native String nativeSession();
    private native void nativeRestoreSession(String state);
    private native void nativeBackground(int color);
    private native boolean nativeCreate(Runnable wake, boolean privateBrowsing);
    static native boolean nativeNetworkAvailable();
    static native String nativeStorage(String operation, String url, String value);
    private native void nativeNavigate(int steps);
    private native void nativeReply(String id, String value);
    private native void nativeDestroy();
    private native void nativeLoad(String url, String headers, byte[] post);
    private native void nativeLoadData(String base, byte[] data, String mime);
    private native void nativeConfigure(int width, int height, float density, boolean visible, boolean javascript,
                                        String ua, String documentScript);
    private native void nativeScript(String source, String id);
    private native void nativeStop();
    private native boolean nativeSupportsTouch();
    private native void nativeTouch(MotionEvent event);
    private native void nativePointer(int action, float x, float y);
    private native void nativeFocus(boolean focused);
    private native void nativeDecision(String id, boolean allow);
    private native void nativeResourceStream(String key, String mime, String encoding);
    private native void nativeResource(String id, String mime, String encoding, byte[] data);
    private native String[] nativePoll();
    private native int[] nativePixels(int[] reuse);
}
