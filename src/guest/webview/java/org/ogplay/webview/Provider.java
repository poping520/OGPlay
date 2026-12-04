package org.ogplay.webview;

import android.graphics.Bitmap;
import android.graphics.Picture;
import android.net.http.SslCertificate;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import android.print.PrintDocumentAdapter;
import android.util.Log;
import android.view.View;
import android.webkit.DownloadListener;
import android.webkit.ValueCallback;
import android.webkit.WebBackForwardList;
import android.webkit.WebChromeClient;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.webkit.WebViewProvider;

import java.io.BufferedWriter;
import java.io.File;
import java.util.HashMap;
import java.util.Map;

final class Provider implements WebViewProvider, WebEngine.Events {
    private final WebView view;
    private final WebViewDelegates delegates;
    private final WebServices.Database database;
    private final WebServices.Geolocation geolocation;
    private final Map<String, Object> interfaces = new HashMap<String, Object>();
    private Handler handler;
    private Settings settings;
    private WebEngine engine;
    private volatile WebViewClient client;
    private WebChromeClient chrome;
    private WebView.FindListener findListener;
    private Runnable pendingFind;
    private SslCertificate certificate;
    private DownloadListener download;
    private Bitmap favicon;
    private boolean destroyed;
    private boolean privateBrowsing;
    private boolean horizontalOverlay = true;
    private boolean verticalOverlay;
    private boolean paused;
    private int progress = 100;
    private float scale = 1.0f;
    private WebView.HitTestResult hit = new WebView.HitTestResult();
    private int findCount, findIndex = -1;
    private String loadingUrl;
    private FullscreenView customView;

    /** The custom View handed to onShowCustomView: the page's fullscreen video, letterboxed. */
    static final class FullscreenView extends View {
        private final WebEngine engine;

        FullscreenView(android.content.Context context, WebEngine engine) {
            super(context);
            this.engine = engine;
            setWillNotDraw(false);
            setBackgroundColor(0xff000000);
        }

        @Override
        protected void onDraw(android.graphics.Canvas canvas) {
            engine.drawFullscreen(canvas, getWidth(), getHeight());
        }

        @Override
        public boolean onTouchEvent(android.view.MotionEvent event) {
            return engine.touchFullscreen(event, getWidth(), getHeight());
        }
    }

    Provider(WebView view, WebView.PrivateAccess access, WebServices.Database database,
             WebServices.Geolocation geolocation) {
        this.view = view;
        this.delegates = new WebViewDelegates(view, access);
        this.database = database;
        this.geolocation = geolocation;
    }

    @Override public void init(Map<String, Object> initialInterfaces, boolean privateBrowsing) {
        Looper looper = Looper.myLooper();
        handler = new Handler(looper == null ? Looper.getMainLooper() : looper);
        view.setWillNotDraw(false);
        settings = new Settings(view.getContext());
        engine = HostWebEngine.create(view, handler, settings, this, privateBrowsing);
        delegates.engine = engine;
        settings.changed = new Runnable() {
            @Override
            public void run() {
                engine.settingsChanged();
            }
        };
        this.privateBrowsing = privateBrowsing;
        if (initialInterfaces != null) interfaces.putAll(initialInterfaces);
        engine.interfacesChanged(interfaces);
    }

    @Override public void destroy() {
        if (destroyed) return;
        destroyed = true;
        customView = null;
        engine.destroy();
        clearMatches();
        interfaces.clear();
        client = null;
        chrome = null;
        findListener = null;
        certificate = null;
        loadingUrl = null;
        progress = 100;
    }

    @Override public ViewDelegate getViewDelegate() { return delegates; }
    @Override public ScrollDelegate getScrollDelegate() { return delegates; }
    @Override public WebSettings getSettings() { return settings; }

    @Override public void loadUrl(String url) { engine.load(url, null, null); }
    @Override public void loadUrl(String url, Map<String, String> headers) { engine.load(url, headers, null); }
    @Override public void postUrl(String url, byte[] data) { engine.load(url, null, data); }
    @Override public void loadData(String data, String mimeType, String encoding) {
        engine.loadData(null, data, mimeType, encoding, null);
    }
    @Override public void loadDataWithBaseURL(String baseUrl, String data, String mimeType,
            String encoding, String historyUrl) {
        engine.loadData(baseUrl == null ? "about:blank" : baseUrl, data, mimeType, encoding, historyUrl);
    }

    @Override public void evaluateJavaScript(String script, final ValueCallback<String> callback) {
        engine.executeJavaScript(script, callback == null ? null : new WebEngine.ScriptResult() {
            @Override public void complete(String value) { callback.onReceiveValue(value); }
        });
    }

    @Override public void setNetworkAvailable(boolean available) { engine.setNetworkAvailable(available); }
    @Override public void stopLoading() {
        engine.stop();
        loadingUrl = null;
    }
    @Override public void reload() { engine.reload(); }
    @Override public boolean canGoBack() { return engine.canNavigate(-1); }
    @Override public boolean canGoForward() { return engine.canNavigate(1); }
    @Override public boolean canGoBackOrForward(int steps) { return engine.canNavigate(steps); }
    @Override public void goBack() { engine.navigate(-1); }
    @Override public void goForward() { engine.navigate(1); }
    @Override public void goBackOrForward(int steps) { engine.navigate(steps); }
    @Override public void clearHistory() { engine.clearHistory(); }
    @Override public WebBackForwardList copyBackForwardList() { return engine.snapshot(); }
    @Override public WebBackForwardList saveState(Bundle bundle) {
        return !privateBrowsing && engine.saveState(bundle) ? engine.snapshot() : null;
    }
    @Override public WebBackForwardList restoreState(Bundle bundle) {
        if (destroyed || privateBrowsing || !engine.restoreState(bundle)) return null;
        loadingUrl = null;
        progress = 100;
        return engine.snapshot();
    }

    @Override
    public boolean overrideNavigation(String url) {
        return client != null && client.shouldOverrideUrlLoading(view, url);
    }

    @Override
    public android.webkit.WebResourceResponse interceptRequest(final String url) {
        if (client == null) return null;
        final WebViewClient receiver = client;
        handler.post(new Runnable() {
            @Override
            public void run() {
                if (!destroyed) receiver.onLoadResource(view, url);
            }
        });
        return receiver.shouldInterceptRequest(view, url);
    }

    @Override
    public void dialog(int type, String message, final WebEngine.ScriptResult reply) {
        String text = message, defaultValue = "";
        if (type == 3) {
            try {
                org.json.JSONArray pair = new org.json.JSONArray(message);
                text = pair.getString(0);
                defaultValue = pair.getString(1);
            } catch (org.json.JSONException error) {
                reply.complete(null);
                return;
            }
        }
        showJsDialog(type, text, defaultValue, getUrl(), reply);
    }

    @Override
    public void beforeUnload(String message, String url, WebEngine.ScriptResult reply) {
        showJsDialog(4 /* JsDialogHelper.UNLOAD */, message, null, url, reply);
    }

    private void showJsDialog(int type, String text, String defaultValue, String url,
                              final WebEngine.ScriptResult reply) {
        android.webkit.JsPromptResult result =
            new android.webkit.JsPromptResult(new android.webkit.JsResult.ResultReceiver() {
                @Override
                public void onJsResultComplete(android.webkit.JsResult value) {
                    reply.complete(value.getResult() ? ((android.webkit.JsPromptResult)value).getStringResult() == null
                                                           ? ""
                                                           : ((android.webkit.JsPromptResult)value).getStringResult()
                                                     : null);
                }
            });
        android.webkit.JsDialogHelper dialog = new android.webkit.JsDialogHelper(result, type, defaultValue, text, url);
        if (chrome == null || !dialog.invokeCallback(chrome, view)) dialog.showDialog(view.getContext());
    }

    @Override public void pageStarted(String url) {
        loadingUrl = url;
        progress = 0;
        if (client != null) client.onPageStarted(view, url, null);
    }
    @Override public void progressChanged(int value) {
        progress = value;
        if (chrome != null) chrome.onProgressChanged(view, value);
    }
    @Override public void titleChanged(String title) {
        if (chrome != null) chrome.onReceivedTitle(view, title);
    }
    @Override public void receivedError(int code, String description, String url) {
        if (client != null) client.onReceivedError(view, code, description, url);
    }
    @Override public void pageFinished(String url) {
        loadingUrl = null;
        if (client != null) client.onPageFinished(view, url);
        if (engine instanceof HostWebEngine)
            engine.executeJavaScript(
                "(()=>{const link=document.querySelector('link[rel~=icon]');if(!link){window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'favicon',value:null}));return}const image=new Image();image.onload=()=>{try{const c=document.createElement('canvas');c.width=image.naturalWidth;c.height=image.naturalHeight;c.getContext('2d').drawImage(image,0,0);window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'favicon',value:c.toDataURL('image/png')}))}catch(e){window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'favicon',value:null}))}};image.onerror=()=>window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'favicon',value:null}));image.src=link.href})()",
                null);
    }

    @Override public String getUrl() {
        return loadingUrl != null ? loadingUrl : getOriginalUrl();
    }
    @Override public String getOriginalUrl() {
        WebHistory.Item item = engine.snapshot().getCurrentItem();
        return item == null ? null : item.getOriginalUrl();
    }
    @Override public String getTitle() {
        WebHistory.Item item = engine.snapshot().getCurrentItem();
        return item == null ? null : item.getTitle();
    }
    @Override public int getProgress() { return progress; }

    @Override public void setWebViewClient(WebViewClient client) {
        if (!destroyed) this.client = client;
    }
    @Override public void setWebChromeClient(WebChromeClient chrome) {
        if (!destroyed) this.chrome = chrome;
    }
    @Override public void addJavascriptInterface(Object object, String name) {
        if (!destroyed && object != null) {
            interfaces.put(name, object);
            engine.interfacesChanged(interfaces);
        }
    }

    @Override
    public void removeJavascriptInterface(String name) {
        interfaces.remove(name);
        engine.interfacesChanged(interfaces);
    }

    @Override
    public float getScale() {
        return scale * view.getContext().getResources().getDisplayMetrics().density;
    }
    @Override public void setInitialScale(int percent) {
        if (destroyed) return;
        if (engine instanceof NoWebEngine) scale = percent > 0 ? percent / 100.0f : 1.0f;
        engine.initialScale(percent);
    }

    @Override
    public boolean canZoomIn() {
        return !destroyed && settings.supportZoom() && scale < 4.0f;
    }

    @Override
    public boolean canZoomOut() {
        return !destroyed && settings.supportZoom() && scale > 0.25f;
    }

    @Override
    public boolean zoomIn() {
        return canZoomIn() && changeScale(Math.min(4, scale * 1.25f));
    }

    @Override
    public boolean zoomOut() {
        return canZoomOut() && changeScale(Math.max(.25f, scale / 1.25f));
    }

    private boolean changeScale(final float value) {
        if (engine instanceof NoWebEngine) {
            final float previous = scale;
            scale = value;
            handler.post(new Runnable() {
                @Override
                public void run() {
                    if (!destroyed && client != null) client.onScaleChanged(view, previous, value);
                }
            });
            return true;
        }
        engine.executeJavaScript(
            "window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'zoom',scale:" + value + "}))",
            null);
        return true;
    }

    @Override
    public void newWindow(boolean gesture, final WebEngine.WindowResult result) {
        final WebView.WebViewTransport transport = view.new WebViewTransport();
        Handler response = new Handler(handler.getLooper()) {
            @Override
            public void handleMessage(Message message) {
                result.complete(transport.getWebView());
            }
        };
        Message message = response.obtainMessage(0, transport);
        if (chrome == null || !chrome.onCreateWindow(view, false, gesture, message)) result.complete(null);
    }

    @Override
    public void closeWindow() {
        if (chrome != null) chrome.onCloseWindow(view);
    }

    @Override
    public void hostEvent(String type, String value, String detail, final WebEngine.ScriptResult reply) {
        try {
            if (type.equals("auth")) {
                final org.json.JSONObject auth = new org.json.JSONObject(value);
                android.webkit.HttpAuthHandler authHandler = new android.webkit.HttpAuthHandler() {
                    @Override
                    public boolean useHttpAuthUsernamePassword() {
                        return auth.optInt("retry") == 0;
                    }
                    @Override
                    public void cancel() {
                        reply.complete(null);
                    }
                    @Override
                    public void proceed(String user, String password) {
                        org.json.JSONArray pair = new org.json.JSONArray();
                        pair.put(user);
                        pair.put(password);
                        reply.complete(pair.toString());
                    }
                };
                if (client == null)
                    authHandler.cancel();
                else
                    client.onReceivedHttpAuthRequest(view, authHandler, auth.getString("host"),
                                                     auth.getString("realm"));
            } else if (type.equals("ssl") || type.equals("certificate")) {
                byte[] bytes = android.util.Base64.decode(value, android.util.Base64.DEFAULT);
                java.security.cert.X509Certificate x509 =
                    (java.security.cert.X509Certificate)java.security.cert.CertificateFactory.getInstance("X.509")
                        .generateCertificate(new java.io.ByteArrayInputStream(bytes));
                final SslCertificate ssl = new SslCertificate(x509);
                if (type.equals("certificate"))
                    certificate = ssl;
                else {
                    android.webkit.SslErrorHandler sslHandler = new android.webkit.SslErrorHandler() {
                        @Override
                        public void proceed() {
                            certificate = ssl;
                            reply.complete("");
                        }
                        @Override
                        public void cancel() {
                            reply.complete(null);
                        }
                    };
                    android.net.http.SslError error =
                        new android.net.http.SslError(android.net.http.SslError.SSL_UNTRUSTED, ssl, detail);
                    if (client == null)
                        sslHandler.cancel();
                    else
                        client.onReceivedSslError(view, sslHandler, error);
                }
            } else if (type.equals("download") && download != null) {
                org.json.JSONObject data = new org.json.JSONObject(value);
                download.onDownloadStart(data.getString("url"), settings.getUserAgentString(),
                                         data.getString("disposition"), data.getString("mime"), data.getLong("length"));
            }
        } catch (Exception error) {
            Log.w("OGPlayWebView", "Host request failed: " + error);
            reply.complete(null);
        }
    }

    @Override
    public void frameAvailable() {
        if (customView != null) customView.invalidate();
    }

    // Chromium 30 hands media-player fullscreen to onShowCustomView; dismissing the
    // view through the callback exits fullscreen, and every exit reports onHideCustomView.
    private void showCustomView() {
        if (customView != null || destroyed) return;
        if (chrome == null) {
            engine.exitFullscreen();
            return;
        }
        final FullscreenView shown = new FullscreenView(view.getContext(), engine);
        customView = shown;
        chrome.onShowCustomView(shown, new WebChromeClient.CustomViewCallback() {
            @Override
            public void onCustomViewHidden() {
                if (customView == shown && !destroyed) engine.exitFullscreen();
            }
        });
    }

    private void hideCustomView() {
        if (customView == null) return;
        customView = null;
        if (chrome != null) chrome.onHideCustomView();
    }

    @Override
    public void interaction(String message) {
        try {
            org.json.JSONObject event = new org.json.JSONObject(message);
            String type = event.getString("type");
            float density = view.getContext().getResources().getDisplayMetrics().density;
            if (type.equals("fullscreen")) {
                if (event.optBoolean("value"))
                    showCustomView();
                else
                    hideCustomView();
            } else if (type.equals("fullscreen-unsupported")) {
                Log.w("OGPlayWebView", "WebView.elementFullscreen");
            } else if (type.equals("favicon")) {
                String data = event.optString("value", "");
                int split = data.indexOf(',');
                if (split >= 0) {
                    byte[] bytes = android.util.Base64.decode(data.substring(split + 1), android.util.Base64.DEFAULT);
                    favicon = android.graphics.BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
                    if (favicon != null && chrome != null) chrome.onReceivedIcon(view, favicon);
                } else
                    Log.w("OGPlayWebView", "dexvm.webview_favicon_unavailable");
            } else if (type.equals("geolocation")) {
                final int id = event.getInt("id");
                final String origin = event.getString("origin");
                android.webkit.GeolocationPermissions.Callback callback =
                    new android.webkit.GeolocationPermissions.Callback() {
                        @Override
                        public void invoke(String reportedOrigin, boolean allow, boolean retain) {
                            if (retain && origin.equals(reportedOrigin)) geolocation.remember(origin, allow);
                            engine.executeJavaScript("window.__ogplayGeoReply(" + id + "," + allow + ")", null);
                        }
                    };
                Boolean remembered = geolocation.decision(origin);
                if (!settings.geolocationEnabled() || chrome == null)
                    callback.invoke(origin, false, false);
                else if (remembered != null)
                    callback.invoke(origin, remembered, false);
                else
                    chrome.onGeolocationPermissionsShowPrompt(origin, callback);
            } else if (type.equals("scroll"))
                delegates.pageScrolled(Math.round((float)event.optDouble("x") * scale * density),
                                       Math.round((float)event.optDouble("y") * scale * density));
            else if (type.equals("scale")) {
                float old = scale;
                scale = (float)event.getDouble("value");
                if (client != null && old != scale) client.onScaleChanged(view, old * density, scale * density);
            } else if (type.equals("hit")) {
                hit = new WebView.HitTestResult();
                hit.setType(event.optInt("kind"));
                hit.setExtra(event.isNull("extra") ? null : event.optString("extra"));
            } else if (type.equals("console")) {
                String level = event.optString("level"), text = event.optString("message"),
                       source = event.optString("source");
                android.webkit.ConsoleMessage.MessageLevel severity =
                    level.equals("error")   ? android.webkit.ConsoleMessage.MessageLevel.ERROR
                    : level.equals("warn")  ? android.webkit.ConsoleMessage.MessageLevel.WARNING
                    : level.equals("debug") ? android.webkit.ConsoleMessage.MessageLevel.DEBUG
                                            : android.webkit.ConsoleMessage.MessageLevel.LOG;
                android.webkit.ConsoleMessage console =
                    new android.webkit.ConsoleMessage(text, source, event.optInt("line"), severity);
                if (chrome == null || !chrome.onConsoleMessage(console))
                    Log.i("Web Console", text + " at " + source + ":" + event.optInt("line"));
            }
        } catch (org.json.JSONException error) {
            Log.w("OGPlayWebView", "Invalid page event: " + error);
        }
    }

    @Override public void setFindListener(WebView.FindListener listener) {
        if (!destroyed) findListener = listener;
    }
    @Override public int findAll(String query) {
        findAllAsync(query);
        return 0;
    }
    @Override public void findAllAsync(String query) {
        clearMatches();
        if (destroyed || query == null) return;
        if (engine instanceof NoWebEngine) {
            pendingFind = new Runnable() {
                @Override
                public void run() {
                    pendingFind = null;
                    if (!destroyed && findListener != null) findListener.onFindResultReceived(0, 0, true);
                }
            };
            handler.post(pendingFind);
            return;
        }
        engine.executeJavaScript("window.__ogplayFind.all(" + org.json.JSONObject.quote(query) + ")",
                                 new WebEngine.ScriptResult() {
                                     @Override
                                     public void complete(String value) {
                                         findCount = "null".equals(value) ? 0 : Integer.parseInt(value);
                                         findIndex = findCount == 0 ? -1 : 0;
                                         if (findListener != null)
                                             findListener.onFindResultReceived(Math.max(0, findIndex), findCount, true);
                                     }
                                 });
    }

    @Override
    public void findNext(boolean forward) {
        if (engine instanceof NoWebEngine) return;
        engine.executeJavaScript("window.__ogplayFind.next(" + forward + ")", new WebEngine.ScriptResult() {
            @Override
            public void complete(String value) {
                findIndex = "null".equals(value) ? -1 : Integer.parseInt(value);
                if (findListener != null) findListener.onFindResultReceived(Math.max(0, findIndex), findCount, true);
            }
        });
    }

    @Override
    public boolean showFindDialog(String text, boolean showIme) {
        findAllAsync(text);
        return false;
    }
    @Override public void notifyFindDialogDismissed() { clearMatches(); }
    @Override public void clearMatches() {
        if (pendingFind != null) {
            handler.removeCallbacks(pendingFind);
            pendingFind = null;
        }
        if (!destroyed && engine instanceof HostWebEngine)
            engine.executeJavaScript("window.__ogplayFind&&window.__ogplayFind.clear()", null);
        findCount = 0;
        findIndex = -1;
    }

    @Override public void setHorizontalScrollbarOverlay(boolean overlay) { horizontalOverlay = overlay; }
    @Override public void setVerticalScrollbarOverlay(boolean overlay) { verticalOverlay = overlay; }
    @Override public boolean overlayHorizontalScrollbar() { return horizontalOverlay; }
    @Override public boolean overlayVerticalScrollbar() { return verticalOverlay; }
    @Override public int getVisibleTitleHeight() { return 0; }
    @Override public SslCertificate getCertificate() { return certificate; }
    @Override public void setCertificate(SslCertificate value) {
        if (!destroyed) certificate = value;
    }
    @Override public void savePassword(String host, String user, String password) {
        if (!destroyed && !privateBrowsing) database.savePassword(host, user, password);
    }
    @Override public void setHttpAuthUsernamePassword(String host, String realm, String user, String password) {
        if (!destroyed && !privateBrowsing) database.saveHttpAuth(host, realm, user, password);
    }
    @Override public String[] getHttpAuthUsernamePassword(String host, String realm) {
        return destroyed || privateBrowsing ? null : database.httpAuth(host, realm);
    }

    @Override
    public boolean isPrivateBrowsingEnabled() {
        return privateBrowsing;
    }

    @Override
    public boolean pageUp(boolean top) {
        if (view.getScrollY() <= 0) return false;
        engine.scrollTo(view.getScrollX(), top ? 0 : Math.max(0, view.getScrollY() - view.getHeight() * 4 / 5));
        return true;
    }

    @Override
    public boolean pageDown(boolean bottom) {
        int end = Math.max(0, delegates.computeVerticalScrollRange() - view.getHeight());
        if (view.getScrollY() >= end) return false;
        engine.scrollTo(view.getScrollX(), bottom ? end : Math.min(end, view.getScrollY() + view.getHeight() * 4 / 5));
        return true;
    }

    @Override
    public void clearView() {
        view.invalidate();
    }

    @Override
    public Picture capturePicture() {
        Picture picture = new Picture();
        android.graphics.Canvas canvas =
            picture.beginRecording(Math.max(1, view.getWidth()), Math.max(1, view.getHeight()));
        canvas.translate(-view.getScrollX(), -view.getScrollY());
        engine.draw(canvas);
        picture.endRecording();
        return picture;
    }

    @Override
    public boolean savePicture(Bundle bundle, File destination) {
        Log.w("OGPlayWebView", "dexvm.webview_picture_serialization");
        return false;
    }

    @Override
    public boolean restorePicture(Bundle bundle, File source) {
        Log.w("OGPlayWebView", "dexvm.webview_picture_serialization");
        return false;
    }
    @Override public PrintDocumentAdapter createPrintDocumentAdapter() {
        Log.w("OGPlayWebView", "dexvm.webview_print_document");
        throw new UnsupportedOperationException("WebView printing requires a page engine");
    }

    @Override
    public void saveWebArchive(String filename) {
        engine.archive(filename, false, null);
    }
    @Override public void saveWebArchive(String basename, boolean autoname, final ValueCallback<String> callback) {
        engine.archive(basename, autoname, callback == null ? null : new WebEngine.ScriptResult() {
            @Override
            public void complete(String value) {
                callback.onReceiveValue(value);
            }
        });
    }

    @Override
    public void invokeZoomPicker() {}

    @Override
    public View getZoomControls() {
        return null;
    }

    @Override
    public WebView.HitTestResult getHitTestResult() {
        return hit;
    }

    @Override
    public void requestFocusNodeHref(Message response) {
        pageResult(
            response,
            "(()=>{const n=document.activeElement,a=n&&n.closest('a[href]'),i=n&&n.querySelector('img');return {url:a?a.href:null,title:a?a.textContent:null,src:i?i.src:null}})()");
    }

    @Override
    public void requestImageRef(Message response) {
        pageResult(response,
                   "({url:(document.activeElement instanceof HTMLImageElement)?document.activeElement.src:null})");
    }
    @Override public void documentHasImages(Message response) {
        if (response == null || destroyed) return;
        final Message target = response;
        engine.executeJavaScript("document.images.length>0", new WebEngine.ScriptResult() {
            @Override
            public void complete(String value) {
                target.arg1 = "true".equals(value) ? 1 : 0;
                target.sendToTarget();
            }
        });
    }

    private void pageResult(final Message response, String script) {
        if (response == null || destroyed) return;
        engine.executeJavaScript(script, new WebEngine.ScriptResult() {
            @Override
            public void complete(String value) {
                try {
                    org.json.JSONObject data = new org.json.JSONObject(value);
                    for (String key : new String[] {"url", "title", "src"})
                        response.getData().putString(key, data.isNull(key) ? null : data.optString(key));
                } catch (org.json.JSONException error) {
                    Log.w("OGPlayWebView", "Node query failed: " + error);
                }
                response.sendToTarget();
            }
        });
    }

    @Override
    public Bitmap getFavicon() {
        return favicon;
    }

    @Override
    public String getTouchIconUrl() {
        return null;
    }

    @Override
    public int getContentHeight() {
        return engine.contentHeight();
    }

    @Override
    public int getContentWidth() {
        return engine.contentWidth();
    }

    @Override
    public void pauseTimers() {
        engine.pause(true, true);
    }

    @Override
    public void resumeTimers() {
        engine.pause(false, true);
    }

    @Override
    public void onPause() {
        paused = true;
        engine.pause(true, false);
    }

    @Override
    public void onResume() {
        paused = false;
        engine.pause(false, false);
    }

    @Override
    public boolean isPaused() {
        return paused;
    }

    @Override
    public void freeMemory() {
        engine.dataCommand("freeMemory");
    }

    @Override
    public void clearCache(boolean includeDiskFiles) {
        engine.dataCommand(includeDiskFiles ? "clearCache" : "clearMemoryCache");
    }

    @Override
    public void clearFormData() {}

    @Override
    public void clearSslPreferences() {
        engine.dataCommand("clearSsl");
    }

    @Override
    public void setDownloadListener(DownloadListener listener) {
        download = listener;
    }

    @Override
    public void setPictureListener(WebView.PictureListener listener) {}

    @Override
    public void setMapTrackballToArrowKeys(boolean enabled) {}

    @Override
    public void flingScroll(int vx, int vy) {
        engine.fling(vx, vy);
    }
    @Override public void dumpViewHierarchyWithProperties(BufferedWriter writer, int level) {}
    @Override public View findHierarchyView(String className, int hashCode) { return null; }
}
