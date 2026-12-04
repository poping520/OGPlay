package org.poping520.ogplay.game;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import androidx.webkit.ProfileStore;
import androidx.webkit.WebViewCompat;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.UUID;
import org.json.JSONArray;
import org.json.JSONObject;

/** Debug-only cold-process checks of the production registry; never touches library sandboxes. */
public final class WebContentProfileSelfTestActivity extends Activity {
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final JSONObject result = new JSONObject(), checks = new JSONObject();
    private WebView web;
    private WebContentProfiles.Entry entry;
    private String mode;
    private File root;
    private static final String ORIGIN = "https://profile-selftest.invalid/";

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        mode = getIntent().getStringExtra("mode");
        root = new File(getFilesDir(), "user/webview-profile-selftest");
        try {
            result.put("checks", checks);
            File b = new File(root, "B"); b.mkdirs();
            if (mode.equals("seed")) {
                File a = new File(root, "A"); a.mkdirs();
                load(a, true, () -> {
                    try { result.put("A", entry.name); destroyWeb(); load(b, true, this::complete); }
                    catch (Exception error) { fail(error); }
                });
            } else load(b, false, this::complete);
        } catch (Exception error) { fail(error); }
    }
    private void load(File directory, boolean write, Runnable done) throws Exception {
        entry = WebContentProfiles.acquire(this, directory.getPath());
        web = new WebView(this); WebViewCompat.setProfile(web, entry.name); entry.retain();
        web.getSettings().setJavaScriptEnabled(true); web.getSettings().setDomStorageEnabled(true);
        setContentView(web);
        web.setWebViewClient(new WebViewClient() {
            @Override public void onPageFinished(WebView view, String url) {
                String name = directory.getName();
                String script = write ? "localStorage.setItem('proof','" + name + "');document.cookie='proof=" + name + "; Path=/; Max-Age=86400';" : "";
                web.evaluateJavascript("(()=>{" + script + "return localStorage.getItem('proof')==='" + name + "'&&document.cookie.includes('proof=" + name + "')})()", value -> {
                    try {
                        checks.put(name + "_storage", value.equals("true"));
                        entry.profile.getCookieManager().flush();
                        done.run();
                    } catch (Exception error) { fail(error); }
                });
            }
        });
        web.loadDataWithBaseURL(ORIGIN, "<title>profile</title>", "text/html", "UTF-8", null);
    }
    private void complete() {
        try {
            result.put("B", entry.name);
            if (mode.equals("seed")) {
                String temporary = WebContentProfiles.TEMP_PREFIX + UUID.randomUUID();
                ProfileStore.getInstance().getOrCreateProfile(temporary);
                result.put("temporary", temporary);
            }
            result.put("profiles", new JSONArray(ProfileStore.getInstance().getAllProfileNames()));
            destroyWeb();
            result.put("finished", true); save();
            finishAndRemoveTask();
            ui.postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 300);
        } catch (Exception error) { fail(error); }
    }
    private void destroyWeb() {
        if (web != null) { setContentView(new android.view.View(this)); web.destroy(); entry.release(); web = null; }
    }
    private void fail(Exception error) {
        try { result.put("error", error.toString()); result.put("finished", false); save(); }
        catch (Exception ignored) { android.util.Log.e("OGPlayWebView", "Profile fixture report failed", ignored); }
        finishAndRemoveTask();
        ui.postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 300);
    }
    private void save() throws Exception {
        Files.write(new File(getFilesDir(), "user/webview-profile-selftest-" + mode + ".json").toPath(), result.toString(2).getBytes(StandardCharsets.UTF_8));
    }
}
