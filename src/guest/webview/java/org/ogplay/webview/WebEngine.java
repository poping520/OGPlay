package org.ogplay.webview;

import android.os.Bundle;

import java.util.Map;

interface WebEngine {
    // The implementation delivers events on the owner Looper.
    interface Events {
        boolean overrideNavigation(String url);
        android.webkit.WebResourceResponse interceptRequest(String url);
        void newWindow(boolean gesture, WindowResult result);
        void closeWindow();
        void hostEvent(String type, String value, String detail, ScriptResult reply);
        void interaction(String message);
        void dialog(int type, String message, ScriptResult result);
        void pageStarted(String url);
        void progressChanged(int progress);
        void titleChanged(String title);
        void receivedError(int code, String description, String url);
        void pageFinished(String url);
    }

    interface WindowResult {
        void complete(android.webkit.WebView child);
    }

    interface ScriptResult {
        void complete(String value);
    }

    void pause(boolean paused, boolean global);
    void dataCommand(String command);
    void archive(String filename, boolean autoname, ScriptResult result);
    void background(int color);
    void initialScale(int percent);
    void scrollTo(int x, int y);
    void fling(int vx, int vy);
    int contentWidth();
    int contentHeight();
    android.view.inputmethod.InputConnection inputConnection(android.view.inputmethod.EditorInfo attrs);
    boolean key(android.view.KeyEvent event);
    void interfacesChanged(Map<String, Object> objects);
    void load(String url, Map<String, String> headers, byte[] postData);
    void loadData(String baseUrl, String data, String mimeType, String encoding, String historyUrl);
    void executeJavaScript(String script, ScriptResult result);
    void setNetworkAvailable(boolean available);
    void stop();
    void reload();
    boolean canNavigate(int steps);
    void navigate(int steps);
    void clearHistory();
    WebHistory snapshot();
    boolean saveState(Bundle bundle);
    boolean restoreState(Bundle bundle);
    void destroy();
    void settingsChanged();
    void sizeChanged(int width, int height);
    void visibilityChanged();
    void draw(android.graphics.Canvas canvas);
    boolean touch(android.view.MotionEvent event);
    void focus(boolean focused);
}
