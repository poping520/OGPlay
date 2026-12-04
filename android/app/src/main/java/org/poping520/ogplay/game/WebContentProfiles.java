package org.poping520.ogplay.game;

import android.os.Looper;
import android.util.Log;
import android.webkit.WebView;
import androidx.webkit.Profile;
import androidx.webkit.ProfileStore;
import androidx.webkit.WebViewFeature;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;
import java.util.UUID;

/** UI-thread profile ownership, independent of guest objects and the launcher process. */
public final class WebContentProfiles {
    public static final String TEMP_PREFIX = "ogplay-tmp-";
    private static boolean initialized;
    private static final Map<String, Entry> profiles = new HashMap<>();

    public static final class Entry {
        public final String name;
        public final Profile profile;
        int views;
        Entry(String name) {
            this.name = name;
            profile = ProfileStore.getInstance().getOrCreateProfile(name);
        }
        public void retain() {
            requireUi();
            views++;
        }
        public void release() {
            requireUi();
            if (views <= 0) throw new IllegalStateException("WebView profile view count underflow");
            views--;
        }
    }

    private static void requireUi() {
        if (Looper.myLooper() != Looper.getMainLooper()) throw new IllegalStateException("WebView profile outside UI thread");
    }

    public static void initialize() {
        requireUi();
        if (initialized) return;
        WebView.setDataDirectorySuffix("ogplay-game");
        if (!WebViewFeature.isFeatureSupported(WebViewFeature.MULTI_PROFILE))
            throw new UnsupportedOperationException("WebView MULTI_PROFILE unavailable");
        ProfileStore store = ProfileStore.getInstance();
        for (String name : new ArrayList<>(store.getAllProfileNames())) {
            if (name.startsWith(TEMP_PREFIX) && !store.deleteProfile(name)) {
                failure(name, "startup cleanup returned false");
                throw new IllegalStateException("WebView temporary profile cleanup failed");
            }
        }
        initialized = true;
    }

    public static Entry acquire(String directory) throws Exception {
        initialize();
        if (directory.isEmpty()) throw new UnsupportedOperationException("Loaded WebView profiles cannot be deleted in-process");
        File root = new File(directory).getCanonicalFile();
        File marker = new File(root, ".ogplay-webview-android-profile");
        if (!marker.isFile()) Files.write(marker.toPath(), UUID.randomUUID().toString().getBytes(StandardCharsets.UTF_8));
        String identity = root.getPath() + "\n" + new String(Files.readAllBytes(marker.toPath()), StandardCharsets.UTF_8);
        byte[] hash = MessageDigest.getInstance("SHA-256").digest(identity.getBytes(StandardCharsets.UTF_8));
        StringBuilder digest = new StringBuilder();
        for (byte b : hash) digest.append(Character.forDigit((b >>> 4) & 15, 16)).append(Character.forDigit(b & 15, 16));
        String name = "ogplay-sbx-" + digest.substring(0, 48);
        Entry existing = profiles.get(name);
        if (existing != null) return existing;
        Entry entry = new Entry(name);
        profiles.put(name, entry);
        return entry;
    }

    private static void failure(String name, String reason) {
        // Profile names are random opaque identities, never page URLs or credentials.
        Log.e("OGPlayWebView", "{\"event\":\"webview.profile.delete_failed\",\"profile\":\"" + name + "\",\"reason\":" + org.json.JSONObject.quote(reason) + "}");
    }

    private WebContentProfiles() {}
}
