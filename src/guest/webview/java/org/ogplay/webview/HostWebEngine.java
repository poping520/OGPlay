package org.ogplay.webview;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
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
    private static final String TAG = "OGPlayWebView";
    private final WebView view;
    private final Context context;
    private final Handler handler;
    private final Settings settings;
    private final Events events;
    private final Runnable poll;

    private static final class Poll implements Runnable {
        private final WeakReference<HostWebEngine> owner;

        Poll(HostWebEngine engine) { owner = new WeakReference<HostWebEngine>(engine); }

        @Override
        public void run() {
            HostWebEngine engine = owner.get();
            if (engine != null) engine.run();
        }
    }

    private final Map<String, ScriptResult> scripts = new HashMap<String, ScriptResult>();
    private final Map<String, String> inlineMime = new HashMap<String, String>();
    private final Map<String, String> displayUrls = new HashMap<String, String>();
    private final Map<String, byte[]> inline = new HashMap<String, byte[]>();
    private final ArrayList<String> loadUrls = new ArrayList<String>();
    private final ArrayList<WebHistory.Item> history = new ArrayList<WebHistory.Item>();
    private int index = -1;
    private int target = -1;
    private int sequence;
    private int width = 1, height = 1;
    private boolean destroyed;
    private Bitmap bitmap;
    private String current;
    private String currentLoadUrl;
    private boolean stopped;
    private boolean loading;
    private String historyUrl;
    private String pendingTitle;
    private JSONObject storage = new JSONObject();
    private File storageFile;

    static WebEngine create(WebView view, Handler handler, Settings settings, Events events, boolean privateBrowsing) {
        HostWebEngine engine = new HostWebEngine(view, handler, settings, events, privateBrowsing);
        if (!engine.nativeCreate()) {
            Log.i(TAG, "engine=NoWebEngine");
            return new NoWebEngine(view.getContext(), handler, settings, events);
        }
        Log.i(TAG, "engine=HostWebEngine");
        engine.configure();
        handler.post(engine.poll);
        return engine;
    }

    private HostWebEngine(WebView view, Handler handler, Settings settings, Events events, boolean privateBrowsing) {
        this.view = view;
        this.context = view.getContext();
        this.handler = handler;
        this.settings = settings;
        this.events = events;
        this.poll = new Poll(this);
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
            "Object.defineProperties(screen,{width:{get:()=>" + (display.widthPixels / density) + "},height:{get:()=>" +
            (display.heightPixels / density) + "}});"
            + "(()=>{try{const all=" + storage.toString() + ";const origin=location.protocol+'//'+location.host;"
            + "const store=window.localStorage;const proto=Storage.prototype;"
            + "const set=proto.setItem,remove=proto.removeItem,clear=proto.clear;"
            +
            "if(window.__ogplayFirstOrigin){const seed=all[origin]||{};for(const k of Object.keys(seed))set.call(store,k,seed[k])}"
            +
            "const emit=()=>{const data={};for(let i=0;i<store.length;i++){const k=store.key(i);data[k]=store.getItem(k)}"
            + "window.webkit.messageHandlers.storage.postMessage(JSON.stringify({origin,data}))};"
            + "proto.setItem=function(k,v){set.call(this,k,v);emit()};"
            +
            "proto.removeItem=function(k){remove.call(this,k);emit()};proto.clear=function(){clear.call(this);emit()};"
            + "addEventListener('pagehide',emit);" +
            (settings.getDomStorageEnabled()
                 ? "emit();"
                 : "Object.defineProperty(window,'localStorage',{get:()=>{throw new DOMException('DOM storage disabled','SecurityError')}});") +
            "}catch(e){}})();";
        nativeConfigure(width, height, density, view.getVisibility() == View.VISIBLE, settings.getJavaScriptEnabled(),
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

    @Override
    public boolean touch(MotionEvent event) {
        if (destroyed) return false;
        nativePointer(event.getActionMasked(), event.getX(), event.getY());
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
            int old = index;
            load(loadUrls.get(index), null, null);
            target = old;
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
        load(loadUrls.get(n), null, null);
        target = n;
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
        load(loads[n], null, null);
        historyUrl = urls[n];
        target = n;
        return true;
    }

    @Override
    public void destroy() {
        if (destroyed) return;
        destroyed = true;
        handler.removeCallbacks(poll);
        scripts.clear();
        inline.clear();
        inlineMime.clear();
        displayUrls.clear();
        history.clear();
        loadUrls.clear();
        index = -1;
        if (bitmap != null) {
            bitmap.recycle();
            bitmap = null;
        }
        nativeDestroy();
    }

    @Override
    public void run() {
        if (destroyed) return;
        try {
            for (int i = 0; i < 64 && !destroyed; ++i) {
                String[] event = nativePoll();
                if (event == null) break;
                dispatch(event);
            }
        } finally {
            if (!destroyed) handler.postDelayed(poll, 16);
        }
    }

    private void dispatch(String[] e) {
        String type = e[0], key = e[1], url = guestUrl(e[2]);
        if (type.equals("resource")) {
            resource(key, url);
            return;
        }
        if (displayUrls.containsKey(url)) url = displayUrls.get(url);
        if (type.equals("navigation")) {
            boolean overridden = events.overrideNavigation(url);
            if (!overridden) {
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
        if (type.equals("finished")) {
            loading = false;
            if (target >= 0) {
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
        if (type.equals("script")) {
            ScriptResult callback = scripts.remove(key);
            if (callback != null) callback.complete(e[2]);
            return;
        }
        if (type.equals("frame")) {
            int[] pixels = nativePixels();
            if (pixels == null) return;
            if (bitmap == null || bitmap.getWidth() != pixels[0] || bitmap.getHeight() != pixels[1]) {
                if (bitmap != null) bitmap.recycle();
                bitmap = Bitmap.createBitmap(pixels[0], pixels[1], Bitmap.Config.ARGB_8888);
            }
            bitmap.setPixels(pixels, 2, pixels[0], 0, 0, pixels[0], pixels[1]);
            view.invalidate();
            return;
        }
        if (type.equals("storage")) {
            try {
                JSONObject change = new JSONObject(e[2]);
                storage.put(change.getString("origin"), change.getJSONObject("data"));
                if (storageFile != null) {
                    FileOutputStream out = new FileOutputStream(storageFile);
                    try {
                        out.write(storage.toString().getBytes("UTF-8"));
                    } finally {
                        out.close();
                    }
                }
            } catch (Exception error) {
                Log.w(TAG, "localStorage write failed: " + error);
            }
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

    private native boolean nativeCreate();
    private native void nativeDestroy();
    private native void nativeLoad(String url, String headers, byte[] post);
    private native void nativeLoadData(String base, byte[] data, String mime);
    private native void nativeConfigure(int width, int height, float density, boolean visible, boolean javascript,
                                        String ua, String documentScript);
    private native void nativeScript(String source, String id);
    private native void nativeStop();
    private native void nativePointer(int action, float x, float y);
    private native void nativeFocus(boolean focused);
    private native void nativeDecision(String id, boolean allow);
    private native void nativeResource(String id, String mime, String encoding, byte[] data);
    private native String[] nativePoll();
    private native int[] nativePixels();
}
