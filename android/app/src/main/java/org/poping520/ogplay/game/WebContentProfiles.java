package org.poping520.ogplay.game;

import android.content.Context;
import android.os.Looper;
import android.util.AtomicFile;
import android.util.Log;
import android.webkit.WebView;
import androidx.webkit.Profile;
import androidx.webkit.ProfileStore;
import androidx.webkit.WebViewFeature;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.json.JSONObject;

/** UI-thread profile ownership, independent of guest objects and the launcher process. */
public final class WebContentProfiles {
    public static final String TEMP_PREFIX = "ogplay-tmp-";
    private static final String PERSISTENT_PREFIX = "ogplay-sbx-";
    private static final String MARKER = ".ogplay-webview-android-profile";
    private static boolean initialized;
    private static AtomicFile registryFile;
    private static final Map<String, Binding> bindings = new HashMap<>();
    private static final Set<String> blocked = new HashSet<>();
    private static final Map<String, Entry> profiles = new HashMap<>();

    private static final class Binding {
        final String path, marker;
        Binding(String path, String marker) { this.path = path; this.marker = marker; }
    }

    public static final class Entry {
        public final String name;
        public final Profile profile;
        int views;
        Entry(String name) {
            this.name = name;
            profile = ProfileStore.getInstance().getOrCreateProfile(name);
        }
        public void retain() { requireUi(); views++; }
        public void release() {
            requireUi();
            if (views <= 0) throw new IllegalStateException("WebView profile view count underflow");
            views--;
        }
    }

    private static void requireUi() {
        if (Looper.myLooper() != Looper.getMainLooper()) throw new IllegalStateException("WebView profile outside UI thread");
    }
    private static String profileName(String path, String marker) throws Exception {
        byte[] hash = MessageDigest.getInstance("SHA-256").digest((path + "\n" + marker).getBytes(StandardCharsets.UTF_8));
        StringBuilder digest = new StringBuilder();
        for (byte b : hash) digest.append(Character.forDigit((b >>> 4) & 15, 16)).append(Character.forDigit(b & 15, 16));
        return PERSISTENT_PREFIX + digest.substring(0, 48);
    }
    private static void failure(String event, String name, String reason) {
        Log.w("OGPlayWebView", "{\"event\":" + JSONObject.quote(event) + ",\"profile\":" + JSONObject.quote(name)
            + ",\"reason\":" + JSONObject.quote(reason) + "}");
    }
    private static void readRegistry() {
        try {
            if (!registryFile.getBaseFile().exists() && !new File(registryFile.getBaseFile() + ".bak").exists()) return;
            byte[] bytes = registryFile.readFully();
            if (bytes.length > 1024 * 1024) throw new IllegalArgumentException("Registry too large");
            JSONObject root = new JSONObject(new String(bytes, StandardCharsets.UTF_8));
            if (root.getInt("version") != 1) throw new IllegalArgumentException("Unknown registry version");
            JSONObject entries = root.getJSONObject("profiles");
            Map<String, Binding> parsed = new HashMap<>();
            for (java.util.Iterator<String> names = entries.keys(); names.hasNext();) {
                String name = names.next();
                JSONObject value = entries.getJSONObject(name);
                String path = value.getString("path"), marker = value.getString("marker");
                if (!new File(path).isAbsolute() || !new File(path).getCanonicalPath().equals(path)
                    || !UUID.fromString(marker).toString().equals(marker) || !profileName(path, marker).equals(name))
                    throw new IllegalArgumentException("Invalid profile binding");
                parsed.put(name, new Binding(path, marker));
            }
            bindings.putAll(parsed); // Reject the entire registry on any malformed entry.
        } catch (Exception error) {
            bindings.clear();
            failure("webview.profile.registry_invalid", "", error.toString());
        }
    }
    private static void saveRegistry() {
        FileOutputStream stream = null;
        try {
            JSONObject entries = new JSONObject();
            for (Map.Entry<String, Binding> entry : bindings.entrySet())
                entries.put(entry.getKey(), new JSONObject().put("path", entry.getValue().path).put("marker", entry.getValue().marker));
            byte[] bytes = new JSONObject().put("version", 1).put("profiles", entries).toString().getBytes(StandardCharsets.UTF_8);
            stream = registryFile.startWrite(); stream.write(bytes); registryFile.finishWrite(stream);
        } catch (Exception error) {
            if (stream != null) registryFile.failWrite(stream);
            failure("webview.profile.registry_write_failed", "", error.toString());
        }
    }
    private static boolean stale(Binding binding) throws Exception {
        File root = new File(binding.path);
        if (!root.exists()) return true;
        File marker = new File(root, MARKER);
        if (!marker.exists()) return true;
        return !binding.marker.equals(new String(Files.readAllBytes(marker.toPath()), StandardCharsets.UTF_8));
    }
    private static void initialize(Context context, String currentName) {
        requireUi();
        if (initialized) return;
        WebView.setDataDirectorySuffix("ogplay-game");
        if (!WebViewFeature.isFeatureSupported(WebViewFeature.MULTI_PROFILE))
            throw new UnsupportedOperationException("WebView MULTI_PROFILE unavailable");
        registryFile = new AtomicFile(new File(context.getFilesDir(), "webview-profile-registry.json"));
        readRegistry();
        ProfileStore store = ProfileStore.getInstance();
        for (String name : new ArrayList<>(store.getAllProfileNames())) {
            if (name.equals(currentName)) continue;
            try {
                boolean remove = name.startsWith(TEMP_PREFIX);
                if (name.startsWith(PERSISTENT_PREFIX) && bindings.containsKey(name)) remove = stale(bindings.get(name));
                if (!remove) continue;
                if (!store.deleteProfile(name)) throw new IllegalStateException("deleteProfile returned false");
                bindings.remove(name);
            } catch (Exception error) {
                blocked.add(name);
                failure("webview.profile.delete_failed", name, error.toString());
            }
        }
        saveRegistry();
        initialized = true;
    }

    public static Entry acquire(Context context, String directory) throws Exception {
        requireUi();
        if (directory.isEmpty()) throw new UnsupportedOperationException("Loaded WebView profiles cannot be deleted in-process");
        File root = new File(directory).getCanonicalFile();
        if (!root.isDirectory()) throw new IllegalArgumentException("WebView sandbox directory missing");
        File markerFile = new File(root, MARKER);
        if (!markerFile.isFile()) Files.write(markerFile.toPath(), UUID.randomUUID().toString().getBytes(StandardCharsets.UTF_8));
        String marker = new String(Files.readAllBytes(markerFile.toPath()), StandardCharsets.UTF_8);
        String name = profileName(root.getPath(), marker);
        initialize(context, name); // Protect the current sandbox before any profile is loaded.
        if (blocked.contains(name)) throw new IllegalStateException("WebView profile cleanup failed this run");
        bindings.put(name, new Binding(root.getPath(), marker));
        saveRegistry(); // Existing, previously unregistered profiles are adopted only when used.
        Entry existing = profiles.get(name);
        if (existing != null) return existing;
        Entry entry = new Entry(name);
        profiles.put(name, entry);
        return entry;
    }

    private WebContentProfiles() {}
}
